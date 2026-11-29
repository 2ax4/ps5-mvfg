#!/bin/bash
# compile lsfg_test.cpp standalone (same flags as build-lsfg.sh) to surface errors
NAT=$HOME/ps2wt/leave192/ps5/proto/native
CC="$NAT/tooling/prospero-clang18"
VULKAN_INC=$HOME/build-328/3rdparty/vulkan/include
sh "$CC" -std=c++20 -O2 -march=znver2 -msse4.1 -mavx2 -mno-vzeroupper -fno-exceptions -fPIC \
  -fvisibility=hidden -ffunction-sections -fdata-sections -DORBIS_VULKAN \
  -I"$VULKAN_INC" -I/tmp/lsfg-src -I/tmp/vkloader \
  -c /tmp/lsfg_test.cpp -o /tmp/lsfg_test_check.o
