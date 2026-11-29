#!/bin/bash
# Build everything under native/m3b2/: the two code blobs, the test PIE, and the two payloads.
# Run from WSL, like native/m3b/build.sh.
#   1. regenerate threadblob_blob.h + markerblob_blob.h from the .c sources (build-blobs.sh);
#   2. build the test PIE (testpie.elf -> testpie_blob.h) (build-testpie.sh);
#   3. compile m3b2a.c and m3b2b.c into payloads with the PS5 payload SDK (prospero-clang).
set -euo pipefail
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LLVM_CONFIG=$LLVM_BIN/llvm-config
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# 1. code blobs -> headers (threadblob_blob.h, markerblob_blob.h)
bash "$HERE/build-blobs.sh"

# 2. test PIE -> testpie.elf + testpie_blob.h (verbose dump suppressed; stderr kept)
bash "$HERE/build-testpie.sh" > /dev/null

# 2b. test module (SCE imports) -> testmod_blob.h
bash "$HERE/build-testmod.sh" > /dev/null

# 3. payloads
for p in m3b2a m3b2b m3b2c; do
  rm -f "$HERE/$p.elf"
  "$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -I"$HERE" -o "$HERE/$p.elf" "$HERE/$p.c" 2>&1 | grep -v 'no version information' || true
  test -s "$HERE/$p.elf" || { echo "BUILD FAILED: $p"; exit 1; }
  sha256sum "$HERE/$p.elf"
done
echo "built m3b2a.elf m3b2b.elf m3b2c.elf"
