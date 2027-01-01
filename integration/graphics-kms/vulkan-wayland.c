// SPDX-License-Identifier: MIT
// Run only on a dedicated compositor. Presentation feedback is not pixel readback.
#define _GNU_SOURCE
#define VK_USE_PLATFORM_WAYLAND_KHR
#include <string.h>
#include <sys/socket.h>
#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"
#include "presentation-time-client-protocol.h"

struct platform {
    struct wl_display *display;
    struct wl_compositor *compositor;
    struct xdg_wm_base *shell;
    struct wp_presentation *presentation;
    struct wl_surface *surface;
    int configured, shown;
};
#include "vulkan-wsi.h"

// A login user can own several Wayland sockets. Check the actual connected
// peer before creating a surface, including when a socket name was reused.
static void verify_peer(struct wl_display *display)
{
    struct ucred peer;
    socklen_t length = sizeof(peer);
    CHECK(!getsockopt(wl_display_get_fd(display), SOL_SOCKET, SO_PEERCRED, &peer, &length));
    CHECK(length == sizeof(peer) && peer.pid > 0 && peer.uid == geteuid());
    const char *instance = getenv("WSX_DESKTOP_INSTANCE");
    CHECK(instance && strlen(instance) == 36);
    char path[64], expected[64];
    snprintf(path, sizeof(path), "/proc/%d/environ", peer.pid);
    snprintf(expected, sizeof(expected), "WSX_DESKTOP_INSTANCE=%s", instance);
    FILE *stream = fopen(path, "re");
    CHECK(stream);
    char *entry = NULL;
    size_t capacity = 0;
    int found = 0;
    while (getdelim(&entry, &capacity, 0, stream) > 0) {
        if (!strcmp(entry, expected)) {
            found = 1;
            break;
        }
    }
    free(entry);
    CHECK(!fclose(stream) && found);
    printf("Wayland peer pid=%d uid=%u\n", peer.pid, peer.uid);
}

static VkBool32 supports_present(struct fixture *f)
{
    return vkGetPhysicalDeviceWaylandPresentationSupportKHR(f->physical, f->family, f->platform.display);
}

static void ping(void *data, struct xdg_wm_base *shell, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(shell, serial);
}

static void clock_id(void *data, struct wp_presentation *p, uint32_t id)
{
    (void)data; (void)p; (void)id;
}

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    struct platform *p = data;
    static const struct xdg_wm_base_listener shell = {.ping = ping};
    static const struct wp_presentation_listener timing = {.clock_id = clock_id};
    CHECK(version);
    if (!strcmp(interface, "wl_compositor") && !p->compositor) {
        p->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    } else if (!strcmp(interface, "xdg_wm_base") && !p->shell) {
        p->shell = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        CHECK(p->shell && !xdg_wm_base_add_listener(p->shell, &shell, p));
    } else if (!strcmp(interface, "wp_presentation") && !p->presentation) {
        p->presentation = wl_registry_bind(registry, name, &wp_presentation_interface, 1);
        CHECK(p->presentation && !wp_presentation_add_listener(p->presentation, &timing, p));
    }
}

static void removed(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data; (void)registry; (void)name;
}

static void configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    xdg_surface_ack_configure(surface, serial);
    ((struct platform *)data)->configured = 1;
}

static void size_hint(void *data, struct xdg_toplevel *top, int32_t w, int32_t h, struct wl_array *states)
{
    // A floating test surface chooses its own buffer dimensions.
    (void)data; (void)top; (void)w; (void)h; (void)states;
}

static void closed(void *data, struct xdg_toplevel *top)
{
    (void)data; (void)top;
    fail("compositor closed test surface", __LINE__, -1);
}

static void output(void *data, struct wp_presentation_feedback *feedback, struct wl_output *target)
{
    (void)data; (void)feedback; (void)target;
}

static void presented(void *data, struct wp_presentation_feedback *feedback, uint32_t hi,
                      uint32_t lo, uint32_t ns, uint32_t refresh, uint32_t seq_hi,
                      uint32_t seq_lo, uint32_t flags)
{
    (void)hi; (void)lo; (void)refresh; (void)seq_hi; (void)seq_lo; (void)flags;
    CHECK(ns < 1000000000);
    ((struct platform *)data)->shown = 1;
    wp_presentation_feedback_destroy(feedback);
}

static void discarded(void *data, struct wp_presentation_feedback *feedback)
{
    (void)data;
    wp_presentation_feedback_destroy(feedback);
    fail("compositor discarded frame", __LINE__, -1);
}

static void frames(struct fixture *f, struct chain *chain, unsigned first)
{
    static const struct wp_presentation_feedback_listener events = {
        .sync_output = output, .presented = presented, .discarded = discarded};
    struct platform *p = &f->platform;
    for (unsigned i = 0; i < 16; i++) {
        p->shown = 0;
        struct wp_presentation_feedback *feedback = wp_presentation_feedback(p->presentation, p->surface);
        CHECK(feedback && !wp_presentation_feedback_add_listener(feedback, &events, p));
        present(f, chain, first + i);
        while (!p->shown) CHECK(wl_display_dispatch(p->display) >= 0);
        printf("Wayland presented frame=%u argb32=", first + i);
        for (unsigned j = 0; j < 9; ++j) printf("%08x", f->pixels[j]);
        putchar('\n');
    }
}

int main(int argc, char **argv)
{
    struct stat node;
    const char *name = getenv("WAYLAND_DISPLAY");
    if (argc != 2 || !name || !*name || getenv("WAYLAND_SOCKET") ||
        lstat(argv[1], &node) || !S_ISCHR(node.st_mode) || major(node.st_rdev) != 226 ||
        minor(node.st_rdev) < 128 || minor(node.st_rdev) >= 192) {
        fprintf(stderr, "Usage: %s /dev/dri/renderDN with isolated WAYLAND_DISPLAY set\n", argv[0]);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    alarm(45);
    struct fixture f = {.readback = 1};
    struct platform *p = &f.platform;
    p->display = wl_display_connect(name);
    CHECK(p->display);
    verify_peer(p->display);
    struct wl_registry *registry = wl_display_get_registry(p->display);
    static const struct wl_registry_listener globals = {.global = global, .global_remove = removed};
    CHECK(registry && !wl_registry_add_listener(registry, &globals, p));
    CHECK(wl_display_roundtrip(p->display) >= 0 && p->compositor && p->shell && p->presentation);
    p->surface = wl_compositor_create_surface(p->compositor);
    CHECK(p->surface);
    struct xdg_surface *xdg = xdg_wm_base_get_xdg_surface(p->shell, p->surface);
    static const struct xdg_surface_listener config = {.configure = configure};
    CHECK(xdg && !xdg_surface_add_listener(xdg, &config, p));
    struct xdg_toplevel *top = xdg_surface_get_toplevel(xdg);
    static const struct xdg_toplevel_listener events = {.configure = size_hint, .close = closed};
    CHECK(top && !xdg_toplevel_add_listener(top, &events, p));
    xdg_toplevel_set_title(top, "WSX Vulkan Wayland probe");
    wl_surface_commit(p->surface);
    while (!p->configured) CHECK(wl_display_dispatch(p->display) >= 0);

    const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "WSX Vulkan Wayland probe", .apiVersion = VK_API_VERSION_1_2};
    const char *ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
    const VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = ext};
    VK(vkCreateInstance(&ci, NULL, &f.instance));
    const VkWaylandSurfaceCreateInfoKHR surface = {.sType = VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR,
        .display = p->display, .surface = p->surface};
    VK(vkCreateWaylandSurfaceKHR(f.instance, &surface, NULL, &f.surface));
    f.format = VK_FORMAT_B8G8R8A8_UNORM;
    open_device(&f, &node);
    struct chain a = {0}, b = {0};
    create_chain(&f, &a, 640, 480, VK_NULL_HANDLE);
    frames(&f, &a, 0);
    create_chain(&f, &b, 512, 384, a.swapchain);
    destroy_chain(&f, &a);
    frames(&f, &b, 16);
    destroy_chain(&f, &b);
    close_device(&f);
    xdg_toplevel_destroy(top);
    xdg_surface_destroy(xdg);
    wl_surface_destroy(p->surface);
    wp_presentation_destroy(p->presentation);
    xdg_wm_base_destroy(p->shell);
    wl_compositor_destroy(p->compositor);
    wl_registry_destroy(registry);
    CHECK(wl_display_roundtrip(p->display) >= 0);
    wl_display_disconnect(p->display);
    puts("PASS Vulkan Wayland WSI 32 presentation confirmations and resize");
    return 0;
}
