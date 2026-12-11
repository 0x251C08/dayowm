/* tests/fake_client.c - minimal Wayland client used by integration tests.
 *
 * Modes:
 *   (default)            xdg toplevel with --app-id/--title until closed or signalled
 *   --layer-top PX       layer-shell surface anchored to the top edge
 *   --keys 125,16        send virtual-keyboard key presses/releases, then exit
 *
 * Stdout protocol (line buffered):
 *   READY, CONFIGURE w h activated, MAP, CLOSE, LAYER_CONFIGURE w h,
 *   LAYER_READY, KEYS_SENT
 */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client-core.h>
#include <wayland-client-protocol.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-protocol.h"
#include "virtual-keyboard-unstable-v1-protocol.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"

static volatile sig_atomic_t g_done = 0;
static void on_signal(int sig) {
    (void)sig;
    g_done = 1;
}

static struct wl_display* g_display;
static struct wl_compositor* g_compositor;
static struct wl_shm* g_shm;
static struct xdg_wm_base* g_xdg_wm_base;
static struct wl_seat* g_seat;
static struct wl_output* g_output;
static struct zwlr_layer_shell_v1* g_layer_shell;
static struct zwp_virtual_keyboard_manager_v1* g_vkbd_manager;
static bool g_seat_has_keyboard = false;

/* Toplevel state */
static struct wl_surface* g_surface;
static struct xdg_surface* g_xdg_surface;
static struct xdg_toplevel* g_toplevel;
static int g_cfg_w;
static int g_cfg_h;
static bool g_mapped_printed;

static struct wl_buffer* make_buffer(int width, int height) {
    if (width <= 0) width = 64;
    if (height <= 0) height = 64;
    const int stride = width * 4;
    const int size = stride * height;
    int fd = memfd_create("fake-client", MFD_CLOEXEC);
    if (fd < 0) {
        perror("memfd_create");
        return NULL;
    }
    if (ftruncate(fd, size) < 0) {
        perror("ftruncate");
        close(fd);
        return NULL;
    }
    struct wl_shm_pool* pool = wl_shm_create_pool(g_shm, fd, size);
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

/* --- xdg toplevel ----------------------------------------------------- */

static void toplevel_configure(void* data, struct xdg_toplevel* toplevel, int32_t width,
                               int32_t height, struct wl_array* states) {
    (void)data;
    (void)toplevel;
    g_cfg_w = width;
    g_cfg_h = height;
    bool activated = false;
    if (states != NULL) {
        const uint32_t* values = states->data;
        const size_t count = states->size / sizeof(uint32_t);
        for (size_t i = 0; i < count; ++i) {
            if (values[i] == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
        }
    }
    printf("CONFIGURE %d %d %d\n", width, height, activated ? 1 : 0);
    fflush(stdout);
}

static void toplevel_close(void* data, struct xdg_toplevel* toplevel) {
    (void)data;
    (void)toplevel;
    printf("CLOSE\n");
    fflush(stdout);
    g_done = 1;
}

static void toplevel_configure_bounds(void* data, struct xdg_toplevel* toplevel, int32_t width,
                                      int32_t height) {
    (void)data;
    (void)toplevel;
    (void)width;
    (void)height;
}

static void toplevel_wm_capabilities(void* data, struct xdg_toplevel* toplevel,
                                     struct wl_array* capabilities) {
    (void)data;
    (void)toplevel;
    (void)capabilities;
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
    .configure_bounds = toplevel_configure_bounds,
    .wm_capabilities = toplevel_wm_capabilities,
};

/* --- popup (optional, --popup) ---------------------------------------- */

static bool g_want_popup = false;
static bool g_popup_opened = false;
static struct wl_surface* g_popup_surface;

static void popup_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xdg_surface, serial);
    struct wl_buffer* buffer = make_buffer(100, 80);
    if (buffer != NULL) {
        wl_surface_attach(g_popup_surface, buffer, 0, 0);
        wl_surface_damage(g_popup_surface, 0, 0, 100, 80);
        wl_surface_commit(g_popup_surface);
        wl_buffer_destroy(buffer);
    }
    printf("POPUP_CONFIGURE\n");
    fflush(stdout);
}

static const struct xdg_surface_listener popup_listener = {.configure = popup_configure};

static void maybe_open_popup(void) {
    if (!g_want_popup || g_popup_opened) return;
    g_popup_opened = true;
    g_popup_surface = wl_compositor_create_surface(g_compositor);
    struct xdg_surface* popup_xdg = xdg_wm_base_get_xdg_surface(g_xdg_wm_base, g_popup_surface);
    struct xdg_positioner* positioner = xdg_wm_base_create_positioner(g_xdg_wm_base);
    xdg_positioner_set_size(positioner, 100, 80);
    xdg_positioner_set_anchor_rect(positioner, 10, 10, 50, 50);
    xdg_positioner_set_anchor(positioner, XDG_POSITIONER_ANCHOR_BOTTOM);
    xdg_positioner_set_gravity(positioner, XDG_POSITIONER_GRAVITY_BOTTOM);
    xdg_surface_get_popup(popup_xdg, g_xdg_surface, positioner);
    xdg_positioner_destroy(positioner);
    xdg_surface_add_listener(popup_xdg, &popup_listener, NULL);
    wl_surface_commit(g_popup_surface);
    printf("POPUP_CREATED\n");
    fflush(stdout);
}

static void xdg_surface_configure(void* data, struct xdg_surface* xdg_surface, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(xdg_surface, serial);
    struct wl_buffer* buffer = make_buffer(g_cfg_w, g_cfg_h);
    if (buffer != NULL) {
        wl_surface_attach(g_surface, buffer, 0, 0);
        wl_surface_damage(g_surface, 0, 0, g_cfg_w > 0 ? g_cfg_w : 64,
                          g_cfg_h > 0 ? g_cfg_h : 64);
        wl_surface_commit(g_surface);
        wl_buffer_destroy(buffer);
        if (!g_mapped_printed) {
            g_mapped_printed = true;
            printf("MAP\n");
            fflush(stdout);
            maybe_open_popup();
        }
    }
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void wm_base_ping(void* data, struct xdg_wm_base* wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {.ping = wm_base_ping};

/* --- layer surface ---------------------------------------------------- */

static struct zwlr_layer_surface_v1* g_layer_surface;
static struct wl_surface* g_layer_wl_surface;

static void layer_configure(void* data, struct zwlr_layer_surface_v1* surface, uint32_t serial,
                            uint32_t width, uint32_t height) {
    (void)data;
    zwlr_layer_surface_v1_ack_configure(surface, serial);
    printf("LAYER_CONFIGURE %u %u\n", width, height);
    fflush(stdout);
    struct wl_buffer* buffer = make_buffer((int)width, (int)height);
    if (buffer != NULL) {
        wl_surface_attach(g_layer_wl_surface, buffer, 0, 0);
        wl_surface_damage(g_layer_wl_surface, 0, 0, width > 0 ? (int)width : 64,
                          height > 0 ? (int)height : 64);
        wl_surface_commit(g_layer_wl_surface);
        wl_buffer_destroy(buffer);
    }
}

static void layer_closed(void* data, struct zwlr_layer_surface_v1* surface) {
    (void)data;
    (void)surface;
    printf("LAYER_CLOSED\n");
    fflush(stdout);
    g_done = 1;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

/* --- registry / seat --------------------------------------------------- */

static void seat_capabilities(void* data, struct wl_seat* seat, uint32_t capabilities) {
    (void)data;
    (void)seat;
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) != 0) g_seat_has_keyboard = true;
}

static void seat_name(void* data, struct wl_seat* seat, const char* name) {
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void registry_global(void* data, struct wl_registry* registry, uint32_t name,
                            const char* interface, uint32_t version) {
    (void)data;
    if (strcmp(interface, "wl_compositor") == 0) {
        uint32_t v = version < 4 ? version : 4;
        g_compositor = wl_registry_bind(registry, name, &wl_compositor_interface, v);
    } else if (strcmp(interface, "wl_shm") == 0) {
        g_shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, "xdg_wm_base") == 0) {
        uint32_t v = version < 6 ? version : 6;
        g_xdg_wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, v);
        xdg_wm_base_add_listener(g_xdg_wm_base, &wm_base_listener, NULL);
    } else if (strcmp(interface, "wl_seat") == 0) {
        uint32_t v = version < 5 ? version : 5;
        g_seat = wl_registry_bind(registry, name, &wl_seat_interface, v);
        wl_seat_add_listener(g_seat, &seat_listener, NULL);
    } else if (strcmp(interface, "wl_output") == 0) {
        if (g_output == NULL) {
            g_output = wl_registry_bind(registry, name, &wl_output_interface,
                                        version < 2 ? version : 2);
        }
    } else if (strcmp(interface, "zwlr_layer_shell_v1") == 0) {
        uint32_t v = version < 4 ? version : 4;
        g_layer_shell = wl_registry_bind(registry, name, &zwlr_layer_shell_v1_interface, v);
    } else if (strcmp(interface, "zwp_virtual_keyboard_manager_v1") == 0) {
        g_vkbd_manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
    }
}

static void registry_remove(void* data, struct wl_registry* registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

/* --- helpers ----------------------------------------------------------- */

/* Dispatch events for up to `ms` milliseconds (canonical prepare/read). */
static void dispatch_for(int ms) {
    wl_display_flush(g_display);
    if (wl_display_prepare_read(g_display) != 0) {
        wl_display_dispatch_pending(g_display);
        return;
    }
    struct pollfd pfd = {.fd = wl_display_get_fd(g_display), .events = POLLIN};
    int rc = poll(&pfd, 1, ms);
    if (rc > 0 && (pfd.revents & POLLIN) != 0) {
        wl_display_read_events(g_display);
    } else {
        wl_display_cancel_read(g_display);
    }
    wl_display_dispatch_pending(g_display);
}

static int pump_until(int timeout_ms, bool (*pred)(void)) {
    int waited = 0;
    while (!g_done) {
        if (pred != NULL && pred()) return 0;
        if (timeout_ms >= 0 && waited >= timeout_ms) return -1;
        dispatch_for(50);
        waited += 50;
    }
    return -3;
}

static bool pred_true(void) { return true; }
static bool pred_seat_keyboard(void) { return g_seat_has_keyboard; }

static int run_toplevel(const char* app_id, const char* title, int stay_seconds) {
    g_surface = wl_compositor_create_surface(g_compositor);
    g_xdg_surface = xdg_wm_base_get_xdg_surface(g_xdg_wm_base, g_surface);
    xdg_surface_add_listener(g_xdg_surface, &xdg_surface_listener, NULL);
    g_toplevel = xdg_surface_get_toplevel(g_xdg_surface);
    xdg_toplevel_add_listener(g_toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_app_id(g_toplevel, app_id);
    xdg_toplevel_set_title(g_toplevel, title);
    wl_surface_commit(g_surface);
    wl_display_flush(g_display);
    printf("READY\n");
    fflush(stdout);
    if (stay_seconds > 0) {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        while (!g_done) {
            dispatch_for(50);
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec >= stay_seconds) break;
        }
    } else {
        while (!g_done) {
            dispatch_for(100);
        }
    }
    return 0;
}

static int run_layer(int top_height) {
    g_layer_wl_surface = wl_compositor_create_surface(g_compositor);
    g_layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        g_layer_shell, g_layer_wl_surface, g_output, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "fake-bar");
    zwlr_layer_surface_v1_add_listener(g_layer_surface, &layer_listener, NULL);
    zwlr_layer_surface_v1_set_anchor(g_layer_surface, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                                          ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                                          ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_size(g_layer_surface, 0, (uint32_t)top_height);
    zwlr_layer_surface_v1_set_exclusive_zone(g_layer_surface, top_height);
    zwlr_layer_surface_v1_set_margin(g_layer_surface, 0, 0, 0, 0);
    wl_surface_commit(g_layer_wl_surface);
    wl_display_flush(g_display);
    printf("LAYER_READY\n");
    fflush(stdout);
    while (!g_done) {
        dispatch_for(100);
    }
    return 0;
}

static int run_keys(const char* keys_spec) {
    if (pump_until(5000, pred_seat_keyboard) != 0) {
        fprintf(stderr, "seat keyboard capability never arrived\n");
        return 1;
    }
    struct zwp_virtual_keyboard_v1* keyboard =
        zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(g_vkbd_manager, g_seat);

    struct xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names rules = {0};
    rules.layout = "us";
    struct xkb_keymap* keymap =
        xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (keymap == NULL) {
        fprintf(stderr, "failed to build us keymap\n");
        return 1;
    }
    struct xkb_state* kb_state = xkb_state_new(keymap);
    char* keymap_str = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = strlen(keymap_str);
    int fd = memfd_create("fake-keymap", MFD_CLOEXEC);
    if (fd < 0 || write(fd, keymap_str, size) < 0) {
        perror("keymap fd");
        return 1;
    }
    zwp_virtual_keyboard_v1_keymap(keyboard, ZWP_VIRTUAL_KEYBOARD_V1_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
    close(fd);
    /* Ensure the server has processed creation + keymap before keys. */
    wl_display_flush(g_display);
    wl_display_roundtrip(g_display);
    free(keymap_str);

    /* Parse "125,16" -> press 125, press 16, release 16, release 125. */
    int codes[32];
    int count = 0;
    char* copy = strdup(keys_spec);
    char* save = NULL;
    for (char* tok = strtok_r(copy, ",", &save); tok != NULL && count < 32;
         tok = strtok_r(NULL, ",", &save)) {
        codes[count++] = atoi(tok);
    }
    free(copy);
    uint32_t time_ms = 1000;
    /* wlroots expects xkb keycodes (evdev + 8) at its keyboard layer, the
       same convention wtype uses; our --keys arguments are evdev codes. */
    const uint32_t EVDEV_OFFSET = 8;
    for (int i = 0; i < count; ++i) {
        xkb_state_update_key(kb_state, (uint32_t)codes[i] + EVDEV_OFFSET, XKB_KEY_DOWN);
        zwp_virtual_keyboard_v1_modifiers(
            keyboard, xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_LATCHED),
            xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_LOCKED), 0);
        zwp_virtual_keyboard_v1_key(keyboard, time_ms, (uint32_t)codes[i] + EVDEV_OFFSET, 1);
        time_ms += 20;
        wl_display_flush(g_display);
        dispatch_for(30);
    }
    for (int i = count - 1; i >= 0; --i) {
        xkb_state_update_key(kb_state, (uint32_t)codes[i] + EVDEV_OFFSET, XKB_KEY_UP);
        zwp_virtual_keyboard_v1_modifiers(
            keyboard, xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_DEPRESSED),
            xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_LATCHED),
            xkb_state_serialize_mods(kb_state, XKB_STATE_MODS_LOCKED), 0);
        zwp_virtual_keyboard_v1_key(keyboard, time_ms, (uint32_t)codes[i] + EVDEV_OFFSET, 0);
        time_ms += 20;
        wl_display_flush(g_display);
        dispatch_for(30);
    }
    xkb_state_unref(kb_state);
    xkb_keymap_unref(keymap);
    xkb_context_unref(context);
    printf("KEYS_SENT\n");
    fflush(stdout);
    return 0;
}

int main(int argc, char** argv) {
    const char* app_id = "fake";
    const char* title = "Fake";
    int layer_top = 0;
    const char* keys = NULL;
    int stay = 0;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--app-id") == 0 && i + 1 < argc) {
            app_id = argv[++i];
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title = argv[++i];
        } else if (strcmp(argv[i], "--layer-top") == 0 && i + 1 < argc) {
            layer_top = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--keys") == 0 && i + 1 < argc) {
            keys = argv[++i];
        } else if (strcmp(argv[i], "--popup") == 0) {
            g_want_popup = true;
        } else if (strcmp(argv[i], "--stay") == 0 && i + 1 < argc) {
            stay = atoi(argv[++i]);
        } else {
            fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    g_display = wl_display_connect(NULL);
    if (g_display == NULL) {
        fprintf(stderr, "failed to connect to Wayland display\n");
        return 1;
    }
    struct wl_registry* registry = wl_display_get_registry(g_display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(g_display);

    if (keys != NULL) {
        if (g_vkbd_manager == NULL || g_seat == NULL) {
            fprintf(stderr, "missing virtual keyboard manager or seat\n");
            return 1;
        }
        return run_keys(keys);
    }
    if (layer_top > 0) {
        if (g_layer_shell == NULL || g_compositor == NULL || g_shm == NULL) {
            fprintf(stderr, "missing layer shell/compositor/shm globals\n");
            return 1;
        }
        return run_layer(layer_top);
    }
    if (g_compositor == NULL || g_shm == NULL || g_xdg_wm_base == NULL) {
        fprintf(stderr, "missing compositor/shm/xdg_wm_base globals\n");
        return 1;
    }
    return run_toplevel(app_id, title, stay);
}
