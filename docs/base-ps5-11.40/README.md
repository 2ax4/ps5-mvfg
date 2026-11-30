# Base PS5 on firmware 11.40 — frame generation results

Tested on a base PS5 (not a Pro) running firmware 11.40 with game build PPSA38500 01.002.001. The console's backport
leaves the PSSR availability check alone, so the game check hashes to `86817823e4ec3798`; every other checked region
matches the 13.00 build. The game renders at 2560 × 1440 at stock settings, and the frame loop detects a 59.96 Hz
display, so it runs one generated frame per real frame (30 → 60).

## Results

All rates are the module's own telemetry (`/data/ps5-lsfg-run.txt`); display output was not measured separately.

| Build | Output | Length | Game fps | Generated fps | Generated frames | Notes |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| MVFG, before #13 | SDR | 156.2 s | 29.2 | 28.9 | 4,514 | stock 1440p |
| MVFG, current main + this PR | HDR, auto-detected | 228.6 s | 28.9 | 28.6 | 6,549 | stock 1440p; 59 chain misses (0.9 %) |
| LSFG 30 → 60 | SDR | 52.0 s | 28.9 | 28.8 | 1,496 | 50 % internal resolution |
| LSFG 30 → 60 | SDR | 85.5 s | 24.6 | 24.1 | 2,059 | stock resolution, flow 0.75: the GPU does not keep up |

The LSFG sessions were built with mihawk-99's PS5_Vulkan (7f492b4), before the driver was vendored here. All MVFG
sessions link `driver/prebuilt`, which was built for 13.00 and runs on 11.40 unchanged.

## What a base PS5 needs

1. **GPU memory.** The game reserves its GPU memory as one 6236 MiB (`0x185c00000`) direct-memory block. On a base
   PS5 that leaves about 76 MiB, and the launch hook's 4 display buffers (128 MiB) do not fit: the game stops at
   startup on its `int 0x41` after the failed allocation (eboot `0x89443cc`, rc `0x80020023`). The size is an imm64
   at exactly 10 places, all comparing it with one "used" counter; going over budget only raises a soft per-frame
   flag. `patches/PPSA38500.xml` "GPU memory -1 GiB (base PS5 frame generation)" lowers it at all 10 places. With it
   the game plays normally at stock settings, with or without the payload.
2. **The firmware row.** `fw_profiles.h` 11.40: the second allocator's GOT slot is already resolved at arm on this
   console (`0x800295610` in every run), so there is no library fallback.
3. **The game check.** This console's backport keeps PSSR on. "PSSR off" is the functional route (the frame generation
   reads the fallback upscaler's motion vectors); the sessions above used a `fingerprint.h` regenerated from this
   console's eboot, which is no longer needed — the fingerprint is reported, not enforced, and each write is checked
   against its own original bytes. The game uses the fallback upscaler either way on a base PS5.
4. **No flip-hook pool.** Every session above was built with `SF_POOL_BYTES=0` (`native/one/build.sh`): the driver
   maps its own device memory. The default 1.25 GiB pool is untested on a base PS5.
5. **HDR.** MVFG detects 10-bit display buffers by itself (#8) and works with HDR on. The LSFG path does not: with HDR
   on, its generated frames flash green (the 2:10:10:10 words are blended as four bytes). Keep HDR off for LSFG.
   (Later: the 120 build's LSFG can read and write the 10-bit words itself, opt-in with `/data/ps5-fg-lsfg-hdr`,
   `native/m3b3/lsfg_hdr.inc` - not tested on this console. The `VARIANT=60` payload is unchanged.)

## Found along the way

- **`sceAgcCbNop` missing from the AGC stubs.** The inline loop declares it weak and checks it for NULL; with an AGC
  stub that lacked it (the one mihawk-99's driver build generates), it linked as 0 and every frame went out
  real-only (`made by gens: 0:900`). `toolchain/stubs/libSceAgc.txt` now has it.
- **Stale counters.** The worker rewrites the counters only every 120 frames it handles, so a loop that never
  publishes a frame left `armed, hook=0` in the file however often the game flipped. The flip hook now rewrites them
  every 300 entries with its state.
- **LSFG at stock resolution.** About 28 ms of GPU time per generated frame next to the game: the game drops to
  ~25 fps. A flow scale of 0.75 gave no measurable gain; a 50 % internal resolution (HSgod's scale lines without their
  FPS lines) brings it to 29 + 29. The flow-scale flags now work in the 30 → 60 build.
- **`reghook_blob.h`.** 66d416c changed one comment line in `reghook.c` and `reg_shared.h`, so the source hash no
  longer matched and `native/one/build.sh` refused to build. The compiled hook is unchanged; this PR updates the hash.

## Image quality (open)

The artifacts are in the generated frames only: they go away with `/data/ps5-fg-hidegens`, and turning VRR off
changes nothing. Captures (`/data/ps5-fg-capture`) show three kinds. In the HDR captures below the 10-bit values are
shown as their top 8 bits, so the pictures look flat.

1. **Tile blocks.** Rectangles 128 rows tall are displaced or stale, with seams exactly on tile-row boundaries:
   row 512 in the SDR capture, rows 384 and 256 / 1280 / 1408 in the HDR ones. The end-of-chain marker is
   `RELEASE_MEM` 45 (cache flush) then 40 (end of pipe), and the present thread waits for it and flushes the CPU
   cache before it copies, so the cause is not found yet.
2. **HUD ghosting.** The money counter is doubled, and the built-in FPS counter's digits smear. Neither is in
   `mvfg.comp`'s fixed HUD rectangles.
3. **Minimap a frame behind.** In generated frame 2425 the minimap still shows frame 2424's rotation.

![Top of the screen, generated frame 2424 above its real frame](artifacts-top-2424.png)
![Bottom of the screen, generated frame 2424 above its real frame](artifacts-bottom-2424.png)
![Top of the screen, generated frame 2425 above its real frame](artifacts-top-2425.png)
![Bottom of the screen, generated frame 2425 above its real frame](artifacts-bottom-2425.png)

### Earlier capture (SDR, before #13)

![Sequence 5352, real frame on the left and generated frame on the right](frame-5352.png)

Of that five-frame capture's two generated/real pairs, 5354 matched its real frame exactly and 5352 had the seam at
row 512.

## The game's FPS counter

`patches/PPSA38500.xml` "Built-in FPS counter" turns on the game's own overlay (bottom of the screen), which the
release build keeps behind a launch parameter. Its FPS and CPU fields read 0.0 at first: a read-only probe of the
running game showed its 5-slot frame-time ring holding only frame-start timestamps (the step that turns them into
durations never runs), so the entry also makes the reader take `ring[i] − ring[i−1]`. The counter measures the game's
own rate, not the generated frames.
