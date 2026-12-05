#!/bin/bash
# Host test of the /data layout move (native/one/layout.inc): an older install moved into /data/ps5-fg, in a temporary
# folder. Needs gcc or clang.
#   bash native/one/tests/run_layout_test.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror -Wno-unused-result -fsanitize=address,undefined -o "$B/layout_test" "$HERE/layout_test.c"
cd "$B" && ./layout_test
