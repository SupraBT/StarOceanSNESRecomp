/* blocktrace.c — traza de BLOQUE (no de fotograma) del estado del invitado.
 *
 * POR QUE EXISTE. El oraculo de estado por fotograma esta rechazado
 * (docs/DESCARTADAS.md §29, "Los registros de CPU por frame NO sirven como
 * oraculo de estado"): la frontera de fotograma del motor cae ~0,15 fotogramas
 * mas tarde que la de Mesen, y en ese punto A/X/Y son valores de trabajo, asi
 * que el acuerdo medido es ruido (A coincidia 0,2 %). La leccion de §29 fue
 * que el instante de muestreo manda sobre el valor.
 *
 * Este modulo ataca justo eso: en vez de UN valor por fotograma, escribe un
 * registro (master, A, X, Y, S, D, DB, PB, P, PC) en CADA frontera de bloque
 * basico. Con miles de muestras por fotograma, la chance de que exista un
 * instante del mismo PC con el mismo estado es alta, y el comparador puede
 * emparejar por ciclo en vez de por indice de fotograma.
 *
 * MEDIDA que justifica el muestreo denso (traza de Mesen por instruccion,
 * frames 934-936, contra la corrida del motor con la misma entrada):
 *   - muestreo por fotograma (1 muestra/frame): 1 de 6 campos coincidentes
 *   - muestreo por bloque (denso):             5 de 6 campos coincidentes
 *   (A, Y, S, DP y DB exactos; solo X se mueve 4 unidades = otra instruccion)
 *
 * POR QUE cpu_dispatch_pc_from. Es el UNICO choke point por el que pasa toda
 * frontera de bloque basico: el codigo AOT resuelve el flujo de control con
 * llamadas C nativas y NO mantiene un PC vivo entre instrucciones (ver
 * SNES_COSIM.md: "No live PC field"), asi que ahi el PC de 24 bits es la
 * direccion REAL del bloque que se va a ejecutar. Un unico hook nos da
 * cobertura completa sin tocar el codigo generado.
 *
 * AVISO sobre ese parrafo. NO se sostiene hoy. Hay DOS_CALL_SITIOS distintos
 * que emiten aqui, y ninguno de los dos es `cpu_dispatch_pc_from`:
 *   - `cpu_trace_block` (cpu_trace.c), al que el codigo AOT llama en cada
 *     frontera de bloque, y
 *   - el bucle de opcodes del interprete (interp_bridge.c).
 * Que de los dos produce filas, y en que proporcion, NO se puede suponer: es
 * justo lo que mide el fichero de cobertura de abajo. Por eso la columna `org`
 * dice de donde sale cada fila, y por eso existe SO_BLOCKCOV.
 *
 * COMPILACION FUERA. Todo el modulo cuelga de un static inicializado a -1 y
 * de un getenv leido UNA vez; con la variable ausente el unico coste es una
 * comparacion de int por bloque, y el fprintf no llega a ejecutarse nunca.
 *
 * Variables de entorno:
 *   SO_BLOCKTRACE=<fichero>   activa la traza (obligatorio; sin esto no hace nada)
 *   SO_BLOCKTRACE_FROM=<n>    primer fotograma a trazar (por defecto 0 = todos)
 *   SO_BLOCKTRACE_UNTIL=<n>   ultimo fotograma (por defecto = infinito)
 *   SO_BLOCKTRACE_EVERY=<n>   1 de cada N bloques (por defecto 1 = denso)
 *   SO_BLOCKCOV=<fichero>     vuelca el reparto por fotograma (ver mas abajo)
 *
 * Formato de salida (TSV, una linea por bloque):
 *   master cycles A X Y S D DB PB P pc24 op op1 op2 op3 4210 frame org apw w40 w41 w42 w43
 * Todo en mayusculas hex, sin 0x. `master` y `cycles` son el reloj MAESTRO y
 * el de CPU respectively: son las dos columnas con las que se alinea contra
 * la traza de Mesen (que reporta `master` y `cyc`).
 *
 * LOCKSTEP CONTRA MESEN. Las columnas op..op3 son los bytes de la instruccion,
 * y existen para el comparador de lockstep: comparar instruccion a instruccion
 * exige poder NOMBRAR la instruccion exacta, no solo su direccion. La traza
 * equivalente la produce `mesen_lockstep_trace.lua`, que emite las MISMAS 22
 * columnas y las samplea en el mismo instante (antes de ejecutar).
 * NO se comparan `master`/`cycles`: el modelo de reloj del motor y el de Mesen
 * son distintos por construccion y no deben coincidir.
 *
 * LAS 7 COLUMNAS NUEVAS (todas al final, para no mover las 15 que ya leia el
 * comparador):
 *   frame  snes_frame_counter en el instante de la fila. Sin esto NO se puede
 *          medir cobertura por fotograma, porque el reloj del motor no esta
 *          alineado con el de Mesen y la unica forma de comparar "instrucciones
 *          por fotograma" es agrupar por el numero de fotograma del INVITADO.
 *   org    de donde sale la fila: 0 = `cpu_trace_block` (frontera de bloque
 *          basico, que puede contener VARIAS instrucciones y solo la ve el
 *          codigo AOT), 1 = bucle de opcodes del LLE (una fila = exactamente
 *          una instruccion). Mesen solo traza instrucciones, asi que emite 1.
 *   apw    numero ACUMULADO de escrituras del invitado a $2140-$2143 desde el
 *          arranque. Es el reloj del flujo de audio: dos motores que ejecutan
 *          el mismo codigo tienen que hacer avanzar este reloj igual.
 *   w40..w43  ultimo valor entregado a cada uno de los cuatro puertos. El
 *          invitado nunca escribe $2144-$214F (`apu_writePortNow` hace
 *          `port &= 3`): programa los registros del DSP por indice en $2140 y
 *          dato en $2141. La diff de estas cuatro columnas por instruccion es
 *          lo que separa "el motor entrega el mismo flujo de bytes" de "el
 *          motor entrega el mismo flujo con el mismo ritmo".
 */

#include "cpu_state.h"
#include "blocktrace.h"
#include "snes/snes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* La instrumentacion de traza densa es OPCIONAL y por defecto esta
 * DESACTIVADA en tiempo de compilacion. Con SNESRECOMP_BLOCKTRACE=0 (defecto)
 * los llamantes en el bucle caliente ni siquiera existen, asi que el bucle LLE
 * queda exactamente como estaba antes de anadir esta herramienta: cero
 * instrucciones, cero llamadas, cero coste. Eso importa porque el punto de
 * enganche esta DENTRO del bucle de opcodes del interprete, que se ejecuta
 * millones de veces por fotograma; una llamada a funcion por opcode, aunque
 * solo compare un puntero nulo, es lo bastante cara como para ensuciar las
 * medidas de FPS que se quieren cerrar.
 *
 * Para medir (solo diagnostico, nunca en produccion):
 *   cmake -S . -B build-trace -DSNESRECOMP_BLOCKTRACE=ON ...
 *   SO_BLOCKTRACE=<fichero> ./StarOcean.exe
 */
#ifndef SNESRECOMP_BLOCKTRACE
#define SNESRECOMP_BLOCKTRACE 0
#endif

#if !SNESRECOMP_BLOCKTRACE

/* Compilado fuera: el fichero sigue formando parte del proyecto para que el
 * objetivo exista cuando se activa, pero no aporta ni un solo simbolo. */
int snes_frame_counter_bt_unused_;

#else

/* El contador de fotogramas lo define snes.c; aqui solo se lee. Declararlo
 * aqui lo duplicaba, y duplicar un global fuerte rompe el enlazado. */
extern int snes_frame_counter;
/* Haz vivo del modelo + contador de frames de INVITADO. Se anaden como
 * columnas al FINAL para no mover las 23 que ya lee el comparador (misma
 * regla que las 7 columnas del bloque anterior). Sin ellas, comparar el motor
 * contra Mesen obliga a inferir la scanline del reloj master, que es justo lo
 * que la traza del haz demostro que no se puede (el ancla de Mesen deriva). */
extern Snes *g_snes;
extern unsigned long long snes_guest_frame_count(void);

FILE *g_blocktrace_fp = NULL;
int  g_blocktrace_on = 0;
int  g_blocktrace_every = 1;
unsigned long g_blocktrace_n = 0;
unsigned long g_blocktrace_calls = 0;
int  g_blocktrace_from = 0;
int  g_blocktrace_until = -1;

/* Estado del flujo de puertos $2140-$2143. Lo actualiza blocktrace_apu_write(),
 * que el bus de escritura del invitado llama en RtlApuWrite (common_rtl.c), no
 * en apu_writePortNow: la cola del APU puede aplazar la ENTREGA de un byte
 * varias instrucciones, y para comparar con Mesen importa el instante en que
 * el invitado lo ESCRIBIO, no en que el SPC700 lo consume. */
unsigned long g_bt_apw = 0;
unsigned char g_bt_w[4] = {0, 0, 0, 0};

/* ---- COBERTURA POR FOTOGRAMA (SO_BLOCKCOV) --------------------------------
 * El numero de filas de la traza NO es el numero de instrucciones que ejecuta
 * el motor: solo cuenta las que pasan por uno de los dos enganches. Lo que de
 * verdad se ejecuta ademas esta el codigo AOT generado, que entra por
 * `cpu_dispatch_*` sin pasar por el bucle del interprete. Este volcado mide el
 * reparto para poder decir, con numeros, cuanto de lo que el motor ejecuta es
 * invisible para la traza.
 *
 *   lle_steps     filas emitidas por el bucle de opcodes = 1 instruccion cada
 *                 una. Es la cifra que el lockstep puede comparar 1:1.
 *   blocks        llamadas a `cpu_trace_block`, que es donde el codigo AOT
 *                 declara una frontera de bloque. Cada una contiene >=1
 *                 instruccion y puede contener varias, asi que es una COTA
 *                 INFERIOR, no el total. Si sale 0, el codigo AOT de este
 *                 proyecto no emite el hook y la traza es 100 % LLE.
 *   bounce_pair   `cpu_dispatch_pc_paired`: el interprete ya apilo el marco de
 *   bounce_disp   retorno y salta a un cuerpo AOT. Es el "bounce AOT" propiamente
 *                 dicho, la cuenta de veces que el LLE cede el control al AOT.
 *   (los dos anteriores) `cpu_dispatch_pc_from`: retornos y llamadas indirectas
 *                 que vuelven a entrar por la tabla de despacho.
 *   bounce_call   `cpu_dispatch_call_pc` y su variante `_pushed`: JSR/JSL a un
 *                 puntero (rutinas de IA, tabla de saltos, sprites).
 *
 * MEDIDO (2026-10-03, frames 930-940 del juego en marcha, el mismo recorrido en
 * los dos motores): el juego ejecuta 15.727 instrucciones por fotograma en
 * Mesen, y de esas el motor solo deja pasar 3.551 por el bucle del interprete.
 * O sea, la traza por instruccion cubre el 22,6 % del trabajo real, y el
 * 77,4 % restante NO pasa ni por el LLE ni por ninguno de los contadores de
 * este volcado. Ver README_LOCKSTEP.md seccion 10 para que se deduce de ahi.
 */
static unsigned long s_cov[blocktrace_cov_kind_count];
static FILE *s_cov_fp = NULL;

/* Reparto trabajo/sueño del ultimo fotograma. Ver blocktrace.h. */
static unsigned long long s_q_master_ini = 0;
static unsigned long long s_q_master_fin = 0;
static unsigned long      s_q_steps = 0;
static uint32_t            s_q_last_pc = 0;
static uint32_t            s_q_resume_pc = 0;
static unsigned long       g_lle_total = 0;   /* pasos LLE desde el arranque */
static uint32_t            g_lle_last_pc = 0; /* PC de la ultima de esos pasos */

/* ---- ORACULO DE ESCRITURA EN WRAM --------------------------------------
 * Flujo (offset fisico, valor) hasheado EN ORDEN, global y por pagina de
 * 16 KiB. Ver blocktrace.h para que se busca con esto y para la
 * especificacion del byte que hay que replicar en Lua.
 *
 * FNV-1a de 32 bits, y no de 64, porque el otro motor lo tiene que poder
 * calcular en Lua: el sesgo FNV-1a de 64 (14695981039346656037) NO cabe en el
 * entero con signo de 64 bits de Lua, asi que ahi se degrada a float y salen
 * hashes distintos por construccion. El de 32 (2166136261) cabe entero y el
 * producto intermedio cabe en 64 bits, de modo que el resultado aqui y el de
 * Lua son el MISMO numero bit a bit.
 *
 * Y 32 bits sobran: el flujo son del orden de 1.000 escrituras por fotograma,
 * asi que dos flujos distintos dan el mismo hash con probabilidad 2^-32, y
 * sobre 1.000 fotogramas la probabilidad de un falso "coinciden" es ~2e-7.
 */
#define FNV32_BASIS 2166136261u
#define FNV32_PRIME 16777619u
static uint32_t           s_wram_h = FNV32_BASIS;
static uint32_t           s_wram_p[BLOCKTRACE_WRAM_PAGES];
static unsigned long      s_wram_n = 0;
static int                s_wram_on = 0;

/* DONDE ESTAN LA PILA Y LA PAGINA DIRECTA. Para leer el oraculo de WRAM hay
 * que poder decir que ocupa cada pagina, y eso NO se deduce de las columnas de
 * hash: se mide. Aqui se guarda el estado de paginacion de la ultima
 * instruccion del fotograma, que es el que describe donde esta la pila y donde
 * la pagina directa cuando el fotograma se cierra. Sin esto, cualquier frase
 * del informe sobre que contiene la pagina baja seria una suposicion.
 *
 * OJO: el juego usa DB = 0 para la pila, o sea que la pila vive en el banco 0
 * y NO en WRAM. Medido, no supuesto: ver las columnas S/D/DB del volcado de
 * Mesen, que dan el mismo dato del otro motor. */
static uint16_t           s_bt_sp = 0x01FF;
static uint16_t           s_bt_dp = 0;
static uint8_t            s_bt_db = 0;
static uint8_t            s_bt_k = 0;

void blocktrace_set_paging(const CpuState *cpu) {
    s_bt_sp = cpu->S;
    s_bt_dp = cpu->D;
    s_bt_db = cpu->DB;
    s_bt_k  = cpu->PB;
}

/* Una escritura de UN byte del invitado a WRAM. Se llama desde `cpu_write8` y
 * desde el camino rapido de `cpu_write16` (una vez por byte, porque el bus es
 * de a byte). Solo cuando hay fichero de cobertura abierto: fuera de ahi no
 * entra ni una comparacion en el bus de escritura, que es de lo mas caliente
 * que hay. */
void blocktrace_wram_write(int off, unsigned v) {
    if (!s_wram_on) return;
    const unsigned b0 = (unsigned)off & 0xFFu;
    const unsigned b1 = ((unsigned)off >> 8) & 0xFFu;
    const unsigned b2 = v & 0xFFu;
    uint32_t h = s_wram_h;
    h = (h ^ b0) * FNV32_PRIME;
    h = (h ^ b1) * FNV32_PRIME;
    h = (h ^ b2) * FNV32_PRIME;
    s_wram_h = h;
    const unsigned pg = ((unsigned)off >> 14) & (BLOCKTRACE_WRAM_PAGES - 1u);
    uint32_t g = s_wram_p[pg];
    g = (g ^ b0) * FNV32_PRIME;
    g = (g ^ b1) * FNV32_PRIME;
    g = (g ^ b2) * FNV32_PRIME;
    s_wram_p[pg] = g;
    s_wram_n++;
}

static void blocktrace_wram_reset(void) {
    s_wram_h = FNV32_BASIS;
    for (int i = 0; i < BLOCKTRACE_WRAM_PAGES; i++) s_wram_p[i] = FNV32_BASIS;
    s_wram_n = 0;
}

/* Ultimo PC ejecutado por el bucle del interprete, y total de pasos. Lo lee el
 * gancho de fotograma para saber donde se quedo el invitado. */
unsigned long blocktrace_lle_total(void) { return g_lle_total; }
uint32_t blocktrace_last_lle_pc(void) { return g_lle_last_pc; }

/* Un fotograma de invitado empieza y termina aqui. Lo llama
 * `interp_bridge_run_until_quiescent`, que es la UNICA funcion por la que el
 * runner entra al invitado cada fotograma (src/so_rtl.c). Los ciclos master
 * entre `master_ini` y `master_fin` son los que el motor atribuye a este
 * fotograma; los `steps` son las instrucciones que de verdad ha ejecutado
 * dentro. La diferencia es el sueno. */
void blocktrace_quiescent_span(unsigned long long master_ini,
                               unsigned long long master_fin,
                               unsigned long steps, uint32_t last_pc,
                               uint32_t resume_pc) {
    s_q_master_ini = master_ini;
    s_q_master_fin = master_fin;
    s_q_steps = steps;
    s_q_last_pc = last_pc;
    s_q_resume_pc = resume_pc;
}

/* Cierre de un fotograma. El contador de fotogramas NO se incrementa hasta
 * justo despues de este punto en RtlRunFrame, asi que el numero que llega aqui
 * es el del fotograma que acaba de terminar. Volcar aqui y no en el cambio de
 * valor de `snes_frame_counter` dentro de blocktrace_emit() es lo que hace que
 * los fotogramas SIN una sola instruccion trazada aparezcan como 0 en vez de
 * desaparecer: sin ellos, el reparto por fotograma miente. */
void blocktrace_frame_done(void) {
    if (!s_cov_fp) return;
    /* Las tres ultimas columnas son el estado del flujo de audio al cerrar el
     * fotograma, y van aqui para no depender de la traza por instruccion:
     * `apw` ACUMULADO se diferencia entre fotogramas consecutivos para sacar
     * el ritmo de escrituras, que es lo que se compara con Mesen. Volcarlas en
     * el volcado por fotograma permite recorrer los 1000 fotogramas del juego
     * en marcha sin generar medio gigabyte de traza. */
    fprintf(s_cov_fp, "%d\t%lu\t%lu\t%lu\t%lu\t%lu\t%lu\t%02X\t%02X\t%02X\t%02X\t%llu\t%llu\t%lu\t%06X\t%06X\t%04X\t%04X\t%02X\t%02X\t%lu\t%08X",
            snes_frame_counter,
            s_cov[blocktrace_cov_lle_steps], s_cov[blocktrace_cov_blocks],
            s_cov[blocktrace_cov_bounce_pair], s_cov[blocktrace_cov_bounce_disp],
            s_cov[blocktrace_cov_bounce_call],
            g_bt_apw, g_bt_w[0], g_bt_w[1], g_bt_w[2], g_bt_w[3],
            s_q_master_ini, s_q_master_fin, s_q_steps,
            s_q_last_pc, s_q_resume_pc,
            s_bt_sp, s_bt_dp, s_bt_db, s_bt_k,
            s_wram_n, s_wram_h);
    for (int i = 0; i < BLOCKTRACE_WRAM_PAGES; i++)
        fprintf(s_cov_fp, "\t%08X", s_wram_p[i]);
    fputc('\n', s_cov_fp);
    memset(s_cov, 0, sizeof s_cov);
    blocktrace_wram_reset();
}

/* Bounce hacia codigo AOT. `kind` es `blocktrace_cov_bounce_pair` o
 * `blocktrace_cov_bounce_disp` (blocktrace.h). Se llama en
 * el punto donde el cuerpo AOT VA a ejecutarse (no en el de busqueda), que es
 * lo que convierte la cuenta en "veces que el AOT entro en juego". */
void blocktrace_mark_bounce(int kind) {
    if (kind >= 0 && kind < blocktrace_cov_kind_count) s_cov[kind]++;
}

/* Escritura del invitado a $2140-$2143. Mismo instante que ve Mesen: el
 * visitante de escritura salta al ejecutar el store. */
void blocktrace_apu_write(unsigned port, unsigned val) {
    port &= 3u;
    g_bt_apw++;
    g_bt_w[port] = (unsigned char)(val & 0xFFu);
}

/* Llamado una vez desde el arranque; es una sola lectura de getenv. */
void blocktrace_init(void) {
    const char *pth;
    const char *cov;
    if (g_blocktrace_fp || g_blocktrace_on) return;   /* ya inicializado */
    g_blocktrace_on = 1;                              /* evita reentrada */
    /* La cobertura se puede pedir sola: sirve para responder "cuanto ejecuta
     * el motor de lo que no veo" sin pagar el gigabyte de la traza. */
    cov = getenv("SO_BLOCKCOV");
    pth = getenv("SO_BLOCKTRACE");
    if (cov && cov[0]) {
        s_cov_fp = fopen(cov, "w");
        if (!s_cov_fp)
            fprintf(stderr, "[blocktrace] no he podido abrir la cobertura '%s'\n", cov);
        else {
            setvbuf(s_cov_fp, NULL, _IOFBF, 1 << 16);
            fprintf(s_cov_fp,
                    "# SO_BLOCKCOV frame\tlle_steps\tblocks\tbounce_paired\tbounce_dispatch\tbounce_call\tapw\tw40\tw41\tw42\tw43\tq_master_ini\tq_master_fin\tq_steps\tq_last_pc\tq_resume_pc\tS\tD\tDB\tB\twram_n\twram_h\twp0\twp1\twp2\twp3\twp4\twp5\twp6\twp7\n");
            s_wram_on = 1;
            blocktrace_wram_reset();
        }
    }
    if (!pth || !pth[0]) { g_blocktrace_on = s_cov_fp ? 1 : 0; return; }
    g_blocktrace_fp = fopen(pth, "w");
    if (!g_blocktrace_fp) {
        fprintf(stderr, "[blocktrace] no he podido abrir '%s'\n", pth);
        g_blocktrace_on = 0;
        return;
    }
    {
        const char *e;
        if ((e = getenv("SO_BLOCKTRACE_FROM")) && e[0]) g_blocktrace_from = atoi(e);
        if ((e = getenv("SO_BLOCKTRACE_UNTIL")) && e[0]) g_blocktrace_until = atoi(e);
        if ((e = getenv("SO_BLOCKTRACE_EVERY")) && e[0]) {
            int v = atoi(e);
            if (v >= 1) g_blocktrace_every = v;
        }
    }
    setvbuf(g_blocktrace_fp, NULL, _IOFBF, 1 << 20);
    { extern void blocktrace_atexit(void); atexit(blocktrace_atexit); }
    fprintf(g_blocktrace_fp,
            "# SO_BLOCKTRACE master\tcycles\tA\tX\tY\tS\tD\tDB\tPB\tP\tpc24\top\top1\top2\top3\t4210\tframe\torg\tapw\tw40\tw41\tw42\tw43\tvpos\thpos\tguestframe\n");
    fprintf(stderr, "[blocktrace] activo -> %s (from=%d until=%d every=%d)\n",
            pth, g_blocktrace_from, g_blocktrace_until, g_blocktrace_every);
}

/* Cuerpo comun a los dos puntos de enganche. `org` es 0 para la frontera de
 * bloque que declara el codigo AOT y 1 para el bucle de opcodes del LLE; ver la
 * columna `org` en la cabecera. */
static void bt_emit(CpuState *cpu, uint32_t pc24, int org) {
    FILE *f = g_blocktrace_fp;
    g_blocktrace_calls++;
    s_cov[org ? blocktrace_cov_lle_steps : blocktrace_cov_blocks]++;
    if (org) {
        g_lle_total++;
        g_lle_last_pc = pc24 & 0xFFFFFFu;
        /* Estado de paginacion del cierre del fotograma. Se captura aqui, que
         * es donde ya se tiene la CpuState en la mano, para no anadir ningun
         * punto de entrada nuevo al bus mas caliente del motor. */
        if (s_cov_fp) blocktrace_set_paging(cpu);
    }
    if (!f) return;
    if (g_blocktrace_from && snes_frame_counter < g_blocktrace_from) return;
    if (g_blocktrace_until >= 0 && snes_frame_counter > g_blocktrace_until) return;
    if (g_blocktrace_every > 1 && (g_blocktrace_n % (unsigned long)g_blocktrace_every)) {
        g_blocktrace_n++;
        return;
    }
    g_blocktrace_n++;
    /* Bytes de la instruccion que se va a ejecutar, leidos por el MISMO bus
     * que usa el invitado (cpu_read8), para que la instruccion sea comparable
     * byte a byte con la traza de Mesen. Cuatro bytes: la 65816 no tiene
     * instrucciones de mas de 4 bytes. */
    {
        const uint32_t a = pc24 & 0xFFFFFFu;
        const uint8_t bank = (uint8_t)((a >> 16) & 0xFFu);
        const uint16_t base = (uint16_t)(a & 0xFFFFu);
        const unsigned b0 = cpu_read8(cpu, bank, base);
        const unsigned b1 = cpu_read8(cpu, bank, (uint16_t)(base + 1));
        const unsigned b2 = cpu_read8(cpu, bank, (uint16_t)(base + 2));
        const unsigned b3 = cpu_read8(cpu, bank, (uint16_t)(base + 3));
        /* $4210 = banderas NMI/IRQ/vblank/hblank/auto-joypad. El arranque del
         * juego hace un spin sobre este registro esperando al hardware, asi que
         * volcarlo en la traza separa "el motor decodifica mal" de "el modelo
         * de hardware del motor difiere".
         *
         * LECTURA NO DESTRUCTIVA. $4210 tiene efecto colateral: leerlo BORRA
         * el latch de NMI pendiente (snes_readReg -> `snes->inNmi = false`,
         * snes/snes.c). Esta fila se escribe ANTES de ejecutar la instruccion,
         * asi que una lectura directa se come el flanco de vblank que el
         * invitado iba a leer a continuacion, y el arranque se queda girando
         * en $00:F6F5 para siempre (medido: el motor no salia del spin en 40
         * fotogramas, mientras Mesen salia en el fotograma 1). Por eso se
         * espia y se devuelve el latch a su estado previo: la instrumentacion
         * tiene que ser NEUTRA frente al hardware, no perturbarlo. */
        unsigned w4210;
        {
            extern Snes *g_snes;
            const bool saved_inNmi = g_snes ? g_snes->inNmi : false;
            w4210 = cpu_read8(cpu, 0x00, 0x4210);
            if (g_snes) g_snes->inNmi = saved_inNmi;
        }
        fprintf(f, "%llu\t%llu\t%04X\t%04X\t%04X\t%04X\t%04X\t%02X\t%02X\t%02X\t%06X\t%02X\t%02X\t%02X\t%02X\t%02X\t%d\t%d\t%lu\t%02X\t%02X\t%02X\t%02X\t%u\t%u\t%llu\n",
                (unsigned long long)cpu->master_cycles,
                (unsigned long long)cpu->cycles,
                cpu->A, cpu->X, cpu->Y, cpu->S, cpu->D,
                cpu->DB, cpu->PB, cpu->P,
                a, b0, b1, b2, b3, w4210,
                snes_frame_counter, org,
                g_bt_apw, g_bt_w[0], g_bt_w[1], g_bt_w[2], g_bt_w[3],
                /* Haz y frame de invitado: las dos magnitudes contra las que
                 * se compara Mesen. `frame` es de HOST (snes_frame_counter) y
                 * no es comparable con ppu.frameCount; `guestframe` si. */
                (unsigned)(g_snes ? g_snes->vPos : 0xFFFFu),
                (unsigned)(g_snes ? g_snes->hPos : 0xFFFFu),
                (unsigned long long)snes_guest_frame_count());
    }
}

/* Hook de frontera de bloque. `cpu` es el estado ANTES de ejecutar el bloque,
 * que es justo el instante en que el oraculo por instruccion tambie samplea. */
void blocktrace_emit(CpuState *cpu, uint32_t pc24) {
    bt_emit(cpu, pc24, 0);
}

/* Hook del bucle de opcodes del LLE. Una fila = una instruccion. */
void blocktrace_emit_lle(CpuState *cpu, uint32_t pc24) {
    bt_emit(cpu, pc24, 1);
}

/* Cierre voluntary desde el codigo de salida del anfitrion. */
void blocktrace_flush(void) {
    if (g_blocktrace_fp) {
        fflush(g_blocktrace_fp);
        fclose(g_blocktrace_fp);
        g_blocktrace_fp = NULL;
    }
    if (s_cov_fp) {
        fflush(s_cov_fp);
        fclose(s_cov_fp);
        s_cov_fp = NULL;
    }
}

/* Registrado al abrir el fichero: el bucle principal puede morir por un
 *SNESRECOMP_EXIT_AT_FRAME limpio o por un kill externo, y en ambos casos el
 * anillo de 1 MB debe llegar a disco. Sin esto, una traza que se lea mientras
 * el motor corre sale vacia. */
static void blocktrace_atexit(void) {
    fprintf(stderr, "[blocktrace] filas=%lu (llamadas totales=%lu)\n",
            g_blocktrace_n, g_blocktrace_calls);
    blocktrace_flush();
}
#endif /* SNESRECOMP_BLOCKTRACE */