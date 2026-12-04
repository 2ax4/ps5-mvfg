# ps5-mvfg

Frame generation injected into a PS5 game on a jailbroken PS5 Pro: 40 -> 120 fps with its own motion-vector frame
generation (the game's motion vectors and depth, like FSR 3 / DLSS frame generation), and 30 -> 60 with Lossless
Scaling's frame generation. Research code.

The 120 builds use the motion-vector generator by default, in SDR and HDR (before v0.5 SDR started on Lossless
Scaling's LSFG unless `/data/ps5-fg/switches/mvfg` existed). The in-game menu's **Generator** row switches live between
`MOTION`, `LSFG` (`/data/ps5-fg/switches/lsfg`), `FSR3` (`/data/ps5-fg/switches/fsr3`, AMD FidelityFX FSR 3.1 Optical Flow + Frame
Interpolation — see `docs/fsr3.md`). (`HYBRID`, FSR3's frame with LSFG's HUD pixels, is gone: the exact UI masks keep
the HUD of every generator; an old `/data/ps5-fg/switches/hybrid` runs as FSR3.)

**Character guard** (MOTION and LSFG, SDR; on unless `/data/ps5-fg/switches/noguard`): after generation, the player is taken
from the real frame inside their outline - the depth where the player stands, an upright near shape, the same motion,
far background close by - shifted by their own motion, so no ghost trails around them. The method is LPZ Framegen's
Guard (Lilpez, GPL-3.0), written here as pass 8 of `native/m3b3/mvfg.comp`. It leaves the HUD alone: the compass bar,
and everything the game marks as opaque UI.

**A fast camera pan** (since v0.8). MOTION fills the band a moving outline uncovers from the one real frame that shows
it; before, the other frame's pixel was blended in and the player stood beside themselves a second time, see-through.
The compass is protected per pixel with 8-bit buffers (MOTION and FSR3): its centre marker and its markers by the
game's own alpha, its letters by colour, its line by its rows - so the world behind it is interpolated like the rest of
the picture instead of being held as a rectangle. With 10-bit buffers its box is kept from the nearer real frame.

**Sharpening and colour** (the menu's Sharpness and Color & contrast rows; RCAS). With MOTION or FSR3 the real frame
is sharpened once and the generated frames are built from the sharpened pictures: one full-screen pass a real frame,
where v0.7 ran five. 10-bit buffers too (`/data/ps5-fg/switches/sharp1-hdr-off` keeps the old way there); LSFG sharpens every
shown frame, as before.

**License: GPL-3.0-or-later** (see `LICENSE`). The payload links the GPL-3.0 PS5 Vulkan driver in `driver/`
(`Copyright (C) 2026 Mihawk-99`), so the whole work is GPL-3.0. **Building: see `BUILD.md`.**

- `BUILD.md` - how to build it and the per-console knobs.
- `native/one/` - the one-file payload (`build.sh`: `VARIANT=120|60`, `TESTER=1`).
- `native/auto/` - the auto-launcher (`build.sh`, `PAYLOAD=<payload>`): send it once after jailbreaking; it stays
  resident and arms frame generation for every game launch (a launch whose last session never ran properly is
  skipped once, with a notification). It also reads the stats overlay's sensors. Log: `/data/ps5-fg/logs/ps5-fg-auto.txt`.
  The loader's report is `/data/ps5-fg/logs/ps5-fg-loader.txt` (the session before: `ps5-fg-loader-prev.txt`), the module's
  `/data/ps5-fg/logs/ps5-worker.txt`; `/data/ps5-fg/logs/ps5-heap.txt` appears only when a memory request was refused (the game's own heap is
  nearly full at start-up; since v0.8 the shader compiler takes its working memory from the module's own).
- `native/m3b3/` - the in-game module (frame generation, `mvfg.comp`) and its loader `m3b3c.c`.
- `native/m2r/` - the launch-time injector; `native/m3b2/` - the loader's shared structs and in-game blobs.
- `native/tool/` - ps5-native-tool (the module link step); `native/tools/` - PC-side tools.
- `driver/` - the PS5 Vulkan driver source (GPL-3.0, Mihawk-99); `driver/prebuilt/` - its prebuilt archives (what the module links).
- `third_party/lsfg-vk/` - the Lossless Scaling frame-gen backend (GPL-3.0, third-party: lsfg-vk + Eden Emulator Project).
- `tester-package/` - the readme and scripts for testers (the payloads themselves are built, not stored).

## What is tied to the game

Built and tested against one title so far (PPSA38500). Moving to another game means finding these again:

- **The hooks' addresses** - the display-buffer registration hook and its code cave (`native/m2r/m2inj.c`), the
  flip hook (`native/m3b3/m3b3c.c`), the upscaler call the motion vectors and depth are read from
  (`native/m3b3/mvview.inc`), the world-wait stub and the code fingerprint (`native/one/ps5fg.c`,
  `native/one/fingerprint.h` from `native/tools/eboot_fingerprint.py`), and the title ID.
- **The motion-vector frame generation's calibration** (`native/m3b3/mvfg.comp`): the motion-vector convention and
  scale, the depth model (reversed-Z, near/far), and the HUD boxes (the minimap panel and compass marker: their
  places and the pixel tests that tell when they are on screen).
- **Where motion vectors exist at all:** a game without an upscaler that takes them needs another source (or the
  Lossless Scaling path, which needs only the flip hook).

Not tied to the game: the Vulkan driver (`driver/`), the Lossless Scaling port, the frame pacing and the presentation loop.

**The code fingerprint is a report, not a gate** (2026-11-30). A different build or backport logs which regions differ and
then continues: every write site is verified against its own original bytes and skipped when they do not match.
Backports (PSSR on/off, patched eboots baked into a PKG) therefore run without regenerating `fingerprint.h`; a genuinely
different game build writes nothing, because no site matches. Since v0.6 frame generation's own code goes around
anything already in the game's code padding (`native/one/cave.inc`, `cave_layout.h`: known mod pieces by their full
length, other used bytes with a margin) instead of refusing when that padding is not empty.

## What is tied to the firmware

Nothing that needs a row to run. `native/m2r/fw_profiles.h` has one row per firmware someone has tried, picked at
startup from `kernel_get_fw_version()`. Every row has the same memory recipe (4 extra display buffers, memory type 12),
and the one per-firmware value, an allocator fallback address, is optional. A firmware without a row therefore runs
with that generic recipe and the loader log says it is untested. What decides whether a console has room is its free memory
(console model and backport), not the firmware. Short of memory, either our buffers cannot be allocated (then none
are added, the game's own display registration goes through unchanged and frame generation does not start), or they
fit and the game's own large GPU block no longer does, so the game stops at start-up: the base PS5 case, fixed by the
"GPU memory -1 GiB" patch below.

| Firmware | Status |
|---|---|
| 4.50 (base PS5) | runs (one console, 229 s, 29.9 real + 59.4 generated fps at 119.88 Hz). Short session and visual quality unconfirmed, so `tested = 0`. Needs the base PS5 memory patch and `SF_POOL_BYTES=0`; see `docs/base-ps5-4.50/`. |
| 13.00 | tested (the original values) |
| 11.60 | runs (one PS5 Pro, 40 → 120), with "PSSR off" on backports that keep PSSR; flicker and FPS drops not solved yet, so `tested = 0` |
| 11.40 (base PS5) | tested (one base PS5, 40 → 120 at 2560x1440, HDR auto-detected: 28.9 real + 28.6 generated fps over 228 s). Needs the **"GPU memory -1 GiB (base PS5)"** patch and a build with `SF_POOL_BYTES=0`, see below |
| 13.60 (PS5 Pro) | runs (one PS5 Pro, 30 → 60 on a 60 Hz TV, SDR: LSFG 29.4 + 29.3 fps, mvfg 30.0 + 29.9 fps). Needs the 5.xx+ backport with the bp_helper shim (PSSR already stubbed); without a backport only ~135 MiB stay free. Short sessions only, so `tested = 0` |

**Base PS5.** Its direct memory is ~12.1 GiB and the game reserves one 6236 MiB GPU block, leaving ~76 MiB: too
little for the four extra display buffers, so the game stops at start-up. Apply **"GPU memory -1 GiB (base PS5 frame
generation)"** from `patches/PPSA38500.xml` (it makes that block 1 GiB smaller at the ten places the size is written;
the game's accounting stays consistent) and leave out the 1.25 GiB device-memory pool next to the game (the driver
maps its own memory). The payload does both by itself on a base PS5 (told apart by its direct memory: ~12.1 GiB against
~13.3 GiB on a PS5 Pro; the loader log says which it saw), so one build serves both consoles; the patch's switch is
only needed with the PS Patch System, and `SF_POOL_BYTES` at build time still sets the pool outright. The 11.40 firmware row is in `fw_profiles.h`. The result and the
remaining artifacts are in `docs/base-ps5-11.40/`.

**HDR (2026-11-30).** 10-bit display buffers are detected from the game's own buffer, with the pixel format the game
registered them with as a veto: registered 8-bit (`0x80..`) is never unpacked (the buffer test alone once took SDR
frames for 10-bit on a base PS5 at 4.51: a flashing yellow wash), and if the test keeps saying 10-bit there, frame
generation pauses instead of guessing. Registered `0x81..` lets the test decide (on a Pro 13.00 that value was seen
over 8-bit content), a format the passes cannot read gives real frames, and `/data/ps5-fg/switches/hdr` / `ps5-fg-sdr` force it.
The resolve unpacks the packed `2:10:10:10` words and packs its output back the same way. Every released 120 build has done exactly this, v0.2
included, and that is the path verified in HDR on a PS5 Pro (an 8-bit write instead gave an acid-washed picture on base
PS5s). mvfg is selected automatically in HDR; LSFG's chain blends the packed words as four bytes. **Experimental,
opt-in:** with `/data/ps5-fg/switches/lsfg-hdr` (live) the 120 build's LSFG reads and writes its frame and output views as
`2_10_10_10` (`native/m3b3/lsfg_hdr.inc`), and HDR then no longer selects mvfg by itself - the generator choice
decides, as in SDR (a console where that path cannot work falls back to mvfg). Tested only on a base PS5 at 13.60 with
the unmodified game, one generated frame per real one. The frozen `VARIANT=60` payload does not have it: its LSFG
still flashes green in HDR. Set HDR before launching the game: switching it in-game pauses frame generation (the
game's own frames are shown) until it is switched back.

**PSSR** (PS5 Pro). By default the payload applies **"PSSR off"** by itself at every launch: the game then uses the
fallback upscaler, and on a Pro the ~1 GiB PSSR takes stays free for frame generation. Copies that keep PSSR (11.60
backports, the game's own files on 13.xx) need this. Without the payload: the PS Patch System entry in
`patches/PPSA38500.xml`, or `native/patch/pssroff.elf` (build: `bash native/patch/build.sh`), sent once before starting
the game. All of them write `31 c0 c3` at `eboot+0x8f67550`, which is what the 13.00 backport writes.
*Experimental, no menu item:* the folder `/data/ps5-fg/switches/keep-pssr` keeps PSSR *and* frame generation - the motion
vectors then come from PSSR's apply, which reads the same 1440p colour, depth and vectors (holdmysocks' #73, idarius'
#36). At the next launch the payload skips "PSSR off", gives a copy whose check was switched off by a patch its first
3 bytes back (only when the other 13 are the original stub's and its import slot is filled), and switches **GPU memory
-1 GiB** on by itself on a Pro so PSSR and frame generation both fit. Not yet confirmed on a copy that keeps PSSR: the
13.00 backport build of the game takes PSSR's system call out (its import slot points at a function that always
answers "no PSSR"), and the payload says so and leaves PSSR off. A base PS5 has no PSSR.

**Your own XML patches** (the menu's **Game patches** > **Your XML patches**): patches in the PS Patch System's XML
format, from its own file `/data/user/patches/xml_prospero/PPSA38500.xml` and from every `*.xml` in
`/data/ps5-fg/patches/`. At each launch the payload lists what it found in `/data/ps5-fg/logs/ps5-fg-xml-list.txt`; the page shows
that list, and an entry switched on (`/data/ps5-fg/switches/xml-<id>`; the id is a hash of its name and lines, so an edited
entry starts off again) is applied at the next launch, in the same stop as the built-in patches. An XML line carries
no original bytes, so the payload is strict about where it writes:
- only entries for this build (`AppVer` 01.002.001, `AppElf` eboot.bin), and only when the game's code is that build's;
- an entry's `ImageBase` is honoured: its addresses are moved to the usual base (`0x400000`), so files written with
  `ImageBase="0x0"` and virtual addresses work too;
- line types `bytes`, `bytes8/16/32/64`, `float32/64` and `utf8` (an entry with any other type is shown as unavailable);
- an entry is applied whole or not at all, and is skipped when a line would change one of frame generation's own sites
  (hooks, code cave, the upscaler the motion vectors come from, the PSSR check), a built-in patch switched on at that
  launch, or another of your entries - unless it writes the bytes already there;
- every line is logged in `/data/ps5-fg/logs/ps5-fg-loader.txt` with the bytes it replaced; the page says why an entry was skipped.
Host test: `bash native/one/tests/run_user_patches_test.sh`.

**Motion blur off** (optional, any console): the **"Motion blur off (cleaner generated frames)"** entry in
`patches/PPSA38500.xml` turns the game's motion blur off at both places it is read. Blur smears exactly what frame
generation interpolates, so edges around the player and cars come out cleaner. The sites are leomars32012-cyber's,
as applied by LPZ Framegen.

**In-game menu** (120 build): hold **L1 + R1 and click the touchpad**. Up / Down select, Left / Right / Cross change,
Circle goes back a page (and closes the menu on the main page); the game gets no input while it is open. Every row is
one or more of the `/data/ps5-fg/switches/*` switches, written at once and kept for the next launch (except the Upscaling
page's: every launch starts native); a row whose switches were set by hand to a mix no value stands for shows OTHER /
MIXED and leaves them alone until it is changed. Four pages, each showing only the rows that apply now:
- **Main:** Preset, Mode (`40→120`, `60→120`, `30→60`, `UNLOCKED`, `OFF`: frame generation, the frame-rate patch and
  120 Hz output in one row; the frame rate applies at once, #167), Generator, Sharpness (RCAS), Color & contrast.
- **Tuning:** HUD (`DETECT` / `ALWAYS` / `SOFT`), UI masks (`ON` / `OFF` / `SHOW`: exact masks from the game's own UI
  layer in SDR and HDR, auto-discovered at runtime), Scene changes (menus, pauses and camera cuts: `REAL` / `BLEND`),
  Character guard (with LSFG head fix in SDR and HDR), LSFG flow scale and LSFG in HDR (with LSFG), **Anti-Lag** (`OFF`
  / `ON`, live pre-input pacer via `/data/ps5-fg/switches/antilag`, see `docs/fsr3.md`), and **Save as preset**.
- **Upscaling:** Upscaler (`OFF`, the default: the game's upscaler as shipped; `GAME TAA`: the output and render
  resolution below, at once; `PSSR` shown when kept on a Pro), Output (`1440P`, the default / `4K`, at once; greyed at
  1440P while the Upscaler is OFF), Render resolution (`1440P` / `1080P` / `720P` at 1440P output, `1080P` / `720P` at
  4K, at once; greyed while the Upscaler is OFF).
- **Game patches:** Overlay (`STATS`, the game's own FPS counter, or both), Motion blur, Skip intro logos, Dynamic weather,
  Field of view (`110 %` .. `140 %`: a wider third-person view, next launch), Auto-launch (`OFF`: the auto-launcher lets launches run without frame generation until it is started again), Your
  XML patches.

**Everything on the console is in one folder, `/data/ps5-fg/`:**

```
/data/ps5-fg/
    settings.txt        all settings, one line each (below)
    report.zip          the one file to send with a problem report
    switches/           the settings themselves: one empty folder per setting that is on
    patches/            your own XML patches
    presets/            your saved menu presets
    logs/               every log
    state/              lock files and lists the menu reads
    cache/              module.img, rewritten at each launch
    captures/           captured frames (debug tools)
```

Versions before December 2026 kept these loose in `/data` (`/data/ps5-fg-<name>`, `/data/ps5-framegen-logs`,
`/data/ps5-lsfg`, ...). The payload moves an older install into this folder by itself at its first start and says so in
the loader log (`layout: ... moved`). Your settings, XML patches and presets come along (your `Lossless.dll` stays in `/data/ps5-lsfg`, where the 30 -> 60 build reads it); nothing outside
these names is touched. `setup_console.py --uninstall` removes the folder, `/data/ps5-lsfg` and anything an older version of this project left.

**All settings in one file: `/data/ps5-fg/settings.txt`.** Every setting is a switch: an empty folder
`/data/ps5-fg/switches/<name>`, on while it is there. The menu writes them, and so can you over FTP - but there are about a
hundred, so the payload also keeps one text file that shows them all, grouped, each with a few words on what it does:

```
## Mode and generator
#lsfg                          ## Generator: LSFG (Lossless Scaling) in place of the motion-vector generator
antilag                        ## Anti-Lag: the pre-input pacer (live)
```

- A name alone means the switch is **on**; `#name` (no space after the `#`) means **off**. Lines starting with `##`
  are notes.
- To change a setting, edit the file (take a `#` away, or put one in front), save it, and start frame generation again
  (send the payload, or just launch the game when the auto-launcher is running). Your changes are applied once: the
  loader log says `settings: settings.txt was edited - turned on: ...; turned off: ...`. Only the lines you changed are
  applied, so what you set in the in-game menu since the file was written is kept.
- The file is written again at every start from what is really switched on, so the menu's changes show up in it and
  notes of your own are not kept. A switch this build does not know is listed under **Other**.
- It never touches anything that is not a switch: the logs, `/data/ps5-fg/patches`, `/data/ps5-fg/presets`, lock
  files. A name it does not accept (anything but `a-z`, `0-9`, `.`, `-`, up to 48 characters) is ignored and said in
  the loader log. A switch that is a file with content, or a folder with files in it, is left alone and stays on.
- The loose `/data/ps5-fg/switches/<name>` folders still work exactly as before (the menu, `setup_console.py --flags`); the file
  is only another way to see and set them. `settings.applied` next to it is the payload's own copy: leave it there.

**One file to send with a problem: `/data/ps5-fg/report.zip`.** Written at every start of the payload (the one before
is kept as `report-prev.zip`). It holds `report.txt` (date, build, firmware, console, the switches that are on, your
XML patch files, the last 40 lines of the last session's loader log and of the module's log), every `.txt` log of
`/data/ps5-fg/logs/` up to 2 MiB, and `settings.txt` - at most 64 files and 16 MiB; frame captures (`.raw`) are
never included, and `report.txt` names any log left out. To report a problem: close the game, start frame generation
once more (so the session's logs are complete and get picked up), then copy `report.zip` over FTP and send it. It
contains the logs as they are - nothing else from the console.
Host tests: `bash native/one/tests/run_settings_test.sh`, `bash native/one/tests/run_report_test.sh`.

**Presets** set the frame-generation and picture rows together (Mode, Generator, Sharpness, Color, Motion blur, HUD,
Scene changes, Character guard, LSFG flow scale), never the overlay, skip intro or your XML patches. Three are built in
and worked out for the console (base or Pro, by its direct memory) and the screen (120 Hz offered or not): **AUTO**
(Pro + 120 Hz screen: 40 → 120, otherwise 30 → 60; MOTION, Guard, sharpening LOW on a Pro, no motion blur; HUD
ALWAYS in HDR), **QUALITY** (MOTION, sharpening MED and the CINEMA grade on a Pro, sharpening LOW on a base PS5)
and **PERFORMANCE** (FSR3, no sharpening; LSFG is no longer in a preset). Your own are `.txt` files of `key=value` lines in
`/data/ps5-fg/presets/` (the payload lists the first 10 at launch; Save as preset writes `my-preset-<n>.txt`):

```
name=Night drive
mode=40-120          # 40-120 | 60-120 | 30-60 | unlocked | off
generator=fsr3       # motion | lsfg | fsr3
sharpness=med        # off | low | med | high
color=cinema         # off | subtle | vivid | cinema
blur=off             # on | off
hud=detect           # detect | always | soft
scenes=real          # real | blend
guard=on             # on | off
flow=auto            # auto | 50 | 75 | 100
antilag=on           # off | on
```

A key left out leaves that row alone; `key=auto` takes what AUTO picks on that console. The Preset row shows the preset
the rows match, CUSTOM when they match none, STOCK at the shipped defaults. Text: DejaVu Sans
(`third_party/dejavu-fonts/LICENSE`). To see the menu on a PC with the console's own drawing code:
`python3 native/m3b3/menu_preview.py <frame.png> <out-prefix>` (WSL; SDR and HDR).

**Upscaler** (the menu's **Upscaling** > **Upscaler**, `/data/ps5-fg/switches/upscaler-taa`): every launch starts native, as main: `OFF`, the
game's upscaler exactly as shipped (the payload hooks nothing in it), at its own 1440p (render and output 2560x1440).
At launch the payload clears this switch and the Output and Render resolution switches below, so nothing about
upscaling is remembered across launches. `GAME TAA` puts the hook for the output and the render resolution in while
the game runs; the choices last until the game closes. Back to `OFF` while it runs: when 4K or a lower render runs,
first back to the game's own 1440p (through the game's reset, below), then the game's own code back. If that reset
does not take (three tries), the hook stays in, passing the current sizes through, until the game closes; the row's help says so.

**Output** (the menu's **Upscaling** > **Output**, `/data/ps5-fg/switches/output-4k`, used with Upscaler `GAME TAA`): 1440p (the default) or 4K, changed
while the game runs. The game always launches at its own 1440p; at 4K the payload's hook sets the upscaler's output
scale to 1.0 (3840x2160: post effects and HUD at 4K) and the render to 1080p or 720p, through the game's reset like
the render resolution below. No game code is patched for it. The post chain at 4K costs GPU time (about 30 fps on a
base PS5). Not while PSSR is kept live.

**Render resolution** (the menu's **Upscaling** > **Render resolution**, `/data/ps5-fg/switches/render-1080` / `/data/ps5-fg/switches/render-720`, used with
Upscaler `GAME TAA`): the game renders below its output and its own TAA upscales, changed while it runs (1440p, 1080p
or 720p at 1440p output; 1080p or 720p at 4K). The payload asks for the game's own device reset (the one a change of
HDR makes): at its next safe point the game sizes its frame again, re-initialises its upscaler (its upscaling TAA
shader when render != output) and re-creates its render targets; a short hitch, and frame generation treats the frame
as a camera cut. Never a render above the one the game launched with (some targets are sized once at launch). Only
with the non-PSSR upscaler. Base PS5 only so far (13.60); untested on a PS5 Pro.

**MOTION and FSR3 at the render size** (always on): each frame they take the render size from the game's motion
texture (2560x1440, 1920x1080 or 1280x720; the motion scale to 4K becomes 1.5, 2 or 3), and after a change they show
real frames until their history holds the new size only. Motion vectors that are NaN or infinite are replaced by the
game's own no-motion value (-10000, -10000, what it writes for the sky); every other vector is used as the game wrote
it. `ps5-worker.txt` logs per 300 frames how many were replaced and how many finite ones were longer than the render
is wide (`mvfg: motion vectors ...`, `fsr3: ...`). LSFG uses no motion vectors.

**Stats overlay** (the menu's **Game patches** > **Overlay**): small text in the top-left corner - real and total fps (our
own counts: the game's frames shown, and everything shown), CPU temperature and use, GPU temperature and clock, fan
duty, APU power in watts. The sensors are read by the auto-launcher's process, the way PrefBar (X1NONs/PrefBar, GPL-3.0) reads them: the
game process may not call them. No GPU-usage reading is exposed, so the GPU clock is shown.

**Game patches without the PS Patch System** (the menu's Mode row and **Game patches** page): frame rate (Mode:
UNLOCKED / 40 LOCK / FULL), 120 Hz output (Mode), the launch render resolution (`/data/ps5-fg/switches/profile-balanced|fast|perf`:
1260p / 1188p / 1116p instead of the game's 1440p, display buffers stay 4K), motion blur, the game's FPS counter, skip
intro logos (ZiZc3's patch), dynamic weather (HSgod's `weather_fix` + 181-cycle fix, experimental: `/data/ps5-fg/switches/patch-weather`), field of view
(ZiZc3's VI-Patch view cave: third person 10-40 % wider, first person as shipped; `/data/ps5-fg/switches/patch-fov-110|120|130|140`,
one at a time), GPU
memory -1 GiB (no menu row: on by itself on a base PS5, and on a Pro that keeps PSSR) and the close game fix
(Eizovoid's patch: no hang / CE-108255-1 closing after a save; on by default since v0.7, `/data/ps5-fg/switches/patch-closefix-off`
turns it off). The payload applies
the ones switched on (`/data/ps5-fg/switches/patch-<id>`) the moment the game starts, before its game check, with the same bytes
as `patches/PPSA38500.xml` (`native/one/game_patches.h`, written by `patches/make_xml.py`) and only where the game still
holds the original bytes; a patch the PS Patch System already applied is left alone. They apply at the next launch.
**120 Hz output: FORCED** makes the call the PS Patch System's "120 Hz forced" makes (`sceVideoOutConfigureOutput`
with request 15), from the module before it measures the refresh. Tested on a PS5 Pro, 13.00, without the PS Patch
System loaded: frame-rate unlock + 120 Hz forced gave the full 40 -> 120 (2 generated frames per real one at 119.9 Hz).

To add one:

1. Build the read-only probe (needs only the public ps5-payload-sdk): `bash native/m2r/build-fwprobe.sh`.
2. On the console, no PC needed: close the game, run `fwprobe.elf` from your payload manager (or
   `python tester-package/tools/send_payload.py <ip> fwprobe.elf`), launch the game when the notification says so,
   and wait for the `fwprobe: done` notification (~2 min). It writes nothing into the game. It reports the firmware,
   the game check, the allocator slot at the hook's arm moment, and where the memory functions are, in
   `/data/ps5-fg/logs/ps5-fwprobe-<date>-<time>.txt` (one per run; `/data/ps5-fg/logs/ps5-fwprobe.txt` = the latest).
3. Run it a second time: it ends with a row for `fw_profiles.h`, and sets the allocator fallback only if both runs
   saw the same address (otherwise `0`, always safe).
4. If the game check fails (a different backport), the probe saves the checked bytes to
   `/data/ps5-fg/logs/ps5-fwprobe-regions.txt`. `native/tools/fp_solve.c` finds the patch that makes them match `FP_HASH`, and a
   match proves everything else is identical (that is how "PSSR off" was found). Apply it, then probe again for
   PASS and the fallback upscaler.
5. Paste the row (`tested = 0`), run a session, then set `tested = 1`.

Check the table and the hook with the host test (gcc or clang, no console needed):

```
bash native/m2r/tests/run_hook_fw_test.sh
```

It runs the original `reghook.c` (from the repo's first commit) and the current one against a simulated game and
requires the 13.00 behaviour to stay byte-identical.

Not included: Lossless.dll (a paid app - each user needs their own copy), builds, frame captures, working notes.

## Contributors

This project is built on its contributors' work. Thank you:

- **[@bsk193](https://github.com/bsk193)**: 11.60 support, the per-firmware profiles, the "PSSR off" patch, the
  firmware probe, and re-registering our buffers on every registration (#4).
- **[@dr00tb](https://github.com/dr00tb)**: mvfg HDR detection (#8), the reproducible local toolchain (#9), launch
  diagnostics (#10), probe labels (#11), the scrub check (#12), and the PSSR-check research (#7).
- **[@artjsalina5](https://github.com/artjsalina5)**: the base PS5 11.40 results and docs (#6), and the base-PS5
  firmware row, GPU memory -1 GiB patch and built-in FPS counter (ported from #15).
- **[@thenayr](https://github.com/thenayr)**: following the game's display buffers across re-registrations (#25),
  HUD boxes only while the minimap / compass is on screen (#27), and 13.60 without the backport (#26, in review).
- **[@holdmysocks](https://github.com/holdmysocks)**: the runtime PSSR + fallback upscaler hooks (#73), behind the
  experimental keep-PSSR folder.
- **[@idarius](https://github.com/idarius)**: the 13.60 firmware row for a PS5 Pro with the backport (#21), its
  13.60 test sessions, and frame generation with PSSR left on (#36, in review).
- **[@ljk1291](https://github.com/ljk1291)**: LSFG with 10-bit (HDR) display buffers (#29, opt-in), and finding that
  `mvfg_spv.h` no longer matched `mvfg.comp` - the basis of the HDR packing fix.
- **[@hadobedo](https://github.com/hadobedo)**: the Lossless.dll-free 40 -> 120 build, base PS5 on 4.51 / 6.02 / 8.00
  and VI-Patch support (#19, in review), showing that packed HDR output is the correct one, and no `/data` file I/O on
  the worker thread (#93).
- **[@newHeath](https://github.com/newHeath)**: mvfg disocclusion and shadow tuning, the live near plane and render
  size, and the Zen 2 copy (#22, being evaluated).
- **[@XarquiZ](https://github.com/XarquiZ)**: base PS5 and 13.60 MVFG-only work and the early patcher (#24, in
  review).
- **[@emrankha97](https://github.com/emrankha97)**: PS5 Pro 13.60 backport support and the PSSR mode (#33, in
  review).
- **[@Dreh42](https://github.com/Dreh42)**: the base PS5 13.60 backport fingerprint and memory findings (#5).
- **[@Aznracer](https://github.com/Aznracer)**: 13.60 Pro tuning of the motion-vector resolve, a live tuning tool, and
  confirming packed HDR output on 13.60 (#34, in review).
- **[@Lilpez](https://github.com/Lilpez)** ([LPZ Framegen](https://github.com/Lilpez/LPZ-Framegen), GPL-3.0): the
  motion-blur-off patch as applied there, the launch-time GPU-memory cut approach and its base PS5 13.60 results, the
  Guard method behind the character guard, and ideas this project adopted (launcher, crash fallback, in-game menu).
- **[@arctco](https://github.com/arctco)**: AMD FidelityFX FSR 3.1 frame generation with HUD protection for this game,
  and the HUD-safe RCAS sharpening and colour / contrast pass (#128); exact UI masks with automatic UI-layer discovery,
  LSFG head fix (SDR + HDR), Optical Flow fallback on aliased MVs, launch resolution profiles, HDR HUD fixes, and
  Anti-Lag pre-input pacing (`antilag.inc`).
- **[@unsuns06](https://github.com/unsuns06)**: base PS5 on 5.50 and the vblank fit by vblank count (#100).
- **[@iliyanpetevpetrov](https://github.com/iliyanpetevpetrov)**: firmware 13.40 and waiting for the hook's result (#130).
- **[@emoose](https://github.com/emoose)**: payloads that name themselves, so a newer copy replaces an older one (#110).
- **[@dilalej](https://github.com/dilalej)**: the auto-launcher judging a frame-generation-OFF session correctly (#71).
- **[@leomars32012-cyber](https://github.com/leomars32012-cyber)**: the game-patch sites for motion blur (from their
  FPS unlocker; no code included).
- **[@ZiZc3](https://github.com/ZiZc3)** ([VI-Patch](https://github.com/ZiZc3/VI-Patch)): the "Skip intro logos"
  patch and the "Field of view" code (VI-Patch's view cave, `src/asm/fov.asm` + `fov_fp.asm`, GPL-3.0; its bytes as
  VI-Patch publishes them).
- **[@Kemerd](https://github.com/Kemerd)** ([Broadside-RT](https://github.com/Kemerd/Broadside-RT), GPL-3.0): the
  projection filter and widen rule the "Field of view" code is built on.
- **[@Eizovoid](https://github.com/Eizovoid)**: the "Close game fix" patch.
- **[@HSgod](https://github.com/HSgod)** ([ps5-fpsunlocker-gta6](https://github.com/HSgod/ps5-fpsunlocker-gta6),
  GPL-3.0): the "Dynamic weather" patch sites (its `weather_fix` and 181-cycle fix; no code included).
- **[@X1NONs](https://github.com/X1NONs)** ([PrefBar](https://github.com/X1NONs/PrefBar), GPL-3.0): how the stats
  overlay reads the temperatures, CPU use, GPU clock, fan and APU power (no code included).
- **[@illusionyy](https://github.com/illusionyy)** ([PS Patch System](https://github.com/illusionyy/ps-patch-system)):
  the 120 Hz output call that "120 Hz forced" makes, which the payload now makes itself.
