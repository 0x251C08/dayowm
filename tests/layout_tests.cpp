// tests/layout_tests.cpp - invariant + exact-geometry tests for the tile engine.
// Dayo is tiling-only: master/stack is the sole layout.

#include "layout/layout.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace dayo;
using dayo::layout::Params;
using dayo::layout::Rect;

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
        const auto a_ = (actual); \
        const auto e_ = (expected); \
        if (!(a_ == e_)) { \
            std::ostringstream m_; \
            m_ << "CHECK_EQ(" #actual ", " #expected ") actual=" << a_ << " expected=" << e_; \
            fail(__FILE__, __LINE__, m_.str()); \
        } \
    } while (false)

std::vector<std::uint64_t> ids_up_to(int n) {
    std::vector<std::uint64_t> ids;
    for (int i = 1; i <= n; ++i) ids.push_back(static_cast<std::uint64_t>(i));
    return ids;
}

bool inside(const Rect& outer, const Rect& inner) {
    return inner.x >= outer.x && inner.y >= outer.y && inner.right() <= outer.right() &&
           inner.bottom() <= outer.bottom();
}

bool all_inside(const Rect& outer, const std::map<std::uint64_t, Rect>& rects) {
    for (const auto& [id, rect] : rects) {
        (void)id;
        if (!rect.empty() && !inside(outer, rect)) return false;
        if (rect.w < 0 || rect.h < 0) return false;
    }
    return true;
}

bool pairwise_non_overlapping(const std::map<std::uint64_t, Rect>& rects) {
    std::vector<Rect> values;
    for (const auto& [id, rect] : rects) {
        (void)id;
        values.push_back(rect);
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
        for (std::size_t j = i + 1; j < values.size(); ++j) {
            if (dayo::layout::overlaps(values[i], values[j])) return false;
        }
    }
    return true;
}

long long total_area(const std::map<std::uint64_t, Rect>& rects) {
    long long sum = 0;
    for (const auto& [id, rect] : rects) {
        (void)id;
        sum += static_cast<long long>(std::max(0, rect.w)) * std::max(0, rect.h);
    }
    return sum;
}

Params no_gaps() {
    Params p;
    p.mfact = 0.5;
    p.nmaster = 1;
    p.gaps_enabled = false;
    return p;
}

TEST(empty_and_single) {
    const Rect area{0, 0, 800, 600};
    CHECK(dayo::layout::arrange({}, area, no_gaps()).empty());
    const auto single = dayo::layout::arrange({7}, area, no_gaps());
    CHECK_EQ(single.size(), 1u);
    CHECK(single.at(7) == area);
    CHECK(dayo::layout::arrange({1, 2}, Rect{0, 0, 0, 0}, no_gaps()).empty());
    CHECK(dayo::layout::arrange({1}, Rect{5, 5, -10, 50}, no_gaps()).empty());
}

TEST(tile_exact_no_gaps) {
    const Rect area{0, 0, 1000, 800};
    const auto rects = dayo::layout::arrange(ids_up_to(3), area, no_gaps());
    CHECK_EQ(rects.size(), 3u);
    // mfact 0.5, one master: master 500x800, stack splits height in two.
    CHECK(rects.at(1) == Rect({0, 0, 500, 800}));
    CHECK(rects.at(2) == Rect({500, 0, 500, 400}));
    CHECK(rects.at(3) == Rect({500, 400, 500, 400}));
}

TEST(tile_remainder_distribution) {
    const Rect area{0, 0, 100, 101};
    Params p = no_gaps();
    p.nmaster = 0;  // single column of 3 over height 101 -> 34,34,33
    const auto rects = dayo::layout::arrange(ids_up_to(3), area, p);
    CHECK_EQ(rects.at(1).h, 34);
    CHECK_EQ(rects.at(2).h, 34);
    CHECK_EQ(rects.at(3).h, 33);
    CHECK_EQ(rects.at(3).y + rects.at(3).h, 101);
}

TEST(tile_gaps_and_offset) {
    const Rect area{100, 50, 1000, 800};
    Params p = no_gaps();
    p.gaps_enabled = true;
    p.gaps_outer = 10;
    p.gaps_inner = 6;
    const auto rects = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK(all_inside(area, rects));
    CHECK(pairwise_non_overlapping(rects));
    CHECK_EQ(rects.at(1).x, 110);
    CHECK_EQ(rects.at(1).y, 60);
    CHECK_EQ(rects.at(1).w + 6 + rects.at(2).w, 980);
}

TEST(smart_gaps_single_window) {
    const Rect area{0, 0, 800, 600};
    Params p = no_gaps();
    p.gaps_enabled = true;
    p.gaps_outer = 20;
    p.gaps_inner = 8;
    p.smart_gaps = true;
    const auto one = dayo::layout::arrange(ids_up_to(1), area, p);
    CHECK(one.at(1) == area);
    const auto two = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK(two.at(1).x == 20);
}

TEST(nmaster_edges) {
    const Rect area{0, 0, 1000, 800};
    Params p = no_gaps();
    p.nmaster = 0;
    auto rects = dayo::layout::arrange(ids_up_to(3), area, p);
    for (const auto& [id, rect] : rects) {
        (void)id;
        CHECK_EQ(rect.w, 1000);
    }
    p.nmaster = 99;  // more masters than windows: single column
    rects = dayo::layout::arrange(ids_up_to(3), area, p);
    for (const auto& [id, rect] : rects) {
        (void)id;
        CHECK_EQ(rect.w, 1000);
    }
    p.nmaster = -5;  // clamped to 0
    rects = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK_EQ(rects.at(1).w, 1000);
}

TEST(mfact_clamping) {
    const Rect area{0, 0, 1000, 800};
    Params p = no_gaps();
    p.mfact = 5.0;
    auto rects = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK(rects.at(1).w >= 900 && rects.at(1).w <= 960);
    p.mfact = -3.0;
    rects = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK(rects.at(1).w >= 40 && rects.at(1).w <= 60);
    p.mfact = std::nan("");
    rects = dayo::layout::arrange(ids_up_to(2), area, p);
    CHECK_EQ(rects.at(1).w, 550);
}

TEST(duplicate_ids_ignored) {
    const Rect area{0, 0, 400, 400};
    const auto rects = dayo::layout::arrange({1, 1, 2, 2, 3}, area, no_gaps());
    CHECK_EQ(rects.size(), 3u);
}

TEST(huge_gaps_degrade_safely) {
    const Rect area{0, 0, 100, 80};
    Params p = no_gaps();
    p.gaps_enabled = true;
    p.gaps_outer = 9999;
    p.gaps_inner = 9999;
    const auto rects = dayo::layout::arrange(ids_up_to(3), area, p);
    CHECK(all_inside(area, rects));
    CHECK(pairwise_non_overlapping(rects));
}

TEST(outer_gaps_cannot_starve_height) {
    // Regression: outer gaps shrank a 56px-high area to a 2px strip for
    // 11 stacked windows, producing zero-height rects. The gapless
    // fallback must kick in instead.
    Params p;
    p.mfact = 0.82;
    p.nmaster = 1;
    p.gaps_enabled = true;
    p.gaps_inner = 18;
    p.gaps_outer = 27;
    const Rect area{202, 345, 1876, 56};
    const auto rects = dayo::layout::arrange(ids_up_to(11), area, p);
    CHECK_EQ(rects.size(), 11u);
    CHECK(all_inside(area, rects));
    CHECK(pairwise_non_overlapping(rects));
    for (const auto& [id, rect] : rects) {
        (void)id;
        CHECK(rect.w > 0 && rect.h > 0);
    }
    // Same for the horizontal axis: narrow strip, many windows.
    const Rect tall{0, 0, 56, 1876};
    const auto wide_rects = dayo::layout::arrange(ids_up_to(11), tall, p);
    CHECK(all_inside(tall, wide_rects));
    for (const auto& [id, rect] : wide_rects) {
        (void)id;
        CHECK(rect.w > 0 && rect.h > 0);
    }
}

TEST(tiny_area_no_crash) {
    const Rect area{0, 0, 3, 2};
    const auto rects = dayo::layout::arrange(ids_up_to(9), area, no_gaps());
    CHECK(all_inside(area, rects));
    for (const auto& [id, rect] : rects) {
        (void)id;
        CHECK(rect.w >= 0 && rect.h >= 0);
    }
}

TEST(randomized_invariants) {
    std::mt19937_64 rng(0xDA70);
    for (int iteration = 0; iteration < 3000; ++iteration) {
        const int n = 1 + static_cast<int>(rng() % 12);
        const int w = 50 + static_cast<int>(rng() % 2000);
        const int h = 50 + static_cast<int>(rng() % 1200);
        const int ox = static_cast<int>(rng() % 500);
        const int oy = static_cast<int>(rng() % 500);
        Params p = no_gaps();
        p.mfact = 0.05 + static_cast<double>(rng() % 90) / 100.0;
        p.nmaster = static_cast<int>(rng() % 6);
        p.gaps_enabled = (rng() % 2) == 0;
        p.gaps_inner = static_cast<int>(rng() % 40);
        p.gaps_outer = static_cast<int>(rng() % 60);
        const Rect area{ox, oy, w, h};
        const auto rects = dayo::layout::arrange(ids_up_to(n), area, p);
        CHECK_EQ(rects.size(), static_cast<std::size_t>(n));
        CHECK(all_inside(area, rects));
        CHECK(pairwise_non_overlapping(rects));
        // Every window gets a positive size when the area is generous.
        for (const auto& [id, rect] : rects) {
            (void)id;
            CHECK(rect.w > 0 && rect.h > 0);
        }
        // With gaps disabled the tiles cover the whole area exactly.
        if (!p.gaps_enabled) {
            CHECK_EQ(total_area(rects), static_cast<long long>(w) * h);
        }
    }
}

TEST(helpers) {
    const Rect a{0, 0, 100, 100};
    const Rect b{100, 0, 100, 100};
    CHECK(!dayo::layout::overlaps(a, b));
    CHECK(dayo::layout::overlaps(a, Rect{50, 50, 10, 10}));
    CHECK(!dayo::layout::overlaps(a, Rect{0, 0, 0, 0}));
    CHECK(dayo::layout::contains(a, 0, 0));
    CHECK(dayo::layout::contains(a, 99, 99));
    CHECK(!dayo::layout::contains(a, 100, 100));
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
