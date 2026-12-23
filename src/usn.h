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
//   usn_decode_buffer()       raw journal buffer -> UsnRecords
//   usn_checkpoint_verdict()  stored position vs live journal -> decision
//   usn_query()/usn_read()    the journal of a volume, as administrator
//   UsnDisk                   what is on the disk now, by path or by file id
//   usn_apply()               UsnRecords + UsnDisk -> the tree up to date
//
// The first two are pure functions in usn_decode.cpp, shared by every platform.
// Nothing here ever writes to the volume.
#pragma once
#include "common.h"
#include "snapshot.h"   // UsnCheckpoint (persisted by snapshot v4)

#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// ------------------------------------------------------------ reason bits
// The USN_REASON_* values of winioctl.h, which usn.cpp checks against the
// header. Each is one bit. They add up while a file is open; the last record of
// that time has kUsnClose as well.
constexpr uint32_t kUsnDataOverwrite  = 0x00000001u;
constexpr uint32_t kUsnDataExtend     = 0x00000002u;
constexpr uint32_t kUsnDataTruncation = 0x00000004u;
constexpr uint32_t kUsnFileCreate     = 0x00000100u;
constexpr uint32_t kUsnFileDelete     = 0x00000200u;
constexpr uint32_t kUsnRenameOld      = 0x00001000u;
constexpr uint32_t kUsnRenameNew      = 0x00002000u;
constexpr uint32_t kUsnBasicInfo      = 0x00008000u;   // dates and attributes
constexpr uint32_t kUsnHardLink       = 0x00010000u;   // a name was added or removed
constexpr uint32_t kUsnCompression    = 0x00020000u;
constexpr uint32_t kUsnEncryption     = 0x00040000u;
constexpr uint32_t kUsnReparsePoint   = 0x00100000u;
constexpr uint32_t kUsnClose          = 0x80000000u;

// -------------------------------------------------------------- one record
struct UsnRecord {
    uint64_t file_id = 0;     // with the sequence number, as OpenFileById wants it
    uint64_t parent_id = 0;   // the folder the name is in, the same way
    int64_t  usn = 0;         // position of this record (strictly increasing per journal)
    uint64_t timestamp = 0;   // 100 ns units, as in the raw record
    uint32_t reason = 0;      // the bits above
    uint32_t attributes = 0;  // FILE_ATTRIBUTE_*
    std::wstring name;        // without the folder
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
// Decodes one buffer as returned by FSCTL_READ_USN_JOURNAL: the 8-byte NextUsn
// header followed by USN_RECORD_V2 records back to back. Records that change
// nothing a scan shows, and records of another version, are counted in
// st.records_skipped. A partial record at the end of the buffer is counted in
// st.records_partial and the records before it are kept; that is a normal buffer
// boundary, not an error. A record that cannot be true is an error: returns false
// and fills err.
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
// volume_path accepts "C:", "C:\" and "\\.\C:".
// The state of the journal; needs no administrator rights.
bool usn_query(const std::wstring& volume_path, UsnJournalInfo& info,
               uint32_t& volume_serial, std::string& err);
// Every record from stored.next_usn to the end of the journal, oldest first.
// Needs administrator rights. Refuses, with the reason in st.verdict, when the
// stored position does not belong to this journal.
bool usn_read(const std::wstring& volume_path, const UsnCheckpoint& stored,
              std::vector<UsnRecord>& out, UsnReadStats& st, std::string& err);

// --------------------------------------------------------- the disk as it is
// What the journal cannot say is read from the disk: where a file is now, and
// how big it is. Only names and attributes are read, never contents. Works for
// everything the user can reach; an administrator reaches the whole volume.
enum class UsnFound { yes, no, unreadable };

struct UsnDiskItem {
    std::wstring name;         // spelled as on the disk
    uint64_t file_id = 0;      // 0 when only the folder entry could be read
    uint64_t size = 0;
    uint64_t alloc = 0;        // 0 for a small file that lives inside its MFT record
    int64_t  mtime = 0, ctime = 0;
    uint32_t attributes = 0;
    uint32_t links = 1;        // names of the file on this volume
    bool dir() const { return (attributes & 0x10u) != 0; }       // FILE_ATTRIBUTE_DIRECTORY
};

class UsnDisk {
public:
    explicit UsnDisk(const std::wstring& any_path_on_the_volume);
    ~UsnDisk();
    UsnDisk(const UsnDisk&) = delete;
    UsnDisk& operator=(const UsnDisk&) = delete;
    // The path of a file id ("C:\a\b"); `no` when the file does not exist any more.
    UsnFound path_of(uint64_t file_id, std::wstring& path) const;
    UsnFound look(const std::wstring& path, UsnDiskItem& out) const;
    // Every name of a file that has more than one.
    bool names_of(const std::wstring& path, std::vector<std::wstring>& out) const;

private:
    void*    volume_ = nullptr;   // HANDLE of the volume's top folder, for lookups by id
    std::wstring drive_;          // "C:"
    uint64_t cluster_ = 4096;
};

// ------------------------------------------------------------------- apply
struct UsnApplyStats {
    uint64_t records_seen = 0;
    uint64_t created = 0;       // files and folders added (a folder counts once)
    uint64_t deleted = 0;       // files and folders removed (a folder counts once)
    uint64_t measured = 0;      // known files whose size and dates were read again
    uint64_t outside = 0;       // changes in folders this tree does not have
    uint64_t unreadable = 0;    // items Windows would not show: they keep the old numbers
};

// Brings a tree up to date with the changes in `records`.
//
// The records only say WHERE something changed; what is there now is read from
// the disk. That makes the order of the records irrelevant (a file can be
// created, renamed and moved with its folder between two refreshes), makes a
// repeated record harmless, and gives sizes, which the journal does not have.
//   - a changed name that is on the disk is added or measured again,
//   - a changed name that is not on the disk any more is removed,
//   - a folder that is new, or came from another place, is read completely,
//   - the bytes of a file with several names go to the name a scan would choose.
// The totals are added up again before it returns. Returns false, with the tree
// untouched, when the tree is empty. Never writes to the volume.
bool usn_apply(Tree& t, const std::vector<UsnRecord>& records, const UsnDisk& disk,
               UsnApplyStats& st);

// Lets an administrator's process read the attributes in folders that only
// Windows itself may open ("System Volume Information"). False without the right.
bool usn_enable_backup_right();

// PASS/FAIL lines for the decoder, the position check and usn_apply().
bool usn_selftest(std::string& report);

} // namespace volundex
