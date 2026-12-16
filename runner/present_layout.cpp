#include "present_layout.h"

#include <retro_presentation/layout.hpp>

#include <climits>

extern "C" SaturnPresentRect saturn_present_layout(int drawable_width, int drawable_height,
                                                   unsigned picture_width, unsigned native_width)
{
    if (!picture_width || !native_width || picture_width > INT_MAX / 4 || native_width > INT_MAX / 3)
        return SaturnPresentRect{};
    const auto layout = retro::presentation::compute_adaptive_presentation_layout(
        drawable_width, drawable_height, 4 * static_cast<int>(picture_width), 3 * static_cast<int>(native_width));
    return SaturnPresentRect{layout.x, layout.y, layout.width, layout.height};
}
