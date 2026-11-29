"""Find the code in the the game eboot that takes the address of something: rip-relative lea/mov/cmp (any [rip+disp32]
operand whose target is the address). Read-only.

usage: python -I eboot_xrefs.py <addr_hex> [<addr_hex> ...] [--elf eboot.elf]
"""
import argparse
import re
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
text = next(p for p in phs if p[0] == 1 and p[1] & 1)
t_off, t_va, t_sz = text[2], text[3], text[5]
code = data[t_off:t_off + t_sz]
# REX.W/R + (lea 8d | mov 8b | mov 89 | cmp 39/3b | test 85) + modrm with mod=00 rm=101 (rip-relative)
pat = re.compile(rb"[\x48\x4c\x49\x4d][\x8d\x8b\x89\x39\x3b\x85\x03\x2b][\x05\x0d\x15\x1d\x25\x2d\x35\x3d]")
for m in pat.finditer(code):
    i = m.start()
    rel, = struct.unpack_from("<i", code, i + 3)
    target = t_va + i + 7 + rel
    if target in want:
        op = {0x8d: "lea", 0x8b: "mov r,[m]", 0x89: "mov [m],r"}.get(code[i + 1], f"op {code[i + 1]:#x}")
        print(f"{t_va + i:#010x}: {op} -> {target:#x}")
