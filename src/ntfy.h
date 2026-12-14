#pragma once
#include "platform.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

namespace slurm {
bool validNtfy(const std::wstring& topic, const std::wstring& token);

// 测试结果与窗口生命周期分离，关闭对话框无需等待网络。
struct NtfyResult {
    std::wstring message;
    std::atomic<bool> ready{false};
};

class Ntfy {
public:
    ~Ntfy() { shutdown(); }
    bool push(const Config& config, const std::wstring& title, const std::wstring& body,
              std::shared_ptr<NtfyResult> test = {}) noexcept;
    void shutdown();
private:
    struct Item {
        std::wstring topic, token, title, body;
        std::shared_ptr<NtfyResult> test;
    };
    void run() noexcept;
    std::deque<Item> queue_;
    std::mutex mutex_;
    std::condition_variable wake_;
    Handle stop_;
    std::thread thread_;
    bool closing_ = false;
};
} // namespace slurm
