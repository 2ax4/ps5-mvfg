# Base PS5 on firmware 13.60 — frame generation results

Tested on a base PS5 (Fat, not a Pro) running firmware **13.60** (`0x13600007`) with game build `PPSA38500` `01.002.001`
(EUR). The console's backport leaves the PSSR availability check alone (`86817823e4ec3798`), and the console runs
OnionHEN without PS Patch System XMLs loaded.

With both patches (`PSSR off` + `GPU memory -1 GiB`) applied at launch via `pssroff.elf` and `baseps5.elf` (v0.2
module with the `13.60` firmware row from `main`), the game launches and runs frame generation at 60 Hz (`30 → 60`).

## Results

All rates are the module's own telemetry (`/data/ps5-lsfg-run.txt`); display output was not measured separately.

| Build | Output | Length | Game fps | Generated fps | Generated frames | Notes |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| `baseps5.elf` (v0.2 module + `13.60` loader) | 60 Hz (LSFG) | 428.5 s | 30.0 | 30.0 | 12,835 | 12,840 flips, 0 build_fails, 0 marker/guard/label timeouts, 0 fallbacks |

## Key observations on Base PS5 (13.60)

1. **Without `GPU memory -1 GiB`:**
   - With `NBUF=4`: `game alloc #0: 6236 MiB (0x185c00000) -> rc 0x80020023; then largest free run 6126 MiB` (short by 110 MiB).
   - With `NBUF=2`: `game alloc #0: 6236 MiB (0x185c00000) -> rc 0x80020023; then largest free run 6190 MiB` (32 MiB per buffer, still short by 46 MiB).
2. **With `GPU memory -1 GiB` (all 10 sites patched to `0x145c00000` / `5212 MiB`):**
   - `game alloc #0: 5212 MiB (0x145c00000) type 1 in [0, 0x309600000) -> rc 0 phys 0x18a800000; then largest free run 914 MiB at 0x2d0400000 (rc 0)`.
3. **Without PS Patch System (OnionHEN):**
   - Adding the 10 `GPU memory -1 GiB` writes to `native/patch/pssroff.c` (alongside `eboot+0x8f67550 -> 31 c0 c3`) allows Base PS5 consoles without XML patch support to apply both patches at launch cleanly (`10/10` sites verified).
4. **Firmware row (`13.60`):**
   - `v0.2` prebuilt `baseps5.elf` did not yet include the `13.60` row in `fw_profiles.h`; rebuilding the loader from `main` (which includes PR #21's `13.60` row) with `MODULE_FROM=baseps5.elf` works out of the box.
