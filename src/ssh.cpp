#include "ssh.h"

#include <aclapi.h>
#include <array>
#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>

namespace slurm {
namespace {

std::wstring openSshPath() {
    wchar_t buffer[MAX_PATH]{};
    if (!GetSystemDirectoryW(buffer, ARRAYSIZE(buffer))) return {};
    auto path = std::wstring(buffer) + L"\\OpenSSH\\ssh.exe";
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES ? path : std::wstring{};
}

struct CompareCaseInsensitive {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    }
};

std::wstring childEnvironment(const std::wstring& helperMode) {
    std::map<std::wstring, std::wstring, CompareCaseInsensitive> values;
    const std::unique_ptr<wchar_t, decltype(&FreeEnvironmentStringsW)> block(GetEnvironmentStringsW(),
                                                                          FreeEnvironmentStringsW);
    if (block) {
        for (const auto* entry = block.get(); *entry; entry += wcslen(entry) + 1) {
            const std::wstring_view pair(entry);
            const auto separator = pair.find(L'=', 1);
            if (separator != std::wstring_view::npos) {
                values.emplace(pair.substr(0, separator), pair.substr(separator + 1));
            }
        }
    }
    values.erase(L"SLURM_MONITOR_SSH_HELPER");
    values.erase(L"SSH_ASKPASS");
    values.erase(L"SSH_ASKPASS_REQUIRE");
    values.erase(L"SSH_ASKPASS_PROMPT");
    if (!helperMode.empty()) {
        values[L"SLURM_MONITOR_SSH_HELPER"] = helperMode;
        values[L"SSH_ASKPASS"] = modulePath();
        values[L"SSH_ASKPASS_REQUIRE"] = L"force";
        values[L"DISPLAY"] = L"slurm-monitor";
    }
    std::wstring result;
    for (const auto& [key, value] : values) {
        result.append(key).append(L"=").append(value).push_back(L'\0');
    }
    result.push_back(L'\0');
    return result;
}

std::wstring firstDiagnostic(std::string_view output) {
    const auto limit = output.substr(0, 420);
    std::wstring diagnostic = trim(fromUtf8(limit));
    for (auto& ch : diagnostic) if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
    return diagnostic;
}

std::wstring describeSshError(std::string_view output) {
    if (output.find("REMOTE HOST IDENTIFICATION HAS CHANGED") != std::string_view::npos) {
        return L"SSH 主机指纹已变更。请与管理员核对现有记录。";
    }
    if (output.find("Host key verification failed") != std::string_view::npos ||
        output.find("strict checking") != std::string_view::npos) {
        return L"SSH 主机指纹待核验。请在「服务器」页选择「核验主机」。";
    }
    if (output.find("UNPROTECTED PRIVATE KEY FILE") != std::string_view::npos ||
        output.find("are too open") != std::string_view::npos) {
        return L"私钥文件权限过宽被 OpenSSH 拒绝。请右键文件→属性→安全→高级，禁用继承并仅保留当前用户只读权限。";
    }
    if (output.find("invalid format") != std::string_view::npos ||
        output.find("error in libcrypto") != std::string_view::npos ||
        output.find("Load key") != std::string_view::npos) {
        return L"私钥格式无法被 OpenSSH 加载。PuTTY .ppk 请先用 PuTTYgen 导出 OpenSSH 密钥；若密钥带口令保护，请先加入 ssh-agent。";
    }
    if (output.find("no mutual signature algorithm") != std::string_view::npos ||
        output.find("no matching host key type") != std::string_view::npos) {
        return L"SSH 密钥或主机签名算法不兼容。请确认服务端支持的 RSA/ED25519 算法。";
    }
    if (output.find("Permission denied") != std::string_view::npos) {
        return L"SSH 认证失败。请检查用户名、密码、私钥或 ssh-agent；Windows 下的私钥文件还需确保仅当前用户有读取权限。";
    }
    const auto detail = firstDiagnostic(output);
    return detail.empty() ? L"SSH 连接已关闭" : detail;
}

bool authenticationDenied(std::string_view output, const Server& server) {
    const auto prefix = toUtf8(server.user + L"@" + server.host) + ": Permission denied (";
    while (!output.empty()) {
        const auto end = output.find('\n');
        auto line = output.substr(0, end);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (line.size() >= prefix.size() + 2 && line.ends_with(").") &&
            _strnicmp(line.data(), prefix.data(), prefix.size()) == 0) return true;
        if (end == std::string_view::npos) break;
        output.remove_prefix(end + 1);
    }
    return false;
}

struct KeyBytes {
    std::string data;
    ~KeyBytes() {
        if (!data.empty()) SecureZeroMemory(data.data(), data.size());
    }
};

std::wstring readRawFile(const std::wstring& path, std::string& bytes, size_t maxBytes) {
    Handle file(CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return L"找不到或无法读取配置的 SSH 私钥文件。";
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart < 0) return L"无法读取配置的 SSH 私钥文件。";
    if (static_cast<unsigned long long>(size.QuadPart) > maxBytes) {
        return L"配置的 SSH 私钥文件过大，请确认选择了正确的私钥文件。";
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD chunk = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 65536));
        if (!ReadFile(file.get(), bytes.data() + offset, want, &chunk, nullptr)) {
            return L"无法读取配置的 SSH 私钥文件。";
        }
        if (!chunk) break;
        offset += chunk;
    }
    bytes.resize(offset);
    return {};
}

bool normalizePrivateKey(std::string& bytes, std::wstring& error) {
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB &&
        static_cast<unsigned char>(bytes[2]) == 0xBF) {
        bytes.erase(0, 3);
    }
    if (bytes.empty()) {
        error = L"配置的 SSH 私钥文件为空。";
        return false;
    }
    if (std::string_view(bytes).starts_with("PuTTY-User-Key-File-")) {
        error = L"OpenSSH 无法直接读取 PuTTY .ppk 私钥。请用 PuTTYgen 打开后选择 Conversions → Export OpenSSH key 导出再配置。";
        return false;
    }
    if (bytes.back() != '\n') bytes.push_back('\n');
    return true;
}

std::wstring stagedKeyDirectory() {
    std::wstring base;
    if (const auto settings = configPath(); !settings.empty()) {
        const auto slash = settings.find_last_of(L"/\\");
        if (slash != std::wstring::npos) base = settings.substr(0, slash);
    }
    if (base.empty()) {
        wchar_t temp[MAX_PATH]{};
        const DWORD len = GetTempPathW(ARRAYSIZE(temp), temp);
        if (len) {
            base = std::wstring(temp, len);
            while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) base.pop_back();
            base += L"\\SlurmMonitor";
        }
    }
    if (base.empty()) return {};
    CreateDirectoryW(base.c_str(), nullptr);
    const auto keysDir = base + L"\\keys";
    CreateDirectoryW(keysDir.c_str(), nullptr);
    const auto attr = GetFileAttributesW(keysDir.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) ? keysDir : std::wstring{};
}

std::wstring safeKeyStem(std::wstring_view id) {
    const bool safe = !id.empty() && id.size() <= 64 &&
                      std::all_of(id.begin(), id.end(), [](wchar_t ch) {
                          return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') ||
                                 (ch >= L'A' && ch <= L'F') || ch == L'-';
                      });
    return safe ? std::wstring(id) : guid();
}

struct AclOwner {
    PACL dacl = nullptr;
    ~AclOwner() {
        if (dacl) LocalFree(dacl);
    }
};

bool createUserOnlyDacl(AclOwner& owner, std::vector<BYTE>& userBuffer) {
    Handle token;
    HANDLE rawToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken)) return false;
    token.reset(rawToken);
    DWORD needed = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &needed);
    if (!needed) return false;
    userBuffer.resize(needed);
    if (!GetTokenInformation(token.get(), TokenUser, userBuffer.data(), needed, &needed)) return false;
    auto* user = reinterpret_cast<TOKEN_USER*>(userBuffer.data());

    EXPLICIT_ACCESSW access{};
    access.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
    access.grfAccessMode = SET_ACCESS;
    access.grfInheritance = NO_INHERITANCE;
    access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    access.Trustee.TrusteeType = TRUSTEE_IS_USER;
    access.Trustee.ptstrName = reinterpret_cast<LPWSTR>(user->User.Sid);
    return SetEntriesInAclW(1, &access, nullptr, &owner.dacl) == ERROR_SUCCESS && owner.dacl != nullptr;
}

bool stagedContentMatches(const std::wstring& path, std::string_view expected) {
    KeyBytes existing;
    return readRawFile(path, existing.data, expected.size() + 1).empty() && existing.data == expected;
}

bool writeStagedFile(const std::wstring& path, std::string_view bytes, SECURITY_ATTRIBUTES* security, DWORD& error) {
    Handle file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, security, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) {
        error = GetLastError();
        return false;
    }
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - offset, 65536));
        if (!WriteFile(file.get(), bytes.data() + offset, chunk, &written, nullptr) || written != chunk) {
            error = GetLastError();
            return false;
        }
        offset += written;
    }
    return true;
}

} // namespace

std::wstring stagePrivateKey(const Server& server, std::wstring& stagedPath) {
    stagedPath.clear();
    static std::mutex mutex;
    std::lock_guard lock(mutex);

    constexpr size_t maxKeyBytes = 256 * 1024;
    KeyBytes keyBytes;
    if (const auto readErr = readRawFile(server.keyPath, keyBytes.data, maxKeyBytes); !readErr.empty()) {
        return readErr;
    }
    std::wstring formatErr;
    if (!normalizePrivateKey(keyBytes.data, formatErr)) return formatErr;

    const auto dir = stagedKeyDirectory();
    if (dir.empty()) return L"无法创建本地私钥托管目录。";

    AclOwner acl;
    std::vector<BYTE> userBuffer;
    if (!createUserOnlyDacl(acl, userBuffer)) return L"无法为托管私钥生成当前用户权限描述符。";

    SECURITY_DESCRIPTOR sd{};
    if (!InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) ||
        !SetSecurityDescriptorDacl(&sd, TRUE, acl.dacl, FALSE) ||
        !SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED)) {
        return L"无法配置托管私钥的安全属性。";
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), &sd, FALSE};

    const auto stem = safeKeyStem(server.id);
    std::wstring target = dir + L"\\" + stem + L".key";
    if (!stagedContentMatches(target, keyBytes.data)) {
        DWORD writeError = ERROR_SUCCESS;
        if (!writeStagedFile(target, keyBytes.data, &sa, writeError)) {
            if (writeError == ERROR_SHARING_VIOLATION) {
                target = dir + L"\\" + stem + L"-" + guid() + L".key";
                if (!writeStagedFile(target, keyBytes.data, &sa, writeError)) {
                    return L"无法写入受保护的私钥副本：" + windowsError(writeError);
                }
            } else {
                return L"无法写入受保护的私钥副本：" + windowsError(writeError);
            }
        }
    }

    const DWORD aclStatus = SetNamedSecurityInfoW(
        target.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        nullptr, nullptr, acl.dacl, nullptr);
    if (aclStatus != ERROR_SUCCESS) {
        return L"无法设置私钥副本的只读访问权限：" + windowsError(aclStatus);
    }

    stagedPath = std::move(target);
    return {};
}

std::wstring SshSession::start(const Server& server, bool verify) {
    const auto ssh = openSshPath();
    if (ssh.empty()) return L"请在 Windows「可选功能」中启用 OpenSSH 客户端。";
    if (!serverAddressValid(server)) return L"SSH 服务器地址格式不正确。";
    std::wstring stagedKeyPath;
    if (!verify && server.auth == Auth::Key && !server.keyPath.empty()) {
        if (const auto keyError = stagePrivateKey(server, stagedKeyPath); !keyError.empty()) {
            return keyError;
        }
    }

    const auto helperMode = verify ? L"trust" : hasSecret(server) ? server.id : std::wstring{};
    std::wstring command = quoteArgument(ssh) + L" -F NUL -T";
    command += L" -o ConnectTimeout=8 -o ConnectionAttempts=1 -o ServerAliveInterval=30"
               L" -o ServerAliveCountMax=2 -o ClearAllForwardings=yes -o UpdateHostKeys=no"
               L" -o NumberOfPasswordPrompts=1 -o FingerprintHash=sha256"
               L" -o PubkeyAcceptedKeyTypes=+ssh-rsa -o HostKeyAlgorithms=+ssh-rsa";
    command += verify ? L" -o StrictHostKeyChecking=ask -o PreferredAuthentications=none -o LogLevel=INFO"
                      : L" -o StrictHostKeyChecking=yes -o LogLevel=ERROR";
    const auto settings = configPath();
    if (!settings.empty()) {
        auto knownHosts = settings.substr(0, settings.find_last_of(L"/\\") + 1) + L"known_hosts";
        std::replace(knownHosts.begin(), knownHosts.end(), L'\\', L'/');
        command += L" -o " + quoteArgument(L"UserKnownHostsFile=\"" + knownHosts +
                                           L"\" ~/.ssh/known_hosts ~/.ssh/known_hosts2");
    }
    command += helperMode.empty() ? L" -o BatchMode=yes" : L" -o BatchMode=no";
    if (!verify) {
        if (server.auth == Auth::Password) {
            if (helperMode.empty()) return L"请编辑服务器并保存 SSH 密码。";
            command += L" -o PreferredAuthentications=password,keyboard-interactive";
        } else {
            command += L" -o PreferredAuthentications=publickey";
            if (!stagedKeyPath.empty()) command += L" -o IdentitiesOnly=yes -i " + quoteArgument(stagedKeyPath);
        }
    }
    command += L" -p " + std::to_wstring(server.port) + L" -l " + quoteArgument(server.user);
    command += L" -- " + quoteArgument(server.host) + (verify ? L" true" : L" sh -s");
    auto environment = childEnvironment(helperMode);

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    const auto pipeName = L"\\\\.\\pipe\\SlurmMonitor-" + guid();
    const auto inputName = pipeName + L"-in";
    Handle parentIn(CreateNamedPipeW(inputName.c_str(), PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED |
                                   FILE_FLAG_FIRST_PIPE_INSTANCE,
                                   PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
                                   1, 16384, 0, 0, nullptr));
    if (!parentIn) return windowsError(GetLastError());
    Handle childIn(CreateFileW(inputName.c_str(), GENERIC_READ, 0, &inherit, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!childIn) return windowsError(GetLastError());

    Handle parentOut(CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
                                    FILE_FLAG_FIRST_PIPE_INSTANCE,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_REJECT_REMOTE_CLIENTS,
                                    1, 0, 65536, 0, nullptr));
    if (!parentOut) return windowsError(GetLastError());
    Handle childOut(CreateFileW(pipeName.c_str(), GENERIC_WRITE, 0, &inherit, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!childOut) return windowsError(GetLastError());
    Handle discardedOutput;
    if (verify) {
        discardedOutput.reset(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                         &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!discardedOutput) return windowsError(GetLastError());
    }

    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) return windowsError(GetLastError());
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        return windowsError(GetLastError());
    }
    Handle readReady(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!readReady) return windowsError(GetLastError());

    SIZE_T attributeBytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeBytes);
    std::vector<std::max_align_t> attributeStorage(
        (attributeBytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeStorage.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributeBytes)) return windowsError(GetLastError());
    HANDLE inherited[] = {childIn.get(), childOut.get(), discardedOutput.get()};
    const auto updated = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                   inherited, sizeof(HANDLE) * (verify ? 3 : 2), nullptr, nullptr);
    PROCESS_INFORMATION info{};
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = childIn.get();
    startup.StartupInfo.hStdOutput = verify ? discardedOutput.get() : childOut.get();
    startup.StartupInfo.hStdError = childOut.get();
    startup.lpAttributeList = attributes;
    const auto created = updated && CreateProcessW(ssh.c_str(), command.data(), nullptr, nullptr, TRUE,
        EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED,
        environment.data(), nullptr, &startup.StartupInfo, &info);
    const auto error = GetLastError();
    DeleteProcThreadAttributeList(attributes);
    if (!created) return windowsError(error);

    Handle process(info.hProcess);
    Handle thread(info.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        const auto startError = GetLastError();
        TerminateProcess(process.get(), 1);
        return windowsError(startError);
    }
    job_ = std::move(job);
    process_ = std::move(process);
    stdin_ = std::move(parentIn);
    stdout_ = std::move(parentOut);
    readReady_ = std::move(readReady);
    return {};
}

void SshSession::disconnect() {
    job_.reset();
    stdin_.reset();
    stdout_.reset();
    process_.reset();
    readReady_.reset();
}

SshReply SshSession::fail(std::string output, bool timeout) {
    disconnect();
    return {std::move(output), timeout ? L"SSH 采集超时，稍后重试。" : std::wstring{}, false};
}

SshReply SshSession::read(std::string_view marker, DWORD timeout, HANDLE stop) {
    constexpr size_t outputLimit = 8 * 1024 * 1024;
    const auto deadline = GetTickCount64() + timeout;
    std::array<char, 8192> buffer{};
    std::string output;
    const auto readFailure = [&](DWORD error) -> SshReply {
        // Verification needs the natural SSH exit status after stderr closes.
        if (marker.empty() && (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF)) {
            return {std::move(output), {}, false};
        }
        return fail(std::move(output), false);
    };
    while (GetTickCount64() < deadline) {
        ResetEvent(readReady_.get());
        OVERLAPPED request{};
        request.hEvent = readReady_.get();
        DWORD bytes = 0;
        if (!ReadFile(stdout_.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &bytes, &request)) {
            const auto error = GetLastError();
            if (error != ERROR_IO_PENDING) return readFailure(error);
            const HANDLE signals[]{stop, readReady_.get()};
            const auto now = GetTickCount64();
            const auto remaining = deadline > now ? deadline - now : 0;
            const auto ready = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE,
                                                      static_cast<DWORD>(remaining));
            if (ready != WAIT_OBJECT_0 + 1) {
                CancelIoEx(stdout_.get(), &request);
                GetOverlappedResult(stdout_.get(), &request, &bytes, TRUE);
                auto reply = fail(std::move(output), ready == WAIT_TIMEOUT);
                reply.stopped = ready == WAIT_OBJECT_0;
                return reply;
            }
            if (!GetOverlappedResult(stdout_.get(), &request, &bytes, FALSE)) return readFailure(GetLastError());
        }
        if (!bytes) return readFailure(ERROR_HANDLE_EOF);
        const auto start = output.size() > marker.size() ? output.size() - marker.size() : 0;
        output.append(buffer.data(), bytes);
        if (!marker.empty()) {
            const auto end = output.find(marker, start);
            if (end != std::string::npos && end <= outputLimit) {
                output.resize(end);
                return {std::move(output), {}, false};
            }
        }
        if (output.size() > outputLimit) {
            disconnect();
            return {{}, L"SSH 返回数据超出 8 MiB，采集已停止。", false};
        }
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
            disconnect();
            return {{}, {}, true};
        }
    }
    return fail(std::move(output), true);
}

SshReply SshSession::collect(const Server& server, std::string_view script, HANDLE stop, DWORD timeout) {
    if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return {{}, {}, true};
    if (!process_ || WaitForSingleObject(process_.get(), 0) == WAIT_OBJECT_0) {
        disconnect();
        if (auto error = start(server, false); !error.empty()) return {{}, std::move(error), false};
    }

    const auto marker = "@@SLURM_MONITOR_END_" + toUtf8(guid()) + "@@";
    auto command = std::string(script) + "\nprintf '\\n%s\\n' '" + marker + "'\n";
    if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
        disconnect();
        return {{}, {}, true};
    }
    // SSH can be waiting on authentication while its stdin buffer is full.
    ResetEvent(readReady_.get());
    OVERLAPPED request{};
    request.hEvent = readReady_.get();
    DWORD written = 0;
    auto sent = WriteFile(stdin_.get(), command.data(), static_cast<DWORD>(command.size()), &written, &request);
    if (!sent && GetLastError() == ERROR_IO_PENDING) {
        const HANDLE signals[]{stop, readReady_.get()};
        const auto ready = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, timeout);
        if (ready != WAIT_OBJECT_0 + 1) {
            CancelIoEx(stdin_.get(), &request);
            GetOverlappedResult(stdin_.get(), &request, &written, TRUE);
            auto reply = fail({}, ready == WAIT_TIMEOUT);
            reply.stopped = ready == WAIT_OBJECT_0;
            return reply;
        }
        sent = GetOverlappedResult(stdin_.get(), &request, &written, FALSE);
    }
    if (!sent || written != command.size()) {
        // The SSH process may have rejected authentication before it read stdin. Read its diagnostic.
        auto reply = read({}, 1500, stop);
        disconnect();
        if (!reply.stopped && reply.error.empty()) reply.error = describeSshError(reply.output);
        return reply;
    }
    auto reply = read("\n" + marker + "\n", timeout, stop);
    if (!process_ && !reply.stopped && reply.error.empty()) reply.error = describeSshError(reply.output);
    return reply;
}

std::wstring trustServer(const Server& server, HANDLE stop) {
    SshSession session;
    if (auto error = session.start(server, true); !error.empty()) return error;
    auto reply = session.read({}, 120000, stop);
    if (reply.stopped) return {};
    if (!reply.error.empty()) return reply.error;
    if (reply.output.find("Failed to add the host") != std::string::npos) {
        return L"本机无法保存 SSH 主机指纹。请检查 SlurmMonitor 数据目录的写入权限。";
    }
    if (reply.output.find("REMOTE HOST IDENTIFICATION HAS CHANGED") != std::string::npos ||
        reply.output.find("Host key verification failed") != std::string::npos) return describeSshError(reply.output);
    if (session.process_) {
        const HANDLE signals[]{stop, session.process_.get()};
        const auto ended = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, 1500);
        if (ended == WAIT_OBJECT_0) return {};
        DWORD exitCode = 0;
        if (ended == WAIT_OBJECT_0 + 1 && GetExitCodeProcess(session.process_.get(), &exitCode)) {
            // OpenSSH checks the host key before trying the intentionally disabled authentication.
            if (exitCode == 0 || (exitCode == 255 && authenticationDenied(reply.output, server))) return {};
        }
    }
    if (reply.output.empty()) return L"未收到 SSH 主机核验结果。";
    return describeSshError(reply.output);
}

} // namespace slurm
