// SPDX-License-Identifier: MIT
// Shared by the XCB and Wayland probes. Each defines struct platform.
#ifndef WSX_VULKAN_WSI_H
#define WSX_VULKAN_WSI_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include "pattern.h"

enum { max_images = 16 };
static const uint64_t timeout = UINT64_C(5000000000);
static void fail(const char *expr, int line, int result)
{
    fprintf(stderr, "WSI FAIL %s line=%d result=%d\n", expr, line, result);
    exit(1);
}
#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__, -1); } while (0)
#define VK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) fail(#call, __LINE__, r_); } while (0)

struct fixture {
    struct platform platform;
    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkFormat format;
    VkRenderPass render;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
    int readback;
    VkBuffer samples;
    VkDeviceMemory storage;
    uint32_t pixels[9];
};

struct chain {
    VkSwapchainKHR swapchain;
    VkExtent2D size;
    uint32_t count;
    VkImage images[max_images];
    VkImageView views[max_images];
    VkFramebuffer buffers[max_images];
    VkSemaphore ready[max_images];
};

#include "wsi-readback.h"

static VkBool32 supports_present(struct fixture *f);

static void create_device(struct fixture *f, int swapchain)
{
    const float priority = 1;
    const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = f->family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *swap = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = swapchain ? 1 : 0,
        .ppEnabledExtensionNames = &swap};
    VK(vkCreateDevice(f->physical, &di, NULL, &f->device));
    vkGetDeviceQueue(f->device, f->family, 0, &f->queue);
    const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = f->family, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
    VK(vkCreateCommandPool(f->device, &pool, NULL, &f->pool));
    const VkCommandBufferAllocateInfo cmd = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = f->pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(f->device, &cmd, &f->cmd));
    const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(f->device, &fence, NULL, &f->fence));
    const VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VK(vkCreateSemaphore(f->device, &sem, NULL, &f->acquired));
    if (f->readback) open_samples(f);
    const VkAttachmentDescription color = {.format = f->format,
        .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = f->readback ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    const VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &ref};
    const VkRenderPassCreateInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &color, .subpassCount = 1, .pSubpasses = &sub};
    VK(vkCreateRenderPass(f->device, &pass, NULL, &f->render));
}

static void open_device(struct fixture *f, const struct stat *node)
{
    VkPhysicalDevice devices[32];
    uint32_t count = 32;
    VK(vkEnumeratePhysicalDevices(f->instance, &count, devices));
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceDrmPropertiesEXT drm = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
        VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES,
            .pNext = &drm};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &driver};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if (driver.driverID != VK_DRIVER_ID_MESA_VENUS || !drm.hasRender ||
            makedev(drm.renderMajor, drm.renderMinor) != node->st_rdev) continue;
        CHECK(!f->physical);
        f->physical = devices[i];
        printf("WSI GPU=%s vendor=%04x device=%04x driver=%s\n", props.properties.deviceName,
               props.properties.vendorID, props.properties.deviceID, driver.driverInfo);
    }
    CHECK(f->physical);
    VkQueueFamilyProperties families[64];
    count = 64;
    vkGetPhysicalDeviceQueueFamilyProperties(f->physical, &count, families);
    for (f->family = 0; f->family < count; ++f->family) {
        VkBool32 supported = VK_FALSE;
        VK(vkGetPhysicalDeviceSurfaceSupportKHR(f->physical, f->family, f->surface, &supported));
        if (supported && (families[f->family].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
            supports_present(f)) break;
    }
    CHECK(f->family < count);
    create_device(f, 1);
}

static void create_chain_mode(struct fixture *f, struct chain *s, uint32_t w, uint32_t h,
                              VkSwapchainKHR old, VkPresentModeKHR mode)
{
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(f->physical, f->surface, &caps));
    if (caps.currentExtent.width == UINT32_MAX) {
        CHECK(caps.currentExtent.height == UINT32_MAX &&
              w >= caps.minImageExtent.width && w <= caps.maxImageExtent.width &&
              h >= caps.minImageExtent.height && h <= caps.maxImageExtent.height);
    } else {
        CHECK(caps.currentExtent.width == w && caps.currentExtent.height == h);
    }
    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (f->readback) usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    CHECK((caps.supportedUsageFlags & usage) == usage &&
          (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR));
    s->size = (VkExtent2D){w, h};
    VkSurfaceFormatKHR formats[128];
    uint32_t count = 128, matched = 0;
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(f->physical, f->surface, &count, formats));
    for (uint32_t i = 0; i < count; i++)
        if (formats[i].format == f->format &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) matched = 1;
    CHECK(matched);
    const VkSwapchainCreateInfoKHR swap = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = f->surface, .minImageCount = caps.minImageCount, .imageFormat = f->format,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = s->size, .imageArrayLayers = 1,
        .imageUsage = usage, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = mode, .clipped = f->readback ? VK_FALSE : VK_TRUE, .oldSwapchain = old};
    VK(vkCreateSwapchainKHR(f->device, &swap, NULL, &s->swapchain));
    s->count = max_images;
    VK(vkGetSwapchainImagesKHR(f->device, s->swapchain, &s->count, s->images));
    CHECK(s->count && s->count <= max_images);
    for (uint32_t i = 0; i < s->count; i++) {
        const VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = s->images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = swap.imageFormat,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK(vkCreateImageView(f->device, &vi, NULL, &s->views[i]));
        const VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .renderPass = f->render, .attachmentCount = 1, .pAttachments = &s->views[i],
            .width = w, .height = h, .layers = 1};
        VK(vkCreateFramebuffer(f->device, &fb, NULL, &s->buffers[i]));
        const VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VK(vkCreateSemaphore(f->device, &sem, NULL, &s->ready[i]));
    }
    printf("WSI swapchain=%ux%u images=%u recreated=%u\n", w, h, s->count, old != VK_NULL_HANDLE);
}

static void create_chain(struct fixture *f, struct chain *s, uint32_t w, uint32_t h, VkSwapchainKHR old)
{
    create_chain_mode(f, s, w, h, old, VK_PRESENT_MODE_FIFO_KHR);
}

static void destroy_chain(struct fixture *f, struct chain *s)
{
    VK(vkQueueWaitIdle(f->queue));
    for (uint32_t i = 0; i < s->count; ++i) {
        vkDestroyFramebuffer(f->device, s->buffers[i], NULL);
        vkDestroyImageView(f->device, s->views[i], NULL);
        vkDestroySemaphore(f->device, s->ready[i], NULL);
    }
    vkDestroySwapchainKHR(f->device, s->swapchain, NULL);
}

static void record_pattern(struct fixture *f, struct chain *s, uint32_t index,
                           uint32_t phase, VkImageLayout final)
{
    VK(vkResetCommandBuffer(f->cmd, 0));
    const VkCommandBufferBeginInfo start = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(f->cmd, &start));
    const VkRenderPassBeginInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = f->render, .framebuffer = s->buffers[index], .renderArea = {{0, 0}, s->size}};
    vkCmdBeginRenderPass(f->cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
    for (unsigned row = 0; row < 3; ++row) for (unsigned col = 0; col < 3; ++col) {
        uint32_t rgb = sample_color(phase, 3 * row + col);
        VkClearAttachment clear = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
        for (unsigned channel = 0; channel < 4; channel++)
            clear.clearValue.color.float32[channel] = ((rgb >> (channel == 3 ? 24 : 16 - channel * 8)) & 255) / 255.f;
        uint32_t x = s->size.width * col / 3, y = s->size.height * row / 3;
        VkClearRect rect = {.rect = {{x, y}, {s->size.width * (col + 1) / 3 - x,
                                             s->size.height * (row + 1) / 3 - y}}, .layerCount = 1};
        vkCmdClearAttachments(f->cmd, 1, &clear, 1, &rect);
    }
    vkCmdEndRenderPass(f->cmd);
    if (f->readback) copy_samples(f, s->images[index], s->size, final);
    VK(vkEndCommandBuffer(f->cmd));
}

static void present_acquired(struct fixture *f, struct chain *s, uint32_t index,
                             VkSemaphore acquired, uint32_t phase)
{
    CHECK(index < s->count);
    record_pattern(f, s, index, phase, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &acquired, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &f->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s->ready[index]};
    VK(vkQueueSubmit(f->queue, 1, &submit, f->fence));
    const VkPresentInfoKHR show = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s->ready[index],
        .swapchainCount = 1, .pSwapchains = &s->swapchain, .pImageIndices = &index};
    VK(vkQueuePresentKHR(f->queue, &show));
    VK(vkWaitForFences(f->device, 1, &f->fence, VK_TRUE, timeout));
    if (f->readback) verify_samples(f, phase);
    VK(vkResetFences(f->device, 1, &f->fence));
}

static void present(struct fixture *f, struct chain *s, uint32_t phase)
{
    uint32_t index;
    VK(vkAcquireNextImageKHR(f->device, s->swapchain, timeout, f->acquired, VK_NULL_HANDLE, &index));
    present_acquired(f, s, index, f->acquired, phase);
}

static void close_device(struct fixture *f)
{
    if (f->readback) {
        vkDestroyBuffer(f->device, f->samples, NULL);
        vkFreeMemory(f->device, f->storage, NULL);
    }
    vkDestroySemaphore(f->device, f->acquired, NULL);
    vkDestroyFence(f->device, f->fence, NULL);
    vkDestroyCommandPool(f->device, f->pool, NULL);
    vkDestroyRenderPass(f->device, f->render, NULL);
    vkDestroyDevice(f->device, NULL);
    if (f->surface) vkDestroySurfaceKHR(f->instance, f->surface, NULL);
    vkDestroyInstance(f->instance, NULL);
}
#endif
