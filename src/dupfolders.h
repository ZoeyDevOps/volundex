// Volundex - duplicate-folder search and the unique-files-only tree filter
// SPDX-License-Identifier: Apache-2.0
//
// Both features answer "where is the same content stored twice?" at directory
// granularity, on an already-scanned, aggregated tree (Tree::aggregate() must
// have run: the rollups feed every comparison here).
//
// find_duplicate_folders groups directories whose complete relative structure
// and file sizes match. Two copies of a folder compare equal no matter which
// order the scan engine materialised their children in, because children are
// visited in folded-name order. When verify_content is on, every file pair is
// additionally confirmed with the duplicate finder's own 128-bit content
// fingerprint (tree.cpp's content_fingerprint, shared - not a second hash),
// and each file's content is hashed at most once per run: a per-node memo
// serves later comparisons, which is what keeps the nested-group case (a
// duplicated parent contains duplicated children) from hashing the same bytes
// twice. Work is bounded: the candidate enumeration stops with an error at
// the directory cap, and the content pass stops with an error at the hashing
// byte cap - on either, `out` is left empty and `err` explains the stop.
//
// tree_apply_unique_only is the '"Unique files only" mode' filter: it removes
// every file whose (size, content hash) appears more than once in the tree,
// leaving only provably unique files. Sizes seen once are unique without any
// I/O; only shared sizes cost a fingerprint. Unhashable files (cloud
// placeholders, vanished, unreadable) stay - the mode only removes what it
// can prove is duplicated - and once the hashing budget is gone the pass
// stops hashing and keeps everything unproven, reporting that through
// *budget_exhausted. Removal reuses the same arena-rebuild mechanics as
// tree_apply_include_only() in tree.cpp: surviving nodes are re-compacted and
// the tree is re-aggregated, so every rollup shrinks with the files.
#pragma once
#include "common.h"

#include <string>
#include <vector>

namespace volundex {

// tree.cpp - the duplicate finder's 128-bit content fingerprint (two seeded
// FNV-1a lanes over head+tail windows, the whole file when it is small).
// Exported from tree.cpp so the duplicate-folder search and the unique-only
// filter hash with exactly the same function the duplicate finder uses,
// instead of growing a second implementation. Returns false when the file
// could not be read (vanished, unreadable).
bool content_fingerprint(const std::string& path, uint64_t size, std::string& out);

// ---------------------------------------------------------------- options
struct DupFolderOptions {
    // Verify that corresponding files really have identical bytes with the
    // content fingerprint. Without it, groups rest on structure + sizes only
    // (the fast definition), and content_verified stays false.
    bool verify_content = true;
    // Cap on directories examined while collecting candidates. 0 = default
    // (200000). Hitting the cap stops the search with an error.
    size_t max_dirs = 0;
    // Cap on bytes read for content fingerprints. 0 = default (512 MiB).
    // Hitting the cap stops the search with an error.
    uint64_t max_hash_bytes = 0;
    // Cap on reported groups, after ranking by wasted bytes. 0 = default (50).
    size_t max_groups = 0;
};

struct DupFolderGroup {
    std::vector<uint32_t> dirs;      // member node ids, reference copy first
    std::vector<std::string> paths;  // UTF-8 paths, same order as `dirs`
    uint64_t size = 0;               // bytes per member (whole subtree)
    uint64_t files = 0;              // files per member
    uint64_t wasted = 0;             // size * (members - 1)
    bool content_verified = false;   // fingerprints confirmed byte equality
};

struct DupFolderStats {
    uint64_t dirs_examined = 0;  // candidate directories enumerated
    uint64_t files_compared = 0; // file pairs checked in the content pass
    uint64_t bytes_hashed = 0;   // bytes read for fingerprints (memo misses)
    uint64_t memo_hits = 0;      // fingerprint lookups served by the memo
};

// Groups directories with identical relative structure and file sizes (and,
// with verify_content, identical file bytes). Returns true when the search
// finished - possibly with zero groups. Returns false only when a work cap
// was hit: `out` is emptied, `err` explains which cap, and the caller should
// surface the message rather than retry with the same limits.
bool find_duplicate_folders(const Tree& t, const DupFolderOptions& opt,
                            std::vector<DupFolderGroup>& out, DupFolderStats* stats,
                            std::string& err);

// ---------------------------------------------------------------- unique
struct UniqueOnlyOptions {
    // Cap on bytes read for content fingerprints. 0 = default (512 MiB).
    // Unlike find_duplicate_folders, hitting the cap is not an error: hashing
    // simply stops, every unproven file stays, and *budget_exhausted says so.
    uint64_t hash_byte_budget = 0;
    // Cap on files hashed. 0 = default (65536).
    size_t hash_file_cap = 0;
};

// Removes every file whose (size, content hash) appears more than once in the
// tree; always returns true (there is no caller error to report). Set
// *budget_exhausted (when given) tells the caller the hashing budget ran out
// and part of the tree was left unfiltered for lack of proof.
bool tree_apply_unique_only(Tree& t, const UniqueOnlyOptions& opt, ScanStats* stats,
                            bool* budget_exhausted);

// Pure-function tests: identical in-memory trees match, a one-file difference
// does not, caps are honoured with the documented error contract, and the
// content path (real files on disk) hashes each distinct file exactly once
// across nested groups. Appends PASS/FAIL lines in the suite format and
// returns true when every check passed.
bool dupfolders_selftest(std::string& report);

} // namespace volundex
