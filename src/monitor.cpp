#include "monitor.h"
#include "ssh.h"
#include "vasp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace slurm {
namespace {

constexpr char fieldSeparator = '\x1f';
enum class Section { Queue, Stats, History, Partitions, Progress, Mode, Count };

struct SectionData {
    int code = -1;
    std::vector<std::string_view> rows;
};

struct Batch {
    bool queueOk = false, historyOk = false, partitionsOk = false;
    bool historyQueried = false, partitionsQueried = false, progressQueried = false;
    int squeueMode = -1;
    Snapshot data;
    std::wstring statsWarning, historyWarning, partitionWarning;
};

std::string_view trimAscii(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

template <size_t N>
bool fields(std::string_view row, char separator, std::array<std::string_view, N>& output) {
    for (size_t index = 0; index + 1 < N; ++index) {
        const auto position = row.find(separator);
        if (position == std::string_view::npos) return false;
        output[index] = trimAscii(row.substr(0, position));
        row.remove_prefix(position + 1);
    }
    output.back() = trimAscii(row);
    return true;
}

int number(std::string_view text, int fallback = 0) {
    if (text.empty()) return fallback;
    int value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value >= 0 ? value : fallback;
}

bool digits(std::string_view text) {
    return !text.empty() && text.find_first_not_of("0123456789") == std::string_view::npos;
}

bool jobId(std::string_view id) {
    const auto offset = id.find_first_of("_+");
    return digits(id.substr(0, offset)) && (offset == std::string_view::npos || digits(id.substr(offset + 1)));
}

bool groupedJobId(std::string_view id) {
    const auto offset = id.find("_[");
    return offset != std::string_view::npos && digits(id.substr(0, offset)) &&
           id.ends_with(']') && id.size() > offset + 3 &&
           id.substr(offset + 2, id.size() - offset - 3).find_first_not_of("0123456789,-:%") == std::string_view::npos;
}

bool partitionCounts(std::string_view field, int& idle, int& total) {
    std::array<std::string_view, 4> counts{};
    if (!fields(field, '/', counts)) return false;
    const auto allocated = number(counts[0], -1), other = number(counts[2], -1);
    idle = number(counts[1], -1);
    total = number(counts[3], -1);
    return allocated >= 0 && idle >= 0 && other >= 0 && total >= 0 &&
           static_cast<long long>(allocated) + idle + other == total;
}

double durationSeconds(std::string_view text) {
    if (text.empty()) return 0;
    double seconds = 0;
    if (const auto days = text.find('-'); days != std::string_view::npos) {
        seconds = 86400.0 * number(text.substr(0, days));
        text.remove_prefix(days + 1);
    }
    text = text.substr(0, text.find('.'));
    double part = 0;
    for (;;) {
        const auto split = text.find(':');
        const auto field = number(text.substr(0, split), -1);
        if (field < 0) return 0;
        part = part * 60 + field;
        if (split == std::string_view::npos) break;
        text.remove_prefix(split + 1);
    }
    return seconds + part;
}

std::optional<double> memoryMiB(std::string_view text, int cores = 1, int nodes = 1, bool defaultBytes = false) {
    if (text.empty()) return {};
    double scale = 1;
    if (text.back() == 'c' || text.back() == 'C') {
        scale = std::max(1, cores);
        text.remove_suffix(1);
    } else if (text.back() == 'n' || text.back() == 'N') {
        scale = std::max(1, nodes);
        text.remove_suffix(1);
    }
    if (text.empty()) return {};
    switch (text.back()) {
    case 'B': case 'b': scale /= 1048576.0; text.remove_suffix(1); break;
    case 'K': case 'k': scale /= 1024.0; text.remove_suffix(1); break;
    case 'M': case 'm': text.remove_suffix(1); break;
    case 'G': case 'g': scale *= 1024.0; text.remove_suffix(1); break;
    case 'T': case 't': scale *= 1048576.0; text.remove_suffix(1); break;
    default: if (defaultBytes) scale /= 1048576.0; break;
    }
    double value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !std::isfinite(value) || value < 0) {
        return {};
    }
    return value * scale;
}

double tresMemory(std::string_view tres, int cores = 1) {
    while (!tres.empty()) {
        const auto comma = tres.find(',');
        const auto field = trimAscii(tres.substr(0, comma));
        if (field.starts_with("mem=")) return memoryMiB(field.substr(4), cores).value_or(0);
        if (comma == std::string_view::npos) break;
        tres.remove_prefix(comma + 1);
    }
    return 0;
}

std::wstring normalizeState(std::string_view text) {
    text = text.substr(0, text.find_first_of(" +\t"));
    if (text == "R") return L"RUNNING";
    if (text == "PD") return L"PENDING";
    if (text == "OOM") return L"OUT_OF_MEMORY";
    if (text == "CD") return L"COMPLETED";
    if (text == "F") return L"FAILED";
    if (text == "TO") return L"TIMEOUT";
    if (text == "CA") return L"CANCELLED";
    if (text == "NF") return L"NODE_FAIL";
    if (text == "PR") return L"PREEMPTED";
    return fromUtf8(text);
}

bool terminal(std::wstring_view state) {
    constexpr std::wstring_view states[]{L"COMPLETED", L"FAILED", L"TIMEOUT", L"OUT_OF_MEMORY",
        L"CANCELLED", L"NODE_FAIL", L"PREEMPTED", L"BOOT_FAIL", L"DEADLINE", L"REVOKED", L"ENDED_UNCONFIRMED"};
    return std::find(std::begin(states), std::end(states), state) != std::end(states);
}

std::wstring diagnostic(std::wstring_view name, const SectionData& section) {
    auto message = std::wstring(name) + L" 采集失败";
    if (!section.rows.empty()) message += L" · " + fromUtf8(section.rows.front().substr(0, 260));
    return message;
}

Batch parseBatch(std::string_view raw) {
    std::array<SectionData, static_cast<size_t>(Section::Count)> sections;
    SectionData* current = nullptr;
    while (!raw.empty()) {
        const auto newline = raw.find('\n');
        const auto line = trimAscii(raw.substr(0, newline));
        raw = newline == std::string_view::npos ? std::string_view{} : raw.substr(newline + 1);
        if (line.starts_with("@@SM ") && line.size() > 7 && line[6] == ' ') {
            const auto index = std::string_view("QSHIPM").find(line[5]);
            if (index != std::string_view::npos) {
                current = &sections[index];
                current->code = number(line.substr(7), -1);
                continue;
            }
        }
        if (current && !line.empty()) current->rows.push_back(line);
    }

    Batch batch;
    auto& [queue, stats, history, partitions, progress, mode] = sections;
    batch.queueOk = queue.code == 0;
    batch.historyOk = history.code == 0;
    batch.partitionsOk = partitions.code == 0;
    if (!batch.queueOk) batch.data.error = diagnostic(L"squeue", queue);
    batch.historyQueried = history.code >= 0;
    batch.partitionsQueried = partitions.code >= 0 || !partitions.rows.empty();
    batch.progressQueried = progress.code >= 0;
    if (mode.code >= 0 && mode.code <= 3) batch.squeueMode = mode.code;
    if (stats.code > 0) batch.statsWarning = diagnostic(L"sstat", stats);
    if (history.code > 0) batch.historyWarning = diagnostic(L"sacct", history);
    if (batch.partitionsQueried && !batch.partitionsOk) batch.partitionWarning = diagnostic(L"sinfo", partitions);

    struct Usage { std::optional<double> cpuSeconds, rss; };
    std::unordered_map<std::string_view, Usage> usage;
    if (stats.code == 0) {
        for (const auto row : stats.rows) {
            std::array<std::string_view, 5> f{};
            if (!fields(row, '|', f) || f[0].ends_with(".extern")) continue;
            const auto id = f[0].substr(0, f[0].find('.'));
            if (!jobId(id)) continue;
            const auto count = std::max(1, number(f[1], 1));
            auto& u = usage[id];
            if (!f[2].empty() && f[2] != "N/A") {
                u.cpuSeconds = u.cpuSeconds.value_or(0) + durationSeconds(f[2]) * count;
            }
            auto average = memoryMiB(f[3], 1, 1, true);
            if (average) *average *= count;
            const auto peak = memoryMiB(f[4], 1, 1, true);
            if (average || peak) {
                // Steps may run sequentially. Keep the highest step estimate.
                u.rss = std::max({u.rss.value_or(0), average.value_or(0), peak.value_or(0)});
            }
        }
    }
    struct Progress { int current = 0, total = 0, failed = 0; std::wstring taskName; };
    std::unordered_map<std::wstring, Progress> progressById;
    if (progress.code == 0) {
        for (const auto row : progress.rows) {
            std::array<std::string_view, 5> f{};
            if (!fields(row, fieldSeparator, f)) continue;
            const auto cur = number(f[2], -1);
            const auto tot = number(f[3], -1);
            if (cur < 0 || tot < 2 || cur > tot) continue;
            std::string_view nameView = f[4];
            int failedCount = 0;
            if (const auto extra = nameView.find(fieldSeparator); extra != std::string_view::npos) {
                failedCount = std::max(0, number(trimAscii(nameView.substr(extra + 1)), 0));
                nameView = trimAscii(nameView.substr(0, extra));
            }
            Progress entry{cur, tot, failedCount, fromUtf8(nameView)};
            if (!f[0].empty()) progressById[fromUtf8(f[0])] = entry;
            if (!f[1].empty() && f[1] != f[0]) progressById[fromUtf8(f[1])] = std::move(entry);
        }
    }
    const auto cleanWorkDir = [](std::string_view value) -> std::wstring {
        value = trimAscii(value);
        if (value.empty() || value == "(null)" || value == "N/A") return {};
        return fromUtf8(value);
    };
    if (batch.queueOk) {
        for (const auto row : queue.rows) {
            std::array<std::string_view, 11> f{};
            if (!fields(row, fieldSeparator, f) || !digits(f[1])) continue;
            Job job;
            job.id = fromUtf8(f[0]);
            job.rawId = fromUtf8(f[1]);
            job.partition = fromUtf8(f[2]);
            job.state = normalizeState(f[3]);
            if (terminal(job.state)) continue;
            if (!jobId(f[0]) && !(job.pending() && groupedJobId(f[0]))) continue;
            job.elapsed = fromUtf8(f[4]);
            job.limit = fromUtf8(f[5]);
            job.cores = number(f[6]);
            job.memoryMiB = tresMemory(f[7], job.cores);
            job.nodes = fromUtf8(f[8]);
            job.detail = fromUtf8(f[9]);
            if (const auto extra = f[10].find(fieldSeparator); extra != std::string_view::npos) {
                job.name = fromUtf8(trimAscii(f[10].substr(0, extra)));
                auto rest = f[10].substr(extra + 1);
                if (const auto next = rest.find(fieldSeparator); next != std::string_view::npos) {
                    rest = rest.substr(0, next);
                }
                job.workDir = cleanWorkDir(rest);
            } else {
                job.name = fromUtf8(f[10]);
            }
            if (job.running()) {
                auto item = usage.find(f[1]);
                if (item == usage.end()) item = usage.find(f[0]);
                if (item != usage.end()) {
                    const auto elapsed = durationSeconds(f[4]);
                    if (elapsed > 0 && item->second.cpuSeconds) job.usedCores = *item->second.cpuSeconds / elapsed;
                    job.usedMiB = item->second.rss;
                }
            }
            if (job.id.find(L'[') == std::wstring::npos) {
                auto p = progressById.find(job.id);
                if (p == progressById.end()) p = progressById.find(job.rawId);
                if (p != progressById.end()) {
                    job.taskCurrent = p->second.current;
                    job.taskTotal = p->second.total;
                    job.taskFailed = p->second.failed;
                    job.taskName = p->second.taskName;
                }
            }
            batch.data.active.push_back(std::move(job));
        }
    }
    if (batch.historyOk) {
        std::unordered_set<std::wstring> seen;
        for (const auto row : history.rows) {
            std::array<std::string_view, 12> f{};
            if (!fields(row, fieldSeparator, f) || !jobId(f[0])) continue;
            Job job;
            job.state = normalizeState(f[2]);
            if (!terminal(job.state)) continue;
            job.id = fromUtf8(f[0]);
            job.partition = fromUtf8(f[1]);
            job.elapsed = fromUtf8(f[3]);
            job.limit = fromUtf8(f[4]);
            job.cores = number(f[5]);
            job.memoryMiB = memoryMiB(f[6], job.cores, number(f[7])).value_or(0);
            job.nodes = fromUtf8(f[8]);
            job.detail = L"退出码 " + fromUtf8(f[9]);
            job.end = fromUtf8(f[10]);
            if (const auto extra = f[11].find(fieldSeparator); extra != std::string_view::npos) {
                job.name = fromUtf8(trimAscii(f[11].substr(0, extra)));
                job.workDir = cleanWorkDir(f[11].substr(extra + 1));
            } else {
                job.name = fromUtf8(f[11]);
            }
            if (const auto p = progressById.find(job.id); p != progressById.end()) {
                job.taskCurrent = p->second.current;
                job.taskTotal = p->second.total;
                job.taskFailed = p->second.failed;
                job.taskName = p->second.taskName;
            }
            if (accountingTime(job.end) && seen.insert(job.id + L"/" + job.end).second) {
                batch.data.recent.push_back(std::move(job));
            }
        }
        std::stable_sort(batch.data.recent.begin(), batch.data.recent.end(), [](const Job& a, const Job& b) {
            return a.end > b.end;
        });
    }
    if (batch.partitionsOk) {
        size_t invalid = 0;
        for (const auto row : partitions.rows) {
            std::array<std::string_view, 4> f{};
            Partition partition;
            if (!fields(row, fieldSeparator, f) || f[0].empty() || f[1].empty()) {
                ++invalid;
                continue;
            }
            std::string_view coresField = f[3];
            if (const auto extra = coresField.find(fieldSeparator); extra != std::string_view::npos) {
                const auto mixedField = trimAscii(coresField.substr(extra + 1));
                coresField = trimAscii(coresField.substr(0, extra));
                const int mixed = number(mixedField, -1);
                if (mixed < 0) {
                    ++invalid;
                    continue;
                }
                partition.mixedNodes = mixed;
            }
            if (!partitionCounts(f[2], partition.idleNodes, partition.totalNodes) ||
                !partitionCounts(coresField, partition.idleCores, partition.totalCores)) {
                ++invalid;
                continue;
            }
            partition.name = fromUtf8(f[0]);
            partition.availability = fromUtf8(f[1]);
            batch.data.partitions.push_back(std::move(partition));
        }
        if (invalid) {
            batch.partitionWarning = L"sinfo 跳过 " + std::to_wstring(invalid) + L" 行格式异常的数据";
            batch.partitionsOk = !batch.data.partitions.empty();
        }
    }
    return batch;
}

std::wstring decimal(double value, int digits = 1) {
    wchar_t buffer[48]{};
    std::swprintf(buffer, ARRAYSIZE(buffer), L"%.*f", digits, value);
    return buffer;
}

std::wstring memoryValue(double value) {
    if (value >= 1024) return decimal(value / 1024) + L" GiB";
    return decimal(value, value > 0 && value < 10 ? 1 : 0) + L" MiB";
}

} // namespace

std::string collectionScript(bool history, bool partitions, bool progress,
                             int squeueMode, std::string_view skipHistoryIds) {
    const int mode = std::clamp(squeueMode, 0, 3);
    std::string safeSkip;
    if (!skipHistoryIds.empty()) {
        safeSkip.reserve(std::min<size_t>(skipHistoryIds.size(), 2048));
        for (const char ch : skipHistoryIds) {
            if ((ch >= '0' && ch <= '9') || ch == '_' || ch == '+' || ch == ',' || ch == '-') {
                if (safeSkip.size() >= 2048) {
                    if (const auto comma = safeSkip.rfind(','); comma != std::string::npos) safeSkip.resize(comma);
                    else safeSkip.clear();
                    break;
                }
                safeSkip.push_back(ch);
            }
        }
    }
    // JobArrayId is the displayed identity; JobID is the numeric sstat lookup ID.
    std::string script = R"sh((
export LC_ALL=C TZ=UTC SLURM_TIME_FORMAT=standard
sep=$(printf '\037')
_td=""
qm=)sh" + std::to_string(mode) + "\n";
    if (history) {
        script += R"sh(run_history() {
    since=$(date -d '2 hours ago' +%Y-%m-%dT%H:%M:%S)
    if [ -n "$since" ]; then
        set -- -X -u "$(id -un)" -S "$since" -P -n --delimiter="$sep" --format=JobID%100,Partition,State%32,Elapsed,Timelimit,AllocCPUS,ReqMem,AllocNodes,NodeList,ExitCode,End,JobName%256,WorkDir%1024
        h=$(sacct --array "$@" 2>&1)
        hrc=$?
        if [ "$hrc" -ne 0 ]; then
            case "$h" in
            *"unrecognized option"*array*|*"unknown option"*array*)
                h=$(sacct "$@" 2>&1)
                hrc=$?
                ;;
            esac
        fi
        if [ "$hrc" -eq 0 ]; then
            h=$(printf '%s\n' "$h" | awk -F "$sep" -v since="$since" '$11 >= since && $11 ~ /^[0-9]/')
        fi
    else
        hrc=1
        h="无法计算 sacct 查询时间"
    fi
}
)sh";
    }
    if (partitions) {
        script += R"sh(run_partitions() {
    i=$(sinfo -h -o "%P${sep}%a${sep}%F${sep}%C${sep}%t${sep}%D" 2>&1)
    irc=$?
    if [ "$irc" -eq 0 ] && [ -n "$i" ]; then
        i=$(printf '%s\n' "$i" | awk -F "$sep" -v sep="$sep" '
            {
                if (NF < 4) { bad[++nb] = $0; next }
                n_ok = split($3, nf, "/")
                c_ok = split($4, cf, "/")
                if (n_ok != 4 || c_ok != 4 ||
                    nf[1] !~ /^[0-9]+$/ || nf[2] !~ /^[0-9]+$/ || nf[3] !~ /^[0-9]+$/ || nf[4] !~ /^[0-9]+$/ ||
                    cf[1] !~ /^[0-9]+$/ || cf[2] !~ /^[0-9]+$/ || cf[3] !~ /^[0-9]+$/ || cf[4] !~ /^[0-9]+$/) {
                    bad[++nb] = $1 sep $2 sep $3 sep $4
                    next
                }
                k = $1 sep $2
                if (!(k in seen)) {
                    seen[k] = 1
                    order[++no] = k
                }
                nA[k] += nf[1]; nI[k] += nf[2]; nO[k] += nf[3]; nT[k] += nf[4]
                cA[k] += cf[1]; cI[k] += cf[2]; cO[k] += cf[3]; cT[k] += cf[4]
                st = tolower($5)
                gsub(/[*~#+$@!^]/, "", st)
                if ((st == "mix" || st == "mixed") && $6 ~ /^[0-9]+$/) mix[k] += $6
            }
            END {
                for (idx = 1; idx <= no; ++idx) {
                    k = order[idx]
                    printf "%s%s%d/%d/%d/%d%s%d/%d/%d/%d%s%d\n",
                        k, sep, nA[k], nI[k], nO[k], nT[k], sep, cA[k], cI[k], cO[k], cT[k], sep, mix[k] + 0
                }
                for (idx = 1; idx <= nb; ++idx) print bad[idx]
            }
        ')
    fi
}
)sh";
    }
    if (history || partitions) {
        script += R"sh(_td=$(mktemp -d "${TMPDIR:-/tmp}/sm.XXXXXX" 2>/dev/null)
if [ -n "$_td" ]; then
    trap 'rm -rf "$_td"' EXIT
)sh";
        if (history) {
            script += "    ( run_history; printf '%s\\n' \"$hrc\" > \"$_td/h.rc\"; printf '%s\\n' \"$h\" > \"$_td/h.out\" ) &\n";
        }
        if (partitions) {
            script += "    ( run_partitions; printf '%s\\n' \"$irc\" > \"$_td/i.rc\"; printf '%s\\n' \"$i\" > \"$_td/i.out\" ) &\n";
        }
        script += "fi\n";
    }
    script += R"sh(qrc=1
if [ "$qm" -eq 0 ]; then
    q=$(squeue --array -u "$(id -un)" -h -O "JobArrayId:0${sep},JobID:0${sep},Partition:0${sep},State:0${sep},TimeUsed:0${sep},TimeLimit:0${sep},NumCPUs:0${sep},tres-alloc:0${sep},NodeList:0${sep},Reason:0${sep},Name:0${sep},WorkDir:0${sep},Command:0${sep},StdOut:0" 2>&1)
    qrc=$?
    if [ "$qrc" -eq 0 ] && [ -n "$q" ]; then
        if ! printf '%s\n' "$q" | awk -F "$sep" '$2 ~ /^[0-9]+$/ { found=1; exit } END { exit !found }'; then
            qrc=1
        fi
    fi
    [ "$qrc" -ne 0 ] && qm=1
fi
if [ "$qm" -eq 1 ]; then
    q=$(squeue --array -u "$(id -un)" -h -O "JobArrayId:0${sep},JobID:0${sep},Partition:0${sep},State:0${sep},TimeUsed:0${sep},TimeLimit:0${sep},NumCPUs:0${sep},tres-alloc:0${sep},NodeList:0${sep},Reason:0${sep},Name:0${sep},WorkDir:0${sep},Command:0" 2>&1)
    qrc=$?
    if [ "$qrc" -eq 0 ] && [ -n "$q" ]; then
        if ! printf '%s\n' "$q" | awk -F "$sep" '$2 ~ /^[0-9]+$/ { found=1; exit } END { exit !found }'; then
            qrc=1
        fi
    fi
    [ "$qrc" -ne 0 ] && qm=2
fi
if [ "$qm" -eq 2 ]; then
    q=$(squeue --array -u "$(id -un)" -h -o "%i${sep}%A${sep}%P${sep}%T${sep}%M${sep}%l${sep}%C${sep}mem=%m${sep}%N${sep}%r${sep}%j${sep}%Z${sep}%o${sep}" 2>&1)
    qrc=$?
    if [ "$qrc" -eq 0 ] && [ -n "$q" ]; then
        if ! printf '%s\n' "$q" | awk -F "$sep" '$2 ~ /^[0-9]+$/ { found=1; exit } END { exit !found }'; then
            qrc=1
        fi
    fi
    if [ "$qrc" -ne 0 ]; then
        case "$q" in
        *"unrecognized option"*array*|*"unknown option"*array*) qm=3 ;;
        esac
    fi
fi
if [ "$qm" -eq 3 ]; then
    q=$(squeue -u "$(id -un)" -h -o "%i${sep}%A${sep}%P${sep}%T${sep}%M${sep}%l${sep}%C${sep}mem=%m${sep}%N${sep}%r${sep}%j${sep}%Z${sep}%o${sep}" 2>&1)
    qrc=$?
fi
if [ "$qrc" -eq 0 ]; then
    printf '@@SM M %s\n' "$qm"
fi
printf '@@SM Q %s\n%s\n' "$qrc" "$q"
if [ "$qrc" -eq 0 ]; then
    ids=$(printf '%s\n' "$q" | awk -F "$sep" '$4=="RUNNING" && $2 ~ /^[0-9]+$/ && !seen[$2]++ { if (n++) printf ","; printf "%s",$2 }')
    if [ -n "$ids" ]; then
        s=$(sstat -a -j "$ids" -P -n --format=JobID%100,NTasks,AveCPU,AveRSS,MaxRSS 2>&1)
        printf '@@SM S %s\n%s\n' "$?" "$s"
    fi
fi
)sh";
    if (history || partitions) {
        script += "if [ -n \"$_td\" ]; then\n    wait\n";
        if (history) {
            script += "    hrc=1; h=\"\"\n    [ -f \"$_td/h.rc\" ] && IFS= read -r hrc < \"$_td/h.rc\"\n    [ -f \"$_td/h.out\" ] && h=$(cat \"$_td/h.out\")\n";
        }
        if (partitions) {
            script += "    irc=1; i=\"\"\n    [ -f \"$_td/i.rc\" ] && IFS= read -r irc < \"$_td/i.rc\"\n    [ -f \"$_td/i.out\" ] && i=$(cat \"$_td/i.out\")\n";
        }
        script += "    rm -rf \"$_td\"\n    trap - EXIT\nelse\n";
        if (history) script += "    run_history\n";
        if (partitions) script += "    run_partitions\n";
        script += "fi\n";
    }
    if (history) {
        script += "printf '@@SM H %s\\n%s\\n' \"$hrc\" \"$h\"\n";
    }
    if (progress) {
        script += "if [ \"$qrc\" -eq 0 ] || [ \"${hrc:-1}\" -eq 0 ]; then\nprintf '@@SM P 0\\n'\n(\n";
        script += taskResolverShell();
        script += R"sh(
if [ "$qrc" -eq 0 ] && [ -n "$q" ]; then
    printf '%s\n' "$q" | awk -F "$sep" -v sep="$sep" '
        $1 !~ /\[/ && $2 ~ /^[0-9]+$/ && !seen[$1]++ {
            if (++c > 40) exit
            printf "%s%s%s%s%s%s%s%s%s%s%s\n", $1, sep, $2, sep, $12, sep, $13, sep, $14, sep, $4
        }
    ' | while IFS="$sep" read -r _pid _praw _work _cmd _stdout _qstate; do
        [ -n "$_pid" ] || continue
        [ -d "$_work" ] || continue
        [ "$_cmd" = "(null)" ] || [ "$_cmd" = "N/A" ] && _cmd=""
        [ "$_stdout" = "(null)" ] || [ "$_stdout" = "N/A" ] && _stdout=""
        resolve_job_tasks "$_work" "$_cmd" "$_stdout" "$_qstate" "$_praw" ""
        if [ "$TASK_TOTAL" -ge 2 ] 2>/dev/null; then
            printf '%s%s%s%s%s%s%s%s%s%s%s\n' "$_pid" "$sep" "$_praw" "$sep" "$TASK_CURRENT" "$sep" "$TASK_TOTAL" "$sep" "$TASK_NAME" "$sep" "$TASK_FAILED"
        fi
    done
fi
if [ "${hrc:-1}" -eq 0 ] && [ -n "$h" ]; then
    printf '%s\n' "$h" | awk -F "$sep" -v sep="$sep" -v skip=')sh" + safeSkip + R"sh(' '
        BEGIN {
            n = split(skip, sk, ",")
            for (k = 1; k <= n; ++k) if (sk[k] != "") skipped[sk[k]] = 1
        }
        $1 !~ /\[/ && $1 ~ /^[0-9]+([_+][0-9]+)?$/ && $13 ~ /^\// && !seen[$1]++ {
            if ($1 in skipped) next
            if (++c > 20) exit
            print $1 sep $13
        }
    ' | while IFS="$sep" read -r _hid _hwork; do
        [ -d "$_hwork" ] || continue
        resolve_job_tasks "$_hwork" "" "" "FINISHED" "$_hid" ""
        if [ "$TASK_TOTAL" -ge 2 ] 2>/dev/null; then
            printf '%s%s%s%s%s%s%s%s%s%s%s\n' "$_hid" "$sep" "" "$sep" "$TASK_CURRENT" "$sep" "$TASK_TOTAL" "$sep" "$TASK_NAME" "$sep" "$TASK_FAILED"
        fi
    done
fi
)
fi
)sh";
    }
    if (partitions) {
        script += "printf '@@SM I %s\\n%s\\n' \"$irc\" \"$i\"\n";
    }
    script += ")\n";
    return script;
}

bool Job::running() const { return state == L"RUNNING"; }
bool Job::pending() const { return state == L"PENDING"; }
bool Job::multiTask() const { return taskTotal > 1; }
std::wstring Job::taskProgress() const {
    return multiTask() ? std::to_wstring(taskCurrent) + L"/" + std::to_wstring(taskTotal) : L"—";
}
std::wstring Job::shortWorkDir() const {
    auto view = std::wstring_view(workDir);
    while (!view.empty() && (view.front() == L' ' || view.front() == L'\t')) view.remove_prefix(1);
    while (!view.empty() &&
           (view.back() == L' ' || view.back() == L'\t' || view.back() == L'/' || view.back() == L'\\')) {
        view.remove_suffix(1);
    }
    if (view.empty() || view == L"(null)" || view == L"N/A") return {};
    const auto lastSep = view.find_last_of(L"/\\");
    if (lastSep == std::wstring_view::npos) return std::wstring(view);
    const auto base = view.substr(lastSep + 1);
    auto prefix = view.substr(0, lastSep);
    while (!prefix.empty() && (prefix.back() == L'/' || prefix.back() == L'\\')) prefix.remove_suffix(1);
    if (prefix.empty()) return std::wstring(base);
    const auto prevSep = prefix.find_last_of(L"/\\");
    const auto parent = prevSep == std::wstring_view::npos ? prefix : prefix.substr(prevSep + 1);
    return parent.empty() ? std::wstring(base) : std::wstring(parent) + L"/" + std::wstring(base);
}
std::wstring Job::cpu() const {
    const auto quota = cores > 0 ? std::to_wstring(cores) : L"—";
    return (usedCores ? decimal(*usedCores) : L"—") + L" / " + quota;
}
std::wstring Job::usedMemory() const {
    return usedMiB ? memoryValue(*usedMiB) : L"";
}
std::wstring Job::memory() const {
    return (usedMiB ? memoryValue(*usedMiB) : L"—") + L" / " + (memoryMiB > 0 ? memoryValue(memoryMiB) : L"—");
}
std::wstring stateText(std::wstring_view state) {
    if (state == L"RUNNING") return L"运行中";
    if (state == L"PENDING") return L"排队中";
    if (state == L"AWAITING_ACCOUNTING") return L"待确认";
    if (state == L"ENDED_UNCONFIRMED") return L"已结束(未确认)";
    if (state == L"BOOT_FAIL") return L"启动失败";
    if (state == L"DEADLINE") return L"超过截止时间";
    if (state == L"REVOKED") return L"已撤销";
    if (state == L"COMPLETING") return L"收尾中";
    if (state == L"COMPLETED") return L"已完成";
    if (state == L"FAILED") return L"失败";
    if (state == L"TIMEOUT") return L"超时";
    if (state == L"OUT_OF_MEMORY") return L"内存不足";
    if (state == L"CANCELLED") return L"已取消";
    if (state == L"NODE_FAIL") return L"节点故障";
    if (state == L"PREEMPTED") return L"已抢占";
    if (state == L"CONFIGURING") return L"配置中";
    if (state == L"SUSPENDED") return L"已挂起";
    return state.empty() ? L"—" : std::wstring(state);
}

std::wstring timeText(std::time_t time) {
    if (!time) return L"—";
    std::tm local{};
    if (localtime_s(&local, &time)) return L"—";
    wchar_t buffer[20]{};
    std::wcsftime(buffer, ARRAYSIZE(buffer), L"%H:%M:%S", &local);
    return buffer;
}

ServerNodes summarizeServerNodes(const Server& server, const Snapshot* data) {
    ServerNodes nodes;
    nodes.id = server.id;
    nodes.name = server.name;
    if (!data) return nodes;
    nodes.partitionsSampled = data->partitionsSampled;
    nodes.partitionsStale = data->partitionsStale;
    nodes.online = data->sampled != 0 && data->error.empty();
    nodes.hasError = !data->error.empty() || !data->partitionsError.empty();
    nodes.error = data->partitionsError;
    if (nodes.error.empty() && !nodes.partitionsSampled) nodes.error = data->error;
    for (const auto& partition : data->partitions) {
        if (partition.availability != L"up") continue;
        nodes.hasPartitions = true;
        nodes.idleNodes += partition.idleNodes;
        nodes.totalNodes += partition.totalNodes;
        nodes.mixedNodes += partition.mixedNodes;
        nodes.idleCores += partition.idleCores;
        nodes.totalCores += partition.totalCores;
    }
    return nodes;
}

size_t selectedServerIndex(const std::vector<ServerNodes>& servers, std::wstring_view id) {
    const auto selected = std::find_if(servers.begin(), servers.end(),
                                       [&](const auto& server) { return sameServerId(server.id, id); });
    return selected == servers.end() ? 0 : static_cast<size_t>(selected - servers.begin());
}

void JobTracker::collect(std::string_view raw, const Server& server, std::time_t now,
                         std::vector<Notice>& notices, bool partitionsRequested) {
    auto batch = parseBatch(raw);
    const auto cutoff = now - historyWindow;
    std::erase_if(snapshot.recent, [&](const auto& job) { return accountingTime(job.end) <= cutoff; });
    std::erase_if(snapshot.awaiting, [&](const auto& job) { return job.awaitingSince <= cutoff; });
    std::erase_if(observed_, [&](const auto& item) { return item.second.last <= cutoff; });

    snapshot.error = std::move(batch.data.error);
    if (batch.squeueMode >= 0) squeueMode_ = batch.squeueMode;
    std::unordered_map<std::wstring, SavedTask> prevTasks;
    if (!batch.progressQueried) {
        const auto recordPrev = [&](const std::vector<Job>& list) {
            for (const auto& job : list) {
                if (!job.multiTask()) continue;
                const SavedTask saved{job.taskCurrent, job.taskTotal, job.taskFailed, job.taskName};
                if (!job.id.empty()) prevTasks.try_emplace(job.id, saved);
                if (!job.rawId.empty() && job.rawId != job.id) prevTasks.try_emplace(job.rawId, saved);
            }
        };
        recordPrev(snapshot.active);
        recordPrev(snapshot.awaiting);
    }
    const auto restoreTask = [&](Job& job) {
        if (batch.progressQueried || prevTasks.empty() || job.multiTask() ||
            job.id.find(L'[') != std::wstring::npos) {
            return;
        }
        auto it = prevTasks.find(job.id);
        if (it == prevTasks.end() && !job.rawId.empty()) it = prevTasks.find(job.rawId);
        if (it != prevTasks.end()) {
            job.taskCurrent = it->second.current;
            job.taskTotal = it->second.total;
            job.taskFailed = it->second.failed;
            job.taskName = it->second.name;
        }
    };
    const auto addJobIds = [](std::unordered_set<std::wstring_view>& ids, const Job& job) {
        ids.insert(job.id);
        if (!job.rawId.empty() && job.rawId != job.id &&
            !job.id.starts_with(job.rawId + L"_") && !job.id.starts_with(job.rawId + L"+")) {
            ids.insert(job.rawId);
        }
    };
    const auto matchesJobIds = [](const std::unordered_set<std::wstring_view>& ids, const Job& job) {
        if (ids.contains(job.id)) return true;
        return !job.rawId.empty() && job.rawId != job.id &&
               !job.id.starts_with(job.rawId + L"_") && !job.id.starts_with(job.rawId + L"+") &&
               ids.contains(job.rawId);
    };
    if (batch.queueOk) {
        statsWarning_ = std::move(batch.statsWarning);
        std::unordered_set<std::wstring_view> present;
        for (auto& job : batch.data.active) {
            restoreTask(job);
            addJobIds(present, job);
            // A grouped pending row has no individual accounting identity.
            if (job.id.find(L'[') != std::wstring::npos) continue;
            auto& observed = observed_.try_emplace(job.id, Observed{now, now}).first->second;
            observed.last = now;
            if (job.pending()) observed.pending = true;
            if (job.running() && !observed.started) {
                observed.started = true;
                if (observed.pending) notices.push_back({L"作业开始运行", server.name + L" · " +
                    job.name + L" (#" + job.id + L")   " + job.nodes, {}});
            }
        }
        std::erase_if(snapshot.awaiting, [&](const auto& job) { return matchesJobIds(present, job); });
        for (auto& job : snapshot.active) {
            if (present.contains(job.id) || job.id.find(L'[') != std::wstring::npos) continue;
            job.state = L"AWAITING_ACCOUNTING";
            job.awaitingSince = now;
            job.detail = L"已离开队列，等待 sacct 确认";
            snapshot.awaiting.push_back(std::move(job));
        }
        snapshot.active = std::move(batch.data.active);
        snapshot.sampled = now;
    }

    if (batch.historyQueried) historyWarning_ = std::move(batch.historyWarning);
    if (batch.historyOk) {
        std::unordered_set<std::wstring> known;
        for (const auto& job : snapshot.recent) known.insert(completionKey(server.id, job.id, job.end));
        if (batch.queueOk) {
            std::unordered_set<std::wstring_view> historyIds;
            for (const auto& job : batch.data.recent) {
                if (accountingTime(job.end) > cutoff) historyIds.insert(job.id);
            }
            if (!historyIds.empty()) {
                std::erase_if(snapshot.active, [&](const auto& job) {
                    return job.state == L"COMPLETING" && matchesJobIds(historyIds, job);
                });
            }
        }
        std::unordered_set<std::wstring_view> present;
        if (batch.queueOk) {
            for (const auto& job : snapshot.active) addJobIds(present, job);
        }
        for (auto& job : batch.data.recent) {
            const auto ended = accountingTime(job.end);
            if (ended <= cutoff || present.contains(job.id)) continue;
            const auto observed = observed_.find(job.id);
            const bool wasObserved = observed != observed_.end() && ended >= observed->second.first;
            std::erase_if(snapshot.awaiting, [&](const auto& waiting) {
                return waiting.id == job.id ||
                       (!waiting.rawId.empty() && waiting.rawId != waiting.id &&
                        !waiting.id.starts_with(waiting.rawId + L"_") &&
                        !waiting.id.starts_with(waiting.rawId + L"+") &&
                        waiting.rawId == job.id);
            });
            auto key = completionKey(server.id, job.id, job.end);
            std::erase_if(snapshot.recent, [&](const auto& existing) {
                if (existing.state != L"ENDED_UNCONFIRMED") return false;
                const bool match = existing.id == job.id ||
                    (!existing.rawId.empty() && existing.rawId != existing.id &&
                     !existing.id.starts_with(existing.rawId + L"_") &&
                     !existing.id.starts_with(existing.rawId + L"+") &&
                     existing.rawId == job.id);
                if (match) known.erase(completionKey(server.id, existing.id, existing.end));
                return match;
            });
            if (!known.insert(key).second) {
                if (batch.progressQueried && job.multiTask()) {
                    historyTasks_[job.id] = {job.taskCurrent, job.taskTotal, job.taskFailed, job.taskName};
                    for (auto& existing : snapshot.recent) {
                        if (existing.id == job.id && existing.end == job.end &&
                            (!existing.multiTask() || existing.taskFailed != job.taskFailed ||
                             existing.taskCurrent != job.taskCurrent || existing.taskName != job.taskName)) {
                            existing.taskCurrent = job.taskCurrent;
                            existing.taskTotal = job.taskTotal;
                            existing.taskFailed = job.taskFailed;
                            existing.taskName = job.taskName;
                            break;
                        }
                    }
                } else if (batch.progressQueried) {
                    historyTasks_.try_emplace(job.id, SavedTask{});
                }
                continue;
            }
            if (batch.progressQueried) {
                if (job.multiTask()) {
                    historyTasks_[job.id] = {job.taskCurrent, job.taskTotal, job.taskFailed, job.taskName};
                } else if (const auto it = historyTasks_.find(job.id); it != historyTasks_.end() && it->second.total > 1) {
                    job.taskCurrent = it->second.current;
                    job.taskTotal = it->second.total;
                    job.taskFailed = it->second.failed;
                    job.taskName = it->second.name;
                } else {
                    historyTasks_.try_emplace(job.id, SavedTask{});
                }
            } else if (const auto it = historyTasks_.find(job.id); it != historyTasks_.end() && it->second.total > 1) {
                job.taskCurrent = it->second.current;
                job.taskTotal = it->second.total;
                job.taskFailed = it->second.failed;
                job.taskName = it->second.name;
            }
            if (wasObserved || (historyBaseline_ && ended > historyBaseline_)) {
                notices.push_back({L"作业" + stateText(job.state), server.name + L" · " +
                    job.name + L" (#" + job.id + L")   " +
                    (job.state == L"COMPLETED" ? job.elapsed : job.detail), std::move(key)});
            }
            restoreTask(job);
            snapshot.recent.push_back(std::move(job));
        }
        std::unordered_set<std::wstring> recentIds;
        recentIds.reserve(snapshot.recent.size());
        for (const auto& r : snapshot.recent) recentIds.insert(r.id);
        std::erase_if(historyTasks_, [&](const auto& item) { return !recentIds.contains(item.first); });
        if (!historyBaseline_) historyBaseline_ = now;
        // Accounting remains authoritative even if the queue query failed this time.
        if (!batch.queueOk) {
            std::erase_if(snapshot.active, [&](const auto& job) {
                const auto observed = observed_.find(job.id);
                if (observed == observed_.end()) return false;
                return std::any_of(snapshot.recent.begin(), snapshot.recent.end(), [&](const auto& ended) {
                    const bool same = ended.id == job.id ||
                        (!job.rawId.empty() && job.rawId != job.id &&
                         !job.id.starts_with(job.rawId + L"_") && !job.id.starts_with(job.rawId + L"+") &&
                         ended.id == job.rawId);
                    return same && accountingTime(ended.end) + 300 >= observed->second.first;
                });
            });
        }
    }
    if (batch.partitionsQueried || partitionsRequested) {
        snapshot.partitionsError = std::move(batch.partitionWarning);
        if (!batch.partitionsOk && snapshot.partitionsError.empty()) {
            snapshot.partitionsError = L"sinfo 未返回采集结果";
        }
        snapshot.partitionsStale = !batch.partitionsOk && snapshot.partitionsSampled != 0;
        if (batch.partitionsOk) {
            snapshot.partitions = std::move(batch.data.partitions);
            snapshot.partitionsSampled = now;
        }
    }
    if (!snapshot.awaiting.empty()) {
        std::unordered_set<std::wstring> recentKeys;
        for (const auto& r : snapshot.recent) recentKeys.insert(completionKey(server.id, r.id, r.end));
        std::vector<Job> stillAwaiting;
        stillAwaiting.reserve(snapshot.awaiting.size());
        for (auto& job : snapshot.awaiting) {
            // 已尝试查询记账时缩短等待，无记账响应时仍保留 60 秒兜底。
            const bool readyToPromote = job.awaitingSince > 0 &&
                ((batch.historyQueried && now - job.awaitingSince >= 10) ||
                 now - job.awaitingSince >= 60);
            if (readyToPromote) {
                job.state = L"ENDED_UNCONFIRMED";
                job.end = accountingStamp(job.awaitingSince);
                if (job.detail.empty() || job.detail == L"已离开队列，等待 sacct 确认") {
                    job.detail = L"已离开队列（sacct 未返回状态）";
                }
                auto key = completionKey(server.id, job.id, job.end);
                if (recentKeys.insert(key).second) {
                    notices.push_back({L"作业已结束", server.name + L" · " + job.name + L" (#" + job.id + L")   " +
                        job.detail, std::move(key)});
                    snapshot.recent.push_back(std::move(job));
                }
            } else {
                stillAwaiting.push_back(std::move(job));
            }
        }
        snapshot.awaiting = std::move(stillAwaiting);
    }
    snapshot.warning.clear();
    for (const auto* warning : {&statsWarning_, &historyWarning_, &snapshot.partitionsError}) {
        if (warning->empty()) continue;
        if (!snapshot.warning.empty()) snapshot.warning += L" / ";
        snapshot.warning += *warning;
    }
}

std::string JobTracker::scannedHistoryIds() const {
    std::string ids;
    size_t count = 0;
    for (const auto& [id, _] : historyTasks_) {
        if (count >= 100) break;
        if (id.empty()) continue;
        bool valid = true;
        for (const wchar_t ch : id) {
            if (!((ch >= L'0' && ch <= L'9') || ch == L'_' || ch == L'+')) {
                valid = false;
                break;
            }
        }
        if (!valid) continue;
        if (!ids.empty()) ids.push_back(',');
        for (const wchar_t ch : id) ids.push_back(static_cast<char>(ch));
        ++count;
    }
    return ids;
}

struct RefreshWindow {
    bool enabled = false;
    int startHour = 8;
    int endHour = 23;
};

struct Monitor::Worker {
    std::wstring id;
    Handle stop, wake;
    std::thread thread;
    std::atomic<bool> sampling{false}; // 定时采集也参与查看防抖

    void poll(HWND window, Server server, int interval, bool autoRefresh, RefreshWindow windowCfg,
              unsigned generation, JobTracker& tracker) noexcept {
        // 线程入口兜底，断开异常会话并向界面发送失败快照，保留后续刷新能力。
        for (;;) {
            try {
                pollSession(window, server, interval, autoRefresh, windowCfg, generation, tracker);
                return;
            } catch (...) {
                sampling = false;
                try {
                    auto update = std::make_unique<Update>(Update{server.id, generation, tracker.snapshot, {}});
                    update->snapshot.error = L"后台采集异常，请重试。";
                    update->snapshot.partitionsStale = update->snapshot.partitionsSampled != 0;
                    if (PostMessageW(window, monitorMessage, 0, reinterpret_cast<LPARAM>(update.get())))
                        update.release();
                } catch (...) {}
                if (WaitForSingleObject(stop.get(), 1000) != WAIT_TIMEOUT) return;
            }
        }
    }

    void pollSession(HWND window, const Server& server, int interval, bool autoRefresh, RefreshWindow windowCfg,
                     unsigned generation, JobTracker& tracker) {
        SshSession session;
        ULONGLONG lastHistory = 0, lastPartitions = 0, lastProgress = 0;
        int failures = 0;
        // 四次 3 秒等待可跨过 10 秒门槛，同时限制连续补查次数。
        constexpr DWORD quickRetryMs = 3000;
        constexpr int maxQuickRetries = 4;
        int quickRetries = 0;
        bool quickRetry = false;
        bool manual = false;
        const HANDLE signals[]{stop.get(), wake.get()};
        for (;;) {
            if (!autoRefresh && !quickRetry) {
                const DWORD waitMs = session.connected() ? 90000 : INFINITE;
                const auto signal = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, waitMs);
                if (signal == WAIT_TIMEOUT) {
                    session.disconnect();
                    continue;
                }
                if (signal == WAIT_OBJECT_0 || signal == WAIT_FAILED) break;
                manual = true;
            } else if (windowCfg.enabled && !manual && !quickRetry) {
                Config checkCfg;
                checkCfg.refreshWindowEnabled = windowCfg.enabled;
                checkCfg.refreshStartHour = windowCfg.startHour;
                checkCfg.refreshEndHour = windowCfg.endHour;
                bool stopped = false;
                while (!withinRefreshWindow(checkCfg, std::time(nullptr))) {
                    session.disconnect();
                    const auto signal = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, 60000);
                    if (signal == WAIT_OBJECT_0 || signal == WAIT_FAILED) {
                        stopped = true;
                        break;
                    }
                    if (signal == WAIT_OBJECT_0 + 1) {
                        manual = true;
                        break;
                    }
                }
                if (stopped) break;
            }
            sampling = true;
            const auto now = GetTickCount64();
            const auto sampledAt = std::time(nullptr);
            const bool history = quickRetry || !lastHistory || now - lastHistory >= 60000 ||
                                 !tracker.snapshot.awaiting.empty() || (manual && now - lastHistory >= 15000);
            const bool partitions = !lastPartitions || now - lastPartitions >= 30000 ||
                                    (manual && now - lastPartitions >= 10000);
            const bool progress = !lastProgress || now - lastProgress >= 60000 ||
                                  (manual && now - lastProgress >= 20000);
            const auto script = collectionScript(history, partitions, progress,
                                                 tracker.squeueMode(), tracker.scannedHistoryIds());
            const bool wasConnected = session.connected();
            auto reply = session.collect(server, script, stop.get());
            if (wasConnected && !reply.stopped && !reply.error.empty()) {
                session.disconnect();
                reply = session.collect(server, script, stop.get());
            }
            if (reply.stopped) { sampling = false; break; }

            std::vector<Notice> notices;
            if (!reply.error.empty()) {
                session.disconnect();
                tracker.snapshot.error = std::move(reply.error);
                tracker.snapshot.partitionsError = tracker.snapshot.error;
                tracker.snapshot.partitionsStale = tracker.snapshot.partitionsSampled != 0;
                lastPartitions = 0;
                failures = std::min(failures + 1, 6);
            } else {
                std::unordered_set<std::wstring> previousAwaiting;
                if (quickRetries > 0) {
                    for (const auto& job : tracker.snapshot.awaiting) previousAwaiting.insert(job.id);
                }
                tracker.collect(reply.output, server, sampledAt, notices, partitions);
                // 仅新增的待记账作业或清空队列才重置补查预算，旧条目无响应时照常消耗预算。
                if (tracker.snapshot.awaiting.empty() ||
                    (quickRetries > 0 && std::any_of(tracker.snapshot.awaiting.begin(), tracker.snapshot.awaiting.end(),
                        [&](const auto& job) { return !previousAwaiting.contains(job.id); }))) {
                    quickRetries = 0;
                }
                failures = tracker.snapshot.error.empty() ? 0 : std::min(failures + 1, 6);
                if (history) lastHistory = now;
                if (partitions) lastPartitions = now;
                if (progress) lastProgress = now;
            }
            auto update = std::make_unique<Update>(Update{server.id, generation, tracker.snapshot, std::move(notices)});
            if (PostMessageW(window, monitorMessage, 0, reinterpret_cast<LPARAM>(update.get()))) update.release();

            sampling = false;
            quickRetry = autoRefresh && !tracker.snapshot.awaiting.empty() && quickRetries < maxQuickRetries;
            if (!autoRefresh && !quickRetry) continue;
            const auto delay = failures ? std::max(interval, std::min(300, 5 << failures)) : interval;
            // 先以 64 位计算毫秒值，再安全转换为 Windows 等待参数。
            const DWORD waitMs = quickRetry ? quickRetryMs :
                static_cast<DWORD>(std::min<long long>(delay, Config::maximumInterval) * 1000LL);
            const auto signal = WaitForMultipleObjects(ARRAYSIZE(signals), signals, FALSE, waitMs);
            if (signal == WAIT_OBJECT_0 || signal == WAIT_FAILED) break;
            if (quickRetry) ++quickRetries;
            manual = signal == WAIT_OBJECT_0 + 1;
        }
        session.disconnect();
    }
};

Monitor::Monitor() = default;
Monitor::~Monitor() { stop(); }

std::vector<Update> Monitor::start(HWND window, const Config& config, unsigned generation) {
    stop();
    std::erase_if(trackers_, [&](const auto& item) {
        return std::none_of(config.servers.begin(), config.servers.end(),
                            [&](const auto& server) { return server.id == item.first; });
    });
    std::vector<Update> failed;
    if (config.paused) return failed;
    workers_.reserve(config.servers.size());
    for (const auto& server : config.servers) {
        if (!server.enabled) continue;
        auto worker = std::make_unique<Worker>();
        worker->id = server.id;
        auto& tracker = trackers_[server.id];
        worker->stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (worker->stop) worker->wake.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        const DWORD eventError = worker->wake ? ERROR_SUCCESS : GetLastError();
        std::wstring detail;
        if (worker->wake) {
            try {
                const RefreshWindow winCfg{config.refreshWindowEnabled, config.refreshStartHour,
                                           config.refreshEndHour};
                worker->thread = std::thread(&Worker::poll, worker.get(), window, server, config.interval,
                                             config.autoRefresh, winCfg, generation, std::ref(tracker));
                workers_.push_back(std::move(worker));
                continue;
            } catch (const std::system_error& error) {
                detail = fromUtf8(error.what());
            }
        } else {
            detail = windowsError(eventError);
        }
        tracker.snapshot.error = L"无法启动采集 · " + detail;
        tracker.snapshot.partitionsError = tracker.snapshot.error;
        tracker.snapshot.partitionsStale = tracker.snapshot.partitionsSampled != 0;
        failed.push_back({server.id, generation, tracker.snapshot, {}});
    }
    return failed;
}

std::unordered_set<std::wstring> Monitor::refresh() {
    std::unordered_set<std::wstring> refreshing;
    for (const auto& worker : workers_) {
        if (SetEvent(worker->wake.get())) refreshing.insert(worker->id);
    }
    return refreshing;
}

bool Monitor::sampling() const {
    return std::any_of(workers_.begin(), workers_.end(), [](const auto& worker) {
        return worker->sampling.load();
    });
}

void Monitor::stop() {
    for (const auto& worker : workers_) SetEvent(worker->stop.get());
    for (const auto& worker : workers_) if (worker->thread.joinable()) worker->thread.join();
    workers_.clear();
}

std::unordered_map<std::wstring, std::vector<Job>> loadFinishedJobs(const std::wstring& path) {
    std::unordered_map<std::wstring, std::vector<Job>> result;
    if (path.empty()) return result;
    Handle file(CreateFileW(path.c_str(), GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return result;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > 8 * 1024 * 1024) {
        return result;
    }
    std::string raw(static_cast<size_t>(size.QuadPart), '\0');
    size_t offset = 0;
    while (offset < raw.size()) {
        DWORD read = 0;
        const DWORD want = static_cast<DWORD>(std::min<size_t>(raw.size() - offset, 65536));
        if (!ReadFile(file.get(), raw.data() + offset, want, &read, nullptr)) return {};
        if (!read) break;
        offset += read;
    }
    raw.resize(offset);

    std::unordered_set<std::wstring> seen;
    size_t total = 0;
    std::string_view rest(raw);
    while (!rest.empty() && total < 500) {
        const auto nl = rest.find('\n');
        auto row = rest.substr(0, nl);
        if (nl == std::string_view::npos) rest = {};
        else rest.remove_prefix(nl + 1);
        if (!row.empty() && row.back() == '\r') row.remove_suffix(1);
        if (row.empty()) continue;

        std::array<std::string_view, 16> cols{};
        if (!fields(row, fieldSeparator, cols)) continue;
        const auto serverId = fromUtf8(cols[0]);
        if (serverId.empty()) continue;

        Job job;
        job.id = fromUtf8(cols[1]);
        job.rawId = fromUtf8(cols[2]);
        job.name = fromUtf8(cols[3]);
        job.partition = fromUtf8(cols[4]);
        job.state = fromUtf8(cols[5]);
        job.elapsed = fromUtf8(cols[6]);
        job.limit = fromUtf8(cols[7]);
        job.nodes = fromUtf8(cols[8]);
        job.detail = fromUtf8(cols[9]);
        job.end = fromUtf8(cols[10]);
        if (job.id.empty() || job.state.empty()) continue;

        job.cores = number(cols[11]);
        if (!cols[12].empty()) {
            double mem = 0;
            const auto res = std::from_chars(cols[12].data(), cols[12].data() + cols[12].size(), mem);
            if (res.ec == std::errc{} && std::isfinite(mem) && mem >= 0) job.memoryMiB = mem;
        }
        job.taskCurrent = number(cols[13]);
        job.taskTotal = number(cols[14]);
        if (job.taskCurrent > job.taskTotal || job.taskTotal <= 1) {
            job.taskCurrent = 0;
            job.taskTotal = 0;
        }
        if (const auto extra = cols[15].find(fieldSeparator); extra != std::string_view::npos) {
            if (job.taskTotal > 1) job.taskName = fromUtf8(trimAscii(cols[15].substr(0, extra)));
            auto tail = cols[15].substr(extra + 1);
            if (const auto extra2 = tail.find(fieldSeparator); extra2 != std::string_view::npos) {
                job.workDir = fromUtf8(trimAscii(tail.substr(0, extra2)));
                job.taskFailed = std::max(0, number(trimAscii(tail.substr(extra2 + 1)), 0));
            } else {
                job.workDir = fromUtf8(trimAscii(tail));
            }
        } else if (job.taskTotal > 1) {
            job.taskName = fromUtf8(cols[15]);
        }

        if (!seen.insert(completionKey(serverId, job.id, job.end)).second) continue;
        result[serverId].push_back(std::move(job));
        ++total;
    }
    return result;
}

void trimFinishedJobs(std::unordered_map<std::wstring, std::vector<Job>>& jobs, size_t limit) {
    struct Entry {
        std::wstring serverId;
        Job job;
    };
    std::vector<Entry> all;
    for (auto& [serverId, list] : jobs) {
        if (serverId.empty()) continue;
        for (auto& job : list) {
            if (job.id.empty() || job.state.empty()) continue;
            all.push_back({serverId, std::move(job)});
        }
    }
    std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) {
        return a.job.end > b.job.end;
    });
    std::unordered_map<std::wstring, std::vector<Job>> trimmed;
    std::unordered_set<std::wstring> seen;
    size_t count = 0;
    for (auto& entry : all) {
        if (count >= limit) break;
        if (!seen.insert(completionKey(entry.serverId, entry.job.id, entry.job.end)).second) continue;
        trimmed[entry.serverId].push_back(std::move(entry.job));
        ++count;
    }
    jobs = std::move(trimmed);
}

bool saveFinishedJobs(const std::wstring& path,
                      const std::unordered_map<std::wstring, std::vector<Job>>& jobs) {
    if (path.empty()) return false;
    std::error_code ec;
    const auto dir = std::filesystem::path(path).parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);
    if (ec) return false;

    struct Entry {
        std::wstring_view serverId;
        const Job* job;
    };
    std::vector<Entry> all;
    for (const auto& [serverId, list] : jobs) {
        if (serverId.empty()) continue;
        for (const auto& job : list) all.push_back({serverId, &job});
    }
    std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) {
        return a.job->end > b.job->end;
    });

    std::string payload;
    const auto appendField = [&](std::wstring_view text, bool last = false) {
        auto utf8 = toUtf8(text);
        for (auto& ch : utf8) {
            if (ch == '\r' || ch == '\n' || ch == fieldSeparator || ch == '\0') ch = ' ';
        }
        payload += utf8;
        payload.push_back(last ? '\n' : fieldSeparator);
    };
    std::unordered_set<std::wstring> seen;
    size_t count = 0;
    for (const auto& entry : all) {
        if (count >= 500) break;
        const auto& j = *entry.job;
        if (j.id.empty() || j.state.empty()) continue;
        if (!seen.insert(completionKey(entry.serverId, j.id, j.end)).second) continue;
        appendField(entry.serverId);
        appendField(j.id);
        appendField(j.rawId);
        appendField(j.name);
        appendField(j.partition);
        appendField(j.state);
        appendField(j.elapsed);
        appendField(j.limit);
        appendField(j.nodes);
        appendField(j.detail);
        appendField(j.end);
        payload += std::to_string(std::max(0, j.cores));
        payload.push_back(fieldSeparator);
        char memBuf[48]{};
        const auto [memEnd, memErr] = std::to_chars(memBuf, memBuf + sizeof(memBuf), j.memoryMiB,
                                                    std::chars_format::general, 9);
        if (memErr == std::errc{}) payload.append(memBuf, memEnd);
        payload.push_back(fieldSeparator);
        payload += std::to_string(std::max(0, j.taskCurrent));
        payload.push_back(fieldSeparator);
        payload += std::to_string(std::max(0, j.taskTotal));
        payload.push_back(fieldSeparator);
        appendField(j.taskName);
        appendField(j.workDir);
        payload += std::to_string(std::max(0, j.taskFailed));
        payload.push_back('\n');
        ++count;
    }

    const auto suffix = guid();
    if (suffix.empty()) return false;
    const auto tempPath = path + L"." + suffix + L".tmp";
    {
        Handle out(CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!out) return false;
        size_t offset = 0;
        while (offset < payload.size()) {
            DWORD written = 0;
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(payload.size() - offset, 65536));
            if (!WriteFile(out.get(), payload.data() + offset, chunk, &written, nullptr) || written != chunk) {
                DeleteFileW(tempPath.c_str());
                return false;
            }
            offset += written;
        }
    }
    if (!MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

} // namespace slurm
