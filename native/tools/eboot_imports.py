"""List the the game eboot's imports per library: each import symbol (NID#lib#module), its GOT slot (from the PLT/GOT
relocations), and the libraries' ids. Read-only, on the decrypted Desktop\\the game\\eboot.elf.

usage: python -I eboot_imports.py [eboot.elf] [--lib libScePsml_mfsr2] [--tags]
"""
import argparse
import struct
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("elf", nargs="?", default=None)
ap.add_argument("--lib", action="append", default=[], help="only these libraries (by name)")
ap.add_argument("--tags", action="store_true", help="print every dynamic tag")
ap.add_argument("--got", action="append", default=[], help="only the imports at these GOT slots (hex)")
a = ap.parse_args()
a.elf = a.elf or localcfg.require("eboot")

data = open(a.elf, "rb").read()
phoff, = struct.unpack_from("<Q", data, 0x20)
phnum, = struct.unpack_from("<H", data, 0x38)
phs = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * 56) for i in range(phnum)]


def va2off(va):
    for t, f, off, v, p, fs, ms, al in phs:
        if t == 1 and v <= va < v + fs:
            return off + va - v
    return None


dyn = next(p for p in phs if p[0] == 2)
tags = []
for i in range(dyn[5] // 16):
    tag, val = struct.unpack_from("<qQ", data, dyn[2] + i * 16)
    if tag == 0:
        break
    tags.append((tag & 0xFFFFFFFFFFFFFFFF, val))
if a.tags:
    for tag, val in tags:
        print(f"{tag:#x} {val:#x}")


def tag1(t):
    return next((v for k, v in tags if k == t), None)


strtab, symtab, strsz = tag1(5), tag1(6), tag1(10)
jmprel, pltrelsz, rela, relasz = tag1(23), tag1(2), tag1(7), tag1(8)
stroff = va2off(strtab) if strtab is not None and va2off(strtab) is not None else strtab
symoff = va2off(symtab) if symtab is not None and va2off(symtab) is not None else symtab


def cstr(o):
    e = data.index(b"\0", o)
    return data[o:e].decode("latin-1")


# SCE library / module tags: name offset in the low 32 bits, id in the top 16
libs, mods = {}, {}
for tag, val in tags:
    if tag in (0x61000049, 0x61000047, 0x6100004B):  # import lib (+export, +4-byte variants)
        libs[val >> 48] = cstr(stroff + (val & 0xFFFFFFFF))
    elif tag in (0x6100000F, 0x6100000D, 0x61000043, 0x61000041):
        mods[val >> 48] = cstr(stroff + (val & 0xFFFFFFFF))
print("libraries:", ", ".join(f"{k}={v}" for k, v in sorted(libs.items())))


def b64id(s):
    al = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
    n = 0
    for ch in s:
        n = n * 64 + al.index(ch)
    return n


def sym(idx):
    name_off, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", data, symoff + idx * 24)
    return cstr(stroff + name_off), value, shndx


want = {k for k, v in libs.items() if not a.lib or v in a.lib}
want_got = {int(g, 16) for g in a.got}
for base, sz, label in ((jmprel, pltrelsz, "jmprel"), (rela, relasz, "rela")):
    if base is None or sz is None:
        continue
    o = va2off(base)
    if o is None:
        o = base
    for i in range(sz // 24):
        r_off, r_info, r_add = struct.unpack_from("<QQq", data, o + i * 24)
        si = r_info >> 32
        if si == 0:
            continue
        name, value, shndx = sym(si)
        if "#" not in name or shndx != 0:
            continue
        parts = name.split("#")
        try:
            lib = b64id(parts[1])
        except ValueError:
            continue
        if lib in want and (not want_got or r_off in want_got):
            print(f"{label}[{i}] GOT {r_off:#010x} {name:24s} lib {libs.get(lib, lib)} type {r_info & 0xFFFFFFFF}")
