// SPDX-License-Identifier: MIT
// Two independent Venus connections. Only the isolated scanout mode needs DRM master.
// Only the transfer buffers are mapped. Never treat a modifier pitch as CPU layout.
#define _GNU_SOURCE
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "kms-direct.h"
#include "probe-ipc.h"
#include "pattern.h"

#define CHECK(c) do { if (!(c)) fail(#c, __LINE__, -1); } while (0)
#define VK(c) do { VkResult r_ = (c); if (r_ != VK_SUCCESS) fail(#c, __LINE__, r_); } while (0)
#define DMA VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
#define SYNC VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT
#define PROC(ep, name) ((PFN_##name)vkGetDeviceProcAddr((ep)->dev, #name))
static uint64_t modifier = UINT64_C(0x7f57535800000001);
static int delayed;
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
    VkQueue queue, graphics[2];
    PFN_vkCmdPipelineBarrier2 barrier2;
    PFN_vkQueueSubmit2 submit2;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore semaphore;
    VkSemaphore gate;
    VkFence export_fence;
    atomic_int releasing;
};

/* Signal independently even if the implementation waits inside export or
 * import. A synchronous export is not evidence of a pending dependency. */
static void *release_write(void *data)
{
    struct endpoint *e = data;
    VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = e->gate, .value = 1};
    usleep(250000);
    atomic_store(&e->releasing, 1);
    VK(vkSignalSemaphore(e->dev, &signal));
    return NULL;
}

struct storage {
    VkImage image;
    VkBuffer buffer;
    VkDeviceMemory shared, staging;
    unsigned char *bytes;
    unsigned dropped_import;
};

static void create_endpoint(struct endpoint *e, VkDeviceCreateInfo dev, int allow_sync2)
{
    VkPhysicalDeviceSynchronization2Features sync = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    if (allow_sync2) {
        VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            .pNext = &sync};
        vkGetPhysicalDeviceFeatures2(e->gpu, &features);
        if (sync.synchronization2) {
            sync.pNext = (void *)dev.pNext;
            dev.pNext = &sync;
        }
    }
    VK(vkCreateDevice(e->gpu, &dev, NULL, &e->dev));
    if (sync.synchronization2) {
        e->barrier2 = PROC(e, vkCmdPipelineBarrier2);
        e->submit2 = PROC(e, vkQueueSubmit2);
        CHECK(e->barrier2 && e->submit2);
    }
    uint32_t count = dev.pQueueCreateInfos[0].queueCount;
    CHECK(count == 1 || count == 2);
    for (uint32_t i = 0; i < count; ++i) {
        vkGetDeviceQueue(e->dev, e->family, i, &e->graphics[i]);
        CHECK(e->graphics[i]);
    }
    CHECK(count == 1 || e->graphics[0] != e->graphics[1]);
    e->queue = e->graphics[0];
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = e->family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool(e->dev, &pool, NULL, &e->pool));
    VkCommandBufferAllocateInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = e->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(e->dev, &cmd, &e->cmd));
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(e->dev, &fence, NULL, &e->fence));
}

static void connect_gpu(struct endpoint *e, dev_t render, int producer, int report, int scanout)
{
    uint32_t version = VK_API_VERSION_1_2;
    VK(vkEnumerateInstanceVersion(&version));
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX DMA-BUF test",
        .apiVersion = version >= VK_API_VERSION_1_3 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2};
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
        if (p.properties.apiVersion < version) version = p.properties.apiVersion;
        if (report) printf("%s %s %s\n", producer ? "Producer" : "Consumer", p.properties.deviceName, driver.driverInfo);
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
    const float priorities[] = {1, 1};
    uint32_t count = scanout && families[e->family].queueCount >= 2 ? 2 : 1;
    VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = e->family, .queueCount = count, .pQueuePriorities = priorities};
    const char *extensions[] = {VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME};
    VkDeviceCreateInfo dev = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &q, .enabledExtensionCount = sizeof(extensions)/sizeof(*extensions) - !(delayed && producer),
        .ppEnabledExtensionNames = extensions};
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE};
    if (delayed && producer) dev.pNext = &timeline;
    create_endpoint(e, dev, version >= VK_API_VERSION_1_3);
    VkExportSemaphoreCreateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, .handleTypes = SYNC};
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = producer ? &exp : NULL};
    VK(vkCreateSemaphore(e->dev, &sem, NULL, &e->semaphore));
    if (delayed && producer) {
        VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        VkPhysicalDeviceExternalFenceInfo query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
            .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
        VkExternalFenceProperties props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
        vkGetPhysicalDeviceExternalFenceProperties(e->gpu, &query, &props);
        CHECK(props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT);
        VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkExportFenceCreateInfo export = {.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
        fence.pNext = &export;
        VK(vkCreateFence(e->dev, &fence, NULL, &e->export_fence));
        sem.pNext = &type;
        VK(vkCreateSemaphore(e->dev, &sem, NULL, &e->gate));
    }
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

static VkExternalMemoryProperties external_properties(VkPhysicalDevice gpu, VkFormat format,
                                                     uint64_t layout_modifier)
{
    VkPhysicalDeviceExternalImageFormatInfo external = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
        .handleType = DMA};
    VkPhysicalDeviceImageDrmFormatModifierInfoEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
        .pNext = &external, .drmFormatModifier = layout_modifier, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkPhysicalDeviceImageFormatInfo2 query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
        .pNext = &drm, .format = format, .type = VK_IMAGE_TYPE_2D, .usage = usage,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT};
    VkExternalImageFormatProperties caps = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES};
    VkImageFormatProperties2 result = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2, .pNext = &caps};
    VkResult status = vkGetPhysicalDeviceImageFormatProperties2(gpu, &query, &result);
    if (status == VK_ERROR_FORMAT_NOT_SUPPORTED) return (VkExternalMemoryProperties){0};
    VK(status);
    if (!(caps.externalMemoryProperties.compatibleHandleTypes & DMA)) return (VkExternalMemoryProperties){0};
    return caps.externalMemoryProperties;
}

static int can_reexport(VkExternalMemoryProperties caps, VkExternalMemoryHandleTypeFlagBits type)
{
    const VkExternalMemoryFeatureFlags both = VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT |
                                              VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT;
    return (caps.externalMemoryFeatures & both) == both && (caps.compatibleHandleTypes & type) &&
           (caps.exportFromImportedHandleTypes & type);
}

/* Query the same image usage and handle type as the transfer probe. A
 * modifier in the global list alone does not guarantee DMA-BUF sharing. */
static void describe_layouts(VkPhysicalDevice gpu, VkFormat format)
{
    VkDrmFormatModifierPropertiesListEXT list = {
        .sType = VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 properties = {.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &list};
    vkGetPhysicalDeviceFormatProperties2(gpu, format, &properties);
    uint32_t count = list.drmFormatModifierCount;
    CHECK(count && count <= 4096);
    list.pDrmFormatModifierProperties = calloc(count, sizeof(*list.pDrmFormatModifierProperties));
    CHECK(list.pDrmFormatModifierProperties);
    vkGetPhysicalDeviceFormatProperties2(gpu, format, &properties);
    CHECK(list.drmFormatModifierCount == count);
    const uint64_t layouts[] = {modifier, 0};
    for (unsigned k = 0; k < 2; ++k) {
        uint32_t planes = 0;
        for (uint32_t j = 0; j < count; ++j) {
            const VkDrmFormatModifierPropertiesEXT *p = &list.pDrmFormatModifierProperties[j];
            if (p->drmFormatModifier != layouts[k]) continue;
            CHECK(!planes && p->drmFormatModifierPlaneCount);
            planes = p->drmFormatModifierPlaneCount;
        }
        VkExternalMemoryProperties caps = planes ? external_properties(gpu, format, layouts[k])
                                                 : (VkExternalMemoryProperties){0};
        VkExternalMemoryFeatureFlags flags = caps.externalMemoryFeatures;
        printf("DMA-BUF caps format=%u modifier=%016" PRIx64 " planes=%u import=%u export=%u dedicated=%u reexport=%u\n",
               format, layouts[k], planes, !!(flags & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT),
               !!(flags & VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT),
               !!(flags & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT), can_reexport(caps, DMA));
    }
    free(list.pDrmFormatModifierProperties);
}

static void bind_external_image(struct endpoint *e, struct storage *s, int fd, int reexport,
                                VkExternalMemoryHandleTypeFlagBits type, VkMemoryPropertyFlags properties)
{
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(e->dev, s->image, &req);
    if (fd >= 0 && type == DMA) {
        PFN_vkGetMemoryFdPropertiesKHR get = PROC(e, vkGetMemoryFdPropertiesKHR);
        CHECK(get);
        VkMemoryFdPropertiesKHR fdprops = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        VK(get(e->dev, DMA, fd, &fdprops));
        req.memoryTypeBits &= fdprops.memoryTypeBits;
    }
    VkExportMemoryAllocateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = type};
    VkImportMemoryFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = reexport ? &exp : NULL, .handleType = type, .fd = fd};
    VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = s->image, .pNext = fd < 0 ? (const void *)&exp : &imp};
    s->shared = allocate(e, req, properties, &dedicated);
    VK(vkBindImageMemory(e->dev, s->image, s->shared, 0));
}

/* Bind two independent imports before dropping the unused image. Only the
 * survivor acquires external ownership and accesses the payload. */
static void bind_twice(struct endpoint *e, struct storage *survivor, const VkImageCreateInfo *info,
                       int fd, int reexport, VkExternalMemoryHandleTypeFlagBits type,
                       VkMemoryPropertyFlags properties, int drop_first)
{
    struct storage spare = {0};
    int copy = dup(fd);
    CHECK(copy >= 0);
    VK(vkCreateImage(e->dev, info, NULL, &spare.image));
    if (drop_first) bind_external_image(e, &spare, copy, 0, type, properties);
    bind_external_image(e, survivor, fd, reexport, type, properties);
    if (!drop_first) bind_external_image(e, &spare, copy, 0, type, properties);
    CHECK(spare.shared != survivor->shared && spare.image != survivor->image);
    vkDestroyImage(e->dev, spare.image, NULL);
    vkFreeMemory(e->dev, spare.shared, NULL);
    survivor->dropped_import = drop_first ? 1u : 2u;
}

static int export_image_fd(struct endpoint *e, VkDeviceMemory allocation, VkExternalMemoryHandleTypeFlagBits type)
{
    PFN_vkGetMemoryFdKHR memory = PROC(e, vkGetMemoryFdKHR);
    CHECK(memory);
    VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = allocation, .handleType = type};
    int fd = -1;
    VK(memory(e->dev, &info, &fd));
    CHECK(fd >= 0);
    return fd;
}

static void create_image(struct endpoint *e, struct storage *s, VkFormat format, VkExtent3D size,
                         size_t length, int fd, VkSubresourceLayout *layout, int reexport, int drop_first)
{
    VkExternalMemoryProperties caps = external_properties(e->gpu, format, modifier);
    CHECK(!reexport || (fd >= 0 && can_reexport(caps, DMA)));
    CHECK(caps.externalMemoryFeatures &
          (fd < 0 ? VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT : VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT));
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

    if (fd >= 0 && !reexport)
        bind_twice(e, s, &image, fd, 0, DMA, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, drop_first);
    else
        bind_external_image(e, s, fd, reexport, DMA, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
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
}

static void create_staging(struct endpoint *e, struct storage *s, size_t length, int upload)
{
    VkMemoryRequirements req;
    VkBufferCreateInfo buffer = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = length,
        .usage = upload ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VK(vkCreateBuffer(e->dev, &buffer, NULL, &s->buffer));
    vkGetBufferMemoryRequirements(e->dev, s->buffer, &req);
    s->staging = allocate(e, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, NULL);
    VK(vkBindBufferMemory(e->dev, s->buffer, s->staging, 0));
    void *address;
    VK(vkMapMemory(e->dev, s->staging, 0, length, 0, &address));
    s->bytes = address;
}

static void create_storage(struct endpoint *e, struct storage *s, VkFormat format, VkExtent3D size,
                           size_t length, int fd, VkSubresourceLayout *layout)
{
    create_image(e, s, format, size, length, fd, layout, 0, size.width == 257);
    create_staging(e, s, length, fd < 0);
}

static void destroy_storage(struct endpoint *e, struct storage *s)
{
    vkUnmapMemory(e->dev, s->staging);
    vkDestroyBuffer(e->dev, s->buffer, NULL);
    vkFreeMemory(e->dev, s->staging, NULL);
    vkDestroyImage(e->dev, s->image, NULL);
    if (s->shared) vkFreeMemory(e->dev, s->shared, NULL);
}

enum operation { WRITE, ACQUIRE_READ, READ_AGAIN, PRESENT };

static void image_barrier(struct endpoint *e, const VkImageMemoryBarrier *b,
                          VkPipelineStageFlags src, VkPipelineStageFlags dst, int sync2)
{
    if (!sync2) {
        vkCmdPipelineBarrier(e->cmd, src, dst, 0, 0, NULL, 0, NULL, 1, b);
        return;
    }
    const VkImageMemoryBarrier2 image = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src, .srcAccessMask = b->srcAccessMask,
        .dstStageMask = dst, .dstAccessMask = b->dstAccessMask,
        .oldLayout = b->oldLayout, .newLayout = b->newLayout,
        .srcQueueFamilyIndex = b->srcQueueFamilyIndex, .dstQueueFamilyIndex = b->dstQueueFamilyIndex,
        .image = b->image, .subresourceRange = b->subresourceRange};
    const VkDependencyInfo dep = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &image};
    e->barrier2(e->cmd, &dep);
}

static void transfer(struct endpoint *e, struct storage *s, VkExtent3D size, enum operation op, int sync2)
{
    CHECK(!sync2 || (e->submit2 && e->barrier2 && !e->gate));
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
    if (op == WRITE || op == PRESENT) {
        image_barrier(e, &b, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, sync2);
        vkCmdCopyBufferToImage(e->cmd, s->buffer, s->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.srcQueueFamilyIndex = e->family;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        image_barrier(e, &b, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sync2);
    } else {
        if (op == ACQUIRE_READ) {
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            b.dstQueueFamilyIndex = e->family;
            image_barrier(e, &b, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, sync2);
        }
        vkCmdCopyImageToBuffer(e->cmd, s->image, VK_IMAGE_LAYOUT_GENERAL, s->buffer, 1, &copy);
        VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(e->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 1, &host, 0, NULL, 0, NULL);
    }
    VK(vkEndCommandBuffer(e->cmd));
    if (sync2) {
        const VkCommandBufferSubmitInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
            .commandBuffer = e->cmd, .deviceMask = 1};
        const VkSemaphoreSubmitInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .semaphore = e->semaphore, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
        const VkSubmitInfo2 submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .signalSemaphoreInfoCount = op == WRITE, .pSignalSemaphoreInfos = &semaphore,
            .waitSemaphoreInfoCount = op == ACQUIRE_READ, .pWaitSemaphoreInfos = &semaphore,
            .commandBufferInfoCount = 1, .pCommandBufferInfos = &cmd};
        VK(e->submit2(e->queue, 1, &submit, e->fence));
        return;
    }
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
        .pCommandBuffers = &e->cmd, .signalSemaphoreCount = op == WRITE, .pSignalSemaphores = &e->semaphore,
        .waitSemaphoreCount = op == ACQUIRE_READ, .pWaitSemaphores = &e->semaphore, .pWaitDstStageMask = &stage};
    uint64_t wait_value = 1;
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &wait_value};
    if (op == WRITE && e->gate) {
        submit.pNext = &timeline;
        submit.signalSemaphoreCount = 0;
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &e->gate;
    }
    VK(vkQueueSubmit(e->queue, 1, &submit, e->gate ? e->export_fence : e->fence));
}

static unsigned char value(size_t i, unsigned seed, int normal_half)
{
    unsigned char v = (unsigned char)((i * 131u + seed * 17u) ^ (i >> 7) ^ (i >> 15));
    // Keep the sign and mantissa. Remap exponents 0 and 31 for the
    // diagnostic run only. WSX uses little-endian binary16 components.
    if (normal_half && (i & 1) && ((v & 0x7c) == 0x7c || !(v & 0x7c))) v ^= 0x40;
    return v;
}

static void check_bytes(struct endpoint *e, struct storage *s, size_t length, unsigned seed,
                        VkFormat format, int normal_half)
{
    VK(vkWaitForFences(e->dev, 1, &e->fence, VK_TRUE, timeout));
    if (format == VK_FORMAT_R16G16B16A16_SFLOAT) {
        size_t nan_changes = 0, other = 0;
        for (size_t i = 0; i < length; i += 2) {
            unsigned want = value(i, seed, normal_half) | (value(i+1, seed, normal_half) << 8);
            unsigned got = s->bytes[i] | (s->bytes[i+1] << 8);
            if (want == got) continue;
            if (!nan_changes && !other)
                fprintf(stderr, "FP16 byte %zu: 0x%04x != 0x%04x\n", i, got, want);
            if ((want & 0x7fff) > 0x7c00 && (got & 0x7fff) > 0x7c00) ++nan_changes;
            else ++other;
        }
        if (nan_changes || other) {
            fprintf(stderr, "FP16 words=%zu changed_nan=%zu other=%zu\n", length/2, nan_changes, other);
            fail("GPU readback", __LINE__, -1);
        }
        return;
    }
    for (size_t i = 0; i < length; ++i) {
        if (s->bytes[i] == value(i, seed, 0)) continue;
        fprintf(stderr, "Mismatch at byte %zu: 0x%02x != 0x%02x\n", i, s->bytes[i], value(i, seed, 0));
        fail("GPU readback", __LINE__, -1);
    }
}

struct image_record {
    uint64_t modifier, pitch, offset;
    uint32_t format, width, height, has_sync, submit, reexported, dropped_import;
};

/* Exercise a fresh import when even the exporting Vulkan device is gone.
 * A different seed prevents a live exchange from satisfying this readback. */
static struct image_record process_image(struct endpoint *e, int sock, struct endpoint *relay,
                          VkFormat format, VkExtent3D size, int normal_half)
{
    size_t length = (size_t)size.width * size.height * (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 : 4);
    unsigned seed = format + size.width + 91;
    struct storage image = {0};
    VkSubresourceLayout plane = {0};
    struct image_record record = {0};
    uint32_t submit = e->submit2 ? 2 : 1;
    int fd = -1, sync = -1;
    if (!relay) {
        create_storage(e, &image, format, size, length, -1, &plane);
        PFN_vkGetMemoryFdKHR memory = PROC(e, vkGetMemoryFdKHR);
        PFN_vkGetSemaphoreFdKHR signal = PROC(e, vkGetSemaphoreFdKHR);
        CHECK(memory && signal);
        VkMemoryGetFdInfoKHR info = {.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
            .memory = image.shared, .handleType = DMA};
        VK(memory(e->dev, &info, &fd));
        CHECK(fd >= 0);
        for (size_t i = 0; i < length; ++i) image.bytes[i] = value(i, seed, normal_half);
        transfer(e, &image, size, WRITE, submit == 2);
        VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .semaphore = e->semaphore, .handleType = SYNC};
        VK(signal(e->dev, &get, &sync));
        CHECK(sync >= -1);
        record = (struct image_record){modifier, plane.rowPitch, plane.offset, format,
                                       size.width, size.height, sync >= 0, submit, 0, 0};
        CHECK(!transfer_fd(sock, &record, sizeof(record), fd));
        close(fd);
        if (sync >= 0) {
            CHECK(!transfer_fd(sock, &seed, sizeof(seed), sync));
            close(sync);
        }
        VK(vkWaitForFences(e->dev, 1, &e->fence, VK_TRUE, timeout));
    } else {
        fd = transfer_fd(sock, &record, sizeof(record), -1);
        CHECK(fd >= 0 && record.modifier == modifier && record.format == format &&
              record.width == size.width && record.height == size.height && record.has_sync <= 1 &&
              record.submit == submit && !record.reexported && !record.dropped_import);
        plane.rowPitch = record.pitch;
        plane.offset = record.offset;
        if (record.has_sync) {
            unsigned sequence = 0;
            sync = transfer_fd(sock, &sequence, sizeof(sequence), -1);
            CHECK(sync >= 0 && sequence == seed);
        }
        if (can_reexport(external_properties(relay->gpu, format, modifier), DMA)) {
            // No queue access on this device. The final consumer alone
            // imports the producer semaphore and acquires external ownership.
            struct storage alias = {0};
            create_image(relay, &alias, format, size, length, fd, &plane, 1, 0);
            fd = export_image_fd(relay, alias.shared, DMA);
            vkDestroyImage(relay->dev, alias.image, NULL);
            vkFreeMemory(relay->dev, alias.shared, NULL);
            record.reexported = 1;
        }
        create_storage(e, &image, format, size, length, fd, &plane);
        memset(image.bytes, 0xcc, length);
        PFN_vkImportSemaphoreFdKHR wait = PROC(e, vkImportSemaphoreFdKHR);
        CHECK(wait);
        VkImportSemaphoreFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
            .semaphore = e->semaphore, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, .handleType = SYNC, .fd = sync};
        VK(wait(e->dev, &imp));
        transfer(e, &image, size, ACQUIRE_READ, submit == 2);
        check_bytes(e, &image, length, seed, format, normal_half);
        record.dropped_import = image.dropped_import;
    }
    destroy_storage(e, &image);
    return record;
}

static void exchange(struct endpoint *a, struct endpoint *b, VkFormat format, VkExtent3D size, int normal_half,
                     const struct image_record *process)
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
    for (size_t i = 0; i < length; ++i) src.bytes[i] = value(i, seed, normal_half);
    memset(dst.bytes, 0xcc, length);
    pthread_t thread;
    if (a->gate) CHECK(!pthread_create(&thread, NULL, release_write, a));
    transfer(a, &src, size, WRITE, 0);
    int submitted_early = a->gate && !atomic_load(&a->releasing);
    VkSemaphoreGetFdInfoKHR get = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = a->semaphore, .handleType = SYNC};
    int sync = -2;
    if (a->gate) {
        VkFenceGetFdInfoKHR exported = {.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
            .fence = a->export_fence, .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
        PFN_vkGetFenceFdKHR get_fence = PROC(a, vkGetFenceFdKHR);
        CHECK(get_fence);
        VK(get_fence(a->dev, &exported, &sync));
    } else {
        VK(signal(a->dev, &get, &sync));
    }
    CHECK(sync >= -1); // -1 represents a completed SYNC_FD payload.
    int pending = 0;
    if (a->gate) {
        int exported_early = !atomic_load(&a->releasing);
        struct pollfd file = {.fd = sync, .events = POLLIN};
        int ready = sync >= 0 ? poll(&file, 1, 10) : 1;
        CHECK(ready >= 0);
        pending = !ready && !atomic_load(&a->releasing);
        if (!pending)
            fprintf(stderr, "Delayed write: submitted_before_signal=%d exported_before_signal=%d "
                    "sync_fd=%d ready=%d revents=%d releasing=%d\n",
                    submitted_early, exported_early, sync, ready, file.revents, atomic_load(&a->releasing));
    }
    VkImportSemaphoreFdInfoKHR imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = b->semaphore, .flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT, .handleType = SYNC, .fd = sync};
    VK(wait(b->dev, &imp));
    transfer(b, &dst, size, ACQUIRE_READ, 0);
    if (a->gate) {
        VkResult state = vkGetFenceStatus(b->dev, b->fence);
        CHECK(state == VK_NOT_READY || (state == VK_SUCCESS && atomic_load(&a->releasing)));
        CHECK(!pthread_join(thread, NULL));
    }
    check_bytes(b, &dst, length, seed, format, normal_half);
    int gated = !!a->gate;
    if (gated) {
        /* Export transfers the fence payload. The consumer readback has
         * completed and the producer queue must be idle before teardown. */
        VK(vkQueueWaitIdle(a->queue));
        vkDestroyFence(a->dev, a->export_fence, NULL);
        vkDestroySemaphore(a->dev, a->gate, NULL);
        a->gate = VK_NULL_HANDLE;
        CHECK(pending);
    } else {
        VK(vkWaitForFences(a->dev, 1, &a->fence, VK_TRUE, timeout));
    }
    destroy_storage(a, &src);
    memset(dst.bytes, 0xa5, length);
    transfer(b, &dst, size, READ_AGAIN, 0);
    check_bytes(b, &dst, length, seed, format, normal_half);
    destroy_storage(b, &dst);
    if (gated) {
        puts("PASS delayed Vulkan write, pending SYNC_FD before import");
        return;
    }
    CHECK(process && process->format == format && process->width == size.width && process->height == size.height);
    CHECK(process->dropped_import && process->dropped_import == dst.dropped_import);
    printf("PASS DMA-BUF format=%u %ux%u modifier=%016" PRIx64 " pitch=%" PRIu64
           " sync=%s bytes=%zu after_producer_free=1 ipc_submit=%u ipc_sync=%s ipc_reexport=%u dropped_import=%u after_exit=1\n",
           format, size.width, size.height, modifier, (uint64_t)plane.rowPitch, sync >= 0 ? "fd" : "signalled",
           length, process->submit, process->has_sync ? "fd" : "signalled", process->reexported,
           process->dropped_import);
}

static void produce_frame(struct endpoint *a, struct endpoint *allocator, struct direct_display *display, int sock,
                              VkExtent3D size, unsigned phase, int rgb30, int late_import)
{
    VkFormat format = phase ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    if (rgb30)
        format = phase == 1 || phase == 2 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 :
                                           VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    VkSubresourceLayout plane = {0};
    struct storage src = {0};
    size_t length = (size_t)size.width * size.height * 4;
    struct storage original = {0};
    int fd;
    if (allocator) {
        /* The allocator never submits work. Only the surviving import
         * writes the payload and releases ownership to the display. */
        CHECK(display);
        create_image(allocator, &original, format, size, length, -1, &plane, 0, 0);
        fd = export_image_fd(allocator, original.shared, DMA);
        int copy = dup(fd);
        CHECK(copy >= 0);
        create_image(a, &src, format, size, length, copy, &plane, 0, !(phase & 1));
        CHECK(src.dropped_import == 1 + (phase & 1));
        create_staging(a, &src, length, 1);
    } else {
        create_storage(a, &src, format, size, length, -1, &plane);
        fd = export_image_fd(a, src.shared, DMA);
    }
    CHECK(!plane.offset && plane.rowPitch <= UINT32_MAX);
    for (uint32_t y = 0; y < size.height; ++y) {
        for (uint32_t x = 0; x < size.width; ++x) {
            uint32_t c = pattern(phase == 3 ? 6 : phase, x, y, size.width, size.height);
            unsigned char *p = src.bytes + ((size_t)y * size.width + x) * 4;
            if (rgb30) {
                uint32_t r = (((c >> 16) & 255u) * 1023 + 127) / 255;
                uint32_t g = (((c >> 8) & 255u) * 1023 + 127) / 255;
                uint32_t b = ((c & 255u) * 1023 + 127) / 255;
                uint32_t bits = (3u << 30) | (g << 10);
                bits |= phase == 1 || phase == 2 ? (b << 20) | r : (r << 20) | b;
                memcpy(p, &bits, sizeof(bits));
                continue;
            }
            p[0] = phase ? c >> 16 : c;
            p[1] = c >> 8;
            p[2] = phase ? c : c >> 16;
            p[3] = 255;
        }
    }
    /* Exercise the non-default queue first. Each phase uses a fresh image
     * and completes all work before the next queue takes over. */
    unsigned index = a->graphics[1] && !(phase & 1);
    a->queue = a->graphics[index];
    // Exercise both queues with synchronization2, across explicit and implicit imports.
    int sync2 = a->submit2 && (phase == 1 || phase == 2);
    transfer(a, &src, size, PRESENT, sync2);
    VK(vkWaitForFences(a->dev, 1, &a->fence, VK_TRUE, timeout));
    printf("KMS release phase=%u queues=%u family=%u index=%u submit=%u\n",
           phase, a->graphics[1] ? 2u : 1u, a->family, index, sync2 ? 2u : 1u);
    uint32_t pitch = plane.rowPitch;
    uint32_t fb = 0;
    if (display)
        CHECK(!direct_import(display, phase, rgb30, fd, pitch, modifier, &fb) && fb);
    else
        CHECK(!transfer_fd(sock, &pitch, sizeof(pitch), fd));
    CHECK(!close(fd));
    /* Late import leaves only the queued DMA-BUF as a cross-process reference. */
    if (!display && !late_import) CHECK(import_confirmed(sock));
    if (allocator)
        CHECK(!direct_present(display, phase, rgb30, fb, modifier, 0, 0, src.dropped_import));
    /* All producer work has completed. Exercise the other legal release
     * order on the implicit layouts, with no further use of the image. */
    if (phase >= 2) {
        vkFreeMemory(a->dev, src.shared, NULL);
        src.shared = VK_NULL_HANDLE;
    }
    destroy_storage(a, &src);
    VK(vkDeviceWaitIdle(a->dev));
    if (allocator) {
        vkDestroyImage(allocator->dev, original.image, NULL);
        vkFreeMemory(allocator->dev, original.shared, NULL);
    } else if (display) {
        CHECK(!direct_present(display, phase, rgb30, fb, modifier, 0, 0, 0));
    }
}

static void present_images(const char *card, dev_t render, int rgb30, int after_exit, int late_import, int imported)
{
    struct direct_display d = {0};
    CHECK(!direct_open(&d, card, render));
    VkExtent3D size = {d.mode.hdisplay, d.mode.vdisplay, 1};
    struct endpoint gpu = {0};
    struct endpoint allocator = {0};
    if (imported) connect_gpu(&allocator, render, 1, 0, 1);
    if (!after_exit) connect_gpu(&gpu, render, 1, 1, 1);
    /* In exit mode fork before any Vulkan call. Only the parent uses KMS. */
    for (unsigned phase = 0; phase < (rgb30 ? 4u : 3u); ++phase) {
        if (!after_exit) {
            produce_frame(&gpu, imported ? &allocator : NULL, &d, -1, size, phase, rgb30, 0);
            continue;
        }
        int sockets[2];
        CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets));
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            CHECK(!close(d.fd) && !close(sockets[0]));
            connect_gpu(&gpu, render, 1, phase == 0, 1);
            produce_frame(&gpu, NULL, NULL, sockets[1], size, phase, rgb30, late_import);
            disconnect_gpu(&gpu);
            CHECK(!close(sockets[1]));
            _exit(0);
        }
        close(sockets[1]);
        /* Do not even receive the FD until the producer has gone. */
        if (late_import) CHECK(producer_exited(pid));
        uint32_t pitch = 0, fb = 0;
        int fd = transfer_fd(sockets[0], &pitch, sizeof(pitch), -1);
        int rc = fd < 0 ? -1 : direct_import(&d, phase, rgb30, fd, pitch, modifier, &fb);
        if (fd >= 0 && close(fd)) rc = -1;
        if (!late_import && !rc && fb && !confirm_import(sockets[0])) rc = -1;
        close(sockets[0]);
        /* No producer device, process, DMA-BUF FD or GEM handle survives. */
        if (!late_import) CHECK(producer_exited(pid));
        CHECK(!rc && fb && !direct_present(&d, phase, rgb30, fb, modifier, 1, late_import, 0));
    }
    CHECK(!close(d.fd));
    if (!after_exit) disconnect_gpu(&gpu);
    if (imported) disconnect_gpu(&allocator);
}

int main(int argc, char **argv)
{
    struct stat node;
    int direct = argc >= 4 && !strcmp(argv[2], "--isolated-inactive-card");
    int rgb30 = direct && argc >= 5 && !strcmp(argv[4], "--rgb30");
    int imported = direct && argc == 5 + rgb30 && !strcmp(argv[4 + rgb30], "--imported");
    int after_exit = direct && argc >= 5 + rgb30 && !strcmp(argv[4 + rgb30], "--after-exit");
    int late_import = after_exit && argc == 6 + rgb30 && !strcmp(argv[5 + rgb30], "--late-import");
    int layouts = argc == 3 && !strcmp(argv[2], "--layouts");
    int linear = argc > 2 && !strcmp(argv[2], "--linear");
    int normal = argc > 2 + linear && !strcmp(argv[2 + linear], "--normal-fp16");
    delayed = argc > 2 + linear && !strcmp(argv[2 + linear], "--delayed");
    if (argc != 2 + linear + normal + delayed + layouts + 2 * direct + rgb30 + imported + after_exit + late_import || lstat(argv[1], &node) || !S_ISCHR(node.st_mode) ||
        major(node.st_rdev) != 226 || minor(node.st_rdev) < 128) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDN [--isolated-inactive-card /dev/dri/cardN [--rgb30] [--imported | --after-exit [--late-import]] | --layouts | [--linear] [--normal-fp16|--delayed]]\n", argv[0]);
        return 2;
    }
    if (linear) modifier = 0; // DRM_FORMAT_MOD_LINEAR, never a fallback
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (normal) puts("DIAGNOSTIC FP16 normal values only");
    struct endpoint a = {0}, b = {0};
    const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R16G16B16A16_SFLOAT};
    const VkExtent3D sizes[] = {{257, 129, 1}, {1005, 1015, 1}};
    int sockets[2] = {-1, -1};
    if (!direct && !layouts) {
        CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets));
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            close(sockets[0]);
            delayed = 0;
            connect_gpu(&a, node.st_rdev, 1, 0, 0);
            for (size_t i = 0; i < sizeof(formats)/sizeof(*formats); ++i)
                for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); ++j)
                    process_image(&a, sockets[1], NULL, formats[i], sizes[j],
                                  normal && formats[i] == VK_FORMAT_R16G16B16A16_SFLOAT);
            disconnect_gpu(&a);
            close(sockets[1]);
            return 0;
        }
        close(sockets[1]);
        CHECK(producer_exited(pid));
    }
    if (direct) {
        present_images(argv[3], node.st_rdev, rgb30, after_exit, late_import, imported);
        puts("PASS direct Vulkan KMS scanout");
        return 0;
    }
    connect_gpu(&a, node.st_rdev, 1, 1, 0);
    if (layouts) {
        for (size_t i = 0; i < sizeof(formats)/sizeof(*formats); ++i) describe_layouts(a.gpu, formats[i]);
        disconnect_gpu(&a);
        puts("PASS DMA-BUF modifier queries for 5 formats");
        return 0;
    }
    connect_gpu(&b, node.st_rdev, 0, 1, 0);
    if (delayed) exchange(&a, &b, VK_FORMAT_B8G8R8A8_UNORM, (VkExtent3D){257, 129, 1}, 0, NULL);
    for (size_t i = 0; i < sizeof(formats)/sizeof(*formats); ++i) {
        int normal_half = normal && formats[i] == VK_FORMAT_R16G16B16A16_SFLOAT;
        for (size_t j = 0; j < sizeof(sizes)/sizeof(*sizes); ++j) {
            struct image_record process = process_image(&b, sockets[0], &a, formats[i], sizes[j], normal_half);
            exchange(&a, &b, formats[i], sizes[j], normal_half, &process);
        }
    }
    close(sockets[0]);
    disconnect_gpu(&b);
    disconnect_gpu(&a);
    return 0;
}
