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

static uint64_t guest_static_string(const char *s) {
    static uint64_t addr = 0;
    if (!addr) {
        addr = cs_guest_alloc(strlen(s) + 1, 16);
        memcpy(cs_mem + addr, s, strlen(s) + 1);
    }
    return addr;
}

/* ---- guest thread support ---- */
typedef struct {
    uint64_t fn, arg;
    uint64_t result;
} ThreadCtx;

#ifdef _WIN32
static DWORD WINAPI thread_entry(LPVOID p) {
    ThreadCtx *ctx = (ThreadCtx *)p;
    Cpu *cpu = (Cpu *)calloc(1, sizeof(Cpu));
    uint64_t stack = cs_guest_alloc(0x20000, 16);
    cpu->x[0] = ctx->arg;
    cpu->sp = stack + 0x20000;
    cpu->tpidr_el0 = dummy_block();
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
    cpu->tpidr_el0 = dummy_block();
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

    return 0;
}
