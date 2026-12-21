# 02 — Architecture (observed)

APK: `com.intsig.camscanner` 7.31.5, arm64-v8a only, 69 libs / 132 MB uncompressed.
Java side is a packed shell (6 top-level classes via REA/JADX); real UI is Flutter/Dart.

Native core (the 1:1 target), see analysis/reports/elf-census.md:

```
libpagescanner.so    2775 FUNC defined (incl. bundled cv C-API/Eigen/VLFeat), 278 undef
  imports: 131 libc/libm/pthread, 55 cv::, 51 std::__ndk1, 3 AndroidBitmap, 1 __android_log
  own: pagescan::calcCurvature, turnpage::BlurValue, image_stitch_silver_bullet::, MeshGrid, dewarp

libmagicenhancer.so  278 FUNC defined, 209 undef; .text only 313,648 B, .rodata 5.0 MB (models)
  imports: 64 cv::, 55 libc, 24 std::__ndk1, 16 CVNN::, 3 AndroidBitmap
  own: scanet::InferNet/enhance_pix/do_warp, shadow_detect::ShadowInferNet/cam_region_grow_fast,
       model_cipher::decrypt/warp_key, zawu::InferNet (YOLO-ish), INTSIG_AES
  JNI: Java_..._MagicEnhancer_deshadowImagePtrNew / deshadowFileNew / fingerDetectPtr(Old)

libCVNN.so           NN interpreter (CVNN::Interpreter), used by both enhance + classifier libs
libopencv.so         standard OpenCV — DO NOT recompile; link PC OpenCV, convert cv::Mat at shim boundary
```

Unlike Asphalt 6 (full .symtab, 29,810 named funcs): these libs are stripped (dynsym only).
Ghidra found 935 functions in libmagicenhancer (auto-analysis) — see pcode-census-magic.md.

## PC architecture (planned, mirrors Asphalt runtime/)
```
CamScannerPC GUI (existing Python/tkinter front-end, or Win32 later)
  -> C ABI shim: int cs_scan(const unsigned char* bgr,int w,h, unsigned char* out, int mode)
      -> recompiled C (emit_c_aarch64) functions rooted at JNI entries above
      -> runtime/: guest mem (64-bit VA), imports_table (AndroidBitmap->direct buffer,
         __android_log->printf, libc++ shims with guest layout, cv::* -> PC OpenCV)
```
Hard parts: libc++ ABI (guest __ndk1 std::string/vector/map layout vs MinGW libstdc++),
cv::Mat layout/version match at the shim boundary, encrypted NN model via model_cipher,
AArch64 atomics (ldaxr/stlxr in lowpriolock) and NEON q-regs in cpu state.
