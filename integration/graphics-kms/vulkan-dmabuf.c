// SPDX-License-Identifier: MIT
// Two independent Venus connections. No X server, Wayland or DRM master.
// Only the transfer buffers are mapped. Never treat a modifier pitch as CPU layout.
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define CHECK(c) do { if (!(c)) fail(#c, __LINE__, -1); } while (0)
#define VK(c) do { VkResult r_ = (c); if (r_ != VK_SUCCESS) fail(#c, __LINE__, r_); } while (0)
#define DMA VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define SYNC VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
#define PROC(ep, name) ((PFN_##name)vkGetDeviceProcAddr((ep)->dev, #name))
static const uint64_t modifier = UINT64_C(0x7f57535800000001);
static const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
static const uint64_t timeout = UINT64_C(5000000000);

static void fail(const char *expr, int line, int result)
{
    fprintf(stderr, "FAIL DMA-BUF %s line=%d result=%d\n", expr, line, result);
    exit(1);
}

struct endpoint {
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice dev;
    uint32_t family;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore semaphore;
};

struct storage {
    VkImage image;
    VkBuffer buffer;
    VkDeviceMemory shared, staging;
    unsigned char *bytes;
};

static void connect_gpu(struct endpoint *e, dev_t render, int producer)
{
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX DMA-BUF test", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK(vkCreateInstance(&info, NULL, &e->instance));
    VkPhysicalDevice devices[32];
    uint32_t n = 32;
    VK(vkEnumeratePhysicalDevices(e->instance, &n, devices));
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
                                                   .pNext = &drm};
        VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &p);
        if (!drm.hasRender || makedev(drm.renderMajor, drm.renderMinor) != render ||
            driver.driverID != VK_DRIVER_ID_MESA_VENUS) continue;
        CHECK(!e->gpu && p.properties.apiVersion >= VK_API_VERSION_1_2);
        e->gpu = devices[i];
        printf("%s %s %s\n", producer ? "Producer" : "Consumer", p.properties.deviceName, driver.driverInfo);
    }
    CHECK(e->gpu);
    VkPhysicalDeviceExternalSemaphoreInfo si = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
                                                .handleType = SYNC};
    VkExternalSemaphoreProperties sp = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES};
    vkGetPhysicalDeviceExternalSemaphoreProperties(e->gpu, &si, &sp);
    CHECK((sp.compatibleHandleTypes & SYNC) && (sp.externalSemaphoreFeatures &
          (producer ? VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT : VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT)));
    VkQueueFamilyProperties families[64];
    n = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(e->gpu, &n, families);
    for (e->family = 0; e->family < n; ++e->family)
        if (families[e->family].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    CHECK(e->family < n);
    const float priority = 1;
    VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = e->family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extensions[] = {VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    VkDeviceCreateInfo dev = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &q, .enabledExtensionCount = sizeof(extensions)/sizeof(*extensions),
        .ppEnabledExtensionNames = extensions};
    VK(vkCreateDevice(e->gpu, &dev, NULL, &e->dev));
    vkGetDeviceQueue(e->dev, e->family, 0, &e->queue);
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = e->family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool(e->dev, &pool, NULL, &e->pool));
    VkCommandBufferAllocateInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = e->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(e->dev, &cmd, &e->cmd));
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(e->dev, &fence, NULL, &e->fence));
    VkExportSemaphoreCreateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = SYNC};
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = producer ? &exp : NULL};
    VK(vkCreateSemaphore(e->dev, &sem, NULL, &e->semaphore));
}

static void disconnect_gpu(struct endpoint *e)
{
    vkDestroySemaphore(e->dev, e->semaphore, NULL);
    vkDestroyFence(e->dev, e->fence, NULL);
    vkDestroyCommandPool(e->dev, e->pool, NULL);
    vkDestroyDevice(e->dev, NULL);
    vkDestroyInstance(e->instance, NULL);
}

static VkDeviceMemory allocate(struct endpoint *e, VkMemoryRequirements req,
                                VkMemoryPropertyFlags props, const void *chain)
{
    VkPhysicalDeviceMemoryProperties m;
    vkGetPhysicalDeviceMemoryProperties(e->gpu, &m);
    uint32_t i;
    for (i = 0; i < m.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (m.memoryTypes[i].propertyFlags & props) == props) break;
    CHECK(i < m.memoryTypeCount);
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = chain,
        .allocationSize = req.size, .memoryTypeIndex = i};
    VkDeviceMemory memory;
    VK(vkAllocateMemory(e->dev, &ai, NULL, &memory));
    return memory;
}

static void create_storage(struct endpoint *e, struct storage *s, VkFormat format, VkExtent3D size,
                           size_t length, int fd, VkSubresourceLayout *layout)
{
    VkPhysicalDeviceExternalImageFormatInfo external = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .handleType = DMA};
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .pNext = &external, .drmFormatModifier = modifier, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkPhysicalDeviceImageFormatInfo2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &drm, .format = format, .type = VK_IMAGE_TYPE_2D, .usage = usage,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT};
    VkExternalImageFormatProperties caps = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 result = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &caps};
    VK(vkGetPhysicalDeviceImageFormatProperties2(e->gpu, &query, &result));
    CHECK((caps.externalMemoryProperties.compatibleHandleTypes & DMA) &&
          (caps.externalMemoryProperties.externalMemoryFeatures &
           (fd < 0 ? VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT : VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT)));
    VkImageDrmFormatModifierListCreateInfoEXT list = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT,
        .drmFormatModifierCount = 1, .pDrmFormatModifiers = &modifier};
    VkImageDrmFormatModifierExplicitCreateInfoEXT plane = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
        .drmFormatModifier = modifier, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = layout};
    VkExternalMemoryImageCreateInfo shared = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = DMA, .pNext = fd < 0 ? (const void *)&list : &plane};
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &shared,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = size, .usage = usage,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .mipLevels = 1,
        .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT};
    VK(vkCreateImage(e->dev, &image, NULL, &s->image));
    PFN_vkGetImageDrmFormatModifierPropertiesEXT props = PROC(e, vkGetImageDrmFormatModifierPropertiesEXT);
    CHECK(props);
    VkImageDrmFormatModifierPropertiesEXT actual = {.sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_PROPERTIES_EXT};
    VK(props(e->dev, s->image, &actual));
    CHECK(actual.drmFormatModifier == modifier);

    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(e->dev, s->image, &req);
    if (fd >= 0) {
        PFN_vkGetMemoryFdPropertiesKHR get = PROC(e, vkGetMemoryFdPropertiesKHR);
        CHECK(get);
        VkMemoryFdPropertiesKHR fdprops = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        VK(get(e->dev, DMA, fd, &fdprops));
        req.memoryTypeBits &= fdprops.memoryTypeBits;
    }
    VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = DMA};
    VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .handleType = DMA, .fd = fd};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = s->image, .pNext = fd < 0 ? (const void *)&exp : &imp};
    s->shared = allocate(e, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &dedicated);
    VK(vkBindImageMemory(e->dev, s->image, s->shared, 0));
    VkImageSubresource sub = {.aspectMask = VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT};
    VkSubresourceLayout description;
    vkGetImageSubresourceLayout(e->dev, s->image, &sub, &description);
    CHECK(description.rowPitch >= length / size.height);
    if (fd < 0) {
        // Explicit-create requires the unused size, array pitch and depth pitch to be zero.
        *layout = (VkSubresourceLayout){.offset = description.offset, .rowPitch = description.rowPitch};
    } else {
        CHECK(description.offset == layout->offset && description.rowPitch == layout->rowPitch);
    }
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = length,
        .usage = fd < 0 ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateBuffer(e->dev, &buffer, NULL, &s->buffer));
    vkGetBufferMemoryRequirements(e->dev, s->buffer, &req);
    s->staging = allocate(e, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VK(vkBindBufferMemory(e->dev, s->buffer, s->staging, 0));
    void *address;
    VK(vkMapMemory(e->dev, s->staging, 0, length, 0, &address));
    s->bytes = address;
}

static void destroy_storage(struct endpoint *e, struct storage *s)
{
    vkUnmapMemory(e->dev, s->staging);
    vkDestroyBuffer(e->dev, s->buffer, NULL);
    vkFreeMemory(e->dev, s->staging, NULL);
    vkDestroyImage(e->dev, s->image, NULL);
    vkFreeMemory(e->dev, s->shared, NULL);
}

enum operation { WRITE, ACQUIRE_READ, READ_AGAIN };

static void transfer(struct endpoint *e, struct storage *s, VkExtent3D size, enum operation op)
{
    VK(vkResetFences(e->dev, 1, &e->fence));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(e->cmd, &begin));
    VkBufferImageCopy copy = {.imageExtent = size,
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}};
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .image = s->image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    if (op == WRITE) {
        vkCmdPipelineBarrier(e->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
        vkCmdCopyBufferToImage(e->cmd, s->buffer, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.srcQueueFamilyIndex = e->family;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        vkCmdPipelineBarrier(e->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
    } else {
        if (op == ACQUIRE_READ) {
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            b.dstQueueFamilyIndex = e->family;
            vkCmdPipelineBarrier(e->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &b);
        }
        vkCmdCopyImageToBuffer(e->cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, s->buffer, 1, &copy);
        VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(e->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, NULL, 0, NULL);
    }
    VK(vkEndCommandBuffer(e->cmd));
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &e->cmd, .signalSemaphoreCount = op == WRITE, .pSignalSemaphores = &e->semaphore,
        .waitSemaphoreCount = op == ACQUIRE_READ, .pWaitSemaphores = &e->semaphore, .pWaitDstStageMask = &stage};
    VK(vkQueueSubmit(e->queue, 1, &submit, e->fence));
}

static unsigned char value(size_t i, unsigned seed)
{
    return (unsigned char)((i * 131u + seed * 17u) ^ (i >> 7) ^ (i >> 15));
}

static void check_bytes(struct endpoint *e, struct storage *s, size_t length, unsigned seed)
{
    VK(vkWaitForFences(e->dev, 1, &e->fence, VK_TRUE, timeout));
    for (size_t i = 0; i < length; ++i) {
        if (s->bytes[i] == value(i, seed)) continue;
        fprintf(stderr, "Mismatch at byte %zu: 0x%02x != 0x%02x\n", i, s->bytes[i], value(i, seed));
        fail("GPU readback", __LINE__, -1);
    }
}

static void exchange(struct endpoint *a, struct endpoint *b, VkFormat format, VkExtent3D size)
{
    struct storage src = {0}, dst = {0};
    VkSubresourceLayout plane = {0};
    size_t length = (size_t)size.width * size.height * (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
    unsigned seed = format + size.width;
    create_storage(a, &src, format, size, length, -1, &plane);
    VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = src.shared, .handleType = DMA};
    PFN_vkGetMemoryFdKHR memory = PROC(a, vkGetMemoryFdKHR);
    PFN_vkGetSemaphoreFdKHR signal = PROC(a, vkGetSemaphoreFdKHR);
    PFN_vkImportSemaphoreFdKHR wait = PROC(b, vkImportSemaphoreFdKHR);
    CHECK(memory && signal && wait);
    int fd = -1;
    VK(memory(a->dev, &info, &fd));
    CHECK(fd >= 0);
    create_storage(b, &dst, format, size, length, fd, &plane);
    for (size_t i = 0; i < length; ++i) src.bytes[i] = value(i, seed);
    memset(dst.bytes, 0xcc, length);
    transfer(a, &src, size, WRITE);
    VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = a->semaphore, .handleType = SYNC};
    int sync = -2;
    VK(signal(a->dev, &get, &sync));
    CHECK(sync >= -1); // -1 represents a completed SYNC_FD payload.
    VkImportSemaphoreFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = b->semaphore, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, .handleType = SYNC, .fd = sync};
    VK(wait(b->dev, &imp));
    transfer(b, &dst, size, ACQUIRE_READ);
    check_bytes(b, &dst, length, seed);
    VK(vkWaitForFences(a->dev, 1, &a->fence, VK_TRUE, timeout));
    destroy_storage(a, &src);
    memset(dst.bytes, 0xa5, length);
    transfer(b, &dst, size, READ_AGAIN);
    check_bytes(b, &dst, length, seed);
    destroy_storage(b, &dst);
    printf("PASS DMA-BUF format=%u %ux%u modifier=%016" PRIx64 " pitch=%" PRIu64
           " sync=%s bytes=%zu after_producer_free=1\n", format, size.width, size.height, modifier,
           (uint64_t)plane.rowPitch, sync >= 0 ? "fd" : "signalled", length);
}

int main(int argc, char **argv)
{
    struct stat node;
    if (argc != 2 || lstat(argv[1], &node) || !S_ISCHR(node.st_mode) ||
        major(node.st_rdev) != 226 || minor(node.st_rdev) < 128) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDN\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct endpoint a = {0}, b = {0};
    connect_gpu(&a, node.st_rdev, 1);
    connect_gpu(&b, node.st_rdev, 0);
    const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R16G16B16A16_SFLOAT};
    for (size_t i = 0; i < sizeof(formats)/sizeof(*formats); ++i) {
        exchange(&a, &b, formats[i], (VkExtent3D){257, 129, 1});
        exchange(&a, &b, formats[i], (VkExtent3D){1005, 1015, 1});
    }
    disconnect_gpu(&b);
    disconnect_gpu(&a);
    return 0;
}
