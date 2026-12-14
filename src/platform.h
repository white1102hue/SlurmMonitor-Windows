#pragma once

#include <windows.h>
#include <string>
#include <string_view>
#include <vector>
#include <ctime>
#include <unordered_set>

namespace slurm {

class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() { reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(other.release()) {}
    Handle& operator=(Handle&& other) noexcept {
        reset(other.release());
        return *this;
    }

    HANDLE get() const { return value_; }
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE release() {
        const auto value = value_;
        value_ = nullptr;
        return value;
    }
    void reset(HANDLE value = nullptr) {
        if (*this) CloseHandle(value_);
        value_ = value;
    }

private:
    HANDLE value_ = nullptr;
};

enum class Auth { Key, Password };

struct Server {
    std::wstring id;
    std::wstring name;
    std::wstring host;
    std::wstring user;
    std::wstring keyPath;
    int port = 22;
    Auth auth = Auth::Key;
    bool enabled = true;
    bool needsSetup = false;
    COLORREF borderColor = 0;
    bool hasBorderColor = false;
};

struct Config {
    static constexpr int minimumInterval = 3;
    static constexpr int maximumInterval = 604800; // 最长每 7 天自动刷新一次。
    static constexpr int maximumServers = 32;
    int interval = 30;
    bool notifications = true;
    bool paused = false;
    // 定时、查看和手机推送互相独立。
    bool autoRefresh = true;
    bool ntfyEnabled = false;
    std::wstring ntfyTopic, ntfyToken;
    bool refreshOnView = false;
    bool refreshWindowEnabled = false;
    int refreshStartHour = 8;
    int refreshEndHour = 23;
    bool flyoutPinned = false;
    int flyoutWidth = 0;
    int flyoutHeight = 0;
    int flyoutCardScale = 100;
    std::wstring selectedServer;
    std::vector<Server> servers;
    std::unordered_set<std::wstring> dismissed;
    std::unordered_set<std::wstring> flyoutServers;
};

inline constexpr std::time_t historyWindow = 2 * 60 * 60;
// 删除记录独立保留 14 天，覆盖迟到的记账结果。
inline constexpr std::time_t dismissalWindow = 14 * 24 * 60 * 60;
inline constexpr size_t dismissalLimit = 4096;
std::time_t accountingTime(std::wstring_view utc);
std::wstring accountingStamp(std::time_t time);
std::wstring completionKey(std::wstring_view server, std::wstring_view job, std::wstring_view end);
void pruneDismissed(Config& config, std::time_t now);
bool withinRefreshWindow(const Config& config, std::time_t now);

std::wstring fromUtf8(std::string_view text);
std::string toUtf8(std::wstring_view text);
std::wstring trim(std::wstring_view text);
std::wstring environment(const wchar_t* name);
std::wstring modulePath();
std::wstring configPath();
std::wstring guid();
std::wstring quoteArgument(std::wstring_view argument);
std::wstring windowsError(DWORD error);
bool serverAddressValid(const Server& server, bool allowMissingUser = false);
std::wstring serverAddress(const Server& server);
bool sameServerId(std::wstring_view first, std::wstring_view second);
COLORREF serverAccentColor(const Server& server, size_t index, bool darkMode);

Config loadConfig(const std::wstring& path);
bool saveConfig(const std::wstring& path, const Config& config);
bool startsWithWindows();
bool setStartsWithWindows(bool enabled);
bool hasSecret(const Server& server);
bool saveSecret(const Server& server, std::wstring_view secret);
bool deleteSecret(const Server& server);
int runSshHelper(std::wstring_view mode, std::wstring_view prompt);

} // namespace slurm
