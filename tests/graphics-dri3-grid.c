// SPDX-License-Identifier: MIT
// Exercise the probe's X rectangle geometry and pixel validation without X.
#define main dri3_probe
#include "../integration/graphics-kms/dri3.c"
#undef main
#include <assert.h>

static void grid(struct x11_layout layout)
{
    for (unsigned phase = 0; phase < 2; ++phase) {
        uint32_t pixels[w * h] = {0}, flipped[w * h], swapped[w * h];
        for (unsigned row = 0; row < 3; ++row) {
            for (unsigned col = 0; col < 3; ++col) {
                xcb_rectangle_t rect = grid_rectangle(col, row);
                assert(rect.x >= 0 && rect.y >= 0 && rect.width && rect.height);
                assert(rect.x + rect.width <= w && rect.y + rect.height <= h);
                uint32_t rgb = pattern(phase, rect.x, rect.y, w, h);
                uint32_t color = x11_color(layout, rgb);
                struct x11_layout reverse = {layout.depth, !layout.bgr};
                for (int y = rect.y; y < rect.y + rect.height; ++y) {
                    for (int x = rect.x; x < rect.x + rect.width; ++x) {
                        assert(!pixels[y * w + x]);
                        pixels[y * w + x] = color;
                        flipped[(h - 1 - y) * w + x] = color;
                        swapped[y * w + x] = x11_color(reverse, rgb);
                    }
                }
            }
        }
        assert(matches_grid(pixels, layout, phase));
        assert(!matches_grid(pixels, layout, 1 - phase));
        assert(!matches_grid(flipped, layout, phase));
        assert(!matches_grid(swapped, layout, phase));
        pixels[w * h - 1] ^= 1;
        assert(!matches_grid(pixels, layout, phase));
    }
}

int main(void)
{
    for (int bgr = 0; bgr <= 1; ++bgr) {
        for (unsigned depth = 24; depth <= 30; depth += 6) {
            uint32_t low = depth == 30 ? 0x3ff : 0xff;
            uint32_t high = depth == 30 ? 0x3ff00000 : 0xff0000;
            xcb_visualtype_t visual = {
                ._class = XCB_VISUAL_CLASS_TRUE_COLOR,
                .red_mask = bgr ? low : high,
                .green_mask = depth == 30 ? 0xffc00 : 0xff00,
                .blue_mask = bgr ? high : low,
            };
            struct x11_layout layout;
            assert(x11_visual_layout(depth, &visual, &layout));
            assert(layout.depth == depth && layout.bgr == (unsigned)bgr);
            assert(x11_color(layout, 0xff0000) == visual.red_mask);
            assert(x11_color(layout, 0x00ff00) == visual.green_mask);
            assert(x11_color(layout, 0x0000ff) == visual.blue_mask);
            assert(x11_color(layout, 0x008000) == (depth == 30 ? 514u << 10 : 128u << 8));
            assert(x11_matches(layout, UINT32_MAX, 0xffffff));
            grid(layout);
            assert(!x11_visual_layout(16, &visual, &layout));
            visual._class = XCB_VISUAL_CLASS_DIRECT_COLOR;
            assert(!x11_visual_layout(depth, &visual, &layout));
            visual._class = XCB_VISUAL_CLASS_TRUE_COLOR;
            visual.red_mask = visual.blue_mask;
            assert(!x11_visual_layout(depth, &visual, &layout));
        }
    }
}
