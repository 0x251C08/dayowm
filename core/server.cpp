// core/server.cpp - wlroots adapter. See core/server.h.

#include "core/server.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <unordered_map>

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include <libinput.h>
#include <wlr/backend/headless.h>
#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_idle_inhibit_v1.h>
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/util/log.h>
#include <wlr/xwayland/xwayland.h>
#include <xkbcommon/xkbcommon-keysyms.h>

}  // extern "C"

#include "core/ipc.h"
#include "render/render.h"

namespace {

int g_sigchld_pipe_write = -1;

void handle_sigchld(int signal_number) {
    (void)signal_number;
    if (g_sigchld_pipe_write >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(g_sigchld_pipe_write, &byte, 1);
        (void)ignored;
    }
}

int handle_term_signal(int signal_number, void* data) {
    (void)signal_number;
    wl_display_terminate(static_cast<wl_display*>(data));
    return 0;
}

std::uint32_t translate_modifiers(std::uint32_t wlr_mods) {
    std::uint32_t result = 0;
    if ((wlr_mods & WLR_MODIFIER_SHIFT) != 0) {
        result |= dayo::ModShift;
    }
    if ((wlr_mods & WLR_MODIFIER_CTRL) != 0) {
        result |= dayo::ModCtrl;
    }
    if ((wlr_mods & WLR_MODIFIER_ALT) != 0) {
        result |= dayo::ModAlt;
    }
    if ((wlr_mods & WLR_MODIFIER_LOGO) != 0) {
        result |= dayo::ModSuper;
    }
    return result;
}

std::uint32_t button_code(dayo::MouseButton button) {
    switch (button) {
        case dayo::MouseButton::Left:
            return BTN_LEFT;
        case dayo::MouseButton::Right:
            return BTN_RIGHT;
        case dayo::MouseButton::Middle:
            return BTN_MIDDLE;
        case dayo::MouseButton::Back:
            return BTN_SIDE;
        case dayo::MouseButton::Forward:
            return BTN_EXTRA;
    }
    return BTN_LEFT;
}

bool parse_headless_size(const char* text, int& width, int& height) {
    if (text == nullptr) {
        return false;
    }
    int parsed_w = 0;
    int parsed_h = 0;
    if (std::sscanf(text, "%dx%d", &parsed_w, &parsed_h) != 2 || parsed_w <= 0 ||
        parsed_h <= 0) {
        return false;
    }
    width = parsed_w;
    height = parsed_h;
    return true;
}

void set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

}  // namespace

#define DAYO_CONTAINER_OF(ptr, type, member) \
    (reinterpret_cast<type*>(reinterpret_cast<char*>(ptr) - offsetof(type, member)))

namespace dayo {

Server::Server(Config config, std::string config_path)
    : config_(config), config_path_(std::move(config_path)), core_(config_) {}

Server::~Server() = default;

void Server::terminate() {
    if (display_ != nullptr) {
        wl_display_terminate(display_);
    }
}

// ---------------------------------------------------------------------------
// Listener trampolines (listener.data points at Server / window / output)
// ---------------------------------------------------------------------------

namespace {

void notify_new_output(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, backend_new_output_);
    server->on_new_output(static_cast<wlr_output*>(data));
}

void notify_new_input(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, backend_new_input_);
    server->on_new_input(static_cast<wlr_input_device*>(data));
}

void notify_new_virtual_keyboard(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, virtual_keyboard_new_);
    server->on_new_virtual_keyboard(static_cast<wlr_virtual_keyboard_v1*>(data));
}

void notify_new_virtual_pointer(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, virtual_pointer_new_);
    server->on_new_virtual_pointer(
        static_cast<wlr_virtual_pointer_v1_new_pointer_event*>(data));
}

void notify_new_toplevel(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, xdg_new_toplevel_);
    server->on_new_xdg_toplevel(static_cast<wlr_xdg_toplevel*>(data));
}

void notify_new_popup(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, xdg_new_popup_);
    (void)listener;
    server->handle_new_popup(static_cast<wlr_xdg_popup*>(data));
}

void notify_new_layer(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, layer_new_surface_);
    server->on_new_layer_surface(static_cast<wlr_layer_surface_v1*>(data));
}

void notify_new_xwayland(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, xwayland_new_surface_);
    server->on_new_xwayland_surface(static_cast<wlr_xwayland_surface*>(data));
}

void notify_xwayland_ready(wl_listener* listener, void* data) {
    (void)listener;
    auto* xwayland = static_cast<wlr_xwayland*>(data);
    if (xwayland != nullptr && xwayland->display_name != nullptr) {
        ::setenv("DISPLAY", xwayland->display_name, 1);
        wlr_log(WLR_INFO, "Xwayland ready on %s", xwayland->display_name);
    }
}

void notify_request_set_cursor(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, seat_request_set_cursor_);
    auto* event = static_cast<wlr_seat_pointer_request_set_cursor_event*>(data);
    if (server->seat_ != nullptr && server->seat_->pointer_state.focused_client != nullptr &&
        server->seat_->pointer_state.focused_client == event->seat_client) {
        wlr_cursor_set_surface(server->cursor_, event->surface, event->hotspot_x,
                               event->hotspot_y);
    }
}

void notify_activation_request(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, activation_request_);
    auto* event = static_cast<wlr_xdg_activation_v1_request_activate_event*>(data);
    if (event == nullptr || event->surface == nullptr) {
        return;
    }
    if (ServerWindow* window = server->window_by_surface(event->surface)) {
        if (window->core_id != 0) {
            server->core_.request_activate(window->core_id);
            server->arrange_and_apply();
            server->apply_focus();
        }
    }
}

void notify_group_key(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, keyboard_group_key_);
    auto* event = static_cast<wlr_keyboard_key_event*>(data);
    server->on_keyboard_key(server->keyboard_group_ != nullptr
                                ? &server->keyboard_group_->keyboard
                                : nullptr,
                            event);
}

void notify_group_modifiers(wl_listener* listener, void* data) {
    auto* server = DAYO_CONTAINER_OF(listener, Server, keyboard_group_modifiers_);
    (void)data;
    if (server->keyboard_group_ != nullptr && server->seat_ != nullptr) {
        wlr_seat_keyboard_notify_modifiers(server->seat_,
                                           &server->keyboard_group_->keyboard.modifiers);
    }
}

void notify_output_frame(wl_listener* listener, void* data) {
    auto* sout = DAYO_CONTAINER_OF(listener, ServerOutput, frame);
    (void)data;
    if (sout->scene_output != nullptr) {
        wlr_scene_output_commit(sout->scene_output, nullptr);
    }
}

void notify_output_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* sout = DAYO_CONTAINER_OF(listener, ServerOutput, destroy);
    sout->server->remove_server_output(*sout);
}

void notify_output_request_state(wl_listener* listener, void* data) {
    (void)data;
    auto* sout = DAYO_CONTAINER_OF(listener, ServerOutput, request_state);
    sout->server->apply_output_config(*sout);
    sout->server->arrange_and_apply();
}

void notify_window_surface_map(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, surface_map);
    window->server->map_window(*window);
}

void notify_window_surface_unmap(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, surface_unmap);
    window->server->unmap_window(*window);
}

void notify_window_surface_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, surface_destroy);
    window->server->destroy_window(*window);
}

void notify_window_surface_commit(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, surface_commit);
    if (window->kind == ServerWindow::Kind::Xdg && !window->initial_configure_sent &&
        window->xdg_surface != nullptr) {
        // wlroots 0.20 requires the surface to be initialized (first
        // commit) before a configure may be scheduled; send the initial
        // configure now that the client has committed.
        window->initial_configure_sent = true;
        wlr_xdg_surface_schedule_configure(window->xdg_surface);
    }
}

void notify_toplevel_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_destroy);
    window->server->destroy_window(*window);
}

void notify_toplevel_set_title(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_set_title);
    if (window->core_id != 0 && window->toplevel != nullptr && window->toplevel->title != nullptr) {
        window->server->core_.set_window_title(window->core_id, window->toplevel->title);
    }
}

void notify_toplevel_set_app_id(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_set_app_id);
    if (window->core_id != 0 && window->toplevel != nullptr &&
        window->toplevel->app_id != nullptr) {
        window->server->core_.set_window_app_id(window->core_id, window->toplevel->app_id);
    }
}

void notify_toplevel_request_maximize(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_request_maximize);
    // Maximise requests are answered with a configure; the window stays
    // managed by the layout (fullscreen is the dedicated toggle).
    window->server->arrange_and_apply();
}

void notify_toplevel_request_fullscreen(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_request_fullscreen);
    if (window->core_id != 0 && window->toplevel != nullptr) {
        window->server->core_.set_fullscreen(window->core_id,
                                             window->toplevel->requested.fullscreen);
        window->server->arrange_and_apply();
        window->server->apply_focus();
    }
}

void notify_toplevel_request_minimize(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_request_minimize);
    (void)window;
    // No minimisation in v0.1.0; ignore (window remains visible).
}

void notify_toplevel_request_move(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_request_move);
    window->server->start_drag(*window, false, 0);
}

void notify_toplevel_request_resize(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_request_resize);
    window->server->start_drag(*window, true, 0);
}

void notify_toplevel_request_show_menu(wl_listener* listener, void* data) {
    (void)data;
    (void)listener;
}

void notify_toplevel_set_parent(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, toplevel_set_parent);
    (void)window;
    // Parentage is picked up at map time; changes after mapping are ignored.
}

void notify_xsurf_request_configure(wl_listener* listener, void* data) {
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_configure);
    auto* event = static_cast<wlr_xwayland_surface_configure_event*>(data);
    if (window->core_id == 0 || event == nullptr) {
        return;
    }
    const WindowState* state = window->server->core_.window(window->core_id);
    if (state != nullptr && state->floating) {
        window->server->core_.set_floating_geo(
            window->core_id,
            WmRect{event->x, event->y, static_cast<int>(event->width),
                   static_cast<int>(event->height)});
        window->server->arrange_and_apply();
    } else {
        window->server->arrange_and_apply();
    }
}

void notify_xsurf_request_move(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_move);
    window->server->start_drag(*window, false, 0);
}

void notify_xsurf_request_resize(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_resize);
    window->server->start_drag(*window, true, 0);
}

void notify_xsurf_request_maximize(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_maximize);
    window->server->arrange_and_apply();
}

void notify_xsurf_request_fullscreen(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_fullscreen);
    if (window->core_id != 0 && window->xsurface != nullptr) {
        window->server->core_.set_fullscreen(window->core_id, window->xsurface->fullscreen);
        window->server->arrange_and_apply();
        window->server->apply_focus();
    }
}

void notify_xsurf_request_close(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_close);
    window->server->send_close(*window);
}

void notify_xsurf_request_activate(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_request_activate);
    if (window->core_id != 0) {
        window->server->core_.request_activate(window->core_id);
        window->server->arrange_and_apply();
        window->server->apply_focus();
    }
}

void notify_xsurf_associate(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_associate);
    window->server->map_window(*window);
}

void notify_xsurf_dissociate(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_dissociate);
    window->server->unmap_window(*window);
}

void notify_xsurf_set_title(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_set_title);
    if (window->core_id != 0 && window->xsurface != nullptr && window->xsurface->title != nullptr) {
        window->server->core_.set_window_title(window->core_id, window->xsurface->title);
    }
}

void notify_xsurf_set_class(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_set_class);
    if (window->core_id != 0 && window->xsurface != nullptr && window->xsurface->class_ != nullptr) {
        window->server->core_.set_window_app_id(window->core_id, window->xsurface->class_);
    }
}

void notify_xsurf_set_geometry(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_set_geometry);
    if (window->unmanaged && window->surface_tree != nullptr && window->xsurface != nullptr) {
        wlr_scene_node_set_position(&window->surface_tree->node, window->xsurface->x,
                                    window->xsurface->y);
    }
}

void notify_xsurf_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* window = DAYO_CONTAINER_OF(listener, ServerWindow, xsurf_destroy);
    if (window->kind == ServerWindow::Kind::Xwayland) {
        window->server->destroy_window(*window);
    }
}

void notify_layer_surface_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, surface_destroy);
    wl_list_remove(&entry->surface_map.link);
    wl_list_remove(&entry->surface_unmap.link);
    wl_list_remove(&entry->surface_commit.link);
    wl_list_remove(&entry->surface_destroy.link);
    entry->surface_listeners_attached = false;
}

void notify_layer_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, layer_destroy);
    // wlroots asserts these lists are empty during destroy: unlink first.
    wl_list_remove(&entry->layer_destroy.link);
    wl_list_remove(&entry->layer_new_popup.link);
    if (entry->surface_listeners_attached && entry->layer != nullptr &&
        entry->layer->surface != nullptr) {
        wl_list_remove(&entry->surface_map.link);
        wl_list_remove(&entry->surface_unmap.link);
        wl_list_remove(&entry->surface_commit.link);
        wl_list_remove(&entry->surface_destroy.link);
        entry->surface_listeners_attached = false;
    }
    Server* server = entry->server;
    for (auto it = server->layers_.begin(); it != server->layers_.end(); ++it) {
        if (it->get() == entry) {
            server->layers_.erase(it);
            break;
        }
    }
}

void notify_layer_surface_map(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, surface_map);
    entry->mapped = true;
    entry->server->mark_layers_dirty(entry->output);
    entry->server->arrange_and_apply();
}

void notify_layer_surface_unmap(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, surface_unmap);
    entry->mapped = false;
    if (entry->server->keyboard_focus_layer_surface_ != nullptr &&
        entry->layer != nullptr && entry->layer->surface == entry->server->keyboard_focus_layer_surface_) {
        entry->server->keyboard_focus_layer_surface_ = nullptr;
        entry->server->apply_focus();
    }
    entry->server->mark_layers_dirty(entry->output);
    entry->server->arrange_and_apply();
}

void notify_layer_surface_commit(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, surface_commit);
    entry->server->mark_layers_dirty(entry->output);
    entry->server->arrange_and_apply();
}

void notify_layer_new_popup(wl_listener* listener, void* data) {
    auto* entry = DAYO_CONTAINER_OF(listener, LayerEntry, layer_new_popup);
    (void)entry;
    entry->server->handle_new_popup(static_cast<wlr_xdg_popup*>(data));
}

void notify_input_destroy(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, destroy);
    // wlroots asserts the destroy listener list is empty once the device
    // finishes teardown: unlink everything this entry owns first.
    wl_list_remove(&entry->destroy.link);
    if (entry->device != nullptr) {
        switch (entry->device->type) {
            case WLR_INPUT_DEVICE_POINTER:
                wl_list_remove(&entry->motion.link);
                wl_list_remove(&entry->motion_absolute.link);
                wl_list_remove(&entry->button.link);
                wl_list_remove(&entry->axis.link);
                wl_list_remove(&entry->frame.link);
                break;
            case WLR_INPUT_DEVICE_TOUCH:
                wl_list_remove(&entry->touch_down.link);
                wl_list_remove(&entry->touch_up.link);
                wl_list_remove(&entry->touch_motion.link);
                wl_list_remove(&entry->touch_cancel.link);
                break;
            default:
                break;
        }
    }
    if (entry->key_listener_attached) {
        wl_list_remove(&entry->key.link);
        entry->key_listener_attached = false;
    }
    Server* server = entry->server;
    wlr_input_device* device = entry->device;
    if (device != nullptr && device->type == WLR_INPUT_DEVICE_KEYBOARD &&
        server->keyboard_group_ != nullptr) {
        wlr_keyboard_group_remove_keyboard(server->keyboard_group_,
                                           wlr_keyboard_from_input_device(device));
    }
    for (auto it = server->input_entries_.begin(); it != server->input_entries_.end(); ++it) {
        if (it->get() == entry) {
            server->input_entries_.erase(it);
            break;
        }
    }
}

void notify_device_key_debug(wl_listener* listener, void* data) {
    (void)listener;
    auto* event = static_cast<wlr_keyboard_key_event*>(data);
    wlr_log(WLR_DEBUG, "device key event keycode=%u state=%d update_state=%d", event->keycode,
            event->state, event->update_state ? 1 : 0);
}

void notify_pointer_motion(wl_listener* listener, void* data) {
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, motion);
    auto* event = static_cast<wlr_pointer_motion_event*>(data);
    entry->server->on_pointer_motion(0, 0, event->time_msec, &event->pointer->base, false,
                                     event->delta_x, event->delta_y);
}

void notify_pointer_motion_absolute(wl_listener* listener, void* data) {
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, motion_absolute);
    auto* event = static_cast<wlr_pointer_motion_absolute_event*>(data);
    entry->server->on_pointer_motion(0, 0, event->time_msec, &event->pointer->base, true,
                                     event->x, event->y);
}

void notify_pointer_button(wl_listener* listener, void* data) {
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, button);
    auto* event = static_cast<wlr_pointer_button_event*>(data);
    entry->server->on_pointer_button(event);
}

void notify_pointer_axis(wl_listener* listener, void* data) {
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, axis);
    auto* event = static_cast<wlr_pointer_axis_event*>(data);
    entry->server->on_pointer_axis(event);
}

void notify_pointer_frame(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, frame);
    if (entry->server->seat_ != nullptr && !entry->server->dragging_) {
        wlr_seat_pointer_notify_frame(entry->server->seat_);
    }
}

void notify_touch_down(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, touch_down);
    auto* event = static_cast<wlr_touch_down_event*>(data);
    double lx = 0;
    double ly = 0;
    wlr_cursor_absolute_to_layout_coords(entry->server->cursor_, entry->device, event->x, event->y,
                                         &lx, &ly);
    wlr_cursor_warp(entry->server->cursor_, entry->device, lx, ly);
    entry->server->process_pointer_focus(event->time_msec);
    wlr_seat_touch_notify_down(entry->server->seat_, entry->server->pointer_surface_,
                               event->time_msec, event->touch_id, lx, ly);
}

void notify_touch_motion(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, touch_motion);
    auto* event = static_cast<wlr_touch_motion_event*>(data);
    double lx = 0;
    double ly = 0;
    wlr_cursor_absolute_to_layout_coords(entry->server->cursor_, entry->device, event->x, event->y,
                                         &lx, &ly);
    wlr_seat_touch_notify_motion(entry->server->seat_, event->time_msec, event->touch_id, lx, ly);
}

void notify_touch_up(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, touch_up);
    auto* event = static_cast<wlr_touch_up_event*>(data);
    wlr_seat_touch_notify_up(entry->server->seat_, event->time_msec, event->touch_id);
}

void notify_touch_cancel(wl_listener* listener, void* data) {
    (void)data;
    auto* entry = DAYO_CONTAINER_OF(listener, InputEntry, touch_cancel);
    auto* event = static_cast<wlr_touch_cancel_event*>(data);
    if (struct wlr_touch_point* point =
            wlr_seat_touch_get_point(entry->server->seat_, event->touch_id)) {
        wlr_seat_touch_notify_cancel(entry->server->seat_, point->client);
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Globals / setup
// ---------------------------------------------------------------------------

bool Server::create_globals() {
    display_ = wl_display_create();
    if (display_ == nullptr) {
        wlr_log(WLR_ERROR, "failed to create wl_display");
        return false;
    }
    wl_event_loop* loop = wl_display_get_event_loop(display_);

    const char* headless_env = std::getenv("DAYO_HEADLESS_OUTPUT");
    int headless_w = 1280;
    int headless_h = 720;
    const bool want_headless_output =
        headless_env != nullptr && parse_headless_size(headless_env, headless_w, headless_h);
    if (want_headless_output) {
        backend_ = wlr_headless_backend_create(loop);
    } else {
        backend_ = wlr_backend_autocreate(loop, &session_);
    }
    if (backend_ == nullptr) {
        wlr_log(WLR_ERROR, "failed to create backend");
        return false;
    }

    renderer_ = wlr_renderer_autocreate(backend_);
    if (renderer_ == nullptr) {
        wlr_log(WLR_ERROR, "failed to create renderer");
        return false;
    }
    allocator_ = wlr_allocator_autocreate(backend_, renderer_);
    if (want_headless_output) {
        // Add the headless output only now: outputs created before the
        // renderer exists have no renderer for their hardware cursor.
        wlr_headless_add_output(backend_, static_cast<unsigned int>(headless_w),
                                static_cast<unsigned int>(headless_h));
        wlr_log(WLR_INFO, "headless backend with %dx%d output (DAYO_HEADLESS_OUTPUT)",
                headless_w, headless_h);
    }
    wlr_renderer_init_wl_display(renderer_, display_);
    wlr_renderer_init_wl_shm(renderer_, display_);

    compositor_ = wlr_compositor_create(display_, 6, renderer_);
    wlr_subcompositor_create(display_);
    wlr_data_device_manager_create(display_);
    wlr_data_control_manager_v1_create(display_);
    wlr_viewporter_create(display_);
    wlr_fractional_scale_manager_v1_create(display_, 1);

    scene_ = wlr_scene_create();
    if (scene_ == nullptr) {
        wlr_log(WLR_ERROR, "failed to create scene graph");
        return false;
    }
    if (wlr_linux_dmabuf_v1* dmabuf =
            wlr_linux_dmabuf_v1_create_with_renderer(display_, 4, renderer_)) {
        wlr_scene_set_linux_dmabuf_v1(scene_, dmabuf);
    }

    output_layout_ = wlr_output_layout_create(display_);
    wlr_scene_attach_output_layout(scene_, output_layout_);

    bg_tree_ = wlr_scene_tree_create(&scene_->tree);
    layer_bg_tree_ = wlr_scene_tree_create(&scene_->tree);
    layer_bottom_tree_ = wlr_scene_tree_create(&scene_->tree);
    tiled_tree_ = wlr_scene_tree_create(&scene_->tree);
    floating_tree_ = wlr_scene_tree_create(&scene_->tree);
    layer_top_tree_ = wlr_scene_tree_create(&scene_->tree);
    layer_overlay_tree_ = wlr_scene_tree_create(&scene_->tree);
    fullscreen_tree_ = wlr_scene_tree_create(&scene_->tree);

    seat_ = wlr_seat_create(display_, "seat0");
    seat_request_set_cursor_.notify = notify_request_set_cursor;
    if (seat_ != nullptr) {
        wl_signal_add(&seat_->events.request_set_cursor, &seat_request_set_cursor_);
    }

    cursor_ = wlr_cursor_create();
    if (cursor_ != nullptr && output_layout_ != nullptr) {
        wlr_cursor_attach_output_layout(cursor_, output_layout_);
    }
    apply_cursor_theme();

    keyboard_group_ = wlr_keyboard_group_create();
    if (keyboard_group_ != nullptr) {
        // The seat only advertises a keyboard once the group has a keymap.
        apply_keymap();
        if (seat_ != nullptr) {
            wlr_seat_set_keyboard(seat_, &keyboard_group_->keyboard);
        }
    }
    if (keyboard_group_ != nullptr) {
        keyboard_group_key_.notify = notify_group_key;
        wl_signal_add(&keyboard_group_->keyboard.events.key, &keyboard_group_key_);
        keyboard_group_modifiers_.notify = notify_group_modifiers;
        wl_signal_add(&keyboard_group_->keyboard.events.modifiers, &keyboard_group_modifiers_);
    }

    xdg_shell_ = wlr_xdg_shell_create(display_, 6);
    if (xdg_shell_ != nullptr) {
        xdg_new_toplevel_.notify = notify_new_toplevel;
        wl_signal_add(&xdg_shell_->events.new_toplevel, &xdg_new_toplevel_);
        xdg_new_popup_.notify = notify_new_popup;
        wl_signal_add(&xdg_shell_->events.new_popup, &xdg_new_popup_);
    }

    layer_shell_ = wlr_layer_shell_v1_create(display_, 4);
    if (layer_shell_ != nullptr) {
        layer_new_surface_.notify = notify_new_layer;
        wl_signal_add(&layer_shell_->events.new_surface, &layer_new_surface_);
    }

    output_manager_ = wlr_output_manager_v1_create(display_);
    wlr_xdg_output_manager_v1_create(display_, output_layout_);
    wlr_screencopy_manager_v1_create(display_);
    wlr_idle_inhibit_v1_create(display_);
    virtual_keyboard_manager_ = wlr_virtual_keyboard_manager_v1_create(display_);
    if (virtual_keyboard_manager_ != nullptr) {
        virtual_keyboard_new_.notify = notify_new_virtual_keyboard;
        wl_signal_add(&virtual_keyboard_manager_->events.new_virtual_keyboard,
                      &virtual_keyboard_new_);
    }
    virtual_pointer_manager_ = wlr_virtual_pointer_manager_v1_create(display_);
    if (virtual_pointer_manager_ != nullptr) {
        virtual_pointer_new_.notify = notify_new_virtual_pointer;
        wl_signal_add(&virtual_pointer_manager_->events.new_virtual_pointer,
                      &virtual_pointer_new_);
    }

    activation_ = wlr_xdg_activation_v1_create(display_);
    if (activation_ != nullptr) {
        activation_request_.notify = notify_activation_request;
        wl_signal_add(&activation_->events.request_activate, &activation_request_);
    }

    backend_new_output_.notify = notify_new_output;
    wl_signal_add(&backend_->events.new_output, &backend_new_output_);
    backend_new_input_.notify = notify_new_input;
    wl_signal_add(&backend_->events.new_input, &backend_new_input_);

    if (config_.core.xwayland) {
        create_xwayland();
    }
    rebuild_bindings();
    apply_keymap();
    update_seat_capabilities();
    return true;
}

void Server::create_xwayland() {
    if (xwayland_ != nullptr || display_ == nullptr || compositor_ == nullptr) {
        return;
    }
    xwayland_ = wlr_xwayland_create(display_, compositor_, true);
    if (xwayland_ == nullptr) {
        wlr_log(WLR_ERROR, "failed to create Xwayland server object");
        return;
    }
    if (seat_ != nullptr) {
        wlr_xwayland_set_seat(xwayland_, seat_);
    }
    xwayland_new_surface_.notify = notify_new_xwayland;
    wl_signal_add(&xwayland_->events.new_surface, &xwayland_new_surface_);
    xwayland_ready_.notify = notify_xwayland_ready;
    wl_signal_add(&xwayland_->events.ready, &xwayland_ready_);
    wlr_log(WLR_INFO, "Xwayland support enabled");
}

void Server::destroy_xwayland() {
    if (xwayland_ == nullptr) {
        return;
    }
    wl_list_remove(&xwayland_new_surface_.link);
    wl_list_remove(&xwayland_ready_.link);
    wlr_xwayland_destroy(xwayland_);
    xwayland_ = nullptr;
    ::unsetenv("DISPLAY");
}

void Server::apply_cursor_theme() {
    if (cursor_manager_ != nullptr) {
        wlr_xcursor_manager_destroy(cursor_manager_);
        cursor_manager_ = nullptr;
    }
    const char* name = config_.core.cursor_theme.empty() ? nullptr : config_.core.cursor_theme.c_str();
    const int size = std::max(1, config_.core.cursor_size);
    cursor_manager_ = wlr_xcursor_manager_create(name, static_cast<std::uint32_t>(size));
    if (cursor_manager_ == nullptr) {
        return;
    }
    wlr_xcursor_manager_load(cursor_manager_, 1.0f);
    for (const auto& sout : outputs_) {
        if (sout->output != nullptr) {
            wlr_xcursor_manager_load(cursor_manager_, sout->output->scale);
        }
    }
    set_default_cursor();
}

void Server::set_default_cursor() {
    if (cursor_ != nullptr && cursor_manager_ != nullptr) {
        wlr_cursor_set_xcursor(cursor_, cursor_manager_, "left_ptr");
    }
}

void Server::rebuild_bindings() {
    bindings_.clear();
    for (const Binding& binding : config_.bindings) {
        CompiledBinding compiled;
        compiled.action = binding.action;
        compiled.type = binding.chord.type;
        compiled.modifiers = binding.chord.modifiers;
        if (binding.chord.type == ChordType::Key) {
            compiled.keysym =
                xkb_keysym_from_name(binding.chord.key.c_str(), XKB_KEYSYM_CASE_INSENSITIVE);
            if (compiled.keysym == XKB_KEY_NoSymbol) {
                wlr_log(WLR_ERROR, "unknown keysym '%s' in binding (line %d); it will never trigger",
                        binding.chord.key.c_str(), binding.line);
            }
        } else if (binding.chord.type == ChordType::MouseButton) {
            compiled.button = button_code(binding.chord.button);
        } else {
            compiled.wheel = binding.chord.wheel;
        }
        bindings_.push_back(std::move(compiled));
    }
}

void Server::apply_keymap() {
    if (keyboard_group_ == nullptr) {
        return;
    }
    xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (context == nullptr) {
        return;
    }
    const InputSettings& input = config_.input;
    auto* keymap = [&]() {
        xkb_rule_names rules{};
        rules.layout = input.keyboard_layout.empty() ? "us" : input.keyboard_layout.c_str();
        rules.variant = input.keyboard_variant.empty() ? nullptr : input.keyboard_variant.c_str();
        rules.model = input.keyboard_model.empty() ? nullptr : input.keyboard_model.c_str();
        rules.options = input.keyboard_options.empty() ? nullptr : input.keyboard_options.c_str();
        if (xkb_keymap* created = xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS)) {
            return created;
        }
        xkb_rule_names fallback{};
        fallback.layout = "us";
        return xkb_keymap_new_from_names(context, &fallback, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }();
    if (keymap != nullptr) {
        wlr_keyboard_set_keymap(&keyboard_group_->keyboard, keymap);
        xkb_keymap_unref(keymap);
    } else {
        wlr_log(WLR_ERROR, "failed to compile keymap for layout '%s'", input.keyboard_layout.c_str());
    }
    xkb_context_unref(context);
    wlr_keyboard_set_repeat_info(&keyboard_group_->keyboard, input.repeat_rate, input.repeat_delay);
}

void Server::apply_libinput_settings(wlr_input_device* device) {
    if (device == nullptr || !wlr_input_device_is_libinput(device)) {
        return;
    }
    libinput_device* libinput = wlr_libinput_get_device_handle(device);
    if (libinput == nullptr) {
        return;
    }
    const InputSettings& input = config_.input;
    if (libinput_device_config_accel_is_available(libinput)) {
        libinput_device_config_accel_set_profile(
            libinput, input.accel_profile == AccelProfile::Flat
                          ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT
                          : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE);
        libinput_device_config_accel_set_speed(libinput, input.pointer_accel);
    }
    libinput_device_config_scroll_set_natural_scroll_enabled(libinput, input.natural_scroll);
    if (libinput_device_config_tap_get_finger_count(libinput) > 0) {
        libinput_device_config_tap_set_enabled(
            libinput, input.tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED
                                         : LIBINPUT_CONFIG_TAP_DISABLED);
        libinput_device_config_tap_set_drag_enabled(libinput,
                                                    input.tap_and_drag ? LIBINPUT_CONFIG_DRAG_ENABLED
                                                                       : LIBINPUT_CONFIG_DRAG_DISABLED);
        libinput_device_config_tap_set_drag_lock_enabled(
            libinput, input.drag_lock ? LIBINPUT_CONFIG_DRAG_LOCK_ENABLED
                                      : LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
    }
    libinput_device_config_left_handed_set(libinput, input.left_handed);
    libinput_device_config_middle_emulation_set_enabled(
        libinput, input.middle_emulation ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                                         : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
    if (libinput_device_config_click_get_methods(libinput) != LIBINPUT_CONFIG_CLICK_METHOD_NONE) {
        libinput_config_click_method method = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
        switch (input.click_method) {
            case ClickMethod::ClickFinger:
                method = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
                break;
            case ClickMethod::None:
                method = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
                break;
            case ClickMethod::ButtonAreas:
                method = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
                break;
        }
        libinput_device_config_click_set_method(libinput, method);
    }
    if (libinput_device_config_scroll_get_methods(libinput) != LIBINPUT_CONFIG_SCROLL_NO_SCROLL) {
        libinput_config_scroll_method method = LIBINPUT_CONFIG_SCROLL_2FG;
        switch (input.scroll_method) {
            case ScrollMethod::Edge:
                method = LIBINPUT_CONFIG_SCROLL_EDGE;
                break;
            case ScrollMethod::Button:
                method = LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN;
                break;
            case ScrollMethod::None:
                method = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
                break;
            case ScrollMethod::TwoFinger:
                method = LIBINPUT_CONFIG_SCROLL_2FG;
                break;
        }
        libinput_device_config_scroll_set_method(libinput, method);
    }
    libinput_device_config_dwt_set_enabled(libinput, input.disable_while_typing
                                                               ? LIBINPUT_CONFIG_DWT_ENABLED
                                                               : LIBINPUT_CONFIG_DWT_DISABLED);
}

// ---------------------------------------------------------------------------
// Outputs
// ---------------------------------------------------------------------------

ServerOutput* Server::find_server_output(wlr_output* output) {
    for (const auto& sout : outputs_) {
        if (sout->output == output) {
            return sout.get();
        }
    }
    return nullptr;
}

ServerOutput* Server::find_server_output(const std::string& name) {
    for (const auto& sout : outputs_) {
        if (sout->name == name) {
            return sout.get();
        }
    }
    return nullptr;
}

void Server::on_new_output(wlr_output* output) {
    auto sout = std::make_unique<ServerOutput>();
    sout->server = this;
    sout->output = output;
    sout->name = output->name != nullptr ? output->name : "unknown";
    sout->frame.notify = notify_output_frame;
    wl_signal_add(&output->events.frame, &sout->frame);
    sout->destroy.notify = notify_output_destroy;
    wl_signal_add(&output->events.destroy, &sout->destroy);
    sout->request_state.notify = notify_output_request_state;
    wl_signal_add(&output->events.request_state, &sout->request_state);
    wlr_output_init_render(output, allocator_, renderer_);
    sout->scene_output = wlr_scene_output_create(scene_, output);
    outputs_.push_back(std::move(sout));
    ServerOutput& ref = *outputs_.back();
    wlr_log(WLR_INFO, "new output %s (%s)", ref.name.c_str(),
            output->description != nullptr ? output->description : "");
    apply_output_config(ref);
    // Adopt layer surfaces that arrived before any output existed.
    for (const auto& entry : layers_) {
        if (entry->output == nullptr) {
            entry->output = &ref;
            if (entry->layer != nullptr && entry->layer->output == nullptr) {
                entry->layer->output = output;
            }
            ref.layers_dirty = true;
        }
    }
    arrange_and_apply();
    update_output_manager_config();
}

void Server::apply_output_config(ServerOutput& sout) {
    wlr_output* output = sout.output;
    if (output == nullptr || output_layout_ == nullptr) {
        return;
    }
    // Merge wildcard "*" defaults under the per-output configuration.
    OutputConfig merged;
    if (const auto it = config_.outputs.find("*"); it != config_.outputs.end()) {
        merged = it->second;
    }
    if (const auto it = config_.outputs.find(sout.name); it != config_.outputs.end()) {
        const OutputConfig& specific = it->second;
        if (specific.enabled.has_value()) merged.enabled = specific.enabled;
        if (specific.mode.has_value()) merged.mode = specific.mode;
        if (specific.position.has_value()) merged.position = specific.position;
        if (specific.scale.has_value()) merged.scale = specific.scale;
        if (specific.transform.has_value()) merged.transform = specific.transform;
        if (specific.adaptive_sync.has_value()) merged.adaptive_sync = specific.adaptive_sync;
    }

    const bool want_enabled = merged.enabled.value_or(true);
    wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, want_enabled);
    if (want_enabled) {
        if (merged.mode.has_value() && merged.mode->width > 0) {
            const int want_w = merged.mode->width;
            const int want_h = merged.mode->height;
            const int want_refresh = merged.mode->refresh_mhz;
            wlr_output_mode* best = nullptr;
            int best_diff = 0;
            wlr_output_mode* mode = nullptr;
            wl_list_for_each(mode, &output->modes, link) {
                if (mode->width == want_w && mode->height == want_h) {
                    if (want_refresh <= 0) {
                        best = mode;
                        break;
                    }
                    const int diff = std::abs(mode->refresh - want_refresh);
                    if (best == nullptr || diff < best_diff) {
                        best = mode;
                        best_diff = diff;
                    }
                }
            }
            if (best != nullptr) {
                wlr_output_state_set_mode(&state, best);
            } else {
                wlr_output_state_set_custom_mode(&state, want_w, want_h, want_refresh);
            }
        } else {
            wlr_output_mode* preferred = nullptr;
            wlr_output_mode* candidate = nullptr;
            wl_list_for_each(candidate, &output->modes, link) {
                if (candidate->preferred) {
                    preferred = candidate;
                    break;
                }
                if (preferred == nullptr) {
                    preferred = candidate;
                }
            }
            if (preferred != nullptr && preferred != output->current_mode) {
                wlr_output_state_set_mode(&state, preferred);
            }
        }
        const float scale = merged.scale.has_value()
                                ? static_cast<float>(*merged.scale)
                                : (output->scale > 0.0f ? output->scale : 1.0f);
        wlr_output_state_set_scale(&state, scale);
        const auto transform = merged.transform.has_value() ? *merged.transform
                                                            : OutputTransform::Normal;
        const bool have_transform = merged.transform.has_value();
        if (have_transform || output->transform != WL_OUTPUT_TRANSFORM_NORMAL) {
            wlr_output_state_set_transform(
                &state, static_cast<enum wl_output_transform>(static_cast<int>(transform)));
        }
        if (output->adaptive_sync_supported) {
            wlr_output_state_set_adaptive_sync_enabled(&state, merged.adaptive_sync.value_or(false));
        }
    }
    if (wlr_output_test_state(output, &state)) {
        wlr_output_commit_state(output, &state);
    } else {
        wlr_log(WLR_ERROR, "output %s rejected the requested state; keeping previous state",
                sout.name.c_str());
    }
    wlr_output_state_finish(&state);
    sout.enabled = want_enabled && output->enabled;

    if (!want_enabled) {
        if (wlr_output_layout_get(output_layout_, output) != nullptr) {
            wlr_output_layout_remove(output_layout_, output);
        }
        core_.remove_output(sout.name);
        if (sout.background != nullptr) {
            wlr_scene_node_set_enabled(&sout.background->node, false);
        }
        sout.layers_dirty = true;
        return;
    }

    const bool has_layout_entry = wlr_output_layout_get(output_layout_, output) != nullptr;
    if (merged.position.has_value() && merged.position->kind == Position::Kind::Absolute) {
        if (has_layout_entry) {
            wlr_output_layout_remove(output_layout_, output);
        }
        wlr_output_layout_add(output_layout_, output, merged.position->x, merged.position->y);
    } else if (!has_layout_entry) {
        wlr_output_layout_add_auto(output_layout_, output);
    }

    struct wlr_box box {};
    wlr_output_layout_get_box(output_layout_, output, &box);
    if (box.width <= 0 || box.height <= 0) {
        int transformed_w = output->width;
        int transformed_h = output->height;
        wlr_output_transformed_resolution(output, &transformed_w, &transformed_h);
        const float scale = output->scale > 0.0f ? output->scale : 1.0f;
        box = wlr_box{0, 0, static_cast<int>(transformed_w / scale),
                      static_cast<int>(transformed_h / scale)};
    }
    const WmRect full{box.x, box.y, box.width, box.height};
    if (!core_.has_output(sout.name)) {
        core_.add_output(sout.name, full);
    } else {
        core_.set_output_full(sout.name, full);
    }

    if (sout.background == nullptr) {
        const auto color = render::to_float(config_.appearance.background);
        sout.background = wlr_scene_rect_create(bg_tree_, 1, 1, color.data());
    }
    if (sout.background != nullptr) {
        const auto color = render::to_float(config_.appearance.background);
        wlr_scene_rect_set_color(sout.background, color.data());
        wlr_scene_rect_set_size(sout.background, std::max(0, box.width), std::max(0, box.height));
        wlr_scene_node_set_position(&sout.background->node, box.x, box.y);
        wlr_scene_node_set_enabled(&sout.background->node, true);
    }
    if (cursor_manager_ != nullptr) {
        wlr_xcursor_manager_load(cursor_manager_, output->scale);
    }
    sout.layers_dirty = true;
    wlr_output_schedule_frame(output);
}

void Server::remove_server_output(ServerOutput& sout) {
    core_.remove_output(sout.name);
    if (sout.background != nullptr) {
        wlr_scene_node_destroy(&sout.background->node);
        sout.background = nullptr;
    }
    for (const auto& entry : layers_) {
        if (entry->output == &sout) {
            entry->output = nullptr;
        }
    }
    for (auto it = outputs_.begin(); it != outputs_.end(); ++it) {
        if (it->get() == &sout) {
            outputs_.erase(it);
            break;
        }
    }
    arrange_and_apply();
    update_output_manager_config();
}

void Server::apply_all_outputs() {
    for (const auto& sout : outputs_) {
        apply_output_config(*sout);
    }
    arrange_and_apply();
    update_output_manager_config();
}

void Server::update_output_manager_config() {
    if (output_manager_ == nullptr || output_layout_ == nullptr) {
        return;
    }
    wlr_output_configuration_v1* config = wlr_output_configuration_v1_create();
    if (config == nullptr) {
        return;
    }
    for (const auto& sout : outputs_) {
        wlr_output* output = sout->output;
        if (output == nullptr) {
            continue;
        }
        wlr_output_configuration_head_v1* head =
            wlr_output_configuration_head_v1_create(config, output);
        if (head == nullptr) {
            continue;
        }
        struct wlr_box box {};
        wlr_output_layout_get_box(output_layout_, output, &box);
        head->state.enabled = sout->enabled && output->enabled;
        if (output->current_mode != nullptr) {
            head->state.mode = output->current_mode;
        } else {
            head->state.custom_mode.width = output->width;
            head->state.custom_mode.height = output->height;
            head->state.custom_mode.refresh = output->refresh;
        }
        head->state.x = box.x;
        head->state.y = box.y;
        head->state.transform = output->transform;
        head->state.scale = output->scale;
        head->state.adaptive_sync_enabled =
            output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED;
    }
    wlr_output_manager_v1_set_configuration(output_manager_, config);
}

// ---------------------------------------------------------------------------
// Windows (xdg-shell + Xwayland)
// ---------------------------------------------------------------------------

ServerWindow* Server::window_by_core_id(std::uint64_t id) {
    for (const auto& window : windows_) {
        if (window->core_id == id) {
            return window.get();
        }
    }
    return nullptr;
}

ServerWindow* Server::window_by_surface(wlr_surface* surface) {
    if (surface == nullptr) {
        return nullptr;
    }
    wlr_surface* root = wlr_surface_get_root_surface(surface);
    for (const auto& window : windows_) {
        if (window->surface != nullptr && wlr_surface_get_root_surface(window->surface) == root) {
            return window.get();
        }
    }
    return nullptr;
}

wlr_scene_tree* Server::category_tree(ServerWindow& window) {
    if (window.core_id != 0) {
        if (const WindowState* state = core_.window(window.core_id)) {
            if (state->fullscreen) {
                return fullscreen_tree_;
            }
            if (core_.effective_floating(window.core_id)) {
                return floating_tree_;
            }
        }
    }
    return tiled_tree_;
}

void Server::reparent_window(ServerWindow& window) {
    if (window.container == nullptr) {
        return;
    }
    wlr_scene_tree* target = category_tree(window);
    if (target != nullptr && window.container->node.parent != target) {
        wlr_scene_node_reparent(&window.container->node, target);
    }
}

namespace {

void attach_listener(wl_signal* signal, wl_listener& listener, wl_notify_func_t notify,
                     void* data) {
    // wl_listener has no user-data member in libwayland >= 1.20; callbacks
    // recover their owner with DAYO_CONTAINER_OF() instead.
    (void)data;
    listener.notify = notify;
    wl_signal_add(signal, &listener);
}

}  // namespace

void Server::on_new_xdg_toplevel(wlr_xdg_toplevel* toplevel) {
    if (toplevel == nullptr || toplevel->base == nullptr || toplevel->base->surface == nullptr) {
        return;
    }
    auto window = std::make_unique<ServerWindow>();
    window->server = this;
    window->kind = ServerWindow::Kind::Xdg;
    window->toplevel = toplevel;
    window->xdg_surface = toplevel->base;
    window->surface = toplevel->base->surface;
    ServerWindow& ref = *window;
    windows_.push_back(std::move(window));

    ref.container = wlr_scene_tree_create(tiled_tree_);
    const auto color = render::to_float(config_.appearance.color_unfocus);
    ref.border = wlr_scene_rect_create(ref.container, 1, 1, color.data());
    ref.surface_tree = wlr_scene_xdg_surface_create(ref.container, toplevel->base);
    wlr_scene_node_set_enabled(&ref.container->node, false);

    attach_listener(&ref.surface->events.map, ref.surface_map, notify_window_surface_map, &ref);
    attach_listener(&ref.surface->events.unmap, ref.surface_unmap, notify_window_surface_unmap,
                    &ref);
    attach_listener(&ref.surface->events.destroy, ref.surface_destroy,
                    notify_window_surface_destroy, &ref);
    attach_listener(&ref.surface->events.commit, ref.surface_commit,
                    notify_window_surface_commit, &ref);
    ref.listeners_attached = true;
    attach_listener(&toplevel->events.set_title, ref.toplevel_set_title, notify_toplevel_set_title,
                    &ref);
    attach_listener(&toplevel->events.set_app_id, ref.toplevel_set_app_id,
                    notify_toplevel_set_app_id, &ref);
    attach_listener(&toplevel->events.request_maximize, ref.toplevel_request_maximize,
                    notify_toplevel_request_maximize, &ref);
    attach_listener(&toplevel->events.request_fullscreen, ref.toplevel_request_fullscreen,
                    notify_toplevel_request_fullscreen, &ref);
    attach_listener(&toplevel->events.request_minimize, ref.toplevel_request_minimize,
                    notify_toplevel_request_minimize, &ref);
    attach_listener(&toplevel->events.request_move, ref.toplevel_request_move,
                    notify_toplevel_request_move, &ref);
    attach_listener(&toplevel->events.request_resize, ref.toplevel_request_resize,
                    notify_toplevel_request_resize, &ref);
    attach_listener(&toplevel->events.request_show_window_menu, ref.toplevel_request_show_menu,
                    notify_toplevel_request_show_menu, &ref);
    attach_listener(&toplevel->events.set_parent, ref.toplevel_set_parent,
                    notify_toplevel_set_parent, &ref);
    attach_listener(&toplevel->events.destroy, ref.toplevel_destroy, notify_toplevel_destroy,
                    &ref);
    // No explicit initial configure: wlroots sends one on the first commit.
}

void Server::on_new_xwayland_surface(wlr_xwayland_surface* xsurface) {
    if (xsurface == nullptr) {
        return;
    }
    auto window = std::make_unique<ServerWindow>();
    window->server = this;
    window->kind = ServerWindow::Kind::Xwayland;
    window->xsurface = xsurface;
    ServerWindow& ref = *window;
    windows_.push_back(std::move(window));
    attach_listener(&xsurface->events.request_configure, ref.xsurf_request_configure,
                    notify_xsurf_request_configure, &ref);
    attach_listener(&xsurface->events.request_move, ref.xsurf_request_move,
                    notify_xsurf_request_move, &ref);
    attach_listener(&xsurface->events.request_resize, ref.xsurf_request_resize,
                    notify_xsurf_request_resize, &ref);
    attach_listener(&xsurface->events.request_maximize, ref.xsurf_request_maximize,
                    notify_xsurf_request_maximize, &ref);
    attach_listener(&xsurface->events.request_fullscreen, ref.xsurf_request_fullscreen,
                    notify_xsurf_request_fullscreen, &ref);
    attach_listener(&xsurface->events.request_close, ref.xsurf_request_close,
                    notify_xsurf_request_close, &ref);
    attach_listener(&xsurface->events.request_activate, ref.xsurf_request_activate,
                    notify_xsurf_request_activate, &ref);
    attach_listener(&xsurface->events.associate, ref.xsurf_associate, notify_xsurf_associate,
                    &ref);
    attach_listener(&xsurface->events.dissociate, ref.xsurf_dissociate, notify_xsurf_dissociate,
                    &ref);
    attach_listener(&xsurface->events.set_title, ref.xsurf_set_title, notify_xsurf_set_title,
                    &ref);
    attach_listener(&xsurface->events.set_class, ref.xsurf_set_class, notify_xsurf_set_class,
                    &ref);
    attach_listener(&xsurface->events.set_geometry, ref.xsurf_set_geometry,
                    notify_xsurf_set_geometry, &ref);
    attach_listener(&xsurface->events.destroy, ref.xsurf_destroy, notify_xsurf_destroy, &ref);
}

void Server::map_window(ServerWindow& window) {
    if (window.kind == ServerWindow::Kind::Xdg) {
        if (window.core_id != 0) {
            core_.set_window_mapped(window.core_id, true);
            arrange_and_apply();
            apply_focus();
            return;
        }
        if (window.toplevel == nullptr) {
            return;
        }
        WindowProps props;
        props.title = window.toplevel->title != nullptr ? window.toplevel->title : "";
        props.app_id = window.toplevel->app_id != nullptr ? window.toplevel->app_id : "";
        if (window.toplevel->parent != nullptr) {
            props.transient = true;
            props.dialog = true;
            for (const auto& candidate : windows_) {
                if (candidate->toplevel == window.toplevel->parent) {
                    props.transient_for = candidate->core_id;
                    break;
                }
            }
        }
        window.core_id = core_.add_window(props);
        arrange_and_apply();
        apply_focus();
        return;
    }

    // XWayland: surface becomes valid on associate.
    if (window.xsurface == nullptr) {
        return;
    }
    window.surface = window.xsurface->surface;
    if (window.surface == nullptr) {
        return;
    }
    if (window.unmanaged) {
        if (window.surface_tree == nullptr) {
            window.surface_tree = wlr_scene_subsurface_tree_create(floating_tree_, window.surface);
            wlr_scene_node_set_position(&window.surface_tree->node, window.xsurface->x,
                                        window.xsurface->y);
        }
        return;
    }
    if (window.surface_tree == nullptr) {
        window.container = wlr_scene_tree_create(tiled_tree_);
        const auto color = render::to_float(config_.appearance.color_unfocus);
        window.border = wlr_scene_rect_create(window.container, 1, 1, color.data());
        window.surface_tree =
            wlr_scene_subsurface_tree_create(window.container, window.surface);
        wlr_scene_node_set_enabled(&window.container->node, false);
    }
    if (!window.listeners_attached) {
        attach_listener(&window.surface->events.map, window.surface_map,
                        notify_window_surface_map, &window);
        attach_listener(&window.surface->events.unmap, window.surface_unmap,
                        notify_window_surface_unmap, &window);
        attach_listener(&window.surface->events.destroy, window.surface_destroy,
                        notify_window_surface_destroy, &window);
        window.listeners_attached = true;
    }
    if (window.core_id != 0) {
        core_.set_window_mapped(window.core_id, true);
        arrange_and_apply();
        apply_focus();
        return;
    }
    WindowProps props;
    props.title = window.xsurface->title != nullptr ? window.xsurface->title : "";
    props.app_id = window.xsurface->class_ != nullptr
                       ? window.xsurface->class_
                       : (window.xsurface->instance != nullptr ? window.xsurface->instance : "");
    props.xwayland = true;
    if (window.xsurface->parent != nullptr) {
        props.transient = true;
        props.dialog = true;
        for (const auto& candidate : windows_) {
            if (candidate->xsurface == window.xsurface->parent) {
                props.transient_for = candidate->core_id;
                break;
            }
        }
    }
    window.core_id = core_.add_window(props);
    arrange_and_apply();
    apply_focus();
}

void Server::unmap_window(ServerWindow& window) {
    if (window.kind == ServerWindow::Kind::Xwayland && window.unmanaged) {
        return;
    }
    if (window.core_id != 0) {
        core_.set_window_mapped(window.core_id, false);
    }
    if (window.container != nullptr) {
        wlr_scene_node_set_enabled(&window.container->node, false);
    }
    arrange_and_apply();
    apply_focus();
}

void Server::remove_window_listeners(ServerWindow& window) {
    if (window.listeners_attached && window.surface != nullptr) {
        wl_list_remove(&window.surface_map.link);
        wl_list_remove(&window.surface_unmap.link);
        wl_list_remove(&window.surface_destroy.link);
        if (window.kind == ServerWindow::Kind::Xdg) {
            wl_list_remove(&window.surface_commit.link);
        }
    }
    if (window.kind == ServerWindow::Kind::Xdg && window.toplevel != nullptr) {
        wl_list_remove(&window.toplevel_set_title.link);
        wl_list_remove(&window.toplevel_set_app_id.link);
        wl_list_remove(&window.toplevel_request_maximize.link);
        wl_list_remove(&window.toplevel_request_fullscreen.link);
        wl_list_remove(&window.toplevel_request_minimize.link);
        wl_list_remove(&window.toplevel_request_move.link);
        wl_list_remove(&window.toplevel_request_resize.link);
        wl_list_remove(&window.toplevel_request_show_menu.link);
        wl_list_remove(&window.toplevel_set_parent.link);
        wl_list_remove(&window.toplevel_destroy.link);
    }
    if (window.kind == ServerWindow::Kind::Xwayland && window.xsurface != nullptr) {
        wl_list_remove(&window.xsurf_request_configure.link);
        wl_list_remove(&window.xsurf_request_move.link);
        wl_list_remove(&window.xsurf_request_resize.link);
        wl_list_remove(&window.xsurf_request_maximize.link);
        wl_list_remove(&window.xsurf_request_fullscreen.link);
        wl_list_remove(&window.xsurf_request_close.link);
        wl_list_remove(&window.xsurf_request_activate.link);
        wl_list_remove(&window.xsurf_associate.link);
        wl_list_remove(&window.xsurf_dissociate.link);
        wl_list_remove(&window.xsurf_set_title.link);
        wl_list_remove(&window.xsurf_set_class.link);
        wl_list_remove(&window.xsurf_set_geometry.link);
        wl_list_remove(&window.xsurf_destroy.link);
    }
}

void Server::destroy_window(ServerWindow& window) {
    ServerWindow* self = &window;
    remove_window_listeners(window);
    if (window.core_id != 0) {
        core_.remove_window(window.core_id);
    }
    if (drag_window_ == self) {
        dragging_ = false;
        drag_window_ = nullptr;
    }
    if (pointer_surface_ != nullptr && window.surface != nullptr &&
        wlr_surface_get_root_surface(pointer_surface_) ==
            wlr_surface_get_root_surface(window.surface)) {
        pointer_surface_ = nullptr;
    }
    if (window.container != nullptr) {
        wlr_scene_node_destroy(&window.container->node);
        window.container = nullptr;
        window.surface_tree = nullptr;
        window.border = nullptr;
    } else if (window.surface_tree != nullptr) {
        wlr_scene_node_destroy(&window.surface_tree->node);
        window.surface_tree = nullptr;
    }
    for (auto it = windows_.begin(); it != windows_.end(); ++it) {
        if (it->get() == self) {
            windows_.erase(it);
            break;
        }
    }
    arrange_and_apply();
    apply_focus();
}

void Server::send_close(ServerWindow& window) {
    if (window.kind == ServerWindow::Kind::Xdg && window.toplevel != nullptr) {
        wlr_xdg_toplevel_send_close(window.toplevel);
    } else if (window.kind == ServerWindow::Kind::Xwayland && window.xsurface != nullptr) {
        wlr_xwayland_surface_close(window.xsurface);
    }
}

void Server::handle_new_popup(wlr_xdg_popup* popup) {
    if (popup == nullptr || popup->base == nullptr) {
        return;
    }
    wlr_scene_tree* parent_tree = nullptr;
    if (popup->parent != nullptr) {
        if (ServerWindow* parent_window = window_by_surface(popup->parent)) {
            parent_tree = parent_window->surface_tree;
        }
        if (parent_tree == nullptr) {
            if (wlr_layer_surface_v1* layer =
                    wlr_layer_surface_v1_try_from_wlr_surface(popup->parent)) {
                for (const auto& entry : layers_) {
                    if (entry->layer == layer && entry->scene_layer != nullptr) {
                        parent_tree = entry->scene_layer->tree;
                        break;
                    }
                }
            }
        }
    }
    if (parent_tree == nullptr) {
        parent_tree = floating_tree_;
    }
    wlr_scene_xdg_surface_create(parent_tree, popup->base);
    // Initial popup configure must be scheduled after the popup's first
    // commit initializes the xdg surface (see ServerWindow commit hook).
    struct PopupEntry {
        wlr_xdg_popup* popup = nullptr;
        wl_listener commit{};
        wl_listener destroy{};
        bool commit_attached = true;
    };
    auto* entry = new PopupEntry();
    entry->popup = popup;
    entry->commit.notify = [](wl_listener* listener, void* data) {
        (void)data;
        auto* self = DAYO_CONTAINER_OF(listener, PopupEntry, commit);
        wlr_xdg_surface_schedule_configure(self->popup->base);
        wl_list_remove(&self->commit.link);
        self->commit_attached = false;
    };
    entry->destroy.notify = [](wl_listener* listener, void* data) {
        (void)data;
        auto* self = DAYO_CONTAINER_OF(listener, PopupEntry, destroy);
        wl_list_remove(&self->destroy.link);
        if (self->commit_attached) {
            wl_list_remove(&self->commit.link);
        }
        delete self;
    };
    wl_signal_add(&popup->base->surface->events.commit, &entry->commit);
    wl_signal_add(&popup->events.destroy, &entry->destroy);
}

void Server::apply_window_states(ServerWindow& window, const WmRect& geo, bool visible) {
    (void)visible;
    reparent_window(window);
    if (window.container == nullptr || window.border == nullptr) {
        return;
    }
    const WindowState* state = core_.window(window.core_id);
    if (state == nullptr) {
        return;
    }
    const int border_width = core_.effective_border_width(window.core_id);
    const bool focused = core_.focused().has_value() && *core_.focused() == window.core_id;
    wlr_scene_node_set_position(&window.container->node, geo.x - border_width,
                                geo.y - border_width);
    wlr_scene_rect_set_size(window.border, std::max(0, geo.w + 2 * border_width),
                            std::max(0, geo.h + 2 * border_width));
    const auto color = render::to_float(
        render::border_color(focused, state->urgent, config_.appearance));
    wlr_scene_rect_set_color(window.border, color.data());
    if (window.surface_tree != nullptr) {
        wlr_scene_node_set_position(&window.surface_tree->node, border_width, border_width);
    }
    if (window.kind == ServerWindow::Kind::Xdg && window.toplevel != nullptr) {
        wlr_xdg_toplevel_set_size(window.toplevel, std::max(0, geo.w), std::max(0, geo.h));
        wlr_xdg_toplevel_set_fullscreen(window.toplevel, state->fullscreen);
        wlr_xdg_toplevel_set_maximized(window.toplevel, false);
        wlr_xdg_toplevel_set_activated(window.toplevel, focused);
    } else if (window.kind == ServerWindow::Kind::Xwayland && window.xsurface != nullptr) {
        wlr_xwayland_surface_configure(window.xsurface, static_cast<std::int16_t>(geo.x),
                                       static_cast<std::int16_t>(geo.y),
                                       static_cast<std::uint16_t>(std::max(0, geo.w)),
                                       static_cast<std::uint16_t>(std::max(0, geo.h)));
        wlr_xwayland_surface_set_fullscreen(window.xsurface, state->fullscreen);
        wlr_xwayland_surface_set_maximized(window.xsurface, false, false);
        wlr_xwayland_surface_activate(window.xsurface, focused);
    }
    if (focused && config_.core.raise_on_focus) {
        wlr_scene_node_raise_to_top(&window.container->node);
    }
}

void Server::arrange_and_apply() {
    for (const auto& sout : outputs_) {
        if (sout->layers_dirty && sout->enabled) {
            arrange_layers(*sout);
            sout->layers_dirty = false;
        }
    }
    const std::map<std::uint64_t, WmRect> rects = core_.arrange_all();
    for (const auto& window : windows_) {
        if (window->core_id == 0) {
            continue;
        }
        const bool visible = core_.is_visible(window->core_id);
        if (window->container != nullptr) {
            wlr_scene_node_set_enabled(&window->container->node, visible);
        }
        const auto it = rects.find(window->core_id);
        if (it != rects.end() && visible) {
            apply_window_states(*window, it->second, true);
        }
    }
    for (const auto& sout : outputs_) {
        if (sout->enabled && sout->output != nullptr) {
            wlr_output_schedule_frame(sout->output);
        }
    }
}

void Server::apply_focus() {
    ServerWindow* focused_window = nullptr;
    if (core_.focused().has_value()) {
        focused_window = window_by_core_id(*core_.focused());
    }
    for (const auto& window : windows_) {
        const bool is_focused = focused_window != nullptr && window.get() == focused_window;
        if (window->kind == ServerWindow::Kind::Xdg && window->toplevel != nullptr) {
            wlr_xdg_toplevel_set_activated(window->toplevel, is_focused);
        } else if (window->kind == ServerWindow::Kind::Xwayland && window->xsurface != nullptr &&
                   window->core_id != 0) {
            wlr_xwayland_surface_activate(window->xsurface, is_focused);
        }
        if (window->border != nullptr && window->core_id != 0) {
            const WindowState* state = core_.window(window->core_id);
            if (state != nullptr) {
                const auto color = render::to_float(render::border_color(
                    is_focused, state->urgent, config_.appearance));
                wlr_scene_rect_set_color(window->border, color.data());
            }
        }
    }
    if (focused_window != nullptr && focused_window->container != nullptr &&
        config_.core.raise_on_focus) {
        wlr_scene_node_raise_to_top(&focused_window->container->node);
    }

    wlr_surface* target = nullptr;
    if (keyboard_focus_layer_surface_ != nullptr) {
        bool alive = false;
        for (const auto& entry : layers_) {
            if (entry->layer != nullptr && entry->layer->surface == keyboard_focus_layer_surface_ &&
                entry->mapped) {
                alive = true;
                break;
            }
        }
        if (alive) {
            target = keyboard_focus_layer_surface_;
        } else {
            keyboard_focus_layer_surface_ = nullptr;
        }
    }
    if (target == nullptr && focused_window != nullptr) {
        target = focused_window->surface;
    }
    if (seat_ == nullptr) {
        return;
    }
    if (target != nullptr && keyboard_group_ != nullptr) {
        wlr_keyboard* keyboard = &keyboard_group_->keyboard;
        wlr_seat_keyboard_notify_enter(seat_, target, keyboard->keycodes, keyboard->num_keycodes,
                                       &keyboard->modifiers);
    } else {
        wlr_seat_keyboard_notify_clear_focus(seat_);
    }
}

void Server::after_focus_change() {
    arrange_and_apply();
    apply_focus();
    if (config_.core.warp_cursor && core_.focused().has_value() && cursor_ != nullptr) {
        if (const WindowState* state = core_.window(*core_.focused())) {
            if (state->has_last_geo) {
                wlr_cursor_warp(cursor_, nullptr,
                                state->last_geo.x + state->last_geo.w / 2.0,
                                state->last_geo.y + state->last_geo.h / 2.0);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Layer shell
// ---------------------------------------------------------------------------

void Server::mark_layers_dirty(ServerOutput* sout) {
    if (sout != nullptr) {
        sout->layers_dirty = true;
        return;
    }
    for (const auto& output : outputs_) {
        output->layers_dirty = true;
    }
}

void Server::arrange_layers(ServerOutput& sout) {
    const OutputState* state = core_.output(sout.name);
    if (state == nullptr) {
        return;
    }
    struct wlr_box full{state->full.x, state->full.y, state->full.w, state->full.h};
    struct wlr_box usable = full;
    for (int layer = 0; layer <= 3; ++layer) {
        for (const auto& entry : layers_) {
            if (entry->output != &sout || entry->scene_layer == nullptr) {
                continue;
            }
            if (entry->layer == nullptr) {
                continue;
            }
            if (static_cast<int>(entry->layer->current.layer) != layer) {
                continue;
            }
            if (!entry->layer->initialized) {
                // Configure may only be sent after the client's first
                // commit; the commit hook marks the output dirty again.
                continue;
            }
            wlr_scene_layer_surface_v1_configure(entry->scene_layer, &full, &usable);
        }
    }
    core_.set_output_usable(sout.name, WmRect{usable.x, usable.y, usable.width, usable.height});
}

void Server::on_new_layer_surface(wlr_layer_surface_v1* layer) {
    if (layer == nullptr || layer->surface == nullptr) {
        return;
    }
    auto entry = std::make_unique<LayerEntry>();
    entry->server = this;
    entry->layer = layer;
    layer->data = entry.get();
    if (layer->output == nullptr && !outputs_.empty()) {
        layer->output = outputs_.front()->output;
    }
    entry->output = layer->output != nullptr ? find_server_output(layer->output)
                                             : (outputs_.empty() ? nullptr : outputs_.front().get());
    wlr_scene_tree* tree = layer_bg_tree_;
    switch (layer->current.layer) {
        case ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND:
            tree = layer_bg_tree_;
            break;
        case ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM:
            tree = layer_bottom_tree_;
            break;
        case ZWLR_LAYER_SHELL_V1_LAYER_TOP:
            tree = layer_top_tree_;
            break;
        case ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY:
            tree = layer_overlay_tree_;
            break;
    }
    entry->scene_layer = wlr_scene_layer_surface_v1_create(tree, layer);
    LayerEntry& ref = *entry;
    layers_.push_back(std::move(entry));
    attach_listener(&layer->events.destroy, ref.layer_destroy, notify_layer_destroy, &ref);
    attach_listener(&layer->events.new_popup, ref.layer_new_popup, notify_layer_new_popup, &ref);
    attach_listener(&layer->surface->events.map, ref.surface_map, notify_layer_surface_map, &ref);
    attach_listener(&layer->surface->events.unmap, ref.surface_unmap, notify_layer_surface_unmap,
                    &ref);
    attach_listener(&layer->surface->events.commit, ref.surface_commit,
                    notify_layer_surface_commit, &ref);
    attach_listener(&layer->surface->events.destroy, ref.surface_destroy,
                    notify_layer_surface_destroy, &ref);
    mark_layers_dirty(ref.output);
    arrange_and_apply();
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

void Server::update_seat_capabilities() {
    if (seat_ == nullptr) {
        return;
    }
    std::uint32_t caps = 0;
    if (keyboard_group_ != nullptr) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    if (cursor_ != nullptr) {
        caps |= WL_SEAT_CAPABILITY_POINTER;
    }
    if (touch_seen_) {
        caps |= WL_SEAT_CAPABILITY_TOUCH;
    }
    wlr_seat_set_capabilities(seat_, caps);
}

void Server::on_new_virtual_keyboard(wlr_virtual_keyboard_v1* keyboard) {
    if (keyboard == nullptr) {
        return;
    }
    // Virtual keyboards bypass the backend; feed them through the normal
    // input path so they join the keyboard group like physical devices.
    on_new_input(&keyboard->keyboard.base);
}

void Server::on_new_virtual_pointer(wlr_virtual_pointer_v1_new_pointer_event* event) {
    if (event == nullptr || event->new_pointer == nullptr) {
        return;
    }
    on_new_input(&event->new_pointer->pointer.base);
}

void Server::on_new_input(wlr_input_device* device) {
    if (device == nullptr) {
        return;
    }
    auto entry = std::make_unique<InputEntry>();
    entry->server = this;
    entry->device = device;
    InputEntry& ref = *entry;
    attach_listener(&device->events.destroy, ref.destroy, notify_input_destroy, &ref);
    apply_libinput_settings(device);
    switch (device->type) {
        case WLR_INPUT_DEVICE_KEYBOARD: {
            if (keyboard_group_ != nullptr) {
                wlr_keyboard* keyboard = wlr_keyboard_from_input_device(device);
                // The group refuses devices whose keymap differs from the
                // group's (virtual keyboards bring their own keymap).
                if (keyboard_group_->keyboard.keymap != nullptr) {
                    wlr_keyboard_set_keymap(keyboard, keyboard_group_->keyboard.keymap);
                }
                const bool added = wlr_keyboard_group_add_keyboard(keyboard_group_, keyboard);
                wlr_log(added ? WLR_DEBUG : WLR_ERROR,
                        "keyboard group add for %s: %s (device keymap=%p group keymap=%p)",
                        device->name != nullptr ? device->name : "?",
                        added ? "ok" : "FAILED",
                        (void*)keyboard->keymap, (void*)keyboard_group_->keyboard.keymap);
                ref.key.notify = notify_device_key_debug;
                wl_signal_add(&keyboard->events.key, &ref.key);
                ref.key_listener_attached = true;
                if (seat_ != nullptr && wlr_seat_get_keyboard(seat_) == nullptr) {
                    wlr_seat_set_keyboard(seat_, &keyboard_group_->keyboard);
                }
                apply_keymap();
            }
            break;
        }
        case WLR_INPUT_DEVICE_POINTER: {
            if (cursor_ != nullptr) {
                wlr_cursor_attach_input_device(cursor_, device);
            }
            wlr_pointer* pointer = wlr_pointer_from_input_device(device);
            attach_listener(&pointer->events.motion, ref.motion, notify_pointer_motion, &ref);
            attach_listener(&pointer->events.motion_absolute, ref.motion_absolute,
                            notify_pointer_motion_absolute, &ref);
            attach_listener(&pointer->events.button, ref.button, notify_pointer_button, &ref);
            attach_listener(&pointer->events.axis, ref.axis, notify_pointer_axis, &ref);
            attach_listener(&pointer->events.frame, ref.frame, notify_pointer_frame, &ref);
            break;
        }
        case WLR_INPUT_DEVICE_TOUCH: {
            touch_seen_ = true;
            if (cursor_ != nullptr) {
                wlr_cursor_attach_input_device(cursor_, device);
            }
            wlr_touch* touch = wlr_touch_from_input_device(device);
            attach_listener(&touch->events.down, ref.touch_down, notify_touch_down, &ref);
            attach_listener(&touch->events.up, ref.touch_up, notify_touch_up, &ref);
            attach_listener(&touch->events.motion, ref.touch_motion, notify_touch_motion, &ref);
            attach_listener(&touch->events.cancel, ref.touch_cancel, notify_touch_cancel, &ref);
            break;
        }
        case WLR_INPUT_DEVICE_TABLET: {
            if (cursor_ != nullptr) {
                wlr_cursor_attach_input_device(cursor_, device);
            }
            break;
        }
        default:
            wlr_log(WLR_INFO, "ignoring input device of type %d (%s)", device->type,
                    device->name != nullptr ? device->name : "?");
            break;
    }
    input_entries_.push_back(std::move(entry));
    update_seat_capabilities();
    wlr_log(WLR_INFO, "new input device: %s (type %d)",
            device->name != nullptr ? device->name : "?", device->type);
}

void Server::on_keyboard_key(wlr_keyboard* keyboard, const wlr_keyboard_key_event* event) {
    if (keyboard == nullptr || event == nullptr) {
        return;
    }
    if (event->update_state && keyboard->xkb_state != nullptr) {
        xkb_state_update_key(keyboard->xkb_state, event->keycode,
                             event->state == WL_KEYBOARD_KEY_STATE_PRESSED ? XKB_KEY_DOWN : XKB_KEY_UP);
    }
    if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && keyboard->xkb_state != nullptr) {
        const std::uint32_t modifiers = translate_modifiers(wlr_keyboard_get_modifiers(keyboard));
        const xkb_keysym_t* syms = nullptr;
        const int count = xkb_state_key_get_syms(keyboard->xkb_state, event->keycode, &syms);
        wlr_log(WLR_DEBUG, "key press keycode=%u mods=0x%x syms=%d first=0x%x update_state=%d",
                event->keycode, modifiers, count, count > 0 ? syms[0] : 0,
                event->update_state ? 1 : 0);
        for (const CompiledBinding& binding : bindings_) {
            if (binding.type != ChordType::Key || binding.modifiers != modifiers ||
                binding.keysym == XKB_KEY_NoSymbol) {
                continue;
            }
            bool match = false;
            for (int i = 0; i < count; ++i) {
                if (syms[i] == binding.keysym) {
                    match = true;
                    break;
                }
            }
            if (!match) {
                continue;
            }
            swallowed_keycodes_.insert(event->keycode);
            wlr_log(WLR_DEBUG, "key binding matched (modifiers=0x%x)", modifiers);
            bool quit = false;
            dispatch_action(binding.action, &quit);
            if (quit) {
                terminate();
            }
            return;
        }
    } else if (event->state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        const auto it = swallowed_keycodes_.find(event->keycode);
        if (it != swallowed_keycodes_.end()) {
            swallowed_keycodes_.erase(it);
            return;
        }
    }
    if (seat_ != nullptr) {
        wlr_seat_keyboard_notify_key(seat_, event->time_msec, event->keycode, event->state);
    }
}

void Server::process_pointer_focus(std::uint32_t time_msec) {
    if (cursor_ == nullptr || scene_ == nullptr || seat_ == nullptr) {
        return;
    }
    double sx = 0;
    double sy = 0;
    wlr_scene_node* node =
        wlr_scene_node_at(&scene_->tree.node, cursor_->x, cursor_->y, &sx, &sy);
    wlr_surface* surface = nullptr;
    if (node != nullptr) {
        if (wlr_scene_buffer* buffer = wlr_scene_buffer_from_node(node)) {
            if (wlr_scene_surface* scene_surface = wlr_scene_surface_try_from_buffer(buffer)) {
                surface = scene_surface->surface;
            }
        }
    }
    if (surface != pointer_surface_) {
        pointer_surface_ = surface;
        if (surface != nullptr) {
            wlr_seat_pointer_notify_enter(seat_, surface, sx, sy);
        } else {
            wlr_seat_pointer_notify_clear_focus(seat_);
            set_default_cursor();
        }
    }
    if (surface != nullptr && config_.core.focus_follows_mouse) {
        if (ServerWindow* window = window_by_surface(surface)) {
            if (window->core_id != 0 && core_.is_visible(window->core_id) &&
                !(core_.focused().has_value() && *core_.focused() == window->core_id)) {
                core_.focus_window(window->core_id);
                keyboard_focus_layer_surface_ = nullptr;
                apply_focus();
            }
        }
    }
    if (surface != nullptr) {
        wlr_seat_pointer_notify_motion(seat_, time_msec, sx, sy);
    }
}

void Server::on_pointer_motion(double lx, double ly, std::uint32_t time_msec,
                               wlr_input_device* device, bool absolute, double nx, double ny) {
    (void)lx;
    (void)ly;
    if (cursor_ == nullptr) {
        return;
    }
    if (absolute) {
        wlr_cursor_warp_absolute(cursor_, device, nx, ny);
    } else {
        wlr_cursor_move(cursor_, device, nx, ny);
    }
    if (dragging_ && drag_window_ != nullptr && drag_window_->core_id != 0 &&
        core_.window(drag_window_->core_id) != nullptr) {
        const int dx = static_cast<int>(std::lround(cursor_->x - drag_last_x_));
        const int dy = static_cast<int>(std::lround(cursor_->y - drag_last_y_));
        drag_last_x_ = cursor_->x;
        drag_last_y_ = cursor_->y;
        if (dx != 0 || dy != 0) {
            if (drag_resize_) {
                core_.resize_floating(drag_window_->core_id, dx, dy);
            } else {
                core_.move_floating(drag_window_->core_id, dx, dy);
            }
            arrange_and_apply();
        }
        return;
    }
    process_pointer_focus(time_msec);
}

void Server::start_drag(ServerWindow& window, bool resize, std::uint32_t time_msec) {
    (void)time_msec;
    if (window.core_id == 0 || cursor_ == nullptr) {
        return;
    }
    if (resize) {
        core_.resize_floating(window.core_id, 0, 0);
    } else {
        core_.move_floating(window.core_id, 0, 0);
    }
    dragging_ = true;
    drag_resize_ = resize;
    drag_window_ = &window;
    drag_last_x_ = cursor_->x;
    drag_last_y_ = cursor_->y;
    arrange_and_apply();
}

void Server::end_drag() {
    dragging_ = false;
    drag_window_ = nullptr;
}

void Server::on_pointer_button(const wlr_pointer_button_event* event) {
    if (event == nullptr || seat_ == nullptr) {
        return;
    }
    if (dragging_ && event->state == WL_POINTER_BUTTON_STATE_RELEASED &&
        (event->button == BTN_LEFT || event->button == BTN_RIGHT || event->button == BTN_MIDDLE)) {
        end_drag();
        return;
    }
    const std::uint32_t modifiers =
        keyboard_group_ != nullptr
            ? translate_modifiers(wlr_keyboard_get_modifiers(&keyboard_group_->keyboard))
            : 0;
    if (event->state == WL_POINTER_BUTTON_STATE_PRESSED) {
        for (const CompiledBinding& binding : bindings_) {
            if (binding.type != ChordType::MouseButton || binding.button != event->button ||
                binding.modifiers != modifiers) {
                continue;
            }
            if (binding.action.kind == ActionKind::MoveMouse ||
                binding.action.kind == ActionKind::ResizeMouse) {
                if (pointer_surface_ != nullptr) {
                    if (ServerWindow* window = window_by_surface(pointer_surface_)) {
                        start_drag(*window, binding.action.kind == ActionKind::ResizeMouse,
                                   event->time_msec);
                    }
                }
            } else {
                bool quit = false;
                dispatch_action(binding.action, &quit);
                if (quit) {
                    terminate();
                }
            }
            wlr_seat_pointer_notify_frame(seat_);
            return;
        }
        process_pointer_focus(event->time_msec);
        if (pointer_surface_ != nullptr) {
            keyboard_focus_layer_surface_ = nullptr;
            if (wlr_layer_surface_v1* layer =
                    wlr_layer_surface_v1_try_from_wlr_surface(pointer_surface_)) {
                if (layer->current.keyboard_interactive !=
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
                    keyboard_focus_layer_surface_ = pointer_surface_;
                }
            } else if (config_.core.focus_on_click) {
                if (ServerWindow* window = window_by_surface(pointer_surface_)) {
                    if (window->core_id != 0) {
                        core_.focus_window(window->core_id);
                    }
                }
            }
            apply_focus();
        }
    }
    wlr_seat_pointer_notify_button(seat_, event->time_msec, event->button, event->state);
    wlr_seat_pointer_notify_frame(seat_);
}

void Server::on_pointer_axis(const wlr_pointer_axis_event* event) {
    if (event == nullptr || seat_ == nullptr) {
        return;
    }
    const std::uint32_t modifiers =
        keyboard_group_ != nullptr
            ? translate_modifiers(wlr_keyboard_get_modifiers(&keyboard_group_->keyboard))
            : 0;
    WheelDirection direction = WheelDirection::Down;
    bool have_direction = true;
    const bool vertical = event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL;
    if (event->delta_discrete != 0) {
        direction = vertical ? (event->delta_discrete > 0 ? WheelDirection::Down
                                                          : WheelDirection::Up)
                             : (event->delta_discrete > 0 ? WheelDirection::Right
                                                          : WheelDirection::Left);
    } else if (event->delta != 0.0) {
        direction = vertical ? (event->delta > 0 ? WheelDirection::Down : WheelDirection::Up)
                             : (event->delta > 0 ? WheelDirection::Right : WheelDirection::Left);
    } else {
        have_direction = false;
    }
    if (have_direction) {
        for (const CompiledBinding& binding : bindings_) {
            if (binding.type == ChordType::Wheel && binding.wheel == direction &&
                binding.modifiers == modifiers) {
                bool quit = false;
                dispatch_action(binding.action, &quit);
                if (quit) {
                    terminate();
                }
                wlr_seat_pointer_notify_frame(seat_);
                return;
            }
        }
    }
    double delta = event->delta;
    if (event->delta_discrete == 0 && config_.input.scroll_factor > 0.0) {
        delta *= config_.input.scroll_factor;
    }
    wlr_seat_pointer_notify_axis(seat_, event->time_msec, event->orientation, delta,
                                 event->delta_discrete, event->source,
                                 event->relative_direction);
}

// ---------------------------------------------------------------------------
// Actions / spawning / reload
// ---------------------------------------------------------------------------

bool Server::dispatch_action(const Action& action, bool* quit_requested) {
    if (quit_requested != nullptr) {
        *quit_requested = false;
    }
    const ActionResult result = core_.apply(action);
    for (const std::string& command : result.spawns) {
        spawn_detached(command);
    }
    for (const std::uint64_t id : result.close_ids) {
        if (ServerWindow* window = window_by_core_id(id)) {
            send_close(*window);
        }
    }
    if (result.reload) {
        reload_config();
    }
    if (result.quit && quit_requested != nullptr) {
        *quit_requested = true;
    }
    if (result.geometry_changed || result.focus_changed) {
        after_focus_change();
    }
    return true;
}

bool Server::reload_config() {
    ParseResult parsed = load_config(config_path_);
    if (!parsed.ok()) {
        wlr_log(WLR_ERROR, "config reload failed; keeping the previous configuration:\n%s",
                parsed.error_report().c_str());
        return false;
    }
    Config fresh = parsed.config;
    config_ = fresh;
    core_.reload_config(std::move(fresh));
    rebuild_bindings();
    apply_keymap();
    apply_cursor_theme();
    for (const auto& entry : input_entries_) {
        apply_libinput_settings(entry->device);
    }
    if (config_.core.xwayland) {
        create_xwayland();
    } else {
        destroy_xwayland();
    }
    apply_all_outputs();
    wlr_log(WLR_INFO, "configuration reloaded from %s", config_path_.c_str());
    return true;
}

void Server::spawn_detached(const std::string& command) {
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::setsid();
        for (int fd = 3; fd < 1024; ++fd) {
            ::close(fd);
        }
        ::execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    if (pid > 0) {
        spawned_pids_.insert(pid);
        wlr_log(WLR_INFO, "spawned [%d] %s", static_cast<int>(pid), command.c_str());
    } else {
        wlr_log(WLR_ERROR, "failed to spawn '%s'", command.c_str());
    }
}

void Server::run_exec_once() {
    for (const std::string& command : config_.exec_once) {
        spawn_detached(command);
    }
}

void Server::reap_children() {
    char buffer[128];
    while (::read(sigchld_pipe_[0], buffer, sizeof(buffer)) > 0) {
    }
    std::vector<pid_t> done;
    for (const pid_t pid : spawned_pids_) {
        int status = 0;
        const pid_t result = ::waitpid(pid, &status, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
            done.push_back(pid);
        }
    }
    for (const pid_t pid : done) {
        spawned_pids_.erase(pid);
    }
}

int Server::handle_sigchld_fd_static(int fd, std::uint32_t mask, void* data) {
    (void)fd;
    (void)mask;
    auto* server = static_cast<Server*>(data);
    if (server != nullptr) {
        server->reap_children();
    }
    return 0;
}

// ---------------------------------------------------------------------------
// IPC server
// ---------------------------------------------------------------------------

namespace {

int ipc_listener_callback(int fd, std::uint32_t mask, void* data) {
    (void)fd;
    (void)mask;
    auto* server = static_cast<Server*>(data);
    if (server != nullptr) {
        server->on_ipc_listener();
    }
    return 0;
}

int ipc_client_callback(int fd, std::uint32_t mask, void* data) {
    (void)fd;
    auto* client = static_cast<IpcClient*>(data);
    if (client == nullptr || client->server == nullptr) {
        return 0;
    }
    if ((mask & WL_EVENT_WRITABLE) != 0 && !client->out_buffer.empty()) {
        client->server->on_ipc_writable(*client);
        return 0;
    }
    if ((mask & WL_EVENT_READABLE) != 0) {
        client->server->on_ipc_readable(*client);
    }
    return 0;
}

}  // namespace

std::string Server::ipc_socket_path() const {
    const char* env_socket = std::getenv("DAYO_SOCKET");
    const char* runtime_dir = std::getenv("XDG_RUNTIME_DIR");
    return ipc::socket_path(
        env_socket != nullptr ? std::optional<std::string_view>(env_socket) : std::nullopt,
        runtime_dir != nullptr ? std::optional<std::string_view>(runtime_dir) : std::nullopt,
        static_cast<long>(::getuid()));
}

void Server::start_ipc() {
    ipc_path_ = ipc_socket_path();
    ::unlink(ipc_path_.c_str());
    ipc_listener_fd_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ipc_listener_fd_ < 0) {
        wlr_log(WLR_ERROR, "IPC: socket() failed");
        return;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    if (ipc_path_.size() >= sizeof(address.sun_path)) {
        wlr_log(WLR_ERROR, "IPC: socket path too long: %s", ipc_path_.c_str());
        ::close(ipc_listener_fd_);
        ipc_listener_fd_ = -1;
        return;
    }
    std::strncpy(address.sun_path, ipc_path_.c_str(), sizeof(address.sun_path) - 1);
    if (::bind(ipc_listener_fd_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        wlr_log(WLR_ERROR, "IPC: bind(%s) failed: %s", ipc_path_.c_str(), std::strerror(errno));
        ::close(ipc_listener_fd_);
        ipc_listener_fd_ = -1;
        return;
    }
    ::chmod(ipc_path_.c_str(), 0600);
    if (::listen(ipc_listener_fd_, 16) != 0) {
        wlr_log(WLR_ERROR, "IPC: listen failed: %s", std::strerror(errno));
        ::close(ipc_listener_fd_);
        ipc_listener_fd_ = -1;
        ::unlink(ipc_path_.c_str());
        return;
    }
    ::setenv("DAYO_SOCKET", ipc_path_.c_str(), 1);
    set_nonblocking(ipc_listener_fd_);
    wl_event_loop* loop = wl_display_get_event_loop(display_);
    ipc_listener_source_ =
        wl_event_loop_add_fd(loop, ipc_listener_fd_, WL_EVENT_READABLE, ipc_listener_callback, this);
    wlr_log(WLR_INFO, "IPC listening on %s", ipc_path_.c_str());
}

void Server::stop_ipc() {
    for (const auto& client : ipc_clients_) {
        if (client->source != nullptr) {
            wl_event_source_remove(client->source);
        }
        if (client->fd >= 0) {
            ::close(client->fd);
        }
    }
    ipc_clients_.clear();
    if (ipc_listener_source_ != nullptr) {
        wl_event_source_remove(ipc_listener_source_);
        ipc_listener_source_ = nullptr;
    }
    if (ipc_listener_fd_ >= 0) {
        ::close(ipc_listener_fd_);
        ipc_listener_fd_ = -1;
    }
    if (!ipc_path_.empty()) {
        ::unlink(ipc_path_.c_str());
    }
}

void Server::on_ipc_listener() {
    while (true) {
        const int fd = ::accept4(ipc_listener_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            break;
        }
        auto client = std::make_unique<IpcClient>();
        client->server = this;
        client->fd = fd;
        wl_event_loop* loop = wl_display_get_event_loop(display_);
        client->source =
            wl_event_loop_add_fd(loop, fd, WL_EVENT_READABLE, ipc_client_callback, client.get());
        ipc_clients_.push_back(std::move(client));
    }
}

void Server::flush_ipc_client(IpcClient& client) {
    while (client.out_offset < client.out_buffer.size()) {
        const ssize_t sent = ::send(client.fd, client.out_buffer.data() + client.out_offset,
                                    client.out_buffer.size() - client.out_offset, MSG_NOSIGNAL);
        if (sent > 0) {
            client.out_offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (client.source != nullptr) {
                wl_event_source_fd_update(client.source, WL_EVENT_READABLE | WL_EVENT_WRITABLE);
            }
            return;
        }
        break;
    }
    if (client.out_offset >= client.out_buffer.size() && client.close_after_flush) {
        const bool quit = client.quit_after_flush;
        destroy_ipc_client(client);
        if (quit) {
            quit_requested_ = true;
            terminate();
        }
    }
}

void Server::destroy_ipc_client(IpcClient& client) {
    if (client.source != nullptr) {
        wl_event_source_remove(client.source);
        client.source = nullptr;
    }
    if (client.fd >= 0) {
        ::close(client.fd);
        client.fd = -1;
    }
    for (auto it = ipc_clients_.begin(); it != ipc_clients_.end(); ++it) {
        if (it->get() == &client) {
            ipc_clients_.erase(it);
            break;
        }
    }
}

void Server::on_ipc_writable(IpcClient& client) {
    flush_ipc_client(client);
}

void Server::on_ipc_readable(IpcClient& client) {
    char buffer[4096];
    const ssize_t received = ::recv(client.fd, buffer, sizeof(buffer), 0);
    if (received == 0) {
        destroy_ipc_client(client);
        return;
    }
    if (received < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
            destroy_ipc_client(client);
        }
        return;
    }
    client.in_buffer.append(buffer, static_cast<std::size_t>(received));
    std::size_t newline = client.in_buffer.find('\n');
    if (newline == std::string::npos) {
        // Keep buffering; also guard against unbounded lines.
        if (client.in_buffer.size() > 65536) {
            destroy_ipc_client(client);
        }
        return;
    }
    const std::string line = client.in_buffer.substr(0, newline);
    client.in_buffer.erase(0, newline + 1);
    bool quit_after = false;
    client.out_buffer += handle_ipc_command(line, quit_after);
    client.quit_after_flush = quit_after;
    client.close_after_flush = true;
    flush_ipc_client(client);
}

std::string Server::handle_ipc_command(const std::string& line, bool& quit_after) {
    quit_after = false;
    ipc::Command command;
    std::string error;
    if (!ipc::parse_command(line, config_.core.tags, command, error)) {
        return "ERR " + error + "\n";
    }
    switch (command.kind) {
        case ipc::CommandKind::Ping:
            return "OK pong\n";
        case ipc::CommandKind::Query:
            return "OK\n" + core_.dump() + "OK\n";
        case ipc::CommandKind::Reload:
            return reload_config() ? std::string("OK reloaded\n")
                                   : std::string("ERR reload failed (see the compositor log)\n");
        case ipc::CommandKind::Quit:
            quit_after = true;
            return "OK bye\n";
        case ipc::CommandKind::Action: {
            bool quit = false;
            dispatch_action(command.action, &quit);
            if (quit) {
                quit_after = true;
            }
            return "OK\n";
        }
    }
    return "ERR unknown command\n";
}

// ---------------------------------------------------------------------------
// Run loop
// ---------------------------------------------------------------------------

void Server::remove_all_listeners() {
    for (const auto& sout : outputs_) {
        wl_list_remove(&sout->frame.link);
        wl_list_remove(&sout->destroy.link);
        wl_list_remove(&sout->request_state.link);
    }
    for (const auto& window : windows_) {
        remove_window_listeners(*window);
    }
    for (const auto& entry : layers_) {
        if (entry->layer != nullptr) {
            wl_list_remove(&entry->layer_destroy.link);
            wl_list_remove(&entry->layer_new_popup.link);
            if (entry->surface_listeners_attached && entry->layer->surface != nullptr) {
                wl_list_remove(&entry->surface_map.link);
                wl_list_remove(&entry->surface_unmap.link);
                wl_list_remove(&entry->surface_commit.link);
                wl_list_remove(&entry->surface_destroy.link);
            }
        }
    }
    for (const auto& entry : input_entries_) {
        if (entry->device == nullptr) {
            continue;
        }
        wl_list_remove(&entry->destroy.link);
        if (entry->key_listener_attached) {
            wl_list_remove(&entry->key.link);
        }
        switch (entry->device->type) {
            case WLR_INPUT_DEVICE_POINTER: {
                wlr_pointer* pointer = wlr_pointer_from_input_device(entry->device);
                wl_list_remove(&entry->motion.link);
                wl_list_remove(&entry->motion_absolute.link);
                wl_list_remove(&entry->button.link);
                wl_list_remove(&entry->axis.link);
                wl_list_remove(&entry->frame.link);
                (void)pointer;
                break;
            }
            case WLR_INPUT_DEVICE_TOUCH: {
                wl_list_remove(&entry->touch_down.link);
                wl_list_remove(&entry->touch_up.link);
                wl_list_remove(&entry->touch_motion.link);
                wl_list_remove(&entry->touch_cancel.link);
                break;
            }
            default:
                break;
        }
    }
    if (xwayland_ != nullptr) {
        wl_list_remove(&xwayland_new_surface_.link);
        wl_list_remove(&xwayland_ready_.link);
    }
}

int Server::run() {
    if (!create_globals()) {
        return 1;
    }
    wl_event_loop* loop = wl_display_get_event_loop(display_);
    wl_event_loop_add_signal(loop, SIGINT, handle_term_signal, display_);
    wl_event_loop_add_signal(loop, SIGTERM, handle_term_signal, display_);

    const char* socket_name = nullptr;
    if (const char* env_display = std::getenv("WAYLAND_DISPLAY");
        env_display != nullptr && env_display[0] != '\0') {
        // Honour a preset display name (e.g. nested/test sessions);
        // wl_display_add_socket_auto() would otherwise pick wayland-N.
        if (wl_display_add_socket(display_, env_display) == 0) {
            socket_name = env_display;
        }
    }
    if (socket_name == nullptr) {
        socket_name = wl_display_add_socket_auto(display_);
    }
    if (socket_name == nullptr) {
        wlr_log(WLR_ERROR, "failed to add Wayland socket");
        return 1;
    }
    ::setenv("WAYLAND_DISPLAY", socket_name, 1);

    if (::pipe2(sigchld_pipe_, O_NONBLOCK | O_CLOEXEC) == 0) {
        g_sigchld_pipe_write = sigchld_pipe_[1];
        struct sigaction action {};
        action.sa_handler = handle_sigchld;
        sigemptyset(&action.sa_mask);
        action.sa_flags = SA_NOCLDSTOP | SA_RESTART;
        sigaction(SIGCHLD, &action, nullptr);
        sigchld_source_ = wl_event_loop_add_fd(loop, sigchld_pipe_[0], WL_EVENT_READABLE,
                                               &Server::handle_sigchld_fd_static, this);
    }

    start_ipc();
    if (!wlr_backend_start(backend_)) {
        wlr_log(WLR_ERROR, "failed to start backend");
        stop_ipc();
        return 1;
    }
    run_exec_once();
    wl_display_run(display_);

    stop_ipc();
    if (sigchld_source_ != nullptr) {
        wl_event_source_remove(sigchld_source_);
        sigchld_source_ = nullptr;
    }
    if (sigchld_pipe_[0] >= 0) {
        ::close(sigchld_pipe_[0]);
    }
    if (sigchld_pipe_[1] >= 0) {
        ::close(sigchld_pipe_[1]);
    }
    g_sigchld_pipe_write = -1;
    struct sigaction action {};
    action.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &action, nullptr);
    remove_all_listeners();
    // wlroots asserts in its destroy paths that compositor listeners on
    // its globals have been removed first.
    if (seat_ != nullptr) {
        wl_list_remove(&seat_request_set_cursor_.link);
    }
    if (backend_ != nullptr) {
        wl_list_remove(&backend_new_output_.link);
        wl_list_remove(&backend_new_input_.link);
    }
    if (xdg_shell_ != nullptr) {
        wl_list_remove(&xdg_new_toplevel_.link);
        wl_list_remove(&xdg_new_popup_.link);
    }
    if (layer_shell_ != nullptr) {
        wl_list_remove(&layer_new_surface_.link);
    }
    if (activation_ != nullptr) {
        wl_list_remove(&activation_request_.link);
    }
    if (keyboard_group_ != nullptr) {
        wl_list_remove(&keyboard_group_key_.link);
        wl_list_remove(&keyboard_group_modifiers_.link);
    }
    if (virtual_keyboard_manager_ != nullptr) {
        wl_list_remove(&virtual_keyboard_new_.link);
    }
    if (virtual_pointer_manager_ != nullptr) {
        wl_list_remove(&virtual_pointer_new_.link);
    }
    wl_display_destroy(display_);
    display_ = nullptr;
    wlr_log(WLR_INFO, "dayo exiting");
    return 0;
}

}  // namespace dayo
