# Base PS5, firmware 4.50

One console, 2026-11-30. Raw firmware `0x04500005`, profile key `0x04500000`.
The user reports kstuff with ShadowMount, not etaHEN. This is a short run,
not broad compatibility or visual-quality validation; the profile keeps `tested = 0`.

## Read-only probes

Two launches passed the code fingerprint `f0dbef4206a1328c` and the empty-cave check.
The PSSR check was already patched and the active upscaler was the expected fallback.
Both observed the second allocator resolved at arm to `0x800209600`.
The first game closed during observation; the second completed 240 s with no allocator changes.
Leave `alloc2_fallback = 0`: the slot resolves at arm, and 13.00's `0x800299610`
is not one of the memory functions found on 4.50.

## Payload and setup

The loader was built from this checkout with the new profile, using SDK v0.50 and
`TESTER=1 VARIANT=120 SF_POOL_BYTES=0`. The module was extracted with `MODULE_FROM`
from the official v0.2 `baseps5.elf` (SHA-256
`3ae0f6fd8365401c4219da18319c978dd964a50e82d7e88cf337bb4505c9531a`).
This validates the released module with the new loader, not a fresh module build from current source.
The tested payload SHA-256 begins `1f784680`; its firmware row had `tested = 0`.
No DLL or extracted proprietary shaders are included here.

The base-console GPU memory patch was enabled through standalone PS Patch System.
The launch log confirms a 5212 MiB type-1 allocation and 914 MiB largest free run afterward.
Six display buffers were accepted (two game buffers plus four added); module loader returned 0.
The payload verified the user's Lossless Scaling 3.2.2.0 DLL.

## Session evidence

The attached text logs were collected while the game was running. At `elapsed_ms=229002`:

- `game_fps=29.9`, `gen_fps=59.4` (about 89.3 combined, not measured 120 FPS).
- Display refresh measured 119.88 Hz; two generated frames per real frame.
- Motion-vector generation ON and ready; 6824 generating blocks.
- `lastrc=0`, `submit_rc=0`, `bad=0`, `build_fails=0`.
- `marker_timeouts=0`, `label_timeouts=0`, `flip_retries=0`.
- 38 real-only frames, one fallback, five detected camera cuts; the hang log was empty.
- Upscaler input descriptors report 2560 x 1440. HDR and visual quality are not confirmed.

Longer play, additional launches, and visual feedback remain necessary before marking the profile tested.
