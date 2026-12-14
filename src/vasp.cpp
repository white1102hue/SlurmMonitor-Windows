#include "vasp.h"
#include "app.h"
#include "ssh.h"
#include "theme.h"

#include <charconv>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <map>
#include <windowsx.h>

namespace slurm {
namespace {

constexpr std::string_view jobIdDigits = "0123456789";

bool digits(std::string_view value) {
    return !value.empty() && value.find_first_not_of(jobIdDigits) == std::string_view::npos;
}

bool lookupId(std::string_view value) {
    const auto suffix = value.find_first_of("_+");
    return digits(value.substr(0, suffix)) &&
           (suffix == std::string_view::npos || digits(value.substr(suffix + 1)));
}

std::optional<int> integer(std::string_view value) {
    if (value.empty()) return {};
    int number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size() || number < 0) return {};
    return number;
}

std::optional<double> decimal(std::string_view value) {
    if (value.starts_with('+')) value.remove_prefix(1);
    if (value.empty() || value == "-") return {};
    std::string exponent;
    if (const auto offset = value.find_first_of("dD"); offset != value.npos) {
        exponent = value;
        exponent[offset] = 'e';
        value = exponent;
    }
    double number = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(number)) return {};
    return number;
}

std::string_view field(std::string_view& line) {
    const auto first = line.find_first_not_of(" \t");
    if (first == line.npos) {
        line = {};
        return {};
    }
    line.remove_prefix(first);
    const auto end = line.find_first_of(" \t");
    const auto value = line.substr(0, end);
    line = end == line.npos ? std::string_view{} : line.substr(end);
    return value;
}

constexpr wchar_t detailClass[] = L"SlurmMonitor.Windows.Vasp";
constexpr UINT_PTR collectionTimer = 1;
enum Control : int { Reload = 2001, Close, Copy, All, Recent, Begin, Path, Images, PrevHist, NextHist, HistSelect };

struct StoredNebRecord {
    std::wstring serverId, jobId;
    NebHistoryEntry entry;
};

std::string sanitizeNebField(std::wstring_view text) {
    auto utf8 = toUtf8(text);
    for (auto& ch : utf8) {
        if (ch == '\t' || ch == '\r' || ch == '\n' || ch == '\0') ch = ' ';
    }
    return utf8;
}

std::wstring nebStampText(std::time_t timestamp) {
    if (!timestamp) return L"—";
    std::tm local{};
    if (localtime_s(&local, &timestamp)) return L"—";
    wchar_t buffer[32]{};
    std::wcsftime(buffer, ARRAYSIZE(buffer), L"%m-%d %H:%M:%S", &local);
    return buffer;
}

std::vector<StoredNebRecord> readAllNebRecords(const std::wstring& path) {
    std::vector<StoredNebRecord> records;
    if (path.empty()) return records;
    Handle in(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!in) return records;

    std::string content;
    char buf[16384];
    DWORD readBytes = 0;
    constexpr size_t maxBytes = 16 * 1024 * 1024;
    while (ReadFile(in.get(), buf, sizeof(buf), &readBytes, nullptr) && readBytes > 0) {
        if (content.size() + readBytes > maxBytes) break;
        content.append(buf, readBytes);
    }

    std::string_view rest = content;
    bool firstLine = true;
    while (!rest.empty()) {
        const auto nl = rest.find('\n');
        auto line = rest.substr(0, nl);
        rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (firstLine) {
            firstLine = false;
            if (line == "SM_NEB_HISTORY_V1") continue;
        }
        if (line.empty()) continue;

        std::string_view cols[6]{};
        size_t colIdx = 0;
        std::string_view cursor = line;
        bool badCols = false;
        while (colIdx < 5) {
            const auto tab = cursor.find('\t');
            if (tab == std::string_view::npos) {
                badCols = true;
                break;
            }
            cols[colIdx++] = cursor.substr(0, tab);
            cursor.remove_prefix(tab + 1);
        }
        if (badCols || cols[0].empty() || cols[1].empty()) continue;
        cols[5] = cursor;

        long long ts = 0;
        const auto [tsEnd, tsErr] = std::from_chars(cols[2].data(), cols[2].data() + cols[2].size(), ts);
        if (tsErr != std::errc{} || tsEnd != cols[2].data() + cols[2].size() || ts < 0) continue;

        VaspKind kind = VaspKind::Unknown;
        if (cols[3] == "nebef") kind = VaspKind::NebTool;
        else if (cols[3] == "neb-outcar") kind = VaspKind::NebOutcar;
        else continue;

        StoredNebRecord rec;
        rec.serverId = fromUtf8(cols[0]);
        rec.jobId = fromUtf8(cols[1]);
        rec.entry.timestamp = static_cast<std::time_t>(ts);
        rec.entry.kind = kind;
        rec.entry.workDir = fromUtf8(cols[4]);

        std::string_view pts = cols[5];
        while (!pts.empty()) {
            const auto semi = pts.find(';');
            const auto item = pts.substr(0, semi);
            pts = semi == std::string_view::npos ? std::string_view{} : pts.substr(semi + 1);
            if (item.empty()) continue;

            std::string_view pcols[4]{};
            std::string_view pc = item;
            size_t pi = 0;
            bool badPt = false;
            while (pi < 3) {
                const auto sep = pc.find(':');
                if (sep == std::string_view::npos) {
                    badPt = true;
                    break;
                }
                pcols[pi++] = pc.substr(0, sep);
                pc.remove_prefix(sep + 1);
            }
            if (badPt) continue;
            pcols[3] = pc;

            const auto idx = integer(pcols[0]);
            if (!idx) continue;
            const auto parseOpt = [](std::string_view tok, bool& ok) -> std::optional<double> {
                if (tok == "-") return std::nullopt;
                const auto val = decimal(tok);
                if (!val) ok = false;
                return val;
            };
            bool ok = true;
            VaspPoint pt;
            pt.index = *idx;
            pt.force = parseOpt(pcols[1], ok);
            pt.energy = parseOpt(pcols[2], ok);
            pt.relative = parseOpt(pcols[3], ok);
            if (ok) rec.entry.points.push_back(pt);
        }
        if (!rec.entry.points.empty()) records.push_back(std::move(rec));
    }
    return records;
}

VaspData demoData(const Job& job, int steps, int nebRefreshes) {
    VaspData data;
    data.workDir = L"/demo/slurm/" + job.id;
    data.taskCurrent = job.taskCurrent;
    data.taskTotal = job.taskTotal;
    data.taskName = job.taskName;
    if (job.id == L"81642" || job.id == L"27413") {
        data.kind = VaspKind::Ionic;
        data.threshold = 0.02;
        if (job.id == L"27413") {
            data.taskCurrent = 3;
            data.taskTotal = 5;
            data.taskName = L"03_CH4_siteC";
            data.activeDir = data.workDir + L"/" + data.taskName;
        }
        const double baseEnergy = job.id == L"27413" ? -518.42915 : -434.20637;
        for (int i = 0; i < steps; ++i) {
            const double energy = baseEnergy + std::exp(-0.23 * i) * (2.03 + 0.19 * std::sin(1.5 * i));
            const double force = 0.012 + std::exp(-0.245 * i) * (0.62 + 0.19 * std::sin(i));
            data.points.push_back({i + 1, energy, force, {}});
        }
    } else if (job.id == L"81651" || job.id == L"27427") {
        data.kind = VaspKind::NebTool;
        if (job.id == L"27427") {
            data.taskCurrent = 2;
            data.taskTotal = 4;
            data.taskName = L"02_H2O_neb";
            data.activeDir = data.workDir + L"/" + data.taskName;
        }
        constexpr double relative[]{0, 0.154, 0.423, 0.679, 0.48, 0.148, -0.092};
        constexpr double force[]{0.006, 0.025, 0.043, 0.068, 0.052, 0.031, 0.009};
        const double progress = std::max(0.18, std::pow(0.84, nebRefreshes));
        for (int i = 0; i < static_cast<int>(std::size(relative)); ++i) {
            const double energy = relative[i] + (i == 3 ? 0.021 * (progress - 1) : 0);
            data.points.push_back({i, -245.8371 + energy, force[i] * progress, energy});
        }
    } else {
        data.kind = VaspKind::Other;
        data.message = L"未检测到 VASP 或 VTST NEB 计算文件。";
    }
    return data;
}

} // namespace

std::string_view taskResolverShell() {
    static constexpr std::string_view script = R"sh(
read_incar_images() {
    [ -r "$1/INCAR" ] || return 0
    awk '
        { sub(/[!#].*$/, ""); count=split($0, kv, ";")
          for (i=1; i<=count; ++i) {
              s=toupper(kv[i])
              if (s !~ /^[ \t]*IMAGES[ \t]*=/) continue
              sub(/^[^=]*=[ \t]*/, "", s)
              sub(/[ \t\r]+$/, "", s)
              value=s
          }
        }
        END { if (value ~ /^[0-9]+$/) print value }
    ' "$1/INCAR"
}

is_neb_dir() {
    if [ -r "$1/INCAR" ]; then
        _nimg=$(read_incar_images "$1")
        if [ -n "$_nimg" ] && [ "$_nimg" -gt 0 ] 2>/dev/null; then return 0; fi
    fi
    if { [ -f "$1/00/POSCAR" ] || [ -f "$1/00/OUTCAR" ]; } &&
       { [ -f "$1/01/POSCAR" ] || [ -f "$1/01/OUTCAR" ]; }; then
        if [ -f "$1/INCAR" ] || [ ! -f "$1/00/INCAR" ]; then return 0; fi
    fi
    return 1
}

is_calc_dir() {
    [ -f "$1/POSCAR" ] || [ -f "$1/OSZICAR" ] || [ -f "$1/OUTCAR" ] || is_neb_dir "$1"
}

should_skip_dir() {
    case "$1" in .*) return 0 ;; esac
    _low=$(printf '%s' "$1" | tr 'A-Z' 'a-z')
    case "$_low" in
        bin|lib|src|build|node_modules|__pycache__|venv|.venv|conda|miniconda*|anaconda*|software|apps)
            return 0 ;;
    esac
    _pats=$(printf '%s' "${2:-input,contcars,dist,tmp*,temp,temp_*,*.tmp}" | tr 'A-Z' 'a-z' | tr -cd 'a-z0-9_.*?, -')
    (
        IFS=', '
        set -f
        for _p in $_pats; do
            [ -n "$_p" ] || continue
            case "$_low" in $_p) exit 0 ;; esac
        done
        exit 1
    )
}

discover_calc_dirs() {
    _root=${1%/}
    [ -n "$_root" ] || _root="/"
    _skip=$2
    [ -d "$_root" ] && [ ! -L "$_root" ] || return 0
    if is_calc_dir "$_root"; then
        printf '%s\n' "$_root"
        return 0
    fi
    _cnt=0
    for _d1 in "$_root"/*; do
        [ -d "$_d1" ] && [ ! -L "$_d1" ] || continue
        should_skip_dir "${_d1##*/}" "$_skip" && continue
        _cnt=$((_cnt + 1))
        [ "$_cnt" -gt 200 ] && return 0
        if is_calc_dir "$_d1"; then
            printf '%s\n' "$_d1"
            continue
        fi
        for _d2 in "$_d1"/*; do
            [ -d "$_d2" ] && [ ! -L "$_d2" ] || continue
            should_skip_dir "${_d2##*/}" "$_skip" && continue
            _cnt=$((_cnt + 1))
            [ "$_cnt" -gt 200 ] && return 0
            if is_calc_dir "$_d2"; then
                printf '%s\n' "$_d2"
                continue
            fi
            for _d3 in "$_d2"/*; do
                [ -d "$_d3" ] && [ ! -L "$_d3" ] || continue
                should_skip_dir "${_d3##*/}" "$_skip" && continue
                _cnt=$((_cnt + 1))
                [ "$_cnt" -gt 200 ] && return 0
                if is_calc_dir "$_d3"; then
                    printf '%s\n' "$_d3"
                fi
            done
        done
    done
}

parse_batch_script() {
    _cmd=$1
    _work=${2%/}
    [ -n "$_work" ] || _work="/"
    _args=$3
    if [ -n "$_cmd" ] && { [ ! -f "$_cmd" ] || [ ! -r "$_cmd" ]; }; then
        case "$_cmd" in
            *" "*)
                _c1=${_cmd%% *}
                _c2=${_cmd#* }
                if [ -f "$_c1" ] && [ -r "$_c1" ]; then
                    _cmd=$_c1
                    [ -z "$_args" ] && _args=$_c2
                fi
                ;;
        esac
    fi
    [ -n "$_cmd" ] && [ -f "$_cmd" ] && [ -r "$_cmd" ] || return 0
    if grep -qE 'vasp-batch[[:space:]]+run|vasp_batch[[:space:]]+run|VASP_BATCH_CLI' "$_cmd" 2>/dev/null; then
        _vb_info=$(awk -v args="$_args" '
            { sub(/\r$/, "") }
            /SKIP_DIRS/ && match($0, /SKIP_DIRS=\$\{SKIP_DIRS[:-]?[^}]+\}/) {
                s = substr($0, RSTART, RLENGTH)
                sub(/^SKIP_DIRS=\$\{SKIP_DIRS[:-]?/, "", s)
                sub(/\}$/, "", s)
                gsub(/[\047"]/, "", s)
                skip = s
            }
            /^[ \t]*set[ \t]+--[ \t]+/ {
                s = $0
                sub(/^[ \t]*set[ \t]+--[ \t]+/, "", s)
                targets = s
            }
            END {
                if (args != "") targets = args
                gsub(/\t/, " ", skip)
                gsub(/\t/, " ", targets)
                printf "%s\t%s\n", skip, targets
            }
        ' "$_cmd" 2>/dev/null)
        _vb_skip=${_vb_info%%	*}
        _vb_targets=${_vb_info#*	}
        [ -n "$_vb_skip" ] || _vb_skip="input,contcars,dist,tmp*,temp,temp_*,*.tmp"
        if [ -z "$_vb_targets" ]; then _vb_targets="."; fi
        printf 'MODE\tvasp-batch\n'
        (
            set -f
            for _t in $_vb_targets; do
                _t=$(printf '%s' "$_t" | sed "s/^['\"]//; s/['\"]$//")
                case "$_t" in
                    ""|-*) continue ;;
                    .) _t="$_work" ;;
                    /*) ;;
                    *) _t="$_work/$_t" ;;
                esac
                discover_calc_dirs "$_t" "$_vb_skip" | while IFS= read -r _found; do
                    printf 'TASK\t%s\t\n' "$_found"
                done
            done
        )
        return 0
    fi
    {
        printf 'W\t%s\n' "$_work"
        for _e in "$_work"/*; do
            [ -e "$_e" ] || continue
            _b=${_e##*/}
            if [ -d "$_e" ] && [ ! -L "$_e" ]; then
                printf 'D\t%s\n' "$_b"
            elif [ -f "$_e" ]; then
                printf 'F\t%s\n' "$_b"
            fi
        done
        printf '@@SM_SCRIPT_BEGIN@@\n'
        cat "$_cmd" 2>/dev/null
    } | awk '
        function trim(s) {
            gsub(/^[ \t\r\n]+|[ \t\r\n]+$/, "", s)
            return s
        }
        function unquote(s,    n, c, out, q, i) {
            s = trim(s)
            n = length(s)
            if (n >= 2) {
                c = substr(s, 1, 1)
                if ((c == "\"" || c == "\047") && substr(s, n, 1) == c) {
                    return substr(s, 2, n - 2)
                }
            }
            out = ""; q = ""
            for (i = 1; i <= n; ++i) {
                c = substr(s, i, 1)
                if (q == "") {
                    if (c == "\"" || c == "\047") q = c
                    else if (c == "\\" && i < n) { ++i; out = out substr(s, i, 1) }
                    else out = out c
                } else if (c == q) {
                    q = ""
                } else if (q == "\"" && c == "\\" && i < n) {
                    ++i; out = out substr(s, i, 1)
                } else {
                    out = out c
                }
            }
            return out
        }
        function norm_path(base, target,    full, n, parts, stack, sp, i, p, res) {
            if (target == "" || target == ".") return base
            if (substr(target, 1, 1) == "/") full = target
            else full = (base == "/" ? "" : base) "/" target
            n = split(full, parts, "/")
            sp = 0
            for (i = 1; i <= n; ++i) {
                p = parts[i]
                if (p == "" || p == ".") continue
                if (p == "..") { if (sp > 0) --sp }
                else stack[++sp] = p
            }
            if (sp == 0) return "/"
            res = ""
            for (i = 1; i <= sp; ++i) res = res "/" stack[i]
            return res
        }
        function strip_comment(line,    i, n, c, q, out) {
            n = length(line); q = ""; out = ""
            for (i = 1; i <= n; ++i) {
                c = substr(line, i, 1)
                if (q == "") {
                    if (c == "#") break
                    if (c == "\"" || c == "\047") q = c
                    else if (c == "\\" && i < n) { out = out substr(line, i, 2); ++i; continue }
                } else if (c == q) {
                    q = ""
                } else if (q == "\"" && c == "\\" && i < n) {
                    out = out substr(line, i, 2); ++i; continue
                }
                out = out c
            }
            return out
        }
        function split_tokens(str, out_tok, out_raw,    i, n, c, q, cur, raw, has, cnt) {
            delete out_tok; delete out_raw
            n = length(str); q = ""; cur = ""; raw = ""; has = 0; cnt = 0
            for (i = 1; i <= n; ++i) {
                c = substr(str, i, 1)
                if (q == "") {
                    if (c == " " || c == "\t") {
                        if (has) {
                            ++cnt; out_tok[cnt] = cur; out_raw[cnt] = raw
                            cur = ""; raw = ""; has = 0
                        }
                        continue
                    }
                    has = 1; raw = raw c
                    if (c == "\"" || c == "\x27") { q = c }
                    else if (c == "\\" && i < n) { ++i; cur = cur substr(str, i, 1); raw = raw substr(str, i, 1) }
                    else cur = cur c
                } else if (c == q) {
                    q = ""; raw = raw c
                } else if (q == "\"" && c == "\\" && i < n) {
                    raw = raw substr(str, i, 2); ++i; cur = cur substr(str, i, 1)
                } else {
                    cur = cur c; raw = raw c
                }
            }
            if (has) { ++cnt; out_tok[cnt] = cur; out_raw[cnt] = raw }
            return cnt
        }
        function expand_vars(s, fn_args,    out, i, n, c, rest, name, val, def, sep, inner, idx, cmd_s) {
            out = ""; i = 1; n = length(s)
            while (i <= n) {
                c = substr(s, i, 1)
                if (c == "$") {
                    rest = substr(s, i + 1)
                    if (substr(rest, 1, 1) == "{") {
                        idx = index(rest, "}")
                        if (idx > 0) {
                            inner = substr(rest, 2, idx - 2)
                            if (inner ~ /^([0-9]+|[A-Za-z_][A-Za-z0-9_]*)$/) {
                                if (inner ~ /^[0-9]+$/ && (inner in fn_args)) val = fn_args[inner]
                                else val = (inner in vars) ? vars[inner] : ""
                                out = out val
                                i += idx + 1; continue
                            } else if (match(inner, /^[A-Za-z_][A-Za-z0-9_]*[:-]/)) {
                                name = substr(inner, 1, RLENGTH - 1)
                                sep = substr(inner, RLENGTH, 1)
                                def = substr(inner, RLENGTH + 1)
                                if (sep == ":" && substr(def, 1, 1) == "-") {
                                    def = substr(def, 2)
                                    val = (name in vars && vars[name] != "") ? vars[name] : expand_vars(def, fn_args)
                                } else if (sep == "-") {
                                    val = (name in vars) ? vars[name] : expand_vars(def, fn_args)
                                } else {
                                    val = (name in vars) ? vars[name] : ""
                                }
                                out = out val
                                i += idx + 1; continue
                            }
                        }
                    } else if (substr(rest, 1, 1) == "(") {
                        idx = index(rest, ")")
                        if (idx > 0) {
                            cmd_s = trim(substr(rest, 2, idx - 2))
                            if (cmd_s == "pwd") {
                                out = out cur_dir
                                i += idx + 1; continue
                            } else if (cmd_s ~ /^basename[ \t]+/) {
                                sub(/^basename[ \t]+/, "", cmd_s)
                                cmd_s = unquote(expand_vars(trim(cmd_s), fn_args))
                                sub(/^.*\//, "", cmd_s)
                                out = out cmd_s
                                i += idx + 1; continue
                            }
                        }
                    } else if (match(rest, /^[0-9]+/)) {
                        name = substr(rest, 1, RLENGTH)
                        out = out ((name in fn_args) ? fn_args[name] : "")
                        i += RLENGTH + 1; continue
                    } else if (match(rest, /^[A-Za-z_][A-Za-z0-9_]*/)) {
                        name = substr(rest, 1, RLENGTH)
                        out = out ((name in vars) ? vars[name] : "")
                        i += RLENGTH + 1; continue
                    }
                }
                out = out c; ++i
            }
            return out
        }
        function glob_to_regex(pat,    i, n, c, re, in_cls) {
            re = "^"; n = length(pat); in_cls = 0
            for (i = 1; i <= n; ++i) {
                c = substr(pat, i, 1)
                if (in_cls) {
                    if (c == "]") { in_cls = 0; re = re "]" }
                    else if (c == "!" && substr(pat, i - 1, 1) == "[") re = re "^"
                    else re = re c
                } else if (c == "*") {
                    re = re ".*"
                } else if (c == "?") {
                    re = re "."
                } else if (c == "[") {
                    in_cls = 1; re = re "["
                } else if (index(".+^${}()|\\", c) > 0) {
                    re = re "\\" c
                } else {
                    re = re c
                }
            }
            return re "$"
        }
        function expand_for_items(raw_items, fn_args, out_items,    tok, raw, ntok, cnt, i, item, ritem, name, k, a, b, st, v, pad, fmt, seq_s, s_arr, sn, re, matched, dname, suffix) {
            delete out_items; cnt = 0
            ntok = split_tokens(raw_items, tok, raw)
            for (i = 1; i <= ntok; ++i) {
                item = tok[i]; ritem = raw[i]
                if (match(ritem, /^"?\$\{[A-Za-z_][A-Za-z0-9_]*\[[@*]\]\}"?$/)) {
                    name = ritem
                    gsub(/^"?\$\{|\[[@*]\]\}"?$/, "", name)
                    if (name in arr_len) {
                        for (k = 1; k <= arr_len[name]; ++k) out_items[++cnt] = arr[name, k]
                    }
                    continue
                }
                if (match(ritem, /^\$\(seq[ \t]+[^)]+\)$/) || match(ritem, /^`seq[ \t]+[^`]+`$/)) {
                    seq_s = ritem
                    sub(/^(\$\(|`)seq[ \t]+/, "", seq_s)
                    sub(/(\)|`)$/, "", seq_s)
                    seq_s = expand_vars(seq_s, fn_args)
                    sn = split(trim(seq_s), s_arr, /[ \t]+/)
                    a = 1; st = 1; b = 0
                    if (sn == 1) { b = s_arr[1] + 0 }
                    else if (sn == 2) { a = s_arr[1] + 0; b = s_arr[2] + 0 }
                    else if (sn >= 3) { a = s_arr[1] + 0; st = s_arr[2] + 0; b = s_arr[3] + 0 }
                    if (st != 0 && ((st > 0 && a <= b) || (st < 0 && a >= b))) {
                        for (v = a; (st > 0 ? v <= b : v >= b) && cnt < 500; v += st) out_items[++cnt] = "" v
                    }
                    continue
                }
                item = expand_vars(item, fn_args)
                if (match(item, /^\{[0-9]+\.\.[0-9]+(\.\.[0-9]+)?\}$/)) {
                    seq_s = substr(item, 2, length(item) - 2)
                    sn = split(seq_s, s_arr, /\.\./)
                    a = s_arr[1] + 0; b = s_arr[2] + 0; st = (sn >= 3 ? s_arr[3] + 0 : (a <= b ? 1 : -1))
                    if (a > b && sn < 3) st = -1
                    pad = 0
                    if ((length(s_arr[1]) > 1 && substr(s_arr[1], 1, 1) == "0") ||
                        (length(s_arr[2]) > 1 && substr(s_arr[2], 1, 1) == "0")) {
                        pad = length(s_arr[1]) > length(s_arr[2]) ? length(s_arr[1]) : length(s_arr[2])
                    }
                    fmt = pad > 0 ? ("%0" pad "d") : "%d"
                    if (st != 0) {
                        for (v = a; (st > 0 ? v <= b : v >= b) && cnt < 500; v += st) {
                            out_items[++cnt] = sprintf(fmt, v)
                        }
                    }
                    continue
                }
                if (substr(ritem, 1, 1) != "\047" && substr(ritem, 1, 1) != "\"" && item ~ /[*?\[]/) {
                    suffix = ""
                    if (substr(item, length(item), 1) == "/") { suffix = "/"; item = substr(item, 1, length(item) - 1) }
                    re = glob_to_regex(item)
                    matched = 0
                    for (k = 1; k <= dir_count; ++k) {
                        dname = dir_list[k]
                        if (dname ~ re) { out_items[++cnt] = dname suffix; matched = 1 }
                    }
                    if (!matched && suffix == "") {
                        for (k = 1; k <= file_count; ++k) {
                            if (file_list[k] ~ re) out_items[++cnt] = file_list[k]
                        }
                    }
                    continue
                }
                if (item != "") out_items[++cnt] = item
            }
            return cnt
        }
        function emit_stmts(text,    i, n, c, q, paren, buf, sc, tmp) {
            n = length(text); q = ""; paren = 0; buf = ""
            for (i = 1; i <= n; ++i) {
                c = substr(text, i, 1)
                if (q == "") {
                    if (c == "\"" || c == "\047") { q = c; buf = buf c }
                    else if (c == "\\" && i < n) { buf = buf substr(text, i, 2); ++i }
                    else if (c == "(" && paren == 0 && (i == 1 || (substr(text, i - 1, 1) != "$" && substr(text, i - 1, 1) != "=")) &&
                             substr(text, i + 1, 1) != ")" && substr(text, i + 1, 1) != "(") {
                        if (trim(buf) != "") stmts[++nstmts] = trim(buf)
                        buf = ""; stmts[++nstmts] = "("
                    } else if (c == ")" && paren == 0) {
                        if (trim(buf) != "") stmts[++nstmts] = trim(buf)
                        buf = ""; stmts[++nstmts] = ")"
                    } else {
                        if (c == "(") ++paren
                        else if (c == ")" && paren > 0) --paren
                        if (paren == 0 && (c == ";" || (c == "&" && substr(text, i + 1, 1) == "&") || (c == "|" && substr(text, i + 1, 1) == "|"))) {
                            if (trim(buf) != "") stmts[++nstmts] = trim(buf)
                            buf = ""
                            if (c != ";") ++i
                        } else {
                            buf = buf c
                        }
                    }
                } else {
                    buf = buf c
                    if (c == q) q = ""
                    else if (q == "\"" && c == "\\" && i < n) { buf = buf substr(text, i + 1, 1); ++i }
                }
            }
            if (trim(buf) != "") stmts[++nstmts] = trim(buf)
        }
        function is_launcher(b) {
            return (b == "mpirun" || b == "mpiexec" || b == "mpiexec.hydra" || b == "srun" ||
                    b == "yhrun" || b == "orterun" || b == "ibrun" || b == "jsrun" || b == "aprun")
        }
        function is_vasp_bin(b, r,    lb) {
            lb = tolower(b)
            if (lb ~ /^vasp(_std|_gam|_ncl|_vtst)?$/ || lb ~ /vasp/) return 1
            if (tolower(r) ~ /\$(\{)?vasp/) return 1
            return 0
        }
        function is_utility(b) {
            return (b == "echo" || b == "printf" || b == "cp" || b == "mv" || b == "rm" || b == "ln" ||
                    b == "mkdir" || b == "rmdir" || b == "touch" || b == "chmod" || b == "chown" ||
                    b == "which" || b == "command" || b == "type" || b == "module" || b == "export" ||
                    b == "source" || b == "ls" || b == "cat" || b == "grep" || b == "awk" || b == "sed" ||
                    b == "sleep" || b == "date" || b == "pwd" || b == "hostname" || b == "tar" || b == "gzip")
        }
        function find_matching_done(start_pc,    p, d) {
            d = 1
            for (p = start_pc + 1; p <= nstmts; ++p) {
                if (stmts[p] ~ /^(for|while|until)[ \t]+/) ++d
                else if (stmts[p] ~ /^done([ \t]*<.*)?$/) { --d; if (d == 0) return p }
            }
            return nstmts + 1
        }
        function find_matching_fi(start_pc,    p, d) {
            d = 1
            for (p = start_pc + 1; p <= nstmts; ++p) {
                if (stmts[p] ~ /^if([ \t]+|$)/) ++d
                else if (stmts[p] == "fi") { --d; if (d == 0) return p }
            }
            return nstmts + 1
        }
        function exec_range(pc_start, pc_end, fn_args, depth,    pc, st, tok, raw, ntok, i, word, base, varname, val, arr_str, atok, araw, an, k, redir, found_solver, hit_launcher, expect_arg, target, end_pc, items_str, fitems, fcount, fvar, old_fval, has_fval, redir_in, fname, fpath, f_line, wvar, if_end, saved_dir, branch_tasks, any_emitted, skipping, has_early, sub_tok, sub_raw, arg_idx, f_args, next_tok) {
            if (depth > 8 || task_count >= 500) return
            for (pc = pc_start; pc <= pc_end && task_count < 500; ++pc) {
                st = stmts[pc]
                if (st == "(") {
                    sub_dir[++sub_top] = cur_dir
                    sub_sp[sub_top] = dstack_top
                    continue
                }
                if (st == ")") {
                    if (sub_top > 0) {
                        cur_dir = sub_dir[sub_top]
                        dstack_top = sub_sp[sub_top]
                        --sub_top
                    }
                    continue
                }
                if (st == "{" || st == "}" || st == "do" || st == "then") continue
                if (st == "continue" || st == "break" || st == "exit" || st ~ /^exit[ \t]+/ || st == "return" || st ~ /^return[ \t]+/) {
                    last_early = 1
                    continue
                }
                if (match(st, /^for[ \t]+[A-Za-z_][A-Za-z0-9_]*[ \t]+in[ \t]+/)) {
                    end_pc = find_matching_done(pc)
                    fvar = st; sub(/^for[ \t]+/, "", fvar); sub(/[ \t]+in[ \t]+.*$/, "", fvar)
                    items_str = st; sub(/^for[ \t]+[A-Za-z_][A-Za-z0-9_]*[ \t]+in[ \t]+/, "", items_str)
                    fcount = expand_for_items(items_str, fn_args, fitems)
                    has_fval = (fvar in vars); old_fval = has_fval ? vars[fvar] : ""
                    for (k = 1; k <= fcount && task_count < 500; ++k) {
                        vars[fvar] = fitems[k]
                        exec_range(pc + 1, end_pc - 1, fn_args, depth + 1)
                    }
                    if (has_fval) vars[fvar] = old_fval; else delete vars[fvar]
                    pc = end_pc
                    continue
                }
                if (st ~ /^(while|until)[ \t]+/) {
                    end_pc = find_matching_done(pc)
                    redir_in = ""
                    if (match(st, /<[ \t]*[^ \t]+/)) {
                        redir_in = substr(st, RSTART + 1, RLENGTH - 1)
                    } else if (pc + 1 <= end_pc && stmts[end_pc] ~ /^done[ \t]*</) {
                        redir_in = stmts[end_pc]; sub(/^done[ \t]*</, "", redir_in)
                    }
                    wvar = "line"
                    if (match(st, /read[ \t]+(-[A-Za-z]+[ \t]+)*[A-Za-z_][A-Za-z0-9_]*/)) {
                        wvar = substr(st, RSTART, RLENGTH); sub(/^.*[ \t]+/, "", wvar)
                    }
                    if (redir_in != "") {
                        fpath = norm_path(cur_dir, unquote(expand_vars(trim(redir_in), fn_args)))
                        has_fval = (wvar in vars); old_fval = has_fval ? vars[wvar] : ""
                        while ((getline f_line < fpath) > 0 && task_count < 500) {
                            sub(/\r$/, "", f_line)
                            f_line = trim(f_line)
                            if (f_line == "" || substr(f_line, 1, 1) == "#") continue
                            vars[wvar] = f_line
                            exec_range(pc + 1, end_pc - 1, fn_args, depth + 1)
                        }
                        close(fpath)
                        if (has_fval) vars[wvar] = old_fval; else delete vars[wvar]
                    }
                    pc = end_pc
                    continue
                }
                if (st ~ /^if([ \t]+|$)/) {
                    if_end = find_matching_fi(pc)
                    saved_dir = cur_dir
                    branch_tasks = task_count
                    any_emitted = 0
                    skipping = 0
                    has_early = 0
                    for (pc = pc + 1; pc < if_end && task_count < 500; ++pc) {
                        if (stmts[pc] ~ /^elif([ \t]+|$)/ || stmts[pc] == "else") {
                            if (task_count > branch_tasks) any_emitted = 1
                            cur_dir = saved_dir
                            skipping = any_emitted
                            branch_tasks = task_count
                            has_early = 0
                            continue
                        }
                        if (stmts[pc] == "then") continue
                        if (!skipping) {
                            last_early = 0
                            if (stmts[pc] ~ /^(for|while|until|if)([ \t]+|$)/) {
                                if (stmts[pc] ~ /^if/) end_pc = find_matching_fi(pc)
                                else end_pc = find_matching_done(pc)
                                exec_range(pc, end_pc, fn_args, depth + 1)
                                pc = end_pc
                            } else {
                                exec_range(pc, pc, fn_args, depth + 1)
                            }
                            if (last_early) has_early = 1
                        } else {
                            if (stmts[pc] ~ /^if([ \t]+|$)/) pc = find_matching_fi(pc)
                            else if (stmts[pc] ~ /^(for|while|until)[ \t]+/) pc = find_matching_done(pc)
                        }
                    }
                    if (has_early) cur_dir = saved_dir
                    pc = if_end
                    continue
                }
                if (st ~ /^[A-Za-z_][A-Za-z0-9_]*\(\)[ \t]*\{/ || st ~ /^function[ \t]+[A-Za-z_][A-Za-z0-9_]*/) {
                    # Functions are pre-indexed; skip inline body during top-level scan.
                    if (st in fn_end_map) pc = fn_end_map[st]
                    continue
                }
                if (match(st, /^(export[ \t]+)?[A-Za-z_][A-Za-z0-9_]*=\(.*\)[ \t]*$/)) {
                    varname = st; sub(/^export[ \t]+/, "", varname); sub(/=.*$/, "", varname)
                    arr_str = st; sub(/^[^=]*=\(/, "", arr_str); sub(/\)[ \t]*$/, "", arr_str)
                    an = split_tokens(arr_str, atok, araw)
                    arr_len[varname] = 0
                    for (k = 1; k <= an; ++k) {
                        arr[varname, ++arr_len[varname]] = expand_vars(atok[k], fn_args)
                    }
                    continue
                }
                if (match(st, /^(export[ \t]+)?[A-Za-z_][A-Za-z0-9_]*=[^ \t].*$/) && st !~ /^[^=]*[ \t]/) {
                    varname = st; sub(/^export[ \t]+/, "", varname); sub(/=.*$/, "", varname)
                    val = st; sub(/^[^=]*=/, "", val)
                    vars[varname] = unquote(expand_vars(val, fn_args))
                    continue
                }
                ntok = split_tokens(st, tok, raw)
                if (ntok == 0) continue
                i = 1
                while (i <= ntok) {
                    word = expand_vars(tok[i], fn_args)
                    if (word == "env" || word == "time" || word == "nohup" || word == "exec") { ++i; continue }
                    if (word == "nice" && i < ntok) { i += (tok[i + 1] ~ /^-n$/) ? 3 : 2; continue }
                    if (raw[i] ~ /^[A-Za-z_][A-Za-z0-9_]*=/ && i < ntok) { ++i; continue }
                    break
                }
                if (i > ntok) continue
                word = expand_vars(tok[i], fn_args)
                if (word in fn_start) {
                    delete f_args
                    arg_idx = 0
                    for (k = i + 1; k <= ntok; ++k) f_args[++arg_idx] = expand_vars(tok[k], fn_args)
                    exec_range(fn_start[word], fn_end[word], f_args, depth + 1)
                    continue
                }
                if (word == "cd") {
                    target = (i < ntok) ? expand_vars(tok[i + 1], fn_args) : work_dir
                    if (target == "-") {
                        val = cur_dir; cur_dir = (prev_dir != "" ? prev_dir : work_dir); prev_dir = val
                    } else if (target == "~") {
                        prev_dir = cur_dir; cur_dir = work_dir
                    } else {
                        prev_dir = cur_dir; cur_dir = norm_path(cur_dir, target)
                    }
                    continue
                }
                if (word == "pushd" && i < ntok) {
                    dir_stack[++dstack_top] = cur_dir
                    cur_dir = norm_path(cur_dir, expand_vars(tok[i + 1], fn_args))
                    continue
                }
                if (word == "popd") {
                    if (dstack_top > 0) cur_dir = dir_stack[dstack_top--]
                    continue
                }
                if (is_utility(word)) continue

                base = word; sub(/^.*\//, "", base)
                found_solver = 0
                if (is_vasp_bin(base, raw[i])) {
                    found_solver = 1
                } else if (is_launcher(base)) {
                    hit_launcher = 1; expect_arg = 0
                    for (k = i + 1; k <= ntok; ++k) {
                        next_tok = expand_vars(tok[k], fn_args)
                        if (expect_arg) { expect_arg = 0; continue }
                        if (next_tok ~ /^-[nNpP]$|^-(np|ppn|machinefile|hostfile|hosts|wdir|wd|chdir|o|e)$|^--(np|ntasks|nodes|cpus-per-task|partition|workdir|chdir|hostfile)$/) {
                            expect_arg = 1; continue
                        }
                        if (next_tok ~ /^-/ || next_tok ~ /^>/) continue
                        sub(/^.*\//, "", next_tok)
                        if (!is_utility(next_tok) && (is_vasp_bin(next_tok, raw[k]) || next_tok != "")) {
                            if (is_vasp_bin(next_tok, raw[k])) found_solver = 1
                            break
                        }
                    }
                }
                if (found_solver) {
                    redir = ""
                    for (k = i + 1; k <= ntok; ++k) {
                        val = tok[k]
                        if (val == ">" || val == ">>" || val == "1>" || val == "1>>" || val == "&>" || val == "&>>") {
                            if (k < ntok) redir = expand_vars(tok[k + 1], fn_args)
                            break
                        } else if (match(val, /^(&?|1?)>>?[^&]/)) {
                            sub(/^(&?|1?)>>?/, "", val)
                            redir = expand_vars(val, fn_args)
                            break
                        }
                    }
                    if (redir == "/dev/null" || substr(redir, 1, 1) == "&") redir = ""
                    if (redir != "") redir = norm_path(cur_dir, redir)
                    ++task_count
                    printf "TASK\t%s\t%s\n", cur_dir, redir
                }
            }
        }
        BEGIN { phase = 0 }
        phase == 0 {
            sub(/\r$/, "")
            if ($0 == "@@SM_SCRIPT_BEGIN@@") { phase = 1; next }
            if (substr($0, 1, 2) == "W\t") { work_dir = substr($0, 3); next }
            if (substr($0, 1, 2) == "D\t") { d = substr($0, 3); dirs[d] = 1; dir_list[++dir_count] = d; next }
            if (substr($0, 1, 2) == "F\t") { f = substr($0, 3); files[f] = 1; file_list[++file_count] = f; next }
            next
        }
        {
            sub(/\r$/, "")
            s = strip_comment($0)
            s = trim(s)
            if (s == "") next
            if (cont != "") s = cont " " s
            if (substr(s, length(s), 1) == "\\") {
                cont = substr(s, 1, length(s) - 1)
                next
            }
            cont = ""
            if (in_arr) {
                arr_buf = arr_buf " " s
                if (s ~ /\)[ \t]*$/) {
                    raw_lines[++nlines] = arr_buf
                    in_arr = 0; arr_buf = ""
                }
                next
            }
            if (s ~ /^(export[ \t]+)?[A-Za-z_][A-Za-z0-9_]*=\(/ && s !~ /\)[ \t]*$/) {
                in_arr = 1; arr_buf = s
                next
            }
            raw_lines[++nlines] = s
        }
        END {
            if (arr_buf != "") raw_lines[++nlines] = arr_buf
            nstmts = 0
            for (i = 1; i <= nlines; ++i) emit_stmts(raw_lines[i])
            # Index simple functions
            for (i = 1; i <= nstmts; ++i) {
                if (stmts[i] ~ /^[A-Za-z_][A-Za-z0-9_]*\(\)[ \t]*\{/ || stmts[i] ~ /^function[ \t]+[A-Za-z_][A-Za-z0-9_]*[ \t]*\{/) {
                    fn_hdr = stmts[i]
                    fname = fn_hdr
                    sub(/^function[ \t]+/, "", fname)
                    sub(/(\(\))?[ \t]*\{.*$/, "", fname)
                    fn_depth = 1
                    fn_start[fname] = i + 1
                    for (j = i + 1; j <= nstmts; ++j) {
                        if (stmts[j] ~ /\{$/) ++fn_depth
                        if (stmts[j] == "}") {
                            --fn_depth
                            if (fn_depth == 0) {
                                fn_end[fname] = j - 1
                                fn_end_map[fn_hdr] = j
                                break
                            }
                        }
                    }
                    if (!(fname in fn_end)) delete fn_start[fname]
                }
            }
            vars["SLURM_SUBMIT_DIR"] = work_dir
            vars["PWD"] = work_dir
            vars["WORKDIR"] = work_dir
            cur_dir = work_dir
            prev_dir = work_dir
            dstack_top = 0; sub_top = 0; task_count = 0
            delete root_args
            exec_range(1, nstmts, root_args, 0)
        }
    ' 2>/dev/null
}

resolve_job_tasks() {
    _work=${1%/}
    [ -n "$_work" ] || _work="/"
    _cmd=$2
    _stdout=$3
    _state=$4
    _raw=$5
    _args=$6
    TASK_TOTAL=0
    TASK_CURRENT=0
    TASK_FAILED=0
    TASK_DIR=$_work
    TASK_NAME=

    _tasks=""
    _tcount=0
    if [ -n "$_cmd" ]; then
        _tasks=$(parse_batch_script "$_cmd" "$_work" "$_args" | awk -F '\t' '$1=="TASK" && $2!="" { print $0 }')
        if [ -n "$_tasks" ]; then
            _tcount=$(printf '%s\n' "$_tasks" | awk 'END { print NR }')
        fi
    fi
    if [ "$_tcount" -eq 0 ] && [ "$_work" != "/" ] && [ "$_work" != "${HOME%/}" ] && ! is_calc_dir "$_work"; then
        _tasks=$(discover_calc_dirs "$_work" "" | awk '{ printf "TASK\t%s\t\n", $0 }')
        if [ -n "$_tasks" ]; then
            _tcount=$(printf '%s\n' "$_tasks" | awk 'END { print NR }')
        fi
    fi

    if [ "$_tcount" -eq 1 ]; then
        _only_dir=$(printf '%s\n' "$_tasks" | awk -F '\t' 'NR==1 { print $2 }')
        if [ -n "$_only_dir" ] && [ -d "$_only_dir" ]; then
            if is_calc_dir "$_only_dir" || ! is_calc_dir "$_work"; then
                TASK_DIR=$_only_dir
            fi
        fi
        return 0
    fi
    if [ "$_tcount" -lt 2 ]; then
        return 0
    fi

    TASK_TOTAL=$_tcount
    _first_dir=$(printf '%s\n' "$_tasks" | awk -F '\t' 'NR==1 { print $2 }')
    TASK_DIR=$_first_dir

    _log=""
    if [ -n "$_stdout" ]; then
        _log=$(printf '%s' "$_stdout" | sed "s/%[jJA]/$_raw/g")
        [ -r "$_log" ] || _log=""
    fi
    if [ -z "$_log" ] && [ -n "$_raw" ]; then
        if [ -r "$_work/slurm-$_raw.out" ]; then _log="$_work/slurm-$_raw.out"
        elif [ -r "$_work/$_raw.out" ]; then _log="$_work/$_raw.out"
        fi
    fi

    if [ "$_state" = "PENDING" ]; then
        TASK_CURRENT=0
        TASK_NAME=
        return 0
    fi

    _distinct_dirs=$(printf '%s\n' "$_tasks" | awk -F '\t' '!seen[$2]++ { ++c } END { print c + 0 }')
    if [ "$_distinct_dirs" -ge 2 ]; then
        _matched_idx=0
        if [ -n "$_log" ] && [ -r "$_log" ]; then
            _vb_target=$(awk '
                /^RUN .+ with [0-9]+ MPI ranks$/ {
                    s = $0; sub(/^RUN /, "", s); sub(/ with [0-9]+ MPI ranks$/, "", s); run_t = s
                }
                /^SKIP .+ \(already converged\)$/ {
                    s = $0; sub(/^SKIP /, "", s); sub(/ \(already converged\)$/, "", s); skip_t = s
                }
                END { print (run_t != "" ? run_t : skip_t) }
            ' "$_log" 2>/dev/null)
            if [ -n "$_vb_target" ]; then
                _vb_target=${_vb_target#./}
                case "$_vb_target" in
                    /*) _vb_full=${_vb_target%/} ;;
                    .) _vb_full=$_work ;;
                    *) _vb_full="$_work/$_vb_target"; _vb_full=${_vb_full%/} ;;
                esac
                _matched_line=$(printf '%s\n' "$_tasks" | awk -F '\t' -v target="$_vb_full" '
                    {
                        d = $2; sub(/\/+$/, "", d)
                        if (d == target) idx = NR
                    }
                    END { if (idx > 0) print idx }
                ')
                if [ -n "$_matched_line" ] && [ "$_matched_line" -gt 0 ] 2>/dev/null; then
                    _matched_idx=$_matched_line
                    TASK_CURRENT=$_matched_idx
                    TASK_DIR=$(printf '%s\n' "$_tasks" | awk -F '\t' -v n="$_matched_idx" 'NR==n { print $2 }')
                fi
            fi
        fi

        if [ "$_matched_idx" -eq 0 ]; then
            _best=$(printf '%s\n' "$_tasks" | {
                _best_file=""
                _best_idx=0
                _best_dir=""
                _idx=0
                while IFS='	' read -r _tag _tdir _tlog; do
                    _idx=$((_idx + 1))
                    [ -d "$_tdir" ] || continue
                    _dir_file=""
                    if is_neb_dir "$_tdir"; then
                        for _cand in "$_tdir/01/OUTCAR" "$_tdir/01/OSZICAR" "$_tdir/01/vasprun.xml" "$_tdir/vasp.out" "$_tlog"; do
                            [ -n "$_cand" ] && [ -e "$_cand" ] && [ -r "$_cand" ] || continue
                            if [ -z "$_dir_file" ] || [ ! "$_dir_file" -nt "$_cand" ]; then
                                _dir_file=$_cand
                            fi
                        done
                    else
                        for _cand in "$_tdir/OUTCAR" "$_tdir/OSZICAR" "$_tdir/vasprun.xml" "$_tdir/vasp.out" "$_tlog"; do
                            [ -n "$_cand" ] && [ -e "$_cand" ] && [ -r "$_cand" ] || continue
                            if [ -z "$_dir_file" ] || [ ! "$_dir_file" -nt "$_cand" ]; then
                                _dir_file=$_cand
                            fi
                        done
                    fi
                    if [ -n "$_dir_file" ]; then
                        if [ -z "$_best_file" ] || [ ! "$_best_file" -nt "$_dir_file" ]; then
                            _best_file=$_dir_file
                            _best_idx=$_idx
                            _best_dir=$_tdir
                        fi
                    fi
                done
                printf '%s\t%s\n' "$_best_idx" "$_best_dir"
            })
            _best_idx=${_best%%	*}
            _best_dir=${_best#*	}
            if [ -n "$_best_idx" ] && [ "$_best_idx" -gt 0 ] 2>/dev/null; then
                TASK_CURRENT=$_best_idx
                TASK_DIR=$_best_dir
            elif [ "$_state" = "RUNNING" ]; then
                TASK_CURRENT=1
                TASK_DIR=$_first_dir
            else
                TASK_CURRENT=0
                TASK_DIR=$_first_dir
            fi
        fi
    else
        _distinct_logs=$(printf '%s\n' "$_tasks" | awk -F '\t' '$3 != "" && !seen[$3]++ { ++c } END { print c + 0 }')
        if [ "$_distinct_logs" -ge 2 ]; then
            _best_idx=$(printf '%s\n' "$_tasks" | {
                _best_file=""
                _best_idx=0
                _idx=0
                while IFS='	' read -r _tag _tdir _tlog; do
                    _idx=$((_idx + 1))
                    [ -n "$_tlog" ] && [ -e "$_tlog" ] && [ -r "$_tlog" ] || continue
                    if [ -z "$_best_file" ] || [ ! "$_best_file" -nt "$_tlog" ]; then
                        _best_file=$_tlog
                        _best_idx=$_idx
                    fi
                done
                printf '%s\n' "$_best_idx"
            })
            TASK_CURRENT=${_best_idx:-0}
        elif [ -n "$_log" ] && [ -r "$_log" ]; then
            _starts=$(awk '
                /running on[ \t]+[0-9]+[ \t]+total cores/ || /running[ \t]+[0-9]+[ \t]+mpi-ranks/ { ++c; next }
                /^[ \t]*vasp\.[456]\./ { ++v }
                END { print (c > 0 ? c : v) + 0 }
            ' "$_log" 2>/dev/null)
            if [ -n "$_starts" ] && [ "$_starts" -gt 0 ] 2>/dev/null; then
                if [ "$_starts" -gt "$TASK_TOTAL" ]; then TASK_CURRENT=$TASK_TOTAL
                else TASK_CURRENT=$_starts
                fi
            elif [ "$_state" = "RUNNING" ]; then
                TASK_CURRENT=1
            fi
        elif [ "$_state" = "RUNNING" ]; then
            TASK_CURRENT=1
        fi
        TASK_DIR=$_work
    fi

    if [ -n "$TASK_DIR" ] && [ "$TASK_DIR" != "$_work" ]; then
        case "$TASK_DIR" in
            "$_work"/*) TASK_NAME=${TASK_DIR#"$_work"/} ;;
            *) TASK_NAME=${TASK_DIR##*/} ;;
        esac
        TASK_NAME=$(printf '%s' "$TASK_NAME" | tr -d '\t\r\n\037')
    fi

    if [ "$_distinct_dirs" -ge 2 ] 2>/dev/null; then
        _check_upto=0
        if [ "$_state" = "FINISHED" ]; then
            _check_upto=$TASK_TOTAL
        elif [ "$TASK_CURRENT" -gt 1 ] 2>/dev/null; then
            _check_upto=$((TASK_CURRENT - 1))
        fi
        if [ "$_check_upto" -ge 1 ] 2>/dev/null; then
            _skipped_list=""
            if [ -n "$_log" ] && [ -r "$_log" ]; then
                _skipped_list=$(awk '
                    /^SKIP .+ \(already converged\)$/ {
                        s = $0; sub(/^SKIP /, "", s); sub(/ \(already converged\)$/, "", s); print s
                    }
                ' "$_log" 2>/dev/null)
            fi
            TASK_FAILED=$(printf '%s\n' "$_tasks" | {
                _fcount=0
                _idx=0
                while IFS='	' read -r _tag _tdir _tlog; do
                    _idx=$((_idx + 1))
                    [ "$_idx" -le "$_check_upto" ] || break
                    [ -n "$_tdir" ] || continue
                    _is_vasp=0
                    if [ -f "$_tdir/POSCAR" ] || [ -f "$_tdir/INCAR" ] || [ -f "$_tdir/OSZICAR" ] || [ -f "$_tdir/OUTCAR" ] || is_neb_dir "$_tdir"; then
                        _is_vasp=1
                    fi
                    [ "$_is_vasp" -eq 1 ] || continue
                    _rel=${_tdir#"$_work"/}
                    _was_skipped=0
                    if [ -n "$_skipped_list" ]; then
                        if printf '%s\n' "$_skipped_list" | awk -v t="$_tdir" -v r="$_rel" '{
                            s=$0; sub(/^\.\//, "", s); sub(/\/+$/, "", s)
                            if (s == t || s == r) { found=1; exit }
                        } END { exit !found }'; then
                            _was_skipped=1
                        fi
                    fi
                    [ "$_was_skipped" -eq 0 ] || continue
                    if is_neb_dir "$_tdir"; then
                        _outcar="$_tdir/01/OUTCAR"
                    else
                        _outcar="$_tdir/OUTCAR"
                    fi
                    if [ ! -r "$_outcar" ] || ! tail -n 60 "$_outcar" 2>/dev/null | awk '/General timing and accounting|reached required accuracy/ { ok=1; exit } END { exit !ok }'; then
                        _fcount=$((_fcount + 1))
                    fi
                done
                printf '%d\n' "$_fcount"
            })
            [ -n "$TASK_FAILED" ] || TASK_FAILED=0
        fi
    fi
}
)sh";
    return script;
}

std::string vaspScript(const Job& job) {
    const auto display = toUtf8(job.id);
    if (!lookupId(display)) return {};
    const auto raw = toUtf8(job.rawId);
    // Only validated Slurm IDs are interpolated. WorkDir stays a quoted remote variable.
    std::string script = "(\nid='" + display + "'\nraw='" + (digits(raw) ? raw : display) + "'\n";
    script += R"sh(export LC_ALL=C
sep=$(printf '\037')
from_queue() {
    scontrol show job "$1" 2>/dev/null | awk -v sep="$sep" '
        /^[[:space:]]*WorkDir=/ { sub(/^[[:space:]]*WorkDir=/, ""); if (/^\//) work = $0 }
        /^[[:space:]]*Command=/ { sub(/^[[:space:]]*Command=/, ""); cmd = $0 }
        /^[[:space:]]*StdOut=/ { sub(/^[[:space:]]*StdOut=/, ""); stdout = $0 }
        /(^|[[:space:]])JobState=/ {
            s = $0; sub(/^.*JobState=/, "", s); sub(/[[:space:]].*$/, "", s); state = s
        }
        END {
            if (work != "") {
                gsub(/[\t\r\n]/, "", work); gsub(/[\t\r\n]/, "", cmd)
                gsub(/[\t\r\n]/, "", stdout); gsub(/[\t\r\n]/, "", state)
                sub(/[[:space:]]+$/, "", work); sub(/[[:space:]]+$/, "", cmd)
                sub(/[[:space:]]+$/, "", stdout)
                printf "%s%s%s%s%s%s%s\n", work, sep, cmd, sep, stdout, sep, state
            }
        }
    '
}
printf '@@SM VASP 1\n'
_sm_work= _sm_cmd= _sm_stdout= _sm_qstate=
qinfo=$(from_queue "$raw")
if [ -z "$qinfo" ] && [ "$raw" != "$id" ]; then qinfo=$(from_queue "$id"); fi
if [ -n "$qinfo" ]; then
    OLD_IFS=$IFS
    IFS=$sep
    read -r _sm_work _sm_cmd _sm_stdout _sm_qstate <<EOF
$qinfo
EOF
    IFS=$OLD_IFS
fi
if [ -z "$_sm_work" ]; then
    _sm_work=$(sacct -j "$id" -X -n -P -o WorkDir%1024 2>/dev/null |
        awk 'NF {print; exit}')
fi
work=$_sm_work
cmd=$_sm_cmd
stdout=$_sm_stdout
qstate=$_sm_qstate
case "$work" in
    /*) printf 'W\t%s\n' "$work" ;;
    *) printf 'K\tmissing\n'; exit ;;
esac
if ! [ -d "$work" ] || ! cd "$work" >/dev/null 2>&1; then
    printf 'K\tdirectory\n'
    exit
fi
)sh";
    script += taskResolverShell();
    script += R"sh(
resolve_job_tasks "$work" "$cmd" "$stdout" "$qstate" "$raw" ""
if [ "$TASK_TOTAL" -ge 2 ] 2>/dev/null; then
    printf 'P\t%s\t%s\t%s\n' "$TASK_CURRENT" "$TASK_TOTAL" "$TASK_NAME"
fi
target=${TASK_DIR:-$work}
if [ "$target" != "$work" ]; then
    if ! [ -d "$target" ] || ! cd "$target" >/dev/null 2>&1; then
        if [ "$TASK_TOTAL" -ge 2 ] 2>/dev/null; then
            printf 'D\t%s\n' "$target"
            printf 'K\tpending-task\n'
            exit
        fi
        target=$work
        if ! cd "$work" >/dev/null 2>&1; then
            printf 'K\tdirectory\n'
            exit
        fi
    else
        printf 'D\t%s\n' "$target"
    fi
fi

number='[+-]?([0-9]+([.][0-9]*)?|[.][0-9]+)([eEdD][+-]?[0-9]+)?'
settings() {
    [ -r INCAR ] || return 0
    awk -v key="$1" -v n="$2" '
        { sub(/[!#].*$/, ""); count=split($0, kv, ";")
          for (i=1; i<=count; ++i) {
              s=toupper(kv[i])
              if (s !~ ("^[ \t]*" key "[ \t]*=")) continue
              sub(/^[^=]*=[ \t]*/, "", s)
              sub(/[ \t\r]+$/, "", s)
              value=s
          }
        }
        END { if (value ~ ("^" n "$")) { gsub(/[dD]/, "e", value); print value } }
    ' INCAR
}
images=$(settings IMAGES '[0-9]+')

# Both OUTCAR modes use the same force table scanner. A completed table ends at total drift.
outcar='
    function numeric(s) { gsub(/[dD]/, "e", s); return s+0 }
    function first_number(s) { return match(s, n) ? numeric(substr(s, RSTART, RLENGTH)) : "" }
    function read_mask(    i, j, row, count, coord, fields) {
        if (structure != "") {
            for (i=1; i<=6; ++i) if ((getline row < structure) <= 0) return
            # VASP 4 has atom counts on line 6. VASP 5/6 add an element-name line.
            if (row !~ /^[ \t]*[0-9]+([ \t]+[0-9]+)*[ \t\r]*$/) getline row < structure
            for (i=1; i<=split(row, count, " "); ++i) atoms+=count[i]
            if ((getline row < structure) > 0 && row ~ /^[ \t]*[sS]/) {
                getline row < structure
                for (i=1; i<=atoms && (getline row < structure)>0; ++i) {
                    fields=split(row, coord, " ")
                    for (j=1; j<=3; ++j)
                        if (fields>=6 && toupper(substr(coord[j+3],1,1))=="F") fixed[i,j]=1
                }
            }
            close(structure)
        }
    }
    BEGIN { read_mask() }
    /^[ \t]*POSITION[ \t]+TOTAL-FORCE/ { block=1; rows=0; maximum=0; ++step; next }
    block && /total drift/ {
        if (rows && (!atoms || rows==atoms)) {
            force=sqrt(maximum)
            if (mode=="ionic") printf "F\t%d\t%.15g\n", step, force
        }
        block=0
        next
    }
    block && NF==6 && $4 ~ ("^" n "$") && $5 ~ ("^" n "$") && $6 ~ ("^" n "$") {
        ++rows
        x=fixed[rows,1] ? 0 : numeric($4)
        y=fixed[rows,2] ? 0 : numeric($5)
        z=fixed[rows,3] ? 0 : numeric($6)
        square=x*x+y*y+z*z
        if (square>maximum) maximum=square
    }
    mode=="neb" && /energy[ \t]*\(sigma->0\)[ \t]*=/ {
        s=$0
        sub(/^.*energy[ \t]*\(sigma->0\)[ \t]*=[ \t]*/, "", s)
        energy=first_number(s)
    }
    mode=="neb" && /FORCES:[ \t]+max atom,[ \t]*RMS/ {
        s=$0
        sub(/^.*FORCES:[ \t]+max atom,[ \t]*RMS/, "", s)
        reported=first_number(s)
    }
    END {
        if (mode=="neb") {
            if (reported!="") force=reported
            printf "%s %s\n", force=="" ? "-" : sprintf("%.15g", force),
                              energy=="" ? "-" : sprintf("%.15g", energy)
        }
    }
'

if { [ -n "$images" ] && [ "$images" -gt 0 ] 2>/dev/null; } ||
   { { [ -f 00/OUTCAR ] || [ -f 00/POSCAR ]; } && { [ -f 01/OUTCAR ] || [ -f 01/POSCAR ]; }; }; then
    files=
    for file in [0-9][0-9]/OUTCAR; do
        [ -r "$file" ] && files="$files ${file%%/*}"
    done
    tool=$(command -v nebef.pl 2>/dev/null)
    if [ ! -f "$tool" ]; then
        tool=
        for candidate in "$HOME/bin/nebef.pl" "$HOME/vtstscripts/nebef.pl" "$HOME/.local/bin/nebef.pl"; do
            if [ -r "$candidate" ] && [ -f "$candidate" ]; then tool=$candidate; break; fi
        done
    fi
    if [ -n "$tool" ] && [ -n "$files" ]; then
        case "$tool" in /*) ;; *) tool="./$tool" ;; esac
        # VTST uses Cwd inside Perl and interpolates it into shell commands. Use relative
        # image paths so quotes, backticks and dollar signs in WorkDir are never shell input.
        if perl -MCwd -e '
            no warnings "redefine";
            *Cwd::cwd = sub { "." };
            *Cwd::getcwd = sub { "." };
            do $ARGV[0];
            die $@ if $@;
        ' "$tool" </dev/null 2>/dev/null | awk -v ids="$files" -v n="$number" '
            BEGIN { count=split(ids, image, " ") }
            NF==4 && $1 ~ /^[0-9]+$/ && $2~("^" n "$") && $3~("^" n "$") && $4~("^" n "$") {
                # Some VTST releases print a zero-based ordinal in place of the directory ID.
                if ($1+0 != rows && $1+0 != image[rows+1]+0) invalid=1
                ++rows
                values[rows]=$2 "\t" $3 "\t" $4
            }
            END {
                if (invalid || !rows || rows!=count) exit 1
                print "K\tnebef"
                for (i=1; i<=rows; ++i) print "I\t" image[i] "\t" values[i]
            }
        '; then exit; fi
    fi
    printf 'K\tneb-outcar\n'
    for dir in [0-9][0-9]; do
        [ -r "$dir/OUTCAR" ] || continue
        pair=$(awk -v mode=neb -v n="$number" "$outcar" "$dir/OUTCAR" 2>/dev/null) || continue
        printf '%s %s\n' "$dir" "$pair"
    done | awk '
        NR==1 { base=$3 }
        NF==3 {
            printf "I\t%s\t%s\t%s\t", $1, $2, $3
            if (base=="-" || $3=="-") print "-"
            else printf "%.15g\n", $3-base
        }
    '
elif [ -f OSZICAR ] || [ -f OUTCAR ]; then
    printf 'K\tionic\n'
    threshold=$(settings EDIFFG "$number")
    if [ -n "$threshold" ]; then printf 'T\t%s\n' "$threshold"; fi
    if [ -r OSZICAR ]; then
        awk -v n="$number" '
            $1 ~ /^[0-9]+$/ && match($0, /(^|[ \t])E0[ \t]*=[ \t]*/) {
                s=substr($0,RSTART+RLENGTH)
                if (match(s, "^" n)) printf "E\t%s\t%s\n", $1, substr(s,1,RLENGTH)
            }
        ' OSZICAR 2>/dev/null || printf 'R\tenergy\n'
    elif [ -f OSZICAR ]; then
        printf 'R\tenergy\n'
    fi
    if [ -r OUTCAR ]; then
        structure=
        if [ -s CONTCAR ] && [ -r CONTCAR ]; then structure=CONTCAR
        elif [ -s POSCAR ] && [ -r POSCAR ]; then structure=POSCAR
        fi
        awk -v mode=ionic -v structure="$structure" -v n="$number" "$outcar" OUTCAR 2>/dev/null ||
            printf 'R\tforce\n'
    elif [ -f OUTCAR ]; then
        printf 'R\tforce\n'
    fi
else
    printf 'K\tother\n'
fi
)
)sh";
    return script;
}

VaspData parseVasp(std::string_view output, bool pending) {
    VaspData data;
    std::map<int, VaspPoint> points;
    bool started = false;
    while (!output.empty()) {
        const auto newline = output.find('\n');
        auto line = output.substr(0, newline);
        output = newline == output.npos ? std::string_view{} : output.substr(newline + 1);
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!started) {
            started = line == "@@SM VASP 1";
            continue;
        }
        if (line.starts_with("W\t")) {
            data.workDir = fromUtf8(line.substr(2));
            continue;
        }
        if (line.starts_with("D\t")) {
            data.activeDir = fromUtf8(line.substr(2));
            continue;
        }
        if (line.starts_with("P\t")) {
            auto rest = line.substr(2);
            const auto t1 = rest.find('\t');
            if (t1 != rest.npos) {
                const auto cur = integer(rest.substr(0, t1));
                rest.remove_prefix(t1 + 1);
                const auto t2 = rest.find('\t');
                const auto tot = integer(rest.substr(0, t2));
                if (cur && tot && *tot >= 2 && *cur <= *tot) {
                    data.taskCurrent = *cur;
                    data.taskTotal = *tot;
                    if (t2 != rest.npos) data.taskName = fromUtf8(rest.substr(t2 + 1));
                }
            }
            continue;
        }
        const auto type = field(line);
        if (type == "K") {
            const auto kind = field(line);
            if (kind == "ionic") data.kind = VaspKind::Ionic;
            else if (kind == "nebef") data.kind = VaspKind::NebTool;
            else if (kind == "neb-outcar") data.kind = VaspKind::NebOutcar;
            else if (kind == "other") {
                data.kind = VaspKind::Other;
                data.message = L"未检测到 VASP 或 VTST NEB 计算文件。";
            } else if (kind == "pending-task") {
                data.kind = VaspKind::Other;
                data.message = L"当前串行任务目录尚未创建，等待任务开始。";
            } else if (kind == "missing") {
                data.message = pending ? L"调度器尚未为此排队作业提供工作目录。"
                                       : L"调度器未返回有效工作目录，历史 WorkDir 可能已清理。";
            } else if (kind == "directory") {
                data.message = L"工作目录不存在，或当前 SSH 账号无法进入。";
            }
        } else if (type == "T" && data.kind == VaspKind::Ionic) {
            if (auto value = decimal(field(line)); value && *value < 0) data.threshold = -*value;
        } else if (type == "R" && data.kind == VaspKind::Ionic) {
            if (!data.message.empty()) data.message += L"  ";
            data.message += field(line) == "energy" ? L"无法读取 OSZICAR。" : L"无法读取 OUTCAR。";
        } else {
            const bool ionic = data.kind == VaspKind::Ionic && (type == "E" || type == "F");
            const bool image = (data.kind == VaspKind::NebTool || data.kind == VaspKind::NebOutcar) && type == "I";
            if (!ionic && !image) continue;
            const auto index = integer(field(line));
            if (!index || (ionic && *index == 0)) continue;
            auto& point = points[*index];
            point.index = *index;
            if (type != "E") point.force = decimal(field(line));
            if (type != "F") point.energy = decimal(field(line));
            if (image) point.relative = decimal(field(line));
        }
    }
    data.points.reserve(points.size());
    for (const auto& [index, point] : points) {
        if (point.energy || point.force || point.relative) data.points.push_back(point);
    }
    if (data.message.empty() && data.points.empty()) {
        if (data.kind == VaspKind::Unknown) data.message = L"SSH 未返回可识别的作业采集结果。";
        else if (data.kind == VaspKind::Ionic) data.message = L"已检测到 VASP 文件，尚未读到完整的离子步。";
        else data.message = L"已检测到 NEB 目录，尚未读到可用的 image 数据。";
    }
    return data;
}

std::span<const VaspPoint> vaspSteps(std::span<const VaspPoint> points, int begin, bool recent) {
    const auto first = std::lower_bound(points.begin(), points.end(), begin,
                                       [](const auto& point, int index) { return point.index < index; });
    points = points.subspan(static_cast<size_t>(first - points.begin()));
    return recent && points.size() > 5 ? points.last(5) : points;
}

std::wstring vaspNumber(std::optional<double> value, int precision) {
    if (!value) return L"—";
    char buffer[48];
    const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), *value,
                                           std::chars_format::general, precision);
    return error == std::errc{} ? fromUtf8(std::string_view(buffer, end)) : L"—";
}

std::wstring nebHistoryPath() {
    const auto config = configPath();
    if (config.empty()) return {};
    const auto slash = config.find_last_of(L"/\\");
    return (slash == std::wstring::npos ? std::wstring{} : config.substr(0, slash + 1)) + L"neb_history.dat";
}

std::vector<NebHistoryEntry> loadNebHistory(const std::wstring& path, std::wstring_view serverId,
                                            std::wstring_view jobId) {
    std::vector<NebHistoryEntry> entries;
    if (path.empty() || serverId.empty() || jobId.empty()) return entries;
    for (auto& rec : readAllNebRecords(path)) {
        if (rec.serverId == serverId && rec.jobId == jobId) {
            entries.push_back(std::move(rec.entry));
        }
    }
    return entries;
}

bool appendNebHistory(const std::wstring& path, std::wstring_view serverId, std::wstring_view jobId,
                      const NebHistoryEntry& entry, size_t maxPerJob, size_t maxTotalEntries) {
    if (path.empty() || serverId.empty() || jobId.empty() || entry.points.empty()) return false;
    if (maxPerJob == 0 || maxTotalEntries == 0) return false;

    auto records = readAllNebRecords(path);
    StoredNebRecord added;
    added.serverId = fromUtf8(sanitizeNebField(serverId));
    added.jobId = fromUtf8(sanitizeNebField(jobId));
    added.entry.timestamp = entry.timestamp;
    added.entry.kind = entry.kind == VaspKind::NebTool ? VaspKind::NebTool : VaspKind::NebOutcar;
    added.entry.workDir = fromUtf8(sanitizeNebField(entry.workDir));
    added.entry.points = entry.points;
    records.push_back(std::move(added));

    size_t matchCount = 0;
    for (const auto& rec : records) {
        if (rec.serverId == serverId && rec.jobId == jobId) ++matchCount;
    }
    if (matchCount > maxPerJob) {
        size_t toDrop = matchCount - maxPerJob;
        std::erase_if(records, [&](const StoredNebRecord& rec) {
            if (toDrop > 0 && rec.serverId == serverId && rec.jobId == jobId) {
                --toDrop;
                return true;
            }
            return false;
        });
    }
    if (records.size() > maxTotalEntries) {
        records.erase(records.begin(), records.begin() + static_cast<ptrdiff_t>(records.size() - maxTotalEntries));
    }

    std::error_code ec;
    const auto dir = std::filesystem::path(path).parent_path();
    if (!dir.empty()) std::filesystem::create_directories(dir, ec);
    if (ec) return false;

    std::string payload = "SM_NEB_HISTORY_V1\n";
    const auto fmtOpt = [](std::optional<double> v) -> std::string {
        if (!v || !std::isfinite(*v)) return "-";
        char buf[48]{};
        const auto [end, err] = std::to_chars(buf, buf + sizeof(buf), *v, std::chars_format::general, 17);
        return err == std::errc{} ? std::string(buf, end) : std::string("-");
    };
    for (const auto& rec : records) {
        payload += sanitizeNebField(rec.serverId);
        payload.push_back('\t');
        payload += sanitizeNebField(rec.jobId);
        payload.push_back('\t');
        payload += std::to_string(static_cast<long long>(std::max<std::time_t>(0, rec.entry.timestamp)));
        payload.push_back('\t');
        payload += rec.entry.kind == VaspKind::NebTool ? "nebef" : "neb-outcar";
        payload.push_back('\t');
        payload += sanitizeNebField(rec.entry.workDir);
        payload.push_back('\t');
        for (size_t i = 0; i < rec.entry.points.size(); ++i) {
            if (i > 0) payload.push_back(';');
            const auto& pt = rec.entry.points[i];
            payload += std::to_string(std::max(0, pt.index));
            payload.push_back(':');
            payload += fmtOpt(pt.force);
            payload.push_back(':');
            payload += fmtOpt(pt.energy);
            payload.push_back(':');
            payload += fmtOpt(pt.relative);
        }
        payload.push_back('\n');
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
        FlushFileBuffers(out.get());
    }
    if (!MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    return true;
}

VaspWindow::VaspWindow(HINSTANCE instance) : instance_(instance) {}

VaspWindow::~VaspWindow() { close(); cancel(); }

void VaspWindow::open(HWND anchor, const Server& server, const Job& job, bool demo, bool docked, bool pinned) {
    if (opening_ || closing_ || !IsWindow(anchor)) return;
    opening_ = true;
    struct ResetOpening { bool& flag; ~ResetOpening() { flag = false; } } reset{opening_};
    const bool same = window_ && server_.id == server.id && job_.id == job.id && job_.end == job.end;
    const bool taskChanged = same && (job_.taskCurrent != job.taskCurrent || job_.taskTotal != job.taskTotal ||
                                      job_.taskName != job.taskName);
    const bool modeChanged = window_ && (docked_ != docked || (docked && ownerFlyout_ != anchor));
    const bool wasVisible = window_ && IsWindowVisible(window_);
    docked_ = docked;
    pinned_ = docked && pinned;
    ownerFlyout_ = docked ? anchor : nullptr;
    if (!same || taskChanged) {
        cancel();
        server_ = server;
        job_ = job;
        demo_ = demo;
        recent_ = false;
        begin_ = 1;
        data_ = {};
        result_ = {};
        hover_.reset();
        history_ = demo ? std::vector<NebHistoryEntry>{} : loadNebHistory(nebHistoryPath(), server_.id, job_.id);
        historyIndex_ = history_.empty() ? 0 : history_.size() - 1;
    } else {
        job_ = job;
    }

    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto targetMonitor = MonitorFromWindow(anchor ? anchor : window_, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(targetMonitor, &monitor)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &monitor.rcWork, 0);
    }
    const UINT targetDpi = anchor ? GetDpiForWindow(anchor) : (window_ ? dpi_ : 96);
    const auto& work = monitor.rcWork;
    const int maxW = static_cast<int>(work.right - work.left);
    const int maxH = static_cast<int>(work.bottom - work.top);
    int x = 0, y = 0, w = 0, h = 0;
    if (docked_ && ownerFlyout_ && IsWindow(ownerFlyout_)) {
        RECT flyRect{};
        GetWindowRect(ownerFlyout_, &flyRect);
        const int gap = scaled(10, targetDpi);
        w = std::min(static_cast<int>(flyRect.right - flyRect.left), maxW);
        h = std::min(static_cast<int>(flyRect.bottom - flyRect.top), maxH);
        x = flyRect.left - gap - w;
        if (x < work.left) x = flyRect.right + gap;
        x = std::clamp<int>(x, work.left, work.right - w);
        y = std::clamp<int>(flyRect.top, work.top, work.bottom - h);
    } else {
        w = std::min(scaled(680, targetDpi), maxW);
        h = std::min(scaled(580, targetDpi), maxH);
        x = work.left + (maxW - w) / 2;
        y = work.top + (maxH - h) / 2;
    }

    if (!window_) {
        WNDCLASSEXW type{};
        type.cbSize = sizeof(type);
        type.hInstance = instance_;
        type.lpszClassName = detailClass;
        type.lpfnWndProc = windowProc;
        type.style = CS_DROPSHADOW;
        type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        type.hIcon = reinterpret_cast<HICON>(GetClassLongPtrW(anchor, GCLP_HICON));
        if (!RegisterClassExW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return;
        dpi_ = targetDpi;
        if (!CreateWindowExW(WS_EX_TOOLWINDOW | (docked_ ? WS_EX_TOPMOST : 0) | WS_EX_CONTROLPARENT,
                             detailClass, L"作业收敛详情", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                             x, y, w, h, nullptr, nullptr, instance_, this)) return;
        decorateWindow(window_, false);
    } else if (!wasVisible || modeChanged || docked_) {
        if (targetDpi != dpi_) {
            dpi_ = targetDpi;
            setFonts();
        }
        SetWindowPos(window_, docked_ ? HWND_TOPMOST : HWND_NOTOPMOST, x, y, w, h, SWP_NOACTIVATE);
        layout();
    }

    // 创建和定位会同步派发激活消息，窗口可能已关闭。
    if (!window_) return;
    const auto title = L"作业收敛详情 · " + job_.name + L" #" + job_.id;
    SetWindowTextW(window_, title.c_str());
    if (!same || taskChanged) {
        SetWindowTextW(beginEdit_, L"1");
        collect();
    } else {
        update();
    }
    if (!window_) return;
    ShowWindow(window_, SW_SHOW);
    if (window_ && SetForegroundWindow(window_) && window_) SetFocus(window_);
}

void VaspWindow::syncToFlyout() {
    if (!window_ || !docked_ || !ownerFlyout_ || !IsWindow(ownerFlyout_) || !IsWindowVisible(window_)) return;
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    const auto targetMonitor = MonitorFromWindow(ownerFlyout_, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(targetMonitor, &monitor)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &monitor.rcWork, 0);
    }
    const auto& work = monitor.rcWork;
    const UINT targetDpi = GetDpiForWindow(ownerFlyout_);
    const int maxW = static_cast<int>(work.right - work.left);
    const int maxH = static_cast<int>(work.bottom - work.top);
    RECT flyRect{};
    GetWindowRect(ownerFlyout_, &flyRect);
    const int gap = scaled(10, targetDpi);
    const int w = std::min(static_cast<int>(flyRect.right - flyRect.left), maxW);
    const int h = std::min(static_cast<int>(flyRect.bottom - flyRect.top), maxH);
    int x = flyRect.left - gap - w;
    if (x < work.left) x = flyRect.right + gap;
    x = std::clamp<int>(x, work.left, work.right - w);
    const int y = std::clamp<int>(flyRect.top, work.top, work.bottom - h);
    if (targetDpi != dpi_) {
        dpi_ = targetDpi;
        setFonts();
    }
    RECT current{};
    GetWindowRect(window_, &current);
    if (current.left == x && current.top == y && current.right - current.left == w &&
        current.bottom - current.top == h) return;
    SetWindowPos(window_, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    layout();
    InvalidateRect(window_, nullptr, FALSE);
}

bool VaspWindow::translate(MSG& message) {
    if (!window_ || (message.hwnd != window_ && !IsChild(window_, message.hwnd))) return false;
    if (message.message == WM_KEYDOWN) {
        if (message.wParam == VK_ESCAPE) {
            close();
            return true;
        }
        if (message.wParam == VK_F5) {
            if (!worker_.joinable()) collect();
            return true;
        }
    }
    return IsDialogMessageW(window_, &message) != FALSE;
}

void VaspWindow::close() {
    if (!window_ || closing_) return;
    closing_ = true;
    const auto owner = docked_ ? ownerFlyout_ : nullptr;
    docked_ = false;
    pinned_ = false;
    ownerFlyout_ = nullptr;
    DestroyWindow(window_);
    closing_ = false;
    if (owner && IsWindowVisible(owner)) {
        SetForegroundWindow(owner);
        SetFocus(owner);
    }
}

LRESULT CALLBACK VaspWindow::windowProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    auto* detail = reinterpret_cast<VaspWindow*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        detail = static_cast<VaspWindow*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        detail->window_ = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(detail));
    }
    if (!detail) return DefWindowProcW(window, msg, wp, lp);
    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(window, GWLP_USERDATA, 0);
        const auto result = DefWindowProcW(window, msg, wp, lp);
        detail->window_ = nullptr;
        detail->close_ = nullptr;
        detail->refresh_ = nullptr;
        detail->copy_ = nullptr;
        detail->all_ = nullptr;
        detail->recentButton_ = nullptr;
        detail->beginEdit_ = nullptr;
        detail->path_ = nullptr;
        detail->table_ = nullptr;
        detail->prevHist_ = nullptr;
        detail->nextHist_ = nullptr;
        detail->histSelect_ = nullptr;
        detail->ownerFlyout_ = nullptr;
        detail->docked_ = false;
        detail->pinned_ = false;
        detail->fonts_.reset();
        return result;
    }
    return detail->message(msg, wp, lp);
}

bool VaspWindow::createControls() {
    const auto make = [&](int id, const wchar_t* type, const wchar_t* title, DWORD style, DWORD ex = 0) {
        return CreateWindowExW(ex, type, title, WS_CHILD | WS_TABSTOP | style, 0, 0, 0, 0, window_,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), instance_, nullptr);
    };
    refresh_ = make(Reload, WC_BUTTONW, L"刷新", BS_OWNERDRAW | WS_VISIBLE);
    close_ = make(Close, WC_BUTTONW, L"关闭", BS_OWNERDRAW | WS_VISIBLE);
    copy_ = make(Copy, WC_BUTTONW, L"复制数据", BS_OWNERDRAW | WS_VISIBLE);
    all_ = make(All, WC_BUTTONW, L"全部步数", BS_OWNERDRAW);
    recentButton_ = make(Recent, WC_BUTTONW, L"最近 5 步", BS_OWNERDRAW);
    beginEdit_ = make(Begin, WC_EDITW, L"1", ES_NUMBER | ES_CENTER | ES_AUTOHSCROLL);
    prevHist_ = make(PrevHist, WC_BUTTONW, L"<", BS_OWNERDRAW);
    nextHist_ = make(NextHist, WC_BUTTONW, L">", BS_OWNERDRAW);
    histSelect_ = make(HistSelect, WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL);
    path_ = make(Path, WC_EDITW, L"", ES_READONLY | ES_AUTOHSCROLL | WS_VISIBLE);
    table_ = make(Images, WC_LISTVIEWW, L"", LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_SINGLESEL);
    if (!refresh_ || !close_ || !copy_ || !all_ || !recentButton_ || !beginEdit_ || !prevHist_ || !nextHist_ ||
        !histSelect_ || !path_ || !table_) return false;
    for (const auto button : {refresh_, close_, copy_, all_, recentButton_, prevHist_, nextHist_}) {
        theme::trackButton(button);
    }
    SendMessageW(beginEdit_, EM_SETLIMITTEXT, 10, 0);
    ListView_SetExtendedListViewStyle(table_, LVS_EX_DOUBLEBUFFER | LVS_EX_FULLROWSELECT);
    auto header = ListView_GetHeader(table_);
    if (header) SetWindowSubclass(header, listHeaderPaint, 1, 0);
    const wchar_t* names[]{L"Image", L"Max Force (eV/Å)", L"Energy (eV)", L"Rel. Energy (eV)"};
    for (int i = 0; i < static_cast<int>(std::size(names)); ++i) {
        LVCOLUMNW column{};
        column.mask = LVCF_FMT | LVCF_TEXT | LVCF_WIDTH;
        column.fmt = i == 0 ? LVCFMT_LEFT : LVCFMT_RIGHT;
        column.pszText = const_cast<wchar_t*>(names[i]);
        ListView_InsertColumn(table_, i, &column);
    }
    fonts_ = std::make_unique<Fonts>();
    setFonts();
    theme::styleDialog(window_, WM_INITDIALOG, 0);
    decorateWindow(window_, false);
    return true;
}

void VaspWindow::setFonts() {
    if (!fonts_) return;
    fonts_->load(dpi_);
    for (const auto control : {refresh_, close_, copy_, all_, recentButton_, beginEdit_, table_,
                               ListView_GetHeader(table_)}) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(fonts_->get(Font::Body, L"作业")), TRUE);
    }
    for (const auto control : {path_, prevHist_, nextHist_, histSelect_}) {
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(fonts_->get(Font::Detail, L"作业")), TRUE);
    }
    SendMessageW(histSelect_, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), scaled(20, dpi_));
    SendMessageW(path_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(0, 0));
}

bool VaspWindow::neb() const {
    return data_.kind == VaspKind::NebTool || data_.kind == VaspKind::NebOutcar ||
           (!history_.empty() && data_.kind != VaspKind::Ionic);
}

const std::vector<VaspPoint>& VaspWindow::activeNebPoints() const {
    if (!history_.empty() && historyIndex_ < history_.size()) return history_[historyIndex_].points;
    return data_.points;
}

void VaspWindow::selectHistory(size_t index) {
    if (history_.empty()) return;
    historyIndex_ = std::min(index, history_.size() - 1);
    feedback_.clear();
    hover_.reset();
    update();
}

void VaspWindow::syncHistoryCombo() {
    if (!histSelect_ || !prevHist_ || !nextHist_) return;
    if (history_.empty()) {
        SendMessageW(histSelect_, CB_RESETCONTENT, 0, 0);
        EnableWindow(prevHist_, FALSE);
        EnableWindow(nextHist_, FALSE);
        return;
    }
    if (historyIndex_ >= history_.size()) historyIndex_ = history_.size() - 1;
    SendMessageW(histSelect_, WM_SETREDRAW, FALSE, 0);
    SendMessageW(histSelect_, CB_RESETCONTENT, 0, 0);
    for (size_t i = history_.size(); i > 0; --i) {
        const size_t idx = i - 1;
        auto label = nebStampText(history_[idx].timestamp);
        if (idx + 1 == history_.size()) {
            label += L" (最新)";
        } else {
            label += L" [" + std::to_wstring(idx + 1) + L"/" + std::to_wstring(history_.size()) + L"]";
        }
        SendMessageW(histSelect_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
    }
    const auto cbIdx = static_cast<WPARAM>((history_.size() - 1) - historyIndex_);
    SendMessageW(histSelect_, CB_SETCURSEL, cbIdx, 0);
    SendMessageW(histSelect_, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(histSelect_, nullptr, TRUE);
    EnableWindow(prevHist_, historyIndex_ > 0);
    EnableWindow(nextHist_, historyIndex_ + 1 < history_.size());
}

std::span<const VaspPoint> VaspWindow::visiblePoints() const {
    return neb() ? std::span<const VaspPoint>(activeNebPoints()) : vaspSteps(data_.points, begin_, recent_);
}

RECT VaspWindow::chartCard(int chart) const {
    const int top = 188 + chart * (chartHeight_ + 8);
    return {14, top, width_ - 14, top + chartHeight_};
}

RECT VaspWindow::chartPlot(int chart) const {
    const auto card = chartCard(chart);
    const int leftPad = width_ < 500 ? 64 : 80;
    const int topPad = chartHeight_ < 130 ? 24 : 34;
    const int bottomPad = chartHeight_ < 130 ? 20 : 28;
    return {card.left + leftPad, card.top + topPad, card.right - 14, card.bottom - bottomPad};
}

void VaspWindow::layout() {
    if (!table_) return;
    RECT area{};
    GetClientRect(window_, &area);
    width_ = logical(area.right, dpi_);
    height_ = logical(area.bottom, dpi_);
    if (!decorateWindow(window_, false)) {
        const int arc = scaled(16, dpi_);
        if (const auto region = CreateRoundRectRgn(0, 0, area.right + 1, area.bottom + 1, arc, arc)) {
            if (!SetWindowRgn(window_, region, TRUE)) DeleteObject(region);
        }
    }
    const bool isNeb = neb();
    const bool showHist = isNeb && !history_.empty();
    chartHeight_ = std::max(56, (height_ - 188 - 12 - 8) / 2);
    const auto place = [&](HWND control, int x, int y, int w, int h, bool visible = true) {
        SetWindowPos(control, nullptr, scaled(x, dpi_), scaled(y, dpi_), scaled(std::max(0, w), dpi_),
                     scaled(std::max(0, h), dpi_), SWP_NOZORDER | SWP_NOACTIVATE |
                                                    (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
    };
    const bool ionic = data_.kind == VaspKind::Ionic && !isNeb;
    place(refresh_, width_ - 78, 8, 28, 26);
    place(close_, width_ - 44, 8, 28, 26);
    place(path_, 76, 78, width_ - 100, 18);
    place(all_, 14, 138, 72, 26, ionic);
    place(recentButton_, 90, 138, 76, 26, ionic);
    place(beginEdit_, 216, 142, 46, 18, ionic);
    place(prevHist_, 14, 138, 26, 26, showHist);
    place(histSelect_, 44, 138, std::max(80, width_ - 170), 220, showHist);
    place(nextHist_, width_ - 122, 138, 26, 26, showHist);
    place(copy_, width_ - 90, 138, 76, 26);
    const int tableTop = 188;
    place(table_, 14, tableTop, width_ - 28, std::max(0, height_ - tableTop - 12), isNeb);
    if (isNeb) {
        const int inner = std::max(0, width_ - 30 - logical(GetSystemMetricsForDpi(SM_CXVSCROLL, dpi_), dpi_));
        const int image = inner / 7;
        const int value = (inner - image) / 3;
        const int widths[]{image, value, value, inner - image - 2 * value};
        for (int i = 0; i < static_cast<int>(std::size(widths)); ++i) {
            ListView_SetColumnWidth(table_, i, scaled(widths[i], dpi_));
        }
    }
}

void VaspWindow::cancel() {
    if (window_) KillTimer(window_, collectionTimer);
    if (stop_) SetEvent(stop_.get());
    if (worker_.joinable()) worker_.join();
    stop_.reset();
    ready_ = false;
}

void VaspWindow::collect() {
    // 空 HWND 的 SetTimer 会创建线程计时器，且不能覆盖仍需 join 的线程。
    if (!window_ || closing_ || worker_.joinable()) return;
    feedback_.clear();
    hover_.reset();
    if (demo_) {
        data_ = demoData(job_, demoSteps_, demoNebRefreshes_);
        if (job_.id == L"81642" || job_.id == L"27413") ++demoSteps_;
        else if (job_.id == L"81651" || job_.id == L"27427") {
            ++demoNebRefreshes_;
            if (!data_.points.empty()) {
                history_.push_back({std::time(nullptr), data_.kind,
                                    !data_.activeDir.empty() ? data_.activeDir : data_.workDir, data_.points});
                if (history_.size() > 50) {
                    history_.erase(history_.begin(), history_.begin() + static_cast<ptrdiff_t>(history_.size() - 50));
                }
                historyIndex_ = history_.size() - 1;
            }
        }
        update();
        return;
    }
    const auto script = vaspScript(job_);
    if (script.empty()) {
        data_ = {};
        data_.message = job_.pending() ? L"此排队作业尚未分配可单独查询的任务 ID。"
                                      : L"此作业缺少可查询的 Slurm ID。";
        update();
        return;
    }
    stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop_ || !SetTimer(window_, collectionTimer, 70, nullptr)) {
        stop_.reset();
        data_.message = L"无法启动后台采集。";
        update();
        return;
    }
    ready_ = false;
    data_.message.clear();
    try {
        worker_ = std::thread([this, script, server = server_, pending = job_.pending(), stop = stop_.get()] {
            try {
                SshSession session;
                auto reply = session.collect(server, script, stop, 60000);
                session.disconnect();
                if (!reply.stopped && WaitForSingleObject(stop, 0) != WAIT_OBJECT_0) {
                    if (reply.error.empty()) result_ = parseVasp(reply.output, pending);
                    else {
                        result_ = {};
                        result_.message = std::move(reply.error);
                    }
                }
            } catch (...) {
                result_ = {};
                try { result_.message = L"后台采集无法完成。"; } catch (...) {}
            }
            ready_.store(true, std::memory_order_release);
        });
    } catch (...) {
        cancel();
        data_.message = L"无法创建后台采集线程。";
    }
    update();
}

void VaspWindow::update() {
    if (!window_ || closing_) return;
    syncHistoryCombo();
    const bool isNeb = neb();
    const auto& pts = isNeb ? activeNebPoints() : data_.points;
    const auto& shownDir = !data_.activeDir.empty() ? data_.activeDir
                         : !data_.workDir.empty() ? data_.workDir
                         : (isNeb && !history_.empty() && historyIndex_ < history_.size())
                               ? history_[historyIndex_].workDir
                               : data_.workDir;
    SetWindowTextW(path_, shownDir.empty() ? L"—" : shownDir.c_str());
    EnableWindow(refresh_, !worker_.joinable());
    EnableWindow(copy_, !pts.empty());
    ListView_SetItemCountEx(table_, isNeb ? static_cast<int>(pts.size()) : 0, 0);
    layout();
    RedrawWindow(window_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void VaspWindow::copyData() {
    const bool isNeb = neb();
    const auto& pts = isNeb ? activeNebPoints() : data_.points;
    if (pts.empty()) return;
    std::wstring text = isNeb ? L"Image\tMax Force (eV/Å)\tEnergy (eV)\tRel. Energy (eV)\r\n"
                              : L"Step\tEnergy\tMaxForce\r\n";
    const auto cell = [](std::optional<double> value) { return value ? vaspNumber(value, 17) : L""; };
    for (const auto& point : pts) {
        if (isNeb) {
            text += std::to_wstring(point.index) + L"\t" + cell(point.force) + L"\t" + cell(point.energy) + L"\t" +
                    cell(point.relative) + L"\r\n";
        } else {
            text += std::to_wstring(point.index) + L"\t" + cell(point.energy) + L"\t" + cell(point.force) + L"\r\n";
        }
    }
    const auto bytes = (text.size() + 1) * sizeof(wchar_t);
    const auto memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool copied = false;
    if (memory) {
        if (auto* target = GlobalLock(memory)) {
            std::memcpy(target, text.c_str(), bytes);
            GlobalUnlock(memory);
            if (OpenClipboard(window_)) {
                copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
                CloseClipboard();
            }
        }
        if (!copied) GlobalFree(memory);
    }
    feedback_ = copied ? L"已复制全部数据。" : L"无法写入剪贴板，请重试。";
    InvalidateRect(window_, nullptr, FALSE);
}

void VaspWindow::mouseMove(POINT point) {
    if (!trackingMouse_) {
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, window_, 0};
        trackingMouse_ = TrackMouseEvent(&track) != FALSE;
    }
    if (neb()) {
        if (hover_) {
            hover_.reset();
            InvalidateRect(window_, nullptr, FALSE);
        }
        return;
    }
    point = {logical(point.x, dpi_), logical(point.y, dpi_)};
    const auto points = visiblePoints();
    std::optional<int> index;
    if (!points.empty()) {
        for (int chart = 0; chart < 2; ++chart) {
            const auto plot = chartPlot(chart);
            if (!PtInRect(&plot, point)) continue;
            const double target = points.front().index + (points.back().index - points.front().index) *
                                  (static_cast<double>(point.x - plot.left) / (plot.right - plot.left));
            auto nearest = std::lower_bound(points.begin(), points.end(), target,
                                            [](const auto& item, double value) { return item.index < value; });
            if (nearest == points.end() || (nearest != points.begin() &&
                target - (nearest - 1)->index <= nearest->index - target)) --nearest;
            index = nearest->index;
            break;
        }
    }
    if (hover_ != index) {
        hover_ = index;
        InvalidateRect(window_, nullptr, FALSE);
    }
}

LRESULT VaspWindow::message(UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: return createControls() ? 0 : -1;
    case WM_DESTROY:
        cancel();
        data_ = {};
        result_ = {};
        history_.clear();
        historyIndex_ = 0;
        feedback_.clear();
        trackingMouse_ = false;
        return 0;
    case WM_CLOSE: close(); return 0;
    case WM_APP + 30: {
        // 延后到激活消息返回后处理，避免递归进入 DestroyWindow。
        const HWND focus = GetForegroundWindow();
        if (!opening_ && !closing_ && docked_ && !pinned_ && IsWindowVisible(window_) &&
            focus != window_ && focus != ownerFlyout_ && !IsChild(window_, focus)) {
            if (ownerFlyout_ && IsWindowVisible(ownerFlyout_)) ShowWindow(ownerFlyout_, SW_HIDE);
            close();
        }
        return 0;
    }
    case WM_ACTIVATE:
        if (!closing_ && docked_ && !pinned_ && LOWORD(wp) == WA_INACTIVE && IsWindowVisible(window_)) {
            const auto next = reinterpret_cast<HWND>(lp);
            if (next && ownerFlyout_ && (next == ownerFlyout_ || IsChild(ownerFlyout_, next))) break;
            if (next && histSelect_) {
                COMBOBOXINFO info{};
                info.cbSize = sizeof(info);
                if (GetComboBoxInfo(histSelect_, &info) && (next == info.hwndList || next == info.hwndCombo)) break;
            }
            PostMessageW(window_, WM_APP + 30, 0, 0);
        }
        return 0;
    case WM_NCHITTEST: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        ScreenToClient(window_, &pt);
        if (pt.y >= 0 && pt.y < scaled(42, dpi_) &&
            ChildWindowFromPointEx(window_, pt, CWP_SKIPINVISIBLE) == window_) {
            return HTCAPTION;
        }
        break;
    }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) layout();
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    case WM_DPICHANGED: {
        dpi_ = HIWORD(wp);
        setFonts();
        const auto& rect = *reinterpret_cast<const RECT*>(lp);
        SetWindowPos(window_, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MONITORINFO monitor{};
        monitor.cbSize = sizeof(monitor);
        if (GetMonitorInfoW(MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST), &monitor)) {
            auto& size = *reinterpret_cast<MINMAXINFO*>(lp);
            size.ptMinTrackSize.x = std::min<LONG>(scaled(360, dpi_), monitor.rcWork.right - monitor.rcWork.left);
            size.ptMinTrackSize.y = std::min<LONG>(scaled(280, dpi_), monitor.rcWork.bottom - monitor.rcWork.top);
        }
        return 0;
    }
    case WM_SETTINGCHANGE:
    case WM_DWMCOLORIZATIONCOLORCHANGED:
        theme::styleDialog(window_, msg, lp);
        decorateWindow(window_, false);
        InvalidateRect(window_, nullptr, TRUE);
        return 0;
    case WM_CTLCOLORLISTBOX:
        return theme::dialogBackground(msg, wp, lp);
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
        const auto control = reinterpret_cast<HWND>(lp);
        if (control == path_ || control == beginEdit_) {
            const auto dc = reinterpret_cast<HDC>(wp);
            const auto bg = control == path_
                ? (theme::darkMode ? RGB(37, 40, 48) : RGB(246, 247, 249))
                : (theme::darkMode ? RGB(46, 50, 59) : RGB(255, 255, 255));
            SetTextColor(dc, theme::body);
            SetBkColor(dc, bg);
            SetBkMode(dc, OPAQUE);
            SetDCBrushColor(dc, bg);
            return reinterpret_cast<INT_PTR>(GetStockObject(DC_BRUSH));
        }
        return theme::dialogBackground(msg, wp, lp);
    }
    case WM_DRAWITEM:
        drawButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == Begin && HIWORD(wp) == EN_CHANGE) {
            wchar_t input[12]{};
            GetWindowTextW(beginEdit_, input, ARRAYSIZE(input));
            const auto parsed = integer(toUtf8(input));
            begin_ = std::max(1, parsed.value_or(input[0] ? INT_MAX : 1));
            hover_.reset();
        } else if (LOWORD(wp) == HistSelect && HIWORD(wp) == CBN_SELCHANGE) {
            const LRESULT sel = SendMessageW(histSelect_, CB_GETCURSEL, 0, 0);
            if (sel != CB_ERR && !history_.empty() && static_cast<size_t>(sel) < history_.size()) {
                selectHistory((history_.size() - 1) - static_cast<size_t>(sel));
            }
            return 0;
        } else if (HIWORD(wp) == BN_CLICKED) {
            if (LOWORD(wp) == Reload && !worker_.joinable()) collect();
            else if (LOWORD(wp) == Close) close();
            else if (LOWORD(wp) == Copy) copyData();
            else if (LOWORD(wp) == PrevHist) {
                if (historyIndex_ > 0) selectHistory(historyIndex_ - 1);
            } else if (LOWORD(wp) == NextHist) {
                if (historyIndex_ + 1 < history_.size()) selectHistory(historyIndex_ + 1);
            } else if (LOWORD(wp) == All || LOWORD(wp) == Recent) {
                recent_ = LOWORD(wp) == Recent;
                hover_.reset();
                InvalidateRect(all_, nullptr, FALSE);
                InvalidateRect(recentButton_, nullptr, FALSE);
            }
        }
        InvalidateRect(window_, nullptr, FALSE);
        return 0;
    case WM_NOTIFY: {
        const auto* notice = reinterpret_cast<const NMHDR*>(lp);
        if (!notice || !table_ || notice->hwndFrom != table_ || notice->code != LVN_GETDISPINFOW) break;
        auto& item = reinterpret_cast<NMLVDISPINFOW*>(lp)->item;
        const auto& pts = activeNebPoints();
        // 使用列表提供的缓冲区，避免回调重入后字符串指针失效。
        if (!(item.mask & LVIF_TEXT) || !item.pszText || item.pszText == LPSTR_TEXTCALLBACKW ||
            item.cchTextMax <= 0) return 0;
        item.pszText[0] = 0;
        if (item.iItem >= 0 && static_cast<size_t>(item.iItem) < pts.size()) {
            std::wstring cellText;
            const auto& point = pts[item.iItem];
            switch (item.iSubItem) {
            case 0: cellText = std::to_wstring(point.index); break;
            case 1: cellText = vaspNumber(point.force); break;
            case 2: cellText = vaspNumber(point.energy); break;
            case 3: cellText = vaspNumber(point.relative); break;
            default: cellText.clear(); break;
            }
            lstrcpynW(item.pszText, cellText.c_str(), item.cchTextMax);
        }
        return 0;
    }
    case WM_TIMER:
        if (wp == collectionTimer && ready_.load(std::memory_order_acquire)) {
            const auto oldDir = data_.activeDir;
            const auto oldTask = data_.taskCurrent;
            const auto oldKind = data_.kind;
            cancel();
            data_ = std::move(result_);
            if (oldKind != VaspKind::Unknown &&
                (oldDir != data_.activeDir || oldTask != data_.taskCurrent || oldKind != data_.kind)) {
                begin_ = 1;
                recent_ = false;
                SetWindowTextW(beginEdit_, L"1");
            }
            if ((data_.kind == VaspKind::NebTool || data_.kind == VaspKind::NebOutcar) && !data_.points.empty()) {
                NebHistoryEntry entry;
                entry.timestamp = std::time(nullptr);
                entry.kind = data_.kind;
                entry.workDir = !data_.activeDir.empty() ? data_.activeDir : data_.workDir;
                entry.points = data_.points;
                if (!demo_) appendNebHistory(nebHistoryPath(), server_.id, job_.id, entry);
                history_.push_back(std::move(entry));
                if (history_.size() > 50) {
                    history_.erase(history_.begin(), history_.begin() + static_cast<ptrdiff_t>(history_.size() - 50));
                }
                historyIndex_ = history_.size() - 1;
            }
            update();
        }
        return 0;
    case WM_MOUSEMOVE: mouseMove({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}); return 0;
    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (hover_) {
            hover_.reset();
            InvalidateRect(window_, nullptr, FALSE);
        }
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        const auto dc = BeginPaint(window_, &paint);
        RECT area{};
        GetClientRect(window_, &area);
        if (fonts_) draw(dc, area);
        EndPaint(window_, &paint);
        return 0;
    }
    case WM_PRINTCLIENT: {
        RECT area{};
        GetClientRect(window_, &area);
        if (fonts_) draw(reinterpret_cast<HDC>(wp), area);
        return 0;
    }
    }
    return DefWindowProcW(window_, msg, wp, lp);
}

} // namespace slurm
