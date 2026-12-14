#include "platform.h"
#include "ntfy.h"

#include <objbase.h>
#include <shlobj.h>
#include <wincred.h>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <memory>

namespace slurm {
namespace {

constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t runName[] = L"SlurmMonitor";
constexpr wchar_t credentialPrefix[] = L"SlurmMonitor.Windows/SSH/";

std::wstring credentialName(std::wstring_view id) {
    return credentialPrefix + std::wstring(id);
}

std::wstring ini(const std::wstring& path, const wchar_t* section, const wchar_t* key) {
    std::wstring value(32768, L'\0');
    value.resize(GetPrivateProfileStringW(section, key, L"", value.data(),
                                          static_cast<DWORD>(value.size()), path.c_str()));
    if (value.size() == 32767) value.clear();
    return value;
}

bool guidValid(std::wstring_view id) {
    if (id.size() != 36) return false;
    for (size_t i = 0; i < id.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (id[i] != L'-') return false;
        } else if (std::wstring_view(L"0123456789abcdefABCDEF").find(id[i]) == std::wstring_view::npos) {
            return false;
        }
    }
    return true;
}

int iniNumber(const std::wstring& path, const wchar_t* section, const wchar_t* key, int fallback) {
    const auto value = ini(path, section, key);
    if (value.empty()) return fallback;
    wchar_t* end = nullptr;
    errno = 0;
    const auto number = std::wcstol(value.c_str(), &end, 10);
    return errno == ERANGE || end == value.c_str() || *end ? fallback : static_cast<int>(number);
}

bool validDismissal(std::wstring_view key, std::time_t cutoff) {
    const auto first = key.find(L'/'), last = key.rfind(L'/');
    return key.size() <= 160 && first == 36 && last > first + 1 && last < key.size() &&
           key.find_first_not_of(L"0123456789ABCDEFabcdef-") == first &&
           key.substr(first + 1, last - first - 1).find_first_not_of(L"0123456789_+") == std::wstring::npos &&
           accountingTime(key.substr(last + 1)) > cutoff;
}

void writeHelperOutput(std::string_view value) {
    const auto out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(out, value.data(), static_cast<DWORD>(value.size()), &written, nullptr);
    WriteFile(out, "\n", 1, &written, nullptr);
}

} // namespace

std::wstring fromUtf8(std::string_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int count = MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
    std::wstring output(count, L'\0');
    if (count) MultiByteToWideChar(CP_UTF8, 0, text.data(), length, output.data(), count);
    return output;
}

std::string toUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int count = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    std::string output(count, '\0');
    if (count) WideCharToMultiByte(CP_UTF8, 0, text.data(), length, output.data(), count, nullptr, nullptr);
    return output;
}

std::wstring trim(std::wstring_view text) {
    while (!text.empty() && std::iswspace(text.front())) text.remove_prefix(1);
    while (!text.empty() && std::iswspace(text.back())) text.remove_suffix(1);
    return std::wstring(text);
}

std::wstring environment(const wchar_t* name) {
    const auto size = GetEnvironmentVariableW(name, nullptr, 0);
    std::wstring value(size, L'\0');
    if (size) value.resize(GetEnvironmentVariableW(name, value.data(), size));
    return value;
}

std::wstring modulePath() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return path;
}

std::wstring configPath() {
    const auto local = std::filesystem::path(environment(L"LOCALAPPDATA"));
    if (local.is_absolute()) return (local / L"SlurmMonitor" / L"settings.ini").wstring();
    PWSTR directory = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &directory);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(directory, CoTaskMemFree);
    if (FAILED(result) || !owner) return {};
    return std::wstring(owner.get()) + L"\\SlurmMonitor\\settings.ini";
}

std::wstring guid() {
    GUID id{};
    if (FAILED(CoCreateGuid(&id))) return {};
    wchar_t buffer[40]{};
    StringFromGUID2(id, buffer, ARRAYSIZE(buffer));
    return std::wstring(buffer + 1, 36);
}

std::wstring quoteArgument(std::wstring_view argument) {
    std::wstring result = L"\"";
    size_t escapes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++escapes;
        } else {
            result.append(ch == L'"' ? 2 * escapes + 1 : escapes, L'\\');
            result.push_back(ch);
            escapes = 0;
        }
    }
    result.append(2 * escapes, L'\\');
    result.push_back(L'"');
    return result;
}

std::wstring windowsError(DWORD error) {
    wchar_t buffer[512]{};
    if (FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                       nullptr, error, 0, buffer, ARRAYSIZE(buffer), nullptr)) return trim(buffer);
    return L"Windows 错误 " + std::to_wstring(error);
}

bool serverAddressValid(const Server& server, bool allowMissingUser) {
    if (server.host.empty() || server.host.front() == L'-' || server.host.size() > 253 ||
        (!allowMissingUser && server.user.empty()) || server.user.size() > 128 ||
        server.port < 1 || server.port > 65535) {
        return false;
    }
    const auto portable = [](wchar_t ch) {
        return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
               (ch >= L'0' && ch <= L'9') || ch == L'.' || ch == L'_' || ch == L'-';
    };
    return std::all_of(server.user.begin(), server.user.end(), [portable](wchar_t ch) {
               return portable(ch) || ch == L'@';
           }) &&
           std::all_of(server.host.begin(), server.host.end(), [portable](wchar_t ch) {
               return portable(ch) || ch == L':' || ch == L'%';
           });
}

std::wstring serverAddress(const Server& server) {
    const auto host = server.host.find(L':') == std::wstring::npos ? server.host : L"[" + server.host + L"]";
    return (server.user.empty() ? L"" : server.user + L"@") + host + L":" + std::to_wstring(server.port);
}

bool sameServerId(std::wstring_view first, std::wstring_view second) {
    return !first.empty() && first.size() == second.size() &&
           CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
                                second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
}

COLORREF serverAccentColor(const Server& server, size_t index, bool darkMode) {
    if (server.hasBorderColor) return server.borderColor;
    constexpr COLORREF lightPalette[8]{
        RGB(37, 99, 235),   // Blue
        RGB(13, 148, 136),  // Teal
        RGB(147, 51, 234),  // Purple
        RGB(234, 88, 12),   // Orange
        RGB(225, 29, 72),   // Rose
        RGB(79, 70, 229),   // Indigo
        RGB(217, 119, 6),   // Amber
        RGB(2, 132, 199),   // Sky
    };
    constexpr COLORREF darkPalette[8]{
        RGB(96, 165, 250),  // Blue
        RGB(45, 212, 191),  // Teal
        RGB(192, 132, 252), // Purple
        RGB(251, 146, 60),  // Orange
        RGB(251, 113, 133), // Rose
        RGB(129, 140, 248), // Indigo
        RGB(251, 191, 36),  // Amber
        RGB(56, 189, 248),  // Sky
    };
    return (darkMode ? darkPalette : lightPalette)[index % 8];
}

std::time_t accountingTime(std::wstring_view utc) {
    using namespace std::chrono;
    if (utc.size() != 19 || utc[4] != L'-' || utc[7] != L'-' || utc[10] != L'T' ||
        utc[13] != L':' || utc[16] != L':') return 0;
    const auto number = [&](size_t offset, size_t count) {
        int value = 0;
        for (const auto ch : utc.substr(offset, count)) {
            if (ch < L'0' || ch > L'9') return -1;
            value = value * 10 + (ch - L'0');
        }
        return value;
    };
    const auto hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
    const auto date = year(number(0, 4)) / month(number(5, 2)) / day(number(8, 2));
    if (!date.ok() || int(date.year()) < 1970 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 59) return 0;
    return system_clock::to_time_t(sys_days(date) + hours(hour) + minutes(minute) + seconds(second));
}

std::wstring accountingStamp(std::time_t time) {
    std::tm utc{};
    if (gmtime_s(&utc, &time)) return {};
    wchar_t stamp[24]{};
    std::wcsftime(stamp, ARRAYSIZE(stamp), L"%Y-%m-%dT%H:%M:%S", &utc);
    return stamp;
}

std::wstring completionKey(std::wstring_view server, std::wstring_view job, std::wstring_view end) {
    return std::wstring(server).append(L"/").append(job).append(L"/").append(end);
}

void pruneDismissed(Config& config, std::time_t now) {
    // 演示服务器的短 ID 也按结束时间清理，删除记录独立保留。
    std::erase_if(config.dismissed, [&](const auto& key) {
        return accountingTime(std::wstring_view(key).substr(key.find_last_of(L'/') + 1)) <= now - dismissalWindow;
    });
}

bool withinRefreshWindow(const Config& config, std::time_t now) {
    if (!config.refreshWindowEnabled) return true;
    std::tm local{};
    if (localtime_s(&local, &now)) return true;
    const int hour = local.tm_hour;
    const int start = std::clamp(config.refreshStartHour, 0, 23);
    const int end = std::clamp(config.refreshEndHour, 1, 24);
    if (start == end || (start == 0 && end == 24)) return true;
    return start < end ? (hour >= start && hour < end) : (hour >= start || hour < end);
}

Config loadConfig(const std::wstring& path) {
    Config config;
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return config;
    const auto get = [&](const wchar_t* key, int fallback) { return iniNumber(path, L"settings", key, fallback); };
    config.interval = std::clamp(get(L"interval", config.interval), Config::minimumInterval, Config::maximumInterval);
    config.notifications = get(L"notifications", config.notifications) != 0;
    config.paused = get(L"paused", config.paused) != 0;
    config.refreshOnView = get(L"refreshOnView", config.refreshOnView) != 0;
    // 旧版本的“仅查看”隐含关闭定时刷新。
    config.autoRefresh = get(L"autoRefresh", !config.refreshOnView) != 0;
    config.ntfyTopic = ini(path, L"settings", L"ntfyTopic");
    config.ntfyToken = ini(path, L"settings", L"ntfyToken");
    if (validNtfy(config.ntfyTopic, config.ntfyToken)) {
        config.ntfyEnabled = get(L"ntfyEnabled", 0) != 0 && !config.ntfyTopic.empty();
    } else {
        config.ntfyTopic.clear();
        config.ntfyToken.clear();
    }
    config.refreshWindowEnabled = get(L"refreshWindowEnabled", config.refreshWindowEnabled) != 0;
    config.refreshStartHour = std::clamp(get(L"refreshStartHour", config.refreshStartHour), 0, 23);
    config.refreshEndHour = std::clamp(get(L"refreshEndHour", config.refreshEndHour), 1, 24);
    config.flyoutPinned = get(L"flyoutPinned", config.flyoutPinned) != 0;
    const int savedWidth = get(L"flyoutWidth", 0);
    if (savedWidth > 0) config.flyoutWidth = std::clamp(savedWidth, 360, 760);
    const int savedHeight = get(L"flyoutHeight", 0);
    if (savedHeight > 0) config.flyoutHeight = std::clamp(savedHeight, 300, 960);
    config.flyoutCardScale = std::clamp(get(L"flyoutCardScale", 100), 70, 150);
    const auto flyoutServerCount = std::clamp(get(L"flyoutServerCount", 0), 0, Config::maximumServers);
    for (int i = 0; i < flyoutServerCount; ++i) {
        const auto name = std::to_wstring(i);
        auto id = ini(path, L"flyoutServers", name.c_str());
        if (guidValid(id)) config.flyoutServers.insert(std::move(id));
    }
    auto selected = ini(path, L"settings", L"selectedServer");
    if (guidValid(selected)) config.selectedServer = std::move(selected);
    const auto cutoff = std::time(nullptr) - dismissalWindow;
    const auto dismissedCount = std::clamp(get(L"dismissedCount", 0), 0, static_cast<int>(dismissalLimit));
    for (int i = 0; i < dismissedCount; ++i) {
        const auto name = std::to_wstring(i);
        auto key = ini(path, L"dismissed", name.c_str());
        if (validDismissal(key, cutoff)) config.dismissed.insert(std::move(key));
    }

    const auto count = std::clamp(get(L"serverCount", 0), 0, Config::maximumServers);
    for (int index = 0; index < count; ++index) {
        const auto section = L"server" + std::to_wstring(index);
        const auto field = [&](const wchar_t* key) { return ini(path, section.c_str(), key); };
        Server server;
        server.id = field(L"id");
        server.name = field(L"name");
        server.host = field(L"host");
        server.user = field(L"user");
        server.keyPath = field(L"keyPath");
        server.port = iniNumber(path, section.c_str(), L"port", 22);
        server.auth = field(L"auth") == L"password" ? Auth::Password : Auth::Key;
        server.needsSetup = iniNumber(path, section.c_str(), L"needsSetup", 0) != 0;
        server.enabled = !server.needsSetup && iniNumber(path, section.c_str(), L"enabled", 1) != 0;
        const auto colorText = field(L"color");
        if (colorText.size() == 7 && colorText[0] == L'#') {
            wchar_t* end = nullptr;
            const auto value = std::wcstoul(colorText.c_str() + 1, &end, 16);
            if (end == colorText.c_str() + 7 && value <= 0xFFFFFFu) {
                server.borderColor = RGB((value >> 16) & 0xFF, (value >> 8) & 0xFF, value & 0xFF);
                server.hasBorderColor = true;
            }
        }
        if (server.name.empty()) server.name = server.host;
        if (serverAddressValid(server, server.needsSetup) && server.id.size() == 36 &&
            server.id.find_first_not_of(L"0123456789ABCDEFabcdef-") ==
                std::wstring::npos &&
            std::none_of(config.servers.begin(), config.servers.end(), [&](const auto& other) {
                return sameServerId(other.id, server.id);
            })) {
            config.servers.push_back(std::move(server));
        }
    }
    return config;
}

bool saveConfig(const std::wstring& path, const Config& config) {
    if (!validNtfy(config.ntfyTopic, config.ntfyToken) || (config.ntfyEnabled && config.ntfyTopic.empty())) return false;
    if (path.empty() || config.servers.size() > Config::maximumServers ||
        (!config.selectedServer.empty() && !guidValid(config.selectedServer))) return false;
    for (const auto& server : config.servers) {
        for (const auto* value : {&server.id, &server.name, &server.host, &server.user, &server.keyPath}) {
            if (value->size() >= 32767 || value->find_first_of(L"\r\n") != std::wstring::npos ||
                value->find(L'\0') != std::wstring::npos) return false;
        }
    }
    std::error_code error;
    const auto directory = std::filesystem::path(path).parent_path();
    if (!directory.empty()) std::filesystem::create_directories(directory, error);
    if (error) return false;

    std::wstring text = L"\ufeff[settings]\r\n";
    const auto put = [&](std::wstring_view key, std::wstring_view value) {
        text.append(key).append(L"=").append(value).append(L"\r\n");
    };
    const auto number = [&](std::wstring_view key, int value) { put(key, std::to_wstring(value)); };
    number(L"interval", config.interval);
    number(L"notifications", config.notifications);
    number(L"paused", config.paused);
    number(L"autoRefresh", config.autoRefresh);
    number(L"ntfyEnabled", config.ntfyEnabled);
    put(L"ntfyTopic", config.ntfyTopic);
    put(L"ntfyToken", config.ntfyToken);
    number(L"refreshOnView", config.refreshOnView);
    number(L"refreshWindowEnabled", config.refreshWindowEnabled);
    number(L"refreshStartHour", std::clamp(config.refreshStartHour, 0, 23));
    number(L"refreshEndHour", std::clamp(config.refreshEndHour, 1, 24));
    number(L"flyoutPinned", config.flyoutPinned);
    if (config.flyoutWidth > 0) number(L"flyoutWidth", std::clamp(config.flyoutWidth, 360, 760));
    if (config.flyoutHeight > 0) number(L"flyoutHeight", std::clamp(config.flyoutHeight, 300, 960));
    number(L"flyoutCardScale", std::clamp(config.flyoutCardScale, 70, 150));
    put(L"selectedServer", config.selectedServer);
    number(L"serverCount", static_cast<int>(config.servers.size()));
    std::vector<std::wstring_view> flyoutServers;
    for (const auto& id : config.flyoutServers) {
        if (guidValid(id)) flyoutServers.push_back(id);
    }
    if (flyoutServers.size() > static_cast<size_t>(Config::maximumServers)) return false;
    std::sort(flyoutServers.begin(), flyoutServers.end());
    number(L"flyoutServerCount", static_cast<int>(flyoutServers.size()));
    const auto cutoff = std::time(nullptr) - dismissalWindow;
    std::vector<std::wstring_view> dismissed;
    for (const auto& key : config.dismissed) {
        if (validDismissal(key, cutoff)) dismissed.push_back(key);
    }
    if (dismissed.size() > dismissalLimit) return false;
    std::sort(dismissed.begin(), dismissed.end());
    number(L"dismissedCount", static_cast<int>(dismissed.size()));
    if (!flyoutServers.empty()) {
        text += L"\r\n[flyoutServers]\r\n";
        for (size_t i = 0; i < flyoutServers.size(); ++i) put(std::to_wstring(i), flyoutServers[i]);
    }
    if (!dismissed.empty()) {
        text += L"\r\n[dismissed]\r\n";
        for (size_t i = 0; i < dismissed.size(); ++i) put(std::to_wstring(i), dismissed[i]);
    }
    for (size_t index = 0; index < config.servers.size(); ++index) {
        const auto& server = config.servers[index];
        text.append(L"\r\n[server").append(std::to_wstring(index)).append(L"]\r\n");
        put(L"id", server.id);
        put(L"name", L"\"" + server.name + L"\"");
        put(L"host", server.host);
        put(L"user", server.user);
        put(L"keyPath", L"\"" + server.keyPath + L"\"");
        put(L"auth", server.auth == Auth::Password ? L"password" : L"key");
        number(L"port", server.port);
        number(L"enabled", server.enabled);
        if (server.needsSetup) number(L"needsSetup", 1);
        if (server.hasBorderColor) {
            wchar_t colorBuf[16]{};
            std::swprintf(colorBuf, ARRAYSIZE(colorBuf), L"#%02X%02X%02X",
                          GetRValue(server.borderColor), GetGValue(server.borderColor), GetBValue(server.borderColor));
            put(L"color", colorBuf);
        }
    }

    const auto suffix = guid();
    if (suffix.empty()) return false;
    const auto tempPath = path + L"." + suffix + L".tmp";
    Handle file(CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return false;
    const auto bytes = static_cast<DWORD>(text.size() * sizeof(wchar_t));
    DWORD written = 0;
    const auto writtenAll = WriteFile(file.get(), text.data(), bytes, &written, nullptr) && written == bytes;
    const auto flushed = writtenAll && FlushFileBuffers(file.get());
    file.reset();
    if (flushed && MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
        return true;
    }
    DeleteFileW(tempPath.c_str());
    return false;
}

bool startsWithWindows() {
    return RegGetValueW(HKEY_CURRENT_USER, runKey, runName, RRF_RT_REG_SZ,
                        nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

bool setStartsWithWindows(bool enabled) {
    HKEY key{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, runKey, 0, nullptr, 0, KEY_SET_VALUE,
                       nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    LSTATUS result;
    if (enabled) {
        const auto command = quoteArgument(modulePath()) + L" --tray";
        result = RegSetValueExW(key, runName, 0, REG_SZ, reinterpret_cast<const BYTE*>(command.c_str()),
                               static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    } else {
        result = RegDeleteValueW(key, runName);
        if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
    }
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

bool hasSecret(const Server& server) {
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(credentialName(server.id).c_str(), CRED_TYPE_GENERIC, 0, &credential)) return false;
    const bool exists = credential->CredentialBlobSize != 0;
    if (exists) SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    CredFree(credential);
    return exists;
}

bool saveSecret(const Server& server, std::wstring_view secret) {
    auto target = credentialName(server.id);
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = target.data();
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    credential.CredentialBlobSize = static_cast<DWORD>(secret.size() * sizeof(wchar_t));
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(secret.data()));
    return CredWriteW(&credential, 0) != FALSE;
}

bool deleteSecret(const Server& server) {
    if (guidValid(server.id)) {
        if (const auto settings = configPath(); !settings.empty()) {
            if (const auto slash = settings.find_last_of(L"/\\"); slash != std::wstring::npos) {
                const auto staged = settings.substr(0, slash + 1) + L"keys\\" + server.id + L".key";
                DeleteFileW(staged.c_str());
            }
        }
    }
    return CredDeleteW(credentialName(server.id).c_str(), CRED_TYPE_GENERIC, 0) != FALSE ||
           GetLastError() == ERROR_NOT_FOUND;
}

int runSshHelper(std::wstring_view mode, std::wstring_view prompt) {
    if (mode == L"trust") {
        if (prompt.find(L"key fingerprint") == std::wstring_view::npos ||
            prompt.find(L"SHA256:") == std::wstring_view::npos ||
            prompt.find(L"Are you sure you want to continue connecting") == std::wstring_view::npos) return 1;
        const auto body = L"请将下方指纹与服务器管理员提供的指纹核对。确认一致后选择「是」。\n\n" +
                          std::wstring(prompt.substr(0, 2400));
        const auto result = MessageBoxW(nullptr, body.c_str(), L"核验 SSH 主机指纹",
                                       MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2 | MB_SETFOREGROUND);
        writeHelperOutput(result == IDYES ? "yes" : "no");
        return 0;
    }

    if (mode.size() != 36 || !environment(L"SSH_ASKPASS_PROMPT").empty()) return 1;
    auto lower = std::wstring(prompt.substr(0, 1024));
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t ch) { return std::towlower(ch); });
    if (lower.find(L"password") == std::wstring::npos && lower.find(L"passphrase") == std::wstring::npos) return 1;
    PCREDENTIALW credential = nullptr;
    if (!CredReadW(credentialName(mode).c_str(), CRED_TYPE_GENERIC, 0, &credential)) return 1;
    const auto units = credential->CredentialBlobSize / sizeof(wchar_t);
    auto answer = toUtf8(std::wstring_view(reinterpret_cast<wchar_t*>(credential->CredentialBlob), units));
    SecureZeroMemory(credential->CredentialBlob, credential->CredentialBlobSize);
    CredFree(credential);
    if (answer.empty()) return 1;
    writeHelperOutput(answer);
    SecureZeroMemory(answer.data(), answer.size());
    return 0;
}

} // namespace slurm
