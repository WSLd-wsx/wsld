// SPDX-License-Identifier: MIT
// A real DRI3 pixmap exchange through the admitted X server and render node.
#define _GNU_SOURCE
#include "pattern.h"
#include "x11-layout.h"
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xcb/dri3.h>
#include <xf86drm.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "DRI3 FAIL %s line %d\n", #expr, __LINE__); goto out; \
} } while (0)

static int checked(xcb_connection_t *c, xcb_void_cookie_t seq)
{
    xcb_generic_error_t *e = xcb_request_check(c, seq);
    if (e) {
        fprintf(stderr, "X error=%u major=%u minor=%u\n", e->error_code, e->major_code, e->minor_code);
        free(e);
        return -1;
    }
    return xcb_connection_has_error(c);
}

static int includes(const uint64_t *values, int count, uint64_t value)
{
    for (int i = 0; i < count; i++)
        if (values[i] == value) return 1;
    return 0;
}

// Xorg glamor reopens the primary node and authenticates the client with
// DRM magic. Other servers return the render node directly. In either case
// both descriptors must belong to the same kernel device.
static int same_device(int fd, int render)
{
    struct stat actual, expected;
    if (fstat(fd, &actual) || fstat(render, &expected) ||
        !S_ISCHR(actual.st_mode) || !S_ISCHR(expected.st_mode) ||
        drmGetNodeTypeFromFd(render) != DRM_NODE_RENDER) return 0;
    printf("DRI3 opened=%u:%u expected render=%u:%u\n",
           major(actual.st_rdev), minor(actual.st_rdev),
           major(expected.st_rdev), minor(expected.st_rdev));
    if (actual.st_rdev == expected.st_rdev) return 1;
    if (drmGetNodeTypeFromFd(fd) != DRM_NODE_PRIMARY || drmIsMaster(fd)) return 0;
    char node[96], peer[96];
    snprintf(node, sizeof(node), "/sys/dev/char/%u:%u/device", major(actual.st_rdev), minor(actual.st_rdev));
    snprintf(peer, sizeof(peer), "/sys/dev/char/%u:%u/device", major(expected.st_rdev), minor(expected.st_rdev));
    return !stat(node, &actual) && !stat(peer, &expected) &&
           S_ISDIR(actual.st_mode) && actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino;
}

// Use an odd extent so that the color boundaries are not evenly spaced.
// Only read back private pixmaps created by this probe.
enum { w = 257, h = 129 };

static xcb_rectangle_t grid_rectangle(unsigned col, unsigned row)
{
    unsigned x = (col * w + 2) / 3, y = (row * h + 2) / 3;
    unsigned right = ((col + 1) * w + 2) / 3, bottom = ((row + 1) * h + 2) / 3;
    return (xcb_rectangle_t){x, y, right - x, bottom - y};
}

static int draw_grid(xcb_connection_t *c, xcb_pixmap_t pixmap, struct x11_layout layout, unsigned phase)
{
    xcb_gcontext_t gc = xcb_generate_id(c);
    if (checked(c, xcb_create_gc_checked(c, gc, pixmap, 0, NULL))) return -1;
    for (unsigned row = 0; row < 3; row++) {
        for (unsigned col = 0; col < 3; col++) {
            xcb_rectangle_t rect = grid_rectangle(col, row);
            uint32_t color = x11_color(layout, pattern(phase, rect.x, rect.y, w, h));
            if (checked(c, xcb_change_gc_checked(c, gc, XCB_GC_FOREGROUND, &color)) ||
                checked(c, xcb_poly_fill_rectangle_checked(c, pixmap, gc, 1, &rect))) return -1;
        }
    }
    return checked(c, xcb_free_gc_checked(c, gc));
}

static int matches_grid(const uint32_t *data, struct x11_layout layout, unsigned phase)
{
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            if (!x11_matches(layout, data[y * w + x], pattern(phase, x, y, w, h))) return 0;
    return 1;
}

static int verify_grid(xcb_connection_t *c, xcb_pixmap_t pixmap, struct x11_layout layout, unsigned phase)
{
    int rc = -1;
    xcb_get_image_reply_t *pixels = xcb_get_image_reply(c, xcb_get_image(c,
        XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, 0, 0, w, h, UINT32_MAX), NULL);
    CHECK(pixels && pixels->depth == layout.depth && xcb_get_image_data_length(pixels) == 4 * w * h);
    const uint32_t *data = (void *)xcb_get_image_data(pixels);
    CHECK(matches_grid(data, layout, phase));
    rc = 0;
out:
    free(pixels);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc != 2 || !getenv("DISPLAY")) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDN with DISPLAY set\n", argv[0]);
        return 2;
    }
    const uint64_t modifier = UINT64_C(0x7f57535800000001);
    int rc = 1, fd = -1, second = -1;
    int *opened = NULL, *fds = NULL;
    xcb_connection_t *c = NULL;
    xcb_dri3_query_version_reply_t *version = NULL;
    xcb_dri3_get_supported_modifiers_reply_t *mods = NULL;
    xcb_dri3_open_reply_t *open_reply = NULL;
    xcb_dri3_buffers_from_pixmap_reply_t *exported = NULL;
    xcb_connection_t *peer = NULL;
    xcb_dri3_query_version_reply_t *peer_version = NULL;
    struct gbm_device *producer = NULL, *consumer = NULL;
    struct gbm_bo *source = NULL, *imported = NULL;
    second = open(argv[1], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(second >= 0 && drmGetNodeTypeFromFd(second) == DRM_NODE_RENDER);
    int screen = 0;
    c = xcb_connect(NULL, &screen);
    CHECK(c && !xcb_connection_has_error(c));
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    while (screen-- > 0 && it.rem) xcb_screen_next(&it);
    struct x11_layout layout, peer_layout;
    CHECK(it.rem && x11_screen_layout(c, it.data, &layout));
    const uint32_t format = layout.depth == 30 ?
        (layout.bgr ? GBM_FORMAT_XBGR2101010 : GBM_FORMAT_XRGB2101010) :
        (layout.bgr ? GBM_FORMAT_XBGR8888 : GBM_FORMAT_XRGB8888);
    xcb_window_t root = it.data->root;
    version = xcb_dri3_query_version_reply(c, xcb_dri3_query_version(c, 1, 2), NULL);
    CHECK(version && version->major_version == 1 && version->minor_version >= 2);
    open_reply = xcb_dri3_open_reply(c, xcb_dri3_open(c, root, 0), NULL);
    CHECK(open_reply);
    opened = xcb_dri3_open_reply_fds(c, open_reply);
    CHECK(open_reply->nfd == 1 && opened && same_device(opened[0], second));
    mods = xcb_dri3_get_supported_modifiers_reply(c, xcb_dri3_get_supported_modifiers(c, root, layout.depth, 32), NULL);
    CHECK(mods);
    CHECK(includes(xcb_dri3_get_supported_modifiers_screen_modifiers(mods),
                   xcb_dri3_get_supported_modifiers_screen_modifiers_length(mods), modifier) ||
          includes(xcb_dri3_get_supported_modifiers_window_modifiers(mods),
                   xcb_dri3_get_supported_modifiers_window_modifiers_length(mods), modifier));
    producer = gbm_create_device(opened[0]);
    consumer = gbm_create_device(second);
    CHECK(producer && consumer);
    const uint32_t usage = GBM_BO_USE_RENDERING;
    source = gbm_bo_create_with_modifiers2(producer, w, h, format, &modifier, 1, usage);
    CHECK(source && gbm_bo_get_plane_count(source) == 1 && gbm_bo_get_modifier(source) == modifier);
    uint32_t stride = gbm_bo_get_stride(source);
    CHECK(stride >= w * 4 && stride <= INT_MAX && !gbm_bo_get_offset(source, 0));
    fd = gbm_bo_get_fd(source);
    CHECK(fd >= 0);
    xcb_pixmap_t pixmap = xcb_generate_id(c);
    xcb_void_cookie_t pix = xcb_dri3_pixmap_from_buffers_checked(c, pixmap, root, 1, w, h,
        stride, 0, 0, 0, 0, 0, 0, 0, layout.depth, 32, modifier, &fd);
    fd = -1; // XCB owns the transmitted descriptor.
    CHECK(!checked(c, pix));
    gbm_bo_destroy(source);
    source = NULL;
    CHECK(!draw_grid(c, pixmap, layout, 0) && !verify_grid(c, pixmap, layout, 0));
    exported = xcb_dri3_buffers_from_pixmap_reply(c, xcb_dri3_buffers_from_pixmap(c, pixmap), NULL);
    CHECK(exported);
    fds = xcb_dri3_buffers_from_pixmap_reply_fds(c, exported);
    CHECK(exported->nfd == 1 && fds && fds[0] >= 0 && exported->modifier == modifier && exported->depth == layout.depth &&
          exported->bpp == 32 && exported->width == w && exported->height == h &&
          xcb_dri3_buffers_from_pixmap_strides_length(exported) == 1 &&
          xcb_dri3_buffers_from_pixmap_offsets_length(exported) == 1 &&
          xcb_dri3_buffers_from_pixmap_strides(exported)[0] == stride &&
          !xcb_dri3_buffers_from_pixmap_offsets(exported)[0]);
    CHECK(!checked(c, xcb_free_pixmap_checked(c, pixmap)));
    // Keep a second client connected across producer shutdown. The DMA-BUF
    // must survive loss of the first client, pixmap and GBM device.
    peer = xcb_connect(NULL, &screen);
    CHECK(peer && !xcb_connection_has_error(peer));
    it = xcb_setup_roots_iterator(xcb_get_setup(peer));
    while (screen-- > 0 && it.rem) xcb_screen_next(&it);
    CHECK(it.rem && it.data->root == root && x11_screen_layout(peer, it.data, &peer_layout) &&
          peer_layout.depth == layout.depth && peer_layout.bgr == layout.bgr);
    peer_version = xcb_dri3_query_version_reply(peer, xcb_dri3_query_version(peer, 1, 2), NULL);
    CHECK(peer_version && peer_version->major_version == version->major_version &&
          peer_version->minor_version == version->minor_version);
    gbm_device_destroy(producer);
    producer = NULL;
    int closed = close(opened[0]);
    opened = NULL;
    CHECK(!closed);
    fd = fds[0];
    fds = NULL;
    xcb_disconnect(c);
    c = NULL;
    struct gbm_import_fd_modifier_data desc = {
        .width = w, .height = h, .format = format, .num_fds = 1,
        .fds = {fd}, .strides = {(int)stride}, .modifier = modifier,
    };
    imported = gbm_bo_import(consumer, GBM_BO_IMPORT_FD_MODIFIER, &desc, usage);
    CHECK(imported && gbm_bo_get_modifier(imported) == modifier && gbm_bo_get_stride(imported) == stride &&
          gbm_bo_get_width(imported) == w && gbm_bo_get_height(imported) == h &&
          gbm_bo_get_format(imported) == format &&
          gbm_bo_get_plane_count(imported) == 1 && !gbm_bo_get_offset(imported, 0));
    closed = close(fd);
    fd = -1;
    CHECK(!closed);
    fd = gbm_bo_get_fd(imported);
    CHECK(fd >= 0);
    gbm_bo_destroy(imported);
    imported = NULL;
    gbm_device_destroy(consumer);
    consumer = NULL;
    closed = close(second);
    second = -1;
    CHECK(!closed);
    pixmap = xcb_generate_id(peer);
    pix = xcb_dri3_pixmap_from_buffers_checked(peer, pixmap, root, 1, w, h,
        stride, 0, 0, 0, 0, 0, 0, 0, layout.depth, 32, modifier, &fd);
    fd = -1;
    CHECK(!checked(peer, pix));
    CHECK(!verify_grid(peer, pixmap, layout, 0));
    CHECK(!draw_grid(peer, pixmap, layout, 1) && !verify_grid(peer, pixmap, layout, 1));
    CHECK(!checked(peer, xcb_free_pixmap_checked(peer, pixmap)));
    printf("DRI3 clients=2 size=%ux%u producer_closed=1 retained=%u rewritten=%u format=%s\n",
           w, h, w * h, w * h, x11_format_name(layout));
    printf("PASS DRI3 %u.%u pixmap write/read and GBM reimport modifier=%016" PRIx64 " stride=%u\n",
           version->major_version, version->minor_version, modifier, stride);
    rc = 0;
out:
    if (fd >= 0) close(fd);
    if (imported) gbm_bo_destroy(imported);
    if (source) gbm_bo_destroy(source);
    if (producer) gbm_device_destroy(producer);
    if (consumer) gbm_device_destroy(consumer);
    if (fds) for (int i = 0; i < exported->nfd; i++) close(fds[i]);
    if (opened) for (int i = 0; i < open_reply->nfd; i++) close(opened[i]);
    free(peer_version);
    if (peer) xcb_disconnect(peer);
    free(exported);
    free(mods);
    free(open_reply);
    free(version);
    if (c) xcb_disconnect(c);
    if (second >= 0) close(second);
    return rc;
}
