// SPDX-License-Identifier: MIT
// Exercise independent DRM file namespaces without starting a compositor.
#define _GNU_SOURCE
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
#include <sys/ioctl.h>
#include <unistd.h>

#define REQUIRE(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s line %d errno=%d\n", #expr, __LINE__, errno); \
    goto out; } } while (0)

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s /dev/dri/cardN modifier-in-hex\n", argv[0]);
        return 2;
    }
    char *end;
    errno = 0;
    uint64_t modifier = strtoull(argv[2], &end, 16);
    if (errno || end == argv[2] || *end || argv[2][0] == '-' || modifier == DRM_FORMAT_MOD_INVALID)
        return 2;
    const uint32_t usage = GBM_BO_USE_RENDERING | GBM_BO_USE_SCANOUT;
    struct gbm_import_fd_modifier_data desc = {
        .width = 257, .height = 129, .format = GBM_FORMAT_XRGB8888,
        .num_fds = 1, .fds = {-1}, .modifier = modifier,
    };
    struct dma_buf_export_sync_file sync = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    int rc = 1, a = -1, b = -1;
    struct gbm_device *producer = NULL, *consumer = NULL;
    struct gbm_bo *src = NULL, *dst = NULL;
    a = open(argv[1], O_RDWR | O_CLOEXEC);
    REQUIRE(a >= 0);
    b = open(argv[1], O_RDWR | O_CLOEXEC);
    REQUIRE(b >= 0);
    producer = gbm_create_device(a);
    REQUIRE(producer);
    consumer = gbm_create_device(b);
    REQUIRE(consumer);
    src = gbm_bo_create_with_modifiers2(producer, desc.width, desc.height, desc.format,
                                         &modifier, 1, usage);
    REQUIRE(src);
    REQUIRE(gbm_bo_get_plane_count(src) == 1 && gbm_bo_get_modifier(src) == modifier);
    REQUIRE(gbm_bo_get_stride(src) >= desc.width * 4 && gbm_bo_get_stride(src) <= INT_MAX);
    REQUIRE(gbm_bo_get_offset(src, 0) == 0);
    desc.strides[0] = gbm_bo_get_stride(src);
    desc.fds[0] = gbm_bo_get_fd(src);
    REQUIRE(desc.fds[0] >= 0);
    REQUIRE(ioctl(desc.fds[0], DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync) == 0);
    struct pollfd ready = {.fd = sync.fd, .events = POLLIN};
    REQUIRE(poll(&ready, 1, 5000) == 1 && ready.revents == POLLIN);
    dst = gbm_bo_import(consumer, GBM_BO_IMPORT_FD_MODIFIER, &desc, usage);
    REQUIRE(dst);
    gbm_bo_destroy(src);
    src = NULL;
    close(desc.fds[0]);
    desc.fds[0] = -1;
    REQUIRE(gbm_bo_get_modifier(dst) == modifier && gbm_bo_get_plane_count(dst) == 1);
    REQUIRE(gbm_bo_get_stride(dst) == (uint32_t)desc.strides[0] && !gbm_bo_get_offset(dst, 0));
    REQUIRE(gbm_bo_get_format(dst) == desc.format && gbm_bo_get_width(dst) == desc.width &&
            gbm_bo_get_height(dst) == desc.height);
    desc.fds[0] = gbm_bo_get_fd(dst);
    REQUIRE(desc.fds[0] >= 0);
    printf("PASS GBM shared modifier=0x%016" PRIx64 " stride=%d\n", modifier, desc.strides[0]);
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
