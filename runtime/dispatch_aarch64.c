/* PLT import dispatch for recompiled AArch64 libs (Phase 3).
 *
 * Generated code branches to PLT stubs for preemptible calls; call_import()
 * resolves plt addr -> symbol (plt_map_<lib>.h, selected with -DCS_PLT_MAP):
 *   - symbol defined in same lib  -> call_target(defval)  (intra-lib PLT)
 *   - AndroidBitmap_*             -> guest-arena bitmap registry below
 *   - __android_log_*             -> stderr
 *   - malloc/free family          -> guest arena allocator (pointers are offsets)
 *   - libc string/mem + libm      -> host forwards on guest pointers
 *   - pthread_* (single-threaded) -> no-ops / pthread_once via call_target
 *   - anything else (cv::, MNN/CVNN, libc++ ...) -> abort with symbol name (Phase 4)
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dispatch_aarch64.h"
#include "mem_aarch64.h"
#include "cv_shim.h"
#include "std_shim.h"

#ifndef CS_PLT_MAP
#define CS_PLT_MAP "plt_map_magic.h"
#endif
#include CS_PLT_MAP

#ifdef CS_MULTI_LIB
#include "plt_map_cvnn.h"
#include "exports_cvnn.h"
#include "plt_map_mnn.h"
#include "exports_mnn.h"
#include "plt_map_ncnn.h"
#include "exports_ncnn.h"
#include "exports_magic.h"
#include "plt_map_ocv.h"
#include "exports_ocv.h"
#define CVNN_GUEST_BASE 0x800000ull
#define MNN_GUEST_BASE 0x1000000ull
#define NCNN_GUEST_BASE 0x1800000ull
#define OCV_GUEST_BASE 0x4000000ull
extern void magic_call_target(Cpu *c, uint8_t *mem, uint64_t target);
extern void cvnn_call_target(Cpu *c, uint8_t *mem, uint64_t target);
extern void mnn_call_target(Cpu *c, uint8_t *mem, uint64_t target);
extern void ncnn_call_target(Cpu *c, uint8_t *mem, uint64_t target);
extern void ocv_call_target(Cpu *c, uint8_t *mem, uint64_t target);

typedef struct { uint64_t plt; const char *sym; uint64_t defval; } CsPltEntry;
typedef struct { const char *sym; uint64_t defval; } CsExportEntry;
typedef struct {
    uint64_t base, plt_lo, plt_hi;
    const CsPltEntry *plt_map; unsigned plt_count;
    const CsExportEntry *exports; unsigned exports_count;
    void (*call_target_fn)(Cpu *, uint8_t *, uint64_t);
} CsLib;

static const CsLib cs_libs[] = {
    {0x0ull, PLT_RANGE_START, PLT_RANGE_END,
     (const CsPltEntry *)plt_map, plt_map_count,
     (const CsExportEntry *)magic_exports, magic_exports_count, magic_call_target},
    {CVNN_GUEST_BASE, cvnn_PLT_RANGE_START, cvnn_PLT_RANGE_END,
     (const CsPltEntry *)cvnn_plt_map, cvnn_plt_map_count,
     (const CsExportEntry *)cvnn_exports, cvnn_exports_count, cvnn_call_target},
    {MNN_GUEST_BASE, mnn_PLT_RANGE_START, mnn_PLT_RANGE_END,
     (const CsPltEntry *)mnn_plt_map, mnn_plt_map_count,
     (const CsExportEntry *)mnn_exports, mnn_exports_count, mnn_call_target},
    {NCNN_GUEST_BASE, ncnn_PLT_RANGE_START, ncnn_PLT_RANGE_END,
     (const CsPltEntry *)ncnn_plt_map, ncnn_plt_map_count,
     (const CsExportEntry *)ncnn_exports, ncnn_exports_count, ncnn_call_target},
    {OCV_GUEST_BASE, ocv_PLT_RANGE_START, ocv_PLT_RANGE_END,
     (const CsPltEntry *)ocv_plt_map, ocv_plt_map_count,
     (const CsExportEntry *)ocv_exports, ocv_exports_count, ocv_call_target},
};
#define CS_NLIBS (sizeof(cs_libs) / sizeof(cs_libs[0]))

static const CsLib *cs_lib_for_plt(uint64_t plt) {
    for (unsigned i = 0; i < CS_NLIBS; i++)
        if (plt >= cs_libs[i].base + cs_libs[i].plt_lo && plt < cs_libs[i].base + cs_libs[i].plt_hi)
            return &cs_libs[i];
    return NULL;
}
static const CsLib *cs_lib_for_addr(uint64_t a) {
    const CsLib *best = &cs_libs[0];
    for (unsigned i = 1; i < CS_NLIBS; i++)
        if (a >= cs_libs[i].base) best = &cs_libs[i];
    return best;
}
static const CsPltEntry *cs_find_plt(const CsLib *lib, uint64_t key) {
    unsigned lo = 0, hi = lib->plt_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (lib->plt_map[mid].plt < key) lo = mid + 1; else hi = mid;
    }
    return (lo < lib->plt_count && lib->plt_map[lo].plt == key) ? &lib->plt_map[lo] : NULL;
}

/* Unprefixed router used by pthread_once / guest thread entry (std_shim). */
void call_target(Cpu *c, uint8_t *mem, uint64_t target) {
    cs_lib_for_addr(target)->call_target_fn(c, mem, target);
}
#endif

uint64_t guest_mem_size;
Cpu *cs_cpu;
uint8_t *cs_mem;
uint64_t cs_arena_start, cs_arena_size;

void guest_fault(uint64_t addr, int write) {
    fprintf(stderr, "[guest] fault addr=0x%llx write=%d (mem_size=0x%llx)\n",
            (unsigned long long)addr, write, (unsigned long long)guest_mem_size);
    abort();
}

/* ---------------- guest arena allocator (bump + freelist, 16B header) ---- */
static uint64_t arena_bump;
static uint64_t free_head; /* guest addr of first free block; block: [next,size] */

void cs_dispatch_init(uint8_t *mem, uint64_t mem_size, uint64_t arena_start) {
    cs_mem = mem;
    cs_cpu = NULL;
    guest_mem_size = mem_size;
    cs_arena_start = arena_start;
    cs_arena_size = mem_size - arena_start;
    arena_bump = arena_start;
    free_head = 0;
}

uint64_t cs_guest_alloc_locked(uint64_t size, uint64_t align);
static volatile int arena_lock;
static void arena_acquire(void) { while (__sync_lock_test_and_set(&arena_lock, 1)) { } __sync_synchronize(); }
static void arena_release(void) { __sync_synchronize(); __sync_lock_release(&arena_lock); }

uint64_t cs_guest_alloc(uint64_t size, uint64_t align) {
    arena_acquire();
    uint64_t r = cs_guest_alloc_locked(size, align);
    arena_release();
    return r;
}

uint64_t cs_guest_alloc_locked(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    size = (size + 15) & ~(uint64_t)15;
    uint64_t prev = 0, cur = free_head;
    while (cur) {
        uint64_t bsz = *(uint64_t *)(cs_mem + cur + 8);
        if (bsz >= size + 16) {
            uint64_t nxt = *(uint64_t *)(cs_mem + cur);
            if (prev) *(uint64_t *)(cs_mem + prev) = nxt; else free_head = nxt;
            *(uint64_t *)(cs_mem + cur + 8) = bsz;
            return cur + 16;
        }
        prev = cur;
        cur = *(uint64_t *)(cs_mem + cur);
    }
    uint64_t base = (arena_bump + align - 1) & ~(align - 1);
    uint64_t ptr = base + 16;
    if (ptr + size > cs_arena_start + cs_arena_size) {
        fprintf(stderr, "[guest] arena exhausted (want %llu)\n", (unsigned long long)size);
        abort();
    }
    *(uint64_t *)(cs_mem + base + 8) = size + 16;
    arena_bump = ptr + size;
    (void)align;
    return ptr;
}

void cs_guest_free(uint64_t ptr) {
    if (!ptr) return;
    arena_acquire();
    uint64_t base = ptr - 16;
    *(uint64_t *)(cs_mem + base) = free_head;
    free_head = base;
    arena_release();
}

static char *gp(uint64_t addr) { /* guest pointer -> host pointer, bounds-checked */
    if (addr >= guest_mem_size) {
        fprintf(stderr, "[guest] bad pointer 0x%llx\n", (unsigned long long)addr);
        abort();
    }
    return (char *)(cs_mem + addr);
}
static const char *gstr(uint64_t addr) { return gp(addr); }

/* ---------------- AndroidBitmap registry ---------------------------------- */
typedef struct { uint64_t token, pixels_guest; uint32_t w, h, stride; int32_t format; } BitmapReg;
static BitmapReg bitmaps[64];
static unsigned bitmap_count;

uint64_t cs_register_bitmap(const uint8_t *pixels, uint32_t w, uint32_t h,
                            uint32_t stride, int32_t format) {
    if (bitmap_count >= 64) { fprintf(stderr, "[dispatch] bitmap registry full\n"); abort(); }
    uint64_t token = cs_guest_alloc(sizeof(uint32_t) * 6, 16);
    uint64_t pix = cs_guest_alloc((uint64_t)stride * h, 16);
    memcpy(cs_mem + pix, pixels, (size_t)stride * h);
    bitmaps[bitmap_count++] = (BitmapReg){token, pix, w, h, stride, format};
    return token;
}

void cs_bitmap_copyback(uint64_t token, uint8_t *out_pixels) {
    for (unsigned i = 0; i < bitmap_count; i++)
        if (bitmaps[i].token == token) {
            memcpy(out_pixels, cs_mem + bitmaps[i].pixels_guest,
                   (size_t)bitmaps[i].stride * bitmaps[i].h);
            return;
        }
    fprintf(stderr, "[dispatch] copyback unknown token 0x%llx\n", (unsigned long long)token);
    abort();
}

static BitmapReg *find_bitmap(uint64_t token) {
    for (unsigned i = 0; i < bitmap_count; i++)
        if (bitmaps[i].token == token) return &bitmaps[i];
    return NULL;
}

/* ---------------- import implementations ---------------------------------- */
static void ret_x0(Cpu *c, uint64_t v) { c->x[0] = v; }
static float get_s(Cpu *c, int i) { uint32_t u = cpu_get_s(c, i); float f; memcpy(&f, &u, 4); return f; }
static void set_s(Cpu *c, int i, float f) { uint32_t u; memcpy(&u, &f, 4); cpu_set_s(c, i, u); }
static double get_d(Cpu *c, int i) { uint64_t u = cpu_get_d(c, i); double d; memcpy(&d, &u, 8); return d; }
static void set_d(Cpu *c, int i, double d) { uint64_t u; memcpy(&u, &d, 8); cpu_set_d(c, i, u); }

static int handle_import(Cpu *c, const char *sym) {
    if (cv_shim_handle(c, sym)) return 1;
    if (std_shim_handle(c, sym)) return 1;
    uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3];
    (void)a3;

    if (!strcmp(sym, "AndroidBitmap_getInfo")) {
        BitmapReg *b = find_bitmap(a1);
        if (!b) return -1;
        uint32_t *info = (uint32_t *)gp(a2); /* w,h,stride,format,flags */
        info[0] = b->w; info[1] = b->h; info[2] = b->stride; info[3] = (uint32_t)b->format; info[4] = 0;
        ret_x0(c, 0); return 1;
    }
    if (!strcmp(sym, "AndroidBitmap_lockPixels")) {
        BitmapReg *b = find_bitmap(a1);
        if (!b) return -1;
        *(uint64_t *)gp(a2) = b->pixels_guest;
        ret_x0(c, 0); return 1;
    }
    if (!strcmp(sym, "AndroidBitmap_unlockPixels")) { ret_x0(c, 0); return 1; }

    if (!strcmp(sym, "__android_log_print") || !strcmp(sym, "__android_log_write")) {
        /* format string in a2 (log_print) — substitute %d/%s/%u/%f from x3../d0.. */
        const char *fmt = gstr(a2);
        int gpi = 3, fpi = 0;
        fprintf(stderr, "[log] ");
        for (const char *p = fmt; *p; p++) {
            if (*p != '%') { fputc(*p, stderr); continue; }
            p++;
            if (*p == '%') { fputc('%', stderr); continue; }
            while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
            while (*p >= '0' && *p <= '9') p++;
            if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
            while (*p == 'l' || *p == 'h' || *p == 'z' || *p == 't' || *p == 'j') p++;
            if (*p == 's') {
                uint64_t sa = gpi < 8 ? c->x[gpi++] : 0;
                if (sa && sa < guest_mem_size) fputs((const char *)(cs_mem + sa), stderr);
            } else if (*p == 'd' || *p == 'i') {
                long long v = gpi < 8 ? (long long)(int64_t)c->x[gpi++] : 0;
                fprintf(stderr, "%lld", v);
            } else if (*p == 'u' || *p == 'x' || *p == 'X' || *p == 'o') {
                unsigned long long v = gpi < 8 ? (unsigned long long)c->x[gpi++] : 0;
                fprintf(stderr, *p == 'u' ? "%llu" : *p == 'x' ? "%llx" : *p == 'X' ? "%llX" : "%llo", v);
            } else if (*p == 'f' || *p == 'F' || *p == 'e' || *p == 'E' || *p == 'g' || *p == 'G') {
                uint64_t u = fpi < 8 ? cpu_get_d(c, fpi++) : 0;
                double dv; memcpy(&dv, &u, 8);
                fprintf(stderr, "%g", dv);
            } else if (*p == 'p') {
                unsigned long long v = gpi < 8 ? (unsigned long long)c->x[gpi++] : 0;
                fprintf(stderr, "0x%llx", v);
            } else if (*p == 'c') {
                int v = gpi < 8 ? (int)(int32_t)(uint32_t)c->x[gpi++] : 0;
                fputc(v, stderr);
            } else {
                fputc('%', stderr); fputc(*p, stderr);
            }
        }
        fputc('\n', stderr);
        ret_x0(c, 0); return 1;
    }

    if (!strcmp(sym, "malloc")) { ret_x0(c, cs_guest_alloc(a0, 16)); return 1; }
    if (!strcmp(sym, "calloc")) {
        uint64_t p = cs_guest_alloc(a0 * a1, 16);
        memset(cs_mem + p, 0, (size_t)(a0 * a1)); ret_x0(c, p); return 1;
    }
    if (!strcmp(sym, "realloc")) {
        if (!a0) { ret_x0(c, cs_guest_alloc(a1, 16)); return 1; }
        uint64_t p = cs_guest_alloc(a1, 16);
        uint64_t oldsz = *(uint64_t *)(cs_mem + a0 - 16 + 8);
        memcpy(cs_mem + p, cs_mem + a0, (size_t)((oldsz - 16 < a1) ? oldsz - 16 : a1));
        cs_guest_free(a0); ret_x0(c, p); return 1;
    }
    if (!strcmp(sym, "free")) { cs_guest_free(a0); return 1; }
    if (!strcmp(sym, "aligned_alloc") || !strcmp(sym, "memalign")) { ret_x0(c, cs_guest_alloc(a1, a0)); return 1; }
    if (!strcmp(sym, "posix_memalign")) {
        uint64_t p = cs_guest_alloc(a2, a1); /* (void** memptr, size_t alignment, size_t size) */
        *(uint64_t *)gp(a0) = p; ret_x0(c, 0); return 1;
    }
    if (!strcmp(sym, "strdup")) {
        size_t n = strlen(gstr(a0)) + 1; uint64_t p = cs_guest_alloc(n, 16);
        memcpy(cs_mem + p, gstr(a0), n); ret_x0(c, p); return 1;
    }

    if (!strcmp(sym, "memcpy")) { memcpy(gp(a0), gp(a1), (size_t)a2); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "memmove")) { memmove(gp(a0), gp(a1), (size_t)a2); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "memset")) { memset(gp(a0), (int)a1, (size_t)a2); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "memcmp")) { ret_x0(c, (uint64_t)(int64_t)memcmp(gp(a0), gp(a1), (size_t)a2)); return 1; }
    if (!strcmp(sym, "memchr")) { void *r = memchr(gp(a0), (int)a1, (size_t)a2); ret_x0(c, r ? (uint64_t)((char *)r - (char *)cs_mem) : 0); return 1; }
    if (!strcmp(sym, "strlen")) { ret_x0(c, strlen(gstr(a0))); return 1; }
    if (!strcmp(sym, "strcmp")) { ret_x0(c, (uint64_t)(int64_t)strcmp(gstr(a0), gstr(a1))); return 1; }
    if (!strcmp(sym, "strncmp")) { ret_x0(c, (uint64_t)(int64_t)strncmp(gstr(a0), gstr(a1), (size_t)a2)); return 1; }
    if (!strcmp(sym, "strcpy")) { strcpy(gp(a0), gstr(a1)); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "strncpy")) { strncpy(gp(a0), gstr(a1), (size_t)a2); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "strcat")) { strcat(gp(a0), gstr(a1)); ret_x0(c, a0); return 1; }
    if (!strcmp(sym, "strchr")) { char *r = strchr(gstr(a0), (int)a1); ret_x0(c, r ? (uint64_t)(r - (char *)cs_mem) : 0); return 1; }
    if (!strcmp(sym, "strrchr")) { char *r = strrchr(gstr(a0), (int)a1); ret_x0(c, r ? (uint64_t)(r - (char *)cs_mem) : 0); return 1; }
    if (!strcmp(sym, "strstr")) { char *r = strstr(gstr(a0), gstr(a1)); ret_x0(c, r ? (uint64_t)(r - (char *)cs_mem) : 0); return 1; }

    /* libm: float args s0.., results s0; double args d0.., result d0 */
#define FM1(nm) if (!strcmp(sym, #nm "f")) { set_s(c, 0, nm##f(get_s(c, 0))); return 1; }
#define DM1(nm) if (!strcmp(sym, #nm)) { set_d(c, 0, nm(get_d(c, 0))); return 1; }
    FM1(fabs) FM1(sqrt) FM1(exp) FM1(log) FM1(log2) FM1(log10) FM1(sin) FM1(cos) FM1(tan)
    FM1(asin) FM1(acos) FM1(atan) FM1(sinh) FM1(cosh) FM1(tanh) FM1(floor) FM1(ceil) FM1(round) FM1(trunc)
    DM1(fabs) DM1(sqrt) DM1(exp) DM1(log) DM1(log2) DM1(log10) DM1(sin) DM1(cos) DM1(tan)
    DM1(asin) DM1(acos) DM1(atan) DM1(sinh) DM1(cosh) DM1(tanh) DM1(floor) DM1(ceil) DM1(round) DM1(trunc)
    if (!strcmp(sym, "powf")) { set_s(c, 0, powf(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "pow")) { set_d(c, 0, pow(get_d(c, 0), get_d(c, 1))); return 1; }
    if (!strcmp(sym, "atan2f")) { set_s(c, 0, atan2f(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "atan2")) { set_d(c, 0, atan2(get_d(c, 0), get_d(c, 1))); return 1; }
    if (!strcmp(sym, "fmodf")) { set_s(c, 0, fmodf(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "fmaxf")) { set_s(c, 0, fmaxf(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "fminf")) { set_s(c, 0, fminf(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "hypotf")) { set_s(c, 0, hypotf(get_s(c, 0), get_s(c, 1))); return 1; }
    if (!strcmp(sym, "lrint")) { ret_x0(c, (uint64_t)(int64_t)lrint(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "lrintf")) { ret_x0(c, (uint64_t)(int64_t)lrintf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "llrint")) { ret_x0(c, (uint64_t)llrint(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "llrintf")) { ret_x0(c, (uint64_t)llrintf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "lround")) { ret_x0(c, (uint64_t)(int64_t)lround(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "lroundf")) { ret_x0(c, (uint64_t)(int64_t)lroundf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "llround")) { ret_x0(c, (uint64_t)llround(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "llroundf")) { ret_x0(c, (uint64_t)llroundf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "rint")) { set_d(c, 0, rint(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "rintf")) { set_s(c, 0, rintf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "nearbyint")) { set_d(c, 0, nearbyint(get_d(c, 0))); return 1; }
    if (!strcmp(sym, "nearbyintf")) { set_s(c, 0, nearbyintf(get_s(c, 0))); return 1; }
    if (!strcmp(sym, "fma")) { set_d(c, 0, fma(get_d(c, 0), get_d(c, 1), get_d(c, 2))); return 1; }
    if (!strcmp(sym, "fmaf")) { set_s(c, 0, fmaf(get_s(c, 0), get_s(c, 1), get_s(c, 2))); return 1; }
#undef FM1
#undef DM1

    if (!strncmp(sym, "pthread_mutex", 13) || !strcmp(sym, "pthread_self") ||
        !strcmp(sym, "sched_yield") || !strcmp(sym, "__cxa_finalize")) {
        if (!strcmp(sym, "pthread_self")) ret_x0(c, c->tpidr_el0);
        else if (!strcmp(sym, "sched_yield")) ret_x0(c, 0);
        else ret_x0(c, 0);
        return 1;
    }
    if (!strcmp(sym, "pthread_once")) {
        int *once = (int *)gp(a0);
        if (!*once) { *once = 1; call_target(c, cs_mem, a1); }
        ret_x0(c, 0); return 1;
    }
    if (!strcmp(sym, "clock_gettime")) {
        struct timespec ts; clock_gettime((int)a0, &ts);
        *(int64_t *)gp(a1) = (int64_t)ts.tv_sec;
        *(int64_t *)gp(a1 + 8) = (int64_t)ts.tv_nsec;
        ret_x0(c, 0); return 1;
    }
    if (!strcmp(sym, "time")) {
        int64_t t = (int64_t)time(NULL);
        if (a0) *(int64_t *)gp(a0) = t;
        ret_x0(c, (uint64_t)t); return 1;
    }
    if (!strcmp(sym, "abort") || !strcmp(sym, "__stack_chk_fail") || !strcmp(sym, "_exit")) {
        fprintf(stderr, "[dispatch] guest called %s\n", sym);
        abort();
    }
    return 0; /* unhandled: caller reports */
}

/* Linker veneers: a 4-byte `b <target>` between functions, referenced by
 * vtables but owned by no Ghidra function. Decode and route to the target
 * (PLT stub or direct function). Returns 1 if handled. */
int cs_unresolved_call(Cpu *c, uint8_t *mem, uint64_t target) {
    static int depth;
    if (target + 4 > guest_mem_size) return 0;
    uint32_t w;
    memcpy(&w, mem + target, 4);
    if ((w & 0xFC000000u) != 0x14000000u) {
        /* Not a veneer: may be a cross-lib direct entry (function pointer from
         * another image's vtable called via this lib's call_indirect). */
#ifdef CS_MULTI_LIB
        if (depth < 4) {
            const CsLib *L = cs_lib_for_addr(target);
            if (L && target >= L->base) {
                depth++;
                L->call_target_fn(c, mem, target);
                depth--;
                return 1;
            }
        }
#endif
        return 0;
    }
    int32_t imm = (int32_t)(w << 6) >> 6;
    uint64_t dest = target + (uint64_t)((int64_t)imm * 4);
    if (dest == target || dest >= guest_mem_size) return 0;
#ifdef CS_MULTI_LIB
    if (cs_lib_for_plt(dest)) {
        call_import(c, mem, dest);
        return 1;
    }
    cs_lib_for_addr(dest)->call_target_fn(c, mem, dest);
    return 1;
#else
    if (dest >= PLT_RANGE_START && dest < PLT_RANGE_END) call_import(c, mem, dest);
    else call_target(c, mem, dest);
    return 1;
#endif
}

#ifdef CS_MULTI_LIB
/* Resolution cache: guest PLT calls are not cached by the runtime, and
 * cross-lib export search is linear — cache plt -> {lib, target} or shim. */
typedef struct { uint64_t plt; const CsLib *lib; uint64_t target; const char *sym; } ResCacheEntry;
static ResCacheEntry res_cache[8192];

/* MNN Session flag at +0x40 ("needs resize") is set by resizeSession, which
 * guest forward never calls (buffers are allocated at createSession). Clear
 * it so Session::run proceeds with the created buffers. */
static void cs_mnn_clear_resize_flag(Cpu *c, const char *sym) {
    if (sym && !strcmp(sym, "_ZNK3MNN11Interpreter10runSessionEPNS_7SessionE")) {
        uint64_t sess = c->x[1];
        if (sess >= 0x1000 && sess + 0x41 < guest_mem_size && cs_mem[sess + 0x40]) {
            /* Run the guest Session::resize(session) first (allocates buffers,
             * sets output dims, clears flag itself); fall back to clearing. */
            uint64_t save_x[9];
            unsigned __int128 save_q[8];
            for (int i = 0; i < 9; i++) save_x[i] = c->x[i];
            for (int i = 0; i < 8; i++) save_q[i] = cpu_get_q(c, i);
            c->x[0] = sess;
            mnn_call_target(c, cs_mem, MNN_GUEST_BASE + 0x631acull); /* Session::resize */
            fprintf(stderr, "[dispatch] Session::resize returned %lld (flag@0x40=%d flag@0x42=%d)\n",
                    (long long)(int64_t)c->x[0], cs_mem[sess + 0x40], cs_mem[sess + 0x42]);
            for (int i = 0; i < 9; i++) c->x[i] = save_x[i];
            for (int i = 0; i < 8; i++) cpu_set_q(c, i, save_q[i]);
            if (cs_mem[sess + 0x40]) {
                fprintf(stderr, "[dispatch] clearing MNN session needs-resize flag at 0x%llx (resize kept it set)\n",
                        (unsigned long long)sess);
                cs_mem[sess + 0x40] = 0;
            } else {
                fprintf(stderr, "[dispatch] MNN Session::resize ran for session 0x%llx\n",
                        (unsigned long long)sess);
            }
        }
    }
}

void call_import(Cpu *c, uint8_t *mem, uint64_t plt) {
    cs_cpu = c; cs_mem = mem;
    ResCacheEntry *ce = &res_cache[(plt ^ (plt >> 13)) & 8191];
    if (ce->plt == plt && ce->sym) {
        cs_mnn_clear_resize_flag(c, ce->sym);
        if (ce->lib) { ce->lib->call_target_fn(c, mem, ce->target); return; }
        if (handle_import(c, ce->sym)) return;
        /* fallthrough to abort below */
    } else {
        const CsLib *lib = cs_lib_for_plt(plt);
        const CsPltEntry *e = lib ? cs_find_plt(lib, plt - lib->base) : NULL;
        if (lib && e && e->defval) {
            *ce = (ResCacheEntry){plt, lib, e->defval + lib->base, e->sym};
            lib->call_target_fn(c, mem, ce->target);
            return;
        }
        const char *sym = e ? e->sym : NULL;
        cs_mnn_clear_resize_flag(c, sym);
        if (sym) { /* cross-lib defined symbol (e.g. libopencv) before shims */
            for (unsigned li = 0; li < CS_NLIBS; li++) {
                const CsLib *L = &cs_libs[li];
                for (unsigned i = 0; i < L->exports_count; i++)
                    if (!strcmp(sym, L->exports[i].sym)) {
                        *ce = (ResCacheEntry){plt, L, L->exports[i].defval + L->base, sym};
                        L->call_target_fn(c, mem, ce->target);
                        return;
                    }
            }
            if (handle_import(c, sym)) {
                *ce = (ResCacheEntry){plt, NULL, 0, sym};
                return;
            }
        }
        if (sym) {
            fprintf(stderr, "[dispatch] unimplemented import: %s (plt=0x%llx)\n", sym, (unsigned long long)plt);
            abort();
        }
        fprintf(stderr, "[dispatch] call_import unknown plt=0x%llx\n", (unsigned long long)plt);
        abort();
    }
    fprintf(stderr, "[dispatch] unimplemented import (cached shim declined): plt=0x%llx\n", (unsigned long long)plt);
    abort();
}
#else
void call_import(Cpu *c, uint8_t *mem, uint64_t plt) {
    (void)mem;
    cs_cpu = c; cs_mem = mem;
    unsigned lo = 0, hi = plt_map_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (plt_map[mid].plt < plt) lo = mid + 1; else hi = mid;
    }
    if (lo >= plt_map_count || plt_map[lo].plt != plt) {
        fprintf(stderr, "[dispatch] call_import unknown plt=0x%llx\n", (unsigned long long)plt);
        abort();
    }
    const PltSym *e = &plt_map[lo];
    if (e->defval) { /* same-lib PLT: tail-call the defined guest function */
        call_target(c, mem, e->defval);
        return;
    }
    if (!handle_import(c, e->sym)) {
        fprintf(stderr, "[dispatch] unimplemented import: %s (plt=0x%llx) [Phase 4: cv/MNN/CVNN/libc++] \n",
                e->sym, (unsigned long long)plt);
        abort();
    }
}
#endif
