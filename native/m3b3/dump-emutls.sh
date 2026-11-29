#!/bin/bash
# dump the 24-byte __emutls_control descriptors of all 6 emutls variables in the module
for a in 0x13d2d20 0x13da558 0x13da578 0x13da598 0x13da5d8 0x13da5f8; do
  stop=$(printf '0x%x' $((a + 24)))
  echo "=== $a ==="
  llvm-objdump-18 -s --start-address=$a --stop-address=$stop /tmp/g6mod/lsfg/llvm-pie.elf | tail -2
done
