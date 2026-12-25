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
    uint64_t ksz = cs_guest_alloc(8, 16);
    *(int32_t *)(mem + ksz) = 3; *(int32_t *)(mem + ksz + 4) = 3;
    cpu.x[2] = ksz; /* Size by pointer (non-trivial type) */
    set_dreg(&cpu, 0, 0); set_dreg(&cpu, 1, 0);
    cpu.x[3] = 4; /* BORDER_REFLECT_101 */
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
    uint64_t ksz2 = cs_guest_alloc(8, 16);
    *(int32_t *)(mem + ksz2) = 3; *(int32_t *)(mem + ksz2 + 4) = 3;
    uint64_t anch = cs_guest_alloc(8, 16);
    *(int32_t *)(mem + anch) = -1; *(int32_t *)(mem + anch + 4) = -1;
    cpu.x[0] = 0; cpu.x[1] = ksz2; cpu.x[2] = anch;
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
        char emsg[128];
        snprintf(emsg, sizeof emsg, "erode impulse -> all zero (sum=%d, center=%d)", sum,
                 mem[dm->data + dm->step_buf[0] + dm->step_buf[1]]);
        CHECK(sum == 0, emsg);
    }

    /* 6. boundingRect of 32FC2 points */
    float pts[6] = {1,2, 5,3, 2,9};
    uint64_t psrc = make_mat(3, 1, 5 | (1 << 3), pts); /* CV_32FC2 = 5|8=13 */
    uint64_t rectbuf = cs_guest_alloc(16, 16);
    memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
    cpu.x[0] = wrap(psrc);
    cpu.x[8] = rectbuf; /* Rect sret */
    call_import(&cpu, mem, plt_of("_ZN2cv12boundingRectERKNS_11_InputArrayE"));
    {
        int rx = *(int32_t *)(mem + rectbuf), ry = *(int32_t *)(mem + rectbuf + 4);
        int rw = *(int32_t *)(mem + rectbuf + 8), rh = *(int32_t *)(mem + rectbuf + 12);
        char msg[128];
        snprintf(msg, sizeof msg, "boundingRect (%d,%d,%d,%d) exp (1,2,4,7)", rx, ry, rw, rh);
        CHECK(rx == 1 && ry == 2 && rw == 4 && rh == 7, msg);
    }

    /* 7. findContours RETR_EXTERNAL+SIMPLE on filled rect */
    {
        uint8_t imgpx[25] = {0};
        for (int y = 1; y <= 3; y++) for (int x = 1; x <= 3; x++) imgpx[y*5+x] = 255;
        uint64_t im = make_mat(5, 5, 0, imgpx);
        uint64_t vecobj = cs_guest_alloc(24, 16); memset(mem + vecobj, 0, 24);
        uint64_t cwrap = cs_guest_alloc(24, 16); memset(mem + cwrap, 0, 24);
        *(int32_t *)(mem + cwrap) = 5 << 16; *(uint64_t *)(mem + cwrap + 8) = vecobj;
        uint64_t hier = cs_guest_alloc(96, 16); memset(mem + hier, 0, 96);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = wrap(im); cpu.x[1] = cwrap; cpu.x[2] = wrap(hier);
        cpu.x[3] = 0; cpu.x[4] = 2; cpu.x[5] = 0;
        call_import(&cpu, mem, plt_of("_ZN2cv12findContoursERKNS_17_InputOutputArrayERKNS_12_OutputArrayEiiNS_6Point_IiEE"));
        uint64_t b = *(uint64_t *)(mem + vecobj), e = *(uint64_t *)(mem + vecobj + 8);
        int nc = (int)((e - b) / 24);
        int okc = 0;
        if (nc == 1) {
            uint64_t ib = *(uint64_t *)(mem + b), ie = *(uint64_t *)(mem + b + 8);
            int np = (int)((ie - ib) / 8);
            if (np == 4) {
                int corners[4][2] = {{1,1},{3,1},{3,3},{1,3}};
                int found[4] = {0,0,0,0};
                for (int i = 0; i < np; i++) {
                    int px = *(int32_t *)(mem + ib + i * 8), py = *(int32_t *)(mem + ib + i * 8 + 4);
                    for (int k = 0; k < 4; k++) if (px == corners[k][0] && py == corners[k][1]) found[k] = 1;
                }
                okc = found[0] && found[1] && found[2] && found[3];
            }
        }
        char msg[128];
        snprintf(msg, sizeof msg, "findContours EXTERNAL/SIMPLE rect (count=%d)", nc);
        CHECK(okc, msg);
    }

    /* 8. findContours RETR_TREE donut: outer + hole hierarchy */
    {
        uint8_t imgpx[49] = {0};
        for (int y = 1; y <= 5; y++)
            for (int x = 1; x <= 5; x++)
                if (!(x >= 2 && x <= 4 && y >= 2 && y <= 4)) imgpx[y*7+x] = 255;
        uint64_t im = make_mat(7, 7, 0, imgpx);
        uint64_t vecobj = cs_guest_alloc(24, 16); memset(mem + vecobj, 0, 24);
        uint64_t cwrap = cs_guest_alloc(24, 16); memset(mem + cwrap, 0, 24);
        *(int32_t *)(mem + cwrap) = 5 << 16; *(uint64_t *)(mem + cwrap + 8) = vecobj;
        uint64_t hier = cs_guest_alloc(96, 16); memset(mem + hier, 0, 96);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = wrap(im); cpu.x[1] = cwrap; cpu.x[2] = wrap(hier);
        cpu.x[3] = 4; cpu.x[4] = 1; cpu.x[5] = 0;
        call_import(&cpu, mem, plt_of("_ZN2cv12findContoursERKNS_17_InputOutputArrayERKNS_12_OutputArrayEiiNS_6Point_IiEE"));
        uint64_t b = *(uint64_t *)(mem + vecobj), e = *(uint64_t *)(mem + vecobj + 8);
        int nc = (int)((e - b) / 24);
        TMat *hm = (TMat *)(mem + hier);
        int okh = 0;
        if (nc == 2 && hm->rows == 2 && hm->cols == 4) {
            int32_t *h = (int32_t *)(mem + hm->data);
            /* row0: next,prev,child,parent ; expect child=1 parent=-1 / parent=0 */
            okh = h[2] == 1 && h[3] == -1 && h[4 + 3] == 0 && h[4 + 2] == -1;
            if (!okh) {
                char msg[160];
                snprintf(msg, sizeof msg, "hierarchy rows: [%d %d %d %d] [%d %d %d %d]",
                         h[0],h[1],h[2],h[3],h[4],h[5],h[6],h[7]);
                printf("  %s\n", msg);
            }
        }
        char msg[128];
        snprintf(msg, sizeof msg, "findContours TREE donut (count=%d)", nc);
        CHECK(nc == 2 && okh, msg);
    }

    /* 9. floodFill with mask */
    {
        uint8_t imgpx[25];
        for (int y = 0; y < 5; y++)
            for (int x = 0; x < 5; x++)
                imgpx[y*5+x] = (x == 0 || y == 0 || x == 4 || y == 4) ? 20 : 10;
        uint64_t im = make_mat(5, 5, 0, imgpx);
        uint64_t mask = make_mat(7, 7, 0, NULL);
        memset(mem + ((TMat *)(mem + mask))->data, 0, 49);
        uint64_t rect = cs_guest_alloc(16, 16);
        uint64_t newval = cs_guest_alloc(32, 16), lo = cs_guest_alloc(32, 16), up = cs_guest_alloc(32, 16);
        double nv = 99, z = 0;
        memcpy(mem + newval, &nv, 8); memcpy(mem + newval + 8, &z, 8); memcpy(mem + newval + 16, &z, 8); memcpy(mem + newval + 24, &z, 8);
        memset(mem + lo, 0, 32); memset(mem + up, 0, 32);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = wrap(im); cpu.x[1] = wrap(mask);
        cpu.x[2] = 2 | ((uint64_t)2 << 32);
        cpu.x[3] = newval; cpu.x[4] = rect; cpu.x[5] = lo; cpu.x[6] = up; cpu.x[7] = 4;
        call_import(&cpu, mem, plt_of("_ZN2cv9floodFillERKNS_17_InputOutputArrayES2_NS_6Point_IiEENS_7Scalar_IdEEPNS_5Rect_IiEES6_S6_i"));
        TMat *im2 = (TMat *)(mem + im), *mm = (TMat *)(mem + mask);
        int center = mem[im2->data + 2 * im2->step_buf[0] + 2 * im2->step_buf[1]];
        int border = mem[im2->data];
        int mval = mem[mm->data + 3 * mm->step_buf[0] + 3 * mm->step_buf[1]];
        int rx = *(int32_t *)(mem + rect), ry = *(int32_t *)(mem + rect + 4);
        int rw = *(int32_t *)(mem + rect + 8), rh = *(int32_t *)(mem + rect + 12);
        char msg[160];
        snprintf(msg, sizeof msg, "floodFill count=%lld rect=(%d,%d,%d,%d) center=%d border=%d mask=%d",
                 (long long)cpu.x[0], rx, ry, rw, rh, center, border, mval);
        CHECK(cpu.x[0] == 9 && rx == 1 && ry == 1 && rw == 3 && rh == 3 && center == 99 && border == 20 && mval == 255, msg);
    }

    /* 10. inpaint masked center */
    {
        uint8_t srcpx[9] = {0,1,2,3,9,5,6,7,8};
        uint8_t mpx[9] = {0,0,0,0,255,0,0,0,0};
        uint64_t im = make_mat(3, 3, 0, srcpx);
        uint64_t mk = make_mat(3, 3, 0, mpx);
        uint64_t dst = cs_guest_alloc(96, 16); memset(mem + dst, 0, 96);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = wrap(im); cpu.x[1] = wrap(mk); cpu.x[2] = wrap(dst);
        { double r = 3; uint64_t u; memcpy(&u, &r, 8); cpu_set_d(&cpu, 0, u); }
        cpu.x[3] = 0;
        call_import(&cpu, mem, plt_of("_ZN2cv7inpaintERKNS_11_InputArrayES2_RKNS_12_OutputArrayEdi"));
        TMat *dm = (TMat *)(mem + dst);
        int center = mem[dm->data + dm->step_buf[0] + dm->step_buf[1]];
        char msg[96];
        snprintf(msg, sizeof msg, "inpaint center=%d exp 4", center);
        CHECK(center == 4, msg);
    }

    /* 11. SVD of [[3,0],[0,2],[0,0]] */
    {
        double avals[6] = {3,0, 0,2, 0,0};
        uint64_t am = make_mat(3, 2, 6, avals); /* CV_64FC1 */
        uint64_t wh = cs_guest_alloc(96, 16), uh = cs_guest_alloc(96, 16), vh = cs_guest_alloc(96, 16);
        memset(mem + wh, 0, 96); memset(mem + uh, 0, 96); memset(mem + vh, 0, 96);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = wrap(am); cpu.x[1] = wrap(wh); cpu.x[2] = wrap(uh); cpu.x[3] = wrap(vh); cpu.x[4] = 0;
        call_import(&cpu, mem, plt_of("_ZN2cv3SVD7computeERKNS_11_InputArrayERKNS_12_OutputArrayES6_S6_i"));
        TMat *wm = (TMat *)(mem + wh);
        double s0 = wm->data ? *(double *)(mem + wm->data) : -1;
        double s1 = wm->data ? *(double *)(mem + wm->data + wm->step_buf[1]) : -1;
        char msg[128];
        snprintf(msg, sizeof msg, "SVD singular values %.3f %.3f exp 3,2", s0, s1);
        CHECK(fabs(s0 - 3) < 1e-9 && fabs(s1 - 2) < 1e-9, msg);
    }

    /* 12. imwrite PNG -> imread roundtrip */
    {
        uint8_t px[12] = {255,0,0, 0,255,0, 0,0,255, 255,255,255};
        uint64_t im = make_mat(2, 2, 16, px);
        const char *path = "build/imwrite_test.png";
        uint64_t cstr = cs_guest_alloc(strlen(path) + 1, 16);
        memcpy(mem + cstr, path, strlen(path) + 1);
        uint64_t strobj = cs_guest_alloc(16, 16);
        *(uint64_t *)(mem + strobj) = cstr;
        *(uint64_t *)(mem + strobj + 8) = strlen(path);
        uint64_t params = cs_guest_alloc(8, 16);
        *(int32_t *)(mem + params) = 16; *(int32_t *)(mem + params + 4) = 6;
        uint64_t vec = cs_guest_alloc(24, 16);
        *(uint64_t *)(mem + vec) = params;
        *(uint64_t *)(mem + vec + 8) = params + 8;
        *(uint64_t *)(mem + vec + 16) = params + 8;
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = strobj; cpu.x[1] = wrap(im); cpu.x[2] = vec;
        call_import(&cpu, mem, plt_of("_ZN2cv7imwriteERKNS_6StringERKNS_11_InputArrayERKNSt6__ndk16vectorIiNS6_9allocatorIiEEEE"));
        int wrok = cpu.x[0] == 1;
        uint64_t rhdr = cs_guest_alloc(96, 16); memset(mem + rhdr, 0, 96);
        memset(&cpu, 0, sizeof cpu); cpu.sp = mem_size - 0x1000;
        cpu.x[0] = strobj; cpu.x[1] = (uint64_t)-1; cpu.x[8] = rhdr;
        call_import(&cpu, mem, plt_of("_ZN2cv6imreadERKNS_6StringEi"));
        TMat *rm = (TMat *)(mem + rhdr);
        int okp = 0;
        if (rm->data && rm->rows == 2 && rm->cols == 2)
            okp = memcmp(mem + rm->data, px, 12) == 0;
        char msg[128];
        snprintf(msg, sizeof msg, "imwrite/imread PNG roundtrip (wrok=%d rows=%d cols=%d data=%llx)",
                 wrok, rm->rows, rm->cols, (unsigned long long)rm->data);
        CHECK(wrok && okp, msg);
    }

    printf(failures ? "CV SHIM TEST FAILED (%d)\n" : "CV SHIM TEST ALL OK\n", failures);
    return failures ? 1 : 0;
}
