#!/usr/bin/env python3
"""Emit C from Ghidra P-code for AArch64 ELFs (CamScanner libpagescanner/libmagicenhancer)."""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from pcode import parse, Func, Insn, Op, Varnode  # noqa: E402

# ELF .plt range (guest offsets, image_base-relative); set from --plt-start/--plt-end.
PLT_START = 0
PLT_END = 0
IMAGE_BASE = 0x100000  # Ghidra ELF load base recorded in dump header H line
PLT_DEFS = {}  # plt guest addr -> defined guest addr (same-lib PLT calls), from --plt-defs
PREFIX = ""        # symbol prefix for multi-lib linking (fn_/call_target/call_indirect)
GUEST_BASE = 0     # guest load base for multi-image runtime (0 = legacy single-image)


def _apply_prefix(text):
    if not PREFIX:
        return text
    text = re.sub(r"\bfn_", PREFIX + "fn_", text)
    text = re.sub(r"\bcall_target\b", PREFIX + "call_target", text)
    text = re.sub(r"\bcall_indirect\b", PREFIX + "call_indirect", text)
    return text


def call_targets(func: Func):
    """Direct CALL targets of a function as ELF addresses."""
    for insn in func.insns:
        for op in insn.ops:
            if op.opcode != "CALL":
                continue
            v = op.ins[0]
            if v.is_ram:
                yield int(v.value, 10)
            elif v.is_const:
                yield int(v.value, 10) - IMAGE_BASE


def collect_closure(root: Func, by_entry: dict):
    seen = set()
    order = []
    externals = set()
    pending = [root]
    while pending:
        f = pending.pop()
        if f.entry in seen:
            continue
        seen.add(f.entry)
        order.append(f)
        for target in call_targets(f):
            if target in by_entry and not (PLT_START <= target < PLT_END):
                if target not in seen:
                    pending.append(by_entry[target])
            else:
                externals.add(target)
                dv = PLT_DEFS.get(target)  # PLT to a same-lib defined symbol: follow it too
                if dv is not None and dv in by_entry and dv not in seen:
                    pending.append(by_entry[dv])
    order.sort(key=lambda f: f.entry)
    return order, externals


def emit_closure(root: Func, by_entry: dict, image_base: int = 0x100000) -> str:
    order, externals = collect_closure(root, by_entry)
    lines = []
    lines.append("/* generated from Ghidra P-code; literal instruction machines */")
    lines.append(f"/* closure of fn_{root.entry:06x}: {len(order)} functions, "
                 f"{len(externals)} external target(s) */")
    lines.append('#include "cpu_aarch64.h"')
    lines.append('#include "mem_aarch64.h"')
    lines.append("#include <math.h>")
    lines.append("")
    lines.append(PRELUDE.rstrip())
    lines.append("")
    lines.append("void call_target(Cpu *c, uint8_t *mem, uint64_t target);")
    lines.append("void call_indirect(Cpu *c, uint8_t *mem, uint64_t target);")
    lines.append("void call_import(Cpu *c, uint8_t *mem, uint64_t plt);")
    lines.append("int cs_unresolved_call(Cpu *c, uint8_t *mem, uint64_t target);")
    lines.append("")
    for f in order:
        lines.append(f"void fn_{f.entry:06x}(Cpu *c, uint8_t *mem);")
    lines.append("")
    for f in order:
        lines.append(Emitter(f, image_base).emit_body())
    lines.append("")
    lines.append("void call_target(Cpu *c, uint8_t *mem, uint64_t target) {")
    lines.append("    switch (target) {")
    for f in order:
        lines.append(f"    case 0x{f.entry + GUEST_BASE:06x}ull: fn_{f.entry:06x}(c, mem); return;")
    lines.append("    default: if (!cs_unresolved_call(c, mem, target)) guest_fault(target, 1); return;")
    lines.append("    }")
    lines.append("}")
    lines.append("")
    lines.append("void call_indirect(Cpu *c, uint8_t *mem, uint64_t target) {")
    lines.append("    call_target(c, mem, target);")
    lines.append("}")
    return _apply_prefix("\n".join(lines) + "\n")


REGS = {
    "sp": "c->sp", "lr": "c->x[30]", "pc": "c->pc",
    "fpscr": "c->fpcr", "fpcr": "c->fpcr", "fpsr": "c->fpsr",
}


def _simd_chunk(name: str):
    """Unnamed SLEIGH regs in the z/TMPZ files (0x5000/0x4800, 32B stride):
    chunk 1 is the high 64 bits of q_n/TMPQn. Returns (kind, n, chunk) or None."""
    m = re.fullmatch(r"reg(\d+)", name)
    if not m:
        return None
    off = int(m.group(1))
    for base, kind, cnt in ((0x5000, "z", 32), (0x4800, "tmpz", 6)):
        if base <= off < base + 32 * cnt:
            return kind, (off - base) // 32, ((off - base) % 32) // 8
    return None


def reg_expr(name: str, size: int = 8) -> str:
    m = re.fullmatch(r"([xw])(\d+)", name)
    if m:
        n = int(m.group(2))
        if name[0] == "w":
            return f"(uint32_t)c->x[{n}]"
        return f"(uint64_t)c->x[{n}]" if size == 8 else f"(uint32_t)c->x[{n}]"
    sc = _simd_chunk(name)
    if sc:
        kind, n, chunk = sc
        if chunk == 1:
            if kind == "z":
                return f"(uint64_t)(cpu_get_q(c, {n}) >> 64)"
            return f"(uint64_t)(c->TMPQ{n + 1} >> 64)"
        if chunk == 0:  # named d/tmpd views normally; safety net
            return f"cpu_get_d(c, {n})" if kind == "z" else f"c->TMPD{n + 1}"
        return f"c->ureg[{int(name[3:]) - 16384}]"  # upper z chunks: scratch only
    m = re.fullmatch(r"reg(\d+)", name)
    if m:
        return f"c->ureg[{int(m.group(1)) - 16384}]"
    if name in REGS:
        return REGS[name]
    if re.fullmatch(r"q\d+", name):
        return f"cpu_get_q(c, {int(name[1:])})"
    if re.fullmatch(r"s\d+", name):
        return f"cpu_get_s(c, {int(name[1:])})"
    if re.fullmatch(r"d\d+", name):
        return f"cpu_get_d(c, {int(name[1:])})"
    if re.fullmatch(r"h\d+", name):
        return f"cpu_get_h(c, {int(name[1:])})"
    if re.fullmatch(r"b\d+", name):
        return f"cpu_get_b(c, {int(name[1:])})"
    return f"c->{name}"


def reg_write(name: str, expr: str, size: int) -> str:
    cast = cast_expr(expr, size)
    sc = _simd_chunk(name)
    if sc:
        kind, n, chunk = sc
        if chunk == 1:
            if kind == "z":
                return (f"cpu_set_q(c, {n}, (cpu_get_q(c, {n}) & 0xffffffffffffffffull) | "
                        f"((unsigned __int128)(uint64_t)({expr}) << 64));")
            return (f"c->TMPQ{n + 1} = (c->TMPQ{n + 1} & "
                    f"(unsigned __int128)0xffffffffffffffffull) | ((unsigned __int128)(uint64_t)({expr}) << 64);")
        if chunk == 0:
            return f"cpu_set_d(c, {n}, {cast});" if kind == "z" else f"c->TMPD{n + 1} = {cast};"
        return f"c->ureg[{int(name[3:]) - 16384}] = {cast};"
    if re.fullmatch(r"[wq]\d+", name) and name[0] == "q":
        return f"cpu_set_q(c, {int(name[1:])}, {cast});"
    if re.fullmatch(r"s\d+", name):
        return f"cpu_set_s(c, {int(name[1:])}, {cast});"
    if re.fullmatch(r"d\d+", name):
        return f"cpu_set_d(c, {int(name[1:])}, {cast});"
    if re.fullmatch(r"h\d+", name):
        return f"cpu_set_h(c, {int(name[1:])}, {cast});"
    if re.fullmatch(r"b\d+", name):
        return f"cpu_set_b(c, {int(name[1:])}, {cast});"
    if re.fullmatch(r"w\d+", name):
        return f"c->x[{int(name[1:])}] = (uint32_t)({expr});"
    if re.fullmatch(r"x\d+", name):
        return f"c->x[{int(name[1:])}] = {cast};"
    return f"{reg_expr(name, size)} = {cast};"


def cast_expr(expr: str, size: int) -> str:
    if size == 16:
        return f"(unsigned __int128)({expr})"
    if size <= 8:  # incl. odd SLEIGH sizes (5/6/7-byte unaligned views)
        if size == 8:
            return f"(uint64_t)({expr})"
        return f"((uint64_t)({expr}) & 0x{(1 << (8 * size)) - 1:x}ull)"
    if size < 16:
        return f"(((unsigned __int128)({expr})) & (((unsigned __int128)1 << {8 * size}) - 1))"
    raise ValueError(f"unsupported size {size}")


class Emitter:
    def __init__(self, func: Func, image_base: int = 0x100000):
        self.f = func
        self.image_base = image_base
        self.uniq = {}
        self.lines = []
        self.cur_insn = None
        self.cur_op_idx = 0
        self._collect()

    def _collect(self):
        for insn in self.f.insns:
            for op in insn.ops:
                for v in ([op.out] + op.ins):
                    if v and v.is_unique:
                        self.uniq[v.value] = max(self.uniq.get(v.value, 1), v.size)

    def rd(self, v: Varnode) -> str:
        if v is None:
            raise ValueError("read of null varnode")
        if v.is_const:
            value = int(v.value, 10)
            if v.size > 4:
                return f"UINT64_C(0x{value:x})" if v.size == 8 else f"(0x{value:x}ull & 0x{((1 << (8 * v.size)) - 1):x}ull)"
            return f"0x{value & ((1 << (8 * v.size)) - 1):x}u"
        if v.is_reg:
            return reg_expr(v.value, v.size)
        if v.is_unique:
            return self.u(v.value)
        if v.is_ram:
            return f"ld{v.size}(mem, 0x{int(v.value, 10) + GUEST_BASE:x}ull)"
        raise ValueError(f"unsupported read space {v.space}")

    def addr_expr(self, v: Varnode) -> str:
        if v.is_const:
            value = (int(v.value, 10) - self.image_base + GUEST_BASE) & 0xFFFFFFFFFFFFFFFF
            return f"0x{value:x}ull"
        if v.is_ram:
            return f"0x{int(v.value, 10) + GUEST_BASE:x}ull"
        return self.rd(v)

    def code_const(self, v: Varnode) -> str:
        if v.is_const:
            value = int(v.value, 10)
            rel = value - self.image_base
            if rel in self.f.addr_to_insn or (
                self.cur_insn is not None and 0 <= rel - self.cur_insn.addr <= 12
            ):
                return f"0x{rel + GUEST_BASE:x}ull"
        return self.rd(v)

    def u(self, off: str) -> str:
        return f"u{off}"

    def wr(self, v: Varnode, expr: str) -> str:
        if v is None:
            return f"/* discard: {expr} */;"
        if v.is_reg:
            return reg_write(v.value, expr, v.size)
        if v.is_unique:
            return f"{self.u(v.value)} = {cast_expr(expr, v.size)};"
        if v.is_ram:
            return "/* write to ram rejected */;"
        raise ValueError(f"unsupported write space {v.space}")

    def emit_op(self, op: Op) -> None:
        o = op.opcode
        a = op.ins
        out = op.out
        if out is not None:
            w = out.size
        elif o == "STORE":
            w = a[2].size
        else:
            w = a[0].size if a else 4
        bits = 32 if w <= 4 else 64

        if o == "COPY":
            if (
                a[0].is_const
                and self.cur_insn is not None
                and (
                    self.cur_insn.mnemonic.startswith("adr")
                    or (out is not None and out.is_reg and out.value in ("lr", "x30")
                        and self.cur_insn.mnemonic.startswith("bl"))
                )
            ):
                rel = (int(a[0].value, 10) - self.image_base + GUEST_BASE) & 0xFFFFFFFFFFFFFFFF
                self.line(self.wr(out, f"0x{rel:x}ull"))
            else:
                self.line(self.wr(out, self.rd(a[0])))
        elif o in ("INT_ADD", "INT_SUB", "INT_AND", "INT_OR", "INT_XOR", "INT_MULT"):
            sym = {"INT_ADD": "+", "INT_SUB": "-", "INT_AND": "&",
                   "INT_OR": "|", "INT_XOR": "^", "INT_MULT": "*"}[o]
            lhs = self.code_const(a[0]) if o in ("INT_ADD", "INT_SUB") else self.rd(a[0])
            rhs = self.code_const(a[1]) if o in ("INT_ADD", "INT_SUB") else self.rd(a[1])
            self.line(self.wr(out, f"{lhs} {sym} {rhs}"))
        elif o == "INT_LEFT":
            self.line(self.wr(out, f"shl{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "INT_RIGHT":
            self.line(self.wr(out, f"shr{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "INT_SRIGHT":
            self.line(self.wr(out, f"asr{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "INT_NEGATE":
            self.line(self.wr(out, f"~{self.rd(a[0])}"))
        elif o == "INT_2COMP":
            self.line(self.wr(out, f"(0 - {self.rd(a[0])})"))
        elif o in ("INT_DIV", "INT_REM"):
            fn = "udiv" if o == "INT_DIV" else "urem"
            self.line(self.wr(out, f"{fn}{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o in ("INT_SDIV", "INT_SREM"):
            fn = "sdiv" if o == "INT_SDIV" else "srem"
            self.line(self.wr(out, f"{fn}{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o in ("INT_EQUAL", "INT_NOTEQUAL"):
            sym = "==" if o == "INT_EQUAL" else "!="
            self.line(self.wr(out, f"({self.rd(a[0])} {sym} {self.rd(a[1])})"))
        elif o in ("INT_LESS", "INT_LESSEQUAL"):
            fn = "ult" if o == "INT_LESS" else "ule"
            self.line(self.wr(out, f"{fn}{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o in ("INT_SLESS", "INT_SLESSEQUAL"):
            fn = "slt" if o == "INT_SLESS" else "sle"
            self.line(self.wr(out, f"{fn}{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o in ("BOOL_AND", "BOOL_OR", "BOOL_XOR"):
            sym = {"BOOL_AND": "&&", "BOOL_OR": "||", "BOOL_XOR": "!="}[o]
            self.line(self.wr(out, f"({self.rd(a[0])} {sym} {self.rd(a[1])})"))
        elif o == "BOOL_NEGATE":
            self.line(self.wr(out, f"(!{self.rd(a[0])})"))
        elif o == "INT_ZEXT":
            self.line(self.wr(out, self.rd(a[0])))
        elif o == "INT_SEXT":
            src = a[0].size
            stype = f"int{min(src * 8, 64)}_t"
            self.line(self.wr(out, f"(int32_t)({stype}){self.rd(a[0])}"))
        elif o == "SUBPIECE":
            off = int(a[1].value, 10) if a[1].is_const else 0
            self.line(self.wr(out, f"(({self.rd(a[0])}) >> {8 * off})"))
        elif o == "PIECE":
            if out.size == 16:
                self.line(self.wr(out, f"(((unsigned __int128)({self.rd(a[0])}) << {8 * a[1].size}) | (unsigned __int128)({self.rd(a[1])}))"))
            else:
                self.line(self.wr(out, f"(((uint{bits}_t){self.rd(a[0])} << {8 * a[1].size}) | (uint{bits}_t){self.rd(a[1])})"))
        elif o == "INT_CARRY":
            self.line(self.wr(out, f"carry{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "INT_SCARRY":
            self.line(self.wr(out, f"scarry{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "INT_SBORROW":
            self.line(self.wr(out, f"sborrow{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "LZCOUNT":
            self.line(self.wr(out, f"clz{bits}({self.rd(a[0])})"))
        elif o == "POPCOUNT":
            self.line(self.wr(out, f"popcnt{bits}({self.rd(a[0])})"))
        elif o == "LOAD":
            addr = self.addr_expr(a[1])
            if w in (1, 2, 4, 8, 16):
                self.line(self.wr(out, f"ld{w}(mem, {addr})"))
            else:
                self.line(self.wr(out, f"ld_n(mem, {addr}, {w}u)"))
        elif o == "STORE":
            addr = self.addr_expr(a[1])
            val = self.rd(a[2])
            if w in (1, 2, 4, 8, 16):
                self.line(f"st{w}(mem, {addr}, {val});")
            else:
                self.line(f"st_n(mem, {addr}, (uint64_t)({val}), {w}u);")
        elif o == "BRANCH":
            self.goto(a[0])
        elif o == "CBRANCH":
            self.cond_goto(a[0], self.rd(a[1]))
        elif o == "BRANCHIND":
            self.line(f"c->pc = ({self.rd(a[0])}); goto dispatch;")
        elif o == "CALL":
            _t = self.target_addr(a[0])
            if PLT_START <= _t < PLT_END:
                self.line(f"call_import(c, mem, 0x{_t:06x}ull);")
            else:
                self.line(f"call_target(c, mem, 0x{_t:06x}ull);")
        elif o == "CALLIND":
            self.line(f"call_indirect(c, mem, {self.rd(a[0])});")
        elif o == "RETURN":
            self.line("return;")
        elif o == "CALLOTHER":
            name = op.userop or ""
            if name == "ExclusiveMonitorPass":
                # SLEIGH semantics: return current monitor state, then clear it.
                # (ldaxr sets it — see emit_body mnemonic hook below.)
                if out is not None:
                    self.line(self.wr(out, "c->exc"))
                self.line("c->exc = 0;")
            elif name == "ExclusiveMonitorsStatus":
                if out is not None:
                    self.line(self.wr(out, "c->exc"))
            elif name == "MP_INT_ABS":
                self.line(self.wr(out, f"abs32({self.rd(a[1])})"))
            elif name in ("Hint_Prefetch", "Yield"):
                self.line(f"/* CALLOTHER {name}: no-op on host */")
            elif name == "SoftwareBreakpoint":
                if out is not None and len(a) > 3:
                    self.line(self.wr(out, self.rd(a[3])))
            elif name == "a64_TBL":
                self.emit_neon("tbl", op)
            elif name.startswith("NEON_"):
                self.emit_neon(name[5:], op)
            elif name == "setISAMode":
                self.line(f"c->TB = ({self.rd(a[1])}) & 1u;")
            elif name in ("VectorSignedToFloat", "VectorUnsignedToFloat"):
                src = a[1]
                signed = name == "VectorSignedToFloat"
                fn = "i2f" if signed else "u2f"
                ctype = f"{'int' if signed else 'uint'}{min(src.size * 8, 64)}_t"
                self.line(self.wr(out, f"{fn}{bits}(({ctype}){self.rd(src)})"))
            elif name in ("VectorFloatToSigned", "VectorFloatToUnsigned"):
                src = a[1]
                fn = "f2i" if name == "VectorFloatToSigned" else "f2u"
                self.line(self.wr(out, f"{fn}{bits}({self.rd(src)})"))
            else:
                self.line(f"/* CALLOTHER {name or 'unknown'}: not yet translated */")
        elif o == "CAST":
            self.line(self.wr(out, self.rd(a[0])))
        elif o == "TRUNC":
            self.line(self.wr(out, f"truncf{bits}({self.rd(a[0])})"))
        elif o == "CEIL":
            self.line(self.wr(out, f"ceilf{bits}({self.rd(a[0])})"))
        elif o == "FLOOR":
            self.line(self.wr(out, f"floorf{bits}({self.rd(a[0])})"))
        elif o == "ROUND":
            self.line(self.wr(out, f"roundf{bits}({self.rd(a[0])})"))
        elif o == "INT2FLOAT":
            src_bits = a[0].size * 8
            stype = f"int{min(src_bits, 64)}_t"
            self.line(self.wr(out, f"i2f{bits}(({stype}){self.rd(a[0])})"))
        elif o == "FLOAT2FLOAT":
            src_bits = a[0].size * 8
            if src_bits == bits:
                self.line(self.wr(out, self.rd(a[0])))
            elif bits == 64:
                self.line(self.wr(out, f"f2f32_64((uint32_t)({self.rd(a[0])}))"))
            else:
                self.line(self.wr(out, f"f2f64_32((uint64_t)({self.rd(a[0])}))"))
        elif o == "FLOAT_ADD":
            self.line(self.wr(out, f"fadd{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "FLOAT_SUB":
            self.line(self.wr(out, f"fsub{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "FLOAT_MULT":
            self.line(self.wr(out, f"fmul{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "FLOAT_DIV":
            self.line(self.wr(out, f"fdiv{bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "FLOAT_SQRT":
            self.line(self.wr(out, f"fsqrt{bits}({self.rd(a[0])})"))
        elif o == "FLOAT_ABS":
            self.line(self.wr(out, f"fabs{bits}({self.rd(a[0])})"))
        elif o == "FLOAT_NEG":
            self.line(self.wr(out, f"fneg{bits}({self.rd(a[0])})"))
        elif o in ("FLOAT_LESS", "FLOAT_LESSEQUAL", "FLOAT_EQUAL"):
            src_bits = a[0].size * 8
            fn = {"FLOAT_LESS": "flt", "FLOAT_LESSEQUAL": "fle", "FLOAT_EQUAL": "feq"}[o]
            self.line(self.wr(out, f"{fn}{src_bits}({self.rd(a[0])}, {self.rd(a[1])})"))
        elif o == "FLOAT_NAN":
            src_bits = a[0].size * 8
            self.line(self.wr(out, f"fnan{src_bits}({self.rd(a[0])})"))
        elif o.startswith("FLOAT_") or o.startswith("INT2FLOAT") or o.startswith("FLOAT2"):
            self.line(f"/* TODO: {o} */")
        else:
            raise NotImplementedError(f"unhandled opcode {o}")

    def emit_neon(self, name: str, op) -> None:
        a = op.ins
        elem = int(a[3].value, 10) if len(a) > 3 and a[3].is_const else 4
        if name in ("ucvtf", "scvtf"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[1])}), {elem}u)"))
        elif name in ("smax", "smin", "fminnm", "fmaxnm"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name == "umull":
            self.line(self.wr(op.out, f"neon_umull128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {a[1].size}u, {elem}u)"))
        elif name == "ext":
            idx = int(a[3].value, 10) if len(a) > 3 and a[3].is_const else 0
            self.line(self.wr(op.out, f"neon_ext128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {idx}u)"))
        elif name == "sshl":
            self.line(self.wr(op.out, f"neon_sshl128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name == "fmov":
            self.line(self.wr(op.out, f"neon_fmovdup128((unsigned __int128)({self.rd(a[1])}), {elem}u)"))
        elif name in ("fminnmv", "fmaxnmv"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[1])}), {elem}u)"))
        elif name in ("umax", "umin", "sqadd", "uqadd", "sqsub", "uqsub", "uabd"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name in ("fmax", "fmin"):
            fn = "neon_fmaxnm128" if name == "fmax" else "neon_fminnm128"
            self.line(self.wr(op.out, f"{fn}((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name == "ushl":
            self.line(self.wr(op.out, f"neon_sshl128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name == "rev64":
            self.line(self.wr(op.out, f"neon_rev64_128((unsigned __int128)({self.rd(a[1])}))"))
        elif name in ("sqxtn", "sqxtun", "uqxtn"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name in ("sqxtn2", "sqxtun2", "uqxtn2"):
            self.line(self.wr(op.out, f"neon_{name}_128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), {elem}u)"))
        elif name in ("uaddlv", "saddlv", "smaxv", "sminv", "umaxv", "uminv"):
            self.line(self.wr(op.out, f"neon_{name}128((unsigned __int128)({self.rd(a[1])}), {elem}u)"))
        elif name == "tbl":
            self.line(self.wr(op.out, f"neon_tbl128((unsigned __int128)({self.rd(a[1])}), (unsigned __int128)({self.rd(a[2])}), (unsigned __int128)({self.rd(a[3])}))"))
        else:
            self.line(f"/* TODO CALLOTHER NEON_{name}: not yet translated */")
            if op.out is not None:
                self.line(self.wr(op.out, "0"))

    def target_addr(self, v: Varnode) -> int:
        value = int(v.value, 10)
        return ((value - self.image_base if v.is_const else value) + GUEST_BASE) & 0xFFFFFFFFFFFFFFFF

    def _intra_label(self, v: Varnode):
        """AArch64 SLEIGH intra-instruction branches (csel/csinc/ccmp lowering):
        CBRANCH/BRANCH const:N jumps N P-code ops forward within this insn."""
        if v.is_const:
            t = int(v.value, 10)
            if t < self.image_base:
                return f"L_{self.cur_insn.addr:06x}_op{self.cur_op_idx + t}"
        return None

    def goto(self, target: Varnode) -> None:
        lab = self._intra_label(target)
        if lab:
            self.line(f"goto {lab};")
            return
        addr = self.target_addr(target)
        if PLT_START <= addr < PLT_END:
            self.line(f"call_import(c, mem, 0x{addr:06x}ull);")
            self.line("return;")
        elif (addr - GUEST_BASE) in self.f.addr_to_insn:
            self.line(f"goto L_{addr - GUEST_BASE:06x};")
        else:
            self.line(f"c->pc = 0x{addr:06x}ull; goto dispatch;")

    def cond_goto(self, target: Varnode, cond: str) -> None:
        lab = self._intra_label(target)
        if lab:
            self.line(f"if ({cond}) goto {lab};")
            return
        addr = self.target_addr(target)
        if PLT_START <= addr < PLT_END:
            self.line(f"if ({cond}) {{ call_import(c, mem, 0x{addr:06x}ull); return; }}")
        elif (addr - GUEST_BASE) in self.f.addr_to_insn:
            self.line(f"if ({cond}) goto L_{addr - GUEST_BASE:06x};")
        else:
            self.line(f"if ({cond}) {{ c->pc = 0x{addr:06x}ull; goto dispatch; }}")

    def line(self, text: str) -> None:
        self.lines.append("    " + text)

    def emit_body(self) -> str:
        f = self.f
        self.lines = []
        self.lines.append(f"void fn_{f.entry:06x}(Cpu *c, uint8_t *mem) {{")
        body_insns = [i for i in f.insns if not (PLT_START - GUEST_BASE <= i.addr < PLT_END - GUEST_BASE)]
        if not body_insns:
            self.lines.append(f"    call_import(c, mem, 0x{f.entry + GUEST_BASE:06x}ull);")
            self.lines.append("}")
            return "\n".join(self.lines) + "\n"
        for off, size in sorted(self.uniq.items(), key=lambda kv: int(kv[0])):
            ctype = "unsigned __int128" if size > 8 else ("uint64_t" if size > 4 else "uint32_t")
            self.lines.append(f"    {ctype} {self.u(off)} __attribute__((unused)) = 0;")
        self.lines.append(f"    goto L_{f.entry:06x};")
        if f.entry not in {i.addr for i in body_insns}:
            self.lines.append(f"L_{f.entry:06x}: ;")
        self.lines.append("")
        insns = {i.addr: i for i in body_insns}
        for insn in body_insns:
            self.cur_insn = insn
            self.lines.append(f"L_{insn.addr:06x}: /* {insn.mnemonic} */")
            intra_targets = set()
            for idx, op in enumerate(insn.ops):
                if op.opcode in ("BRANCH", "CBRANCH") and op.ins and op.ins[0].is_const:
                    t = int(op.ins[0].value, 10)
                    if t < self.image_base and idx + t <= len(insn.ops):
                        intra_targets.add(idx + t)
            for idx, op in enumerate(insn.ops):
                self.cur_op_idx = idx
                if idx in intra_targets:
                    self.lines.append(f"L_{insn.addr:06x}_op{idx}: ;")
                self.emit_op(op)
            if len(insn.ops) in intra_targets:
                self.lines.append(f"L_{insn.addr:06x}_op{len(insn.ops)}: ;")
            if insn.mnemonic in ("ldaxr", "ldaxrh", "ldaxrb", "ldxr", "ldxrh", "ldxrb"):
                self.line("c->exc = 1; /* load-exclusive sets monitor */")
            last = insn.ops[-1].opcode if insn.ops else ""
            if last not in ("BRANCH", "BRANCHIND", "RETURN"):
                nxt = insn.addr + insn.length
                if nxt in insns:
                    self.lines.append(f"    goto L_{nxt:06x};")
                else:
                    self.lines.append(f"    c->pc = 0x{nxt + GUEST_BASE:06x}ull; goto dispatch;")
            self.lines.append("")

        self.lines.append("    if (0) goto dispatch;")
        self.lines.append("dispatch:")
        self.lines.append("    switch (c->pc) {")
        for insn in body_insns:
            self.lines.append(f"    case 0x{insn.addr + GUEST_BASE:06x}ull: goto L_{insn.addr:06x};")
        self.lines.append("    default:")
        self.lines.append("        call_indirect(c, mem, c->pc);")
        self.lines.append("        return;")
        self.lines.append("    }")
        self.lines.append("}")
        return "\n".join(self.lines) + "\n"

    def emit(self) -> str:
        body = self.emit_body()
        lines = [
            "/* generated from Ghidra P-code; literal instruction machine */",
            '#include "cpu_aarch64.h"',
            '#include "mem_aarch64.h"',
            "#include <math.h>",
            "",
            PRELUDE.rstrip(),
            "",
            "void call_target(Cpu *c, uint8_t *mem, uint64_t target);",
            "void call_indirect(Cpu *c, uint8_t *mem, uint64_t target);",
            "void call_import(Cpu *c, uint8_t *mem, uint64_t plt);",
            "",
            body,
        ]
        return _apply_prefix("\n".join(lines) + "\n")


PRELUDE = """/* arithmetic helpers matching P-code semantics */
static inline uint32_t shl32(uint32_t v, uint32_t s) { return s >= 32u ? 0u : (v << s); }
static inline uint32_t shr32(uint32_t v, uint32_t s) { return s >= 32u ? 0u : (v >> s); }
static inline uint32_t asr32(uint32_t v, uint32_t s) { return s >= 32u ? (((int32_t)v < 0) ? 0xffffffffu : 0u) : (uint32_t)((int32_t)v >> s); }
static inline uint64_t shl64(uint64_t v, uint64_t s) { return s >= 64u ? 0ull : (v << s); }
static inline uint64_t shr64(uint64_t v, uint64_t s) { return s >= 64u ? 0ull : (v >> s); }
static inline uint64_t asr64(uint64_t v, uint64_t s) { return s >= 64u ? (((int64_t)v < 0) ? UINT64_C(0xffffffffffffffff) : 0ull) : (uint64_t)((int64_t)v >> s); }
static inline uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static inline uint32_t urem32(uint32_t a, uint32_t b) { return b ? a % b : 0; }
static inline uint32_t sdiv32(int32_t a, int32_t b) { return b ? (uint32_t)(a / b) : 0; }
static inline uint32_t srem32(int32_t a, int32_t b) { return b ? (uint32_t)(a % b) : 0; }
static inline uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
static inline uint64_t urem64(uint64_t a, uint64_t b) { return b ? a % b : 0; }
static inline uint64_t sdiv64(int64_t a, int64_t b) { return b ? (uint64_t)(a / b) : 0; }
static inline uint64_t srem64(int64_t a, int64_t b) { return b ? (uint64_t)(a % b) : 0; }
static inline uint32_t carry32(uint32_t a, uint32_t b) { return (uint32_t)(((uint64_t)a + b) >> 32) & 1u; }
static inline uint32_t carry64(uint64_t a, uint64_t b) { return (uint32_t)(((unsigned __int128)a + b) >> 64) & 1u; }
static inline uint32_t scarry32(uint32_t a, uint32_t b) { uint32_t r = a + b; return ((a ^ r) & (b ^ r)) >> 31; }
static inline uint32_t scarry64(uint64_t a, uint64_t b) { uint64_t r = a + b; return (uint32_t)(((a ^ r) & (b ^ r)) >> 63); }
static inline uint32_t sborrow32(uint32_t a, uint32_t b) { uint32_t r = a - b; return ((a ^ b) & (a ^ r)) >> 31; }
static inline uint32_t sborrow64(uint64_t a, uint64_t b) { uint64_t r = a - b; return (uint32_t)(((a ^ b) & (a ^ r)) >> 63); }
static inline uint32_t ult32(uint32_t a, uint32_t b) { return a < b; }
static inline uint32_t ule32(uint32_t a, uint32_t b) { return a <= b; }
static inline uint32_t slt32(uint32_t a, uint32_t b) { return (int32_t)a < (int32_t)b; }
static inline uint32_t sle32(uint32_t a, uint32_t b) { return (int32_t)a <= (int32_t)b; }
static inline uint32_t ult64(uint64_t a, uint64_t b) { return a < b; }
static inline uint32_t ule64(uint64_t a, uint64_t b) { return a <= b; }
static inline uint32_t slt64(uint64_t a, uint64_t b) { return (int64_t)a < (int64_t)b; }
static inline uint32_t sle64(uint64_t a, uint64_t b) { return (int64_t)a <= (int64_t)b; }
static inline uint32_t clz32(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32u; }
static inline uint32_t clz64(uint64_t x) { return x ? (uint32_t)__builtin_clzll(x) : 64u; }

/* VFP bit-pattern helpers */
static inline float as_f32(uint32_t x) { float f; memcpy(&f, &x, 4); return f; }
static inline uint32_t as_u32(float f) { uint32_t x; memcpy(&x, &f, 4); return x; }
static inline double as_f64(uint64_t x) { double d; memcpy(&d, &x, 8); return d; }
static inline uint64_t as_u64(double d) { uint64_t x; memcpy(&x, &d, 8); return x; }
static inline uint32_t fadd32(uint32_t a, uint32_t b) { return as_u32(as_f32(a) + as_f32(b)); }
static inline uint32_t fsub32(uint32_t a, uint32_t b) { return as_u32(as_f32(a) - as_f32(b)); }
static inline uint32_t fmul32(uint32_t a, uint32_t b) { return as_u32(as_f32(a) * as_f32(b)); }
static inline uint32_t fdiv32(uint32_t a, uint32_t b) { return as_u32(as_f32(a) / as_f32(b)); }
static inline uint32_t fsqrt32(uint32_t a) { return as_u32(sqrtf(as_f32(a))); }
static inline uint32_t fabs32(uint32_t a) { return a & 0x7fffffffu; }
static inline uint32_t fneg32(uint32_t a) { return a ^ 0x80000000u; }
static inline uint32_t flt32(uint32_t a, uint32_t b) { return as_f32(a) < as_f32(b); }
static inline uint32_t fle32(uint32_t a, uint32_t b) { return as_f32(a) <= as_f32(b); }
static inline uint32_t feq32(uint32_t a, uint32_t b) { return as_f32(a) == as_f32(b); }
static inline uint32_t fnan32(uint32_t a) { return isnan(as_f32(a)); }
static inline float as_f16h(uint16_t h) { uint32_t s=(h>>15)&1, e=(h>>10)&31, f=h&1023; float v; if(e==0) v=ldexpf((float)f,-24); else if(e==31) v=f?NAN:INFINITY; else v=ldexpf(1024.0f+(float)f,(int)e-25); return s?-v:v; }
static inline uint32_t fnan16(uint32_t a) { uint16_t h=(uint16_t)a; return ((h>>10)&31)==31 && (h&1023)!=0; }
static inline uint32_t flt16(uint32_t a, uint32_t b) { return as_f16h((uint16_t)a) < as_f16h((uint16_t)b); }
static inline uint32_t fle16(uint32_t a, uint32_t b) { return as_f16h((uint16_t)a) <= as_f16h((uint16_t)b); }
static inline uint32_t feq16(uint32_t a, uint32_t b) { return as_f16h((uint16_t)a) == as_f16h((uint16_t)b); }
static inline uint32_t truncf32(uint32_t a) { return (uint32_t)(int32_t)as_f32(a); }
static inline uint32_t floorf32(uint32_t a) { return (uint32_t)(int32_t)floorf(as_f32(a)); }
static inline uint32_t ceilf32(uint32_t a) { return (uint32_t)(int32_t)ceilf(as_f32(a)); }
static inline uint32_t roundf32(uint32_t a) { return (uint32_t)(int32_t)roundf(as_f32(a)); }
static inline uint64_t fadd64(uint64_t a, uint64_t b) { return as_u64(as_f64(a) + as_f64(b)); }
static inline uint64_t fsub64(uint64_t a, uint64_t b) { return as_u64(as_f64(a) - as_f64(b)); }
static inline uint64_t fmul64(uint64_t a, uint64_t b) { return as_u64(as_f64(a) * as_f64(b)); }
static inline uint64_t fdiv64(uint64_t a, uint64_t b) { return as_u64(as_f64(a) / as_f64(b)); }
static inline uint64_t fsqrt64(uint64_t a) { return as_u64(sqrt(as_f64(a))); }
static inline uint64_t fabs64(uint64_t a) { return a & 0x7fffffffffffffffull; }
static inline uint64_t fneg64(uint64_t a) { return a ^ 0x8000000000000000ull; }
static inline uint32_t flt64(uint64_t a, uint64_t b) { return as_f64(a) < as_f64(b); }
static inline uint32_t fle64(uint64_t a, uint64_t b) { return as_f64(a) <= as_f64(b); }
static inline uint32_t feq64(uint64_t a, uint64_t b) { return as_f64(a) == as_f64(b); }
static inline uint32_t fnan64(uint64_t a) { return isnan(as_f64(a)); }
static inline uint64_t truncf64(uint64_t a) { return (uint64_t)(int64_t)as_f64(a); }
static inline uint64_t floorf64(uint64_t a) { return (uint64_t)(int64_t)floor(as_f64(a)); }
static inline uint64_t ceilf64(uint64_t a) { return (uint64_t)(int64_t)ceil(as_f64(a)); }
static inline uint64_t roundf64(uint64_t a) { return (uint64_t)(int64_t)round(as_f64(a)); }
static inline uint32_t i2f32(int32_t a) { return as_u32((float)a); }
static inline uint64_t i2f64(int64_t a) { return as_u64((double)a); }
static inline uint32_t u2f32(uint32_t a) { return as_u32((float)a); }
static inline uint64_t u2f64(uint64_t a) { return as_u64((double)a); }
static inline uint32_t f2i32(uint32_t a) { return (uint32_t)(int32_t)as_f32(a); }
static inline uint32_t f2u32(uint32_t a) { return (uint32_t)as_f32(a); }
static inline uint64_t f2i64(uint64_t a) { return (uint64_t)(int64_t)as_f64(a); }
static inline uint64_t f2u64(uint64_t a) { return (uint64_t)as_f64(a); }
static inline uint64_t f2f32_64(uint32_t a) { return as_u64((double)as_f32(a)); }
static inline uint32_t f2f64_32(uint64_t a) { return as_u32((float)as_f64(a)); }

/* NEON lane helpers on unsigned __int128 bit patterns (little-endian lanes). */
static inline uint64_t neon_lane(unsigned __int128 v, uint32_t i, uint32_t esz) {
    return (uint64_t)(v >> (i * esz * 8));
}
static inline unsigned __int128 neon_setlane(unsigned __int128 v, uint32_t i, uint32_t esz, uint64_t x) {
    uint32_t sh = i * esz * 8; uint64_t mask = esz >= 8 ? ~0ull : ((1ull << (esz * 8)) - 1ull);
    return (v & ~((unsigned __int128)mask << sh)) | (((unsigned __int128)(x & mask)) << sh);
}
static inline unsigned __int128 neon_smax128(unsigned __int128 a, unsigned __int128 b, uint32_t esz) {
    unsigned __int128 r = 0; uint32_t n = 16 / esz;
    for (uint32_t i = 0; i < n; i++) {
        int64_t x = (int64_t)(neon_lane(a, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
        int64_t y = (int64_t)(neon_lane(b, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
        r = neon_setlane(r, i, esz, (uint64_t)(x > y ? x : y));
    } return r;
}
static inline unsigned __int128 neon_smin128(unsigned __int128 a, unsigned __int128 b, uint32_t esz) {
    unsigned __int128 r = 0; uint32_t n = 16 / esz;
    for (uint32_t i = 0; i < n; i++) {
        int64_t x = (int64_t)(neon_lane(a, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
        int64_t y = (int64_t)(neon_lane(b, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
        r = neon_setlane(r, i, esz, (uint64_t)(x < y ? x : y));
    } return r;
}
#define NEON_FMINMAX128(name, ismin) \
static inline unsigned __int128 name(unsigned __int128 a, unsigned __int128 b, uint32_t esz) { \
    unsigned __int128 r = 0; uint32_t n = 16 / esz; \
    for (uint32_t i = 0; i < n; i++) { \
        if (esz == 8) { double x = as_f64(neon_lane(a, i, 8)), y = as_f64(neon_lane(b, i, 8)); \
            r = neon_setlane(r, i, 8, as_u64(ismin ? (x < y ? x : y) : (x > y ? x : y))); } \
        else { float x = as_f32((uint32_t)neon_lane(a, i, 4)), y = as_f32((uint32_t)neon_lane(b, i, 4)); \
            r = neon_setlane(r, i, 4, as_u32(ismin ? (x < y ? x : y) : (x > y ? x : y))); } \
    } return r; }
NEON_FMINMAX128(neon_fminnm128, 1)
NEON_FMINMAX128(neon_fmaxnm128, 0)
static inline unsigned __int128 neon_umull128(unsigned __int128 a, unsigned __int128 b, uint32_t asz, uint32_t esz) {
    unsigned __int128 r = 0; uint32_t n = asz / esz;
    for (uint32_t i = 0; i < n; i++)
        r = neon_setlane(r, i, esz * 2, neon_lane(a, i, esz) * neon_lane(b, i, esz));
    return r;
}
static inline unsigned __int128 neon_ext128(unsigned __int128 a, unsigned __int128 b, uint32_t idx) {
    if (idx == 0) return a;
    if (idx >= 16) return b;
    return (a >> (idx * 8)) | (b << ((16 - idx) * 8));
}
static inline unsigned __int128 neon_sshl128(unsigned __int128 a, unsigned __int128 b, uint32_t esz) {
    unsigned __int128 r = 0; uint32_t n = 16 / esz;
    for (uint32_t i = 0; i < n; i++) {
        int32_t sh = (int32_t)(neon_lane(b, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
        uint64_t x = neon_lane(a, i, esz);
        r = neon_setlane(r, i, esz, sh >= 0 ? (sh >= (int32_t)esz * 8 ? 0 : x << sh) : (x >> -sh));
    } return r;
}
static inline unsigned __int128 neon_ucvtf128(unsigned __int128 a, uint32_t esz) {
    unsigned __int128 r = 0;
    if (esz == 8) { for (uint32_t i = 0; i < 2; i++) r = neon_setlane(r, i, 8, as_u64((double)neon_lane(a, i, 8))); }
    else if (esz == 4) { for (uint32_t i = 0; i < 4; i++) r = neon_setlane(r, i, 4, as_u32((float)(uint32_t)neon_lane(a, i, 4))); }
    else if (esz == 2) { for (uint32_t i = 0; i < 4; i++) r = neon_setlane(r, i, 4, as_u32((float)(uint16_t)neon_lane(a, i, 2))); }
    else { for (uint32_t i = 0; i < 8; i++) r = neon_setlane(r, i, 2, as_u32((float)(uint8_t)neon_lane(a, i, 1))); }
    return r;
}
static inline unsigned __int128 neon_scvtf128(unsigned __int128 a, uint32_t esz) {
    unsigned __int128 r = 0;
    if (esz == 8) { for (uint32_t i = 0; i < 2; i++) r = neon_setlane(r, i, 8, as_u64((double)(int64_t)neon_lane(a, i, 8))); }
    else if (esz == 4) { for (uint32_t i = 0; i < 4; i++) r = neon_setlane(r, i, 4, as_u32((float)(int32_t)neon_lane(a, i, 4))); }
    else if (esz == 2) { for (uint32_t i = 0; i < 4; i++) r = neon_setlane(r, i, 4, as_u32((float)(int16_t)neon_lane(a, i, 2))); }
    else { for (uint32_t i = 0; i < 8; i++) r = neon_setlane(r, i, 2, as_u32((float)(int8_t)neon_lane(a, i, 1))); }
    return r;
}
static inline unsigned __int128 neon_fmovdup128(unsigned __int128 a, uint32_t esz) {
    unsigned __int128 r = 0; uint32_t n = 16 / esz;
    for (uint32_t i = 0; i < n; i++) r = neon_setlane(r, i, esz, neon_lane(a, 0, esz));
    return r;
}
static inline uint64_t neon_fminnmv128(unsigned __int128 a, uint32_t esz) {
    if (esz == 8) { double m = as_f64(neon_lane(a, 0, 8)); for (uint32_t i = 1; i < 2; i++) { double x = as_f64(neon_lane(a, i, 8)); if (x < m) m = x; } return as_u64(m); }
    float m = as_f32((uint32_t)neon_lane(a, 0, 4)); for (uint32_t i = 1; i < 4; i++) { float x = as_f32((uint32_t)neon_lane(a, i, 4)); if (x < m) m = x; } return as_u32(m);
}
static inline uint64_t neon_fmaxnmv128(unsigned __int128 a, uint32_t esz) {
    if (esz == 8) { double m = as_f64(neon_lane(a, 0, 8)); for (uint32_t i = 1; i < 2; i++) { double x = as_f64(neon_lane(a, i, 8)); if (x > m) m = x; } return as_u64(m); }
    float m = as_f32((uint32_t)neon_lane(a, 0, 4)); for (uint32_t i = 1; i < 4; i++) { float x = as_f32((uint32_t)neon_lane(a, i, 4)); if (x > m) m = x; } return as_u32(m);
}
static inline uint32_t popcnt32(uint32_t x) { return (uint32_t)__builtin_popcount(x); }
static inline uint64_t popcnt64(uint64_t x) { return (uint64_t)__builtin_popcountll(x); }
static inline uint32_t abs32(uint32_t x) { int32_t s = (int32_t)x; return (uint32_t)(s < 0 ? -(int64_t)s : s); }
static inline int64_t neon_sx(unsigned __int128 v, uint32_t i, uint32_t esz) {
    return (int64_t)(neon_lane(v, i, esz) << (64 - esz * 8)) >> (64 - esz * 8);
}
#define NEON_BINOP128(name, expr) \
static inline unsigned __int128 name(unsigned __int128 a, unsigned __int128 b, uint32_t esz) { \
    unsigned __int128 r = 0; uint32_t n = 16 / esz; \
    for (uint32_t i = 0; i < n; i++) { uint64_t x = neon_lane(a, i, esz), y = neon_lane(b, i, esz); \
        int64_t sx = neon_sx(a, i, esz), sy = neon_sx(b, i, esz); (void)x; (void)y; (void)sx; (void)sy; \
        r = neon_setlane(r, i, esz, (uint64_t)(expr)); } return r; }
NEON_BINOP128(neon_umax128, x > y ? x : y)
NEON_BINOP128(neon_umin128, x < y ? x : y)
NEON_BINOP128(neon_uabd128, x > y ? x - y : y - x)
NEON_BINOP128(neon_sqadd128, sx + sy > (int64_t)((1ull << (esz * 8 - 1)) - 1) ? (int64_t)((1ull << (esz * 8 - 1)) - 1) : \
    (sx + sy < -(int64_t)(1ull << (esz * 8 - 1)) ? -(int64_t)(1ull << (esz * 8 - 1)) : sx + sy))
NEON_BINOP128(neon_uqadd128, x + y > (esz >= 8 ? ~0ull : ((1ull << (esz * 8)) - 1)) ? (esz >= 8 ? ~0ull : ((1ull << (esz * 8)) - 1)) : x + y)
NEON_BINOP128(neon_sqsub128, sx - sy > (int64_t)((1ull << (esz * 8 - 1)) - 1) ? (int64_t)((1ull << (esz * 8 - 1)) - 1) : \
    (sx - sy < -(int64_t)(1ull << (esz * 8 - 1)) ? -(int64_t)(1ull << (esz * 8 - 1)) : sx - sy))
NEON_BINOP128(neon_uqsub128, x < y ? 0 : x - y)
#undef NEON_BINOP128
static inline unsigned __int128 neon_rev64_128(unsigned __int128 a) {
    unsigned __int128 r = 0;
    for (uint32_t half = 0; half < 2; half++) {
        uint64_t w = (uint64_t)(a >> (half * 64));
        uint64_t rev = __builtin_bswap64(w);
        r |= (unsigned __int128)rev << (half * 64);
    } return r;
}
static inline uint64_t neon_uaddlv128(unsigned __int128 a, uint32_t esz) {
    uint64_t s = 0; for (uint32_t i = 0; i < 16 / esz; i++) s += neon_lane(a, i, esz); return s;
}
static inline uint64_t neon_saddlv128(unsigned __int128 a, uint32_t esz) {
    int64_t s = 0; for (uint32_t i = 0; i < 16 / esz; i++) s += neon_sx(a, i, esz); return (uint64_t)s;
}
#define NEON_REDUCE128(name, init, cmp) \
static inline uint64_t name(unsigned __int128 a, uint32_t esz) { \
    uint64_t m = neon_lane(a, 0, esz); int64_t sm = neon_sx(a, 0, esz); \
    for (uint32_t i = 1; i < 16 / esz; i++) { uint64_t x = neon_lane(a, i, esz); int64_t sx = neon_sx(a, i, esz); \
        if (cmp) { m = x; sm = sx; } } (void)sm; return m; }
static inline uint64_t neon_umaxv128(unsigned __int128 a, uint32_t esz) {
    uint64_t m = neon_lane(a, 0, esz);
    for (uint32_t i = 1; i < 16 / esz; i++) { uint64_t x = neon_lane(a, i, esz); if (x > m) m = x; } return m;
}
static inline uint64_t neon_uminv128(unsigned __int128 a, uint32_t esz) {
    uint64_t m = neon_lane(a, 0, esz);
    for (uint32_t i = 1; i < 16 / esz; i++) { uint64_t x = neon_lane(a, i, esz); if (x < m) m = x; } return m;
}
static inline uint64_t neon_smaxv128(unsigned __int128 a, uint32_t esz) {
    int64_t m = neon_sx(a, 0, esz);
    for (uint32_t i = 1; i < 16 / esz; i++) { int64_t x = neon_sx(a, i, esz); if (x > m) m = x; } return (uint64_t)m;
}
static inline uint64_t neon_sminv128(unsigned __int128 a, uint32_t esz) {
    int64_t m = neon_sx(a, 0, esz);
    for (uint32_t i = 1; i < 16 / esz; i++) { int64_t x = neon_sx(a, i, esz); if (x < m) m = x; } return (uint64_t)m;
}
#undef NEON_REDUCE128
static inline unsigned __int128 neon_narrow128(unsigned __int128 a, uint32_t esz, int src_signed, int dst_signed) {
    unsigned __int128 r = 0; uint32_t ssz = esz * 2; uint32_t n = 16 / ssz;
    uint64_t dmax = esz >= 8 ? ~0ull : ((1ull << (esz * 8)) - 1);
    int64_t smax = (int64_t)((1ull << (esz * 8 - 1)) - 1), smin = -(int64_t)(1ull << (esz * 8 - 1));
    for (uint32_t i = 0; i < n; i++) {
        uint64_t v;
        if (src_signed) {
            int64_t x = neon_sx(a, i, ssz);
            if (dst_signed) v = (uint64_t)(x > smax ? smax : (x < smin ? smin : x));
            else v = (uint64_t)(x < 0 ? 0 : (x > (int64_t)dmax ? (int64_t)dmax : x));
        } else {
            uint64_t x = neon_lane(a, i, ssz);
            v = dst_signed ? (x > (uint64_t)smax ? (uint64_t)smax : x) : (x > dmax ? dmax : x);
        }
        r = neon_setlane(r, i, esz, v);
    } return r;
}
static inline unsigned __int128 neon_sqxtn128(unsigned __int128 a, uint32_t esz) { return neon_narrow128(a, esz, 1, 1); }
static inline unsigned __int128 neon_sqxtun128(unsigned __int128 a, uint32_t esz) { return neon_narrow128(a, esz, 1, 0); }
static inline unsigned __int128 neon_uqxtn128(unsigned __int128 a, uint32_t esz) { return neon_narrow128(a, esz, 0, 0); }
#define NEON_XTN2(name, fn) \
static inline unsigned __int128 name(unsigned __int128 oldv, unsigned __int128 a, uint32_t esz) { \
    return (oldv & (unsigned __int128)0xffffffffffffffffull) | (fn(a, esz) << 64); }
NEON_XTN2(neon_sqxtn2_128, neon_sqxtn128)
NEON_XTN2(neon_sqxtun2_128, neon_sqxtun128)
NEON_XTN2(neon_uqxtn2_128, neon_uqxtn128)
#undef NEON_XTN2
static inline unsigned __int128 neon_tbl128(unsigned __int128 tbl, unsigned __int128 idx1, unsigned __int128 idx2) {
    unsigned __int128 r = 0; /* single-register table form; TODO multi-reg tables */
    for (uint32_t i = 0; i < 16; i++) {
        uint64_t idx = i < 8 ? neon_lane(idx1, i, 1) : neon_lane(idx2, i - 8, 1);
        r = neon_setlane(r, i, 1, idx < 16 ? neon_lane(tbl, (uint32_t)idx, 1) : 0);
    } return r;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("tsv")
    ap.add_argument("selector")
    ap.add_argument("--out")
    ap.add_argument("--closure", action="store_true")
    ap.add_argument("--plt-start", type=lambda x: int(x, 0), default=0)
    ap.add_argument("--plt-end", type=lambda x: int(x, 0), default=0)
    ap.add_argument("--plt-defs", help="file of 'plt defval' hex pairs (tools/gen_plt_map.py arg2)")
    ap.add_argument("--prefix", default="", help="symbol prefix for multi-lib linking")
    ap.add_argument("--guest-base", type=lambda x: int(x, 0), default=0)
    args = ap.parse_args()

    _header, funcs = parse(Path(args.tsv))
    needle = args.selector.lower()
    matches = [f for f in funcs
               if needle in f.name.lower() or needle == f"0x{f.entry:x}"]
    if not matches:
        print(f"no function matches {args.selector!r}", file=sys.stderr)
        return 1
    if len(matches) > 1:
        print(f"{len(matches)} matches; choose an address:", file=sys.stderr)
        for f in matches[:20]:
            print(f"  0x{f.entry:06x} {f.name}", file=sys.stderr)
        return 2

    f = matches[0]
    global PLT_START, PLT_END, IMAGE_BASE, PLT_DEFS, PREFIX, GUEST_BASE
    PLT_START, PLT_END = args.plt_start, args.plt_end
    PREFIX, GUEST_BASE = args.prefix, args.guest_base
    if args.plt_defs:
        for line in Path(args.plt_defs).read_text().splitlines():
            a, b = line.split()
            PLT_DEFS[int(a, 16)] = int(b, 16)
    image_base = int(_header[1], 16) if _header and len(_header) > 1 else 0x100000
    IMAGE_BASE = image_base
    if args.closure:
        by_entry = {x.entry: x for x in funcs}
        text = emit_closure(f, by_entry, image_base)
    else:
        text = Emitter(f, image_base).emit()
    if args.out:
        out = Path(args.out)
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(text)
        print(f"wrote {out} ({len(text)} bytes)")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
