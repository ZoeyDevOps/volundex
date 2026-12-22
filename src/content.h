// Volundex - bounded in-file content search (plain text, OOXML, ZIP/ODF,
// gzip, HTML, best-effort PDF)
// SPDX-License-Identifier: Apache-2.0
//
// Contract, in one place:
//   - The scan root is the only authority. `content_path_inside_root()` gates
//     every path; a candidate outside the root is never opened.
//   - Files above ContentOptions::max_file_bytes are skipped unread; a file
//     that passes is read under a per-file read cap (the central directory of
//     an OOXML file / ZIP archive and the trailer of a gzip stream live at the
//     end, so those are read whole or not at all).
//   - A NUL byte in the first 4096 bytes marks a non-text file; those are
//     skipped with "binary". OOXML, ZIP and gzip containers legitimately
//     contain NULs, so the check applies only to the plain-text/HTML routes
//     and to each inflated archive member / gzip payload.
//   - regex=1 reuses the query engine's regex guards verbatim: the pattern is
//     validated by compiling it as a `name:regex:` term (see the safety note
//     in query.cpp), so the 256-character cap and the catastrophic-
//     backtracking families are refused with the same messages.
//   - ZIP (.zip and the ODF/EPUB/JAR document flavours) is walked entry by
//     entry: at most 256 entries, per-part and total inflated work bounded by
//     the text budget, CRC-32 verified; XML/HTML members are stripped of
//     markup and binary members are skipped. gzip is one bounded raw-deflate
//     stream with its CRC-32/size trailer verified; tar.gz and other archive
//     formats (7z, rar, tar, bz2, xz) are refused by name with a reason.
//   - PDF is best effort: only streams with no filter or with /FlateDecode
//     are decoded, text is taken between BT/ET, and when nothing can be
//     decoded the file is skipped with a reason instead of searched raw.
//   - Every skip is reported per file with its reason; the whole query runs
//     under a wall-clock budget and a hard cap on returned matches.
#pragma once
#include "common.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace volundex {

struct ContentOptions {
    std::string root;                    // scan root; set to refuse out-of-root paths
    std::string query;                   // substring, or a regex when regex=true
    bool regex = false;
    std::vector<std::string> exts;       // caller filter, no dot, e.g. {"docx","txt"}
    size_t limit = 100;                  // hard cap on matching rows
    uint64_t max_file_bytes = 64ull << 20;    // skip files above this, unread
    uint64_t max_read_bytes = 16ull << 20;   // bytes read from one file
    uint64_t max_text_bytes = 16ull << 20;   // extracted-text bound per file
    double time_budget_s = 5.0;          // wall clock for the whole query
    size_t max_excerpt = 200;            // bytes of context around a hit
    size_t max_skips_listed = 64;        // skip rows kept in the result
    size_t max_hits_per_file = 3;        // excerpts reported for one file
};

// One row per examined file: either a match (offset + excerpt, one row per
// hit up to max_hits_per_file) or a skip (reason, one row).
struct ContentRow {
    std::string path;
    uint64_t size = 0;
    int64_t mtime = 0;
    bool skipped = false;
    std::string reason;          // "too big (N bytes)", "binary", ...
    bool partial = false;        // only the first max_read_bytes were searched
    uint64_t offset = 0;         // byte offset of the hit in the extracted text
    std::string excerpt;
};

struct ContentResult {
    std::vector<ContentRow> rows;
    size_t matches = 0;          // matching rows (hits), not including skips
    size_t files_seen = 0;       // candidates handed to scan_file()
    size_t files_read = 0;       // files actually opened and decoded
    bool truncated = false;      // stopped at the match cap
    bool budget_exhausted = false;   // stopped at the wall clock
    std::string error;           // request-level problem (e.g. a read error)
};

// One query, many files. init() compiles the matcher and starts the clock;
// scan_file() then judges, reads and searches one candidate. Nothing here
// writes to disk, follows a path outside the root handed to it, or runs
// without the caps above.
class ContentSearch {
public:
    ContentSearch();
    ~ContentSearch();
    ContentSearch(const ContentSearch&) = delete;
    ContentSearch& operator=(const ContentSearch&) = delete;

    // Compiles the matcher: substring (ASCII case-insensitive) or regex under
    // the query engine's guards. Returns false and fills `err` for an empty
    // query or a rejected pattern.
    bool init(const ContentOptions& opt, std::string& err);

    // Examines one candidate. Size, extension and containment are checked
    // before the file is opened; every skip lands in res.rows with its
    // reason. After budget_exhausted() goes up, calls return immediately.
    void scan_file(const std::string& path, uint64_t size, int64_t mtime);

    // The same judgement over bytes the caller already holds. This is what
    // scan_file calls after its bounded read, and what the selftest drives so
    // the whole suite stays off the disk. `partial` marks a read that stopped
    // at the read cap.
    void scan_buffer(const std::string& path, uint64_t size, int64_t mtime,
                     const std::string& bytes, bool partial);

    bool budget_exhausted() const;

    ContentResult res;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// True when `path` names something inside `root`: case-insensitive and
// separator-agnostic, boundary-aware ("C:\root2" is not inside "C:\root"),
// and the root itself is not a file inside it. The scan registry owns the
// roots; this check keeps the guarantee local to the content code.
bool content_path_inside_root(const std::string& path, const std::string& root);

// In-memory test suite: a plain-text hit, a docx hit built in memory (zip
// writer included), a binary file skipped, a too-big file skipped, a regex
// guard rejection and an out-of-root path refused - plus HTML entities and
// a best-effort PDF hit. Never touches the disk. One PASS/FAIL line per
// case in the suite format; true when every check passed.
bool content_selftest(std::string& report);

} // namespace volundex
