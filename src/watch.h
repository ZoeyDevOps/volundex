// Volundex - live directory watcher (ReadDirectoryChangesW)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// One FILE_NOTIFY_INFORMATION record, decoded. `name` is relative to the
// watched root exactly as the OS reported it.
struct WatchEvent {
    DWORD action = 0;        // FILE_ACTION_ADDED / REMOVED / MODIFIED / RENAMED_*
    std::wstring name;
};

struct WatchOptions {
    std::wstring path;
    int  interval_ms  = 500;  // batch window: one printed line per window
    bool rescan       = false; // re-measure changed subtrees, print byte deltas
    long max_batches  = 0;     // 0 = until Ctrl+C; >0 = automation/test hook
    bool quiet        = false; // no start banner
};

struct WatchTotals {
    uint64_t batches = 0;
    uint64_t added = 0, removed = 0, modified = 0, renamed = 0;
    uint64_t overflows = 0;   // kernel queue overflow: changes were lost
    uint64_t malformed = 0;   // unparsable notification buffers
    uint64_t rescans = 0;
    int64_t  rescan_delta = 0;  // sum of per-directory byte deltas
};

// ---------------------------------------------------------------- pure helpers
// Decodes a ReadDirectoryChangesW buffer. Returns false on a truncated or
// corrupt record (the caller keeps whatever decoded before the fault and asks
// for a rescan). never reads outside [data, data+bytes).
bool watch_parse_buffer(const uint8_t* data, size_t bytes, std::vector<WatchEvent>& out);

// base + "\" + rel, tolerating an empty or trailing-separator base.
std::wstring watch_join(const std::wstring& base, const std::wstring& rel);

// "added" / "removed" / "modified" / "renamed-old" / "renamed-new" / "unknown".
const char* watch_action_name(DWORD action);

// "+2 -1 ~3 >1": added, removed, modified, renamed pairs.
std::string watch_counts(uint64_t added, uint64_t removed, uint64_t modified,
                         uint64_t renamed);

// Signed byte delta for humans: "+1.5 KiB", "-800 B", "0 B".
std::string watch_delta(int64_t bytes);

// "C:\a\x.txt (added); C:\a\old.txt -> C:\a\new.txt (renamed)". Pairs a
// RENAMED_OLD_NAME with the RENAMED_NEW_NAME that follows it. At most
// max_paths entries, then "...".
std::string watch_describe(const std::vector<WatchEvent>& events, size_t max_paths);

// One rescan output line. have_baseline=false prints "no baseline, showing
// full tree" (and no delta: the byte count is the whole subtree); true prints
// the signed delta against the previous measurement.
std::string watch_rescan_line(const std::string& path, uint64_t bytes, int64_t delta,
                              bool have_baseline);

// ------------------------------------------------------------------- watching
// Runs the watcher until Ctrl+C (or max_batches). Prints one line per batch and
// a summary on exit; returns 0 for a clean stop, 1 for an unusable path or a
// fatal read error. Overflow of the kernel queue is reported and counted, not
// treated as fatal.
int watch_run(const WatchOptions& opt);

// Proves the decoders and formatters above on synthetic notification buffers.
bool watch_selftest(std::string& report);

} // namespace volundex
