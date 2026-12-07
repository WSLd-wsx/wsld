/* SPDX-License-Identifier: MIT */
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan_core.h"

static void query_images(PFN_vkGetPhysicalDeviceImageFormatProperties2 query,
                         VkPhysicalDevice device, VkFormat format,
                         const char *format_name, VkImageTiling tiling,
                         const VkDrmFormatModifierPropertiesEXT *modifier)
{
   const VkExternalMemoryHandleTypeFlagBits handles[] = {
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
   };
   const VkImageUsageFlags usage[] = {
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
         VK_IMAGE_USAGE_STORAGE_BIT,
      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
         VK_IMAGE_USAGE_SAMPLED_BIT,
   };
   const VkImageCreateFlags flags[] = {
      VK_IMAGE_CREATE_ALIAS_BIT, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, 0,
   };
   const char *profiles[] = {"canvas-alias", "sampled-storage", "sampled-copy"};
   for (size_t h = 0; h < sizeof(handles) / sizeof(*handles); h++) {
      const VkPhysicalDeviceExternalImageFormatInfo external = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
         .handleType = handles[h],
      };
      const VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
         .pNext = &external,
         .drmFormatModifier = modifier ? modifier->drmFormatModifier : 0,
         .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      };
      for (size_t p = 0; p < sizeof(usage) / sizeof(*usage); p++) {
         const VkPhysicalDeviceImageFormatInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = modifier ? (const void *)&drm : &external,
            .format = format, .type = VK_IMAGE_TYPE_2D, .tiling = tiling,
            .usage = usage[p], .flags = flags[p],
         };
         VkExternalImageFormatProperties props = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
         };
         VkImageFormatProperties2 result = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &props,
         };
         const VkResult status = query(device, &info, &result);
         VkExternalMemoryProperties memory = {0};
         if (status == VK_SUCCESS) memory = props.externalMemoryProperties;
         printf("%s\t%s\t%s\t%u\t0x%016" PRIx64 "\t%u\t%d\t0x%x\t0x%x\t0x%x\n",
                format_name, profiles[p], h == 0 ? "OPAQUE_FD" : "DMA_BUF",
                tiling, drm.drmFormatModifier, modifier ? modifier->drmFormatModifierPlaneCount : 0,
                status, memory.externalMemoryFeatures, memory.compatibleHandleTypes,
                memory.exportFromImportedHandleTypes);
      }
   }
}

int main(void)
{
   void *loader = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
   if (!loader) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(loader, "vkGetInstanceProcAddr");
   if (!get) return 1;
   PFN_vkCreateInstance create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   const VkApplicationInfo app = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1,
   };
   const VkInstanceCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
   };
   VkInstance instance;
   if (!create || create(&info, NULL, &instance) != VK_SUCCESS) return 1;

   PFN_vkEnumeratePhysicalDevices enumerate = (PFN_vkEnumeratePhysicalDevices)
      get(instance, "vkEnumeratePhysicalDevices");
   PFN_vkGetPhysicalDeviceProperties device_properties = (PFN_vkGetPhysicalDeviceProperties)
      get(instance, "vkGetPhysicalDeviceProperties");
   PFN_vkEnumerateDeviceExtensionProperties extensions = (PFN_vkEnumerateDeviceExtensionProperties)
      get(instance, "vkEnumerateDeviceExtensionProperties");
   PFN_vkGetPhysicalDeviceFormatProperties2 format_properties = (PFN_vkGetPhysicalDeviceFormatProperties2)
      get(instance, "vkGetPhysicalDeviceFormatProperties2");
   PFN_vkGetPhysicalDeviceImageFormatProperties2 query = (PFN_vkGetPhysicalDeviceImageFormatProperties2)
      get(instance, "vkGetPhysicalDeviceImageFormatProperties2");
   PFN_vkGetPhysicalDeviceExternalSemaphoreProperties semaphore = (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)
      get(instance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
   PFN_vkDestroyInstance destroy = (PFN_vkDestroyInstance)get(instance, "vkDestroyInstance");
   if (!enumerate || !device_properties || !extensions || !format_properties || !query ||
       !semaphore || !destroy) return 1;
   uint32_t count = 1;
   VkPhysicalDevice device;
   if (enumerate(instance, &count, &device) != VK_SUCCESS || count != 1) {
      fprintf(stderr, "Select exactly one Vulkan device through the ICD loader.\n");
      return 1;
   }

   VkPhysicalDeviceProperties properties;
   device_properties(device, &properties);
   printf("# query-only device=%s vendor=0x%x device=0x%x\n",
          properties.deviceName, properties.vendorID, properties.deviceID);
   VkExtensionProperties ext[512];
   count = sizeof(ext) / sizeof(*ext);
   if (extensions(device, NULL, &count, ext) != VK_SUCCESS) return 1;
   int has_modifiers = 0;
   for (uint32_t i = 0; i < count; ++i)
      if (!strcmp(ext[i].extensionName, VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME))
         has_modifiers = 1;

   const struct { VkFormat format; const char *name; } formats[] = {
      {VK_FORMAT_R8G8B8A8_UNORM, "RGBA8"}, {VK_FORMAT_B8G8R8A8_UNORM, "BGRA8"},
      {VK_FORMAT_R8G8B8A8_SRGB, "RGBA8_SRGB"}, {VK_FORMAT_B8G8R8A8_SRGB, "BGRA8_SRGB"},
      {VK_FORMAT_A2B10G10R10_UNORM_PACK32, "RGB10A2"},
      {VK_FORMAT_R16G16B16A16_SFLOAT, "RGBA16F"},
      {VK_FORMAT_G8_B8R8_2PLANE_420_UNORM, "NV12"},
      {VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, "P010"},
   };
   puts("format\tprofile\thandle\ttiling\tmodifier\tmodifier_planes\tvk_result\texternal_features\tcompatible_handles\treexport_handles");
   for (size_t i = 0; i < sizeof(formats) / sizeof(*formats); ++i) {
      const VkFormat format = formats[i].format;
      const char *name = formats[i].name;
      query_images(query, device, format, name, VK_IMAGE_TILING_OPTIMAL, NULL);
      query_images(query, device, format, name, VK_IMAGE_TILING_LINEAR, NULL);
      if (!has_modifiers) continue;
      VkDrmFormatModifierPropertiesEXT modifiers[256];
      VkDrmFormatModifierPropertiesListEXT list = {
         .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT,
         .drmFormatModifierCount = sizeof(modifiers) / sizeof(*modifiers),
         .pDrmFormatModifierProperties = modifiers,
      };
      VkFormatProperties2 fp = {
         .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list,
      };
      format_properties(device, format, &fp);
      for (uint32_t m = 0; m < list.drmFormatModifierCount; ++m)
         query_images(query, device, format, name, VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, &modifiers[m]);
   }

   const VkExternalSemaphoreHandleTypeFlagBits sync_handles[] = {
      VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
      VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
   };
   for (size_t i = 0; i < sizeof(sync_handles) / sizeof(*sync_handles); ++i) {
      const VkPhysicalDeviceExternalSemaphoreInfo si = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
         .handleType = sync_handles[i],
      };
      VkExternalSemaphoreProperties sp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
      semaphore(device, &si, &sp);
      printf("# semaphore handle=0x%x features=0x%x compatible=0x%x reexport=0x%x\n",
             si.handleType, sp.externalSemaphoreFeatures, sp.compatibleHandleTypes,
             sp.exportFromImportedHandleTypes);
   }
   destroy(instance, NULL);
   dlclose(loader);
   return 0;
}
