#!/usr/bin/env python3
"""extract_eboot_chunk.py - pull raw bytes around a runtime VA out of the decrypted
PPSA38500 eboot so they can be disassembled.

The dumped eboot is a plaintext SELF; /tmp/g6mod/ps5-native-tool self --extract
turns it into an ELF whose first LOAD starts at file offset 0x4000, vaddr 0.
Runtime addresses in the klog = 0x400000 (kernel_dynlib_mapbase_addr) + vaddr.

usage: extract_eboot_chunk.py <eboot.elf> <runtime_va> <before> <after> <out.bin>
prints the file offset and the adjusted VA (pass it to objdump --adjust-vma).
"""
import sys

elf, va, before, after, out = sys.argv[1], int(sys.argv[2], 0), int(sys.argv[3], 0), int(sys.argv[4], 0), sys.argv[5]
rel = va - 0x400000          # ELF vaddr
base_va = rel - before
off = 0x4000 + base_va       # first LOAD: file offset 0x4000, vaddr 0
with open(elf, "rb") as f:
    f.seek(off)
    data = f.read(before + after)
with open(out, "wb") as f:
    f.write(data)
print(f"runtime va {va:#x} -> elf vaddr {rel:#x}, file offset {off:#x}, chunk {len(data)} bytes")
print(f"objdump --adjust-vma={base_va:#x}")
