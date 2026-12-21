# 01 — Target

Static AArch64 -> P-code -> C11 -> MinGW-w64 x86-64 recompilation (same pipeline as
Asphalt5/6-Native) of the CamScanner 7.31.5 (7.31.5.2612100000) *core scanning libs only*,
with a new PC UI front-end. No emulator, no Android runtime, no Flutter.

In scope (1:1 recompiled):
- `libpagescanner.so` 12.9 MB (.text 2.9 MB) — page edge detect, perspective/dewarp (`pagescan::`, `turnpage::`, mesh/dewarp)
- `libmagicenhancer.so` 5.5 MB (.text 314 KB) — Magic enhance / deshadow / finger clean (`scanet::`, `shadow_detect::`), JNI roots `Java_com_intsig_nativelib_MagicEnhancer_*`
- `libCVNN.so` 2.2 MB — NN interpreter needed by magicenhancer (assess in phase 2; model weights live in .rodata/assets, `model_cipher::decrypt`)

Out of scope: `libapp.so` (43.6 MB Dart AOT) + `libflutter.so` (10.5 MB) UI/engine,
packed Java shell (`s.h.e.l.l.*`, runtime-decrypted DEX), ads/billing/push/account SDKs,
and OpenCV itself (linked from PC build, not recompiled).

User supplies their own APK. No copyrighted files in repo (libs/pcode dumps gitignored).
