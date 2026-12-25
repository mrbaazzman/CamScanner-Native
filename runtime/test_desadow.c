/* End-to-end deshadow test through the real JNI roots of libmagicenhancer,
 * with libCVNN + libMNN (+libncnn) recompiled as additional guest images.
 *
 *   Java_..._initDeshadowModelNew(env, this, sessionId)   @ magic 0x14b88
 *   Java_..._deshadowImagePtrNew(env, this, ImgPtr*, mode, sessionId) @ magic 0x157b8
 * ImgPtr layout: {void* data@0; int cols@8; int rows@12; int format@16 (0=BGR); int step@20}
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dispatch_aarch64.h"

#define ARENA_START 0x5000000ull
extern void magic_call_target(Cpu *c, uint8_t *mem, uint64_t target);

static Cpu cpu;
static uint8_t *mem;
static uint64_t mem_size;

static void reset_cpu(void) {
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = mem_size - 0x10000;
    cpu.tpidr_el0 = cs_guest_alloc(64, 16);
}

static void write_ppm(const char *path, const uint8_t *rgb, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb, 1, (size_t)w * h * 3, f);
    fclose(f);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s guest_multi.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen guest"); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    mem_size = (uint64_t)sz + 0x18000000ull; /* +384MB arena for model activations */
    mem = calloc(1, mem_size);
    if (fread(mem, 1, sz, f) != (size_t)sz) return 2;
    fclose(f);
    cs_dispatch_init(mem, mem_size, ARENA_START);

    uint64_t env = cs_guest_alloc(64, 16);
    memset(mem + env, 0, 64);

    /* init models */
    reset_cpu();
    cpu.x[0] = env; cpu.x[1] = 0; cpu.x[2] = 0; /* sessionId param (w2) */
    printf("[desadow] calling initDeshadowModelNew...\n");
    magic_call_target(&cpu, mem, 0x14b88ull);
    long long init_ret = (long long)(int64_t)cpu.x[0];
    printf("[desadow] initDeshadowModelNew ret=%lld (w0=%lld)\n", init_ret, (long long)(int32_t)(uint32_t)cpu.x[0]);

    /* build shadowed test image 64x64 BGR: left 70, right 190 */
    const int W = 64, H = 64;
    uint64_t data = cs_guest_alloc((uint64_t)W * H * 3, 16);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t v = x < W / 2 ? 70 : 190;
            uint8_t *p = mem + data + ((size_t)y * W + x) * 3;
            p[0] = v; p[1] = v; p[2] = v;
        }
    uint8_t before[64 * 64 * 3];
    memcpy(before, mem + data, sizeof before);
    write_ppm("build/deshadow_before.ppm", before, W, H);

    uint64_t imgptr = cs_guest_alloc(24, 16);
    memset(mem + imgptr, 0, 24);
    *(uint64_t *)(mem + imgptr) = data;
    *(int32_t *)(mem + imgptr + 8) = W;
    *(int32_t *)(mem + imgptr + 12) = H;
    *(int32_t *)(mem + imgptr + 16) = 0; /* COLOR_FORMAT_BGR */
    *(int32_t *)(mem + imgptr + 20) = W * 3;

    reset_cpu();
    cpu.x[0] = env; cpu.x[1] = 0; cpu.x[2] = imgptr;
    cpu.x[3] = 1; /* param4 EnhanceMode: 1 = deshadow (scanet::enhance checks ==1) */
    cpu.x[4] = (uint64_t)(uint32_t)init_ret; /* param5 sessionId */
    printf("[desadow] calling deshadowImagePtrNew (session=%lld)...\n", (long long)(int32_t)(uint32_t)init_ret);
    magic_call_target(&cpu, mem, 0x157b8ull);
    long long ret = (long long)(int32_t)(uint32_t)cpu.x[0];
    printf("[desadow] deshadowImagePtrNew ret=%lld\n", ret);

    double lsum = 0, rsum = 0;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            double v = mem[data + ((size_t)y * W + x) * 3];
            if (x < W / 2) lsum += v; else rsum += v;
        }
    double lm = lsum / (H * W / 2), rm = rsum / (H * W / 2);
    printf("[desadow] after: left mean=%.1f right mean=%.1f diff=%.1f (before diff=120)\n", lm, rm, fabs(rm - lm));
    write_ppm("build/deshadow_after.ppm", mem + data, W, H);
    printf(ret == 0 ? "DESADOW OK\n" : "DESADOW RETURNED %lld\n", ret);
    return ret == 0 ? 0 : 1;
}
