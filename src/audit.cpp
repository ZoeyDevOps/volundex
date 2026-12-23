// Volundex - leveled diagnostic log and API audit trail
// SPDX-License-Identifier: Apache-2.0
#include "audit.h"
#include "common.h"
#include "eventlog.h"
#include "runsettings.h"

#include <windows.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>

namespace volundex {

namespace {

std::atomic<int> g_log_level{static_cast<int>(LogLevel::Warn)};
std::mutex g_log_mu;

std::atomic<bool> g_audit_eventlog{false};
std::atomic<bool> g_audit_fail_reported{false};
std::mutex g_audit_mu;

std::string lower_ascii(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (unsigned char c : s) o.push_back((char)tolower(c));
    return o;
}

std::string trim_ascii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Case-insensitive find, ASCII only (the audit fields are ASCII control data
// plus UTF-8 payload bytes that are never folded).
size_t find_ci(const std::string& hay, size_t from, const std::string& needle) {
    if (needle.empty() || from >= hay.size()) return std::string::npos;
    const std::string low_h = lower_ascii(hay.substr(from));
    const std::string low_n = lower_ascii(needle);
    const size_t p = low_h.find(low_n);
    return p == std::string::npos ? std::string::npos : from + p;
}

// Replaces everything after `key` up to the next delimiter with REDACTED.
// Example keys: "token=", "bearer ". Keeps the delimiter so the line still
// reads as "/x?token=REDACTED&a=1".
void redact_after(std::string& s, const std::string& key) {
    size_t pos = 0;
    while ((pos = find_ci(s, pos, key)) != std::string::npos) {
        const size_t v = pos + key.size();
        size_t e = v;
        while (e < s.size()) {
            const unsigned char c = (unsigned char)s[e];
            if (c == '&' || c == ';' || c == ' ' || c == '\t' || c == '\r' ||
                c == '\n' || c == '"' || c == '\'' || c == ',' || c == ')')
                break;
            ++e;
        }
        if (e > v) {
            s.replace(v, e - v, "REDACTED");
            pos = v + 8;   // strlen("REDACTED")
        } else {
            pos = v;
        }
    }
}

std::string clean_field(const std::string& raw, const std::string& token, size_t cap) {
    std::string s = audit_redact(raw, token);
    // One event is always one line: control characters become spaces.
    for (char& c : s) {
        const unsigned char u = (unsigned char)c;
        if (u < 0x20 || u == 0x7F) c = ' ';
    }
    if (s.size() > cap) s.resize(cap);
    return s;
}

uint64_t file_size_or_zero(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    return ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
}

bool ensure_parent_dir(const std::wstring& path) {
    const size_t cut = path.find_last_of(VOLUNDEX_WSEPS);
    if (cut == std::wstring::npos || cut == 0) return true;
    const std::wstring parent = path.substr(0, cut);
    if (parent.empty()) return true;
#if defined(_WIN32)
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(parent), ec);
    return !ec;
#else
    return linux_make_dirs(wide_to_utf8(parent));
#endif
}

bool move_replace(const std::wstring& from, const std::wstring& to) {
    if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const DWORD e = GetLastError();
        // Nothing to move is the normal case on the first rotation.
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        return false;
    }
    return true;
}

bool write_append(const std::wstring& path, const std::string& line, std::string& err) {
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "cannot open audit log " + wide_to_utf8(path) + " (Win32 " +
              std::to_string((unsigned long)GetLastError()) + ")";
        return false;
    }
    DWORD wrote = 0;
    const BOOL ok = WriteFile(h, line.data(), (DWORD)line.size(), &wrote, nullptr);
    const DWORD werr = ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!ok || wrote != line.size()) {
        err = "cannot write audit log " + wide_to_utf8(path) + " (Win32 " +
              std::to_string((unsigned long)werr) + ")";
        return false;
    }
    return true;
}

size_t audit_max_bytes() {
    const wchar_t* raw = _wgetenv(L"VOLUNDEX_AUDIT_MAX_BYTES");
    if (raw && *raw) {
        const std::string s = wide_to_utf8(raw);
        char* end = nullptr;
        const unsigned long long v = _strtoui64(s.c_str(), &end, 10);
        if (end && end != s.c_str() && v >= 256) return (size_t)v;
    }
    return kAuditMaxBytes;
}

} // namespace

// ---------------------------------------------------------------- log levels

bool log_level_from_string(const std::string& s, LogLevel& out, std::string& err) {
    const std::string v = lower_ascii(trim_ascii(s));
    if (v == "quiet")            out = LogLevel::Quiet;
    else if (v == "error")       out = LogLevel::Error;
    else if (v == "warn" || v == "warning") out = LogLevel::Warn;
    else if (v == "info")        out = LogLevel::Info;
    else if (v == "debug")       out = LogLevel::Debug;
    else {
        err = "expected quiet, error, warn, info or debug (got '" + s + "')";
        return false;
    }
    return true;
}

const char* log_level_name(LogLevel level) {
    switch (level) {
        case LogLevel::Quiet: return "quiet";
        case LogLevel::Error: return "error";
        case LogLevel::Warn:  return "warn";
        case LogLevel::Info:  return "info";
        default:              return "debug";
    }
}

void log_set_level(LogLevel level) {
    g_log_level.store(static_cast<int>(level), std::memory_order_relaxed);
}

LogLevel log_get_level() {
    return static_cast<LogLevel>(g_log_level.load(std::memory_order_relaxed));
}

bool log_enabled(LogLevel level) {
    if (level == LogLevel::Quiet) return false;
    return static_cast<int>(level) <= g_log_level.load(std::memory_order_relaxed);
}

std::string log_format_line(LogLevel level, int64_t unix_secs, const std::string& msg) {
    return audit_utc_iso8601(unix_secs) + " [" + log_level_name(level) + "] " + msg;
}

void log_write(LogLevel level, const std::string& msg) {
    if (!log_enabled(level)) return;
    const std::string line = log_format_line(level, (int64_t)time(nullptr), msg);
    std::lock_guard<std::mutex> g(g_log_mu);
    fprintf(stderr, "%s\n", line.c_str());
    fflush(stderr);
}

void log_error(const std::string& msg) { log_write(LogLevel::Error, msg); }
void log_warn(const std::string& msg)  { log_write(LogLevel::Warn, msg); }
void log_info(const std::string& msg)  { log_write(LogLevel::Info, msg); }
void log_debug(const std::string& msg) { log_write(LogLevel::Debug, msg); }

// ----------------------------------------------------------------- audit log

std::string audit_utc_iso8601(int64_t unix_secs) {
    const time_t t = (time_t)unix_secs;
    struct tm tmv {};
    if (gmtime_s(&tmv, &t) != 0) return "1970-01-01T00:00:00Z";
    char buf[32] = {0};
    if (strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tmv) == 0)
        return "1970-01-01T00:00:00Z";
    return buf;
}

std::string audit_redact(const std::string& s, const std::string& token) {
    std::string out = s;
    if (!token.empty() && token != "redacted") {
        size_t pos = 0;
        while ((pos = out.find(token, pos)) != std::string::npos) {
            out.replace(pos, token.size(), "[redacted]");
            pos += 10;   // strlen("[redacted]")
        }
    }
    redact_after(out, "token=");
    redact_after(out, "bearer ");
    return out;
}

std::string audit_format_line(const AuditEvent& e, const std::string& token) {
    const int64_t ts = e.ts != 0 ? e.ts : (int64_t)time(nullptr);
    std::string path = e.path;
    const size_t q = path.find('?');
    if (q != std::string::npos) path.resize(q);

    const std::string remote = e.remote.empty() ? std::string("-") : e.remote;
    std::string o;
    o.reserve(256);
    o += "{\"ts\":\"" + audit_utc_iso8601(ts) + "\"";
    o += ",\"action\":\"" + Json::esc(clean_field(e.action, token, 64)) + "\"";
    o += ",\"method\":\"" + Json::esc(clean_field(e.method, token, 16)) + "\"";
    o += ",\"path\":\"" + Json::esc(clean_field(path, token, 512)) + "\"";
    o += ",\"status\":" + std::to_string(e.status);
    o += ",\"remote\":\"" + Json::esc(clean_field(remote, token, 64)) + "\"";
    o += ",\"bytes\":" + std::to_string((unsigned long long)e.bytes);
    o += ",\"token\":\"redacted\"";
    if (!e.op.empty()) o += ",\"op\":\"" + Json::esc(clean_field(e.op, token, 192)) + "\"";
    if (!e.detail.empty())
        o += ",\"detail\":\"" + Json::esc(clean_field(e.detail, token, 240)) + "\"";
    o += "}";
    // Defence in depth: even if a field escaped the per-field pass, the final
    // line must not carry the token.
    if (!token.empty() && token != "redacted") {
        size_t pos = 0;
        while ((pos = o.find(token, pos)) != std::string::npos) {
            o.replace(pos, token.size(), "[redacted]");
            pos += 10;
        }
    }
    return o;
}

std::string audit_log_path() {
    const wchar_t* env = _wgetenv(L"VOLUNDEX_AUDIT_LOG");
    if (env && *env) return wide_to_utf8(env);
#if defined(_WIN32)
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    const std::wstring dir = local && *local ? std::wstring(local) + L"\\Volundex"
                                             : std::wstring(L".\\Volundex");
    return wide_to_utf8(dir + L"\\audit.log");
#else
    return linux_data_dir() + "/audit.log";
#endif
}

bool audit_append_to_file(const std::string& path, const std::string& line,
                          size_t max_bytes, std::string& err) {
    err.clear();
    try {
        if (path.empty()) { err = "audit log path is empty"; return false; }
        if (max_bytes == 0) max_bytes = kAuditMaxBytes;
        const std::wstring wpath = utf8_to_wide(path);
        std::lock_guard<std::mutex> g(g_audit_mu);
        if (!ensure_parent_dir(wpath)) {
            err = "cannot create audit log directory for " + path;
            return false;
        }
        std::string record = line;
        if (record.empty() || record.back() != '\n') record.push_back('\n');

        const uint64_t cur = file_size_or_zero(wpath);
        if (cur > 0 && cur + record.size() > max_bytes) {
            // Rotate: .1 -> .2, current -> .1, new file starts empty.
            for (int i = kAuditRotations; i >= 1; --i) {
                const std::wstring dst = wpath + L"." + std::to_wstring(i);
                if (i == kAuditRotations) DeleteFileW(dst.c_str());
                const std::wstring src =
                    i == 1 ? wpath : wpath + L"." + std::to_wstring(i - 1);
                if (!move_replace(src, dst)) {
                    err = "cannot rotate audit log " + path + " (Win32 " +
                          std::to_string((unsigned long)GetLastError()) + ")";
                    return false;
                }
            }
        }
        if (!write_append(wpath, record, err)) return false;
        return true;
    } catch (const std::exception& ex) {
        err = std::string("audit log exception: ") + ex.what();
        return false;
    } catch (...) {
        err = "audit log exception";
        return false;
    }
}

bool audit_append(const AuditEvent& e, const std::string& token) {
    try {
        const std::string path = audit_log_path();
        const std::string line = audit_format_line(e, token);
        std::string err;
        if (audit_append_to_file(path, line, audit_max_bytes(), err)) return true;
        // A failed audit write must not fail the request. Report the first
        // failure once on stderr; later failures are the same outage.
        if (!g_audit_fail_reported.exchange(true, std::memory_order_relaxed))
            log_warn("audit log unavailable: " + err);
        return false;
    } catch (...) {
        if (!g_audit_fail_reported.exchange(true, std::memory_order_relaxed))
            log_warn("audit log unavailable: exception");
        return false;
    }
}

void audit_set_eventlog(bool on) {
    g_audit_eventlog.store(on, std::memory_order_relaxed);
}

bool audit_eventlog_enabled() {
    return g_audit_eventlog.load(std::memory_order_relaxed);
}

bool audit_emit(const AuditEvent& e, const std::string& token) {
    bool ok = false;
    try {
        ok = audit_append(e, token);
    } catch (...) {
        ok = false;
    }
    if (audit_eventlog_enabled()) {
        try {
            const std::string line = audit_format_line(e, token);
            EventLevel lv = EventLevel::Information;
            if (e.action == "auth.failure" || e.action == "request.rejected") lv = EventLevel::Warning;
            if (e.action == "bind.refused" || e.action == "bind.failed") lv = EventLevel::Error;
            if (e.status >= 500) lv = EventLevel::Error;
            else if (e.status >= 400 && lv == EventLevel::Information) lv = EventLevel::Warning;
            if (!eventlog_write(lv, kEventAudit, line)) {
                log_warn("eventlog write failed: " + eventlog_last_error());
            }
        } catch (...) {
            // Event log is a secondary sink; never fail the audited action.
        }
    }
    return ok;
}

// ------------------------------------------------------------------- selftest

namespace {

bool read_whole_file(const std::string& path, std::string& out) {
    out.clear();
    FILE* f = nullptr;
    _wfopen_s(&f, utf8_to_wide(path).c_str(), L"rb");
    if (!f) return false;
    char buf[8192];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

std::wstring scratch_dir(const wchar_t* leaf) {
    wchar_t tmp[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring d =
        std::wstring(tmp) + leaf + L"-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

} // namespace

bool audit_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // UTC ISO-8601 formatting.
    check("audit/ts-epoch", audit_utc_iso8601(0) == "1970-01-01T00:00:00Z",
          audit_utc_iso8601(0));
    check("audit/ts-known", audit_utc_iso8601(1700000000) == "2023-11-14T22:13:20Z",
          audit_utc_iso8601(1700000000));

    const std::string tok = "S3cretTestToken0123456789abcdef";
    AuditEvent e;
    e.ts = 1700000000;
    e.action = "scan.start";
    e.method = "POST";
    e.path = "/api/v1/scans";
    e.status = 201;
    e.remote = "127.0.0.1:54321";
    e.bytes = 57;
    e.detail = "target C:\\data token=SHOULD_NOT_LEAK Bearer " + tok;

    const std::string line = audit_format_line(e, tok);
    check("audit/line-ts", line.rfind("{\"ts\":\"2023-11-14T22:13:20Z\"", 0) == 0, line.substr(0, 60));
    check("audit/line-action", line.find("\"action\":\"scan.start\"") != std::string::npos);
    check("audit/line-method", line.find("\"method\":\"POST\"") != std::string::npos);
    check("audit/line-path", line.find("\"path\":\"/api/v1/scans\"") != std::string::npos);
    check("audit/line-status", line.find("\"status\":201") != std::string::npos);
    check("audit/line-remote", line.find("\"remote\":\"127.0.0.1:54321\"") != std::string::npos);
    check("audit/line-bytes", line.find("\"bytes\":57") != std::string::npos);
    check("audit/line-token-field", line.find("\"token\":\"redacted\"") != std::string::npos);
    check("audit/line-one-line", line.find('\n') == std::string::npos && line.find('\r') == std::string::npos);
    check("audit/line-no-token", line.find(tok) == std::string::npos);
    check("audit/line-redacts-detail", line.find("SHOULD_NOT_LEAK") == std::string::npos,
          line.substr(line.find("detail")));

    // Query strings never reach the line; token=... is redacted even with no
    // configured token (e.g. --no-token mode).
    AuditEvent q;
    q.ts = 1700000000;
    q.action = "auth.failure";
    q.method = "GET";
    q.path = "/api/v1/meta?token=LEAKME&x=1";
    q.status = 401;
    q.remote = "127.0.0.1:9";
    const std::string qline = audit_format_line(q, "");
    check("audit/query-stripped", qline.find("LEAKME") == std::string::npos &&
                                     qline.find("\"path\":\"/api/v1/meta\"") != std::string::npos,
          qline);
    check("audit/redact-token-param",
          audit_redact("a token=SECRET123 b", "").find("SECRET123") == std::string::npos);
    check("audit/redact-bearer",
          audit_redact("Authorization: Bearer abcdef123456", "").find("abcdef123456") ==
              std::string::npos);
    check("audit/redact-raw-token",
          audit_redact("x " + tok + " y", tok).find(tok) == std::string::npos);

    // File append + token absence in the actual file.
    const std::wstring dir = scratch_dir(L"volundex-selftest-audit");
    const std::string dir8 = wide_to_utf8(dir);
    const std::string fpath = dir8 + VOLUNDEX_SEP "audit.log";
    const std::wstring wfpath = utf8_to_wide(fpath);
    for (const wchar_t* suffix : {L"", L".1", L".2"}) {
        const std::wstring p = wfpath + suffix;
        DeleteFileW(p.c_str());
    }
    std::string err;
    check("audit/file-append", audit_append_to_file(fpath, line, kAuditMaxBytes, err), err);
    std::string text;
    check("audit/file-read", read_whole_file(fpath, text));
    check("audit/file-has-line", text.find(line) != std::string::npos);
    check("audit/file-no-token", text.find(tok) == std::string::npos);
    check("audit/file-single-line",
          !text.empty() && text.back() == '\n' &&
              text.find('\n') == text.size() - 1);

    // Rotation cap: with a small cap the file rolls at the boundary and keeps
    // at most audit.log + .1 + .2, each no larger than the cap.
    const std::string rpath = dir8 + VOLUNDEX_SEP "rotate.log";
    const std::wstring wrpath = utf8_to_wide(rpath);
    for (const wchar_t* suffix : {L"", L".1", L".2"}) {
        const std::wstring p = wrpath + suffix;
        DeleteFileW(p.c_str());
    }
    const size_t cap = 700;
    AuditEvent re = e;
    re.detail = "";   // fixed ~210-byte line, comfortably below cap
    bool all_ok = true;
    for (int i = 0; i < 20 && all_ok; ++i) {
        AuditEvent one = re;
        one.ts = 1700000000 + i;
        one.detail = "seq=" + std::to_string(i) + std::string(120, 'x');
        const std::string l = audit_format_line(one, tok);
        if (l.size() + 1 > cap) all_ok = false;
        if (!audit_append_to_file(rpath, l, cap, err)) { all_ok = false; break; }
    }
    check("audit/rotate-appends", all_ok, err);
    std::string r0, r1, r2;
    const bool have0 = read_whole_file(rpath, r0);
    const bool have1 = read_whole_file(rpath + ".1", r1);
    const bool have2 = read_whole_file(rpath + ".2", r2);
    check("audit/rotate-files", have0 && have1 && have2);
    check("audit/rotate-cap", r0.size() <= cap && r1.size() <= cap && r2.size() <= cap,
          std::to_string(r0.size()) + "/" + std::to_string(r1.size()) + "/" +
              std::to_string(r2.size()));
    check("audit/rotate-newest-kept",
          r0.find("\"ts\":\"" + audit_utc_iso8601(1700000019) + "\"") != std::string::npos);
    check("audit/rotate-oldest-dropped",
          r2.find("\"ts\":\"" + audit_utc_iso8601(1700000000) + "\"") == std::string::npos);
    check("audit/rotate-no-fourth",
          GetFileAttributesW((wrpath + L".3").c_str()) == INVALID_FILE_ATTRIBUTES);

    // A bad destination reports an error instead of crashing or throwing.
    const std::string bad = dir8 + VOLUNDEX_SEP "is-a-directory";
    CreateDirectoryW(utf8_to_wide(bad).c_str(), nullptr);
    err.clear();
    const bool bad_ok = audit_append_to_file(bad, line, 4096, err);
    check("audit/open-failure-reported", !bad_ok && !err.empty(), err);

    // audit_log_path() honours VOLUNDEX_AUDIT_LOG; audit_emit() writes there.
    std::string old_env;
    const wchar_t* old = _wgetenv(L"VOLUNDEX_AUDIT_LOG");
    const bool had_old = old != nullptr;
    if (had_old) old_env = wide_to_utf8(old);
    const std::string env_path = dir8 + VOLUNDEX_SEP "emit.log";
    DeleteFileW(utf8_to_wide(env_path).c_str());
    _wputenv_s(L"VOLUNDEX_AUDIT_LOG", utf8_to_wide(env_path).c_str());
    audit_set_eventlog(false);   // no live Event Log write from the suite
    check("audit/path-env", audit_log_path() == env_path, audit_log_path());
    const bool emitted = audit_emit(e, tok);
    std::string etext;
    const bool eread = read_whole_file(env_path, etext);
    check("audit/emit-file", emitted && eread && etext.find("\"action\":\"scan.start\"") != std::string::npos,
          err);
    check("audit/emit-no-token", etext.find(tok) == std::string::npos);
    if (had_old) _wputenv_s(L"VOLUNDEX_AUDIT_LOG", utf8_to_wide(old_env).c_str());
    else _wputenv_s(L"VOLUNDEX_AUDIT_LOG", L"");

    return ok;
}

bool loglevel_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    LogLevel lv = LogLevel::Quiet;
    std::string err;
    check("loglevel/parse-quiet", log_level_from_string("quiet", lv, err) && lv == LogLevel::Quiet, err);
    check("loglevel/parse-error", log_level_from_string("error", lv, err) && lv == LogLevel::Error, err);
    check("loglevel/parse-warn", log_level_from_string("warn", lv, err) && lv == LogLevel::Warn, err);
    check("loglevel/parse-warning", log_level_from_string("warning", lv, err) && lv == LogLevel::Warn, err);
    check("loglevel/parse-info", log_level_from_string("INFO", lv, err) && lv == LogLevel::Info, err);
    check("loglevel/parse-debug", log_level_from_string(" debug ", lv, err) && lv == LogLevel::Debug, err);
    err.clear();
    check("loglevel/parse-refuses-unknown",
          !log_level_from_string("verbose", lv, err) &&
              err.find("quiet") != std::string::npos &&
              err.find("debug") != std::string::npos,
          err);
    err.clear();
    check("loglevel/parse-refuses-empty", !log_level_from_string("", lv, err), err);

    check("loglevel/names",
          std::string(log_level_name(LogLevel::Quiet)) == "quiet" &&
              std::string(log_level_name(LogLevel::Error)) == "error" &&
              std::string(log_level_name(LogLevel::Warn)) == "warn" &&
              std::string(log_level_name(LogLevel::Info)) == "info" &&
              std::string(log_level_name(LogLevel::Debug)) == "debug");

    const LogLevel saved = log_get_level();
    check("loglevel/default-warn", saved == LogLevel::Warn, log_level_name(saved));
    log_set_level(LogLevel::Quiet);
    check("loglevel/quiet-silences",
          !log_enabled(LogLevel::Error) && !log_enabled(LogLevel::Warn) &&
              !log_enabled(LogLevel::Info) && !log_enabled(LogLevel::Debug));
    log_set_level(LogLevel::Error);
    check("loglevel/error-threshold",
          log_enabled(LogLevel::Error) && !log_enabled(LogLevel::Warn) &&
              !log_enabled(LogLevel::Info) && !log_enabled(LogLevel::Debug));
    log_set_level(LogLevel::Warn);
    check("loglevel/warn-threshold",
          log_enabled(LogLevel::Error) && log_enabled(LogLevel::Warn) &&
              !log_enabled(LogLevel::Info) && !log_enabled(LogLevel::Debug));
    log_set_level(LogLevel::Info);
    check("loglevel/info-threshold",
          log_enabled(LogLevel::Error) && log_enabled(LogLevel::Warn) &&
              log_enabled(LogLevel::Info) && !log_enabled(LogLevel::Debug));
    log_set_level(LogLevel::Debug);
    check("loglevel/debug-threshold",
          log_enabled(LogLevel::Error) && log_enabled(LogLevel::Warn) &&
              log_enabled(LogLevel::Info) && log_enabled(LogLevel::Debug));

    const std::string fl = log_format_line(LogLevel::Info, 1700000000, "hello");
    check("loglevel/format",
          fl == "2023-11-14T22:13:20Z [info] hello", fl);

    // The settings schema accepts every documented level and still refuses an
    // unknown one.
    RunSettings rs;
    std::string serr;
    check("loglevel/settings-debug",
          runsettings_parse("{\"log-level\":\"debug\"}", rs, serr) && rs.log_level == "debug",
          serr);
    check("loglevel/settings-quiet",
          runsettings_parse("{\"log-level\":\"quiet\"}", rs, serr) && rs.log_level == "quiet",
          serr);
    check("loglevel/settings-warn",
          runsettings_parse("{\"log-level\":\"warn\"}", rs, serr) && rs.log_level == "warn",
          serr);
    check("loglevel/settings-error",
          runsettings_parse("{\"log-level\":\"error\"}", rs, serr) && rs.log_level == "error",
          serr);
    serr.clear();
    check("loglevel/settings-refuses-verbose",
          !runsettings_parse("{\"log-level\":\"verbose\"}", rs, serr) &&
              serr.find("log-level") != std::string::npos,
          serr);

    log_set_level(saved);
    return ok;
}

} // namespace volundex
