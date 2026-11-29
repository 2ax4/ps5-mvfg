#!/usr/bin/env python3
"""Dump the 24-byte __emutls_control descriptors from the module ELF.
Segment mapping (from the loader log): file off 0x13d0000 -> vaddr 0x13cc000."""
import struct
import sys

ELF = "/tmp/g6mod/lsfg/llvm-pie.elf"
SEG_OFF = 0x13D0000
SEG_VADDR = 0x13CC000

addrs = {
    "aco::instruction_buffer": 0x13D2D20,
    "call_once_context": 0x13DA558,
    "debug_dump_flags.output": 0x13DA578,
    "debug_dump_flags.rest": 0x13DA598,
    "tl_qsort_r_compar": 0x13DA5D8,
    "tl_qsort_r_arg": 0x13DA5F8,
}

data = open(ELF, "rb").read()
for name, vaddr in addrs.items():
    off = SEG_OFF + (vaddr - SEG_VADDR)
    size, align, index, value = struct.unpack_from("<IIQQ", data, off)
    print(f"{name:28s} size={size:#x} align={align:#x} index={index:#x} value={value:#x}")
