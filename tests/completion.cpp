#include "../src/app.h"
#include "../src/flyout_geometry.h"
#include "../src/ssh.h"
#include "../src/xshell.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>

using namespace slurm;

namespace {

const std::time_t base = std::time(nullptr) - 300;
const Server server{L"01234567-89ab-cdef-0123-456789abcdef", L"Test", L"localhost", L"user", L""};
int checks = 0;

void check(bool good, const char* description) {
    ++checks;
    if (good) return;
    std::fprintf(stderr, "FAIL: %s\n", description);
    std::exit(1);
}

std::string line(std::initializer_list<std::string_view> values) {
    std::string row;
    bool first = true;
    for (const auto value : values) {
        if (!first) row += '\x1f';
        first = false;
        row += value;
    }
    return row + "\n";
}

std::string queue(std::string_view id, std::string_view state, std::string_view rawId = {}) {
    if (rawId.empty()) rawId = id.substr(0, id.find_first_of("_+"));
    return line({id, rawId, "compute", state, "01:00:00", "02:00:00", "8", "cpu=8,mem=4G", "node1",
                 "None", "test job"});
}

std::string finished(std::string_view id, std::string_view state, int seconds) {
    return line({id, "compute", state, "01:01:00", "02:00:00", "8", "4G", "1", "node1", "0:0",
                 toUtf8(accountingStamp(base + seconds)), "test job"});
}

std::vector<Notice> poll(JobTracker& tracker, int seconds, const std::string& jobs = {},
                         const std::string& history = {}, int historyStatus = 0, int queueStatus = 0,
                         const std::string& extra = {}, bool requested = false) {
    std::vector<Notice> notices;
    auto raw = "@@SM Q " + std::to_string(queueStatus) + "\n" + jobs;
    if (historyStatus >= 0) raw += "@@SM H " + std::to_string(historyStatus) + "\n" + history;
    tracker.collect(raw + extra, server, base + seconds, notices, requested);
    return notices;
}

void testTerminalStates() {
    JobTracker tracker;
    constexpr std::string_view states[]{"COMPLETED", "FAILED", "TIMEOUT", "CANCELLED by 1234",
                                        "OUT_OF_MEMORY", "NODE_FAIL", "PREEMPTED"};
    std::string allQueue, allFinished;
    for (size_t i = 0; i < ARRAYSIZE(states); ++i) {
        const auto id = "123_" + std::to_string(i + 1);
        allQueue += queue(id, "RUNNING");
        allFinished += finished(id, states[i], 20);
    }
    const auto old = finished("100", "COMPLETED", -15);
    check(poll(tracker, 0, allQueue, old).empty(), "first sample suppresses old notices");
    check(tracker.snapshot.recent.size() == 1, "first sample displays old history");
    check(poll(tracker, 24, allQueue, {}, 0, 1).empty(), "queue failure emits no completion");
    check(tracker.snapshot.active.size() == ARRAYSIZE(states), "queue failure retains previous active jobs");
    check(poll(tracker, 30, {}, {}, 1).empty(), "sacct failure emits no completion");
    check(tracker.snapshot.awaiting.size() == ARRAYSIZE(states), "queue departures stay visible");
    check(!tracker.snapshot.warning.empty() && tracker.snapshot.recent.size() == 1,
          "sacct failure preserves history and warns");
    check(poll(tracker, 40).empty() && tracker.snapshot.awaiting.size() == ARRAYSIZE(states),
          "successful but lagging sacct leaves jobs awaiting confirmation");
    allFinished += finished("123_1.batch", "FAILED", 19) + finished("123_1.extern", "COMPLETED", 21)
                 + finished("123.batch", "FAILED", 19)
                 + finished("123_1", "COMPLETED", 20) + finished("124", "CANCELLED+", -10);
    const auto notices = poll(tracker, 60, {}, allFinished);
    check(notices.size() == ARRAYSIZE(states), "all requested terminal states notify once");
    check(tracker.snapshot.awaiting.empty(), "accounting resolves all array tasks");
    check(tracker.snapshot.recent.size() == ARRAYSIZE(states) + 2, "retain previous history and ignore job steps");
    check(notices[3].title == L"作业已取消", "normalize CANCELLED by uid");
    check(notices.front().completion == completionKey(server.id, L"123_1", accountingStamp(base + 20)),
          "notice uses same stable key as dismissal");
    check(poll(tracker, 70).empty(), "temporary omission does not delete retained jobs");
    check(poll(tracker, 80, {}, allFinished).empty(), "accounting duplicates do not notify again");
    check(poll(tracker, 7401).empty() && tracker.snapshot.recent.empty(), "history expires after two hours");
}

void testTransitions() {
    JobTracker tracker;
    const auto pend = queue("220", "PENDING"), run = queue("220", "RUNNING");
    check(poll(tracker, 0, pend, {}, 1).empty(), "first queue sample with unavailable history");
    check(poll(tracker, 7, run, {}, -1).size() == 1, "pending to running notice");
    check(poll(tracker, 15, run, {}, -1).empty(), "no repeated running notice");
    check(poll(tracker, 18, {}, {}, -1).empty() && tracker.snapshot.awaiting.size() == 1,
          "missing job awaits even without an accounting poll");
    check(poll(tracker, 20, pend, {}, -1).empty() && tracker.snapshot.awaiting.empty(),
          "requeued job no longer awaiting accounting");
    check(poll(tracker, 30, run, {}, -1).empty(), "pending to running does not double notify after requeue");
    const auto completed = finished("220", "COMPLETED", 45);
    check(poll(tracker, 90, {}, completed + finished("222", "COMPLETED", -5)).size() == 1,
          "after pause or reconnect, first usable accounting identifies observed job and primes old history");
    check(poll(tracker, 100, {}, completed).empty(), "no repeated completion after recovery");
    check(poll(tracker, 120, {}, finished("230", "TIMEOUT", 113)).size() == 1,
          "short-lived job after baseline can complete between queue samples");

    poll(tracker, 125, queue("240", "COMPLETED"), {});
    check(tracker.snapshot.active.empty(), "terminal state in squeue is excluded from active list");

    poll(tracker, 130, queue("241", "RUNNING"), {});
    poll(tracker, 140, {}, {}, -1);
    check(tracker.snapshot.awaiting.size() == 1, "missing job enters awaiting before sacct confirms");
    poll(tracker, 145, {}, finished("241", "COMPLETED", 125));
    check(tracker.snapshot.awaiting.empty() &&
              std::any_of(tracker.snapshot.recent.begin(), tracker.snapshot.recent.end(),
                          [](const Job& j) { return j.id == L"241"; }),
          "lagging cluster timestamp still clears awaiting when sacct confirms completion");

    poll(tracker, 150, queue("242", "COMPLETING"), finished("242", "COMPLETED", 149));
    check(tracker.snapshot.active.empty() &&
              std::any_of(tracker.snapshot.recent.begin(), tracker.snapshot.recent.end(),
                          [](const Job& j) { return j.id == L"242"; }),
          "COMPLETING job in squeue with COMPLETED sacct moves cleanly to recent without active duplicate");

    const size_t beforeArrayDup = tracker.snapshot.recent.size();
    poll(tracker, 155, queue("243_1", "RUNNING", "501"), finished("501", "COMPLETED", 154));
    check(tracker.snapshot.active.size() == 1 && tracker.snapshot.recent.size() == beforeArrayDup,
          "running array task matched by rawId in sacct is not duplicated in recent");

    {
        JobTracker t2;
        poll(t2, 200, queue("244", "RUNNING"), {});
        poll(t2, 210, {}, {}, -1);
        check(t2.snapshot.awaiting.size() == 1 && t2.snapshot.awaiting[0].id == L"244",
              "job 244 enters awaiting after leaving queue");
        poll(t2, 225, {}, {}, 0);
        check(t2.snapshot.awaiting.empty() &&
                  std::any_of(t2.snapshot.recent.begin(), t2.snapshot.recent.end(),
                              [](const Job& j) { return j.id == L"244" && j.state == L"ENDED_UNCONFIRMED"; }),
              "unconfirmed awaiting job promotes to ENDED_UNCONFIRMED in recent after 15s when sacct succeeds");
        poll(t2, 270, {}, finished("244", "FAILED", 212));
        check(std::count_if(t2.snapshot.recent.begin(), t2.snapshot.recent.end(),
                            [](const Job& j) { return j.id == L"244"; }) == 1 &&
                  std::any_of(t2.snapshot.recent.begin(), t2.snapshot.recent.end(),
                              [](const Job& j) { return j.id == L"244" && j.state == L"FAILED"; }),
              "late sacct confirmation upgrades ENDED_UNCONFIRMED in place without duplicate");

        JobTracker t3;
        poll(t3, 300, queue("245", "RUNNING"), {});
        poll(t3, 305, {}, {}, 1);
        check(t3.snapshot.awaiting.size() == 1 && t3.snapshot.recent.empty(),
              "failed sacct keeps departing job awaiting for 15s grace window");
        poll(t3, 320, {}, {}, 1);
        check(t3.snapshot.awaiting.empty() &&
                  std::any_of(t3.snapshot.recent.begin(), t3.snapshot.recent.end(),
                              [](const Job& j) { return j.id == L"245" && j.state == L"ENDED_UNCONFIRMED"; }),
              "failed sacct promotes missing job to ENDED_UNCONFIRMED after 15s");
    }
}

void testDismissal(const std::wstring& path) {
    Config settings;
    const auto key = completionKey(server.id, L"123_4", accountingStamp(base + 20));
    const auto oldKey = completionKey(server.id, L"123_6", accountingStamp(base - historyWindow));
    settings.dismissed = {key, oldKey};
    settings.servers.push_back(server);
    settings.servers.back().name = L"集群 Café";
    settings.servers.back().keyPath = L"C:\\Users\\test\\private key";
    settings.interval = 86400;
    settings.refreshOnView = true;
    settings.refreshWindowEnabled = true;
    settings.refreshStartHour = 9;
    settings.refreshEndHour = 22;
    settings.flyoutPinned = true;
    settings.flyoutWidth = 540;
    settings.flyoutHeight = 680;
    settings.flyoutCardScale = 130;
    const std::wstring secondServerId = L"11234567-89ab-cdef-0123-456789abcdef";
    settings.flyoutServers = {server.id, secondServerId};
    check(saveConfig(path, settings), "settings write");
    const auto loaded = loadConfig(path);
    check(loaded.dismissed.size() == 1 && loaded.dismissed.contains(key), "dismissal survives reload, old key pruned");
    check(loaded.servers.size() == 1 && loaded.servers[0].name == settings.servers[0].name &&
          loaded.servers[0].keyPath == settings.servers[0].keyPath && loaded.interval == 86400 &&
          loaded.refreshOnView && loaded.refreshWindowEnabled && loaded.refreshStartHour == 9 &&
          loaded.refreshEndHour == 22 && loaded.flyoutPinned && loaded.flyoutWidth == 540 &&
          loaded.flyoutHeight == 680 && loaded.flyoutCardScale == 130 && loaded.flyoutServers.size() == 2 &&
          loaded.flyoutServers.contains(server.id) && loaded.flyoutServers.contains(secondServerId),
          "Unicode names, interval 86400, refresh window, flyout dimensions, pinned state, card scale, and flyoutServers survive reload");

    const auto localHourTime = [](int hour) -> std::time_t {
        std::tm t{};
        t.tm_year = 2026 - 1900;
        t.tm_mon = 11;
        t.tm_mday = 10;
        t.tm_hour = hour;
        t.tm_isdst = -1;
        return std::mktime(&t);
    };
    Config winCfg;
    winCfg.refreshWindowEnabled = false;
    winCfg.refreshStartHour = 9;
    winCfg.refreshEndHour = 18;
    check(withinRefreshWindow(winCfg, localHourTime(3)), "disabled refresh window allows any hour");
    winCfg.refreshWindowEnabled = true;
    check(withinRefreshWindow(winCfg, localHourTime(9)) && withinRefreshWindow(winCfg, localHourTime(17)) &&
              !withinRefreshWindow(winCfg, localHourTime(8)) && !withinRefreshWindow(winCfg, localHourTime(18)),
          "daytime refresh window includes [start, end)");
    winCfg.refreshStartHour = 22;
    winCfg.refreshEndHour = 8;
    check(withinRefreshWindow(winCfg, localHourTime(22)) && withinRefreshWindow(winCfg, localHourTime(3)) &&
              !withinRefreshWindow(winCfg, localHourTime(8)) && !withinRefreshWindow(winCfg, localHourTime(15)),
          "overnight refresh window wraps cleanly past midnight");
    winCfg.refreshStartHour = 0;
    winCfg.refreshEndHour = 24;
    check(withinRefreshWindow(winCfg, localHourTime(0)) && withinRefreshWindow(winCfg, localHourTime(23)),
          "full-day 00:00-24:00 refresh window includes all hours");
    check(!loaded.dismissed.contains(completionKey(L"11234567-89ab-cdef-0123-456789abcdef", L"123_4",
                                                  accountingStamp(base + 20))), "dismissals are server-specific");
    JobTracker tracker;
    poll(tracker, 0, queue("123_4", "RUNNING"));
    const auto notices = poll(tracker, 30, {}, finished("123_4", "COMPLETED", 20));
    check(notices.size() == 1 && loaded.dismissed.contains(notices[0].completion),
          "replayed completion can be filtered using the persisted key");
    settings.servers[0].name += L"\nport=1";
    check(!saveConfig(path, settings) && loadConfig(path).interval == 86400, "malformed values cannot replace INI");
    check(accountingTime(L"2025-02-29T00:00:00") == 0 && accountingTime(L"2024-02-29T00:00:00") > 0,
          "validate end date before using a completion key");
}

void testServerSelection(const std::wstring& path) {
    Config config;
    const Server second{L"11234567-89ab-cdef-0123-456789abcdef", L"Cluster B", L"cluster-b", L"user", L""};
    auto duplicate = second;
    duplicate.id = L"11234567-89AB-CDEF-0123-456789ABCDEF";
    duplicate.name = L"Duplicate";
    config.servers = {server, second, duplicate};
    config.selectedServer = duplicate.id;
    check(saveConfig(path, config), "selected server saved");
    const auto loaded = loadConfig(path);
    check(loaded.selectedServer == duplicate.id, "selected server persists through INI round trip");
    check(loaded.servers.size() == 2 && loaded.servers[1].name == second.name,
          "first case-insensitive credential ID wins");

    Snapshot a, b;
    a.sampled = b.sampled = base;
    a.partitionsSampled = base + 1;
    a.partitions = {{L"compute", L"up", 6, 24, 352, 1536}, {L"short", L"up", 2, 8, 84, 256},
                    {L"unavailable", L"down", 1, 4, 4, 16}};
    b.partitionsSampled = base + 2;
    b.partitions = {{L"standard", L"up", 4, 16, 128, 768}};
    std::vector<ServerNodes> nodes{summarizeServerNodes(server, &a), summarizeServerNodes(second, &b)};
    check(nodes[0].id == server.id && nodes[0].idleNodes == 8 && nodes[0].totalNodes == 32 &&
          nodes[0].idleCores == 436 && nodes[0].totalCores == 1792, "first server sums available partitions");
    check(nodes[1].idleNodes == 4 && nodes[1].totalNodes == 16 && nodes[1].online &&
          nodes[1].partitionsSampled == base + 2, "second server has independent totals and timestamp");
    check(selectedServerIndex(nodes, loaded.selectedServer) == 1, "selection matches ID case-insensitively");
    check(selectedServerIndex(nodes, {}) == 0 && selectedServerIndex(nodes, L"missing") == 0,
          "missing selection falls back to the first enabled server");
    nodes.pop_back();
    check(selectedServerIndex(nodes, loaded.selectedServer) == 0 && loaded.selectedServer == duplicate.id,
          "disabled selection falls back without changing saved ID");
    nodes.push_back(summarizeServerNodes(second, nullptr));
    check(selectedServerIndex(nodes, loaded.selectedServer) == 1 && !nodes[1].hasPartitions &&
          !nodes[1].online && !nodes[1].hasError, "re-enabled selection resumes and unsampled status is explicit");

    config.selectedServer += L"\r\ninterval=5";
    check(!saveConfig(path, config) && loadConfig(path).selectedServer == duplicate.id, "reject newline in selected ID");
    config.selectedServer = duplicate.id;
    config.selectedServer[4] = L'\0';
    check(!saveConfig(path, config), "reject embedded NUL in selected ID");
    check(WritePrivateProfileStringW(L"settings", L"selectedServer", L"0123456-789ab-cdef-0123-456789abcdef",
                                      path.c_str()) && loadConfig(path).selectedServer.empty(),
          "malformed GUID layout falls back");
    check(WritePrivateProfileStringW(L"settings", L"selectedServer", nullptr, path.c_str()) &&
          loadConfig(path).selectedServer.empty(), "legacy INI without selectedServer still loads");
}

void testPartitions() {
    JobTracker tracker;
    const auto good = line({"compute", "up", "16/8/8/32", "128/64/64/256", "5"});
    const auto invalid = line({"bad", "up", "x/8/8/32", "128/64/64/256"}) +
                         line({"negative", "up", "16/-8/8/32", "128/64/64/256"}) +
                         line({"extra", "up", "16/8/8/32", "128/64/64/256/1"}) +
                         line({"overflow", "up", "16/2147483648/8/32", "128/64/64/256"}) +
                         line({"bad-total", "up", "16/8/8/56", "128/64/64/256"});
    poll(tracker, 0, {}, {}, -1, 1, "@@SM I 0\n" + good + invalid);
    const auto& snapshot = tracker.snapshot;
    check(snapshot.sampled == 0 && snapshot.partitionsSampled == base && snapshot.partitions.size() == 1 &&
          snapshot.partitions[0].idleNodes == 8 && snapshot.partitions[0].mixedNodes == 5 && !snapshot.partitionsStale &&
          snapshot.partitionsError.find(L"5") != std::wstring::npos && !snapshot.warning.empty(),
          "sinfo succeeds independently, skips all invalid rows, and reports warning");
    poll(tracker, 15, {}, {}, -1, 0, "@@SM I 1\ncontroller unavailable\n");
    auto nodes = summarizeServerNodes(server, &snapshot);
    check(snapshot.sampled == base + 15 && nodes.partitionsSampled == base && nodes.partitionsStale &&
          nodes.online && nodes.hasError && nodes.idleNodes == 8 && nodes.mixedNodes == 5,
          "sinfo failure preserves older totals and time");
    poll(tracker, 20, {}, {}, -1);
    check(snapshot.partitionsStale && snapshot.partitionsError.find(L"controller unavailable") != std::wstring::npos,
          "queue-only poll preserves partition failure");
    poll(tracker, 25, {}, {}, -1, 0, "@@SM I 0\n" + invalid);
    check(snapshot.partitionsStale && snapshot.partitionsSampled == base && snapshot.partitions.size() == 1,
          "all-invalid result cannot replace the last usable sample");
    poll(tracker, 28, {}, {}, -1, 0, {}, true);
    check(snapshot.partitionsStale && !snapshot.partitionsError.empty(), "missing requested section is a failure");
    poll(tracker, 30, {}, {}, -1, 1, "@@SM I 0\n" + good);
    nodes = summarizeServerNodes(server, &snapshot);
    check(!nodes.online && nodes.error.empty() && !nodes.partitionsStale && nodes.partitionsSampled == base + 30,
          "fresh partition sample stays usable on queue failure");
    poll(tracker, 35, {}, {}, -1, 0, "@@SM I 0\n");
    nodes = summarizeServerNodes(server, &snapshot);
    check(nodes.partitionsSampled == base + 35 && !nodes.hasError && !nodes.hasPartitions,
          "successful empty sinfo sample clears old data");
}

void testArrayIdentity() {
    JobTracker tracker;
    const auto pending = queue("123_1", "PENDING", "456") + queue("123_2", "PENDING", "457") +
                         queue("123_[3-9:2]", "PENDING", "123");
    check(poll(tracker, 0, pending).empty() && tracker.snapshot.active.size() == 3,
          "array range is only a pending display row");
    const auto running = queue("123_1", "RUNNING", "456") + queue("123_2", "RUNNING", "457");
    const std::string stats = "@@SM S 0\n456.batch|1|00:30:00|100M|120M\n"
                              "457.0|1|01:00:00|8788987904|240M\n456.extern|1|02:00:00|9G|9G\n"
                              "123.batch|1|03:00:00|8G|8G\n";
    const auto began = poll(tracker, 10, running, {}, -1, 0, stats);
    const auto& active = tracker.snapshot.active;
    check(began.size() == 2 && tracker.snapshot.awaiting.empty(),
          "array tasks start independently and grouped pending disappearance does not await accounting");
    check(active.size() == 2 && active[0].usedCores == 0.5 && active[1].usedCores == 1.0 &&
              active[0].usedMiB == 120.0 && active[1].usedMiB &&
              std::abs(*active[1].usedMiB - 8381.832) < 0.05 &&
              active[1].usedMemory() == L"8.2 GiB",
          "sstat uses raw job ID, converts bare byte RSS values, and skips extern and array parent");
    const auto exited = poll(tracker, 30, queue("123_2", "RUNNING", "457"),
                             finished("123_1", "COMPLETED", 20) + finished("123_[3-9]", "COMPLETED", 21));
    check(exited.size() == 1 && tracker.snapshot.recent.size() == 1 &&
          exited[0].completion == completionKey(server.id, L"123_1", accountingStamp(base + 20)) &&
          tracker.snapshot.active.size() == 1 && tracker.snapshot.active[0].id == L"123_2",
          "sacct resolves only the matching task using a stable completion key");
}

void testFlyoutBounds() {
    const RECT screen{-1920, -300, 0, 780};
    const RECT topWork{-1920, -252, 0, 780}, topIcon{-100, -290, -72, -262};
    const RECT leftWork{-1872, -300, 0, 780}, leftIcon{-1915, 670, -1887, 698};
    const RECT rightWork{-1920, -300, -48, 780}, rightIcon{-44, 665, -16, 693};
    const RECT bottomWork{-1920, -300, 0, 732}, bottomIcon{-106, 738, -78, 766};
    const auto top = flyoutBounds(topWork, screen, topIcon, true, 620, 144);
    const auto left = flyoutBounds(leftWork, screen, leftIcon, true, 620, 144);
    const auto right = flyoutBounds(rightWork, screen, rightIcon, true, 620, 144);
    const auto bottom = flyoutBounds(bottomWork, screen, bottomIcon, true, 620, 144);
    check(top.top >= topWork.top + 15 && top.bottom <= topWork.bottom, "top taskbar opens down");
    check(left.left == leftWork.left + 15 && left.bottom <= leftWork.bottom, "left taskbar opens right");
    check(right.right == rightWork.right - 15 && right.left >= rightWork.left, "right taskbar opens left");
    check(bottom.bottom == bottomWork.bottom - 15 && bottom.top >= bottomWork.top, "bottom taskbar opens up");
    check(top.right - top.left == 660 && left.bottom - left.top == 930, "secondary display at 150% DPI");
    const RECT tiny{-100, -80, 0, 0};
    const auto fallback = flyoutBounds(tiny, tiny, {0, 0, 0, 0}, false, 620, 192);
    check(fallback.left >= tiny.left && fallback.top >= tiny.top && fallback.right <= tiny.right &&
          fallback.bottom <= tiny.bottom, "cursor-less fallback stays within a small work area");
    for (const int dpi : {96, 120, 144, 168, 192}) {
        const int width = MulDiv(400, 96, dpi);
        const auto header = flyoutHeaderLayout(width, true);
        const auto px = [dpi](int value) { return MulDiv(value, dpi, 96); };
        check(px(header.margin) >= 0 &&
              px(header.margin + header.statusWidth) < px(header.titleLeft) &&
              px(header.titleLeft + 3 * header.titleButton + 2 * header.titleGap) <= 400 &&
              px(header.cardLeft) < px(header.selectorLeft) &&
              px(header.selectorLeft + 2 * header.arrowWidth) < px(header.selectorRight) &&
              px(header.selectorRight) < px(header.cardRight - 12 - header.openWidth) &&
              px(header.cardRight) <= 400,
              "narrow header controls remain within bounds and separate at each DPI");
    }
    check(flyoutHeaderLayout(230, false).arrowWidth == 0, "single enabled server has no arrow controls");
}

void testVaspProtocol() {
    Job job;
    job.id = L"123_4";
    job.rawId = L"999";
    check(vaspScript(job).starts_with("(\nid='123_4'\nraw='999'\n"), "VASP lookup preserves array and numeric IDs");
    job.id = L"123;echo bad";
    check(vaspScript(job).empty(), "VASP lookup rejects non-Slurm IDs");

    const auto ionic = parseVasp("login banner\n@@SM VASP 1\r\nW\t/a path with spaces\r\nK\tionic\r\n"
                                "T\t-2D-2\r\nE\t1\t-1.25e+02\r\nE\t2\t-1.30e+02\r\n"
                                "F\t2\t0\r\nF\t3\t2.5e-03\r\nE\t4\tNaN\r\n", false);
    check(ionic.kind == VaspKind::Ionic && ionic.workDir == L"/a path with spaces" && ionic.threshold == 0.02,
          "ionic response identifies WorkDir and negative EDIFFG");
    check(ionic.points.size() == 3 && ionic.points[0].energy == -125 && !ionic.points[0].force &&
          ionic.points[1].force == 0 && !ionic.points[2].energy, "ionic values merge by step and preserve gaps");
    const auto filtered = vaspSteps(ionic.points, 2, false);
    check(filtered.size() == 2 && filtered.front().index == 2 && vaspSteps(ionic.points, 5, false).empty(),
          "begin is inclusive and above the final step gives an empty view");
    std::vector<VaspPoint> longRun(18);
    for (int i = 0; i < 18; ++i) longRun[i].index = i + 1;
    check(vaspSteps(longRun, 1, true).size() == 5 && vaspSteps(longRun, 1, true).front().index == 14 &&
          vaspSteps(longRun, 17, true).size() == 2, "recent view intersects the begin filter");

    const auto neb = parseVasp("@@SM VASP 1\nW\t/neb\nK\tnebef\nI\t00\t0.011\t-31.2\t0\n"
                               "I\t01\t0.16\t-30.7\t+.5\n", false);
    check(neb.kind == VaspKind::NebTool && neb.points.size() == 2 && neb.points[0].index == 0 &&
          neb.points[1].force == 0.16 && neb.points[1].energy == -30.7 && neb.points[1].relative == 0.5,
          "nebef rows preserve all four columns");
    const auto seq = parseVasp("@@SM VASP 1\nW\t/batch root\nD\t/batch root/sub task\n"
                               "P\t2\t5\tsub task\nK\tionic\nE\t1\t-10.5\n", false);
    check(seq.workDir == L"/batch root" && seq.activeDir == L"/batch root/sub task" &&
          seq.taskCurrent == 2 && seq.taskTotal == 5 && seq.taskName == L"sub task" &&
          seq.points.size() == 1 && seq.points[0].energy == -10.5,
          "D and P records preserve spaces in activeDir and taskName");
    check(parseVasp("@@SM VASP 1\nW\t/w\nP\t6\t5\tbad\nK\tother\n", false).taskTotal == 0,
          "out-of-range task progress is ignored");
    check(parseVasp("@@SM VASP 1\nW\t/w\nP\t1\t3\t01_opt\nK\tpending-task\n", false).message.find(L"串行任务") !=
              std::wstring::npos,
          "pending-task reports clear sequential message");
    const auto missing = "@@SM VASP 1\nK\tmissing\n";
    check(parseVasp(missing, true).message.find(L"排队") != std::wstring::npos &&
          parseVasp(missing, false).message.find(L"历史") != std::wstring::npos,
          "missing WorkDir distinguishes queue and accounting");
}

void testSequentialProgress() {
    JobTracker tracker;
    const auto q = queue("123_1", "RUNNING", "456") + queue("123_2", "RUNNING", "457") +
                   queue("123_3", "RUNNING", "458") + queue("123_[4-5]", "PENDING", "123");
    const auto p = std::string("@@SM P 0\n") +
                   line({"123_1", "456", "2", "5", "task_b"}) +
                   line({"", "457", "1", "3", "task_a"}) +
                   line({"123_3", "458", "6", "5", "bad"}) +
                   line({"123", "123", "1", "2", "ignored_group"});
    poll(tracker, 0, q, {}, -1, 0, p);
    const auto& active = tracker.snapshot.active;
    check(active.size() == 4, "progress keeps all queue rows");
    check(active[0].multiTask() && active[0].taskProgress() == L"2/5" && active[0].taskName == L"task_b",
          "matches sequential progress by job ID");
    check(active[1].multiTask() && active[1].taskProgress() == L"1/3" && active[1].taskName == L"task_a",
          "matches sequential progress by raw numeric ID");
    check(!active[2].multiTask() && active[2].taskProgress() == L"—",
          "rejects invalid progress where current > total");
    check(!active[3].multiTask() && active[3].taskProgress() == L"—",
          "never attaches progress to grouped pending array row");

    poll(tracker, 10, queue("123_2", "RUNNING", "457"), {}, 0);
    check(tracker.snapshot.awaiting.size() == 2 &&
          tracker.snapshot.awaiting[0].taskProgress() == L"2/5" &&
          tracker.snapshot.awaiting[0].taskName == L"task_b",
          "awaiting accounting preserves sequential progress");

    const auto recent = finished("400", "COMPLETED", 18);
    const auto rp = std::string("@@SM P 0\n") + line({"400", "", "3", "4", "03_neb"});
    poll(tracker, 20, {}, recent, 0, 0, rp);
    check(tracker.snapshot.recent.size() == 1 &&
          tracker.snapshot.recent[0].taskProgress() == L"3/4" &&
          tracker.snapshot.recent[0].taskName == L"03_neb",
          "recent finished job displays sequential progress");

    const auto q2 = queue("901", "RUNNING", "901") + queue("902", "RUNNING", "902");
    const auto p2 = std::string("@@SM P 0\n") + line({"901", "901", "2", "4", "02_opt"});
    poll(tracker, 40, q2, {}, -1, 0, p2);
    check(tracker.snapshot.active.size() == 2 &&
          tracker.snapshot.active[0].taskProgress() == L"2/4" &&
          tracker.snapshot.active[0].taskName == L"02_opt",
          "initial progress attaches to active job");

    poll(tracker, 50, q2, {}, -1, 0, {});
    check(tracker.snapshot.active.size() == 2 &&
          tracker.snapshot.active[0].taskProgress() == L"2/4" &&
          tracker.snapshot.active[0].taskName == L"02_opt",
          "active job preserves task progress when @@SM P is throttled");

    const auto p3 = std::string("@@SM P 0\n") + line({"901", "901", "3", "4", "03_freq", "1"});
    poll(tracker, 75, q2, {}, -1, 0, p3);
    check(tracker.snapshot.active.size() == 2 &&
          tracker.snapshot.active[0].taskProgress() == L"3/4" &&
          tracker.snapshot.active[0].taskName == L"03_freq" &&
          tracker.snapshot.active[0].taskFailed == 1,
          "subsequent @@SM P updates cached task progress and taskFailed");
}

void testVaspFiles(const std::filesystem::path& settings, const wchar_t* shell) {
    namespace fs = std::filesystem;
    const auto root = fs::absolute(settings).wstring() + L"-vasp-fixtures";
    const auto work = fs::path(root) / L"work $(touch slurm-write-check) '$data";
    std::vector<fs::path> created;
    const auto directory = [&](const fs::path& path) {
        check(fs::create_directory(path), "create unused fixture directory");
        created.push_back(path);
    };
    const auto put = [&](const fs::path& path, std::string_view text) {
        if (!fs::exists(path)) created.push_back(path);
        check(static_cast<bool>(std::ofstream(path, std::ios::binary) << text), "write local fixture file");
    };
    directory(root);
    directory(work);
    directory(fs::path(root) / L"home");
    directory(fs::path(root) / L"home/bin");
    const auto input = fs::path(root) / L"input.sh";
    const auto output = fs::path(root) / L"output.txt";
    const auto tool = fs::path(root) / L"home/bin/nebef.pl";
    Job job;
    job.id = L"123_4";
    job.rawId = L"999";
    const auto run = [&](std::string_view mode, std::string_view cmdRel = {}, std::string_view outRel = {}) {
        auto script = "mode='" + std::string(mode) + "'\ncmd_rel='" + std::string(cmdRel) +
                      "'\nout_rel='" + std::string(outRel) + "'\n";
        script += R"sh(PATH=/usr/bin:/bin
export PATH HOME="$(pwd)/home"
for dir in ./work*; do work="$(pwd)/$dir"; done
scontrol() {
    [ "$*" = "show job 999" ] || return 1
    case "$mode" in
        history|missing) return 1 ;;
        removed) printf '   WorkDir=%s/absent\n' "$work" ;;
        *)
            printf 'JobId=999 JobName=test\n   JobState=RUNNING\n   WorkDir=%s\n   StdErr=%s/slurm.out\n' "$work" "$work"
            [ -n "$cmd_rel" ] && printf '   Command=%s/%s\n' "$work" "$cmd_rel"
            [ -n "$out_rel" ] && printf '   StdOut=%s/%s\n' "$work" "$out_rel"
            ;;
    esac
}
sacct() {
    [ "$*" = "-j 123_4 -X -n -P -o WorkDir%1024" ] && [ "$mode" = history ] || return 1
    printf '\n%s\n/incorrect/second/row\n' "$work"
}
)sh";
        put(input, script + vaspScript(job));
        put(output, "");
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run production VASP shell script with local Slurm fixtures");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        const auto finished = WaitForSingleObject(child.get(), 30000);
        if (finished != WAIT_OBJECT_0) TerminateProcess(child.get(), 1);
        DWORD status = 1;
        check(finished == WAIT_OBJECT_0 && GetExitCodeProcess(child.get(), &status) && status == 0,
              "collector shell completed successfully");
        std::ifstream stream(output, std::ios::binary);
        return parseVasp(std::string(std::istreambuf_iterator<char>(stream), {}), job.pending());
    };
    const auto other = run("history");
    check(other.kind == VaspKind::Other && other.message.find(L"未检测到") != std::wstring::npos &&
          other.workDir.find(L"'$data") != std::wstring::npos, "accounting WorkDir is quoted and non-VASP is reported");
    check(run("removed").message.find(L"不存在") != std::wstring::npos, "missing work directory is reported");

    put(work / "OSZICAR", " DAV:  2  -1.30e+02 2.0e+00\n 1 F= -1.2E02 E0=  -1.25E+02  d E =-1\n"
                          " 2 F= -1.3E02 E0 = -1.30d+02 d E=-5\n");
    put(work / "INCAR", "ENCUT=400; ediffg=-2D-2 ! setting\nIMAGES=0 # ordinary calculation\n");
    const auto firstTable = " POSITION                                       TOTAL-FORCE (eV/Angst)\n"
                            " ---------------------------------------------------------------\n"
                            " 0 0 0  9 3 4\n"
                            " 1 0 0  2 0 0\n"
                            " total drift: 0 0 0\n";
    const auto secondTable = " POSITION TOTAL-FORCE (eV/Angst)\n"
                             " 0 0 0  7 0 0\n"
                             " 1 0 0  1.0D-1 0 0\n"
                             " total drift: 0 0 0\n";
    put(work / "OUTCAR", std::string(firstTable) + secondTable + " POSITION TOTAL-FORCE\n 0 0 0 7 8 9\n");
    const std::string structure = "fixture\n1\n1 0 0\n0 1 0\n0 0 1\nSi\n2\n";
    put(work / "CONTCAR", structure + "Selective dynamics\nDirect\n0 0 0 F T T\n0.5 0 0 T T T\n");
    const auto masked = run("queue");
    check(masked.kind == VaspKind::Ionic && masked.points.size() == 2 && masked.threshold == 0.02 &&
          masked.points[0].energy == -125 && masked.points[1].energy == -130,
          "OSZICAR E0 and EDIFFG parse with spacing and scientific notation");
    check(masked.points[0].force == 5 && masked.points[1].force == 0.1,
          "CONTCAR mask zeros fixed components and ignores a partial trailing force block");
    const auto filtered = vaspSteps(masked.points, 2, true);
    check(filtered.size() == 1 && filtered[0].index == 2 && filtered[0].energy == -130,
          "begin filter applies to the streamed ionic data");
    put(work / "CONTCAR", structure + "Selective dynamics\r\nDirect\r\n0 0 0 T T T\r\n0.5 0 0 T T T\r\n");
    const auto allT = run("queue");
    check(allT.points.size() == 2 && allT.points[0].force && std::abs(*allT.points[0].force - std::sqrt(106.0)) < 1e-12 &&
          allT.points[1].force == 7, "all T flags retain all three force components");
    put(work / "CONTCAR", "");
    put(work / "POSCAR", "fixture\n1\n1 0 0\n0 1 0\n0 0 1\n2\nCartesian\n0 0 0\n0.5 0 0\n");
    const auto noSelective = run("queue");
    check(noSelective.points.size() == 2 && noSelective.points[0].force == allT.points[0].force &&
          noSelective.points[1].force == 7, "an empty CONTCAR falls back to a POSCAR without Selective dynamics");
    put(work / "POSCAR", "fixture\n1\n1 0 0\n0 1 0\n0 0 1\n2\nSelective dynamics\nCartesian\n"
                         "0 0 0 F F F\n0.5 0 0 F F F\n");
    const auto frozen = run("queue");
    check(frozen.points.size() == 2 && frozen.points[0].force == 0 && frozen.points[1].force == 0,
          "all-fixed VASP 4 POSCAR yields explicit zero force");

    directory(work / "00");
    directory(work / "01");
    directory(work / "03");
    put(work / "00/OUTCAR", std::string(firstTable) + " FORCES: max atom, RMS 0.05 0.023\n"
                           " energy without entropy= -10.01 energy(sigma->0) = -10.25\n");
    put(work / "01/POSCAR", "unused\n");
    put(work / "03/OUTCAR", std::string(secondTable) + " energy without entropy= -9.01 energy(sigma->0) = -9.75\n");
    const auto fallback = run("history");
    check(fallback.kind == VaspKind::NebOutcar && fallback.points.size() == 2 && fallback.points[0].index == 0 &&
          fallback.points[1].index == 3, "00/01 detection takes precedence and fallback preserves image directory IDs");
    check(fallback.points[0].force == 0.05 && fallback.points[0].energy == -10.25 && fallback.points[0].relative == 0 &&
          fallback.points[1].force == 7 && fallback.points[1].energy == -9.75 && fallback.points[1].relative == 0.5,
          "NEB fallback uses the reported max force or the final force table and computes relative E0");
    put(tool, "use Cwd;\nmy $dir = cwd;\nmy @files = qx(ls -1 \"$dir\"/[0-9][0-9]/OUTCAR);\n"
              "if (@files == 2) { print \"0 0.025 -10.250000 0\\n1 0.15 -9.750000 0.50\\n\"; }\n");
    const auto preferred = run("queue");
    check(preferred.kind == VaspKind::NebTool && preferred.points.size() == 2 && preferred.points[1].index == 3 &&
          preferred.points[0].force == 0.025 && preferred.points[1].relative == 0.5,
          "nebef.pl is preferred from a common install path and retains actual image IDs");
    put(tool, "print \"running\\n0 0.025 -10.25 0\\n\";\n");
    check(run("queue").kind == VaspKind::NebOutcar, "incomplete nebef.pl output falls back to OUTCAR");
    put(work / "INCAR", "IMAGES=2\n");
    fs::remove(work / "01/POSCAR");
    const auto singleNeb = run("queue");
    check(singleNeb.kind == VaspKind::NebOutcar && singleNeb.taskTotal == 0,
          "positive IMAGES detects NEB without the directory pair and stays single-task");

    // Sequential multi-task fixtures in a fresh subdirectory tree inside work.
    const auto seqRoot = fs::path(root) / L"seq $(touch slurm-write-check) '$data";
    directory(seqRoot);
    const auto runSeq = [&](std::string_view mode, std::string_view cmdRel = {}, std::string_view outRel = {}) {
        auto script = "mode='" + std::string(mode) + "'\ncmd_rel='" + std::string(cmdRel) +
                      "'\nout_rel='" + std::string(outRel) + "'\n";
        script += R"sh(PATH=/usr/bin:/bin
export PATH HOME="$(pwd)/home"
for dir in ./seq*; do work="$(pwd)/$dir"; done
scontrol() {
    [ "$*" = "show job 999" ] || return 1
    case "$mode" in
        history|missing) return 1 ;;
        *)
            printf 'JobId=999 JobName=seq\n   JobState=RUNNING\n   WorkDir=%s\n' "$work"
            [ -n "$cmd_rel" ] && printf '   Command=%s/%s\n' "$work" "$cmd_rel"
            [ -n "$out_rel" ] && printf '   StdOut=%s/%s\n' "$work" "$out_rel"
            ;;
    esac
}
sacct() {
    [ "$*" = "-j 123_4 -X -n -P -o WorkDir%1024" ] && [ "$mode" = history ] || return 1
    printf '%s\n' "$work"
}
)sh";
        put(input, script + vaspScript(job));
        put(output, "");
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run sequential VASP shell fixture");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        const auto finished = WaitForSingleObject(child.get(), 30000);
        if (finished != WAIT_OBJECT_0) TerminateProcess(child.get(), 1);
        DWORD status = 1;
        check(finished == WAIT_OBJECT_0 && GetExitCodeProcess(child.get(), &status) && status == 0,
              "sequential collector shell completed");
        std::ifstream stream(output, std::ios::binary);
        return parseVasp(std::string(std::istreambuf_iterator<char>(stream), {}), job.pending());
    };

    // A. Handwritten for-loop sequential script: task1 done, task2 active, task3 NEB only pre-copied 00/OUTCAR.
    const auto t1 = seqRoot / L"01_opt";
    const auto t2 = seqRoot / L"02_freq $(check)";
    const auto t3 = seqRoot / L"03_neb";
    directory(t1);
    directory(t2);
    directory(t3);
    directory(t3 / L"00");
    directory(t3 / L"01");
    directory(t3 / L"02");
    put(t1 / "POSCAR", "p\n");
    put(t1 / "OSZICAR", " 1 F= -10 E0= -10.0\n");
    put(t1 / "OUTCAR", firstTable);
    put(t2 / "POSCAR", "p\n");
    put(t2 / "OSZICAR", " 1 F= -20 E0= -20.5\n 2 F= -21 E0= -21.25\n");
    put(t2 / "OUTCAR", std::string(firstTable) + secondTable);
    put(t3 / "INCAR", "IMAGES=1\n");
    put(t3 / "00/POSCAR", "p\n");
    put(t3 / "00/OUTCAR", std::string(firstTable) + " energy(sigma->0) = -10.0\n");
    put(t3 / "01/POSCAR", "p\n");
    put(t3 / "02/POSCAR", "p\n");
    put(seqRoot / "batch.sh",
        "#!/bin/bash\n"
        "TASKS=(\"01_opt\" \"02_freq $(check)\" \"03_neb\")\n"
        "for d in \"${TASKS[@]}\"; do\n"
        "  (cd \"$d\" && mpirun -np 28 vasp_std)\n"
        "done\n");
    const auto step2 = runSeq("queue", "batch.sh");
    check(step2.taskCurrent == 2 && step2.taskTotal == 3 && step2.taskName == L"02_freq $(check)" &&
          step2.kind == VaspKind::Ionic && step2.points.size() == 2 && step2.points[1].energy == -21.25,
          "ignores pre-copied NEB 00/OUTCAR and selects active Ionic task 2/3");

    // Once task3/01/OUTCAR exists, it switches to 3/3 NEB.
    put(t3 / "01/OUTCAR", std::string(secondTable) + " FORCES: max atom, RMS 0.12 0.05\n"
                          " energy(sigma->0) = -9.5\n");
    put(t3 / "02/OUTCAR", std::string(firstTable) + " energy(sigma->0) = -9.8\n");
    const auto step3 = runSeq("queue", "batch.sh");
    check(step3.taskCurrent == 3 && step3.taskTotal == 3 && step3.taskName == L"03_neb" &&
          step3.kind == VaspKind::NebOutcar && step3.points.size() == 3 && step3.points[1].force == 0.12,
          "switches to 3/3 NEB once 01/OUTCAR exists");

    // D. Finished job fallback without script (sacct only) discovers 3 subdirs and opens latest active.
    const auto histSeq = runSeq("history");
    check(histSeq.taskCurrent == 3 && histSeq.taskTotal == 3 && histSeq.kind == VaspKind::NebOutcar,
          "history fallback discovers sequential tasks without script");

    // B. vasp-batch launcher with SKIP_DIRS and %j.out log matching.
    directory(seqRoot / "input");
    put(seqRoot / "input/POSCAR", "ignored\n");
    directory(seqRoot / "CONTCARs");
    put(seqRoot / "CONTCARs/POSCAR", "ignored\n");
    directory(seqRoot / "tmp_old");
    put(seqRoot / "tmp_old/POSCAR", "ignored\n");
    put(seqRoot / "sub_vasp.sh",
        "#!/bin/bash\nexport SKIP_DIRS=${SKIP_DIRS-'input,contcars,dist,tmp*,temp,temp_*,*.tmp'}\n"
        "exec vasp-batch run \"$@\"\n");
    put(seqRoot / "slurm-999.out",
        "SKIP 01_opt (already converged)\n"
        "RUN 02_freq $(check) with 28 MPI ranks\n");
    const auto vb = runSeq("queue", "sub_vasp.sh", "slurm-%j.out");
    check(vb.taskCurrent == 2 && vb.taskTotal == 3 && vb.taskName == L"02_freq $(check)" &&
          vb.kind == VaspKind::Ionic && vb.points.size() == 2,
          "vasp-batch respects SKIP_DIRS and resolves exact RUN task from log");

    // C. Same-directory multi-stage VASP script + StdOut banner counting.
    const auto sameRoot = fs::path(root) / L"same";
    directory(sameRoot);
    put(sameRoot / "POSCAR", "p\n");
    put(sameRoot / "OSZICAR", " 1 F= -50 E0= -50.25\n");
    put(sameRoot / "OUTCAR", firstTable);
    put(sameRoot / "stages.sh",
        "#!/bin/bash\nfor i in {1..3}; do\n  cp INCAR.$i INCAR\n  mpirun -np 28 vasp_std\ndone\n");
    put(sameRoot / "slurm-999.out",
        " running on 28 total cores\n"
        " running on 28 total cores\n");
    put(input,
        "export PATH=/usr/bin:/bin\nsame=$(pwd)/same\n"
        "scontrol() { printf 'JobId=999\n   JobState=RUNNING\n   WorkDir=%s\n   Command=%s/stages.sh\n   StdOut=%s/slurm-999.out\n' \"$same\" \"$same\" \"$same\"; }\n" +
        vaspScript(job));
    put(output, "");
    {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run same-directory sequential fixture");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        check(WaitForSingleObject(child.get(), 30000) == WAIT_OBJECT_0, "same-dir shell completed");
        std::ifstream stream(output, std::ios::binary);
        const auto sameData = parseVasp(std::string(std::istreambuf_iterator<char>(stream), {}), false);
        check(sameData.taskCurrent == 2 && sameData.taskTotal == 3 && sameData.taskName.empty() &&
              sameData.kind == VaspKind::Ionic && sameData.points[0].energy == -50.25,
              "same-directory multi-stage script counts start banners");
    }

    // F. Subdirectories 00/ and 01/ with own INCARs (no parent INCAR) -> 2 sequential Ionic tasks, NOT NEB.
    const auto numRoot = fs::path(root) / L"num";
    directory(numRoot);
    directory(numRoot / "00");
    directory(numRoot / "01");
    put(numRoot / "00/INCAR", "ENCUT=400\n");
    put(numRoot / "00/OSZICAR", " 1 F= -11 E0= -11.0\n");
    put(numRoot / "01/INCAR", "ENCUT=500\n");
    put(numRoot / "01/OSZICAR", " 1 F= -12 E0= -12.5\n");
    put(input,
        "export PATH=/usr/bin:/bin\nnum=$(pwd)/num\n"
        "scontrol() { printf 'JobId=999\n   JobState=RUNNING\n   WorkDir=%s\n' \"$num\"; }\n" +
        vaspScript(job));
    put(output, "");
    {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run numeric subdirs sequential fixture");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        check(WaitForSingleObject(child.get(), 30000) == WAIT_OBJECT_0, "numeric subdirs shell completed");
        std::ifstream stream(output, std::ios::binary);
        const auto numData = parseVasp(std::string(std::istreambuf_iterator<char>(stream), {}), false);
        check(numData.taskCurrent == 2 && numData.taskTotal == 2 && numData.taskName == L"01" &&
              numData.kind == VaspKind::Ionic && numData.points[0].energy == -12.5,
              "00/ and 01/ with own INCARs are treated as sequential tasks, not NEB");
    }

    // G. VTST NEB job whose batch script has an unresolvable/non-calc `cd` stays on WorkDir.
    const auto vtstRoot = fs::path(root) / L"vtst_neb";
    directory(vtstRoot);
    directory(vtstRoot / "00");
    directory(vtstRoot / "01");
    directory(vtstRoot / "02");
    directory(vtstRoot / "existing_noncalc");
    put(vtstRoot / "INCAR", "IMAGES = 2\n");
    put(vtstRoot / "00/OUTCAR", std::string(firstTable) + " FORCES: max atom, RMS 0.05 0.023\n"
                                " energy without entropy= -10.01 energy(sigma->0) = -10.25\n");
    put(vtstRoot / "01/POSCAR", "unused\n");
    put(vtstRoot / "02/OUTCAR", std::string(secondTable) + " energy without entropy= -9.01 energy(sigma->0) = -9.75\n");
    put(vtstRoot / "vasp_vtst.sh",
        "#!/bin/sh\ncd \"$UNRESOLVED_TARGET/sub\" || true\ncd existing_noncalc\nmpirun -np 28 vasp_vtst\n");
    put(input,
        "export PATH=/usr/bin:/bin\nvtst=$(pwd)/vtst_neb\n"
        "scontrol() { printf 'JobId=999\n   JobState=RUNNING\n   WorkDir=%s   \n   Command=%s/vasp_vtst.sh  \n' \"$vtst\" \"$vtst\"; }\n" +
        vaspScript(job));
    put(output, "");
    {
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run VTST NEB fallback fixture");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        check(WaitForSingleObject(child.get(), 30000) == WAIT_OBJECT_0, "VTST NEB fallback shell completed");
        std::ifstream stream(output, std::ios::binary);
        const auto vtstData = parseVasp(std::string(std::istreambuf_iterator<char>(stream), {}), false);
        check(vtstData.kind == VaspKind::NebOutcar && vtstData.points.size() == 2 &&
              vtstData.activeDir.empty() && vtstData.message.empty(),
              "VTST NEB job keeps valid WorkDir despite unresolved cd and trailing whitespace");
    }

    check(!fs::exists(work / "temp.e") && !fs::exists(work / "temp.f") && !fs::exists(work / "force.conv") &&
          !fs::exists(work / "nebef.dat") && !fs::exists(work / "slurm-write-check") &&
          !fs::exists(seqRoot / "slurm-write-check") && !fs::exists(fs::path(root) / "slurm-write-check") &&
          !fs::exists(fs::path(root) / "check"),
          "all collectors leave work directory files untouched");
    fs::remove_all(seqRoot);
    fs::remove_all(sameRoot);
    fs::remove_all(numRoot);
    fs::remove_all(vtstRoot);
    for (auto it = created.rbegin(); it != created.rend(); ++it) fs::remove(*it);
}

void testPrivateKeyStaging(const std::filesystem::path& settings) {
    namespace fs = std::filesystem;
    const auto root = fs::path(fs::absolute(settings).wstring() + L"-key-fixtures");
    fs::create_directories(root);

    const auto ppkPath = root / L"legacy.ppk";
    check(static_cast<bool>(std::ofstream(ppkPath, std::ios::binary) << "PuTTY-User-Key-File-2: ssh-rsa\r\n"),
          "write PPK fixture");
    Server ppkServer = server;
    ppkServer.id = guid();
    ppkServer.keyPath = ppkPath.wstring();
    std::wstring ppkStaged;
    const auto ppkError = stagePrivateKey(ppkServer, ppkStaged);
    check(!ppkError.empty() && ppkError.find(L"PuTTYgen") != std::wstring::npos && ppkStaged.empty(),
          "PPK key reports conversion guidance");

    const auto rawKey = root / L"sample_test_key.txt";
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    const auto keygen = std::wstring(sysDir) + L"\\OpenSSH\\ssh-keygen.exe";
    check(GetFileAttributesW(keygen.c_str()) != INVALID_FILE_ATTRIBUTES, "OpenSSH ssh-keygen.exe exists");

    auto genCmd = quoteArgument(keygen) + L" -t rsa -b 2048 -m PEM -N \"\" -q -f " + quoteArgument(rawKey.wstring());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    check(CreateProcessW(keygen.c_str(), genCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                         nullptr, nullptr, &si, &pi),
          "spawn ssh-keygen to generate PEM RSA key");
    {
        Handle proc(pi.hProcess), th(pi.hThread);
        check(WaitForSingleObject(proc.get(), 15000) == WAIT_OBJECT_0, "ssh-keygen completed");
        DWORD code = 1;
        check(GetExitCodeProcess(proc.get(), &code) && code == 0, "ssh-keygen exited 0");
    }

    std::string pemText;
    {
        std::ifstream in(rawKey, std::ios::binary);
        pemText.assign(std::istreambuf_iterator<char>(in), {});
    }
    while (!pemText.empty() && (pemText.back() == '\n' || pemText.back() == '\r')) pemText.pop_back();
    const std::string withBom = "\xEF\xBB\xBF" + pemText;
    check(static_cast<bool>(std::ofstream(rawKey, std::ios::binary | std::ios::trunc) << withBom),
          "rewrite PEM fixture with UTF-8 BOM and no trailing newline");

    Server rsaServer = server;
    rsaServer.id = guid();
    rsaServer.keyPath = rawKey.wstring();
    std::wstring staged;
    const auto err = stagePrivateKey(rsaServer, staged);
    check(err.empty() && !staged.empty() && fs::exists(staged), "stagePrivateKey stages PEM RSA key cleanly");

    std::string stagedText;
    {
        std::ifstream in(staged.c_str(), std::ios::binary);
        stagedText.assign(std::istreambuf_iterator<char>(in), {});
    }
    check(stagedText.starts_with("-----BEGIN RSA PRIVATE KEY-----") && !stagedText.empty() &&
              stagedText.back() == '\n',
          "staged key strips BOM and guarantees trailing newline");

    auto pubCmd = quoteArgument(keygen) + L" -y -f " + quoteArgument(staged);
    PROCESS_INFORMATION pubPi{};
    STARTUPINFOW pubSi{};
    pubSi.cb = sizeof(pubSi);
    check(CreateProcessW(keygen.c_str(), pubCmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                         nullptr, nullptr, &pubSi, &pubPi),
          "run ssh-keygen -y on staged private key");
    {
        Handle proc(pubPi.hProcess), th(pubPi.hThread);
        check(WaitForSingleObject(proc.get(), 15000) == WAIT_OBJECT_0, "ssh-keygen -y completed");
        DWORD code = 1;
        check(GetExitCodeProcess(proc.get(), &code) && code == 0,
              "OpenSSH accepts staged private key permissions and format");
    }

    check(deleteSecret(rsaServer), "deleteSecret cleans up staged key");
    check(!fs::exists(staged), "staged key file is removed by deleteSecret");
    fs::remove_all(root);
}

void testFinishedPersistence(const std::filesystem::path& settings) {
    const auto finishedPath = std::filesystem::path(std::filesystem::absolute(settings).wstring() + L"-finished.dat");
    Job oldJob{};
    oldJob.id = L"1001";
    oldJob.name = L"Old Run";
    oldJob.partition = L"compute";
    oldJob.state = L"COMPLETED";
    oldJob.elapsed = L"04:12:00";
    oldJob.limit = L"08:00:00";
    oldJob.nodes = L"node02";
    oldJob.detail = L"退出码 0:0";
    oldJob.end = L"2026-12-01T10:00:00";
    oldJob.cores = 16;
    oldJob.memoryMiB = 32768.5;
    oldJob.taskCurrent = 3;
    oldJob.taskTotal = 5;
    oldJob.taskFailed = 1;
    oldJob.taskName = L"03_neb";
    Job newerJob{};
    newerJob.id = L"1002";
    newerJob.name = L"Fail Run";
    newerJob.partition = L"short";
    newerJob.state = L"FAILED";
    newerJob.elapsed = L"00:05:10";
    newerJob.limit = L"01:00:00";
    newerJob.nodes = L"node07";
    newerJob.detail = L"退出码 1:0";
    newerJob.end = L"2026-12-07T16:30:00";
    newerJob.cores = 8;
    newerJob.memoryMiB = 16384;
    newerJob.workDir = L"/home/user/vasp/Ru_100/";

    check(newerJob.shortWorkDir() == L"vasp/Ru_100", "shortWorkDir extracts last two segments");
    Job edgeDir{};
    edgeDir.workDir = L"/work";
    check(edgeDir.shortWorkDir() == L"work", "shortWorkDir handles single segment");
    edgeDir.workDir = L"(null)";
    check(edgeDir.shortWorkDir().empty(), "shortWorkDir ignores (null)");
    edgeDir.workDir = L"C:\\jobs\\test";
    check(edgeDir.shortWorkDir() == L"jobs/test", "shortWorkDir normalizes backslashes");

    std::unordered_map<std::wstring, std::vector<Job>> out;
    out[server.id] = {oldJob, newerJob, oldJob};
    check(saveFinishedJobs(finishedPath.wstring(), out), "saveFinishedJobs atomic write succeeds");

    const auto in = loadFinishedJobs(finishedPath.wstring());
    check(in.size() == 1 && in.at(server.id).size() == 2,
          "loadFinishedJobs restores deduplicated finished jobs beyond 2h window");
    const auto& first = in.at(server.id)[0];
    const auto& second = in.at(server.id)[1];
    check(first.id == L"1002" && first.workDir == L"/home/user/vasp/Ru_100/" &&
              first.shortWorkDir() == L"vasp/Ru_100" && second.id == L"1001" &&
              second.taskProgress() == L"3/5" && second.taskFailed == 1 && second.taskName == L"03_neb" &&
              std::abs(second.memoryMiB - 32768.5) < 0.01,
          "saved finished jobs preserve newest-first ordering, memory, workDir, taskFailed, and sequential progress");

    out[server.id].clear();
    check(saveFinishedJobs(finishedPath.wstring(), out) && loadFinishedJobs(finishedPath.wstring()).empty(),
          "clearing persisted finished jobs persists empty state");
    DeleteFileW(finishedPath.c_str());

    Job midJob = oldJob;
    midJob.id = L"1003";
    midJob.end = L"2026-12-05T12:00:00";
    Job latestJob = oldJob;
    latestJob.id = L"1004";
    latestJob.end = L"2026-12-08T09:00:00";
    std::unordered_map<std::wstring, std::vector<Job>> capped;
    capped[L"srv-a"] = {oldJob, latestJob, oldJob};
    capped[L"srv-b"] = {midJob, newerJob};
    capped[L"srv-empty"] = {};
    trimFinishedJobs(capped, 3);
    size_t totalTrimmed = 0;
    for (const auto& [sid, list] : capped) totalTrimmed += list.size();
    check(totalTrimmed == 3 && !capped.contains(L"srv-empty") &&
              capped.at(L"srv-a").size() == 1 && capped.at(L"srv-a")[0].id == L"1004" &&
              capped.at(L"srv-b").size() == 2,
          "trimFinishedJobs enforces global limit, keeps newest jobs, deduplicates, and drops empty servers");

    const RECT work{0, 0, 1920, 1030};
    const RECT icon{1800, 1035, 1824, 1080};
    const auto custom = flyoutBounds(work, {0, 0, 1920, 1080}, icon, true, 640, 96, 600);
    check(custom.right - custom.left == 600 && custom.bottom - custom.top == 640,
          "flyoutBounds honors custom width and height");
}

void testCollectionShell(const std::filesystem::path& settings, const wchar_t* shell) {
    namespace fs = std::filesystem;
    const auto root = fs::path(fs::absolute(settings).wstring() + L"-collect-fixtures");
    fs::create_directories(root / L"vasp/active_dir/01_a");
    fs::create_directories(root / L"vasp/active_dir/02_b");
    fs::create_directories(root / L"calc/done_dir/01_first");
    fs::create_directories(root / L"calc/done_dir/02_second");
    const auto put = [&](const fs::path& p, std::string_view text) {
        check(static_cast<bool>(std::ofstream(p, std::ios::binary) << text), "write collect fixture");
    };
    put(root / L"vasp/active_dir/01_a/INCAR", "ENCUT = 400\n");
    put(root / L"vasp/active_dir/01_a/OUTCAR", "reached required accuracy - stopping structural energy minimisation\n");
    put(root / L"vasp/active_dir/02_b/INCAR", "ENCUT = 400\n");
    put(root / L"vasp/active_dir/02_b/OSZICAR", " 1 F= -10 E0= -10\n");
    put(root / L"vasp/active_dir/run.sh",
        "#!/bin/sh\ncd 01_a && mpirun vasp_std\ncd ../02_b && mpirun vasp_std\n");
    put(root / L"vasp/active_dir/slurm-777.out", "RUN 02_b with 8 MPI ranks\n");
    put(root / L"calc/done_dir/01_first/INCAR", "ENCUT = 400\n");
    put(root / L"calc/done_dir/01_first/OUTCAR", "error: ZBRENT: fatal error in bracketing\n");
    put(root / L"calc/done_dir/02_second/INCAR", "ENCUT = 400\n");
    put(root / L"calc/done_dir/02_second/OUTCAR",
        "reached required accuracy - stopping structural energy minimisation\nGeneral timing and accounting\n");

    const auto input = root / L"collect.sh";
    const auto output = root / L"collect.out";
    const auto doneStamp = toUtf8(accountingStamp(std::time(nullptr) - 600));
    const auto countCalls = [](const fs::path& log) {
        if (!fs::exists(log)) return 0;
        std::ifstream calls(log, std::ios::binary);
        int lines = 0;
        std::string line;
        while (std::getline(calls, line)) {
            if (!line.empty()) ++lines;
        }
        return lines;
    };
    const auto runScript = [&](bool history, bool partitions, bool progress,
                               int squeueMode = 0, std::string_view skipHistoryIds = {},
                               bool failStdOut = false) {
        std::error_code ec;
        for (const wchar_t* name : {L"sinfo.calls", L"scontrol.calls", L"squeue.calls", L"sacct.calls"}) {
            fs::remove(root / name, ec);
        }
        std::string preamble = R"sh(export PATH=/usr/bin:/bin
sep=$(printf '\037')
jw="$(pwd)/vasp/active_dir"
hd="$(pwd)/calc/done_dir"
fail_stdout=)sh" + std::string(failStdOut ? "1" : "0") + R"sh(
scontrol() { printf 'called\n' >> scontrol.calls; return 1; }
sinfo() {
    printf '1\n' >> sinfo.calls
    printf 'compute*%sup%s0/2/0/2%s0/64/0/64%sidle%s2\n' "$sep" "$sep" "$sep" "$sep" "$sep"
    printf 'compute*%sup%s1/0/0/1%s16/16/0/32%smix%s1\n' "$sep" "$sep" "$sep" "$sep" "$sep"
    printf 'compute*%sup%s1/0/0/1%s32/0/0/32%salloc%s1\n' "$sep" "$sep" "$sep" "$sep" "$sep"
    printf 'short%sup%s0/3/0/3%s0/96/0/96%sidle~%s3\n' "$sep" "$sep" "$sep" "$sep" "$sep"
}
sstat() { printf '777.batch|1|00:02:00|128M|256M\n'; }
sacct() {
    printf '1\n' >> sacct.calls
    d=)sh" + doneStamp + R"sh(
    printf '700%scompute%sCOMPLETED%s00:10:00%s01:00:00%s8%s16G%s1%snode1%s0:0%s%s%sfinished_run%s%s\n' \
        "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$d" "$sep" "$sep" "$hd"
}
squeue() {
    printf '1\n' >> squeue.calls
    if [ "$fail_stdout" -eq 1 ]; then
        case "$*" in
        *StdOut:0*)
            printf 'squeue: error: Invalid field: StdOut:0\n'
            return 1
            ;;
        esac
    fi
    printf '777%s777%scompute%sRUNNING%s00:01:00%s02:00:00%s16%smem=32G%snode2%sNone%sopt%s%s%s%s/run.sh%s%s/slurm-777.out\n' \
        "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$sep" "$jw" "$sep" "$jw" "$sep" "$jw"
}
)sh";
        put(input, preamble + collectionScript(history, partitions, progress, squeueMode, skipHistoryIds));
        put(output, "");
        SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
        Handle source(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ, &inherit, OPEN_EXISTING, 0, nullptr));
        Handle sink(CreateFileW(output.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &inherit, TRUNCATE_EXISTING, 0, nullptr));
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = source.get();
        startup.hStdOutput = sink.get();
        startup.hStdError = sink.get();
        PROCESS_INFORMATION process{};
        auto command = quoteArgument(shell) + L" -s";
        check(source && sink && CreateProcessW(shell, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                               nullptr, root.c_str(), &startup, &process),
              "run production collectionScript with local Slurm fixtures");
        Handle child(process.hProcess), thread(process.hThread);
        source.reset();
        sink.reset();
        check(WaitForSingleObject(child.get(), 30000) == WAIT_OBJECT_0, "collectionScript shell completed");
        DWORD code = 1;
        check(GetExitCodeProcess(child.get(), &code) && code == 0, "collectionScript shell exited 0");
        std::ifstream stream(output, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(stream), {});
    };

    const auto full = runScript(true, true, true);
    check(countCalls(root / L"scontrol.calls") == 0, "collectionScript never calls per-job scontrol");
    check(countCalls(root / L"sinfo.calls") == 1, "collectionScript invokes sinfo once");
    check(countCalls(root / L"squeue.calls") == 1, "collectionScript invokes squeue once");
    check(countCalls(root / L"sacct.calls") == 1, "collectionScript invokes sacct once");

    const auto nowTime = std::time(nullptr);
    JobTracker tracker;
    std::vector<Notice> notices;
    tracker.collect(full, server, nowTime, notices, true);
    check(tracker.snapshot.error.empty() && tracker.snapshot.active.size() == 1 &&
              tracker.snapshot.active[0].taskProgress() == L"2/2" &&
              tracker.snapshot.active[0].taskName == L"02_b" &&
              tracker.snapshot.active[0].shortWorkDir() == L"vasp/active_dir",
          "collectionScript resolves multi-task active job progress and WorkDir in single squeue call");
    check(tracker.snapshot.recent.size() == 1 &&
              tracker.snapshot.recent[0].shortWorkDir() == L"calc/done_dir" &&
              tracker.snapshot.recent[0].taskTotal == 2 &&
              tracker.snapshot.recent[0].taskFailed == 1,
          "collectionScript resolves history job WorkDir and failed sub-task in single sacct call");
    check(tracker.squeueMode() == 0 && tracker.scannedHistoryIds() == "700",
          "JobTracker caches squeueMode and scanned history job IDs");
    check(tracker.snapshot.partitions.size() == 2 &&
              tracker.snapshot.partitions[0].name == L"compute*" &&
              tracker.snapshot.partitions[0].idleNodes == 2 &&
              tracker.snapshot.partitions[0].totalNodes == 4 &&
              tracker.snapshot.partitions[0].mixedNodes == 1 &&
              tracker.snapshot.partitions[0].idleCores == 80 &&
              tracker.snapshot.partitions[0].totalCores == 128 &&
              tracker.snapshot.partitions[1].idleNodes == 3 &&
              tracker.snapshot.partitions[1].mixedNodes == 0,
          "single sinfo invocation aggregates node/CPU counts and mix nodes accurately");

    std::error_code ec;
    fs::remove_all(root / L"calc" / L"done_dir", ec);
    const auto second = runScript(true, false, true, tracker.squeueMode(), tracker.scannedHistoryIds());
    check(countCalls(root / L"squeue.calls") == 1 && countCalls(root / L"sacct.calls") == 1,
          "second progress poll uses single squeue and single sacct");
    const auto pPos = second.find("@@SM P ");
    check(pPos != std::string::npos && second.find("700\x1f", pPos) == std::string::npos,
          "second progress poll skips already-scanned history job in @@SM P");
    tracker.collect(second, server, nowTime + 25, notices, false);
    check(tracker.snapshot.recent.size() == 1 &&
              tracker.snapshot.recent[0].taskTotal == 2 &&
              tracker.snapshot.recent[0].taskFailed == 1,
          "skipped history job preserves cached multi-task and failure state");

    const auto fallback = runScript(false, false, true, 0, {}, true);
    check(countCalls(root / L"squeue.calls") == 2 && fallback.find("@@SM M 1") != std::string::npos,
          "unsupported StdOut:0 falls back to mode 1 and reports @@SM M 1");
    JobTracker fallbackTracker;
    fallbackTracker.collect(fallback, server, nowTime + 30, notices, false);
    check(fallbackTracker.squeueMode() == 1 &&
              fallbackTracker.snapshot.active.size() == 1 &&
              fallbackTracker.snapshot.active[0].taskTotal == 2,
          "fallback mode 1 caches squeueMode and keeps multi-task resolution");
    const auto cachedFallback = runScript(false, false, true, fallbackTracker.squeueMode(), {}, true);
    check(countCalls(root / L"squeue.calls") == 1 && cachedFallback.find("@@SM M 1") != std::string::npos,
          "subsequent poll uses cached squeueMode 1 with single squeue call");

    const auto lite = runScript(false, false, false, tracker.squeueMode());
    check(lite.find("@@SM Q 0") != std::string::npos &&
              lite.find("@@SM H ") == std::string::npos &&
              lite.find("@@SM I ") == std::string::npos &&
              lite.find("@@SM P ") == std::string::npos,
          "throttled collectionScript omits sacct, sinfo, and progress sections");
    tracker.collect(lite, server, nowTime + 40, notices, false);
    check(tracker.snapshot.active.size() == 1 &&
              tracker.snapshot.active[0].taskProgress() == L"2/2" &&
              tracker.snapshot.active[0].taskName == L"02_b",
          "end-to-end throttled poll preserves previous multi-task progress");

    fs::remove_all(root);
}

void testColorsAndJumpUrls(const std::filesystem::path& settings) {
    Server a = server;
    a.port = 2202;
    Server b = server;
    b.id = L"fedcba98-7654-3210-fedc-ba9876543210";
    b.hasBorderColor = true;
    b.borderColor = RGB(0x12, 0xAB, 0x56);

    check(serverAccentColor(a, 0, false) != serverAccentColor(a, 1, false),
          "default server accent palette distinguishes servers by index");
    check(serverAccentColor(b, 0, false) == RGB(0x12, 0xAB, 0x56) &&
              serverAccentColor(b, 3, true) == RGB(0x12, 0xAB, 0x56),
          "custom server borderColor overrides default palette in both light and dark modes");

    Config cfg;
    cfg.servers = {a, b};
    check(saveConfig(settings.wstring(), cfg), "saveConfig persists server border colors");
    const auto reloaded = loadConfig(settings.wstring());
    check(reloaded.servers.size() == 2 && !reloaded.servers[0].hasBorderColor &&
              reloaded.servers[1].hasBorderColor && reloaded.servers[1].borderColor == RGB(0x12, 0xAB, 0x56),
          "loadConfig restores #RRGGBB server borderColor accurately");

    check(buildWinScpUrl(a, L"/home/user/a b/#1") == L"sftp://user@localhost:2202/home/user/a%20b/%231/",
          "buildWinScpUrl encodes spaces and hash characters with trailing slash");
    check(buildWinScpUrl(a, L"") == L"sftp://user@localhost:2202/",
          "buildWinScpUrl falls back to root when workDir is empty");
    Server ipv6 = a;
    ipv6.host = L"::1";
    check(buildWinScpUrl(ipv6, L"/work") == L"sftp://user@[::1]:2202/work/",
          "buildWinScpUrl brackets IPv6 hosts");
    check(shellSingleQuote(L"/work/it's here") == L"'/work/it'\\''s here'",
          "shellSingleQuote escapes embedded single quotes safely");
}

void testNebHistoryPersistence(const std::filesystem::path& settings) {
    const auto histPath = std::filesystem::path(std::filesystem::absolute(settings).wstring() + L"-neb-hist.dat");
    DeleteFileW(histPath.c_str());

    NebHistoryEntry e1{1700000100, VaspKind::NebTool, L"/work/neb/run1",
                       {{0, -100.5, 0.0, 0.0}, {1, std::nullopt, std::nullopt, std::nullopt}}};
    NebHistoryEntry e2{1700000200, VaspKind::NebOutcar, L"/work/neb/run1",
                       {{0, -100.5, 0.01, 0.0}, {1, -99.8, 0.25, 0.7}}};
    NebHistoryEntry e3{1700000300, VaspKind::NebTool, L"/work/neb/run1",
                       {{0, -100.5, 0.005, 0.0}, {1, -99.9, 0.12, 0.6}}};
    NebHistoryEntry other{1700000250, VaspKind::NebTool, L"/work/neb/other",
                          {{0, -50.0, 0.02, 0.0}}};

    check(appendNebHistory(histPath.wstring(), server.id, L"571701", e1, 2, 3),
          "appendNebHistory creates file and writes first NEB entry");
    check(appendNebHistory(histPath.wstring(), server.id, L"999999", other, 2, 3),
          "appendNebHistory appends entry for another job");
    check(appendNebHistory(histPath.wstring(), server.id, L"571701", e2, 2, 3),
          "appendNebHistory appends second NEB entry for same job");
    check(appendNebHistory(histPath.wstring(), server.id, L"571701", e3, 2, 3),
          "appendNebHistory appends third entry enforcing per-job limit");

    const auto loaded = loadNebHistory(histPath.wstring(), server.id, L"571701");
    check(loaded.size() == 2 && loaded[0].timestamp == 1700000200 && loaded[0].kind == VaspKind::NebOutcar &&
              loaded[1].timestamp == 1700000300 && loaded[1].kind == VaspKind::NebTool &&
              loaded[1].workDir == L"/work/neb/run1" && loaded[1].points.size() == 2 &&
              loaded[1].points[1].energy == -99.9 && loaded[1].points[1].force == 0.12 &&
              loaded[1].points[1].relative == 0.6,
          "loadNebHistory keeps chronological order, enforces maxPerJob=2, and restores values");

    const auto loadedOther = loadNebHistory(histPath.wstring(), server.id, L"999999");
    check(loadedOther.size() == 1 && loadedOther[0].timestamp == 1700000250,
          "appendNebHistory isolates jobs until maxTotalEntries");

    NebHistoryEntry e4{1700000400, VaspKind::NebTool, L"/work/neb/job3",
                       {{0, -10.0, std::nullopt, 0.0}}};
    check(appendNebHistory(histPath.wstring(), server.id, L"888888", e4, 2, 3),
          "appendNebHistory enforces global maxTotalEntries=3");
    const auto remOther = loadNebHistory(histPath.wstring(), server.id, L"999999");
    const auto rem888 = loadNebHistory(histPath.wstring(), server.id, L"888888");
    check(remOther.empty() && rem888.size() == 1 && !rem888[0].points[0].force.has_value() &&
              rem888[0].points[0].energy == -10.0,
          "maxTotalEntries evicts oldest entries globally and preserves nullopt force");

    DeleteFileW(histPath.c_str());
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if ((argc != 2 && argc != 3) || std::filesystem::exists(argv[1])) {
        std::fprintf(stderr, "Pass a new path for a disposable settings.ini and optionally a Git sh.exe path.\n");
        return 2;
    }
    testTerminalStates();
    testTransitions();
    testDismissal(argv[1]);
    testServerSelection(argv[1]);
    testPartitions();
    testArrayIdentity();
    testFlyoutBounds();
    testVaspProtocol();
    testSequentialProgress();
    testPrivateKeyStaging(argv[1]);
    testFinishedPersistence(argv[1]);
    testColorsAndJumpUrls(argv[1]);
    testNebHistoryPersistence(argv[1]);
    if (argc == 3) {
        testVaspFiles(argv[1], argv[2]);
        testCollectionShell(argv[1], argv[2]);
    }
    DeleteFileW(argv[1]);
    std::printf("PASS: %d test groups, %d checks\n", argc == 3 ? 15 : 13, checks);
}
