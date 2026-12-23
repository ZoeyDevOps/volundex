// Volundex - snapshot format
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

struct DiffEntry {
    std::string path;
    uint64_t    from = 0;
    uint64_t    to = 0;
    const char* kind = "grew";
};

// The USN checkpoint written by format version 4 (see snapshot.cpp): the
// journal identity the snapshot was refreshed against and the highest journal
// USN the tree already reflects. All zeros (the default) means "no checkpoint":
// a v4 file saved without a refresh, or any v1-v3 file, loads as no-checkpoint
// and the next refresh falls back to a full scan.
struct UsnCheckpoint {
    uint64_t journal_id = 0;
    uint64_t next_usn = 0;
    uint32_t volume_serial = 0;
    // The position alone says nothing: a new journal starts at 0.
    bool has() const { return journal_id != 0; }
};

// Scan provenance carried inside format version 5 (see snapshot.cpp): the
// refusal tally, depth-cap flag and warning strings `scan --json` reports. A
// v3/v4 file has no provenance block and loads with every field empty/zero.
struct SnapshotProvenance {
    uint64_t refused_entries = 0;
    bool depth_capped = false;
    std::vector<std::string> warnings;
};

bool snapshot_save(const Tree& t, const std::string& path, std::string& err,
                   const UsnCheckpoint& checkpoint = UsnCheckpoint(),
                   const SnapshotProvenance& provenance = SnapshotProvenance());
bool snapshot_load(const std::string& path, Tree& t, std::string& err,
                   UsnCheckpoint* checkpoint = nullptr,
                   SnapshotProvenance* provenance = nullptr);
// Compare files and folders at all depths and retain at most min(top, budget) changes.
std::vector<DiffEntry> snapshot_diff(const Tree& a, const Tree& b, size_t top, size_t budget = 200000);
bool file_mtime(const std::string& path, int64_t& mtime, uint64_t& size);

// CRC-32 (IEEE 802.3) of a byte range - the checksum written in the snapshot
// trailer. Exposed so the self-test can prove the trailer arithmetic without
// reaching into the file format.
uint32_t snapshot_crc32(const void* data, size_t len);

// Pure layout guard: "" when a file of `file_bytes` could hold the structure a
// header claims (node_count records, name_chars UTF-16 units, root_len bytes,
// plus the 4-byte trailer from version 3 on, the 20-byte USN checkpoint from
// version 4 on, the 16-byte fixed provenance prefix from version 5 on and the
// longer node records and two counts of the details from version 6 on),
// otherwise the reason it cannot. v5 warnings are variable-length after that
// prefix; snapshot_load bounds them against the file size separately.
// The loader turns a non-empty result into its error message, so the size claim
// is rejected before a single byte is allocated.
std::string snapshot_layout_problem(uint64_t node_count, uint64_t name_chars, uint32_t root_len,
                                    uint64_t file_bytes, bool has_trailer,
                                    bool has_checkpoint = false,
                                    bool has_provenance = false,
                                    bool has_details = false);

// Checksum, corrupt-trailer and header/node-list self-checks. Appends PASS/FAIL
// lines to `report` and returns true when every case passed.
bool snapshot_selftest(std::string& report);

} // namespace volundex
