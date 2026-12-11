// tests/config_tests.cpp - dependency-free tests for the dayo.conf parser.

#include "core/config.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace dayo;

struct TestCase {
    std::string_view name;
    void (*function)();
};

std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registration {
    Registration(std::string_view name, void (*function)()) {
        registry().push_back(TestCase{name, function});
    }
};

#define TEST(name)                                       \
    void name();                                         \
    [[maybe_unused]] static const Registration name##_registration{#name, name}; \
    void name()

int g_failures = 0;
int g_checks = 0;
std::string_view g_current_test;

void check_failed(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::cerr << "FAIL [" << g_current_test << "] " << file << ':' << line << ": " << message
              << '\n';
}

#define CHECK(...)                                                                   \
    do {                                                                             \
        ++g_checks;                                                                  \
        if (!(__VA_ARGS__)) {                                                        \
            check_failed(__FILE__, __LINE__, "CHECK(" #__VA_ARGS__ ") failed");      \
        }                                                                            \
    } while (false)

template <typename A, typename B>
bool equal_checked(const A& actual, const B& expected) {
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B>) {
        return std::cmp_equal(actual, expected);
    } else {
        return actual == expected;
    }
}

#define CHECK_EQ(actual, expected)                                                   \
    do {                                                                             \
        ++g_checks;                                                                  \
        const auto& check_actual = (actual);                                         \
        const auto& check_expected = (expected);                                     \
        if (!equal_checked(check_actual, check_expected)) {                          \
            std::ostringstream check_message;                                        \
            check_message << "CHECK_EQ(" #actual ", " #expected ") failed: actual="  \
                          << check_actual << " expected=" << check_expected;          \
            check_failed(__FILE__, __LINE__, check_message.str());                   \
        }                                                                            \
    } while (false)

bool contains(std::string_view haystack, std::string_view needle) {
    return haystack.find(needle) != std::string_view::npos;
}

ParseResult parse(std::string_view text) {
    return parse_config(text, "dayo.conf");
}

void print_errors(const ParseResult& result) {
    for (const Diagnostic& error : result.errors) {
        std::cerr << "  " << result.filename << ':' << error.line << ": " << error.message
                  << '\n';
    }
}

Config parse_ok(std::string_view text) {
    ParseResult result = parse(text);
    if (!result.ok()) {
        print_errors(result);
        CHECK(false);
        return {};
    }
    return std::move(result.config);
}

void expect_error(std::string_view text, std::string_view needle) {
    ParseResult result = parse(text);
    CHECK(!result.ok());
    if (result.ok()) {
        std::cerr << "  expected an error containing: " << needle << '\n';
        return;
    }
    const bool found = std::any_of(result.errors.begin(), result.errors.end(),
                                   [&](const Diagnostic& error) {
                                       return contains(error.message, needle);
                                   });
    if (!found) {
        std::cerr << "  expected an error containing: " << needle << '\n';
        print_errors(result);
        CHECK(false);
    }
}

// ---------------------------------------------------------------------------
// Defaults and basic structure
// ---------------------------------------------------------------------------

TEST(empty_config_uses_defaults) {
    const Config config = parse_ok("");

    CHECK_EQ(config.core.tags.size(), 9);
    CHECK(config.core.tags.front() == "1");
    CHECK(config.core.tags.back() == "9");
    CHECK(config.core.xwayland);
    CHECK_EQ(config.core.cursor_size, 24);
    CHECK(config.core.focus_follows_mouse);
    CHECK(config.core.focus_on_click);
    CHECK(!config.core.focus_on_activate);
    CHECK(config.core.raise_on_focus);
    CHECK(config.core.new_is_master);
    CHECK(!config.core.warp_cursor);

    CHECK_EQ(config.appearance.border_width, 2);
    CHECK(!config.appearance.smart_borders);
    CHECK(config.appearance.background == Color{0x00, 0x00, 0x00, 0xff});

    CHECK(config.layout.default_layout == Layout::Tile);
    CHECK_EQ(config.layout.mfact, 0.55);
    CHECK_EQ(config.layout.nmaster, 1);
    CHECK_EQ(config.layout.gaps_inner, 4);
    CHECK_EQ(config.layout.gaps_outer, 8);
    CHECK(!config.layout.smart_gaps);

    CHECK(config.input.keyboard_layout == "us");
    CHECK_EQ(config.input.repeat_rate, 25);
    CHECK_EQ(config.input.repeat_delay, 600);
    CHECK(config.input.accel_profile == AccelProfile::Adaptive);
    CHECK(config.input.click_method == ClickMethod::ButtonAreas);
    CHECK(config.input.scroll_method == ScrollMethod::TwoFinger);

    CHECK(config.outputs.empty());
    CHECK(config.bindings.empty());
    CHECK(config.rules.empty());
    CHECK(config.exec_once.empty());
    CHECK(config.variables.contains("mod"));
    CHECK(config.variables.at("mod") == "Super");
}

TEST(comments_and_whitespace) {
    const Config config = parse_ok(R"(
# leading comment
   # indented comment

[core]
  xwayland = false
)");
    CHECK(!config.core.xwayland);
}

// ---------------------------------------------------------------------------
// Core settings
// ---------------------------------------------------------------------------

TEST(core_settings) {
    const Config config = parse_ok(R"(
[core]
tags = web code chat
xwayland = false
cursor_theme = Adwaita
cursor_size = 32
focus_follows_mouse = off
focus_on_click = no
focus_on_activate = yes
raise_on_focus = 0
new_is_master = 1
warp_cursor = on
)");

    CHECK_EQ(config.core.tags.size(), 3);
    CHECK(config.core.tags[0] == "web");
    CHECK(config.core.tags[1] == "code");
    CHECK(config.core.tags[2] == "chat");
    CHECK(!config.core.xwayland);
    CHECK(config.core.cursor_theme == "Adwaita");
    CHECK_EQ(config.core.cursor_size, 32);
    CHECK(!config.core.focus_follows_mouse);
    CHECK(!config.core.focus_on_click);
    CHECK(config.core.focus_on_activate);
    CHECK(!config.core.raise_on_focus);
    CHECK(config.core.new_is_master);
    CHECK(config.core.warp_cursor);
}

TEST(tags_custom_names_and_bindings) {
    const Config config = parse_ok(R"(
[core]
tags = web code chat
[bindings]
$mod+1 = view web
$mod+2 = tag 2
$mod+3 = view 3
)");

    CHECK_EQ(config.core.tags.size(), 3);
    CHECK_EQ(config.bindings.size(), 3);
    CHECK(config.bindings[0].action.tag.mask == 1u);
    CHECK(config.bindings[1].action.tag.mask == 2u);
    CHECK(config.bindings[2].action.tag.mask == 4u);
}

TEST(tags_validation) {
    expect_error("[core]\ntags =\n", "at least one");
    expect_error("[core]\ntags = web web\n", "duplicate tag name");
    expect_error("[core]\ntags = a1 a2 a3 a4 a5 a6 a7 a8 a9 a10 a11 a12 a13 a14 a15 a16 "
                 "a17 a18 a19 a20 a21 a22 a23 a24 a25 a26 a27 a28 a29 a30 a31 a32 a33\n",
                 "at most 32");
}

TEST(core_unknown_key) {
    expect_error("[core]\nborders = 2\n", "unknown key 'borders'");
}

// ---------------------------------------------------------------------------
// Type parsing
// ---------------------------------------------------------------------------

TEST(boolean_spellings) {
    const std::pair<const char*, bool> cases[] = {
        {"true", true},  {"false", false}, {"yes", true},  {"no", false},
        {"on", true},    {"off", false},   {"1", true},    {"0", false},
        {"TRUE", true},  {"Off", false},
    };
    for (const auto& [text, expected] : cases) {
        const std::string source = "[core]\nxwayland = " + std::string(text) + "\n";
        const Config config = parse_ok(source);
        CHECK(config.core.xwayland == expected);
    }
    expect_error("[core]\nxwayland = maybe\n", "boolean");
}

TEST(colour_parsing) {
    const Config config = parse_ok(R"(
[appearance]
color_focus = #AABBCC
color_unfocus = #11223344
color_urgent = #ff0000
background = #000000
)");

    CHECK(config.appearance.color_focus == Color{0xaa, 0xbb, 0xcc, 0xff});
    CHECK(config.appearance.color_unfocus == Color{0x11, 0x22, 0x33, 0x44});
    CHECK(config.appearance.color_urgent == Color{0xff, 0x00, 0x00, 0xff});
    CHECK(config.appearance.background == Color{0x00, 0x00, 0x00, 0xff});

    expect_error("[appearance]\ncolor_focus = #12345\n", "colour");
    expect_error("[appearance]\ncolor_focus = #GGGGGG\n", "colour");
    expect_error("[appearance]\ncolor_focus = red\n", "colour");
    expect_error("[appearance]\ncolor_focus = 112233\n", "colour");
}

TEST(integer_parsing) {
    const Config config = parse_ok(R"(
[core]
cursor_size = +30
[appearance]
border_width = 0
)");
    CHECK_EQ(config.core.cursor_size, 30);
    CHECK_EQ(config.appearance.border_width, 0);

    expect_error("[core]\ncursor_size = 1.5\n", "integer");
    expect_error("[core]\ncursor_size = 30x\n", "integer");
    expect_error("[core]\ncursor_size = -1\n", "at least 1");
    expect_error("[appearance]\nborder_width = -1\n", "at least 0");
}

TEST(mfact_bounds) {
    CHECK_EQ(parse_ok("[layout]\nmfact = 0.6\n").layout.mfact, 0.6);
    CHECK_EQ(parse_ok("[layout]\nmfact = +0.7\n").layout.mfact, 0.7);
    expect_error("[layout]\nmfact = 0\n", "between 0 and 1");
    expect_error("[layout]\nmfact = 1\n", "between 0 and 1");
    expect_error("[layout]\nmfact = 1.2\n", "between 0 and 1");
    expect_error("[layout]\nmfact = nope\n", "number");
}

TEST(layout_all_names) {
    // Dayo is tiling-only: "tile" is the sole layout name.
    CHECK(parse_ok("[layout]\nlayout = tile\n").layout.default_layout == Layout::Tile);
    CHECK(parse_ok("[layout]\nlayout = TILE\n").layout.default_layout == Layout::Tile);
    for (const char* other : {"monocle", "grid", "floating", "spiral", "dwindle", "deck",
                              "centered", "banana"}) {
        const std::string source = std::string("[layout]\nlayout = ") + other + "\n";
        expect_error(source, "invalid layout");
    }
    expect_error("[layout]\ndefault = tile\n", "unknown key 'default'");
    expect_error("[layout]\nnmaster = -1\n", "at least 0");
    expect_error("[layout]\ngaps_inner = -2\n", "at least 0");
}

// ---------------------------------------------------------------------------
// Variables
// ---------------------------------------------------------------------------

TEST(variables_forward_and_nested) {
    const Config config = parse_ok(R"(
[vars]
launcher = $term -e htop
term = foot
indirect = $term
[bindings]
$mod+Return = spawn $launcher
$mod+t = spawn $indirect
)");

    CHECK_EQ(config.bindings.size(), 2);
    CHECK(config.bindings[0].action.command == "foot -e htop");
    CHECK(config.bindings[1].action.command == "foot");
    CHECK(config.variables.at("term") == "foot");
    CHECK(config.variables.at("launcher") == "foot -e htop");
}

TEST(variables_escape_dollar) {
    const Config config = parse_ok(R"(
[vars]
literal = echo $$HOME
[bindings]
$mod+p = spawn $literal
)");
    CHECK_EQ(config.bindings.size(), 1);
    CHECK(config.bindings[0].action.command == "echo $HOME");
}

TEST(undefined_variable_is_left_alone) {
    const Config config = parse_ok(R"(
[startup]
exec_once = echo $HOME
)");
    CHECK_EQ(config.exec_once.size(), 1);
    CHECK(config.exec_once[0] == "echo $HOME");
}

TEST(variable_cycles) {
    expect_error("[vars]\na = $b\nb = $a\n", "variable cycle");
    expect_error("[vars]\nmod = $mod\n", "variable cycle");
}

TEST(variable_validation) {
    expect_error("[vars]\na = x\na = y\n", "duplicate variable");
    expect_error("[vars]\n1bad = x\n", "invalid variable name");
}

TEST(mod_override) {
    const Config config = parse_ok(R"(
[vars]
mod = Alt
[bindings]
$mod+q = close
)");
    CHECK_EQ(config.bindings.size(), 1);
    CHECK_EQ(config.bindings[0].chord.modifiers, ModAlt);
}

TEST(undefined_variable_in_binding) {
    expect_error("[bindings]\n$mod+$nope = close\n", "invalid key");
}

// ---------------------------------------------------------------------------
// Sections and line handling
// ---------------------------------------------------------------------------

TEST(repeated_sections_merge) {
    const Config config = parse_ok(R"(
[appearance]
border_width = 3
[appearance]
background = #112233
)");
    CHECK_EQ(config.appearance.border_width, 3);
    CHECK(config.appearance.background == Color{0x11, 0x22, 0x33, 0xff});

    expect_error("[appearance]\nborder_width = 3\n[appearance]\nborder_width = 4\n",
                 "duplicate key");
}

TEST(section_errors) {
    expect_error("[nonsense]\nfoo = bar\n", "unknown section");
    expect_error("[core extra]\nxwayland = true\n", "does not take an argument");
    expect_error("[output]\nenabled = true\n", "requires a name");
    expect_error("[core\nxwayland = true\n", "unterminated section header");
    expect_error("[core] trailing\nxwayland = true\n", "unexpected text");
    expect_error("xwayland = true\n", "outside of a section");
}

TEST(directive_syntax_errors) {
    expect_error("[core]\nxwayland true\n", "expected 'key = value'");
    expect_error("[core]\n = true\n", "empty key");
}

TEST(crlf_bom_and_tabs) {
    const std::string source =
        "\xEF\xBB\xBF[core]\r\n"
        "\txwayland\t=\tfalse\r\n"
        "[layout]\r\n"
        "gaps_inner = 12\r\n";
    const Config config = parse_ok(source);
    CHECK(!config.core.xwayland);
    CHECK_EQ(config.layout.gaps_inner, 12);
}

TEST(inline_hash_is_a_value) {
    const Config config = parse_ok(R"(
[startup]
exec_once = echo # keep this
)");
    CHECK_EQ(config.exec_once.size(), 1);
    CHECK(config.exec_once[0] == "echo # keep this");
}

// ---------------------------------------------------------------------------
// Input settings
// ---------------------------------------------------------------------------

TEST(input_settings) {
    const Config config = parse_ok(R"(
[input]
keyboard_layout = us,de
keyboard_variant = intl
keyboard_model = pc105
keyboard_options = grp:alt_shift_toggle
repeat_rate = 40
repeat_delay = 250
pointer_accel = 0.5
accel_profile = flat
natural_scroll = true
tap_to_click = true
tap_and_drag = false
drag_lock = true
left_handed = true
middle_emulation = true
disable_while_typing = false
click_method = clickfinger
scroll_method = edge
scroll_factor = 1.5
)");

    CHECK(config.input.keyboard_layout == "us,de");
    CHECK(config.input.keyboard_variant == "intl");
    CHECK(config.input.keyboard_model == "pc105");
    CHECK(config.input.keyboard_options == "grp:alt_shift_toggle");
    CHECK_EQ(config.input.repeat_rate, 40);
    CHECK_EQ(config.input.repeat_delay, 250);
    CHECK_EQ(config.input.pointer_accel, 0.5);
    CHECK(config.input.accel_profile == AccelProfile::Flat);
    CHECK(config.input.natural_scroll);
    CHECK(config.input.tap_to_click);
    CHECK(!config.input.tap_and_drag);
    CHECK(config.input.drag_lock);
    CHECK(config.input.left_handed);
    CHECK(config.input.middle_emulation);
    CHECK(!config.input.disable_while_typing);
    CHECK(config.input.click_method == ClickMethod::ClickFinger);
    CHECK(config.input.scroll_method == ScrollMethod::Edge);
    CHECK_EQ(config.input.scroll_factor, 1.5);
}

TEST(input_validation) {
    expect_error("[input]\nkeyboard_layout =\n", "must not be empty");
    expect_error("[input]\npointer_accel = 2\n", "between");
    expect_error("[input]\nscroll_factor = 0\n", "positive");
    expect_error("[input]\naccel_profile = fast\n", "accel_profile");
    expect_error("[input]\nclick_method = magic\n", "click_method");
    expect_error("[input]\nscroll_method = magic\n", "scroll_method");
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------

TEST(errors_are_collected_with_lines) {
    ParseResult result = parse(R"(
[core]
wat = 1
[layout]
mfact = 2
[appearance]
color_focus = nope
)");

    CHECK(!result.ok());
    CHECK_EQ(result.errors.size(), 3);
    CHECK_EQ(result.errors[0].line, 3);
    CHECK_EQ(result.errors[1].line, 5);
    CHECK_EQ(result.errors[2].line, 7);
    CHECK(contains(result.errors[0].message, "unknown key"));
    CHECK(contains(result.errors[1].message, "mfact"));
    CHECK(contains(result.errors[2].message, "colour"));
}

TEST(error_report_format) {
    ParseResult result = parse("[core]\nwat = 1\n");
    const std::string report = result.error_report();
    CHECK(contains(report, "dayo.conf:2:"));
    CHECK(contains(report, "unknown key"));
}

TEST(load_missing_file) {
    const ParseResult result = load_config("/definitely/not/here/dayo.conf");
    CHECK(!result.ok());
    CHECK_EQ(result.errors.size(), 1);
    CHECK(contains(result.errors[0].message, "cannot open"));
}

// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Outputs
// ---------------------------------------------------------------------------

TEST(output_settings) {
    const Config config = parse_ok(R"(
[output *]
scale = 1
[output eDP-1]
enabled = true
mode = 2256x1504@60
position = 0,0
scale = 1.5
transform = 90
adaptive_sync = true
[output HDMI-A-1]
mode = preferred
position = -1920,32
transform = flipped-270
)");

    CHECK_EQ(config.outputs.size(), 3);

    const OutputConfig& wildcard = config.outputs.at("*");
    CHECK(wildcard.scale.has_value());
    CHECK_EQ(*wildcard.scale, 1.0);

    const OutputConfig& laptop = config.outputs.at("eDP-1");
    CHECK(laptop.enabled.has_value() && *laptop.enabled);
    CHECK(laptop.mode.has_value());
    CHECK_EQ(laptop.mode->width, 2256);
    CHECK_EQ(laptop.mode->height, 1504);
    CHECK_EQ(laptop.mode->refresh_mhz, 60000);
    CHECK(laptop.position.has_value());
    CHECK(laptop.position->kind == Position::Kind::Absolute);
    CHECK_EQ(laptop.position->x, 0);
    CHECK_EQ(laptop.position->y, 0);
    CHECK(laptop.scale.has_value());
    CHECK_EQ(*laptop.scale, 1.5);
    CHECK(laptop.transform.has_value());
    CHECK(*laptop.transform == OutputTransform::Rotate90);
    CHECK(laptop.adaptive_sync.has_value() && *laptop.adaptive_sync);

    const OutputConfig& external = config.outputs.at("HDMI-A-1");
    CHECK(external.mode.has_value());
    CHECK_EQ(external.mode->width, 0);  // explicit "preferred"
    CHECK(external.position.has_value());
    CHECK_EQ(external.position->x, -1920);
    CHECK_EQ(external.position->y, 32);
    CHECK(external.transform.has_value());
    CHECK(*external.transform == OutputTransform::Flipped270);
}

TEST(output_merging_and_duplicates) {
    const Config config = parse_ok(R"(
[output eDP-1]
scale = 2
[output eDP-1]
transform = 180
)");
    CHECK_EQ(config.outputs.size(), 1);
    CHECK(config.outputs.at("eDP-1").scale.has_value());
    CHECK(config.outputs.at("eDP-1").transform.has_value());

    expect_error("[output eDP-1]\nscale = 1\n[output eDP-1]\nscale = 2\n", "duplicate key");
}

TEST(output_validation) {
    expect_error("[output eDP-1]\nmode = 1920\n", "invalid mode");
    expect_error("[output eDP-1]\nmode = 1920x\n", "invalid mode");
    expect_error("[output eDP-1]\nmode = 0x1080\n", "invalid mode");
    expect_error("[output eDP-1]\nmode = 1920x1080@0\n", "invalid mode");
    expect_error("[output eDP-1]\nmode = 1920x1080@fast\n", "invalid mode");
    expect_error("[output eDP-1]\nposition = 1920\n", "invalid position");
    expect_error("[output eDP-1]\nposition = center\n", "invalid position");
    expect_error("[output eDP-1]\nscale = 0\n", "positive");
    expect_error("[output eDP-1]\nscale = -1\n", "positive");
    expect_error("[output eDP-1]\ntransform = sideways\n", "invalid transform");
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

Action action_for(std::string_view action_text) {
    const std::string source =
        "[bindings]\nSuper+x = " + std::string(action_text) + "\n";
    ParseResult result = parse(source);
    if (!result.ok() || result.config.bindings.size() != 1) {
        print_errors(result);
        CHECK(false);
        return {};
    }
    return result.config.bindings.front().action;
}

TEST(binding_all_actions) {
    const Config config = parse_ok(R"(
[bindings]
$mod+Return       = spawn foot
$mod+q            = close
$mod+v            = togglefloating
$mod+f            = togglefullscreen
$mod+o            = zoom
$mod+Tab          = focusstack next
$mod+h            = focusdir left
$mod+Shift+l      = swap right
$mod+c            = center
$mod+MouseLeft    = movemouse
$mod+MouseRight   = resizemouse
$mod+1            = tag 1
$mod+2            = toggletag 2
$mod+3            = view 3
$mod+4            = toggleview 4
$mod+5            = view next
$mod+6            = view prev
$mod+period       = focusoutput next
$mod+Shift+period = moveoutput left
$mod+t            = setlayout tile
$mod+m            = setlayout tile
$mod+comma        = cyclelayout prev
$mod+bracketleft  = setmfact -0.05
$mod+bracketright = setmfact 0.7
$mod+minus        = setnmaster -1
$mod+equal        = setnmaster 2
$mod+g            = togglegaps
$mod+r            = reload
$mod+Shift+e      = quit
)");

    CHECK_EQ(config.bindings.size(), 29);
    CHECK(config.bindings[0].action.kind == ActionKind::Spawn);
    CHECK(config.bindings[0].action.command == "foot");
    CHECK(config.bindings[1].action.kind == ActionKind::Close);
    CHECK(config.bindings[5].action.kind == ActionKind::FocusStack);
    CHECK(config.bindings[5].action.step == Step::Next);
    CHECK(config.bindings[6].action.kind == ActionKind::FocusDirection);
    CHECK(config.bindings[6].action.direction == Direction::Left);
    CHECK(config.bindings[7].action.kind == ActionKind::Swap);
    CHECK(config.bindings[7].action.direction == Direction::Right);
    CHECK(config.bindings[9].action.kind == ActionKind::MoveMouse);
    CHECK(config.bindings[15].action.kind == ActionKind::View);
    CHECK(config.bindings[15].action.tag.kind == TagRef::Kind::Next);
    CHECK(config.bindings[16].action.tag.kind == TagRef::Kind::Prev);
    CHECK(config.bindings[17].action.kind == ActionKind::FocusOutput);
    CHECK(config.bindings[17].action.step == Step::Next);
    CHECK(config.bindings[18].action.kind == ActionKind::MoveOutput);
    CHECK(config.bindings[18].action.direction == Direction::Left);
    CHECK(config.bindings[19].action.kind == ActionKind::SetLayout);
    CHECK(config.bindings[19].action.layout == Layout::Tile);
    CHECK(config.bindings[22].action.kind == ActionKind::SetMFact);
    CHECK(config.bindings[22].action.relative);
    CHECK_EQ(config.bindings[22].action.amount, -0.05);
    CHECK(config.bindings[23].action.kind == ActionKind::SetMFact);
    CHECK(!config.bindings[23].action.relative);
    CHECK_EQ(config.bindings[23].action.amount, 0.7);
    CHECK(config.bindings[24].action.kind == ActionKind::SetNMaster);
    CHECK(config.bindings[24].action.relative);
    CHECK_EQ(config.bindings[24].action.amount, -1.0);
    CHECK(config.bindings[25].action.kind == ActionKind::SetNMaster);
    CHECK(!config.bindings[25].action.relative);
    CHECK_EQ(config.bindings[25].action.amount, 2.0);
}

TEST(binding_modifier_aliases) {
    const char* const aliases[] = {"Super", "Win", "Meta", "Mod4", "mod"};
    for (const char* alias : aliases) {
        const std::string source = "[bindings]\n" + std::string(alias) + "+q = close\n";
        const Config config = parse_ok(source);
        CHECK_EQ(config.bindings.size(), 1);
        CHECK_EQ(config.bindings[0].chord.modifiers, ModSuper);
    }

    const char* const control_aliases[] = {"Ctrl", "Control"};
    for (const char* alias : control_aliases) {
        const std::string source = "[bindings]\n" + std::string(alias) + "+q = close\n";
        const Config config = parse_ok(source);
        CHECK_EQ(config.bindings[0].chord.modifiers, ModCtrl);
    }

    const Config config = parse_ok("[bindings]\nAlt+Shift+q = close\n");
    CHECK_EQ(config.bindings[0].chord.modifiers, ModAlt | ModShift);

    const Config reordered = parse_ok("[bindings]\nShift+Mod1+q = close\n");
    CHECK_EQ(reordered.bindings[0].chord.modifiers, ModAlt | ModShift);
}

TEST(binding_duplicate_chords) {
    expect_error("[bindings]\nSuper+Shift+q = close\nShift+Super+q = quit\n", "duplicate");
    expect_error("[bindings]\nSuper+q = close\nSuper+q = quit\n", "duplicate");
}

TEST(binding_mouse_and_wheel) {
    const Config config = parse_ok(R"(
[bindings]
Super+MouseLeft = movemouse
Super+MouseRight = resizemouse
Super+MouseMiddle = close
Super+MouseBack = quit
Super+MouseForward = reload
Super+WheelUp = view prev
Super+WheelDown = view next
Super+WheelLeft = focusoutput prev
Super+WheelRight = focusoutput next
)");

    CHECK_EQ(config.bindings.size(), 9);
    CHECK(config.bindings[0].chord.type == ChordType::MouseButton);
    CHECK(config.bindings[0].chord.button == MouseButton::Left);
    CHECK(config.bindings[3].chord.button == MouseButton::Back);
    CHECK(config.bindings[4].chord.button == MouseButton::Forward);
    CHECK(config.bindings[5].chord.type == ChordType::Wheel);
    CHECK(config.bindings[5].chord.wheel == WheelDirection::Up);
    CHECK(config.bindings[7].chord.wheel == WheelDirection::Left);
}

TEST(binding_chord_errors) {
    expect_error("[bindings]\nHyper+q = close\n", "unknown modifier");
    expect_error("[bindings]\nSuper++q = close\n", "empty component");
    expect_error("[bindings]\nSuper+ = close\n", "empty key");
    expect_error("[bindings]\nSuper = close\n", "modifier");
    expect_error("[bindings]\nSuper+q r = close\n", "invalid key");
    expect_error("[bindings]\n= close\n", "empty key");
}

TEST(binding_action_directions) {
    CHECK(action_for("focusdir up").direction == Direction::Up);
    CHECK(action_for("swap down").direction == Direction::Down);
    CHECK(action_for("focusoutput prev").step == Step::Prev);
    CHECK(action_for("moveoutput right").direction == Direction::Right);
    CHECK(action_for("setlayout tile").layout == Layout::Tile);
    CHECK(action_for("cyclelayout next").step == Step::Next);
}

TEST(binding_action_errors) {
    expect_error("[bindings]\nSuper+q = dance\n", "unknown action");
    expect_error("[bindings]\nSuper+q = close now\n", "takes no arguments");
    expect_error("[bindings]\nSuper+q = focusdir sideways\n", "left|right");
    expect_error("[bindings]\nSuper+q = focusstack up\n", "next|prev");
    expect_error("[bindings]\nSuper+q = tag 99\n", "out of range");
    expect_error("[bindings]\nSuper+q = setlayout banana\n", "expects tile");
    expect_error("[bindings]\nSuper+q = setmfact 0\n", "between 0 and 1");
    expect_error("[bindings]\nSuper+q = setmfact 1\n", "between 0 and 1");
    expect_error("[bindings]\nSuper+q = setmfact +0\n", "non-zero");
    expect_error("[bindings]\nSuper+q = setnmaster 1.5\n", "expects an integer");
    expect_error("[bindings]\nSuper+q = setnmaster +0\n", "non-zero");
    expect_error("[bindings]\nSuper+q = spawn\n", "requires a command");
}

TEST(binding_tag_by_name_and_spawn_equals) {
    const Config config = parse_ok(R"(
[core]
tags = web code
[bindings]
$mod+1 = view web
$mod+2 = tag code
$mod+3 = toggleview 2
$mod+p = spawn env FOO=bar sh -c 'echo $FOO'
)");

    CHECK_EQ(config.bindings.size(), 4);
    CHECK_EQ(config.bindings[0].action.tag.mask, 1u);
    CHECK_EQ(config.bindings[1].action.tag.mask, 2u);
    CHECK_EQ(config.bindings[2].action.tag.mask, 2u);
    CHECK(config.bindings[3].action.command == "env FOO=bar sh -c 'echo $FOO'");
}

// ---------------------------------------------------------------------------
// Window rules
// ---------------------------------------------------------------------------

TEST(rule_full) {
    const Config config = parse_ok(R"(
[core]
tags = web code chat
[rule browser]
app_id = ^firefox$
title = Mozilla
xwayland = false
dialog = false
tags = web chat
output = eDP-1
floating = true
fullscreen = false
focus = false
border_width = 4
size = 800x600
position = center

[rule pavu]
app_id = ^org.pulseaudio.pavucontrol$
floating = true
position = 10,20
)");

    CHECK_EQ(config.rules.size(), 2);

    const WindowRule& browser = config.rules[0];
    CHECK(browser.label == "browser");
    CHECK(browser.app_id.has_value() && *browser.app_id == "^firefox$");
    CHECK(browser.title.has_value() && *browser.title == "Mozilla");
    CHECK(browser.xwayland.has_value() && !*browser.xwayland);
    CHECK(browser.dialog.has_value() && !*browser.dialog);
    CHECK(browser.tags.has_value() && *browser.tags == 5u);
    CHECK(browser.output.has_value() && *browser.output == "eDP-1");
    CHECK(browser.floating.has_value() && *browser.floating);
    CHECK(browser.fullscreen.has_value() && !*browser.fullscreen);
    CHECK(browser.focus.has_value() && !*browser.focus);
    CHECK(browser.border_width.has_value());
    CHECK_EQ(*browser.border_width, 4);
    CHECK(browser.size.has_value());
    CHECK(*browser.size == Size{800, 600});
    CHECK(browser.position.has_value());
    CHECK(browser.position->kind == Position::Kind::Center);

    const WindowRule& pavu = config.rules[1];
    CHECK(pavu.position.has_value());
    CHECK(pavu.position->kind == Position::Kind::Absolute);
    CHECK_EQ(pavu.position->x, 10);
    CHECK_EQ(pavu.position->y, 20);
}

TEST(rule_order_and_empty_blocks) {
    const Config config = parse_ok(R"(
[rule first]
floating = true
[rule]
[rule second]
fullscreen = true
)");

    CHECK_EQ(config.rules.size(), 2);
    CHECK(config.rules[0].label == "first");
    CHECK(config.rules[1].label == "second");
}

TEST(rule_validation) {
    expect_error("[rule bad]\napp_id = [\n", "invalid regex");
    expect_error("[rule bad]\ntitle =\n", "must not be empty");
    expect_error("[rule bad]\nwobble = true\n", "unknown key");
    expect_error("[rule bad]\nfloating = true\nfloating = false\n", "duplicate key");
    expect_error("[rule bad]\ntags = missing\n", "unknown tag");
    expect_error("[rule bad]\ntags =\n", "at least one tag");
    expect_error("[rule bad]\nsize = 800\n", "invalid size");
    expect_error("[rule bad]\nsize = 0x600\n", "invalid size");
    expect_error("[rule bad]\nposition = sideways\n", "invalid position");
    expect_error("[rule bad]\nborder_width = -1\n", "at least 0");
    expect_error("[rule bad]\nfloating = perhaps\n", "boolean");
    expect_error("[rule bad]\noutput =\n", "must not be empty");
}

TEST(rule_without_match_conditions_is_allowed) {
    const Config config = parse_ok(R"(
[rule all]
floating = true
)");
    CHECK_EQ(config.rules.size(), 1);
    CHECK(config.rules[0].floating.has_value() && *config.rules[0].floating);
}

// ---------------------------------------------------------------------------
// Startup and recovery
// ---------------------------------------------------------------------------

TEST(startup_exec_once) {
    const Config config = parse_ok(R"(
[startup]
exec_once = waybar
exec_once = swaybg -i wallpaper.png
)");
    CHECK_EQ(config.exec_once.size(), 2);
    CHECK(config.exec_once[0] == "waybar");
    CHECK(config.exec_once[1] == "swaybg -i wallpaper.png");

    expect_error("[startup]\nexec_once =\n", "requires a command");
    expect_error("[startup]\nrun = waybar\n", "unknown key");
}

TEST(parser_recovers_after_errors) {
    ParseResult result = parse(R"(
[garbage]
whatever = true
[core]
xwayland = false
)");
    CHECK(!result.ok());
    CHECK(!result.config.core.xwayland);
    CHECK(result.errors.size() >= 2);
}

// ---------------------------------------------------------------------------
// Random input robustness
// ---------------------------------------------------------------------------

TEST(random_input_never_crashes) {
    std::mt19937_64 random(0xDA70DA70ULL);
    constexpr std::string_view alphabet =
        "[]=+$#'\" \t\nabcXYZ0123_,.-/\\:;(){}<>|&!*";

    for (int iteration = 0; iteration < 5000; ++iteration) {
        std::string source;
        const std::size_t length = random() % 240;
        source.reserve(length);
        for (std::size_t i = 0; i < length; ++i) {
            source.push_back(alphabet[random() % alphabet.size()]);
        }
        const ParseResult result = parse(source);
        (void)result;
    }
    CHECK(true);
}

// Test runner
// ---------------------------------------------------------------------------

}  // namespace

int main() {
    int failed_tests = 0;
    for (const TestCase& test : registry()) {
        g_current_test = test.name;
        const int before = g_failures;
        try {
            test.function();
        } catch (const std::exception& error) {
            check_failed(__FILE__, __LINE__,
                         std::string("uncaught exception: ") + error.what());
        }
        if (g_failures != before) {
            ++failed_tests;
        }
    }

    std::cout << registry().size() << " tests, " << g_checks << " checks, " << g_failures
              << " failures\n";
    if (failed_tests != 0) {
        std::cout << failed_tests << " test(s) failed\n";
        return 1;
    }
    return 0;
}
