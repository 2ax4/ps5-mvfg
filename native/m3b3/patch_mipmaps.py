src = "/tmp/lsfg-src/lsfg_mipmaps.cpp"
text = open(src).read()
decl = 'extern "C" void lsfg_mark(int n);\n'
text = text.replace('#include "lsfg_shaders.h"\n', '#include "lsfg_shaders.h"\n' + decl)

# after the pass (pipeline)
text = text.replace(
    "    flow_extent = VkExtent2D{",
    "    lsfg_mark(30);\n    flow_extent = VkExtent2D{"
)
# after the out_images loop
text = text.replace(
    "    const std::vector<VkDescriptorSetLayout> layouts",
    "    lsfg_mark(31);\n    const std::vector<VkDescriptorSetLayout> layouts"
)
# after descriptor allocation + sampler/buffer
text = text.replace(
    "    for (size_t i = 0; i < descriptor_sets.size(); ++i) {",
    "    lsfg_mark(32);\n    for (size_t i = 0; i < descriptor_sets.size(); ++i) {"
)
open(src, "w").write(text)
print("patched lsfg_mipmaps.cpp with markers 30..32")
