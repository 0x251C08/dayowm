// render/render.h - pure rendering helpers (colours, border choice).
//
// The actual scene-graph work lives in core/server.cpp; this header holds
// the small pure decisions behind it so they can be unit tested without
// wlroots: colour conversion and which border colour a window gets.

#pragma once

#include <array>

#include "core/config.h"
#include "layout/layout.h"

namespace dayo::render {

// Convert an RGBA colour to the float[4] form wlroots scene rects expect.
std::array<float, 4> to_float(const Color& color);

// Border colour precedence: urgent (unfocused) beats unfocused; focused
// windows use the focus colour.
Color border_color(bool focused, bool urgent, const AppearanceSettings& appearance);

// Rectangle occupied by border + content for a content rect and border width.
layout::Rect border_geometry(const layout::Rect& content, int border_width);

}  // namespace dayo::render
