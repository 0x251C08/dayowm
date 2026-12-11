// render/render.cpp - see render.h.

#include "render/render.h"

#include <algorithm>

namespace dayo::render {

std::array<float, 4> to_float(const Color& color) {
    return {color.r / 255.0f, color.g / 255.0f, color.b / 255.0f, color.a / 255.0f};
}

Color border_color(bool focused, bool urgent, const AppearanceSettings& appearance) {
    if (urgent && !focused) {
        return appearance.color_urgent;
    }
    return focused ? appearance.color_focus : appearance.color_unfocus;
}

layout::Rect border_geometry(const layout::Rect& content, int border_width) {
    const int bw = std::max(0, border_width);
    return layout::Rect{content.x - bw, content.y - bw, content.w + 2 * bw, content.h + 2 * bw};
}

}  // namespace dayo::render
