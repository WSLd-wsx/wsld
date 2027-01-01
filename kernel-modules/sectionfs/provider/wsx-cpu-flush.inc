/* SPDX-License-Identifier: MIT */
/* The exclusive FLUSH response retires the host source lease. The response
 * callback owns a separate reference even if the caller has timed out. */
static void wsx_cpu_response(struct virtio_gpu_device *vgdev, struct virtio_gpu_vbuffer *vbuf)
{
	struct wsx_opaque_wait *wait = vbuf->resp_cb_data;
	struct virtio_gpu_ctrl_hdr *h = (void *)vbuf->resp_buf;

	if (vbuf->wsx_response_length == sizeof(*h) &&
	    h->type == cpu_to_le32(VIRTIO_GPU_RESP_OK_NODATA) &&
	    !memchr_inv(&h->flags, 0, sizeof(*h) - offsetof(struct virtio_gpu_ctrl_hdr, flags)))
		wait->result = 0;
	complete(&wait->done);
	kref_put(&wait->refs, wsx_opaque_wait_free);
}

int wsx_cpu_flush(struct virtio_gpu_device *vgdev, struct drm_gem_object *image,
		  struct drm_plane_state *state)
{
	struct virtio_gpu_resource_flush *cmd;
	struct virtio_gpu_vbuffer *vbuf;
	struct wsx_opaque_wait *wait;
	int ret;

	wait = kzalloc(sizeof(*wait), GFP_KERNEL);
	if (!wait)
		return -ENOMEM;
	wait->objects = virtio_gpu_array_alloc(1);
	if (!wait->objects) {
		kfree(wait);
		return -ENOMEM;
	}
	virtio_gpu_array_add_obj(wait->objects, image);
	wait->vgdev = vgdev;
	kref_init(&wait->refs);
	init_completion(&wait->done);
	wait->result = -EPROTO;
	cmd = virtio_gpu_alloc_cmd_cb(vgdev, &vbuf, sizeof(*cmd), wsx_cpu_response);
	cmd->hdr.type = cpu_to_le32(VIRTIO_GPU_CMD_RESOURCE_FLUSH);
	cmd->resource_id = cpu_to_le32(gem_to_virtio_gpu_obj(image)->hw_res_handle);
	/* The worker image already starts at the viewport origin. */
	cmd->r.x = 0;
	cmd->r.y = 0;
	cmd->r.width = cpu_to_le32(state->src_w >> 16);
	cmd->r.height = cpu_to_le32(state->src_h >> 16);
	vbuf->resp_cb_data = wait;
	kref_get(&wait->refs);
	ret = virtio_gpu_queue_ctrl_buffer(vgdev, vbuf);
	if (ret) {
		kref_put(&wait->refs, wsx_opaque_wait_free);
	} else {
		virtio_gpu_notify(vgdev);
		ret = wait_for_completion_timeout(&wait->done, 5 * HZ) ? wait->result : -ETIMEDOUT;
	}
	kref_put(&wait->refs, wsx_opaque_wait_free);
	return ret;
}
