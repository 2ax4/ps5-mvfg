#!/bin/bash
# Build fwprobe.elf, the read-only firmware probe (fwprobe.c). Needs only the public ps5-payload-sdk
# (github.com/ps5-payload-dev/sdk) - not the private module sources the frame generation itself needs.
#   PS5_PAYLOAD_SDK=<installed sdk> bash native/m2r/build-fwprobe.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_TC="$HERE/../../toolchain"
if [ -z "${PS5_PAYLOAD_SDK:-}" ] && [ ! -d "$HOME/rps5/toolchain/ps5-payload-sdk" ] && [ -d "$REPO_TC/ps5-payload-sdk" ]; then
  PS5_PAYLOAD_SDK="$(cd "$REPO_TC/ps5-payload-sdk" && pwd)"
fi
if [ "$(uname -s)" = "Darwin" ] && command -v brew >/dev/null 2>&1; then
  LLVM_P="$(brew --prefix llvm 2>/dev/null || true)"
  LLD_P="$(brew --prefix lld 2>/dev/null || true)"
  [ -d "$LLVM_P/bin" ] && export PATH="$LLVM_P/bin:$PATH"
  [ -d "$LLD_P/bin" ] && export PATH="$LLD_P/bin:$PATH"
fi
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
file_size() { stat -c %s "$1" 2>/dev/null || stat -f %z "$1"; }
sha256_short() { (sha256sum "$1" 2>/dev/null || shasum -a 256 "$1") | cut -c1-8; }
[ -x "$SDK/bin/prospero-clang" ] || { echo "no ps5-payload-sdk at $SDK (set PS5_PAYLOAD_SDK)"; exit 1; }
rm -f "$HERE/fwprobe.elf"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -I"$HERE" -I"$HERE/../one" -o "$HERE/fwprobe.elf" "$HERE/fwprobe.c"
test -s "$HERE/fwprobe.elf" || { echo "BUILD FAILED: fwprobe.elf"; exit 1; }
echo "fwprobe.elf $(sha256_short "$HERE/fwprobe.elf") ($(file_size "$HERE/fwprobe.elf") bytes)"
