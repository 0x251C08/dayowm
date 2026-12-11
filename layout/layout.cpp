// layout/layout.cpp - tile (master/stack) geometry. See layout.h.

#include "layout/layout.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace dayo::layout {
namespace {

double clamp_mfact(double value) {
    if (!std::isfinite(value)) {
        return 0.55;
    }
    return std::clamp(value, 0.05, 0.95);
}

// Shrink `area` by `gap` on every side, never producing negative sizes.
Rect shrink(const Rect& area, int gap) {
    if (gap <= 0 || area.empty()) {
        return area;
    }
    const int gx = std::min(gap, std::max(0, area.w / 2));
    const int gy = std::min(gap, std::max(0, area.h / 2));
    return Rect{area.x + gx, area.y + gy, std::max(0, area.w - 2 * gx),
                std::max(0, area.h - 2 * gy)};
}

// Split [start, start+total) into `count` segments separated by `gap`.
// Returns (offset, size) pairs relative to `start`. Remainder pixels go to
// the earliest segments. If the total is too small, later segments may be
// zero-size but never negative and never escape the range.
std::vector<std::pair<int, int>> split_range(int total, int count, int gap) {
    std::vector<std::pair<int, int>> result;
    if (count <= 0) {
        return result;
    }
    if (total <= 0) {
        for (int i = 0; i < count; ++i) {
            result.emplace_back(0, 0);
        }
        return result;
    }
    // Reduce the gap until every segment can get at least one pixel when
    // total >= count; beyond that zero-size tails are unavoidable.
    int effective_gap = std::max(0, gap);
    while (count > 1 && total - effective_gap * (count - 1) < count && effective_gap > 0) {
        --effective_gap;
    }
    const int available = std::max(0, total - effective_gap * (count - 1));
    const int base = available / count;
    const int remainder = available % count;
    int offset = 0;
    for (int i = 0; i < count; ++i) {
        const int size = base + (i < remainder ? 1 : 0);
        result.emplace_back(offset, size);
        offset += size + effective_gap;
    }
    return result;
}

// Split `area` into a vertical arrangement of `count` cells (stacked).
std::vector<Rect> column_cells(const Rect& area, int count, int gap) {
    std::vector<Rect> cells;
    for (const auto& [offset, size] : split_range(area.h, count, gap)) {
        cells.push_back(Rect{area.x, area.y + offset, area.w, size});
    }
    return cells;
}

void assign(std::map<std::uint64_t, Rect>& out, const std::vector<std::uint64_t>& ids,
            std::size_t begin, const std::vector<Rect>& cells) {
    for (std::size_t i = 0; i < cells.size() && begin + i < ids.size(); ++i) {
        out[ids[begin + i]] = cells[i];
    }
}

int effective_master_count(int nmaster, int total) {
    return std::clamp(nmaster, 0, total);
}

// Master width in pixels for a master/stack split of `width`.
int master_width(int width, double mfact) {
    if (width <= 1) {
        return width;
    }
    const int master = static_cast<int>(std::lround(static_cast<double>(width) * clamp_mfact(mfact)));
    return std::clamp(master, 1, width - 1);
}

void arrange_tile(const std::vector<std::uint64_t>& ids, const Rect& area, const Params& params,
                  std::map<std::uint64_t, Rect>& out) {
    const int total = static_cast<int>(ids.size());
    const int masters = effective_master_count(params.nmaster, total);
    if (masters == 0 || masters == total) {
        assign(out, ids, 0, column_cells(area, total, params.gaps_inner));
        return;
    }
    const int mw = master_width(area.w, params.mfact);
    const int gap = params.gaps_inner;
    const Rect master_area{area.x, area.y, mw, area.h};
    const int stack_x = area.x + mw + std::min(gap, std::max(0, area.w - mw - 1));
    const Rect stack_area{stack_x, area.y, std::max(0, area.right() - stack_x), area.h};
    // If the stack area collapsed (tiny width), give the stack the remainder.
    const Rect stack_fixed =
        stack_area.w > 0 ? stack_area : Rect{area.x + mw, area.y, std::max(0, area.w - mw), area.h};
    assign(out, ids, 0, column_cells(master_area, masters, gap));
    assign(out, ids, static_cast<std::size_t>(masters),
           column_cells(stack_fixed, total - masters, gap));
}

}  // namespace

bool contains(const Rect& rect, int x, int y) {
    return x >= rect.x && x < rect.right() && y >= rect.y && y < rect.bottom();
}

bool overlaps(const Rect& a, const Rect& b) {
    if (a.empty() || b.empty()) {
        return false;
    }
    return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}

std::map<std::uint64_t, Rect> arrange(const std::vector<std::uint64_t>& ids_in,
                                      const Rect& usable, const Params& params) {
    std::map<std::uint64_t, Rect> out;
    // Deduplicate, preserving order.
    std::vector<std::uint64_t> ids;
    std::set<std::uint64_t> seen;
    for (const std::uint64_t id : ids_in) {
        if (seen.insert(id).second) {
            ids.push_back(id);
        }
    }
    if (ids.empty() || usable.empty()) {
        return out;
    }

    int outer = params.gaps_enabled ? std::max(0, params.gaps_outer) : 0;
    int inner = params.gaps_enabled ? std::max(0, params.gaps_inner) : 0;
    if (params.smart_gaps && ids.size() == 1) {
        outer = 0;
        inner = 0;
    }
    Params effective = params;
    effective.gaps_inner = inner;
    const Rect area = shrink(usable, outer);
    // Shrink the inner gap when it would starve windows of pixels: with
    // n windows along an axis of length L, need L - gap*(n-1) >= n.
    if (ids.size() > 1) {
        const int n = static_cast<int>(ids.size());
        while (inner > 0 && (area.w - inner * (n - 1) < n || area.h - inner * (n - 1) < n)) {
            --inner;
        }
        effective.gaps_inner = inner;
    }
    const bool starved =
        area.empty() ||
        (params.gaps_enabled &&
         (area.w < static_cast<int>(ids.size()) || area.h < static_cast<int>(ids.size())));
    if (starved) {
        // Gaps ate the whole area (or left it too small for one pixel per
        // window): retry once without any gaps so windows still get
        // distinguishable rectangles inside the usable area.
        Params no_gaps = params;
        no_gaps.gaps_inner = 0;
        no_gaps.gaps_outer = 0;
        no_gaps.gaps_enabled = false;
        no_gaps.smart_gaps = false;
        return arrange(ids_in, usable, no_gaps);
    }

    arrange_tile(ids, area, effective, out);
    return out;
}

}  // namespace dayo::layout
