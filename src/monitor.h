#pragma once

#include "platform.h"

#include <ctime>
#include <memory>
#include <optional>
#include <unordered_map>

namespace slurm {

struct Job {
    std::wstring id, name, partition, state, elapsed, limit, nodes, detail, end;
    int cores = 0;
    double memoryMiB = 0;
    std::optional<double> usedCores, usedMiB;
    std::time_t awaitingSince = 0;
    std::wstring rawId{};
    int taskCurrent = 0, taskTotal = 0, taskFailed = 0;
    std::wstring taskName{};
    std::wstring workDir{};
    bool running() const;
    bool pending() const;
    bool multiTask() const;
    std::wstring taskProgress() const;
    std::wstring shortWorkDir() const;
    std::wstring cpu() const;
    std::wstring usedMemory() const;
    std::wstring memory() const;
};

struct Partition {
    std::wstring name, availability;
    int idleNodes = 0, totalNodes = 0, idleCores = 0, totalCores = 0, mixedNodes = 0;
};

struct Snapshot {
    std::vector<Job> active, awaiting, recent;
    std::vector<Partition> partitions;
    std::time_t sampled = 0;
    std::time_t partitionsSampled = 0;
    bool partitionsStale = false;
    std::wstring partitionsError;
    std::wstring error, warning;
};

struct ServerNodes {
    std::wstring id, name;
    long long idleNodes = 0, totalNodes = 0, mixedNodes = 0, idleCores = 0, totalCores = 0;
    std::time_t partitionsSampled = 0;
    bool hasPartitions = false, partitionsStale = false, online = false, hasError = false;
    std::wstring error;
};

ServerNodes summarizeServerNodes(const Server& server, const Snapshot* data);
size_t selectedServerIndex(const std::vector<ServerNodes>& servers, std::wstring_view id);

struct Notice {
    std::wstring title, text, completion;
};

// Kept across SSH reconnects and worker restarts within the same app session.
class JobTracker {
public:
    void collect(std::string_view raw, const Server& server, std::time_t now, std::vector<Notice>& notices,
                 bool partitionsRequested = false);
    int squeueMode() const { return squeueMode_; }
    std::string scannedHistoryIds() const;
    Snapshot snapshot;

private:
    struct Observed {
        std::time_t first = 0, last = 0;
        bool pending = false, started = false;
    };
    struct SavedTask {
        int current = 0, total = 0, failed = 0;
        std::wstring name;
    };
    std::unordered_map<std::wstring, Observed> observed_;
    std::unordered_map<std::wstring, SavedTask> historyTasks_;
    int squeueMode_ = 0;
    std::time_t historyBaseline_ = 0;
    std::wstring statsWarning_, historyWarning_;
};

struct Update {
    std::wstring serverId;
    unsigned generation = 0;
    Snapshot snapshot;
    std::vector<Notice> notices;
};

inline constexpr UINT monitorMessage = WM_APP + 1;
inline constexpr UINT trustMessage = WM_APP + 2;

class Monitor {
public:
    Monitor();
    ~Monitor();
    std::vector<Update> start(HWND window, const Config& config, unsigned generation);
    std::unordered_set<std::wstring> refresh();
    bool sampling() const;
    void stop();

private:
    struct Worker;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::unordered_map<std::wstring, JobTracker> trackers_;
};

std::string collectionScript(bool history = true, bool partitions = true, bool progress = true,
                             int squeueMode = 0, std::string_view skipHistoryIds = {});
std::wstring stateText(std::wstring_view state);
std::wstring timeText(std::time_t time);
void trimFinishedJobs(std::unordered_map<std::wstring, std::vector<Job>>& jobs, size_t limit = 500);
std::unordered_map<std::wstring, std::vector<Job>> loadFinishedJobs(const std::wstring& path);
bool saveFinishedJobs(const std::wstring& path,
                      const std::unordered_map<std::wstring, std::vector<Job>>& jobs);

} // namespace slurm
