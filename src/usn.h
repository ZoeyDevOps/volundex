// Volundex - USN change journal: incremental refresh of an existing tree.
// SPDX-License-Identifier: Apache-2.0
//
// The update sequence number (USN) journal is NTFS's log of every file change
// on a volume. Reading it needs an elevated handle on \\.\X: (the same handle
// the MFT reader needs); applying the decoded records to a tree does not.
// Together they let `volundex refresh <snapshot>` update a stored tree from the
// records written since the last scan instead of rescanning the volume - the
// one case where a second look does not cost a full scan.
//
// The layer is split so that everything testable without a volume handle is a
// pure function (the same split watch.cpp uses):
//
//   usn_decode_buffer()   raw FSCTL_READ_USN_JOURNAL buffer -> UsnRecords
//   usn_checkpoint_verdict()  stored checkpoint vs live journal -> decision
//   usn_apply()           UsnRecords -> tree surgery (add/delete/rename/dirty)
//
// and the volume side is small: usn_query()/usn_read() open \\.\X:, run the
// two FSCTLs and feed the buffers to the decoder.
//
// USN records carry no file sizes, so a size change can never be re-derived
// from the journal. usn_apply() therefore measures created files by path (a
// plain metadata read, no elevation) and, for everything it cannot attribute
// or re-measure, marks the owning subtree dirty in UsnApplyStats instead of
// guessing. It never writes to the volume.
#pragma once
#include "common.h"
#include "snapshot.h"   // UsnCheckpoint (persisted by snapshot v4)

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace volundex {

// ------------------------------------------------------------ reason bits
// WinNT.h values. Note USN_REASON_DATA_OVERWRITE == 0, so "the data changed"
// cannot be tested as a bit; see usn_reason_transitions().
constexpr uint32_t kUsnDataOverwrite  = 0x00000000u;
constexpr uint32_t kUsnDataExtend     = 0x00000001u;
constexpr uint32_t kUsnDataTruncation = 0x00000002u;
constexpr uint32_t kUsnFileCreate     = 0x00000200u;
constexpr uint32_t kUsnFileDelete     = 0x00000201u;
constexpr uint32_t kUsnRenameOld      = 0x00001000u;
constexpr uint32_t kUsnRenameNew      = 0x00002000u;
constexpr uint32_t kUsnClose          = 0x80000000u;

// The Reason field is cumulative since the file was opened, and the CLOSE
// record of an open instance carries every reason that open accumulated.
// usn_apply therefore acts on CLOSE records only: a record without CLOSE
// describes a file whose open instance is still live and whose final state
// will arrive in a later CLOSE record.
//
// The reason values are enumeration members, not disjoint bits: FILE_CREATE
// is 0x200 and FILE_DELETE is 0x201, so a plain `reason & 0x200` test matches
// a delete too. Match on (reason & flag) == flag, which is exact for these
// values because each flag's low byte is unique within its family.
inline bool usn_has_reason(uint32_t reason, uint32_t flag) {
    return (reason & flag) == flag;
}

// -------------------------------------------------------------- one record
struct UsnRecord {
    uint64_t file_ref = 0;    // FileReferenceNumber, masked to the 48-bit record number
    uint64_t parent_ref = 0;  // ParentFileReferenceNumber, masked the same way
    uint64_t file_id = 0;     // the full 64-bit FileReferenceNumber (sequence number
                              // included), as OpenFileById wants it
    int64_t  usn = 0;         // this record's USN (strictly increasing per journal)
    uint64_t timestamp = 0;   // 100 ns units, as in the raw record
    uint32_t reason = 0;      // cumulative reason bits (the constants above)
    uint32_t attributes = 0;  // FILE_ATTRIBUTE_* of the record's name
    std::wstring name;        // file name of the record (no trailing NUL)
};

// ------------------------------------------------------------ journal info
struct UsnJournalInfo {
    uint64_t journal_id = 0;  // UsnJournalID: changes when the journal is deleted/recreated
    uint64_t first_usn = 0;   // oldest USN still in the journal
    uint64_t next_usn = 0;    // USN the next record will carry
};

// Counters produced while decoding; volume reads add the FSCTL totals on top.
struct UsnReadStatsLite {
    uint64_t records_decoded = 0;
    uint64_t records_kept = 0;
    uint64_t records_skipped = 0;
    uint64_t records_partial = 0;
    int64_t  next_usn = 0;    // the 8-byte buffer header: journal USN past the last record here
};

// ---------------------------------------------------------- pure decoding
// Decodes one buffer as returned by FSCTL_READ_USN_JOURNAL: 8-byte NextUsn
// header followed by USN_RECORD_V2 (or V3) records back to back. Records whose
// reason bits are outside the tracked set (and all V3 records, which are ReFS
// shaped and never appear on NTFS) are counted in st.records_skipped. A partial
// record at the tail of the buffer is counted in st.records_partial and the
// records before it are kept; that is a normal buffer boundary, not an error.
// A zero-length or undecodable record is an error: returns false and fills err.
bool usn_decode_buffer(const void* data, size_t bytes, std::vector<UsnRecord>& out,
                       UsnReadStatsLite& st, std::string& err);

// ---------------------------------------------------- checkpoint decision
// What to do with a stored checkpoint against the live journal. Pure and
// unelevated-testable; the volume reader refuses to read when this returns
// anything but apply.
enum class UsnRefresh {
    apply,                       // read from stored.next_usn and usn_apply() the records
    full_rescan_no_checkpoint,   // v3 snapshot, zero checkpoint, or never refreshed
    full_rescan_volume_changed,  // the snapshot was taken on a different volume
    full_rescan_journal_changed, // journal deleted and recreated: history is gone
    full_rescan_journal_wrapped, // stored USN below FirstUsn: records were aged out
};
UsnRefresh usn_checkpoint_verdict(const UsnCheckpoint& stored, uint32_t live_serial,
                                  const UsnJournalInfo& live);

// Counters of a full journal read; the FSCTL totals stack on the decoder's.
struct UsnReadStats : UsnReadStatsLite {
    UsnRefresh verdict = UsnRefresh::apply;
    uint64_t buffers_read = 0;
    uint64_t bytes_read = 0;
};

// ------------------------------------------------------------ volume reads
// Both need an elevated handle on \\.\X:. They never write to the volume.
// volume_path accepts "C:", "C:\", "\\.\C:" (the same inputs the dispatcher
// normalises for the MFT engine).
bool usn_query(const std::wstring& volume_path, UsnJournalInfo& info,
               uint32_t& volume_serial, std::string& err);
// Reads every record from stored.next_usn to the journal's live NextUsn into
// `out` (USN order, tracked reasons only), looping the FSCTL buffer. Refuses
// with the matching UsnRefresh reason when the verdict is not apply.
bool usn_read(const std::wstring& volume_path, const UsnCheckpoint& stored,
              std::vector<UsnRecord>& out, UsnReadStats& st, std::string& err);

// --------------------------------------- FRN -> path resolution (OpenFileById)
// A snapshot does not persist file reference numbers (the Node layout has no
// FRN field and the MFT engine's frn_map is scan-local), so a refresh that
// starts from a loaded snapshot resolves parent FRNs by opening them:
// OpenFileById on the volume + GetFinalPathNameByHandleW. Works unelevated for
// files the user can reach; the volume handle is opened with access 0.
class UsnVolumeResolver {
public:
    explicit UsnVolumeResolver(std::wstring volume_path);
    ~UsnVolumeResolver();
    UsnVolumeResolver(const UsnVolumeResolver&) = delete;
    UsnVolumeResolver& operator=(const UsnVolumeResolver&) = delete;
    // Signature matches UsnFrnResolver below. Returns false when the FRN cannot
    // be opened or resolved (deleted file, FAT volume, no journal).
    bool resolve(uint64_t frn, std::wstring& out_path, std::string& err);

private:
    std::wstring volume_;            // the path as given
    std::wstring device_;            // \\.\C: form, resolved in the constructor
    void* volume_handle_ = nullptr;  // HANDLE, opened lazily with access 0
    uint32_t volume_serial_ = 0;     // cached for FILE_ID_INFO
};

using UsnFrnResolver = std::function<bool(uint64_t frn, std::wstring& out_path, std::string& err)>;

// ------------------------------------------------------------------- apply
using UsnFrnIndex = std::unordered_map<uint64_t, uint32_t>;   // FRN (48-bit) -> node id

struct UsnApplyStats {
    uint64_t records_seen = 0;
    uint64_t deferred = 0;      // tracked records without CLOSE; their CLOSE record
                                // carries the final state in a later read
    uint64_t creates = 0;       // nodes added (files and directories)
    uint64_t creates_dir = 0;
    uint64_t deletes = 0;       // top-level nodes removed (subtrees included)
    uint64_t renames = 0;
    uint64_t data_dirty = 0;    // size changes we could not re-derive: subtree dirty
    uint64_t unmeasured = 0;    // created nodes whose size is still unknown
    uint64_t no_op = 0;         // record about a path the tree deliberately lacks
                                // (excluded subtree, filtered file): already correct
    uint64_t ambiguous = 0;     // could not attribute without guessing
    bool     full_rescan = false; // set with `ambiguous`: even the dirty subtree is unknown
    int64_t  usn_applied = 0;   // highest USN of an applied record
    // Subtree roots a bounded re-measure should refresh (the file itself, or the
    // directory that gained/lost/changed a child). Sorted, deduplicated, and
    // remapped after any arena compaction, so the ids are valid in the tree as
    // usn_apply() returns it.
    std::vector<uint32_t> dirty_nodes;
};

// Applies records (USN order, as usn_read produced them) to an existing,
// aggregated tree: adds created files/directories, removes deleted ones
// (subtrees included), moves renames, and marks dirty everything a journal
// record cannot re-derive (size changes, unresolvable parents, name
// collisions). Rollups, child links and depths are rebuilt before returning.
//
// Node lookup order for a record: (1) `frn_index` - the scan-local map the MFT
// engine builds (dispatch captures it in-process; a snapshot does not have
// one), plus entries learned during this apply; (2) the record's own
// (parent FRN, name) pair; (3) `resolver` - OpenFileById by FRN. When nothing
// resolves, the record is counted ambiguous and full_rescan is set: the caller
// should fall back to a full scan rather than trust a partially updated tree.
// A record about a path the tree deliberately lacks (excluded/filtered) counts
// as no_op - the tree is already right.
//
// The tree is re-aggregated on entry and left aggregated. `frn_index` (if
// given) is copied, never mutated. Never writes to the volume; the only I/O is
// metadata reads for created files, so sizes land correct instead of zero.
bool usn_apply(Tree& t, const std::vector<UsnRecord>& records, UsnApplyStats& st,
               const UsnFrnIndex* frn_index = nullptr,
               const UsnFrnResolver* resolver = nullptr);

// Pure helper behind the resolver path: full path -> node id, matching path
// components case-insensitively against the tree from its root. The root label
// may itself stand for the first component(s) ("\\.\C:", "C:\\Users\\z"), so
// the walk consumes as many leading components as the label covers. False when
// the path is not inside the tree.
bool usn_node_for_path(const Tree& t, const std::wstring& path, uint32_t& out);

// Synthetic-record test suite (see the .cpp for the cases). Unelevated: the
// journal path is exercised through usn_decode_buffer()/usn_checkpoint_verdict()
// on hand-built buffers, and FRN resolution through OpenFileById on real temp
// files. Appends PASS/FAIL lines to `report` and returns true when all pass.
bool usn_selftest(std::string& report);

} // namespace volundex
