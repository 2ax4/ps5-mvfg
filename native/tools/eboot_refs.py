"""Find where the the game eboot refers to a function by address: RELATIVE relocations whose addend is it (vtables,
function-pointer tables) and raw 8-byte copies in the data segments. Read-only.

usage: python -I eboot_refs.py <addr_hex> [<addr_hex> ...] [--elf eboot.elf]
"""
import argparse
import struct
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("addr", nargs="+")
ap.add_argument("--elf", default=None)
a = ap.parse_args()
a.elf = a.elf or localcfg.require("eboot")
want = {int(x, 16) for x in a.addr}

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
tags = {}
for i in range(dyn[5] // 16):
    tag, val = struct.unpack_from("<qQ", data, dyn[2] + i * 16)
    if tag == 0:
        break
    tags.setdefault(tag, val)
rela, relasz = tags.get(7), tags.get(8)
o = va2off(rela) if va2off(rela) is not None else rela
hits = 0
for i in range(relasz // 24):
    r_off, r_info, r_add = struct.unpack_from("<QQq", data, o + i * 24)
    if (r_info & 0xFFFFFFFF) == 8 and r_add in want:
        print(f"RELATIVE at {r_off:#010x} -> {r_add:#x}")
        hits += 1
for t, f, off, v, p, fs, ms, al in phs:
    if t != 1 or f & 1:
        continue
    seg = data[off:off + fs]
    for w in want:
        needle = struct.pack("<Q", w)
        j = seg.find(needle)
        while j != -1:
            if j % 8 == 0:
                print(f"raw qword at {v + j:#010x} = {w:#x}")
                hits += 1
            j = seg.find(needle, j + 1)
print(f"{hits} references")
