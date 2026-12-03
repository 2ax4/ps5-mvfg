# The FSR3 replay image: the build image (glslang, spirv-tools, clang) + Mesa's CPU Vulkan driver (lavapipe), so the
# console's own compute shaders run on the PC on captured inputs. Build: docker build -t ps5-mvfg-replay native/tools/replay
FROM ps5-mvfg-build:ubuntu24
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        mesa-vulkan-drivers libvulkan-dev vulkan-tools g++ && rm -rf /var/lib/apt/lists/*
ENV VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json
