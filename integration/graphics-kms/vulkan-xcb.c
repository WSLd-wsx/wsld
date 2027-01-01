// SPDX-License-Identifier: MIT
// Exercise the distribution Vulkan WSI and X server without a window manager.
// Run on an isolated X display. The caller supplies the session render node.
#define _GNU_SOURCE
#define VK_USE_PLATFORM_XCB_KHR
#include "x11-layout.h"

struct platform {
    xcb_connection_t *c;
    xcb_window_t window;
    xcb_visualid_t visual;
    struct x11_layout layout;
};
#include "vulkan-wsi.h"

static VkBool32 supports_present(struct fixture *f)
{
    return vkGetPhysicalDeviceXcbPresentationSupportKHR(f->physical, f->family,
                                                        f->platform.c, f->platform.visual);
}

static void open_display(struct fixture *f, const struct stat *node)
{
    int index;
    f->platform.c = xcb_connect(NULL, &index);
    CHECK(f->platform.c && !xcb_connection_has_error(f->platform.c));
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(f->platform.c));
    while (index-- > 0 && it.rem) xcb_screen_next(&it);
    CHECK(it.rem && x11_screen_layout(f->platform.c, it.data, &f->platform.layout));
    const struct x11_layout layout = f->platform.layout;
    f->format = layout.depth == 30 ?
        (layout.bgr ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_A2R10G10B10_UNORM_PACK32) :
        (layout.bgr ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM);
    xcb_screen_t *screen = it.data;
    f->platform.window = xcb_generate_id(f->platform.c);
    const uint32_t override = 1;
    CHECK(!xcb_request_check(f->platform.c, xcb_create_window_checked(f->platform.c, screen->root_depth, f->platform.window,
        screen->root, 0, 0, 160, 120, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
        XCB_CW_OVERRIDE_REDIRECT, &override)));
    CHECK(!xcb_request_check(f->platform.c, xcb_map_window_checked(f->platform.c, f->platform.window)));
    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX Vulkan XCB probe", .apiVersion = VK_API_VERSION_1_2};
    const char *ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_XCB_SURFACE_EXTENSION_NAME};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext};
    VK(vkCreateInstance(&ci, NULL, &f->instance));
    const VkXcbSurfaceCreateInfoKHR surface = {.sType = VK_STRUCTURE_TYPE_XCB_SURFACE_CREATE_INFO_KHR,
        .connection = f->platform.c, .window = f->platform.window};
    VK(vkCreateXcbSurfaceKHR(f->instance, &surface, NULL, &f->surface));
    f->platform.visual = screen->root_visual;
    open_device(f, node);
    printf("WSI XCB format=%s\n", x11_format_name(layout));
}

static void resize_window(struct fixture *f, struct chain *s, unsigned percent, VkSwapchainKHR old)
{
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(f->platform.c, xcb_get_geometry(f->platform.c, f->platform.window), NULL);
    CHECK(g);
    xcb_window_t root = g->root;
    free(g);
    g = xcb_get_geometry_reply(f->platform.c, xcb_get_geometry(f->platform.c, root), NULL);
    CHECK(g && g->width >= 128 && g->height >= 128);
    uint32_t w = g->width * percent / 100, h = g->height * percent / 100;
    uint32_t geom[] = {(g->width - w) / 2, (g->height - h) / 2, w, h, XCB_STACK_MODE_ABOVE};
    free(g);
    CHECK(!xcb_request_check(f->platform.c, xcb_configure_window_checked(f->platform.c, f->platform.window, XCB_CONFIG_WINDOW_X |
        XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT |
        XCB_CONFIG_WINDOW_STACK_MODE, geom)));
    create_chain(f, s, w, h, old);
}

static void read_pattern(struct fixture *f, struct chain *s, unsigned frame)
{
    unsigned phase = xcb_phase(frame);
    for (int attempt = 0; attempt < 60; attempt++) {
        usleep(25000);
        int matches = 0;
        uint32_t samples[9];
        for (unsigned row = 0; row < 3; row++) for (unsigned col = 0; col < 3; col++) {
            uint32_t x = (2 * col + 1) * s->size.width / 6, y = (2 * row + 1) * s->size.height / 6;
            xcb_get_image_reply_t *pixels = xcb_get_image_reply(f->platform.c, xcb_get_image(f->platform.c,
                XCB_IMAGE_FORMAT_Z_PIXMAP, f->platform.window, x, y, 1, 1, UINT32_MAX), NULL);
            CHECK(pixels && pixels->depth == f->platform.layout.depth && xcb_get_image_data_length(pixels) == 4);
            uint32_t rgb;
            memcpy(&rgb, xcb_get_image_data(pixels), sizeof(rgb));
            free(pixels);
            unsigned cell = 3 * row + col;
            samples[cell] = rgb & ((1u << f->platform.layout.depth) - 1);
            if (x11_matches(f->platform.layout, rgb, sample_color(phase, cell))) ++matches;
        }
        if (matches == 9) {
            printf("WSI XCB frame=%u pattern=%u pixels=", frame, phase);
            for (unsigned i = 0; i < 9; ++i) printf("%08x", samples[i]);
            putchar('\n');
            if (phase >= 3 && phase <= 5) CHECK(!hold_pattern(phase));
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
    resize_window(&f, &a, 94, VK_NULL_HANDLE);
    for (unsigned i = 0; i < 16; i++) {
        present(&f, &a, xcb_phase(i));
        read_pattern(&f, &a, i);
    }
    resize_window(&f, &b, 82, a.swapchain);
    destroy_chain(&f, &a);
    for (unsigned i = 16; i < 32; i++) {
        present(&f, &b, xcb_phase(i));
        read_pattern(&f, &b, i);
    }
    destroy_chain(&f, &b);
    close_device(&f);
    CHECK(!xcb_request_check(f.platform.c, xcb_destroy_window_checked(f.platform.c, f.platform.window)));
    xcb_disconnect(f.platform.c);
    puts("PASS Vulkan XCB WSI 32 presents, resize and 288 verified XCB samples");
    return 0;
}
