#!/bin/bash
# Host test of the players' XML patches (native/one/xml_patches.h + user_patches.inc). Needs gcc or clang.
#   bash native/one/tests/run_user_patches_test.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$HERE/../../.." && pwd)"
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o "$B/user_patches_test" \
  "$HERE/user_patches_test.c"
"$B/user_patches_test" "$REPO/patches/PPSA38500.xml"
