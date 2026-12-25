/* cs_api: minimal C ABI over the multi-image recompiled runtime for the
 * CamScannerPC GUI (ctypes). Build (from CamScanner-Native/):
 *   gcc -O2 -shared -DCS_MULTI_LIB -I runtime runtime/cv_shim.c \
 *       runtime/std_shim.c runtime/dispatch_aarch64.c runtime/cs_api.c \
 *       build/magic_all.o build/cvnn_all.o build/mnn_all.o \
 *       build/ncnn_all.o build/ocv_all.o -o build/cs_api.dll -lm */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cs_api.h"
#include "dispatch_aarch64.h"

#define ARENA_START 0x5000000ull
#define EXTRA_ARENA 0x18000000ull /* 384MB for model activation buffers */

extern void magic_call_target(Cpu *c, uint8_t *mem, uint64_t target);

static Cpu cpu;
static uint8_t *mem_base;
static uint64_t mem_size_total;
static uint64_t env_ptr;
static long long session_id;
static int initialized;

static void reset_cpu(void) {
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = mem_size_total - 0x10000;
    cpu.tpidr_el0 = cs_guest_alloc(64, 16);
}

int cs_init(const char *guest_bin_path) {
    if (initialized) return 0;
    FILE *f = fopen(guest_bin_path, "rb");
    if (!f) { fprintf(stderr, "[cs_api] cannot open %s\n", guest_bin_path); return -1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    mem_size_total = (uint64_t)sz + EXTRA_ARENA;
    mem_base = (uint8_t *)calloc(1, (size_t)mem_size_total);
    if (!mem_base) { fclose(f); return -1; }
    if (fread(mem_base, 1, sz, f) != (size_t)sz) { fclose(f); return -1; }
    fclose(f);
    cs_dispatch_init(mem_base, mem_size_total, ARENA_START);
    env_ptr = cs_guest_alloc(64, 16);
    memset(mem_base + env_ptr, 0, 64);

    reset_cpu();
    cpu.x[0] = env_ptr; cpu.x[1] = 0; cpu.x[2] = 0; /* initDeshadowModelNew(env,this,sessionId=0) */
    magic_call_target(&cpu, mem_base, 0x14b88ull);
    session_id = (long long)(int32_t)(uint32_t)cpu.x[0];
    initialized = 1;
    return (int)session_id;
}

int cs_deshadow_bgr(const unsigned char *bgr, int w, int h, unsigned char *out_bgr) {
    if (!initialized) return -100;
    uint64_t data = cs_guest_alloc((uint64_t)w * h * 3, 16);
    memcpy(mem_base + data, bgr, (size_t)w * h * 3);
    uint64_t imgptr = cs_guest_alloc(24, 16);
    memset(mem_base + imgptr, 0, 24);
    *(uint64_t *)(mem_base + imgptr) = data;
    *(int32_t *)(mem_base + imgptr + 8) = w;
    *(int32_t *)(mem_base + imgptr + 12) = h;
    *(int32_t *)(mem_base + imgptr + 16) = 0; /* COLOR_FORMAT_BGR */
    *(int32_t *)(mem_base + imgptr + 20) = w * 3;

    reset_cpu();
    cpu.x[0] = env_ptr; cpu.x[1] = 0; cpu.x[2] = imgptr;
    cpu.x[3] = 1; /* EnhanceMode deshadow */
    cpu.x[4] = (uint64_t)(uint32_t)session_id;
    magic_call_target(&cpu, mem_base, 0x157b8ull);
    int ret = (int)(int32_t)(uint32_t)cpu.x[0];
    if (ret == 0) memcpy(out_bgr, mem_base + data, (size_t)w * h * 3);
    return ret;
}

void cs_shutdown(void) {
    free(mem_base);
    mem_base = NULL;
    initialized = 0;
}
