#!/bin/bash
# Host test of the settings file (native/one/settings.inc): /data/ps5-fg/settings.txt kept in step with the
# /data/ps5-fg/switches/<name> switches, in a temporary folder. Needs gcc or clang.
#   bash native/one/tests/run_settings_test.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o "$B/settings_test" \
  "$HERE/settings_test.c"
"$B/settings_test"
