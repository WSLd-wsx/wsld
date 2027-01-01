// SPDX-License-Identifier: MIT
// Run with the software Vulkan ICD. No display, Guest or graphics card required.
#define _GNU_SOURCE
struct platform { int unused; };
#include "../integration/graphics-kms/vulkan-wsi.h"

static VkBool32 supports_present(struct fixture *f)
{
    (void)f;
    return VK_FALSE;
}

static void exercise(struct fixture *f, uint32_t width, uint32_t height, unsigned first)
{
    struct chain s = {.size = {width, height}};
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = f->format, .extent = {width, height, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VK(vkCreateImage(f->device, &image, NULL, s.images));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(f->device, s.images[0], &req);
    CHECK(req.memoryTypeBits);
    VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size, .memoryTypeIndex = __builtin_ctz(req.memoryTypeBits)};
    VkDeviceMemory storage;
    VK(vkAllocateMemory(f->device, &alloc, NULL, &storage));
    VK(vkBindImageMemory(f->device, s.images[0], storage, 0));
    VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = s.images[0], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f->format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VK(vkCreateImageView(f->device, &view, NULL, s.views));
    VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = f->render, .attachmentCount = 1, .pAttachments = s.views,
        .width = width, .height = height, .layers = 1};
    VK(vkCreateFramebuffer(f->device, &fb, NULL, s.buffers));
    for (unsigned i = first; i < first + 16; ++i) {
        record_pattern(f, &s, 0, i, VK_IMAGE_LAYOUT_GENERAL);
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &f->cmd};
        VK(vkQueueSubmit(f->queue, 1, &submit, f->fence));
        VK(vkWaitForFences(f->device, 1, &f->fence, VK_TRUE, timeout));
        verify_samples(f, i);
        static uint32_t history[32][9];
        for (unsigned j = 0; j < i; ++j)
            CHECK(memcmp(history[j], f->pixels, sizeof(f->pixels)) != 0);
        memcpy(history[i], f->pixels, sizeof(f->pixels));
        for (unsigned j = 0; j < 9; ++j)
            for (unsigned k = 0; k < j; ++k)
                CHECK(f->pixels[k] != f->pixels[j]);
        VK(vkResetFences(f->device, 1, &f->fence));
    }
    vkDestroyFramebuffer(f->device, s.buffers[0], NULL);
    vkDestroyImageView(f->device, s.views[0], NULL);
    vkDestroyImage(f->device, s.images[0], NULL);
    vkFreeMemory(f->device, storage, NULL);
}

// Hold an acquired image across replacement. Each generation needs its own
// acquire semaphore because neither wait has been submitted at the handoff.
static void replace_with_pending_image(struct fixture *f, struct chain *old, struct chain *next,
                                       uint32_t w, uint32_t h, VkPresentModeKHR mode, unsigned phase)
{
    const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore pending;
    VK(vkCreateSemaphore(f->device, &info, NULL, &pending));
    uint32_t last, first;
    VK(vkAcquireNextImageKHR(f->device, old->swapchain, timeout, pending, VK_NULL_HANDLE, &last));
    create_chain_mode(f, next, w, h, old->swapchain, mode);
    VK(vkAcquireNextImageKHR(f->device, next->swapchain, timeout, f->acquired, VK_NULL_HANDLE, &first));
    CHECK(last < old->count && first < next->count && old->images[last] != next->images[first]);
    // Finish the retired image before the first presentation on its successor.
    present_acquired(f, old, last, pending, xcb_phase(phase));
    uint32_t previous[9];
    memcpy(previous, f->pixels, sizeof(previous));
    present_acquired(f, next, first, f->acquired, xcb_phase(phase + 1));
    CHECK(memcmp(previous, f->pixels, sizeof(previous)));
    destroy_chain(f, old);
    vkDestroySemaphore(f->device, pending, NULL);
}

static void exercise_swapchains(struct fixture *f)
{
    VkPresentModeKHR modes[32];
    uint32_t count = 32;
    VK(vkGetPhysicalDeviceSurfacePresentModesKHR(f->physical, f->surface, &count, modes));
    unsigned fifo = 0;
    for (uint32_t i = 0; i < count; i++) {
        VkPresentModeKHR mode = modes[i];
        if (mode != VK_PRESENT_MODE_FIFO_KHR && mode != VK_PRESENT_MODE_MAILBOX_KHR &&
            mode != VK_PRESENT_MODE_IMMEDIATE_KHR && mode != VK_PRESENT_MODE_FIFO_RELAXED_KHR) continue;
        fifo += mode == VK_PRESENT_MODE_FIFO_KHR;
        struct chain first = {0}, next = {0};
        create_chain_mode(f, &first, 641, 479, VK_NULL_HANDLE, mode);
        for (unsigned j = 0; j < 7; j++) present(f, &first, xcb_phase(j));
        replace_with_pending_image(f, &first, &next, 513, 385, mode, 7);
        for (unsigned j = 9; j < 15; j++) present(f, &next, xcb_phase(j));
        struct chain restored = {0};
        replace_with_pending_image(f, &next, &restored, 641, 479, mode, 15);
        for (unsigned j = 17; j < 24; j++) present(f, &restored, xcb_phase(j));
        // Also cover the usual sequential resize with no outstanding acquire.
        struct chain final = {0};
        create_chain_mode(f, &final, 513, 385, restored.swapchain, mode);
        destroy_chain(f, &restored);
        for (unsigned j = 24; j < 32; j++) present(f, &final, xcb_phase(j));
        destroy_chain(f, &final);
        printf("PASS headless WSI mode=%u 32 presents, three replacements and 288 image samples\n", (unsigned)mode);
    }
    CHECK(fifo == 1);
}

int main(int argc, char **argv)
{
    (void)open_device; (void)create_chain;
    int headless = argc == 2 && !strcmp(argv[1], "--headless");
    CHECK(argc == 1 || headless);
    struct fixture f = {.format = VK_FORMAT_B8G8R8A8_UNORM, .readback = 1};
    const char *extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME};
    VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .enabledExtensionCount = headless ? 2 : 0, .ppEnabledExtensionNames = extensions};
    VK(vkCreateInstance(&info, NULL, &f.instance));
    uint32_t count = 1;
    VK(vkEnumeratePhysicalDevices(f.instance, &count, &f.physical));
    CHECK(count == 1);
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(f.physical, &props);
    CHECK(props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU);
    VkQueueFamilyProperties families[32];
    count = 32;
    vkGetPhysicalDeviceQueueFamilyProperties(f.physical, &count, families);
    while (f.family < count && !(families[f.family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) ++f.family;
    CHECK(f.family < count);
    if (headless) {
        PFN_vkCreateHeadlessSurfaceEXT create = (PFN_vkCreateHeadlessSurfaceEXT)
            vkGetInstanceProcAddr(f.instance, "vkCreateHeadlessSurfaceEXT");
        CHECK(create);
        VkHeadlessSurfaceCreateInfoEXT surface = {.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT};
        VK(create(f.instance, &surface, NULL, &f.surface));
        VkBool32 supported = VK_FALSE;
        VK(vkGetPhysicalDeviceSurfaceSupportKHR(f.physical, f.family, f.surface, &supported));
        CHECK(supported);
        create_device(&f, 1);
        exercise_swapchains(&f);
        close_device(&f);
        return 0;
    }
    create_device(&f, 0);
    exercise(&f, 640, 480, 0);
    exercise(&f, 512, 384, 16);
    uint32_t seen = 0;
    for (unsigned i = 0; i < 32; ++i) {
        unsigned phase = xcb_phase(i);
        CHECK(phase < 32 && !(seen & (1u << phase)));
        seen |= 1u << phase;
        if (i == 0 || i == 15 || i == 31) {
            CHECK(phase == (i == 0 ? 3 : i == 15 ? 4 : 5));
            for (unsigned j = 0; j < 9; ++j)
                CHECK(sample_color(phase, j) == pattern(phase, j % 3, j / 3, 3, 3));
        }
    }
    CHECK(seen == UINT32_MAX);
    close_device(&f);
    puts("PASS offscreen Vulkan 32 frames, 288 samples");
}
