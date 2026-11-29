#!/usr/bin/env python3
"""patch_driver_gta6flags.py - the game 40->120 (2026-11-28): two device switches the module can flip live.

the game's process ignores setenv/getenv, so ps5vk's PS5VK_* switches and its live flag files (PS5VK_LIVE_DIR)
are out of reach. This adds one exported function, next to ps5vk_debug_compute_barrier:
    void ps5vk_gta6_set_flags(VkDevice device, uint32_t flags)
  bit 0: step_suspend_off - no sceAgcSuspendPoint after each submission step (ps5vk_private.h: PCSX2 found it
         held submissions until the next flip on the Pro; the game's own frames pass suspend points, and our
         per-step ones run inside the game's process - the A/B is the point);
  bit 1: compute_barrier_off - no in-stream barrier after each compute dispatch (affects dispatches recorded
         from then on; item 13: it is what keeps the generated frames from warping where things move).
The module (loop_label_multi.inc) maps /data/gta6-fg-nosuspend and /data/gta6-fg-nobarrier onto it.

Idempotent. Run in WSL:  python3 -I patch_driver_gta6flags.py ~/ps5hb-vk120/driver/ps5vk_queue.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_queue.c")
text = open(path).read()
TAG = "the game (live device switches)"
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)
anchor = ("const uint32_t *\n"
          "ps5vk_debug_last_submission(VkDevice _device, uint32_t *dwords)\n")
if text.count(anchor) != 1:
    sys.exit(f"FAIL {path}: anchor matched {text.count(anchor)}x")
code = (
    "/* " + TAG + ": the title ignores PS5VK_* environment variables and the live flag files, so the\n"
    " * module sets these itself (patch_driver_gta6flags.py): bit 0 = no suspend point after each submission\n"
    " * step, bit 1 = no in-stream barrier after each compute dispatch (dispatches recorded from now on). */\n"
    "void\n"
    "ps5vk_gta6_set_flags(VkDevice _device, uint32_t flags)\n"
    "{\n"
    "   VK_FROM_HANDLE(ps5vk_device, device, _device);\n"
    "   if (device == NULL)\n"
    "      return;\n"
    "   device->step_suspend_off = (flags & 1u) != 0;\n"
    "   device->compute_barrier_off = (flags & 2u) != 0;\n"
    "}\n\n"
)
open(path, "w").write(text.replace(anchor, code + anchor))
print(f"patched {path}: ps5vk_gta6_set_flags (step_suspend_off, compute_barrier_off)")
