#!/bin/bash
# Host test of where frame generation's code goes in the game's text padding (native/one/cave_layout.h, v0.6).
#   bash native/one/tests/run_cave_layout_test.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o "$B/cave_layout_test" \
  "$HERE/cave_layout_test.c"
"$B/cave_layout_test"
