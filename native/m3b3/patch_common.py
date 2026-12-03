src = "/tmp/lsfg-src/lsfg_common.cpp"
text = open(src).read()
decl = 'extern "C" void lsfg_mark(int n);\nextern "C" void lsfg_heap_scope(int delta);\n'
text = text.replace('#include "lsfg_common.h"\n', '#include "lsfg_common.h"\n' + decl)

text = text.replace(
    "\tdescriptor_set_layout = CreateDescriptorSetLayout(device, std::span<const VkDescriptorType>{types}, VK_SHADER_STAGE_COMPUTE_BIT);",
    "\tdescriptor_set_layout = CreateDescriptorSetLayout(device, std::span<const VkDescriptorType>{types}, VK_SHADER_STAGE_COMPUTE_BIT);\n\tlsfg_mark(40);"
)
text = text.replace(
    "\tpipeline_layout = CreatePipelineLayout(device, *descriptor_set_layout);",
    "\tpipeline_layout = CreatePipelineLayout(device, *descriptor_set_layout);\n\tlsfg_mark(41);"
)
# 2026-12-03: each of LSFG's 76 compiles inside the compile arena (heap.cpp, lsfg_heap_scope), like MOTION's, FSR3's
# and the sharpening pass's. LSFG's pipelines are built at every start; their small blocks used to come from the game's
# own heap, and a base PS5 11.60 tester's game closed with an out-of-memory error at marker 41 on first launches.
# (Built with -fno-exceptions: nothing leaves the call between the two scope calls.)
create = "\tpipeline = CreateComputePipeline(device, *pipeline_layout, shaders.Get(shader_id), shaders.EntryPoint(shader_id));"
assert text.count(create) == 1, "lsfg_common.cpp: the CreateComputePipeline line was not found once"
text = text.replace(
    create,
    "\tlsfg_heap_scope(1); /* the compiler's small blocks from our own arena, not the game's heap (heap.cpp) */\n"
    + create + "\n\tlsfg_heap_scope(-1);\n\tlsfg_mark(42);"
)
open(src, "w").write(text)
print("patched lsfg_common.cpp LsfgPass with markers 40..42, each compile in the arena")
