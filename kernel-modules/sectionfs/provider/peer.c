// SPDX-License-Identifier: GPL-2.0
/* Each device has one control owner and one non-reusable lifetime. */
#include <linux/module.h>
#include "gpu/wsx-opaque-uapi.h"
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
#include "parent.h"
static struct virtio_msg_device dev;
static struct wsx_msg_parent parent;
static struct device *carrier;
static DECLARE_COMPLETION(done);
static struct get_vqueue_resp queues[2];
static u32 status;
static const char *info(struct virtio_msg_device *d, u16 *n, u32 *rev)
{
	*n = 64;
	*rev = VIRTIO_MSG_REVISION_1;
	return "wsx-fixture";
}
static void release(struct virtio_msg_device *d) { complete(&done); }
// SPDX-License-Identifier: GPL-2.0
/* Only our own isolated x86 DMA ring is walked here. Never send a GPA. */
#include <linux/net.h>
#include <net/sock.h>
#include <linux/miscdevice.h>
#include <linux/pid.h>
#include <linux/delay.h>
static struct socket *channel;
static u8 packet[10240];
static u64 command_count;
static int receive_reply(void)
{
    struct msghdr msg={};
    struct kvec io={packet,sizeof(packet)};
    int n=kernel_recvmsg(channel,&msg,&io,1,sizeof(packet),0);

    return msg.msg_flags & MSG_TRUNC ? -EMSGSIZE : n;
}

static int exchange(unsigned len)
{
    struct msghdr msg={.msg_flags=MSG_NOSIGNAL};
    struct kvec io={packet,len};

    if (kernel_sendmsg(channel,&msg,&io,1,len)!=len) return -EIO;
    return receive_reply();
}
/* One worker per private channel. Only MAP publication crosses to ioctl,
 * while the worker is waiting for the matching reply. */
struct ticket {
	struct wsx_ticket token;
	u32 id;
	u64 allocation;
	bool unmap, unref;
};
static struct ticket tickets[128];
struct ack { u32 id,lo,hi; };
static struct ack acks[128];
static u32 count;
static struct ticket *find_ticket(u32 id)
{
	for (unsigned i=0;i<ARRAY_SIZE(tickets);i++)
		if (tickets[i].id==id) return &tickets[i];
	return NULL;
}
static int bind_ticket(u32 id)
{
	struct ticket *t=find_ticket(0);
	if (!t || !id || find_ticket(id) || wsx_snapshot(&dev,id,&t->token)) return -ESTALE;
	t->id=id;
	return 0;
}
static int confirm_batch(void)
{
	for (unsigned i=0;i<count;i++) {
		struct ticket *t=find_ticket(acks[i].id);
		u64 serial=((u64)acks[i].hi<<32)|acks[i].lo;
		if (!t || !serial || t->allocation!=serial || !t->unmap || !t->unref ||
		    wsx_confirm(&dev,t->token,t->id)) return -ESTALE;
		pr_debug("D1 confirmed id=%u allocation=%llu ticket=%llu\n",t->id,serial,t->token.serial);
		*t=(struct ticket){};
	}
	return 0;
}
static int unpack(int n)
{
	u32 prefix;
	if (n<4) return -EPROTO;
	memcpy(&count,packet,4);
	if (count>ARRAY_SIZE(acks)) return -EPROTO;
	prefix=4+count*sizeof(*acks);
	if (prefix>=n) return -EPROTO;
	memcpy(acks,packet+4,prefix-4);
	memmove(packet,packet+prefix,n-prefix);
	return n-prefix;
}
static struct virtqueue *control;
static bool fault;
static void serve(struct work_struct *work);
static DECLARE_WORK(worker,serve);

/* Terminal queue failure. Return a real error to every outstanding control
 * descriptor so virtio_gpu can drop command buffers and object references.
 * Never return a fence, MAP result, or retirement confirmation from here. */
static int d1_failed_response(const struct vring *v, u16 head)
{
    unsigned i=head;
    for (unsigned n=0; n<v->num && i<v->num; ++n) {
        struct vring_desc *d=&v->desc[i];
        if (d->flags==VRING_DESC_F_WRITE) {
            struct virtio_gpu_ctrl_hdr *resp;
            if (d->len<sizeof(*resp) || d->len>sizeof(packet)) return -EINVAL;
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
static u32 pending_map[128];
static u32 *pending_find(u32 id)
{
    for (unsigned i=0; i<ARRAY_SIZE(pending_map); i++)
        if (pending_map[i]==id) return &pending_map[i];
    return NULL;
}

static u32 gpu_only[128];
static u32 *gpu_find(u32 id)
{
    for (unsigned i=0;i<ARRAY_SIZE(gpu_only);i++)
        if (gpu_only[i]==id) return &gpu_only[i];
    return NULL;
}
/* Snapshot one readable chain. The writable descriptor stays owned by
 * this worker until its used entry is published. */
static int copy_request(const struct vring *v, u16 head, u8 *out, struct vring_desc **response)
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
        if (d->flags!=VRING_DESC_F_NEXT || d->len>4096-len) break;
        memcpy(out+len,phys_to_virt(d->addr),d->len);
        len+=d->len;
        i=d->next;
    }
    return -EINVAL;
}

#define SFS_CONTROL 0x34584653u
#define SFS_SUBMIT 0x33584653u
#define SFS_FULL_DEPTH 4
#define SFS_DEPTH 12
#define SFS_SHORT_REQUEST 128
static bool short_window;
module_param(short_window, bool, 0644);
struct control_tag { u32 magic, first, second; };
struct paired_control {
    u16 head;
    u32 size;
};
static int reap_submit(struct virtqueue *vq,const struct vring *v,int bytes);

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

static bool scanout_request(const u8 *data, int len)
{
    const struct virtio_gpu_ctrl_hdr *h = (const void *)data;
    struct wsx_opaque_request request;

    if (!d1_opaque || len != sizeof(*h) + sizeof(request) || h->flags ||
        h->type != cpu_to_le32(WSX_OPAQUE_COMMAND))
        return false;
    memcpy(&request, data + sizeof(*h), sizeof(request));
    return request.magic == WSX_OPAQUE_MAGIC && request.version == WSX_OPAQUE_VERSION &&
           request.op == WSX_OPAQUE_SCANOUT && !request.reserved;
}

static bool scanout_control(const struct vring *v, u16 head)
{
    struct vring_desc *response;
    int len = copy_request(v, head, packet, &response);

    return scanout_request(packet, len);
}

/* Only combine an adjacent dependency with the same object. The second
 * chain is snapshotted before any kick; neither is returned on partial success. */
static int followup(const struct vring *v,u16 head,u32 type,u32 id,
                    struct vring_desc **response)
{
    struct virtio_gpu_resource_unref *r;
    unsigned expected = type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB ?
        VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB : VIRTIO_GPU_CMD_RESOURCE_UNREF;
    unsigned len = expected==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
        sizeof(struct virtio_gpu_resource_map_blob) : sizeof(*r);
    if (head>=v->num || v->desc[head].len!=len) return 0;
    r=phys_to_virt(v->desc[head].addr);
    if (r->hdr.type!=expected || r->hdr.flags || r->resource_id!=id) return 0;
    if (copy_request(v,head,packet+sizeof(struct control_tag)+128,response)!=len ||
        (*response)->len!=(expected==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            sizeof(struct virtio_gpu_resp_map_info) : sizeof(r->hdr))) return -EINVAL;
    return len;
}

/* The Host can retire older independent tickets before admitting a control.
 * Relay replies are ordered on the same seqpacket socket. */
static int control_exchange(struct virtqueue *vq,const struct vring *v,int len,int second)
{
    struct control_tag tag={SFS_CONTROL,len,second};
    int bytes;
    if ((len>128 && (second || !scanout_request(packet,len))) || second>128) return -EINVAL;
    memmove(packet+sizeof(tag),packet,len);
    if (second) memmove(packet+sizeof(tag)+len,packet+sizeof(tag)+128,second);
    memcpy(packet,&tag,sizeof(tag));
    bytes=exchange(sizeof(tag)+len+second);
    while (bytes>=4) {
        u32 magic;
        int ret;
        memcpy(&magic,packet,sizeof(magic));
        if (magic!=SFS_SUBMIT) break;
        ret=reap_submit(vq,v,bytes);
        if (ret) return ret;
        bytes=receive_reply();
    }
    return unpack(bytes);
}

static int bridge(struct virtqueue *vq,const struct vring *v,u16 head,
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
		    r->blob_mem!=VIRTIO_GPU_BLOB_MEM_HOST3D || !r->resource_id || r->size>((r->blob_id ? 128ULL : 16ULL)<<20))
			return -EINVAL;
		id=r->resource_id;
        if (gpu_find(id) || pending_find(id) || find_ticket(id)) return -ESTALE;
        if (r->blob_flags==VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE) {
            direct=gpu_find(0);
            if (!direct || !r->blob_id) return -EINVAL;
        } else {
            pending=pending_find(0);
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
		if (id && (direct=gpu_find(id))) {
            if (type!=VIRTIO_GPU_CMD_RESOURCE_UNREF) return -EINVAL;
            break;
        }
        if (!id) return -EINVAL;
        pending=pending_find(id);
        if (type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB) {
            if (!pending || bind_ticket(id)) return -ESTALE;
        } else if (pending) {
            if (type!=VIRTIO_GPU_CMD_RESOURCE_UNREF || find_ticket(id)) return -EINVAL;
        } else if (!find_ticket(id)) return -EINVAL;
		break;
	case WSX_OPAQUE_COMMAND:
        if (type==WSX_OPAQUE_COMMAND && !d1_opaque) return -EOPNOTSUPP;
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
    len=copy_request(v,head,packet,&in);
    if (len<0) return len;
    if (scanout && !scanout_request(packet,len)) return -EPROTO;
	if (type==WSX_OPAQUE_COMMAND &&
        (len!=sizeof(*cmd)+sizeof(struct wsx_opaque_request) ||
         in->len!=sizeof(*resp)+sizeof(struct wsx_opaque_reply))) return -EPROTO;
    if (in->len<sizeof(*resp))
		return -EINVAL;
    if (in->len>sizeof(packet)) return -EINVAL;
    if (pair->head<v->num && control_lane(cmd) &&
        ((type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB && pending) ||
         type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB)) {
        second=followup(v,pair->head,type,id,&other);
        if (second<0 || (second && other==in)) return -EINVAL;
        if (second && type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB && bind_ticket(id))
            return -ESTALE;
    }
    command_count+=second ? 2 : 1;
    if (second || outstanding) {
        unsigned first=scanout ? sizeof(*resp) + sizeof(struct wsx_opaque_reply) :
            type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            sizeof(struct virtio_gpu_resp_map_info) : sizeof(*resp);
        if ((!scanout && !control_lane(cmd)) || in->len!=first) return -EINVAL;
        size=control_exchange(vq,v,len,second);
        if (size<0 || size!=first+(second ? other->len : 0)) return -EPROTO;
        resp=(void *)packet;
        if ((resp->type!=(scanout ? cpu_to_le32(WSX_OPAQUE_RESPONSE) :
            type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ?
            VIRTIO_GPU_RESP_OK_MAP_INFO : VIRTIO_GPU_RESP_OK_NODATA) &&
            !(type==VIRTIO_GPU_CMD_RESOURCE_FLUSH && resp->type==VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER)) ||
            resp->flags || resp->ctx_id!=cmd->ctx_id || resp->fence_id!=cmd->fence_id ||
            resp->ring_idx!=cmd->ring_idx) return -EPROTO;
        if (second) {
            struct virtio_gpu_ctrl_hdr *next=phys_to_virt(v->desc[pair->head].addr);
            struct virtio_gpu_ctrl_hdr *reply=(void *)(packet+first);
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
        size=unpack(exchange(len));
    }
    if (size<(int)sizeof(*resp) || size>in->len || size>sizeof(packet))
        return -EPROTO;
    if ((type==VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB ||
         (second && type==VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB)) &&
        (!find_ticket(id) || !READ_ONCE(find_ticket(id)->allocation))) return -ESTALE;
	resp=phys_to_virt(in->addr);
	memset(resp,0,in->len);
	memcpy(resp,packet,size);
	pr_debug("D1 cmd=%x response=%x id=%u\n",type,resp->type,id);
	if (resp->type==VIRTIO_GPU_RESP_OK_NODATA && type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB)
		find_ticket(id)->unmap=true;
	if (second) {
        /* CREATE+MAP never needs an intermediate pending-map entry. */
        if (type==VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB) find_ticket(id)->unref=true;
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
		find_ticket(id)->unref=true;
	if (confirm_batch()) return -ESTALE;
	return size;
}
/* Private seqpacket envelope. A slot can be reused as soon as its exact
 * reply arrives. The virtqueue head remains pinned until safe publication. */
struct submit_tag { u32 magic, slot; u64 serial; };
struct submission {
    struct virtio_gpu_ctrl_hdr request;
    struct vring_desc *response;
    u64 serial;
    unsigned long deadline;
    u16 head;
    bool ready;
};
static struct submission submitted[64]; /* matches VIRTIO_MSG_GET_VQUEUE */
static struct submission *inflight[SFS_DEPTH];
static DECLARE_WAIT_QUEUE_HEAD(progress);

static unsigned free_slot(unsigned size)
{
    if (READ_ONCE(short_window) && size<=SFS_SHORT_REQUEST) {
        for (unsigned i=SFS_FULL_DEPTH;i<SFS_DEPTH;i++) if (!inflight[i]) return i;
    }
    for (unsigned i=0;i<SFS_FULL_DEPTH;i++) if (!inflight[i]) return i;
    return SFS_DEPTH;
}

static bool outstanding(void)
{
    for (unsigned i=0;i<SFS_DEPTH;i++) if (inflight[i]) return true;
    return false;
}

static int socket_progress(wait_queue_entry_t *entry, unsigned mode, int flags, void *key)
{
    wake_up_all(&progress);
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

static bool same_timeline(const struct submission *a,const struct submission *b)
{
    u32 x=le32_to_cpu(a->request.flags), y=le32_to_cpu(b->request.flags);

    if (!(x&y&VIRTIO_GPU_FLAG_FENCE)) return false;
    if ((x^y)&VIRTIO_GPU_FLAG_INFO_RING_IDX) return false;
    return !(x&VIRTIO_GPU_FLAG_INFO_RING_IDX) ||
        (a->request.ctx_id==b->request.ctx_id && a->request.ring_idx==b->request.ring_idx);
}

/* virtio_gpu_fence_event_process also signals older fences on this timeline.
 * Never let that happen before their own callbacks. Other timelines and
 * unfenced commands can complete immediately. */
static void publish_ready(struct virtqueue *vq,const struct vring *v)
{
    for (;;) {
        struct submission *next=NULL;
        for (unsigned i=0;i<v->num;i++) {
            struct submission *s=&submitted[i];
            if (!s->response || !s->ready || (next && s->serial>=next->serial)) continue;
            bool blocked=false;
            for (unsigned j=0;j<SFS_DEPTH;j++) {
                struct submission *older=inflight[j];
                if (older && older->serial<s->serial && same_timeline(older,s)) {
                    blocked=true;
                    break;
                }
            }
            if (blocked) continue;
            next=s;
        }
        if (!next) return;
        next->response=NULL;
        publish_head(vq,v,next->head,sizeof(next->request));
    }
}

static int send_submit(const struct vring *v,u16 head)
{
    unsigned slot;
    struct submit_tag tag={SFS_SUBMIT,0,command_count+1};
    struct submission *s=&submitted[head];
    struct vring_desc *out;
    struct msghdr msg={.msg_flags=MSG_NOSIGNAL};
    struct kvec io[2];
    int len=copy_request(v,head,packet,&out);

    if (len<(int)sizeof(struct virtio_gpu_cmd_submit) || out->len!=sizeof(s->request))
        return -EINVAL;
    slot=free_slot(len);
    if (slot==SFS_DEPTH) return -EAGAIN;
    tag.slot=slot;
    memcpy(&s->request,packet,sizeof(s->request));
    if (le32_to_cpu(s->request.type)!=VIRTIO_GPU_CMD_SUBMIT_3D) return -EINVAL;
    io[0]=(struct kvec){&tag,sizeof(tag)};
    io[1]=(struct kvec){packet,len};
    if (kernel_sendmsg(channel,&msg,io,2,sizeof(tag)+len)!=(int)sizeof(tag)+len)
        return -EIO;
    s->response=out;
    s->head=head;
    s->serial=++command_count;
    s->deadline=jiffies+15*HZ;
    s->ready=false;
    inflight[slot]=s;
    return 0;
}

static int reap_submit(struct virtqueue *vq,const struct vring *v,int bytes)
{
    struct submit_tag tag;
    struct virtio_gpu_ctrl_hdr reply;
    struct submission *s;

    if (bytes!=sizeof(tag)+sizeof(reply)) return -EPROTO;
    memcpy(&tag,packet,sizeof(tag));
    if (tag.magic!=SFS_SUBMIT || tag.slot>=SFS_DEPTH) return -EPROTO;
    s=inflight[tag.slot];
    if (!s || tag.serial!=s->serial) return -ESTALE;
    memcpy(&reply,packet+sizeof(tag),sizeof(reply));
    if (le32_to_cpu(reply.type)!=VIRTIO_GPU_RESP_OK_NODATA ||
        reply.flags!=s->request.flags || reply.fence_id!=s->request.fence_id ||
        reply.ctx_id!=s->request.ctx_id || reply.ring_idx!=s->request.ring_idx)
        return -EPROTO;
    memcpy(phys_to_virt(s->response->addr),&reply,sizeof(reply));
    s->ready=true;
    inflight[tag.slot]=NULL;
    publish_ready(vq,v);
    return 0;
}

/* Sleep on either source of progress. Waiting solely in kernel_recvmsg
 * would strand a later virtqueue kick behind the oldest GPU fence. */
static int wait_progress(struct virtqueue *vq,const struct vring *v,u16 next,bool refill)
{
    struct sock *sk=channel->sk;
    wait_queue_entry_t wake;
    long timeout=15*HZ;
    bool expired=false;
    long result;

    for (unsigned i=0;i<SFS_DEPTH;i++) {
        if (!inflight[i]) continue;
        long left=(long)(inflight[i]->deadline-jiffies);
        if (left<=0) expired=true;
        timeout=min(timeout,left);
    }
    if (expired) return -ETIMEDOUT;
    init_waitqueue_func_entry(&wake,socket_progress);
    add_wait_queue(sk_sleep(sk),&wake);
    result=wait_event_timeout(progress,
        !skb_queue_empty_lockless(&sk->sk_receive_queue) ||
        READ_ONCE(sk->sk_shutdown) || READ_ONCE(sk->sk_err) ||
        (refill && next!=READ_ONCE(v->avail->idx)),timeout);
    remove_wait_queue(sk_sleep(sk),&wake);
    if (!result) return -ETIMEDOUT;
    if (!skb_queue_empty_lockless(&sk->sk_receive_queue)) return reap_submit(vq,v,receive_reply());
    return READ_ONCE(sk->sk_shutdown) || READ_ONCE(sk->sk_err) ? -EIO : 0;
}

static void serve(struct work_struct *work)
{
    struct virtqueue *vq=control;
    const struct vring *v=virtqueue_get_vring(vq);
    u16 next=v->used->idx;

    if (WARN_ON_ONCE(v->num>ARRAY_SIZE(submitted))) return;
    while (next!=READ_ONCE(v->avail->idx) || outstanding()) {
        bool pending=outstanding();
        bool available=next!=READ_ONCE(v->avail->idx);
        int ret=0;

        if (available) {
            struct virtio_gpu_ctrl_hdr *cmd;
            u16 head;
            bool scanout = false;

            virtio_rmb(true);
            head=v->avail->ring[next%v->num];
            if (head>=v->num || submitted[head].response ||
                v->desc[head].len<sizeof(*cmd)) {
                ret=-EINVAL;
            } else {
                cmd=phys_to_virt(v->desc[head].addr);
                if (le32_to_cpu(cmd->type)==VIRTIO_GPU_CMD_SUBMIT_3D && !fault) {
                    ret=send_submit(v,head);
                    if (!ret) { next++; continue; }
                    if (ret==-EAGAIN) ret=0;
                } else if (!pending || control_lane(cmd) ||
                           (le32_to_cpu(cmd->type)==WSX_OPAQUE_COMMAND &&
                            (scanout=scanout_control(v,head)))) {
                    struct paired_control pair={.head=v->num};
                    if ((u16)(READ_ONCE(v->avail->idx)-next)>1) {
                        u16 candidate;
                        virtio_rmb(true);
                        candidate=v->avail->ring[(u16)(next+1)%v->num];
                        if (candidate<v->num && candidate!=head && !submitted[candidate].response)
                            pair.head=candidate;
                    }
                    ret=fault ? -EIO : bridge(vq,v,head,pending,scanout,&pair);
                    if (ret>=0) {
                        next+=pair.size ? 2 : 1;
                        publish_head(vq,v,head,ret);
                        if (pair.size) publish_head(vq,v,pair.head,pair.size);
                        continue;
                    }
                }
            }
        }
        if (!ret) ret=wait_progress(vq,v,next,!available);
        if (!ret) continue;
        if (!fault) {
            pr_err("D1 bridge failed %d seq=%llu\\n",ret,command_count);
            fault=true;
            wsx_disconnect(&dev);
        }
        memset(inflight,0,sizeof(inflight));
        for (unsigned i=0;i<v->num;i++) {
            if (!submitted[i].response) continue;
            submitted[i].response=NULL;
            ret=d1_failed_response(v,i);
            if (ret<0) return;
            publish_head(vq,v,i,ret);
        }
        while (next!=READ_ONCE(v->avail->idx)) {
            u16 head;
            virtio_rmb(true);
            head=v->avail->ring[next++%v->num];
            ret=d1_failed_response(v,head);
            if (ret<0) return;
            publish_head(vq,v,head,ret);
        }
    }
}
static void sync_worker(struct virtio_msg_device *d) { flush_work(&worker); }
static int transfer(struct virtio_msg_device *d, struct virtio_msg *q, struct virtio_msg *r)
{
	void *in = virtio_msg_payload(q), *out;
	u32 idx;
	if (!r) {
		struct virtqueue *vq;
		if (q->msg_id != VIRTIO_MSG_EVENT_AVAIL)
			return -EINVAL;
		list_for_each_entry(vq,&d->vdev.vqs,list)
			if (vq->index == 0)
				{ control=vq; wake_up_all(&progress); schedule_work(&worker); }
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
		       (d1_opaque ? BIT_ULL(WSX_OPAQUE_FEATURE) | BIT_ULL(WSX_IMPLICIT_SCANOUT_FEATURE) : 0) |
               BIT_ULL(VIRTIO_GPU_F_CONTEXT_INIT) | BIT_ULL(VIRTIO_GPU_F_RESOURCE_BLOB)},sizeof(u64));
		break;
	case VIRTIO_MSG_GET_CONFIG:
        if (((struct get_config *)in)->offset==8 || ((struct get_config *)in)->offset==12)
            ((struct get_config_resp *)out)->config[0]=1;
        ((struct get_config_resp *)out)->offset=((struct get_config *)in)->offset;
        ((struct get_config_resp *)out)->size=((struct get_config *)in)->size;
		break;
	case VIRTIO_MSG_SET_DEVICE_STATUS:
		status=((struct set_device_status *)in)->status;
		fallthrough;
	case VIRTIO_MSG_GET_DEVICE_STATUS:
		((struct get_device_status_resp *)out)->status=status;
		break;
	case VIRTIO_MSG_SET_VQUEUE:
	case VIRTIO_MSG_GET_VQUEUE:
		idx=((struct get_vqueue *)in)->index;
		if (idx>=2)
			return -EINVAL;
		if (q->msg_id == VIRTIO_MSG_SET_VQUEUE) {
			memcpy(&queues[idx],in,sizeof(struct set_vqueue));
			queues[idx].reserved=1;
		}
		queues[idx].index=idx;
		queues[idx].max_size=64;
		memcpy(out,&queues[idx],sizeof(queues[idx]));
		break;
	}
	return 0;
}
static struct virtio_msg_ops ops={.synchronize_cbs=sync_worker,.bus_info=info,.transfer=transfer,.release=release};
static struct pid *client, *seat, *render_pid;
static DEFINE_MUTEX(serial);
static bool attempted, active, stopping, retained;
static struct file *owner;
static char instance_hex[33];
static bool session_mode;
module_param(session_mode, bool, 0444);
MODULE_INFO(wsx_sectionfs_abi, "1");
static struct file *session_file;
static bool session_used;
static struct pid __rcu *session_root;
static kuid_t desktop_uid;
static struct cgroup_namespace *session_ns;
static char manager_path[96];

/* Use the registering service's namespace, never a caller-selected root.
 * kernfs_path_from_node is safe under RCU. cgroup_path_ns takes a mutex.
 * Match the desktop user's service or application unit, never a login scope. */
static bool desktop_user_unit(struct pid *root)
{
	struct cgroup *group, *base;
	char path[512], *unit, *part;
	int len;

	if (ns_of_pid(root) != ns_of_pid(task_tgid(current)) ||
	    !uid_eq(current_euid(), desktop_uid))
		return false;
	group = task_dfl_cgroup(current);
	base = session_ns->root_cset->dfl_cgrp;
	len = kernfs_path_from_node(group->kn, base->kn, path, sizeof(path));
	if (len <= 0 || len >= sizeof(path) || !str_has_prefix(path, manager_path))
		return false;
	unit = path + strlen(manager_path);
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
static bool session_admit(bool render)
{
	struct task_struct *task = current;
	struct pid *root;
	bool allowed = false;

	rcu_read_lock();
	root = rcu_dereference(session_root);
	if (root && (uid_eq(current_euid(), desktop_uid) ||
		     uid_eq(current_euid(), GLOBAL_ROOT_UID))) {
		for (unsigned int depth = 0; depth < 128; depth++) {
			struct task_struct *parent;

			if (task_tgid(task) == root) {
				allowed = true;
				break;
			}
			parent = rcu_dereference(task->real_parent);
			if (!parent || parent == task)
				break;
			task = parent;
		}
	}
	if (!allowed && root && render)
		allowed = desktop_user_unit(root);
	rcu_read_unlock();
	return allowed;
}

static void revoke_session(void)
{
	struct pid *root = rcu_replace_pointer(session_root, NULL,
					      lockdep_is_held(&serial));
	session_file = NULL;
	if (root) {
		synchronize_rcu();
		put_cgroup_ns(session_ns);
		put_pid(root);
	}
}

struct session_request { char instance[32]; u32 uid; };

struct start { int sock, queue, pid; };
struct binding { u32 id; int fd; u64 allocation; };
static int start(struct start a)
{
	struct file *f;
	struct wsx_window *w;
	int ret;

	client=find_get_pid(a.pid);
	if (!client)
		return -ESRCH;
	channel=sockfd_lookup(a.sock,&ret);
	if (!channel)
		goto pid;
	ret=-EINVAL;
	if (channel->type!=SOCK_SEQPACKET || channel->ops->family!=AF_UNIX)
		goto sock;
	carrier=root_device_register("wsx-d1-native");
	if (IS_ERR(carrier)) {
		ret=PTR_ERR(carrier);
		goto sock;
	}
	ret=wsx_msg_parent_open(&parent,carrier);
	if (ret)
		goto drop;
	dev.ops=&ops;
	dev.dev_id=1;
	dev.vdev.dev.parent=&parent.platform.dev;
	f=fget(a.queue);
	ret=-EBADF;
	if (!f)
		goto drop;
	ret=wsx_attach(&dev,f,0);
	fput(f);
	if (ret)
		goto drop;
	ret=virtio_msg_register(&dev);
	if (!ret) {
		w=(struct wsx_window *)wsx_lookup(&dev.vdev);
		if (w && dev.vdev.dev.driver) {
			if (session_mode) WRITE_ONCE(w->admit, session_admit);
			WRITE_ONCE(w->client,client); WRITE_ONCE(w->seat,seat); WRITE_ONCE(w->render_pid,render_pid);
			active=true;
			return 0;
		}
		virtio_msg_unregister(&dev);
		wait_for_completion(&done);
		ret=-ENODEV;
	}
	wsx_disconnect(&dev);
	wsx_detach(&dev,0);
drop:
	wsx_msg_parent_retire(&parent);
	wsx_msg_parent_wait(&parent);
	root_device_unregister(carrier);
sock:
	sockfd_put(channel);
pid:
	put_pid(client);
	return ret;
}
static int stop(void)
{
	int result=0;
	struct wsx_window *w;

	lockdep_assert_held(&serial);
	if (stopping)
		return -EBUSY;
	stopping = true;
	w = (struct wsx_window *)wsx_lookup(&dev.vdev);

	revoke_session();
	WRITE_ONCE(w->client,NULL); WRITE_ONCE(w->seat,NULL); WRITE_ONCE(w->render_pid,NULL);
	/* The worker may need the owner's binding ioctl before it can
	 * finish a MAP. Keep that path open through device removal.
	 * attempted and stopping exclude new starts, sessions and stops.
	 */
	mutex_unlock(&serial);
	flush_work(&worker);
	virtio_msg_unregister(&dev);
	wait_for_completion(&done);
	flush_work(&worker);
	mutex_lock(&serial);
	packet[0]=1;
	if (fault || unpack(exchange(1))!=1 || packet[0]!=2 || confirm_batch()) {
		pr_err("D1 missing host drain\n");
		result=-EIO;
	}
	wsx_disconnect(&dev);
	if (wsx_detach(&dev,0)) {
        bool rundown=true;
        for (unsigned i=0;i<ARRAY_SIZE(tickets);i++)
            if (tickets[i].id && (!tickets[i].unmap || !tickets[i].unref)) rundown=false;
        if ((rundown || fault) && !d1_abandon(&dev)) {
            pr_notice("D1 abandoned closed session without retirement ACK\n");
            result=-EIO;
        } else {
		pr_err("D1 outstanding leases, retain modules\n");
		__module_get(THIS_MODULE);
		retained = true;
		result=-EBUSY; }
	}
	wsx_msg_parent_retire(&parent);
	wsx_msg_parent_wait(&parent);
	root_device_unregister(carrier);
	sockfd_put(channel);
	put_pid(client); put_pid(render_pid); put_pid(seat);
	active=false;
	return result;
}
static long dispatch(struct file *file,unsigned int cmd,unsigned long arg)
{
	struct start a;
	struct binding b;
	struct ticket *t;
	struct file *f;
	int ret;

	if (!capable(CAP_SYS_ADMIN)) return -EPERM;
	guard(mutex)(&serial);
	struct desktop_start { struct start gpu; int broker, renderer; };
    if (cmd==_IOW('D',1,struct desktop_start)) {
        struct desktop_start args;
        if (attempted) return -EBUSY;
        if (copy_from_user(&args,(void __user *)arg,sizeof(args))) return -EFAULT;
        if (args.broker<=0 || args.broker==args.gpu.pid) return -EINVAL;
        seat=find_get_pid(args.broker);
        if (!seat) return -ESRCH;
        if (args.renderer) {
            if (args.renderer<=0 || args.renderer==args.broker || args.renderer==args.gpu.pid) {
                put_pid(seat);
                return -EINVAL;
            }
            render_pid=find_get_pid(args.renderer);
            if (!render_pid) { put_pid(seat); return -ESRCH; }
        }
        attempted=true;
        owner=file;
        ret=start(args.gpu);
        if (ret) { put_pid(render_pid); put_pid(seat); }
        return ret;
    }
    if (cmd==_IOW('D',1,struct start)) {
		if (attempted) return -EBUSY;
		if (copy_from_user(&a,(void __user *)arg,sizeof(a))) return -EFAULT;
		attempted=true;
		owner=file;
		return start(a);
	}
	if (cmd == _IOW('D', 4, struct session_request)) {
		struct session_request req;

		if (!session_mode || !active || stopping || session_used || file == owner ||
		    ns_of_pid(client) != ns_of_pid(task_tgid(current)))
			return -EPERM;
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (!req.uid || !instance_hex[0] || memcmp(instance_hex, req.instance, 32))
			return -EINVAL;
		desktop_uid = make_kuid(current_user_ns(), req.uid);
		if (!uid_valid(desktop_uid))
			return -EINVAL;
		session_ns = current->nsproxy->cgroup_ns;
		get_cgroup_ns(session_ns);
		snprintf(manager_path, sizeof(manager_path),
			 "/user.slice/user-%u.slice/user@%u.service/", req.uid, req.uid);
		session_used = true;
		session_file = file;
		rcu_assign_pointer(session_root, get_pid(task_tgid(current)));
		return 0;
	}
	if (cmd == _IOW('D', 5, char[32])) {
		char instance[32];

		if (!session_mode || active || !stopping || !retained)
			return -EBUSY;
		if (copy_from_user(instance, (void __user *)arg, sizeof(instance)))
			return -EFAULT;
		if (!instance_hex[0] || memcmp(instance_hex, instance, sizeof(instance)))
			return -ESTALE;
		/* The device is unregistered and the worker is joined. Late GEM
		 * references must close before the dead window can be discarded.
		 * This ioctl supplies no host retirement acknowledgements.
		 */
		ret = d1_abandon(&dev);
		if (ret)
			return ret;
		retained = false;
		module_put(THIS_MODULE);
		return 0;
	}
	if (!active || file!=owner) return -EINVAL;
	if (cmd==_IOW('D',2,struct binding)) {
		if (copy_from_user(&b,(void __user *)arg,sizeof(b))) return -EFAULT;
		t=find_ticket(b.id);
		if (!b.id || !b.allocation || !t || t->allocation) return -EINVAL;
		f=fget(b.fd);
		if (!f) return -EBADF;
		ret=d1_publish(&dev,t->token,b.id,f);
		if (!ret) t->allocation=b.allocation;
		fput(f);
		return ret;
	}
	if (cmd==_IO('D',3)) return stop();
	return -ENOTTY;
}
static int closed(struct inode *inode,struct file *file)
{
	guard(mutex)(&serial);
	if (file == session_file) revoke_session();
	if (active && owner==file) stop();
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

MODULE_DESCRIPTION("WSX native dynamic SectionFs DRM test owner");


module_param_string(wsx_sectionfs_instance, instance_hex, sizeof(instance_hex), 0444);
