#!/usr/bin/env python3
"""patch_lsfg_multigen.py - the game 40->120 (2026-11-28): TWO generated frames per real frame, in TWO output sets.

The chain already supports up to 3 generations per frame (lsfg_common.h LSFG_MAX_GENERATIONS, a slot per
(generation_count, generation), timestamp (g+1)/(count+1)) and several targets per slot (LSFG_MAX_TARGETS, the
`target` index of SetTarget/DispatchGeneration); PS5SX2's backend used one generation and one target. This adds:
  - four output images: set t (0, 1) x generation g (0, 1), each like the original one (storage + sampled + tiled
    + host-visible, so the module copies it out with a plain streaming copy);
  - targets for both counts and both sets: count 1 -> out[t][0] (t = 1/2); count 2 -> out[t][0], out[t][1]
    (t = 1/3, 2/3), so the module can switch between 30->60 and 40->120 at run time;
  - Record(cmd, gens, target) (Record(cmd) = (cmd, 1, 0), Record(cmd, gens) = (cmd, gens, 0)) and
    OutputImage/OutputMapped(g, target). The module's pipeline writes set (n & 1) for frame n while it
    presents frame n-1 from the other set (loop_label_multi.inc).

Run AFTER patch_lsfg_host.py and patch_lsfg_output_tiled.py on the /tmp work copy (setup.sh does, when
G6_MULTIGEN=1). Anchors must match exactly once.
"""
import sys

H = "/tmp/lsfg-src/lsfg_backend.h"
C = "/tmp/lsfg-src/lsfg_backend.cpp"
TAG = "the game 40->120"
OUT_ARGS = ("m_device, extent, kOutputFormat,\n"
            "\t\t\tVK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |\n"
            "\t\t\t\tVK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, true")


def patch(path, subs):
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


patch(H, [
    ("\tVkImage OutputImage() const;\n"
     "\tvoid* FrameMapped() const;  /* the game: the current frame image's CPU mapping */\n"
     "\tvoid* OutputMapped() const; /* the game: the output image's CPU mapping */",
     "\tVkImage OutputImage() const;\n"
     "\tvoid* FrameMapped() const;  /* the game: the current frame image's CPU mapping */\n"
     "\tvoid* OutputMapped() const; /* the game: the output image's CPU mapping */\n"
     "\t/* " + TAG + ": generation g's output (0 or 1) in output set `target` (0 or 1), and its CPU mapping */\n"
     "\tVkImage OutputImage(u32 g, u32 target = 0) const;\n"
     "\tvoid* OutputMapped(u32 g, u32 target = 0) const;"),
    ("\tbool Record(VkCommandBuffer cmd);",
     "\tbool Record(VkCommandBuffer cmd);\n"
     "\t/* " + TAG + ": gens generated frames (1: t = 1/2; 2: t = 1/3, 2/3) into output set `target` */\n"
     "\tbool Record(VkCommandBuffer cmd, u32 gens, u32 target = 0);"),
    ("\tstd::unique_ptr<LsfgImage> m_output;",
     "\tstd::unique_ptr<LsfgImage> m_output;\n"
     "\t/* " + TAG + ": [set][generation]; [0][0] is m_output */\n"
     "\tstd::unique_ptr<LsfgImage> m_outs[2][2];\n"
     "\tconst LsfgImage* Out(u32 g, u32 target) const;"),
])

patch(C, [
    # the other three outputs, made exactly like the first, and the targets for both counts and both sets
    ("\tif (m_device.Ok())\n"
     "\t\tm_chain->SetTarget(m_device, 1, 0, 0, m_output->View());",
     "\t/* " + TAG + ": outputs [set t][generation g]; [0][0] is m_output. Targets: count 1 (t = 1/2) -> [t][0];\n"
     "\t * count 2 (t = 1/3, 2/3) -> [t][0], [t][1] */\n"
     "\tfor (u32 t = 0; t < 2 && m_device.Ok(); ++t)\n"
     "\t\tfor (u32 g = 0; g < 2 && m_device.Ok(); ++g)\n"
     "\t\t\tif (t != 0 || g != 0)\n"
     "\t\t\t\tm_outs[t][g] = std::make_unique<LsfgImage>(" + OUT_ARGS + ");\n"
     "\tif (m_device.Ok())\n"
     "\t\tfor (u32 t = 0; t < 2; ++t)\n"
     "\t\t{\n"
     "\t\t\tm_chain->SetTarget(m_device, 1, 0, t, Out(0, t)->View());\n"
     "\t\t\tm_chain->SetTarget(m_device, 2, 0, t, Out(0, t)->View());\n"
     "\t\t\tm_chain->SetTarget(m_device, 2, 1, t, Out(1, t)->View());\n"
     "\t\t}"),
    ("void Backend::Destroy()\n{\n\tm_chain.reset();\n\tm_output.reset();",
     "void Backend::Destroy()\n{\n\tm_chain.reset();\n\tm_output.reset();\n"
     "\tfor (auto& set : m_outs)\n\t\tfor (auto& o : set)\n\t\t\to.reset();"),
    ("void* Backend::OutputMapped() const\n{\n\treturn m_output ? m_output->Mapped() : nullptr;\n}",
     "void* Backend::OutputMapped() const\n{\n\treturn m_output ? m_output->Mapped() : nullptr;\n}\n\n"
     "/* " + TAG + " */\n"
     "const LsfgImage* Backend::Out(u32 g, u32 target) const\n"
     "{\n"
     "\tif (g > 1 || target > 1)\n"
     "\t\treturn nullptr;\n"
     "\treturn g == 0 && target == 0 ? m_output.get() : m_outs[target][g].get();\n"
     "}\n\n"
     "VkImage Backend::OutputImage(u32 g, u32 target) const\n"
     "{\n"
     "\tconst LsfgImage* const o = Out(g, target);\n"
     "\treturn o ? o->Handle() : VK_NULL_HANDLE;\n"
     "}\n\n"
     "void* Backend::OutputMapped(u32 g, u32 target) const\n"
     "{\n"
     "\tconst LsfgImage* const o = Out(g, target);\n"
     "\treturn o ? o->Mapped() : nullptr;\n"
     "}"),
    # Record(cmd) becomes Record(cmd, 1, 0); Record(cmd, gens, target) runs one DispatchGeneration per generation
    ("bool Backend::Record(VkCommandBuffer cmd)\n{\n\tif (!m_chain)\n\t\treturn false;",
     "bool Backend::Record(VkCommandBuffer cmd)\n{\n\treturn Record(cmd, 1, 0);\n}\n\n"
     "bool Backend::Record(VkCommandBuffer cmd, u32 gens, u32 target)\n{\n\tif (!m_chain)\n\t\treturn false;\n"
     "\t/* " + TAG + " */\n"
     "\tif (target > 1 || !Out(0, target))\n\t\ttarget = 0;\n"
     "\tif (gens < 1 || gens > 2 || (gens == 2 && !Out(1, target)))\n\t\tgens = 1;"),
    ("\tm_chain->DispatchGeneration(cmdbuf, count, 1, 0, 0, m_output->Handle(), m_output->Extent());\n"
     "\tm_output->SetLayout(VK_IMAGE_LAYOUT_GENERAL);",
     "\t/* " + TAG + ": one dispatch per generation (each re-runs gamma/delta/generate at its own timestamp) */\n"
     "\tfor (u32 g = 0; g < gens; ++g)\n"
     "\t{\n"
     "\t\tLsfgImage* const o = const_cast<LsfgImage*>(Out(g, target));\n"
     "\t\tm_chain->DispatchGeneration(cmdbuf, count, gens, g, target, o->Handle(), o->Extent());\n"
     "\t\to->SetLayout(VK_IMAGE_LAYOUT_GENERAL);\n"
     "\t}"),
])
