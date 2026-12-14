#include "ntfy.h"
#include <winhttp.h>
#include <algorithm>

namespace slurm {
namespace {
struct Endpoint {
    std::wstring host, path;
    INTERNET_PORT port{};
    bool secure{};
};

bool parse(const std::wstring& topic, const std::wstring& token, Endpoint& target) {
    // 不允许 INI 换行、请求头注入、URL 内嵌凭据或查询参数。
    if (topic.size() > 2048 || token.size() > 2048 ||
        topic.find_first_of(L"?#@\\\"") != std::wstring::npos) return false;
    for (auto c : topic) if (c <= 32 || (c >= 127 && c <= 159) || c == 0x2028 || c == 0x2029) return false;
    for (auto c : token) if (c <= 32 || c >= 127 || c == '"' || c == '\'') return false;
    if (topic.empty()) return true;
    auto url = topic.find(L"://") == std::wstring::npos ? L"https://ntfy.sh/" + topic : topic;
    URL_COMPONENTS u{};
    u.dwStructSize = sizeof(u);
    u.dwHostNameLength = u.dwUrlPathLength = DWORD(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || !u.dwHostNameLength || !u.dwUrlPathLength ||
        (u.nScheme != INTERNET_SCHEME_HTTP && u.nScheme != INTERNET_SCHEME_HTTPS)) return false;
    target = {{u.lpszHostName, u.dwHostNameLength}, {u.lpszUrlPath, u.dwUrlPathLength},
              u.nPort, u.nScheme == INTERNET_SCHEME_HTTPS};
    while (target.path.ends_with(L'/')) target.path.pop_back();
    const auto name = target.path.substr(target.path.rfind(L'/') + 1);
    return !name.empty() && name.size() <= 64 &&
           name.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == name.npos &&
           (topic.find(L"://") != topic.npos || name == topic);
}

using Http = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

// 异步取消后 WinHTTP 仍可能访问正文，最后一次回调负责释放上下文。
struct Transfer {
    Handle event{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::atomic<DWORD> error{0};
    std::string body;
};
void CALLBACK completed(HINTERNET, DWORD_PTR context, DWORD status, void* info, DWORD) noexcept {
    auto* t = reinterpret_cast<Transfer*>(context);
    if (!t) return;
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        delete t;
        return;
    }
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR)
        t->error = static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError;
    else if (status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
             status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE) return;
    SetEvent(t->event.get());
}

std::wstring publish(Http& session, const std::wstring& topic, const std::wstring& token,
                     const std::wstring& title, const std::wstring& body, HANDLE stop) {
    Endpoint e;
    if (topic.empty() || !parse(topic, token, e)) return L"推送失败，请检查 Topic、URL 和 Token。";
    const auto failure = [](DWORD code) {
        return L"推送失败，网络错误 " + std::to_wstring(code);
    };
    // 同一队列复用会话，避免每条消息都创建 WinHTTP 连接池和后台资源。
    if (!session) {
        session.reset(WinHttpOpen(L"SlurmMonitor", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr,
                                  WINHTTP_FLAG_ASYNC));
        if (!session) return failure(GetLastError());
        if (!WinHttpSetTimeouts(session.get(), 4000, 5000, 5000, 6000)) {
            const auto error = GetLastError();
            session.reset();
            return failure(error);
        }
    }
    Http conn(WinHttpConnect(session.get(), e.host.c_str(), e.port, 0), WinHttpCloseHandle);
    if (!conn) return failure(GetLastError());
    Http req(WinHttpOpenRequest(conn.get(), L"POST", e.path.c_str(), nullptr, nullptr, nullptr,
                                e.secure ? WINHTTP_FLAG_SECURE : 0), WinHttpCloseHandle);
    DWORD disabled = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES;
    if (!req || !WinHttpSetOption(req.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)))
        return failure(GetLastError());

    // RFC 2047 的 Q 编码保证中文标题也只占用 ASCII 请求头。
    std::wstring headers = L"Content-Type: text/plain; charset=utf-8\r\nTitle: =?UTF-8?Q?";
    constexpr wchar_t hex[] = L"0123456789ABCDEF";
    for (unsigned char c : toUtf8(title)) {
        headers += L'=';
        headers += hex[c >> 4];
        headers += hex[c & 15];
    }
    headers += L"?=\r\n";
    if (!token.empty()) headers += L"Authorization: Bearer " + token + L"\r\n";
    auto transfer = std::make_unique<Transfer>();
    if (!transfer->event) return failure(GetLastError());
    transfer->body = toUtf8(body);
    if (transfer->body.size() > 4096) {
        size_t end = 4093;
        while ((transfer->body[end] & 0xc0) == 0x80) --end;
        transfer->body.resize(end);
        transfer->body += "...";
    }
    auto context = reinterpret_cast<DWORD_PTR>(transfer.get());
    if (WinHttpSetStatusCallback(req.get(), completed, WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS |
                                 WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK ||
        !WinHttpSetOption(req.get(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)))
        return failure(GetLastError());
    auto* t = transfer.release();
    const HANDLE events[]{stop, t->event.get()};
    const auto size = static_cast<DWORD>(t->body.size());
    // 仅队列线程操作请求句柄。退出事件优先，取消不需要等到网络超时。
    for (int phase = 0; phase < 2; ++phase) {
        if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) return L"已取消推送";
        const BOOL ok = phase ? WinHttpReceiveResponse(req.get(), nullptr) :
            WinHttpSendRequest(req.get(), headers.c_str(), DWORD(-1), t->body.data(), size, size, context);
        if (!ok) return failure(GetLastError());
        const auto signal = WaitForMultipleObjects(2, events, FALSE, 15000);
        if (signal != WAIT_OBJECT_0 + 1) return signal == WAIT_TIMEOUT ? L"推送超时" : L"已取消推送";
        if (const DWORD error = t->error.load()) return failure(error);
    }
    DWORD status{}, length = sizeof(status);
    if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &status, &length, nullptr)) return failure(GetLastError());
    return status >= 200 && status < 300 ? L"测试推送成功，服务已接收。" :
           L"推送失败，服务器返回 HTTP " + std::to_wstring(status);
}
} // namespace

bool validNtfy(const std::wstring& topic, const std::wstring& token) {
    Endpoint e;
    return parse(topic, token, e);
}

bool Ntfy::push(const Config& c, const std::wstring& title, const std::wstring& body,
                std::shared_ptr<NtfyResult> test) noexcept try {
    std::lock_guard lock(mutex_);
    if (closing_ || queue_.size() >= 64) return false;
    if (!thread_.joinable()) {
        stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!stop_) return false;
        thread_ = std::thread(&Ntfy::run, this);
    }
    // 测试优先，限制单条消息和累计队列的内存占用。
    Item item{c.ntfyTopic, c.ntfyToken, title, body.substr(0, 4096), test};
    if (test) queue_.push_front(std::move(item));
    else queue_.push_back(std::move(item));
    wake_.notify_one();
    return true;
} catch (...) { return false; }

void Ntfy::run() noexcept try {
    Http session(nullptr, WinHttpCloseHandle);
    for (;;) {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return closing_ || !queue_.empty(); });
        if (closing_) return;
        auto item = std::move(queue_.front());
        queue_.pop_front();
        lock.unlock();
        try {
            auto result = publish(session, item.topic, item.token, item.title, item.body, stop_.get());
            if (item.test) item.test->message = std::move(result);
        } catch (...) {
            // 空结果由对话框显示为内部错误。
        }
        if (item.test) item.test->ready.store(true);
    }
} catch (...) {}

void Ntfy::shutdown() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        queue_.clear();
        if (stop_) SetEvent(stop_.get());
    }
    wake_.notify_one();
    if (thread_.joinable()) thread_.join();
    stop_.reset();
}
} // namespace slurm
