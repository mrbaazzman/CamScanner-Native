#ifndef CAMSCANNER_DISPATCH_AARCH64_H
#define CAMSCANNER_DISPATCH_AARCH64_H

#include <stdint.h>
#include "cpu_aarch64.h"

/* Guest runtime state: one flat guest memory (image at 0, arena after image). */
extern Cpu *cs_cpu;
extern uint8_t *cs_mem;
extern uint64_t cs_arena_start; /* guest offset of malloc arena */
extern uint64_t cs_arena_size;

/* Initialize dispatch over an already-loaded, relocated guest image.
 * mem_size is the total buffer size (image + arena). */
void cs_dispatch_init(uint8_t *mem, uint64_t mem_size, uint64_t arena_start);

/* Guest-arena allocator (returned pointers are guest offsets into cs_mem). */
uint64_t cs_guest_alloc(uint64_t size, uint64_t align);
void cs_guest_free(uint64_t ptr);

/* Register a host pixel buffer as a fake Android Bitmap.
 * Returns a guest token address. lockPixels hands guest code a guest copy;
 * cs_bitmap_copyback() copies it back after the guest call. */
uint64_t cs_register_bitmap(const uint8_t *pixels, uint32_t w, uint32_t h,
                            uint32_t stride, int32_t format);
void cs_bitmap_copyback(uint64_t token, uint8_t *out_pixels);

/* Provided by generated closure code (one lib per binary): */
void call_target(Cpu *c, uint8_t *mem, uint64_t target);

/* Provided by dispatch_aarch64.c: */
extern uint64_t guest_mem_size;
void guest_fault(uint64_t addr, int write);
void call_import(Cpu *c, uint8_t *mem, uint64_t plt);

#endif
