/* SPDX-License-Identifier: MIT */
#include "wsx-cpu.h"
#include <linux/capability.h>
#include <drm/drm_fourcc.h>
#include "wsx-packed.h"
#include <drm/drm_atomic.h>
#include <drm/drm_color_mgmt.h>
#include "wsx-lut.h"

static void wsx_cpu_phase(struct wsx_cpu_queue *q, enum wsx_cpu_phase phase)
{
	lockdep_assert_held(&q->lock);
	WRITE_ONCE(q->phase, phase);
	wake_up_all(&q->wait);
}

void wsx_cpu_close(struct virtio_gpu_device *vgdev, struct drm_file *file)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;

	mutex_lock(&q->lock);
	if (q->owner == file) {
		WRITE_ONCE(q->owner, NULL);
		if (q->phase == WSX_FRAME_REQUEST || q->phase == WSX_FRAME_COPIED)
			wsx_cpu_phase(q, WSX_FRAME_FAILED);
		else if (q->source || q->phase != WSX_FRAME_IDLE)
			wsx_cpu_phase(q, WSX_FRAME_LOST);
	}
	mutex_unlock(&q->lock);
}

/* A COPY ioctl may outlive an aborted commit. Hold the mapping and the
 * framebuffer until both the plane and any active copy have let go. */
struct wsx_cpu_source {
	struct kref refs;
	u32 x, y, width, height;
	struct drm_framebuffer *fb;
	struct iosys_map map;
	struct dma_fence *input;
	struct drm_property_blob *lut;
};

static void wsx_source_free(struct kref *refs)
{
	struct wsx_cpu_source *src = container_of(refs, struct wsx_cpu_source, refs);

	drm_gem_vunmap(src->fb->obj[0], &src->map);
	drm_framebuffer_put(src->fb);
	dma_fence_put(src->input);
	if (src->lut)
		drm_property_blob_put(src->lut);
	kfree(src);
}

void wsx_cpu_unpin(struct virtio_gpu_plane_state *s)
{
	if (s->source) {
		kref_put(&s->source->refs, wsx_source_free);
		s->source = NULL;
	}
}

/* Map while prepare_fb can still fail, before the commit tail. Mapping an
 * owned shmem BO does not read its pixels. Only the blocking path waits here. */
int wsx_cpu_pin(struct virtio_gpu_plane_state *s)
{
	struct wsx_cpu_source *src;
	struct drm_plane_state *state = &s->base;
	int ret;

	if (state->fence && !s->wsx_nonblock) {
		long waited = dma_fence_wait_timeout(state->fence, true, 5 * HZ);

		if (waited <= 0)
			return waited ? waited : -ETIMEDOUT;
		ret = dma_fence_get_status(state->fence);
		if (ret < 0)
			return ret;
	}
	src = kzalloc(sizeof(*src), GFP_KERNEL);
	if (!src)
		return -ENOMEM;
	ret = drm_gem_vmap(state->fb->obj[0], &src->map);
	if (ret) {
		kfree(src);
		return ret;
	}
	if (src->map.is_iomem) {
		drm_gem_vunmap(state->fb->obj[0], &src->map);
		kfree(src);
		return -EOPNOTSUPP;
	}
	kref_init(&src->refs);
	src->fb = state->fb;
	/* Capture the same integer crop as scanout. The copy can outlive
	 * the plane state on timeout and must not follow later pans. */
	src->x = state->src_x >> 16;
	src->y = state->src_y >> 16;
	src->width = state->src_w >> 16;
	src->height = state->src_h >> 16;
	drm_framebuffer_get(src->fb);
	/* DRM drops state->fence after waiting. Retain its error status. */
	src->input = dma_fence_get(state->fence);
	/* The copy can finish after the CRTC has switched to another LUT. */
	if (state->state && state->crtc) {
		const struct drm_crtc_state *cs = drm_atomic_get_new_crtc_state(state->state,
										state->crtc);

		if (cs && !wsx_lut_valid(cs->gamma_lut)) {
			kref_put(&src->refs, wsx_source_free);
			return -EINVAL;
		}
		if (cs && cs->gamma_lut && !wsx_lut_identity(cs->gamma_lut))
			src->lut = drm_property_blob_get(cs->gamma_lut);
	}
	s->source = src;
	return 0;
}

static int wsx_source_ready(const struct wsx_cpu_source *src)
{
	int status = src->input ? dma_fence_get_status(src->input) : 1;

	return status > 0 ? 0 : status ? status : -EAGAIN;
}

int wsx_cursor_copy(struct virtio_gpu_plane_state *s)
{
	struct wsx_cpu_source *src = s->source;
	int y, ret;

	if (!s->cursor_pixels)
		return 0;
	ret = wsx_source_ready(src);
	if (ret)
		return ret;
	for (y = 0; y < 64; y++)
		iosys_map_memcpy_from(s->cursor_pixels + y * 256, &src->map,
				      src->fb->offsets[0] + (size_t)y * src->fb->pitches[0], 256);
	return 0;
}

static bool wsx_cpu_available(struct wsx_cpu_queue *q, struct wsx_cpu_source *src)
{
	struct wsx_cpu_source *owner = READ_ONCE(q->source);

	return (!owner || owner == src) && READ_ONCE(q->phase) == WSX_FRAME_IDLE;
}

static bool wsx_cpu_view_valid(const struct wsx_cpu_source *src)
{
	return src->width && src->height &&
	       src->x < src->fb->width && src->y < src->fb->height &&
	       src->width <= src->fb->width - src->x &&
	       src->height <= src->fb->height - src->y;
}

/* Reserve before swapping plane state. A blocking commit must not jump
 * ahead of a deferred one waiting for its input fence on the same CRTC. */
int wsx_cpu_prepare(struct virtio_gpu_device *vgdev, struct drm_plane_state *state)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;
	struct virtio_gpu_plane_state *s = to_virtio_gpu_plane_state(state);
	int ret = wsx_cpu_pin(s);

	if (ret)
		return ret;
	if (!wsx_cpu_view_valid(s->source)) {
		ret = -EINVAL;
		goto fail;
	}
	if (!s->wsx_nonblock) {
		long waited = wait_event_interruptible_timeout(q->wait,
			wsx_cpu_available(q, NULL) || READ_ONCE(q->phase) == WSX_FRAME_LOST ||
			!READ_ONCE(q->owner), 5 * HZ);

		if (waited <= 0) {
			ret = waited ? waited : -EBUSY;
			goto fail;
		}
	}
	mutex_lock(&q->lock);
	if (!q->owner || q->phase == WSX_FRAME_LOST || q->serial == U64_MAX)
		ret = -ENODEV;
	else if (q->source || (q->phase != WSX_FRAME_IDLE && q->phase != WSX_FRAME_RETIRED))
		ret = -EBUSY;
	else
		WRITE_ONCE(q->source, s->source);
	mutex_unlock(&q->lock);
	if (!ret && !s->wsx_nonblock)
		ret = wsx_cpu_upload(vgdev, s);
	if (!ret)
		return 0;
fail:
	wsx_cpu_end(vgdev, s, 1);
	wsx_cpu_unpin(s);
	return ret;
}

/* Nonblocking updates reach this point in atomic_update, after the DRM
 * helper waited for both explicit and implicit dependencies. */
int wsx_cpu_upload(struct virtio_gpu_device *vgdev, struct virtio_gpu_plane_state *s)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;
	long waited;
	int ret = wsx_source_ready(s->source);

	if (ret)
		return ret;
	waited = wait_event_timeout(q->wait, wsx_cpu_available(q, s->source) ||
				    READ_ONCE(q->phase) == WSX_FRAME_LOST || !READ_ONCE(q->owner), 5 * HZ);
	if (!waited)
		return -EBUSY;
	mutex_lock(&q->lock);
	if (!q->owner || q->source != s->source || q->phase != WSX_FRAME_IDLE) {
		mutex_unlock(&q->lock);
		return -ENODEV;
	}
	q->serial++;
	wsx_cpu_phase(q, WSX_FRAME_REQUEST);
	mutex_unlock(&q->lock);
	waited = wait_event_timeout(q->wait,
		READ_ONCE(q->phase) != WSX_FRAME_REQUEST && READ_ONCE(q->phase) != WSX_FRAME_COPIED, 10 * HZ);
	mutex_lock(&q->lock);
	WRITE_ONCE(q->source, NULL);
	if (q->phase == WSX_FRAME_READY) {
		s->cpu_image = q->image;
		s->cpu_serial = q->serial;
		wsx_cpu_phase(q, WSX_FRAME_ARMED);
	} else {
		ret = waited ? -EIO : -ETIMEDOUT;
		if (q->phase != WSX_FRAME_LOST)
			wsx_cpu_phase(q, WSX_FRAME_IDLE);
	}
	if (ret && q->image) {
		struct drm_gem_object *failed = q->image;

		q->image = NULL;
		mutex_unlock(&q->lock);
		drm_gem_object_put(failed);
		return ret;
	}
	q->image = NULL;
	mutex_unlock(&q->lock);
	return ret;
}

/* Rollback before submission is safe. A failed submission has no retirement
 * proof, so the worker must retain its allocation and reject further work. */
void wsx_cpu_end(struct virtio_gpu_device *vgdev, struct virtio_gpu_plane_state *s, int result)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;

	if (!s->source && !s->cpu_image)
		return;
	mutex_lock(&q->lock);
	if (s->source && q->source == s->source) {
		WRITE_ONCE(q->source, NULL);
		wake_up_all(&q->wait);
	}
	if (s->cpu_image && q->serial == s->cpu_serial && q->phase == WSX_FRAME_ARMED) {
		/* Positive means rollback before any submission. */
		if (!result)
			WRITE_ONCE(q->flush_count, q->flush_count + 1);
		wsx_cpu_phase(q, result < 0 ? WSX_FRAME_LOST : WSX_FRAME_RETIRED);
	}
	mutex_unlock(&q->lock);
	drm_gem_object_put(s->cpu_image);
	s->cpu_image = NULL;
}

static int wsx_cpu_copy(struct wsx_cpu_source *source, struct drm_wsx_cpu *req)
{
	struct drm_framebuffer *fb = source->fb;
	struct drm_gem_object *obj = fb->obj[0];
	void __user *dst = u64_to_user_ptr(req->pixels);
	size_t row = (size_t)source->width * 4;
	u32 format = fb->format->format;
	unsigned int cpp = wsx_packed_cpp(format);
	size_t stride = cpp ? cpp : 4;
	size_t input = (size_t)source->width * stride;
	u64 first = fb->offsets[0] + (u64)source->y * fb->pitches[0] + source->x * stride;
	u8 *expanded = NULL;
	u32 y;
	int ret = 0;

	if (!dst || !wsx_cpu_view_valid(source) || (size_t)fb->width * stride > fb->pitches[0] ||
	    req->size != row * source->height ||
	    !access_ok(dst, req->size))
		return -EINVAL;
	/* Check the final visible byte before writing any row to the worker.
	 * The last row needs no trailing pitch padding. */
	if (first + (u64)(source->height - 1) * fb->pitches[0] + input > obj->size)
		return -EFAULT;
	if (cpp || source->lut) {
		expanded = kvmalloc(row, GFP_KERNEL);
		if (!expanded)
			return -ENOMEM;
	}
	for (y = 0; y < source->height; ++y) {
		size_t off = first + (size_t)y * fb->pitches[0];
		const u8 *src;

		if (off > obj->size || input > obj->size - off) {
			ret = -EFAULT;
			break;
		}
		src = source->map.vaddr + off;
		if (expanded) {
			const struct drm_color_lut *lut = source->lut ? source->lut->data : NULL;

			if (format == DRM_FORMAT_C8) {
				wsx_lut_row(expanded, src, source->width, lut, true);
			} else {
				if (cpp)
					wsx_expand_row(expanded, src, source->width, format);
				if (lut)
					wsx_lut_row(expanded, cpp ? expanded : src,
						    source->width, lut, false);
			}
			src = expanded;
		}
		if (copy_to_user(dst + y * row, src, row)) {
			ret = -EFAULT;
			break;
		}
	}
	kvfree(expanded);
	return ret;
}

static int wsx_cpu_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct virtio_gpu_device *vgdev = dev->dev_private;
	struct wsx_cpu_queue *q = &vgdev->cpu;
	struct drm_wsx_cpu *req = data;
	struct wsx_cpu_source *source;
	struct drm_gem_object *image = NULL;
	long waited;
	int ret = 0;

	if (req->version != 1 || !vgdev->wsx_window || !wsx_opaque_modifier_negotiated(vgdev))
		return -EOPNOTSUPP;
	if (!drm_is_render_client(file))
		return -EACCES;
	mutex_lock(&q->lock);
	if (req->op == WSX_CPU_REGISTER) {
		if (!capable(CAP_SYS_ADMIN))
			ret = -EPERM;
		else if (q->owner || q->source || q->phase != WSX_FRAME_IDLE)
			ret = -EBUSY;
		else
			WRITE_ONCE(q->owner, file);
		goto out;
	}
	if (q->owner != file) {
		ret = -EACCES;
		goto out;
	}
	if (req->op == WSX_CPU_WAIT || req->op == WSX_CPU_RETIRE) {
		enum wsx_cpu_phase goal = req->op == WSX_CPU_WAIT ? WSX_FRAME_REQUEST : WSX_FRAME_RETIRED;

		mutex_unlock(&q->lock);
		waited = wait_event_interruptible_timeout(q->wait,
			READ_ONCE(q->phase) == goal || READ_ONCE(q->phase) == WSX_FRAME_LOST,
			msecs_to_jiffies(250));
		mutex_lock(&q->lock);
		if (q->phase == WSX_FRAME_LOST)
			ret = -EIO;
		else if (waited < 0)
			ret = waited;
		else if (q->phase != goal)
			ret = -EAGAIN;
		else if (goal == WSX_FRAME_REQUEST) {
			req->serial = q->serial;
			req->width = q->source->width;
			req->height = q->source->height;
			req->format = q->source->fb->format->format;
			if (wsx_packed_cpp(req->format))
				req->format = DRM_FORMAT_XRGB8888;
			req->size = (u64)req->width * req->height * 4;
		} else if (q->serial != req->serial)
			ret = -ESTALE;
		else
			wsx_cpu_phase(q, WSX_FRAME_IDLE);
		goto out;
	}
	if (!q->source || req->serial != q->serial) {
		ret = -ESTALE;
		goto out;
	}
	if (req->op == WSX_CPU_FAIL && (q->phase == WSX_FRAME_REQUEST || q->phase == WSX_FRAME_COPIED)) {
		wsx_cpu_phase(q, WSX_FRAME_FAILED);
		goto out;
	}
	if ((req->op == WSX_CPU_COPY && q->phase != WSX_FRAME_REQUEST) ||
	    (req->op == WSX_CPU_PUBLISH && q->phase != WSX_FRAME_COPIED)) {
		ret = -ESTALE;
		goto out;
	}
	source = q->source;
	kref_get(&source->refs);
	mutex_unlock(&q->lock);
	/* Neither faulting user copies nor renderer queries may hold q->lock. */
	if (req->op == WSX_CPU_COPY) {
		ret = wsx_cpu_copy(source, req);
	} else if (req->op == WSX_CPU_PUBLISH) {
		image = drm_gem_object_lookup(file, req->handle);
		if (!image || image->dev != dev || drm_gem_is_imported(image))
			ret = -EXDEV;
		else
			ret = wsx_opaque_describe_gem(dev, image, source->width, source->height, 44, NULL);
		if (!ret && !(gem_to_virtio_gpu_obj(image)->wsx_contract.usage & 0x10))
			ret = -EINVAL;
	} else {
		ret = -EINVAL;
	}
	kref_put(&source->refs, wsx_source_free);
	mutex_lock(&q->lock);
	if (!ret) {
		if (q->serial != req->serial ||
		    q->phase != (image ? WSX_FRAME_COPIED : WSX_FRAME_REQUEST)) {
			ret = -ESTALE;
		} else if (image) {
			q->image = image;
			image = NULL;
			wsx_cpu_phase(q, WSX_FRAME_READY);
		} else {
			wsx_cpu_phase(q, WSX_FRAME_COPIED);
		}
	}
out:
	mutex_unlock(&q->lock);
	if (image)
		drm_gem_object_put(image);
	return ret;
}
