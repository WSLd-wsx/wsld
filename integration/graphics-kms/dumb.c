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
#include "probe-ipc.h"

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
    struct drm_mode_fb_cmd info = {.fb_id = legacy.fb_id};
    CHECK(request(fd, DRM_IOCTL_MODE_GETFB, &info) == 0);
    CHECK(info.width == width && info.height == height && info.pitch == bo.pitch);
    CHECK(info.depth == 24 && info.bpp == 32);
    if (info.handle) {
        CHECK(info.handle != bo.handle);
        struct drm_gem_close release = {.handle = info.handle};
        CHECK(request(fd, DRM_IOCTL_GEM_CLOSE, &release) == 0);
    }
    CHECK(request(fd, DRM_IOCTL_MODE_RMFB, &legacy.fb_id) == 0);
    CHECK(request(fd, DRM_IOCTL_MODE_GETFB, &info) == -1 && errno == ENOENT);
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
    // No GEM handle survives here, but both mappings are still live.
    struct drm_mode_fb_cmd2 result = {.fb_id = fb.fb_id};
    CHECK(request(fd, DRM_IOCTL_MODE_GETFB2, &result) == 0);
    CHECK(result.width == fb.width && result.height == height && result.pixel_format == fb.pixel_format);
    CHECK(result.pitches[0] == bo.pitch && result.offsets[0] == fb.offsets[0]);
    CHECK(!result.handles[1] && !result.pitches[1]);
    CHECK((result.flags & DRM_MODE_FB_MODIFIERS) && result.modifier[0] == DRM_FORMAT_MOD_LINEAR);
    CHECK(!!result.handles[0] == !!info.handle);
    if (result.handles[0]) {
        struct drm_gem_close release = {.handle = result.handles[0]};
        CHECK(request(fd, DRM_IOCTL_GEM_CLOSE, &release) == 0);
    }
    struct drm_mode_closefb close_fb = {.fb_id = fb.fb_id};
    CHECK(request(fd, DRM_IOCTL_MODE_CLOSEFB, &close_fb) == 0);
    result = (struct drm_mode_fb_cmd2){.fb_id = fb.fb_id};
    CHECK(request(fd, DRM_IOCTL_MODE_GETFB2, &result) == -1 && errno == ENOENT);
    CHECK(munmap((void *)pixels, bo.size) == 0);
    CHECK(shared[last] == 0x92);
    CHECK(munmap((void *)shared, bo.size) == 0);
    printf("PASS dumb/fb/prime %ux%u\n", width, height);
    return 0;
}

enum { W = 257, H = 129 };

static int legacy_formats(int fd)
{
    static const struct { uint32_t bpp, depth, format; } modes[] = {
        {8, 8, DRM_FORMAT_C8}, {16, 15, DRM_FORMAT_XRGB1555},
        {16, 16, DRM_FORMAT_RGB565}, {24, 24, DRM_FORMAT_RGB888},
        {32, 24, DRM_FORMAT_XRGB8888}, {32, 30, DRM_FORMAT_XRGB2101010},
        {32, 32, DRM_FORMAT_ARGB8888},
    };
    for (size_t i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
        struct drm_mode_create_dumb bo = {.width = W, .height = H, .bpp = modes[i].bpp};
        CHECK(!request(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
        CHECK(bo.handle && bo.pitch >= W * modes[i].bpp / 8 && bo.size >= (uint64_t)bo.pitch * H);
        struct drm_mode_fb_cmd fb = {.width = W, .height = H, .pitch = bo.pitch,
            .bpp = modes[i].bpp, .depth = modes[i].depth, .handle = bo.handle};
        struct drm_mode_fb_cmd bad = fb;
        bad.depth = bad.bpp + 1;
        CHECK(request(fd, DRM_IOCTL_MODE_ADDFB, &bad) == -1 && errno == EINVAL);
        bad = fb;
        bad.pitch = W * modes[i].bpp / 8 - 1;
        CHECK(request(fd, DRM_IOCTL_MODE_ADDFB, &bad) == -1 && errno == EINVAL);
        CHECK(!request(fd, DRM_IOCTL_MODE_ADDFB, &fb) && fb.fb_id);
        struct drm_mode_destroy_dumb drop = {.handle = bo.handle};
        CHECK(!request(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &drop));
        struct drm_mode_fb_cmd old = {.fb_id = fb.fb_id};
        struct drm_mode_fb_cmd2 view = {.fb_id = fb.fb_id};
        CHECK(!request(fd, DRM_IOCTL_MODE_GETFB, &old));
        CHECK(!request(fd, DRM_IOCTL_MODE_GETFB2, &view));
        CHECK(old.width == W && old.height == H && old.pitch == bo.pitch);
        CHECK(old.bpp == modes[i].bpp && old.depth == modes[i].depth);
        CHECK(view.width == W && view.height == H && view.pixel_format == modes[i].format);
        CHECK(view.pitches[0] == bo.pitch && !view.offsets[0] && !view.modifier[0]);
        CHECK(!!old.handle == !!view.handles[0]);
        if (old.handle) {
            CHECK(old.handle != view.handles[0]);
            struct drm_gem_close release = {.handle = old.handle};
            CHECK(!request(fd, DRM_IOCTL_GEM_CLOSE, &release));
            release.handle = view.handles[0];
            CHECK(!request(fd, DRM_IOCTL_GEM_CLOSE, &release));
        }
        CHECK(!request(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id));
        struct drm_mode_fb_cmd2 gone = {.fb_id = view.fb_id};
        CHECK(request(fd, DRM_IOCTL_MODE_GETFB2, &gone) == -1 && errno == ENOENT);
        printf("PASS legacy ADDFB bpp=%u depth=%u fourcc=[%c%c%c%c] fb_only=1\n",
               modes[i].bpp, modes[i].depth, view.pixel_format & 255,
               (view.pixel_format >> 8) & 255, (view.pixel_format >> 16) & 255,
               view.pixel_format >> 24);
    }
    return 0;
}

struct storage {
    uint64_t offset, size;
    uint32_t pitch, bpp;
};

static int produce(int fd, int sock, unsigned bpp)
{
    struct drm_mode_create_dumb bo = {.width = W + 3, .height = H, .bpp = bpp};
    CHECK(!request(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
    CHECK(bo.handle && bo.pitch >= (W + 3) * (bpp / 8) && bo.size >= (uint64_t)bo.pitch * H);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!request(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    uint8_t *bytes = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(bytes != MAP_FAILED);
    for (size_t i = 0; i < bo.size; ++i) {
        CHECK(!bytes[i]);
        bytes[i] = (uint8_t)(i * 37 + bpp);
    }
    CHECK(!munmap(bytes, bo.size));
    struct drm_prime_handle prime = {.handle = bo.handle, .flags = DRM_CLOEXEC | DRM_RDWR};
    CHECK(!request(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime));
    struct storage data = {map.offset, bo.size, bo.pitch, bpp};
    CHECK(!transfer_fd(sock, &data, sizeof(data), prime.fd));
    CHECK(!close(prime.fd));
    // Process exit must clean up the producer's handles without losing the queued object.
    return 0;
}

/* Each independent framebuffer must survive removal of its siblings,
 * including views using another fourcc and offset into the same BO. */
static int sibling_views(int fd, uint32_t handle, uint32_t pitch, uint32_t bpp)
{
    static const uint32_t byte[] = {DRM_FORMAT_C8, DRM_FORMAT_RGB332, DRM_FORMAT_BGR233};
    static const uint32_t word[] = {
        DRM_FORMAT_RGB565, DRM_FORMAT_BGR565, DRM_FORMAT_XRGB1555, DRM_FORMAT_XBGR1555,
        DRM_FORMAT_ARGB1555, DRM_FORMAT_ABGR1555, DRM_FORMAT_XRGB4444, DRM_FORMAT_XBGR4444,
        DRM_FORMAT_ARGB4444, DRM_FORMAT_ABGR4444,
        DRM_FORMAT_RGBX4444, DRM_FORMAT_RGBA4444, DRM_FORMAT_BGRX4444, DRM_FORMAT_BGRA4444,
        DRM_FORMAT_RGBX5551, DRM_FORMAT_RGBA5551, DRM_FORMAT_BGRX5551, DRM_FORMAT_BGRA5551,
    };
    static const uint32_t wide[] = {
        DRM_FORMAT_XRGB16161616, DRM_FORMAT_ARGB16161616,
        DRM_FORMAT_XBGR16161616, DRM_FORMAT_ABGR16161616,
    };
    static const uint32_t triple[] = {DRM_FORMAT_RGB888, DRM_FORMAT_BGR888};
    static const uint32_t dword[] = {
        DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888,
        DRM_FORMAT_RGBX8888, DRM_FORMAT_RGBA8888, DRM_FORMAT_BGRX8888, DRM_FORMAT_BGRA8888,
    };
    const uint32_t *formats;
    size_t count;
    switch (bpp) {
    case 8: formats = byte; count = sizeof(byte) / sizeof(*byte); break;
    case 16: formats = word; count = sizeof(word) / sizeof(*word); break;
    case 24: formats = triple; count = sizeof(triple) / sizeof(*triple); break;
    case 32: formats = dword; count = sizeof(dword) / sizeof(*dword); break;
    case 64: formats = wide; count = sizeof(wide) / sizeof(*wide); break;
    default: return 1;
    }
    uint32_t ids[sizeof(word) / sizeof(*word)] = {0};
    CHECK(count <= sizeof(ids) / sizeof(*ids));
    for (size_t i = 0; i < count; ++i) {
        struct drm_mode_fb_cmd2 view = {
            .width = W, .height = H, .pixel_format = formats[i],
            .handles = {handle}, .pitches = {pitch}, .offsets = {2},
            .flags = DRM_MODE_FB_MODIFIERS, .modifier = {DRM_FORMAT_MOD_LINEAR},
        };
        CHECK(!request(fd, DRM_IOCTL_MODE_ADDFB2, &view) && view.fb_id);
        ids[i] = view.fb_id;
    }
    struct drm_gem_close release = {.handle = handle};
    CHECK(!request(fd, DRM_IOCTL_GEM_CLOSE, &release));
    for (size_t i = 0; i < count; ++i) {
        struct drm_mode_fb_cmd2 view = {.fb_id = ids[i]};
        CHECK(!request(fd, DRM_IOCTL_MODE_GETFB2, &view) && view.handles[0]);
        CHECK(view.width == W && view.height == H && view.pixel_format == formats[i] &&
              view.pitches[0] == pitch && view.offsets[0] == 2 &&
              view.flags == DRM_MODE_FB_MODIFIERS && view.modifier[0] == DRM_FORMAT_MOD_LINEAR);
        release.handle = view.handles[0];
        CHECK(!request(fd, DRM_IOCTL_GEM_CLOSE, &release));
        if (i % 2) {
            struct drm_mode_closefb close_fb = {.fb_id = ids[i]};
            CHECK(!request(fd, DRM_IOCTL_MODE_CLOSEFB, &close_fb));
        } else {
            CHECK(!request(fd, DRM_IOCTL_MODE_RMFB, &ids[i]));
        }
        view = (struct drm_mode_fb_cmd2){.fb_id = ids[i]};
        CHECK(request(fd, DRM_IOCTL_MODE_GETFB2, &view) == -1 && errno == ENOENT);
    }
    printf("PASS dumb views bpp=%u formats=%zu offset=2 siblings=1\n", bpp, count);
    return 0;
}

static int consume(int fd, int sock, unsigned bpp, uint32_t format)
{
    struct storage data = {0};
    int dma = transfer_fd(sock, &data, sizeof(data), -1);
    CHECK(dma >= 0 && data.bpp == bpp && data.pitch >= (W + 3) * (bpp / 8));
    CHECK(data.size >= (uint64_t)data.pitch * H);
    // Knowing the other DRM file's offset must not grant access.
    CHECK(mmap(NULL, data.size, PROT_READ, MAP_SHARED, fd, data.offset) == MAP_FAILED && errno == EACCES);
    struct drm_prime_handle first = {.fd = dma}, again = {.fd = dma};
    CHECK(!request(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &first) && first.handle);
    CHECK(!request(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &again) && again.handle == first.handle);
    CHECK(!close(dma));
    struct drm_mode_fb_cmd2 fb = {.width = W, .height = H, .pixel_format = format,
        .handles = {first.handle}, .pitches = {data.pitch}, .offsets = {1},
        .flags = DRM_MODE_FB_MODIFIERS, .modifier = {DRM_FORMAT_MOD_LINEAR}};
    CHECK(!request(fd, DRM_IOCTL_MODE_ADDFB2, &fb) && fb.fb_id);
    CHECK(!sibling_views(fd, first.handle, data.pitch, bpp));
    CHECK(mmap(NULL, data.size, PROT_READ, MAP_SHARED, fd, data.offset) == MAP_FAILED && errno == EACCES);
    // No mappings, DMA-BUF descriptors or handles remain. Recover through the FB alone.
    struct drm_mode_fb_cmd2 info = {.fb_id = fb.fb_id};
    CHECK(!request(fd, DRM_IOCTL_MODE_GETFB2, &info) && info.handles[0]);
    CHECK(info.width == W && info.height == H && info.pixel_format == format &&
          info.pitches[0] == data.pitch && info.offsets[0] == 1 &&
          (info.flags & DRM_MODE_FB_MODIFIERS) && info.modifier[0] == DRM_FORMAT_MOD_LINEAR);
    CHECK(!request(fd, DRM_IOCTL_MODE_RMFB, &fb.fb_id));
    struct drm_mode_map_dumb map = {.handle = info.handles[0]};
    CHECK(!request(fd, DRM_IOCTL_MODE_MAP_DUMB, &map) && map.offset == data.offset);
    uint8_t *bytes = mmap(NULL, data.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(bytes != MAP_FAILED);
    struct drm_gem_close drop = {.handle = info.handles[0]};
    CHECK(!request(fd, DRM_IOCTL_GEM_CLOSE, &drop));
    for (size_t i = 0; i < data.size; ++i)
        CHECK(bytes[i] == (uint8_t)(i * 37 + bpp));
    CHECK(!munmap(bytes, data.size));
    printf("PASS dumb PRIME bpp=%u after_exit=1 isolated=1 fb_only=1\n", bpp);
    return 0;
}

static int cross_process(const char *path)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        close(pair[0]);
        int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        _exit(fd < 0 || produce(fd, pair[1], 8) || produce(fd, pair[1], 16) ||
              produce(fd, pair[1], 24) || produce(fd, pair[1], 32) || produce(fd, pair[1], 64));
    }
    close(pair[1]);
    CHECK(producer_exited(pid));
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0);
    CHECK(!consume(fd, pair[0], 8, DRM_FORMAT_RGB332));
    CHECK(!consume(fd, pair[0], 16, DRM_FORMAT_RGB565));
    CHECK(!consume(fd, pair[0], 24, DRM_FORMAT_RGB888));
    CHECK(!consume(fd, pair[0], 32, DRM_FORMAT_XRGB8888));
    CHECK(!consume(fd, pair[0], 64, DRM_FORMAT_XRGB16161616));
    CHECK(!close(fd) && !close(pair[0]));
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s /dev/dri/cardN\n", argv[0]);
        return 2;
    }
    int fd = open(argv[1], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0);
    struct drm_get_cap cap = {.capability = DRM_CAP_DUMB_BUFFER};
    CHECK(request(fd, DRM_IOCTL_GET_CAP, &cap) == 0 && cap.value);
    struct drm_mode_create_dumb bad = {.width = UINT32_MAX, .height = 32, .bpp = 32};
    CHECK(request(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bad) == -1 && errno == EINVAL);
    if (probe(fd, 32, 32) || probe(fd, 257, 129) || probe(fd, 1920, 1080))
        return 1;
    puts("PASS GETFB GETFB2 RMFB CLOSEFB lifetime");
    CHECK(!legacy_formats(fd));
    CHECK(close(fd) == 0);
    return cross_process(argv[1]);
}
