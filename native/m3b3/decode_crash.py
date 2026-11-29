#!/usr/bin/env python3
"""Decode crash-raw.txt: the kernel's raw siginfo + ucontext + [ctx, ctx+4KB) of the
faulting thread's stack. Module-code pointers (runtime 0x200160000..0x20159c000) in the
window are return addresses / the rip; symbolise them against the module's ELF."""
import subprocess
import sys

BASE = 0x200160000
TOP = 0x20159C000
ELF = "/tmp/g6mod/lsfg/llvm-pie.elf"

lines = [l.strip() for l in open(sys.argv[1]) if l.strip()]
q = [int(l, 16) for l in lines]
print(f"{len(q)} qwords")

# symbol table from the module ELF (sorted by address)
syms = []
out = subprocess.run(["llvm-nm-18", "--defined-only", "-n", ELF], capture_output=True, text=True).stdout
for ln in out.splitlines():
    parts = ln.split()
    if len(parts) == 3:
        addr, typ, name = parts
        try:
            syms.append((int(addr, 16), typ, name))
        except ValueError:
            pass
syms.sort()
addrs = [s[0] for s in syms]

import bisect
def sym(v):
    vaddr = v - BASE
    i = bisect.bisect_right(addrs, vaddr) - 1
    if i >= 0:
        a, t, n = syms[i]
        return f"{n}+0x{vaddr - a:x}"
    return "?"

def kind(v):
    if BASE <= v < TOP:
        return "MODULE"
    if 0x800000000 <= v < 0x880000000:
        return "sys"
    if v >= 0x200000000:
        return "dmem"
    return ""

print("\n== siginfo raw (q0..q7) ==")
for i in range(0, min(8, len(q))):
    print(f"  q{i}: {q[i]:#018x}")

print("\n== all module-code pointers in the window, in address order ==")
for i, v in enumerate(q):
    if BASE <= v < TOP:
        tag = "SIGINFO" if i < 8 else ("UCONTEXT" if i < 72 else "STACK")
        print(f"  [{i:4d}] {v:#018x} {tag:8s} {sym(v)}")

print("\n== first 40 qwords with classification (ucontext region) ==")
for i in range(0, min(40, len(q))):
    v = q[i]
    print(f"  [{i:3d}] {v:#018x} {kind(v)}")
