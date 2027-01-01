// SPDX-License-Identifier: MIT
// Map a local X screen's 32-bpp TrueColor pixels to the probe's RGB values.
#ifndef WSX_X11_LAYOUT_H
#define WSX_X11_LAYOUT_H
#include <stdint.h>
#include <xcb/xcb.h>

struct x11_layout {
    unsigned depth, bgr;
};

static inline int x11_visual_layout(unsigned depth, const xcb_visualtype_t *v, struct x11_layout *out)
{
    if ((depth != 24 && depth != 30) || v->_class != XCB_VISUAL_CLASS_TRUE_COLOR) return 0;
    unsigned bits = depth / 3;
    uint32_t low = (1u << bits) - 1, high = low << (2 * bits);
    if (v->green_mask != low << bits ||
        !((v->red_mask == high && v->blue_mask == low) ||
          (v->red_mask == low && v->blue_mask == high))) return 0;
    *out = (struct x11_layout){depth, v->red_mask == low};
    return 1;
}

static inline int x11_screen_layout(xcb_connection_t *c, xcb_screen_t *screen, struct x11_layout *out)
{
    const xcb_setup_t *setup = xcb_get_setup(c);
    if (setup->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) return 0;
    xcb_format_iterator_t fmt = xcb_setup_pixmap_formats_iterator(setup);
    while (fmt.rem && fmt.data->depth != screen->root_depth) xcb_format_next(&fmt);
    if (!fmt.rem || fmt.data->bits_per_pixel != 32) return 0;
    xcb_depth_iterator_t depth = xcb_screen_allowed_depths_iterator(screen);
    for (; depth.rem; xcb_depth_next(&depth)) {
        if (depth.data->depth != screen->root_depth) continue;
        xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(depth.data);
        for (; v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == screen->root_visual)
                return x11_visual_layout(depth.data->depth, v.data, out);
    }
    return 0;
}

static inline const char *x11_format_name(struct x11_layout layout)
{
    if (layout.depth == 30) return layout.bgr ? "XBGR2101010" : "XRGB2101010";
    return layout.bgr ? "XBGR8888" : "XRGB8888";
}

static inline uint32_t x11_color(struct x11_layout layout, uint32_t rgb)
{
    uint32_t r = (rgb >> 16) & 255, g = (rgb >> 8) & 255, b = rgb & 255;
    uint32_t hi = layout.bgr ? b : r, lo = layout.bgr ? r : b;
    if (layout.depth == 24) return (hi << 16) | (g << 8) | lo;
    return (((hi * 1023 + 127) / 255) << 20) |
           (((g * 1023 + 127) / 255) << 10) | ((lo * 1023 + 127) / 255);
}

static inline int x11_matches(struct x11_layout layout, uint32_t actual, uint32_t rgb)
{
    return (actual & ((1u << layout.depth) - 1)) == x11_color(layout, rgb);
}
#endif
