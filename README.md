# ps5-mvfg

Frame generation injected into a PS5 game on a jailbroken PS5 Pro: 40 -> 120 fps with its own motion-vector frame
generation (the game's motion vectors and depth, like FSR 3 / DLSS frame generation), and 30 -> 60 with Lossless
Scaling's frame generation. Private research code.

- `MVFG-DESIGN.md` - the motion-vector frame generation design.
- `native/one/` - the one-file payload (`build.sh`: `VARIANT=120|60`, `TESTER=1`).
- `native/m3b3/` - the in-game module (frame generation, `mvfg.comp`) and its loader `m3b3c.c`.
- `native/m2r/` - the launch-time injector; `native/m3b2/` - the loader's shared structs and in-game blobs.
- `native/tool/` - ps5-native-tool (the module link step); `native/tools/` - PC-side tools.
- `tester-package/` - the readme and scripts for testers (the payloads themselves are built, not stored).

## What is tied to the game

Built and tested against one title so far (PPSA38500). Moving to another game means finding these again:

- **The hooks' addresses** - the display-buffer registration hook and its code cave (`native/m2r/m2inj.c`), the
  flip hook (`native/m3b3/m3b3c.c`), the upscaler call the motion vectors and depth are read from
  (`native/m3b3/mvview.inc`), the world-wait stub and the code fingerprint (`native/one/gta6fg.c`,
  `native/one/fingerprint.h` from `native/tools/eboot_fingerprint.py`), and the title ID.
- **The motion-vector frame generation's calibration** (`native/m3b3/mvfg.comp`): the motion-vector convention and
  scale, the depth model (reversed-Z, near/far), and the fixed HUD rectangles.
- **Where motion vectors exist at all:** a game without an upscaler that takes them needs another source (or the
  Lossless Scaling path, which needs only the flip hook).

Not tied to the game: the Vulkan driver, the Lossless Scaling port, the frame pacing and the presentation loop.

Not included: Lossless.dll (a paid app - each user needs their own copy), builds, frame captures, working notes.
