// SPDX-License-Identifier: GPL-2.0
// Model the last file release while the control queue can still accept work.
#include <assert.h>
#include <stdbool.h>
#include <string.h>

struct window { bool admit; };
struct virtio_gpu_device {
    bool wsx_query_only;
    struct window *wsx_window;
    struct { int dequeue_work; } ctrlq;
    int obj_free_work;
};
struct drm_device { struct virtio_gpu_device *dev_private; int open_count; };
struct virtio_device { struct drm_device *priv; };
static char trace[40];
static unsigned events;
static int close_after, polls;
static void record(char c) {
    assert(events + 1 < sizeof(trace));
    trace[events++] = c;
    trace[events] = 0;
}

static int atomic_read(int *opens) {
    if (++polls == close_after) {
        record('C');
        *opens = 0;
    }
    return *opens;
}

#define READ_ONCE(x) (x)
#define read_poll_timeout(op, value, ready, delay, timeout, first, ptr) \
    (assert((delay) > 0 && (timeout) > (delay) && (timeout) <= 3000000 && !(first)), \
     (value) = op(ptr), (ready) ? 0 : ((value) = op(ptr), (ready) ? 0 : -1))
#define drm_warn(dev, msg, count) do { assert((count) > 0); record('W'); } while (0)
#define virtio_gpu_wsx_cancel_queries(gpu) record('Q')
#define virtio_gpu_notify(gpu) record('N')
#define virtio_synchronize_cbs(vdev) record('S')
#define flush_work(work) record(*(work) == 1 ? 'D' : 'F')
#define drm_dev_unplug(dev) record('U')
#define drm_core_check_feature(dev, feature) true
#define drm_atomic_helper_shutdown(dev) record('A')
#define virtio_gpu_deinit(dev) record('X')
#define drm_dev_put(dev) record('P')

/* DRIVER_REMOVE */

static void check(bool query, bool managed, int opens, int release, const char *expected) {
    struct window window = {.admit = managed};
    struct virtio_gpu_device gpu = {.wsx_query_only = query, .wsx_window = &window,
                                    .ctrlq = {.dequeue_work = 1}};
    struct drm_device dev = {.dev_private = &gpu, .open_count = opens};
    struct virtio_device vdev = {.priv = &dev};
    events = polls = 0;
    close_after = release;
    virtio_gpu_remove(&vdev);
    assert(strcmp(trace, expected) == 0);
}
int main(void) {
    check(false, true, 1, 2, "CNSDFUAXP");
    check(false, true, 0, 0, "NSDFUAXP");
    check(false, true, 2, 0, "WNSDFUAXP");
    check(false, false, 1, 2, "UAXP");
    check(true, true, 1, 2, "QUAXP");
    return 0;
}
