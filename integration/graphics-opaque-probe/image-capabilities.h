/* SPDX-License-Identifier: MIT */
/* Query exact external-image profiles; no allocation or presentation claim. */
static int wsx_image_capabilities(PFN_vkGetInstanceProcAddr get,
   VkInstance instance, VkPhysicalDevice physical, int native_modifiers)
{
   PFN_vkGetPhysicalDeviceImageFormatProperties2 query =
      (PFN_vkGetPhysicalDeviceImageFormatProperties2)get(instance,"vkGetPhysicalDeviceImageFormatProperties2");
   PFN_vkGetPhysicalDeviceExternalSemaphoreProperties semaphore =
      (PFN_vkGetPhysicalDeviceExternalSemaphoreProperties)get(instance,"vkGetPhysicalDeviceExternalSemaphoreProperties");
   if (!query || !semaphore) return 0;
   const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM,VK_FORMAT_R8G8B8A8_UNORM,
      VK_FORMAT_B8G8R8A8_SRGB,VK_FORMAT_R8G8B8A8_SRGB};
   const struct {
      VkImageUsageFlags usage;
      VkImageCreateFlags flags;
   } profiles[] = {
      {VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, 0},
      {VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0},
      {VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
         VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
         VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT,
         VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT},
   };
   int complete=1;
   printf("{\"image_capability_query\":true,\"handle_type\":%u,\"profiles\":[",
      (unsigned)VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT);
   unsigned count=0;
   for (unsigned f=0;f<sizeof(formats)/sizeof(formats[0]);f++)
      for (unsigned t=0;t<2;t++)
         for (unsigned u=0;u<sizeof(profiles)/sizeof(profiles[0]);u++) {
            VkPhysicalDeviceExternalImageFormatInfo external={
               .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
               .handleType=VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
            VkPhysicalDeviceImageFormatInfo2 info={
               .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,.pNext=&external,
               .format=formats[f],.type=VK_IMAGE_TYPE_2D,
               .tiling=t ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL,.usage=profiles[u].usage,.flags=profiles[u].flags};
            const VkFormat view_formats[] = {formats[f % 2], formats[f % 2 + 2]};
            const VkImageFormatListCreateInfo views = {
               .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
               .viewFormatCount = 2,
               .pViewFormats = view_formats,
            };
            if (!t && u == 2) {
               info.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT | VK_IMAGE_CREATE_ALIAS_BIT;
               external.pNext = &views;
            }
            VkExternalImageFormatProperties properties={
               .sType=VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
            VkImageFormatProperties2 result={
               .sType=VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,.pNext=&properties};
            VkResult status=query(physical,&info,&result);
            if (status!=VK_SUCCESS && status!=VK_ERROR_FORMAT_NOT_SUPPORTED) complete=0;
            /* Outputs are not capability evidence after an unsuccessful call. */
            if (status!=VK_SUCCESS) {
               memset(&result.imageFormatProperties,0,sizeof(result.imageFormatProperties));
               memset(&properties.externalMemoryProperties,0,sizeof(properties.externalMemoryProperties));
            }
            printf("%s{\"format\":%u,\"tiling\":%u,\"usage\":%u,\"flags\":%u,"
               "\"vk_result\":%d,\"external_features\":%u,\"compatible_handles\":%u,"
               "\"export_from_imported_handles\":%u,\"max_width\":%u,\"max_height\":%u,"
               "\"sample_counts\":%u}",count++ ? "," : "",(unsigned)info.format,
               (unsigned)info.tiling,(unsigned)info.usage,(unsigned)info.flags,status,
               properties.externalMemoryProperties.externalMemoryFeatures,
               properties.externalMemoryProperties.compatibleHandleTypes,
               properties.externalMemoryProperties.exportFromImportedHandleTypes,
               result.imageFormatProperties.maxExtent.width,result.imageFormatProperties.maxExtent.height,
               result.imageFormatProperties.sampleCounts);
         }
   VkPhysicalDeviceExternalSemaphoreInfo si={
      .sType=VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
      .handleType=VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   VkExternalSemaphoreProperties sp={.sType=VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
   semaphore(physical,&si,&sp);
   printf("],\"native_drm_modifiers\":%s,\"native_linear_modifier_profiles\":[",
      native_modifiers ? "true" : "false");
   if (native_modifiers) {
      for (unsigned f = 0; f < sizeof(formats) / sizeof(formats[0]); ++f) {
         const VkPhysicalDeviceExternalImageFormatInfo external = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT,
         };
         const VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifier = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .pNext = &external,
            .drmFormatModifier = 0,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
         };
         const VkPhysicalDeviceImageFormatInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &modifier,
            .format = formats[f],
            .type = VK_IMAGE_TYPE_2D,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage = profiles[2].usage,
            .flags = profiles[2].flags,
         };
         VkExternalImageFormatProperties properties = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
         };
         VkImageFormatProperties2 result = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
            .pNext = &properties,
         };
         const VkResult status = query(physical, &info, &result);
         if (status != VK_SUCCESS && status != VK_ERROR_FORMAT_NOT_SUPPORTED) complete = 0;
         printf("%s{\"format\":%u,\"modifier\":0,\"usage\":%u,\"flags\":%u,"
            "\"vk_result\":%d,\"external_features\":%u,\"compatible_handles\":%u}",
            f ? "," : "", (unsigned)info.format, (unsigned)info.usage, (unsigned)info.flags, status,
            status == VK_SUCCESS ? properties.externalMemoryProperties.externalMemoryFeatures : 0,
            status == VK_SUCCESS ? properties.externalMemoryProperties.compatibleHandleTypes : 0);
      }
   }
   printf("],\"binary_semaphore\":{\"handle_type\":%u,\"features\":%u,"
      "\"compatible_handles\":%u,\"export_from_imported_handles\":%u},"
      "\"query_completed\":%s,\"images_created\":0,\"gpu_submissions\":0,"
      "\"zero_copy_presentation_verified\":false}\n",(unsigned)si.handleType,
      sp.externalSemaphoreFeatures,sp.compatibleHandleTypes,sp.exportFromImportedHandleTypes,
      complete ? "true" : "false");
   return complete;
}
