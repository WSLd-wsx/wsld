// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdint.h>
#include <string.h>
#define DRM_FORMAT_XRGB1555 1
#define DRM_FORMAT_RGB565 2
#define DRM_FORMAT_RGB888 3
#define DRM_FORMAT_BGR888 5
#define DRM_FORMAT_XBGR8888 6
#define DRM_FORMAT_ABGR8888 7
#define DRM_FORMAT_XRGB2101010 8
#define DRM_FORMAT_ARGB2101010 9
#define DRM_FORMAT_XBGR2101010 10
#define DRM_FORMAT_ABGR2101010 11
#define DRM_FORMAT_RGB332 12
#define DRM_FORMAT_BGR233 13
#define DRM_FORMAT_BGR565 14
#define DRM_FORMAT_XBGR1555 15
#define DRM_FORMAT_ARGB1555 16
#define DRM_FORMAT_ABGR1555 17
#define DRM_FORMAT_XRGB4444 18
#define DRM_FORMAT_XBGR4444 19
#define DRM_FORMAT_ARGB4444 20
#define DRM_FORMAT_ABGR4444 21
#define DRM_FORMAT_C8 22
#define DRM_FORMAT_XRGB16161616 23
#define DRM_FORMAT_ARGB16161616 24
#define DRM_FORMAT_XBGR16161616 25
#define DRM_FORMAT_ABGR16161616 26
#define DRM_FORMAT_RGBX8888 27
#define DRM_FORMAT_RGBA8888 28
#define DRM_FORMAT_BGRX8888 29
#define DRM_FORMAT_BGRA8888 30
#define DRM_FORMAT_RGBX4444 31
#define DRM_FORMAT_RGBA4444 32
#define DRM_FORMAT_BGRX4444 33
#define DRM_FORMAT_BGRA4444 34
#define DRM_FORMAT_RGBX5551 35
#define DRM_FORMAT_RGBA5551 36
#define DRM_FORMAT_BGRX5551 37
#define DRM_FORMAT_BGRA5551 38
#include "../kernel-modules/sectionfs/provider/wsx-packed.h"

int main(void)
{
    uint8_t src[] = {0xab, 1, 2, 3, 4, 5, 6};
    uint8_t dst[10];
    memset(dst, 0xcd, sizeof(dst));
    assert(!wsx_packed_cpp(0));
    for (unsigned f = DRM_FORMAT_RGBX8888; f <= DRM_FORMAT_BGRA8888; ++f) {
        assert(wsx_packed_cpp(f) == 4);
        for (unsigned v = 0; v < 256; ++v) {
            uint8_t input[] = {0xfe, v, 1, v, 3, 255-v, v, 9, 7};
            unsigned blue = f >= DRM_FORMAT_BGRX8888 ? 3 : 1;
            wsx_expand_row(dst + 1, input + 1, 2, f);
            assert(dst[0] == 0xcd && dst[9] == 0xcd);
            assert(dst[blue] == 1 && dst[2] == v && dst[4-blue] == 3 && dst[4] == 255);
            assert(dst[blue+4] == v && dst[6] == 9 && dst[8-blue] == 7 && dst[8] == 255);
        }
    }
    memset(dst, 0xcd, sizeof(dst));
    for (unsigned f = DRM_FORMAT_XRGB16161616; f <= DRM_FORMAT_ABGR16161616; ++f) {
        assert(wsx_packed_cpp(f) == 8);
        for (unsigned v = 0; v <= 65535; ++v) {
            uint8_t input[] = {0xcd, v, v >> 8, 0x80, 0, 0x81, 0, 0, 0,
                               0xff, 0xff, 0, 0x80, 0, 0, 0xff, 0xff};
            unsigned low = f >= DRM_FORMAT_XBGR16161616 ? 2 : 0;
            wsx_expand_row(dst + 1, input + 1, 2, f);
            assert(dst[1 + low] == (v * 255 + 32767) / 65535);
            assert(!dst[2] && dst[3 - low] == 1 && dst[4] == 255);
            assert(dst[5 + low] == 255 && dst[6] == 128 && !dst[7 - low] && dst[8] == 255);
            assert(dst[0] == 0xcd && dst[9] == 0xcd);
        }
    }
    assert(wsx_packed_cpp(DRM_FORMAT_RGB888) == 3);
    wsx_expand_row(dst + 1, src + 1, 2, DRM_FORMAT_RGB888);
    assert(!memcmp(dst, (uint8_t[]){0xcd, 1, 2, 3, 255, 4, 5, 6, 255, 0xcd}, sizeof(dst)));
    for (unsigned f = DRM_FORMAT_BGR888; f <= DRM_FORMAT_ABGR8888; ++f) {
        const unsigned cpp = f == DRM_FORMAT_BGR888 ? 3 : 4;
        assert(wsx_packed_cpp(f) == cpp);
        const uint8_t bg24[] = {0xab, 1, 2, 3, 4, 5, 6};
        const uint8_t ab24[] = {0xab, 1, 2, 3, 0x00, 4, 5, 6, 0x77};
        wsx_expand_row(dst + 1, (cpp == 3 ? bg24 : ab24) + 1, 2, f);
        assert(!memcmp(dst, (uint8_t[]){0xcd, 3, 2, 1, 255, 6, 5, 4, 255, 0xcd}, sizeof(dst)));
    }
    memset(dst, 0xcd, sizeof(dst));
    for (unsigned f = DRM_FORMAT_XRGB1555; f <= DRM_FORMAT_RGB565; ++f) {
        unsigned bits = f == DRM_FORMAT_RGB565 ? 6 : 5;
        unsigned mask = (1u << bits) - 1;
        assert(wsx_packed_cpp(f) == 2);
        for (unsigned p = 0; p < 65536; ++p) {
            src[1] = p;
            src[2] = p >> 8;
            wsx_expand_row(dst + 1, src + 1, 1, f);
            unsigned b = p % 32, g = (p / 32) & mask, r = (p >> (bits + 5)) % 32;
            assert(dst[1] == b * 8 + b / 4);
            assert(dst[2] == (bits == 6 ? g * 4 + g / 16 : g * 8 + g / 4));
            assert(dst[3] == r * 8 + r / 4);
            assert(dst[0] == 0xcd && dst[4] == 255 && dst[5] == 0xcd);
        }
    }
    for (unsigned f = DRM_FORMAT_XRGB2101010; f <= DRM_FORMAT_ABGR2101010; ++f) {
        assert(wsx_packed_cpp(f) == 4);
        for (unsigned i = 0; i < 1024; ++i) {
            unsigned r = i, g = 1023 - i, b = (i * 13 + 7) % 1024;
            uint32_t word = (uint32_t)(i % 4) << 30 | (g << 10);
            word |= f >= DRM_FORMAT_XBGR2101010 ? (b << 20) | r : (r << 20) | b;
            for (unsigned j = 0; j < 4; ++j) src[1+j] = word >> (8*j);
            wsx_expand_row(dst + 1, src + 1, 1, f);
            assert(dst[1] == (unsigned)(b * 255.0 / 1023 + 0.5));
            assert(dst[2] == (unsigned)(g * 255.0 / 1023 + 0.5));
            assert(dst[3] == (unsigned)(r * 255.0 / 1023 + 0.5));
            assert(dst[0] == 0xcd && dst[4] == 255 && dst[5] == 0xcd);
        }
    }
    /* Independent bit positions for every input, including don't-care alpha. */
    const struct { unsigned format, red, green, blue, rbits, gbits, bbits; } layouts[] = {
        {DRM_FORMAT_RGB332, 5, 2, 0, 3, 3, 2}, {DRM_FORMAT_BGR233, 0, 3, 6, 3, 3, 2},
        {DRM_FORMAT_BGR565, 0, 5, 11, 5, 6, 5}, {DRM_FORMAT_XBGR1555, 0, 5, 10, 5, 5, 5},
        {DRM_FORMAT_ARGB1555, 10, 5, 0, 5, 5, 5}, {DRM_FORMAT_ABGR1555, 0, 5, 10, 5, 5, 5},
        {DRM_FORMAT_XRGB4444, 8, 4, 0, 4, 4, 4}, {DRM_FORMAT_XBGR4444, 0, 4, 8, 4, 4, 4},
        {DRM_FORMAT_ARGB4444, 8, 4, 0, 4, 4, 4}, {DRM_FORMAT_ABGR4444, 0, 4, 8, 4, 4, 4},
        {DRM_FORMAT_RGBX4444, 12, 8, 4, 4, 4, 4}, {DRM_FORMAT_BGRX4444, 4, 8, 12, 4, 4, 4},
        {DRM_FORMAT_RGBA4444, 12, 8, 4, 4, 4, 4}, {DRM_FORMAT_BGRA4444, 4, 8, 12, 4, 4, 4},
        {DRM_FORMAT_RGBX5551, 11, 6, 1, 5, 5, 5}, {DRM_FORMAT_BGRX5551, 1, 6, 11, 5, 5, 5},
        {DRM_FORMAT_RGBA5551, 11, 6, 1, 5, 5, 5}, {DRM_FORMAT_BGRA5551, 1, 6, 11, 5, 5, 5},
    };
    for (unsigned i = 0; i < sizeof(layouts)/sizeof(*layouts); ++i) {
        unsigned cpp = layouts[i].rbits == 3 ? 1 : 2;
        assert(wsx_packed_cpp(layouts[i].format) == cpp);
        for (unsigned word = 0; word < (1u << (8 * cpp)); ++word) {
            src[1] = word;
            src[2] = word >> 8;
            wsx_expand_row(dst + 1, src + 1, 1, layouts[i].format);
            const unsigned offsets[] = {layouts[i].blue, layouts[i].green, layouts[i].red};
            const unsigned bits[] = {layouts[i].bbits, layouts[i].gbits, layouts[i].rbits};
            for (unsigned c = 0; c < 3; ++c) {
                unsigned mask = (1u << bits[c]) - 1;
                unsigned value = (word >> offsets[c]) & mask;
                unsigned expected = bits[c] > 4 ? (value * 256 / (mask + 1) + (value >> (2*bits[c]-8)))
                                                : (value * 255 + mask/2) / mask;
                assert(dst[c+1] == expected);
            }
            assert(dst[0] == 0xcd && dst[4] == 255 && dst[5] == 0xcd);
        }
    }
    return 0;
}
