// SPDX-License-Identifier: MIT
// Run the probe's implicit ADDFB2 lifecycle without a graphics device.
#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <drm_fourcc.h>

enum fault { OK, FIRST_ADD, FIRST_GET, REDACTED, ALIAS, WRONG_PITCH,
             WRONG_LAYOUT, SECOND_ADD, SECOND_GET, LOST_LAYOUT };
static enum fault fault;
static uint32_t live_fb, live_handle, adds, reads;
static uint64_t modifier;

static int control(int fd, unsigned long op, void *data)
{
    assert(fd == 9);
    struct drm_mode_fb_cmd2 *q = data;
    const uint32_t pitch = modifier ? 1028 : 1280;
    if (op == DRM_IOCTL_MODE_ADDFB2) {
        assert(!live_fb && !q->fb_id && q->width == 257 && q->height == 129);
        assert(q->pixel_format == DRM_FORMAT_XRGB8888 && !q->offsets[0]);
        if (!adds++) {
            assert(!q->flags && !q->modifier[0] && q->handles[0] == 5 && q->pitches[0] == 1280);
            if (fault == FIRST_ADD) return -1;
        } else {
            assert(adds == 2 && q->flags == DRM_MODE_FB_MODIFIERS && q->modifier[0] == modifier);
            assert(live_handle == 6 && q->handles[0] == live_handle && q->pitches[0] == pitch);
            if (fault == SECOND_ADD) return -1;
        }
        q->fb_id = live_fb = 100 + adds;
    } else if (op == DRM_IOCTL_MODE_GETFB2) {
        assert(!live_handle && live_fb && q->fb_id == live_fb);
        ++reads;
        if ((reads == 1 && fault == FIRST_GET) || (reads == 2 && fault == SECOND_GET)) return -1;
        q->width = 257;
        q->height = 129;
        q->pixel_format = DRM_FORMAT_XRGB8888;
        q->flags = DRM_MODE_FB_MODIFIERS;
        q->pitches[0] = pitch + (fault == WRONG_PITCH ? 4 : 0);
        q->modifier[0] = fault == WRONG_LAYOUT || (reads == 2 && fault == LOST_LAYOUT)
                       ? DRM_FORMAT_MOD_INVALID : modifier;
        if (fault == ALIAS) q->handles[0] = 5;
        else if (fault != REDACTED) q->handles[0] = live_handle = 5 + reads;
    } else if (op == DRM_IOCTL_MODE_RMFB) {
        assert(live_fb && *(uint32_t *)data == live_fb);
        live_fb = 0;
    } else {
        assert(op == DRM_IOCTL_GEM_CLOSE && live_handle &&
               ((struct drm_gem_close *)data)->handle == live_handle);
        live_handle = 0;
    }
    return 0;
}

#define ioctl control
#define main gbm_probe_main
#include "../integration/graphics-kms/gbm-share.c"
#undef main
#undef ioctl

int main(void)
{
    for (int opaque = 0; opaque <= 1; opaque++) {
        modifier = opaque ? UINT64_C(0x7f57535800000001) : DRM_FORMAT_MOD_LINEAR;
        struct drm_mode_fb_cmd2 fb = {
            .width = 257, .height = 129, .pixel_format = DRM_FORMAT_XRGB8888,
            .flags = DRM_MODE_FB_MODIFIERS, .modifier = {modifier},
            .handles = {5}, .pitches = {1280},
        };
        for (fault = OK; fault <= LOST_LAYOUT; fault++) {
            adds = reads = 0;
            assert(replay_framebuffer(9, fb) == (fault != OK));
            assert(!live_handle && !live_fb);
            if (fault == OK) assert(adds == 2 && reads == 2);
        }
    }
    puts("PASS GBM implicit framebuffer replay and cleanup");
    return 0;
}
