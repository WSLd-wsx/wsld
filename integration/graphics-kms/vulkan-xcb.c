// SPDX-License-Identifier: MIT
// Exercise the distribution Vulkan WSI and X server without a window manager.
// Run on an isolated X display. The caller supplies the session render node.
#define _GNU_SOURCE
#define VK_USE_PLATFORM_XCB_KHR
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
    xcb_connection_t *c;
    xcb_window_t window;
    VkInstance instance;
    VkSurfaceKHR surface;
    VkPhysicalDevice physical;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkRenderPass render;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore acquired;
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

static void open_display(struct fixture *f, const struct stat *node)
{
    int index;
    f->c = xcb_connect(NULL, &index);
    CHECK(f->c && !xcb_connection_has_error(f->c));
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(f->c));
    while (index-- > 0 && it.rem) xcb_screen_next(&it);
    CHECK(it.rem && it.data->root_depth == 24);
    xcb_screen_t *screen = it.data;
    f->window = xcb_generate_id(f->c);
    const uint32_t override = 1;
    CHECK(!xcb_request_check(f->c, xcb_create_window_checked(f->c, screen->root_depth, f->window,
        screen->root, 0, 0, 160, 120, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
        XCB_CW_OVERRIDE_REDIRECT, &override)));
    CHECK(!xcb_request_check(f->c, xcb_map_window_checked(f->c, f->window)));
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX Vulkan XCB probe", .apiVersion = VK_API_VERSION_1_2};
    const char *ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext};
    VK(vkCreateInstance(&ci, NULL, &f->instance));
    const VkXcbSurfaceCreateInfoKHR surface = {.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
        .connection = f->c, .window = f->window};
    VK(vkCreateXcbSurfaceKHR(f->instance, &surface, NULL, &f->surface));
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
            vkGetPhysicalDeviceXcbPresentationSupportKHR(f->physical, f->family, f->c, screen->root_visual)) break;
    }
    CHECK(f->family < count);
    const float priority = 1;
    const VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = f->family, .queueCount = 1, .pQueuePriorities = &priority};
    const char *swap = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1,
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
    const VkAttachmentDescription color = {.format = VK_FORMAT_B8G8R8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
    const VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    const VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = 1, .pColorAttachments = &ref};
    const VkRenderPassCreateInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &color, .subpassCount = 1, .pSubpasses = &sub};
    VK(vkCreateRenderPass(f->device, &pass, NULL, &f->render));
}

static void create_chain(struct fixture *f, struct chain *s, unsigned percent, VkSwapchainKHR old)
{
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(f->c, xcb_get_geometry(f->c, f->window), NULL);
    CHECK(g);
    xcb_window_t root = g->root;
    free(g);
    g = xcb_get_geometry_reply(f->c, xcb_get_geometry(f->c, root), NULL);
    CHECK(g && g->width >= 128 && g->height >= 128);
    uint32_t w = g->width * percent / 100, h = g->height * percent / 100;
    uint32_t geom[] = {(g->width - w) / 2, (g->height - h) / 2, w, h, XCB_STACK_MODE_ABOVE};
    free(g);
    CHECK(!xcb_request_check(f->c, xcb_configure_window_checked(f->c, f->window, XCB_CONFIG_WINDOW_X |
        XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
        XCB_CONFIG_WINDOW_STACK_MODE, geom)));
    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(f->physical, f->surface, &caps));
    CHECK(caps.currentExtent.width == w && caps.currentExtent.height == h);
    CHECK((caps.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
          (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR));
    s->size = caps.currentExtent;
    VkSurfaceFormatKHR formats[128];
    uint32_t count = 128, matched = 0;
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(f->physical, f->surface, &count, formats));
    for (uint32_t i = 0; i < count; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) matched = 1;
    CHECK(matched);
    const VkSwapchainCreateInfoKHR swap = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = f->surface, .minImageCount = caps.minImageCount, .imageFormat = VK_FORMAT_B8G8R8A8_UNORM,
        .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = s->size, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE, .oldSwapchain = old};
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

static void present(struct fixture *f, struct chain *s, uint32_t phase)
{
    uint32_t index;
    VK(vkAcquireNextImageKHR(f->device, s->swapchain, timeout, f->acquired, VK_NULL_HANDLE, &index));
    CHECK(index < s->count);
    VK(vkResetCommandBuffer(f->cmd, 0));
    const VkCommandBufferBeginInfo start = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(f->cmd, &start));
    const VkRenderPassBeginInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = f->render, .framebuffer = s->buffers[index], .renderArea = {{0, 0}, s->size}};
    vkCmdBeginRenderPass(f->cmd, &pass, VK_SUBPASS_CONTENTS_INLINE);
    for (unsigned row = 0; row < 3; ++row) for (unsigned col = 0; col < 3; ++col) {
        uint32_t rgb = pattern(phase, col, row, 3, 3);
        VkClearAttachment clear = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
        for (unsigned channel = 0; channel < 4; channel++)
            clear.clearValue.color.float32[channel] = ((rgb >> (channel == 3 ? 24 : 16 - channel * 8)) & 255) / 255.f;
        uint32_t x = s->size.width * col / 3, y = s->size.height * row / 3;
        VkClearRect rect = {.rect = {{x, y}, {s->size.width * (col + 1) / 3 - x,
                                             s->size.height * (row + 1) / 3 - y}}, .layerCount = 1};
        vkCmdClearAttachments(f->cmd, 1, &clear, 1, &rect);
    }
    vkCmdEndRenderPass(f->cmd);
    VK(vkEndCommandBuffer(f->cmd));
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &f->acquired, .pWaitDstStageMask = &stage,
        .commandBufferCount = 1, .pCommandBuffers = &f->cmd,
        .signalSemaphoreCount = 1, .pSignalSemaphores = &s->ready[index]};
    VK(vkQueueSubmit(f->queue, 1, &submit, f->fence));
    const VkPresentInfoKHR show = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
        .waitSemaphoreCount = 1, .pWaitSemaphores = &s->ready[index],
        .swapchainCount = 1, .pSwapchains = &s->swapchain, .pImageIndices = &index};
    VK(vkQueuePresentKHR(f->queue, &show));
    VK(vkWaitForFences(f->device, 1, &f->fence, VK_TRUE, timeout));
    VK(vkResetFences(f->device, 1, &f->fence));
}

static void read_pattern(struct fixture *f, struct chain *s, unsigned phase)
{
    for (int attempt = 0; attempt < 60; attempt++) {
        usleep(25000);
        int matches = 0;
        for (unsigned row = 0; row < 3; row++) for (unsigned col = 0; col < 3; col++) {
            uint32_t x = (2 * col + 1) * s->size.width / 6, y = (2 * row + 1) * s->size.height / 6;
            xcb_get_image_reply_t *pixels = xcb_get_image_reply(f->c, xcb_get_image(f->c,
                XCB_IMAGE_FORMAT_Z_PIXMAP, f->window, x, y, 1, 1, UINT32_MAX), NULL);
            CHECK(pixels && xcb_get_image_data_length(pixels) == 4);
            uint32_t rgb = *(uint32_t *)xcb_get_image_data(pixels);
            free(pixels);
            if (!((rgb ^ pattern(phase, col, row, 3, 3)) & 0xffffff)) ++matches;
        }
        if (matches == 9) {
            printf("WSI pattern=%u XCB samples=%d\n", phase, matches);
            CHECK(!hold_pattern(phase));
            return;
        }
    }
    fail("XCB presented pixels", __LINE__, phase);
}

int main(int argc, char **argv)
{
    struct stat node;
    if (argc != 2 || !getenv("DISPLAY")) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDN with isolated DISPLAY set\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    CHECK(!lstat(argv[1], &node) && S_ISCHR(node.st_mode));
    struct fixture f = {0};
    struct chain a = {0}, b = {0};
    open_display(&f, &node);
    create_chain(&f, &a, 94, VK_NULL_HANDLE);
    for (unsigned i = 0; i < 16; i++) {
        unsigned phase = i == 0 ? 3 : i == 15 ? 4 : 6 + i % 3;
        present(&f, &a, phase);
        if (phase <= 4) read_pattern(&f, &a, phase);
    }
    create_chain(&f, &b, 82, a.swapchain);
    destroy_chain(&f, &a);
    for (unsigned i = 0; i < 16; i++) present(&f, &b, i == 15 ? 5 : 6 + i % 3);
    read_pattern(&f, &b, 5);
    destroy_chain(&f, &b);
    vkDestroySemaphore(f.device, f.acquired, NULL);
    vkDestroyFence(f.device, f.fence, NULL);
    vkDestroyCommandPool(f.device, f.pool, NULL);
    vkDestroyRenderPass(f.device, f.render, NULL);
    vkDestroyDevice(f.device, NULL);
    vkDestroySurfaceKHR(f.instance, f.surface, NULL);
    vkDestroyInstance(f.instance, NULL);
    CHECK(!xcb_request_check(f.c, xcb_destroy_window_checked(f.c, f.window)));
    xcb_disconnect(f.c);
    puts("PASS Vulkan XCB WSI 32 presents, resize and 27 verified XCB samples");
    return 0;
}
