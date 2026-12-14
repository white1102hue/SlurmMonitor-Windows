#include "xshell.h"
#include "resource.h"
#include "theme.h"

#include <commctrl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>

namespace slurm {
namespace {

namespace fs = std::filesystem;

struct ComApartment {
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    ~ComApartment() { if (SUCCEEDED(initialized)) CoUninitialize(); }
};

std::wstring lowerAscii(std::wstring_view text) {
    std::wstring lower(text);
    for (auto& ch : lower) if (ch >= L'A' && ch <= L'Z') ch += L'a' - L'A';
    return lower;
}

std::wstring endpoint(const Server& server) {
    auto host = lowerAscii(server.host);
    if (host.size() > 1 && host.back() == L'.') host.pop_back();
    return server.user + L"@" + host + L":" + std::to_wstring(server.port);
}

std::wstring decodeSession(std::string_view bytes) {
    const bool littleEndianBom = bytes.starts_with("\xff\xfe");
    const bool bigEndianBom = bytes.starts_with("\xfe\xff");
    const bool littleEndian = littleEndianBom || (bytes.size() >= 4 && bytes[1] == '\0' && bytes[3] == '\0');
    const bool bigEndian = bigEndianBom || (bytes.size() >= 4 && bytes[0] == '\0' && bytes[2] == '\0');
    if (littleEndian || bigEndian) {
        if (littleEndianBom || bigEndianBom) bytes.remove_prefix(2);
        std::wstring text(bytes.size() / 2, L'\0');
        for (size_t i = 0; i < text.size(); ++i) {
            const auto a = static_cast<unsigned char>(bytes[i * 2]);
            const auto b = static_cast<unsigned char>(bytes[i * 2 + 1]);
            text[i] = static_cast<wchar_t>(bigEndian ? (a << 8) | b : (b << 8) | a);
        }
        return text;
    }
    if (bytes.starts_with("\xef\xbb\xbf")) bytes.remove_prefix(3);
    if (bytes.empty()) return {};
    const auto length = static_cast<int>(bytes.size());
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), length, nullptr, 0)) return fromUtf8(bytes);
    std::wstring text(MultiByteToWideChar(CP_ACP, 0, bytes.data(), length, nullptr, 0), L'\0');
    if (!text.empty()) {
        MultiByteToWideChar(CP_ACP, 0, bytes.data(), length, text.data(), static_cast<int>(text.size()));
    }
    return text;
}

std::optional<Server> readSession(const fs::path& path) {
    const Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size{};
    if (!file || !GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) return {};
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return {};
    const auto text = decodeSession(std::string_view(bytes).substr(0, read));

    Server server;
    server.name = path.stem().wstring();
    server.enabled = false;
    server.needsSetup = true;
    server.auth = Auth::Password;
    std::wstring protocol;
    std::wstring section;
    bool hasUserKey = false;
    for (std::wstring_view remaining(text); !remaining.empty();) {
        const auto newline = remaining.find(L'\n');
        const auto line = trim(remaining.substr(0, newline));
        remaining = newline == std::wstring_view::npos ? std::wstring_view{} : remaining.substr(newline + 1);
        if (line.empty() || line.front() == L';' || line.front() == L'#') continue;
        if (line.front() == L'[' && line.back() == L']') {
            section = lowerAscii(trim(std::wstring_view(line).substr(1, line.size() - 2)));
            continue;
        }
        if (section != L"connection" && section != L"connection:authentication") continue;
        const auto equals = line.find(L'=');
        if (equals == std::wstring::npos) continue;
        const auto key = lowerAscii(trim(std::wstring_view(line).substr(0, equals)));
        if (key != L"host" && key != L"protocol" && key != L"port" && key != L"username" && key != L"userkey") continue;
        auto value = trim(std::wstring_view(line).substr(equals + 1));
        if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"') {
            value = value.substr(1, value.size() - 2);
        }
        if (section == L"connection") {
            if (key == L"host") server.host = std::move(value);
            if (key == L"protocol") protocol = lowerAscii(value);
            if (key == L"port") {
                wchar_t* end = nullptr;
                const auto port = value.empty() ? 22L : std::wcstol(value.c_str(), &end, 10);
                server.port = (end && *end) || port < 1 || port > 65535 ? 0 : static_cast<int>(port);
            }
        } else {
            if (key == L"username") server.user = std::move(value);
            if (key == L"userkey") hasUserKey = !value.empty();
        }
    }
    if (server.host.size() > 2 && server.host.front() == L'[' && server.host.back() == L']') {
        server.host = server.host.substr(1, server.host.size() - 2);
    }
    if ((protocol != L"ssh" && protocol != L"ssh2") || !serverAddressValid(server, true)) return {};
    if (hasUserKey) server.auth = Auth::Key;
    return server;
}

std::vector<fs::path> standardFolders() {
    std::vector<fs::path> documents;
    PWSTR known = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &known);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(known, CoTaskMemFree);
    if (SUCCEEDED(result) && owner) documents.emplace_back(owner.get());
    const auto profile = environment(L"USERPROFILE");
    if (!profile.empty()) documents.push_back(fs::path(profile) / L"Documents");
    const auto appData = environment(L"APPDATA");
    if (!appData.empty()) documents.emplace_back(appData);

    std::vector<fs::path> folders;
    std::set<std::wstring> seen;
    const auto add = [&](const fs::path& path) {
        std::error_code error;
        if (fs::is_directory(path, error) && seen.insert(lowerAscii(path.wstring())).second) folders.push_back(path);
    };
    for (const auto& directory : documents) {
        for (const auto vendor : {L"NetSarang Computer", L"NetSarang"}) {
            const auto root = directory / vendor;
            std::error_code error;
            std::vector<std::pair<long, fs::path>> versions;
            for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
                const auto name = it->path().filename().wstring();
                if (name.empty() || name.find_first_not_of(L"0123456789") != std::wstring::npos) continue;
                versions.emplace_back(std::wcstol(name.c_str(), nullptr, 10), it->path() / L"Xshell" / L"Sessions");
            }
            std::sort(versions.begin(), versions.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            for (const auto& [version, folder] : versions) add(folder);
            add(root / L"Xshell" / L"Sessions");
        }
    }
    return folders;
}

struct Scan {
    std::vector<Server> candidates;
    size_t duplicate = 0;
    size_t invalid = 0;
};

Scan scanSessions(const std::vector<fs::path>& sources, const std::vector<Server>& existing) {
    std::set<std::wstring> seen;
    for (const auto& server : existing) seen.insert(endpoint(server));
    Scan scan;
    const auto load = [&](const fs::path& path) {
        if (lowerAscii(path.extension().wstring()) != L".xsh") return;
        auto server = readSession(path);
        if (!server) {
            ++scan.invalid;
        } else if (!seen.insert(endpoint(*server)).second) {
            ++scan.duplicate;
        } else {
            scan.candidates.push_back(std::move(*server));
        }
    };
    for (const auto& source : sources) {
        std::error_code error;
        if (!fs::is_directory(source, error)) {
            load(source);
            continue;
        }
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(source, fs::directory_options::skip_permission_denied, error), end;
             !error && it != end; it.increment(error)) {
            const auto attributes = GetFileAttributesW(it->path().c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) continue;
            if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) it.disable_recursion_pending();
            } else if (lowerAscii(it->path().extension().wstring()) == L".xsh") {
                files.push_back(it->path());
            }
        }
        if (error) ++scan.invalid;
        std::sort(files.begin(), files.end());
        for (const auto& path : files) load(path);
    }
    std::stable_sort(scan.candidates.begin(), scan.candidates.end(),
                     [](const Server& a, const Server& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
    return scan;
}

std::vector<fs::path> chooseFiles(HWND owner, bool folder, const fs::path& initial) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        MessageBoxW(owner, L"Windows 无法打开文件选择窗口。", L"导入 Xshell", MB_OK | MB_ICONWARNING);
        return {};
    }
    FILEOPENDIALOGOPTIONS options{};
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR |
                       (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST | FOS_ALLOWMULTISELECT));
    dialog->SetTitle(folder ? L"选择 Xshell 会话文件夹" : L"选择 Xshell 会话文件");
    if (!folder) {
        constexpr COMDLG_FILTERSPEC types[] = {{L"Xshell 会话 (*.xsh)", L"*.xsh"}};
        dialog->SetFileTypes(ARRAYSIZE(types), types);
    }
    if (!initial.empty()) {
        IShellItem* location = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial.c_str(), nullptr, IID_PPV_ARGS(&location)))) {
            dialog->SetDefaultFolder(location);
            location->Release();
        }
    }
    std::vector<fs::path> selected;
    const auto shown = dialog->Show(owner);
    if (SUCCEEDED(shown)) {
        IShellItemArray* items = nullptr;
        if (SUCCEEDED(dialog->GetResults(&items))) {
            DWORD count = 0;
            items->GetCount(&count);
            for (DWORD i = 0; i < count; ++i) {
                IShellItem* item = nullptr;
                if (FAILED(items->GetItemAt(i, &item))) continue;
                PWSTR name = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
                    selected.emplace_back(name);
                    CoTaskMemFree(name);
                }
                item->Release();
            }
            items->Release();
        }
    }
    dialog->Release();
    if (FAILED(shown) && shown != HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        MessageBoxW(owner, L"无法获取选择的文件或文件夹。", L"导入 Xshell", MB_OK | MB_ICONWARNING);
    }
    return selected;
}

struct ImportDialog {
    explicit ImportDialog(const std::vector<Server>& servers)
        : existing(servers), slots(std::max(0, Config::maximumServers - static_cast<int>(servers.size()))) {}

    const std::vector<Server> existing;
    int slots;
    fs::path initial;
    Scan scan;
    std::vector<Server> imported;
    bool updating = false;

    int checked(HWND list) const {
        int result = 0;
        for (int i = 0; i < ListView_GetItemCount(list); ++i) if (ListView_GetCheckState(list, i)) ++result;
        return result;
    }

    void summarize(HWND window) const {
        const int selected = checked(GetDlgItem(window, IDC_XSHELL_SESSIONS));
        const int ready = ListView_GetItemCount(GetDlgItem(window, IDC_XSHELL_SESSIONS));
        auto message = L"可导入 " + std::to_wstring(ready) + L" 项，已选 " + std::to_wstring(selected) + L" 项";
        if (scan.duplicate) message += L" · 重复 " + std::to_wstring(scan.duplicate);
        if (scan.invalid) message += L" · 无效或非 SSH " + std::to_wstring(scan.invalid);
        if (ready > slots) message += L" · 剩余 " + std::to_wstring(slots) + L" 个名额";
        SetDlgItemTextW(window, IDC_XSHELL_STATUS, message.c_str());
        EnableWindow(GetDlgItem(window, IDOK), selected > 0 && selected <= slots);
        EnableWindow(GetDlgItem(window, IDC_XSHELL_ALL), ready > 0 && slots > 0);
        SetDlgItemTextW(window, IDC_XSHELL_ALL,
                        ready && selected == std::min(ready, slots) ? L"取消全选" : ready > slots ? L"选满" : L"全选");
    }

    void load(HWND window, const std::vector<fs::path>& paths, std::wstring_view label) {
        scan = scanSessions(paths, existing);
        SetDlgItemTextW(window, IDC_XSHELL_SOURCE, std::wstring(label).c_str());
        const auto list = GetDlgItem(window, IDC_XSHELL_SESSIONS);
        updating = true;
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(list);
        for (size_t i = 0; i < scan.candidates.size(); ++i) {
            const auto& server = scan.candidates[i];
            LVITEMW item{};
            item.mask = LVIF_TEXT | LVIF_PARAM;
            item.iItem = static_cast<int>(i);
            item.pszText = const_cast<wchar_t*>(server.name.c_str());
            item.lParam = static_cast<LPARAM>(i);
            const auto row = ListView_InsertItem(list, &item);
            if (row < 0) continue;
            const auto address = serverAddress(server);
            const auto at = address.find(L'@', server.user.size());
            auto host = at == std::wstring::npos ? address : address.substr(at + 1);
            auto account = server.user.empty() ? std::wstring(L"待填写") : server.user;
            ListView_SetItemText(list, row, 1, host.data());
            ListView_SetItemText(list, row, 2, account.data());
            ListView_SetCheckState(list, row, row < slots);
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(list, nullptr, TRUE);
        updating = false;
        summarize(window);
    }
};

INT_PTR CALLBACK importDialogProc(HWND window, UINT message, WPARAM wp, LPARAM lp) {
    theme::styleDialog(window, message, lp);
    if (const auto brush = theme::dialogBackground(message, wp, lp)) return brush;
    if (message == WM_DRAWITEM) {
        theme::drawDialogButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    }
    auto draft = reinterpret_cast<ImportDialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (message == WM_INITDIALOG) {
        draft = reinterpret_cast<ImportDialog*>(lp);
        SetWindowLongPtrW(window, DWLP_USER, lp);
        SendMessageW(window, DM_SETDEFID, IDOK, 0);
        const auto list = GetDlgItem(window, IDC_XSHELL_SESSIONS);
        SendMessageW(list, WM_SETFONT, SendMessageW(window, WM_GETFONT, 0, 0), TRUE);
        ListView_SetExtendedListViewStyle(list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT |
                                               LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        RECT area{};
        GetClientRect(list, &area);
        const int width = area.right - GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(window));
        constexpr std::pair<const wchar_t*, int> columns[] = {{L"会话", 36}, {L"主机和端口", 42}, {L"用户名", 22}};
        for (int i = 0; i < static_cast<int>(ARRAYSIZE(columns)); ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = const_cast<wchar_t*>(columns[i].first);
            column.cx = MulDiv(width, columns[i].second, 100);
            ListView_InsertColumn(list, i, &column);
        }
        const auto folders = standardFolders();
        if (!folders.empty()) draft->initial = folders.front();
        draft->load(window, folders, folders.empty() ? L"请选择 .xsh 文件或会话文件夹" : L"本机 Xshell 会话");
        return TRUE;
    }
    if (!draft) return FALSE;
    if (message == WM_NOTIFY && wp == IDC_XSHELL_SESSIONS && !draft->updating) {
        const auto& header = *reinterpret_cast<NMHDR*>(lp);
        if (header.code == LVN_ITEMCHANGED) {
            const auto& item = *reinterpret_cast<NMLISTVIEW*>(lp);
            if ((item.uOldState ^ item.uNewState) & LVIS_STATEIMAGEMASK) draft->summarize(window);
        }
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    const auto list = GetDlgItem(window, IDC_XSHELL_SESSIONS);
    switch (LOWORD(wp)) {
    case IDC_XSHELL_FILES: case IDC_XSHELL_FOLDER: {
        const bool folder = LOWORD(wp) == IDC_XSHELL_FOLDER;
        const auto paths = chooseFiles(window, folder, draft->initial);
        if (!paths.empty()) {
            draft->initial = folder ? paths.front() : paths.front().parent_path();
            const auto label = folder ? L"文件夹  ·  " + (draft->initial.has_filename() ? draft->initial.filename().wstring()
                                                                                   : draft->initial.wstring())
                                      : L"已选 " + std::to_wstring(paths.size()) + L" 个 .xsh 文件";
            draft->load(window, paths, label);
        }
        return TRUE;
    }
    case IDC_XSHELL_ALL: {
        const auto count = ListView_GetItemCount(list);
        const auto limit = std::min<int>(count, draft->slots);
        const auto select = draft->checked(list) != limit;
        draft->updating = true;
        for (int i = 0; i < count; ++i) ListView_SetCheckState(list, i, select && i < limit);
        draft->updating = false;
        draft->summarize(window);
        return TRUE;
    }
    case IDOK: {
        const int count = draft->checked(list);
        if (count <= 0 || count > draft->slots) return TRUE;
        std::vector<size_t> indices;
        for (int i = 0; i < ListView_GetItemCount(list); ++i) {
            if (!ListView_GetCheckState(list, i)) continue;
            LVITEMW item{};
            item.mask = LVIF_PARAM;
            item.iItem = i;
            if (!ListView_GetItem(list, &item) || static_cast<size_t>(item.lParam) >= draft->scan.candidates.size()) {
                return TRUE;
            }
            indices.push_back(static_cast<size_t>(item.lParam));
        }
        for (const auto index : indices) draft->imported.push_back(std::move(draft->scan.candidates[index]));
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

} // namespace

std::vector<Server> importXshellSessions(HINSTANCE instance, HWND owner, const std::vector<Server>& current) {
    const ComApartment com;
    ImportDialog draft(current);
    if (DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_XSHELL), owner, importDialogProc,
                        reinterpret_cast<LPARAM>(&draft)) != IDOK) return {};
    return std::move(draft.imported);
}

namespace {

std::string percentEncode(std::string_view bytes) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(bytes.size());
    for (const unsigned char ch : bytes) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
            ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            encoded.push_back(static_cast<char>(ch));
        } else {
            encoded.push_back('%');
            encoded.push_back(hex[(ch >> 4) & 0xF]);
            encoded.push_back(hex[ch & 0xF]);
        }
    }
    return encoded;
}

bool fileExists(const fs::path& path) {
    if (path.empty()) return false;
    const auto attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

fs::path registryAppPath(HKEY root, const wchar_t* subkey) {
    wchar_t raw[32768]{};
    DWORD size = sizeof(raw);
    if (RegGetValueW(root, subkey, nullptr, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, raw, &size) != ERROR_SUCCESS) {
        return {};
    }
    raw[ARRAYSIZE(raw) - 1] = L'\0';
    fs::path candidate(trim(raw));
    return fileExists(candidate) ? candidate : fs::path{};
}

fs::path searchOnPath(const wchar_t* name) {
    wchar_t found[32768]{};
    const auto len = SearchPathW(nullptr, name, nullptr, ARRAYSIZE(found), found, nullptr);
    if (len > 0 && len < ARRAYSIZE(found)) {
        fs::path candidate(found);
        if (fileExists(candidate)) return candidate;
    }
    return {};
}

fs::path findWinScp() {
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        if (const auto p = registryAppPath(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\WinSCP.exe");
            !p.empty()) {
            return p;
        }
    }
    if (const auto p = searchOnPath(L"WinSCP.exe"); !p.empty()) return p;
    for (const auto* env : {L"ProgramFiles(x86)", L"ProgramFiles"}) {
        const auto base = environment(env);
        if (base.empty()) continue;
        const auto candidate = fs::path(base) / L"WinSCP" / L"WinSCP.exe";
        if (fileExists(candidate)) return candidate;
    }
    if (const auto local = environment(L"LOCALAPPDATA"); !local.empty()) {
        const auto candidate = fs::path(local) / L"Programs" / L"WinSCP" / L"WinSCP.exe";
        if (fileExists(candidate)) return candidate;
    }
    return {};
}

std::wstring percentDecodeUtf8(std::wstring_view text) {
    auto hexDigit = [](wchar_t ch) -> int {
        if (ch >= L'0' && ch <= L'9') return ch - L'0';
        if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
        if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
        return -1;
    };
    std::string raw;
    raw.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'%' && i + 2 < text.size()) {
            const int hi = hexDigit(text[i + 1]);
            const int lo = hexDigit(text[i + 2]);
            if (hi >= 0 && lo >= 0) {
                raw.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        const auto utf8 = toUtf8(text.substr(i, 1));
        raw.append(utf8);
    }
    return fromUtf8(raw);
}

std::wstring normalizeHost(std::wstring_view host) {
    auto h = lowerAscii(trim(host));
    if (h.size() > 2 && h.front() == L'[' && h.back() == L']') h = h.substr(1, h.size() - 2);
    if (h.size() > 1 && h.back() == L'.') h.pop_back();
    return h;
}

std::optional<std::wstring> findMatchingWinScpSite(const Server& server) {
    HKEY sessionsKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Martin Prikryl\\WinSCP 2\\Sessions",
                      0, KEY_READ, &sessionsKey) != ERROR_SUCCESS) {
        return {};
    }
    // 路径转换或字符串分配异常时也释放注册表句柄。
    const std::unique_ptr<std::remove_pointer_t<HKEY>, decltype(&RegCloseKey)> sessions(sessionsKey, RegCloseKey);
    const auto targetHost = normalizeHost(server.host);
    const auto targetUser = trim(server.user);
    const int targetPort = server.port > 0 ? server.port : 22;

    std::optional<std::wstring> matched;
    for (DWORD index = 0; !matched; ++index) {
        wchar_t name[512]{};
        DWORD nameLen = ARRAYSIZE(name);
        const auto err = RegEnumKeyExW(sessionsKey, index, name, &nameLen, nullptr, nullptr, nullptr, nullptr);
        if (err != ERROR_SUCCESS) break;
        if (_wcsicmp(name, L"Default%20Settings") == 0) continue;

        HKEY siteKey = nullptr;
        if (RegOpenKeyExW(sessionsKey, name, 0, KEY_READ, &siteKey) != ERROR_SUCCESS) continue;
        wchar_t hostBuf[512]{}, userBuf[512]{};
        DWORD hostBytes = sizeof(hostBuf), userBytes = sizeof(userBuf);
        DWORD portVal = 22, portBytes = sizeof(portVal);
        const bool hasHost = RegGetValueW(siteKey, nullptr, L"HostName", RRF_RT_REG_SZ, nullptr, hostBuf, &hostBytes) == ERROR_SUCCESS;
        const bool hasUser = RegGetValueW(siteKey, nullptr, L"UserName", RRF_RT_REG_SZ, nullptr, userBuf, &userBytes) == ERROR_SUCCESS;
        RegGetValueW(siteKey, nullptr, L"PortNumber", RRF_RT_REG_DWORD, nullptr, &portVal, &portBytes);
        RegCloseKey(siteKey);

        if (hasHost && normalizeHost(hostBuf) == targetHost &&
            (!hasUser ? targetUser.empty() : trim(userBuf) == targetUser) &&
            static_cast<int>(portVal) == targetPort) {
            matched = percentDecodeUtf8(name);
        }
    }
    return matched;
}

fs::path findXshell() {
    for (const auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        if (const auto p = registryAppPath(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\Xshell.exe");
            !p.empty()) {
            return p;
        }
    }
    if (const auto p = searchOnPath(L"Xshell.exe"); !p.empty()) return p;
    std::vector<fs::path> candidates;
    for (const auto* env : {L"ProgramFiles(x86)", L"ProgramFiles", L"LOCALAPPDATA"}) {
        const auto base = environment(env);
        if (base.empty()) continue;
        const auto root = fs::path(base) / L"NetSarang";
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            const auto candidate = it->path() / L"Xshell.exe";
            if (fileExists(candidate)) candidates.push_back(candidate);
        }
    }
    if (candidates.empty()) return {};
    std::sort(candidates.begin(), candidates.end(), std::greater<fs::path>{});
    return candidates.front();
}

std::wstring cleanWorkDirInput(std::wstring_view workDir) {
    std::wstring dir;
    dir.reserve(workDir.size());
    for (const wchar_t ch : workDir) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\0') continue;
        dir.push_back(ch == L'\\' ? L'/' : ch);
    }
    dir = trim(dir);
    if (dir.empty() || dir == L"(null)" || dir == L"N/A") return {};
    return dir;
}

std::wstring launchProcess(const fs::path& exe, std::wstring commandLine, std::wstring_view directory = {}) {
    // 仅由 UI 线程调用。WinSCP 默认向空闲实例转交会话，不强制新实例。
    // 拦截同一客户端、会话、目录的连击，不保留外部进程或窗口句柄。
    static std::wstring lastCommand, lastDirectory;
    static ULONGLONG lastLaunch = 0;
    if (commandLine == lastCommand && directory == lastDirectory && GetTickCount64() - lastLaunch < 3000)
        return {};
    auto original = commandLine;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, FALSE, CREATE_DEFAULT_ERROR_MODE,
                        nullptr, nullptr, &si, &pi)) {
        return windowsError(GetLastError());
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    lastCommand = std::move(original);
    lastDirectory = directory;
    lastLaunch = GetTickCount64();
    return {};
}

std::optional<fs::path> findMatchingXsh(const Server& server) {
    const auto target = endpoint(server);
    for (const auto& folder : standardFolders()) {
        std::error_code ec;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
             !ec && it != end; it.increment(ec)) {
            const auto attrs = GetFileAttributesW(it->path().c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES) continue;
            if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
                if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) it.disable_recursion_pending();
            } else if (lowerAscii(it->path().extension().wstring()) == L".xsh") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        for (const auto& file : files) {
            if (const auto parsed = readSession(file); parsed && endpoint(*parsed) == target) {
                return file;
            }
        }
    }
    return {};
}

bool readFileText(const fs::path& path, std::wstring& out) {
    const Handle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    LARGE_INTEGER size{};
    if (!file || !GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) return false;
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!ReadFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr)) return false;
    out = decodeSession(std::string_view(bytes).substr(0, read));
    return true;
}

bool writeUtf16LeBom(const fs::path& path, const std::wstring& text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) return false;
    const auto suffix = guid();
    if (suffix.empty()) return false;
    const auto temp = fs::path(path.wstring() + L"." + suffix + L".tmp");
    Handle file(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return false;
    const std::wstring content = L"\ufeff" + text;
    const DWORD bytes = static_cast<DWORD>(content.size() * sizeof(wchar_t));
    DWORD written = 0;
    const bool ok = WriteFile(file.get(), content.data(), bytes, &written, nullptr) && written == bytes;
    if (ok) FlushFileBuffers(file.get());
    file.reset();
    if (!ok) {
        DeleteFileW(temp.c_str());
        return false;
    }
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(temp.c_str());
        return false;
    }
    return true;
}

} // namespace

std::wstring buildWinScpUrl(const Server& server, std::wstring_view workDir) {
    auto host = trim(server.host);
    if (host.find(L':') != std::wstring::npos && !host.starts_with(L'[')) {
        host = L"[" + host + L"]";
    }
    std::wstring url = L"sftp://";
    if (!server.user.empty()) {
        url += fromUtf8(percentEncode(toUtf8(server.user))) + L"@";
    }
    url += host + L":" + std::to_wstring(server.port > 0 ? server.port : 22);
    const auto cleanDir = cleanWorkDirInput(workDir);
    if (cleanDir.empty()) {
        url.push_back(L'/');
        return url;
    }
    std::wstring pathPart;
    for (std::wstring_view rest(cleanDir); !rest.empty();) {
        const auto slash = rest.find(L'/');
        const auto seg = rest.substr(0, slash);
        if (!seg.empty()) {
            pathPart.push_back(L'/');
            pathPart += fromUtf8(percentEncode(toUtf8(seg)));
        }
        if (slash == std::wstring_view::npos) break;
        rest.remove_prefix(slash + 1);
    }
    if (pathPart.empty()) pathPart = L"/";
    else pathPart.push_back(L'/');
    return url + pathPart;
}

std::wstring shellSingleQuote(std::wstring_view text) {
    std::wstring quoted = L"'";
    for (const wchar_t ch : text) {
        if (ch == L'\'') quoted += L"'\\''";
        else quoted.push_back(ch);
    }
    quoted.push_back(L'\'');
    return quoted;
}

std::wstring openInWinScp(const Server& server, std::wstring_view workDir) try {
    const auto exe = findWinScp();
    if (exe.empty()) return L"未找到 WinSCP.exe，请先安装 WinSCP。";
    if (const auto savedSite = findMatchingWinScpSite(server)) {
        auto cmd = quoteArgument(exe.wstring()) + L" " + quoteArgument(*savedSite);
        if (const auto dir = cleanWorkDirInput(workDir); !dir.empty()) {
            cmd += L" /rawsettings " + quoteArgument(L"RemoteDirectory=" + dir) + L" UpdateDirectories=0";
        }
        return launchProcess(exe, std::move(cmd));
    }
    auto cmd = quoteArgument(exe.wstring()) + L" " + quoteArgument(buildWinScpUrl(server, workDir));
    if (server.auth == Auth::Key && !server.keyPath.empty() && fileExists(server.keyPath)) {
        cmd += L" /privatekey=" + quoteArgument(server.keyPath);
    }
    return launchProcess(exe, std::move(cmd));
} catch (...) {
    return L"无法打开 WinSCP，请检查安装路径和会话设置。";
}

std::wstring openInXshell(const Server& server, std::wstring_view workDir) try {
    const auto exe = findXshell();
    if (exe.empty()) return L"未找到 Xshell.exe，请先安装 Xshell。";
    const auto matched = findMatchingXsh(server);
    const auto dir = cleanWorkDirInput(workDir);
    if (dir.empty()) {
        if (matched) return launchProcess(exe, quoteArgument(exe.wstring()) + L" " + quoteArgument(matched->wstring()));
        auto host = trim(server.host);
        if (host.find(L':') != std::wstring::npos && !host.starts_with(L'[')) host = L"[" + host + L"]";
        const auto url = L"ssh://" + (server.user.empty() ? L"" : server.user + L"@") + host + L":" +
                         std::to_wstring(server.port > 0 ? server.port : 22);
        return launchProcess(exe, quoteArgument(exe.wstring()) + L" -url " + quoteArgument(url));
    }

    const std::wstring cdCommand = L"cd " + shellSingleQuote(dir);
    std::vector<std::wstring> lines;
    std::wstring rawText;
    if (matched && readFileText(*matched, rawText)) {
        for (std::wstring_view rest(rawText);;) {
            const auto nl = rest.find(L'\n');
            auto line = rest.substr(0, nl);
            if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
            lines.emplace_back(line);
            if (nl == std::wstring_view::npos) break;
            rest.remove_prefix(nl + 1);
        }
        size_t authStart = lines.size(), authEnd = lines.size();
        for (size_t i = 0; i < lines.size(); ++i) {
            const auto t = trim(lines[i]);
            if (t.size() >= 2 && t.front() == L'[' && t.back() == L']') {
                const auto name = lowerAscii(trim(std::wstring_view(t).substr(1, t.size() - 2)));
                if (name == L"connection:authentication") {
                    authStart = i + 1;
                } else if (authStart < lines.size()) {
                    authEnd = i;
                    break;
                }
            }
        }
        if (authStart == lines.size()) {
            lines.push_back(L"[CONNECTION:AUTHENTICATION]");
            authStart = lines.size();
            authEnd = lines.size();
        }
        int expectCount = 0;
        size_t usePos = std::wstring::npos, countPos = std::wstring::npos;
        for (size_t i = authStart; i < authEnd; ++i) {
            const auto eq = lines[i].find(L'=');
            if (eq == std::wstring::npos) continue;
            const auto key = lowerAscii(trim(std::wstring_view(lines[i]).substr(0, eq)));
            const auto val = trim(std::wstring_view(lines[i]).substr(eq + 1));
            if (key == L"useexpectsend") usePos = i;
            else if (key == L"expectsend_count") {
                countPos = i;
                wchar_t* end = nullptr;
                const long parsed = std::wcstol(std::wstring(val).c_str(), &end, 10);
                if (end && !*end && parsed >= 0 && parsed < 1000) expectCount = static_cast<int>(parsed);
            }
        }
        if (usePos != std::wstring::npos) lines[usePos] = L"UseExpectSend=1";
        else lines.insert(lines.begin() + static_cast<ptrdiff_t>(authEnd++), L"UseExpectSend=1");
        const auto nextCountLine = L"ExpectSend_Count=" + std::to_wstring(expectCount + 1);
        if (countPos != std::wstring::npos) lines[countPos] = nextCountLine;
        else lines.insert(lines.begin() + static_cast<ptrdiff_t>(authEnd++), nextCountLine);
        const auto idx = std::to_wstring(expectCount);
        const std::vector<std::wstring> extra{
            L"ExpectSend_Expect_" + idx + L"=",
            L"ExpectSend_Send_" + idx + L"=" + cdCommand,
            L"ExpectSend_Hide_" + idx + L"=0",
        };
        lines.insert(lines.begin() + static_cast<ptrdiff_t>(authEnd), extra.begin(), extra.end());
    } else {
        lines = {
            L"[SessionInfo]",
            L"Version=8.0",
            L"[CONNECTION]",
            L"Protocol=SSH",
            L"Host=" + server.host,
            L"Port=" + std::to_wstring(server.port > 0 ? server.port : 22),
            L"[CONNECTION:AUTHENTICATION]",
            L"UserName=" + server.user,
            L"UseExpectSend=1",
            L"ExpectSend_Count=1",
            L"ExpectSend_Expect_0=",
            L"ExpectSend_Send_0=" + cdCommand,
            L"ExpectSend_Hide_0=0",
        };
    }

    std::wstring joined;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i) joined += L"\r\n";
        joined += lines[i];
    }
    joined += L"\r\n";

    fs::path dirPath = fs::path(configPath()).parent_path() / L"xshell";
    if (dirPath.parent_path().empty()) {
        dirPath = fs::temp_directory_path() / L"SlurmMonitor" / L"xshell";
    }
    const auto sanitizeName = [](std::wstring_view text) {
        std::wstring clean;
        clean.reserve(text.size());
        for (const wchar_t ch : text) {
            if (ch < 0x20 || std::wstring_view(L"\\/:*?\"<>|").find(ch) != std::wstring_view::npos) {
                clean.push_back(L'_');
            } else {
                clean.push_back(ch);
            }
        }
        clean = trim(clean);
        while (!clean.empty() && (clean.back() == L'.' || clean.back() == L' ')) clean.pop_back();
        return clean;
    };
    std::wstring trimmedDir = dir;
    while (trimmedDir.size() > 1 && trimmedDir.back() == L'/') trimmedDir.pop_back();
    const auto slash = trimmedDir.find_last_of(L'/');
    const auto lastSeg = slash == std::wstring::npos ? trimmedDir : trimmedDir.substr(slash + 1);
    const auto srvLabel = sanitizeName(server.name.empty() ? server.host : server.name);
    const auto dirLabel = sanitizeName(lastSeg);
    std::wstring baseName = srvLabel;
    if (!dirLabel.empty() && dirLabel != L"_") {
        if (!baseName.empty()) baseName += L" - ";
        baseName += dirLabel;
    }
    if (baseName.empty()) baseName = server.id.empty() ? L"session" : server.id;
    constexpr size_t maxBaseLen = 48;
    if (baseName.size() > maxBaseLen) {
        size_t cut = maxBaseLen;
        if (cut > 0 && baseName[cut - 1] >= 0xD800 && baseName[cut - 1] <= 0xDBFF) --cut;
        baseName.resize(cut);
        while (!baseName.empty() && (baseName.back() == L'.' || baseName.back() == L' ')) baseName.pop_back();
    }
    auto outPath = dirPath / (baseName + L".xsh");
    if (!writeUtf16LeBom(outPath, joined)) {
        bool writtenOk = false;
        for (int n = 2; n <= 5 && !writtenOk; ++n) {
            outPath = dirPath / (baseName + L" (" + std::to_wstring(n) + L").xsh");
            writtenOk = writeUtf16LeBom(outPath, joined);
        }
        if (!writtenOk) {
            const auto tag = guid();
            outPath = dirPath / (baseName + L"-" + (tag.size() > 8 ? tag.substr(0, 8) : tag) + L".xsh");
            if (!writeUtf16LeBom(outPath, joined)) return L"无法写入临时 Xshell 会话文件。";
        }
    }
    return launchProcess(exe, quoteArgument(exe.wstring()) + L" " + quoteArgument(outPath.wstring()), dir);
} catch (...) {
    return L"无法打开 Xshell，请检查安装路径和会话目录。";
}

} // namespace slurm
