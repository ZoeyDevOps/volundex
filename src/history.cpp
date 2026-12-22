// Scan history: one line per completed scan, so "is this folder growing?" is
// answerable without the user managing snapshot files by hand.
//
// Storage is deliberately boring: a tab-separated file at
//   %LOCALAPPDATA%\Volundex\history.tsv
// with the columns root, unix_time, size, allocated, files, folders. Tab and
// newline inside a path are escaped as \t and \n so a line is always one record.
// No database, no locking beyond append-with-share, no growth beyond a cap that
// is enforced by rewriting the file when it exceeds kMaxLines.
//
// The write can be switched off process-wide (history.h): VOLUNDEX_NO_HISTORY in
// the environment, or history_set_enabled(false) from a CLI flag. Reads are
// unaffected, and a disabled write creates neither the directory nor the file.
#include <windows.h>

#include "common.h"
#include "history.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace volundex {

namespace {

constexpr size_t kMaxLines = 5000;   // ~40 years of daily scans of one folder

std::atomic<bool> g_history_enabled{true};

// Read once: the environment is process-wide, and caching keeps a per-scan
// check from calling _wgetenv on every append.
bool env_disables_history() {
    static const bool disabled = [] {
        const wchar_t* raw = _wgetenv(L"VOLUNDEX_NO_HISTORY");
        if (!raw) return false;
        std::wstring v;
        for (const wchar_t* p = raw; *p; ++p) {
            wchar_t c = *p;
            if (c == L' ' || c == L'\t') continue;      // " 1 " from a wrapper script
            if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
            v += c;
        }
        return v == L"1" || v == L"true" || v == L"yes" || v == L"on";
    }();
    return disabled;
}


std::wstring history_dir() {
#if defined(_WIN32)
    const wchar_t* base = _wgetenv(L"LOCALAPPDATA");
    return base ? std::wstring(base) + L"\\Volundex" : std::wstring(L".");
#else
    return utf8_to_wide(linux_data_dir());
#endif
}

#if defined(_WIN32)
std::wstring history_file() { return history_dir() + L"\\history.tsv"; }
#else
std::wstring history_file() { return history_dir() + L"/history.tsv"; }
#endif

// Created only by the writer: a read (or a scan with history disabled) must
// leave no directory behind on disk.
#if defined(_WIN32)
void ensure_history_dir() { CreateDirectoryW(history_dir().c_str(), nullptr); }
#else
void ensure_history_dir() { linux_make_dirs(linux_data_dir()); }
#endif

std::string escape_field(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        // Backslash itself must be escaped, otherwise "C:\Users" would decode as
        // "C:Users" and every Windows path would stop matching.
        if (c == '\\') o += "\\\\";
        else if (c == '\t') o += "\\t";
        else if (c == '\n') o += "\\n";
        else if (c == '\r') {}          // drop CR: it cannot round-trip anyway
        else o += c;
    }
    return o;
}

std::string unescape_field(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == 't') { o += '\t'; ++i; }
            else if (n == 'n') { o += '\n'; ++i; }
            else if (n == '\\') { o += '\\'; ++i; }
            else { o += '\\'; }        // unknown escape: keep the backslash
        } else {
            o += s[i];
        }
    }
    return o;
}

bool same_root(const std::string& a, const std::string& b) {
#if !defined(_WIN32)
    return a == b;   // "/srv/Data" and "/srv/data" are two folders
#else
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
#endif
}

std::vector<std::string> read_lines(const std::wstring& path) {
    std::vector<std::string> lines;
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"rb");
    if (!f) return lines;
    std::string cur;
    char buf[8192];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) {
        for (size_t i = 0; i < got; ++i) {
            if (buf[i] == '\n') { lines.push_back(cur); cur.clear(); }
            else cur += buf[i];
        }
    }
    if (!cur.empty()) lines.push_back(cur);
    fclose(f);
    return lines;
}

} // namespace

void history_set_enabled(bool enabled) { g_history_enabled.store(enabled, std::memory_order_relaxed); }

bool history_enabled() {
    return g_history_enabled.load(std::memory_order_relaxed) && !env_disables_history();
}

std::string history_path_utf8() { return wide_to_utf8(history_file()); }

bool history_append(const std::string& root, int64_t ts, uint64_t size, uint64_t alloc,
                    uint64_t files, uint64_t dirs) {
    // Disabled everywhere by policy or by flag: touch nothing, and report
    // success - the scan itself worked, and a caller must not print an error
    // for a write that was deliberately switched off.
    if (!history_enabled()) return true;
    ensure_history_dir();
    const std::wstring path = history_file();
    std::vector<std::string> lines = read_lines(path);
    // Rewrite when the file is over the cap, dropping the oldest quarter.
    if (lines.size() >= kMaxLines) {
        const size_t drop = lines.size() / 4;
        lines.erase(lines.begin(), lines.begin() + (long)drop);
        FILE* f = nullptr;
        _wfopen_s(&f, path.c_str(), L"wb");
        if (!f) return false;
        for (const auto& l : lines) { fwrite(l.data(), 1, l.size(), f); fputc('\n', f); }
        fclose(f);
    }
    FILE* f = nullptr;
    _wfopen_s(&f, path.c_str(), L"ab");
    if (!f) return false;
    std::string line = escape_field(root);
    char nums[192];
    int n = snprintf(nums, sizeof nums, "\t%lld\t%llu\t%llu\t%llu\t%llu\n",
                     (long long)ts, (unsigned long long)size,
                     (unsigned long long)alloc, (unsigned long long)files,
                     (unsigned long long)dirs);
    // Build the record in a std::string rather than a fixed buffer: snprintf
    // returns the length it WANTED, so a root longer than the buffer made the
    // old fwrite() read past the array and write stack memory into history.tsv.
    if (n > 0) line.append(nums, (size_t)n);
    if (line.empty()) { fclose(f); return false; }
    fwrite(line.data(), 1, line.size(), f);
    fclose(f);
    return n > 0;
}

// JSON array of the most recent `limit` scans of `root`, oldest first so a chart
// reads left to right.
std::string history_json(const std::string& root, int limit) {
    std::vector<std::string> lines = read_lines(history_file());
    std::vector<std::string> keep;
    for (const auto& l : lines) {
        if (l.empty()) continue;
        size_t t1 = l.find('\t');
        if (t1 == std::string::npos) continue;
        if (!same_root(unescape_field(l.substr(0, t1)), root)) continue;
        keep.push_back(l);
    }
    if (limit > 0 && keep.size() > (size_t)limit)
        keep.erase(keep.begin(), keep.begin() + (long)(keep.size() - (size_t)limit));

    std::string out = "[";
    bool first = true;
    for (const auto& l : keep) {
        size_t p1 = l.find('\t');
        size_t p2 = l.find('\t', p1 + 1);
        size_t p3 = l.find('\t', p2 + 1);
        size_t p4 = l.find('\t', p3 + 1);
        size_t p5 = l.find('\t', p4 + 1);
        if (p5 == std::string::npos) continue;
        long long ts = atoll(l.c_str() + p1 + 1);
        unsigned long long size = strtoull(l.c_str() + p2 + 1, nullptr, 10);
        unsigned long long alloc = strtoull(l.c_str() + p3 + 1, nullptr, 10);
        unsigned long long files = strtoull(l.c_str() + p4 + 1, nullptr, 10);
        unsigned long long dirs = strtoull(l.c_str() + p5 + 1, nullptr, 10);
        out += first ? "" : ",";
        first = false;
        char buf[256];
        snprintf(buf, sizeof buf,
                 "{\"ts\":%lld,\"size\":%llu,\"allocated\":%llu,\"files\":%llu,\"folders\":%llu}",
                 ts, size, alloc, files, dirs);
        out += buf;
    }
    out += "]";
    return out;
}

// True when a history file exists and holds at least one record.
bool history_has_data() { return !read_lines(history_file()).empty(); }

// ---- points, chart and HTML (parity row 130) --------------------
std::vector<HistoryPoint> history_points(const std::string& root, int limit) {
    std::vector<std::string> lines = read_lines(history_file());
    std::vector<HistoryPoint> out;
    for (const auto& l : lines) {
        if (l.empty()) continue;
        size_t t1 = l.find('\t');
        if (t1 == std::string::npos) continue;
        if (!same_root(unescape_field(l.substr(0, t1)), root)) continue;
        size_t p1 = l.find('\t');
        size_t p2 = l.find('\t', p1 + 1);
        size_t p3 = l.find('\t', p2 + 1);
        size_t p4 = l.find('\t', p3 + 1);
        size_t p5 = l.find('\t', p4 + 1);
        if (p5 == std::string::npos) continue;
        HistoryPoint hp;
        hp.ts = atoll(l.c_str() + p1 + 1);
        hp.size = strtoull(l.c_str() + p2 + 1, nullptr, 10);
        hp.alloc = strtoull(l.c_str() + p3 + 1, nullptr, 10);
        hp.files = strtoull(l.c_str() + p4 + 1, nullptr, 10);
        hp.dirs = strtoull(l.c_str() + p5 + 1, nullptr, 10);
        out.push_back(hp);
    }
    if (limit > 0 && out.size() > (size_t)limit)
        out.erase(out.begin(), out.begin() + (long)(out.size() - (size_t)limit));
    return out;
}

namespace {

std::string hx_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&#39;"; break;
            default: o.push_back(c); break;
        }
    }
    return o;
}

std::string hx_time(int64_t ts, const char* fmt) {
    char b[64] = {0};
    time_t t = (time_t)ts;
    struct tm tmv {};
    if (localtime_s(&tmv, &t) == 0) strftime(b, sizeof b, fmt, &tmv);
    return b;
}

} // namespace

std::string history_svg(const std::string& root, const std::vector<HistoryPoint>& points) {
    const double W = 920, H = 330;
    const double L = 82, R = 24, T = 30, B = 58;
    const double pw = W - L - R, ph = H - T - B;
    uint64_t maxv = 0;
    for (const HistoryPoint& p : points) {
        maxv = std::max(maxv, p.size);
        maxv = std::max(maxv, p.alloc);
    }
    if (maxv == 0) maxv = 1;
    uint64_t scale_max = maxv;
    {   // a little headroom so the top point never touches the frame
        const double head = (double)maxv * 1.08;
        scale_max = (uint64_t)head + 1;
    }
    const auto x_of = [&](size_t i) -> double {
        if (points.size() <= 1) return L + pw / 2.0;
        return L + pw * (double)i / (double)(points.size() - 1);
    };
    const auto y_of = [&](uint64_t v) -> double {
        return T + ph - ph * ((double)v / (double)scale_max);
    };
    std::string o;
    o.reserve(4096 + points.size() * 96);
    o += "<svg xmlns=\"http://www.w3.org/2000/svg\" id=\"history-chart\" viewBox=\"0 0 920 330\" "
         "role=\"img\" aria-label=\"Size history for ";
    o += hx_esc(root);
    o += "\" style=\"background:#0f1216;color:#dfe6ee;font:12px system-ui,sans-serif\">";
    o += "<text x=\"" + std::to_string((int)L) + "\" y=\"18\" fill=\"#dfe6ee\" font-size=\"13\" "
         "font-weight=\"600\">Size history - " + hx_esc(root) + "</text>";
    // Grid lines + y labels (5 horizontal rules).
    for (int g = 0; g <= 4; ++g) {
        const uint64_t v = (uint64_t)((double)scale_max * (4 - g) / 4.0);
        const double y = T + ph * g / 4.0;
        char yb[32];
        snprintf(yb, sizeof yb, "%.1f", y);
        o += "<line class=\"grid\" x1=\"" + std::to_string((int)L) + "\" y1=\"" + yb +
             "\" x2=\"" + std::to_string((int)(W - R)) + "\" y2=\"" + yb +
             "\" stroke=\"#263039\" stroke-width=\"1\"/>";
        o += "<text x=\"" + std::to_string((int)(L - 8)) + "\" y=\"" + std::to_string((int)(y + 4)) +
             "\" text-anchor=\"end\" fill=\"#8b98a6\">" + hx_esc(human_bytes(v)) + "</text>";
    }
    // X labels: first, middle, last.
    if (!points.empty()) {
        for (size_t k : {size_t{0}, points.size() / 2, points.size() - 1}) {
            if (k == 0 || k == points.size() / 2 || k == points.size() - 1) {
                if (k == points.size() / 2 && points.size() < 3) continue;
                const double x = x_of(k);
                o += "<text x=\"" + std::to_string((int)x) + "\" y=\"" +
                     std::to_string((int)(T + ph + 20)) +
                     "\" text-anchor=\"middle\" fill=\"#8b98a6\">" +
                     hx_esc(hx_time(points[k].ts, "%Y-%m-%d %H:%M")) + "</text>";
                if (k == 0 && points.size() == 1) break;
                if (k == points.size() - 1) break;
            }
        }
    }
    auto series = [&](bool alloc) {
        std::string pts;
        for (size_t i = 0; i < points.size(); ++i) {
            char b[64];
            snprintf(b, sizeof b, "%.1f,%.1f", x_of(i),
                     y_of(alloc ? points[i].alloc : points[i].size));
            if (i) pts += ' ';
            pts += b;
        }
        return pts;
    };
    if (!points.empty()) {
        if (points.size() >= 2) {
            o += "<polyline class=\"series size\" fill=\"none\" stroke=\"#4f8cff\" stroke-width=\"2\" points=\"" +
                 series(false) + "\"/>";
            bool any_alloc = false;
            for (const HistoryPoint& p : points) any_alloc = any_alloc || p.alloc != 0;
            if (any_alloc)
                o += "<polyline class=\"series alloc\" fill=\"none\" stroke=\"#39c5a3\" "
                     "stroke-width=\"2\" stroke-dasharray=\"5 4\" points=\"" + series(true) + "\"/>";
        }
        for (size_t i = 0; i < points.size(); ++i) {
            char b[80];
            snprintf(b, sizeof b, "%.1f,%.1f", x_of(i), y_of(points[i].size));
            o += "<circle class=\"point\" cx=\"" + std::to_string((int)x_of(i)) + "\" cy=\"" +
                 std::to_string((int)y_of(points[i].size)) + "\" r=\"3.5\" fill=\"#4f8cff\">"
                 "<title>" + hx_esc(hx_time(points[i].ts, "%Y-%m-%d %H:%M")) + " - " +
                 hx_esc(human_bytes(points[i].size)) + " (" +
                 std::to_string((unsigned long long)points[i].files) + " files)</title></circle>";
            (void)b;
        }
    }
    // Legend.
    o += "<line x1=\"" + std::to_string((int)(W - 190)) + "\" y1=\"14\" x2=\"" +
         std::to_string((int)(W - 168)) + "\" y2=\"14\" stroke=\"#4f8cff\" stroke-width=\"2\"/>"
         "<text x=\"" + std::to_string((int)(W - 162)) + "\" y=\"18\" fill=\"#8b98a6\">size</text>";
    o += "<line x1=\"" + std::to_string((int)(W - 118)) + "\" y1=\"14\" x2=\"" +
         std::to_string((int)(W - 96)) + "\" y2=\"14\" stroke=\"#39c5a3\" stroke-width=\"2\" "
         "stroke-dasharray=\"5 4\"/><text x=\"" + std::to_string((int)(W - 90)) +
         "\" y=\"18\" fill=\"#8b98a6\">on disk</text>";
    o += "</svg>";
    return o;
}

std::string history_html(const std::string& root, const std::vector<HistoryPoint>& points) {
    std::string o;
    o.reserve(2048 + points.size() * 128);
    o += "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">";
    o += "<title>Volundex history - " + hx_esc(root) + "</title>";
    o += "<style>body{margin:0;padding:24px;background:#0f1216;color:#dfe6ee;"
         "font:13px/1.5 system-ui,Segoe UI,sans-serif}svg{max-width:100%;height:auto}"
         "table{border-collapse:collapse;margin-top:18px}th,td{padding:4px 12px;"
         "border-bottom:1px solid #1e262f;text-align:left}th{color:#8b98a6}"
         "td.n{text-align:right;font-variant-numeric:tabular-nums}</style></head><body>";
    o += "<h1>Size history</h1><div>" + hx_esc(root) + "</div>";
    o += history_svg(root, points);
    o += "<table><thead><tr><th>When</th><th>Size</th><th>On disk</th><th>Files</th>"
         "<th>Folders</th></tr></thead><tbody>";
    for (const HistoryPoint& p : points) {
        o += "<tr><td>" + hx_esc(hx_time(p.ts, "%Y-%m-%d %H:%M")) + "</td><td class=\"n\">" +
             hx_esc(human_bytes(p.size)) + "</td><td class=\"n\">" + hx_esc(human_bytes(p.alloc)) +
             "</td><td class=\"n\">" + std::to_string((unsigned long long)p.files) +
             "</td><td class=\"n\">" + std::to_string((unsigned long long)p.dirs) +
             "</td></tr>";
    }
    o += "</tbody></table></body></html>";
    return o;
}

bool history_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    std::vector<HistoryPoint> pts;
    pts.push_back({1700000000, 1000, 1024, 2, 1});
    pts.push_back({1700086400, 3000, 3072, 5, 2});
    pts.push_back({1700172800, 2500, 2560, 4, 2});
    const std::string svg = history_svg("C:\\data", pts);
    check("history/svg-chart",
          svg.rfind("<svg", 0) == 0 && svg.find("</svg>") != std::string::npos &&
              svg.find("polyline") != std::string::npos && svg.find("class=\"grid\"") != std::string::npos &&
              svg.find("<circle") != std::string::npos && svg.find("Size history") != std::string::npos,
          "bytes=" + std::to_string(svg.size()));
    check("history/svg-series-labels",
          svg.find("size") != std::string::npos && svg.find("on disk") != std::string::npos &&
              svg.find("C:\\data") != std::string::npos);
    const std::string html = history_html("C:\\x<y", pts);
    check("history/html-chart",
          html.find("<!doctype html>") == 0 && html.find("<svg") != std::string::npos &&
              html.find("C:\\x&lt;y") != std::string::npos && html.find("<table") != std::string::npos);
    const std::string single = history_svg("C:\\solo", {{1700000000, 10, 10, 1, 0}});
    check("history/svg-single-point",
          single.find("<circle") != std::string::npos && single.find("<polyline") == std::string::npos);
    return ok;
}

} // namespace volundex
