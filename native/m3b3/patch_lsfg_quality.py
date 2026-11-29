#!/usr/bin/env python3
"""patch_lsfg_quality.py - the game (2026-11-28): LSFG 3.1's QUALITY shader set in place of the performance set.

The performance set (what the port ran so far) keeps two channels where the quality set keeps four, through alpha,
beta, gamma and delta; mipmaps and generate are the same shaders in both (lsfg-vk v1.0.0, framegen/v3.1_src vs
v3.1p_src). The quality shaders are in the owner's Lossless.dll as native FP16 SPIR-V at lsfg-vk's ids + 49 (306..328),
the same offset the port already reads the performance set at (329..351) - checked with native/tools/lsfg_dll_ids.py:
every module's bindings match the layouts below.
  - lsfg_quality/lsfg_{alpha,gamma,delta}.{h,cpp} replace the port's (no other patch touches them);
  - lsfg_common.h: LsfgImageQuad, and LsfgImageHistory (alpha's outputs, what beta/gamma/delta sample) is four wide;
  - lsfg_beta.cpp: the quality ids, beta[0] samples 12 images (3 history slots x 4);
  - lossless_dll.h: the QualityShader ids; lossless_dll.cpp: the ids read from the DLL are 257..279 (+ 255, 256).
Run on the /tmp work copy LAST, after the other LSFG patches (setup.sh, G6_LSFG_QUALITY=1). Anchors must match once.
"""
import os
import shutil
import sys

TAG = "the game quality"
S = "/tmp/lsfg-src/"
HERE = os.path.dirname(os.path.abspath(__file__))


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


for name in ("lsfg_alpha.h", "lsfg_alpha.cpp", "lsfg_gamma.h", "lsfg_gamma.cpp", "lsfg_delta.h", "lsfg_delta.cpp"):
    shutil.copyfile(os.path.join(HERE, "lsfg_quality", name), S + name)
    print(f"replaced {S + name}")

patch("lsfg_common.h", [
    ("using LsfgImagePair = std::array<LsfgImage, 2>;",
     "using LsfgImagePair = std::array<LsfgImage, 2>;\n"
     "using LsfgImageQuad = std::array<LsfgImage, 4>; /* " + TAG + " */"),
    ("using LsfgImageHistory = std::array<LsfgImagePair, LSFG_HISTORY_SLOTS>;",
     "using LsfgImageHistory = std::array<LsfgImageQuad, LSFG_HISTORY_SLOTS>; /* " + TAG + ": alpha's four outputs */"),
])
patch("lsfg_beta.cpp", [
    ("    using namespace PerformanceShader;", "    using namespace QualityShader; /* " + TAG + " */"),
    ("{6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}", "{12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE}"),
])
patch("lossless_dll.h", [
    ("} // namespace PerformanceShader\n",
     "} // namespace PerformanceShader\n"
     "\n"
     "/* " + TAG + ": LSFG 3.1's quality set (lsfg-vk v1.0.0 src/extract/extract.cpp), read at these ids + 49 too */\n"
     "namespace QualityShader\n"
     "{\n"
     "\tconstexpr u32 MIPMAPS = 255;\n"
     "\tconstexpr u32 GENERATE = 256;\n"
     "\tconstexpr std::array<u32, 4> ALPHA{267, 268, 269, 270};\n"
     "\tconstexpr std::array<u32, 5> BETA{275, 276, 277, 278, 279};\n"
     "\tconstexpr std::array<u32, 5> GAMMA{257, 259, 260, 261, 262};\n"
     "\tconstexpr std::array<u32, 10> DELTA{257, 263, 264, 265, 266, 258, 271, 272, 273, 274};\n"
     "} // namespace QualityShader\n"),
])
patch("lossless_dll.cpp", [
    ("\tconstexpr u32 PERFORMANCE_SHADER_ID_FIRST = 280;",
     "\tconstexpr u32 PERFORMANCE_SHADER_ID_FIRST = 257; /* " + TAG + ": the quality set's 257..279 */"),
    ("\tconstexpr u32 PERFORMANCE_SHADER_ID_LAST = 302;", "\tconstexpr u32 PERFORMANCE_SHADER_ID_LAST = 279;"),
])
