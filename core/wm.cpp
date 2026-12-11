// core/wm.cpp - see wm.h for the model.

#include "core/wm.h"

#include <algorithm>
#include <cmath>
#include <regex>
#include <sstream>

namespace dayo {
namespace {

int clamp_int(int value, int lo, int hi) {
    return std::clamp(value, lo, hi);
}

double clamp_mfact_value(double value) {
    if (!std::isfinite(value)) {
        return 0.55;
    }
    return std::clamp(value, 0.05, 0.95);
}

bool regex_search_safe(const std::string& pattern, const std::string& text) {
    try {
        return std::regex_search(text, std::regex(pattern, std::regex::ECMAScript));
    } catch (const std::regex_error&) {
        return false;
    }
}

WindowState* window_by_id(std::map<std::uint64_t, WindowState>& windows, std::uint64_t id) {
    const auto found = windows.find(id);
    return found == windows.end() ? nullptr : &found->second;
}

int lowest_set_bit(std::uint32_t mask) {
    int index = 0;
    while (mask > 1) {
        mask >>= 1;
        ++index;
    }
    return index;
}

}  // namespace

// ---------------------------------------------------------------------------
// Construction / outputs
// ---------------------------------------------------------------------------

WmCore::WmCore(Config config) : config_(std::move(config)) {}

std::uint32_t WmCore::all_tags_mask() const {
    const auto count = static_cast<unsigned>(std::max<std::size_t>(1, config_.core.tags.size()));
    if (count >= 32) {
        return 0xFFFFFFFFu;
    }
    return (1u << count) - 1u;
}

std::uint32_t WmCore::clamp_tags(std::uint32_t mask) const {
    std::uint32_t result = mask & all_tags_mask();
    return result == 0 ? 1u : result;
}

OutputState* WmCore::find_output(const std::string& name) {
    for (OutputState& output : outputs_) {
        if (output.name == name) {
            return &output;
        }
    }
    return nullptr;
}

const OutputState* WmCore::find_output(const std::string& name) const {
    for (const OutputState& output : outputs_) {
        if (output.name == name) {
            return &output;
        }
    }
    return nullptr;
}

OutputState* WmCore::current_output() {
    if (OutputState* found = find_output(current_output_)) {
        return found;
    }
    return outputs_.empty() ? nullptr : &outputs_.front();
}

bool WmCore::has_output(const std::string& name) const {
    return find_output(name) != nullptr;
}

std::vector<std::string> WmCore::output_names() const {
    std::vector<std::string> names;
    names.reserve(outputs_.size());
    for (const OutputState& output : outputs_) {
        names.push_back(output.name);
    }
    return names;
}

const OutputState* WmCore::output(const std::string& name) const {
    return find_output(name);
}

std::string WmCore::current_output_name() const {
    if (focused_.has_value()) {
        if (const WindowState* window = this->window(*focused_)) {
            if (!window->output.empty() && has_output(window->output)) {
                return window->output;
            }
        }
    }
    if (has_output(current_output_)) {
        return current_output_;
    }
    return outputs_.empty() ? std::string() : outputs_.front().name;
}

TagState WmCore::default_tag_state() const {
    TagState state;
    state.mfact = clamp_mfact_value(config_.layout.mfact);
    state.nmaster = std::max(0, config_.layout.nmaster);
    state.gaps_enabled = true;
    return state;
}

void WmCore::ensure_tag_states(OutputState& output) {
    const std::size_t wanted = std::max<std::size_t>(1, config_.core.tags.size());
    if (output.tag_states.size() < wanted) {
        output.tag_states.resize(wanted, default_tag_state());
    }
}

TagState& WmCore::active_tag_state(OutputState& output) {
    ensure_tag_states(output);
    const int index = std::min(lowest_set_bit(output.viewed),
                               static_cast<int>(output.tag_states.size()) - 1);
    return output.tag_states[static_cast<std::size_t>(std::max(0, index))];
}

const TagState* WmCore::tag_state(const std::string& name, int tag_index) const {
    const OutputState* state = find_output(name);
    if (state == nullptr || tag_index < 0 ||
        tag_index >= static_cast<int>(state->tag_states.size())) {
        return nullptr;
    }
    return &state->tag_states[static_cast<std::size_t>(tag_index)];
}

const TagState* WmCore::active_tag_state(const std::string& name) const {
    const OutputState* state = find_output(name);
    if (state == nullptr || state->tag_states.empty()) {
        return nullptr;
    }
    const int index = std::min(lowest_set_bit(state->viewed),
                               static_cast<int>(state->tag_states.size()) - 1);
    return &state->tag_states[static_cast<std::size_t>(std::max(0, index))];
}

void WmCore::add_output(const std::string& name, const WmRect& full) {
    if (name.empty() || find_output(name) != nullptr) {
        return;
    }
    OutputState state;
    state.name = name;
    state.full = full;
    state.usable = full;
    state.viewed = 1u;
    state.prev_viewed = 1u;
    state.tag_states.assign(std::max<std::size_t>(1, config_.core.tags.size()),
                            default_tag_state());
    outputs_.push_back(state);

    // Adopt any orphan windows (created before the first output existed).
    OutputState& added = outputs_.back();
    for (auto& [id, window] : windows_) {
        if (window.output.empty()) {
            window.output = name;
            added.order.push_back(id);
            resolve_floating_geo(window, added);
        }
    }
    const bool first_output = outputs_.size() == 1;
    if (current_output_.empty()) {
        current_output_ = name;
    }
    // Focus the first visible window if nothing is focused yet. Only the
    // first output may claim the current-output context this way; adding
    // a hot-plugged output must not redirect new windows or focus.
    if (!focused_.has_value() && first_output) {
        ensure_output_focus(added, true);
    }
    last_add_.geometry_changed = true;
}

void WmCore::remove_output(const std::string& name) {
    const auto it = std::find_if(outputs_.begin(), outputs_.end(),
                                 [&](const OutputState& o) { return o.name == name; });
    if (it == outputs_.end()) {
        return;
    }
    const std::vector<std::uint64_t> migrating = it->order;
    const bool was_current = current_output_ == name;
    outputs_.erase(it);

    OutputState* target = outputs_.empty() ? nullptr : &outputs_.front();
    for (const std::uint64_t id : migrating) {
        WindowState* window = nullptr;
        for (auto& [wid, w] : windows_) {
            if (wid == id) {
                window = &w;
                break;
            }
        }
        if (window == nullptr) {
            continue;
        }
        window->output = target != nullptr ? target->name : std::string();
        if (target != nullptr) {
            target->order.push_back(id);
            window->has_floating_geo = false;  // coordinates were output-relative
            resolve_floating_geo(*window, *target);
        }
    }
    if (target != nullptr && was_current) {
        current_output_ = target->name;
    }
    if (focused_.has_value()) {
        const WindowState* window = this->window(*focused_);
        if (window == nullptr || !is_visible(*focused_)) {
            focused_.reset();
            if (target != nullptr) {
                ensure_output_focus(*target, true);
            }
        }
    }
    last_add_.geometry_changed = true;
}

void WmCore::set_output_position(const std::string& name, int x, int y) {
    OutputState* state = find_output(name);
    if (state == nullptr) {
        return;
    }
    const int dx = x - state->full.x;
    const int dy = y - state->full.y;
    state->full.x = x;
    state->full.y = y;
    state->usable.x += dx;
    state->usable.y += dy;
    for (const std::uint64_t id : state->order) {
        WindowState* window = nullptr;
        for (auto& [wid, w] : windows_) {
            if (wid == id) {
                window = &w;
                break;
            }
        }
        if (window != nullptr) {
            window->floating_geo.x += dx;
            window->floating_geo.y += dy;
            if (window->has_last_geo) {
                window->last_geo.x += dx;
                window->last_geo.y += dy;
            }
        }
    }
}

void WmCore::set_output_full(const std::string& name, const WmRect& full) {
    OutputState* state = find_output(name);
    if (state == nullptr) {
        return;
    }
    const int dx = full.x - state->full.x;
    const int dy = full.y - state->full.y;
    state->full = full;
    // Keep the usable rectangle's offset into the output, clamped inside.
    WmRect usable = state->usable;
    usable.x += dx;
    usable.y += dy;
    usable.w = std::min(usable.w, std::max(0, full.w));
    usable.h = std::min(usable.h, std::max(0, full.h));
    usable.x = clamp_int(usable.x, full.x, std::max(full.x, full.right() - 1));
    usable.y = clamp_int(usable.y, full.y, std::max(full.y, full.bottom() - 1));
    if (usable.w <= 0 || usable.h <= 0) {
        usable = full;
    }
    state->usable = usable;
    for (const std::uint64_t id : state->order) {
        if (WindowState* window = window_by_id(windows_, id)) {
            window->floating_geo.x += dx;
            window->floating_geo.y += dy;
            if (window->has_last_geo) {
                window->last_geo.x += dx;
                window->last_geo.y += dy;
            }
            clamp_to_output(window->floating_geo, *state);
        }
    }
}

void WmCore::set_output_usable(const std::string& name, const WmRect& usable) {
    OutputState* state = find_output(name);
    if (state == nullptr) {
        return;
    }
    // Clamp to the full output rectangle; fall back to full when empty.
    const int x1 = std::max(usable.x, state->full.x);
    const int x2 = std::min(usable.right(), state->full.right());
    const int y1 = std::max(usable.y, state->full.y);
    const int y2 = std::min(usable.bottom(), state->full.bottom());
    if (x2 > x1 && y2 > y1) {
        state->usable = WmRect{x1, y1, x2 - x1, y2 - y1};
    } else {
        state->usable = state->full;
    }
}

// ---------------------------------------------------------------------------
// Windows
// ---------------------------------------------------------------------------

bool WmCore::rule_matches(const WindowRule& rule, const WindowProps& props) const {
    if (rule.app_id.has_value() && !regex_search_safe(*rule.app_id, props.app_id)) {
        return false;
    }
    if (rule.title.has_value() && !regex_search_safe(*rule.title, props.title)) {
        return false;
    }
    if (rule.xwayland.has_value() && *rule.xwayland != props.xwayland) {
        return false;
    }
    if (rule.dialog.has_value()) {
        const bool is_dialog = props.dialog || props.transient;
        if (*rule.dialog != is_dialog) {
            return false;
        }
    }
    return true;
}

std::uint64_t WmCore::add_window(const WindowProps& props) {
    WindowState window;
    window.id = next_id_++;
    window.title = props.title;
    window.app_id = props.app_id;
    window.xwayland = props.xwayland;
    window.dialog = props.dialog || props.transient;
    window.tags = 1u;
    window.mapped = true;

    // Apply matching rules in file order; later rules override earlier ones.
    std::optional<bool> rule_focus;
    std::optional<std::string> rule_output;
    bool floating_set = false;
    for (const WindowRule& rule : config_.rules) {
        if (!rule_matches(rule, props)) {
            continue;
        }
        if (rule.tags.has_value()) {
            window.tags = clamp_tags(*rule.tags);
        }
        if (rule.output.has_value()) {
            rule_output = *rule.output;
        }
        if (rule.floating.has_value()) {
            window.floating = *rule.floating;
            floating_set = true;
        }
        if (rule.fullscreen.has_value()) {
            window.fullscreen = *rule.fullscreen;
        }
        if (rule.focus.has_value()) {
            rule_focus = *rule.focus;
        }
        if (rule.border_width.has_value()) {
            window.border_width = *rule.border_width;
        }
        if (rule.size.has_value()) {
            window.rule_size = *rule.size;
        }
        if (rule.position.has_value()) {
            window.rule_position = *rule.position;
        }
    }
    // Transients/dialogs float by default unless a rule said otherwise.
    if (!floating_set && window.dialog) {
        window.floating = true;
    }

    // Pick an output: rule target, then current, then first, else orphan.
    std::string target;
    if (rule_output.has_value() && has_output(*rule_output)) {
        target = *rule_output;
    } else if (has_output(current_output_)) {
        target = current_output_;
    } else if (!outputs_.empty()) {
        target = outputs_.front().name;
    }
    window.output = target;

    const std::uint64_t id = window.id;
    windows_.emplace(id, std::move(window));
    WindowState& stored = windows_.at(id);

    last_add_ = ActionResult{};
    last_add_.geometry_changed = true;

    if (OutputState* state = find_output(target)) {
        if (config_.core.new_is_master && !stored.floating && !stored.fullscreen) {
            state->order.insert(state->order.begin(), id);
        } else {
            state->order.push_back(id);
        }
        resolve_floating_geo(stored, *state);
        // Focus: visible new windows take focus unless a rule forbids it.
        // Windows on hidden tags never steal focus.
        const bool wants_focus = !rule_focus.has_value() || *rule_focus;
        if (wants_focus && is_visible(id)) {
            focus_window(id);
            last_add_.focused = focused_;
            last_add_.focus_changed = true;
        } else {
            ensure_output_focus(*state, false);
        }
    }
    return id;
}

void WmCore::remove_window(std::uint64_t id) {
    const auto found = windows_.find(id);
    if (found == windows_.end()) {
        return;
    }
    const std::string output_name = found->second.output;
    if (OutputState* state = find_output(output_name)) {
        erase_from_order(*state, id);
        std::erase(state->mru, id);
    }
    windows_.erase(found);
    if (focused_.has_value() && *focused_ == id) {
        focused_.reset();
        if (OutputState* state = find_output(output_name)) {
            ensure_output_focus(*state, true);
        } else if (!outputs_.empty()) {
            ensure_output_focus(outputs_.front(), true);
        }
    }
    last_add_.geometry_changed = true;
    last_add_.focused = focused_;
    last_add_.focus_changed = true;
}

void WmCore::set_window_mapped(std::uint64_t id, bool mapped) {
    WindowState* window = nullptr;
    for (auto& [wid, w] : windows_) {
        if (wid == id) {
            window = &w;
            break;
        }
    }
    if (window == nullptr || window->mapped == mapped) {
        return;
    }
    window->mapped = mapped;
    if (!mapped && focused_.has_value() && *focused_ == id) {
        focused_.reset();
        if (OutputState* state = find_output(window->output)) {
            ensure_output_focus(*state, true);
        }
    } else if (mapped) {
        if (OutputState* state = find_output(window->output)) {
            resolve_floating_geo(*window, *state);
            ensure_output_focus(*state, false);
        }
    }
    last_add_.geometry_changed = true;
    last_add_.focused = focused_;
}

void WmCore::set_window_title(std::uint64_t id, std::string title) {
    if (WindowState* window = window_by_id(windows_, id)) {
        window->title = std::move(title);
    }
}

void WmCore::set_window_app_id(std::uint64_t id, std::string app_id) {
    if (WindowState* window = window_by_id(windows_, id)) {
        window->app_id = std::move(app_id);
    }
}

void WmCore::set_urgent(std::uint64_t id, bool urgent) {
    if (WindowState* window = window_by_id(windows_, id)) {
        window->urgent = urgent && !(focused_.has_value() && *focused_ == id);
    }
}

void WmCore::set_fullscreen(std::uint64_t id, bool fullscreen) {
    if (WindowState* window = window_by_id(windows_, id)) {
        window->fullscreen = fullscreen;
    }
}

void WmCore::set_floating(std::uint64_t id, bool floating) {
    WindowState* window = window_by_id(windows_, id);
    if (window == nullptr || window->fullscreen) {
        return;
    }
    window->floating = floating;
    if (floating && !window->has_floating_geo) {
        if (OutputState* state = find_output(window->output)) {
            window->floating_geo = window->has_last_geo ? window->last_geo
                                                        : default_floating_geo(*state, *window);
            window->has_floating_geo = true;
            clamp_to_output(window->floating_geo, *state);
        }
    }
}

void WmCore::request_activate(std::uint64_t id) {
    WindowState* window = window_by_id(windows_, id);
    if (window == nullptr) {
        return;
    }
    if (!config_.core.focus_on_activate) {
        set_urgent(id, true);
        return;
    }
    if (OutputState* state = find_output(window->output)) {
        set_viewed(*state, window->tags);
    }
    focus_window(id);
}

const WindowState* WmCore::window(std::uint64_t id) const {
    const auto found = windows_.find(id);
    return found == windows_.end() ? nullptr : &found->second;
}

std::vector<std::uint64_t> WmCore::all_window_ids() const {
    std::vector<std::uint64_t> ids;
    ids.reserve(windows_.size());
    for (const auto& [id, window] : windows_) {
        (void)window;
        ids.push_back(id);
    }
    return ids;
}

bool WmCore::is_visible(std::uint64_t id) const {
    const WindowState* window = this->window(id);
    if (window == nullptr || !window->mapped) {
        return false;
    }
    const OutputState* state = find_output(window->output);
    if (state == nullptr) {
        return false;
    }
    return (window->tags & state->viewed) != 0;
}

std::vector<std::uint64_t> WmCore::visible_windows(const std::string& output_name) const {
    std::vector<std::uint64_t> result;
    const OutputState* state = find_output(output_name);
    if (state == nullptr) {
        return result;
    }
    for (const std::uint64_t id : state->order) {
        if (is_visible(id)) {
            result.push_back(id);
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// Focus
// ---------------------------------------------------------------------------

void WmCore::touch_mru(OutputState& output, std::uint64_t id) {
    std::erase(output.mru, id);
    output.mru.push_back(id);
}

void WmCore::ensure_output_focus(OutputState& output, bool allow_focus_steal) {
    (void)allow_focus_steal;
    if (focused_.has_value() && is_visible(*focused_)) {
        // Keep existing focus if it is still valid on some output.
        if (const WindowState* window = this->window(*focused_)) {
            if (OutputState* owner = find_output(window->output)) {
                touch_mru(*owner, *focused_);
                current_output_ = owner->name;
            }
            return;
        }
    }
    // MRU first, then layout order.
    for (auto it = output.mru.rbegin(); it != output.mru.rend(); ++it) {
        if (is_visible(*it)) {
            focused_ = *it;
            current_output_ = output.name;
            if (WindowState* window = window_by_id(windows_, *it)) {
                window->urgent = false;
            }
            return;
        }
    }
    for (const std::uint64_t id : output.order) {
        if (is_visible(id)) {
            focused_ = id;
            current_output_ = output.name;
            touch_mru(output, id);
            if (WindowState* window = window_by_id(windows_, id)) {
                window->urgent = false;
            }
            return;
        }
    }
    focused_.reset();
    current_output_ = output.name;
}

void WmCore::focus_window(std::uint64_t id) {
    WindowState* window = window_by_id(windows_, id);
    if (window == nullptr || !window->mapped) {
        return;
    }
    OutputState* state = find_output(window->output);
    if (state == nullptr) {
        return;
    }
    // Focusing a window on hidden tags views its tags (activation path).
    if ((window->tags & state->viewed) == 0) {
        set_viewed(*state, window->tags);
    }
    focused_ = id;
    current_output_ = state->name;
    touch_mru(*state, id);
    window->urgent = false;
}

void WmCore::clear_focus() {
    focused_.reset();
}

void WmCore::erase_from_order(OutputState& output, std::uint64_t id) {
    std::erase(output.order, id);
}

void WmCore::after_focus_loss(OutputState& output) {
    if (!focused_.has_value() || !is_visible(*focused_)) {
        focused_.reset();
        ensure_output_focus(output, true);
    }
}

void WmCore::set_viewed(OutputState& output, std::uint32_t mask) {
    mask = clamp_tags(mask);
    if (mask == output.viewed) {
        return;
    }
    output.prev_viewed = output.viewed;
    output.viewed = mask;
    if (focused_.has_value()) {
        if (const WindowState* window = this->window(*focused_)) {
            if (window->output == output.name && !is_visible(*focused_)) {
                focused_.reset();
                ensure_output_focus(output, true);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

WmRect WmCore::default_floating_geo(const OutputState& output, const WindowState& window) const {
    int width = std::max(1, output.usable.w * 3 / 5);
    int height = std::max(1, output.usable.h * 3 / 5);
    if (window.rule_size.has_value()) {
        width = std::max(1, window.rule_size->width);
        height = std::max(1, window.rule_size->height);
    } else if (window.has_last_geo) {
        width = std::max(1, window.last_geo.w);
        height = std::max(1, window.last_geo.h);
    }
    width = std::min(width, std::max(1, output.usable.w));
    height = std::min(height, std::max(1, output.usable.h));
    WmRect geo{output.usable.x, output.usable.y, width, height};
    if (window.rule_position.has_value()) {
        const Position& position = *window.rule_position;
        if (position.kind == Position::Kind::Center) {
            geo.x = output.usable.x + std::max(0, (output.usable.w - width) / 2);
            geo.y = output.usable.y + std::max(0, (output.usable.h - height) / 2);
        } else if (position.kind == Position::Kind::Absolute) {
            geo.x = output.full.x + position.x;
            geo.y = output.full.y + position.y;
        }
    } else {
        geo.x = output.usable.x + std::max(0, (output.usable.w - width) / 2);
        geo.y = output.usable.y + std::max(0, (output.usable.h - height) / 2);
    }
    return geo;
}

void WmCore::clamp_to_output(WmRect& geo, const OutputState& output) const {
    if (output.full.empty()) {
        return;
    }
    geo.w = clamp_int(geo.w, 1, std::max(1, output.full.w));
    geo.h = clamp_int(geo.h, 1, std::max(1, output.full.h));
    geo.x = clamp_int(geo.x, output.full.x, output.full.right() - 1);
    geo.y = clamp_int(geo.y, output.full.y, output.full.bottom() - 1);
    // A stale geometry from another output may still overflow the right
    // or bottom edge after the position clamp; shrink to fit.
    geo.w = std::min(geo.w, std::max(1, output.full.right() - geo.x));
    geo.h = std::min(geo.h, std::max(1, output.full.bottom() - geo.y));
}

void WmCore::resolve_floating_geo(WindowState& window, OutputState& output) {
    if (!window.has_floating_geo) {
        window.floating_geo = default_floating_geo(output, window);
        window.has_floating_geo = true;
    }
    clamp_to_output(window.floating_geo, output);
}

bool WmCore::effective_floating(std::uint64_t id) const {
    const WindowState* window = this->window(id);
    if (window == nullptr) {
        return false;
    }
    if (window->fullscreen) {
        return false;
    }
    return window->floating;
}

int WmCore::effective_border_width(std::uint64_t id) const {
    const WindowState* window = this->window(id);
    if (window == nullptr) {
        return 0;
    }
    if (window->fullscreen) {
        return 0;
    }
    if (config_.appearance.smart_borders) {
        const OutputState* state = find_output(window->output);
        if (state != nullptr && visible_windows(state->name).size() == 1) {
            return 0;
        }
    }
    if (window->border_width.has_value()) {
        return std::max(0, *window->border_width);
    }
    return std::max(0, config_.appearance.border_width);
}

std::map<std::uint64_t, WmRect> WmCore::arrange(const std::string& output_name) {
    std::map<std::uint64_t, WmRect> result;
    OutputState* state = find_output(output_name);
    if (state == nullptr) {
        return result;
    }
    const std::vector<std::uint64_t> visible = visible_windows(output_name);

    std::vector<std::uint64_t> tiled;
    for (const std::uint64_t id : visible) {
        const WindowState* window = this->window(id);
        if (window == nullptr) {
            continue;
        }
        if (window->fullscreen) {
            result[id] = state->full;
        } else if (effective_floating(id)) {
            WindowState* mutable_window = window_by_id(windows_, id);
            resolve_floating_geo(*mutable_window, *state);
            result[id] = mutable_window->floating_geo;
        } else {
            tiled.push_back(id);
        }
    }
    if (!tiled.empty()) {
        layout::Params params;
        const TagState& tag = active_tag_state(*state);
        params.mfact = tag.mfact;
        params.nmaster = tag.nmaster;
        params.gaps_inner = config_.layout.gaps_inner;
        params.gaps_outer = config_.layout.gaps_outer;
        params.gaps_enabled = tag.gaps_enabled;
        params.smart_gaps = config_.layout.smart_gaps;
        const auto rects = layout::arrange(tiled, state->usable, params);
        for (const auto& [id, rect] : rects) {
            result[id] = rect;
        }
    }
    for (const auto& [id, rect] : result) {
        if (WindowState* window = window_by_id(windows_, id)) {
            window->last_geo = rect;
            window->has_last_geo = true;
        }
    }
    return result;
}

std::map<std::uint64_t, WmRect> WmCore::arrange_all() {
    std::map<std::uint64_t, WmRect> all;
    for (const OutputState& state : outputs_) {
        const auto rects = arrange(state.name);
        all.insert(rects.begin(), rects.end());
    }
    return all;
}

void WmCore::move_floating(std::uint64_t id, int dx, int dy) {
    WindowState* window = window_by_id(windows_, id);
    OutputState* state = window != nullptr ? find_output(window->output) : nullptr;
    if (window == nullptr || state == nullptr || window->fullscreen) {
        return;
    }
    if (!window->floating) {
        // Dragging a tiled window makes it floating at its current rect.
        window->floating = true;
        window->floating_geo = window->has_last_geo ? window->last_geo
                                                    : default_floating_geo(*state, *window);
        window->has_floating_geo = true;
    }
    resolve_floating_geo(*window, *state);
    window->floating_geo.x += dx;
    window->floating_geo.y += dy;
    clamp_to_output(window->floating_geo, *state);
    window->last_geo = window->floating_geo;
    window->has_last_geo = true;
}

void WmCore::resize_floating(std::uint64_t id, int dx, int dy) {
    WindowState* window = window_by_id(windows_, id);
    OutputState* state = window != nullptr ? find_output(window->output) : nullptr;
    if (window == nullptr || state == nullptr || window->fullscreen) {
        return;
    }
    if (!window->floating) {
        window->floating = true;
        window->floating_geo = window->has_last_geo ? window->last_geo
                                                    : default_floating_geo(*state, *window);
        window->has_floating_geo = true;
    }
    resolve_floating_geo(*window, *state);
    window->floating_geo.w = std::max(16, window->floating_geo.w + dx);
    window->floating_geo.h = std::max(16, window->floating_geo.h + dy);
    clamp_to_output(window->floating_geo, *state);
    window->last_geo = window->floating_geo;
    window->has_last_geo = true;
}

void WmCore::set_floating_geo(std::uint64_t id, const WmRect& geo) {
    WindowState* window = window_by_id(windows_, id);
    if (window == nullptr) {
        return;
    }
    window->floating_geo = geo;
    window->has_floating_geo = true;
    window->last_geo = geo;
    window->has_last_geo = true;
    if (OutputState* state = find_output(window->output)) {
        clamp_to_output(window->floating_geo, *state);
    }
}

// ---------------------------------------------------------------------------
// Directional helpers
// ---------------------------------------------------------------------------

namespace {

// Score a candidate centre `c` relative to `from` for `direction`.
// Lower is better; returns a huge value when not in that direction.
double direction_score(double fx, double fy, double cx, double cy, Direction direction,
                       double* primary_out) {
    const double dx = cx - fx;
    const double dy = cy - fy;
    double primary = 0.0;
    double secondary = 0.0;
    switch (direction) {
        case Direction::Left:
            if (dx >= -1.0) {
                return 1e18;
            }
            primary = -dx;
            secondary = std::abs(dy);
            break;
        case Direction::Right:
            if (dx <= 1.0) {
                return 1e18;
            }
            primary = dx;
            secondary = std::abs(dy);
            break;
        case Direction::Up:
            if (dy >= -1.0) {
                return 1e18;
            }
            primary = -dy;
            secondary = std::abs(dx);
            break;
        case Direction::Down:
            if (dy <= 1.0) {
                return 1e18;
            }
            primary = dy;
            secondary = std::abs(dx);
            break;
    }
    if (primary_out != nullptr) {
        *primary_out = primary;
    }
    // Primary distance dominates; perpendicular offset breaks ties.
    return primary * 100000.0 + secondary;
}

}  // namespace

std::optional<std::uint64_t> WmCore::directional_target(std::uint64_t from_id,
                                                        Direction direction) const {
    const WindowState* from = window(from_id);
    if (from == nullptr || !from->has_last_geo) {
        return std::nullopt;
    }
    const double fx = from->last_geo.x + from->last_geo.w / 2.0;
    const double fy = from->last_geo.y + from->last_geo.h / 2.0;
    std::optional<std::uint64_t> best;
    double best_score = 1e18;
    for (const OutputState& state : outputs_) {
        for (const std::uint64_t id : state.order) {
            if (id == from_id || !is_visible(id)) {
                continue;
            }
            const WindowState* candidate = window(id);
            if (candidate == nullptr || !candidate->has_last_geo) {
                continue;
            }
            const double cx = candidate->last_geo.x + candidate->last_geo.w / 2.0;
            const double cy = candidate->last_geo.y + candidate->last_geo.h / 2.0;
            const double score = direction_score(fx, fy, cx, cy, direction, nullptr);
            if (score < best_score) {
                best_score = score;
                best = id;
            }
        }
    }
    return best;
}

std::optional<std::string> WmCore::directional_output(const std::string& from_name,
                                                      Direction direction) const {
    const OutputState* from = find_output(from_name);
    if (from == nullptr || outputs_.size() < 2) {
        return std::nullopt;
    }
    const double fx = from->full.x + from->full.w / 2.0;
    const double fy = from->full.y + from->full.h / 2.0;
    std::optional<std::string> best;
    double best_score = 1e18;
    for (const OutputState& state : outputs_) {
        if (state.name == from_name) {
            continue;
        }
        const double cx = state.full.x + state.full.w / 2.0;
        const double cy = state.full.y + state.full.h / 2.0;
        const double score = direction_score(fx, fy, cx, cy, direction, nullptr);
        if (score < best_score) {
            best_score = score;
            best = state.name;
        }
    }
    return best;
}

// ---------------------------------------------------------------------------
// Actions
// ---------------------------------------------------------------------------

ActionResult WmCore::apply(const Action& action) {
    ActionResult result;
    result.focused = focused_;
    OutputState* state = current_output();

    const auto finish = [&]() {
        result.focused = focused_;
        if (focused_.has_value()) {
            if (const WindowState* window = this->window(*focused_)) {
                if (window->has_last_geo && config_.core.warp_cursor) {
                    result.warp_to = WmRect{window->last_geo.x + window->last_geo.w / 2,
                                            window->last_geo.y + window->last_geo.h / 2, 0, 0};
                }
            }
        }
        return result;
    };

    switch (action.kind) {
        case ActionKind::Spawn:
            result.spawns.push_back(action.command);
            return finish();
        case ActionKind::Quit:
            result.quit = true;
            return finish();
        case ActionKind::Reload:
            result.reload = true;
            return finish();
        case ActionKind::Close: {
            if (focused_.has_value() && is_visible(*focused_)) {
                result.close_ids.push_back(*focused_);
            }
            return finish();
        }
        case ActionKind::ToggleFloating: {
            if (!focused_.has_value() || state == nullptr) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr || window->fullscreen) {
                return finish();
            }
            window->floating = !window->floating;
            if (window->floating) {
                window->floating_geo =
                    window->has_last_geo ? window->last_geo
                                         : default_floating_geo(*state, *window);
                window->has_floating_geo = true;
                clamp_to_output(window->floating_geo, *state);
            }
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::ToggleFullscreen: {
            if (!focused_.has_value()) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr) {
                return finish();
            }
            window->fullscreen = !window->fullscreen;
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::Zoom: {
            if (!focused_.has_value() || state == nullptr) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr || window->floating || window->fullscreen) {
                return finish();
            }
            const auto position =
                std::find(state->order.begin(), state->order.end(), *focused_);
            if (position == state->order.end()) {
                return finish();
            }
            if (position == state->order.begin()) {
                // Focused is master: promote the second window instead.
                if (state->order.size() > 1) {
                    const std::uint64_t second = state->order[1];
                    state->order.erase(state->order.begin() + 1);
                    state->order.insert(state->order.begin(), second);
                    focus_window(second);
                    result.focus_changed = true;
                }
            } else {
                const std::uint64_t id = *focused_;
                state->order.erase(position);
                state->order.insert(state->order.begin(), id);
            }
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::FocusStack: {
            if (state == nullptr) {
                return finish();
            }
            // Refresh geometry so directional logic below is current.
            arrange(state->name);
            const std::vector<std::uint64_t> visible = visible_windows(state->name);
            if (visible.empty()) {
                return finish();
            }
            std::size_t index = 0;
            if (focused_.has_value()) {
                const auto found = std::find(visible.begin(), visible.end(), *focused_);
                if (found != visible.end()) {
                    index = static_cast<std::size_t>(found - visible.begin());
                }
            }
            const std::size_t count = visible.size();
            const std::size_t next =
                action.step == Step::Next ? (index + 1) % count : (index + count - 1) % count;
            focus_window(visible[next]);
            result.focus_changed = true;
            result.focused = focused_;
            return finish();
        }
        case ActionKind::FocusDirection: {
            if (!focused_.has_value() || state == nullptr) {
                return finish();
            }
            arrange_all();
            if (const auto target = directional_target(*focused_, action.direction)) {
                focus_window(*target);
                result.focus_changed = true;
            }
            result.focused = focused_;
            return finish();
        }
        case ActionKind::Swap: {
            if (!focused_.has_value() || state == nullptr) {
                return finish();
            }
            arrange_all();
            const auto target = directional_target(*focused_, action.direction);
            if (!target.has_value()) {
                return finish();
            }
            WindowState* mine = window_by_id(windows_, *focused_);
            WindowState* theirs = window_by_id(windows_, *target);
            if (mine == nullptr || theirs == nullptr) {
                return finish();
            }
            OutputState* their_state = find_output(theirs->output);
            if (their_state == nullptr) {
                return finish();
            }
            // Swap order slots (moving across outputs when needed).
            const std::uint64_t my_id = *focused_;
            const std::uint64_t their_id = *target;
            if (mine->output == theirs->output) {
                auto a = std::find(state->order.begin(), state->order.end(), my_id);
                auto b = std::find(state->order.begin(), state->order.end(), their_id);
                if (a != state->order.end() && b != state->order.end()) {
                    std::iter_swap(a, b);
                }
            } else {
                erase_from_order(*state, my_id);
                erase_from_order(*their_state, their_id);
                state->order.push_back(their_id);
                their_state->order.push_back(my_id);
                std::swap(mine->output, theirs->output);
                std::erase(state->mru, my_id);
                std::erase(their_state->mru, their_id);
                touch_mru(*their_state, my_id);
                current_output_ = their_state->name;
                // Floating geometry stays meaningful on the new output by
                // re-resolving defaults on next arrange.
                mine->has_floating_geo = false;
                theirs->has_floating_geo = false;
                if ((mine->tags & their_state->viewed) == 0) {
                    their_state->viewed = clamp_tags(their_state->viewed | mine->tags);
                }
                if ((theirs->tags & state->viewed) == 0) {
                    state->viewed = clamp_tags(state->viewed | theirs->tags);
                }
            }
            if (mine->output == theirs->output && mine->floating && theirs->floating) {
                std::swap(mine->floating_geo, theirs->floating_geo);
            }
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::Center: {
            if (!focused_.has_value() || state == nullptr) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr || window->fullscreen) {
                return finish();
            }
            if (!window->floating) {
                window->floating = true;
                window->floating_geo =
                    window->has_last_geo ? window->last_geo
                                         : default_floating_geo(*state, *window);
                window->has_floating_geo = true;
            }
            resolve_floating_geo(*window, *state);
            const int width = std::min(window->floating_geo.w, std::max(1, state->usable.w));
            const int height = std::min(window->floating_geo.h, std::max(1, state->usable.h));
            window->floating_geo.w = width;
            window->floating_geo.h = height;
            window->floating_geo.x =
                state->usable.x + std::max(0, (state->usable.w - width) / 2);
            window->floating_geo.y =
                state->usable.y + std::max(0, (state->usable.h - height) / 2);
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::MoveMouse:
        case ActionKind::ResizeMouse:
            // Handled by the compositor's pointer grabs; nothing to do here.
            return finish();
        case ActionKind::Tag: {
            if (!focused_.has_value()) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr) {
                return finish();
            }
            window->tags = clamp_tags(action.tag.mask);
            result.geometry_changed = true;
            if (OutputState* owner = find_output(window->output)) {
                after_focus_loss(*owner);
                result.focus_changed = true;
            }
            result.focused = focused_;
            return finish();
        }
        case ActionKind::ToggleTag: {
            if (!focused_.has_value()) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr) {
                return finish();
            }
            const std::uint32_t updated = clamp_tags(window->tags ^ action.tag.mask);
            // clamp_tags maps 0 -> tag 1; toggling off the last tag must be
            // a no-op instead (a window always keeps at least one tag).
            if ((window->tags ^ action.tag.mask) == 0) {
                return finish();
            }
            window->tags = updated;
            result.geometry_changed = true;
            if (OutputState* owner = find_output(window->output)) {
                after_focus_loss(*owner);
                result.focus_changed = true;
            }
            result.focused = focused_;
            return finish();
        }
        case ActionKind::View: {
            if (state == nullptr) {
                return finish();
            }
            if (action.tag.kind == TagRef::Kind::Next ||
                action.tag.kind == TagRef::Kind::Prev) {
                const int count = std::max(1, static_cast<int>(config_.core.tags.size()));
                const int base = lowest_set_bit(state->viewed);
                const int index =
                    action.tag.kind == TagRef::Kind::Next ? (base + 1) % count
                                                          : (base + count - 1) % count;
                set_viewed(*state, 1u << static_cast<unsigned>(index));
            } else {
                set_viewed(*state, action.tag.mask);
            }
            result.geometry_changed = true;
            result.focus_changed = true;
            result.focused = focused_;
            return finish();
        }
        case ActionKind::ToggleView: {
            if (state == nullptr) {
                return finish();
            }
            const std::uint32_t updated = state->viewed ^ action.tag.mask;
            if (updated == 0) {
                return finish();
            }
            set_viewed(*state, updated);
            result.geometry_changed = true;
            result.focus_changed = true;
            result.focused = focused_;
            return finish();
        }
        case ActionKind::FocusOutput: {
            if (state == nullptr || outputs_.size() < 2) {
                return finish();
            }
            std::optional<std::string> target_name;
            if (action.use_direction) {
                target_name = directional_output(state->name, action.direction);
            } else {
                std::size_t index = 0;
                for (std::size_t i = 0; i < outputs_.size(); ++i) {
                    if (outputs_[i].name == state->name) {
                        index = i;
                        break;
                    }
                }
                const std::size_t count = outputs_.size();
                const std::size_t next =
                    action.step == Step::Next ? (index + 1) % count : (index + count - 1) % count;
                target_name = outputs_[next].name;
            }
            if (!target_name.has_value()) {
                return finish();
            }
            OutputState* target_state = find_output(*target_name);
            if (target_state == nullptr) {
                return finish();
            }
            focused_.reset();
            ensure_output_focus(*target_state, true);
            result.focus_changed = true;
            result.focused = focused_;
            return finish();
        }
        case ActionKind::MoveOutput: {
            if (!focused_.has_value() || state == nullptr || outputs_.size() < 2) {
                return finish();
            }
            WindowState* window = window_by_id(windows_, *focused_);
            if (window == nullptr) {
                return finish();
            }
            std::optional<std::string> target_name;
            if (action.use_direction) {
                target_name = directional_output(state->name, action.direction);
            } else {
                std::size_t index = 0;
                for (std::size_t i = 0; i < outputs_.size(); ++i) {
                    if (outputs_[i].name == state->name) {
                        index = i;
                        break;
                    }
                }
                const std::size_t count = outputs_.size();
                const std::size_t next =
                    action.step == Step::Next ? (index + 1) % count : (index + count - 1) % count;
                target_name = outputs_[next].name;
            }
            if (!target_name.has_value() || *target_name == state->name) {
                return finish();
            }
            OutputState* target_state = find_output(*target_name);
            if (target_state == nullptr) {
                return finish();
            }
            const std::uint64_t id = *focused_;
            erase_from_order(*state, id);
            std::erase(state->mru, id);
            window->output = *target_name;
            if (config_.core.new_is_master && !window->floating && !window->fullscreen) {
                target_state->order.insert(target_state->order.begin(), id);
            } else {
                target_state->order.push_back(id);
            }
            // Saved floating geometry is in the old output's coordinates.
            window->has_floating_geo = false;
            // Keep the moved window visible (and therefore focusable) on
            // the destination output.
            if ((window->tags & target_state->viewed) == 0) {
                target_state->viewed = clamp_tags(target_state->viewed | window->tags);
            }
            current_output_ = target_state->name;
            touch_mru(*target_state, id);
            focused_ = id;
            window->urgent = false;
            result.geometry_changed = true;
            result.focus_changed = true;
            result.focused = focused_;
            return finish();
        }
        case ActionKind::SetLayout:
            // Tiling-only: there is exactly one layout (Tile).
            return finish();
        case ActionKind::CycleLayout:
            return finish();
        case ActionKind::SetMFact: {
            if (state == nullptr) {
                return finish();
            }
            TagState& tag = active_tag_state(*state);
            tag.mfact = clamp_mfact_value(action.relative ? tag.mfact + action.amount
                                                          : action.amount);
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::SetNMaster: {
            if (state == nullptr) {
                return finish();
            }
            const int delta = static_cast<int>(std::lround(action.amount));
            TagState& tag = active_tag_state(*state);
            tag.nmaster = clamp_int(action.relative ? tag.nmaster + delta : delta, 0, 32);
            result.geometry_changed = true;
            return finish();
        }
        case ActionKind::ToggleGaps: {
            if (state == nullptr) {
                return finish();
            }
            TagState& tag = active_tag_state(*state);
            tag.gaps_enabled = !tag.gaps_enabled;
            result.geometry_changed = true;
            return finish();
        }
    }
    return finish();
}

void WmCore::reload_config(Config config) {
    config_ = std::move(config);
    for (OutputState& state : outputs_) {
        state.viewed = clamp_tags(state.viewed);
        state.prev_viewed = clamp_tags(state.prev_viewed);
        const std::size_t wanted = std::max<std::size_t>(1, config_.core.tags.size());
        state.tag_states.resize(wanted, default_tag_state());
    }
    for (auto& [id, window] : windows_) {
        (void)id;
        window.tags = clamp_tags(window.tags);
    }
    if (focused_.has_value() && !is_visible(*focused_)) {
        focused_.reset();
        if (!outputs_.empty()) {
            ensure_output_focus(*current_output(), true);
        }
    }
}

std::string WmCore::dump() const {
    // IPC dump format v2 (expr breaking change): first line is the format
    // version, `viewed` is a comma-separated list of 1-based tag indices,
    // and per-tag layout state is reported on `tagstate` lines.
    std::ostringstream out;
    out << "format=2\n";
    out << "current_output " << (current_output_name().empty() ? "-" : current_output_name())
        << "\n";
    out << "focused " << (focused_.has_value() ? std::to_string(*focused_) : std::string("-"))
        << "\n";
    for (const OutputState& state : outputs_) {
        const TagState* active =
            state.tag_states.empty()
                ? nullptr
                : &state.tag_states[static_cast<std::size_t>(std::min(
                      lowest_set_bit(state.viewed),
                      static_cast<int>(state.tag_states.size()) - 1))];
        out << "output " << state.name << " full=" << state.full.x << ',' << state.full.y << ','
            << state.full.w << 'x' << state.full.h << " usable=" << state.usable.x << ','
            << state.usable.y << ',' << state.usable.w << 'x' << state.usable.h << " viewed=";
        bool first = true;
        for (int i = 0; i < 32; ++i) {
            if ((state.viewed & (1u << static_cast<unsigned>(i))) != 0) {
                if (!first) {
                    out << ',';
                }
                out << (i + 1);
                first = false;
            }
        }
        out << " layout=" << layout_name(Layout::Tile)
            << " mfact=" << (active != nullptr ? active->mfact : 0.55)
            << " nmaster=" << (active != nullptr ? active->nmaster : 1)
            << " gaps=" << (active != nullptr && active->gaps_enabled ? 1 : 0) << "\n";
        for (std::size_t i = 0; i < state.tag_states.size(); ++i) {
            const TagState& tag = state.tag_states[i];
            out << "tagstate " << state.name << " tag=" << (i + 1) << " mfact=" << tag.mfact
                << " nmaster=" << tag.nmaster << " gaps=" << (tag.gaps_enabled ? 1 : 0) << "\n";
        }
    }
    for (const auto& [id, window] : windows_) {
        out << "window id=" << id << " app_id=" << window.app_id << " title=" << window.title
            << " tags=0x" << std::hex << window.tags << std::dec
            << " output=" << (window.output.empty() ? "-" : window.output)
            << " floating=" << (window.floating ? 1 : 0)
            << " fullscreen=" << (window.fullscreen ? 1 : 0)
            << " urgent=" << (window.urgent ? 1 : 0)
            << " visible=" << (is_visible(id) ? 1 : 0);
        if (window.has_last_geo) {
            out << " geo=" << window.last_geo.x << ',' << window.last_geo.y << ','
                << window.last_geo.w << 'x' << window.last_geo.h;
        }
        out << "\n";
    }
    return out.str();
}

}  // namespace dayo
