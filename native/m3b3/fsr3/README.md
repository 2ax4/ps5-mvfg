# AMD FidelityFX Optical Flow / FSR 3.1 Shaders for PS5 (`ps5vk`)

Adapted from AMD's **FidelityFX SDK** (`GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`, MIT License, `Kits/FidelityFX/framegeneration/fsr3/include/gpu/{opticalflow,frameinterpolation}`).

## Upstream License (MIT)

```text
Copyright (C) 2026 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
```

## `ps5vk` (RDNA 2) Adaptations

1. **FP32 (`FFX_HALF = 0`)**: No `shaderFloat16` / `16bitStorage` required; all passes compile on `libpsbc` as `wave32` with zero VGPR spills.
2. **LDS reductions instead of subgroup arithmetic**: All wave sums/mins (`of_search.comp`, `of_scd.comp`, `of_scale.comp`) use deterministic 64-thread `shared` memory tree reductions (`barrier()`).
3. **Workgroup & UAV limits**: All passes use `<= 64` threads (`<= 128` limit), `<= 2,176` B LDS (`<= 16,384` B limit), and `<= 1` storage image (`<= 4` limit).
4. **Supported formats**: `R8_UINT` luma pyramid (`480×270 → 120×68`), `R16G16_SFLOAT` optical flow vectors (with Level 0 parabolic subpixel refinement), and `R32_UINT` SSBO atomics for the forward-projected `60×34` `OpticalFlowVectorField`.
5. **Hardware `2_10_10_10_UNORM` HDR + 8-bit SDR**: `fi_resolve.comp` is dual-compiled (`-DHW_HDR=1` for SDR and PS5 hardware format word `50`, `-DHW_HDR=0` as software `2:10:10:10` fallback) and fuses `mvview`'s `2560×1440` game MVs & reversed-Z depth with depth-gated Optical Flow, exact `PPSA38500` HUD preservation, and continuous-surface shadow anti-flicker.
