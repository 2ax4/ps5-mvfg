#!/bin/bash
# Build stop_others.elf: kills any other ps5-fg payload waiting for the launch (a resident launcher blocks the
# one-payload flow with "another ps5-fg payload (pid N) is already waiting"). Needs only the public ps5-payload-sdk.
#   PS5_PAYLOAD_SDK=<installed sdk> bash native/tools/build-stop-others.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_TC="$HERE/../../toolchain"
if [ -z "${PS5_PAYLOAD_SDK:-}" ] && [ ! -d "$HOME/rps5/toolchain/ps5-payload-sdk" ] && [ -d "$REPO_TC/ps5-payload-sdk" ]; then
  PS5_PAYLOAD_SDK="$(cd "$REPO_TC/ps5-payload-sdk" && pwd)"
fi
SDK=${PS5_PAYLOAD_SDK:-$HOME/rps5/toolchain/ps5-payload-sdk}
[ -x "$SDK/bin/prospero-clang" ] || { echo "no ps5-payload-sdk at $SDK (set PS5_PAYLOAD_SDK)"; exit 1; }
rm -f "$HERE/stop_others.elf"
"$SDK/bin/prospero-clang" -Wall -Wextra -Werror -O2 -o "$HERE/stop_others.elf" "$HERE/stop_others.c"
test -s "$HERE/stop_others.elf" || { echo "BUILD FAILED: stop_others.elf"; exit 1; }
echo "stop_others.elf $(sha256sum "$HERE/stop_others.elf" | cut -c1-8) ($(stat -c %s "$HERE/stop_others.elf") bytes)"
