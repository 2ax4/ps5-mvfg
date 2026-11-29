#!/bin/bash
# Build a minimal module with imports for M3b-2c: testmod2.c has a module_start entry (NOT app_crt/_start) that
# imports open/write/close and writes a marker file. Output: the RAW SCE ELF (mod-native.elf), which the in-process
# loader (m3b2c) will map + relocate + resolve imports + call. No signing (the loader reads the raw ELF).
set -e
export PS5_PAYLOAD_SDK=${PS5_PAYLOAD_SDK:-$HOME/ps5sx2-build/deps/sdk285}
SDK=$PS5_PAYLOAD_SDK
NAT=$HOME/ps2wt/leave192/ps5/proto/native
HERE=$HOME/ps2wt/leave192/ps5/coreorbis
CC="$NAT/tooling/prospero-clang18"
LLD=${LLD:-ld.lld-18}
TOOL=${TOOL:-/tmp/g6mod/ps5-native-tool}
SELF="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="${1:-$SELF/../mod/testmod2.c}"
O=/tmp/g6mod/m3b2c; mkdir -p "$O"

echo "=== compile testmod2.c (module_start, no CRT, no SSE/AVX) ==="
sh "$CC" -O2 -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -mno-sse -mno-avx -c "$SRC" -o "$O/testmod2.o"

echo "=== pie link -e module_start --no-dynamic-linker ==="
STUBS=$(find "$SDK/target/lib" -maxdepth 1 -name '*.so' ! -name 'libScePosixForWebKit.so' ! -name 'libSceGLSlimVSH.so' | sort)
# shellcheck disable=SC2086
"$LLD" -m elf_x86_64 -pie -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -T "$NAT/tooling/native/ps5-pie.ld" -T "$HERE/orbis-shims/ehframe.ld" --eh-frame-hdr \
  -e module_start --no-dynamic-linker \
  -o "$O/llvm-pie.elf" "$O/testmod2.o" \
  --as-needed $STUBS -L "$SDK/target/lib" "$SDK/target/lib/libc.a" -lpthread

echo "=== native link (SCE import table) ==="
"$TOOL" link --in "$O/llvm-pie.elf" --out "$O/mod-native.elf" \
  --stub-dir "$SDK/target/lib" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name "testmod2.prx"

echo "=== built $O/mod-native.elf ==="
sha256sum "$O/mod-native.elf"
ls -la "$O/mod-native.elf"

# embed as a C header for the m3b2c payload
OUT_H="$SELF/testmod_blob.h"
python3 - "$O/mod-native.elf" "$OUT_H" <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read()
with open(sys.argv[2], 'w') as f:
    f.write("/* generated from testmod2 mod-native.elf */\n#pragma once\n")
    f.write(f"static const unsigned int testmod_len = {len(data)};\nstatic const unsigned char testmod[] = {{\n")
    for i in range(0, len(data), 16):
        f.write("  " + ", ".join(f"0x{x:02x}" for x in data[i:i+16]) + ",\n")
    f.write("};\n")
print(f"testmod: {len(data)} bytes -> {sys.argv[2]}")
EOF
