// SPDX-License-Identifier: MIT
// Exercise the real reconstruction helper with deterministic DRM failures.
#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

enum failure { NONE, QUERY, INVALID, LINEAR, PITCH, PLANES, EXPORT, REMOVE, IMPORT, ADD };
static enum failure fault;
static unsigned handles, exported, removed;
static const uint64_t token = UINT64_C(0x7f57535800000001);
static int control(int fd, unsigned long op, void *arg)
{
    struct drm_mode_fb_cmd2 *q = arg;
    assert(fd == 5);
    if (op == DRM_IOCTL_MODE_GETFB2) {
        assert(q->fb_id == 8);
        if (fault == QUERY) return -1;
        q->width = 257;
        q->height = 129;
        q->pixel_format = DRM_FORMAT_XBGR2101010;
        q->pitches[0] = fault == PITCH ? 1088 : 1028;
        q->flags = DRM_MODE_FB_MODIFIERS;
        q->modifier[0] = fault == INVALID ? DRM_FORMAT_MOD_INVALID : fault == LINEAR ? 0 : token;
        q->handles[0] = 1;
        handles = 1;
        if (fault == PLANES) {
            q->handles[1] = 1;
            q->handles[2] = 2;
            handles |= 2;
        }
        return 0;
    }
    assert(op == DRM_IOCTL_MODE_ADDFB2 && removed && exported && handles == 4);
    assert(!q->fb_id && q->handles[0] == 4 && q->modifier[0] == token);
    assert(q->flags == DRM_MODE_FB_MODIFIERS && q->pitches[0] == 1028);
    assert(q->width == 257 && q->height == 129 && q->pixel_format == DRM_FORMAT_XBGR2101010);
    if (fault == ADD) return -1;
    q->fb_id = 11;
    return 0;
}
static int export_fd(int fd, uint32_t h, uint32_t flags, int *dma)
{
    assert(fd == 5 && h == 1 && handles == 1 && !removed && !exported);
    assert(flags == (DRM_CLOEXEC | DRM_RDWR));
    if (fault == EXPORT) return -1;
    *dma = 6;
    exported = 1;
    return 0;
}
static int close_handle(int fd, uint32_t h)
{
    assert(fd == 5 && (handles & h));
    handles &= ~h;
    return 0;
}
static int remove_fb(int fd, uint32_t fb)
{
    assert(fd == 5 && fb == 8 && exported && !handles && !removed);
    if (fault == REMOVE) return -1;
    removed = 1;
    return 0;
}
static int import_fd(int fd, int dma, uint32_t *handle)
{
    assert(fd == 5 && dma == 6 && removed && exported && !handles);
    if (fault == IMPORT) return -1;
    *handle = handles = 4;
    return 0;
}
static int close_fd(int fd)
{
    assert(fd == 6 && exported && !handles);
    exported = 0;
    return 0;
}
#define ioctl control
#define drmPrimeHandleToFD export_fd
#define drmPrimeFDToHandle import_fd
#define drmCloseBufferHandle close_handle
#define drmModeRmFB remove_fb
#define close close_fd
#include "../integration/graphics-kms/kms-direct.c"

int main(void)
{
    for (fault = NONE; fault <= ADD; ++fault) {
        uint32_t fb = 8;
        removed = 0;
        int rc = direct_recreate(5, &fb, 257, 129, DRM_FORMAT_XBGR2101010, token);
        assert(!handles && !exported);
        assert((rc == 0) == (fault == NONE));
        assert(fb == (fault == NONE ? 11u : removed ? 0u : 8u));
    }
}
