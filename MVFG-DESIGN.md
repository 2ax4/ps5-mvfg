# Motion-vector frame generation for a PS5 game (design, 2026-11-28)

Status: **phases 0–3 done. It runs on the console** (`m3b3c-120fg.elf`, HANDOFF item 51):
- 40 real + 80 generated = ~120 frames per second;
- cheaper on the GPU than LSFG;
- the owner says "aura gone, looks good", and LSFG is "worse" in a direct A/B.

Phase 4 (polish across scenes) is next. Evidence for every fact below is in HANDOFF-CLAUDE.md, items 42–51.

## 1. Why

The 40→120 mode works (item 42: ~119 unique frames/s), but turning the camera leaves an aura around the
character. The frame captures (item 42) and the quality-shader test (item 43) show this is LSFG's own limit, not
our pipeline:

- LSFG only sees finished pictures. It has to *estimate* how every pixel moved.
- Turning the camera at a 40 fps base, **the background moves 130–145 px per frame while the character moves
  12–19 px** (measured from the game's motion vectors, item 45). That's a 140-pixel jump right next to a figure
  that barely moves.
- Where the character's edge uncovers background, neither neighbouring frame has that background in the same
  place. LSFG can't tell which pixels are in front, so it blends both frames and the edge comes out as a
  translucent double.

The game itself knows the answer. It renders a **motion vector** for every pixel (how far it moved since the last
frame) and a **depth** for every pixel (how far from the camera it is). It hands both to its upscaler every
frame, and we can now read them (item 45). With them, a frame generator knows:

- where each pixel goes;
- which object is in front;
- which of the two real frames shows the uncovered background, so it takes it from that one frame instead of
  blending a ghost.

That is how FSR 3 and DLSS frame generation avoid the aura.

## 2. What we have (all verified on the console)

| Input | Where | Format / size | Status |
|---|---|---|---|
| Final frame (with HUD) | the game's display buffer at its flip | 3840×2176 RGBA8, 64KB_R_X tiled | already copied into our 3-frame ring every frame (the LSFG pipeline) |
| Motion vectors | fallback upscaler input +0x28, `0xfba4150000` | 2560×1440 RG16F, DCC-compressed | read on the GPU through the game's descriptor (item 45) |
| Depth | upscaler input +0x08, `0x105ef60000` | 2560×1440 F32, HTILE, reversed-Z (sky = 0) | same |
| Pre-upscale colour (no HUD) | upscaler input +0x00, `0x105c660000` | 2560×1440 RGBA16F, HDR, pre-tonemap | same |
| Camera values | upscaler input description (floats) | +0x38 frame time ms, +0x40 near 0.05, +0x44 far 10000; +0x48 (0.57 / 1.17: FOV?), +0x50/+0x54 vary per frame (jitter?), byte +0x3d (reset?) | captured; meanings to confirm |

Infrastructure we keep unchanged:

- **The hook:** m2inj (6 display buffers), the in-process module, the SetFlip hook.
- **The inline chain:** our GPU work runs inside the game's own command buffer at the next flip.
- **Presentation:** the 3-frame ring, the present thread, pacing at 120 Hz with 2 generated per real frame, and
  the live switches.
- **Reading the game's buffers:** `ps5vk_gta6_set_raw_view` (driver a944e7ad) plus the upscaler hook
  (mvview.inc).

**Only one thing gets replaced: what the chain computes.** It's `g_backend->Record(...)` (LSFG) today and would be
`mvfg_record(...)`. LSFG stays as a live fallback for A/B.

### Measured convention (phase 1, HANDOFF item 48)

- **Formula:** `F_k(p) = F_{k−1}(p + 1.5 · m_k(p / 1.5))`.
  - The vectors point from the current position to the previous one.
  - They're in render pixels (2560×1440); ×1.5 gives 4K pixels.
  - x and y signs are both +.
- **No jitter to remove.** The floats at +0x50/+0x54 are not jitter.
- **Depth:** metres = 0.05 / d (reversed-Z, infinite far plane).
- **Timing:** the chain built for frame k (which runs at frame k+1's flip) sees **frame k+1's** vectors, as
  section 3 says.
  - Phase 1's first capture seemed to show frame k's own. That turned out to be a bug: every block ran with the
    next block's descriptor tables (HANDOFF item 50, fixed with a command-buffer ring).
  - The re-capture with the fix (item 50) shows k+1's.

## 3. The timing rule this design depends on

Our chain for real frame *k* (the generated frames between *k−1* and *k*) runs inside frame **k+1**'s command
buffer, at its flip. By then the game has rendered frame k+1, so its motion and depth buffers hold **k+1's**
data. That's why the item-45 captures showed live data, but it's the wrong frame for interpolating *k*.

So every inline block does two things:

1. **Snapshot:** the block inserted at frame **j**'s flip first copies the game's motion + depth (and the
   HUD-less colour if needed) for frame **j**, the frame that just finished, into our own ring slot *j*. The
   reads decompress through the game's descriptors, about 30 MB, roughly 0.1–0.2 ms (estimate).
2. **Interpolate:** the same block then generates the frames between **j−2** and **j−1** (the chain for real
   frame k = j−1). It uses the ring slots: final frames k−1 and k, motion and depth of k, depth of k−1, all
   snapshotted at earlier flips.

This needs checking first (phase 1): that at the flip the motion and depth still hold that frame's data, with no
async-compute work of the next frame already writing them.

## 4. Two ways to build the generator

### A. Port AMD FSR 3 frame interpolation (FidelityFX SDK, MIT licence)

- **For:** it's proven in shipping console games, and it handles more than motion vectors can. It computes its
  own optical flow for things without vectors (HUD, particles, reflections, shadows) and fills uncovered areas
  with an inpainting pyramid.
- **Against:**
  - It's large: about a dozen passes, plus a separate optical-flow pipeline.
  - It wants inputs in FSR's own form: dilated vectors from FSR's upscaler, a HUD-less colour at display
    resolution, reconstructed previous depth.
  - It relies on features ps5vk has never run: wave intrinsics, image atomics, FP16 paths.
  - FSR 3.1's shaders are HLSL, so we'd need a DXC→SPIR-V step and a download (the SDK, then DXC), each needing
    your OK.
  - Every unsupported feature becomes a driver investigation, as LSFG's mipmaps pass did (item 37).
- **GPU cost:** higher, since the optical flow runs every frame at display resolution.

### B. Our own interpolator built on the game's vectors (recommended)

It's built for exactly the data we have. It borrows FSR 3's ideas (depth-aware dilation, disocclusion mask,
inpainting) but only what this game needs.

Per real frame (render resolution, 2560×1440):

1. **Snapshot** motion `m_k` and depth `d_k` (section 3).
2. **Dilate:** each pixel takes the vector of the nearest-depth pixel in its 3×3 block, so object edges keep
   their own motion and don't smear into the background (FSR's standard trick).
3. **Scatter to time t:** each pixel of frame k lands where it is at time t, `x + (1−t)·m(x)`. A depth test
   (buffer `atomicMax` on reversed-Z depth bits, then a second pass writing the winner's vector) builds the
   motion field *as seen at time t*. Pixels nothing lands on are the **uncovered** areas.

Per generated frame (display resolution 3840×2160, t = 1/3 and 2/3):

4. **Covered pixels:** fetch the colour from frame k at `p − (1−t)·m` and from frame k−1 at `p + t·m`.
   - Weight the two by t.
   - If frame k−1's depth there doesn't match (it was hidden in k−1), use frame k only.
   - **This is the step that removes the ghost.**
5. **Uncovered pixels:** take the neighbouring background's vector (the farthest-depth valid vector around the
   hole; when the camera turns the background moves smoothly, as measured). Sample only the frame where that
   background is visible (the depth test again). Small leftovers get a cheap pull-from-neighbours fill.
6. **HUD:** game vectors move the HUD with the world. A pixel that is identical at the same position in frames
   k−1 and k while the vector says it moved is overlay, so it's kept in place from frame k. Refine later with the
   HUD-less colour if needed.
7. **Camera cuts:** on the reset byte, or a big jump in camera values, show frame k instead of interpolating
   across the cut.

- **Cost estimate (to measure, not promised):**
  - steps 1–3: ~0.5 ms per real frame at render resolution;
  - steps 4–6: ~0.6–0.8 ms per generated frame at 4K (a few texture reads per pixel);
  - total ~2 ms per real frame for 2 generated frames.
  - The LSFG performance chain fits today at a 40 fps base, and this should cost the same or less.
- **Features needed from ps5vk:** sampled-image reads (proven), storage images (proven by LSFG), buffer atomics
  (`atomicMax` on a storage buffer — to test). No wave intrinsics, no image atomics.
- **What it won't fix by itself:**
  - Anything without motion vectors moves wrongly or stays: reflections on water (your test scene is by the
    water), smoke, particles, moving shadows, some transparent surfaces.
  - The HUD heuristic (step 6) should cover the static HUD; moving HUD elements (markers that track the world)
    may wobble.
  - **Later option:** if these show up, add a low-resolution optical-flow check only where the vectors and the
    picture disagree (FSR 3's approach in miniature).

**Why B first:**

- It attacks the exact artifact you see, with the least new GPU work and the fewest unknown driver features.
- It reuses everything that already runs.
- Above all, it can be **built and judged offline on the PC first** (phase 2), on real captured frames, before
  any console code exists.
- FSR 3 stays the reference and the fallback plan.

## 5. Plan, in order, each step with a go/no-go

**Phase 0 — loose ends from item 45 (small).**
- Why the first capture was all zeros and 6 attempts were lost.
- Likely the first dispatch after installing the raw views, or a marker/flush ordering.
- Done when 10 captures in a row all save valid data.

**Phase 1 — calibration capture (one session with you).**
- **Tool:** a capture mode that stores, for **4 consecutive frames**, the final 4K frame plus full-resolution
  motion + depth plus the camera floats.
- **How:**
  - snapshot on the GPU into a ring;
  - write to /data afterwards, since writing is slower than the game, so they can't be saved one by one in
    real time;
  - roughly 4 × (33 + 29) MB ≈ 250 MB of our 1 GiB pool, freed after.
- **Answers:**
  - vector direction (k→k−1 or k→k+1) and sign;
  - units (render pixels vs 4K pixels vs screen fraction);
  - whether jitter is included;
  - what +0x48/+0x50/+0x54/+0x58 are;
  - whether the snapshot at the flip is the right frame (section 3).
- **Check:** warping frame k−1 into frame k with the vectors on the PC must line up within a pixel.

**Phase 2 — offline prototype in Python/numpy on those frames.**
- **Build:** algorithm B on the PC.
- **Ground truth:** interpolate frame k from frames k−1 and k+1 at t = ½ and **compare with the real frame k**.
- **Comparisons:** the same crop at the character's edge, LSFG's output for the same frames (item 42's capture
  tool), and the real frame.
- **Go/no-go:** a clearly smaller aura than LSFG in your test scene. If B can't beat LSFG here, it won't on the
  console, and we reconsider A before writing GPU code.

> **Phase 2 result (HANDOFF item 49): go.** `native/tools/mvfg_proto.py`.
> - **Error vs the real frame:** with all inputs, 8.3 (blend 29.8, naive warp 15.8). Near depth edges it falls
>   from 23.5 to 12.0.
> - **The ghost arm is gone** (compare-902.png).
> - **Leftovers:** background hidden in both frames, blocky hole fill, fast thin slats.
> - **Still to do:** the comparison with LSFG itself happens on the console.

**Phase 3 — the console version.**
- GLSL compute shaders (like mvview.comp) compiled with glslangValidator.
- `mvfg_record` in the inline block (snapshot + steps 2–6), a buffer-atomics capability test at bring-up.
- Build flag `G6_MVFG=1`; LSFG kept and switchable live (`/data/gta6-fg-lsfg`) for A/B.
- GPU time measured with labels around the block.
- Bring up at 1 generated frame first (`gens1` switch), then 2.

**Phase 4 — polish with you.**
- HUD handling, camera cuts, cutscenes, menus, the water/smoke cases.
- Your A/B verdicts, the same way flow 75 vs 100 was chosen.

## 6. Risks and what we'd do

| Risk | Sign | Response |
|---|---|---|
| Vectors not valid at the flip (aliased or overwritten) | phase 1 warp check fails at the flip | snapshot earlier: hook the upscaler's apply (already hooked) and add the copy into the game's DCB right after it, the way the inline chain is added at the flip |
| Vector convention odd (jitter, units, direction) | phase 1 | calibrate constants; nothing structural |
| Buffer atomics missing or slow on ps5vk | bring-up test | gather variant: per output pixel, iterate `x ← p − (1−t)·m(x)` 2–3 times on the dilated field (no scatter) |
| Things without vectors (water, smoke, HUD markers) | phase 2/4 visuals | weight towards frame k there; later a local optical-flow check |
| GPU time over budget at 40 fps | phase 3 labels | render-resolution colour for steps 4–5 plus an upscale, or 1 generated frame per real (80 fps) |
| A game update moves the addresses | probe fails cleanly (it checks everything) | re-find with native/tools/eboot_* (item 44's method) |

## 7. Out of scope for now

- PSSR itself: stubbed off on 13.00 by the backport (item 44).
- Extrapolation (no added latency, but bigger holes).
- Using the pre-upscale colour as the interpolation source (it lacks post-processing and HUD; it's only a HUD
  detector candidate).
