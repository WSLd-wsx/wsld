// SPDX-License-Identifier: GPL-2.0
struct submit_tag { u32 magic, slot; u64 serial; };

/* Only the local seqpacket leg needs segmentation. Descriptor boundaries
 * are independent of socket buffer limits. No intermediate GPU kicks. */
static int send_large(struct socket *channel, struct kvec *vec, const struct submit_tag *tag,struct kvec *src,unsigned count)
{
    const unsigned header=sizeof(struct virtio_gpu_cmd_submit);
    struct submit_tag part={SFS_LARGE,0,tag->serial};
    struct submit_cursor cursor={.offset=header};
    struct msghdr msg={.msg_flags=MSG_NOSIGNAL};
    unsigned limit=READ_ONCE(channel->sk->sk_sndbuf)/2;
    unsigned bytes=sizeof(part)+header;

    vec[0]=(struct kvec){&part,sizeof(part)};
    vec[1]=(struct kvec){src[0].iov_base,header};
    if (limit<bytes || kernel_sendmsg(channel,&msg,vec,2,bytes)!=(int)bytes) return -EIO;
    limit-=sizeof(part);
    part.magic=SFS_PART;
    // The second word is the exact payload offset for continuation records.
    for (;;) {
        unsigned used;
        unsigned n=submit_chunk(src,count,&cursor,vec+1,UIO_MAXIOV-1,limit,&used);
        if (!n) break;
        bytes=sizeof(part)+n;
        if (kernel_sendmsg(channel,&msg,vec,used+1,bytes)!=(int)bytes) return -EIO;
        part.slot+=n;
    }
    return 0;
}

static int send_vectors(struct socket *channel, struct kvec *vec, struct submit_tag *tag,struct kvec *io,unsigned count,int len,unsigned char *scratch)
{
    struct msghdr msg={.msg_flags=MSG_NOSIGNAL};
    if (len>4096)
        return tag->slot ? -EINVAL : send_large(channel,vec,tag,io+1,count);
    /* One seqpacket must fit the socket vector limit including the tag.
     * Reuse the validated slices even for extremely fragmented requests. */
    if (count+1>UIO_MAXIOV) {
        unsigned pos=0;
        for (unsigned i=1;i<=count;i++) {
            memcpy(scratch+pos,io[i].iov_base,io[i].iov_len);
            pos+=io[i].iov_len;
        }
        io[1]=(struct kvec){scratch,pos};
        count=1;
    }
    io[0]=(struct kvec){tag,sizeof(*tag)};
    if (kernel_sendmsg(channel,&msg,io,count+1,sizeof(*tag)+len)!=(int)sizeof(*tag)+len)
        return -EIO;
    return 0;
}
