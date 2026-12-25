/* libc++ / C++ ABI shim for symbols not defined inside the guest libs.
 * Guest std::string objects are created by in-lib weak templates, so this
 * shim only covers the undef surface: operator new/delete, mutex/locale/
 * ios_base/thread stubs, to_string/stoi-family, exception type ctors.
 * C++ exceptions do not unwind across this runtime (__cxa_throw aborts).
 * Guest threads run on real host threads with a per-thread Cpu. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#include "std_shim.h"
#include "dispatch_aarch64.h"
#include <dirent.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

void cs_read_ndk_string(uint64_t a, char *buf, size_t bufsz, size_t *out_len) {
    uint64_t w0 = *(uint64_t *)(cs_mem + a);
    const char *src;
    size_t n;
    if ((w0 & 1) == 0) { n = (size_t)(w0 >> 1); src = (const char *)(cs_mem + a + 1); }
    else {
        n = (size_t)*(uint64_t *)(cs_mem + a + 8);
        src = (const char *)(cs_mem + *(uint64_t *)(cs_mem + a + 16));
    }
    if (n >= bufsz) n = bufsz - 1;
    memcpy(buf, src, n);
    buf[n] = 0;
    if (out_len) *out_len = n;
}

void cs_write_ndk_string(uint64_t a, const char *s, size_t len) {
    uint8_t *o = cs_mem + a;
    memset(o, 0, 24);
    if (len < 23) {
        o[0] = (uint8_t)(len << 1);
        memcpy(o + 1, s, len);
    } else {
        uint64_t cap = len + 16; /* slack for guest appends misreading cap */
        uint64_t buf = cs_guest_alloc(cap + 1, 16);
        memcpy(cs_mem + buf, s, len);
        cs_mem[buf + len] = 0;
        *(uint64_t *)(o) = ((cap << 1) | 1);
        *(uint64_t *)(o + 8) = len;
        *(uint64_t *)(o + 16) = buf;
    }
}

static uint64_t dummy_block(void) {
    static uint64_t block = 0;
    if (!block) {
        block = cs_guest_alloc(64, 16);
        memset(cs_mem + block, 0, 64);
    }
    return block;
}

/* ---- guest FILE and DIR registries ---- */
typedef struct { FILE *fp; uint64_t guest_addr; int used; } GuestFile;
static GuestFile gfiles[64];
typedef struct { DIR *dir; uint64_t guest_addr; uint64_t ent_addr; int used; } GuestDir;
static GuestDir gdirs[32];

static GuestFile *find_gfile(uint64_t ga) {
    for (int i = 0; i < 64; i++) if (gfiles[i].used && gfiles[i].guest_addr == ga) return &gfiles[i];
    return NULL;
}
static uint64_t make_gfile(FILE *fp) {
    for (int i = 0; i < 64; i++) {
        if (!gfiles[i].used) {
            uint64_t ga = cs_guest_alloc(16, 16);
            gfiles[i].fp = fp; gfiles[i].guest_addr = ga; gfiles[i].used = 1;
            return ga;
        }
    }
    fprintf(stderr, "[std] FILE registry full\n");
    abort();
}
static GuestDir *find_gdir(uint64_t ga) {
    for (int i = 0; i < 32; i++) if (gdirs[i].used && gdirs[i].guest_addr == ga) return &gdirs[i];
    return NULL;
}

/* varargs reader: REG mode reads x2../d0.. of the Cpu; VA mode reads a
 * guest AAPCS va_list struct {stack, gr_top, vr_top, gr_offs, vr_offs}. */
typedef struct {
    Cpu *cpu;
    uint64_t va; /* 0 = register mode */
    int gp_idx, fp_idx;
} VaReader;
static uint64_t va_gp(VaReader *r) {
    if (!r->va) {
        int i = r->gp_idx++;
        return i < 8 ? r->cpu->x[i] : 0;
    }
    uint8_t *v = cs_mem + r->va;
    uint64_t gr_top = *(uint64_t *)(v + 8);
    int32_t *offs = (int32_t *)(v + 24);
    uint64_t val = *(uint64_t *)(cs_mem + gr_top + *offs);
    *offs += 8;
    return val;
}
static double va_fp(VaReader *r) {
    if (!r->va) {
        int i = r->fp_idx++;
        uint64_t u = i < 8 ? cpu_get_d(r->cpu, i) : 0;
        double d; memcpy(&d, &u, 8); return d;
    }
    uint8_t *v = cs_mem + r->va;
    uint64_t vr_top = *(uint64_t *)(v + 16);
    int32_t *offs = (int32_t *)(v + 28);
    double d;
    memcpy(&d, cs_mem + vr_top + *offs, 8);
    *offs += 16;
    return d;
}
static void va_str(VaReader *r, char *buf, size_t bufsz) {
    uint64_t a = va_gp(r);
    size_t n = 0;
    if (a && a < guest_mem_size)
        while (n + 1 < bufsz && cs_mem[a + n]) { buf[n] = (char)cs_mem[a + n]; n++; }
    buf[n] = 0;
}

/* Minimal printf formatter for the conversions guest code actually uses. */
static void fmt_into(FILE *out, char *dst, size_t dstcap, const char *fmt, VaReader *r) {
    size_t pos = 0;
    char tmp[1024];
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            if (out) fputc(*p, out);
            if (dst && pos + 1 < dstcap) dst[pos++] = *p;
            continue;
        }
        p++;
        if (*p == '%') { if (out) fputc('%', out); if (dst && pos + 1 < dstcap) dst[pos++] = '%'; continue; }
        int islong = 0, isll = 0;
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') p++;
        while (*p >= '0' && *p <= '9') p++;
        if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
        if (*p == 'l') { islong = 1; p++; if (*p == 'l') { isll = 1; p++; } }
        else if (*p == 'h' || *p == 'z' || *p == 't' || *p == 'j') p++;
        switch (*p) {
            case 'd': case 'i': {
                uint64_t v = va_gp(r);
                long long sv = isll ? (long long)v : islong ? (long)(int64_t)v : (int)(int32_t)(uint32_t)v;
                snprintf(tmp, sizeof tmp, "%lld", sv);
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                uint64_t v = va_gp(r);
                snprintf(tmp, sizeof tmp, *p == 'u' ? "%llu" : *p == 'x' ? "%llx" : *p == 'X' ? "%llX" : "%llo",
                         (unsigned long long)v);
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': {
                double dv = va_fp(r);
                snprintf(tmp, sizeof tmp, *p == 'f' || *p == 'F' ? "%f" : *p == 'e' || *p == 'E' ? "%e" : "%g", dv);
                break;
            }
            case 's': {
                char sb[1024]; va_str(r, sb, sizeof sb);
                snprintf(tmp, sizeof tmp, "%s", sb);
                break;
            }
            case 'c': {
                uint64_t v = va_gp(r);
                tmp[0] = (char)v; tmp[1] = 0;
                break;
            }
            case 'p': {
                uint64_t v = va_gp(r);
                snprintf(tmp, sizeof tmp, "0x%llx", (unsigned long long)v);
                break;
            }
            default:
                tmp[0] = '%'; tmp[1] = *p; tmp[2] = 0;
                break;
        }
        if (out) fputs(tmp, out);
        if (dst) {
            size_t ln = strlen(tmp);
            if (pos + ln >= dstcap) ln = dstcap - 1 - pos;
            memcpy(dst + pos, tmp, ln); pos += ln;
        }
    }
    if (dst && pos < dstcap) dst[pos] = 0;
}

static uint64_t guest_static_string(const char *s) {
    static uint64_t addr = 0;
    if (!addr) {
        addr = cs_guest_alloc(strlen(s) + 1, 16);
        memcpy(cs_mem + addr, s, strlen(s) + 1);
    }
    return addr;
}

/* ---- guest mutex/condvar registries (host objects keyed by guest addr) ---- */
#ifdef _WIN32
typedef struct { uint64_t guest; CRITICAL_SECTION *cs; int used; } GuestMutex;
typedef struct { uint64_t guest; CONDITION_VARIABLE *cv; int used; } GuestCond;
static GuestMutex gmutexes[256];
static GuestCond gconds[128];
static CRITICAL_SECTION g_reg_lock;
static INIT_ONCE g_reg_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK reg_init_fn(PINIT_ONCE o, PVOID p, PVOID *pp) {
    (void)o; (void)p; (void)pp;
    InitializeCriticalSection(&g_reg_lock);
    return TRUE;
}
static void reg_lock(void) { InitOnceExecuteOnce(&g_reg_once, reg_init_fn, NULL, NULL); EnterCriticalSection(&g_reg_lock); }
static void reg_unlock(void) { LeaveCriticalSection(&g_reg_lock); }
static CRITICAL_SECTION *mutex_for(uint64_t guest) {
    reg_lock();
    for (int i = 0; i < 256; i++)
        if (gmutexes[i].used && gmutexes[i].guest == guest) { CRITICAL_SECTION *r = gmutexes[i].cs; reg_unlock(); return r; }
    for (int i = 0; i < 256; i++) {
        if (!gmutexes[i].used) {
            gmutexes[i].cs = (CRITICAL_SECTION *)malloc(sizeof(CRITICAL_SECTION));
            InitializeCriticalSection(gmutexes[i].cs);
            gmutexes[i].guest = guest; gmutexes[i].used = 1;
            CRITICAL_SECTION *r = gmutexes[i].cs; reg_unlock(); return r;
        }
    }
    reg_unlock();
    fprintf(stderr, "[std] mutex registry full\n");
    abort();
}
static CONDITION_VARIABLE *cond_for(uint64_t guest) {
    reg_lock();
    for (int i = 0; i < 128; i++)
        if (gconds[i].used && gconds[i].guest == guest) { CONDITION_VARIABLE *r = gconds[i].cv; reg_unlock(); return r; }
    for (int i = 0; i < 128; i++) {
        if (!gconds[i].used) {
            gconds[i].cv = (CONDITION_VARIABLE *)malloc(sizeof(CONDITION_VARIABLE));
            InitializeConditionVariable(gconds[i].cv);
            gconds[i].guest = guest; gconds[i].used = 1;
            CONDITION_VARIABLE *r = gconds[i].cv; reg_unlock(); return r;
        }
    }
    reg_unlock();
    fprintf(stderr, "[std] cond registry full\n");
    abort();
}
#else
#include <pthread.h>
typedef struct { uint64_t guest; pthread_mutex_t *m; int used; } GuestMutex;
typedef struct { uint64_t guest; pthread_cond_t *cv; int used; } GuestCond;
static GuestMutex gmutexes[256];
static GuestCond gconds[128];
static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t *mutex_for(uint64_t guest) {
    pthread_mutex_lock(&g_reg_lock);
    for (int i = 0; i < 256; i++)
        if (gmutexes[i].used && gmutexes[i].guest == guest) { pthread_mutex_t *r = gmutexes[i].m; pthread_mutex_unlock(&g_reg_lock); return r; }
    for (int i = 0; i < 256; i++) {
        if (!gmutexes[i].used) {
            gmutexes[i].m = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t));
            pthread_mutex_init(gmutexes[i].m, NULL);
            gmutexes[i].guest = guest; gmutexes[i].used = 1;
            pthread_mutex_t *r = gmutexes[i].m; pthread_mutex_unlock(&g_reg_lock); return r;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    abort();
}
static pthread_cond_t *cond_for(uint64_t guest) {
    pthread_mutex_lock(&g_reg_lock);
    for (int i = 0; i < 128; i++)
        if (gconds[i].used && gconds[i].guest == guest) { pthread_cond_t *r = gconds[i].cv; pthread_mutex_unlock(&g_reg_lock); return r; }
    for (int i = 0; i < 128; i++) {
        if (!gconds[i].used) {
            gconds[i].cv = (pthread_cond_t *)malloc(sizeof(pthread_cond_t));
            pthread_cond_init(gconds[i].cv, NULL);
            gconds[i].guest = guest; gconds[i].used = 1;
            pthread_cond_t *r = gconds[i].cv; pthread_mutex_unlock(&g_reg_lock); return r;
        }
    }
    pthread_mutex_unlock(&g_reg_lock);
    abort();
}
#endif

/* ---- guest thread support ---- */
typedef struct {
    uint64_t fn, arg;
    uint64_t result;
} ThreadCtx;

static uint64_t make_tls_block(void) {
    uint64_t tls = cs_guest_alloc(4096, 16);
    memset(cs_mem + tls, 0, 4096);
    return tls;
}

#ifdef _WIN32
static DWORD WINAPI thread_entry(LPVOID p) {
    ThreadCtx *ctx = (ThreadCtx *)p;
    Cpu *cpu = (Cpu *)calloc(1, sizeof(Cpu));
    uint64_t stack = cs_guest_alloc(0x20000, 16);
    cpu->x[0] = ctx->arg;
    cpu->sp = stack + 0x20000;
    cpu->tpidr_el0 = make_tls_block();
    call_target(cpu, cs_mem, ctx->fn);
    ctx->result = cpu->x[0];
    return 0;
}
#else
static void *thread_entry(void *p) {
    ThreadCtx *ctx = (ThreadCtx *)p;
    Cpu *cpu = (Cpu *)calloc(1, sizeof(Cpu));
    uint64_t stack = cs_guest_alloc(0x20000, 16);
    cpu->x[0] = ctx->arg;
    cpu->sp = stack + 0x20000;
    cpu->tpidr_el0 = make_tls_block();
    call_target(cpu, cs_mem, ctx->fn);
    ctx->result = cpu->x[0];
    return NULL;
}
#endif

static int is_prime_sz(size_t n) {
    if (n < 2) return 0;
    for (size_t i = 2; i * i <= n; i++) if (n % i == 0) return 0;
    return 1;
}

int std_shim_handle(Cpu *c, const char *sym) {
    uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2], x3 = c->x[3];

    /* operator new/delete */
    if (!strncmp(sym, "_Znwm", 5) || !strncmp(sym, "_Znam", 5) || !strncmp(sym, "_Znaj", 5) ||
        !strncmp(sym, "_Znwj", 5)) {
        c->x[0] = cs_guest_alloc(x0 ? x0 : 16, 16);
        memset(cs_mem + c->x[0], 0, (size_t)(x0 ? x0 : 16));
        return 1;
    }
    if (!strncmp(sym, "_ZdlPv", 6) || !strncmp(sym, "_ZdaPv", 6)) {
        cs_guest_free(x0);
        return 1;
    }
    if (!strcmp(sym, "__cxa_allocate_exception")) {
        c->x[0] = cs_guest_alloc(x0 ? x0 : 256, 16);
        memset(cs_mem + c->x[0], 0, (size_t)(x0 ? x0 : 256));
        return 1;
    }
    if (!strcmp(sym, "__cxa_throw")) {
        fprintf(stderr, "[std] __cxa_throw: C++ exceptions unsupported in recomp runtime\n");
        abort();
    }
    if (!strcmp(sym, "__cxa_begin_catch")) { c->x[0] = x0; return 1; }
    if (!strcmp(sym, "__cxa_end_catch") || !strcmp(sym, "__cxa_free_exception") ||
        !strcmp(sym, "__cxa_guard_acquire") || !strcmp(sym, "__cxa_guard_release") ||
        !strcmp(sym, "__cxa_guard_abort") || !strcmp(sym, "__cxa_atexit") ||
        !strcmp(sym, "__cxa_thread_atexit_impl") || !strcmp(sym, "__cxa_pure_virtual")) {
        if (!strcmp(sym, "__cxa_guard_acquire") && x0) {
            uint64_t *g = (uint64_t *)(cs_mem + x0);
            if (*g == 0) { *g = 1; c->x[0] = 1; } else c->x[0] = 0;
            return 1;
        }
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "_Unwind_Resume") || !strcmp(sym, "__gxx_personality_v0")) {
        fprintf(stderr, "[std] %s reached: unwinding unsupported\n", sym);
        abort();
    }
    if (!strcmp(sym, "_ZSt9terminatev")) {
        fprintf(stderr, "[std] terminate called\n");
        abort();
    }
    if (!strcmp(sym, "_ZSt18uncaught_exceptionv") || !strcmp(sym, "_ZSt17current_exceptionv")) {
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "_ZSt17rethrow_exceptionSt13exception_ptr")) {
        fprintf(stderr, "[std] rethrow_exception unsupported\n");
        abort();
    }

    /* exception type ctors/dtors/what: construct minimal objects */
    if (!strstr(sym, "logic_errorC") || !strstr(sym, "runtime_errorC") || !strstr(sym, "bad_allocC") ||
        !strstr(sym, "bad_castC")) {
        if (strstr(sym, "logic_errorC2EPKc") || strstr(sym, "runtime_errorC2EPKc") ||
            strstr(sym, "runtime_errorC1EPKc")) {
            /* {vtable=0, ndk string @+8 from const char* x1} */
            *(uint64_t *)(cs_mem + x0) = 0;
            const char *msg = (const char *)(cs_mem + x1);
            cs_write_ndk_string(x0 + 8, msg, strlen(msg));
            c->x[0] = x0;
            return 1;
        }
        if (strstr(sym, "runtime_errorC") && strstr(sym, "basic_string")) {
            char buf[1024];
            cs_read_ndk_string(x1, buf, sizeof buf, NULL);
            *(uint64_t *)(cs_mem + x0) = 0;
            cs_write_ndk_string(x0 + 8, buf, strlen(buf));
            c->x[0] = x0;
            return 1;
        }
        if (strstr(sym, "bad_allocC") || strstr(sym, "bad_castC")) {
            *(uint64_t *)(cs_mem + x0) = 0;
            c->x[0] = x0;
            return 1;
        }
    }
    if (!strcmp(sym, "_ZNKSt9exception4whatEv") || !strcmp(sym, "_ZNKSt13runtime_error4whatEv")) {
        /* exception object stores ndk string at +8 for runtime_error/logic_error */
        uint64_t w0 = *(uint64_t *)(cs_mem + x0 + 8);
        if ((w0 & 1) == 0 && (w0 >> 1) > 0 && (w0 >> 1) < 23) {
            c->x[0] = x0 + 9; /* SSO buffer */
            return 1;
        }
        c->x[0] = guest_static_string("std::exception");
        return 1;
    }
    if (!strcmp(sym, "_ZNSt9exceptionD2Ev") || !strcmp(sym, "_ZNSt9exceptionD1Ev") ||
        !strcmp(sym, "_ZNSt13runtime_errorD2Ev") || !strcmp(sym, "_ZNSt13runtime_errorD1Ev") ||
        !strcmp(sym, "_ZNSt13exception_ptrD1Ev") || !strncmp(sym, "_ZNSt13exception_ptr", 21)) {
        return 1; /* dtors/assign: leak */
    }

    /* mutex (single-threaded guest state; real threads share guest mem atomics) */
    if (strstr(sym, "__ndk15mutex4lockEv") || strstr(sym, "__ndk15mutex6unlockEv") ||
        strstr(sym, "__ndk15mutexD1Ev") || strstr(sym, "__ndk15mutexD2Ev")) {
        return 1;
    }

    /* locale / ios_base stubs */
    if (strstr(sym, "__ndk16locale") || strstr(sym, "__ndk18ios_base")) {
        if (strstr(sym, "use_facet") || strstr(sym, "getloc")) {
            c->x[0] = dummy_block();
            return 1;
        }
        if (strstr(sym, "has_facet")) { c->x[0] = 0; return 1; }
        return 1; /* ctors/dtors/init/clear: no-op */
    }
    if (!strcmp(sym, "_ZNSt6__ndk119__shared_weak_countD2Ev") ||
        !strcmp(sym, "_ZNSt6__ndk119__shared_weak_countD1Ev") ||
        !strcmp(sym, "_ZNSt6__ndk119__shared_weak_count14__release_weakEv")) {
        return 1;
    }
    if (!strcmp(sym, "_ZNSt6__ndk120__throw_system_errorEiPKc")) {
        fprintf(stderr, "[std] __throw_system_error(%llu)\n", (unsigned long long)x0);
        abort();
    }
    if (!strcmp(sym, "_ZNSt6__ndk112__next_primeEm")) {
        size_t n = (size_t)x0;
        if (n == 0) { c->x[0] = 2; return 1; }
        /* libc++ __next_prime returns smallest prime >= n (with overflow handling) */
        size_t cand = n < 2 ? 2 : n;
        while (!is_prime_sz(cand)) cand++;
        c->x[0] = cand;
        return 1;
    }

    /* to_string / stoi family (sret at x8 for string returns) */
    if (!strcmp(sym, "_ZNSt6__ndk19to_stringEi") || !strcmp(sym, "_ZNSt6__ndk19to_stringEj") ||
        !strcmp(sym, "_ZNSt6__ndk19to_stringEl") || !strcmp(sym, "_ZNSt6__ndk19to_stringEm") ||
        !strcmp(sym, "_ZNSt6__ndk19to_stringEy")) {
        char buf[32];
        char last = sym[strlen(sym) - 1];
        if (last == 'i')
            snprintf(buf, sizeof buf, "%d", (int)(int32_t)(uint32_t)x0);
        else if (last == 'j')
            snprintf(buf, sizeof buf, "%u", (uint32_t)x0);
        else
            snprintf(buf, sizeof buf, "%llu", (unsigned long long)x0);
        cs_write_ndk_string(c->x[8], buf, strlen(buf));
        return 1;
    }
    if (strstr(sym, "__ndk14stoi") || strstr(sym, "__ndk14stol") || strstr(sym, "__ndk15stoll") ||
        strstr(sym, "__ndk16stoull") || strstr(sym, "__ndk16stoul")) {
        char buf[1024];
        size_t nread = 0;
        cs_read_ndk_string(x0, buf, sizeof buf, NULL);
        char *end = NULL;
        long long v = strtoll(buf, &end, 10);
        if (strstr(sym, "stoull") || strstr(sym, "stoul")) v = (long long)strtoull(buf, &end, 10);
        if (!end || end == buf) {
            fprintf(stderr, "[std] stoi conversion failed: %s\n", buf);
            abort();
        }
        if (x2) *(uint64_t *)(cs_mem + x2) = (uint64_t)(end - buf);
        (void)nread;
        c->x[0] = (uint64_t)v;
        return 1;
    }
    if (strstr(sym, "__ndk14stod") || strstr(sym, "__ndk14stof")) {
        char buf[1024];
        cs_read_ndk_string(x0, buf, sizeof buf, NULL);
        char *end = NULL;
        double v = strtod(buf, &end);
        if (!end || end == buf) {
            fprintf(stderr, "[std] stod conversion failed: %s\n", buf);
            abort();
        }
        if (x2) *(uint64_t *)(cs_mem + x2) = (uint64_t)(end - buf);
        uint64_t u;
        if (strstr(sym, "stof")) { float fv = (float)v; uint32_t fu; memcpy(&fu, &fv, 4); u = fu; cpu_set_s(c, 0, fu); }
        else { memcpy(&u, &v, 8); cpu_set_d(c, 0, u); }
        return 1;
    }

    /* threads */
    if (!strcmp(sym, "_ZNSt6__ndk16thread20hardware_concurrencyEv")) { c->x[0] = 4; return 1; }
    if (!strcmp(sym, "pthread_create")) {
        ThreadCtx *ctx = (ThreadCtx *)malloc(sizeof(ThreadCtx));
        ctx->fn = x2; ctx->arg = x3; ctx->result = 0;
#ifdef _WIN32
        HANDLE h = CreateThread(NULL, 0, thread_entry, ctx, 0, NULL);
        if (!h) { free(ctx); c->x[0] = 1; return 1; }
        if (x0) *(uint64_t *)(cs_mem + x0) = (uint64_t)(uintptr_t)h;
        /* handle intentionally leaked so pthread_join (no-op stub) stays valid */
#else
        pthread_t th;
        if (pthread_create(&th, NULL, thread_entry, ctx) != 0) { free(ctx); c->x[0] = 1; return 1; }
        if (x0) *(pthread_t *)(cs_mem + x0) = th;
#endif
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "pthread_join")) {
        /* We detach at create (CloseHandle above is wrong for join; guests in
         * practice use joinable libcpp threads whose state is in-lib, pthread
         * handles here are best-effort: sleep-free no-op returns stored result=0. */
        if (x1) *(uint64_t *)(cs_mem + x1) = 0;
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "pthread_detach") || !strcmp(sym, "pthread_setspecific") ||
        !strcmp(sym, "pthread_key_create") || !strcmp(sym, "pthread_key_delete") ||
        !strcmp(sym, "_ZNSt6__ndk16thread4joinEv") || !strcmp(sym, "_ZNSt6__ndk16threadD1Ev") ||
        !strcmp(sym, "_ZNSt6__ndk16threadD2Ev") || !strcmp(sym, "_ZNSt6__ndk115__thread_structD1Ev") ||
        !strcmp(sym, "_ZNSt6__ndk115__thread_structD2Ev") || !strcmp(sym, "_ZNSt6__ndk115__thread_structC1Ev") ||
        !strcmp(sym, "_ZNSt6__ndk19__thread_local_dataEv")) {
        if (strstr(sym, "__thread_local_data")) c->x[0] = dummy_block();
        else c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "gettid")) { c->x[0] = 1; return 1; }
    if (!strcmp(sym, "syscall")) {
        /* guest libc++ may syscall futex/gettid; single-process assumption: success */
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "__errno")) { c->x[0] = dummy_block() + 32; return 1; }
    if (!strcmp(sym, "rand")) { c->x[0] = (uint64_t)rand(); return 1; }
    if (!strcmp(sym, "srand")) { srand((unsigned)x0); return 1; }
    if (!strcmp(sym, "random")) { c->x[0] = (uint64_t)rand(); return 1; }
    if (!strcmp(sym, "srandom")) { srand((unsigned)x0); return 1; }
    if (!strcmp(sym, "pthread_getspecific")) { c->x[0] = 0; return 1; }
    if (!strcmp(sym, "pthread_mutex_lock")) {
#ifdef _WIN32
        EnterCriticalSection(mutex_for(x0));
#else
        pthread_mutex_lock(mutex_for(x0));
#endif
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_mutex_unlock")) {
#ifdef _WIN32
        LeaveCriticalSection(mutex_for(x0));
#else
        pthread_mutex_unlock(mutex_for(x0));
#endif
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_mutex_trylock")) {
#ifdef _WIN32
        c->x[0] = TryEnterCriticalSection(mutex_for(x0)) ? 0 : 16; /* EBUSY */
#else
        c->x[0] = (uint64_t)pthread_mutex_trylock(mutex_for(x0));
#endif
        return 1;
    }
    if (!strcmp(sym, "pthread_mutex_init") || !strcmp(sym, "pthread_mutex_destroy") ||
        !strcmp(sym, "pthread_mutexattr_init") || !strcmp(sym, "pthread_mutexattr_destroy") ||
        !strcmp(sym, "pthread_mutexattr_settype")) {
        if (!strcmp(sym, "pthread_mutex_init")) (void)mutex_for(x0);
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_cond_init") || !strcmp(sym, "pthread_cond_destroy") ||
        !strcmp(sym, "pthread_condattr_init") || !strcmp(sym, "pthread_condattr_destroy")) {
        if (!strcmp(sym, "pthread_cond_init")) (void)cond_for(x0);
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_cond_signal")) {
#ifdef _WIN32
        WakeConditionVariable(cond_for(x0));
#else
        pthread_cond_signal(cond_for(x0));
#endif
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_cond_broadcast")) {
#ifdef _WIN32
        WakeAllConditionVariable(cond_for(x0));
#else
        pthread_cond_broadcast(cond_for(x0));
#endif
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_cond_wait")) {
#ifdef _WIN32
        CRITICAL_SECTION *cs = mutex_for(x1);
        CONDITION_VARIABLE *cv = cond_for(x0);
        /* SleepConditionVariableCS atomically releases cs and reacquires before returning */
        SleepConditionVariableCS(cv, cs, INFINITE);
#else
        pthread_cond_wait(cond_for(x0), mutex_for(x1));
#endif
        c->x[0] = 0; return 1;
    }
    if (!strcmp(sym, "pthread_cond_timedwait")) {
        struct timespec ts;
        memcpy(&ts, cs_mem + x2, sizeof ts);
#ifdef _WIN32
        CRITICAL_SECTION *cs = mutex_for(x1);
        CONDITION_VARIABLE *cv = cond_for(x0);
        int64_t deadline_ms = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        FILETIME ft; GetSystemTimeAsFileTime(&ft);
        int64_t now_ms = ((int64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000 - 11644473600000LL;
        int64_t wait_ms = deadline_ms - now_ms;
        BOOL ok = wait_ms > 0 ? SleepConditionVariableCS(cv, cs, (DWORD)wait_ms) : FALSE;
        if (!ok && wait_ms <= 0) EnterCriticalSection(cs); /* SleepCS not called; reacquire manually */
        c->x[0] = ok ? 0 : 110; /* ETIMEDOUT */
#else
        c->x[0] = (uint64_t)pthread_cond_timedwait(cond_for(x0), mutex_for(x1), &ts);
#endif
        return 1;
    }

    /* ---- stdio forwards ---- */
    if (!strcmp(sym, "fopen") || !strcmp(sym, "fopen64")) {
        char path[1024], mode[16];
        size_t ni = 0;
        const char *ps = (const char *)(cs_mem + x0);
        while (ni + 1 < sizeof path && cs_mem[x0 + ni]) { path[ni] = ps[ni]; ni++; }
        path[ni] = 0;
        ni = 0;
        while (ni + 1 < sizeof mode && cs_mem[x1 + ni]) { mode[ni] = (char)cs_mem[x1 + ni]; ni++; }
        mode[ni] = 0;
        FILE *fp = fopen(path, mode);
        c->x[0] = fp ? make_gfile(fp) : 0;
        if (!fp) *(int *)(cs_mem + dummy_block() + 32) = 2; /* ENOENT-ish errno cell */
        return 1;
    }
    if (!strcmp(sym, "fread")) {
        GuestFile *g = find_gfile(x3);
        if (!g) { c->x[0] = 0; return 1; }
        c->x[0] = fread(cs_mem + x0, (size_t)x1, (size_t)x2, g->fp);
        return 1;
    }
    if (!strcmp(sym, "fwrite")) {
        GuestFile *g = find_gfile(x3);
        if (!g) { c->x[0] = 0; return 1; }
        c->x[0] = fwrite(cs_mem + x0, (size_t)x1, (size_t)x2, g->fp);
        return 1;
    }
    if (!strcmp(sym, "fclose")) {
        GuestFile *g = find_gfile(x0);
        if (g) { fclose(g->fp); g->used = 0; }
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "fseek")) {
        GuestFile *g = find_gfile(x0);
        c->x[0] = g ? (uint64_t)fseek(g->fp, (long)(int64_t)x1, (int)(int32_t)(uint32_t)x2) : (uint64_t)-1;
        return 1;
    }
    if (!strcmp(sym, "ftell") || !strcmp(sym, "ftello")) {
        GuestFile *g = find_gfile(x0);
        c->x[0] = g ? (uint64_t)ftell(g->fp) : (uint64_t)-1;
        return 1;
    }
    if (!strcmp(sym, "rewind")) { GuestFile *g = find_gfile(x0); if (g) rewind(g->fp); return 1; }
    if (!strcmp(sym, "feof")) { GuestFile *g = find_gfile(x0); c->x[0] = g ? (uint64_t)feof(g->fp) : 0; return 1; }
    if (!strcmp(sym, "ferror")) { GuestFile *g = find_gfile(x0); c->x[0] = g ? (uint64_t)ferror(g->fp) : 0; return 1; }
    if (!strcmp(sym, "fflush")) { GuestFile *g = find_gfile(x0); if (g) fflush(g->fp); c->x[0] = 0; return 1; }
    if (!strcmp(sym, "fgetc") || !strcmp(sym, "getc")) {
        GuestFile *g = find_gfile(x0);
        c->x[0] = (uint64_t)(int64_t)(g ? fgetc(g->fp) : -1);
        return 1;
    }
    if (!strcmp(sym, "fputc") || !strcmp(sym, "putc")) {
        GuestFile *g = find_gfile(x1);
        c->x[0] = (uint64_t)(int64_t)(g ? fputc((int)(int32_t)(uint32_t)x0, g->fp) : -1);
        return 1;
    }
    if (!strcmp(sym, "fgets")) {
        GuestFile *g = find_gfile(x2);
        char *r = g ? fgets((char *)(cs_mem + x0), (int)(int32_t)(uint32_t)x1, g->fp) : NULL;
        c->x[0] = r ? x0 : 0;
        return 1;
    }
    if (!strcmp(sym, "fputs")) {
        GuestFile *g = find_gfile(x1);
        const char *s = (const char *)(cs_mem + x0);
        c->x[0] = (uint64_t)(int64_t)(g ? fputs(s, g->fp) : -1);
        return 1;
    }
    if (!strcmp(sym, "printf")) {
        VaReader r = {c, 0, 1, 0};
        fmt_into(stdout, NULL, 0, (const char *)(cs_mem + x0), &r);
        fflush(stdout);
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "putchar")) {
        fputc((int)(int32_t)(uint32_t)x0, stdout);
        fflush(stdout);
        c->x[0] = x0;
        return 1;
    }
    if (!strcmp(sym, "puts")) {
        const char *s = (const char *)(cs_mem + x0);
        fputs(s, stdout); fputc('\n', stdout);
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "fprintf")) {
        GuestFile *g = find_gfile(x0);
        VaReader r = {c, 0, 2, 0};
        if (g) fmt_into(g->fp, NULL, 0, (const char *)(cs_mem + x1), &r);
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "vfprintf")) {
        GuestFile *g = find_gfile(x0);
        VaReader r = {c, x2, 0, 0};
        if (g) fmt_into(g->fp, NULL, 0, (const char *)(cs_mem + x1), &r);
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "sprintf") || !strcmp(sym, "snprintf")) {
        int is_sn = sym[0] == 's' && sym[1] == 'n';
        uint64_t dst = x0;
        size_t cap = is_sn ? (size_t)x1 : 65536;
        const char *fmt = (const char *)(cs_mem + (is_sn ? x2 : x1));
        VaReader r = {c, 0, is_sn ? 3 : 2, 0};
        fmt_into(NULL, (char *)(cs_mem + dst), cap, fmt, &r);
        c->x[0] = dst;
        return 1;
    }
    if (!strcmp(sym, "vsprintf") || !strcmp(sym, "vsnprintf")) {
        int is_sn = sym[0] == 'v' && sym[1] == 's' && sym[2] == 'n';
        uint64_t dst = x0;
        size_t cap = is_sn ? (size_t)x1 : 65536;
        const char *fmt = (const char *)(cs_mem + (is_sn ? x2 : x1));
        VaReader r = {c, is_sn ? x3 : x2, 0, 0};
        fmt_into(NULL, (char *)(cs_mem + dst), cap, fmt, &r);
        c->x[0] = dst;
        return 1;
    }
    if (!strcmp(sym, "perror")) {
        const char *s = (const char *)(cs_mem + x0);
        fprintf(stderr, "%s\n", s);
        return 1;
    }
    if (!strcmp(sym, "remove")) {
        const char *s = (const char *)(cs_mem + x0);
        c->x[0] = (uint64_t)(int64_t)remove(s);
        return 1;
    }
    if (!strcmp(sym, "rename")) {
#ifdef _WIN32
        const char *s = (const char *)(cs_mem + x0); const char *d = (const char *)(cs_mem + x1);
        c->x[0] = (uint64_t)(int64_t)rename(s, d);
#else
        const char *s = (const char *)(cs_mem + x0); const char *d = (const char *)(cs_mem + x1);
        c->x[0] = (uint64_t)(int64_t)rename(s, d);
#endif
        return 1;
    }
    if (!strcmp(sym, "access")) {
        const char *s = (const char *)(cs_mem + x0);
#ifdef _WIN32
        c->x[0] = (uint64_t)(int64_t)_access(s, (int)(int32_t)(uint32_t)x1);
#else
        c->x[0] = (uint64_t)(int64_t)access(s, (int)(int32_t)(uint32_t)x1);
#endif
        return 1;
    }
    if (!strcmp(sym, "stat") || !strcmp(sym, "__xstat") || !strcmp(sym, "lstat")) {
        const char *s = (const char *)(cs_mem + x0);
        struct stat st;
        int rc = stat(s, &st);
        uint8_t *buf2 = cs_mem + x1;
        memset(buf2, 0, 128);
        if (rc == 0) {
            *(uint32_t *)(buf2 + 16) = (uint32_t)st.st_mode;
            *(uint64_t *)(buf2 + 48) = (uint64_t)st.st_size;
            *(uint64_t *)(buf2 + 8) = 1;
        }
        c->x[0] = (uint64_t)(int64_t)rc;
        return 1;
    }
    if (!strcmp(sym, "mkdir")) {
        const char *s = (const char *)(cs_mem + x0);
#ifdef _WIN32
        c->x[0] = (uint64_t)(int64_t)_mkdir(s);
#else
        c->x[0] = (uint64_t)(int64_t)mkdir(s, (mode_t)x1);
#endif
        return 1;
    }
    if (!strcmp(sym, "opendir")) {
        const char *s = (const char *)(cs_mem + x0);
        DIR *d = opendir(s);
        if (!d) { c->x[0] = 0; return 1; }
        for (int i = 0; i < 32; i++) {
            if (!gdirs[i].used) {
                gdirs[i].dir = d;
                gdirs[i].guest_addr = cs_guest_alloc(16, 16);
                gdirs[i].ent_addr = cs_guest_alloc(280, 16);
                gdirs[i].used = 1;
                c->x[0] = gdirs[i].guest_addr;
                return 1;
            }
        }
        closedir(d);
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "readdir")) {
        GuestDir *gd = find_gdir(x0);
        if (!gd) { c->x[0] = 0; return 1; }
        struct dirent *de = readdir(gd->dir);
        if (!de) { c->x[0] = 0; return 1; }
        uint8_t *ent = cs_mem + gd->ent_addr;
        memset(ent, 0, 280);
        *(uint64_t *)(ent + 8) = 0;
        *(uint16_t *)(ent + 16) = 280;
#ifdef _WIN32
        ent[17] = 8; /* DT_REG (host dirent has no d_type on Win32.MinGW may) */
#else
        ent[17] = de->d_type;
#endif
        strncpy((char *)(ent + 19), de->d_name, 255);
        c->x[0] = gd->ent_addr;
        return 1;
    }
    if (!strcmp(sym, "closedir")) {
        GuestDir *gd = find_gdir(x0);
        if (gd) { closedir(gd->dir); gd->used = 0; }
        c->x[0] = 0;
        return 1;
    }
    if (!strcmp(sym, "__assert2")) {
        fprintf(stderr, "[std] assertion failed: %s (%s) line %llu\n",
                (const char *)(cs_mem + x0), (const char *)(cs_mem + x1), (unsigned long long)x2);
        abort();
    }
    if (!strcmp(sym, "syslog") || !strcmp(sym, "closelog") || !strcmp(sym, "openlog") ||
        !strcmp(sym, "android_set_abort_message")) {
        return 1;
    }
    /* ---- POSIX fd I/O (MNN/NCNN model cache + model files) ---- */
    if (!strcmp(sym, "open") || !strcmp(sym, "open64") || !strcmp(sym, "openat") ||
        !strcmp(sym, "__openat") || !strcmp(sym, "openat64")) {
        int path_reg = !strcmp(sym, "openat") || !strcmp(sym, "__openat") || !strcmp(sym, "openat64");
        uint64_t path_guest = path_reg ? x1 : x0;
        int gflags = (int)(int32_t)(uint32_t)(path_reg ? x2 : x1);
        const char *path = (const char *)(cs_mem + path_guest);
        int mode = path_reg ? (int)(int32_t)(uint32_t)x3 : (int)(int32_t)(uint32_t)x2;
        int hflags = 0;
        int acc = gflags & 3;
        hflags |= acc == 0 ? 0 : acc == 1 ? 1 : 2; /* O_RDONLY/WRONLY/RDWR values match on Win32 io.h too */
        if (gflags & 0x40) hflags |= 0x100;   /* O_CREAT linux 0100oct -> win _O_CREAT 0x100.. translate below */
        if (gflags & 0x200) hflags |= 0x200;  /* O_TRUNC */
        if (gflags & 0x400) hflags |= 0x20;   /* O_APPEND win _O_APPEND=0x20 */
        if (gflags & 0x80) hflags |= 0x8000;  /* O_EXCL (approx) */
#ifdef _WIN32
        /* Win32 _O_CREAT=0x100, _O_TRUNC=0x200, _O_APPEND=0x20, _O_BINARY=0x8000: add binary */
        hflags |= 0x8000;
        c->x[0] = (uint64_t)(int64_t)_open(path, hflags, mode);
#else
        c->x[0] = (uint64_t)(int64_t)open(path, hflags, mode);
#endif
        return 1;
    }
    if (!strcmp(sym, "read") || !strcmp(sym, "pread") || !strcmp(sym, "pread64")) {
        int fd = (int)(int32_t)(uint32_t)x0;
        int64_t pre = (!strcmp(sym, "read")) ? -1 : (int64_t)x3;
#ifdef _WIN32
        if (pre >= 0) _lseeki64(fd, (long long)pre, SEEK_SET);
        long r = _read(fd, cs_mem + x1, (unsigned)(uint32_t)x2);
        if (pre >= 0) { long long cur = _lseeki64(fd, 0, SEEK_CUR); (void)cur; }
#else
        long r = !strcmp(sym, "read") ? (long)read(fd, cs_mem + x1, (size_t)x2)
                                      : (long)pread(fd, cs_mem + x1, (size_t)x2, (off_t)pre);
#endif
        c->x[0] = (uint64_t)(int64_t)r;
        return 1;
    }
    if (!strcmp(sym, "write") || !strcmp(sym, "pwrite") || !strcmp(sym, "pwrite64")) {
        int fd = (int)(int32_t)(uint32_t)x0;
#ifdef _WIN32
        if (!strcmp(sym, "write")) c->x[0] = (uint64_t)(int64_t)_write(fd, cs_mem + x1, (unsigned)(uint32_t)x2);
        else {
            _lseeki64(fd, (long long)(int64_t)x3, SEEK_SET);
            c->x[0] = (uint64_t)(int64_t)_write(fd, cs_mem + x1, (unsigned)(uint32_t)x2);
        }
#else
        c->x[0] = (uint64_t)(int64_t)(!strcmp(sym, "write") ? write(fd, cs_mem + x1, (size_t)x2)
                                                           : pwrite(fd, cs_mem + x1, (size_t)x2, (off_t)(int64_t)x3));
#endif
        return 1;
    }
    if (!strcmp(sym, "lseek") || !strcmp(sym, "lseek64") || !strcmp(sym, "__lseek")) {
        int fd = (int)(int32_t)(uint32_t)x0;
#ifdef _WIN32
        c->x[0] = (uint64_t)_lseeki64(fd, (long long)(int64_t)x1, (int)(int32_t)(uint32_t)x2);
#else
        c->x[0] = (uint64_t)lseek(fd, (off_t)(int64_t)x1, (int)(int32_t)(uint32_t)x2);
#endif
        return 1;
    }
    if (!strcmp(sym, "close")) {
        int fd = (int)(int32_t)(uint32_t)x0;
#ifdef _WIN32
        c->x[0] = (uint64_t)(int64_t)_close(fd);
#else
        c->x[0] = (uint64_t)(int64_t)close(fd);
#endif
        return 1;
    }
    if (!strcmp(sym, "fstat") || !strcmp(sym, "fstat64") || !strcmp(sym, "__fxstat")) {
        int fd = (int)(int32_t)(uint32_t)x0;
        uint8_t *buf2 = cs_mem + x1;
        memset(buf2, 0, 128);
#ifdef _WIN32
        struct __stat64 st;
        int rc = _fstat64(fd, &st);
        if (rc == 0) {
            *(uint32_t *)(buf2 + 16) = (uint32_t)st.st_mode;
            *(uint64_t *)(buf2 + 48) = (uint64_t)st.st_size;
        }
#else
        struct stat st;
        int rc = fstat(fd, &st);
        if (rc == 0) {
            *(uint32_t *)(buf2 + 16) = (uint32_t)st.st_mode;
            *(uint64_t *)(buf2 + 48) = (uint64_t)st.st_size;
        }
#endif
        c->x[0] = (uint64_t)(int64_t)rc;
        return 1;
    }
    if (!strcmp(sym, "fcntl")) { c->x[0] = 0; return 1; }
    if (!strcmp(sym, "fsync") || !strcmp(sym, "fdatasync")) {
#ifdef _WIN32
        c->x[0] = (uint64_t)(int64_t)_commit((int)(int32_t)(uint32_t)x0);
#else
        c->x[0] = (uint64_t)(int64_t)fsync((int)(int32_t)(uint32_t)x0);
#endif
        return 1;
    }
    if (!strcmp(sym, "getenv")) {
        const char *s = (const char *)(cs_mem + x0);
        const char *v = getenv(s);
        if (!v) { c->x[0] = 0; return 1; }
        uint64_t ga = cs_guest_alloc(strlen(v) + 1, 16);
        memcpy(cs_mem + ga, v, strlen(v) + 1);
        c->x[0] = ga;
        return 1;
    }

    return 0;
}
