/*
 * SPDX-License-Identifier: MIT
 *
 * Deadcast's build of malisx2 for NextUI's H700 handhelds (shell/h700/build.sh), in place of
 * mali_wsi_linux.c and mali_wsi_fbdev.c: the system has no GBM and no libdrm, and Deadcast presents nothing
 * through Vulkan (it renders into fb0's pages itself, imported as a dma-buf: core/rend/vulkan/panel.h).
 * Mesa's WSI is set up headless, with no display node.
 */

#include "mali_vk.h"

#include <vulkan/vk_icd.h>

#include "wsi_common.h"

#include "util/xmlconfig.h"

static PFN_vkVoidFunction VKAPI_PTR
mali_wsi_proc_addr(VkPhysicalDevice pdevice, const char *pName)
{
   VK_FROM_HANDLE(mali_physical_device, pdev, pdevice);
   return vk_instance_get_proc_addr_unchecked(pdev->vk.instance, pName);
}

VkResult
mali_wsi_init(struct mali_physical_device *pdev)
{
   const VkAllocationCallbacks *alloc = &pdev->vk.instance->alloc;

   struct wsi_device *wsi = vk_zalloc(alloc, sizeof(*wsi), 8,
                                      VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
   if (!wsi)
      return vk_error(pdev, VK_ERROR_OUT_OF_HOST_MEMORY);

   pdev->drm_fd = -1;
   VkResult result = wsi_device_init(wsi, mali_physical_device_to_handle(pdev),
                                     mali_wsi_proc_addr, alloc, -1, NULL,
                                     &(struct wsi_device_options){.sw_device = false});
   if (result != VK_SUCCESS) {
      vk_free(alloc, wsi);
      return result;
   }
   wsi->supports_modifiers = false;
   wsi->no_dma_buf_implicit_sync = true;

   pdev->wsi = wsi;
   pdev->vk.wsi_device = wsi;
   return VK_SUCCESS;
}

void
mali_wsi_finish(struct mali_physical_device *pdev)
{
   pdev->vk.wsi_device = NULL;
   if (pdev->wsi) {
      wsi_device_finish(pdev->wsi, &pdev->vk.instance->alloc);
      vk_free(&pdev->vk.instance->alloc, pdev->wsi);
      pdev->wsi = NULL;
   }
}

/* No display to scan out on: only VK_KHR_display's swapchains ask for this. */
VkResult
mali_wsi_alloc_scanout(struct mali_physical_device *pdev, VkFormat format, unsigned width,
                       unsigned height, uint32_t *stride, uint64_t *size, int *fd)
{
   return vk_error(pdev, VK_ERROR_FEATURE_NOT_PRESENT);
}

/* Mesa's XML-config lookups, for the link only (as in mali_wsi_linux.c). */
unsigned char
driCheckOption(const driOptionCache *cache, const char *name, driOptionType type)
{
   return 0;
}

unsigned char
driQueryOptionb(const driOptionCache *cache, const char *name)
{
   return 0;
}
