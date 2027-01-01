// SPDX-License-Identifier: MIT
// Exercise legacy ADDFB and both GETFB paths without opening a DRM device.
#define _GNU_SOURCE
#include <sys/ioctl.h>
#include <assert.h>
static int control(int, unsigned long, void *);
#define ioctl control
#define main probe_main
#include "../integration/graphics-kms/dumb.c"
#undef main
#undef ioctl

enum mode { MASTER, REDACTED, WRONG_FORMAT, WRONG_DEPTH, ALIASED, STALE };
static enum mode mode;
static unsigned handles, frames, finished;
static struct drm_mode_fb_cmd saved;

static int control(int fd, unsigned long op, void *arg)
{
    assert(fd == 9);
    if (op == DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *bo = arg;
        assert(!handles && !frames && bo->width == W && bo->height == H);
        bo->pitch = (W * bo->bpp / 8 + 63) & ~63u;
        bo->size = H * bo->pitch;
        bo->handle = handles = 1;
    } else if (op == DRM_IOCTL_MODE_ADDFB) {
        struct drm_mode_fb_cmd *fb = arg;
        assert(handles == 1 && !frames);
        if (fb->depth > fb->bpp || fb->pitch < W * fb->bpp / 8) {
            errno = EINVAL;
            return -1;
        }
        fb->fb_id = frames = 99;
        saved = *fb;
    } else if (op == DRM_IOCTL_MODE_DESTROY_DUMB) {
        assert(frames && handles == 1 && ((struct drm_mode_destroy_dumb *)arg)->handle == 1);
        handles = 0;
    } else if (op == DRM_IOCTL_MODE_GETFB) {
        struct drm_mode_fb_cmd *fb = arg;
        assert(!handles && frames && fb->fb_id == frames);
        *fb = saved;
        fb->handle = handles = mode == REDACTED ? 0 : 2;
        if (mode == WRONG_DEPTH) fb->depth++;
    } else if (op == DRM_IOCTL_MODE_GETFB2) {
        struct drm_mode_fb_cmd2 *fb = arg;
        assert(fb->fb_id == 99);
        if (!frames) {
            finished++;
            errno = ENOENT;
            return mode == STALE ? 0 : -1;
        }
        static const uint32_t formats[] = { DRM_FORMAT_C8, DRM_FORMAT_XRGB1555,
            DRM_FORMAT_RGB565, DRM_FORMAT_RGB888, DRM_FORMAT_XRGB8888,
            DRM_FORMAT_XRGB2101010, DRM_FORMAT_ARGB8888 };
        assert(finished < sizeof(formats) / sizeof(*formats));
        fb->width = W;
        fb->height = H;
        fb->pixel_format = mode == WRONG_FORMAT ? DRM_FORMAT_INVALID : formats[finished];
        fb->pitches[0] = saved.pitch;
        fb->handles[0] = mode == REDACTED ? 0 : mode == ALIASED ? 2 : 4;
        handles |= fb->handles[0];
    } else if (op == DRM_IOCTL_GEM_CLOSE) {
        unsigned id = ((struct drm_gem_close *)arg)->handle;
        assert(frames && (id == 2 || id == 4) && (handles & id));
        handles &= ~id;
    } else {
        assert(op == DRM_IOCTL_MODE_RMFB && !handles && frames && *(uint32_t *)arg == frames);
        frames = 0;
    }
    return 0;
}

int main(void)
{
    for (mode = MASTER; mode <= STALE; mode++) {
        handles = frames = finished = 0;
        if (mode <= REDACTED) {
            assert(!legacy_formats(9));
            assert(!handles && !frames && finished == 7);
        } else {
            assert(legacy_formats(9));
        }
    }
    return 0;
}
