// Volundex - open-source disk space intelligence
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <cstddef>
#include <ctime>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include <atomic>
#include <deque>
#include <mutex>
#include <functional>

#include "hash.h"   // HashAlgo: the duplicate search's full-content digest choice

// ---------------------------------------------------------- path conventions
// Tree paths, the data directory and request paths are joined, split and
// compared with these. On Windows both '\\' and '/' separate components and
// names differing only in case are the same file. On Linux '\\' is an ordinary
// character in a file name and "Data" and "data" are two folders, so applying
// the Windows rules there opens or reports the wrong file.
#if defined(_WIN32)
#define VOLUNDEX_SEP   "\\"
#define VOLUNDEX_WSEP  L'\\'
#define VOLUNDEX_LSEP  L"\\"
#define VOLUNDEX_SEPS  "\\/"
#define VOLUNDEX_WSEPS L"\\/"
#define VOLUNDEX_IS_SEP(c) ((c) == '\\' || (c) == '/')
#define VOLUNDEX_EXCLUDE_GLOB(pattern, text) match_glob(pattern, text)
#else
#define VOLUNDEX_SEP   "/"
#define VOLUNDEX_WSEP  L'/'
#define VOLUNDEX_LSEP  L"/"
#define VOLUNDEX_SEPS  "/"
#define VOLUNDEX_WSEPS L"/"
#define VOLUNDEX_IS_SEP(c) ((c) == '/')
#define VOLUNDEX_EXCLUDE_GLOB(pattern, text) linux_exclude_glob(pattern, text)
#endif

namespace volundex {

// ---------------------------------------------------------------- node model
// Flat arena, index-addressed. The MFT-breadth fields at the bottom (added for
// ADS/compression/hardlink/slack data) plus per-node read-error
// and creation time widen the node past 120 bytes; a 20M-node volume tree then
// stays inside ~2.6 GB. Children form an intrusive doubly linked list.
enum NodeFlags : uint16_t {
    NF_NONE       = 0,
    NF_DIR        = 1u << 0,
    NF_REPARSE    = 1u << 1,
    NF_HIDDEN     = 1u << 2,
    NF_SYSTEM     = 1u << 3,
    NF_COMPRESSED = 1u << 4,
    NF_SPARSE     = 1u << 5,
    NF_HARDLINK   = 1u << 6,  // extra name for an already-counted inode
    NF_META       = 1u << 7,  // NTFS metafile ($MFT and friends)
    // Carried by the query language's attrs: property. Neither engine sets
    // these bits today (mft.cpp/walk.cpp map only the flags above), so
    // queries and scan filters that reference them resolve through
    // GetFileAttributesW with a bounded cache; the bits exist so an engine
    // can start recording them without changing the query API.
    NF_READONLY   = 1u << 8,
    NF_ARCHIVE    = 1u << 9,
    NF_ENCRYPTED  = 1u << 10,
    // Cloud-tiered (placeholder) file: FILE_ATTRIBUTE_RECALL_ON_OPEN or
    // RECALL_ON_DATA_ACCESS was set, so the content lives in the cloud and
    // reading it downloads it. Set by the MFT engine from the record's own
    // FILE_NAME/$STANDARD_INFORMATION attribute bits (no I/O). Any hash or
    // content pass must skip these - see node_is_cloud_placeholder().
    NF_CLOUD      = 1u << 11,
};

struct Node {
    static constexpr uint32_t kNoNode = 0xFFFFFFFFu;
    uint32_t parent      = 0;
    uint32_t first_child = kNoNode;
    uint32_t next_sib    = kNoNode;
    uint32_t prev_sib    = kNoNode;
    uint64_t size        = 0;   // logical bytes of subtree
    uint64_t alloc       = 0;   // bytes on disk of subtree
    uint64_t files       = 0;   // files in subtree
    uint64_t dirs        = 0;   // directories in subtree (excluding self)
    int64_t  mtime       = 0;   // last write, unix seconds; a folder has its own date
    int64_t  ctime       = 0;   // creation, unix seconds; 0 when unknown
    uint32_t name_off    = 0;   // offset into Tree::names (UTF-16 code units)
    uint32_t name_len    = 0;
    uint16_t flags       = NF_NONE;
    uint16_t depth       = 0;
    // Read failures that happened while enumerating THIS directory (open,
    // identity query, directory scan, reparse cycle). Zero for files and for
    // directories that read cleanly.
    uint32_t errors      = 0;
    // ---- MFT breadth (set per record by the MFT engine; the walker leaves
    // them zero until it learns the same tricks). Counts first, then the four
    // 64-bit fields, so no padding hole is added.
    uint16_t ads_streams = 0;   // named $DATA streams (:ads) on this record
    uint16_t link_count  = 0;   // FILE_NAME attributes resolving to this record
    // Date of the newest file below a folder (a file: its own), set by
    // Tree::aggregate(). 0 = no dated file. 32 bits reach the year 2106 and sit
    // in what used to be padding, so a node did not grow.
    uint32_t newest      = 0;
    uint64_t ads_bytes   = 0;   // logical bytes of those named streams; separate
                                // accounting, never folded into Node::size
    // Compression triple, summed over the $DATA streams whose attribute flags
    // carry compressed (0x0001) or sparse (0x8000). All zero when the record
    // has none, so "no compression" reads as ratio 1.0. logical is data_size
    // (0x30), alloc is allocated_size (0x28, the would-be allocation) and
    // stored is compressed_size (0x40, the real footprint). A ratio is then
    // comp_logical / (comp_stored ? comp_stored : comp_alloc).
    uint64_t comp_logical = 0;
    uint64_t comp_alloc   = 0;
    uint64_t comp_stored  = 0;
    uint64_t slack        = 0;  // cluster waste: alloc - size when positive

    bool is_dir() const { return (flags & NF_DIR) != 0; }
    // What "not changed for N days" asks: a folder is as fresh as the newest
    // file in it, and an empty one as fresh as itself.
    int64_t last_change() const { return is_dir() && newest ? (int64_t)newest : mtime; }
};
static_assert(sizeof(Node) == 128, "a scan of C: holds millions of nodes");

// ---------------------------------------------------------------- statistics
struct ScanStats {
    std::atomic<uint64_t> files{0};
    std::atomic<uint64_t> dirs{0};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> denied_opens{0}; // subset of errors: directory open refused by Windows
    std::atomic<uint64_t> links{0};       // hardlink duplicate names seen
    std::atomic<uint64_t> link_saved{0};  // bytes not double counted
    std::atomic<uint64_t> filtered{0};    // entries skipped by rule
    std::atomic<uint64_t> entries{0};     // total filesystem entries visited
    std::atomic<uint64_t> depth_stops{0}; // dirs seen at or below the walker's
                                          // depth cap and therefore not walked
    std::string last_error;
    std::string depth_note;               // first depth-cap stop, for the warning
    std::mutex err_mu;
#if !defined(_WIN32)
    // Mounted kernel file systems (/proc, /sys, ...) the walk did not enter.
    // Their files have no size on any disk: /proc/kcore alone claims 128 TiB.
    std::vector<std::string> kernel_mounts;   // guarded by err_mu
#endif

    void note_error(const std::string& e) {
        errors.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(err_mu);
        if (last_error.empty()) last_error = e;
    }
    // The depth cap is not a read failure (nothing was denied or vanished), so
    // it must not inflate `errors` - "N entries could not be read" would lie.
    // It is counted on its own and the first stop is kept as the warning text.
    void note_depth_stop(const std::string& e) {
        depth_stops.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> g(err_mu);
        if (depth_note.empty()) depth_note = e;
    }
    void reset() {
        files = 0; dirs = 0; bytes = 0; errors = 0; denied_opens = 0; links = 0;
        link_saved = 0; filtered = 0; entries = 0; depth_stops = 0;
        std::lock_guard<std::mutex> g(err_mu); last_error.clear(); depth_note.clear();
#if !defined(_WIN32)
        kernel_mounts.clear();
#endif
    }
};

// Include-only scan filters ("only count X"): positively
// formulated, so every total in the tree shrinks to what passed. Applied to
// the finished tree by tree_apply_include_only() in tree.cpp, which both
// engines get for free. All fields are optional; an empty struct filters
// nothing.
// The moment `days` before `now`. Saturating: a nonsense day count must not
// overflow into "everything passes", which is what a wrapped cutoff would do.
inline int64_t days_before(int64_t now, long long days) noexcept {
    constexpr long long kMaxDays = 1000000LL;   // ~2700 years
    if (days > kMaxDays) days = kMaxDays;
    if (days < -kMaxDays) days = -kMaxDays;
    return now - (int64_t)days * 86400;
}

// Seconds from `then` to `now`. A date in a damaged file can be any number.
inline int64_t age_seconds(int64_t now, int64_t then) noexcept {
    return then < now - INT64_MAX ? INT64_MAX : now - then;
}

struct IncludeOnly {
    std::vector<std::string> exts;   // "--only-ext jpg,png": keep these extensions
    long long newer_days = 0;        // "--only-newer 30d": keep files modified in the last N days
    std::string owner;               // "--only-owner DOMAIN\\user": keep files with this owner (glob, case-insensitive)
    bool archive_bit = false;        // "--only-archive-bit": keep files with the archive bit set
    // "--only-created 30d": keep files *created*
    // in the last N days. The age comes from Node::ctime, not mtime, so a file
    // copied yesterday keeps the creation time NTFS gave it. Implemented by
    // include_only_created_ok() below, which the post-scan pass calls -
    // tree.cpp keeps owning the pruning, this struct only carries the rule.
    long long newer_created_days = 0;
    bool any() const {
        return !exts.empty() || newer_days > 0 || !owner.empty() || archive_bit ||
               newer_created_days > 0;
    }
};

// ------------------------------------------------- include-only: created arm
// Creation-time cutoff (unix seconds) for the "--only-created N d" arm, or 0
// when that arm is off. now == 0 means "use the wall clock", so a caller that
// already has a timestamp can pass it and keep a whole pass consistent.
inline int64_t include_only_created_cutoff(const IncludeOnly& f, int64_t now = 0) noexcept {
    if (f.newer_created_days <= 0) return 0;
    return days_before(now != 0 ? now : (int64_t)std::time(nullptr), f.newer_created_days);
}

// Does one node pass the "--only-created" arm? True when the arm is off, so an
// unconditional call site is a no-op for every other scan. A node with no
// creation time (0: engines that do not read it yet, or a filesystem without
// it) cannot pass an active "created within" rule - the same rule the mtime
// arm applies to unknown ages.
inline bool include_only_created_ok(const Node& n, const IncludeOnly& f, int64_t now = 0) noexcept {
    const int64_t cutoff = include_only_created_cutoff(f, now);
    if (cutoff == 0) return true;
    return n.ctime > 0 && n.ctime >= cutoff;
}

// ------------------------------------------------------ cloud-tiered files
// True when this node's content lives in the cloud (see NF_CLOUD). Hashing or
// reading such a file downloads it, so content passes must skip the node -
// listing it, sizing it and rolling it up are all still fine and unchanged.
inline bool node_is_cloud_placeholder(const Node& n) noexcept {
    return (n.flags & NF_CLOUD) != 0;
}

// ------------------------------------------------------- optical media size
// ISO9660 / UDF optical media address whole 2048-byte logical sectors, so the
// size a file would occupy there is its length rounded up to that boundary -
// the "optical media size" column. A
// pure function of the logical size, so nothing is stored per node and no
// rollup can drift from it: call optical_size(n.size) at render time.
inline constexpr uint64_t kOpticalSector = 2048;

inline uint64_t optical_size(uint64_t bytes) noexcept {
    if (bytes == 0) return 0;
    constexpr uint64_t kPad = kOpticalSector - 1;
    if (bytes > UINT64_MAX - kPad) return UINT64_MAX;   // saturate, cannot round
    return ((bytes + kPad) / kOpticalSector) * kOpticalSector;
}

inline uint64_t optical_size_of(const Node& n) noexcept { return optical_size(n.size); }

// ---------------------------------------------------------- step timing
// VOLUNDEX_TIMING=1 writes how long each step of a scan took to stderr, counted
// from the first mark. For support and for measuring; off, it is one branch.
inline bool timing_on() {
    static const bool on = [] {
        const char* v = std::getenv("VOLUNDEX_TIMING");
        return v && *v && *v != '0';
    }();
    return on;
}
inline void timing_mark(const char* step) {
    if (!timing_on()) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    fprintf(stderr, "timing %8.1f ms  %s\n", ms, step);
}

// ---------------------------------------------------------- live totals
// What a page can show while a scan is still running: a running total for every
// folder directly below the scan root, and for the folders one level further
// down. The tree cannot be read during a walk - its arena moves as it grows,
// under a lock that every worker needs - so the walkers add each batch to these
// cells instead. The numbers are a preview: a hard-linked file counts where it
// was seen first, and the finished tree settles which name owns the bytes.
class LiveTotals {
public:
    struct Cell {
        std::wstring name;
        Cell*        parent = nullptr;   // null: directly below the scan root
        uint32_t     key = 0;
        bool         dir = true;
        std::atomic<uint64_t> bytes{0}, alloc{0}, files{0}, dirs{0};
    };
    struct Row {
        uint32_t     key = 0, parent = kNone;
        std::wstring name;
        bool         dir = true;
        uint64_t     bytes = 0, alloc = 0, files = 0, dirs = 0;
    };
    static constexpr uint32_t kNone = 0xFFFFFFFFu;
    // Bounds the preview on a folder with a million subfolders. The two levels
    // have their own limit, so the second cannot crowd out the first.
    static constexpr size_t   kMaxPerLevel = 4096;
    // A loose file next to the folders gets its own row from this size on.
    static constexpr uint64_t kBigFile = 64ull << 20;

    // Null once the level is full; the caller then keeps counting into `parent`.
    Cell* add(Cell* parent, const wchar_t* name, size_t len, bool dir) {
        std::lock_guard<std::mutex> g(mu_);
        size_t& used = used_[parent ? 1 : 0];
        if (used >= kMaxPerLevel) return nullptr;
        ++used;
        cells_.emplace_back();
        Cell& c = cells_.back();
        c.name.assign(name, len);
        c.parent = parent;
        c.key = (uint32_t)(cells_.size() - 1);
        c.dir = dir;
        return &c;
    }
    static void count(Cell* c, uint64_t bytes, uint64_t alloc, uint64_t files, uint64_t dirs) {
        for (; c; c = c->parent) {
            c->bytes.fetch_add(bytes, std::memory_order_relaxed);
            c->alloc.fetch_add(alloc, std::memory_order_relaxed);
            c->files.fetch_add(files, std::memory_order_relaxed);
            c->dirs.fetch_add(dirs, std::memory_order_relaxed);
        }
    }
    std::vector<Row> rows() {
        std::lock_guard<std::mutex> g(mu_);
        std::vector<Row> out;
        out.reserve(cells_.size());
        for (const Cell& c : cells_) {
            Row r;
            r.key = c.key;
            r.parent = c.parent ? c.parent->key : kNone;
            r.name = c.name;
            r.dir = c.dir;
            r.bytes = c.bytes.load(std::memory_order_relaxed);
            r.alloc = c.alloc.load(std::memory_order_relaxed);
            r.files = c.files.load(std::memory_order_relaxed);
            r.dirs = c.dirs.load(std::memory_order_relaxed);
            out.push_back(std::move(r));
        }
        return out;
    }
    // Only after the walk: the workers hold pointers to the cells.
    void clear() {
        std::lock_guard<std::mutex> g(mu_);
        cells_.clear();
        used_[0] = used_[1] = 0;
    }

private:
    std::mutex       mu_;
    std::deque<Cell> cells_;             // grows without moving what it holds
    size_t           used_[2] = {0, 0};
};

struct ScanOptions {
    std::wstring path;              // "\\.\\C:" style or a directory
    std::string  engine   = "auto";  // auto | mft | walk
    int          threads  = 0;       // 0 = hardware concurrency
    bool         follow_reparse = false;
    bool         include_meta   = false;  // NTFS metafiles
    bool         dedupe_hardlinks = true;
    int          max_depth = 0;      // 0 = unlimited
    std::vector<std::string> excludes;    // globs, UTF-8, case-insensitive
    // Typed exclusion rules in the query language (name/path/ext/size/mtime/
    // age/attrs/depth/kind...). Applied before descent by the walker and to
    // the finished tree by every other engine.
    std::string  exclude_query;
    LiveTotals*  live = nullptr;          // filled by the walkers; see LiveTotals
    IncludeOnly  include_only;             // "--only-ext/--only-newer/--only-created/--only-owner/--only-archive-bit"
};

// ------------------------------------------------------------------- the tree
// Name of the root that joins the scans of several folders. It is no folder:
// path_of() leaves it out of every path below it.
inline constexpr wchar_t kMultiRoot[] = L"(multi)";

struct Tree {
    std::vector<Node>   nodes;
    std::wstring        names;
    uint32_t            root = 0;
    // Every extra (weightless) name of a hard-linked file, and the node that
    // carries the file's bytes. Both scan engines fill it. A pass that removes
    // nodes needs it: the bytes must move when only their name goes.
    struct Link {
        uint32_t name;
        uint32_t owner;
    };
    std::vector<Link>   links;

    Tree() { clear(); }
    void clear();
    uint32_t add_node(uint32_t parent, const wchar_t* name, size_t len, uint16_t flags);
    uint32_t node_count() const { return (uint32_t)nodes.size(); }
    std::wstring name_of(uint32_t id) const;
    std::string  utf8_name(uint32_t id) const;
    std::string  path_of(uint32_t id) const;     // UTF-8, "C:\a\b"
    bool         multi_root() const;             // the scans of several folders in one
    // Post-order aggregation of size/alloc/files/dirs/newest into directories.
    void aggregate();
    // Deepest-first removal of empty subtrees is not needed; keep the shape.
};

std::string wide_to_utf8(const std::wstring& w);
std::wstring utf8_to_wide(const std::string& s);

// --------------------------------------------------- reading scanned files
// The path to open for a file that is in a scan tree. Usually the same path.
// With --vss-create the tree, the reports and the exclusions use the normal
// path (C:\Users\...), and every file access goes to the shadow copy instead.
// Everything that opens a file because it is in a tree must use this.
std::wstring scanned_file(const std::wstring& path);
std::wstring scanned_file(const std::string& utf8_path);
// Sends paths on `volume` ("C:") to `device` until scan_source_clear(). Set it
// before the scan starts and clear it after the last read; it is not locked.
void scan_source_redirect(const std::wstring& volume, const std::wstring& device);
void scan_source_clear();
#if !defined(_WIN32)
// linux/src/platform_linux.cpp. Where Volundex keeps its own files (history,
// snapshots, audit log): $VOLUNDEX_DATA_DIR, $XDG_DATA_HOME/volundex or
// ~/.local/share/volundex. Never relative to the working directory.
std::string linux_data_dir();
// Creates `dir` and its missing parents, readable by the owner only.
bool linux_make_dirs(const std::string& dir);
// Exclusion globs are case-sensitive on Linux, like every other name there.
bool linux_exclude_glob(const std::wstring& pattern, const std::wstring& text);
// Adds one line naming the kernel file systems a scan left out, if any.
struct ScanStats;
void linux_kernel_mount_note(ScanStats& st, std::vector<std::string>& warnings);
#endif

// ------------------------------------------------------------------- scanners
struct ScanResult {
    bool ok = false;
    std::string engine_used;   // "mft" | "walk"
    std::string error;
    double elapsed_s = 0;
    uint64_t files = 0, dirs = 0, bytes = 0, alloc = 0, errors = 0;
    uint64_t denied_opens = 0; // subset of errors, not an additional failure count
    // Refusals and degradations the caller must surface, never swallow: the
    // printed summary names each one and --json carries them as "warnings".
    std::vector<std::string> warnings;
    uint64_t refused = 0;      // records the engine declined to list (zip: skipped
                               // + encrypted + unsafe + duplicates)
    bool depth_capped = false; // the walk stopped at its depth cap: the tree is
                               // a truncation, and every consumer must know
};

// walk.cpp - bounded-concurrency directory walker, always available.
bool scan_walk(const ScanOptions& opt, Tree& tree, ScanStats& st, std::string& err,
               std::atomic<bool>* cancel = nullptr);
extern std::atomic<bool> g_walk_test_83_only;   // only the self-test sets it

// mft.cpp - raw $MFT reader, requires an elevated handle on \\.\X:.
// Honours opt.excludes (leaf-name globs; a pattern containing a path separator
// makes the engine refuse with a clear message so the dispatcher can fall back
// to the walker), opt.max_depth, opt.include_meta and *cancel.
bool scan_mft(const ScanOptions& opt, Tree& tree, ScanStats& st, std::string& err,
              std::atomic<bool>* cancel = nullptr);

// mft.cpp - end-to-end tests of the record parser (process_record and the
// M7 filters) on synthetic MFT records: compressed/sparse sizes, WOF named
// streams, POSIX names, extension records, exclude/max-depth handling.
// Appends one PASS/FAIL line per case to report and returns true when all pass.
bool mft_record_selftest(std::string& report);

// Dispatcher: honours opt.engine, falls back to walk when MFT is unavailable.
bool scan_dispatch(const ScanOptions& opt, Tree& tree, ScanStats& st,
                   ScanResult& out, std::atomic<bool>* cancel = nullptr);

// The walker's hard depth ceiling below the scan root (walk.cpp). The CLI
// validates --depth to the same number, so no accepted setting promises a
// depth the engine will silently refuse to walk; hitting the cap is counted
// (ScanStats::depth_stops) and warned about, never applied in silence.
inline constexpr uint32_t kWalkMaxDepth = 4096;

// Runs the NTFS parser's synthetic-byte test suite (implemented in mft.cpp).
bool ntfs_selftest(std::string& report);

// history.cpp - scan history in %LOCALAPPDATA%\Volundex\history.tsv
bool history_append(const std::string& root, int64_t ts, uint64_t size, uint64_t alloc,
                    uint64_t files, uint64_t dirs);
std::string history_json(const std::string& root, int limit);
std::string history_path_utf8();
bool history_has_data();

// ----------------------------------------------------------------- analytics
struct FileHit {
    uint32_t id = 0;
    std::string path;
    uint64_t size = 0;
    uint64_t alloc = 0;
    int64_t mtime = 0;
    std::string ext;
    // Duplicate groups only: how many names NTFS has for this inode (1 when the
    // engine could not say or the inode has a single name), and whether --keep
    // selected this copy. Both default so every other caller is unaffected.
    uint16_t links = 1;
    bool keep = false;
};

std::vector<FileHit> largest_files(const Tree& t, size_t limit);
std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> by_extension(const Tree& t, size_t limit);
// age buckets: <30d, <180d, <1y, <2y, <5y, older  -> {bytes, files}
std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> by_age(const Tree& t);

struct DupGroup {
    uint64_t size = 0;   // bytes per copy (content/size); largest copy for by-name
    std::vector<FileHit> files;
    uint64_t wasted = 0;       // naive: every copy but one; size * (n-1) when equal
    uint64_t total = 0;        // sum of all member sizes, before the listing cap
    uint64_t members = 0;      // member count before the listing cap
    // What deleting every copy but one actually frees. Hardlinked names share
    // one inode, so a group is measured in inodes: reclaimable <= wasted, and
    // the difference is the space the aliases already share.
    uint64_t reclaimable = 0;
    // Content mode only: the evidence the group rests on. "quick-whole" - the
    // fingerprint read every byte (files up to 8 MiB) and the group is exact;
    // "full-sha256" / "full-md5" - every listed member's whole content was
    // digested and matched; "quick-sampled" - larger files the fingerprint
    // only sampled (head+tail) and full confirmation did not happen (budget
    // exhausted, disabled, or no complete pass), so membership is the old
    // probabilistic evidence and must not be presented as proof. "size" and
    // "name" name the non-content modes, which read no data at all.
    std::string proof;
};

// Which property makes two files "the same". content is the historical
// size-then-hash search; name compares basenames case-insensitively anywhere in
// the tree; size groups identical lengths only and never reads file data. The
// composite modes require every property they name: size_name is size AND
// basename, size_date is size AND modification time, and so on. Names fold
// case; dates compare to the second. The CLI codes are mnemonics -
// m=size, d=date, n=name, w=without extension, c=content - so --by mdn means
// "size+name" and --by nw means "name without extension".
enum class DupBy {
    content,          // mmdc: size prefilter, then full-content digests
    name,             // nn: basename, case-insensitive
    size,             // mm: identical length only
    size_name,        // mdn
    size_date,        // mdd
    name_noext,       // nw: basename minus its extension
    size_name_date    // mmn
};
enum class DupKeep { newest, oldest, none };

struct DupOptions {
    DupBy by = DupBy::content;
    DupKeep keep = DupKeep::newest;
    uint64_t min_size = 1;
    size_t max_groups = 50;
    size_t max_files_per_group = 200;
    IncludeOnly include_only;         // only .exts is consulted: --only-ext
    std::vector<std::string> excludes;  // leaf or path globs, UTF-8, case-insensitive
    size_t hash_budget = 400000;      // content mode: files hashed at most
    // Hard byte budget for hashing, per search: quick fingerprints and
    // full-content confirmations both charge what they actually read. 0 means
    // no limit; the default keeps a whole-tree duplicate search inside a
    // bounded amount of I/O (8 GiB) instead of reading a 40 TB volume.
    uint64_t hash_byte_budget = 8ull << 30;
    // Confirm the large (>8 MiB) quick-fingerprint groups by digesting every
    // member's whole content, so two files with identical ends but different
    // middles can never be reported as duplicates.
    bool full_confirm = true;
    HashAlgo full_algo = HashAlgo::sha256;
};

// What one duplicate search actually did, so a caller can say how much of the
// answer is proven. files_full_confirmed counts group members whose own
// full-content digest matched; files_quick_exact counts members of groups the
// fingerprint read whole; files_probabilistic counts members carried only by
// the head+tail sample - reported, but never as proof.
struct DupRunStats {
    uint64_t hash_budget_bytes = 0;   // limit in force (0 = unlimited)
    uint64_t bytes_hashed = 0;        // quick + full bytes actually read
    bool budget_exhausted = false;    // the byte budget stopped hashing early
    size_t files_full_confirmed = 0;
    size_t files_quick_exact = 0;
    size_t files_probabilistic = 0;
    // Files rejected before bucketing for one stated reason only: their size
    // is below min_size. The default min_size is 1 MiB, so on a typical volume
    // this is the largest number in the struct and it answers "why is my file
    // not in the report" without a debug build.
    size_t skipped_too_small = 0;
};

std::vector<DupGroup> find_duplicates(const Tree& t, uint64_t min_size, size_t max_groups, size_t max_files_per_group);
std::vector<DupGroup> find_duplicates(const Tree& t, const DupOptions& opt);
std::vector<DupGroup> find_duplicates(const Tree& t, const DupOptions& opt, DupRunStats* stats);

// Lowered extension of one node, including the dot, "(none)" when the name has
// no usable suffix. Same rules as the /extensions view; the reused buffer
// keeps a full-tree sweep allocation-free.
void node_extension(const Tree& t, uint32_t id, std::string& out);

// Takes things that were deleted from the disk out of a finished tree, with all
// below them. The bytes of a hard-linked file move to a name that is still
// there. Every node gets a new id: new_ids[old], or kNoNode.
void tree_remove(Tree& t, const std::vector<uint32_t>& gone, ScanStats* stats, std::vector<uint32_t>& new_ids);

// Applies ScanOptions-style include-only filters to a finished tree: files
// (and only files) that do not pass are removed, then the tree is
// re-aggregated, so every total shrinks to what passed. Directories stay as
// structure. Returns true; the counts of what was removed are added to
// *stats when given (filtered/files/bytes/alloc) so callers can keep the scan
// statistics consistent with the tree.
bool tree_apply_include_only(Tree& t, const IncludeOnly& f, ScanStats* stats);

// -------------------------------------------------------------------- output
class Json {
public:
    std::string out;
    Json& obj();
    Json& arr();
    Json& end_obj();
    Json& end_arr();
    Json& key(const std::string& k);
    Json& v(const std::string& s);
    Json& v(const char* s);
    Json& v(bool b);
    Json& v(double d, int prec = 2);
    Json& v(long long i);
    Json& v(unsigned long long i);
    Json& v_null();
    void comma();
    static std::string esc(const std::string& s);
private:
    std::vector<bool> first_;
};

std::string human_bytes(uint64_t n);
// A decimal number as a size: what is too large becomes the largest size, what is
// below zero or no number becomes 0. A plain cast is undefined for those.
inline uint64_t as_size(double v) {
    return v >= 18446744073709551616.0 ? UINT64_MAX : v > 0 ? (uint64_t)v : 0;
}
std::string iso8601(int64_t unix_secs);

// case-insensitive wildcard match ('*' and '?' are the only metacharacters)
bool match_glob(const std::wstring& pattern, const std::wstring& text);
// "10", "10K", "1.5G" -> bytes
uint64_t parse_size(const std::string& s, bool* ok);

// ------------------------------------------------------ ownership/permissions
// "DOMAIN\user" for a file or directory, UTF-8; "" when the owner SID cannot be
// resolved (unmapped SID, FAT volume, access denied). Free of Win32 error paths:
// it returns "" rather than failing a scan.
std::string owner_of_path(const std::string& utf8_path);

// logical / allocated bytes. 1.0 when nothing is allocated, ~1.0 for a plain
// file, > 1.0 when compression or sparseness made the data smaller on disk.
double compression_ratio(uint64_t logical, uint64_t allocated);

// Self-checks for the two helpers above; appends PASS/FAIL lines to report and
// returns true when every check passed.
bool owner_selftest(std::string& report);

} // namespace volundex
