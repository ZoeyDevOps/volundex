// Volundex - scan history switch
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// Process-wide switch for the scan-history write. Every scan appends one row to
// %LOCALAPPDATA%\Volundex\history.tsv so "is this folder growing?" is answerable
// without snapshot files. A fleet that does not want per-endpoint history can
// turn that write off entirely.
//
// Precedence, highest first:
//   1. VOLUNDEX_NO_HISTORY in the environment, when set to 1/true/yes/on
//      (case-insensitive, surrounding blanks ignored). An MDM policy or a
//      wrapper script can disable the file without changing any command line,
//      and the environment cannot be overridden back on at runtime.
//   2. history_set_enabled(false), the one-line call a CLI flag makes.
//
// Disabled means history_append() returns true without creating the Volundex
// directory or touching history.tsv. Reads keep working, so history already on
// disk stays visible. Refusing to record is not a failure: the scan succeeded.
void history_set_enabled(bool enabled);
bool history_enabled();

// One recorded scan of a root, oldest first when read through history_points().
struct HistoryPoint {
    int64_t ts = 0;
    uint64_t size = 0;
    uint64_t alloc = 0;
    uint64_t files = 0;
    uint64_t dirs = 0;
};

// All stored points for `root` (same path matching the scanner uses), oldest
// first, capped to the most recent `limit` when limit > 0.
std::vector<HistoryPoint> history_points(const std::string& root, int limit);

// History line chart (parity row 130): a standalone SVG or a
// self-contained HTML page drawing size / allocated over time with axes, grid
// lines, labelled extremes and data points. Pure string functions over the
// points, so the suite never touches the disk.
std::string history_svg(const std::string& root, const std::vector<HistoryPoint>& points);
std::string history_html(const std::string& root, const std::vector<HistoryPoint>& points);

// Pure svg/html rendering cases + TSV escape round-trip; no disk access.
bool history_selftest(std::string& report);

} // namespace volundex
