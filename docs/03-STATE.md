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

## Phase 4a (done)
- APK OpenCV identified as a custom **3.4.2** build (`opencv-mobile`). Guest `cv::Mat` layout
  (96B) verified against both 3.4.2 headers and recompiled ctor field offsets:
  flags@0 dims@4 rows@8 cols@12 data@16 datastart@24 dataend@32 datalimit@40 allocator@48
  u@56 size.p@64 step.p@72 step.buf@80. Type: depth=flags&7, cn=((flags>>3)&511)+1, CONT=1<<14.
- `runtime/cv_shim.c`: guest-layout Mat lifecycle (external/scalar/ROI ctors, create, copySize,
  clone, copyTo, reshape, convertTo, setTo, release/deallocate, zeros) with fake UMatData
  (refcount huge so guest-inline release() leaks instead of virtual-unmap crashing),
  plus blur/GaussianBlur, cvtColor, erode/dilate/morphologyEx, getStructuringElement,
  bitwise/absdiff/compare, split/merge, resize, copyMakeBorder, integral, sum/mean/meanStdDev,
  minMaxLoc, normalize (MINMAX/L2/INF), distanceTransform (L2 EDT/L1/C), connectedComponents
  (+Stats), remap, boundingRect, minAreaRect, RotatedRect::points, MatConstIterator::seek,
  MatExpr operators (+,abs,>,>=,<=,*,/). Covers 57 of libmagicenhancer's 64 cv imports.
- Verified: `runtime/test_cv_shim.c` ALL OK (zeros, GaussianBlur vs analytic kernel, cvtColor
  fixed-point luma, integral, structuring element + erode, boundingRect) through real PLT
  addresses; dispatch/AES regressions still pass. Link tests with runtime/cv_shim.c included.

## Phase 4b (done, parts 1-3)
- findContours (Moore tracing + component tree, RETR modes, hierarchy), floodFill, inpaint
  (diffusion), SVD (one-sided Jacobi), imread/imwrite via vendored stb_image.
- libc++ shim: operator new/delete -> guest arena, to_string/stoi/stod, mutex/locale/ios
  stubs, exception ctors/what (no unwinding), guest threads on host threads.
- **PLT0 is 32 bytes** in these libs (entries start at plt+32) — gen_plt_map now decodes
  each slot's GOT reference. Emitter fixes: CALL to PLT goes via call_import;
  ExclusiveMonitorPass consumes the monitor (ldaxr sets it) — previous polarity hung
  every stlxr spinlock forever.
- libCVNN.so recompiled whole (2,691 funcs) via recomp/emit_all_aarch64.py and linked as a
  second guest image at base 0x4000000 in one shared mem (dispatch CS_MULTI_LIB routing,
  cross-lib export tables from tools/gen_exports.py, veneer decode in cs_unresolved_call).
  Verified: cross-lib CVNN::Tensor::create/shape/setTensorSupportPack through magic PLT.
  Note CVNN::Tensor::shape() returns a {size_t n; int* data} ref object in this build.

## Phase 4c (done except deshadow E2E)
- libMNN.so (2,484 funcs) + libncnn.so/ccinn (2,036 funcs) whole-lib emit-all as 3rd/4th
  guest images (registry dispatch, bases cvnn@0x800000 mnn@0x1000000 ncnn@0x1800000).
  ccinn::Net lives in libncnn.so (found by scanning all 69 APK libs).
- Ghidra recovery: AddAndDumpFunctions recovered functions Ghidra missed (MNN +1,930,
  CVNN +1,767, magic +202, ncnn +235) from vtable/branch targets; emit_all merges dumps
  and tail-splits embedded entries reached by CALL/veneer branches.
- std_shim += POSIX fd I/O, stdio (fopen/fread/fprintf/sprintf...), opendir/readdir,
  stat/access/mkdir, real pthread mutex/condvar registries, guest threads.
- Verified: 4-image cross-lib Tensor create/shape/setPack; dispatch/CV/AES regressions.

## Known blocker: deshadow E2E (runtime/test_desadow.c)
Progress: init_model succeeds fully (3 InferNets, encrypted models decrypted via
in-lib AES, MNN+CVNN sessions created, thread pool with real condvars). The
reserve corruption was root-caused to SLEIGH SIMD chunk registers (reg20488 =
q0 high half) being stored disjointly from q0 — fixed in the emitter.
Current blocker: MNN Session::resize (called from dispatch at runSession entry)
returns error keeping the needs-resize flag set (some module resize fails), so
output tensor dims stay 0 and cvt_type_and_resize aborts in cv::resize on an
empty Mat. Dispatch workaround clears the flag and calls Session::resize first;
modules then execute but output dims are still 0.
Next: trace which module resize fails in Session::resize (FUN_00157900 /
FUN_0015a00c per-module calls) — likely dims propagating from the session input
tensor created by to_tensor (prepare_image resize chain).

## Phase 5 (next)
- Fix the reserve miscompilation -> deshadowImagePtrNew runs E2E in the harness.
- cs_api.dll (cs_init/cs_deshadow) + CamScannerPC GUI "1:1 native" button via ctypes.
- pagescanner emit-all as 5th image for ScanImgPNew (DetectBorder/Dewarp roots).
