#ifndef CAMSCANNER_STD_SHIM_H
#define CAMSCANNER_STD_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include "cpu_aarch64.h"

/* libc++/libstdc++ ABI stubs. Returns 1 if handled, 0 otherwise.
 * C++ exception unwinding across the recompiled boundary is NOT supported:
 * __cxa_throw aborts. */
int std_shim_handle(Cpu *c, const char *sym);

/* Shared helpers (also used by cv_shim.c) */
void cs_read_ndk_string(uint64_t a, char *buf, size_t bufsz, size_t *out_len);
void cs_write_ndk_string(uint64_t a, const char *s, size_t len);

#endif
