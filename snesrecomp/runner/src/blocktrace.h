/* blocktrace.h — nombres compartidos de la instrumentacion de cobertura.
 *
 * Vive aparte de blocktrace.c porque los puntos que la alimentan estan en
 * ficheros que NO deben incluir la implementacion (el bucle caliente del
 * interprete, el bus de escritura del APU, la tabla de despacho AOT). Aqui solo
 * hay un enum, sin un solo simbolo, asi que incluirlo no cuesta nada y se
 * puede incluir siempre.
 *
 * Los valores son los indices de las columnas del volcado SO_BLOCKCOV, asi que
 * un numero equivocado aqui no rompe nada en silencio: sale en la columna
 * equivocada del fichero de cobertura.
 */
#ifndef SNESRECOMP_BLOCKTRACE_H
#define SNESRECOMP_BLOCKTRACE_H

enum {
    /* Una fila por instruccion del bucle de opcodes del LLE. */
    blocktrace_cov_lle_steps = 0,
    /* Llamadas a `cpu_trace_block`: fronteras de bloque que declara el codigo
     * AOT. Cada una contiene >= 1 instruccion, asi que es una cota inferior. */
    blocktrace_cov_blocks = 1,
    /* `cpu_dispatch_pc_paired`: el LLE cede el control a un cuerpo AOT. */
    blocktrace_cov_bounce_pair = 2,
    /* `cpu_dispatch_pc_from`: retorno o llamada indirecta que vuelve a entrar
     * por la tabla de despacho AOT. */
    blocktrace_cov_bounce_disp = 3,
    /* `cpu_dispatch_call_pc` y `cpu_dispatch_call_pc_pushed`: JSR/JSL a un
     * puntero (rutinas de IA, tabla de jumped, sprites). */
    blocktrace_cov_bounce_call = 4,
    blocktrace_cov_kind_count = 5
};

/* ORACULO DE ESCRITURA EN WRAM. El flujo (direccion, valor) de las escrituras
 * del invitado a WRAM, hasheado en ORDEN, se parte en ocho paginas de 16 KiB.
 ** Por que el flujo y no el contenido final: dos motores pueden terminar con la
 * WRAM identica tras escribir cosas distintas en distinto orden, y eso es
 * justo un bug. El contenido no lo ve; el flujo ordenado si.
 *
 * Por que paginas: un hash global que no cuadra no dice nada. Ocho columnas lo
 * localizan al instante, sin volcar 128 KiB a fichero ni reejecutar nada.
 *
 * `off` es el offset FISICO que devuelve `cpu_wram_offset`, que es la
 * autoridad canonica de los alias: $7E:$0000-$FFFF, $7F:$0000-$FFFF y los
 * espejos de $00-$3F/$80-$BF:$0000-$1FFF. El otro motor tiene que normalizar
 * igual, o el hash no cuadra ni por casualidad.
 *
 * La especificacion del byte alimentado, que es la parte que hay que
 * replicar EXACTA en Lua: por cada byte escrito, tres pasos de FNV-1a, con
 * el byte bajo de la direccion, el byte alto y el valor. Un store de 16 bits
 * alimenta dos entradas, no una: el bus de la 65816 es de a byte, y el de
 * Mesen tambien (`SnesCpu::Write` recibe `uint8_t`).
 */
#define BLOCKTRACE_WRAM_PAGES 8

/* Reparto de los ciclos master de UN fotograma en "trabajo" y "sueño".
 *
 * El motor declara que el invitado duerme desde el ultimo PC ejecutado
 * (last_pc) hasta el PC de reanudacion (resume_pc), y por el resto del
 * fotograma solo avanza el reloj del PPU. Esos dos numeros dicen QUE codigo se
 * salta: si el tramo dormido es el spin de espera de vblank, el motor se esta
 * saltando codigo real; si es una rutina de trabajo, ahi esta el defecto.
 *
 * No son un contador del enum de arriba porque NO se suman entre fotogramas:
 * son el ultimo valor visto, no un total. */

#endif /* SNESRECOMP_BLOCKTRACE_H */