# ELF64 census ù `libCVNN.so` (2,181,968 bytes)

| Section | Address | Size | Role |
|---|---|---|---|
| `.note.gnu.build-id` | 0x200 | 36 |  |
| `.hash` | 0x228 | 9,064 |  |
| `.gnu.hash` | 0x2590 | 9,612 |  |
| `.dynsym` | 0x4b20 | 29,592 |  |
| `.dynstr` | 0xbeb8 | 48,124 |  |
| `.gnu.version` | 0x17ab4 | 2,466 |  |
| `.gnu.version_r` | 0x18458 | 96 |  |
| `.rela.dyn` | 0x184b8 | 126,936 |  |
| `.rela.plt` | 0x37490 | 10,224 |  |
| `.plt` | 0x39c80 | 6,848 |  |
| `.text` | 0x3b740 | 1,662,304 | code |
| `.rodata` | 0x1d14a0 | 33,393 | read-only data |
| `.eh_frame_hdr` | 0x1d9714 | 36,116 |  |
| `.eh_frame` | 0x1e2428 | 141,976 | unwind |
| `.gcc_except_table` | 0x204ec0 | 4,640 |  |
| `.note.android.ident` | 0x2060e0 | 152 |  |
| `.init_array` | 0x20a1b0 | 8 | global ctors |
| `.fini_array` | 0x20a1b8 | 16 | global dtors |
| `.data.rel.ro` | 0x20a1c8 | 51,616 | vtables/pointers |
| `.dynamic` | 0x216b68 | 528 |  |
| `.got` | 0x216d78 | 4,744 | GOT |
| `.data` | 0x218000 | 672 | initialised globals |
| `.bss` | 0x2182a0 | 2,192 | zero globals |
| `.comment` | 0x0 | 303 |  |
| `.shstrtab` | 0x0 | 251 |  |

.symtab present: False

## .dynsym: 831 FUNC defined, 117 FUNC undefined, 274 OBJECT defined

Undefined imports by group:
- C / libc / libm / pthread: 114
- C++ ABI/runtime: 2
- __android_log (shim): 1

Defined non-OpenCV/non-std exports (sample):
- `_ZN4CVNN13OpCommonUtils18unravelIndexHelperEPiPKiii`
- `_ZN4CVNN11TensorUtils20setTensorSupportPackEPKNS_6TensorEb`
- `_Znam`
- `_ZN4CVNN6TensorD1Ev`
- `_ZN4CVNN6Tensor7destroyEPS0_`
- `_ZN4CVNN12SizeComputer12computeFlopsEPKNS_2OpERKNSt6__ndk16vectorIPNS_6TensorENS4_9allocatorIS7_EEEESC_`
- `_ZN4CVNN13WrapExecution17copyReplaceTensorEPKNS_6TensorEPS1_`
- `__cxa_demangle`
- `_ZN4CVNN14CPUResizeCache7releaseEv`
- `_ZN4CVNN2CV6Matrix7preSkewEffff`
- `_ZN4CVNN6Tensor5cloneEPKS0_b`
- `_ZN4CVNN20DeferBufferAllocator13createMemNodeEm`
- `_ZNKSt8bad_cast4whatEv`
- `_ZN4CVNN11Interpreter15updateCacheFileEPNS_7SessionEi`
- `_ZN4CVNN2CV12ImageProcessD1Ev`
- `_ZN4CVNN20EagerBufferAllocator8endGroupEv`
- `_ZN4CVNN2CV12ImageProcess9setMatrixERKNS0_6MatrixE`
- `_ZN4CVNN10FileLoader5writeEPKcNSt6__ndk14pairIPKvmEE`
- `_ZN4CVNN11Interpreter13createSessionERKNS_14ScheduleConfigE`
- `_ZN4CVNN13OpCommonUtils20opCompabilityForLowpEPKNS_2OpEi`
- `_ZN4CVNN12SizeComputer17computeOutputSizeEPKNS_2OpERKNSt6__ndk16vectorIPNS_6TensorENS4_9allocatorIS7_EEEESC_`
- `_Unwind_GetGR`
- `_ZN4CVNN20EagerBufferAllocator4freeENS_8MemChunkE`
- `_ZN4CVNN11TensorUtils8FuseWrap5applyERKNS_6Tensor14InsideDescribe6RegionERS4_`
- `_ZN4CVNN12OperatorInfoD1Ev`
- `__register_frame`
- `_ZN4CVNN6TensorD2Ev`
- `_ZN4CVNN11TensorUtils14compareTensorsEPKNS_6TensorES3_fbbb`
- `_ZN4CVNN2CV6Matrix12setTranslateEff`
- `_ZdaPvSt11align_val_t`

(total non-OpenCV/non-std defined FUNC exports: 463)

---

