#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdlib>

namespace slurm {

inline RECT flyoutBounds(const RECT& work, const RECT& screen, const RECT& anchor, bool anchored,
                         int desiredHeight, UINT dpi, int desiredWidth = 440) {
    const POINT point{anchor.left + (anchor.right - anchor.left) / 2,
                      anchor.top + (anchor.bottom - anchor.top) / 2};
    const LONG gap = MulDiv(10, dpi, 96);
    const LONG insetX = std::min(gap, (work.right - work.left - 1) / 2);
    const LONG insetY = std::min(gap, (work.bottom - work.top - 1) / 2);
    const LONG width = std::min<LONG>(MulDiv(desiredWidth, dpi, 96), work.right - work.left - insetX * 2);
    const LONG height = std::min<LONG>(MulDiv(desiredHeight, dpi, 96), work.bottom - work.top - insetY * 2);
    LONG x = point.x - width / 2;
    LONG y = std::min(work.bottom, anchor.top) - height - gap;
    const bool left = anchored && point.x < work.left;
    const bool right = anchored && point.x >= work.right;
    const bool top = anchored && point.y < work.top;
    const bool bottom = anchored && point.y >= work.bottom;
    // Overflow and auto-hidden taskbars can provide anchors inside the work area.
    const LONG distances[]{std::abs(point.x - work.left), std::abs(point.x - work.right),
                           std::abs(point.y - work.top), std::abs(point.y - work.bottom)};
    const auto nearest = std::min_element(distances, distances + 4) - distances;
    const bool inside = anchored && !(left || right || top || bottom);
    if (left || (inside && nearest == 0 && (work.left > screen.left || distances[0] < gap * 3))) {
        x = std::max(work.left, anchor.right) + gap;
        y = point.y - height / 2;
    } else if (right || (inside && nearest == 1 && (work.right < screen.right || distances[1] < gap * 3))) {
        x = std::min(work.right, anchor.left) - width - gap;
        y = point.y - height / 2;
    } else if (top || (inside && nearest == 2 && (work.top > screen.top || distances[2] < gap * 3))) {
        y = std::max(work.top, anchor.bottom) + gap;
    }
    x = std::clamp(x, work.left + insetX, work.right - width - insetX);
    y = std::clamp(y, work.top + insetY, work.bottom - height - insetY);
    return {x, y, x + width, y + height};
}

} // namespace slurm
