# P-code census — libmagicenhancer.so (AArch64, Ghidra 12.2 headless, WSL)

Dump: `analysis/reports/magic_pcode.tsv` (generated, gitignored) via `recomp/ghidra_scripts/DumpPcode.java`.
935 functions, 64,257 instructions, 240,510 P-code ops. 166 distinct mnemonics.

## Top P-code opcodes
COPY 80435, INT_ADD 37967, LOAD 15034, STORE 14537, INT_EQUAL 13944, INT_SLESS 11361,
INT_ZEXT 8394, INT_CARRY/SCARRY 7581, CBRANCH 7424, CALL 3840, CALLOTHER 1183, BRANCHIND 366.

## Top mnemonics
ldr 8185, add 7533, mov 7439, str 5834, bl 3840, cmp 3080, stp 2936, ldp 1913,
adrp 1846, stur 1513, cbz/cbnz ~2200, b.ne/b.lt 924 ea, ldaxr/stlxr 468 ea (spinlock atomics), fmov 385.

## Register varnodes (AArch64 SLEIGH names)
x0-x30, w0-w30 (32-bit views), sp, pc, q0-q31 / s0.. (NEON/FP), NZCV helpers
NG/ZR/CY/OV + tmpNG/tmpZR/tmpCY/tmpOV (same tmp-flag pattern as ARMv7 cpu.h), scratch tmp_ldXn.
709 distinct reg names total — emitter must allocate generic temps for unknown reg varnodes.

## Emitter implications (vs Asphalt ARMv7 emit_c.py)
- Core INT/COPY/LOAD/STORE/CBRANCH machinery reusable (~95% of ops).
- New: AArch64 reg-name map (x/w aliasing: w write zero-extends x), q/s/d/b vector views,
  CALLOTHER userops (atomics ldaxr/stlxr, FP compares), adrp page-rel addressing (already just ADD in P-code).
- cpu state: see runtime/cpu_aarch64.h.
