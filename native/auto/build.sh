#!/bin/bash
# Build ps5-fg-auto.elf: the resident auto-launcher (ps5fg_auto.c) with the one payload embedded. Run from WSL after
# building the payload (native/one/build.sh).
#   PAYLOAD=<elf>  the payload to embed (default: native/one/ps5-fg.elf; e.g. native/one/ps5-fg-tester.elf)
#   OUT=<name>     the output name in native/auto/ (default: ps5-fg-auto.elf, or ps5-fg-auto-<payload name> for others)
set -euo pipefail
# the same toolchain setup as native/one/build.sh (the SDK's linker wrapper finds ld.lld through LLVM_CONFIG / PATH)
if [ -z "${LLVM_BIN:-}" ] && [ ! -d "$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin" ]; then
  LLVM_BIN="$(dirname "$(command -v ld.lld)")"
fi
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
LLVM_BIN=${LLVM_BIN:-$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin}
export PATH=$LLVM_BIN:$PATH
export LLVM_CONFIG=$LLVM_BIN/llvm-config
export LD_LIBRARY_PATH=$HOME/rps5/shimlib:${LD_LIBRARY_PATH:-}
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PAYLOAD=${PAYLOAD:-$HERE/../one/ps5-fg.elf}
test -s "$PAYLOAD" || { echo "no payload at $PAYLOAD: build native/one first"; exit 1; }
base=$(basename "$PAYLOAD" .elf)
if [ -z "${OUT:-}" ]; then
  if [ "$base" = ps5-fg ]; then OUT=ps5-fg-auto.elf; else OUT="${base/ps5-fg/ps5-fg-auto}.elf"; fi
fi
# .incbin takes the path inside a string literal: use a copy at a path without spaces
B=/tmp/ps5-fg-auto; mkdir -p "$B"; cp "$PAYLOAD" "$B/payload.elf"
rm -f "$HERE/$OUT"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -DPAYLOAD_ELF="\"$B/payload.elf\"" -o "$HERE/$OUT" \
  "$HERE/ps5fg_auto.c" 2>&1 | grep -v 'no version information' || true
test -s "$HERE/$OUT" || { echo "BUILD FAILED: $OUT"; exit 1; }
sha256_short() { (sha256sum "$1" 2>/dev/null || shasum -a 256 "$1") | cut -c1-8; }
file_size() { stat -c %s "$1" 2>/dev/null || stat -f %z "$1"; }
echo "$OUT $(sha256_short "$HERE/$OUT") ($(file_size "$HERE/$OUT") bytes); payload $(basename "$PAYLOAD") $(sha256_short "$PAYLOAD")"
