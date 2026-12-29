/* SPDX-License-Identifier: MIT */
#include "wsx-cpu.h"
#include <linux/capability.h>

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
		else if (q->phase != WSX_FRAME_IDLE)
			wsx_cpu_phase(q, WSX_FRAME_LOST);
	}
	mutex_unlock(&q->lock);
}

/* Called before swapping plane state. Only one CPU frame may be outstanding.
 * A job is never reassigned to another file after a disconnect. */
int wsx_cpu_prepare(struct virtio_gpu_device *vgdev, struct drm_plane_state *state)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;
	struct virtio_gpu_plane_state *s = to_virtio_gpu_plane_state(state);
	long waited;
	int ret = 0;

	if (state->fence) {
		waited = dma_fence_wait_timeout(state->fence, true, 5 * HZ);
		if (waited <= 0)
			return waited ? waited : -ETIMEDOUT;
		ret = dma_fence_get_status(state->fence);
		if (ret < 0)
			return ret;
		ret = 0;
	}
	/* A blocking DIRTYFB may immediately follow a modeset, before the
	 * worker has consumed the preceding receipt. */
	waited = wait_event_interruptible_timeout(q->wait,
		READ_ONCE(q->phase) == WSX_FRAME_IDLE || READ_ONCE(q->phase) == WSX_FRAME_LOST ||
		!READ_ONCE(q->owner), 5 * HZ);
	if (waited <= 0)
		return waited ? waited : -EBUSY;
	mutex_lock(&q->lock);
	if (!q->owner || q->phase == WSX_FRAME_LOST || q->serial == U64_MAX) {
		ret = -ENODEV;
		goto out;
	}
	if (q->phase != WSX_FRAME_IDLE) {
		ret = -EBUSY;
		goto out;
	}
	q->serial++;
	q->source = state->fb;
	wsx_cpu_phase(q, WSX_FRAME_REQUEST);
	mutex_unlock(&q->lock);
	waited = wait_event_timeout(q->wait,
		READ_ONCE(q->phase) != WSX_FRAME_REQUEST && READ_ONCE(q->phase) != WSX_FRAME_COPIED, 10 * HZ);
	mutex_lock(&q->lock);
	q->source = NULL;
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
out:
	mutex_unlock(&q->lock);
	return ret;
}

/* Rollback before submission is safe. A failed submission has no retirement
 * proof, so the worker must retain its allocation and reject further work. */
void wsx_cpu_end(struct virtio_gpu_device *vgdev, struct virtio_gpu_plane_state *s, int result)
{
	struct wsx_cpu_queue *q = &vgdev->cpu;

	if (!s->cpu_image)
		return;
	mutex_lock(&q->lock);
	if (q->serial == s->cpu_serial && q->phase == WSX_FRAME_ARMED) {
		/* Positive means rollback before any submission. */
		if (!result)
			WRITE_ONCE(q->flush_count, q->flush_count + 1);
		wsx_cpu_phase(q, result < 0 ? WSX_FRAME_LOST : WSX_FRAME_RETIRED);
	}
	mutex_unlock(&q->lock);
	drm_gem_object_put(s->cpu_image);
	s->cpu_image = NULL;
}

static int wsx_cpu_copy(struct drm_framebuffer *fb, struct drm_wsx_cpu *req)
{
	struct drm_gem_object *obj = fb->obj[0];
	struct iosys_map map = {};
	void __user *dst = u64_to_user_ptr(req->pixels);
	size_t row = (size_t)fb->width * 4;
	u32 y;
	int ret;

	if (!dst || req->size != row * fb->height || !access_ok(dst, req->size))
		return -EINVAL;
	ret = drm_gem_vmap(obj, &map);
	if (ret)
		return ret;
	if (map.is_iomem) {
		ret = -EOPNOTSUPP;
		goto unmap;
	}
	for (y = 0; y < fb->height; ++y) {
		size_t off = fb->offsets[0] + (size_t)y * fb->pitches[0];

		if (off > obj->size || row > obj->size - off ||
		    copy_to_user(dst + y * row, map.vaddr + off, row)) {
			ret = -EFAULT;
			break;
		}
	}
unmap:
	drm_gem_vunmap(obj, &map);
	return ret;
}

static int wsx_cpu_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct virtio_gpu_device *vgdev = dev->dev_private;
	struct wsx_cpu_queue *q = &vgdev->cpu;
	struct drm_wsx_cpu *req = data;
	struct drm_framebuffer *fb;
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
		else if (q->owner || q->phase != WSX_FRAME_IDLE)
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
			req->format = q->source->format->format;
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
	fb = q->source;
	drm_framebuffer_get(fb);
	mutex_unlock(&q->lock);
	/* Neither faulting user copies nor renderer queries may hold q->lock. */
	if (req->op == WSX_CPU_COPY) {
		ret = wsx_cpu_copy(fb, req);
	} else if (req->op == WSX_CPU_PUBLISH) {
		image = drm_gem_object_lookup(file, req->handle);
		if (!image || image->dev != dev || drm_gem_is_imported(image))
			ret = -EXDEV;
		else
			ret = wsx_opaque_describe_gem(dev, image, fb->width, fb->height, 44);
		if (!ret && !(gem_to_virtio_gpu_obj(image)->wsx_contract.usage & 0x10))
			ret = -EINVAL;
	} else {
		ret = -EINVAL;
	}
	drm_framebuffer_put(fb);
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
