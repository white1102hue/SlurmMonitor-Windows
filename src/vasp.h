#pragma once

#include "monitor.h"

#include <atomic>
#include <span>
#include <thread>

namespace slurm {

enum class VaspKind { Unknown, Other, Ionic, NebTool, NebOutcar };

struct VaspPoint {
    int index = 0;
    std::optional<double> energy, force, relative;
};

struct VaspData {
    VaspKind kind = VaspKind::Unknown;
    std::wstring workDir, activeDir, message;
    std::optional<double> threshold;
    int taskCurrent = 0, taskTotal = 0;
    std::wstring taskName;
    std::vector<VaspPoint> points;
};

struct NebHistoryEntry {
    std::time_t timestamp = 0;
    VaspKind kind = VaspKind::NebOutcar;
    std::wstring workDir;
    std::vector<VaspPoint> points;
};

std::wstring nebHistoryPath();
std::vector<NebHistoryEntry> loadNebHistory(const std::wstring& path, std::wstring_view serverId,
                                            std::wstring_view jobId);
bool appendNebHistory(const std::wstring& path, std::wstring_view serverId, std::wstring_view jobId,
                      const NebHistoryEntry& entry, size_t maxPerJob = 50, size_t maxTotalEntries = 500);

std::string_view taskResolverShell();
std::string vaspScript(const Job& job);
VaspData parseVasp(std::string_view output, bool pending);
std::span<const VaspPoint> vaspSteps(std::span<const VaspPoint> points, int begin, bool recent);
std::wstring vaspNumber(std::optional<double> value, int precision = 8);

struct Fonts;

class VaspWindow {
public:
    explicit VaspWindow(HINSTANCE instance);
    ~VaspWindow();
    void open(HWND anchor, const Server& server, const Job& job, bool demo, bool docked = false, bool pinned = false);
    void setPinned(bool pinned) { pinned_ = pinned; }
    void syncToFlyout();
    bool translate(MSG& message);
    void close();
    HWND hwnd() const { return window_; }
    bool attached() const { return docked_; }
    void drawButton(const DRAWITEMSTRUCT& item);

private:
    static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT message(UINT message, WPARAM wParam, LPARAM lParam);
    bool createControls();
    void setFonts();
    void layout();
    void collect();
    void cancel();
    void update();
    void copyData();
    void mouseMove(POINT point);
    void draw(HDC dc, RECT area);
    RECT chartCard(int chart) const;
    RECT chartPlot(int chart) const;
    std::span<const VaspPoint> visiblePoints() const;
    const std::vector<VaspPoint>& activeNebPoints() const;
    void selectHistory(size_t index);
    void syncHistoryCombo();
    bool neb() const;

    HINSTANCE instance_;
    HWND window_ = nullptr, close_ = nullptr, refresh_ = nullptr, copy_ = nullptr, all_ = nullptr, recentButton_ = nullptr;
    HWND beginEdit_ = nullptr, path_ = nullptr, table_ = nullptr, ownerFlyout_ = nullptr;
    HWND prevHist_ = nullptr, nextHist_ = nullptr, histSelect_ = nullptr;
    std::unique_ptr<Fonts> fonts_;
    UINT dpi_ = 96;
    int width_ = 0, height_ = 0, chartHeight_ = 0, begin_ = 1;
    int demoSteps_ = 18, demoNebRefreshes_ = 0;
    bool demo_ = false, recent_ = false, trackingMouse_ = false, docked_ = false, pinned_ = false;
    std::optional<int> hover_;
    Server server_;
    Job job_;
    VaspData data_, result_;
    std::vector<NebHistoryEntry> history_;
    size_t historyIndex_ = 0;
    std::wstring feedback_;
    Handle stop_;
    std::thread worker_;
    std::atomic<bool> ready_{false};
    // 防止切换焦点时递归打开或销毁窗口。
    bool opening_ = false, closing_ = false;
};

} // namespace slurm
