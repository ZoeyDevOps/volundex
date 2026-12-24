// Volundex - deleting: reading the disk, the open handles and the Recycle Bin
// SPDX-License-Identifier: Apache-2.0
//
// The only file in Volundex that removes something a scan showed. A permanent
// delete marks an open file for deletion, after checking on that same handle
// that it is the file the plan is about; things in a folder are opened through
// the handle of the folder. No function here deletes by path, and the release
// check (tools/check_delete_engine.py) fails when one appears.
#include "delete.h"
#include "ntfs.h"
#include "runsettings.h"

#include <windows.h>
#include <winternl.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winioctl.h>

#include <algorithm>
#include <condition_variable>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#ifndef FOFX_RECYCLEONDELETE
#define FOFX_RECYCLEONDELETE 0x00080000
#endif
#ifndef FOFX_EARLYFAILURE
#define FOFX_EARLYFAILURE 0x00100000
#endif

namespace volundex::del {
namespace {

// ------------------------------------------------------------ small helpers
class Handle {
public:
    Handle() = default;
    explicit Handle(HANDLE h) : h_(h == INVALID_HANDLE_VALUE ? nullptr : h) {}
    Handle(Handle&& o) noexcept : h_(o.h_) { o.h_ = nullptr; }
    Handle& operator=(Handle&& o) noexcept {
        if (this != &o) { close(); h_ = o.h_; o.h_ = nullptr; }
        return *this;
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { close(); }
    void close() { if (h_) CloseHandle(h_); h_ = nullptr; }
    HANDLE get() const { return h_; }
    explicit operator bool() const { return h_ != nullptr; }
private:
    HANDLE h_ = nullptr;
};

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr ACCESS_MASK kLook = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
constexpr NTSTATUS kNoMoreFiles = (NTSTATUS)0x80000006L;
constexpr NTSTATUS kNoSuchFile = (NTSTATUS)0xC000000FL;

typedef NTSTATUS(NTAPI* CreateFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
                                  ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef NTSTATUS(NTAPI* ListFn)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
typedef ULONG(NTAPI* DosErrorFn)(NTSTATUS);
struct Nt {
    CreateFn create = nullptr;
    ListFn list = nullptr;
    DosErrorFn dos_error = nullptr;
    Nt() {
        if (HMODULE m = GetModuleHandleW(L"ntdll.dll")) {
            create = (CreateFn)(void*)GetProcAddress(m, "NtCreateFile");
            list = (ListFn)(void*)GetProcAddress(m, "NtQueryDirectoryFile");
            dos_error = (DosErrorFn)(void*)GetProcAddress(m, "RtlNtStatusToDosError");
        }
    }
    bool ok() const { return create && list && dos_error; }
};
const Nt& nt() {
    static const Nt n;
    return n;
}

std::wstring extended(const std::wstring& p) { return L"\\\\?\\" + p; }

int64_t ticks(const FILETIME& f) { return (int64_t)(((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime); }
// The scan keeps whole seconds; this is how both scan engines get to them.
int64_t seconds(int64_t t) { return t <= 0 ? 0 : (t - 116444736000000000LL) / 10000000LL; }

// Something in the folder that `dir` has open, by its name in there.
Handle open_in(HANDLE dir, const std::wstring& name, ACCESS_MASK access, DWORD& err) {
    UNICODE_STRING u{};
    u.Buffer = const_cast<PWSTR>(name.c_str());
    u.Length = u.MaximumLength = (USHORT)(name.size() * sizeof(wchar_t));
    OBJECT_ATTRIBUTES o{};
    o.Length = sizeof o;
    o.RootDirectory = dir;
    o.ObjectName = &u;
    IO_STATUS_BLOCK io{};
    HANDLE h = nullptr;
    // Open the entry itself (a link, not what it points to), for backup intent
    // (folders too), and only if it is there.
    const ULONG kOpen = 1, kSynchronous = 0x20, kBackup = 0x4000, kThisLink = 0x00200000;
    const NTSTATUS st = nt().create(&h, access | SYNCHRONIZE, &o, &io, nullptr, 0, kShareAll, kOpen,
                                    kThisLink | kBackup | kSynchronous, nullptr, 0);
    err = st >= 0 ? 0 : nt().dos_error(st);
    return st >= 0 ? Handle(h) : Handle();
}

Handle open_folder(const std::wstring& path, DWORD& err) {
    Handle h(CreateFileW(extended(path).c_str(), FILE_LIST_DIRECTORY | kLook, kShareAll, nullptr, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, nullptr));
    err = h ? 0 : GetLastError();
    return h;
}

struct Live {
    uint32_t attrs = 0, links = 0, volume = 0, tag = 0;
    uint64_t id = 0, size = 0, alloc = 0;
    int64_t mtime = 0, ctime = 0;
};
bool read_live(HANDLE h, Live& v) {
    BY_HANDLE_FILE_INFORMATION b{};
    FILE_STANDARD_INFO s{};
    if (!GetFileInformationByHandle(h, &b) || !GetFileInformationByHandleEx(h, FileStandardInfo, &s, sizeof s))
        return false;
    if (s.DeletePending) { SetLastError(ERROR_FILE_NOT_FOUND); return false; }
    v.attrs = b.dwFileAttributes;
    v.links = b.nNumberOfLinks;
    v.volume = b.dwVolumeSerialNumber;
    v.id = ((uint64_t)b.nFileIndexHigh << 32) | b.nFileIndexLow;
    v.mtime = ticks(b.ftLastWriteTime);
    v.ctime = ticks(b.ftCreationTime);
    if (!(v.attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        v.size = ((uint64_t)b.nFileSizeHigh << 32) | b.nFileSizeLow;
        v.alloc = (uint64_t)std::max<LONGLONG>(0, s.AllocationSize.QuadPart);
    }
    if (v.attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE_ATTRIBUTE_TAG_INFO t{};
        if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof t)) v.tag = t.ReparseTag;
    }
    return true;
}

struct Listed {
    std::wstring name;
    uint32_t attrs = 0;
    uint64_t id = 0, size = 0, alloc = 0;
    int64_t mtime = 0, ctime = 0;
};
struct DirInfo {                           // FILE_ID_BOTH_DIR_INFORMATION
    ULONG NextEntryOffset, FileIndex;
    LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime, EndOfFile, AllocationSize;
    ULONG FileAttributes, FileNameLength, EaSize;
    CCHAR ShortNameLength;
    WCHAR ShortName[12];
    LARGE_INTEGER FileId;
    WCHAR FileName[1];
};
// What the open folder holds; with `only`, just the entry of that name.
DWORD list_folder(HANDLE dir, std::vector<Listed>& out, const std::wstring* only = nullptr) {
    out.clear();
    thread_local std::vector<LONGLONG> buf(8192);          // 64 KB, aligned
    UNICODE_STRING u{};
    if (only) {
        u.Buffer = const_cast<PWSTR>(only->c_str());
        u.Length = u.MaximumLength = (USHORT)(only->size() * sizeof(wchar_t));
    }
    BOOLEAN restart = TRUE;
    for (;;) {
        IO_STATUS_BLOCK io{};
        const NTSTATUS st = nt().list(dir, nullptr, nullptr, nullptr, &io, buf.data(),
                                      (ULONG)(buf.size() * sizeof(LONGLONG)), (FILE_INFORMATION_CLASS)37, FALSE,
                                      only ? &u : nullptr, restart);
        restart = FALSE;
        if (st == kNoMoreFiles || st == kNoSuchFile) return 0;
        if (st < 0) return nt().dos_error(st);
        const char* at = (const char*)buf.data();
        for (;;) {
            const auto* p = (const DirInfo*)at;
            Listed e;
            e.name.assign(p->FileName, p->FileNameLength / sizeof(WCHAR));
            // The kernel also matches 8.3 names; those are not what was asked for.
            if (e.name != L"." && e.name != L".." && (!only || same_name(e.name, *only))) {
                e.attrs = p->FileAttributes;
                e.id = (uint64_t)p->FileId.QuadPart;
                e.mtime = p->LastWriteTime.QuadPart;
                e.ctime = p->CreationTime.QuadPart;
                if (!(e.attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                    e.size = (uint64_t)std::max<LONGLONG>(0, p->EndOfFile.QuadPart);
                    e.alloc = (uint64_t)std::max<LONGLONG>(0, p->AllocationSize.QuadPart);
                }
                out.push_back(std::move(e));
            }
            if (!p->NextEntryOffset) break;
            at += p->NextEntryOffset;
        }
    }
}

// Where the handle's file is now, without the \\?\.
std::wstring where_is(HANDLE h) {
    std::wstring s(600, L'\0');
    DWORD n = GetFinalPathNameByHandleW(h, s.data(), (DWORD)s.size(), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= s.size()) {
        s.resize(n + 1);
        n = GetFinalPathNameByHandleW(h, s.data(), (DWORD)s.size(), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    s.resize(n < s.size() ? n : 0);
    return s.compare(0, 4, L"\\\\?\\") == 0 ? s.substr(4) : s;
}

const char* code_of_error(DWORD e) {
    switch (e) {
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_USER_MAPPED_FILE: return "file-in-use";
        case ERROR_ACCESS_DENIED: return "access-denied";
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_DELETE_PENDING: return "not-found";
        case ERROR_DIR_NOT_EMPTY: return "dir-not-empty";
        default: return "io-error";
    }
}
std::string message_of(const std::string& code, DWORD e) {
    std::string m = code_info(code).message;
    if (code == "io-error" && e) m = "Windows error " + std::to_string(e) + ".";
    return m;
}

// The attributes that say something about what the file is. The archive flag is
// not one of them: a backup that runs in between must not look like a change.
constexpr uint32_t kTellingAttrs =
    FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_DIRECTORY |
    FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_COMPRESSED | FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_ENCRYPTED;

bool same_file(const Entry& a, const Entry& b) {
    return a.id == b.id && a.size == b.size && a.alloc == b.alloc && a.mtime == b.mtime && a.ctime == b.ctime &&
           (a.attrs & kTellingAttrs) == (b.attrs & kTellingAttrs);
}
Entry entry_from(const Live& v) {
    Entry e;
    e.attrs = v.attrs;
    e.links = v.links;
    e.id = v.id;
    e.size = v.size;
    e.alloc = v.alloc;
    e.mtime = v.mtime;
    e.ctime = v.ctime;
    return e;
}
bool is_folder(const Entry& e) {
    return (e.attrs & FILE_ATTRIBUTE_DIRECTORY) && !(e.attrs & FILE_ATTRIBUTE_REPARSE_POINT);
}

// What a reparse point is to a delete: "" a link that can go on its own, else
// the code that says why not.
const char* link_kind(HANDLE h, const Live& v) {
    if (ntfs::attrs_are_cloud_placeholder(v.attrs)) return "cloud-placeholder";
    if (!(v.tag & 0x20000000u)) return "special-file";     // the file itself, stored in another way
    if (v.tag != IO_REPARSE_TAG_MOUNT_POINT) return "";
    // A drive can be mounted in a folder with the same kind of entry as a
    // junction. Taking that away is a job for Disk Management.
    alignas(8) char b[MAXIMUM_REPARSE_DATA_BUFFER_SIZE] = {0};
    DWORD n = 0;
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, b, sizeof b, &n, nullptr) || n < 16)
        return "special-file";
    const USHORT off = *(const USHORT*)(b + 8), len = *(const USHORT*)(b + 10);
    if (16u + off + len > n) return "special-file";
    const std::wstring to((const wchar_t*)(b + 16 + off), len / sizeof(wchar_t));
    return to.compare(0, 11, L"\\??\\Volume{") == 0 ? "special-file" : "";
}

// ------------------------------------------------- one thing, read from disk
struct Diff {
    uint64_t added = 0, removed = 0, changed = 0;
    std::vector<std::string> sample;
    void note(uint64_t& kind, const std::wstring& path) {
        ++kind;
        if (sample.size() < 5) sample.push_back(wide_to_utf8(path));
    }
    bool any() const { return added || removed || changed; }
};

class Reader {
public:
    Reader(const Limits& l, const ScanView* scan, const std::atomic<bool>* cancel)
        : limits_(l), scan_(scan), cancel_(cancel), until_(GetTickCount64() + l.budget_ms) {}

    std::vector<Entry> entries;
    std::wstring names;
    Diff diff;

    // Adds the open file or folder and, for a folder, all in it. `listed` is
    // what the parent's list says about it.
    bool read(HANDLE top, const std::wstring& path, const Live& live, const Listed& listed, uint32_t node,
              Refusal& why) {
        const uint32_t first = (uint32_t)entries.size();
        push(live, listed.name, Entry::kNone, node);
        compare(first, listed, node, path);
        if (!is_folder(entries[first])) return true;
        std::vector<Frame> stack;
        if (!open_frame(stack, Handle(), top, first, node, path, why)) return false;
        while (!stack.empty()) {
            Frame& f = stack.back();
            if (f.next == f.folders.size()) { stack.pop_back(); continue; }
            const Pending p = f.folders[f.next++];
            const std::wstring sub = name(p.entry);
            const std::wstring at = f.path + L"\\" + sub;
            DWORD err = 0;
            Handle h = open_in(f.h, sub, FILE_LIST_DIRECTORY | kLook, err);
            Live v;
            if (!h || !read_live(h.get(), v)) {
                why.code = code_of_error(err ? err : GetLastError());
                why.path = wide_to_utf8(at);
                return false;
            }
            Entry& e = entries[p.entry];
            const Listed l = as_listed(e, sub);
            const Entry now = entry_from(v);
            if (now.id != e.id || !is_folder(now)) {
                why.code = "changed-since-preview";
                why.path = wide_to_utf8(at);
                return false;
            }
            e.attrs = now.attrs;
            e.links = now.links;
            e.mtime = now.mtime;
            e.ctime = now.ctime;
            compare(p.entry, l, p.node, at);
            const HANDLE raw = h.get();
            if (!open_frame(stack, std::move(h), raw, p.entry, p.node, at, why)) return false;
        }
        return true;
    }

    bool in_time(Refusal& why) {
        if (cancel_ && cancel_->load()) { why.code = "cancelled"; return false; }
        if (GetTickCount64() >= until_) { why.code = "verify-timeout"; return false; }
        return true;
    }

private:
    struct Pending { uint32_t entry, node; };
    struct Frame {
        Handle own;
        HANDLE h = nullptr;
        std::wstring path;
        std::vector<Pending> folders;
        size_t next = 0;
    };

    std::wstring name(uint32_t e) const { return names.substr(entries[e].name_off, entries[e].name_len); }
    static Listed as_listed(const Entry& e, const std::wstring& n) {
        Listed l;
        l.name = n;
        l.attrs = e.attrs;
        l.id = e.id;
        l.size = e.size;
        l.alloc = e.alloc;
        l.mtime = e.mtime;
        l.ctime = e.ctime;
        return l;
    }
    uint32_t push(const Live& v, const std::wstring& n, uint32_t parent, uint32_t node) {
        Entry e = entry_from(v);
        e.parent = parent;
        e.node = node;
        e.name_off = (uint32_t)names.size();
        e.name_len = (uint32_t)n.size();
        names += n;
        entries.push_back(e);
        return (uint32_t)entries.size() - 1;
    }

    // Is this what the scan showed? The list and the handle can differ for a
    // while (Windows brings the list up to date when a file is opened), and
    // the scan may have seen either.
    void compare(uint32_t at, const Listed& listed, uint32_t node, const std::wstring& path) {
        if (!scan_ || node == Entry::kNone) return;
        const Entry& e = entries[at];
        const Node& n = scan_->tree->nodes[node];
        const bool dir = (e.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        auto either = [](auto want, auto a, auto b) { return want == a || want == b; };
        bool same = dir == n.is_dir() && either(n.mtime, seconds(e.mtime), seconds(listed.mtime)) &&
                    (n.ctime == 0 || either(n.ctime, seconds(e.ctime), seconds(listed.ctime)));
        if (same && !dir) {
            const Node* weight = &n;
            if (n.flags & NF_HARDLINK) {
                // This name carries no bytes in the tree; another one does.
                weight = nullptr;
                if (owners_.empty())
                    for (const Tree::Link& l : scan_->tree->links) owners_[l.name] = l.owner;
                const auto o = owners_.find(node);
                if (o != owners_.end() && o->second < scan_->tree->nodes.size())
                    weight = &scan_->tree->nodes[o->second];
            }
            if (weight) {
                same = either(weight->size, e.size, listed.size);
                // The index counts the space of small files in its own way.
                if (!scan_->index_scan) same = same && either(weight->alloc, e.alloc, listed.alloc);
            }
        }
        struct Bit { uint32_t attr; uint16_t flag; };
        static const Bit bits[] = {{FILE_ATTRIBUTE_HIDDEN, NF_HIDDEN},         {FILE_ATTRIBUTE_SYSTEM, NF_SYSTEM},
                                   {FILE_ATTRIBUTE_REPARSE_POINT, NF_REPARSE}, {FILE_ATTRIBUTE_COMPRESSED, NF_COMPRESSED},
                                   {FILE_ATTRIBUTE_SPARSE_FILE, NF_SPARSE}};
        for (const Bit& b : bits) {
            const bool live = (e.attrs & b.attr) != 0, then = (n.flags & b.flag) != 0;
            // The index can keep an old "hidden" next to the real one, and
            // marks files that Windows itself compressed as special.
            if (scan_->index_scan ? (live && !then && b.flag != NF_COMPRESSED && b.flag != NF_SPARSE) : live != then)
                same = false;
        }
        if (!same) diff.note(diff.changed, path);
    }

    bool open_frame(std::vector<Frame>& stack, Handle own, HANDLE h, uint32_t at, uint32_t node,
                    const std::wstring& path, Refusal& why) {
        std::vector<Listed> list;
        if (const DWORD err = list_folder(h, list)) {
            why.code = code_of_error(err);
            why.path = wide_to_utf8(path);
            return false;
        }
        if (entries.size() + list.size() > limits_.max_entries || below_ + list.size() > limits_.max_below) {
            why.code = "too-large-to-verify";
            why.path = wide_to_utf8(path);
            return false;
        }
        below_ += list.size();
        std::unordered_map<std::wstring, uint32_t> scanned;
        const bool with_scan = scan_ && node != Entry::kNone;
        if (with_scan) {
            const Tree& t = *scan_->tree;
            for (uint32_t c = t.nodes[node].first_child; c != Node::kNoNode; c = t.nodes[c].next_sib)
                scanned.emplace(t.names.substr(t.nodes[c].name_off, t.nodes[c].name_len), c);
        }
        Frame f;
        f.own = std::move(own);
        f.h = h;
        f.path = path;
        uint32_t last = Entry::kNone;
        size_t count = 0;
        for (const Listed& l : list) {
            if (++count % 256 == 1 && !in_time(why)) return false;
            const std::wstring sub = path + L"\\" + l.name;
            uint32_t child_node = Entry::kNone;
            if (with_scan) {
                const auto it = scanned.find(l.name);
                if (it == scanned.end()) {
                    diff.note(diff.added, sub);
                    continue;
                }
                child_node = it->second;
                scanned.erase(it);
            }
            Live v;
            v.attrs = l.attrs;
            v.id = l.id;
            v.size = l.size;
            v.alloc = l.alloc;
            v.mtime = l.mtime;
            v.ctime = l.ctime;
            if (l.attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
                why.code = ntfs::attrs_are_cloud_placeholder(l.attrs) ? "contains-cloud-placeholder" : "contains-link";
                why.path = wide_to_utf8(sub);
                return false;
            }
            if (ntfs::attrs_are_cloud_placeholder(l.attrs)) {
                why.code = "contains-cloud-placeholder";
                why.path = wide_to_utf8(sub);
                return false;
            }
            const bool dir = (l.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (!dir) {
                // The list can be behind for a file with several names or one
                // that is being written; the file itself is not.
                DWORD err = 0;
                Handle file = open_in(h, l.name, kLook, err);
                Live now;
                if (file && read_live(file.get(), now) && now.id == l.id) v = now;
            }
            const uint32_t e = push(v, l.name, at, child_node);
            if (last == Entry::kNone) entries[at].first_child = e;
            else entries[last].next_sib = e;
            last = e;
            if (dir) f.folders.push_back({e, child_node});       // compared when it is open
            else compare(e, l, child_node, sub);
        }
        for (const auto& s : scanned) diff.note(diff.removed, path + L"\\" + s.first);
        stack.push_back(std::move(f));
        return true;
    }

    const Limits& limits_;
    const ScanView* scan_;
    const std::atomic<bool>* cancel_;
    uint64_t until_;
    size_t below_ = 0;
    std::unordered_map<uint32_t, uint32_t> owners_;
public:
    void next_item() { below_ = 0; }
};

void split_path(const std::wstring& path, std::wstring& parent, std::wstring& leaf) {
    const size_t cut = path.rfind(L'\\');
    leaf = path.substr(cut + 1);
    parent = path.substr(0, cut < 3 ? 3 : cut);
}

// Is this a normal place on a drive of this computer? `parent` is open.
bool right_volume(const std::wstring& path, HANDLE parent, Refusal& why) {
    const std::wstring root = path.substr(0, 3);
    if (GetDriveTypeW(root.c_str()) != DRIVE_FIXED) { why.code = "not-local-fixed-disk"; return false; }
    wchar_t fs[MAX_PATH + 1] = {0};
    if (!GetVolumeInformationByHandleW(parent, nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH) ||
        _wcsicmp(fs, L"NTFS") != 0) {
        why.code = "not-ntfs";
        return false;
    }
    return true;
}

// `h` was opened by `path`. The real path in `real`; false when a link (or a
// drive letter that stands for a folder) was on the way.
bool same_place(HANDLE h, const std::wstring& path, std::wstring& real) {
    real = where_is(h);
    if (real.empty()) return false;
    if (same_name(real, path)) return true;
    std::wstring full(32768, L'\0');
    const DWORD n = GetLongPathNameW(extended(path).c_str(), full.data(), (DWORD)full.size());
    if (!n || n >= full.size()) return false;
    full.resize(n);
    return same_name(extended(real), full);                // only 8.3 names in between
}

void add(Totals& t, const Entry& e) {
    ++t.items;
    if (e.attrs & FILE_ATTRIBUTE_DIRECTORY) ++t.dirs;
    else ++t.files;
    t.bytes += e.size;
    t.alloc += e.alloc;
}
void add(Totals& t, const Totals& o) {
    t.items += o.items;
    t.files += o.files;
    t.dirs += o.dirs;
    t.bytes += o.bytes;
    t.alloc += o.alloc;
}

// Decides per entry whether it goes. Read-only, hidden and system things stay
// unless they were asked for, and so does every folder that holds one.
void decide(Plan& p, Item& item, uint32_t first, uint32_t end) {
    auto& es = p.entries;
    for (uint32_t i = first; i < end; ++i) {
        Entry& e = es[i];
        if (e.parent != Entry::kNone && es[e.parent].keep == Entry::skipped) { e.keep = Entry::skipped; continue; }
        const bool ro = e.attrs & FILE_ATTRIBUTE_READONLY, hi = e.attrs & FILE_ATTRIBUTE_HIDDEN,
                   sy = e.attrs & FILE_ATTRIBUTE_SYSTEM;
        item.readonly += ro;
        item.hidden += hi;
        item.system += sy;
        const bool skip_ro = ro && !p.readonly, skip_hi = hi && !p.hidden, skip_sy = sy && !p.system;
        p.skipped_readonly += skip_ro;
        p.skipped_hidden += skip_hi;
        p.skipped_system += skip_sy;
        if (skip_ro || skip_hi || skip_sy) e.keep = Entry::skipped;
    }
    for (uint32_t i = end; i-- > first;)
        if (es[i].keep != Entry::goes && es[i].parent != Entry::kNone && es[es[i].parent].keep == Entry::goes)
            es[es[i].parent].keep = Entry::holds_skipped;
    for (uint32_t i = first; i < end; ++i)
        if (es[i].keep == Entry::goes) add(item.totals, es[i]);
}

} // namespace

// ---------------------------------------------------------------- the plan
std::shared_ptr<Plan> build_plan(const BuildInput& in, Refusal& why) {
    why = {};
    auto refuse = [&](const char* code) {
        why.code = code;
        return nullptr;
    };
    if (!nt().ok() || !in.roots) return refuse("io-error");
    if (in.targets.empty()) return refuse("empty-selection");
    if (in.targets.size() > in.limits.max_items) return refuse("too-many-items");

    auto plan = std::make_shared<Plan>();
    Plan& p = *plan;
    p.mode = in.mode;
    p.readonly = in.readonly;
    p.hidden = in.hidden;
    p.system = in.system;
    auto block = [&](const std::string& code, const std::wstring& path) {
        Refusal r;
        r.code = code;
        r.path = wide_to_utf8(path);
        p.blockers.push_back(r);
    };

    // The same thing twice, or a folder and something in it: the folder counts.
    auto folded = [](std::wstring s) {
        CharUpperBuffW(s.data(), (DWORD)s.size());
        return s;
    };
    std::vector<Target> targets;
    std::unordered_set<std::wstring> chosen;
    for (Target t : in.targets) {
        std::wstring clean;
        Refusal r;
        if (!clean_path(t.path, clean, r)) { p.blockers.push_back(r); continue; }
        t.path = clean;
        if (chosen.insert(folded(clean)).second) targets.push_back(std::move(t));
    }
    targets.erase(std::remove_if(targets.begin(), targets.end(),
                                 [&](const Target& t) {
                                     std::wstring s = folded(t.path);
                                     for (size_t cut; (cut = s.rfind(L'\\')) != std::wstring::npos && cut > 2;) {
                                         s.resize(cut);
                                         if (chosen.count(s)) return true;
                                     }
                                     return false;
                                 }),
                  targets.end());

    Reader reader(in.limits, in.scan, in.cancel);
    std::unordered_map<std::wstring, uint64_t> per_drive;
    for (const Target& t : targets) {
        if (!reader.in_time(why)) return nullptr;
        Item item;
        item.path = t.path;
        if (!in.limits.only_under.empty() && !path_inside(t.path, in.limits.only_under)) {
            block("bad-path", t.path);
            continue;
        }
        if (tier_of(t.path, *in.roots) == 0) { block("protected-system-path", t.path); continue; }

        // What the scan has to say, before the disk is touched.
        if (in.scan) {
            const Tree& tree = *in.scan->tree;
            if (t.node >= tree.nodes.size()) return refuse("node-not-found");
            const Node& n = tree.nodes[t.node];
            if (t.node == tree.root || (n.parent == tree.root && tree.multi_root())) { block("scan-root", t.path); continue; }
            if (n.flags & NF_META) { block("protected-system-path", t.path); continue; }
            if (n.is_dir() && !(n.flags & NF_REPARSE)) {
                const char* code = in.scan->filtered || in.scan->depth_capped || in.scan->follow_links || in.scan->with_meta
                                       ? "folder-not-fully-scanned" : "";
                size_t below = 0;
                std::vector<uint32_t> todo{t.node};
                std::wstring where = t.path;
                while (!*code && !todo.empty()) {
                    const uint32_t at = todo.back();
                    todo.pop_back();
                    const Node& d = tree.nodes[at];
                    if (d.errors) code = "folder-not-fully-scanned";
                    else if (at != t.node && (d.flags & NF_REPARSE) && (d.is_dir() || !in.scan->index_scan)) code = "contains-link";
                    else if (d.flags & NF_CLOUD) code = "contains-cloud-placeholder";
                    else if (d.flags & NF_META) code = "protected-system-path";
                    else if (++below > in.limits.max_below + 1) code = "too-large-to-verify";
                    if (*code) { where = utf8_to_wide(tree.path_of(at)); break; }
                    for (uint32_t c = d.first_child; c != Node::kNoNode; c = tree.nodes[c].next_sib) todo.push_back(c);
                }
                if (*code) { block(code, where); continue; }
            } else if ((n.flags & NF_REPARSE) && in.scan->follow_links) {
                block("folder-not-fully-scanned", t.path);
                continue;
            }
        }

        std::wstring leaf;
        split_path(t.path, item.parent_path, leaf);
        DWORD err = 0;
        Handle parent = open_folder(item.parent_path, err);
        Live parent_live, live;
        Refusal place;
        if (!parent || !read_live(parent.get(), parent_live)) {
            const char* code = code_of_error(err ? err : GetLastError());
            if (in.scan && std::string(code) == "not-found") reader.diff.note(reader.diff.removed, t.path);
            else block(code, t.path);
            continue;
        }
        if (!right_volume(t.path, parent.get(), place)) { block(place.code, t.path); continue; }
        Handle h = open_in(parent.get(), leaf, kLook, err);
        if (!h || !read_live(h.get(), live)) {
            const char* code = code_of_error(err ? err : GetLastError());
            if (in.scan && std::string(code) == "not-found") reader.diff.note(reader.diff.removed, t.path);
            else block(code, t.path);
            continue;
        }
        std::wstring real;
        if (!same_place(h.get(), t.path, real)) { block("path-through-link", t.path); continue; }
        if (!same_name(real, t.path) || !in.scan) {            // an 8.3 name, or typed in other letters
            item.path = real;
            split_path(real, item.parent_path, leaf);
        }
        item.tier = tier_of(item.path, *in.roots);
        if (item.tier == 0) { block("protected-system-path", item.path); continue; }
        std::vector<Listed> listed;
        if (list_folder(parent.get(), listed, &leaf) || listed.empty()) { block("not-found", item.path); continue; }
        item.parent_id = parent_live.id;
        item.volume = live.volume;
        item.is_dir = (live.attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        item.is_link = (live.attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
        if (item.is_link) {
            if (const char* code = link_kind(h.get(), live); *code) { block(code, item.path); continue; }
            item.warnings.push_back("link-target-stays");
        } else if (ntfs::attrs_are_cloud_placeholder(live.attrs)) {
            block("cloud-placeholder", item.path);
            continue;
        }

        const uint32_t first = (uint32_t)reader.entries.size();
        Handle folder;
        if (item.is_dir && !item.is_link) {
            folder = open_in(parent.get(), leaf, FILE_LIST_DIRECTORY | kLook, err);
            if (!folder) { block(code_of_error(err), item.path); continue; }
        }
        Refusal r;
        reader.next_item();
        if (!reader.read(folder ? folder.get() : h.get(), item.path, live, listed[0], in.scan ? t.node : Entry::kNone, r)) {
            if (r.code == "verify-timeout" || r.code == "cancelled") { why = r; return nullptr; }
            if (in.scan && (r.code == "changed-since-preview" || r.code == "not-found")) ++reader.diff.changed;
            else p.blockers.push_back(r);
            reader.entries.resize(first);
            continue;
        }
        item.entry = first;

        // Would Windows let us? Only a forecast; the delete itself decides.
        if (!open_in(parent.get(), leaf, DELETE | kLook, err)) {
            const std::string code = code_of_error(err);
            if (code == "access-denied" || code == "file-in-use") item.warnings.push_back(code);
        }
        p.items.push_back(std::move(item));
    }

    if (in.scan && reader.diff.any()) {
        why.code = "changed-since-scan";
        why.added = reader.diff.added;
        why.removed = reader.diff.removed;
        why.changed = reader.diff.changed;
        why.sample = reader.diff.sample;
        if (!why.sample.empty()) why.path = why.sample[0];
        return nullptr;
    }

    p.entries = std::move(reader.entries);
    p.names = std::move(reader.names);
    for (size_t i = 0; i < p.items.size(); ++i) {
        Item& it = p.items[i];
        const uint32_t end = i + 1 < p.items.size() ? p.items[i + 1].entry : (uint32_t)p.entries.size();
        decide(p, it, it.entry, end);
        add(p.totals, it.totals);
        if (p.mode == Mode::recycle) {
            if (p.entries[it.entry].keep == Entry::holds_skipped) block("recycle-skipped-inside", it.path);
            else if (p.entries[it.entry].keep == Entry::goes) {
                // Windows compares the length of the files with the limit of the bin,
                // also when they take less room on the disk.
                per_drive[it.path.substr(0, 3)] += it.totals.bytes;
                std::vector<size_t> len(end - it.entry);
                for (uint32_t e = it.entry; e < end; ++e) {
                    len[e - it.entry] = e == it.entry ? it.path.size()
                                                      : len[p.entries[e].parent - it.entry] + 1 + p.entries[e].name_len;
                    if (len[e - it.entry] >= MAX_PATH) { block("recycle-path-too-long", p.path_of(e)); break; }
                }
            }
        }
    }

    // Space comes back with the last name of a file, not before.
    std::unordered_map<uint64_t, uint32_t> names_here;
    for (const Entry& e : p.entries)
        if (e.keep == Entry::goes && e.links > 1 && !(e.attrs & FILE_ATTRIBUTE_DIRECTORY)) ++names_here[e.id];
    std::unordered_set<uint64_t> freed;
    for (size_t i = 0; i < p.items.size(); ++i) {
        Item& it = p.items[i];
        const uint32_t end = i + 1 < p.items.size() ? p.items[i + 1].entry : (uint32_t)p.entries.size();
        for (uint32_t k = it.entry; k < end; ++k) {
            const Entry& e = p.entries[k];
            if (e.keep != Entry::goes || (e.attrs & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (e.links <= 1) { p.freed += e.alloc; continue; }
            if (e.links > names_here[e.id]) { ++it.hardlinks; p.hardlinks_stay = true; }
            else if (freed.insert(e.id).second) p.freed += e.alloc;
        }
        if (it.hardlinks) it.warnings.push_back("hardlink-other-names");
    }
    if (p.mode == Mode::recycle) {
        p.freed = 0;                                       // the Recycle Bin is on the same drive
        p.warnings.push_back("recycle-frees-nothing");
        for (const auto& d : per_drive) {
            BinInfo b = in.shell && in.shell->bin ? in.shell->bin(d.first) : BinInfo{"recycle-unavailable", 0, 0};
            if (b.code.empty() && b.capacity && b.used + d.second > b.capacity) b.code = "recycle-capacity";
            if (!b.code.empty()) block(b.code, d.first);
            else if (!b.capacity) p.warnings.push_back("recycle-size-unknown");
            if (p.bin.code.empty()) p.bin = b;
        }
    }
    if (p.blockers.empty() && !p.totals.items) block("nothing-to-delete", p.items.empty() ? L"" : p.items[0].path);
    return plan;
}

// ----------------------------------------------------------- carrying it out
struct Run::Impl {
    std::shared_ptr<Plan> plan;
    Limits limits;
    struct Open {
        Handle parent, h;
        int64_t parent_date = 0;
        DWORD err = 0;                     // why it could not be opened for deleting
    };
    std::vector<Open> open;
    HANDLE alone = nullptr;                // held while this delete runs

    ~Impl() {
        if (!alone) return;
        ReleaseMutex(alone);
        CloseHandle(alone);
    }
    // One delete at a time on this computer, also when Volundex runs twice.
    bool lock() {
        if (alone || !limits.only_under.empty()) return true;      // tests stay in folders of their own
        HANDLE h = CreateMutexW(nullptr, FALSE, L"Global\\Volundex is deleting");
        const DWORD w = h ? WaitForSingleObject(h, 0) : WAIT_FAILED;
        if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) { alone = h; return true; }
        if (h) CloseHandle(h);
        return false;
    }

    ACCESS_MASK rights(const Entry& e) const {
        return kLook | (plan->mode == Mode::permanent ? DELETE : 0) | (is_folder(e) ? FILE_LIST_DIRECTORY : 0);
    }

    // The one place that deletes: marks the open file, and Windows removes it
    // when the handle closes. Only the plain DELETE flag. The "on close" flag
    // fails on a handle like this (error 50), and POSIX semantics would take a
    // file away from under a program that still uses it.
    DWORD dispose(HANDLE h, const Entry& e) const {
        struct { ULONG Flags; } info{0x00000001u};         // FILE_DISPOSITION_FLAG_DELETE
        if ((e.attrs & FILE_ATTRIBUTE_READONLY) && plan->readonly)
            info.Flags |= 0x00000010u;                     // ..._IGNORE_READONLY_ATTRIBUTE, only when asked
        return SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)21 /* FileDispositionInfoEx */, &info, sizeof info)
                   ? 0 : GetLastError();
    }
    // A virus scanner or the search index can hold a deleted file for a moment,
    // and its folder is not empty until it lets go.
    DWORD dispose_folder(HANDLE h, const Entry& e) const {
        DWORD err = 0;
        for (DWORD wait = 5; wait < 700; wait *= 2) {
            if ((err = dispose(h, e)) != ERROR_DIR_NOT_EMPTY) return err;
            Sleep(wait);
        }
        return err;
    }
    static bool gone(HANDLE parent, const std::wstring& name, uint64_t id) {
        for (DWORD wait = 5;; wait *= 2) {
            std::vector<Listed> l;
            if (list_folder(parent, l, &name) == 0 && (l.empty() || l[0].id != id)) return true;
            if (wait > 700) return false;
            Sleep(wait);
        }
    }

    // Where is it, after Windows was asked to move it to the Recycle Bin? The
    // folder and our own handle know; the answer of Windows is not enough.
    enum class Now { here, in_bin, lost };
    static Now look(const Open& o, const ShellOps& shell, const std::wstring& path, const std::wstring& name, uint64_t id) {
        FILE_STANDARD_INFO s{};
        const bool known = GetFileInformationByHandleEx(o.h.get(), FileStandardInfo, &s, sizeof s) != 0;
        if (known && (s.DeletePending || !s.NumberOfLinks)) return Now::lost;
        std::vector<Listed> l;
        const DWORD err = list_folder(o.parent.get(), l, &name);
        const std::wstring at = where_is(o.h.get());
        // When nothing can be read any more, do not say that it is gone.
        if (err ? at.empty() || same_name(at, path) : !l.empty() && l[0].id == id) return Now::here;
        return shell.holds && shell.holds(at) ? Now::in_bin : Now::lost;
    }

    void fail(Result& r, const std::wstring& path, const std::string& code, DWORD err) const {
        ++r.failed;
        if (r.failures.size() < 200) r.failures.push_back({path, code, message_of(code, err)});
    }
    void count(Result& r, Entry& e, bool last_name, Progress& pr) const {
        e.deleted = true;
        add(r.done, e);
        if (last_name && !(e.attrs & FILE_ATTRIBUTE_DIRECTORY)) r.freed += e.alloc;
        pr.done.fetch_add(1);
        pr.bytes.fetch_add(e.size);
        pr.beat.fetch_add(1);
    }

    // Empties the open folder `top`, deepest first. True when all in it is gone.
    bool empty_folder(HANDLE top, uint32_t entry, Result& r, Progress& pr) {
        auto& es = plan->entries;
        struct Frame {
            Handle own;
            HANDLE h;
            uint32_t entry, child;
            bool trouble = false;
        };
        std::vector<Frame> stack;
        bool stop = false;
        auto enter = [&](Handle own, HANDLE h, uint32_t at) {
            // Nothing in a folder goes before the folder still holds exactly
            // what the plan says.
            std::vector<Listed> l;
            bool same = list_folder(h, l) == 0;
            size_t n = 0;
            std::unordered_map<std::wstring, uint64_t> ids;
            for (const Listed& x : l) ids.emplace(x.name, x.id);
            for (uint32_t c = es[at].first_child; same && c != Entry::kNone; c = es[c].next_sib, ++n) {
                const auto it = ids.find(plan->name_of(es[c]));
                same = it != ids.end() && it->second == es[c].id;
            }
            if (!same || n != l.size()) {
                fail(r, plan->path_of(at), "changed-since-preview", 0);
                stop = true;
            }
            stack.push_back({std::move(own), h, at, es[at].first_child, stop});
        };
        enter(Handle(), top, entry);
        while (!stack.empty()) {
            Frame& f = stack.back();
            if (!stop && !pr.cancel.load() && f.child != Entry::kNone) {
                const uint32_t at = f.child;
                Entry& e = es[at];
                f.child = e.next_sib;
                if (e.keep == Entry::skipped) { ++r.skipped; continue; }
                DWORD err = 0;
                Handle h = open_in(f.h, plan->name_of(e), rights(e), err);
                Live v;
                if (!h || !read_live(h.get(), v)) {
                    if (!err) err = GetLastError();
                    fail(r, plan->path_of(at), code_of_error(err), err);
                    f.trouble = true;
                    continue;
                }
                if (!same_file(e, entry_from(v))) {
                    fail(r, plan->path_of(at), "changed-since-preview", 0);
                    f.trouble = stop = true;
                    continue;
                }
                if (is_folder(e)) {
                    const HANDLE raw = h.get();
                    enter(std::move(h), raw, at);
                    continue;
                }
                if ((err = dispose(h.get(), e))) {
                    fail(r, plan->path_of(at), code_of_error(err), err);
                    f.trouble = true;
                    continue;
                }
                h.close();
                count(r, e, v.links <= 1, pr);
                continue;
            }
            // This folder is done, or everything stops.
            const bool cut_short = f.child != Entry::kNone;
            const uint32_t at = f.entry;
            bool trouble = f.trouble || cut_short;
            if (es[at].keep == Entry::holds_skipped || trouble) {
                // The folder stays, so look whether what went is really gone.
                for (uint32_t c = es[at].first_child; c != Entry::kNone; c = es[c].next_sib) {
                    if (!es[c].deleted || gone(f.h, plan->name_of(es[c]), es[c].id)) continue;
                    es[c].deleted = false;
                    --r.done.items;
                    --(es[c].attrs & FILE_ATTRIBUTE_DIRECTORY ? r.done.dirs : r.done.files);
                    r.done.bytes -= es[c].size;
                    r.done.alloc -= es[c].alloc;
                    fail(r, plan->path_of(c), "verify-failed", 0);
                    trouble = true;
                }
            }
            Live now;
            if ((es[at].keep == Entry::holds_skipped || trouble) && es[at].node != Entry::kNone && read_live(f.h, now) &&
                now.mtime != es[at].mtime)
                r.touched.push_back({es[at].node, false, seconds(es[at].mtime), seconds(now.mtime)});
            if (at == entry) return !trouble && es[at].keep != Entry::holds_skipped;
            if (!trouble && es[at].keep == Entry::goes) {
                const DWORD err = dispose_folder(f.h, es[at]);
                if (err) {
                    fail(r, plan->path_of(at), code_of_error(err), err);
                    trouble = true;
                } else {
                    f.own.close();
                    count(r, es[at], false, pr);
                }
            } else if (trouble && es[at].keep == Entry::goes && !stop && !pr.cancel.load()) {
                ++r.failed;                                // stays because of what is in it
            }
            stack.pop_back();
            if (trouble) stack.back().trouble = true;
        }
        return false;
    }
};

Run::Run(std::shared_ptr<Plan> plan, const Limits& limits) : d_(std::make_unique<Impl>()) {
    d_->plan = std::move(plan);
    d_->limits = limits;
}
Run::~Run() = default;

bool Run::check(const Roots& roots, Refusal& why) {
    why = {};
    Plan& p = *d_->plan;
    d_->open.clear();
    if (!p.blockers.empty()) { why = p.blockers[0]; why.code = "plan-blocked"; return false; }
    if (!d_->lock()) { why.code = "delete-busy"; return false; }
    Reader reader(d_->limits, nullptr, nullptr);
    Diff& diff = reader.diff;
    for (size_t i = 0; i < p.items.size(); ++i) {
        const Item& it = p.items[i];
        const Entry& top = p.entries[it.entry];
        why.path = wide_to_utf8(it.path);
        if (!reader.in_time(why)) return false;
        if (!d_->limits.only_under.empty() && !path_inside(it.path, d_->limits.only_under)) {
            why.code = "bad-path";
            return false;
        }
        if (tier_of(it.path, roots) != it.tier || it.tier == 0) { why.code = "protected-system-path"; return false; }
        Impl::Open o;
        DWORD err = 0;
        std::wstring parent_path, leaf, real;
        split_path(it.path, parent_path, leaf);
        o.parent = open_folder(parent_path, err);
        Live v;
        if (!o.parent || !read_live(o.parent.get(), v) || v.id != it.parent_id || v.volume != it.volume) {
            diff.note(diff.removed, it.path);
            continue;
        }
        o.parent_date = v.mtime;
        Handle look = open_in(o.parent.get(), leaf, kLook | (is_folder(top) ? FILE_LIST_DIRECTORY : 0), err);
        std::vector<Listed> listed;
        if (!look || !read_live(look.get(), v) || list_folder(o.parent.get(), listed, &leaf) || listed.empty()) {
            diff.note(diff.removed, it.path);
            continue;
        }
        if (v.volume != it.volume || !same_place(look.get(), it.path, real) || !same_name(real, it.path)) {
            diff.note(diff.changed, it.path);
            continue;
        }
        // Read it all again and lay it next to the plan. NTFS lists a folder in
        // the same order every time, so without a change both are the same.
        reader.next_item();
        reader.entries.clear();
        reader.names.clear();
        Refusal r;
        if (!reader.read(look.get(), it.path, v, listed[0], Entry::kNone, r)) {
            if (r.code == "verify-timeout") { why = r; return false; }
            diff.note(diff.changed, it.path);
            continue;
        }
        const uint32_t end = i + 1 < p.items.size() ? p.items[i + 1].entry : (uint32_t)p.entries.size();
        const size_t was = end - it.entry, is = reader.entries.size();
        if (is > was) diff.note(diff.added, it.path), diff.added += is - was - 1;
        else if (is < was) diff.note(diff.removed, it.path), diff.removed += was - is - 1;
        else
            for (size_t k = 0; k < was; ++k) {
                const Entry &a = p.entries[it.entry + k], &b = reader.entries[k];
                const uint32_t up = a.parent == Entry::kNone ? Entry::kNone : a.parent - it.entry;
                if (!same_file(a, b) || a.links != b.links || up != b.parent ||
                    p.name_of(a) != reader.names.substr(b.name_off, b.name_len))
                    diff.note(diff.changed, p.path_of(it.entry + (uint32_t)k));
            }
        // From here on the handle is what counts, not the path.
        o.h = p.mode == Mode::permanent && top.keep != Entry::skipped
                  ? open_in(o.parent.get(), leaf, d_->rights(top), o.err)
                  : std::move(look);
        if (o.h && (!read_live(o.h.get(), v) || !same_file(top, entry_from(v)))) diff.note(diff.changed, it.path);
        d_->open.push_back(std::move(o));
    }
    if (diff.any()) {
        why.code = "changed-since-preview";
        why.added = diff.added;
        why.removed = diff.removed;
        why.changed = diff.changed;
        why.sample = diff.sample;
        why.path = diff.sample.empty() ? "" : diff.sample[0];
        d_->open.clear();
        return false;
    }
    why = {};
    return true;
}

Result Run::go(const ShellOps& shell, Progress& progress) {
    Result r;
    Plan& p = *d_->plan;
    if (d_->open.size() != p.items.size()) {               // check() did not say yes
        r.state = "failed";
        return r;
    }
    for (size_t i = 0; i < p.items.size(); ++i) {
        const Item& it = p.items[i];
        Entry& top = p.entries[it.entry];
        Impl::Open& o = d_->open[i];
        const uint32_t end = i + 1 < p.items.size() ? p.items[i + 1].entry : (uint32_t)p.entries.size();
        if (progress.cancel.load()) break;
        progress.beat.fetch_add(1);
        if (top.keep == Entry::skipped) { ++r.skipped; continue; }
        std::wstring parent_path, leaf;
        split_path(it.path, parent_path, leaf);
        if (p.mode == Mode::recycle) {
            const uint64_t id = top.id, size = top.size;
            const int64_t mtime = top.mtime;
            const uint32_t volume = it.volume;
            const std::wstring path = it.path;
            const auto still_the_one = [=] {
                Handle h(CreateFileW(extended(path).c_str(), kLook, kShareAll, nullptr, OPEN_EXISTING,
                                     FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr));
                Live v;
                return h && read_live(h.get(), v) && v.id == id && v.volume == volume && v.size == size && v.mtime == mtime;
            };
            MoveOutcome m = shell.move ? shell.move(path, still_the_one, progress.cancel)
                                       : MoveOutcome{"recycle-unavailable", {}};
            progress.beat.fetch_add(1);
            std::string code = m.code;
            const Impl::Now now = Impl::look(o, shell, path, leaf, id);
            if (now == Impl::Now::here) {
                if (code.empty()) code = "verify-failed";
                else if (code == "recycle-not-in-bin") code = "recycle-refused-by-shell";
            } else if (now == Impl::Now::in_bin) {
                code.clear();
            } else {
                code = "recycle-not-in-bin";               // gone, whatever Windows called it
                m.message.clear();
            }
            if (code == "cancelled") break;
            if (!code.empty()) {
                d_->fail(r, path, code, 0);
                if (!m.message.empty() && r.failures.back().path == path) r.failures.back().message = m.message;
                r.failed += it.totals.items - 1;
                // A failure, and still the scan must not show it any longer.
                if (code == "recycle-not-in-bin")
                    for (uint32_t e = it.entry; e < end; ++e) p.entries[e].deleted = true;
                continue;
            }
            for (uint32_t e = it.entry; e < end; ++e) p.entries[e].deleted = true;
            add(r.done, it.totals);
            progress.done.fetch_add(it.totals.items);
            progress.bytes.fetch_add(it.totals.bytes);
            continue;
        }

        if (!o.h) {
            d_->fail(r, it.path, code_of_error(o.err), o.err);
            r.failed += it.totals.items - 1;
            continue;
        }
        Live v;
        // Still the same file, and still in the same place.
        if (!read_live(o.h.get(), v) || !same_file(top, entry_from(v)) || !same_name(where_is(o.h.get()), it.path)) {
            d_->fail(r, it.path, "changed-since-preview", 0);
            r.failed += it.totals.items - 1;
            continue;
        }
        DWORD err = 0;
        if (is_folder(top)) {
            if (!d_->empty_folder(o.h.get(), it.entry, r, progress)) {
                if (top.keep == Entry::goes && !progress.cancel.load()) d_->fail(r, it.path, "dir-not-empty", 0);
                continue;
            }
            err = d_->dispose_folder(o.h.get(), top);
        } else {
            err = d_->dispose(o.h.get(), top);
        }
        o.h.close();
        if (err) d_->fail(r, it.path, code_of_error(err), err);
        else if (!Impl::gone(o.parent.get(), leaf, top.id)) d_->fail(r, it.path, "verify-failed", 0);
        else d_->count(r, top, v.links <= 1, progress);
    }
    for (size_t i = 0; i < p.items.size(); ++i) {
        Live now;
        const uint32_t node = p.entries[p.items[i].entry].node;
        if (node != Entry::kNone && read_live(d_->open[i].parent.get(), now) && now.mtime != d_->open[i].parent_date)
            r.touched.push_back({node, true, seconds(d_->open[i].parent_date), seconds(now.mtime)});
    }
    for (const Entry& e : p.entries)
        if (e.deleted && e.node != Entry::kNone && (e.parent == Entry::kNone || !p.entries[e.parent].deleted))
            r.removed.push_back(e.node);
    if (progress.cancel.load() && r.done.items + r.failed < p.totals.items) r.state = "cancelled";
    else if (r.failed) r.state = r.done.items ? "partial" : "failed";
    d_->open.clear();
    return r;
}

// ------------------------------------------------------------ this computer
Gate gate_of_this_process() {
    Gate g;
    g.supported = true;
    g.elevated = policy_process_elevated();
    DWORD session = 0;
    g.session0 = !ProcessIdToSessionId(GetCurrentProcessId(), &session) || session == 0;
    return g;
}

namespace {
// The one who is signed in at the desktop, who need not be the administrator
// that Volundex runs as.
Handle desktop_token() {
    DWORD pid = 0;
    const HWND w = GetShellWindow();
    if (!w || !GetWindowThreadProcessId(w, &pid)) return Handle();
    Handle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    HANDLE t = nullptr;
    if (!proc || !OpenProcessToken(proc.get(), TOKEN_QUERY | TOKEN_IMPERSONATE | TOKEN_DUPLICATE, &t)) return Handle();
    return Handle(t);
}
std::vector<char> token_user(HANDLE token) {
    DWORD n = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &n);
    std::vector<char> b(n);
    if (!n || !GetTokenInformation(token, TokenUser, b.data(), n, &n)) b.clear();
    return b;
}
std::wstring variable(const wchar_t* name) {
    wchar_t b[1024];
    const DWORD n = GetEnvironmentVariableW(name, b, 1024);
    return n && n < 1024 ? std::wstring(b, n) : std::wstring();
}
DWORD reg_number(HKEY root, const std::wstring& key, const wchar_t* name, bool& there) {
    DWORD v = 0, n = sizeof v;
    there = RegGetValueW(root, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS;
    return v;
}
} // namespace

Roots system_roots() {
    Roots r;
    wchar_t b[MAX_PATH] = {0};
    if (GetSystemWindowsDirectoryW(b, MAX_PATH)) r.never.push_back(b);
    for (const wchar_t* v : {L"SystemRoot", L"windir"})
        if (std::wstring s = variable(v); s.size() > 3) r.never.push_back(s);
    const Handle desktop = desktop_token();
    for (const HANDLE who : {(HANDLE) nullptr, desktop.get()}) {
        if (who == nullptr && !r.high.empty()) break;      // no desktop to ask
        for (const KNOWNFOLDERID* id :
             {&FOLDERID_Profile, &FOLDERID_Desktop, &FOLDERID_Documents, &FOLDERID_Downloads, &FOLDERID_Pictures,
              &FOLDERID_Music, &FOLDERID_Videos, &FOLDERID_RoamingAppData, &FOLDERID_LocalAppData,
              &FOLDERID_LocalAppDataLow, &FOLDERID_StartMenu, &FOLDERID_Startup, &FOLDERID_Public, &FOLDERID_UserProfiles,
              &FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86, &FOLDERID_ProgramFilesCommon, &FOLDERID_ProgramData,
              &FOLDERID_CommonStartMenu, &FOLDERID_CommonStartup}) {
            PWSTR p = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(*id, KF_FLAG_DONT_VERIFY, who, &p)) && p && wcslen(p) > 3) r.high.push_back(p);
            CoTaskMemFree(p);
        }
    }
    return r;
}

Account token_account() {
    Account a;
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return a;
    const Handle own(t);
    const std::vector<char> me = token_user(own.get());
    if (me.empty()) return a;
    const PSID sid = ((const TOKEN_USER*)me.data())->User.Sid;
    LPWSTR s = nullptr;
    if (ConvertSidToStringSidW(sid, &s)) {
        a.sid = wide_to_utf8(s);
        LocalFree(s);
    }
    wchar_t name[256] = {0}, domain[256] = {0};
    DWORD nn = 256, dn = 256;
    SID_NAME_USE use;
    if (LookupAccountSidW(nullptr, sid, name, &nn, domain, &dn, &use))
        a.name = wide_to_utf8(domain[0] ? std::wstring(domain) + L"\\" + name : std::wstring(name));
    else a.name = a.sid;
    if (const Handle d = desktop_token()) {
        const std::vector<char> who = token_user(d.get());
        if (!who.empty()) a.desktop = EqualSid(sid, ((const TOKEN_USER*)who.data())->User.Sid) != 0;
    }
    return a;
}

bool open_recycle_bin() {
    bool ok = false;
    std::thread([&] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        AllowSetForegroundWindow(ASFW_ANY);
        ok = (INT_PTR)ShellExecuteW(nullptr, L"open", L"shell:RecycleBinFolder", nullptr, nullptr, SW_SHOWNORMAL) > 32;
        if (SUCCEEDED(com)) CoUninitialize();
    }).join();
    return ok;
}

// ----------------------------------------------------------- the Recycle Bin
namespace {
BinInfo bin_of(const std::wstring& root) {
    BinInfo b;
    bool there = false;
    const std::wstring policy = L"Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\Explorer";
    if (reg_number(HKEY_LOCAL_MACHINE, policy, L"NoRecycleFiles", there) ||
        reg_number(HKEY_CURRENT_USER, policy, L"NoRecycleFiles", there)) {
        b.code = "recycle-unavailable";
        return b;
    }
    // Ask this first: for a disk whose bin was never used, Windows writes the
    // limit that is read below only now.
    SHQUERYRBINFO q{};
    q.cbSize = sizeof q;
    if (FAILED(SHQueryRecycleBinW(root.c_str(), &q))) {
        b.code = "recycle-unavailable";
        return b;
    }
    b.used = (uint64_t)std::max<__int64>(0, q.i64Size);
    wchar_t vol[MAX_PATH] = {0};
    if (GetVolumeNameForVolumeMountPointW(root.c_str(), vol, MAX_PATH)) {
        const std::wstring v(vol);
        const size_t from = v.find(L'{'), to = v.find(L'}');
        if (from != std::wstring::npos && to != std::wstring::npos) {
            const std::wstring key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\" +
                                     v.substr(from, to - from + 1);
            if (reg_number(HKEY_CURRENT_USER, key, L"NukeOnDelete", there)) {
                b.code = "recycle-unavailable";
                return b;
            }
            b.capacity = (uint64_t)reg_number(HKEY_CURRENT_USER, key, L"MaxCapacity", there) << 20;
            if (there && !b.capacity) b.code = "recycle-unavailable";
        }
    }
    return b;
}

// One move, on a thread of its own. When Explorer hangs, the thread hangs with
// it; whoever cancels gets an answer, and a late wake-up must not delete.
struct Move {
    std::wstring path;
    std::function<bool()> still_the_one;
    std::atomic<bool> given_up{false};
    std::atomic<DWORD> thread{0};
    std::atomic<bool> said_no{false};
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    MoveOutcome out;
};

class Sink final : public IFileOperationProgressSink {
public:
    explicit Sink(Move& m) : m_(m) {}
    HRESULT result = E_FAIL;
    bool asked = false, reported = false, in_bin = false, refused = false;

    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(IFileOperationProgressSink)) { *out = nullptr; return E_NOINTERFACE; }
        *out = static_cast<IFileOperationProgressSink*>(this);
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }   // lives on the stack of move_now()
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP StartOperations() override { return S_OK; }
    STDMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return E_ABORT; }
    STDMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return E_ABORT; }
    STDMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return E_ABORT; }
    STDMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreDeleteItem(DWORD flags, IShellItem*) override {
        asked = true;
        // Without this flag Windows is about to delete for good. Not here.
        const DWORD kRecycleIfPossible = 0x80;             // TSF_DELETE_RECYCLE_IF_POSSIBLE
        refused = !(flags & kRecycleIfPossible);
        return refused || m_.given_up.load() || !m_.still_the_one() ? E_ABORT : S_OK;
    }
    STDMETHODIMP PostDeleteItem(DWORD, IShellItem*, HRESULT hr, IShellItem* now) override {
        reported = true;
        result = hr;
        in_bin = now != nullptr;
        return S_OK;
    }
    STDMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return E_ABORT; }
    STDMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    STDMETHODIMP ResetTimer() override { return S_OK; }
    STDMETHODIMP PauseTimer() override { return S_OK; }
    STDMETHODIMP ResumeTimer() override { return S_OK; }
private:
    Move& m_;
};

MoveOutcome move_now(Move& m) {
    IFileOperation* op = nullptr;
    IShellItem* item = nullptr;
    Sink sink(m);
    DWORD cookie = 0;
    BOOL aborted = FALSE;
    bool performed = false;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    // No question and no window from Windows, and no "page_files" folder along
    // with its "page.html". FOF_NOCONFIRMATION says yes to everything, also to
    // "too big for the Recycle Bin, delete it for good?". FOF_WANTNUKEWARNING
    // takes that one question out, and say_no() answers it.
    if (SUCCEEDED(hr))
        hr = op->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE | FOF_NOCONFIRMATION |
                                   FOF_WANTNUKEWARNING | FOF_SILENT | FOF_NOERRORUI | FOF_NO_CONNECTED_ELEMENTS);
    if (SUCCEEDED(hr)) hr = SHCreateItemFromParsingName(m.path.c_str(), nullptr, IID_PPV_ARGS(&item));
    if (SUCCEEDED(hr)) hr = op->Advise(&sink, &cookie);
    if (SUCCEEDED(hr)) hr = op->DeleteItem(item, nullptr);
    MoveOutcome out;
    if (SUCCEEDED(hr) && !m.still_the_one()) out.code = "changed-since-preview";
    else if (SUCCEEDED(hr) && !m.given_up.load()) {
        performed = true;
        hr = op->PerformOperations();
        op->GetAnyOperationsAborted(&aborted);
    }
    if (cookie) op->Unadvise(cookie);
    if (item) item->Release();
    if (op) op->Release();
    if (!out.code.empty()) return out;
    // Windows has several codes for success; for a delete it is not S_OK.
    if (performed && sink.reported && SUCCEEDED(sink.result) && !sink.in_bin && !sink.refused) out.code = "recycle-not-in-bin";
    else if (sink.refused) out.code = "recycle-unavailable";
    else if (!performed || FAILED(hr) || aborted || !sink.reported || FAILED(sink.result) || !sink.in_bin) {
        const HRESULT why = sink.reported && FAILED(sink.result) ? sink.result : hr;
        out.code = why == HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION) || why == (HRESULT)0x80270027L ? "file-in-use"
                   : why == E_ACCESSDENIED || why == (HRESULT)0x80270021L ? "access-denied" : "recycle-refused-by-shell";
        if (m.said_no.load() && (why == (HRESULT)0x80270000L || why == HRESULT_FROM_WIN32(ERROR_CANCELLED))) {
            out.code = "recycle-refused-by-shell";
            out.message = std::string(code_info(out.code).message) + " It wanted to delete it for good, and Volundex said no.";
        } else if (out.code == "recycle-refused-by-shell") {
            char hex[16];
            snprintf(hex, sizeof hex, "0x%08lX", (unsigned long)why);
            out.message = std::string(code_info(out.code).message) + " (" + hex + ")";
        }
    }
    return out;
}

// The only window that can open on the thread of a move is the question whether
// to delete for good. Closing it means no, and the item stays.
BOOL CALLBACK say_no(HWND w, LPARAM move) {
    if (IsWindowVisible(w)) {
        ((Move*)move)->said_no = true;
        PostMessageW(w, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

MoveOutcome move_to_bin(const std::wstring& path, const std::function<bool()>& still_the_one,
                        const std::atomic<bool>& cancel) {
    auto m = std::make_shared<Move>();
    m->path = path;
    m->still_the_one = still_the_one;
    std::thread([m] {
        m->thread = GetCurrentThreadId();
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const MoveOutcome out = move_now(*m);
        if (SUCCEEDED(com)) CoUninitialize();
        std::lock_guard<std::mutex> g(m->mu);
        m->out = out;
        m->done = true;
        m->cv.notify_all();
    }).detach();
    uint64_t cancelled_at = 0;
    std::unique_lock<std::mutex> g(m->mu);
    while (!m->cv.wait_for(g, std::chrono::milliseconds(50), [&] { return m->done; })) {
        if (const DWORD thread = m->thread.load()) EnumThreadWindows(thread, say_no, (LPARAM)m.get());
        if (!cancel.load()) continue;
        if (!cancelled_at) cancelled_at = GetTickCount64();
        if (GetTickCount64() - cancelled_at < 10000) continue;
        m->given_up = true;
        return {"shell-not-responding", {}};
    }
    return m->out;
}
} // namespace

ShellOps windows_shell() {
    return {bin_of, move_to_bin, [](const std::wstring& at) {
                return at.size() > 3 && at[1] == L':' && path_inside(at, at.substr(0, 3) + L"$Recycle.Bin");
            }};
}

} // namespace volundex::del
