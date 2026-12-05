# Porting AMD FidelityFX FSR 3.1 (Optical Flow + Frame Interpolation) to PS5 (`ps5-mvfg`)

**Target hardware:** Base PS5 (AMD RDNA 2 / GFX10.3, 36 CU, 12,438 MiB direct memory), firmware `13.42` (`0x13420000`), `ps5-mvfg` v0.5+ (`SF_POOL_BYTES=0`).  
**Primary target title:** `PPSA38500` (`01.002.001`, 2560×1440 internal render, 3840×2160 10-bit HDR / 8-bit SDR display buffers).  
**Status:** Phase 0, Phase 1, and Phase 2 implemented, built, and verified live on Base PS5 `13.42` (`auto-baseps5-fsr3.elf`, live-switchable `MOTION / LSFG / FSR3` in the in-game menu via `L1 + R1 + click touchpad`).

---

## 1. Why FSR 3.1 Instead of LSFG, MAKO FG, or Pure MVFG?

| Approach | Inputs | License / Source | Base PS5 10-bit HDR Cost | Observed Pros / Cons on Base PS5 `13.42` |
|---|---|---|---|---|
| **LSFG 3.1 (`lsfg-vk`)** | Color only | Proprietary `Lossless.dll` + GPL shim | Heavy (`29.4 fps` real, `marker_wait 21.2 ms`, `avg_words 6719`, 76-pipeline CNN) | No MV hook needed; heavier GPU load, lower visual quality, ghosts static HUDs. |
| **MAKO FG V1.30** | Color only | CC BY-NC weights, **closed Linux `.a`** | N/A | **Blocked on PS5:** closed Linux x86_64 glibc 2.35 binary requiring `VK_KHR_timeline_semaphore` + `VK_KHR_external_memory_fd` (not in `ps5vk`). |
| **`ps5-mvfg` (`MOTION`)** | Game MVs + Depth + Color | GPL-3.0 (in-repo) | Very light (`29.99 fps` locked on foot, `marker_wait 0.35 ms`, `avg_words 1806`) | Lowest overhead, HDR-native, HUD detection; pure MV warping shows more ghosting than FSR3 on disocclusions and non-MV effects. |
| **AMD FidelityFX FSR 3.1 (`FSR3`)** | Game MVs + Depth + Color + Optical Flow | **MIT** (GPUOpen `FidelityFX-SDK`) | Light (`limited 87.4%` / `10.0 ms` idle headroom on foot; `27.5–27.9 fps` heavy city driving; entire OF pipeline costs **~0.4–0.5 ms**) | Best overall visual quality vs LSFG and less ghosting than `MOTION`; no `Lossless.dll`; native HW `2_10_10_10_UNORM` HDR; low input lag; only **~2 MiB** extra VRAM. |

**Key architecture decision:** Instead of porting AMD's large C++ `ffx_vk` host SDK, AMD's MIT-licensed **Optical Flow + Frame Interpolation** compute algorithms (upstream `GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`, under `Kits/FidelityFX/framegeneration/fsr3/include/gpu/{opticalflow,frameinterpolation}`) are compiled into SPIR-V C headers (`native/m3b3/fsr3_spv.h`) and driven by `native/m3b3/fsr3.inc` inline inside the game's own DCB, reusing `mvfg`'s calibrated `2560×1440` MV/depth ring and 9-level hole-filled pyramid.

---

## 2. What `ps5-mvfg` v0.5 Provides

Verified on Base PS5 `13.42`:
- **Launch injection & base PS5 memory management:**
  - `native/m2r/m2inj.c` + `FW_GENERIC` runs on `13.42` (`0x13420000`), appends 4 extra display buffers (6 total), and resolves `fn_alloc2` (`0x800299610`) directly at arm.
  - `native/one/patches.inc` auto-detects base PS5 (`12,438 MiB` < `12.75 GiB`), applies **PSSR off** and **GPU memory −1 GiB** (5,212 MiB game GPU block → **~914 MiB free**).
- **Upscaler input hook (`native/m3b3/mvview.inc`):**
  - Hooks the upscaler's `apply` vtable slot and snapshots raw 32-byte AGC texture descriptors for color (`+0x00`), reversed-Z depth (`+0x08`, `near = 0.05`, `far = 10000.0`), and motion vectors (`+0x28`, `2560×1440`, `R16G16_SFLOAT` / format 29), plus camera-cut detection (`g_mv_cuts`) and raw AGC view overrides (`ps5vk_ps5_set_raw_view()`).
- **Inline GPU execution & pacing (`native/m3b3/loop_label_inline.inc`):**
  - 8-slot inline command-buffer ring inside the game's DCB, 3-frame input ring, present thread, 10-bit HDR auto-detection (`mvfg_detect_hdr()`), and live in-game menu (`L1 + R1 + click touchpad`).

---

## 3. Audited `ps5vk` Constraints & Verified `libpsbc` Behavior

Audited from `driver/ps5vk_*.c` and verified on hardware via `/data/ps5-fg/logs/ps5-isa-all.txt`:
- **Limits:** `maxComputeWorkGroupInvocations = 128`, `maxComputeSharedMemorySize = 16384` bytes, `maxPerStageDescriptorStorageImages = 4`, `maxPushConstantsSize = 128` bytes.
- **No FP16 / No subgroup arithmetic:** All shaders compile in FP32 (`FFX_HALF = 0`) with deterministic 64-thread LDS (`shared`) tree reductions (`barrier()`).
- **Storage formats:** `R8_UINT` (luma pyramid), `R16G16_SFLOAT` (flow vectors), `R32_UINT` (storage buffer atomics for forward-projected OF vector field) all work natively. `R16G16_SINT` / `R16G16_SNORM` are not storage-capable and are replaced by `R16G16_SFLOAT`.
- **Per-dispatch barrier cost:** `ps5vk` automatically emits `CS_PARTIAL_FLUSH` + L1 cache invalidation (`compute_barrier 1`) after every `vkCmdDispatch`. Minimizing dispatch count (e.g., 3-level 1-dir OF, folding disocclusion inline into `fi_resolve.comp`) is critical on RDNA 2.
- **Hardware `2_10_10_10_UNORM` HDR (format word `50`):**
  - `fsr3_hw_hdr_prepare()` in `native/m3b3/lsfg_hdr.inc` installs hardware format word `50` (`ps5vk_ps5_set_raw_view`) on the 3 input ring views and the `gens` output view (`raw views 4/5 (ready)`, `now fsr3 2_10_10_10`).
  - Eliminates software 4-tap manual `2:10:10:10` bit unpack/pack in `of_luma.comp`, `fi_resolve.comp`, and `mvfg` Pass 7 (`fpc.hud_mask &= ~2u`), unlocking single-instruction hardware bilinear `textureLod` and `imageStore`.
- **RDNA 2 ISA audit (`/data/ps5-fg/logs/ps5-isa-all.txt`):**
  - All `fsr3` passes compile on `libpsbc` as `wave32` with **zero VGPR spills** (`rsrc2` bit 0 = 0, `rsrc1` ≤ 64 VGPRs).
  - Compiling `fi_resolve.comp` twice (`-DHW_HDR=1` vs `-DHW_HDR=0`) strips all software HDR dead code from the hot 4K pass: `fi_resolve.comp` ISA is **8,892 bytes** vs `mvfg.comp`'s **25,056 bytes**.

---

## 4. Implemented Module Layout & Memory Footprint

### New files (`native/m3b3/fsr3/`)
| File | Pass(es) | Purpose |
|---|---|---|
| `README.md` | — | Upstream `FidelityFX-SDK` commit & MIT attribution |
| `of_luma.comp` | 0 | 480×270 `R8_UINT` perceptual luma (2 HW bilinear `textureLod` taps on SDR / HW `2_10_10_10_UNORM`; SW HDR fallback) |
| `of_downsample.comp` | 1 | 2×2 box downsample `R8_UINT → R8_UINT` (`240×135`, `120×68`) |
| `of_scd.comp` / `of_scd_finalize.comp` | 2, 3 | 3×3 64-bin histogram + symmetric KL divergence SCD (LDS reductions; Phase 1 fallback) |
| `of_search.comp` | 4 | 1 OF block per 64-thread WG evaluating 64 `±4` candidates directly from LDS (`1,792 B` LDS, no `qsad4` emulation), zero-motion preference + L0 parabolic subpixel refinement into `R16G16_SFLOAT` |
| `of_filter.comp` | 5 | 3×3 L2 geometric vector median filter |
| `of_scale.comp` | 6 | `ScaleOpticalFlowAdvanced` (`4×4×4` = 64-thread WG, `1,024 B` LDS) |
| `of_warp.comp` | 7 | Phase 1 standalone RGB-only bidirectional warp fallback (`* 8.0` for 480×270) |
| `fi_of_clear.comp` / `fi_of_scatter.comp` / `fi_of_resolve.comp` | 8, 9, 10 | Phase 2 dual-frame forward-projected `OpticalFlowVectorField` (`60×34` × 2 gens, 3×3 directional coherence + priority `atomicMax`) |
| `fi_mv_prep.comp` / `fi_mv_scatter_keys.comp` / `fi_mv_scatter_write.comp` | 11, 12, 13 | Phase 2 `1280×720` hardware-tiled `RGBA16F` dual-depth (`z_near`, `z_far` in `log2` nearness) + dynamic `(rw, rh)` nearest-occluder MV snapshot, strict `NaN`/`Inf`/`>400` 3-slot aliased-MV detector (`tags.tag[9..11]`), & scatter |
| `fi_mv_down4.comp` | 14 | 4-level LDS Single-Pass Pyramid Downsampler (`8×8` WG, `1,344 B` LDS; collapses 16 pyramid-down dispatches into 4) |
| `fi_resolve.comp` | 15 (`HW_HDR=1`), 16 (`HW_HDR=0`) | Phase 2 single-pass 4K resolve: 100% hardware-tiled 2D reads (zero linear SSBO gathers), single-slot `mvCorruptCur` passthrough + `mvCorruptPrv` velocity guard, PQ-calibrated 10-bit HDR HUD thresholds, Frame A & Frame B dual-depth visibility, pole/branch preservation over uniform sky, foliage sky-gap de-dilation, 2D X+Y HUD/horizon separation, silhouette-safe OF fusion, and continuous-surface shadow anti-flicker |
| `gen_fsr3_spv_h.sh` | — | Compiles all 17 passes with `glslangValidator -V --target-env vulkan1.1` → `spirv-opt -Os --strip-debug` → `spirv-val --target-env vulkan1.1` → `native/m3b3/fsr3_spv.h` + `FSR3_SRC_HASH` |

*(Note: `fi_disocclusion.comp` was initially prototyped as a separate 1440p pass and later folded inline into `fi_resolve.comp` to remove a dispatch barrier and eliminate bilinear border bleed.)*

### Modified files in `ps5-mvfg`
- `native/m3b3/fsr3.inc` — Vulkan pipelines (built lazily on first selection via `fsr3_defer`), descriptors, 3-level 1-dir OF (`480×270 → 120×68`), live `/data/ps5-fg/switches/fsr3` and `/data/ps5-fg/switches/fsr3-noof` toggles, dynamic `mv_render_dims` forwarding, `hud_mask` bit 5 (`PQ HDR`), `FG_HUD_GROUPS` parallel pass 7 dispatch, and `fsr3_record()`.
- `native/m3b3/mvview.inc` — captures raw AGC descriptors + fallback upscaler live scale (`[b+0x90/+0x94]`) and provides `mv_render_dims()` so `FSR3` and `MOTION` adapt automatically to reduced internal render resolutions (including custom 1080p XML patches).
- `native/m3b3/post_rcas.inc` & `native/m3b3/post_rcas.comp` — HUD-safe FidelityFX RCAS + color/contrast post pass (built lazily on first use, `~64 MiB` total by reusing `g_post_real[t]` as generated-frame scratch).
- `native/one/patches.inc` — launch-time 4-tier internal render-resolution profile patcher (`QUALITY 1440P` / `BALANCED 1260P` / `FAST 1188P` / `PERF 1116P`) patching `TAA2U::Update` (`0x62eadc0`, 18 B) and `PSSR::GetRenderDimensions` (`0x62e6bc5`, 11 B) with original-byte verification (GPL-3.0 credit to `HSgod/ps5-fpsunlocker-gta6` and `Lilpez/LPZ-Framegen`).
- `native/m3b3/setup.sh` — `G6_FSR3` build flag (enabled by default when `G6_MVFG=1`; `G6_FSR3=0` omits it), `FSR3_SRC_HASH` staleness check, stages `fsr3.inc` and `fsr3_spv.h`.
- `native/m3b3/check_spv_headers.sh` — verifies `mvfg_spv.h`, `mvview_spv.h`, `fsr3_spv.h`, and `post_spv.h` match their `.comp` sources in CI.
- `native/m3b3/lsfg_test.cpp` — defers `fsr3` and `post_rcas` until first use (`fsr3_defer`, `post_rcas_defer`) and places `menu_alloc_vma` ahead of both.
- `native/m3b3/loop_label_inline.inc` — includes `fsr3.inc` before `lsfg_hdr.inc`, calls `fsr3_poll()`, logs `fsr3:` + live `mv_corrupt` telemetry, dispatches `fsr3_record()` when active (`SW_MAX = 96`), and drains stuck `pending >= 2` display backlogs on 60 Hz (`g_gens == 1`) after 2 consecutive flips so `take_buffer()` stops riding `guard_waits`.
- `native/m3b3/lsfg_hdr.inc` — adds `fsr3_hw_hdr_prepare()` installing hardware `2_10_10_10_UNORM` (format word 50) when `g_fsr3_on` is active.
- `native/m3b3/mvfg.inc` & `native/m3b3/mvfg.comp` — keeps `MOTION` active unless `fsr3_active`; exposes CPU-mapped `g_fg_tags_mapped` for zero-cost `mv_corrupt` logging; `PASS 0` dynamic `(rw, rh)` resampling + strict `NaN`/`Inf`/`>400` 3-slot aliased-MV detector (`tags.tag[9..11]`); `PASS 6` single-slot `mvCorrupt` check; `PASS 7` parallel 128-group voting (`FG_HUD_GROUPS`), ST.2084 PQ→SDR `hud_rgb()` across **both** `half_ 0` (`rim_px`/`step_in`/`moving_px`/`compass_in`) and `half_ 1` (bars/money/popup/phone/notif), `40 / 16` + 12-block hold for `BOX_PHONE`, and center-screen motion gating on `HUD_HOLD`.
- `native/m3b3/antilag.inc` — Anti-Lag 2 / Reflex-style zero-jitter analytical pre-input pacer (`/data/ps5-fg/switches/antilag`, toggled live via **Tuning > Anti-Lag**).
- `native/m3b3/menu_draw.h` & `native/m3b3/menu.inc` — extends **Generator** to `MOTION` / `LSFG` / `FSR3`, adds **Anti-Lag** (`OFF` / `ON`, live) on the **Tuning** page (preset key `antilag=on|off`), and adds the 4-tier **Render resolution** row on the Game patches page (`QUALITY 1440P`, `BALANCED 1260P`, `FAST 1188P`, `PERF 1116P`) plus **Sharpness (RCAS)** and **Color & contrast**.

### Actual Base PS5 Memory Footprint
By sharing `mvfg`'s `g_fg_lvl[h][1..9]`, `g_fg_keys`, and `g_fg_tags` while adding a 3-slot `1280×720` hardware-tiled `RGBA16F` dual-depth ring (`~22 MiB`) and running 3-level 1-dir Optical Flow at `480×270 → 120×68` (`~2 MiB`), `fsr3` adds only **~24 MiB total extra VRAM** (vs the 140–180 MiB original estimate), leaving >500 MiB headroom inside Base PS5's ~914 MiB budget (`SF_POOL_BYTES=0`).

---

## 5. Build Environment & Toolchain Findings (Phase 0)

1. **Docker container (`ps5-mvfg-build:ubuntu24`):** Ubuntu 24.04 with `clang-18`, `lld-18`, `llvm-18`, `glslang-tools` (15.1.0), `spirv-tools`, `zlib1g-dev`, `python3`, `curl`, `unzip`, `git`.
2. **`Swordpdf/PS5SX2` line endings:** Cloned into `toolchain/PS5SX2` (gitignored, auto-detected by `toolchain/env.sh`). On Windows with `core.autocrlf=true`, `toolchain/PS5SX2/ps5/proto/native/tooling/*` and `ehframe.ld` must be normalized to LF.
3. **Clang 18 visibility note on AGC stubs (Ubuntu 24.04):** When building with stock `clang-18`, `--target=x86_64-sie-ps5` emits `__attribute__((visibility("default")))` as `GLOBAL HIDDEN`, producing empty `.dynsym` in `libSceAgc.so` and `libSceAgcDriver.so` (`ld.lld: error: undefined symbol: sceAgcInit`). Compiling those two link-only stub `.so` files with `--target=x86_64-unknown-freebsd -fPIC -fvisibility=default` restores all `GLOBAL DEFAULT` dynsyms.
4. **FidelityFX-SDK v2.x layout:** Upstream shaders moved from `sdk/include/FidelityFX/gpu/...` to `Kits/FidelityFX/framegeneration/fsr3/include/gpu/{opticalflow,frameinterpolation}`.
5. **Phase 0 verification:** Unmodified baseline `auto-baseps5-custom.elf` matched official `v0.5` on Base PS5 `13.42` (`module loader returned 0`, `flips=3721`, `gen=3699`, `build_fails 0`, `marker_timeouts 0`).

---

## 6. Live Base PS5 `13.42` Benchmarks (`PPSA38500`, 10-bit HDR, 60 Hz 2×)

Measured on Base PS5 `13.42` via `/data/ps5-fg/logs/ps5-lsfg-run.txt`:

| Generator / Configuration | Scene | Real FPS | Frame Limiter / Headroom | `marker_wait` | `avg_words` | Build / Timeout Errors |
|---|---|---|---|---|---|---|
| **LSFG 3.1 (`lsfg-hdr`)** | Gameplay | `29.4 fps` | — | `21.2 ms` | `6719` | `0 / 0` |
| **`MOTION` (`mvfg`)** | On foot | `29.99 fps` (locked) | `limited 100%`, `17.15 ms` idle | `0.35 ms` | `1806` | `0 / 0` |
| **FSR3 Phase 1 (1080p 2-dir `qsad4` + `still_edge`)** | Gameplay | `27.5 fps` | GPU-bound (~26 ms) | — | — | `0 / 0` |
| **FSR3 Phase 2 (`ef043f42`, HW `2_10_10_10`, OF ON)** | On foot / light (1,440 frames) | ~`30 fps` | **`limited 87.4%`**, `10.0 ms` idle | `14.1 ms` | — | `0 / 0` |
| **FSR3 Phase 2 (`ef043f42`, HW `2_10_10_10`, OF ON)** | Heavy city driving (1,441 frames) | `27.5 fps` | Game GPU-heavy | `24.5 ms` | — | `0 / 0` |
| **FSR3 Phase 2 (`ef043f42`, HW `2_10_10_10`, OF OFF via `/data/ps5-fg/switches/fsr3-noof`)** | Heavy city driving (840 frames) | `27.9 fps` | Game GPU-heavy | `25.7 ms` | — | `0 / 0` |
| **FSR3 Phase 2 (`c4d836d2`, HW `2_10_10_10`, OF ON + shadow fix)** | Mixed driving & running (4,650 frames / ~2.8 min) | `27.6 fps` (`9329` vo_flips) | `limited 26.4%` (`15.8 ms` idle when limited) | `22.2 ms` | `2453` | `0 / 0` |

**2026-12-01 generator A/B, Phase 2 v4, city driving, 13.42 HDR 30 → 60** (one-second samples of `/data/ps5-fg/logs/ps5-lsfg-run.txt` and PS5Upload's displayed-fps counter; ~90 s each on different roads, so differences of about 1 fps are within the noise):

| Generator | Real fps | Shown fps (lowest 1-s sample) | GPU wait per real frame | At the 30 fps cap |
|---|---|---|---|---|
| FSR3, OF on | `27.3` | `54.6` (`50.7`) | `27.1 ms` | `3%` |
| FSR3, OF off (`/data/ps5-fg/switches/fsr3-noof`) | `27.8` | `55.5` (`50.4`) | `25.2 ms` | `8%` |
| MOTION (`mvfg`) | `27.0` | `54.1` (`49.9`) | `26.7 ms` | `10%` |
| LSFG (`lsfg-hdr`) | `28.5` | `57.0` (`52.6`) | `24.1 ms` | `20%` |

### Performance Takeaways
- **Optical Flow cost is negligible (~0.4–0.5 ms):** Live A/B toggling `/data/ps5-fg/switches/fsr3-noof` during heavy city driving showed only a `0.4 fps` difference (`27.5` vs `27.9 fps`), confirming the 3-level 1-dir `480×270` LDS-parallel Optical Flow pipeline is essentially free on RDNA 2.
- **Driving is game-bound on base PS5:** all three generators land within ~1.5 real fps of each other while driving; the game itself renders ~27 fps in the city, so shown fps sits in the low-to-mid 50s whichever generator runs. Shader work in FSR3 cannot reach a locked 60 there.
- **Zero stability regressions:** Every FSR3 build ran with `build_fails 0`, `marker_timeouts 0`, `guard_timeouts 0`, and `raw views 4/5 (ready)` (`now fsr3 2_10_10_10`).

---

## 7. Visual Quality Findings & Iterative Fixes

| Iteration | Issue Observed on PS5 | Root Cause | Fix Applied |
|---|---|---|---|
| **Phase 1 (RGB-only OF)** | Heavy ghosting (worse than LSFG) + `27.5 fps` GPU bottleneck | Emulating `msad4`/`qsad4` in scalar GLSL at 1080p×2 dirs overloaded ALU; coarse `120×68` block-SAD flow without game MVs/depth smears foreground+background edges. | Dropped `qsad4` for 1-block/WG `±4` parallel LDS search at `480×270` (1-dir); moved to **Phase 2** fusing `mvview`'s `2560×1440` game MVs + reversed-Z depth with forward-projected OF. |
| **Phase 2 v1** | Ghosting improved, still noticeable on silhouettes and HUD | Separate `fi_disocclusion` pass read with bilinear `> 0.5` bled disocclusion borders; approximate HUD box coordinates didn't match `PPSA38500`. | Folded disocclusion inline into `fi_resolve.comp` with exact Frame A depth + 4-neighbor halo rejection; matched exact `mvfg.comp` Pass 7 HUD box coordinates (`BOX_MONEY`, `BOX_BARS`, `BOX_POPUP`, `on_minimap`, `on_compass`). |
| **Phase 2 v2** | Much less ghosting overall (better quality than LSFG), but car body ghosted while driving fast + lower FPS & input lag | `dilCurr` depth check (`zB <= zP * 0.95`) falsely rejected slanted car hoods/bumpers (`3–6 m`); coarse `64×64` road OF bled onto glossy car paint reflections; SW `2:10:10:10` unpack cost extra GPU time. | Switched Frame B visibility to exact `!hole && inB`; **depth-gated Optical Flow** (`zP > 10 m` + matching depth at both OF endpoints + strict `ofDiff < 14 && ofDiff < dw * 0.35`); enabled PS5 **hardware `2_10_10_10_UNORM` (format 50)** + dual-compiled `HW_HDR=1` resolve shader. |
| **Phase 2 v3 (`ef043f42`)** | Car body ghosting fixed, fast-turn ghosting small/manageable, low input lag — **but shadows under/behind the car flickered heavily at 30 Hz when driving** | On the road under/behind the car (`zP ≈ 3–10 m`), the car's dark shadow stays stationary on screen (`du` small) while road `mGame` is huge (`80–200 px/frame`). `qA` hit the car (`visA = false`) and `qB` landed on **bright sunlit road**, so `!visA && visB` and `!visA && !visB` output bright `cB` inside the black shadow; on the shadow edge (`visA && visB`), HDR PQ shadow contrast (`dw ≈ 20–44`) fell below the old `dw > 44` check. | **`c4d836d2` (`fi_resolve.comp`):** Added continuous-surface shadow check (`same_surface_at_o`: `zA0 ≈ zP ≈ zB0`) on single-frame/disoccluded branches to hold `mix(pxA0, pxB0, t)` instead of flashing sunlit road (genuine camera-pan disocclusions have `zA0 ≠ zP` and stay untouched); lowered `visA && visB` stationary-shadow check to `dw > 18` with `du < 0.40 * dw`, preferring the warped sample matching `u0`; tightened anti-double-image threshold from `36` to `32`. |
| **Phase 2 v4 (120 Hz Pacing & Tree/Pole/Horizon Fix)** | Worse 40→120 Hz pacing/perf vs LSFG + ghosting/strobing on trees, poles, and horizon | 58 serialized dispatches (`CS_PARTIAL_FLUSH` + `GLV_INV\|GL1_INV` after each), 29.5M 1440p atomics, 9–13 uncoalesced linear SSBO gathers/px in 4K resolve, and `fsr3_record` returning `true` (flashing stale `frameA`) on `first` frames; `du < 3 && m2 > 4` + ungated `du < 0.40*dw` erased moving poles/branches over sky; 1D `still_edge` fired on horizons; `visB` lacked depth verification on foliage cutouts. | Moved to `1280×720` hardware-tiled dual-depth (`z_near, z_far`) + 4-level LDS SPD + selective barrier batching (58 → 14 GPU barriers, 4× fewer atomics, 0 linear SSBO gathers, back-to-back cache-hot 4K resolves; `/data/ps5-fg/switches/fsr3-allbarriers` A/B); returned `false` cleanly on `first`/`!mv_snapshot`; removed moving-pole erasure, added `sameSurfO` gating, dual-depth `visA`/`visB` + foliage splat de-dilation, 2D X+Y `still_edge_2d`, sky-cliff (`>150 m`) compatibility, smooth `[20..44]` blend ramp, and silhouette-safe OF gating. |
| **Phase 2 v5 (`v0.5-fsr3-fix2`, HUD + car-rear, 2026-12-01)** | Ghosting on the phone notification (bottom right), the mid-right notifications ("Engine damaged"), the health bar, the money / wanted stars / weapon HUD, and a copy of the player car's plate and bumper on the road while driving | No box for the phone and mid-right notifications; the thin health bar never reached pass 7's 6 / 3 votes (4..11 / 1..2), and a damage flash removed every still edge; the money box predates the wanted stars and the `$0` line; any sample landing anywhere in a box was rejected, freezing scenery behind the HUD; at the bottom rows (screen-exit holes) `qA` lands on the screen-stationary bumper and the last-resort branch re-accepted it (the velocity check only ran when the depth test had already passed). | New `BOX_PHONE` and `BOX_NOTIF` with offline-checked votes; per-element thresholds (bars 4 / 1) and a tint-tolerant vote; a 60-block hold so an element stays up through a flash; votes packed one slot per element (`tags.tag[4 + e]`, hold counters in `tags.tag[15]`); `BOX_MONEY` widened to `3330..3840 x 40..345`; samples rejected only on still HUD pixels (whole box for the frosted phone panel) and in-box pixels held only when still *and* unexplained by the world's motion; velocity check run independently of the depth test and never overridden; `/data/ps5-fg/switches/fsr3-dbg` branch tint; the frame capture no longer tears. |
| **Phase 2 v6 (`V0.6 TEST 4` + Profiles + HUD & Aliased-MV Fixes, 2026-12-01)** | Base PS5 GPU-bound at 1440p (~27 real FPS); 1080p render XMLs broke MV alignment; weapon-wheel/menu speckles at reduced resolution (`y = 0..1788`); `post_rcas` OOM (~96 MiB) on Base PS5; HDR bars/money HUD ghosting; SDR bottom-right `BOX_PHONE` frozen "square" with no phone message | Game rendering 1440p exceeded Base PS5 GPU budget; shaders hardcoded `2560×1440` (`S_4K = 1.5`); at `2112×1188`, the weapon-wheel `1920×1080` (`8.3 MB`) blur pass aliased `motion_tex` (`0xfbaf630000`, `10.0 MB` transient heap) producing corrupted FP16 MVs; `post_rcas` allocated a separate 32 MiB GPU scratch image; PQ HDR squeezed 40-unit SDR HUD contrast to ~12–18 units so pass 7 votes rarely fired; `BOX_PHONE` (3,510 pts) used `6 / 3` + 60-block hold and latched on stationary scenery. | Added 4-tier internal render-resolution profiles (`QUALITY 1440P` / `BALANCED 1296P` / `FAST 1188P` / `PERF 1080P`, patching `TAA2U` `0x62eadc0` + `PSSR` `0x62e6bc5`, mod-4 safe, keeping 4K display buffers); dynamic `(rw, rh)` decoding in `mvview.inc` + `fi_mv_prep.comp` + `mvfg.comp`; race-free 3-slot whole-frame aliased-MV detector (`tags.tag[9..11]`) falling back to clean passthrough on both `FSR3` and `MOTION`; shrunk `post_rcas` from ~96 MiB → ~64 MiB by reusing `g_post_real[t]` as scratch; added ST.2084 PQ→SDR normalization in pass 7 `half_ 1` (`hud_mask` bit 5); raised `BOX_PHONE` to `40 / 16` + 12-block hold and gated `HUD_HOLD` latching on 24-point center-screen motion; pulled upstream `V0.6 TEST 4` (`bdbf462`, parallel 128-group pass 7). |
| **Phase 2 v6.1 (`e7bb6962` / `18575b1e`, False-Corrupt + Full HDR HUD + 60 Hz Pacing Drain, 2026-12-01)** | Unexpected 60→30 drops during normal gameplay/hits across profiles; sluggish feel on `PERF 1080P` (`guard_waits = 3,498 / 6,480`, 54%); ghosting/doubling on bars, money, and minimap in 10-bit HDR | Live 1188p MV capture (`ps5-mv-02-8007.bin`) proved the `> 35 px` adjacent-pixel heuristic falsely fired on character limbs at the same depth (`2.6 m`), triggering `mvCorrupt` on clean frames, and checking `slot(seq - 1)` doubled every real hit into 2 frames; after closing the menu at 60 Hz (`g_gens == 1`), `bp_waits` (`limit = 2`) left VideoOut permanently at `pending = 2..3` (`+16.7 ms` latency + `guard_waits`); Pass 7 `half_ 0` (`rim_px`/`step_in`/`moving_px`/`compass_in`) still read raw PQ instead of `hud_rgb()`, and `fi_resolve.comp` HUD hold thresholds (`unexplained > 24`, `dw > 36`) were unscaled for PQ HDR (~70–100 SDR units). | Removed the `> 35 px` adjacent-pixel heuristic in `fi_mv_prep.comp` & `mvfg.comp` (strict `NaN`/`Inf`/`>400` + invalid depth only: `mv_corrupt` dropped `1,617 → 0` in normal gameplay while still catching genuine weapon-wheel/hit aliasing); switched `fi_resolve.comp` & `mvfg.comp` to single-slot `mvCorruptCur` passthrough (`mvCorruptPrv` only guards `dmPrev.xy` velocity checks); added live `mv_corrupt` logging in `/data/ps5-fg/logs/ps5-lsfg-run.txt`; applied `hud_rgb()` to `rim_px`/`step_in`/`moving_px`/`compass_in` in `mvfg.comp` and PQ-calibrated `fi_resolve.comp` `is_10bit()` HUD thresholds (`srcStill = 6.0`, `dstStill = 2.5`, `unexpDiff = 10.0`, `unexpDw = 16.0`, `mapFringe = 16.0`, `still_edge_2d = 24.0`); added 2-frame `p >= 2` queue drain in `loop_label_inline.inc` (`guard_waits` dropped `3,498 → 0` post-boot on `PERF 1080P`). |

---

## 8. Render Resolution Profiles & Runtime Controls

### 4-Tier Render Resolution Profiles (keeps 4K display buffers & HUD)
| Profile | Switch (`/data/ps5-fg/switches/profile-*`) | Internal Scale / Resolution |
|---|---|---|
| **QUALITY 1440P** | *(none — stock)* | `67%` (`2560×1440`) |
| **BALANCED 1260P** | `profile-balanced` | `58%` (`2240×1260`, `35/60`) |
| **FAST 1188P** | `profile-fast` | `55%` (`2112×1188`, `0.55f`) |
| **PERF 1116P** | `profile-perf` | `51.7%` (`1984×1116`, `31/60`) |

- **Why not 1080p:** at exactly `1920×1080` the game places its 1080p HUD render target on the freed `motion_tex` memory (the same 8.3 MB) every frame the HUD is up. 2026-12-02 MV captures on base PS5: HUD off 0 % bad, HUD on 23–25 % garbage over the whole frame, `mv_corrupt` on 76 % of FSR3 frames (the same with the `1080p (ZiZc3)` XML patch, so not our PSSR site). At `1984×1116` (the next mod-4 step, `31/60`): 0 % bad with the HUD on, `mv_corrupt` 10 / 2,492 (weapon wheel / hits). Test sizes: `/data/ps5-fg/switches/profile-s<NN>` renders at `NN/60` of 4K (27..40), ahead of the menu row.
- **What counts as an overwritten motion-vector texture** (`fi_mv_prep.comp`, `mvfg.comp` pass 0): only NaN / Inf or more than `4000` render px. 1116p captures riding a motorbike showed the road legitimately moving `400–700` px a frame, and the game writes exactly `(-10000, -10000)` in its cinematic letterbox bars; the old `> 400 px` rule dropped those frames to the real ones. On every capture so far the new rule gives `0` on real frames and `25k–51k` samples on the 1080p HUD-overwritten ones (threshold `64`).

- Since the v0.7 compact menu, this is the **Render resolution** row on the **Game patches** page. It only writes the `profile-*` switch (it no longer sets Generator / Sharpness — those belong to the v0.7 presets, which never touch game patches); the internal render scale applies on the **next game launch** via `native/one/patches.inc` (all `<= 67%` and mod-4 aligned, so zero transient-heap expansion is needed). The measurements below used `FSR3` with the sharpness noted.
- Base PS5 live verification (`13.42` 10-bit HDR, `V0.6 TEST 4` + v6.1, `post_rcas ~64 MiB`):
  - **`FAST 1188P` (`2112×1188`, `RCAS MED`):** `limited = 2,278 / 2,280` (`99.9%` locked, `12.2 ms/frame` spare headroom), **`mv_corrupt = 0 (max 0)`** in normal gameplay (fires strictly on genuine weapon-wheel/hit aliasing), `guard_waits = 0` post-boot.
  - **Old `PERF 1080P` (`1920×1080`, `RCAS HIGH`; replaced by 1116P, see above):** `limited = 1,557 / 1,560` (`99.8%` locked, **`13.7 ms/frame`** spare headroom), `guard_waits = 0` post-boot (`bp_waits = 0`, `pending_now = 0..1`), smooth pacing and clean HDR HUD (`e7bb6962`).

### Hot-Swap, Live Controls & Logs
- **Hot-swap without rebooting PS5:** Close `PPSA38500`, send the updated `auto-*.elf` payload to `<console-ip>:9021` (automatically stops the previous auto-launcher via `/data/ps5-fg/switches/auto-stop`), then relaunch `PPSA38500`.
- **Live runtime controls:**
  - In-game menu (**`L1 + R1 + click touchpad`**): main page **Generator** (`MOTION` / `LSFG` / `FSR3`) and **Sharpness** (`OFF` / `LOW` / `MED` / `HIGH`); **Tuning > Anti-Lag** (`OFF` / `ON`, live pre-input pacer, `/data/ps5-fg/switches/antilag`); **Game patches > Render resolution** (`QUALITY 1440P` / `BALANCED 1260P` / `FAST 1188P` / `PERF 1116P`, next launch).
  - Live Optical Flow A/B toggle: creating `/data/ps5-fg/switches/fsr3-noof` disables OF fusion on the fly without restarting the game.
  - Live debug view: creating `/data/ps5-fg/switches/fsr3-dbg` tints every generated pixel by the `fi_resolve.comp` branch that produced it (green blend, cyan shadow hold, blue OF, yellow ramp / snap, orange / purple one frame, red / dark red neither, magenta / pink / violet held, sky blue HUD; holes striped darker). Combine with `/data/ps5-fg/switches/capture` (3 frames, generated + real) to see which branch made an artifact.
- **Key logs:** `/data/ps5-fg/logs/ps5-fg-loader.txt`, `/data/ps5-fg/logs/ps5-worker.txt`, `/data/ps5-fg/logs/ps5-lsfg-run.txt`, `/data/ps5-fg/logs/ps5-lsfg-dbg.txt`, `/data/ps5-fg/logs/ps5-isa-all.txt`.

---

## 9. Low-Latency Pre-Input Pacing (Anti-Lag 2 Research & `antilag.inc`)

### 9.1 Feasibility: AMD Anti-Lag 2 SDK vs `Korthos-Software/low_latency_layer` vs Native PS5 AGC
Neither existing PC implementation can be linked directly into `ps5-mvfg`, because `PPSA38500` renders natively through PS5 `libSceAgc` / `libSceVideoOut` rather than DX12 or Vulkan (`driver/` only builds the inlined frame-gen compute passes):
- **AMD Anti-Lag 2 SDK (`GPUOpen-LibrariesAndSDKs/AntiLag2-SDK`):** Thin DX11/DX12 header wrappers calling into closed-source Windows Adrenalin driver pacing logic; the pacing algorithm itself is not open-source.
- **`Korthos-Software/low_latency_layer` (MIT, Linux Vulkan implicit layer):** Open-source C++23 implementation of both `VK_AMD_anti_lag` (Anti-Lag 2) and `VK_NV_low_latency2` (NVIDIA Reflex), including `AntiLagDeviceStrategy` (pre-input GPU completion wait) and `DelayController` (alternating probe jitter + EWMA frametime gradient for engines with decoupled simulation and render threads).
- **PS5 native implementation (`native/m3b3/antilag.inc`):** `ps5-mvfg` already hooks both controller input (`scePadReadState` via `menu_pad_hook`) and frame submission + GPU bottom-of-pipe completion (`g_label` in `flip_hook` / `wait_label`), allowing the exact pre-input pacing principle to run natively in the game process with zero Vulkan/driver dependency.

### 9.2 Live Engine Forensics on `PPSA38500` (Base PS5 `13.42`, 30→60 FSR3 HDR)
A temporary read-only latency probe (instrumenting `menu_pad_hook`, `flip_hook`, and `wait_label` across 300 gameplay frames) established the exact threading and latency profile of `PPSA38500`:
- **1:1 per-frame input polling on an 8-thread worker pool:** `scePadReadState` fires **exactly once per real frame** (`299 / 299` frames) across an 8-thread simulation worker pool (`0x880f4d2c0`..`0x880f4f240`), while `flip_hook` always runs on a single dedicated render/flip thread (`0x880f523c0`). It is **not** an async timer thread.
- **Pipelined `Sim(N+1) || Render(N)` (RAGE decoupled pipeline):** Delaying `scePadReadState` by `8–10 ms` shifted `pad` right up to (and across) `flip_entry(N)` without moving `flip_hook(N)`'s cadence or its `limit_us` wait — proving `Sim(N+1)` reads input and simulates frame `N+1` in parallel while the render thread submits frame `N`.
- **Baseline latency waste (`OFF`):**
  - **GPU-bound (~27 fps, `flip_entry_dt = 37.3 ms`):** `pad -> flip_entry` took `13.2 ms` (`p50 13.1 ms`), while `flip_pub -> gpu_done` was `52.0 ms` (`100%` of frames had `gpu_in_flight = 1` at pad read). Every frame finished CPU submission **`13–18 ms` before the previous frame completed on the GPU**, sitting idle in the GPU command ring with stale controller input.
  - **FPS-limited (30 fps locked with headroom / Pro 40→120):** `flip_hook` slept `8–21 ms` in `g_period_ticks` (`limit_us`) *after* `scePadReadState` had already sampled input.
- **Inline-DCB deadlock rule:** Frame `k`'s frame-gen compute chain is inlined into **frame `k+1`'s DCB** inside `flip_hook`. Pre-input pacing may safely read/wait on `*g_label` (game render completion of frame `k`), but must **never** wait on `g_chain_marker` or `g_present_done` (which would deadlock waiting for `k+1` to submit).

### 9.3 Algorithm Iterations & Live Hardware A/B Benchmarks (`192.168.0.194`, 300 frames each)

| Iteration | Strategy | Measured Outcome on Base PS5 `13.42` (30→60 FSR3 HDR) | Key Finding |
|---|---|---|---|
| **v1 (`e205a044`)** | Analytical `max(pred_gpu_done, due_flip) - (cpu_ewma + 2.5 ms)` keyed on `g_flip_seq` | `al_sleep = 8.2 ms` p50 (`9.8 ms` avg); `pad->gpu(same)` **`57.6 → 47.9 ms` (`-9.7 ms`)**; `flip_entry_dt` `35.5 → 33.9 ms` (0% FPS loss); `3 / 398` bubbles | Proved `Sim(N+1) \|\| Render(N)` pipelining; however, keying on `g_flip_seq` skipped 32/299 frames when `pad` woke across `flip_entry(N)`, and measuring `cpu_ewma` *after* sleep created a shrinking-lead feedback loop. |
| **v2 (`c29ae9aa`)** | Port of `Korthos-Software/low_latency_layer` `DelayController` (`+1.2 ms` alternating odd-frame jitter + asymmetric EWMA gradient) with `5 ms` pad debounce | Zero skipped frames (`299/299`); while `al_sleep = 4–6.5 ms`, true `pad(i)->gpu(i+1)` dropped **`101.8 → 88.6 ms` (`-13.2 ms`)**; **then `drain` collapsed to `0 ms`** (`grad_ewma = +0.421` even at `drain = 0`) | **Critical PS5 finding:** A fixed period-2 alternating jitter phase-locks onto VideoOut's natural 2-frame `pend_in` (`1, 2, 1, 2`) beat, generating a false positive frametime gradient even with zero delay. |
| **v3 (`21242492`, shipped)** | **Zero-jitter analytical pre-input pacer:** `5 ms` pad debounce + sleep-invariant `ren_cpu_ewma` (`pad_enter -> flip_entry`) + `max(pred_gpu_done, due_flip)` deadline + `15 ms` min `Sim(N+1)` remain cap + early `*g_label` wakeup + self-tuning anti-bubble margin (`3.0 ms` base, `+1 ms` on bubble up to `+6 ms`) | **`al_sleep = 14.1 ms` p50** (`14.6 ms` over 1,217 sleeps); true `pad(i)->gpu(i+1)` **`95.2 → 83.7 ms` (`-11.5 ms` p50)**, **`108.7 → 88.7 ms` (`-20.0 ms` p95)**, **`111.9 → 91.7 ms` (`-20.2 ms` max)**; `flip_entry_dt` `34.8 → 35.4 ms` p50 (`p95 41.4 → 38.3 ms`, `max 62.8 → 39.8 ms`); only **`4 / 1,217` (`0.33%`)** GPU bubbles | Zero artificial jitter, instant lock, works across both GPU-bound (`1,109` sleeps) and FPS-limited (`108` sleeps) frames, cuts **`-11 to -20 ms`** of true click-to-GPU latency while tightening worst-case frame-time spikes by **`-23 ms`**. |

### 9.4 Final Live A/B Comparison — Anti-Lag v3 (`192.168.0.194`, 300 frames each)

| Metric | Anti-Lag **OFF** | Anti-Lag **ON (v3)** | Delta |
|---|---:|---:|---:|
| **`antilag_sleep` (pre-input)** | `0.0 ms` | **`14.1 ms` p50** (`13.8 ms` avg; `14.6 ms` over 1,217 sleeps) | **`+14.1 ms` fresher input** |
| **`pad(i) -> gpu(i+1)` TRUE (p50 / avg)** | `95.2 ms` / `94.9 ms` | **`83.7 ms` / `83.9 ms`** | **`-11.5 ms` / `-11.0 ms`** |
| **`pad(i) -> gpu(i+1)` TRUE (p95 / max)** | `108.7 ms` / `111.9 ms` | **`88.7 ms` / `91.7 ms`** | **`-20.0 ms` / `-20.2 ms`** |
| **`flip_entry_dt` (p50 / avg)** | `34.8 ms` / `35.1 ms` | **`35.4 ms` / `35.5 ms`** | `+0.6 ms` / `+0.4 ms` (~0.3 fps) |
| **`flip_entry_dt` (p95 / max)** | `41.4 ms` / `62.8 ms` | **`38.3 ms` / `39.8 ms`** | **`-3.1 ms` / `-23.0 ms` smoother** |
| **GPU bubbles / early wakes** | — | **`4 / 1,217` (`0.33%`)** / `3` | Self-tuned `margin = 3.4 ms` |

- **Usage:** Toggle live in the in-game menu under **Tuning > Anti-Lag** (`OFF` / `ON`), via `/data/ps5-fg/switches/antilag`, or in custom presets (`antilag=on`). Telemetry prints on the `antilag:` line of `/data/ps5-fg/logs/ps5-lsfg-run.txt`. Automatically pauses while the in-game menu is open or frame generation is stopped.

---

## 10. Generated-Frame Quality on Base PS5: Measurements, Fixes Tried, and the PC Replay (2026-12-03)

Goal: bring FSR3's generated frame up to LSFG's look on base PS5 (`PPSA38500`, 1440p render, 10-bit HDR, 30→60).
Method: capture real/generated/real frames from the console while driving and measure them offline, never guess.

### 10.1 What was measured

| Question | Capture | Result |
|---|---|---|
| Are the game's motion vectors right? | Calibration capture (motion + depth at render size, final frames), fast driving, `fetch_calib.py` | **Exact.** Pairing H1 (the vectors recorded with frame k belong to frame k+1), signs +1/+1, scale exactly 1.5 (3840 / 2560), jitter irrelevant. Block residual after the warp: median 0 px at every speed. Drift is not in the game's vectors. |
| Is moving content at the midpoint? | Frame capture (real, gen, real), block matching G against A and B | **Yes:** 83 % of moving blocks within 2 px of the midpoint, no lag or lead. The defects are local. |
| Which branch draws what? | Tinted capture (`/data/ps5-fg/switches/fsr3-dbg`), per-pixel classification | Calm city driving: A+B blend 73 % (89 % away from the edges), ramp 4 %, shadow hold 1.4 %, OF fusion only 0.4 %. Fast driving: A+B 65 %, A only 16 % (the screen edges), shadow hold 7 %. |

### 10.2 Where the generated frame breaks

Almost every visible defect sits in three places.

1. **The screen-exit bands.** When driving forward, content leaves the screen at the bottom, left, right and top. In
   the generated frame, about 220 px of each edge is content that only frame A still shows. There is no B pixel to
   scatter there, so these are holes. Each rule there had its own failure:
   - The `|mv| > 600 px` early-out snapped two bottom wedges to the unwarped B frame. That made the horizontal seam
     at 4K row ~1932.
   - Warping the band with A's own vectors (the frame before's motion) made a straight line along the band's inner
     edge, because at speed those differ from the scattered field next to it.
   - The band's A sample can land on the player's car, which is where the road was one frame earlier. That pastes a
     copy of the car's rear, plate and diffuser onto the road below it.
2. **The player's car and its shadow.**
   - Road just below the car in frame B is scattered ~270 px up onto the car, and wins there. It is nearer than the
     bumper in B; at time t it is farther, behind the bumper. The bumper and plate pick up road spots and a second
     plate.
   - The car's shadow moves with the car, but its pixels carry the road's vectors: either it judders at 30 Hz (held)
     or it breaks into blotches (warped).
3. **Screen-fixed overlays that the UI masks do not cover:** the red damage vignette and subtitles. They are warped
   with the world. The vignette shows as a lighter rectangle in the bottom corners, the edge band's content coming
   from further in, where the red is weaker. Subtitles show up two or three times.

### 10.3 What was tried (`fi_resolve.comp` bit 18 `fill_fix()`: on by default since V0.10 TEST 3, `/data/ps5-fg/switches/fsr3-nofillfix` turns it off live; it was `/data/ps5-fg/switches/fsr3-fillfix`, off by default, before)

| Build | Change | Result on the console |
|---|---|---|
| CAL4 | Holes take A's own vectors, solved by fixed-point iteration (`q = c + t·mA(q)`, 3 steps). A sample whose own vector disagrees with the one used is thrown out (A: `0.35·|m| + 8`, B: `0.25·|m| + 6`). | No visible change |
| CAL5 | `|mv|` snap cap 600 → 1600 px | Wedges gone, seam stayed |
| CAL6 | Exit band (hole, and B's sample for `dmB0` off-screen): the vector of the nearest scattered texel inward along B's vector. The bottom hold was off in the band. | Worse: bigger car copy below the car |
| CAL7 | The velocity rejection also in the exit band | Car copy gone (straight driving) |
| CAL8 | Exit band: rejected also when a 720p neighbour (±2 texels) is the car's, whatever the depth test said | Diffuser streaks gone |
| CAL9 | "Still in A and B at o": `du` small, both frames' own vectors ≪ the scattered one, same depth → o keeps its place | **Worked:** car bumper and plate clean |
| CAL10 | Bottom shadow hold back on in the band | Shadow whole again |
| CAL11 | Exit band: broad colour from o (A's 3×3 means 64 px apart), detail from the warp, capped ±14 | **Failed:** red blotches. Removed in CAL12 |
| (earlier) | `/data/ps5-fg/switches/fsr3-shadowmove` (bit 17): warp the ground under a shadow and re-apply the shadow by local means | Rejected: fires on smoke, particles and grass |

Still open with CAL12/13:

- the car copy in turns (the car moves on screen, so the velocity test passes)
- the right-edge guardrail broken into blocks (neighbouring rows take different band vectors)
- the vignette rectangle
- subtitles
- white speckle halos on foliage edges

**Lesson:** one-off captures of different scenes cannot A/B a change. Each fix met a new case in the next capture,
and two fixes made things worse on the console. Hence the replay.

### 10.4 The PC replay (`native/tools/replay/`)

- A replay capture (`/data/ps5-fg/switches/replay`, build CAL13+) saves two consecutive real frames with their exact motion,
  depth and final frames.
- `replay.py run` runs `fi_mv_prep` ×2, the scatter passes and `fi_resolve` on them, on lavapipe in Docker. That
  takes about 5 s per pass set, from the live shader sources.
- Optical flow and the HUD are left out.
- Bit 19 (replay only) writes exact branch IDs in place of the tint.

Workflow and details are in [`native/tools/replay/README.md`](../native/tools/replay/README.md). Build a library of
scenes once, then iterate on `fi_resolve.comp` against all of them and only send clean builds to the console.
