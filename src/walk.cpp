// Volundex - unprivileged parallel directory walker
//
// Uses NtQueryDirectoryFile with FileIdFullDirectoryInformation so that name,
// size, allocation, attributes, timestamps and the file id all arrive in one
// batched kernel call per directory. FindFirstFileExW would need the same
// syscall pattern but returns no allocation size, forcing a per-file open.
//
// The sister format, FileIdBothDirectoryInformation, adds the 8.3 name. Nothing
// here needs that, and NTFS can have to look into the record of every file for
// it: C:\Windows\WinSxS\Manifests with 39,000 files takes 2 s that way and 0.02 s
// this way. It is only asked for on a file system that does not know the other.
//
// Two invariants make the result reproducible and bounded, and both used to be
// violated:
//
//   * every dedupe and cycle key is (volume serial, file reference number). The
//     serial is what stops a followed mount point from welding unrelated files on
//     two volumes into one false hardlink, and the directory's own key is what
//     lets a junction loop be recognised instead of walked forever;
//   * which name of a multi-name inode owns its bytes is decided after the walk,
//     from the paths alone (Tree hardlink_owner), so thread scheduling cannot move
//     bytes between directories between two scans of an unchanged tree.
//
// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include "query.h"
#include <windows.h>
#include <winternl.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000
#endif

namespace volundex {

// tree.cpp decides which name of an inode owns the inode's bytes. Declared here
// rather than in common.h because common.h belongs to the NTFS side of this
// change; owner_selftest covers the rule itself (attribution/*).
uint32_t hardlink_owner(const Tree& tree, const std::vector<uint32_t>& names);

std::atomic<bool> g_walk_test_83_only{false};

namespace {

constexpr int kFileIdBothDirectoryInformation = 37;   // FILE_INFORMATION_CLASS value, NOT 10
constexpr int kFileIdFullDirectoryInformation = 38;
constexpr NTSTATUS kStatusBufferOverflow = (NTSTATUS)0x80000005L;
constexpr NTSTATUS kStatusNoMoreFiles    = (NTSTATUS)0x80000006L;

// Hard ceilings. The visit set catches a cycle on every volume that can report
// file ids, but a filesystem that cannot (FAT, some redirectors) gets no such
// protection, and with no cap the walk grows until the process is killed. 40 M
// nodes is ~1.6 GB of Node plus the name blob: well past a 20 M-entry Windows
// volume and well short of exhausting a workstation.
constexpr uint64_t kMaxNodes = 40ull * 1000 * 1000;
// The depth ceiling is a policy constant shared with the CLI (common.h
// kWalkMaxDepth): --depth validates to the same number. 4096 levels of
// \\?\-prefixed path is ~25 KB of name, far past any real volume, and a tree
// that reaches the cap is reported loudly (note_depth_stop), not truncated
// in silence.
constexpr uint32_t kMaxDepth = kWalkMaxDepth;

typedef struct _DNDR_DIR_INFO {
    ULONG          NextEntryOffset;
    ULONG          FileIndex;
    LARGE_INTEGER  CreationTime;
    LARGE_INTEGER  LastAccessTime;
    LARGE_INTEGER  LastWriteTime;
    LARGE_INTEGER  ChangeTime;
    LARGE_INTEGER  EndOfFile;
    LARGE_INTEGER  AllocationSize;
    ULONG          FileAttributes;
    ULONG          FileNameLength;
    ULONG          EaSize;
    LARGE_INTEGER  FileId;
    WCHAR          FileName[1];
} DNDR_DIR_INFO;
// The same with the 8.3 name in between. Everything before it is in one place.
typedef struct _DNDR_DIR_INFO_83 {
    ULONG          Same[17];
    CCHAR          ShortNameLength;
    WCHAR          ShortName[12];
    LARGE_INTEGER  FileId;
    WCHAR          FileName[1];
} DNDR_DIR_INFO_83;
static_assert(offsetof(DNDR_DIR_INFO, EaSize) == 64 && offsetof(DNDR_DIR_INFO, FileId) == 72 &&
              offsetof(DNDR_DIR_INFO, FileName) == 80 && offsetof(DNDR_DIR_INFO_83, FileId) == 96 &&
              offsetof(DNDR_DIR_INFO_83, FileName) == 104);

typedef NTSTATUS(NTAPI* PFN_NtQueryDirectoryFile)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK,
                                                  PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN,
                                                  PUNICODE_STRING, BOOLEAN);

// A file system says in one of these ways that it does not know a format.
bool unknown_format(NTSTATUS st) {
    return st == (NTSTATUS)0xC0000003L || st == (NTSTATUS)0xC0000002L || st == (NTSTATUS)0xC00000BBL ||
           st == (NTSTATUS)0xC000000DL || st == (NTSTATUS)0xC0000010L;
}

typedef NTSTATUS(NTAPI* PFN_NtCreateFile)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                          PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);

// Opens a folder from the handle of the one it is in. By its full path Windows
// goes through every folder above it again, which adds up in a deep tree.
HANDLE open_below(HANDLE parent, const wchar_t* name, size_t chars) {
    static const PFN_NtCreateFile create =
        (PFN_NtCreateFile)(void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
    if (!create || !chars || chars > 255) return INVALID_HANDLE_VALUE;
    UNICODE_STRING leaf;
    leaf.Buffer = const_cast<wchar_t*>(name);
    leaf.Length = leaf.MaximumLength = (USHORT)(chars * sizeof(wchar_t));
    OBJECT_ATTRIBUTES at;
    InitializeObjectAttributes(&at, &leaf, OBJ_CASE_INSENSITIVE, parent, nullptr);
    IO_STATUS_BLOCK io{};
    HANDLE h = nullptr;
    // CreateFileW asks for FILE_READ_ATTRIBUTES by itself; this call does not.
    const NTSTATUS st = create(&h, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &at, &io, nullptr, 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                               FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT | FILE_OPEN_FOR_BACKUP_INTENT |
                                   FILE_OPEN_REPARSE_POINT, nullptr, 0);
    return st >= 0 && h ? h : INVALID_HANDLE_VALUE;
}

// For the self-test: a file system that only knows the format with 8.3 names.
PFN_NtQueryDirectoryFile g_real_query = nullptr;
NTSTATUS NTAPI only_with_83(HANDLE h, HANDLE e, PVOID r, PVOID x, PIO_STATUS_BLOCK io, PVOID buf, ULONG n,
                            FILE_INFORMATION_CLASS format, BOOLEAN one, PUNICODE_STRING mask, BOOLEAN restart) {
    if ((int)format != kFileIdBothDirectoryInformation) return (NTSTATUS)0xC0000003L;
    return g_real_query(h, e, r, x, io, buf, n, format, one, mask, restart);
}

PFN_NtQueryDirectoryFile resolve_query() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) ntdll = LoadLibraryW(L"ntdll.dll");
    if (!ntdll) return nullptr;
    return (PFN_NtQueryDirectoryFile)(void*)GetProcAddress(ntdll, "NtQueryDirectoryFile");
}

std::wstring long_path(const std::wstring& p) {
    if (p.size() >= 4 && p.compare(0, 4, L"\\\\?\\") == 0) return p;
    if (p.size() >= 2 && p[0] == L'\\' && p[1] == L'\\') return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

int64_t filetime_to_unix(LONGLONG ft) {
    if (ft <= 0) return 0;
    return (int64_t)((ft - 116444736000000000LL) / 10000000LL);
}

// Is FileId in this information class a real per-volume inode number?
//
// On NTFS it is the file reference number, so the same id in two directories
// really does mean two names for one inode and hardlink de-duplication is
// sound. FAT/exFAT report a directory-entry index that restarts in every
// directory, so trusting it there would weld unrelated files together and
// under-count the volume - worse than the double count we are fixing. The same
// answer decides whether a directory's id may be used to detect a cycle, so a
// volume that cannot identify its files never produces false "already walked"
// errors either. Anything we cannot identify keeps the caller's setting.
bool volume_has_stable_file_ids(const std::wstring& root) {
    wchar_t vol[MAX_PATH * 4];
    if (!GetVolumePathNameW(root.c_str(), vol, (DWORD)(MAX_PATH * 4))) return true;
    wchar_t fs[MAX_PATH + 1] = {0};
    if (!GetVolumeInformationW(vol, nullptr, 0, nullptr, nullptr, nullptr,
                               fs, (DWORD)(MAX_PATH + 1)))
        return true;
    return _wcsicmp(fs, L"NTFS") == 0;
}

// (volume serial, file reference number) -> node, open-addressed.
//
// The walk needs this map twice: to recognise a second name for an inode it has
// already counted, and to recognise a directory it has already read. A node-based
// unordered_set of the same pairs costs ~48 B per entry (key, next pointer,
// cached hash, bucket); two parallel arrays cost 16, and a Windows volume has
// millions of files. Keeping the claim and the answer in one probe sequence is
// also what makes "who owns this inode" atomic under the batch lock.
class IdTable {
public:
    static constexpr uint32_t kMissing = 0xFFFFFFFFu;   // never a node id

    uint32_t find(uint64_t id, uint32_t vol) const {
        if (!mask_) return kMissing;
        for (size_t i = probe(id, vol);; i = (i + 1) & mask_) {
            if (node_[i] == kMissing) return kMissing;
            if (fid_[i] == id && vol_[i] == vol) return node_[i];
        }
    }

    // Records id -> node. Returns true when the key was already present, and
    // then reports the node recorded first.
    bool claim(uint64_t id, uint32_t vol, uint32_t node, uint32_t& first) {
        if (!mask_ || (used_ + 1) * 10 > mask_ * 6) grow();   // load factor 0.6
        for (size_t i = probe(id, vol);; i = (i + 1) & mask_) {
            if (node_[i] == kMissing) {
                fid_[i] = id;
                vol_[i] = vol;
                node_[i] = node;
                ++used_;
                return false;
            }
            if (fid_[i] == id && vol_[i] == vol) {
                first = node_[i];
                return true;
            }
        }
    }

    size_t size() const { return used_; }

private:
    // splitmix64 finaliser, then linear probing. Ids are not sequential across a
    // volume, and the volume serial is mixed in so two volumes sharing a low
    // word cannot collide.
    static size_t hash_of(uint64_t id, uint32_t vol) {
        uint64_t k = id ^ ((uint64_t)vol * 0x9E3779B97F4A7C15ull);
        k += 0x9E3779B97F4A7C15ull;
        k = (k ^ (k >> 30)) * 0xBF58476D1CE4E5B9ull;
        k = (k ^ (k >> 27)) * 0x94D049BB133111EBull;
        return (size_t)(k ^ (k >> 31));
    }
    size_t probe(uint64_t id, uint32_t vol) const { return hash_of(id, vol) & mask_; }

    // Built beside the live table and swapped in, so a failed allocation leaves
    // the old table intact rather than half-emptied by a swap.
    void grow() {
        const size_t want = mask_ ? (mask_ + 1) * 2 : 4096;
        std::vector<uint64_t> nf(want, 0);
        std::vector<uint32_t> nv(want, 0), nn(want, kMissing);
        const size_t nmask = want - 1;
        size_t nused = 0;
        for (size_t i = 0; i < node_.size(); ++i) {
            if (node_[i] == kMissing) continue;
            size_t j = hash_of(fid_[i], vol_[i]) & nmask;
            while (nn[j] != kMissing) j = (j + 1) & nmask;
            nf[j] = fid_[i];
            nv[j] = vol_[i];
            nn[j] = node_[i];
            ++nused;
        }
        fid_.swap(nf);
        vol_.swap(nv);
        node_.swap(nn);
        mask_ = nmask;
        used_ = nused;
    }

    std::vector<uint64_t> fid_;
    std::vector<uint32_t> vol_, node_;
    size_t mask_ = 0;   // capacity - 1; 0 until the first claim
    size_t used_ = 0;
};

struct Job {
    uint32_t     node;
    std::wstring path;
    // Open the path after resolving a reparse point. Set for a reparse-point
    // directory when --follow-reparse is on, and always for the scan root,
    // which is what makes the option do what it says.
    bool         follow = false;
    LiveTotals::Cell* cell = nullptr;   // running total this folder counts into
    // The folder above, still open. Only the job that the same worker does next
    // has it, so there is one more open handle for each worker and no pile.
    std::shared_ptr<void> above = nullptr;
};

struct Queue {
    std::deque<Job> q;
    std::mutex mu;
    std::condition_variable cv;
    uint64_t pending = 1;   // dirs queued or in flight
    bool stop = false;

    void push(Job j) {
        {
            std::lock_guard<std::mutex> g(mu);
            q.push_back(std::move(j));
        }
        cv.notify_one();
    }
    bool pop(Job& out) {
        std::unique_lock<std::mutex> lk(mu);
        cv.wait(lk, [&] { return stop || !q.empty() || pending == 0; });
        if (stop || q.empty()) return false;
        out = std::move(q.front());
        q.pop_front();
        return true;
    }
    void finish_one() {
        bool last = false;
        {
            std::lock_guard<std::mutex> g(mu);
            if (pending) --pending;
            last = (pending == 0);
        }
        if (last) cv.notify_all();
    }
    // Abandon the walk: queued jobs are dropped rather than drained, so a cap
    // that trips at 40 M entries does not keep 64 workers busy adding 40 M more.
    void stop_all() {
        {
            std::lock_guard<std::mutex> g(mu);
            stop = true;
        }
        cv.notify_all();
    }
};

struct Ctx {
    const ScanOptions* opt = nullptr;
    Tree*              tree = nullptr;
    ScanStats*         st = nullptr;
    Queue              queue;
    // Only the root job writes this. Inspect it once every worker has joined.
    std::string        root_failure;
    std::atomic<bool>* cancel = nullptr;
    std::vector<std::wstring> excludes;
    std::mutex         heavy;    // serialises namespace + name-blob growth
    // Typed exclusion predicate (query language), compiled once per worker
    // because Query's I/O caches are not thread-safe. Empty means no rule.
    std::string        exclude_query;
    // File reference numbers already counted into the tree, keyed with the
    // volume serial so a followed mount point cannot merge two volumes' files.
    //
    // Deliberately guarded by `heavy` rather than a mutex of its own: the walker
    // already holds that lock across a whole kernel batch, so membership costs
    // no extra synchronisation and there is no second lock to order against
    // `heavy`. A per-batch lock is also what makes the check atomic with the
    // add_node that claims the inode, so two workers can never both believe
    // they are the first name of the same file.
    IdTable ids;
    // Directories already read, same key. Presence means "the walk has been
    // here", which is how a junction that resolves to an ancestor is caught.
    IdTable visited;
    // Extra names of an inode, resolved into one owner after the walk (M6). One
    // record per name that was not the first one seen, so a tree without
    // hardlinks pays nothing but the vector's own header.
    struct DupName {
        uint64_t id;
        uint32_t vol;
        uint32_t node;
        uint64_t size, alloc;   // what the folder says under this name
    };
    std::vector<DupName> dups;
    // volume serial -> "this filesystem reports real inode numbers". A followed
    // junction can bring a second volume into the same scan, so the answer is
    // per volume rather than per scan.
    std::vector<std::pair<uint32_t, bool>> vol_ids_stable;
    std::mutex         meta;     // guards vol_ids_stable only
    bool               want_dedupe = false;   // opt->dedupe_hardlinks
    std::atomic<bool>  cap_hit{false};
};

// Glob against the leaf name, and against the full path only when the pattern
// itself contains a separator. Keeping the common case allocation-free matters
// because this runs for every entry while the batch lock is held.
bool excluded(const Ctx& c, const std::wstring& dir, const wchar_t* leaf, size_t leaf_len) {
    if (c.excludes.empty()) return false;
    std::wstring lf(leaf, leaf_len);
    for (const auto& pat : c.excludes) {
        if (match_glob(pat, lf)) return true;
        if (pat.find(L'\\') != std::wstring::npos) {
            std::wstring full = dir;
            if (!full.empty() && full.back() != L'\\') full.push_back(L'\\');
            full += lf;
            if (match_glob(pat, full)) return true;
        }
    }
    return false;
}

// Does this volume's FileId carry a real inode number? Asked once per volume; the
// answer is idempotent, so a second worker reaching the same volume only saves a
// second query.
bool volume_ids_stable(Ctx& c, uint32_t vol, const std::wstring& dir) {
    {
        std::lock_guard<std::mutex> g(c.meta);
        for (const auto& v : c.vol_ids_stable)
            if (v.first == vol) return v.second;
    }
    const bool stable = volume_has_stable_file_ids(dir);
    {
        std::lock_guard<std::mutex> g(c.meta);
        for (const auto& v : c.vol_ids_stable)
            if (v.first == vol) return v.second;
        c.vol_ids_stable.emplace_back(vol, stable);
    }
    return stable;
}

// Record one read failure against BOTH the scan-wide counter and the directory
// node it happened on, so exports can show which folder could not be read
// instead of only a global total. `node` is always a directory node that
// already exists; the owning worker is the only writer for its subtree.
void note_error_at(Ctx& c, uint32_t node, const std::string& msg) {
    c.st->note_error(msg);
    // size() also reads shared state. Other workers can be growing the arena.
    std::lock_guard<std::mutex> g(c.heavy);
    if (node < c.tree->nodes.size()) ++c.tree->nodes[node].errors;
}

struct Child {
    uint32_t     node;
    std::wstring path;
    bool         follow;
    LiveTotals::Cell* cell;
};

// Evaluate the typed exclusion predicate for the node just appended at the
// end of the arena. Returns true when the node must be dropped (and then
// removes it + its interned name, restoring the parent's child list). Must be
// called with the batch lock held.
bool exclude_new_node(Ctx& c, Query* exq, uint32_t id, const std::wstring& path,
                      size_t old_names_size) {
    if (!exq) return false;
    Query::NodeView v;
    v.t = c.tree;
    v.id = id;
    v.node = &c.tree->nodes[id];
    v.wpath = exq->needs_path() ? &path : nullptr;
    const bool hit = exq->matches(v);
    if (!hit) return false;

    Node& n = c.tree->nodes[id];
    const uint32_t p = n.parent;
    if (p < c.tree->nodes.size()) {
        if (c.tree->nodes[p].first_child == id) {
            c.tree->nodes[p].first_child = n.next_sib;
            if (n.next_sib != Node::kNoNode) c.tree->nodes[n.next_sib].prev_sib = Node::kNoNode;
        } else {
            if (n.prev_sib != Node::kNoNode) c.tree->nodes[n.prev_sib].next_sib = n.next_sib;
            if (n.next_sib != Node::kNoNode) c.tree->nodes[n.next_sib].prev_sib = n.prev_sib;
        }
    }
    c.tree->nodes.pop_back();
    c.tree->names.resize(old_names_size);
    // The id just removed will be reused by the next entry; cached owner/attr/
    // metadata answers keyed by id must not survive.
    exq->reset_caches();
    return true;
}

// `next` receives one of the folders found here, and the worker goes on with it
// instead of queueing it. With a plain queue a long chain of folders moves one
// level per round of the whole queue, and is then walked alone at the end: on a
// drive with two chains of 4,000 levels the last 0.2% took half of the time.
void enumerate(Ctx& c, Job& job, PFN_NtQueryDirectoryFile query, std::vector<char>& buf,
               Query* exq, Job& next, bool& has_next) {
    std::wstring dir = long_path(scanned_file(job.path));
    DWORD flags = FILE_FLAG_BACKUP_SEMANTICS;
    // Not setting FILE_FLAG_OPEN_REPARSE_POINT is what makes CreateFileW resolve
    // the link. The old code always set it, so a junction opened as the reparse
    // point itself, enumerated as an empty directory, and --follow-reparse
    // silently did nothing.
    if (!job.follow) flags |= FILE_FLAG_OPEN_REPARSE_POINT;
    HANDLE h = INVALID_HANDLE_VALUE;
    if (job.above && !job.follow && dir.size() < 32000) {
        const size_t slash = job.path.find_last_of(L'\\');
        if (slash != std::wstring::npos)
            h = open_below(job.above.get(), job.path.c_str() + slash + 1, job.path.size() - slash - 1);
    }
    job.above.reset();
    // Also after a "no" from above: this one says why in a Windows error number.
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, flags, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError(); // capture before conversion or allocation
        if (code == ERROR_ACCESS_DENIED)
            c.st->denied_opens.fetch_add(1, std::memory_order_relaxed);
        const std::string reason = code == ERROR_ACCESS_DENIED ? "access denied" : "cannot open directory";
        const std::string msg = reason + " (Windows error " + std::to_string(code) + "): " + wide_to_utf8(job.path);
        if (job.node == 0) c.root_failure = msg;
        note_error_at(c, job.node, msg);
        return;
    }
    const std::shared_ptr<void> open(h, CloseHandle);

    // Identity of the directory about to be read. It supplies the volume serial
    // that qualifies every dedupe key below, and for a followed reparse point it
    // is the *target's* identity, which is what makes a loop visible. Failing to
    // read it costs de-duplication and cycle detection for this one directory -
    // the depth cap still bounds it - so the walk carries on instead of dropping
    // a whole subtree.
    BY_HANDLE_FILE_INFORMATION info{};
    uint32_t vol = 0;
    uint64_t dir_id = 0;
    const bool identified = GetFileInformationByHandle(h, &info) != 0;
    if (identified) {
        vol = (uint32_t)info.dwVolumeSerialNumber;
        dir_id = ((uint64_t)info.nFileIndexHigh << 32) | (uint64_t)info.nFileIndexLow;
    } else {
        const DWORD code = GetLastError();
        note_error_at(c, job.node, "id: " + wide_to_utf8(job.path) + " err=" + std::to_string(code));
    }
    const bool stable = identified && volume_ids_stable(c, vol, scanned_file(job.path));

    if (stable && dir_id != 0) {
        bool already = false;
        {
            // Under the batch lock for the same reason as the inode table: the
            // table must have exactly one writer at a time, and the claim has to
            // be atomic with "the walk is now reading this directory" so two
            // workers cannot both start the same subtree.
            std::lock_guard<std::mutex> g(c.heavy);
            uint32_t seen = 0;
            // The parent's list has an older date for a folder until someone
            // opens it. The handle has the true one, and it is already here.
            if (!job.follow && job.node < c.tree->nodes.size())
                c.tree->nodes[job.node].mtime =
                    filetime_to_unix((LONGLONG)(((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) |
                                                info.ftLastWriteTime.dwLowDateTime));
            try {
                already = c.visited.claim(dir_id, vol, 0, seen);
            } catch (const std::bad_alloc&) {
                already = false;   // no memory for the guard: the caps still bound the walk
            }
        }
        if (already) {
            // A reparse point that resolves to a directory this walk has already
            // read: an ancestor (a junction loop) or a second name for the same
            // directory. That subtree is already in the tree, so reading it again
            // could only inflate totals - and without this check the walk grows
            // until the process dies (M8).
            note_error_at(c, job.node, "reparse cycle: " + wide_to_utf8(job.path) +
                             " resolves to a directory already walked");
            return;
        }
    }
    const bool dedupe = c.want_dedupe && stable;

    // The preview has a row for every folder below the root and below those;
    // anything deeper counts into the row it lies under.
    const bool at_root = c.opt->live && job.node == 0;
    const bool split = at_root || (job.cell && !job.cell->parent);

    BOOLEAN restart = TRUE;
    int format = kFileIdFullDirectoryInformation;
    for (;;) {
        if (c.cancel && c.cancel->load(std::memory_order_relaxed)) break;
        if (c.cap_hit.load(std::memory_order_relaxed)) break;
        IO_STATUS_BLOCK iosb{};
        NTSTATUS st = query(h, nullptr, nullptr, nullptr, &iosb, buf.data(), (ULONG)buf.size(),
                            (FILE_INFORMATION_CLASS)format, FALSE, nullptr, restart);
        if (restart && format == kFileIdFullDirectoryInformation && unknown_format(st)) {
            format = kFileIdBothDirectoryInformation;
            continue;
        }
        restart = FALSE;
        if (st == kStatusNoMoreFiles) break;
        if (st != 0 && st != kStatusBufferOverflow) {
            const std::string msg = "cannot enumerate directory (NTSTATUS " +
                                    std::to_string((long)st) + "): " + wide_to_utf8(job.path);
            if (job.node == 0) c.root_failure = msg;
            note_error_at(c, job.node, msg);
            break;
        }
        auto* p = (DNDR_DIR_INFO*)buf.data();
        std::vector<Child> subdirs;
        bool capped = false;
        uint64_t live_bytes = 0, live_alloc = 0, live_files = 0, live_dirs = 0;
        {
            // One lock acquisition per kernel batch rather than per entry: at
            // 16 workers this is the difference between ~120k and ~500k
            // entries/s, because every add_node otherwise serialises the pool.
            std::lock_guard<std::mutex> batch_lock(c.heavy);
            for (;;) {
                const size_t name_chars = p->FileNameLength / sizeof(WCHAR);
                const bool with_83 = format == kFileIdBothDirectoryInformation;
                const WCHAR* const name = with_83 ? ((const DNDR_DIR_INFO_83*)p)->FileName : p->FileName;
                const uint64_t fid = (uint64_t)(with_83 ? ((const DNDR_DIR_INFO_83*)p)->FileId : p->FileId).QuadPart;
                const bool dot = name_chars == 1 && name[0] == L'.';
                const bool dotdot = name_chars == 2 && name[0] == L'.' && name[1] == L'.';
                if (!dot && !dotdot) {
                    // Arena ceiling: the tree cannot be represented past this
                    // point, so the walk stops and says so rather than being
                    // killed by the OS an hour into a fleet scan.
                    if (c.tree->nodes.size() >= kMaxNodes) {
                        capped = true;
                        if (!c.cap_hit.exchange(true)) {
                            c.st->note_error("entry cap: more than " + std::to_string(kMaxNodes) +
                                             " entries at " + wide_to_utf8(job.path));
                            if (job.node < c.tree->nodes.size()) ++c.tree->nodes[job.node].errors;
                        }
                        c.queue.stop_all();
                        break;
                    }
                    const DWORD attr = p->FileAttributes;
                    const bool is_dir = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;

                    c.st->entries.fetch_add(1, std::memory_order_relaxed);
                    if (excluded(c, job.path, name, name_chars)) {
                        c.st->filtered.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        uint16_t flags = 0;
                        if (is_dir) flags |= NF_DIR;
                        if (attr & FILE_ATTRIBUTE_REPARSE_POINT) flags |= NF_REPARSE;
                        if (attr & FILE_ATTRIBUTE_HIDDEN) flags |= NF_HIDDEN;
                        if (attr & FILE_ATTRIBUTE_SYSTEM) flags |= NF_SYSTEM;
                        if (attr & FILE_ATTRIBUTE_COMPRESSED) flags |= NF_COMPRESSED;
                        if (attr & FILE_ATTRIBUTE_SPARSE_FILE) flags |= NF_SPARSE;

                        const uint64_t logical = is_dir ? 0 : (uint64_t)std::max<LONGLONG>(0, p->EndOfFile.QuadPart);
                        const uint64_t on_disk = is_dir ? 0 : (uint64_t)std::max<LONGLONG>(0, p->AllocationSize.QuadPart);

                        const size_t old_names_size = c.tree->names.size();
                        const uint32_t id = c.tree->add_node(job.node, name, name_chars, flags);
                        Node& n = c.tree->nodes[id];
                        n.size = logical;
                        n.alloc = on_disk;
                        n.mtime = filetime_to_unix(p->LastWriteTime.QuadPart);
                        n.ctime = filetime_to_unix(p->CreationTime.QuadPart);
                        // Typed exclusion rules are applied to the entry BEFORE
                        // any child directory is queued: an excluded folder is
                        // never descended into and its bytes never enter a total.
                        if (exq) {
                            std::wstring child_path = job.path;
                            if (!child_path.empty() && child_path.back() != L'\\') child_path.push_back(L'\\');
                            child_path.append(name, name_chars);
                            if (exclude_new_node(c, exq, id, child_path, old_names_size)) {
                                c.st->filtered.fetch_add(1, std::memory_order_relaxed);
                                goto next_entry;
                            }
                        }

                        // A second name for an inode that is already in the
                        // tree. The id table is touched only while the batch lock
                        // is held (see Ctx::ids), so claiming an inode and adding
                        // its node are one indivisible step. Directories are never
                        // deduped: NTFS cannot hardlink them, and a reparse-point
                        // directory has its own id.
                        bool dup_link = false;
                        if (!is_dir && dedupe) {
                            // 0 means the filesystem did not supply an id; an
                            // unknown id must never be treated as a duplicate.
                            if (fid != 0) {
                                uint32_t owner = Node::kNoNode;
                                // Losing the id only costs the old behaviour of
                                // counting the bytes twice; letting bad_alloc
                                // escape would kill the worker thread and with it
                                // the scan. The record is what lets the post-pass
                                // move the bytes to the name the rule chooses.
                                try {
                                    dup_link = c.ids.claim(fid, vol, id, owner);
                                    if (dup_link) c.dups.push_back(Ctx::DupName{fid, vol, id, logical, on_disk});
                                } catch (const std::bad_alloc&) {
                                    // Keep whatever the claim decided: a name known
                                    // to be a second name must stay weightless even
                                    // if it could not be recorded.
                                }
                            }
                        }

                        if (is_dir) {
                            c.st->dirs.fetch_add(1, std::memory_order_relaxed);
                            ++live_dirs;
                            const uint32_t depth = n.depth;
                            const bool too_deep = depth >= kMaxDepth;
                            const bool descend =
                                (!(flags & NF_REPARSE) || c.opt->follow_reparse) && !too_deep &&
                                (c.opt->max_depth == 0 || depth < (uint32_t)c.opt->max_depth);
                            if (descend) {
                                std::wstring child = job.path;
                                if (!child.empty() && child.back() != L'\\') child.push_back(L'\\');
                                child.append(name, name_chars);
                                LiveTotals::Cell* cell = job.cell;
                                if (split) {
                                    LiveTotals::Cell* own =
                                        c.opt->live->add(job.cell, name, name_chars, true);
                                    if (own) cell = own;
                                }
                                subdirs.push_back(Child{id, std::move(child),
                                                        (flags & NF_REPARSE) != 0, cell});
                            } else if (too_deep) {
                                // Every dir the cap refused is one count; the
                                // prose is kept once so a pathological tree
                                // cannot flood the log. note_depth_stop, not
                                // note_error: nothing failed to be read here,
                                // and "access denied or vanished" would lie.
                                // The stopping path is trimmed for display: a
                                // 4096-deep chain is a 25 KB string, and the
                                // message must stay readable.
                                std::string at = wide_to_utf8(job.path);
                                if (at.size() > 160)
                                    at = at.substr(0, 157) + "...";
                                c.st->note_depth_stop(
                                    "depth cap: more than " + std::to_string(kMaxDepth) +
                                    " levels below the root, stopped at " + at +
                                    "; deeper entries are missing from this report");
                            }
                        } else if (dup_link) {
                            n.flags |= NF_HARDLINK;
                            n.size = 0;
                            n.alloc = 0;
                            // Same accounting as the MFT engine: exactly one name
                            // of an inode carries its bytes (which one is settled
                            // after the walk), so the extra name is flagged,
                            // weightless, and recorded as bytes the totals did not
                            // double count. That is what stops WinSxS hardlinks
                            // from inflating C:\Windows by several GB.
                            c.st->links.fetch_add(1, std::memory_order_relaxed);
                            c.st->link_saved.fetch_add(logical, std::memory_order_relaxed);
                        } else {
                            c.st->files.fetch_add(1, std::memory_order_relaxed);
                            c.st->bytes.fetch_add(logical, std::memory_order_relaxed);
                            live_bytes += logical;
                            live_alloc += on_disk;
                            ++live_files;
                            if (at_root && logical >= LiveTotals::kBigFile)
                                LiveTotals::count(c.opt->live->add(nullptr, name, name_chars, false),
                                                  logical, on_disk, 0, 0);
                        }
                    }
                }
            next_entry:
                if (!p->NextEntryOffset) break;
                p = (DNDR_DIR_INFO*)((char*)p + p->NextEntryOffset);
            }
        }
        LiveTotals::count(job.cell, live_bytes, live_alloc, live_files, live_dirs);
        if (capped) break;
        if (!subdirs.empty()) {
            {
                std::lock_guard<std::mutex> g(c.queue.mu);
                for (auto& sd : subdirs) {
                    ++c.queue.pending;
                    Job found{sd.node, std::move(sd.path), sd.follow, sd.cell};
                    if (has_next) { c.queue.q.push_back(std::move(found)); continue; }
                    found.above = open;
                    next = std::move(found);
                    has_next = true;
                }
            }
            c.queue.cv.notify_all();
        }
    }
}

// The owner of an inode's bytes, chosen after the walk from the tree alone (M6).
//
// Which name the walker counted first is a scheduling accident: two workers
// reading neighbouring directories race, so WinSxS and its peers landed in a
// different directory on every scan and a weekly diff reported growth that never
// happened. Every extra name was recorded under the batch lock; here the inode's
// bytes are handed to the name with the smallest full path (Tree hardlink_owner)
// and every other name is left flagged and weightless, so the totals depend only
// on the tree's contents.
//
// The names can disagree about the size: NTFS refreshes the copy in a folder only
// for the name a file was changed under. The name changed last is right, and on a
// tie the larger size, whichever name was seen first. (On WinSxS the first name
// made the space on disk differ by some KB between two scans.)
void resolve_hardlinks(Ctx& c, Tree& tree) {
    if (c.dups.empty()) return;
    std::sort(c.dups.begin(), c.dups.end(), [](const Ctx::DupName& a, const Ctx::DupName& b) {
        if (a.vol != b.vol) return a.vol < b.vol;
        if (a.id != b.id) return a.id < b.id;
        return a.node < b.node;
    });

    std::vector<uint32_t> names;
    for (size_t i = 0; i < c.dups.size();) {
        size_t j = i;
        while (j < c.dups.size() && c.dups[j].vol == c.dups[i].vol && c.dups[j].id == c.dups[i].id)
            ++j;
        names.clear();
        uint64_t size = 0, alloc = 0;
        int64_t newest = INT64_MIN;
        auto offer = [&](int64_t mtime, uint64_t s, uint64_t a) {
            if (mtime < newest || (mtime == newest && (a < alloc || (a == alloc && s <= size)))) return;
            newest = mtime;
            size = s;
            alloc = a;
        };
        // The name the walker counted first still holds the bytes; the rest are
        // the flagged, weightless names recorded above.
        const uint32_t first = c.ids.find(c.dups[i].id, c.dups[i].vol);
        if (first != IdTable::kMissing && first < tree.nodes.size()) {
            names.push_back(first);
            offer(tree.nodes[first].mtime, tree.nodes[first].size, tree.nodes[first].alloc);
        }
        const uint64_t counted = size;
        for (size_t k = i; k < j; ++k) {
            const uint32_t id = c.dups[k].node;
            if (id >= tree.nodes.size()) continue;
            names.push_back(id);
            offer(tree.nodes[id].mtime, c.dups[k].size, c.dups[k].alloc);
        }
        c.st->bytes.fetch_add(size - counted, std::memory_order_relaxed);   // wraps when it shrinks
        const uint32_t owner = hardlink_owner(tree, names);
        if (owner != Node::kNoNode) {
            for (uint32_t id : names) {
                tree.nodes[id].size = 0;
                tree.nodes[id].alloc = 0;
                tree.nodes[id].flags |= NF_HARDLINK;
            }
            Node& o = tree.nodes[owner];
            o.size = size;
            o.alloc = alloc;
            o.flags = (uint16_t)(o.flags & ~NF_HARDLINK);
            for (uint32_t id : names)
                if (id != owner) tree.links.push_back({id, owner});
        }
        i = j;
    }
}

bool walk_impl(const ScanOptions& opt, Tree& tree, ScanStats& st, std::string& err,
               std::atomic<bool>* cancel) {
    PFN_NtQueryDirectoryFile query = resolve_query();
    if (!query) { err = "NtQueryDirectoryFile unavailable"; return false; }
    if (g_walk_test_83_only) {
        g_real_query = query;
        query = only_with_83;
    }

    Ctx ctx;
    ctx.opt = &opt;
    ctx.tree = &tree;
    ctx.st = &st;
    ctx.cancel = cancel;
    // opt.dedupe_hardlinks says what the user wants; each volume decides whether
    // the id in the record can carry it (see volume_ids_stable, asked once per
    // volume because --follow-reparse can bring a second one into the walk).
    ctx.want_dedupe = opt.dedupe_hardlinks;
    for (const auto& e : opt.excludes) ctx.excludes.push_back(utf8_to_wide(e));
    ctx.exclude_query = opt.exclude_query;

    if (tree.nodes.empty()) tree.clear();
    // Root node is created by the caller; make sure it carries the label we expect.
    if (tree.nodes.size() == 1) {
        std::wstring root_name = opt.path;
        tree.nodes[0].name_off = 0;
        tree.nodes[0].name_len = (uint32_t)root_name.size();
        tree.names.assign(root_name);
        tree.nodes[0].flags = NF_DIR;
    }

    int threads = opt.threads > 0 ? opt.threads : (int)std::thread::hardware_concurrency();
    threads = std::clamp(threads, 1, 64);

    std::vector<std::thread> pool;
    pool.reserve((size_t)threads);
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back([&ctx, query] {
            std::vector<char> buf(1024 * 1024);   // 1 MiB batch per worker
            std::unique_ptr<Query> exq;
            if (!ctx.exclude_query.empty()) {
                QueryError qe;
                exq = Query::compile(ctx.exclude_query, qe);
            }
            for (;;) {
                Job job;
                if (!ctx.queue.pop(job)) break;
                for (bool more = true; more;) {
                    Job next;
                    bool has_next = false;
                    enumerate(ctx, job, query, buf, exq.get(), next, has_next);
                    ctx.queue.finish_one();
                    // After the entry cap nothing is drained any more; see stop_all().
                    more = has_next && !ctx.cap_hit.load(std::memory_order_relaxed);
                    if (more) job = std::move(next);
                }
            }
        });
    }
    // The root is always followed: naming a junction means its contents. Only
    // what is found below it depends on --follow-reparse. Opened as the link
    // itself it lists nothing, and the scan reported 0 files with exit 0.
    ctx.queue.push(Job{0, opt.path, true});
    for (auto& t : pool) t.join();

    if (cancel && cancel->load()) {
        err = "cancelled";
        return true;
    }
    // A readable root with inaccessible children is partial. An inaccessible
    // root has no trustworthy total, even if the kernel returned a first batch.
    if (!ctx.root_failure.empty()) {
        err = "cannot read scan root: " + ctx.root_failure;
        return false;
    }
    if (ctx.cap_hit.load()) {
        // A partial tree would quietly under-report a volume, which is worse than
        // no answer at all: fail the scan and say why.
        err = "walk stopped at the entry cap (" + std::to_string(kMaxNodes) +
              " nodes); the tree does not fit in memory";
        return false;
    }

    resolve_hardlinks(ctx, tree);
    return true;
}

} // namespace

bool scan_walk(const ScanOptions& opt, Tree& tree, ScanStats& st, std::string& err,
               std::atomic<bool>* cancel) {
    return walk_impl(opt, tree, st, err, cancel);
}

} // namespace volundex
