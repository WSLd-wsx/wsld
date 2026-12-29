/* SPDX-License-Identifier: MIT */
#ifndef WSX_CPU_H
#define WSX_CPU_H
#include <linux/types.h>

/* Private to the per-device upload worker. No change to application DRM ABI. */
#define WSX_CPU_FLUSH_COUNT 0x57535803U
#define WSX_CPU_REGISTER 1
#define WSX_CPU_WAIT 2
#define WSX_CPU_COPY 3
#define WSX_CPU_PUBLISH 4
#define WSX_CPU_FAIL 5
#define WSX_CPU_RETIRE 6
struct drm_wsx_cpu {
	__u32 version, op, width, height, format, handle;
	__aligned_u64 serial, pixels, size;
};
#define DRM_VIRTGPU_WSX_CPU 0x10
#define DRM_IOCTL_VIRTGPU_WSX_CPU DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_WSX_CPU, struct drm_wsx_cpu)
#endif
