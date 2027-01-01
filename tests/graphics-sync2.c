// SPDX-License-Identifier: MIT
// Run the direct producer on a software device. Inspect the outgoing external
// release, then substitute a local transfer dependency for the readback.
#define main dmabuf_main
#include "../integration/graphics-kms/vulkan-dmabuf.c"
#undef main

static unsigned barriers;
static unsigned submissions;
static struct endpoint endpoint;
static struct storage storage;

static VKAPI_ATTR VkResult VKAPI_CALL checked_submit(VkQueue queue, uint32_t count,
                                                     const VkSubmitInfo2 *submit, VkFence fence)
{
    CHECK(queue == endpoint.queue && count == 1 && fence == endpoint.fence);
    CHECK(submit->commandBufferInfoCount == 1 &&
          submit->pCommandBufferInfos[0].commandBuffer == endpoint.cmd);
    // The direct frame has no semaphore. Each later upload signals exactly
    // once and the next download consumes that binary payload.
    unsigned signal = submissions % 2, wait = submissions && !signal;
    CHECK(submit->signalSemaphoreInfoCount == signal && submit->waitSemaphoreInfoCount == wait);
    if (signal || wait) {
        const VkSemaphoreSubmitInfo *info = signal ? submit->pSignalSemaphoreInfos : submit->pWaitSemaphoreInfos;
        CHECK(info && info->semaphore == endpoint.semaphore && !info->value &&
              info->stageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    }
    ++submissions;
    return vkQueueSubmit2(queue, count, submit, fence);
}

static VKAPI_ATTR void VKAPI_CALL local_barrier(VkCommandBuffer cmd, const VkDependencyInfo *info)
{
    CHECK(cmd == endpoint.cmd && info->imageMemoryBarrierCount == 1);
    VkImageMemoryBarrier2 image = info->pImageMemoryBarriers[0];
    CHECK(image.image == storage.image && image.newLayout == VK_IMAGE_LAYOUT_GENERAL);
    CHECK(image.subresourceRange.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT &&
          !image.subresourceRange.baseMipLevel && image.subresourceRange.levelCount == 1 &&
          !image.subresourceRange.baseArrayLayer && image.subresourceRange.layerCount == 1);
    if (barriers++ == 0) {
        CHECK(image.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED &&
              image.srcQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED &&
              image.dstQueueFamilyIndex == VK_QUEUE_FAMILY_IGNORED &&
              image.dstStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT &&
              image.dstAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
    } else if (barriers == 2) {
        CHECK(image.oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
              image.srcQueueFamilyIndex == endpoint.family &&
              image.dstQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL &&
              image.srcStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT &&
              image.srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT && !image.dstAccessMask);
        image.srcQueueFamilyIndex = image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        image.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        image.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    } else {
        CHECK(barriers == 3 && image.oldLayout == VK_IMAGE_LAYOUT_GENERAL &&
              image.srcQueueFamilyIndex == VK_QUEUE_FAMILY_EXTERNAL &&
              image.dstQueueFamilyIndex == endpoint.family &&
              image.dstStageMask == VK_PIPELINE_STAGE_2_TRANSFER_BIT &&
              image.dstAccessMask == VK_ACCESS_2_TRANSFER_READ_BIT && !image.srcAccessMask);
        image.srcQueueFamilyIndex = image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    }
    VkDependencyInfo local = *info;
    local.pImageMemoryBarriers = &image;
    vkCmdPipelineBarrier2(cmd, &local);
}

// Exercise the probe's dedicated import/export chain on a CPU device.
// Only host-coherent linear memory is mapped. No DMA-BUF claim is made.
static void relay_linear(VkPhysicalDevice gpu, VkDeviceCreateInfo device)
{
    const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    const VkImageUsageFlags flags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkPhysicalDeviceExternalImageFormatInfo external = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO, .handleType = type};
    VkPhysicalDeviceImageFormatInfo2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &external, .type = VK_IMAGE_TYPE_2D, .tiling = VK_IMAGE_TILING_LINEAR,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .usage = flags};
    VkExternalImageFormatProperties caps = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 result = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &caps};
    VK(vkGetPhysicalDeviceImageFormatProperties2(gpu, &query, &result));
    CHECK(can_reexport(caps.externalMemoryProperties, type));
    const char *ext = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
    device.enabledExtensionCount = 1;
    device.ppEnabledExtensionNames = &ext;
    VkExternalMemoryImageCreateInfo share = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = type};
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &share,
        .imageType = query.type, .format = query.format, .extent = {257, 129, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = query.tiling, .usage = flags, .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED};
    int fd = -1;
    for (unsigned step = 0; step < 3; ++step) {
        struct endpoint e = {.gpu = gpu};
        struct storage s = {0};
        VK(vkCreateDevice(gpu, &device, NULL, &e.dev));
        VK(vkCreateImage(e.dev, &image, NULL, &s.image));
        VkMemoryPropertyFlags properties = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if (step)
            bind_twice(&e, &s, &image, fd, step == 1, type, properties, step == 1);
        else
            bind_external_image(&e, &s, fd, 0, type, properties);
        CHECK(s.dropped_import == step);
        if (step != 1) {
            VkImageSubresource sub = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
            VkSubresourceLayout layout;
            vkGetImageSubresourceLayout(e.dev, s.image, &sub, &layout);
            CHECK(layout.rowPitch >= 257 * 4);
            void *ptr;
            VK(vkMapMemory(e.dev, s.shared, 0, VK_WHOLE_SIZE, 0, &ptr));
            for (unsigned y = 0; y < 129; ++y) {
                uint8_t *row = (uint8_t *)ptr + layout.offset + y * layout.rowPitch;
                for (unsigned x = 0; x < 257 * 4; ++x) {
                    uint8_t expected = value(y * 257 * 4 + x, 59, 0);
                    if (step == 0) row[x] = expected;
                    else CHECK(row[x] == expected);
                }
            }
            vkUnmapMemory(e.dev, s.shared);
        }
        if (step != 2) fd = export_image_fd(&e, s.shared, type);
        vkDestroyImage(e.dev, s.image, NULL);
        vkFreeMemory(e.dev, s.shared, NULL);
        vkDestroyDevice(e.dev, NULL);
    }
    puts("PASS software Vulkan OPAQUE_FD re-export across three device lifetimes, both import release orders");
}

int main(void)
{
    for (unsigned mask = 0; mask < 16; ++mask) {
        VkExternalMemoryProperties caps = {
            .compatibleHandleTypes = mask & 1 ? DMA : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
            .exportFromImportedHandleTypes = mask & 2 ? DMA : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
            .externalMemoryFeatures = VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT |
                (mask & 4 ? VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT : 0) |
                (mask & 8 ? VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT : 0)};
        CHECK(can_reexport(caps, DMA) == (mask == 15));
    }
    struct endpoint *e = &endpoint;
    struct storage *s = &storage;
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    const VkInstanceCreateInfo instance = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK(vkCreateInstance(&instance, NULL, &e->instance));
    uint32_t count = 1;
    VK(vkEnumeratePhysicalDevices(e->instance, &count, &e->gpu));
    CHECK(count == 1);
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(e->gpu, &properties);
    CHECK(properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && properties.apiVersion >= VK_API_VERSION_1_3);
    VkQueueFamilyProperties families[32];
    count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(e->gpu, &count, families);
    while (e->family < count && !(families[e->family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++e->family;
    CHECK(e->family < count);
    const float priority = 1;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = e->family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
    relay_linear(e->gpu, device);
    create_endpoint(e, device, 1);
    CHECK(e->submit2 && e->barrier2);
    e->barrier2 = local_barrier;
    e->submit2 = checked_submit;
    VkExtent3D size = {257, 129, 1};
    size_t length = size.width * size.height * 4;
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = size, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateImage(e->dev, &image, NULL, &s->image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(e->dev, s->image, &req);
    s->shared = allocate(e, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL);
    VK(vkBindImageMemory(e->dev, s->image, s->shared, 0));
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = length,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateBuffer(e->dev, &buffer, NULL, &s->buffer));
    vkGetBufferMemoryRequirements(e->dev, s->buffer, &req);
    s->staging = allocate(e, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VK(vkBindBufferMemory(e->dev, s->buffer, s->staging, 0));
    void *mapped;
    VK(vkMapMemory(e->dev, s->staging, 0, length, 0, &mapped));
    s->bytes = mapped;
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK(vkCreateSemaphore(e->dev, &sem, NULL, &e->semaphore));
    for (unsigned pass = 0; pass < 3; ++pass) {
        barriers = 0;
        for (size_t i = 0; i < length; ++i) s->bytes[i] = value(i, 13 + pass, 0);
        transfer(e, s, size, pass ? WRITE : PRESENT, 1);
        VK(vkWaitForFences(e->dev, 1, &e->fence, VK_TRUE, timeout));
        CHECK(barriers == 2);
        memset(mapped, 0, length);
        transfer(e, s, size, pass ? ACQUIRE_READ : READ_AGAIN, pass != 0);
        VK(vkWaitForFences(e->dev, 1, &e->fence, VK_TRUE, timeout));
        CHECK(barriers == (pass ? 3u : 2u));
        for (size_t i = 0; i < length; ++i) CHECK(s->bytes[i] == value(i, 13 + pass, 0));
    }
    CHECK(submissions == 5);
    destroy_storage(e, s);
    disconnect_gpu(e);
    puts("PASS local synchronization2 upload, legacy readback and two semaphore roundtrips");
}
