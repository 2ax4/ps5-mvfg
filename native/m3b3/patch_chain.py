import re
src = "/tmp/lsfg-src/lsfg_chain.cpp"
text = open(src).read()

decl = 'extern "C" void lsfg_mark(int n);\n'
text = text.replace('#include "lsfg_shaders.h"\n', '#include "lsfg_shaders.h"\n' + decl)

# after the descriptor_pool initializer + frames loop + null_image (inside the constructor body)
text = text.replace(
    "    LsfgDescriptorWriter::SetNullView(null_image.View());",
    "    lsfg_mark(26);\n    LsfgDescriptorWriter::SetNullView(null_image.View());"
)
text = text.replace(
    "    mipmaps = LsfgMipmaps(device, shaders, resources, descriptor_pool, frames,\n                          flow_scale);",
    "    lsfg_mark(27);\n    mipmaps = LsfgMipmaps(device, shaders, resources, descriptor_pool, frames,\n                          flow_scale);"
)
text = text.replace(
    "    beta = LsfgBeta(device, shaders, resources, descriptor_pool,\n                    alpha[0].Outputs());",
    "    lsfg_mark(28);\n    beta = LsfgBeta(device, shaders, resources, descriptor_pool,\n                    alpha[0].Outputs());"
)
text = text.replace(
    "    generate = LsfgGenerate(device, shaders, resources, descriptor_pool, frames,",
    "    lsfg_mark(29);\n    generate = LsfgGenerate(device, shaders, resources, descriptor_pool, frames,"
)

open(src, "w").write(text)
print("patched lsfg_chain.cpp with markers 26..29")
