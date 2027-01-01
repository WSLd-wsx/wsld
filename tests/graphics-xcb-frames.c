// SPDX-License-Identifier: MIT
// Exercise the window-only sampling loop with a delayed synthetic X reply.
#define _GNU_SOURCE
#include <assert.h>
#include "../integration/graphics-kms/pattern.h"
#include "../integration/graphics-kms/x11-layout.h"

static unsigned frame, reads, waits, markers;
static int stuck;
static struct x11_layout layout;
static xcb_get_image_cookie_t request(xcb_connection_t *, uint8_t, xcb_drawable_t,
                                      int16_t, int16_t, uint16_t, uint16_t, uint32_t);
static xcb_get_image_reply_t *reply(xcb_connection_t *, xcb_get_image_cookie_t, xcb_generic_error_t **);
static int marker(unsigned phase)
{
    assert(markers < 3 && phase == 3 + markers);
    assert(frame == (markers == 0 ? 0 : markers == 1 ? 15 : 31));
    ++markers;
    return 0;
}

#define main xcb_probe
#define xcb_get_image request
#define xcb_get_image_reply reply
#define hold_pattern marker
#define usleep(delay) do { assert((delay) == 25000); ++waits; } while (0)
#include "../integration/graphics-kms/vulkan-xcb.c"
#undef main

static xcb_get_image_cookie_t request(xcb_connection_t *c, uint8_t format, xcb_drawable_t window,
                                      int16_t x, int16_t y, uint16_t w, uint16_t h, uint32_t mask)
{
    assert(!c && format == XCB_IMAGE_FORMAT_Z_PIXMAP && window == 42);
    assert(w == 1 && h == 1 && mask == UINT32_MAX);
    unsigned cell = reads % 9;
    assert((unsigned)x == (2 * (cell % 3) + 1) * (frame < 16 ? 755 : 656) / 6);
    assert((unsigned)y == (2 * (cell / 3) + 1) * (frame < 16 ? 566 : 492) / 6);
    return (xcb_get_image_cookie_t){.sequence = ++reads};
}

static xcb_get_image_reply_t *reply(xcb_connection_t *c, xcb_get_image_cookie_t cookie, xcb_generic_error_t **err)
{
    assert(!c && !err && cookie.sequence == reads);
    xcb_get_image_reply_t *p = calloc(1, sizeof(*p) + 4);
    assert(p);
    p->depth = layout.depth;
    p->length = 1;
    unsigned source = stuck || reads <= 9 ? (frame + 31) % 32 : frame;
    unsigned cell = (reads - 1) % 9;
    uint32_t rgb = sample_color(xcb_phase(source), cell);
    uint32_t pixel = x11_color(layout, rgb) | (UINT32_MAX << layout.depth);
    memcpy(p + 1, &pixel, sizeof(pixel));
    return p;
}

int main(int argc, char **argv)
{
    stuck = argc == 2 && !strcmp(argv[1], "--stuck");
    assert(argc == 1 || stuck);
    for (unsigned i = 0; i < 4; ++i) {
        layout = (struct x11_layout){i < 2 ? 24 : 30, i % 2};
        struct fixture f = {.platform = {.window = 42, .layout = layout}};
        markers = 0;
        for (frame = 0; frame < 32; ++frame) {
            struct chain s = {.size = frame < 16 ? (VkExtent2D){755,566} : (VkExtent2D){656,492}};
            reads = waits = 0;
            read_pattern(&f, &s, frame);
            assert(reads == 18 && waits == 2);
        }
        assert(markers == 3);
    }
}
