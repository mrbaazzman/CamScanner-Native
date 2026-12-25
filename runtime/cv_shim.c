/* cv::* shim over guest-layout cv::Mat (OpenCV 3.4.2, verified offsets).
 * Guest Mat (96B): flags@0 dims@4 rows@8 cols@12 data@16 datastart@24
 * dataend@32 datalimit@40 allocator@48 u@56 size.p@64 step.p@72 step.buf@80.
 * Type encoding (3.4): depth = flags&7, channels = ((flags>>3)&511)+1,
 * CONT=1<<14, SUBMAT=1<<15, MAGIC=0x42FF0000.
 * Fake UMatData: refcount@20 set huge so guest-inline release() never reaches
 * the virtual unmap (arena leak instead of crash); addref stays consistent.
 * Phase 4b (abort): findContours, inpaint, floodFill, SVD::compute, imread/imwrite.
 */
#define STB_IMAGE_IMPLEMENTATION
#include "third_party/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "third_party/stb_image_write.h"
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cv_shim.h"
#include "dispatch_aarch64.h"

#define TYPE_MASK 0xFFF
#define CONT_FLAG (1 << 14)
#define SUBMAT_FLAG (1 << 15)
#define MAGIC_VAL 0x42FF0000u
#define KIND_MASK (31 << 16)
#define KIND_MAT (1 << 16)
#define KIND_EXPR (6 << 16)

typedef struct {
    int32_t flags, dims, rows, cols;
    uint64_t data, datastart, dataend, datalimit, allocator, u, size_p, step_p;
    uint64_t step_buf[2];
} GMat;

static const uint8_t depth_es1[8] = {1, 1, 2, 2, 4, 4, 8, 2}; /* 8U,8S,16U,16S,32S,32F,64F,16F */

static GMat *gm(uint64_t a) { return (GMat *)(cs_mem + a); }
static int gdepth(const GMat *m) { return m->flags & 7; }
static int gcn(const GMat *m) { return ((m->flags >> 3) & 511) + 1; }
static int gtype(const GMat *m) { return m->flags & TYPE_MASK; }
static int ges1(const GMat *m) { return depth_es1[gdepth(m)]; }
static int ges(const GMat *m) { return ges1(m) * gcn(m); }
static uint64_t gstep0(const GMat *m) {
    return m->step_p ? *(uint64_t *)(cs_mem + m->step_p) : m->step_buf[0];
}
static uint64_t gstep1(const GMat *m) {
    return m->step_p ? *(uint64_t *)(cs_mem + m->step_p + 8) : m->step_buf[1];
}
static void g_update_cont(GMat *m) {
    int cont = (m->rows <= 1) ||
               (gstep1(m) == (uint64_t)ges(m) && gstep0(m) == (uint64_t)(m->cols * ges(m)));
    if (cont) m->flags |= CONT_FLAG; else m->flags &= ~CONT_FLAG;
}

static uint64_t make_umat(uint64_t data, uint64_t total_bytes) {
    uint64_t u = cs_guest_alloc(96, 16);
    uint8_t *p = cs_mem + u;
    memset(p, 0, 96);
    *(int32_t *)(p + 16) = 1;              /* urefcount */
    *(int32_t *)(p + 20) = 0x3fffffff;     /* refcount: guest release() decrements, never 0 */
    *(uint64_t *)(p + 24) = data;
    *(uint64_t *)(p + 32) = data;
    *(uint64_t *)(p + 40) = total_bytes;
    return u;
}

static void mat_init_fields(uint64_t a, int rows, int cols, int type, uint64_t data,
                            uint64_t step0, uint64_t step1, int cont, int submat, uint64_t umat) {
    GMat *m = gm(a);
    int es1 = depth_es1[type & 7], cn = ((type >> 3) & 511) + 1;
    uint64_t es = (uint64_t)(es1 * cn);
    m->flags = (int32_t)(MAGIC_VAL | (uint32_t)(type & TYPE_MASK) |
                         (cont ? CONT_FLAG : 0) | (submat ? SUBMAT_FLAG : 0));
    m->dims = 2;
    m->rows = rows; m->cols = cols;
    m->data = data;
    m->datastart = data;
    uint64_t total = (uint64_t)(rows > 0 ? rows : 0) * (uint64_t)(cols > 0 ? cols : 0);
    m->dataend = data ? data + (rows > 0 ? (uint64_t)(rows - 1) * step0 + (uint64_t)cols * step1
                                          : total * es) : 0;
    m->datalimit = m->dataend;
    m->allocator = 0;
    m->u = umat;
    m->size_p = a + 8;
    m->step_buf[0] = step0; m->step_buf[1] = step1;
    m->step_p = a + 80;
    (void)es;
}

static void mat_create(uint64_t a, int rows, int cols, int type) {
    GMat *m = gm(a);
    if (m->data && m->dims == 2 && m->rows == rows && m->cols == cols &&
        gtype(m) == (type & TYPE_MASK))
        return;
    type &= TYPE_MASK;
    int es1 = depth_es1[type & 7], cn = ((type >> 3) & 511) + 1;
    uint64_t es = (uint64_t)(es1 * cn);
    uint64_t total = (uint64_t)(rows > 0 ? rows : 0) * (uint64_t)(cols > 0 ? cols : 0) * es;
    uint64_t data = 0, umat = 0;
    if (total) {
        data = cs_guest_alloc(total, 64);
        memset(cs_mem + data, 0, (size_t)total);
        umat = make_umat(data, total);
    }
    mat_init_fields(a, rows, cols, type, data, (uint64_t)cols * es, es, total != 0, 0, umat);
}

static void mat_addref(GMat *m) {
    if (m->u) *(int32_t *)(cs_mem + m->u + 20) += 1;
}

/* Copy header src->dst with addref; fix size.p/step.p to dst-local bufs (2D). */
static void mat_copy_header(uint64_t dst, uint64_t src) {
    GMat *d = gm(dst), *s = gm(src);
    uint64_t s0 = gstep0(s), s1 = gstep1(s);
    memcpy(d, s, sizeof(GMat));
    d->size_p = dst + 8;
    d->step_buf[0] = s0; d->step_buf[1] = s1;
    d->step_p = dst + 80;
    mat_addref(d);
}

static double half_to_double(uint16_t h) {
    uint32_t sign = (h >> 15) & 1, exp = (h >> 10) & 31, frac = h & 1023;
    double v;
    if (exp == 0) v = ldexp((double)frac, -24);
    else if (exp == 31) v = frac ? NAN : INFINITY;
    else v = ldexp(1024.0 + (double)frac, (int)exp - 25);
    return sign ? -v : v;
}
static uint16_t double_to_half(double v) {
    if (isnan(v)) return 0x7e00;
    if (isinf(v)) return signbit(v) ? 0xfc00 : 0x7c00;
    int e; double fr = frexp(fabs(v), &e); /* v = fr*2^e, fr in [0.5,1) */
    uint32_t sign = signbit(v) ? 0x8000 : 0;
    if (e - 1 < -14) return (uint16_t)(sign | (uint32_t)llround(fabs(v) * 16777216.0));
    if (e - 1 > 15) return (uint16_t)(sign | 0x7c00);
    uint32_t mant = (uint32_t)llround((fr * 2.0 - 1.0) * 1024.0);
    if (mant == 1024) { mant = 0; e++; }
    return (uint16_t)(sign | ((uint32_t)(e - 1 + 15) << 10) | mant);
}

static double get_elem(const GMat *m, int y, int x, int ch) {
    const uint8_t *p = cs_mem + m->data + (uint64_t)y * gstep0(m) +
                       (uint64_t)x * gstep1(m) + (uint64_t)ch * ges1(m);
    switch (gdepth(m)) {
        case 0: return *(const uint8_t *)p;
        case 1: return *(const int8_t *)p;
        case 2: { uint16_t v; memcpy(&v, p, 2); return v; }
        case 3: { int16_t v; memcpy(&v, p, 2); return v; }
        case 4: { int32_t v; memcpy(&v, p, 4); return v; }
        case 5: { float v; memcpy(&v, p, 4); return v; }
        case 6: { double v; memcpy(&v, p, 8); return v; }
        default: { uint16_t v; memcpy(&v, p, 2); return half_to_double(v); }
    }
}
static void set_elem(GMat *m, int y, int x, int ch, double v) {
    uint8_t *p = cs_mem + m->data + (uint64_t)y * gstep0(m) +
                 (uint64_t)x * gstep1(m) + (uint64_t)ch * ges1(m);
    switch (gdepth(m)) {
        case 0: { double c = v < 0 ? 0 : (v > 255 ? 255 : v); *p = (uint8_t)lround(c); break; }
        case 1: { double c = v < -128 ? -128 : (v > 127 ? 127 : v); *(int8_t *)p = (int8_t)lround(c); break; }
        case 2: { double c = v < 0 ? 0 : (v > 65535 ? 65535 : v); uint16_t u = (uint16_t)lround(c); memcpy(p, &u, 2); break; }
        case 3: { double c = v < -32768 ? -32768 : (v > 32767 ? 32767 : v); int16_t s = (int16_t)lround(c); memcpy(p, &s, 2); break; }
        case 4: { int32_t s = (int32_t)lround(v); memcpy(p, &s, 4); break; }
        case 5: { float f = (float)v; memcpy(p, &f, 4); break; }
        case 6: memcpy(p, &v, 8); break;
        default: { uint16_t u = double_to_half(v); memcpy(p, &u, 2); break; }
    }
}

/* Phase 4b op implementations (defined at end of file) */
static int do_find_contours(Cpu *c);
static int do_flood_fill(Cpu *c, int with_mask);
static int do_inpaint(Cpu *c);
static int do_svd_compute(Cpu *c);
static int do_imread(Cpu *c);
static int do_imwrite(Cpu *c);
static void read_cvstring(uint64_t str_addr, char *buf, size_t bufsz);
static void read_ndk_string(uint64_t str_addr, char *buf, size_t bufsz, size_t *out_len);

/* Size/Point/Range args: non-trivial OpenCV types are passed by pointer
 * (AAPCS invisible reference); fall back to packed-register unpacking if the
 * register value is not a plausible guest pointer. */
static void read_int_pair(uint64_t regval, int32_t *a, int32_t *b) {
    if (regval >= 0x1000 && regval <= guest_mem_size - 8) {
        *a = *(int32_t *)(cs_mem + regval);
        *b = *(int32_t *)(cs_mem + regval + 4);
    } else {
        *a = (int32_t)(uint32_t)regval;
        *b = (int32_t)(uint32_t)(regval >> 32);
    }
}
static void read_rect_arg(uint64_t r0, uint64_t r1, int32_t out[4]) {
    if (r0 >= 0x1000 && r0 <= guest_mem_size - 16) {
        memcpy(out, cs_mem + r0, 16);
    } else {
        out[0] = (int32_t)(uint32_t)r0; out[1] = (int32_t)(uint32_t)(r0 >> 32);
        out[2] = (int32_t)(uint32_t)r1; out[3] = (int32_t)(uint32_t)(r1 >> 32);
    }
}


/* MatExpr is non-trivial (user ctors): returned via sret pointer in x8.
 * Also keep x0 = p for trivial-return callers/tests. */
static void ret_matexpr(Cpu *c, uint64_t hdr) {
    if (c->x[8] && c->x[8] < guest_mem_size)
        *(uint64_t *)(cs_mem + c->x[8]) = hdr;
    c->x[0] = hdr;
}

static void read_scalar(uint64_t addr, double out[4]) {
    memcpy(out, cs_mem + addr, sizeof(double) * 4);
}
static void write_scalar(uint64_t addr, const double v[4]) {
    memcpy(cs_mem + addr, v, sizeof(double) * 4);
}

/* _InputArray/_OutputArray wrapper: {int flags; pad; void* obj; Size sz} */
static uint64_t unwrap(const uint64_t wrap, const char *what) {
    if (!wrap) { fprintf(stderr, "[cv] null %s wrapper\n", what); abort(); }
    int32_t flags = *(int32_t *)(cs_mem + wrap);
    uint64_t obj = *(uint64_t *)(cs_mem + wrap + 8);
    int kind = flags & KIND_MASK;
    if (!obj) return 0;
    if (kind == KIND_EXPR) return *(uint64_t *)(cs_mem + obj); /* MatExpr.p */
    return obj; /* MAT / STD_VECTOR_MAT etc: obj is the object itself */
}
static uint64_t out_mat(uint64_t wrap, int rows, int cols, int type) {
    uint64_t a = unwrap(wrap, "OutputArray");
    if (!a) return 0;
    mat_create(a, rows, cols, type);
    return a;
}

static double *snapshot(const GMat *m) {
    int cn = gcn(m);
    double *buf = malloc(sizeof(double) * (size_t)m->rows * (size_t)m->cols * (size_t)cn);
    for (int y = 0; y < m->rows; y++)
        for (int x = 0; x < m->cols; x++)
            for (int c = 0; c < cn; c++)
                buf[((size_t)y * m->cols + x) * cn + c] = get_elem(m, y, x, c);
    return buf;
}
static double snap_at(const double *b, int cols, int cn, int y, int x, int c) {
    return b[((size_t)y * cols + x) * cn + c];
}

static int border_idx(int i, int n, int type) {
    if (n <= 1) return 0;
    if (type == 1) return i < 0 ? 0 : (i >= n ? n - 1 : i);                    /* REPLICATE */
    if (type == 3) { i %= n; return i < 0 ? i + n : i; }                       /* WRAP */
    if (type == 2) { int p = 2 * n; i %= p; if (i < 0) i += p; return i < n ? i : p - 1 - i; } /* REFLECT */
    /* REFLECT_101 / DEFAULT */
    { int p = 2 * n - 2; i %= p; if (i < 0) i += p; return i < n ? i : p - i; }
}

/* Separable convolution (Gaussian = kernel outer product; blur = box). */
static void separable_conv(uint64_t dst_wrap, const GMat *src, const double *kx, int kw,
                           const double *ky, int kh, int border_type, const double bval[4],
                           int dtype /* -1 = src type */) {
    uint64_t da = unwrap(dst_wrap, "dst");
    if (!da) return;
    int cn = gcn(src);
    int dtype2 = dtype < 0 ? gtype(src) : dtype;
    mat_create(da, src->rows, src->cols, dtype2);
    GMat *d = gm(da);
    double *snap = snapshot(src);
    int ax = kw / 2, ay = kh / 2;
    for (int y = 0; y < src->rows; y++)
        for (int x = 0; x < src->cols; x++)
            for (int c = 0; c < cn; c++) {
                double acc = 0;
                for (int j = -ay; j <= kh - 1 - ay; j++) {
                    int yy = y + j;
                    int y_ok = (border_type != 0) || (yy >= 0 && yy < src->rows);
                    int yb = y_ok ? border_idx(yy, src->rows, border_type) : 0;
                    for (int i = -ax; i <= kw - 1 - ax; i++) {
                        int xx = x + i;
                        int ok = y_ok && ((border_type != 0) || (xx >= 0 && xx < src->cols));
                        double v;
                        if (ok) v = snap_at(snap, src->cols, cn, yb, border_idx(xx, src->cols, border_type), c);
                        else v = bval ? bval[c] : 0;
                        acc += kx[i + ax] * ky[j + ay] * v;
                    }
                }
                set_elem(d, y, x, c, acc);
            }
    free(snap);
}

static void get_gauss_kernel(int ksize, double sigma, double *k) {
    if (sigma <= 0) sigma = 0.3 * ((ksize - 1) * 0.5 - 1) + 0.8;
    double sum = 0;
    for (int i = 0; i < ksize; i++) {
        double x = i - (ksize - 1) / 2.0;
        k[i] = exp(-x * x / (2 * sigma * sigma));
        sum += k[i];
    }
    for (int i = 0; i < ksize; i++) k[i] /= sum;
}

/* Generic elementwise binary op through double domain. */
enum { OP_AND, OP_OR, OP_XOR, OP_ADDDIFF, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_CMP };
static void binary_op(uint64_t dst_wrap, const GMat *sa, const GMat *sb, int op, int cmp_type,
                      const double bval[4], int single_channel_mask) {
    GMat *a = (GMat *)sa;
    int rows = a->rows, cols = a->cols, cn = gcn(a);
    int dtype = gtype(a);
    if (op == OP_CMP) { dtype = 0; cn = single_channel_mask ? 1 : cn; } /* CV_8U depth 0 */
    uint64_t da = unwrap(dst_wrap, "dst");
    if (!da) return;
    int dtype_full = (dtype & 7) | ((cn - 1) << 3);
    mat_create(da, rows, cols, dtype_full);
    GMat *d = gm(da);
    double *pa = snapshot(a), *pb = sb ? snapshot(sb) : NULL;
    const GMat *b = sb;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            int ocn = gcn(d);
            for (int c = 0; c < ocn; c++) {
                int sc = single_channel_mask || op == OP_CMP ? 0 : c;
                double va = snap_at(pa, cols, gcn(a), y, x, ocn == 1 && cn > 1 ? 0 : c);
                if (op == OP_CMP && ocn == 1 && cn > 1) {
                    /* all channels must satisfy */
                    int ok = 1;
                    for (int cc = 0; cc < cn; cc++) {
                        double vb = pb ? snap_at(pb, b->cols, gcn(b), y, x, cc) : bval[cc];
                        double vx = snap_at(pa, cols, cn, y, x, cc);
                        int r = cmp_type == 0 ? vx == vb : cmp_type == 1 ? vx > vb : cmp_type == 2 ? vx >= vb :
                                cmp_type == 3 ? vx < vb : cmp_type == 4 ? vx <= vb : vx != vb;
                        if (!r) ok = 0;
                    }
                    set_elem(d, y, x, 0, ok ? 255 : 0);
                    continue;
                }
                double vb = pb ? snap_at(pb, b->cols, gcn(b), y, x, gcn(b) == 1 ? 0 : sc) : bval[sc];
                double r = 0;
                switch (op) {
                    case OP_ADD: r = va + vb; break;
                    case OP_SUB: r = va - vb; break;
                    case OP_MUL: r = va * vb; break;
                    case OP_DIV: r = vb != 0 ? va / vb : 0; break;
                    case OP_ADDDIFF: r = fabs(va - vb); break;
                    case OP_CMP:
                        r = (cmp_type == 0 ? va == vb : cmp_type == 1 ? va > vb : cmp_type == 2 ? va >= vb :
                             cmp_type == 3 ? va < vb : cmp_type == 4 ? va <= vb : va != vb) ? 255 : 0;
                        break;
                    default: { /* bitwise on raw element bits */
                        uint64_t ba = 0, bb = 0;
                        int es1 = ges1(a);
                        const uint8_t *pa2 = cs_mem + a->data + (uint64_t)y * gstep0(a) + (uint64_t)x * gstep1(a) + (uint64_t)c * es1;
                        memcpy(&ba, pa2, es1);
                        if (pb) {
                            const uint8_t *pb2 = cs_mem + b->data + (uint64_t)y * gstep0(b) + (uint64_t)x * gstep1(b) + (uint64_t)sc * ges1(b);
                            memcpy(&bb, pb2, es1);
                        } else {
                            double bv = bval[sc];
                            if (gdepth(b ? b : a) == 5) { float f = (float)bv; uint32_t u; memcpy(&u, &f, 4); bb = u; }
                            else if (gdepth(b ? b : a) == 6) { double dd = bv; memcpy(&bb, &dd, 8); }
                            else bb = (uint64_t)llround(bv);
                        }
                        uint64_t rr = op == OP_AND ? (ba & bb) : op == OP_OR ? (ba | bb) : (ba ^ bb);
                        uint8_t *pd = cs_mem + d->data + (uint64_t)y * gstep0(d) + (uint64_t)x * gstep1(d) + (uint64_t)c * ges1(d);
                        memcpy(pd, &rr, es1);
                        r = 0; goto next_elem;
                    }
                }
                set_elem(d, y, x, c, r);
            next_elem:;
            }
        }
    free(pa); free(pb);
}

static void fill_scalar(GMat *m, const double v[4]) {
    int cn = gcn(m);
    for (int y = 0; y < m->rows; y++)
        for (int x = 0; x < m->cols; x++)
            for (int c = 0; c < cn; c++) set_elem(m, y, x, c, v[c]);
}

static int strcmp_n(const char *a, const char *b) { return strcmp(a, b) == 0; }

#define REGS_X0 c->x[0]
#define REGS_X1 c->x[1]
#define REGS_X2 c->x[2]
#define REGS_X3 c->x[3]

static double get_dreg(Cpu *c, int i) {
    uint64_t u = cpu_get_d(c, i); double d; memcpy(&d, &u, 8); return d;
}

/* ---- handlers ---- */
int cv_shim_handle(Cpu *c, const char *sym) {
    int is_cv = strncmp(sym, "_ZN2cv", 6) == 0 || strncmp(sym, "_ZNK2cv", 7) == 0 ||
                strncmp(sym, "_ZNV2cv", 7) == 0 || strncmp(sym, "_ZN3cv", 6) == 0;
    if (!is_cv) return 0;
    uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2], x3 = c->x[3], x4 = c->x[4], x5 = c->x[5];

#define S(s) strcmp_n(sym, s)

    /* ----- Mat lifecycle ----- */
    if (S("_ZN2cv3MatC1EiiiPvm") || S("_ZN2cv3MatC2EiiiPvm")) {
        int rows = (int32_t)(uint32_t)x1, cols = (int32_t)(uint32_t)x2, type = (int32_t)(uint32_t)x3;
        uint64_t data = x4, step = c->x[5];
        int cn = ((type >> 3) & 511) + 1, es1 = depth_es1[type & 7];
        uint64_t step0 = step ? step : (uint64_t)cols * es1 * cn;
        int cont = step0 == (uint64_t)cols * es1 * cn;
        mat_init_fields(x0, rows, cols, type, data, step0, (uint64_t)es1 * cn, cont, 0, 0);
        return 1;
    }
    if (S("_ZN2cv3MatC1ENS_5Size_IiEEiPvm") || S("_ZN2cv3MatC2ENS_5Size_IiEEiPvm")) {
        int32_t sw, sh; read_int_pair(x1, &sw, &sh);
        int cols = sw, rows = sh, type = (int32_t)(uint32_t)x2;
        uint64_t data = x3, step = x4;
        int cn = ((type >> 3) & 511) + 1, es1 = depth_es1[type & 7];
        uint64_t step0 = step ? step : (uint64_t)cols * es1 * cn;
        mat_init_fields(x0, rows, cols, type, data, step0, (uint64_t)es1 * cn, step0 == (uint64_t)cols * es1 * cn, 0, 0);
        return 1;
    }
    if (S("_ZN2cv3MatC1EiiiRKNS_6Scalar_IdEE") || S("_ZN2cv3MatC2EiiiRKNS_6Scalar_IdEE")) {
        int rows = (int32_t)(uint32_t)x1, cols = (int32_t)(uint32_t)x2, type = (int32_t)(uint32_t)x3;
        mat_create(x0, rows, cols, type);
        double sv[4]; read_scalar(x4, sv); fill_scalar(gm(x0), sv);
        return 1;
    }
    if (S("_ZN2cv3MatC1ENS_5Size_IiEEiRKNS_6Scalar_IdEE")) {
        int32_t sw, sh; read_int_pair(x1, &sw, &sh);
        int cols = sw, rows = sh, type = (int32_t)(uint32_t)x2;
        mat_create(x0, rows, cols, type);
        double sv[4]; read_scalar(x3, sv); fill_scalar(gm(x0), sv);
        return 1;
    }
    if (S("_ZN2cv3MatC1ERKS0_RKNS_5RangeES5_") || S("_ZN2cv3MatC2ERKS0_RKNS_5RangeES5_")) {
        mat_copy_header(x0, x1);
        GMat *m = gm(x0);
        int32_t rs, re, cs2, ce;
        read_int_pair(x2, &rs, &re);
        read_int_pair(x3, &cs2, &ce);
        if (!(rs == INT32_MIN && re == INT32_MAX)) {
            m->data += gstep0(m) * (uint64_t)rs; m->rows = re - rs; m->flags |= SUBMAT_FLAG;
        }
        if (!(cs2 == INT32_MIN && ce == INT32_MAX)) {
            m->data += gstep1(m) * (uint64_t)cs2; m->cols = ce - cs2; m->flags |= SUBMAT_FLAG;
        }
        m->dataend = m->datastart + (m->rows > 0 ? (uint64_t)(m->rows - 1) * gstep0(m) + (uint64_t)m->cols * gstep1(m) : 0);
        m->datalimit = m->dataend;
        g_update_cont(m);
        return 1;
    }
    if (S("_ZN2cv3MatC1ERKS0_RKNS_5Rect_IiEE") || S("_ZN2cv3MatC2ERKS0_RKNS_5Rect_IiEE")) {
        mat_copy_header(x0, x1);
        GMat *m = gm(x0);
        int32_t rectv[4]; read_rect_arg(x2, x3, rectv);
        int rx = rectv[0], ry = rectv[1], rw = rectv[2], rh = rectv[3];
        m->data += (uint64_t)ry * gstep0(m) + (uint64_t)rx * gstep1(m);
        m->rows = rh; m->cols = rw; m->flags |= SUBMAT_FLAG;
        m->dataend = m->datastart + (rh > 0 ? (uint64_t)(rh - 1) * gstep0(m) + (uint64_t)rw * gstep1(m) : 0);
        m->datalimit = m->dataend;
        g_update_cont(m);
        return 1;
    }
    if (S("_ZN2cv3Mat6createEiPKii")) {
        int dims = (int32_t)(uint32_t)x1, type = (int32_t)(uint32_t)x3;
        const int32_t *sz = (const int32_t *)(cs_mem + x2);
        if (dims == 2) mat_create(x0, sz[0], sz[1], type);
        else if (dims == 1) { mat_create(x0, sz[0], 1, type); gm(x0)->dims = 1; }
        else if (dims == 0) { GMat *m = gm(x0); if (m->data) { m->data = m->datastart = m->dataend = m->datalimit = 0; m->u = 0; } }
        else { fprintf(stderr, "[cv] Mat::create dims=%d unsupported\n", dims); abort(); }
        return 1;
    }
    if (S("_ZN2cv3Mat8copySizeERKS0_")) {
        GMat *d = gm(x0), *s = gm(x1);
        uint64_t s0 = gstep0(s), s1 = gstep1(s);
        d->dims = s->dims; d->rows = s->rows; d->cols = s->cols;
        d->size_p = x0 + 8; d->step_buf[0] = s0; d->step_buf[1] = s1; d->step_p = x0 + 80;
        return 1;
    }
    if (S("_ZN2cv3Mat10deallocateEv")) {
        gm(x0)->u = 0; /* leak arena data (Phase 4a) */
        return 1;
    }
    if (S("_ZN2cv3Mat20updateContinuityFlagEv")) {
        g_update_cont(gm(x0));
        return 1;
    }
    if (S("_ZN2cv3Mat7releaseEv")) {
        GMat *m = gm(x0);
        if (m->u) {
            int32_t *rc = (int32_t *)(cs_mem + m->u + 20);
            if (*rc == 1) m->u = 0; /* deallocate: leak in Phase 4a */
            else *rc -= 1;
            if (*rc == 0) m->u = 0;
        }
        m->u = 0; m->data = m->datastart = m->dataend = m->datalimit = 0;
        m->rows = 0; m->cols = 0;
        m->flags = (int32_t)MAGIC_VAL;
        return 1;
    }
    if (S("_ZN2cv3Mat5setToERKNS_11_InputArrayES3_")) {
        GMat *m = gm(x0);
        uint64_t mask_a = unwrap(x1, "setTo mask");
        double sv[4]; read_scalar(x2, sv);
        int cn = gcn(m);
        for (int y = 0; y < m->rows; y++)
            for (int xx = 0; xx < m->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                for (int ch = 0; ch < cn; ch++) set_elem(m, y, xx, ch, sv[ch]);
            }
        c->x[0] = (m->data != 0);
        return 1;
    }
    if (S("_ZN2cv3MataSERKNS_7Scalar_IdEE")) {
        double sv[4]; read_scalar(x1, sv);
        fill_scalar(gm(x0), sv);
        c->x[0] = x0;
        return 1;
    }
    if (S("_ZNK2cv3Mat5cloneEv")) {
        uint64_t dst = c->x[8];
        GMat *s = gm(x0);
        mat_copy_header(dst, x0);
        GMat *d = gm(dst);
        /* re-allocate owned continuous copy */
        int type = gtype(s), cn = gcn(s);
        uint64_t total = (uint64_t)s->rows * s->cols * ges(s);
        if (total) {
            uint64_t nd = cs_guest_alloc(total, 64);
            memset(cs_mem + nd, 0, (size_t)total);
            uint64_t nu = make_umat(nd, total);
            int rows = s->rows, cols = s->cols;
            for (int y = 0; y < rows; y++)
                for (int xx = 0; xx < cols; xx++)
                    for (int ch = 0; ch < cn; ch++) {
                        double v = get_elem(s, y, xx, ch);
                        /* write via temp header fields */
                        uint64_t save_d = d->data, save_ds = d->datastart;
                        (void)save_d; (void)save_ds;
                        /* direct write to nd */
                        uint8_t *p = cs_mem + nd + ((uint64_t)y * cols + xx) * ges(s) + (uint64_t)ch * ges1(s);
                        (void)p;
                        /* use set_elem on a shallow copy header */
                        GMat tmp = *d; tmp.data = nd; tmp.step_buf[0] = (uint64_t)cols * ges(s); tmp.step_buf[1] = ges(s); tmp.step_p = 0;
                        /* step_p=0 path uses step_buf; write through tmp copy of header struct only */
                        {
                            /* manual write */
                            uint8_t *pp = cs_mem + nd + (uint64_t)y * tmp.step_buf[0] + (uint64_t)xx * tmp.step_buf[1] + (uint64_t)ch * ges1(s);
                            int dep = gdepth(s);
                            if (dep == 0) *pp = (uint8_t)lround(v);
                            else if (dep == 5) { float f = (float)v; memcpy(pp, &f, 4); }
                            else if (dep == 6) memcpy(pp, &v, 8);
                            else if (dep == 2) { uint16_t u = (uint16_t)lround(v); memcpy(pp, &u, 2); }
                            else if (dep == 4) { int32_t u = (int32_t)lround(v); memcpy(pp, &u, 4); }
                            else if (dep == 1) *(int8_t *)pp = (int8_t)lround(v);
                            else if (dep == 3) { int16_t u = (int16_t)lround(v); memcpy(pp, &u, 2); }
                            else { uint16_t u = double_to_half(v); memcpy(pp, &u, 2); }
                        }
                    }
            mat_init_fields(dst, rows, cols, type, nd, (uint64_t)cols * ges(s), ges(s), 1, 0, nu);
        }
        return 1;
    }
    if (S("_ZNK2cv3Mat6copyToERKNS_12_OutputArrayE")) {
        GMat *s = gm(x0);
        uint64_t da = unwrap(x1, "copyTo dst");
        if (!da) return 1;
        mat_create(da, s->rows, s->cols, gtype(s));
        GMat *d = gm(da);
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++)
                for (int ch = 0; ch < cn; ch++) set_elem(d, y, xx, ch, get_elem(s, y, xx, ch));
        return 1;
    }
    if (S("_ZNK2cv3Mat6copyToERKNS_12_OutputArrayENS_6InputArrayE")) {
        GMat *s = gm(x0);
        uint64_t da = unwrap(x1, "copyTo dst");
        uint64_t mask_a = unwrap(x2, "copyTo mask");
        if (!da) return 1;
        mat_create(da, s->rows, s->cols, gtype(s));
        GMat *d = gm(da);
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                for (int ch = 0; ch < cn; ch++) set_elem(d, y, xx, ch, get_elem(s, y, xx, ch));
            }
        return 1;
    }
    if (S("_ZNK2cv3Mat7reshapeEii")) {
        uint64_t dst = c->x[8];
        GMat *s = gm(x0);
        int cn = (int32_t)(uint32_t)x1, rows2 = (int32_t)(uint32_t)x2;
        int oldcn = gcn(s);
        if (cn == 0) cn = oldcn;
        int total_elems = s->rows * s->cols * oldcn;
        int nr = rows2 == 0 ? s->rows : rows2;
        int nc = total_elems / (nr * cn);
        mat_copy_header(dst, x0);
        GMat *d = gm(dst);
        int type2 = (gtype(s) & 7) | ((cn - 1) << 3);
        uint64_t es1 = depth_es1[type2 & 7];
        d->flags = (int32_t)(MAGIC_VAL | (uint32_t)(type2 & TYPE_MASK));
        d->rows = nr; d->cols = nc;
        d->step_buf[0] = (uint64_t)nc * es1 * cn; d->step_buf[1] = es1 * cn;
        d->dataend = d->data + (uint64_t)nr * d->step_buf[0];
        d->datalimit = d->dataend;
        g_update_cont(d);
        return 1;
    }
    if (S("_ZNK2cv3Mat9convertToERKNS_12_OutputArrayEidd")) {
        GMat *s = gm(x0);
        int type = (int32_t)(uint32_t)x2;
        double alpha = get_dreg(c, 0), beta = get_dreg(c, 1);
        if (type < 0) type = gtype(s);
        if (((type >> 3) & 511) + 1 != gcn(s)) {
            fprintf(stderr, "[cv] convertTo channel change unsupported: %s\n", sym); abort();
        }
        uint64_t da = unwrap(x1, "convertTo dst");
        if (!da) return 1;
        mat_create(da, s->rows, s->cols, type);
        GMat *d = gm(da);
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++)
                for (int ch = 0; ch < cn; ch++)
                    set_elem(d, y, xx, ch, get_elem(s, y, xx, ch) * alpha + beta);
        return 1;
    }
    if (S("_ZN2cv3Mat5zerosEiii") || S("_ZN2cv3Mat5zerosENS_5Size_IiEEi")) {
        int rows, cols, type;
        if (strstr(sym, "ENS_5Size_")) {
            int32_t sw, sh; read_int_pair(x0, &sw, &sh);
            cols = sw; rows = sh; type = (int32_t)(uint32_t)x1;
        } else {
            rows = (int32_t)(uint32_t)x0; cols = (int32_t)(uint32_t)x1; type = (int32_t)(uint32_t)x2;
        }
        uint64_t hdr = cs_guest_alloc(96, 16);
        memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, rows, cols, type);
        ret_matexpr(c, hdr); /* MatExpr.p */
        return 1;
    }

    /* ----- MatExpr operators ----- */
    if (S("_ZN2cvplERKNS_3MatES2_")) {
        GMat *a = gm(x0), *b = gm(x1);
        uint64_t hdr = cs_guest_alloc(96, 16); memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, a->rows, a->cols, gtype(a));
        GMat *d = gm(hdr);
        int cn = gcn(a);
        for (int y = 0; y < a->rows; y++)
            for (int xx = 0; xx < a->cols; xx++)
                for (int ch = 0; ch < cn; ch++)
                    set_elem(d, y, xx, ch, get_elem(a, y, xx, ch) + get_elem(b, y, xx, ch));
        ret_matexpr(c, hdr);
        return 1;
    }
    if (S("_ZN2cv3absERKNS_3MatE")) {
        GMat *a = gm(x0);
        uint64_t hdr = cs_guest_alloc(96, 16); memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, a->rows, a->cols, gtype(a));
        GMat *d = gm(hdr);
        int cn = gcn(a);
        for (int y = 0; y < a->rows; y++)
            for (int xx = 0; xx < a->cols; xx++)
                for (int ch = 0; ch < cn; ch++) set_elem(d, y, xx, ch, fabs(get_elem(a, y, xx, ch)));
        ret_matexpr(c, hdr);
        return 1;
    }
    if (S("_ZN2cvgtERKNS_3MatEd") || S("_ZN2cvleERKNS_3MatEd") || S("_ZN2cvgeERKNS_3MatEd")) {
        GMat *a = gm(x0);
        double v = get_dreg(c, 0);
        int cmp = sym[6] == 'g' && sym[7] == 't' ? 1 : sym[6] == 'l' ? 3 : 2;
        uint64_t hdr = cs_guest_alloc(96, 16); memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, a->rows, a->cols, 0); /* CV_8UC1 */
        GMat *d = gm(hdr);
        for (int y = 0; y < a->rows; y++)
            for (int xx = 0; xx < a->cols; xx++) {
                double va = get_elem(a, y, xx, 0);
                int r = cmp == 1 ? va > v : cmp == 3 ? va <= v : va >= v;
                set_elem(d, y, xx, 0, r ? 255 : 0);
            }
        ret_matexpr(c, hdr);
        return 1;
    }
    if (S("_ZN2cvmlERKNS_3MatEd") || S("_ZN2cvdvERKNS_3MatEd")) {
        GMat *a = gm(x0);
        double v = get_dreg(c, 0);
        int ismul = sym[6] == 'm';
        uint64_t hdr = cs_guest_alloc(96, 16); memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, a->rows, a->cols, gtype(a));
        GMat *d = gm(hdr);
        int cn = gcn(a);
        for (int y = 0; y < a->rows; y++)
            for (int xx = 0; xx < a->cols; xx++)
                for (int ch = 0; ch < cn; ch++) {
                    double va = get_elem(a, y, xx, ch);
                    set_elem(d, y, xx, ch, ismul ? va * v : (v != 0 ? va / v : 0));
                }
        ret_matexpr(c, hdr);
        return 1;
    }
    if (S("_ZN2cvdvEdRKNS_3MatE")) {
        GMat *a = gm(x0);
        double v = get_dreg(c, 0);
        int dtype = gdepth(a) == 5 || gdepth(a) == 6 ? gtype(a) : (5 | ((gcn(a) - 1) << 3)); /* CV_32F */
        uint64_t hdr = cs_guest_alloc(96, 16); memset(cs_mem + hdr, 0, 96);
        mat_create(hdr, a->rows, a->cols, dtype);
        GMat *d = gm(hdr);
        int cn = gcn(a);
        for (int y = 0; y < a->rows; y++)
            for (int xx = 0; xx < a->cols; xx++)
                for (int ch = 0; ch < cn; ch++) {
                    double va = get_elem(a, y, xx, ch);
                    set_elem(d, y, xx, ch, va != 0 ? v / va : 0);
                }
        ret_matexpr(c, hdr);
        return 1;
    }

    /* ----- array ops ----- */
    if (S("_ZN2cv12GaussianBlurERKNS_11_InputArrayERKNS_12_OutputArrayENS_5Size_IiEEddi")) {
        GMat *s = gm(unwrap(x0, "GaussianBlur src"));
        int32_t kw, kh; read_int_pair(x2, &kw, &kh);
        double sx = get_dreg(c, 0), sy = get_dreg(c, 1);
        int bt = (int32_t)(uint32_t)x3;
        if (kw <= 0 || kh <= 0) { /* no blur: copy */ double z[4]={0,0,0,0}; binary_op(x1, s, NULL, OP_ADD, 0, z, 0); return 1; }
        double *kx = malloc(sizeof(double) * kw), *ky = malloc(sizeof(double) * kh);
        get_gauss_kernel(kw, sx <= 0 && kh != kw ? sy : sx, kx);
        get_gauss_kernel(kh, sy <= 0 ? sx : sy, ky);
        double z[4] = {0,0,0,0};
        separable_conv(x1, s, kx, kw, ky, kh, bt ? bt : 4, z, -1);
        free(kx); free(ky);
        return 1;
    }
    if (S("_ZN2cv4blurERKNS_11_InputArrayERKNS_12_OutputArrayENS_5Size_IiEENS_6Point_IiEEi")) {
        GMat *s = gm(unwrap(x0, "blur src"));
        int32_t kw, kh; read_int_pair(x2, &kw, &kh);
        int bt = (int32_t)(uint32_t)(c->x[4]);
        double *kx = malloc(sizeof(double) * kw), *ky = malloc(sizeof(double) * kh);
        for (int i = 0; i < kw; i++) kx[i] = 1.0 / kw;
        for (int i = 0; i < kh; i++) ky[i] = 1.0 / kh;
        double z[4] = {0,0,0,0};
        separable_conv(x1, s, kx, kw, ky, kh, bt ? bt : 4, z, -1);
        free(kx); free(ky);
        return 1;
    }
    if (S("_ZN2cv5erodeERKNS_11_InputArrayERKNS_12_OutputArrayES2_NS_6Point_IiEEiiRKNS_7Scalar_IdEE") ||
        S("_ZN2cv6dilateERKNS_11_InputArrayERKNS_12_OutputArrayES2_NS_6Point_IiEEiiRKNS_7Scalar_IdEE") ||
        S("_ZN2cv12morphologyExERKNS_11_InputArrayERKNS_12_OutputArrayEiS2_NS_6Point_IiEEiiRKNS_7Scalar_IdEE")) {
        extern void cv_morphology(Cpu *, const char *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
        cv_morphology(c, sym, x0, x1, x2, x3, x4, c->x[5], c->x[6], c->x[7]);
        return 1;
    }
    if (S("_ZN2cv21getStructuringElementEiNS_5Size_IiEENS_6Point_IiEE")) {
        int shape = (int32_t)(uint32_t)x0;
        int32_t kw, kh; read_int_pair(x1, &kw, &kh);
        uint64_t dst = c->x[8];
        mat_create(dst, kh, kw, 0); /* CV_8UC1 */
        GMat *d = gm(dst);
        for (int y = 0; y < kh; y++)
            for (int xx = 0; xx < kw; xx++) {
                int v = 1;
                if (shape == 1) v = (xx == kw / 2 || y == kh / 2); /* MORPH_CROSS */
                else if (shape == 2) { /* MORPH_ELLIPSE */
                    double rx = (kw - 1) / 2.0, ry = (kh - 1) / 2.0, dx = xx - rx, dy = y - ry;
                    v = (rx == 0 || ry == 0) || (dx * dx / (rx * rx) + dy * dy / (ry * ry) <= 1.0);
                }
                set_elem(d, y, xx, 0, v ? 1 : 0);
            }
        return 1;
    }
    if (S("_ZN2cv8cvtColorERKNS_11_InputArrayERKNS_12_OutputArrayEii")) {
        GMat *s = gm(unwrap(x0, "cvtColor src"));
        int code = (int32_t)(uint32_t)x2, dchn = (int32_t)(uint32_t)x3;
        extern void cv_cvt_color(Cpu *, GMat *, uint64_t, int, int);
        cv_cvt_color(c, s, x1, code, dchn);
        return 1;
    }
    if (S("_ZN2cv11bitwise_andERKNS_11_InputArrayES2_RKNS_12_OutputArrayES2_")) {
        GMat *a = gm(unwrap(x0, "bitwise_and a")), *b = gm(unwrap(x1, "bitwise_and b"));
        uint64_t mask_a = (x3 >= guest_mem_size || !*(uint64_t *)(cs_mem + x3 + 8)) ? 0 : unwrap(x3, "bitwise mask");
        (void)mask_a;
        double z[4] = {0,0,0,0};
        binary_op(x2, a, b, OP_AND, 0, z, 0);
        if (mask_a) { /* masked-out pixels: OpenCV leaves dst unchanged there; we created dst fresh (zeroed data) */
            GMat *d = gm(unwrap(x2, "bitwise dst"));
            for (int y = 0; y < d->rows; y++)
                for (int xx = 0; xx < d->cols; xx++)
                    if (get_elem(gm(mask_a), y, xx, 0) == 0)
                        for (int ch = 0; ch < gcn(d); ch++) set_elem(d, y, xx, ch, 0);
        }
        return 1;
    }
    if (S("_ZN2cv7absdiffERKNS_11_InputArrayES2_RKNS_12_OutputArrayE")) {
        GMat *a = gm(unwrap(x0, "absdiff a")), *b = gm(unwrap(x1, "absdiff b"));
        double z[4] = {0,0,0,0};
        binary_op(x2, a, b, OP_ADDDIFF, 0, z, 0);
        return 1;
    }
    if (S("_ZN2cv7compareERKNS_11_InputArrayES2_RKNS_12_OutputArrayEi")) {
        GMat *a = gm(unwrap(x0, "compare a")), *b = gm(unwrap(x1, "compare b"));
        int cmp = (int32_t)(uint32_t)x3;
        double z[4] = {0,0,0,0};
        binary_op(x2, a, b, OP_CMP, cmp, z, 1);
        return 1;
    }
    if (S("_ZN2cv5splitERKNS_11_InputArrayERKNS_12_OutputArrayE")) {
        GMat *s = gm(unwrap(x0, "split src"));
        uint64_t vec = unwrap(x1, "split dst");
        int cn = gcn(s);
        uint64_t arr = cs_guest_alloc((uint64_t)cn * 96, 16);
        memset(cs_mem + arr, 0, (size_t)cn * 96);
        for (int ch = 0; ch < cn; ch++) {
            uint64_t h = arr + (uint64_t)ch * 96;
            mat_create(h, s->rows, s->cols, gtype(s) & 7);
            GMat *d = gm(h);
            for (int y = 0; y < s->rows; y++)
                for (int xx = 0; xx < s->cols; xx++)
                    set_elem(d, y, xx, 0, get_elem(s, y, xx, ch));
        }
        *(uint64_t *)(cs_mem + vec) = arr;
        *(uint64_t *)(cs_mem + vec + 8) = arr + (uint64_t)cn * 96;
        *(uint64_t *)(cs_mem + vec + 16) = arr + (uint64_t)cn * 96;
        return 1;
    }
    if (S("_ZN2cv5splitERKNS_3MatEPS0_")) {
        GMat *s = gm(x0);
        int cn = gcn(s);
        for (int ch = 0; ch < cn; ch++) {
            uint64_t h = x1 + (uint64_t)ch * 96;
            mat_create(h, s->rows, s->cols, gtype(s) & 7);
            GMat *d = gm(h);
            for (int y = 0; y < s->rows; y++)
                for (int xx = 0; xx < s->cols; xx++)
                    set_elem(d, y, xx, 0, get_elem(s, y, xx, ch));
        }
        return 1;
    }
    if (S("_ZN2cv5mergeERKNS_11_InputArrayERKNS_12_OutputArrayE")) {
        uint64_t vec = unwrap(x0, "merge src vec");
        uint64_t begin = *(uint64_t *)(cs_mem + vec), end = *(uint64_t *)(cs_mem + vec + 8);
        int cn = (int)((end - begin) / 96);
        if (cn <= 0) { fprintf(stderr, "[cv] merge empty vector\n"); abort(); }
        GMat *first = gm(begin);
        int type = (gtype(first) & 7) | ((cn - 1) << 3);
        uint64_t da = out_mat(x1, first->rows, first->cols, type);
        GMat *d = gm(da);
        for (int ch = 0; ch < cn; ch++) {
            GMat *s = gm(begin + (uint64_t)ch * 96);
            for (int y = 0; y < s->rows; y++)
                for (int xx = 0; xx < s->cols; xx++)
                    set_elem(d, y, xx, ch, get_elem(s, y, xx, 0));
        }
        return 1;
    }
    if (S("_ZN2cv6resizeERKNS_11_InputArrayERKNS_12_OutputArrayENS_5Size_IiEEddi")) {
        GMat *s = gm(unwrap(x0, "resize src"));
        int32_t dw, dh; read_int_pair(x2, &dw, &dh);
        double fx = get_dreg(c, 0), fy = get_dreg(c, 1);
        int interp = (int32_t)(uint32_t)x3;
        extern void cv_resize(void *, GMat *, uint64_t, int, int, double, double, int);
        cv_resize(c, s, x1, dw, dh, fx, fy, interp);
        return 1;
    }
    if (S("_ZN2cv14copyMakeBorderERKNS_11_InputArrayERKNS_12_OutputArrayEiiiiiRKNS_7Scalar_IdEE")) {
        GMat *s = gm(unwrap(x0, "copyMakeBorder src"));
        int top = (int32_t)(uint32_t)x2, bottom = (int32_t)(uint32_t)x3;
        int left = (int32_t)(uint32_t)x4, right = (int32_t)(uint32_t)(c->x[5]);
        int bt = (int32_t)(uint32_t)(c->x[6]);
        double bv[4] = {0,0,0,0};
        if (c->x[7]) read_scalar(c->x[7], bv);
        uint64_t da = out_mat(x1, s->rows + top + bottom, s->cols + left + right, gtype(s));
        GMat *d = gm(da);
        int cn = gcn(s);
        for (int y = 0; y < d->rows; y++)
            for (int xx = 0; xx < d->cols; xx++) {
                int sy = y - top, sx = xx - left;
                for (int ch = 0; ch < cn; ch++) {
                    double v;
                    if (sy >= 0 && sy < s->rows && sx >= 0 && sx < s->cols) v = get_elem(s, sy, sx, ch);
                    else if (bt == 0) v = bv[ch];
                    else v = get_elem(s, border_idx(sy, s->rows, bt), border_idx(sx, s->cols, bt), ch);
                    set_elem(d, y, xx, ch, v);
                }
            }
        return 1;
    }
    if (S("_ZN2cv8integralERKNS_11_InputArrayERKNS_12_OutputArrayEi")) {
        GMat *s = gm(unwrap(x0, "integral src"));
        int sdepth = (int32_t)(uint32_t)x2;
        int dtype = sdepth >= 0 ? ((sdepth & 7) | ((gcn(s) - 1) << 3)) : (gdepth(s) == 0 ? (5 | ((gcn(s) - 1) << 3)) : gtype(s));
        uint64_t da = out_mat(x1, s->rows + 1, s->cols + 1, dtype);
        GMat *d = gm(da);
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++)
                for (int ch = 0; ch < cn; ch++) {
                    double v = get_elem(s, y, xx, ch) + get_elem(d, y, xx + 1, ch) +
                               get_elem(d, y + 1, xx, ch) - get_elem(d, y, xx, ch);
                    set_elem(d, y + 1, xx + 1, ch, v);
                }
        return 1;
    }
    if (S("_ZN2cv3sumERKNS_11_InputArrayE")) {
        GMat *s = gm(unwrap(x0, "sum src"));
        double out[4] = {0,0,0,0};
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++)
                for (int ch = 0; ch < cn; ch++) out[ch] += get_elem(s, y, xx, ch);
        write_scalar(c->x[8], out);
        return 1;
    }
    if (S("_ZN2cv4meanERKNS_11_InputArrayES2_")) {
        GMat *s = gm(unwrap(x0, "mean src"));
        uint64_t mask_a = 0;
        if (x1 && x1 < guest_mem_size && *(uint64_t *)(cs_mem + x1 + 8)) mask_a = unwrap(x1, "mean mask");
        double out[4] = {0,0,0,0};
        double cnt = 0;
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                cnt++;
                for (int ch = 0; ch < cn; ch++) out[ch] += get_elem(s, y, xx, ch);
            }
        if (cnt) for (int ch = 0; ch < 4; ch++) out[ch] /= cnt;
        write_scalar(c->x[8], out);
        return 1;
    }
    if (S("_ZN2cv10meanStdDevERKNS_11_InputArrayERKNS_12_OutputArrayES5_S2_")) {
        GMat *s = gm(unwrap(x0, "meanStdDev src"));
        uint64_t mask_a = x3 && x3 < guest_mem_size && *(uint64_t *)(cs_mem + x3 + 8) ? unwrap(x3, "meanStdDev mask") : 0;
        double mean[4] = {0,0,0,0}, sq[4] = {0,0,0,0};
        double cnt = 0;
        int cn = gcn(s);
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                cnt++;
                for (int ch = 0; ch < cn; ch++) { double v = get_elem(s, y, xx, ch); mean[ch] += v; }
            }
        if (cnt) for (int ch = 0; ch < cn; ch++) mean[ch] /= cnt;
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                for (int ch = 0; ch < cn; ch++) { double d = get_elem(s, y, xx, ch) - mean[ch]; sq[ch] += d * d; }
            }
        double sd[4] = {0,0,0,0};
        if (cnt) for (int ch = 0; ch < cn; ch++) sd[ch] = sqrt(sq[ch] / cnt);
        write_scalar(x1, mean);
        write_scalar(x2, sd);
        return 1;
    }
    if (S("_ZN2cv9minMaxLocERKNS_11_InputArrayEPdS3_PNS_6Point_IiEES6_S2_")) {
        GMat *s = gm(unwrap(x0, "minMaxLoc src"));
        uint64_t mask_a = x5 && x5 < guest_mem_size && *(uint64_t *)(cs_mem + x5 + 8) ? unwrap(x5, "minMaxLoc mask") : 0;
        double mn = INFINITY, mx = -INFINITY;
        int mnx = 0, mny = 0, mxx = 0, mxy = 0;
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                if (mask_a && get_elem(gm(mask_a), y, xx, 0) == 0) continue;
                for (int ch = 0; ch < gcn(s); ch++) {
                    double v = get_elem(s, y, xx, ch);
                    if (v < mn) { mn = v; mnx = xx; mny = y; }
                    if (v > mx) { mx = v; mxx = xx; mxy = y; }
                }
            }
        if (x1) *(double *)(cs_mem + x1) = mn;
        if (x2) *(double *)(cs_mem + x2) = mx;
        if (x3) { *(int32_t *)(cs_mem + x3) = mnx; *(int32_t *)(cs_mem + x3 + 4) = mny; }
        if (x4) { *(int32_t *)(cs_mem + x4) = mxx; *(int32_t *)(cs_mem + x4 + 4) = mxy; }
        return 1;
    }
    if (S("_ZN2cv17distanceTransformERKNS_11_InputArrayERKNS_12_OutputArrayEiii")) {
        GMat *s = gm(unwrap(x0, "distanceTransform src"));
        int dtype = (int32_t)(uint32_t)x4;
        int dist_type = (int32_t)(uint32_t)x2;
        extern void cv_distance_transform(GMat *, uint64_t, int, int);
        cv_distance_transform(s, x1, dist_type, dtype);
        return 1;
    }
    if (S("_ZN2cv19connectedComponentsERKNS_11_InputArrayERKNS_12_OutputArrayEii") ||
        S("_ZN2cv28connectedComponentsWithStatsERKNS_11_InputArrayERKNS_12_OutputArrayES5_S5_ii")) {
        extern int cv_connected_components(Cpu *, int);
        int with_stats = strstr(sym, "WithStats") != NULL;
        c->x[0] = (uint64_t)cv_connected_components(c, with_stats);
        return 1;
    }
    if (S("_ZN2cv9normalizeERKNS_11_InputArrayERKNS_17_InputOutputArrayEddiiS2_")) {
        GMat *s = gm(unwrap(x0, "normalize src"));
        double alpha = get_dreg(c, 0), beta = get_dreg(c, 1);
        int ntype = (int32_t)(uint32_t)x2, dtype = (int32_t)(uint32_t)x3;
        uint64_t da = out_mat(x1, s->rows, s->cols, dtype >= 0 ? ((dtype & 7) | ((gcn(s) - 1) << 3)) : gtype(s));
        GMat *d = gm(da);
        int cn = gcn(s);
        double mn = INFINITY, mx = -INFINITY, sumsq = 0, maxabs = 0;
        double *pa = snapshot(s);
        for (size_t i = 0; i < (size_t)s->rows * s->cols * cn; i++) {
            double v = pa[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
            sumsq += v * v;
            if (fabs(v) > maxabs) maxabs = fabs(v);
        }
        double scale, shift = 0;
        if (ntype == 2) { scale = (mx > mn) ? (beta - alpha) / (mx - mn) : 0; shift = alpha; }
        else if (ntype == 6) { scale = sumsq > 0 ? alpha / sqrt(sumsq) : 0; }
        else if (ntype == 5) { scale = maxabs > 0 ? alpha / maxabs : 0; }
        else { fprintf(stderr, "[cv] normalize type %d unsupported (Phase 4b)\n", ntype); abort(); }
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++)
                for (int ch = 0; ch < cn; ch++) {
                    double v = snap_at(pa, s->cols, cn, y, xx, ch);
                    set_elem(d, y, xx, ch, ntype == 2 ? alpha + (v - mn) * scale : v * scale + shift);
                }
        free(pa);
        return 1;
    }
    if (S("_ZN2cv5remapERKNS_11_InputArrayERKNS_12_OutputArrayES2_S2_iiRKNS_7Scalar_IdEE")) {
        GMat *s = gm(unwrap(x0, "remap src"));
        GMat *m1 = gm(unwrap(x2, "remap map1"));
        uint64_t m2a = (x3 && x3 < guest_mem_size && *(uint64_t *)(cs_mem + x3 + 8)) ? unwrap(x3, "remap map2") : 0;
        int interp = (int32_t)(uint32_t)x4, bt = (int32_t)(uint32_t)(c->x[5]);
        double bv[4] = {0,0,0,0};
        if (c->x[6]) read_scalar(c->x[6], bv);
        extern void cv_remap(GMat *, uint64_t, GMat *, uint64_t, int, int, const double *);
        cv_remap(s, x1, m1, m2a, interp, bt, bv);
        return 1;
    }
    if (S("_ZN2cv12boundingRectERKNS_11_InputArrayE")) {
        GMat *s = gm(unwrap(x0, "boundingRect pts"));
        double mnx = INFINITY, mny = INFINITY, mxx = -INFINITY, mxy = -INFINITY;
        for (int y = 0; y < s->rows; y++)
            for (int xx = 0; xx < s->cols; xx++) {
                double px = get_elem(s, y, xx, 0), py = gcn(s) > 1 ? get_elem(s, y, xx, 1) : 0;
                if (px < mnx) mnx = px;
                if (px > mxx) mxx = px;
                if (py < mny) mny = py;
                if (py > mxy) mxy = py;
            }
        int rx = (int)floor(mnx), ry = (int)floor(mny);
        int rw = (int)ceil(mxx) - rx, rh = (int)ceil(mxy) - ry;
        if (s->rows == 0) { rx = ry = rw = rh = 0; }
        /* Rect is non-trivial: returned via sret pointer in x8 */
        uint64_t rp = c->x[8];
        *(int32_t *)(cs_mem + rp) = rx;
        *(int32_t *)(cs_mem + rp + 4) = ry;
        *(int32_t *)(cs_mem + rp + 8) = rw;
        *(int32_t *)(cs_mem + rp + 12) = rh;
        c->x[0] = rp;
        return 1;
    }
    if (S("_ZN2cv11minAreaRectERKNS_11_InputArrayE")) {
        GMat *s = gm(unwrap(x0, "minAreaRect pts"));
        extern void cv_min_area_rect(GMat *, uint64_t);
        cv_min_area_rect(s, c->x[8]);
        return 1;
    }
    if (S("_ZNK2cv11RotatedRect6pointsEPNS_6Point_IfEE")) {
        const float *rr = (const float *)(cs_mem + x0);
        float cx = rr[0], cy = rr[1], w = rr[2] * 0.5f, h = rr[3] * 0.5f, ang = rr[4];
        double rad = ang * 3.141592653589793 / 180.0;
        float sn = (float)sin(rad), cs = (float)cos(rad);
        float *pts = (float *)(cs_mem + x1);
        pts[0] = cx - w * cs - h * sn; pts[1] = cy + w * sn - h * cs;
        pts[2] = cx + w * cs - h * sn; pts[3] = cy - w * sn - h * cs;
        pts[4] = cx + w * cs + h * sn; pts[5] = cy - w * sn + h * cs;
        pts[6] = cx - w * cs + h * sn; pts[7] = cy + w * sn + h * cs;
        return 1;
    }
    if (S("_ZN2cv16MatConstIterator4seekElb") || S("_ZN2cv16MatConstIterator4seekEPKib")) {
        uint64_t it = x0;
        GMat *m = gm(*(uint64_t *)(cs_mem + it));
        uint64_t es = ges(m);
        uint64_t *ptrf = (uint64_t *)(cs_mem + it + 16);
        int rel = (int32_t)(uint32_t)x2;
        if (sym[strlen(sym) - 3] == 'l' || strstr(sym, "seekElb")) {
            int64_t ofs = (int64_t)x1;
            if (rel) *ptrf += (uint64_t)(ofs * (int64_t)es);
            else {
                int64_t row = m->cols ? ofs / m->cols : 0, col = m->cols ? ofs % m->cols : 0;
                *ptrf = m->data + (uint64_t)row * gstep0(m) + (uint64_t)col * gstep1(m);
            }
        } else {
            const int32_t *idx = (const int32_t *)(cs_mem + x1);
            uint64_t off = (uint64_t)idx[0] * gstep0(m) + (uint64_t)idx[1] * gstep1(m);
            *ptrf = rel ? *ptrf + off : m->data + off;
        }
        /* refresh slice bounds (row window) */
        {
            uint64_t row_off = gstep0(m);
            uint64_t base = m->data;
            uint64_t cur = *ptrf;
            if (cur >= base && row_off) {
                uint64_t row = (cur - base) / row_off;
                *(uint64_t *)(cs_mem + it + 24) = base + row * row_off;
                *(uint64_t *)(cs_mem + it + 32) = base + row * row_off + (uint64_t)m->cols * gstep1(m);
            }
        }
        *(uint64_t *)(cs_mem + it + 8) = es;
        return 1;
    }
    if (S("_ZN2cv7noArrayEv")) {
        uint64_t out = c->x[8];
        memset(cs_mem + out, 0, 24);
        return 1;
    }
    if (S("_ZN2cv8fastFreeEPv") || S("_ZN2cv13setNumThreadsEi")) {
        return 1; /* arena leak / single-threaded host */
    }
    if (S("_ZN2cv5errorEiRKNS_6StringEPKcS4_i")) {
        fprintf(stderr, "[cv] error code=%d line=%u\n", (int32_t)(uint32_t)x0, (uint32_t)x3);
        abort();
    }
    if (S("_ZN2cv6String8allocateEm")) {
        uint64_t p = cs_guest_alloc(x1 ? x1 : 1, 16);
        memset(cs_mem + p, 0, (size_t)(x1 ? x1 : 1));
        c->x[0] = p;
        return 1;
    }
    if (S("_ZN2cv6String10deallocateEv")) return 1;

    /* ----- Phase 4b ----- */
    if (S("_ZN2cv12findContoursERKNS_17_InputOutputArrayERKNS_12_OutputArrayEiiNS_6Point_IiEE")) {
        do_find_contours(c);
        return 1;
    }
    if (S("_ZN2cv9floodFillERKNS_17_InputOutputArrayES2_NS_6Point_IiEENS_7Scalar_IdEEPNS_5Rect_IiEES6_S6_i")) {
        do_flood_fill(c, 1);
        return 1;
    }
    if (S("_ZN2cv9floodFillERKNS_17_InputOutputArrayENS_6Point_IiEENS_7Scalar_IdEEPNS_5Rect_IiEES6_S6_i")) {
        do_flood_fill(c, 0);
        return 1;
    }
    if (S("_ZN2cv7inpaintERKNS_11_InputArrayES2_RKNS_12_OutputArrayEdi")) {
        do_inpaint(c);
        return 1;
    }
    if (S("_ZN2cv3SVD7computeERKNS_11_InputArrayERKNS_12_OutputArrayES6_S6_i")) {
        do_svd_compute(c);
        return 1;
    }
    if (S("_ZN2cv6imreadERKNS_6StringEi")) {
        do_imread(c);
        return 1;
    }
    if (S("_ZN2cv7imwriteERKNS_6StringERKNS_11_InputArrayERKNSt6__ndk16vectorIiNS6_9allocatorIiEEEE")) {
        do_imwrite(c);
        return 1;
    }
    if (strncmp(sym, "_ZN2cv6StringC", 13) == 0) { /* ctors: (const char*) / copy / (std::string&) */
        uint64_t dst = c->x[0];
        char buf[1024];
        if (strstr(sym, "EPKc")) {
            const char *src = (const char *)(cs_mem + c->x[1]);
            size_t n = strlen(src);
            uint64_t p = cs_guest_alloc(n + 1, 16);
            memcpy(cs_mem + p, src, n + 1);
            *(uint64_t *)(cs_mem + dst) = p;
            *(uint64_t *)(cs_mem + dst + 8) = n;
        } else if (strstr(sym, "ERKS0_")) {
            uint64_t sp = *(uint64_t *)(cs_mem + c->x[1]);
            uint64_t sl = *(uint64_t *)(cs_mem + c->x[1] + 8);
            uint64_t p = cs_guest_alloc(sl + 1, 16);
            memcpy(cs_mem + p, cs_mem + sp, (size_t)sl);
            *(uint64_t *)(cs_mem + dst) = p;
            *(uint64_t *)(cs_mem + dst + 8) = sl;
        } else if (strstr(sym, "ERKNSt6__ndk1")) {
            read_ndk_string(c->x[1], buf, sizeof buf, NULL);
            size_t n = strlen(buf);
            uint64_t p = cs_guest_alloc(n + 1, 16);
            memcpy(cs_mem + p, buf, n + 1);
            *(uint64_t *)(cs_mem + dst) = p;
            *(uint64_t *)(cs_mem + dst + 8) = n;
        } else { fprintf(stderr, "[cv] String ctor variant unsupported: %s\n", sym); abort(); }
        return 1;
    }
    if (strncmp(sym, "_ZN2cv6StringD", 13) == 0) return 1; /* dtor: leak */

    fprintf(stderr, "[cv] unimplemented import (Phase 4b): %s\n", sym);
    abort();
    return 1;
#undef S
}

static void read_cvstring(uint64_t str_addr, char *buf, size_t bufsz) {
    uint64_t p = *(uint64_t *)(cs_mem + str_addr);
    size_t n = 0;
    if (p && p < guest_mem_size)
        while (n + 1 < bufsz && cs_mem[p + n]) { buf[n] = (char)cs_mem[p + n]; n++; }
    buf[n] = 0;
}

/* libc++ basic_string layout: word0 LSB=0 -> SSO (len=w0>>1, data=addr+1);
 * LSB=1 -> long (cap=w0&~1, size@+8, data ptr@+16). */
static void read_ndk_string(uint64_t a, char *buf, size_t bufsz, size_t *out_len) {
    uint64_t w0 = *(uint64_t *)(cs_mem + a);
    const char *src;
    size_t n;
    if ((w0 & 1) == 0) { n = w0 >> 1; src = (const char *)(cs_mem + a + 1); }
    else { n = (size_t)*(uint64_t *)(cs_mem + a + 8); src = (const char *)(cs_mem + *(uint64_t *)(cs_mem + a + 16)); }
    if (n >= bufsz) n = bufsz - 1;
    memcpy(buf, src, n);
    buf[n] = 0;
    if (out_len) *out_len = n;
}

/* ===================== op implementations (Phase 4a) ===================== */

static double *kernel_filter(const double *in, int rows, int cols, int cn,
                             const double *ktaps, int kw, int kh, int ax, int ay,
                             int mode /*0 erode(min) 1 dilate(max)*/,
                             int border_type, const double bv[4]) {
    double *outbuf = malloc(sizeof(double) * (size_t)rows * cols * cn);
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++)
            for (int c = 0; c < cn; c++) {
                double acc = mode == 0 ? INFINITY : -INFINITY;
                for (int j = 0; j < kh; j++)
                    for (int i = 0; i < kw; i++) {
                        if (!ktaps[j * kw + i]) continue;
                        int sy = y + j - ay, sx = x + i - ax;
                        double v;
                        if (border_type == 0 && (sy < 0 || sy >= rows || sx < 0 || sx >= cols)) v = bv[c];
                        else v = snap_at(in, cols, cn, border_idx(sy, rows, border_type ? border_type : 1),
                                         border_idx(sx, cols, border_type ? border_type : 1), c);
                        acc = mode == 0 ? (v < acc ? v : acc) : (v > acc ? v : acc);
                    }
                if (acc == INFINITY || acc == -INFINITY) acc = bv[c];
                outbuf[((size_t)y * cols + x) * cn + c] = acc;
            }
    return outbuf;
}

void cv_morphology(Cpu *c, const char *sym, uint64_t x0, uint64_t x1, uint64_t x2,
                   uint64_t x3, uint64_t x4, uint64_t x5, uint64_t x6, uint64_t x7) {
    GMat *s = gm(unwrap(x0, "morph src"));
    int is_ex = strstr(sym, "morphologyEx") != NULL;
    int op = 0; /* erode=0 dilate=1 */
    uint64_t kern_wrap, anchor_reg;
    int iterations, bt;
    double bv[4] = {0,0,0,0};
    if (is_ex) {
        op = (int32_t)(uint32_t)x2;
        kern_wrap = x3; anchor_reg = x4;
        iterations = (int32_t)(uint32_t)x5; bt = (int32_t)(uint32_t)x6;
        if (x7) read_scalar(x7, bv);
    } else {
        op = strstr(sym, "dilate") ? 1 : 0;
        kern_wrap = x2; anchor_reg = x3;
        iterations = (int32_t)(uint32_t)x4; bt = (int32_t)(uint32_t)x5;
        if (x6) read_scalar(x6, bv);
    }
    if (iterations <= 0) iterations = 1;
    /* kernel taps */
    int kw = 3, kh = 3;
    double *ktaps = malloc(sizeof(double) * 9);
    for (int i = 0; i < 9; i++) ktaps[i] = 1;
    uint64_t ka = (kern_wrap && kern_wrap < guest_mem_size && *(uint64_t *)(cs_mem + kern_wrap + 8))
                      ? unwrap(kern_wrap, "morph kernel") : 0;
    if (ka) {
        GMat *k = gm(ka);
        kw = k->cols; kh = k->rows;
        free(ktaps);
        ktaps = malloc(sizeof(double) * (size_t)kw * kh);
        for (int y = 0; y < kh; y++)
            for (int xx = 0; xx < kw; xx++)
                ktaps[y * kw + xx] = get_elem(k, y, xx, 0) != 0 ? 1 : 0;
    }
    int32_t ax, ay; read_int_pair(anchor_reg, &ax, &ay);
    if (ax < 0 || ay < 0) { ax = kw / 2; ay = kh / 2; }
    if (bt == 0 && (bv[0] == 0 && bv[1] == 0 && bv[2] == 0 && bv[3] == 0) && !is_ex) {
        /* erode/dilate default border values when caller passed Scalar::all(+-DBL_MAX) it is read above;
           a zero scalar here means caller used the C++ default overload -> use extremes */
        bv[0] = bv[1] = bv[2] = bv[3] = (op == 0 ? DBL_MAX : -DBL_MAX);
    }

    int cn = gcn(s), rows = s->rows, cols = s->cols;
    double *cur = snapshot(s);
    double *tmp = NULL;
    /* pass sequence: erode=0, dilate=1; open=erode->dilate, close=dilate->erode,
       tophat=src-open, blackhat=close-src, gradient=dilate-erode (special below) */
    int seq[2] = {0, -1};
    if (!is_ex || op == 0) { seq[0] = 0; }
    else if (op == 1) { seq[0] = 1; }
    else if (op == 2 || op == 5) { seq[0] = 0; seq[1] = 1; }
    else if (op == 3 || op == 6) { seq[0] = 1; seq[1] = 0; }
    else if (op == 4) { seq[0] = 0; seq[1] = 1; } /* placeholder; recomputed below */
    for (int it = 0; it < iterations; it++) {
        for (int si = 0; si < 2 && seq[si] >= 0; si++) {
            tmp = kernel_filter(cur, rows, cols, cn, ktaps, kw, kh, ax, ay, seq[si], bt, bv);
            free(cur); cur = tmp;
        }
        if (is_ex && op >= 2) break; /* composite ops are single sequences; iterations apply to base op in OpenCV for erode/dilate only */
    }
    uint64_t da = out_mat(x1, rows, cols, gtype(s));
    GMat *d = gm(da);
    double *srcsnap = NULL;
    if (is_ex && (op == 4 || op == 5 || op == 6)) srcsnap = snapshot(s);
    for (int y = 0; y < rows; y++)
        for (int xx = 0; xx < cols; xx++)
            for (int ch = 0; ch < cn; ch++) {
                double v = snap_at(cur, cols, cn, y, xx, ch);
                if (srcsnap) {
                    double sv = snap_at(srcsnap, cols, cn, y, xx, ch);
                    v = op == 4 ? (snap_at(cur, cols, cn, y, xx, ch)) : op == 5 ? sv - v : v - sv;
                    if (op == 4) { /* gradient = dilate - erode: cur holds dilate(erode(s)) here; recompute properly below */ }
                }
                set_elem(d, y, xx, ch, v);
            }
    if (is_ex && op == 4) {
        /* correct gradient: dilate(s) - erode(s), ignoring the pair above */
        double *e1 = kernel_filter(snapshot(s), rows, cols, cn, ktaps, kw, kh, ax, ay, 0, bt, bv);
        double *d1 = kernel_filter(snapshot(s), rows, cols, cn, ktaps, kw, kh, ax, ay, 1, bt, bv);
        for (int y = 0; y < rows; y++)
            for (int xx = 0; xx < cols; xx++)
                for (int ch = 0; ch < cn; ch++)
                    set_elem(d, y, xx, ch,
                             snap_at(d1, cols, cn, y, xx, ch) - snap_at(e1, cols, cn, y, xx, ch));
        free(e1); free(d1);
    }
    free(cur); free(ktaps); free(srcsnap);
    (void)c;
}

void cv_cvt_color(Cpu *c, GMat *s, uint64_t dst_wrap, int code, int dchn) {
    (void)c;
    int scn = gcn(s);
    int dcn;
    switch (code) {
        case 0: case 2: case 4: case 5: case 6: case 7: dcn = (code == 0 || code == 2) ? 4 : (code == 6 || code == 7) ? 1 : 3; break;
        case 1: case 3: dcn = 3; break;
        case 8: case 9: dcn = 3; break;
        case 10: case 11: dcn = 1; break;
        default:
            fprintf(stderr, "[cv] cvtColor code %d unsupported (Phase 4b)\n", code); abort();
    }
    if (dchn > 0) dcn = dchn;
    int dtype = (gtype(s) & 7) | ((dcn - 1) << 3);
    uint64_t da = out_mat(dst_wrap, s->rows, s->cols, dtype);
    GMat *d = gm(da);
    for (int y = 0; y < s->rows; y++)
        for (int x = 0; x < s->cols; x++) {
            double ch0 = get_elem(s, y, x, 0), ch1 = scn > 1 ? get_elem(s, y, x, 1) : 0;
            double ch2 = scn > 2 ? get_elem(s, y, x, 2) : 0, ch3 = scn > 3 ? get_elem(s, y, x, 3) : 255;
            double o[4] = {0,0,0,0};
            switch (code) {
                case 0: o[0]=ch0; o[1]=ch1; o[2]=ch2; o[3]=255; break;              /* +alpha */
                case 1: o[0]=ch0; o[1]=ch1; o[2]=ch2; break;                        /* drop alpha */
                case 2: o[0]=ch2; o[1]=ch1; o[2]=ch0; o[3]=255; break;              /* swap+alpha */
                case 3: o[0]=ch2; o[1]=ch1; o[2]=ch0; break;                        /* swap, drop */
                case 4: o[0]=ch2; o[1]=ch1; o[2]=ch0; break;                        /* BGR<->RGB */
                case 5: o[0]=ch2; o[1]=ch1; o[2]=ch0; o[3]=ch3; break;              /* swap keep alpha */
                case 6: o[0] = (1868*ch0 + 9617*ch1 + 4899*ch2) / 16384.0; break; /* BGR2GRAY */
                case 7: o[0] = (4899*ch0 + 9617*ch1 + 1868*ch2) / 16384.0; break; /* RGB2GRAY */
                case 8: case 9: o[0]=o[1]=o[2]=ch0; break;
                case 10: o[0] = (1868*ch0 + 9617*ch1 + 4899*ch2) / 16384.0; break;
                case 11: o[0] = (4899*ch0 + 9617*ch1 + 1868*ch2) / 16384.0; break;
            }
            for (int ch = 0; ch < dcn; ch++) set_elem(d, y, x, ch, o[ch]);
        }
}

void cv_resize(void *cpu_, GMat *s, uint64_t dst_wrap, int dw, int dh, double fx, double fy, int interp) {
    (void)cpu_;
    int ow, oh;
    if (dw > 0 && dh > 0) { ow = dw; oh = dh; }
    else { ow = (int)lround(s->cols * fx); oh = (int)lround(s->rows * fy); }
    if (ow <= 0 || oh <= 0) { fprintf(stderr, "[cv] resize bad size\n"); abort(); }
    if (interp == 2) interp = 1; /* AREA approximated by LINEAR */
    if (interp < 0 || interp > 4) {
        fprintf(stderr, "[cv] resize interp %d unsupported\n", interp); abort();
    }
    uint64_t da = out_mat(dst_wrap, oh, ow, gtype(s));
    GMat *d = gm(da);
    int cn = gcn(s);
    double *snap = snapshot(s);
    double sx = ow ? (double)s->cols / ow : 1, sy = oh ? (double)s->rows / oh : 1;
    for (int y = 0; y < oh; y++)
        for (int x = 0; x < ow; x++)
            for (int ch = 0; ch < cn; ch++) {
                double v;
                if (interp == 0) {
                    int ix = (int)(x * sx), iy = (int)(y * sy);
                    if (ix >= s->cols) ix = s->cols - 1;
                    if (iy >= s->rows) iy = s->rows - 1;
                    v = snap_at(snap, s->cols, cn, iy, ix, ch);
                } else if (interp == 1) {
                    double gx = (x + 0.5) * sx - 0.5, gy = (y + 0.5) * sy - 0.5;
                    int x0 = (int)floor(gx), y0 = (int)floor(gy);
                    double dx = gx - x0, dy = gy - y0;
                    double acc = 0, wsum = 0;
                    for (int j = 0; j <= 1; j++)
                        for (int i = 0; i <= 1; i++) {
                            int xx = x0 + i, yy = y0 + j;
                            double w = (i ? dx : 1 - dx) * (j ? dy : 1 - dy);
                            double vv = snap_at(snap, s->cols, cn, border_idx(yy, s->rows, 4),
                                                border_idx(xx, s->cols, 4), ch);
                            acc += w * vv; wsum += w;
                        }
                    v = wsum ? acc / wsum : 0;
                } else {
                    /* CUBIC (3) / LANCZOS4 (4): separable kernel, widened when downscaling */
                    double gx = (x + 0.5) * sx - 0.5, gy = (y + 0.5) * sy - 0.5;
                    double fx_f = sx > 1 ? sx : 1, fy_f = sy > 1 ? sy : 1;
                    int support = interp == 3 ? 2 : 4;
                    double acc = 0, wsum = 0;
                    int x_start = (int)ceil(gx - support * fx_f), x_end = (int)floor(gx + support * fx_f);
                    int y_start = (int)ceil(gy - support * fy_f), y_end = (int)floor(gy + support * fy_f);
                    for (int yy = y_start; yy <= y_end; yy++) {
                        double dyv = (yy - gy) / fy_f;
                        double wy;
                        if (interp == 3) {
                            double a = fabs(dyv);
                            wy = a <= 1 ? 1.25*a*a*a - 2.25*a*a + 1 : a < 2 ? -0.75*(a*a*a - 5*a*a + 8*a - 4) : 0;
                        } else {
                            wy = (dyv > -4 && dyv < 4) ? (dyv == 0 ? 1 : sin(3.141592653589793*dyv)/(3.141592653589793*dyv) * sin(3.141592653589793*dyv/4)/(3.141592653589793*dyv/4)) : 0;
                        }
                        if (wy == 0) continue;
                        for (int xx = x_start; xx <= x_end; xx++) {
                            double dxv = (xx - gx) / fx_f;
                            double wx;
                            if (interp == 3) {
                                double a = fabs(dxv);
                                wx = a <= 1 ? 1.25*a*a*a - 2.25*a*a + 1 : a < 2 ? -0.75*(a*a*a - 5*a*a + 8*a - 4) : 0;
                            } else {
                                wx = (dxv > -4 && dxv < 4) ? (dxv == 0 ? 1 : sin(3.141592653589793*dxv)/(3.141592653589793*dxv) * sin(3.141592653589793*dxv/4)/(3.141592653589793*dxv/4)) : 0;
                            }
                            if (wx == 0) continue;
                            double w = wx * wy;
                            acc += w * snap_at(snap, s->cols, cn, border_idx(yy, s->rows, 4),
                                               border_idx(xx, s->cols, 4), ch);
                            wsum += w;
                        }
                    }
                    v = wsum ? acc / wsum : 0;
                }
                set_elem(d, y, x, ch, v);
            }
    free(snap);
}

static void edt_1d(const float *f, float *d, int n, int *v, double *z) {
    int k = 0;
    v[0] = 0; z[0] = -1e20; z[1] = 1e20;
    for (int q = 1; q < n; q++) {
        double s;
        do {
            int p = v[k];
            s = ((f[q] + (double)q * q) - (f[p] + (double)p * p)) / (2.0 * q - 2.0 * p);
            if (s <= z[k]) k--;
        } while (s <= z[k]);
        k++; v[k] = q; z[k] = s; z[k + 1] = 1e20;
    }
    k = 0;
    for (int q = 0; q < n; q++) {
        while (z[k + 1] < q) k++;
        int p = v[k];
        d[q] = (float)((q - p) * (q - p) + f[p]);
    }
}

void cv_distance_transform(GMat *s, uint64_t dst_wrap, int dist_type, int dtype) {
    int rows = s->rows, cols = s->cols;
    int dtyp = dtype >= 0 ? ((dtype & 7) | ((gcn(s) - 1) << 3)) : (5 | ((gcn(s) - 1) << 3));
    uint64_t da = out_mat(dst_wrap, rows, cols, dtyp);
    GMat *d = gm(da);
    float *buf = malloc(sizeof(float) * (size_t)rows * cols);
    int *v = malloc(sizeof(int) * (size_t)(rows > cols ? rows : cols));
    double *z = malloc(sizeof(double) * (size_t)(rows > cols ? rows : cols + 1));
    if (dist_type == 2) { /* L2 precise */
        float *col = malloc(sizeof(float) * rows), *cold = malloc(sizeof(float) * rows);
        for (int x = 0; x < cols; x++) {
            for (int y = 0; y < rows; y++) col[y] = get_elem(s, y, x, 0) == 0 ? 0 : 1e20f;
            edt_1d(col, cold, rows, v, z);
            for (int y = 0; y < rows; y++) buf[(size_t)y * cols + x] = cold[y];
        }
        free(col); free(cold);
        float *row = malloc(sizeof(float) * cols), *rowd = malloc(sizeof(float) * cols);
        for (int y = 0; y < rows; y++) {
            for (int x = 0; x < cols; x++) row[x] = buf[(size_t)y * cols + x];
            edt_1d(row, rowd, cols, v, z);
            for (int x = 0; x < cols; x++) {
                double dd = sqrt((double)rowd[x]);
                for (int ch = 0; ch < gcn(d); ch++) set_elem(d, y, x, ch, dd);
            }
        }
        free(row); free(rowd);
    } else if (dist_type == 1 || dist_type == 3) { /* L1 / C (Chebyshev) DP */
        double INF = 1e18;
        double *cur = malloc(sizeof(double) * (size_t)rows * cols);
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++)
                cur[(size_t)y * cols + x] = get_elem(s, y, x, 0) == 0 ? 0 : INF;
        for (int pass = 0; pass < 2; pass++) {
            for (int y = 0; y < rows; y++)
                for (int x = 0; x < cols; x++) {
                    double best = cur[(size_t)y * cols + x];
                    const int dx8[8] = {-1,0,1,-1,1,-1,0,1}, dy8[8] = {-1,-1,-1,0,0,1,1,1};
                    int lim = dist_type == 1 ? 4 : 8;
                    for (int k = 0; k < lim; k++) {
                        int nx = x + dx8[k], ny = y + dy8[k];
                        if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                        double w = (dist_type == 1 && dx8[k] && dy8[k]) ? 1e17 : 1;
                        if (dist_type == 1 && dx8[k] && dy8[k]) continue;
                        double cand = cur[(size_t)ny * cols + nx] + w;
                        if (cand < best) best = cand;
                    }
                    cur[(size_t)y * cols + x] = best;
                }
            /* second pass reverse order done by flipping loops in next pass */
            for (int y = rows - 1; y >= 0; y--)
                for (int x = cols - 1; x >= 0; x--) {
                    double best = cur[(size_t)y * cols + x];
                    const int dx8[8] = {-1,0,1,-1,1,-1,0,1}, dy8[8] = {-1,-1,-1,0,0,1,1,1};
                    int lim = dist_type == 1 ? 4 : 8;
                    for (int k = 0; k < lim; k++) {
                        int nx = x + dx8[k], ny = y + dy8[k];
                        if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                        if (dist_type == 1 && dx8[k] && dy8[k]) continue;
                        double cand = cur[(size_t)ny * cols + nx] + 1;
                        if (cand < best) best = cand;
                    }
                    cur[(size_t)y * cols + x] = best;
                }
        }
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++)
                for (int ch = 0; ch < gcn(d); ch++)
                    set_elem(d, y, x, ch, cur[(size_t)y * cols + x] >= 1e17 ? 0 : cur[(size_t)y * cols + x]);
        free(cur);
    } else {
        fprintf(stderr, "[cv] distanceTransform type %d unsupported (Phase 4b)\n", dist_type);
        abort();
    }
    free(buf); free(v); free(z);
}

int cv_connected_components(Cpu *c, int with_stats) {
    uint64_t x0 = c->x[0], x1 = c->x[1];
    GMat *s = gm(unwrap(x0, "connectedComponents src"));
    int rows = s->rows, cols = s->cols;
    int connectivity = 8, ltype = 4; /* CV_32SC1 */
    if (with_stats) { connectivity = (int32_t)(uint32_t)c->x[4]; ltype = (int32_t)(uint32_t)c->x[5]; }
    else { connectivity = (int32_t)(uint32_t)c->x[2]; ltype = (int32_t)(uint32_t)c->x[3]; }
    if (ltype < 0) ltype = 4;
    int *labels = calloc((size_t)rows * cols, sizeof(int));
    int count = 0;
    int *queue = malloc(sizeof(int) * (size_t)(rows * cols > 0 ? rows * cols : 1));
    const int dx4[4] = {1,-1,0,0}, dy4[4] = {0,0,1,-1};
    const int dx8[8] = {1,-1,0,0,1,1,-1,-1}, dy8[8] = {0,0,1,-1,1,-1,1,-1};
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            size_t idx = (size_t)y * cols + x;
            if (labels[idx] || get_elem(s, y, x, 0) == 0) continue;
            count++;
            int qh = 0, qt = 0;
            queue[qt++] = (int)idx;
            labels[idx] = count;
            while (qh < qt) {
                int curi = queue[qh++];
                int cx = curi % cols, cy = curi / cols;
                int lim = connectivity == 4 ? 4 : 8;
                for (int k = 0; k < lim; k++) {
                    int nx = cx + (connectivity == 4 ? dx4[k] : dx8[k]);
                    int ny = cy + (connectivity == 4 ? dy4[k] : dy8[k]);
                    if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                    size_t ni = (size_t)ny * cols + nx;
                    if (labels[ni] || get_elem(s, ny, nx, 0) == 0) continue;
                    labels[ni] = count;
                    queue[qt++] = (int)ni;
                }
            }
        }
    free(queue);
    /* labels output */
    uint64_t la = out_mat(x1, rows, cols, ltype);
    GMat *lm = gm(la);
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) set_elem(lm, y, x, 0, labels[(size_t)y * cols + x]);
    if (with_stats) {
        uint64_t sa = out_mat(c->x[2], count + 1, 5, 4);  /* CV_32SC1 */
        uint64_t ca = out_mat(c->x[3], count + 1, 2, 14); /* CV_64FC2 */
        GMat *sm = gm(sa), *cm = gm(ca);
        /* stats: left, top, width, height, area */
        for (int i = 0; i <= count; i++)
            for (int k = 0; k < 5; k++) set_elem(sm, i, k, 0, 0);
        int *mnx = malloc(sizeof(int) * (count + 1)), *mny = malloc(sizeof(int) * (count + 1));
        int *mxx = malloc(sizeof(int) * (count + 1)), *mxy = malloc(sizeof(int) * (count + 1));
        int *area = calloc(count + 1, sizeof(int));
        double *sx = calloc(count + 1, sizeof(double)), *sy = calloc(count + 1, sizeof(double));
        for (int i = 0; i <= count; i++) { mnx[i] = mny[i] = 1 << 30; mxx[i] = mxy[i] = -(1 << 30); }
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x++) {
                int lb = labels[(size_t)y * cols + x];
                if (x < mnx[lb]) mnx[lb] = x;
                if (x > mxx[lb]) mxx[lb] = x;
                if (y < mny[lb]) mny[lb] = y;
                if (y > mxy[lb]) mxy[lb] = y;
                area[lb]++; sx[lb] += x; sy[lb] += y;
            }
        for (int i = 0; i <= count; i++) {
            if (area[i] == 0) continue;
            set_elem(sm, i, 0, 0, mnx[i]); set_elem(sm, i, 1, 0, mny[i]);
            set_elem(sm, i, 2, 0, mxx[i] - mnx[i] + 1); set_elem(sm, i, 3, 0, mxy[i] - mny[i] + 1);
            set_elem(sm, i, 4, 0, area[i]);
            set_elem(cm, i, 0, 0, sx[i] / area[i]); set_elem(cm, i, 1, 0, sy[i] / area[i]);
        }
        free(mnx); free(mny); free(mxx); free(mxy); free(area); free(sx); free(sy);
    }
    free(labels);
    return count;
}

void cv_remap(GMat *s, uint64_t dst_wrap, GMat *m1, uint64_t m2a, int interp, int bt, const double bv[4]) {
    GMat *m2 = m2a ? gm(m2a) : NULL;
    int rows = m1->rows, cols = m1->cols;
    uint64_t da = out_mat(dst_wrap, rows, cols, gtype(s));
    GMat *d = gm(da);
    int cn = gcn(s);
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            double fx = get_elem(m1, y, x, 0);
            double fy = m2 ? get_elem(m2, y, x, 0) : get_elem(m1, y, x, 1);
            for (int ch = 0; ch < cn; ch++) {
                double v;
                if (interp == 0) {
                    int ix = (int)lround(fx), iy = (int)lround(fy);
                    if (bt == 0 && (ix < 0 || iy < 0 || ix >= s->cols || iy >= s->rows)) v = bv[ch];
                    else if (bt == 5) { if (ix < 0 || iy < 0 || ix >= s->cols || iy >= s->rows) continue; v = get_elem(s, iy, ix, ch); }
                    else v = get_elem(s, border_idx(iy, s->rows, bt), border_idx(ix, s->cols, bt), ch);
                } else {
                    int x0 = (int)floor(fx), y0 = (int)floor(fy);
                    double dx = fx - x0, dy = fy - y0, acc = 0, wsum = 0;
                    for (int j = 0; j <= 1; j++)
                        for (int i = 0; i <= 1; i++) {
                            int xx = x0 + i, yy = y0 + j;
                            double w = (i ? dx : 1 - dx) * (j ? dy : 1 - dy);
                            double vv;
                            if (bt == 0 && (xx < 0 || yy < 0 || xx >= s->cols || yy >= s->rows)) vv = bv[ch];
                            else if (bt == 5 && (xx < 0 || yy < 0 || xx >= s->cols || yy >= s->rows)) continue;
                            else vv = get_elem(s, border_idx(yy, s->rows, bt ? bt : 1), border_idx(xx, s->cols, bt ? bt : 1), ch);
                            acc += w * vv; wsum += w;
                        }
                    v = wsum ? acc / wsum : bv[ch];
                }
                set_elem(d, y, x, ch, v);
            }
        }
}

typedef struct { double x, y; } Pt;
static double cross2(const Pt *a, const Pt *b, const Pt *c) {
    return (b->x - a->x) * (c->y - a->y) - (b->y - a->y) * (c->x - a->x);
}
static int cmp_pt(const void *pa, const void *pb) {
    const Pt *a = pa, *b = pb;
    if (a->x != b->x) return a->x < b->x ? -1 : 1;
    return a->y < b->y ? -1 : a->y > b->y ? 1 : 0;
}

void cv_min_area_rect(GMat *s, uint64_t sret) {
    int n = 0;
    Pt *pts = malloc(sizeof(Pt) * (size_t)(s->rows * s->cols > 0 ? s->rows * s->cols : 1));
    for (int y = 0; y < s->rows; y++)
        for (int x = 0; x < s->cols; x++) {
            pts[n].x = get_elem(s, y, x, 0);
            pts[n].y = gcn(s) > 1 ? get_elem(s, y, x, 1) : 0;
            n++;
        }
    float *out = (float *)(cs_mem + sret);
    if (n == 0) { memset(out, 0, 20); free(pts); return; }
    if (n == 1) { out[0] = (float)pts[0].x; out[1] = (float)pts[0].y; out[2] = out[3] = out[4] = 0; free(pts); return; }
    qsort(pts, n, sizeof(Pt), cmp_pt);
    /* dedupe */
    int m = 0;
    for (int i = 0; i < n; i++)
        if (!m || pts[i].x != pts[m - 1].x || pts[i].y != pts[m - 1].y) pts[m++] = pts[i];
    n = m;
    Pt *hull = malloc(sizeof(Pt) * (size_t)(2 * n + 1));
    int hn = 0;
    for (int i = 0; i < n; i++) {
        while (hn >= 2 && cross2(&hull[hn - 2], &hull[hn - 1], &pts[i]) <= 0) hn--;
        hull[hn++] = pts[i];
    }
    int t = hn + 1;
    for (int i = n - 2; i >= 0; i--) {
        while (hn >= t && cross2(&hull[hn - 2], &hull[hn - 1], &pts[i]) <= 0) hn--;
        hull[hn++] = pts[i];
    }
    hn--; /* last point repeats first */
    if (hn == 2) {
        double dx = hull[1].x - hull[0].x, dy = hull[1].y - hull[0].y;
        double len = sqrt(dx * dx + dy * dy);
        double ang = -atan2(dy, dx) * 180.0 / 3.141592653589793;
        while (ang < 0) ang += 90;
        while (ang >= 90) ang -= 90;
        out[0] = (float)((hull[0].x + hull[1].x) / 2); out[1] = (float)((hull[0].y + hull[1].y) / 2);
        out[2] = (float)len; out[3] = 0; out[4] = (float)ang;
        free(pts); free(hull); return;
    }
    double best_area = INFINITY, best_w = 0, best_h = 0, best_cx = 0, best_cy = 0, best_ang = 0;
    for (int i = 0; i < hn; i++) {
        Pt p0 = hull[i], p1 = hull[(i + 1) % hn];
        double dx = p1.x - p0.x, dy = p1.y - p0.y;
        double len = sqrt(dx * dx + dy * dy);
        if (len == 0) continue;
        double ux = dx / len, uy = dy / len;          /* candidate u axis (image coords) */
        double vx = -uy, vy = ux;                      /* v perpendicular */
        double minu = 1e300, maxu = -1e300, minv = 1e300, maxv = -1e300;
        for (int j = 0; j < hn; j++) {
            double du = hull[j].x * ux + hull[j].y * uy;
            double dv = hull[j].x * vx + hull[j].y * vy;
            if (du < minu) minu = du;
            if (du > maxu) maxu = du;
            if (dv < minv) minv = dv;
            if (dv > maxv) maxv = dv;
        }
        double area = (maxu - minu) * (maxv - minv);
        if (area < best_area) {
            double midu = (minu + maxu) / 2, midv = (minv + maxv) / 2;
            best_area = area;
            best_cx = ux * midu + vx * midv;
            best_cy = uy * midu + vy * midv;
            best_w = maxu - minu; best_h = maxv - minv;
            /* points() convention: u_axis = (cos a, -sin a) => a = atan2(-uy, ux) */
            best_ang = atan2(-uy, ux) * 180.0 / 3.141592653589793;
        }
    }
    /* normalize angle to [0,90), swapping w/h on each 90-degree step */
    while (best_ang < 0) { best_ang += 90; double tmp = best_w; best_w = best_h; best_h = tmp; }
    while (best_ang >= 90) { best_ang -= 90; double tmp = best_w; best_w = best_h; best_h = tmp; }
    out[0] = (float)best_cx; out[1] = (float)best_cy;
    out[2] = (float)best_w; out[3] = (float)best_h; out[4] = (float)best_ang;
    free(pts); free(hull);
}

/* ===================== Phase 4b ops ===================== */

typedef struct { int x, y; } IPt;
static const int MDX[8] = {1,1,0,-1,-1,-1,0,1};   /* E,SE,S,SW,W,NW,N,NE (screen-clockwise) */
static const int MDY[8] = {0,1,1,1,0,-1,-1,-1};

/* Moore-Neighbor trace with Jacob stopping. pred via label array == target. */
static IPt *moore_trace(const int *lab, int cols, int rows, int target,
                        int sx, int sy, int init_dir, int *out_n) {
    int cap = 64, n = 0;
    IPt *pts = malloc(sizeof(IPt) * cap);
    int px = sx, py = sy;
    int bx = sx + MDX[init_dir], by = sy + MDY[init_dir];
    int ibx = bx, iby = by;
    pts[n++] = (IPt){px, py};
    long guard = 64L * rows * cols + 64;
    while (guard-- > 0) {
        int bd = -1;
        for (int d = 0; d < 8; d++)
            if (px + MDX[d] == bx && py + MDY[d] == by) { bd = d; break; }
        if (bd < 0) break;
        int found = -1, last_bg = bd;
        for (int k = 0; k < 8; k++) {
            int d = (bd + k) & 7;
            int nx = px + MDX[d], ny = py + MDY[d];
            if (nx >= 0 && ny >= 0 && nx < cols && ny < rows && lab[(size_t)ny * cols + nx] == target) {
                found = d; break;
            }
            last_bg = d;
        }
        if (found < 0) break;
        int nx = px + MDX[found], ny = py + MDY[found];
        int nbx = px + MDX[last_bg], nby = py + MDY[last_bg];
        if (nx == sx && ny == sy && nbx == ibx && nby == iby) break;
        if (n == cap) { cap *= 2; pts = realloc(pts, sizeof(IPt) * cap); }
        pts[n++] = (IPt){nx, ny};
        px = nx; py = ny; bx = nbx; by = nby;
    }
    *out_n = n;
    return pts;
}

static IPt *approx_simple(IPt *pts, int n, int *out_n) {
    if (n <= 2) { *out_n = n; return pts; }
    IPt *out = malloc(sizeof(IPt) * n);
    int m = 0;
    for (int i = 0; i < n; i++) {
        IPt p0 = pts[(i + n - 1) % n], p1 = pts[i], p2 = pts[(i + 1) % n];
        int dx1 = p1.x - p0.x, dy1 = p1.y - p0.y;
        int dx2 = p2.x - p1.x, dy2 = p2.y - p1.y;
        int cross = dx1 * dy2 - dy1 * dx2;
        int dot = dx1 * dx2 + dy1 * dy2;
        if (cross == 0 && dot > 0) continue; /* collinear straight-through */
        out[m++] = p1;
    }
    if (m == 0) { memcpy(out, pts, sizeof(IPt) * n); m = n; }
    free(pts);
    *out_n = m;
    return out;
}

typedef struct {
    IPt *pts; int n;
    int kind;          /* 0 = outer (fg), 1 = hole */
    int fg_comp, bg_comp;
    int sort_y, sort_x;
    int parent_node;   /* unified node parent (-1 root) */
    int depth;
} Contour;

static int cmp_contour(const void *a, const void *b) {
    const Contour *ca = a, *cb = b;
    if (ca->sort_y != cb->sort_y) return ca->sort_y - cb->sort_y;
    return ca->sort_x - cb->sort_x;
}

static int do_find_contours(Cpu *c) {
    GMat *s = gm(unwrap(c->x[0], "findContours image"));
    int rows = s->rows, cols = s->cols;
    int mode = (int32_t)(uint32_t)c->x[3];
    int method = (int32_t)(uint32_t)c->x[4];
    int offx = (int32_t)(uint32_t)c->x[5], offy = (int32_t)(uint32_t)(c->x[5] >> 32);
    int N = rows * cols;
    /* label fg (8-conn) and bg (4-conn) */
    int *fg = calloc(N > 0 ? N : 1, sizeof(int)), *bg = calloc(N > 0 ? N : 1, sizeof(int));
    int *queue = malloc(sizeof(int) * (N > 0 ? N : 1));
    int nfg = 0, nbg = 0, outer_bg = -1;
    const int d8x[8] = {1,-1,0,0,1,1,-1,-1}, d8y[8] = {0,0,1,-1,1,-1,1,-1};
    const int d4x[4] = {1,-1,0,0}, d4y[4] = {0,0,1,-1};
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            size_t idx = (size_t)y * cols + x;
            int isfg = get_elem(s, y, x, 0) != 0;
            if (isfg && !fg[idx]) {
                nfg++;
                int qh = 0, qt = 0;
                queue[qt++] = (int)idx; fg[idx] = nfg;
                while (qh < qt) {
                    int cur = queue[qh++], cx = cur % cols, cy = cur / cols;
                    for (int k = 0; k < 8; k++) {
                        int nx = cx + d8x[k], ny = cy + d8y[k];
                        if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                        size_t ni = (size_t)ny * cols + nx;
                        if (!fg[ni] && get_elem(s, ny, nx, 0) != 0) { fg[ni] = nfg; queue[qt++] = (int)ni; }
                    }
                }
            } else if (!isfg && !bg[idx]) {
                nbg++;
                int qh = 0, qt = 0;
                queue[qt++] = (int)idx; bg[idx] = nbg;
                while (qh < qt) {
                    int cur = queue[qh++], cx = cur % cols, cy = cur / cols;
                    for (int k = 0; k < 4; k++) {
                        int nx = cx + d4x[k], ny = cy + d4y[k];
                        if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                        size_t ni = (size_t)ny * cols + nx;
                        if (!bg[ni] && get_elem(s, ny, nx, 0) == 0) { bg[ni] = nbg; queue[qt++] = (int)ni; }
                    }
                }
            }
        }
    for (int x = 0; x < cols; x++) {
        if (bg[x]) outer_bg = bg[x];
        if (bg[(size_t)(rows - 1) * cols + x]) outer_bg = bg[(size_t)(rows - 1) * cols + x];
    }
    for (int y = 0; y < rows; y++) {
        if (bg[(size_t)y * cols]) outer_bg = bg[(size_t)y * cols];
        if (bg[(size_t)y * cols + cols - 1]) outer_bg = bg[(size_t)y * cols + cols - 1];
    }
    /* unified nodes: 0..nfg-1 fg, nfg..nfg+nbg-1 bg; root = outer bg node or virtual */
    int nnodes = nfg + nbg;
    int *node_parent = malloc(sizeof(int) * (nnodes > 0 ? nnodes : 1));
    int *node_depth = calloc(nnodes > 0 ? nnodes : 1, sizeof(int));
    char *node_seen = calloc(nnodes > 0 ? nnodes : 1, 1);
    int root_node = outer_bg > 0 ? (nfg + outer_bg - 1) : -1;
    /* adjacency via BFS over component graph built on the fly */
    if (root_node >= 0) { node_parent[root_node] = -2; node_depth[root_node] = 0; node_seen[root_node] = 1; }
    int *stack = malloc(sizeof(int) * (nnodes + 1));
    int sp = 0;
    if (root_node >= 0) stack[sp++] = root_node;
    else {
        /* virtual root: all fg comps touching border are depth 1 (handled via neighbors below);
           seed BFS with bg comps adjacent to border fg by marking fg border comps depth1 */
        for (int y = 0; y < rows; y++)
            for (int x = 0; x < cols; x += cols - 1 > 0 ? cols - 1 : 0) {
                int f = fg[(size_t)y * cols + x];
                if (f && !node_seen[f - 1]) { node_seen[f - 1] = 1; node_parent[f - 1] = -1; node_depth[f - 1] = 1; stack[sp++] = f - 1; }
            }
        for (int x = 0; x < cols; x++) {
            int f1 = fg[x], f2 = rows ? fg[(size_t)(rows - 1) * cols + x] : 0;
            if (f1 && !node_seen[f1 - 1]) { node_seen[f1 - 1] = 1; node_parent[f1 - 1] = -1; node_depth[f1 - 1] = 1; stack[sp++] = f1 - 1; }
            if (f2 && !node_seen[f2 - 1]) { node_seen[f2 - 1] = 1; node_parent[f2 - 1] = -1; node_depth[f2 - 1] = 1; stack[sp++] = f2 - 1; }
        }
        if (sp == 0 && nfg > 0) { /* single fg comp filling image without border bg */
            node_seen[0] = 1; node_parent[0] = -1; node_depth[0] = 1; stack[sp++] = 0;
        }
    }
    while (sp > 0) {
        int node = stack[--sp];
        int isfg_node = node < nfg;
        int comp = isfg_node ? node + 1 : node - nfg + 1;
        /* find neighbor comps by scanning pixels of this comp (recompute via label scan is O(N*nodes);
           instead collect adjacency in one pass below) */
        (void)isfg_node; (void)comp;
        break; /* replaced by adjacency pass below */
    }
    /* adjacency lists */
    int *fg_bg_first = NULL; (void)fg_bg_first;
    typedef struct { int a, b; } Edge;
    Edge *edges = malloc(sizeof(Edge) * (size_t)(N > 0 ? N : 1));
    int nedge = 0;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            size_t idx = (size_t)y * cols + x;
            if (fg[idx])
                for (int k = 0; k < 4; k++) {
                    int nx = x + d4x[k], ny = y + d4y[k];
                    if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
                    int b = bg[(size_t)ny * cols + nx];
                    if (b) { edges[nedge++] = (Edge){fg[idx] - 1, nfg + b - 1}; }
                }
        }
    /* BFS/DFS from root(s) over edges */
    if (root_node >= 0 && sp == 0) stack[sp++] = root_node;
    while (sp > 0) {
        int node = stack[--sp];
        for (int i = 0; i < nedge; i++) {
            int other = edges[i].a == node ? edges[i].b : edges[i].b == node ? edges[i].a : -1;
            if (other >= 0 && !node_seen[other]) {
                node_seen[other] = 1;
                node_parent[other] = node;
                node_depth[other] = node_depth[node] + 1;
                stack[sp++] = other;
            }
        }
    }
    /* unreached nodes (shouldn't happen): parent -1 depth 1 */
    for (int i = 0; i < nnodes; i++)
        if (!node_seen[i]) { node_seen[i] = 1; node_parent[i] = -1; node_depth[i] = (i < nfg) ? 1 : 2; }
    /* build contours */
    Contour *conts = malloc(sizeof(Contour) * (size_t)(nfg + nbg + 1));
    int ncont = 0;
    for (int f = 1; f <= nfg; f++) {
        int sx = -1, sy = -1;
        for (size_t i = 0; i < (size_t)N && sx < 0; i++)
            if (fg[i] == f) { sx = (int)(i % cols); sy = (int)(i / cols); }
        if (sx < 0) continue;
        int npts;
        IPt *pts = moore_trace(fg, cols, rows, f, sx, sy, 4 /*W*/, &npts);
        if (method == 2) pts = approx_simple(pts, npts, &npts);
        conts[ncont++] = (Contour){pts, npts, 0, f, 0, sy, sx, (f - 1 < nnodes ? node_parent[f - 1] : -1),
                                   (f - 1 < nnodes ? node_depth[f - 1] : 1)};
    }
    for (int b = 1; b <= nbg; b++) {
        if (b == outer_bg) continue;
        int hx = -1, hy = -1;
        for (size_t i = 0; i < (size_t)N && hx < 0; i++)
            if (bg[i] == b) { hx = (int)(i % cols); hy = (int)(i / cols); }
        if (hx < 0 || hy == 0) continue;
        int surrounding = fg[(size_t)(hy - 1) * cols + hx];
        if (!surrounding) continue;
        int npts;
        IPt *pts = moore_trace(fg, cols, rows, surrounding, hx, hy - 1, 2 /*S*/, &npts);
        if (method == 2) pts = approx_simple(pts, npts, &npts);
        int bg_node = nfg + b - 1;
        conts[ncont++] = (Contour){pts, npts, 1, surrounding, b, hy, hx,
                                   bg_node < nnodes ? node_parent[bg_node] : -1,
                                   bg_node < nnodes ? node_depth[bg_node] : 2};
    }
    /* map (kind,comp) -> contour index for hierarchy building */
    qsort(conts, ncont, sizeof(Contour), cmp_contour);
    /* tree parent contour index per contour (before mode filtering) */
    int *tree_parent = malloc(sizeof(int) * (ncont > 0 ? ncont : 1));
    for (int i = 0; i < ncont; i++) {
        tree_parent[i] = -1;
        if (conts[i].kind == 0) {
            int pnode = conts[i].parent_node;
            if (pnode >= nfg) { /* parent bg (non-root): its hole contour */
                int b = pnode - nfg + 1;
                for (int j = 0; j < ncont; j++)
                    if (conts[j].kind == 1 && conts[j].bg_comp == b) { tree_parent[i] = j; break; }
            }
        } else {
            for (int j = 0; j < ncont; j++)
                if (conts[j].kind == 0 && conts[j].fg_comp == conts[i].fg_comp) { tree_parent[i] = j; break; }
        }
    }
    /* mode filtering: keep[i], final_parent[i] in kept-index space */
    char *keep = calloc(ncont > 0 ? ncont : 1, 1);
    int *final_parent = malloc(sizeof(int) * (ncont > 0 ? ncont : 1));
    for (int i = 0; i < ncont; i++) {
        final_parent[i] = -1;
        if (mode == 0) { /* RETR_EXTERNAL */
            if (conts[i].kind == 0 && conts[i].depth == 1) keep[i] = 1;
        } else if (mode == 2) { /* LIST */
            keep[i] = 1;
        } else if (mode == 3) { /* CCOMP */
            keep[i] = 1;
            if (conts[i].kind == 1) final_parent[i] = tree_parent[i];
        } else if (mode == 4) { /* TREE */
            keep[i] = 1;
            final_parent[i] = tree_parent[i];
        } else {
            fprintf(stderr, "[cv] findContours mode %d unsupported (Phase 4b)\n", mode);
            abort();
        }
    }
    int *remap_idx = malloc(sizeof(int) * (ncont > 0 ? ncont : 1));
    int kept = 0;
    for (int i = 0; i < ncont; i++) remap_idx[i] = keep[i] ? kept++ : -1;
    int *hier = calloc((size_t)(kept > 0 ? kept : 1) * 4, sizeof(int));
    for (int i = 0; i < kept * 4; i++) hier[i] = -1;
    /* next/prev among siblings (same final parent), child = first child */
    for (int i = 0; i < ncont; i++) {
        if (!keep[i]) continue;
        int ni = remap_idx[i];
        int fp = final_parent[i];
        int nfp = (fp >= 0 && keep[fp]) ? remap_idx[fp] : -1;
        if (nfp >= 0) hier[ni * 4 + 3] = nfp;
        /* find previous sibling: largest kept index < ni with same final parent */
        for (int j = i - 1; j >= 0; j--) {
            if (!keep[j]) continue;
            int fj = final_parent[j];
            int nfj = (fj >= 0 && keep[fj]) ? remap_idx[fj] : -1;
            if (nfj == nfp) {
                hier[ni * 4 + 1] = remap_idx[j];
                hier[remap_idx[j] * 4 + 0] = ni;
                break;
            }
        }
        if (nfp >= 0 && hier[nfp * 4 + 2] == -1) hier[nfp * 4 + 2] = ni;
    }
    /* write contours guest vector<vector<Point>> */
    uint64_t vec_obj = unwrap(c->x[1], "findContours contours");
    uint64_t arr = kept ? cs_guest_alloc((uint64_t)kept * 24, 16) : 0;
    int out_i = 0;
    for (int i = 0; i < ncont; i++) {
        if (!keep[i]) continue;
        uint64_t inner = cs_guest_alloc((uint64_t)(conts[i].n > 0 ? conts[i].n : 1) * 8, 16);
        for (int k = 0; k < conts[i].n; k++) {
            *(int32_t *)(cs_mem + inner + (uint64_t)k * 8) = conts[i].pts[k].x + offx;
            *(int32_t *)(cs_mem + inner + (uint64_t)k * 8 + 4) = conts[i].pts[k].y + offy;
        }
        uint64_t slot = arr + (uint64_t)out_i * 24;
        *(uint64_t *)(cs_mem + slot) = inner;
        *(uint64_t *)(cs_mem + slot + 8) = inner + (uint64_t)conts[i].n * 8;
        *(uint64_t *)(cs_mem + slot + 16) = inner + (uint64_t)conts[i].n * 8;
        out_i++;
    }
    if (vec_obj) {
        *(uint64_t *)(cs_mem + vec_obj) = arr;
        *(uint64_t *)(cs_mem + vec_obj + 8) = arr + (uint64_t)kept * 24;
        *(uint64_t *)(cs_mem + vec_obj + 16) = arr + (uint64_t)kept * 24;
    }
    /* hierarchy output */
    if (c->x[2] && c->x[2] < guest_mem_size) {
        uint64_t hm = unwrap(c->x[2], "findContours hierarchy");
        if (hm) {
            mat_create(hm, kept, 4, 4); /* CV_32SC1 */
            GMat *h = gm(hm);
            if (kept) {
                for (int i = 0; i < kept; i++)
                    for (int k = 0; k < 4; k++) set_elem(h, i, k, 0, hier[i * 4 + k]);
            }
        }
    }
    for (int i = 0; i < ncont; i++) free(conts[i].pts);
    free(conts); free(tree_parent); free(final_parent); free(keep); free(remap_idx); free(hier);
    free(fg); free(bg); free(queue); free(node_parent); free(node_depth); free(node_seen);
    free(stack); free(edges);
    (void)root_node;
    return 1;
}

static int do_flood_fill(Cpu *c, int with_mask) {
    uint64_t img_wrap = c->x[0];
    uint64_t mask_a = 0, reg_seed, reg_newval, reg_rect = 0, reg_lo, reg_up;
    int flags;
    if (with_mask) {
        mask_a = unwrap(c->x[1], "floodFill mask");
        reg_seed = c->x[2]; reg_newval = c->x[3]; reg_rect = c->x[4];
        reg_lo = c->x[5]; reg_up = c->x[6]; flags = (int32_t)(uint32_t)c->x[7];
    } else {
        reg_seed = c->x[1]; reg_newval = c->x[2]; reg_rect = c->x[3];
        reg_lo = c->x[4]; reg_up = c->x[5]; flags = (int32_t)(uint32_t)c->x[6];
    }
    GMat *img = gm(unwrap(img_wrap, "floodFill image"));
    int32_t sx, sy; read_int_pair(reg_seed, &sx, &sy);
    double newval[4] = {0,0,0,0}, lo[4] = {0,0,0,0}, up[4] = {0,0,0,0};
    if (reg_newval) read_scalar(reg_newval, newval);
    if (reg_lo) read_scalar(reg_lo, lo);
    if (reg_up) read_scalar(reg_up, up);
    int fixed = (flags & (1 << 16)) != 0;
    int mask_only = (flags & (1 << 17)) != 0;
    int conn8 = (flags & 255) == 8;
    int mask_value = (flags >> 8) & 255;
    if (!mask_value) mask_value = 255;
    int rows = img->rows, cols = img->cols, cn = gcn(img);
    if (sx < 0 || sy < 0 || sx >= cols || sy >= rows) { c->x[0] = 0; return 1; }
    double *orig = snapshot(img);
    double seedv[4] = {0,0,0,0};
    for (int ch = 0; ch < cn; ch++) seedv[ch] = snap_at(orig, cols, cn, sy, sx, ch);
    char *vis = calloc((size_t)rows * cols, 1);
    int *queue = malloc(sizeof(int) * (size_t)(rows * cols > 0 ? rows * cols : 1));
    int qh = 0, qt = 0, count = 0;
    int mnx = sx, mxx = sx, mny = sy, mxy = sy;
    queue[qt++] = sy * cols + sx;
    vis[(size_t)sy * cols + sx] = 1;
    const int dx8[8] = {1,-1,0,0,1,1,-1,-1}, dy8[8] = {0,0,1,-1,1,-1,1,-1};
    while (qh < qt) {
        int cur = queue[qh++];
        int cx = cur % cols, cy = cur / cols;
        count++;
        if (cx < mnx) mnx = cx;
        if (cx > mxx) mxx = cx;
        if (cy < mny) mny = cy;
        if (cy > mxy) mxy = cy;
        if (!mask_only)
            for (int ch = 0; ch < cn; ch++) set_elem(img, cy, cx, ch, newval[ch]);
        if (mask_a) set_elem(gm(mask_a), cy + 1, cx + 1, 0, mask_value);
        int lim = conn8 ? 8 : 4;
        for (int k = 0; k < lim; k++) {
            int nx = cx + dx8[k], ny = cy + dy8[k];
            if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
            size_t ni = (size_t)ny * cols + nx;
            if (vis[ni]) continue;
            int ok = 1;
            for (int ch = 0; ch < cn; ch++) {
                double ref = fixed ? seedv[ch] : snap_at(orig, cols, cn, cy, cx, ch);
                double diff = snap_at(orig, cols, cn, ny, nx, ch) - ref;
                if (diff < -lo[ch] || diff > up[ch]) { ok = 0; break; }
            }
            if (!ok) continue;
            vis[ni] = 1;
            queue[qt++] = (int)ni;
        }
    }
    if (reg_rect) {
        *(int32_t *)(cs_mem + reg_rect) = mnx;
        *(int32_t *)(cs_mem + reg_rect + 4) = mny;
        *(int32_t *)(cs_mem + reg_rect + 8) = (count ? mxx - mnx + 1 : 0);
        *(int32_t *)(cs_mem + reg_rect + 12) = (count ? mxy - mny + 1 : 0);
    }
    free(orig); free(vis); free(queue);
    c->x[0] = (uint64_t)count;
    return 1;
}

static int do_inpaint(Cpu *c) {
    GMat *s = gm(unwrap(c->x[0], "inpaint src"));
    GMat *mask = gm(unwrap(c->x[1], "inpaint mask"));
    int rows = s->rows, cols = s->cols, cn = gcn(s);
    double *buf = snapshot(s);
    char *known = malloc((size_t)rows * cols);
    int *queue = malloc(sizeof(int) * (size_t)(rows * cols > 0 ? rows * cols : 1));
    int qh = 0, qt = 0;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++) {
            size_t i = (size_t)y * cols + x;
            known[i] = get_elem(mask, y, x, 0) == 0;
            if (known[i]) queue[qt++] = (int)i;
        }
    const int dx4[4] = {1,-1,0,0}, dy4[4] = {0,0,1,-1};
    /* BFS layers inward: each unknown filled by mean of known 4-neighbors when first reached */
    int *layer = queue, lh = 0, lt = qt;
    (void)qh; (void)qt;
    size_t total_unknown = 0;
    for (size_t i = 0; i < (size_t)rows * cols; i++) if (!known[i]) total_unknown++;
    size_t filled = 0;
    while (filled < total_unknown) {
        int progress = lt - lh;
        if (progress <= 0) break; /* mask covers everything reachable */
        int cur = layer[lh++];
        int cx = cur % cols, cy = cur / cols;
        for (int k = 0; k < 4; k++) {
            int nx = cx + dx4[k], ny = cy + dy4[k];
            if (nx < 0 || ny < 0 || nx >= cols || ny >= rows) continue;
            size_t ni = (size_t)ny * cols + nx;
            if (known[ni]) continue;
            double acc[4] = {0,0,0,0};
            int cnt = 0;
            for (int kk = 0; kk < 4; kk++) {
                int ax2 = nx + dx4[kk], ay2 = ny + dy4[kk];
                if (ax2 < 0 || ay2 < 0 || ax2 >= cols || ay2 >= rows) continue;
                if (!known[(size_t)ay2 * cols + ax2]) continue;
                cnt++;
                for (int ch = 0; ch < cn; ch++) acc[ch] += snap_at(buf, cols, cn, ay2, ax2, ch);
            }
            if (cnt) {
                known[ni] = 1;
                filled++;
                for (int ch = 0; ch < cn; ch++)
                    buf[ni * cn + ch] = acc[ch] / cnt;
                layer[lt++] = (int)ni;
            }
        }
    }
    uint64_t da = out_mat(c->x[2], rows, cols, gtype(s));
    GMat *d = gm(da);
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < cols; x++)
            for (int ch = 0; ch < cn; ch++)
                set_elem(d, y, x, ch, snap_at(buf, cols, cn, y, x, ch));
    free(buf); free(known); free(queue);
    return 1;
}

static int do_svd_compute(Cpu *c) {
    GMat *a = gm(unwrap(c->x[0], "SVD A"));
    int m = a->rows, n = a->cols;
    int flags = (int32_t)(uint32_t)c->x[4];
    int no_uv = (flags & 1) != 0, full_uv = (flags & 2) != 0;
    double *A = snapshot(a); /* row-major m x n, cn must be 1 */
    if (gcn(a) != 1) { fprintf(stderr, "[cv] SVD expects single-channel\n"); abort(); }
    int transposed = 0;
    double *W = A;
    int M = m, N = n;
    if (m < n) { /* work on transpose: At = Ut S Vt', A = V S Ut' */
        double *T = malloc(sizeof(double) * (size_t)m * n);
        for (int i = 0; i < m; i++)
            for (int j = 0; j < n; j++) T[(size_t)j * m + i] = A[(size_t)i * n + j];
        free(W); W = T; M = n; N = m; transposed = 1;
    }
    /* one-sided Jacobi on columns of W (M x N, M>=N) */
    double *V = calloc((size_t)N * N, sizeof(double));
    for (int i = 0; i < N; i++) V[(size_t)i * N + i] = 1;
    for (int sweep = 0; sweep < 60; sweep++) {
        int off = 0;
        for (int p = 0; p < N; p++)
            for (int q = p + 1; q < N; q++) {
                double alpha = 0, beta = 0, gamma = 0;
                for (int i = 0; i < M; i++) {
                    double wp = W[(size_t)i * N + p], wq = W[(size_t)i * N + q];
                    alpha += wp * wp; beta += wq * wq; gamma += wp * wq;
                }
                if (fabs(gamma) <= 1e-15 * sqrt(alpha * beta) || alpha == 0 || beta == 0) continue;
                off = 1;
                double tau = (beta - alpha) / (2 * gamma);
                double t = (tau >= 0 ? 1.0 : -1.0) / (fabs(tau) + sqrt(1 + tau * tau));
                double cs = 1 / sqrt(1 + t * t), sn = cs * t;
                for (int i = 0; i < M; i++) {
                    double wp = W[(size_t)i * N + p], wq = W[(size_t)i * N + q];
                    W[(size_t)i * N + p] = cs * wp - sn * wq;
                    W[(size_t)i * N + q] = sn * wp + cs * wq;
                }
                for (int i = 0; i < N; i++) {
                    double vp = V[(size_t)i * N + p], vq = V[(size_t)i * N + q];
                    V[(size_t)i * N + p] = cs * vp - sn * vq;
                    V[(size_t)i * N + q] = sn * vp + cs * vq;
                }
            }
        if (!off) break;
    }
    double *sigma = malloc(sizeof(double) * N);
    for (int j = 0; j < N; j++) {
        double s2 = 0;
        for (int i = 0; i < M; i++) { double v = W[(size_t)i * N + j]; s2 += v * v; }
        sigma[j] = sqrt(s2);
    }
    /* sort descending */
    for (int i = 0; i < N; i++)
        for (int j = i + 1; j < N; j++)
            if (sigma[j] > sigma[i]) {
                double ts = sigma[i]; sigma[i] = sigma[j]; sigma[j] = ts;
                for (int r = 0; r < M; r++) { double t = W[(size_t)r * N + i]; W[(size_t)r * N + i] = W[(size_t)r * N + j]; W[(size_t)r * N + j] = t; }
                for (int r = 0; r < N; r++) { double t = V[(size_t)r * N + i]; V[(size_t)r * N + i] = V[(size_t)r * N + j]; V[(size_t)r * N + j] = t; }
            }
    int K = N; /* min(m,n) */
    /* thin U (M x K): W columns normalized */
    double *U = calloc((size_t)M * K, sizeof(double));
    for (int j = 0; j < K; j++) {
        if (sigma[j] > 1e-14) {
            for (int i = 0; i < M; i++) U[(size_t)i * K + j] = W[(size_t)i * N + j] / sigma[j];
        } else {
            /* orthonormal completion against previous columns */
            for (int trial = 0; trial < M && sigma[j] <= 1e-14; trial++) {
                double *col = calloc(M, sizeof(double));
                col[trial] = 1;
                for (int prev = 0; prev <= j; prev++) {
                    double dot = 0;
                    for (int i = 0; i < M; i++) dot += col[i] * U[(size_t)i * K + prev];
                    for (int i = 0; i < M; i++) col[i] -= dot * U[(size_t)i * K + prev];
                }
                double norm = 0;
                for (int i = 0; i < M; i++) norm += col[i] * col[i];
                norm = sqrt(norm);
                if (norm > 1e-10) {
                    for (int i = 0; i < M; i++) U[(size_t)i * K + j] = col[i] / norm;
                    break;
                }
                free(col);
            }
        }
    }
    /* Outputs (depth = input depth) */
    int odepth = gdepth(a);
    int otype1 = odepth;
    if (!no_uv) {
        uint64_t wa = out_mat(c->x[1], K, 1, otype1);
        GMat *wm = gm(wa);
        for (int i = 0; i < K; i++) set_elem(wm, i, 0, 0, sigma[i]);
    }
    /* map (U,V) back through possible transpose */
    double *Uout, *Vtout;
    int Urows, Ucols, Vtrows, Vtcols;
    if (!transposed) {
        Uout = U; Urows = M; Ucols = full_uv ? M : K;
        double *Vt = calloc((size_t)(full_uv ? N : K) * N, sizeof(double));
        for (int i = 0; i < (full_uv ? N : K); i++)
            for (int j = 0; j < N; j++) Vt[(size_t)i * N + j] = V[(size_t)j * N + i];
        /* FULL_UV: V already N x N square orthonormal ✓; U needs completion to M cols handled below */
        Vtout = Vt; Vtrows = full_uv ? N : K; Vtcols = N;
    } else {
        /* A = V * S * U^T : Uout = V (N x K -> m x K), Vt = U^T (K x M -> K x n) */
        Uout = V; Urows = N; Ucols = full_uv ? N : K;
        double *Vt = calloc((size_t)(full_uv ? M : K) * M, sizeof(double));
        for (int i = 0; i < (full_uv ? M : K); i++)
            for (int j = 0; j < M; j++) {
                if (i < K) Vt[(size_t)i * M + j] = U[(size_t)j * K + i];
                else Vt[(size_t)i * M + j] = (i == j) ? 1 : 0; /* crude completion for FULL (rare) */
            }
        Vtout = Vt; Vtrows = full_uv ? M : K; Vtcols = M;
    }
    if (!no_uv) {
        uint64_t ua = out_mat(c->x[2], Urows, Ucols, otype1);
        GMat *um = gm(ua);
        for (int i = 0; i < Urows; i++)
            for (int j = 0; j < Ucols; j++) {
                double v = 0;
                if (j < K && Urows == M && !transposed) v = U[(size_t)i * K + j];
                else if (j < K && transposed) v = V[(size_t)i * N + j];
                else if (i == j) v = 1; /* FULL completion fallback (diagonal) */
                set_elem(um, i, j, 0, v);
            }
        uint64_t va = out_mat(c->x[3], Vtrows, Vtcols, otype1);
        GMat *vm = gm(va);
        for (int i = 0; i < Vtrows; i++)
            for (int j = 0; j < Vtcols; j++)
                set_elem(vm, i, j, 0, Vtout[(size_t)i * Vtcols + j]);
        free(Vtout);
    }
    free(W); free(V); free(sigma); free(U);
    return 1;
}

static int do_imread(Cpu *c) {
    char path[1024];
    read_cvstring(c->x[0], path, sizeof path);
    int flags = (int32_t)(uint32_t)c->x[1];
    uint64_t dst = c->x[8];
    int req = 0; /* unchanged */
    if (flags == 0) req = 1;
    else if (flags == 1) req = 3;
    int w = 0, h = 0, comp = 0;
    unsigned char *data = stbi_load(path, &w, &h, &comp, req);
    if (!data) { /* empty Mat */
        mat_create(dst, 0, 0, 0);
        gm(dst)->flags = (int32_t)MAGIC_VAL;
        return 1;
    }
    int nch = req ? req : comp;
    int type = (nch == 1 ? 0 : nch == 3 ? 16 : 24);
    mat_create(dst, h, w, type);
    GMat *d = gm(dst);
    memcpy(cs_mem + d->data, data, (size_t)w * h * nch);
    stbi_image_free(data);
    return 1;
}

static int do_imwrite(Cpu *c) {
    char path[1024];
    read_cvstring(c->x[0], path, sizeof path);
    GMat *s = gm(unwrap(c->x[1], "imwrite img"));
    int cn = gcn(s);
    if (gdepth(s) != 0) { fprintf(stderr, "[cv] imwrite non-8U unsupported (Phase 4b)\n"); abort(); }
    unsigned char *buf = malloc((size_t)s->rows * s->cols * cn);
    for (int y = 0; y < s->rows; y++)
        for (int x = 0; x < s->cols; x++)
            for (int ch = 0; ch < cn; ch++)
                buf[((size_t)y * s->cols + x) * cn + ch] = (unsigned char)llround(get_elem(s, y, x, ch));
    int ok;
    const char *dot = strrchr(path, '.');
    if (dot && (!strcmp(dot, ".png") || !strcmp(dot, ".PNG")))
        ok = stbi_write_png(path, s->cols, s->rows, cn, buf, s->cols * cn);
    else if (dot && (!strcmp(dot, ".jpg") || !strcmp(dot, ".jpeg") || !strcmp(dot, ".JPG")))
        ok = stbi_write_jpg(path, s->cols, s->rows, cn, buf, 92);
    else if (dot && (!strcmp(dot, ".bmp") || !strcmp(dot, ".BMP")))
        ok = stbi_write_bmp(path, s->cols, s->rows, cn, buf);
    else
        ok = stbi_write_png(path, s->cols, s->rows, cn, buf, s->cols * cn);
    free(buf);
    c->x[0] = ok ? 1 : 0;
    return 1;
}

