// SPDX-License-Identifier: GPL-2.0
// Test the materialized WSX allocation branch without allocating large buffers.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

typedef uint32_t u32;
#define U32_MAX UINT32_MAX
#define PAGE_SIZE 4096u
#define PAGE_ALIGN(n) (((n) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define check_mul_overflow __builtin_mul_overflow
#define IS_ERR(p) (!(p))
#define PTR_ERR(p) (-ENOMEM)
#define gem_to_virtio_gpu_obj(p) (p)

struct object { uint64_t size; bool dumb; };
struct drm_gem_shmem_object { struct object base; };
struct request { u32 width, height, bpp, flags, handle, pitch; uint64_t size; };
static struct drm_gem_shmem_object storage;
static int allocations, refs, fault;

static struct drm_gem_shmem_object *drm_gem_shmem_create(int dev, uint64_t size)
{
    assert(dev == 1 && !refs && size && !(size % PAGE_SIZE));
    allocations++;
    if (fault == ENOMEM) return 0;
    storage.base = (struct object){size, false};
    refs++;
    return &storage;
}

static int drm_gem_handle_create(int file, struct object *obj, u32 *handle)
{
    assert(file == 2 && obj == &storage.base && obj->dumb && refs == 1);
    if (fault == ENOSPC) return -ENOSPC;
    *handle = 77;
    refs++;
    return 0;
}

static void drm_gem_object_put(struct object *obj)
{
    assert(obj == &storage.base && refs > 0);
    refs--;
}

static int create(struct request *args)
{
    struct { bool wsx_window; } device = {true}, *vgdev = &device;
    int dev = 1, file_priv = 2, ret;
    u32 pitch;
    /* DUMB_CREATE */
    return -ENOSYS;
}

int main(void)
{
    struct request invalid[] = {
        {.width=0, .height=1, .bpp=64}, {.width=1, .height=0, .bpp=64},
        {.width=1, .height=1, .bpp=64, .flags=1}, {.width=1, .height=1, .bpp=0},
        {.width=1, .height=1, .bpp=65}, {.width=UINT32_MAX / 8 + 1, .height=1, .bpp=64},
        {.width=65536, .height=8192, .bpp=64}, {.width=UINT32_MAX / 8, .height=1, .bpp=64},
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        assert(create(&invalid[i]) == -EINVAL && !allocations && !refs);
    unsigned bits[] = {8, 16, 24, 32, 64};
    for (unsigned i = 0; i < sizeof(bits) / sizeof(*bits); ++i) {
        struct request q = {.width=257, .height=129, .bpp=bits[i]};
        fault = ENOMEM;
        assert(create(&q) == -ENOMEM && !refs && !q.handle && !q.pitch && !q.size);
        fault = ENOSPC;
        assert(create(&q) == -ENOSPC && !refs && !q.handle && !q.pitch && !q.size);
        fault = 0;
        assert(!create(&q) && refs == 1 && q.handle == 77);
        assert(q.pitch == 257 * bits[i] / 8 && q.size == PAGE_ALIGN(q.pitch * 129));
        drm_gem_object_put(&storage.base);
    }
    struct request limit = {.width=65536, .height=8191, .bpp=64};
    assert(!create(&limit) && limit.size == 65536ULL * 8191 * 8);
    drm_gem_object_put(&storage.base);
    assert(!refs);
}
