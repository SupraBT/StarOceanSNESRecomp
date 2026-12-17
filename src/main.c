#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#if defined(_WIN32)
#  include <direct.h>
#  include <sys/stat.h>
#else
#  include <sys/stat.h>
#endif
#include "desktop/sdl_compat.h"
#include "snes/snes.h"
#include "snes/ppu.h"
#include "snes/apu.h"
#include "snes/sdd1.h"
#include "snes/cart.h"
#include "common_cpu_infra.h"
#include "common_rtl.h"
#include "config.h"
#include "host_report.h"
#include "keybinds.h"
#include "launcher.h"
#include "launcher_cache.h"
#if defined(RECOMP_LAUNCHER)
#include "recomp_launcher.h"
#include "launcher_profile.h"
#endif
#include "framedump.h"
#include "cpu_state.h"
#include "cpu_trace.h"
#include "util.h"
#include "widescreen.h"
#include "so_spc_player.h"
int debug_server_save_state_file(const char *path);
int debug_server_load_state_file(const char *path);

#define WINDOW_TITLE "Star Ocean (S-DD1 Test)"
#define SO_DEBUG_PORT 13308

static const char kWindowTitle[] = WINDOW_TITLE;
static SDL_WindowFlags g_win_flags = SDL_WINDOW_RESIZABLE;
static SDL_Window *g_window;

static uint8 g_paused, g_turbo, g_cursor = true;
int g_benchmark_frames;
int g_benchmark_audio;
static FILE *g_input_log = NULL;
static uint32 g_last_logged_input = 0;
/* Input replay (dev, SNESRECOMP_REPLAY_FILE=<path>): replays a recording in
 * the SNESRECOMP_INPUT_LOG format ("<key> <hexmask>" per line, with explicit
 * press/release events). The mask active at key K is the last event at or
 * before K, so press/release pairs reproduce exactly. After each Up-press
 * (mask bit 0x10) the host pauses briefly (SNESRECOMP_REPLAY_UP_PAUSE_MS,
 * default 1500 ms) so scene changes are visible. Off by default.
 *
 * The key is the host frame index by default. A host frame is NOT one guest
 * frame: a single RunOneFrameOfGame can cover many guest frames (the boot
 * spans ~410 guest frames inside a handful of host frames), so a recording
 * timed by host frames lands at the wrong guest instant. SNESRECOMP_REPLAY_CLOCK
 * selects a GUEST clock as the key instead, which is what an on-hardware
 * recording is naturally stamped with (Mesen's per-frame cpuCyc):
 *   cpu    -> guest CPU cycles (g_cpu.cycles; same quantity as cpuCyc)
 *   master -> guest master clocks (g_cpu.master_cycles)
 * The key is sampled once per host frame, so an event fires at the first host
 * frame whose key has passed it (<= 1 host frame of latency, and the exact
 * landing point is logged with SNESRECOMP_REPLAY_LOG=1). */
#define kReplayMaxEvents 4096
#define kReplayClockFrame  0
typedef struct { long long frame; uint16_t mask; } ReplayEvent;
static ReplayEvent s_replay_events[kReplayMaxEvents];
static int s_replay_count = 0;
static int s_replay_loaded = 0;
static int s_replay_up_pause_ms = 1500;
static int s_replay_clock_mode = kReplayClockFrame;

static uint16_t replay_mask_for_key(long long key) {
    if (!s_replay_count) return 0;
    int lo = 0, hi = s_replay_count - 1, best = -1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (s_replay_events[mid].frame <= key) { best = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return best >= 0 ? s_replay_events[best].mask : 0;
}

/* Guest-clock key for the current frame boundary. Only meaningful with
 * SNESRECOMP_REPLAY_CLOCK set; host frames otherwise. */
static long long replay_key_now(void) {
    switch (s_replay_clock_mode) {
    case 1:  return (long long)g_cpu.cycles;
    case 2:  return (long long)g_cpu.master_cycles;
    default: return (long long)snes_frame_counter;
    }
}

/* Reloj del GRABADOR (SNESRECOMP_INPUT_LOG_CLOCK), independiente del de
 * reproduccion: uno graba y el otro reproduce, y no tienen por que coincidir.
 *
 * Por que existe: el grabador sellaba con `snes_frame_counter`, que cuenta
 * frames de HOST. Un frame de host puede cubrir muchos frames de invitado, asi
 * que esa clave no es comparable ni con la propia traza de Mesen (que sella con
 * el reloj del invitado) ni con el reloj que el reproductor espera cuando se
 * le pasa SNESRECOMP_REPLAY_CLOCK. Grabar en `master` y luego comparar contra
 * hardware exige que la clave sea del invitado desde el primer momento, no
 * después de una conversión que ya no puede recuperar el instante real.
 *
 * `host` sigue siendo el default para no cambiar lo que las capturas ya escritas
 * significan; `tools/input_rec.py record` pasa `master` explícito y el propio
 * fichero lleva la cabecera `# clock:` para que no haga falta recordarlo. */
static int s_input_log_clock = kReplayClockFrame;

static void input_log_clock_init(void) {
    const char *cm = getenv("SNESRECOMP_INPUT_LOG_CLOCK");
    if (!cm || !*cm) return;
    if (!strcmp(cm, "cpu") || !strcmp(cm, "guest-cpu-cycles"))
        s_input_log_clock = 1;
    else if (!strcmp(cm, "master") || !strcmp(cm, "guest-master-clocks"))
        s_input_log_clock = 2;
    else if (!strcmp(cm, "host") || !strcmp(cm, "host-frames"))
        s_input_log_clock = 0;
    else {
        fprintf(stderr, "[inputlog] FATAL: unknown SNESRECOMP_INPUT_LOG_CLOCK='%s' "
                        "(cpu|master|host); refusing to guess\n", cm);
        exit(2);
    }
}

static const char *input_log_clock_name(void) {
    return s_input_log_clock == 1 ? "cpu" : s_input_log_clock == 2 ? "master" : "host";
}

static void replay_load(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "[replay] cannot open '%s'\n", path); return; }
    {
        const char *cm = getenv("SNESRECOMP_REPLAY_CLOCK");
        if (cm && *cm) {
            /* Se aceptan tambien los nombres que este mismo mensaje IMPRIME
             * (`guest-cpu-cycles` / `guest-master-clocks`): pasar el texto del
             * log en vez del valor era una trampa silenciosa -- el cargador
             * degradaba a frames de host, la entrada caia en instantes de
             * invitado equivocados y el juego se quedaba clavado en el menu de
             * inicio. Un nombre desconocido no puede seguir siendo un aviso
             * perdido entre el arranque. */
            if (!strcmp(cm, "cpu") || !strcmp(cm, "guest-cpu-cycles"))
                s_replay_clock_mode = 1;
            else if (!strcmp(cm, "master") || !strcmp(cm, "guest-master-clocks"))
                s_replay_clock_mode = 2;
            else if (!strcmp(cm, "host") || !strcmp(cm, "host-frames"))
                s_replay_clock_mode = 0;
            else {
                fprintf(stderr, "[replay] FATAL: unknown SNESRECOMP_REPLAY_CLOCK='%s' "
                                "(cpu|master|host); refusing to guess\n", cm);
                exit(2);
            }
        }
    }
    char line[512];
    int up_pauses = 0;
    while (s_replay_count < kReplayMaxEvents && fgets(line, sizeof line, f)) {
        /* Una linea mas larga que el buffer se parte en trozos y el trozo
         * siguiente puede empezar por un digito: se descarta el resto para que
         * no entre como evento suelto. */
        {
            size_t len = strlen(line);
            if (len == sizeof line - 1 && line[len - 1] != '\n') {
                int c;
                while ((c = fgetc(f)) != EOF && c != '\n') { }
            }
        }
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        /* Cabeceras y lineas vacias. Un guion puede declarar '# clock: ...' y
         * otras notas; sin este filtro, los trozos de una cabecera larga se
         * contaban como entradas (medido: 201 en un guion de 199) y ademas
         * dejaban una mascara basura aplicada al arrancar. */
        if (*p == '#' || *p == '\0' || *p == '\r' || *p == '\n') continue;
        char *end = NULL;
        long long fr = strtoll(p, &end, 10);
        if (end == p) continue;
        char *end2 = NULL;
        unsigned long mask = strtoul(end, &end2, 16);
        if (end2 == end) continue;   /* clave sin mascara: no es un evento */
        s_replay_events[s_replay_count].frame = fr;
        s_replay_events[s_replay_count].mask = (uint16_t)mask;
        /* Count Up presses: mask includes 0x10 and it is a press (previous
         * event differs, i.e. a transition, not a held repeat). */
        if ((mask & 0x10) && s_replay_count &&
            s_replay_events[s_replay_count - 1].mask != (uint16_t)mask)
            up_pauses++;
        s_replay_count++;
    }
    fclose(f);
    s_replay_loaded = 1;
    const char *pms = getenv("SNESRECOMP_REPLAY_UP_PAUSE_MS");
    if (pms && *pms) { int v = atoi(pms); if (v >= 0) s_replay_up_pause_ms = v; }
    fprintf(stderr, "[replay] loaded %d input entries from %s, %d UP pause frames, key=%s\n",
            s_replay_count, path, up_pauses,
            s_replay_clock_mode == 1 ? "guest-cpu-cycles"
          : s_replay_clock_mode == 2 ? "guest-master-clocks" : "host-frame");
}
static uint8 g_current_window_scale;
static uint32 g_input_state;
static uint32 g_pad_buttons;
static bool g_display_perf;
static int g_curr_fps;
static int g_ppu_render_flags = 0;
static int g_snes_width, g_snes_height;
static int g_last_drawable_width, g_last_drawable_height;
bool g_ws_active;
int g_ws_extra;
static const char *g_active_config_file;
static int g_sdl_audio_mixer_volume = SNESRECOMP_SDL_MIX_MAXVOLUME;
static struct RendererFuncs g_renderer_funcs;

typedef struct GamepadInfo {
  uint32 modifiers;
  SDL_JoystickID joystick_id;
  SDL_Joystick *joystick;
  bool raw_joystick;
  uint8 index;
  uint8 axis_buttons;
  uint16 last_cmd[kGamepadBtn_Count];
  Sint16 last_axis_x, last_axis_y;
} GamepadInfo;

static GamepadInfo g_gamepad[2];

static void EnsureConfigIni(void);
static void OpenOneGamepad(SDL_JoystickID i);
static void OpenOneJoystick(SDL_JoystickID i);
static uint32 GetActiveControllers(void);
static void HandleVolumeAdjustment(int volume_adjustment);
static void HandleGamepadAxisInput(GamepadInfo *gi, int axis, Sint16 value);
static int RemapSdlButton(int button);
static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed);
static void HandleInput(int keyCode, int keyMod, bool pressed);
static void HandleCommand(uint32 j, bool pressed);

extern Snes *g_snes;

struct SpcPlayer *g_spc_player;

static uint8_t g_my_pixels[(256 + 2 * kWsExtraMax) * 4 * 240];

enum {
    kDefaultFullscreen = 0,
    kMaxWindowScale = 10,
    kDefaultFreq = 44100,
    kDefaultChannels = 2,
    kDefaultSamples = 2048,
};

void NORETURN Die(const char *error) {
    host_report_fatal(error);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kWindowTitle, error, NULL);
    fprintf(stderr, "Error: %s\n", error);
    exit(1);
}

static GamepadInfo *GetGamepadInfo(SDL_JoystickID id) {
    return (g_gamepad[0].joystick_id == id) ? &g_gamepad[0] :
        (g_gamepad[1].joystick_id == id) ? &g_gamepad[1] : NULL;
}

void ChangeWindowScale(int scale_step) {
    if ((SDL_GetWindowFlags(g_window) & (SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED)) != 0)
        return;
    int max_scale = kMaxWindowScale;
    SDL_Rect bounds;
    int bt = -1, bl, bb, br;
    if (snesrecomp_sdl_get_display_usable_bounds(g_window, &bounds)) {
        if (!snesrecomp_sdl_get_window_borders_size(g_window, &bt, &bl, &bb, &br)) {
            bl = br = bb = 1;
            bt = 31;
        }
        int logical_width = 256;
        int logical_height = 224;
        int mw = (bounds.w - bl - br + logical_width / 4) / logical_width;
        int mh = (bounds.h - bt - bb + logical_height / 4) / logical_height;
        max_scale = IntMin(mw, mh);
    }
    int new_scale = IntMax(IntMin(g_current_window_scale + scale_step, max_scale), 1);
    g_current_window_scale = new_scale;
    int w = new_scale * 256;
    int h = new_scale * 224;

    SDL_SetWindowSize(g_window, w, h);
    if (bt >= 0) {
        int mx, my;
        snesrecomp_sdl_get_global_mouse_state(&mx, &my);
        int wx = IntMax(IntMin(mx - w / 2, bounds.x + bounds.w - bl - br - w), bounds.x + bl);
        int wy = IntMax(IntMin(my - h / 2, bounds.y + bounds.h - bt - bb - h), bounds.y + bt);
        SDL_SetWindowPosition(g_window, wx, wy);
    } else {
        SDL_SetWindowPosition(g_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
}

#define RESIZE_BORDER 20
static SDL_HitTestResult HitTestCallback(SDL_Window *win, const SDL_Point *pt, void *data) {
    uint32 flags = SDL_GetWindowFlags(win);
    if ((flags & SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP) != 0 || (flags & SDL_WINDOW_FULLSCREEN) != 0)
        return SDL_HITTEST_NORMAL;

    if ((SDL_GetModState() & KMOD_CTRL) != 0)
        return SDL_HITTEST_DRAGGABLE;

    int w, h;
    SDL_GetWindowSize(win, &w, &h);

    if (pt->y < RESIZE_BORDER) {
        return (pt->x < RESIZE_BORDER) ? SDL_HITTEST_RESIZE_TOPLEFT :
            (pt->x >= w - RESIZE_BORDER) ? SDL_HITTEST_RESIZE_TOPRIGHT : SDL_HITTEST_RESIZE_TOP;
    } else if (pt->y >= h - RESIZE_BORDER) {
        return (pt->x < RESIZE_BORDER) ? SDL_HITTEST_RESIZE_BOTTOMLEFT :
            (pt->x >= w - RESIZE_BORDER) ? SDL_HITTEST_RESIZE_BOTTOMRIGHT : SDL_HITTEST_RESIZE_BOTTOM;
    } else {
        if (pt->x < RESIZE_BORDER) {
            return SDL_HITTEST_RESIZE_LEFT;
        } else if (pt->x >= w - RESIZE_BORDER) {
            return SDL_HITTEST_RESIZE_RIGHT;
        }
    }
    return SDL_HITTEST_NORMAL;
}

/* present=0 is the turbo path: the guest-visible part of the frame (the
 * per-line HDMA and the raster/vblank vIRQ that SoDrawPpuFrame delivers) still
 * runs, only the texture lock/copy and the vsync-bound SDL_RenderPresent are
 * elided. Nothing the guest can observe lives in the elided part, which is why
 * turbo can skip 15 frames out of 16 without changing emulated state. */
/* ── HUD de diagnóstico DENTRO de la imagen (SNESRECOMP_HUD=1) ─────────────
 * El contador de FPS solo vive en el titulo de la ventana, y el boton
 * "imprimir pantalla" (debug_server.c :: cmd_screenshot) copia g_ppu->renderBuffer,
 * NO la ventana: lo que sale en una captura es unicamente lo que se dibuja
 * aqui. Pinta el fotograma invitado (F), el ciclo de host (C), el render (D)
 * y los FPS. Un atasco se ve como un C de cientos de ms en un solo fotograma,
 * que es justo lo que no se puede ver en el titulo de la ventana porque se
 * refresca una vez por segundo.
 * Diagnostico puro: sin SNESRECOMP_HUD no se escribe ni un pixel. */
static const unsigned char kHmFont[59][5] = {
    {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},
    {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},
    {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},
    {0,0,7,0,0},            /* - */
    {0,0,0,0,2},            /* . */
    {0,0,0,0,0},
    {7,5,5,5,7},{2,6,2,2,7},{7,1,7,4,7},{7,1,7,1,7},{5,5,7,1,1},
    {7,4,7,1,7},{7,4,7,5,7},{7,1,1,1,1},{7,5,7,5,7},{7,5,7,1,7},
    {0,2,0,2,0},            /* : */
    {0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},{0,0,0,0,0},
    {2,5,7,5,5},{6,5,6,5,6},{3,4,4,4,3},{6,5,5,5,6},{7,4,6,4,7},
    {7,4,6,4,4},{3,4,5,5,3},{5,5,7,5,5},{7,2,2,2,7},{1,1,1,5,2},
    {5,6,4,6,5},{4,4,4,4,7},{5,7,7,5,5},{6,5,5,5,5},{2,5,5,5,2},
    {6,5,6,4,4},{2,5,5,6,1},{6,5,6,5,5},{3,4,2,1,6},{7,2,2,2,2},
    {5,5,5,5,7},{5,5,5,5,2},{5,5,7,7,5},{5,5,2,5,5},{5,5,2,2,2},
    {7,1,2,4,7},
};

static void HmPutPx(uint8_t *px, int pitch, int x, int y, uint32_t c) {
    if (x < 0 || y < 0 || y >= 224) return;
    uint8_t *p = px + (size_t)y * (size_t)pitch + (size_t)x * 4;
    p[0] = (uint8_t)(c & 0xFFu);
    p[1] = (uint8_t)((c >> 8) & 0xFFu);
    p[2] = (uint8_t)((c >> 16) & 0xFFu);
    p[3] = 0xFFu;
}

static void HmText(uint8_t *px, int pitch, int x0, int y0,
                   const char *s, uint32_t col) {
    int x = x0;
    for (; *s; s++) {
        int c = (int)(unsigned char)*s;
        int i = c - 32;
        if (c != ' ' && i >= 0 && i < 59) {
            for (int r = 0; r < 5; r++)
                for (int b = 0; b < 3; b++)
                    if (kHmFont[i][r] & (4 >> b))
                        HmPutPx(px, pitch, x + b, y0 + r, col);
        }
        x += 4;
    }
}


/* ── Disparador automático de captura en fotogramas lentos ──────────────────
 * El HUD se pinta de ROJO cuando el fotograma tardó más de SNESRECOMP_HOT_MS
 * (18 ms por defecto ≈ 55 fps): ese es exactamente el "bajón" que ve el
 * jugador. Con SNESRECOMP_HOT=1 cada transición a rojo guarda el fotograma ya
 * dibujado (HUD incluido) en SNESRECOMP_HOT_DIR/f%06d.bmp y escribe una línea
 * [hot] a stderr con frame / ms de ciclo / ms de dibujo / fps, para poder
 * localizar la zona caliente sin tener que mirar la pantalla.
 *
 * El color se decide aquí mismo, así que el trigger y el HUD no pueden
 * discrepar: si sale rojo, hay captura. Se dispara por flanco (no mientras el
 * juego sigue lento) para no llenar el disco con el mismo bajón. */
static int   s_hot_on   = -1;
static int   s_hot_edge = 0;
static int   s_hot_n    = 0;
static double s_hot_ms  = 18.0;
static const char *s_hot_dir = "hotshots";
static int   s_hot_mkdir = 0;

static void HmEnsureDir(const char *dir) {
    if (s_hot_mkdir) return;
    s_hot_mkdir = 1;
#if defined(_WIN32)
    (void)_mkdir(dir);
#else
    (void)mkdir(dir, 0777);
#endif
}

static void HmSaveBmp(const uint8_t *px, int pitch, int w, int h,
                      const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    const int row = (w * 3 + 3) & ~3;          /* BMP: filas alineadas a 4 */
    const uint32_t data = (uint32_t)row * (uint32_t)h;
    uint8_t hdr[54];
    memset(hdr, 0, sizeof hdr);
    hdr[0] = 'B'; hdr[1] = 'M';
    const uint32_t fsize = 54u + data;
    const uint32_t off   = 54u;
    const uint32_t dib   = 40u;
    const int32_t  iw    = w;
    const int32_t  ih    = -h;                 /* negativo = de abajo arriba */
    const uint16_t planes = 1, bits = 24;
    memcpy(hdr +  2, &fsize,  4);
    memcpy(hdr + 10, &off,    4);
    memcpy(hdr + 14, &dib,    4);
    memcpy(hdr + 18, &iw,     4);
    memcpy(hdr + 22, &ih,     4);
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bits,   2);
    memcpy(hdr + 34, &data,   4);
    fwrite(hdr, 1, sizeof hdr, f);
    uint8_t *line = (uint8_t *)malloc((size_t)row);
    if (!line) { fclose(f); return; }
    memset(line, 0, (size_t)row);
    for (int x = 0; x < w; x++) {              /* relleno una sola vez */
        for (int b = w * 3; b < row; b++) line[b] = 0;
    }
    /* g_my_pixels viene de abajo arriba (fila 0 = ultima linea de scan), asi
     * que se escribe en orden natural y el BMP sale derecho. Verificado: el
     * HUD dibujado en y=4 aparece ARRIBA y no al reves. */
    for (int y = 0; y < h; y++) {
        const uint8_t *s = px + (size_t)y * (size_t)pitch;
        for (int x = 0; x < w; x++) {
            line[x * 3 + 0] = s[x * 4 + 2];    /* B */
            line[x * 3 + 1] = s[x * 4 + 1];    /* G */
            line[x * 3 + 2] = s[x * 4 + 0];    /* R */
        }
        fwrite(line, 1, (size_t)row, f);
    }
    free(line);
    fclose(f);
}

/* Reparto del tiempo del bucle de host, publicado para que [perf] lo lea.
 * `g_hm_emu_ms` es SOLO RtlRunFrame (la emulacion). Antes se confundia con
 * draw_ppu_frame(), que solo dibuja el PPU: por eso [perf] llegaba a decir que
 * la emulacion costaba 0,05 ms y todo el tiempo se iba a "resto", que en
 * realidad era emulacion sin medir. */
static double s_hm_emu_ms = 0.0;
static double s_sdd1_ms_prev = 0.0;
static int s_hud_on = -1;
static Uint64 s_hud_prev = 0;
static Uint64 s_hud_t0 = 0;
static Uint64 s_hud_t1 = 0;

/* Dibuja el HUD dentro de la imagen y, con SNESRECOMP_PERF / SNESRECOMP_HOT,
 * publica el reparto del tiempo de este bucle de host.
 *
 * `ciclo` (el numero que va al HUD y al disparador de captura) es el delta
 * entre dos HmDraw, o sea el bucle ENTERO: emulacion + presentacion +
 * SDL_Delay. Con eso no se puede decir donde se ha ido el tiempo, que es justo
 * lo que hace falta para atacar un bajon de frames, asi que se separa:
 *
 *   emu   = dentro de RtlRunFrame()             (la emulacion)
 *   draw  = dentro de draw_ppu_frame()          (rasterizar el PPU)
 *   resto = presentacion + SDL_Delay + eventos  (el ritmo de host)
 *   loop  = ciclo, el total
 *
 * OJO con el orden: la cronometria y [perf]/[hot] van ANTES del gate del HUD.
 * Estaban colgados de el, asi que SNESRECOMP_PERF=1 sin SNESRECOMP_HUD=1 no
 * imprimia nada y era facil concluir que no habia coste de emulacion.
 */
static void HmDraw(uint8_t *px, int width, int frame_invitado, int fps) {
    if (s_hud_on < 0) {
        const char *e = getenv("SNESRECOMP_HUD");
        s_hud_on = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    if (s_hot_on < 0) {
        const char *e = getenv("SNESRECOMP_HOT");
        s_hot_on = (e && e[0] && e[0] != '0') ? 1 : 0;
        const char *m = getenv("SNESRECOMP_HOT_MS");
        if (m && m[0]) { double v = atof(m); if (v > 0.0) s_hot_ms = v; }
        const char *d = getenv("SNESRECOMP_HOT_DIR");
        if (d && d[0]) s_hot_dir = d;
    }

    const Uint64 ahora = SDL_GetPerformanceCounter();
    const double freq = (double)SDL_GetPerformanceFrequency();
    const double ciclo = s_hud_prev ? (double)(ahora - s_hud_prev) * 1000.0 / freq : 0.0;
    const double draw  = (s_hud_t1 > s_hud_t0)
                       ? (double)(s_hud_t1 - s_hud_t0) * 1000.0 / freq : 0.0;
    s_hud_prev = ahora;

    /* Coste del descompresor del S-DD1 en ESTE fotograma. La pantalla en negro
     * del arranque y el menu a 48 FPS son esto: el invitado descomprime bloques
     * y nosotros los descomprimimos de verdad en el host. Sin este campo no se
     * puede separar "el invitado espera al S-DD1" de "el host tarda en
     * descomprimir".
     *
     * El delta se calcula UNA vez aqui y lo consumen tanto [perf] como el log
     * de bajones. Antes lo hacia [perf] sobre s_sdd1_ms_prev, que solo avanza
     * si [perf] esta activo: con el log de bajones puesto y [perf] apagado el
     * valor habria crecido de forma monotona en vez de ser el coste de un
     * fotograma.
     *
     * Y solo se consulta si alguien lo va a usar: pedir el perfil cuesta una
     * llamada por fotograma y no tiene sentido pagarla con todo apagado. */
    uint64_t sdd1_blocks = 0, sdd1_bytes = 0; double sdd1_total = 0.0;
    double sdd1_ms = 0.0;
    { static int _perf_want = -1; static int _ev_want = -1;
      extern int EvLogEnabled(void);
      if (_perf_want < 0) {
          const char *e = getenv("SNESRECOMP_PERF");
          _perf_want = (e && e[0] && e[0] != '0') ? 1 : 0;
      }
      if (_ev_want < 0) _ev_want = EvLogEnabled();
      if (_perf_want || _ev_want) {
          void sdd1_prof_get(uint64_t*, uint64_t*, double*);
          sdd1_prof_get(&sdd1_blocks, &sdd1_bytes, &sdd1_total);
          sdd1_ms = sdd1_total - s_sdd1_ms_prev;
          s_sdd1_ms_prev = sdd1_total;
      }
    }

    { static int _perf = -1;
      if (_perf < 0) {
          const char *e = getenv("SNESRECOMP_PERF");
          _perf = (e && e[0] && e[0] != '0') ? 1 : 0;
      }
      if (_perf) {
          extern int snes_frame_counter;
          const double emu = s_hm_emu_ms;
          /* sdd1_ms / sdd1_total ya se han calculado arriba, una sola vez. */
          fprintf(stderr,
                  "[perf] h=%d g=%d loop=%.2f emu=%.2f draw=%.2f resto=%.2f "
                  "sdd1=%.2f sdd1Tot=%.0f sdd1Bytes=%llu sdd1Blocks=%llu\n",
                  snes_frame_counter, frame_invitado, ciclo, emu, draw,
                  ciclo - emu - draw, sdd1_ms, sdd1_total,
                  (unsigned long long)sdd1_bytes,
                  (unsigned long long)sdd1_blocks);
      }
    }

    /* SNESRECOMP_HOT_ALL=1 captura en CADA fotograma rojo, no solo en el
     * flanco de subida. El disparo por flanco servia para ver "cuantos bajones
     * hay", pero si el fotograma 1 ya va lento solo sale una captura y el resto
     * del analisis forense se queda sin imagen. Con HOT_ALL se guarda cada uno.
     */
    static unsigned char lento_ya_contado[0x10000];
    static int _hot_all = -1;
    if (_hot_all < 0) {
        const char *e = getenv("SNESRECOMP_HOT_ALL");
        _hot_all = (e && e[0] && e[0] != '0') ? 1 : 0;
    }
    const int lento = (ciclo > s_hot_ms);
    /* Log por evento de BAJON: se pasa el MISMO `lento` que decide el color de
     * las lineas siguientes, para que el log y el rojo no puedan discrepar.
     * evlog.c guarda un registro por fotograma en un anillo y solo abre un
     * fichero cuando este booleano pasa a true, volcando los fotogramas
     * anteriores que ya tenia. Fuera de un bajon no escribe nada. */
    { extern int EvLogEnabled(void);
      if (EvLogEnabled()) {
          extern void EvLogFrame(double, double, double, double, int, int, int);
          EvLogFrame(ciclo, s_hm_emu_ms, draw, sdd1_ms, fps, frame_invitado, lento);
      } }
    if (s_hot_on) {
        if (lento && (_hot_all || !s_hot_edge)) {
            char path[1024];
            snprintf(path, sizeof path, "%s/f%06d.bmp", s_hot_dir,
                     frame_invitado);
            HmEnsureDir(s_hot_dir);
            HmSaveBmp(px, width * 4, width, 224, path);
            if (!lento_ya_contado[frame_invitado & 0xFFFF]) {
                lento_ya_contado[frame_invitado & 0xFFFF] = 1;
                s_hot_n++;
            }
            fprintf(stderr,
                    "[hot] f=%d ciclo=%.2fms (umbral %.1f) emu=%.2fms "
                    "fps=%d -> %s  #%d\n",
                    frame_invitado, ciclo, s_hot_ms, s_hm_emu_ms, fps, path,
                    s_hot_n);
        } else if (!lento && s_hot_n && (frame_invitado % 600) == 0) {
            fprintf(stderr, "[hot] f=%d acumulado=%d\n", frame_invitado, s_hot_n);
        }
    }
    s_hot_edge = lento;

    if (!s_hud_on) return;

    char buf[72];
    snprintf(buf, sizeof buf, "F%d C%.1f D%.1f %dFPS",
             frame_invitado, ciclo, draw, fps);
    const int w = 4 * (int)strlen(buf) + 4;
    const int h = 9;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            HmPutPx(px, width * 4, x + 2, y + 2, 0x000000u);
    /* rojo si el ciclo se pasa del presupuesto de 60 fps, blanco si no */
    HmText(px, width * 4, 4, 4, buf, ciclo > 18.0 ? 0xFF0000u : 0xFFFFFFFFu);
}

static void DrawPpuFrameWithPerf(int present) {
    int drawable_width = 0, drawable_height = 0;
    if (g_renderer_funcs.GetOutputSize)
        g_renderer_funcs.GetOutputSize(&drawable_width, &drawable_height);
    if (drawable_width <= 0 || drawable_height <= 0)
        SDL_GetWindowSize(g_window, &drawable_width, &drawable_height);
    if (drawable_width > 0 && drawable_height > 0) {
        g_last_drawable_width = drawable_width;
        g_last_drawable_height = drawable_height;
    } else {
        drawable_width = g_last_drawable_width;
        drawable_height = g_last_drawable_height;
    }

    int width = 256;
    int ws_extra = 0;
    g_snes_width = width;
    g_ws_extra = ws_extra;
    g_ws_active = g_ws_extra != 0;

    uint32 render_flags = g_ppu_render_flags;
    if (g_ws_active)
        render_flags |= kPpuRenderFlags_NewRenderer;

    /* Render PPU to g_my_pixels, then upload to the SDL texture. */
    extern Ppu *g_ppu;
    PpuBeginDrawing(g_ppu, g_my_pixels, (size_t)width * 4, render_flags);
    PpuSetExtraSpace(g_ppu, (uint8)g_ws_extra);
    s_hud_t0 = SDL_GetPerformanceCounter();
    g_rtl_game_info->draw_ppu_frame();
    s_hud_t1 = SDL_GetPerformanceCounter();
    { extern int snes_frame_counter; HmDraw(g_my_pixels, width, snes_frame_counter, g_curr_fps); }

    if (!present)
        return;

    /* Lock the SDL texture, copy the rendered frame into it, and present. */
    uint8 *tex_pixels = NULL;
    int tex_pitch = 0;
    bool draw_started = false;
    if (g_renderer_funcs.BeginDraw) {
        g_renderer_funcs.BeginDraw(width, 224, &tex_pixels, &tex_pitch);
        draw_started = (tex_pixels != NULL);
    }
    if (draw_started && tex_pixels) {
        /* Copy g_my_pixels into the locked texture row by row. */
        size_t row_bytes = (size_t)width * 4;
        for (int y = 0; y < 224; y++)
            memcpy(tex_pixels + (size_t)y * tex_pitch,
                   g_my_pixels + (size_t)y * row_bytes, row_bytes);
    }
    if (draw_started && g_renderer_funcs.EndDraw)
        g_renderer_funcs.EndDraw();
}

static SDL_mutex *g_audio_mutex;
static uint8 *g_audiobuffer, *g_audiobuffer_cur, *g_audiobuffer_end;
static int g_frames_per_block;
static uint8 g_audio_channels;
static SDL_AudioDeviceID g_audio_device;
#if SNESRECOMP_SDL3
static SDL_AudioStream *g_audio_stream;
static uint8 *g_audio_stream_buffer;
static size_t g_audio_stream_buffer_size;
#endif

void RtlApuLock(void) {
    SDL_LockMutex(g_audio_mutex);
}

void RtlApuUnlock(void) {
    SDL_UnlockMutex(g_audio_mutex);
}

static void FillAudioBuffer(Uint8 *stream, int len) {
    static SDL_atomic_t first_cb;
    if (SDL_AtomicCAS(&first_cb, 0, 1))
        host_report_breadcrumb("first audio callback (len=%d)", len);
    /* Guarda de arranque (2026-10-05).
     *
     * Esta funcion la llama el hilo de audio del dispositivo en cuanto se
     * registra el get-callback, y ese hilo no espera a que el hilo principal
     * termine el arranque. Con el orden anterior de las asignaciones habia una
     * ventana en la que el anillo todavia no existia, con DOS fallos distintos:
     *   - g_frames_per_block > 0 y g_audiobuffer == NULL: RtlRenderAudio
     *     escribe con out == NULL y rtl_render_native() revienta con SEH
     *     (desplazamiento de modulo 0x48A3, el mismo del crash espontaneo).
     *   - g_frames_per_block == 0: rtl_render_native() hace
     *     `if (frames <= 0) return;` sin escribir, g_audiobuffer_end sigue
     *     apuntando a NULL y el `while (len != 0)` de mas abajo consume
     *     n = min(len, 0) = 0 para siempre: cuelgue en vez de crash.
     * El reordenamiento del arranque deja la ventana cerrada; esta guarda es
     * la red de seguridad para cualquier otro camino que entre antes de
     * tiempo. Se devuelve silencio, que es lo que el dispositivo recibiria de
     * todas formas mientras el anillo se esta llenando. */
    if (!g_audiobuffer || len <= 0) {
        if (stream && len > 0) memset(stream, 0, (size_t)len);
        return;
    }
    if (!snesrecomp_sdl_lock_mutex(g_audio_mutex)) Die("Mutex lock failed!");
    while (len != 0) {
        if (g_audiobuffer_end - g_audiobuffer_cur == 0) {
            RtlRenderAudio((int16 *)g_audiobuffer, g_frames_per_block, g_audio_channels);
            g_audiobuffer_cur = g_audiobuffer;
            g_audiobuffer_end = g_audiobuffer + g_frames_per_block * g_audio_channels * sizeof(int16);
        }
        int n = IntMin(len, g_audiobuffer_end - g_audiobuffer_cur);
        /* Sonda de salida REAL del dispositivo (dev, SNESRECOMP_PCM_DUMP=<path>):
         * vuelca los bytes exactos que se entregan al dispositivo, para poder
         * separar "el motor entrega silencio" de "el motor entrega audio y no
         * se oye". S16LE entrelazado al ritmo del dispositivo. Inerte sin la
         * variable. */
        {
            static FILE *s_pcm_dump = NULL;
            static int s_pcm_dump_init = 0;
            if (!s_pcm_dump_init) {
                s_pcm_dump_init = 1;
                const char *p = getenv("SNESRECOMP_PCM_DUMP");
                if (p && *p) s_pcm_dump = fopen(p, "wb");
            }
            if (s_pcm_dump) { fwrite(g_audiobuffer_cur, 1, (size_t)n, s_pcm_dump); fflush(s_pcm_dump); }
        }
        if (g_sdl_audio_mixer_volume == SNESRECOMP_SDL_MIX_MAXVOLUME) {
            memcpy(stream, g_audiobuffer_cur, n);
        } else {
            SDL_memset(stream, 0, n);
#if SNESRECOMP_SDL3
            SDL_MixAudio(stream, g_audiobuffer_cur, SDL_AUDIO_S16, n,
                        (float)g_sdl_audio_mixer_volume / SNESRECOMP_SDL_MIX_MAXVOLUME);
#else
            SDL_MixAudioFormat(stream, g_audiobuffer_cur, AUDIO_S16, n,
                            g_sdl_audio_mixer_volume);
#endif
        }
        g_audiobuffer_cur += n;
        stream += n;
        len -= n;
    }
    SDL_UnlockMutex(g_audio_mutex);
}

#if SNESRECOMP_SDL3
static void SDLCALL AudioStreamCallback(
    void *userdata, SDL_AudioStream *stream, int additional_amount,
    int total_amount) {
    (void)userdata;
    (void)total_amount;
    if (additional_amount <= 0) return;
    if ((size_t)additional_amount > g_audio_stream_buffer_size) {
        uint8 *resized = (uint8 *)realloc(g_audio_stream_buffer, additional_amount);
        if (!resized) return;
        g_audio_stream_buffer = resized;
        g_audio_stream_buffer_size = (size_t)additional_amount;
    }
    FillAudioBuffer(g_audio_stream_buffer, additional_amount);
    SDL_PutAudioStreamData(stream, g_audio_stream_buffer, additional_amount);
}
#else
static void SDLCALL AudioCallback(void *userdata, Uint8 *stream, int len) {
    (void)userdata;
    FillAudioBuffer(stream, len);
}
#endif

static void SetAudioPaused(bool paused) {
#if SNESRECOMP_SDL3
    if (g_audio_stream) {
        if (paused) SDL_PauseAudioStreamDevice(g_audio_stream);
        else SDL_ResumeAudioStreamDevice(g_audio_stream);
    }
#else
    if (g_audio_device) SDL_PauseAudioDevice(g_audio_device, paused);
#endif
}

static SDL_Renderer *g_renderer;
static SDL_Texture *g_texture;
static SDL_Rect g_sdl_renderer_rect;
static SDL_Rect g_sdl_present_rect;

static bool SdlRenderer_Init(SDL_Window *window) {
    if (g_config.shader)
        fprintf(stderr, "Warning: Shaders are supported only with the OpenGL backend\n");

    bool want_software = g_config.output_method == kOutputMethod_SDLSoftware;
    SDL_Renderer *renderer = snesrecomp_sdl_create_renderer(
        g_window, want_software, true);
    if (renderer == NULL) {
        printf("Failed to create renderer: %s\n", SDL_GetError());
        return false;
    }
    if (kDebugFlag) {
        const char *name = snesrecomp_sdl_renderer_name(renderer);
        printf("Renderer: %s (vsync=%d)\n", name ? name : "(unknown)",
                snesrecomp_sdl_get_render_vsync(renderer));
    }
    g_renderer = renderer;

    int tex_mult = 1;
    g_texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING,
                                256 * tex_mult, 224 * tex_mult);
    if (g_texture == NULL) {
        printf("Failed to create texture: %s\n", SDL_GetError());
        return false;
    }
    snesrecomp_sdl_set_texture_opaque(g_texture);
    snesrecomp_sdl_set_texture_linear(g_texture, g_config.linear_filtering);
    return true;
}

static void SdlRenderer_Destroy(void) {
    SDL_DestroyTexture(g_texture);
    SDL_DestroyRenderer(g_renderer);
}

static void SdlRenderer_GetOutputSize(int *width, int *height) {
    if (!snesrecomp_sdl_get_render_output_size(g_renderer, width, height)) {
        *width = 0;
        *height = 0;
    }
}

static void SdlRenderer_BeginDraw(int width, int height, uint8 **pixels, int *pitch) {
    int texture_width, texture_height;
    snesrecomp_sdl_get_texture_size(g_texture, &texture_width, &texture_height);
    if (texture_width != width || texture_height != height) {
        SDL_DestroyTexture(g_texture);
        g_texture = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_ARGB8888,
                                    SDL_TEXTUREACCESS_STREAMING, width, height);
        if (!g_texture) Die("SDL widescreen texture allocation failed");
    }
    snesrecomp_sdl_set_texture_opaque(g_texture);
    int output_width = 0, output_height = 0;
    SdlRenderer_GetOutputSize(&output_width, &output_height);
    /* Letterbox the SNES frame into the output rect. Star Ocean is rendered
     * at native 256x224 (no widescreen support), so this is a plain
     * aspect-preserving fit centered on the output surface. */
    if (g_config.ignore_aspect_ratio || output_width <= 0 || output_height <= 0) {
      g_sdl_present_rect.x = 0;
      g_sdl_present_rect.y = 0;
      g_sdl_present_rect.w = output_width;
      g_sdl_present_rect.h = output_height;
    } else {
      double scale = (double)output_width / width < (double)output_height / height
          ? (double)output_width / width : (double)output_height / height;
      int w = (int)(width * scale);
      int h = (int)(height * scale);
      g_sdl_present_rect.w = w;
      g_sdl_present_rect.h = h;
      g_sdl_present_rect.x = (output_width - w) / 2;
      g_sdl_present_rect.y = (output_height - h) / 2;
    }
    g_sdl_renderer_rect.w = width;
    g_sdl_renderer_rect.h = height;
    if (!snesrecomp_sdl_lock_texture(g_texture, &g_sdl_renderer_rect,
                                    (void **)pixels, pitch)) {
        printf("Failed to lock texture: %s\n", SDL_GetError());
        return;
    }
}

static void SdlRenderer_EndDraw(void) {
    SDL_UnlockTexture(g_texture);
    snesrecomp_sdl_render_texture(g_renderer, g_texture, &g_sdl_renderer_rect,
                    &g_sdl_present_rect);
    SDL_RenderPresent(g_renderer);
}

static const struct RendererFuncs kSdlRendererFuncs = {
    &SdlRenderer_Init,
    &SdlRenderer_Destroy,
    &SdlRenderer_GetOutputSize,
    &SdlRenderer_BeginDraw,
    &SdlRenderer_EndDraw,
};

void MkDir(const char *s) {
#if defined(_WIN32)
    _mkdir(s);
#else
    mkdir(s, 0755);
#endif
}

#include <signal.h>
#include "cpu_state.h"
#include "cpu_trace.h"
#include "post_mortem.h"
extern uint8_t g_ram[0x20000];
static void crash_handler(int sig) {
    extern const char *g_last_recomp_func;
    extern void RecompStackDump(void);
    fprintf(stderr, "\n*** CRASH (signal %d) in recomp func: %s ***\n",
            sig, g_last_recomp_func ? g_last_recomp_func : "(unknown)");
    RecompStackDump();
    cpu_trace_dump_dbpb("CRASH -- DB/PB mutations");
    cpu_trace_dump_recent("CRASH -- main trace ring", 256);
    fflush(stderr);
    recomp_post_mortem_dump("signal", NULL);
    _exit(128 + sig);
}

#ifdef _WIN32
#include <windows.h>
static LONG WINAPI seh_handler(EXCEPTION_POINTERS* info) {
    extern const char *g_last_recomp_func;
    extern void RecompStackDump(void);
    DWORD code = info->ExceptionRecord->ExceptionCode;
    void* addr = info->ExceptionRecord->ExceptionAddress;
    fprintf(stderr, "\n*** SEH CRASH code=0x%08lX at %p, last recomp func: %s ***\n",
            code, addr, g_last_recomp_func ? g_last_recomp_func : "(unknown)");
    if (code == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR kind = info->ExceptionRecord->ExceptionInformation[0];
        ULONG_PTR fault_addr = info->ExceptionRecord->ExceptionInformation[1];
        fprintf(stderr, "    access violation: %s at 0x%p\n",
                kind == 0 ? "read" : (kind == 1 ? "write" : "execute"),
                (void*)fault_addr);
    }
    RecompStackDump();
    cpu_trace_dump_dbpb("SEH CRASH -- DB/PB mutations");
    cpu_trace_dump_recent("SEH CRASH -- main trace ring", 256);
    fflush(stderr);
    recomp_post_mortem_dump("seh", info);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

static void post_mortem_atexit(void) {
    recomp_post_mortem_dump("atexit", NULL);
}

static const char *AbsolutizePathArg(const char *path, char *buf, size_t size) {
    extern int snesrecomp_abspath(const char *path, char *out, size_t max_len);
    return (path && snesrecomp_abspath(path, buf, size)) ? buf : path;
}

static int RelocateRomToExeDir(char *rom_path, size_t cap) {
    if (!rom_path || !rom_path[0]) return 0;
    const char *base = rom_path;
    for (const char *p = rom_path; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    if (!*base) return 0;

    char dst[1024];
    if (!snesrecomp_exe_dir_path(base, dst, sizeof(dst))) return 0;
#ifdef _WIN32
    if (_stricmp(dst, rom_path) == 0) return 0;
#else
    if (strcmp(dst, rom_path) == 0) return 0;
#endif

    FILE *in = fopen(rom_path, "rb");
    if (!in) return 0;
    /* Skip the copy when the destination already exists with the same size:
     * avoids re-copying the 6MB ROM (and the resulting HDD churn) every launch. */
    {
        FILE *probe = fopen(dst, "rb");
        if (probe) {
            long src_size = -1, dst_size = -1;
            if (fseek(in, 0, SEEK_END) == 0) src_size = ftell(in);
            if (fseek(probe, 0, SEEK_END) == 0) dst_size = ftell(probe);
            fseek(in, 0, SEEK_SET);
            fclose(probe);
            if (src_size >= 0 && src_size == dst_size) {
                snprintf(rom_path, cap, "%s", dst);
                return 1;
            }
        }
    }
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    fclose(in);
    fclose(out);
    if (!ok) { remove(dst); return 0; }

    snprintf(rom_path, cap, "%s", dst);
    printf("[Launcher] Copied ROM into the game directory: %s\n", dst);
    return 1;
}

static void HandleCommand(uint32 j, bool pressed) {
  static const uint8 kKbdRemap[] = { 4, 5, 6, 7, 2, 3, 8, 0, 9, 1, 10, 11 };
  if (j < kKeys_Controls)
    return;

  if (j <= kKeys_Controls_Last) {
    uint32 m = 1 << kKbdRemap[j - kKeys_Controls];
    g_input_state = pressed ? (g_input_state | m) : (g_input_state & ~m);
    return;
  }

  if (j <= kKeys_ControlsP2_Last) {
    uint32 m = 0x1000 << kKbdRemap[j - kKeys_ControlsP2];
    g_input_state = pressed ? (g_input_state | m) : (g_input_state & ~m);
    return;
  }

  if (j == kKeys_Turbo) {
    g_turbo = pressed;
    return;
  }

  if (!pressed)
    return;
  if (j == kKeys_Load + 8) {
    char name[128];
    RtlEnsureSaveDir();
    RtlSaveSlotPath(9, name, sizeof(name));
    debug_server_save_state_file(name);
  } else if (j == kKeys_Load + 9) {
    char name[128];
    RtlEnsureSaveDir();
    RtlSaveSlotPath(9, name, sizeof(name));
    debug_server_load_state_file(name);
  } else if (j <= kKeys_Load_Last) {
    char name[128];
    RtlEnsureSaveDir();
    RtlSaveSlotPath(j - kKeys_Load, name, sizeof(name));
    debug_server_load_state_file(name);
  } else if (j <= kKeys_Save_Last) {
    char name[128];
    RtlEnsureSaveDir();
    RtlSaveSlotPath(j - kKeys_Save, name, sizeof(name));
    debug_server_save_state_file(name);
  } else {
    switch (j) {
    case kKeys_Fullscreen:
      g_win_flags ^= SDL_WINDOW_FULLSCREEN;
      snesrecomp_sdl_set_fullscreen(
          g_window, (g_win_flags & SDL_WINDOW_FULLSCREEN) != 0);
      g_cursor = !g_cursor;
      snesrecomp_sdl_show_cursor(g_cursor != 0);
      break;
    case kKeys_Reset:
      RtlReset(1);
      break;
    case kKeys_Pause: g_paused = !g_paused; break;
    case kKeys_PauseDimmed:
      g_paused = !g_paused;
#ifdef _WIN32
      if (g_paused) {
        SDL_SetRenderDrawBlendMode(g_renderer, SDL_BLENDMODE_BLEND);
#if SNESRECOMP_SDL3
        SDL_SetRenderDrawColor(g_renderer, 0.0f, 0.0f, 0.0f, 159.0f / 255.0f);
#else
        SDL_SetRenderDrawColor(g_renderer, 0, 0, 0, 159);
#endif
        SDL_RenderFillRect(g_renderer, NULL);
        SDL_RenderPresent(g_renderer);
      }
#endif
      break;
    case kKeys_WindowBigger: ChangeWindowScale(1); break;
    case kKeys_WindowSmaller: ChangeWindowScale(-1); break;
    case kKeys_DisplayPerf: g_display_perf ^= 1; break;
    case kKeys_ToggleRenderer:
      g_ppu_render_flags ^= kPpuRenderFlags_NewRenderer;
      printf("New renderer = %x\n", g_ppu_render_flags & kPpuRenderFlags_NewRenderer);
      break;
    case kKeys_VolumeUp:
    case kKeys_VolumeDown: HandleVolumeAdjustment(j == kKeys_VolumeUp ? 1 : -1); break;
    default: assert(0);
    }
  }
}

static void HandleInput(int keyCode, int keyMod, bool pressed) {
  int j = FindCmdForSdlKey(keyCode, (SDL_Keymod)keyMod);
  if (j != 0)
    HandleCommand(j, pressed);
}

static uint32 GetActiveControllers() {
  uint32 ctrl = g_config.has_keyboard_controls;
  ctrl |= g_gamepad[0].joystick_id != -1 ? 1 : 0;
  ctrl |= g_gamepad[1].joystick_id != -1 ? 2 : 0;
  return ctrl << 30;
}

static void OpenOneGamepad(SDL_JoystickID i) {
  if (!SDL_IsGameController(i)) {
    OpenOneJoystick(i);
    return;
  }
  {
    SDL_GameController *controller = SDL_GameControllerOpen(i);
    if (!controller) {
      fprintf(stderr, "Could not open gamepad %d: %s\n", i, SDL_GetError());
      return;
    }

    uint32 joystick_id = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(controller));
    if (GetGamepadInfo(joystick_id)) {
      SDL_GameControllerClose(controller);
      return;
    }

    uint8 scan_order[3] = { SDL_GameControllerGetPlayerIndex(controller), 0, 1 };

    int found_idx = -1;
    for (int i = 0; i < 3; i++) {
      uint8 j = scan_order[i];
      if (j < 2 && g_config.enable_gamepad[j] && (i == 0 || g_gamepad[j].joystick_id == -1)) {
        found_idx = j;
        break;
      }
    }

    printf("Found controller '%s' assigning to player %d\n", SDL_GameControllerName(controller), found_idx + 1);
    if (found_idx >= 0) {
      GamepadInfo *gi = &g_gamepad[found_idx];
      memset(gi, 0, sizeof(GamepadInfo));
      gi->index = found_idx;
      gi->joystick_id = joystick_id;
    }
  }
}

static void OpenOneJoystick(SDL_JoystickID i) {
  if (SDL_IsGameController(i)) return;
  SDL_Joystick *joystick = SDL_JoystickOpen(i);
  if (!joystick) {
    fprintf(stderr, "Could not open raw joystick %d: %s\n", i, SDL_GetError());
    return;
  }
  SDL_JoystickID id = SDL_JoystickInstanceID(joystick);
  if (GetGamepadInfo(id)) { SDL_JoystickClose(joystick); return; }
  int slot = -1;
  for (int j = 0; j < 2; ++j) {
    if (g_config.enable_gamepad[j] && g_gamepad[j].joystick_id == -1) {
      slot = j; break;
    }
  }
  if (slot < 0) { SDL_JoystickClose(joystick); return; }
  GamepadInfo *gi = &g_gamepad[slot];
  memset(gi, 0, sizeof(*gi));
  gi->joystick = joystick;
  gi->raw_joystick = true;
  gi->index = slot;
  gi->joystick_id = id;
  printf("Found unmapped raw joystick '%s' assigning to player %d\n",
         SDL_JoystickName(joystick), slot + 1);
}

static int RemapSdlButton(int button) {
  switch (button) {
  case SDL_CONTROLLER_BUTTON_A: return kGamepadBtn_A;
  case SDL_CONTROLLER_BUTTON_B: return kGamepadBtn_B;
  case SDL_CONTROLLER_BUTTON_X: return kGamepadBtn_X;
  case SDL_CONTROLLER_BUTTON_Y: return kGamepadBtn_Y;
  case SDL_CONTROLLER_BUTTON_BACK: return kGamepadBtn_Back;
  case SDL_CONTROLLER_BUTTON_GUIDE: return kGamepadBtn_Guide;
  case SDL_CONTROLLER_BUTTON_START: return kGamepadBtn_Start;
  case SDL_CONTROLLER_BUTTON_LEFTSTICK: return kGamepadBtn_L3;
  case SDL_CONTROLLER_BUTTON_RIGHTSTICK: return kGamepadBtn_R3;
  case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: return kGamepadBtn_L1;
  case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: return kGamepadBtn_R1;
  case SDL_CONTROLLER_BUTTON_DPAD_UP: return kGamepadBtn_DpadUp;
  case SDL_CONTROLLER_BUTTON_DPAD_DOWN: return kGamepadBtn_DpadDown;
  case SDL_CONTROLLER_BUTTON_DPAD_LEFT: return kGamepadBtn_DpadLeft;
  case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: return kGamepadBtn_DpadRight;
  default: return -1;
  }
}

#ifndef SNESRECOMP_CLEAN_BUILD
/* Dev pad-marker (SNESRECOMP_PAD_MARKER=1): stamp every real controller
 * button press with the current frame. Edge-triggered here in the input
 * event path, so quick taps that per-frame polling would miss are always
 * caught. Used to ask the player to mark drop zones while a replay runs;
 * the presses are never injected into the guest. */
static void pad_marker_stamp(uint32 m) {
  static int s_pm = -1;
  if (s_pm < 0) {
    const char *_e = getenv("SNESRECOMP_PAD_MARKER");
    s_pm = (_e && _e[0] && _e[0] != '0') ? 1 : 0;
  }
  if (s_pm) {
    extern int snes_frame_counter;
    fprintf(stderr, "[padmark] frame=%d mask=%08x\n", snes_frame_counter, m);
  }
}
#endif

/* Set/clear a SNES controller bit from a gamepad source. Mirrors
 * HandleCommand's kKeys_Controls / kKeys_ControlsP2 logic but writes to
 * g_pad_buttons so the per-frame keyboard polling can't clobber gamepad-set
 * bits. Non-controller commands fall through to HandleCommand so things like
 * state save/load on a gamepad button still work. */
static void SetPadButtonOrFallthrough(uint32 j, bool pressed) {
  static const uint8 kKbdRemap[] = { 4, 5, 6, 7, 2, 3, 8, 0, 9, 1, 10, 11 };
  if (j >= kKeys_Controls && j <= kKeys_Controls_Last) {
    uint32 m = 1u << kKbdRemap[j - kKeys_Controls];
    g_pad_buttons = pressed ? (g_pad_buttons | m) : (g_pad_buttons & ~m);
#ifndef SNESRECOMP_CLEAN_BUILD
    if (pressed) pad_marker_stamp(m);
#endif
    return;
  }
  if (j >= kKeys_ControlsP2 && j <= kKeys_ControlsP2_Last) {
    uint32 m = 0x1000u << kKbdRemap[j - kKeys_ControlsP2];
    g_pad_buttons = pressed ? (g_pad_buttons | m) : (g_pad_buttons & ~m);
#ifndef SNESRECOMP_CLEAN_BUILD
    if (pressed) pad_marker_stamp(m);
#endif
    return;
  }
  if (j >= kKeys_ControlsP2 && j <= kKeys_ControlsP2_Last) {
    uint32 m = 0x1000u << kKbdRemap[j - kKeys_ControlsP2];
    g_pad_buttons = pressed ? (g_pad_buttons | m) : (g_pad_buttons & ~m);
    return;
  }
  HandleCommand(j, pressed);
}

static void HandleGamepadInput(GamepadInfo *gi, int button, bool pressed) {
  if (!!(gi->modifiers & (1 << button)) == pressed)
    return;
  gi->modifiers ^= 1 << button;
  if (pressed)
    gi->last_cmd[button] = FindCmdForGamepadButton(button + gi->index * kGamepadBtn_Count, gi->modifiers);
  if (gi->last_cmd[button] != 0)
    SetPadButtonOrFallthrough(gi->last_cmd[button], pressed);
}

static void HandleVolumeAdjustment(int volume_adjustment) {
  g_sdl_audio_mixer_volume = IntMin(
      IntMax(0, g_sdl_audio_mixer_volume +
                    volume_adjustment *
                        (SNESRECOMP_SDL_MIX_MAXVOLUME >> 4)),
      SNESRECOMP_SDL_MIX_MAXVOLUME);
  printf("[SDL mixer volume]=%i\n", g_sdl_audio_mixer_volume);
}

/* Approximates atan2(y, x) normalized to the [0,4) range
 * with a maximum error of 0.1620 degrees. */
static float ApproximateAtan2(float y, float x) {
  uint32 sign_mask = 0x80000000;
  float b = 0.596227f;
  uint32 ux_s = sign_mask & *(uint32 *)&x;
  uint32 uy_s = sign_mask & *(uint32 *)&y;
  float q = (float)((~ux_s & uy_s) >> 29 | ux_s >> 30);
  float bxy_a = b * x * y;
  if (bxy_a < 0.0f) bxy_a = -bxy_a;
  float num = bxy_a + y * y;
  float atan_1q = num / (x * x + bxy_a + num + 0.000001f);
  uint32_t uatan_2q = (ux_s ^ uy_s) | *(uint32 *)&atan_1q;
  return q + *(float *)&uatan_2q;
}

static void HandleGamepadAxisInput(GamepadInfo *gi, int axis, Sint16 value) {
  if (axis == SDL_CONTROLLER_AXIS_LEFTX || axis == SDL_CONTROLLER_AXIS_LEFTY) {
    *(axis == SDL_CONTROLLER_AXIS_LEFTX ? &gi->last_axis_x : &gi->last_axis_y) = value;
    int buttons = 0;
    if (gi->last_axis_x * gi->last_axis_x + gi->last_axis_y * gi->last_axis_y >= g_config.gamepad_deadzone * g_config.gamepad_deadzone) {
      static const uint8 kSegmentToButtons[8] = {
        1 << 4,           // 0 = up
        1 << 4 | 1 << 7,  // 1 = up, right
        1 << 7,           // 2 = right
        1 << 7 | 1 << 5,  // 3 = right, down
        1 << 5,           // 4 = down
        1 << 5 | 1 << 6,  // 5 = down, left
        1 << 6,           // 6 = left
        1 << 6 | 1 << 4,  // 7 = left, up
      };
      uint8 angle = (uint8)(int)(ApproximateAtan2(gi->last_axis_y, gi->last_axis_x) * 64.0f + 0.5f);
      buttons = kSegmentToButtons[(uint8)(angle + 16 + 64) >> 5];
    }
    gi->axis_buttons = buttons;
  } else if ((axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) {
    if (value < 12000 || value >= 16000)  // hysteresis
      HandleGamepadInput(gi, axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT ? kGamepadBtn_L2 : kGamepadBtn_R2, value >= 12000);
  }
}

static const char kDefaultConfigIniContent[] =
  "[General]\n"
  "# Automatically save state on quit and reload on start\n"
  "Autosave = 0\n"
  "\n"
  "# Disable the SDL_Delay that paces each frame (slightly better perf if your\n"
  "# display is set to exactly 60hz; may desync audio on other displays)\n"
  "DisableFrameDelay = 0\n"
  "\n"
  "[Graphics]\n"
  "# Window size (Auto or WidthxHeight)\n"
  "WindowSize = Auto\n"
  "\n"
  "# Fullscreen mode (0=windowed, 1=desktop fullscreen, 2=fullscreen w/mode change)\n"
  "Fullscreen = 0\n"
  "\n"
  "# Window scale (1=100%, 2=200%, 3=300%, etc.)\n"
  "WindowScale = 3\n"
  "\n"
  "# Use the optimized SNES PPU implementation\n"
  "NewRenderer = 1\n"
  "\n"
  "# Use either SDL, SDL-Software, or OpenGL as the output method.\n"
  "OutputMethod = SDL\n"
  "\n"
  "# Don't keep the aspect ratio\n"
  "IgnoreAspectRatio = 0\n"
  "\n"
  "# Display aspect: 4:3 (CRT), 8:7 (square pixels), or 1:1 (square frame)\n"
  "DisplayAspect = 4:3\n"
  "\n"
  "# Set to true to use linear filtering. Gives less crisp pixels.\n"
  "LinearFiltering = 0\n"
  "\n"
  "# Remove the sprite limits per scan line\n"
  "NoSpriteLimits = 1\n"
  "\n"
  "[Sound]\n"
  "EnableAudio = 1\n"
  "AudioFreq = 32040\n"
  "AudioChannels = 2\n"
  "AudioSamples = 512\n"
  "\n"
  "[KeyMap]\n"
  "# This section is for system-level shortcuts (save/load state,\n"
  "# fullscreen, pause, etc.). The 12 SNES controller buttons live\n"
  "# in keybinds.ini next to the executable.\n"
  "Fullscreen = Alt+Return\n"
  "Reset = Ctrl+r\n"
  "Pause = Shift+p\n"
  "PauseDimmed = p\n"
  "Turbo = Tab\n"
  "WindowBigger = Ctrl+Up\n"
  "WindowSmaller = Ctrl+Down\n"
  "VolumeUp = Shift+=\n"
  "VolumeDown = Shift+-\n"
  "Load =      F1,     F2,     F3,     F4,     F5,     F6,     F7,     F8,     F9,     F10\n"
  "Save = Shift+F1,Shift+F2,Shift+F3,Shift+F4,Shift+F5,Shift+F6,Shift+F7,Shift+F8,Shift+F9,Shift+F10\n"
  "\n"
  "[GamepadMap]\n"
  "# Enable each player's gamepad slot.\n"
  "EnableGamepad1 = true\n"
  "EnableGamepad2 = true\n"
  "\n"
  "# Default Xbox-layout mapping. Order matches kKeys_Controls:\n"
  "#   Up, Down, Left, Right, Select, Start, A, B, X, Y, L, R\n"
  "Controls =   DpadUp, DpadDown, DpadLeft, DpadRight, Back, Start, B, A, Y, X, Lb, Rb\n"
  "ControlsP2 = DpadUp, DpadDown, DpadLeft, DpadRight, Back, Start, B, A, Y, X, Lb, Rb\n";

static void EnsureConfigIni(void) {
  FILE *f = fopen("config.ini", "rb");
  if (f) {
    fclose(f);
  } else {
    f = fopen("config.ini", "w");
    if (!f) {
      fprintf(stderr, "Warning: could not write default config.ini\n");
    } else {
      fputs(kDefaultConfigIniContent, f);
      fclose(f);
      printf("[config.ini] Generated default config next to the executable\n");
    }
  }
}

int main(int argc, char** argv) {
#ifndef _WIN32
    signal(SIGSEGV, crash_handler);
#endif
    signal(SIGABRT, crash_handler);
#ifdef _WIN32
    SetUnhandledExceptionFilter(seh_handler);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    atexit(post_mortem_atexit);
    host_report_init("Star Ocean (Japan)", "dev");
    cpu_trace_init();
    cpu_trace_arm_default_watches();
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
#ifdef __SWITCH__
    SwitchImpl_Init();
#endif
    argc--, argv++;
    const char *config_file = NULL;
    if (argc >= 2 && strcmp(argv[0], "--config") == 0) {
        static char config_abs[1024];
        config_file = AbsolutizePathArg(argv[1], config_abs, sizeof(config_abs));
        argc -= 2, argv += 2;
    }
    int start_paused = 0;
    if (argc >= 1 && strcmp(argv[0], "--paused") == 0) {
        start_paused = 1;
        argc -= 1, argv += 1;
    }
    const char *script_file = NULL;
    if (argc >= 2 && strcmp(argv[0], "--script") == 0) {
        static char script_abs[1024];
        script_file = AbsolutizePathArg(argv[1], script_abs, sizeof(script_abs));
        argc -= 2, argv += 2;
    }
    const char *framedump_dir = NULL;
    if (argc >= 2 && strcmp(argv[0], "--framedump") == 0) {
        static char framedump_abs[1024];
        framedump_dir = AbsolutizePathArg(argv[1], framedump_abs, sizeof(framedump_abs));
        argc -= 2, argv += 2;
    }
    int force_launcher = 0;
    if (argc >= 1 && strcmp(argv[0], "--launcher") == 0) {
        force_launcher = 1;
        argc -= 1, argv += 1;
    }
    if (argc >= 1 && argv[0] && argv[0][0] != '-' && argv[0][0] != '\0') {
        static char rom_abs[1024];
        argv[0] = (char *)AbsolutizePathArg(argv[0], rom_abs, sizeof(rom_abs));
    }

    {
        extern int snesrecomp_anchor_to_exe_dir(void);
        int anchored = snesrecomp_anchor_to_exe_dir();
        host_report_breadcrumb("exe-dir anchor: %s",
                            anchored ? "ok" : "declined (cwd stays authoritative)");
    }

    {
        /* Passive input logger: only records (frame, joypad-state) changes when
         * SNESRECOMP_INPUT_LOG points at a file. Never overrides the keyboard. */
        const char *input_log_path = getenv("SNESRECOMP_INPUT_LOG");
        if (input_log_path && *input_log_path) {
            input_log_clock_init();
            /* "a" (anexa) es el default porque el grabador tiene que poder
             * partirse sin perder lo ya escrito. Pero anexar dos partidas en
             * el mismo fichero las concatena y la segunda empieza en un reloj
             * MENOR que el final de la primera: las claves dejan de ser
             * monotonas y el reproductor, que las busca por dicotomia, devuelve
             * una mascara arbitraria en vez de fallar. Por eso existe
             * SNESRECOMP_INPUT_LOG_TRUNCATE, que es lo que usa
             * `tools/input_rec.py record --fuerza` (y solo eso). */
            int truncar = 0;
            {
                const char *tr = getenv("SNESRECOMP_INPUT_LOG_TRUNCATE");
                truncar = (tr && *tr && strcmp(tr, "0") != 0);
            }
            g_input_log = fopen(input_log_path, truncar ? "w" : "a");
            if (truncar)
                fprintf(stderr, "[inputlog] TRUNCATE: %s (modo 'w')\n",
                        input_log_path);
            /* Cabecera auto-descriptiva SOLO si el fichero queda vacio: el
             * grabador abre en modo "a" (dos partidas consecutivas se anexan) y
             * `replay_load` ya salta las lineas que no parsean como numero, de
             * modo que la cabecera no molesta a ningun reproductor.
             *
             * El tamano se mide con fseek/ftell y NO con un `ftell(...) == 0`
             * directamente despues del fopen: en modo "a" el CRT de MSVC
             * devuelve 0 nada mas abrir, y ese 0 seeria un "esta vacio" falso,
             * con lo que anexar a un guion existente le anteponia una SEGUNDA
             * cabecera en mitad del fichero. No rompe a `replay_load`, pero
             * desorienta a `check` y es justo la marca que sirve para separar
             * dos partidas pegadas. En modo "a" toda escritura va al final
             * igual, asi que repositionar no cambia nada. */
            {
                long ya = -1;
                if (g_input_log && fseek(g_input_log, 0, SEEK_END) == 0)
                    ya = ftell(g_input_log);
                if (g_input_log && ya == 0)
                    fprintf(g_input_log, "# clock: %s\n# grabado por StarOcean "
                            "(SNESRECOMP_INPUT_LOG); '<clave> <mascara hex>', "
                            "orden $4218\n", input_log_clock_name());
            }
            /* Un fopen fallido aqui es la PEOR falla posible del grabador: el
             * motor sigue jugando con normalidad y no avisa de nada, asi que
             * al cerrar la ventana aparece un guion vacio (o ninguno) y se
             * pierde la partida sin ningun sintoma. La causa tipica es una ruta
             * relativa, porque aqui el cwd es build-dev/Release y no el del
             * proyecto. Se dice en voz alta y con codigo 3, no se sigue. */
            if (!g_input_log) {
                char resuelto[1024];
                fprintf(stderr, "[inputlog] FATAL: no puedo abrir '%s' para "
                                "grabar; lo he resuelto como '%s'. La causa "
                                "tipica es una ruta RELATIVA: aqui el cwd es "
                                "la carpeta del ejecutable, no la del "
                                "proyecto. Usa una ruta ABSOLUTA.\n",
                        input_log_path, AbsolutizePathArg(input_log_path, resuelto, sizeof resuelto));
                exit(3);
            }
        }
        const char *replay_path = getenv("SNESRECOMP_REPLAY_FILE");
        if (replay_path && *replay_path)
            replay_load(replay_path);
    }

    if (!config_file)
        EnsureConfigIni();
    static char config_exe_path[1024];
    if (!config_file &&
        snesrecomp_exe_dir_path("config.ini", config_exe_path, sizeof(config_exe_path)))
        config_file = config_exe_path;
    ParseConfigFile(config_file);
    g_active_config_file = config_file;
    {
        FILE *f_local = fopen("config.local.ini", "rb");
        if (f_local) {
            fclose(f_local);
            ParseConfigFile("config.local.ini");
        }
    }
    host_report_breadcrumb(
        "config parsed: output=%d new_renderer=%d scale=%d fullscreen=%d "
        "audio=%d freq=%d samples=%d skip_launcher=%d",
        g_config.output_method, g_config.new_renderer, g_config.window_scale,
        g_config.fullscreen, g_config.enable_audio, g_config.audio_freq,
        g_config.audio_samples, g_config.skip_launcher);

    static char rom_path_buf[512];
    int mods_ready = 0;
    {
        int rom_resolved_by_launcher = 0;
        static const uint8_t kSoRomSha256[32] = {
            0xEF, 0xAE, 0x37, 0xBE, 0x83, 0x2D, 0x0E, 0xA1,
            0x49, 0x07, 0x84, 0xD5, 0x7B, 0xEF, 0x00, 0x76,
            0x1A, 0x8B, 0xF0, 0xB5, 0xBC, 0xEF, 0x9C, 0x23,
            0xF5, 0x58, 0xE0, 0x63, 0x44, 0x1C, 0x38, 0x76
        };
        static const char *const kSoRomSha1Hex[1] = {
            "a616ee3466256482bc0adc11f1fda7c30e66ef8d"
        };

#if defined(SNES_LAUNCHER) || defined(RECOMP_LAUNCHER)
        int headless = start_paused || (script_file != NULL) || (framedump_dir != NULL);
        int have_positional = (argc >= 1 && argv[0] && argv[0][0] != '-' && argv[0][0] != '\0');
        const char *no_launcher = getenv("SNESRECOMP_NO_LAUNCHER");
        int want_launcher = !headless && !have_positional && !(no_launcher && *no_launcher);

        if (want_launcher && g_config.skip_launcher && !force_launcher) {
            char cached[512]; cached[0] = '\0';
            if (snesrecomp_rom_cache_read(cached, sizeof(cached))) {
                FILE *probe = fopen(cached, "rb");
                if (probe) {
                    fclose(probe);
                    snprintf(rom_path_buf, sizeof(rom_path_buf), "%s", cached);
                    rom_resolved_by_launcher = 1;
                    want_launcher = 0;
                    host_report_breadcrumb("launcher skipped (SkipLauncher=1, cached rom)");
                }
            }
        }

        if (want_launcher) {
            host_report_breadcrumb("launcher: opening GUI");
#if defined(RECOMP_LAUNCHER)
            RecompLauncherCSettings ls;
            memset(&ls, 0, sizeof(ls));
            ls.output_method = g_config.output_method;
            ls.window_scale = g_config.window_scale ? g_config.window_scale : 2;
            ls.fullscreen = g_config.fullscreen;
            ls.ignore_aspect = g_config.ignore_aspect_ratio;
            ls.linear_filter = g_config.linear_filtering;
            ls.widescreen = g_config.widescreen;
            ls.enable_audio = g_config.enable_audio;
            ls.audio_freq = g_config.audio_freq;
            ls.volume = 100;
            ls.player_src[0] = g_config.enable_gamepad[0] ? 2 : 1;
            ls.player_src[1] = g_config.enable_gamepad[1] ? 2 : 0;
            ls.deadzone[0] = ls.deadzone[1] = g_config.gamepad_deadzone * 100 / 32767;
            ls.skip_launcher = g_config.skip_launcher;
            ls.msu1_enabled = 0;

            char init_rom[512]; init_rom[0] = '\0';
            snesrecomp_rom_cache_read(init_rom, sizeof(init_rom));

            RecompLauncherCGameInfo gi;
            memset(&gi, 0, sizeof(gi));
            launcher_profile_apply("snes", &gi);
            gi.name = "Star Ocean";
            gi.region = "Japan";
            gi.sram_path = "saves/save.srm";
            gi.expected_crc = 0x3DBDFDBF;
            gi.has_expected_crc = 1;
            gi.known_sha256 = &kSoRomSha256;
            gi.num_known_sha256 = 1;
            gi.known_sha1_hex = kSoRomSha1Hex;
            gi.num_known_sha1 = 1;
            gi.num_players = 1;
            gi.msu1_supported = 0;
            gi.config_path = config_file;

            int act = recomp_launcher_run_window(
                "Star Ocean (Japan)", &ls, &gi, ".", init_rom,
                rom_path_buf, sizeof(rom_path_buf));
            host_report_breadcrumb("launcher: action=%d rom=%s", act,
                                   rom_path_buf[0] ? rom_path_buf : "(none)");
            if (act == RECOMP_LAUNCHER_RESULT_QUIT)
                return 0;
            if (act == RECOMP_LAUNCHER_RESULT_LAUNCH && rom_path_buf[0]) {
                g_config.output_method = (uint8)ls.output_method;
                g_config.window_scale = (uint8)ls.window_scale;
                g_config.fullscreen = (uint8)ls.fullscreen;
                g_config.ignore_aspect_ratio = ls.ignore_aspect != 0;
                g_config.linear_filtering = ls.linear_filter != 0;
                g_config.widescreen = ls.widescreen != 0;
                g_config.enable_audio = ls.enable_audio != 0;
                g_config.audio_freq = (uint16)ls.audio_freq;
                g_config.enable_gamepad[0] = ls.player_src[0] == 2;
                g_config.enable_gamepad[1] = ls.player_src[1] == 2;
                g_config.gamepad_deadzone = ls.deadzone[0] * 32767 / 100;
                g_config.skip_launcher = ls.skip_launcher != 0;
                if (config_file) {
                    WriteConfigFile(config_file);
                    ConfigReloadKeyMap(config_file);
                }
                snesrecomp_rom_cache_write(rom_path_buf);
                rom_resolved_by_launcher = 1;
            }
#else
            fprintf(stderr, "GUI launcher not implemented in minimal test build\n");
#endif
        }
#endif

        if (!rom_resolved_by_launcher) {
            char *la_argv[2] = {
                (char *)"so",
                (char *)((argc >= 1 && argv[0]) ? argv[0] : "")
            };
            int la_argc = (la_argv[1][0] != '\0') ? 2 : 1;
            if (!snesrecomp_launcher_resolve_rom_sha256(la_argc, la_argv, rom_path_buf,
                                                        sizeof(rom_path_buf), kSoRomSha256)) {
                return 1;
            }
        }
    }
    if (!start_paused && script_file == NULL && framedump_dir == NULL) {
        if (RelocateRomToExeDir(rom_path_buf, sizeof(rom_path_buf))) {
            snesrecomp_rom_cache_write(rom_path_buf);
        }
    }

    static char *resolved_argv[2];
    resolved_argv[0] = rom_path_buf;
    resolved_argv[1] = NULL;
    argv = resolved_argv;
    argc = 1;
    host_report_breadcrumb("rom resolved: %s", rom_path_buf);

    {
        extern int debug_server_init(int port);
        extern void debug_server_set_ram(uint8_t *ram, uint32_t ram_size);
        if (debug_server_init(13308) == 0) {
#if SNESRECOMP_TRACE
            fprintf(stderr, "[main] Debug server ready on port %d\n", 13308);
#endif
        }
        if (start_paused) {
            debug_server_start_paused();
#if SNESRECOMP_TRACE
            fprintf(stderr, "[main] Started paused -- send 'step N' or 'continue' via TCP\n");
#endif
        }
    }

    g_gamepad[0].joystick_id = g_gamepad[1].joystick_id = -1;
    g_snes_width = 256;
    g_snes_height = 224;
    g_ppu_render_flags = g_config.new_renderer * kPpuRenderFlags_NewRenderer |
        g_config.no_sprite_limits * kPpuRenderFlags_NoSpriteLimits;

    if (g_config.fullscreen == 1)
        g_win_flags ^= SNESRECOMP_SDL_WINDOW_FULLSCREEN_DESKTOP;
    else if (g_config.fullscreen == 2)
        g_win_flags ^= SDL_WINDOW_FULLSCREEN;

    g_current_window_scale = (g_config.window_scale == 0) ? 2 : IntMin(g_config.window_scale, kMaxWindowScale);

    if (g_config.audio_freq < 11025 || g_config.audio_freq > 48000)
        g_config.audio_freq = kDefaultFreq;

    if (g_config.audio_channels < 1 || g_config.audio_channels > 2)
        g_config.audio_channels = kDefaultChannels;

    if (g_config.audio_samples <= 0 || ((g_config.audio_samples & (g_config.audio_samples - 1)) != 0))
        g_config.audio_samples = kDefaultSamples;

    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");

    if (!snesrecomp_sdl_init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMECONTROLLER)) {
        host_report_breadcrumb("SDL_Init FAILED: %s", SDL_GetError());
        printf("Failed to init SDL: %s\n", SDL_GetError());
        return 1;
    }
    host_report_breadcrumb("SDL init ok: video=%s audio=%s",
                        SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "(none)",
                        SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "(none)");

    keybinds_init(NULL);

    bool custom_size = g_config.window_width != 0 && g_config.window_height != 0;
    int window_width = custom_size ? g_config.window_width :
        g_current_window_scale * 256;
    int window_height = custom_size ? g_config.window_height :
        g_current_window_scale * 224;

    if (g_config.output_method == kOutputMethod_OpenGL) {
        g_win_flags |= SDL_WINDOW_OPENGL;
        // OpenGLRenderer_Create(&g_renderer_funcs); // Not implemented in minimal test
    } else {
        g_renderer_funcs = kSdlRendererFuncs;
    }

    uint8 *kRom = NULL;
    uint32 kRom_SIZE = 0;
    if (argv[0]) {
        size_t size;
        kRom = ReadWholeFile(argv[0], &size);
        kRom_SIZE = (uint32)size;
        if (!kRom)
            goto error_reading;
    }
    host_report_breadcrumb("rom loaded: %u bytes", kRom_SIZE);

    extern const RtlGameInfo kSoGameInfo;
    RtlRegisterGame(&kSoGameInfo);
    /* Traza densa por instruccion del estado del invitado (SO_BLOCKTRACE=<fichero>).
     * Instrumentacion de cosim; solo existe si se compilo con
     * SNESRECOMP_BLOCKTRACE=ON (por defecto fuera). */
#if SNESRECOMP_BLOCKTRACE
    { extern void blocktrace_init(void); blocktrace_init(); }
#endif
    Snes *snes = SnesInit(kRom, kRom_SIZE);
    host_report_breadcrumb("SnesInit: %s", snes ? "ok" : "FAILED");
    if (snes == NULL) {
error_reading:;
#ifdef __SWITCH__
        ThrowMissingROM();
#else
        char buf[256];
        snprintf(buf, sizeof(buf), "unable to load rom");
        Die(buf);
#endif
        return 1;
    }

    /* Carga de estado al arrancar (dev, SNESRECOMP_LOAD_STATE=<ruta>): carga
     * el fichero L3SN guardado con Shift+F1..F10 antes del primer frame.
     * Sin esta carga, diagnosticar un punto tardio exige rejugar la pelicula
     * desde el arranque. Inerte sin la variable. No usar junto con replay:
     * el estado ya trae el reloj del invitado del instante guardado. */
    {
        const char *_ls = getenv("SNESRECOMP_LOAD_STATE");
        if (_ls && *_ls) {
            if (debug_server_load_state_file(_ls) != 0) {
                fprintf(stderr, "[loadstate] FATAL: no he podido cargar '%s'; salgo.\n", _ls);
                return 1;
            }
            fprintf(stderr, "[loadstate] estado cargado: %s\n", _ls);
        }
    }

    {
        extern void debug_server_set_ram(uint8_t *ram, uint32_t ram_size);
        debug_server_set_ram(snes->ram, 0x20000);
    }

    g_spc_player = SoSpcPlayer_Create();
    g_spc_player->initialize(g_spc_player);

    if (g_config.enable_audio) {
        g_audio_mutex = SDL_CreateMutex();
        if (!g_audio_mutex) Die("Failed to create audio mutex");

        g_audio_channels = (uint8)g_config.audio_channels;
        size_t audio_buffer_size = g_frames_per_block * g_audio_channels * sizeof(int16);

#if SNESRECOMP_SDL3
        SDL_AudioSpec spec = {0};
        spec.format = SDL_AUDIO_S16;
        spec.channels = g_audio_channels;
        spec.freq = g_config.audio_freq;
        g_audio_stream = SDL_CreateAudioStream(&spec, NULL);
        if (!g_audio_stream) Die("Failed to create audio stream");
        /* SDL3: open the device first, then bind the stream. */
        g_audio_device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec);
        if (!g_audio_device) Die("Failed to open audio device");
        /* Orden de arranque corregido (2026-10-05).
         *
         * SDL_SetAudioStreamGetCallback da permiso al hilo de audio del
         * dispositivo para entrar en AudioStreamCallback -> FillAudioBuffer en
         * cuanto se registre: no espera a que el hilo principal siga. Por eso
         * TODO lo que esa cadena toca se deja listo aqui, antes de enlazar el
         * stream y mucho antes de registrar el callback:
         *   - spec.freq, ya negotiada por SDL_OpenAudioDevice, que es la que
         *     fija el tamano del bloque nativo del motor;
         *   - g_frames_per_block y la tasa de salida del RTL;
         *   - el anillo del motor (g_audiobuffer/_cur/_end), que antes se
         *     asignaba 51 lineas despues del registro del callback;
         *   - el buffer puente del stream.
         * Todo esto es estado del host: la traza del invitado no cambia (medido
         * con SO_BLOCKTRACE antes y despues del parche, md5 identico). */
        g_frames_per_block = (534 * spec.freq + 32040 / 2) / 32040;
        RtlSetAudioOutputRate(spec.freq);
        audio_buffer_size = g_frames_per_block * g_audio_channels * sizeof(int16);
        g_audiobuffer = (uint8 *)malloc(audio_buffer_size * 2);
        if (!g_audiobuffer) Die("Failed to allocate audio buffer");
        g_audiobuffer_cur = g_audiobuffer;
        g_audiobuffer_end = g_audiobuffer;
        g_audio_stream_buffer_size = audio_buffer_size;
        g_audio_stream_buffer = (uint8 *)malloc(g_audio_stream_buffer_size);
        if (!g_audio_stream_buffer) Die("Failed to allocate audio stream buffer");
        if (!SDL_BindAudioStream(g_audio_device, g_audio_stream))
            Die("Failed to bind audio stream to device");
        /* Register a get-callback so SDL3 pulls audio data when the device
         * needs more samples. Without this the stream stays silent.
         * Se registra EL ULTIMO, con el anillo ya asignado. */
        if (!SDL_SetAudioStreamGetCallback(g_audio_stream, AudioStreamCallback, NULL))
            Die("Failed to set audio stream callback");
        /* Cushion inicial del dispositivo (2026-09-29).
         *
         * El productor de audio del motor es el RELOJ DE FRAMES DE INVITADO:
         * apu_runToGuestCycle() entrega exactamente 534 natives por frame
         * emulado (17088 ciclos SPC / 32), o sea 32040 por segundo a 60 fps
         * exactos. El consumidor (este dispositivo) drena a su propio cristal.
         * Con el reloj honesto de 1,0 frames de invitado por frame de host no
         * hay excedente con el que formar colchon, asi que el anillo del DSP
         * empezaba vacio y el callback pedia 534 natives y no habia ninguno:
         * medido con SNESRECOMP_AUDIO_STATS, output_underflows subia
         * exactamente 60/s (una por callback) durante toda la intro, que es
         * SILENCIO aunque el SPC este produciendo. El modelo antiguo sonaba
         * solo porque corria 1,101 frames de invitado por frame de host: el
         * 10% de mas llenaba el anillo. Eso es el defecto de §22, no merito
         * del audio.
         *
         * Aqui se pre-encolan 4 bloques (~67 ms, el mismo colchon objetivo que
         * el servo del propio motor: RTL_AUDIO_TARGET_NATIVES = 2136 = 4x534)
         * de silencio. El dispositivo tarda 67 ms en pedir el primer bloque y
         * el invitado produce 4 frames en ese tiempo: el anillo arranca lleno
         * sin tocar ni un ciclo del invitado (nada de esto es visible para la
         * emulacion: es cola del lado del host). Es determinista y no cambia
         * ningun estado emulado, asi que no afecta al A/B byte-exacto. */
        {
            const size_t lead_frames = (size_t)g_frames_per_block * 4u;
            const size_t lead_bytes = lead_frames * g_audio_channels * sizeof(int16);
            uint8 *lead_silence = (uint8 *)calloc(1, lead_bytes);
            if (lead_silence) {
                SDL_PutAudioStreamData(g_audio_stream, lead_silence, (int)lead_bytes);
                free(lead_silence);
            }
        }
#else
        SDL_AudioSpec want = {0}, have;
        want.freq = g_config.audio_freq;
        want.format = AUDIO_S16;
        want.channels = g_audio_channels;
        want.samples = g_config.audio_samples;
        want.callback = AudioCallback;
        want.userdata = NULL;
        g_audio_device = SDL_OpenAudioDevice(NULL, 0, &want, &have, SDL_AUDIO_ALLOW_FORMAT_CHANGE);
        if (g_audio_device == 0) Die("Failed to open audio device");
        /* One native DSP block is 534 samples at the SPC's true output rate
         * of 32040 Hz. Round the per-block frame count for the device rate.
         * El dispositivo se reanuda DESPUES de asignar el anillo: ese reanudar
         * es lo que arranca el hilo de audio. */
        g_frames_per_block = (534 * have.freq + 32040 / 2) / 32040;
        RtlSetAudioOutputRate(have.freq);
#endif
#if !SNESRECOMP_SDL3
        audio_buffer_size = g_frames_per_block * g_audio_channels * sizeof(int16);
        g_audiobuffer = (uint8 *)malloc(audio_buffer_size * 2);
        if (!g_audiobuffer) Die("Failed to allocate audio buffer");
        g_audiobuffer_cur = g_audiobuffer;
        g_audiobuffer_end = g_audiobuffer;
        SDL_PauseAudioDevice(g_audio_device, 0);
#endif
    }

    if (g_config.output_method == kOutputMethod_OpenGL) {
        // OpenGLRenderer_Create(&g_renderer_funcs); // Not implemented
    } else {
        g_renderer_funcs = kSdlRendererFuncs;
    }

    g_window = snesrecomp_sdl_create_window(kWindowTitle, window_width, window_height, g_win_flags);
    if (!g_window) Die("Failed to create window");

    SDL_SetWindowHitTest(g_window, HitTestCallback, NULL);

    if (!g_renderer_funcs.Initialize(g_window))
        Die("Renderer init failed");

    MkDir("saves");
    RtlReadSram();

    {
#if SNESRECOMP_SDL3
        int njs_count = 0;
        SDL_JoystickID *njs_list = SDL_GetJoysticks(&njs_count);
        printf("[Gamepad] SDL reports %d joystick(s) at startup. enable_gamepad=[%d,%d]\n",
               njs_count, g_config.enable_gamepad[0], g_config.enable_gamepad[1]);
        for (int i = 0; i < njs_count; i++) {
            SDL_JoystickID joy_id = njs_list[i];
            const char *name = SDL_GetJoystickNameForID(joy_id);
            int is_gc = SDL_IsGamepad(joy_id);
            printf("[Gamepad]   #%d name=%s is_game_controller=%d\n",
                   i, name ? name : "(null)", is_gc);
            OpenOneGamepad(joy_id);
        }
        if (njs_count == 0) {
#else
        int njs = SDL_NumJoysticks();
        printf("[Gamepad] SDL reports %d joystick(s) at startup. enable_gamepad=[%d,%d]\n",
               njs, g_config.enable_gamepad[0], g_config.enable_gamepad[1]);
        for (int i = 0; i < njs; i++) {
            const char *name = SDL_JoystickNameForIndex(i);
            int is_gc = SDL_IsGameController(i);
            printf("[Gamepad]   #%d name=%s is_game_controller=%d\n",
                   i, name ? name : "(null)", is_gc);
            OpenOneGamepad(i);
        }
        if (njs == 0) {
#endif
            printf("[Gamepad] No joysticks detected. "
                   "On Windows, plug controller in BEFORE launching, "
                   "or check that XInput drivers are installed.\n");
        }
    }

    uint8 audiopaused = true;
    while (true) {
        uint64 frame_start = SDL_GetPerformanceCounter();

        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            switch (event.type) {
            case SDL_QUIT:
                goto quit;
            case SDL_CONTROLLERDEVICEADDED:
                OpenOneGamepad(SNESRECOMP_SDL_EVENT_DEVICE(event));
                break;
            case SDL_CONTROLLERDEVICEREMOVED: {
                GamepadInfo *gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_DEVICE(event));
                if (gi) {
                    memset(gi, 0, sizeof(GamepadInfo));
                    gi->joystick_id = -1;
                }
                break;
            }
            case SDL_CONTROLLERAXISMOTION: {
                GamepadInfo *gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_AXIS_DEVICE(event));
                if (gi) HandleGamepadAxisInput(gi, SNESRECOMP_SDL_EVENT_AXIS(event), SNESRECOMP_SDL_EVENT_AXIS_VALUE(event));
                break;
            }
            case SDL_CONTROLLERBUTTONDOWN:
            case SDL_CONTROLLERBUTTONUP: {
                GamepadInfo *gi = GetGamepadInfo(SNESRECOMP_SDL_EVENT_BUTTON_DEVICE(event));
                if (gi) {
                    int b = RemapSdlButton(SNESRECOMP_SDL_EVENT_BUTTON(event));
                    if (b >= 0)
                        HandleGamepadInput(gi, b, event.type == SDL_CONTROLLERBUTTONDOWN);
                }
                break;
            }
            case SDL_JOYDEVICEADDED:
                OpenOneJoystick(event.jdevice.which);
                break;
            case SDL_JOYDEVICEREMOVED: {
                GamepadInfo *gi = GetGamepadInfo(event.jdevice.which);
                if (gi) {
                    if (gi->joystick) SDL_JoystickClose(gi->joystick);
                    memset(gi, 0, sizeof(GamepadInfo));
                    gi->joystick_id = -1;
                }
                break;
            }
            case SDL_JOYAXISMOTION: {
                GamepadInfo *gi = GetGamepadInfo(event.jaxis.which);
                if (gi && gi->raw_joystick)
                    HandleGamepadAxisInput(gi, event.jaxis.axis, event.jaxis.value);
                break;
            }
            case SDL_JOYBUTTONDOWN:
            case SDL_JOYBUTTONUP: {
                GamepadInfo *gi = GetGamepadInfo(event.jbutton.which);
                if (gi && gi->raw_joystick && event.jbutton.button < 16) {
                    static const uint8 raw_buttons[] = {
                        kGamepadBtn_A, kGamepadBtn_B, kGamepadBtn_X, kGamepadBtn_Y,
                        kGamepadBtn_Back, kGamepadBtn_Guide, kGamepadBtn_Start,
                        kGamepadBtn_L3, kGamepadBtn_R3, kGamepadBtn_L1, kGamepadBtn_R1,
                        kGamepadBtn_DpadUp, kGamepadBtn_DpadDown,
                        kGamepadBtn_DpadLeft, kGamepadBtn_DpadRight
                    };
                    HandleGamepadInput(gi, raw_buttons[event.jbutton.button],
                                       event.type == SDL_JOYBUTTONDOWN);
                }
                break;
            }
            case SDL_MOUSEWHEEL:
                if (SDL_GetModState() & KMOD_CTRL && event.wheel.y != 0)
                    ChangeWindowScale(event.wheel.y > 0 ? 1 : -1);
                break;
            case SDL_KEYDOWN:
                HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), true);
                break;
            case SDL_KEYUP:
                HandleInput(SNESRECOMP_SDL_EVENT_KEY(event), SNESRECOMP_SDL_EVENT_MOD(event), false);
                break;
#if SNESRECOMP_SDL3
            case SDL_EVENT_WINDOW_RESIZED: {
                int w = event.window.data1;
                int h = event.window.data2;
                if (g_renderer_funcs.GetOutputSize)
                    g_renderer_funcs.GetOutputSize(&w, &h);
                break;
            }
#else
            case SDL_WINDOWEVENT:
                if (event.window.event == SDL_WINDOWEVENT_RESIZED) {
                    int w = event.window.data1;
                    int h = event.window.data2;
                    if (g_renderer_funcs.GetOutputSize)
                        g_renderer_funcs.GetOutputSize(&w, &h);
                }
                break;
#endif
            }
        }

        if (g_paused != audiopaused) {
            audiopaused = g_paused;
            if (g_audio_device)
                SetAudioPaused(audiopaused != 0);
        }

        if (g_paused) {
            SDL_Delay(16);
            continue;
        }

        {
            extern int debug_server_consume_loadstate(void);
            extern int debug_server_consume_savestate(void);
            int ls = debug_server_consume_loadstate();
            if (ls >= 0) {
                char name[128];
                RtlEnsureSaveDir();
                RtlSaveSlotPath(ls, name, sizeof(name));
                debug_server_load_state_file(name);
            }
            int ss = debug_server_consume_savestate();
            if (ss >= 0) {
                char name[128];
                RtlEnsureSaveDir();
                RtlSaveSlotPath(ss, name, sizeof(name));
                debug_server_save_state_file(name);
            }
        }

        // Clear gamepad axis inputs when keyboard directions are pressed
        if (g_input_state & 0xf0)
            g_gamepad[0].axis_buttons = 0;
        if (g_input_state & 0xf0000)
            g_gamepad[1].axis_buttons = 0;

        /* Drive the SNES controller bits in g_input_state from keybinds.ini.
         * config.ini's [KeyMap] still owns system commands; the 12 controller
         * buttons per player come from keybinds.ini. */
        {
            const uint8_t *keys = snesrecomp_sdl_get_keyboard_state();
            uint16_t kb_p1 = keybinds_read_player(keys, 1);
            uint16_t kb_p2 = keybinds_read_player(keys, 2);
            static const uint8 kKb2CtrlsIdx[12] = { 7, 6, 5, 4, 9, 8, 3, 11, 2, 10, 1, 0 };
            for (int i = 0; i < 12; i++) {
                HandleCommand(kKeys_Controls + i, (kb_p1 >> kKb2CtrlsIdx[i]) & 1);
                HandleCommand(kKeys_ControlsP2 + i, (kb_p2 >> kKb2CtrlsIdx[i]) & 1);
            }
        }

#ifndef SNESRECOMP_CLEAN_BUILD
        /* Pad-marker isolation: with SNESRECOMP_PAD_MARKER=1 the real pad
         * buttons are excluded from the guest while a replay runs (presses
         * are stamped by pad_marker_stamp() in the input event path).
         * Inactive without the env var. */
        uint32 pad_btns = g_pad_buttons;
        uint32 pad_marker_active = 0;
        {
            static int s_pm = -1;
            if (s_pm < 0) {
                const char *_e = getenv("SNESRECOMP_PAD_MARKER");
                s_pm = (_e && _e[0] && _e[0] != '0') ? 1 : 0;
            }
            pad_marker_active = (s_pm == 1);
        }
        uint32 inputs = g_input_state |
            (pad_marker_active ? 0 : pad_btns) |
            g_gamepad[0].axis_buttons | g_gamepad[1].axis_buttons << 12;
#else
        uint32 inputs = g_input_state | g_pad_buttons |
            g_gamepad[0].axis_buttons | g_gamepad[1].axis_buttons << 12;
#endif
        if (s_replay_loaded) {
            /* Key the replay on the guest clock when configured: a host frame
             * may cover many guest frames, so host-frame keys land at the
             * wrong guest instant. */
            static long long s_replay_prev_key = 0;
            static int s_replay_have_key = 0;
            static uint16_t s_replay_last_mask = 0;
            static int s_replay_log = -1;
            if (s_replay_log < 0) {
                const char *_e = getenv("SNESRECOMP_REPLAY_LOG");
                s_replay_log = (_e && _e[0] && _e[0] != '0') ? 1 : 0;
            }
            long long rkey = replay_key_now();
            uint16_t rmask = replay_mask_for_key(rkey);
            uint16_t rprev = s_replay_have_key ? replay_mask_for_key(s_replay_prev_key) : 0;
            if (s_replay_log && rmask != s_replay_last_mask) {
                fprintf(stderr,
                        "[replay] hostf=%d key=%lld cpuCyc=%llu master=%llu "
                        "inidisp=%02X mask=%04X\n",
                        snes_frame_counter, rkey,
                        (unsigned long long)g_cpu.cycles,
                        (unsigned long long)g_cpu.master_cycles,
                        g_ppu ? (unsigned)g_ppu->inidisp : 0xFFFFFFFFu,
                        (unsigned)rmask);
            }
            s_replay_prev_key = rkey;
            s_replay_have_key = 1;
            s_replay_last_mask = rmask;
            inputs |= rmask;
            /* Pause once per Up-press transition so the scene change is
             * visible; SDL_Delay only sleeps the host, guest timing is
             * untouched (the phase log still measures real emu cost). */
            if ((rmask & 0x10) && !(rprev & 0x10) && s_replay_up_pause_ms > 0)
                SDL_Delay(s_replay_up_pause_ms);
        }
        if (g_input_log && inputs != g_last_logged_input) {
            long long key = s_input_log_clock == 1 ? (long long)g_cpu.cycles
                         : s_input_log_clock == 2 ? (long long)g_cpu.master_cycles
                         : (long long)snes_frame_counter;
            fprintf(g_input_log, "%lld %08x\n", key, inputs);
            fflush(g_input_log);
            g_last_logged_input = inputs;
        }

        /* ---- Turbo (quick fast-forward) ------------------------------------
         * Interactive: hold Turbo (Tab by default, config.ini [KeyMap]).
         * Automated/headless (inert unless set):
         *   SNESRECOMP_FORCE_TURBO=1      turbo every frame
         *   SNESRECOMP_TURBO_BURST=a,n    turbo only for guest frames [a, a+n)
         * The burst window is keyed on the GUEST frame counter, the same clock
         * the replay file and the [fstate]/[fps] logs use, so a reviewed prefix
         * of a run can be skipped at speed and the frames of interest watched at
         * normal tempo in a single run.
         *
         * Turbo changes HOST pacing only (frame delay, present) plus the audio
         * fast-forward hint; the guest still executes exactly one frame per
         * iteration, so it cannot alter emulated state and frame numbering keeps
         * its meaning for every probe and for the A/B gate. */
        int turbo_present = 1;
        {
            static int s_ft = -1, s_burst_start = -2, s_burst_end = -2;
            extern int snes_frame_counter;
            if (s_ft < 0) {
                const char *_e = getenv("SNESRECOMP_FORCE_TURBO");
                s_ft = (_e && _e[0] && _e[0] != '0') ? 1 : 0;
            }
            if (s_burst_start == -2) {
                const char *_e = getenv("SNESRECOMP_TURBO_BURST");
                int start = -1, count = 0;
                if (_e && sscanf(_e, "%d,%d", &start, &count) == 2 &&
                    start >= 0 && count > 0) {
                    s_burst_start = start;
                    s_burst_end = start + count;
                } else {
                    s_burst_start = s_burst_end = -1;
                }
            }
            if (s_ft)
                g_turbo = 1;
            if (s_burst_start >= 0) {
                if (snes_frame_counter >= s_burst_start &&
                    snes_frame_counter < s_burst_end)
                    g_turbo = 1;
                else if (snes_frame_counter == s_burst_end)
                    g_turbo = 0;
            }
            RtlAudioSetFastForward(g_turbo != 0);
            /* Present one turbo frame in N (default 16): enough to see where the
             * run is, cheap enough not to give the vsync back. 0 = never
             * present (a headless soak pays the vsync on no frame at all). */
            static int s_present_every = -2;
            if (s_present_every == -2) {
                const char *_e = getenv("SNESRECOMP_TURBO_PRESENT_EVERY");
                s_present_every = (_e && _e[0]) ? atoi(_e) : 16;
                if (s_present_every < 0)
                    s_present_every = 0;
            }
            if (g_turbo && s_present_every > 0)
                turbo_present = (snes_frame_counter % s_present_every) == 0;
            else if (g_turbo)
                turbo_present = 0;
        }
#ifndef SNESRECOMP_CLEAN_BUILD
        uint64 t_emu0 = 0, t_emu1 = 0, t_draw1 = 0;
#endif
#ifndef SNESRECOMP_CLEAN_BUILD
        /* Phase timing (dev): SNESRECOMP_PHASE_MS=1 logs avg ms of
         * RtlRunFrame vs DrawPpuFrame every 120 frames to stderr. */
        t_emu0 = SDL_GetPerformanceCounter();
#endif
        RtlRunFrame(inputs |
#ifndef SNESRECOMP_CLEAN_BUILD
                    (pad_marker_active ? 0 : GetActiveControllers()) |
#else
                    GetActiveControllers() |
#endif
                    debug_server_get_controller_inputs() |
                    debug_server_get_controller_active_mask());
#ifndef SNESRECOMP_CLEAN_BUILD
        t_emu1 = SDL_GetPerformanceCounter();
        s_hm_emu_ms = (double)(t_emu1 - t_emu0) * 1000.0 /
                      (double)SDL_GetPerformanceFrequency();
        { extern void debug_server_wait_if_paused(void);
          debug_server_wait_if_paused(); }
        /* Per-frame guest master_cycles (dev): SNESRECOMP_MC_LOG=1 logs
         * "frame master" to stderr — used to A/B the VFF guards (VFF ON vs
         * SNESRECOMP_NO_VBLANK_FF=1 must yield identical masters if every
         * fast-forward is bit-exact). No effect in normal play. */
        { static int s_mc_on = -1;
          if (s_mc_on < 0) s_mc_on = getenv("SNESRECOMP_MC_LOG") ? 1 : 0;
          if (s_mc_on) {
            extern CpuState g_cpu;
            extern int snes_frame_counter;
            fprintf(stderr, "[mc] frame %d master=%llu\n", snes_frame_counter,
                    (unsigned long long)g_cpu.master_cycles);
          } }
#else
        { extern void debug_server_wait_if_paused(void);
          debug_server_wait_if_paused(); }
#endif

        g_snes->disableRender = 0;
        DrawPpuFrameWithPerf(turbo_present);
#ifdef SNESRECOMP_INTERP_PROFILE
        /* Per-function AOT attribution (SNESRECOMP_AOT_PROF, common_cpu_infra.c):
         * frame-end sample so dev windows show which generated function eats
         * the frame. Dumps only when the env var is set; inert otherwise. */
        { extern void aot_prof_frame_end(int);
          extern int snes_frame_counter;
          aot_prof_frame_end(snes_frame_counter); }
#endif
#ifndef SNESRECOMP_CLEAN_BUILD
        t_draw1 = SDL_GetPerformanceCounter();
        {
            static int s_phase_n = 0;
            static double s_phase_emu = 0, s_phase_draw = 0;
            static int s_phase_on = -1;
            if (s_phase_on < 0) s_phase_on = getenv("SNESRECOMP_PHASE_MS") ? 1 : 0;
            if (s_phase_on) {
                s_phase_emu += (double)(t_emu1 - t_emu0) * 1000.0 / SDL_GetPerformanceFrequency();
                s_phase_draw += (double)(t_draw1 - t_emu1) * 1000.0 / SDL_GetPerformanceFrequency();
#ifdef SNESRECOMP_INTERP_PROFILE
                extern void rtl_apu_perf_snapshot(uint64_t *, uint64_t *);
                static uint64_t s_p_apu_ns = 0, s_p_apu_calls = 0;
                uint64_t apu_ns = 0, apu_calls = 0;
                rtl_apu_perf_snapshot(&apu_ns, &apu_calls);
                if (s_phase_n == 0) {
                    s_p_apu_ns = apu_ns; s_p_apu_calls = apu_calls;
                }
#endif
                static int s_phase_int = -1;
                if (s_phase_int < 0) {
                    const char *_e = getenv("SNESRECOMP_PHASE_INTERVAL");
                    s_phase_int = _e && _e[0] ? atoi(_e) : 120;
                    if (s_phase_int < 1) s_phase_int = 1;
                }
                if (++s_phase_n >= s_phase_int) {
#ifdef SNESRECOMP_INTERP_PROFILE
                    double apu_ms = (double)(apu_ns - s_p_apu_ns) / 1e6;
                    fprintf(stderr, "[phase] emu=%.2fms draw=%.2fms total=%.2fms -> %.1f FPS | apuSync=%.2fms(%.0f%% emu,%llu calls)\n",
                            s_phase_emu / s_phase_n, s_phase_draw / s_phase_n,
                            (s_phase_emu + s_phase_draw) / s_phase_n,
                            1000.0 / ((s_phase_emu + s_phase_draw) / s_phase_n),
                            apu_ms,
                            s_phase_emu / s_phase_n > 0 ? 100.0 * apu_ms / (s_phase_emu / s_phase_n) : 0.0,
                            (unsigned long long)(apu_calls - s_p_apu_calls));
                    { static int s_pd_init = 0;
                      static double s_p_bq = 0, s_p_s1 = 0, s_p_dm = 0, s_p_ac = 0, s_p_pp = 0, s_p_aq = 0;
                      static double s_p_uw = 0, s_p_us = 0, s_p_ub = 0;
                      static uint64_t s_p_aq_c = 0, s_p_aq_cy = 0;
                      extern uint64_t bridgeq_prof_calls, apucyc_prof_calls;
                      extern double bridgeq_prof_ms, sdd1_prof_ms, dma_prof_ms,
                                     apucyc_prof_ms, ppu_prof_ms;
                      extern uint64_t aotq_prof_calls, aotq_prof_cycles;
                      extern double aotq_prof_ms;
                      extern uint64_t apuw_prof_calls, apus_prof_calls, apub_prof_calls;
                      extern double apuw_prof_ms, apus_prof_ms, apub_prof_ms;
                      double bq = bridgeq_prof_ms, s1 = sdd1_prof_ms,
                             dm = dma_prof_ms, ac = apucyc_prof_ms, pp = ppu_prof_ms,
                             aq = aotq_prof_ms, uw = apuw_prof_ms, us = apus_prof_ms,
                             ub = apub_prof_ms;
                      uint64_t aq_c = aotq_prof_calls, aq_cy = aotq_prof_cycles;
                      double emu_avg = s_phase_emu / s_phase_n;
                      fprintf(stderr, "  bridgeq=%.2fms(%.0f%%emu) sdd1=%.2fms dma=%.2fms apucyc=%.2fms ppu=%.2fms\n",
                              s_pd_init ? bq - s_p_bq : 0.0,
                              emu_avg > 0 && s_pd_init ? 100.0 * (bq - s_p_bq) / emu_avg : 0.0,
                              s_pd_init ? s1 - s_p_s1 : 0.0,
                              s_pd_init ? dm - s_p_dm : 0.0,
                              s_pd_init ? ac - s_p_ac : 0.0,
                              s_pd_init ? pp - s_p_pp : 0.0);
                      fprintf(stderr, "  aotq=%.2fms %llu calls, %.0f cyc/body | apuW=%.2fms apuS=%.2fms apuB=%.2fms\n",
                              s_pd_init ? aq - s_p_aq : 0.0,
                              (unsigned long long)(s_pd_init ? aq_c - s_p_aq_c : 0),
                              s_pd_init && (aq_c - s_p_aq_c) ? (double)(aq_cy - s_p_aq_cy) / (double)(aq_c - s_p_aq_c) : 0.0,
                              s_pd_init ? uw - s_p_uw : 0.0,
                              s_pd_init ? us - s_p_us : 0.0,
                              s_pd_init ? ub - s_p_ub : 0.0);
                      (void)bridgeq_prof_calls; (void)apucyc_prof_calls;
                      (void)apuw_prof_calls; (void)apus_prof_calls; (void)apub_prof_calls;
                      s_p_bq = bq; s_p_s1 = s1; s_p_dm = dm; s_p_ac = ac; s_p_pp = pp; s_p_aq = aq;
                      s_p_aq_c = aq_c; s_p_aq_cy = aq_cy;
                      s_p_uw = uw; s_p_us = us; s_p_ub = ub;
                      s_pd_init = 1; }
                    extern void interp816_perf_dump(void);
                    interp816_perf_dump();
                    extern void interp816_opcode_hist_dump(void);
                    interp816_opcode_hist_dump();
#else
                    fprintf(stderr, "[phase] emu=%.2fms draw=%.2fms total=%.2fms -> %.1f FPS\n",
                            s_phase_emu / s_phase_n, s_phase_draw / s_phase_n,
                            (s_phase_emu + s_phase_draw) / s_phase_n,
                            1000.0 / ((s_phase_emu + s_phase_draw) / s_phase_n));
#endif
                    s_phase_n = 0; s_phase_emu = s_phase_draw = 0;
                }
            }
        }
#endif /* !SNESRECOMP_CLEAN_BUILD (phase) */

        /* Slow-frame logger (dev, SNESRECOMP_SLOWFRAME_MS=<ms>): logs any
         * frame whose emulation + draw cost exceeds the threshold, with the
         * split, so individual hitches are caught instead of being averaged
         * into the phase report. */
#ifndef SNESRECOMP_CLEAN_BUILD
        {
            static int s_slow_on = -1;
            static double s_slow_ms = 0;
            if (s_slow_on < 0) {
                const char *_e = getenv("SNESRECOMP_SLOWFRAME_MS");
                s_slow_ms = _e && _e[0] ? strtod(_e, NULL) : 0.0;
                s_slow_on = 1;
            }
            if (s_slow_ms > 0.0) {
                double emu = (double)(t_emu1 - t_emu0) * 1000.0 /
                             SDL_GetPerformanceFrequency();
                double draw = (double)(t_draw1 - t_emu1) * 1000.0 /
                              SDL_GetPerformanceFrequency();
                extern int snes_frame_counter;
                if (emu + draw > s_slow_ms)
                    fprintf(stderr, "[slow] frame %d emu=%.2fms draw=%.2fms total=%.2fms\n",
                            snes_frame_counter, emu, draw, emu + draw);
            }
        }
#endif /* !SNESRECOMP_CLEAN_BUILD (slow) */

        /* Clean-exit control (dev, SNESRECOMP_EXIT_AT_FRAME=<n>): exits the
         * main loop normally at frame n so atexit dev dumps (interp_hist_dump,
         * PPU phase split) fire on demand. Inert without the env var. */
#ifndef SNESRECOMP_CLEAN_BUILD
        {
            static int s_exit_on = -1;
            static long s_exit_at = -1;
            if (s_exit_on < 0) {
                s_exit_on = 1;
                const char *_e = getenv("SNESRECOMP_EXIT_AT_FRAME");
                if (_e && *_e) s_exit_at = strtol(_e, NULL, 0);
            }
            if (s_exit_at > 0) {
                extern int snes_frame_counter;
                if (snes_frame_counter >= s_exit_at) goto quit;
            }
        }
#endif /* !SNESRECOMP_CLEAN_BUILD (exit-at-frame) */

        /* Live FPS in the window title (like the bsnes-plus status bar). */
        {
            static int s_fps_frames = 0;
            static Uint64 s_fps_last = 0;
            s_fps_frames++;
            Uint64 now = SDL_GetTicks();
            double elapsed = (double)(now - s_fps_last) / 1000.0;
            if (elapsed >= 1.0) {
                g_curr_fps = (int)(s_fps_frames / elapsed + 0.5);
                s_fps_frames = 0;
                s_fps_last = now;
                char title[160];
                extern int snes_frame_counter;
                snprintf(title, sizeof(title), "%s | f%d | %d FPS",
                         kWindowTitle, snes_frame_counter, g_curr_fps);
                SDL_SetWindowTitle(g_window, title);
            }
        }

        if (g_turbo) {
            /* Turbo paces nothing: it exists to run as fast as the host allows.
             * The audio device drains on its own thread, and the input/event
             * pump is polled at the top of every iteration, so skipping the
             * pacing here starves neither (verified by tools/verificar.py). */
        } else if (!g_config.disable_frame_delay) {
            uint64 frame_end = SDL_GetPerformanceCounter();
            double frame_ms = (double)(frame_end - frame_start) * 1000.0 / SDL_GetPerformanceFrequency();
            double target_ms = 1000.0 / 60.0;
            if (frame_ms < target_ms)
                SDL_Delay((Uint32)(target_ms - frame_ms));
        }
    }

quit:
    if (g_input_log) {
        fclose(g_input_log);
        g_input_log = NULL;
    }
    RtlWriteSram();
    SetAudioPaused(true);
    if (g_audio_device) {
#if SNESRECOMP_SDL3
        SDL_DestroyAudioStream(g_audio_stream);
        free(g_audio_stream_buffer);
        SDL_CloseAudioDevice(g_audio_device);
#else
        SDL_CloseAudioDevice(g_audio_device);
#endif
    }
    if (g_audiobuffer) free(g_audiobuffer);
    if (g_audio_mutex) SDL_DestroyMutex(g_audio_mutex);

    g_renderer_funcs.Destroy();
    SDL_DestroyWindow(g_window);
    SDL_Quit();
    return 0;
}
