// SPDX-License-Identifier: MIT
// Isolated, inactive WSX device only. Never request a master handover.
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <linux/sync_file.h>
#include <linux/dma-buf.h>
#include "pattern.h"
#include "kms-gate.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <virtgpu_drm.h>
#include "../../kernel-modules/sectionfs/provider/wsx-cpu.h"
#include "../../kernel-modules/reference-6.18/graphics-module/gpu/wsx-opaque-uapi.h"

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s line %d errno=%d\n", #expr, __LINE__, errno); \
    goto out; } } while (0)

static int count(int fd, uint32_t *value)
{
    struct drm_virtgpu_getparam param = {.param = WSX_CPU_FLUSH_COUNT, .value = (uintptr_t)value};
    return ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &param);
}

static int wait_flip(int fd, unsigned serial, uint32_t crtc)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    struct drm_event_vblank event;
    if (poll(&p, 1, 5000) != 1 || p.revents != POLLIN ||
        read(fd, &event, sizeof(event)) != sizeof(event)) return -1;
    return event.base.type == DRM_EVENT_FLIP_COMPLETE && event.base.length == sizeof(event) &&
           event.user_data == serial && event.crtc_id == crtc ? 0 : -1;
}

static uint32_t read_property(int fd, uint32_t object, uint32_t type, const char *name, uint64_t *value)
{
    drmModeObjectProperties *props = drmModeObjectGetProperties(fd, object, type);
    if (!props) return 0;
    uint32_t id = 0;
    for (uint32_t i = 0; i < props->count_props && !id; ++i) {
        drmModePropertyRes *prop = drmModeGetProperty(fd, props->props[i]);
        if (!prop) break;
        if (!strcmp(prop->name, name)) {
            id = prop->prop_id;
            if (value) *value = props->prop_values[i];
        }
        drmModeFreeProperty(prop);
    }
    drmModeFreeObjectProperties(props);
    return id;
}

static uint32_t property(int fd, uint32_t object, uint32_t type, const char *name)
{
    return read_property(fd, object, type, name, NULL);
}

/* Check the matrix advertised to a compositor, including the negative
 * cases. Packed 15/16/24-bit CPU formats have no tiled image contract. */
static const uint32_t rgb30_formats[] = {DRM_FORMAT_XRGB2101010, DRM_FORMAT_XBGR2101010,
                                         DRM_FORMAT_ABGR2101010, DRM_FORMAT_ARGB2101010};

static const uint32_t wide_formats[] = {DRM_FORMAT_XRGB16161616, DRM_FORMAT_XBGR16161616,
                                        DRM_FORMAT_ABGR16161616, DRM_FORMAT_ARGB16161616};

enum word_suite { WORD_NONE, WORD_4444, WORD_5551 };
static const uint32_t word_formats[][4] = {
    [WORD_4444] = {DRM_FORMAT_RGBX4444, DRM_FORMAT_BGRX4444, DRM_FORMAT_RGBA4444, DRM_FORMAT_BGRA4444},
    [WORD_5551] = {DRM_FORMAT_RGBX5551, DRM_FORMAT_BGRX5551, DRM_FORMAT_RGBA5551, DRM_FORMAT_BGRA5551},
};

static int primary_formats(int fd, int rgb30, int wide, enum word_suite word)
{
    static const uint32_t rgba[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
                                    DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888};
    static const uint32_t rgbx[] = {DRM_FORMAT_RGBX8888, DRM_FORMAT_RGBA8888,
                                    DRM_FORMAT_BGRX8888, DRM_FORMAT_BGRA8888};
    static const uint32_t packed[] = {DRM_FORMAT_XRGB1555, DRM_FORMAT_RGB565,
                                      DRM_FORMAT_RGB888, DRM_FORMAT_BGR888};
    drmModeFormatModifierIterator it = {0};
    drmModePlaneRes *planes = NULL;
    drmModePropertyBlobRes *blob = NULL;
    uint64_t blob_id = 0, type;
    unsigned linear = 0, egl = 0, opaque = 0, cpu = 0, deep = 0;
    unsigned word_linear = 0, deep_egl = 0, deep_opaque = 0, wide_linear = 0, rgbx_linear = 0;
    int rc = 1;
    CHECK(!drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1));
    planes = drmModeGetPlaneResources(fd);
    CHECK(planes);
    for (uint32_t i = 0; i < planes->count_planes; ++i) {
        uint32_t id = planes->planes[i];
        CHECK(read_property(fd, id, DRM_MODE_OBJECT_PLANE, "type", &type));
        if (type != DRM_PLANE_TYPE_PRIMARY) continue;
        CHECK(!blob_id && read_property(fd, id, DRM_MODE_OBJECT_PLANE, "IN_FORMATS", &blob_id));
        CHECK(blob_id && blob_id <= UINT32_MAX);
    }
    CHECK(blob_id);
    blob = drmModeGetPropertyBlob(fd, blob_id);
    CHECK(blob && blob->data && blob->length >= sizeof(struct drm_format_modifier_blob));
    while (drmModeFormatModifierBlobIterNext(blob, &it)) {
        for (unsigned i = 0; i < 4; ++i) {
            if (word && it.fmt == word_formats[word][i]) {
                CHECK(it.mod == DRM_FORMAT_MOD_LINEAR);
                word_linear |= 1u << i;
            }
            if (it.fmt == rgb30_formats[i]) {
                if (it.mod == DRM_FORMAT_MOD_LINEAR) deep |= 1u << i;
                else if (it.mod == WSX_OPAQUE_DRM_MODIFIER_EGL) deep_egl |= 1u << i;
                else if (it.mod == WSX_OPAQUE_DRM_MODIFIER) deep_opaque |= 1u << i;
                else CHECK(0);
            }
            if (it.fmt == rgbx[i]) {
                CHECK(it.mod == DRM_FORMAT_MOD_LINEAR);
                rgbx_linear |= 1u << i;
            }
            if (it.fmt == wide_formats[i]) {
                CHECK(it.mod == DRM_FORMAT_MOD_LINEAR);
                wide_linear |= 1u << i;
            }
            if (it.fmt == packed[i]) {
                CHECK(it.mod == DRM_FORMAT_MOD_LINEAR);
                cpu |= 1u << i;
            }
            if (it.fmt != rgba[i]) continue;
            if (it.mod == DRM_FORMAT_MOD_LINEAR) linear |= 1u << i;
            if (it.mod == WSX_OPAQUE_DRM_MODIFIER_EGL) egl |= 1u << i;
            if (it.mod == WSX_OPAQUE_DRM_MODIFIER) opaque |= 1u << i;
        }
    }
    CHECK(cpu == 15 && linear == 15 && egl == 15 && opaque == 15);
    CHECK(rgbx_linear == 15);
    CHECK(!wide || wide_linear == 15);
    CHECK(!word || word_linear == 15);
    CHECK(deep == (rgb30 ? 15u : 0u));
    CHECK(deep_egl == deep_opaque && (deep_egl == 0 || deep_egl == 15));
    rc = 0;
out:
    if (blob) drmModeFreePropertyBlob(blob);
    if (planes) drmModeFreePlaneResources(planes);
    return rc;
}

static int current_fb(int fd, uint32_t plane, uint32_t crtc, uint32_t fb)
{
    drmModePlane *p = drmModeGetPlane(fd, plane);
    if (!p) return 0;
    int matches = p->crtc_id == crtc && p->fb_id == fb;
    drmModeFreePlane(p);
    return matches;
}

static int atomic_mode(int fd, uint32_t connector, uint32_t crtc, uint32_t plane,
                       uint32_t fb, const drmModeModeInfo *mode, uint32_t before)
{
    int rc = 1;
    uint32_t blob = 0, after;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    drmModeCrtc *state = NULL;
    CHECK(req);
    if (mode) CHECK(!drmModeCreatePropertyBlob(fd, mode, sizeof(*mode), &blob));
    const struct {
        uint32_t object, type;
        const char *name;
        uint64_t value;
    } props[] = {
        {connector, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", mode ? crtc : 0},
        {crtc, DRM_MODE_OBJECT_CRTC, "MODE_ID", blob},
        {crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", !!mode},
        {plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", mode ? crtc : 0},
        {plane, DRM_MODE_OBJECT_PLANE, "FB_ID", mode ? fb : 0},
        {plane, DRM_MODE_OBJECT_PLANE, "SRC_X", 0},
        {plane, DRM_MODE_OBJECT_PLANE, "SRC_Y", 0},
        {plane, DRM_MODE_OBJECT_PLANE, "SRC_W", mode ? (uint64_t)mode->hdisplay << 16 : 0},
        {plane, DRM_MODE_OBJECT_PLANE, "SRC_H", mode ? (uint64_t)mode->vdisplay << 16 : 0},
        {plane, DRM_MODE_OBJECT_PLANE, "CRTC_X", 0},
        {plane, DRM_MODE_OBJECT_PLANE, "CRTC_Y", 0},
        {plane, DRM_MODE_OBJECT_PLANE, "CRTC_W", mode ? mode->hdisplay : 0},
        {plane, DRM_MODE_OBJECT_PLANE, "CRTC_H", mode ? mode->vdisplay : 0},
    };
    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); ++i) {
        uint32_t id = property(fd, props[i].object, props[i].type, props[i].name);
        CHECK(id && drmModeAtomicAddProperty(req, props[i].object, id, props[i].value) >= 0);
    }
    CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET, NULL));
    CHECK(current_fb(fd, plane, mode ? 0 : crtc, mode ? 0 : fb));
    CHECK(!count(fd, &after) && after == before);
    CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL));
    CHECK(current_fb(fd, plane, mode ? crtc : 0, mode ? fb : 0));
    state = drmModeGetCrtc(fd, crtc);
    CHECK(state && !!state->mode_valid == !!mode && state->buffer_id == (mode ? fb : 0));
    CHECK(!count(fd, &after) && after == before + !!mode);
    rc = 0;
out:
    if (state) drmModeFreeCrtc(state);
    if (blob && drmModeDestroyPropertyBlob(fd, blob)) rc = 1;
    if (req) drmModeAtomicFree(req);
    return rc;
}

static int fence_status(int fd, uint64_t *timestamp)
{
    struct sync_fence_info point = {0};
    struct sync_file_info info = {.num_fences = 1, .sync_fence_info = (uintptr_t)&point};
    if (ioctl(fd, SYNC_IOC_FILE_INFO, &info) || info.num_fences != 1 || info.status < 0)
        return -1;
    if (timestamp) *timestamp = point.timestamp_ns;
    return info.status;
}

/* Both FBs use fixed, already drawn offsets in this BO. Exercise a real
 * outstanding dependency without writing into a buffer still on screen. */
static int chained_flips(int fd, uint32_t crtc, uint32_t plane, const uint32_t fb[2],
                         uint32_t handle, uint32_t before, uint32_t buffer, uint32_t in,
                         uint32_t out_fence)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    int rc = -1, dma = -1, first = -1, second = -1, pending = 0;
    struct dma_buf_export_sync_file exported = {.flags = DMA_BUF_SYNC_READ, .fd = -1};
    CHECK(req);
    CHECK(!drmPrimeHandleToFD(fd, handle, DRM_CLOEXEC | DRM_RDWR, &dma));
    for (unsigned i = 0; i < 4; ++i) {
        unsigned serial = 43 + i * 2;
        uint32_t after;
        drmModeAtomicSetCursor(req, 0);
        CHECK(drmModeAtomicAddProperty(req, plane, buffer, fb[1]) >= 0);
        CHECK(drmModeAtomicAddProperty(req, crtc, out_fence, (uintptr_t)&first) >= 0);
        CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
                                   (void *)(uintptr_t)serial));
        CHECK(first >= 0);
        struct dma_buf_import_sync_file import = {.flags = DMA_BUF_SYNC_WRITE, .fd = first};
        CHECK(!ioctl(dma, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import));
        CHECK(!ioctl(dma, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exported) && exported.fd >= 0);
        drmModeAtomicSetCursor(req, 0);
        CHECK(drmModeAtomicAddProperty(req, plane, buffer, fb[0]) >= 0);
        CHECK(drmModeAtomicAddProperty(req, plane, in, exported.fd) >= 0);
        CHECK(drmModeAtomicAddProperty(req, crtc, out_fence, (uintptr_t)&second) >= 0);
        struct pollfd readback = {.fd = dma, .events = POLLIN};
        int ready = poll(&readback, 1, 0);
        CHECK(ready == 0 || (ready == 1 && readback.revents == POLLIN));
        int status = fence_status(exported.fd, NULL);
        CHECK(status >= 0 && (!ready || status == 1));
        CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_PAGE_FLIP_EVENT,
                                   (void *)(uintptr_t)(serial + 1)));
        CHECK(second >= 0);
        CHECK(!wait_flip(fd, serial, crtc) && !wait_flip(fd, serial + 1, crtc));
        uint64_t start, end, copy;
        CHECK(fence_status(first, &start) == 1 && fence_status(second, &end) == 1);
        CHECK(start && end >= start && fence_status(exported.fd, &copy) == 1);
        if (!status) {
            CHECK(copy == start);
            ++pending;
        }
        CHECK(poll(&readback, 1, 5000) == 1 && readback.revents == POLLIN);
        CHECK(current_fb(fd, plane, crtc, fb[0]));
        CHECK(!count(fd, &after) && after == before + 2 * (i + 1));
        close(first);
        close(second);
        close(exported.fd);
        first = second = exported.fd = -1;
    }
    rc = pending;
out:
    if (first >= 0) close(first);
    if (second >= 0) close(second);
    if (exported.fd >= 0) close(exported.fd);
    if (dma >= 0) close(dma);
    if (req) drmModeAtomicFree(req);
    return rc;
}

/* Leave each dependency pending until the nonblocking ioctl has returned.
 * Write only the inactive slot, then let the GPU signal its sync file. */
static int gated_flip(int fd, const char *render, uint32_t crtc, uint32_t plane,
                      uint32_t handle, uint32_t fb, uint32_t before, unsigned phase,
                      uint8_t *pixels, uint32_t pitch, const drmModeModeInfo *mode)
{
    int rc = 1, dma = -1, input = -1, output = -1;
    uint32_t after, width = mode->hdisplay, height = mode->vdisplay;
    unsigned serial = 50 + phase;
    struct kms_gate *gate = NULL;
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    CHECK(req);
    uint32_t buffer = property(fd, plane, DRM_MODE_OBJECT_PLANE, "FB_ID");
    uint32_t in = property(fd, plane, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");
    uint32_t out_fence = property(fd, crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
    CHECK(buffer && in && out_fence);
    CHECK(drmModeAtomicAddProperty(req, plane, buffer, fb) >= 0);
    CHECK(drmModeAtomicAddProperty(req, crtc, out_fence, (uintptr_t)&output) >= 0);
    gate = kms_gate_open(fd, render, &input);
    CHECK(gate && input >= 0);
    if (phase == 1) {
        CHECK(drmModeAtomicAddProperty(req, plane, in, input) >= 0);
    } else {
        CHECK(!drmPrimeHandleToFD(fd, handle, DRM_CLOEXEC | DRM_RDWR, &dma));
        struct dma_buf_import_sync_file import = {.flags = DMA_BUF_SYNC_WRITE, .fd = input};
        CHECK(!ioctl(dma, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import));
    }
    CHECK(fence_status(input, NULL) == 0);
    CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
                               (void *)(uintptr_t)serial));
    CHECK(output >= 0 && output != input);
    struct pollfd pending[] = {{.fd = input, .events = POLLIN}, {.fd = output, .events = POLLIN},
                               {.fd = fd, .events = POLLIN}};
    CHECK(!poll(pending, 3, 20));
    CHECK(!count(fd, &after) && after == before);
    for (uint32_t y = 0; y < height; y++) {
        uint32_t *line = (void *)(pixels + 16 + (size_t)y * pitch);
        for (uint32_t x = 0; x < width; x++)
            line[x] = pattern(phase, x, y, width, height);
    }
    CHECK(!poll(pending, 3, 0));
    int released = kms_gate_release(gate);
    gate = NULL;
    CHECK(!released && !wait_flip(fd, serial, crtc));
    uint64_t start, end;
    CHECK(fence_status(input, &start) == 1 && fence_status(output, &end) == 1);
    CHECK(start && end >= start && current_fb(fd, plane, crtc, fb));
    CHECK(!count(fd, &after) && after == before + 1);
    CHECK(!hold_pattern(phase));
    printf("KMS nonblock pattern=%u input=%s pending=1 late_write=1 size=%ux%u\n",
           phase, phase == 1 ? "explicit" : "implicit", width, height);
    rc = 0;
out:
    if (gate) kms_gate_release(gate);
    if (input >= 0) close(input);
    if (output >= 0) close(output);
    if (dma >= 0) close(dma);
    if (req) drmModeAtomicFree(req);
    return rc;
}

/* Start on the framebuffer selected by the last legacy flip. TEST_ONLY must
 * not upload pixels, generate events or change the active framebuffer. */
static int atomic_flips(int fd, uint32_t crtc, const uint32_t fb[2], uint32_t before,
                        uint8_t *pixels, uint32_t pitch, uint32_t connector, const drmModeModeInfo *mode,
                        uint32_t handle, int *pending, const char *render)
{
    uint32_t width = mode->hdisplay, height = mode->vdisplay;
    int rc = 1, previous = -1, fence = -1;
    uint32_t plane = 0, after;
    drmModePlaneRes *planes = NULL;
    drmModeAtomicReq *req = NULL;
    CHECK(!drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    planes = drmModeGetPlaneResources(fd);
    CHECK(planes);
    for (uint32_t i = 0; i < planes->count_planes; ++i) {
        if (!current_fb(fd, planes->planes[i], crtc, fb[0])) continue;
        CHECK(!plane);
        plane = planes->planes[i];
    }
    CHECK(plane);
    CHECK(!atomic_mode(fd, connector, crtc, plane, fb[0], NULL, before));
    CHECK(!atomic_mode(fd, connector, crtc, plane, fb[0], mode, before));
    ++before;
    uint32_t buffer = property(fd, plane, DRM_MODE_OBJECT_PLANE, "FB_ID");
    uint32_t x = property(fd, plane, DRM_MODE_OBJECT_PLANE, "SRC_X");
    uint32_t in = property(fd, plane, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");
    uint32_t out_fence = property(fd, crtc, DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
    CHECK(buffer && x && in && out_fence);
    req = drmModeAtomicAlloc();
    CHECK(req);
    CHECK(drmModeAtomicAddProperty(req, plane, buffer, fb[1]) >= 0);
    CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL));
    CHECK(current_fb(fd, plane, crtc, fb[0]) && !count(fd, &after) && after == before);
    CHECK(drmModeAtomicAddProperty(req, plane, x, 1u << 16) >= 0);
    CHECK(drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) < 0 && errno == ENOSPC);
    CHECK(current_fb(fd, plane, crtc, fb[0]) && !count(fd, &after) && after == before);
    struct pollfd events = {.fd = fd, .events = POLLIN};
    CHECK(!poll(&events, 1, 0));
    for (unsigned pass = 1; pass <= 8; ++pass) {
        unsigned slot = pass % 2;
        if (pass == 8) {
            for (uint32_t y = 0; y < height; ++y) {
                uint32_t *line = (void *)(pixels + 16 + (size_t)y * pitch);
                for (uint32_t col = 0; col < width; ++col)
                    line[col] = pattern(2, col, y, width, height);
            }
        }
        drmModeAtomicSetCursor(req, 0);
        CHECK(drmModeAtomicAddProperty(req, plane, buffer, fb[slot]) >= 0);
        if (previous >= 0)
            CHECK(drmModeAtomicAddProperty(req, plane, in, previous) >= 0);
        CHECK(drmModeAtomicAddProperty(req, crtc, out_fence, (uintptr_t)&fence) >= 0);
        unsigned serial = 34 + pass;
        CHECK(!drmModeAtomicCommit(fd, req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
                                   (void *)(uintptr_t)serial));
        CHECK(fence >= 0 && fence != previous);
        CHECK(!wait_flip(fd, serial, crtc));
        struct pollfd p = {.fd = fence, .events = POLLIN};
        struct sync_file_info info = {0};
        CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
        CHECK(!ioctl(fence, SYNC_IOC_FILE_INFO, &info) && info.status == 1 && info.num_fences == 1);
        CHECK(current_fb(fd, plane, crtc, fb[slot]));
        CHECK(!count(fd, &after) && after == before + pass);
        if (previous >= 0) close(previous);
        previous = fence;
        fence = -1;
    }
    *pending = chained_flips(fd, crtc, plane, fb, handle, before + 8, buffer, in, out_fence);
    CHECK(*pending >= 0);
    if (render) {
        for (unsigned phase = 1; phase <= 2; ++phase) {
            unsigned slot = phase % 2;
            CHECK(!gated_flip(fd, render, crtc, plane, handle, fb[slot], before + 16 + phase - 1,
                              phase, pixels + (size_t)slot * height * pitch, pitch, mode));
        }
    }
    CHECK(!poll(&events, 1, 0));
    rc = 0;
out:
    if (fence >= 0) close(fence);
    if (previous >= 0) close(previous);
    if (req) drmModeAtomicFree(req);
    if (planes) drmModeFreePlaneResources(planes);
    return rc;
}

static uint32_t to_unorm10(uint32_t channel)
{
    return ((channel & 255) * 1023 + 127) / 255;
}

static int packed_pattern(int fd, uint32_t crtc, uint32_t connector, drmModeModeInfo *mode,
                          unsigned phase, uint32_t *before, int channels, int rgb30, int wide, enum word_suite word)
{
    static const uint8_t depths[] = {15, 16, 24};
    static const uint32_t formats[] = {DRM_FORMAT_XRGB1555, DRM_FORMAT_RGB565, DRM_FORMAT_RGB888};
    static const uint32_t reversed[] = {DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_BGR888};
    static const char *const names[] = {"XBGR8888", "ABGR8888", "BGR888"};
    static const char *const deep_names[] = {"XRGB2101010", "XBGR2101010", "ABGR2101010", "ARGB2101010"};
    static const char *const wide_names[] = {"XRGB16161616", "XBGR16161616", "ABGR16161616", "ARGB16161616"};
    unsigned marker = phase == 3 ? 6 : phase; /* Reserve 3..5 for XCB. */
    uint32_t w = mode->hdisplay, h = mode->vdisplay, fb = 0, after;
    unsigned cpp = word ? 2 : wide ? 8 : rgb30 ? 4 : phase == 2 ? 3 : channels ? 4 : 2;
    uint32_t offset = word || wide || channels || (rgb30 && phase) ? 1 : 0;
    uint32_t format = word ? word_formats[word][phase] : wide ? wide_formats[phase] : rgb30 ? rgb30_formats[phase] : channels ? reversed[phase] : formats[phase];
    struct drm_mode_create_dumb bo = {.width = w + 3, .height = h, .bpp = cpp * 8};
    uint8_t *pixels = MAP_FAILED;
    int rc = 1, active = 0;
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
    CHECK(bo.pitch >= bo.width * cpp && bo.size >= (uint64_t)bo.pitch * h);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    pixels = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    memset(pixels, 0x55, bo.size);
    if (offset) {
        uint32_t handles[4] = {bo.handle}, pitches[4] = {bo.pitch}, offsets[4] = {offset};
        uint64_t modifiers[4] = {DRM_FORMAT_MOD_LINEAR};
        CHECK(!drmModeAddFB2WithModifiers(fd, w, h, format, handles, pitches, offsets,
                                          modifiers, &fb, DRM_MODE_FB_MODIFIERS));
    } else {
        CHECK(!drmModeAddFB(fd, w, h, rgb30 ? 30 : depths[phase], bo.bpp, bo.pitch, bo.handle, &fb));
    }
    struct drm_mode_fb_cmd2 actual = {.fb_id = fb};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &actual));
    CHECK(actual.pixel_format == format && actual.pitches[0] == bo.pitch &&
          actual.width == w && actual.height == h && actual.offsets[0] == offset &&
          actual.modifier[0] == DRM_FORMAT_MOD_LINEAR);
    CHECK(!offset || (actual.flags & DRM_MODE_FB_MODIFIERS));
    if (actual.handles[0]) {
        struct drm_gem_close release = {.handle = actual.handles[0]};
        CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &release));
    }
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t *p = pixels + offset + (size_t)y * bo.pitch;
        for (uint32_t x = 0; x < w; ++x, p += cpp) {
            uint32_t c = pattern(marker, x, y, w, h);
            if (word) {
                /* Round to the nearest representable channel, keeping alpha independent. */
                unsigned bits = word == WORD_4444 ? 4 : 5;
                unsigned mask = (1u << bits) - 1, pad = 16 - bits * 3;
                unsigned r = (((c >> 16) & 255) * mask + 127) / 255;
                unsigned g = (((c >> 8) & 255) * mask + 127) / 255;
                unsigned b = ((c & 255) * mask + 127) / 255;
                unsigned high = phase & 1 ? b : r, low = phase & 1 ? r : b;
                unsigned value = (((high << bits | g) << bits | low) << pad) |
                                 ((x ^ y) & ((1u << pad) - 1));
                p[0] = value;
                p[1] = value >> 8;
            } else if (wide) {
                /* Multiply each component by 257, including unaligned pixels. */
                unsigned blue = phase == 1 || phase == 2 ? 4 : 0;
                p[blue] = p[blue + 1] = c;
                p[2] = p[3] = c >> 8;
                p[4 - blue] = p[5 - blue] = c >> 16;
                p[6] = x;
                p[7] = y;
            } else if (rgb30) {
                uint32_t r = to_unorm10(c >> 16), g = to_unorm10(c >> 8), b = to_unorm10(c);
                uint32_t value = ((x ^ y) & 3u) << 30 | (g << 10);
                value |= phase == 1 || phase == 2 ? (b << 20) | r : (r << 20) | b;
                for (unsigned j = 0; j < 4; j++) p[j] = value >> (8 * j);
            } else if (channels) {
                p[0] = c >> 16;
                p[1] = c >> 8;
                p[2] = c;
                if (cpp == 4) p[3] = x ^ y;
            } else if (cpp == 3) {
                p[0] = c;
                p[1] = c >> 8;
                p[2] = c >> 16;
            } else {
                unsigned green = phase == 1 ? 6 : 5;
                unsigned value = ((c >> 19 & 31) << (green + 5)) |
                                 (((c >> 8 & 255) >> (8 - green)) << 5) | (c >> 3 & 31);
                p[0] = value;
                p[1] = value >> 8;
            }
        }
    }
    CHECK(!drmModeSetCrtc(fd, crtc, fb, 0, 0, &connector, 1, mode));
    active = 1;
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    CHECK(!hold_pattern(marker));
    if (word) {
        const char *layout = word == WORD_4444 ? "4444" : "5551";
        static const char *const order[] = {"RGBX", "BGRX", "RGBA", "BGRA"};
        printf("KMS rgb%s pattern=%u format=%s%s offset=%u size=%ux%u\n",
               layout, marker, order[phase], layout, offset, w, h);
    } else if (wide)
        printf("KMS unorm16 pattern=%u format=%s offset=%u size=%ux%u\n",
               marker, wide_names[phase], offset, w, h);
    else if (rgb30)
        printf("KMS rgb30 pattern=%u format=%s offset=%u size=%ux%u\n",
               marker, deep_names[phase], offset, w, h);
    else if (channels)
        printf("KMS channels pattern=%u format=%s offset=%u size=%ux%u\n",
               phase, names[phase], offset, w, h);
    else
        printf("KMS packed pattern=%u depth=%u bpp=%u size=%ux%u\n",
               phase, depths[phase], bo.bpp, w, h);
    rc = 0;
out:
    if (active && drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL)) rc = 1;
    if (fb && drmModeRmFB(fd, fb)) rc = 1;
    if (pixels != MAP_FAILED && munmap(pixels, bo.size)) rc = 1;
    if (bo.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = bo.handle};
        if (ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy)) rc = 1;
    }
    return rc;
}

static void paint(uint8_t *bytes, uint32_t pitch, unsigned w, unsigned h, unsigned phase)
{
    for (unsigned y = 0; y < h; ++y) {
        uint32_t *row = (void *)(bytes + (size_t)y * pitch);
        for (unsigned x = 0; x < w; ++x) row[x] = pattern(phase, x, y, w, h);
    }
}

/* Only the framebuffer ID crosses the pipe. The next opener must recover
 * the buffer through the active primary plane after the original file exits. */
static int leave_active(int fd, int pipefd, uint32_t crtc, uint32_t connector, drmModeModeInfo *mode)
{
    uint32_t w = mode->hdisplay, h = mode->vdisplay, fb = 0;
    struct drm_mode_create_dumb bo = {.width = w + 4, .height = 2 * h, .bpp = 32};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
    CHECK(bo.pitch >= bo.width * 4 && !(bo.pitch % 4) && bo.size >= (uint64_t)bo.pitch * bo.height);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    uint8_t *bytes = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(bytes != MAP_FAILED);
    paint(bytes, bo.pitch, w, h, 0);
    CHECK(!munmap(bytes, bo.size));
    CHECK(!drmModeAddFB(fd, w, h, 24, 32, bo.pitch, bo.handle, &fb));
    CHECK(!drmModeSetCrtc(fd, crtc, fb, 0, 0, &connector, 1, mode));
    struct drm_mode_closefb release = {.fb_id = fb};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &release));
    CHECK(ioctl(fd, DRM_IOCTL_MODE_CLOSEFB, &release) == -1 && errno == ENOENT);
    CHECK(write(pipefd, &fb, sizeof(fb)) == sizeof(fb));
    return 0;
out:
    return 1;
}

static int handoff(int *card, const char *path, uint32_t crtc, uint32_t connector,
                   drmModeModeInfo *mode, uint32_t *before)
{
    int fd = *card, pair[2] = {-1, -1}, rc = 1, active = 0;
    uint32_t old = 0, next = 0, after, w = mode->hdisplay, h = mode->vdisplay;
    drmModeCrtc *current = NULL;
    struct drm_mode_fb_cmd2 info = {0};
    uint8_t *bytes = MAP_FAILED;
    size_t size = 0;
    CHECK(!pipe2(pair, O_CLOEXEC));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        _exit(leave_active(fd, pair[1], crtc, connector, mode));
    }
    close(pair[1]);
    pair[1] = -1;
    close(fd);
    *card = fd = -1;
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(read(pair[0], &old, sizeof(old)) == sizeof(old) && old);
    *card = fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    CHECK(fd >= 0 && drmIsMaster(fd) == 1);
    current = drmModeGetCrtc(fd, crtc);
    CHECK(current && current->mode_valid && current->buffer_id == old);
    active = 1;
    drmModeFreeCrtc(current);
    current = NULL;
    CHECK(!count(fd, &after) && after == *before + 1);
    CHECK(!hold_pattern(0));
    printf("KMS handoff pattern=0 closed_active=1 after_exit=1 size=%ux%u\n", w, h);
    info.fb_id = old;
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &info) && info.handles[0]);
    CHECK(info.width == w && info.height == h && info.pixel_format == DRM_FORMAT_XRGB8888 &&
          !info.offsets[0] && info.pitches[0] >= w * 4 && !(info.pitches[0] % 4));
    struct drm_mode_map_dumb map = {.handle = info.handles[0]};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    size = (size_t)2 * h * info.pitches[0];
    CHECK(size <= UINT32_MAX);
    bytes = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(bytes != MAP_FAILED);
    paint(bytes, info.pitches[0], w, h, 1);
    drmModeClip clip = {.x2 = w, .y2 = h};
    CHECK(!drmModeDirtyFB(fd, old, &clip, 1));
    CHECK(!count(fd, &after) && after == *before + 2);
    CHECK(!hold_pattern(1));
    printf("KMS handoff pattern=1 recovered=1 dirty=1 size=%ux%u\n", w, h);
    info.offsets[0] = h * info.pitches[0];
    paint(bytes + info.offsets[0], info.pitches[0], w, h, 2);
    CHECK(!drmModeAddFB2(fd, w, h, info.pixel_format, info.handles, info.pitches, info.offsets, &next, 0));
    CHECK(!drmModePageFlip(fd, crtc, next, DRM_MODE_PAGE_FLIP_EVENT, (void *)(uintptr_t)1));
    CHECK(!wait_flip(fd, 1, crtc));
    CHECK(!count(fd, &after) && after == *before + 3);
    *before = after;
    CHECK(!hold_pattern(2));
    struct drm_mode_fb_cmd2 gone = {.fb_id = old};
    CHECK(ioctl(fd, DRM_IOCTL_MODE_GETFB2, &gone) == -1 && errno == ENOENT);
    CHECK(!drmModeRmFB(fd, next));
    next = 0;
    current = drmModeGetCrtc(fd, crtc);
    CHECK(current && !current->buffer_id);
    active = current->mode_valid;
    printf("KMS handoff pattern=2 flipped=1 retired=1 active_rmfb=1 size=%ux%u\n", w, h);
    rc = 0;
out:
    if (current) drmModeFreeCrtc(current);
    if (active && drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL)) rc = 1;
    if (next && drmModeRmFB(fd, next)) rc = 1;
    if (bytes != MAP_FAILED && munmap(bytes, size)) rc = 1;
    if (info.handles[0] && drmCloseBufferHandle(fd, info.handles[0])) rc = 1;
    for (int i = 0; i < 2; ++i) if (pair[i] >= 0) close(pair[i]);
    return rc;
}

static int set_palette(int fd, uint32_t crtc, uint32_t prop, uint32_t blob)
{
    drmModeAtomicReq *req = drmModeAtomicAlloc();
    if (!req) return -1;
    int rc = drmModeAtomicAddProperty(req, crtc, prop, blob) < 0 ? -1 :
             drmModeAtomicCommit(fd, req, 0, NULL);
    drmModeAtomicFree(req);
    return rc;
}

struct gamma_ramp { uint16_t r[256], g[256], b[256]; };

static int read_gamma(int fd, uint32_t crtc, struct gamma_ramp *ramp)
{
    return drmModeCrtcGetGamma(fd, crtc, 256, ramp->r, ramp->g, ramp->b);
}

static int write_gamma(int fd, uint32_t crtc, struct gamma_ramp *ramp)
{
    return drmModeCrtcSetGamma(fd, crtc, 256, ramp->r, ramp->g, ramp->b);
}

/* The first two patterns differ only in their LUT. The third changes
 * the framebuffer while keeping the legacy ramp installed. */
static int indexed_pattern(int fd, uint32_t crtc, uint32_t connector,
                           drmModeModeInfo *mode, uint32_t *before)
{
    uint32_t w = mode->hdisplay, h = mode->vdisplay;
    struct drm_mode_create_dumb bo = {.bpp = 8, .width = w, .height = 2 * h};
    uint8_t *pixels = MAP_FAILED;
    struct gamma_ramp saved = {0}, ramp = {0}, actual = {0};
    int rc = 1, active = 0, changed = 0, legacy = 0;
    uint32_t second = 0;
    uint32_t fb = 0, blob = 0, after, prop = 0;
    uint64_t value;
    CHECK(!drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1));
    prop = read_property(fd, crtc, DRM_MODE_OBJECT_CRTC, "GAMMA_LUT", &value);
    CHECK(prop && !value);
    CHECK(read_property(fd, crtc, DRM_MODE_OBJECT_CRTC, "GAMMA_LUT_SIZE", &value) && value == 256);
    CHECK(w >= 3 && h >= 3 && !read_gamma(fd, crtc, &saved));
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo));
    CHECK(bo.pitch >= w && bo.size >= (uint64_t)bo.pitch * 2 * h && bo.pitch <= UINT32_MAX / h);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    pixels = mmap(NULL, bo.size, PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    fill_index_views(pixels, bo.pitch, w, h);
    uint32_t handles[4] = {bo.handle}, pitches[4] = {bo.pitch}, offsets[4] = {bo.pitch * h};
    CHECK(!drmModeAddFB2(fd, w, h, DRM_FORMAT_C8, handles, pitches, offsets, &second, 0));
    CHECK(!drmModeAddFB(fd, w, h, 8, 8, bo.pitch, bo.handle, &fb));
    struct drm_mode_fb_cmd2 readback = {.fb_id = fb};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_GETFB2, &readback));
    struct drm_gem_close close_handle = {.handle = readback.handles[0]};
    CHECK(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &close_handle));
    CHECK(readback.pixel_format == DRM_FORMAT_C8 && readback.pitches[0] == bo.pitch);
    CHECK(!drmModeSetCrtc(fd, crtc, fb, 0, 0, &connector, 1, mode));
    active = 1;
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    struct drm_color_lut colors[256] = {0};
    for (unsigned i = 0; i < 9; ++i) {
        uint32_t c = pattern(0, i % 3, i / 3, 3, 3);
        colors[i].red = ((c >> 16) & 255) * 257;
        colors[i].green = ((c >> 8) & 255) * 257;
        colors[i].blue = (c & 255) * 257;
        c = pattern(1, i % 3, i / 3, 3, 3);
        ramp.r[i] = ((c >> 16) & 255) * 257;
        ramp.g[i] = ((c >> 8) & 255) * 257;
        ramp.b[i] = (c & 255) * 257;
    }
    CHECK(!drmModeCreatePropertyBlob(fd, colors, sizeof(colors) - sizeof(colors[0]), &blob));
    changed = 1;
    CHECK(set_palette(fd, crtc, prop, blob) < 0 && errno == EINVAL);
    CHECK(!drmModeDestroyPropertyBlob(fd, blob));
    blob = 0;
    CHECK(read_property(fd, crtc, DRM_MODE_OBJECT_CRTC, "GAMMA_LUT", &value) == prop && !value);
    CHECK(!count(fd, &after) && after == *before);
    CHECK(!drmModeCreatePropertyBlob(fd, colors, sizeof(colors), &blob));
    CHECK(!set_palette(fd, crtc, prop, blob));
    CHECK(!drmModeDestroyPropertyBlob(fd, blob));
    blob = 0;
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    printf("KMS indexed pattern=0 format=C8 atomic=1 invalid_rejected=1 size=%ux%u\n", w, h);
    fflush(stdout);
    CHECK(!hold_pattern(0));

    /* The legacy ioctl writes gamma_store even if its atomic commit fails. */
    legacy = 1;
    CHECK(!write_gamma(fd, crtc, &ramp));
    CHECK(!read_gamma(fd, crtc, &actual) && !memcmp(&actual, &ramp, sizeof(actual)));
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    printf("KMS indexed pattern=1 format=C8 legacy=1 readback=1 size=%ux%u\n", w, h);
    fflush(stdout);
    CHECK(!hold_pattern(1));

    CHECK(!drmModePageFlip(fd, crtc, second, DRM_MODE_PAGE_FLIP_EVENT, (void *)(uintptr_t)3));
    CHECK(!wait_flip(fd, 3, crtc));
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    /* The flipped view deliberately has one stale tile. Repair only
     * that tile so a missing DIRTYFB upload fails host sampling. */
    drmModeClip clip = {.x2 = index_tile_extent(w), .y2 = index_tile_extent(h)};
    repair_index_view(pixels, bo.pitch, w, h);
    CHECK(!drmModeDirtyFB(fd, second, &clip, 1));
    CHECK(!count(fd, &after) && after == *before + 1);
    *before = after;
    printf("KMS indexed pattern=2 format=C8 dirty=1 flip=1 size=%ux%u\n", w, h);
    fflush(stdout);
    CHECK(!hold_pattern(2));
    rc = 0;
out:
    if (legacy) {
        if (write_gamma(fd, crtc, &saved) || read_gamma(fd, crtc, &actual) ||
            memcmp(&actual, &saved, sizeof(saved))) rc = 1;
        if (count(fd, &after) || after != *before + 1) rc = 1;
        else *before = after;
    }
    if (changed && set_palette(fd, crtc, prop, 0)) rc = 1;
    if (changed && (read_property(fd, crtc, DRM_MODE_OBJECT_CRTC, "GAMMA_LUT", &value) != prop || value)) rc = 1;
    if (blob && drmModeDestroyPropertyBlob(fd, blob)) rc = 1;
    if (active && drmModeSetCrtc(fd, crtc, 0, 0, 0, NULL, 0, NULL)) rc = 1;
    if (second && drmModeRmFB(fd, second)) rc = 1;
    if (fb && drmModeRmFB(fd, fb)) rc = 1;
    if (pixels != MAP_FAILED && munmap(pixels, bo.size)) rc = 1;
    if (bo.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = bo.handle};
        if (ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy)) rc = 1;
    }
    if (!rc && (count(fd, &after) || after != *before + 1)) rc = 1;
    if (!rc) *before = after;
    return rc;
}

int main(int argc, char **argv)
{
    int channels = argc == 4 && !strcmp(argv[3], "--channels");
    int rgb30 = argc == 4 && !strcmp(argv[3], "--rgb30");
    int wide = argc == 4 && !strcmp(argv[3], "--unorm16");
    enum word_suite word = argc == 4 && !strcmp(argv[3], "--rgb4444") ? WORD_4444 :
                           argc == 4 && !strcmp(argv[3], "--rgb5551") ? WORD_5551 : WORD_NONE;
    int packed = word || wide || channels || rgb30 || (argc == 4 && !strcmp(argv[3], "--packed"));
    int pan = argc == 4 && !strcmp(argv[3], "--pan");
    const char *render = argc == 5 && !strcmp(argv[3], "--fenced") ? argv[4] : NULL;
    int transfer = argc == 4 && !strcmp(argv[3], "--handoff");
    int indexed = argc == 4 && !strcmp(argv[3], "--indexed");
    int exercise = indexed || render || packed || pan || transfer || (argc == 4 && !strcmp(argv[3], "--exercise"));
    if ((!exercise && argc != 3) || strcmp(argv[1], "--isolated-inactive-card")) {
        fprintf(stderr, "Usage: %s --isolated-inactive-card /dev/dri/cardN [--exercise|--rgb4444|--rgb5551|--unorm16|--indexed|--packed|--channels|--rgb30|--pan|--handoff|--fenced /dev/dri/renderDN]\n", argv[0]);
        return 2;
    }
    int fd = open(argv[2], O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    int rc = 1, active = 0;
    drmModeRes *res = NULL;
    drmModeConnector *conn = NULL;
    drmModeCrtc *crtc = NULL;
    struct drm_mode_create_dumb bo = {.bpp = 32};
    uint8_t *pixels = MAP_FAILED;
    uint32_t before, after, fb[3] = {0};
    CHECK(fd >= 0 && drmIsMaster(fd) == 1 && !count(fd, &before));
    res = drmModeGetResources(fd);
    CHECK(res && res->count_crtcs == 1 && res->count_connectors == 1);
    crtc = drmModeGetCrtc(fd, res->crtcs[0]);
    CHECK(crtc && !crtc->mode_valid && !crtc->buffer_id);
    conn = drmModeGetConnector(fd, res->connectors[0]);
    CHECK(conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0);
    drmModeModeInfo *mode = &conn->modes[0];
    for (int i = 0; i < conn->count_modes; i++)
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) mode = &conn->modes[i];
    uint32_t width = mode->hdisplay, height = mode->vdisplay;
    CHECK(width && height && width <= 8192 && height <= 8192);
    if (indexed) CHECK(!indexed_pattern(fd, crtc->crtc_id, conn->connector_id, mode, &before));
    if (transfer) CHECK(!handoff(&fd, argv[2], crtc->crtc_id, conn->connector_id, mode, &before));
    if (word || channels || rgb30 || wide) CHECK(!primary_formats(fd, rgb30, wide, word));
    if (packed)
        for (unsigned i = 0; i < (word || rgb30 || wide ? 4u : 3u); ++i)
            CHECK(!packed_pattern(fd, crtc->crtc_id, conn->connector_id, mode, i, &before, channels, rgb30, wide, word));
    uint32_t dx = pan ? width / 4 : 0, dy = pan ? height / 4 : 0;
    CHECK(!pan || (dx && dy && width + dx <= res->max_width && height + dy <= res->max_height));
    bo.width = width + dx + 16;
    bo.height = height * (exercise ? 2 : 1);
    CHECK(ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &bo) == 0);
    struct drm_mode_map_dumb map = {.handle = bo.handle};
    CHECK(!ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &map));
    CHECK(bo.pitch >= (width + dx) * 4 + 16 && bo.size >= (uint64_t)bo.height * bo.pitch && bo.size <= UINT32_MAX);
    pixels = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
    CHECK(pixels != MAP_FAILED);
    memset(pixels, 0x55, bo.size);
    uint32_t handles[4] = {bo.handle}, pitches[4] = {bo.pitch}, offsets[4] = {16};
    CHECK(!drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb[0], 0));
    if (exercise) {
        offsets[0] += height * bo.pitch;
        CHECK(!drmModeAddFB2(fd, width, height, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &fb[1], 0));
    }
    if (pan) {
        /* Reuse the two slots only before the flip suite. A stale origin,
         * uncropped image or ignored pitch changes the sampled colors. */
        offsets[0] = 16;
        CHECK(!drmModeAddFB2(fd, width + dx, height + dy, DRM_FORMAT_XRGB8888,
                             handles, pitches, offsets, &fb[2], 0));
        for (uint32_t y = 0; y < height; y++) {
            uint32_t *line = (void *)(pixels + 16 + (size_t)(y + dy) * bo.pitch);
            for (uint32_t x = 0; x < width; x++)
                line[x + dx] = pattern(0, x, y, width, height);
        }
        CHECK(!drmModeSetCrtc(fd, crtc->crtc_id, fb[2], 0, 0, &conn->connector_id, 1, mode));
        active = 1;
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        CHECK(!drmModeSetCrtc(fd, crtc->crtc_id, fb[2], dx, dy, &conn->connector_id, 1, mode));
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        for (unsigned axis = 0; axis < 2; ++axis) {
            CHECK(drmModeSetCrtc(fd, crtc->crtc_id, fb[2], dx + (axis == 0), dy + (axis == 1),
                                  &conn->connector_id, 1, mode) < 0 && errno == ENOSPC);
            drmModeCrtc *current = drmModeGetCrtc(fd, crtc->crtc_id);
            CHECK(current);
            int unchanged = current->mode_valid && current->buffer_id == fb[2] &&
                            current->x == dx && current->y == dy;
            drmModeFreeCrtc(current);
            CHECK(unchanged && !count(fd, &after) && after == before);
        }
        CHECK(!hold_pattern(0));
        printf("KMS pan pattern=0 origin=%u,%u size=%ux%u\n", dx, dy, width, height);
        /* Damage coordinates are relative to the framebuffer, not the CRTC.
         * Submit disjoint rectangles in reverse order, including the last
         * visible quarter-point in both axes. Leave the gaps untouched. */
        drmModeClip clips[9];
        uint32_t rx = width / 16, ry = height / 16;
        CHECK(rx && ry);
        uint8_t *view = pixels + 16 + (size_t)dy * bo.pitch + dx * 4;
        for (unsigned i = 0; i < 9; ++i) {
            uint32_t x = width * (i % 3 + 1) / 4, y = height * (i / 3 + 1) / 4;
            clips[8 - i] = (drmModeClip){.x1 = dx + x - rx, .y1 = dy + y - ry,
                                         .x2 = dx + x + rx, .y2 = dy + y + ry};
            for (uint32_t row = y - ry; row < y + ry; ++row) {
                uint32_t *line = (void *)(view + (size_t)row * bo.pitch);
                for (uint32_t col = x - rx; col < x + rx; ++col)
                    line[col] = pattern(1, col, row, width, height);
            }
        }
        CHECK(!drmModeDirtyFB(fd, fb[2], clips, 9));
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        CHECK(!hold_pattern(1));
        printf("KMS pan pattern=1 clips=9 size=%ux%u\n", width, height);
        paint(view, bo.pitch, width, height, 2);
        CHECK(!drmModeDirtyFB(fd, fb[2], NULL, 0));
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        CHECK(!hold_pattern(2));
        printf("KMS pan pattern=2 clips=0 size=%ux%u\n", width, height);
        CHECK(!drmModeSetCrtc(fd, crtc->crtc_id, 0, 0, 0, NULL, 0, NULL));
        active = 0;
    }
    const unsigned frames = exercise ? 35 : 3;
    for (unsigned pass = 0; pass < frames; pass++) {
        unsigned slot = pass > 2 ? pass % 2 : 0;
        unsigned phase = pass == 0 ? 0 : pass == 2 ? 1 : 6 + pass % 3;
        for (uint32_t y = 0; y < height; y++) {
            uint32_t *line = (void *)(pixels + 16 + (size_t)(slot * height + y) * bo.pitch);
            for (uint32_t x = 0; x < width; x++)
                line[x] = pattern(phase, x, y, width, height);
        }
        if (!pass) {
            CHECK(!drmModeSetCrtc(fd, crtc->crtc_id, fb[0], 0, 0, &conn->connector_id, 1, mode));
            active = 1;
        } else if (pass <= 2) {
            drmModeClip clip = {.x2 = width, .y2 = height};
            CHECK(!drmModeDirtyFB(fd, fb[0], &clip, 1));
        } else {
            CHECK(!drmModePageFlip(fd, crtc->crtc_id, fb[slot], DRM_MODE_PAGE_FLIP_EVENT,
                                   (void *)(uintptr_t)pass));
            CHECK(!wait_flip(fd, pass, crtc->crtc_id));
        }
        CHECK(!count(fd, &after) && after == before + 1);
        before = after;
        if (exercise && !packed && !transfer && !indexed && !pan && phase <= 2 && !(render && phase)) {
            printf("KMS pattern=%u frame=%u size=%ux%u\n", phase, pass, width, height);
            fflush(stdout);
            CHECK(!hold_pattern(phase));
        }
    }
    if (exercise) {
        int pending = -1;
        CHECK(!atomic_flips(fd, crtc->crtc_id, fb, before, pixels, bo.pitch, conn->connector_id,
                            mode, bo.handle, &pending, render));
        if (!packed && !render && !transfer && !indexed && !pan) {
            printf("KMS pattern=2 frame=50 size=%ux%u\n", width, height);
            fflush(stdout);
            CHECK(!hold_pattern(2));
        }
        puts("PASS atomic disable/enable, TEST_ONLY valid/invalid, 8 nonblocking flips, 8 OUT_FENCE, 7 IN_FENCE");
        printf("PASS DMA-BUF 4 fence chains, pending=%d, 8 ordered flips\n", pending);
    }
    rc = 0;
out:
    if (active && drmModeSetCrtc(fd, crtc->crtc_id, 0, 0, 0, NULL, 0, NULL)) rc = 1;
    for (int i = 0; i < 3; i++) if (fb[i] && drmModeRmFB(fd, fb[i])) rc = 1;
    if (pixels != MAP_FAILED && munmap(pixels, bo.size)) rc = 1;
    if (bo.handle) {
        struct drm_mode_destroy_dumb destroy = {.handle = bo.handle};
        if (ioctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy)) rc = 1;
    }
    if (conn) drmModeFreeConnector(conn);
    if (crtc) drmModeFreeCrtc(crtc);
    if (res) drmModeFreeResources(res);
    if (fd >= 0 && close(fd)) rc = 1;
    if (!rc) printf("PASS CPU modeset, 2 DIRTYFB, %u page flips with exclusive FLUSH acknowledgements\n",
                    exercise ? 32u : 0u);
    return rc;
}
