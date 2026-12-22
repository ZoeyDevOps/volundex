// Volundex - a .zip archive as a scan target (TreeSize parity)
// SPDX-License-Identifier: Apache-2.0
//
// TreeSize lets you point the scanner at a .zip and browse it like a folder.
// This header provides the same for Volundex: build_tree_from_zip() turns an
// archive into the same Tree the MFT engine and the walker produce, from the
// central directory alone. No entry data is ever read or inflated: sizes,
// timestamps and the directory structure all come from the directory records,
// exactly like a scan of a filesystem never opens file contents to build the
// tree. The heavy lifting (EOCD/ZIP64 location, name normalisation, the
// encrypted/bomb guards) is zip.cpp's; this layer only shapes its records
// into parent/child nodes.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "common.h"   // Tree

namespace volundex {

// What the tree build did with the archive's records. Files and dirs count
// tree nodes; the three "skipped" counters name every record the tree
// deliberately does not carry, so a caller (and the selftest) can tell an
// honest skip from a silent one.
struct ZipTreeCounts {
    uint64_t records = 0;      // central-directory records the tree was offered
    uint64_t files = 0;        // file nodes added
    uint64_t dirs = 0;         // directory nodes (explicit and implicit)
    uint64_t encrypted = 0;    // records rejected: encrypted (Volundex never decrypts)
    uint64_t unsafe = 0;       // records rejected: unusable/escaping name (belt-and-braces)
    uint64_t duplicates = 0;   // records rejected: another entry already owns the path
    uint64_t skipped_total = 0;// records zip_open itself skipped (hostile names, bad sizes)
    // Human one-line notes for the refusals, names display-escaped
    // (zip_display_name), so a caller can print exactly what was left out and
    // why. Nothing here may contain a control byte.
    std::vector<std::string> refused_notes;
};

// Builds the archive's tree into `out`. The root node is named after the
// archive file (basename, e.g. "backup.zip"), file nodes carry the central
// directory's uncompressed size and DOS timestamp, and directories - explicit
// entries and implicit ones inferred from "a/b/c.txt" paths - are NF_DIR.
// Returns false with a message in `err` when the archive cannot be read or
// would exceed `max_entries` tree nodes (default 1,000,000); `out` is left
// empty on failure. `counts`, when given, receives the per-record decisions.
bool build_tree_from_zip(const std::wstring& path, Tree& out, std::string& err,
                         uint64_t max_entries = 1000000,
                         ZipTreeCounts* counts = nullptr);

// Synthetic in-memory archives written to per-user temp files (the same
// scratch policy as the snapshot suite): flat, nested-only paths, implicit
// directories, an encrypted record skipped, the entry cap, hostile
// "../x" and absolute names refused. One PASS/FAIL line per case.
bool ziptree_selftest(std::string& report);

} // namespace volundex
