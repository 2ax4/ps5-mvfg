// VKLoader.h - minimal Vulkan function-pointer loader for the in-process ps5vk module (mirrors PCSX2's, minus the
// Windows/Error/Console deps). The driver exposes its vk* functions dynamically through vk_icdGetInstanceProcAddr, so
// they are declared here as global function pointers (VKEntryPoints.h) and loaded by VKLoader.cpp. VMA and the LSFG
// sources then call vk*() through those pointers (VMA_STATIC_VULKAN_FUNCTIONS).
#pragma once

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include "VKEntryPoints.h"

#define VMA_STATIC_VULKAN_FUNCTIONS 1
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 0
#define VMA_STATS_STRING_ENABLED 0
#include <vk_mem_alloc.h>

namespace Vulkan
{
    bool LoadVulkanLibrary();
    bool LoadVulkanInstanceFunctions(VkInstance instance);
    bool LoadVulkanDeviceFunctions(VkDevice device);
} // namespace Vulkan
