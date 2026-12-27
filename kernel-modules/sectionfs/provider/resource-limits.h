/* SPDX-License-Identifier: MIT */
#pragma once

/* A drain can retire every mapped ticket in a single reply. */
#define SFS_MAPPING_LIMIT 512

/* QEMU Venus hostmem example. This is a logical address space, not a
 * physical VRAM reservation. Vulkan allocations must also fit the live
 * window when mapped. Protocol SHM has a separate allocation budget. */
#define SFS_WINDOW_BYTES (8ULL << 30)
#define SFS_SHM_BYTES (16ULL << 20)
#define SFS_BLOB_LIMIT(id) ((id) ? SFS_WINDOW_BYTES : SFS_SHM_BYTES)
