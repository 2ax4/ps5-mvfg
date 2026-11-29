// VKLoader.cpp - define the vk* function pointers and load them through the driver's ICD entry point. The driver answers
// only the global commands with a null instance; instance commands come once the instance exists, device commands once
// the device exists (and a core 1.1 command may only be answered by its extension's KHR name - tried as a fallback).
#include "GS/Renderers/Vulkan/VKLoader.h"

#include <cstring>
#include <string>

extern "C" {
#define VULKAN_MODULE_ENTRY_POINT(name, required) PFN_##name name;
#define VULKAN_INSTANCE_ENTRY_POINT(name, required) PFN_##name name;
#define VULKAN_DEVICE_ENTRY_POINT(name, required) PFN_##name name;
#include "GS/Renderers/Vulkan/VKEntryPoints.inl"
#undef VULKAN_DEVICE_ENTRY_POINT
#undef VULKAN_INSTANCE_ENTRY_POINT
#undef VULKAN_MODULE_ENTRY_POINT
}

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

bool Vulkan::LoadVulkanLibrary()
{
    vkGetInstanceProcAddr = vk_icdGetInstanceProcAddr;

    bool missing = false;
#define VULKAN_MODULE_ENTRY_POINT(name, required)                                                                          \
    if (std::strcmp(#name, "vkGetInstanceProcAddr") != 0 && std::strcmp(#name, "vkDestroyInstance") != 0)                  \
    {                                                                                                                      \
        name = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr(VK_NULL_HANDLE, #name));                                 \
        if (!name && required)                                                                                             \
            missing = true;                                                                                                \
    }
#include "GS/Renderers/Vulkan/VKEntryPoints.inl"
#undef VULKAN_MODULE_ENTRY_POINT

    return !missing;
}

bool Vulkan::LoadVulkanInstanceFunctions(VkInstance instance)
{
    bool missing = false;
    const auto load = [&missing, instance](PFN_vkVoidFunction *fp, const char *name, bool required) {
        *fp = vkGetInstanceProcAddr(instance, name);
        if (!*fp)
            *fp = vkGetInstanceProcAddr(instance, (std::string(name) + "KHR").c_str());
        if (!*fp && required)
            missing = true;
    };
#define VULKAN_INSTANCE_ENTRY_POINT(name, required) load(reinterpret_cast<PFN_vkVoidFunction *>(&name), #name, required);
#include "GS/Renderers/Vulkan/VKEntryPoints.inl"
#undef VULKAN_INSTANCE_ENTRY_POINT
    load(reinterpret_cast<PFN_vkVoidFunction *>(&vkDestroyInstance), "vkDestroyInstance", true);
    return !missing;
}

bool Vulkan::LoadVulkanDeviceFunctions(VkDevice device)
{
    bool missing = false;
    const auto load = [&missing, device](PFN_vkVoidFunction *fp, const char *name, bool required) {
        *fp = vkGetDeviceProcAddr(device, name);
        if (!*fp)
            *fp = vkGetDeviceProcAddr(device, (std::string(name) + "KHR").c_str());
        if (!*fp && required)
            missing = true;
    };
#define VULKAN_DEVICE_ENTRY_POINT(name, required) load(reinterpret_cast<PFN_vkVoidFunction *>(&name), #name, required);
#include "GS/Renderers/Vulkan/VKEntryPoints.inl"
#undef VULKAN_DEVICE_ENTRY_POINT
    return !missing;
}
