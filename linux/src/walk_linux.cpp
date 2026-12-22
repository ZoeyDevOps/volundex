// Volundex - unprivileged parallel directory walker (POSIX / Linux)
// SPDX-License-Identifier: Apache-2.0
//
// Linux counterpart of src/walk.cpp. Same job: turn a directory tree into the
// flat Node arena of common.h with the same counters, flags, filters and
// hardlink attribution, so every consumer (query, reports, snapshot, compare,
// zip) cannot tell which engine produced a tree.
//
// What replaces the Windows machinery:
//
//   * NtQueryDirectoryFile batches  -> opendir/readdir, one lstat per entry.
//     The kernel name is kept as *bytes* (Job::npath) and each entry is
//     opened with those exact bytes. The name in the tree is text that still
//     converts back to the same bytes (native_path.h), so a file whose name is
//     not valid UTF-8 can also be opened later, by the duplicate search for
//     example.
//   * GetFileInformationByHandle   -> fstat(dirfd) + statx/lstat. The
//     identity of an inode is (st_dev, st_ino) on Linux and is always real,
//     so volume_ids_stable() has no Linux counterpart: there is no FAT-style
//     "directory entry index" that restarts in every directory. That is why
//     this file has no per-volume "can I trust the id?" cache at all.
//   * volume serial                -> st_dev, carried in the IdTable's `vol`
//     slot so a bind mount or a followed symlink cannot weld two devices'
//     inodes into one.
//   * GetVolumeInformationW        -> not asked: every Linux filesystem
//     reports a usable inode number, so hardlink dedupe is on whenever the
//     caller asked for it (opt.dedupe_hardlinks).
//   * junction cycles              -> (dev, ino) of directories in `visited`:
//     a symlink loop, a bind mount or a second name for one directory is
//     recognised after opendir() resolved it (fstat on the directory fd), so
//     the walk stops instead of growing until the process dies.
//
// Invariants kept from walk.cpp (audit M6, M8):
//
//   * every dedupe and cycle key is (device, inode);
//   * which name of a multi-name inode owns its bytes is decided after the
//     walk from the paths alone (hardlink_owner in tree.cpp), so thread
//     scheduling cannot move bytes between directories between two scans.
//
// What is Linux-specific and deliberate:
//
//   * NF_HIDDEN marks a dotfile (a name starting with '.'). Linux has no
//     hidden attribute; the dot name is the convention every shell and every
//     user already reads as hidden.
//   * NF_SYSTEM is never set (there is no such attribute).
//   * A mounted kernel file system (/proc, /sys, ...) below the scan root is
//     listed but not entered, and reported. Its files are not on any disk and
//     their sizes mean nothing: /proc/kcore alone claims 128 TiB. Scanning one
//     directly (`volundex scan /proc`) still works.
//   * NF_SPARSE is set when a regular file allocates fewer bytes than its length
//     (st_blocks * 512 < st_size). Telling sparse from compressed needs an
//     FS_IOC_GETFLAGS ioctl per file, which doubles the syscall count of a
//     whole-volume scan, so the flag reports what the accounting already
//     proves rather than what an extra ioctl might add.
//   * An unfollowed symlink is counted as a file with NF_REPARSE and its
//     own (link) size, never as a directory: the entry is a link, not the
//     thing it points at. A followed symlink (--follow-reparse) is measured
//     through the link and still carries NF_REPARSE; a followed symlink to a
//     directory is descended, guarded by `visited`.
//   * Symlinks never take part in hardlink de-duplication: following one
//     reports the *target's* inode, and counting that as a second name for
//     the target's bytes would zero a real file's size.
//   * ctime (creation time) comes from statx(STATX_BTIME) when the kernel
//     and the filesystem record one (ext4, xfs, btrfs), otherwise 0 -
//     "unknown", which is what include_only_created_ok() already treats as
//     "does not pass an active --only-created rule".
#include "common.h"
#include "native_path.h"
#include "query.h"

#include <dirent.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

// statx() is the only way to read a birth time on Linux; glibc 2.28+ declares
// it under _GNU_SOURCE, which g++ defines for C++. Keep the fallback so the
// file still builds against a libc that predates it.
#if defined(__linux__) && defined(AT_FDCWD) && defined(STATX_BTIME)
#define VOLUNDEX_HAVE_STATX 1
#endif

namespace volundex {

// tree.cpp decides which name of an inode owns the inode's bytes. Declared
// here rather than in common.h because common.h belongs to the shared side of
// this change; owner_selftest covers the rule itself (attribution/*).
uint32_t hardlink_owner(const Tree& tree, const std::vector<uint32_t>& names);

namespace {

// Hard ceilings, the same numbers as walk.cpp so a scan that hits one says
// the same thing on both platforms.
constexpr uint64_t kMaxNodes = 40ull * 1000 * 1000;
constexpr uint32_t kMaxDepth = kWalkMaxDepth;

// The kernel's own file systems: windows into running kernel state, with no
// storage behind them. tmpfs and devtmpfs are not in the list, because what
// they hold does take memory.
const char* kernel_fs_name(int dirfd) {
    struct statfs fs;
    if (fstatfs(dirfd, &fs) != 0) return nullptr;
    switch ((unsigned long)fs.f_type & 0xFFFFFFFFul) {
        case PROC_SUPER_MAGIC:      return "proc";
        case SYSFS_MAGIC:           return "sysfs";
        case DEVPTS_SUPER_MAGIC:    return "devpts";
        case CGROUP_SUPER_MAGIC:    return "cgroup";
        case CGROUP2_SUPER_MAGIC:   return "cgroup2";
        case DEBUGFS_MAGIC:         return "debugfs";
        case TRACEFS_MAGIC:         return "tracefs";
        case SECURITYFS_MAGIC:      return "securityfs";
        case SELINUX_MAGIC:         return "selinuxfs";
        case PSTOREFS_MAGIC:        return "pstore";
        case EFIVARFS_MAGIC:        return "efivarfs";
        case BPF_FS_MAGIC:          return "bpf";
        case BINFMTFS_MAGIC:        return "binfmt_misc";
        case NSFS_MAGIC:            return "nsfs";
        case 0x62656570ul:          return "configfs";
        case 0x65735543ul:          return "fusectl";
        case 0x19800202ul:          return "mqueue";
        case 0x958458F6ul:          return "hugetlbfs";
        case 0x67596969ul:          return "rpc_pipefs";
        default:                    return nullptr;
    }
}

std::string err_text(int e) {
    return std::to_string(e) + " (" + std::strerror(e) + ")";
}

// The device half of the (dev, ino) key. st_dev is 64-bit and the IdTable's
// volume slot is 32 bits; folding the high half in keeps two devices that
// differ only above bit 31 distinguishable.
uint32_t dev_key(uint64_t dev) {
    return (uint32_t)(dev ^ (dev >> 32));
}

// ------------------------------------------------------------- one stat call
struct StatInfo {
    uint64_t dev = 0;
    uint64_t ino = 0;
    uint64_t nlink = 0;
    uint32_t mode = 0;
    uint64_t size = 0;
    uint64_t alloc = 0;   // st_blocks * 512
    int64_t  mtime = 0;   // unix seconds
    int64_t  btime = 0;   // creation time, 0 when unknown
};

// lstat() (or stat() when following). Uses statx when the libc has it, which
// is the only source of a birth time; a kernel or libc without it falls back
// to lstat()/stat() with btime 0.
bool stat_path(const std::string& path, bool follow, StatInfo& out) {
#ifdef VOLUNDEX_HAVE_STATX
    struct statx sx;
    const int flags = follow ? 0 : AT_SYMLINK_NOFOLLOW;
    if (statx(AT_FDCWD, path.c_str(), flags, STATX_BASIC_STATS | STATX_BTIME, &sx) == 0) {
        out.dev = (uint64_t)makedev(sx.stx_dev_major, sx.stx_dev_minor);
        out.ino = (uint64_t)sx.stx_ino;
        out.nlink = (uint64_t)sx.stx_nlink;
        out.mode = (uint32_t)sx.stx_mode;
        out.size = (uint64_t)sx.stx_size;
        out.alloc = (uint64_t)sx.stx_blocks * 512ull;
        out.mtime = (int64_t)sx.stx_mtime.tv_sec;
        out.btime = (sx.stx_mask & STATX_BTIME) ? (int64_t)sx.stx_btime.tv_sec : 0;
        return true;
    }
    // Only "this kernel/libc has no statx" falls through to lstat(); a real
    // failure (ENOENT, EACCES, ELOOP) is reported to the caller as such.
    if (errno != ENOSYS && errno != EPERM) return false;
#endif
    struct stat sb;
    if ((follow ? stat : lstat)(path.c_str(), &sb) != 0) return false;
    out.dev = (uint64_t)sb.st_dev;
    out.ino = (uint64_t)sb.st_ino;
    out.nlink = (uint64_t)sb.st_nlink;
    out.mode = (uint32_t)sb.st_mode;
    out.size = (uint64_t)sb.st_size;
    out.alloc = (uint64_t)sb.st_blocks * 512ull;
    out.mtime = (int64_t)sb.st_mtime;
    out.btime = 0;   // lstat() has no birth time
    return true;
}

// (device, inode) -> node, open-addressed. Same table as walk.cpp, with
// st_dev in the `vol` slot: the walk needs the map twice, to recognise a
// second name for an inode it has already counted, and to recognise a
// directory it has already read. A node-based unordered_set of the same pairs
// costs ~48 B per entry; two parallel arrays cost 16, and a whole-volume
// scan has millions of files. Keeping the claim and the answer in one probe
// sequence is also what makes "who owns this inode" atomic under the batch
// lock.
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
    // splitmix64 finaliser, then linear probing. Inodes are not sequential
    // across a filesystem, and the device is mixed in so two filesystems
    // sharing a low inode word cannot collide.
    static size_t hash_of(uint64_t id, uint32_t vol) {
        uint64_t k = id ^ ((uint64_t)vol * 0x9E3779B97F4A7C15ull);
        k += 0x9E3779B97F4A7C15ull;
        k = (k ^ (k >> 30)) * 0xBF58476D1CE4E5B9ull;
        k = (k ^ (k >> 27)) * 0x94D049BB133111EBull;
        return (size_t)(k ^ (k >> 31));
    }
    size_t probe(uint64_t id, uint32_t vol) const { return hash_of(id, vol) & mask_; }

    // Built beside the live table and swapped in, so a failed allocation
    // leaves the old table intact rather than half-emptied by a swap.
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
    std::string  npath;   // native bytes: what opendir()/stat_path() receive
    std::wstring path;    // display and query path (UTF-32)
    // Resolve the link this job stands for before opening it. Set for a
    // symlink directory when --follow-reparse is on (and for a root that is
    // itself one), which is what makes the option do what it says.
    bool         follow = false;
    // Device of the folder this one was found in; has_parent is false for the
    // scan root. A different device means something is mounted here.
    uint64_t     parent_dev = 0;
    bool         has_parent = false;
    LiveTotals::Cell* cell = nullptr;   // running total this folder counts into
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
    // Abandon the walk: queued jobs are dropped rather than drained, so a
    // cap that trips at 40 M entries does not keep 64 workers busy adding
    // 40 M more.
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
    std::atomic<bool>* cancel = nullptr;
    std::vector<std::wstring> excludes;
    std::mutex         heavy;    // serialises arena + name-blob growth
    // Typed exclusion predicate (query language), compiled once per worker
    // because Query's I/O caches are not thread-safe. Empty means no rule.
    std::string        exclude_query;
    // Inodes already counted into the tree, keyed with the device so a
    // followed mount or symlink cannot merge two filesystems' files.
    //
    // Deliberately guarded by `heavy` rather than a mutex of its own: the
    // walker already holds that lock across a whole batch, so membership
    // costs no extra synchronisation and there is no second lock to order
    // against `heavy`. A per-batch lock is also what makes the check atomic
    // with the add_node that claims the inode, so two workers can never both
    // believe they are the first name of the same file.
    IdTable ids;
    // Directories already read, same key. Presence means "the walk has been
    // here", which is how a symlink loop or a bind mount is caught.
    IdTable visited;
    // Extra names of an inode, resolved into one owner after the walk (M6).
    // One record per name that was not the first one seen, so a tree without
    // hardlinks pays nothing but the vector's own header.
    struct DupName {
        uint64_t id;
        uint32_t vol;
        uint32_t node;
    };
    std::vector<DupName> dups;
    bool               want_dedupe = false;   // opt->dedupe_hardlinks
    std::atomic<bool>  cap_hit{false};
};

// Glob against the leaf name, and against the full path only when the
// pattern itself contains a separator. Keeping the common case
// allocation-free matters because this runs for every entry while the batch
// lock is held.
bool excluded(const Ctx& c, const std::wstring& dir, const wchar_t* leaf, size_t leaf_len) {
    if (c.excludes.empty()) return false;
    std::wstring lf(leaf, leaf_len);
    for (const auto& pat : c.excludes) {
        if (linux_exclude_glob(pat, lf)) return true;
        if (pat.find(L'/') != std::wstring::npos) {
            std::wstring full = dir;
            if (!full.empty() && full.back() != L'/') full.push_back(L'/');
            full += lf;
            if (linux_exclude_glob(pat, full)) return true;
        }
    }
    return false;
}

// Record one read failure against BOTH the scan-wide counter and the
// directory node it happened on, so exports can show which folder could not
// be read instead of only a global total. `node` is always a directory node
// that already exists; the owning worker is the only writer for its subtree.
void note_error_at(Ctx& c, uint32_t node, const std::string& msg) {
    c.st->note_error(msg);
    // size() is read under the lock too: another worker may be growing the
    // vector at this moment.
    std::lock_guard<std::mutex> g(c.heavy);
    if (node < c.tree->nodes.size()) ++c.tree->nodes[node].errors;
}

struct Child {
    uint32_t     node;
    std::string  npath;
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

// One entry read from a directory, already lstat()ed and outside the batch
// lock. The lock is taken once per batch (see add_batch), which is this
// walker's version of "one lock acquisition per kernel batch".
struct Pending {
    std::string  name;    // bytes, exactly as readdir() returned them
    std::wstring wname;   // decoded display name
    StatInfo     si;
    bool         dot = false;      // leading '.' -> NF_HIDDEN
    bool         is_link = false;  // the entry itself is a symlink
};

// Appends one batch of already-stat()ed entries under `job`. Called without
// `heavy` held; takes it once for the whole batch. Returns false when the
// arena cap was hit (the tree is then a truncation and the caller stops).
bool add_batch(Ctx& c, const Job& job, std::vector<Pending>& batch, Query* exq,
               std::vector<Child>& subdirs) {
    // The preview has a row for every folder below the root and below those;
    // anything deeper counts into the row it lies under.
    const bool at_root = c.opt->live && job.node == 0;
    const bool split = at_root || (job.cell && !job.cell->parent);
    uint64_t live_bytes = 0, live_alloc = 0, live_files = 0, live_dirs = 0;
    std::lock_guard<std::mutex> batch_lock(c.heavy);
    for (const Pending& p : batch) {
        // Arena ceiling: the tree cannot be represented past this point, so
        // the walk stops and says so rather than being killed by the OS an
        // hour into a fleet scan. Checked here, not while reading names, so
        // the claim and the message are made once.
        if (c.tree->nodes.size() >= kMaxNodes) {
            if (!c.cap_hit.exchange(true)) {
                c.st->note_error("entry cap: more than " + std::to_string(kMaxNodes) +
                                 " entries at " + wide_to_utf8(job.path));
                if (job.node < c.tree->nodes.size()) ++c.tree->nodes[job.node].errors;
            }
            c.queue.stop_all();
            return false;
        }
        c.st->entries.fetch_add(1, std::memory_order_relaxed);
        if (excluded(c, job.path, p.wname.data(), p.wname.size())) {
            c.st->filtered.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        const StatInfo& si = p.si;
        const bool is_dir = S_ISDIR(si.mode);
        const bool is_link = p.is_link || S_ISLNK(si.mode);
        const bool is_reg = S_ISREG(si.mode);

        uint16_t flags = 0;
        if (is_dir) flags |= NF_DIR;
        if (is_link) flags |= NF_REPARSE;
        if (p.dot) flags |= NF_HIDDEN;
        // A file that allocates fewer bytes than its length has holes (or is
        // compressed by a filesystem that does not report it separately).
        // NF_SYSTEM is never set: Linux has no such attribute.
        // A short symlink lives inside its inode with 0 blocks; it is not sparse.
        if (is_reg && si.alloc < si.size) flags |= NF_SPARSE;

        // Directories carry no bytes of their own: aggregate() recomputes a
        // directory's size from its children, so the directory's own blocks
        // could not survive the rollup anyway.
        const uint64_t logical = is_dir ? 0 : si.size;
        const uint64_t on_disk = is_dir ? 0 : si.alloc;

        std::wstring child_path;
        if (exq) {
            child_path = job.path;
            if (!child_path.empty() && child_path.back() != L'/') child_path.push_back(L'/');
            child_path += p.wname;
        }

        const size_t old_names_size = c.tree->names.size();
        const uint32_t id = c.tree->add_node(job.node, p.wname.data(), p.wname.size(), flags);
        Node& n = c.tree->nodes[id];
        n.size = logical;
        n.alloc = on_disk;
        n.mtime = si.mtime;
        n.ctime = si.btime;   // 0 when the filesystem records none

        // Typed exclusion rules are applied to the entry BEFORE any child
        // directory is queued: an excluded folder is never descended into
        // and its bytes never enter a total.
        if (exq) {
            if (exclude_new_node(c, exq, id, child_path, old_names_size)) {
                c.st->filtered.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }

        // A second name for an inode that is already in the tree. Only a
        // regular file with more than one link can have one: st_nlink == 1
        // proves the inode has a single name, so the table stays empty on a
        // tree without hardlinks. Symlinks are excluded (following one
        // reports the target's inode, and claiming that would zero a real
        // file's bytes) and directories are never deduplicated (they cannot
        // be hardlinked, and a followed link has its own guard in `visited`).
        bool dup_link = false;
        if (!is_dir && is_reg && !is_link && c.want_dedupe && si.nlink > 1) {
            if (si.ino != 0) {
                uint32_t owner = Node::kNoNode;
                // Losing the id only costs the old behaviour of counting the
                // bytes twice; letting bad_alloc escape would kill the
                // worker thread and with it the scan. The record is what
                // lets the post-pass move the bytes to the name the rule
                // chooses.
                try {
                    dup_link = c.ids.claim(si.ino, dev_key(si.dev), id, owner);
                    if (dup_link) c.dups.push_back(Ctx::DupName{si.ino, dev_key(si.dev), id});
                } catch (const std::bad_alloc&) {
                    // Keep whatever the claim decided: a name known to be a
                    // second name must stay weightless even if it could not
                    // be recorded.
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
                std::string np = job.npath;
                if (np.empty() || np.back() != '/') np.push_back('/');
                np += p.name;
                std::wstring wp = job.path;
                if (!wp.empty() && wp.back() != L'/') wp.push_back(L'/');
                wp += p.wname;
                LiveTotals::Cell* cell = job.cell;
                if (split) {
                    LiveTotals::Cell* own =
                        c.opt->live->add(job.cell, p.wname.data(), p.wname.size(), true);
                    if (own) cell = own;
                }
                subdirs.push_back(Child{id, std::move(np), std::move(wp), is_link, cell});
            } else if (too_deep) {
                // Every dir the cap refused is one count; the prose is kept
                // once so a pathological tree cannot flood the log.
                // note_depth_stop, not note_error: nothing failed to be read
                // here, and "access denied or vanished" would lie. The
                // stopping path is trimmed for display: a 4096-deep chain is
                // a long string and the message must stay readable.
                std::string at = wide_to_utf8(job.path);
                if (at.size() > 160) at = at.substr(0, 157) + "...";
                c.st->note_depth_stop(
                    "depth cap: more than " + std::to_string(kMaxDepth) +
                    " levels below the root, stopped at " + at +
                    "; deeper entries are missing from this report");
            }
        } else if (dup_link) {
            n.flags |= NF_HARDLINK;
            n.size = 0;
            n.alloc = 0;
            // Same accounting as the MFT engine: exactly one name of an
            // inode carries its bytes (which one is settled after the walk),
            // so the extra name is flagged, weightless, and recorded as
            // bytes the totals did not double count.
            c.st->links.fetch_add(1, std::memory_order_relaxed);
            c.st->link_saved.fetch_add(logical, std::memory_order_relaxed);
        } else {
            c.st->files.fetch_add(1, std::memory_order_relaxed);
            c.st->bytes.fetch_add(logical, std::memory_order_relaxed);
            live_bytes += logical;
            live_alloc += on_disk;
            ++live_files;
            if (at_root && logical >= LiveTotals::kBigFile)
                LiveTotals::count(c.opt->live->add(nullptr, p.wname.data(), p.wname.size(), false),
                                  logical, on_disk, 0, 0);
        }
    }
    LiveTotals::count(job.cell, live_bytes, live_alloc, live_files, live_dirs);
    return true;
}

// `next` receives one of the folders found here, and the worker goes on with it
// instead of queueing it. With a plain queue a long chain of folders moves one
// level per round of the whole queue, and is then walked alone at the end: on a
// drive with two chains of 4,000 levels the last 0.2% took half of the time.
void enumerate(Ctx& c, Job& job, Query* exq, Job& next, bool& has_next) {
    DIR* d = opendir(job.npath.c_str());
    if (!d) {
        note_error_at(c, job.node, "open: " + wide_to_utf8(job.path) + " err=" + err_text(errno));
        return;
    }

    // Identity of the directory about to be read. fstat() on the open fd is
    // the target's identity even when opendir() followed a symlink, which is
    // what makes a loop visible. Failing to read it costs cycle detection
    // for this one directory - the depth cap still bounds it - so the walk
    // carries on instead of dropping a whole subtree.
    bool identified = false;
    StatInfo self;
    {
        struct stat ds;
        if (fstat(dirfd(d), &ds) == 0) {
            identified = true;
            self.dev = (uint64_t)ds.st_dev;
            self.ino = (uint64_t)ds.st_ino;
        } else {
            note_error_at(c, job.node, "id: " + wide_to_utf8(job.path) + " err=" + err_text(errno));
        }
    }
    if (identified && job.has_parent && self.dev != job.parent_dev) {
        if (const char* fs = kernel_fs_name(dirfd(d))) {
            std::lock_guard<std::mutex> g(c.st->err_mu);
            c.st->kernel_mounts.push_back(wide_to_utf8(job.path) + " (" + fs + ")");
            closedir(d);
            return;
        }
    }
    if (identified && self.ino != 0) {
        bool already = false;
        {
            // Under the batch lock for the same reason as the inode table:
            // the table must have exactly one writer at a time, and the
            // claim has to be atomic with "the walk is now reading this
            // directory" so two workers cannot both start the same subtree.
            std::lock_guard<std::mutex> g(c.heavy);
            uint32_t seen = 0;
            try {
                already = c.visited.claim(self.ino, dev_key(self.dev), 0, seen);
            } catch (const std::bad_alloc&) {
                already = false;   // no memory for the guard: the caps still bound the walk
            }
        }
        if (already) {
            // A symlink (or bind mount) that resolves to a directory this
            // walk has already read: an ancestor (a loop) or a second name
            // for the same directory. That subtree is already in the tree,
            // so reading it again could only inflate totals - and without
            // this check the walk grows until the process dies (M8).
            note_error_at(c, job.node, "cycle: " + wide_to_utf8(job.path) +
                                      " resolves to a directory already walked");
            closedir(d);
            return;
        }
    }

    std::vector<Pending> batch;
    batch.reserve(256);
    std::vector<Child> subdirs;
    bool capped = false;
    for (;;) {
        if (c.cancel && c.cancel->load(std::memory_order_relaxed)) break;
        if (c.cap_hit.load(std::memory_order_relaxed)) break;
        errno = 0;
        struct dirent* de = readdir(d);
        if (!de) {
            if (errno != 0)
                note_error_at(c, job.node, "enum: " + wide_to_utf8(job.path) + " err=" + err_text(errno));
            break;
        }
        const char* nm = de->d_name;
        // "." and ".." are the directory itself and its parent, not entries.
        if (nm[0] == '.' && (nm[1] == 0 || (nm[1] == '.' && nm[2] == 0))) continue;

        Pending p;
        p.name.assign(nm);
        p.dot = nm[0] == '.';
        p.wname = native_to_wide(p.name);

        std::string child = job.npath;
        if (child.empty() || child.back() != '/') child.push_back('/');
        child += p.name;

        // lstat, never stat: an unfollowed symlink is measured as itself.
        // `job.follow` is set only for a symlink directory the caller asked
        // to follow, so a link is resolved exactly where Windows resolves a
        // reparse point.
        // lstat first: an unfollowed symlink is measured as itself. With
        // --follow-reparse (or a job that exists to resolve a link) the link
        // is resolved and measured through its target; the entry keeps
        // `is_link` so it still carries NF_REPARSE and stays out of hardlink
        // de-duplication.
        StatInfo lsi;
        if (!stat_path(child, false, lsi)) {
            const int e = errno;
            note_error_at(c, job.node, "stat: " + wide_to_utf8(job.path) + "/" + wide_to_utf8(p.wname) +
                                      " err=" + err_text(e));
            continue;   // an entry that cannot be stat()ed is a read failure, not a file
        }
        p.is_link = S_ISLNK(lsi.mode);
        p.si = lsi;
        if (p.is_link && (job.follow || c.opt->follow_reparse)) {
            if (!stat_path(child, true, p.si)) {
                const int e = errno;
                note_error_at(c, job.node, "stat: " + wide_to_utf8(job.path) + "/" + wide_to_utf8(p.wname) +
                                          " err=" + err_text(e));
                continue;
            }
        }
        batch.push_back(std::move(p));
        if (batch.size() >= 1024) {
            if (!add_batch(c, job, batch, exq, subdirs)) {
                capped = true;
                break;
            }
            batch.clear();
        }
    }
    if (!capped && !batch.empty()) {
        if (!add_batch(c, job, batch, exq, subdirs)) capped = true;
    }
    closedir(d);

    if (capped) return;
    if (!subdirs.empty()) {
        {
            std::lock_guard<std::mutex> g(c.queue.mu);
            for (auto& sd : subdirs) {
                ++c.queue.pending;
                Job found{sd.node, std::move(sd.npath), std::move(sd.path), sd.follow,
                          self.dev, identified, sd.cell};
                if (has_next) { c.queue.q.push_back(std::move(found)); continue; }
                next = std::move(found);
                has_next = true;
            }
        }
        c.queue.cv.notify_all();
    }
}

// The owner of an inode's bytes, chosen after the walk from the tree alone
// (M6).
//
// Which name the walker counted first is a scheduling accident: two workers
// reading neighbouring directories race, so the same tree attributed the same
// bytes to a different directory on every scan and a weekly diff reported
// growth that never happened. Every extra name was recorded under the batch
// lock; here the inode's bytes are handed to the name with the smallest full
// path (hardlink_owner in tree.cpp) and every other name is left flagged and
// weightless, so the totals depend only on the tree's contents.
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
        // The name the walker counted first still holds the bytes; the rest
        // are the flagged, weightless names recorded above.
        const uint32_t first = c.ids.find(c.dups[i].id, c.dups[i].vol);
        if (first != IdTable::kMissing && first < tree.nodes.size()) {
            names.push_back(first);
            size += tree.nodes[first].size;
            alloc += tree.nodes[first].alloc;
        }
        for (size_t k = i; k < j; ++k) {
            const uint32_t id = c.dups[k].node;
            if (id >= tree.nodes.size()) continue;
            names.push_back(id);
            size += tree.nodes[id].size;
            alloc += tree.nodes[id].alloc;
        }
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
    Ctx ctx;
    ctx.opt = &opt;
    ctx.tree = &tree;
    ctx.st = &st;
    ctx.cancel = cancel;
    // opt.dedupe_hardlinks says what the user wants; on Linux every
    // filesystem reports a real inode number, so there is no per-volume
    // "can this id be trusted?" question to ask first.
    ctx.want_dedupe = opt.dedupe_hardlinks;
    for (const auto& e : opt.excludes) ctx.excludes.push_back(utf8_to_wide(e));
    ctx.exclude_query = opt.exclude_query;

    if (tree.nodes.empty()) tree.clear();
    // Root node is created by the caller; make sure it carries the label we
    // expect.
    if (tree.nodes.size() == 1) {
        std::wstring root_name = opt.path;
        tree.nodes[0].name_off = 0;
        tree.nodes[0].name_len = (uint32_t)root_name.size();
        tree.names.assign(root_name);
        tree.nodes[0].flags = NF_DIR;
    }

    // The root label is the path as the user typed it. On Linux opendir()
    // always resolves a symlink at the root: the user named this path, so it
    // is the thing to scan even without --follow-reparse. The root's own
    // entry is never added to the tree, so only the walk's starting identity
    // is affected.
    std::string root_npath = wide_to_native(opt.path);

    int threads = opt.threads > 0 ? opt.threads : (int)std::thread::hardware_concurrency();
    threads = std::clamp(threads, 1, 64);

    std::vector<std::thread> pool;
    pool.reserve((size_t)threads);
    for (int i = 0; i < threads; ++i) {
        pool.emplace_back([&ctx] {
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
                    enumerate(ctx, job, exq.get(), next, has_next);
                    ctx.queue.finish_one();
                    // After the entry cap nothing is drained any more; see stop_all().
                    more = has_next && !ctx.cap_hit.load(std::memory_order_relaxed);
                    if (more) job = std::move(next);
                }
            }
        });
    }
    ctx.queue.push(Job{0, std::move(root_npath), opt.path, opt.follow_reparse});
    for (auto& t : pool) t.join();
    {
        std::lock_guard<std::mutex> g(st.err_mu);
        std::sort(st.kernel_mounts.begin(), st.kernel_mounts.end());
    }

    if (cancel && cancel->load()) {
        err = "cancelled";
        return true;
    }
    if (ctx.cap_hit.load()) {
        // A partial tree would quietly under-report a filesystem, which is
        // worse than no answer at all: fail the scan and say why.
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
