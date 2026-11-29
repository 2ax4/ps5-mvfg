# Building ps5-mvfg

This is research code for a jailbroken PS5. There is no one-command build: the payload links a PS5 Vulkan driver
(included here) and is compiled with a PS5 payload SDK and LLVM toolchain that you must supply yourself. This file
lists every piece, what is in the repo, and the build order.

## License

The PS5 Vulkan driver in `driver/` is **GPL-3.0-or-later**, `Copyright (C) 2026 Mihawk-99`. Because the payload
links it, the combined work is GPL-3.0 as well; the repo ships under **GPL-3.0-or-later** (see `LICENSE`). Keep the
per-file `Copyright` / `SPDX-License-Identifier` headers intact in anything you redistribute.

## What is in the repo

| Part | Where | Notes |
|---|---|---|
| The payload (launch hook, loader, module) | `native/` | the code this project is about |
| PS5 Vulkan driver — source | `driver/*.c`, `driver/*.h`, `driver/Makefile` | 27 files, GPL-3.0 (Mihawk-99). A Mesa-derived Vulkan driver |
| PS5 Vulkan driver — prebuilt archives | `driver/prebuilt/lib/*.a`, `.../mesa-util/*.o` | ~46 MB; what the module links. Build from `driver/` on firmware 13.00 |
| ps5-native-tool source | `native/tool/` | the module's SCE link step |

The `mesa-util` objects (`u_thread.o`, `anon_file.o`, `os_file.o`) are compiled from **Mesa** (MIT); the driver is
derived from Mesa.

## What you must supply

None of these are ours to redistribute — get them from their own sources and point the build at them:

1. **A PS5 payload SDK + LLVM 22**, for the payload (`native/one/build.sh`). It expects
   `PS5_PAYLOAD_SDK=$HOME/rps5/toolchain/ps5-payload-sdk` and `LLVM_BIN=$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin`
   (override both).
2. **The module toolchain**, for `native/m3b3/build-m3b3c.sh`: a prospero `clang++`/`ld.lld`/`llvm-objcopy` (the
   scripts default to the `-18` toolchain and `sdk285`; override `CC`, `LLD`, `OBJCOPY`, `PS5_PAYLOAD_SDK`).
3. **Vulkan headers** (Khronos) at `VULKAN_INC` (default `$HOME/build-328/3rdparty/vulkan/include`), plus VKLoader +
   VMA (AMD, MIT), staged by `native/m3b3/setup.sh`.
4. **The LSFG frame-generation backend sources** that `setup.sh` stages into `/tmp/lsfg-src` (it reads them from a
   path under `$HOME/build-328/...`). The module compiles these for the switchable Lossless Scaling path. **These
   are not in this repo** — see "Not included" below.
5. **Lossless Scaling 3.2.2.0** — your own `Lossless.dll`, for the module's shaders. Put it at the repo root (the
   module build reads `$LOSSLESS_DLL`, default `<repo>/Lossless.dll`). It is a paid app; it is never committed.

## Build order

```bash
# 0. the SCE link tool (needs clang++ with C++20)
clang++ -O2 -std=c++20 native/tool/*.cpp -lz -o /tmp/g6mod/ps5-native-tool

# 1. the in-game module (links driver/prebuilt by default; set VK to use your own driver build)
G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1 bash native/m3b3/build-m3b3c.sh

# 2. the one-file payload (VARIANT=120 or 60; add TESTER=1 and/or DIAG=1 as needed)
VARIANT=120 bash native/one/build.sh
```

The module build (`build-m3b3c.sh` → `setup.sh` → `build-lsfg.sh`) links the driver from `$VK`. By default `$VK` is
the owner's local `~/drv-203/ps5vk-133r57b-dbg` if present, otherwise this repo's `driver/prebuilt`. Set `VK` to
point at a driver you built yourself.

## Rebuilding the driver

`driver/` is the full driver source. Compiling it into the archives needs its own tree (Mesa build system, the PS5
graphics compiler, SDK bits) which is large and not included; the prebuilt archives in `driver/prebuilt/` are there
so you can link the payload without that. If you want to rebuild the driver, start from `driver/Makefile` and the
Mesa-derived layout.

## Not included (and why)

- **The LSFG backend sources** (`setup.sh`'s `/tmp/lsfg-src`): needed to build the module today, but outside this
  commit's scope. Add them under the path `setup.sh` expects, or adjust `setup.sh`.
- **The SDK / toolchain / Vulkan headers**: third-party or SDK material, not ours to ship.
- **`Lossless.dll`**: a paid app.
- **The full driver build tree** (~11 GB) and frame captures: too large and not needed to link the payload.
