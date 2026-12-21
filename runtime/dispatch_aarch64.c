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
        fprintf(stderr, "[log] %s\n", gstr(a2));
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
        uint64_t p = cs_guest_alloc(*(uint64_t *)gp(a2), a1);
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
