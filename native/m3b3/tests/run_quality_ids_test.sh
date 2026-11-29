#!/bin/bash
# Host check of the quality shader set (quality_ids_test.cpp) against the staged /tmp/lsfg-src.
# Stage first: G6_MULTIGEN=1 G6_INLINE=1 G6_LSFG_QUALITY=1 bash ../setup.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
grep -q "the game quality" /tmp/lsfg-src/lossless_dll.h || { echo "stage with G6_LSFG_QUALITY=1 first"; exit 1; }
g++ -std=c++20 -O1 -I/tmp/lsfg-src -I/tmp/vkloader -I"$HOME/build-328/3rdparty/vulkan/include" \
  -o /tmp/quality_ids_test "$HERE/quality_ids_test.cpp" /tmp/lsfg-src/lossless_dll.cpp /tmp/lsfg-src/lsfg_translate.cpp
/tmp/quality_ids_test "$@"
