/* Smoke-test harness: run a recompiled guest function over a flat guest image.
 * Usage: test_harness <guest.bin> <fn_guest_addr_hex> <x0_hex> <x1_dec> <x2_hex> <out_len_dec>
 * Guest layout: image at 0, heap arena after image (KEY_ADDR/OUT_ADDR below must match python side). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cpu_aarch64.h"

uint64_t guest_mem_size;
void guest_fault(uint64_t addr, int write) {
    fprintf(stderr, "guest_fault addr=0x%llx write=%d\n", (unsigned long long)addr, write);
    abort();
}
void call_import(Cpu *c, uint8_t *mem, uint64_t plt) {
    (void)c; (void)mem;
    fprintf(stderr, "unexpected call_import plt=0x%llx\n", (unsigned long long)plt);
    abort();
}

void fn_05dde8(Cpu *c, uint8_t *mem); /* AES_set_encrypt_key closure entry */

static Cpu cpu; /* 41KB ureg array: keep off stack */

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s guest.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen guest"); return 2; }
    fseek(f, 0, SEEK_END);
    long img = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint64_t arena = 0x100000; /* 1MB heap after image */
    guest_mem_size = (uint64_t)img + arena;
    uint8_t *mem = calloc(1, guest_mem_size);
    if (fread(mem, 1, img, f) != (size_t)img) { fprintf(stderr, "short read\n"); return 2; }
    fclose(f);

    uint64_t key_addr = (uint64_t)img + 0x1000;
    uint64_t out_addr = (uint64_t)img + 0x2000;
    static const uint8_t key[16] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    memcpy(mem + key_addr, key, 16);
    memset(&cpu, 0, sizeof cpu);
    cpu.x[0] = key_addr;
    cpu.x[1] = 128;
    cpu.x[2] = out_addr;
    cpu.sp = guest_mem_size - 0x1000;
    cpu.tpidr_el0 = (uint64_t)img + 0x8000; /* dummy TLS block inside arena */
    fn_05dde8(&cpu, mem);
    printf("ret x0=%lld x1=0x%llx x2=0x%llx sp=0x%llx\n", (long long)cpu.x[0],
           (unsigned long long)cpu.x[1], (unsigned long long)cpu.x[2], (unsigned long long)cpu.sp);
    printf("expanded key (first 64 bytes): ");
    for (int i = 0; i < 64; i++) printf("%02x", mem[out_addr + i]);
    printf("\nrounds/x2 field @240: %u\n", *(uint32_t *)(mem + out_addr + 240));
    return 0;
}
