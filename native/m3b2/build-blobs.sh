#!/bin/bash
# Build the two code blobs for M3b-2a into C headers (threadblob_blob.h, markerblob_blob.h).
# These are plain position-independent code blobs (no relocations, no RIP-relative). Run from WSL.
#   bash build-blobs.sh
set -euo pipefail
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
B=/tmp/gta6-m3b2; rm -rf "$B"; mkdir -p "$B"

blob() { # <src.c> <ld> <array-name> <placeholder-hex-le-or-none> <out.h>
  local src=$1 ld=$2 name=$3 ph=$4 out=$5
  "$LLVM_BIN/clang" --target=x86_64-unknown-none-elf -O2 -fPIC -ffreestanding -fno-builtin -fno-stack-protector \
    -fno-jump-tables -mno-red-zone -mgeneral-regs-only -fno-asynchronous-unwind-tables -fno-unwind-tables \
    -I"$HERE" -c "$HERE/$src" -o "$B/$name.o"
  "$LLVM_BIN/ld.lld" -T "$HERE/$ld" --no-pie -o "$B/$name.elf" "$B/$name.o" 2>&1 | grep -v 'no version information\|cannot find entry' || true
  "$LLVM_BIN/llvm-objcopy" -O binary --only-section=.text "$B/$name.elf" "$B/$name.bin"
  if "$LLVM_BIN/llvm-readelf" -r "$B/$name.o" 2>/dev/null | grep -E 'R_X86'; then echo "FAIL: $name has relocations"; exit 1; fi
  if "$LLVM_BIN/llvm-objdump" -d "$B/$name.elf" | grep -q '(%rip)'; then echo "FAIL: $name RIP-relative"; exit 1; fi
  python3 - "$B/$name.bin" "$HERE/$out" "$name" "$ph" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read(); out = sys.argv[2]; name = sys.argv[3]; ph = sys.argv[4]
if ph != "none":
    need = int(ph, 16).to_bytes(8, 'little')
    assert data.count(need) == 1, f"{name}: placeholder occurs {data.count(need)} times"
with open(out, 'w') as f:
    f.write("/* generated */\n#pragma once\n")
    f.write(f"static const unsigned int {name}_len = {len(data)};\nstatic const unsigned char {name}[] = {{\n")
    for i in range(0, len(data), 16):
        f.write("  " + ", ".join(f"0x{x:02x}" for x in data[i:i+16]) + ",\n")
    f.write("};\n")
print(f"{name}: {len(data)} bytes -> {out}")
EOF
}

blob threadblob.c threadblob.ld threadblob_blob 0x5a5a4132425a5a5a threadblob_blob.h
blob markerblob.c markerblob.ld markerblob_blob none markerblob_blob.h
echo "blobs built: threadblob_blob.h, markerblob_blob.h"
