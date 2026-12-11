// tests/ipc_tests.cpp - IPC protocol parsing, socket path, and render helpers.

#include <array>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "core/ipc.h"
#include "render/render.h"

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
        if (!((actual) == (expected))) fail(__FILE__, __LINE__, "CHECK_EQ(" #actual ", " #expected ") failed"); \
    } while (false)

std::vector<std::string> default_tags() {
    return {"1", "2", "3", "4", "5", "6", "7", "8", "9"};
}

TEST(socket_path_resolution) {
    CHECK(ipc::socket_path("/custom.sock", "/runtime", 1000) == "/custom.sock");
    CHECK(ipc::socket_path(std::nullopt, "/runtime", 1000) == "/runtime/dayo.sock");
    CHECK(ipc::socket_path("", "/runtime", 1000) == "/runtime/dayo.sock");
    CHECK(ipc::socket_path(std::nullopt, std::nullopt, 1000) == "/tmp/dayo-1000.sock");
    CHECK(ipc::socket_path(std::nullopt, "", 42) == "/tmp/dayo-42.sock");
}

TEST(command_kinds) {
    const auto tags = default_tags();
    ipc::Command cmd;
    std::string error;
    CHECK(ipc::parse_command("ping", tags, cmd, error));
    CHECK(cmd.kind == ipc::CommandKind::Ping);
    CHECK(ipc::parse_command("  QUERY  ", tags, cmd, error));
    CHECK(cmd.kind == ipc::CommandKind::Query);
    CHECK(ipc::parse_command("reload", tags, cmd, error));
    CHECK(cmd.kind == ipc::CommandKind::Reload);
    CHECK(ipc::parse_command("quit", tags, cmd, error));
    CHECK(cmd.kind == ipc::CommandKind::Quit);
    CHECK(ipc::parse_command("spawn foot --fullscreen", tags, cmd, error));
    CHECK(cmd.kind == ipc::CommandKind::Action);
    CHECK(cmd.action.kind == ActionKind::Spawn);
    CHECK(cmd.action.command == "foot --fullscreen");
    CHECK(ipc::parse_command("spawn env FOO=bar sh -c 'echo hi'", tags, cmd, error));
    CHECK(cmd.action.command == "env FOO=bar sh -c 'echo hi'");
}

TEST(bare_and_prefixed_actions) {
    const auto tags = default_tags();
    ipc::Command cmd;
    std::string error;
    CHECK(ipc::parse_command("focusstack next", tags, cmd, error));
    CHECK(cmd.action.kind == ActionKind::FocusStack);
    CHECK(cmd.action.step == Step::Next);
    CHECK(ipc::parse_command("action view 3", tags, cmd, error));
    CHECK(cmd.action.kind == ActionKind::View);
    CHECK_EQ(cmd.action.tag.mask, 4u);
    CHECK(ipc::parse_command("setlayout tile", tags, cmd, error));
    CHECK(cmd.action.kind == ActionKind::SetLayout);
    CHECK(cmd.action.layout == Layout::Tile);
    CHECK(!ipc::parse_command("setlayout spiral", tags, cmd, error));
    CHECK(ipc::parse_command("focusoutput left", tags, cmd, error));
    CHECK(cmd.action.use_direction);
    CHECK(cmd.action.direction == Direction::Left);
    CHECK(ipc::parse_command("focusoutput next", tags, cmd, error));
    CHECK(!cmd.action.use_direction);
    CHECK(cmd.action.step == Step::Next);
}

TEST(command_errors) {
    const auto tags = default_tags();
    ipc::Command cmd;
    std::string error;
    CHECK(!ipc::parse_command("", tags, cmd, error));
    CHECK(!error.empty());
    CHECK(!ipc::parse_command("   ", tags, cmd, error));
    CHECK(!ipc::parse_command("ping now", tags, cmd, error));
    CHECK(!ipc::parse_command("query windows", tags, cmd, error));
    CHECK(!ipc::parse_command("quit now", tags, cmd, error));
    CHECK(!ipc::parse_command("spawn", tags, cmd, error));
    CHECK(!ipc::parse_command("action", tags, cmd, error));
    CHECK(!ipc::parse_command("dance", tags, cmd, error));
    CHECK(!ipc::parse_command("view 99", tags, cmd, error));
    CHECK(!ipc::parse_command("setlayout banana", tags, cmd, error));
}

TEST(custom_tag_names_in_ipc) {
    const std::vector<std::string> tags = {"web", "code"};
    ipc::Command cmd;
    std::string error;
    CHECK(ipc::parse_command("view web", tags, cmd, error));
    CHECK_EQ(cmd.action.tag.mask, 1u);
    CHECK(ipc::parse_command("tag 2", tags, cmd, error));
    CHECK_EQ(cmd.action.tag.mask, 2u);
    CHECK(!ipc::parse_command("view 3", tags, cmd, error));
}

TEST(render_colour_conversion) {
    const auto black = render::to_float(Color{0, 0, 0, 255});
    const std::array<float, 4> expected_black{0.0f, 0.0f, 0.0f, 1.0f};
    CHECK(black == expected_black);
    const auto white = render::to_float(Color{255, 255, 255, 255});
    const std::array<float, 4> expected_white{1.0f, 1.0f, 1.0f, 1.0f};
    CHECK(white == expected_white);
    const auto mid = render::to_float(Color{128, 64, 32, 0});
    CHECK(mid[0] > 0.49f && mid[0] < 0.51f);
    CHECK(mid[3] == 0.0f);
}

TEST(border_colour_precedence) {
    AppearanceSettings appearance;
    appearance.color_focus = Color{1, 2, 3, 255};
    appearance.color_unfocus = Color{4, 5, 6, 255};
    appearance.color_urgent = Color{7, 8, 9, 255};
    CHECK(render::border_color(true, false, appearance) == appearance.color_focus);
    CHECK(render::border_color(false, false, appearance) == appearance.color_unfocus);
    CHECK(render::border_color(false, true, appearance) == appearance.color_urgent);
    CHECK(render::border_color(true, true, appearance) == appearance.color_focus);
}

TEST(border_geometry_expands) {
    const layout::Rect content{100, 50, 640, 480};
    CHECK(render::border_geometry(content, 0) == content);
    CHECK(render::border_geometry(content, 2) == layout::Rect({98, 48, 644, 484}));
    CHECK(render::border_geometry(content, -3) == content);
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
