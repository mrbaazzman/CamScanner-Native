# ELF64 census ù `libmagicenhancer.so` (5,528,096 bytes)

| Section | Address | Size | Role |
|---|---|---|---|
| `.note.gnu.build-id` | 0x200 | 36 |  |
| `.hash` | 0x228 | 4,420 |  |
| `.dynsym` | 0x1370 | 13,968 |  |
| `.dynstr` | 0x4a00 | 31,056 |  |
| `.gnu.version` | 0xc350 | 1,164 |  |
| `.gnu.version_r` | 0xc7e0 | 64 |  |
| `.rela.dyn` | 0xc820 | 10,632 |  |
| `.rela.plt` | 0xf1a8 | 8,472 |  |
| `.plt` | 0x112c0 | 5,680 |  |
| `.text` | 0x128f0 | 313,648 | code |
| `.rodata` | 0x5f220 | 5,044,962 | read-only data |
| `.eh_frame_hdr` | 0x52ed04 | 3,900 |  |
| `.eh_frame` | 0x52fc40 | 18,408 | unwind |
| `.gcc_except_table` | 0x534428 | 60,436 |  |
| `.note.android.ident` | 0x54303c | 152 |  |
| `.init_array` | 0x553308 | 152 | global ctors |
| `.fini_array` | 0x5533a0 | 16 | global dtors |
| `.data.rel.ro` | 0x5533b0 | 3,208 | vtables/pointers |
| `.dynamic` | 0x554038 | 624 |  |
| `.got` | 0x5542a8 | 3,416 | GOT |
| `.data` | 0x555000 | 376 | initialised globals |
| `.bss` | 0x555178 | 1,264 | zero globals |
| `.comment` | 0x0 | 363 |  |
| `.shstrtab` | 0x0 | 247 |  |

.symtab present: False

## .dynsym: 278 FUNC defined, 209 FUNC undefined, 60 OBJECT defined

Undefined imports by group:
- cv:: (OpenCV): 64
- C / libc / libm / pthread: 55
- other C++ (own/other libs): 31
- std::__ndk1 (libc++): 24
- CVNN:: (own/NN runtime): 16
- C++ ABI/runtime: 15
- AndroidBitmap (shim): 3
- __android_log (shim): 1

Defined non-OpenCV/non-std exports (sample):
- `_ZN12model_cipher7decryptEPKhlRKNSt6__ndk112basic_stringIcNS2_11char_traitsIcEENS2_9allocatorIcEEEERNS2_3mapIS8_NS2_6vectorIhNS6_IhEEEENS2_4lessIS8_EENS6_INS2_4pairIS9_SE_EEEEEE`
- `_ZN6scanet8InferNet11initsessionEiibii`
- `_ZTv0_n24_NSt6__ndk114basic_ofstreamIcNS_11char_traitsIcEEED1Ev`
- `_ZN13shadow_detect14ShadowInferNetC1EPKvmii`
- `Java_com_intsig_nativelib_MagicEnhancer_fingerDetectPtrOld`
- `_ZN13shadow_detect20cam_region_grow_fastERKN2cv3MatES3_RKNS_16RegionGrowParamsE`
- `_ZN12model_cipher8warp_keyERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEERNS0_6vectorIhNS4_IhEEEE`
- `_ZN4zawu19nonMaxiumSupressionENS_13RawYoloResultERNSt6__ndk16vectorINS_9DetResultENS1_9allocatorIS3_EEEEffb`
- `_ZN13shadow_detect10init_modelENSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEEib`
- `_ZN13shadow_detect14ShadowInferNetD2Ev`
- `_ZN4zawu8InferNet9initilizeEPKvmiii`
- `Java_com_intsig_nativelib_MagicEnhancer_deshadowImagePtrNew`
- `_ZTv0_n24_NSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED1Ev`
- `_ZN10INTSIG_AES19AES_set_encrypt_keyEPKhiPNS_10aes_key_stE`
- `_ZN5TimerD2Ev`
- `_ZTv0_n24_NSt6__ndk114basic_ifstreamIcNS_11char_traitsIcEEED0Ev`
- `_ZN10INTSIG_AES19AES_set_decrypt_keyEPKhiPNS_10aes_key_stE`
- `Java_com_intsig_nativelib_MagicEnhancer_fingerDetectPtr`
- `_ZN6scanet11enhance_pixENS_16ParamsEnhancePixEii`
- `_Z11lowpriolockv`
- `_ZN12model_cipher7encryptERKNSt6__ndk112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEES8_`
- `Java_com_intsig_nativelib_MagicEnhancer_deshadowFileNew`
- `_ZN13shadow_detect14visualize_attnERKN2cv3MatES3_RKNS_16RegionGrowParamsE`
- `_ZN6scanet13release_modelEi`
- `_ZN6scanet7do_warpEN2cv3MatERS1_S1_iii`
- `_ZN6scanet29InitSilverBulletDewarpContextEi`
- `_ZNK13shadow_detect14ShadowInferNet14checkSessionIDEi`
- `_ZN6scanet8InferNet9initilizeENSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEiibii`
- `_ZN13shadow_detect14ShadowInferNetC1ENSt6__ndk112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEii`
- `_ZN6scanet14if_find_fingerERKN2cv3MatERNSt6__ndk16vectorINS5_IiNS4_9allocatorIiEEEENS6_IS8_EEEEi`

(total non-OpenCV/non-std defined FUNC exports: 172)

---

# ELF64 census ù `libpagescanner.so` (12,909,032 bytes)

| Section | Address | Size | Role |
|---|---|---|---|
| `.note.gnu.build-id` | 0x200 | 36 |  |
| `.hash` | 0x228 | 21,580 |  |
| `.dynsym` | 0x5678 | 80,160 |  |
| `.dynstr` | 0x18f98 | 163,774 |  |
| `.gnu.version` | 0x40f56 | 6,680 |  |
| `.gnu.version_r` | 0x42970 | 96 |  |
| `.rela.dyn` | 0x429d0 | 144,312 |  |
| `.rela.plt` | 0x65d88 | 35,160 |  |
| `.plt` | 0x6e6e0 | 23,472 |  |
| `.text` | 0x74290 | 2,903,496 | code |
| `.rodata` | 0x339080 | 8,794,293 | read-only data |
| `.eh_frame_hdr` | 0xb9c138 | 43,428 |  |
| `.eh_frame` | 0xba6ae0 | 219,520 | unwind |
| `.gcc_except_table` | 0xbdc460 | 392,288 |  |
| `.note.android.ident` | 0xc3c0c0 | 152 |  |
| `.init_array` | 0xc401f0 | 320 | global ctors |
| `.fini_array` | 0xc40330 | 16 | global dtors |
| `.data.rel.ro` | 0xc40340 | 50,520 | vtables/pointers |
| `.dynamic` | 0xc4c898 | 592 |  |
| `.got` | 0xc4cae8 | 13,584 | GOT |
| `.data` | 0xc50000 | 12,608 | initialised globals |
| `.bss` | 0xc53140 | 28,280 | zero globals |
| `.comment` | 0x0 | 363 |  |
| `.shstrtab` | 0x0 | 247 |  |

.symtab present: False

## .dynsym: 2775 FUNC defined, 278 FUNC undefined, 244 OBJECT defined

Undefined imports by group:
- C / libc / libm / pthread: 131
- cv:: (OpenCV): 55
- std::__ndk1 (libc++): 51
- other C++ (own/other libs): 22
- C++ ABI/runtime: 15
- AndroidBitmap (shim): 3
- __android_log (shim): 1

Defined non-OpenCV/non-std exports (sample):
- `_ZN8CRSpline2EqEfRK4vec3S2_S2_S2_`
- `_ZN26image_stitch_silver_bullet14check_deadlineERKNSt6__ndk16chrono10time_pointINS1_12steady_clockENS1_8durationIxNS0_5ratioILl1ELl1000000000EEEEEEEPKc`
- `vl_imintegral_f`
- `_ZN10Statistics18getMeanAndVarianceIdEEvRKNSt6__ndk16vectorIT_NS1_9allocatorIS3_EEEERdS9_`
- `_ZN8pagescan13calcCurvatureERKN2cv6Point_IiEES4_S4_`
- `cvSeqPushFront`
- `cvAddS`
- `cvCvtSeqToArray`
- `_ZNK5Eigen19HouseholderSequenceINS_6MatrixIdLin1ELin1ELi0ELin1ELin1EEENS1_IdLin1ELi1ELi0ELin1ELi1EEELi1EE6evalToIS2_NS1_IdLi1ELin1ELi1ELi1ELin1EEEEEvRT_RT0_`
- `releaseDewarpImage`
- `_ZNK11MultiImages37getImagesFeaturesMaskByMatchingPointsEv`
- `_ZN10StatisticsC1IfEERKNSt6__ndk16vectorIT_NS1_9allocatorIS3_EEEE`
- `_ZNK8MeshGrid20getInterpolateVertexERKN2cv6Point_IfEE`
- `cvGetRootFileNode`
- `_ZN9ImageDataC1ERKS_`
- `vl_imconvcoltri_d`
- `vl_rand_permute_indexes`
- `cvGraphRemoveEdge`
- `cvGraphRemoveVtxByPtr`
- `_ZNK27Active4BundleAdjusterReproj16buildCameraStateEi`
- `cvGet2D`
- `_Z18ApapStitchInThreadPv`
- `cvSetAdd`
- `_ZNK8MeshGrid11getVerticesEv`
- `_ZN9ImageDataC1ERKN2cv3MatEPFKbdRK10StatisticsES9_iiddddPKNSt6__ndk112basic_stringIcNSA_11char_traitsIcEENSA_9allocatorIcEEEE`
- `cvSolve`
- `_ZN5Eigen8internal11gebp_kernelIddlNS0_16blas_data_mapperIdlLi0ELi0ELi1EEELi6ELi4ELb0ELb0EEclERKS3_PKdS8_llldllll`
- `_ZN8turnpage9BlurValueERKN2cv3MatE`
- `cvRepeat`
- `_Z17applyTransform3x3IdEN2cv6Point_IT_EES2_S2_RKNS0_3MatE`

(total non-OpenCV/non-std defined FUNC exports: 1025)

---

