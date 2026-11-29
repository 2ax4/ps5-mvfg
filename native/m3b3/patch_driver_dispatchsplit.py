#!/usr/bin/env python3
"""patch_driver_dispatchsplit.py - the game M3d bisect: end a submission step after EVERY compute
dispatch (driver/ps5vk_compute.c, ps5vk_dispatch), so the queue runs each dispatch as its own
step with its own completion marker. The LSFG chain's 34 dispatches then become 34 steps, and
a hang dump's "hung step: index N" names the one dispatch that never completes; its table
chunk names that pass's resources.

Side effect worth knowing when reading the result: the marker wait between steps also orders
the passes like a full barrier. If the chain stops hanging with this patch, the hang was an
ordering/synchronization problem between dispatches rather than one pass's resources.

Idempotent (skips if already applied). Run in WSL:
  python3 -I patch_driver_dispatchsplit.py ~/ps5hb-vk120/driver/ps5vk_compute.c
"""
import os
import sys

args = [a for a in sys.argv[1:] if a != "--revert"]
path = args[0] if args else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_compute.c")
text = open(path).read()
TAG = "the game bring-up (M3d bisect)"
BLOCK = (
    "   /* " + TAG + ": every dispatch ends its own step, so a hang\n"
    "    * dump's \"hung step: index N\" names the one dispatch that never completes. The\n"
    "    * queue's marker wait after each step also orders the passes like a full barrier. */\n"
    "   (void)ps5vk_cmd_buffer_split(cmd_buffer, false, PS5VK_SPLIT_COMPUTE);\n"
)
if "--revert" in sys.argv:
    # take the split back out (the diagnostic is done: run 220429 named the hung pass)
    n = text.count(BLOCK)
    if n == 0:
        print(f"{path}: not patched, nothing to revert")
        sys.exit(0)
    if n != 1:
        sys.exit(f"FAIL {path}: the split block matched {n}x")
    open(path, "w").write(text.replace(BLOCK, ""))
    print(f"reverted {path}: no forced split after each dispatch")
    sys.exit(0)
if TAG in text:
    print(f"{path}: already patched")
    sys.exit(0)

anchor = (
    "         device->compute_barriers++;\n"
    "      }\n"
    "   }\n"
    "}\n"
    "\n"
    "VKAPI_ATTR void VKAPI_CALL\n"
    "ps5vk_CmdDispatch("
)
n = text.count(anchor)
if n != 1:
    sys.exit(f"FAIL {path}: anchor matched {n}x")
replacement = (
    "         device->compute_barriers++;\n"
    "      }\n"
    "   }\n"
    "   /* " + TAG + ": every dispatch ends its own step, so a hang\n"
    "    * dump's \"hung step: index N\" names the one dispatch that never completes. The\n"
    "    * queue's marker wait after each step also orders the passes like a full barrier. */\n"
    "   (void)ps5vk_cmd_buffer_split(cmd_buffer, false, PS5VK_SPLIT_COMPUTE);\n"
    "}\n"
    "\n"
    "VKAPI_ATTR void VKAPI_CALL\n"
    "ps5vk_CmdDispatch("
)
text = text.replace(anchor, replacement)
open(path, "w").write(text)
print(f"patched {path}: a submission split after every dispatch")
