/* cv:: shim test: drive guest cv functions through their real PLT addresses
 * (libmagicenhancer map) via dispatch call_import. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dispatch_aarch64.h"
#include "plt_map_magic.h"

typedef struct {
    int32_t flags, dims, rows, cols;
    uint64_t data, datastart, dataend, datalimit, allocator, u, size_p, step_p;
    uint64_t step_buf[2];
} TMat;

static Cpu cpu;
static uint8_t *mem;
static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else printf("ok: %s\n", msg); \
} while (0)

static uint64_t plt_of(const char *sym) {
    for (unsigned i = 0; i < plt_map_count; i++)
        if (!strcmp(plt_map[i].sym, sym)) return plt_map[i].plt;
    fprintf(stderr, "symbol not in plt map: %s\n", sym);
    abort();
}
static int es_of(int type) {
    static const int t[8] = {1,1,2,2,4,4,8,2};
    return t[type & 7] * (((type >> 3) & 511) + 1);
}
static uint64_t make_mat(int rows, int cols, int type, const void *pixels) {
    uint64_t hdr = cs_guest_alloc(96, 16);
    memset(mem + hdr, 0, 96);
    int es = es_of(type);
    uint64_t total = (uint64_t)rows * cols * es;
    uint64_t data = total ? cs_guest_alloc(total, 64) : 0;
    if (pixels && total) memcpy(mem + data, pixels, (size_t)total);
    TMat *m = (TMat *)(mem + hdr);
    m->flags = (int32_t)(0x42FF0000u | (uint32_t)(type & 0xFFF) | (1 << 14));
    m->dims = 2; m->rows = rows; m->cols = cols;
    m->data = data; m->datastart = data; m->dataend = data + total; m->datalimit = data + total;
    m->size_p = hdr + 8; m->step_p = hdr + 80;
    m->step_buf[0] = (uint64_t)cols * es; m->step_buf[1] = es;
    return hdr;
}
static uint64_t wrap(uint64_t mat) {
    uint64_t w = cs_guest_alloc(24, 16);
    memset(mem + w, 0, 24);
    *(int32_t *)(mem + w) = 1 << 16; /* MAT kind */
    *(uint64_t *)(mem + w + 8) = mat;
    return w;
}
static void set_dreg(Cpu *c, int i, double d) { uint64_t u; memcpy(&u, &d, 8); cpu_set_d(c, i, u); }

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s guest.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen guest"); return 2; }
    fseek(f, 0, SEEK_END);
    long img = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint64_t mem_size = (uint64_t)img + 0x200000;
    mem = calloc(1, mem_size);
    if (fread(mem, 1, img, f) != (size_t)img) return 2;
    fclose(f);
    cs_dispatch_init(mem, mem_size, (uint64_t)img);
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = mem_size - 0x1000;
    cpu.tpidr_el0 = (uint64_t)img + 0x8000;

    /* 1. Mat::zeros(3,3,CV_8UC1) -> MatExpr */
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = 3; cpu.x[1] = 3; cpu.x[2] = 0;
    call_import(&cpu, mem, plt_of("_ZN2cv3Mat5zerosEiii"));
    uint64_t zhdr = cpu.x[0]; /* MatExpr returned in x0 holds Mat* directly */
    TMat *zm = (TMat *)(mem + zhdr);
    CHECK(zm->rows == 3 && zm->cols == 3 && zm->data != 0 && (zm->flags & 0xFFF) == 0,
          "Mat::zeros header (3x3 CV_8UC1)");
    int zsum = 0; for (int i = 0; i < 9; i++) zsum += mem[zm->data + i];
    CHECK(zsum == 0, "Mat::zeros data zeroed");

    /* 2. GaussianBlur 3x3 sigma=0 (default kernel) on gradient 0..8 */
    uint8_t grad[9] = {0,1,2,3,4,5,6,7,8};
    uint64_t src = make_mat(3, 3, 0, grad);
    uint64_t dst = make_mat(3, 3, 0, NULL);
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(src); cpu.x[1] = wrap(dst);
    cpu.x[2] = 3; cpu.x[3] = 3;
    set_dreg(&cpu, 0, 0); set_dreg(&cpu, 1, 0);
    cpu.x[4] = 4; /* BORDER_REFLECT_101 */
    call_import(&cpu, mem, plt_of("_ZN2cv12GaussianBlurERKNS_11_InputArrayERKNS_12_OutputArrayENS_5Size_IiEEddi"));
    {
        double k[3], sum = 0;
        for (int i = 0; i < 3; i++) { double xx = i - 1; k[i] = exp(-xx*xx/(2*0.8*0.8)); sum += k[i]; }
        for (int i = 0; i < 3; i++) k[i] /= sum;
        /* center with reflect101 on 3x3 gradient: separable weights */
        double exp_center = 0;
        const int idx[3] = {0,1,2};
        for (int j = 0; j < 3; j++)
            for (int i = 0; i < 3; i++)
                exp_center += k[j] * k[i] * grad[idx[j]*3 + idx[i]];
        TMat *dm = (TMat *)(mem + dst);
        double got = mem[dm->data + dm->step_buf[0] + dm->step_buf[1]];
        char msg[128];
        snprintf(msg, sizeof msg, "GaussianBlur center (got %.3f exp %.3f)", got, exp_center);
        CHECK(fabs(got - exp_center) < 1.0, msg);
    }

    /* 3. cvtColor BGR2GRAY (code 6): (B,G,R)=(10,20,30) -> (1868*10+9617*20+4899*30+8192)>>14 = 22 */
    uint8_t bgr[6] = {10,20,30, 200,100,50};
    uint64_t csrc = make_mat(1, 2, 16, bgr); /* CV_8UC3 = 0 | (2<<3) = 16 */
    uint64_t cdst = make_mat(1, 2, 0, NULL);
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(csrc); cpu.x[1] = wrap(cdst); cpu.x[2] = 6; cpu.x[3] = 0;
    call_import(&cpu, mem, plt_of("_ZN2cv8cvtColorERKNS_11_InputArrayERKNS_12_OutputArrayEii"));
    {
        TMat *dm = (TMat *)(mem + cdst);
        int g0 = mem[dm->data], g1 = mem[dm->data + 1];
        char msg[128];
        snprintf(msg, sizeof msg, "cvtColor BGR2GRAY (got %d,%d exp 22,96)", g0, g1);
        CHECK(g0 == 22 && g1 == 96, msg);
    }

    /* 4. integral 2x2 [[1,2],[3,4]] -> 3x3 CV_32F */
    uint8_t small[4] = {1,2,3,4};
    uint64_t isrc = make_mat(2, 2, 0, small);
    uint64_t idst = cs_guest_alloc(96, 16); memset(mem + idst, 0, 96);
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(isrc); cpu.x[1] = wrap(idst); cpu.x[2] = (uint64_t)-1;
    call_import(&cpu, mem, plt_of("_ZN2cv8integralERKNS_11_InputArrayERKNS_12_OutputArrayEi"));
    {
        TMat *dm = (TMat *)(mem + idst);
        float total = *(float *)(mem + dm->data + 2 * dm->step_buf[0] + 2 * dm->step_buf[1]);
        float e1 = *(float *)(mem + dm->data + 1 * dm->step_buf[0] + 2 * dm->step_buf[1]);
        char msg[128];
        snprintf(msg, sizeof msg, "integral total=%.0f (exp 10) row0=%.0f (exp 3)", total, e1);
        CHECK(total == 10.0f && e1 == 3.0f, msg);
    }

    /* 5. getStructuringElement MORPH_RECT 3x3 -> all ones; erode impulse -> zeros */
    uint64_t khdr = cs_guest_alloc(96, 16); memset(mem + khdr, 0, 96);
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = 0; cpu.x[1] = 3; cpu.x[2] = 3;
    cpu.x[3] = 0xffffffffffffffffull; cpu.x[4] = 0;
    cpu.x[8] = khdr;
    call_import(&cpu, mem, plt_of("_ZN2cv21getStructuringElementEiNS_5Size_IiEENS_6Point_IiEE"));
    {
        TMat *km = (TMat *)(mem + khdr);
        int ksum = 0; for (int i = 0; i < 9; i++) ksum += mem[km->data + i];
        CHECK(km->rows == 3 && km->cols == 3 && ksum == 9, "getStructuringElement rect 3x3 all-ones");
    }
    uint8_t impulse[9] = {0,0,0,0,255,0,0,0,0};
    uint64_t esrc = make_mat(3, 3, 0, impulse);
    uint64_t edst = make_mat(3, 3, 0, NULL);
    uint64_t bval = cs_guest_alloc(32, 16);
    for (int i = 0; i < 4; i++) { double d = 1.7976931348623157e308; memcpy(mem + bval + i * 8, &d, 8); }
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(esrc); cpu.x[1] = wrap(edst); cpu.x[2] = wrap(khdr);
    cpu.x[3] = 0xffffffffffffffffull; /* anchor (-1,-1) packed */
    cpu.x[4] = 1; cpu.x[5] = 0; cpu.x[6] = bval;
    call_import(&cpu, mem, plt_of("_ZN2cv5erodeERKNS_11_InputArrayERKNS_12_OutputArrayES2_NS_6Point_IiEEiiRKNS_7Scalar_IdEE"));
    {
        TMat *dm = (TMat *)(mem + edst);
        int sum = 0; for (int i = 0; i < 9; i++) sum += mem[dm->data + (size_t)(i / 3) * dm->step_buf[0] + (i % 3) * dm->step_buf[1]];
        CHECK(sum == 0, "erode impulse -> all zero");
    }

    /* 6. boundingRect of 32FC2 points */
    float pts[6] = {1,2, 5,3, 2,9};
    uint64_t psrc = make_mat(3, 1, 5 | (1 << 3), pts); /* CV_32FC2 = 5|8=13 */
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(psrc);
    call_import(&cpu, mem, plt_of("_ZN2cv12boundingRectERKNS_11_InputArrayE"));
    {
        int rx = (int32_t)(uint32_t)cpu.x[0], ry = (int32_t)(uint32_t)(cpu.x[0] >> 32);
        int rw = (int32_t)(uint32_t)cpu.x[1], rh = (int32_t)(uint32_t)(cpu.x[1] >> 32);
        char msg[128];
        snprintf(msg, sizeof msg, "boundingRect (%d,%d,%d,%d) exp (1,2,4,7)", rx, ry, rw, rh);
        CHECK(rx == 1 && ry == 2 && rw == 4 && rh == 7, msg);
    }

    printf(failures ? "CV SHIM TEST FAILED (%d)\n" : "CV SHIM TEST ALL OK\n", failures);
    return failures ? 1 : 0;
}
