#include "app.h"
#include "resource.h"
#include "ssh.h"
#include "theme.h"
#include "xshell.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <system_error>
#include <utility>

namespace slurm {
namespace {

constexpr int minimumWidth = 820, minimumHeight = 480;
constexpr int mainButtons[] = {Refresh, Pause, Settings, Jobs, Partitions, Servers,
                               AddServer, EditServer, VerifyServer, RemoveServer, FirstServer, ImportServers, FirstImport, ClearFinished};
constexpr UINT_PTR historyTimer = 1;
constexpr UINT_PTR trustTimer = 2;
constexpr UINT_PTR refreshAnimTimer = 3;

struct ServerDraft {
    Server server;
    std::wstring secret;
    const Server* previous = nullptr;
    ~ServerDraft() {
        if (!secret.empty()) SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
    }
};

struct SettingsDraft {
    Ntfy& sender;
    Config config;
    std::shared_ptr<NtfyResult> test;
    bool startup = false;
    bool demo = false;
};

std::wstring field(HWND dialog, int id) {
    const auto control = GetDlgItem(dialog, id);
    std::wstring text(GetWindowTextLengthW(control) + 1, L'\0');
    text.resize(GetWindowTextW(control, text.data(), static_cast<int>(text.size())));
    return text;
}

void message(HWND owner, const std::wstring& body, UINT flags = MB_ICONWARNING) {
    MessageBoxW(owner, body.c_str(), L"Slurm 集群监控", MB_OK | flags);
}

void setAuthFields(HWND window, ServerDraft& draft) {
    const auto password = SendDlgItemMessageW(window, IDC_AUTH, CB_GETCURSEL, 0, 0) == 1;
    for (const auto id : {IDC_KEY_LABEL, IDC_KEY_PATH, IDC_BROWSE}) {
        EnableWindow(GetDlgItem(window, id), !password);
    }
    SetDlgItemTextW(window, IDC_SECRET_LABEL, password ? L"SSH 密码" : L"私钥口令");
    const auto sameAuth = draft.previous && (draft.previous->auth == Auth::Password) == password;
    const auto hint = sameAuth && hasSecret(*draft.previous) ? L"留空保留已保存的凭据"
                     : password ? L"请输入 SSH 密码" : L"可留空，支持 ssh-agent";
    SendDlgItemMessageW(window, IDC_SECRET, EM_SETCUEBANNER, FALSE, reinterpret_cast<LPARAM>(hint));
}

INT_PTR CALLBACK serverDialog(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    theme::styleDialog(window, msg, lp);
    if (const auto brush = theme::dialogBackground(msg, wp, lp)) return brush;
    if (msg == WM_DRAWITEM) {
        theme::drawDialogButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    }
    auto draft = reinterpret_cast<ServerDraft*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        draft = reinterpret_cast<ServerDraft*>(lp);
        SetWindowLongPtrW(window, DWLP_USER, lp);
        SendMessageW(window, DM_SETDEFID, IDOK, 0);
        SetWindowTextW(window, draft->previous ? L"编辑 SSH 服务器" : L"添加 SSH 服务器");
        const auto& server = draft->server;
        for (const auto& [id, value] : {std::pair{IDC_NAME, &server.name}, std::pair{IDC_HOST, &server.host},
                                       std::pair{IDC_USER, &server.user}, std::pair{IDC_KEY_PATH, &server.keyPath}}) {
            SetDlgItemTextW(window, id, value->c_str());
        }
        SetDlgItemInt(window, IDC_PORT, server.port, FALSE);
        const std::pair<int, int> limits[] = {
            {IDC_NAME, 80}, {IDC_HOST, 253}, {IDC_USER, 128}, {IDC_PORT, 5}, {IDC_KEY_PATH, 2048}, {IDC_SECRET, 512}
        };
        for (const auto [id, limit] : limits) SendDlgItemMessageW(window, id, EM_SETLIMITTEXT, limit, 0);
        SendDlgItemMessageW(window, IDC_AUTH, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"SSH 私钥 / ssh-agent"));
        SendDlgItemMessageW(window, IDC_AUTH, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"账号密码"));
        SendDlgItemMessageW(window, IDC_AUTH, CB_SETCURSEL, server.auth == Auth::Password ? 1 : 0, 0);
        SendDlgItemMessageW(window, IDC_KEY_PATH, EM_SETCUEBANNER, FALSE,
                            reinterpret_cast<LPARAM>(L"留空使用默认私钥"));
        CheckDlgButton(window, IDC_ENABLED, (server.enabled || server.needsSetup) ? BST_CHECKED : BST_UNCHECKED);
        setAuthFields(window, *draft);
        return TRUE;
    }
    if (msg != WM_COMMAND || !draft) return FALSE;
    switch (LOWORD(wp)) {
    case IDC_AUTH:
        if (HIWORD(wp) == CBN_SELCHANGE) {
            SetDlgItemTextW(window, IDC_SECRET, L"");
            setAuthFields(window, *draft);
        }
        return TRUE;
    case IDC_BROWSE: {
        std::wstring path(2048, L'\0');
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof(dialog);
        dialog.hwndOwner = window;
        dialog.lpstrFilter = L"SSH 私钥\0*.*\0\0";
        dialog.lpstrFile = path.data();
        dialog.nMaxFile = static_cast<DWORD>(path.size());
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&dialog)) SetDlgItemTextW(window, IDC_KEY_PATH, path.c_str());
        return TRUE;
    }
    case IDOK: {
        auto& server = draft->server;
        server.name = trim(field(window, IDC_NAME));
        server.host = trim(field(window, IDC_HOST));
        if (server.host.size() > 2 && server.host.front() == L'[' && server.host.back() == L']') {
            server.host = server.host.substr(1, server.host.size() - 2);
        }
        server.user = trim(field(window, IDC_USER));
        server.port = static_cast<int>(GetDlgItemInt(window, IDC_PORT, nullptr, FALSE));
        server.auth = SendDlgItemMessageW(window, IDC_AUTH, CB_GETCURSEL, 0, 0) == 1 ? Auth::Password : Auth::Key;
        server.keyPath = server.auth == Auth::Key ? trim(field(window, IDC_KEY_PATH)) : std::wstring{};
        server.enabled = IsDlgButtonChecked(window, IDC_ENABLED) == BST_CHECKED;
        if (!serverAddressValid(server)) {
            message(window, L"请输入有效的主机、用户名和 1–65535 之间的端口。");
            return TRUE;
        }
        if (server.name.empty()) server.name = server.host;
        if (!server.keyPath.empty()) {
            const auto attributes = GetFileAttributesW(server.keyPath.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
                message(window, L"请选择本机的 SSH 私钥文件。");
                return TRUE;
            }
        }
        if (!draft->secret.empty()) SecureZeroMemory(draft->secret.data(), draft->secret.size() * sizeof(wchar_t));
        draft->secret = field(window, IDC_SECRET);
        const auto* old = draft->previous;
        const auto sameEndpoint = old && old->host == server.host && old->user == server.user &&
            old->port == server.port && old->auth == server.auth && old->keyPath == server.keyPath;
        if (server.auth == Auth::Password && draft->secret.empty() && !(sameEndpoint && hasSecret(*old))) {
            message(window, L"请输入此 SSH 账号的密码。");
            return TRUE;
        }
        if (draft->secret.find_first_of(L"\r\n") != std::wstring::npos) {
            message(window, L"SSH 凭据不能包含换行。");
            return TRUE;
        }
        if (!sameEndpoint || !draft->secret.empty()) server.id = guid();
        if (server.id.empty()) {
            message(window, L"无法创建本地服务器记录。");
            return TRUE;
        }
        server.needsSetup = false;
        SetDlgItemTextW(window, IDC_SECRET, L"");
        EndDialog(window, IDOK);
        return TRUE;
    }
    case IDCANCEL:
        SetDlgItemTextW(window, IDC_SECRET, L"");
        EndDialog(window, IDCANCEL);
        return TRUE;
    default:
        return FALSE;
    }
}

INT_PTR CALLBACK settingsDialog(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    theme::styleDialog(window, msg, lp);
    if (const auto brush = theme::dialogBackground(msg, wp, lp)) return brush;
    if (msg == WM_DRAWITEM) {
        theme::drawDialogButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    }
    auto draft = reinterpret_cast<SettingsDraft*>(GetWindowLongPtrW(window, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        draft = reinterpret_cast<SettingsDraft*>(lp);
        SetWindowLongPtrW(window, DWLP_USER, lp);
        SendMessageW(window, DM_SETDEFID, IDOK, 0);
        SetDlgItemInt(window, IDC_INTERVAL, draft->config.interval, FALSE);
        SendDlgItemMessageW(window, IDC_INTERVAL, EM_SETLIMITTEXT, 6, 0);
        CheckDlgButton(window, IDC_AUTO_REFRESH, draft->config.autoRefresh ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, IDC_NTFY_ENABLED, draft->config.ntfyEnabled ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemTextW(window, IDC_NTFY_TOPIC, draft->config.ntfyTopic.c_str());
        SetDlgItemTextW(window, IDC_NTFY_TOKEN, draft->config.ntfyToken.c_str());
        EnableWindow(GetDlgItem(window, IDC_NTFY_TEST), !draft->demo);
        CheckDlgButton(window, IDC_REFRESH_ON_VIEW, draft->config.refreshOnView ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, IDC_REFRESH_WINDOW, draft->config.refreshWindowEnabled ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, IDC_NOTIFICATIONS, draft->config.notifications ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, IDC_AUTOSTART, draft->startup ? BST_CHECKED : BST_UNCHECKED);
        const auto hourLabel = [](int hour) {
            wchar_t buf[16]{};
            std::swprintf(buf, ARRAYSIZE(buf), L"%02d:00", hour);
            return std::wstring(buf);
        };
        for (int h = 0; h < 24; ++h) {
            const auto s = hourLabel(h);
            const auto idx = static_cast<int>(SendDlgItemMessageW(window, IDC_WINDOW_START, CB_ADDSTRING, 0,
                                                                  reinterpret_cast<LPARAM>(s.c_str())));
            SendDlgItemMessageW(window, IDC_WINDOW_START, CB_SETITEMDATA, idx, h);
        }
        for (int h = 1; h <= 24; ++h) {
            const auto s = hourLabel(h);
            const auto idx = static_cast<int>(SendDlgItemMessageW(window, IDC_WINDOW_END, CB_ADDSTRING, 0,
                                                                  reinterpret_cast<LPARAM>(s.c_str())));
            SendDlgItemMessageW(window, IDC_WINDOW_END, CB_SETITEMDATA, idx, h);
        }
        SendDlgItemMessageW(window, IDC_WINDOW_START, CB_SETCURSEL,
                            std::clamp(draft->config.refreshStartHour, 0, 23), 0);
        SendDlgItemMessageW(window, IDC_WINDOW_END, CB_SETCURSEL,
                            std::clamp(draft->config.refreshEndHour, 1, 24) - 1, 0);
        const struct { int value; const wchar_t* label; } presets[] = {
            {75, L"紧凑 (75%)"}, {85, L"较小 (85%)"}, {100, L"标准 (100%)"},
            {115, L"较大 (115%)"}, {130, L"大号 (130%)"}, {145, L"超大 (145%)"}
        };
        int selected = 2;
        bool matched = false;
        for (int i = 0; i < static_cast<int>(std::size(presets)); ++i) {
            const auto idx = static_cast<int>(
                SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_ADDSTRING, 0,
                                    reinterpret_cast<LPARAM>(presets[i].label)));
            SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_SETITEMDATA, idx, presets[i].value);
            if (presets[i].value == draft->config.flyoutCardScale) {
                selected = idx;
                matched = true;
            }
        }
        if (!matched) {
            const auto custom = L"自定义 (" + std::to_wstring(draft->config.flyoutCardScale) + L"%)";
            const auto idx = static_cast<int>(
                SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_ADDSTRING, 0,
                                    reinterpret_cast<LPARAM>(custom.c_str())));
            SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_SETITEMDATA, idx, draft->config.flyoutCardScale);
            selected = idx;
        }
        SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_SETCURSEL, selected, 0);
        const auto syncControls = [window]() {
            const bool automatic = IsDlgButtonChecked(window, IDC_AUTO_REFRESH) == BST_CHECKED;
            const bool winOn = IsDlgButtonChecked(window, IDC_REFRESH_WINDOW) == BST_CHECKED;
            EnableWindow(GetDlgItem(window, IDC_INTERVAL), automatic);
            EnableWindow(GetDlgItem(window, IDC_REFRESH_WINDOW), automatic);
            EnableWindow(GetDlgItem(window, IDC_WINDOW_START), automatic && winOn);
            EnableWindow(GetDlgItem(window, IDC_WINDOW_END), automatic && winOn);
        };
        syncControls();
        EnableWindow(GetDlgItem(window, IDC_AUTOSTART), !draft->demo);
        return TRUE;
    }
    // 定时器只读取本次对话框的结果，不投递包含裸指针的跨线程消息。
    constexpr UINT_PTR testTimer = 17;
    if (msg == WM_DESTROY) KillTimer(window, testTimer);
    if (msg == WM_TIMER && wp == testTimer && draft && draft->test && draft->test->ready.load()) {
        KillTimer(window, testTimer);
        auto result = std::move(draft->test);
        SetDlgItemTextW(window, IDC_NTFY_RESULT, result->message.empty() ? L"推送失败，内部错误。" : result->message.c_str());
        EnableWindow(GetDlgItem(window, IDC_NTFY_TEST), TRUE);
        return TRUE;
    }
    if (msg != WM_COMMAND || !draft) return FALSE;
    const auto checked = [window](int id) { return IsDlgButtonChecked(window, id) == BST_CHECKED; };
    switch (LOWORD(wp)) {
    case IDC_AUTO_REFRESH:
    case IDC_REFRESH_WINDOW:
        if (HIWORD(wp) == BN_CLICKED) {
            const bool automatic = checked(IDC_AUTO_REFRESH);
            const bool winOn = checked(IDC_REFRESH_WINDOW);
            EnableWindow(GetDlgItem(window, IDC_INTERVAL), automatic);
            EnableWindow(GetDlgItem(window, IDC_REFRESH_WINDOW), automatic);
            EnableWindow(GetDlgItem(window, IDC_WINDOW_START), automatic && winOn);
            EnableWindow(GetDlgItem(window, IDC_WINDOW_END), automatic && winOn);
        }
        return TRUE;
    case IDC_NTFY_TEST:
    case IDOK: {
        const bool testing = LOWORD(wp) == IDC_NTFY_TEST;
        if (testing && (draft->test || draft->demo)) return TRUE;
        auto& config = draft->config;
        config.ntfyTopic = field(window, IDC_NTFY_TOPIC);
        config.ntfyToken = field(window, IDC_NTFY_TOKEN);
        config.ntfyEnabled = checked(IDC_NTFY_ENABLED);
        if (!validNtfy(config.ntfyTopic, config.ntfyToken) ||
            ((testing || config.ntfyEnabled) && config.ntfyTopic.empty())) {
            SetDlgItemTextW(window, IDC_NTFY_RESULT, L"请填写有效的 Topic 或完整 URL，检查 Token 及空格、换行。");
            return TRUE;
        }
        if (testing) {
            draft->test = std::make_shared<NtfyResult>();
            if (!SetTimer(window, testTimer, 150, nullptr) ||
                !draft->sender.push(config, L"Slurm 测试", L"手机通知测试成功。", draft->test)) {
                KillTimer(window, testTimer);
                draft->test.reset();
                SetDlgItemTextW(window, IDC_NTFY_RESULT, L"推送失败，队列已满或无法启动后台任务。");
            } else {
                EnableWindow(GetDlgItem(window, IDC_NTFY_TEST), FALSE);
                SetDlgItemTextW(window, IDC_NTFY_RESULT, L"正在发送测试通知…");
            }
            return TRUE;
        }
        config.autoRefresh = checked(IDC_AUTO_REFRESH);
        const bool refreshOnView = checked(IDC_REFRESH_ON_VIEW);
        int interval = draft->config.interval;
        if (config.autoRefresh) {
            interval = static_cast<int>(GetDlgItemInt(window, IDC_INTERVAL, nullptr, FALSE));
            if (interval < Config::minimumInterval || interval > Config::maximumInterval) {
                message(window, L"请输入 " + std::to_wstring(Config::minimumInterval) + L"–" +
                                std::to_wstring(Config::maximumInterval) + L" 秒之间的刷新间隔。");
                return TRUE;
            }
        }
        draft->config.interval = interval;
        draft->config.refreshOnView = refreshOnView;
        draft->config.refreshWindowEnabled = checked(IDC_REFRESH_WINDOW);
        if (const auto s = SendDlgItemMessageW(window, IDC_WINDOW_START, CB_GETCURSEL, 0, 0); s != CB_ERR) {
            const auto val = static_cast<int>(SendDlgItemMessageW(window, IDC_WINDOW_START, CB_GETITEMDATA, s, 0));
            draft->config.refreshStartHour = std::clamp(val, 0, 23);
        }
        if (const auto e = SendDlgItemMessageW(window, IDC_WINDOW_END, CB_GETCURSEL, 0, 0); e != CB_ERR) {
            const auto val = static_cast<int>(SendDlgItemMessageW(window, IDC_WINDOW_END, CB_GETITEMDATA, e, 0));
            draft->config.refreshEndHour = std::clamp(val, 1, 24);
        }
        draft->config.notifications = checked(IDC_NOTIFICATIONS);
        draft->startup = checked(IDC_AUTOSTART);
        const auto scaleIndex = SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_GETCURSEL, 0, 0);
        if (scaleIndex != CB_ERR) {
            const auto val = static_cast<int>(
                SendDlgItemMessageW(window, IDC_CARD_SCALE, CB_GETITEMDATA, scaleIndex, 0));
            if (val > 0) draft->config.flyoutCardScale = std::clamp(val, 70, 150);
        }
        EndDialog(window, IDOK);
        return TRUE;
    }
    case IDCANCEL:
        EndDialog(window, IDCANCEL);
        return TRUE;
    default:
        return FALSE;
    }
}

std::wstring rowKey(const Row& row) {
    if (!row.server) return {};
    if (row.job) return row.server->id + L"/" + row.job->id + L"/" + row.job->end;
    if (row.partition) return row.server->id + L"/" + row.partition->name;
    return row.server->id;
}

// 数组和异构作业保留各自的 ID，避免通过原始 ID 误匹配其他任务。
std::wstring_view dismissalAlias(const Job& job) {
    if (job.rawId == job.id || job.id.find_first_of(L"_+[") != std::wstring::npos) return {};
    return job.rawId;
}

bool isDismissed(std::wstring_view serverId, const Job& job, const std::unordered_set<std::wstring>& dismissed) {
    if (dismissed.empty()) return false;
    if (dismissed.contains(completionKey(serverId, job.id, job.end))) return true;
    const auto ended = job.end.empty() ? job.awaitingSince : accountingTime(job.end);
    if (ended <= 0) return false;

    // 兼容临时结束时间与 sacct 返回时间的偏差，同时保留服务器和作业的匹配约束。
    constexpr std::time_t tolerance = 24 * 60 * 60;
    const auto alias = dismissalAlias(job);
    return std::any_of(dismissed.begin(), dismissed.end(), [&](std::wstring_view key) {
        const auto first = key.find(L'/'), last = key.rfind(L'/');
        if (first == last) return false;
        const auto id = key.substr(first + 1, last - first - 1);
        if (id != job.id && (alias.empty() || id != alias)) return false;
        if (!sameServerId(key.substr(0, first), serverId)) return false;
        const auto stamp = accountingTime(key.substr(last + 1));
        return stamp > 0 && std::abs(std::difftime(ended, stamp)) <= tolerance;
    });
}

std::wstring refreshHours(const Config& config) {
    wchar_t hours[16]{};
    std::swprintf(hours, ARRAYSIZE(hours), L"%02d:00–%02d:00",
                  std::clamp(config.refreshStartHour, 0, 23), std::clamp(config.refreshEndHour, 1, 24));
    return hours;
}

const wchar_t* buttonName(int command) {
    switch (command) {
    case Refresh: return L"刷新";
    case Pause: return L"暂停";
    case Settings: return L"设置";
    case Jobs: return L"我的作业";
    case Partitions: return L"集群分区";
    case Servers: return L"服务器";
    case AddServer: case FirstServer: return L"添加服务器";
    case ImportServers: case FirstImport: return L"导入 Xshell";
    case EditServer: return L"编辑";
    case VerifyServer: return L"核验主机";
    case RemoveServer: return L"删除";
    case ClearFinished: return L"清除已完成";
    default: return L"";
    }
}

} // namespace

App::App(HINSTANCE instance, bool demo, std::wstring file)
    : instance_(instance), demo_(demo), file_(std::move(file)),
      config_(demo ? Config{} : loadConfig(file_)) {
    if (!demo_) {
        persistedFinished_ = loadFinishedJobs(finishedPath());
        std::unordered_set<std::wstring> activeServers;
        for (const auto& s : config_.servers) activeServers.insert(s.id);
        bool dirty = false;
        for (auto it = persistedFinished_.begin(); it != persistedFinished_.end();) {
            if (!activeServers.contains(it->first)) {
                it = persistedFinished_.erase(it);
                dirty = true;
                continue;
            }
            const auto before = it->second.size();
            std::erase_if(it->second, [&](const Job& job) {
                return isDismissed(it->first, job, config_.dismissed);
            });
            if (it->second.size() != before) dirty = true;
            if (it->second.empty()) it = persistedFinished_.erase(it);
            else ++it;
        }
        if (dirty) saveFinished();
    }
}

int App::run() {
    const auto mutexName = demo_ ? L"Local\\SlurmMonitor.Windows.Demo" : L"Local\\SlurmMonitor.Windows";
    const wchar_t* windowName = demo_ ? L"SlurmMonitor.Windows.Demo.Main" : mainClass;
    Handle mutex(CreateMutexW(nullptr, FALSE, mutexName));
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const auto duplicate = FindWindowW(windowName, nullptr)) PostMessageW(duplicate, openMessage, 0, 0);
        return 0;
    }
    theme::reload();
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    icon_ = LoadIconW(instance_, MAKEINTRESOURCEW(IDI_MONITOR));
    taskbarCreated_ = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.hInstance = instance_;
    wc.hIcon = icon_;
    wc.hIconSm = icon_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpfnWndProc = mainProc;
    wc.lpszClassName = windowName;
    if (!RegisterClassExW(&wc)) return 1;
    wc.lpfnWndProc = flyoutProc;
    wc.lpszClassName = flyoutClass;
    wc.style = CS_DROPSHADOW;
    if (!RegisterClassExW(&wc)) return 1;

    RECT screen{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &screen, 0);
    const auto dpi = GetDpiForSystem();
    const int w = std::min(scaled(1032, dpi), static_cast<int>(screen.right - screen.left) - 32);
    const int h = std::min(scaled(630, dpi), static_cast<int>(screen.bottom - screen.top) - 32);
    main_ = CreateWindowExW(WS_EX_CONTROLPARENT, windowName, L"Slurm 集群监控",
                           WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                           screen.left + (screen.right - screen.left - w) / 2,
                           screen.top + (screen.bottom - screen.top - h) / 2,
                           w, h, nullptr, nullptr, instance_, this);
    if (!main_) return 1;
    decorateWindow(main_);
    if (demo_) seedDemo();
    layoutDashboard();
    redraw();
    putTrayIcon();
    if (!inTray_) showDashboard();
    if (demo_) showFlyout(false);
    if (!demo_) restart();
    SetTimer(main_, historyTimer, 15000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (convergence_.translate(msg)) continue;
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_F5) {
            command(Refresh);
            continue;
        }
        if (flyout_ && IsWindowVisible(flyout_) && (msg.hwnd == flyout_ || IsChild(flyout_, msg.hwnd))) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
                hideFlyout();
                continue;
            }
            if (IsDialogMessageW(flyout_, &msg)) continue;
        }
        if (msg.hwnd == list_ && msg.message == WM_KEYDOWN && msg.wParam == VK_DELETE && page_ == Page::Jobs) {
            if (const auto* row = selected()) {
                if (jobFilter_ == 3) clearFinished(row);
                else if (row->job && row->job->state == L"AWAITING_ACCOUNTING") dismissAwaiting(*row);
            }
            continue;
        }
        if (IsWindowVisible(main_) && (msg.hwnd == main_ || IsChild(main_, msg.hwnd)) &&
            IsDialogMessageW(main_, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (!closing_) quit();
    return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK App::mainProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        app->main_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    return app ? app->mainMessage(msg, wp, lp) : DefWindowProcW(window, msg, wp, lp);
}

LRESULT App::mainMessage(UINT msg, WPARAM wp, LPARAM lp) {
    // 销毁期间禁止重新启动采集或创建托盘窗口。
    if (closing_ && (msg == WM_TIMER || msg == trayMessage || msg == trayMenuMessage ||
                     msg == openMessage || msg == taskbarCreated_)) return 0;
    if (msg == WM_NCDESTROY) {
        const auto window = main_;
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        main_ = nullptr;
        return DefWindowProcW(window, msg, wp, lp);
    }
    if (msg == taskbarCreated_ && taskbarCreated_) {
        putTrayIcon();
        if (!inTray_ && !IsWindowVisible(main_)) showDashboard();
        else if (flyout_ && IsWindowVisible(flyout_)) positionFlyout();
        return 0;
    }
    switch (msg) {
    case WM_CREATE: createDashboard(); return 0;
    case WM_PAINT: paintDashboard(); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_DRAWITEM: buttonDraw(*reinterpret_cast<DRAWITEMSTRUCT*>(lp)); return TRUE;
    case WM_MEASUREITEM: {
        auto& item = *reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        if (item.CtlID == Filter) {
            item.itemHeight = scaled(29, mainDpi_);
            return TRUE;
        }
        break;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) layoutDashboard();
        return 0;
    case WM_DISPLAYCHANGE:
        if (flyout_ && IsWindowVisible(flyout_)) positionFlyout();
        break;
    case WM_TIMER:
        if (wp == trustTimer && trustPostFailed_.exchange(false)) {
            if (trustThread_.joinable()) trustThread_.join();
            KillTimer(main_, trustTimer);
            trustStop_.reset();
            trustId_.clear();
            redraw();
            if (!closing_) message(main_, L"SSH 主机核验异常或无法投递结果。");
        }
        if (wp == historyTimer) {
            const auto cutoff = std::time(nullptr) - historyWindow;
            const bool expired = std::any_of(overview_.awaiting.begin(), overview_.awaiting.end(), [&](const auto& row) {
                return row.job->awaitingSince <= cutoff;
            });
            if (expired) redraw();
            const auto count = config_.dismissed.size();
            pruneDismissed(config_, std::time(nullptr));
            if (config_.dismissed.size() != count && !demo_) saveConfig(file_, config_);
        }
        if (wp == refreshAnimTimer) {
            if (!refreshing_) {
                syncRefreshTimer();
                return 0;
            }
            if (flyout_ && IsWindowVisible(flyout_)) {
                RECT rc{};
                GetClientRect(flyout_, &rc);
                rc.top = std::max<LONG>(0, rc.bottom - scaled(flyoutFooter, flyoutDpi_));
                InvalidateRect(flyout_, &rc, FALSE);
            }
            if (IsWindowVisible(main_)) {
                RECT rc{};
                GetClientRect(main_, &rc);
                rc.top = std::max<LONG>(0, rc.bottom - scaled(mainFooter, mainDpi_));
                InvalidateRect(main_, &rc, FALSE);
            }
            return 0;
        }
        return 0;
    case WM_DWMCOLORIZATIONCOLORCHANGED: applyTheme(); return 0;
    case WM_SETTINGCHANGE:
        if (lp && lstrcmpiW(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) applyTheme();
        else if (flyout_ && flyoutTransparencyEnabled_ != theme::transparencyEnabled()) updateFlyoutTheme();
        if (wp == SPI_SETWORKAREA && flyout_ && IsWindowVisible(flyout_)) positionFlyout();
        break;
    case WM_GETMINMAXINFO: {
        auto& size = *reinterpret_cast<MINMAXINFO*>(lp);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        GetMonitorInfoW(MonitorFromWindow(main_, MONITOR_DEFAULTTONEAREST), &info);
        size.ptMinTrackSize.x = std::min(scaled(minimumWidth, mainDpi_), static_cast<int>(info.rcWork.right - info.rcWork.left));
        size.ptMinTrackSize.y = std::min(scaled(minimumHeight, mainDpi_), static_cast<int>(info.rcWork.bottom - info.rcWork.top));
        return 0;
    }
    case WM_DPICHANGED: {
        mainDpi_ = HIWORD(wp);
        mainFonts_.load(mainDpi_);
        setTableMetrics();
        const auto& r = *reinterpret_cast<RECT*>(lp);
        SetWindowPos(main_, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == Filter) {
            if (HIWORD(wp) == CBN_SELCHANGE) {
                jobFilter_ = static_cast<int>(SendMessageW(filter_, CB_GETCURSEL, 0, 0));
                selection_.clear();
                rowFocus_.clear();
                updateRows();
                InvalidateRect(main_, nullptr, FALSE);
            }
        } else {
            command(LOWORD(wp));
        }
        return 0;
    case WM_NOTIFY: return listNotification(reinterpret_cast<NMHDR*>(lp));
    case WM_CLOSE:
        if (inTray_) ShowWindow(main_, SW_HIDE);
        else quit();
        return 0;
    case WM_QUERYENDSESSION: return TRUE;
    case WM_ENDSESSION: if (wp) quit(); return 0;
    case WM_DESTROY:
        shutdown();
        KillTimer(main_, historyTimer);
        if (tableSpacing_) {
            ListView_SetImageList(list_, nullptr, LVSIL_SMALL);
            ImageList_Destroy(tableSpacing_);
            tableSpacing_ = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    case monitorMessage: receive(reinterpret_cast<Update*>(lp)); return 0;
    case trustMessage: finishTrust(reinterpret_cast<TrustResult*>(lp)); return 0;
    case openMessage: showDashboard(); return 0;
    case trayMenuMessage: trayMenu(wp != 0); return 0;
    case trayMessage:
        trayEvent(LOWORD(lp));
        return 0;
    default: break;
    }
    return DefWindowProcW(main_, msg, wp, lp);
}

void App::createDashboard() {
    mainDpi_ = GetDpiForWindow(main_);
    mainFonts_.load(mainDpi_);
    for (const auto id : mainButtons) {
        CreateWindowExW(0, WC_BUTTONW, buttonName(id), WS_CHILD | WS_TABSTOP | BS_OWNERDRAW,
                        0, 0, 0, 0, main_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
        theme::trackButton(GetDlgItem(main_, id));
    }
    filter_ = CreateWindowExW(0, WC_COMBOBOXW, L"", WS_CHILD | WS_TABSTOP | CBS_DROPDOWNLIST |
                              CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
                              0, 0, 0, 0, main_, reinterpret_cast<HMENU>(Filter), instance_, nullptr);
    for (const auto label : {L"活跃作业", L"运行中", L"排队中", L"最近结束"}) {
        SendMessageW(filter_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    }
    SendMessageW(filter_, CB_SETCURSEL, 0, 0);
    list_ = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA |
                            LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER | LVS_SHAREIMAGELISTS,
                            0, 0, 0, 0, main_, reinterpret_cast<HMENU>(Table), instance_, nullptr);
    ListView_SetExtendedListViewStyle(list_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    theme::styleList(list_);
    SetWindowSubclass(ListView_GetHeader(list_), listHeaderPaint, 1, 0);
    setTableMetrics();
    setupColumns();
}

void App::setTableMetrics() {
    SendMessageW(list_, WM_SETFONT, reinterpret_cast<WPARAM>(mainFonts_.get(Font::Body)), TRUE);
    SendMessageW(ListView_GetHeader(list_), WM_SETFONT, reinterpret_cast<WPARAM>(mainFonts_.get(Font::Detail)), TRUE);
    SendMessageW(filter_, WM_SETFONT, reinterpret_cast<WPARAM>(mainFonts_.get(Font::Body)), TRUE);
    SendMessageW(filter_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scaled(28, mainDpi_));
    SendMessageW(filter_, CB_SETITEMHEIGHT, 0, scaled(29, mainDpi_));

    // Give report rows enough vertical padding while retaining native keyboard and scroll handling.
    if (const auto spacing = ImageList_Create(1, scaled(35, mainDpi_), ILC_COLOR32, 0, 1)) {
        ListView_SetImageList(list_, spacing, LVSIL_SMALL);
        if (tableSpacing_) ImageList_Destroy(tableSpacing_);
        tableSpacing_ = spacing;
    }
}

void App::setupColumns() {
    while (Header_GetItemCount(ListView_GetHeader(list_)) > 0) ListView_DeleteColumn(list_, 0);
    const auto set = [&](std::initializer_list<const wchar_t*> names) {
        int index = 0;
        for (const auto name : names) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = const_cast<wchar_t*>(name);
            column.cx = scaled(100, mainDpi_);
            ListView_InsertColumn(list_, index++, &column);
        }
    };
    switch (page_) {
    case Page::Jobs: set({L"服务器", L"作业", L"状态", L"进度", L"已耗时", L"CPU 实际 / 配额", L"内存 实际 / 配额", L"分区"}); break;
    case Page::Partitions: set({L"服务器", L"分区", L"状态", L"空闲节点 / 总数", L"空闲 CPU / 总数"}); break;
    case Page::Servers: set({L"服务器", L"SSH 账号", L"认证", L"状态", L"最近成功", L"采集详情"}); break;
    }
}

LRESULT App::listNotification(NMHDR* header) {
    if (!header || !list_ || header->hwndFrom != list_) return 0;
    switch (header->code) {
    case LVN_GETDISPINFOW: {
        auto& item = reinterpret_cast<NMLVDISPINFOW*>(header)->item;
        if ((item.mask & LVIF_TEXT) && item.pszText && item.pszText != LPSTR_TEXTCALLBACKW && item.cchTextMax > 0) {
            item.pszText[0] = L'\0';
            if (item.iItem >= 0 && item.iItem < static_cast<int>(rows_.size())) {
                const auto text = rowText(rows_[item.iItem], item.iSubItem);
                auto count = std::min(text.size(), static_cast<size_t>(item.cchTextMax - 1));
                if (count < text.size() && count > 0 && IS_HIGH_SURROGATE(text[count - 1])) --count;
                std::copy_n(text.data(), count, item.pszText);
                item.pszText[count] = L'\0';
            }
        }
        return 0;
    }
    case LVN_ODSTATECHANGED:
    case LVN_ITEMCHANGED:
        if (!updatingRows_) {
            const auto* row = selected();
            selection_ = row ? rowKey(*row) : L"";
            const int focused = ListView_GetNextItem(list_, -1, LVNI_FOCUSED);
            rowFocus_ = focused >= 0 && focused < static_cast<int>(rows_.size()) ? rowKey(rows_[focused]) : L"";
            updateServerActions(row);
            InvalidateRect(main_, nullptr, FALSE);
        }
        return 0;
    case NM_DBLCLK: {
        const auto index = reinterpret_cast<NMITEMACTIVATE*>(header)->iItem;
        if (page_ == Page::Jobs && index >= 0 && index < static_cast<int>(rows_.size())) {
            openConvergence(main_, rows_[index]);
        } else if (page_ == Page::Servers) {
            editServer(false);
        }
        return 0;
    }
    case NM_RCLICK: {
        const auto* hit = reinterpret_cast<NMITEMACTIVATE*>(header);
        if (hit->iItem < 0 || hit->iItem >= static_cast<int>(rows_.size())) return 0;
        POINT screenPt = hit->ptAction;
        ClientToScreen(list_, &screenPt);
        const auto& row = rows_[hit->iItem];
        if (page_ == Page::Jobs && row.server && row.job) {
            showJobMenu(main_, row, screenPt);
        } else if (page_ == Page::Servers && row.server) {
            showServerColorMenu(main_, row.server->id, screenPt);
        }
        return 0;
    }
    case NM_CUSTOMDRAW: {
        auto& draw = *reinterpret_cast<NMLVCUSTOMDRAW*>(header);
        if (draw.nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (draw.nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
            const auto row = draw.nmcd.dwItemSpec;
            draw.clrTextBk = row % 2 ? theme::surfaceAlt : theme::paper;
            draw.clrText = theme::body;
            return CDRF_NOTIFYSUBITEMDRAW;
        }
        if (draw.nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
            draw.clrText = theme::body;
            const auto index = draw.nmcd.dwItemSpec;
            if (index >= rows_.size() || !rows_[index].server) return CDRF_DODEFAULT;
            if (ListView_GetItemState(list_, static_cast<int>(index), LVIS_SELECTED)) {
                draw.clrTextBk = theme::blueTint;
                return CDRF_DODEFAULT;
            }
            if ((draw.iSubItem == 2 || draw.iSubItem == 3) && index < rows_.size() && rows_[index].job) {
                const auto& job = *rows_[index].job;
                draw.clrText = draw.iSubItem == 2 ? theme::jobColor(job.state)
                             : job.multiTask() ? theme::blue : theme::muted;
            } else if (page_ == Page::Servers && draw.iSubItem == 3 && index < rows_.size()) {
                const auto& server = *rows_[index].server;
                if (server.needsSetup) draw.clrText = theme::amber;
                else if (server.enabled && !config_.paused) {
                    if (const auto* data = snapshot(server)) {
                        draw.clrText = !data->error.empty() ? theme::red
                                      : !data->warning.empty() ? theme::amber : theme::green;
                    }
                }
            }
            return CDRF_DODEFAULT;
        }
        return CDRF_DODEFAULT;
    }
    default: return 0;
    }
}

const Snapshot* App::snapshot(const Server& server) const {
    const auto found = snapshots_.find(server.id);
    return found == snapshots_.end() ? nullptr : &found->second;
}

const Row* App::selected() const {
    const auto i = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    return i >= 0 && i < static_cast<int>(rows_.size()) ? &rows_[i] : nullptr;
}

std::wstring App::rowText(const Row& row, int column) const {
    if (!row.server || column < 0 || column >= (page_ == Page::Jobs ? 8 : page_ == Page::Partitions ? 5 : 6)) return {};
    if (!column) return row.server->name;
    if (const auto* j = row.job) {
        switch (column) {
        case 1: return j->name + L"  #" + j->id;
        case 2: return stateText(j->state);
        case 3: return j->taskProgress();
        case 4: return j->elapsed;
        case 5: return j->cpu();
        case 6: return j->memory();
        case 7: return j->partition;
        }
    }
    if (const auto* p = row.partition) {
        const auto pair = [](int a, int b) { return std::to_wstring(a) + L" / " + std::to_wstring(b); };
        switch (column) {
        case 1: return p->name;
        case 2: {
            auto state = p->availability == L"up" ? L"可用" : p->availability == L"down" ? L"停用"
                       : p->availability == L"drain" ? L"排空" : p->availability;
            if (const auto* data = snapshot(*row.server); data && data->partitionsStale) state += L" · 旧数据";
            return state;
        }
        case 3: return pair(p->idleNodes, p->totalNodes);
        case 4: return pair(p->idleCores, p->totalCores);
        }
    }
    const auto* data = snapshot(*row.server);
    switch (column) {
    case 1: return serverAddress(*row.server);
    case 2: return row.server->auth == Auth::Password ? L"密码" : L"私钥";
    case 3:
        if (row.server->needsSetup) return L"待配置";
        if (!row.server->enabled) return L"已停用";
        if (config_.paused) return L"已暂停";
        if (row.server->id == trustId_) return L"核验中";
        if (!data) return L"连接中";
        if (!data->error.empty()) return L"异常";
        return data->warning.empty() ? L"在线" : L"部分数据";
    case 4: return timeText(data ? data->sampled : 0);
    case 5:
        if (row.server->needsSetup) return L"编辑连接，填写凭据后启用";
        if (!data) return L"";
        if (!data->error.empty()) return data->error;
        if (!data->warning.empty()) return data->warning;
        return std::to_wstring(data->active.size()) + L" 个活跃作业";
    default: return L"";
    }
}

std::wstring App::status() const {
    if (config_.paused) return L"监控已暂停";
    if (demo_) return L"演示数据";
    if (config_.servers.empty()) return L"待配置服务器";
    if (!overview_.enabled) {
        const auto incomplete = std::count_if(config_.servers.begin(), config_.servers.end(),
                                              [](const auto& server) { return server.needsSetup; });
        return incomplete ? std::to_wstring(incomplete) + L" 台服务器待配置" : L"没有启用的服务器";
    }
    if (refreshing_) return L"正在采集…";
    if (!config_.autoRefresh) {
        if (overview_.issues) return std::to_wstring(overview_.issues) + L" 台服务器异常";
        return config_.refreshOnView ? L"点击查看时刷新" : L"仅手动刷新";
    }
    // 非刷新时段没有首轮样本时，也明确显示当前调度状态。
    if (config_.refreshWindowEnabled && !withinRefreshWindow(config_, std::time(nullptr))) {
        return L"非刷新时段 · " + refreshHours(config_);
    }
    if (!overview_.online && !overview_.issues) return L"正在采集…";
    if (overview_.issues) return std::to_wstring(overview_.issues) + L" 台服务器异常";
    if (overview_.partial) return L"部分数据暂不可用";
    return std::to_wstring(overview_.online) + L" / " + std::to_wstring(overview_.enabled) + L" 台在线" +
           (config_.refreshOnView ? L" · 定时及查看刷新" : L" · 定时刷新");
}

std::wstring App::jobTally() const {
    return L"运行 " + std::to_wstring(overview_.running.size()) + L" · 排队 " +
           std::to_wstring(overview_.pending.size());
}

std::wstring App::footer() const {
    if (const auto* row = selected()) {
        if (const auto* j = row->job) {
            std::wstring value = row->server->name + L"  ·  #" + j->id + L"  ·  " + j->name;
            if (j->multiTask()) {
                value += L"  ·  串行任务 " + j->taskProgress();
                if (!j->taskName.empty()) value += L"（" + j->taskName + L"）";
            }
            if (!j->nodes.empty() && j->nodes != L"None assigned") value += L"  ·  节点 " + j->nodes;
            if (!j->limit.empty()) value += L"  ·  限时 " + j->limit;
            if (!j->end.empty()) value += L"  ·  结束 " + timeText(accountingTime(j->end));
            if (!j->detail.empty() && j->detail != L"None") value += L"  ·  " + j->detail;
            return value;
        }
        if (const auto* p = row->partition) {
            const auto* data = snapshot(*row->server);
            if (data) {
                auto value = row->server->name + L" · " + p->name +
                             (data->partitionsStale ? L" · 上次可用采样 " : L" · 分区采样 ") +
                             timeText(data->partitionsSampled);
                if (!data->partitionsError.empty()) value += L" · " + data->partitionsError;
                return value;
            }
        }
        if (page_ == Page::Servers) {
            const auto error = rowText(*row, 5);
            if (!error.empty()) return error;
        }
    }
    if (page_ == Page::Partitions) return L"选择分区查看该服务器的采样时间和状态";
    if (overview_.issues) return L"采集异常时保留最近一份数据。可在「服务器」页查看详情。";
    if (page_ == Page::Jobs && jobFilter_ == 3) return L"最近 2 小时结束的作业";
    auto text = L"最近成功  " + timeText(overview_.latest);
    if (config_.autoRefresh) text += L" · 每 " + std::to_wstring(config_.interval) + L" 秒刷新";
    if (config_.refreshOnView) text += L" · 点击查看时刷新";
    else if (!config_.autoRefresh) text += L" · 仅手动刷新";
    if (config_.refreshWindowEnabled && config_.autoRefresh) {
        text += L" · 时段 " + refreshHours(config_);
    }
    return text;
}

void App::discardRows() {
    cachedChipsDirty_ = true;
    overview_ = {};
    flyoutRunning_.clear();
    flyoutPending_.clear();
    flyoutOther_.clear();
    flyoutAwaiting_.clear();
    flyoutRecent_.clear();
    rows_.clear();
}

void App::updateOverview() {
    cachedChipsDirty_ = true;
    overview_ = {};
    const auto cutoff = std::time(nullptr) - historyWindow;
    std::erase_if(dismissedAwaiting_, [&](const auto& item) { return item.second <= cutoff; });
    for (const auto& server : config_.servers) {
        if (!server.enabled) continue;
        ++overview_.enabled;
        const auto* data = snapshot(server);
        auto nodes = summarizeServerNodes(server, data);
        overview_.idleNodes += nodes.idleNodes;
        overview_.totalNodes += nodes.totalNodes;
        overview_.serverNodes.push_back(std::move(nodes));
        std::unordered_set<std::wstring_view> recentIds, shownActiveIds;
        const auto addIds = [](std::unordered_set<std::wstring_view>& ids, const Job& job) {
            ids.insert(job.id);
            if (!job.rawId.empty() && job.rawId != job.id &&
                !job.id.starts_with(job.rawId + L"_") && !job.id.starts_with(job.rawId + L"+")) {
                ids.insert(job.rawId);
            }
        };
        const auto matchesIds = [](const std::unordered_set<std::wstring_view>& ids, const Job& job) {
            if (ids.contains(job.id)) return true;
            return !job.rawId.empty() && job.rawId != job.id &&
                   !job.id.starts_with(job.rawId + L"_") && !job.id.starts_with(job.rawId + L"+") &&
                   ids.contains(job.rawId);
        };
        if (const auto saved = persistedFinished_.find(server.id); saved != persistedFinished_.end()) {
            for (const auto& job : saved->second) {
                if (!isDismissed(server.id, job, config_.dismissed)) addIds(recentIds, job);
            }
        }
        if (data) {
            for (const auto& job : data->recent) {
                if (!isDismissed(server.id, job, config_.dismissed)) addIds(recentIds, job);
            }
            if (!data->error.empty()) ++overview_.issues;
            else {
                ++overview_.online;
                if (!data->warning.empty()) ++overview_.partial;
            }
            overview_.latest = std::max(overview_.latest, data->sampled);
            for (const auto& job : data->active) {
                if (job.state == L"COMPLETING" && matchesIds(recentIds, job)) continue;
                addIds(shownActiveIds, job);
                if (job.running()) overview_.running.push_back({&server, &job, nullptr});
                else if (job.pending()) overview_.pending.push_back({&server, &job});
                else overview_.other.push_back({&server, &job});
            }
            for (const auto& job : data->awaiting) {
                if (job.awaitingSince <= cutoff) continue;
                if (matchesIds(shownActiveIds, job) || matchesIds(recentIds, job)) continue;
                if (isDismissed(server.id, job, config_.dismissed)) continue;
                const auto key = server.id + L"|" + job.id;
                const auto dismissed = dismissedAwaiting_.find(key);
                if (dismissed != dismissedAwaiting_.end() && job.awaitingSince <= dismissed->second) continue;
                overview_.awaiting.push_back({&server, &job});
            }
        }
        std::unordered_set<std::wstring> confirmedIds;
        if (data) {
            for (const auto& job : data->recent) {
                if (job.state != L"ENDED_UNCONFIRMED") confirmedIds.insert(job.id);
            }
        }
        const auto finishedSuppressed = [&](const Job& job) {
            if (isDismissed(server.id, job, config_.dismissed)) return true;
            const auto d = dismissedAwaiting_.find(server.id + L"|" + job.id);
            if (d == dismissedAwaiting_.end()) return false;
            const auto stamp = job.awaitingSince > 0 ? job.awaitingSince : accountingTime(job.end);
            return stamp <= d->second + 300;
        };
        std::unordered_set<std::wstring> seen;
        if (const auto saved = persistedFinished_.find(server.id); saved != persistedFinished_.end()) {
            for (const auto& job : saved->second) {
                if (matchesIds(shownActiveIds, job) || finishedSuppressed(job)) continue;
                if (job.state == L"ENDED_UNCONFIRMED" && confirmedIds.contains(job.id)) continue;
                if (seen.insert(completionKey(server.id, job.id, job.end)).second) {
                    overview_.recent.push_back({&server, &job});
                }
            }
        }
        if (data) {
            for (const auto& job : data->recent) {
                if (accountingTime(job.end) <= cutoff) continue;
                if (matchesIds(shownActiveIds, job) || finishedSuppressed(job)) continue;
                if (seen.insert(completionKey(server.id, job.id, job.end)).second) {
                    overview_.recent.push_back({&server, &job});
                }
            }
        }
    }
    std::stable_sort(overview_.recent.begin(), overview_.recent.end(),
                     [](const Row& a, const Row& b) { return a.job->end > b.job->end; });
    flyoutRunning_.clear();
    flyoutPending_.clear();
    flyoutOther_.clear();
    flyoutAwaiting_.clear();
    flyoutRecent_.clear();
    const bool filtered = flyoutFilterActive();
    const auto keep = [&](const Row& row) { return !filtered || flyoutServerChecked(row.server->id); };
    for (const auto& row : overview_.running) if (keep(row)) flyoutRunning_.push_back(row);
    for (const auto& row : overview_.pending) if (keep(row)) flyoutPending_.push_back(row);
    for (const auto& row : overview_.other) if (keep(row)) flyoutOther_.push_back(row);
    for (const auto& row : overview_.awaiting) if (keep(row)) flyoutAwaiting_.push_back(row);
    for (const auto& row : overview_.recent) if (keep(row)) flyoutRecent_.push_back(row);
}

const ServerNodes* App::displayedNodes(int direction) const {
    const auto& nodes = overview_.serverNodes;
    const int count = static_cast<int>(nodes.size());
    if (!count) return nullptr;
    const int current = static_cast<int>(selectedServerIndex(nodes, config_.selectedServer));
    return &nodes[(current + direction + count) % count];
}

void App::selectNodes(int direction) {
    if (overview_.serverNodes.size() < 2) return;
    auto previous = std::exchange(config_.selectedServer, displayedNodes(direction)->id);
    if (!demo_ && !saveConfig(file_, config_)) {
        config_.selectedServer = std::move(previous);
        message(main_, L"无法保存所选服务器。请检查 LocalAppData 的写入权限。");
        return;
    }
    layoutFlyout();
}

void App::updateRows() {
    updatingRows_ = true;
    rows_.clear();
    if (page_ == Page::Jobs && jobFilter_ == 3) rows_ = overview_.recent;
    else for (const auto& server : config_.servers) {
        if (page_ == Page::Servers) {
            rows_.push_back({&server});
            continue;
        }
        const auto* data = server.enabled ? snapshot(server) : nullptr;
        if (!data) continue;
        if (page_ == Page::Partitions) {
            for (const auto& partition : data->partitions) rows_.push_back({&server, nullptr, &partition});
        } else {
            for (const auto& job : data->active) {
                if ((jobFilter_ == 1 && !job.running()) || (jobFilter_ == 2 && !job.pending())) continue;
                rows_.push_back({&server, &job});
            }
        }
    }
    if (page_ == Page::Jobs && jobFilter_ == 0) {
        rows_.insert(rows_.end(), overview_.awaiting.begin(), overview_.awaiting.end());
    }
    const int count = static_cast<int>(rows_.size());
    const auto findIndex = [&](const std::wstring& key) {
        if (key.empty()) return -1;
        const auto match = std::find_if(rows_.begin(), rows_.end(), [&](const auto& row) { return rowKey(row) == key; });
        return match == rows_.end() ? -1 : static_cast<int>(match - rows_.begin());
    };
    int selectedIndex = findIndex(selection_);
    if (selectedIndex < 0 && page_ == Page::Servers && count) selectedIndex = 0;
    int focusedIndex = findIndex(rowFocus_);
    if (focusedIndex < 0) focusedIndex = selectedIndex;
    const int oldSelected = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    const int oldFocused = ListView_GetNextItem(list_, -1, LVNI_FOCUSED);
    if (oldSelected >= 0 && oldSelected != selectedIndex) ListView_SetItemState(list_, oldSelected, 0, LVIS_SELECTED);
    if (oldFocused >= 0 && oldFocused != focusedIndex) ListView_SetItemState(list_, oldFocused, 0, LVIS_FOCUSED);
    ListView_SetItemCountEx(list_, count, LVSICF_NOSCROLL | LVSICF_NOINVALIDATEALL);
    if (selectedIndex >= 0) ListView_SetItemState(list_, selectedIndex, LVIS_SELECTED, LVIS_SELECTED);
    if (focusedIndex >= 0) ListView_SetItemState(list_, focusedIndex, LVIS_FOCUSED, LVIS_FOCUSED);
    selection_ = selectedIndex >= 0 ? rowKey(rows_[selectedIndex]) : L"";
    rowFocus_ = focusedIndex >= 0 ? rowKey(rows_[focusedIndex]) : L"";
    updatingRows_ = false;
    updateServerActions(selectedIndex >= 0 ? &rows_[selectedIndex] : nullptr);
    for (const auto id : {AddServer, ImportServers}) {
        EnableWindow(GetDlgItem(main_, id), !demo_ && config_.servers.size() < Config::maximumServers);
    }
    EnableWindow(GetDlgItem(main_, Refresh), !config_.paused && overview_.enabled);
    EnableWindow(GetDlgItem(main_, Pause), overview_.enabled || config_.paused);
    const auto place = [this](int id, bool visible) {
        SetWindowPos(GetDlgItem(main_, id), nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                     (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    place(ClearFinished, page_ == Page::Jobs && jobFilter_ == 3);
    EnableWindow(GetDlgItem(main_, ClearFinished), !overview_.recent.empty());
    place(FirstServer, config_.servers.empty() && page_ == Page::Jobs && !demo_);
    place(FirstImport, config_.servers.empty() && page_ == Page::Jobs && !demo_);
    SetWindowPos(list_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                 (count ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    if (count) ListView_RedrawItems(list_, 0, count - 1);
}

void App::updateServerActions(const Row* row) {
    const bool chosen = page_ == Page::Servers && row && !demo_;
    EnableWindow(GetDlgItem(main_, EditServer), chosen);
    EnableWindow(GetDlgItem(main_, RemoveServer), chosen);
    EnableWindow(GetDlgItem(main_, VerifyServer), chosen && trustId_.empty() && serverAddressValid(*row->server));
}

void App::redraw() {
    if (closing_ || !main_) return;
    updateOverview();
    updateRows();
    if (flyout_ && IsWindowVisible(flyout_)) {
        const int targetHeight = config_.flyoutHeight > 0
            ? config_.flyoutHeight
            : std::clamp(flyoutHeaderHeight() + flyoutContentHeight() + flyoutFooter, 328, 620);
        if (targetHeight != flyoutHeight_) {
            flyoutHeight_ = targetHeight;
            positionFlyout();
        } else {
            layoutFlyout();
        }
    }
    InvalidateRect(main_, nullptr, FALSE);
    // InvalidateRect 收到空 HWND 会重绘整个桌面。
    for (const auto id : mainButtons)
        if (const auto control = GetDlgItem(main_, id)) InvalidateRect(control, nullptr, FALSE);
    updateTray();
}

void App::triggerViewRefresh() {
    const auto now = GetTickCount64();
    if (!closing_ && !demo_ && config_.refreshOnView && !config_.paused && overview_.enabled && !refreshing_ &&
        (!lastViewOrSample_ || now - lastViewOrSample_ >= 3000) && !monitor_.sampling()) {
        lastViewOrSample_ = now;
        collecting();
        redraw();
    }
}

void App::showDashboard() {
    hideFlyout();
    ShowWindow(main_, IsIconic(main_) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(main_);
    triggerViewRefresh();
}

void App::trayEvent(UINT event) {
    if (closing_ || trayMenuOpen_ || !IsWindowEnabled(main_)) return;
    const auto now = GetTickCount64();
    switch (event) {
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN:
        trayMouseEvent_ = 0;
        return;
    case WM_LBUTTONUP: case NIN_SELECT: case WM_RBUTTONUP: case WM_CONTEXTMENU: {
        const bool left = event == WM_LBUTTONUP || event == NIN_SELECT;
        const UINT companion = event == WM_LBUTTONUP ? NIN_SELECT : event == NIN_SELECT ? WM_LBUTTONUP
                             : event == WM_RBUTTONUP ? WM_CONTEXTMENU : WM_RBUTTONUP;
        // Explorer may send both a mouse release and a selection or context-menu notification.
        if (trayMouseEvent_ == companion && now - trayMouseEventAt_ < 150) return;
        if (left && trayMouseEvent_ == WM_LBUTTONDBLCLK && now - trayMouseEventAt_ < GetDoubleClickTime()) return;
        trayMouseEvent_ = event;
        trayMouseEventAt_ = now;
        if (left) toggleFlyout();
        else PostMessageW(main_, trayMenuMessage, event == WM_CONTEXTMENU, 0);
        return;
    }
    case NIN_KEYSELECT:
        suppressTraySelectUntil_ = 0;
        toggleFlyout();
        return;
    case WM_LBUTTONDBLCLK:
        trayMouseEvent_ = event;
        trayMouseEventAt_ = now;
        [[fallthrough]];
    case NIN_BALLOONUSERCLICK:
        showDashboard();
        return;
    }
}

void App::trayMenu(bool keyboard) {
    if (closing_ || trayMenuOpen_ || !IsWindowEnabled(main_)) return;
    hideFlyout();
    const auto menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, ShowStatus, L"查看任务状态");
    SetMenuDefaultItem(menu, ShowStatus, FALSE);
    AppendMenuW(menu, MF_STRING, Open, L"打开主窗口");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (!overview_.enabled || config_.paused ? MF_GRAYED : 0), Refresh, L"立即刷新");
    AppendMenuW(menu, MF_STRING | (config_.refreshOnView ? MF_CHECKED : 0), ToggleRefreshOnView, L"点击查看时刷新");
    AppendMenuW(menu, MF_STRING | (config_.autoRefresh ? MF_CHECKED : 0), ToggleAutoRefresh, L"定时自动刷新");
    AppendMenuW(menu, MF_STRING, Pause, config_.paused ? L"继续监控" : L"暂停监控");
    AppendMenuW(menu, MF_STRING, Settings, L"设置");
    AppendMenuW(menu, MF_STRING | (overview_.recent.empty() ? MF_GRAYED : 0), ClearFinished, L"清除已完成记录");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, Quit, L"退出");
    POINT pt{};
    RECT anchor{};
    if (keyboard && trayRect(main_, anchor)) {
        pt = {anchor.left + (anchor.right - anchor.left) / 2, anchor.top + (anchor.bottom - anchor.top) / 2};
    } else if (keyboard) {
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        pt = {work.right, work.bottom};
    } else {
        GetCursorPos(&pt);
    }
    trayMenuOpen_ = true;
    SetForegroundWindow(main_);
    const auto chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, main_, nullptr);
    DestroyMenu(menu);
    trayMenuOpen_ = false;
    if (closing_) return;
    PostMessageW(main_, WM_NULL, 0, 0);
    if (chosen == ShowStatus) showFlyout(!keyboard);
    else if (chosen) command(chosen);
}

void App::putTrayIcon() {
    NOTIFYICONDATAW tray{};
    tray.cbSize = sizeof(tray);
    tray.hWnd = main_;
    tray.uID = trayIconId;
    tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    tray.uCallbackMessage = trayMessage;
    tray.hIcon = icon_;
    lstrcpynW(tray.szTip, L"Slurm 集群监控", ARRAYSIZE(tray.szTip));
    inTray_ = Shell_NotifyIconW(NIM_ADD, &tray) != FALSE;
    if (inTray_) {
        tray.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &tray);
        updateTray();
    }
}

void App::updateTray() {
    if (!inTray_) return;
    const bool sampled = overview_.latest && !config_.paused;
    auto text = L"Slurm 集群监控 · " + (sampled ? jobTally() : status());
    if (sampled && overview_.issues) text += L" · " + std::to_wstring(overview_.issues) + L" 台异常";
    NOTIFYICONDATAW tray{};
    tray.cbSize = sizeof(tray);
    tray.hWnd = main_;
    tray.uID = trayIconId;
    tray.uFlags = NIF_TIP | NIF_SHOWTIP;
    lstrcpynW(tray.szTip, text.c_str(), ARRAYSIZE(tray.szTip));
    Shell_NotifyIconW(NIM_MODIFY, &tray);
}

void App::notify(const std::vector<Notice>& notices) {
    if (closing_ || notices.empty() || demo_) return;
    // 每条通知均包含服务器、作业名和 ID，状态在标题，详情在正文。
    if (config_.ntfyEnabled && !config_.ntfyTopic.empty()) {
        for (const auto& notice : notices) ntfy_.push(config_, notice.title, notice.text);
    }
    if (!inTray_ || !config_.notifications) return;
    NOTIFYICONDATAW tray{};
    tray.cbSize = sizeof(tray);
    tray.hWnd = main_;
    tray.uID = trayIconId;
    tray.uFlags = NIF_INFO;
    tray.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    const auto& notice = notices.front();
    const auto title = notices.size() > 1 ? L"Slurm · " + std::to_wstring(notices.size()) + L" 个作业状态更新" : notice.title;
    auto text = notice.text;
    if (notices.size() > 1) text += L" 等作业";
    lstrcpynW(tray.szInfoTitle, title.c_str(), ARRAYSIZE(tray.szInfoTitle));
    lstrcpynW(tray.szInfo, text.c_str(), ARRAYSIZE(tray.szInfo));
    Shell_NotifyIconW(NIM_MODIFY, &tray);
}

bool App::persist(const Config& config) {
    if (closing_) return false;
    if (!demo_ && !saveConfig(file_, config)) {
        message(main_, L"无法保存本地设置。请检查 LocalAppData 的写入权限。");
        return false;
    }
    discardRows();
    config_ = config;
    updateOverview();
    updateRows();
    return true;
}

void App::collecting() {
    refreshingServers_ = monitor_.refresh();
    refreshTotal_ = refreshingServers_.size();
    refreshing_ = !refreshingServers_.empty();
    refreshStartedAt_ = refreshing_ ? GetTickCount64() : 0;
    syncRefreshTimer();
}

void App::syncRefreshTimer() {
    if (refreshing_) {
        if (!refreshStartedAt_) refreshStartedAt_ = GetTickCount64();
        SetTimer(main_, refreshAnimTimer, 80, nullptr);
    } else {
        refreshStartedAt_ = 0;
        KillTimer(main_, refreshAnimTimer);
    }
}

double App::refreshProgress() const {
    if (!refreshing_) {
        return (overview_.latest != 0 && !config_.paused && overview_.enabled) ? 1.0 : 0.0;
    }
    const size_t total = std::max<size_t>(1, refreshTotal_);
    const size_t remaining = std::min(total, refreshingServers_.size());
    const size_t done = total - remaining;
    const double elapsedSec = refreshStartedAt_
        ? static_cast<double>(GetTickCount64() - refreshStartedAt_) / 1000.0
        : 0.0;
    const double creep = 0.72 * (1.0 - std::exp(-elapsedSec / 2.2));
    return std::clamp((static_cast<double>(done) + creep) / static_cast<double>(total), 0.06, 0.96);
}

std::wstring App::refreshStatusText() const {
    if (refreshing_ && refreshTotal_ > 0) {
        const size_t remaining = std::min(refreshTotal_, refreshingServers_.size());
        const size_t done = refreshTotal_ - remaining;
        return L"正在刷新 " + std::to_wstring(done) + L"/" + std::to_wstring(refreshTotal_);
    }
    return status() + (overview_.latest ? L" · " + timeText(overview_.latest) : L"");
}

void App::restart() {
    if (closing_) return;
    refreshingServers_.clear();
    refreshTotal_ = 0;
    if (!demo_) {
        // 工作线程会在刷新时段前等待，界面此时不登记正在采集的服务器。
        if (!config_.paused && config_.autoRefresh && withinRefreshWindow(config_, std::time(nullptr))) {
            for (const auto& server : config_.servers) {
                if (server.enabled) refreshingServers_.insert(server.id);
            }
        }
        refreshTotal_ = refreshingServers_.size();
        discardRows();
        for (auto& failed : monitor_.start(main_, config_, ++generation_)) {
            refreshingServers_.erase(failed.serverId);
            snapshots_[failed.serverId] = std::move(failed.snapshot);
        }
    }
    refreshing_ = !refreshingServers_.empty();
    if (!refreshing_) refreshTotal_ = 0;
    refreshStartedAt_ = refreshing_ ? GetTickCount64() : 0;
    syncRefreshTimer();
    redraw();
}

void App::clearFinished(const Row* row) {
    if (row) dismissFinished({*row});
    else dismissFinished(overview_.recent, true);
}

void App::dismissFinished(const std::vector<Row>& rows, bool clearAll) {
    if (rows.empty()) return;
    const auto now = std::time(nullptr);
    auto replacement = config_;
    pruneDismissed(replacement, now);
    struct DismissTarget {
        std::wstring serverId, jobId, alias;
        std::time_t stamp;
    };
    std::vector<DismissTarget> targets;
    targets.reserve(rows.size());
    // 先复制行标识并保存删除记录，后续更新容器会使界面行失效。
    for (const auto& item : rows) {
        const auto alias = dismissalAlias(*item.job);
        replacement.dismissed.insert(completionKey(item.server->id, item.job->id, item.job->end));
        if (!alias.empty()) replacement.dismissed.insert(completionKey(item.server->id, alias, item.job->end));
        const auto stamp = std::max(now, std::max(item.job->awaitingSince, accountingTime(item.job->end)));
        targets.push_back({item.server->id, item.job->id, std::wstring(alias), stamp});
    }
    if (replacement.dismissed.size() > dismissalLimit) {
        message(main_, L"已达到近期清除记录上限。部分记录过期后可继续清除。");
        return;
    }
    if (!persist(replacement)) return;
    discardRows();
    bool removed = false;
    for (const auto& target : targets) {
        const auto markAwaiting = [&](const std::wstring& id) {
            auto& stamp = dismissedAwaiting_[target.serverId + L"|" + id];
            stamp = std::max(stamp, target.stamp);
        };
        markAwaiting(target.jobId);
        if (!target.alias.empty()) markAwaiting(target.alias);
        if (clearAll) continue;

        // 同一服务器内按作业身份清理临时记录、确认记录和旧快照。
        const auto matches = [&](const Job& job) {
            const auto alias = dismissalAlias(job);
            return job.id == target.jobId || (!alias.empty() && alias == target.jobId) ||
                   (!target.alias.empty() && (job.id == target.alias || alias == target.alias));
        };
        if (auto snap = snapshots_.find(target.serverId); snap != snapshots_.end()) {
            removed |= std::erase_if(snap->second.recent, matches) != 0;
            removed |= std::erase_if(snap->second.awaiting, matches) != 0;
        }
        if (auto it = persistedFinished_.find(target.serverId); it != persistedFinished_.end()) {
            removed |= std::erase_if(it->second, matches) != 0;
            if (it->second.empty()) persistedFinished_.erase(it);
        }
    }
    if (clearAll) {
        for (auto& [_, snap] : snapshots_) {
            removed |= !snap.recent.empty();
            snap.recent.clear();
        }
        removed |= !persistedFinished_.empty();
        persistedFinished_.clear();
    }
    if (removed) saveFinished();
    redraw();
}

void App::dismissAwaiting(const Row& row) {
    if (!row.server || !row.job) return;
    dismissedAwaiting_[row.server->id + L"|" + row.job->id] = row.job->awaitingSince;
    redraw();
}

COLORREF App::serverColorFor(std::wstring_view serverId, bool darkMode) const {
    for (size_t i = 0; i < config_.servers.size(); ++i) {
        if (sameServerId(config_.servers[i].id, serverId)) {
            return serverAccentColor(config_.servers[i], i, darkMode);
        }
    }
    return serverAccentColor(Server{}, 0, darkMode);
}

void App::pickServerColor(HWND owner, const std::wstring& serverId) {
    size_t targetIndex = config_.servers.size();
    for (size_t i = 0; i < config_.servers.size(); ++i) {
        if (sameServerId(config_.servers[i].id, serverId)) {
            targetIndex = i;
            break;
        }
    }
    if (targetIndex >= config_.servers.size()) return;
    static COLORREF customColors[16]{
        RGB(37, 99, 235),  RGB(13, 148, 136), RGB(147, 51, 234), RGB(234, 88, 12),
        RGB(225, 29, 72),  RGB(79, 70, 229),  RGB(217, 119, 6),  RGB(2, 132, 199),
        RGB(96, 165, 250), RGB(45, 212, 191), RGB(192, 132, 252), RGB(251, 146, 60),
        RGB(251, 113, 133), RGB(129, 140, 248), RGB(251, 191, 36), RGB(56, 189, 248),
    };
    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = owner;
    cc.rgbResult = serverAccentColor(config_.servers[targetIndex], targetIndex, theme::darkMode);
    cc.lpCustColors = customColors;
    cc.Flags = CC_RGBINIT | CC_FULLOPEN;
    const bool prevGuard = flyoutMenuOpen_;
    flyoutMenuOpen_ = true;
    const bool ok = ChooseColorW(&cc) != FALSE;
    flyoutMenuOpen_ = prevGuard;
    // 模态选色期间服务器列表可能已变更，重新按 ID 定位。
    if (!ok || closing_) return;
    auto replacement = config_;
    const auto found = std::find_if(replacement.servers.begin(), replacement.servers.end(),
        [&](const Server& s) { return sameServerId(s.id, serverId); });
    if (found == replacement.servers.end()) return;
    targetIndex = static_cast<size_t>(found - replacement.servers.begin());
    replacement.servers[targetIndex].borderColor = cc.rgbResult;
    replacement.servers[targetIndex].hasBorderColor = true;
    if (persist(replacement)) redraw();
}

void App::resetServerColor(const std::wstring& serverId) {
    for (size_t i = 0; i < config_.servers.size(); ++i) {
        if (!sameServerId(config_.servers[i].id, serverId)) continue;
        if (!config_.servers[i].hasBorderColor) return;
        auto replacement = config_;
        replacement.servers[i].hasBorderColor = false;
        replacement.servers[i].borderColor = 0;
        if (persist(replacement)) redraw();
        return;
    }
}

void App::showServerColorMenu(HWND owner, const std::wstring& serverId, POINT screenPt) {
    const Server* target = nullptr;
    for (const auto& s : config_.servers) {
        if (sameServerId(s.id, serverId)) {
            target = &s;
            break;
        }
    }
    if (!target) return;
    const std::wstring idCopy = target->id;
    const bool hasCustom = target->hasBorderColor;
    const auto menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT cmdPickColor = 1, cmdResetColor = 2;
    AppendMenuW(menu, MF_STRING, cmdPickColor, (L"设置「" + target->name + L"」标签颜色…").c_str());
    AppendMenuW(menu, MF_STRING | (hasCustom ? 0 : MF_GRAYED), cmdResetColor, L"恢复默认标签颜色");
    const bool prevGuard = flyoutMenuOpen_;
    flyoutMenuOpen_ = true;
    SetForegroundWindow(owner);
    const auto chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                       screenPt.x, screenPt.y, 0, owner, nullptr);
    DestroyMenu(menu);
    PostMessageW(owner, WM_NULL, 0, 0);
    flyoutMenuOpen_ = prevGuard;
    if (closing_ || !IsWindow(owner)) return;
    if (chosen == cmdPickColor) pickServerColor(owner, idCopy);
    else if (chosen == cmdResetColor) resetServerColor(idCopy);
}

void App::showJobMenu(HWND owner, const Row& row, POINT screenPt) {
    if (!row.server || !row.job) return;
    const Server srv = *row.server;
    const Job job = *row.job;
    const auto menu = CreatePopupMenu();
    if (!menu) return;
    constexpr UINT cmdWinScp = 1, cmdXshell = 2, cmdCopyDir = 3, cmdPickColor = 4, cmdResetColor = 5;
    AppendMenuW(menu, MF_STRING, cmdWinScp, L"在 WinSCP 中打开目录");
    AppendMenuW(menu, MF_STRING, cmdXshell, L"在 Xshell 中打开目录");
    AppendMenuW(menu, MF_STRING | (job.workDir.empty() ? MF_GRAYED : 0), cmdCopyDir, L"复制目录路径");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, cmdPickColor, (L"设置「" + srv.name + L"」标签颜色…").c_str());
    AppendMenuW(menu, MF_STRING | (srv.hasBorderColor ? 0 : MF_GRAYED), cmdResetColor, L"恢复默认标签颜色");
    const bool prevGuard = flyoutMenuOpen_;
    flyoutMenuOpen_ = true;
    SetForegroundWindow(owner);
    const auto chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                       screenPt.x, screenPt.y, 0, owner, nullptr);
    DestroyMenu(menu);
    PostMessageW(owner, WM_NULL, 0, 0);
    flyoutMenuOpen_ = prevGuard;
    if (closing_ || !IsWindow(owner)) return;
    if (chosen == cmdWinScp) {
        if (const auto err = openInWinScp(srv, job.workDir); !err.empty()) message(owner, err);
    } else if (chosen == cmdXshell) {
        if (const auto err = openInXshell(srv, job.workDir); !err.empty()) message(owner, err);
    } else if (chosen == cmdCopyDir && !job.workDir.empty()) {
        const size_t bytes = (job.workDir.size() + 1) * sizeof(wchar_t);
        if (const auto memory = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            bool copied = false;
            if (auto* target = GlobalLock(memory)) {
                std::memcpy(target, job.workDir.c_str(), bytes);
                GlobalUnlock(memory);
                if (OpenClipboard(owner)) {
                    copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
                    CloseClipboard();
                }
            }
            if (!copied) GlobalFree(memory);
        }
    } else if (chosen == cmdPickColor) {
        pickServerColor(owner, srv.id);
    } else if (chosen == cmdResetColor) {
        resetServerColor(srv.id);
    }
}

void App::clearFinishedFlyout() {
    if (!flyoutFilterActive()) {
        clearFinished();
        return;
    }
    dismissFinished(flyoutRecent_);
}

std::wstring App::finishedPath() const {
    if (file_.empty()) return {};
    const auto slash = file_.find_last_of(L"/\\");
    return (slash == std::wstring::npos ? std::wstring{} : file_.substr(0, slash + 1)) + L"finished.dat";
}

void App::saveFinished() {
    if (demo_) return;
    const auto path = finishedPath();
    if (!path.empty()) saveFinishedJobs(path, persistedFinished_);
}

void App::command(int id) {
    if (closing_ || !IsWindowEnabled(main_)) return;
    switch (id) {
    case Open: showDashboard(); break;
    case ShowStatus: showFlyout(); break;
    case CloseFlyout: hideFlyout(); break;
    case PinFlyout: {
        auto replacement = config_;
        replacement.flyoutPinned = !replacement.flyoutPinned;
        if (persist(replacement)) {
            convergence_.setPinned(config_.flyoutPinned);
            if (flyout_) layoutFlyout();
        }
        break;
    }
    case ToggleAutoRefresh:
    case ToggleRefreshOnView: {
        auto config = config_;
        if (id == ToggleAutoRefresh) config.autoRefresh = !config.autoRefresh;
        else config.refreshOnView = !config.refreshOnView;
        if (persist(config)) {
            if (demo_ || id == ToggleRefreshOnView) redraw();
            else restart();
        }
        break;
    }
    case ConfigureServers: command(Servers); showDashboard(); break;
    case Quit: quit(); break;
    case ClearFinished: clearFinished(); break;
    case PreviousNodes: selectNodes(-1); break;
    case NextNodes: selectNodes(1); break;
    case ExpandFinished:
        flyoutExpanded_ = !flyoutExpanded_;
        layoutFlyout();
        break;
    case JumpFinished:
        flyoutScroll_ = std::clamp(flyoutActiveCount() * flyoutRowHeight(), 0, flyoutScrollLimit());
        layoutFlyout();
        break;
    case Refresh:
        if (!config_.paused && overview_.enabled) {
            if (demo_) refreshDemo();
            else collecting();
            redraw();
        }
        break;
    case Pause: {
        auto config = config_;
        config.paused = !config.paused;
        if (persist(config)) restart();
        break;
    }
    case Settings: settings(); break;
    case Jobs: case Partitions: case Servers:
        page_ = id == Jobs ? Page::Jobs : id == Partitions ? Page::Partitions : Page::Servers;
        selection_.clear();
        rowFocus_.clear();
        updateRows();
        setupColumns();
        layoutDashboard();
        redraw();
        break;
    case AddServer: case FirstServer: editServer(true); break;
    case ImportServers: case FirstImport: importServers(); break;
    case EditServer: editServer(false); break;
    case VerifyServer: beginTrust(); break;
    case RemoveServer: removeServer(); break;
    }
}

void App::importServers() {
    if (demo_ || config_.servers.size() >= Config::maximumServers) return;
    showDashboard();
    auto selected = importXshellSessions(instance_, main_, config_.servers);
    if (selected.empty()) return;
    auto candidate = config_;
    for (auto& server : selected) {
        server.id = guid();
        if (server.id.empty()) {
            message(main_, L"无法创建服务器记录。");
            return;
        }
    }
    const auto first = selected.front().id;
    for (auto& server : selected) candidate.servers.push_back(std::move(server));
    if (!persist(candidate)) return;
    page_ = Page::Servers;
    selection_ = first;
    setupColumns();
    layoutDashboard();
    redraw();
    const int row = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    if (row >= 0) ListView_EnsureVisible(list_, row, FALSE);
}

void App::editServer(bool adding) {
    if (demo_) return;
    const auto* row = page_ == Page::Servers ? selected() : nullptr;
    if ((!adding && !row) || (adding && config_.servers.size() >= Config::maximumServers)) return;
    auto candidate = config_;
    ServerDraft draft;
    size_t index = 0;
    if (!adding) {
        index = static_cast<size_t>(row->server - config_.servers.data());
        draft.previous = &candidate.servers[index];
        draft.server = *draft.previous;
    }
    showDashboard();
    if (DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_SERVER), main_, serverDialog,
                        reinterpret_cast<LPARAM>(&draft)) != IDOK) return;

    const auto old = adding ? Server{} : candidate.servers[index];
    if (!draft.secret.empty() && !saveSecret(draft.server, draft.secret)) {
        message(main_, L"Windows 凭据管理器无法保存 SSH 凭据。");
        return;
    }
    if (adding) candidate.servers.push_back(draft.server);
    else {
        candidate.servers[index] = draft.server;
        if (sameServerId(candidate.selectedServer, old.id)) candidate.selectedServer = draft.server.id;
        if (!sameServerId(old.id, draft.server.id)) candidate.flyoutServers.erase(old.id);
    }
    candidate.dismissed = config_.dismissed;
    if (!persist(candidate)) {
        if (!draft.secret.empty() && !deleteSecret(draft.server)) {
            message(main_, L"无法清理未保存设置对应的 SSH 凭据。");
        }
        return;
    }
    if (!adding && !sameServerId(old.id, draft.server.id)) {
        if (!deleteSecret(old)) message(main_, L"无法从 Windows 凭据管理器删除旧 SSH 凭据。");
        snapshots_.erase(old.id);
        if (persistedFinished_.erase(old.id)) saveFinished();
    }
    page_ = Page::Servers;
    selection_ = draft.server.id;
    setupColumns();
    layoutDashboard();
    restart();
    const int i = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    if (i >= 0) ListView_EnsureVisible(list_, i, FALSE);
}

void App::removeServer() {
    if (demo_ || page_ != Page::Servers || !selected()) return;
    const auto server = *selected()->server;
    const auto body = L"删除服务器「" + server.name + L"」的本地配置和已保存凭据？";
    if (MessageBoxW(main_, body.c_str(), L"删除服务器", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) != IDYES) return;
    auto candidate = config_;
    std::erase_if(candidate.servers, [&](const auto& item) { return item.id == server.id; });
    candidate.flyoutServers.erase(server.id);
    if (sameServerId(candidate.selectedServer, server.id)) candidate.selectedServer.clear();
    if (!persist(candidate)) return;
    if (!deleteSecret(server)) message(main_, L"无法从 Windows 凭据管理器删除旧 SSH 凭据。");
    snapshots_.erase(server.id);
    if (persistedFinished_.erase(server.id)) saveFinished();
    selection_.clear();
    restart();
}

void App::settings() {
    showDashboard();
    const bool currentStartup = !demo_ && startsWithWindows();
    SettingsDraft draft{ntfy_, config_, {}, currentStartup, demo_};
    if (DialogBoxParamW(instance_, MAKEINTRESOURCEW(IDD_SETTINGS), main_, settingsDialog,
                        reinterpret_cast<LPARAM>(&draft)) != IDOK) return;
    const bool pollingChanged = config_.interval != draft.config.interval ||
                                config_.autoRefresh != draft.config.autoRefresh ||
                                config_.refreshWindowEnabled != draft.config.refreshWindowEnabled ||
                                config_.refreshStartHour != draft.config.refreshStartHour ||
                                config_.refreshEndHour != draft.config.refreshEndHour;
    const bool scaleChanged = config_.flyoutCardScale != draft.config.flyoutCardScale;
    auto replacement = config_;
    replacement.interval = draft.config.interval;
    replacement.notifications = draft.config.notifications;
    replacement.autoRefresh = draft.config.autoRefresh;
    replacement.ntfyEnabled = draft.config.ntfyEnabled;
    replacement.ntfyTopic = draft.config.ntfyTopic;
    replacement.ntfyToken = draft.config.ntfyToken;
    replacement.refreshOnView = draft.config.refreshOnView;
    // 保存时段开关及两端时间，重启的工作线程会使用这组值。
    replacement.refreshWindowEnabled = draft.config.refreshWindowEnabled;
    replacement.refreshStartHour = draft.config.refreshStartHour;
    replacement.refreshEndHour = draft.config.refreshEndHour;
    replacement.flyoutCardScale = draft.config.flyoutCardScale;
    if (!persist(replacement)) return;
    if (scaleChanged && flyout_) flyoutFonts_.load(flyoutDpi_, config_.flyoutCardScale);
    if (!demo_ && (draft.startup || draft.startup != currentStartup) && !setStartsWithWindows(draft.startup)) {
        message(main_, L"Windows 登录启动设置保存失败。");
    }
    if (pollingChanged) restart();
    else redraw();
}

void App::beginTrust() {
    if (closing_ || demo_ || page_ != Page::Servers || !selected() || trustThread_.joinable() ||
        !serverAddressValid(*selected()->server)) return;
    trustStop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!trustStop_ || !SetTimer(main_, trustTimer, 250, nullptr)) {
        trustStop_.reset();
        message(main_, L"无法启动 SSH 主机核验。");
        return;
    }
    const auto server = *selected()->server;
    trustId_ = server.id;
    const auto target = main_;
    const auto stop = trustStop_.get();
    try {
        trustThread_ = std::thread([this, server, target, stop] {
            // 包括结果分配失败在内的异常均交回主线程收尾。
            try {
                auto result = std::make_unique<TrustResult>(TrustResult{server.id, trustServer(server, stop)});
                if (PostMessageW(target, trustMessage, 0, reinterpret_cast<LPARAM>(result.get()))) {
                    result.release();
                    return;
                }
            } catch (...) {}
            trustPostFailed_.store(true);
        });
    } catch (...) {
        KillTimer(main_, trustTimer);
        trustStop_.reset();
        trustId_.clear();
        message(main_, L"无法启动 SSH 主机核验。");
    }
    redraw();
}

void App::finishTrust(TrustResult* raw) {
    std::unique_ptr<TrustResult> result(raw);
    if (trustThread_.joinable()) trustThread_.join();
    KillTimer(main_, trustTimer);
    if (closing_ || !result) return;
    trustStop_.reset();
    trustId_.clear();
    const auto it = std::find_if(config_.servers.begin(), config_.servers.end(),
                                 [&](const auto& server) { return server.id == result->serverId; });
    if (it != config_.servers.end()) {
        if (result->error.empty()) {
            if (it->enabled && !config_.paused) {
                collecting();
            } else {
                message(main_, L"SSH 主机指纹已核验。", MB_ICONINFORMATION);
            }
        } else {
            message(main_, result->error);
        }
    }
    redraw();
}

void App::receive(Update* raw) {
    std::unique_ptr<Update> update(raw);
    if (!update || update->generation != generation_ || closing_) return;
    lastViewOrSample_ = GetTickCount64();
    discardRows();
    // 先过滤后台旧快照及迟到的完成记录，避免重新显示、写盘或发送通知。
    const auto& serverId = update->serverId;
    std::unordered_set<std::wstring> dismissedCompletions;
    std::erase_if(update->snapshot.recent, [&](const Job& job) {
        if (!isDismissed(serverId, job, config_.dismissed)) return false;
        dismissedCompletions.insert(completionKey(serverId, job.id, job.end));
        return true;
    });
    const auto& snapshot = snapshots_[serverId] = std::move(update->snapshot);
    if (!demo_) {
        auto& saved = persistedFinished_[serverId];
        bool changed = false;
        for (const auto& job : snapshot.recent) {
            if (job.state == L"ENDED_UNCONFIRMED") continue;
            const auto before = saved.size();
            std::erase_if(saved, [&](const Job& old) {
                if (old.state != L"ENDED_UNCONFIRMED") return false;
                if (old.id == job.id) return true;
                return !old.rawId.empty() && old.rawId != old.id &&
                       !old.id.starts_with(old.rawId + L"_") && !old.id.starts_with(old.rawId + L"+") &&
                       old.rawId == job.id;
            });
            if (saved.size() != before) changed = true;
        }
        std::unordered_set<std::wstring> seen;
        for (const auto& job : saved) seen.insert(completionKey(serverId, job.id, job.end));
        for (const auto& job : snapshot.recent) {
            const auto d = dismissedAwaiting_.find(serverId + L"|" + job.id);
            if (d != dismissedAwaiting_.end()) {
                const auto stamp = job.awaitingSince > 0 ? job.awaitingSince : accountingTime(job.end);
                if (stamp <= d->second + 300) continue;
            }
            if (seen.insert(completionKey(serverId, job.id, job.end)).second) {
                saved.push_back(job);
                changed = true;
            }
        }
        if (changed) {
            trimFinishedJobs(persistedFinished_);
            saveFinished();
        } else if (saved.empty()) {
            persistedFinished_.erase(serverId);
        }
    }
    refreshingServers_.erase(serverId);
    refreshing_ = !refreshingServers_.empty();
    if (!refreshing_) refreshTotal_ = 0;
    syncRefreshTimer();
    std::erase_if(update->notices, [&](const auto& notice) {
        return dismissedCompletions.contains(notice.completion) || config_.dismissed.contains(notice.completion);
    });
    redraw();
    notify(update->notices);
}

void App::seedDemo() {
    if (config_.servers.empty()) {
        config_.servers = {{L"demo-a", L"计算集群 A", L"cluster-a.example", L"research", L""},
                           {L"demo-b", L"计算集群 B", L"cluster-b.example", L"research", L""}};
    }
    const auto running = [](std::wstring id, std::wstring name, std::wstring part, std::wstring elapsed,
                            int cores, double used, double limit, double rss) {
        return Job{std::move(id), std::move(name), std::move(part), L"RUNNING", std::move(elapsed),
                   L"12:00:00", L"node03", L"", L"", cores, limit * 1024, used, rss * 1024};
    };
    const auto now = std::time(nullptr);
    auto& a = snapshots_[L"demo-a"];
    a.active = {running(L"81642", L"MOF 结构优化", L"compute", L"01:24:36", 32, 24.6, 64, 18.3),
                running(L"81651", L"NH3 结合能扫描", L"compute", L"00:48:09", 16, 12.4, 32, 9.7),
                Job{L"81665", L"RESP 电荷计算", L"compute", L"PENDING", L"0:00", L"04:00:00",
                    L"", L"Priority", L"", 16, 32768, {}, {}}};
    a.recent = {Job{L"81623", L"单点能收敛测试", L"compute", L"COMPLETED", L"00:36:24", L"02:00:00",
                    L"node02", L"退出码 0:0", accountingStamp(now - 480), 16, 32768, {}, {}},
                Job{L"81618", L"几何优化参数测试", L"compute", L"FAILED", L"00:02:10", L"02:00:00",
                    L"node05", L"退出码 1:0", accountingStamp(now - 780), 8, 16384, {}, {}}};
    a.partitions = {{L"compute", L"up", 6, 24, 352, 1536, 5}, {L"short", L"up", 2, 8, 84, 256, 2}};
    auto& b = snapshots_[L"demo-b"];
    b.active = {running(L"27413", L"CH4 吸附等温线", L"standard", L"02:16:52", 24, 21.7, 48, 23.6),
                running(L"27427", L"力场参数试算", L"standard", L"00:09:57", 8, 4.2, 16, 2.5),
                Job{L"27429", L"轨迹采样", L"standard", L"PENDING", L"0:00", L"08:00:00",
                    L"", L"Resources", L"", 16, 32768, {}, {}}};
    b.active[0].taskCurrent = 3;
    b.active[0].taskTotal = 5;
    b.active[0].taskName = L"03_CH4_siteC";
    b.active[1].taskCurrent = 2;
    b.active[1].taskTotal = 4;
    b.active[1].taskName = L"02_H2O_neb";
    b.active[2].taskCurrent = 0;
    b.active[2].taskTotal = 3;
    b.recent = {Job{L"27398", L"气体插入预跑", L"standard", L"TIMEOUT", L"02:00:00", L"02:00:00",
                    L"node07", L"退出码 0:0", accountingStamp(now - 1020), 8, 16384, {}, {}}};
    b.recent[0].taskCurrent = 2;
    b.recent[0].taskTotal = 4;
    b.recent[0].taskName = L"02_insert";
    b.partitions = {{L"standard", L"up", 4, 16, 128, 768, 3}};
    a.sampled = a.partitionsSampled = b.sampled = b.partitionsSampled = now;
}

void App::refreshDemo() {
    discardRows();
    const auto now = std::time(nullptr);
    bool finished = false;
    for (const auto& server : config_.servers) {
        auto& data = snapshots_.at(server.id);
        data.sampled = data.partitionsSampled = now;
        const auto job = std::find_if(data.active.begin(), data.active.end(), [](const auto& item) { return item.running(); });
        if (finished || job == data.active.end()) continue;
        job->state = L"COMPLETED";
        job->end = accountingStamp(now);
        job->detail = L"退出码 0:0";
        data.recent.push_back(std::move(*job));
        data.active.erase(job);
        finished = true;
    }
}

void App::quit() {
    if (!closing_) DestroyWindow(main_);
}

void App::openConvergence(HWND anchor, const Row& row) {
    if (row.server && row.job) {
        const bool docked = anchor == flyout_;
        // 详情窗口创建可能进入嵌套消息循环，持有独立副本。
        const Server server = *row.server;
        const Job job = *row.job;
        convergence_.open(anchor, server, job, demo_, docked, docked && config_.flyoutPinned);
    }
}

void App::shutdown() {
    if (closing_) return;
    closing_ = true;
    ntfy_.shutdown();
    convergence_.close();
    if (trustStop_) SetEvent(trustStop_.get());
    monitor_.stop();
    if (trustThread_.joinable()) trustThread_.join();
    trustStop_.reset();
    KillTimer(main_, trustTimer);
    KillTimer(main_, refreshAnimTimer);
    MSG pending{};
    while (PeekMessageW(&pending, main_, monitorMessage, trustMessage, PM_REMOVE)) {
        if (pending.message == monitorMessage) delete reinterpret_cast<Update*>(pending.lParam);
        else delete reinterpret_cast<TrustResult*>(pending.lParam);
    }
    if (inTray_) {
        NOTIFYICONDATAW tray{};
        tray.cbSize = sizeof(tray);
        tray.hWnd = main_;
        tray.uID = trayIconId;
        Shell_NotifyIconW(NIM_DELETE, &tray);
        inTray_ = false;
    }
    if (flyout_) DestroyWindow(flyout_);
    discardRows();
}

} // namespace slurm

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    using namespace slurm;
    int count = 0;
    auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    const auto helper = environment(L"SLURM_MONITOR_SSH_HELPER");
    if (!helper.empty()) {
        const auto result = count == 2 ? runSshHelper(helper, args[1]) : 1;
        LocalFree(args);
        return result;
    }
    bool demo = false;
    for (int i = 1; i < count; ++i) {
        const std::wstring_view arg(args[i]);
        demo |= arg == L"--demo";
    }
    if (args) LocalFree(args);
    return App(instance, demo, configPath()).run();
}
