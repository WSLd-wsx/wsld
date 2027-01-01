// SPDX-License-Identifier: GPL-2.0
/* Each device has one control owner and one non-reusable lifetime. */
#include <linux/module.h>
#include <linux/ctype.h>
#include "gpu/wsx-opaque-uapi.h"
#include "wsx-cursor.h"
static unsigned int rgb30_abi = 1;
module_param(rgb30_abi, uint, 0444);
static bool d1_opaque;
module_param(d1_opaque, bool, 0444);
#include <drm/drm_gem.h>
#include <linux/file.h>
#include <linux/cgroup.h>
#include <linux/nsproxy.h>
#include <linux/fs.h>
#include <linux/virtio_ring.h>
#include <linux/virtio_gpu.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_config.h>
#include "virtio_msg_internal.h"
#include "window.h"
#include "resource-limits.h"
#include "submit-limits.h"
#include "parent.h"
#include "identity.h"
#include <linux/net.h>
#include <net/sock.h>
#include <linux/miscdevice.h>
#include <linux/pid.h>
#include <linux/delay.h>
struct wsx_session_devices {
	struct wsx_msg_parent parent;
	struct device *carrier;
	struct wsx_identity pci;
	bool pending;
};

struct ticket {
	struct wsx_ticket token;
	u32 id;
	u64 allocation;
	bool unmap, unref;
};
struct ack { u32 id,lo,hi; };
#define SFS_CONTROL 0x34584653u
#define SFS_SUBMIT 0x33584653u
static bool short_window=true;
module_param(short_window, bool, 0644);
/* Optional adjacent ATTACH + short unfenced SUBMIT_3D on one context. */
static bool pair_allocation_sequence;
module_param(pair_allocation_sequence, bool, 0444);
static bool session_mode;
module_param(session_mode, bool, 0444);

#include "submission.h"
#include "submit-iov.h"
#include "submit-wire.h"

static DEFINE_MUTEX(serial);
static char instance_hex[33];
MODULE_INFO(wsx_sectionfs_abi, "1");
MODULE_INFO(wsx_sectionfs_multi, "sectionfs-multi-session-v1");
static bool multi_session, parent_pending, legacy_used;
module_param(multi_session, bool, 0444);
module_param(parent_pending, bool, 0444);

/* Private device and transport storage. Only the registry and module
 * policy are shared. Each worker owns its reply and submission buffers. */
/* Replies keep the original cap. Only cursor requests exceed 4 KiB. */
#define SFS_REPLY_LIMIT (8192 + 4 + 12 * SFS_MAPPING_LIMIT)
static_assert(SFS_REPLY_LIMIT <= sizeof(struct virtio_gpu_update_cursor) + WSX_CURSOR_BYTES);
struct wsx_peer {
	unsigned int slot;
	struct completion done;
	struct work_struct worker;
	wait_queue_head_t progress;
	struct submit_state submit;
	struct kvec vectors[1 + SFS_SUBMIT_IOV], segments[UIO_MAXIOV];
	char instance_hex[33];
	struct virtio_msg_device dev;
	struct wsx_session_devices devices;
	struct get_vqueue_resp queues[2];
	u32 status;
	struct socket *channel;
	u8 packet[sizeof(struct virtio_gpu_update_cursor) + WSX_CURSOR_BYTES];
	u64 command_count;
	struct ticket tickets[SFS_MAPPING_LIMIT];
	struct ack acks[SFS_MAPPING_LIMIT];
	u32 ack_count;
	struct virtqueue *control;
	bool fault;
	u32 pending_map[SFS_MAPPING_LIMIT];
	u32 gpu_only[SFS_MAPPING_LIMIT];
	struct pid *client, *seat, *render_pid;
	bool cursor, opaque, rgb30, attempted, active, stopping, draining, retained;
	int stop_result;
	struct file *owner;
	struct file *session_file;
	bool session_used;
	struct pid __rcu *session_root, __rcu *compositor, __rcu *login;
	kuid_t desktop_uid;
	struct cgroup_namespace *session_ns;
	char manager_path[96];
};

static struct wsx_peer *peers[WSX_PCI_SLOTS];

static const char *info(struct virtio_msg_device *d, u16 *n, u32 *rev)
{
	*n = 64;
	*rev = VIRTIO_MSG_REVISION_1;
	return "wsx-fixture";
}
static void release(struct virtio_msg_device *d) { complete(&container_of(d, struct wsx_peer, dev)->done); }
static int receive_reply(struct wsx_peer *peer)
{
    struct msghdr msg={};
    struct kvec io={peer->packet,SFS_REPLY_LIMIT};
    int n=kernel_recvmsg(peer->channel,&msg,&io,1,SFS_REPLY_LIMIT,0);

    return msg.msg_flags & MSG_TRUNC ? -EMSGSIZE : n;
}

static int exchange(struct wsx_peer *peer, unsigned len)
{
    struct msghdr msg={.msg_flags=MSG_NOSIGNAL};
    struct kvec io={peer->packet,len};

    if (kernel_sendmsg(peer->channel,&msg,&io,1,len)!=len) return -EIO;
    return receive_reply(peer);
}
static struct ticket *find_ticket(struct wsx_peer *peer, u32 id)
{
	for (unsigned i=0;i<ARRAY_SIZE(peer->tickets);i++)
		if (peer->tickets[i].id==id) return &peer->tickets[i];
	return NULL;
}
static int bind_ticket(struct wsx_peer *peer, u32 id)
{
	struct ticket *t=find_ticket(peer, 0);
	if (!t || !id || find_ticket(peer, id) || wsx_snapshot(&peer->dev,id,&t->token)) return -ESTALE;
	t->id=id;
	return 0;
}
static int confirm_batch(struct wsx_peer *peer)
{
	for (unsigned i=0;i<peer->ack_count;i++) {
		struct ticket *t=find_ticket(peer, peer->acks[i].id);
		u64 serial=((u64)peer->acks[i].hi<<32)|peer->acks[i].lo;
		if (!t || !serial || t->allocation!=serial || !t->unmap || !t->unref ||
		    wsx_confirm(&peer->dev,t->token,t->id)) return -ESTALE;
		pr_debug("D1 confirmed id=%u allocation=%llu ticket=%llu\n",t->id,serial,t->token.serial);
		*t=(struct ticket){};
	}
	return 0;
}
static int unpack(struct wsx_peer *peer, int n)
{
	u32 prefix;
	if (n<4) return -EPROTO;
	memcpy(&peer->ack_count,peer->packet,4);
	if (peer->ack_count>ARRAY_SIZE(peer->acks)) return -EPROTO;
	prefix=4+peer->ack_count*sizeof(*peer->acks);
	if (prefix>=n) return -EPROTO;
	memcpy(peer->acks,peer->packet+4,prefix-4);
	memmove(peer->packet,peer->packet+prefix,n-prefix);
	return n-prefix;
}
static void serve(struct work_struct *work);

/* Terminal queue failure. Return a real error to every outstanding control
 * descriptor so virtio_gpu can drop command buffers and object references.
 * Never return a fence, MAP result, or retirement confirmation from here. */
static int d1_failed_response(struct wsx_peer *peer, const struct vring *v, u16 head)
{
    unsigned i=head;
    for (unsigned n=0; n<v->num && i<v->num; ++n) {
        struct vring_desc *d=&v->desc[i];
        if (d->flags==VRING_DESC_F_WRITE) {
            struct virtio_gpu_ctrl_hdr *resp;
            if (d->len<sizeof(*resp) || d->len>SFS_REPLY_LIMIT) return -EINVAL;
            resp=phys_to_virt(d->addr);
            memset(resp,0,d->len);
            resp->type=cpu_to_le32(VIRTIO_GPU_RESP_ERR_UNSPEC);
            return sizeof(*resp);
        }
        if (d->flags!=VRING_DESC_F_NEXT) break;
        i=d->next;
    }
    return -EINVAL;
}

/* CREATE can succeed before drm_mm or wsx_bind rejects the local mapping.
 * Track that exact ID until MAP succeeds or DRM cancels it with UNREF. */
static u32 *pending_find(struct wsx_peer *peer, u32 id)
{
    for (unsigned i=0; i<ARRAY_SIZE(peer->pending_map); i++)
        if (peer->pending_map[i]==id) return &peer->pending_map[i];
    return NULL;
}

static u32 *gpu_find(struct wsx_peer *peer, u32 id)
{
    for (unsigned i=0;i<ARRAY_SIZE(peer->gpu_only);i++)
        if (peer->gpu_only[i]==id) return &peer->gpu_only[i];
    return NULL;
}
/* Snapshot one readable chain. The writable descriptor stays owned by
 * this worker until its used entry is published. */
static int copy_bounded(const struct vring *v, u16 head, u8 *out, struct vring_desc **response, unsigned limit)
{
    unsigned i=head, len=0;

    for (unsigned n=0; n<v->num && i<v->num; ++n) {
        struct vring_desc *d=&v->desc[i];

        if (d->flags==VRING_DESC_F_WRITE) {
            if (len<sizeof(struct virtio_gpu_ctrl_hdr) ||
                d->len<sizeof(struct virtio_gpu_ctrl_hdr)) return -EINVAL;
            *response=d;
            return len;
        }
        if (d->flags!=VRING_DESC_F_NEXT || d->len>limit-len) break;
        memcpy(out+len,phys_to_virt(d->addr),d->len);
        len+=d->len;
        i=d->next;
    }
    return -EINVAL;
}

static int copy_request(const struct vring *v, u16 head, u8 *out, struct vring_desc **response)
{
    return copy_bounded(v, head, out, response, 4096);
}

struct control_tag { u32 magic, first, second; };
struct paired_control {
    u16 head;
    u32 size;
};
static int reap_submit(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,int bytes);

static bool control_lane(const struct virtio_gpu_ctrl_hdr *h)
{
    if (h->flags) return false;
    switch (le32_to_cpu(h->type)) {
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB:
    case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB:
    case VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB:
    case VIRTIO_GPU_CMD_RESOURCE_UNREF:
    case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
    case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE:
    case VIRTIO_GPU_CMD_CTX_DESTROY:
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
        return true;
    default:
        return false;
    }
}

static bool scanout_request(struct wsx_peer *peer, const u8 *data, int len)
{
    const struct virtio_gpu_ctrl_hdr *h = (const void *)data;
    struct wsx_opaque_request request;

    if (!peer->opaque || len != sizeof(*h) + sizeof(request) || h->flags ||
        h->type != cpu_to_le32(WSX_OPAQUE_COMMAND))
        return false;
    memcpy(&request, data + sizeof(*h), sizeof(request));
    return request.magic == WSX_OPAQUE_MAGIC && request.version == WSX_OPAQUE_VERSION &&
           request.op == WSX_OPAQUE_SCANOUT && !request.reserved;
}

static bool scanout_control(struct wsx_peer *peer, const struct vring *v, u16 head)
{
    struct vring_desc *response;
    int len = copy_request(v, head, peer->packet, &response);

    return scanout_request(peer, peer->packet, len);
}

/* Only combine an adjacent dependency with the same object. The second
 * chain is snapshotted before any kick; neither is returned on partial success. */
static int followup(struct wsx_peer *peer, const struct vring *v,u16 head,u32 type,u32 id,u32 context,
                    struct vring_desc **response)
{
    struct virtio_gpu_resource_unref *r;
    if (type==VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE) {
        const struct virtio_gpu_cmd_submit *submit;
        int len;
        if (head>=v->num || v->desc[head].len<sizeof(*submit) ||
            v->desc[head].len>128) return 0;
        len=copy_request(v,head,peer->packet+sizeof(struct control_tag)+128,response);
        if (len<0) return len;
        if (len>128 || len%4) return 0;
        submit=(const void *)(peer->packet+sizeof(struct control_tag)+128);
        if (submit->hdr.type!=cpu_to_le32(VIRTIO_GPU_CMD_SUBMIT_3D) ||
            submit->hdr.ctx_id!=context || !context ||
            submit->hdr.flags || submit->hdr.fence_id || submit->hdr.ring_idx ||
            le32_to_cpu(submit->size)!=len-sizeof(*submit) || submit->padding) return 0;
        return (*response)->len==sizeof(submit->hdr) ? len : -EINVAL;
    }
    unsigned expected = type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB ?
        VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB : VIRTIO_GPU_CMD_RESOURCE_UNREF;
    unsigned len = expected==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
        sizeof(struct virtio_gpu_resource_map_blob) : sizeof(*r);
    if (head>=v->num || v->desc[head].len!=len) return 0;
    r=phys_to_virt(v->desc[head].addr);
    if (r->hdr.type!=expected || r->hdr.flags || r->resource_id!=id) return 0;
    if (copy_request(v,head,peer->packet+sizeof(struct control_tag)+128,response)!=len ||
        (*response)->len!=(expected==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            sizeof(struct virtio_gpu_resp_map_info) : sizeof(r->hdr))) return -EINVAL;
    return len;
}

/* The Host can retire older independent tickets before admitting a control.
 * Relay replies are ordered on the same seqpacket socket. */
static int control_exchange(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,int len,int second)
{
    struct control_tag tag={SFS_CONTROL,len,second};
    int bytes;
    if ((len>128 && (second || !scanout_request(peer, peer->packet,len))) || second>128) return -EINVAL;
    memmove(peer->packet+sizeof(tag),peer->packet,len);
    if (second) memmove(peer->packet+sizeof(tag)+len,peer->packet+sizeof(tag)+128,second);
    memcpy(peer->packet,&tag,sizeof(tag));
    bytes=exchange(peer, sizeof(tag)+len+second);
    while (bytes>=4) {
        u32 magic;
        int ret;
        memcpy(&magic,peer->packet,sizeof(magic));
        if (magic!=SFS_SUBMIT) break;
        ret=reap_submit(peer, vq,v,bytes);
        if (ret) return ret;
        bytes=receive_reply(peer);
    }
    return unpack(peer, bytes);
}

static int bridge(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,u16 head,
                  bool outstanding,bool scanout,struct paired_control *pair)
{
    unsigned id=0, type;
    int len, size, second=0;
    struct vring_desc *in, *other=NULL;
    struct virtio_gpu_ctrl_hdr *cmd, *resp;
    u32 *direct=NULL, *pending=NULL;

	if (head>=v->num || v->desc[head].len<sizeof(*cmd))
		return -EINVAL;
	cmd=phys_to_virt(v->desc[head].addr);
	type=cmd->type;
	/* Only commands without guest page lists are admissible. */
	switch (type) {
	case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB: {
		struct virtio_gpu_resource_create_blob *r=(void *)cmd;
		if (v->desc[head].len!=sizeof(*r) || r->nr_entries ||
		    r->blob_mem!=VIRTIO_GPU_BLOB_MEM_HOST3D || !r->resource_id || r->size > SFS_BLOB_LIMIT(r->blob_id))
			return -EINVAL;
		id=r->resource_id;
        if (gpu_find(peer, id) || pending_find(peer, id) || find_ticket(peer, id)) return -ESTALE;
        if (r->blob_flags==VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE) {
            direct=gpu_find(peer, 0);
            if (!direct || !r->blob_id) return -EINVAL;
        } else {
            pending=pending_find(peer, 0);
            if (!pending) return -ENOSPC;
        }
        pr_debug("D1 create id=%u size=%llu blob=%llu\n",r->resource_id,r->size,r->blob_id);
		break;
	}
	case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB:
	case VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB:
	case VIRTIO_GPU_CMD_RESOURCE_UNREF:
		if (v->desc[head].len<32)
			return -EINVAL;
		id=((struct virtio_gpu_resource_unref *)cmd)->resource_id;
		if (id && (direct=gpu_find(peer, id))) {
            if (type!=VIRTIO_GPU_CMD_RESOURCE_UNREF) return -EINVAL;
            break;
        }
        if (!id) return -EINVAL;
        pending=pending_find(peer, id);
        if (type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB) {
            if (!pending || bind_ticket(peer, id)) return -ESTALE;
        } else if (pending) {
            if (type!=VIRTIO_GPU_CMD_RESOURCE_UNREF || find_ticket(peer, id)) return -EINVAL;
        } else if (!find_ticket(peer, id)) return -EINVAL;
		break;
	case WSX_OPAQUE_COMMAND:
        if (type==WSX_OPAQUE_COMMAND && !peer->opaque) return -EOPNOTSUPP;
        break;
    case VIRTIO_GPU_CMD_UPDATE_CURSOR:
    case VIRTIO_GPU_CMD_MOVE_CURSOR:
        if (!peer->cursor || v->desc[head].len != sizeof(struct virtio_gpu_update_cursor))
            return -EOPNOTSUPP;
        break;
    case VIRTIO_GPU_CMD_GET_DISPLAY_INFO:
    case VIRTIO_GPU_CMD_SET_SCANOUT:
    case VIRTIO_GPU_CMD_SET_SCANOUT_BLOB:
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH:
    case VIRTIO_GPU_CMD_GET_CAPSET_INFO:
	case VIRTIO_GPU_CMD_GET_CAPSET:
	case VIRTIO_GPU_CMD_CTX_CREATE:
	case VIRTIO_GPU_CMD_CTX_DESTROY:
	case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE:
	case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE:
	case VIRTIO_GPU_CMD_SUBMIT_3D:
		break;
	default: return -EOPNOTSUPP;
	}
    if (type == VIRTIO_GPU_CMD_UPDATE_CURSOR || type == VIRTIO_GPU_CMD_MOVE_CURSOR) {
        const struct virtio_gpu_update_cursor *r = (void *)peer->packet;
        len = copy_bounded(v, head, peer->packet, &in, sizeof(*r) + WSX_CURSOR_BYTES);
        if (len < (int)sizeof(*r) || in->len != sizeof(*resp) || r->hdr.type != cmd->type || r->hdr.flags ||
            r->hdr.ctx_id || r->hdr.fence_id || r->hdr.ring_idx || r->pos.scanout_id ||
            r->pos.padding || r->padding || r->hot_x >= 64 || r->hot_y >= 64 ||
            (r->resource_id ? (type != VIRTIO_GPU_CMD_UPDATE_CURSOR ||
             r->resource_id != 1 || len != sizeof(*r) + WSX_CURSOR_BYTES) :
             (len != sizeof(*r) || r->hot_x || r->hot_y))) return -EINVAL;
    } else len=copy_request(v,head,peer->packet,&in);
    if (len<0) return len;
    if (scanout && !scanout_request(peer, peer->packet,len)) return -EPROTO;
	if (type==WSX_OPAQUE_COMMAND &&
        (len!=sizeof(*cmd)+sizeof(struct wsx_opaque_request) ||
         in->len!=sizeof(*resp)+sizeof(struct wsx_opaque_reply))) return -EPROTO;
    if (in->len<sizeof(*resp))
		return -EINVAL;
    if (in->len>SFS_REPLY_LIMIT) return -EINVAL;
    if (pair->head<v->num && control_lane(cmd) &&
        ((type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB && pending) ||
         type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB ||
         (pair_allocation_sequence && type==VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE))) {
        second=followup(peer, v,pair->head,type,id,cmd->ctx_id,&other);
        if (second<0 || (second && other==in)) return -EINVAL;
        if (second && type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB && bind_ticket(peer, id))
            return -ESTALE;
    }
    peer->command_count+=second ? 2 : 1;
    if (second || outstanding) {
        unsigned first=scanout ? sizeof(*resp) + sizeof(struct wsx_opaque_reply) :
            type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            sizeof(struct virtio_gpu_resp_map_info) : sizeof(*resp);
        if ((!scanout && !control_lane(cmd)) || in->len!=first) return -EINVAL;
        size=control_exchange(peer, vq,v,len,second);
        if (size<0 || size!=first+(second ? other->len : 0)) return -EPROTO;
        resp=(void *)peer->packet;
        if ((resp->type!=(scanout ? cpu_to_le32(WSX_OPAQUE_RESPONSE) :
            type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            VIRTIO_GPU_RESP_OK_MAP_INFO : VIRTIO_GPU_RESP_OK_NODATA) &&
            !(type==VIRTIO_GPU_CMD_RESOURCE_FLUSH && resp->type==VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)) ||
            resp->flags || resp->ctx_id!=cmd->ctx_id || resp->fence_id!=cmd->fence_id ||
            resp->ring_idx!=cmd->ring_idx) return -EPROTO;
        if (second) {
            struct virtio_gpu_ctrl_hdr *next=phys_to_virt(v->desc[pair->head].addr);
            struct virtio_gpu_ctrl_hdr *reply=(void *)(peer->packet+first);
            if (reply->type!=(type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB ?
                VIRTIO_GPU_RESP_OK_MAP_INFO : VIRTIO_GPU_RESP_OK_NODATA) ||
                reply->flags || reply->ctx_id!=next->ctx_id ||
                reply->fence_id!=next->fence_id || reply->ring_idx!=next->ring_idx)
                return -EPROTO;
            memcpy(phys_to_virt(other->addr),reply,other->len);
            pair->size=other->len;
            size=first;
        }
    } else {
        size=unpack(peer, exchange(peer, len));
    }
    if (size<(int)sizeof(*resp) || size>in->len || size>SFS_REPLY_LIMIT)
        return -EPROTO;
    if ((type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ||
         (second && type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB)) &&
        (!find_ticket(peer, id) || !READ_ONCE(find_ticket(peer, id)->allocation))) return -ESTALE;
	resp=phys_to_virt(in->addr);
	memset(resp,0,in->len);
	memcpy(resp,peer->packet,size);
	if ((type == VIRTIO_GPU_CMD_UPDATE_CURSOR || type == VIRTIO_GPU_CMD_MOVE_CURSOR) &&
	    (size != sizeof(*resp) || resp->type != VIRTIO_GPU_RESP_OK_NODATA ||
	     resp->flags || resp->ctx_id || resp->fence_id || resp->ring_idx))
		return -EPROTO;
	pr_debug("D1 cmd=%x response=%x id=%u\n",type,resp->type,id);
	if (resp->type==VIRTIO_GPU_RESP_OK_NODATA && type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB)
		find_ticket(peer, id)->unmap=true;
	if (second) {
        /* CREATE+MAP never needs an intermediate pending-map entry. */
        if (type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB) find_ticket(peer, id)->unref=true;
    } else if (pending) {
        if (type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB) {
            if (resp->type!=VIRTIO_GPU_RESP_OK_MAP_INFO) return -EPROTO;
            *pending=0;
        } else if (resp->type==VIRTIO_GPU_RESP_OK_NODATA) {
            *pending=type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB ? id : 0;
        }
    } else if (direct && resp->type==VIRTIO_GPU_RESP_OK_NODATA)
        *direct=type==VIRTIO_GPU_CMD_RESOURCE_UNREF ? 0 : id;
    else if (resp->type==VIRTIO_GPU_RESP_OK_NODATA && type==VIRTIO_GPU_CMD_RESOURCE_UNREF)
		find_ticket(peer, id)->unref=true;
	if (confirm_batch(peer)) return -ESTALE;
	return size;
}
/* Private seqpacket envelope. A slot can be reused as soon as its exact
 * reply arrives. The virtqueue head remains pinned until safe publication. */

static bool outstanding(struct wsx_peer *peer)
{
    for (unsigned i=0;i<SFS_DEPTH;i++) if (peer->submit.inflight[i]) return true;
    return false;
}

static int socket_progress(wait_queue_entry_t *entry, unsigned mode, int flags, void *key)
{
    wake_up_all((wait_queue_head_t *)entry->private);
    return 0;
}

static void publish_head(struct virtqueue *vq, const struct vring *v, u16 head, unsigned len)
{
    u16 used=v->used->idx;

    v->used->ring[used%v->num]=(struct vring_used_elem){head,len};
    virtio_wmb(true);
    WRITE_ONCE(v->used->idx,(u16)(used+1));
    vring_interrupt(0,vq);
}

/* All entries returned by this call are on a single timeline. Each
 * already has a validated result, so publish one used prefix and kick
 * once, without waiting to accumulate more callbacks. */
static void publish_ready(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,struct submission *s)
{
    u16 used=v->used->idx;

    s=release_prefix(&peer->submit,s);
    if (!s) return;
    while (s) {
        struct submission *next=s->next_ready;
        v->used->ring[used%v->num]=(struct vring_used_elem){s->head,sizeof(s->request)};
        used++;
        s->response=NULL;
        s->next_ready=NULL;
        s=next;
    }
    virtio_wmb(true);
    WRITE_ONCE(v->used->idx,used);
    vring_interrupt(0,vq);
}


static int send_submit(struct wsx_peer *peer, const struct vring *v,u16 head)
{
    unsigned slot;
    struct submit_tag tag={SFS_SUBMIT,0,peer->command_count+1};
    struct submission *s=&peer->submit.submitted[head];
    struct vring_desc *out;
    /* One worker owns this table. Keep page-spanning vectors off the
     * kernel stack. The common path uses one seqpacket. */
    struct kvec *io=peer->vectors;
    unsigned count;
    struct virtio_gpu_cmd_submit header;
    int len=submit_iov(v,head,io+1,&out,&count,&header);

    if (!len) return -EINVAL;
    const struct virtio_gpu_cmd_submit *cmd=io[1].iov_base;
    if (le32_to_cpu(cmd->hdr.type)!=VIRTIO_GPU_CMD_SUBMIT_3D ||
        !submit_length_valid(le32_to_cpu(cmd->size),len) || cmd->padding)
        return -EINVAL;
    slot=free_slot(&peer->submit,len);
    if (slot==SFS_DEPTH) return -EAGAIN;
    tag.slot=slot;
    memcpy(&s->request,io[1].iov_base,sizeof(s->request));
    if (send_vectors(peer->channel,peer->segments,&tag,io,count,len,peer->packet)) return -EIO;
    s->response=out;
    s->head=head;
    s->serial=++peer->command_count;
    s->deadline=jiffies+15*HZ;
    s->next_ready=NULL;
    peer->submit.inflight[slot]=s;
    return 0;
}

static int reap_submit(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,int bytes)
{
    struct submit_tag tag;
    struct virtio_gpu_ctrl_hdr reply;
    struct submission *s;

    if (bytes!=sizeof(tag)+sizeof(reply)) return -EPROTO;
    memcpy(&tag,peer->packet,sizeof(tag));
    if (tag.magic!=SFS_SUBMIT || tag.slot>=SFS_DEPTH) return -EPROTO;
    s=peer->submit.inflight[tag.slot];
    if (!s || tag.serial!=s->serial) return -ESTALE;
    memcpy(&reply,peer->packet+sizeof(tag),sizeof(reply));
    if (le32_to_cpu(reply.type)!=VIRTIO_GPU_RESP_OK_NODATA ||
        reply.flags!=s->request.flags || reply.fence_id!=s->request.fence_id ||
        reply.ctx_id!=s->request.ctx_id || reply.ring_idx!=s->request.ring_idx)
        return -EPROTO;
    memcpy(phys_to_virt(s->response->addr),&reply,sizeof(reply));
    peer->submit.inflight[tag.slot]=NULL;
    publish_ready(peer,vq,v,s);
    return 0;
}

/* Sleep on either source of progress. Waiting solely in kernel_recvmsg
 * would strand a later virtqueue kick behind the oldest GPU fence. */
static int wait_progress(struct wsx_peer *peer, struct virtqueue *vq,const struct vring *v,u16 next,bool refill)
{
    struct sock *sk=peer->channel->sk;
    wait_queue_entry_t wake;
    long timeout=15*HZ;
    bool expired=false;
    long result;

    for (unsigned i=0;i<SFS_DEPTH;i++) {
        if (!peer->submit.inflight[i]) continue;
        long left=(long)(peer->submit.inflight[i]->deadline-jiffies);
        if (left<=0) expired=true;
        timeout=min(timeout,left);
    }
    if (expired) return -ETIMEDOUT;
    init_waitqueue_func_entry(&wake,socket_progress);
    wake.private=&peer->progress;
    add_wait_queue(sk_sleep(sk),&wake);
    result=wait_event_timeout(peer->progress,
        !skb_queue_empty_lockless(&sk->sk_receive_queue) ||
        READ_ONCE(sk->sk_shutdown) || READ_ONCE(sk->sk_err) ||
        (refill && next!=READ_ONCE(v->avail->idx)),timeout);
    remove_wait_queue(sk_sleep(sk),&wake);
    if (!result) return -ETIMEDOUT;
    if (!skb_queue_empty_lockless(&sk->sk_receive_queue)) return reap_submit(peer, vq,v,receive_reply(peer));
    return READ_ONCE(sk->sk_shutdown) || READ_ONCE(sk->sk_err) ? -EIO : 0;
}

static void serve(struct work_struct *work)
{
    struct wsx_peer *peer=container_of(work, struct wsx_peer, worker);
    struct virtqueue *vq=peer->control;
    const struct vring *v=virtqueue_get_vring(vq);
    u16 next=v->used->idx;

    if (WARN_ON_ONCE(v->num>ARRAY_SIZE(peer->submit.submitted))) return;
    while (next!=READ_ONCE(v->avail->idx) || outstanding(peer)) {
        bool pending=outstanding(peer);
        bool available=next!=READ_ONCE(v->avail->idx);
        int ret=0;

        if (available) {
            struct virtio_gpu_ctrl_hdr *cmd;
            u16 head;
            bool scanout = false;

            virtio_rmb(true);
            head=v->avail->ring[next%v->num];
            if (head>=v->num || peer->submit.submitted[head].response) {
                ret=-EINVAL;
            } else {
                /* Never inspect a partial control header in place. Only
                 * the submit path supports split headers and checks type
                 * after gathering all readable fragments. */
                cmd=v->desc[head].len<sizeof(*cmd) ? NULL : phys_to_virt(v->desc[head].addr);
                if (!cmd || le32_to_cpu(cmd->type)==VIRTIO_GPU_CMD_SUBMIT_3D) {
                    ret=peer->fault ? -EIO : send_submit(peer, v,head);
                    if (!ret) { next++; continue; }
                    if (ret==-EAGAIN) ret=0;
                } else if (!pending || control_lane(cmd) ||
                           (le32_to_cpu(cmd->type)==WSX_OPAQUE_COMMAND &&
                            (scanout=scanout_control(peer, v,head)))) {
                    struct paired_control pair={.head=v->num};
                    if ((u16)(READ_ONCE(v->avail->idx)-next)>1) {
                        u16 candidate;
                        virtio_rmb(true);
                        candidate=v->avail->ring[(u16)(next+1)%v->num];
                        if (candidate<v->num && candidate!=head && !peer->submit.submitted[candidate].response)
                            pair.head=candidate;
                    }
                    ret=peer->fault ? -EIO : bridge(peer, vq,v,head,pending,scanout,&pair);
                    if (ret>=0) {
                        next+=pair.size ? 2 : 1;
                        publish_head(vq,v,head,ret);
                        if (pair.size) publish_head(vq,v,pair.head,pair.size);
                        continue;
                    }
                }
            }
        }
        if (!ret) ret=wait_progress(peer, vq,v,next,!available);
        if (!ret) continue;
        if (!peer->fault) {
            pr_err("D1 bridge failed %d seq=%llu\\n",ret,peer->command_count);
            peer->fault=true;
            wsx_disconnect(&peer->dev);
        }
        memset(peer->submit.inflight,0,sizeof(peer->submit.inflight));
        peer->submit.held=NULL;
        for (unsigned i=0;i<v->num;i++) {
            if (!peer->submit.submitted[i].response) continue;
            peer->submit.submitted[i].response=NULL;
            ret=d1_failed_response(peer, v,i);
            if (ret<0) return;
            publish_head(vq,v,i,ret);
        }
        while (next!=READ_ONCE(v->avail->idx)) {
            u16 head;
            virtio_rmb(true);
            head=v->avail->ring[next++%v->num];
            ret=d1_failed_response(peer, v,head);
            if (ret<0) return;
            publish_head(vq,v,head,ret);
        }
    }
}
static void sync_worker(struct virtio_msg_device *d) { flush_work(&container_of(d, struct wsx_peer, dev)->worker); }
static int transfer(struct virtio_msg_device *d, struct virtio_msg *q, struct virtio_msg *r)
{
	struct wsx_peer *peer = container_of(d, struct wsx_peer, dev);
	void *in = virtio_msg_payload(q), *out;
	u32 idx;
	if (!r) {
		struct virtqueue *vq;
		if (q->msg_id != VIRTIO_MSG_EVENT_AVAIL)
			return -EINVAL;
		list_for_each_entry(vq,&d->vdev.vqs,list)
			if (vq->index == 0)
				{ peer->control=vq; wake_up_all(&peer->progress); schedule_work(&peer->worker); }
		return 0;
	}
	*r = *q;
	r->type = VIRTIO_MSG_TYPE_RESPONSE;
	r->msg_size = 64;
	out = virtio_msg_payload(r);
	switch (q->msg_id) {
	case VIRTIO_MSG_DEVICE_INFO:
		*(struct get_device_info_resp *)out = (struct get_device_info_resp){
			.device_id=VIRTIO_ID_GPU, .num_feature_blocks=2,
			.config_size=sizeof(struct virtio_gpu_config)};
		break;
	case VIRTIO_MSG_GET_DEV_FEATURES:
		((struct get_features_resp *)out)->num=2;
		memcpy(((struct get_features_resp *)out)->features,
		       &(u64){BIT_ULL(VIRTIO_F_VERSION_1) | BIT_ULL(VIRTIO_GPU_F_VIRGL) |
		       (peer->rgb30 ? BIT_ULL(WSX_RGB30_FEATURE) : 0) |
		       (peer->cursor ? BIT_ULL(WSX_CURSOR_FEATURE) : 0) |
		       (peer->opaque ? BIT_ULL(WSX_OPAQUE_FEATURE) | BIT_ULL(WSX_IMPLICIT_SCANOUT_FEATURE) : 0) |
               BIT_ULL(VIRTIO_GPU_F_CONTEXT_INIT) | BIT_ULL(VIRTIO_GPU_F_RESOURCE_BLOB)},sizeof(u64));
		break;
	case VIRTIO_MSG_GET_CONFIG:
        if (((struct get_config *)in)->offset==8 || ((struct get_config *)in)->offset==12)
            ((struct get_config_resp *)out)->config[0]=1;
        ((struct get_config_resp *)out)->offset=((struct get_config *)in)->offset;
        ((struct get_config_resp *)out)->size=((struct get_config *)in)->size;
		break;
	case VIRTIO_MSG_SET_DEVICE_STATUS:
		peer->status=((struct set_device_status *)in)->status;
		fallthrough;
	case VIRTIO_MSG_GET_DEVICE_STATUS:
		((struct get_device_status_resp *)out)->status=peer->status;
		break;
	case VIRTIO_MSG_SET_VQUEUE:
	case VIRTIO_MSG_GET_VQUEUE:
		idx=((struct get_vqueue *)in)->index;
		if (idx>=2)
			return -EINVAL;
		if (q->msg_id == VIRTIO_MSG_SET_VQUEUE) {
			memcpy(&peer->queues[idx],in,sizeof(struct set_vqueue));
			peer->queues[idx].reserved=1;
		}
		peer->queues[idx].index=idx;
		peer->queues[idx].max_size=idx ? 64 : SFS_CTRL_DESCRIPTORS;
		memcpy(out,&peer->queues[idx],sizeof(peer->queues[idx]));
		break;
	}
	return 0;
}
static struct virtio_msg_ops ops={.synchronize_cbs=sync_worker,.bus_info=info,.transfer=transfer,.release=release};

/* Use the registering service's namespace, never a caller-selected root.
 * kernfs_path_from_node is safe under RCU. cgroup_path_ns takes a mutex.
 * Match the desktop user's service or application unit, never a login scope. */
static bool desktop_user_unit(struct wsx_peer *peer, struct pid *root, bool render)
{
	struct cgroup *group, *base;
	char path[512], *unit, *part;
	int len;

	if (ns_of_pid(root) != ns_of_pid(task_tgid(current)) ||
	    !uid_eq(current_euid(), peer->desktop_uid))
		return false;
	group = task_dfl_cgroup(current);
	base = peer->session_ns->root_cset->dfl_cgrp;
	len = kernfs_path_from_node(group->kn, base->kn, path, sizeof(path));
	if (len <= 0 || len >= sizeof(path) || !str_has_prefix(path, peer->manager_path))
		return false;
	unit = path + strlen(peer->manager_path);
	/* Plasma starts KWin in the user manager, outside the adapter tree.
	 * Only its compositor unit needs the primary node.
	 */
	if (!render)
		return !strcmp(unit, "session.slice/plasma-kwin_wayland.service");
	part = strsep(&unit, "/");
	/* UWSM starts the GPU process in app-graphical.slice before the
	 * browser moves to its own scope directly under app.slice. */
	if (!strcmp(part, "app.slice") && unit) {
		const char *scope = unit + str_has_prefix(unit, "app-graphical.slice/");
		size_t n = strlen(scope);

		if (n > 10 && !strchr(scope, '/') && str_has_prefix(scope, "app-") &&
		    !strcmp(scope + n - 6, ".scope"))
			return true;
	}
	if (strcmp(part, "app.slice") && strcmp(part, "session.slice"))
		return false;
	while ((part = strsep(&unit, "/"))) {
		size_t n = strlen(part);

		if (n > 8 && !strcmp(part + n - 8, ".service"))
			return unit == NULL;
		if (n <= 6 || strcmp(part + n - 6, ".slice"))
			return false;
	}
	return false;
}

/* The service process remains alive for the desktop lifetime. Compare
 * referenced identities, never recyclable numeric PIDs. */
static bool session_admit(void *context, bool render)
{
	struct wsx_peer *peer = context;
	struct task_struct *task = current;
	struct pid *root;
	bool allowed = false;

	rcu_read_lock();
	root = rcu_dereference(peer->session_root);
	if (root && !render && uid_eq(current_euid(), GLOBAL_ROOT_UID) &&
	    task_tgid(task) == rcu_dereference(peer->login))
		allowed = true;
	if (root && (uid_eq(current_euid(), peer->desktop_uid) ||
		     uid_eq(current_euid(), GLOBAL_ROOT_UID))) {
		for (unsigned int depth = 0; depth < 128; depth++) {
			struct task_struct *parent;

			if (task_tgid(task) == root ||
			    (uid_eq(current_euid(), peer->desktop_uid) &&
			     task_tgid(task) == rcu_dereference(peer->compositor))) {
				allowed = true;
				break;
			}
			parent = rcu_dereference(task->real_parent);
			if (!parent || parent == task)
				break;
			task = parent;
		}
	}
	if (!allowed && root)
		allowed = desktop_user_unit(peer, root, render);
	rcu_read_unlock();
	return allowed;
}

static void revoke_session(struct wsx_peer *peer)
{
	struct pid *root = rcu_replace_pointer(peer->session_root, NULL,
					      lockdep_is_held(&serial));
	peer->session_file = NULL;
	if (root) {
		struct pid *login = rcu_replace_pointer(peer->login, NULL, lockdep_is_held(&serial));
		struct pid *shell = rcu_replace_pointer(peer->compositor, NULL, lockdep_is_held(&serial));

		synchronize_rcu();
		put_pid(login);
		put_pid(shell);
		put_cgroup_ns(peer->session_ns);
		put_pid(root);
	}
}

struct session_request { char instance[32]; u32 uid; };

struct start { int sock, queue, pid; };
struct desktop_start { struct start gpu; int broker, renderer; };
struct binding { u32 id; int fd; u64 allocation; };
/* Keep the carrier and callback code pinned until the final DRM reference
 * drops. Returning from the ioctl also lets deferred file releases run.
 * This pin is independent of the retained window and its GEM leases. */
static bool devices_released(struct wsx_session_devices *d)
{
	return (!d->parent.initialized || wsx_msg_parent_released(&d->parent)) &&
		wsx_identity_released(&d->pci);
}

static void retire_parent(struct wsx_session_devices *d)
{
	lockdep_assert_held(&serial);
	wsx_msg_parent_retire(&d->parent);
	wsx_identity_retire(&d->pci);
	if (!devices_released(d)) {
		__module_get(THIS_MODULE);
		WRITE_ONCE(d->pending, true);
		return;
	}
	root_device_unregister(d->carrier);
}

static bool finish_parent(struct wsx_session_devices *d)
{
	lockdep_assert_held(&serial);
	if (!d->pending)
		return true;
	if (!devices_released(d))
		return false;
	root_device_unregister(d->carrier);
	WRITE_ONCE(d->pending, false);
	module_put(THIS_MODULE);
	return true;
}

static int open_devices(struct wsx_session_devices *d, unsigned int slot)
{
	struct device *identity;
	char name[32];

	lockdep_assert_held(&serial);
	if (slot >= WSX_PCI_SLOTS)
		return -EINVAL;
	if (slot)
		snprintf(name, sizeof(name), "wsx-d1-native.%u", slot);
	else
		strscpy(name, "wsx-d1-native", sizeof(name));
	d->carrier = root_device_register(name);
	if (IS_ERR(d->carrier))
		return PTR_ERR(d->carrier);
	identity = wsx_identity_open(&d->pci, d->carrier, slot);
	if (IS_ERR(identity))
		return PTR_ERR(identity);
	return wsx_msg_parent_open(&d->parent, identity);
}

static int start(struct wsx_peer *peer, struct start a)
{
	struct file *f;
	struct wsx_window *w;
	int ret;

	peer->client=find_get_pid(a.pid);
	if (!peer->client)
		return -ESRCH;
	peer->channel=sockfd_lookup(a.sock,&ret);
	if (!peer->channel)
		goto pid;
	ret=-EINVAL;
	if (peer->channel->type!=SOCK_SEQPACKET || peer->channel->ops->family!=AF_UNIX)
		goto sock;
	ret = open_devices(&peer->devices, peer->slot);
	if (ret) {
		if (IS_ERR_OR_NULL(peer->devices.carrier))
			goto sock;
		goto drop;
	}
	peer->dev.ops=&ops;
	peer->dev.dev_id=peer->slot+1;
	peer->dev.vdev.dev.parent=&peer->devices.parent.platform.dev;
	f=fget(a.queue);
	ret=-EBADF;
	if (!f)
		goto drop;
	ret=wsx_attach(&peer->dev,f,0);
	fput(f);
	if (ret)
		goto drop;
	ret=virtio_msg_register(&peer->dev);
	if (!ret) {
		w=(struct wsx_window *)wsx_lookup(&peer->dev.vdev);
		if (w && peer->dev.vdev.dev.driver) {
			if (session_mode) {
				w->context = peer;
				smp_store_release(&w->admit, session_admit);
			}
			WRITE_ONCE(w->client,peer->client); WRITE_ONCE(w->seat,peer->seat); WRITE_ONCE(w->render_pid,peer->render_pid);
			peer->active=true;
			return 0;
		}
		virtio_msg_unregister(&peer->dev);
		ret=-ENODEV;
	}
	/* Once config is installed even failed registration owns a release. */
	if (peer->dev.vdev.config)
		wait_for_completion(&peer->done);
	flush_work(&peer->worker);
	wsx_disconnect(&peer->dev);
	if (wsx_detach(&peer->dev,0)) {
		__module_get(THIS_MODULE);
		peer->retained = true;
	}
drop:
	peer->stopping = true;
	peer->stop_result = ret;
	retire_parent(&peer->devices);
sock:
	sockfd_put(peer->channel);
pid:
	put_pid(peer->client);
	return ret;
}
static int stop(struct wsx_peer *peer)
{
	int result=0;
	struct wsx_window *w;

	lockdep_assert_held(&serial);
	if (peer->stopping)
		return -EBUSY;
	peer->stopping = true;
	w = (struct wsx_window *)wsx_lookup(&peer->dev.vdev);

	revoke_session(peer);
	WRITE_ONCE(w->client,NULL); WRITE_ONCE(w->seat,NULL); WRITE_ONCE(w->render_pid,NULL);
	/* The worker may need the owner's binding ioctl before it can
	 * finish a MAP. Keep that path open through device removal.
	 * attempted and stopping exclude new starts, sessions and stops.
	 */
	mutex_unlock(&serial);
	flush_work(&peer->worker);
	virtio_msg_unregister(&peer->dev);
	wait_for_completion(&peer->done);
	flush_work(&peer->worker);
	/* No MAP can start after this point. Keep the registry available to
	 * other owners while this private socket waits for the final ACK. */
	mutex_lock(&serial);
	peer->draining = true;
	mutex_unlock(&serial);
	peer->packet[0]=1;
	if (peer->fault || unpack(peer, exchange(peer, 1))!=1 || peer->packet[0]!=2 || confirm_batch(peer)) {
		pr_err("D1 missing host drain\n");
		result=-EIO;
	}
	mutex_lock(&serial);
	wsx_disconnect(&peer->dev);
	if (wsx_detach(&peer->dev,0)) {
        bool rundown=true;
        for (unsigned i=0;i<ARRAY_SIZE(peer->tickets);i++)
            if (peer->tickets[i].id && (!peer->tickets[i].unmap || !peer->tickets[i].unref)) rundown=false;
        if ((rundown || peer->fault) && !d1_abandon(&peer->dev)) {
            pr_notice("D1 abandoned closed session without retirement ACK\n");
            result=-EIO;
        } else {
		pr_err("D1 outstanding leases, retain modules\n");
		__module_get(THIS_MODULE);
		peer->retained = true;
		result=-EBUSY; }
	}
	peer->stop_result = result;
	retire_parent(&peer->devices);
	sockfd_put(peer->channel);
	put_pid(peer->client); put_pid(peer->render_pid); put_pid(peer->seat);
	peer->active=false;
	return peer->devices.pending ? -EINPROGRESS : peer->stop_result;
}
static long dispatch_peer(struct wsx_peer *peer, struct file *file,unsigned int cmd,unsigned long arg)
{
	struct start a;
	struct binding b;
	struct ticket *t;
	struct file *f;
	int ret;

    if (cmd==_IOW('D',1,struct desktop_start)) {
        struct desktop_start args;
        if (peer->attempted) return -EBUSY;
        if (copy_from_user(&args,(void __user *)arg,sizeof(args))) return -EFAULT;
        if (args.broker<=0 || args.broker==args.gpu.pid) return -EINVAL;
        peer->seat=find_get_pid(args.broker);
        if (!peer->seat) return -ESRCH;
        if (args.renderer) {
            if (args.renderer<=0 || args.renderer==args.broker || args.renderer==args.gpu.pid) {
                put_pid(peer->seat);
                return -EINVAL;
            }
            peer->render_pid=find_get_pid(args.renderer);
            if (!peer->render_pid) { put_pid(peer->seat); return -ESRCH; }
        }
        peer->attempted=true;
        peer->owner=file;
        ret=start(peer, args.gpu);
        if (ret) { put_pid(peer->render_pid); put_pid(peer->seat); }
        return ret;
    }
    if (cmd==_IOW('D',1,struct start)) {
		if (peer->attempted) return -EBUSY;
		if (copy_from_user(&a,(void __user *)arg,sizeof(a))) return -EFAULT;
		peer->attempted=true;
		peer->owner=file;
		return start(peer, a);
	}
	if (cmd == _IOW('D', 4, struct session_request)) {
		struct session_request req;

		if (!session_mode || !peer->active || peer->stopping || peer->session_used || file == peer->owner ||
		    ns_of_pid(peer->client) != ns_of_pid(task_tgid(current)))
			return -EPERM;
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (!req.uid || !peer->instance_hex[0] || memcmp(peer->instance_hex, req.instance, 32))
			return -EINVAL;
		peer->desktop_uid = make_kuid(current_user_ns(), req.uid);
		if (!uid_valid(peer->desktop_uid))
			return -EINVAL;
		peer->session_ns = current->nsproxy->cgroup_ns;
		get_cgroup_ns(peer->session_ns);
		snprintf(peer->manager_path, sizeof(peer->manager_path),
			 "/user.slice/user-%u.slice/user@%u.service/", req.uid, req.uid);
		peer->session_used = true;
		peer->session_file = file;
		rcu_assign_pointer(peer->session_root, get_pid(task_tgid(current)));
		return 0;
	}
	/* A PAM login runs outside the supervisor's ancestry. Only the exact
	 * grant file can add its local logind and compositor once. */
	if (cmd == _IOW('D', 7, int[2])) {
		int ids[2];
		struct pid *login, *shell;

		if (!multi_session || !peer->active || peer->stopping ||
		    peer->session_file != file || rcu_access_pointer(peer->login) ||
		    task_tgid(current) != rcu_access_pointer(peer->session_root))
			return -EPERM;
		if (copy_from_user(ids, (void __user *)arg, sizeof(ids)))
			return -EFAULT;
		if (ids[0] <= 1 || ids[1] <= 1 || ids[0] == ids[1])
			return -EINVAL;
		login = find_get_pid(ids[0]);
		shell = find_get_pid(ids[1]);
		if (!login || !shell || ns_of_pid(login) != ns_of_pid(peer->client) ||
		    ns_of_pid(shell) != ns_of_pid(peer->client)) {
			put_pid(login);
			put_pid(shell);
			return -ESRCH;
		}
		rcu_assign_pointer(peer->login, login);
		rcu_assign_pointer(peer->compositor, shell);
		return 0;
	}
	if (cmd == _IOW('D', 5, char[32])) {
		char instance[32];

		if (!session_mode || peer->active || !peer->stopping || peer->owner || !peer->devices.parent.retired)
			return -EBUSY;
		if (copy_from_user(instance, (void __user *)arg, sizeof(instance)))
			return -EFAULT;
		if (!peer->instance_hex[0] || memcmp(peer->instance_hex, instance, sizeof(instance)))
			return -ESTALE;
		/* The device is unregistered and the worker is joined. Late GEM
		 * references must close before the dead window can be discarded.
		 * This ioctl supplies no host retirement acknowledgements.
		 */
		if (peer->retained) {
			ret = d1_abandon(&peer->dev);
			if (ret)
				return ret;
			peer->retained = false;
			module_put(THIS_MODULE);
		}
		/* An owner close may have observed the final release between
		 * STOP timing out and this retry. Check the disconnected window
		 * even on a repeated recovery request. */
		return !peer->dev.section && finish_parent(&peer->devices) ? 0 : -EBUSY;
	}
	/* Only the original owner can retry STOP. Never replay unregister,
	 * a drain exchange, or a failed retirement acknowledgement. */
	if (cmd == _IO('D',3) && file == peer->owner && !peer->active && peer->devices.pending)
		return finish_parent(&peer->devices) ? peer->stop_result : -EINPROGRESS;
	if (!peer->active || peer->draining || file!=peer->owner) return -EINVAL;
	if (cmd==_IOW('D',2,struct binding)) {
		if (copy_from_user(&b,(void __user *)arg,sizeof(b))) return -EFAULT;
		t=find_ticket(peer, b.id);
		if (!b.id || !b.allocation || !t || t->allocation) return -EINVAL;
		f=fget(b.fd);
		if (!f) return -EBADF;
		ret=d1_publish(&peer->dev,t->token,b.id,f);
		if (!ret) t->allocation=b.allocation;
		fput(f);
		return ret;
	}
	if (cmd==_IO('D',3)) return stop(peer);
	return -ENOTTY;
}
/* The registry holds an entry until both the owner and all deferred
 * references are gone. A file may have only one role across all slots. */
struct multi_start { struct start gpu; char instance[32]; __u32 flags; };

static int sessions_get(char *buf, const struct kernel_param *kp)
{
	int n = 0;

	guard(mutex)(&serial);
	for (unsigned int i = 0; i < ARRAY_SIZE(peers); i++) {
		struct wsx_peer *p = peers[i];

		if (p)
			n += sysfs_emit_at(buf, n, "%u %s %s\n", i, p->instance_hex,
					   p->active && !p->stopping ? "active" : "pending");
	}
	return n;
}

static const struct kernel_param_ops sessions_ops = { .get = sessions_get };
module_param_cb(sessions, &sessions_ops, NULL, 0444);

static void collect_peer(struct wsx_peer *p)
{
	lockdep_assert_held(&serial);
	if (!multi_session)
		WRITE_ONCE(parent_pending, p->devices.pending);
	if (p->active || p->owner || p->session_file || p->retained || p->devices.pending)
		return;
	peers[p->slot] = NULL;
	kvfree(p);
}

static long dispatch(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct multi_start req;
	struct wsx_peer *p = NULL;
	unsigned int slot = ARRAY_SIZE(peers);
	bool create = cmd == _IOW('D', 6, struct multi_start);
	bool legacy = cmd == _IOW('D', 1, struct start) || cmd == _IOW('D', 1, struct desktop_start);
	bool grant = cmd == _IOW('D', 4, struct session_request);
	bool recover = cmd == _IOW('D', 5, char[32]);
	long ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (create) {
		if (!multi_session || !session_mode || instance_hex[0])
			return -EOPNOTSUPP;
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.flags > 7 || ((req.flags & 4) && !(req.flags & 1)) || req.gpu.pid != task_tgid_vnr(current) ||
		    !memcmp(req.instance, "00000000000000000000000000000000", 32))
			return -EINVAL;
		for (unsigned int i = 0; i < 32; i++)
			if (hex_to_bin(req.instance[i]) < 0 || isupper(req.instance[i]))
				return -EINVAL;
	} else if (legacy) {
		if (multi_session)
			return -EOPNOTSUPP;
		memcpy(req.instance, instance_hex, 32);
	} else if ((grant || recover) && copy_from_user(req.instance, (void __user *)arg, 32)) {
		return -EFAULT;
	}

	guard(mutex)(&serial);
	for (unsigned int i = 0; i < ARRAY_SIZE(peers); i++) {
		struct wsx_peer *other = peers[i];

		if (!other) {
			if (slot == ARRAY_SIZE(peers))
				slot = i;
			continue;
		}
		if (other->owner == file || other->session_file == file) {
			if (grant || recover || create || legacy)
				return -EBUSY;
			p = other;
		}
		if (create || legacy || grant || recover) {
			if (!memcmp(other->instance_hex, req.instance, 32)) {
				if (create || legacy)
					return -EBUSY;
				p = other;
			}
		}
	}
	if (create || legacy) {
		if (legacy && legacy_used)
			return -EBUSY;
		if (slot == ARRAY_SIZE(peers))
			return -ENOSPC;
		p = kvzalloc(sizeof(*p), GFP_KERNEL);
		if (!p)
			return -ENOMEM;
		memcpy(p->instance_hex, req.instance, 32);
		p->slot = slot;
		p->opaque = create ? (req.flags & 1) : d1_opaque;
		p->cursor = create && (req.flags & 2);
		p->rgb30 = create && (req.flags & 4);
		init_completion(&p->done);
		init_waitqueue_head(&p->progress);
		INIT_WORK(&p->worker, serve);
		peers[slot] = p;
	}
	if (!p)
		return grant ? -EINVAL : -ESTALE;
	if (create) {
		p->attempted = true;
		p->owner = file;
		ret = start(p, req.gpu);
	} else {
		ret = dispatch_peer(p, file, cmd, arg);
	}
	if (legacy && p->attempted)
		legacy_used = true;
	collect_peer(p);
	return ret;
}

static int closed(struct inode *inode, struct file *file)
{
	guard(mutex)(&serial);
	for (unsigned int i = 0; i < ARRAY_SIZE(peers); i++) {
		struct wsx_peer *p = peers[i];

		if (!p)
			continue;
		if (p->session_file == file)
			revoke_session(p);
		else if (p->owner == file) {
			if (p->active)
				stop(p);
			finish_parent(&p->devices);
			p->owner = NULL;
		} else {
			continue;
		}
		collect_peer(p);
		break;
	}
	return 0;
}
static const struct file_operations ctl_ops={
	.owner=THIS_MODULE,.unlocked_ioctl=dispatch,.release=closed,
};
static struct miscdevice ctl={
	.minor=MISC_DYNAMIC_MINOR,.name="wsx_d1_drm",.mode=0600,.fops=&ctl_ops,
};
module_misc_device(ctl);
MODULE_LICENSE("GPL");

MODULE_DESCRIPTION("WSX SectionFS DRM session owners");


module_param_string(wsx_sectionfs_instance, instance_hex, sizeof(instance_hex), 0444);
