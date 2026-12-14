#include "app.h"
#include "theme.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <new>
#include <utility>
#include <vector>

namespace slurm {
namespace {

using namespace theme;

constexpr int margin = 24, tabsTop = 148, tableTop = 190;

class Paint {
public:
    Paint(HDC device, RECT area, UINT dpi, const Fonts* fonts, bool glass = false)
        : device_(device), dc_(device), area_(area), dpi_(dpi), fonts_(fonts) {
        // 仅在 DIB、像素和后台 DC 全部可用后启用玻璃合成。
        const auto w = static_cast<long long>(area.right) - area.left;
        const auto h = static_cast<long long>(area.bottom) - area.top;
        if (!device || w <= 0 || h <= 0 || w > 32768 || h > 32768 || w * h > 33554432) return;
        if (glass) {
            // Allocate the backing pixels before acquiring any GDI resources.
            try {
                glassPixels_.resize(static_cast<size_t>(area.right - area.left) * (area.bottom - area.top));
            } catch (...) {
                glass = false;
            }
        }
        buffer_ = CreateCompatibleDC(device);
        if (buffer_) {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = area.right - area.left;
            info.bmiHeader.biHeight = area.top - area.bottom;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            void* bits = nullptr;
            bitmap_ = CreateDIBSection(device, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            pixels_ = static_cast<std::uint32_t*>(bits);
            if (!bitmap_) {
                pixels_ = nullptr;
                glass_ = false;
                bitmap_ = CreateCompatibleBitmap(device, area.right - area.left, area.bottom - area.top);
            }
            if (bitmap_) {
                old_ = SelectObject(buffer_, bitmap_);
                if (!old_ || old_ == HGDI_ERROR) {
                    DeleteObject(bitmap_);
                    bitmap_ = nullptr;
                    pixels_ = nullptr;
                    glass_ = false;
                    return;
                }
                dc_ = buffer_;
                glass_ = glass && pixels_ && glassPixels_.size() == static_cast<size_t>(w * h);
                SetViewportOrgEx(dc_, -area.left, -area.top, nullptr);
            }
        }
    }
    ~Paint() {
        if (bitmap_) {
            if (pixels_ && glass_) {
                GdiFlush();
                std::copy(glassPixels_.begin(), glassPixels_.end(), pixels_);
            }
            BitBlt(device_, area_.left, area_.top, area_.right - area_.left, area_.bottom - area_.top,
                   dc_, area_.left, area_.top, SRCCOPY);
            SelectObject(dc_, old_);
            DeleteObject(bitmap_);
        }
        if (buffer_) DeleteDC(buffer_);
    }
    Paint(const Paint&) = delete;
    Paint& operator=(const Paint&) = delete;
    bool glass() const { return glass_; }

    void fillPixels(RECT box, COLORREF color, BYTE opacity = 255) {
        if (glass()) shade(clipped(box), color, opacity, false);
        else fillGdi(box, color);
    }
    void fill(int x, int y, int w, int h, COLORREF color, BYTE opacity = 255) {
        fillPixels(rectangle(x, y, w, h), color, opacity);
    }
    void box(int x, int y, int w, int h, COLORREF color, COLORREF edge, int radius = 10,
             BYTE opacity = 255, BYTE edgeOpacity = 255) {
        if (w <= 0 || h <= 0) return;
        const auto rect = rectangle(x, y, w, h);
        if (!glass()) {
            roundRect(rect, radius, color, edge, true, color != edge);
            return;
        }
        draw(rect, color, opacity, [&](COLORREF mask) { roundRect(rect, radius, mask, mask, true, false); });
        if (color != edge || opacity != edgeOpacity) outline(rect, radius, edge, edgeOpacity);
    }
    void outline(RECT rect, int radius, COLORREF color, BYTE opacity = 255) {
        draw(rect, color, opacity, [&](COLORREF mask) { roundRect(rect, radius, mask, mask, false, true); });
    }
    void dot(int x, int y, COLORREF color, int size = 7) {
        const auto r = rectangle(x, y, size, size);
        draw(r, color, 255, [&](COLORREF mask) {
            const auto oldPen = SelectObject(dc_, GetStockObject(NULL_PEN));
            const auto oldBrush = SelectObject(dc_, GetStockObject(DC_BRUSH));
            SetDCBrushColor(dc_, mask);
            Ellipse(dc_, r.left, r.top, r.right, r.bottom);
            SelectObject(dc_, oldBrush);
            SelectObject(dc_, oldPen);
        });
    }
    void text(int x, int y, int w, int h, std::wstring_view value, Font font, COLORREF color,
              UINT flags = DT_LEFT) {
        textPixels(rectangle(x, y, w, h), value, fonts_->get(font, value), color, flags);
    }
    int textWidth(std::wstring_view value, Font font) {
        const auto handle = fonts_->get(font, value);
        const auto old = handle ? SelectObject(dc_, handle) : nullptr;
        SIZE size{};
        GetTextExtentPoint32W(dc_, value.data(), static_cast<int>(value.size()), &size);
        if (old && old != HGDI_ERROR) SelectObject(dc_, old);
        return logical(size.cx, dpi_) + 1;
    }
    void textPixels(RECT rect, std::wstring_view value, HFONT font, COLORREF color, UINT flags) {
        if (rect.right <= rect.left || rect.bottom <= rect.top || value.empty()) return;
        draw(rect, color, 255, [&](COLORREF mask) {
            const auto old = font ? SelectObject(dc_, font) : nullptr;
            SetTextColor(dc_, mask);
            SetBkMode(dc_, TRANSPARENT);
            DrawTextW(dc_, value.data(), static_cast<int>(value.size()), &rect,
                      flags | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
            if (old) SelectObject(dc_, old);
        });
    }
    void focus(int x, int y, int w, int h) {
        outline(rectangle(x, y, w, h), 6, blue);
    }
    void stroke(int x, int y, int toX, int toY, COLORREF color, int style = PS_SOLID) {
        const auto width = style == PS_SOLID ? std::max(1, scaled(1, dpi_)) : 1;
        const POINT start{scaled(x, dpi_), scaled(y, dpi_)}, end{scaled(toX, dpi_), scaled(toY, dpi_)};
        const RECT bounds{std::min(start.x, end.x) - width, std::min(start.y, end.y) - width,
                          std::max(start.x, end.x) + width, std::max(start.y, end.y) + width};
        draw(bounds, color, 255, [&](COLORREF mask) {
            const auto pen = CreatePen(style, width, mask);
            if (!pen) return;
            const auto previous = SelectObject(dc_, pen);
            if (previous && previous != HGDI_ERROR) {
                MoveToEx(dc_, start.x, start.y, nullptr);
                LineTo(dc_, end.x, end.y);
                SelectObject(dc_, previous);
            }
            DeleteObject(pen);
        });
    }
    void polyline(std::span<POINT> points, COLORREF color) {
        if (!dc_ || points.size() < 2 || points.size() > INT_MAX || IsRectEmpty(&area_)) return;
        const auto pen = CreatePen(PS_SOLID, std::max(1, scaled(2, dpi_)), color);
        if (!pen) return;
        const auto old = SelectObject(dc_, pen);
        if (old && old != HGDI_ERROR) {
            for (auto& point : points) point = {scaled(point.x, dpi_), scaled(point.y, dpi_)};
            Polyline(dc_, points.data(), static_cast<int>(points.size()));
            SelectObject(dc_, old);
        }
        DeleteObject(pen);
    }
    void aaPolyline(std::span<const std::pair<float, float>> points, COLORREF color, float strokeWidth, RECT clipRect) {
        // 排除空裁剪区、非有限坐标和转换为整数会溢出的输入。
        if (!dc_ || points.size() < 2 || points.size() > INT_MAX || IsRectEmpty(&area_) ||
            IsRectEmpty(&clipRect) || !(strokeWidth > 0 && strokeWidth < 65536)) return;
        for (const auto& [x, y] : points)
            if (!(std::abs(x) < 1e8f && std::abs(y) < 1e8f)) return;
        if (!pixels_) {
            std::vector<POINT> fallback;
            try { fallback.reserve(points.size()); } catch (...) { return; }
            for (const auto& [fx, fy] : points) {
                fallback.push_back({static_cast<LONG>(std::lround(fx)), static_cast<LONG>(std::lround(fy))});
            }
            const auto pen = CreatePen(PS_SOLID, std::max(1, static_cast<int>(std::lround(strokeWidth))), color);
            if (pen) {
                const auto old = SelectObject(dc_, pen);
                if (old && old != HGDI_ERROR) {
                    Polyline(dc_, fallback.data(), static_cast<int>(fallback.size()));
                    SelectObject(dc_, old);
                }
                DeleteObject(pen);
            }
            return;
        }
        RECT bound{};
        if (!IntersectRect(&bound, &clipRect, &area_) || IsRectEmpty(&bound)) return;
        GdiFlush();

        float minPx = points[0].first, maxPx = points[0].first;
        float minPy = points[0].second, maxPy = points[0].second;
        for (const auto& [fx, fy] : points) {
            minPx = std::min(minPx, fx);
            maxPx = std::max(maxPx, fx);
            minPy = std::min(minPy, fy);
            maxPy = std::max(maxPy, fy);
        }
        const float halfW = strokeWidth * 0.5f;
        const float pad = halfW + 1.5f;
        const int minX = std::max<int>(bound.left, static_cast<int>(std::floor(minPx - pad)));
        const int maxX = std::min<int>(bound.right, static_cast<int>(std::ceil(maxPx + pad)));
        const int minY = std::max<int>(bound.top, static_cast<int>(std::floor(minPy - pad)));
        const int maxY = std::min<int>(bound.bottom, static_cast<int>(std::ceil(maxPy + pad)));
        if (maxX <= minX || maxY <= minY) return;

        const int boxW = maxX - minX;
        std::vector<std::uint8_t> cov;
        try { cov.resize(static_cast<size_t>(boxW) * (maxY - minY)); }
        catch (...) { return; }
        for (size_t i = 1; i < points.size(); ++i) {
            const float ax = points[i - 1].first, ay = points[i - 1].second;
            const float bx = points[i].first, by = points[i].second;
            const int sMinX = std::max(minX, static_cast<int>(std::floor(std::min(ax, bx) - pad)));
            const int sMaxX = std::min(maxX, static_cast<int>(std::ceil(std::max(ax, bx) + pad)));
            const int sMinY = std::max(minY, static_cast<int>(std::floor(std::min(ay, by) - pad)));
            const int sMaxY = std::min(maxY, static_cast<int>(std::ceil(std::max(ay, by) + pad)));
            const float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
            for (int y = sMinY; y < sMaxY; ++y) {
                auto* covRow = cov.data() + static_cast<size_t>(y - minY) * boxW;
                const float py = static_cast<float>(y) + 0.5f - ay;
                for (int x = sMinX; x < sMaxX; ++x) {
                    const float px = static_cast<float>(x) + 0.5f - ax;
                    const float t = len2 > 1e-6f ? std::clamp((px * dx + py * dy) / len2, 0.0f, 1.0f) : 0.0f;
                    const float dist = std::hypot(px - t * dx, py - t * dy);
                    const float alpha = std::clamp(halfW + 0.65f - dist, 0.0f, 1.0f);
                    const auto q = static_cast<std::uint8_t>(std::lround(alpha * 255.0f));
                    auto& cell = covRow[x - minX];
                    if (q > cell) cell = q;
                }
            }
        }

        const unsigned r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
        const int stride = area_.right - area_.left;
        for (int y = minY; y < maxY; ++y) {
            auto* dstRow = pixels_ + static_cast<size_t>(y - area_.top) * stride + (minX - area_.left);
            const auto* covRow = cov.data() + static_cast<size_t>(y - minY) * boxW;
            for (int x = 0; x < boxW; ++x) {
                const unsigned a = covRow[x];
                if (!a) continue;
                const auto dst = dstRow[x];
                const unsigned inv = 255u - a;
                const unsigned outR = (r * a + ((dst >> 16) & 255u) * inv + 127u) / 255u;
                const unsigned outG = (g * a + ((dst >> 8) & 255u) * inv + 127u) / 255u;
                const unsigned outB = (b * a + (dst & 255u) * inv + 127u) / 255u;
                dstRow[x] = 0xFF000000u | (outR << 16) | (outG << 8) | outB;
            }
        }
    }
    void aaDot(float cx, float cy, float radius, COLORREF color, RECT clipRect) {
        if (!dc_ || IsRectEmpty(&area_) || IsRectEmpty(&clipRect) ||
            !(radius > 0 && radius < 65536 && std::abs(cx) < 1e8f && std::abs(cy) < 1e8f)) return;
        if (!pixels_) {
            const auto rx = static_cast<int>(std::lround(cx - radius));
            const auto ry = static_cast<int>(std::lround(cy - radius));
            const int d = std::max(1, static_cast<int>(std::lround(radius * 2.0f)));
            const auto oldPen = SelectObject(dc_, GetStockObject(NULL_PEN));
            const auto oldBrush = SelectObject(dc_, GetStockObject(DC_BRUSH));
            SetDCBrushColor(dc_, color);
            Ellipse(dc_, rx, ry, rx + d, ry + d);
            SelectObject(dc_, oldBrush);
            SelectObject(dc_, oldPen);
            return;
        }
        RECT bound{};
        if (!IntersectRect(&bound, &clipRect, &area_) || IsRectEmpty(&bound)) return;
        GdiFlush();
        const float pad = radius + 1.5f;
        const int minX = std::max<int>(bound.left, static_cast<int>(std::floor(cx - pad)));
        const int maxX = std::min<int>(bound.right, static_cast<int>(std::ceil(cx + pad)));
        const int minY = std::max<int>(bound.top, static_cast<int>(std::floor(cy - pad)));
        const int maxY = std::min<int>(bound.bottom, static_cast<int>(std::ceil(cy + pad)));
        if (maxX <= minX || maxY <= minY) return;

        const unsigned r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
        const int stride = area_.right - area_.left;
        for (int y = minY; y < maxY; ++y) {
            auto* dstRow = pixels_ + static_cast<size_t>(y - area_.top) * stride;
            const float dy = static_cast<float>(y) + 0.5f - cy;
            for (int x = minX; x < maxX; ++x) {
                const float dist = std::hypot(static_cast<float>(x) + 0.5f - cx, dy);
                const float alpha = std::clamp(radius + 0.6f - dist, 0.0f, 1.0f);
                const unsigned a = static_cast<unsigned>(std::lround(alpha * 255.0f));
                if (!a) continue;
                auto& cell = dstRow[x - area_.left];
                const auto dst = cell;
                const unsigned inv = 255u - a;
                const unsigned outR = (r * a + ((dst >> 16) & 255u) * inv + 127u) / 255u;
                const unsigned outG = (g * a + ((dst >> 8) & 255u) * inv + 127u) / 255u;
                const unsigned outB = (b * a + (dst & 255u) * inv + 127u) / 255u;
                cell = 0xFF000000u | (outR << 16) | (outG << 8) | outB;
            }
        }
    }
    int clip(RECT rect) {
        const int previous = SaveDC(dc_);
        if (previous) IntersectClipRect(dc_, rect.left, rect.top, rect.right, rect.bottom);
        return previous;
    }
    void restore(int previous) {
        if (previous) RestoreDC(dc_, previous);
    }
private:
    void fillGdi(RECT box, COLORREF color) {
        SetDCBrushColor(dc_, color);
        FillRect(dc_, &box, reinterpret_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }
    void roundRect(RECT rect, int radius, COLORREF color, COLORREF edge, bool fill, bool outline) {
        const auto oldPen = SelectObject(dc_, GetStockObject(outline ? DC_PEN : NULL_PEN));
        const auto oldBrush = SelectObject(dc_, GetStockObject(fill ? DC_BRUSH : NULL_BRUSH));
        SetDCPenColor(dc_, edge);
        SetDCBrushColor(dc_, color);
        const auto arc = scaled(radius, dpi_);
        RoundRect(dc_, rect.left, rect.top, rect.right, rect.bottom, arc, arc);
        SelectObject(dc_, oldBrush);
        SelectObject(dc_, oldPen);
    }
    RECT clipped(RECT rect) const {
        RECT bounds{}, clipBox{};
        GetClipBox(dc_, &clipBox);
        IntersectRect(&bounds, &rect, &area_);
        IntersectRect(&bounds, &bounds, &clipBox);
        return bounds;
    }
    template <typename Draw>
    void draw(RECT rect, COLORREF color, BYTE opacity, Draw&& drawGdi) {
        if (!glass()) {
            drawGdi(color);
            return;
        }
        rect = clipped(rect);
        if (IsRectEmpty(&rect) || !opacity) return;
        // GDI supplies glyph/shape coverage. Keep the composited alpha in a separate buffer.
        fillGdi(rect, RGB(0, 0, 0));
        drawGdi(RGB(255, 255, 255));
        GdiFlush();
        shade(rect, color, opacity, true);
    }
    void shade(RECT rect, COLORREF color, BYTE opacity, bool masked) {
        if (!glass_ || !pixels_ || !opacity || !IntersectRect(&rect, &rect, &area_)) return;
        const int stride = area_.right - area_.left;
        const auto r = GetRValue(color), g = GetGValue(color), b = GetBValue(color);
        for (LONG y = rect.top; y < rect.bottom; ++y) {
            auto i = static_cast<size_t>(y - area_.top) * stride + (rect.left - area_.left);
            for (LONG x = rect.left; x < rect.right; ++x, ++i) {
                const auto px = pixels_[i];
                const auto cov = (((px >> 16) & 255u) + ((px >> 8) & 255u) + (px & 255u) + 1u) / 3u;
                const auto alpha = masked ? (cov * opacity + 127) / 255 : opacity;
                if (!alpha) continue;
                const auto dst = glassPixels_[i], remaining = 255 - alpha;
                const auto channel = [&](unsigned source, unsigned shift) {
                    return (source * alpha + ((dst >> shift) & 255u) * remaining + 127) / 255;
                };
                glassPixels_[i] = (channel(255, 24) << 24) | (channel(r, 16) << 16) |
                                  (channel(g, 8) << 8) | channel(b, 0);
            }
        }
    }
    RECT rectangle(int x, int y, int w, int h) const {
        return {scaled(x, dpi_), scaled(y, dpi_), scaled(x + w, dpi_), scaled(y + h, dpi_)};
    }
    HDC device_, dc_, buffer_ = nullptr;
    HBITMAP bitmap_ = nullptr;
    HGDIOBJ old_ = nullptr;
    std::uint32_t* pixels_ = nullptr;
    std::vector<std::uint32_t> glassPixels_;
    RECT area_;
    UINT dpi_;
    const Fonts* fonts_;
    bool glass_ = false;
};

COLORREF statusColor(const Config& config, const Overview& overview, bool demo) {
    if (config.paused) return amber;
    if (demo) return blue;
    if (overview.issues) return red;
    if (overview.partial) return amber;
    return overview.online ? green : muted;
}

std::wstring nodeTally(const Overview& overview) {
    if (!overview.totalNodes) return L"—";
    return std::to_wstring(overview.idleNodes) + L" / " + std::to_wstring(overview.totalNodes);
}

std::wstring nodeStatus(const ServerNodes& nodes) {
    if (!nodes.error.empty()) return L"采集异常";
    if (!nodes.partitionsSampled) return L"待采集";
    if (!nodes.hasPartitions) return L"无数据";
    return std::to_wstring(nodes.idleNodes) + L" / " + std::to_wstring(nodes.totalNodes);
}

void flyoutPanel(Paint& p, RECT rect, const FlyoutPalette& material, bool accentAcrylic) {
    if (p.glass()) p.fillPixels(rect, material.tint, accentAcrylic ? 0 : material.tintOpacity);
    else p.fillPixels(rect, material.solid);
}

void drawProgressBar(Paint& p, int x, int y, int width, int height, double progress,
                     bool refreshing, COLORREF statusCol, ULONGLONG startedAt) {
    if (width <= 0 || height <= 0) return;
    const auto track = darkMode ? RGB(52, 56, 66) : RGB(229, 233, 240);
    p.box(x, y, width, height, track, track, height);
    const int fillW = std::clamp(static_cast<int>(std::lround(width * progress)), 0, width);
    if (fillW <= 0) return;
    const auto fill = refreshing ? blue : statusCol;
    p.box(x, y, fillW, height, fill, fill, height);
    if (refreshing && fillW >= 12) {
        const int pulseW = std::clamp(fillW / 3, 10, 48);
        const int elapsed = static_cast<int>((GetTickCount64() - startedAt) / 20);
        const int span = fillW + pulseW;
        const int offset = (elapsed % span) - pulseW;
        const int px = std::max(x, x + offset);
        const int pw = std::min(x + fillW, x + offset + pulseW) - px;
        if (pw > 0) {
            const auto hi = theme::blend(blue, RGB(255, 255, 255), darkMode ? 45 : 55);
            p.box(px, y, pw, height, hi, hi, height);
        }
    }
}

constexpr wchar_t personalizeKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";

} // namespace

int scaled(int value, UINT dpi) { return MulDiv(value, dpi, 96); }
int logical(int value, UINT dpi) { return MulDiv(value, 96, dpi ? dpi : 96); }

COLORREF theme::blend(COLORREF base, COLORREF tint, int percent) {
    const auto mix = [percent](int from, int to) { return (from * (100 - percent) + to * percent) / 100; };
    return RGB(mix(GetRValue(base), GetRValue(tint)), mix(GetGValue(base), GetGValue(tint)),
               mix(GetBValue(base), GetBValue(tint)));
}

void theme::reload() {
    DWORD lightTheme = 1, size = sizeof(lightTheme);
    RegGetValueW(HKEY_CURRENT_USER, personalizeKey, L"AppsUseLightTheme", RRF_RT_REG_DWORD,
                 nullptr, &lightTheme, &size);
    darkMode = lightTheme == 0;
    colors = darkMode ? dark : light;
    DWORD argb = 0;
    BOOL opaque = FALSE;
    if (SUCCEEDED(DwmGetColorizationColor(&argb, &opaque))) {
        const auto accent = RGB((argb >> 16) & 255, (argb >> 8) & 255, argb & 255);
        colors.blue = blend(colors.blue, accent, 45);
        const auto luminance = [](COLORREF color) {
            const auto channel = [](int byte) {
                const double linear = byte / 255.0;
                return linear <= 0.04045 ? linear / 12.92 : std::pow((linear + 0.055) / 1.055, 2.4);
            };
            return 0.2126 * channel(GetRValue(color)) + 0.7152 * channel(GetGValue(color)) +
                   0.0722 * channel(GetBValue(color));
        };
        const auto contrast = [&](COLORREF color) {
            const auto a = luminance(color), b = luminance(colors.onAccent);
            return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
        };
        while (contrast(colors.blue) < 4.7) colors.blue = blend(colors.blue, darkMode ? RGB(255,255,255) : 0, 12);
        colors.blueTint = blend(paper, colors.blue, darkMode ? 21 : 11);
    }
}

bool theme::transparencyEnabled() {
    DWORD enabled = 0, size = sizeof(enabled);
    return RegGetValueW(HKEY_CURRENT_USER, personalizeKey, L"EnableTransparency", RRF_RT_REG_DWORD,
                        nullptr, &enabled, &size) != ERROR_SUCCESS || enabled != 0;
}

COLORREF theme::jobColor(std::wstring_view state) {
    if (state == L"RUNNING" || state == L"COMPLETED") return green;
    if (state == L"PENDING" || state == L"AWAITING_ACCOUNTING" || state == L"ENDED_UNCONFIRMED") return amber;
    if (state == L"FAILED" || state == L"TIMEOUT" || state == L"OUT_OF_MEMORY" ||
        state == L"NODE_FAIL" || state == L"BOOT_FAIL" || state == L"DEADLINE") return red;
    return muted;
}

namespace {
LRESULT CALLBACK hotButton(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR hot) {
    if (message == WM_MOUSEMOVE && !hot) {
        TRACKMOUSEEVENT tracking{sizeof(tracking), TME_LEAVE, window, 0};
        if (TrackMouseEvent(&tracking)) {
            SetWindowSubclass(window, hotButton, id, TRUE);
            InvalidateRect(window, nullptr, FALSE);
        }
    } else if ((message == WM_MOUSELEAVE || message == WM_SHOWWINDOW || message == WM_ENABLE) && hot) {
        SetWindowSubclass(window, hotButton, id, FALSE);
        InvalidateRect(window, nullptr, FALSE);
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(window, hotButton, id);
    }
    return DefSubclassProc(window, message, wp, lp);
}

bool fontExists(HDC dc, const wchar_t* name) {
    LOGFONTW query{};
    query.lfCharSet = DEFAULT_CHARSET;
    lstrcpynW(query.lfFaceName, name, LF_FACESIZE);
    bool found = false;
    EnumFontFamiliesExW(dc, &query, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM output) -> int {
        *reinterpret_cast<bool*>(output) = true;
        return 0;
    }, reinterpret_cast<LPARAM>(&found), 0);
    return found;
}

BOOL CALLBACK styleDialogChild(HWND child, LPARAM) {
    wchar_t name[32]{};
    GetClassNameW(child, name, ARRAYSIZE(name));
    if (lstrcmpiW(name, WC_LISTVIEWW) == 0) theme::styleList(child);
    else {
        SetWindowTheme(child, darkMode ? L"DarkMode_Explorer" : L"Explorer", nullptr);
        if (lstrcmpiW(name, WC_BUTTONW) == 0 && (GetWindowLongPtrW(child, GWL_STYLE) & BS_TYPEMASK) == BS_OWNERDRAW) {
            theme::trackButton(child);
        }
    }
    return TRUE;
}
} // namespace

void theme::trackButton(HWND window) { SetWindowSubclass(window, hotButton, 1, 0); }

bool theme::buttonHovered(HWND window) {
    DWORD_PTR hot = 0;
    GetWindowSubclass(window, hotButton, 1, &hot);
    return hot && IsWindowEnabled(window);
}

void theme::styleList(HWND window) {
    if (!window) return;
    SetWindowTheme(window, darkMode ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    ListView_SetBkColor(window, paper);
    ListView_SetTextBkColor(window, paper);
    ListView_SetTextColor(window, body);
    InvalidateRect(window, nullptr, FALSE);
}

void theme::styleDialog(HWND window, UINT message, LPARAM setting) {
    if (message != WM_INITDIALOG && message != WM_DWMCOLORIZATIONCOLORCHANGED &&
        !(message == WM_SETTINGCHANGE && setting &&
          lstrcmpiW(reinterpret_cast<const wchar_t*>(setting), L"ImmersiveColorSet") == 0)) return;
    if (message != WM_INITDIALOG) reload();
    decorateWindow(window);
    EnumChildWindows(window, styleDialogChild, 0);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

INT_PTR theme::dialogBackground(UINT message, WPARAM device, LPARAM child) {
    if (message != WM_CTLCOLORDLG && message != WM_CTLCOLORSTATIC && message != WM_CTLCOLOREDIT &&
        message != WM_CTLCOLORLISTBOX && message != WM_CTLCOLORBTN) return 0;
    const auto dc = reinterpret_cast<HDC>(device);
    const auto control = reinterpret_cast<HWND>(child);
    wchar_t type[24]{};
    GetClassNameW(control, type, ARRAYSIZE(type));
    const bool input = message == WM_CTLCOLOREDIT || message == WM_CTLCOLORLISTBOX ||
                       (message == WM_CTLCOLORSTATIC && lstrcmpiW(type, WC_EDITW) == 0);
    const auto background = input ? paper : canvas;
    SetTextColor(dc, IsWindowEnabled(control) ? body : muted);
    SetBkColor(dc, background);
    SetBkMode(dc, input ? OPAQUE : TRANSPARENT);
    SetDCBrushColor(dc, background);
    return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
}

void theme::drawDialogButton(const DRAWITEMSTRUCT& item) {
    const auto dpi = GetDpiForWindow(item.hwndItem);
    const auto rect = item.rcItem;
    const int width = logical(rect.right - rect.left, dpi), height = logical(rect.bottom - rect.top, dpi);
    const bool enabled = !(item.itemState & ODS_DISABLED);
    const bool primary = item.CtlID == IDOK && enabled;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool hot = buttonHovered(item.hwndItem);
    const auto color = primary ? blend(blue, colors.onAccent, pressed ? 18 : hot ? 10 : 0)
                     : pressed ? colors.pressed : hot ? colors.hover : enabled ? paper : canvas;
    Paint p(item.hDC, rect, dpi, nullptr);
    p.fillPixels(rect, canvas);
    p.box(0, 0, width, height, color, color, 8);
    wchar_t label[96]{};
    GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
    const auto font = reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0));
    p.textPixels(rect, label, font, primary ? colors.onAccent : enabled ? body : muted, DT_CENTER);
    if (item.itemState & ODS_FOCUS) p.focus(2, 2, width - 4, height - 4);
}

Fonts::~Fonts() {
    for (const auto font : handles) if (font) DeleteObject(font);
    for (const auto font : cjk) if (font) DeleteObject(font);
    if (symbols) DeleteObject(symbols);
}

HFONT Fonts::get(Font font, std::wstring_view text) const {
    const auto index = static_cast<size_t>(font);
    if (cjk[index] && std::any_of(text.begin(), text.end(), [](wchar_t ch) {
        return (ch >= 0x2e80 && ch <= 0x9fff) || (ch >= 0xf900 && ch <= 0xfaff);
    })) return cjk[index];
    return handles[index];
}

void Fonts::load(UINT dpi, int cardScale) {
    const auto dc = GetDC(nullptr);
    const bool hasNoto = dc && fontExists(dc, L"Noto Sans SC");
    const bool hasNotoMed = dc && fontExists(dc, L"Noto Sans SC Medium");
    const bool hasHarmony = dc && fontExists(dc, L"HarmonyOS Sans SC");
    const bool hasPingFang = dc && fontExists(dc, L"PingFang SC");
    const bool hasYahei = dc && fontExists(dc, L"Microsoft YaHei UI");
    const bool hasDisplay = dc && fontExists(dc, L"Segoe UI Variable Display");
    const bool hasVarText = dc && fontExists(dc, L"Segoe UI Variable Text");
    const wchar_t* uiFont = hasNoto ? L"Noto Sans SC"
                          : hasHarmony ? L"HarmonyOS Sans SC"
                          : hasPingFang ? L"PingFang SC"
                          : hasYahei ? L"Microsoft YaHei UI"
                          : hasVarText ? L"Segoe UI Variable Text" : L"Segoe UI";
    const wchar_t* headingFont = (hasNoto && hasNotoMed) ? L"Noto Sans SC Medium" : uiFont;
    const wchar_t* valueFont = hasDisplay ? L"Segoe UI Variable Display" : uiFont;
    const int titleWeight = (hasYahei && !hasNoto && !hasHarmony && !hasPingFang) ? FW_BOLD : FW_SEMIBOLD;
    const int headingWeight = (hasNoto && hasNotoMed) ? FW_NORMAL
                            : (hasYahei && !hasNoto && !hasHarmony && !hasPingFang) ? FW_NORMAL : FW_SEMIBOLD;
    const int clampedScale = std::clamp(cardScale, 70, 150);
    const int cardTitlePx = std::clamp(MulDiv(14, clampedScale, 100), 10, 22);
    const int cardDetailPx = std::clamp(MulDiv(12, clampedScale, 100), 9, 19);
    const std::pair<int, int> specs[] = {
        {24, titleWeight}, {15, headingWeight}, {28, FW_NORMAL},
        {14, FW_NORMAL}, {12, FW_NORMAL}, {13, FW_NORMAL},
        {cardTitlePx, FW_NORMAL}, {cardDetailPx, FW_NORMAL}
    };
    const wchar_t* symbolFont = dc && fontExists(dc, L"Segoe Fluent Icons") ? L"Segoe Fluent Icons"
                              : dc && fontExists(dc, L"Segoe MDL2 Assets") ? L"Segoe MDL2 Assets" : nullptr;
    const auto newSymbols = symbolFont
        ? CreateFontW(-scaled(14, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_NATURAL_QUALITY,
                      DEFAULT_PITCH | FF_DONTCARE, symbolFont) : nullptr;
    if (dc) ReleaseDC(nullptr, dc);
    const auto replace = [](HFONT& old, HFONT fresh) {
        if (!fresh) return;
        if (const auto previous = std::exchange(old, fresh)) DeleteObject(previous);
    };
    replace(symbols, newSymbols);
    for (size_t i = 0; i < handles.size(); ++i) {
        const auto [height, weight] = specs[i];
        const auto create = [&](const wchar_t* family) {
            return CreateFontW(-scaled(height, dpi), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_NATURAL_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, family);
        };
        const wchar_t* family = i == static_cast<size_t>(Font::Heading) ? headingFont
                              : i == static_cast<size_t>(Font::Value) ? valueFont : uiFont;
        replace(handles[i], create(family));
        if (i == static_cast<size_t>(Font::Value) && lstrcmpiW(valueFont, uiFont) != 0) {
            replace(cjk[i], create(uiFont));
        } else if (auto previous = std::exchange(cjk[i], nullptr)) {
            DeleteObject(previous);
        }
    }
}

bool decorateWindow(HWND window, bool captionColors) {
    const BOOL dark = darkMode;
    if (FAILED(DwmSetWindowAttribute(window, 20, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(window, 19, &dark, sizeof(dark));
    }
    const DWORD corner = DWMWCP_ROUND;
    const auto rounded = DwmSetWindowAttribute(window, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
    const COLORREF noBorder = 0xfffffffe;
    DwmSetWindowAttribute(window, 34, &noBorder, sizeof(noBorder));
    if (captionColors) {
        DwmSetWindowAttribute(window, 35, &canvas, sizeof(canvas));
        DwmSetWindowAttribute(window, 36, &ink, sizeof(ink));
    }
    return SUCCEEDED(rounded);
}

void App::applyTheme() {
    theme::reload();
    decorateWindow(main_);
    theme::styleList(list_);
    SetWindowTheme(filter_, darkMode ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    RedrawWindow(main_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    if (flyout_) updateFlyoutTheme();
}

void App::layoutDashboard() {
    if (!list_) return;
    RECT area{};
    GetClientRect(main_, &area);
    const int w = logical(area.right, mainDpi_), h = logical(area.bottom, mainDpi_);
    const auto place = [&](HWND control, int x, int y, int width, int height, UINT visible) {
        SetWindowPos(control, nullptr, scaled(x, mainDpi_), scaled(y, mainDpi_), scaled(width, mainDpi_),
                     scaled(height, mainDpi_), SWP_NOZORDER | SWP_NOACTIVATE | visible);
    };
    const auto button = [&](int id, int x, int y, int width, bool visible = true) {
        place(GetDlgItem(main_, id), x, y, width, 34, visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    };
    button(Refresh, w - 235, 18, 66);
    button(Pause, w - 162, 18, 66);
    button(Settings, w - 89, 18, 63);
    button(ClearFinished, w - 258, tabsTop, 96, page_ == Page::Jobs && jobFilter_ == 3);
    button(Jobs, margin, tabsTop, 86);
    button(Partitions, margin + 91, tabsTop, 86);
    button(Servers, margin + 182, tabsTop, 76);
    const auto serverPage = page_ == Page::Servers;
    button(EditServer, w - 440, tabsTop, 54, serverPage);
    button(VerifyServer, w - 378, tabsTop, 74, serverPage);
    button(RemoveServer, w - 296, tabsTop, 54, serverPage);
    button(ImportServers, w - 229, tabsTop, 103, serverPage);
    button(AddServer, w - 118, tabsTop, 92, serverPage);
    const int tableBottom = h - mainFooter;
    place(list_, margin + 1, tableTop + 1, std::max(1, w - (margin + 1) * 2),
          std::max(1, tableBottom - tableTop - 2), 0);
    place(filter_, w - 155, tabsTop + 1, 129, 205,
          page_ == Page::Jobs && !config_.servers.empty() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    const auto firstRun = config_.servers.empty() && page_ == Page::Jobs && !demo_;
    button(FirstServer, w / 2 - 112, (tableTop + tableBottom) / 2 + 24, 104, firstRun);
    button(FirstImport, w / 2 + 4, (tableTop + tableBottom) / 2 + 24, 108, firstRun);

    RECT listArea{};
    GetClientRect(list_, &listArea);
    const int width = std::max(1L, listArea.right) - GetSystemMetricsForDpi(SM_CXVSCROLL, mainDpi_);
    const auto resize = [&](std::initializer_list<int> weights) {
        int i = 0, remaining = width;
        for (const auto percent : weights) {
            const int pixels = (++i == static_cast<int>(weights.size())) ? remaining : MulDiv(width, percent, 100);
            ListView_SetColumnWidth(list_, i - 1, std::max(0, pixels));
            remaining -= pixels;
        }
    };
    if (page_ == Page::Jobs) resize({12, 22, 9, 9, 9, 13, 18, 8});
    else if (page_ == Page::Partitions) resize({20, 22, 13, 23, 22});
    else resize({15, 27, 8, 11, 11, 28});
    InvalidateRect(main_, nullptr, FALSE);
}

void App::paintDashboard() {
    PAINTSTRUCT ps{};
    const auto dc = BeginPaint(main_, &ps);
    RECT area{};
    GetClientRect(main_, &area);
    {
        Paint p(dc, ps.rcPaint, mainDpi_, &mainFonts_);
        const auto w = logical(area.right, mainDpi_), h = logical(area.bottom, mainDpi_);
        p.fillPixels(area, canvas);
        p.dot(margin + 2, 32, statusColor(config_, overview_, demo_), 7);
        p.text(margin + 16, 22, std::max(0, w - 280), 26, status(), Font::Body, muted);

        const int cardWidth = (w - 2 * margin - 28) / 3;
        const auto card = [&](int index, const wchar_t* label, const std::wstring& value, COLORREF color) {
            const int x = margin + index * (cardWidth + 14);
            const int width = index == 2 ? w - margin - x : cardWidth;
            p.box(x, 60, width, 76, paper, paper, 16);
            p.dot(x + 17, 78, color, 7);
            p.text(x + 31, 69, width - 48, 24, label, Font::Button, muted);
            p.text(x + 17, 89, width - 34, 43, value, Font::Value, ink);
        };
        const bool sampled = overview_.latest != 0;
        card(0, L"运行中", sampled ? std::to_wstring(overview_.running.size()) : L"—", green);
        card(1, L"排队中", sampled ? std::to_wstring(overview_.pending.size()) : L"—", amber);
        card(2, L"空闲节点 / 分区合计", nodeTally(overview_), blue);

        const int bottom = h - mainFooter;
        p.box(margin, tableTop, w - 2 * margin, std::max(1, bottom - tableTop), paper, paper, 12);
        if (rows_.empty()) {
            std::wstring title;
            std::wstring description;
            if (config_.servers.empty()) {
                title = L"添加一台 Slurm 服务器";
                description = L"从 Xshell 导入会话，或手动添加 SSH 连接。";
            } else if (!overview_.enabled) {
                title = L"启用一台服务器";
                description = L"在「服务器」页编辑 SSH 连接，填写凭据后启用监控。";
            } else if (!overview_.latest) {
                title = config_.paused ? L"监控已暂停" : L"等待服务器数据";
                description = overview_.issues ? L"打开「服务器」查看连接和采集状态。" : L"连接成功后，此处会显示监控数据。";
            } else if (page_ == Page::Partitions) {
                title = L"暂无分区数据";
            } else {
                title = jobFilter_ == 3 ? L"没有已完成的作业" : L"没有符合条件的作业";
            }
            const int middle = (tableTop + bottom) / 2 - (config_.servers.empty() && page_ == Page::Jobs ? 20 : 4);
            p.text(44, middle - 24, w - 88, 30, title, Font::Heading, ink, DT_CENTER);
            p.text(44, middle + 5, w - 88, 23, description, Font::Body, muted, DT_CENTER);
        }
        const auto statusCol = refreshing_ ? blue : statusColor(config_, overview_, demo_);
        p.dot(margin + 2, h - 30, statusCol, 6);
        p.text(margin + 16, h - 43, w - 2 * margin - 16, 26,
               refreshing_ ? refreshStatusText() : footer(), Font::Detail, muted);
        drawProgressBar(p, margin, h - 10, w - 2 * margin, 4, refreshProgress(), refreshing_,
                        statusColor(config_, overview_, demo_), refreshStartedAt_);
    }
    EndPaint(main_, &ps);
}

void App::buttonDraw(const DRAWITEMSTRUCT& item) {
    const auto id = static_cast<int>(item.CtlID);
    const auto rect = item.rcItem;
    const auto w = logical(rect.right, mainDpi_), h = logical(rect.bottom, mainDpi_);
    Paint p(item.hDC, rect, mainDpi_, &mainFonts_);
    if (id == Filter) {
        const bool highlighted = (item.itemState & ODS_SELECTED) && !(item.itemState & ODS_COMBOBOXEDIT);
        p.fillPixels(rect, highlighted ? blueTint : paper);
        if (item.itemState & ODS_FOCUS) p.focus(1, 1, w - 2, h - 2);
        if (item.itemID != UINT(-1)) {
            wchar_t label[48]{};
            SendMessageW(item.hwndItem, CB_GETLBTEXT, item.itemID, reinterpret_cast<LPARAM>(label));
            auto padding = rect;
            padding.left += scaled(8, mainDpi_);
            padding.right -= scaled(3, mainDpi_);
            p.textPixels(padding, label, mainFonts_.get(Font::Body), highlighted ? blue : body, DT_LEFT);
        }
        return;
    }
    const bool emptyAction = id == FirstServer || id == FirstImport;
    p.fillPixels(rect, emptyAction ? paper : canvas);
    const bool tab = id == Jobs || id == Partitions || id == Servers;
    const bool active = (id == Jobs && page_ == Page::Jobs) || (id == Partitions && page_ == Page::Partitions) ||
                        (id == Servers && page_ == Page::Servers);
    const bool cta = id == FirstServer || id == AddServer;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const auto pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool hot = theme::buttonHovered(item.hwndItem);
    if (tab) {
        if (active || hot) p.box(0, 0, w, h, hot ? colors.hover : paper, hot ? colors.hover : paper, 8);
        if (active) p.box(w / 2 - 8, h - 4, 16, 2, blue, blue, 2);
    } else {
        const auto fill = disabled ? (emptyAction ? paper : canvas)
                         : cta ? blend(blue, colors.onAccent, pressed ? 18 : hot ? 10 : 0)
                         : pressed ? colors.pressed : hot ? colors.hover : emptyAction ? surfaceAlt : paper;
        p.box(0, 0, w, h, fill, fill, 8);
    }
    wchar_t label[40]{};
    GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
    const auto caption = id == Pause && config_.paused ? L"继续" : label;
    const auto color = disabled ? muted : cta ? colors.onAccent : active ? blue : tab ? muted : body;
    p.text(3, 0, w - 6, h, caption, Font::Button, color, DT_CENTER);
    if (item.itemState & ODS_FOCUS) p.focus(4, 4, w - 8, h - 8);
}

void App::flyoutButtonDraw(const DRAWITEMSTRUCT& item) {
    const auto id = static_cast<int>(item.CtlID);
    const auto rect = item.rcItem;
    const auto w = logical(rect.right - rect.left, flyoutDpi_);
    const auto h = logical(rect.bottom - rect.top, flyoutDpi_);
    const bool disabled = item.itemState & ODS_DISABLED;
    const bool pressed = item.itemState & ODS_SELECTED;
    const bool hot = theme::buttonHovered(item.hwndItem);
    const bool accentAcrylic = flyoutBackdrop_ == FlyoutBackdrop::AccentAcrylic;
    const auto material = flyoutPalette();
    Paint p(item.hDC, rect, flyoutDpi_, &flyoutFonts_, accentAcrylic || flyoutBackdrop_ == FlyoutBackdrop::SystemAcrylic);
    const auto summaryBg = darkMode ? RGB(37, 40, 48) : RGB(246, 247, 249);
    const auto hairline = darkMode ? RGB(56, 61, 72) : RGB(226, 230, 236);
    if (id == Open || id == PreviousNodes || id == NextNodes) {
        if (p.glass()) {
            flyoutPanel(p, rect, material, accentAcrylic);
            p.fillPixels(rect, summaryBg, 200);
        } else {
            p.fillPixels(rect, summaryBg);
        }
    } else {
        flyoutPanel(p, rect, material, accentAcrylic);
    }

    if (id == Refresh || id == PinFlyout || id == Settings || id == CloseFlyout) {
        const bool pinned = id == PinFlyout && config_.flyoutPinned;
        if (!disabled && (pinned || hot || pressed)) {
            const auto fill = pinned
                ? (pressed ? blend(blueTint, blue, 18) : hot ? blend(blueTint, blue, 8) : blueTint)
                : p.glass() ? (pressed ? blue : RGB(255, 255, 255))
                            : (pressed ? colors.pressed : colors.hover);
            const BYTE alpha = pinned ? (p.glass() ? 225 : 255) : (pressed ? 46 : material.hoverOpacity);
            const auto edge = pinned ? blend(blue, paper, darkMode ? 35 : 55) : fill;
            p.box(0, 0, w, h, fill, edge, 8, alpha, pinned ? 255 : alpha);
        }
        const auto glyph = id == Refresh ? L"\ue72c"
                         : id == PinFlyout ? (pinned ? L"\ue840" : L"\ue718")
                         : id == Settings ? L"\ue713" : L"\ue8bb";
        const auto fallback = id == Refresh ? L"⟳" : id == PinFlyout ? L"📌" : id == Settings ? L"⚙" : L"✕";
        p.textPixels(rect, flyoutFonts_.symbols ? glyph : fallback,
                     flyoutFonts_.symbols ? flyoutFonts_.symbols : flyoutFonts_.get(Font::Heading),
                     disabled ? muted : pinned ? blue : body, DT_CENTER);
    } else if (id == Open) {
        const auto fill = pressed ? blend(blueTint, blue, 18) : hot ? blend(blueTint, blue, 8) : blueTint;
        const auto edge = blend(blue, paper, darkMode ? 35 : 55);
        p.box(0, 0, w, h, fill, edge, 14);
        wchar_t label[32]{};
        GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
        p.text(4, 0, w - 8, h, label, Font::Detail, blue, DT_CENTER);
    } else if (id == JumpFinished) {
        const auto base = p.glass() ? RGB(255, 255, 255) : paper;
        const auto fill = pressed ? blend(base, blue, 16) : hot ? blend(base, ink, 6) : base;
        p.box(0, 0, w, h, fill, hairline, 14, p.glass() ? 190 : 255, 255);
        wchar_t label[64]{};
        GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
        p.text(6, 0, w - 12, h, label, Font::Detail, body, DT_CENTER);
    } else if (id == PreviousNodes || id == NextNodes) {
        if (!disabled && (hot || pressed)) {
            const auto fill = pressed ? colors.pressed : colors.hover;
            p.box(1, 1, w - 2, h - 2, fill, fill, 6);
        }
        p.textPixels(rect, id == PreviousNodes ? L"‹" : L"›", flyoutFonts_.get(Font::Heading),
                     disabled ? muted : body, DT_CENTER);
    } else {
        if (!disabled && (hot || pressed || id == ConfigureServers)) {
            const auto fill = p.glass() ? (pressed ? blue : RGB(255, 255, 255))
                                        : (pressed ? colors.pressed : hot ? colors.hover : paper);
            const BYTE opacity = pressed ? 46 : material.hoverOpacity;
            p.box(0, 0, w, h, fill, fill, 8, opacity, opacity);
        }
        wchar_t label[64]{};
        GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
        p.text(4, 0, w - 8, h, label, Font::Button, disabled ? muted : ink, DT_CENTER);
    }
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) p.focus(1, 1, w - 2, h - 2);
}

std::wstring App::nodesTooltip(int direction) const {
    const auto* nodes = displayedNodes(direction);
    if (!nodes) return L"没有已启用的服务器";
    std::wstring text = direction < 0 ? L"上一台服务器\r\n" : direction > 0 ? L"下一台服务器\r\n" : L"";
    text += nodes->name + L"\r\n空闲节点 / 总节点  ";
    if (nodes->hasPartitions) {
        text += std::to_wstring(nodes->idleNodes) + L" / " + std::to_wstring(nodes->totalNodes) +
                L"\r\nMix 节点 / 总节点  " + std::to_wstring(nodes->mixedNodes) +
                L" / " + std::to_wstring(nodes->totalNodes);
    } else {
        text += nodeStatus(*nodes);
    }
    if (nodes->partitionsSampled) {
        text += nodes->partitionsStale ? L"\r\n上次可用采样  " : L"\r\n分区采样  ";
        text += timeText(nodes->partitionsSampled);
    }
    if (!nodes->error.empty()) text += L"\r\n" + nodes->error;
    return text;
}

void App::paintFlyout() {
    PAINTSTRUCT ps{};
    const auto dc = BeginPaint(flyout_, &ps);
    RECT area{};
    GetClientRect(flyout_, &area);
    {
        const bool accentAcrylic = flyoutBackdrop_ == FlyoutBackdrop::AccentAcrylic;
        const auto material = flyoutPalette();
        Paint p(dc, ps.rcPaint, flyoutDpi_, &flyoutFonts_, accentAcrylic || flyoutBackdrop_ == FlyoutBackdrop::SystemAcrylic);
        const int w = logical(area.right, flyoutDpi_), h = logical(area.bottom, flyoutDpi_);
        const auto white = RGB(255, 255, 255);
        const auto divider = p.glass() ? (darkMode ? white : material.detail) : line;
        const auto hairline = darkMode ? RGB(56, 61, 72) : RGB(226, 230, 236);
        const auto summaryBg = darkMode ? RGB(37, 40, 48) : RGB(246, 247, 249);
        const auto selectorBg = darkMode ? RGB(46, 50, 59) : RGB(255, 255, 255);
        flyoutPanel(p, area, material, accentAcrylic);
        auto edge = area;
        InflateRect(&edge, -1, -1);
        p.outline(edge, 16, p.glass() ? white : hairline, 180);

        int stripHeight = 0;
        const auto& chips = flyoutServerChips(w, stripHeight);
        const auto header = flyoutHeaderLayout(w, overview_.serverNodes.size() > 1, stripHeight);
        const bool sampled = overview_.latest != 0;
        const auto pillBg = darkMode ? RGB(44, 48, 56) : RGB(243, 244, 246);
        const auto runStr = L"运行 " + (sampled ? std::to_wstring(flyoutRunning_.size()) : L"—");
        const auto pendStr = L"排队 " + (sampled ? std::to_wstring(flyoutPending_.size()) : L"—");
        const int runW = p.textWidth(runStr, Font::Detail);
        const int pendW = p.textWidth(pendStr, Font::Detail);
        const int statusW = std::clamp(runW + pendW + 46, 80, std::max(80, header.statusWidth));
        p.box(header.margin, header.chipTop, statusW, header.chipHeight, pillBg, hairline, 14);
        const int midY = header.chipTop + (header.chipHeight - 6) / 2;
        p.dot(header.margin + 10, midY, green, 6);
        p.text(header.margin + 20, header.chipTop, runW + 2, header.chipHeight, runStr, Font::Detail, body);
        const int sepX = header.margin + 24 + runW;
        if (sepX + 20 + pendW <= header.margin + statusW) {
            p.dot(sepX, midY, amber, 6);
            p.text(sepX + 10, header.chipTop, pendW + 2, header.chipHeight, pendStr, Font::Detail, body);
        }

        for (const auto& chip : chips) {
            const int cx = logical(chip.rect.left, flyoutDpi_);
            const int cy = logical(chip.rect.top, flyoutDpi_);
            const int cw = logical(chip.rect.right - chip.rect.left, flyoutDpi_);
            const int ch = logical(chip.rect.bottom - chip.rect.top, flyoutDpi_);
            const bool hot = PtInRect(&chip.rect, flyoutMouse_) != FALSE;
            const auto srvColor = serverColorFor(chip.id, darkMode);
            const auto chipTint = blend(paper, srvColor, darkMode ? 24 : 14);
            const auto chipBg = chip.checked
                ? (hot ? blend(chipTint, srvColor, 10) : chipTint)
                : (hot ? colors.hover : pillBg);
            const auto chipEdge = chip.checked
                ? blend(srvColor, paper, darkMode ? 28 : 44)
                : blend(srvColor, hairline, 72);
            p.box(cx, cy, cw, ch, chipBg, chipEdge, 12, p.glass() ? 225 : 255, 255);
            const int cbX = cx + 6, cbY = cy + (ch - 14) / 2;
            p.box(cbX, cbY, 14, 14, chip.checked ? srvColor : selectorBg,
                  chip.checked ? srvColor : blend(srvColor, border, 45), 4);
            if (chip.checked) {
                const int lum = GetRValue(srvColor) * 299 + GetGValue(srvColor) * 587 + GetBValue(srvColor) * 114;
                const auto checkCol = lum > 160000 ? RGB(20, 20, 24) : colors.onAccent;
                p.stroke(cbX + 3, cbY + 7, cbX + 6, cbY + 10, checkCol);
                p.stroke(cbX + 6, cbY + 10, cbX + 11, cbY + 4, checkCol);
            }
            p.text(cx + 24, cy, std::max(0, cw - 30), ch, chip.name, Font::Detail,
                   chip.hasError ? red : (chip.checked ? srvColor : body));
        }

        p.box(header.cardLeft, header.cardTop, header.cardRight - header.cardLeft, header.cardHeight,
              summaryBg, hairline, 14, p.glass() ? 200 : 255, 255);
        const auto* nodes = displayedNodes();
        const std::wstring srvName = nodes ? nodes->name : status();
        const bool multipleServers = overview_.serverNodes.size() > 1;
        const int rightEdge = (multipleServers ? header.selectorLeft : (header.cardRight - 10 - header.openWidth)) - 6;
        const int nameX = header.cardLeft + 22;
        const int pillY = header.cardTop + 12, pillH = 22;
        const int desiredNameW = p.textWidth(srvName, Font::Heading);
        p.dot(header.cardLeft + 12, header.cardTop + 20,
              nodes && !nodes->error.empty() ? red : nodes && nodes->online ? green : muted, 6);

        if (nodes && !nodes->error.empty()) {
            const std::wstring errBadge = L"采集异常";
            const int badgeW = std::clamp(p.textWidth(errBadge, Font::Detail) + 16, 58, 96);
            const int maxNameW = std::max(0, rightEdge - nameX - badgeW - 8);
            const int nameW = std::min(desiredNameW, maxNameW);
            p.text(nameX, header.cardTop + 11, nameW, 24, srvName, Font::Heading, ink);
            const int badgeX = nameX + nameW + 8;
            if (badgeX + badgeW <= rightEdge) {
                p.box(badgeX, pillY, badgeW, pillH, red, red, 11);
                p.text(badgeX + 4, pillY, badgeW - 8, pillH, errBadge, Font::Detail, colors.onAccent, DT_CENTER);
            }
        } else if (nodes && nodes->hasPartitions) {
            const auto fullIdle = L"空闲节点 " + std::to_wstring(nodes->idleNodes) + L" / " + std::to_wstring(nodes->totalNodes);
            const auto fullMix = L"Mix 节点 " + std::to_wstring(nodes->mixedNodes) + L" / " + std::to_wstring(nodes->totalNodes);
            const int fullIdleW = p.textWidth(fullIdle, Font::Detail) + 16;
            const int fullMixW = p.textWidth(fullMix, Font::Detail) + 16;
            const bool useCompact = nameX + desiredNameW + 8 + fullIdleW + 6 + fullMixW > rightEdge;
            const auto idleStr = useCompact
                ? L"空闲 " + std::to_wstring(nodes->idleNodes) + L"/" + std::to_wstring(nodes->totalNodes)
                : fullIdle;
            const auto mixStr = useCompact
                ? L"Mix " + std::to_wstring(nodes->mixedNodes) + L"/" + std::to_wstring(nodes->totalNodes)
                : fullMix;
            const int idleW = std::clamp(p.textWidth(idleStr, Font::Detail) + 16, 56, 150);
            const int mixW = std::clamp(p.textWidth(mixStr, Font::Detail) + 16, 56, 150);
            const int pillsTotalW = idleW + 6 + mixW;
            const int availNameW = std::max(32, rightEdge - nameX - pillsTotalW - 8);
            const int nameW = std::min(desiredNameW, availNameW);
            p.text(nameX, header.cardTop + 11, nameW, 24, srvName, Font::Heading, ink);

            const int idleX = nameX + nameW + 8;
            if (idleX + idleW <= rightEdge) {
                p.box(idleX, pillY, idleW, pillH, blue, blue, 11);
                p.text(idleX + 4, pillY, idleW - 8, pillH, idleStr, Font::Detail, colors.onAccent, DT_CENTER);
            }
            const int mixX = idleX + idleW + 6;
            if (mixX + mixW <= rightEdge) {
                const auto teal = darkMode ? RGB(20, 148, 138) : RGB(13, 130, 120);
                p.box(mixX, pillY, mixW, pillH, teal, teal, 11);
                p.text(mixX + 4, pillY, mixW - 8, pillH, mixStr, Font::Detail, colors.onAccent, DT_CENTER);
            }
        } else {
            const std::wstring emptyBadge = !nodes ? L"空闲 · —"
                                          : !nodes->partitionsSampled ? L"待采集" : L"无分区数据";
            const int badgeW = std::clamp(p.textWidth(emptyBadge, Font::Detail) + 16, 48, 110);
            const int availNameW = std::max(32, rightEdge - nameX - badgeW - 8);
            const int nameW = std::min(desiredNameW, availNameW);
            p.text(nameX, header.cardTop + 11, nameW, 24, srvName, Font::Heading, ink);
            const int badgeX = nameX + nameW + 8;
            if (badgeX + badgeW <= rightEdge) {
                p.box(badgeX, pillY, badgeW, pillH, muted, muted, 11);
                p.text(badgeX + 4, pillY, badgeW - 8, pillH, emptyBadge, Font::Detail, colors.onAccent, DT_CENTER);
            }
        }

        p.fill(14, flyoutTopBar - 1, w - 28, 1, divider, 30);
        p.fill(14, h - flyoutFooter, w - 28, 1, divider, 30);
        const int rightReserve = flyoutRecent_.empty() ? 18 : 124;
        const auto barCol = statusColor(config_, overview_, demo_);
        p.dot(17, h - 29, refreshing_ ? blue : barCol, 6);
        p.text(28, h - flyoutFooter, std::max(0, w - 28 - rightReserve), flyoutFooter - 9,
               refreshStatusText(), Font::Detail, material.detail);
        drawProgressBar(p, 14, h - 9, w - 28, 4, refreshProgress(), refreshing_, barCol, refreshStartedAt_);

        const auto viewport = flyoutBody();
        const int viewTop = logical(viewport.top, flyoutDpi_);
        const int viewBottom = logical(viewport.bottom, flyoutDpi_);
        const auto clip = p.clip(viewport);
        const int active = flyoutActiveCount(), recent = flyoutRecentCount();
        if (!active && !recent) {
            const int center = (viewTop + viewBottom) / 2;
            if (!overview_.enabled) {
                p.text(16, center - 25, w - 32, 24, status(), Font::Body, body, DT_CENTER);
            } else {
                const bool hasAnyJobs = !overview_.running.empty() || !overview_.pending.empty() ||
                                        !overview_.other.empty() || !overview_.awaiting.empty() ||
                                        !overview_.recent.empty();
                const auto empty = (config_.paused || refreshing_ || overview_.issues || !sampled)
                                  ? status()
                                  : (hasAnyJobs && flyoutFilterActive()) ? L"所选服务器当前没有作业" : L"当前没有活跃作业";
                p.text(16, center - 13, w - 32, 26, empty, Font::Body, body, DT_CENTER);
            }
        } else {
            const int recentTop = flyoutRecentTop();
            if (recent) {
                p.text(18, recentTop, w - 197, flyoutRecentHeading,
                       L"刚完成  " + std::to_wstring(flyoutRecent_.size()), Font::Heading, ink);
            }
            const int hovered = flyoutHoverRow(flyoutMouse_);
            const int rowH = flyoutRowHeight();
            const int cardScale = std::clamp(config_.flyoutCardScale, 70, 150);
            const auto drawRows = [&](int begin, int count, bool finished) {
                const int top = flyoutRowTop(begin);
                const int skipped = std::max(0, (viewTop - top) / rowH);
                for (int i = skipped, y = top + skipped * rowH; i < count && y < viewBottom;
                     ++i, y += rowH) {
                    const auto row = flyoutRow(begin + i);
                    if (!row.server || !row.job) continue;
                    const auto& job = *row.job;
                    const bool hot = hovered == begin + i;
                    const bool isRunning = job.running();
                    const bool isPending = job.pending() || job.state == L"AWAITING_ACCOUNTING" ||
                                           job.state == L"ENDED_UNCONFIRMED";
                    const bool isError = job.state == L"FAILED" || job.state == L"TIMEOUT" ||
                                         job.state == L"OUT_OF_MEMORY" || job.state == L"NODE_FAIL" ||
                                         job.state == L"BOOT_FAIL" || job.state == L"DEADLINE" ||
                                         (finished && job.state == L"COMPLETED" && job.taskFailed > 0);

                    const auto srvColor = serverColorFor(row.server->id, darkMode);
                    COLORREF rowBg = darkMode ? RGB(36, 39, 46) : RGB(248, 250, 252);
                    COLORREF rowEdge = darkMode ? RGB(58, 63, 74) : RGB(226, 232, 240);
                    if (isRunning) {
                        rowBg = darkMode ? RGB(26, 40, 34) : RGB(240, 250, 244);
                        rowEdge = darkMode ? RGB(45, 76, 62) : RGB(194, 235, 212);
                    } else if (isError) {
                        rowBg = darkMode ? RGB(48, 29, 34) : RGB(254, 242, 242);
                        rowEdge = darkMode ? RGB(130, 56, 64) : RGB(252, 165, 165);
                    } else if (isPending) {
                        rowBg = darkMode ? RGB(43, 37, 26) : RGB(255, 251, 235);
                        rowEdge = darkMode ? RGB(78, 63, 34) : RGB(252, 226, 140);
                    }
                    if (hot) rowBg = blend(rowBg, ink, darkMode ? 7 : 4);

                    const int cardX = 14, cardW = std::max(0, w - 28), cardH = rowH - 5;
                    p.box(cardX, y, cardW, cardH, rowBg, rowEdge, 10, p.glass() ? 225 : 255, 255);

                    std::optional<double> ratio;
                    if (isRunning && job.usedCores && job.cores > 0) {
                        ratio = std::clamp(*job.usedCores / job.cores, 0.0, 1.0);
                    } else if (isRunning && job.multiTask() && job.taskCurrent > 0) {
                        ratio = std::clamp(static_cast<double>(job.taskCurrent) / job.taskTotal, 0.0, 1.0);
                    }
                    if (ratio && *ratio > 0.01) {
                        const int fillW = std::clamp(static_cast<int>(std::lround(cardW * *ratio)), 0, cardW);
                        if (fillW > 2) {
                            const RECT fillClipRect{scaled(cardX + 1, flyoutDpi_), scaled(y + 1, flyoutDpi_),
                                                    scaled(cardX + fillW - 1, flyoutDpi_), scaled(y + cardH - 1, flyoutDpi_)};
                            const int saved = p.clip(fillClipRect);
                            const auto fillCol = darkMode ? RGB(34, 62, 49) : RGB(214, 245, 227);
                            p.box(cardX + 1, y + 1, cardW - 2, cardH - 2, hot ? blend(fillCol, ink, 5) : fillCol,
                                  hot ? blend(fillCol, ink, 5) : fillCol, 9, p.glass() ? 200 : 255, 255);
                            p.restore(saved);
                        }
                    }

                    const int topPad = std::max(3, MulDiv(5, cardScale, 100));
                    const int titleH = std::max(15, MulDiv(22, cardScale, 100));
                    const int detailY = y + std::max(topPad + titleH - 1, MulDiv(27, cardScale, 100));
                    const int detailH = std::max(13, cardH - (detailY - y) - std::max(2, MulDiv(4, cardScale, 100)));
                    const int dotSize = std::clamp(MulDiv(7, cardScale, 100), 5, 10);
                    const int dotY = y + topPad + (titleH - dotSize) / 2;

                    const auto color = (finished && job.state == L"COMPLETED" && job.taskFailed > 0)
                                           ? red
                                           : jobColor(job.state);
                    p.dot(cardX + 12, dotY, color, dotSize);

                    std::wstring rightText = stateText(job.state);
                    if (isRunning && job.usedCores && job.cores > 0) {
                        rightText = std::to_wstring(static_cast<int>(std::round(
                                        std::clamp(*job.usedCores / job.cores, 0.0, 1.0) * 100))) + L"%";
                    }
                    const bool isAwaiting = job.state == L"AWAITING_ACCOUNTING";
                    const bool dismissible = finished || isAwaiting;
                    const int rightW = std::max(36, p.textWidth(rightText, Font::CardDetail) + 4);
                    const int rightX = w - rightW - (dismissible ? 44 : 24);
                    p.text(rightX, y + topPad, rightW, titleH, rightText, Font::CardDetail, color, DT_RIGHT);

                    int nameRight = rightX - 8;
                    if (job.multiTask()) {
                        const bool hasFailures = job.taskFailed > 0;
                        const auto badge = hasFailures
                            ? L"任务 " + job.taskProgress() + L" · " + std::to_wstring(job.taskFailed) + L"失败"
                            : L"任务 " + job.taskProgress();
                        const int badgeH = std::max(14, MulDiv(18, cardScale, 100));
                        const int taskW = std::clamp(p.textWidth(badge, Font::CardDetail) + 14, 42,
                                                     hasFailures ? 148 : 110);
                        const int taskX = rightX - taskW - 8;
                        const auto badgeColor = hasFailures ? red : blue;
                        const auto taskTint = blend(rowBg, badgeColor, darkMode ? 22 : 12);
                        p.box(taskX, y + topPad + (titleH - badgeH) / 2, taskW, badgeH, taskTint, taskTint, 9);
                        p.text(taskX + 2, y + topPad + (titleH - badgeH) / 2, taskW - 4, badgeH,
                               badge, Font::CardDetail, badgeColor, DT_CENTER);
                        nameRight = taskX - 8;
                    }

                    const auto id = L"#" + job.id;
                    p.text(cardX + 25, y + topPad, std::max(0, nameRight - (cardX + 25)), titleH,
                           job.name.empty() ? id : job.name, Font::CardTitle, ink);

                    if (dismissible && (hot || isAwaiting)) {
                        if (hot) p.box(w - 40, y + 5, 22, 22, colors.pressed, colors.pressed, 7);
                        const auto crossColor = hot ? ink : muted;
                        p.stroke(w - 32, y + 13, w - 26, y + 19, crossColor);
                        p.stroke(w - 26, y + 13, w - 32, y + 19, crossColor);
                    }

                    const int pillPad = std::max(5, MulDiv(6, cardScale, 100));
                    const int badgeW = std::clamp(p.textWidth(row.server->name, Font::CardDetail) + 2 * pillPad, 28,
                                                  std::max(28, (cardW - 44) / 3));
                    const int pillH = std::clamp(detailH - 2, 13, std::max(13, MulDiv(17, cardScale, 100)));
                    const int pillY = detailY + (detailH - pillH) / 2;
                    const auto srvPillBg = blend(rowBg, srvColor, darkMode ? 30 : 14);
                    const auto srvPillEdge = blend(srvColor, rowBg, darkMode ? 45 : 58);
                    p.box(cardX + 24, pillY, badgeW, pillH, srvPillBg, srvPillEdge, 7);
                    p.text(cardX + 24 + 2, pillY, badgeW - 4, pillH, row.server->name, Font::CardDetail,
                           srvColor, DT_CENTER);

                    std::wstring detail;
                    const auto appendDetail = [&](std::wstring_view part) {
                        if (part.empty()) return;
                        if (!detail.empty()) detail += L" · ";
                        detail += part;
                    };
                    if (!job.elapsed.empty() && !job.pending()) appendDetail(job.elapsed);
                    appendDetail(id);
                    if (job.multiTask() && !job.taskName.empty() && job.taskCurrent > 0) {
                        appendDetail(job.taskName);
                    } else if (const auto dir = job.shortWorkDir(); !dir.empty()) {
                        appendDetail(dir);
                    }
                    if (isRunning && job.usedMiB && (*job.usedMiB > 0 || job.memoryMiB > 0)) {
                        appendDetail(L"内存 " + job.memory());
                    } else if (finished) {
                        appendDetail(L"结束 " + timeText(accountingTime(job.end)));
                        if (!job.detail.empty()) appendDetail(job.detail);
                    } else if (!job.detail.empty() && job.detail != L"None") {
                        appendDetail(job.detail);
                    }
                    const int detailStart = cardX + 24 + badgeW + 6;
                    const int detailWidth = std::max(0, (cardX + cardW - 11) - detailStart);
                    p.text(detailStart, detailY, detailWidth, detailH, detail, Font::CardDetail, material.detail);
                }
            };
            if (active) drawRows(0, active, false);
            if (recent) drawRows(active, recent, true);
            const int limit = flyoutScrollLimit();
            const int visible = viewBottom - viewTop - 8;
            if (limit && visible > 16) {
                const int thumb = std::clamp(MulDiv(visible, visible, flyoutContentHeight()), 16, visible);
                const int y = viewTop + 4 + MulDiv(flyoutScroll_, visible - thumb, limit);
                p.box(w - 7, y, 3, thumb, border, border, 3);
            }
        }
        p.restore(clip);
    }
    EndPaint(flyout_, &ps);
}

void VaspWindow::drawButton(const DRAWITEMSTRUCT& item) {
    const auto rect = item.rcItem;
    const int w = logical(rect.right - rect.left, dpi_), h = logical(rect.bottom - rect.top, dpi_);
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool hot = theme::buttonHovered(item.hwndItem);
    const auto cardBg = flyoutPalette().solid;
    const auto hairline = darkMode ? RGB(56, 61, 72) : RGB(226, 230, 236);
    const auto selectorBg = darkMode ? RGB(46, 50, 59) : RGB(255, 255, 255);
    Paint p(item.hDC, rect, dpi_, fonts_.get());
    p.fillPixels(rect, cardBg);

    if (item.hwndItem == refresh_ || item.hwndItem == close_) {
        if (!disabled && (hot || pressed)) {
            const auto fill = pressed ? colors.pressed : colors.hover;
            p.box(0, 0, w, h, fill, fill, 8);
        }
        const auto glyph = item.hwndItem == refresh_ ? L"\ue72c" : L"\ue8bb";
        const auto fallback = item.hwndItem == refresh_ ? L"⟳" : L"✕";
        p.textPixels(rect, fonts_ && fonts_->symbols ? glyph : fallback,
                     fonts_ && fonts_->symbols ? fonts_->symbols : fonts_->get(Font::Heading),
                     disabled ? muted : body, DT_CENTER);
    } else {
        const bool active = (item.hwndItem == all_ && !recent_) || (item.hwndItem == recentButton_ && recent_);
        const auto edge = active ? blend(blue, paper, darkMode ? 35 : 55) : hairline;
        const auto fill = active ? (pressed ? blend(blueTint, blue, 18) : hot ? blend(blueTint, blue, 8) : blueTint)
                        : pressed ? colors.pressed : hot ? colors.hover : disabled ? cardBg : selectorBg;
        p.box(0, 0, w, h, fill, edge, 14);
        wchar_t label[64]{};
        GetWindowTextW(item.hwndItem, label, ARRAYSIZE(label));
        p.text(4, 0, w - 8, h, label, Font::Detail, active ? blue : disabled ? muted : body, DT_CENTER);
    }
    if (item.itemState & ODS_FOCUS) p.focus(1, 1, w - 2, h - 2);
}

void VaspWindow::draw(HDC dc, RECT area) {
    Paint p(dc, area, dpi_, fonts_.get());
    const auto cardBg = flyoutPalette().solid;
    const auto hairline = darkMode ? RGB(56, 61, 72) : RGB(226, 230, 236);
    const auto summaryBg = darkMode ? RGB(37, 40, 48) : RGB(246, 247, 249);
    const auto selectorBg = darkMode ? RGB(46, 50, 59) : RGB(255, 255, 255);
    const auto pillBg = darkMode ? RGB(44, 48, 56) : RGB(243, 244, 246);
    p.fillPixels(area, cardBg);
    auto edge = area;
    InflateRect(&edge, -1, -1);
    p.outline(edge, 16, hairline, 180);

    const int inner = width_ - 28;
    auto shownKind = data_.kind;
    if (shownKind != VaspKind::NebTool && shownKind != VaspKind::NebOutcar &&
        neb() && !history_.empty() && historyIndex_ < history_.size()) {
        shownKind = history_[historyIndex_].kind;
    }
    const std::wstring_view source = shownKind == VaspKind::NebTool ? L"VTST NEB · nebef.pl"
                                  : shownKind == VaspKind::NebOutcar ? L"VTST NEB · OUTCAR"
                                  : shownKind == VaspKind::Ionic ? L"VASP" : L"";
    const auto stateLabel = stateText(job_.state);
    const int chipTextW = p.textWidth(stateLabel, Font::Detail);
    const int chipW = std::clamp(chipTextW + 26, 60, std::max(60, width_ - 110));
    p.box(14, 8, chipW, 26, pillBg, hairline, 13);
    p.dot(23, 18, jobColor(job_.state), 6);
    p.text(32, 8, chipW - 14, 26, stateLabel, Font::Detail, body);
    if (!source.empty()) {
        const int srcW = std::clamp(p.textWidth(source, Font::Detail) + 16, 44, 160);
        if (14 + chipW + 6 + srcW <= width_ - 86) {
            p.box(14 + chipW + 6, 8, srcW, 26, blueTint, blend(blue, paper, darkMode ? 35 : 55), 13);
            p.text(14 + chipW + 10, 8, srcW - 8, 26, source, Font::Detail, blue, DT_CENTER);
        }
    }
    p.fill(14, 41, inner, 1, line);

    p.box(14, 48, inner, 84, summaryBg, hairline, 14);
    const int taskCurrent = data_.taskTotal > 1 ? data_.taskCurrent : job_.taskCurrent;
    const int taskTotal = data_.taskTotal > 1 ? data_.taskTotal : job_.taskTotal;
    const std::wstring badge = taskTotal > 1
        ? server_.name + L" · " + std::to_wstring(taskCurrent) + L"/" + std::to_wstring(taskTotal)
        : server_.name;
    const int badgeW = std::clamp(p.textWidth(badge, Font::Detail) + 16, 54, width_ < 500 ? 140 : 176);
    const int badgeX = width_ - 24 - badgeW;
    p.box(badgeX, 55, badgeW, 20, taskTotal > 1 ? blue : pillBg, taskTotal > 1 ? blue : hairline, 10);
    p.text(badgeX + 4, 55, badgeW - 8, 20, badge, Font::Detail, taskTotal > 1 ? colors.onAccent : body, DT_CENTER);
    p.dot(26, 63, jobColor(job_.state), 6);
    p.text(38, 54, std::max(0, badgeX - 44), 22, job_.name + L"  #" + job_.id, Font::Heading, ink);

    const auto dirLabel = (taskTotal > 1 && !data_.activeDir.empty() && data_.activeDir != data_.workDir)
                              ? L"任务目录" : L"工作目录";
    p.text(24, 78, 50, 18, dirLabel, Font::Detail, muted);

    const bool ionic = data_.kind == VaspKind::Ionic && !neb();
    std::wstring summary, criterion;
    if (ionic) {
        std::optional<double> energy, force, delta;
        int energyStep = 0, forceStep = 0;
        for (auto it = data_.points.rbegin(); it != data_.points.rend(); ++it) {
            if (!energy && it->energy) {
                energy = it->energy;
                energyStep = it->index;
            } else if (energy && !delta && it->energy && it->index == energyStep - 1) {
                delta = *energy - *it->energy;
            }
            if (!force && it->force) {
                force = it->force;
                forceStep = it->index;
            }
            if (force && energy && it->index < energyStep - 1) break;
        }
        const int lastStep = data_.points.empty() ? 0 : data_.points.back().index;
        summary = L"步数 " + std::to_wstring(lastStep) + L" · E0 " + vaspNumber(energy, 8) +
                  L" · ΔE " + vaspNumber(delta, 4) + L" · F " + vaspNumber(force, 4);
        if (data_.threshold) {
            criterion = L"|EDIFFG|  " + vaspNumber(data_.threshold) + L" eV/Å";
            if (force) {
                criterion += *force <= *data_.threshold ? L"  ·  已达标" : L"  ·  未达标";
                if (forceStep != lastStep) criterion += L"（第 " + std::to_wstring(forceStep) + L" 步）";
            }
        }
        p.text(170, 138, 40, 26, L"起始步", Font::Detail, body);
        p.box(212, 138, 54, 26, selectorBg, hairline, 10);
    } else if (neb()) {
        const auto& nebPts = activeNebPoints();
        std::optional<double> barrier, force;
        for (const auto& point : nebPts) {
            if (point.relative && (!barrier || *point.relative > *barrier)) barrier = point.relative;
            if (point.force && (!force || *point.force > *force)) force = point.force;
        }
        summary = L"Images " + std::to_wstring(nebPts.size()) + L" · Max ΔE " + vaspNumber(barrier) +
                  L" · Max F " + vaspNumber(force);
    }
    p.text(24, 102, inner - 20, 20, summary, Font::Detail, ink);

    const auto points = visiblePoints();
    const auto hovered = std::find_if(points.begin(), points.end(), [&](const auto& point) {
        return hover_ && point.index == *hover_;
    });
    auto status = worker_.joinable() ? std::wstring(L"正在读取作业文件…") : data_.message;
    if (status.empty()) status = feedback_.empty() ? criterion : feedback_;
    if (neb() && status.empty() && !history_.empty() && historyIndex_ < history_.size()) {
        wchar_t stamp[32]{L"—"};
        if (const auto ts = history_[historyIndex_].timestamp) {
            std::tm local{};
            if (!localtime_s(&local, &ts)) std::wcsftime(stamp, ARRAYSIZE(stamp), L"%m-%d %H:%M:%S", &local);
        }
        if (historyIndex_ + 1 == history_.size()) {
            status = L"最新记录 · " + std::wstring(stamp) + L" · 共 " + std::to_wstring(history_.size()) + L" 条";
        } else {
            status = L"历史记录 (" + std::to_wstring(historyIndex_ + 1) + L"/" +
                     std::to_wstring(history_.size()) + L") · " + std::wstring(stamp);
        }
    }
    if (!neb() && hovered != points.end()) {
        status = L"Step " + std::to_wstring(hovered->index) +
                 L"    Energy " + vaspNumber(hovered->energy, 15) + L" eV    Max Force " +
                 vaspNumber(hovered->force, 15) + L" eV/Å";
    }
    p.text(14, 168, inner, 16, status, Font::Detail, muted);
    if (!ionic) return;

    const Font chartHeaderFont = chartHeight_ < 130 ? Font::Detail : Font::Heading;
    for (int chart = 0; chart < 2; ++chart) {
        const auto card = chartCard(chart);
        const auto plot = chartPlot(chart);
        const auto value = [=, this](const VaspPoint& point) {
            return chart == 1 ? point.force : neb() ? point.relative : point.energy;
        };
        const auto title = chart == 1 ? (neb() ? L"Max Force by image (eV/Å)" : L"Max Force of each ionic step (eV/Å)")
                          : neb() ? L"Relative energy by image (eV)" : L"Energy of each ionic step (eV)";
        const auto color = chart == 1 ? green : blue;
        const auto threshold = chart == 1 && ionic ? data_.threshold : std::nullopt;
        p.box(card.left, card.top, card.right - card.left, card.bottom - card.top, cardBg, hairline, 12);
        p.text(card.left + 12, card.top + 4, card.right - card.left - 24, 18, title, chartHeaderFont, ink);
        if (threshold) {
            p.text(card.left + 12, card.top + 4, card.right - card.left - 24, 18,
                   L"|EDIFFG| " + vaspNumber(threshold), Font::Detail, amber, DT_RIGHT);
        }
        if (plot.right <= plot.left || plot.bottom <= plot.top) continue;
        auto low = threshold, high = threshold;
        bool hasValue = false;
        for (const auto& point : points) {
            if (const auto y = value(point)) {
                hasValue = true;
                low = low ? std::min(*low, *y) : *y;
                high = high ? std::max(*high, *y) : *y;
            }
        }
        if (!hasValue) {
            p.text(plot.left, plot.top, plot.right - plot.left, plot.bottom - plot.top,
                   points.empty() && !data_.points.empty() ? L"筛选范围内没有数据" : L"暂无数据",
                   Font::Body, muted, DT_CENTER);
            continue;
        }

        const double range = *high - *low;
        const double padding = range > 0 ? range * 0.08 : std::max(0.0001, std::abs(*low) * 0.003);
        const double floor = chart == 1 ? std::max(0.0, *low - padding) : *low - padding;
        const double ceiling = *high + padding;
        const auto first = points.front().index, last = points.back().index;
        const auto xAt = [&](int index) -> int {
            if (last == first) return (plot.left + plot.right) / 2;
            return plot.left + MulDiv(index - first, plot.right - plot.left, last - first);
        };
        const auto yAt = [&](double y) -> int {
            return plot.bottom - static_cast<int>(std::lround((plot.bottom - plot.top) * (y - floor) / (ceiling - floor)));
        };
        const int yTicks = std::clamp(static_cast<int>(plot.bottom - plot.top) / 22, 1, 4);
        for (int tick = 0; tick <= yTicks; ++tick) {
            const int y = plot.bottom - MulDiv(tick, plot.bottom - plot.top, yTicks);
            p.stroke(plot.left, y, plot.right, y, line);
            p.text(card.left + 4, y - 8, plot.left - card.left - 9, 16,
                   vaspNumber(floor + (ceiling - floor) * tick / yTicks, width_ < 500 ? 6 : 8),
                   Font::Detail, muted, DT_RIGHT);
        }
        const int xTicks = std::min(last - first, std::clamp(static_cast<int>(plot.right - plot.left) / 90, 2, 6));
        for (int tick = 0; tick <= xTicks; ++tick) {
            const auto index = first + (xTicks ? MulDiv(tick, last - first, xTicks) : 0);
            const int x = xAt(index);
            p.stroke(x, plot.bottom, x, plot.bottom + 4, border);
            p.text(x - 27, plot.bottom + 3, 54, 16, std::to_wstring(index), Font::Detail, muted, DT_CENTER);
        }
        p.stroke(plot.left, plot.top, plot.left, plot.bottom, border);
        p.stroke(plot.left, plot.bottom, plot.right, plot.bottom, border);
        if (threshold) p.stroke(plot.left, yAt(*threshold), plot.right, yAt(*threshold), amber, PS_DASH);

        const RECT physPlot{scaled(plot.left, dpi_), scaled(plot.top, dpi_),
                            scaled(plot.right, dpi_), scaled(plot.bottom, dpi_)};
        const RECT aaClip{physPlot.left - 6, physPlot.top - 6, physPlot.right + 6, physPlot.bottom + 6};
        const auto xAtF = [&](int index) -> float {
            if (last == first) return 0.5f * (physPlot.left + physPlot.right);
            return physPlot.left + static_cast<float>(static_cast<double>(index - first) / (last - first)) *
                                   static_cast<float>(physPlot.right - physPlot.left);
        };
        const auto yAtF = [&](double y) -> float {
            return physPlot.bottom - static_cast<float>((y - floor) / (ceiling - floor)) *
                                     static_cast<float>(physPlot.bottom - physPlot.top);
        };
        const float strokeWidth = std::max(1.6f, static_cast<float>(dpi_) * 2.0f / 96.0f);
        const float dotRadius = std::max(2.3f, static_cast<float>(dpi_) * 2.4f / 96.0f);

        // Keep the first, last and extrema in each horizontal pixel column. Missing samples break the line.
        std::vector<std::pair<float, float>> series;
        series.reserve(static_cast<size_t>(plot.right - plot.left + 1) * 4);
        const bool markers = points.size() <= 32;
        const auto flush = [&] {
            p.aaPolyline(series, color, strokeWidth, aaClip);
            if (markers || series.size() == 1) {
                for (const auto& [fx, fy] : series) p.aaDot(fx, fy, dotRadius, color, aaClip);
            }
            series.clear();
        };
        size_t i = 0;
        while (i < points.size()) {
            const auto y = value(points[i]);
            if (!y) {
                flush();
                ++i;
                continue;
            }
            const size_t begin = i;
            size_t min = i, max = i;
            double minValue = *y, maxValue = *y;
            const int x = xAt(points[i].index);
            for (++i; i < points.size() && xAt(points[i].index) == x; ++i) {
                const auto next = value(points[i]);
                if (!next) break;
                if (*next < minValue) { minValue = *next; min = i; }
                if (*next > maxValue) { maxValue = *next; max = i; }
            }
            std::array samples{begin, min, max, i - 1};
            std::sort(samples.begin(), samples.end());
            const auto end = std::unique(samples.begin(), samples.end());
            for (auto sample = samples.begin(); sample != end; ++sample) {
                series.emplace_back(xAtF(points[*sample].index), yAtF(*value(points[*sample])));
            }
        }
        flush();
        if (hovered != points.end()) {
            const int x = xAt(hovered->index);
            p.stroke(x, plot.top, x, plot.bottom, muted, PS_DOT);
            if (const auto y = value(*hovered)) {
                const int position = yAt(*y);
                p.stroke(plot.left, position, plot.right, position, muted, PS_DOT);
                p.aaDot(xAtF(hovered->index), yAtF(*y), dotRadius * 1.45f, color, aaClip);
            }
        }
    }
}

LRESULT listHeaderPaint(HWND window, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (message == WM_ERASEBKGND) return 1;
    if (message == HDM_LAYOUT) {
        const auto result = DefSubclassProc(window, message, wp, lp);
        if (result) {
            auto& layout = *reinterpret_cast<HDLAYOUT*>(lp);
            const auto height = scaled(34, GetDpiForWindow(window));
            layout.prc->top += height - layout.pwpos->cy;
            layout.pwpos->cy = height;
        }
        return result;
    }
    if (message == WM_PAINT) {
        PAINTSTRUCT ps{};
        const auto dc = BeginPaint(window, &ps);
        RECT area{};
        GetClientRect(window, &area);
        const auto dpi = GetDpiForWindow(window);
        {
            Paint p(dc, area, dpi, nullptr);
            p.fillPixels(area, surfaceAlt);
            const auto count = Header_GetItemCount(window);
            const auto font = reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0));
            for (int i = 0; i < count; ++i) {
                RECT box{};
                if (!Header_GetItemRect(window, i, &box)) continue;
                wchar_t text[128]{};
                HDITEMW item{};
                item.mask = HDI_TEXT;
                item.pszText = text;
                item.cchTextMax = ARRAYSIZE(text);
                Header_GetItem(window, i, &item);
                box.left += scaled(8, dpi);
                box.right -= scaled(4, dpi);
                p.textPixels(box, text, font, muted, DT_LEFT);
            }
            p.fillPixels({0, area.bottom - 1, area.right, area.bottom}, line);
        }
        EndPaint(window, &ps);
        return 0;
    }
    if (message == WM_NCDESTROY) RemoveWindowSubclass(window, listHeaderPaint, id);
    return DefSubclassProc(window, message, wp, lp);
}

} // namespace slurm
