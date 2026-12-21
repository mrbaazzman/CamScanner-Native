#!/usr/bin/env python3
"""ELF64/AArch64 image loader and relocation verifier for CamScanner-Native.

Adapted from Asphalt6-Native recomp/elf_image.py (ELF32/ARM, DT_REL/R_ARM_*) to
ELF64/AArch64 (DT_RELA/R_AARCH64_*), mirroring its Image/apply_relocations API.

Usage:
    python recomp/elf_image64.py analysis/libs/libmagicenhancer.so
"""
import struct
import sys
from collections import Counter
from pathlib import Path

PT_LOAD, PT_DYNAMIC = 1, 2
DT_NEEDED, DT_PLTRELSZ, DT_HASH = 1, 2, 4
DT_STRTAB, DT_SYMTAB, DT_RELA, DT_RELASZ, DT_RELAENT = 5, 6, 7, 8, 9
DT_STRSZ, DT_SONAME, DT_JMPREL = 10, 14, 23
DT_PLTREL, DT_INIT_ARRAY, DT_FINI_ARRAY = 20, 25, 26
DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ, DT_GNU_HASH = 27, 28, 0x6FFFFEF5

R_AARCH64_NONE, R_AARCH64_COPY = 0, 1024
R_AARCH64_GLOB_DAT, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE = 1025, 1026, 1027
R_AARCH64_ABS64 = 257

RELOC_NAMES = {0: "R_AARCH64_NONE", 257: "R_AARCH64_ABS64", 1024: "R_AARCH64_COPY",
               1025: "R_AARCH64_GLOB_DAT", 1026: "R_AARCH64_JUMP_SLOT", 1027: "R_AARCH64_RELATIVE"}


class Image:
    def __init__(self, path: Path):
        self.path = Path(path)
        self.data = self.path.read_bytes()
        if self.data[:4] != b"\x7fELF" or self.data[4] != 2:
            raise SystemExit("not an ELF64 file")
        (self.e_type, self.e_machine, self.e_version, self.e_entry, self.e_phoff,
         self.e_shoff, self.e_flags, self.e_ehsize, self.e_phentsize, self.e_phnum,
         self.e_shentsize, self.e_shnum, self.e_shstrndx) = struct.unpack_from(
            "<HHIQQQIHHHHHH", self.data, 16)
        if self.e_machine != 183:
            raise SystemExit(f"not AArch64 (machine={self.e_machine})")

        self.loads, self.dynamic = [], None
        for i in range(self.e_phnum):
            off = self.e_phoff + i * self.e_phentsize
            p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _align = \
                struct.unpack_from("<IIQQQQQQ", self.data, off)
            if p_type == PT_LOAD:
                self.loads.append((p_vaddr, p_offset, p_filesz, p_memsz))
            elif p_type == PT_DYNAMIC:
                self.dynamic = (p_offset, p_filesz)

        self.image_end = max(v + m for v, _o, _f, m in self.loads)
        self.mem = bytearray(self.image_end)
        for vaddr, offset, filesz, _m in self.loads:
            self.mem[vaddr:vaddr + filesz] = self.data[offset:offset + filesz]

        self.dyn, self.dyn_order = {}, []
        off, size = self.dynamic
        for i in range(size // 16):
            tag, val = struct.unpack_from("<qQ", self.data, off + i * 16)
            if tag == 0:
                break
            self.dyn.setdefault(tag, val)
            self.dyn_order.append((tag, val))

        self.syms, self.strtab = [], b""
        self._parse_symbols()
        self.relocations = []
        self.undefined_relocs = []

    def _parse_symbols(self):
        symtab, strtab = self.dyn.get(DT_SYMTAB), self.dyn.get(DT_STRTAB)
        strsz = self.dyn.get(DT_STRSZ, 0)
        if not symtab or not strtab:
            return
        self.strtab = bytes(self.mem[strtab:strtab + strsz])
        count = None
        gnu_hash = self.dyn.get(DT_GNU_HASH)
        if gnu_hash:  # count via last chain entry in .gnu.hash
            nbuckets, _symoffset, bloom_size = struct.unpack_from("<III", self.mem, gnu_hash + 4)[:3] \
                if False else struct.unpack_from("<IIII", self.mem, gnu_hash)[:3] + (0,)
            nbuckets, symoffset, bloom_size = struct.unpack_from("<III", self.mem, gnu_hash)
            buckets_off = gnu_hash + 16 + bloom_size * 8
            chain_off = buckets_off + nbuckets * 4
            max_sym = 0
            for b in range(nbuckets):
                (v,) = struct.unpack_from("<I", self.mem, buckets_off + b * 4)
                max_sym = max(max_sym, v)
            if max_sym >= symoffset:
                idx = max_sym - symoffset
                while True:
                    (cv,) = struct.unpack_from("<I", self.mem, chain_off + idx * 4)
                    idx += 1
                    if cv & 1:
                        break
                count = symoffset + idx
        if count is None:
            count = (strtab - symtab) // 24
        for i in range(count):
            off = symtab + i * 24
            if off + 24 > len(self.mem):
                break
            name_off, info, _other, shndx, value, size = struct.unpack_from(
                "<IBBHQQ", self.mem, off)
            end = self.strtab.find(b"\0", name_off) if name_off < len(self.strtab) else -1
            name = self.strtab[name_off:end].decode("latin-1", "replace") if end >= 0 else ""
            self.syms.append(dict(name=name, value=value, size=size, info=info,
                                  other=_other, shndx=shndx))

    def reloc_sections(self):
        out = []
        if DT_RELA in self.dyn and self.dyn.get(DT_RELASZ):
            out.append((self.dyn[DT_RELA], self.dyn[DT_RELASZ], "RELA"))
        if DT_JMPREL in self.dyn and self.dyn.get(DT_PLTRELSZ):
            out.append((self.dyn[DT_JMPREL], self.dyn[DT_PLTRELSZ], "JMPREL"))
        return out

    def apply_relocations(self, base=0, import_base=0x7000000):
        """Apply RELA relocs in-place (guest base 0). Undefined symbols: record
        (offset, name) and point the slot at a synthetic import address
        import_base + 16*import_index (consumed by runtime/imports_table)."""
        counts, unresolved, bad = Counter(), Counter(), []
        self.undefined_relocs = []
        self.import_index = {}
        for addr, size, kind in self.reloc_sections():
            for i in range(size // 24):
                r_offset, r_info, r_addend = struct.unpack_from("<QQq", self.mem, addr + i * 24)
                sym_index, r_type = r_info >> 32, r_info & 0xFFFFFFFF
                counts[r_type] += 1
                if r_type == R_AARCH64_NONE:
                    continue
                if r_type == R_AARCH64_RELATIVE:
                    struct.pack_into("<Q", self.mem, r_offset, (r_addend + base) & 0xFFFFFFFFFFFFFFFF)
                elif r_type in (R_AARCH64_ABS64, R_AARCH64_GLOB_DAT,
                                R_AARCH64_JUMP_SLOT, R_AARCH64_COPY):
                    if sym_index >= len(self.syms):
                        bad.append((kind, r_offset, r_type, sym_index))
                        continue
                    sym = self.syms[sym_index]
                    if sym["shndx"] == 0:
                        unresolved[sym["name"]] += 1
                        self.undefined_relocs.append((r_offset, sym["name"], r_type))
                        idx = self.import_index.setdefault(sym["name"], len(self.import_index))
                        value = import_base + idx * 16
                    else:
                        value = (sym["value"] + base) & 0xFFFFFFFFFFFFFFFF
                        if r_type == R_AARCH64_ABS64:
                            value = (value + r_addend) & 0xFFFFFFFFFFFFFFFF
                    if r_type != R_AARCH64_COPY:
                        struct.pack_into("<Q", self.mem, r_offset, value)
                else:
                    bad.append((kind, r_offset, r_type, sym_index))
        return counts, unresolved, bad

    def init_array(self):
        addr, size = self.dyn.get(DT_INIT_ARRAY), self.dyn.get(DT_INIT_ARRAYSZ, 0)
        if not addr:
            return []
        return list(struct.unpack_from("<%dQ" % (size // 8), self.mem, addr))


def main() -> int:
    path = Path(sys.argv[1] if len(sys.argv) > 1 else "analysis/libs/libmagicenhancer.so")
    img = Image(path)
    defined = [s for s in img.syms if s["shndx"] != 0 and s["name"]]
    undefined = [s for s in img.syms if s["shndx"] == 0 and s["name"]]
    funcs = [s for s in defined if (s["info"] & 0xF) == 2]
    print(f"file            : {path}")
    print(f"ELF type/machine: {img.e_type}/{img.e_machine}  entry=0x{img.e_entry:x}")
    print(f"LOAD segments   : {len(img.loads)}  image_end=0x{img.image_end:x} ({img.image_end:,} bytes)")
    for v, o, f, m in img.loads:
        print(f"  vaddr=0x{v:08x} offset=0x{o:08x} filesz={f:>9,} memsz={m:>9,}")
    print(f"symbols         : {len(img.syms):,} total, {len(defined):,} defined, "
          f"{len(undefined):,} undefined, {len(funcs):,} functions")
    counts, unresolved, bad = img.apply_relocations()
    print(f"relocations     : {sum(counts.values()):,}")
    for t, c in sorted(counts.items()):
        print(f"  {RELOC_NAMES.get(t, t):22} {c:>6,}")
    print(f"unresolved syms : {len(unresolved)} names, {sum(unresolved.values()):,} slots")
    for name, c in unresolved.most_common(15):
        print(f"  {name:<48} {c}")
    if bad:
        print(f"UNHANDLED/BAD   : {len(bad)}")
        for row in bad[:10]:
            print(f"  {row}")
    init = img.init_array()
    print(f"init_array      : {len(init)} constructors, first: {[hex(x) for x in init[:5]]}")
    print(f"\nloader status   : {'OK' if not bad else 'REVIEW'}")
    return 0 if not bad else 1


if __name__ == "__main__":
    raise SystemExit(main())
