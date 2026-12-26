// SPDX-License-Identifier: GPL-2.0
/* The caller owns the published chain until the used entry is returned.
 * Borrow only during synchronous kernel_sendmsg. A split header is
 * gathered into caller-owned storage. Payload pages stay borrowed. */
/* QEMU VIRTIO_GPU_MAX_CMD_SUBMIT_SIZE applies to the payload only. */
#define SFS_SUBMIT_BYTES (SFS_MAX_PAYLOAD + sizeof(struct virtio_gpu_cmd_submit))
#define SFS_LARGE 0x35584653u
#define SFS_PART 0x36584653u
#define SFS_SUBMIT_IOV (SFS_CTRL_DESCRIPTORS-1) /* One writable reply. */
/* Only readable vectors contribute to bytes. Validate the complete
 * envelope before acquiring a slot or sending a partial record. */
static int submit_length_valid(unsigned declared,unsigned bytes)
{
    const unsigned header=sizeof(struct virtio_gpu_cmd_submit);
    return bytes>=header && bytes<=SFS_SUBMIT_BYTES &&
           declared==bytes-header && !(declared&3);
}

static unsigned submit_iov(const struct vring *v, u16 head, struct kvec *io,
                           struct vring_desc **response, unsigned *count,
                           struct virtio_gpu_cmd_submit *header)
{
    unsigned i=head, len=0;

    for (unsigned n=0; n<=SFS_SUBMIT_IOV && n<v->num && i<v->num; ++n) {
        struct vring_desc *d=&v->desc[i];

        if (d->flags==VRING_DESC_F_WRITE) {
            if (len<sizeof(*header) || d->len!=sizeof(header->hdr)) return 0;
            if (io[0].iov_len<sizeof(*header)) {
                /* The validated readable prefix covers the whole header.
                 * Reuse consumed vector slots, including when the last
                 * header fragment also carries the first payload bytes. */
                unsigned copied=0, j=0;
                while (copied<sizeof(*header)) {
                    unsigned take=sizeof(*header)-copied;
                    if (take>io[j].iov_len) take=io[j].iov_len;
                    memcpy((unsigned char *)header+copied,io[j].iov_base,take);
                    copied+=take;
                    io[j].iov_base=(unsigned char *)io[j].iov_base+take;
                    io[j].iov_len-=take;
                    if (!io[j].iov_len) j++;
                }
                if (j>1) memmove(io+1,io+j,(n-j)*sizeof(*io));
                io[0]=(struct kvec){header,sizeof(*header)};
                n=n-j+1;
            }
            *response=d;
            *count=n;
            return len;
        }
        if (n==SFS_SUBMIT_IOV || d->flags!=VRING_DESC_F_NEXT || !d->len ||
            d->len>SFS_SUBMIT_BYTES-len) return 0;
        io[n]=(struct kvec){phys_to_virt(d->addr),d->len};
        len+=d->len;
        i=d->next;
    }
    return 0;
}

/* Group borrowed page slices up to the socket's send budget. A chunk
 * may end in the middle of a descriptor. The original vectors stay intact. */
struct submit_cursor {
    unsigned index, offset;
};

static unsigned submit_chunk(const struct kvec *src,unsigned count,struct submit_cursor *cursor,
                             struct kvec *dst,unsigned capacity,unsigned limit,unsigned *used)
{
    unsigned bytes=0, n=0;
    while (cursor->index<count && n<capacity && bytes<limit) {
        const struct kvec *v=&src[cursor->index];
        if (cursor->offset==v->iov_len) {
            cursor->index++;
            cursor->offset=0;
            continue;
        }
        unsigned len=v->iov_len-cursor->offset;
        if (len>limit-bytes) len=limit-bytes;
        dst[n++]=(struct kvec){(unsigned char *)v->iov_base+cursor->offset,len};
        cursor->offset+=len;
        bytes+=len;
    }
    *used=n;
    return bytes;
}
