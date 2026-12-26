// SPDX-License-Identifier: MIT
#pragma once
/* QEMU VIRTIO_GPU_MAX_CMD_SUBMIT_SIZE limits the payload, not its header.
 * The direct split ring needs header + 1024 pages + response, rounded
 * up to a power of two. Linux can reduce this size during allocation. */
#define SFS_MAX_PAYLOAD (4u * 1024 * 1024)
#define SFS_CTRL_DESCRIPTORS 2048
static inline int wsx_submit_fits(unsigned bytes, unsigned descriptors)
{
    return bytes <= SFS_MAX_PAYLOAD && !(bytes & 3) &&
           2 + (bytes + PAGE_SIZE - 1) / PAGE_SIZE <= descriptors;
}
