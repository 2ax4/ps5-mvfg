#!/bin/bash
# Read-only look at the owner's ps5vk driver for the AGC packet helpers M1 needs.
cd ~/ps5hb-vk120/driver || exit 1
echo "==== ps5vk_encode_trace_timestamp"
grep -rnE -A30 "ps5vk_encode_trace_timestamp\(uint32_t" --include=*.c --include=*.h . | head -45
echo "==== sceAgcCbReleaseMem calls"
grep -rnE -B1 -A4 "sceAgcCbReleaseMem\(" --include=*.c --include=*.h . | head -60
echo "==== command buffer struct in the runtime"
grep -rnE -B2 -A10 "typedef struct (agc_command|command_buffer|agc_cb)" --include=*.h --include=*.c ../.deps/work/opengl-sdk-release/ps5-opengl/src/platform 2>/dev/null | head -30
