"""Find the call sites of imported functions in the the game eboot: the PLT stubs (jmp [rip+x]) that go through the given
GOT slots, and every direct call (call rel32 to a stub, or call [rip+x] on the slot). Read-only.

usage: python -I eboot_callsites.py <got_hex> [<got_hex> ...] [--elf eboot.elf]
"""
import argparse
import re
import struct
import os, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # localcfg is next to this script (-I leaves it off sys.path)
import localcfg  # noqa: E402 - console address and local paths: env vars or native/tools/local.json (not in git)

ap = argparse.ArgumentParser()
ap.add_argument("got", nargs="+")
ap.add_argument("--elf", default=None)
ap.add_argument("--code", action="store_true", help="the addresses are functions: list the calls/jmps to them")
a = ap.parse_args()
a.elf = a.elf or localcfg.require("eboot")
gots = [int(g, 16) for g in a.got]

data = open(a.elf, "rb").read()
phoff, = struct.unpack_from("<Q", data, 0x20)
phnum, = struct.unpack_from("<H", data, 0x38)
phs = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * 56) for i in range(phnum)]
text = next(p for p in phs if p[0] == 1 and p[1] & 1)
t_off, t_va, t_sz = text[2], text[3], text[5]
code = data[t_off:t_off + t_sz]

if a.code:
    found = {g: [] for g in gots}
    for m in re.finditer(rb"[\xe8\xe9]", code):
        i = m.start()
        if i + 5 > len(code):
            continue
        rel, = struct.unpack_from("<i", code, i + 1)
        target = t_va + i + 5 + rel
        if target in found:
            found[target].append((t_va + i, "call" if code[i] == 0xE8 else "jmp"))
    for g in gots:
        print(f"{g:#010x}: {len(found[g])} sites " + " ".join(f"{k}@{v:#x}" for v, k in found[g][:20]))
    raise SystemExit(0)

stubs, direct = {}, {g: [] for g in gots}
gotset = set(gots)
for m in re.finditer(rb"\xff[\x25\x15]", code):
    i = m.start()
    if i + 6 > len(code):
        continue
    rel, = struct.unpack_from("<i", code, i + 2)
    target = t_va + i + 6 + rel
    if target in gotset:
        if code[i + 1] == 0x25:
            stubs[t_va + i] = target
        else:
            direct[target].append(t_va + i)
calls = {s: [] for s in stubs}
for m in re.finditer(rb"[\xe8\xe9]", code):
    i = m.start()
    if i + 5 > len(code):
        continue
    rel, = struct.unpack_from("<i", code, i + 1)
    target = t_va + i + 5 + rel
    if target in calls:
        calls[target].append((t_va + i, "call" if code[i] == 0xE8 else "jmp"))
for g in gots:
    print(f"GOT {g:#010x}:")
    for s, sg in stubs.items():
        if sg == g:
            print(f"  stub {s:#010x}: {len(calls[s])} sites " + " ".join(f"{k}@{v:#x}" for v, k in calls[s][:12]))
    if direct[g]:
        print(f"  call [rip] sites: " + " ".join(f"{v:#x}" for v in direct[g][:12]))
