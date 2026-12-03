#!/bin/bash
# In the ps5-mvfg-replay image (replay.py build runs it): compile the FSR3 passes the replay runs, from the live
# sources in native/m3b3/fsr3/ (same glslang flags as gen_fsr3_spv_h.sh), and the replay host.
set -euo pipefail
cd /work
O=native/tools/replay/build
mkdir -p "$O"
S=native/m3b3/fsr3
for s in fi_mv_prep fi_mv_scatter_keys fi_mv_scatter_write; do
  glslangValidator -V --target-env vulkan1.1 -o "$O/$s.spv" "$S/$s.comp" > "$O/$s.log" || { cat "$O/$s.log"; exit 1; }
done
# FSR3_SHADOW_MOVE=1: bit 17 (shadow_move) is compiled out of the console's resolve, but the replay can still try it
glslangValidator -V --target-env vulkan1.1 -DHW_HDR=1 -DFSR3_SHADOW_MOVE=1 -o "$O/fi_resolve_hw.spv" "$S/fi_resolve.comp" > "$O/hw.log" || { cat "$O/hw.log"; exit 1; }
glslangValidator -V --target-env vulkan1.1 -DHW_HDR=0 -DFSR3_SHADOW_MOVE=1 -o "$O/fi_resolve_sw.spv" "$S/fi_resolve.comp" > "$O/sw.log" || { cat "$O/sw.log"; exit 1; }
if [ ! -x "$O/replay" ] || [ native/tools/replay/replay.cpp -nt "$O/replay" ]; then
  g++ -O2 -std=c++17 -o "$O/replay" native/tools/replay/replay.cpp -lvulkan
fi
echo "replay: shaders + host built in $O"
