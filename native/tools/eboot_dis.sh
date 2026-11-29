#!/bin/bash
# dis.sh <slice.bin (windows-side scratch path in /mnt/c form)> <vma_hex>
B=~/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin
$B/llvm-objcopy -I binary -O elf64-x86-64 --rename-section=.data=.text,code "$1" /tmp/slice.o
$B/llvm-objdump -d -M intel --no-show-raw-insn --adjust-vma=0x$2 /tmp/slice.o | sed 's/<_binary[^>]*>//'
