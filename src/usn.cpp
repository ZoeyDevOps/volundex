// Volundex - USN change journal reader and incremental tree refresh.
// SPDX-License-Identifier: Apache-2.0
//
// See usn.h for the parts. Everything here reads: the journal through
// FSCTL_QUERY_USN_JOURNAL / FSCTL_READ_USN_JOURNAL, and names, sizes and dates
// through ordinary attribute handles. The tests work on real folders, and on the
// real journal where Windows allows it, because made-up records can only confirm
// what their author believed.
#include "usn.h"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace volundex {
// tree.cpp: which name of a file carries its bytes.
uint32_t hardlink_owner(const Tree& t, const std::vector<uint32_t>& names);

namespace {

static_assert(kUsnDataOverwrite == USN_REASON_DATA_OVERWRITE && kUsnDataExtend == USN_REASON_DATA_EXTEND &&
              kUsnDataTruncation == USN_REASON_DATA_TRUNCATION && kUsnFileCreate == USN_REASON_FILE_CREATE &&
              kUsnFileDelete == USN_REASON_FILE_DELETE && kUsnRenameOld == USN_REASON_RENAME_OLD_NAME &&
              kUsnRenameNew == USN_REASON_RENAME_NEW_NAME && kUsnBasicInfo == USN_REASON_BASIC_INFO_CHANGE &&
              kUsnHardLink == USN_REASON_HARD_LINK_CHANGE && kUsnCompression == USN_REASON_COMPRESSION_CHANGE &&
              kUsnEncryption == USN_REASON_ENCRYPTION_CHANGE && kUsnReparsePoint == USN_REASON_REPARSE_POINT_CHANGE &&
              kUsnClose == USN_REASON_CLOSE, "the values in usn.h must be those of winioctl.h");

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

// ------------------------------------------------------------ volume reads
bool usn_query(const std::wstring& volume_path, UsnJournalInfo& info,
               uint32_t& volume_serial, std::string& err) {
    std::wstring dev;
    if (!volume_device_path(volume_path, dev)) {
        err = "not a volume path: " + wide_to_utf8(volume_path);
        return false;
    }
    // Asked through the top folder of the drive: that works for every user. A
    // handle on the volume itself answers only to an administrator, and one
    // opened without any access right does not answer at all.
    HandleGuard h;
    h.h = CreateFileW(drive_root(dev).c_str(), FILE_READ_ATTRIBUTES,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h.h == INVALID_HANDLE_VALUE) {
        err = "cannot open " + wide_to_utf8(drive_root(dev)) + ": " + win32_msg(GetLastError());
        return false;
    }
    USN_JOURNAL_DATA jd{};
    DWORD got = 0;
    if (!DeviceIoControl(h.h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof jd, &got, nullptr)) {
        const DWORD e = GetLastError();
        err = e == ERROR_JOURNAL_NOT_ACTIVE ? "this drive has no change journal; create one with `fsutil usn createjournal`"
                                            : "asking for the change journal failed: " + win32_msg(e);
        return false;
    }
    info.journal_id = jd.UsnJournalID;
    info.first_usn = jd.FirstUsn;
    info.next_usn = jd.NextUsn;
    volume_serial = volume_serial_of(dev);
    return true;
}

namespace {

// READ_USN_JOURNAL_DATA_V0. That name is missing in one of the Windows headers we
// build with, and the shorter name means a larger structure in another. Windows
// answers this one with version 2 records: 64-bit file ids, as NTFS has them.
struct JournalRequest {
    int64_t  start_usn = 0;
    uint32_t reason_mask = 0;
    uint32_t only_on_close = 0;
    uint64_t timeout = 0;
    uint64_t bytes_to_wait_for = 0;
    uint64_t journal_id = 0;
};
static_assert(sizeof(JournalRequest) == 40, "the layout Windows expects");

// Reads from `start` to the end of the journal. `code` is FSCTL_READ_USN_JOURNAL,
// or in a test its counterpart that needs no administrator and hides the names.
bool read_records(HANDLE h, DWORD code, const USN_JOURNAL_DATA& jd, uint64_t start,
                  std::vector<UsnRecord>& out, UsnReadStats& st, std::string& err) {
    std::vector<unsigned long long> buf((1u << 20) / sizeof(unsigned long long));   // 8-byte aligned
    for (;;) {
        JournalRequest ask;
        ask.start_usn = (int64_t)start;
        ask.reason_mask = 0xFFFFFFFFu;         // every reason; the decoder filters
        ask.journal_id = jd.UsnJournalID;      // without it Windows refuses the call
        DWORD returned = 0;
        if (!DeviceIoControl(h, code, &ask, sizeof ask, buf.data(),
                             (DWORD)(buf.size() * sizeof buf[0]), &returned, nullptr)) {
            const DWORD e = GetLastError();
            err = e == ERROR_JOURNAL_ENTRY_DELETED
                      ? std::string("changes have been lost from the journal; run a full scan")
                      : "reading the change journal failed: " + win32_msg(e);
            return false;
        }
        ++st.buffers_read;
        st.bytes_read += returned;
        UsnReadStatsLite lite;
        std::vector<UsnRecord> chunk;
        if (!usn_decode_buffer(buf.data(), returned, chunk, lite, err)) return false;
        st.records_decoded += lite.records_decoded;
        st.records_kept += lite.records_kept;
        st.records_skipped += lite.records_skipped;
        st.records_partial += lite.records_partial;
        st.next_usn = lite.next_usn;
        out.insert(out.end(), std::make_move_iterator(chunk.begin()), std::make_move_iterator(chunk.end()));
        if (returned <= 8 || st.next_usn >= (int64_t)jd.NextUsn) return true;
        if (st.next_usn <= (int64_t)start) {
            err = "journal read made no progress; refusing to loop";
            return false;
        }
        start = (uint64_t)st.next_usn;
    }
}

} // namespace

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

    return read_records(h.h, FSCTL_READ_USN_JOURNAL, jd, stored.next_usn, out, st, err);
}

// --------------------------------------------------------- the disk as it is
UsnDisk::UsnDisk(const std::wstring& any_path) {
    const std::wstring top = drive_root(any_path);
    if (top.empty()) return;
    drive_ = top.substr(0, 2);
    HANDLE h = CreateFileW(top.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) volume_ = (void*)h;
    DWORD per = 0, bytes = 0, unused = 0, all = 0;
    if (GetDiskFreeSpaceW(top.c_str(), &per, &bytes, &unused, &all) && per != 0 && bytes != 0)
        cluster_ = (uint64_t)per * bytes;
}

UsnDisk::~UsnDisk() {
    if (volume_) CloseHandle((HANDLE)volume_);
}

namespace {

// Windows reports a file that is gone in more than one way; every other error
// means "there may be something, but it cannot be read".
UsnFound not_opened(DWORD e) {
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_PARAMETER ||
                   e == ERROR_DELETE_PENDING
               ? UsnFound::no
               : UsnFound::unreadable;
}

// "C:\a" -> "\\?\C:\a": no length limit, and names are taken literally.
std::wstring long_path(const std::wstring& p) {
    return p.compare(0, 4, L"\\\\?\\") == 0 ? p : L"\\\\?\\" + p;
}

std::wstring joined(const std::wstring& dir, const std::wstring& name) {
    return !dir.empty() && dir.back() == L'\\' ? dir + name : dir + L'\\' + name;
}

uint16_t node_flags(uint32_t attributes) {
    uint16_t f = 0;
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) f |= NF_DIR;
    if (attributes & FILE_ATTRIBUTE_HIDDEN) f |= NF_HIDDEN;
    if (attributes & FILE_ATTRIBUTE_SYSTEM) f |= NF_SYSTEM;
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) f |= NF_REPARSE;
    if (attributes & FILE_ATTRIBUTE_COMPRESSED) f |= NF_COMPRESSED;
    if (attributes & FILE_ATTRIBUTE_SPARSE_FILE) f |= NF_SPARSE;
    if (attributes & (FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) f |= NF_CLOUD;
    return f;
}
constexpr uint16_t kNodeFlagsFromDisk = NF_DIR | NF_HIDDEN | NF_SYSTEM | NF_REPARSE | NF_COMPRESSED |
                                        NF_SPARSE | NF_CLOUD;

} // namespace

UsnFound UsnDisk::path_of(uint64_t file_id, std::wstring& path) const {
    path.clear();
    if (!volume_) return UsnFound::unreadable;
    FILE_ID_DESCRIPTOR fd{};
    fd.dwSize = sizeof fd;
    fd.Type = FileIdType;
    fd.FileId.QuadPart = (LONGLONG)file_id;   // with its sequence number: a reused record is another file
    HandleGuard f;
    // Without FILE_FLAG_BACKUP_SEMANTICS Windows opens no folders.
    f.h = OpenFileById((HANDLE)volume_, &fd, FILE_READ_ATTRIBUTES,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    if (f.h == INVALID_HANDLE_VALUE) return not_opened(GetLastError());
    std::wstring buf(1024, L'\0');
    for (;;) {
        const DWORD n = GetFinalPathNameByHandleW(f.h, buf.data(), (DWORD)buf.size(),
                                                  FILE_NAME_NORMALIZED | VOLUME_NAME_NONE);
        if (n == 0) return not_opened(GetLastError());
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize((size_t)n + 1);
    }
    path = drive_ + buf;   // "\a\b" without the volume
    return UsnFound::yes;
}

UsnFound UsnDisk::look(const std::wstring& path, UsnDiskItem& out) const {
    out = UsnDiskItem{};
    const std::wstring p = long_path(path);
    // The folder entry gives the spelling, and it can be read even for a file
    // that is locked. Its size can be old, so an open file's own data wins.
    WIN32_FIND_DATAW fd{};
    const HANDLE find = FindFirstFileExW(p.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) return not_opened(GetLastError());
    FindClose(find);
    auto unix_time = [](const FILETIME& t) {
        return filetime_to_unix(((int64_t)t.dwHighDateTime << 32) | t.dwLowDateTime);
    };
    out.name = fd.cFileName;
    out.attributes = fd.dwFileAttributes;
    out.size = out.dir() ? 0 : ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
    out.alloc = (out.size + cluster_ - 1) / cluster_ * cluster_;
    out.mtime = unix_time(fd.ftLastWriteTime);
    out.ctime = unix_time(fd.ftCreationTime);
    HandleGuard f;
    f.h = CreateFileW(p.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (f.h == INVALID_HANDLE_VALUE) return UsnFound::yes;
    FILE_STANDARD_INFO si{};
    BY_HANDLE_FILE_INFORMATION bi{};
    if (GetFileInformationByHandleEx(f.h, FileStandardInfo, &si, sizeof si) &&
        GetFileInformationByHandle(f.h, &bi)) {
        out.attributes = bi.dwFileAttributes;
        out.links = std::max<DWORD>(1, bi.nNumberOfLinks);
        out.file_id = ((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
        out.mtime = unix_time(bi.ftLastWriteTime);
        out.ctime = unix_time(bi.ftCreationTime);
        if (!out.dir()) {
            out.size = (uint64_t)std::max<LONGLONG>(0, si.EndOfFile.QuadPart);
            out.alloc = (uint64_t)std::max<LONGLONG>(0, si.AllocationSize.QuadPart);
        }
    }
    // Clusters are whole; anything else is a small file kept in its MFT record,
    // which takes no space of its own.
    if (out.dir() || out.alloc % cluster_ != 0) out.alloc = 0;
    return UsnFound::yes;
}

bool UsnDisk::names_of(const std::wstring& path, std::vector<std::wstring>& out) const {
    out.clear();
    std::wstring buf(1024, L'\0');
    HANDLE h = INVALID_HANDLE_VALUE;
    for (;;) {
        DWORD n = (DWORD)buf.size();
        const bool ok = h == INVALID_HANDLE_VALUE
                            ? (h = FindFirstFileNameW(long_path(path).c_str(), 0, &n, buf.data())) != INVALID_HANDLE_VALUE
                            : FindNextFileNameW(h, &n, buf.data()) != 0;
        if (ok) {
            out.push_back(drive_ + buf.c_str());
            continue;
        }
        const DWORD e = GetLastError();
        if (e == ERROR_MORE_DATA && n > buf.size()) {
            buf.resize(n);
            continue;
        }
        if (h != INVALID_HANDLE_VALUE) FindClose(h);
        return e == ERROR_HANDLE_EOF && !out.empty();
    }
}

bool usn_enable_backup_right() {
    HandleGuard token;
    HANDLE raw = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &raw)) return false;
    token.h = raw;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (!LookupPrivilegeValueW(nullptr, SE_BACKUP_NAME, &tp.Privileges[0].Luid)) return false;
    return AdjustTokenPrivileges(token.h, FALSE, &tp, 0, nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
}

// ------------------------------------------------------------------- apply
namespace {

struct Apply {
    Tree& t;
    const UsnDisk& disk;
    UsnApplyStats& st;
    std::unordered_map<uint32_t, std::vector<uint32_t>> children;   // removed ones stay in, see `gone`
    std::vector<uint8_t> gone;                                      // per node
    std::vector<uint32_t> look_again;    // files that have, or can have, several names
    std::unordered_set<uint64_t> settled;   // files with several names that are done
    std::unordered_multimap<std::wstring, uint32_t> index;   // the children of index_dir by name
    uint32_t index_dir = Node::kNoNode;
    size_t old_nodes = 0;
    bool changed = false;

    Apply(Tree& tree, const UsnDisk& d, UsnApplyStats& stats) : t(tree), disk(d), st(stats) {
        old_nodes = t.nodes.size();
        gone.assign(old_nodes, 0);
        for (size_t i = 1; i < old_nodes; ++i) children[t.nodes[i].parent].push_back((uint32_t)i);
    }

    bool same_name(uint32_t id, const std::wstring& low) const {
        const Node& n = t.nodes[id];
        if (n.name_len != low.size() || n.name_off > t.names.size() || low.size() > t.names.size() - n.name_off)
            return false;
        for (size_t i = 0; i < low.size(); ++i)
            if ((wchar_t)towlower(t.names[n.name_off + i]) != low[i]) return false;
        return true;
    }

    // Children of `dir` with this name, whatever the case of the letters: a
    // folder can be case-sensitive, so there can be more than one.
    std::vector<uint32_t> named(uint32_t dir, const std::wstring& low) const {
        std::vector<uint32_t> out;
        if (dir == index_dir) {
            const auto range = index.equal_range(low);
            for (auto i = range.first; i != range.second; ++i)
                if (!gone[i->second]) out.push_back(i->second);
            return out;
        }
        const auto it = children.find(dir);
        if (it == children.end()) return out;
        for (uint32_t c : it->second)
            if (!gone[c] && same_name(c, low)) out.push_back(c);
        return out;
    }

    // Many changes in one big folder: look names up instead of comparing them all.
    void index_folder(uint32_t dir) {
        index.clear();
        index_dir = dir;
        const auto it = children.find(dir);
        if (it == children.end()) return;
        for (uint32_t c : it->second)
            if (!gone[c]) index.emplace(lowered(t.name_of(c)), c);
    }

    uint32_t find(const std::wstring& path) const {
        const std::vector<std::wstring> want = path_components(path);
        const std::vector<std::wstring> top = path_components(t.name_of(t.root));
        if (want.size() < top.size() || !std::equal(top.begin(), top.end(), want.begin())) return Node::kNoNode;
        uint32_t cur = t.root;
        for (size_t i = top.size(); i < want.size(); ++i) {
            const std::vector<uint32_t> hit = named(cur, want[i]);
            if (hit.empty()) return Node::kNoNode;
            cur = hit.front();
        }
        return cur;
    }

    void remove(uint32_t id) {
        std::vector<uint32_t> stack{id};
        while (!stack.empty()) {
            const uint32_t cur = stack.back();
            stack.pop_back();
            gone[cur] = 1;
            const auto it = children.find(cur);
            if (it != children.end()) stack.insert(stack.end(), it->second.begin(), it->second.end());
        }
        changed = true;
    }

    uint32_t add(uint32_t parent, const std::wstring& name, uint16_t flags) {
        const uint32_t id = t.add_node(parent, name.c_str(), name.size(), flags);
        gone.resize(t.nodes.size(), 0);
        children[parent].push_back(id);
        if (parent == index_dir) index.emplace(lowered(name), id);
        changed = true;
        return id;
    }

    void take(uint32_t id, const UsnDiskItem& d) {
        Node& n = t.nodes[id];
        n.flags = (uint16_t)((n.flags & ~kNodeFlagsFromDisk) | node_flags(d.attributes));
        n.mtime = d.mtime;
        n.ctime = d.ctime;
        n.link_count = (uint16_t)std::min<uint32_t>(65535u, d.links);
        if (!d.dir()) {
            n.size = d.size;
            n.alloc = d.alloc;
            n.slack = d.alloc > d.size ? d.alloc - d.size : 0;
            // Known only to a full scan of the file system.
            n.comp_logical = n.comp_alloc = n.comp_stored = 0;
        }
        changed = true;
    }

    void rename(uint32_t id, const std::wstring& name) {
        if (t.name_of(id) == name) return;
        t.nodes[id].name_off = (uint32_t)t.names.size();
        t.nodes[id].name_len = (uint32_t)name.size();
        t.names.append(name);
        changed = true;
    }

    // Adds a folder with everything in it.
    void read_folder(uint32_t parent, const std::wstring& path, const UsnDiskItem& d) {
        const uint32_t id = add(parent, d.name, NF_DIR);
        take(id, d);
        if (d.attributes & FILE_ATTRIBUTE_REPARSE_POINT) return;   // a link: a scan does not follow it either
        ScanOptions o;
        o.path = path;
        o.engine = "walk";
        Tree sub;
        ScanStats ss;
        std::string err;
        if (!scan_walk(o, sub, ss, err)) {
            ++st.unreadable;
            ++t.nodes[id].errors;
            return;
        }
        std::vector<uint32_t> to(sub.nodes.size(), id);
        for (size_t i = 0; i < sub.nodes.size(); ++i) {
            const Node& n = sub.nodes[i];
            st.unreadable += n.errors;
            if (i == sub.root) {
                t.nodes[id].errors = n.errors;
                continue;
            }
            const uint32_t c = add(to[n.parent], sub.name_of((uint32_t)i), n.flags);
            to[i] = c;
            Node& m = t.nodes[c];
            m.size = n.size;
            m.alloc = n.alloc;
            m.mtime = n.mtime;
            m.ctime = n.ctime;
            m.errors = n.errors;
            if (!n.is_dir()) look_again.push_back(c);
        }
    }

    // The bytes of a file belong to one of its names, the rest weigh nothing.
    // Only when every folder is done: a name can still come or go before that.
    void settle_names(uint32_t id, const std::wstring& path) {
        UsnDiskItem d;
        if (gone[id] || disk.look(path, d) != UsnFound::yes || d.dir()) return;
        take(id, d);
        if (d.links < 2) {
            t.nodes[id].flags = (uint16_t)(t.nodes[id].flags & ~NF_HARDLINK);
            return;
        }
        if (d.file_id != 0 && !settled.insert(d.file_id).second) return;
        std::vector<std::wstring> paths;
        std::vector<uint32_t> ids;
        if (!disk.names_of(path, paths)) {
            ++st.unreadable;
            return;
        }
        for (const std::wstring& p : paths) {
            const uint32_t n = find(p);
            if (n != Node::kNoNode && !t.nodes[n].is_dir()) ids.push_back(n);
        }
        const uint32_t owner = hardlink_owner(t, ids);
        for (uint32_t n : ids) {
            take(n, d);
            if (n == owner) {
                t.nodes[n].flags = (uint16_t)(t.nodes[n].flags & ~NF_HARDLINK);
            } else {
                t.nodes[n].flags |= NF_HARDLINK;
                t.nodes[n].size = t.nodes[n].alloc = t.nodes[n].slack = 0;
            }
        }
    }

    // One changed name in a folder.
    void slot(uint32_t dir, const std::wstring& dir_path, const std::wstring& name, uint32_t reasons) {
        const std::wstring low = lowered(name);
        const std::wstring path = joined(dir_path, name);
        const std::vector<uint32_t> had = named(dir, low);
        UsnDiskItem d;
        UsnFound f = disk.look(path, d);
        if (f == UsnFound::yes && lowered(d.name) != low) f = UsnFound::no;   // the short (8.3) name of another file
        if (f == UsnFound::unreadable) {
            ++st.unreadable;
            return;
        }
        if (f == UsnFound::no) {
            for (uint32_t id : had) remove(id);
            st.deleted += had.size();
            return;
        }
        // A folder with a new identity can have the name of an old one.
        const bool replaced = (reasons & (kUsnFileCreate | kUsnFileDelete | kUsnRenameOld | kUsnRenameNew)) != 0;
        if (had.size() == 1 && t.nodes[had[0]].is_dir() == d.dir() && !(d.dir() && replaced)) {
            const uint32_t id = had[0];
            rename(id, d.name);
            take(id, d);
            if (d.dir()) return;
            ++st.measured;
            if (d.links > 1 || (t.nodes[id].flags & NF_HARDLINK)) look_again.push_back(id);
            return;
        }
        for (uint32_t id : had) remove(id);
        if (had.empty()) ++st.created;
        else ++st.measured;
        if (d.dir()) {
            read_folder(dir, path, d);
            return;
        }
        const uint32_t id = add(dir, d.name, 0);
        take(id, d);
        if (d.links > 1) look_again.push_back(id);
    }

    // Two names that differ only in the case of the letters: read the folder again.
    bool ambiguous(uint32_t dir, const std::vector<std::pair<std::wstring, uint32_t>>& names) const {
        for (const auto& n : names)
            if (named(dir, lowered(n.first)).size() > 1) return true;
        return false;
    }

    void finish() {
        if (!changed) return;
        // Parents before their children, which is what aggregate() needs; the
        // removed nodes and their names stay behind.
        std::vector<Node> keep;
        std::wstring names;
        std::vector<std::pair<uint32_t, uint32_t>> stack{{t.root, 0}};   // old id, new parent
        keep.reserve(t.nodes.size());
        names.reserve(t.names.size());
        while (!stack.empty()) {
            const auto [old, parent] = stack.back();
            stack.pop_back();
            const uint32_t now = (uint32_t)keep.size();
            Node n = t.nodes[old];
            n.parent = parent;
            n.depth = now == 0 ? (uint16_t)0 : (uint16_t)std::min<unsigned>(65535u, keep[parent].depth + 1u);
            const uint32_t off = n.name_off;
            n.name_off = (uint32_t)names.size();
            if (off <= t.names.size() && n.name_len <= t.names.size() - off) names.append(t.names, off, n.name_len);
            else n.name_len = 0;
            keep.push_back(n);
            const auto it = children.find(old);
            if (it == children.end()) continue;
            for (size_t k = it->second.size(); k-- > 0;)
                if (!gone[it->second[k]]) stack.push_back({it->second[k], now});
        }
        t.nodes = std::move(keep);
        t.names = std::move(names);
        t.root = 0;
        t.links.clear();   // node numbers of the scan; a saved scan has none
        Node& top = t.nodes[0];
        top.size = top.alloc = top.files = top.dirs = 0;
        t.aggregate();
    }
};

} // namespace

bool usn_apply(Tree& t, const std::vector<UsnRecord>& records, const UsnDisk& disk, UsnApplyStats& st) {
    st = UsnApplyStats{};
    if (t.nodes.empty()) return false;
    st.records_seen = records.size();
    if (records.empty()) return true;

    // Which names changed, per folder, with everything that happened to them.
    std::unordered_map<uint64_t, std::unordered_map<std::wstring, uint32_t>> by_folder;
    std::vector<uint64_t> linked;
    for (const UsnRecord& r : records) {
        if (!r.name.empty()) by_folder[r.parent_id][r.name] |= r.reason;
        if (r.reason & kUsnHardLink) linked.push_back(r.file_id);
    }
    std::sort(linked.begin(), linked.end());
    linked.erase(std::unique(linked.begin(), linked.end()), linked.end());

    struct Folder {
        size_t depth;
        std::wstring path;
        std::vector<std::pair<std::wstring, uint32_t>> names;
    };
    std::vector<Folder> folders;
    folders.reserve(by_folder.size());
    for (auto& kv : by_folder) {
        Folder f;
        const UsnFound found = disk.path_of(kv.first, f.path);
        if (found == UsnFound::no) continue;   // deleted: the folder above has the record of that
        if (found == UsnFound::unreadable) {
            st.unreadable += kv.second.size();
            continue;
        }
        f.depth = path_components(f.path).size();
        f.names.assign(kv.second.begin(), kv.second.end());
        std::sort(f.names.begin(), f.names.end());
        folders.push_back(std::move(f));
    }
    // From the top down: a new folder is read with everything in it, so what
    // changed below it needs no second look.
    std::sort(folders.begin(), folders.end(), [](const Folder& a, const Folder& b) {
        return a.depth != b.depth ? a.depth < b.depth : a.path < b.path;
    });

    Apply ap(t, disk, st);
    for (const Folder& f : folders) {
        const uint32_t dir = ap.find(f.path);
        if (dir == Node::kNoNode || !t.nodes[dir].is_dir()) {
            st.outside += f.names.size();
            continue;
        }
        if (dir >= ap.old_nodes) continue;
        if (f.names.size() > 8) ap.index_folder(dir);
        UsnDiskItem own;
        const bool seen = disk.look(f.path, own) == UsnFound::yes;
        if (seen && dir != t.root && ap.ambiguous(dir, f.names)) {
            const uint32_t above = t.nodes[dir].parent;
            ap.remove(dir);
            ap.read_folder(above, f.path, own);
            ++st.measured;
            continue;
        }
        for (const auto& n : f.names) ap.slot(dir, f.path, n.first, n.second);
        // The folder's own date changes with its contents; the journal does not say so.
        if (seen && dir != t.root) ap.take(dir, own);
    }
    // A name that disappeared can have carried the bytes of a file that has others.
    for (uint64_t id : linked) {
        std::wstring path;
        const UsnFound found = disk.path_of(id, path);
        if (found == UsnFound::unreadable) ++st.unreadable;
        if (found != UsnFound::yes) continue;
        const uint32_t n = ap.find(path);
        if (n != Node::kNoNode && !t.nodes[n].is_dir()) ap.settle_names(n, path);
    }
    for (size_t i = 0; i < ap.look_again.size(); ++i)
        ap.settle_names(ap.look_again[i], utf8_to_wide(t.path_of(ap.look_again[i])));
    ap.finish();
    return true;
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
    const size_t len = 60 + name_bytes;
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
    const uint16_t nlen = (uint16_t)name_bytes, noff = (uint16_t)60;
    std::memcpy(p + 56, &nlen, 2);
    std::memcpy(p + 58, &noff, 2);
    std::memcpy(p + 60, name.c_str(), name.size() * 2);   // NUL already zeroed
}

std::string usn_buffer(int64_t next_usn, const std::string& records) {
    std::string out(8, '\0');
    std::memcpy(&out[0], &next_usn, 8);
    out += records;
    return out;
}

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
        append_record(recs, 0x10, 5, 0x501, 0x00000400 /* extended attributes only */, 0x20, L"ea.txt");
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
              out.size() == 2 && out[0].file_id == 0x11 && out[0].parent_id == 0x100 &&
                  out[0].name == L"c.bin" && (out[0].reason & kUsnFileCreate) != 0 &&
                  (out[0].reason & kUsnClose) != 0 && out[1].name == L"alpha.txt" &&
                  out[1].file_id == 0x101 && (out[1].reason & kUsnClose) == 0);
    }
    {
        // RecordLength 68 (name "abc"): the second record must still decode,
        // which is what proves the 8-byte round-up of a non-aligned length.
        std::string recs;
        append_record(recs, 0x1, 5, 1, kUsnFileCreate | kUsnClose, 0, L"abc");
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
        check("usn/verdict-new-journal", usn_checkpoint_verdict(UsnCheckpoint{0xABCDEF01, 0, 0x1234ABCD}, 0x1234ABCD,
                                                                UsnJournalInfo{0xABCDEF01, 0, 500}) == UsnRefresh::apply);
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

    // ------------------------------------------------------- applying changes
    // Every case works on a real folder: scan it, change it, apply the records,
    // and compare the result with a new scan of the same folder.
    {
        TempDir td;
        if (!td.ok) {
            check("usn/temp-folder", false, "cannot create a folder in the temp folder");
            return false;
        }
        std::wstring root = td.path;
        {
            wchar_t full[MAX_PATH + 1] = {0};   // %TEMP% can hold a short (8.3) name
            const DWORD n = GetLongPathNameW(root.c_str(), full, MAX_PATH);
            if (n != 0 && n <= MAX_PATH) root.assign(full, n);
        }
        const UsnDisk disk(root);
        const auto in = [&](const wchar_t* leaf) { return *leaf ? root + L"\\" + leaf : root; };
        const auto id_of = [&](const wchar_t* leaf) {
            UsnDiskItem d;
            return disk.look(in(leaf), d) == UsnFound::yes ? d.file_id : 0;
        };
        const auto folder = [&](const wchar_t* leaf) { return CreateDirectoryW(in(leaf).c_str(), nullptr) != 0; };
        const auto file = [&](const wchar_t* leaf, size_t bytes) { return write_bytes(in(leaf), bytes); };
        const auto move = [&](const wchar_t* a, const wchar_t* b) { return MoveFileW(in(a).c_str(), in(b).c_str()) != 0; };
        const auto link = [&](const wchar_t* name, const wchar_t* of) {
            return CreateHardLinkW(in(name).c_str(), in(of).c_str(), nullptr) != 0;
        };
        const auto scan = [&](Tree& t) {
            ScanOptions o;
            o.path = root;
            o.engine = "walk";
            o.threads = 2;
            ScanStats ss;
            std::string err;
            t.clear();
            if (!scan_walk(o, t, ss, err)) return false;
            t.names.append(root);   // the engine leaves the name of the top folder to its caller
            t.nodes[0].name_off = (uint32_t)(t.names.size() - root.size());
            t.nodes[0].name_len = (uint32_t)root.size();
            t.nodes[0].flags |= NF_DIR;
            Node& r = t.nodes[0];
            r.size = r.alloc = r.files = r.dirs = 0;
            t.aggregate();
            return true;
        };
        const auto rows = [](const Tree& t) {
            std::vector<std::string> v;
            for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                const Node& n = t.nodes[i];
                std::string at = t.path_of(i);
                v.push_back(at + (n.is_dir() ? " folder " : " file ") + std::to_string(n.size) + "/" +
                            std::to_string(n.files) + "/" + std::to_string(n.dirs) + "/" + std::to_string(n.depth) +
                            ((n.flags & NF_HARDLINK) ? " extra name" : "") + (i ? " " + std::to_string(n.mtime) : ""));
            }
            std::sort(v.begin(), v.end());
            return v;
        };
        const auto same_as_new_scan = [&](const char* name, const Tree& t, const UsnApplyStats& st) {
            Tree now;
            const bool scanned = scan(now);
            const auto want = rows(now), got = rows(t);
            std::string first;
            for (const std::string& r : want)
                if (first.empty() && !std::binary_search(got.begin(), got.end(), r)) first = "missing: " + r;
            for (const std::string& r : got)
                if (first.empty() && !std::binary_search(want.begin(), want.end(), r)) first = "too much: " + r;
            check(name, scanned && want == got,
                  first.empty() ? fmt("%llu added, %llu removed, %llu measured", (unsigned long long)st.created,
                                      (unsigned long long)st.deleted, (unsigned long long)st.measured)
                                : first);
        };
        const auto rec = [](uint64_t parent, const wchar_t* name, uint32_t reason, uint64_t id = 0) {
            UsnRecord r;
            r.parent_id = parent;
            r.file_id = id;
            r.reason = reason | kUsnClose;
            r.name = name;
            return r;
        };
        std::vector<UsnRecord> recs;
        UsnApplyStats st;
        Tree t;
        bool made = true;

        // ---- files
        made = folder(L"a") && folder(L"b") && file(L"a\\stays.bin", 9000) && file(L"a\\grows.bin", 5000) &&
               file(L"a\\shrinks.bin", 50000) && file(L"a\\goes.bin", 7000) && file(L"a\\Old Name.bin", 6000) &&
               file(L"a\\moves.bin", 8000) && scan(t);
        const uint64_t a = id_of(L"a"), b = id_of(L"b"), top = id_of(L"");
        made = made && a && b && top && file(L"a\\new.bin", 12345) && file(L"a\\grows.bin", 70000) &&
               file(L"a\\shrinks.bin", 10) && DeleteFileW(in(L"a\\goes.bin").c_str()) &&
               move(L"a\\Old Name.bin", L"a\\old name.bin") && move(L"a\\moves.bin", L"b\\moved.bin");
        recs = {rec(a, L"new.bin", kUsnFileCreate | kUsnDataExtend), rec(a, L"grows.bin", kUsnDataExtend),
                rec(a, L"shrinks.bin", kUsnDataTruncation), rec(a, L"goes.bin", kUsnFileDelete),
                rec(a, L"Old Name.bin", kUsnRenameOld), rec(a, L"old name.bin", kUsnRenameNew),
                rec(a, L"moves.bin", kUsnRenameOld), rec(b, L"moved.bin", kUsnRenameNew)};
        made = made && usn_apply(t, recs, disk, st);
        check("usn/files-prepared", made);
        same_as_new_scan("usn/files", t, st);
        check("usn/files-counted", st.created == 2 && st.deleted == 2 && st.unreadable == 0 && st.outside == 0,
              fmt("added=%llu removed=%llu", (unsigned long long)st.created, (unsigned long long)st.deleted));
        std::reverse(recs.begin(), recs.end());
        made = usn_apply(t, recs, disk, st);
        same_as_new_scan("usn/again-in-another-order", t, st);
        check("usn/again-adds-nothing", made && st.created == 0 && st.deleted == 0);
        {
            const uint64_t before = t.nodes[0].size;
            made = usn_apply(t, {rec(a ^ (1ull << 60), L"goes.bin", kUsnFileDelete)}, disk, st);   // a folder that is gone
            check("usn/unknown-folder", made && st.outside == 0 && st.deleted == 0 && t.nodes[0].size == before);
            Tree part;
            part.names = root + L"\\b";
            part.nodes[0].name_len = (uint32_t)part.names.size();
            part.nodes[0].flags |= NF_DIR;
            made = usn_apply(part, recs, disk, st);
            check("usn/outside", made && st.outside == 7 && st.created == 1 && part.nodes.size() == 2,
                  fmt("outside=%llu added=%llu", (unsigned long long)st.outside, (unsigned long long)st.created));
            made = usn_apply(t, recs, UsnDisk(L"no drive"), st);
            check("usn/unreadable", made && st.unreadable == recs.size() && t.nodes[0].size == before);
        }

        // ---- folders: new, moved, replaced by another one of the same name, gone
        made = folder(L"tree") && folder(L"tree\\deep") && folder(L"tree\\deep\\er") && file(L"tree\\deep\\one.bin", 4100) &&
               file(L"tree\\deep\\er\\two.bin", 4200) && folder(L"swap") && file(L"swap\\before.bin", 4300) &&
               folder(L"gone") && file(L"gone\\three.bin", 4400) && scan(t);
        const uint64_t er = id_of(L"tree\\deep\\er"), tree = id_of(L"tree"), swap = id_of(L"swap"), gone = id_of(L"gone");
        made = made && move(L"tree\\deep", L"b\\Moved") && file(L"b\\Moved\\er\\late.bin", 4500) &&
               DeleteFileW(in(L"swap\\before.bin").c_str()) && RemoveDirectoryW(in(L"swap").c_str()) && folder(L"swap") &&
               file(L"swap\\after.bin", 4600) && DeleteFileW(in(L"gone\\three.bin").c_str()) &&
               RemoveDirectoryW(in(L"gone").c_str()) && folder(L"fresh") && folder(L"fresh\\sub") && file(L"fresh\\sub\\x.bin", 4700);
        const uint64_t fresh = id_of(L"fresh"), sub = id_of(L"fresh\\sub"), swap2 = id_of(L"swap");
        recs = {rec(tree, L"deep", kUsnRenameOld), rec(b, L"Moved", kUsnRenameNew), rec(er, L"late.bin", kUsnFileCreate),
                rec(swap, L"before.bin", kUsnFileDelete), rec(top, L"swap", kUsnFileDelete), rec(top, L"swap", kUsnFileCreate),
                rec(swap2, L"after.bin", kUsnFileCreate), rec(gone, L"three.bin", kUsnFileDelete),
                rec(top, L"gone", kUsnFileDelete), rec(top, L"fresh", kUsnFileCreate), rec(fresh, L"sub", kUsnFileCreate),
                rec(sub, L"x.bin", kUsnFileCreate)};
        made = made && usn_apply(t, recs, disk, st);
        check("usn/folders-prepared", made);
        same_as_new_scan("usn/folders", t, st);

        // ---- one file with several names
        made = file(L"b\\names.bin", 40000) && link(L"a\\names 1.bin", L"b\\names.bin") && folder(L"box") &&
               link(L"box\\names 2.bin", L"b\\names.bin") && scan(t);
        const uint64_t names = id_of(L"b\\names.bin"), box = id_of(L"box");
        const uint64_t whole = t.nodes[0].size;
        made = made && names && DeleteFileW(in(L"a\\names 1.bin").c_str()) && move(L"box", L"a\\box") &&
               link(L"a\\names 3.bin", L"b\\names.bin");
        recs = {rec(a, L"names 1.bin", kUsnHardLink, names), rec(top, L"box", kUsnRenameOld, box),
                rec(a, L"box", kUsnRenameNew, box), rec(a, L"names 3.bin", kUsnHardLink, names)};
        made = made && usn_apply(t, recs, disk, st);
        check("usn/names-prepared", made);
        same_as_new_scan("usn/names", t, st);
        check("usn/names-count-once", t.nodes[0].size == whole, fmt("%llu and %llu", (unsigned long long)t.nodes[0].size,
                                                                     (unsigned long long)whole));
        made = DeleteFileW(in(L"a\\names 3.bin").c_str()) && DeleteFileW(in(L"a\\box\\names 2.bin").c_str());
        recs = {rec(a, L"names 3.bin", kUsnHardLink, names), rec(box, L"names 2.bin", kUsnHardLink, names)};
        made = made && usn_apply(t, recs, disk, st);
        check("usn/names-last-prepared", made);
        same_as_new_scan("usn/names-last", t, st);

        // ---- many changes in one folder, which takes the way through the index
        made = scan(t);
        recs.clear();
        for (int i = 0; i < 40; ++i) {
            const std::wstring n = L"many " + std::to_wstring(i) + L".bin";
            made = made && file((L"b\\" + n).c_str(), 4096 + (size_t)i);
            recs.push_back(rec(b, n.c_str(), kUsnFileCreate));
        }
        made = made && usn_apply(t, recs, disk, st);
        same_as_new_scan("usn/many", t, st);
        check("usn/many-counted", made && st.created == 40);

        // ---- small files take no clusters, big ones do
        {
            UsnDiskItem d;
            made = file(L"b\\tiny.bin", 100) && disk.look(in(L"b\\TINY.bin"), d) == UsnFound::yes;
            check("usn/look", made && d.name == L"tiny.bin" && d.size == 100 && d.links == 1 && !d.dir(),
                  fmt("size=%llu alloc=%llu", (unsigned long long)d.size, (unsigned long long)d.alloc));
            check("usn/look-missing", disk.look(in(L"b\\nothing.bin"), d) == UsnFound::no &&
                                          disk.look(in(L"nowhere\\x.bin"), d) == UsnFound::no);
            std::wstring p;
            check("usn/path-of-folder", disk.path_of(b, p) == UsnFound::yes && lowered(p) == lowered(in(L"b")), wide_to_utf8(p));
            check("usn/path-of-gone", disk.path_of(gone, p) == UsnFound::no);
        }

        // ---- the same with what Windows itself writes in the journal
        UsnJournalInfo info;
        uint32_t serial = 0;
        std::string err;
        if (!usn_query(root, info, serial, err)) {
            check("usn/real-journal", true, "skipped: " + err);
        } else {
            struct Name { uint64_t id; std::wstring name; };
            std::vector<Name> known;   // this way to read the journal hides the names, so they are noted here
            const auto note = [&](const wchar_t* leaf) {
                const wchar_t* s = std::wcsrchr(leaf, L'\\');
                known.push_back({id_of(leaf), s ? s + 1 : leaf});
                return known.back().id != 0;
            };
            made = folder(L"j") && folder(L"j\\old") && folder(L"j\\to") && file(L"j\\old\\in.bin", 5100) &&
                   file(L"j\\grow.bin", 5200) && file(L"j\\cut.bin", 53000) && file(L"j\\del.bin", 5400) &&
                   file(L"j\\ren.bin", 5500) && file(L"j\\own.bin", 45000) && link(L"j\\to\\second.bin", L"j\\own.bin") && scan(t) &&
                   usn_query(root, info, serial, err);
            const uint64_t from = info.next_usn;
            made = made && note(L"j\\old") && note(L"j\\grow.bin") && note(L"j\\cut.bin") && note(L"j\\del.bin") &&
                   note(L"j\\ren.bin") && note(L"j\\own.bin") && note(L"j\\to\\second.bin") && file(L"j\\grow.bin", 95200) &&
                   file(L"j\\cut.bin", 30) && DeleteFileW(in(L"j\\del.bin").c_str()) && move(L"j\\ren.bin", L"j\\to\\renamed.bin") &&
                   note(L"j\\to\\renamed.bin") && move(L"j\\old", L"j\\to\\new place") && note(L"j\\to\\new place") &&
                   file(L"j\\to\\new place\\added.bin", 5600) && note(L"j\\to\\new place\\added.bin") && folder(L"j\\made") &&
                   note(L"j\\made") && file(L"j\\made\\x.bin", 5700) && note(L"j\\made\\x.bin") &&
                   DeleteFileW(in(L"j\\own.bin").c_str()) && link(L"j\\third.bin", L"j\\to\\second.bin") && note(L"j\\third.bin");
            check("usn/real-journal-prepared", made && usn_query(root, info, serial, err), err);
            HandleGuard h;
            h.h = CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            USN_JOURNAL_DATA jd{};
            jd.UsnJournalID = info.journal_id;
            jd.NextUsn = (USN)info.next_usn;
            std::vector<UsnRecord> raw;
            UsnReadStats rs;
            if (!read_records(h.h, FSCTL_READ_UNPRIVILEGED_USN_JOURNAL, jd, from, raw, rs, err)) {
                check("usn/real-journal", true, "skipped: " + err);
            } else {
                recs.clear();
                uint32_t seen = 0;
                for (const UsnRecord& r : raw)
                    for (const Name& k : known)
                        if (k.id == r.file_id) {
                            recs.push_back(r);
                            recs.back().name = k.name;
                            seen |= r.reason;
                        }
                const uint32_t want = kUsnFileCreate | kUsnFileDelete | kUsnRenameOld | kUsnRenameNew | kUsnDataExtend |
                                      kUsnDataTruncation | kUsnHardLink | kUsnClose;
                check("usn/real-journal-reasons", (seen & want) == want, fmt("0x%08x in %zu records", seen, recs.size()));
                made = usn_apply(t, recs, disk, st);
                same_as_new_scan("usn/real-journal", t, st);
            }
        }
    }
    return ok;
}

} // namespace volundex
