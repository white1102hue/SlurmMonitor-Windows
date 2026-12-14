#include "app.h"
#include "flyout_geometry.h"
#include "theme.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <algorithm>
#include <bit>
#include <utility>
#include <windowsx.h>

namespace slurm {
namespace {

constexpr int minimumHeight = 328, maximumHeight = 620;

bool setAccentAcrylic(HWND window, bool enabled) {
    // The legacy accent policy packs its tint as AABBGGRR.
    struct AccentPolicy { int state, flags; DWORD tint; int animation; };
    struct CompositionAttribute { int attribute; const void* data; SIZE_T size; };
    using SetAttribute = BOOL (WINAPI*)(HWND, const CompositionAttribute*);
    static const auto setAttribute = std::bit_cast<SetAttribute>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!setAttribute) return false;
    constexpr int accentPolicy = 19, acrylicBlurBehind = 4;
    const auto material = theme::flyoutPalette();
    const AccentPolicy policy{enabled ? acrylicBlurBehind : 0, 0,
                              material.tint | (DWORD{material.tintOpacity} << 24), 0};
    const CompositionAttribute attribute{accentPolicy, &policy, sizeof(policy)};
    return setAttribute(window, &attribute) != FALSE;
}

constexpr UINT_PTR nodesTip = 1;

} // namespace

bool trayRect(HWND window, RECT& anchor) {
    NOTIFYICONIDENTIFIER icon{};
    icon.cbSize = sizeof(icon);
    icon.hWnd = window;
    icon.uID = trayIconId;
    return SUCCEEDED(Shell_NotifyIconGetRect(&icon, &anchor)) && !IsRectEmpty(&anchor);
}

LRESULT CALLBACK App::flyoutProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->flyout_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    return app ? app->flyoutMessage(msg, wp, lp) : DefWindowProcW(window, msg, wp, lp);
}

LRESULT App::flyoutMessage(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: createFlyoutControls(); return 0;
    case WM_PAINT: paintFlyout(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_NCHITTEST: {
        RECT bounds{};
        GetWindowRect(flyout_, &bounds);
        const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const int grip = scaled(6, flyoutDpi_);
        const bool left = pt.x >= bounds.left && pt.x < bounds.left + grip;
        const bool right = pt.x <= bounds.right && pt.x >= bounds.right - grip;
        const bool top = pt.y >= bounds.top && pt.y < bounds.top + grip;
        const bool bottom = pt.y <= bounds.bottom && pt.y >= bounds.bottom - grip;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(MonitorFromWindow(flyout_, MONITOR_DEFAULTTONEAREST), &info)) {
            auto& mmi = *reinterpret_cast<MINMAXINFO*>(lp);
            const int workW = static_cast<int>(info.rcWork.right - info.rcWork.left);
            const int workH = static_cast<int>(info.rcWork.bottom - info.rcWork.top);
            mmi.ptMinTrackSize.x = std::min(scaled(360, flyoutDpi_), workW);
            mmi.ptMinTrackSize.y = std::min(scaled(300, flyoutDpi_), workH);
            mmi.ptMaxTrackSize.x = std::min(scaled(760, flyoutDpi_), workW);
            mmi.ptMaxTrackSize.y = std::min(scaled(960, flyoutDpi_), workH);
        }
        return 0;
    }
    case WM_SIZE:
        if (!positioningFlyout_ && wp != SIZE_MINIMIZED) {
            flyoutHeight_ = std::max(300, logical(HIWORD(lp), flyoutDpi_));
            if (flyoutNeedsRegion_) updateFlyoutRegion();
            layoutFlyout();
            convergence_.syncToFlyout();
        }
        return 0;
    case WM_MOVE:
        if (!positioningFlyout_) convergence_.syncToFlyout();
        return 0;
    case WM_EXITSIZEMOVE: {
        RECT bounds{};
        GetWindowRect(flyout_, &bounds);
        const int w = std::clamp(logical(bounds.right - bounds.left, flyoutDpi_), 360, 760);
        const int h = std::clamp(logical(bounds.bottom - bounds.top, flyoutDpi_), 300, 960);
        flyoutHeight_ = h;
        if (!demo_ && (config_.flyoutWidth != w || config_.flyoutHeight != h)) {
            auto replacement = config_;
            replacement.flyoutWidth = w;
            replacement.flyoutHeight = h;
            persist(replacement);
        }
        convergence_.syncToFlyout();
        return 0;
    }
    case WM_DRAWITEM:
        flyoutButtonDraw(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_ACTIVATE:
        if (LOWORD(wp) == WA_INACTIVE && IsWindowVisible(flyout_)) {
            if (config_.flyoutPinned || flyoutMenuOpen_) break;
            const auto next = reinterpret_cast<HWND>(lp);
            if (next && convergence_.hwnd() && (next == convergence_.hwnd() || IsChild(convergence_.hwnd(), next))) {
                break;
            }
            POINT cursor{};
            RECT anchor{};
            if (GetCursorPos(&cursor) && trayRect(main_, anchor) && PtInRect(&anchor, cursor)) {
                // Consume the select paired with this tray click if Explorer took focus first.
                suppressTraySelectUntil_ = GetTickCount64() + 400;
            }
            hideFlyout();
        }
        break;
    case WM_SHOWWINDOW:
        if (!wp) {
            flyoutMouse_ = {-1, -1};
            if (flyoutTrackingMouse_) {
                TRACKMOUSEEVENT event{sizeof(event), TME_CANCEL | TME_LEAVE, flyout_, 0};
                TrackMouseEvent(&event);
                flyoutTrackingMouse_ = false;
            }
            flyoutPressed_.clear();
            flyoutPressedChip_.clear();
            if (GetCapture() == flyout_) ReleaseCapture();
        }
        break;
    case WM_DWMCOMPOSITIONCHANGED:
        updateFlyoutTheme();
        return 0;
    case WM_MOUSEMOVE: {
        const auto beforeRow = flyoutHoverRow(flyoutMouse_);
        const auto beforeChip = flyoutHoverChip(flyoutMouse_);
        flyoutMouse_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        if (!flyoutTrackingMouse_) {
            TRACKMOUSEEVENT event{sizeof(event), TME_LEAVE, flyout_, 0};
            flyoutTrackingMouse_ = TrackMouseEvent(&event) != FALSE;
        }
        if (beforeChip != flyoutHoverChip(flyoutMouse_)) {
            InvalidateRect(flyout_, nullptr, FALSE);
        } else if (beforeRow != flyoutHoverRow(flyoutMouse_)) {
            const auto body = flyoutBody();
            InvalidateRect(flyout_, &body, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE: {
        flyoutTrackingMouse_ = false;
        flyoutMouse_ = {-1, -1};
        InvalidateRect(flyout_, nullptr, FALSE);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT point{};
            if (GetCursorPos(&point) && ScreenToClient(flyout_, &point)) {
                const int chip = flyoutHoverChip(point);
                const int row = flyoutHoverRow(point);
                if (chip >= 0 || (row >= 0 && !flyoutOnDismiss(row, point))) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
        }
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
        const POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        const int chip = flyoutHoverChip(point);
        const auto row = flyoutHoverRow(point);
        const bool dismiss = row >= 0 && flyoutOnDismiss(row, point);
        std::wstring key;
        if (row >= 0) {
            const auto& item = flyoutRow(row);
            if (!item.server || !item.job) return 0;
            key = completionKey(item.server->id, item.job->id, item.job->end);
        }
        RECT area{};
        GetClientRect(flyout_, &area);
        int stripHeight = 0;
        const std::vector<ServerChip> emptyChips;
        const auto& chips = chip >= 0 ? flyoutServerChips(logical(area.right, flyoutDpi_), stripHeight) : emptyChips;
        const std::wstring chipId = chip >= 0 && chip < static_cast<int>(chips.size()) ? chips[chip].id : std::wstring{};
        if (msg == WM_LBUTTONDOWN) {
            if (!chipId.empty()) {
                flyoutPressedChip_ = chipId;
                flyoutPressed_.clear();
                SetCapture(flyout_);
            } else if (row >= 0) {
                flyoutPressed_ = key;
                flyoutPressedDismiss_ = dismiss;
                flyoutPressedChip_.clear();
                SetCapture(flyout_);
            }
        } else {
            const auto pressed = std::exchange(flyoutPressed_, {});
            const bool pressedDismiss = flyoutPressedDismiss_;
            const auto pressedChip = std::exchange(flyoutPressedChip_, {});
            if (GetCapture() == flyout_) ReleaseCapture();
            if (!pressedChip.empty() && chipId == pressedChip) {
                toggleFlyoutServer(pressedChip);
            } else if (row >= 0 && key == pressed && dismiss == pressedDismiss) {
                const auto& item = flyoutRow(row);
                if (!item.server || !item.job || completionKey(item.server->id, item.job->id, item.job->end) != pressed)
                    return 0;
                if (dismiss) {
                    if (item.job && item.job->state == L"AWAITING_ACCOUNTING") dismissAwaiting(item);
                    else clearFinished(&item);
                } else {
                    openConvergence(flyout_, item);
                }
            }
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        const POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        POINT screenPt = point;
        ClientToScreen(flyout_, &screenPt);
        const int chip = flyoutHoverChip(point);
        if (chip >= 0) {
            RECT area{};
            GetClientRect(flyout_, &area);
            int stripHeight = 0;
            const auto& chips = flyoutServerChips(logical(area.right, flyoutDpi_), stripHeight);
            if (chip < static_cast<int>(chips.size())) {
                showServerColorMenu(flyout_, chips[chip].id, screenPt);
            }
            return 0;
        }
        const int row = flyoutHoverRow(point);
        if (row >= 0 && row < flyoutActiveCount() + flyoutRecentCount()) showJobMenu(flyout_, flyoutRow(row), screenPt);
        return 0;
    }
    case WM_CAPTURECHANGED:
        flyoutPressed_.clear();
        flyoutPressedChip_.clear();
        return 0;
    case WM_DPICHANGED:
        flyoutDpi_ = HIWORD(wp);
        flyoutFonts_.load(flyoutDpi_, config_.flyoutCardScale);
        cachedChipsDirty_ = true;
        if (!positioningFlyout_ && IsWindowVisible(flyout_)) positionFlyout();
        return 0;
    case WM_KEYDOWN:
        if (wp != VK_ESCAPE) break;
        hideFlyout();
        return 0;
    case WM_MOUSEWHEEL:
        if (GET_KEYSTATE_WPARAM(wp) & MK_CONTROL) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const int next = std::clamp(config_.flyoutCardScale + (delta > 0 ? 5 : -5), 70, 150);
            if (next != config_.flyoutCardScale) {
                auto replacement = config_;
                replacement.flyoutCardScale = next;
                if (persist(replacement)) {
                    flyoutFonts_.load(flyoutDpi_, config_.flyoutCardScale);
                    flyoutScroll_ = std::clamp(flyoutScroll_, 0, flyoutScrollLimit());
                    redraw();
                }
            }
        } else {
            scrollFlyout(GET_WHEEL_DELTA_WPARAM(wp));
        }
        return 0;
    case WM_COMMAND:
        if (lp && HIWORD(wp) == BN_CLICKED) {
            if (LOWORD(wp) == ClearFinished) clearFinishedFlyout();
            else command(LOWORD(wp));
        }
        return 0;
    case WM_NOTIFY: {
        auto* info = reinterpret_cast<NMTTDISPINFOW*>(lp);
        if (info && flyoutTooltip_ && info->hdr.hwndFrom == flyoutTooltip_ && info->hdr.code == TTN_GETDISPINFOW) {
            const auto target = reinterpret_cast<HWND>(info->hdr.idFrom);
            const int direction = info->hdr.idFrom == nodesTip ? 0 : GetDlgCtrlID(target) == PreviousNodes ? -1 : 1;
            flyoutTipText_ = nodesTooltip(direction);
            info->lpszText = flyoutTipText_.data();
            return 0;
        }
        break;
    }
    case WM_CLOSE: hideFlyout(); return 0;
    case WM_NCDESTROY: {
        SetWindowLongPtrW(flyout_, GWLP_USERDATA, 0);
        const auto result = DefWindowProcW(flyout_, msg, wp, lp);
        flyout_ = nullptr;
        flyoutTooltip_ = nullptr;
        return result;
    }
    }
    return DefWindowProcW(flyout_, msg, wp, lp);
}

void App::createFlyoutControls() {
    flyoutDpi_ = GetDpiForWindow(flyout_);
    flyoutFonts_.load(flyoutDpi_, config_.flyoutCardScale);
    flyoutTooltip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP,
                                     0, 0, 0, 0, flyout_, nullptr, instance_, nullptr);
    const auto addButton = [&](int id, const wchar_t* caption, bool tip = false) {
        const auto control = CreateWindowExW(0, WC_BUTTONW, caption, WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
            0, 0, 0, 0, flyout_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        theme::trackButton(control);
        if (!flyoutTooltip_ || !control || !tip) return;
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = flyout_;
        tool.uId = reinterpret_cast<UINT_PTR>(control);
        tool.lpszText = (id == PreviousNodes || id == NextNodes) ? LPSTR_TEXTCALLBACKW : const_cast<wchar_t*>(caption);
        SendMessageW(flyoutTooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    };
    addButton(Refresh, L"刷新 (F5)", true);
    addButton(PinFlyout, L"置顶（点击外部不关闭）", true);
    addButton(Open, L"主窗口", true);
    addButton(Settings, L"设置", true);
    addButton(CloseFlyout, L"关闭", true);
    addButton(PreviousNodes, L"上一台服务器", true);
    addButton(NextNodes, L"下一台服务器", true);
    addButton(ConfigureServers, L"打开主窗口配置");
    addButton(ClearFinished, L"清除已完成");
    addButton(ExpandFinished, L"展开");
    addButton(JumpFinished, L"刚完成");
    if (flyoutTooltip_) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_SUBCLASS;
        tool.hwnd = flyout_;
        tool.uId = nodesTip;
        tool.lpszText = LPSTR_TEXTCALLBACKW;
        SendMessageW(flyoutTooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
}

void App::updateFlyoutTheme() {
    const bool rounded = decorateWindow(flyout_, false);
    const auto previous = flyoutBackdrop_;
    flyoutTransparencyEnabled_ = theme::transparencyEnabled();
    flyoutBackdrop_ = FlyoutBackdrop::Solid;
    const MARGINS glass{-1, -1, -1, -1};
    const auto setBackdrop = [&](DWM_SYSTEMBACKDROP_TYPE backdrop) {
        return SUCCEEDED(DwmSetWindowAttribute(flyout_, DWMWA_SYSTEMBACKDROP_TYPE, &backdrop, sizeof(backdrop)));
    };
    const auto exStyle = GetWindowLongPtrW(flyout_, GWL_EXSTYLE);
    if (exStyle & WS_EX_LAYERED) SetWindowLongPtrW(flyout_, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
    // Older Windows 11 builds can set a backdrop without supporting alpha redirection.
    constexpr DWORD redirectionBitmapAlpha = 39; // DWMWA_REDIRECTIONBITMAP_ALPHA
    const BOOL alphaOn = TRUE, alphaOff = FALSE;
    if (flyoutTransparencyEnabled_ && setBackdrop(DWMSBT_TRANSIENTWINDOW) &&
        SUCCEEDED(DwmSetWindowAttribute(flyout_, redirectionBitmapAlpha, &alphaOn, sizeof(alphaOn))) &&
        SUCCEEDED(DwmExtendFrameIntoClientArea(flyout_, &glass))) {
        flyoutBackdrop_ = FlyoutBackdrop::SystemAcrylic;
    } else {
        DwmSetWindowAttribute(flyout_, redirectionBitmapAlpha, &alphaOff, sizeof(alphaOff));
        setBackdrop(DWMSBT_NONE);
        const MARGINS frame{1, 1, 1, 1};
        DwmExtendFrameIntoClientArea(flyout_, &frame);
        if (flyoutTransparencyEnabled_ && setAccentAcrylic(flyout_, true)) {
            flyoutBackdrop_ = FlyoutBackdrop::AccentAcrylic;
        }
    }
    if (previous == FlyoutBackdrop::AccentAcrylic && flyoutBackdrop_ != previous) setAccentAcrylic(flyout_, false);

    if (flyoutTransparencyEnabled_ && flyoutBackdrop_ == FlyoutBackdrop::Solid) {
        SetWindowLongPtrW(flyout_, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
        if (SetLayeredWindowAttributes(flyout_, 0, 240, LWA_ALPHA)) flyoutBackdrop_ = FlyoutBackdrop::Layered;
        else SetWindowLongPtrW(flyout_, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
    }

    const bool needsRegion = !rounded || flyoutBackdrop_ == FlyoutBackdrop::Layered;
    if (flyoutNeedsRegion_ != needsRegion) {
        flyoutNeedsRegion_ = needsRegion;
        if (needsRegion) updateFlyoutRegion();
        else SetWindowRgn(flyout_, nullptr, TRUE);
    }
    cachedChipsDirty_ = true;
    RedrawWindow(flyout_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void App::updateFlyoutRegion() {
    RECT bounds{};
    GetWindowRect(flyout_, &bounds);
    const int arc = scaled(16, flyoutDpi_);
    if (const auto region = CreateRoundRectRgn(0, 0, bounds.right - bounds.left + 1,
                                               bounds.bottom - bounds.top + 1, arc, arc)) {
        if (!SetWindowRgn(flyout_, region, TRUE)) DeleteObject(region);
    }
}

void App::showFlyout(bool useCursorFallback) {
    if (!flyout_) {
        const auto window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_CONTROLPARENT,
            flyoutClass, L"Slurm 任务状态", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0, 0, 1, 1, nullptr, nullptr, instance_, this);
        if (!window) {
            showDashboard();
            return;
        }
    }
    if (!IsWindowVisible(flyout_)) {
        // 字体已在创建、DPI 或缩放变化时更新，重复展开直接复用。
        cachedChipsDirty_ = true;
        updateFlyoutTheme();
        POINT cursor{};
        flyoutFallback_.reset();
        if (useCursorFallback && GetCursorPos(&cursor)) flyoutFallback_ = cursor;
        flyoutScroll_ = flyoutWheelRemainder_ = 0;
        flyoutExpanded_ = false;
        triggerViewRefresh();
        const int autoHeight = std::clamp(flyoutHeaderHeight() + flyoutContentHeight() + flyoutFooter,
                                          minimumHeight, maximumHeight);
        flyoutHeight_ = config_.flyoutHeight > 0 ? config_.flyoutHeight : autoHeight;
    }
    suppressTraySelectUntil_ = 0;
    if (!positionFlyout()) {
        showDashboard();
        return;
    }
    ShowWindow(flyout_, SW_SHOW);
    if (SetForegroundWindow(flyout_)) SetFocus(flyout_);
}

void App::hideFlyout() {
    if (convergence_.attached()) convergence_.close();
    if (flyout_ && IsWindowVisible(flyout_)) ShowWindow(flyout_, SW_HIDE);
    suppressTraySelectUntil_ = 0;
}

void App::toggleFlyout() {
    const auto suppressUntil = std::exchange(suppressTraySelectUntil_, 0);
    if (flyout_ && IsWindowVisible(flyout_)) hideFlyout();
    else if (GetTickCount64() >= suppressUntil) showFlyout();
}

bool App::positionFlyout() {
    RECT anchor{};
    const bool hasIcon = trayRect(main_, anchor);
    auto point = hasIcon ? POINT{anchor.left + (anchor.right - anchor.left) / 2,
                                anchor.top + (anchor.bottom - anchor.top) / 2}
                         : flyoutFallback_.value_or(POINT{});
    const bool hasAnchor = hasIcon || flyoutFallback_.has_value();
    MONITORINFO info{sizeof(info), {}, {}, 0};
    const auto monitor = MonitorFromPoint(point, hasAnchor ? MONITOR_DEFAULTTONEAREST : MONITOR_DEFAULTTOPRIMARY);
    if (!GetMonitorInfoW(monitor, &info) || IsRectEmpty(&info.rcWork)) return false;
    const auto& work = info.rcWork;
    const auto& screen = info.rcMonitor;
    if (!hasIcon) {
        if (!hasAnchor) point = {work.right, work.bottom};
        anchor = {point.x, point.y, point.x, point.y};
    }

    const int targetWidth = config_.flyoutWidth > 0 ? config_.flyoutWidth : 440;
    const auto place = [&](UINT dpi) {
        const auto bounds = flyoutBounds(work, screen, anchor, hasAnchor, flyoutHeight_, dpi, targetWidth);
        const auto width = bounds.right - bounds.left, height = bounds.bottom - bounds.top;
        RECT current{};
        GetWindowRect(flyout_, &current);
        if (EqualRect(&current, &bounds)) return true;
        if (!SetWindowPos(flyout_, nullptr, bounds.left, bounds.top, width, height, SWP_NOZORDER | SWP_NOACTIVATE)) {
            return false;
        }
        return true;
    };
    // Moving the window across monitors synchronously delivers WM_DPICHANGED.
    positioningFlyout_ = true;
    const auto initialDpi = GetDpiForWindow(flyout_);
    bool placed = place(initialDpi);
    const auto actualDpi = GetDpiForWindow(flyout_);
    if (placed && actualDpi != initialDpi) placed = place(actualDpi);
    positioningFlyout_ = false;
    if (placed) {
        if (flyoutNeedsRegion_) updateFlyoutRegion();
        layoutFlyout();
        convergence_.syncToFlyout();
    }
    return placed;
}

int App::flyoutRowHeight() const {
    return std::clamp(MulDiv(58, std::clamp(config_.flyoutCardScale, 70, 150), 100), 42, 88);
}

bool App::flyoutServerChecked(std::wstring_view id) const {
    return std::any_of(config_.flyoutServers.begin(), config_.flyoutServers.end(),
                       [&](const auto& item) { return sameServerId(item, id); });
}

bool App::flyoutFilterActive() const {
    return std::any_of(overview_.serverNodes.begin(), overview_.serverNodes.end(),
                       [&](const auto& node) { return flyoutServerChecked(node.id); });
}

const std::vector<ServerChip>& App::flyoutServerChips(int width, int& stripHeight) const {
    if (!cachedChipsDirty_ && cachedChipsWidth_ == width && cachedChipsDpi_ == flyoutDpi_) {
        stripHeight = cachedChipsStripHeight_;
        return cachedChips_;
    }
    cachedChips_.clear();
    cachedChipsWidth_ = width;
    cachedChipsDpi_ = flyoutDpi_;
    cachedChipsDirty_ = false;
    if (overview_.serverNodes.empty() || width <= 40) {
        cachedChipsStripHeight_ = 0;
        stripHeight = 0;
        return cachedChips_;
    }
    cachedChips_.reserve(overview_.serverNodes.size());
    const int margin = std::min(14, width / 16);
    const int chipH = 24, gapX = 6, gapY = 5, maxX = width - margin;
    const HWND targetWindow = flyout_ ? flyout_ : main_;
    const HDC dc = targetWindow ? GetDC(targetWindow) : nullptr;
    // 芯片文本分配失败也要归还窗口 DC。
    struct ReleaseWindowDC {
        HWND window; HDC dc;
        ~ReleaseWindowDC() { if (dc) ReleaseDC(window, dc); }
    } release{targetWindow, dc};
    int x = margin, y = flyoutTopBar + 6;
    for (const auto& node : overview_.serverNodes) {
        int textW = static_cast<int>(node.name.size()) * 11;
        if (dc) {
            const auto font = flyoutFonts_.get(Font::Detail, node.name);
            const auto old = font ? SelectObject(dc, font) : nullptr;
            SIZE sz{};
            if (GetTextExtentPoint32W(dc, node.name.data(), static_cast<int>(node.name.size()), &sz)) {
                textW = logical(sz.cx, flyoutDpi_) + 1;
            }
            if (old && old != HGDI_ERROR) SelectObject(dc, old);
        }
        const int chipW = std::clamp(34 + textW, 56, std::max(56, width - 2 * margin));
        if (x > margin && x + chipW > maxX) {
            x = margin;
            y += chipH + gapY;
        }
        ServerChip chip;
        chip.id = node.id;
        chip.name = node.name;
        chip.rect = {scaled(x, flyoutDpi_), scaled(y, flyoutDpi_),
                     scaled(x + chipW, flyoutDpi_), scaled(y + chipH, flyoutDpi_)};
        chip.checked = flyoutServerChecked(node.id);
        chip.online = node.online;
        chip.hasError = node.hasError;
        cachedChips_.push_back(std::move(chip));
        x += chipW + gapX;
    }
    cachedChipsStripHeight_ = (y + chipH + 6) - flyoutTopBar;
    stripHeight = cachedChipsStripHeight_;
    return cachedChips_;
}

int App::flyoutHoverChip(POINT point) const {
    if (!flyout_) return -1;
    RECT area{};
    GetClientRect(flyout_, &area);
    int stripHeight = 0;
    const auto& chips = flyoutServerChips(logical(area.right, flyoutDpi_), stripHeight);
    for (int i = 0; i < static_cast<int>(chips.size()); ++i) {
        if (PtInRect(&chips[i].rect, point)) return i;
    }
    return -1;
}

void App::toggleFlyoutServer(const std::wstring& id) {
    auto replacement = config_;
    auto it = std::find_if(replacement.flyoutServers.begin(), replacement.flyoutServers.end(),
                           [&](const auto& item) { return sameServerId(item, id); });
    if (it != replacement.flyoutServers.end()) replacement.flyoutServers.erase(it);
    else replacement.flyoutServers.insert(id);
    if (persist(replacement)) {
        cachedChipsDirty_ = true;
        flyoutScroll_ = 0;
        redraw();
    }
}

int App::flyoutHeaderHeight() const {
    RECT area{};
    if (flyout_) GetClientRect(flyout_, &area);
    const int width = area.right > 0 ? logical(area.right, flyoutDpi_)
                                     : (config_.flyoutWidth > 0 ? config_.flyoutWidth : 440);
    int stripHeight = 0;
    flyoutServerChips(width, stripHeight);
    return flyoutTopBar + stripHeight + (stripHeight ? 2 : 10) + FlyoutHeaderLayout::cardHeight + 6;
}

RECT App::flyoutBody() const {
    RECT area{};
    GetClientRect(flyout_, &area);
    area.top = std::min<LONG>(area.bottom, scaled(flyoutHeaderHeight(), flyoutDpi_));
    area.bottom = std::max(area.top, area.bottom - scaled(flyoutFooter, flyoutDpi_));
    return area;
}

int App::flyoutActiveCount() const {
    return static_cast<int>(flyoutRunning_.size() + flyoutPending_.size() +
                            flyoutOther_.size() + flyoutAwaiting_.size());
}

int App::flyoutRecentCount() const {
    constexpr int collapsedRows = 5;
    const int count = static_cast<int>(flyoutRecent_.size());
    return flyoutExpanded_ ? count : std::min(count, collapsedRows);
}

int App::flyoutRecentTop() const {
    const auto body = flyoutBody();
    return logical(body.top, flyoutDpi_) + flyoutBodyPadding - flyoutScroll_ + flyoutActiveCount() * flyoutRowHeight();
}

int App::flyoutRowTop(int index) const {
    const int active = flyoutActiveCount();
    const int rowH = flyoutRowHeight();
    return flyoutRecentTop() + (index - active) * rowH + (index >= active ? flyoutRecentHeading : 0);
}

RECT App::flyoutRowRect(int index) const {
    const auto body = flyoutBody();
    const int y = flyoutRowTop(index);
    const int w = logical(body.right, flyoutDpi_);
    return {scaled(14, flyoutDpi_), scaled(y, flyoutDpi_), scaled(w - 14, flyoutDpi_),
            scaled(y + flyoutRowHeight() - 5, flyoutDpi_)};
}

RECT App::flyoutDismissRect(int index) const {
    const int y = flyoutRowTop(index);
    const int w = logical(flyoutBody().right, flyoutDpi_);
    return {scaled(w - 44, flyoutDpi_), scaled(y + 4, flyoutDpi_),
            scaled(w - 20, flyoutDpi_), scaled(y + 29, flyoutDpi_)};
}

bool App::flyoutOnDismiss(int index, POINT point) const {
    const int active = flyoutActiveCount();
    if (index < 0 || index >= active + flyoutRecentCount()) return false;
    if (index < active) {
        const auto& row = flyoutRow(index);
        if (!row.job || row.job->state != L"AWAITING_ACCOUNTING") return false;
    }
    const auto button = flyoutDismissRect(index);
    return PtInRect(&button, point) != FALSE;
}

int App::flyoutContentHeight() const {
    const int active = flyoutActiveCount(), recent = flyoutRecentCount();
    if (!active && !recent) return 0;
    return 2 * flyoutBodyPadding + (active + recent) * flyoutRowHeight() + (recent ? flyoutRecentHeading : 0);
}

Row App::flyoutRow(int index) const {
    // 刷新或释放鼠标捕获后，原行号可能已失效。
    if (index < 0 || index >= flyoutActiveCount() + flyoutRecentCount()) return {};
    for (const auto* rows : {&flyoutRunning_, &flyoutPending_, &flyoutOther_, &flyoutAwaiting_}) {
        const int count = static_cast<int>(rows->size());
        if (index < count) return (*rows)[index];
        index -= count;
    }
    return static_cast<size_t>(index) < flyoutRecent_.size() ? flyoutRecent_[index] : Row{};
}

int App::flyoutHoverRow(POINT point) const {
    const auto body = flyoutBody();
    if (!PtInRect(&body, point)) return -1;
    int first = 0, last = flyoutActiveCount() + flyoutRecentCount();
    while (first < last) {
        const int row = first + (last - first) / 2;
        const auto bounds = flyoutRowRect(row);
        if (PtInRect(&bounds, point)) return row;
        if (point.y < bounds.top) last = row;
        else if (point.y >= bounds.bottom) first = row + 1;
        else return -1;
    }
    return -1;
}

int App::flyoutScrollLimit() const {
    const auto body = flyoutBody();
    return std::max(0, flyoutContentHeight() - logical(body.bottom - body.top, flyoutDpi_));
}

void App::layoutFlyout() {
    if (!flyout_ || closing_) return;
    RECT area{};
    GetClientRect(flyout_, &area);
    const auto w = logical(area.right, flyoutDpi_), h = logical(area.bottom, flyoutDpi_);
    const auto s = [this](int value) { return scaled(value, flyoutDpi_); };
    const auto button = [&](int id, int x, int y, int width, int height, bool visible = true) {
        const auto control = GetDlgItem(flyout_, id);
        if (!control) return;
        if (!visible && GetFocus() == control) SetFocus(flyout_);
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(flyoutFonts_.get(Font::Button)), FALSE);
        SetWindowPos(control, nullptr, s(x), s(y), s(x + width) - s(x), s(y + height) - s(y),
                     SWP_NOZORDER | SWP_NOACTIVATE |
                     (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
        InvalidateRect(control, nullptr, FALSE);
    };
    flyoutScroll_ = std::clamp(flyoutScroll_, 0, flyoutScrollLimit());
    int stripHeight = 0;
    flyoutServerChips(w, stripHeight);
    const auto header = flyoutHeaderLayout(w, overview_.serverNodes.size() > 1, stripHeight);
    const auto step = header.titleButton + header.titleGap;
    button(Refresh, header.titleLeft, header.chipTop, header.titleButton, header.chipHeight);
    button(PinFlyout, header.titleLeft + step, header.chipTop, header.titleButton, header.chipHeight);
    button(Settings, header.titleLeft + 2 * step, header.chipTop, header.titleButton, header.chipHeight);
    button(CloseFlyout, header.titleLeft + 3 * step, header.chipTop, header.titleButton, header.chipHeight);
    const bool showArrows = overview_.enabled > 0 && header.arrowWidth > 0;
    button(PreviousNodes, header.selectorLeft, header.selectorTop,
           header.arrowWidth, header.selectorHeight, showArrows);
    button(NextNodes, header.selectorLeft + header.arrowWidth + 2, header.selectorTop,
           header.arrowWidth, header.selectorHeight, showArrows);
    SetWindowTextW(GetDlgItem(flyout_, Open), L"主窗口");
    button(Open, header.cardRight - 10 - header.openWidth, header.selectorTop,
           header.openWidth, header.selectorHeight, true);
    if (flyoutTooltip_) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.hwnd = flyout_;
        tool.uId = nodesTip;
        tool.rect = {s(header.cardLeft), s(header.cardTop), s(header.cardRight), s(header.cardTop + header.cardHeight)};
        SendMessageW(flyoutTooltip_, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&tool));
        SendMessageW(flyoutTooltip_, TTM_SETMAXTIPWIDTH, 0, s(420));
    }
    const auto body = flyoutBody();
    const auto center = logical((body.top + body.bottom) / 2, flyoutDpi_);
    button(ConfigureServers, (w - 130) / 2, center + 6, 130, 29, !overview_.enabled);
    const int recentTop = flyoutRecentTop();
    const bool hasRecent = !flyoutRecent_.empty();
    const bool showActions = hasRecent && s(recentTop + 3) >= body.top && s(recentTop + 31) <= body.bottom;
    button(ClearFinished, w - 113, recentTop + 3, 97, 28, showActions);
    SetWindowTextW(GetDlgItem(flyout_, ExpandFinished), flyoutExpanded_ ? L"收起" : L"展开");
    button(ExpandFinished, w - 171, recentTop + 3, 54, 28, showActions &&
           (flyoutExpanded_ || static_cast<int>(flyoutRecent_.size()) > flyoutRecentCount()));
    const auto jump = L"刚完成 " + std::to_wstring(flyoutRecent_.size()) + L"  ▾";
    SetWindowTextW(GetDlgItem(flyout_, JumpFinished), jump.c_str());
    button(JumpFinished, w - 14 - 102, h - 40, 102, 26, hasRecent);
    EnableWindow(GetDlgItem(flyout_, Refresh), overview_.enabled && !config_.paused);
    InvalidateRect(flyout_, nullptr, FALSE);
}

void App::scrollFlyout(int delta) {
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    const auto body = flyoutBody();
    const int height = logical(body.bottom - body.top, flyoutDpi_);
    const int step = lines == WHEEL_PAGESCROLL ? height : static_cast<int>(std::min<UINT>(lines, 100)) * 18;
    const int movement = flyoutWheelRemainder_ - delta * step;
    flyoutWheelRemainder_ = movement % WHEEL_DELTA;
    const int offset = std::clamp(flyoutScroll_ + movement / WHEEL_DELTA, 0, flyoutScrollLimit());
    if (offset == flyoutScroll_) return;
    flyoutScroll_ = offset;
    layoutFlyout();
}

} // namespace slurm
