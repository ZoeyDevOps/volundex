// Volundex - scan targets: several paths, target lists, wildcards, drives
//
// Everything the user can point a scan at lives here: the several-paths merge,
// the --targets-file parser, top-level wildcard expansion and the drive list.
// The string-only parts (list parsing, nesting/dedupe rules, glob splitting,
// priority names) are plain functions so `volundex selftest` can prove them
// without elevation or a filesystem.
//
// SPDX-License-Identifier: Apache-2.0
#include "targets.h"
#include "api.h"
#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace volundex {

// ---------------------------------------------------------------- list parsing
std::string targets_file_text(const std::string& bytes) {
    if (bytes.size() >= 3 &&
        (unsigned char)bytes[0] == 0xEF && (unsigned char)bytes[1] == 0xBB &&
        (unsigned char)bytes[2] == 0xBF)
        return bytes.substr(3);   // UTF-8 BOM: already the text we want
    if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF &&
        (unsigned char)bytes[1] == 0xFE) {
        // UTF-16LE, the encoding Notepad still writes by default on Windows.
        std::wstring w;
        w.reserve(bytes.size() / 2);
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            w.push_back((wchar_t)((unsigned char)bytes[i] |
                                  ((unsigned char)bytes[i + 1] << 8)));
        return wide_to_utf8(w);
    }
    if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFE &&
        (unsigned char)bytes[1] == 0xFF) {
        std::wstring w;
        w.reserve(bytes.size() / 2);
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            w.push_back((wchar_t)(((unsigned char)bytes[i] << 8) |
                                  (unsigned char)bytes[i + 1]));
        return wide_to_utf8(w);
    }
    return bytes;
}

std::vector<std::string> targets_parse_list(const std::string& body) {
    std::vector<std::string> out;
    std::string text = body;
    // Tolerate the BOM here too, so a caller that skipped targets_file_text
    // still gets sensible lines for the common UTF-8 case.
    if (text.size() >= 3 &&
        (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    size_t i = 0;
    while (i <= text.size()) {
        size_t nl = text.find('\n', i);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(i, nl - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        i = nl + 1;
        // Leading blanks are cosmetic; a '#' in the first non-blank position
        // starts a comment. A '#' later in the line stays part of the path:
        // '#' is legal in Windows file names and silently eating it would turn
        // a real path into a missing one.
        size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        if (b >= line.size()) continue;
        if (line[b] == '#') continue;
        line = line.substr(b);
        // Paths typed by hand often arrive quoted; the quotes are never part of
        // a path the user meant.
        if (line.size() >= 2 && line.front() == '"' && line.back() == '"')
            line = line.substr(1, line.size() - 2);
        if (!line.empty()) out.push_back(line);
        if (nl == text.size()) break;
    }
    return out;
}

// ---------------------------------------------------------------- nesting rules
bool targets_is_within(const std::wstring& a, const std::wstring& b) {
    if (a.size() < b.size()) return false;
    if (_wcsnicmp(a.c_str(), b.c_str(), b.size()) != 0) return false;
    if (a.size() == b.size()) return true;         // same path
    if (b.back() == L'\\') return true;            // b is a drive root like "C:\"
    return a[b.size()] == L'\\';                   // proper child directory
}

bool targets_prune(const std::vector<std::wstring>& in, std::vector<std::wstring>& out,
                   std::string& err) {
    out.clear();
    err.clear();
    for (const auto& p : in) {
        bool dup = false;
        for (const auto& q : out) {
            if (_wcsicmp(p.c_str(), q.c_str()) == 0) { dup = true; break; }
        }
        if (!dup) out.push_back(p);
    }
    for (size_t i = 0; i < out.size(); ++i) {
        for (size_t j = 0; j < out.size(); ++j) {
            if (i == j) continue;
            if (targets_is_within(out[i], out[j])) {
                err = wide_to_utf8(out[i]) + " is inside " + wide_to_utf8(out[j]) +
                      " - drop the nested path; scanning " + wide_to_utf8(out[j]) +
                      " already covers it, and keeping both would count the same files twice";
                out.clear();
                return false;
            }
        }
    }
    return true;
}

// ------------------------------------------------------------------- wildcards
bool targets_split_glob(const std::wstring& pattern, std::wstring& dir, std::wstring& leaf) {
    const size_t star = pattern.find_first_of(L"*?");
    if (star == std::wstring::npos) return false;
    const size_t sep = pattern.find_last_of(L'\\');
    if (sep == std::wstring::npos) {
        // "*" with no directory: nothing sensible to expand against.
        dir.clear();
        leaf = pattern;
        return true;
    }
    dir = pattern.substr(0, sep);
    leaf = pattern.substr(sep + 1);
    return true;
}

bool targets_expand_glob(const std::string& pattern, std::vector<std::wstring>& out,
                         std::string& err) {
    out.clear();
    err.clear();
    std::wstring pat = utf8_to_wide(pattern);
    for (auto& c : pat) if (c == L'/') c = L'\\';

    // Expand component by component. Each wildcard component matches exactly
    // one level (the children of the prefix), never their descendants - that is
    // the "top level only, not recursive globbing" contract, and it also keeps
    // "D:\Projects\*\backup" meaningful without the cost of a full walk.
    std::vector<std::wstring> prefixes;   // "" = relative to the current directory
    prefixes.push_back(L"");
    size_t start = 0;
    while (start <= pat.size()) {
        size_t sep = pat.find(L'\\', start);
        if (sep == std::wstring::npos) sep = pat.size();
        const std::wstring comp = pat.substr(start, sep - start);
        start = sep + 1;
        if (comp.empty()) continue;   // tolerate "D:\" and doubled separators
        std::vector<std::wstring> next;
        const bool wildcard = comp.find(L'*') != std::wstring::npos ||
                              comp.find(L'?') != std::wstring::npos;
        if (wildcard) {
            for (const auto& pre : prefixes) {
                const std::wstring needle = pre.empty() ? comp : pre + L"\\" + comp;
                WIN32_FIND_DATAW fd{};
                HANDLE h = FindFirstFileW(needle.c_str(), &fd);
                if (h == INVALID_HANDLE_VALUE) continue;
                do {
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                    if (fd.cFileName[0] == L'.' &&
                        (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0)))
                        continue;
                    next.push_back(pre.empty() ? std::wstring(fd.cFileName)
                                               : pre + L"\\" + fd.cFileName);
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
        } else {
            for (const auto& pre : prefixes)
                next.push_back(pre.empty() ? comp : pre + L"\\" + comp);
        }
        prefixes.swap(next);
        if (prefixes.empty()) break;
    }
    if (prefixes.empty()) {
        err = "wildcard matched nothing: " + pattern;
        return false;
    }

    // Deterministic order: case-insensitive sort, then exact duplicates out.
    std::sort(prefixes.begin(), prefixes.end(),
              [](const std::wstring& a, const std::wstring& b) {
                  return _wcsicmp(a.c_str(), b.c_str()) < 0;
              });
    prefixes.erase(std::unique(prefixes.begin(), prefixes.end(),
                               [](const std::wstring& a, const std::wstring& b) {
                                   return _wcsicmp(a.c_str(), b.c_str()) == 0;
                               }),
                   prefixes.end());

    for (const auto& p : prefixes) {
        std::wstring w;
        std::string e;
        if (!normalise_target(wide_to_utf8(p), w, e)) {
            err = "wildcard target " + pattern + ": " + e;
            return false;
        }
        out.push_back(w);
    }
    return true;
}

// ----------------------------------------------------------------- resolution
int targets_priority(const std::string& name, std::string& err) {
    err.clear();
    if (name == "idle")    return THREAD_PRIORITY_IDLE;
    if (name == "lowest")  return THREAD_PRIORITY_LOWEST;
    if (name == "normal")  return THREAD_PRIORITY_NORMAL;
    if (name == "above")   return THREAD_PRIORITY_ABOVE_NORMAL;
    if (name == "highest") return THREAD_PRIORITY_HIGHEST;
    err = "unknown priority '" + name + "'";
    return THREAD_PRIORITY_NORMAL;
}

bool targets_resolve(const std::vector<std::string>& raw, std::vector<std::wstring>& out,
                     std::string& err) {
    out.clear();
    err.clear();
    std::vector<std::wstring> norm;
    for (const auto& r : raw) {
        if (r.find('*') == std::string::npos && r.find('?') == std::string::npos) {
            std::wstring w;
            if (!normalise_target(r, w, err)) return false;
            norm.push_back(w);
        } else {
            std::vector<std::wstring> expanded;
            if (!targets_expand_glob(r, expanded, err)) return false;
            for (const auto& e : expanded) norm.push_back(e);
        }
    }
    std::vector<std::wstring> pruned;
    if (!targets_prune(norm, pruned, err)) return false;
    out.swap(pruned);
    return true;
}

// ---------------------------------------------------------------------- drives
std::vector<DriveInfo> drives_list() {
    std::vector<DriveInfo> out;
    const DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        DriveInfo d;
        d.letter = (wchar_t)('A' + i);
        d.path = std::string(1, (char)('A' + i)) + ":\\";
        const std::wstring root = std::wstring(1, d.letter) + L":\\";
        switch (GetDriveTypeW(root.c_str())) {
            case DRIVE_FIXED:      d.type = "fixed";    d.fixed = true; break;
            case DRIVE_REMOVABLE:  d.type = "removable"; break;
            case DRIVE_REMOTE:     d.type = "network";  break;
            case DRIVE_CDROM:      d.type = "cdrom";    break;
            case DRIVE_RAMDISK:    d.type = "ramdisk";  break;
            default:               d.type = "unknown";  break;
        }
        wchar_t label[MAX_PATH + 1] = {0};
        wchar_t fs[MAX_PATH + 1] = {0};
        if (GetVolumeInformationW(root.c_str(), label, MAX_PATH + 1, nullptr, nullptr,
                                  nullptr, fs, MAX_PATH + 1)) {
            d.ready = true;
            d.label = wide_to_utf8(label);
            d.fs = wide_to_utf8(fs);
        }
        ULARGE_INTEGER total = {}, avail = {}, freeb = {};
        if (GetDiskFreeSpaceExW(root.c_str(), &avail, &total, &freeb)) {
            d.ready = true;
            d.capacity = total.QuadPart;
            d.free = freeb.QuadPart;
        }
        out.push_back(d);
    }
    return out;
}

// -------------------------------------------------------- scan thread priority
struct ScanPriority::Impl {
    int priority = THREAD_PRIORITY_NORMAL;
    std::thread watcher;
    std::atomic<bool> stop{false};
    std::mutex mu;
    std::map<DWORD, int> orig;   // thread id -> priority before we touched it
};

// One pass over this process's threads. Every thread except the watcher is
// either the blocked caller or a scan worker, so nothing interactive is
// demoted; the walker and MFT pools are born inside the scan call and are
// caught by the next poll if the first pass ran before they existed.
void ScanPriority::priority_pass(Impl& im) {
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
            std::lock_guard<std::mutex> g(im.mu);
            if (im.orig.count(te.th32ThreadID)) continue;
            HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION,
                                  FALSE, te.th32ThreadID);
            if (!h) continue;
            const int cur = GetThreadPriority(h);
            if (cur != THREAD_PRIORITY_ERROR_RETURN && SetThreadPriority(h, im.priority))
                im.orig[te.th32ThreadID] = cur;
            CloseHandle(h);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
}

ScanPriority::ScanPriority(int priority) {
    if (priority == THREAD_PRIORITY_NORMAL) return;   // the default: nothing to do
    impl_ = new Impl();
    impl_->priority = priority;
    impl_->watcher = std::thread([im = impl_] {
        while (!im->stop.load(std::memory_order_relaxed)) {
            priority_pass(*im);
            // Short sleeps so a pool that is only alive for a second still gets
            // its priority; the scan outlasts this loop either way.
            for (int i = 0; i < 10 && !im->stop.load(std::memory_order_relaxed); ++i)
                Sleep(10);
        }
    });
}

ScanPriority::~ScanPriority() {
    if (!impl_) return;
    impl_->stop.store(true, std::memory_order_relaxed);
    impl_->watcher.join();
    // Give every thread we touched its old priority back; threads that already
    // exited cannot be opened and need no restore.
    std::lock_guard<std::mutex> g(impl_->mu);
    for (const auto& kv : impl_->orig) {
        HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION,
                              FALSE, kv.first);
        if (!h) continue;
        SetThreadPriority(h, kv.second);
        CloseHandle(h);
    }
    delete impl_;
}

} // namespace volundex
