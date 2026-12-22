// Volundex - scan targets: several paths, target lists, wildcards, drives
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <string>
#include <vector>

namespace volundex {

// ---------------------------------------------------------------- pure helpers
// The parts of target handling that must be provable without touching the
// filesystem live here as plain functions over strings, so `volundex selftest`
// (which must pass without elevation) can pin them down.

// Body of a --targets-file: one path per line. A line whose first non-blank
// character is '#' is a comment; blank and whitespace-only lines are ignored;
// a UTF-8, UTF-16LE or UTF-16BE byte-order mark is tolerated and lines may be
// wrapped in double quotes. Returns the decoded paths in file order.
std::vector<std::string> targets_parse_list(const std::string& body);

// Decodes raw file bytes into the text targets_parse_list() expects: strips a
// byte-order mark and converts UTF-16LE/BE to UTF-8.
std::string targets_file_text(const std::string& bytes);

// True when a is b itself or lies inside b ("C:\Users" is within "C:\").
// Case-insensitive, backslash-separated, after normalisation.
bool targets_is_within(const std::wstring& a, const std::wstring& b);

// Splits "D:\Projects\*" at the last backslash: dir "D:\Projects", leaf "*".
// False when the pattern carries no wildcard metacharacter.
bool targets_split_glob(const std::wstring& pattern, std::wstring& dir, std::wstring& leaf);

// "idle|lowest|normal|above|highest" -> a THREAD_PRIORITY_* value.
// Returns THREAD_PRIORITY_NORMAL and fills err for anything else.
int targets_priority(const std::string& name, std::string& err);

// ------------------------------------------------------------------ resolution
// Given the raw targets as typed (positional paths, --targets entries, lines of
// a targets file), produce the list to scan:
//   * a wildcard target expands one level per metacharacter component,
//     directories only, sorted case-insensitively for determinism;
//   * every target is normalised (normalise_target) and must exist;
//   * exact duplicates are collapsed silently (case-insensitively);
//   * a target nested inside another is rejected with a clear error - the
//     outer scan already covers it, so keeping both would double count.
// Fills out with the surviving normalised paths in user order and returns
// false with err when anything is wrong.
bool targets_resolve(const std::vector<std::string>& raw, std::vector<std::wstring>& out,
                     std::string& err);

// The dedupe/overlap stage alone, string-only, so the selftest can exercise it
// without a filesystem: drops case-insensitive duplicates, errors on nesting.
bool targets_prune(const std::vector<std::wstring>& in, std::vector<std::wstring>& out,
                   std::string& err);

// Expands one wildcard target ("D:\Projects\*") into matching directories.
// Returns false (err) when the pattern matches nothing or names no directory.
bool targets_expand_glob(const std::string& pattern, std::vector<std::wstring>& out,
                         std::string& err);

// ---------------------------------------------------------------------- drives
struct DriveInfo {
    wchar_t letter = 0;          // 'C'
    std::string path;            // "C:\"
    std::string label;           // volume label, "" when none
    std::string fs;              // "NTFS", "FAT32", "" when not ready
    std::string type;            // fixed | removable | network | cdrom | ramdisk | unknown
    uint64_t capacity = 0;       // bytes, 0 when not ready
    uint64_t free = 0;           // bytes free
    bool ready = false;          // volume could be queried
    bool fixed = false;          // GetDriveTypeW() == DRIVE_FIXED
};

// Every drive letter the system reports, in letter order. Read-only: asks the
// OS, never mounts or wakes anything.
std::vector<DriveInfo> drives_list();

// ------------------------------------------------------------- multi-path scan
// Per-root totals so the caller can keep history per path even when several
// paths were scanned into one tree.
struct RootTotal {
    std::wstring path;           // normalised root, e.g. "C:\Users"
    uint64_t size = 0;
    uint64_t alloc = 0;
    uint64_t files = 0;
    uint64_t dirs = 0;
};

// Scans one or more targets. With a single path this is exactly
// scan_dispatch(opt, ...) - byte-identical behaviour and tree shape. With
// several, each target is scanned into its own tree and the trees are merged
// under a virtual root whose children are the named roots, so statistics and
// exports stay coherent: the roots are guaranteed disjoint by targets_resolve,
// and per-root totals come from each sub-scan rather than being recomputed.
bool scan_targets(const std::vector<std::wstring>& paths, const ScanOptions& opt,
                  Tree& tree, ScanStats& st, ScanResult& out,
                  std::vector<RootTotal>* per_root = nullptr,
                  std::atomic<bool>* cancel = nullptr);

// -------------------------------------------------------- scan thread priority
// Applies a THREAD_PRIORITY_* value to the scan threads while a scan runs.
//
// The walker and MFT engines own their pools and spawn them inside the scan
// call, and Windows does not let a child inherit the creating thread's
// priority, so the priority is applied from a short-lived watcher thread that
// visits every thread of this process (except itself) for as long as the scan
// is running, records each thread's original priority and restores it on
// destruction. In a CLI scan the only other threads are the scan pool; the
// watcher is never started unless a priority was requested.
class ScanPriority {
public:
    explicit ScanPriority(int priority);
    ScanPriority(const ScanPriority&) = delete;
    ScanPriority& operator=(const ScanPriority&) = delete;
    ~ScanPriority();

private:
    struct Impl;
    Impl* impl_ = nullptr;
    static void priority_pass(Impl& im);
};

} // namespace volundex
