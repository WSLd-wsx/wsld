// SPDX-License-Identifier: GPL-2.0
/* Included by the staged virtio-msg core. One trusted owner serializes
 * attach before publication and detach after callback and DRM teardown. */
#include <linux/file.h>
#include <linux/magic.h>
#include <linux/fs.h>
#include "window.h"
#include "inode.h"

#include "resource-limits.h"
struct wsx_slot {
	bool submitted;
	struct drm_gem_object *obj;
	struct file *backing;
	u64 off, len, serial, host;
	u32 id;
};
struct wsx_session {
	struct wsx_window window;
	struct list_head link;
	struct file *file;
	u64 prefix, epoch, last;
	spinlock_t lock;
	bool dead;
	struct wsx_slot slots[SFS_MAPPING_LIMIT];
};
static LIST_HEAD(sessions);
static DEFINE_MUTEX(registry);
static u64 generation;

static struct file *acquire(const struct wsx_window *w, struct drm_gem_object *obj,
			    u64 off, u64 len, u64 *pos)
{
	struct wsx_session *s = container_of((struct wsx_window *)w, struct wsx_session, window);
	struct wsx_slot *p;

	guard(spinlock_irqsave)(&s->lock);
	if (s->dead)
		return ERR_PTR(-ENOTCONN);
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++) {
		if (obj && p->obj == obj && p->off == off && p->len == len) {
			struct file *f = p->backing;
            if (!f || len > i_size_read(file_inode(f)))
                return ERR_PTR(-ESTALE);
            *pos = 0;
            return get_file(f);
		}
	}
	return ERR_PTR(-ESTALE);
}

/* Queue and backing inodes are exclusive across live and draining sessions.
 * Serialize publication against attach/detach. Never nest two slot locks. */
static bool inode_reserved(struct file *file)
{
	struct wsx_session *s;

	lockdep_assert_held(&registry);
	list_for_each_entry(s, &sessions, link) {
		struct wsx_slot *p;

		if (file_inode(file) == file_inode(s->file))
			return true;
		guard(spinlock_irqsave)(&s->lock);
		for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
			if (p->backing && file_inode(file) == file_inode(p->backing))
				return true;
	}
	return false;
}

int wsx_attach(struct virtio_msg_device *d, struct file *file, u64 prefix)
{
	struct wsx_session *s;
	u64 size;

	if (!d || !file || d->vdev.config || !S_ISREG(file_inode(file)->i_mode) ||
	    (file->f_mode & (FMODE_READ|FMODE_WRITE)) != (FMODE_READ|FMODE_WRITE) ||
	    !file->f_op->mmap || !wsx_valid_inode(file))
		return -EINVAL;
	size = i_size_read(file_inode(file));
	if (!PAGE_ALIGNED(prefix | size) || prefix >= size || size > (1ULL<<30))
		return -ERANGE;
	guard(mutex)(&registry);
	if (d->section || generation == U64_MAX)
		return -EBUSY;
	if (inode_reserved(file))
		return -EBUSY;
	s = kvzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	spin_lock_init(&s->lock);
	s->epoch = ++generation;
	s->prefix = s->window.prefix = prefix;
	s->file = get_file(file);
	s->window.size = SFS_WINDOW_BYTES - prefix;
	s->window.acquire = acquire;
	list_add(&s->link, &sessions);
	d->section = s;
	return 0;
}
EXPORT_SYMBOL_GPL(wsx_attach);

const struct wsx_window *wsx_lookup(struct virtio_device *v)
{
	struct wsx_session *s;

	if (v->config != &virtio_msg_config_ops)
		return NULL;
	s = to_virtio_msg_device(v)->section;
	return s ? &s->window : NULL;
}
EXPORT_SYMBOL_GPL(wsx_lookup);

int wsx_bind(const struct wsx_window *w, struct drm_gem_object *obj, u32 id,
	     u64 off, u64 len, u64 *host, struct wsx_ticket *ticket)
{
	struct wsx_session *s = container_of((struct wsx_window *)w, struct wsx_session, window);
	struct wsx_slot *p, *slot = NULL;

	if (!id || !obj || !host || !ticket || !len || !PAGE_ALIGNED(off | len) ||
	    off > w->size || len > w->size - off)
		return -EINVAL;
	guard(spinlock_irqsave)(&s->lock);
	if (s->dead)
		return -ENOTCONN;
	/* drm_mm owns the local GEM offset only until removal. A host
	 * reservation survives until its exact retirement ticket is consumed.
	 * Keep the same offset if possible, then find a free host interval. */
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++) {
		if (!p->serial)
			slot = p;
		else if (id == p->id || obj == p->obj ||
			 (p->obj && off < p->off + p->len && p->off < off + len))
			return -EBUSY;
	}
	if (!slot || s->last == U64_MAX)
		return -ENOSPC;
	u64 candidate = off;
	for (unsigned int pass = 0; pass <= SFS_MAPPING_LIMIT + 1; pass++) {
		if (candidate > w->size - len)
			return -ENOSPC;
		for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
			if (p->serial && candidate < p->host + p->len &&
			    p->host < candidate + len)
				break;
		if (p == s->slots + SFS_MAPPING_LIMIT) {
			*slot = (struct wsx_slot){
				.obj = obj, .off = off, .len = len, .id = id,
				.serial = ++s->last, .host = candidate,
			};
			*host = candidate;
			*ticket = (struct wsx_ticket){s->epoch, slot->serial};
			if (candidate != off)
				pr_notice("D1 relocated id=%u local=%llu host=%llu len=%llu\n",
					  id, off, candidate, len);
			return 0;
		}
		candidate = pass ? p->host + p->len : 0;
	}
	return -ENOSPC;
}
EXPORT_SYMBOL_GPL(wsx_bind);

void wsx_retire(const struct wsx_window *w, struct drm_gem_object *obj)
{
	struct wsx_session *s = container_of((struct wsx_window *)w, struct wsx_session, window);
	struct wsx_slot *p;

	guard(spinlock_irqsave)(&s->lock);
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
		if (p->obj == obj) {
			/* MAP holds a GEM reference through completion. If its
			 * command allocation failed before submission, no host
			 * offset or ticket has ever left the Guest. */
			if (!p->submitted && !p->backing)
				*p = (struct wsx_slot){};
			else
				p->obj = NULL; /* retain until the exact ACK */
		}
}
EXPORT_SYMBOL_GPL(wsx_retire);

/* Only the trusted owner may supply a confirmed host retirement. Enqueue,
 * a failed command and a plain UNREF response are insufficient. */
int wsx_confirm(struct virtio_msg_device *d, struct wsx_ticket t, u32 id)
{
	struct wsx_session *s = d->section;
	struct wsx_slot *p;

	if (!s || t.epoch != s->epoch || !t.serial)
		return -ESTALE;
	guard(spinlock_irqsave)(&s->lock);
	if (s->dead)
		return -ENOTCONN;
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
		if (p->serial == t.serial && p->id == id) {
			if (p->obj)
				return -EBUSY;
			if (p->backing) fput(p->backing);
            *p = (struct wsx_slot){};
			return 0;
		}
	return -ESTALE;
}
EXPORT_SYMBOL_GPL(wsx_confirm);

void wsx_disconnect(struct virtio_msg_device *d)
{
	struct wsx_session *s = d->section;

	if (s) {
		guard(spinlock_irqsave)(&s->lock);
		s->dead = true;
	}
}
EXPORT_SYMBOL_GPL(wsx_disconnect);

int wsx_detach(struct virtio_msg_device *d, u64 drained_epoch)
{
	struct wsx_session *s;
	struct wsx_slot *p;

	guard(mutex)(&registry);
	s = d->section;
	if (!s)
		return -ENOENT;
	if (!s->dead)
		return -EBUSY;
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
		if (p->obj || (p->serial && drained_epoch != s->epoch))
			return -EBUSY;
	d->section = NULL;
	list_del(&s->link);
	fput(s->file);
	kvfree(s);
	return 0;
}
EXPORT_SYMBOL_GPL(wsx_detach);

/* A trusted adapter snapshots this identity during MAP, never by ID on ACK. */
int wsx_snapshot(struct virtio_msg_device *d, u32 id, struct wsx_ticket *t)
{
	struct wsx_session *s = d->section;
	struct wsx_slot *p;

	if (!s || !t)
		return -EINVAL;
	guard(spinlock_irqsave)(&s->lock);
	if (s->dead)
		return -ENOTCONN;
	for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
		if (p->obj && p->id == id) {
			if (p->submitted) return -ESTALE;
			p->submitted = true;
			*t = (struct wsx_ticket){s->epoch, p->serial};
			return 0;
		}
	return -ENOENT;
}
EXPORT_SYMBOL_GPL(wsx_snapshot);

/* Transfer a reference only for a live MAP ticket. */
int d1_publish(struct virtio_msg_device *d, struct wsx_ticket t, u32 id, struct file *f)
{
	struct wsx_session *s = d->section;
	struct wsx_slot *p;
	u64 size;

	if (!s || !id || !f || !wsx_valid_inode(f) ||
	    !S_ISREG(file_inode(f)->i_mode) || !f->f_op->mmap ||
	    (f->f_mode & (FMODE_READ | FMODE_WRITE)) != (FMODE_READ | FMODE_WRITE))
		return -EINVAL;
	size = i_size_read(file_inode(f));
	guard(mutex)(&registry);
	if (inode_reserved(f))
		return -EEXIST;
	guard(spinlock_irqsave)(&s->lock);
	if (s->dead || s->epoch != t.epoch || !t.serial)
		return -ESTALE;
    for (p=s->slots;p<s->slots+SFS_MAPPING_LIMIT;p++) {
		if (p->obj && p->id==id && p->serial==t.serial &&
		    !p->backing && (size==p->len || size==p->len+4096) &&
            p->len <= size) {
			p->backing = get_file(f);
			return 0;
		}
	}
	return -ESTALE;
}
EXPORT_SYMBOL_GPL(d1_publish);

/* Terminal abandonment only. The caller has unregistered the device, joined
 * release and flushed callbacks. No address, ticket or backing is returned
 * to an allocator. Only Guest file references are dropped. Never certify
 * Windows retirement from this path. The owner uses new GUIDs on restart. */
int d1_abandon(struct virtio_msg_device *dev)
{
	struct wsx_session *s;
	struct wsx_slot *p;

	guard(mutex)(&registry);
	s=dev->section;
	if (!s)
		return -EBUSY;
	{
		guard(spinlock_irqsave)(&s->lock);
		if (!s->dead)
			return -EBUSY;
		for (p = s->slots; p < s->slots + SFS_MAPPING_LIMIT; p++)
			if (p->obj)
				return -EBUSY;
	}
	dev->section=NULL;
	list_del(&s->link);
	for (p=s->slots;p<s->slots+SFS_MAPPING_LIMIT;p++)
		if (p->backing)
			fput(p->backing);
	fput(s->file);
	kvfree(s);
	return 0;
}
EXPORT_SYMBOL_GPL(d1_abandon);
