// Volundex - USN change journal: the parts that need no Windows.
// SPDX-License-Identifier: Apache-2.0
//
// Decoding a journal buffer and judging a stored position are pure functions,
// so every platform compiles, tests and fuzzes the same code.
#include "usn.h"

#include <cstring>

namespace volundex {
namespace {

template <class T> T rd(const unsigned char* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

constexpr size_t kV2Header = 60;   // USN_RECORD_V2 fields before the name

// Changes that can alter what a scan shows: names, sizes, dates, attributes.
// Access rights, extended attributes and object ids do not.
constexpr uint32_t kTracked = kUsnDataOverwrite | kUsnDataExtend | kUsnDataTruncation | kUsnFileCreate |
                              kUsnFileDelete | kUsnRenameOld | kUsnRenameNew | kUsnBasicInfo |
                              kUsnHardLink | kUsnCompression | kUsnEncryption | kUsnReparsePoint;

std::string at(size_t off) { return "USN record at offset " + std::to_string(off); }

} // namespace

bool usn_decode_buffer(const void* data, size_t bytes, std::vector<UsnRecord>& out,
                       UsnReadStatsLite& st, std::string& err) {
    out.clear();
    st = UsnReadStatsLite{};
    err.clear();
    if (!data || bytes < 8) {
        err = "USN buffer too small for the 8-byte NextUsn header";
        return false;
    }
    const unsigned char* p = static_cast<const unsigned char*>(data);
    st.next_usn = rd<int64_t>(p);   // the position after this batch
    size_t off = 8;
    while (off + 4 <= bytes) {
        const uint32_t len = rd<uint32_t>(p + off);
        if (len == 0) {
            err = at(off) + " declares zero length";
            return false;
        }
        if (len < 8) {   // shorter than the fields every version starts with
            err = at(off) + " declares only " + std::to_string(len) + " bytes";
            return false;
        }
        if (len > bytes - off) {
            // A buffer boundary can split the last record; everything before
            // it is complete and the next read restarts at the same position.
            ++st.records_partial;
            break;
        }
        const uint16_t major = rd<uint16_t>(p + off + 4);
        ++st.records_decoded;
        if (major == 2 && len >= kV2Header) {
            const uint16_t nlen = rd<uint16_t>(p + off + 56);
            const uint16_t noff = rd<uint16_t>(p + off + 58);
            if (noff < kV2Header || (size_t)noff + nlen > len || (nlen & 1u) != 0) {
                err = at(off) + " has an out-of-range name";
                return false;
            }
            const uint32_t reason = rd<uint32_t>(p + off + 40);
            if ((reason & kTracked) != 0) {
                UsnRecord r;
                r.file_id = rd<uint64_t>(p + off + 8);
                r.parent_id = rd<uint64_t>(p + off + 16);
                r.usn = rd<int64_t>(p + off + 24);
                r.timestamp = rd<uint64_t>(p + off + 32);
                r.reason = reason;
                r.attributes = rd<uint32_t>(p + off + 52);
                r.name.reserve(nlen / 2);
                for (size_t i = 0; i < nlen; i += 2)
                    r.name.push_back((wchar_t)rd<uint16_t>(p + off + noff + i));
                while (!r.name.empty() && r.name.back() == L'\0') r.name.pop_back();
                out.push_back(std::move(r));
                ++st.records_kept;
            } else {
                ++st.records_skipped;
            }
        } else {
            // The reader asks Windows for version 2 only; skip anything else
            // rather than fail a mixed journal.
            ++st.records_skipped;
        }
        // The next record starts at the next 8-byte boundary: RecordLength
        // itself need not be a multiple of 8.
        off += ((size_t)len + 7) & ~(size_t)7;
    }
    return true;
}

UsnRefresh usn_checkpoint_verdict(const UsnCheckpoint& stored, uint32_t live_serial,
                                  const UsnJournalInfo& live) {
    if (!stored.has() || live.journal_id == 0) return UsnRefresh::full_rescan_no_checkpoint;
    if (stored.volume_serial != 0 && live_serial != 0 && stored.volume_serial != live_serial)
        return UsnRefresh::full_rescan_volume_changed;
    if (stored.journal_id != live.journal_id) return UsnRefresh::full_rescan_journal_changed;
    if (stored.next_usn < live.first_usn) return UsnRefresh::full_rescan_journal_wrapped;
    if (stored.next_usn > live.next_usn) return UsnRefresh::full_rescan_journal_changed;
    return UsnRefresh::apply;
}

} // namespace volundex
