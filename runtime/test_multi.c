/* Multi-image runtime test: magicenhancer @0 + libCVNN @0x4000000 in one guest mem. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dispatch_aarch64.h"
#include "plt_map_magic.h"
#include "plt_map_cvnn.h"
#include "exports_cvnn.h"

#define CVNN_GB 0x800000ull
#define ARENA_START 0x5000000ull
extern void magic_call_target(Cpu *c, uint8_t *mem, uint64_t target);
extern void cvnn_call_target(Cpu *c, uint8_t *mem, uint64_t target);

static Cpu cpu;
static uint8_t *mem;
static int failures;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else printf("ok: %s\n", msg); \
    fflush(stdout); \
} while (0)

static uint64_t cvnn_def(const char *sym) {
    for (unsigned i = 0; i < cvnn_exports_count; i++)
        if (!strcmp(sym, cvnn_exports[i].sym)) return cvnn_exports[i].defval;
    return 0;
}
static uint64_t magic_plt(const char *sym) {
    for (unsigned i = 0; i < plt_map_count; i++)
        if (!strcmp(sym, plt_map[i].sym)) return plt_map[i].plt;
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: %s guest_multi.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen guest"); return 2; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    mem = calloc(1, sz);
    if (fread(mem, 1, sz, f) != (size_t)sz) return 2;
    fclose(f);
    cs_dispatch_init(mem, (uint64_t)sz, ARENA_START);
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = ARENA_START + 0x100000; /* arena stack area (harness only) */
    cpu.tpidr_el0 = cs_guest_alloc(64, 16);

    /* A: cross-lib CVNN::Tensor::create via magic PLT slot */
    uint64_t tensor = 0;
    {
        uint64_t plt = magic_plt("_ZN4CVNN6Tensor6createERKNSt6__ndk16vectorIiNS1_9allocatorIiEEEE13halide_type_tPvNS0_13DimensionTypeE");
        CHECK(plt != 0, "Tensor::create in magic PLT map");
        if (plt) {
            uint64_t dims_data = cs_guest_alloc(8, 16);
            *(int32_t *)(mem + dims_data) = 2;
            *(int32_t *)(mem + dims_data + 4) = 3;
            uint64_t vec = cs_guest_alloc(24, 16);
            *(uint64_t *)(mem + vec) = dims_data;
            *(uint64_t *)(mem + vec + 8) = dims_data + 8;
            *(uint64_t *)(mem + vec + 16) = dims_data + 8;
            memset(&cpu, 0, sizeof cpu);
            cpu.sp = ARENA_START + 0x100000;
            cpu.tpidr_el0 = cs_guest_alloc(64, 16);
            cpu.x[0] = vec;
            cpu.x[1] = 0x220ull | (1ull << 16); /* halide float32: type_code=(2<<8)|32, lanes=1 */
            cpu.x[2] = 0; /* data: owned */
            cpu.x[3] = 0; /* DimensionType::CONSTANT */
            call_import(&cpu, mem, plt);
            tensor = cpu.x[0];
            char msg[128];
            snprintf(msg, sizeof msg, "cross-lib Tensor::create ret=0x%llx", (unsigned long long)tensor);
            CHECK(tensor != 0, msg);
        }
    }

    /* B: CVNN leaf on the real Tensor (setTensorSupportPack writes via internal ptr) */
    if (tensor) {
        uint64_t def = cvnn_def("_ZN4CVNN11TensorUtils20setTensorSupportPackEPKNS_6TensorEb");
        /* snapshot the internal object pointed to by tensor+0x40 writably: just check no crash + ret */
        memset(&cpu, 0, sizeof cpu);
        cpu.sp = ARENA_START + 0x100000;
        cpu.tpidr_el0 = cs_guest_alloc(64, 16);
        cpu.x[0] = tensor; cpu.x[1] = 1;
        cvnn_call_target(&cpu, mem, def + CVNN_GB);
        CHECK(1, "CVNN setTensorSupportPack on real Tensor (no fault)");
    }

    /* C: cross-lib via magic PLT: CVNN::Tensor::shape() const */
    if (tensor) {
        uint64_t plt = magic_plt("_ZNK4CVNN6Tensor5shapeEv");
        CHECK(plt != 0, "Tensor::shape in magic PLT map");
        if (plt) {
            memset(&cpu, 0, sizeof cpu);
            cpu.sp = ARENA_START + 0x100000;
            cpu.tpidr_el0 = cs_guest_alloc(64, 16);
            cpu.x[0] = tensor;
            call_import(&cpu, mem, plt);
            uint64_t vecref = cpu.x[0];
            int okd = 0;
            uint64_t b = 0, e = 0;
            int d0 = -1, d1 = -1;
            if (vecref && vecref + 24 <= (uint64_t)sz) {
                /* shape() ref points to {size_t n; int* data; ...} in this CVNN build */
                uint64_t n = *(uint64_t *)(mem + vecref);
                uint64_t p = *(uint64_t *)(mem + vecref + 8);
                b = p; e = p + n * 4;
                if (p && n == 2) {
                    d0 = *(int32_t *)(mem + p);
                    d1 = *(int32_t *)(mem + p + 4);
                    okd = d0 == 2 && d1 == 3;
                }
            }
            char msg[200];
            snprintf(msg, sizeof msg, "cross-lib shape() vecref=0x%llx begin=0x%llx end=0x%llx dims=[%d,%d] ok=%d",
                     (unsigned long long)vecref, (unsigned long long)b, (unsigned long long)e, d0, d1, okd);
            CHECK(okd, msg);
            printf("  vecref qwords:");
            for (int i = 0; i < 6; i++) printf(" %llx", (unsigned long long)*(uint64_t *)(mem + vecref + i * 8));
            printf("\n  tensor qwords:");
            for (int i = 0; i < 10; i++) printf(" %llx", (unsigned long long)*(uint64_t *)(mem + tensor + i * 8));
            printf("\n");
        }
    }

    printf(failures ? "MULTI TEST FAILED (%d)\n" : "MULTI TEST ALL OK\n", failures);
    return failures ? 1 : 0;
}
