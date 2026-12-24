/* Dispatch unit test: exercise call_import paths without needing a full JNI root.
 * PLT addrs from runtime/plt_map_magic.h (libmagicenhancer.so). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dispatch_aarch64.h"
#include "plt_map_magic.h"

static uint64_t plt_of(const char *sym) {
    for (unsigned i = 0; i < plt_map_count; i++)
        if (!strcmp(sym, plt_map[i].sym)) return plt_map[i].plt;
    fprintf(stderr, "symbol not in plt map: %s\n", sym);
    abort();
}
#define PLT_MEMCPY plt_of("memcpy")
#define PLT_AES_SET_ENCRYPT_KEY plt_of("_ZN10INTSIG_AES19AES_set_encrypt_keyEPKhiPNS_10aes_key_stE")
#define PLT_ANDROIDBITMAP_LOCKPIXELS plt_of("AndroidBitmap_lockPixels")
#define PLT_MALLOC plt_of("malloc")

static Cpu cpu;
static int failures;

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s\n", msg); failures++; } \
    else printf("ok: %s\n", msg); \
} while (0)

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s guest.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen guest"); return 2; }
    fseek(f, 0, SEEK_END);
    long img = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint64_t mem_size = (uint64_t)img + 0x100000;
    uint8_t *mem = calloc(1, mem_size);
    if (fread(mem, 1, img, f) != (size_t)img) return 2;
    fclose(f);
    cs_dispatch_init(mem, mem_size, (uint64_t)img);
    memset(&cpu, 0, sizeof cpu);
    cpu.sp = mem_size - 0x1000;
    cpu.tpidr_el0 = (uint64_t)img + 0x8000;

    /* 1. AndroidBitmap lockPixels via dispatch */
    uint8_t host_px[16 * 4]; /* stride(16) * height(4) */
    for (int i = 0; i < 64; i++) host_px[i] = (uint8_t)i;
    uint64_t token = cs_register_bitmap(host_px, 4, 4, 16, 1);
    uint64_t out_ptr_slot = cs_guest_alloc(8, 16);
    memset(&cpu, 0, sizeof cpu);
    cpu.x[1] = token; cpu.x[2] = out_ptr_slot;
    call_import(&cpu, mem, PLT_ANDROIDBITMAP_LOCKPIXELS);
    uint64_t pix_guest = *(uint64_t *)(mem + out_ptr_slot);
    printf("debug: token=0x%llx slot=0x%llx pix_guest=0x%llx ret=%lld first4=%02x %02x %02x %02x\n",
           (unsigned long long)token, (unsigned long long)out_ptr_slot,
           (unsigned long long)pix_guest, (long long)cpu.x[0],
           mem[pix_guest], mem[pix_guest + 1], mem[pix_guest + 2], mem[pix_guest + 3]);
    CHECK(pix_guest != 0 && memcmp(mem + pix_guest, host_px, 64) == 0,
          "AndroidBitmap_lockPixels returns guest pixel copy");
    memset(host_px, 0, sizeof host_px);
    cs_bitmap_copyback(token, host_px);
    CHECK(host_px[63] == 63, "cs_bitmap_copyback round-trip");

    /* 2. guest malloc via PLT */
    cpu.x[0] = 100;
    call_import(&cpu, mem, PLT_MALLOC);
    uint64_t p = cpu.x[0];
    CHECK(p >= (uint64_t)img && p < mem_size, "malloc returns guest arena pointer");
    memcpy(mem + p, "hello", 6);

    /* 3. memcpy via PLT (host forward on guest pointers) */
    uint64_t dst = cs_guest_alloc(16, 16);
    cpu.x[0] = dst; cpu.x[1] = p; cpu.x[2] = 6;
    call_import(&cpu, mem, PLT_MEMCPY);
    CHECK(memcmp(mem + dst, "hello", 6) == 0 && cpu.x[0] == dst, "memcpy PLT forward");

    /* 4. defined-symbol PLT redirect: AES_set_encrypt_key runs guest code */
    uint64_t key_a = cs_guest_alloc(16, 16), out_a = cs_guest_alloc(256, 16);
    for (int i = 0; i < 16; i++) mem[key_a + i] = (uint8_t)i;
    cpu.x[0] = key_a; cpu.x[1] = 128; cpu.x[2] = out_a;
    call_import(&cpu, mem, PLT_AES_SET_ENCRYPT_KEY);
    uint32_t w0 = *(uint32_t *)(mem + out_a), w4 = *(uint32_t *)(mem + out_a + 16);
    CHECK(cpu.x[0] == 0, "AES PLT redirect ret 0");
    CHECK(w0 == 0x00010203u && w4 == 0xd6aa74fdu, "AES PLT redirect key expansion words");

    printf(failures ? "DISPATCH TEST FAILED (%d)\n" : "DISPATCH TEST ALL OK\n", failures);
    return failures ? 1 : 0;
}
