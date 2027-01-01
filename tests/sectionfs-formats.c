// SPDX-License-Identifier: GPL-2.0
// Exercise the materialized primary-plane policy with and without GPU modifiers.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "wsx-opaque-uapi.h"
typedef uint32_t u32;
typedef uint64_t u64;
#define ARRAY_SIZE(x) (sizeof(x)/sizeof((x)[0]))
#ifdef TEST_LIBDRM
#include <drm_fourcc.h>
#include <xf86drmMode.h>
#else
#define DRM_FORMAT_MOD_LINEAR 0
#define DRM_FORMAT_MOD_INVALID UINT64_MAX
#define DRM_PLANE_TYPE_PRIMARY 1
#define DRM_PLANE_TYPE_CURSOR 2
#endif
#define virtio_has_feature(v, bit) ((v) & (1u << (bit)))
struct virtio_gpu_device { unsigned vdev; bool wsx_window; };
struct drm_device { struct virtio_gpu_device *dev_private; };
struct drm_plane { struct drm_device *dev; int type; };
static bool wsx_cpu_rgb30;
/* DRIVER_FORMATS */

static const u64 layouts[] = {DRM_FORMAT_MOD_LINEAR, WSX_OPAQUE_DRM_MODIFIER_EGL,
                              WSX_OPAQUE_DRM_MODIFIER};

#ifdef TEST_LIBDRM
/* Reproduce the kernel's single 64-bit format window and consume it through
 * the distribution's iterator. Check every pair, including missing entries. */
static void check_blob(const u32 *formats, unsigned count, const u64 *modifiers, const u64 *bitmap)
{
    size_t bytes = count * sizeof(*formats);
    size_t offset = (sizeof(struct drm_format_modifier_blob) + bytes + 7) & ~(size_t)7;
    size_t length = offset + ARRAY_SIZE(layouts) * sizeof(struct drm_format_modifier);
    struct drm_format_modifier_blob *data = calloc(1, length);
    assert(data);
    data->version = FORMAT_BLOB_CURRENT;
    data->count_formats = count;
    data->formats_offset = sizeof(*data);
    data->count_modifiers = ARRAY_SIZE(layouts);
    data->modifiers_offset = offset;
    memcpy(data + 1, formats, bytes);
    struct drm_format_modifier *entries = (void *)((unsigned char *)data + offset);
    assert(modifiers[ARRAY_SIZE(layouts)] == DRM_FORMAT_MOD_INVALID);
    for (unsigned i = 0; i < ARRAY_SIZE(layouts); ++i) {
        unsigned m = 0;
        while (m < ARRAY_SIZE(layouts) && layouts[m] != modifiers[i]) ++m;
        assert(m < ARRAY_SIZE(layouts));
        entries[i].modifier = modifiers[i];
        entries[i].formats = bitmap[m];
    }
    drmModePropertyBlobRes blob = {.data = data, .length = length};
    drmModeFormatModifierIterator it = {0};
    u64 seen[ARRAY_SIZE(layouts)] = {0};
    while (drmModeFormatModifierBlobIterNext(&blob, &it)) {
        unsigned i = 0, m = 0;
        while (i < count && formats[i] != it.fmt) ++i;
        while (m < ARRAY_SIZE(layouts) && layouts[m] != it.mod) ++m;
        assert(i < count && m < ARRAY_SIZE(layouts));
        u64 bit = UINT64_C(1) << i;
        assert((bitmap[m] & bit) && !(seen[m] & bit));
        seen[m] |= bit;
    }
    assert(!memcmp(seen, bitmap, sizeof(seen)));
    free(data);
}
#endif

static void check(struct virtio_gpu_device *vgdev, int type)
{
    const uint32_t *formats;
    int nformats;
    struct drm_device dev = {vgdev};
    struct drm_plane plane = {&dev, type};
    /* DRIVER_SELECT */
    _Static_assert(ARRAY_SIZE(wsx_modifiers) == ARRAY_SIZE(layouts) + 1, "Review modifier coverage");
    if (type == DRM_PLANE_TYPE_CURSOR) {
        assert(!modifiers && nformats == 1 && formats[0] == DRM_FORMAT_ARGB8888);
        return;
    }
    bool paired = virtio_has_feature(vgdev->vdev, WSX_OPAQUE_FEATURE) &&
                  virtio_has_feature(vgdev->vdev, WSX_IMPLICIT_SCANOUT_FEATURE);
    assert(!!modifiers == paired);
    if (!vgdev->wsx_window) {
        assert(nformats == 2 && formats == virtio_gpu_formats);
        return;
    }
    bool deep = paired && virtio_has_feature(vgdev->vdev, WSX_RGB30_FEATURE);
    assert(nformats == 35 + 4 * (deep || wsx_cpu_rgb30));
    assert(formats[0] == DRM_FORMAT_XRGB8888);
    u64 bitmap[3] = {0};
    for (int i = 0; i < nformats; i++) {
        u32 fmt = formats[i];
        for (int j = 0; j < i; j++) assert(formats[j] != fmt);
        bool rgb30 = fmt == DRM_FORMAT_XRGB2101010 || fmt == DRM_FORMAT_ARGB2101010 ||
                     fmt == DRM_FORMAT_XBGR2101010 || fmt == DRM_FORMAT_ABGR2101010;
        assert(rgb30 == ((deep || wsx_cpu_rgb30) && i >= 8 && i < 12));
        bool native = fmt == DRM_FORMAT_XRGB8888 || fmt == DRM_FORMAT_ARGB8888 ||
                      fmt == DRM_FORMAT_XBGR8888 || fmt == DRM_FORMAT_ABGR8888 || (rgb30 && deep);
        assert(wsx_scanout_vk_format(vgdev, wsx_framebuffer_vk_format(vgdev, fmt)) == native);
        assert(wsx_plane_format_supported(&plane, fmt, DRM_FORMAT_MOD_LINEAR) ==
               (!rgb30 || wsx_cpu_rgb30));
        for (unsigned m = 1; m <= 2; ++m)
            assert(wsx_plane_format_supported(&plane, fmt, layouts[m]) == (paired && native));
        for (unsigned m = 0; m <= 2; ++m)
            if (wsx_plane_format_supported(&plane, fmt, layouts[m]))
                bitmap[m] |= UINT64_C(1) << i;
    }
#ifdef TEST_LIBDRM
    if (paired) check_blob(formats, nformats, modifiers, bitmap);
#endif
    /* Compare a full-width reader and the sign-extended, wrapped
     * 32-bit masks observed in libdrm without invoking undefined shifts. */
    for (unsigned m = 0; m <= 2; ++m) {
        for (int i = 0; i < nformats; ++i) {
            u64 mask = UINT64_C(1) << (i % 32);
            if (i % 32 == 31) mask |= UINT64_MAX << 32;
            assert(!!(bitmap[m] & mask) == !!(bitmap[m] & (UINT64_C(1) << i)));
        }
    }
}

int main(void)
{
    for (unsigned i = 0; i < 32; ++i) {
        unsigned features = ((i & 1) ? 1u << WSX_OPAQUE_FEATURE : 0) |
                            ((i & 2) ? 1u << WSX_IMPLICIT_SCANOUT_FEATURE : 0) |
                            ((i & 4) ? 1u << WSX_RGB30_FEATURE : 0);
        struct virtio_gpu_device dev = {features, !!(i & 8)};
        wsx_cpu_rgb30 = !!(i & 16);
        check(&dev, DRM_PLANE_TYPE_PRIMARY);
        check(&dev, DRM_PLANE_TYPE_CURSOR);
    }
}
