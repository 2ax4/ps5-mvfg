#!/bin/bash
# M3b-3: build a minimal ps5vk bring-up module (testvk.c -> mod-native.elf) for the in-process loader.
# Links the four driver archives whole-archive + the three Mesa utility objects (link-vk.sh's recipe),
# plus testvk.c's module_start, the SDK stubs, libc and the C++ runtime the driver's objects need.
# Output: raw SCE ELF at $O/mod-native.elf (not signed - the loader reads the raw ELF).
set -e
export PS5_PAYLOAD_SDK=${PS5_PAYLOAD_SDK:-$HOME/ps5sx2-build/deps/sdk285}
SDK=$PS5_PAYLOAD_SDK
NAT=$HOME/ps2wt/leave192/ps5/proto/native
HERE=$HOME/ps2wt/leave192/ps5/coreorbis
CC="$NAT/tooling/prospero-clang18"
LLD=${LLD:-ld.lld-18}
TOOL=${TOOL:-/tmp/g6mod/ps5-native-tool}
VK=$HOME/drv-203/ps5vk-133r57b
VULKAN_INC=$HOME/build-328/3rdparty/vulkan/include
SELF="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$SELF/testvk.c"
O=/tmp/g6mod/vk; mkdir -p "$O"

echo "=== compile testvk.c ==="
sh "$CC" -std=c11 -O2 -march=znver2 -mavx2 -mno-vzeroupper -fPIC -fvisibility=hidden \
  -ffunction-sections -fdata-sections -I"$VULKAN_INC" -c "$SRC" -o "$O/testvk.o"

echo "=== pie link (driver whole-archive + mesa-util + stubs + C++ runtime) ==="
STUBS=$(find "$SDK/target/lib" -maxdepth 1 -name '*.so' ! -name 'libScePosixForWebKit.so' ! -name 'libSceGLSlimVSH.so' | sort)
# shellcheck disable=SC2086
"$LLD" -m elf_x86_64 -pie -z max-page-size=0x4000 -mllvm -emulated-tls --hash-style=gnu \
  -T "$NAT/tooling/native/ps5-pie.ld" -T "$HERE/orbis-shims/ehframe.ld" --eh-frame-hdr \
  --version-script "$SELF/module.map" \
  -e module_start --no-dynamic-linker \
  -o "$O/llvm-pie.elf" "$O/testvk.o" \
  "$VK/lib/mesa-util/u_thread.o" "$VK/lib/mesa-util/anon_file.o" "$VK/lib/mesa-util/os_file.o" \
  --whole-archive \
  "$VK/lib/libps5vk.ps5.a" "$VK/lib/libvk_runtime.ps5.a" \
  "$VK/lib/libpsbc_driver.ps5.a" "$VK/lib/libpsbc_support.ps5.a" \
  --no-whole-archive \
  --as-needed $STUBS -L "$SDK/target/lib" \
  "$SDK/target/lib/libc++.a" "$SDK/target/lib/libc++abi.a" \
  "$SDK/target/lib/libunwind.a" "$SDK/target/lib/libc.a" -lpthread

echo "=== native link (SCE module) ==="
"$TOOL" link --in "$O/llvm-pie.elf" --out "$O/mod-native.elf" \
  --stub-dir "$SDK/target/lib" --module-sdk 0x02000009 --companion-sdk 0x08050001 --file-name "testvk.prx"

echo "=== built $O/mod-native.elf ==="
ls -la "$O/mod-native.elf"
sha256sum "$O/mod-native.elf"
