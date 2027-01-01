// SPDX-License-Identifier: GPL-2.0
// Execute the materialized driver paths with a shared simulated GEM reservation.
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "wsx-opaque-uapi.h"

#define VIRTGPU_BLOB_FLAG_USE_SHAREABLE 1
#define dma_resv_lock(lock, ctx) pthread_mutex_lock(lock)
#define dma_resv_unlock pthread_mutex_unlock
#define atomic_inc(p) atomic_fetch_add(p, 1)
#define atomic_dec(p) atomic_fetch_sub(p, 1)
#define atomic_read atomic_load
#define smp_load_acquire(p) (*(p))
#define smp_store_release(p, value) (*(p) = (value))

typedef unsigned u32;
struct virtio_gpu_device { bool wsx_window, negotiated, rgb30; };
struct drm_device { struct virtio_gpu_device *dev_private; };
#define DRM_FORMAT_MOD_INVALID UINT64_C(0x00ffffffffffffff)
#define DRM_MODE_FB_MODIFIERS 2
#define wsx_opaque_modifier_negotiated(v) ((v)->negotiated)
struct drm_gem_object { pthread_mutex_t *resv; unsigned size; };
struct virtio_gpu_object {
    union {
        struct drm_gem_object gem;
        struct { struct drm_gem_object base; } base;
    };
    atomic_int wsx_linear_fbs;
    bool host3d_blob, wsx_opaque_valid, dumb;
    unsigned blob_flags, hw_res_handle;
    struct wsx_image_contract wsx_contract;
    unsigned char wsx_instance[16];
};
struct list_head { struct list_head *next, *prev; struct drm_framebuffer *fb; };
struct drm_framebuffer {
    struct list_head filp_head;
    struct drm_device *dev;
    unsigned refs;
    struct drm_gem_object *obj[1];
    uint64_t modifier;
    unsigned width, height, pitches[1], offsets[1], flags;
    const struct drm_format_info *format;
};
struct virtio_gpu_framebuffer {
    struct drm_framebuffer base;
    bool wsx_linear_held, wsx_opaque;
};
#define gem_to_virtio_gpu_obj(p) ((struct virtio_gpu_object *)(p))
#define to_virtio_gpu_framebuffer(p) ((struct virtio_gpu_framebuffer *)(p))
#define kfree free
#define drm_gem_object_put(obj) ((void)(obj))
#define drm_gem_fb_destroy free
#define ERR_PTR(ret) (error = (ret), NULL)
static _Thread_local int error;
static _Thread_local bool fail_init;
static int init(struct virtio_gpu_framebuffer *fb, struct drm_gem_object *obj)
{
    if (fail_init) return -ENOMEM;
    fb->base.obj[0] = obj;
    return 0;
}
#define virtio_gpu_framebuffer_init(dev, fb, info, mode, obj) init(fb, obj)

static void resolve(struct drm_device *dev, struct virtio_gpu_framebuffer *vgfb)
{
    /* RESOLVE */
}

static void check_modifier(void)
{
    struct virtio_gpu_device gpu = {true, true, false};
    struct drm_device dev = {&gpu};
    struct virtio_gpu_framebuffer fb = {
        .base = {.width = 257, .pitches = {1088}, .modifier = DRM_FORMAT_MOD_INVALID},
    };
    resolve(&dev, &fb);
    assert(fb.base.modifier == DRM_FORMAT_MOD_INVALID && fb.base.pitches[0] == 1088);
    fb.wsx_opaque = true;
    gpu.negotiated = false;
    resolve(&dev, &fb);
    assert(fb.base.modifier == DRM_FORMAT_MOD_INVALID && !fb.base.flags);
    gpu.negotiated = true;
    resolve(&dev, &fb);
    assert(fb.base.modifier == WSX_OPAQUE_DRM_MODIFIER_EGL);
    assert(fb.base.pitches[0] == 1028 && fb.base.flags == DRM_MODE_FB_MODIFIERS);
    fb.base.modifier = UINT64_C(0xff57535800000001);
    resolve(&dev, &fb);
    assert(fb.base.modifier == UINT64_C(0xff57535800000001));
    fb.wsx_opaque = false;
    fb.base.modifier = 0;
    fb.base.pitches[0] = 1088;
    resolve(&dev, &fb);
    assert(!fb.base.modifier && fb.base.pitches[0] == 1088);
}

typedef uint64_t u64;
static int memchr_inv(const void *data, int v, size_t n)
{
    const unsigned char *bytes = data;
    assert(n <= sizeof(struct wsx_image_contract));
    for (size_t i = 0; i < n; ++i)
        if (bytes[i] != v) return 1;
    return 0;
}

static int disposition(struct wsx_opaque_request *request, struct wsx_opaque_reply *reply)
{
    int ret = 0;
    /* DISPOSITION */
    return ret;
}

static void check_disposition(void)
{
    struct wsx_opaque_request q = {.op = WSX_OPAQUE_DESCRIBE, .format = 44,
        .width = 257, .height = 129, .instance = {1}};
    struct wsx_opaque_reply r = {.magic = WSX_OPAQUE_MAGIC, .version = 1, .op = q.op, .capabilities = 7,
                         .linear_pitch = 1280, .status = -0x57535806, .instance = {1}};
    assert(disposition(&q, &r) == -ENODATA);
    r.linear_pitch = 0;
    assert(disposition(&q, &r) == -EPROTO);
    r.linear_pitch = 1027;
    assert(disposition(&q, &r) == -EPROTO);
    r.linear_pitch = 1280;
    q.width = UINT32_MAX;
    assert(disposition(&q, &r) == -EPROTO);
    q.width = 257;
    q.format = 37;
    assert(disposition(&q, &r) == -ENODATA);
    q.format = 64;
    assert(disposition(&q, &r) == -EPROTO);
    q.format = 44;
    r.instance[15] = 1;
    assert(disposition(&q, &r) == -EPROTO);
    r.instance[15] = 0;
    ((unsigned char *)&r.contract)[sizeof(r.contract) - 1] = 1;
    assert(disposition(&q, &r) == -EPROTO);
    ((unsigned char *)&r.contract)[sizeof(r.contract) - 1] = 0;
    q.op = r.op = 3;
    assert(disposition(&q, &r) == -EPROTO);
    q.op = r.op = WSX_OPAQUE_DESCRIBE;
    r.status = -0x57535804;
    assert(disposition(&q, &r) == -EPROTO);
    r.linear_pitch = 0;
    assert(disposition(&q, &r) == -ESTALE);
    r.status = 1;
    assert(disposition(&q, &r) == -EAGAIN);
    r.status = -3;
    assert(disposition(&q, &r) == -EREMOTEIO);
}

/* HELPERS */

// Vary the response before any framebuffer has pinned a layout.
static int describe_result = -EREMOTEIO, queries;
#define wsx_opaque_describe_gem(dev, obj, w, h, fmt, pitch) ((void)(dev), *(pitch) = 1280, ++queries, describe_result)
/* DESCRIBE */

static struct drm_framebuffer *create(struct drm_gem_object *obj, bool opaque)
{
    struct { bool wsx_window; } window = {true}, *vgdev = &window;
    struct virtio_gpu_framebuffer *fb = calloc(1, sizeof(*fb));
    int ret;
    if (!fb) { ret = -ENOMEM; goto put; }
    /* CREATE */
}

/* Keep the reservation race above independent of layout discovery. Exercise
 * the entire ADDFB2 path separately, including the modifier exposed by GETFB2. */
#undef virtio_gpu_framebuffer_init
#define DRM_FORMAT_MOD_LINEAR 0
enum { DRM_FORMAT_HOST_XRGB8888, DRM_FORMAT_HOST_ARGB8888, DRM_FORMAT_XBGR8888,
       DRM_FORMAT_ABGR8888, DRM_FORMAT_RGB565, DRM_FORMAT_XRGB2101010,
       DRM_FORMAT_ARGB2101010, DRM_FORMAT_XBGR2101010, DRM_FORMAT_ABGR2101010 };
#define DRM_FORMAT_XRGB8888 DRM_FORMAT_HOST_XRGB8888
#define DRM_FORMAT_ARGB8888 DRM_FORMAT_HOST_ARGB8888
#define wsx_rgb30_negotiated(v) ((v)->negotiated && (v)->rgb30)
/* VK_FORMAT */
struct drm_format_info { unsigned num_planes, cpp[1], format; };
struct drm_mode_fb_cmd2 {
    unsigned flags, width, height, pixel_format, pitches[1], offsets[1], handles[1];
    u64 modifier[1];
};
struct drm_file {
    struct drm_gem_object *obj;
    struct list_head fbs;
    int fbs_lock;
};
#define drm_gem_object_lookup(file, h) ((h) == 1 ? (file)->obj : NULL)
#define kzalloc(n, flags) calloc(1, (n))
#define wsx_packed_cpp(f) ((f) == DRM_FORMAT_RGB565 ? 2 : 0)

static int virtio_gpu_framebuffer_init(struct drm_device *dev, struct virtio_gpu_framebuffer *fb,
        const struct drm_format_info *info, const struct drm_mode_fb_cmd2 *mode, struct drm_gem_object *obj)
{
    assert(info->num_planes == 1);
    fb->base.width = mode->width;
    fb->base.flags = mode->flags;
    fb->base.modifier = mode->modifier[0];
    fb->base.pitches[0] = mode->pitches[0];
    resolve(dev, fb);
    return init(fb, obj);
}

/* ADDFB */

static void check_addfb(void)
{
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct virtio_gpu_device gpu = {true, true, false};
    struct drm_device dev = {&gpu};
    struct virtio_gpu_object bo = {.gem = {.resv = &lock}, .dumb = true};
    struct drm_file file = {.obj = &bo.gem};
    struct drm_format_info info = {.num_planes = 1, .cpp = {2}};
    struct drm_mode_fb_cmd2 cmd = {.width = 257, .height = 129, .handles = {1},
        .pixel_format = DRM_FORMAT_RGB565, .pitches = {576}, .offsets = {3}};
    struct drm_framebuffer *fb;
    bo.gem.size = 3 + 128 * 576 + 514;
    for (unsigned explicit = 0; explicit < 2; ++explicit) {
        cmd.flags = explicit ? DRM_MODE_FB_MODIFIERS : 0;
        fb = virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd);
        assert(fb && !fb->modifier && fb->pitches[0] == 576 && !queries);
        virtio_gpu_fb_destroy(fb);
        --bo.gem.size;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL);
        ++bo.gem.size;
    }
    bo.dumb = false;
    bo.host3d_blob = true;
    bo.hw_res_handle = bo.blob_flags = 1;
    bo.gem.size = 1280 * 129;
    info.cpp[0] = 4;
    cmd.pixel_format = DRM_FORMAT_HOST_XRGB8888;
    cmd.pitches[0] = 1280;
    for (unsigned explicit = 0; explicit < 2; ++explicit) {
        cmd.flags = explicit ? DRM_MODE_FB_MODIFIERS : 0;
        cmd.offsets[0] = 1;
        queries = 0;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL && !queries);
        cmd.offsets[0] = 0;
        describe_result = -ENODATA;
        fb = virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd);
        assert(fb && !fb->modifier && fb->pitches[0] == 1280 && queries == 1 && bo.wsx_linear_fbs == 1);
        virtio_gpu_fb_destroy(fb);
        cmd.pitches[0] = 1028;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL);
        cmd.pitches[0] = 1280;
        describe_result = -ETIMEDOUT;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -ETIMEDOUT);
        describe_result = 0;
        fb = virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd);
        if (explicit) {
            assert(!fb && error == -EINVAL);
        } else {
            assert(fb && fb->modifier == WSX_OPAQUE_DRM_MODIFIER_EGL && fb->pitches[0] == 1028);
            assert(fb->flags == DRM_MODE_FB_MODIFIERS && !cmd.flags && cmd.pitches[0] == 1280);
            virtio_gpu_fb_destroy(fb);
        }
        assert(!bo.wsx_linear_fbs && queries == 4);
    }
    const u64 tokens[] = {WSX_OPAQUE_DRM_MODIFIER, WSX_OPAQUE_DRM_MODIFIER_EGL};
    for (unsigned i = 0; i < 2; ++i) {
        cmd.modifier[0] = tokens[i];
        cmd.pitches[0] = 1280;
        queries = 0;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL && !queries);
        cmd.pitches[0] = 1028;
        describe_result = -ENODATA;
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL);
        describe_result = 0;
        fb = virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd);
        assert(fb && fb->modifier == tokens[i] && fb->pitches[0] == 1028 && !bo.wsx_linear_fbs);
        virtio_gpu_fb_destroy(fb);
    }
    /* Reopen each cached native layout. Changing the channel order or
     * disabling RGB30 must never reinterpret the same opaque payload. */
    const unsigned formats[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_XBGR8888,
                                DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010};
    const unsigned native[] = {44, 37, 58, 64};
    queries = 0;
    bo.wsx_opaque_valid = true;
    for (unsigned i = 0; i < 4; ++i) {
        bo.wsx_contract = (struct wsx_image_contract){.resource_id = 1, .width = 257,
            .height = 129, .format = native[i], .allocation_size = bo.gem.size};
        cmd.pixel_format = formats[i];
        gpu.rgb30 = true;
        fb = virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd);
        assert(fb && fb->modifier == cmd.modifier[0] && !bo.wsx_linear_fbs);
        virtio_gpu_fb_destroy(fb);
        if (i >= 2) {
            gpu.rgb30 = false;
            assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -EINVAL);
            gpu.rgb30 = true;
        }
        cmd.pixel_format = formats[i ^ 1];
        assert(!virtio_gpu_user_framebuffer_create(&dev, &file, &info, &cmd) && error == -ESTALE);
        assert(!queries && !bo.wsx_linear_fbs);
    }
    assert(!pthread_mutex_destroy(&lock));
}

// Exercise the complete descriptor exchange before testing publication races.
#undef wsx_opaque_describe_gem
#define virtio_has_feature(v, f) (vgdev->negotiated)
#define BIT(n) (1u << (n))
#define is_power_of_2(n) ((n) && !((n) & ((n) - 1)))
#define usleep_range(lo, hi) abort()
static struct wsx_image_contract response;
#define drm_dbg(...) ((void)0)
static unsigned submissions;
static int scanout_status;
static bool stale_instance;
static int wsx_opaque_exchange(struct virtio_gpu_device *gpu, struct wsx_opaque_request *req,
                               struct wsx_opaque_reply *reply, struct drm_gem_object *obj)
{
    assert(gpu->negotiated && obj->size == 4096);
    *reply = (struct wsx_opaque_reply){.magic = WSX_OPAQUE_MAGIC, .version = 1,
        .op = req->op, .instance = {1}, .capabilities = 7};
    if (req->op == WSX_OPAQUE_HELLO) return disposition(req, reply);
    assert(req->instance[0] == 1);
    assert(req->width == 32 && req->height == 32 && req->resource == 7);
    if (req->op == WSX_OPAQUE_SCANOUT) {
        const struct virtio_gpu_object *bo = gem_to_virtio_gpu_obj(obj);
        const u32 crop[] = {3, 5, 29, 27};
        assert(req->magic == WSX_OPAQUE_MAGIC && req->version == 1);
        assert(!req->reserved && !req->offset && req->format == bo->wsx_contract.format);
        assert(!memcmp(req->crop, crop, sizeof(crop)));
        assert(!memcmp(req->instance, bo->wsx_instance, sizeof(req->instance)));
        assert(!memcmp(&req->contract, &bo->wsx_contract, sizeof(req->contract)));
        ++submissions;
        reply->instance[15] = stale_instance;
        reply->status = scanout_status;
    } else assert(req->op == WSX_OPAQUE_DESCRIBE);
    reply->contract = response;
    return disposition(req, reply);
}
/* EXCHANGE */

static void check_scanout(struct virtio_gpu_device *gpu, struct virtio_gpu_object *bo, u32 fourcc)
{
    struct drm_format_info info = {.num_planes = 1, .cpp = {4}, .format = fourcc};
    struct drm_framebuffer fb = {.width = 32, .height = 32, .format = &info, .pitches = {128}};
    const struct wsx_image_contract original = bo->wsx_contract;
    unsigned before = submissions;
    assert(wsx_opaque_scanout(gpu, 1, bo, &fb, 29, 27, 3, 5) == -EINVAL);
    const u32 invalid[][4] = {{0, 27, 3, 5}, {29, 0, 3, 5}, {30, 27, 3, 5},
        {29, 28, 3, 5}, {1, 1, UINT32_MAX, 0}, {1, 1, 0, UINT32_MAX},
        {UINT32_MAX, 1, 3, 0}, {1, UINT32_MAX, 0, 5}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        const u32 *p = invalid[i];
        assert(wsx_opaque_scanout(gpu, 0, bo, &fb, p[0], p[1], p[2], p[3]) == -EINVAL);
    }
#define submit_crop() wsx_opaque_scanout(gpu, 0, bo, &fb, 29, 27, 3, 5)
    fb.offsets[0] = 4;
    assert(submit_crop() == -EINVAL);
    fb.offsets[0] = 0;
    info.format = DRM_FORMAT_RGB565;
    assert(submit_crop() == -EINVAL);
    info.format = fourcc;
    assert(submissions == before && !submit_crop());
    stale_instance = true;
    assert(submit_crop() == -ESTALE);
    stale_instance = false;
    // A successful reply must echo the entire published contract, even when
    // only the generation, device identity or a single view format changed.
    for (size_t i = 0; i < sizeof(response); ++i) {
        response = original;
        ((unsigned char *)&response)[i] ^= 1;
        assert(submit_crop() == -ESTALE);
    }
    response = original;
    scanout_status = -0x57535806;
    assert(submit_crop() == -EPROTO);
    scanout_status = 1;
    assert(submit_crop() == -EREMOTEIO);
    scanout_status = 0;
    assert(!submit_crop() && submissions == before + sizeof(response) + 5);
    assert(bo->wsx_opaque_valid && !memcmp(&original, &bo->wsx_contract, sizeof(original)));
#undef submit_crop
}

static void check_native_views(void)
{
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct virtio_gpu_device gpu = {true, true, true};
    struct drm_device dev = {&gpu};
    const u32 formats[] = {37, 44, 58, 64};
    const u32 fourcc[] = {DRM_FORMAT_XBGR8888, DRM_FORMAT_XRGB8888,
                          DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010};
    for (unsigned i = 0; i < 4; ++i) {
        u32 format = formats[i];
        struct virtio_gpu_object bo = {.gem = {&lock, 4096}, .host3d_blob = true,
            .blob_flags = VIRTGPU_BLOB_FLAG_USE_SHAREABLE, .hw_res_handle = 7};
        response = (struct wsx_image_contract){.version = 1, .struct_size = sizeof(response),
            .resource_id = 7, .context_epoch = 1, .image_id = 2, .image_generation = 3, .memory_id = 4,
            .allocation_size = 4096, .requirements_size = 4096, .alignment = 256, .memory_type_bits = 1,
            .width = 32, .height = 32, .depth = 1, .format = format, .samples = 1, .mip_levels = 1,
            .array_layers = 1, .handle_type = 2, .dedicated = 1, .device_uuid = {1}, .driver_uuid = {2},
            .device_node_mask = 1, .external_features = 6};
        if (i >= 2) {
            for (unsigned n = 0; n <= 2; ++n) {
                response.view_count = n;
                response.view_formats[0] = n == 2 ? format : n ? formats[i ^ 1] : 0;
                response.view_formats[1] = n == 2 ? formats[i ^ 1] : 0;
                assert(wsx_opaque_describe_gem(&dev, &bo.gem, 32, 32, format, NULL) == -EPROTO);
                assert(!bo.wsx_opaque_valid && !bo.wsx_contract.resource_id);
            }
            response.view_count = 1;
            response.view_formats[1] = 0;
        }
        assert(!wsx_opaque_describe_gem(&dev, &bo.gem, 32, 32, format, NULL));
        assert(bo.wsx_opaque_valid && !memcmp(&response, &bo.wsx_contract, sizeof(response)));
        check_scanout(&gpu, &bo, fourcc[i]);
    }
    assert(!pthread_mutex_destroy(&lock));
}

static int publish(struct virtio_gpu_object *bo, unsigned contract)
{
    struct drm_gem_object *obj = &bo->gem;
    struct { unsigned char instance[16]; } reply = {{1}};
    struct wsx_image_contract descriptor = {.resource_id = contract, .width = 257,
        .height = 129, .format = 44, .allocation_size = 4096};
    const struct wsx_image_contract *c = &descriptor;
    int ret;
    /* PUBLISH */
}

// Use the DRM core close, file release and RMFB callbacks. Only the object
// registry, work scheduler, list operations and plane reference are simulated.
struct drm_mode_closefb { u32 fb_id, pad; };
struct work_struct { void (*run)(struct work_struct *); };
#define INIT_WORK_ONSTACK(w, fn) ((w)->run = (fn))
#define schedule_work(w) ((w)->run(w))
#define flush_work(w) ((void)(w))
#define destroy_work_on_stack(w) ((void)(w))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define typeof __typeof__
#define drm_core_check_feature(dev, feature) ((dev)->dev_private->wsx_window)
#define drm_drv_uses_atomic_modeset(dev) ((dev)->dev_private->wsx_window)
#define legacy_remove_fb(fb) abort()
#define drm_framebuffer_read_refcount(fb) ((fb)->refs)
#define drm_WARN_ON(dev, cond) assert(!(cond))
#define WARN(cond, ...) assert(!(cond))
#define drm_dbg_kms(...) ((void)0)
#define mutex_lock(lock) assert(!(*(lock))++)
#define mutex_unlock(lock) assert(!--(*(lock)))
#define INIT_LIST_HEAD(h) (*(h) = (struct list_head){(h), (h), NULL})
#define list_empty(h) ((h)->next == (h))
#define list_first_entry(h, t, m) ((h)->next->fb)
#define list_for_each_entry(f, h, m) for ((f) = (h)->next->fb; (f); (f) = (f)->m.next->fb)
#define list_for_each_entry_safe(f, tmp, h, m) \
    for ((f) = (h)->next->fb; (f) && ((tmp) = (f)->m.next->fb, 1); (f) = (tmp))
static void list_del_init(struct list_head *item)
{
    item->prev->next = item->next;
    item->next->prev = item->prev;
    item->next = item->prev = item;
}
static void list_add_tail(struct list_head *item, struct list_head *head)
{
    item->prev = head->prev;
    item->next = head;
    head->prev->next = item;
    head->prev = item;
}
static void list_move_tail(struct list_head *item, struct list_head *head)
{
    list_del_init(item);
    list_add_tail(item, head);
}
static struct drm_framebuffer *registered, *plane;
static struct drm_framebuffer *drm_framebuffer_lookup(struct drm_device *dev, struct drm_file *file, u32 id)
{
    assert(file && !file->fbs_lock);
    if (id != 7 || !registered || registered->dev != dev) return NULL;
    ++registered->refs;
    return registered;
}
static void drm_framebuffer_put(struct drm_framebuffer *fb)
{
    assert(fb->refs);
    if (--fb->refs) return;
    assert(plane != fb && list_empty(&fb->filp_head));
    if (registered == fb) registered = NULL;
    virtio_gpu_fb_destroy(fb);
}
static int atomic_remove_fb(struct drm_framebuffer *fb)
{
    assert(plane == fb);
    plane = NULL;
    drm_framebuffer_put(fb);
    return 0;
}
/* DRM_LIFETIME */

static void check_active_layout(void)
{
    struct virtio_gpu_device gpu = {true, true, false};
    struct drm_device dev = {&gpu};
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    enum { CLOSE_ACTIVE, REMOVE_ACTIVE, EXIT_ACTIVE, CLOSE_IDLE, REMOVE_IDLE };
    for (int op = CLOSE_ACTIVE; op <= REMOVE_IDLE; ++op) {
        struct virtio_gpu_object bo = {.gem = {.resv = &lock}, .host3d_blob = true, .blob_flags = 1};
        struct drm_file owner = {0}, other = {0};
        INIT_LIST_HEAD(&owner.fbs);
        INIT_LIST_HEAD(&other.fbs);
        registered = create(&bo.gem, false);
        assert(registered && bo.wsx_linear_fbs == 1);
        registered->dev = &dev;
        registered->refs = 1;
        registered->filp_head.fb = registered;
        list_add_tail(&registered->filp_head, &owner.fbs);
        if (op <= EXIT_ACTIVE) {
            plane = registered;
            ++plane->refs;
        }
        struct drm_mode_closefb req = {.fb_id = 7, .pad = 1};
        assert(drm_mode_closefb_ioctl(&dev, &req, &owner) == -EINVAL);
        req.pad = 0;
        assert(drm_mode_closefb_ioctl(&dev, &req, &other) == -ENOENT);
        assert(drm_mode_rmfb(&dev, req.fb_id, &other) == -ENOENT);
        assert(registered->refs == (plane ? 2u : 1u));
        assert(publish(&bo, 1) == -EBUSY);
        if (op == CLOSE_ACTIVE || op == CLOSE_IDLE)
            assert(!drm_mode_closefb_ioctl(&dev, &req, &owner));
        if (op == REMOVE_ACTIVE || op == REMOVE_IDLE)
            assert(!drm_mode_rmfb_ioctl(&dev, &req.fb_id, &owner));
        // File release must drop an idle sibling without consuming the
        // reference owned by the plane or the queued RMFB worker.
        if (op == EXIT_ACTIVE || op == CLOSE_ACTIVE) {
            struct drm_framebuffer *sibling = create(&bo.gem, false);
            assert(sibling && bo.wsx_linear_fbs == 2);
            sibling->dev = &dev;
            sibling->refs = 1;
            sibling->filp_head.fb = sibling;
            list_add_tail(&sibling->filp_head, &owner.fbs);
        }
        drm_fb_release(&owner);
        assert(list_empty(&owner.fbs) && !owner.fbs_lock && !other.fbs_lock);
        if (op == CLOSE_ACTIVE) {
            assert(plane && registered == plane && plane->refs == 1);
            assert(bo.wsx_linear_fbs == 1 && publish(&bo, 1) == -EBUSY);
            assert(drm_mode_closefb_ioctl(&dev, &req, &owner) == -ENOENT);
            struct drm_framebuffer *recovered = drm_framebuffer_lookup(&dev, &other, req.fb_id);
            assert(recovered == plane && recovered->refs == 2);
            assert(!atomic_remove_fb(plane));
            assert(bo.wsx_linear_fbs == 1 && publish(&bo, 1) == -EBUSY);
            drm_framebuffer_put(recovered);
        }
        assert(!registered && !plane && !bo.wsx_linear_fbs);
        assert(!drm_framebuffer_lookup(&dev, &other, req.fb_id));
        assert(!publish(&bo, 1));
    }
    assert(!pthread_mutex_destroy(&lock));
}

static void *publish_thread(void *arg)
{
    int *result = malloc(sizeof(*result));
    assert(result);
    *result = publish(arg, 1);
    return result;
}

int main(void)
{
    check_modifier();
    check_disposition();
    check_addfb();
    check_active_layout();
    check_native_views();
    describe_result = -EREMOTEIO;
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    struct virtio_gpu_object bo = {.gem = {.resv = &lock}, .host3d_blob = true, .blob_flags = 1};
    bo.hw_res_handle = 1;
    bo.gem.size = 4096;
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 129, 44, 1280) == -EREMOTEIO);
    queries = 0;
    describe_result = -ENODATA;
    assert(!wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1280) && queries == 1);
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 129, 44, 1028) == -EINVAL);
    assert(wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1284) == -EINVAL);
    describe_result = 0;
    assert(wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1280) == -EINVAL);
    describe_result = -ESTALE;
    assert(wsx_check_linear_layout(NULL, &bo.gem, 257, 128, 44, 1280) == -EINVAL);
    int errors[] = {-EREMOTEIO, -EAGAIN, -EIO, -ETIMEDOUT, -EPROTO, -EBUSY};
    for (unsigned i = 0; i < sizeof(errors) / sizeof(*errors); ++i) {
        describe_result = errors[i];
        assert(wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1280) == errors[i]);
    }
    assert(queries == 11 && !bo.wsx_linear_fbs);
    bo.blob_flags = 0;
    assert(!wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1280) && queries == 11);
    bo.blob_flags = 1;
    describe_result = -EREMOTEIO;
    fail_init = true;
    assert(!create(&bo.gem, false) && error == -ENOMEM && !bo.wsx_linear_fbs);
    fail_init = false;
    struct drm_framebuffer *a = create(&bo.gem, false), *b = create(&bo.gem, false);
    assert(a && b && bo.wsx_linear_fbs == 2);
    assert(publish(&bo, 1) == -EBUSY && !bo.wsx_opaque_valid);
    virtio_gpu_fb_destroy(a);
    assert(publish(&bo, 1) == -EBUSY && bo.wsx_linear_fbs == 1);
    virtio_gpu_fb_destroy(b);
    assert(!publish(&bo, 1) && !publish(&bo, 1));
    assert(wsx_check_linear_layout(NULL, &bo.gem, 257, 129, 44, 1280) == -EINVAL && queries == 11);
    assert(publish(&bo, 2) == -ESTALE);
    assert(!wsx_describe_fb(NULL, &bo.gem, 257, 129, 44, 1280));
    assert(wsx_describe_fb(NULL, &bo.gem, 256, 129, 44, 1280) == -ESTALE);
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 128, 44, 1280) == -ESTALE);
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 129, 37, 1280) == -ESTALE);
    bo.hw_res_handle++;
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 129, 44, 1280) == -ESTALE);
    bo.hw_res_handle--;
    bo.gem.size--;
    assert(wsx_describe_fb(NULL, &bo.gem, 257, 129, 44, 1280) == -ESTALE);
    bo.gem.size++;
    assert(!create(&bo.gem, false) && error == -EINVAL);
    a = create(&bo.gem, true);
    assert(a && !bo.wsx_linear_fbs);
    virtio_gpu_fb_destroy(a);
    assert(!bo.wsx_linear_fbs);
    for (int i = 0; i < 128; i++) {
        struct virtio_gpu_object shared = {.gem = {.resv = &lock}, .host3d_blob = true, .blob_flags = 1};
        pthread_t t;
        void *value;
        assert(!pthread_create(&t, NULL, publish_thread, &shared));
        a = create(&shared.gem, false);
        assert(!pthread_join(t, &value));
        int ret = *(int *)value;
        free(value);
        if (a) {
            assert(ret == -EBUSY && !shared.wsx_opaque_valid);
            virtio_gpu_fb_destroy(a);
            assert(!publish(&shared, 1));
        } else {
            assert(error == -EINVAL && !ret && shared.wsx_opaque_valid);
        }
        assert(!shared.wsx_linear_fbs);
    }
    assert(!pthread_mutex_destroy(&lock));
}
