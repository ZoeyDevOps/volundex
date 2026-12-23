// Volundex - HTTP API implementation
// SPDX-License-Identifier: Apache-2.0
#include "api.h"
#include "api_delete.h"
#include "assets.h"
#include "audit.h"
#include "content.h"
#include "volundex_version.h"
#include "eventlog.h"
#include "history.h"
#include "http.h"
#include "metadata.h"
#include "profile.h"
#include "query.h"
#include "report.h"
#include "snapshot.h"
#include "zip.h"
#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#endif

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace volundex {

// Implemented in query.cpp (declared here because query.h carries only the
// stable query contract): the content-search sweep state of the calling
// thread - the counters find_by_query resets at entry and the exhausted
// latch. Returns true when the last sweep on this thread did content work,
// which is when the counters are meaningful.
bool query_content_budget_state(bool& exhausted, uint64_t& bytes_read, uint64_t& files_opened);

bool is_snapshot_name(const std::string& path) {
    static const char ext[] = ".volundex";       // the length follows the name
    constexpr size_t k = sizeof ext - 1;
    if (path.size() < k) return false;
    const size_t base = path.size() - k;
    for (size_t i = 0; i < k; ++i) {
        char c = path[base + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != ext[i]) return false;
    }
    return true;
}

namespace {

// ------------------------------------------------------- request body parsing
// The only JSON client is Volundex's own UI, so a full parser is not worth the
// code; these helpers find a top-level key and decode the small value shapes
// we accept. Anything malformed falls back to a default and is rejected later
// by normalise_target().
std::string jstr(const std::string& b, const std::string& key, const std::string& def = {}) {
    std::string needle = "\"" + key + "\"";
    size_t p = b.find(needle);
    if (p == std::string::npos) return def;
    p = b.find(':', p + needle.size());
    if (p == std::string::npos) return def;
    ++p;
    while (p < b.size() && (b[p] == ' ' || b[p] == '\t')) ++p;
    if (p >= b.size() || b[p] != '"') return def;
    ++p;
    std::string out;
    while (p < b.size() && b[p] != '"') {
        if (b[p] == '\\' && p + 1 < b.size()) {
            char c = b[p + 1];
            if (c == 'u' && p + 5 < b.size()) {
                unsigned code = (unsigned)strtoul(b.substr(p + 2, 4).c_str(), nullptr, 16);
                std::wstring w(1, (wchar_t)code);
                out += wide_to_utf8(w);
                p += 4;
            } else if (c == '\\' || c == '"' || c == '/') {
                out.push_back(c);
            } else {
                // Windows paths arrive with single backslashes; keep them intact
                // rather than silently swallowing the separator.
                out.push_back('\\');
                out.push_back(c);
            }
            p += 2;
        } else {
            out.push_back(b[p++]);
        }
    }
    return out;
}

long long jint(const std::string& b, const std::string& key, long long def = 0) {
    std::string needle = "\"" + key + "\"";
    size_t p = b.find(needle);
    if (p == std::string::npos) return def;
    p = b.find(':', p + needle.size());
    if (p == std::string::npos) return def;
    return strtoll(b.c_str() + p + 1, nullptr, 10);
}

bool jbool(const std::string& b, const std::string& key, bool def = false) {
    std::string needle = "\"" + key + "\"";
    size_t p = b.find(needle);
    if (p == std::string::npos) return def;
    p = b.find(':', p + needle.size());
    if (p == std::string::npos) return def;
    size_t q = b.find_first_not_of(" \t", p + 1);
    if (q == std::string::npos) return def;
    return b.compare(q, 4, "true") == 0;
}

std::vector<std::string> jarr(const std::string& b, const std::string& key) {
    std::vector<std::string> out;
    std::string needle = "\"" + key + "\"";
    size_t p = b.find(needle);
    if (p == std::string::npos) return out;
    p = b.find('[', p + needle.size());
    if (p == std::string::npos) return out;
    size_t e = b.find(']', p);
    if (e == std::string::npos) return out;
    std::string inner = b.substr(p + 1, e - p - 1);
    size_t i = 0;
    while (i < inner.size()) {
        size_t q1 = inner.find('"', i);
        if (q1 == std::string::npos) break;
        size_t q2 = q1 + 1;
        while (q2 < inner.size() && inner[q2] != '"') { if (inner[q2] == '\\') ++q2; ++q2; }
        if (q2 >= inner.size()) break;
        out.push_back(inner.substr(q1 + 1, q2 - q1 - 1));
        i = q2 + 1;
    }
    return out;
}

// Type-aware checks for request fields whose wrong type used to be silently
// replaced by a default and drop a filter. We only inspect the first
// occurrence of the key, matching the lightweight style of jstr/jint/jbool.
enum class JType { Invalid, String, Number, Bool, Null, Array, Object };

bool json_value_pos(const std::string& b, const std::string& key, size_t& vpos) {
    std::string needle = "\"" + key + "\"";
    size_t p = b.find(needle);
    if (p == std::string::npos) return false;
    p = b.find(':', p + needle.size());
    if (p == std::string::npos) return false;
    ++p;
    while (p < b.size() && (b[p] == ' ' || b[p] == '\t' || b[p] == '\r' || b[p] == '\n')) ++p;
    vpos = p;
    return true;
}

JType json_type_at(const std::string& b, size_t p) {
    if (p >= b.size()) return JType::Invalid;
    const char c = b[p];
    if (c == '"') return JType::String;
    if (c == '[') return JType::Array;
    if (c == '{') return JType::Object;
    if (c == 't' || c == 'f') return JType::Bool;
    if (c == 'n') return JType::Null;
    if (c == '-' || (c >= '0' && c <= '9')) return JType::Number;
    return JType::Invalid;
}

bool json_parse_string_at(const std::string& b, size_t& p, std::string& out) {
    if (p >= b.size() || b[p] != '"') return false;
    ++p;
    out.clear();
    while (p < b.size() && b[p] != '"') {
        if (b[p] == '\\' && p + 1 < b.size()) {
            const char c = b[p + 1];
            if (c == 'u' && p + 5 < b.size()) {
                const unsigned code =
                    (unsigned)strtoul(b.substr(p + 2, 4).c_str(), nullptr, 16);
                const std::wstring w(1, (wchar_t)code);
                out += wide_to_utf8(w);
                p += 6;
            } else if (c == '\\' || c == '"' || c == '/') {
                out.push_back(c);
                p += 2;
            } else {
                // Windows paths can arrive with single backslashes; keep them.
                out.push_back('\\');
                out.push_back(c);
                p += 2;
            }
        } else {
            out.push_back(b[p++]);
        }
    }
    if (p >= b.size() || b[p] != '"') return false;
    ++p;
    return true;
}

// Strict JSON array of strings starting at '['. A trailing comma, a non-string
// element or unterminated string is malformed and returns false.
bool json_string_array_at(const std::string& b, size_t p, std::vector<std::string>& out) {
    out.clear();
    if (p >= b.size() || b[p] != '[') return false;
    ++p;
    auto skip_ws = [&]() {
        while (p < b.size() && (b[p] == ' ' || b[p] == '\t' || b[p] == '\r' || b[p] == '\n')) ++p;
    };
    skip_ws();
    if (p < b.size() && b[p] == ']') return true;
    for (;;) {
        skip_ws();
        std::string s;
        if (!json_parse_string_at(b, p, s)) return false;
        out.push_back(std::move(s));
        skip_ws();
        if (p >= b.size()) return false;
        if (b[p] == ',') { ++p; continue; }
        if (b[p] == ']') { ++p; return true; }
        return false;
    }
}

// Strict base-10 node id: non-empty ASCII digits and <= UINT32_MAX.
bool parse_node_id(const std::string& s, uint32_t& out) {
    if (s.empty()) return false;
    uint64_t v = 0;
    for (char ch : s) {
        if (ch < '0' || ch > '9') return false;
        const uint64_t d = (uint64_t)(ch - '0');
        if (v > (4294967295ull - d) / 10) return false;
        v = v * 10 + d;
    }
    out = (uint32_t)v;
    return true;
}

std::vector<std::string> split_path(const std::string& s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find('/', i);
        std::string part = s.substr(i, j == std::string::npos ? std::string::npos : j - i);
        if (!part.empty()) out.push_back(part);
        if (j == std::string::npos) break;
        i = j + 1;
    }
    return out;
}

void send_json(Response& r, const Json& j, int status = 200) {
    r.status = status;
    r.content_type = "application/json; charset=utf-8";
    r.body = j.out;
}

// Bounded, non-absolute error detail: error bodies are built
// partly from unvalidated request data, and they used to echo a 40 KB path
// verbatim and resolved absolute paths that leaked the server's cwd. What a
// 4xx body may carry is a short, sanitised basename of the caller's own input
// - enough to identify the offender, never enough to amplify it or to disclose
// where the server runs.
std::string sanitize_text(const std::string& raw, size_t cap = 64) {
    std::string out;
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\') out.push_back('_');
        else out.push_back((char)c);
    }
    if (out.size() > cap) out = out.substr(0, cap) + "...";
    return out;
}

std::string error_detail(const std::string& raw, size_t cap = 64) {
    const size_t s = raw.find_last_of(VOLUNDEX_SEPS);
    std::string leaf = s == std::string::npos ? raw : raw.substr(s + 1);
    std::string out = sanitize_text(leaf, cap);
    if (out.empty()) out = "(no name)";
    return out;
}

// One ceiling for every message that reaches an error body, wherever the text
// came from: no single field can turn a 400 into a response-amplification
// primitive (a 40 KB path came back as a 40 KB body).
std::string cap_message(const std::string& msg, size_t cap = 240) {
    if (msg.size() <= cap) return msg;
    return msg.substr(0, cap) + "...";
}

void fail(Response& r, int status, const std::string& msg) {
    Json j;
    j.obj().key("error").v(cap_message(msg)).end_obj();
    send_json(r, j, status);
}

// Case folding for /search. ASCII-only, which is exactly what towlower() maps in
// the default "C" locale this process never leaves (nothing calls setlocale),
// but without a library call per character.
static inline wchar_t fold_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}

// Does the pre-folded needle occur in a name that lives in the interned UTF-16
// blob? Same answer as icontains_w(hay, needle) did with towlower on both sides,
// but it reads the blob in place: no std::wstring per node, which is what made
// a 3.38 M-node miss cost ~430 ms.
static bool icontains_blob(const wchar_t* hay, size_t hay_len,
                           const wchar_t* needle, size_t needle_len) {
    if (needle_len == 0) return true;
    if (needle_len > hay_len) return false;
    const wchar_t first = needle[0];
    const size_t last = hay_len - needle_len;
    for (size_t i = 0; i <= last; ++i) {
        if (fold_w(hay[i]) != first) continue;   // the common case, one compare
        size_t j = 1;
        while (j < needle_len && fold_w(hay[i + j]) == needle[j]) ++j;
        if (j == needle_len) return true;
    }
    return false;
}

// Data directory: every path-taking endpoint resolves against
// exactly one directory, so the API cannot be turned into an arbitrary-path
// file write. `data_dir` is the base (usually ...\Volundex); snapshots live in
// its "snapshots" subdirectory, history in "history.tsv" and schedules in
// "tasks\*.json". Overridable by an explicit --data-dir (passed through
// register_api) or VOLUNDEX_DATA_DIR for service configurations, where the
// default LOCALAPPDATA of a service account is otherwise hard to find.
// (The user-facing flag does not exist yet: `volundex --data-dir` answers
// "unknown option"; only the VOLUNDEX_DATA_DIR variable and the internal
// register_api argument select the directory.)
//
// Base data directory (usually ...\Volundex) without creating it: explicit
// --data-dir wins, then VOLUNDEX_DATA_DIR, then %LOCALAPPDATA%\Volundex. Shared by
// snapshot_dir() and the read-only history/schedules routes so every endpoint
// resolves against the same directory.
std::string data_root_dir(const std::string& data_dir) {
    std::wstring base;
    if (!data_dir.empty()) {
        base = utf8_to_wide(data_dir);
    } else if (const wchar_t* env = _wgetenv(L"VOLUNDEX_DATA_DIR"); env && *env) {
        base = env;
    } else {
#if defined(_WIN32)
        const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
        base = local ? std::wstring(local) : std::wstring(L".");
        base += L"\\Volundex";
#else
        base = utf8_to_wide(linux_data_dir());
#endif
    }
    while (base.size() > 1 && VOLUNDEX_IS_SEP(base.back())) base.pop_back();
    return wide_to_utf8(base);
}

std::string snapshot_dir(const std::string& data_dir) {
    std::wstring d = utf8_to_wide(data_root_dir(data_dir));
    if (!d.empty() && d.back() != VOLUNDEX_WSEP) d += VOLUNDEX_WSEP;
    d += L"snapshots";
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(d), ec);
#else
    linux_make_dirs(wide_to_utf8(d));
#endif
    return wide_to_utf8(d);
}

// ---- read-only history store (history.tsv) and saved schedules (tasks\*.json)
// Both readers are tolerant by design: the files are optional local state, so a
// missing file/directory or a malformed line yields an empty list instead of an
// error, and nothing here writes or invokes a scheduler.

struct HistoryRow {
    int64_t ts = 0;
    std::string path;
    uint64_t bytes = 0;
    uint64_t allocated = 0;
    uint64_t files = 0;
    uint64_t folders = 0;
};

std::string unescape_history_field(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char n = s[i + 1];
            if (n == 't') { o += '\t'; ++i; }
            else if (n == 'n') { o += '\n'; ++i; }
            else if (n == '\\') { o += '\\'; ++i; }
            else o += '\\';
        } else {
            o += s[i];
        }
    }
    return o;
}

bool parse_history_i64(const std::string& line, size_t a, size_t b, long long& out) {
    if (b <= a || b - a > 24) return false;
    const std::string t = line.substr(a, b - a);
    char* end = nullptr;
    errno = 0;
    const long long v = strtoll(t.c_str(), &end, 10);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

bool parse_history_u64(const std::string& line, size_t a, size_t b, unsigned long long& out) {
    if (b <= a || b - a > 24) return false;
    const std::string t = line.substr(a, b - a);
    if (t[0] == '-') return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long v = strtoull(t.c_str(), &end, 10);
    if (errno != 0 || end == t.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

std::vector<HistoryRow> read_history_rows(const std::string& data_root) {
    std::vector<HistoryRow> rows;
    FILE* f = nullptr;
    _wfopen_s(&f, utf8_to_wide(data_root + VOLUNDEX_SEP "history.tsv").c_str(), L"rb");
    if (!f) return rows;
    std::string content;
    char buf[8192];
    size_t got = 0;
    constexpr size_t kMaxHistoryBytes = 64u << 20;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) {
        content.append(buf, got);
        if (content.size() > kMaxHistoryBytes) break;
    }
    fclose(f);
    size_t pos = 0;
    while (pos < content.size()) {
        size_t nl = content.find('\n', pos);
        if (nl == std::string::npos) nl = content.size();
        std::string line = content.substr(pos, nl - pos);
        pos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const size_t p1 = line.find('\t');
        if (p1 == std::string::npos) continue;
        const size_t p2 = line.find('\t', p1 + 1);
        if (p2 == std::string::npos) continue;
        const size_t p3 = line.find('\t', p2 + 1);
        if (p3 == std::string::npos) continue;
        const size_t p4 = line.find('\t', p3 + 1);
        if (p4 == std::string::npos) continue;
        const size_t p5 = line.find('\t', p4 + 1);
        if (p5 == std::string::npos) continue;
        size_t pend = line.find('\t', p5 + 1);
        if (pend == std::string::npos) pend = line.size();
        HistoryRow r;
        long long ts = 0;
        unsigned long long bytes = 0, alloc = 0, files = 0, folders = 0;
        if (!parse_history_i64(line, p1 + 1, p2, ts)) continue;
        if (!parse_history_u64(line, p2 + 1, p3, bytes)) continue;
        if (!parse_history_u64(line, p3 + 1, p4, alloc)) continue;
        if (!parse_history_u64(line, p4 + 1, p5, files)) continue;
        if (!parse_history_u64(line, p5 + 1, pend, folders)) continue;
        r.ts = (int64_t)ts;
        r.path = unescape_history_field(line.substr(0, p1));
        r.bytes = (uint64_t)bytes;
        r.allocated = (uint64_t)alloc;
        r.files = (uint64_t)files;
        r.folders = (uint64_t)folders;
        rows.push_back(std::move(r));
    }
    return rows;
}

std::string iso_utc_time(int64_t ts) {
    time_t t = (time_t)ts;
    struct tm tmv {};
    if (gmtime_s(&tmv, &t) != 0) return {};
    char b[32] = {0};
    if (strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tmv) == 0) return {};
    return b;
}

bool has_json_ext(const std::string& p) {
    if (p.size() < 5) return false;
    const size_t base = p.size() - 5;
    static const char ext[6] = ".json";
    for (size_t i = 0; i < 5; ++i) {
        char c = p[base + i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != ext[i]) return false;
    }
    return true;
}

bool read_text_bounded(const std::string& path, std::string& out, size_t cap) {
    out.clear();
    FILE* f = nullptr;
    _wfopen_s(&f, utf8_to_wide(path).c_str(), L"rb");
    if (!f) return false;
    char buf[4096];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) {
        out.append(buf, got);
        if (out.size() > cap) {
            fclose(f);
            out.clear();
            return false;
        }
    }
    fclose(f);
    return true;
}

struct ScheduleRow {
    SchedulePlan plan;
    std::string plan_file;
};

std::vector<ScheduleRow> read_schedule_rows(const std::string& data_root) {
    std::vector<ScheduleRow> rows;
    const std::string tasks = data_root + VOLUNDEX_SEP "tasks";
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::path(utf8_to_wide(tasks)), ec);
    if (ec) return rows;
    const std::filesystem::directory_iterator end;
    while (it != end) {
        const std::filesystem::directory_entry& e = *it;
        std::error_code fec;
        if (e.is_regular_file(fec) && !fec) {
            const std::string p = wide_to_utf8(e.path().wstring());
            if (has_json_ext(p)) {
                std::string text;
                if (read_text_bounded(p, text, 1u << 20)) {
                    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
                        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
                        text.erase(0, 3);
                    }
                    SchedulePlan plan;
                    std::string perr;
                    if (schedule_plan_parse(text, plan, perr)) {
                        ScheduleRow r;
                        r.plan = std::move(plan);
                        r.plan_file = p;
                        rows.push_back(std::move(r));
                    }
                }
            }
        }
        it.increment(ec);
        if (ec) break;
    }
    std::sort(rows.begin(), rows.end(), [](const ScheduleRow& a, const ScheduleRow& b) {
        std::string an = a.plan.name, bn = b.plan.name;
        for (char& c : an) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        for (char& c : bn) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (an != bn) return an < bn;
        return a.plan_file < b.plan_file;
    });
    return rows;
}

std::string file_name_of(const std::string& p) {
    size_t s = p.find_last_of(VOLUNDEX_SEPS);
    return s == std::string::npos ? p : p.substr(s + 1);
}

inline wchar_t lower_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? (wchar_t)(c + (L'a' - L'A')) : c;
}

// Shared validation for every path that arrives in a request:
//   - "\"-prefixed paths are refused outright: leading \\ is either UNC (which
//     would make Windows hand out the user's NTLM hash to a remote host) or an
//     NT object-manager prefix such as \??\, which used to sail past the old
//     UNC test and reach the SMB redirector as \??\UNC\host\share;
//   - drive-relative paths ("C:foo", "C:") are refused: they resolve against
//     the drive's per-process cwd, not the directory the caller meant;
//   - any ".." component is refused, so no amount of separator folding
//     ("a/../b", "a\\..\\..\\x") can climb out of the base directory.
// The path is then joined to `base_dir` (unless it is fully qualified) and
// canonicalised with GetFullPathNameW. `noun` names the thing in the error
// text; the containment check belongs to the caller, because snapshots and
// archives are confined against different roots.
bool canonical_request_path(const std::string& raw, const std::string& base_dir,
                            const char* noun, std::wstring& out, std::string& err) {
    out.clear();
    err.clear();
    const std::string n(noun);
    if (raw.empty()) { err = "path is required"; return false; }
    if (raw.find('\0') != std::string::npos) {
        err = "path contains a NUL byte";
        return false;
    }
    std::wstring w = utf8_to_wide(raw);
#if defined(_WIN32)
    for (auto& c : w) if (c == L'/') c = L'\\';
    if (!w.empty() && w[0] == L'\\') {
        if (w.size() >= 3 && w[1] == L'?' && w[2] == L'?')
            err = "device-style \\??\\ " + n + " paths are refused";
        else
            err = "network (UNC) " + n + " paths are refused";
        return false;
    }
    if (w.size() >= 2 && w[1] == L':' && (w.size() == 2 || w[2] != L'\\')) {
        err = "drive-relative " + n + " paths are refused";
        return false;
    }
#endif
    // Refuse any ".." component before joining; GetFullPathNameW would fold it
    // lexically, but refusing keeps the guarantee independent of the resolver.
    size_t comp = 0;
    while (comp <= w.size()) {
        size_t sep = w.find(VOLUNDEX_WSEP, comp);
        size_t end = sep == std::wstring::npos ? w.size() : sep;
        if (end > comp) {
            size_t len = end - comp;
            if (len == 2 && w[comp] == L'.' && w[comp + 1] == L'.') {
                err = n + " paths may not contain \"..\"";
                return false;
            }
        }
        if (sep == std::wstring::npos) break;
        comp = sep + 1;
    }

    std::vector<wchar_t> full(32768);
    // Canonicalise the base once so a relative input joins to a stable prefix.
    std::wstring base_w;
    if (!base_dir.empty()) {
        base_w = utf8_to_wide(base_dir);
        DWORD bn = GetFullPathNameW(base_w.c_str(), (DWORD)full.size(), full.data(), nullptr);
        if (bn == 0 || bn >= full.size()) {
            err = n + " base directory is not resolvable";
            return false;
        }
        base_w.assign(full.data(), bn);
        if (!base_w.empty() && base_w.back() != VOLUNDEX_WSEP) base_w += VOLUNDEX_WSEP;
    }

    // Fully-qualified inputs bypass the join; GetFullPathNameW would ignore the
    // base for them anyway.
#if defined(_WIN32)
    const bool absolute = w.size() >= 2 && w[1] == L':';
#else
    const bool absolute = !w.empty() && w[0] == L'/';
#endif
    if (!absolute && base_w.empty()) { err = n + " path must be absolute"; return false; }
    const std::wstring joined = absolute ? w : base_w + w;
    DWORD nlen = GetFullPathNameW(joined.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (nlen == 0 || nlen >= full.size()) { err = n + " path is not resolvable"; return false; }
    std::wstring resolved(full.data(), nlen);
    while (resolved.size() > 1 && resolved.back() == VOLUNDEX_WSEP) resolved.pop_back();
    out = resolved;
    return true;
}

// The resolver for every path that arrives in a request body: the
// path must name something inside `base_dir`. Relative names ("x.volundex") land
// in the snapshot directory, which is what the UI wants.
bool resolve_confined(const std::string& raw, const std::string& base_dir,
                      std::string& out, std::string& err) {
    out.clear();
    err.clear();
    // GetFullPathNameW strips a trailing dot or space from the last component
    // and Windows rewrites such names anywhere, so validate every component
    // of the name AS TYPED before canonicalising (the
    // resolved check alone missed "x.volundex." and "sub.\ok.volundex").
    {
        // Cap the raw name before touching the filesystem: a component past
        // Windows' limit used to fail inside snapshot_save and answer 500 with
        // the resolved path in the body.
        if (raw.size() > 222) {
            err = "snapshot name is too long";
            return false;
        }
        std::wstring w = utf8_to_wide(raw);
#if defined(_WIN32)
        for (auto& c : w) if (c == L'/') c = L'\\';
#endif
        // An embedded NUL is kept by jstr's \u0000 decode and by UTF-8->wide;
        // Win32 would truncate at it and open a different file.
        if (raw.find('\0') != std::string::npos) {
            err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
            return false;
        }
        if (!w.empty() && w.back() == VOLUNDEX_WSEP) {
            // "trail\" otherwise loses the separator in canonicalisation and
            // silently writes a file named "trail" (R4V2-01).
            err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
            return false;
        }
        for (size_t i = 0; i < w.size(); ++i) {
            if (w[i] == L':' && i != 1) {   // ':' only as a drive prefix is legit
                err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
                return false;
            }
        }
        // Windows refuses (or silently rewrites) control characters and
        // < > " | ? * in a file name. Rejecting them here makes the answer a
        // 400 that names the rule instead of a 500 from CreateFile.
        for (wchar_t c : w) {
            if (c < 0x20 || c == L'<' || c == L'>' || c == L'"' || c == L'|' ||
                c == L'?' || c == L'*') {
                err = "snapshot name contains a character Windows does not allow";
                return false;
            }
        }
        for (size_t s0 = 0; s0 <= w.size();) {
            size_t e0 = w.find(VOLUNDEX_WSEP, s0);
            if (e0 == std::wstring::npos) e0 = w.size();
            const std::wstring comp = w.substr(s0, e0 - s0);
            // ".." is left for the canonicaliser so the error says ".."; any
            // other component ending in a dot/space is a rewritten name.
            if (!comp.empty() && comp != L".." && (comp.back() == L'.' || comp.back() == L' ')) {
                err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
                return false;
            }
            if (e0 == w.size()) break;
            s0 = e0 + 1;
        }
    }
    std::vector<wchar_t> full(32768);
    // Canonicalise the base once so the containment test compares like with
    // like (the caller's string may carry forward slashes or a trailing sep).
    std::wstring base_w = utf8_to_wide(base_dir);
    DWORD bn = GetFullPathNameW(base_w.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (bn == 0 || bn >= full.size()) { err = "snapshot directory is not resolvable"; return false; }
    base_w.assign(full.data(), bn);
    if (!base_w.empty() && base_w.back() != VOLUNDEX_WSEP) base_w += VOLUNDEX_WSEP;

    std::wstring resolved;
    if (!canonical_request_path(raw, wide_to_utf8(base_w), "snapshot", resolved, err))
        return false;

    // Containment, case-insensitively (NTFS names are case-preserving but
    // case-insensitive). Equality with the base itself is rejected: an
    // overwrite of the directory is not a meaningful snapshot path.
    //
    // Compare the WHOLE base, trailing separator included. An earlier version
    // compared plen-1 characters, which dropped the separator and let any
    // sibling whose name merely starts with the same text through:
    // `...\Volundex\snapshots-PWNED.volundex` passed containment and was written
    // outside the snapshot directory.
    const size_t plen = base_w.size();
    if (resolved.size() <= plen) {
        err = "snapshot path must be inside the snapshot directory";
        return false;
    }
    for (size_t i = 0; i < plen; ++i) {
#if defined(_WIN32)
        if (lower_w(resolved[i]) != lower_w(base_w[i])) {
#else
        if (resolved[i] != base_w[i]) {
#endif
            err = "snapshot path must be inside the snapshot directory";
            return false;
        }
    }
    // Every component below the snapshot dir must be a plain NTFS name: an
    // alternate-data-stream colon, a reserved device name, or a trailing
    // dot/space on ANY component is silently rewritten by Windows, so
    // "ok.volundex:stream", "CON.volundex" or "sub.\ok.volundex" would not be the
    // path that was asked for.
    const std::wstring leaf = resolved.substr(plen);
    static const wchar_t* const kReserved[] = {
        L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"COM4",
        L"COM5", L"COM6", L"COM7", L"COM8", L"COM9", L"LPT1", L"LPT2", L"LPT3",
        L"LPT4", L"LPT5", L"LPT6", L"LPT7", L"LPT8", L"LPT9",
        L"CONIN$", L"CONOUT$", L"CLOCK$"};
    if (leaf.empty()) {
        err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
        return false;
    }
    for (size_t s0 = 0; s0 <= leaf.size();) {
        size_t e0 = leaf.find(VOLUNDEX_WSEP, s0);
        if (e0 == std::wstring::npos) e0 = leaf.size();
        const std::wstring comp = leaf.substr(s0, e0 - s0);
        if (comp.empty() || comp.find(L':') != std::wstring::npos ||
            comp.back() == L'.' || comp.back() == L' ') {
            err = "snapshot name must be a plain file name (no ':' and no trailing dot or space)";
            return false;
        }
        std::wstring up;
        for (wchar_t c : comp) {
            if (c >= L'a' && c <= L'z') c = (wchar_t)(c - L'a' + L'A');
            up += c;
        }
        const size_t dot = up.find(L'.');
        const std::wstring stem = up.substr(0, dot == std::wstring::npos ? up.size() : dot);
        // Windows treats "NUL .x" (space before the dot) and the superscript
        // digits COM¹/²/³, LPT¹/²/³ as devices on older builds (R4V3-01).
        std::wstring norm;
        for (wchar_t c : stem) {
            if (c == (wchar_t)0x00B9) norm += L'1';
            else if (c == (wchar_t)0x00B2) norm += L'2';
            else if (c == (wchar_t)0x00B3) norm += L'3';
            else if (c != L' ') norm += c;
        }
        for (const wchar_t* r : kReserved) {
            if (norm == r) {
                err = "snapshot name is a reserved Windows device name";
                return false;
            }
        }
        if (e0 == leaf.size()) break;
        s0 = e0 + 1;
    }
    // A subdirectory inside the snapshot dir must already exist: otherwise
    // CreateFile fails and the API answered 500 instead of a clear 400.
    if (leaf.find(VOLUNDEX_WSEP) != std::wstring::npos) {
        const std::wstring dir = resolved.substr(0, resolved.find_last_of(VOLUNDEX_WSEP));
        const DWORD at = GetFileAttributesW(dir.c_str());
        if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) {
            err = "snapshot parent directory does not exist";
            return false;
        }
    }
    out = wide_to_utf8(resolved);
    return true;
}

// Constant-time token comparison: the old `!=` let a local
// process measure response-time deltas to recover the token one character at
// a time. Length-independent accumulate-then-compare; the caller treats any
// non-zero accumulator as "mismatch".
bool token_equal(const std::string& got, const std::string& want) {
    const size_t n = got.size() > want.size() ? got.size() : want.size();
    unsigned char d = (unsigned char)(got.size() ^ want.size());
    for (size_t i = 0; i < n; ++i) {
        unsigned char a = i < got.size() ? (unsigned char)got[i] : 0;
        unsigned char b = i < want.size() ? (unsigned char)want[i] : 0;
        d |= (unsigned char)(a ^ b);
    }
    return d == 0;
}

// ---------------------------------------------------------------- archives
// A ZIP is only inspectable when the file itself lives under a directory the
// user already asked Volundex to scan: the scan registry is the only authority on
// what those roots are, so this route cannot be turned into an arbitrary file
// reader by guessing a path. Containment is case-insensitive, separator-
// agnostic and boundary-aware ("C:\root2" is not inside "C:\root").
bool path_under(const std::string& path, const std::string& root) {
    if (root.empty()) return false;
    std::string r = root;
#if !defined(_WIN32)
    if (r.back() != '/') r += '/';
    return path.size() > r.size() && path.compare(0, r.size(), r) == 0;
#else
    if (r.back() != '\\' && r.back() != '/') r += '\\';
    if (path.size() <= r.size()) return false;     // the root itself is not a file in it
    for (size_t i = 0; i < r.size(); ++i) {
        char a = path[i], b = r[i];
        if (a == '/') a = '\\';
        if (b == '/') b = '\\';
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
#endif
}

// Resolves `path` to a regular file inside a finished scan's root. Archive paths
// must be absolute: a relative name would be ambiguous across several roots, and
// the UI always has the absolute path from the tree.
bool resolve_archive_path(const std::string& raw, std::string& out, std::string& err) {
    out.clear();
    if (raw.empty()) { err = "path is required"; return false; }
    std::wstring w;
    if (!canonical_request_path(raw, std::string(), "archive", w, err)) return false;
    const std::string cand = wide_to_utf8(w);
    const DWORD attr = GetFileAttributesW(w.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        // Bounded, non-absolute echo: the caller knows what it
        // sent; the body only needs to name the offender.
        err = "archive is not a readable file: " + error_detail(raw);
        return false;
    }
    auto jobs = ScanRegistry::instance().list();
    if (jobs.empty()) {
        err = "no scan has run yet; scan the folder that holds the archive first";
        return false;
    }
    bool finished = false;
    for (auto& job : jobs) {
        if (job->state.load() != 1) continue;      // only a finished scan has a root to trust
        finished = true;
        if (path_under(cand, wide_to_utf8(job->path))) { out = cand; return true; }
    }
    err = finished
              ? "archive path is outside every scanned root; scan the folder that holds it first"
              : "no finished scan to bound the archive path; run a scan first";
    return false;
}

std::string hex8(uint32_t v) {
    char b[9];
    snprintf(b, sizeof b, "%08x", (unsigned)v);
    return std::string(b, 8);
}

std::string leaf_name(const std::string& path) {
    const size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

size_t path_depth(const std::string& p) {
    if (p.empty()) return 0;
    size_t d = 1;
    for (char c : p) if (c == '/') ++d;
    return d;
}

// Header-safe file name for Content-Disposition: no quotes, no CR/LF and ASCII
// only, because a raw UTF-8 name in a header is legal but tools disagree about
// its encoding. The exact name is in the JSON listing.
std::string ascii_file_name(const std::string& path) {
    const std::string leaf = leaf_name(path);
    std::string safe;
    for (unsigned char c : leaf) {
        if (c < 0x20 || c == 0x7F || c == '"' || c == '\\' || c >= 0x80) safe.push_back('_');
        else safe.push_back((char)c);
    }
    if (safe.empty()) safe = "entry.bin";
    return safe;
}

struct ArchiveDir {
    uint64_t files = 0, dirs = 0, bytes = 0, compressed = 0;
};

// A zip has no directory records on many platforms, so the tree is implied by
// the entry names: every ancestor of a file receives its bytes, and an explicit
// directory record adds one to each ancestor's `dirs`. That is the same
// "recursive, excluding self" shape Node::dirs uses, so an archive tree and a
// disk tree read the same way in the UI.
std::map<std::string, ArchiveDir> archive_rollup(const ZipArchive& ar) {
    std::map<std::string, ArchiveDir> rows;
    rows[std::string()];
    for (const auto& e : ar.entries) {
        if (e.is_dir) { rows[e.name]; continue; }   // an explicit record, nothing else
        ArchiveDir& root = rows[std::string()];
        root.files += 1;
        root.bytes += e.size;
        root.compressed += e.compressed;
        for (size_t i = 0; i < e.name.size(); ++i) {
            if (e.name[i] != '/') continue;
            ArchiveDir& r = rows[e.name.substr(0, i)];   // every implied ancestor
            r.files += 1;
            r.bytes += e.size;
            r.compressed += e.compressed;
        }
    }
    // Directory counts are recursive and exclude self, like Node::dirs. Every
    // row is a directory (files never create one), so a child can hand its
    // parent "1 + my subdirectories". Reverse lexicographic order visits a child
    // before its parent, because a child path is the parent plus '/' plus text.
    std::vector<std::string> keys;
    keys.reserve(rows.size());
    for (const auto& kv : rows) keys.push_back(kv.first);
    for (size_t i = keys.size(); i-- > 0;) {
        const std::string& p = keys[i];
        if (p.empty()) continue;
        const size_t slash = p.find_last_of('/');
        const std::string parent = slash == std::string::npos ? std::string() : p.substr(0, slash);
        rows[parent].dirs += 1 + rows[p].dirs;
    }
    return rows;
}

void archive_json(Response& res, const ZipArchive& ar, size_t offset, size_t limit) {
    uint64_t unsupported = 0, encrypted = 0;
    for (const auto& e : ar.entries) {
        if (!e.supported) ++unsupported;
        if (e.encrypted) ++encrypted;
    }
    const auto rows = archive_rollup(ar);
    const uint64_t files = rows.at(std::string()).files;
    const uint64_t dirs = rows.size() - 1;   // every row but the root is a directory
    const size_t total = ar.entries.size();
    if (offset > total) offset = total;
    const size_t end = std::min(total, offset + limit);

    Json j;
    j.obj();
    j.key("path").v(ar.path);
    j.key("name").v(file_name_of(ar.path));
    j.key("bytes").v((unsigned long long)ar.file_bytes);
    j.key("zip64").v(ar.zip64);
    j.key("records").v((unsigned long long)ar.records);
    j.key("entries").v((unsigned long long)total);
    j.key("files").v((unsigned long long)files);
    j.key("dirs").v((unsigned long long)dirs);
    j.key("total_size").v((unsigned long long)ar.total_size);
    j.key("total_compressed").v((unsigned long long)ar.total_compressed);
    j.key("ratio").v(ar.total_compressed
                         ? (double)ar.total_size / (double)ar.total_compressed
                         : 1.0,
                     2);
    j.key("unsupported").v((unsigned long long)unsupported);
    j.key("encrypted").v((unsigned long long)encrypted);
    j.key("skipped").v((unsigned long long)ar.skipped_total);
    if (!ar.comment.empty()) j.key("comment").v(ar.comment);
    if (!ar.skipped.empty()) {
        j.key("skipped_items").arr();
        for (const auto& s : ar.skipped) {
            j.obj();
            // Display-escaped: a stored name with LF/CR/TAB or a NUL must show
            // as %0A/%0D/%09/%00, not truncate the line or the JSON string.
            j.key("name").v(zip_display_name(s.raw_name));
            j.key("reason").v(s.reason);
            j.end_obj();
        }
        j.end_arr();
    }
    j.key("tree").arr();
    for (const auto& r : rows) {
        Json& row = j.obj();
        row.key("path").v(r.first);
        row.key("depth").v((unsigned long long)path_depth(r.first));
        row.key("files").v((unsigned long long)r.second.files);
        row.key("dirs").v((unsigned long long)r.second.dirs);
        row.key("bytes").v((unsigned long long)r.second.bytes);
        row.key("compressed").v((unsigned long long)r.second.compressed);
        row.key("ratio").v(r.second.compressed
                              ? (double)r.second.bytes / (double)r.second.compressed
                              : (r.second.bytes ? 0.0 : 1.0),
                          2);
        row.end_obj();
    }
    j.end_arr();
    j.key("items").arr();
    for (size_t i = offset; i < end; ++i) {
        const ZipEntry& e = ar.entries[i];
        Json& item = j.obj();
        item.key("path").v(e.name);
        item.key("name").v(leaf_name(e.name));
        item.key("size").v((unsigned long long)e.size);
        item.key("compressed").v((unsigned long long)e.compressed);
        item.key("ratio").v(e.ratio(), 2);
        item.key("crc").v(hex8(e.crc32));
        item.key("method").v(zip_method_name(e.method));
        item.key("method_id").v((unsigned long long)e.method);
        item.key("mtime").v((long long)e.mtime);
        item.key("mtime_text").v(e.mtime_text());
        item.key("is_dir").v(e.is_dir);
        item.key("utf8").v(e.utf8_name);
        item.key("encrypted").v(e.encrypted);
        item.key("supported").v(e.supported);
        item.end_obj();
    }
    j.end_arr();
    j.key("offset").v((unsigned long long)offset);
    j.key("items_total").v((unsigned long long)total);
    j.key("truncated").v(end < total);
    j.end_obj();
    send_json(res, j);
}

// The node a path names, or kNoNode. Only what is in the scan can be named, so a
// caller cannot point the shell at anything else.
[[maybe_unused]] uint32_t node_at_path(const Tree& t, const std::string& path) {
    auto same = [](const std::wstring& a, const std::wstring& b) {
#if defined(_WIN32)
        return a.size() == b.size() && CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(),
                                                            (int)b.size(), TRUE) == CSTR_EQUAL;
#else
        return a == b;
#endif
    };
    const wchar_t sep = VOLUNDEX_SEP[0];
    const std::wstring want = utf8_to_wide(path);
    std::wstring base = utf8_to_wide(t.path_of(t.root));
    if (same(want, base)) return t.root;
    if (base.empty()) return Node::kNoNode;
    if (base.back() != sep) base.push_back(sep);
    if (want.size() <= base.size() || !same(want.substr(0, base.size()), base)) return Node::kNoNode;
    uint32_t at = t.root;
    for (size_t i = base.size(); i <= want.size();) {
        size_t e = want.find(sep, i);
        if (e == std::wstring::npos) e = want.size();
        const std::wstring leaf = want.substr(i, e - i);
        uint32_t c = t.nodes[at].first_child;
        while (c != Node::kNoNode && !same(t.name_of(c), leaf)) c = t.nodes[c].next_sib;
        if (c == Node::kNoNode) return Node::kNoNode;
        at = c;
        i = e + 1;
    }
    return at;
}

#if defined(_WIN32)
// Opens the folder that holds `path` in Explorer with the item selected. It only
// shows: nothing that was scanned is ever opened or started.
bool show_in_explorer(const std::wstring& path, std::string& err) {
    HRESULT hr = E_FAIL;
    std::thread([&] {          // a thread of its own: the shell wants an apartment
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        PIDLIST_ABSOLUTE item = nullptr;
        hr = SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr);
        if (SUCCEEDED(hr)) {
            AllowSetForegroundWindow(ASFW_ANY);
            hr = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
            ILFree(item);
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }).join();
    if (SUCCEEDED(hr)) return true;
    char code[32];
    snprintf(code, sizeof code, "0x%08lX", (unsigned long)hr);
    err = std::string("Windows Explorer refused it (") + code + ")";
    return false;
}
#endif

// ------------------------------------------------------------------- registry
std::mutex g_history_mu;   // serialise API scan history appends (history.cpp is single-writer)

void run_job(std::shared_ptr<ScanJob> job) {
    ScanOptions o;
    o.path = job->path;
    o.engine = job->req.engine;
    o.threads = job->req.threads;
    o.follow_reparse = job->req.follow_reparse;
    o.include_meta = job->req.include_meta;
    o.dedupe_hardlinks = job->req.dedupe_hardlinks;
    o.excludes = job->req.excludes;
    o.exclude_query = job->req.exclude_query;
    o.include_only = job->req.include_only;
    // These filters prune the finished tree, so a preview would show folders
    // that are about to disappear.
    if (!o.include_only.any()) o.live = &job->live;

    ScanResult res;
    bool ok = scan_dispatch(o, job->tree, job->stats, res, &job->cancel);
    job->live.clear();
    job->res = res;
    job->engine_used = res.engine_used.empty() ? o.engine : res.engine_used;
    if (job->cancel.load()) {
        job->error = "cancelled";
        job->freeze_elapsed();
        job->state = 3;
    } else if (!ok || !res.ok) {
        job->error = res.error.empty() ? std::string("scan failed") : res.error;
        job->freeze_elapsed();
        job->state = 2;
    } else {
        job->error = res.error;
        // API-triggered scans record the same history row a CLI scan does, so
        // an inventory grown through the UI is not invisible to monitoring.
        // history_append() returns true without touching disk when history was
        // disabled (serve --no-history / VOLUNDEX_NO_HISTORY).
        const Node& root = job->tree.nodes[job->tree.root];
        bool hist_ok = false;
        {
            std::lock_guard<std::mutex> g(g_history_mu);
            hist_ok = history_append(wide_to_utf8(job->path), (int64_t)time(nullptr), root.size,
                                     root.alloc, res.files, res.dirs);
        }
        if (!hist_ok) {
            log_warn("history write failed for " + wide_to_utf8(job->path));
        }
        job->freeze_elapsed();
        job->state = 1;
    }
}

} // namespace

// Exported for `volundex selftest` in main.cpp; the resolver itself stays
// internal to this module.
bool resolve_confined_for_selftest(const std::string& raw, const std::string& base_dir,
                                   std::string& out, std::string& err) {
    return resolve_confined(raw, base_dir, out, err);
}

// ------------------------------------------------------------------ targets
bool normalise_target(const std::string& in, std::wstring& out, std::string& err) {
    if (in.empty()) { err = "path is required"; return false; }
    if (in.find('\0') != std::string::npos) {
        err = "path contains a NUL byte";
        return false;
    }
    std::wstring w = utf8_to_wide(in);
#if defined(_WIN32)
    for (auto& c : w) if (c == L'/') c = L'\\';
    // Refuse NT object-manager prefixes (\??\, \\?\ handled below) before any
    // stripping: "\??\UNC\host\share" would otherwise reach the SMB
    // redirector with the user's credentials.
    if (w.size() >= 3 && w.compare(0, 3, L"\\??") == 0) {
        err = "device-style \\??\\ targets are refused";
        return false;
    }
    // strip a leading "\\?\" and turn "\\\\.\\C:" into "C:\"
    // The long-path prefix may itself carry a device form: "\\?\UNC\host\share"
    // IS a UNC target, so it must keep its leading backslashes for the UNC
    // refusal below. Stripping first used to turn it into the relative-looking
    // "UNC\host\share", which slipped past both refusals and failed closed only
    // because the relative name did not exist.
    if (w.size() >= 4 && w.compare(0, 4, L"\\\\?\\") == 0) {
        const wchar_t* rest = w.c_str() + 4;
        const bool unc = w.size() >= 7 &&
                         lower_w(rest[0]) == L'u' && lower_w(rest[1]) == L'n' &&
                         lower_w(rest[2]) == L'c';
        if (!unc) w = w.substr(4);
    }
    if (w.size() >= 4 && w.compare(0, 4, L"\\\\.\\") == 0) {
        // "\\\\.\\C:" is the local-device spelling of a drive root and stays
        // resolvable; every other \\. device is not a filesystem target.
        const wchar_t* rest = w.c_str() + 4;
        if (!(w.size() >= 6 && rest[1] == L':')) {
            err = "device \\\\.\\ targets are refused";
            return false;
        }
        w = w.substr(4);
    }
    if (w.size() == 2 && w[1] == L':') w += L'\\';
    if (w.size() == 3 && w[1] == L':' && (w[2] == L'\\' || w[2] == L'/')) w = w.substr(0, 3);
    else {
        while (w.size() > 1 && w.back() == L'\\') w.pop_back();
        if (w.size() == 2 && w[1] == L':') w += L'\\';
    }
    if (w.size() > 3) {
        while (w.size() > 3 && w.back() == L'\\') w.pop_back();
    }
    // A UNC target makes Windows authenticate to a remote host, which leaks the
    // user's NTLM hash to whoever the path names. That is fine when the user
    // types it into the CLI, and unacceptable as an unauthenticated HTTP verb.
    // The path is echoed back bounded and sanitised: it is the
    // caller's own input, but it must not become a response amplifier.
    if (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\') {
        err = "network (UNC) targets are refused; scan a local path, or map the share to a drive letter first";
        return false;
    }
#endif
    // Make it absolute. The walker opens with a \\?\ prefix, which Windows only
    // accepts for fully-qualified paths, so a relative target silently scanned
    // nothing. Resolving here also makes the cwd of the caller irrelevant.
    std::vector<wchar_t> full(32768);
    DWORD n = GetFullPathNameW(w.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (n > 0 && n < full.size()) w.assign(full.data(), n);
#ifdef _WIN32
    // Namespace checks above run on the user spelling. Only extend a resolved
    // local drive path for this probe. Keep the public path unchanged.
    const bool extend = w.size() >= MAX_PATH && iswalpha(w[0]) &&
                        w[1] == L':' && w[2] == L'\\';
    const DWORD attr = GetFileAttributesW(extend ? (L"\\\\?\\" + w).c_str() : w.c_str());
#else
    const DWORD attr = GetFileAttributesW(w.c_str());
#endif
    if (attr == INVALID_FILE_ATTRIBUTES) {
        // This message used to carry the RESOLVED path - a
        // relative input therefore disclosed the server's cwd - and an
        // oversize input was echoed in full. Bounded, non-absolute leaf only.
        err = "target does not exist: " + error_detail(in);
        return false;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        // Two engines accept a FILE as a target: the VHD reader and the ZIP
        // reader. The extension only decides who is allowed to try - the engine
        // itself still refuses a file that is not what the name claims, so a
        // text file renamed to .zip gets the zip parser's error, not a scan.
        auto ends_with_ci = [](const std::wstring& s, const wchar_t* suffix) {
            const size_t n = wcslen(suffix);
            return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, suffix) == 0;
        };
        if (!ends_with_ci(w, L".zip") && !ends_with_ci(w, L".vhd") && !ends_with_ci(w, L".vhdx")) {
            err = "target is not a folder: " + error_detail(in);
            return false;
        }
    }
    out = w;
    return true;
}

ScanRegistry& ScanRegistry::instance() {
    static ScanRegistry r;
    return r;
}

std::shared_ptr<ScanJob> ScanRegistry::create(const ScanRequest& req, std::string& err) {
    auto job = std::make_shared<ScanJob>();
    if (!normalise_target(req.path, job->path, err)) return nullptr;
    job->req = req;
    {
        std::lock_guard<std::mutex> g(mu_);
        job->id = "s" + std::to_string(++seq_);
        job->started = std::chrono::steady_clock::now();
        job->started_unix = (int64_t)time(nullptr);
        jobs_[job->id] = job;
        // keep the registry bounded: drop the oldest finished scans
        if (jobs_.size() > 12) {
            for (auto it = jobs_.begin(); it != jobs_.end();) {
                if (it->first != job->id && it->second->state.load() != 0) {
                    it = jobs_.erase(it);
                    if (jobs_.size() <= 8) break;
                } else {
                    ++it;
                }
            }
        }
    }
    std::thread([job] { run_job(job); }).detach();
    return job;
}

std::shared_ptr<ScanJob> ScanRegistry::open_snapshot(const std::string& path, std::string& err) {
    Tree t;
    if (!snapshot_load(path, t, err)) return nullptr;
    auto job = std::make_shared<ScanJob>();
    job->tree = std::move(t);
    job->path = utf8_to_wide(job->tree.path_of(0));
    job->req.path = wide_to_utf8(job->path);
    job->req.engine = "snapshot";
    job->engine_used = "snapshot";
    job->state.store(1);
    job->started = std::chrono::steady_clock::now();
    job->started_unix = (int64_t)time(nullptr);
    job->final_elapsed.store(0.0);   // opened snapshot: no scan happened
    const Node& r = job->tree.nodes[job->tree.root];
    job->stats.files.store(r.files);
    job->stats.dirs.store(r.dirs);
    job->stats.bytes.store(r.size);
    job->stats.errors.store(r.errors);
    job->res.ok = true;
    job->res.engine_used = "snapshot";
    job->res.files = r.files;
    job->res.dirs = r.dirs;
    job->res.bytes = r.size;
    job->res.alloc = r.alloc;
    {
        std::lock_guard<std::mutex> g(mu_);
        job->id = "s" + std::to_string(++seq_);
        jobs_[job->id] = job;
        if (jobs_.size() > 12) {
            for (auto it = jobs_.begin(); it != jobs_.end();) {
                if (it->first != job->id && it->second->state.load() != 0) {
                    it = jobs_.erase(it);
                    if (jobs_.size() <= 8) break;
                } else {
                    ++it;
                }
            }
        }
    }
    return job;
}

std::shared_ptr<ScanJob> ScanRegistry::get(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = jobs_.find(id);
    return it == jobs_.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<ScanJob>> ScanRegistry::list() {
    std::lock_guard<std::mutex> g(mu_);
    std::vector<std::shared_ptr<ScanJob>> v;
    v.reserve(jobs_.size());
    for (auto& kv : jobs_) v.push_back(kv.second);
    return v;
}

void ScanRegistry::remove(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    auto it = jobs_.find(id);
    if (it == jobs_.end()) return;
    it->second->cancel = true;
    // Drop the registry entry immediately for a running scan too, not only
    // for a finished one. The worker keeps its own shared_ptr, so the
    // job stays alive until run_job returns; GET now answers 404 as documented.
    jobs_.erase(it);
}

std::string ScanRegistry::without(const std::string& id, const std::vector<uint32_t>& removed,
                                  const std::vector<del::Result::Touched>& dates, uint64_t items) {
    const std::shared_ptr<ScanJob> was = get(id);
    if (!was || was->state.load() != 1) return {};
    // A copy: requests that are reading the old tree go on undisturbed.
    auto job = std::make_shared<ScanJob>();
    job->req = was->req;
    job->path = was->path;
    job->started = was->started;
    job->started_unix = was->started_unix;
    job->error = was->error;
    job->engine_used = was->engine_used;
    job->tree = was->tree;
    job->res = was->res;
    job->final_elapsed.store(was->final_elapsed.load());
    job->deleted_items = was->deleted_items + items;
    job->deleted_unix = (int64_t)time(nullptr);
    for (auto part : {&ScanStats::files, &ScanStats::dirs, &ScanStats::bytes, &ScanStats::errors, &ScanStats::denied_opens,
                      &ScanStats::links, &ScanStats::link_saved, &ScanStats::filtered, &ScanStats::entries, &ScanStats::depth_stops})
        (job->stats.*part).store((was->stats.*part).load());
    {
        std::lock_guard<std::mutex> g(was->stats.err_mu);
        job->stats.last_error = was->stats.last_error;
        job->stats.depth_note = was->stats.depth_note;
    }
    std::vector<uint32_t> now;
    tree_remove(job->tree, removed, &job->stats, now);
    // The folders something was taken from have a new date. Only where the date
    // before was the one of the scan; anything else is a change to notice.
    for (const del::Result::Touched& t : dates) {
        const uint32_t old = t.node >= now.size() ? Node::kNoNode : t.parent_of ? was->tree.nodes[t.node].parent : t.node;
        if (old == Node::kNoNode || now[old] == Node::kNoNode) continue;
        Node& n = job->tree.nodes[now[old]];
        if (was->tree.nodes[old].mtime == t.before) n.mtime = t.after;
    }
    const Node& r = job->tree.nodes[job->tree.root];
    job->res.bytes = r.size;
    job->res.alloc = r.alloc;
    job->res.files = job->stats.files.load();
    job->res.dirs = job->stats.dirs.load();
    auto& notes = job->res.warnings;
    const std::string note = " item(s) were deleted with Volundex after this scan";
    notes.erase(std::remove_if(notes.begin(), notes.end(), [&](const std::string& s) { return s.find(note) != std::string::npos; }), notes.end());
    notes.push_back(std::to_string(job->deleted_items) + note);
    job->state.store(1);
    std::lock_guard<std::mutex> g(mu_);
    job->id = "s" + std::to_string(++seq_);
    jobs_[job->id] = job;
    jobs_.erase(id);
    return job->id;
}

size_t ScanRegistry::count() {
    std::lock_guard<std::mutex> g(mu_);
    return jobs_.size();
}

// ------------------------------------------------------------------- handlers
namespace {

void node_json(Json& j, const Tree& t, uint32_t id, double pct, const std::string* owner = nullptr) {
    const Node& n = t.nodes[id];
    j.obj();
    j.key("id").v((unsigned long long)id);
    j.key("name").v(t.utf8_name(id));
    j.key("size").v((unsigned long long)n.size);
    j.key("alloc").v((unsigned long long)n.alloc);
    j.key("files").v((unsigned long long)n.files);
    j.key("dirs").v((unsigned long long)n.dirs);
    j.key("mtime").v((long long)n.mtime);
    if (n.is_dir()) j.key("newest").v((long long)n.newest);
    j.key("flags").v((unsigned long long)n.flags);
    j.key("is_dir").v(n.is_dir());
    if (n.errors) j.key("errors").v((unsigned long long)n.errors);
    if (pct >= 0) j.key("pct").v(pct, 2);
    // Only present when the caller asked for owners: an absent key is what the
    // UI uses to decide whether the Owner column and the Owners view have data.
    if (owner) j.key("owner").v(*owner);
    j.end_obj();
}

// Human label for one age cut point, in whole days. Years and months are used
// only when the number divides exactly, so a custom axis reads "1 year" for 365
// but "182 days" for 182 instead of an invented "6.0 months".
static std::string age_word(int64_t d) {
    if (d > 60 && d % 365 == 0) {
        const int64_t y = d / 365;
        return std::to_string(y) + (y == 1 ? " year" : " years");
    }
    if (d > 60 && d % 30 == 0) {
        const int64_t m = d / 30;
        return std::to_string(m) + (m == 1 ? " month" : " months");
    }
    return std::to_string(d) + (d == 1 ? " day" : " days");
}

void emit_tree(Json& j, const Tree& t, uint32_t id, int depth, int max_depth, int& budget, uint64_t total) {
    const Node& n = t.nodes[id];
    j.obj();
    j.key("id").v((unsigned long long)id);
    j.key("name").v(t.utf8_name(id));
    j.key("size").v((unsigned long long)n.size);
    j.key("alloc").v((unsigned long long)n.alloc);
    j.key("files").v((unsigned long long)n.files);
    j.key("dirs").v((unsigned long long)n.dirs);
    j.key("mtime").v((long long)n.mtime);
    if (n.is_dir()) j.key("newest").v((long long)n.newest);
    j.key("flags").v((unsigned long long)n.flags);
    j.key("is_dir").v(n.is_dir());
    if (n.errors) j.key("errors").v((unsigned long long)n.errors);
    if (total) j.key("pct").v(n.size ? 100.0 * (double)n.size / (double)total : 0.0, 2);
    if (n.is_dir() && depth < max_depth && budget > 0) {
        std::vector<uint32_t> kids;
        for (uint32_t c = n.first_child; c != Node::kNoNode; c = t.nodes[c].next_sib) kids.push_back(c);
        std::sort(kids.begin(), kids.end(), [&](uint32_t a, uint32_t b) { return t.nodes[a].size > t.nodes[b].size; });
        const size_t all = kids.size();
        if (kids.size() > 64) kids.resize(64);
        if ((int)kids.size() > budget) kids.resize((size_t)budget);
        budget -= (int)kids.size();
        // A chart that does not know about the rest would draw it as a hole.
        if (kids.size() < all) j.key("more").v((unsigned long long)(all - kids.size()));
        j.key("children").arr();
        for (uint32_t c : kids) emit_tree(j, t, c, depth + 1, max_depth, budget, total);
        j.end_arr();
    } else if (n.is_dir()) {
        j.key("children").arr().end_arr();
    }
    j.end_obj();
}

// True when a Host/Origin authority names this machine's loopback interface.
// Parses the host token exactly - a prefix test would accept
// "127.0.0.1:8899.evil.com", which is precisely the rebinding trick.
// `listen_port` pins the port: the old code accepted any port,
// so "Origin: http://localhost:9999" plus a stolen cookie answered 200.
// `require_port` is set for Origin, which a browser always sends with an
// explicit non-default port; Host may legally omit it.
//
// `names` is null for a server only this computer can reach. A server an
// administrator opened to the network (--bind plus the policy) is also reached
// by address or by its own name. Any IP address is fine there: rebinding needs
// a name, because the browser compares names.
using HostNames = std::vector<std::string>;
bool routable_host(const std::string& host, const HostNames& names) {
    if (host.size() > 2 && host.front() == '[' && host.back() == ']')
        return host.find_first_not_of("0123456789abcdefABCDEF:.", 1) == host.size() - 1;
    int octets = 0, value = -1;
    bool v4 = true;
    for (char c : host + ".") {
        if (c == '.') {
            if (value < 0 || value > 255) { v4 = false; break; }
            ++octets;
            value = -1;
        } else if (c >= '0' && c <= '9' && value < 256) {
            value = (value < 0 ? 0 : value) * 10 + (c - '0');
        } else {
            v4 = false;
            break;
        }
    }
    if (v4 && octets == 4) return true;
    std::string low = host;
    for (char& c : low) c = (char)tolower((unsigned char)c);
    return std::find(names.begin(), names.end(), low) != names.end();
}

HostNames own_host_names() {
    HostNames out;
    auto add = [&out](std::string n) {
        for (char& c : n) c = (char)tolower((unsigned char)c);
        if (!n.empty() && std::find(out.begin(), out.end(), n) == out.end()) out.push_back(n);
    };
#if defined(_WIN32)
    for (COMPUTER_NAME_FORMAT f : {ComputerNameNetBIOS, ComputerNameDnsHostname, ComputerNameDnsFullyQualified}) {
        wchar_t buf[512] = {0};
        DWORD n = 512;
        if (GetComputerNameExW(f, buf, &n)) add(wide_to_utf8(std::wstring(buf, n)));
    }
#else
    wchar_t buf[256] = {0};
    DWORD n = 256;
    if (GetComputerNameW(buf, &n)) add(wide_to_utf8(std::wstring(buf, n)));
#endif
    return out;
}

bool local_authority(const std::string& value, int listen_port, bool require_port,
                     const HostNames* names = nullptr) {
    std::string rest = value;
    for (const char* scheme : {"http://", "https://"}) {
        const size_t n = std::strlen(scheme);
        if (rest.rfind(scheme, 0) == 0) { rest = rest.substr(n); break; }
    }
    if (rest.empty()) return false;
    // An IPv6 address is full of colons and stands in brackets for that reason.
    const size_t close = rest[0] == '[' ? rest.find(']') : 0;
    if (close == std::string::npos) return false;
    const size_t sep = rest.find_first_of(":/", close);
    const std::string host = rest.substr(0, sep);
    if (host != "127.0.0.1" && host != "localhost" && host != "[::1]" &&
        !(names && routable_host(host, *names)))
        return false;
    if (sep == std::string::npos || rest[sep] == '/') {
        // No port at all: acceptable for Host, never for Origin.
        return !require_port;
    }
    if (sep + 1 >= rest.size()) return false;              // "host:" with no port
    long long port = 0;
    for (size_t i = sep + 1; i < rest.size(); ++i) {
        if (rest[i] == '/') break;                         // path after the port
        if (!isdigit((unsigned char)rest[i])) return false;
        port = port * 10 + (rest[i] - '0');
        if (port > 65535) return false;
    }
    return (int)port == listen_port;
}

// Content search: does this file contain the needle (ASCII, case-insensitive)?
// Bounded by max_bytes so a 40 GB VM disk cannot stall the request, and by the
// caller's budget so one query cannot walk the whole volume.
bool file_contains(const std::string& path, const std::string& needle, uint64_t max_bytes,
                   bool& opened) {
    opened = false;
    HANDLE h = CreateFileW(utf8_to_wide(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    opened = true;
    std::string lower_needle = needle;
    for (auto& c : lower_needle) c = (char)tolower((unsigned char)c);
    const size_t n = lower_needle.size();
    std::vector<char> buf(1 << 20);
    std::string carry;
    uint64_t read_total = 0;
    bool hit = false;
    while (read_total < max_bytes) {
        DWORD want = (DWORD)std::min<uint64_t>(buf.size(), max_bytes - read_total);
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), want, &got, nullptr) || got == 0) break;
        read_total += got;
        std::string window = carry + std::string(buf.data(), got);
        for (auto& c : window) c = (char)tolower((unsigned char)c);
        if (window.find(lower_needle) != std::string::npos) { hit = true; break; }
        // keep a tail long enough to catch a needle straddling two reads
        carry.assign(window.size() > n ? window.substr(window.size() - n) : window);
    }
    CloseHandle(h);
    return hit;
}

// ------------------------------------------------ display settings (ui.json)
//
// One flat JSON object of "volundex.*" keys with string values, written by the
// page and handed back to it in the first bytes of the next page load. The
// parser accepts exactly that shape and nothing else, because the result goes
// into an HTML attribute.
constexpr size_t kMaxPrefs = 64 * 1024;
constexpr const char* kPrefsSlot = "<meta name=\"volundex-ui\" content=\"\">";

bool prefs_string(const std::string& b, size_t& p, std::string& out) {
    if (p >= b.size() || b[p] != '"') return false;
    const size_t start = p++;
    while (p < b.size() && b[p] != '"') {
        if ((unsigned char)b[p] < 0x20) return false;
        if (b[p] == '\\') {
            ++p;
            if (p >= b.size() || !strchr("\"\\/bfnrtu", b[p])) return false;
        }
        ++p;
    }
    if (p >= b.size()) return false;
    ++p;
    out = jstr("{\"v\":" + b.substr(start, p - start) + "}", "v");
    return true;
}

bool prefs_parse(const std::string& b, std::map<std::string, std::string>& out) {
    out.clear();
    if (b.size() > kMaxPrefs) return false;
    size_t p = 0;
    auto ws = [&] { while (p < b.size() && strchr(" \t\r\n", b[p])) ++p; };
    ws();
    if (p >= b.size() || b[p++] != '{') return false;
    ws();
    if (p < b.size() && b[p] == '}') { ++p; ws(); return p == b.size(); }
    for (;;) {
        std::string k, v;
        ws();
        if (!prefs_string(b, p, k)) return false;
        ws();
        if (p >= b.size() || b[p++] != ':') return false;
        ws();
        if (!prefs_string(b, p, v)) return false;
        if (k.rfind("volundex.", 0) != 0 || k.size() > 64 || out.size() >= 64) return false;
        out[k] = v;
        ws();
        if (p >= b.size()) return false;
        if (b[p] == ',') { ++p; continue; }
        if (b[p] != '}') return false;
        ++p;
        ws();
        return p == b.size();
    }
}

std::string prefs_json(const std::map<std::string, std::string>& m) {
    Json j;
    j.obj();
    for (const auto& kv : m) j.key(kv.first).v(kv.second);
    j.end_obj();
    return j.out;
}

std::string prefs_path(const std::string& data_dir) {
    return data_root_dir(data_dir) + VOLUNDEX_SEP "ui.json";
}

// A missing, oversized or damaged file means "no settings yet".
std::map<std::string, std::string> prefs_load(const std::string& path) {
    std::map<std::string, std::string> m;
    FILE* f = nullptr;
    _wfopen_s(&f, utf8_to_wide(path).c_str(), L"rb");
    if (!f) return m;
    std::string b(kMaxPrefs + 1, '\0');
    b.resize(fread(b.data(), 1, b.size(), f));
    fclose(f);
    if (!prefs_parse(b, m)) m.clear();
    return m;
}

// Written beside the old file and swapped in, so a crash leaves one or the other.
bool prefs_save(const std::string& path, const std::string& body) {
    static std::mutex mu;
    std::lock_guard<std::mutex> g(mu);
    const size_t cut = path.find_last_of("\\/");
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(utf8_to_wide(path.substr(0, cut))), ec);
#else
    linux_make_dirs(path.substr(0, cut));
#endif
    const std::wstring to = utf8_to_wide(path);
    const std::wstring tmp = utf8_to_wide(path + "." + std::to_string((unsigned long)GetCurrentProcessId()) + ".tmp");
    FILE* f = nullptr;
    _wfopen_s(&f, tmp.c_str(), L"wb");
    if (!f) return false;
    const bool wrote = fwrite(body.data(), 1, body.size(), f) == body.size();
    const bool closed = fclose(f) == 0;
    if (!wrote || !closed || !MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

std::string html_attr(const std::string& s) {
    std::string out;
    out.reserve(s.size() + s.size() / 4);
    for (char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default: out.push_back(c);
        }
    }
    return out;
}

// Browsers share cookies between all ports of one host. Under one fixed name a
// second Volundex would overwrite the first one's token and lock its window out,
// so the name the server sets carries its port.
std::string token_cookie_name(int port) { return "volundex_token_" + std::to_string(port); }

// Routes a browser may hit without presenting the token. No route takes the
// token from an address, so none can end up in the browser's history: "/" takes
// a key that works once, and POST /api/v1/session takes the header.
bool unauthenticated_entry(const std::string& path) {
    return path == "/" || path == "/app.js" || path == "/styles.css" ||
           path == "/favicon.ico" || path == "/icon.svg" || path == "/healthz";
}

// The token a request presents: the Authorization header first, then this
// server's own cookie, then the plain name that scripts may send.
std::string presented_token(const Request& req, int listen_port) {
    std::string got;
    auto it = req.headers.find("authorization");
    if (it != req.headers.end()) {
        // The auth scheme is case-insensitive (RFC 9110 §11): "bearer" is the
        // same scheme as "Bearer" and used to answer 401.
        const std::string& a = it->second;
        const size_t sp = a.find(' ');
        if (sp != std::string::npos) {
            std::string scheme = a.substr(0, sp);
            for (auto& c : scheme) c = (char)tolower((unsigned char)c);
            if (scheme == "bearer") {
                const size_t b = a.find_first_not_of(' ', sp);
                if (b != std::string::npos) got = a.substr(b);
            }
        }
    }
    if (!got.empty()) return got;
    auto c = req.headers.find("cookie");
    if (c == req.headers.end()) return got;
    // Parse ;-separated name=value pairs and match the cookie NAME exactly.
    // The old substring find("volundex_token=") also accepted
    // xvolundex_token=<tok> and other=volundex_token=<tok>.
    const std::string own = token_cookie_name(listen_port);
    const std::string& raw = c->second;
    auto trim = [](const std::string& s) {
        const size_t b = s.find_first_not_of(" \t");
        const size_t e = s.find_last_not_of(" \t");
        return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
    };
    size_t i = 0;
    while (i <= raw.size()) {
        const size_t semi = raw.find(';', i);
        const std::string part =
            trim(raw.substr(i, semi == std::string::npos ? std::string::npos : semi - i));
        const size_t eq = part.find('=');
        if (eq != std::string::npos) {
            const std::string name = trim(part.substr(0, eq));
            if (name == own) return trim(part.substr(eq + 1));
            if (name == "volundex_token") got = trim(part.substr(eq + 1));
        }
        if (semi == std::string::npos) break;
        i = semi + 1;
    }
    return got;
}

// One gate for the whole API. It runs twice on every request: in HttpServer's
// pre-body gate (on the request line + headers, before a byte of
// the body is read, so an unauthenticated 60 MB POST is refused without ever
// buffering it) and again at dispatch as defence in depth. Returns false and
// fills `res` to reject.
bool api_preflight(const Request& req, Response& res, const std::string& token,
                   int listen_port, const std::string& close_key = {},
                   const HostNames* names = nullptr) {
    // DNS-rebinding guard: a rebinding page reaches 127.0.0.1 but must
    // present the attacker's own name in Host. Only our own names - and our
    // own port - pass.
    auto host = req.headers.find("host");
    if (host != req.headers.end() && !local_authority(host->second, listen_port, false, names)) {
        fail(res, 421, "unexpected Host header");
        return false;
    }
    // CSRF guard. A browser always attaches Origin to a cross-site POST,
    // and Sec-Fetch-Site names plainly when the request came from
    // another site. Without this, any web page could drive the local API
    // - including the snapshot writer's file path. The port is compared too:
    // "http://localhost:9999" used to pass.
    auto origin = req.headers.find("origin");
    if (origin != req.headers.end() && !local_authority(origin->second, listen_port, true, names)) {
        fail(res, 403, "cross-origin request rejected");
        return false;
    }
    auto site = req.headers.find("sec-fetch-site");
    if (site != req.headers.end() && site->second == "cross-site") {
        fail(res, 403, "cross-site request rejected");
        return false;
    }
    // Require the exact JSON essence. A substring test accepts
    // "text/plain; application/json", whose MIME essence is text/plain - a
    // CORS-safelisted simple request that skips the preflight this gate is
    // supposed to force.
    if (req.method == "POST") {
        auto ct = req.headers.find("content-type");
        std::string essence;
        if (ct != req.headers.end()) {
            const std::string& raw = ct->second;
            size_t semi = raw.find(';');
            essence = raw.substr(0, semi);
            while (!essence.empty() && (essence.back() == ' ' || essence.back() == '\t'))
                essence.pop_back();
            size_t first = essence.find_first_not_of(" \t");
            if (first) essence = essence.substr(first == std::string::npos ? essence.size() : first);
            for (auto& ch : essence) ch = (char)tolower((unsigned char)ch);
        }
        if (essence != "application/json") {
            fail(res, 415, "Content-Type must be application/json");
            return false;
        }
    }
    if (token.empty()) return true;
    if (unauthenticated_entry(req.path)) return true;
    // The goodbye of a closing window; see AppSession::close_key. The key is in
    // the query because it is judged here, before any body is read.
    if (!close_key.empty() && req.method == "POST" && req.path == "/api/v1/window/closed" &&
        token_equal(req.q("key"), close_key))
        return true;
    const std::string got = presented_token(req, listen_port);
    // Constant-time compare; an address never carries the token.
    if (!token_equal(got, token)) { fail(res, 401, "unauthorized"); return false; }
    return true;
}

} // namespace

uint64_t awake_ms() {
#if defined(_WIN32)
    ULONGLONG t = 0;                       // 100 ns units, sleep excluded
    QueryUnbiasedInterruptTime(&t);
    return (uint64_t)t / 10000;
#else
    // CLOCK_MONOTONIC, which Linux does not advance during suspend either.
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
#endif
}

std::string random_key() {
    std::random_device rd;
    char buf[33] = {0};
    for (int i = 0; i < 32; i += 8) snprintf(buf + i, 9, "%08x", (unsigned)rd());
    return std::string(buf, 32);
}

std::string OpenKey::issue(uint64_t good_for_ms) {
    std::lock_guard<std::mutex> g(mu_);
    key_ = random_key();
    until_ = awake_ms() + good_for_ms;
    return key_;
}

bool OpenKey::take(const std::string& key) {
    std::lock_guard<std::mutex> g(mu_);
    if (key_.empty() || awake_ms() > until_ || !token_equal(key, key_)) return false;
    key_.clear();
    return true;
}

bool token_text_ok(const std::string& token) {
    if (token.empty() || token.size() > 1024) return false;
    for (unsigned char c : token)
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == ',' || c == ';' || c == '\\') return false;
    return true;
}

bool token_from_file(const std::string& path, std::string& token, std::string& err) {
    token.clear();
    err.clear();
    FILE* f = nullptr;
#if defined(_WIN32)
    f = _wfopen(utf8_to_wide(path).c_str(), L"rb");
    if (!f) { err = "cannot read the token file " + path; return false; }
#else
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        const std::string made = random_key(), line = made + "\n";
        fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        const bool ok = fd >= 0 && write(fd, line.data(), line.size()) == (ssize_t)line.size();
        const std::string why = strerror(errno);
        if (fd >= 0) close(fd);
        if (!ok) { err = "cannot make the token file " + path + ": " + why; return false; }
        token = made;
        return true;
    }
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        err = "cannot read the token file " + path + ": " + strerror(errno);
        if (fd >= 0) close(fd);
        return false;
    }
    if (st.st_mode & 077) {
        close(fd);
        err = "other users can read the token file " + path + "; run: chmod 600 " + path;
        return false;
    }
    f = fdopen(fd, "rb");
    if (!f) { close(fd); err = "cannot read the token file " + path; return false; }
#endif
    char buf[2049];
    std::string s(buf, fread(buf, 1, sizeof buf, f));
    fclose(f);
    if (s.rfind("\xEF\xBB\xBF", 0) == 0) s.erase(0, 3);
    s.erase(std::min(s.find_first_of("\r\n"), s.size()));
    if (!token_text_ok(s)) {
        err = "the first line of " + path + " is not a token: 1 to 1024 printable characters without "
              "spaces, quotes, commas, semicolons or backslashes";
        return false;
    }
    token = s;
    return true;
}

std::string serve_base_url(const std::string& bind, int port) {
    std::string host = bind == "0.0.0.0" ? "127.0.0.1" : bind == "::" ? "::1" : bind;
    if (host.find(':') != std::string::npos) host = "[" + host + "]";
    return "http://" + host + ":" + std::to_string(port) + "/";
}

std::string sign_in_link(const std::string& base, OpenKey& key) {
    return base + "?key=" + key.issue(600000);
}

std::string serve_greeting(const std::string& base, const std::string& token, bool made,
                           bool terminal, bool opening, OpenKey& key) {
    std::string out = "  serving " + base + "\n";
    if (token.empty()) return out + "  WARNING: --no-token - any local process can call this API\n";
    if (!terminal)
        return out + "  the sign-in link and the access token are shown in a terminal only;\n"
                     "  choose your own token with --token-file FILE\n";
    if (!opening) out += "  sign-in link " + sign_in_link(base, key) + "\n"
                         "               (works once, within 10 minutes)\n";
    if (made) out += "  access token " + token + " (a new one at every start)\n";
    return out;
}

void register_api(HttpServer& srv, const std::string& token, const std::string& data_dir,
                  bool eventlog_on, const AppOptions& app) {
    AppOptions own = app;
    register_api(srv, token, data_dir, eventlog_on, own);
}

void register_api(HttpServer& srv, const std::string& token, const std::string& data_dir,
                  bool eventlog_on, AppOptions& app) {
    const std::shared_ptr<DeleteApi> deletes = app.deletes =
        std::make_shared<DeleteApi>(app.gate, token, app.seams);
    const std::shared_ptr<const HostNames> names =
        app.routable ? std::make_shared<const HostNames>(own_host_names()) : nullptr;
    const std::string snap_root = snapshot_dir(data_dir);
    // Event log mirror for audit events (Event ID 1002). The audit file is
    // always written; eventlog_on only adds the Windows Application sink.
    audit_set_eventlog(eventlog_on);
    // M1: called by the server on the request line + headers, before the body
    // is read, so authentication happens before any payload is buffered.
    const std::string close_key = app.session ? app.session->close_key : std::string();
    srv.set_gate([&srv, token, close_key, names](const Request& req, Response& res) {
        return api_preflight(req, res, token, srv.port(), close_key, names.get());
    });
    // One response observer for the whole API: mutating actions, auth
    // failures and (when eventlog is on) every failed request leave a trace.
    // It sees the final status/body size, the peer address and the request
    // line only - never headers or bodies, so the token cannot leak here.
    srv.set_observer([token](const Request& req, const Response& res) {
        AuditEvent ev;
        ev.method = req.method;
        ev.path = req.path;
        ev.status = res.status;
        ev.remote = req.remote;
        ev.bytes = res.body.size();

        bool audited = true;
        if (res.status >= 400 && (req.path.rfind("/api/v1/delete", 0) == 0 || req.path.rfind("/api/v1/admin/", 0) == 0) &&
            res.body.find("\"code\":") != std::string::npos) {
            return;                                // written as delete.refused, with the reason
        } else if (res.status == 401 || res.status == 403) {
            ev.action = "auth.failure";
        } else if (res.status == 415 || res.status == 421) {
            ev.action = "request.rejected";
        } else if ((req.method == "POST" && req.path == "/api/v1/session" && res.status == 204) ||
                   (req.path == "/" && res.status == 303)) {
            ev.action = "session.start";
        } else if (req.method == "POST" && req.path == "/api/v1/scans") {
            ev.action = "scan.start";
        } else if (req.method == "POST" && req.path.rfind("/api/v1/scans/", 0) == 0 &&
                   req.path.size() > 9 &&
                   req.path.compare(req.path.size() - 9, 9, "/snapshot") == 0) {
            ev.action = "snapshot.write";
        } else if (req.method == "DELETE" && req.path.rfind("/api/v1/scans/", 0) == 0) {
            ev.action = "scan.delete";
        } else {
            audited = false;
        }

        if (audited) {
            audit_emit(ev, token);
            log_info(ev.action + " " + req.method + " " + req.path + " -> " +
                     std::to_string(res.status));
        } else if (res.status >= 400) {
            log_debug("request failed: " + req.method + " " + req.path + " -> " +
                      std::to_string(res.status));
            if (audit_eventlog_enabled()) {
                const std::string msg = "serve request failed: " + req.method + " " +
                                        req.path + " -> " + std::to_string(res.status) +
                                        " from " + (req.remote.empty() ? "-" : req.remote);
                eventlog_write(res.status >= 500 ? EventLevel::Error : EventLevel::Warning,
                               kEventAudit, msg);
            }
        } else {
            log_debug(req.method + " " + req.path + " -> " + std::to_string(res.status));
        }
    });
    auto auth = [&srv, token, close_key, names](HttpServer::Handler h) -> HttpServer::Handler {
        return [&srv, token, close_key, names, h](const Request& req, Response& res) {
            if (!api_preflight(req, res, token, srv.port(), close_key, names.get())) return;
            h(req, res);
        };
    };

    deletes->register_routes(srv, auth, deletes);

    // ---- static assets
    const std::string ui_file = app.prefs ? prefs_path(data_dir) : std::string();
    const std::shared_ptr<OpenKey> open_key = app.open_key;
    auto give_cookie = [&srv, token](Response& res) {
        res.headers["Cache-Control"] = "no-store";
        if (!token.empty())
            res.headers["Set-Cookie"] = token_cookie_name(srv.port()) + "=" + token +
                                        "; Path=/; HttpOnly; SameSite=Strict";
    };
    srv.route("GET", "/", [&srv, token, ui_file, open_key, give_cookie](const Request& req, Response& res) {
        // The browser we started, or the sign-in link: the key is spent here,
        // and the address it ends up on holds nothing worth reading.
        if (!token.empty() && open_key && open_key->take(req.q("key"))) {
            res.status = 303;
            res.headers["Location"] = "/";
            give_cookie(res);
            return;
        }
        const assets::Entry* e = assets::find("/index.html");
        if (!e) { res.status = 500; res.body = "assets missing"; return; }
        res.content_type = e->mime;
        res.body.assign(e->data, e->size);
        // The page itself is public, the settings are not: they hold the last
        // path and the search history, so only a caller with the token gets them.
        if (ui_file.empty()) return;
        if (!token.empty() && !token_equal(presented_token(req, srv.port()), token)) return;
        const size_t at = res.body.find(kPrefsSlot);
        if (at == std::string::npos) return;
        res.body.replace(at, strlen(kPrefsSlot), "<meta name=\"volundex-ui\" content=\"" +
                                                 html_attr(prefs_json(prefs_load(ui_file))) + "\">");
        res.headers["Cache-Control"] = "no-store";
    });
    srv.route("GET", "/app.js", [](const Request&, Response& res) {
        const assets::Entry* e = assets::find("/app.js");
        if (!e) { res.status = 404; return; }
        res.content_type = e->mime;
        res.body.assign(e->data, e->size);
    });
    srv.route("GET", "/styles.css", [](const Request&, Response& res) {
        const assets::Entry* e = assets::find("/styles.css");
        if (!e) { res.status = 404; return; }
        res.content_type = e->mime;
        res.body.assign(e->data, e->size);
    });
    // Chromium takes the app window's title bar and taskbar icon from these.
    for (const char* icon : {"/favicon.ico", "/icon.svg"})
        srv.route("GET", icon, [icon](const Request&, Response& res) {
            const assets::Entry* e = assets::find(icon);
            if (!e) { res.status = 204; return; }
            res.content_type = e->mime;
            res.body.assign(e->data, e->size);
            res.headers["Cache-Control"] = "private, max-age=86400";
        });
    srv.route("GET", "/healthz", [](const Request&, Response& res) {
        Json j;
        j.obj().key("ok").v(true).end_obj();
        send_json(res, j);
    });

    // ---- meta
    const std::shared_ptr<AppSession> session = app.session;
    srv.route("GET", "/api/v1/meta", auth([token, session, deletes](const Request&, Response& res) {
        wchar_t host[256] = {0};
        DWORD n = 256;
        GetComputerNameW(host, &n);
        Json j;
        j.obj();
        j.key("product").v("Volundex");
        j.key("version").v(VOLUNDEX_VERSION);
        j.key("host").v(wide_to_utf8(host));
#if defined(_WIN32)
        j.key("os").v("windows");
#else
        j.key("os").v("linux");
#endif
        j.key("scans").v((unsigned long long)ScanRegistry::instance().count());
        j.key("token_required").v(!token.empty());
        j.key("app").v(session != nullptr);
#if defined(_WIN32)
        j.key("reveal").v(session != nullptr);   // POST /scans/{id}/reveal works
#endif
        deletes->meta(j);
        if (session) j.key("close_key").v(session->close_key);
        if (session && !session->start_path.empty()) j.key("start_path").v(session->start_path);
#if defined(_WIN32)
        j.key("engines").obj().key("mft").v(true).key("walk").v(true).end_obj();
#else
        j.key("engines").obj().key("mft").v(false).key("walk").v(true).end_obj();
#endif
        j.end_obj();
        send_json(res, j);
    }));

    // ---- drives for the start page: local ones with a size. Network drives are
    // left out because asking one that is away for its size can take a minute.
    srv.route("GET", "/api/v1/drives", auth([session](const Request&, Response& res) {
        Json j;
        j.obj().key("drives").arr();
#if defined(_WIN32)
        const DWORD mask = GetLogicalDrives();
        for (int i = 0; i < 26; ++i) {
            if (!(mask & (1u << i))) continue;
            const std::wstring root = std::wstring(1, (wchar_t)(L'A' + i)) + L":\\";
            const UINT type = GetDriveTypeW(root.c_str());
            if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) continue;
            ULARGE_INTEGER avail{}, total{};
            if (!GetDiskFreeSpaceExW(root.c_str(), &avail, &total, nullptr) || !total.QuadPart) continue;
            wchar_t label[MAX_PATH + 1] = {0};
            GetVolumeInformationW(root.c_str(), label, MAX_PATH + 1, nullptr, nullptr, nullptr, nullptr, 0);
            j.obj().key("path").v(wide_to_utf8(root)).key("label").v(wide_to_utf8(label));
            j.key("capacity").v((unsigned long long)total.QuadPart);
            j.key("free").v((unsigned long long)avail.QuadPart).end_obj();
        }
#else
        struct statvfs vs {};
        if (statvfs("/", &vs) == 0 && vs.f_blocks) {
            j.obj().key("path").v("/").key("label").v("");
            j.key("capacity").v((unsigned long long)vs.f_blocks * vs.f_frsize);
            j.key("free").v((unsigned long long)vs.f_bavail * vs.f_frsize).end_obj();
        }
#endif
        j.end_arr();
        // Only the app knows that the reader is the one who started it.
#if defined(_WIN32)
        if (session)
            if (const wchar_t* home = _wgetenv(L"USERPROFILE")) j.key("home").v(wide_to_utf8(home));
#endif
        j.end_obj();
        send_json(res, j);
    }));

    // ---- signing in with the token itself, when a sign-in link is spent
    // auth() has checked the token by now; what is left is the cookie.
    srv.route("POST", "/api/v1/session", auth([give_cookie](const Request&, Response& res) {
        res.status = 204;
        give_cookie(res);
    }));

    // ---- display settings and the windows of the app
    if (!ui_file.empty())
        srv.route("POST", "/api/v1/ui", auth([ui_file](const Request& req, Response& res) {
            std::map<std::string, std::string> m;
            if (!prefs_parse(req.body, m)) {
                fail(res, 400, "expected one object of \"volundex.*\" keys with string values, up to 64 KB");
                return;
            }
            // --no-history promises that nothing about what was scanned stays.
            if (!history_enabled())
                for (auto it = m.begin(); it != m.end();)
                    it = it->first == "volundex.lastPath" || it->first.rfind("volundex.search", 0) == 0
                             ? m.erase(it) : std::next(it);
            if (!prefs_save(ui_file, prefs_json(m))) { fail(res, 500, "could not save the settings"); return; }
            res.status = 204;
        }));
    if (session)
        srv.route("POST", "/api/v1/window/closed", auth([session](const Request& req, Response& res) {
            if (!session->note(req.q("id"), "closed", awake_ms())) { fail(res, 400, "expected an id"); return; }
            res.status = 204;
        }));
    if (session)
        srv.route("POST", "/api/v1/window", auth([session](const Request& req, Response& res) {
            if (!session->note(jstr(req.body, "id"), jstr(req.body, "state"), awake_ms())) {
                fail(res, 400, "expected an id and the state open, frozen or closed");
                return;
            }
            res.status = 204;
        }));

    // ---- scan list / create
    srv.route("GET", "/api/v1/scans", auth([](const Request&, Response& res) {
        Json j;
        j.obj().key("scans").arr();
        for (auto& s : ScanRegistry::instance().list()) {
            j.obj();
            j.key("id").v(s->id);
            j.key("path").v(wide_to_utf8(s->path));
            // The state is read first: the worker writes engine_used and then
            // sets the state, so the text may only be touched once that says
            // the scan has ended.
            const bool ended = s->state.load() != 0;
            j.key("state").v(ended ? s->state_name() : "running");
            j.key("engine_requested").v(s->req.engine);
            j.key("engine_used").v(ended ? s->engine_used : std::string());
            j.key("started_unix").v((long long)s->started_unix);
            j.key("elapsed_s").v(s->elapsed_s(), 3);
            j.key("files").v((unsigned long long)s->stats.files.load());
            j.key("dirs").v((unsigned long long)s->stats.dirs.load());
            j.key("bytes").v((unsigned long long)s->stats.bytes.load());
            j.key("errors").v((unsigned long long)s->stats.errors.load());
            j.key("denied_opens").v((unsigned long long)s->stats.denied_opens.load());
            j.end_obj();
        }
        j.end_arr().end_obj();
        send_json(res, j);
    }));

    srv.route("POST", "/api/v1/scans", auth([snap_root, deletes](const Request& req, Response& res) {
        {
            size_t svp = 0;
            if (json_value_pos(req.body, "snapshot", svp) &&
                json_type_at(req.body, svp) != JType::String) {
                fail(res, 400, "field 'snapshot' must be a string");
                return;
            }
        }
        const std::string snap = jstr(req.body, "snapshot");
        if (!snap.empty()) {
            std::string spath, perr;
            if (!resolve_confined(snap, snap_root, spath, perr)) {
                fail(res, 400, perr.empty() ? "snapshot path is not allowed" : perr);
                return;
            }
            std::string serr;
            auto loaded = ScanRegistry::instance().open_snapshot(spath, serr);
            if (!loaded) { fail(res, 400, serr); return; }
            Json j;
            j.obj().key("id").v(loaded->id).key("path").v(wide_to_utf8(loaded->path))
                .key("engine_used").v("snapshot").end_obj();
            send_json(res, j, 201);
            return;
        }
        ScanRequest sr;
        size_t vpos = 0;
        // Type-check request fields when the key is present: a wrong JSON type
        // is a 400, never a silently dropped filter.
        if (json_value_pos(req.body, "engine", vpos) &&
            json_type_at(req.body, vpos) != JType::String) {
            fail(res, 400, "field 'engine' must be a string");
            return;
        }
        // Remaining typed scan fields: a wrong JSON type must never be
        // silently dropped as a default.
        {
            struct TCheck { const char* key; JType t; const char* what; };
            const TCheck checks[] = {
                {"threads", JType::Number, "an integer"},
                {"follow_reparse", JType::Bool, "a boolean"},
                {"include_meta", JType::Bool, "a boolean"},
                {"dedupe_hardlinks", JType::Bool, "a boolean"},
                {"only_newer", JType::String, "a string such as \"30d\""},
                {"only_owner", JType::String, "a string"},
                {"only_archive_bit", JType::Bool, "a boolean"},
            };
            for (const TCheck& c : checks) {
                size_t vp = 0;
                if (json_value_pos(req.body, c.key, vp) && json_type_at(req.body, vp) != c.t) {
                    fail(res, 400, std::string("field '") + c.key + "' must be " + c.what);
                    return;
                }
            }
        }
        sr.path = jstr(req.body, "path");
        sr.engine = jstr(req.body, "engine", "auto");
        sr.threads = (int)jint(req.body, "threads", 0);
        sr.follow_reparse = jbool(req.body, "follow_reparse", false);
        sr.include_meta = jbool(req.body, "include_meta", false);
        sr.dedupe_hardlinks = jbool(req.body, "dedupe_hardlinks", true);
        if (json_value_pos(req.body, "excludes", vpos)) {
            std::vector<std::string> ex;
            if (json_type_at(req.body, vpos) != JType::Array ||
                !json_string_array_at(req.body, vpos, ex)) {
                fail(res, 400, "field 'excludes' must be an array of strings");
                return;
            }
            sr.excludes = std::move(ex);
        }
        if (json_value_pos(req.body, "exclude_query", vpos) &&
            json_type_at(req.body, vpos) != JType::String) {
            fail(res, 400, "field 'exclude_query' must be a string");
            return;
        }
        sr.exclude_query = jstr(req.body, "exclude_query");
        // Include-only filters (see IncludeOnly in common.h): applied to the
        // finished tree in dispatch, so both engines get them for free.
        // only_ext is a JSON array of strings ("["txt"]"); a string/object is
        // refused 400 instead of being silently ignored.
        if (json_value_pos(req.body, "only_ext", vpos)) {
            std::vector<std::string> oexts;
            if (json_type_at(req.body, vpos) != JType::Array ||
                !json_string_array_at(req.body, vpos, oexts)) {
                fail(res, 400, "field 'only_ext' must be an array of strings");
                return;
            }
            for (const std::string& entry : oexts) {
                size_t i = 0;
                while (i <= entry.size()) {
                    const size_t c = entry.find(',', i);
                    std::string tok =
                        entry.substr(i, c == std::string::npos ? std::string::npos : c - i);
                    size_t b = tok.find_first_not_of(" \t");
                    size_t e = tok.find_last_not_of(" \t");
                    tok = b == std::string::npos ? std::string() : tok.substr(b, e - b + 1);
                    if (!tok.empty()) sr.include_only.exts.push_back(tok);
                    if (c == std::string::npos) break;
                    i = c + 1;
                }
            }
        }
        // only_newer: "30d" or "30" (days); w/m/y accepted and converted.
        const std::string on = jstr(req.body, "only_newer");
        if (!on.empty()) {
            size_t k = 0;
            long long num = 0, unit_days = 1;
            bool any = false;
            while (k < on.size() && on[k] >= '0' && on[k] <= '9') {
                num = num * 10 + (on[k] - '0');
                if (num > 100000) num = 100000;
                ++k;
                any = true;
            }
            if (any && k < on.size()) {
                switch (on[k]) {
                    case 'd': unit_days = 1; ++k; break;
                    case 'w': unit_days = 7; ++k; break;
                    case 'm': unit_days = 30; ++k; break;
                    case 'y': unit_days = 365; ++k; break;
                    default: break;
                }
            }
            if (!any || k != on.size()) {
                fail(res, 400, "only_newer takes a number of days, e.g. \"30d\"");
                return;
            }
            sr.include_only.newer_days = num * unit_days;
        }
        sr.include_only.owner = jstr(req.body, "only_owner");
        if (jbool(req.body, "only_archive_bit", false)) sr.include_only.archive_bit = true;
#if !defined(_WIN32)
        // Accepting a filter that cannot match would answer "0 files" with 201.
        if (!sr.include_only.owner.empty()) {
            fail(res, 400, "only_owner is not supported on Linux");
            return;
        }
        if (sr.include_only.archive_bit) {
            fail(res, 400, "only_archive_bit is not supported on Linux");
            return;
        }
#endif
        // Engine names are a closed set over the API too: reject, don't coerce
        // ("bogus"/"zip"/"" silently became auto).
        if (sr.engine != "auto" && sr.engine != "mft" && sr.engine != "walk") {
            fail(res, 400, "engine: expected auto, mft or walk (got '" + sr.engine + "')");
            return;
        }
        if (sr.threads < 0 || sr.threads > 128) sr.threads = 0;
        std::string err;
        {
            std::wstring where;
            if (normalise_target(sr.path, where, err) && deletes->busy_in(where)) {
                const del::CodeInfo& c = del::code_info("delete-in-progress");
                fail(res, c.http, c.message);
                return;
            }
        }
        auto job = ScanRegistry::instance().create(sr, err);
        if (!job) { fail(res, 400, err); return; }
        Json j;
        j.obj().key("id").v(job->id).key("path").v(wide_to_utf8(job->path)).end_obj();
        send_json(res, j, 201);
    }));

    // ---- per-scan routes: /api/v1/scans/{id}/...  (GET reads, POST snapshots)
    HttpServer::Handler scan_res = auth([snap_root, session](const Request& req, Response& res) {
        auto seg = split_path(req.path.substr(std::string("/api/v1/scans/").size()));
        if (seg.empty()) { fail(res, 404, "missing scan id"); return; }
        auto job = ScanRegistry::instance().get(seg[0]);
        if (!job) { fail(res, 404, "no such scan"); return; }

        if (seg.size() == 1) {
            Json j;
            j.obj();
            j.key("id").v(job->id);
            j.key("path").v(wide_to_utf8(job->path));
            // Read the state before the two strings. The worker writes them and
            // then sets the state; a status poll that landed in between read a
            // string that was being replaced.
            const bool ended = job->state.load() != 0;
            j.key("state").v(ended ? job->state_name() : "running");
            j.key("engine_requested").v(job->req.engine);
            j.key("engine_used").v(ended ? job->engine_used : std::string());
            j.key("error").v(ended ? job->error : std::string());
            j.key("started_unix").v((long long)job->started_unix);
            double el = job->elapsed_s();
            j.key("progress").obj();
            j.key("files").v((unsigned long long)job->stats.files.load());
            j.key("dirs").v((unsigned long long)job->stats.dirs.load());
            j.key("bytes").v((unsigned long long)job->stats.bytes.load());
            j.key("entries").v((unsigned long long)job->stats.entries.load());
            j.key("errors").v((unsigned long long)job->stats.errors.load());
            j.key("denied_opens").v((unsigned long long)job->stats.denied_opens.load());
            // Extra names of hard-linked files, and the bytes not counted again.
            j.key("links").v((unsigned long long)job->stats.links.load());
            j.key("links_saved").v((unsigned long long)job->stats.link_saved.load());
            j.key("elapsed_s").v(el, 3);
            j.key("rate_files_s").v(el > 0.05 ? (double)job->stats.entries.load() / el : 0.0, 0);
            j.key("rate_bytes_s").v(el > 0.05 ? (double)job->stats.bytes.load() / el : 0.0, 0);
            j.end_obj();
            if (job->state.load() == 1) {
                const Node& r0 = job->tree.nodes[job->tree.root];
                j.key("result").obj();
                j.key("size").v((unsigned long long)r0.size);
                j.key("alloc").v((unsigned long long)r0.alloc);
                j.key("files").v((unsigned long long)r0.files);
                j.key("dirs").v((unsigned long long)r0.dirs);
                j.key("nodes").v((unsigned long long)job->tree.nodes.size());
                j.end_obj();
                if (job->deleted_items)
                    j.key("modified").obj().key("items").v((unsigned long long)job->deleted_items)
                        .key("at").v((long long)job->deleted_unix).end_obj();
            }
            j.end_obj();
            send_json(res, j);
            return;
        }

        // What a running scan has found so far, largest first. Empty while the
        // MFT is read (folder sizes exist only at its end) and once it is over.
        if (seg[1] == "live") {
            if (req.method != "GET" && req.method != "HEAD") { fail(res, 405, "use GET"); return; }
            const bool running = job->state.load() == 0;
            const std::vector<LiveTotals::Row> rows = job->live.rows();
            std::map<uint32_t, std::vector<const LiveTotals::Row*>> below;
            for (const auto& r : rows) below[r.parent].push_back(&r);
            auto largest = [&](uint32_t key, size_t limit) {
                std::vector<const LiveTotals::Row*> v;
                auto it = below.find(key);
                if (it == below.end()) return v;
                v = it->second;
                std::stable_sort(v.begin(), v.end(), [](const LiveTotals::Row* a, const LiveTotals::Row* b) {
                    return a->bytes > b->bytes;
                });
                if (v.size() > limit) v.resize(limit);
                return v;
            };
            Json j;
            auto row = [&](const LiveTotals::Row& r) {
                j.key("key").v((unsigned long long)r.key);
                j.key("name").v(wide_to_utf8(r.name));
                j.key("is_dir").v(r.dir);
                j.key("size").v((unsigned long long)r.bytes);
                j.key("alloc").v((unsigned long long)r.alloc);
                j.key("files").v((unsigned long long)r.files);
                j.key("dirs").v((unsigned long long)r.dirs);
            };
            j.obj();
            j.key("state").v(running ? "running" : job->state_name());
            j.key("size").v((unsigned long long)job->stats.bytes.load());
            j.key("files").v((unsigned long long)job->stats.files.load());
            j.key("dirs").v((unsigned long long)job->stats.dirs.load());
            j.key("total").v((unsigned long long)below[LiveTotals::kNone].size());
            j.key("children").arr();
            for (const auto* r : largest(LiveTotals::kNone, 200)) {
                j.obj();
                row(*r);
                j.key("children").arr();
                for (const auto* k : largest(r->key, 12)) {
                    j.obj();
                    row(*k);
                    j.end_obj();
                }
                j.end_arr().end_obj();
            }
            j.end_arr().end_obj();
            send_json(res, j);
            return;
        }

        if (job->state.load() != 1) { fail(res, 409, "scan is not finished"); return; }
        const Tree& t = job->tree;

        // Show one item of the scan in Explorer. Only behind the app window: with
        // a plain `serve` the reader may sit at another computer, and the window
        // would open in front of whoever uses this one.
        if (seg[1] == "reveal" && req.method == "POST") {
            if (!session) { fail(res, 403, "only available in the Volundex app window"); return; }
#if defined(_WIN32)
            const uint32_t id = node_at_path(t, jstr(req.body, "path"));
            if (id == Node::kNoNode) { fail(res, 404, "not part of this scan"); return; }
            const std::wstring path = utf8_to_wide(t.path_of(id));
            const std::wstring full = path.compare(0, 2, L"\\\\") == 0 ? path : L"\\\\?\\" + path;
            if (GetFileAttributesW(full.c_str()) == INVALID_FILE_ATTRIBUTES) {
                const DWORD e = GetLastError();
                if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_NOT_READY) {
                    fail(res, 410, "it no longer exists");
                    return;
                }
            }
            std::string serr;
            if (!show_in_explorer(path, serr)) { fail(res, 502, serr); return; }
            res.status = 204;
#else
            fail(res, 404, "not available on Linux");
#endif
            return;
        }

        if (seg[1] == "children") {
            if (seg.size() < 3) {
                fail(res, 400, "node id must be a non-negative integer");
                return;
            }
            uint32_t nid = 0;
            if (!parse_node_id(seg[2], nid)) {
                fail(res, 400, "node id must be a non-negative integer");
                return;
            }
            if (nid >= t.nodes.size()) { fail(res, 404, "no such node"); return; }
            const Node& parent = t.nodes[nid];
            std::vector<uint32_t> kids;
            for (uint32_t c = parent.first_child; c != Node::kNoNode; c = t.nodes[c].next_sib) kids.push_back(c);
            std::string sk = req.q("sort", "size");
            bool desc = req.q("order", "desc") != "asc";
            auto cmp = [&](uint32_t a, uint32_t b) {
                const Node& x = t.nodes[a];
                const Node& y = t.nodes[b];
                if (sk == "name") {
                    std::wstring an = t.name_of(a), bn = t.name_of(b);
                    for (auto& ch : an) ch = (wchar_t)towlower(ch);
                    for (auto& ch : bn) ch = (wchar_t)towlower(ch);
                    return desc ? an > bn : an < bn;
                }
                if (sk == "files") return desc ? x.files > y.files : x.files < y.files;
                if (sk == "mtime") return desc ? x.mtime > y.mtime : x.mtime < y.mtime;
                if (sk == "alloc") return desc ? x.alloc > y.alloc : x.alloc < y.alloc;
                if (sk == "dirs") return desc ? x.dirs > y.dirs : x.dirs < y.dirs;
                return desc ? x.size > y.size : x.size < y.size;
            };
            std::stable_sort(kids.begin(), kids.end(), cmp);
            size_t off = (size_t)std::max<long long>(0, req.qi("offset", 0));
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 500), 1, 5000);
            if (off > kids.size()) off = kids.size();
            size_t end = std::min(kids.size(), off + lim);
            // ?owner=1 annotates every row with its owner. Resolving one owner
            // is a GetNamedSecurityInfoW plus a LookupAccountSidW (~50 us), so
            // it is opt-in: the UI asks for it when the Owners view or the
            // Owner column is on. A file row reports the owner of the folder
            // that holds it, which is exactly what the report writers' owner
            // column does (see OwnerCache in report.cpp); a folder row reports
            // its own owner and falls back to the folder being listed when the
            // security lookup is refused, so a locked-down child still answers
            // something true instead of nothing.
            const std::string ownq = req.q("owner");
            const bool with_owner = ownq == "1" || ownq == "true";
            std::string dir_owner;
            if (with_owner) dir_owner = owner_of_path(t.path_of(nid));
            Json j;
            j.obj();
            j.key("node").obj();
            j.key("id").v((unsigned long long)nid);
            j.key("name").v(t.utf8_name(nid));
            j.key("path").v(t.path_of(nid));
            j.key("size").v((unsigned long long)parent.size);
            j.key("alloc").v((unsigned long long)parent.alloc);
            j.key("files").v((unsigned long long)parent.files);
            j.key("dirs").v((unsigned long long)parent.dirs);
            j.key("errors").v((unsigned long long)parent.errors);
            j.key("mtime").v((long long)parent.mtime);
            j.key("newest").v((long long)parent.newest);
            j.key("flags").v((unsigned long long)parent.flags);
            if (with_owner) j.key("owner").v(dir_owner);
            j.end_obj();
            j.key("total").v((unsigned long long)kids.size());
            j.key("offset").v((unsigned long long)off);
            j.key("children").arr();
            for (size_t i = off; i < end; ++i) {
                double pct = parent.size ? 100.0 * (double)t.nodes[kids[i]].size / (double)parent.size : 0.0;
                std::string own;
                const std::string* ownp = nullptr;
                if (with_owner) {
                    if (t.nodes[kids[i]].is_dir()) own = owner_of_path(t.path_of(kids[i]));
                    if (own.empty()) own = dir_owner;
                    ownp = &own;
                }
                node_json(j, t, kids[i], pct, ownp);
            }
            j.end_arr().end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "tree") {
            uint32_t nid = 0;
            if (req.query.count("node")) {
                if (!parse_node_id(req.q("node"), nid)) {
                    fail(res, 400, "node id must be a non-negative integer");
                    return;
                }
                if (nid >= t.nodes.size()) { fail(res, 404, "no such node"); return; }
            }
            int depth = (int)std::clamp<long long>(req.qi("depth", 4), 1, 12);
            int budget = (int)std::clamp<long long>(req.qi("max_nodes", 8000), 100, 40000);
            Json j;
            emit_tree(j, t, nid, 0, depth, budget, t.nodes[t.root].size);
            send_json(res, j);
            return;
        }

        if (seg[1] == "search") {
            std::wstring q = utf8_to_wide(req.q("q"));
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 200), 1, 2000);
            bool glob = q.find(L'*') != std::wstring::npos || q.find(L'?') != std::wstring::npos;
            // The needle is folded once per request; names are folded as they are
            // read, so the whole-tree walk below allocates nothing per node.
            std::wstring needle;
            needle.reserve(q.size());
            for (wchar_t c : q) needle.push_back(fold_w(c));
            Json j;
            j.obj().key("results").arr();
            size_t found = 0;
            bool truncated = false;
            if (!q.empty()) {
                const uint32_t total = (uint32_t)t.nodes.size();
                for (uint32_t i = 0; i < total; ++i) {
                    const Node& n = t.nodes[i];
                    if (n.is_dir() && i == t.root) continue;
                    // Read the name where it already lives. name_of()/utf8_name()
                    // returned a fresh wstring per node and made a miss cost half a
                    // second; the offsets are range-checked exactly as they were.
                    const size_t off = n.name_off, len = n.name_len;
                    const bool inside = off <= t.names.size() && len <= t.names.size() - off;
                    const wchar_t* nm = inside ? t.names.data() + off : L"";
                    const size_t nlen = inside ? len : 0;
                    // Wildcards go through match_glob(), which owns the pattern
                    // semantics; that branch has to hand it a wstring, so only a
                    // pattern containing '*' or '?' pays for one per node.
                    bool hit = glob ? match_glob(q, std::wstring(nm, nlen))
                                    : icontains_blob(nm, nlen, needle.data(), needle.size());
                    if (!hit) continue;
                    if (found >= lim) { truncated = true; break; }
                    ++found;
                    j.obj();
                    j.key("id").v((unsigned long long)i);
                    j.key("name").v(inside ? wide_to_utf8(std::wstring(nm, nlen)) : std::string());
                    j.key("path").v(t.path_of(i));
                    j.key("size").v((unsigned long long)t.nodes[i].size);
                    j.key("mtime").v((long long)t.nodes[i].mtime);
                    j.key("is_dir").v(t.nodes[i].is_dir());
                    j.end_obj();
                }
            }
            j.end_arr().key("truncated").v(truncated).end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "find") {
            // Contract: the /search result shape, so the UI can point at
            // either endpoint unchanged. ?q= is the query language
            // (property:operator:value with AND/OR/parens - see query.h);
            // without q, the legacy flags (name, min_size, older_than, kind)
            // compile into the same predicate engine, so the two surfaces
            // cannot drift apart. A malformed q is a 400 that names the byte
            // offset and what was expected there.
            const std::string qraw = req.q("q");
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 200), 1, 2000);
            QueryError qe;
            std::unique_ptr<Query> q;
            if (!qraw.empty()) {
                q = Query::compile(qraw, qe);
            } else {
                const std::string lg = req.q("name");
                const uint64_t ms = (uint64_t)std::max<long long>(0, req.qi("min_size", 0));
                const long long ot = req.qi("older_than", 0);
                q = Query::from_legacy(lg, ms, ot, req.q("kind"), qe);
            }
            if (!q) {
                fail(res, 400, "query error at offset " + std::to_string(qe.offset) + ": " +
                                   qe.message);
                return;
            }
            // Multi-root ("search across several roots at
            // once"): ?roots=<id>,<id> (GET) or {"roots":["s1","s2"]} (POST
            // body) sweeps each named scan's finished tree with the same
            // compiled query and reports the owning root on every hit. The
            // two forms merge when both are given. An unknown id is a 400
            // and an unfinished one a 409: a half-built tree is not
            // searchable.
            std::vector<std::shared_ptr<ScanJob>> roots;
            {
                std::vector<std::string> ids = jarr(req.body, "roots");
                const std::string rraw = req.q("roots");
                if (!rraw.empty()) {
                    size_t i = 0;
                    while (i <= rraw.size()) {
                        const size_t c = rraw.find(',', i);
                        std::string tok =
                            rraw.substr(i, c == std::string::npos ? std::string::npos : c - i);
                        const size_t b = tok.find_first_not_of(" \t");
                        const size_t e = tok.find_last_not_of(" \t");
                        tok = b == std::string::npos ? std::string() : tok.substr(b, e - b + 1);
                        if (!tok.empty()) ids.push_back(tok);
                        if (c == std::string::npos) break;
                        i = c + 1;
                    }
                }
                for (const std::string& id : ids) {
                    auto rj = ScanRegistry::instance().get(id);
                    if (!rj) { fail(res, 400, "no such scan: " + id); return; }
                    if (rj->state.load() != 1) {
                        fail(res, 409, "scan is not finished: " + id);
                        return;
                    }
                    roots.push_back(std::move(rj));
                }
            }
            Json j;
            j.obj().key("query").v(qraw.empty() ? std::string("(legacy flags)") : qraw);
            if (!roots.empty()) {
                j.key("roots").arr();
                for (const auto& rj : roots)
                    j.obj().key("scan").v(rj->id).key("path").v(wide_to_utf8(rj->path)).end_obj();
                j.end_arr();
            }
            j.key("results").arr();
            size_t found = 0;
            bool truncated = false;
            // Content-search bookkeeping accumulates across the request's
            // sweeps: find_by_query resets its per-thread counters at entry,
            // so each sweep's contribution is added up here and the exhausted
            // latch is remembered if any root hit it.
            bool any_content = false, any_exhausted = false;
            uint64_t total_cbytes = 0, total_cfiles = 0;
            auto note_content = [&]() {
                bool ex = false;
                uint64_t b = 0, f = 0;
                if (query_content_budget_state(ex, b, f)) {
                    any_content = true;
                    total_cbytes += b;
                    total_cfiles += f;
                    if (ex) any_exhausted = true;
                }
            };
            // One sweep per tree; every hit carries its root (and, in the
            // multi-root form, its scan id) so a caller can tell which tree
            // answered. Each sweep gets the remaining limit and its own
            // content-search budget (find_by_query resets the per-thread
            // sweep counters at entry, so N roots cap at N x the budget -
            // each root is bounded on its own).
            auto sweep_one = [&](const Tree& tt, const ScanJob* rj) {
                const size_t remaining = lim > found ? lim - found : 0;
                if (remaining == 0) { truncated = true; return; }
                std::vector<FindHit> part;
                bool tr = false;
                find_by_query(tt, *q, remaining, part, tr);
                note_content();
                const std::string root_s = tt.path_of(tt.root);
                for (const FindHit& h : part) {
                    j.obj();
                    j.key("id").v((unsigned long long)h.id);
                    j.key("name").v(h.name);
                    j.key("path").v(h.path);
                    j.key("size").v((unsigned long long)h.size);
                    j.key("mtime").v((long long)h.mtime);
                    j.key("is_dir").v(h.is_dir);
                    if (!h.ext.empty()) j.key("ext").v(h.ext);
                    j.key("root").v(root_s);
                    if (rj) j.key("scan").v(rj->id);
                    j.end_obj();
                }
                found += part.size();
                if (tr) truncated = true;
            };
            if (roots.empty()) {
                sweep_one(t, nullptr);
            } else {
                for (const auto& rj : roots) {
                    if (found >= lim) { truncated = true; break; }
                    sweep_one(rj->tree, rj.get());
                }
            }
            j.end_arr().key("truncated").v(truncated);
            // Present exactly when this request's sweeps did content work:
            // files opened and bytes read in total across the roots, and
            // whether any root's budget latched (later content comparisons
            // then do not match - the clean stop, never a hang).
            if (any_content) {
                j.key("content_files_read").v((unsigned long long)total_cfiles);
                j.key("content_bytes_read").v((unsigned long long)total_cbytes);
                j.key("content_budget_exhausted").v(any_exhausted);
            }
            j.end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "meta") {
            // Metadata filters:
            // document and camera properties extracted read-only from the
            // files this scan saw, bounded at 32 MB per file, reparse points
            // refused. ?q= is the query language - the five metadata
            // properties (author/title/company/camera/software) combined with
            // the twelve base ones, e.g. `author~anna`, `company:=Contoso`,
            // `camera:contains:EOS ext:=.jpg`. Without q every metadata-
            // capable file is a candidate and the rows carry whatever the
            // file offered. Extraction is I/O bound like owner: one bounded
            // read per candidate node, cached per node id for the life of the
            // compiled query, and skipped with a reason for directories,
            // reparse points, oversized and metadata-incapable files.
            std::string root_s = t.path_of(t.root);
            if (!root_s.empty() && root_s.back() != VOLUNDEX_SEP[0]) root_s += VOLUNDEX_SEP[0];

            const std::string qraw = req.q("q");
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 100), 1, 2000);
            std::vector<FindHit> hits;
            bool truncated = false;
            size_t files_seen = 0;
            if (!qraw.empty()) {
                QueryError qe;
                auto q = Query::compile(qraw, qe);
                if (!q) {
                    fail(res, 400, "query error at offset " + std::to_string(qe.offset) +
                                       ": " + qe.message);
                    return;
                }
                find_by_query(t, *q, lim, hits, truncated);
                files_seen = hits.size();
            } else {
                // No filter: sweep the files whose extension can carry
                // metadata and keep the first `lim` rows that have a field.
                // Single pass, no cache needed.
                hits.reserve(lim + 1);
                const uint32_t total = (uint32_t)t.nodes.size();
                for (uint32_t i = 0; i < total; ++i) {
                    const Node& n = t.nodes[i];
                    if (n.is_dir() || n.size == 0) continue;
                    if (n.flags & (NF_REPARSE | NF_HARDLINK)) continue;
                    std::string ext;
                    node_extension(t, i, ext);
                    if (ext.size() > 1 && ext[0] == '.') ext.erase(0, 1);
                    else if (ext == "(none)") ext.clear();
                    if (!meta_ext_supported(ext)) continue;
                    if (hits.size() >= lim) { truncated = true; break; }
                    FindHit h;
                    h.id = i;
                    h.name = t.utf8_name(i);
                    h.path = t.path_of(i);
                    h.size = n.size;
                    h.mtime = n.mtime;
                    h.ext = "." + ext;
                    hits.push_back(std::move(h));
                }
                files_seen = hits.size();
            }

            Json j;
            j.obj().key("query").v(qraw.empty() ? std::string("(any metadata)") : qraw);
            j.key("results").arr();
            size_t with_meta = 0;
            for (const FindHit& h : hits) {
                const Node& n = t.nodes[h.id];
                // Double-checked containment, same insurance as /grep and
                // /content: the tree walk already guarantees it, the test
                // makes the guarantee independent of that invariant.
                const std::string p = t.path_of(h.id);
                if (!path_under(p, root_s)) continue;
                // Re-extraction for output costs one bounded read per row
                // (rows are capped by limit); the predicate's own cache is
                // private to the compiled query.
                const MetaProps mp = meta_extract_file(p, n.size);
                const bool any = !mp.author.empty() || !mp.title.empty() ||
                                 !mp.company.empty() || !mp.camera.empty() ||
                                 !mp.software.empty();
                if (!any) continue;
                ++with_meta;
                j.obj();
                j.key("id").v((unsigned long long)h.id);
                j.key("path").v(p);
                j.key("name").v(t.utf8_name(h.id));
                j.key("size").v((unsigned long long)h.size);
                j.key("mtime").v((long long)h.mtime);
                j.key("ext").v(h.ext);
                if (!mp.author.empty()) j.key("author").v(mp.author);
                if (!mp.title.empty()) j.key("title").v(mp.title);
                if (!mp.company.empty()) j.key("company").v(mp.company);
                if (!mp.camera.empty()) j.key("camera").v(mp.camera);
                if (!mp.software.empty()) j.key("software").v(mp.software);
                if (!mp.last_modified_by.empty()) j.key("last_modified_by").v(mp.last_modified_by);
                if (!mp.created.empty()) j.key("created").v(mp.created);
                if (!mp.modified.empty()) j.key("modified").v(mp.modified);
                if (!mp.skipped.empty()) j.key("skipped").v(mp.skipped);
                j.end_obj();
            }
            j.end_arr();
            j.key("candidates").v((unsigned long long)files_seen);
            j.key("with_meta").v((unsigned long long)with_meta);
            j.key("truncated").v(truncated);
            j.end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "top") {
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 100), 1, 5000);
            Json j;
            j.obj().key("files").arr();
            for (auto& f : largest_files(t, lim)) {
                j.obj();
                j.key("path").v(f.path);
                j.key("size").v((unsigned long long)f.size);
                j.key("alloc").v((unsigned long long)f.alloc);
                j.key("mtime").v((long long)f.mtime);
                j.key("ext").v(f.ext);
                j.end_obj();
            }
            j.end_arr().end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "extensions") {
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 50), 1, 500);
            Json j;
            j.obj().key("extensions").arr();
            for (auto& e : by_extension(t, lim)) {
                j.obj();
                j.key("ext").v(e.first);
                j.key("bytes").v((unsigned long long)e.second.first);
                j.key("files").v((unsigned long long)e.second.second);
                j.end_obj();
            }
            j.end_arr().end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "ages") {
            // Optional ?bounds=30,365,1095,1825 (days, ascending) re-buckets a
            // finished scan on caller-supplied cut points. It reads the
            // in-memory tree only - no file IO, no rescan - so the UI can
            // redraw the age axis while the user edits it. Without bounds, or
            // with a malformed list, the historical six buckets are emitted
            // unchanged, which is why the default response stays byte-identical.
            std::vector<int64_t> cuts;
            bool custom = false;
            const std::string braw = req.q("bounds");
            if (!braw.empty()) {
                // Count comma-separated tokens first: more than 50 cuts is a
                // 400 instead of silently truncating while echoing every cut,
                // and an empty token (trailing/double comma) is
                // malformed and falls back to the default buckets below.
                size_t tokens = 1;
                for (char c : braw) if (c == ',') ++tokens;
                if (tokens > 50) {
                    fail(res, 400, "bounds accepts at most 50 cuts");
                    return;
                }
                int64_t prev = 0;
                bool bad = false;
                size_t i = 0;
                while (i <= braw.size()) {
                    const size_t c = braw.find(',', i);
                    std::string tok = braw.substr(i, c == std::string::npos ? std::string::npos : c - i);
                    size_t b = tok.find_first_not_of(" \t");
                    size_t e2 = tok.find_last_not_of(" \t");
                    tok = (b == std::string::npos) ? std::string() : tok.substr(b, e2 - b + 1);
                    char* endp = nullptr;
                    const long long v = tok.empty() ? 0 : strtoll(tok.c_str(), &endp, 10);
                    if (tok.empty() || !endp || *endp != 0 || v <= prev || v > 365000) { bad = true; break; }
                    cuts.push_back((int64_t)v);
                    prev = (int64_t)v;
                    if (c == std::string::npos) break;
                    i = c + 1;
                }
                if (!bad && !cuts.empty()) custom = true;
                else cuts.clear();
            }
            Json j;
            j.obj().key("buckets").arr();
            if (custom) {
                // Same inclusion rule as by_age(): every file once, no directories,
                // an unknown mtime landing in the oldest bucket.
                const size_t nb = cuts.size() + 1;
                std::vector<uint64_t> by(nb, 0), fc(nb, 0);
                const int64_t now = (int64_t)std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch()).count();
                for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                    const Node& nd = t.nodes[i];
                    if (nd.is_dir() || (nd.flags & NF_HARDLINK)) continue;   // zero-byte files do belong to a band
                    size_t b = nb - 1;
                    if (nd.mtime > 0) {
                        const int64_t age_days = (now - nd.mtime) / 86400;
                        for (size_t k = 0; k < cuts.size(); ++k) {
                            if (age_days < cuts[k]) { b = k; break; }
                        }
                    }
                    by[b] += nd.size;
                    fc[b] += 1;
                }
                for (size_t k = 0; k < nb; ++k) {
                    std::string label;
                    if (k == 0) label = "< " + age_word(cuts[0]);
                    else if (k == nb - 1) label = "\xE2\x89\xA5 " + age_word(cuts[nb - 2]);
                    else label = age_word(cuts[k - 1]) + " \xE2\x80\x93 " + age_word(cuts[k]);
                    j.obj();
                    j.key("bucket").v(label);
                    j.key("bytes").v((unsigned long long)by[k]);
                    j.key("files").v((unsigned long long)fc[k]);
                    j.end_obj();
                }
                j.end_arr().key("bounds").v(braw).end_obj();
                send_json(res, j);
                return;
            }
            for (auto& b : by_age(t)) {
                j.obj();
                j.key("bucket").v(b.first);
                j.key("bytes").v((unsigned long long)b.second.first);
                j.key("files").v((unsigned long long)b.second.second);
                j.end_obj();
            }
            j.end_arr().end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "dupes") {
            uint64_t min_size = (uint64_t)std::max<long long>(1, req.qi("min_size", 1 << 20));
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 100), 1, 1000);
            Json j;
            j.obj();
            uint64_t wasted = 0;
            auto groups = find_duplicates(t, min_size, lim, 200);
            for (auto& g : groups) wasted += g.wasted;
            j.key("groups").arr();
            for (auto& g : groups) {
                j.obj();
                j.key("size").v((unsigned long long)g.size);
                j.key("count").v((unsigned long long)g.files.size());
                j.key("wasted").v((unsigned long long)g.wasted);
                j.key("files").arr();
                for (auto& f : g.files) {
                    j.obj();
                    j.key("path").v(f.path);
                    j.key("size").v((unsigned long long)f.size);
                    j.key("mtime").v((long long)f.mtime);
                    j.end_obj();
                }
                j.end_arr().end_obj();
            }
            j.end_arr();
            j.key("total_wasted").v((unsigned long long)wasted);
            j.end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "history") {
            const int limit = (int)std::clamp<long long>(req.qi("limit", 50), 1, 1000);
            res.content_type = "application/json; charset=utf-8";
            res.body = history_json(t.path_of(t.root), limit);
            return;
        }

        if (seg[1] == "grep") {
            // B3b: /grep answers "does this string occur in a scanned file",
            // read with the server's privileges - a content oracle. Bounded
            // here: only files inside the scan root that was requested (the
            // tree already guarantees this; the prefix test is cheap
            // insurance), a hard cap on matches, a wall-clock deadline on top
            // of the byte budget, and the response carries no offsets - only
            // which paths match.
            //
            // RESIDUAL RISK, accepted and documented: an authenticated local
            // caller can still binary-search the *content* of any file under
            // the scan root by issuing successive queries ("needle", "needle
            // a", "needle ab", ...) and watching which paths stay in the match
            // list. That is inherent to a yes/no content search; the caps
            // below make it slow (one round trip per ~10 s of scanning) but
            // cannot make it impossible. If that is unacceptable for a
            // deployment, gate this route off entirely.
            constexpr size_t kGrepMatchCap = 200;          // hard cap, query cannot raise it
            constexpr int kGrepTimeBudgetS = 10;           // wall clock, on top of the byte budget
            std::string needle = req.q("q");
            if (needle.size() < 2) { fail(res, 400, "q must be at least 2 characters"); return; }
            size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 100), 1, kGrepMatchCap);
            uint64_t per_file = (uint64_t)std::clamp<long long>(req.qi("max_bytes", 4 << 20), 4096, 16 << 20);
            uint64_t budget = (uint64_t)std::clamp<long long>(req.qi("budget", 512 << 20), 1 << 20, 1ull << 30);
            uint64_t min_size = (uint64_t)std::max<long long>(0, req.qi("min_size", 1));
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(kGrepTimeBudgetS);
            // Scan-root containment: every node path is built by walking down
            // from the root, so this cannot fail for well-formed trees - it is
            // here so the guarantee does not depend on that invariant.
            // (UTF-8 aware: folding only 'A'-'Z' never touches continuation
            // bytes, so multi-byte names compare byte-exactly.)
            std::string root_s = t.path_of(t.root);
            if (!root_s.empty() && root_s.back() != VOLUNDEX_SEP[0]) root_s += VOLUNDEX_SEP[0];
            auto under_root = [&](const std::string& p) {
                if (p.size() < root_s.size()) return false;
                for (size_t i = 0; i < root_s.size(); ++i) {
                    char a = p[i], b = root_s[i];
                    if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                    if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
                    if (a != b) return false;
                }
                return true;
            };
            Json j;
            j.obj().key("matches").arr();
            size_t found = 0;
            uint64_t scanned = 0, files = 0;
            bool exhausted = false;
            for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                if (files % 64 == 0 &&
                    std::chrono::steady_clock::now() >= deadline) {
                    exhausted = true;                       // time budget, reported
                    break;                                  // through budget_exhausted
                }
                const Node& n = t.nodes[i];
                if (n.is_dir() || n.size < min_size || n.size == 0) continue;
                if (n.flags & NF_HARDLINK) continue;
                if (!under_root(t.path_of(i))) continue;
                if (scanned >= budget || found >= lim) { exhausted = scanned >= budget; break; }
                ++files;
                bool opened = false;
                if (file_contains(t.path_of(i), needle, per_file, opened)) {
                    ++found;
                    j.obj();
                    j.key("path").v(t.path_of(i));
                    j.key("size").v((unsigned long long)n.size);
                    j.key("mtime").v((long long)n.mtime);
                    j.end_obj();
                }
                if (opened) scanned += std::min<uint64_t>(per_file, n.size);
            }
            j.end_arr();
            j.key("files_scanned").v((unsigned long long)files);
            j.key("bytes_scanned").v((unsigned long long)scanned);
            j.key("budget_exhausted").v(exhausted);
            j.end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "content") {
            // Search inside files: plain text, HTML, Office Open XML and a
            // best-effort PDF path (see content.h for the format contract and
            // the caps). Same content-oracle residual risk as /grep above,
            // plus excerpts, which answer "needle a" with more than a path
            // list - the caps below bound how fast that can be driven, and
            // deployments that cannot accept it should gate this route off.
            // Every candidate path is double-checked against the scan root
            // here (the tree walk already guarantees it; the guarantee does
            // not depend on that invariant) and again inside ContentSearch.
            std::string root_s = t.path_of(t.root);
            if (!root_s.empty() && root_s.back() != VOLUNDEX_SEP[0]) root_s += VOLUNDEX_SEP[0];

            const std::string q = req.q("q");
            if (q.size() < 2) { fail(res, 400, "q must be at least 2 characters"); return; }
            ContentOptions o;
            o.root = root_s;
            o.query = q;
            o.regex = req.q("regex") == "1" || req.q("regex") == "true";
            o.limit = (size_t)std::clamp<long long>(req.qi("limit", 100), 1, 200);
            const std::string eraw = req.q("ext");
            if (!eraw.empty()) {
                size_t i = 0;
                while (i <= eraw.size()) {
                    const size_t c = eraw.find(',', i);
                    std::string tok = eraw.substr(i, c == std::string::npos ? std::string::npos : c - i);
                    size_t b = tok.find_first_not_of(" \t");
                    size_t e = tok.find_last_not_of(" \t");
                    tok = b == std::string::npos ? std::string() : tok.substr(b, e - b + 1);
                    if (!tok.empty() && tok[0] == '.') tok = tok.substr(1);
                    if (!tok.empty()) o.exts.push_back(tok);
                    if (c == std::string::npos) break;
                    i = c + 1;
                }
            }
            ContentSearch cs;
            std::string cerr;
            if (!cs.init(o, cerr)) { fail(res, 400, cerr); return; }
            for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                if (cs.res.matches >= o.limit) { cs.res.truncated = true; break; }
                if (cs.budget_exhausted()) break;
                const Node& n = t.nodes[i];
                if (n.is_dir() || n.size == 0) continue;
                if (n.flags & NF_HARDLINK) continue;
                const std::string p = t.path_of(i);
                if (!path_under(p, root_s)) continue;
                cs.scan_file(p, n.size, n.mtime);
            }
            Json j;
            j.obj();
            j.key("query").v(o.query);
            j.key("regex").v(o.regex);
            j.key("results").arr();
            for (const auto& r : cs.res.rows) {
                j.obj();
                j.key("path").v(r.path);
                j.key("name").v(file_name_of(r.path));
                j.key("size").v((unsigned long long)r.size);
                j.key("mtime").v((long long)r.mtime);
                j.key("skipped").v(r.skipped);
                if (r.skipped) {
                    j.key("reason").v(r.reason);
                } else {
                    j.key("offset").v((unsigned long long)r.offset);
                    j.key("excerpt").v(r.excerpt);
                    if (r.partial) j.key("partial").v(true);
                }
                j.end_obj();
            }
            j.end_arr();
            j.key("matches").v((unsigned long long)cs.res.matches);
            j.key("files_seen").v((unsigned long long)cs.res.files_seen);
            j.key("files_read").v((unsigned long long)cs.res.files_read);
            j.key("truncated").v(cs.res.truncated);
            j.key("budget_exhausted").v(cs.res.budget_exhausted);
            if (!cs.res.error.empty()) j.key("error").v(cs.res.error);
            j.end_obj();
            send_json(res, j);
            return;
        }

        if (seg[1] == "export") {
            std::string fmt = req.q("format", "csv");
            // Per-export column scoping:
            //   ?format=csv&columns=name,size,owner&depth=3&min_size=1M&elements=folders
            // The query is parsed by the same helper the CLI uses, so the two
            // front ends cannot drift apart. Empty parameters mean "default",
            // and a bad value is a 400 that names the allowed set.
            const std::string nh = req.q("no_headers");
            ReportOptions ro;
            std::string oerr;
            if (!report_options_from_params(req.q("columns"), req.q("depth"), req.q("min_size"),
                                            req.q("elements"),
                                            nh == "1" || nh == "true" || nh == "yes", ro, oerr)) {
                fail(res, 400, oerr);
                return;
            }
            ReportMeta m;
            m.root = t.path_of(t.root);
            m.engine = job->engine_used;
            wchar_t host[256] = {0};
            DWORD hn = 256;
            GetComputerNameW(host, &hn);
            m.host = wide_to_utf8(host);
            m.scanned_unix = job->started_unix;
            m.elapsed_s = job->res.elapsed_s;
            m.denied_opens = job->stats.denied_opens.load();
            if (fmt == "json") {
                res.content_type = "application/json; charset=utf-8";
                res.body = report_json(t, m, ro);
            } else if (fmt == "html") {
                res.content_type = "text/html; charset=utf-8";
                res.body = report_html(t, m, ro);
            } else if (fmt == "pdf") {
                res.content_type = "application/pdf";
                res.body = report_pdf(t, m, ro);
            } else if (fmt == "xlsx") {
                res.content_type = "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet";
                res.body = report_xlsx(t, m, ro);
            } else if (fmt == "xml") {
                res.content_type = "application/xml; charset=utf-8";
                res.body = report_xml(t, m, ro);
            } else if (fmt == "csv") {
                res.content_type = "text/csv; charset=utf-8";
                res.body = report_csv(t, m, ro);
            } else if (fmt == "sqlite") {
                res.content_type = "application/vnd.sqlite3";
                res.body = report_sqlite(t, m, ro);
            } else {
                fail(res, 400, "format must be one of csv, json, html, pdf, xlsx, xml, sqlite");
                return;
            }
            res.headers["Content-Disposition"] =
                std::string("attachment; filename=\"volundex-report.") + fmt + "\"";
            return;
        }

        if (seg[1] == "snapshot" && req.method == "POST") {
            // B3: the body path used to be written wherever the request said,
            // which under a service account is an arbitrary SYSTEM file write.
            // Every path now goes through resolve_confined() against the one
            // snapshot directory; anything outside (absolute, .., \??\, UNC,
            // drive-relative) is a 400 and the body path is never opened.
            std::string target = jstr(req.body, "path");
            if (target.empty()) {
                target = snap_root + VOLUNDEX_SEP + std::to_string(job->started_unix) + ".volundex";
            } else {
                std::string resolved, perr;   // separate: out would clear raw if aliased
                if (!resolve_confined(target, snap_root, resolved, perr)) {
                    fail(res, 400, perr.empty() ? "snapshot path is not allowed" : perr);
                    return;
                }
                target = std::move(resolved);
            }
            std::string err;
            SnapshotProvenance prov;
            prov.refused_entries = job->res.refused;
            prov.depth_capped = job->res.depth_capped;
            prov.warnings = job->res.warnings;
            if (job->res.depth_capped) {
                std::lock_guard<std::mutex> g(job->stats.err_mu);
                if (!job->stats.depth_note.empty()) prov.warnings.push_back(job->stats.depth_note);
            }
            if (!snapshot_save(t, target, err, UsnCheckpoint(), prov)) { fail(res, 500, err); return; }
            int64_t mt = 0;
            uint64_t sz = 0;
            file_mtime(target, mt, sz);
            Json j;
            j.obj().key("path").v(target).key("bytes").v((unsigned long long)sz).end_obj();
            send_json(res, j, 201);
            return;
        }

        fail(res, 404, "unknown scan resource");
    });
    srv.route("GET", "/api/v1/scans/", scan_res);
    srv.route("POST", "/api/v1/scans/", scan_res);

    srv.route("DELETE", "/api/v1/scans/", auth([](const Request& req, Response& res) {
        auto seg = split_path(req.path.substr(std::string("/api/v1/scans/").size()));
        if (seg.empty()) { fail(res, 400, "missing scan id"); return; }
        if (!ScanRegistry::instance().get(seg[0])) {
            fail(res, 404, "no such scan");
            return;
        }
        ScanRegistry::instance().remove(seg[0]);
        Json j;
        j.obj().key("cancelled").v(true).end_obj();
        send_json(res, j);
    }));

    // ---- archives: read-only inspection of a zip that lives inside a scanned
    // root. Nothing here writes, extracts or fetches: the entry route decodes one
    // entry in memory under a cap the client may lower but never raise, and it
    // always answers as an attachment (an archive can hold HTML, and rendering it
    // on the API origin would be a scripting hole).
    srv.route("GET", "/api/v1/archive", auth([](const Request& req, Response& res) {
        std::string apath, perr;
        if (!resolve_archive_path(req.q("path"), apath, perr)) { fail(res, 400, perr); return; }
        ZipArchive ar;
        std::string err;
        if (!zip_open(apath, ar, err)) { fail(res, 400, err); return; }
        const size_t off = (size_t)std::max<long long>(0, req.qi("offset", 0));
        const size_t lim = (size_t)std::clamp<long long>(req.qi("limit", 2000), 1, 20000);
        archive_json(res, ar, off, lim);
    }));

    srv.route("GET", "/api/v1/archive/entry", auth([](const Request& req, Response& res) {
        constexpr uint64_t kEntryCap = 16ull << 20;   // hard: ?max_bytes= can only lower it
        std::string apath, perr;
        if (!resolve_archive_path(req.q("path"), apath, perr)) { fail(res, 400, perr); return; }
        const std::string name = req.q("name");
        if (name.empty()) { fail(res, 400, "name is required"); return; }
        ZipArchive ar;
        std::string err;
        if (!zip_open(apath, ar, err)) { fail(res, 400, err); return; }
        const ZipEntry* e = zip_find(ar, name);
        if (!e) { fail(res, 404, "no entry named \"" + error_detail(name) + "\" in this archive"); return; }
        if (e->is_dir) { fail(res, 400, "entry is a directory"); return; }
        if (e->encrypted) {
            fail(res, 415, "entry is encrypted; Volundex reads archives but does not decrypt them");
            return;
        }
        if (!e->supported) {
            fail(res, 415, "entry uses " + zip_method_name(e->method) +
                               "; Volundex decodes stored and deflate entries only");
            return;
        }
        uint64_t cap = kEntryCap;
        if (req.query.count("max_bytes")) {
            const long long want = req.qi("max_bytes", (long long)cap);
            if (want > 0) cap = std::min<uint64_t>(cap, (uint64_t)want);
        }
        if (e->size > cap) {
            fail(res, 413, "entry is " + std::to_string(e->size) + " bytes, above the " +
                               std::to_string(cap) + "-byte response cap");
            return;
        }
        std::string bytes;
        if (!zip_read_entry(apath, *e, bytes, err, cap)) { fail(res, 400, err); return; }
        res.content_type = "application/octet-stream";
        res.headers["Content-Disposition"] =
            "attachment; filename=\"" + ascii_file_name(e->name) + "\"";
        res.headers["X-Volundex-Entry-Crc32"] = hex8(e->crc32);
        res.headers["X-Volundex-Entry-Size"] = std::to_string(e->size);
        res.body = std::move(bytes);
    }));

    // ---- snapshots
    srv.route("GET", "/api/v1/snapshots", auth([snap_root](const Request&, Response& res) {
        Json j;
        j.obj().key("snapshots").arr();
        std::error_code ec;
        std::string d = snap_root;
        for (auto& e : std::filesystem::directory_iterator(std::filesystem::path(utf8_to_wide(d)), ec)) {
            if (ec) break;
            if (!e.is_regular_file()) continue;
            std::string p = wide_to_utf8(e.path().wstring());
            // The extension includes the dot: a file named "scan.volundex" has the
            // last seven characters ".volundex". Comparing against "volundex" here
            // meant the snapshot list was always empty and the Diff tab could
            // never find anything.
            if (!is_snapshot_name(p)) continue;
            int64_t mt = 0;
            uint64_t sz = 0;
            file_mtime(p, mt, sz);
            std::string root, serr;
            snapshot_header(p, root, serr);
            j.obj();
            j.key("path").v(p);
            j.key("name").v(file_name_of(p));
            j.key("size").v((unsigned long long)sz);
            j.key("mtime").v((long long)mt);
            j.key("root").v(root);
            j.end_obj();
        }
        j.end_arr().end_obj();
        send_json(res, j);
    }));

    srv.route("POST", "/api/v1/diff", auth([snap_root](const Request& req, Response& res) {
        // Same confined resolver as the snapshot writer:
        // loading "\??\C:\...\x.volundex" used to pass and "\??\UNC\..." would
        // have reached the SMB redirector. Snapshot files must now live in the
        // snapshot directory.
        std::string ap, bp, perr;
        if (!resolve_confined(jstr(req.body, "a_path"), snap_root, ap, perr) ||
            !resolve_confined(jstr(req.body, "b_path"), snap_root, bp, perr)) {
            fail(res, 400, perr.empty() ? "snapshot paths must be local files inside the snapshot directory" : perr);
            return;
        }
        Tree a, b;
        std::string err;
        if (!snapshot_load(ap, a, err)) { fail(res, 400, "a: " + err); return; }
        if (!snapshot_load(bp, b, err)) { fail(res, 400, "b: " + err); return; }
        auto entries = snapshot_diff(a, b, 200);
        Json j;
        j.obj();
        j.key("from").obj().key("root").v(a.path_of(0)).key("total").v((unsigned long long)a.nodes[0].size).end_obj();
        j.key("to").obj().key("root").v(b.path_of(0)).key("total").v((unsigned long long)b.nodes[0].size).end_obj();
        j.key("total_delta").v((long long)((long long)b.nodes[0].size - (long long)a.nodes[0].size));
        j.key("groups").arr();
        for (auto& e : entries) {
            j.obj();
            j.key("path").v(e.path);
            j.key("from").v((unsigned long long)e.from);
            j.key("to").v((unsigned long long)e.to);
            j.key("delta").v((long long)((long long)e.to - (long long)e.from));
            j.key("kind").v(e.kind);
            j.end_obj();
        }
        j.end_arr().end_obj();
        send_json(res, j);
    }));

    // ---- read-only history and schedules (UX review P1-6). These only read
    // files inside the data directory: history.tsv (the store every scan
    // appends to) and tasks\*.json (written by `volundex schedule`). No writes,
    // no schtasks invocation, no network. A missing or malformed file/plan is
    // an empty list, not an error: both files are optional before first use.
    const std::string data_root = data_root_dir(data_dir);

    srv.route("GET", "/api/v1/history", auth([data_root](const Request& req, Response& res) {
        const long long lim = std::clamp<long long>(req.qi("limit", 100), 1, 500);
        std::vector<HistoryRow> rows = read_history_rows(data_root);
        std::stable_sort(rows.begin(), rows.end(), [](const HistoryRow& a, const HistoryRow& b) {
            return a.ts > b.ts;
        });
        if ((long long)rows.size() > lim) rows.resize((size_t)lim);
        Json j;
        j.obj().key("entries").arr();
        for (const HistoryRow& r : rows) {
            j.obj();
            j.key("ts").v((long long)r.ts);
            j.key("time").v(iso_utc_time(r.ts));
            j.key("path").v(r.path);
            j.key("bytes").v((unsigned long long)r.bytes);
            j.key("allocated").v((unsigned long long)r.allocated);
            j.key("files").v((unsigned long long)r.files);
            j.key("folders").v((unsigned long long)r.folders);
            j.end_obj();
        }
        j.end_arr().end_obj();
        send_json(res, j);
    }));

    srv.route("GET", "/api/v1/schedules", auth([data_root](const Request&, Response& res) {
        const std::vector<ScheduleRow> rows = read_schedule_rows(data_root);
        Json j;
        j.obj().key("schedules").arr();
        for (const ScheduleRow& r : rows) {
            const SchedulePlan& p = r.plan;
            j.obj();
            j.key("name").v(p.name);
            j.key("path").v(p.path);
            j.key("time").v(p.time);
            j.key("weekly").v(p.weekly);
            j.key("day").v(p.day);
            j.key("every").v((long long)p.every_minutes);
            j.key("every_minutes").v((long long)p.every_minutes);
            j.key("snapshot").v(p.snapshot);
            j.key("exports").arr();
            for (const std::string& f : p.exports) j.v(f);
            j.end_arr();
            j.key("export_dir").v(p.export_dir);
            j.key("export_out").v(p.export_out);
            j.key("keep").v((long long)p.keep);
            j.key("compare").v(p.compare);
            j.key("title").v(p.title);
            j.key("separator").v(p.separator);
            j.key("columns").v(p.columns);
            j.key("depth").v((long long)p.depth);
            j.key("min_size").v(p.min_size);
            j.key("elements").v(p.elements);
            j.key("nogui").v(p.nogui);
            j.key("date_names").v(p.date_names);
            j.key("plan_file").v(r.plan_file);
            j.end_obj();
        }
        j.end_arr().end_obj();
        send_json(res, j);
    }));

    // ---- metrics
    srv.route("GET", "/metrics", auth([](const Request&, Response& res) {
        std::string o;
        o += "# HELP volundex_scans Number of scans retained in memory\n# TYPE volundex_scans gauge\n";
        o += "volundex_scans " + std::to_string(ScanRegistry::instance().count()) + "\n";
        o += "# HELP volundex_scan_files Files seen by the last scan of that id\n# TYPE volundex_scan_files gauge\n";
        o += "# HELP volundex_scan_bytes Logical bytes seen by that scan\n# TYPE volundex_scan_bytes gauge\n";
        o += "# HELP volundex_scan_done Scan finished (1) or not (0)\n# TYPE volundex_scan_done gauge\n";
        o += "# HELP volundex_scan_duration_seconds Wall-clock seconds the scan took\n# TYPE volundex_scan_duration_seconds gauge\n";
        o += "# HELP volundex_scan_errors Entries that could not be read (access denied or vanished)\n# TYPE volundex_scan_errors gauge\n";
        o += "# HELP volundex_scan_denied_opens Directory opens refused with Windows error 5\n# TYPE volundex_scan_denied_opens gauge\n";
        o += "# HELP volundex_scan_files_per_second Files per second for that scan\n# TYPE volundex_scan_files_per_second gauge\n";
        for (auto& s : ScanRegistry::instance().list()) {
            std::string safe_path;
            for (char c : s->req.path) safe_path += (c == '"' || c == '\\' || c == '\n') ? '_' : c;
            std::string lbl = "{id=\"" + s->id + "\",path=\"" + safe_path + "\"}";
            o += "volundex_scan_files" + lbl + " " + std::to_string(s->stats.files.load()) + "\n";
            o += "volundex_scan_bytes" + lbl + " " + std::to_string(s->stats.bytes.load()) + "\n";
            o += "volundex_scan_done" + lbl + " " + (s->state.load() == 1 ? "1" : "0") + "\n";
            const double secs = s->state.load() != 0 ? s->res.elapsed_s : 0.0;
            o += "volundex_scan_duration_seconds" + lbl + " " + std::to_string(secs) + "\n";
            o += "volundex_scan_errors" + lbl + " " + std::to_string(s->stats.errors.load()) + "\n";
            o += "volundex_scan_denied_opens" + lbl + " " + std::to_string(s->stats.denied_opens.load()) + "\n";
            const double rate = secs > 0 ? (double)s->stats.files.load() / secs : 0.0;
            o += "volundex_scan_files_per_second" + lbl + " " + std::to_string(rate) + "\n";
        }
        res.content_type = "text/plain; version=0.0.4; charset=utf-8";
        res.body = o;
    }));
}

// ------------------------------------------------------------------- selftest
namespace {

// Minimal blocking HTTP client for the checks below: one request in, the whole
// response out. Both sides use Connection: close, so read-until-EOF is exact.
bool tcp_connect(int port, SOCKET& out) {
    out = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (out == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((u_short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(out, (sockaddr*)&a, sizeof a) != 0) { closesocket(out); return false; }
    const DWORD t = 3000;
    setsockopt(out, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof t);
    setsockopt(out, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof t);
    return true;
}

bool send_all(SOCKET s, const char* p, size_t n) {
    size_t sent = 0;
    while (sent < n) {
        const int w = ::send(s, p + sent, (int)(n - sent), 0);
        if (w <= 0) return false;
        sent += (size_t)w;
    }
    return true;
}

std::string http_roundtrip(int port, const std::string& req, double* secs = nullptr) {
    std::string out;
    SOCKET s = INVALID_SOCKET;
    if (!tcp_connect(port, s)) return out;
    const auto t0 = std::chrono::steady_clock::now();
    if (send_all(s, req.data(), req.size())) {
        char buf[4096];
        for (;;) {
            const int n = ::recv(s, buf, sizeof buf, 0);
            if (n <= 0) break;
            out.append(buf, (size_t)n);
            if (out.size() > (1u << 22)) break;
        }
    }
    if (secs)
        *secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    closesocket(s);
    return out;
}

} // namespace

std::string http_roundtrip_for_selftest(int port, const std::string& req) { return http_roundtrip(port, req); }

// Selftest group for the HTTP API surface. The target/prefix checks are pure
// function; the protocol checks boot the real server on a scratch port in the
// 8950-8999 band and talk raw HTTP, the way a hostile client would.
// Where the platform keeps history.tsv, so the suite can point it at scratch.
#if defined(_WIN32)
#define SELFTEST_DATA_ENV L"LOCALAPPDATA"
#define SELFTEST_HISTORY  "\\Volundex\\history.tsv"
#else
#define SELFTEST_DATA_ENV L"VOLUNDEX_DATA_DIR"
#define SELFTEST_HISTORY  "/history.tsv"
#endif

bool api_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // ---- Every device/UNC spelling is refused or resolved
    // consistently. The bug was ordering: the \\?\ strip ran before the \??\ prefix
    // and UNC refusals, so \\?\UNC\host\share became the relative-looking
    // "UNC\host\share" and slipped past both.
    {
        std::wstring out;
        std::string err;
        auto refuses = [&](const char* in, const char* needle) {
            err.clear();
            const bool refused = !normalise_target(in, out, err);
            return refused && std::string(err).find(needle) != std::string::npos;
        };
#if defined(_WIN32)
        check("target/unc-plain",
              refuses("\\\\evil-host\\share", "UNC"), err);
        check("target/unc-long",
              refuses("\\\\?\\UNC\\evil-host\\share", "UNC"), err);
        check("target/unc-long-lower",
              refuses("\\\\?\\unc\\evil-host\\share", "UNC"), err);
        check("target/unc-dfs",
              refuses("\\\\?\\UNC\\evil-host\\share\\deep", "UNC"), err);
        check("target/device-nt",
              refuses("\\??\\C:\\Windows", "\\??"), err);
        check("target/device-bare",
              refuses("\\\\.", "UNC"), err);
        check("target/device-other",
              refuses("\\\\.\\PhysicalDrive0", "device"), err);
#else
        // None of the Windows spellings means anything here: each is the name
        // of a file that does not exist, never "/evil-host/share" or "/Windows".
        check("target/windows-unc", refuses("\\\\evil-host\\share", "does not exist"), err);
        check("target/windows-extended", refuses("\\\\?\\C:\\etc", "does not exist"), err);
        check("target/windows-device", refuses("\\\\.\\C:\\", "does not exist"), err);
        check("target/windows-drive-path", refuses("C:\\etc", "does not exist"), err);
        check("target/windows-drive-root", refuses("C:\\", "does not exist"), err);
        check("target/windows-rooted", refuses("\\etc", "does not exist"), err);
        check("target/root", normalise_target("/", out, err) && out == L"/", err);
        check("target/trailing-slash", normalise_target("/etc/", out, err) && out == L"/etc", err);
#endif

        // The spellings that must keep working.
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::string temp = wide_to_utf8(tmp);
        err.clear();
        check("target/normal",
              normalise_target(temp, out, err) && !out.empty(), err);
#if defined(_WIN32)
        err.clear();
        check("target/long-path",
              normalise_target("\\\\?\\C:\\Windows", out, err), err);
        err.clear();
        check("target/device-drive",
              normalise_target("\\\\.\\C:\\", out, err) && out == L"C:\\", err);
        err.clear();
        check("target/drive-root",
              normalise_target("C:\\", out, err) && out == L"C:\\", err);
#endif
    }

    // ---- Error text is bounded and never absolute.
    check("err/detail-leaf", error_detail("C:" VOLUNDEX_SEP "no" VOLUNDEX_SEP "such" VOLUNDEX_SEP "dir" VOLUNDEX_SEP "zzz") == "zzz",
          error_detail("C:" VOLUNDEX_SEP "no" VOLUNDEX_SEP "such" VOLUNDEX_SEP "dir" VOLUNDEX_SEP "zzz"));
    check("err/detail-empty", error_detail("C:" VOLUNDEX_SEP) == "(no name)");
    check("err/detail-bounded", error_detail(std::string(500, 'x')).size() == 67);
    check("err/cap-message", cap_message(std::string(1000, 'y')).size() == 243);
    check("err/cap-message-short", cap_message("short") == "short");

    // ---- the app ends with its windows, and only then
    {
        using S = AppSession;
        S s;
        s.begin(1000);
        check("app/waits-for-first-window", !s.should_exit(1000 + S::kFirstWindowMs - 1));
        check("app/gives-up-without-window", s.should_exit(1000 + S::kFirstWindowMs));
        check("app/open-accepted", s.note("a", "open", 2000) && s.windows() == 1);
        check("app/bad-state-refused", !s.note("b", "minimised", 2000) && !s.note("", "open", 2000) &&
                                           !s.note(std::string(65, 'x'), "open", 2000) && s.windows() == 1);
        check("app/open-stays", !s.should_exit(2000 + S::kSilentMs - 1));
        uint64_t t = 2000;
        for (int i = 0; i < 600; ++i) s.note("a", "open", t += 60000);   // hidden: one beat a minute
        check("app/minimised-for-hours-stays", !s.should_exit(t + 60000));
        s.note("a", "frozen", t);
        check("app/suspended-stays", !s.should_exit(t + S::kSilentMs * 10));
        check("app/suspended-resumes", s.note("a", "open", t += S::kSilentMs * 10) && s.windows() == 1);
        s.note("a", "closed", t);
        s.note("a2", "open", t + 800);
        check("app/reload-stays", !s.should_exit(t + S::kReloadGraceMs + 900));
        s.note("b", "open", t + 1000);
        s.note("a2", "closed", t + 2000);
        check("app/second-window-stays", !s.should_exit(t + 60000));
        s.note("b", "closed", t + 70000);
        check("app/closed-waits-for-reload", !s.should_exit(t + 70000 + S::kReloadGraceMs - 1));
        check("app/closed-exits", s.should_exit(t + 70000 + S::kReloadGraceMs));
        S k;
        k.begin(0);
        k.note("a", "open", 10);
        check("app/killed-browser-exits", !k.should_exit(10 + S::kSilentMs) &&
                                              k.should_exit(10 + S::kSilentMs + S::kReloadGraceMs));
        S z;
        z.begin(0);
        z.note("a", "frozen", 10);
        check("app/suspended-forever-exits", !z.should_exit(10 + S::kFrozenMs) &&
                                                 z.should_exit(10 + S::kFrozenMs + S::kReloadGraceMs));
        S m;
        m.begin(0);
        bool all = true;
        for (size_t i = 0; i < S::kMaxWindows; ++i) all = all && m.note("w" + std::to_string(i), "open", 1);
        check("app/window-limit", all && !m.note("one-more", "open", 1) && m.note("w0", "open", 1));
    }
    {
        std::map<std::string, std::string> m;
        check("ui/parse", prefs_parse(" {\"volundex.theme\" : \"dark\", \"volundex.x\":\"a\\\"b\\\\\"}\n", m) &&
                              m.size() == 2 && m["volundex.theme"] == "dark" && m["volundex.x"] == "a\"b\\");
        check("ui/parse-empty", prefs_parse("{}", m) && m.empty());
        const char* bad[] = {"", "[]", "{", "{\"volundex.a\":1}", "{\"volundex.a\":\"b\"", "{\"volundex.a\":\"b\"}x",
                             "{\"theme\":\"dark\"}", "{\"volundex.a\":{\"b\":\"c\"}}", "{\"volundex.a\":\"b\",}",
                             "{\"volundex.a\":\"\\x\"}", "{\"volundex.a\":\"line\nbreak\"}"};
        const char* reasons[] = {"empty", "array", "truncated", "number", "unclosed", "trailing",
                                 "foreign-key", "nested", "comma", "escape", "newline"};
        static_assert(std::size(reasons) == std::size(bad));
        for (size_t i = 0; i < std::size(bad); ++i)
            check((std::string("ui/refuse-") + reasons[i]).c_str(), !prefs_parse(bad[i], m), bad[i]);
        check("ui/refuse-large", !prefs_parse("{\"volundex.a\":\"" + std::string(kMaxPrefs, 'x') + "\"}", m));
        check("ui/attr-escape", html_attr("\"><script>&'") == "&quot;&gt;&lt;script&gt;&amp;&#39;");
        const assets::Entry* e = assets::find("/index.html");
        check("ui/page-has-slot", e && std::string(e->data, e->size).find(kPrefsSlot) != std::string::npos);
    }

    // ---- live-server checks
    WSADATA wsa;
    const bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    check("serve/winsock", wsa_ok);
    if (wsa_ok) {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::string data_dir =
            wide_to_utf8(tmp) + "volundex-selftest-api-" + std::to_string(GetCurrentProcessId());
        const std::string tok = "selftest-token";
        // Keep the live-server tests' audit trail in scratch space, never in
        // the user's %LOCALAPPDATA%\Volundex\audit.log.
        const std::string audit_path = data_dir + VOLUNDEX_SEP "audit-selftest.log";
        DeleteFileW(utf8_to_wide(audit_path).c_str());
        std::string saved_audit_env;
        bool had_audit_env = false;
        if (const wchar_t* olda = _wgetenv(L"VOLUNDEX_AUDIT_LOG")) {
            had_audit_env = true;
            saved_audit_env = wide_to_utf8(olda);
        }
        _wputenv_s(L"VOLUNDEX_AUDIT_LOG", utf8_to_wide(audit_path).c_str());
        HttpServer srv;
        AppOptions aopt;
        aopt.prefs = true;
        aopt.session = std::make_shared<AppSession>();
        aopt.session->start_path = "C:\\Start here";
        aopt.session->close_key = "close-me";
        aopt.session->begin(awake_ms());
        aopt.open_key = std::make_shared<OpenKey>();
        register_api(srv, tok, data_dir, false, aopt);
        // Scratch band only (8950-8999): other live tests use ports in
        // 8880-8949 and must never be touched from here.
        bool started = false;
        std::string serr;
        for (int port = 8950; port <= 8999 && !started; ++port) {
            serr.clear();
            started = srv.start("127.0.0.1", port, serr);
        }
        check("serve/started", started, serr);
        if (started) {
            const int port = srv.port();
            const std::string host = "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
            const std::string closeh = "Connection: close\r\n\r\n";

            // ---- reopen a saved scan as a browsable target: POST
            // /api/v1/scans {"snapshot": name} loads a snapshot from the
            // confined snapshot directory into the registry as a finished job.
            {
                Tree st;
                const std::wstring sr = L"C:\\open-selftest";
                st.names.assign(sr);
                st.nodes[st.root].name_len = (uint32_t)sr.size();
                st.nodes[st.root].flags = NF_DIR;
                const uint32_t sf = st.add_node(st.root, L"a.bin", 5, NF_NONE);
                st.nodes[sf].size = 123;
                st.nodes[sf].alloc = 128;
                st.aggregate();
                std::string serr;
                const std::string snap_path = data_dir + VOLUNDEX_SEP "snapshots" VOLUNDEX_SEP "open-selftest.volundex";
                const bool saved = snapshot_save(st, snap_path, serr);
                const std::string body = "{\"snapshot\":\"open-selftest.volundex\"}";
                const std::string req = "POST /api/v1/scans HTTP/1.1\r\n" + host +
                                        "Authorization: Bearer " + tok + "\r\n" +
                                        "Content-Type: application/json\r\n" +
                                        "Content-Length: " + std::to_string(body.size()) +
                                        "\r\nConnection: close\r\n\r\n" + body;
                const std::string resp = saved ? http_roundtrip(port, req) : std::string();
                check("snapshot/open-api",
                      saved && resp.find("HTTP/1.1 201") == 0 &&
                          resp.find("\"engine_used\":\"snapshot\"") != std::string::npos &&
                          resp.find("\"id\":\"s") != std::string::npos,
                      saved ? resp.substr(0, 120) : serr);
                // Leave the registry and snapshot directory exactly as the
                // later list/empty checks expect them.
                const size_t ip = resp.find("\"id\":\"");
                if (ip != std::string::npos) {
                    const size_t b = ip + 6;
                    const size_t e = resp.find('"', b);
                    if (e != std::string::npos)
                        ScanRegistry::instance().remove(resp.substr(b, e - b));
                }
                DeleteFileW(utf8_to_wide(snap_path).c_str());
            }

            // ---- The auth scheme is case-insensitive.
            const auto bearer_probe = [&](const std::string& scheme) {
                const std::string req = "GET /api/v1/meta HTTP/1.1\r\n" + host +
                                        "Authorization: " + scheme + " " + tok + "\r\n" + closeh;
                return http_roundtrip(port, req);
            };
            check("auth/bearer-lower", bearer_probe("bearer").find("HTTP/1.1 200") == 0);
            check("auth/bearer-upper", bearer_probe("BEARER").find("HTTP/1.1 200") == 0);
            check("auth/bearer-mixed", bearer_probe("BeArEr").find("HTTP/1.1 200") == 0);
            check("auth/bearer-wrong-token",
                  http_roundtrip(port, "GET /api/v1/meta HTTP/1.1\r\n" + host +
                                           "Authorization: bearer wrong\r\n" + closeh)
                      .find("HTTP/1.1 401") == 0);
            check("auth/bearer-exact-still-works",
                  bearer_probe("Bearer").find("HTTP/1.1 200") == 0);

            // ---- HEAD on a GET route - same headers, no body.
            const std::string hz_get =
                http_roundtrip(port, "GET /healthz HTTP/1.1\r\n" + host + closeh);
            const std::string hz_head =
                http_roundtrip(port, "HEAD /healthz HTTP/1.1\r\n" + host + closeh);
            const size_t hz_split = hz_get.find("\r\n\r\n");
            check("head/healthz-status", hz_head.find("HTTP/1.1 200") == 0, hz_head.substr(0, 40));
            check("head/healthz-no-body", hz_head.find("\r\n\r\n") + 4 == hz_head.size());
            check("head/healthz-same-headers",
                  hz_split != std::string::npos &&
                      hz_get.substr(0, hz_split) == hz_head.substr(0, hz_head.find("\r\n\r\n")),
                  "headers must match GET");
            const std::string meta_head =
                http_roundtrip(port, "HEAD /api/v1/meta HTTP/1.1\r\n" + host +
                                         "Authorization: Bearer " + tok + "\r\n" + closeh);
            check("head/meta-status", meta_head.find("HTTP/1.1 200") == 0, meta_head.substr(0, 40));
            check("head/meta-no-body", meta_head.find("\r\n\r\n") + 4 == meta_head.size());
            check("head/unknown-still-404",
                  http_roundtrip(port, "HEAD /api/v1/nope HTTP/1.1\r\n" + host +
                                         "Authorization: Bearer " + tok + "\r\n" + closeh)
                      .find("HTTP/1.1 404") == 0);
            check("head/still-authenticated",
                  http_roundtrip(port, "HEAD /api/v1/meta HTTP/1.1\r\n" + host + closeh)
                      .find("HTTP/1.1 401") == 0);

            // ---- The header cap tolerates one recv overshoot
            // and nothing beyond. kMaxHeader + kMaxRecv is the acceptance line.
            const std::string junk1 = "GET /healthz HTTP/1.1\r\n" + host + "X-Junk: " +
                                      std::string(66 * 1024, 'a') + "\r\n\r\n";
            check("http/header-cap-one-recv-ok",
                  http_roundtrip(port, junk1).find("HTTP/1.1 200") == 0);
            const std::string junk2 = "GET /healthz HTTP/1.1\r\n" + host + "X-Junk: " +
                                      std::string(128 * 1024, 'a') + "\r\n\r\n";
            check("http/header-cap-beyond-refused",
                  http_roundtrip(port, junk2).find("HTTP/1.1") == std::string::npos);

            // ---- No absolute path, no 40 KB echo in a 4xx body.
            const std::string big_path =
#if defined(_WIN32)
                "{\"path\":\"C:\\\\no\\\\such\\\\dir\\\\zzz" + std::string(40000, 'x') + "\"}";
#else
                "{\"path\":\"/no/such/dir/zzz" + std::string(40000, 'x') + "\"}";
#endif
            const std::string bad_scan = http_roundtrip(
                port, "POST /api/v1/scans HTTP/1.1\r\n" + host +
                          "Authorization: Bearer " + tok +
                          "\r\nContent-Type: application/json\r\nContent-Length: " +
                          std::to_string(big_path.size()) + "\r\n" + closeh + big_path);
            const size_t bb = bad_scan.find("\r\n\r\n");
            const std::string bad_body = bb == std::string::npos ? "" : bad_scan.substr(bb + 4);
            check("err/bad-request-400", bad_scan.find("HTTP/1.1 400") == 0,
                  bad_scan.substr(0, 40));
            check("err/bad-request-bounded", bad_body.size() < 400,
                  std::to_string(bad_body.size()) + " bytes");
            check("err/bad-request-no-abs-path",
                  bad_body.find("C:") == std::string::npos &&
                      bad_body.find("Users") == std::string::npos,
                  bad_body.substr(0, 120));
            check("err/bad-request-no-scan-created",
                  http_roundtrip(port, "GET /api/v1/scans HTTP/1.1\r\n" + host +
                                           "Authorization: Bearer " + tok + "\r\n" + closeh)
                          .find("\"scans\":[]") != std::string::npos);

            // ---- audit trail + API-scan history (selftest group `audit`,
            // exercised here against the real loopback server).
            auto read_text = [](const std::string& path, std::string& out) {
                out.clear();
                FILE* f = nullptr;
                _wfopen_s(&f, utf8_to_wide(path).c_str(), L"rb");
                if (!f) return false;
                char buf[4096];
                size_t n = 0;
                while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
                fclose(f);
                return true;
            };
            auto api_req = [&](const std::string& method, const std::string& path,
                               const std::string& body) {
                std::string req = method + " " + path + " HTTP/1.1\r\n" + host +
                                  "Authorization: Bearer " + tok + "\r\n";
                if (method == "POST") req += "Content-Type: application/json\r\n";
                if (!body.empty() || method == "POST")
                    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
                req += "Connection: close\r\n\r\n";
                if (!body.empty()) req += body;
                return http_roundtrip(port, req);
            };
            auto extract_id = [](const std::string& r) {
                const size_t p = r.find("\"id\":\"");
                if (p == std::string::npos) return std::string();
                const size_t a = p + 6;
                const size_t b = r.find('"', a);
                return b == std::string::npos ? std::string() : r.substr(a, b - a);
            };
            auto resp_body = [](const std::string& r) {
                const size_t p = r.find("\r\n\r\n");
                return p == std::string::npos ? std::string() : r.substr(p + 4);
            };
            const std::string target_dir = data_dir + VOLUNDEX_SEP "scan-target";
            CreateDirectoryW(utf8_to_wide(target_dir).c_str(), nullptr);
            {
                const std::string target_file = target_dir + VOLUNDEX_SEP "a.txt";
                FILE* tf = nullptr;
                _wfopen_s(&tf, utf8_to_wide(target_file).c_str(), L"wb");
                if (tf) { fputs("hello-audit", tf); fclose(tf); }
            }
            {
                const std::string target_file = target_dir + VOLUNDEX_SEP "b.bin";
                FILE* tf = nullptr;
                _wfopen_s(&tf, utf8_to_wide(target_file).c_str(), L"wb");
                if (tf) { fputs("hello-b", tf); fclose(tf); }
            }
            // ---- the API engine field is a closed set
            // (auto|mft|walk); an unknown value is refused 400, never coerced
            // to auto.
            {
                const std::string bogus_body = "{\"path\":\"" + Json::esc(target_dir) +
                                               "\",\"engine\":\"bogus\"}";
                const std::string bogus_resp = api_req("POST", "/api/v1/scans", bogus_body);
                check("api/scan-engine-bogus-400",
                      bogus_resp.find("HTTP/1.1 400") == 0 &&
                          bogus_resp.find("engine: expected auto, mft or walk") !=
                              std::string::npos,
                      bogus_resp.substr(0, 120));
            }
            const std::string fake_local = data_dir + VOLUNDEX_SEP "localappdata";
            CreateDirectoryW(utf8_to_wide(fake_local).c_str(), nullptr);
            std::string saved_local;
            bool had_local = false;
            if (const wchar_t* oldl = _wgetenv(SELFTEST_DATA_ENV)) {
                had_local = true;
                saved_local = wide_to_utf8(oldl);
            }
            _wputenv_s(SELFTEST_DATA_ENV, utf8_to_wide(fake_local).c_str());
            const std::string hist_path = fake_local + SELFTEST_HISTORY;
            DeleteFileW(utf8_to_wide(hist_path).c_str());

            const std::string scan_body = "{\"path\":\"" + Json::esc(target_dir) + "\"}";
            const std::string scan_resp = api_req("POST", "/api/v1/scans", scan_body);
            const std::string scan_id = extract_id(scan_resp);
            check("audit/api-scan-accepted",
                  scan_resp.find("HTTP/1.1 201") == 0 && !scan_id.empty(),
                  scan_resp.substr(0, 80));
            auto poll_done = [&](const std::string& id) {
                for (int i = 0; i < 120; ++i) {
                    const std::string r = api_req("GET", "/api/v1/scans/" + id, "");
                    if (r.find("\"state\":\"done\"") != std::string::npos) return r;
                    if (r.find("\"state\":\"error\"") != std::string::npos) return r;
                    Sleep(50);
                }
                return std::string();
            };
            const std::string done = poll_done(scan_id);
            check("audit/api-scan-done", done.find("\"state\":\"done\"") != std::string::npos);

            std::string hist_text;
            const bool hist_read = read_text(hist_path, hist_text);
            check("audit/api-history-row",
                  hist_read && hist_text.find("scan-target") != std::string::npos,
                  hist_read ? std::to_string(hist_text.size()) + " bytes" : "no history file");
            int hist_tabs = -1;
            if (hist_read) {
                const size_t at = hist_text.find("scan-target");
                if (at != std::string::npos) {
                    const size_t ls0 = hist_text.rfind('\n', at);
                    const size_t ls = ls0 == std::string::npos ? 0 : ls0 + 1;
                    const size_t le = hist_text.find('\n', at);
                    const size_t lend = le == std::string::npos ? hist_text.size() : le;
                    hist_tabs = 0;
                    for (size_t i = ls; i < lend; ++i)
                        if (hist_text[i] == '\t') ++hist_tabs;
                }
            }
            check("audit/api-history-columns", hist_tabs == 5,
                  std::to_string(hist_tabs) + " tab(s)");
            const size_t hist_size_before = hist_text.size();

            // history_set_enabled(false) is what `serve --no-history` calls;
            // a second API scan must leave history.tsv byte-identical.
            history_set_enabled(false);
            const std::string scan2_resp = api_req("POST", "/api/v1/scans", scan_body);
            const std::string scan2_id = extract_id(scan2_resp);
            poll_done(scan2_id);
            std::string hist_after;
            read_text(hist_path, hist_after);
            check("audit/api-history-no-history",
                  !scan2_id.empty() && hist_after.size() == hist_size_before,
                  std::to_string(hist_after.size()) + " vs " +
                      std::to_string(hist_size_before));
            history_set_enabled(true);

            // ---- typed fields, DELETE semantics,
            // embedded NUL / illegal snapshot names, strict node ids, numeric
            // query defaults and cookie-name matching.
            {
                auto scan_post = [&](const std::string& extra) {
                    return api_req("POST", "/api/v1/scans",
                                   "{\"path\":\"" + Json::esc(target_dir) + "\"" + extra + "}");
                };
                // Wrong-typed filters are 400, never silently dropped.
                const std::string exstr = scan_post(",\"excludes\":\"*.txt\"");
                check("api/scan-excludes-string-400",
                      exstr.find("HTTP/1.1 400") == 0 &&
                          exstr.find("field 'excludes' must be an array of strings") !=
                              std::string::npos,
                      exstr.substr(0, 120));
                const std::string exobj = scan_post(",\"excludes\":{\"a\":\"*.txt\"}");
                check("api/scan-excludes-object-400",
                      exobj.find("HTTP/1.1 400") == 0 &&
                          exobj.find("field 'excludes' must be an array of strings") !=
                              std::string::npos,
                      exobj.substr(0, 120));
                const std::string oestr = scan_post(",\"only_ext\":\"txt\"");
                check("api/scan-only-ext-string-400",
                      oestr.find("HTTP/1.1 400") == 0 &&
                          oestr.find("field 'only_ext' must be an array of strings") !=
                              std::string::npos,
                      oestr.substr(0, 120));
                const std::string eqnum = scan_post(",\"exclude_query\":123");
                check("api/scan-exclude-query-number-400",
                      eqnum.find("HTTP/1.1 400") == 0 &&
                          eqnum.find("field 'exclude_query' must be a string") !=
                              std::string::npos,
                      eqnum.substr(0, 120));
                const std::string engnum = scan_post(",\"engine\":123");
                check("api/scan-engine-number-400",
                      engnum.find("HTTP/1.1 400") == 0 &&
                          engnum.find("field 'engine' must be a string") !=
                              std::string::npos,
                      engnum.substr(0, 120));

                // The remaining typed scan fields are checked
                // too, so none of them can be silently dropped as a default.
                const std::string ownnum = scan_post(",\"only_owner\":5");
                check("api/scan-only-owner-number-400",
                      ownnum.find("HTTP/1.1 400") == 0 &&
                          ownnum.find("field 'only_owner' must be a string") !=
                              std::string::npos,
                      ownnum.substr(0, 120));
                const std::string thrstr = scan_post(",\"threads\":\"abc\"");
                check("api/scan-threads-string-400",
                      thrstr.find("HTTP/1.1 400") == 0 &&
                          thrstr.find("field 'threads' must be an integer") !=
                              std::string::npos,
                      thrstr.substr(0, 120));
                const std::string archstr = scan_post(",\"only_archive_bit\":\"yes\"");
                check("api/scan-only-archive-bit-string-400",
                      archstr.find("HTTP/1.1 400") == 0 &&
                          archstr.find("field 'only_archive_bit' must be a boolean") !=
                              std::string::npos,
                      archstr.substr(0, 120));
                const std::string snapnum = scan_post(",\"snapshot\":123");
                check("api/scan-snapshot-number-400",
                      snapnum.find("HTTP/1.1 400") == 0 &&
                          snapnum.find("field 'snapshot' must be a string") !=
                              std::string::npos,
                      snapnum.substr(0, 120));
                const std::string residual_resp = api_req(
                    "POST", "/api/v1/scans",
                    "{\"path\":\"" + Json::esc(target_dir) +
                        "\",\"engine\":\"walk\",\"threads\":2,"
                        "\"follow_reparse\":false,\"include_meta\":false,"
                        "\"dedupe_hardlinks\":true,\"only_newer\":\"30d\","
                        "\"only_owner\":\"\",\"only_archive_bit\":false}");
                const std::string residual_id = extract_id(residual_resp);
                const std::string residual_done =
                    residual_id.empty() ? std::string() : poll_done(residual_id);
                check("api/scan-typed-residual-fields-201",
                      residual_resp.find("HTTP/1.1 201") == 0 && !residual_id.empty() &&
                          residual_done.find("\"state\":\"done\"") != std::string::npos,
                      residual_resp.substr(0, 120));

                // Arrays/strings of the documented types still
                // work and only_ext actually filters (a.txt kept, b.bin gone).
                const std::string typed_resp = api_req(
                    "POST", "/api/v1/scans",
                    "{\"path\":\"" + Json::esc(target_dir) +
                        "\",\"engine\":\"walk\",\"excludes\":[\"*.none\"],"
                        "\"only_ext\":[\"txt\"],\"exclude_query\":\"\"}");
                const std::string typed_id = extract_id(typed_resp);
                const std::string typed_done =
                    typed_id.empty() ? std::string() : poll_done(typed_id);
                check("api/scan-typed-fields-accepted",
                      typed_resp.find("HTTP/1.1 201") == 0 && !typed_id.empty() &&
                          typed_done.find("\"state\":\"done\"") != std::string::npos &&
                          typed_done.find("\"files\":1") != std::string::npos,
                      typed_resp.substr(0, 120));

                // Unknown DELETE is 404; deleting a job drops it from
                // the registry so GET is 404 too.
                const std::string del_unknown =
                    api_req("DELETE", "/api/v1/scans/nosuch", "");
                check("api/delete-unknown-404",
                      del_unknown.find("HTTP/1.1 404") == 0 &&
                          del_unknown.find("\"error\":\"no such scan\"") !=
                              std::string::npos,
                      del_unknown.substr(0, 120));
                {
                    ScanRequest rq;
                    rq.path = target_dir;
                    std::string rerr;
                    auto job = ScanRegistry::instance().create(rq, rerr);
                    std::string del_run, get_run;
                    if (job) {
                        del_run = api_req("DELETE", "/api/v1/scans/" + job->id, "");
                        get_run = api_req("GET", "/api/v1/scans/" + job->id, "");
                        for (int i = 0; i < 120 && job->state.load() == 0; ++i) Sleep(50);
                    }
                    check("api/delete-running-drops",
                          job && del_run.find("HTTP/1.1 200") == 0 &&
                              get_run.find("HTTP/1.1 404") == 0,
                          job ? get_run.substr(0, 120) : rerr);
                }
                if (!typed_id.empty()) {
                    const std::string del_fin =
                        api_req("DELETE", "/api/v1/scans/" + typed_id, "");
                    const std::string get_fin =
                        api_req("GET", "/api/v1/scans/" + typed_id, "");
                    check("api/delete-finished-404",
                          del_fin.find("HTTP/1.1 200") == 0 &&
                              get_fin.find("HTTP/1.1 404") == 0,
                          get_fin.substr(0, 120));
                }

                // An embedded NUL is refused, never truncated by Win32.
                const std::string nul_scan = api_req(
                    "POST", "/api/v1/scans",
                    "{\"path\":\"" + Json::esc(target_dir) + "\\u0000junk\"}");
                check("api/scan-path-nul-400",
                      nul_scan.find("HTTP/1.1 400") == 0 &&
                          nul_scan.find("path contains a NUL byte") != std::string::npos,
                      nul_scan.substr(0, 120));
                const std::string nul_snap1 = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"alias\\u0000.volundex\"}");
                const std::string nul_snap2 = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"ok.volundex\\u0000.txt\"}");
                check("api/snapshot-nul-400",
                      nul_snap1.find("HTTP/1.1 400") == 0 &&
                          nul_snap1.find("plain file name") != std::string::npos &&
                          nul_snap2.find("HTTP/1.1 400") == 0 &&
                          nul_snap2.find("plain file name") != std::string::npos,
                      nul_snap1.substr(0, 120));
                const std::string nul_snapfield = api_req(
                    "POST", "/api/v1/scans",
                    "{\"snapshot\":\"ok.volundex\\u0000ignored\"}");
                check("api/scan-snapshot-nul-400",
                      nul_snapfield.find("HTTP/1.1 400") == 0 &&
                          nul_snapfield.find("plain file name") != std::string::npos,
                      nul_snapfield.substr(0, 120));
                const std::string nul_diff = api_req(
                    "POST", "/api/v1/diff",
                    "{\"a_path\":\"ok.volundex\\u0000junk\",\"b_path\":\"ok.volundex\"}");
                check("api/diff-nul-400",
                      nul_diff.find("HTTP/1.1 400") == 0 &&
                          nul_diff.find("plain file name") != std::string::npos,
                      nul_diff.substr(0, 120));
                const std::string nul_arch = api_req(
                    "GET", "/api/v1/archive?path=C%3A%5Cno%5Csuch%5Cx.zip%00junk", "");
                check("api/archive-nul-400",
                      nul_arch.find("HTTP/1.1 400") == 0 &&
                          nul_arch.find("path contains a NUL byte") != std::string::npos,
                      nul_arch.substr(0, 120));

                // Illegal Windows filename chars and overlong names are
                // a 400 with no resolved server path in the body.
                const std::string ill_lt = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"a<b.volundex\"}");
                const std::string ill_bar = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"a|b.volundex\"}");
                const std::string ill_ctl = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"ctl\\u0001.volundex\"}");
                check("api/snapshot-illegal-char-400",
                      ill_lt.find("HTTP/1.1 400") == 0 &&
                          ill_lt.find("snapshot name contains a character Windows does not allow") !=
                              std::string::npos &&
                          ill_lt.find("snapshots") == std::string::npos &&
                          ill_bar.find("HTTP/1.1 400") == 0 &&
                          ill_ctl.find("HTTP/1.1 400") == 0 &&
                          ill_ctl.find("snapshot name contains a character Windows does not allow") !=
                              std::string::npos,
                      ill_lt.substr(0, 160));
                const std::string long_name(240, 'a');
                const std::string ill_long = api_req(
                    "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                    "{\"path\":\"" + long_name + ".volundex\"}");
                check("api/snapshot-too-long-400",
                      ill_long.find("HTTP/1.1 400") == 0 &&
                          ill_long.find("snapshot name is too long") != std::string::npos,
                      ill_long.substr(0, 120));

                // Strict node ids, no hex prefix / 32-bit wrap.
                const std::string kids_hex = api_req(
                    "GET", "/api/v1/scans/" + scan_id + "/children/0x10", "");
                check("api/children-hex-node-400",
                      kids_hex.find("HTTP/1.1 400") == 0 &&
                          kids_hex.find("node id must be a non-negative integer") !=
                              std::string::npos,
                      kids_hex.substr(0, 120));
                const std::string kids_alpha = api_req(
                    "GET", "/api/v1/scans/" + scan_id + "/children/abc", "");
                check("api/children-alpha-node-400",
                      kids_alpha.find("HTTP/1.1 400") == 0 &&
                          kids_alpha.find("node id must be a non-negative integer") !=
                              std::string::npos,
                      kids_alpha.substr(0, 120));
                const std::string tree_wrap = api_req(
                    "GET", "/api/v1/scans/" + scan_id + "/tree?node=4294967296", "");
                check("api/tree-node-overflow-400",
                      tree_wrap.find("HTTP/1.1 400") == 0 &&
                          tree_wrap.find("node id must be a non-negative integer") !=
                              std::string::npos,
                      tree_wrap.substr(0, 120));
                const std::string kids_zero = api_req(
                    "GET", "/api/v1/scans/" + scan_id + "/children/0", "");
                check("api/children-zero-ok", kids_zero.find("HTTP/1.1 200") == 0,
                      kids_zero.substr(0, 80));

                // ?limit=abc uses the default, not the 1-row clamp.
                const std::string top_default =
                    api_req("GET", "/api/v1/scans/" + scan_id + "/top", "");
                const std::string top_bad =
                    api_req("GET", "/api/v1/scans/" + scan_id + "/top?limit=abc", "");
                check("api/limit-nonnumeric-default",
                      top_bad.find("HTTP/1.1 200") == 0 &&
                          top_default.find("HTTP/1.1 200") == 0 &&
                          resp_body(top_bad) == resp_body(top_default) &&
                          resp_body(top_bad).find("a.txt") != std::string::npos &&
                          resp_body(top_bad).find("b.bin") != std::string::npos,
                      resp_body(top_bad).substr(0, 160));

                // Only a cookie named exactly volundex_token authenticates.
                auto cookie_probe = [&](const std::string& cookie) {
                    const std::string req = "GET /api/v1/meta HTTP/1.1\r\n" + host +
                                            "Cookie: " + cookie + "\r\n" + closeh;
                    return http_roundtrip(port, req);
                };
                check("api/cookie-prefix-name-401",
                      cookie_probe("xvolundex_token=" + tok).find("HTTP/1.1 401") == 0);
                check("api/cookie-other-name-401",
                      cookie_probe("other=volundex_token=" + tok).find("HTTP/1.1 401") == 0);
                check("api/cookie-exact-name-200",
                      cookie_probe("theme=dark; volundex_token=" + tok + "; lang=en")
                              .find("HTTP/1.1 200") == 0);
                // Two windows, two servers, one browser: the other server's
                // cookie travels along and must not get in the way.
                const std::string own = token_cookie_name(port);
                check("api/cookie-own-port-200",
                      cookie_probe("volundex_token_1=other; " + own + "=" + tok + "; volundex_token=other")
                              .find("HTTP/1.1 200") == 0);
                check("api/cookie-other-port-401",
                      cookie_probe("volundex_token_1=" + tok).find("HTTP/1.1 401") == 0);
                // The token in an address signs nobody in, however often it is tried.
                const std::string in_address = http_roundtrip(port, "GET /?token=" + tok + " HTTP/1.1\r\n" + host + closeh);
                check("sign-in/token-in-address-refused", in_address.find("HTTP/1.1 200") == 0 &&
                      in_address.find("Set-Cookie") == std::string::npos && in_address.find(tok) == std::string::npos);
                // The link `serve` prints: one use, then only the token helps.
                {
                    const std::string link = sign_in_link("http://127.0.0.1:" + std::to_string(port) + "/", *aopt.open_key);
                    const std::string query = link.substr(link.find("/?"));
                    auto follow = [&] { return http_roundtrip(port, "GET " + query + " HTTP/1.1\r\n" + host + closeh); };
                    const std::string page = follow(), replay = follow();
                    check("sign-in/link-clean-location", page.find("HTTP/1.1 303") == 0 &&
                          page.find("Location: /\r\n") != std::string::npos);
                    check("sign-in/link-no-store", page.find("Cache-Control: no-store") != std::string::npos);
                    check("sign-in/link-cookie-flags", page.find("; Path=/; HttpOnly; SameSite=Strict") != std::string::npos);
                    check("api/cookie-set-with-port",
                          page.find("Set-Cookie: " + own + "=" + tok + ";") != std::string::npos);
                    check("sign-in/link-replay-refused", replay.find("HTTP/1.1 200") == 0 &&
                          replay.find("Set-Cookie") == std::string::npos);
                    check("sign-in/link-has-no-token", link.find(tok) == std::string::npos);
                    const std::string late = aopt.open_key->issue(1);
                    Sleep(60);
                    check("sign-in/link-expires", !aopt.open_key->take(late));
                    // Recovery: the token in the header, answered with the cookie.
                    auto post = [&](const std::string& credential) {
                        return http_roundtrip(port, "POST /api/v1/session HTTP/1.1\r\n" + host + credential +
                                                        "Content-Type: application/json\r\nContent-Length: 2\r\n" + closeh + "{}");
                    };
                    const std::string back = post("Authorization: Bearer " + tok + "\r\n");
                    check("sign-in/token-gives-cookie", back.find("HTTP/1.1 204") == 0 &&
                          back.find("Set-Cookie: " + own + "=" + tok + "; Path=/; HttpOnly; SameSite=Strict") != std::string::npos);
                    const std::string wrong = post("Authorization: Bearer wrong\r\n"), none = post("");
                    check("sign-in/wrong-token-401", wrong.find("HTTP/1.1 401") == 0 && none.find("HTTP/1.1 401") == 0 &&
                          (wrong + none).find("Set-Cookie") == std::string::npos);
                }
                // A token file: the first line counts, and only a real token.
                {
                    const std::string file = data_dir + "/token-file-test";
                    auto put = [&](const std::string& text) {
#if defined(_WIN32)
                        FILE* f = _wfopen(utf8_to_wide(file).c_str(), L"wb");
#else
                        FILE* f = fopen(file.c_str(), "wb");
                        if (f) fchmod(fileno(f), 0600);
#endif
                        if (f) { fwrite(text.data(), 1, text.size(), f); fclose(f); }
                    };
                    std::string got, why;
                    put("\xEF\xBB\xBF" "my-token_1\r\nsecond line\r\n");
                    check("token-file/first-line", token_from_file(file, got, why) && got == "my-token_1", why);
                    put("two words\n");
                    const bool spaces = token_from_file(file, got, why);
                    put("");
                    check("token-file/not-a-token-refused", !spaces && !token_from_file(file, got, why) && got.empty());
                    DeleteFileW(utf8_to_wide(file).c_str());
#if defined(_WIN32)
                    check("token-file/missing-refused", !token_from_file(file, got, why) && got.empty());
#else
                    std::string again;
                    check("token-file/made-once", token_from_file(file, got, why) && got.size() == 32 &&
                                                      token_from_file(file, again, why) && again == got, why);
                    struct stat st{};
                    const bool own = stat(file.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600;
                    chmod(file.c_str(), 0644);
                    check("token-file/readable-by-others-refused", own && !token_from_file(file, got, why) &&
                                                                       why.find("chmod 600") != std::string::npos);
                    DeleteFileW(utf8_to_wide(file).c_str());
#endif
                }
                // A terminal shows how to get in; a log file must not hold it.
                {
                    OpenKey k;
                    const std::string base = "http://127.0.0.1:8080/";
                    const std::string seen = serve_greeting(base, tok, true, true, false, k);
                    const std::string chosen = serve_greeting(base, tok, false, true, false, k);
                    const std::string opened = serve_greeting(base, tok, true, true, true, k);
                    const std::string logged = serve_greeting(base, tok, true, false, false, k);
                    check("sign-in/terminal-shows-link", seen.find(base + "?key=") != std::string::npos &&
                          seen.find("access token " + tok) != std::string::npos && seen.find("token=") == std::string::npos);
                    check("sign-in/chosen-token-not-repeated", chosen.find(tok) == std::string::npos);
                    check("sign-in/opened-window-no-link", opened.find("?key=") == std::string::npos);
                    check("sign-in/log-has-no-secret", logged.find(base) != std::string::npos &&
                          logged.find("?key=") == std::string::npos && logged.find(tok) == std::string::npos);
                }

                // The key the browser is started with works once, and only
                // the newest one; the address it leads to carries nothing.
                {
                    const std::string stale = aopt.open_key->issue(), key = aopt.open_key->issue();
                    auto enter = [&](const std::string& k) {
                        return http_roundtrip(port, "GET /?key=" + k + " HTTP/1.1\r\n" + host + closeh);
                    };
                    const std::string cookie = "Set-Cookie: " + own + "=" + tok + ";";
                    const std::string old_one = enter(stale), first = enter(key), again = enter(key);
                    check("open-key/first-use-gives-cookie",
                          first.find("HTTP/1.1 303") == 0 && first.find("Location: /\r\n") != std::string::npos &&
                              first.find(cookie) != std::string::npos,
                          first.substr(0, 120));
                    check("open-key/works-once",
                          again.find("HTTP/1.1 200") == 0 && again.find("Set-Cookie") == std::string::npos);
                    check("open-key/replaced-key-refused", old_one.find("Set-Cookie") == std::string::npos);
                    check("open-key/no-api-credential",
                          http_roundtrip(port, "GET /api/v1/meta?key=" + aopt.open_key->issue() + " HTTP/1.1\r\n" +
                                                   host + closeh).find("HTTP/1.1 401") == 0);
                }
                check("token/text", token_text_ok("abcDEF123-_.~+/=") && !token_text_ok("") &&
                                        !token_text_ok("a b") && !token_text_ok("a\r\nX-Injected: 1") &&
                                        !token_text_ok("a;b") && !token_text_ok("a\"b") &&
                                        !token_text_ok(std::string(1025, 'a')) && !token_text_ok("caf\xC3\xA9"));
                check("token/address", serve_base_url("0.0.0.0", 80) == "http://127.0.0.1:80/" &&
                                           serve_base_url("::1", 80) == "http://[::1]:80/");
                {
                    // Reached over the network: by address or by its own name,
                    // never by a name somebody else can point at it.
                    const HostNames mine{"pc-17", "pc-17.corp.example"};
                    auto ok = [&](const char* v, bool wide) { return local_authority(v, 8080, false, wide ? &mine : nullptr); };
                    check("host/loopback-only", ok("127.0.0.1:8080", false) && ok("[::1]:8080", false) &&
                                                    !ok("192.168.1.20:8080", false) && !ok("pc-17:8080", false));
                    check("host/routable", ok("192.168.1.20:8080", true) && ok("PC-17.corp.example:8080", true) &&
                                               ok("[fe80::1]:8080", true) && ok("127.0.0.1:8080", true));
                    check("host/routable-refuses-other-names",
                          !ok("evil.example:8080", true) && !ok("192.168.1.20.evil.example:8080", true) &&
                              !ok("999.1.1.1:8080", true) && !ok("[evil]:8080", true) && !ok("192.168.1.20:81", true));
                }

                // The app's settings survive a restart on another port.
                const std::string ui_path = prefs_path(data_dir);
                DeleteFileW(utf8_to_wide(ui_path).c_str());
                const std::string sent = "{\"volundex.lastPath\":\"C:\\\\A & B\",\"volundex.theme\":\"dark\"}";
                check("ui/save-204", api_req("POST", "/api/v1/ui", sent).find("HTTP/1.1 204") == 0);
                check("ui/save-bad-400", api_req("POST", "/api/v1/ui", "{\"theme\":\"dark\"}").find("HTTP/1.1 400") == 0);
                check("ui/read-back", prefs_load(ui_path)["volundex.theme"] == "dark" &&
                                          prefs_load(ui_path)["volundex.lastPath"] == "C:\\A & B");
                const std::string slot = "<meta name=\"volundex-ui\" content=\"";
                const std::string with = http_roundtrip(port, "GET / HTTP/1.1\r\n" + host + "Cookie: " + own + "=" + tok + "\r\n" + closeh);
                check("ui/page-carries-settings",
                      with.find(slot + "{&quot;volundex.lastPath&quot;:&quot;C:\\\\A &amp; B&quot;") != std::string::npos &&
                          with.find("Cache-Control: no-store") != std::string::npos);
                const std::string without = http_roundtrip(port, "GET / HTTP/1.1\r\n" + host + closeh);
                check("ui/page-without-token-carries-none",
                      without.find("HTTP/1.1 200") == 0 && without.find(slot + "\">") != std::string::npos);
                history_set_enabled(false);
                api_req("POST", "/api/v1/ui", sent);
                history_set_enabled(true);
                check("ui/no-history-drops-paths", prefs_load(ui_path).count("volundex.lastPath") == 0 &&
                                                       prefs_load(ui_path)["volundex.theme"] == "dark");
                DeleteFileW(utf8_to_wide(ui_path).c_str());

                check("app/window-204", api_req("POST", "/api/v1/window", "{\"id\":\"w1\",\"state\":\"open\"}")
                                                    .find("HTTP/1.1 204") == 0 && aopt.session->windows() == 1);
                check("app/window-bad-400", api_req("POST", "/api/v1/window", "{\"id\":\"w1\"}").find("HTTP/1.1 400") == 0);
                check("app/window-needs-token",
                      http_roundtrip(port, "POST /api/v1/window HTTP/1.1\r\n" + host +
                                               "Content-Type: application/json\r\nContent-Length: 30\r\n" + closeh +
                                               "{\"id\":\"w2\",\"state\":\"closed\"}").find("HTTP/1.1 401") == 0);
                const std::string drv = resp_body(api_req("GET", "/api/v1/drives", ""));
                check("api/drives", drv.find("{\"drives\":[{\"path\":\"") == 0 && drv.find("\"free\":") != std::string::npos,
                      drv.substr(0, 120));
#if defined(_WIN32)
                check("api/drives-home", drv.find("\"home\":\"") != std::string::npos);
#endif
                const std::string ico = http_roundtrip(port, "GET /favicon.ico HTTP/1.1\r\n" + host + closeh);
                check("app/icon", ico.find("HTTP/1.1 200") == 0 && ico.find("image/x-icon") != std::string::npos);
                // The last window closes: no cookie any more, only the key.
                auto bye = [&](const std::string& target) {
                    return http_roundtrip(port, "POST " + target + " HTTP/1.1\r\n" + host +
                                                    "Content-Type: application/json\r\nContent-Length: 2\r\n" + closeh + "{}");
                };
                check("app/closed-wrong-key-401", bye("/api/v1/window/closed?id=w1&key=close-you").find("HTTP/1.1 401") == 0 &&
                                                      bye("/api/v1/window/closed?id=w1").find("HTTP/1.1 401") == 0 &&
                                                      aopt.session->windows() == 1);
                check("app/closed-key-opens-nothing-else",
                      bye("/api/v1/window?id=w2&key=close-me").find("HTTP/1.1 401") == 0 &&
                          bye("/api/v1/scans?key=close-me").find("HTTP/1.1 401") == 0 &&
                          http_roundtrip(port, "GET /api/v1/meta?key=close-me HTTP/1.1\r\n" + host + closeh)
                                  .find("HTTP/1.1 401") == 0);
                check("app/closed-cross-site-403",
                      http_roundtrip(port, "POST /api/v1/window/closed?id=w1&key=close-me HTTP/1.1\r\n" + host +
                                               "Origin: http://evil.example\r\nContent-Type: application/json\r\n"
                                               "Content-Length: 2\r\n" + closeh + "{}").find("HTTP/1.1 403") == 0);
                check("app/closed-without-cookie",
                      bye("/api/v1/window/closed?id=w1&key=close-me").find("HTTP/1.1 204") == 0 && aopt.session->windows() == 0);
                const std::string meta = resp_body(api_req("GET", "/api/v1/meta", ""));
                check("app/meta", meta.find("\"app\":true") != std::string::npos &&
                                      meta.find("\"token_required\":true") != std::string::npos &&
                                      meta.find("\"start_path\":\"C:\\\\Start here\"") != std::string::npos, meta);
            }

            // ---- UX P1-6: read-only /history and /schedules over the Volundex
            // data directory (data_dir here). Missing files are empty lists,
            // malformed rows/plans are skipped, POST is 404 per the router.
            {
                const std::string hist_path = data_dir + VOLUNDEX_SEP "history.tsv";
                DeleteFileW(utf8_to_wide(hist_path).c_str());
                const std::string hist_empty = api_req("GET", "/api/v1/history", "");
                check("api/history-empty",
                      hist_empty.find("HTTP/1.1 200") == 0 &&
                          resp_body(hist_empty).find("\"entries\":[]") != std::string::npos,
                      resp_body(hist_empty).substr(0, 120));
                const std::string hist_post = api_req("POST", "/api/v1/history", "{}");
                check("api/history-post-404",
                      hist_post.find("HTTP/1.1 404") == 0, hist_post.substr(0, 80));
                {
                    FILE* hf = nullptr;
                    _wfopen_s(&hf, utf8_to_wide(hist_path).c_str(), L"wb");
                    if (hf) {
                        fputs("C:\\\\one\t1700000000\t1000\t1024\t2\t1\n", hf);
                        fputs("not a history record\n", hf);
                        fputs("D:\\\\two words\t1700086400\t3000\t3072\t5\t2\n", hf);
                        fclose(hf);
                    }
                    const std::string h_one = api_req("GET", "/api/v1/history?limit=1", "");
                    check("api/history-newest-first",
                          h_one.find("HTTP/1.1 200") == 0 &&
                              h_one.find("\"path\":\"D:\\\\two words\"") != std::string::npos &&
                              h_one.find("\"bytes\":3000") != std::string::npos &&
                              h_one.find("\"folders\":2") != std::string::npos &&
                              h_one.find("\"ts\":1700086400") != std::string::npos &&
                              h_one.find("C:\\\\one") == std::string::npos,
                          resp_body(h_one).substr(0, 240));
                    const std::string h_all = api_req("GET", "/api/v1/history", "");
                    check("api/history-skips-malformed",
                          h_all.find("HTTP/1.1 200") == 0 &&
                              h_all.find("\"path\":\"C:\\\\one\"") != std::string::npos &&
                              h_all.find("\"path\":\"D:\\\\two words\"") != std::string::npos &&
                              h_all.find("not a history record") == std::string::npos,
                          resp_body(h_all).substr(0, 240));
                    DeleteFileW(utf8_to_wide(hist_path).c_str());
                }

                const std::string tasks_dir = data_dir + VOLUNDEX_SEP "tasks";
                RemoveDirectoryW(utf8_to_wide(tasks_dir).c_str());
                const std::string sched_empty = api_req("GET", "/api/v1/schedules", "");
                check("api/schedules-empty",
                      sched_empty.find("HTTP/1.1 200") == 0 &&
                          resp_body(sched_empty).find("\"schedules\":[]") != std::string::npos,
                      resp_body(sched_empty).substr(0, 120));
                const std::string sched_post = api_req("POST", "/api/v1/schedules", "{}");
                check("api/schedules-post-404",
                      sched_post.find("HTTP/1.1 404") == 0, sched_post.substr(0, 80));
                {
                    CreateDirectoryW(utf8_to_wide(tasks_dir).c_str(), nullptr);
                    const std::string plan_path = tasks_dir + VOLUNDEX_SEP "nightly.json";
                    FILE* pf = nullptr;
                    _wfopen_s(&pf, utf8_to_wide(plan_path).c_str(), L"wb");
                    if (pf) {
                        fputs("{\"name\":\"Nightly scan\",\"path\":\"C:\\\\data\","
                              "\"time\":\"02:00\",\"every-minutes\":15,"
                              "\"exports\":[\"csv\"],\"export-dir\":\"C:\\\\reports\"}\n",
                              pf);
                        fclose(pf);
                    }
                    const std::string broken_path = tasks_dir + VOLUNDEX_SEP "broken.json";
                    FILE* bf = nullptr;
                    _wfopen_s(&bf, utf8_to_wide(broken_path).c_str(), L"wb");
                    if (bf) { fputs("{ not json", bf); fclose(bf); }
                    const std::string sresp = api_req("GET", "/api/v1/schedules", "");
                    check("api/schedules-listed",
                          sresp.find("HTTP/1.1 200") == 0 &&
                              sresp.find("\"name\":\"Nightly scan\"") != std::string::npos &&
                              sresp.find("\"path\":\"C:\\\\data\"") != std::string::npos &&
                              sresp.find("\"every\":15") != std::string::npos &&
                              sresp.find("\"time\":\"02:00\"") != std::string::npos &&
                              sresp.find("\"plan_file\":") != std::string::npos &&
                              sresp.find("broken.json") == std::string::npos,
                          resp_body(sresp).substr(0, 300));
                    DeleteFileW(utf8_to_wide(plan_path).c_str());
                    DeleteFileW(utf8_to_wide(broken_path).c_str());
                    RemoveDirectoryW(utf8_to_wide(tasks_dir).c_str());
                }
            }

            // ---- /tree sends the 64 largest children and says how many it left out.
            {
                const std::string many_dir = data_dir + VOLUNDEX_SEP "tree-many-target";
                CreateDirectoryW(utf8_to_wide(many_dir).c_str(), nullptr);
                auto file_at = [&](int i) { return utf8_to_wide(many_dir + VOLUNDEX_SEP "f" + std::to_string(i)); };
                for (int i = 0; i < 70; ++i) {
                    FILE* f = nullptr;
                    _wfopen_s(&f, file_at(i).c_str(), L"wb");
                    if (f) { fputc('x', f); fclose(f); }
                }
                const std::string mid = extract_id(api_req("POST", "/api/v1/scans", "{\"path\":\"" + Json::esc(many_dir) + "\"}"));
                if (!mid.empty()) poll_done(mid);
                const std::string tree = resp_body(api_req("GET", "/api/v1/scans/" + mid + "/tree", ""));
                check("api/tree-more", tree.find("\"more\":6,\"children\":[") != std::string::npos, tree.substr(0, 200));
                if (!mid.empty()) api_req("DELETE", "/api/v1/scans/" + mid, "");
                for (int i = 0; i < 70; ++i) DeleteFileW(file_at(i).c_str());
                RemoveDirectoryW(utf8_to_wide(many_dir).c_str());
            }

            // ---- /ages?bounds= must count zero-byte
            // files in a band, same as the default ages view (the custom
            // bounds loop used to skip nd.size == 0).
            {
                const std::string zero_dir = data_dir + VOLUNDEX_SEP "ages-zero-target";
                CreateDirectoryW(utf8_to_wide(zero_dir).c_str(), nullptr);
                const std::string zero_file = zero_dir + VOLUNDEX_SEP "zero.bin";
                FILE* zf = nullptr;
                _wfopen_s(&zf, utf8_to_wide(zero_file).c_str(), L"wb");
                if (zf) fclose(zf);
                const std::string zbody = "{\"path\":\"" + Json::esc(zero_dir) + "\"}";
                const std::string zresp = api_req("POST", "/api/v1/scans", zbody);
                const std::string zid = extract_id(zresp);
                if (!zid.empty()) poll_done(zid);
                const std::string ages = zid.empty()
                    ? std::string()
                    : api_req("GET", "/api/v1/scans/" + zid + "/ages?bounds=30,365", "");
                check("api/ages-inclusive-last-bound", ages.find("\xE2\x89\xA5 1 year") != std::string::npos);
                check("api/ages-custom-bounds-zero-byte",
                      ages.find("HTTP/1.1 200") == 0 &&
                          ages.find("\"bounds\":\"30,365\"") != std::string::npos &&
                          ages.find("\"files\":1") != std::string::npos,
                      ages.substr(0, 160));
                const std::string ages_default = zid.empty()
                    ? std::string()
                    : api_req("GET", "/api/v1/scans/" + zid + "/ages", "");
                const std::string ages_trail = zid.empty()
                    ? std::string()
                    : api_req("GET", "/api/v1/scans/" + zid + "/ages?bounds=30,", "");
                check("api/ages-trailing-comma-default",
                      ages_trail.find("HTTP/1.1 200") == 0 &&
                          ages_trail.find("\"bounds\"") == std::string::npos &&
                          !resp_body(ages_default).empty() &&
                          resp_body(ages_default) == resp_body(ages_trail),
                      ages_trail.substr(0, 160));
                std::string many = "1";
                for (int k = 2; k <= 51; ++k) many += "," + std::to_string(k);
                const std::string ages_many = zid.empty()
                    ? std::string()
                    : api_req("GET", "/api/v1/scans/" + zid + "/ages?bounds=" + many, "");
                check("api/ages-too-many-bounds-400",
                      ages_many.find("HTTP/1.1 400") == 0 &&
                          ages_many.find("bounds accepts at most 50 cuts") != std::string::npos,
                      ages_many.substr(0, 120));
                // The live view of a scan that is over: no rows, and no 409.
                check("api/status-links", resp_body(api_req("GET", "/api/v1/scans/" + zid, ""))
                                                  .find("\"links\":0,\"links_saved\":0,") != std::string::npos);
                const std::string live = resp_body(api_req("GET", "/api/v1/scans/" + zid + "/live", ""));
                check("api/live-finished", live.find("{\"state\":\"done\"") == 0 &&
                                               live.find("\"children\":[]") != std::string::npos, live.substr(0, 160));
#if defined(_WIN32)
                // Show in Explorer: nothing outside the scan, nothing that is gone.
                auto reveal = [&](const std::string& p) {
                    return api_req("POST", "/api/v1/scans/" + zid + "/reveal", "{\"path\":\"" + Json::esc(p) + "\"}").substr(0, 12);
                };
                check("api/reveal-outside-404", reveal("C:\\Windows\\explorer.exe") == "HTTP/1.1 404" &&
                                                    reveal(zero_dir + "\\..\\x") == "HTTP/1.1 404" &&
                                                    reveal(zero_dir + "x") == "HTTP/1.1 404" && reveal("") == "HTTP/1.1 404");
                DeleteFileW(utf8_to_wide(zero_file).c_str());
                check("api/reveal-gone-410", reveal(zero_file) == "HTTP/1.1 410", reveal(zero_file));
#endif
                if (!zid.empty()) api_req("DELETE", "/api/v1/scans/" + zid, "");
                DeleteFileW(utf8_to_wide(zero_file).c_str());
                RemoveDirectoryW(utf8_to_wide(zero_dir).c_str());
            }

            const std::string snap_resp = api_req(
                "POST", "/api/v1/scans/" + scan_id + "/snapshot",
                "{\"path\":\"selftest-audit.volundex\"}");
            check("audit/api-snapshot-status", snap_resp.find("HTTP/1.1 201") == 0,
                  snap_resp.substr(0, 80));
            const std::string del_resp = api_req("DELETE", "/api/v1/scans/" + scan2_id, "");
            check("audit/api-delete-status", del_resp.find("HTTP/1.1 200") == 0,
                  del_resp.substr(0, 80));
            const std::string unauth = http_roundtrip(
                port, "GET /api/v1/meta HTTP/1.1\r\n" + host + closeh);
            check("audit/api-401-status", unauth.find("HTTP/1.1 401") == 0);

            std::string audit_text;
            read_text(audit_path, audit_text);
            check("audit/api-scan-logged",
                  audit_text.find("\"action\":\"scan.start\"") != std::string::npos &&
                      audit_text.find("\"status\":201") != std::string::npos);
            check("audit/api-snapshot-logged",
                  audit_text.find("\"action\":\"snapshot.write\"") != std::string::npos);
            check("audit/api-delete-logged",
                  audit_text.find("\"action\":\"scan.delete\"") != std::string::npos);
            check("audit/api-401-logged",
                  audit_text.find("\"action\":\"auth.failure\"") != std::string::npos &&
                      audit_text.find("\"status\":401") != std::string::npos &&
                      audit_text.find("\"path\":\"/api/v1/meta\"") != std::string::npos);
            check("audit/api-token-not-in-file", audit_text.find(tok) == std::string::npos);
            check("audit/api-token-field-redacted",
                  audit_text.find("\"token\":\"redacted\"") != std::string::npos);
            check("audit/api-remote-recorded",
                  audit_text.find("\"remote\":\"127.0.0.1:") != std::string::npos);
            check("audit/api-ts-utc",
                  audit_text.find("\"ts\":\"20") != std::string::npos &&
                      audit_text.find("Z\",\"action\"") != std::string::npos);
            if (had_local)
                _wputenv_s(SELFTEST_DATA_ENV, utf8_to_wide(saved_local).c_str());
            else
                _wputenv_s(SELFTEST_DATA_ENV, L"");

            // ---- Eight trickling sockets must not stall
            // /healthz. Each trickle sends the request line + Host, then one
            // header byte every 400 ms - no terminator, so under the old
            // 30 s deadline the worker stayed parked the whole wave.
            auto trickler = [port, host]() {
                SOCKET s = INVALID_SOCKET;
                if (!tcp_connect(port, s)) return;
                const std::string head = "GET /api/v1/meta HTTP/1.1\r\n" + host;
                if (send_all(s, head.data(), head.size())) {
                    for (int i = 0; i < 14; ++i) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(400));
                        if (!send_all(s, "X", 1)) break;   // server timed us out
                    }
                }
                closesocket(s);
            };
            const std::string hz_req = "GET /healthz HTTP/1.1\r\n" + host + closeh;
            std::vector<std::thread> tricklers;
            for (int i = 0; i < 8; ++i) tricklers.emplace_back(trickler);
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
            double t1 = 0;
            const std::string r1 = http_roundtrip(port, hz_req, &t1);
            check("slowloris/healthz-fast-1",
                  r1.find("HTTP/1.1 200") == 0 && t1 < 1.0,
                  "t=" + std::to_string(t1) + "s");
            std::this_thread::sleep_for(std::chrono::milliseconds(2200));
            double t2 = 0;
            const std::string r2 = http_roundtrip(port, hz_req, &t2);
            check("slowloris/healthz-fast-2",
                  r2.find("HTTP/1.1 200") == 0 && t2 < 1.0,
                  "t=" + std::to_string(t2) + "s");
            for (auto& t : tricklers) t.join();
            double t3 = 0;
            const std::string r3 = http_roundtrip(port, hz_req, &t3);
            check("slowloris/recovered",
                  r3.find("HTTP/1.1 200") == 0 && t3 < 1.0,
                  "t=" + std::to_string(t3) + "s");

            // ---- connection cap, kept from the pre-fix behaviour: idle
            // sockets parked well past kMaxConns must see the overflow answer
            // 503, and the service must recover the moment they are gone.
            {
                std::vector<SOCKET> idle;
                for (int i = 0; i < 200; ++i) {
                    SOCKET s = INVALID_SOCKET;
                    if (!tcp_connect(port, s)) break;
                    idle.push_back(s);
                }
                // Accept-loop drain is ~50 sockets/s (the 20 ms peek), so give
                // the flood time to be admitted before judging the cap.
                std::this_thread::sleep_for(std::chrono::seconds(5));
                std::string seen503;
                for (size_t base = 0; base < idle.size(); base += FD_SETSIZE) {
                    fd_set r;
                    FD_ZERO(&r);
                    const size_t end = std::min(idle.size(), base + FD_SETSIZE);
                    for (size_t i = base; i < end; ++i) {
                        FD_SET(idle[i], &r);
                    }
                    timeval tv0{0, 0};
                    if (::select(0, &r, nullptr, nullptr, &tv0) <= 0) continue;
                    for (size_t i = base; i < end; ++i) {
                        if (!FD_ISSET(idle[i], &r)) continue;
                        char b[1024];
                        const int n = ::recv(idle[i], b, sizeof b, 0);
                        if (n > 0) seen503.append(b, (size_t)n);
                    }
                }
                check("conn/cap-503", seen503.find("HTTP/1.1 503") != std::string::npos,
                      std::to_string(idle.size()) + " idle socket(s)");
                for (SOCKET s : idle) closesocket(s);
                double t4 = 0;
                const std::string r4 = http_roundtrip(port, hz_req, &t4);
                check("conn/healthz-after-flood",
                      r4.find("HTTP/1.1 200") == 0 && t4 < 1.0,
                      "t=" + std::to_string(t4) + "s");
            }

            srv.stop();
        }
        if (had_audit_env)
            _wputenv_s(L"VOLUNDEX_AUDIT_LOG", utf8_to_wide(saved_audit_env).c_str());
        else
            _wputenv_s(L"VOLUNDEX_AUDIT_LOG", L"");
        WSACleanup();
    }

    return ok;
}

} // namespace volundex
