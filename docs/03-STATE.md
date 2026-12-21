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

## Phase 3 (done)
- `tools/gen_plt_map.py` -> `runtime/plt_map_<lib>.h` (plt, symbol, defval) + plt-defs file.
- `runtime/dispatch_aarch64.c`: call_import resolves PLT -> defined-symbol redirect
  (call_target) or host shim: AndroidBitmap_* (guest-arena bitmap registry +
  cs_register_bitmap/cs_bitmap_copyback), __android_log, guest-arena malloc/free,
  libc string/mem + libm forwards, pthread no-ops/pthread_once, clock_gettime.
  Unknown imports (cv::/MNN/CVNN/libc++) abort with symbol name (Phase 4).
- Emitter follows same-lib PLT defs in closures (--plt-defs); POPCOUNT + remaining
  NEON userops (saturating/narrowing/rev64/tbl/reductions) implemented;
  9-byte varnode fixes (int72_t/mask literals).
- Verified: dispatch unit test ALL OK (lockPixels copy, malloc, memcpy, AES PLT redirect);
  pagescanner ScanImgPNew closure (1,060 funcs) and magic deshadowBitmap (121 funcs) compile clean.
- Note: every JNI root still needs 44-116 cv/MNN/CVNN undefs at runtime — Phase 4 is
  the cv::Mat shim boundary (check Android OpenCV version in libopencv.so vs PC OpenCV layout).

## Phase 4 (next)
- cv::* shim layer over PC OpenCV with guest-layout cv::Mat conversion; start with the
  ~64 cv imports of libmagicenhancer (Mat ctor/zeros/create/GaussianBlur/findContours/...).
- MNN/CVNN interpreter shim or recompile libCVNN.so; model_cipher model extraction.
- libc++ guest-layout shims for std::string/vector/map used across the boundary.
- PC front-end: call recompiled deshadow/scan roots from CamScannerPC GUI (../CamScannerPC).
