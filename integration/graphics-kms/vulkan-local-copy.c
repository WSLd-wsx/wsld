// SPDX-License-Identifier: MIT
// Single-device control for the external image test. No external handles or WSI.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/sysmacros.h>
#endif
#include <vulkan/vulkan.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)
#define VK(c) CHECK((c) == VK_SUCCESS)

static VkPhysicalDevice gpu;
static VkDevice dev;
static VkCommandPool pool;
static VkQueue queue;

static VkDeviceMemory allocate(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    uint32_t i;
    for (i = 0; i < props.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) &&
            (props.memoryTypes[i].propertyFlags & flags) == flags) break;
    CHECK(i < props.memoryTypeCount);
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .memoryTypeIndex = i, .allocationSize = req.size};
    VkDeviceMemory mem;
    VK(vkAllocateMemory(dev, &info, NULL, &mem));
    return mem;
}

enum profile { TRANSFER, COLOR, RESTRICTED, MUTABLE };

static int roundtrip(enum profile mode, VkFormat format, VkImageTiling tiling, uint32_t width,
                     uint32_t upload, uint32_t download)
{
    const uint32_t height = 129;
    // Enumerate every 16-bit pattern at least twice, including all NaNs.
    CHECK(width >= 256 && upload >= width && download >= width);
    size_t offset = (size_t)upload * height * 4;
    size_t words = offset + (size_t)download * height * 4;
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = words * 2, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VkBuffer buf;
    VK(vkCreateBuffer(dev, &buffer, NULL, &buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    VkDeviceMemory staging = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(dev, buf, staging, 0));
    void *ptr;
    VK(vkMapMemory(dev, staging, 0, buffer.size, 0, &ptr));
    uint16_t *data = ptr;
    memset(data, 0xa5, buffer.size);
    for (uint32_t y = 0; y < height; ++y)
        for (uint32_t x = 0; x < width * 4; ++x)
            data[y * upload * 4 + x] = (uint16_t)(y * width * 4 + x);

    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {width, height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = tiling,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = 1, .pViewFormats = &format};
    if (mode != TRANSFER) image.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (mode == RESTRICTED || mode == MUTABLE) image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    if (mode == RESTRICTED) image.pNext = &views;
    VkImage img;
    VK(vkCreateImage(dev, &image, NULL, &img));
    vkGetImageMemoryRequirements(dev, img, &req);
    VkDeviceMemory local = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindImageMemory(dev, img, local, 0));

    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    VK(vkAllocateCommandBuffers(dev, &alloc, &cmd));
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cmd, &begin));
    VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = image.extent, .bufferRowLength = upload == width ? 0 : upload};
    vkCmdCopyBufferToImage(cmd, buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    copy.bufferOffset = offset * 2;
    copy.bufferRowLength = download == width ? 0 : download;
    vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, &copy);
    VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &host, 0, NULL, 0, NULL);
    VK(vkEndCommandBuffer(cmd));
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    VK(vkCreateFence(dev, &fi, NULL, &fence));
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cmd};
    VK(vkQueueSubmit(queue, 1, &submit, fence));
    VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_C(5000000000)));
    unsigned nan_changes = 0, other = 0;
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < download * 4; ++x) {
            uint16_t got = data[offset + y * download * 4 + x];
            if (x >= width * 4) { CHECK(got == 0xa5a5); continue; }
            uint16_t expected = (uint16_t)(y * width * 4 + x);
            CHECK(data[y * upload * 4 + x] == expected);
            if (got == expected) continue;
            if (format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                (expected & 0x7fff) > 0x7c00 && (got & 0x7fff) > 0x7c00) ++nan_changes;
            else ++other;
        }
    }
    static const char *const names[] = {"transfer", "color", "restricted", "mutable"};
    printf("local profile=%s format=%u tiling=%u width=%u upload=%u download=%u changed_nan=%u other=%u\n",
           names[mode], format, tiling, width, upload, download, nan_changes, other);
    vkDestroyFence(dev, fence, NULL);
    vkFreeCommandBuffers(dev, pool, 1, &cmd);
    vkDestroyImage(dev, img, NULL);
    vkFreeMemory(dev, local, NULL);
    vkUnmapMemory(dev, staging);
    vkDestroyBuffer(dev, buf, NULL);
    vkFreeMemory(dev, staging, NULL);
    return nan_changes || other;
}

int main(int argc, char **argv)
{
#ifdef _WIN32
    if (argc != 2 || strlen(argv[1]) != 16 || strspn(argv[1], "0123456789abcdef") != 16)
        return 2;
#else
    struct stat node;
    if (argc != 2 || stat(argv[1], &node) || !S_ISCHR(node.st_mode) ||
        major(node.st_rdev) != 226 || minor(node.st_rdev) < 128) return 2;
#endif
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX local copy control", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    VK(vkCreateInstance(&info, NULL, &instance));
    VkPhysicalDevice devices[32];
    uint32_t count = 32;
    VK(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; ++i) {
#ifdef _WIN32
        VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
#else
        VkPhysicalDeviceDrmPropertiesEXT id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
#endif
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
#ifdef _WIN32
        char luid[17];
        for (int j = 0; j < 8; ++j) snprintf(luid + 2*j, 3, "%02x", id.deviceLUID[j]);
        if (!id.deviceLUIDValid || strcmp(luid, argv[1])) continue;
#else
        if (!id.hasRender || makedev(id.renderMajor, id.renderMinor) != node.st_rdev) continue;
#endif
        CHECK(!gpu && props.properties.apiVersion >= VK_API_VERSION_1_2);
        gpu = devices[i];
        printf("Device %s driver=%u target=%s\n", props.properties.deviceName, props.properties.driverVersion, argv[1]);
    }
    CHECK(gpu);
    VkQueueFamilyProperties queues[64];
    count = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues);
    uint32_t family = 0;
    while (family < count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++family;
    CHECK(family < count);
    float priority = 1;
    VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi};
    VK(vkCreateDevice(gpu, &di, NULL, &dev));
    vkGetDeviceQueue(dev, family, 0, &queue);
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    VK(vkCreateCommandPool(dev, &pi, NULL, &pool));
    int failed = 0;
    for (unsigned f = 0; f < 2; ++f) {
        VkFormat format = f ? VK_FORMAT_R16G16B16A16_UINT : VK_FORMAT_R16G16B16A16_SFLOAT;
        failed |= roundtrip(TRANSFER, format, VK_IMAGE_TILING_OPTIMAL, 256, 256, 256);
        for (unsigned i = 0; i < 4; ++i)
            failed |= roundtrip(TRANSFER, format, VK_IMAGE_TILING_OPTIMAL, 257, i & 1 ? 272 : 257, i & 2 ? 272 : 257);
        failed |= roundtrip(TRANSFER, format, VK_IMAGE_TILING_LINEAR, 257, 257, 257);
        for (enum profile mode = COLOR; mode <= MUTABLE; ++mode)
            failed |= roundtrip(mode, format, VK_IMAGE_TILING_OPTIMAL, 257, 257, 257);
    }
    vkDestroyCommandPool(dev, pool, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(instance, NULL);
    return failed;
}
