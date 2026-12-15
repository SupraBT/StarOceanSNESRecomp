#include "so_rtl.h"
#include "variables.h"
#include "common_cpu_infra.h"
#include "snes/snes.h"
#include "snes/ppu.h"
#include "cpu_state.h"
#include "funcs.h"
#include "snes/interp_bridge.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Handler-entry counters (interp_bridge.c): dev instrumentation for the
 * per-frame IRQ/NMI delivery rate. */
extern uint64_t g_interp_irq_entries;
extern uint64_t g_interp_nmi_entries;
/* Accesor del contador de frames de INVITADO (fronteras de frame cruzadas).
 * Vive en snes.c y es la unica magnitud comparable con ppu.frameCount de
 * Mesen; `counter_global_frames` es de HOST y no lo es (ENCICLOPEDIA §42.3). */
extern unsigned long long snes_guest_frame_count(void);
/* SNESRECOMP_IRQ_LOG=1: una linea por entrega de IRQ con la linea del haz y
 * el frame de invitado. La vara de recuentos (coteja_irq_entrega.py) dice
 * CUANTAS se entregan; esta sonda dice CUANDO (BEAM 22.106, hallazgo 2). */
static void so_irq_log(const char *src, int linea) {
  static int on = -1;
  if (on < 0) { const char *e = getenv("SNESRECOMP_IRQ_LOG"); on = (e && e[0] && e[0] != '0'); }
  if (!on) return;
  fprintf(stderr, "[irqlog] hf=%llu gf=%llu v=%d src=%s\n",
          counter_global_frames, snes_guest_frame_count(), linea, src);
}
/* SNESRECOMP_NMIDIAG=1: diagnostico de entrega de NMI.
 *
 * Existen DOS sitios que arman el latch $4210 bit 7 y hasta ahora ninguno
 * dejaba rastro del instante:
 *   arm=beam   -> snes_advance_beam() al entrar en vblank (v==225), que es lo
 *                 que hace el hardware.
 *   arm=driver -> este archivo, al principio del frame de host (master
 *                 arbitrario, normalmente 0 de frame).
 * La traza por instruccion no puede distinguirlos porque solo ve el valor
 * resultante. Esta linea si: dice quien lo armo, con que haz y con que reloj.
 * Coste cero si la variable no esta (un int cacheado por proceso). Diagnostico
 * puro: no altera el orden ni un solo valor del emulador. */
static int so_nmidiag_on(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("SNESRECOMP_NMIDIAG");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}

/* Star Ocean runs as a whole-program interpreter target: the recompiler
 * produced only a handful of entry stubs (I_NMI / I_IRQ / I_RESET plus the
 * bank $C0 entry), so the frame driver runs the real ROM under interp816 via
 * the auto-quiescent bridge. The bridge yields when the architectural state
 * reaches a deterministic read-only cycle (a WAI, or a tight read-only spin),
 * which is exactly the frame boundary where asynchronous hardware (NMI/IRQ)
 * must be delivered. The first frame enters cold at the RESET vector target
 * (LoROM $FFFC -> $00:FEC1); afterwards the bridge reports the resume PC and
 * whether the last yield was a WAI (sticky, consumed here). */

#ifdef SNESRECOMP_INTERP_PROFILE
#include <time.h>
uint64_t ppu_prof_calls = 0;
double ppu_prof_ms = 0.0;
/* Stubs TEMPORALES (solo con SNESRECOMP_INTERP_PROFILE, que no usa build-dev):
 * main.c declara los contadores del runtime AOT v2 pero ese runtime no forma
 * parte de este ejecutable, asi que el enlace falla sin ellos. Medir un
 * presupuesto de frame no necesita esos numeros; si algun dia se integra el
 * runtime AOT en esta build, borrar este bloque. */
uint64_t aotq_prof_calls = 0;
uint64_t aotq_prof_cycles = 0;
double aotq_prof_ms = 0.0;
#endif
/* ---- Cierre de la tabla HDMA al inicio del frame (SNESRECOMP_HDMA_LATCH) ---
 *
 * Hardware latchea la direccion de tabla de cada canal HDMA ($43x2-$43x4) al
 * PRINCIPIO de cada frame: lo que el invitado escriba durante el frame entra en
 * vigor en el frame SIGUIENTE (`SNAGGLETOOTH_FINDINGS.md` §6.1, "HDMA
 * re-initializes every frame"). Nuestro barrido dibuja DESPUES de ejecutar el
 * frame y armaba `SimpleHdma_Init` con el valor del registro en ese instante,
 * que ya es el del frame siguiente.
 *
 * Con una escena estatica la diferencia es invisible. Con un efecto que
 * reprograma la tabla cada frame no: la transicion al combate mueve $2112
 * (BG4SC, base del tilemap por linea, §11b de la ENCICLOPEDIA), asi que armar el
 * barrido con la tabla del frame siguiente lo desplaza entero y la imagen sale
 * "empujada hacia el centro con bandas negras fuera".
 *
 * Activado con `SNESRECOMP_HDMA_LATCH=1`. **Desactivado por defecto**: el
 * requisito de hardware es cierto, pero medido sobre la transicion al combate no
 * cambia nada visible (ver DESCARTADAS.md, 2026-11-16), y sin una escena que lo
 * necesite no se activa un cambio de dibujado que nadie ha validado contra
 * hardware. Solo afecta al dibujado: no toca estado del invitado.
 */
typedef struct { uint16_t aAdr; uint8_t aBank; } SoHdmaLatch;
static SoHdmaLatch s_hdma_latch[8];
static int s_hdma_latch_want = -1;

static void SoHdmaLatchOn(void) {
  if (s_hdma_latch_want < 0) {
    const char *e = getenv("SNESRECOMP_HDMA_LATCH");
    s_hdma_latch_want = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
}

/* Se llama al principio de cada frame de invitado, antes de ejecutarlo, asi
 * que lo que queda guardado es la tabla que regia DURANTE ese frame. */
static void SoHdmaLatchFrameStart(void) {
  SoHdmaLatchOn();
  if (!s_hdma_latch_want || !g_dma) return;
  for (int i = 0; i < 8; i++) {
    s_hdma_latch[i].aAdr  = g_dma->channel[i].aAdr;
    s_hdma_latch[i].aBank = g_dma->channel[i].aBank;
  }
}

void SoDrawPpuFrame(void) {
  SoHdmaLatchOn();
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t ppu_prof_calls; extern double ppu_prof_ms;
    clock_t _t0 = clock();
    ppu_prof_calls++; }
  clock_t _t1 = clock();
#endif
  SimpleHdma hdma_chans[8];

  Dma *dma = g_dma;

  dma_startDma(dma, g_snesrecomp_last_hdmaen, true);

  /* Arma cada canal con la tabla que el canal tenia al INICIO de este frame
   * (ver SoHdmaLatchFrameStart). Los registros se reponen acto seguido: el
   * barrido solo presta la direccion, no los consume. */
  for (int i = 0; i < 8; i++) {
    DmaChannel *dc = &dma->channel[i];
    const uint16_t keep_a = dc->aAdr;
    const uint8_t  keep_b = dc->aBank;
    if (s_hdma_latch_want > 0) {
      dc->aAdr  = s_hdma_latch[i].aAdr;
      dc->aBank = s_hdma_latch[i].aBank;
    }
    SimpleHdma_Init(&hdma_chans[i], dc);
    if (s_hdma_latch_want > 0) {
      dc->aAdr  = keep_a;
      dc->aBank = keep_b;
    }
  }

  /* SNESRECOMP_PPU_DUMP=<fichero> + SNESRECOMP_PPU_DUMP_FROM/_TO: vuelca el
   * estado de PPU y el estado de los canales HDMA al FINAL de cada frame de
   * host de la ventana, para compararlo con el volcado equivalente de Mesen
   * (mesen_hdma_pause.lua). Diagnostico puro: solo escribe, no altera nada.
   *
   * Por que hace falta (BEAM 22.53.7): el glitch de la transicion al combate
   * son bandas de basura que las dibujan BG1+BG2, y la hipotesis viva era que
   * el barrido aplica la tabla HDMA equivocada. Para cerrarla hay que ver, en
   * el MISMO instante, (a) que tabla y que puntero consume cada canal y (b)
   * que hay en CGRAM/VRAM/OAM. Este volcado da las dos cosas del motor. */
  {
    static int pd_on = -1; static FILE *pd_f = NULL;
    static long pd_from = 0, pd_to = 0;
    if (pd_on < 0) {
      const char *e = getenv("SNESRECOMP_PPU_DUMP");
      pd_on = (e && e[0] && e[0] != '0') ? 1 : 0;
      if (pd_on) {
        const char *fr = getenv("SNESRECOMP_PPU_DUMP_FROM");
        const char *ft = getenv("SNESRECOMP_PPU_DUMP_TO");
        pd_from = fr ? atol(fr) : 0;
        pd_to = ft ? atol(ft) : 0x7fffffff;
        pd_f = fopen(e, "wb");
        if (!pd_f) { fprintf(stderr, "[ppudump] no se pudo abrir %s\n", e); pd_on = 0; }
      }
    }
    if (pd_on && pd_f && g_ppu &&
        (long)counter_global_frames >= pd_from &&
        (long)counter_global_frames <= pd_to) {
      /* Cabecera legible: frame, master, y los 8 canales HDMA. */
      fprintf(pd_f, "# f=%d master=%llu hdmaen=%02X\n",
              counter_global_frames, (unsigned long long)g_cpu.master_cycles,
              (unsigned)g_snesrecomp_last_hdmaen);
      for (int i = 0; i < 8; i++) {
        DmaChannel *dc = &dma->channel[i];
        fprintf(pd_f, "# ch%d aAdr=%04X aBank=%02X bAdr=%02X mode=%u indirect=%u "
                       "indBank=%02X active=%u\n",
                i, dc->aAdr, dc->aBank, dc->bAdr, dc->mode,
                dc->indirect ? 1u : 0u, dc->indBank, dc->hdmaActive ? 1u : 0u);
      }
      /* CGRAM: 512 bytes (256 colores x 2 bytes, little endian). */
      fwrite("CGRAM", 5, 1, pd_f);
      for (int i = 0; i < 0x100; i++) {
        uint16_t c = g_ppu->cgram[i];
        unsigned char b[2] = { (unsigned char)(c & 0xff), (unsigned char)(c >> 8) };
        fwrite(b, 1, 2, pd_f);
      }
      /* OAM: 512 bytes (256 entradas x 2 bytes). */
      fwrite("OAM", 3, 1, pd_f);
      for (int i = 0; i < 0x100; i++) {
        uint16_t o = g_ppu->oam[i];
        unsigned char b[2] = { (unsigned char)(o & 0xff), (unsigned char)(o >> 8) };
        fwrite(b, 1, 2, pd_f);
      }
      /* VRAM: 64 KiB. */
      fwrite("VRAM", 4, 1, pd_f);
      for (int i = 0; i < 0x8000; i++) {
        uint16_t v = g_ppu->vram[i];
        unsigned char b[2] = { (unsigned char)(v & 0xff), (unsigned char)(v >> 8) };
        fwrite(b, 1, 2, pd_f);
      }
      fflush(pd_f);
    }
  }

  /* Entrega en la MISMA linea del comparador, no una despues.
   * Medido el 2026-12-14 (BEAM 22.111): el hardware entrega la primera IRQ en
   * la scanline `vTimer` (el juego pide 0) y el motor lo hacia en `vTimer + 1`.
   * El bucle llama a ppu_runLine(i) y luego compara, asi que con `i ==
   * vTimer` la IRQ se atiende con la linea ya dibujada, que es donde la pone
   * el hardware. */
  int trigger = g_snes->vIrqEnabled ? g_snes->vTimer : -1;

  /* Force-blank al dibujar (SNESRECOMP_BLANK_KEEP, activo por defecto).
   *
   * Este frame se dibuja ENTERO aqui, con el registro $2100 que el invitado
   * tenga en este instante. Star Ocean pone force-blank durante la subida de
   * VRAM de vblank y lo quita antes de la parte visible, asi que en hardware
   * eso no apaga la imagen; aqui, si el frame acaba dentro de esa ventana, las
   * 224 lineas salen negras (PpuDrawWholeLine hace memset a cero) y la pantalla
   * parpadea negro/imagen frame a frame. Medido en la corrida de Lucha: desde
   * gf 3998 `inidisp` alterna 80/0F en cada frontera de frame (BEAM §22.22).
   *
   * Regla: si el blank dura UN solo frame se dibuja con el ultimo brillo
   * visible (lo que el ojo ve en hardware, porque el blank solo cubrio el
   * vblank); a partir del segundo frame consecutivo se respeta el negro, que es
   * lo que el juego quiere en transiciones y cargas. El valor se restaura
   * despues del barrido salvo que un handler de IRQ lo haya reescrito, para no
   * pisar al invitado (el vIRQ de vblank de la batalla reescribe $2100). */
  uint8_t blink_saved_inidisp = 0;
  uint8_t blink_drawn_with = 0;
  int blink_restore = 0;
  {
    static int blink_keep = -1;
    static int blink_run = 0;
    static int blink_max = -1;
    static uint8_t blink_last_visible = 0x0F;
    if (blink_keep < 0) {
      const char *e = getenv("SNESRECOMP_BLANK_KEEP");
      blink_keep = (e && e[0] == '0') ? 0 : 1;
    }
    /* Cuantos frames seguidos de blank se consideran todavia artefacto de
     * muestreo y no un negro querido. Medido sobre 5.000 frames de la corrida
     * de Lucha (SNESRECOMP_FRAME_STATE, §22.22): 447 rachas, de las cuales 395
     * duran 1 frame y 41 duran 3, mientras que los negros de verdad (cargas y
     * transiciones) duran 39, 46, 49, 87, 123 y 158. Un umbral de 4 separa
     * limpiamente los dos mundos; por encima, el juego quiere negro. */
    if (blink_max < 0) {
      const char *m = getenv("SNESRECOMP_BLANK_KEEP_MAX");
      blink_max = (m && m[0]) ? atoi(m) : 4;
      if (blink_max < 1) blink_max = 1;
    }
    if (g_ppu) {
      uint8_t cur = (uint8_t)g_ppu->inidisp;
      if (cur & 0x80) {
        blink_run++;
        if (blink_keep && blink_run < blink_max) {
          blink_saved_inidisp = cur;
          blink_drawn_with = (uint8_t)(blink_last_visible & 0x0F);
          g_ppu->inidisp = blink_drawn_with;
          blink_restore = 1;
        }
      } else {
        blink_run = 0;
        blink_last_visible = cur;
      }
    }
  }

  /* Volcado por linea del scroll que aplica el barrido (SNESRECOMP_HDMALOG).
   * Diagnostico puro para el glitch de la transicion al combate: escribe, para
   * cada fotograma de la ventana SNESRECOMP_HDMALOG_FROM.._TO, la cabecera con
   * hdmaen y los 8 canales y, antes de dibujar cada linea, los hScroll/vScroll
   * de las 4 capas tal como los va a usar ppu_runLine. Asi se compara linea a
   * linea con las escrituras a $2111/$2112 que registra ares. Coste cero si
   * SNESRECOMP_HDMALOG no esta. */
  static int hl_on = -1, hl_this = 0;
  static FILE *hl_f = NULL;
  static long hl_from = 0, hl_to = 0x7fffffff;
  if (hl_on < 0) {
    const char *e = getenv("SNESRECOMP_HDMALOG");
    hl_on = (e && e[0] && e[0] != '0') ? 1 : 0;
    if (hl_on) {
      const char *fr = getenv("SNESRECOMP_HDMALOG_FROM");
      const char *ft = getenv("SNESRECOMP_HDMALOG_TO");
      hl_from = fr ? atol(fr) : 0;
      hl_to = ft ? atol(ft) : 0x7fffffff;
      hl_f = fopen(e, "wb");
      if (!hl_f) { fprintf(stderr, "[hdmalog] no se pudo abrir %s\n", e); hl_on = 0; }
    }
  }
  hl_this = (hl_on && hl_f && (long)counter_global_frames >= hl_from &&
             (long)counter_global_frames <= hl_to);
  if (hl_this) {
    fprintf(hl_f, "# f=%d hdmaen=%02X\n", counter_global_frames,
            (unsigned)g_snesrecomp_last_hdmaen);
    for (int i = 0; i < 8; i++) {
      DmaChannel *dc = &dma->channel[i];
      fprintf(hl_f, "# ch%d aAdr=%04X aBank=%02X bAdr=%02X mode=%u "
                     "indirect=%u indBank=%02X active=%u\n",
              i, dc->aAdr, dc->aBank, dc->bAdr, dc->mode,
              dc->indirect ? 1u : 0u, dc->indBank, dc->hdmaActive ? 1u : 0u);
    }
    fprintf(hl_f, "# columnas: line bg1h bg1v bg2h bg2v bg3h bg3v bg4h bg4v\n");
  }

  for (int i = 0; i <= 224; i++) {
    if (hl_this && i < 224) {
      fprintf(hl_f, "%d %04X %04X %04X %04X %04X %04X %04X %04X\n", i,
              (unsigned)g_ppu->hScroll[0], (unsigned)g_ppu->vScroll[0],
              (unsigned)g_ppu->hScroll[1], (unsigned)g_ppu->vScroll[1],
              (unsigned)g_ppu->hScroll[2], (unsigned)g_ppu->vScroll[2],
              (unsigned)g_ppu->hScroll[3], (unsigned)g_ppu->vScroll[3]);
      /* Fila de registros por linea que piden las fases del flash: mosaic
       * ($2106), pantalla principal/secundaria ($212C/$212D) y color math
       * ($2130-$2132), tal como los ve el renderer al dibujar la linea i. */
      fprintf(hl_f, "R %d mo=%02X tm=%02X ts=%02X cg=%02X cgw=%02X fix=%04X inid=%02X\n", i,
              (unsigned)g_ppu->mosaic, (unsigned)g_ppu->screenEnabled[0],
              (unsigned)g_ppu->screenEnabled[1], (unsigned)g_ppu->cgadsub,
              (unsigned)g_ppu->cgwsel, (unsigned)g_ppu->fixedColor,
              (unsigned)g_ppu->inidisp);
    }
    ppu_runLine(g_ppu, i);
    for (int ch = 0; ch < 8; ch++)
      SimpleHdma_DoLine(&hdma_chans[ch]);
    if (i == trigger) {
      so_irq_log("raster", i);
      g_snes->inIrq = true;

      const uint16_t saved_S = g_cpu.S;
      cpu_push_interrupt_frame(&g_cpu);
      interp_bridge_run_interrupt(&g_cpu, 0x00FEBD);
      g_cpu.S = saved_S;
      g_snes->inIrq = false;
      trigger = g_snes->vIrqEnabled ? g_snes->vTimer : -1;
    }
  }

  /* vblank-range vIRQ (VTIMER 225..261): the visible render loop only
   * covers lines 0-224, so a comparator parked in vblank never fires there.
   * On hardware the IRQ fires when the beam reaches vTimer inside vblank;
   * Star Ocean's battle engine alternates VTIMER 216 <-> 258 every frame
   * (bsnes trace: $C0:02BC restores $2100 from $DA at V:258, $C0:02E2
   * forces blank at V:216). The recomp delivered only the raster half
   * (line vTimer+1 <= 224), so the V:258 brightness restore never ran and
   * the battle screen stayed in forced blank forever (inidisp=$80, black
   * with music). Deliver the vblank comparator here exactly like the
   * raster path; the handler LLE advances the beam itself for any $4212
   * wait it performs. Gate: only when the game has actually enabled a
   * vblank-range vIRQ, so field/raster cases are untouched. */
  if (g_snes->vIrqEnabled && g_snes->vTimer >= 225u && g_snes->vTimer <= 261u) {
    so_irq_log("vblank", (int)g_snes->vTimer);
    g_snes->inIrq = true;

    const uint16_t saved_S = g_cpu.S;
    cpu_push_interrupt_frame(&g_cpu);
    interp_bridge_run_interrupt(&g_cpu, 0x00FEBD);
    g_cpu.S = saved_S;
    g_snes->inIrq = false;
  }

  /* Volcado seriado del cuadro PRESENTADO (BGRX 256x224x4), acotado por
   * SNESRECOMP_RAWDUMP_FROM/_TO/_DIR. Existe porque el servidor de depuracion
   * (unica via con dump de video) no se compila en el build de Release: sin
   * esto no hay forma de VER el cuadro que produce el motor. Copia el buffer
   * ya compuesto, sin re-renderizar, que es lo que el usuario mira. Coste cero
   * si las variables no estan. */
  { static int rw_from = -2, rw_to = -1;
    static char rw_dir[400];
    if (rw_from == -2) {
      const char *f_ = getenv("SNESRECOMP_RAWDUMP_FROM");
      const char *t_ = getenv("SNESRECOMP_RAWDUMP_TO");
      const char *d_ = getenv("SNESRECOMP_RAWDUMP_DIR");
      if (f_ && t_ && d_ && f_[0] && t_[0] && d_[0]) {
        rw_from = atoi(f_);
        rw_to = atoi(t_);
        strncpy(rw_dir, d_, sizeof(rw_dir) - 1);
        rw_dir[sizeof(rw_dir) - 1] = 0;
      } else {
        rw_from = -1;
      }
    }
    if (rw_from >= 0 && counter_global_frames >= rw_from &&
        counter_global_frames <= rw_to && g_ppu && g_ppu->renderBuffer) {
      static uint8_t raw_scr[256 * 4 * 240];
      int rw = 256 + 2 * (int)g_ppu->extraLeftRight;
      if (rw <= 256 && g_ppu->renderPitch >= (uint32_t)rw * 4) {
        for (int y = 0; y < 224; y++)
          memcpy(raw_scr + (size_t)y * 256 * 4,
                 g_ppu->renderBuffer + (size_t)y * g_ppu->renderPitch,
                 (size_t)rw * 4);
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s/frame_%06d.bgra", rw_dir,
                 counter_global_frames);
        FILE *rfh = fopen(rpath, "wb");
        if (rfh) { fwrite(raw_scr, 1, 256 * 224 * 4, rfh); fclose(rfh); }
      }
    }
  }

  /* Devuelve el bit de blank a la verdad del invitado, y solo si nadie lo
   * reescribio durante el barrido (si lo hizo, ese valor es el bueno). */
  if (blink_restore && g_ppu && (uint8_t)g_ppu->inidisp == blink_drawn_with)
    g_ppu->inidisp = blink_saved_inidisp;
#ifdef SNESRECOMP_INTERP_PROFILE
  { extern uint64_t ppu_prof_calls; extern double ppu_prof_ms;
    ppu_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC; }
#endif
}

void RunOneFrameOfGame(void) {
  static bool g_did_reset = false;
  if (!g_did_reset) {
    cpu_state_init(&g_cpu, g_ram);
    g_did_reset = true;
#ifndef SNESRECOMP_CLEAN_BUILD
    fprintf(stderr, "[so_rtl] cpu_state_init done\n");
#endif
  }

  counter_global_frames++;
#ifndef SNESRECOMP_CLEAN_BUILD
  if (counter_global_frames <= 5 || (counter_global_frames % 600) == 0)
    fprintf(stderr, "[so_rtl] frame %d nmiEn=%d resume=$%06X\n",
            counter_global_frames, g_snes->nmiEnabled,
            (unsigned)interp_bridge_lle_resume_pc());
#endif

  /* Tabla HDMA vigente durante este frame (hardware la latchea al empezar). */
  SoHdmaLatchFrameStart();

  /* Deliver NMI if the game has enabled it.
   *
   * El latch de $4210 bit 7 NO se arma de forma incondicional: se rearma solo
   * cuando el invitado YA CONSUMIO el anterior.  MEDIDO sobre la traza del
   * motor (40 frames de arranque, 1.413.874 filas): el invitado sondea $4210
   * 24 veces en cada uno de los frames 0-2, en dos bucles ENCADENADOS del
   * mismo handler:
   *
   *   $00F6F5  SEP
   *   $00F6F7  LDA $4210 / AND #$80 / BNE $00F6F7   (espera a que bit 7 = 0)
   *   $00F6FE  LDA $4210 / AND #$80 / BEQ $00F6FE   (espera a que bit 7 = 1)
   *   $00F705  LDA $4210 / RTS
   *
   * El primer bucle ve 82 y luego 02: eso lo produce el AUTOLIMPADO en la
   * lectura (snes.c, `snes->inNmi = false`), que es load-bearing.  El segundo
   * bucle se queda en 02 durante 22 vueltas y NO ve 01 en ningun momento: lo
   * que lo saca es el FIN DE FOTOGRAMA de host, no el reloj del invitado.  Por
   * eso el rearme tiene que seguir siendo POR FOTOGRAMA DE HOST, y por eso los
   * tres intentos de hacerlo de otro modo cuelgan, cada uno justo en el punto
   * que su error predice:
   *   - sin autolimpado        -> cuelga en el BNE de $00F6F7 (nunca ve 0).
   *   - rearme "si habilitado" -> cuelga en el BEQ de $00F6FE (nunca ve 1):
   *     en los frames 1-4 el invitado tiene nmiEnabled = 0.
   *   - rearme por reloj MAESTRO -> cuelga en el BEQ de $00F6FE, medido:
   *     2.810 filas. El reloj del invitado avanza 1.558 ciclos por fotograma
   *     en el arranque (m=2892..4450 en el frame 0), o sea ~0,4% de los
   *     357.368 de un fotograma: la scanline de NMI (241*1364 = 328.724) esta
   *     a 105 fotogramas de distancia y no llega nunca.
   *
   * La condicion correcta es "el invitado ya leyo el flag", que es lo unico
   * que la traza sostiene: en el frame 0 el primer $4210 devuelve 82 y todos
   * los siguientes 02, y en el frame 1 pasa igual (m=4518 -> 82).  Rearmar
   * sobre un latch ya puesto seria asignar un 1 encima de un 1 que el invitado
   * todavia no ha leido, y ese es justo el valor espurio que el autolimpado
   * existe para evitar.
   *
   * CUARTO INTENTO, MEDIDO Y REVERTIDO EL 2026-10-05: rearme en el FLANCO DE
   * VBLANK del modelo (en snes_advance_beam(), al subir inVblank), que es donde
   * lo pone el hardware. SE ATASCA, con la misma firma que el segundo intento:
   *   - el motor no cuelga (sale con RC=0) pero se queda en 2.810 filas,
   *   - 893 vueltas en el bucle $00F6FE / $00F701 / $00F703 (el BEQ),
   *   - $4210 devuelve $22 las 894 veces: bit 7 = 0 para siempre.
   * CAUSA, MEDIDA: en esos 40 frames el haz del motor avanza 63.656 master
   * (2.809 pasos x 22,7 master), o sea 46,7 lineas de barrido. Para entrar en
   * vblank hacen falta 225 lineas (225 x 1364 = 306.900 master). El flanco NO
   * LLEGA, asi que el latch nunca se rearma y el invitado espera un NMI que el
   * modelo no produce nunca.
   *
   * O sea que el problema de fondo NO es donde se rearma, sino que el reloj del
   * invitado no avanza a velocidad de hardware mientras esta en el bucle de
   * sondeo (0,4% de un fotograma). Es la MISMA causa que el tercer intento, y
   * la circularidad sigue cerrada: para que el latch se arme por vblank hace
   * falta que el haz llegue a v=225, y para que llegue hace falta que el motor
   * ejecute mas trabajo del que ejecuta. Arreglarlo pasa por el modelo de $4212
   * (su tick esta DESHABILITADO durante el juego, medido), no por aqui. */
  /* ARMADO DEL LATCH: se elimino el `if (!inNmi) inNmi = true` que habia
   * aqui. El latch $4210 bit 7 lo arma SOLO el haz al entrar en vblank
   * (snes_advance_beam, v==225), que es lo que hace el hardware.
   *
   * MEDIDO con SNESRECOMP_NMIDIAG (Fase 0), frames 0-13: el armado por frame
   * de host ponia el latch en master=0 con el haz en v=0, y el primer sondeo
   * del invitado en $00:F6F7 leia 0x82 en vez de 0x02 y tomaba el BNE una vez
   * de mas (3 instrucciones de ventaja sobre Mesen, filas 128-133 de la
   * traza). A partir del frame 1 el latch ya venia armado por el haz
   * (arm=beam), asi que el armado del driver era redundante ademas de
   * adelantado.
   *
   * Consecuencia querida: si un frame de host no cruza el borde de vblank,
   * NO se entrega NMI, porque el haz no lo genero. Es lo que hace el
   * hardware y lo que hoy falta en los frames que solo ejecutan ~90
   * instrucciones (ver ENCICLOPEDIA §17 y el plan de depuracion, Fase 3). */
  const int _nmi_armed_before = g_snes->inNmi ? 1 : 0;
  if (so_nmidiag_on()) {
    fprintf(stderr,
            "[nmidiag] hostf=%d gf=%llu latch=%s master=%llu v=%u h=%u "
            "nmiEn=%d\n",
            counter_global_frames, snes_guest_frame_count(),
            _nmi_armed_before ? "beam" : "none",
            (unsigned long long)g_cpu.master_cycles,
            (unsigned)g_snes->vPos, (unsigned)g_snes->hPos,
            g_snes->nmiEnabled ? 1 : 0);
  }

  /* El NMI se entrega dentro del bucle de guardia, después de cada
   * rodaja de ejecución del invitado (ver código cerca de la línea 760).
   * Usamos nmi_pending (armado por el haz en v=225, no autolimpable por
   * lecturas de $4210) para no perder el NMI si el invitado lee $4210
   * entre rodajas. */
  uint32_t resume = interp_bridge_lle_resume_pc();
  if (!resume)
    resume = 0x00FEC1;

  /* Deadline de frame de invitado: un frame de host = 1 frame de invitado
   * (357368 ciclos master).  Ver ENCICLOPEDIA §22.
   *
   * El mecanismo ya existia -interp_bridge_set_master_deadline() y lo consultan
   * tanto el puente como el codigo AOT generado- pero NADIE lo fijaba, asi que
   * el invitado corria "hasta quiescencia" sin mas tope.  En los tramos no
   * quiescentes (los bucles de handshake sobre $40/$2140) eso dejaba que UN
   * frame de host consumiera 4, 7 o hasta 66 frames de invitado de un tiron, y
   * el invitado se adelantaba en tiempo real (medido 2026-09-29): el primer
   * fundido caia en el frame de host 712 sin deadline y en el 791 con deadline
   * 1 (hardware: 841), mientras su posicion en reloj de invitado no cambiaba
   * (~790 gf).  Con la deadline el invitado consume exactamente 357368 ciclos
   * master por frame de host en todos los frames menos los 3 de arranque, y el
   * guion de $2100 coincide hueco a hueco con la traza de hardware.
   *
   * Env SNESRECOMP_FRAME_DEADLINE=<n> (frames de master; ausente = 0,
   * comportamiento historico ilimitado, 1 = un frame de invitado por frame de
   * host).
   *
   * DEFAULT 0 DESDE 2026-10-02 (antes 1 desde 2026-10-01). Motivo: con la
   * deadline activa el motor hace su tic por frame en el frame de invitado 786,
   * y en el hardware las voces ya estan key-on desde el 428. Son 358 frames de
   * retraso: ~6 s de silencio antes de que suene nada. Sin deadline el tic cae
   * en el 377. Sigue siendo 51 frames TARDE respecto al hardware (§22.21), pero
   * el arreglo real es el defecto de temporizacion del APU, no esta palanca.
   * Para recuperar el comportamiento anterior: SNESRECOMP_FRAME_DEADLINE=1 */
  static double s_frame_deadline = -2.0;
  if (s_frame_deadline < -1.0) {
    const char *e = getenv("SNESRECOMP_FRAME_DEADLINE");
    /* DEFAULT 1 desde 2026-10-01 (ver ENCICLOPEDIA §22.13 y §22.21).
     *
     * POR QUE SIGUE HAYENDO QUE PASARLE 1 A MANO -- y por que el motivo ya NO
     * es el audio. La justificacion anterior de este default ("con deadline el
     * DSP no toca NADA en toda la intro", y "falta que el camino de deadline
     * entregue el NMI/IRQ del frame") quedo DESMENTIDA por medicion:
     *
     *  1. Con SNESRECOMP_FRAME_DEADLINE=1 el audio NO se queda mudo: la energia
     *     del anillo del DSP (dsp_ring_energy) es 0 hasta el frame de invitado
     *     786 y a partir de ahi produce con normalidad (1.137.183 en f786). La
     *     afirmacion anterior solo miraba una ventana de 624 frames de HOST y
     *     con la deadline el invitado va 1:1 con el host, asi que media el
     *     tramo equivocado.
     *  2. La subida de BRAM del motor de sonido es la OPERACION QUE MAS
     *     cambia, y a favor de la deadline. El invitado escribe ~7.460 bytes
     *     seguidos en $2140 y el SPC700 los consume por handshake:
     *       - hardware (Traza Mesen, w214x por frame): rampa 327, 550, 544, 705,
     *         1182, 1180, 1186, 1182, 1182, 1180, 592 entre f413 y f423.
     *       - motor CON deadline:  rampa 348, 444, 448, 709, 935, 950, 937,
     *         935, 951, 799 entre f386 y f395. Misma forma.
     *       - motor SIN deadline: 348, 444, 444 y de golpe +6.208 bytes en UN
     *         solo frame. La forma NO es la del hardware.
     *     Ademas la huella FNV del flujo (puerto,valor) de $2140 coincide BYTE A
     *     BYTE entre las dos configuraciones: el invitado entrega los mismos
     *     bytes, solo que con la deadline llega repartido como en hardware.
     *
     *  3. Lo que sigue SIN arreglar es un defecto de temporizacion del APU que
     *     es ANTERIOR a la deadline y que la deadline no introduce: el motor de
     *     sonido del SPC700 (BRAM) se queda 400 frames de invitado sin escribir
     *     ni un registro del DSP (spcDat congelado), y las voces no arrancan
     *     hasta f395 (sin deadline) / f786 (con deadline) cuando el hardware las
     *     tiene key-on desde f100. Ver §22.21.
     *
     *  4. Sin deadline el SONIDO sale ACELERADO, y eso lo explica el mismo
     *     mecanismo que el punto 3. En `bridge_apu_flush()` hay dos caminos:
     *     con deadline solo se sincroniza en absoluto (`rtl_apu_frame_timeline_
     *     active()`), y sin deadline se hace ademas el catch-up RELATIVO
     *     (`apuCatchupCycles += pending * kInterpApuPerMaster` y
     *     `snes_catchupApu`). O sea que sin deadline el SPC700 corre a mas del
     *     doble de su velocidad real de 1,024 MHz, la musica se reproduce a
     *     mas del doble de tempo y el invitado adelanta al host un 13%
     *     (host 101 -> invitado 163). Eso es lo que se oye como "musica
     *     super acelerada, como con el turbo puesto".
     *
     *  5. DEFAULT 1 desde 2026-10-01, VOLVIDO A 0 el 2026-10-02 (ver la nota
     *     del bloque de arriba). Con la deadline activa el SPC700 corre a
     *     su velocidad real, el invitado no adelanta al host, y el audio deja
     *     de ir acelerado. Medido con el HUD sobre 900 frames, sin ninguna
     *     variable de entorno:
     *       - arranque:    f4 pasa de 1587 ms (2 FPS) a 33 ms
     *       - tercer logo: de 31 ms / 48 FPS a 20 ms / 60 FPS
     *       - fondo estrellado (f705-f708): de 110 + 93 ms a nada, 60 FPS
 *
 *  LO QUE QUEDA MAL, y es lo unico que la deadline estropea: la musica
 *     EMPIEZA mas tarde. MEDIDO con el contador de vblank del haz (NO con
 *     `master_cycles/357368`, que sin deadline se adelanta a las scanlines y
 *     mentia por 5x -- ver §39.5): el motor produce su PRIMER sample en el
 *     frame de invitado 395 sin deadline, y no ha producido ninguno al llegar
 *     al frame 420 con deadline.
 *
 *     CORREGIDO 2026-10-03 (§39.6). El punto 5 de mas arriba sostenia el
 *     default 0 con "la musica empieza 358 frames mas tarde con la deadline".
 *     Era al reves y ademas salia de un reloj equivocado. El guion de audio
 *     del arranque real es: jingle corto en los frames ~300-~470, silencio
 *     ~470-~700, musica continua desde ~700. El 395 cae DENTRO de la ventana
 *     del jingle, asi que `deadline=0` reproduce el arranque en su sitio y la
 *     puerta de audio lo confirma (26/28 s con musica, 93%), mientras que
 *     `deadline=1` da 13 s de silencio absoluto. El default 0 no es una
 *     renuncia: es el que acierta, y la deadline 1 es lo que queda roto.
 *
 *  6. La puerta A/B sigue en rojo por una discrepancia de 10 ciclos master
     *     por frame entre AOT e interprete en el handler de V-IRQ
     *     ($C8:F425 LDA $4212 / $C8:F428 BMI $F425). Es PREEXISTENTE: con
     *     deadline=0 ya fallaba en el frame comun #4 (master A=23943668
     *     B=23943678) y con deadline=1 en el #69. No la introduce la deadline.
     *     Se acepta el rojo documentado en vez de seguir sin deadline, porque
     *     la deadline arregla tres bajones de frames y la musica acelerado, y
     *     el rojo de la puerta no lo cause la deadline. Queda como §22.23.
     *
     *  OJO al leer 1-6: son argumentos de cuando el default era 1 y ganaba.*     Hoy el default es 0 porque 358 frames de silencio al arrancar pesan mas
     *     que tres bajones de frame. Los dos casos se miden con
     *     `SNESRECOMP_DSPSTAT=1` (columnas `gf` y `energia`), no de oidas.
     */
    s_frame_deadline = (e && e[0]) ? atof(e) : 0.0;
    if (s_frame_deadline < 0.0) s_frame_deadline = 0.0;
  }
  /* Absoluta para todo el frame de host: la deadline es una propiedad del
   * frame, no de cada vuelta del guard.  Recalcularla por vuelta permitiria
   * que el camino del handshake de batalla ($C084B2/B4) consuma hasta 8 frames
   * de invitado en un solo frame de host. */
  const uint64_t frame_deadline_master =
      g_cpu.master_cycles + (uint64_t)(s_frame_deadline * 357368.0);

  /* TOPE DE RAFAGA (SNESRECOMP_FRAME_BURST_MAX, frames de invitado por frame
   * de host; por defecto 8, 0 = sin tope).
   *
   * Con la deadline en 0 (default) el invitado corre "hasta quiescencia" sin
   * mas tope, y un bucle que el detector no reconoce como espera se lleva por
   * delante decenas de frames de invitado en UN frame de host. Medido con
   * SNESRECOMP_HOTSTAT=1 y el replay lucha_master (PAUSA=0):
   *
   *   f=18995 ops=1046901 msBucle=1930.6 msOp=897.3 msBus=285.5 msApu=747.8
   *   f=11441 ops= 162924 msBucle= 274.3
   *   (frames normales: ops~8000 msBucle~44)
   *
   * Ese es el "frame monstruo" que el usuario ve como congelacion de ~2 s en
   * la entrada al combate: el invitado consume ~130 de SUS frames de golpe
   * mientras el host no dibuja nada. El mismo defecto aparece en el arranque
   * (f=4, 1997 ms, 1.288.522 ops).
   *
   * No se usa la deadline de 1 porque cambia la linea de tiempo del invitado
   * frente al host en TODOS los frames (y con ella el arranque del audio,
   * §22.13/§22.21). Este tope solo muerde en los frames que hoy se exceden:
   * se para al invitado en seco al llegar al tope, se dibuja y se reanuda en
   * el frame siguiente. Un frame normal consume 1, asi que no cambia nada.
   *
   * EL VALOR NO ES ARBITRARIO: 8 es el minimo medido que deja intacto el
   * arranque de la musica. Con 2 y con 4 el DSP se queda MUDO hasta el frame
   * de invitado ~3000 (40 s) mientras que con 0 (sin tope) y con 8 arranca en
   * el ~600, con la misma energia y sin descartes (SNESRECOMP_DSPSTAT=1,
   * columna `energia`, replay lucha_master):
   *
   *   cap=0:  gf600 energia=826k   gf1000=3291k
   *   cap=2:  gf600 energia=0      gf1000=0
   *   cap=4:  gf600 energia=0      gf1000=0
   *   cap=8:  gf600 energia=2498k  gf1000=3746k
   *
   * Es decir: fragmentar el avance del invitado por debajo de ~8 frames por
   * frame de host rompe la puesta en marcha del motor de sonido. Con 8 el peor
   * frame de 19.120 pasa de 1930 ms a ~300 ms y el audio queda igual que sin
   * tope (ratio producido/consumido 1,0126 contra 1,0135; 0 descartes frente a
   * 11.233, de ellos 2.146 audibles).
   */
  static double s_burst_max = -2.0;
  if (s_burst_max < -1.0) {
    const char *e = getenv("SNESRECOMP_FRAME_BURST_MAX");
    /* DEFAULT 8 (2026-12-12, decision). El tope de 8 corta el bucle de espera
     * de vblank y deja irq!= en 25 (con 0: 19), pero sin tope el invitado se
     * lleva ~130 de sus frames en un frame de host y el arranque se congela
     * 14,6 s (f=4, 1.288.522 ops). Ese tiron rompe la regla 3 del plan
     * (ninguna otra cifra puede empeorar), asi que el 8 vuelve a ser default
     * y el 0 queda como opt-in: SNESRECOMP_FRAME_BURST_MAX=0.
     * Medido en BEAM 22.81-22.85; el resto de valores (12..32) empeoran irq!=
     * a 43-89 y cuestan 2,6-6,9 s de fotograma. */
    s_burst_max = (e && e[0]) ? atof(e) : 8.0;
    if (s_burst_max < 0.0) s_burst_max = 0.0;
  }
  const uint64_t burst_deadline_master = s_burst_max > 0.0
      ? g_cpu.master_cycles + (uint64_t)(s_burst_max * 357368.0) : 0;

  /* Sonda de presupuesto de frame (SNESRECOMP_FRAME_BUDGET=1, dev): una linea
   * por frame de host con cuantos frames de invitado (dgf) y cuanto reloj
   * master (dmaster) acaba de consumir, mas el PC de reanudacion antes/despues.
   * dgf != 1 es exactamente el defecto que la deadline corrige. */
  {
    extern unsigned long long snes_guest_frame_count(void);
    static unsigned long long prev_gf, prev_m;
    static uint32_t prev_res;
    static int initialized;
    static int fb = -1;
    if (fb < 0) { const char *e = getenv("SNESRECOMP_FRAME_BUDGET");
                  fb = (e && e[0] && e[0] != '0') ? 1 : 0; }
    const unsigned long long gf_now = snes_guest_frame_count();
    const unsigned long long m_now  = g_cpu.master_cycles;
    /* Se imprime con cualquiera de los dos frenos (deadline o tope de rafaga):
     * con el default (deadline 0, burst 8) el presupuesto util es el del tope,
     * y antes la sonda no decia nada porque exigia la deadline. */
    if (fb && initialized && (s_frame_deadline > 0.0 || s_burst_max > 0.0)) {
      fprintf(stderr, "[fbudget] f=%d dgf=%llu dmaster=%llu res0=%06X res1=%06X\n",
              counter_global_frames - 1, gf_now - prev_gf, m_now - prev_m,
              (unsigned)prev_res, (unsigned)interp_bridge_lle_resume_pc());
    }
    prev_gf = gf_now; prev_m = m_now;
    prev_res = interp_bridge_lle_resume_pc(); initialized = 1;
  }

  /* Battle $D9 handshake (see HANDOFF §12.8): the frame task waits on the
   * WRAM latch $D9 ($80 = forced blank at V:216, 0 = restored at V:258) at
   * $C084AE/B2/B4 (LDA $D9 / BNE / LDA $D9 / BEQ). The wait is a pure WRAM
   * read loop, so the quiescent detector yields after 2 iterations — before
   * the raster IRQ is delivered — and the frame task (battle tick + fade-in
   * $CC:0B44) never runs, freezing the battle at fade-in brightness. When
   * the LLE stops in the SECOND wait (C084B2/B4, waiting for $D9 != 0) with
   * a vIRQ active, deliver the forced-blank IRQ here and resume so the spin
   * completes and the task runs; the end-of-frame vblank IRQ then delivers
   * the brightness restore. Field/intro never reach this spin (no vIRQ
   * cycle), so the validated A/B path is untouched. */
  /* Tope de vueltas por frame de host. Tras retirar el barrido por frame de
   * invitado (2026-12-14) el bucle sale con `break` al final de la primera
   * vuelta: el 8 solo actua de red de seguridad para el `continue` del caso
   * `$D9`, que pide una segunda pasada. */
  const int guard_max = 8;
  for (int guard = 0; guard < guard_max; guard++) {
    uint64_t slice_deadline = 0;
    if (s_frame_deadline > 0.0)
      slice_deadline = frame_deadline_master;
    else if (burst_deadline_master)
      slice_deadline = burst_deadline_master;
    if (slice_deadline)
      interp_bridge_set_master_deadline(slice_deadline);
    interp_bridge_run_until_quiescent(&g_cpu, resume);
    if (slice_deadline)
      interp_bridge_set_master_deadline(0);

    /* Entregar NMI al final de cada rodaja de ejecución del invitado.
     * El intérprete verifica nmi_pending en cada instrucción, pero el AOT
     * no lo hace; esta puerta asegura que el NMI se entregue dentro de
     * una rodaja (max 8 frames de invitado) en lugar de al final del
     * frame de host. */
    if (g_snes->nmiEnabled && g_snes->nmi_pending) {
      const uint32_t _resume_in = interp_bridge_lle_resume_pc();
      const uint16_t saved_S = g_cpu.S;
      cpu_push_interrupt_frame(&g_cpu);
      interp_bridge_run_interrupt(&g_cpu, 0x00FEB9);
      g_cpu.S = saved_S;
      g_snes->nmi_pending = false;
      if (so_nmidiag_on()) {
        fprintf(stderr,
                "[nmidiag] handler hostf=%d gf=%llu in=%06X out=%06X "
                "master=%llu\n",
                counter_global_frames, snes_guest_frame_count(),
                (unsigned)(_resume_in & 0xFFFFFFu),
                (unsigned)(interp_bridge_lle_resume_pc() & 0xFFFFFFu),
                (unsigned long long)g_cpu.master_cycles);
      }
    }

    uint32_t pc = interp_bridge_lle_resume_pc();
    if ((pc == 0xC084B2u || pc == 0xC084B4u) && g_snes->vIrqEnabled) {
      g_snes->inIrq = true;
      const uint16_t saved_S = g_cpu.S;
      cpu_push_interrupt_frame(&g_cpu);
      interp_bridge_run_interrupt(&g_cpu, 0x00FEBD);
      g_cpu.S = saved_S;
      g_snes->inIrq = false;
      resume = interp_bridge_lle_resume_pc();
      if (!resume) resume = 0x00FEC1;
      continue;
    }
    break;
  }

  /* Conditional VBLANK sync: if the CPU is stuck waiting for IRQ
   * at $00FEBD (the IRQ vector) after frame 10, force the beam
   * to VBLANK so the NMI handler can fire and unblock the game.
   * During frames 1-5 the game is still booting, so we skip this. */
  uint32_t pc = interp_bridge_lle_resume_pc();
  /* SONDA DEL CORTE Y EL HANDSHAKE (SNESRECOMP_HANDSHAKE_CUT=1, dev, BEAM 22.90).
   *
   * Una linea por frame de host, DESPUES de la vuelta del invitado y ANTES de
   * cualquier entrega: dice en que PC se quedo el invitado, donde esta el haz y
   * si el comparador de la IRQ ya vencio sin entregar. `hs=1` marca los PC del
   * bucle del handshake del APU que mide BEAM 22.89 ($C08AF3/$C08AF5 leen
   * $2140; $C08A5B/$C08A5D son su ida y vuelta). Solo lectura: no toca la
   * entrega ni el reloj. */
  { static int hc = -1;
    if (hc < 0) { const char *e = getenv("SNESRECOMP_HANDSHAKE_CUT");
                  hc = (e && e[0] && e[0] != '0') ? 1 : 0; }
    if (hc && g_snes) {
      const int hs = (pc == 0xC08AF3u || pc == 0xC08AF5u ||
                      pc == 0xC08A5Bu || pc == 0xC08A5Du) ? 1 : 0;
      /* `vencida` = el comparador de IRQ ya paso su linea y no hay entrega en
       * curso. `vT` es la linea programada y `v` la del haz en este instante. */
      const int vencida = (g_snes->vIrqEnabled && !g_snes->inIrq &&
                           g_snes->vTimer <= 261u &&
                           g_snes->vPos >= g_snes->vTimer) ? 1 : 0;
      fprintf(stderr,
              "[cut] f=%d pc=%06X v=%u h=%u hs=%d vencida=%d vIrq=%d vT=%u "
              "inIrq=%d inNmi=%d master=%llu\n",
              counter_global_frames, (unsigned)pc, (unsigned)g_snes->vPos,
              (unsigned)g_snes->hPos, hs, vencida, (int)g_snes->vIrqEnabled,
              (unsigned)g_snes->vTimer, (int)g_snes->inIrq,
              (int)g_snes->inNmi, (unsigned long long)g_cpu.master_cycles);
    }
  }
  if (pc == 0x00FEBD && counter_global_frames > 10) {
    snes_sync_master_clock(g_snes, 225 * 1364);
  }

  /* CPU de proceso vs reloj de pared. Es la unica forma de distinguir
   * "el hilo calcula" de "el hilo espera": si el CPU del proceso queda muy
   * por debajo del reloj, el fotograma esta parado (sincronizacion, espera de
   * evento, device); si van juntos, es trabajo real. */
  /* env-gated per-frame hot-spot stat (SNESRECOMP_HOTSTAT=1): cuantas
   * instrucciones se interpretaron y cuantas lecturas al puerto del SPC700
   * ($2140-$217F) se hicieron, y cuanto TIEMPO DE HOST se llevaron. Con esto
   * se decide si un fotograma lento es el bucle del handshake $C0:859D o
   * otra cosa. Los contadores se puesta a cero aqui, que es el fin de frame. */
  { static int hs = -1;
    if (hs < 0) { const char *e = getenv("SNESRECOMP_HOTSTAT");
                  hs = (e && e[0] && e[0] != '0') ? 1 : 0; }
    if (hs) {
      extern uint64_t g_hm_ops, g_hm_apu_reads, g_hm_apu_ns;
      extern uint64_t g_hm_iter_ns, g_hm_op_ns;
      extern uint64_t g_hm_bus_ns, g_hm_bus_n;
      extern uint64_t g_apu_cycles_offered, g_apu_cycles_run;
      fprintf(stderr, "[hstat] f=%d ops=%llu apuRd=%llu busRd=%llu | msBucle=%.2f "
                      "msOpcode=%.2f msBus=%.2f msApu=%.2f | spcOfrecido=%llu "
                      "spcEjecutado=%llu spcPerdido=%lld\n",
              counter_global_frames, (unsigned long long)g_hm_ops,
              (unsigned long long)g_hm_apu_reads,
              (unsigned long long)g_hm_bus_n,
              (double)g_hm_iter_ns / 1e6, (double)g_hm_op_ns / 1e6,
              (double)g_hm_apu_ns / 1e6,
              (double)(g_hm_iter_ns - g_hm_op_ns - g_hm_apu_ns) / 1e6,
              (unsigned long long)g_apu_cycles_offered,
              (unsigned long long)g_apu_cycles_run,
              (long long)g_apu_cycles_offered - (long long)g_apu_cycles_run);
      { extern uint64_t g_yield_irq, g_yield_deadline, g_yield_quiesc,
                     g_yield_wai;
        printf("       yIrq=%llu yDL=%llu yQuiesc=%llu yWai=%llu\n",
               (unsigned long long)g_yield_irq,
               (unsigned long long)g_yield_deadline,
               (unsigned long long)g_yield_quiesc,
               (unsigned long long)g_yield_wai);
        g_yield_irq = 0; g_yield_deadline = 0; g_yield_quiesc = 0;
        g_yield_wai = 0; }
      { extern uint64_t g_apu_port_writes, g_apu_port_queue_max,
                     g_apu_port_dropped;
        extern unsigned apu_portQueueDepth(void *);
        printf("       pWrite=%llu pCola=%u pColaMax=%llu pDesc=%llu\n",
               (unsigned long long)g_apu_port_writes,
               g_snes->apu ? (unsigned)apu_portQueueDepth(g_snes->apu) : 0u,
               (unsigned long long)g_apu_port_queue_max,
               (unsigned long long)g_apu_port_dropped);
        g_apu_port_writes = 0; g_apu_port_queue_max = 0;
        g_apu_port_dropped = 0; }
      g_hm_ops = 0; g_hm_apu_reads = 0; g_hm_apu_ns = 0;
      g_hm_iter_ns = 0; g_hm_op_ns = 0; g_hm_bus_ns = 0; g_hm_bus_n = 0;
      g_apu_cycles_offered = 0; g_apu_cycles_run = 0;
    } }
  /* env-gated per-frame render-state trace (SNESRECOMP_FRAME_STATE=1):
   * logged just before SoDrawPpuFrame, so inidisp is exactly what the
   * renderer will see. Diagnostic only; zero cost when unset. */
  /* Volcado del CONTENIDO INTEGRO del WRAM bajo ($0000-$00FF) fotograma a
   * fotograma, en el mismo formato que el oraculo de Mesen. Es la
   * herramienta mas directa para responder a la pregunta que de verdad
   * importa: en que fotograma y en que byte el motor se separa de hardware.
   * El handshake de $2140 lee $4A de ahi, asi que cuando el motor no
   * converge se ve en este fichero. SNESRECOMP_WRAM0=<fichero> lo activa y
   * SNESRECOMP_WRAM0_HASTA=<n> acota la ventana (200 por defecto): 256
   * lecturas por fotograma se notan si se dejan fuera de ella. */
  { static FILE *w0 = NULL; static int w0_tried = 0;
    static int w0_hasta = 0;
    if (!w0_tried) {
      w0_tried = 1;
      const char *pth = getenv("SNESRECOMP_WRAM0");
      if (pth && pth[0]) {
        w0 = fopen(pth, "wb");
        const char *hs = getenv("SNESRECOMP_WRAM0_HASTA");
        w0_hasta = (hs && hs[0]) ? atoi(hs) : 200;
        if (w0)
          fprintf(w0, "# motor WRAM $0000-$00FF integro. fr	gf	master	wram0hex\n");
        else
          fprintf(stderr, "[wram0] no he podido abrir '%s'\n", pth);
      }
    }
    if (w0 && counter_global_frames <= w0_hasta && g_snes) {
      fprintf(w0, "%d	%llu	%llu	",
              counter_global_frames,
              snes_guest_frame_count(),
              (unsigned long long)g_cpu.master_cycles);
      for (int a = 0; a < 0x100; a++)
        fprintf(w0, "%02X", (unsigned)g_cpu.ram[a & 0x1FFFFu]);
      fprintf(w0, "\n");
      fflush(w0);   /* por si el proceso se mata desde fuera */
    }
  }
  { static int fs = -1; static long fs_from = 0;
    if (fs < 0) { const char *e = getenv("SNESRECOMP_FRAME_STATE");
                  fs = (e && e[0] && e[0] != '0') ? 1 : 0;
                  const char *fr = getenv("SNESRECOMP_FRAME_STATE_FROM");
                  if (fr && fr[0]) fs_from = atol(fr); }
    if (fs && counter_global_frames >= fs_from) {
      /* Guest-clock + observable state per frame, so a recording made on
       * hardware can be aligned on the guest clock instead of the host frame
       * index (a host frame may cover many guest frames). Fields appended
       * after inidisp keep prefix parsers working. pad/r4200 mirror the
       * oracle columns: the pad word the guest reads this frame and the
       * reconstructed $4200 byte (NMI/hIRQ/vIRQ/auto-joypad). */
      fprintf(stderr, "[fstate] f=%d nmiEn=%d resume=%06X inidisp=%02X "
                      "cpu=%llu master=%llu pad=%04X r4200=%02X hIrq=%d vIrq=%d "
                      "irq=%llu nmi=%llu vTimer=%u E4=%04X DA=%02X AFB=%02X "
                      "AFD=%04X D01=%02X DB=%02X PB=%02X DP=%04X S=%04X "
                      "A=%04X X=%04X Y=%04X P=%02X "
                      /* Color math y base del tilemap: la transicion al combate
                       * mueve BG4SC por linea y colorea por scanline, asi que sin
                       * estos cuatro no se puede saber si el cuadro sale mal por
                       * paleta (fix/cg) o por geometria (bg4sc/bgmode). Campos
                       * AL FINAL para no romper los parsers de prefijo. */
                      "cg=%02X cgw=%02X fix=%04X bgmode=%02X bg4sc=%02X "
                      /* $212C/$212D: si el subscreen no habilita ninguna capa,
                       * la math contra subscreen DEBE usar el backdrop (CGRAM[0]);
                       * sin estos dos bytes no se puede saber si el render lee un
                       * buffer valido o basura de la linea anterior. */
                      "tm=%02X ts=%02X\n",
              counter_global_frames, g_snes->nmiEnabled,
              (unsigned)interp_bridge_lle_resume_pc(),
              g_ppu ? (int)g_ppu->inidisp : -1,
              (unsigned long long)g_cpu.cycles,
              (unsigned long long)g_cpu.master_cycles,
              (unsigned)g_snes->input1_currentState,
              (unsigned)((g_snes->nmiEnabled   ? 0x80u : 0u) |
                         (g_snes->vIrqEnabled  ? 0x20u : 0u) |
                         (g_snes->hIrqEnabled  ? 0x10u : 0u) |
                         (g_snes->autoJoyRead  ? 0x01u : 0u)),
              (int)g_snes->hIrqEnabled, (int)g_snes->vIrqEnabled,
              (unsigned long long)g_interp_irq_entries,
              (unsigned long long)g_interp_nmi_entries,
              (unsigned)g_snes->vTimer,
              (unsigned)cpu_read16(&g_cpu, 0x00, 0x00E4),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x00DA),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x0AFB),
              (unsigned)cpu_read16(&g_cpu, 0x00, 0x0AFD),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x0D01),
              /* DB (banco de datos) decide a que espacio van los accesos
               * absolutos del invitado: `LDA $4806` (registro S-DD1) sale por
               * I/O con DB=$00 y cae en WRAM con DB=$7E/$7F.  Hardware
               * sostiene DB=$00 en los 2000 frames de la traza, asi que
               * cualquier DB != 0 aqui es divergencia de banco, no de flujo. */
              (unsigned)g_cpu.DB, (unsigned)g_cpu.PB,
              (unsigned)g_cpu.D, (unsigned)g_cpu.S,
              /* Oraculo de estado: el trace de Mesen trae a/x/y/sp/d/db/p por
               * frame, y el recomp no tiene PC que comparar (CpuState no
               * guarda PC: el codigo AOT usa control de flujo nativo y el LLE
               * solo publica su punto de reanudacion). Los registros SI son
               * estado del invitado y se pueden alinear por reloj: si se
               * mantienen iguales durante miles de frames y en un punto se
               * despegan, ese punto es la divergencia (no el ruido de ±1
               * instruccion del instante de muestreo). */
              (unsigned)g_cpu.A, (unsigned)g_cpu.X, (unsigned)g_cpu.Y,
              (unsigned)g_cpu.P,
              g_ppu ? (unsigned)g_ppu->cgadsub : 0u,
              g_ppu ? (unsigned)g_ppu->cgwsel : 0u,
              g_ppu ? (unsigned)g_ppu->fixedColor : 0u,
              g_ppu ? (unsigned)g_ppu->bgmode : 0u,
              g_ppu ? (unsigned)g_ppu->bgXsc[3] : 0u,
              g_ppu ? (unsigned)g_ppu->screenEnabled[0] : 0u,
              g_ppu ? (unsigned)g_ppu->screenEnabled[1] : 0u);
      /* Ramo del handler de V-IRQ $C0:0221 (medido por desensamblado, no
       * supuesto):
       *   $C0:0229 TCD #$0000      -> DP=$0000 ; $C0:022F/0230 -> DB=$00
       *   $C0:0234 LDA $D8          tipo de IRQ (1 -> JMP $02B0, 2 -> JMP $025F)
       *   $C0:0244 LDA $F7/EOR #1/STA $F7   conmutador de medio-frame
       *   $C0:024C INC $E1          contador de ticks del handler
       * Si la columna `irq` sube pero $E1 no, el vector entra y el handler se
       * queda dentro ANTES del INC: ahi esta el cuelgue, y ningun cfg lo
       * arregla porque $C0:0221 cae a interp_tier_dispatch (LLE), sin cuerpo
       * AOT. Diagnostico puro; coste cero si SNESRECOMP_FRAME_STATE no esta. */
      fprintf(stderr, "[irqstate] f=%d D8=%02X E1=%02X F7=%02X AF8=%02X\n",
              counter_global_frames,
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x00D8),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x00E1),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x00F7),
              (unsigned)cpu_read8(&g_cpu, 0x00, 0x0AF8));
    }
  }

  /* env-gated object-table dump (SNESRECOMP_FRAME_OBJTABLE=<n_slots>).
   *
   * The per-frame dispatcher at $C6:2D45 walks 0x40 slots of 0x40 bytes from
   * WRAM $7E:2000 and runs the update routine of every slot whose flag word
   * has bit 15 set; that is the code that actually moves the player. The
   * hardware trace we have carries registers, PC, DB and pad, but NOT WRAM, so
   * the object table is ours to observe: dumping the first N slots once per
   * guest frame is what lets us find the exact frame where a guided walk
   * leaves the path and which field changed first.
   *
   * SNESRECOMP_FRAME_OBJTABLE_FROM/_TO bound the window (guest frames) so a
   * run only pays for the frames that matter. Diagnostic only; zero cost when
   * the variable is unset.
   *
   * Reads the RAW WRAM array, not cpu_read8(): cpu_read8 latches open_bus and
   * calls cart_note_cpu_bus, so a 4 KB-per-frame dump perturbs the very state
   * it is trying to observe (measured: with 64 slots the table read as zero,
   * with 1 slot it was alive). $7E:xxxx is g_ram[xxxx]. */
  { static int obj_n = -1; static long obj_from = 0, obj_to = -1;
    if (obj_n < 0) {
      const char *e = getenv("SNESRECOMP_FRAME_OBJTABLE");
      obj_n = (e && e[0] && e[0] != '0') ? atoi(e) : 0;
      if (obj_n < 0) obj_n = 0;
      if (obj_n > 0x40) obj_n = 0x40;   /* the whole table, 0x2000-0x2FFF */
      const char *fr = getenv("SNESRECOMP_FRAME_OBJTABLE_FROM");
      if (fr && fr[0]) obj_from = atol(fr);
      const char *to = getenv("SNESRECOMP_FRAME_OBJTABLE_TO");
      if (to && to[0]) obj_to = atol(to);
    }
    if (obj_n > 0 && counter_global_frames >= obj_from
        && (obj_to < 0 || counter_global_frames <= obj_to)) {
      fprintf(stderr, "[objtab] f=%d", counter_global_frames);
      for (int s = 0; s < obj_n; s++) {
        unsigned base = 0x2000u + (unsigned)s * 0x40u;
        fprintf(stderr, " %02X:", s);
        for (int b = 0; b < 0x40; b++)
          fprintf(stderr, "%02X",
                  (unsigned)g_cpu.ram[(base + b) & 0x1FFFFu]);
      }
      fputc('\n', stderr);
    }
  }
}
