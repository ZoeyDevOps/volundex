// Volundex - Linux file names, data directory and exclusion rules
// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include "native_path.h"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace volundex {

// ---------------------------------------------------------------- file names
size_t utf8_decode_one(const char* s, size_t n, size_t i, uint32_t& cp) {
    if (i >= n) return 0;
    const unsigned char b0 = (unsigned char)s[i];
    if (b0 < 0x80) { cp = b0; return 1; }
    size_t len;
    uint32_t v, min;
    if ((b0 & 0xE0) == 0xC0)      { len = 2; v = b0 & 0x1Fu; min = 0x80; }
    else if ((b0 & 0xF0) == 0xE0) { len = 3; v = b0 & 0x0Fu; min = 0x800; }
    else if ((b0 & 0xF8) == 0xF0) { len = 4; v = b0 & 0x07u; min = 0x10000; }
    else return 0;
    if (n - i < len) return 0;
    for (size_t k = 1; k < len; ++k) {
        const unsigned char b = (unsigned char)s[i + k];
        if ((b & 0xC0) != 0x80) return 0;
        v = (v << 6) | (b & 0x3Fu);
    }
    if (v < min || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
    cp = v;
    return len;
}

std::wstring native_to_wide(const char* s, size_t n) {
    std::wstring out;
    out.reserve(n);
    for (size_t i = 0; i < n;) {
        uint32_t cp = 0;
        size_t len = utf8_decode_one(s, n, i, cp);
        if (len != 0 && !(cp >= kRawByteFirst && cp <= kRawByteLast)) {
            out.push_back((wchar_t)cp);
            i += len;
            continue;
        }
        if (len == 0) len = 1;
        for (size_t k = 0; k < len; ++k)
            out.push_back((wchar_t)(kRawByteFirst + ((unsigned char)s[i + k] - 0x80u)));
        i += len;
    }
    return out;
}

std::string wide_to_native(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t c : w) {
        uint32_t cp = (uint32_t)c;
        if (cp >= kRawByteFirst && cp <= kRawByteLast) {
            out.push_back((char)(0x80u + (cp - kRawByteFirst)));
            continue;
        }
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
        if (cp < 0x80) {
            out.push_back((char)cp);
        } else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::string native_to_utf8(const std::string& s) { return wide_to_utf8(native_to_wide(s)); }
std::string utf8_to_native(const std::string& s) { return wide_to_native(utf8_to_wide(s)); }

// ------------------------------------------------------------ data directory
std::string linux_data_dir() {
    auto env = [](const char* name) -> std::string {
        const char* v = getenv(name);
        return v && *v ? native_to_utf8(v) : std::string();
    };
    std::string d = env("VOLUNDEX_DATA_DIR");
    if (!d.empty()) return d;
    // The XDG specification says a relative value must be ignored.
    d = env("XDG_DATA_HOME");
    if (!d.empty() && d[0] == '/') return d + "/volundex";
    d = env("HOME");
    if (d.empty() || d[0] != '/') {
        // A service or cron job may run without HOME; the account still has one.
        // /etc/passwd is read directly: getpwuid() in a static program loads
        // libraries that must match the C library it was built with.
        d.clear();
        if (FILE* f = fopen("/etc/passwd", "r")) {
            const std::string uid = std::to_string(getuid());
            char line[2048];
            while (d.empty() && fgets(line, sizeof line, f)) {
                std::vector<std::string> field(1);
                for (const char* c = line; *c && *c != '\n'; ++c) {
                    if (*c == ':') field.emplace_back();
                    else field.back().push_back(*c);
                }
                if (field.size() >= 7 && field[2] == uid && field[5].size() > 1 &&
                    field[5][0] == '/')
                    d = native_to_utf8(field[5]);
            }
            fclose(f);
        }
    }
    // No home at all: a path that can never be created gives a clear error.
    // The working directory must not collect Volundex's files.
    if (d.empty()) return "/dev/null/volundex";
    if (d == "/") d.clear();
    return d + "/.local/share/volundex";
}

bool linux_make_dirs(const std::string& dir) {
    const std::string p = utf8_to_native(dir);
    if (p.empty()) return false;
    for (size_t i = 1; i <= p.size(); ++i) {
        if (i != p.size() && p[i] != '/') continue;
        const std::string part = p.substr(0, i);
        // 0700: history, snapshots and the audit log list the user's file names.
        if (mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) {
            struct stat sb;
            if (stat(part.c_str(), &sb) != 0 || !S_ISDIR(sb.st_mode)) return false;
        }
    }
    struct stat sb;
    return stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
}

// ---------------------------------------------------------------- exclusions
// match_glob() ignores case, which is right for searching. An exclusion decides
// what a total leaves out, so "--exclude DATA" must not drop "data".
bool linux_exclude_glob(const std::wstring& pat, const std::wstring& txt) {
    size_t p = 0, t = 0, star = std::wstring::npos, mark = 0;
    while (t < txt.size()) {
        if (p < pat.size() && pat[p] == L'*') {
            star = p++;
            mark = t;
        } else if (p < pat.size() && (pat[p] == L'?' || pat[p] == txt[t])) {
            ++p;
            ++t;
        } else if (star != std::wstring::npos) {
            p = star + 1;
            t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == L'*') ++p;
    return p == pat.size();
}

void linux_kernel_mount_note(ScanStats& st, std::vector<std::string>& warnings) {
    std::lock_guard<std::mutex> g(st.err_mu);
    if (st.kernel_mounts.empty()) return;
    std::string s = "not scanned, because their files are not on any disk: ";
    const size_t shown = std::min<size_t>(st.kernel_mounts.size(), 6);
    for (size_t i = 0; i < shown; ++i) s += (i ? ", " : "") + st.kernel_mounts[i];
    if (st.kernel_mounts.size() > shown)
        s += " and " + std::to_string(st.kernel_mounts.size() - shown) + " more";
    warnings.push_back(s);
}

} // namespace volundex
