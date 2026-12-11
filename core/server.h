// core/server.h - wlroots compositor adapter.
//
// Owns every wlroots object, translates wlroots events into core (WmCore)
// calls, and applies core decisions (geometry, focus, close requests) back
// to clients. All policy lives in core/wm; this layer is translation only.
//
// Scene graph layout (bottom to top):
//   background rects, layer BACKGROUND, layer BOTTOM, tiled windows,
//   floating windows, layer TOP, layer OVERLAY, fullscreen windows.

#pragma once

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

extern "C" {
#include <wayland-server-core.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_keyboard_group.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_touch.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/allocator.h>
#include <wlr/backend.h>
#include <xkbcommon/xkbcommon.h>

#include <wlr/util/log.h>
}  // extern "C"

#include "core/config.h"
#include "core/wm.h"

struct wlr_xwayland;
struct wlr_xwayland_surface;
struct wlr_virtual_keyboard_v1;
struct wlr_virtual_keyboard_manager_v1;
struct wlr_virtual_pointer_v1;
struct wlr_virtual_pointer_v1_new_pointer_event;
struct wlr_virtual_pointer_manager_v1;

namespace dayo {

class Server;

struct CompiledBinding {
    Action action;
    xkb_keysym_t keysym = XKB_KEY_NoSymbol;  // ChordType::Key
    std::uint32_t button = 0;                // ChordType::MouseButton (BTN_* code)
    WheelDirection wheel = WheelDirection::Up;  // ChordType::Wheel
    ChordType type = ChordType::Key;
    std::uint32_t modifiers = 0;  // dayo Mod* bits
};

struct ServerWindow {
    Server* server = nullptr;
    enum class Kind { Xdg, Xwayland };
    Kind kind = Kind::Xdg;
    std::uint64_t core_id = 0;  // 0 until mapped into the core

    wlr_xdg_surface* xdg_surface = nullptr;
    wlr_xdg_toplevel* toplevel = nullptr;
    wlr_xwayland_surface* xsurface = nullptr;
    wlr_surface* surface = nullptr;

    wlr_scene_tree* container = nullptr;      // border + surface, per category tree
    wlr_scene_tree* surface_tree = nullptr;   // xdg surface / subsurface tree
    wlr_scene_rect* border = nullptr;
    bool unmanaged = false;  // XWayland override-redirect: shown, not managed
    bool listeners_attached = false;
    bool initial_configure_sent = false;  // XWayland override-redirect: shown, not managed

    wl_listener surface_map{};
    wl_listener surface_unmap{};
    wl_listener surface_destroy{};
    wl_listener surface_commit{};
    // xdg toplevel
    wl_listener toplevel_set_title{};
    wl_listener toplevel_set_app_id{};
    wl_listener toplevel_request_maximize{};
    wl_listener toplevel_request_fullscreen{};
    wl_listener toplevel_request_minimize{};
    wl_listener toplevel_request_move{};
    wl_listener toplevel_request_resize{};
    wl_listener toplevel_request_show_menu{};
    wl_listener toplevel_set_parent{};
    wl_listener toplevel_destroy{};
    // xwayland
    wl_listener xsurf_request_configure{};
    wl_listener xsurf_request_move{};
    wl_listener xsurf_request_resize{};
    wl_listener xsurf_request_maximize{};
    wl_listener xsurf_request_fullscreen{};
    wl_listener xsurf_request_close{};
    wl_listener xsurf_request_activate{};
    wl_listener xsurf_associate{};
    wl_listener xsurf_dissociate{};
    wl_listener xsurf_set_title{};
    wl_listener xsurf_set_class{};
    wl_listener xsurf_set_geometry{};
    wl_listener xsurf_destroy{};
};

struct ServerOutput {
    Server* server = nullptr;
    wlr_output* output = nullptr;
    wlr_scene_output* scene_output = nullptr;
    wlr_scene_rect* background = nullptr;
    std::string name;
    bool enabled = false;
    bool layers_dirty = true;
    wl_listener frame{};
    wl_listener destroy{};
    wl_listener request_state{};
};

struct LayerEntry {
    Server* server = nullptr;
    wlr_layer_surface_v1* layer = nullptr;
    wlr_scene_layer_surface_v1* scene_layer = nullptr;
    ServerOutput* output = nullptr;
    bool mapped = false;
    wl_listener layer_destroy{};
    wl_listener layer_new_popup{};
    wl_listener surface_map{};
    wl_listener surface_unmap{};
    wl_listener surface_commit{};
    wl_listener surface_destroy{};
    bool surface_listeners_attached = true;
};

struct InputEntry {
    Server* server = nullptr;
    wlr_input_device* device = nullptr;
    wl_listener destroy{};
    wl_listener key{};        // per-device debug tap for keyboards
    bool key_listener_attached = false;
    wl_listener modifiers{};  // keyboard group only
    wl_listener motion{};
    wl_listener motion_absolute{};
    wl_listener button{};
    wl_listener axis{};
    wl_listener frame{};
    wl_listener touch_down{};
    wl_listener touch_up{};
    wl_listener touch_motion{};
    wl_listener touch_cancel{};
};

struct IpcClient {
    Server* server = nullptr;
    int fd = -1;
    wl_event_source* source = nullptr;
    std::string in_buffer;
    std::string out_buffer;
    std::size_t out_offset = 0;
    bool quit_after_flush = false;
    bool close_after_flush = false;
};

class Server {
public:
    Server(Config config, std::string config_path);
    ~Server();

    // Blocks until quit; returns the process exit code.
    int run();
    void terminate();

    // Internal callbacks (public because wlroots listener trampolines in
    // server.cpp are free functions; this header is not installed).
    static int handle_sigchld_fd_static(int fd, std::uint32_t mask, void* data);
    // Setup ---------------------------------------------------------------
    bool create_globals();
    void create_xwayland();
    void destroy_xwayland();
    void start_ipc();
    void stop_ipc();
    std::string ipc_socket_path() const;
    void spawn_detached(const std::string& command);
    void run_exec_once();

    // Config --------------------------------------------------------------
    void rebuild_bindings();
    bool reload_config();
    void apply_keymap();
    void apply_libinput_settings(wlr_input_device* device);
    void apply_cursor_theme();
    void apply_all_outputs();

    // Outputs -------------------------------------------------------------
    void on_new_output(wlr_output* output);
    void apply_output_config(ServerOutput& sout);
    void remove_server_output(ServerOutput& sout);
    void update_output_manager_config();
    ServerOutput* find_server_output(wlr_output* output);
    ServerOutput* find_server_output(const std::string& name);

    // Windows -------------------------------------------------------------
    void on_new_xdg_toplevel(wlr_xdg_toplevel* toplevel);
    void on_new_xwayland_surface(wlr_xwayland_surface* xsurface);
    void map_window(ServerWindow& window);
    void unmap_window(ServerWindow& window);
    void destroy_window(ServerWindow& window);
    void remove_window_listeners(ServerWindow& window);
    void remove_all_listeners();
    ServerWindow* window_by_core_id(std::uint64_t id);
    ServerWindow* window_by_surface(wlr_surface* surface);
    wlr_scene_tree* category_tree(ServerWindow& window);
    void reparent_window(ServerWindow& window);
    void arrange_and_apply();
    void apply_focus();
    void apply_window_states(ServerWindow& window, const WmRect& geo, bool visible);
    void send_close(ServerWindow& window);
    void handle_new_popup(wlr_xdg_popup* popup);

    // Layers --------------------------------------------------------------
    void on_new_layer_surface(wlr_layer_surface_v1* layer);
    void arrange_layers(ServerOutput& sout);
    void mark_layers_dirty(ServerOutput* sout);

    // Input ---------------------------------------------------------------
    void on_new_input(wlr_input_device* device);
    void on_new_virtual_keyboard(wlr_virtual_keyboard_v1* keyboard);
    void update_seat_capabilities();
    void on_new_virtual_pointer(wlr_virtual_pointer_v1_new_pointer_event* event);
    void on_keyboard_key(wlr_keyboard* keyboard, const wlr_keyboard_key_event* event);
    void on_pointer_motion(double lx, double ly, std::uint32_t time_msec,
                           wlr_input_device* device, bool absolute, double nx, double ny);
    void on_pointer_button(const wlr_pointer_button_event* event);
    void on_pointer_axis(const wlr_pointer_axis_event* event);
    void process_pointer_focus(std::uint32_t time_msec);
    void set_default_cursor();
    void start_drag(ServerWindow& window, bool resize, std::uint32_t time_msec);
    void end_drag();
    bool dispatch_action(const Action& action, bool* quit_requested);
    bool dispatch_binding(const CompiledBinding& binding);
    void after_focus_change();

    // IPC -------------------------------------------------------------------
    void on_ipc_readable(IpcClient& client);
    void on_ipc_listener();
    void reap_children();
    void on_ipc_writable(IpcClient& client);
    void flush_ipc_client(IpcClient& client);
    void destroy_ipc_client(IpcClient& client);
    std::string handle_ipc_command(const std::string& line, bool& quit_after);

    Config config_;
    std::string config_path_;
    WmCore core_;

    wl_display* display_ = nullptr;
    wlr_backend* backend_ = nullptr;
    wlr_session* session_ = nullptr;
    wlr_renderer* renderer_ = nullptr;
    wlr_allocator* allocator_ = nullptr;
    wlr_scene* scene_ = nullptr;
    wlr_output_layout* output_layout_ = nullptr;
    wlr_seat* seat_ = nullptr;
    wlr_cursor* cursor_ = nullptr;
    wlr_xcursor_manager* cursor_manager_ = nullptr;
    wlr_keyboard_group* keyboard_group_ = nullptr;
    wlr_xdg_shell* xdg_shell_ = nullptr;
    wlr_layer_shell_v1* layer_shell_ = nullptr;
    wlr_xwayland* xwayland_ = nullptr;
    wlr_output_manager_v1* output_manager_ = nullptr;
    wlr_xdg_activation_v1* activation_ = nullptr;
    wlr_virtual_keyboard_manager_v1* virtual_keyboard_manager_ = nullptr;
    wlr_virtual_pointer_manager_v1* virtual_pointer_manager_ = nullptr;
    bool touch_seen_ = false;
    wlr_compositor* compositor_ = nullptr;

    wlr_scene_tree* bg_tree_ = nullptr;
    wlr_scene_tree* layer_bg_tree_ = nullptr;
    wlr_scene_tree* layer_bottom_tree_ = nullptr;
    wlr_scene_tree* tiled_tree_ = nullptr;
    wlr_scene_tree* floating_tree_ = nullptr;
    wlr_scene_tree* layer_top_tree_ = nullptr;
    wlr_scene_tree* layer_overlay_tree_ = nullptr;
    wlr_scene_tree* fullscreen_tree_ = nullptr;

    std::vector<std::unique_ptr<ServerWindow>> windows_;
    std::vector<std::unique_ptr<ServerOutput>> outputs_;
    std::vector<std::unique_ptr<LayerEntry>> layers_;
    std::vector<std::unique_ptr<InputEntry>> input_entries_;
    std::vector<CompiledBinding> bindings_;
    std::set<std::uint32_t> swallowed_keycodes_;

    // Pointer/drag state
    bool dragging_ = false;
    bool drag_resize_ = false;
    ServerWindow* drag_window_ = nullptr;
    double drag_last_x_ = 0;
    double drag_last_y_ = 0;
    wlr_surface* pointer_surface_ = nullptr;
    wlr_surface* keyboard_focus_layer_surface_ = nullptr;

    // IPC
    int ipc_listener_fd_ = -1;
    wl_event_source* ipc_listener_source_ = nullptr;
    std::vector<std::unique_ptr<IpcClient>> ipc_clients_;
    std::string ipc_path_;

    // Child reaping
    std::set<pid_t> spawned_pids_;
    int sigchld_pipe_[2] = {-1, -1};
    wl_event_source* sigchld_source_ = nullptr;

    bool quit_requested_ = false;

    // Listener storage (data pointers point at the relevant struct).
    wl_listener backend_new_output_{};
    wl_listener backend_new_input_{};
    wl_listener xdg_new_toplevel_{};
    wl_listener xdg_new_popup_{};
    wl_listener layer_new_surface_{};
    wl_listener xwayland_new_surface_{};
    wl_listener xwayland_ready_{};
    wl_listener seat_request_set_cursor_{};
    wl_listener activation_request_{};
    wl_listener keyboard_group_key_{};
    wl_listener keyboard_group_modifiers_{};
    wl_listener xdg_shell_destroy_{};
    wl_listener virtual_keyboard_new_{};
    wl_listener virtual_pointer_new_{};
};

}  // namespace dayo
