#!/usr/bin/env python3
"""ELF64/AArch64 census for CamScanner-Native (adapted from Asphalt6-Native tools/elf_census.py).

Usage: python tools/elf_census.py analysis/libs/libmagicenhancer.so [more.so ...]
"""
import struct
import sys
from collections import Counter
from pathlib import Path

STT_FUNC, STT_OBJECT = 2, 1


def classify(name):
    if name.startswith(("_ZN2cv", "_ZNK2cv", "_ZNV2cv")):
        return "cv:: (OpenCV)"
    if name.startswith(("_ZNSt6__ndk1", "_ZNKSt6__ndk1", "_ZNSt3__1", "_ZNKSt3__1", "_ZSt", "_ZNSt")):
        return "std::__ndk1 (libc++)"
    if "scanet" in name:
        return "scanet:: (own)"
    if "shadow_detect" in name:
        return "shadow_detect:: (own)"
    if "model_cipher" in name:
        return "model_cipher:: (own)"
    if "CVNN" in name:
        return "CVNN:: (own/NN runtime)"
    if name.startswith("AndroidBitmap"):
        return "AndroidBitmap (shim)"
    if name.startswith("__android_log"):
        return "__android_log (shim)"
    if name.startswith(("__cxa", "_Unwind", "__aeabi", "_Zdl", "_Znw", "_Zna")):
        return "C++ ABI/runtime"
    if name.startswith("_Z"):
        return "other C++ (own/other libs)"
    return "C / libc / libm / pthread"


def census(path):
    data = Path(path).read_bytes()
    (e_shoff,) = struct.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        name_i, typ, flags, addr, offset, size, link, _info, _align, entsize = struct.unpack_from("<IIQQQQIIQQ", data, off)
        secs.append(dict(name_i=name_i, typ=typ, addr=addr, offset=offset, size=size, link=link, entsize=entsize))
    shstr = secs[e_shstrndx]
    def sname(s):
        end = data.index(b"\0", shstr["offset"] + s["name_i"])
        return data[shstr["offset"] + s["name_i"]:end].decode()
    for s in secs:
        s["name"] = sname(s)

    print(f"# ELF64 census — `{Path(path).name}` ({len(data):,} bytes)\n")
    print("| Section | Address | Size | Role |")
    print("|---|---|---|---|")
    role = {".text": "code", ".rodata": "read-only data", ".data.rel.ro": "vtables/pointers",
            ".init_array": "global ctors", ".fini_array": "global dtors", ".got": "GOT",
            ".data": "initialised globals", ".bss": "zero globals", ".eh_frame": "unwind"}
    for s in secs:
        if s["size"] and s["name"]:
            print(f"| `{s['name']}` | 0x{s['addr']:x} | {s['size']:,} | {role.get(s['name'], '')} |")
    print(f"\n.symtab present: {any(s['name'] == '.symtab' for s in secs)}\n")

    for sec_name in (".dynsym", ".symtab"):
        sec = next((s for s in secs if s["name"] == sec_name), None)
        if not sec:
            continue
        strsec = secs[sec["link"]]
        def sym_name(off):
            end = data.index(b"\0", strsec["offset"] + off)
            return data[strsec["offset"] + off:end].decode(errors="replace")
        funcs_def, funcs_undef, objs = [], [], 0
        own_exports, groups_undef = [], Counter()
        n = sec["size"] // 24
        for i in range(n):
            name_i, info, _other, shndx, _val, _sz = struct.unpack_from("<IBBHQQ", data, sec["offset"] + i * 24)
            if not name_i:
                continue
            nm = sym_name(name_i)
            typ = info & 0xF
            if typ == STT_FUNC:
                (funcs_def if shndx != 0 else funcs_undef).append(nm)
                if shndx != 0 and classify(nm) not in ("cv:: (OpenCV)", "std::__ndk1 (libc++)"):
                    own_exports.append(nm)
                if shndx == 0:
                    groups_undef[classify(nm)] += 1
            elif typ == STT_OBJECT and shndx != 0:
                objs += 1
        print(f"## {sec_name}: {len(funcs_def)} FUNC defined, {len(funcs_undef)} FUNC undefined, {objs} OBJECT defined\n")
        print("Undefined imports by group:")
        for g, c in groups_undef.most_common():
            print(f"- {g}: {c}")
        print("\nDefined non-OpenCV/non-std exports (sample):")
        for nm in own_exports[:30]:
            print(f"- `{nm}`")
        print(f"\n(total non-OpenCV/non-std defined FUNC exports: {len(own_exports)})\n")


if __name__ == "__main__":
    for p in sys.argv[1:]:
        census(p)
        print("---\n")
