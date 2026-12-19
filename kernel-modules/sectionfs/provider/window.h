// SPDX-License-Identifier: GPL-2.0
#ifndef WSX_MSG_WINDOW_H
#define WSX_MSG_WINDOW_H
#include "wsx_backing.h"
struct virtio_msg_device;
struct virtio_device;
struct file;
struct wsx_ticket { u64 epoch, serial; };
int wsx_attach(struct virtio_msg_device *, struct file *, u64 prefix);
const struct wsx_window *wsx_lookup(struct virtio_device *);
void wsx_disconnect(struct virtio_msg_device *);
int wsx_detach(struct virtio_msg_device *, u64 drained_epoch);
int wsx_bind(const struct wsx_window *, struct drm_gem_object *, u32 id,
             u64 off, u64 len, u64 *host, struct wsx_ticket *);
void wsx_retire(const struct wsx_window *, struct drm_gem_object *);
int wsx_confirm(struct virtio_msg_device *, struct wsx_ticket, u32 id);
int wsx_snapshot(struct virtio_msg_device *, u32, struct wsx_ticket *);
#endif

int d1_publish(struct virtio_msg_device *, struct wsx_ticket, u32, struct file *);
int d1_abandon(struct virtio_msg_device *);
