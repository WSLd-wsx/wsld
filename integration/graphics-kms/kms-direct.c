// SPDX-License-Identifier: MIT
// Present exported device-local images on an isolated, inactive WSX primary.
#define _GNU_SOURCE
#include "kms-direct.h"
#include "pattern.h"
#include "../../kernel-modules/sectionfs/provider/wsx-cpu.h"
#include <drm_fourcc.h>
#include <errno.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <virtgpu_drm.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define REQUIRE(test) do { if (!(test)) { \
    fprintf(stderr, "FAIL direct KMS %s line %d errno=%d\n", #test, __LINE__, errno); \
    goto out; } } while (0)

static int flushes(int fd, uint32_t *counter)
{
    struct drm_virtgpu_getparam p = {.param = WSX_CPU_FLUSH_COUNT, .value = (uintptr_t)counter};
    return ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &p);
}

int direct_open(struct direct_display *d, const char *card, dev_t render)
{
    int rc = -1;
    struct stat st, a, b;
    char path[96];
    drmModeRes *resources = NULL;
    drmModeCrtc *crtc = NULL;
    drmModeConnector *connector = NULL;

    d->fd = open(card, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    REQUIRE(d->fd >= 0 && !fstat(d->fd, &st) && S_ISCHR(st.st_mode) &&
            major(st.st_rdev) == 226 && minor(st.st_rdev) < 64);
    snprintf(path, sizeof(path), "/sys/dev/char/226:%u/device", minor(st.st_rdev));
    REQUIRE(!stat(path, &a));
    snprintf(path, sizeof(path), "/sys/dev/char/226:%u/device", minor(render));
    REQUIRE(!stat(path, &b) && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
    REQUIRE(drmIsMaster(d->fd) == 1 && !flushes(d->fd, &d->uploads));
    resources = drmModeGetResources(d->fd);
    REQUIRE(resources && resources->count_crtcs == 1 && resources->count_connectors == 1);
    crtc = drmModeGetCrtc(d->fd, resources->crtcs[0]);
    REQUIRE(crtc && !crtc->mode_valid && !crtc->buffer_id);
    connector = drmModeGetConnector(d->fd, resources->connectors[0]);
    REQUIRE(connector && connector->connection == DRM_MODE_CONNECTED && connector->count_modes);
    d->crtc = crtc->crtc_id;
    d->connector = connector->connector_id;
    d->mode = connector->modes[0];
    for (int i = 0; i < connector->count_modes; ++i)
        if (connector->modes[i].type & DRM_MODE_TYPE_PREFERRED) d->mode = connector->modes[i];
    REQUIRE(d->mode.hdisplay && d->mode.vdisplay && d->mode.hdisplay <= 8192 && d->mode.vdisplay <= 8192);
    rc = 0;
out:
    if (connector) drmModeFreeConnector(connector);
    if (crtc) drmModeFreeCrtc(crtc);
    if (resources) drmModeFreeResources(resources);
    if (rc && d->fd >= 0) close(d->fd);
    return rc;
}

static uint32_t direct_format(unsigned phase, int rgb30)
{
    const uint32_t formats[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888};
    const uint32_t deep[] = {DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010,
                             DRM_FORMAT_ABGR2101010, DRM_FORMAT_ARGB2101010};
    return rgb30 ? deep[phase] : formats[phase];
}

int direct_import(struct direct_display *d, unsigned phase, int rgb30, int dma,
                  uint32_t pitch, uint64_t modifier, uint32_t *result)
{
    int rc = -1;
    uint32_t handles[4] = {0}, pitches[4] = {pitch}, offsets[4] = {0};
    uint64_t modifiers[4] = {modifier};
    uint32_t fb = 0, w = d->mode.hdisplay, h = d->mode.vdisplay;
    REQUIRE(phase < (rgb30 ? 4u : 3u) && modifier && pitch == w * 4);
    REQUIRE(!drmPrimeFDToHandle(d->fd, dma, handles) && handles[0]);
    uint32_t format = direct_format(phase, rgb30);
    if (phase >= 2) {
        REQUIRE(!drmModeAddFB2(d->fd, w, h, format, handles, pitches, offsets, &fb, 0));
    } else {
        REQUIRE(!drmModeAddFB2WithModifiers(d->fd, w, h, format, handles, pitches,
                                           offsets, modifiers, &fb, DRM_MODE_FB_MODIFIERS));
    }
    rc = 0;
out:
    if (handles[0] && drmCloseBufferHandle(d->fd, handles[0])) rc = -1;
    if (rc && fb) drmModeRmFB(d->fd, fb);
    if (!rc) *result = fb;
    return rc;
}

/* Replay the actual GETFB2 tuple. Between RMFB and PRIME import the
 * exported file is the only explicit userspace reference to the image. */
static int direct_recreate(int fd, uint32_t *fb, uint32_t w, uint32_t h,
                           uint32_t format, uint64_t modifier)
{
    struct drm_mode_fb_cmd2 q = {.fb_id = *fb};
    int dma = -1, rc = -1;
    if (ioctl(fd, DRM_IOCTL_MODE_GETFB2, &q)) return -1;
    REQUIRE(q.fb_id == *fb && q.width == w && q.height == h && q.pixel_format == format &&
            q.handles[0] && !q.handles[1] && !q.handles[2] && !q.handles[3] &&
            q.pitches[0] == w * 4 && !q.offsets[0] &&
            q.flags == DRM_MODE_FB_MODIFIERS && q.modifier[0] == modifier);
    REQUIRE(!drmPrimeHandleToFD(fd, q.handles[0], DRM_CLOEXEC | DRM_RDWR, &dma) && dma >= 0);
    int closed = drmCloseBufferHandle(fd, q.handles[0]);
    q.handles[0] = 0;
    REQUIRE(!closed && !drmModeRmFB(fd, *fb));
    *fb = q.fb_id = 0;
    REQUIRE(!drmPrimeFDToHandle(fd, dma, &q.handles[0]) && q.handles[0]);
    REQUIRE(!ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &q) && q.fb_id);
    *fb = q.fb_id;
    rc = 0;
out:
    /* GETFB2 can return the same handle for more than one plane. */
    for (unsigned i = 0; i < 4; ++i) {
        if (!q.handles[i]) continue;
        for (unsigned j = i + 1; j < 4; ++j)
            if (q.handles[j] == q.handles[i]) q.handles[j] = 0;
        if (drmCloseBufferHandle(fd, q.handles[i])) rc = -1;
    }
    if (dma >= 0 && close(dma)) rc = -1;
    return rc;
}

int direct_present(struct direct_display *d, unsigned phase, int rgb30, uint32_t fb,
                   uint64_t modifier, int after_exit, int late_import, unsigned dropped_import)
{
    const char *const names[] = {"XRGB8888", "XBGR8888", "ABGR8888"};
    const char *const deep_names[] = {"XRGB2101010", "XBGR2101010", "ABGR2101010", "ARGB2101010"};
    int rc = -1, active = 0;
    uint32_t after = 0, w = d->mode.hdisplay, h = d->mode.vdisplay;
    drmModeCrtc *crtc = NULL;
    REQUIRE(phase < (rgb30 ? 4u : 3u));
    REQUIRE(!drmModeSetCrtc(d->fd, d->crtc, fb, 0, 0, &d->connector, 1, &d->mode));
    active = 1;
    crtc = drmModeGetCrtc(d->fd, d->crtc);
    REQUIRE(crtc && crtc->mode_valid && crtc->buffer_id == fb);
    drmModeFreeCrtc(crtc);
    crtc = NULL;
    REQUIRE(!drmModeSetCrtc(d->fd, d->crtc, 0, 0, 0, NULL, 0, NULL));
    active = 0;
    REQUIRE(!direct_recreate(d->fd, &fb, w, h, direct_format(phase, rgb30), modifier));
    REQUIRE(!drmModeSetCrtc(d->fd, d->crtc, fb, 0, 0, &d->connector, 1, &d->mode));
    active = 1;
    crtc = drmModeGetCrtc(d->fd, d->crtc);
    REQUIRE(crtc && crtc->mode_valid && crtc->buffer_id == fb);
    REQUIRE(!hold_pattern(phase == 3 ? 6 : phase));
    REQUIRE(!flushes(d->fd, &after) && after == d->uploads);
    if (dropped_import) {
        printf("KMS direct pattern=%u format=%s layout=%s cpu_uploads=0 live_import=1 prime_recreate=1 dropped_import=%u size=%ux%u\n",
               phase, rgb30 ? deep_names[phase] : names[phase], phase >= 2 ? "implicit" : "explicit",
               dropped_import, w, h);
    } else {
        printf("KMS direct pattern=%u format=%s layout=%s cpu_uploads=0 fb_only=1 prime_recreate=1 %s%sfirst_free=%s size=%ux%u\n",
           phase, rgb30 ? deep_names[phase] : names[phase], phase >= 2 ? "implicit" : "explicit",
           after_exit ? "after_exit=1 " : "", late_import ? "late_import=1 " : "",
           phase >= 2 ? "memory" : "image", w, h);
    }
    rc = 0;
out:
    if (crtc) drmModeFreeCrtc(crtc);
    if (active && drmModeSetCrtc(d->fd, d->crtc, 0, 0, 0, NULL, 0, NULL)) rc = -1;
    if (fb && drmModeRmFB(d->fd, fb)) rc = -1;
    return rc;
}
