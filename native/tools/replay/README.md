# FSR3 replay: tune the generated frame on the PC

This tool runs the console's own FSR3 frame-generation shaders on a PC, on real frames captured from the PS5. You
change `native/m3b3/fsr3/fi_resolve.comp`, replay, and look at the generated frame in about 10 seconds. The same
captured scenes are replayed every time, so a change can be checked against all of them before a console build.

It replays the game-vector path of FSR3 for one generated frame (30→60, t = 0.5), in the same pass order and with
the same push constants as an active block in `fsr3.inc`:

1. `fi_mv_prep` for frame A, then for frame B (motion and depth → the 720p dual-depth images)
2. `fi_mv_scatter_keys` and `fi_mv_scatter_write` (B's vectors projected forward to t)
3. `fi_resolve` (the 4K generated frame)

The shaders run on Mesa's CPU Vulkan driver (lavapipe) in Docker. No GPU is needed.

## What the replay leaves out

| Left out | Why | Effect on the output |
|---|---|---|
| Optical flow (OF fusion) | It needs the OF pyramid passes; it draws about 0.4 % of pixels | Flag 256 is always set: the OF branch never runs |
| HUD boxes and exact UI masks | They come from MOTION's HUD passes (`mvfg.comp`) | HUD elements (minimap, health bar, subtitles) are warped like the world, so they show doubled. Ignore them |
| 2 generated frames (30→90/120) | One pair, one t | Only gens 1 is replayed |

Everything else is the console's shader, compiled from the live source by the same glslang flags.

## One-time setup

- Docker Desktop running, and the build image `ps5-mvfg-build:ubuntu24` present (the normal payload build needs it).
- The PS5Upload engine running on this PC (its MCP server at `http://127.0.0.1:19113/mcp`).
- The console address in `native/tools/local.json` (`{"host": "<console-ip>"}`, see `local.example.json`; gitignored) or `PS5_HOST`.
- Build the image, shaders and host:

```
python -I native/tools/replay/replay.py build
```

This builds the `ps5-mvfg-replay` image the first time (the build image plus `mesa-vulkan-drivers`). Every `run`
recompiles the shaders from the live sources first, so `build` is only needed once.

## Capture a scene on the console

Needs a payload with the replay switch: menu version **V0.9 CAL13** or later. FSR3 must be on, and sharpening saved
OFF before the game launches. Sharpening holds ~96 MiB until relaunch, and then the capture's two slots do not fit
on a base PS5.

Drive or walk into the situation you want, then on the PC:

```
python -I native/tools/replay/replay.py capture <name>
```

This creates `/data/ps5-fg/switches/replay` and waits for the worker log line `mvcalib: saved`. Then it deletes the switch,
downloads the set and prepares it. The set is the next two consecutive real frames. Each comes with the game's motion
vectors and depth at render size (exact), and its final 4K frame as shown. It lands in
`native/m3b3/runs/replay-<name>/` (gitignored): `index.txt`, the `ps5-cal-*` files, `in/` (the shader inputs, linear),
`A.png` and `B.png`.

Capture several situations once and keep them: straight fast driving, a turn, close traffic, a crash, hurt (red
damage vignette), on foot, foliage. Use `replay.py list` to see what you have.

The console side is `mvcalib.inc` with `g_cal_shift = 1`. Each slot's frame is the one its vectors belong to, which is
frame seq + 1: the H1 pairing measured on 2026-12-03. The older calibration switch `/data/ps5-fg/switches/mv-calib` keeps its old
alignment, and its sets cannot be replayed.

## Replay

```
python -I native/tools/replay/replay.py run <name> [--flags 40000] [--not 0] [--tint] [--tag x] [--crop x0,y0,w,h]
```

- `--flags` (hex) is OR'd into the resolve's flags. Bits that matter:
  - `40000`: bit 18, `fill_fix()`, all of the 2026-12-03 changes
  - `20000`: bit 17, `shadow_move()` (rejected on the console). It is compiled out of the console's resolve
    (`FSR3_SHADOW_MOVE=0`, which keeps the lean resolve at 80 VGPRs); `build.sh` builds it into the replay's.
- `--not` (hex) clears bits.
- The base flags are what the console sends for these settings: `512 | 256`, plus `128 | 1` for 10-bit frames.
  10-bit frames use the software 2:10:10:10 variant (`HW_HDR=0`), because lavapipe has no PS5 raw views. SDR uses the
  `HW_HDR=1` variant.
- `--tint` runs once more with bits 11 and 19. Bit 19 is a replay-only mode in `fi_resolve.comp`: it writes the
  branch ID exactly (red = branch × 16, green = 255 on a hole), not the 50 % tint. You get:
  - `branch-<tag>.png`: the branch colours
  - `tint-<tag>.png`: the colours over the frame
  - `ids-<tag>.npy`: a branch-ID array, for your own statistics
  - each branch's share of the frame, printed

  The colours are the console tint's, from `dbg_col`: green A+B, cyan shadow hold, blue OF, yellow ramp, orange
  A only, magenta A held, purple B only, pink B held, red neither:B, dark red neither:A, violet neither held, white
  minimap, grey still. Holes are striped darker.
- Outputs go to `native/m3b3/runs/replay-<name>/`:
  - `gen-<tag>.png`: the generated frame at 4K, tone-mapped like the TV
  - `strip-<tag>.png`: A | G | B at half size
  - `crop-<tag>.png`: with `--crop`, full size
  - `gen-<tag>.raw`: the words, linear

A typical loop: edit `fi_resolve.comp`, then:

```
python -I native/tools/replay/replay.py run fast-straight --flags 40000 --tag try1 --crop 1250,1600,1400,560
python -I native/tools/replay/replay.py run fast-straight --flags 40000 --tag try1 --tint
```

Then compare with `--tag base` (no flags: the committed behaviour) on every saved scene. Only when it is clean on all
of them does it go to the console (`gen_fsr3_spv_h.sh`, payload build, test).

## Files

| File | What it is |
|---|---|
| `replay.py` | Capture, fetch, prepare, build, run, PNGs, branch statistics |
| `replay.cpp` | The headless Vulkan host: images, descriptor sets and push constants as `fsr3.inc` has them |
| `build.sh` | Run in the image: compiles the 4 passes (resolve twice) and the host into `build/` (gitignored) |
| `Dockerfile` | `ps5-mvfg-replay` = `ps5-mvfg-build:ubuntu24` + lavapipe |

## Checking the replay against the console

The replay should reproduce the console's generated frame up to filtering and float rounding. To check it:

1. Take a normal frame capture (`/data/ps5-fg/switches/capture`: real, generated, real) right after a replay capture, in the
   same situation.
2. Compare by eye. The same frames cannot be in both captures: each capture needs its own staging memory and only one
   fits at a time.

One known difference: the console's 10-bit path reads the frames through hardware `2_10_10_10_UNORM` views
(`HW_HDR=1`), while the replay reads them with the software unpack. Both use the same 0..255 scale.
