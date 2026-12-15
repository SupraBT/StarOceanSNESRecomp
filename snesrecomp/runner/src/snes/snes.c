
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <assert.h>
#include <time.h>
#include "snes.h"
#include "cpu.h"
#include "apu.h"
#include "dma.h"
#include "ppu.h"
#include "cart.h"
#include "joypad.h"
#include "variables.h"
#include "../common_rtl.h"
#include "../debug_server.h"
#include "../audio_trace.h"
#include "../cpu_trace.h"
#include "sdd1.h"
#include "../ppu_dma_trace.h"

int snes_frame_counter;
static const double apuCyclesPerMaster = (32040 * 32) / (1364 * 262 * 60.0);

/* ── Traza de PC por frame de INVITADO (dev, env SNESRECOMP_PC_LOG[=ruta]) ──
 * Una línea por frontera de frame emulado (entrada de vblank), con la función
 * AOT viva, el PC del intérprete y el PC de reanudación del puente.  Sirve para
 * comparar la SECUENCIA de código del invitado contra un oráculo de hardware
 * (Mesen) frame a frame: una divergencia de cadencia (p.ej. 1 nivel/frame en el
 * recomp frente a 1 cada 4 frames en hardware) aparece como un salto de rutina
 * en esta traza.  Coste cero cuando la variable no está definida. */
static FILE *s_pclog_fp;
static int   s_pclog_state = -1;   /* -1 sin inicializar, 0 off, 1 on */
static unsigned long long s_guest_frame;

extern const char *g_last_recomp_func;
extern uint32_t g_interp816_cur_pc;
extern uint32_t interp_bridge_lle_resume_pc(void);

/* Accesor del contador de frames de INVITADO (fronteras de frame cruzadas),
 * para la sonda SNESRECOMP_FRAME_BUDGET: mide cuantos frames de invitado
 * consume cada frame de host. */
unsigned long long snes_guest_frame_count(void) { return s_guest_frame; }

/* --- Volcado de WRAM en la frontera de frame -------------------------------
 * SNESRECOMP_WRAM_DUMP="20,21,22,23,24"  (direcciones hex, offsets canonicos de
 * WRAM: $00:0020 y $7E:0020 son el mismo 0x20). Escribe una fila por frame de
 * invitado con el contador al frente, para comparar contra la sonda de Mesen
 * (mesen_watch_bg.lua) frame a frame. Ruta del fichero en
 * SNESRECOMP_WRAM_DUMP_FILE; por defecto "wram_dump.tsv".
 * No altera el comportamiento: solo lee RAM en el instante del limite de frame. */
#define WRAM_DUMP_MAX 64
static int s_wdump_state = -1;
static FILE *s_wdump_fp;
static int s_wdump_n;
static unsigned s_wdump_addr[WRAM_DUMP_MAX];

static void wram_dump_frame(Snes *snes) {
  if (s_wdump_state < 0) {
    const char *e = getenv("SNESRECOMP_WRAM_DUMP");
    /* Solo se desactiva con el valor exactamente "0": la direccion 0 es una
     * direccion valida de WRAM y "0-3F" empieza por '0'. */
    s_wdump_state =
        (e && e[0] && !(e[0] == '0' && e[1] == 0)) ? 1 : 0;
    if (s_wdump_state == 1) {
      char buf[192];
      size_t n = strlen(e);
      if (n >= sizeof buf) n = sizeof buf - 1;
      memcpy(buf, e, n);
      buf[n] = 0;
      /* Admite direcciones sueltas y rangos "LO-HI": "20,21,0-3F". */
      for (char *tok = strtok(buf, ", "); tok && s_wdump_n < WRAM_DUMP_MAX;
           tok = strtok(NULL, ", ")) {
        unsigned lo = (unsigned)strtoul(tok, NULL, 16) & 0x1FFFFu;
        unsigned hi = lo;
        char *dash = strchr(tok, '-');
        if (dash) hi = (unsigned)strtoul(dash + 1, NULL, 16) & 0x1FFFFu;
        if (hi < lo) { unsigned t = lo; lo = hi; hi = t; }
        for (unsigned a = lo; a <= hi && s_wdump_n < WRAM_DUMP_MAX; a++)
          s_wdump_addr[s_wdump_n++] = a;
      }
      const char *path = getenv("SNESRECOMP_WRAM_DUMP_FILE");
      s_wdump_fp = fopen((path && path[0]) ? path : "wram_dump.tsv", "w");
      if (!s_wdump_fp || s_wdump_n == 0) {
        s_wdump_state = 0;
      } else {
        fputs("gf", s_wdump_fp);
        for (int i = 0; i < s_wdump_n; i++)
          fprintf(s_wdump_fp, "\t%02X", s_wdump_addr[i]);
        fputc('\n', s_wdump_fp);
      }
    }
  }
  if (s_wdump_state != 1 || !s_wdump_fp || !snes->ram) return;
  fprintf(s_wdump_fp, "%llu", s_guest_frame);
  for (int i = 0; i < s_wdump_n; i++)
    fprintf(s_wdump_fp, "\t%02X", snes->ram[s_wdump_addr[i]]);
  fputc('\n', s_wdump_fp);
  fflush(s_wdump_fp);
}

static inline void pclog_frame_boundary(void) {
  /* El contador de frames de invitado se lleva SIEMPRE, con o sin traza: es
   * una magnitud del emulador (fronteras de frame cruzadas), no del log.  Si
   * solo avanzase con SNESRECOMP_PC_LOG activo, cualquier medida que lea el
   * contador sin la traza (p.ej. la sonda SNESRECOMP_FRAME_BUDGET) veria 0. */
  s_guest_frame++;
  if (s_pclog_state < 0) {
    const char *e = getenv("SNESRECOMP_PC_LOG");
    s_pclog_state = (e && e[0] && e[0] != '0') ? 1 : 0;
    if (s_pclog_state == 1) {
      const char *path = (e && e[0] && e[0] != '1') ? e : "pc_frame.log";
      s_pclog_fp = fopen(path, "w");
    }
  }
  if (s_pclog_state != 1 || !s_pclog_fp) return;
  fprintf(s_pclog_fp, "gf=%llu hostf=%d pc=%06X resume=%06X fn=%s\n",
          s_guest_frame, snes_frame_counter,
          (unsigned)(g_interp816_cur_pc & 0xFFFFFFu),
          (unsigned)(interp_bridge_lle_resume_pc() & 0xFFFFFFu),
          g_last_recomp_func ? g_last_recomp_func : "(none)");
}

uint8_t snes_readReg(Snes* snes, uint16_t adr);
void snes_writeReg(Snes* snes, uint16_t adr, uint8_t val);

#if SNESRECOMP_TRACE
static void snes_trace_direct_wram_write(uint32_t off, uint8_t old, uint8_t val) {
  extern CpuState g_cpu;
  uint8_t bank = (off >= 0x10000u) ? 0x7f : 0x7e;
  uint16_t addr = (uint16_t)(off & 0xffffu);
  cpu_trace_wram_write_check(&g_cpu, bank, addr, (int32_t)off,
                             (uint16_t)old, (uint16_t)val, 1);
}
#endif

Snes* snes_init(uint8_t *ram) {
  Snes* snes = calloc(1, sizeof(Snes));  /* zero padding: saveload/co-sim hash determinism */
  snes->ram = ram;

  snes->cpu = cpu_init();
  snes->apu = apu_init();
  snes->dma = dma_init(snes);
  snes->ppu = ppu_init();
  snes->cart = cart_init(snes);
  snes->input1_currentState = 0;
  snes->input2_currentState = 0;
  return snes;
}

void snes_free(Snes* snes) {
  cpu_free(snes->cpu);
  apu_free(snes->apu);
  dma_free(snes->dma);
  ppu_free(snes->ppu);
  cart_free(snes->cart);
  free(snes);
}

/* RTLS v5 and earlier serialized beamMasterLast between vPos and
 * apuCatchupCycles (+8 bytes). v6+ keeps it host-only (before hPos). */
static uint32_t s_saveload_version = 7;

void snes_saveload_set_version(uint32_t version) {
  s_saveload_version = version ? version : 7;
}

void snes_saveload(Snes *snes, SaveLoadInfo *sli) {
  cpu_saveload(snes->cpu, sli);
  apu_saveload(snes->apu, sli);
  dma_saveload(snes->dma, sli);
  ppu_saveload(snes->ppu, sli);
  cart_saveload(snes->cart, sli);

  if (s_saveload_version <= 5) {
    /* Old layout: [hPos..vPos][pad][beamMasterLast][apuCatchup..divideResult].
     * Read/write the legacy 48-byte tail and map into the current struct.
     * Legacy size: 4 (hPos/vPos) + 4 pad + 8 beam + rest(=32) = 48. */
    enum { kLegacySnesTail = 48 };
    uint8_t blob[kLegacySnesTail];
    const size_t new_tail = sizeof(*snes) - offsetof(Snes, hPos);
    const size_t head = offsetof(Snes, apuCatchupCycles) - offsetof(Snes, hPos);
    const size_t rest = new_tail - head; /* apuCatchupCycles .. end */
    assert(new_tail == 40 && head == 8 && rest == 32);
    memset(blob, 0, sizeof(blob));
    memcpy(blob, &snes->hPos, 4);
    memcpy(blob + 16, &snes->apuCatchupCycles, rest);
    sli->func(sli, blob, kLegacySnesTail);
    memcpy(&snes->hPos, blob, 4);
    memcpy(&snes->apuCatchupCycles, blob + 16, rest);
  } else {
    sli->func(sli, &snes->hPos, sizeof(*snes) - offsetof(Snes, hPos));
  }
  sli->func(sli, snes->ram, 0x20000);
  sli->func(sli, &snes->ramAdr, 4);
  if (s_saveload_version >= 7) {
    sli->func(sli, &snes->joypadStrobe, sizeof(snes->joypadStrobe));
    sli->func(sli, &snes->joypad1Index, sizeof(snes->joypad1Index));
    sli->func(sli, &snes->joypad2Index, sizeof(snes->joypad2Index));
    sli->func(sli, &snes->joypad1Latched, sizeof(snes->joypad1Latched));
    sli->func(sli, &snes->joypad2Latched, sizeof(snes->joypad2Latched));
  } else {
    snes->joypadStrobe = false;
    snes->joypad1Index = snes->joypad2Index = 0;
    snes->joypad1Latched = snes->joypad2Latched = 0;
  }

  snes->cpu->e = 0;
}

void snes_reset(Snes* snes, bool hard) {
  cart_reset(snes->cart); // reset cart first, because resetting cpu will read from it (reset vector)
  cpu_reset(snes->cpu);
  apu_reset(snes->apu);
  dma_reset(snes->dma);
  ppu_reset(snes->ppu);
  if (hard)
    memset(snes->ram, 0, 0x20000);
  snes->ramAdr = 0;
  snes->hPos = 0;
  snes->vPos = 0;
  snes->apuCatchupCycles = 0.0;
  snes->hIrqEnabled = false;
  snes->vIrqEnabled = false;
  snes->nmiEnabled = false;
  snes->hTimer = 0x1ff;
  snes->vTimer = 0x1ff;
  snes->inNmi = false;
  snes->nmi_pending = false;
  snes->inIrq = false;
  snes->inVblank = false;
  snes->autoJoyRead = false;
  snes->autoJoyTimer = 0;
  snes->joypadStrobe = false;
  snes->joypad1Index = snes->joypad2Index = 0;
  snes->joypad1Latched = snes->joypad2Latched = 0;
  snes->ppuLatch = false;
  snes->multiplyA = 0xff;
  snes->multiplyResult = 0xfe01;
  snes->divideA = 0xffff;
  snes->divideResult = 0x101;
}

static uint64_t s_catchup_calls = 0;
static uint64_t s_catchup_cycles_total = 0;
uint64_t g_apu_timer0_total_ticks = 0;
/* Diagnostico (SNESRECOMP_HOTSTAT=1): ciclos SPC que el invitado OFRECE y
 * ciclos SPC que el SPC700 llega a ejecutar.  La diferencia es tiempo de
 * invitado que se pierde en el tope de 10000 por llamada, y por tanto audio
 * que nunca suena. */
uint64_t g_apu_cycles_offered = 0;
uint64_t g_apu_cycles_run = 0;
#ifdef SNESRECOMP_INTERP_PROFILE
uint64_t apucyc_prof_calls = 0;
double apucyc_prof_ms = 0.0;
#endif

void snes_catchupApu(Snes* snes) {
  g_apu_cycles_offered +=
      (snes->apuCatchupCycles > 0.0) ? (uint64_t) snes->apuCatchupCycles : 0u;
  /* Upper cap is a guard against accumulator runaway after a long
   * stall; SPC runs at ~1 MHz so 10000 cycles is about 10 ms of real
   * SPC time per catchup, plenty to absorb any spike. */
  if (snes->apuCatchupCycles > 10000)
    snes->apuCatchupCycles = 10000;

  /* No artificial minimum. Earlier code floored to 1024 SPC cycles
   * per call, which was needed to brute-force progress while the
   * g_apu_autoack stub short-circuited polls. With autoack ripped,
   * the real SPC IPL handshake must run at hardware-realistic
   * timing: ~3.5 SNES-CPU cycles per SPC cycle, which works out to
   * ~73 SPC cycles per HW-reg touch (cpu_pace_cycles bumps 256 main
   * cycles per touch -> 256 * 2/7 is about 73). Flooring to 1024 made each
   * SMW upload byte take ~3000 SPC cycles instead of ~219, blowing
   * past the 5-second per-frame watchdog before the ~10 KB SPC
   * engine could finish uploading. The audio thread separately
   * cycles the SPC in bulk via RtlRenderAudio (534 samples is about 17 k
   * cycles per audio callback), so the SPC always gets enough
   * time even when the CPU is busy elsewhere. */
  int catchupCycles = (int) snes->apuCatchupCycles;
  if (catchupCycles < 0) catchupCycles = 0;
  g_apu_cycles_run += (uint64_t) catchupCycles;

  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_CPU);
#ifdef SNESRECOMP_INTERP_PROFILE
  apucyc_prof_calls++;
  clock_t _t1 = clock();
#endif
  { extern int g_apu_cycle_site;
    g_apu_cycle_site = 2;   /* sonda BEAM 22.101: ciclos de relleno */ }
  for(int i = 0; i < catchupCycles; i++) {
    apu_cycle(snes->apu);
  }
  { extern int g_apu_cycle_site;
    g_apu_cycle_site = 0; }
#ifdef SNESRECOMP_INTERP_PROFILE
  apucyc_prof_ms += 1000.0 * ((double)(clock() - _t1)) / CLOCKS_PER_SEC;
#endif
  audio_trace_set_producer(AUDIO_TRACE_PRODUCER_UNKNOWN);
  snes->apuCatchupCycles -= (double) catchupCycles;
  if (snes->apuCatchupCycles < 0.0) snes->apuCatchupCycles = 0.0;
  s_catchup_calls++;
  s_catchup_cycles_total += (uint64_t)catchupCycles;
}

void snes_catchup_stats(uint64_t *calls, uint64_t *cycles) {
  if (calls) *calls = s_catchup_calls;
  if (cycles) *cycles = s_catchup_cycles_total;
}

uint8_t snes_readBBus(Snes* snes, uint8_t adr) {
  if(adr < 0x40) {
    return ppu_read(g_ppu, adr);
  }
  if(adr < 0x80) {
    // APU port read ($2140-$217F). Synchronize the SPC to this exact guest
    // timestamp before observing its output-port state.
    RtlApuLock();
    rtl_sync_apu_to_cpu_locked();
    uint8_t v = snes->apu->outPorts[adr & 0x3];
    audio_trace_on_cpu_port_read((uint8_t)(adr & 0x3), v);
    RtlApuUnlock();
    return v;
  }
  if(adr == 0x80) {
    uint8_t ret = snes->ram[snes->ramAdr++];
    snes->ramAdr &= 0x1ffff;
    return ret;
  }

  /* Out-of-range B-bus read. v2 boot path occasionally fires DMA
   * with a misconfigured channel (consequence of an upstream bad
   * ROM read returning garbage that configures the DMA setup). On
   * release builds we silently return 0 instead of crashing so the
   * boot path can keep progressing — the upstream issue is what
   * actually needs fixing. */
  return 0;
}

void snes_writeBBus(Snes* snes, uint8_t adr, uint8_t val) {
  if(adr < 0x40) {
    ppu_write(g_ppu, adr, val);
    return;
  }
  if(adr < 0x80) {
    RtlApuWrite(0x2100 + adr, val);
    return;
  }
  switch(adr) {
    case 0x80: {
      uint32_t wa = snes->ramAdr & 0x1ffffu;
      uint8_t old = snes->ram[wa];
      snes->ram[wa] = val;
#if SNESRECOMP_TRACE
      snes_trace_direct_wram_write(wa, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
      { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
        debug_on_wram_write_byte(wa, old, val); }
#endif
      snes->ramAdr = (wa + 1u) & 0x1ffffu;
      break;
    }
    case 0x81: {
      snes->ramAdr = (snes->ramAdr & 0x1ff00) | val;
      break;
    }
    case 0x82: {
      snes->ramAdr = (snes->ramAdr & 0x100ff) | (val << 8);
      break;
    }
    case 0x83: {
      snes->ramAdr = (snes->ramAdr & 0x0ffff) | ((val & 1) << 16);
      break;
    }
  }
}

uint16_t SwapInputBits(uint16_t x) {
  return joypad_auto_read_word(x);
}

/* SNESRECOMP_NMIDIAG=1 (ver so_rtl.c): registra el instante y el haz en que
 * el modelo arma el latch de NMI. Este es el unico punto hardware-fiel: el haz
 * entra en vblank (v==225). Cacheado: una lectura de getenv por proceso. */
static int s_nmidiag_on(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("SNESRECOMP_NMIDIAG");
    v = (e && e[0] && e[0] != '0') ? 1 : 0;
  }
  return v;
}

/* Traza opt-in del auto-joypad: dos lineas por frame, cuando se arma y cuando
 * caduca. Los sondeos del invitado NO se trazan aqui: el blocktrace ya publica
 * `master` y `pc24` de cada instruccion, y con eso se ve que el primer sondeo
 * de $C8:F433 cae 66 master despues del arma y que son 100 en la ventana. */
static void aj_trace(const char *q, unsigned v, unsigned h) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("SNESRECOMP_AUTOJOY_TRACE");
    on = (e && e[0] && e[0] != '0');
  }
  if (!on) return;
  extern CpuState g_cpu;
  fprintf(stderr, "[aj] %s master=%llu v=%u h=%u\n", q,
          (unsigned long long)g_cpu.master_cycles, v, h);
}

static void snes_advance_beam(Snes *snes, uint32_t clocks, bool check_irq) {
  /* One NTSC scanline is 1364 master clocks, 262 scanlines per frame. Keep
   * the live beam counters moving while LLE code executes so SLHV/OPHCT/OPVCT
   * polling observes hardware time rather than a frame-frozen PPU.
   *
   * The CPU IRQ comparators run for the entire scanline/frame, including
   * vblank.  Keeping this here (instead of in the visible-line renderer) is
   * important for games such as Star Fox, which deliberately schedules an
   * H+V IRQ on scanline 228 and blocks until that IRQ completes an NMI task. */
  uint32_t h = snes->hPos;
  uint32_t v = snes->vPos;
  while (clocks) {
    uint32_t span = 1364u - h;
    if (span > clocks) span = clocks;

    /* Automatic joypad polling begins at vblank and keeps HVBJOY.0 asserted
     * for roughly 4224 master clocks.  The input registers are already backed
     * by the current controller snapshot; this timer supplies the missing
     * architectural start/busy/complete handshake. */
    if (snes->autoJoyRead && v == 225u && h == 0u) {
      snes->autoJoyTimer = 4224;
      aj_trace("arm", v, h);
    }
    if (snes->autoJoyTimer) {
      snes->autoJoyTimer = span >= snes->autoJoyTimer
                         ? 0 : (uint16_t)(snes->autoJoyTimer - span);
      if (!snes->autoJoyTimer) aj_trace("expira", v, h);
    }

    if (check_irq &&
        (snes->hIrqEnabled || snes->vIrqEnabled)) {
      bool line_matches = !snes->vIrqEnabled || v == snes->vTimer;
      uint32_t target = snes->hIrqEnabled ? (uint32_t)snes->hTimer * 4u : 0u;
      if (line_matches && target < 1364u && target >= h && target < h + span)
        snes->inIrq = true;
    }

    h += span;
    clocks -= span;
    if (h >= 1364u) {
      h = 0;
      v++;
      if (v >= 262u) v = 0;
      if (v == 225u) {
        pclog_frame_boundary();
        wram_dump_frame(snes);
        /* Bit 7 de $4210 (RDNMI) se pone al entrar en vblank (scanline 225). */
        snes->inNmi = true;
        snes->nmi_pending = true;
        if (s_nmidiag_on())
          fprintf(stderr,
                  "[nmidiag] beam arm beamML=%llu v=%u h=%u gf=%llu\n",
                  (unsigned long long)snes->beamMasterLast, (unsigned)v,
                  (unsigned)h, snes_guest_frame_count());
      }
    }
  }
  snes->hPos = (uint16_t)h;
  snes->vPos = (uint16_t)v;
  snes->inVblank = v >= 225u;
}

void snes_advance_master_cycles(Snes *snes, uint32_t clocks) {
  snes_advance_beam(snes, clocks, true);
  snes->beamMasterLast += clocks;
}

void snes_sync_master_clock(Snes *snes, uint64_t master_clock) {
  if (master_clock < snes->beamMasterLast) {
    snes->beamMasterLast = master_clock;
    return;
  }
  uint64_t delta=master_clock-snes->beamMasterLast;
  while(delta) {
    uint32_t chunk=delta>UINT32_MAX?UINT32_MAX:(uint32_t)delta;
    snes_advance_master_cycles(snes,chunk);
    delta-=chunk;
  }
}

uint8_t snes_readReg(Snes* snes, uint16_t adr) {
  switch(adr) {
    case 0x4210: {
      /* $4210 = NMI status + CPU revision + open bus */
      extern CpuState g_cpu;
      snes_advance_master_cycles(snes, (uint32_t)(g_cpu.master_cycles - snes->beamMasterLast));
      uint8_t val = 0x42; // CPU version (bit 1) + open bus (bit 6)
      val |= snes->inNmi << 7; // bit 7 = VBlank flag (independiente de nmiEnabled)
      snes->inNmi = false;
      /* Conteo opt-in de LECTURAS de $4210 (SNESRECOMP_R4210_TRACE=<fichero>).
       *
       * El bit 7 se AUTOLIMPIA al leer, asi que el bucle de espera
       * $00F6F5-$00F705 da una vuelta por lectura: contar lecturas es contar
       * vueltas. Se cuentan todas y, aparte, las que caen dentro del bucle, con
       * el reloj de invitado al cerrar el frame, para poder alinear contra
       * hardware por tiempo de invitado y no por indice de frame (los dos
       * lados no reparten igual los frames de invitado).
       * Inerte sin la variable: coste cero cuando no se usa. */
      { static int tr = -1; static FILE *tf = NULL;
        static int last_f = -1;
        static unsigned long all = 0, inloop = 0;
        if (tr < 0) {
          const char *e = getenv("SNESRECOMP_R4210_TRACE");
          tr = (e && e[0] && e[0] != '0') ? 1 : 0;
          if (tr) {
            tf = fopen((e[0] == '1') ? "r4210_trace.tsv" : e, "w");
            if (tf) fprintf(tf, "# frame\tmaster\treads\treads_loop\n");
          }
        }
        if (tr && tf) {
          extern int snes_frame_counter;
          extern uint32_t g_interp816_cur_pc;
          if (snes_frame_counter != last_f) {
            /* Se escribe TAMBIEN cuando no hubo lecturas: que un tramo no
             * sondee $4210 es un dato, no un hueco. */
            if (last_f >= 0)
              fprintf(tf, "%d\t%llu\t%lu\t%lu\n", last_f,
                      (unsigned long long)g_cpu.master_cycles, all, inloop);
            last_f = snes_frame_counter;
            all = inloop = 0;
            fflush(tf);
          }
          all++;
          if (g_interp816_cur_pc >= 0xF6F5u && g_interp816_cur_pc <= 0xF705u)
            inloop++;
        }
      }
      return val;
    }
    case 0x4211: {
      uint8_t val = snes->inIrq << 7;
      snes->inIrq = false;
      return val;
    }
    case 0x4212: {
      // Static-recomp h/v-counter model: real hardware updates hPos every
      // dot-clock; recomp has no dot-clock, so each $4212 read advances
      // hPos by a fixed step. Calibrated so a typical busy-wait crosses
      // both edges in ~10-20 reads. Bit 6 = hblank (dots ~1024..1364 of
      // a 1364-dot scanline). See docs/VIRTUAL_HW_CONTRACT.md.
      /* Whole-program interpreter runs already advance the beam from every
       * opcode's measured master clocks. Applying the legacy static-recomp
       * polling tick as well doubles time in $4212 wait loops (SMRPG's boot
       * fades completed in half the reference frame count). */
      extern int g_interp_apu_driving;
      /* SNESRECOMP_HVBJOY_EXACT=1 (§22.43, medido 2026-12-08): modelo real de
       * HVBJOY en vez del sintetico, para A/B aislado. Dos correcciones:
       *   1. el borde de H-blank sube en el dot 274 de la linea (h = 1096 de
       *      1364), no en h = 1024, que son 72 master clocks antes;
       *   2. no se avanza el haz a mano 64 clocks POR LECTURA: el haz ya lo
       *      mueve el reloj de invitado (interprete) o la capa AOT, y este
       *      empujon es lo que adelanta el borde en el resto de los casos.
       * Sin la variable todo queda como estaba: el default es el modelo
       * sintetico y el golden de [fstate] sigue siendo valido. */
      static int hvbjoy_exact = -1;
      if (hvbjoy_exact < 0) {
        const char *e = getenv("SNESRECOMP_HVBJOY_EXACT");
        hvbjoy_exact = (e && e[0] && e[0] != '0') ? 1 : 0;
      }
      if (!g_interp_apu_driving && !hvbjoy_exact)
        snes_advance_beam(snes, 64, false);
      // Bit 7 = vblank. The real frame loop drives vblank via inNmi, not
      // inVblank (inVblank is never set true), so on the static-recomp
      // path bit 7 must be SYNTHESIZED the same way bit 6 is — otherwise a
      // boot vblank-wait loop that polls $4212 bit 7 BEFORE the first NMI
      // (while the single host fiber is blocked in SwitchToFiber and real
      // frame timing is frozen) never sees the edge and spins forever
      // (Super Metroid I_RESET $00:843C: `LDA $4212 / BPL` x4 settle).
      // The synthetic advance shares the live beam helper, so IRQ and
      // auto-joypad edges remain coherent with the reported counters.
      uint8_t val = (snes->autoJoyTimer > 0);
      /* A/B DE LA COSTURA DEL FRAME (SNESRECOMP_SEAM_V=0, §22.40).
       *
       * El bucle del juego espera el INICIO de vblank ($C8:F42A LDA $4212 /
       * $C8:F42D BPL) y sale con la MISMA lectura que arma el auto-joypad, asi
       * que su primer sondeo de bit0 ($C8:F433) lo encuentra ocupado y gira
       * ~86 veces (hardware: 1). Con SEAM_V=0 ese primer sondeo consume de
       * golpe el resto de vblank -haz y reloj del invitado- y reanuda en v=0,
       * que es donde hardware tiene al invitado despues de trabajar en vblank.
       * Sin la variable no entra nunca. */
      if (val) {
        static int seam = -1;
        if (seam < 0) {
          const char *e = getenv("SNESRECOMP_SEAM_V");
          /* DEFAULT: entregar el control en v=0 (§22.40).
           * SNESRECOMP_SEAM_V=225 restaura la costura historica (v=225) para
           * repetir el A/B: 86,5 vueltas de joypad por frame en vez de 0,87. */
          seam = (e && e[0] && atoi(e) == 225) ? 0 : 1;
        }
        /* SOLO en el sondeo del joypad ($C8:F433 BIT $4212). Sin esta puerta
         * el salto tambien atrapa al bucle de espera de vblank ($C8:F42A),
         * cuya lectura que cruza v=225 arma el joypad: alli el salto devuelve
         * bit7=0 y el bucle nunca sale (medido: el invitado se va a 12,4 mil
         * millones de master sin avanzar de frame). */
        extern uint32_t g_interp816_cur_pc;
        if (seam && (g_interp816_cur_pc & 0xFFFFFFu) == 0xC8F433u) {
          extern CpuState g_cpu;
          const uint64_t per = 357368ull;           /* 262 lineas x 1364 */
          const uint64_t t = (snes->beamMasterLast / per + 1ull) * per;
          g_cpu.master_cycles += t - snes->beamMasterLast;
          snes_sync_master_clock(snes, t);
          val = 0;
        }
      }
      val |= (snes->hPos >= (hvbjoy_exact ? 1096 : 1024)) << 6;
      val |= (snes->inVblank || snes->vPos >= 225) << 7;
      /* Lecturas de $4212 en las tres zonas del arranque que lo leen
       * (SNESRECOMP_R4212_TRACE=1): logo tras $4200=$21, espera de vblank
       * inicial y espera/joypad del bucle principal. Da gf, pc24, haz y valor
       * para compararlos con scanline/hpos de Mesen (Defecto 1, 22.79).
       * Inerte sin la variable. */
      { static int tr = -1;
        if (tr < 0) { const char *e = getenv("SNESRECOMP_R4212_TRACE");
                      tr = (e && e[0] && e[0] != '0') ? 1 : 0; }
        const uint32_t pc = g_guest_pc24;
        if (tr && ((pc >= 0xC08000u && pc <= 0xC080FFu) ||
                   (pc >= 0xC08490u && pc <= 0xC084AFu) ||
                   (pc >= 0xC8F420u && pc <= 0xC8F440u)))
          fprintf(stderr, "[r4212] gf=%llu pc=%06X v=%u h=%u val=%02X\n",
                  snes_guest_frame_count(), (unsigned)pc,
                  (unsigned)snes->vPos, (unsigned)snes->hPos, val);
      }
      return val;
    }
    case 0x4213:
      return snes->ppuLatch << 7; // IO-port
    case 0x4214:
      return snes->divideResult & 0xff;
    case 0x4215:
      return snes->divideResult >> 8;
    case 0x4216:
      return snes->multiplyResult & 0xff;
    case 0x4217:
      return snes->multiplyResult >> 8;
    case 0x4016:  /* JOYSER0 — manual joypad read for controller 1. */
    case 0x4017:  /* JOYSER1 — manual joypad read for controller 2. */
      /* $4016 bit 0 latches both pads; reads shift B through R, then 1s. */
      return joypad_read_serial(snes, adr - 0x4016);
    case 0x4218:
      return joypad_auto_read_reg(snes->input1_currentState, adr);
    case 0x4219:
      return joypad_auto_read_reg(snes->input1_currentState, adr);
    case 0x421a:
      return joypad_auto_read_reg(snes->input2_currentState, adr);
    case 0x421b:
      return joypad_auto_read_reg(snes->input2_currentState, adr);
    case 0x421c:
    case 0x421e:
    case 0x421d:
    case 0x421f:
      return 0;

    default: {
      return 0;
    }
  }
}

void snes_writeReg(Snes* snes, uint16_t adr, uint8_t val) {
  switch(adr) {
    case 0x4016:
      joypad_write_strobe(snes, val);
      break;
    case 0x4200: {
      snes->autoJoyRead = val & 0x1;
      if(!snes->autoJoyRead) snes->autoJoyTimer = 0;
      /* Traza de ESCRITURAS a $4200 (SNESRECOMP_REG4200_TRACE=1).
       *
       * El oraculo de Mesen guarda los valores escritos en cada fotograma
       * unidos con '+' (columna `sw4200`), asi que el lado del motor tiene que
       * dar lo mismo: fotograma de invitado, valor y pc24. Sin el fotograma no
       * se puede comparar, que es justo lo que mide el Defecto 1 (22.78).
       * Inerte sin la variable. */
      { static int reg_tr = -1;
        if (reg_tr < 0) { const char *e = getenv("SNESRECOMP_REG4200_TRACE");
                          reg_tr = (e && e[0] && e[0] != '0') ? 1 : 0; }
        if (reg_tr) {
          fprintf(stderr, "[w4200] gf=%llu val=%02X pc=%06X\n",
                  snes_guest_frame_count(), val,
                  (unsigned)g_guest_pc24);
        }
      }
      snes->hIrqEnabled = val & 0x10;
      snes->vIrqEnabled = val & 0x20;
      { static int nmi_log = 0;
        if (nmi_log < 20) {
          fprintf(stderr, "[CPU_W] $4200=$%02X (NMI=%d IRQ_h=%d IRQ_v=%d AJR=%d)\n",
                  val, (val >> 7) & 1, (val >> 4) & 1, (val >> 5) & 1, val & 1);
          nmi_log++;
        }
      }
      snes->nmiEnabled = val & 0x80;
      if(!snes->hIrqEnabled && !snes->vIrqEnabled) {
        snes->inIrq = false;
      }
      // TODO: enabling nmi during vblank with inNmi still set generates nmi
      //   enabling virq (and not h) on the vPos that vTimer is at generates irq (?)
      break;
    }
    case 0x4201: {
      if(!(val & 0x80) && snes->ppuLatch) {
        // latch the ppu
        ppu_read(g_ppu, 0x37);
      }
      snes->ppuLatch = val & 0x80;
      break;
    }
    case 0x4202: {
      snes->multiplyA = val;
      break;  
    }
    case 0x4203: {
      snes->multiplyResult = snes->multiplyA * val;
      break;
    }
    case 0x4204: {
      snes->divideA = (snes->divideA & 0xff00) | val;
      break;
    }
    case 0x4205: {
      snes->divideA = (snes->divideA & 0x00ff) | (val << 8);
      break;
    }
    case 0x4206: {
      if(val == 0) {
        snes->divideResult = 0xffff;
        snes->multiplyResult = snes->divideA;
      } else {
        snes->divideResult = snes->divideA / val;
        snes->multiplyResult = snes->divideA % val;
      }
      break;
    }
    case 0x4207: {
      snes->hTimer = (snes->hTimer & 0x100) | val;
      break;
    }
    case 0x4208: {
      snes->hTimer = (snes->hTimer & 0x0ff) | ((val & 1) << 8);
      break;
    }
    case 0x4209: {
      snes->vTimer = (snes->vTimer & 0x100) | val;
      break;
    }
    case 0x420a: {
      snes->vTimer = (snes->vTimer & 0x0ff) | ((val & 1) << 8);
      break;
    }
    case 0x420b: {
      /* Log DMA triggers */
      { static int dma420b_log = 0;
        if (val != 0 && dma420b_log < 30) {
          for (int ch = 0; ch < 8; ch++) {
            if (val & (1 << ch)) {
              DmaChannel *c = &snes->dma->channel[ch];
              fprintf(stderr, "[DMA_TRIG] ch%d bAdr=$%02X src=%02X:%04X size=$%04X\n",
                      ch, c->bAdr, c->aBank, c->aAdr, c->size);
            }
          }
          dma420b_log++;
        }
      }
      for (int ch = 0; ch < 8; ch++) {
        if (val & (1 << ch)) {
          DmaChannel *c = &snes->dma->channel[ch];
          ppudma_record_dma(ch, c->fromB, c->aBank, c->aAdr, c->bAdr, c->size);
        }
      }
      /* Bytes que pide esta transferencia (todos los canales disparados). Se
       * captura ANTES de dma_startDma porque el drenaje consume los `size`. */
      int _dma_bytes = 0;
      /* Bytes que van MARCADOS POR EL S-DD1 (el chip dicta el ritmo): misma
       * condicion que usa dma.c para armar la sesion de descompresion, o sea
       * direccion A->B y banco fuente en la ventana MMC $C0-$FF. El resto es
       * DMA normal de bus. Se separan porque no cuestan lo mismo (ver
       * BEAM_INSTRUMENTACION 22.13): el bus simple son 8 master/byte, mientras
       * que una transferencia alimentada por el S-DD1 ronda los 28. */
      int _dma_bytes_sdd1 = 0;
      {
        const int _is_sdd1 = (snes->cart && snes->cart->type == CART_SDD1 &&
                             snes->cart->sdd1) ? 1 : 0;
        for (int ch = 0; ch < 8; ch++) {
          if (!(val & (1 << ch))) continue;
          const DmaChannel *_c = &snes->dma->channel[ch];
          /* `size` es de 16 bits con 0 = 65536 bytes. */
          const int _n = _c->size ? (int)_c->size : 65536;
          _dma_bytes += _n;
          /* Mismo test que sdd1_dma_init: canal habilitado por hard $4800 y
           * soft $4801, direccion A->B y banco fuente en $C0-$FF. */
          if (_is_sdd1 && !_c->fromB && (_c->aBank & 0xFF) >= 0xC0 &&
              (snes->cart->sdd1->r4800 & snes->cart->sdd1->r4801 &
               (1u << ch)))
            _dma_bytes_sdd1 += _n;
        }
      }
      dma_startDma(snes->dma, val, false);
      {
        /* EXPERIMENT (dma-charge): dma_doDma models the transfer in CPU-cycle
         * units (2 cycles per drain-loop iteration: 6 added per byte, consumed
         * 2 at a time = the documented 8 cycles/byte - 2 overlap), but the
         * drained cycles were never credited to the guest clock, so every
         * DMA-heavy sequence (boot loading, S-DD1 streaming) ran ahead of real
         * time. Count the loop iterations and charge them to the guest
         * (CPU cycles + master = cycles * 6), keeping the beam in sync.
         *
         * MEASURED (2026-09-28, Star Ocean intro/menu load, replay rep_menu2):
         * with the charge on, guest master_cycles run ~13% hot per guest frame
         * (402-464k vs the 357,368 of one frame) and the forced-blank stretch
         * between the intro fades grows 123 -> 185 guest frames, against 124
         * measured on hardware (mesen_oracle.tsv pass 2: fr 718..841 blank).
         * With the charge off the same run measures 123 - hardware-exact, as
         * does the fade-in-1 -> fade-out distance (recomp 288 vs hardware 287).
         * The charge was never validated against the oracle and it demonstrably
         * pushes guest time away from it, so it stays OFF by default and is
         * only reachable for A/B with SNESRECOMP_DMA_CHARGE=1. Only the
         * accounting differs either way; the transfer itself always completes. */
        static int s_dma_charge = -1;
        if (s_dma_charge < 0) {
          const char *_e = getenv("SNESRECOMP_DMA_CHARGE");
          s_dma_charge = (_e && _e[0] == '1' && _e[1] == '\0') ? 1 : 0;
        }
        /* SNESRECOMP_DMA_CHARGE_RATE="<master por byte>" (0 = apagado, el
         * defecto actual por compatibilidad de audio). Palanca de calibracion
         * nueva (2026-11-16): el coste de hardware de una DMA por el bus
         * principal es de 8 ciclos maestros por byte, pero la carga historica
         * de SNESRECOMP_DMA_CHARGE=1 cobra 12 por *iteracion* y hay 4
         * iteraciones por byte, es decir 48 master/byte: SEIS VECES de mas.
         * Por eso el A/B de arranque da -18 frames con la carga apagada y +48
         * con la carga historica encendida, con el valor de hardware dentro
         * del hueco. Ver BEAM_INSTRUMENTACION 22.7.
         *
         * Unidades: BYTES (no iteraciones), para que no haya que recordar el
         * factor 4. El resultado se cobra igual que la carga historica: al
         * reloj maestro y al de CPU (master/6), con resincronizacion del haz. */
        /* Defectos CALIBRADOS (2026-11-16, BEAM_INSTRUMENTACION 22.14): 13 para
         * la DMA plana y 28 para la marcada por el S-DD1. Con ellos la pagina
         * directa del motor coincide con Mesen a distancia 0 en el mismo frame
         * de gf 87 a gf 1140, y el audio se comprobo de oido en la corrida
         * visible. Con 0,0 la DMA no cuesta nada y el invitado se adelanta 18
         * frames en el arranque (mas 26 y 44 en las cargas). */
                 static int s_dma_rate = -1;
         static int s_dma_rate_sdd1 = -1;
         if (s_dma_rate < 0) {
           const char *_r = getenv("SNESRECOMP_DMA_CHARGE_RATE");
           /* DEFECTO 0 DESDE 2026-11-16 16:xx: la calibracion 13/28 de §22.14
            * se midio sobre el arranque y el oido, y en la corrida visible
            * completa resulto ser una REGRESION con tres sintomas a la vez:
            * parpadeo negro/imagen por fuerza de blank (§22.22), chasquidos y
            * mini-silencios en los dialogos de la cinematica del principio, y
            * glitches de tiles del fondo en la zona de cofres (§22.24). Con
            * SNESRECOMP_DMA_CHARGE_RATE=0 los tres desaparecen (comprobado por
            * el usuario en ventana visible, 2026-11-16). No es que el cargo sea
            * conceptualmente erroneo: es que 13 y 28 no estan validados contra
            * el oraculo en contenido, y desplazan cuando terminan las
            * transferencias. Queda como palanca para recalibrar con Mesen. */
           s_dma_rate = (_r && _r[0]) ? atoi(_r) : 0;
           if (s_dma_rate < 0) s_dma_rate = 0;
           /* La tasa del S-DD1 es independiente; si solo se da la generica,
            * hereda para que una sola variable siga sirviendo de A/B. */
           const char *_s = getenv("SNESRECOMP_DMA_CHARGE_RATE_SDD1");
           s_dma_rate_sdd1 = (_s && _s[0]) ? atoi(_s)
                          : ((_r && _r[0]) ? s_dma_rate : 0);
          if (s_dma_rate_sdd1 < 0) s_dma_rate_sdd1 = 0;
        }
        /* SNESRECOMP_DMA_LOG="lo-hi" (ventana de frames de host): una linea
         * por transferencia con lo que hace falta para compararla con una
         * parada de Mesen (bytes pedidos, ciclos drenados y master inicial). */
        static int s_dma_log = -1, s_dma_log_lo = -1, s_dma_log_hi = -1;
        if (s_dma_log < 0) {
          s_dma_log = 0;
          const char *_l = getenv("SNESRECOMP_DMA_LOG");
          if (_l) sscanf(_l, "%d-%d", &s_dma_log_lo, &s_dma_log_hi);
        }
        extern CpuState g_cpu;
        extern int snes_frame_counter;
        int _dma_iters = 0;
        uint64_t _m0 = g_cpu.master_cycles;
        /* Contar siempre: el recuento no cambia el comportamiento (el bucle es
         * el mismo) y permite medir con la carga apagada. */
        while (dma_cycle(snes->dma)) { _dma_iters++; }
        if ((s_dma_rate > 0 || s_dma_rate_sdd1 > 0) && _dma_bytes > 0) {
          const int _plain = _dma_bytes - _dma_bytes_sdd1;
          uint64_t _dm = (uint64_t)_plain * (uint64_t)s_dma_rate +
                         (uint64_t)_dma_bytes_sdd1 * (uint64_t)s_dma_rate_sdd1;
          if (_dm > 0) {
            g_cpu.master_cycles += _dm;
            g_cpu.cycles += _dm / 6u;
            snes_sync_master_clock(snes, g_cpu.master_cycles);
          }
        } else if (s_dma_charge) {
          g_cpu.cycles += (uint64_t)_dma_iters * 2u;
          g_cpu.master_cycles += (uint64_t)_dma_iters * 2u * 6u;
          snes_sync_master_clock(snes, g_cpu.master_cycles);
        }
        if (s_dma_log_lo >= 0 && snes_frame_counter >= s_dma_log_lo &&
            snes_frame_counter <= s_dma_log_hi) {
          fprintf(stderr,
                  "[dma] f=%d mask=%02X bytes=%d iters=%d ciclos=%llu master0=%llu\n",
                  snes_frame_counter, (unsigned)val, _dma_bytes, _dma_iters,
                  (unsigned long long)(g_cpu.master_cycles - _m0),
                  (unsigned long long)_m0);
        }
      }
      break;
    }
    case 0x420c: {
      /* LLE (and AOT via recomp_write_internal_reg) both land here. Presentation
       * draws (SimpleHdma) re-arm from this latch — without it, LLE games keep
       * last_hdmaen at 0 and wipe channel hdmaActive before every present. */
      g_snesrecomp_last_hdmaen = val;
      dma_startDma(snes->dma, val, true);
      break;
    }
    default: {
      break;
    }
  }
}

uint8_t snes_read(Snes* snes, uint32_t adr) {
  uint8_t bank = adr >> 16;
  adr &= 0xffff;
  if(bank == 0x7e || bank == 0x7f) {
    return snes->ram[((bank & 1) << 16) | adr]; // ram
  }
  if(bank < 0x40 || (bank >= 0x80 && bank < 0xc0)) {
    if(adr < 0x2000) {
      return snes->ram[adr]; // ram mirror
    }
    if(adr >= 0x2100 && adr < 0x2200) {
      return snes_readBBus(snes, adr & 0xff); // B-bus
    }
    if (adr == 0x4016 || adr == 0x4017)
      return snes_readReg(snes, adr);
    if(adr >= 0x4200 && adr < 0x4220 || adr >= 0x4218 && adr < 0x4220) {
      return snes_readReg(snes, adr); // internal registers
    }
    if(adr >= 0x4300 && adr < 0x4380) {
      return dma_read(snes->dma, adr); // dma registers
    }
  }
  // read from cart
  return cart_read(snes->cart, bank, adr);
}

void snes_write(Snes* snes, uint32_t adr, uint8_t val) {
  uint8_t bank = adr >> 16;
  adr &= 0xffff;
  if(bank == 0x7e || bank == 0x7f) {
    uint32_t addr = ((bank & 1) << 16) | adr;
    uint8_t old = snes->ram[addr];
    snes->ram[addr] = val; // ram
#if SNESRECOMP_TRACE
    snes_trace_direct_wram_write(addr, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
    { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
      debug_on_wram_write_byte(addr, old, val); }
#endif
  }
  if(bank < 0x40 || (bank >= 0x80 && bank < 0xc0)) {
    if(adr < 0x2000) {
      uint8_t old = snes->ram[adr];
      snes->ram[adr] = val; // ram mirror
#if SNESRECOMP_TRACE
      snes_trace_direct_wram_write((uint32_t)adr, old, val);
#endif
#if SNESRECOMP_REVERSE_DEBUG
      { extern void debug_on_wram_write_byte(uint32_t, uint8_t, uint8_t);
        debug_on_wram_write_byte((uint32_t)adr, old, val); }
#endif
    }
    if(adr >= 0x2100 && adr < 0x2200) {
      snes_writeBBus(snes, adr & 0xff, val); // B-bus
    }
    if(adr >= 0x4200 && adr < 0x4220) {
      snes_writeReg(snes, adr, val); // internal registers
    }
    if(adr == 0x4016) {
      snes_writeReg(snes, adr, val); // manual joypad strobe
    }
    if(adr >= 0x4300 && adr < 0x4380) {
      dma_write(snes->dma, adr, val); // dma registers
      /* S-DD1 spies on DMA channel register writes */
      if (snes->cart && snes->cart->type == CART_SDD1 && snes->cart->sdd1)
        sdd1_dma_channel_write(snes->cart->sdd1, adr, val);
    }
    if(adr >= 0x2100 && adr < 0x4400) {
      debug_server_on_reg_write(adr, val);
    }
  }
  // write to cart
  cart_write(snes->cart, bank, adr, val);
}
