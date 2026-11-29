src = "/tmp/lsfg-src/lsfg_common.cpp"
text = open(src).read()
decl = 'extern "C" void lsfg_mark(int n);\n'
text = text.replace('#include "lsfg_common.h"\n', '#include "lsfg_common.h"\n' + decl)

text = text.replace(
    "\tdescriptor_set_layout = CreateDescriptorSetLayout(device, std::span<const VkDescriptorType>{types}, VK_SHADER_STAGE_COMPUTE_BIT);",
    "\tdescriptor_set_layout = CreateDescriptorSetLayout(device, std::span<const VkDescriptorType>{types}, VK_SHADER_STAGE_COMPUTE_BIT);\n\tlsfg_mark(40);"
)
text = text.replace(
    "\tpipeline_layout = CreatePipelineLayout(device, *descriptor_set_layout);",
    "\tpipeline_layout = CreatePipelineLayout(device, *descriptor_set_layout);\n\tlsfg_mark(41);"
)
text = text.replace(
    "\tpipeline = CreateComputePipeline(device, *pipeline_layout, shaders.Get(shader_id), shaders.EntryPoint(shader_id));",
    "\tpipeline = CreateComputePipeline(device, *pipeline_layout, shaders.Get(shader_id), shaders.EntryPoint(shader_id));\n\tlsfg_mark(42);"
)
open(src, "w").write(text)
print("patched lsfg_common.cpp LsfgPass with markers 40..42")
