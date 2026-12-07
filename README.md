<p align="center">
  <img src="docs/social-preview.png" alt="ps5-mvfg: frame generation for PS5 and PS5 Pro, 30 → 60 and 40 → 120 fps, with an in-game menu" width="100%">
</p>

<p align="center">
  <a href="https://github.com/Swordpdf/ps5-mvfg/releases/latest"><img src="https://img.shields.io/github/v/release/Swordpdf/ps5-mvfg?style=flat-square&color=ff2fd6&label=release" alt="Latest release"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--3.0-965aff?style=flat-square" alt="License: GPL-3.0"></a>
  <img src="https://img.shields.io/badge/PS5%20%C2%B7%20PS5%20Pro-jailbroken-2ee6ff?style=flat-square" alt="PS5 and PS5 Pro, jailbroken">
  <a href="https://github.com/Swordpdf/ps5-mvfg/actions/workflows/host-checks.yml"><img src="https://img.shields.io/github/actions/workflow/status/Swordpdf/ps5-mvfg/host-checks.yml?branch=main&style=flat-square&label=host%20tests" alt="Host tests"></a>
</p>

**ps5-mvfg** adds frame generation to a PS5 game on a jailbroken PS5 or PS5 Pro: **40 → 120 fps** on a 120 Hz screen,
**30 → 60** on a 60 Hz one. Its own generator, **MOTION**, builds the in-between frames from the game's own motion
vectors and depth, the same inputs FSR 3 and DLSS frame generation use. AMD's **FSR 3.1** frame interpolation and
**Lossless Scaling's LSFG** are one menu row away.

Everything is set from an in-game menu, nothing needs a PC after the first send, and the whole project is open source
under the GPL-3.0.

## Highlights

| Feature | What you get |
|---|---|
| ⚡ **Three generators, switched live** | **MOTION** (the game's motion vectors and depth), **FSR3** (AMD FidelityFX FSR 3.1 optical flow + frame interpolation) and **LSFG** (Lossless Scaling, with your own `Lossless.dll`). |
| ✦ **A clean picture where it counts** | The HUD and menus come from the real frame through exact masks of the game's own UI layer. The character guard keeps the player free of ghosting, and menus, pauses and camera cuts show real frames. |
| ☰ **An in-game menu** | **L1 + R1 + touchpad.** Presets, modes, sharpening and colour, upscaling and game patches, all while you play. |
| ▦ **Upscaling under your control** | On a Pro: PSSR at 35 % or the game's own TAA. Output 1440p or 4K, render 1440p / 1080p / 720p changed live, and texture detail that follows the render. |
| ⚙ **Game patches built in** | Frame rate and 120 Hz output, motion blur off, lighter shadows (more GPU time for frame generation), skip intro logos, the story-mode seasons or dynamic weather, field of view and the close-game fix, plus your own PS Patch System XML patches. No PS Patch System needed. |
| ★ **One file, any firmware** | One ELF for PS5 and PS5 Pro. A resident auto-launcher arms every launch, and a firmware without its own row runs the generic recipe. |
| ▤ **Stats overlay** | Real and total fps, CPU and GPU temperature, CPU use, GPU clock, fan and APU power. |

## How it works

<p align="center"><img src="docs/readme/how-it-works.png" alt="The game renders 40 real frames a second; frame generation builds two frames between each pair from the game's motion vectors and depth; the TV shows 120 frames a second" width="100%"></p>

The payload hooks two places in the game: the call that hands each frame to the display, and the upscaler call that
already receives the frame's **motion vectors and depth**. Each time the game finishes a frame, frame generation runs
as part of the game's own GPU work and paces the real and generated frames out evenly at 120 Hz (or 60).

**MOTION** moves both real frames along the game's motion vectors to the in-between moment and uses depth to decide
what is in front. Background that a moving object uncovers comes from the one real frame that shows it. The HUD,
menus and the player's own outline are kept from the real frame, so text stays sharp and nothing trails behind the
player. **FSR3** does the same job with AMD's optical flow, and **LSFG** with Lossless Scaling's, which needs no motion
vectors at all.

## The in-game menu

<p align="center"><img src="docs/readme/menu-pages.png" alt="The in-game menu's four pages: Main, Tuning, Upscaling and Game patches" width="88%"></p>

Hold **L1 + R1 and click the touchpad** to open it. Up / Down select, Left / Right / Cross change, Circle goes back.
Triangle / Square switch the menu's look between 11 styles (the footer names the one shown).
Every change is saved at once and kept for the next launch.

| Page | Rows |
|---|---|
| **Main** | Preset (`AUTO` / `QUALITY` (Pro) / `BALANCED` / `PERFORMANCE` / yours), Mode (`40→120`, `60→120`, `30→60`, `UNLOCKED`, `OFF`), Generator, Sharpness, Color & contrast |
| **Tuning** | HUD, UI masks, Scene changes, Character guard, LSFG flow scale, LSFG in HDR, Anti-Lag, Save as preset |
| **Upscaling** | Upscaler, Output (1440p / 4K), Render resolution, Texture detail, Keep after restart |
| **Game patches** | Overlay, Motion blur, Lighter shadows (`AUTO` / `ON` / `OFF`), Skip intro logos, Dynamic weather, Story Mode Weather Fix, Field of view, Auto-launch, Your XML patches |

A small banner in the top-right corner says when frame generation starts and when a resolution change is applied.

<img align="right" src="docs/readme/overlay.png" alt="The stats overlay: 40 real and 120 total fps, CPU 63 °C 47 %, GPU 71 °C 2230 MHz, fan 38 %, APU 186 W" width="320">

**Stats overlay** (Game patches > Overlay > `STATS`): real and total fps, CPU temperature and use, GPU temperature and
clock, fan duty and APU power, in the top-left corner. A warm reading turns amber, a hot one red.

<br clear="right">

## Getting started

**You need:**

- a jailbroken PS5 or PS5 Pro with an ELF loader on port 9021 (kstuff running);
- the game at version 01.002.001;
- your own `Lossless.dll` from Lossless Scaling 3.2.2.0 in `/data/ps5-lsfg/` (Lossless Scaling is a paid app, so it
  is not included: every player needs their own copy);
- if no logs show up in `/data/ps5-fg/logs/` after a launch, the game cannot reach `/data` on your setup: start
  ShadowMount+ first.

**Install:**

1. Download the latest **[release](https://github.com/Swordpdf/ps5-mvfg/releases/latest)**. Its notes say which file
   to send.
2. Close the game, then send the `.elf` to port 9021. It stays in the background and catches every launch until the
   console restarts.
3. Start the game and load your save. Frame generation starts once you are in the world, and the banner says
   **FRAME GEN ON**.
4. Open the menu with **L1 + R1 + touchpad**. A new install starts on the **AUTO** preset, which picks 40 → 120 on a
   Pro with a 120 Hz screen and 30 → 60 otherwise.

**Updating:** send the new file in place of the old one. Your settings, presets and XML patches are kept.

## Consoles and firmware

Any firmware runs: a firmware without its own row in `native/m2r/fw_profiles.h` gets the generic recipe, and the loader
log says it is untested. What decides whether a console has room is its free memory, not its firmware. On a base PS5
the payload makes the game's GPU block 1 GiB smaller by itself so frame generation fits.

| Console | Reported working |
|---|---|
| **PS5 Pro** | 11.60 · 13.00 · 13.40 · 13.60 |
| **PS5** (fat, slim) | 4.03 · 4.50 · 4.51 · 5.50 · 6.02 · 7.20 · 8.00 · 9.60 · 10.01 · 11.00 · 11.20 · 11.40 · 11.60 · 12.02 · 13.00 · 13.20 · 13.60 |

Our own test console is a PS5 Pro on 13.00. Patched copies of the game (backports, PSSR on or off) run too: every place
the payload writes is checked against the game's own bytes first and skipped if they differ.

## Settings, presets and problems

- **Presets:** built in and worked out for your console and screen. `AUTO` sets frame generation only. The others set
  the Upscaling page too:
  - PS5 Pro (upscaler and graphics apply at the next launch): `QUALITY` = PS5 PRO graphics, PSSR NATIVE, 30→60
    MOTION, sharpness MED, CINEMA grade; `BALANCED` = PS5 PRO graphics, PSSR 35%, MOTION, sharpness LOW;
    `PERFORMANCE` = PS5 graphics, PSSR 35%, FSR3, no sharpening (both 40→120 on a 120 Hz screen, else 30→60).
  - Base PS5 (applies at once; no `QUALITY`): `BALANCED` = the game's own 1440p (Upscaler OFF), 30→60 MOTION;
    `PERFORMANCE` = GAME TAA from 1080p to 1440p (Keep after restart ON), 30→60 FSR3. Neither sharpens.

  Save your own from the Tuning page, or write them as text files in `/data/ps5-fg/presets/`:
  ```
  name=Night drive
  mode=40-120          # 40-120 | 60-120 | 30-60 | unlocked | off
  generator=fsr3       # motion | lsfg | fsr3
  sharpness=med        # off | low | med | high
  color=cinema         # off | subtle | vivid | cinema
  ```
- **Everything in one folder:** `/data/ps5-fg/` - `settings.txt`, `report.zip`, and `switches/`, `patches/`,
  `presets/`, `logs/`, `state/`, `cache/`, `captures/`. An install from before December 2026 (loose `/data/ps5-fg-*`,
  `/data/ps5-framegen-logs`) is moved in by itself at the first start, settings kept; `Lossless.dll` stays in
  `/data/ps5-lsfg`.
- **All settings in one file:** `/data/ps5-fg/settings.txt` lists every switch, grouped, with a few words on each.
  Edit it over FTP if you prefer that to the menu.
- **Your own XML patches:** PS Patch System XML files in `/data/ps5-fg/patches/` (and the PS Patch System's own
  file) show up on the menu's **Your XML patches** page. An entry is applied whole or not at all, and never over the
  mod's own code.
- **FM radio mod:** [mastersword64](https://github.com/mastersword64)'s in-game radio shows its panel and
  now-playing widget through this build, and its controls work (the game gets no buttons while its panel is open). On
  when the radio's own folder is in `/data` at game start (it makes it on its first run): about 10 MiB more memory.
- **Something wrong?** Close the game and send `/data/ps5-fg/report.zip` with your console, firmware and mode. It holds
  the session's logs and your settings, nothing else.

## Built-in game patches

| Patch | What it does | Thanks to |
|---|---|---|
| Frame rate, 120 Hz output | The game's frame step for 40, 60 or unlocked, and 120 Hz output (the Mode row) | illusionyy (the 120 Hz call) |
| Motion blur off | No blur smearing what frame generation interpolates | leomars32012-cyber, Lilpez |
| Lighter shadows | Simpler shadows and fog (volumetrics): GPU time for frame generation. `AUTO`: on by itself on a base PS5, off on a Pro; next launch | Lilpez (LPZ Framegen), Roospi22 |
| Skip intro logos | Straight to the title screen | ZiZc3 |
| Dynamic weather | Rain, clouds and storms again: the weather picks from all 181 of the game's cycles (experimental) | HSgod, arctco |
| Story Mode Weather Fix | The season follows the story chapter (winter, spring, summer, autumn) instead of winter all game; one weather patch at a time | ZiZc3, TaPiOn-, idarius |
| Field of view | A 10-40 % wider third-person view; first person as shipped | ZiZc3, Kemerd |
| Close game fix | No hang (CE-108255-1) closing the game after a save; on by default | Eizovoid |
| GPU memory -1 GiB | Room for frame generation on a base PS5, or beside PSSR on a Pro (automatic) | Lilpez (the approach), artjsalina5 |
| PSSR at 35 % | PSSR's own settings tuned for frame generation on a Pro | bsk193 |

## Building

See **[BUILD.md](BUILD.md)**. In short: a Linux or WSL shell (macOS works too), a PS5 payload SDK with its LLVM
toolchain, the Vulkan headers, and your own `Lossless.dll`, which the build reads the LSFG shaders from.

| Folder | What is in it |
|---|---|
| `native/one/` | the one-file payload: launch, game patches, settings |
| `native/auto/` | the auto-launcher that stays resident and arms every launch |
| `native/m3b3/` | the in-game module: frame generation (`mvfg.comp`), FSR3, LSFG, the menu |
| `native/m2r/`, `native/m3b2/` | the launch-time injector, firmware rows, and the loader's shared parts |
| `driver/` | the PS5 Vulkan driver the module links (GPL-3.0, Mihawk-99) |
| `third_party/lsfg-vk/` | the Lossless Scaling frame-generation backend (GPL-3.0, lsfg-vk + Eden Emulator Project) |
| `patches/` | the game patches as a PS Patch System XML file, and the script that builds them in |

**How it works in detail**, what is tied to the game and the firmware, and every switch behind the menu:
**[docs/technical.md](docs/technical.md)**. FSR3: [docs/fsr3.md](docs/fsr3.md).

Not included: `Lossless.dll` (each player needs their own copy), builds, frame captures.

## Contributors

This project is built on its contributors' work. Thank you:

- **[@bsk193](https://github.com/bsk193)**: 11.60 support, the per-firmware profiles, the "PSSR off" patch and the
  firmware probe (#4); the 11.60 Pro pacing fix (#92); PSSR at 35 % with frame generation (#164); the Pro's TAA mode
  with a clean L3 + R3, the status banner, `settings.txt` and `report.zip` (#188).
- **[@hadobedo](https://github.com/hadobedo)**: one ELF for every console and the Auto-launch row (#124), frame-rate
  modes that apply at once (#167, #168), the refresh-rate fix (#166), the HDR format veto (#42), FSR3 priming (#158),
  Keep after restart, sharpening once in HDR (#185), Mode OFF without a copy (#186), no `/data` I/O on the worker
  (#93), and showing that packed HDR output is the correct one.
- **[@arctco](https://github.com/arctco)**: AMD FidelityFX FSR 3.1 frame generation with HUD protection and the
  HUD-safe sharpening and colour pass (#128); exact UI masks, the LSFG head fix, the optical-flow fallback and HDR HUD
  fixes (#153); Anti-Lag and the weather 181-cycle fix (#178); FSR3 quality work and a PC replay of its shaders (#182).
- **[@ljk1291](https://github.com/ljk1291)**: LSFG with 10-bit (HDR) buffers (#29); the live render resolution and
  4K output (#157); the heat-haze fix after a live change (#194) and texture detail that follows the render (#195).
- **[@VibePorter](https://github.com/VibePorter)**: exact UI masks from the game's own UI layer (#138) and UI motion
  for prompts and markers (#163).
- **[@emoose](https://github.com/emoose)**: payloads that name themselves (#110); thin objects in front of the sky
  (#107); the character's double on camera turns (#123); UI masks after a resolution change (#183).
- **[@idarius](https://github.com/idarius)**: the 13.60 Pro row (#21) and its test sessions, frame generation with
  PSSR left on (#36), MOTION's shader optimised (#141), and the stock 13.60 work (#196).
- **[@dr00tb](https://github.com/dr00tb)**: HDR output (#8), the reproducible toolchain (#9), launch diagnostics
  (#10), probe labels (#11), the scrub check (#12), and the PSSR-check research (#7).
- **[@thenayr](https://github.com/thenayr)**: following the game's display buffers across re-registrations (#25),
  HUD boxes only while the minimap or compass is on screen (#27), and 13.60 with the stock game (#26).
- **[@holdmysocks](https://github.com/holdmysocks)**: the runtime PSSR + fallback upscaler hooks (#73), and the
  occlusion and edge rules for motion vectors (#75).
- **[@dilalej](https://github.com/dilalej)**: the host tests and CI (#55, #57-#61), isolated shader builds (#54), the
  test report form (#52), and the auto-launcher judging an OFF session correctly (#71).
- **[@illusionyy](https://github.com/illusionyy)** ([PS Patch System](https://github.com/illusionyy/ps-patch-system)):
  the 120 Hz output call the Mode row makes, and writing into the game one page at a time on 13.60 (#196).
- **[@matteobakalli](https://github.com/matteobakalli)**: the base PS5 12.02 row and the macOS build fixes (#187).
- **[@syedshaazam6-dev](https://github.com/syedshaazam6-dev)**: keeping clear of the PS Patch System's padding
  lines (#161).
- **[@XarquiZ](https://github.com/XarquiZ)**: the macOS toolchain (#51), and base PS5 / 13.60 MOTION-only work and the
  early patcher (#24).
- **[@artjsalina5](https://github.com/artjsalina5)**: the base PS5 11.40 results and docs (#6), the base PS5 row,
  GPU memory -1 GiB and the built-in FPS counter (from #15).
- **[@newHeath](https://github.com/newHeath)**: disocclusion and shadow tuning, the live near plane and render size,
  and the Zen 2 copy (#22).
- **[@unsuns06](https://github.com/unsuns06)**: base PS5 on 5.50 and the vblank fit (#100).
- **[@iliyanpetevpetrov](https://github.com/iliyanpetevpetrov)**: firmware 13.40 and waiting for the hook's result
  (#130).
- **[@Aznracer](https://github.com/Aznracer)**: 13.60 Pro tuning and packed HDR on 13.60 (#34); FSR3 on the 13.60 Pro
  in HDR (#145): MOTION's shadow hold in FSR3, the re-light around the car, the road behind the car at speed, the
  phone and vehicle stats panels, the compass bar and subtitles, and the SW HDR resolve built only when needed.
- **[@JMUtechnologies](https://github.com/JMUtechnologies)** (4.50, #53), **[@Alez36](https://github.com/Alez36)**
  (base PS5 13.60 report, #56), **[@Dreh42](https://github.com/Dreh42)** (base PS5 13.60 memory findings, #5) and
  **[@emrankha97](https://github.com/emrankha97)** (13.60 Pro with PSSR, #33).
- **[@Lilpez](https://github.com/Lilpez)** ([LPZ Framegen](https://github.com/Lilpez/LPZ-Framegen), GPL-3.0): the
  motion-blur-off patch as applied there, the "Lighter shadows" patch sites (its GFX_FIX), the launch-time GPU-memory
  cut and its base PS5 13.60 results, the Guard method behind the character guard, and ideas this project adopted
  (launcher, crash fallback, in-game menu).
- **[@Roospi22](https://github.com/Roospi22)**: the "Lighter shadows and volumetrics" game patch, on by itself on a
  base PS5 (#170, from LPZ Framegen's GFX_FIX).
- **[@ZiZc3](https://github.com/ZiZc3)** ([VI-Patch](https://github.com/ZiZc3/VI-Patch), GPL-3.0): the "Skip intro
  logos" patch, the "Field of view" code (VI-Patch's view cave) and the "Story Mode Weather Fix" (VI-Patch's Weather
  fix 3.3 with TaPiOn-'s chapter findings and idarius), their bytes as VI-Patch publishes them.
- **[@Kemerd](https://github.com/Kemerd)** ([Broadside-RT](https://github.com/Kemerd/Broadside-RT), GPL-3.0): the
  projection filter and widen rule the "Field of view" code is built on.
- **[@HSgod](https://github.com/HSgod)** (GPL-3.0): the "Dynamic weather" patch sites (its weather fix and 181-cycle
  fix; no code included).
- **[@Eizovoid](https://github.com/Eizovoid)**: the "Close game fix" patch.
- **[@leomars32012-cyber](https://github.com/leomars32012-cyber)**: the game-patch sites for motion blur (no code
  included).
- **[@mastersword64](https://github.com/mastersword64)** (FM radio mod, GPL-3.0): the shared block its overlay and
  pad go through, in its layout (no code included).
- **[@X1NONs](https://github.com/X1NONs)** ([PrefBar](https://github.com/X1NONs/PrefBar), GPL-3.0): how the stats
  overlay reads the console's sensors (no code included).
- **Tombons** (Discord): the base PS5 L3 + R3 findings behind the automatic fix there.
- Everyone testing in the Discord: your logs and captures made every release better.

## License

**GPL-3.0-or-later** (see [LICENSE](LICENSE)). The payload links the GPL-3.0 PS5 Vulkan driver in `driver/`
(Copyright (C) 2026 Mihawk-99), so the whole work is GPL-3.0. Menu text: DejaVu Sans
([license](third_party/dejavu-fonts/LICENSE)).
