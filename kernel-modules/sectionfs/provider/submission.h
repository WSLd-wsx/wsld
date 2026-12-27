// SPDX-License-Identifier: GPL-2.0
/* Per-device state owned solely by the virtqueue worker. */
#define SFS_FULL_DEPTH 4
#define SFS_DEPTH 12
#define SFS_SHORT_REQUEST 128
struct submission {
    struct virtio_gpu_ctrl_hdr request;
    struct vring_desc *response;
    u64 serial;
    unsigned long deadline;
    u16 head;
    struct submission *next_ready;
};
struct submit_state {
    struct submission submitted[SFS_CTRL_DESCRIPTORS]; /* matches VIRTIO_MSG_GET_VQUEUE */
    struct submission *inflight[SFS_DEPTH];
    struct submission *held;
};

static unsigned free_slot(struct submit_state *state, unsigned size)
{
    // Slot zero alone has a large payload area. Prefer ordinary slots
    // for small work, without reserving idle capacity under pressure.
    if (size>4096) return state->inflight[0] ? SFS_DEPTH : 0;
    if (READ_ONCE(short_window) && size<=SFS_SHORT_REQUEST) {
        for (unsigned i=SFS_FULL_DEPTH;i<SFS_DEPTH;i++) if (!state->inflight[i]) return i;
    }
    for (unsigned i=1;i<SFS_FULL_DEPTH;i++) if (!state->inflight[i]) return i;
    return state->inflight[0] ? SFS_DEPTH : 0;
}

static bool same_timeline(const struct submission *a,const struct submission *b)
{
    u32 x=le32_to_cpu(a->request.flags), y=le32_to_cpu(b->request.flags);

    if (!(x&y&VIRTIO_GPU_FLAG_FENCE)) return false;
    if ((x^y)&VIRTIO_GPU_FLAG_INFO_RING_IDX) return false;
    return !(x&VIRTIO_GPU_FLAG_INFO_RING_IDX) ||
        (a->request.ctx_id==b->request.ctx_id && a->request.ring_idx==b->request.ring_idx);
}

/* The caller has removed the verified reply from inflight. Linux may
 * signal earlier fences implicitly, so hold later replies until every
 * preceding descriptor on the same timeline has its own verified reply.
 * The list uses the pinned descriptors themselves and is bounded by the
 * guest ring size. No ring walk is needed for an in-order completion. */
static struct submission *release_prefix(struct submit_state *state, struct submission *s)
{
    struct submission **link=&state->held, **tail=&s->next_ready;
    u64 stop=0;

    s->next_ready=NULL;
    if (!(le32_to_cpu(s->request.flags)&VIRTIO_GPU_FLAG_FENCE)) return s;
    for (unsigned i=0;i<SFS_DEPTH;i++) {
        struct submission *other=state->inflight[i];
        if (!other || !same_timeline(other,s)) continue;
        if (other->serial<s->serial) {
            while (*link && (*link)->serial<s->serial) link=&(*link)->next_ready;
            s->next_ready=*link;
            *link=s;
            return NULL;
        }
        if (!stop || other->serial<stop) stop=other->serial;
    }
    while (*link && (!stop || (*link)->serial<stop)) {
        struct submission *item=*link;
        if (!same_timeline(item,s)) {
            link=&item->next_ready;
            continue;
        }
        *link=item->next_ready;
        *tail=item;
        tail=&item->next_ready;
    }
    *tail=NULL;
    return s;
}
