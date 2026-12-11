// core/wm.h - pure window-manager state machine.
//
// This is the testable heart of dayo: tags/workspaces, outputs, window
// order, focus, rules, and action dispatch. It has no wlroots or Wayland
// dependency. The compositor adapter (core/server.cpp) owns wlroots objects,
// translates their events into calls here, and applies the rectangles and
// effects this core computes back to the clients.
//
// Model summary (v0.1.0):
//   * State is kept per output: viewed tag mask, previous mask,
//     mfact, nmaster, gaps toggle, window order, and focus history (MRU).
//   * There is one global keyboard focus, which always lives on the
//     "current" output (focus follows output switches).
//   * Windows have a tag mask (never zero), an output name ("" while no
//     output exists), floating/fullscreen flags, and a saved floating
//     geometry in layout coordinates.
//   * Invariants: viewed masks and window tag masks are never zero; the
//     focused window is always visible, or there is no focus.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/config.h"
#include "layout/layout.h"

namespace dayo {

using WmRect = layout::Rect;

struct WindowProps {
    std::string title;
    std::string app_id;
    bool xwayland = false;
    bool dialog = false;      // client-declared dialog / transient-for parent
    bool transient = false;   // has a managed parent window
    std::uint64_t transient_for = 0;
};

struct WindowState {
    std::uint64_t id = 0;
    std::string title;
    std::string app_id;
    bool xwayland = false;
    bool dialog = false;
    std::uint32_t tags = 1;
    std::string output;  // "" when no output exists yet
    bool floating = false;
    bool fullscreen = false;
    bool urgent = false;
    bool mapped = true;
    std::optional<int> border_width;  // from a window rule
    std::optional<Size> rule_size;
    std::optional<Position> rule_position;
    WmRect floating_geo{};     // saved geometry when floating (layout coords)
    bool has_floating_geo = false;
    WmRect last_geo{};         // last arranged content rect (layout coords)
    bool has_last_geo = false;
};

// Per-tag layout state (expr breaking change: layout parameters are now
// kept per tag instead of per output).
struct TagState {
    double mfact = 0.55;
    int nmaster = 1;
    bool gaps_enabled = true;
};

struct OutputState {
    std::string name;
    WmRect full{};    // logical size + layout position
    WmRect usable{};  // full minus layer-shell exclusive zones (layout coords)
    std::uint32_t viewed = 1;
    std::uint32_t prev_viewed = 1;
    std::vector<TagState> tag_states;  // indexed by tag bit position
    std::vector<std::uint64_t> order;  // layout order, master first
    std::vector<std::uint64_t> mru;    // focus history, most recent last
};

// Side effects the compositor adapter must perform after an action.
struct ActionResult {
    std::vector<std::string> spawns;               // shell commands to run detached
    std::vector<std::uint64_t> close_ids;          // windows to ask to close
    bool quit = false;
    bool reload = false;
    bool focus_changed = false;
    bool geometry_changed = false;                 // re-arrange every output
    std::optional<std::uint64_t> focused;          // keyboard focus after the action
    std::optional<WmRect> warp_to;                 // cursor warp target, if requested
};

class WmCore {
public:
    explicit WmCore(Config config);

    const Config& config() const { return config_; }

    // Outputs ---------------------------------------------------------------
    void add_output(const std::string& name, const WmRect& full);
    void remove_output(const std::string& name);
    void set_output_position(const std::string& name, int x, int y);
    void set_output_full(const std::string& name, const WmRect& full);
    void set_output_usable(const std::string& name, const WmRect& usable);
    [[nodiscard]] bool has_output(const std::string& name) const;
    [[nodiscard]] std::vector<std::string> output_names() const;
    [[nodiscard]] const OutputState* output(const std::string& name) const;
    // Per-tag state (expr): tag_index is 0-based; nullptr when out of range.
    [[nodiscard]] const TagState* tag_state(const std::string& output, int tag_index) const;
    // State of the lowest viewed tag (the "active" tag for layout params).
    [[nodiscard]] const TagState* active_tag_state(const std::string& output) const;
    [[nodiscard]] std::string current_output_name() const;  // "" if none

    // Windows ---------------------------------------------------------------
    std::uint64_t add_window(const WindowProps& props);
    void remove_window(std::uint64_t id);
    void set_window_mapped(std::uint64_t id, bool mapped);
    void set_window_title(std::uint64_t id, std::string title);
    void set_window_app_id(std::uint64_t id, std::string app_id);
    void set_urgent(std::uint64_t id, bool urgent);
    void set_fullscreen(std::uint64_t id, bool fullscreen);
    void set_floating(std::uint64_t id, bool floating);
    // Honour focus_on_activate: focus (and view the window's tags) or mark urgent.
    void request_activate(std::uint64_t id);
    [[nodiscard]] const WindowState* window(std::uint64_t id) const;
    [[nodiscard]] std::vector<std::uint64_t> all_window_ids() const;
    [[nodiscard]] std::vector<std::uint64_t> visible_windows(const std::string& output) const;
    [[nodiscard]] bool is_visible(std::uint64_t id) const;

    // Focus -----------------------------------------------------------------
    [[nodiscard]] std::optional<std::uint64_t> focused() const { return focused_; }
    void focus_window(std::uint64_t id);
    void clear_focus();

    // Arrangement -----------------------------------------------------------
    // Content rects (layout coords, borders excluded) for visible windows
    // on one output. Also refreshes each window's last_geo.
    std::map<std::uint64_t, WmRect> arrange(const std::string& output);
    std::map<std::uint64_t, WmRect> arrange_all();
    [[nodiscard]] int effective_border_width(std::uint64_t id) const;
    [[nodiscard]] bool effective_floating(std::uint64_t id) const;

    // Floating manipulation (mouse drags, client move/resize requests) ------
    void move_floating(std::uint64_t id, int dx, int dy);
    void resize_floating(std::uint64_t id, int dx, int dy);
    void set_floating_geo(std::uint64_t id, const WmRect& geo);

    // Actions ---------------------------------------------------------------
    ActionResult apply(const Action& action);
    // Apply after a new window appears (focus decision already made in
    // add_window); returns focus/geometry change flags for the adapter.
    [[nodiscard]] ActionResult last_add_result() const { return last_add_; }

    // Config reload: adopts the new tag list (masks are clamped, never zero).
    void reload_config(Config config);

    // Human/IPC readable state dump (see dayoctl query).
    [[nodiscard]] std::string dump() const;

private:
    [[nodiscard]] OutputState* find_output(const std::string& name);
    [[nodiscard]] const OutputState* find_output(const std::string& name) const;
    [[nodiscard]] OutputState* current_output();
    TagState& active_tag_state(OutputState& output);
    TagState default_tag_state() const;
    void ensure_tag_states(OutputState& output);
    [[nodiscard]] std::uint32_t all_tags_mask() const;
    [[nodiscard]] std::uint32_t clamp_tags(std::uint32_t mask) const;
    void ensure_output_focus(OutputState& output, bool allow_focus_steal);
    void touch_mru(OutputState& output, std::uint64_t id);
    void erase_from_order(OutputState& output, std::uint64_t id);
    void resolve_floating_geo(WindowState& window, OutputState& output);
    WmRect default_floating_geo(const OutputState& output, const WindowState& window) const;
    void clamp_to_output(WmRect& geo, const OutputState& output) const;
    std::optional<std::uint64_t> directional_target(std::uint64_t from, Direction direction) const;
    std::optional<std::string> directional_output(const std::string& from,
                                                  Direction direction) const;
    void set_viewed(OutputState& output, std::uint32_t mask);
    void after_focus_loss(OutputState& output);
    bool rule_matches(const WindowRule& rule, const WindowProps& props) const;

    Config config_;
    std::vector<OutputState> outputs_;
    std::map<std::uint64_t, WindowState> windows_;
    std::uint64_t next_id_ = 1;
    std::optional<std::uint64_t> focused_;
    std::string current_output_;
    ActionResult last_add_;
};

}  // namespace dayo
