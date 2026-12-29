// SPDX-License-Identifier: MIT
// A real DRI3 pixmap exchange through the admitted X server and render node.
#define _GNU_SOURCE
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
    xcb_get_image_reply_t *pixels = NULL;
    struct gbm_device *producer = NULL, *consumer = NULL;
    struct gbm_bo *source = NULL, *imported = NULL;
    second = open(argv[1], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(second >= 0 && drmGetNodeTypeFromFd(second) == DRM_NODE_RENDER);
    int screen = 0;
    c = xcb_connect(NULL, &screen);
    CHECK(c && !xcb_connection_has_error(c));
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    while (screen-- > 0 && it.rem) xcb_screen_next(&it);
    CHECK(it.rem && it.data->root_depth == 24);
    xcb_window_t root = it.data->root;
    version = xcb_dri3_query_version_reply(c, xcb_dri3_query_version(c, 1, 2), NULL);
    CHECK(version && version->major_version == 1 && version->minor_version >= 2);
    open_reply = xcb_dri3_open_reply(c, xcb_dri3_open(c, root, 0), NULL);
    CHECK(open_reply);
    opened = xcb_dri3_open_reply_fds(c, open_reply);
    CHECK(open_reply->nfd == 1 && opened && same_device(opened[0], second));
    mods = xcb_dri3_get_supported_modifiers_reply(c, xcb_dri3_get_supported_modifiers(c, root, 24, 32), NULL);
    CHECK(mods);
    CHECK(includes(xcb_dri3_get_supported_modifiers_screen_modifiers(mods),
                   xcb_dri3_get_supported_modifiers_screen_modifiers_length(mods), modifier) ||
          includes(xcb_dri3_get_supported_modifiers_window_modifiers(mods),
                   xcb_dri3_get_supported_modifiers_window_modifiers_length(mods), modifier));
    producer = gbm_create_device(opened[0]);
    consumer = gbm_create_device(second);
    CHECK(producer && consumer);
    const uint32_t w = 257, h = 129, usage = GBM_BO_USE_RENDERING;
    source = gbm_bo_create_with_modifiers2(producer, w, h, GBM_FORMAT_XRGB8888, &modifier, 1, usage);
    CHECK(source && gbm_bo_get_plane_count(source) == 1 && gbm_bo_get_modifier(source) == modifier);
    uint32_t stride = gbm_bo_get_stride(source);
    CHECK(stride >= w * 4 && stride <= INT_MAX && !gbm_bo_get_offset(source, 0));
    fd = gbm_bo_get_fd(source);
    CHECK(fd >= 0);
    xcb_pixmap_t pixmap = xcb_generate_id(c);
    xcb_void_cookie_t pix = xcb_dri3_pixmap_from_buffers_checked(c, pixmap, root, 1, w, h,
        stride, 0, 0, 0, 0, 0, 0, 0, 24, 32, modifier, &fd);
    fd = -1; // XCB owns the transmitted descriptor.
    CHECK(!checked(c, pix));
    gbm_bo_destroy(source);
    source = NULL;
    const uint32_t color = 0x36ba71;
    xcb_gcontext_t gc = xcb_generate_id(c);
    CHECK(!checked(c, xcb_create_gc_checked(c, gc, pixmap, XCB_GC_FOREGROUND, &color)));
    const xcb_rectangle_t rect = {0, 0, w, h};
    CHECK(!checked(c, xcb_poly_fill_rectangle_checked(c, pixmap, gc, 1, &rect)));
    pixels = xcb_get_image_reply(c, xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap,
        0, 0, w, h, UINT32_MAX), NULL);
    CHECK(pixels && pixels->depth == 24 && xcb_get_image_data_length(pixels) == (int)(4 * w * h));
    const uint32_t *data = (void *)xcb_get_image_data(pixels);
    for (uint32_t i = 0; i < w * h; ++i) CHECK((data[i] & 0xffffff) == color);
    exported = xcb_dri3_buffers_from_pixmap_reply(c, xcb_dri3_buffers_from_pixmap(c, pixmap), NULL);
    CHECK(exported);
    fds = xcb_dri3_buffers_from_pixmap_reply_fds(c, exported);
    CHECK(exported->nfd == 1 && fds && exported->modifier == modifier && exported->depth == 24 &&
          exported->bpp == 32 && exported->width == w && exported->height == h &&
          xcb_dri3_buffers_from_pixmap_strides(exported)[0] == stride &&
          !xcb_dri3_buffers_from_pixmap_offsets(exported)[0]);
    CHECK(!checked(c, xcb_free_gc_checked(c, gc)));
    CHECK(!checked(c, xcb_free_pixmap_checked(c, pixmap)));
    struct gbm_import_fd_modifier_data desc = {
        .width = w, .height = h, .format = GBM_FORMAT_XRGB8888, .num_fds = 1,
        .fds = {fds[0]}, .strides = {(int)stride}, .modifier = modifier,
    };
    imported = gbm_bo_import(consumer, GBM_BO_IMPORT_FD_MODIFIER, &desc, usage);
    CHECK(imported && gbm_bo_get_modifier(imported) == modifier && gbm_bo_get_stride(imported) == stride);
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
    free(pixels);
    free(exported);
    free(mods);
    free(open_reply);
    free(version);
    if (c) xcb_disconnect(c);
    if (second >= 0) close(second);
    return rc;
}
