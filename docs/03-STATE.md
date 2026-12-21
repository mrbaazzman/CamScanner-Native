# 03 — State

## Phase 1 (done)
ELF64 census (`tools/elf_census.py`), Ghidra 12.2 P-code dumps (WSL):
libmagicenhancer 935 funcs / 240k ops; libpagescanner 5,668 funcs / 2.1M ops.

## Phase 2 (done)
- `recomp/elf_image64.py` — ELF64/AArch64 loader + RELA verifier. Both libs: 0 bad relocs
  (magic 796, pagescanner 7,478). Unresolved slots get synthetic import addresses (0x7000000+16*i).
- `recomp/emit_c_aarch64.py` — adapted from Asphalt emit_c.py: AArch64 reg map (x/w/views,
  q/s/d/h/b, ureg[] for unnamed SLEIGH regs, tpidr_el0), 64-bit targets, NEON lane helpers,
  ExclusiveMonitorPass/Status (single-thread: always succeeds), odd-size (3/5/6/7B) load/store.
  Key fix vs ARMv7 emitter: SLEIGH intra-instruction branches (csel etc. encode
  `CBRANCH const:N` = skip N P-code ops) — emitted as intra-insn labels.
- Verified: `INTSIG_AES::AES_set_encrypt_key` recompiled, runs in `runtime/test_harness.c`
  over the relocated guest image, output bit-exact vs FIPS-197 AES-128 key expansion
  (16/16 words, rounds=10). `deshadowBitmap` closure (39 funcs) compiles clean.

## Phase 3 (next)
- `runtime/dispatch_aarch64.c`: call_import/call_indirect via rela.plt map
  (tools/gen_plt_map.py), init_array runners, guest TLS block for tpidr_el0.
- imports_table: AndroidBitmap_* (buffer tokens), __android_log, libc/libm host forwards,
  libc++ guest-layout shims, cv::* via PC OpenCV conversion (check Android OpenCV version
  in libopencv.so vs PC Mat layout first), CVNN interpreter (libCVNN.so recomp or shim).
- libpagescanner roots: find its JNI entries in dump, same closure+compile pass.
- PC front-end: call recompiled deshadow/scan roots from CamScannerPC GUI (../CamScannerPC).
