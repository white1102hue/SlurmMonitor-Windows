#pragma once

#include <windows.h>
#include <string_view>

namespace slurm::theme {

struct Palette {
    COLORREF canvas, paper, surfaceAlt, border, line, ink, body, muted, blue, blueTint;
    COLORREF hover, pressed, onAccent, green, amber, red;
};

inline constexpr Palette light{
    RGB(245, 245, 245), RGB(255, 255, 255), RGB(250, 250, 250), RGB(213, 213, 213),
    RGB(232, 232, 232), RGB(27, 27, 27), RGB(48, 48, 48), RGB(94, 94, 94), RGB(0, 95, 184),
    RGB(229, 241, 251), RGB(236, 236, 236), RGB(224, 224, 224), RGB(255, 255, 255),
    RGB(20, 107, 61), RGB(139, 85, 0), RGB(173, 37, 52)
};
inline constexpr Palette dark{
    RGB(32, 32, 32), RGB(42, 42, 42), RGB(46, 46, 46), RGB(80, 80, 80),
    RGB(58, 58, 58), RGB(249, 249, 249), RGB(232, 232, 232), RGB(180, 180, 180), RGB(124, 200, 255),
    RGB(42, 65, 83), RGB(65, 65, 65), RGB(77, 77, 77), RGB(20, 20, 20),
    RGB(117, 216, 156), RGB(243, 187, 105), RGB(255, 146, 153)
};

inline Palette colors = light;
inline bool darkMode = false;
inline const auto& canvas = colors.canvas;
inline const auto& paper = colors.paper;
inline const auto& surfaceAlt = colors.surfaceAlt;
inline const auto& border = colors.border;
inline const auto& line = colors.line;
inline const auto& ink = colors.ink;
inline const auto& body = colors.body;
inline const auto& muted = colors.muted;
inline const auto& blue = colors.blue;
inline const auto& blueTint = colors.blueTint;
inline const auto& green = colors.green;
inline const auto& amber = colors.amber;
inline const auto& red = colors.red;

struct FlyoutPalette {
    COLORREF tint, solid, detail;
    BYTE tintOpacity, cardOpacity, hoverOpacity;
};

inline FlyoutPalette flyoutPalette() {
    if (darkMode) return {RGB(24, 26, 31), RGB(28, 30, 36), RGB(205, 210, 220), 210, 215, 235};
    return {RGB(255, 255, 255), RGB(255, 255, 255), RGB(90, 96, 108), 220, 235, 250};
}

void reload();
bool transparencyEnabled();
COLORREF blend(COLORREF base, COLORREF tint, int percent);
COLORREF jobColor(std::wstring_view state);
void drawDialogButton(const DRAWITEMSTRUCT& item);
void styleDialog(HWND window, UINT message, LPARAM setting);
void styleList(HWND window);
void trackButton(HWND window);
bool buttonHovered(HWND window);
INT_PTR dialogBackground(UINT message, WPARAM device, LPARAM child);

} // namespace slurm::theme
