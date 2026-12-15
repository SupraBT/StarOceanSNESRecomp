
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>


#include "apu.h"
#include "snes.h"
#include "spc.h"
#include "dsp.h"
#include "../audio_trace.h"

static const uint8_t bootRom[0x40] = {
  0xcd, 0xef, 0xbd, 0xe8, 0x00, 0xc6, 0x1d, 0xd0, 0xfc, 0x8f, 0xaa, 0xf4, 0x8f, 0xbb, 0xf5, 0x78,
  0xcc, 0xf4, 0xd0, 0xfb, 0x2f, 0x19, 0xeb, 0xf4, 0xd0, 0xfc, 0x7e, 0xf4, 0xd0, 0x0b, 0xe4, 0xf5,
  0xcb, 0xf4, 0xd7, 0x00, 0xfc, 0xd0, 0xf3, 0xab, 0x01, 0x10, 0xef, 0x7e, 0xf4, 0x10, 0xeb, 0xba,
  0xf6, 0xda, 0x00, 0xba, 0xf4, 0xc4, 0xf4, 0xdd, 0x5d, 0xd0, 0xdb, 0x1f, 0x00, 0x00, 0xc0, 0xff
};

Apu* apu_init(void) {
  Apu* apu = calloc(1, sizeof(Apu));  /* zero padding: saveload/co-sim hash determinism */
  apu->spc = spc_init(apu);
  apu->dsp = dsp_init(apu->ram);
  apu_clearPortQueue(apu);
  return apu;
}

void apu_free(Apu* apu) {
  spc_free(apu->spc);
  dsp_free(apu->dsp);
  free(apu);
}

void apu_reset(Apu* apu) {
  apu->romReadable = true; // before resetting spc, because it reads reset vector from it
  spc_reset(apu->spc);
  dsp_reset(apu->dsp);
  memset(apu->ram, 0, sizeof(apu->ram));
  apu->dspAdr = 0;
  apu->cycles = 0;
  memset(apu->inPorts, 0, sizeof(apu->inPorts));
  memset(apu->outPorts, 0, sizeof(apu->outPorts));
  for(int i = 0; i < 3; i++) {
    apu->timer[i].cycles = 0;
    apu->timer[i].divider = 0;
    apu->timer[i].target = 0;
    apu->timer[i].counter = 0;
    apu->timer[i].enabled = false;
  }
  apu->cpuCyclesLeft = 7;
  apu->portClock = 0;
  apu_clearPortQueue(apu);
}

void apu_clearPortQueue(Apu* apu) {
  apu->portQHead = apu->portQTail = 0;
  apu->portGuestAnchor = 0;
  apu->portTargetAnchor = 0;
  apu->portLastGuest = 0;
  apu->portLastTarget = 0;
  apu->portTimeValid = false;
}

/* Diagnostico: escrituras de puerto que EL INVITADO ha hecho llegar al SPC y
 * profundidad de la cola de puertos pendientes.  Si la cola no baja de cero el
 * invitado entrega su audio pero el DSP nunca lo ve (silencio con musica
 * sonando por dentro). */
uint64_t g_apu_port_writes = 0;
/* Escrituras del SPC700 a sus propios puertos ($F4-$F7) y al DSP ($F2/$F3).
 * El hardware produce 11.002 / 3.095 / ~3,2 por fotograma; si aqui sale 0, el
 * motor de sonido esta esperando una respuesta que nunca le llega. */
uint64_t g_spc_port_w = 0;
uint64_t g_spc_dsp_adr = 0;
uint64_t g_spc_dsp_dat = 0;
uint64_t g_apu_port_queue_max = 0;
uint64_t g_apu_port_dropped = 0;

/* PERDIDA DE BYTES EN LOS PUERTOS DE ENTRADA. Los puertos $F4-$F7 del SPC700
 * son un unico registro de un byte: si el invitado escribe el byte N+1 antes de
 * que el SPC700 lea el byte N, el N se pierde y no hay ningun aviso (la cola de
 * eventos sigue vacia, porque la escritura anterior YA se aplico). El driver de
 * sonido de Star Ocean transfiere ~7.460 bytes de golpe con $
 * 2140, asi que basta un instante de desfase del SPC700 para corromper el BRAM
 * entero y dejar el motor de sonido mudo. Este contador mide exactamente eso. */
uint64_t g_inp_overwritten = 0;
/* ULTIMO valor que el invitado escribio en cada puerto $2140-$2143, y cuantos
 * bytes ha puesto en cada uno. El log de eventos por bajon de FPS (evlog.c)
 * necesita esto POR FOTOGRAMA, y muestrear el valor "actual" una vez por
 * fotograma no sirve: entre dos muestras el invitado puede haber escrito
 * cientos de veces y el valor que se veria no seria el ultimo. Se actualiza
 * aqui, en el punto de entrega, que es el unico sitio donde es cierto. */
uint8_t  g_apu_last_port_w[4] = {0, 0, 0, 0};
uint64_t g_apu_port_wcount[4] = {0, 0, 0, 0};
/* Lecturas de $F4-$F7 por el SPC700. El motor de sonido sano LEE el flujo de
 * bytes a ritmo constante; si se estanca, el SPC esta aparcado en un bucle de
 * espera y no esta leyendo nada. */
uint64_t g_spc_port_reads[4] = {0, 0, 0, 0};
/* HUELLA DEL FLUJO DE PUERTOS: FNV-1a sobre la secuencia (puerto, valor) de
 * TODAS las escrituras que el invitado entrega al SPC700, en orden. Comparar la
 *.huella acumulada en un frame de invitado dado entre dos configuraciones dice
 * si el invitado entrego los MISMOS bytes, sin volcar 60.000 lineas. */
uint64_t g_apu_stream_hash = 1469598103934665603ull;
/* ESCRITURAS AL BRAM POR PAGINA de 4 KiB. El IPL del SPC700 descomprime el
 * motor de sonido dentro del BRAM; si esa subida se queda a medias, el motor
 * arranca (hace su tick por frame) pero le faltan las tablas de secuencia y las
 * muestras, y entonces: los SFX suenan, la musica no, y en el cambio de tema
 * sale un chasquido de BRR basura. 16 contadores, uno por pagina. */
uint64_t g_bram_page_w[16] = {0};
/* A QUE REGISTRO DEL DSP APUNTA CADA ESCRITURA. El invitado NO escribe nunca
 * a $2144-$214F: `apu_writePortNow` hace `port &= 3`, asi que el CPU solo ve
 * $2140-$2143, y los registros de voz se programan de forma indirecta
 * escribiendo el indice en $2140 y luego el dato en $2141. Contar escrituras
 * "a $2144-$214F" no contaria nada: hay que contar el indice que viaja por
 * $2140. Indice 0-3 = DIR/master/vol/clear, 4-15 = las 8 voces (VXL, PVOL,
 * PCSR, BRR, C0/C1, ADSR, ORAM/SADL/SAHI, NRHA), 6-7 dir, 15 = DIR.
 * 16 contadores, uno por registro del DSP. */
uint64_t g_dsp_reg_sel[16] = {0};
/* EL DATO de cada escritura a $2141, atribuido al registro que el invitado
 * selecciono antes por $2140. El contador de arriba solo dice QUE registro se
 * toca; este dice QUE VALOR se le pone. Hace falta porque con deadline=1 los
 * contadores por registro son identicos a los de deadline=0 y aun asi las
 * voces no suenan: la unica diferencia que puede quedar es el contenido.
 *   g_dsp_reg_dw    escrituras de dato por registro
 *   g_dsp_reg_hash  FNV-1a del flujo de datos de ese registro, EN ORDEN: si
 *                   dos configuraciones escriben la misma secuencia, los hash
 *                   coinciden; si difieren en un solo byte, no. Es el mismo
 *                   truco que g_apu_stream_hash, pero por registro para poder
 *                   señalar CUAL registro es el que no coincide.
 *   g_dsp_reg_last  ultimo valor escrito, para leerlo a ojo en la traza */
uint64_t g_dsp_reg_dw[16] = {0};
uint64_t g_dsp_reg_hash[16] = {0};
uint8_t  g_dsp_reg_last[16] = {0};
static uint8_t g_dsp_last_reg = 0;
static uint8_t g_inp_dirty[4] = {0, 0, 0, 0};

void apu_writePortNow(Apu* apu, uint8_t port, uint8_t val) {
  g_apu_port_writes++;
  port &= 3;
  /* $2140 lleva el indice del registro del DSP. Se cuenta aqui, en el punto de
   * entrega, que es el unico sitio donde es cierto (ver g_apu_last_port_w). */
  if (port == 0) {
    g_dsp_last_reg = val & 0x0F;
    g_dsp_reg_sel[g_dsp_last_reg]++;
  } else if (port == 1) {
    /* $2141 es el puerto de DATOS del DSP: lo que se guarda es el valor, y
     * pertenece al registro que la escritura anterior a $2140 selecciono. */
    unsigned _r = g_dsp_last_reg;
    g_dsp_reg_dw[_r]++;
    g_dsp_reg_last[_r] = val;
    g_dsp_reg_hash[_r] ^= (uint64_t)val;
    g_dsp_reg_hash[_r] *= 1099511628211ull;
  }
  g_apu_last_port_w[port] = val;
  g_apu_port_wcount[port]++;
  { extern void audio_trace_emit(const char *, const char *, unsigned, unsigned,
                                 const char *);
    audio_trace_emit("w214x", "cpu", 0x2140 + port, val, ""); }
  if (g_inp_dirty[port]) g_inp_overwritten++;
  g_inp_dirty[port] = 1;
  g_apu_stream_hash ^= (uint64_t)((port << 8) | val);
  g_apu_stream_hash *= 1099511628211ull;
  apu->inPorts[port] = val;
  audio_trace_on_cpu_port_apply(port, val);
}

static void apu_applyPortWrite(Apu* apu, const ApuPortWrite *w) {
  apu_writePortNow(apu, w->port, w->val);
}

uint32_t apu_portQueueDepth(const Apu* apu) {
  return apu->portQTail - apu->portQHead;
}

bool apu_schedulePortWrite(Apu* apu, uint8_t port, uint8_t val,
                           uint64_t guest_cycle) {
  if (apu_portQueueDepth(apu) >= APU_PORT_QUEUE_LEN) {
    g_apu_port_dropped++;
    return false;
  }
  if (apu_portQueueDepth(apu) > g_apu_port_queue_max)
    g_apu_port_queue_max = apu_portQueueDepth(apu);

  /* Establish a correspondence between guest time and wherever the
   * callback-driven SPC is now. If the callback later runs ahead, rebase at
   * the new current point; future guest deltas are still preserved. */
  if (!apu->portTimeValid || guest_cycle < apu->portLastGuest) {
    apu->portGuestAnchor = guest_cycle;
    apu->portTargetAnchor = apu->portClock;
    apu->portTimeValid = true;
  }

  uint64_t target = apu->portTargetAnchor +
                    (guest_cycle - apu->portGuestAnchor);
  if (target < apu->portClock) {
    apu->portGuestAnchor = guest_cycle;
    apu->portTargetAnchor = apu->portClock;
    target = apu->portClock;
  }
  if (target < apu->portLastTarget)
    target = apu->portLastTarget;

  ApuPortWrite *w = &apu->portQueue[apu->portQTail & (APU_PORT_QUEUE_LEN - 1)];
  w->target_cycle = target;
  w->port = (uint8_t)(port & 3);
  w->val = val;
  apu->portQTail++;
  apu->portLastGuest = guest_cycle;
  apu->portLastTarget = target;
  return true;
}

/* Apply all CPU bus events due before this SPC cycle executes. */
static void apu_drainPortQueue(Apu* apu) {
  while (apu->portQHead != apu->portQTail) {
    ApuPortWrite *w = &apu->portQueue[apu->portQHead & (APU_PORT_QUEUE_LEN - 1)];
    if (w->target_cycle > apu->portClock)
      break;
    apu_applyPortWrite(apu, w);
    apu->portQHead++;
  }
}

bool apu_runUntilPortQueueEmpty(Apu* apu, uint32_t max_cycles) {
  while (apu->portQHead != apu->portQTail) {
    if (max_cycles-- == 0)
      return false;
    apu_cycle(apu);
  }
  return true;
}

/* SONDA DEL ANCLA DEL APU (solo lectura, apagada por defecto).
 *
 * POR QUE. En el arranque el SPC ha vivido 55,8 frames de APU cuando el
 * invitado ya lleva 76,7 (BEAM 22.99). El limite de cada frame lo pone
 * `rtl_sync_apu_frame_boundary()` en ciclo de invitado y esta funcion lo
 * convierte a ciclo de APU con el ancla (`portGuestAnchor` /
 * `portTargetAnchor`). La sonda dice, por llamada, si el limite llega bien, si
 * el objetivo sale por debajo del reloj del SPC (0 ciclos hechos) o si lo que
 * falla es el ancla. Sirve para las dos llamadas: la del limite de frame y la
 * de `rtl_sync_apu_to_cpu_locked()`.
 *
 *   SNESRECOMP_APU_ANCHOR_TRACE=<n>  maximo de lineas (1 -> 200)
 *
 * Una linea por llamada:
 *   [anchor] n=<i> f=<host> req=<ciclo invitado pedido> clock=<ciclo APU al
 *   entrar> anchor=<ancla invitado>/<ancla APU> target=<objetivo calculado>
 *   last=<portLastTarget> ran=<ciclos hechos> ok=<1 llena, 0 tope, s si salta>
 * Inerte sin la variable y sin coste cuando esta apagada (una comprobacion
 * estatica por llamada). */
/* DE DONDE SALE CADA CICLO DE APU (solo lectura, apagado por defecto).
 *
 * POR QUE. En `f 1..3` el limite de frame no cobra nada (portTimeValid falso,
 * BEAM 22.100) y sin embargo el APU avanza 14.633 ciclos por frame. Los
 * llamadores de `apu_cycle` fuera de este fichero son solo dos, asi que basta
 * con marcarlos: 0 = el resto (sondas internas), 1 = limite de frame,
 * 2 = `snes_catchupApu` (relleno por reloj), 3 = el bucle de escritura del
 * puerto en `RtlApuWrite`. Con SNESRECOMP_APU_ANCHOR_TRACE la linea del ancla
 * lleva el acumulado de los cuatro. */
int g_apu_cycle_site = 0;
static uint64_t g_apu_cycles_by_site[4];
static int g_apu_site_probe = -1;

/* Quien llama: 0 = sincronia por instruccion (rtl_sync_apu_to_cpu_locked),
 * 1 = limite de frame (rtl_sync_apu_frame_boundary). Con
 * `SNESRECOMP_APU_ANCHOR_SITE=1` la sonda solo escribe las llamadas del
 * limite, que son las que interesan para el desvio del arranque; sin esa
 * variable escribe todas y el arranque se ralentiza (una linea por llamada). */
int g_apu_anchor_site = 0;

static void apu_anchor_trace(Apu* apu, uint64_t guest_cycle, uint64_t target,
                             uint64_t before, uint64_t ran, char status) {
  static int _en = -1, _site = 0;
  static long _max = 200, _n = 0;
  extern int snes_frame_counter;
  if (_en < 0) {
    const char *e = getenv("SNESRECOMP_APU_ANCHOR_TRACE");
    _en = (e && e[0] && e[0] != '0') ? 1 : 0;
    _max = e ? strtol(e, NULL, 10) : 0;
    if (_max <= 1) _max = 200;
    const char *s = getenv("SNESRECOMP_APU_ANCHOR_SITE");
    _site = (s && s[0] && s[0] != '0') ? 1 : 0;
  }
  if (!_en || _n >= _max)
    return;
  if (_site && g_apu_anchor_site != 1)
    return;
  _n++;
  fprintf(stderr,
          "[anchor] n=%ld f=%d site=%d req=%llu clock=%llu anchor=%llu/%llu "
          "target=%llu last=%llu ran=%llu q=%u ok=%c "
          "s=%llu/%llu/%llu/%llu\n",
          _n, snes_frame_counter, g_apu_anchor_site,
          (unsigned long long)guest_cycle,
          (unsigned long long)before,
          (unsigned long long)apu->portGuestAnchor,
          (unsigned long long)apu->portTargetAnchor,
          (unsigned long long)target,
          (unsigned long long)apu->portLastTarget,
          (unsigned long long)ran, (unsigned)apu_portQueueDepth(apu), status,
          (unsigned long long)g_apu_cycles_by_site[0],
          (unsigned long long)g_apu_cycles_by_site[1],
          (unsigned long long)g_apu_cycles_by_site[2],
          (unsigned long long)g_apu_cycles_by_site[3]);
}

bool apu_runToGuestCycle(Apu* apu, uint64_t guest_cycle,
                         uint32_t max_cycles) {
  uint64_t before = apu->portClock;
  if (!apu->portTimeValid || guest_cycle < apu->portGuestAnchor) {
    apu_anchor_trace(apu, guest_cycle, 0, before, 0, 's');
    return true;
  }

  uint64_t target = apu->portTargetAnchor +
                    (guest_cycle - apu->portGuestAnchor);
  if (target < apu->portLastTarget)
    target = apu->portLastTarget;

  for (;;) {
    bool due_event = false;
    if (apu->portQHead != apu->portQTail) {
      const ApuPortWrite *w =
          &apu->portQueue[apu->portQHead & (APU_PORT_QUEUE_LEN - 1)];
      due_event = w->target_cycle <= target;
    }
    if (apu->portClock >= target && !due_event) {
      apu_anchor_trace(apu, guest_cycle, target, before,
                       apu->portClock - before, 'e');
      return true;
    }
    if (max_cycles-- == 0) {
      apu_anchor_trace(apu, guest_cycle, target, before,
                       apu->portClock - before, 'm');
      return false;
    }
    apu_cycle(apu);
  }
}

bool apu_waitForTransferReady(Apu* apu, uint8_t request_port,
                              uint8_t request_value, uint32_t max_cycles) {
  for (;;) {
    if (apu->outPorts[0] == 0xaa && apu->outPorts[1] == 0xbb)
      return true;
    if (apu->inPorts[request_port & 3] != request_value)
      apu_writePortNow(apu, request_port, request_value);
    if (max_cycles-- == 0)
      return false;
    apu_cycle(apu);
  }
}

bool apu_finishHleTransfer(Apu* apu, uint16_t final_pc,
                           uint32_t max_cycles) {
  apu_writePortNow(apu, 2, (uint8_t)final_pc);
  apu_writePortNow(apu, 3, (uint8_t)(final_pc >> 8));
  apu_writePortNow(apu, 1, 0);
  apu_writePortNow(apu, 0, 0xcc);
  for (;;) {
    if (apu->outPorts[0] == 0xcc) {
      memset(apu->inPorts, 0, 4);
      return true;
    }
    if (max_cycles-- == 0)
      return false;
    apu_cycle(apu);
  }
}

void apu_saveload(Apu *apu, SaveLoadInfo *sli) {
  sli->func(sli, apu->ram, offsetof(Apu, pad) + 6 - offsetof(Apu, ram));
  dsp_saveload(apu->dsp, sli);
  spc_saveload(apu->spc, sli);
}

extern uint64_t g_spc_pc_histogram[0x10000];
extern int g_spc_pc_max_seen;

void apu_spc_pc_hist_register(void);

void apu_cycle(Apu* apu) {
  if (g_apu_site_probe < 0) {
    const char *e = getenv("SNESRECOMP_APU_ANCHOR_TRACE");
    g_apu_site_probe = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  if (g_apu_site_probe)
    g_apu_cycles_by_site[g_apu_cycle_site & 3]++;
  apu_spc_pc_hist_register();
  apu_drainPortQueue(apu);
  /* SNESRECOMP_APUDUMP=<fichero> (+ _FRAME=n, por defecto 6): vuelca los 64 KiB
   * de APU-RAM una sola vez, en ese fotograma de anfitrion, y los registros del
   * SPC al lado. Sirve para diferenciar byte a byte contra el volcado de Mesen y
   * separar "subida incompleta" de "driver distinto". Inerte sin la variable. */
  { static int _ad = -1; static int _ad_frame = 6; static const char *_ad_path = NULL;
    static int _ad_done = 0;
    extern int snes_frame_counter;
    if (_ad < 0) {
      const char *e = getenv("SNESRECOMP_APUDUMP");
      const char *fr = getenv("SNESRECOMP_APUDUMP_FRAME");
      _ad = (e && e[0] && e[0] != '0') ? 1 : 0;
      _ad_path = e;
      if (fr) _ad_frame = atoi(fr);
    }
    if (_ad && !_ad_done && snes_frame_counter >= _ad_frame) {
      _ad_done = 1;
      FILE *f = fopen((_ad_path[0] == '1') ? "apudump.bin" : _ad_path, "wb");
      if (f) {
        fwrite(apu->ram, 1, 0x10000, f);
        fclose(f);
        char reg[512];
        snprintf(reg, sizeof(reg), "%s.regs", _ad_path);
        FILE *r = fopen(reg, "w");
        if (r) {
          fprintf(r, "f\t%d\npc\t%04X\na\t%02X\nx\t%02X\ny\t%02X\nsp\t%02X\np\t%02X\napu_cycles\t%llu\n",
                  snes_frame_counter, (unsigned)apu->spc->pc,
                  (unsigned)apu->spc->a, (unsigned)apu->spc->x,
                  (unsigned)apu->spc->y, (unsigned)apu->spc->sp,
                  (unsigned)apu->spc->p, (unsigned long long)apu->cycles);
          fclose(r);
        }
      }
    }
  }

  /* SNESRECOMP_APUDUMP_EVERY=n (+ SNESRECOMP_APUDUMP_DIR=<carpeta>): volcado
   * seriado cada n fotogramas de anfitrion, con indice fotograma->ciclos de APU.
   * Para que existe: alinear contra hardware por ciclos de APU y encontrar el
   * PRIMER byte que se separa, que es el testigo de la primera decision tomada
   * en distinto orden. Inerte sin la variable. */
  { static int _ae = -1; static int _ae_every = 0; static const char *_ae_dir = NULL;
    static int _ae_last = -1;
    extern int snes_frame_counter;
    if (_ae < 0) {
      const char *e = getenv("SNESRECOMP_APUDUMP_EVERY");
      _ae = (e && e[0] && e[0] != '0') ? 1 : 0;
      _ae_every = e ? atoi(e) : 0;
      _ae_dir = getenv("SNESRECOMP_APUDUMP_DIR");
    }
    if (_ae && _ae_dir && snes_frame_counter != _ae_last &&
        (_ae_every <= 1 || (snes_frame_counter % _ae_every) == 0)) {
      _ae_last = snes_frame_counter;
      char path[1024];
      snprintf(path, sizeof(path), "%s/apudump_E_f%04d.bin", _ae_dir,
               snes_frame_counter);
      FILE *f = fopen(path, "wb");
      if (f) { fwrite(apu->ram, 1, 0x10000, f); fclose(f); }
      snprintf(path, sizeof(path), "%s/apudump_index.tsv", _ae_dir);
      FILE *ix = fopen(path, "a");
      if (ix) {
        fprintf(ix, "%d\t%llu\n", snes_frame_counter,
                (unsigned long long)apu->cycles);
        fclose(ix);
      }
    }
  }

  if(apu->cpuCyclesLeft == 0) {
    /* Sample PC right BEFORE running the opcode — so PC reflects the
     * instruction we're about to execute, not the post-opcode PC. */
    /* SNESRECOMP_APUDUMP_STEP_APU=n (+ SNESRECOMP_APUDUMP_DIR): volcado cada n
     * ciclos de APU, esto es DENTRO del fotograma. Hace falta porque en el
     * arranque un solo fotograma de anfitrion mete mas de un millon de ciclos de
     * APU: con volcados por fotograma no se ve la ventana en la que hardware ya
     * hizo key-on (~430 k ciclos) y el motor todavia no. Inerte sin la variable. */
    { static int _as = -1; static unsigned long long _as_step = 0, _as_next = 0;
      static const char *_as_dir = NULL; static int _as_n = 0;
      if (_as < 0) {
        const char *e = getenv("SNESRECOMP_APUDUMP_STEP_APU");
        _as = (e && e[0] && e[0] != '0') ? 1 : 0;
        _as_step = e ? strtoull(e, NULL, 10) : 0;
        _as_dir = getenv("SNESRECOMP_APUDUMP_DIR");
        _as_next = _as_step;
      }
      if (_as && _as_dir && _as_step && apu->cycles >= _as_next && _as_n < 400) {
        while (_as_next <= apu->cycles) _as_next += _as_step;
        char path[1024];
        snprintf(path, sizeof(path), "%s/apudump_apu_%08llu.bin", _as_dir,
                 (unsigned long long)apu->cycles);
        FILE *f = fopen(path, "wb");
        if (f) { fwrite(apu->ram, 1, 0x10000, f); fclose(f); }
        snprintf(path, sizeof(path), "%s/apudump_apu_index.tsv", _as_dir);
        FILE *ix = fopen(path, "a");
        if (ix) {
          fprintf(ix, "%llu\t%d\n", (unsigned long long)apu->cycles,
                  snes_frame_counter);
          fclose(ix);
        }
        _as_n++;
      }
    }
    g_spc_pc_histogram[apu->spc->pc]++;
    if (apu->spc->pc > g_spc_pc_max_seen) g_spc_pc_max_seen = apu->spc->pc;
    /* SNESRECOMP_SPCEXEC=1 traza el flujo de opcodes del SPC dentro de una
     * ventana de fotogramas, para poder desensamblar EN VIVO el bucle en el que
     * se atasca en vez de suponerlo. SNESRECOMP_SPCEXEC_FROM/TO acotan la
     * ventana y SNESRECOMP_SPCEXEC_MAX corta el volcado. */
    { static int _se = -1; static unsigned long _sn = 0;
      static int _from = 0, _to = 0; static unsigned long _max = 200000;
      extern int snes_frame_counter;
      if (_se < 0) {
        const char *e = getenv("SNESRECOMP_SPCEXEC");
        _se = (e && e[0] && e[0] != '0') ? 1 : 0;
        const char *f = getenv("SNESRECOMP_SPCEXEC_FROM");
        const char *t = getenv("SNESRECOMP_SPCEXEC_TO");
        const char *m = getenv("SNESRECOMP_SPCEXEC_MAX");
        _from = f ? atoi(f) : 0;
        _to = t ? atoi(t) : 0x7fffffff;
        if (m) _max = strtoul(m, NULL, 10);
      }
      if (_se && snes_frame_counter >= _from && snes_frame_counter <= _to
          && _sn < _max) {
        _sn++;
        fprintf(stderr, "[spcexec] f=%d pc=%04X op=%02X a=%02X x=%02X y=%02X sp=%02X p=%d\n",
                snes_frame_counter,
                (unsigned)apu->spc->pc,
                (unsigned)spc_peek_opcode(apu->spc),
                (unsigned)apu->spc->a, (unsigned)apu->spc->x,
                (unsigned)apu->spc->y, (unsigned)apu->spc->sp,
                apu->spc->p ? 1 : 0);
      }
    }
    apu->cpuCyclesLeft = spc_runOpcode(apu->spc);
  }
  apu->cpuCyclesLeft--;

  if((apu->cycles & 0x1f) == 0) {
    // every 32 cycles
    dsp_cycle(apu->dsp);
  }

  // handle timers
  extern uint64_t g_apu_timer0_total_ticks;
  for(int i = 0; i < 3; i++) {
    if(apu->timer[i].cycles == 0) {
      apu->timer[i].cycles = i == 2 ? 16 : 128;
      if(apu->timer[i].enabled) {
        apu->timer[i].divider++;
        if(apu->timer[i].divider == apu->timer[i].target) {
          apu->timer[i].divider = 0;
          apu->timer[i].counter++;
          apu->timer[i].counter &= 0xf;
          if (i == 0) g_apu_timer0_total_ticks++;
        }
      }
    }
    apu->timer[i].cycles--;
  }

  apu->cycles++;
  apu->portClock++;
}

uint8_t apu_cpuRead(Apu* apu, uint16_t adr) {
  switch(adr) {
    case 0xf0:
    case 0xf1:
    case 0xfa:
    case 0xfb:
    case 0xfc: {
      return 0;
    }
    case 0xf2: {
      return apu->dspAdr;
    }
    case 0xf3: {
      return dsp_read(apu->dsp, apu->dspAdr & 0x7f);
    }
    case 0xf4:
    case 0xf5:
    case 0xf6:
    case 0xf7: {
      uint8_t v = apu->inPorts[adr - 0xf4];
      g_spc_port_reads[adr - 0xf4]++;
      g_inp_dirty[adr - 0xf4] = 0;
      audio_trace_on_spc_port_read((uint8_t)(adr - 0xf4), v);
#if defined(SNESRECOMP_TRACE) && SNESRECOMP_TRACE
      if (getenv("SNESRECOMP_SPC_PORT_TRACE")) {
        static unsigned long n;
        if (n++ < 2000000)
          fprintf(stderr, "[spcport] pc=%04X port=%d val=%02X clock=%llu q=%u\n",
                  apu->spc->pc, adr - 0xf4, v,
                  (unsigned long long)apu->portClock,
                  (unsigned)(apu->portQTail - apu->portQHead));
      }
#endif
      return v;
    }
    case 0xf8:
    case 0xf9: {
      return apu->inPorts[adr - 0xf4];
    }
    case 0xfd:
    case 0xfe:
    case 0xff: {
      uint8_t ret = apu->timer[adr - 0xfd].counter;
      apu->timer[adr - 0xfd].counter = 0;
      /* SNESRECOMP_T0OUT=1 traza CADA lectura de $FD/$FE/$FF (T0/T1/T2OUT).
       * Motivo (§22.29): el IPL del SPC700 no lee $FD en ningun byte de sus 64,
       * asi que el borrado del contador al leer $FD solo puede afectar al
       * motor de sonido YA SUBIDO (BRAM), no al IPL. Sin este traza no se
       * puede distinguir "el motor no sondea $FD" de "el motor lo sondea y lee
       * siempre 0". Se loguea el valor DEVUELTO, que es el que ve el codigo. */
      { static int _t0 = -1; static uint64_t _n = 0;
        static uint64_t _last_ticks = 0;
        if (_t0 < 0) { const char *e = getenv("SNESRECOMP_T0OUT");
                       _t0 = (e && e[0] && e[0] != '0') ? 1 : 0; }
        if (_t0) {
          extern uint64_t g_apu_timer0_total_ticks;
          uint64_t now = g_apu_timer0_total_ticks;
          if (_n++ < 4000000)
            fprintf(stderr,
                    "[t0out] pc=%04X reg=%02X val=%02X ticks=%llu dTicks=%llu "
                    "target=%02X divider=%02X en=%d clock=%llu\n",
                    apu->spc->pc, adr, ret,
                    (unsigned long long)now,
                    (unsigned long long)(now - _last_ticks),
                    (unsigned)apu->timer[0].target,
                    (unsigned)apu->timer[0].divider,
                    apu->timer[0].enabled ? 1 : 0,
                    (unsigned long long)apu->portClock);
          _last_ticks = now;
        }
      }
      return ret;
    }
  }
  if(apu->romReadable && adr >= 0xffc0) {
    return bootRom[adr - 0xffc0];
  }
  return apu->ram[adr];
}

/* Diagnostic counters: track SPC writes to specific addresses so we
 * can see whether the engine is touching outPorts at all. */
uint64_t g_spc_write_counts[0x100] = {0};

/* SPC PC histogram. Sampled once per apu_cycle that starts a new
 * opcode. Lets us answer "which PCs does the SPC spend time in?" */
uint64_t g_spc_pc_histogram[0x10000] = {0};
int g_spc_pc_max_seen = 0;
/* Per-value count for outPorts $F4-$F7. Index = (port_idx * 256) + val. */
uint64_t g_spc_outport_value_counts[4 * 256] = {0};
/* Last 32 outPort writes as a ring buffer: [adr, val] pairs. */
typedef struct { uint8_t adr; uint8_t val; } SpcWriteRec;
SpcWriteRec g_spc_recent_outport_writes[32];
int g_spc_recent_outport_idx = 0;

void apu_cpuWrite(Apu* apu, uint16_t adr, uint8_t val) {
  if (adr < 0x100) g_spc_write_counts[adr]++;
  if (adr >= 0xF4 && adr <= 0xF7) {
    int port = adr - 0xF4;
    g_spc_outport_value_counts[port * 256 + val]++;
    int i = g_spc_recent_outport_idx++ & 31;
    g_spc_recent_outport_writes[i].adr = (uint8_t)adr;
    g_spc_recent_outport_writes[i].val = val;
  }
  switch(adr) {
    case 0xf0: {
      break; // test register
    }
    case 0xf1: {
      for(int i = 0; i < 3; i++) {
        if(!apu->timer[i].enabled && (val & (1 << i))) {
          apu->timer[i].divider = 0;
          apu->timer[i].counter = 0;
        }
        apu->timer[i].enabled = val & (1 << i);
      }
      if(val & 0x10) {
        apu->inPorts[0] = 0;
        apu->inPorts[1] = 0;
        g_inp_dirty[0] = g_inp_dirty[1] = 0;
      }
      if(val & 0x20) {
        apu->inPorts[2] = 0;
        apu->inPorts[3] = 0;
        g_inp_dirty[2] = g_inp_dirty[3] = 0;
      }
      apu->romReadable = val & 0x80;
      break;
    }
    case 0xf2: {
      apu->dspAdr = val;
      g_spc_dsp_adr++;
      { extern void audio_trace_emit(const char *, const char *, unsigned,
                                     unsigned, const char *);
        audio_trace_emit("sdsp_addr", "spc", 0x00F2, val, ""); }
      break;
    }
    case 0xf3: {
      /* La nota lleva reg=XX, igual que la sonda de Mesen, para que las dos
       * trazas se puedan alinear sin depender del latch de $F2. */
      { extern void audio_trace_emit(const char *, const char *, unsigned,
                                     unsigned, const char *);
        char nota[16];
        snprintf(nota, sizeof nota, "reg=%02X", apu->dspAdr);
        audio_trace_emit("sdsp_data", "spc", 0x00F3, val, nota); }
      if(apu->dspAdr < 0x80) dsp_write(apu->dsp, apu->dspAdr, val);
      g_spc_dsp_dat++;
      break;
    }
    case 0xf4:
    case 0xf5:
    case 0xf6:
    case 0xf7: {
      audio_trace_on_spc_port_write((uint8_t)(adr - 0xf4), val);
      { extern void audio_trace_emit(const char *, const char *, unsigned,
                                     unsigned, const char *);
        audio_trace_emit("w214x", "spc", 0x2140 + (adr - 0xf4), val, "spc"); }
      apu->outPorts[adr - 0xf4] = val;
      g_spc_port_w++;
      /* SNESRECOMP_APUOUT=<fichero>: transiciones de los puertos de salida del
       * SPC ($F4-$F7), con el ciclo de APU y el PC del SPC. Es el instrumento
       * que responde a una sola pregunta: llego el IPL a escribir AA/BB/CC, y
       * cuando. Sin esto, que el invitado lea 00 no distingue "el SPC no ha
       * escrito" de "el SPC escribio otra cosa". Inerte sin la variable. */
      { static int _ao = -1; static FILE *_af = NULL;
        static uint8_t _prev[4] = {0, 0, 0, 0};
        static int _has_prev[4] = {0, 0, 0, 0};
        static unsigned long _n = 0;
        extern int snes_frame_counter;
        if (_ao < 0) {
          const char *e = getenv("SNESRECOMP_APUOUT");
          _ao = (e && e[0] && e[0] != '0') ? 1 : 0;
          if (_ao) {
            _af = fopen((e[0] == '1') ? "apuout.log" : e, "w");
            if (_af)
              fprintf(_af, "# f\tmaster\tapu_cycles\tspc_pc\tport\tval\n");
          }
        }
        if (_af && !_has_prev[adr - 0xf4] && _prev[adr - 0xf4] == 0) {
          _has_prev[adr - 0xf4] = 1;
        }
        if (_af && _has_prev[adr - 0xf4]) {
          if (_prev[adr - 0xf4] != val && _n < 200000) {
            _prev[adr - 0xf4] = val;
            _n++;
            { /* master_cycles del invitado en el instante de la transicion: es
                 * el unico eje comun con las trazas del lado CPU. */
              extern uint64_t g_cpu_master_cycles_probe(void);
              fprintf(_af, "%d\t%llu\t%llu\t%04X\t%u\t%02X\n", snes_frame_counter,
                      (unsigned long long)g_cpu_master_cycles_probe(),
                      (unsigned long long)apu->cycles, (unsigned)apu->spc->pc,
                      (unsigned)(adr - 0xf4), (unsigned)val); }
          }
        }
      }
      break;
    }
    case 0xf8:
    case 0xf9: {
      apu->inPorts[adr - 0xf4] = val;
      break;
    }
    case 0xfa:
    case 0xfb:
    case 0xfc: {
      apu->timer[adr - 0xfa].target = val;
      break;
    }
  }
#if defined(SNESRECOMP_TRACE) && SNESRECOMP_TRACE
  if ((adr >= 0x0200 && adr < 0x02c0) || (adr >= 0x3900 && adr < 0x3c00)) {
    if (getenv("SNESRECOMP_RAMWRITE_TRACE")) {
      static unsigned long n;
      if (n++ < 4000000)
        fprintf(stderr, "[ramw] pc=%04X adr=%04X val=%02X\n", apu->spc->pc, adr, val);
    }
  }
#endif
  g_bram_page_w[adr >> 12]++;
  apu->ram[adr] = val;
}

/* ---------------------------------------------------------------------------
 * SNESRECOMP_SPCPCHIST=<fichero>: al salir, histograma de PC del SPC ordenado.
 *
 * Para que existe: entre dos ticks del driver pasan ~500 k ciclos de APU, y sin
 * saber en que PC se van eso es indistinguible de "el driver va lento". El
 * histograma ya se recogia (g_spc_pc_histogram) pero solo lo servia el
 * debug_server; esto lo deja en un fichero para poder compararlo con hardware.
 * Inerte sin la variable.
 * ------------------------------------------------------------------------- */
static void apu_spc_pc_hist_at_exit(void) {
  extern uint64_t g_spc_pc_histogram[0x10000];
  const char *e = getenv("SNESRECOMP_SPCPCHIST");
  if (!e || !e[0] || e[0] == '0') return;
  FILE *f = fopen((e[0] == '1') ? "spcpchist.tsv" : e, "w");
  if (!f) return;
  typedef struct { uint32_t pc; uint64_t n; } Row;
  static Row rows[0x10000];
  unsigned nr = 0;
  uint64_t total = 0;
  for (uint32_t i = 0; i < 0x10000; i++) {
    uint64_t n = g_spc_pc_histogram[i];
    if (n) { rows[nr].pc = i; rows[nr].n = n; nr++; total += n; }
  }
  /* insercion parcial: solo interesa el top 300 */
  for (unsigned i = 1; i < nr; i++) {
    Row k = rows[i];
    int j = (int)i - 1;
    while (j >= 0 && rows[j].n < k.n) { rows[j + 1] = rows[j]; j--; }
    rows[j + 1] = k;
  }
  fprintf(f, "# pc\tn\tpct\n# instrucciones SPC totales: %llu\n",
          (unsigned long long)total);
  unsigned lim = nr < 300 ? nr : 300;
  for (unsigned i = 0; i < lim; i++)
    fprintf(f, "%04X\t%llu\t%.3f\n", rows[i].pc,
            (unsigned long long)rows[i].n,
            total ? 100.0 * (double)rows[i].n / (double)total : 0.0);
  fclose(f);
}

static int apu_spc_pc_hist_registered = 0;
static void apu_spc_pc_hist_register(void) {
  if (apu_spc_pc_hist_registered) return;
  apu_spc_pc_hist_registered = 1;
  atexit(apu_spc_pc_hist_at_exit);
}
