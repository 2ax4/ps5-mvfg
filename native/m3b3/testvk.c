/* testvk.c - M3b-3 step 1: bring up ps5vk (Vulkan instance + device) inside the game's process. No rendering.
 *
 * module_start runs the minimal Vulkan bring-up (the doc's M3b-1): load the global entry points through the driver's
 * vk_icdGetInstanceProcAddr, create an instance, pick a physical device with a graphics queue, create the device,
 * and write a marker file on success. The marker is the proof that ps5vk initialized as a SECOND GPU client in the
 * same process as the game's own AGC renderer - the whole risk of M3b-3.
 *
 * Returns 0 on success, or a small non-zero code at the first failing step (visible as call_result).
 */
#include <vulkan/vulkan.h>
#include <fcntl.h>
#include <unistd.h>

/* the driver (libps5vk.ps5.a) defines the ICD entry point directly */
extern PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName);

static PFN_vkCreateInstance pfnCreateInstance;
static PFN_vkEnumeratePhysicalDevices pfnEnumeratePhysicalDevices;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties pfnGetQueueFamilyProps;
static PFN_vkCreateDevice pfnCreateDevice;

static int write_marker(const char *s)
{
    int fd = open("/data/ps5-framegen-logs/ps5-vk-ok.txt", O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0)
        return -1;
    const char *p = s;
    while (*p)
        (void)!write(fd, p++, 1);
    close(fd);
    return 0;
}

__attribute__((visibility("default"))) int module_start(long argc, const void *argp)
{
    (void)argc;
    (void)argp;

    /* 1. load the global entry point (global funcs are queried with NULL instance) */
    pfnCreateInstance = (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!pfnCreateInstance)
        return 1;

    /* 2. create the instance */
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "the game LSFG";
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    VkInstance instance = VK_NULL_HANDLE;
    VkResult r = pfnCreateInstance(&ici, NULL, &instance);
    if (r != VK_SUCCESS)
        return 2;

    /* 3. instance functions are queried with the instance, not NULL */
    pfnEnumeratePhysicalDevices =
        (PFN_vkEnumeratePhysicalDevices)vk_icdGetInstanceProcAddr(instance, "vkEnumeratePhysicalDevices");
    if (!pfnEnumeratePhysicalDevices)
        return 3;

    uint32_t count = 0;
    r = pfnEnumeratePhysicalDevices(instance, &count, NULL);
    if (r != VK_SUCCESS || count == 0)
        return 4;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    r = pfnEnumeratePhysicalDevices(instance, &count, &pd);
    if (r != VK_SUCCESS)
        return 5;

    pfnGetQueueFamilyProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)vk_icdGetInstanceProcAddr(
        instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    pfnCreateDevice = (PFN_vkCreateDevice)vk_icdGetInstanceProcAddr(instance, "vkCreateDevice");
    if (!pfnGetQueueFamilyProps || !pfnCreateDevice)
        return 6;

    uint32_t qcount = 0;
    pfnGetQueueFamilyProps(pd, &qcount, NULL);
    VkQueueFamilyProperties qfprops[8];
    if (qcount > 8)
        qcount = 8;
    pfnGetQueueFamilyProps(pd, &qcount, qfprops);
    uint32_t qf = 0xffffffff;
    for (uint32_t i = 0; i < qcount; i++)
        if (qfprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
        {
            qf = i;
            break;
        }
    if (qf == 0xffffffff)
        return 7;

    /* 4. create the device */
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = qf;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qi;
    VkDevice device = VK_NULL_HANDLE;
    r = pfnCreateDevice(pd, &dci, NULL, &device);
    if (r != VK_SUCCESS)
        return 8;

    /* 5. report success */
    if (write_marker("ps5vk initialized inside the game (instance + device)\n") != 0)
        return 9;
    return 0;
}

__attribute__((visibility("default"))) int module_stop(long argc, const void *argp)
{
    (void)argc;
    (void)argp;
    return 0;
}
