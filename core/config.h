// core/config.h - dayo configuration model and parser interface.
//
// The config file is a small, line-based format:
//
//   [section]
//   key = value
//
// This header contains only plain data. The parser lives in config.cpp and
// has no dependency on wlroots, xkbcommon, or any other library.

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dayo {

// ---------------------------------------------------------------------------
// Small value types
// ---------------------------------------------------------------------------

struct Color {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;

    friend bool operator==(const Color&, const Color&) = default;
};

struct Size {
    int width = 0;
    int height = 0;

    friend bool operator==(const Size&, const Size&) = default;
};

struct Position {
    enum class Kind {
        Auto,      // "auto": let the compositor place it
        Center,    // "center": centred on the output
        Absolute,  // "X,Y": explicit output-relative coordinates
    };

    Kind kind = Kind::Auto;
    int x = 0;
    int y = 0;

    friend bool operator==(const Position&, const Position&) = default;
};

// Layouts understood by the layout engine. Dayo is tiling-only: the sole
// layout is Tile (master/stack).
enum class Layout {
    Tile,  // master/stack
};

// All layouts (just Tile), kept for iteration over layout names.
inline constexpr Layout kAllLayouts[] = {Layout::Tile};

// Stable string name for a layout (inverse of parsing "tile").
std::string layout_name(Layout layout);

enum class OutputTransform {
    Normal,
    Rotate90,
    Rotate180,
    Rotate270,
    Flipped,
    Flipped90,
    Flipped180,
    Flipped270,
};

enum class AccelProfile {
    Adaptive,
    Flat,
};

enum class ClickMethod {
    ButtonAreas,
    ClickFinger,
    None,
};

enum class ScrollMethod {
    TwoFinger,
    Edge,
    Button,
    None,
};

// ---------------------------------------------------------------------------
// Key bindings
// ---------------------------------------------------------------------------

// Modifier bits. These intentionally do not match any library's constants so
// that the parser stays independent; the compositor translates them.
inline constexpr std::uint32_t ModShift = 1u << 0;
inline constexpr std::uint32_t ModCtrl = 1u << 1;
inline constexpr std::uint32_t ModAlt = 1u << 2;
inline constexpr std::uint32_t ModSuper = 1u << 3;

enum class ChordType {
    Key,
    MouseButton,
    Wheel,
};

enum class MouseButton {
    Left,
    Right,
    Middle,
    Back,
    Forward,
};

enum class WheelDirection {
    Up,
    Down,
    Left,
    Right,
};

// A chord is either a keyboard key (stored as an xkbcommon keysym name) or a
// mouse button / wheel direction. The parser does not resolve keysyms.
struct KeyChord {
    ChordType type = ChordType::Key;
    std::uint32_t modifiers = 0;
    std::string key;  // only for ChordType::Key
    MouseButton button = MouseButton::Left;
    WheelDirection wheel = WheelDirection::Up;
};

enum class Direction {
    Left,
    Right,
    Up,
    Down,
};

enum class Step {
    Next,
    Prev,
};

struct TagRef {
    enum class Kind {
        Mask,  // an explicit tag, stored as a bitmask
        Next,
        Prev,
    };

    Kind kind = Kind::Mask;
    std::uint32_t mask = 0;
};

enum class ActionKind {
    Spawn,
    Close,
    ToggleFloating,
    ToggleFullscreen,
    Zoom,
    FocusStack,
    FocusDirection,
    Swap,
    Center,
    MoveMouse,
    ResizeMouse,
    Tag,
    ToggleTag,
    View,
    ToggleView,
    FocusOutput,
    MoveOutput,
    SetLayout,
    CycleLayout,
    SetMFact,
    SetNMaster,
    ToggleGaps,
    Reload,
    Quit,
};

// One configured action. Only the fields relevant to `kind` are meaningful.
struct Action {
    ActionKind kind = ActionKind::Close;

    std::string command;                                    // Spawn
    Direction direction = Direction::Left;                  // FocusDirection/Swap/FocusOutput/MoveOutput
    Layout layout = Layout::Tile;                           // SetLayout
    Step step = Step::Next;                                 // FocusStack/CycleLayout
    TagRef tag;                                             // Tag/ToggleTag/View/ToggleView
    double amount = 0.0;                                    // SetMFact/SetNMaster
    bool relative = false;                                  // SetMFact/SetNMaster
    // FocusOutput/MoveOutput: true when `direction` (not `step`) was given.
    bool use_direction = false;
};

struct Binding {
    KeyChord chord;
    Action action;
    int line = 0;
};

// ---------------------------------------------------------------------------
// Outputs
// ---------------------------------------------------------------------------

struct OutputMode {
    int width = 0;
    int height = 0;
    int refresh_mhz = 0;  // 0 means "preferred refresh rate"

    friend bool operator==(const OutputMode&, const OutputMode&) = default;
};

struct OutputConfig {
    std::optional<bool> enabled;
    std::optional<OutputMode> mode;
    std::optional<Position> position;
    std::optional<double> scale;
    std::optional<OutputTransform> transform;
    std::optional<bool> adaptive_sync;
};

// ---------------------------------------------------------------------------
// Window rules
// ---------------------------------------------------------------------------

// Each field is optional: a rule only overrides what it mentions. Matching
// fields are ANDed; all matching rules are applied in file order.
struct WindowRule {
    int line = 0;
    std::string label;

    // Match conditions.
    std::optional<std::string> app_id;  // regex
    std::optional<std::string> title;   // regex
    std::optional<bool> xwayland;
    std::optional<bool> dialog;

    // Applied properties.
    std::optional<std::uint32_t> tags;
    std::optional<std::string> output;
    std::optional<bool> floating;
    std::optional<bool> fullscreen;
    std::optional<bool> focus;
    std::optional<int> border_width;
    std::optional<Size> size;
    std::optional<Position> position;
};

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

struct CoreSettings {
    std::vector<std::string> tags{"1", "2", "3", "4", "5", "6", "7", "8", "9"};
    bool xwayland = true;
    std::string cursor_theme;  // empty means "inherit from the environment"
    int cursor_size = 24;

    bool focus_follows_mouse = true;
    bool focus_on_click = true;
    bool focus_on_activate = false;
    bool raise_on_focus = true;
    bool new_is_master = true;
    bool warp_cursor = false;
};

struct AppearanceSettings {
    int border_width = 2;
    bool smart_borders = false;
    Color color_focus{0x4c, 0x78, 0x99, 0xff};
    Color color_unfocus{0x33, 0x33, 0x33, 0xff};
    Color color_urgent{0x90, 0x00, 0x00, 0xff};
    Color background{0x00, 0x00, 0x00, 0xff};
};

struct LayoutSettings {
    Layout default_layout = Layout::Tile;
    double mfact = 0.55;
    int nmaster = 1;
    int gaps_inner = 4;
    int gaps_outer = 8;
    bool smart_gaps = false;
};

struct InputSettings {
    std::string keyboard_layout = "us";
    std::string keyboard_variant;
    std::string keyboard_model;
    std::string keyboard_options;

    int repeat_rate = 25;
    int repeat_delay = 600;

    double pointer_accel = 0.0;
    AccelProfile accel_profile = AccelProfile::Adaptive;
    bool natural_scroll = false;
    bool tap_to_click = false;
    bool tap_and_drag = true;
    bool drag_lock = false;
    bool left_handed = false;
    bool middle_emulation = false;
    bool disable_while_typing = true;
    ClickMethod click_method = ClickMethod::ButtonAreas;
    ScrollMethod scroll_method = ScrollMethod::TwoFinger;
    double scroll_factor = 1.0;
};

struct Config {
    std::map<std::string, std::string> variables;

    CoreSettings core;
    AppearanceSettings appearance;
    LayoutSettings layout;
    InputSettings input;

    // Key is the wl_output name ("eDP-1") or "*" for defaults.
    std::map<std::string, OutputConfig> outputs;

    std::vector<Binding> bindings;
    std::vector<WindowRule> rules;
    std::vector<std::string> exec_once;
};

// ---------------------------------------------------------------------------
// Parsing
// ---------------------------------------------------------------------------

struct Diagnostic {
    int line = 0;
    std::string message;
};

struct ParseResult {
    Config config;
    std::string filename;
    std::vector<Diagnostic> errors;

    [[nodiscard]] bool ok() const { return errors.empty(); }
    [[nodiscard]] std::string error_report() const;
};

// Parse config text. `filename` is only used in diagnostics.
ParseResult parse_config(std::string_view text, std::string filename = "<config>");

// Read and parse a config file. A missing file produces one diagnostic.
ParseResult load_config(const std::string& path);

// Parse a single action text (the right-hand side of a binding, e.g.
// "focusstack next" or "spawn foot") against a tag list. Used by the
// compositor's IPC server (dayoctl) so IPC commands share the exact same
// validation as config bindings. Returns false and fills `error` on failure.
bool parse_action_text(std::string_view text, const std::vector<std::string>& tags,
                       Action& action, std::string& error);

}  // namespace dayo
