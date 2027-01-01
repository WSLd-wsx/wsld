// SPDX-License-Identifier: MIT
/* Exercise the provider's actual copy routine with a bounded simulated GEM. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#define DRM_FORMAT_XRGB1555 1
#define DRM_FORMAT_RGB565 2
#define DRM_FORMAT_RGB888 3
#define DRM_FORMAT_BGR888 5
#define DRM_FORMAT_XBGR8888 6
#define DRM_FORMAT_ABGR8888 7
#define DRM_FORMAT_XRGB8888 4
#define DRM_FORMAT_XRGB2101010 8
#define DRM_FORMAT_ARGB2101010 9
#define DRM_FORMAT_XBGR2101010 10
#define DRM_FORMAT_ABGR2101010 11
#define DRM_FORMAT_RGB332 12
#define DRM_FORMAT_BGR233 13
#define DRM_FORMAT_BGR565 14
#define DRM_FORMAT_XBGR1555 15
#define DRM_FORMAT_ARGB1555 16
#define DRM_FORMAT_ABGR1555 17
#define DRM_FORMAT_XRGB4444 18
#define DRM_FORMAT_XBGR4444 19
#define DRM_FORMAT_ARGB4444 20
#define DRM_FORMAT_ABGR4444 21
#define DRM_FORMAT_C8 22
#define DRM_FORMAT_XRGB16161616 23
#define DRM_FORMAT_ARGB16161616 24
#define DRM_FORMAT_XBGR16161616 25
#define DRM_FORMAT_ABGR16161616 26
#define DRM_FORMAT_RGBX8888 27
#define DRM_FORMAT_RGBA8888 28
#define DRM_FORMAT_BGRX8888 29
#define DRM_FORMAT_BGRA8888 30
#define DRM_FORMAT_RGBX4444 31
#define DRM_FORMAT_RGBA4444 32
#define DRM_FORMAT_BGRX4444 33
#define DRM_FORMAT_BGRA4444 34
#define DRM_FORMAT_RGBX5551 35
#define DRM_FORMAT_RGBA5551 36
#define DRM_FORMAT_BGRX5551 37
#define DRM_FORMAT_BGRA5551 38
#include "wsx-packed.h"
#include "pattern.h"

typedef uint32_t u32;
typedef uint64_t u64;
typedef uint8_t u8;
#define __user
#define u64_to_user_ptr(p) ((void *)(uintptr_t)(p))
#define access_ok(p, n) ((p) && (n))
#define GFP_KERNEL 0

struct drm_gem_object { size_t size; u8 *memory; struct drm_device *dev; struct { unsigned usage; } wsx_contract; };
struct drm_format_info { u32 format; };
struct drm_framebuffer {
    struct drm_gem_object *obj[1];
    u32 width, height, offsets[1], pitches[1];
    struct drm_format_info *format;
};
#include "wsx-cpu.h"
struct iosys_map { void *vaddr; int is_iomem; };

static int maps, buffers, iomem, low_memory, writes, fail_write;
static int drm_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    ++maps;
    map->vaddr = obj->memory;
    map->is_iomem = iomem;
    return 0;
}

static void drm_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
    assert(map->vaddr == obj->memory && --maps >= 0);
}

static void *kvmalloc(size_t size, int flags)
{
    assert(flags == GFP_KERNEL);
    if (low_memory) return NULL;
    ++buffers;
    return malloc(size);
}

static void kvfree(void *p)
{
    if (p) --buffers;
    free(p);
}

static void (*during_copy)(void);
static size_t copy_to_user(void *dst, const void *src, size_t n)
{
    if (during_copy) during_copy();
    if (++writes == fail_write) return n;
    memcpy(dst, src, n);
    return 0;
}

struct kref { unsigned count; };
struct dma_fence { int status, refs; };
struct drm_plane_state { struct drm_framebuffer *fb; struct dma_fence *fence; u32 src_x, src_y, src_w, src_h; struct drm_crtc_state *state; void *crtc; };
struct drm_file { bool render; };
struct mutex { int held; };
typedef int wait_queue_head_t;
/* PROVIDER_STATES */
struct virtio_gpu_device { struct wsx_cpu_queue cpu; bool wsx_window; };
struct drm_device { struct virtio_gpu_device *dev_private; };
#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define to_virtio_gpu_plane_state(p) container_of(p, struct virtio_gpu_plane_state, base)
#define mutex_lock(p) assert(!(p)->held++)
#define mutex_unlock(p) assert(!--(p)->held)
#define lockdep_assert_held(p) assert((p)->held == 1)
#define READ_ONCE(p) (p)
#define WRITE_ONCE(p, value) ((p) = (value))
#define wake_up_all(p) ((void)(p))
#define wait_event_timeout(wait, condition, time) ((condition) || (step_worker() && (condition)))
#define wait_event_interruptible_timeout(wait, condition, time) ((condition) ? 1 : 0)
#define kref_init(r) ((r)->count = 1)
#define kref_get(r) assert((r)->count++ > 0)
#define kref_put(r, cb) do { if (!--(r)->count) cb(r); } while (0)
#define kzalloc(size, flags) calloc(1, size)
#define kfree free
#define HZ 100
#define U64_MAX UINT64_MAX
#define iosys_map_memcpy_from(dst, m, off, size) memcpy(dst, (const u8 *)(m)->vaddr + (off), size)
static int framebuffer_refs, image_refs, waited_fences;
static void drm_framebuffer_get(struct drm_framebuffer *fb) { assert(fb); framebuffer_refs++; }
static void drm_framebuffer_put(struct drm_framebuffer *fb) { assert(fb && --framebuffer_refs >= 0); }
static void drm_gem_object_put(struct drm_gem_object *image) { if (image) assert(--image_refs >= 0); }
static struct dma_fence *dma_fence_get(struct dma_fence *f)
{
    if (f) ++f->refs;
    return f;
}
static void dma_fence_put(struct dma_fence *f) { if (f) assert(--f->refs >= 0); }
static int dma_fence_get_status(struct dma_fence *f) { return f->status; }
static long dma_fence_wait_timeout(struct dma_fence *f, bool interruptible, int timeout)
{
    assert(interruptible && timeout > 0);
    ++waited_fences;
    return !!f->status;
}

static struct virtio_gpu_device device = {.wsx_window = true};
static struct drm_device drm = {&device};
static bool authorized, imported;
#define capable(cap) authorized
#define drm_is_render_client(file) ((file)->render)
#define wsx_opaque_modifier_negotiated(gpu) ((gpu)->wsx_window)
#define drm_gem_is_imported(obj) imported
#define gem_to_virtio_gpu_obj(obj) (obj)
static struct drm_gem_object uploaded;
static int step_worker(void);
int wsx_cpu_upload(struct virtio_gpu_device *, struct virtio_gpu_plane_state *);
void wsx_cpu_end(struct virtio_gpu_device *, struct virtio_gpu_plane_state *, int);

struct drm_color_lut { uint16_t red, green, blue, reserved; };
struct drm_property_blob { size_t length; void *data; int refs; };
struct drm_crtc_state { struct drm_property_blob *gamma_lut; };
static struct drm_property_blob *drm_property_blob_get(struct drm_property_blob *blob)
{
    ++blob->refs;
    return blob;
}
static void drm_property_blob_put(struct drm_property_blob *blob) { assert(--blob->refs >= 0); }
static const struct drm_crtc_state *drm_atomic_get_new_crtc_state(struct drm_crtc_state *state, void *crtc)
{
    assert(crtc);
    return state;
}
#include "wsx-lut.h"
static struct drm_gem_object *drm_gem_object_lookup(struct drm_file *file, u32 handle)
{
    assert(!device.cpu.lock.held && file == device.cpu.owner);
    if (handle != 17) return NULL;
    ++image_refs;
    return &uploaded;
}

static int wsx_opaque_describe_gem(struct drm_device *dev, struct drm_gem_object *image,
                                   u32 width, u32 height, u32 format, void *layout)
{
    assert(!device.cpu.lock.held && dev == &drm && image == &uploaded && image_refs == 1);
    assert(width == 64 && height == 64 && format == 44 && !layout);
    return 0;
}
/* PROVIDER_COPY */

static struct drm_wsx_cpu request;
static int worker_op(struct drm_file *file, u32 op)
{
    request.op = op;
    int rc = wsx_cpu_ioctl(&drm, &request, file);
    assert(!device.cpu.lock.held);
    return rc;
}

/* Interleave cancellation with the first user fault while COPY holds a
 * source reference and has dropped the queue lock. */
static void cancel_copy(void)
{
    struct wsx_cpu_queue *q = &device.cpu;
    during_copy = NULL;
    assert(!q->lock.held && q->source->refs.count == 2);
    struct drm_wsx_cpu cancel = {.version = 1, .serial = q->serial, .op = WSX_CPU_FAIL};
    assert(!wsx_cpu_ioctl(&drm, &cancel, q->owner));
    assert(q->phase == WSX_FRAME_FAILED);
}

static void retire_frame(struct drm_file *file)
{
    --request.serial;
    assert(worker_op(file, WSX_CPU_RETIRE) == -ESTALE);
    assert(device.cpu.phase == WSX_FRAME_RETIRED);
    ++request.serial;
    assert(!worker_op(file, WSX_CPU_RETIRE));
    assert(device.cpu.phase == WSX_FRAME_IDLE);
    assert(worker_op(file, WSX_CPU_RETIRE) == -EAGAIN);
}


static struct wsx_cpu_source *copy_in_progress;
static int simulate_timeout;
static int step_worker(void)
{
    struct wsx_cpu_queue *q = &device.cpu;
    assert(!q->lock.held && q->source && q->phase == WSX_FRAME_REQUEST);
    assert(!wsx_source_ready(q->source));
    if (simulate_timeout) {
        copy_in_progress = q->source;
        kref_get(&copy_in_progress->refs);
        return 0;
    }
    struct drm_file *file = q->owner;
    u8 output[64*64*4];
    memset(output, 0xaa, sizeof(output));
    assert(!worker_op(file, WSX_CPU_WAIT));
    assert(request.width == 64 && request.height == 64 && request.format == DRM_FORMAT_XRGB8888);
    assert(request.size == sizeof(output) && request.serial == q->serial);
    request.pixels = (uintptr_t)output;
    --request.serial;
    assert(worker_op(file, WSX_CPU_COPY) == -ESTALE);
    ++request.serial;
    assert(worker_op(file, WSX_CPU_PUBLISH) == -ESTALE);
    if (during_copy) {
        assert(worker_op(file, WSX_CPU_COPY) == -ESTALE);
        assert(!during_copy && q->phase == WSX_FRAME_FAILED && q->source->refs.count == 1);
        assert(worker_op(file, WSX_CPU_PUBLISH) == -ESTALE && !image_refs);
        return 1;
    }
    if (fail_write) {
        assert(worker_op(file, WSX_CPU_COPY) == -EFAULT);
        assert(q->phase == WSX_FRAME_REQUEST && !image_refs);
        assert(!worker_op(file, WSX_CPU_FAIL));
        return 1;
    }
    assert(!worker_op(file, WSX_CPU_COPY));
    assert(!memcmp(output, q->source->map.vaddr, sizeof(output)));
    assert(worker_op(file, WSX_CPU_COPY) == -ESTALE);
    request.handle = 0;
    assert(worker_op(file, WSX_CPU_PUBLISH) == -EXDEV);
    request.handle = 17;
    uploaded.dev = &drm;
    imported = true;
    assert(worker_op(file, WSX_CPU_PUBLISH) == -EXDEV && !image_refs);
    imported = false;
    uploaded.wsx_contract.usage = 0;
    assert(worker_op(file, WSX_CPU_PUBLISH) == -EINVAL && !image_refs);
    uploaded.wsx_contract.usage = 0x10;
    assert(!worker_op(file, WSX_CPU_PUBLISH) && image_refs == 1);
    assert(worker_op(file, WSX_CPU_PUBLISH) == -ESTALE && image_refs == 1);
    assert(q->phase == WSX_FRAME_READY && q->image == &uploaded);
    return 1;
}

static int copy_frame(struct drm_framebuffer *fb, struct drm_wsx_cpu *req)
{
    struct virtio_gpu_plane_state s = {.base = {.fb = fb, .src_w = fb->width << 16, .src_h = fb->height << 16}};
    int rc = wsx_cpu_pin(&s);
    if (!rc) rc = wsx_cpu_copy(s.source, req);
    wsx_cpu_unpin(&s);
    return rc;
}

static void test_commit(void)
{
    struct drm_file file = {0};
    struct wsx_cpu_queue *q = &device.cpu;
    struct dma_fence input = {0};
    u8 pixels[64*64*4] = {0}, cursor[sizeof(pixels)] = {0};
    struct drm_gem_object gem = {.size = sizeof(pixels), .memory = pixels};
    struct drm_format_info format = {DRM_FORMAT_XRGB8888};
    struct drm_framebuffer fb = {{&gem}, 64, 64, {0}, {256}, &format};
    struct virtio_gpu_plane_state s = {.base = {&fb, &input, 0, 0, 64 << 16, 64 << 16, NULL, NULL}, .wsx_nonblock = true};
    struct virtio_gpu_plane_state other = {.base = {.fb = &fb, .src_w = 64 << 16, .src_h = 64 << 16}};
    struct drm_file other_file = {.render = true};
    request.version = 1;
    assert(worker_op(&file, WSX_CPU_REGISTER) == -EACCES);
    file.render = true;
    assert(worker_op(&file, WSX_CPU_REGISTER) == -EPERM);
    authorized = true;
    assert(!worker_op(&file, WSX_CPU_REGISTER));
    assert(worker_op(&other_file, WSX_CPU_REGISTER) == -EBUSY);
    assert(worker_op(&other_file, WSX_CPU_WAIT) == -EACCES);
    assert(worker_op(&file, WSX_CPU_WAIT) == -EAGAIN);
    pixels[0] = 0xab;
    pixels[sizeof(pixels)-1] = 0x7e;
    other.base.src_x = 1 << 16;
    assert(wsx_cpu_prepare(&device, &other.base) == -EINVAL);
    other.base.src_x = 0;
    other.base.src_y = 1 << 16;
    assert(wsx_cpu_prepare(&device, &other.base) == -EINVAL);
    other.base.src_y = 0;
    other.base.src_h = 0;
    assert(wsx_cpu_prepare(&device, &other.base) == -EINVAL);
    other.base.src_h = 64 << 16;
    assert(!maps && !framebuffer_refs && !q->source && !other.source);
    assert(!wsx_cpu_prepare(&device, &s.base));
    assert(!waited_fences && q->phase == WSX_FRAME_IDLE && q->source == s.source);
    assert(input.refs == 1 && !q->serial && maps == 1);
    assert(wsx_cpu_prepare(&device, &other.base) == -EBUSY && !other.source);
    other.wsx_nonblock = true;
    assert(wsx_cpu_prepare(&device, &other.base) == -EBUSY && !other.source);
    assert(wsx_cpu_upload(&device, &s) == -EAGAIN && !q->serial);
    s.base.fence = NULL; /* DRM has consumed its reference. */
    input.status = -EIO;
    assert(wsx_cpu_upload(&device, &s) == -EIO && !q->serial);
    wsx_cpu_end(&device, &s, 1);
    wsx_cpu_unpin(&s);
    assert(!maps && !q->source && !input.refs && !q->flush_count);
    input.status = 0;
    s.base.fence = &input;
    assert(!wsx_cpu_prepare(&device, &s.base));
    input.status = 1;
    assert(!wsx_cpu_upload(&device, &s) && q->phase == WSX_FRAME_ARMED);
    assert(s.cpu_image == &uploaded && q->serial == 1 && !q->source);
    wsx_cpu_end(&device, &s, 0);
    assert(!image_refs && q->phase == WSX_FRAME_RETIRED && q->flush_count == 1);
    assert(!wsx_cpu_prepare(&device, &other.base)); /* reserve before RETIRE */
    wsx_cpu_end(&device, &other, 1);
    wsx_cpu_unpin(&other);
    assert(!q->source && q->phase == WSX_FRAME_RETIRED);
    wsx_cpu_unpin(&s);
    assert(!maps && !input.refs && !framebuffer_refs);
    retire_frame(&file);
    s.wsx_nonblock = false;
    input.status = 0;
    assert(wsx_cpu_prepare(&device, &s.base) == -ETIMEDOUT && waited_fences == 1);
    input.status = 1;
    assert(!wsx_cpu_prepare(&device, &s.base) && q->phase == WSX_FRAME_ARMED);
    wsx_cpu_end(&device, &s, 1);
    wsx_cpu_unpin(&s);
    assert(q->flush_count == 1 && q->phase == WSX_FRAME_RETIRED && !image_refs);
    retire_frame(&file);
    writes = 0;
    fail_write = 2;
    assert(wsx_cpu_prepare(&device, &s.base) == -EIO);
    assert(writes == 2 && q->phase == WSX_FRAME_IDLE && !q->source && !q->image);
    assert(!image_refs && !framebuffer_refs && !maps && !input.refs);
    fail_write = 0;
    during_copy = cancel_copy;
    assert(wsx_cpu_prepare(&device, &s.base) == -EIO);
    assert(!during_copy && q->phase == WSX_FRAME_IDLE && !q->source && !q->image);
    assert(!image_refs && !framebuffer_refs && !maps && !input.refs);
    assert(!wsx_cpu_prepare(&device, &s.base));
    wsx_cpu_end(&device, &s, 0);
    wsx_cpu_unpin(&s);
    retire_frame(&file);
    assert(q->flush_count == 2);
    simulate_timeout = 1;
    assert(wsx_cpu_prepare(&device, &s.base) == -ETIMEDOUT);
    assert(!s.source && !q->source && maps == 1 && framebuffer_refs == 1);
    kref_put(&copy_in_progress->refs, wsx_source_free);
    assert(!maps && !framebuffer_refs && !input.refs);
    s.wsx_nonblock = true;
    input.status = 0;
    s.cursor_pixels = cursor;
    assert(!wsx_cpu_pin(&s));
    assert(wsx_cursor_copy(&s) == -EAGAIN);
    pixels[sizeof(pixels)-1] = 37;
    input.status = 1;
    assert(!wsx_cursor_copy(&s) && !memcmp(cursor, pixels, sizeof(pixels)));
    wsx_cpu_unpin(&s);
    s.cursor_pixels = NULL;
    assert(!wsx_cpu_prepare(&device, &s.base));
    wsx_cpu_close(&device, &file);
    assert(!q->owner && q->phase == WSX_FRAME_LOST);
    assert(wsx_cpu_upload(&device, &s) == -ENODEV);
    wsx_cpu_end(&device, &s, 1);
    wsx_cpu_unpin(&s);
    assert(!q->source && !maps && !input.refs && !framebuffer_refs && !image_refs);
}


static void test_indexed_views(unsigned w, unsigned h)
{
    const unsigned pitch = w + 7;
    u8 *pixels = malloc(2 * pitch * h);
    uint32_t *out = malloc(w * h * sizeof(*out));
    assert(pixels && out);
    memset(pixels, 0xba, 2 * pitch * h);
    fill_index_views(pixels, pitch, w, h);
    struct drm_color_lut colors[256] = {0};
    struct drm_property_blob lut = {sizeof(colors), colors, 0};
    struct drm_crtc_state cs = {&lut};
    struct drm_gem_object gem = {.size = 2 * pitch * h, .memory = pixels};
    struct drm_format_info format = {DRM_FORMAT_C8};
    struct drm_framebuffer fb = {{&gem}, w, h, {0}, {pitch}, &format};
    struct virtio_gpu_plane_state s = {.base = {.fb = &fb, .src_w = w << 16, .src_h = h << 16,
                                                .state = &cs, .crtc = &cs}};
    struct drm_wsx_cpu req = {.pixels = (uintptr_t)out, .size = w * h * sizeof(*out)};
    for (unsigned pass = 0; pass < 4; ++pass) {
        if (pass < 2) {
            for (unsigned i = 0; i < 9; ++i) {
                uint32_t c = pattern(pass, i % 3, i / 3, 3, 3);
                colors[i].red = ((c >> 16) & 255) * 257;
                colors[i].green = ((c >> 8) & 255) * 257;
                colors[i].blue = (c & 255) * 257;
            }
        } else if (pass == 2) {
            fb.offsets[0] = pitch * h;
        } else {
            repair_index_view(pixels, pitch, w, h);
        }
        assert(!wsx_cpu_pin(&s) && !wsx_cpu_copy(s.source, &req));
        wsx_cpu_unpin(&s);
        assert(!maps && !buffers && !lut.refs && !framebuffer_refs);
        for (unsigned y = 0; y < h; ++y) {
            for (unsigned x = 0; x < w; ++x) {
                unsigned phase = pass < 2 ? pass : 2;
                if (pass == 2 && 3 * x < w && 3 * y < h) phase = 1;
                assert(out[y * w + x] == pattern(phase, x, y, w, h));
            }
        }
    }
    for (unsigned y = 0; y < 2 * h; ++y)
        for (unsigned x = w; x < pitch; ++x)
            assert(pixels[y * pitch + x] == 0xba);
    free(out);
    free(pixels);
}

static void test_palette(void)
{
    struct drm_color_lut colors[256];
    struct drm_property_blob lut = {sizeof(colors), colors, 0};
    struct drm_crtc_state cs = {&lut};
    u8 pixels[] = {99, 0, 1, 99, 99, 128, 255}, out[16];
    struct drm_gem_object gem = {.size = sizeof(pixels), .memory = pixels};
    struct drm_format_info format = {DRM_FORMAT_C8};
    struct drm_framebuffer fb = {{&gem}, 2, 2, {1}, {4}, &format};
    struct virtio_gpu_plane_state s = {.base = {.fb = &fb, .src_w = 2 << 16, .src_h = 2 << 16,
                                                .state = &cs, .crtc = &cs}};
    struct drm_wsx_cpu req = {.pixels = (uintptr_t)out, .size = sizeof(out)};
    --lut.length;
    assert(wsx_cpu_pin(&s) == -EINVAL && !s.source && !maps && !framebuffer_refs && !lut.refs);
    ++lut.length;
    for (int i = 0; i < 256; ++i)
        colors[i] = (struct drm_color_lut){i << 8, i * 257, i << 8, 0};
    assert(!wsx_cpu_pin(&s) && !lut.refs && !wsx_cpu_copy(s.source, &req));
    const u8 gray[] = {0,0,0,255, 1,1,1,255, 128,128,128,255, 255,255,255,255};
    assert(!memcmp(gray, out, sizeof(out)));
    wsx_cpu_unpin(&s);
    for (int i = 0; i < 256; ++i)
        colors[i] = (struct drm_color_lut){(255-i) << 8, (i ^ 32) << 8, i << 8, 0};
    assert(!wsx_cpu_pin(&s) && lut.refs == 1);
    struct wsx_cpu_source *src = s.source;
    kref_get(&src->refs);
    cs.gamma_lut = NULL;
    wsx_cpu_unpin(&s);
    assert(lut.refs == 1 && !wsx_cpu_copy(src, &req));
    const u8 expected[] = {0,32,255,255, 1,33,254,255, 128,160,127,255, 255,223,0,255};
    assert(!memcmp(expected, out, sizeof(out)));
    kref_put(&src->refs, wsx_source_free);
    assert(!lut.refs && !copy_frame(&fb, &req) && !memcmp(gray, out, sizeof(out)));
    format.format = DRM_FORMAT_XRGB8888;
    cs.gamma_lut = &lut;
    fb.width = fb.height = 1;
    s.base.src_w = s.base.src_h = 1 << 16;
    req.size = 4;
    assert(!wsx_cpu_pin(&s) && !wsx_cpu_copy(s.source, &req));
    assert(out[0] == 0 && out[1] == 33 && out[2] == 156 && out[3] == 255);
    wsx_cpu_unpin(&s);
    assert(!maps && !buffers && !framebuffer_refs && !lut.refs);
}

int main(void)
{
    test_indexed_views(3, 3);
    test_indexed_views(257, 127);
    test_indexed_views(1366, 768);
    test_palette();
    test_commit();
    for (u32 f = 1; f <= DRM_FORMAT_BGRA5551; ++f) {
        if (f == DRM_FORMAT_C8) continue;
        unsigned cpp = f == 4 ? 4 : wsx_packed_cpp(f);
        const unsigned row = 3 * cpp, pitch = row + 5, size = 3 + pitch * 2 + row;
        u8 src[96], out[38];
        struct drm_format_info format = {f};
        struct drm_gem_object gem = {.size = size, .memory = src};
        struct drm_framebuffer fb = {{&gem}, 3, 3, {3}, {pitch}, &format};
        struct drm_wsx_cpu req = {.pixels = (uintptr_t)(out + 1), .size = 36};
        memset(src, 0x7b, sizeof(src));
        memset(out, 0xab, sizeof(out));
        for (unsigned y = 0; y < 3; ++y) {
            u8 *p = src + 3 + y * pitch;
            memset(p, 0, row);
            if (cpp == 8) {
                unsigned blue = y * cpp + (f >= DRM_FORMAT_XBGR16161616 ? 4 : 0);
                p[blue] = p[blue + 1] = 0xff;
            } else if (f >= DRM_FORMAT_RGBX4444) {
                const unsigned blue[] = {0xff, 0xff, 0xf00f, 0xf00f, 63, 63, 0xf801, 0xf801};
                unsigned sample = blue[f - DRM_FORMAT_RGBX4444];
                p[y * cpp] = sample;
                p[y * cpp + 1] = sample >> 8;
            } else if (f >= DRM_FORMAT_RGBX8888) {
                p[y * cpp] = 0x5a;
                p[y * cpp + (f >= DRM_FORMAT_BGRX8888 ? 3 : 1)] = 255;
            } else if (f >= DRM_FORMAT_RGB332) {
                /* Encode full blue with every other channel clear. */
                const unsigned blue[] = {3, 0xc0, 0xf800, 0x7c00, 31, 0x7c00, 15, 0xf00, 15, 0xf00};
                unsigned sample = blue[f - DRM_FORMAT_RGB332];
                p[y * cpp] = sample;
                if (cpp == 2) p[y * cpp + 1] = sample >> 8;
            } else if (f >= DRM_FORMAT_XBGR2101010) {
                p[y * cpp + 2] = 0xf0;
                p[y * cpp + 3] = 0x3f;
            } else if (f >= DRM_FORMAT_XRGB2101010) {
                p[y * cpp] = 0xff;
                p[y * cpp + 1] = 3;
            } else {
                p[y * cpp + (f >= 5 ? 2 : 0)] = cpp == 2 ? 31 : 255;
            }
        }
        writes = 0;
        assert(!copy_frame(&fb, &req) && writes == 3 && !maps && !buffers);
        assert(out[0] == 0xab && out[37] == 0xab);
        for (int i = 0; i < 9; ++i) {
            const u8 *pixel = out + 1 + 4*i;
            assert(pixel[0] == (i % 4 ? 0 : 255) && !pixel[1] && !pixel[2]);
            assert(pixel[3] == (f == DRM_FORMAT_XRGB8888 ? 0 : 255));
        }
        /* Capture the bottom-right 2x2 viewport. Later plane mutations
         * must not affect the pinned source or allow a full-size copy. */
        struct virtio_gpu_plane_state pan = {.base = {&fb, NULL, 1 << 16, 1 << 16, 2 << 16, 2 << 16, NULL, NULL}};
        u8 crop[18] = {0};
        struct drm_wsx_cpu small = {.pixels = (uintptr_t)(crop + 1), .size = 16};
        assert(!wsx_cpu_pin(&pan));
        pan.base.src_x = pan.base.src_y = 0;
        writes = 0;
        assert(wsx_cpu_copy(pan.source, &req) == -EINVAL && !writes);
        assert(!wsx_cpu_copy(pan.source, &small) && writes == 2);
        assert(!crop[0] && !crop[17]);
        assert(!memcmp(crop + 1, out + 17, 8) && !memcmp(crop + 9, out + 29, 8));
        --gem.size;
        writes = 0;
        assert(wsx_cpu_copy(pan.source, &small) == -EFAULT && !writes);
        ++gem.size;
        wsx_cpu_unpin(&pan);
        assert(!maps && !buffers && !framebuffer_refs);
        writes = 0;
        --gem.size;
        assert(copy_frame(&fb, &req) == -EFAULT && !writes && !maps && !buffers);
        ++gem.size;
        writes = 0;
        fb.offsets[0] = UINT32_MAX;
        assert(copy_frame(&fb, &req) == -EFAULT && !writes && !maps && !buffers);
        fb.offsets[0] = 3;
        fb.pitches[0] = row - 1;
        assert(copy_frame(&fb, &req) == -EINVAL && !writes);
        fb.pitches[0] = pitch;
        --req.size;
        assert(copy_frame(&fb, &req) == -EINVAL && !writes);
        ++req.size;
        iomem = 1;
        assert(copy_frame(&fb, &req) == -EOPNOTSUPP && !maps && !writes);
        iomem = 0;
        low_memory = 1;
        if (f != DRM_FORMAT_XRGB8888) assert(copy_frame(&fb, &req) == -ENOMEM && !maps && !writes);
        low_memory = 0;
        fail_write = 2;
        assert(copy_frame(&fb, &req) == -EFAULT && writes == 2 && !maps && !buffers);
        fail_write = 0;
    }
}
