#pragma once

#include "monitor.h"
#include "ntfy.h"
#include "vasp.h"
#include <commctrl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <thread>
#include <unordered_map>

namespace slurm {

inline constexpr wchar_t mainClass[] = L"SlurmMonitor.Windows.Main";
inline constexpr wchar_t flyoutClass[] = L"SlurmMonitor.Windows.Flyout";
inline constexpr UINT trayMessage = WM_APP + 3;
inline constexpr UINT openMessage = WM_APP + 4;
inline constexpr UINT trayMenuMessage = WM_APP + 5;
inline constexpr UINT trayIconId = 1;

enum Command : int {
    Refresh = 1000, Pause, Settings = 1003, Jobs, Partitions, Servers, Filter, AddServer,
    EditServer, VerifyServer, RemoveServer, Open = 1013, Quit, FirstServer, Table, ImportServers, FirstImport,
    ShowStatus, ConfigureServers, ClearFinished, ExpandFinished, JumpFinished, PreviousNodes, NextNodes,
    PinFlyout, CloseFlyout, ToggleRefreshOnView, ToggleAutoRefresh
};

enum class Page { Jobs, Partitions, Servers };

enum class Font { Title, Heading, Value, Body, Detail, Button, CardTitle, CardDetail, Count };

struct Fonts {
    std::array<HFONT, static_cast<size_t>(Font::Count)> handles{};
    std::array<HFONT, static_cast<size_t>(Font::Count)> cjk{};
    HFONT symbols = nullptr;
    ~Fonts();
    void load(UINT dpi, int cardScale = 100);
    HFONT get(Font font, std::wstring_view text = {}) const;
};

struct Row {
    const Server* server = nullptr;
    const Job* job = nullptr;
    const Partition* partition = nullptr;
};

struct Overview {
    int enabled = 0, online = 0, issues = 0, partial = 0;
    long long idleNodes = 0, totalNodes = 0;
    std::time_t latest = 0;
    std::vector<ServerNodes> serverNodes;
    std::vector<Row> running, pending, other, awaiting, recent;
};

struct TrustResult {
    std::wstring serverId, error;
};

struct FlyoutHeaderLayout {
    static constexpr int chipTop = 10, chipHeight = 28;
    static constexpr int cardHeight = 46, selectorHeight = 24;
    int cardTop = 56, selectorTop = 67;
    int margin, gap, statusWidth, titleLeft, titleButton, titleGap;
    int cardLeft, cardRight, openWidth;
    int selectorLeft, selectorRight, arrowWidth;
};

struct ServerChip {
    std::wstring id, name;
    RECT rect{};
    bool checked = false, online = false, hasError = false;
};

inline FlyoutHeaderLayout flyoutHeaderLayout(int width, bool multipleServers, int filterHeight = 0) {
    const int margin = std::min(14, width / 16);
    const int gap = std::min(6, width / 40);
    const int inner = width - 2 * margin;
    const int titleGap = std::min(4, gap);
    const int titleButton = std::min(28, std::max(14, inner / 11));
    const int titleLeft = width - margin - 4 * titleButton - 3 * titleGap;
    const int statusWidth = std::max(60, std::min(176, titleLeft - margin - gap));
    const int cardLeft = margin, cardRight = width - margin;
    const int openWidth = std::min(60, std::max(44, (cardRight - cardLeft) / 5));
    const int arrowWidth = multipleServers ? 20 : 0;
    const int selectorRight = cardRight - 10 - openWidth - 4;
    const int selectorLeft = selectorRight - (multipleServers ? 2 * arrowWidth + 2 : 0);
    const int cardTop = 48 + filterHeight + (filterHeight ? 2 : 10);
    const int selectorTop = cardTop + 11;
    return {cardTop, selectorTop, margin, gap, statusWidth, titleLeft, titleButton, titleGap,
            cardLeft, cardRight, openWidth, selectorLeft, selectorRight, arrowWidth};
}

bool trayRect(HWND window, RECT& anchor);

class App {
public:
    App(HINSTANCE instance, bool demo, std::wstring file);
    int run();

private:
    static LRESULT CALLBACK mainProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK flyoutProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT mainMessage(UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT flyoutMessage(UINT message, WPARAM wParam, LPARAM lParam);
    void createDashboard();
    void setTableMetrics();
    void layoutDashboard();
    void paintDashboard();
    void buttonDraw(const DRAWITEMSTRUCT& item);
    void flyoutButtonDraw(const DRAWITEMSTRUCT& item);
    LRESULT listNotification(NMHDR* header);
    void openConvergence(HWND anchor, const Row& row);
    void setupColumns();
    void createFlyoutControls();
    void updateFlyoutTheme();
    void updateFlyoutRegion();
    void showFlyout(bool useCursorFallback = true);
    void hideFlyout();
    void toggleFlyout();
    bool positionFlyout();
    void layoutFlyout();
    void paintFlyout();
    void scrollFlyout(int wheelDelta);
    RECT flyoutBody() const;
    int flyoutContentHeight() const;
    int flyoutScrollLimit() const;
    int flyoutRecentCount() const;
    int flyoutActiveCount() const;
    int flyoutRecentTop() const;
    int flyoutRowTop(int index) const;
    RECT flyoutRowRect(int index) const;
    RECT flyoutDismissRect(int index) const;
    Row flyoutRow(int index) const;
    int flyoutHoverRow(POINT point) const;
    bool flyoutOnDismiss(int index, POINT point) const;
    int flyoutRowHeight() const;
    bool flyoutFilterActive() const;
    bool flyoutServerChecked(std::wstring_view id) const;
    const std::vector<ServerChip>& flyoutServerChips(int width, int& stripHeight) const;
    int flyoutHoverChip(POINT point) const;
    void toggleFlyoutServer(const std::wstring& id);
    void clearFinished(const Row* row = nullptr);
    void clearFinishedFlyout();
    void dismissFinished(const std::vector<Row>& rows, bool clearAll = false);
    void dismissAwaiting(const Row& row);
    void showJobMenu(HWND owner, const Row& row, POINT screenPt);
    void showServerColorMenu(HWND owner, const std::wstring& serverId, POINT screenPt);
    void pickServerColor(HWND owner, const std::wstring& serverId);
    void resetServerColor(const std::wstring& serverId);
    COLORREF serverColorFor(std::wstring_view serverId, bool darkMode) const;
    void applyTheme();
    void showDashboard();
    void trayEvent(UINT event);
    void trayMenu(bool keyboard);
    void putTrayIcon();
    void updateTray();
    void notify(const std::vector<Notice>& notices);
    bool persist(const Config& replacement);
    int flyoutHeaderHeight() const;
    void triggerViewRefresh();
    void syncRefreshTimer();
    double refreshProgress() const;
    std::wstring refreshStatusText() const;
    void restart();
    void collecting();
    void updateOverview();
    void selectNodes(int direction);
    const ServerNodes* displayedNodes(int direction = 0) const;
    std::wstring nodesTooltip(int direction) const;
    void updateRows();
    void discardRows();
    void updateServerActions(const Row* row);
    void redraw();
    void command(int id);
    void editServer(bool adding);
    void importServers();
    void removeServer();
    void settings();
    void beginTrust();
    void finishTrust(TrustResult* result);
    void receive(Update* update);
    void seedDemo();
    void refreshDemo();
    void quit();
    void shutdown();

    std::wstring finishedPath() const;
    void saveFinished();
    const Snapshot* snapshot(const Server& server) const;
    const Row* selected() const;
    std::wstring rowText(const Row& row, int column) const;
    std::wstring status() const;
    std::wstring jobTally() const;
    std::wstring footer() const;

    HINSTANCE instance_;
    static constexpr int flyoutTopBar = 48, flyoutSummaryHeight = 96, flyoutFooter = 44, mainFooter = 45;
    static constexpr int flyoutBodyPadding = 8, flyoutRecentHeading = 34;

    bool demo_;
    std::wstring file_;
    Config config_;
    HWND main_ = nullptr, flyout_ = nullptr, list_ = nullptr, filter_ = nullptr;
    HWND flyoutTooltip_ = nullptr;
    std::wstring flyoutTipText_;
    HICON icon_ = nullptr;
    HIMAGELIST tableSpacing_ = nullptr;
    UINT taskbarCreated_ = 0;
    UINT mainDpi_ = 96, flyoutDpi_ = 96;
    Fonts mainFonts_, flyoutFonts_;
    VaspWindow convergence_{instance_};
    Monitor monitor_;
    Ntfy ntfy_;
    ULONGLONG lastViewOrSample_ = 0; // 统一使用单调时钟防抖
    unsigned generation_ = 0;
    Page page_ = Page::Jobs;
    int jobFilter_ = 0;
    int flyoutScroll_ = 0, flyoutWheelRemainder_ = 0, flyoutHeight_ = 0;
    POINT flyoutMouse_{-1, -1};
    std::wstring flyoutPressed_;
    std::wstring flyoutPressedChip_;
    bool flyoutPressedDismiss_ = false;
    std::optional<POINT> flyoutFallback_;
    ULONGLONG suppressTraySelectUntil_ = 0;
    ULONGLONG trayMouseEventAt_ = 0;
    UINT trayMouseEvent_ = 0;
    bool updatingRows_ = false, inTray_ = false;
    bool refreshing_ = false, closing_ = false;
    enum class FlyoutBackdrop { Solid, SystemAcrylic, AccentAcrylic, Layered };
    FlyoutBackdrop flyoutBackdrop_ = FlyoutBackdrop::Solid;
    bool positioningFlyout_ = false, flyoutNeedsRegion_ = false;
    bool flyoutTransparencyEnabled_ = false;
    bool trayMenuOpen_ = false, flyoutMenuOpen_ = false, flyoutExpanded_ = false, flyoutTrackingMouse_ = false;
    std::wstring selection_, rowFocus_;
    std::unordered_set<std::wstring> refreshingServers_;
    size_t refreshTotal_ = 0;
    ULONGLONG refreshStartedAt_ = 0;
    Overview overview_;
    std::vector<Row> flyoutRunning_, flyoutPending_, flyoutOther_, flyoutAwaiting_, flyoutRecent_;
    mutable std::vector<ServerChip> cachedChips_;
    mutable int cachedChipsWidth_ = -1;
    mutable int cachedChipsStripHeight_ = 0;
    mutable UINT cachedChipsDpi_ = 0;
    mutable bool cachedChipsDirty_ = true;
    std::vector<Row> rows_;
    std::unordered_map<std::wstring, Snapshot> snapshots_;
    std::unordered_map<std::wstring, std::vector<Job>> persistedFinished_;
    std::unordered_map<std::wstring, std::time_t> dismissedAwaiting_;
    Handle trustStop_;
    std::thread trustThread_;
    std::atomic<bool> trustPostFailed_{false};
    std::wstring trustId_;
};

int scaled(int value, UINT dpi);
int logical(int value, UINT dpi);
bool decorateWindow(HWND window, bool captionColors = true);
LRESULT listHeaderPaint(HWND window, UINT message, WPARAM wParam, LPARAM lParam,
                        UINT_PTR id, DWORD_PTR ref);

} // namespace slurm
