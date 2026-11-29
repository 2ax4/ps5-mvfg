/*
 * PS5 Vulkan driver - display, surfaces, swapchains and presentation.
 * Copyright (C) 2026 Mihawk-99
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Milestone 5 Phase C1 (docs/M5_PHASE_C.md).
 *
 * The console has one display, VideoOut, exposed through VK_KHR_display, the
 * standard extension for a screen without a windowing system: one display,
 * one plane and a 3840x2160 mode at VideoOut's flip rate 0 (60 Hz), with a
 * second mode at 119.88 Hz for a title that declares high frame rates. Mesa's
 * VK_KHR_display drives Linux DRM, so these objects are the driver's own;
 * surfaces use the loader's VkIcdSurfaceDisplay layout.
 *
 * A swapchain owns VideoOut and its two framebuffers, opened and registered
 * as the test runner does (M2): two 32 MiB tiled B8G8R8A8 images in one
 * 64 MiB direct-memory allocation. Presentation follows run pid 134
 * (c1-present): a submission that renders into a swapchain image starts with
 * that image's wait packet (ps5vk_queue.c), and vkQueuePresentKHR submits the
 * image's flip in a stream of its own and waits for VideoOut's flip status.
 * FIFO is the only present mode.
 *
 * Images alternate, and the image acquired next is never the one on screen.
 * An application holds one image at a time, since the other stays on screen
 * until the held one is presented. minImageCount is therefore 1, so an
 * application holding an image may not wait on another
 * (VUID-vkAcquireNextImageKHR-swapchain-01802); such an acquire returns
 * VK_NOT_READY or VK_TIMEOUT.
 *
 * A swapchain created with oldSwapchain takes VideoOut over; the old one is
 * retired, and acquiring or presenting its images returns
 * VK_ERROR_OUT_OF_DATE_KHR. A second swapchain without oldSwapchain is
 * refused with VK_ERROR_NATIVE_WINDOW_IN_USE_KHR.
 */

#include "ps5vk_private.h"

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>

#include "util/log.h"
#include "util/u_atomic.h"
#include "util/os_time.h"
#include "vk_alloc.h"
#include "vk_fence.h"
#include "vk_semaphore.h"
#include "vk_util.h"
#include "vulkan/vk_icd.h"

#define PS5VK_DISPLAY_NAME "PS5 VideoOut"
#define PS5VK_DISPLAY_WIDTH 3840
#define PS5VK_DISPLAY_HEIGHT 2160
#define PS5VK_DISPLAY_REFRESH_MILLIHERTZ 60000
#define PS5VK_DISPLAY_HIGH_REFRESH_MILLIHERTZ 119880
#define PS5VK_SWAPCHAIN_IMAGE_BYTES UINT64_C(0x2000000)
#define PS5VK_SWAPCHAIN_ALIGNMENT UINT64_C(0x200000)
/* sceVideoOutOpen's user, bus and index, and the SDR pixel format the runner
 * registers its framebuffers with. */
#define PS5VK_VIDEO_OUT_USER 0xff
#define PS5VK_VIDEO_OUT_PIXEL_FORMAT_SDR UINT64_C(0x8000000000000000)
#define PS5VK_VIDEO_OUT_ATTRIBUTE_BYTES 80
/* 0x80290009: busy, which ps5-opengl and ProsperoLight tolerate on unregister. */
#define PS5VK_VIDEO_OUT_BUSY 0x80290009u
#define PS5VK_FLIP_DRAIN_VBLANKS 120

static const VkExtent2D ps5vk_display_extent = {PS5VK_DISPLAY_WIDTH, PS5VK_DISPLAY_HEIGHT};

static VkDisplayKHR
ps5vk_display_handle(struct ps5vk_physical_device *device)
{
   return (VkDisplayKHR)(uintptr_t)&device->display;
}

static VkDisplayModeKHR
ps5vk_display_mode_handle(struct ps5vk_physical_device *device)
{
   return (VkDisplayModeKHR)(uintptr_t)&device->mode;
}

static VkIcdSurfaceBase *
ps5vk_surface(VkSurfaceKHR surface)
{
   return (VkIcdSurfaceBase *)(uintptr_t)surface;
}

/* pcsx2-vk (vk-285-131): the 119.88 Hz output, from PS5_Vulkan's R51, R53 and
 * R93. VideoOut's output selector takes 15 for its high-frame-rate output and
 * 1 to put the default back (ps5-opengl's runtime; the console measured a
 * vblank every 8.342 ms in the one and every 16.683 ms in the other). An
 * accepted mode is timed before it is believed: a period past the limit,
 * halfway between the two, is a display still refreshing at 59.94 Hz. */
#define PS5VK_VIDEO_OUT_MODE_HIGH_FRAME_RATE 15
#define PS5VK_VIDEO_OUT_MODE_RESTORE 1
#define PS5VK_OUTPUT_CHECK_INTERVALS 6
#define PS5VK_OUTPUT_HIGH_REFRESH_LIMIT_NS UINT64_C(12500000)
/* pcsx2-vk (133r57e): a display with a variable refresh rate idles at its
 * lowest rate while nothing flips (a PS5 Pro, 2026-11-15: a vblank every
 * 20.873 ms, 47.9 Hz, right after the 119.88 Hz output was accepted, on two
 * starts of five), so bare vblanks slower than 120 Hz do not say that the mode
 * failed. Flips do: VideoOut takes a flip at the next refresh the mode allows,
 * 8.342 ms after the last at 119.88 Hz and 16.683 ms at 59.94 Hz. The check
 * flips the cleared buffers, one flip a vblank, and its period is the
 * shortest run of PS5VK_OUTPUT_FLIP_WINDOW vblanks in a row, divided: a late
 * wake-up shortens one interval by what it added to the one before, so only a
 * run that starts a whole refresh late could make 59.94 Hz pass for 119.88,
 * and a flip taken a vblank late only lengthens the runs it is in. A period
 * slower than 59.94 Hz's is no mode of the console's, so the check is then
 * made again before the mode is given up. */
#define PS5VK_OUTPUT_FLIP_INTERVALS 12
#define PS5VK_OUTPUT_FLIP_WINDOW 4
#define PS5VK_OUTPUT_FLIP_CHECKS 3
#define PS5VK_OUTPUT_FLIP_RETRY_MICROSECONDS 300000
#define PS5VK_OUTPUT_DEFAULT_REFRESH_LIMIT_NS UINT64_C(18500000)
/* How long a flip's status may trail the vblank that took it before the next
 * flip is submitted behind it. */
#define PS5VK_OUTPUT_FLIP_SETTLE_NS UINT64_C(1000000)
/* sceVideoOutSubmitFlip's mode for "at the next vblank" (ps5vk_queue.c's
 * PS5VK_FLIP_MODE). */
#define PS5VK_OUTPUT_FLIP_MODE 1
/* The refresh the open output runs at, in millihertz; 0 while none is open. */
static uint32_t ps5vk_output_refresh;

/* The open output, and when a 120 Hz output last closed (ps5vk_video_out_open
 * waits on it). The lock is for ps5vk_output_restore_default, which the
 * application may call from another thread than the one that presents, before
 * it re-executes itself. */
static pthread_mutex_t ps5vk_output_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ps5vk_video_out *ps5vk_output_current;
static uint64_t ps5vk_output_high_closed_ns;

/* pcsx2-vk (vk-285-131): which refresh rate the application got. */
uint32_t
ps5vk_output_refresh_millihertz(void)
{
   return ps5vk_output_refresh;
}

static VkDisplayModeKHR
ps5vk_display_high_mode_handle(struct ps5vk_physical_device *device)
{
   return (VkDisplayModeKHR)(uintptr_t)&device->high_mode;
}

/* pcsx2-vk (vk-285-133): what the param.json read found and what the last
 * output did, a sentence each, and the two joined for the application to put
 * in its own log (ps5vk_output_status): a tester's report carries that log,
 * not the driver's stderr. */
static char ps5vk_title_status[384] = "param.json not read yet";
static char ps5vk_output_note_text[256] = "no output opened yet";
static char ps5vk_output_status_text[sizeof(ps5vk_title_status) + sizeof(ps5vk_output_note_text) + 4];

static void
ps5vk_output_note(const char *format, ...)
{
   va_list args;
   va_start(args, format);
   vsnprintf(ps5vk_output_note_text, sizeof(ps5vk_output_note_text), format, args);
   va_end(args);
   fprintf(stderr, "[ps5vk] output: %s\n", ps5vk_output_note_text);
}

const char *
ps5vk_output_status(void)
{
   snprintf(ps5vk_output_status_text, sizeof(ps5vk_output_status_text), "%s; %s", ps5vk_title_status,
            ps5vk_output_note_text);
   return ps5vk_output_status_text;
}

/* A param.json's attribute3; false, with errno, when the file does not open. */
static bool
ps5vk_read_attribute3(const char *path, bool *found, unsigned long *value, int *error)
{
   FILE *const file = fopen(path, "rb");
   if (file == NULL) {
      *error = errno;
      return false;
   }
   char text[16384];
   const size_t length = fread(text, 1, sizeof(text) - 1, file);
   fclose(file);
   text[length] = '\0';
   const char *at = strstr(text, "\"attribute3\"");
   if (at != NULL)
      at = strchr(at, ':');
   *found = at != NULL;
   *value = at != NULL ? strtoul(at + 1, NULL, 0) : 0;
   return true;
}

/* Whether the title's own metadata declares high frame rates: attribute3 holds
 * 0x80040 in its sce_sys/param.json, without which the console refuses the
 * 119.88 Hz output. pcsx2-vk (vk-285-133): the file PS5VK_PARAM_JSON names is
 * read first, then /app0's, which an application that has left its sandbox no
 * longer finds; what was read, or each path's errno, goes to stderr once. */
#define PS5VK_ATTRIBUTE3_HIGH_FRAME_RATE 0x80040u
static bool
ps5vk_title_declares_high_frame_rate(void)
{
   static int declared = -1;
   if (declared >= 0)
      return declared != 0;
   declared = 0;
   const char *const named = getenv("PS5VK_PARAM_JSON");
   const char *const paths[2] = {named != NULL && named[0] != '\0' ? named : NULL,
                                 "/app0/sce_sys/param.json"};
   char failed[384] = "";
   size_t failed_length = 0;
   for (unsigned index = 0; index < 2; index++) {
      if (paths[index] == NULL)
         continue;
      bool found = false;
      unsigned long value = 0;
      int error = 0;
      if (!ps5vk_read_attribute3(paths[index], &found, &value, &error)) {
         if (failed_length < sizeof(failed)) {
            const int wrote = snprintf(failed + failed_length, sizeof(failed) - failed_length, "%s%s (errno %d)",
                                       failed_length != 0 ? ", " : "", paths[index], error);
            failed_length += wrote > 0 ? (size_t)wrote : 0;
         }
         continue;
      }
      /* The first file that opens decides, whatever it holds. */
      declared = found && (value & PS5VK_ATTRIBUTE3_HIGH_FRAME_RATE) == PS5VK_ATTRIBUTE3_HIGH_FRAME_RATE;
      if (!found)
         snprintf(ps5vk_title_status, sizeof(ps5vk_title_status),
                  "param.json %s has no attribute3: no 119.88 Hz mode offered", paths[index]);
      else
         snprintf(ps5vk_title_status, sizeof(ps5vk_title_status), "param.json %s: attribute3 0x%lx, %s",
                  paths[index], value,
                  declared ? "high frame rates declared, the 119.88 Hz mode offered"
                           : "high frame rates (0x80040) not declared: no 119.88 Hz mode offered");
      fprintf(stderr, "[ps5vk] output: %s\n", ps5vk_title_status);
      return declared != 0;
   }
   snprintf(ps5vk_title_status, sizeof(ps5vk_title_status),
            "no param.json readable (%s): no 119.88 Hz mode offered", failed);
   fprintf(stderr, "[ps5vk] output: %s\n", ps5vk_title_status);
   return false;
}

/* The output's refresh period in nanoseconds: the median of a few intervals
 * between bare vblank waits, the first wait only finding the phase. 0 when a
 * wait fails. */
static uint64_t
ps5vk_output_vblank_period_ns(int handle)
{
   uint64_t intervals[PS5VK_OUTPUT_CHECK_INTERVALS];
   if (sceVideoOutWaitVblank(handle) != 0)
      return 0;
   uint64_t previous = os_time_get_nano();
   for (unsigned at = 0; at < PS5VK_OUTPUT_CHECK_INTERVALS; at++) {
      if (sceVideoOutWaitVblank(handle) != 0)
         return 0;
      const uint64_t now = os_time_get_nano();
      intervals[at] = now - previous;
      previous = now;
   }
   for (unsigned i = 1; i < PS5VK_OUTPUT_CHECK_INTERVALS; i++)
      for (unsigned j = i; j > 0 && intervals[j - 1] > intervals[j]; j--) {
         const uint64_t swap = intervals[j];
         intervals[j] = intervals[j - 1];
         intervals[j - 1] = swap;
      }
   return intervals[PS5VK_OUTPUT_CHECK_INTERVALS / 2];
}

/* pcsx2-vk (133r57e): the output's refresh period under flips, in nanoseconds
 * (PS5VK_OUTPUT_FLIP_INTERVALS above): the registered buffers, all cleared,
 * flipped one after the other, a flip before each vblank wait. The flip before
 * has been taken by then; when its status trails the vblank it gets a
 * millisecond, and the next flip is submitted either way. One that VideoOut
 * does not take is not an error here: the pending one is the next vblank's.
 * The flips carry the argument 0, which no frame's flip has (their markers
 * start at 1), and the last of them is on screen when this returns. 0 when
 * VideoOut took no flip or a wait failed. */
static uint64_t
ps5vk_output_flip_period_ns(struct ps5vk_video_out *video)
{
   uint64_t times[PS5VK_OUTPUT_FLIP_INTERVALS + 1];
   const uint32_t buffers = ps5vk_swapchain_images();
   uint32_t next = video->shown == UINT32_MAX ? 0 : (video->shown + 1) % buffers;
   unsigned flips = 0;
   for (unsigned at = 0; at <= PS5VK_OUTPUT_FLIP_INTERVALS; at++) {
      const uint64_t woke = os_time_get_nano();
      while (sceVideoOutIsFlipPending(video->handle) > 0 &&
             os_time_get_nano() - woke < PS5VK_OUTPUT_FLIP_SETTLE_NS)
         ;
      if (sceVideoOutSubmitFlip(video->handle, (int32_t)next, PS5VK_OUTPUT_FLIP_MODE, 0) == 0) {
         video->shown = next;
         next = (next + 1) % buffers;
         flips++;
      }
      if (sceVideoOutWaitVblank(video->handle) != 0)
         return 0;
      times[at] = os_time_get_nano();
   }
   for (unsigned wait = 0; wait < PS5VK_FLIP_DRAIN_VBLANKS &&
                           sceVideoOutIsFlipPending(video->handle) > 0;
        wait++)
      sceVideoOutWaitVblank(video->handle);
   if (flips == 0)
      return 0;
   uint64_t shortest = UINT64_MAX;
   for (unsigned at = 0; at + PS5VK_OUTPUT_FLIP_WINDOW <= PS5VK_OUTPUT_FLIP_INTERVALS; at++) {
      const uint64_t run = times[at + PS5VK_OUTPUT_FLIP_WINDOW] - times[at];
      if (run < shortest)
         shortest = run;
   }
   return shortest / PS5VK_OUTPUT_FLIP_WINDOW;
}

/* A 120 Hz output that closed leaves VideoOut alone for five seconds before
 * the next open, as ps5-opengl's runtime does. The second number is what the
 * application is told for the 60 Hz output: the rate the console measured. */
#define PS5VK_OUTPUT_REOPEN_WAIT_NS UINT64_C(5000000000)
#define PS5VK_OUTPUT_REFRESH_MILLIHERTZ 59940

/* --- VK_KHR_display ------------------------------------------------------ */

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceDisplayPropertiesKHR(VkPhysicalDevice physicalDevice,
                                            uint32_t *pPropertyCount,
                                            VkDisplayPropertiesKHR *pProperties)
{
   VK_FROM_HANDLE(ps5vk_physical_device, device, physicalDevice);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayPropertiesKHR, out, pProperties, pPropertyCount);
   vk_outarray_append_typed(VkDisplayPropertiesKHR, &out, properties) {
      *properties = (VkDisplayPropertiesKHR){
         .display = ps5vk_display_handle(device),
         .displayName = PS5VK_DISPLAY_NAME,
         /* The size of the screen VideoOut drives is not known. */
         .physicalDimensions = {0, 0},
         .physicalResolution = ps5vk_display_extent,
         .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
         .planeReorderPossible = VK_FALSE,
         .persistentContent = VK_FALSE,
      };
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceDisplayPlanePropertiesKHR(VkPhysicalDevice physicalDevice,
                                                 uint32_t *pPropertyCount,
                                                 VkDisplayPlanePropertiesKHR *pProperties)
{
   VK_FROM_HANDLE(ps5vk_physical_device, device, physicalDevice);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayPlanePropertiesKHR, out, pProperties, pPropertyCount);
   vk_outarray_append_typed(VkDisplayPlanePropertiesKHR, &out, properties) {
      *properties = (VkDisplayPlanePropertiesKHR){
         .currentDisplay = ps5vk_display_handle(device),
         .currentStackIndex = 0,
      };
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetDisplayPlaneSupportedDisplaysKHR(VkPhysicalDevice physicalDevice, uint32_t planeIndex,
                                          uint32_t *pDisplayCount, VkDisplayKHR *pDisplays)
{
   VK_FROM_HANDLE(ps5vk_physical_device, device, physicalDevice);
   VK_OUTARRAY_MAKE_TYPED(VkDisplayKHR, out, pDisplays, pDisplayCount);
   if (planeIndex == 0) {
      vk_outarray_append_typed(VkDisplayKHR, &out, display)
         *display = ps5vk_display_handle(device);
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetDisplayModePropertiesKHR(VkPhysicalDevice physicalDevice, VkDisplayKHR display,
                                  uint32_t *pPropertyCount,
                                  VkDisplayModePropertiesKHR *pProperties)
{
   VK_FROM_HANDLE(ps5vk_physical_device, device, physicalDevice);
   /* Valid usage: the display belongs to this physical device. */
   assert(display == ps5vk_display_handle(device));
   (void)display;
   VK_OUTARRAY_MAKE_TYPED(VkDisplayModePropertiesKHR, out, pProperties, pPropertyCount);
   vk_outarray_append_typed(VkDisplayModePropertiesKHR, &out, properties) {
      *properties = (VkDisplayModePropertiesKHR){
         .displayMode = ps5vk_display_mode_handle(device),
         .parameters = {
            .visibleRegion = ps5vk_display_extent,
            .refreshRate = PS5VK_DISPLAY_REFRESH_MILLIHERTZ,
         },
      };
   }
   /* pcsx2-vk (vk-285-131): the 119.88 Hz mode, after the 60 Hz one, for a title that declares it. */
   if (ps5vk_title_declares_high_frame_rate()) {
      vk_outarray_append_typed(VkDisplayModePropertiesKHR, &out, properties) {
         *properties = (VkDisplayModePropertiesKHR){
            .displayMode = ps5vk_display_high_mode_handle(device),
            .parameters = {
               .visibleRegion = ps5vk_display_extent,
               .refreshRate = PS5VK_DISPLAY_HIGH_REFRESH_MILLIHERTZ,
            },
         };
      }
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_CreateDisplayModeKHR(VkPhysicalDevice physicalDevice, VkDisplayKHR display,
                           const VkDisplayModeCreateInfoKHR *pCreateInfo,
                           const VkAllocationCallbacks *pAllocator, VkDisplayModeKHR *pMode)
{
   VK_FROM_HANDLE(ps5vk_physical_device, device, physicalDevice);
   (void)display;
   (void)pCreateInfo;
   (void)pAllocator;
   (void)pMode;
   return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                    "VideoOut has one mode, 3840x2160 at 60 Hz, and no others");
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetDisplayPlaneCapabilitiesKHR(VkPhysicalDevice physicalDevice, VkDisplayModeKHR mode,
                                     uint32_t planeIndex,
                                     VkDisplayPlaneCapabilitiesKHR *pCapabilities)
{
   (void)physicalDevice;
   (void)mode;
   (void)planeIndex;
   *pCapabilities = (VkDisplayPlaneCapabilitiesKHR){
      .supportedAlpha = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR,
      .minSrcPosition = {0, 0},
      .maxSrcPosition = {0, 0},
      .minSrcExtent = ps5vk_display_extent,
      .maxSrcExtent = ps5vk_display_extent,
      .minDstPosition = {0, 0},
      .maxDstPosition = {0, 0},
      .minDstExtent = ps5vk_display_extent,
      .maxDstExtent = ps5vk_display_extent,
   };
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_CreateDisplayPlaneSurfaceKHR(VkInstance _instance,
                                   const VkDisplaySurfaceCreateInfoKHR *pCreateInfo,
                                   const VkAllocationCallbacks *pAllocator,
                                   VkSurfaceKHR *pSurface)
{
   VK_FROM_HANDLE(ps5vk_instance, instance, _instance);
   /* Valid usage: the plane capabilities allow only the full display. Refused by
    * field rather than asserted, as ps5vk_CreateSwapchainKHR refuses its own. */
   if (pCreateInfo->planeIndex != 0)
      return vk_errorf(instance, VK_ERROR_UNKNOWN,
                       "planeIndex %u is not a plane the display reports: it has plane 0 only",
                       pCreateInfo->planeIndex);
   if (pCreateInfo->imageExtent.width != PS5VK_DISPLAY_WIDTH ||
       pCreateInfo->imageExtent.height != PS5VK_DISPLAY_HEIGHT)
      return vk_errorf(instance, VK_ERROR_UNKNOWN,
                       "imageExtent %ux%u is not the plane's %ux%u, its only extent",
                       pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
                       PS5VK_DISPLAY_WIDTH, PS5VK_DISPLAY_HEIGHT);
   VkIcdSurfaceDisplay *const surface = vk_alloc2(&instance->vk.alloc, pAllocator,
                                                  sizeof(*surface), 8,
                                                  VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!surface)
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   *surface = (VkIcdSurfaceDisplay){
      .base = {.platform = VK_ICD_WSI_PLATFORM_DISPLAY},
      .displayMode = pCreateInfo->displayMode,
      .planeIndex = pCreateInfo->planeIndex,
      .planeStackIndex = pCreateInfo->planeStackIndex,
      .transform = pCreateInfo->transform,
      .globalAlpha = pCreateInfo->globalAlpha,
      .alphaMode = pCreateInfo->alphaMode,
      .imageExtent = pCreateInfo->imageExtent,
   };
   *pSurface = (VkSurfaceKHR)(uintptr_t)surface;
   return VK_SUCCESS;
}

/* --- VK_KHR_surface ------------------------------------------------------ */

VKAPI_ATTR void VKAPI_CALL
ps5vk_DestroySurfaceKHR(VkInstance _instance, VkSurfaceKHR surface,
                        const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(ps5vk_instance, instance, _instance);
   vk_free2(&instance->vk.alloc, pAllocator, ps5vk_surface(surface));
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice physicalDevice,
                                         uint32_t queueFamilyIndex, VkSurfaceKHR surface,
                                         VkBool32 *pSupported)
{
   (void)physicalDevice;
   *pSupported = queueFamilyIndex == 0 &&
                 ps5vk_surface(surface)->platform == VK_ICD_WSI_PLATFORM_DISPLAY;
   return VK_SUCCESS;
}

/* pcsx2-vk (vk-285-62): the swapchain's image count, PS5VK_SWAPCHAIN_IMAGES=2 or
 * 3 read once (ps5vk_private.h, PS5VK_SWAPCHAIN_IMAGES_MAX). */
uint32_t
ps5vk_swapchain_images(void)
{
   static uint32_t count;
   if (count == 0) {
      const char *const value = getenv("PS5VK_SWAPCHAIN_IMAGES");
      const unsigned long asked = value != NULL ? strtoul(value, NULL, 0) : 0;
      count = asked >= 2 && asked <= PS5VK_SWAPCHAIN_IMAGES_MAX ? (uint32_t)asked
                                                                : PS5VK_SWAPCHAIN_IMAGES;
   }
   return count;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice physicalDevice,
                                              VkSurfaceKHR surface,
                                              VkSurfaceCapabilitiesKHR *pCapabilities)
{
   (void)physicalDevice;
   (void)surface;
   *pCapabilities = (VkSurfaceCapabilitiesKHR){
      .minImageCount = 1,
      .maxImageCount = ps5vk_swapchain_images(),
      .currentExtent = ps5vk_display_extent,
      .minImageExtent = ps5vk_display_extent,
      .maxImageExtent = ps5vk_display_extent,
      .maxImageArrayLayers = 1,
      .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
      .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
      /* R23 also reads the acquired image back before presenting it. */
      .supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
   };
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice physicalDevice, VkSurfaceKHR surface,
                                         uint32_t *pSurfaceFormatCount,
                                         VkSurfaceFormatKHR *pSurfaceFormats)
{
   (void)physicalDevice;
   (void)surface;
   VK_OUTARRAY_MAKE_TYPED(VkSurfaceFormatKHR, out, pSurfaceFormats, pSurfaceFormatCount);
   vk_outarray_append_typed(VkSurfaceFormatKHR, &out, format) {
      *format = (VkSurfaceFormatKHR){
         .format = VK_FORMAT_B8G8R8A8_UNORM,
         .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR,
      };
   }
   return vk_outarray_status(&out);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice physicalDevice,
                                              VkSurfaceKHR surface, uint32_t *pPresentModeCount,
                                              VkPresentModeKHR *pPresentModes)
{
   (void)physicalDevice;
   (void)surface;
   VK_OUTARRAY_MAKE_TYPED(VkPresentModeKHR, out, pPresentModes, pPresentModeCount);
   vk_outarray_append_typed(VkPresentModeKHR, &out, mode)
      *mode = VK_PRESENT_MODE_FIFO_KHR;
   return vk_outarray_status(&out);
}

/* --- VideoOut -------------------------------------------------------------- */

/* The framebuffer descriptors sceVideoOutRegisterBuffers2 takes. */
struct ps5vk_video_out_buffer {
   void *data;
   void *metadata;
   void *reserved0;
   void *reserved1;
};

static void
ps5vk_video_out_close(struct ps5vk_video_out *video)
{
   if (video->handle >= 0) {
      /* Pending flips drain before the buffers are unregistered, as
       * ProsperoLight does. */
      for (unsigned wait = 0; wait < PS5VK_FLIP_DRAIN_VBLANKS &&
                              sceVideoOutIsFlipPending(video->handle) > 0;
           wait++)
         sceVideoOutWaitVblank(video->handle);
   }
   pthread_mutex_lock(&ps5vk_output_lock);
   if (ps5vk_output_current == video)
      ps5vk_output_current = NULL;
   /* A high-frame-rate output outlives the process that asked for it
    * (ps5-opengl's runtime records this), so it is put back before the handle
    * goes. Two vblanks pass after an accepted restore, and the time is kept:
    * the next open waits on it (ps5vk_video_out_open). */
   if (video->handle >= 0 && video->high_frame_rate) {
      const int restored = sceVideoOutConfigureOutput(video->handle, PS5VK_VIDEO_OUT_MODE_RESTORE,
                                                      NULL, NULL, NULL);
      if (restored != 0)
         mesa_loge("sceVideoOutConfigureOutput(restore) failed: 0x%08x", (unsigned)restored);
      else
         fputs("[ps5vk] output: default mode restored\n", stderr);
      for (unsigned wait = 0; restored == 0 && wait < 2; wait++)
         if (sceVideoOutWaitVblank(video->handle) != 0)
            break;
      video->high_frame_rate = false;
      ps5vk_output_high_closed_ns = os_time_get_nano();
   }
   pthread_mutex_unlock(&ps5vk_output_lock);
   if (video->registered) {
      const int result = sceVideoOutUnregisterBuffers(video->handle, 0);
      if (result != 0 && (uint32_t)result != PS5VK_VIDEO_OUT_BUSY)
         mesa_loge("sceVideoOutUnregisterBuffers failed: 0x%08x", (unsigned)result);
   }
   if (video->handle >= 0)
      sceVideoOutClose(video->handle);
   ps5vk_direct_mapping_destroy(&video->buffers);
   video->handle = -1;
   video->registered = false;
   ps5vk_output_refresh = 0;
}

/* pcsx2-vk (vk-285-131): the default output put back while the output is still
 * open. A 120 Hz output outlives the process that asked for it (PS5_Vulkan
 * R51), so an application that re-executes itself calls this first; the next
 * 60 Hz swapchain does the same for an output an earlier process left on
 * (ps5vk_video_out_open). True when a 120 Hz output took the restore. */
bool
ps5vk_output_restore_default(void)
{
   bool restored_one = false;
   pthread_mutex_lock(&ps5vk_output_lock);
   struct ps5vk_video_out *const video = ps5vk_output_current;
   if (video != NULL && video->handle >= 0 && video->high_frame_rate) {
      for (unsigned wait = 0; wait < PS5VK_FLIP_DRAIN_VBLANKS &&
                              sceVideoOutIsFlipPending(video->handle) > 0;
           wait++)
         sceVideoOutWaitVblank(video->handle);
      const int restored = sceVideoOutConfigureOutput(video->handle, PS5VK_VIDEO_OUT_MODE_RESTORE,
                                                      NULL, NULL, NULL);
      fprintf(stderr, "[ps5vk] output: default mode restored before the process ends (0x%08x)\n",
              (unsigned)restored);
      for (unsigned wait = 0; restored == 0 && wait < 2; wait++)
         if (sceVideoOutWaitVblank(video->handle) != 0)
            break;
      video->high_frame_rate = false;
      ps5vk_output_high_closed_ns = os_time_get_nano();
      ps5vk_output_refresh = PS5VK_DISPLAY_REFRESH_MILLIHERTZ;
      restored_one = restored == 0;
   }
   pthread_mutex_unlock(&ps5vk_output_lock);
   return restored_one;
}

/* Opens VideoOut at flip rate 0, maps two cleared framebuffers and registers
 * them as SDR buffers, as the test runner does (open_video_target). */
static VkResult
ps5vk_video_out_open(struct ps5vk_device *device, struct ps5vk_video_out *video, bool high_frame_rate)
{
   *video = (struct ps5vk_video_out){.handle = -1, .buffers = {.start = -1}, .shown = UINT32_MAX};
   /* pcsx2-vk (vk-285-131): VideoOut opens again five seconds after a 120 Hz
    * output closed, as ps5-opengl's runtime does; what is left of them is
    * waited out here. */
   pthread_mutex_lock(&ps5vk_output_lock);
   const uint64_t high_closed = ps5vk_output_high_closed_ns;
   pthread_mutex_unlock(&ps5vk_output_lock);
   if (high_closed != 0) {
      const uint64_t since = os_time_get_nano() - high_closed;
      if (since < PS5VK_OUTPUT_REOPEN_WAIT_NS) {
         fprintf(stderr, "[ps5vk] output: waiting %.1f s before VideoOut opens again (the 120 Hz output closed)\n",
                 (double)(PS5VK_OUTPUT_REOPEN_WAIT_NS - since) / 1e9);
         while (os_time_get_nano() - high_closed < PS5VK_OUTPUT_REOPEN_WAIT_NS)
            sceKernelUsleep(100000);
      }
   }
   for (unsigned attempt = 0; attempt < 3; attempt++) {
      video->handle = sceVideoOutOpen(PS5VK_VIDEO_OUT_USER, 0, 0, NULL);
      if (video->handle >= 0 || attempt == 2)
         break;
      sceKernelUsleep(500000);
   }
   if (video->handle < 0)
      return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED, "sceVideoOutOpen failed: 0x%08x",
                       (unsigned)video->handle);
   /* The output's mode, settled on the fresh handle and before the flip rate,
    * which is where the console accepted it. What it did is one sentence
    * (ps5vk_output_note), and the refresh the application is told follows it. */
   uint32_t refresh = PS5VK_OUTPUT_REFRESH_MILLIHERTZ;
   /* pcsx2-vk (133r57e): the accepted 119.88 Hz output whose bare vblanks were
    * slow: the flips after the buffers are registered decide. */
   bool confirm_with_flips = false;
   uint64_t idle_period = 0;
   if (!high_frame_rate && ps5vk_title_declares_high_frame_rate()) {
      /* A 60 Hz swapchain of a title that can ask for 120 Hz: an earlier
       * process may have left the output there, which a short vblank shows. */
      const uint64_t period = ps5vk_output_vblank_period_ns(video->handle);
      if (period != 0 && period <= PS5VK_OUTPUT_HIGH_REFRESH_LIMIT_NS) {
         const int restored = sceVideoOutConfigureOutput(video->handle, PS5VK_VIDEO_OUT_MODE_RESTORE,
                                                         NULL, NULL, NULL);
         ps5vk_output_note("found at 120 Hz (a vblank every %.3f ms), left by an earlier process; "
                           "59.94 Hz restored (0x%08x)",
                           (double)period / 1e6, (unsigned)restored);
      } else {
         ps5vk_output_note("59.94 Hz (the swapchain's surface is on the 60 Hz mode; a vblank every %.3f ms "
                           "with nothing flipping)",
                           (double)period / 1e6);
      }
   } else if (!high_frame_rate) {
      ps5vk_output_note("59.94 Hz (the swapchain's surface is on the 60 Hz mode)");
   } else {
      /* The surface's mode asked for the high-frame-rate output. */
      const int supported = sceVideoOutIsOutputSupported(video->handle,
                                                         PS5VK_VIDEO_OUT_MODE_HIGH_FRAME_RATE, NULL, NULL, NULL);
      /* pcsx2-vk (vk-285-133): 0 is "not supported", as ps5-opengl reads it;
       * vk-285-131 had taken the 0 for an accepted request. A refusal is not an
       * error: the swapchain presents at 59.94 Hz and says so. */
      const int configured =
         supported > 0 ? sceVideoOutConfigureOutput(video->handle,
                                                    PS5VK_VIDEO_OUT_MODE_HIGH_FRAME_RATE, NULL, NULL, NULL)
                       : -1;
      if (supported > 0 && configured == 0) {
         video->high_frame_rate = true;
         const uint64_t period = ps5vk_output_vblank_period_ns(video->handle);
         if (period == 0 || period > PS5VK_OUTPUT_HIGH_REFRESH_LIMIT_NS) {
            /* pcsx2-vk (133r57e): neither believed nor given up yet (it was
             * given up here, and 59.94 Hz restored, up to 133r57c). */
            confirm_with_flips = true;
            idle_period = period;
         } else {
            refresh = PS5VK_DISPLAY_HIGH_REFRESH_MILLIHERTZ;
            ps5vk_output_note("119.88 Hz selected, a vblank every %.3f ms", (double)period / 1e6);
         }
      } else if (supported > 0) {
         /* A refused request is followed by the restore all the same, so the
          * output is in a known mode whatever the refusal left. */
         const int restored = sceVideoOutConfigureOutput(
            video->handle, PS5VK_VIDEO_OUT_MODE_RESTORE, NULL, NULL, NULL);
         /* The console refuses with 0x80290016 when the title's param.json
          * does not declare high frame rates, and at a 1080p output
          * resolution. */
         ps5vk_output_note("119.88 Hz refused (0x%08x, restore 0x%08x); presenting at 59.94 Hz",
                           (unsigned)configured, (unsigned)restored);
      } else {
         ps5vk_output_note("119.88 Hz not supported (sceVideoOutIsOutputSupported 0x%08x); "
                           "presenting at 59.94 Hz",
                           (unsigned)supported);
      }
   }
   int result = sceVideoOutSetFlipRate(video->handle, 0);
   if (result != 0) {
      ps5vk_video_out_close(video);
      return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                       "sceVideoOutSetFlipRate failed: 0x%08x", (unsigned)result);
   }
   const size_t bytes = (size_t)(ps5vk_swapchain_images() * PS5VK_SWAPCHAIN_IMAGE_BYTES);
   result = ps5vk_direct_mapping_create(&video->buffers, bytes, PS5VK_SWAPCHAIN_ALIGNMENT);
   if (result != 0) {
      ps5vk_video_out_close(video);
      return vk_errorf(device, VK_ERROR_OUT_OF_DEVICE_MEMORY,
                       "the framebuffers could not be mapped in the address window: 0x%08x",
                       (unsigned)result);
   }
   memset(video->buffers.address, 0, bytes);
   ps5vk_flush_cpu_cache(video->buffers.address, bytes);

   struct ps5vk_video_out_buffer buffers[PS5VK_SWAPCHAIN_IMAGES_MAX];
   for (uint32_t index = 0; index < ps5vk_swapchain_images(); index++)
      buffers[index] = (struct ps5vk_video_out_buffer){
         .data = (uint8_t *)video->buffers.address + index * PS5VK_SWAPCHAIN_IMAGE_BYTES,
      };
   uint8_t attribute[PS5VK_VIDEO_OUT_ATTRIBUTE_BYTES] = {0};
   sceVideoOutSetBufferAttribute2(attribute, PS5VK_VIDEO_OUT_PIXEL_FORMAT_SDR, 0,
                                  PS5VK_DISPLAY_WIDTH, PS5VK_DISPLAY_HEIGHT, 0, 0, 0);
   result = sceVideoOutRegisterBuffers2(video->handle, 0, 0, buffers, ps5vk_swapchain_images(),
                                        attribute, 0, NULL);
   if (result != 0) {
      ps5vk_video_out_close(video);
      return vk_errorf(device, VK_ERROR_INITIALIZATION_FAILED,
                       "sceVideoOutRegisterBuffers2 failed: 0x%08x", (unsigned)result);
   }
   video->registered = true;
   if (confirm_with_flips) {
      uint64_t period = 0;
      unsigned checks = 0;
      while (checks < PS5VK_OUTPUT_FLIP_CHECKS) {
         period = ps5vk_output_flip_period_ns(video);
         checks++;
         /* 119.88 Hz, 59.94 Hz or no answer: another check would say the same. */
         if (period <= PS5VK_OUTPUT_DEFAULT_REFRESH_LIMIT_NS || checks == PS5VK_OUTPUT_FLIP_CHECKS)
            break;
         sceKernelUsleep(PS5VK_OUTPUT_FLIP_RETRY_MICROSECONDS);
      }
      if (period != 0 && period <= PS5VK_OUTPUT_HIGH_REFRESH_LIMIT_NS) {
         refresh = PS5VK_DISPLAY_HIGH_REFRESH_MILLIHERTZ;
         ps5vk_output_note("119.88 Hz selected, a flip every %.3f ms (flip check %u; with nothing flipping a "
                           "vblank came every %.3f ms, as on a display with a variable refresh rate)",
                           (double)period / 1e6, checks, (double)idle_period / 1e6);
      } else {
         const int restored = sceVideoOutConfigureOutput(video->handle, PS5VK_VIDEO_OUT_MODE_RESTORE,
                                                         NULL, NULL, NULL);
         for (unsigned wait = 0; restored == 0 && wait < 2; wait++)
            if (sceVideoOutWaitVblank(video->handle) != 0)
               break;
         video->high_frame_rate = false;
         ps5vk_output_note("119.88 Hz accepted, but a vblank comes every %.3f ms and a flip every %.3f ms "
                           "(%u flip check(s)); the display is not refreshing at 120 Hz, so 59.94 Hz is "
                           "restored (0x%08x)",
                           (double)idle_period / 1e6, (double)period / 1e6, checks, (unsigned)restored);
      }
   }
   ps5vk_output_refresh = refresh;
   pthread_mutex_lock(&ps5vk_output_lock);
   ps5vk_output_current = video;
   pthread_mutex_unlock(&ps5vk_output_lock);
   return VK_SUCCESS;
}

/* --- VK_KHR_swapchain ------------------------------------------------------ */

static VkResult
ps5vk_swapchain_create_images(struct ps5vk_device *device, struct ps5vk_swapchain *swapchain,
                              const VkSwapchainCreateInfoKHR *info,
                              const struct ps5vk_video_out *video)
{
   const VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D,
      .format = info->imageFormat,
      .extent = {PS5VK_DISPLAY_WIDTH, PS5VK_DISPLAY_HEIGHT, 1},
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = info->imageUsage,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };
   for (uint32_t index = 0; index < ps5vk_swapchain_images(); index++) {
      struct ps5vk_image *const image =
         vk_image_create(&device->vk, &image_info, NULL, sizeof(*image));
      if (!image)
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      image->storage = PS5VK_IMAGE_STORAGE_TILES;
      image->size = PS5VK_SWAPCHAIN_IMAGE_BYTES;
      image->alignment = PS5VK_SWAPCHAIN_ALIGNMENT;
      image->address =
         (uint64_t)(uintptr_t)video->buffers.address + index * PS5VK_SWAPCHAIN_IMAGE_BYTES;
      image->video = video->handle;
      image->buffer_index = index;
      ps5vk_image_cache_format(image);
      swapchain->images[index] = image;
   }
   return VK_SUCCESS;
}

static void
ps5vk_swapchain_free(struct ps5vk_device *device, struct ps5vk_swapchain *swapchain,
                     const VkAllocationCallbacks *allocator)
{
   /* pcsx2-vk: a flip the queue's worker still holds names this VideoOut
    * (PS5VK_ASYNC_SUBMIT), so it runs before VideoOut closes. */
   if (device->queue_initialized)
      ps5vk_queue_drain(&device->queue);
   for (uint32_t index = 0; index < ps5vk_swapchain_images(); index++) {
      if (swapchain->images[index])
         vk_image_destroy(&device->vk, NULL, &swapchain->images[index]->vk);
   }
   if (swapchain->video) {
      ps5vk_video_out_close(swapchain->video);
      vk_free(&device->vk.alloc, swapchain->video);
      device->video_out = NULL;
   }
   vk_object_free(&device->vk, allocator, swapchain);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_CreateSwapchainKHR(VkDevice _device, const VkSwapchainCreateInfoKHR *pCreateInfo,
                         const VkAllocationCallbacks *pAllocator, VkSwapchainKHR *pSwapchain)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   VK_FROM_HANDLE(ps5vk_swapchain, old, pCreateInfo->oldSwapchain);
   const VkSwapchainCreateInfoKHR *const info = pCreateInfo;
   /* Valid usage: the surface's capabilities, formats and present modes allow
    * these values, and oldSwapchain is not retired. The rule is the driver's to
    * enforce, but an application that breaks it gets a refusal naming the field
    * rather than an aborted title: an assertion gives it no VkResult and nothing
    * to act on (R4 of the vkQuake port's requests, measured when vkQuake asked
    * for TRANSFER_SRC usage the surface does not report). One sentence for the
    * first field that disagrees, in the order the structure declares them. */
   if (info->minImageCount > ps5vk_swapchain_images())
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "minImageCount %u is past the surface's maxImageCount %u",
                       info->minImageCount, ps5vk_swapchain_images());
   if (info->imageFormat != VK_FORMAT_B8G8R8A8_UNORM)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "imageFormat %d is not a format the surface reports: it reports "
                       "VK_FORMAT_B8G8R8A8_UNORM only",
                       (int)info->imageFormat);
   if (info->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "imageColorSpace %d is not the surface's: it reports "
                       "VK_COLOR_SPACE_SRGB_NONLINEAR_KHR only",
                       (int)info->imageColorSpace);
   if (info->imageExtent.width != PS5VK_DISPLAY_WIDTH ||
       info->imageExtent.height != PS5VK_DISPLAY_HEIGHT)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "imageExtent %ux%u is not the surface's %ux%u, its only extent",
                       info->imageExtent.width, info->imageExtent.height, PS5VK_DISPLAY_WIDTH,
                       PS5VK_DISPLAY_HEIGHT);
   if (info->imageArrayLayers != 1)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "imageArrayLayers %u is past the surface's maxImageArrayLayers 1",
                       info->imageArrayLayers);
   const VkImageUsageFlags supported_usage =
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   if ((info->imageUsage & ~supported_usage) != 0)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "imageUsage 0x%x asks for 0x%x outside the surface's supportedUsageFlags "
                       "(COLOR_ATTACHMENT_BIT | TRANSFER_SRC_BIT)",
                       (unsigned)info->imageUsage,
                       (unsigned)(info->imageUsage & ~supported_usage));
   if (info->presentMode != VK_PRESENT_MODE_FIFO_KHR)
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "presentMode %d is not a mode the surface reports: it reports "
                       "VK_PRESENT_MODE_FIFO_KHR only",
                       (int)info->presentMode);
   if (old && (old->retired || !old->video))
      return vk_errorf(device, VK_ERROR_UNKNOWN,
                       "oldSwapchain was already retired by another swapchain's creation");
   if (!old && device->video_out)
      return vk_errorf(device, VK_ERROR_NATIVE_WINDOW_IN_USE_KHR,
                       "VideoOut belongs to another swapchain");

   struct ps5vk_swapchain *const swapchain =
      vk_object_zalloc(&device->vk, pAllocator, sizeof(*swapchain), VK_OBJECT_TYPE_SWAPCHAIN_KHR);
   if (!swapchain)
      return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
   swapchain->acquired = UINT32_MAX;

   struct ps5vk_video_out *video = old ? old->video : NULL;
   if (!video) {
      video = vk_zalloc(&device->vk.alloc, sizeof(*video), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
      if (!video) {
         vk_object_free(&device->vk, pAllocator, swapchain);
         return vk_error(device, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      /* pcsx2-vk (vk-285-131): a surface made from the 119.88 Hz mode asks
       * VideoOut for its high-frame-rate output (ps5vk_video_out_open). */
      const VkIcdSurfaceDisplay *const display_surface =
         (const VkIcdSurfaceDisplay *)(uintptr_t)info->surface;
      struct ps5vk_physical_device *const physical =
         (struct ps5vk_physical_device *)device->vk.physical;
      const bool high_frame_rate =
         display_surface->base.platform == VK_ICD_WSI_PLATFORM_DISPLAY &&
         display_surface->displayMode == ps5vk_display_high_mode_handle(physical);
      const VkResult opened = ps5vk_video_out_open(device, video, high_frame_rate);
      if (opened != VK_SUCCESS) {
         vk_free(&device->vk.alloc, video);
         vk_object_free(&device->vk, pAllocator, swapchain);
         return opened;
      }
      swapchain->video = video;
      device->video_out = video;
   }
   const VkResult result = ps5vk_swapchain_create_images(device, swapchain, info, video);
   if (result != VK_SUCCESS) {
      ps5vk_swapchain_free(device, swapchain, pAllocator);
      return result;
   }
   if (old) {
      /* The new swapchain takes VideoOut over; the old one's images keep
       * their storage until it is destroyed, but can no longer be presented.
       * pcsx2-vk: the old one's queued flips run first (PS5VK_ASYNC_SUBMIT). */
      if (device->queue_initialized)
         ps5vk_queue_drain(&device->queue);
      swapchain->video = video;
      old->video = NULL;
      old->retired = true;
   }

   *pSwapchain = ps5vk_swapchain_to_handle(swapchain);
   return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL
ps5vk_DestroySwapchainKHR(VkDevice _device, VkSwapchainKHR _swapchain,
                          const VkAllocationCallbacks *pAllocator)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   VK_FROM_HANDLE(ps5vk_swapchain, swapchain, _swapchain);
   if (swapchain)
      ps5vk_swapchain_free(device, swapchain, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_GetSwapchainImagesKHR(VkDevice _device, VkSwapchainKHR _swapchain,
                            uint32_t *pSwapchainImageCount, VkImage *pSwapchainImages)
{
   (void)_device;
   VK_FROM_HANDLE(ps5vk_swapchain, swapchain, _swapchain);
   VK_OUTARRAY_MAKE_TYPED(VkImage, out, pSwapchainImages, pSwapchainImageCount);
   for (uint32_t index = 0; index < ps5vk_swapchain_images(); index++) {
      vk_outarray_append_typed(VkImage, &out, image)
         *image = ps5vk_image_to_handle(swapchain->images[index]);
   }
   return vk_outarray_status(&out);
}

static VkResult
ps5vk_swapchain_acquire(struct ps5vk_device *device, struct ps5vk_swapchain *swapchain,
                        uint64_t timeout, VkSemaphore _semaphore, VkFence _fence,
                        uint32_t *pImageIndex)
{
   VK_FROM_HANDLE(vk_semaphore, semaphore, _semaphore);
   VK_FROM_HANDLE(vk_fence, fence, _fence);
   if (swapchain->retired || !swapchain->video)
      return VK_ERROR_OUT_OF_DATE_KHR;
   if (swapchain->acquired != UINT32_MAX)
      return timeout == 0 ? VK_NOT_READY : VK_TIMEOUT;
   const uint32_t shown = swapchain->video->shown;
   const uint32_t index = shown == UINT32_MAX ? 0 : (shown + 1) % ps5vk_swapchain_images();
   /* The image is ready at once: the fence and semaphore signal now. */
   if (semaphore) {
      const VkResult result =
         vk_sync_signal(&device->vk, vk_semaphore_get_active_sync(semaphore), 0);
      if (result != VK_SUCCESS)
         return result;
   }
   if (fence) {
      const VkResult result = vk_sync_signal(&device->vk, vk_fence_get_active_sync(fence), 0);
      if (result != VK_SUCCESS)
         return result;
   }
   swapchain->acquired = index;
   *pImageIndex = index;
   return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_AcquireNextImageKHR(VkDevice _device, VkSwapchainKHR _swapchain, uint64_t timeout,
                          VkSemaphore semaphore, VkFence fence, uint32_t *pImageIndex)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   VK_FROM_HANDLE(ps5vk_swapchain, swapchain, _swapchain);
   return ps5vk_swapchain_acquire(device, swapchain, timeout, semaphore, fence, pImageIndex);
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_AcquireNextImage2KHR(VkDevice _device, const VkAcquireNextImageInfoKHR *pAcquireInfo,
                           uint32_t *pImageIndex)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   VK_FROM_HANDLE(ps5vk_swapchain, swapchain, pAcquireInfo->swapchain);
   return ps5vk_swapchain_acquire(device, swapchain, pAcquireInfo->timeout,
                                  pAcquireInfo->semaphore, pAcquireInfo->fence, pImageIndex);
}

/* The more severe of two presentation results. */
static VkResult
ps5vk_present_result(VkResult current, VkResult next)
{
   if (current == VK_ERROR_DEVICE_LOST || next == VK_SUCCESS)
      return current;
   if (next < 0 || current == VK_SUCCESS)
      return next;
   return current;
}

/* pcsx2-vk: asynchronous submission (ps5vk_private.h, PS5VK_ASYNC_SUBMIT). The
 * frame this present shows may still be queued for the worker, so the flip is
 * queued behind it instead of submitted here, and the worker -- not this
 * thread -- waits for and consumes the semaphores the frame signals. The flip
 * still reaches the GPU after the frame's words, as on the synchronous path.
 * The swapchain's own state (the image shown, the one acquired) changes here,
 * on the application's thread, as it does there. */
static VkResult
ps5vk_queue_present_async(struct ps5vk_queue *queue, const VkPresentInfoKHR *pPresentInfo)
{
   const uint64_t started = queue->profile.enabled ? os_time_get_nano() : 0;
   struct vk_sync *stack_waits[4];
   struct vk_sync **waits = stack_waits;
   const uint32_t wait_count = pPresentInfo->waitSemaphoreCount;
   if (wait_count > ARRAY_SIZE(stack_waits)) {
      waits = malloc(wait_count * sizeof(*waits));
      if (waits == NULL)
         return vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
   }
   for (uint32_t i = 0; i < wait_count; i++) {
      VK_FROM_HANDLE(vk_semaphore, semaphore, pPresentInfo->pWaitSemaphores[i]);
      waits[i] = vk_semaphore_get_active_sync(semaphore);
   }
   bool waits_queued = false;
   VkResult overall = VK_SUCCESS;
   for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
      VK_FROM_HANDLE(ps5vk_swapchain, swapchain, pPresentInfo->pSwapchains[i]);
      const uint32_t index = pPresentInfo->pImageIndices[i];
      VkResult result = VK_ERROR_OUT_OF_DATE_KHR;
      if (!swapchain->retired && swapchain->video) {
         assert(swapchain->acquired == index);
         struct ps5vk_video_out *const video = swapchain->video;
         /* The first flip queued carries the semaphores. */
         result = ps5vk_queue_flip_async(queue, video->handle, index, ++video->flip_marker,
                                         waits_queued ? NULL : waits,
                                         waits_queued ? 0 : wait_count);
         if (result == VK_SUCCESS) {
            waits_queued = true;
            video->shown = index;
         }
      }
      swapchain->acquired = UINT32_MAX;
      if (pPresentInfo->pResults)
         pPresentInfo->pResults[i] = result;
      overall = ps5vk_present_result(overall, result);
   }
   /* No flip took the semaphores (every swapchain out of date): they are
    * consumed here, after the frames that signal them. */
   if (!waits_queued && wait_count != 0) {
      ps5vk_queue_drain(queue);
      struct ps5vk_device *const device =
         container_of(queue->vk.base.device, struct ps5vk_device, vk);
      for (uint32_t i = 0; i < wait_count; i++) {
         if (vk_sync_wait(&device->vk, waits[i], 0, VK_SYNC_WAIT_COMPLETE, UINT64_MAX) ==
             VK_SUCCESS)
            vk_sync_reset(&device->vk, waits[i]);
      }
   }
   if (waits != stack_waits)
      free(waits);
   if (queue->profile.enabled)
      p_atomic_add(&queue->profile.app_ns, os_time_get_nano() - started);
   return overall;
}

VKAPI_ATTR VkResult VKAPI_CALL
ps5vk_QueuePresentKHR(VkQueue _queue, const VkPresentInfoKHR *pPresentInfo)
{
   VK_FROM_HANDLE(ps5vk_queue, queue, _queue);
   struct ps5vk_device *const device =
      container_of(queue->vk.base.device, struct ps5vk_device, vk);
   if (device->async_submit) {
      /* The worker's failures reach the application here and at its next
       * submission or fence wait. */
      if (vk_device_is_lost(&device->vk))
         return VK_ERROR_DEVICE_LOST;
      return ps5vk_queue_present_async(queue, pPresentInfo);
   }
   /* pcsx2-vk: a switch from asynchronous submission: the queued jobs run
    * first. */
   ps5vk_queue_drain(queue);

   /* Submission is synchronous, so the semaphores a present waits on were
    * signalled when their submissions returned; waiting confirms it, and the
    * present consumes them. */
   for (uint32_t i = 0; i < pPresentInfo->waitSemaphoreCount; i++) {
      VK_FROM_HANDLE(vk_semaphore, semaphore, pPresentInfo->pWaitSemaphores[i]);
      struct vk_sync *const sync = vk_semaphore_get_active_sync(semaphore);
      VkResult result = vk_sync_wait(&device->vk, sync, 0, VK_SYNC_WAIT_COMPLETE, UINT64_MAX);
      if (result == VK_SUCCESS)
         result = vk_sync_reset(&device->vk, sync);
      if (result != VK_SUCCESS)
         return result;
   }

   VkResult overall = VK_SUCCESS;
   for (uint32_t i = 0; i < pPresentInfo->swapchainCount; i++) {
      VK_FROM_HANDLE(ps5vk_swapchain, swapchain, pPresentInfo->pSwapchains[i]);
      const uint32_t index = pPresentInfo->pImageIndices[i];
      VkResult result = VK_ERROR_OUT_OF_DATE_KHR;
      if (!swapchain->retired && swapchain->video) {
         /* Valid usage: the image was acquired and not yet presented. */
         assert(swapchain->acquired == index);
         struct ps5vk_video_out *const video = swapchain->video;
         /* The flip is shown at the next vblank; the present does not wait for
          * it (ps5vk_queue_flip). The buffer it replaces is the next one
          * acquired, and rendering into it waits on the GPU until the display
          * has left it. */
         result = ps5vk_queue_flip(queue, video->handle, index, ++video->flip_marker, false);
         if (result == VK_SUCCESS)
            video->shown = index;
      }
      swapchain->acquired = UINT32_MAX;
      if (pPresentInfo->pResults)
         pPresentInfo->pResults[i] = result;
      overall = ps5vk_present_result(overall, result);
   }
   return overall;
}

int
ps5vk_debug_video_handle(VkDevice _device)
{
   VK_FROM_HANDLE(ps5vk_device, device, _device);
   return device != NULL && device->video_out != NULL ? device->video_out->handle : -1;
}
