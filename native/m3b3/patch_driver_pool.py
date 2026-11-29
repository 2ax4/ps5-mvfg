#!/usr/bin/env python3
"""patch_driver_pool.py - the game 13.00: bump-allocate device memory from a pool the reghook maps early.

On 13.00 our injected spawned thread can only map ~32 MB of direct memory late (sceKernelMapDirectMemory
EAGAIN), while the reghook maps big regions early with no trouble. So the reghook pre-maps a large pool
(reg_shared.pool_base), the module hands it to the driver via ps5vk_gta6_set_pool(), and the driver's
device-memory allocator takes sub-ranges from that pool instead of calling the kernel late. A pool
sub-range is marked start=-2 so ps5vk_direct_mapping_destroy neither munmaps nor releases it.

v2 (2026-11-28, HANDOFF item 37): the WINDOW allocator (ps5vk_direct_mapping_create: shader code,
register/descriptor tables, push constants, the queue's buffers, everything shaders reach through
32-bit pointers combined with --address32-hi 2) takes a pool sub-range ONLY if it lies in the
high-word-2 window (ps5vk_address_range_valid); otherwise it falls back to the kernel as before the
pool. v1 served the window from the pool too, and the reghook maps the pool at 0x80'0200'0000, so the
first compute pipeline (LSFG resource 255, mipmaps) refused its code: "the shader code lies outside
the compiled 4 GiB window" -> VK_ERROR_UNKNOWN. Device memory (ps5vk_direct_mapping_create_device)
still comes from the pool wherever it is (48-bit addresses, ps5vk_gpu_range_valid).

Idempotent; upgrades a v1-patched file in place. Run in WSL:
  python3 -I patch_driver_pool.py ~/ps5hb-vk120/driver/ps5vk_direct_memory.c
"""
import os
import sys

path = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/ps5hb-vk120/driver/ps5vk_direct_memory.c")
text = open(path).read()
TAG = "the game (13.00 pool)"
TAG2 = "the game (13.00 pool v2: window allocations only from an in-window pool)"

V1_TAKE_SIG = "static bool ps5vk_gta6_pool_take(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)\n{\n"
V2_TAKE_SIG = ("static bool ps5vk_gta6_pool_take(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment,\n"
               "                                 bool window)\n{\n")
V1_BUMP = ("   if (off + bytes > g_gta6_pool_bytes) {\n"
           "      pthread_mutex_unlock(&g_gta6_pool_lock);\n"
           "      return false; /* pool exhausted: fall back to the kernel */\n"
           "   }\n")
V2_BUMP = V1_BUMP + (
           "   /* " + TAG2 + ": shaders reach window memory through 32-bit\n"
           "    * pointers with high word PS5VK_ADDRESS_HIGH_WORD, so a sub-range outside the window is no use\n"
           "    * there (the pool is mapped at 0x80'0200'0000): leave the pool untouched, the kernel maps it. */\n"
           "   if (window &&\n"
           "       !ps5vk_address_range_valid((uint64_t)(uintptr_t)((char *)g_gta6_pool_base + off), bytes)) {\n"
           "      pthread_mutex_unlock(&g_gta6_pool_lock);\n"
           "      return false;\n"
           "   }\n")
CREATE_FN = "ps5vk_direct_mapping_create(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)\n{\n"
DEVICE_FN = ("ps5vk_direct_mapping_create_device(struct ps5vk_direct_mapping *mapping, size_t bytes,\n"
             "                                   size_t alignment)\n{\n")
V1_CALL = "   if (ps5vk_gta6_pool_take(mapping, bytes, alignment))\n      return 0;\n"


def v2_call(window):
    return f"   if (ps5vk_gta6_pool_take(mapping, bytes, alignment, {'true' if window else 'false'}))\n      return 0;\n"


def upgrade_v1(text):
    """v1 -> v2: the window flag on the take helper and its two call sites."""
    for old, new, what in ((V1_TAKE_SIG, V2_TAKE_SIG, "take signature"), (V1_BUMP, V2_BUMP, "take bump"),
                           (CREATE_FN + V1_CALL, CREATE_FN + v2_call(True), "window call"),
                           (DEVICE_FN + V1_CALL, DEVICE_FN + v2_call(False), "device call")):
        if text.count(old) != 1:
            sys.exit(f"FAIL {path}: v1 {what} anchor matched {text.count(old)}x")
        text = text.replace(old, new)
    return text


if TAG2 in text:
    print(f"{path}: already patched (v2)")
    sys.exit(0)
if TAG in text:
    open(path, "w").write(upgrade_v1(text))
    print(f"patched {path}: pool v1 -> v2 (window allocations only from an in-window pool)")
    sys.exit(0)

# 1. the pool state + setter + take helper, inserted right before ps5vk_direct_mapping_create
anchor_create = "int32_t\nps5vk_direct_mapping_create(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)\n{"
pool_code = (
    "/* " + TAG + ": device memory is bump-allocated from a pool the reghook maps early (our injected\n"
    " * thread EAGAINs on late direct maps). A sub-range is start=-2: destroy leaves it to the pool. */\n"
    "static void *g_gta6_pool_base;\n"
    "static uint64_t g_gta6_pool_bytes;\n"
    "static uint64_t g_gta6_pool_used;\n"
    "static pthread_mutex_t g_gta6_pool_lock = PTHREAD_MUTEX_INITIALIZER;\n"
    "void ps5vk_gta6_set_pool(void *base, uint64_t bytes)\n"
    "{\n"
    "   pthread_mutex_lock(&g_gta6_pool_lock);\n"
    "   g_gta6_pool_base = base;\n"
    "   g_gta6_pool_bytes = bytes;\n"
    "   g_gta6_pool_used = 0;\n"
    "   pthread_mutex_unlock(&g_gta6_pool_lock);\n"
    "}\n"
    "static bool ps5vk_gta6_pool_take(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)\n"
    "{\n"
    "   if (g_gta6_pool_base == NULL)\n"
    "      return false;\n"
    "   const size_t a = alignment ? alignment : 1;\n"
    "   pthread_mutex_lock(&g_gta6_pool_lock);\n"
    "   const uint64_t off = (g_gta6_pool_used + (a - 1)) & ~(uint64_t)(a - 1);\n"
    "   if (off + bytes > g_gta6_pool_bytes) {\n"
    "      pthread_mutex_unlock(&g_gta6_pool_lock);\n"
    "      return false; /* pool exhausted: fall back to the kernel */\n"
    "   }\n"
    "   g_gta6_pool_used = off + bytes;\n"
    "   pthread_mutex_unlock(&g_gta6_pool_lock);\n"
    "   *mapping = (struct ps5vk_direct_mapping){\n"
    "      .start = -2, .bytes = bytes, .address = (char *)g_gta6_pool_base + off, .granule = 0, .granules = 0};\n"
    "   return true;\n"
    "}\n\n"
)
if text.count(anchor_create) != 1:
    sys.exit(f"FAIL {path}: create anchor matched {text.count(anchor_create)}x")
text = text.replace(anchor_create, pool_code + anchor_create)

# 2. take from the pool first, in BOTH mapping-create entry points
for fn in ("ps5vk_direct_mapping_create(struct ps5vk_direct_mapping *mapping, size_t bytes, size_t alignment)\n{\n",
           "ps5vk_direct_mapping_create_device(struct ps5vk_direct_mapping *mapping, size_t bytes,\n"
           "                                   size_t alignment)\n{\n"):
    if text.count(fn) != 1:
        sys.exit(f"FAIL {path}: fn-body anchor matched {text.count(fn)}x for {fn[:40]}")
    text = text.replace(fn, fn + "   if (ps5vk_gta6_pool_take(mapping, bytes, alignment))\n      return 0;\n")

# 3. destroy leaves a pool sub-range alone
anchor_destroy = "ps5vk_direct_mapping_destroy(struct ps5vk_direct_mapping *mapping)\n{\n"
if text.count(anchor_destroy) != 1:
    sys.exit(f"FAIL {path}: destroy anchor matched {text.count(anchor_destroy)}x")
text = text.replace(anchor_destroy, anchor_destroy +
                    "   if (mapping->start == -2) { /* " + TAG + ": borrowed from the pool */\n"
                    "      mapping->address = NULL;\n"
                    "      mapping->start = -1;\n"
                    "      return;\n"
                    "   }\n")

open(path, "w").write(upgrade_v1(text))
print(f"patched {path}: pool allocator v2 (ps5vk_gta6_set_pool + bump-take, window only in-window, + destroy guard)")
