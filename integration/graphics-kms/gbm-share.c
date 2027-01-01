// SPDX-License-Identifier: MIT
// Exercise independent DRM file namespaces without starting a compositor.
#define _DEFAULT_SOURCE 1
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include "probe-ipc.h"
#include <sys/stat.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s line %d errno=%d\n", #expr, __LINE__, errno); \
    goto out; } } while (0)

/* GBM allocation policy and implicit ADDFB2 are independent. Resolve
 * the layout from the object, drop the first FB, and recreate it using
 * only GETFB2 output. The probe runs as DRM master or with CAP_SYS_ADMIN. */
static int replay_framebuffer(int fd, struct drm_mode_fb_cmd2 fb)
{
    int rc = 1;
    const uint64_t modifier = fb.modifier[0];
    const uint32_t pitch = modifier == DRM_FORMAT_MOD_LINEAR ? fb.pitches[0] : fb.width * 4;
    struct drm_mode_fb_cmd2 resolved = {0}, check = {0};
    fb.flags = 0;
    fb.modifier[0] = 0;
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) && fb.fb_id);
    resolved.fb_id = fb.fb_id;
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &resolved));
    REQUIRE(resolved.handles[0] && resolved.handles[0] != fb.handles[0]);
    REQUIRE(resolved.width == fb.width && resolved.height == fb.height &&
            resolved.pixel_format == fb.pixel_format && resolved.flags == DRM_MODE_FB_MODIFIERS &&
            resolved.modifier[0] == modifier && resolved.pitches[0] == pitch && !resolved.offsets[0]);
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id));
    fb.fb_id = 0;
    resolved.fb_id = 0;
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &resolved) && resolved.fb_id);
    fb.fb_id = resolved.fb_id;
    struct drm_gem_close release = {.handle = resolved.handles[0]};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &release));
    resolved.handles[0] = 0;
    check.fb_id = fb.fb_id;
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &check));
    REQUIRE(check.handles[0] && check.handles[0] != fb.handles[0] &&
            check.width == fb.width && check.height == fb.height &&
            check.pixel_format == fb.pixel_format && check.flags == DRM_MODE_FB_MODIFIERS &&
            check.modifier[0] == modifier && check.pitches[0] == pitch && !check.offsets[0]);
    rc = 0;
out:
    if (fb.fb_id && ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id)) rc = 1;
    uint32_t handles[] = {resolved.handles[0], check.handles[0]};
    for (size_t i = 0; i < 2; i++) {
        if (!handles[i] || handles[i] == fb.handles[0]) continue;
        struct drm_gem_close close_handle = {.handle = handles[i]};
        if (ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_handle)) rc = 1;
    }
    return rc;
}

/* No modeset. Validate framebuffer metadata in the caller's DRM namespace. */
static int check_framebuffer(int fd, struct gbm_bo *bo, int implicit_first)
{
    int rc = 1;
    struct drm_mode_fb_cmd2 fb = {
        .width = gbm_bo_get_width(bo), .height = gbm_bo_get_height(bo),
        .pixel_format = gbm_bo_get_format(bo), .flags = DRM_MODE_FB_MODIFIERS,
        .handles = {gbm_bo_get_handle(bo).u32}, .pitches = {gbm_bo_get_stride(bo)},
        .modifier = {gbm_bo_get_modifier(bo)},
    };
    struct drm_mode_fb_cmd2 result = {0}, conflict = {0};
    REQUIRE(fb.handles[0]);
    if (fb.modifier[0] != DRM_FORMAT_MOD_LINEAR) {
        /* Try the wrong layout before ADDFB2 has cached a descriptor.
         * A shorter view still fits the allocation and must also fail. */
        conflict = fb;
        conflict.modifier[0] = DRM_FORMAT_MOD_LINEAR;
        conflict.height--;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
        conflict.height = fb.height;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
    } else {
        /* Both views fit the allocation. Neither has the native image
         * geometry. The correct view must still work after rejection. */
        conflict = fb;
        conflict.height--;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
        conflict.offsets[0] = 4;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
        /* Prefer a packed row so even an in-bounds pitch mismatch is exercised. */
        conflict = fb;
        conflict.pitches[0] = fb.width * 4;
        if (conflict.pitches[0] == fb.pitches[0]) conflict.pitches[0] += 4;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
        conflict.flags = 0;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
    }
    /* Keep an explicit-first path too, so an implicit lookup cannot
     * hide failures when publishing the first native descriptor. */
    if (implicit_first) REQUIRE(!replay_framebuffer(fd, fb));
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &fb) && fb.fb_id);
    result.fb_id = fb.fb_id;
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &result));
    REQUIRE(result.width == fb.width && result.height == fb.height &&
            result.pixel_format == fb.pixel_format && result.pitches[0] == fb.pitches[0] &&
            !result.offsets[0] && (result.flags & DRM_MODE_FB_MODIFIERS) &&
            result.modifier[0] == fb.modifier[0]);
    if (fb.modifier[0] != DRM_FORMAT_MOD_LINEAR) {
        conflict = fb;
        conflict.fb_id = 0;
        conflict.modifier[0] = DRM_FORMAT_MOD_LINEAR;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == EINVAL);
        conflict = fb;
        conflict.fb_id = 0;
        conflict.height--;
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == ESTALE);
        conflict.height = fb.height;
        switch (fb.pixel_format) {
        case DRM_FORMAT_XRGB2101010:
        case DRM_FORMAT_ARGB2101010:
            conflict.pixel_format = DRM_FORMAT_XBGR2101010;
            break;
        case DRM_FORMAT_XBGR2101010:
        case DRM_FORMAT_ABGR2101010:
            conflict.pixel_format = DRM_FORMAT_XRGB2101010;
            break;
        default:
            conflict.pixel_format = (fb.pixel_format == DRM_FORMAT_XRGB8888 ||
                                     fb.pixel_format == DRM_FORMAT_ARGB8888) ?
                                    DRM_FORMAT_XBGR8888 : DRM_FORMAT_XRGB8888;
        }
        REQUIRE(ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &conflict) == -1 && errno == ESTALE);
    }
    if (!implicit_first) {
        REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id));
        fb.fb_id = 0;
        REQUIRE(!replay_framebuffer(fd, fb));
    }
    rc = 0;
out:
    if (result.handles[0]) {
        struct drm_gem_close release = {.handle = result.handles[0]};
        if (ioctl(fd, DRM_IOCTL_GEM_CLOSE, &release)) rc = 1;
    }
    if (conflict.fb_id && ioctl(fd, DRM_IOCTL_MODE_RMFB, &conflict.fb_id)) rc = 1;
    if (fb.fb_id && ioctl(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id)) rc = 1;
    return rc;
}

/* Queue at most four small records. The socket holds the only cross-process
 * reference until the producer has exited. Never pass its GEM handle. */
struct transfer {
    uint32_t format, stride;
    uint64_t modifier, device, inode;
};

static int share(int sock, int late, const char *card, uint64_t modifier,
                 uint32_t format, const char *name, int implicit)
{
    const uint32_t usage = GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT;
    struct gbm_import_fd_modifier_data desc = {
        .width = 257, .height = 129, .format = format,
        .num_fds = 1, .fds = {-1}, .modifier = modifier,
    };
    struct dma_buf_export_sync_file sync = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    struct stat original, reexport;
    int rc = 1, a = -1, b = -1;
    struct gbm_device *producer = NULL, *consumer = NULL;
    struct gbm_bo *src = NULL, *dst = NULL;
    struct transfer data = {0};
    if (late) {
        desc.fds[0] = transfer_fd(sock, &data, sizeof(data), -1);
        REQUIRE(desc.fds[0] >= 0 && data.format == format && data.modifier == modifier);
        REQUIRE(data.stride >= desc.width * 4 && data.stride <= INT_MAX);
        desc.strides[0] = data.stride;
    } else {
        a = open(card, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        REQUIRE(a >= 0);
        producer = gbm_create_device(a);
        REQUIRE(producer);
        if (implicit)
            src = gbm_bo_create(producer, desc.width, desc.height, desc.format, usage);
        else
            src = gbm_bo_create_with_modifiers2(producer, desc.width, desc.height, desc.format,
                                                &modifier, 1, usage);
        REQUIRE(src);
        REQUIRE(gbm_bo_get_plane_count(src) == 1 && gbm_bo_get_modifier(src) == modifier);
        REQUIRE(gbm_bo_get_stride(src) >= desc.width * 4 && gbm_bo_get_stride(src) <= INT_MAX);
        REQUIRE(gbm_bo_get_offset(src, 0) == 0 && gbm_bo_get_format(src) == format);
        desc.strides[0] = gbm_bo_get_stride(src);
        desc.fds[0] = gbm_bo_get_fd(src);
        REQUIRE(desc.fds[0] >= 0);
    }
    b = open(card, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    REQUIRE(b >= 0);
    consumer = gbm_create_device(b);
    REQUIRE(consumer);
    REQUIRE(!fstat(desc.fds[0], &original));
    REQUIRE(ioctl(desc.fds[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync) == 0);
    struct pollfd ready = {.fd = sync.fd, .events = POLLIN};
    REQUIRE(poll(&ready, 1, 5000) == 1 && ready.revents == POLLIN);
    dst = gbm_bo_import(consumer, GBM_BO_IMPORT_FD_MODIFIER, &desc, usage);
    REQUIRE(dst);
    if (late) {
        REQUIRE(original.st_dev == data.device && original.st_ino == data.inode);
    } else {
        if (name) REQUIRE(!check_framebuffer(a, src, implicit));
        gbm_bo_destroy(src);
        src = NULL;
        gbm_device_destroy(producer);
        producer = NULL;
        close(a);
        a = -1;
    }
    close(desc.fds[0]);
    desc.fds[0] = -1;
    REQUIRE(gbm_bo_get_modifier(dst) == modifier && gbm_bo_get_plane_count(dst) == 1);
    REQUIRE(gbm_bo_get_stride(dst) == (uint32_t)desc.strides[0] && !gbm_bo_get_offset(dst, 0));
    REQUIRE(gbm_bo_get_format(dst) == desc.format && gbm_bo_get_width(dst) == desc.width &&
            gbm_bo_get_height(dst) == desc.height);
    desc.fds[0] = gbm_bo_get_fd(dst);
    REQUIRE(desc.fds[0] >= 0);
    REQUIRE(!fstat(desc.fds[0], &reexport));
    REQUIRE(original.st_dev == reexport.st_dev && original.st_ino == reexport.st_ino);
    if (name) REQUIRE(!check_framebuffer(b, dst, !implicit));
    if (!late) {
        data = (struct transfer){format, desc.strides[0], modifier, original.st_dev, original.st_ino};
        REQUIRE(!transfer_fd(sock, &data, sizeof(data), desc.fds[0]));
    } else if (name)
        printf("PASS GBM %s=%s modifier=0x%016" PRIx64 " stride=%d reject_linear=%d%s fb_replay=1 after_exit=1\n",
               implicit ? "implicit" : "framebuffer", name, modifier, desc.strides[0],
               modifier != DRM_FORMAT_MOD_LINEAR,
               modifier != DRM_FORMAT_MOD_LINEAR ? " linear_first=1" : " linear_plane=1 pitch_checked=1");
    else
        printf("PASS GBM shared modifier=0x%016" PRIx64 " stride=%d after_exit=1\n", modifier, desc.strides[0]);
    rc = 0;
out:
    if (sync.fd >= 0) close(sync.fd);
    if (desc.fds[0] >= 0) close(desc.fds[0]);
    if (dst) gbm_bo_destroy(dst);
    if (src) gbm_bo_destroy(src);
    if (consumer) gbm_device_destroy(consumer);
    if (producer) gbm_device_destroy(producer);
    if (b >= 0) close(b);
    if (a >= 0) close(a);
    return rc;
}

int main(int argc, char **argv)
{
    int implicit_deep = argc == 4 && !strcmp(argv[3], "--implicit-rgb30");
    int implicit = implicit_deep || (argc == 4 && !strcmp(argv[3], "--implicit"));
    int deep = implicit_deep || (argc == 4 && !strcmp(argv[3], "--rgb30"));
    if (argc != 3 && !deep && !implicit && !(argc == 4 && !strcmp(argv[3], "--framebuffers"))) {
        fprintf(stderr, "Usage: %s /dev/dri/cardN modifier-in-hex [--framebuffers|--implicit|--rgb30|--implicit-rgb30]\n", argv[0]);
        return 2;
    }
    char *end;
    errno = 0;
    uint64_t modifier = strtoull(argv[2], &end, 16);
    if (errno || end == argv[2] || *end || argv[2][0] == '-' || modifier == DRM_FORMAT_MOD_INVALID)
        return 2;
    static const struct {
        uint32_t format;
        const char *name;
    } formats[][4] = {{
        {GBM_FORMAT_XRGB8888, "XRGB8888"}, {GBM_FORMAT_ARGB8888, "ARGB8888"},
        {GBM_FORMAT_XBGR8888, "XBGR8888"}, {GBM_FORMAT_ABGR8888, "ABGR8888"},
    }, {
        {GBM_FORMAT_XRGB2101010, "XRGB2101010"}, {GBM_FORMAT_ARGB2101010, "ARGB2101010"},
        {GBM_FORMAT_XBGR2101010, "XBGR2101010"}, {GBM_FORMAT_ABGR2101010, "ABGR2101010"},
    }};
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets)) return 1;
    /* Fork before opening DRM or initializing any Mesa worker threads. */
    pid_t pid = fork();
    if (pid < 0) return 1;
    int late = pid != 0;
    close(sockets[!late]);
    if (late && !producer_exited(pid)) return 1;
    size_t count = argc == 3 ? 1 : sizeof(formats[0]) / sizeof(formats[0][0]);
    for (size_t i = 0; i < count; ++i) {
        if (share(sockets[late], late, argv[1], modifier, formats[deep][i].format,
                  argc == 3 ? NULL : formats[deep][i].name, implicit)) {
            fprintf(stderr, "FAIL GBM framebuffer=%s modifier=0x%016" PRIx64 " after_exit=%d\n",
                    formats[deep][i].name, modifier, late);
            return 1;
        }
    }
    close(sockets[late]);
    return 0;
}
