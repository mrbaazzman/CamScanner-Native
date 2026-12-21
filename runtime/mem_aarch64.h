#ifndef CAMSCANNER_MEM_AARCH64_H
#define CAMSCANNER_MEM_AARCH64_H

#include <stdint.h>
#include <string.h>

/* Guest memory access for AArch64 recompiled code (adapted from Asphalt mem.h):
 * 64-bit guest addresses into a flat guest image buffer, memcpy-only accesses. */
extern uint64_t guest_mem_size;
void guest_fault(uint64_t addr, int write);

static inline int guest_ok(uint64_t a, uint64_t n) {
    return __builtin_expect(a <= guest_mem_size - n, 1);
}
#define LDN(name, type, n) \
    static inline type name(const uint8_t *m, uint64_t a) { \
        type v; if (!guest_ok(a, n)) { guest_fault(a, 0); return 0; } \
        memcpy(&v, m + a, n); return v; }
LDN(ld1, uint8_t, 1)
LDN(ld2, uint16_t, 2)
LDN(ld4, uint32_t, 4)
LDN(ld8, uint64_t, 8)
static inline unsigned __int128 ld16(const uint8_t *m, uint64_t a) {
    unsigned __int128 v;
    if (!guest_ok(a, 16)) { guest_fault(a, 0); return 0; }
    memcpy(&v, m + a, 16); return v;
}
#define STN(name, type, n) \
    static inline void name(uint8_t *m, uint64_t a, type v) { \
        if (!guest_ok(a, n)) { guest_fault(a, 1); return; } \
        memcpy(m + a, &v, n); }
STN(st1, uint8_t, 1)
STN(st2, uint16_t, 2)
STN(st4, uint32_t, 4)
STN(st8, uint64_t, 8)
static inline void st16(uint8_t *m, uint64_t a, unsigned __int128 v) {
    if (!guest_ok(a, 16)) { guest_fault(a, 1); return; }
    memcpy(m + a, &v, 16);
}
/* Odd-size accesses (SLEIGH 3/5/6/7-byte views from unaligned loads). */
static inline uint64_t ld_n(const uint8_t *m, uint64_t a, uint32_t n) {
    uint64_t v = 0;
    if (!guest_ok(a, n)) { guest_fault(a, 0); return 0; }
    memcpy(&v, m + a, n); return v;
}
static inline void st_n(uint8_t *m, uint64_t a, uint64_t v, uint32_t n) {
    if (!guest_ok(a, n)) { guest_fault(a, 1); return; }
    memcpy(m + a, &v, n);
}

#endif
