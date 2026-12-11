// tests/wm_tests.cpp - tests for the pure window-manager core (core/wm).

#include "core/wm.h"

#include <algorithm>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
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
    Registration(std::string_view name, void (*function)()) { registry().push_back({name, function}); }
};
#define TEST(name) \
    void name(); \
    [[maybe_unused]] static const Registration name##_registration{#name, name}; \
    void name()

int g_failures = 0;
int g_checks = 0;
std::string_view g_current;

void fail(const char* file, int line, const std::string& message) {
    ++g_failures;
    std::cerr << "FAIL [" << g_current << "] " << file << ':' << line << ": " << message << '\n';
}
#define CHECK(cond) \
    do { ++g_checks; if (!(cond)) fail(__FILE__, __LINE__, "CHECK(" #cond ") failed"); } while (false)
#define CHECK_EQ(actual, expected) \
    do { \
        ++g_checks; \
        const auto& a_ = (actual); \
        const auto& e_ = (expected); \
        if (!(a_ == e_)) { \
            std::ostringstream m_; \
            m_ << "CHECK_EQ(" #actual ", " #expected ") failed"; \
            fail(__FILE__, __LINE__, m_.str()); \
        } \
    } while (false)

Config base_config(const std::string& extra = "") {
    ParseResult result = parse_config(
        "[core]\n"
        "xwayland = false\n"
        "[layout]\n"
        "gaps_inner = 0\n"
        "gaps_outer = 0\n"
        "mfact = 0.5\n" +
            extra,
        "test.conf");
    if (!result.ok()) {
        fail(__FILE__, __LINE__, "base config failed to parse: " + result.error_report());
    }
    return result.config;
}

struct Fixture {
    WmCore core;
    explicit Fixture(const std::string& extra = "") : core(base_config(extra)) {
        core.add_output("OUT-1", WmRect{0, 0, 1280, 720});
    }
    std::uint64_t add(const std::string& app_id, const std::string& title = "") {
        WindowProps props;
        props.app_id = app_id;
        props.title = title;
        return core.add_window(props);
    }
    Action action(ActionKind kind) {
        Action a;
        a.kind = kind;
        return a;
    }
    Action tag_action(ActionKind kind, std::uint32_t mask) {
        Action a;
        a.kind = kind;
        a.tag.kind = TagRef::Kind::Mask;
        a.tag.mask = mask;
        return a;
    }
};

TEST(new_window_is_master_and_focused) {
    Fixture f;
    const auto a = f.add("app-a");
    const auto b = f.add("app-b");
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
    const auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(b).x, 0);
    CHECK_EQ(rects.at(b).w, 640);
    CHECK_EQ(rects.at(a).x, 640);
    CHECK_EQ(rects.at(a).w, 640);
}

TEST(new_is_master_disabled_appends) {
    Fixture f("[core]\nnew_is_master = false\n");
    const auto a = f.add("app-a");
    const auto b = f.add("app-b");
    const auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(a).x, 0);
    CHECK_EQ(rects.at(b).x, 640);
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
}

TEST(window_before_any_output) {
    WmCore core(base_config());
    WindowProps props;
    props.app_id = "orphan";
    const std::uint64_t id = core.add_window(props);
    CHECK(!core.is_visible(id));
    core.add_output("OUT-1", WmRect{0, 0, 800, 600});
    CHECK(core.is_visible(id));
    const auto rects = core.arrange("OUT-1");
    CHECK(rects.at(id) == WmRect({0, 0, 800, 600}));
}

TEST(focus_fallback_uses_mru) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    const auto c = f.add("c");
    f.core.focus_window(a);
    f.core.remove_window(a);
    CHECK(f.core.focused().has_value() && *f.core.focused() == c);
    f.core.remove_window(c);
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
    f.core.remove_window(b);
    CHECK(!f.core.focused().has_value());
    f.core.remove_window(9999);  // unknown id: no crash
}

TEST(unmapped_window_not_visible) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.set_window_mapped(b, false);
    CHECK(!f.core.is_visible(b));
    CHECK(f.core.focused().has_value() && *f.core.focused() == a);
    f.core.set_window_mapped(b, true);
    CHECK(f.core.is_visible(b));
}

TEST(view_and_toggleview_never_zero) {
    Fixture f;
    const auto a = f.add("a");
    (void)a;
    f.core.apply(f.tag_action(ActionKind::View, 1u << 1));
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u << 1);
    CHECK(!f.core.focused().has_value());
    // Toggling off the only viewed tag is a no-op.
    f.core.apply(f.tag_action(ActionKind::ToggleView, 1u << 1));
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u << 1);
    // Toggle on tag 1: both visible.
    f.core.apply(f.tag_action(ActionKind::ToggleView, 1u));
    CHECK_EQ(f.core.output("OUT-1")->viewed, (1u << 1) | 1u);
    CHECK(f.core.is_visible(a));
}

TEST(view_next_prev_cycles_and_wraps) {
    Fixture f;
    f.add("a");
    Action next;
    next.kind = ActionKind::View;
    next.tag.kind = TagRef::Kind::Next;
    Action prev;
    prev.kind = ActionKind::View;
    prev.tag.kind = TagRef::Kind::Prev;
    f.core.apply(next);
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u << 1);
    f.core.apply(prev);
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u);
    f.core.apply(prev);
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u << 8);  // wrapped to tag 9
}

TEST(tag_and_toggletag) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");  // focused
    f.core.apply(f.tag_action(ActionKind::Tag, 1u << 2));
    CHECK_EQ(f.core.window(b)->tags, 1u << 2);
    CHECK(!f.core.is_visible(b));
    CHECK(f.core.focused().has_value() && *f.core.focused() == a);
    f.core.focus_window(b);  // focusing a hidden window views its tags
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u << 2);
    // Toggle off the last tag: no-op.
    f.core.apply(f.tag_action(ActionKind::ToggleTag, 1u << 2));
    CHECK_EQ(f.core.window(b)->tags, 1u << 2);
    // Toggle on another tag.
    f.core.apply(f.tag_action(ActionKind::ToggleTag, 1u));
    CHECK_EQ(f.core.window(b)->tags, (1u << 2) | 1u);
}

TEST(focusstack_wraps) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    const auto c = f.add("c");
    CHECK(*f.core.focused() == c);
    Action next;
    next.kind = ActionKind::FocusStack;
    next.step = Step::Next;
    Action prev;
    prev.kind = ActionKind::FocusStack;
    prev.step = Step::Prev;
    // Layout order is newest-first (c, b, a); focusstack cycles through it.
    f.core.apply(next);
    CHECK(f.core.focused() == b);
    f.core.apply(next);
    CHECK(f.core.focused() == a);
    f.core.apply(prev);
    CHECK(f.core.focused() == b);
    f.core.apply(prev);
    CHECK(f.core.focused() == c);
}

TEST(focusdir_and_swap_tile) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.arrange("OUT-1");
    // Tile: b is master (left), a is stack (right).
    f.core.focus_window(b);
    Action right;
    right.kind = ActionKind::FocusDirection;
    right.direction = Direction::Right;
    f.core.apply(right);
    CHECK(f.core.focused() == a);
    Action left;
    left.kind = ActionKind::FocusDirection;
    left.direction = Direction::Left;
    f.core.apply(left);
    CHECK(f.core.focused() == b);
    // Swap b (focused, master) rightwards with a: a becomes master.
    Action swap;
    swap.kind = ActionKind::Swap;
    swap.direction = Direction::Right;
    f.core.apply(swap);
    const auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(a).x, 0);
    CHECK_EQ(rects.at(b).x, 640);
}

TEST(zoom_promotes) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.focus_window(a);
    Action zoom;
    zoom.kind = ActionKind::Zoom;
    f.core.apply(zoom);
    auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(a).x, 0);
    CHECK_EQ(rects.at(b).x, 640);
    // Zooming the master promotes the second window and focuses it.
    f.core.apply(zoom);
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
    rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(b).x, 0);
}

TEST(toggle_floating_preserves_geometry_and_drag) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.arrange("OUT-1");
    const WmRect before = f.core.window(b)->last_geo;
    Action toggle;
    toggle.kind = ActionKind::ToggleFloating;
    f.core.apply(toggle);
    CHECK(f.core.window(b)->floating);
    auto rects = f.core.arrange("OUT-1");
    CHECK(rects.at(b) == before);
    // A is now the only tiled window: full width.
    CHECK_EQ(rects.at(a).w, 1280);
    // Dragging moves it.
    f.core.move_floating(b, 30, 40);
    rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(b).x, before.x + 30);
    CHECK_EQ(rects.at(b).y, before.y + 40);
    // Resize grows it, clamped to the output.
    f.core.resize_floating(b, 5000, 5000);
    rects = f.core.arrange("OUT-1");
    CHECK(rects.at(b).w <= 1280 && rects.at(b).h <= 720);
}

TEST(dragging_tiled_window_makes_it_floating) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.arrange("OUT-1");
    f.core.move_floating(b, 5, 5);
    CHECK(f.core.window(b)->floating);
    const auto rects_after_drag = f.core.arrange("OUT-1");
    CHECK_EQ(rects_after_drag.at(b).x, 5);
    (void)a;
}

TEST(fullscreen_covers_output_and_drops_border) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.focus_window(a);
    Action fs;
    fs.kind = ActionKind::ToggleFullscreen;
    f.core.apply(fs);
    const auto rects = f.core.arrange("OUT-1");
    CHECK(rects.at(a) == WmRect({0, 0, 1280, 720}));
    CHECK_EQ(f.core.effective_border_width(a), 0);
    CHECK_EQ(rects.at(b).w, 1280);  // remaining tiled window takes full width
    f.core.apply(fs);
    CHECK(!f.core.window(a)->fullscreen);
}

TEST(center_floats_and_centres) {
    Fixture f;
    const auto a = f.add("a");
    f.core.arrange("OUT-1");
    Action center;
    center.kind = ActionKind::Center;
    f.core.apply(center);
    CHECK(f.core.window(a)->floating);
    const auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(a).x + rects.at(a).w / 2, 640);
    CHECK_EQ(rects.at(a).y + rects.at(a).h / 2, 360);
}

TEST(mfact_and_nmaster_actions_clamp) {
    Fixture f;
    f.add("a");
    f.add("b");
    Action rel;
    rel.kind = ActionKind::SetMFact;
    rel.relative = true;
    rel.amount = 0.05;
    f.core.apply(rel);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->mfact, 0.55);
    rel.amount = 10.0;
    f.core.apply(rel);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->mfact, 0.95);
    Action abs;
    abs.kind = ActionKind::SetMFact;
    abs.amount = 0.3;
    f.core.apply(abs);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->mfact, 0.3);
    Action nm;
    nm.kind = ActionKind::SetNMaster;
    nm.relative = true;
    nm.amount = -1;
    f.core.apply(nm);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->nmaster, 0);
    f.core.apply(nm);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->nmaster, 0);
    Action nm_abs;
    nm_abs.kind = ActionKind::SetNMaster;
    nm_abs.amount = 3;
    f.core.apply(nm_abs);
    CHECK_EQ(f.core.active_tag_state("OUT-1")->nmaster, 3);
}

TEST(layout_actions_are_tile_only_noops) {
    Fixture f;
    f.add("a");
    const auto rects_before = f.core.arrange("OUT-1");
    Action set;
    set.kind = ActionKind::SetLayout;
    set.layout = Layout::Tile;
    f.core.apply(set);
    Action cycle;
    cycle.kind = ActionKind::CycleLayout;
    cycle.step = Step::Next;
    f.core.apply(cycle);
    cycle.step = Step::Prev;
    f.core.apply(cycle);
    const auto rects_after = f.core.arrange("OUT-1");
    CHECK(rects_before == rects_after);
    // Gaps toggle still works.
    Action gaps;
    gaps.kind = ActionKind::ToggleGaps;
    CHECK(f.core.active_tag_state("OUT-1")->gaps_enabled);
    f.core.apply(gaps);
    CHECK(!f.core.active_tag_state("OUT-1")->gaps_enabled);
}

TEST(spawn_close_quit_reload_effects) {
    Fixture f;
    const auto a = f.add("a");
    Action spawn;
    spawn.kind = ActionKind::Spawn;
    spawn.command = "foot";
    ActionResult r = f.core.apply(spawn);
    CHECK_EQ(r.spawns.size(), 1u);
    CHECK(r.spawns[0] == "foot");
    Action close;
    close.kind = ActionKind::Close;
    r = f.core.apply(close);
    CHECK_EQ(r.close_ids.size(), 1u);
    CHECK_EQ(r.close_ids[0], a);
    // Close does not remove the window (the client does).
    CHECK(f.core.window(a) != nullptr);
    Action quit;
    quit.kind = ActionKind::Quit;
    CHECK(f.core.apply(quit).quit);
    Action reload;
    reload.kind = ActionKind::Reload;
    CHECK(f.core.apply(reload).reload);
}

TEST(rules_apply_in_order) {
    Fixture f(
        "[rule browser]\n"
        "app_id = ^firefox$\n"
        "tags = 2\n"
        "floating = true\n"
        "size = 800x600\n"
        "position = center\n"
        "[rule later]\n"
        "app_id = firefox\n"
        "floating = false\n");
    const auto id = f.add("firefox", "Mozilla Firefox");
    const WindowState* w = f.core.window(id);
    CHECK(w != nullptr);
    CHECK_EQ(w->tags, 1u << 1);
    CHECK(w->floating == false);  // later rule wins
    CHECK(w->rule_size.has_value() && w->rule_size->width == 800);
    CHECK(w->rule_position.has_value() && w->rule_position->kind == Position::Kind::Center);
    // On hidden tag 2: not focused, not visible.
    CHECK(!f.core.is_visible(id));
    CHECK(!f.core.focused().has_value());
}

TEST(rule_focus_false_and_dialog_title) {
    Fixture f(
        "[rule bg]\n"
        "app_id = ^bg$\n"
        "focus = false\n"
        "[rule dlg]\n"
        "title = Save\n"
        "floating = true\n");
    const auto a = f.add("a");
    const auto bg = f.add("bg");
    CHECK(f.core.focused().has_value() && *f.core.focused() == a);
    const auto dlg = f.add("other", "Save File");
    CHECK(f.core.window(dlg)->floating);
    CHECK(f.core.focused().has_value() && *f.core.focused() == dlg);
    (void)bg;
}

TEST(transient_dialog_floats_by_default) {
    Fixture f;
    const auto parent = f.add("parent");
    WindowProps props;
    props.app_id = "dialog";
    props.transient = true;
    props.transient_for = parent;
    const auto dlg = f.core.add_window(props);
    CHECK(f.core.window(dlg)->floating);
}

TEST(border_widths_and_smart_borders) {
    Fixture f;
    const auto a = f.add("a");
    CHECK_EQ(f.core.effective_border_width(a), 2);
    Fixture smart("[appearance]\nsmart_borders = true\n");
    const auto s = smart.add("s");
    CHECK_EQ(smart.core.effective_border_width(s), 0);
    smart.add("s2");
    CHECK_EQ(smart.core.effective_border_width(s), 2);
}

TEST(urgent_and_request_activate) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.set_urgent(a, true);
    CHECK(f.core.window(a)->urgent);
    // focus_on_activate defaults to false: activation marks urgent only.
    f.core.request_activate(a);
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
    CHECK(f.core.window(a)->urgent);
    // Focusing clears urgent.
    f.core.focus_window(a);
    CHECK(!f.core.window(a)->urgent);

    Fixture g("[core]\nfocus_on_activate = true\n");
    const auto ga = g.add("a");
    const auto gb = g.add("b");
    (void)gb;
    g.core.apply(g.tag_action(ActionKind::Tag, 1u << 1));  // move focused b away
    g.core.request_activate(ga);
    CHECK(g.core.focused().has_value() && *g.core.focused() == ga);
}

TEST(outputs_move_and_focus) {
    Fixture f;
    f.core.add_output("OUT-2", WmRect{1280, 0, 1920, 1080});
    const auto a = f.add("a");
    const auto b = f.add("b");
    Action move;
    move.kind = ActionKind::MoveOutput;
    move.step = Step::Next;
    move.use_direction = false;
    f.core.apply(move);  // moves focused b to OUT-2
    CHECK(f.core.window(b)->output == "OUT-2");
    CHECK(f.core.focused().has_value() && *f.core.focused() == b);
    CHECK_EQ(f.core.current_output_name(), std::string("OUT-2"));
    const auto rects_out2 = f.core.arrange("OUT-2");
    CHECK(rects_out2.at(b) == WmRect({1280, 0, 1920, 1080}));
    Action focus_out;
    focus_out.kind = ActionKind::FocusOutput;
    focus_out.step = Step::Prev;
    f.core.apply(focus_out);
    CHECK_EQ(f.core.current_output_name(), std::string("OUT-1"));
    CHECK(f.core.focused().has_value() && *f.core.focused() == a);
    // Directional: OUT-2 is right of OUT-1.
    Action right;
    right.kind = ActionKind::FocusOutput;
    right.use_direction = true;
    right.direction = Direction::Right;
    f.core.apply(right);
    CHECK_EQ(f.core.current_output_name(), std::string("OUT-2"));
}

TEST(remove_output_migrates_windows) {
    Fixture f;
    f.core.add_output("OUT-2", WmRect{1280, 0, 800, 600});
    const auto a = f.add("a");
    f.core.apply([&] {
        Action m;
        m.kind = ActionKind::MoveOutput;
        m.step = Step::Next;
        return m;
    }());
    CHECK(f.core.window(a)->output == "OUT-2");
    f.core.remove_output("OUT-2");
    CHECK(f.core.window(a)->output == "OUT-1");
    CHECK(f.core.is_visible(a));
    CHECK(f.core.focused().has_value() && *f.core.focused() == a);
}

TEST(usable_area_shrinks_arrangement) {
    Fixture f;
    const auto a = f.add("a");
    const auto b = f.add("b");
    f.core.set_output_usable("OUT-1", WmRect{0, 40, 1280, 680});
    const auto rects = f.core.arrange("OUT-1");
    CHECK_EQ(rects.at(a).y, 40);
    CHECK_EQ(rects.at(b).y, 40);
    CHECK_EQ(rects.at(a).h, 680);
    // Out-of-bounds usable falls back to the full output.
    f.core.set_output_usable("OUT-1", WmRect{5000, 5000, 100, 100});
    CHECK(f.core.output("OUT-1")->usable == f.core.output("OUT-1")->full);
}

TEST(reload_config_clamps_tags) {
    Fixture f;
    const auto a = f.add("a");
    f.core.apply(f.tag_action(ActionKind::View, 1u << 8));
    Config smaller = base_config("[core]\ntags = one two\n");
    f.core.reload_config(smaller);
    CHECK_EQ(f.core.output("OUT-1")->viewed, 1u);
    CHECK(f.core.window(a)->tags != 0);
}

TEST(per_tag_layout_state_is_independent) {
    Fixture f;
    f.add("a");
    // Tag 1: shrink the master.
    Action set;
    set.kind = ActionKind::SetMFact;
    set.amount = 0.3;
    f.core.apply(set);
    CHECK_EQ(f.core.tag_state("OUT-1", 0)->mfact, 0.3);
    CHECK_EQ(f.core.tag_state("OUT-1", 1)->mfact, 0.5);
    // View tag 2: its state is untouched; setting mfact there differs.
    f.core.apply(f.tag_action(ActionKind::View, 1u << 1));
    CHECK_EQ(f.core.active_tag_state("OUT-1")->mfact, 0.5);
    Action rel;
    rel.kind = ActionKind::SetMFact;
    rel.relative = true;
    rel.amount = 0.1;
    f.core.apply(rel);
    CHECK_EQ(f.core.tag_state("OUT-1", 1)->mfact, 0.6);
    CHECK_EQ(f.core.tag_state("OUT-1", 0)->mfact, 0.3);
    // Out-of-range access is null, not a crash.
    CHECK(f.core.tag_state("OUT-1", 99) == nullptr);
    CHECK(f.core.tag_state("nope", 0) == nullptr);
}

TEST(dump_mentions_state) {
    Fixture f;
    f.add("app-a", "Title A");
    const std::string dump = f.core.dump();
    CHECK(dump.find("current_output OUT-1") != std::string::npos);
    CHECK(dump.find("app_id=app-a") != std::string::npos);
    CHECK(dump.find("layout=tile") != std::string::npos);
    CHECK(dump.find("format=2") != std::string::npos);
    CHECK(dump.find("viewed=1") != std::string::npos);
    CHECK(dump.find("tagstate OUT-1 tag=1") != std::string::npos);
}

TEST(random_action_sequences_keep_invariants) {
    Fixture f;
    f.core.add_output("OUT-2", WmRect{1280, 0, 1024, 768});
    std::mt19937_64 rng(0xDA70DA70ULL);
    std::vector<std::uint64_t> live;
    const ActionKind kinds[] = {
        ActionKind::Close, ActionKind::ToggleFloating, ActionKind::ToggleFullscreen,
        ActionKind::Zoom,  ActionKind::FocusStack,     ActionKind::FocusDirection,
        ActionKind::Swap,  ActionKind::Center,         ActionKind::View,
        ActionKind::ToggleView, ActionKind::Tag,       ActionKind::ToggleTag,
        ActionKind::SetLayout, ActionKind::CycleLayout, ActionKind::SetMFact,
        ActionKind::SetNMaster, ActionKind::ToggleGaps, ActionKind::FocusOutput,
        ActionKind::MoveOutput,
    };
    for (int iteration = 0; iteration < 3000; ++iteration) {
        const int ops = static_cast<int>(rng() % 4);
        for (int op = 0; op < ops; ++op) {
            const int choice = static_cast<int>(rng() % 6);
            if ((choice == 0 && live.size() < 40) || live.empty()) {
                const std::uint64_t id = f.add("app-" + std::to_string(rng() % 5));
                live.push_back(id);
            } else if (choice == 1) {
                const std::uint64_t id = live[rng() % live.size()];
                f.core.remove_window(id);
                std::erase(live, id);
            } else if (choice == 2) {
                const std::uint64_t id = live[rng() % live.size()];
                if (f.core.window(id) != nullptr) {
                    f.core.focus_window(id);
                }
            } else {
                Action action;
                action.kind = kinds[rng() % (sizeof(kinds) / sizeof(kinds[0]))];
                action.step = (rng() % 2) == 0 ? Step::Next : Step::Prev;
                action.direction = static_cast<Direction>(rng() % 4);
                action.use_direction = (rng() % 2) == 0;
                action.layout = Layout::Tile;
                action.tag.kind = TagRef::Kind::Mask;
                action.tag.mask = 1u << (rng() % 9);
                action.amount = static_cast<double>(static_cast<int>(rng() % 5) - 2);
                action.relative = (rng() % 2) == 0;
                f.core.apply(action);
            }
        }
        // Invariants after every batch.
        for (const OutputState& output : f.core.output("OUT-1") == nullptr
                                             ? std::vector<OutputState>{}
                                             : std::vector<OutputState>{*f.core.output("OUT-1")}) {
            CHECK(output.viewed != 0);
        }
        for (const std::string& name : f.core.output_names()) {
            const OutputState* state = f.core.output(name);
            CHECK(state != nullptr && state->viewed != 0);
            // Order list: no duplicates, all windows exist and point back.
            std::set<std::uint64_t> seen;
            for (const std::uint64_t id : state->order) {
                CHECK(seen.insert(id).second);
                const WindowState* w = f.core.window(id);
                CHECK(w != nullptr && w->output == name && w->tags != 0);
            }
        }
        if (f.core.focused().has_value()) {
            CHECK(f.core.is_visible(*f.core.focused()));
        }
        const auto rects = f.core.arrange_all();
        for (const auto& [id, rect] : rects) {
            const WindowState* w = f.core.window(id);
            CHECK(w != nullptr);
            if (w == nullptr) continue;
            const OutputState* state = f.core.output(w->output);
            CHECK(state != nullptr);
            if (state == nullptr) continue;
            CHECK(rect.x >= state->full.x && rect.y >= state->full.y &&
                  rect.right() <= state->full.right() && rect.bottom() <= state->full.bottom() &&
                  rect.w > 0 && rect.h > 0);
        }
    }
}

}  // namespace

int main() {
    int failed = 0;
    for (const TestCase& test : registry()) {
        g_current = test.name;
        const int before = g_failures;
        try {
            test.function();
        } catch (const std::exception& e) {
            fail(__FILE__, __LINE__, std::string("uncaught exception: ") + e.what());
        }
        if (g_failures != before) ++failed;
    }
    std::cout << registry().size() << " tests, " << g_checks << " checks, " << g_failures
              << " failures\n";
    return failed == 0 ? 0 : 1;
}
