#!/bin/bash
# Build the M3b-2b test PIE (a freestanding x86_64 PIE with R_X86_64_RELATIVE relocations) and dump its structure.
# Run from WSL. Output: testpie.elf, then testpie_blob.h (embedded byte array for the payload).
set -euo pipefail
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
B=/tmp/gta6-testpie; rm -rf "$B"; mkdir -p "$B"

"$LLVM_BIN/clang" --target=x86_64-unknown-none-elf -O2 -fPIC -ffreestanding -fno-builtin -fno-stack-protector \
  -fno-asynchronous-unwind-tables -fno-unwind-tables -I"$HERE" -c "$HERE/testpie.c" -o "$B/testpie.o"
"$LLVM_BIN/ld.lld" -pie --no-dynamic-linker -e test_entry -T "$HERE/testpie.ld" -o "$HERE/testpie.elf" "$B/testpie.o" \
  2>&1 | grep -v 'no version information' || true

echo "== header =="
"$LLVM_BIN/llvm-readelf" -h "$HERE/testpie.elf"
echo "== program headers =="
"$LLVM_BIN/llvm-readelf" -l "$HERE/testpie.elf"
echo "== sections =="
"$LLVM_BIN/llvm-readelf" -S "$HERE/testpie.elf"
echo "== relocations =="
"$LLVM_BIN/llvm-readelf" -r "$HERE/testpie.elf"
echo "== dynamic =="
"$LLVM_BIN/llvm-readelf" -d "$HERE/testpie.elf" 2>&1 || true
echo "== symbols of interest =="
"$LLVM_BIN/llvm-readelf" -s "$HERE/testpie.elf" | grep -E 'test_entry| note$' || true

# embed as a C header for the payload
python3 - "$HERE/testpie.elf" "$HERE/testpie_blob.h" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read()
with open(sys.argv[2], 'w') as f:
    f.write("/* generated from testpie.elf */\n#pragma once\n")
    f.write(f"static const unsigned int testpie_len = {len(data)};\nstatic const unsigned char testpie[] = {{\n")
    for i in range(0, len(data), 16):
        f.write("  " + ", ".join(f"0x{x:02x}" for x in data[i:i+16]) + ",\n")
    f.write("};\n")
print(f"testpie: {len(data)} bytes -> testpie_blob.h")
EOF
