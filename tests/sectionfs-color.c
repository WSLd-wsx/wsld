// SPDX-License-Identifier: MIT
/* Supply one simulated CRTC and run the prepared driver's atomic check. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct drm_color_lut { uint16_t red, green, blue, reserved; };
struct drm_property_blob { size_t length; void *data; };
#include "wsx-lut.h"

struct virtio_gpu_device { bool wsx_window; };
struct drm_device { struct virtio_gpu_device *dev_private; };
struct virtio_gpu_object { bool dumb, hw_res_handle; };
struct drm_framebuffer { struct virtio_gpu_object *obj[1]; };
struct drm_plane_state { struct drm_framebuffer *fb; };
struct drm_crtc_state { bool color_mgmt_changed; struct drm_property_blob *gamma_lut; };
struct drm_crtc { struct drm_plane_state *primary; };
struct drm_atomic_state {
    struct drm_crtc crtc;
    struct drm_crtc_state cs;
    bool attached, locked;
    int helper_error;
};
#define for_each_new_crtc_in_state(s,c,t,i) \
    for ((i) = 0, (c) = &(s)->crtc, (t) = &(s)->cs; (i) < 1; ++(i))
#define IS_ERR(p) ((intptr_t)(p) < 0)
#define PTR_ERR(p) ((intptr_t)(p))
#define gem_to_virtio_gpu_obj(p) (p)
static struct drm_plane_state *drm_atomic_get_plane_state(struct drm_atomic_state *s,
                                                          struct drm_plane_state *plane)
{
    if (s->locked) return (void *)(intptr_t)-EDEADLK;
    s->attached = true;
    return plane;
}
#define drm_atomic_get_new_plane_state(s,p) ((s)->attached ? (p) : NULL)
static int drm_atomic_helper_check(struct drm_device *dev, struct drm_atomic_state *s)
{
    if (dev->dev_private->wsx_window && s->cs.color_mgmt_changed) assert(s->attached);
    return s->helper_error;
}
/* DRIVER_CHECK */

int main(void)
{
    struct virtio_gpu_device gpu = {true};
    struct drm_device dev = {&gpu};
    struct virtio_gpu_object bo = {.dumb = true};
    struct drm_framebuffer fb = {{&bo}};
    struct drm_plane_state plane = {&fb};
    struct drm_color_lut colors[256] = {0};
    struct drm_property_blob lut = {sizeof(colors), colors};
    struct drm_atomic_state s = {.crtc = {&plane}, .cs = {true, &lut}};
    --lut.length;
    assert(wsx_atomic_check(&dev, &s) == -EINVAL && !s.attached);
    ++lut.length;
    s.locked = true;
    assert(wsx_atomic_check(&dev, &s) == -EDEADLK && !s.attached);
    s.locked = false;
    assert(!wsx_atomic_check(&dev, &s) && s.attached);
    s.cs.color_mgmt_changed = false;
    bo.hw_res_handle = true;
    assert(wsx_atomic_check(&dev, &s) == -EOPNOTSUPP);
    bo.dumb = bo.hw_res_handle = false;
    assert(wsx_atomic_check(&dev, &s) == -EOPNOTSUPP);
    s.helper_error = -ERANGE;
    assert(wsx_atomic_check(&dev, &s) == -ERANGE);
    s.helper_error = 0;
    plane.fb = NULL;
    assert(!wsx_atomic_check(&dev, &s));
    plane.fb = &fb;
    for (unsigned i = 0; i < 256; ++i)
        colors[i] = (struct drm_color_lut){i << 8, i * 257, i << 8, 0};
    assert(!wsx_atomic_check(&dev, &s));
    colors[255].green = 0;
    assert(wsx_atomic_check(&dev, &s) == -EOPNOTSUPP);
    s.cs.gamma_lut = NULL;
    assert(!wsx_atomic_check(&dev, &s));
    gpu.wsx_window = false;
    s.cs = (struct drm_crtc_state){true, &lut};
    s.attached = false;
    assert(!wsx_atomic_check(&dev, &s) && !s.attached);
}
