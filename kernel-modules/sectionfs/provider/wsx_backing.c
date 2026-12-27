// SPDX-License-Identifier: GPL-2.0
// Offline prototype. Only the dedicated test parent may provide a window.
#include "virtgpu_drv.h"
#include <linux/file.h>
#include <linux/magic.h>
#include "wsx_backing.h"
#include "inode.h"
#include "resource-limits.h"

int wsx_logical_init(struct virtio_gpu_device *gpu, const struct wsx_window *window)
{
	if (!window || !window->acquire || !window->size ||
	    window->size > SFS_WINDOW_BYTES || !PAGE_ALIGNED(window->size) ||
	    gpu->has_host_visible)
		return -EINVAL;
	gpu->wsx_window = window;
	gpu->host_visible_region.addr = 0;
	gpu->host_visible_region.len = window->size;
	drm_mm_init(&gpu->host_visible_mm, 0, window->size);
	gpu->has_host_visible = true;
	return 0;
}

bool wsx_file_backed(struct drm_gem_object *obj)
{
	struct virtio_gpu_device *gpu = obj->dev->dev_private;

	return gpu->wsx_window != NULL;
}

struct wsx_view {
	struct vm_operations_struct ops;
	struct file *drm;
	refcount_t refs;
};

static void wsx_open(struct vm_area_struct *vma)
{
	struct wsx_view *view = container_of(vma->vm_ops, struct wsx_view, ops);

	refcount_inc(&view->refs);
	drm_gem_vm_open(vma);
}

static void wsx_close(struct vm_area_struct *vma)
{
	struct wsx_view *view = container_of(vma->vm_ops, struct wsx_view, ops);

	drm_gem_vm_close(vma);
	if (refcount_dec_and_test(&view->refs)) {
		fput(view->drm);
		kfree(view);
	}
}

int wsx_file_mmap(struct drm_gem_object *obj, struct vm_area_struct *vma)
{
	struct virtio_gpu_device *gpu = obj->dev->dev_private;
	struct virtio_gpu_object_vram *vram = to_virtio_gpu_vram(gem_to_virtio_gpu_obj(obj));
	const struct wsx_window *w = gpu->wsx_window;
	u64 first = drm_vma_node_start(&obj->vma_node);
	u64 len = vma->vm_end - vma->vm_start, off = vram->vram_node.start;
	u64 rel, file_off = 0, extent;
	struct file *file;
	struct wsx_view *view;
	int ret = -EINVAL;

	if (!w || !vma->vm_file || vma->vm_private_data != obj ||
	    !(vma->vm_flags & VM_SHARED) || (vma->vm_flags & VM_EXEC) ||
	    !drm_mm_node_allocated(&vram->vram_node) || !len ||
	    vram->map_info != VIRTIO_GPU_MAP_CACHE_CACHED ||
	    !PAGE_ALIGNED(off | len | obj->size) || obj->size != vram->vram_node.size ||
	    off > w->size || obj->size > w->size - off || vma->vm_pgoff < first ||
	    check_shl_overflow(vma->vm_pgoff - first, PAGE_SHIFT, &rel) ||
	    rel >= obj->size || len > obj->size - rel)
		return -EINVAL;

	file = w->acquire(w, obj, off, obj->size, &file_off);
	if (IS_ERR_OR_NULL(file))
		return file ? PTR_ERR(file) : -ESTALE;
	extent = i_size_read(file_inode(file));
	if (!S_ISREG(file_inode(file)->i_mode) || !wsx_valid_inode(file) ||
	    !file->f_op->mmap || (file->f_mode & (FMODE_READ | FMODE_WRITE)) !=
	    (FMODE_READ | FMODE_WRITE) || !PAGE_ALIGNED(file_off) ||
	    file_off > extent || obj->size > extent - file_off)
		goto put_file;
	view = kzalloc(sizeof(*view), GFP_KERNEL);
	if (!view) {
		ret = -ENOMEM;
		goto put_file;
	}
	view->drm = get_file(vma->vm_file);
	refcount_set(&view->refs, 1);
	vma_set_file(vma, file);
	vma->vm_pgoff = (file_off + rel) >> PAGE_SHIFT;
	vma->vm_private_data = NULL;
	vma->vm_ops = NULL;
	vm_flags_clear(vma, VM_MAYEXEC);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	ret = vfs_mmap(file, vma);
	if (!ret && (!vma->vm_ops || !vma->vm_ops->fault ||
		     vma->vm_ops->open || vma->vm_ops->close ||
		     vma->vm_private_data || vma->vm_file != file))
		ret = -EOPNOTSUPP;
	if (ret) {
		vma_set_file(vma, view->drm);
		vma->vm_private_data = obj;
		vma->vm_ops = NULL;
		fput(view->drm);
		kfree(view);
		goto put_file;
	}
	/* WSL 6.18.58.1 fuse_dax_vm_ops has no private state or open/close.
	 * Preserve all four fault callbacks and the GEM ref taken by DRM. */
	view->ops = *vma->vm_ops;
	view->ops.open = wsx_open;
	view->ops.close = wsx_close;
	vma->vm_private_data = obj;
	vma->vm_ops = &view->ops;
    pr_notice("D1 GEM id=%u logical=%llu file=%pD len=%llu pos=%lu\n",
        vram->base.hw_res_handle, off, file, len, vma->vm_pgoff);
put_file:
	fput(file);
	return ret;
}
