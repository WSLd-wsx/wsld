// SPDX-License-Identifier: GPL-2.0
#ifndef WSX_BACKING_H
#define WSX_BACKING_H
struct virtio_gpu_device;
struct drm_gem_object;
struct vm_area_struct;

/* Private kernel contract for an isolated, single-client test device.
 * The owner must outlive its GPU. acquire returns one referenced DAX file
 * or ERR_PTR. Match the live object, session generation and exact range.
 * Retain the binding until the last GEM reference and host UNREF drain. */
struct wsx_window {
	void *context;
	bool (*admit)(void *context, bool render);
	u64 size, prefix; struct pid *client, *seat, *render_pid;
	struct file *(*acquire)(const struct wsx_window *, struct drm_gem_object *,
				u64 offset, u64 length, u64 *file_offset);
};
int wsx_logical_init(struct virtio_gpu_device *gpu, const struct wsx_window *window);
bool wsx_file_backed(struct drm_gem_object *obj);
int wsx_file_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma);
#endif
