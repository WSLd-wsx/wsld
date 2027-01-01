// SPDX-License-Identifier: MIT
// Drive KMS input fences from an independent timeline on the selected GPU.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "kms-gate.h"

struct kms_gate {
    VkInstance instance;
    VkDevice device;
    VkQueue queue;
    VkSemaphore timeline;
    VkFence fence;
    VkCommandPool pool;
    int release[2], started, signalled;
    pthread_t thread;
};

/* An implementation that blocks in submit, export or the atomic ioctl must
 * fail the test without leaving a GPU queue waiting for a user action. */
static void *watch_gate(void *arg)
{
    struct kms_gate *g = arg;
    struct pollfd p = {.fd = g->release[0], .events = POLLIN};
    int ready = poll(&p, 1, 2000);
    VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = g->timeline, .value = 1};
    VkResult result = vkSignalSemaphore(g->device, &signal);
    g->signalled = result == VK_SUCCESS && ready == 1 && p.revents == POLLIN;
    if (!g->signalled)
        fprintf(stderr, "KMS gate watchdog: poll=%d signal=%d\n", ready, result);
    return NULL;
}

int kms_gate_release(struct kms_gate *g)
{
    int rc = -1;
    if (g->started) {
        int sent = write(g->release[1], "1", 1) == 1;
        if (pthread_join(g->thread, NULL)) abort();
        if (vkQueueWaitIdle(g->queue) == VK_SUCCESS && sent && g->signalled) rc = 0;
    }
    if (g->release[0] >= 0) close(g->release[0]);
    if (g->release[1] >= 0) close(g->release[1]);
    if (g->device) {
        vkDestroyCommandPool(g->device, g->pool, NULL);
        vkDestroyFence(g->device, g->fence, NULL);
        vkDestroySemaphore(g->device, g->timeline, NULL);
        vkDestroyDevice(g->device, NULL);
    }
    if (g->instance) vkDestroyInstance(g->instance, NULL);
    free(g);
    return rc;
}

#define REQUIRE(c) do { if (!(c)) { \
    fprintf(stderr, "FAIL KMS gate %s at %d\n", #c, __LINE__); goto fail; } } while (0)

struct kms_gate *kms_gate_open(int card, const char *render, int *sync_fd)
{
    struct stat node, primary;
    if (lstat(render, &node) || !S_ISCHR(node.st_mode) ||
        major(node.st_rdev) != 226 || minor(node.st_rdev) < 128 ||
        fstat(card, &primary) || !S_ISCHR(primary.st_mode) ||
        major(primary.st_rdev) != 226 || minor(primary.st_rdev) >= 64) return NULL;
    struct kms_gate *g = calloc(1, sizeof(*g));
    if (!g) return NULL;
    g->release[0] = g->release[1] = -1;
    *sync_fd = -1;
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX KMS fence test", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    REQUIRE(vkCreateInstance(&info, NULL, &g->instance) == VK_SUCCESS);
    VkPhysicalDevice devices[32], gpu = VK_NULL_HANDLE;
    uint32_t n = 32;
    REQUIRE(vkEnumeratePhysicalDevices(g->instance, &n, devices) == VK_SUCCESS);
    for (uint32_t i = 0; i < n; ++i) {
        VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
            .pNext = &drm};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if (!drm.hasRender || makedev(drm.renderMajor, drm.renderMinor) != node.st_rdev ||
            driver.driverID != VK_DRIVER_ID_MESA_VENUS) continue;
        REQUIRE(!gpu && props.properties.apiVersion >= VK_API_VERSION_1_2);
        REQUIRE(!drm.hasPrimary || makedev(drm.primaryMajor, drm.primaryMinor) == primary.st_rdev);
        gpu = devices[i];
    }
    REQUIRE(gpu);
    VkPhysicalDeviceExternalFenceInfo query = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
        .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
    VkExternalFenceProperties props = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES};
    vkGetPhysicalDeviceExternalFenceProperties(gpu, &query, &props);
    REQUIRE(props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT);
    VkQueueFamilyProperties families[64];
    n = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, families);
    uint32_t family;
    for (family = 0; family < n; ++family)
        if (families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) break;
    REQUIRE(family < n);
    const float priority = 1;
    VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *extension = VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME;
    VkPhysicalDeviceTimelineSemaphoreFeatures feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
        .timelineSemaphore = VK_TRUE};
    VkDeviceCreateInfo device = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &q, .enabledExtensionCount = 1, .ppEnabledExtensionNames = &extension, .pNext = &feature};
    REQUIRE(vkCreateDevice(gpu, &device, NULL, &g->device) == VK_SUCCESS);
    vkGetDeviceQueue(g->device, family, 0, &g->queue);
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    REQUIRE(vkCreateCommandPool(g->device, &pool, NULL, &g->pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    REQUIRE(vkAllocateCommandBuffers(g->device, &alloc, &cmd) == VK_SUCCESS);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    REQUIRE(vkBeginCommandBuffer(cmd, &begin) == VK_SUCCESS && vkEndCommandBuffer(cmd) == VK_SUCCESS);
    VkExportFenceCreateInfo exp = {.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = &exp};
    REQUIRE(vkCreateFence(g->device, &fence, NULL, &g->fence) == VK_SUCCESS);
    VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    REQUIRE(vkCreateSemaphore(g->device, &sem, NULL, &g->timeline) == VK_SUCCESS);
    uint64_t value = 1;
    VkTimelineSemaphoreSubmitInfo timeline = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &value};
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &timeline,
        .commandBufferCount = 1, .pCommandBuffers = &cmd, .waitSemaphoreCount = 1,
        .pWaitSemaphores = &g->timeline, .pWaitDstStageMask = &stage};
    PFN_vkGetFenceFdKHR get_fd = (PFN_vkGetFenceFdKHR)vkGetDeviceProcAddr(g->device, "vkGetFenceFdKHR");
    REQUIRE(get_fd && !pipe2(g->release, O_CLOEXEC));
    REQUIRE(!pthread_create(&g->thread, NULL, watch_gate, g));
    g->started = 1;
    REQUIRE(vkQueueSubmit(g->queue, 1, &submit, g->fence) == VK_SUCCESS);
    VkFenceGetFdInfoKHR exported = {.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
        .fence = g->fence, .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT};
    REQUIRE(get_fd(g->device, &exported, sync_fd) == VK_SUCCESS && *sync_fd >= 0);
    return g;
fail:
    kms_gate_release(g);
    return NULL;
}
