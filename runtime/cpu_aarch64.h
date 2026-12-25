#ifndef CAMSCANNER_CPU_AARCH64_H
#define CAMSCANNER_CPU_AARCH64_H

#include <stdint.h>
#include <string.h>

/*
 * Guest CPU state for translated AArch64 code (draft, phase 1).
 * Reg names observed in Ghidra AArch64 P-code for libmagicenhancer.so:
 *   x0..x30 (w0..w30 = low-32 views, write zero-extends), sp, pc,
 *   q0..q31 (s/d/b views), NZCV helpers NG/ZR/CY/OV + tmpNG/tmpZR/tmpCY/tmpOV.
 * Emitter maps wN reads/writes onto x[N] with masking; unknown reg varnodes
 * (tmp_ldXn etc.) become per-function temps sized from the varnode.
 */
typedef struct Cpu {
    uint64_t x[31]; /* x0..x30; x29=fp, x30=lr by convention */
    uint64_t sp;
    uint64_t pc;

    unsigned __int128 v[32]; /* q0..q31 */

    uint32_t fpsr;
    uint32_t fpcr;

    uint64_t CY, OV, NG, ZR, TB;
    uint64_t tmpCY, tmpOV, tmpNG, tmpZR;

    /* SLEIGH scratch regs observed in dumps: TMPD/TMPS/TMPQ, tmp_ldXn (atomics). */
    uint64_t TMPD1, TMPD2, TMPD3, TMPD4, TMPD5, TMPD6, TMPS1, TMPS2, TMPS3, TMPS4, TMPS5, TMPS6, tmp_ldXn, tmp_stXn;
    unsigned __int128 TMPQ1, TMPQ2, TMPQ3, TMPQ4, TMPQ5, TMPQ6;
    uint32_t exc; /* exclusive monitor state (ExclusiveMonitorPass/Status) */

    /* Unnamed SLEIGH reg varnodes reg16388..reg21496 (498 distinct in
     * libmagicenhancer): index = offset - 16384, range-checked by emitter. */
    uint64_t ureg[16384];

    uint64_t tpidr_el0; /* guest TLS base (read by function prologues) */
} Cpu;

static inline uint32_t cpu_get_w(const Cpu *c, int n) { return (uint32_t)c->x[n]; }
static inline void cpu_set_w(Cpu *c, int n, uint32_t v) { c->x[n] = v; }
static inline uint64_t cpu_get_d(const Cpu *c, int n) {
    uint64_t v; memcpy(&v, &c->v[n], sizeof v); return v;
}
static inline void cpu_set_d(Cpu *c, int n, uint64_t v) { memcpy(&c->v[n], &v, sizeof v); }
static inline uint32_t cpu_get_s(const Cpu *c, int n) {
    uint32_t v; memcpy(&v, &c->v[n], sizeof v); return v;
}
static inline void cpu_set_s(Cpu *c, int n, uint32_t v) { memcpy(&c->v[n], &v, sizeof v); }
static inline unsigned __int128 cpu_get_q(const Cpu *c, int n) { return c->v[n]; }
static inline void cpu_set_q(Cpu *c, int n, unsigned __int128 v) { c->v[n] = v; }
static inline uint16_t cpu_get_h(const Cpu *c, int n) {
    uint16_t v; memcpy(&v, &c->v[n], sizeof v); return v;
}
static inline void cpu_set_h(Cpu *c, int n, uint16_t v) { memcpy(&c->v[n], &v, sizeof v); }
static inline uint8_t cpu_get_b(const Cpu *c, int n) {
    uint8_t v; memcpy(&v, &c->v[n], sizeof v); return v;
}
static inline void cpu_set_b(Cpu *c, int n, uint8_t v) { memcpy(&c->v[n], &v, sizeof v); }

#endif
