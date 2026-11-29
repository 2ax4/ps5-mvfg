#!/usr/bin/env python3
"""patch_lsfg_ring3.py - the game 40->120 (2026-11-28): LSFG's input frames become a ring of THREE images.

The chain kept the game's frames in a pair (frames[count % 2]): frame n's chain samples n-1 and n, so frame n+1 could
only be copied in once chain n had finished - and chain n runs behind the game's next frame, so the module's worker
copied frames late, 1/3 of them torn (HANDOFF item 41). With three, frame n+1 goes into the image chain n doesn't read,
the moment the game has rendered it.
  - lsfg_common.h: LsfgFrameRing = std::array<LsfgImage, 3>;
  - lsfg_chain.h: frames is a ring (Input(count) = frames[count % 3] follows from frames.size());
  - mipmaps: one descriptor set per frame image (3), slot = count % 3 (follows from descriptor_sets.size());
  - generate: per target, one set per current frame i (3): sampled (previous = (i + 2) % 3, current = i), chosen by
    count % 3 (follows from descriptor_sets.size()); its pool request grows from x2 to x3;
  - the descriptor pool gets headroom (64 -> 128 fixed sets, 4096 -> 8192 descriptors a type).
Run on the /tmp work copy after the other LSFG patches (setup.sh, G6_MULTIGEN=1). Anchors must match exactly once.
"""
import sys

TAG = "the game ring3"
S = "/tmp/lsfg-src/"


def patch(name, subs):
    path = S + name
    text = open(path).read()
    if TAG in text:
        print(f"{path}: already patched")
        return
    for old, new in subs:
        n = text.count(old)
        if n != 1:
            sys.exit(f"FAIL {path}: anchor matched {n}x:\n{old[:200]}")
        text = text.replace(old, new)
    open(path, "w").write(text)
    print(f"patched {path} ({len(subs)} edits)")


patch("lsfg_common.h", [
    ("using LsfgImagePair = std::array<LsfgImage, 2>;",
     "using LsfgImagePair = std::array<LsfgImage, 2>;\n"
     "/* " + TAG + ": the input frames - the one being copied in is never one the running chain samples */\n"
     "using LsfgFrameRing = std::array<LsfgImage, 3>;"),
])
patch("lsfg_common.cpp", [
    ("\tconstexpr u32 DESCRIPTORS_PER_TYPE = 4096;",
     "\tconstexpr u32 DESCRIPTORS_PER_TYPE = 8192; /* " + TAG + ": headroom for the third frame's sets */"),
])
patch("lsfg_chain.h", [
    ("    LsfgImagePair frames;", "    LsfgFrameRing frames; /* " + TAG + " */"),
])
patch("lsfg_chain.cpp", [
    ("constexpr u32 FIXED_DESCRIPTOR_SETS = 64;",
     "constexpr u32 FIXED_DESCRIPTOR_SETS = 128; /* " + TAG + ": headroom for the third frame's sets */"),
])
patch("lsfg_mipmaps.h", [
    ("                LsfgImagePair& frames, f32 flow_scale);",
     "                LsfgFrameRing& frames, f32 flow_scale); /* " + TAG + " */"),
    ("    LsfgImagePair* frames{};", "    LsfgFrameRing* frames{};"),
    ("    std::array<VkDescriptorSet, 2> descriptor_sets{};", "    std::array<VkDescriptorSet, 3> descriptor_sets{};"),
])
patch("lsfg_mipmaps.cpp", [
    ("DescriptorPool& descriptor_pool, LsfgImagePair& frames_,",
     "DescriptorPool& descriptor_pool, LsfgFrameRing& frames_, /* " + TAG + " */"),
])
patch("lsfg_generate.h", [
    ("DescriptorPool& descriptor_pool, LsfgImagePair& frames, LsfgImage& motion,",
     "DescriptorPool& descriptor_pool, LsfgFrameRing& frames, LsfgImage& motion, /* " + TAG + " */"),
    ("    LsfgImagePair* frames{};", "    LsfgFrameRing* frames{};"),
    ("        std::array<VkDescriptorSet, 2> descriptor_sets{};",
     "        std::array<VkDescriptorSet, 3> descriptor_sets{}; /* one per current frame of the ring */"),
])
patch("lsfg_generate.cpp", [
    ("LsfgImagePair& frames_, LsfgImage& motion_, LsfgImage& detail1_,",
     "LsfgFrameRing& frames_, LsfgImage& motion_, LsfgImage& detail1_, /* " + TAG + " */"),
    ("        LSFG_GENERATION_SLOTS * LSFG_MAX_TARGETS * 2, pass.SetLayout());",
     "        LSFG_GENERATION_SLOTS * LSFG_MAX_TARGETS * 3, pass.SetLayout());"),
    ("            .AddSampledImage((*frames)[1 - i])\n            .AddSampledImage((*frames)[i])",
     "            .AddSampledImage((*frames)[(i + 2) % 3]) /* the previous frame of the ring */\n"
     "            .AddSampledImage((*frames)[i])"),
])
