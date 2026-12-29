// SPDX-License-Identifier: MIT
// Isolated, inactive WSX device only. Never request a master handover.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include "pattern.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <virtgpu_drm.h>
#include "../../kernel-modules/sectionfs/provider/wsx-cpu.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s line %d errno=%d\n", #expr, __LINE__, errno); \
    goto out; } } while (0)

static int count(int fd, uint32_t *value)
{
    struct drm_virtgpu_getparam param = {.param = WSX_CPU_FLUSH_COUNT, .value = (uintptr_t)value};
    return ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param);
}

static int wait_flip(int fd, unsigned serial, uint32_t crtc)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    struct drm_event_vblank event;
    if (poll(&p, 1, 5000) != 1 || p.revents != POLLIN ||
        read(fd, &event, sizeof(event)) != sizeof(event)) return -1;
    return event.base.type == DRM_EVENT_FLIP_COMPLETE && event.base.length == sizeof(event) &&
           event.user_data == serial && event.crtc_id == crtc ? 0 : -1;
}

int main(int argc, char **argv)
{
    int exercise = argc == 4 && !strcmp(argv[3], "--exercise");
    if ((!exercise && argc != 3) || strcmp(argv[1], "--isolated-inactive-card")) {
        fprintf(stderr, "Usage: %s --isolated-inactive-card /dev/dri/cardN [--exercise]\n", argv[0]);
        return 2;
    }
    int fd = open(argv[2], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    int rc = 1, active = 0;
    drmModeRes *res = NULL;
    drmModeConnector *conn = NULL;
    drmModeCrtc *crtc = NULL;
    struct drm_mode_create_dumb bo = {.bpp = 32};
    uint8_t *pixels = MAP_FAILED;
    uint32_t before, after, fb[2] = {0};
    CHECK(fd >= 0 && drmIsMaster(fd) == 1 && !count(fd, &before));
    res = drmModeGetResources(fd);
    CHECK(res && res->count_crtcs == 1 && res->count_connectors == 1);
    crtc = drmModeGetCrtc(fd, res->crtcs[0]);
    CHECK(crtc && !crtc->mode_valid && !crtc->buffer_id);
    conn = drmModeGetConnector(fd, res->connectors[0]);
    CHECK(conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0);
    drmModeModeInfo *mode = &conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++)
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) mode = &conn->modes[i];
    uint32_t width = mode->hdisplay, height = mode->vdisplay;
    CHECK(width && height && width <= 8192 && height <= 8192);
    bo.width = width + 16;
    bo.height = height * (exercise ? 2 : 1);
    CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo) == 0);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    CHECK(bo.pitch >= width * 4 + 16 && bo.size >= (uint64_t)bo.height * bo.pitch && bo.size <= UINT32_MAX);
    pixels = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    memset(pixels, 0x55, bo.size);
    uint32_t handles[4] = {bo.handle}, pitches[4] = {bo.pitch}, offsets[4] = {16};
    CHECK(!drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb[0], 0));
    if (exercise) {
        offsets[0] += height * bo.pitch;
        CHECK(!drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb[1], 0));
    }
    const unsigned frames = exercise ? 35 : 3;
    for (unsigned pass = 0; pass < frames; pass++) {
        unsigned slot = pass > 2 ? pass % 2 : 0;
        unsigned phase = pass == 0 ? 0 : pass == 2 ? 1 : pass == frames - 1 ? 2 : 6 + pass % 3;
        for (uint32_t y = 0; y < height; y++) {
            uint32_t *line = (void *)(pixels + 16 + (size_t)(slot * height + y) * bo.pitch);
            for (uint32_t x = 0; x < width; x++)
                line[x] = pattern(phase, x, y, width, height);
        }
        if (!pass) {
            CHECK(!drmModeSetCrtc(fd, crtc->crtc_id, fb[0], 0, 0, &conn->connector_id, 1, mode));
            active = 1;
        } else if (pass <= 2) {
            drmModeClip clip = {.x2 = width, .y2 = height};
            CHECK(!drmModeDirtyFB(fd, fb[0], &clip, 1));
        } else {
            CHECK(!drmModePageFlip(fd, crtc->crtc_id, fb[slot], DRM_MODE_PAGE_FLIP_EVENT,
                                   (void *)(uintptr_t)pass));
            CHECK(!wait_flip(fd, pass, crtc->crtc_id));
        }
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        if (exercise && phase <= 2) {
            printf("KMS pattern=%u frame=%u size=%ux%u\n", phase, pass, width, height);
            fflush(stdout);
            CHECK(!hold_pattern(phase));
        }
    }
    rc = 0;
out:
    if (active && drmModeSetCrtc(fd, crtc->crtc_id, 0, 0, 0, NULL, 0, NULL)) rc = 1;
    for (int i = 0; i < 2; i++) if (fb[i] && drmModeRmFB(fd, fb[i])) rc = 1;
    if (pixels != MAP_FAILED && munmap(pixels, bo.size)) rc = 1;
    if (bo.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = bo.handle};
        if (ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy)) rc = 1;
    }
    if (conn) drmModeFreeConnector(conn);
    if (crtc) drmModeFreeCrtc(crtc);
    if (res) drmModeFreeResources(res);
    if (fd >= 0 && close(fd)) rc = 1;
    if (!rc) printf("PASS CPU modeset, 2 DIRTYFB, %u page flips with exclusive FLUSH acknowledgements\n",
                    exercise ? 32u : 0u);
    return rc;
}
