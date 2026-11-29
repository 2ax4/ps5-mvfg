# third_party/lsfg-vk

The Lossless Scaling frame-generation backend, vendored here so the module builds without an external path. These
are **third-party sources**, not part of this project's own code:

- **Copyright 2025 lsfg-vk** and **Copyright 2026 Eden Emulator Project**
- **GPL-3.0-or-later** (`SPDX-License-Identifier` headers are in every file; see the repo-root `LICENSE`).

The module (`native/m3b3/lsfg_test.cpp` and the LSFG backend) compiles these for the switchable Lossless Scaling
frame-generation path. `native/m3b3/setup.sh` stages them (and marker-patches copies under `/tmp`); the originals
here are unmodified. Keep the per-file copyright and SPDX headers intact in anything you redistribute.

At runtime the backend still needs the user's own **Lossless Scaling** `Lossless.dll` for its shaders — that is a
paid app and is not included (see `BUILD.md`).
