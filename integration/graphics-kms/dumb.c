// SPDX-License-Identifier: MIT
// Run on a dedicated, admitted primary node. No modeset or plane writes.
#define _GNU_SOURCE
#include <drm.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int request(int fd, unsigned long op, void *data)
{
    int rc;
    do {
        rc = ioctl(fd, op, data);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s line %d (%s)\n", #expr, __LINE__, strerror(errno)); \
    return 1; } } while (0)

static int probe(int fd, uint32_t width, uint32_t height)
{
    struct drm_mode_create_dumb bo = {.width = width, .height = height, .bpp = 32};
    CHECK(request(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo) == 0);
    CHECK(bo.handle && bo.pitch >= width * 4 && bo.size >= (uint64_t)bo.pitch * height);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(request(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0);
    volatile uint8_t *pixels = mmap(NULL, bo.size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    size_t last = (height - 1) * bo.pitch + width * 4 - 1;
    CHECK(!pixels[0] && !pixels[last]);
    pixels[0] = 0x37;
    pixels[last] = 0xa4;

    struct drm_mode_fb_cmd legacy = {.width = width, .height = height,
        .pitch = bo.pitch, .depth = 24, .bpp = 32, .handle = bo.handle};
    CHECK(request(fd, DRM_IOCTL_MODE_ADDFB, &legacy) == 0);
    CHECK(request(fd, DRM_IOCTL_MODE_RMFB, &legacy.fb_id) == 0);
    struct drm_mode_fb_cmd2 fb = {.width = width, .height = height,
        .pixel_format = DRM_FORMAT_ARGB8888, .handles = {bo.handle},
        .pitches = {bo.pitch}, .offsets = {bo.size}};
    CHECK(request(fd, DRM_IOCTL_MODE_ADDFB2, &fb) == -1 && errno == EINVAL);
    fb.offsets[0] = 0;
    fb.pitches[0] = width * 4 - 1;
    CHECK(request(fd, DRM_IOCTL_MODE_ADDFB2, &fb) == -1 && errno == EINVAL);
    fb.pitches[0] = bo.pitch;
    fb.flags = DRM_MODE_FB_MODIFIERS;
    fb.modifier[0] = DRM_FORMAT_MOD_INVALID;
    CHECK(request(fd, DRM_IOCTL_MODE_ADDFB2, &fb) == -1 && errno == EINVAL);
    fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
    if (width > 32) {
        fb.width -= 1;
        fb.offsets[0] = 4;
    }
    CHECK(request(fd, DRM_IOCTL_MODE_ADDFB2, &fb) == 0);

    struct drm_prime_handle prime = {.handle = bo.handle, .flags = DRM_CLOEXEC | DRM_RDWR};
    CHECK(request(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == 0);
    volatile uint8_t *shared = mmap(NULL, bo.size, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, prime.fd, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(shared[0] == 0x37 && shared[last] == 0xa4);
    shared[last] = 0x92;
    CHECK(pixels[last] == 0x92);
    struct drm_mode_destroy_dumb destroy = {.handle = bo.handle};
    CHECK(request(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0);
    CHECK(request(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) == -1 && errno == ENOENT);
    prime.handle = 0;
    CHECK(request(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) == 0);
    CHECK(close(prime.fd) == 0);
    destroy.handle = prime.handle;
    CHECK(request(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy) == 0);
    CHECK(request(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id) == 0);
    CHECK(munmap((void *)pixels, bo.size) == 0);
    CHECK(shared[last] == 0x92);
    CHECK(munmap((void *)shared, bo.size) == 0);
    printf("PASS dumb/fb/prime %ux%u\n", width, height);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s /dev/dri/cardN\n", argv[0]);
        return 2;
    }
    int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    struct drm_get_cap cap = {.capability = DRM_CAP_DUMB_BUFFER};
    CHECK(request(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value);
    struct drm_mode_create_dumb bad = {.width = UINT32_MAX, .height = 32, .bpp = 32};
    CHECK(request(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bad) == -1 && errno == EINVAL);
    if (probe(fd, 32, 32) || probe(fd, 257, 129) || probe(fd, 1920, 1080))
        return 1;
    CHECK(close(fd) == 0);
    return 0;
}
