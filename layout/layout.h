// layout/layout.h - pure tiling geometry engine (tile / master-stack only).
//
// Given an ordered list of window ids and a usable area, compute a
// rectangle (content area, excluding borders) for every window: masters
// in a left column, stack windows in a right column. This header has no
// wlroots or Wayland dependency so the geometry can be unit tested
// exhaustively, including degenerate sizes.
//
// Invariants guaranteed for a non-empty usable area:
//   * every returned rectangle lies inside the usable area,
//   * rectangles do not overlap,
//   * rectangles cover the usable area minus the configured gaps,
//   * sizes are >= 1 whenever the area is large enough to give every
//     window at least one pixel; absurd tiny areas degrade to 0-size
//     rectangles instead of crashing or escaping the bounds.

#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "core/config.h"

namespace dayo::layout {

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    friend bool operator==(const Rect&, const Rect&) = default;

    [[nodiscard]] bool empty() const { return w <= 0 || h <= 0; }
    [[nodiscard]] int right() const { return x + w; }
    [[nodiscard]] int bottom() const { return y + h; }
};

struct Params {
    double mfact = 0.55;   // master area fraction, clamped to [0.05, 0.95] here
    int nmaster = 1;       // number of master windows, clamped to >= 0
    int gaps_inner = 4;    // gap between windows
    int gaps_outer = 8;    // gap between windows and the usable-area edge
    bool gaps_enabled = true;
    bool smart_gaps = false;  // a single tiled window gets no gaps
};

// Compute master/stack rectangles for `ids` (in layout order) inside
// `usable`. `ids` must not contain duplicates; duplicates are ignored
// after the first.
std::map<std::uint64_t, Rect> arrange(const std::vector<std::uint64_t>& ids,
                                      const Rect& usable, const Params& params);

// Geometry helpers (also used by the directional-focus logic in core/wm).
bool contains(const Rect& rect, int x, int y);
bool overlaps(const Rect& a, const Rect& b);

}  // namespace dayo::layout
