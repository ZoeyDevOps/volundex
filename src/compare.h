// Volundex - directory-vs-directory comparison
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// `volundex compare A B` answers the question a snapshot diff cannot: how does
// the folder in front of me differ from the copy next to it? Two trees are
// scanned and matched by the path *relative to each root*, so C:\share\x\y
// pairs with D:\backup\share-copy\x\y even though the roots are named
// differently and live on different volumes.
//
// Matching is case-insensitive (ASCII folding): both sides describe Windows
// paths, where Report.TXT and report.txt are the same entry, and a restored
// backup may well disagree with its source about the case of a name.
enum class CompareStatus : uint8_t {
    OnlyA,        // present in the first tree only  (removed)
    OnlyB,        // present in the second tree only (added)
    SizeDiffers,  // a file on both sides, different length
    TypeDiffers,  // a file on one side and a folder on the other
};

struct CompareEntry {
    std::string   path;               // UTF-8, backslash separated, relative to its root
    uint64_t      size_a = 0;         // bytes; 0 when the path is absent from A
    uint64_t      size_b = 0;
    int64_t       delta  = 0;         // size_b - size_a, saturating
    CompareStatus status = CompareStatus::OnlyA;
    bool          a_dir = false;      // shape on side A (false when absent)
    bool          b_dir = false;
};

struct CompareOptions {
    // Rows whose |delta| is below this are dropped from the listing. The
    // summary counts every row regardless: a display filter must never make a
    // difference invisible to the exit code.
    uint64_t min_delta = 0;
};

struct CompareSummary {
    std::vector<CompareEntry> rows;   // filtered, sorted by |delta| desc then path
    uint64_t rows_total = 0;          // rows before --min-delta
    // Row counts, not byte counts: a file (or a folder that exists on one side
    // only and holds no files) is one row.
    uint64_t added = 0, removed = 0, changed = 0;
    uint64_t added_bytes = 0;         // bytes present only in B
    uint64_t removed_bytes = 0;       // bytes present only in A
    uint64_t changed_bytes = 0;       // sum of |delta| over changed rows
    uint64_t matched_files = 0, matched_dirs = 0;
    uint64_t files_a = 0, files_b = 0;
    uint64_t bytes_a = 0, bytes_b = 0;

    bool identical() const { return added == 0 && removed == 0 && changed == 0; }
    int64_t net_delta() const;        // bytes_b - bytes_a, saturating
};

// The comparison itself. Pure: it reads the two trees and touches nothing on
// disk, so the self-test drives it with hand-built Trees.
//
// A folder exists in the result only when it differs in *shape* (a file on one
// side, a folder on the other) or when it exists on one side and holds no
// files: a folder's byte difference is always the sum of the file rows beneath
// it, so emitting the ancestors too would bury the real changes under a list of
// directories whose delta is just their contents.
CompareSummary compare_trees(const Tree& a, const Tree& b,
                             const CompareOptions& opt = CompareOptions());

const char* compare_status_label(CompareStatus s);   // "only in A", "size differs", ...
const char* compare_status_token(CompareStatus s);   // "only_a", "size_differs", ...

// 0 when the trees are identical, 1 when they differ. (2 is "could not
// compare" and belongs to the caller, which is where the scan can fail.)
int compare_exit_code(const CompareSummary& s);

// The table: header naming both roots, one row per difference, largest byte
// difference first, then the summary line. `limit` caps the printed rows only
// (0 = no cap); the summary always describes the whole comparison.
std::string compare_table(const CompareSummary& s, const std::string& root_a,
                          const std::string& root_b, size_t limit);

// The same result for scripts: every row that survived --min-delta, with exact
// byte counts. Truncating this would let a script silently miss a file that the
// table merely chose not to print.
std::string compare_json(const CompareSummary& s, const std::string& root_a,
                         const std::string& root_b);

// Pure-function cases: identical, added, removed, size, type change, empty
// folder, case folding, differing roots, ordering, filters. Appends PASS/FAIL
// lines to `report` and returns true when every case passed.
bool compare_selftest(std::string& report);

} // namespace volundex
