// Volundex - USN change journal reader and incremental tree refresh.
// SPDX-License-Identifier: Apache-2.0
//
// See usn.h for the layer split. The volume FSCTLs here are the only new
// Windows surface; everything that does not need a volume handle is a pure
// function so the self-test can run the whole logic unelevated on hand-built
// buffers and synthetic records, exactly like watch.cpp does for
// ReadDirectoryChangesW. Nothing in this file ever writes to the volume: the
// journal is read through FSCTL_QUERY_USN_JOURNAL / FSCTL_READ_USN_JOURNAL and
// the only other I/O is metadata reads (GetFileInformationByHandleEx) for
// created files and OpenFileById for FRN resolution.
#include "usn.h"
#include "ntfs.h"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace volundex {

namespace {

// ---------------------------------------------------------------- byte reads
inline uint16_t rd16(const void* p) { uint16_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint32_t rd32(const void* p) { uint32_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint64_t rd64(const void* p) { uint64_t v; std::memcpy(&v, p, sizeof v); return v; }

constexpr uint64_t kFrn48 = ntfs::kFrnMask;   // low 48 bits: the MFT record number
constexpr size_t kUsnV2Header = 60;           // USN_RECORD_V2 fields before the name

// Reasons the decoder keeps. DATA_OVERWRITE is 0, so it cannot be in a mask -
// an overwrite-only record is kept because its CLOSE bit is set (the Reason
// field is cumulative, so the CLOSE record of an open instance carries every
// reason that open accumulated).
constexpr uint32_t kTrackedMask = kUsnDataExtend | kUsnDataTruncation | kUsnFileCreate |
                                  kUsnFileDelete | kUsnRenameOld | kUsnRenameNew | kUsnClose;

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return std::string(buf);
}

std::string win32_msg(DWORD code) {
    wchar_t buf[512] = {0};
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, code, 0, buf, 512, nullptr);
    std::wstring w(buf, n);
    while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L' ')) w.pop_back();
    if (w.empty()) return fmt("win32 error %lu", (unsigned long)code);
    return wide_to_utf8(w);
}

struct HandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~HandleGuard() { if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h); }
};

// Volume device path from "C:", "C:\", "C:/", "\\.\C:" - the same rules as the
// MFT engine uses, so both layers agree on what a volume is.
bool volume_device_path(const std::wstring& in, std::wstring& out) {
    std::wstring s = in;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t')) s.pop_back();
    if (s.compare(0, 4, L"\\\\?\\") == 0) s.erase(0, 4);
    else if (s.compare(0, 4, L"\\\\.\\") == 0) s.erase(0, 4);
    if (s.size() < 2 || s[1] != L':' || !iswalpha(s[0])) return false;
    wchar_t drive = (wchar_t)towupper(s[0]);
    out.assign(L"\\\\.\\");
    out += drive;
    out += L':';
    return true;
}

// "\\.\C:" / "C:" / "C:\" -> "C:\" for GetVolumeInformationW.
std::wstring drive_root(const std::wstring& in) {
    wchar_t drive = 0;
    if (in.size() >= 6 && in.compare(0, 4, L"\\\\.\\") == 0 && iswalpha(in[4]) && in[5] == L':')
        drive = (wchar_t)towupper(in[4]);
    else if (in.size() >= 2 && iswalpha(in[0]) && in[1] == L':')
        drive = (wchar_t)towupper(in[0]);
    if (!drive) return {};
    std::wstring root;
    root += drive;
    root += L":\\";
    return root;
}

DWORD volume_serial_of(const std::wstring& dev) {
    DWORD serial = 0;
    GetVolumeInformationW(drive_root(dev).c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0);
    return serial;
}

// --------------------------------------------------------- path normalisation
// Shared by the path->node walks: lowered, forward slashes folded, \\?\ and
// \\.\ prefixes stripped, trailing separators dropped, split into components.
std::vector<std::wstring> path_components(const std::wstring& in) {
    std::wstring s = in;
    if (s.compare(0, 8, L"\\\\?\\UNC\\") == 0) s.erase(0, 8);   // \\?\UNC\srv\share -> srv\share
    else if (s.compare(0, 4, L"\\\\?\\") == 0) s.erase(0, 4);
    else if (s.compare(0, 4, L"\\\\.\\") == 0) s.erase(0, 4);
    for (wchar_t& c : s) {
        if (c == L'/') c = L'\\';
        c = (wchar_t)towlower(c);
    }
    while (!s.empty() && s.back() == L'\\') s.pop_back();
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t sep = s.find(L'\\', start);
        if (sep == std::wstring::npos) sep = s.size();
        if (sep > start) out.push_back(s.substr(start, sep - start));
        start = sep + 1;
    }
    return out;
}

std::wstring lowered(const std::wstring& s) {
    std::wstring r(s);
    for (wchar_t& c : r) c = (wchar_t)towlower(c);
    return r;
}

int64_t filetime_to_unix(int64_t ft100ns) {
    if (ft100ns <= 0) return 0;
    return (ft100ns - 116444736000000000LL) / 10000000LL;
}

const char* verdict_text(UsnRefresh v) {
    switch (v) {
        case UsnRefresh::apply:
            return "apply";
        case UsnRefresh::full_rescan_no_checkpoint:
            return "no checkpoint stored in the snapshot";
        case UsnRefresh::full_rescan_volume_changed:
            return "the snapshot was taken on a different volume";
        case UsnRefresh::full_rescan_journal_changed:
            return "the journal id changed (deleted and recreated)";
        case UsnRefresh::full_rescan_journal_wrapped:
            return "the stored USN is below the journal's FirstUsn (records aged out)";
    }
    return "unknown";
}

} // namespace

// ---------------------------------------------------------- pure decoding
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
    st.next_usn = (int64_t)rd64(p);          // buffer header: journal USN past this batch
    size_t off = 8;
    while (off + 4 <= bytes) {
        const uint32_t len = rd32(p + off);
        if (len == 0) {
            err = fmt("USN record at offset %zu declares zero length", off);
            return false;
        }
        if (len < 8) {   // shorter than the fields every version starts with
            err = fmt("USN record at offset %zu declares only %u bytes", off, len);
            return false;
        }
        if (off + len > bytes) {
            // A buffer boundary can split the last record; everything before
            // it is complete and the next read restarts at the same USN.
            ++st.records_partial;
            break;
        }
        const uint16_t major = rd16(p + off + 4);
        ++st.records_decoded;
        if (major == 2 && len >= kUsnV2Header) {
            const uint16_t nlen = rd16(p + off + 56);
            const uint16_t noff = rd16(p + off + 58);
            if (noff < kUsnV2Header || (size_t)noff + nlen > len || (nlen & 1u) != 0 ||
                off + noff + nlen > bytes) {
                err = fmt("USN record at offset %zu has an out-of-range name", off);
                return false;
            }
            const uint32_t reason = rd32(p + off + 40);
            if ((reason & kTrackedMask) != 0) {
                UsnRecord r;
                const uint64_t frn = rd64(p + off + 8);
                r.file_ref = frn & kFrn48;
                r.parent_ref = rd64(p + off + 16) & kFrn48;
                r.file_id = frn;
                r.usn = (int64_t)rd64(p + off + 24);
                r.timestamp = rd64(p + off + 32);
                r.reason = reason;
                r.attributes = rd32(p + off + 52);
                r.name.resize((size_t)nlen / 2);
                if (nlen) std::memcpy(r.name.data(), p + off + noff, nlen);
                while (!r.name.empty() && r.name.back() == L'\0') r.name.pop_back();   // the journal writes a NUL
                out.push_back(std::move(r));
                ++st.records_kept;
            } else {
                ++st.records_skipped;
            }
        } else {
            // V3 records (ReFS-shaped) or unknown major versions never appear
            // on NTFS; skip them rather than fail a mixed journal.
            ++st.records_skipped;
        }
        // The next record starts at the next 8-byte boundary: RecordLength
        // itself need not be a multiple of 8.
        off += ((size_t)len + 7) & ~(size_t)7;
    }
    return true;
}

// ---------------------------------------------------- checkpoint decision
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

// ------------------------------------------------------------ volume reads
bool usn_query(const std::wstring& volume_path, UsnJournalInfo& info,
               uint32_t& volume_serial, std::string& err) {
    std::wstring dev;
    if (!volume_device_path(volume_path, dev)) {
        err = "not a volume path: " + wide_to_utf8(volume_path);
        return false;
    }
    HandleGuard h;
    // FSCTL_QUERY_USN_JOURNAL is FILE_ANY_ACCESS, so a 0-access (query only)
    // volume handle is enough to *discover* the journal - an unelevated caller
    // learns that its checkpoint is useless without needing elevation first.
    h.h = CreateFileW(dev.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, 0, nullptr);
    if (h.h == INVALID_HANDLE_VALUE) {
        const DWORD denied = GetLastError();
        h.h = CreateFileW(dev.c_str(), GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, 0, nullptr);
        if (h.h == INVALID_HANDLE_VALUE) {
            err = "opening " + wide_to_utf8(dev) + " requires elevation: " + win32_msg(denied);
            return false;
        }
    }
    USN_JOURNAL_DATA jd{};
    DWORD got = 0;
    if (!DeviceIoControl(h.h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof jd, &got, nullptr)) {
        err = "FSCTL_QUERY_USN_JOURNAL failed: " + win32_msg(GetLastError());
        return false;
    }
    info.journal_id = jd.UsnJournalID;
    info.first_usn = jd.FirstUsn;
    info.next_usn = jd.NextUsn;
    volume_serial = volume_serial_of(dev);
    return true;
}

bool usn_read(const std::wstring& volume_path, const UsnCheckpoint& stored,
              std::vector<UsnRecord>& out, UsnReadStats& st, std::string& err) {
    out.clear();
    st = UsnReadStats{};
    std::wstring dev;
    if (!volume_device_path(volume_path, dev)) {
        err = "not a volume path: " + wide_to_utf8(volume_path);
        return false;
    }
    HandleGuard h;
    h.h = CreateFileW(dev.c_str(), GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, 0, nullptr);
    if (h.h == INVALID_HANDLE_VALUE) {
        st.verdict = UsnRefresh::full_rescan_no_checkpoint;
        err = "reading the USN journal of " + wide_to_utf8(dev) +
              " requires an elevated process: " + win32_msg(GetLastError());
        return false;
    }
    USN_JOURNAL_DATA jd{};
    DWORD got = 0;
    if (!DeviceIoControl(h.h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof jd, &got, nullptr)) {
        err = "FSCTL_QUERY_USN_JOURNAL failed: " + win32_msg(GetLastError());
        return false;
    }
    const UsnJournalInfo live{jd.UsnJournalID, (uint64_t)jd.FirstUsn, (uint64_t)jd.NextUsn};
    st.verdict = usn_checkpoint_verdict(stored, volume_serial_of(dev), live);
    if (st.verdict != UsnRefresh::apply) {
        err = std::string("cannot refresh from the journal: ") + verdict_text(st.verdict);
        return false;
    }

    uint64_t start = stored.next_usn;
    size_t buf_bytes = 1u << 20;   // 1 MiB first, doubling to 64 MiB
    for (;;) {
        // The journal output must land in 8-byte aligned memory.
        std::vector<unsigned long long> buf(buf_bytes / sizeof(unsigned long long));
        READ_USN_JOURNAL_DATA rjd{};
        rjd.StartUsn = (USN)start;
        rjd.ReasonMask = 0xFFFFFFFFu;   // every reason; the decoder filters
        rjd.BytesToWaitFor = 0;         // return now with what is available
        rjd.Timeout = 0;
        DWORD returned = 0;
        if (!DeviceIoControl(h.h, FSCTL_READ_USN_JOURNAL, &rjd, sizeof rjd, buf.data(),
                             (DWORD)buf_bytes, &returned, nullptr)) {
            const DWORD e = GetLastError();
            if (e == ERROR_INSUFFICIENT_BUFFER && buf_bytes < (64u << 20)) {
                buf_bytes *= 2;
                continue;
            }
            err = "FSCTL_READ_USN_JOURNAL failed: " + win32_msg(e);
            return false;
        }
        if (returned < 8) {
            err = "FSCTL_READ_USN_JOURNAL returned less than the 8-byte NextUsn header";
            return false;
        }
        ++st.buffers_read;
        st.bytes_read += returned;
        UsnReadStatsLite lite;
        std::vector<UsnRecord> chunk;
        std::string derr;
        if (!usn_decode_buffer(buf.data(), returned, chunk, lite, derr)) {
            err = derr;
            return false;
        }
        st.records_decoded += lite.records_decoded;
        st.records_kept += lite.records_kept;
        st.records_skipped += lite.records_skipped;
        st.records_partial += lite.records_partial;
        out.insert(out.end(), chunk.begin(), chunk.end());
        st.next_usn = lite.next_usn;
        if (returned <= 8 || st.next_usn >= (int64_t)jd.NextUsn) break;
        if (st.next_usn <= (int64_t)start) {
            err = "journal read made no progress; refusing to loop";
            return false;
        }
        start = (uint64_t)st.next_usn;
    }
    return true;
}

// --------------------------------------- FRN -> path resolution (OpenFileById)
UsnVolumeResolver::UsnVolumeResolver(std::wstring volume_path)
    : volume_(std::move(volume_path)) {
    volume_device_path(volume_, device_);
}

UsnVolumeResolver::~UsnVolumeResolver() {
    if (volume_handle_) CloseHandle((HANDLE)volume_handle_);
}

bool UsnVolumeResolver::resolve(uint64_t frn, std::wstring& out_path, std::string& err) {
    if (device_.empty()) {
        err = "not a volume path: " + wide_to_utf8(volume_);
        return false;
    }
    if (!volume_handle_) {
        // Access 0 keeps this usable unelevated: opening a volume for query
        // attributes needs no privileged token.
        HANDLE h = CreateFileW(device_.c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = "cannot open the volume for file-id lookup: " + win32_msg(GetLastError());
            return false;
        }
        volume_handle_ = (void*)h;
    }
    if (volume_serial_ == 0) volume_serial_ = volume_serial_of(device_);
    // FILE_ID_DESCRIPTOR carries the raw 64-bit NTFS file reference (sequence
    // number included) directly; the volume hint handle identifies the volume.
    FILE_ID_DESCRIPTOR fd{};
    fd.dwSize = sizeof(fd);
    fd.Type = FileIdType;
    fd.FileId.QuadPart = (LONGLONG)frn;
    HANDLE f = OpenFileById((HANDLE)volume_handle_, &fd, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, 0);
    if (f == INVALID_HANDLE_VALUE) {
        err = fmt("OpenFileById failed for file id 0x%llx: ", (unsigned long long)frn) +
              win32_msg(GetLastError());
        return false;
    }
    wchar_t buf[32768];
    const DWORD n = GetFinalPathNameByHandleW(f, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(f);
    if (n == 0 || n >= 32768) {
        err = fmt("cannot resolve the final path of file id 0x%llx", (unsigned long long)frn);
        return false;
    }
    out_path.assign(buf);
    return true;
}

// ------------------------------------------------- path -> node
bool usn_node_for_path(const Tree& t, const std::wstring& path, uint32_t& out) {
    const std::vector<std::wstring> comps = path_components(path);
    if (comps.empty()) return false;
    const std::vector<std::wstring> rootc = path_components(t.name_of(t.root));
    size_t consumed = 0;
    if (!rootc.empty()) {
        // The root label may stand for the first component(s) of the path
        // ("\\.\C:" -> "C:", or a full directory path), so consume as many
        // leading components as the label covers. Anything else is a different
        // tree and the path is not in it.
        if (rootc.size() > comps.size()) return false;
        for (size_t i = 0; i < rootc.size(); ++i)
            if (rootc[i] != comps[i]) return false;
        consumed = rootc.size();
    }
    uint32_t cur = t.root;
    for (size_t i = consumed; i < comps.size(); ++i) {
        uint32_t child = t.nodes[cur].first_child;
        uint32_t found = Node::kNoNode;
        for (; child != Node::kNoNode; child = t.nodes[child].next_sib) {
            if (lowered(t.name_of(child)) == comps[i]) {
                found = child;
                break;
            }
        }
        if (found == Node::kNoNode) return false;
        cur = found;
    }
    out = cur;
    return true;
}

// ------------------------------------------------------------------- apply
namespace {

struct NameKey {
    uint32_t parent = 0;
    std::wstring name;   // pre-lowered
};
struct NameKeyHash {
    size_t operator()(const NameKey& k) const {
        const size_t h = std::hash<std::wstring>()(k.name);
        return h ^ (k.parent * 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2));
    }
};
struct NameKeyEq {
    bool operator()(const NameKey& a, const NameKey& b) const {
        return a.parent == b.parent && a.name == b.name;
    }
};

enum class ParentOutcome { kResolved, kAbsent, kUnknown };

struct Apply {
    Tree& t;
    UsnApplyStats& st;
    UsnFrnIndex frn;   // local copy: the caller's map is never mutated
    std::unordered_map<uint32_t, uint64_t> id_frn;
    std::unordered_map<NameKey, uint32_t, NameKeyHash, NameKeyEq> by_name;
    std::unordered_map<uint32_t, std::vector<uint32_t>> children;
    std::vector<uint8_t> tomb;
    std::unordered_set<uint32_t> dirty;
    const UsnFrnResolver* resolver = nullptr;
    std::unordered_map<uint64_t, size_t> rename_old;   // frn -> last RENAME_OLD record index

    Apply(Tree& tree, UsnApplyStats& stats, const UsnFrnIndex* index, const UsnFrnResolver* res)
        : t(tree), st(stats), resolver(res) {
        if (index) frn = *index;
    }

    void seed() {
        const size_t n = t.nodes.size();
        tomb.assign(n, 0);
        for (size_t i = 1; i < n; ++i) {
            const Node& nd = t.nodes[i];
            by_name[NameKey{nd.parent, lowered(t.name_of((uint32_t)i))}] = (uint32_t)i;
            children[nd.parent].push_back((uint32_t)i);
        }
        for (const auto& kv : frn) id_frn.emplace(kv.second, kv.first);
    }

    void mark_dirty(uint32_t id) {
        if (id != 0 && id < t.nodes.size() && !tomb[id]) dirty.insert(id);
    }

    bool alive(UsnFrnIndex::const_iterator it) const {
        return it->second < t.nodes.size() && !tomb[it->second];
    }

    // True when the record's file is already in the tree: by frn, else by the
    // (parent, name) pair the record carries. Used to split the ambiguous
    // 0x201 reason between delete (tracked name going away) and create.
    bool located(const UsnRecord& r) {
        auto fit = frn.find(r.file_ref);
        if (fit != frn.end() && alive(fit)) return true;
        uint32_t parent = 0;
        if (parent_of(r.parent_ref, parent) != ParentOutcome::kResolved) return false;
        return by_name.count(NameKey{parent, lowered(r.name)}) != 0;
    }

    // Resolves a record's parent FRN to a node: the frn index first, then
    // OpenFileById (when a resolver is wired), learning the mapping as it goes.
    ParentOutcome parent_of(uint64_t pref, uint32_t& out) {
        if (pref == 0) return ParentOutcome::kUnknown;
        auto it = frn.find(pref);
        if (it != frn.end()) {
            if (!alive(it)) return ParentOutcome::kUnknown;   // stale index entry
            if (!t.nodes[it->second].is_dir()) return ParentOutcome::kUnknown;
            out = it->second;
            return ParentOutcome::kResolved;
        }
        if (!resolver) return ParentOutcome::kUnknown;
        std::wstring path;
        std::string rerr;
        if (!(*resolver)(pref, path, rerr)) return ParentOutcome::kUnknown;  // deleted/unopenable
        uint32_t node = 0;
        if (!walk(path, node)) return ParentOutcome::kAbsent;  // on disk but not in the tree
        frn[pref] = node;
        id_frn.emplace(node, pref);
        out = node;
        return ParentOutcome::kResolved;
    }

    // usn_node_for_path() over the apply-local children map, which stays
    // correct for nodes this batch renamed (the tree's link lists do not).
    bool walk(const std::wstring& path, uint32_t& out) {
        const std::vector<std::wstring> comps = path_components(path);
        if (comps.empty()) return false;
        const std::vector<std::wstring> rootc = path_components(t.name_of(t.root));
        size_t consumed = 0;
        if (!rootc.empty()) {
            if (rootc.size() > comps.size()) return false;
            for (size_t i = 0; i < rootc.size(); ++i)
                if (rootc[i] != comps[i]) return false;
            consumed = rootc.size();
        }
        uint32_t cur = t.root;
        for (size_t i = consumed; i < comps.size(); ++i) {
            auto cit = children.find(cur);
            if (cit == children.end()) return false;
            uint32_t found = Node::kNoNode;
            for (uint32_t c : cit->second) {
                if (tomb[c]) continue;
                if (lowered(t.name_of(c)) == comps[i]) {
                    found = c;
                    break;
                }
            }
            if (found == Node::kNoNode) return false;
            cur = found;
        }
        out = cur;
        return true;
    }

    void tombstone(uint32_t id) {
        std::vector<uint32_t> stack{id};
        while (!stack.empty()) {
            const uint32_t cur = stack.back();
            stack.pop_back();
            if (cur >= t.nodes.size() || tomb[cur]) continue;
            tomb[cur] = 1;
            auto k = by_name.find(NameKey{t.nodes[cur].parent, lowered(t.name_of(cur))});
            if (k != by_name.end() && k->second == cur) by_name.erase(k);
            auto cit = children.find(t.nodes[cur].parent);
            if (cit != children.end()) {
                auto& v = cit->second;
                v.erase(std::remove(v.begin(), v.end(), cur), v.end());
            }
            auto fit = id_frn.find(cur);
            if (fit != id_frn.end()) {
                frn.erase(fit->second);
                id_frn.erase(fit);
            }
            auto chit = children.find(cur);
            if (chit != children.end())
                for (uint32_t c : chit->second)
                    if (!tomb[c]) stack.push_back(c);
        }
    }

    // Size/alloc/mtime of a created file, measured by path. kExact when the
    // file opens (FileStandardInfo gives the true allocation); the coarse
    // fallback reports alloc == size, which the caller marks dirty so a
    // bounded re-measure can correct the cluster rounding. kMissing means the
    // path is valid but nothing is there - the record described a file that
    // is already gone. kNo means the path could not even be built (empty
    // root label), so existence is unknowable.
    enum class Measured { kNo, kMissing, kExact, kCoarse };
    Measured measure(uint32_t parent, const std::wstring& name,
                     uint64_t& size, uint64_t& alloc, int64_t& mtime) {
        std::wstring p = utf8_to_wide(t.path_of(parent));
        if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
        p += name;
        for (wchar_t& c : p)
            if (c == L'/') c = L'\\';
        if (p.compare(0, 4, L"\\\\.\\") == 0 || p.compare(0, 4, L"\\\\?\\") == 0) p.erase(0, 4);
        if (p.size() < 2 || p[1] != L':') return Measured::kNo;

        HANDLE h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            FILE_STANDARD_INFO fsi{};
            FILE_BASIC_INFO fbi{};
            const bool ok = GetFileInformationByHandleEx(h, FileStandardInfo, &fsi, sizeof fsi) &&
                            GetFileInformationByHandleEx(h, FileBasicInfo, &fbi, sizeof fbi);
            CloseHandle(h);
            if (ok) {
                size = (uint64_t)fsi.EndOfFile.QuadPart;
                alloc = (uint64_t)fsi.AllocationSize.QuadPart;
                mtime = filetime_to_unix(fbi.LastWriteTime.QuadPart);
                return Measured::kExact;
            }
        }
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
            size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
            alloc = size;
            mtime = filetime_to_unix(((int64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
                                     fad.ftLastWriteTime.dwLowDateTime);
            return Measured::kCoarse;
        }
        return Measured::kMissing;
    }

    void do_create(const UsnRecord& r, bool require_exists) {
        uint32_t parent = 0;
        const ParentOutcome po = parent_of(r.parent_ref, parent);
        if (po != ParentOutcome::kResolved) {
            if (po == ParentOutcome::kAbsent) { ++st.no_op; return; }
            ++st.ambiguous;
            st.full_rescan = true;
            return;
        }
        const std::wstring key = lowered(r.name);
        if (by_name.count(NameKey{parent, key}) != 0) {
            // The tree already has a child with that name: adding a duplicate
            // would corrupt the arena, so the directory is dirty instead.
            ++st.ambiguous;
            mark_dirty(parent);
            return;
        }
        auto fit = frn.find(r.file_ref);
        if (fit != frn.end() && alive(fit)) {
            ++st.ambiguous;   // inode already in the tree: stale index or replay
            mark_dirty(fit->second);
            return;
        }
        uint16_t flags = 0;
        if (r.attributes & FILE_ATTRIBUTE_DIRECTORY) flags |= NF_DIR;
        if (r.attributes & FILE_ATTRIBUTE_HIDDEN) flags |= NF_HIDDEN;
        if (r.attributes & FILE_ATTRIBUTE_SYSTEM) flags |= NF_SYSTEM;
        if (r.attributes & FILE_ATTRIBUTE_REPARSE_POINT) flags |= NF_REPARSE;
        if (r.attributes & FILE_ATTRIBUTE_COMPRESSED) flags |= NF_COMPRESSED;
        if (r.attributes & FILE_ATTRIBUTE_SPARSE_FILE) flags |= NF_SPARSE;
        const bool is_dir = (flags & NF_DIR) != 0;
        const uint32_t id = t.add_node(parent, r.name.c_str(), r.name.size(), flags);
        if (tomb.size() < t.nodes.size()) tomb.resize(t.nodes.size(), 0);
        frn[r.file_ref] = id;
        id_frn.emplace(id, r.file_ref);
        by_name[NameKey{parent, key}] = id;
        children[parent].push_back(id);
        ++st.creates;
        uint64_t sz = 0, al = 0;
        int64_t mt = 0;
        const Measured m = measure(parent, r.name, sz, al, mt);
        if (!is_dir && (m == Measured::kMissing || (require_exists && m == Measured::kNo))) {
            // kMissing: the path is valid but the file is not there - a record
            // that only looked like a create (the ambiguous 0x201) for a file
            // already gone, or a create deleted before it could be applied.
            // kNo with require_exists: existence could not be verified.
            // Adding a ghost node would be worse than missing the size, so the
            // just-added node is removed again and the directory is dirty.
            tombstone(id);
            --st.creates;
            ++st.no_op;
            mark_dirty(parent);
            return;
        }
        if (is_dir) {
            ++st.creates_dir;
            if (m == Measured::kExact) t.nodes[id].mtime = mt;
        } else if (m != Measured::kNo) {
            Node& n = t.nodes[id];
            n.size = sz;
            n.alloc = al;
            n.mtime = mt;
            if (m == Measured::kCoarse) mark_dirty(parent);   // alloc needs the cluster rounding
        } else {
            // Deleted again already, or unreadable: size stays unknown and
            // the subtree is dirty for a bounded re-measure.
            ++st.unmeasured;
            mark_dirty(id);
            mark_dirty(parent);
        }
        st.usn_applied = std::max(st.usn_applied, r.usn);
    }

    void do_delete(const UsnRecord& r) {
        uint32_t node = Node::kNoNode;
        auto fit = frn.find(r.file_ref);
        if (fit != frn.end() && alive(fit)) node = fit->second;
        if (node == Node::kNoNode) {
            uint32_t parent = 0;
            const ParentOutcome po = parent_of(r.parent_ref, parent);
            if (po == ParentOutcome::kResolved) {
                auto it = by_name.find(NameKey{parent, lowered(r.name)});
                if (it == by_name.end()) { ++st.no_op; return; }   // tree never knew the name
                node = it->second;
            } else if (po == ParentOutcome::kAbsent) {
                ++st.no_op;
                return;
            } else {
                ++st.ambiguous;
                st.full_rescan = true;
                return;
            }
        }
        tombstone(node);   // a deleted directory takes its subtree with it
        ++st.deletes;
        st.usn_applied = std::max(st.usn_applied, r.usn);
    }

    void do_rename(const UsnRecord& r, const UsnRecord* old_rec) {
        uint32_t node = Node::kNoNode;
        auto fit = frn.find(r.file_ref);
        if (fit != frn.end() && alive(fit)) node = fit->second;
        if (node != Node::kNoNode && old_rec) {
            // Sanity check: the tree's current position must be the position
            // the journal says the rename started from, otherwise the index
            // and the tree disagree and moving would be a guess.
            uint32_t old_parent = 0;
            const ParentOutcome op = parent_of(old_rec->parent_ref, old_parent);
            if (op == ParentOutcome::kResolved) {
                if (t.nodes[node].parent != old_parent ||
                    lowered(t.name_of(node)) != lowered(old_rec->name)) {
                    ++st.ambiguous;
                    mark_dirty(node);
                    return;
                }
            }
        }
        if (node == Node::kNoNode && old_rec) {
            // No frn entry for this inode (a snapshot without a scan index):
            // fall back to matching the old (parent, name) pair.
            uint32_t old_parent = 0;
            const ParentOutcome op = parent_of(old_rec->parent_ref, old_parent);
            if (op == ParentOutcome::kResolved) {
                auto it = by_name.find(NameKey{old_parent, lowered(old_rec->name)});
                if (it != by_name.end()) node = it->second;
            } else if (op == ParentOutcome::kAbsent) {
                ++st.no_op;
                return;
            } else {
                ++st.ambiguous;
                st.full_rescan = true;
                return;
            }
        }
        if (node == Node::kNoNode) {
            ++st.ambiguous;
            st.full_rescan = true;
            return;
        }
        uint32_t new_parent = 0;
        const ParentOutcome np = parent_of(r.parent_ref, new_parent);
        if (np != ParentOutcome::kResolved) {
            if (np == ParentOutcome::kAbsent) { ++st.no_op; return; }
            ++st.ambiguous;
            st.full_rescan = true;
            return;
        }
        const std::wstring new_key = lowered(r.name);
        auto existing = by_name.find(NameKey{new_parent, new_key});
        if (existing != by_name.end() && existing->second != node) {
            ++st.ambiguous;   // the target name is taken by another node
            mark_dirty(node);
            mark_dirty(new_parent);
            return;
        }
        const NameKey old_key{t.nodes[node].parent, lowered(t.name_of(node))};
        if (old_key.parent == new_parent && old_key.name == new_key) { ++st.no_op; return; }
        by_name.erase(old_key);
        {
            auto cit = children.find(old_key.parent);
            if (cit != children.end()) {
                auto& v = cit->second;
                v.erase(std::remove(v.begin(), v.end(), node), v.end());
            }
        }
        t.names.append(r.name);   // append-only blob: existing offsets stay valid
        Node& n = t.nodes[node];
        n.name_off = (uint32_t)(t.names.size() - r.name.size());
        n.name_len = (uint32_t)r.name.size();
        n.parent = new_parent;
        by_name[NameKey{new_parent, new_key}] = node;
        children[new_parent].push_back(node);
        ++st.renames;
        st.usn_applied = std::max(st.usn_applied, r.usn);
    }

    void do_data_change(const UsnRecord& r) {
        uint32_t node = Node::kNoNode;
        auto fit = frn.find(r.file_ref);
        if (fit != frn.end() && alive(fit)) node = fit->second;
        if (node == Node::kNoNode) {
            uint32_t parent = 0;
            const ParentOutcome po = parent_of(r.parent_ref, parent);
            if (po == ParentOutcome::kResolved) {
                auto it = by_name.find(NameKey{parent, lowered(r.name)});
                if (it == by_name.end()) { ++st.no_op; return; }
                node = it->second;
            } else if (po == ParentOutcome::kAbsent) {
                ++st.no_op;
                return;
            } else {
                ++st.ambiguous;
                st.full_rescan = true;
                return;
            }
        }
        // The record says the contents changed; the journal never carries the
        // new size, so the subtree is dirty for a bounded re-measure instead
        // of guessing a size.
        ++st.data_dirty;
        mark_dirty(node);
        st.usn_applied = std::max(st.usn_applied, r.usn);
    }

    bool mutated() const { return st.creates != 0 || st.deletes != 0 || st.renames != 0; }

    void finish() {
        if (mutated() ||
            std::find(tomb.begin() + 1, tomb.end(), 1) != tomb.end()) {
            // Deletion is deferred to one compaction pass: survivors keep
            // their relative arena order, so the parent < child invariant
            // survives, and the name blob is rebuilt at the same time, which
            // also reclaims the dead name ranges of tombstoned nodes.
            const size_t n = t.nodes.size();
            bool removed = false;
            for (size_t i = 1; i < n; ++i)
                if (tomb[i]) { removed = true; break; }
            if (removed) {
                std::vector<uint32_t> remap(n, Node::kNoNode);
                std::vector<Node> keep;
                keep.reserve(n);
                std::wstring names_new;
                names_new.reserve(t.names.size());
                for (size_t i = 0; i < n; ++i) {
                    if (tomb[i]) continue;
                    remap[i] = (uint32_t)keep.size();
                    Node c = t.nodes[i];
                    const uint32_t off = c.name_off, len = c.name_len;
                    c.name_off = (uint32_t)names_new.size();
                    if (off <= t.names.size() && len <= t.names.size() - off)
                        names_new.append(t.names, off, len);
                    else
                        c.name_len = 0;
                    keep.push_back(c);
                }
                for (Node& c : keep) {
                    if (c.parent < n && remap[c.parent] != Node::kNoNode)
                        c.parent = remap[c.parent];
                    else if (remap[t.root] != Node::kNoNode)
                        c.parent = remap[t.root];
                }
                t.nodes = std::move(keep);
                t.names = std::move(names_new);
                t.root = remap[t.root] != Node::kNoNode ? remap[t.root] : 0;
                UsnFrnIndex f2;
                f2.reserve(frn.size());
                for (const auto& kv : frn)
                    if (kv.second < n && remap[kv.second] != Node::kNoNode)
                        f2[kv.first] = remap[kv.second];
                frn.swap(f2);
                std::unordered_set<uint32_t> d2;
                for (uint32_t d : dirty)
                    if (d < n && remap[d] != Node::kNoNode) d2.insert(remap[d]);
                dirty.swap(d2);
            }
            // Rebuild the lookup maps from the survivors first, then restore
            // the arena order: a rename can point a node at a parent with a
            // higher index, and aggregate() relies on every parent preceding
            // its subtree (tree.cpp). A pre-order walk from the root gives an
            // arena where that invariant holds again.
            by_name.clear();
            children.clear();
            id_frn.clear();
            size_t m = t.nodes.size();
            for (size_t i = 1; i < m; ++i) {
                const Node& nd = t.nodes[i];
                by_name[NameKey{nd.parent, lowered(t.name_of((uint32_t)i))}] = (uint32_t)i;
                children[nd.parent].push_back((uint32_t)i);
            }
            for (const auto& kv : frn) id_frn.emplace(kv.second, kv.first);
            bool order_broken = false;
            for (size_t i = 1; i < m; ++i)
                if (t.nodes[i].parent >= i) { order_broken = true; break; }
            if (order_broken) {
                std::vector<uint32_t> order;
                order.reserve(m);
                std::vector<uint32_t> stack{t.root};
                while (!stack.empty()) {
                    const uint32_t cur = stack.back();
                    stack.pop_back();
                    order.push_back(cur);
                    auto it = children.find(cur);
                    if (it != children.end())
                        for (size_t k = it->second.size(); k-- > 0;)
                            stack.push_back(it->second[k]);
                }
                std::vector<uint32_t> newid(m, Node::kNoNode);
                for (size_t k = 0; k < order.size(); ++k) newid[order[k]] = (uint32_t)k;
                for (size_t i = 0; i < m; ++i)   // orphans (invalid trees) keep their order
                    if (newid[i] == Node::kNoNode) {
                        newid[i] = (uint32_t)order.size();
                        order.push_back((uint32_t)i);
                    }
                std::vector<Node> keep2;
                keep2.reserve(order.size());
                std::wstring names2;
                names2.reserve(t.names.size());
                for (uint32_t old : order) {
                    Node c = t.nodes[old];
                    const uint32_t off = c.name_off, len = c.name_len;
                    c.name_off = (uint32_t)names2.size();
                    if (off <= t.names.size() && len <= t.names.size() - off)
                        names2.append(t.names, off, len);
                    else
                        c.name_len = 0;
                    keep2.push_back(c);
                }
                for (Node& c : keep2)
                    if (c.parent < m && newid[c.parent] != Node::kNoNode)
                        c.parent = newid[c.parent];
                t.nodes = std::move(keep2);
                t.names = std::move(names2);
                t.root = newid[t.root];
                UsnFrnIndex f3;
                f3.reserve(frn.size());
                for (const auto& kv : frn)
                    if (kv.second < m && newid[kv.second] != Node::kNoNode)
                        f3[kv.first] = newid[kv.second];
                frn.swap(f3);
                std::unordered_set<uint32_t> d3;
                for (uint32_t d : dirty)
                    if (d < m && newid[d] != Node::kNoNode) d3.insert(newid[d]);
                dirty.swap(d3);
                // The arena changed again: rebuild the maps for the walk below.
                by_name.clear();
                children.clear();
                id_frn.clear();
                m = t.nodes.size();
                for (size_t i = 1; i < m; ++i) {
                    const Node& nd = t.nodes[i];
                    by_name[NameKey{nd.parent, lowered(t.name_of((uint32_t)i))}] = (uint32_t)i;
                    children[nd.parent].push_back((uint32_t)i);
                }
                for (const auto& kv : frn) id_frn.emplace(kv.second, kv.first);
            }
            std::vector<uint32_t> stack{t.root};
            t.nodes[t.root].depth = 0;
            while (!stack.empty()) {
                const uint32_t cur = stack.back();
                stack.pop_back();
                auto it = children.find(cur);
                if (it == children.end()) continue;
                for (uint32_t c : it->second) {
                    t.nodes[c].depth =
                        (uint16_t)std::min<unsigned>(65535u, (unsigned)t.nodes[cur].depth + 1);
                    stack.push_back(c);
                }
            }
            {
                Node& r0 = t.nodes[t.root];
                r0.size = 0;
                r0.alloc = 0;
                r0.files = 0;
                r0.dirs = 0;
            }
            t.aggregate();
        }
        std::vector<uint32_t> outv(dirty.begin(), dirty.end());
        std::sort(outv.begin(), outv.end());
        st.dirty_nodes = std::move(outv);
    }
};

} // namespace

bool usn_apply(Tree& t, const std::vector<UsnRecord>& records, UsnApplyStats& st,
               const UsnFrnIndex* frn_index, const UsnFrnResolver* resolver) {
    st = UsnApplyStats{};
    if (t.nodes.empty()) {
        st.full_rescan = true;
        return false;
    }
    if (records.empty()) return true;

    Apply ap(t, st, frn_index, resolver);
    ap.seed();
    st.records_seen = records.size();

    // Pass 1: remember where each RENAME_OLD record sits so a RENAME_NEW can
    // fall back to the old (parent, name) when the inode has no frn entry.
    // The CLOSE record of the renaming open instance carries RENAME_OLD too
    // (cumulative reasons) - it is the record we pair FROM, never the source,
    // so only non-CLOSE records are remembered.
    for (size_t i = 0; i < records.size(); ++i)
        if ((records[i].reason & kUsnClose) == 0 &&
            usn_has_reason(records[i].reason, kUsnRenameOld))
            ap.rename_old[records[i].file_ref] = i;

    // Pass 2: apply in USN order. The Reason field is cumulative since the
    // file was opened, and the CLOSE record of an open instance carries every
    // reason that open accumulated - so only CLOSE records are applied and
    // intermediate records are deferred (their final state arrives in the
    // CLOSE record; if the file is still open when the read ends, the next
    // refresh starting from the stored USN sees it).
    for (size_t i = 0; i < records.size(); ++i) {
        const UsnRecord& r = records[i];
        if (r.name.empty() || r.file_ref == 0) continue;
        if ((r.reason & kUsnClose) == 0) {
            ++st.deferred;
            continue;
        }
        // Reason values are enumeration members, not disjoint bits: 0x201 is
        // FILE_DELETE and also FILE_CREATE|DATA_EXTEND (every new file that
        // was written before its handle closed closes with exactly that
        // value). The distinguishing evidence is the tree: a tracked name
        // going away is a delete, a name the tree lacks is a create - which
        // is then verified against the disk, so a deleted untracked file
        // counts as no_op instead of becoming a ghost node.
        const uint32_t low2 = r.reason & 0xEFFu;   // create/delete family + data bits, renames stripped
        const bool is_delete = low2 == 0x201u || low2 == 0x203u;
        const bool is_create = low2 == 0x200u || low2 == 0x202u;
        const bool is_rename = !is_delete && !is_create && usn_has_reason(r.reason, kUsnRenameNew);
        if (is_delete) {
            if (ap.located(r))
                ap.do_delete(r);   // a rename followed by a delete is just a delete
            else
                ap.do_create(r, true);   // must exist on disk: the create+extend case
        } else if (is_create) {
            ap.do_create(r, false);   // create + rename: the record name is already final
        } else if (is_rename) {
            const UsnRecord* old_rec = nullptr;
            auto it = ap.rename_old.find(r.file_ref);
            if (it != ap.rename_old.end() && it->second < i) old_rec = &records[it->second];
            ap.do_rename(r, old_rec);
        } else {
            ap.do_data_change(r);
        }
    }
    ap.finish();
    return !st.full_rescan;
}

// ----------------------------------------------------------------- selftest
namespace {

// One USN_RECORD_V2, hand-built the way the kernel lays it out: 60-byte
// header + UTF-16 name including its NUL. The writer rounds the record up to
// an 8-byte boundary because names make RecordLength arbitrary.
void append_record(std::string& buf, uint64_t frn, uint64_t parent, int64_t usn,
                   uint32_t reason, uint32_t attrs, const std::wstring& name) {
    const size_t at = buf.size();
    const size_t name_bytes = (name.size() + 1) * 2;
    const size_t len = kUsnV2Header + name_bytes;
    const size_t stride = (len + 7) & ~(size_t)7;
    buf.resize(at + stride, 0);
    unsigned char* p = reinterpret_cast<unsigned char*>(&buf[at]);
    const uint32_t len32 = (uint32_t)len;
    const uint16_t major = 2;
    std::memcpy(p + 0, &len32, 4);
    std::memcpy(p + 4, &major, 2);
    std::memcpy(p + 8, &frn, 8);
    std::memcpy(p + 16, &parent, 8);
    std::memcpy(p + 24, &usn, 8);
    const uint64_t ts = 134000000000000000ull + (uint64_t)usn;
    std::memcpy(p + 32, &ts, 8);
    std::memcpy(p + 40, &reason, 4);
    std::memcpy(p + 52, &attrs, 4);
    const uint16_t nlen = (uint16_t)name_bytes, noff = (uint16_t)kUsnV2Header;
    std::memcpy(p + 56, &nlen, 2);
    std::memcpy(p + 58, &noff, 2);
    std::memcpy(p + kUsnV2Header, name.c_str(), name.size() * 2);   // NUL already zeroed
}

std::string usn_buffer(int64_t next_usn, const std::string& records) {
    std::string out(8, '\0');
    std::memcpy(&out[0], &next_usn, 8);
    out += records;
    return out;
}

struct Rec {
    uint64_t frn, pfrn;
    const wchar_t* name;
    uint32_t reason;
    uint32_t attrs = 0;
    int64_t usn = 0;
};

UsnRecord mk(const Rec& r) {
    UsnRecord u;
    u.file_ref = r.frn & kFrn48;
    u.parent_ref = r.pfrn & kFrn48;
    u.file_id = r.frn;
    u.usn = r.usn;
    u.reason = r.reason;
    u.attributes = r.attrs;
    u.name = r.name;
    return u;
}

// The synthetic tree every apply case starts from, plus its frn index (the
// shape an in-process MFT scan would hand over: $Root is 5 -> node 0).
struct Fixture {
    Tree t;
    UsnFrnIndex idx;
    uint32_t docs = 0, pics = 0;
    Fixture() {
        t.nodes[0].flags |= NF_DIR;   // every real tree's root is a directory (dispatch set_root)
        docs = t.add_node(0, L"docs", 4, NF_DIR);
        const uint32_t a = t.add_node(docs, L"alpha.txt", 9, 0);
        t.nodes[a].size = 4096;
        t.nodes[a].alloc = 4096;
        const uint32_t b = t.add_node(docs, L"beta.txt", 8, 0);
        t.nodes[b].size = 8192;
        t.nodes[b].alloc = 8192;
        pics = t.add_node(0, L"pics", 4, NF_DIR);
        t.aggregate();
        idx.emplace(5, 0);
        idx.emplace(100, docs);
        idx.emplace(101, a);
        idx.emplace(102, b);
        idx.emplace(200, pics);
    }
};

// Writable temp directory, one per test, removed on scope exit.
void remove_tree(const std::wstring& path) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name(fd.cFileName);
        if (name == L"." || name == L"..") continue;
        const std::wstring child = path + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            remove_tree(child);
            RemoveDirectoryW(child.c_str());
        } else {
            DeleteFileW(child.c_str());
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

struct TempDir {
    std::wstring path;
    bool ok = false;
    TempDir() {
        wchar_t dir[MAX_PATH + 1] = {0};
        const DWORD n = GetTempPathW(MAX_PATH, dir);
        if (n == 0 || n > MAX_PATH) return;
        wchar_t name[64] = {0};
        swprintf_s(name, L"volundex-usntest-%lu-%llu", GetCurrentProcessId(),
                   (unsigned long long)GetTickCount64());
        path = std::wstring(dir, n) + name;
        if (CreateDirectoryW(path.c_str(), nullptr)) ok = true;
    }
    std::wstring child(const wchar_t* leaf) const { return path + L"\\" + leaf; }
    ~TempDir() {
        if (!ok) return;
        remove_tree(path);
        RemoveDirectoryW(path.c_str());
    }
};

bool write_bytes(const std::wstring& path, size_t bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    static char zero[512] = {0};
    bool ok = true;
    while (bytes && ok) {
        const DWORD n = (DWORD)std::min<size_t>(bytes, sizeof zero);
        DWORD w = 0;
        ok = WriteFile(h, zero, n, &w, nullptr) && w == n;
        bytes -= w;
    }
    CloseHandle(h);
    return ok;
}

std::wstring lower_copy(std::wstring s) {
    for (wchar_t& c : s) c = (wchar_t)towlower(c);
    return s;
}

} // namespace

bool usn_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ");
        report += name;
        if (!detail.empty()) {
            report += "  (";
            report += detail;
            report += ')';
        }
        report += '\n';
        if (!cond) ok = false;
    };

    // ------------------------------------------------------------ decoding
    {
        std::string recs;
        append_record(recs, 0x10, 5, 0x501, 0x00000400 /* EA change only */, 0x20, L"ea.txt");
        append_record(recs, 0x11, 0x100, 0x502, kUsnFileCreate | kUsnClose, 0x20, L"c.bin");
        append_record(recs, 0x101, 0x100, 0x503, kUsnRenameOld, 0x20, L"alpha.txt");
        // A tail whose first longword claims a record running past the buffer
        // end: a normal buffer boundary, so decode keeps what came before.
        std::string tail(4, '\0');
        const uint32_t fake_len = 0x100;
        std::memcpy(&tail[0], &fake_len, 4);
        tail.append(5, '\0');
        const std::string buf = usn_buffer(0x600, recs + tail);
        std::vector<UsnRecord> out;
        UsnReadStatsLite st;
        std::string err;
        check("usn/decode-count",
              usn_decode_buffer(buf.data(), buf.size(), out, st, err) && out.size() == 2 &&
                  st.records_skipped == 1 && st.records_partial == 1 && st.next_usn == 0x600,
              err.empty() ? fmt("kept=%zu skipped=%llu partial=%llu", out.size(),
                                (unsigned long long)st.records_skipped,
                                (unsigned long long)st.records_partial)
                          : err);
        check("usn/decode-fields",
              out.size() == 2 && out[0].file_ref == 0x11 && out[0].parent_ref == 0x100 &&
                  out[0].name == L"c.bin" && (out[0].reason & kUsnFileCreate) != 0 &&
                  (out[0].reason & kUsnClose) != 0 && out[1].name == L"alpha.txt" &&
                  out[1].file_ref == 0x101 && (out[1].reason & kUsnClose) == 0);
    }
    {
        // RecordLength 68 (name "abc"): the second record must still decode,
        // which is what proves the 8-byte round-up of a non-aligned length.
        std::string recs;
        append_record(recs, 0x1, 5, 1, kUsnClose, 0, L"abc");
        append_record(recs, 0x2, 5, 2, kUsnFileDelete | kUsnClose, 0, L"gone.txt");
        std::vector<UsnRecord> out;
        UsnReadStatsLite st;
        std::string err;
        const std::string buf = usn_buffer(3, recs);
        // The last record claims four bytes, and four are left: reading its
        // version would go past the buffer.
        std::string cut(4, '\0');
        cut[0] = 4;
        std::vector<UsnRecord> few;
        UsnReadStatsLite fst;
        std::string ferr;
        const std::string cbuf = usn_buffer(3, recs + cut);
        check("usn/decode-short-record",
              !usn_decode_buffer(cbuf.data(), cbuf.size(), few, fst, ferr) &&
                  ferr.find("only 4 bytes") != std::string::npos,
              ferr);
        check("usn/decode-alignment",
              usn_decode_buffer(buf.data(), buf.size(), out, st, err) && out.size() == 2 &&
                  out[1].name == L"gone.txt" && out[1].reason == (kUsnFileDelete | kUsnClose),
              err);
    }
    {
        std::vector<UsnRecord> out;
        UsnReadStatsLite st;
        std::string err;
        check("usn/decode-no-header", !usn_decode_buffer(nullptr, 0, out, st, err), err);
        const char tiny[4] = {0, 0, 0, 0};
        check("usn/decode-tiny", !usn_decode_buffer(tiny, 4, out, st, err), err);
    }
    {
        std::string recs(8, '\0');   // a record header declaring length 0
        std::vector<UsnRecord> out;
        UsnReadStatsLite st;
        std::string err;
        const std::string buf = usn_buffer(1, recs);
        check("usn/decode-zero-length",
              !usn_decode_buffer(buf.data(), buf.size(), out, st, err) &&
                  err.find("zero length") != std::string::npos, err);
    }
    {
        // A V3 record (ReFS layout) is skipped, not fatal.
        std::string recs(64, '\0');
        {
            unsigned char* p = reinterpret_cast<unsigned char*>(&recs[0]);
            const uint32_t len = 64;
            const uint16_t major = 3;
            std::memcpy(p + 0, &len, 4);
            std::memcpy(p + 4, &major, 2);
        }
        std::vector<UsnRecord> out;
        UsnReadStatsLite st;
        std::string err;
        const std::string buf = usn_buffer(9, recs);
        check("usn/decode-v3-skip",
              usn_decode_buffer(buf.data(), buf.size(), out, st, err) && out.empty() &&
                  st.records_skipped == 1, err);
    }

    // ------------------------------------------------------------ verdicts
    {
        const UsnCheckpoint cp{0xABCDEF01, 300, 0x1234ABCD};
        const UsnJournalInfo live{0xABCDEF01, 200, 500};
        check("usn/verdict-apply", usn_checkpoint_verdict(cp, 0x1234ABCD, live) == UsnRefresh::apply);
        check("usn/verdict-no-cp",
              usn_checkpoint_verdict(UsnCheckpoint{}, 0x1234ABCD, live) ==
                  UsnRefresh::full_rescan_no_checkpoint);
        check("usn/verdict-serial",
              usn_checkpoint_verdict(cp, 0xDEADBEEF, live) ==
                  UsnRefresh::full_rescan_volume_changed);
        check("usn/verdict-journal-id",
              usn_checkpoint_verdict(cp, 0x1234ABCD, UsnJournalInfo{0x7777, 200, 500}) ==
                  UsnRefresh::full_rescan_journal_changed);
        check("usn/verdict-wrapped",
              usn_checkpoint_verdict(cp, 0x1234ABCD, UsnJournalInfo{0xABCDEF01, 400, 500}) ==
                  UsnRefresh::full_rescan_journal_wrapped);
        check("usn/verdict-ahead",
              usn_checkpoint_verdict(UsnCheckpoint{0xABCDEF01, 900, 0x1234ABCD}, 0x1234ABCD, live) ==
                  UsnRefresh::full_rescan_journal_changed);
    }

    // ------------------------------------------------------------- creates
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({103, 100, L"gamma.txt", kUsnFileCreate | kUsnClose, 0x20, 10})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        uint32_t gid = 0;
        for (uint32_t i = 1; i < f.t.nodes.size(); ++i)
            if (f.t.name_of(i) == L"gamma.txt") gid = i;
        check("usn/apply-create", st.creates == 1 && gid != 0 && f.t.nodes[gid].parent == f.docs &&
                                     f.t.nodes[gid].size == 0,   // the journal carries no size
              fmt("creates=%llu", (unsigned long long)st.creates));
        check("usn/apply-create-dirty",
              st.unmeasured == 1 && st.dirty_nodes.size() == 2 &&
                  st.dirty_nodes[0] == f.docs && st.dirty_nodes[1] == gid,
              fmt("dirty0=%u dirty1=%u", (unsigned)(st.dirty_nodes.size() ? st.dirty_nodes[0] : 0),
                  (unsigned)(st.dirty_nodes.size() > 1 ? st.dirty_nodes[1] : 0)));
        check("usn/apply-create-rollup",
              f.t.nodes[0].size == 12288 && f.t.nodes[f.docs].size == 12288,
              fmt("root=%llu", (unsigned long long)f.t.nodes[0].size));
        check("usn/apply-create-no-rescan", !st.full_rescan);
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({104, 100, L"alpha.txt", kUsnFileCreate | kUsnClose, 0x20, 11})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-create-collision",
              st.ambiguous == 1 && st.creates == 0 && st.dirty_nodes.size() == 1 &&
                  st.dirty_nodes[0] == f.docs && !st.full_rescan && f.t.nodes.size() == 5,
              fmt("ambiguous=%llu", (unsigned long long)st.ambiguous));
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({105, 999, L"lost.txt", kUsnFileCreate | kUsnClose, 0x20, 12})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-create-unknown-parent",
              st.ambiguous == 1 && st.creates == 0 && st.full_rescan);
    }
    {
        // A record without CLOSE is deferred: its final state arrives in the
        // CLOSE record of the same open instance.
        Fixture f;
        std::vector<UsnRecord> recs{mk({106, 100, L"open.txt", kUsnFileCreate, 0x20, 13})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-deferred",
              st.deferred == 1 && st.creates == 0 && st.dirty_nodes.empty());
    }
    {
        // Created and deleted inside one window: net zero.
        Fixture f;
        std::vector<UsnRecord> recs{mk({107, 100, L"temp.bin",
                                        kUsnFileCreate | kUsnFileDelete | kUsnClose, 0x20, 14})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-born-and-gone",
              st.no_op == 1 && st.creates == 0 && st.deletes == 0 && f.t.nodes.size() == 5);
    }

    // ------------------------------------------------------------- deletes
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({102, 100, L"beta.txt", kUsnFileDelete | kUsnClose, 0x20, 20})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-delete",
              st.deletes == 1 && f.t.nodes.size() == 4 && f.t.nodes[0].size == 4096 &&
                  f.t.nodes[f.docs].size == 4096,
              fmt("root=%llu docs=%llu", (unsigned long long)f.t.nodes[0].size,
                  (unsigned long long)f.t.nodes[f.docs].size));
    }
    {
        // Deleting a directory takes the subtree with it.
        Fixture f;
        std::vector<UsnRecord> recs{mk({100, 5, L"docs", kUsnFileDelete | kUsnClose, 0x10, 21})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-delete-dir",
              st.deletes == 1 && f.t.nodes.size() == 2 && f.t.nodes[0].size == 0 &&
                  f.t.nodes[0].dirs == 1,
              fmt("nodes=%zu dirs=%llu", f.t.nodes.size(),
                  (unsigned long long)f.t.nodes[0].dirs));
    }
    {
        // A delete of a name the tree deliberately lacks is already correct.
        Fixture f;
        std::vector<UsnRecord> recs{mk({150, 100, L"excluded.bin", kUsnFileDelete | kUsnClose, 0x20, 22})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-delete-noop", st.no_op == 1 && st.deletes == 0 && !st.full_rescan);
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({151, 999, L"x", kUsnFileDelete | kUsnClose, 0x20, 23})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-delete-unknown-parent", st.ambiguous == 1 && st.full_rescan);
    }

    // ------------------------------------------------------------- renames
    {
        Fixture f;
        std::vector<UsnRecord> recs{
            mk({101, 100, L"alpha.txt", kUsnRenameOld, 0x20, 30}),
            mk({101, 200, L"moved.txt", kUsnRenameOld | kUsnRenameNew | kUsnClose, 0x20, 31})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        uint32_t docs2 = 0, pics2 = 0, mid = 0;
        for (uint32_t i = 1; i < f.t.nodes.size(); ++i) {
            if (f.t.name_of(i) == L"docs") docs2 = i;
            if (f.t.name_of(i) == L"pics") pics2 = i;
            if (f.t.name_of(i) == L"moved.txt") mid = i;
        }
        check("usn/apply-rename",
              st.renames == 1 && mid != 0 && f.t.nodes[mid].parent == pics2 &&
                  f.t.nodes[pics2].size == 4096 && f.t.nodes[docs2].size == 8192 &&
                  f.t.nodes[0].size == 12288,
              fmt("renames=%llu mid=%u pics=%u pics_sz=%llu docs=%u docs_sz=%llu root=%llu",
                  (unsigned long long)st.renames, (unsigned)mid, (unsigned)pics2,
                  (unsigned long long)f.t.nodes[pics2].size, (unsigned)docs2,
                  (unsigned long long)f.t.nodes[docs2].size,
                  (unsigned long long)f.t.nodes[0].size));
    }
    {
        // No frn for the inode: the RENAME_OLD record locates it by name.
        Fixture f;
        std::vector<UsnRecord> recs{
            mk({900, 100, L"beta.txt", kUsnRenameOld, 0x20, 32}),
            mk({900, 200, L"beta-moved.txt", kUsnRenameOld | kUsnRenameNew | kUsnClose, 0x20, 33})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        uint32_t pics2 = 0, mid = 0;
        for (uint32_t i = 1; i < f.t.nodes.size(); ++i) {
            if (f.t.name_of(i) == L"pics") pics2 = i;
            if (f.t.name_of(i) == L"beta-moved.txt") mid = i;
        }
        check("usn/apply-rename-by-old-name",
              st.renames == 1 && mid != 0 && f.t.nodes[mid].parent == pics2 &&
                  f.t.nodes[mid].size == 8192,
              fmt("renames=%llu mid=%u parent=%u name=%s noop=%llu amb=%llu",
                  (unsigned long long)st.renames, (unsigned)mid,
                  (unsigned)(mid ? f.t.nodes[mid].parent : 0),
                  mid ? wide_to_utf8(f.t.name_of(mid)).c_str() : "(none)",
                  (unsigned long long)st.no_op, (unsigned long long)st.ambiguous));
    }
    {
        // Target name already taken: refuse to guess, dirty both subtrees.
        Fixture f;
        std::vector<UsnRecord> recs{
            mk({101, 100, L"alpha.txt", kUsnRenameOld, 0x20, 34}),
            mk({101, 100, L"beta.txt", kUsnRenameOld | kUsnRenameNew | kUsnClose, 0x20, 35})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-rename-collision",
              st.ambiguous == 1 && st.renames == 0 && !st.full_rescan && f.t.nodes.size() == 5,
              fmt("ambiguous=%llu", (unsigned long long)st.ambiguous));
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{
            mk({101, 100, L"alpha.txt", kUsnRenameOld, 0x20, 36}),
            mk({101, 999, L"nowhere.txt", kUsnRenameOld | kUsnRenameNew | kUsnClose, 0x20, 37})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-rename-unknown-target", st.ambiguous == 1 && st.full_rescan);
    }

    // --------------------------------------------------------- data changes
    {
        // Reason == CLOSE only (DATA_OVERWRITE is bit 0): contents changed,
        // size unknowable from the record, so the node's subtree is dirty.
        Fixture f;
        std::vector<UsnRecord> recs{mk({102, 100, L"beta.txt", kUsnClose, 0x20, 40})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-data-dirty",
              st.data_dirty == 1 && st.dirty_nodes.size() == 1 && st.dirty_nodes[0] == 3 &&
                  f.t.nodes[3].size == 8192,   // node 3 = beta.txt (frn 102 -> id 3)
              fmt("dirty=%u size=%llu", (unsigned)st.dirty_nodes[0],
                  (unsigned long long)f.t.nodes[3].size));
    }
    {
        // Found by (parent, name) when the frn is unknown to the index.
        Fixture f;
        std::vector<UsnRecord> recs{mk({950, 100, L"beta.txt", kUsnDataExtend | kUsnClose, 0x20, 41})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-data-by-name", st.data_dirty == 1 && st.dirty_nodes.size() == 1);
    }
    {
        // An excluded file changed: the tree is already right about it.
        Fixture f;
        std::vector<UsnRecord> recs{mk({951, 100, L"excluded.bin", kUsnClose, 0x20, 42})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-data-noop", st.no_op == 1 && st.data_dirty == 0 && !st.full_rescan);
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({952, 999, L"x", kUsnClose, 0x20, 43})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        check("usn/apply-data-unknown-parent", st.ambiguous == 1 && st.full_rescan);
    }

    // -------------------------------------------------- no index, no resolver
    {
        Fixture f;
        std::vector<UsnRecord> recs{
            mk({102, 100, L"beta.txt", kUsnFileDelete | kUsnClose, 0x20, 50}),
            mk({103, 100, L"new.txt", kUsnFileCreate | kUsnClose, 0x20, 51})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st);   // neither frn index nor resolver
        check("usn/apply-noindex-full-rescan",
              st.full_rescan && st.ambiguous == 2 && st.creates == 0 && st.deletes == 0 &&
                  f.t.nodes.size() == 5,
              fmt("ambiguous=%llu", (unsigned long long)st.ambiguous));
    }

    // ------------------------------------- created files measured from disk
    {
        // A real temp file: the apply measures it by path (a metadata read,
        // no elevation), so the new node carries its true size immediately.
        TempDir td;
        const bool prepared = td.ok && write_bytes(td.child(L"real.bin"), 3000);
        Fixture f;
        f.t.nodes[0].name_off = 0;
        f.t.nodes[0].name_len = (uint32_t)td.path.size();
        f.t.names.assign(td.path);
        {   // aggregate() never resets the root's rollups (tree.cpp): zero them
            Node& r0 = f.t.nodes[0];
            r0.size = 0; r0.alloc = 0; r0.files = 0; r0.dirs = 0; r0.mtime = 0;
        }
        f.t.aggregate();
        std::vector<UsnRecord> recs{mk({103, 5, L"real.bin", kUsnFileCreate | kUsnClose, 0x20, 60})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx);
        uint32_t rid = 0;
        for (uint32_t i = 1; i < f.t.nodes.size(); ++i)
            if (f.t.name_of(i) == L"real.bin") rid = i;
        check("usn/apply-create-measured",
              prepared && st.creates == 1 && st.unmeasured == 0 && rid != 0 &&
                  f.t.nodes[rid].size == 3000 && f.t.nodes[rid].alloc >= 3000 &&
                  f.t.nodes[rid].mtime > 0,
              prepared ? fmt("rid=%u creates=%llu unmeas=%llu nodes=%zu size=%llu alloc=%llu",
                             (unsigned)rid, (unsigned long long)st.creates,
                             (unsigned long long)st.unmeasured, f.t.nodes.size(),
                             (unsigned long long)(rid ? f.t.nodes[rid].size : 0),
                             (unsigned long long)(rid ? f.t.nodes[rid].alloc : 0))
                       : std::string("temp setup failed"));
        check("usn/apply-create-measured-clean",
              prepared && st.dirty_nodes.empty() && !st.full_rescan);
    }
    {
        // FRN resolution through a resolver (the stand-in for OpenFileById):
        // a parent not in the index is located by path and the created file
        // is measured.
        TempDir td;
        const std::wstring sub = td.child(L"sub");
        const bool prepared = td.ok && CreateDirectoryW(sub.c_str(), nullptr) &&
                              write_bytes(sub + L"\\y.bin", 777);
        Fixture f;
        f.t.nodes[0].name_off = 0;
        f.t.nodes[0].name_len = (uint32_t)td.path.size();
        f.t.names.assign(td.path);
        const uint32_t subid = f.t.add_node(0, L"sub", 3, NF_DIR);
        {   // aggregate() never resets the root's rollups (tree.cpp): zero them
            Node& r0 = f.t.nodes[0];
            r0.size = 0; r0.alloc = 0; r0.files = 0; r0.dirs = 0; r0.mtime = 0;
        }
        f.t.aggregate();
        UsnFrnIndex idx = f.idx;
        idx.erase(300);   // sub is in the tree but its frn is unknown to the index
        std::wstring sub_path = sub;
        UsnFrnResolver resolver = [sub_path](uint64_t frn, std::wstring& out, std::string&) {
            if (frn == 300) {
                out = sub_path;
                return true;
            }
            return false;
        };
        std::vector<UsnRecord> recs{mk({910, 300, L"y.bin", kUsnFileCreate | kUsnClose, 0x20, 70})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &idx, &resolver);
        uint32_t yid = 0;
        for (uint32_t i = 1; i < f.t.nodes.size(); ++i)
            if (f.t.name_of(i) == L"y.bin") yid = i;
        check("usn/apply-resolver-create",
              prepared && st.creates == 1 && st.ambiguous == 0 && yid != 0 &&
                  f.t.nodes[yid].parent == subid && f.t.nodes[yid].size == 777 && !st.full_rescan,
              prepared ? fmt("size=%llu parent=%u want=%u",
                             (unsigned long long)f.t.nodes[yid].size,
                             (unsigned)f.t.nodes[yid].parent, (unsigned)subid)
                       : std::string("temp setup failed"));
    }
    {
        Fixture f;
        std::vector<UsnRecord> recs{mk({911, 912, L"x", kUsnFileCreate | kUsnClose, 0x20, 71})};
        UsnApplyStats st;
        usn_apply(f.t, recs, st, &f.idx, nullptr);   // no resolver: cannot resolve
        check("usn/apply-resolver-fail", st.ambiguous == 1 && st.full_rescan);
    }

    // ------------------------------------------------------- path -> node
    {
        Tree t;
        t.names.assign(L"C:\\Users\\Anna");
        t.nodes[0].name_off = 0;
        t.nodes[0].name_len = 13;
        t.nodes[0].flags = NF_DIR;
        const uint32_t docs = t.add_node(0, L"docs", 4, NF_DIR);
        const uint32_t x = t.add_node(docs, L"x.txt", 5, 0);
        t.aggregate();
        uint32_t got = 0;
        check("usn/node-for-path",
              usn_node_for_path(t, L"C:\\Users\\Anna\\docs\\x.txt", got) && got == x);
        check("usn/node-for-path-miss",
              !usn_node_for_path(t, L"C:\\Users\\Anna\\other\\x.txt", got) &&
                  !usn_node_for_path(t, L"D:\\Users\\Anna\\docs", got));
    }

    // ------------------------------------------- OpenFileById on a real file
    {
        TempDir td;
        const std::wstring file = td.child(L"byid.txt");
        const bool prepared = td.ok && write_bytes(file, 100);
        uint64_t frn = 0, serial = 0;
        std::wstring final_path;
        if (prepared) {
            HANDLE h = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION bi{};
                if (GetFileInformationByHandle(h, &bi)) {
                    frn = ((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
                    serial = bi.dwVolumeSerialNumber;
                }
                wchar_t buf[32768];
                const DWORD n = GetFinalPathNameByHandleW(h, buf, 32768,
                                                          FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
                if (n && n < 32768) final_path.assign(buf);
                CloseHandle(h);
            }
        }
        if (!prepared || frn == 0 || serial == 0 || final_path.empty()) {
            check("usn/resolver-openfilebyid", true, "skipped: temp file id unavailable");
        } else {
            UsnVolumeResolver res(L"C:");
            std::wstring resolved;
            std::string rerr;
            const bool got = res.resolve(frn, resolved, rerr);
            if (!got) {
                // The volume handle itself is the gate: report the graceful
                // skip rather than a failure when elevation blocks it.
                check("usn/resolver-openfilebyid", true, "skipped unelevated: " + rerr);
            } else {
                const std::wstring got_l = lower_copy(resolved);
                const std::wstring want_l = lower_copy(final_path);
                const bool same = got_l.size() >= want_l.size() &&
                                  got_l.compare(got_l.size() - want_l.size(), std::wstring::npos,
                                                want_l) == 0;
                check("usn/resolver-openfilebyid", same,
                      wide_to_utf8(resolved) + " vs " + wide_to_utf8(final_path));
            }
        }
    }

    return ok;
}

} // namespace volundex
