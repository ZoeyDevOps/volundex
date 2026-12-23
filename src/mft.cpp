// Volundex - open-source disk space intelligence
// SPDX-License-Identifier: Apache-2.0
//
// mft.cpp - raw NTFS $MFT reader.
//
// Opens \\.\X: , asks the filesystem where the MFT lives, decodes $MFT's own
// $DATA runlist and then streams the table straight off the volume into the
// flat node arena. No directory traversal, no per-record heap allocation.
//
// Layout notes live next to the code that decodes them; ntfs.h carries the
// structure table with the byte offsets.
#include <mutex>          // ScanStats::err_mu, independent of common.h's own includes
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "common.h"
#include "query.h"
#include "ntfs.h"
// The byte-range seam: a --vhd scan target is a VHD/VHDX image opened by
// vhd.cpp, read through volundex::vhd::VolumeReader instead of a volume handle.
#include "vhd.h"

#include <algorithm>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <deque>
#include <atomic>
#include <condition_variable>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

// ------------------------------------------------------------- byte helpers
// NTFS is little-endian and every supported Windows target is little-endian,
// so a plain memcpy gives the decoded value. memcpy also keeps the compiler
// from assuming alignment: records are packed back to back at any offset.
inline uint16_t rd16(const void* p) { uint16_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint32_t rd32(const void* p) { uint32_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint64_t rd64(const void* p) { uint64_t v; std::memcpy(&v, p, sizeof v); return v; }
inline void wr16(void* p, uint16_t v) { std::memcpy(p, &v, sizeof v); }

} // namespace

namespace volundex {
// tree.cpp: which name of a file carries its bytes, and moving them.
uint32_t hardlink_owner(const Tree& tree, const std::vector<uint32_t>& names);
void copy_weight(Node& to, const Node& from);
} // namespace volundex

namespace volundex {
namespace {

constexpr uint32_t kFctlGetNtfsVolumeData = 0x00090064;
// CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 25, METHOD_BUFFERED, FILE_ANY_ACCESS)
constexpr uint32_t kFctlGetNtfsFileRecord = 0x00090068;
// CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 26, METHOD_BUFFERED, FILE_ANY_ACCESS)

constexpr uint64_t kHardCapRecords = 64ull * 1024ull * 1024ull;  // safety stop
constexpr size_t   kReadPiece      = 4ull * 1024ull * 1024ull;   // one read request
// Requests in flight. Two are enough: more made a whole scan at most 4% faster
// (3.12 s with 2, 2.99 s to 3.08 s with 8 to 32). It is kept low on purpose: the
// project's PC crashed twice during heavier raw reads, cause not established.
constexpr size_t   kReadQueue      = 2;
constexpr uint32_t kMaxNames       = 1024; // names kept per inode: the NTFS hard-link limit
constexpr uint32_t kMaxNameChars   = 512;  // stack scratch for one name

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return std::string(buf);
}

std::string win32_msg(DWORD code) {
    char buf[512] = {};
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, buf, (DWORD)sizeof buf - 1, nullptr);
    std::string s;
    if (n != 0) s.assign(buf, n);
    while (!s.empty()) {
        char c = s.back();
        if (c == '\r' || c == '\n' || c == ' ' || c == '.') s.pop_back();
        else break;
    }
    if (s.empty()) s = fmt("Win32 error %lu", (unsigned long)code);
    return s;
}

// ------------------------------------------------------------------- handle
class win_handle {
public:
    win_handle() = default;
    explicit win_handle(HANDLE h) : h_(h) {}
    ~win_handle() { reset(); }
    win_handle(const win_handle&) = delete;
    win_handle& operator=(const win_handle&) = delete;
    HANDLE get() const { return h_; }
    bool valid() const { return h_ != INVALID_HANDLE_VALUE && h_ != nullptr; }
    void reset(HANDLE h = INVALID_HANDLE_VALUE) {
        if (h_ != INVALID_HANDLE_VALUE && h_ != nullptr) CloseHandle(h_);
        h_ = h;
    }
private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

// Volume device path from anything the caller may hand us: "C:", "C:\",
// "C:/", "C:\some\dir", "\\.\C:" or "\\?\C:\...".
bool volume_device_path(const std::wstring& in, std::wstring& out) {
    std::wstring s = in;
    while (!s.empty() && (s.front() == L' ' || s.front() == L'\t' || s.front() == L'"')) s.erase(s.begin());
    while (!s.empty() && (s.back() == L' ' || s.back() == L'"')) s.pop_back();
    if (s.compare(0, 4, L"\\\\?\\") == 0) s.erase(0, 4);
    else if (s.compare(0, 4, L"\\\\.\\") == 0) s.erase(0, 4);
    if (s.size() < 2 || s[1] != L':' || !iswalpha(s[0])) return false;
    wchar_t drive = (wchar_t)towupper(s[0]);
    out.assign(L"\\\\.\\");
    out += drive;
    out += L':';
    return true;
}

// --------------------------------------------------------------- MFT records
struct extent {
    int64_t  lcn;
    uint64_t clusters;
};

struct name_hit {
    uint64_t       parent;   // low 48 bits of the parent FRN
    uint64_t       alloc;
    uint64_t       real;
    uint32_t       file_flags;
    const uint8_t* name;     // UTF-16LE bytes inside the record
    uint32_t       nlen;     // characters
    uint8_t        ns;
};

// Per-inode MFT breadth, computed once per base record in process_base and
// carried unchanged through the pending queue to whichever name actually
// places the inode in the tree. Fields mirror the Node members of the same
// name (see common.h); keeping them in one struct means emit_node writes them
// in one place and no engine path can set half of them.
struct ent_data {
    uint32_t hard_links   = 0;   // the record header's own count, 0 when unknown
    uint64_t ads_bytes    = 0;   // logical bytes of named $DATA streams
    uint32_t ads_streams  = 0;   // count of named $DATA streams
    uint64_t comp_logical = 0;   // data_size (0x30) of compressed/sparse streams
    uint64_t comp_alloc   = 0;   // allocated_size (0x28) of the same streams
    uint64_t comp_stored  = 0;   // compressed_size (0x40) of the same streams
    uint32_t link_count   = 0;   // FILE_NAME entries resolving to this record
    uint64_t slack        = 0;   // alloc - size when positive (cluster waste)
};

struct pending_ent {
    uint64_t     parent_frn;
    uint64_t     frn;
    uint64_t     size;
    uint64_t     alloc;
    int64_t      mtime;
    int64_t      ctime;      // creation time, carried with mtime
    uint16_t     flags;
    bool         primary;    // first name of the inode -> owns the FRN key
    uint64_t     saved;      // bytes link_saved gets when this name emits
    ent_data     ed;         // MFT breadth carried through the pending queue
    std::wstring name;
};

// A FILE_NAME parked beyond the record that held it: extension records are
// streamed past in MFT order and may arrive before or after their base, so
// their attributes must outlive the record buffer (M3).
struct name_copy {
    uint64_t parent = 0;
    uint64_t alloc = 0;
    uint64_t real = 0;
    uint32_t file_flags = 0;
    uint8_t  ns = 0;
    uint32_t nlen = 0;
    std::vector<uint16_t> name;   // nlen UTF-16 units; parked by the hundred thousand
};

// One $DATA part whose size fields can be trusted: the part with
// lowest_vcn == 0. ntfs-3g's layout.h says it best: "The sizes below are only
// used when lowest_vcn is zero, as otherwise it would be difficult to keep
// them up-to-date" - continuation parts carry stale copies.
struct stream_part {
    bool     have = false;
    std::wstring name;      // L"" for the unnamed stream
    uint64_t size = 0;      // logical bytes
    uint64_t alloc = 0;     // bytes on disk
    uint64_t alloc28 = 0;   // allocated_size (0x28) as stored - the would-be
                            // allocation even when the stream is compressed
    uint64_t stored = 0;    // compressed_size (0x40); 0 when the field is absent
    uint16_t flags = 0;
};

constexpr uint32_t kMaxStreams   = 8;         // named $DATA streams kept per record
constexpr size_t   kMaxExtRecs   = 1u << 20;  // parked extension records

// ------------------------------------------------------------- M7 filters
// The MFT stream has leaf names but no full paths, so a pattern containing a
// path separator cannot be evaluated here. mft_filter_build refuses those with
// a clear message (the dispatcher then falls back to the walker); leaf globs
// are matched exactly like the walker matches them.
struct mft_filter {
    bool any = false;
    bool has_path_patterns = false;
    std::vector<std::wstring> leaf_patterns;
};

struct ext_rec {   // attributes parked from a base's extension record(s)
    std::vector<name_copy> names;
    std::vector<stream_part> streams;
};

// Parsed state of one base record. Kept alive in deferred_names when the
// record carried no usable FILE_NAME at parse time (it may live in an
// extension record that arrives later in the MFT stream), and in deferred_data
// when it was emitted with only the stale FILE_NAME sizes and its $DATA
// arrives later.
struct base_core {
    uint64_t idx = 0;
    uint16_t hard_links = 0;   // record header 0x12
    uint64_t frn = 0;
    uint16_t rflags = 0;
    uint16_t data_attr_flags = 0;
    uint32_t std_flags = 0;
    uint32_t ff = 0;
    uint16_t nf = 0;
    bool     is_dir = false;
    int64_t  mtime = 0;
    int64_t  ctime = 0;
    int64_t  fn_mtime = 0;
    int64_t  fn_ctime = 0;
    bool     have_mtime = false;
    bool     have_ctime = false;
    bool     have_fn_mtime = false;
    bool     have_fn_ctime = false;
    uint32_t named_overflow = 0;
    uint32_t nnamed = 0;
    stream_part unnamed;
    stream_part named[kMaxStreams];
    uint64_t prim_real = 0;
    uint64_t prim_alloc = 0;
    bool      have_dos = false;   // the only name so far is the 8.3 alias
    name_copy dos;
};

struct mft_debug;  // implausible-record dump, defined below

// Record number -> node. The keys are record numbers below the size of $MFT, so
// a plain array does what a hash map of 3.5 million entries did, with a quarter
// of the memory and no hashing. A number past kHardCapRecords cannot belong to a
// record that was read; it is simply not found, and nothing is allocated for it.
class frn_index {
public:
    void reserve(uint64_t n) { node_.reserve((size_t)std::min<uint64_t>(n, kHardCapRecords)); }
    uint32_t get(uint64_t frn) const {
        return frn < node_.size() ? node_[(size_t)frn] : Node::kNoNode;
    }
    // Like unordered_map::emplace: the first node recorded for a number stays.
    void emplace(uint64_t frn, uint32_t node) {
        if (frn >= kHardCapRecords) return;
        if (frn >= node_.size()) node_.resize((size_t)frn + 1, Node::kNoNode);
        if (node_[(size_t)frn] == Node::kNoNode) node_[(size_t)frn] = node;
    }
private:
    std::vector<uint32_t> node_;
};

struct alias_ref {
    uint64_t frn;
    uint32_t node;
};

struct scan_ctx {
    Tree*                                   tree = nullptr;
    ScanStats*                              st = nullptr;
    const ScanOptions*                      opt = nullptr;
    frn_index*                              frn_map = nullptr;
    std::vector<pending_ent>*               pending = nullptr;
    uint32_t rec_size = 0;
    uint32_t sector = 0;
    uint64_t rec_index = 0;
    bool dedupe = true;
    bool include_meta = false;
    uint32_t max_depth = 0;   // opt.max_depth, 0 = unlimited
    mft_filter filter;        // leaf-name excludes (M7)
    std::unordered_set<uint64_t> dropped;    // excluded / depth-capped dirs
    std::unordered_set<uint64_t> too_deep;   // dirs at kWalkMaxDepth and below
    // Files whose first name was left out although they may have others, with
    // what they weigh; and every extra name that was placed. settle_links()
    // brings the two together.
    std::unordered_map<uint64_t, Node> lost;
    std::vector<alias_ref> aliases;
    bool check_number = false;   // records of an image must carry their own number
    uint64_t misnumbered = 0;    // ... those that did not, and the used ones that did
    uint64_t in_use = 0;
    std::unordered_set<uint64_t> skipped;    // other inodes left out on purpose
    std::unordered_map<uint64_t, ext_rec> ext_map;  // parked extension records (M3)
    // Base records that need a second look after the stream has been read:
    //   deferred_names: no long FILE_NAME yet (the name is in an extension)
    //   deferred_data : emitted with FILE_NAME sizes only (the $DATA is later)
    std::unordered_map<uint64_t, base_core> deferred_names;
    std::unordered_map<uint64_t, base_core> deferred_data;
    std::atomic<bool>* cancel = nullptr;
    bool cancelled = false;
    mft_debug* dbg = nullptr;  // implausible-record dump, off unless env var set
};

std::string err_at(const char* what, uint64_t idx) {
    return fmt("%s (record %llu)", what, (unsigned long long)idx);
}

// ------------------------------------------------------------- M7 helpers
// Reduce a path-shaped exclusion to a single entry-name pattern when that is
// all it constrains: "*\node_modules\*" and "\node_modules\" both mean "any
// entry called node_modules". Returns false when the pattern names a real
// path (two or more distinct segments), which the MFT engine cannot express.
//
// This exists because the shipped default settings carry
// {"exclude":["*\\node_modules\\*"]}, so `volundex scan C: --engine mft` with
// fresh defaults used to refuse before it even looked at elevation, and a refused --vhd scan fell through into the same error.
bool mft_leaf_from_path(const std::wstring& w, std::wstring& leaf) {
    std::vector<std::wstring> segs;
    size_t i = 0;
    while (i <= w.size()) {
        size_t j = w.find(L'\\', i);
        if (j == std::wstring::npos) j = w.size();
        std::wstring s = w.substr(i, j - i);
        if (!s.empty() && s != L"*") segs.push_back(s);
        if (j == w.size()) break;
        i = j + 1;
    }
    if (segs.size() != 1) return false;
    leaf = segs[0];
    return true;
}

bool mft_filter_build(const ScanOptions& opt, mft_filter& out, std::string& err) {
    for (const std::string& e : opt.excludes) {
        std::wstring w = utf8_to_wide(e);
        if (w.find(L'\\') != std::wstring::npos) {
            std::wstring leaf;
            if (mft_leaf_from_path(w, leaf)) {
                out.leaf_patterns.push_back(std::move(leaf));
                continue;
            }
            out.has_path_patterns = true;
            err = "mft: exclusion pattern \"" + e +
                  "\" names a specific path; the MFT engine can only match "
                  "entry names - rerun with --engine walk";
            return false;
        }
        out.leaf_patterns.push_back(std::move(w));
    }
    out.any = !out.leaf_patterns.empty();
    return true;
}

bool mft_filter_leaf(const mft_filter& f, const uint16_t* name, uint32_t nchars) {
    if (!f.any) return false;
    const std::wstring leaf((const wchar_t*)name, nchars);
    for (const std::wstring& pat : f.leaf_patterns)
        if (match_glob(pat, leaf)) return true;
    return false;
}

// May an entry at this depth exist when --max-depth is set? Mirrors the
// walker: a directory at depth d is only descended into when d < max_depth,
// so no entry deeper than max_depth is ever emitted.
inline bool mft_depth_allows(uint32_t depth, uint32_t max_depth) {
    return max_depth == 0 || depth <= max_depth;
}

// M2: on-disk footprint of one $DATA part. For compressed or sparse
// attributes 0x28 (allocated_size) is the logical allocation; the real figure
// is compressed_size at 0x40 - zero for a fully sparse stream. When the field
// is missing from a compressed attribute the record is malformed and the
// stale allocation is kept, with the defect recorded as an error.
// The raw pair is kept as well (alloc28 = 0x28, stored = 0x40) so the
// compression triple on the node can report both without re-deriving them.
void data_part_sizes(scan_ctx& c, const ntfs::attr_view& av, uint64_t idx,
                     uint64_t& size, uint64_t& alloc,
                     uint64_t& alloc28, uint64_t& stored) {
    alloc28 = 0;
    stored = 0;
    if (av.non_resident) {
        size = av.data_size;
        alloc = av.alloc_size;
        alloc28 = av.alloc_size;
        if (av.flags & (ntfs::kAttrFlagCompressed | ntfs::kAttrFlagSparse)) {
            // compressed_size sits at attribute offset 0x40; the attribute is
            // long enough to carry it exactly when length >= 0x48. (Do not use
            // ntfs::attr_has_compressed_size: it shifts the tail past the name.)
            if (av.length >= 0x48u) {
                stored = av.compressed_size;
                alloc = av.compressed_size;
            } else if (av.flags & ntfs::kAttrFlagCompressed) {
                c.st->note_error(err_at(
                    "mft: compressed $DATA is too short for its compressed_size", idx));
            }
        }
    } else {
        size = av.value_len;
        alloc = 0;
    }
}

// Is (parent, name) already among the collected hits? A Win32 name and its
// POSIX copy describe the same directory entry; counting both would invent a
// hardlink (M3).
bool name_present(const name_hit* hits, uint32_t nhits, uint64_t parent,
                  const uint16_t* name, uint32_t nlen) {
    for (uint32_t i = 0; i < nhits; ++i)
        if (hits[i].parent == parent && hits[i].nlen == nlen &&
            std::memcmp(hits[i].name, name, (size_t)nlen * 2u) == 0)
            return true;
    return false;
}

// ----------------------------------------------------- debug dump (diagnostics)
// VOLUNDEX_MFT_DEBUG=<path> (or =1) records the $MFT records whose size fails the
// plausibility check, so an elevated run can be diagnosed after the fact. The
// first 20 get a full dump: record header, the structured attribute walk, the
// raw bytes of the $DATA and first FILE_NAME attributes and the whole record
// hex. Every further implausible record adds one summary line, capped at 2000
// so the file stays bounded. Off by default; costs nothing when unset.
struct mft_debug {
    bool        on = false;
    std::string path;
    uint32_t    dumped = 0;   // full dumps written
    uint32_t    lines = 0;    // summary lines written
    FILE*       fh = nullptr;
};

std::string debug_ascii(const uint16_t* p, uint32_t n) {
    std::string s;
    for (uint32_t i = 0; i < n && i < 96; ++i) {
        const uint16_t ch = p[i];
        s += (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
    }
    return s;
}

void debug_hex(FILE* fh, const std::string& tag, const uint8_t* p, uint32_t n) {
    std::fprintf(fh, "%s\n", tag.c_str());
    for (uint32_t i = 0; i < n; i += 32) {
        std::fprintf(fh, "  %04x:", i);
        for (uint32_t j = 0; j < 32 && i + j < n; ++j) std::fprintf(fh, " %02x", p[i + j]);
        std::fputc('\n', fh);
    }
}

void debug_dump_record(scan_ctx& c, const uint8_t* rec, uint64_t idx, uint16_t rflags,
                       uint64_t size, uint64_t alloc,
                       uint64_t data_size, uint64_t data_alloc, bool have_data,
                       uint16_t data_attr_flags,
                       const name_hit& prim, bool is_dir) {
    if (c.dbg == nullptr) return;   // diagnostics only; selftests have no debug sink
    mft_debug& d = *c.dbg;
    if (!d.on || d.lines >= 2000) return;
    if (!d.fh) {
        d.fh = std::fopen(d.path.c_str(), "wb");
        if (!d.fh) { d.on = false; return; }
    }
    std::fprintf(d.fh,
                 "IMPL idx=%llu rflags=0x%04x have_data=%d "
                 "data_size=0x%016llx data_alloc=0x%016llx dflags=0x%04x "
                 "fn_real=0x%016llx fn_alloc=0x%016llx "
                 "size=0x%016llx alloc=0x%016llx name=\"%s\" parent=%llu\n",
                 (unsigned long long)idx, (unsigned)rflags, have_data ? 1 : 0,
                 (unsigned long long)data_size, (unsigned long long)data_alloc,
                 (unsigned)data_attr_flags,
                 (unsigned long long)prim.real, (unsigned long long)prim.alloc,
                 (unsigned long long)size, (unsigned long long)alloc,
                 debug_ascii((const uint16_t*)prim.name, prim.nlen).c_str(),
                 (unsigned long long)prim.parent);
    ++d.lines;
    if (d.dumped >= 20) { std::fflush(d.fh); return; }
    ++d.dumped;

    uint32_t used = rd32(rec + 0x18);
    if (used > c.rec_size) used = c.rec_size;
    uint16_t attrs_off = rd16(rec + 0x14);
    std::fprintf(d.fh, "=== implausible record dump #%u (mft index %llu) ===\n",
                 d.dumped, (unsigned long long)idx);
    std::fprintf(d.fh,
                 "rec_size=%u rflags=0x%04x used=0x%x attrs_off=0x%x "
                 "base_ref=0x%016llx sector=%u\n",
                 c.rec_size, (unsigned)rflags, used, (unsigned)attrs_off,
                 (unsigned long long)rd64(rec + 0x20), (unsigned)c.sector);
    ntfs::attr_iter ait;
    ntfs::attr_iter_init(&ait, rec, used, attrs_off);
    ntfs::attr_view av;
    uint32_t ai = 0;
    const uint8_t* data_raw = nullptr;
    const uint8_t*  fn_raw = nullptr;
    while (ntfs::attr_iter_next(&ait, &av)) {
        std::fprintf(d.fh,
                     "[attr %u] off=0x%03x type=0x%08x len=0x%03x nonres=%u "
                     "name_len=%u name_off=0x%04x flags=0x%04x id=%u",
                     ai++, av.offset, av.type, av.length,
                     (unsigned)av.non_resident, (unsigned)av.name_len,
                     (unsigned)av.name_off, (unsigned)av.flags,
                     (unsigned)rd16(rec + av.offset + 0x0E));
        if (av.non_resident) {
            std::fprintf(d.fh,
                         " lowest_vcn=%llu highest_vcn=%llu rl_off=0x%x rl_len=%u "
                         "alloc=%llu data=%llu init=%llu\n",
                         (unsigned long long)av.lowest_vcn,
                         (unsigned long long)av.highest_vcn,
                         (unsigned)av.runlist_off, (unsigned)av.runlist_len,
                         (unsigned long long)av.alloc_size,
                         (unsigned long long)av.data_size,
                         (unsigned long long)av.init_size);
            if (av.type == ntfs::kAttrData && data_raw == nullptr)
                data_raw = rec + av.offset;
        } else {
            std::fprintf(d.fh, " value_len=%u value_off=0x%x\n",
                         av.value_len, (unsigned)av.value_off);
            if (av.type == ntfs::kAttrFileName && fn_raw == nullptr)
                fn_raw = rec + av.offset + av.value_off;
        }
    }
    if (ait.malformed) std::fprintf(d.fh, "[attr walk ended malformed]\n");
    std::fprintf(d.fh,
                 "computed: have_data=%d data_size=%llu data_alloc=%llu "
                 "fn_real=%llu fn_alloc=%llu -> size=%llu alloc=%llu is_dir=%d\n",
                 have_data ? 1 : 0, (unsigned long long)data_size,
                 (unsigned long long)data_alloc, (unsigned long long)prim.real,
                 (unsigned long long)prim.alloc, (unsigned long long)size,
                 (unsigned long long)alloc, is_dir ? 1 : 0);
    if (data_raw != nullptr)
        debug_hex(d.fh, fmt("$DATA attr raw 0x48 bytes at rec+0x%03x:",
                            (unsigned)(data_raw - rec)), data_raw, 0x48);
    if (fn_raw != nullptr)
        debug_hex(d.fh, fmt("FILE_NAME value raw at rec+0x%03zx:",
                            (size_t)(fn_raw - rec)), fn_raw, 0x48);
    debug_hex(d.fh, fmt("full record (%u bytes):", c.rec_size), rec, c.rec_size);
    std::fflush(d.fh);
}

// Bytes and breadth a set of $DATA streams contribute to a node. `floor_real`
// / `floor_alloc` are the FILE_NAME sizes, used only while the unnamed $DATA is
// missing (stale, but the only figure the record has). On-disk bytes come from
// compressed_size for compressed/sparse streams (M2).
struct stream_metrics {
    uint64_t size = 0;
    uint64_t alloc = 0;
    uint64_t ads_bytes = 0;
    uint32_t ads_streams = 0;
    uint64_t comp_logical = 0;
    uint64_t comp_alloc = 0;
    uint64_t comp_stored = 0;
    uint64_t slack = 0;          // cluster waste of the unnamed stream
    bool     have_data = false;
};

// What a set of streams means for a node: the breadth fields, and whether the
// figures can be true at all. NTFS cannot describe a file larger than its
// volume, and a volume cannot exceed 256 TiB. The byte fields die with an
// implausible record (their source is the same untrusted sizes); the counts
// stay, they describe structure, not bytes.
bool weigh(const stream_metrics& m, ent_data& ed) {
    ed.ads_streams = m.ads_streams;
    if (!ntfs::plausible_record_size(m.size, m.alloc) ||
        !ntfs::plausible_record_size(m.ads_bytes, 0))
        return false;
    ed.ads_bytes = m.ads_bytes;
    ed.comp_logical = m.comp_logical;
    ed.comp_alloc = m.comp_alloc;
    ed.comp_stored = m.comp_stored;
    ed.slack = m.slack;
    return true;
}

// The bytes and breadth of an inode, everything that belongs to one name only.
void set_weight(Node& n, uint64_t size, uint64_t alloc, const ent_data& ed) {
    n.size = size;
    n.alloc = alloc;
    n.ads_bytes = ed.ads_bytes;
    n.ads_streams = (uint16_t)std::min<uint32_t>(ed.ads_streams, 0xFFFFu);
    n.comp_logical = ed.comp_logical;
    n.comp_alloc = ed.comp_alloc;
    n.comp_stored = ed.comp_stored;
    n.link_count = (uint16_t)std::min<uint32_t>(ed.link_count, 0xFFFFu);
    n.slack = ed.slack;
}

// Append one node. The name is bounced through a fixed stack buffer so no
// allocation happens for the common case (Tree::add_node copies it anyway).
// ed carries the per-inode MFT breadth; every emission path (live, pending,
// orphan) funnels through here so the node fields are set in exactly one place.
uint32_t emit_node(scan_ctx& c, uint32_t parent, const uint16_t* name, uint32_t nchars,
                   uint16_t flags, uint64_t size, uint64_t alloc, int64_t mtime,
                   int64_t ctime, const ent_data& ed) {
    wchar_t wbuf[kMaxNameChars];
    if (nchars > kMaxNameChars) nchars = kMaxNameChars;
    for (uint32_t i = 0; i < nchars; ++i) wbuf[i] = (wchar_t)name[i];
    uint32_t id = c.tree->add_node(parent, wbuf, nchars, flags);
    if (id < c.tree->nodes.size()) {
        Node& n = c.tree->nodes[id];
        n.mtime = mtime;
        n.ctime = ctime;
        set_weight(n, size, alloc, ed);
    }
    return id;
}

// Place one name of an inode whose parent is already resolved. Applies the
// exclude filter, --max-depth, the depth cap and the transitive drop of excluded
// or capped directories, then emits the node and records the statistics at the
// moment it is actually emitted (M7). Returns true when the name was handled
// (placed or deliberately dropped); false when its parent is still unknown, or
// is a record that is not a directory and so cannot hold anything.
bool place_resolved(scan_ctx& c, uint64_t parent_frn, uint64_t frn, const uint16_t* name,
                    uint32_t nchars, uint16_t flags, uint64_t size, uint64_t alloc,
                    int64_t mtime, int64_t ctime, bool primary, uint64_t saved,
                    const ent_data& ed) {
    const bool is_dir = (flags & NF_DIR) != 0;
    // Leaves this name out. A directory takes its descendants along. A file may
    // have other names elsewhere that stay, and the bytes must not vanish with
    // the first one: what the inode weighs is kept for settle_links().
    auto leave_out = [&](std::unordered_set<uint64_t>& dirs, bool excluded) {
        if (excluded) c.st->filtered.fetch_add(1, std::memory_order_relaxed);
        if (!primary) return true;
        if (is_dir) {
            dirs.insert(frn);
            return true;
        }
        c.skipped.insert(frn);
        if (ed.hard_links != 1) {
            Node n;
            n.flags = flags;
            n.mtime = mtime;
            n.ctime = ctime;
            set_weight(n, size, alloc, ed);
            c.lost.emplace(frn, n);
        }
        return true;
    };
    if (mft_filter_leaf(c.filter, name, nchars)) return leave_out(c.dropped, true);
    if (c.dropped.count(parent_frn) != 0) return leave_out(c.dropped, true);
    if (c.too_deep.count(parent_frn) != 0) return leave_out(c.too_deep, false);
    const uint32_t parent = c.frn_map->get(parent_frn);
    if (parent == Node::kNoNode) return false;
    if (parent != c.tree->root && !c.tree->nodes[parent].is_dir()) return false;
    const uint32_t depth = c.tree->nodes[parent].depth + 1;
    if (!mft_depth_allows(depth, c.max_depth)) return leave_out(c.dropped, true);

    c.st->entries.fetch_add(1, std::memory_order_relaxed);
    if (is_dir) {
        if (primary) c.st->dirs.fetch_add(1, std::memory_order_relaxed);
        else c.st->links.fetch_add(1, std::memory_order_relaxed);
    } else if ((flags & NF_HARDLINK) == 0) {
        // Without de-duplication every name counts as a file with its own
        // weight, as in the walker. The flag decides, as it does in aggregate().
        c.st->files.fetch_add(1, std::memory_order_relaxed);
        c.st->bytes.fetch_add(size, std::memory_order_relaxed);
    } else {
        // A further name of an inode whose bytes were counted on the first one.
        c.st->links.fetch_add(1, std::memory_order_relaxed);
        c.st->link_saved.fetch_add(saved, std::memory_order_relaxed);
    }
    const uint32_t id = emit_node(c, parent, name, nchars, flags, size, alloc, mtime, ctime, ed);
    if (primary) c.frn_map->emplace(frn, id);
    else if (!is_dir) c.aliases.push_back({frn, id});
    if (primary && is_dir && depth >= kWalkMaxDepth) {
        // The walker's limit, for the same reason: a chain of a hundred thousand
        // directories is not a file system anyone uses, and code that follows a
        // tree downwards must not be driven that deep by a crafted image.
        std::string note;
        if (c.st->depth_stops.load(std::memory_order_relaxed) == 0) {
            note = c.tree->path_of(id);
            if (note.size() > 160) note = note.substr(0, 157) + "...";
            note = "depth cap: more than " + std::to_string(kWalkMaxDepth) +
                   " levels below the root, stopped at " + note +
                   "; deeper entries are missing from this report";
        }
        c.too_deep.insert(frn);
        c.st->note_depth_stop(note);
    }
    return true;
}

// Place a node under its parent when the parent is already known, otherwise
// park it for the post-pass. Parents can appear after their children because
// the MFT is emitted in creation order, not in tree order.
void place_name(scan_ctx& c, uint64_t parent_frn, uint64_t frn, const uint16_t* name,
                uint32_t nchars, uint16_t flags, uint64_t size, uint64_t alloc,
                int64_t mtime, int64_t ctime, bool primary, uint64_t saved,
                const ent_data& ed) {
    if (place_resolved(c, parent_frn, frn, name, nchars, flags, size, alloc,
                       mtime, ctime, primary, saved, ed))
        return;
    pending_ent p;
    p.parent_frn = parent_frn;
    p.frn = frn;
    p.size = size;
    p.alloc = alloc;
    p.mtime = mtime;
    p.ctime = ctime;
    p.flags = flags;
    p.primary = primary;
    p.saved = saved;
    p.ed = ed;
    if (nchars > kMaxNameChars) nchars = kMaxNameChars;
    wchar_t wbuf[kMaxNameChars];
    for (uint32_t i = 0; i < nchars; ++i) wbuf[i] = (wchar_t)name[i];
    p.name.assign(wbuf, nchars);
    c.pending->push_back(std::move(p));
}

// Is the attribute block where we expect it? Used to distinguish a record that
// simply came back already fixed up from one that is genuinely corrupt.
bool plausible_record(const uint8_t* rec, uint32_t rec_len) {
    if (std::memcmp(rec, "FILE", 4) != 0) return false;
    uint32_t attrs = rd16(rec + 0x14);
    uint32_t used = rd32(rec + 0x18);
    if (used < 0x30 || used > rec_len) return false;
    if (attrs < 0x30 || attrs + 4 > used) return false;
    uint32_t type = rd32(rec + attrs);
    if (type == ntfs::kAttrEnd) return true;
    return (type & 0xF0) == type && type <= ntfs::kAttrLoggedUtilityStream;
}

// ---- M3: extension records -------------------------------------------------
//
// An extension record (base_file_ref != 0) holds attributes of another
// record's $ATTRIBUTE_LIST: usually later VCN parts of $DATA, sometimes the
// only FILE_NAME or the whole $DATA. Their authoritative parts are parked
// keyed by the base record number; process_base merges them when the base
// arrives, and a post-pass patches bases that were emitted earlier.

void collect_extension(scan_ctx& c, uint8_t* rec, uint64_t base_frn, uint64_t idx) {
    uint32_t used = rd32(rec + 0x18);
    if (used > c.rec_size) used = c.rec_size;
    if (used < 0x30) {
        c.st->note_error(err_at("mft: record too short", idx));
        return;
    }
    uint16_t attrs_off = rd16(rec + 0x14);
    if (attrs_off > used) {
        c.st->note_error(err_at("mft: attribute offset out of range", idx));
        return;
    }
    if (c.ext_map.size() >= kMaxExtRecs &&
        c.ext_map.find(base_frn) == c.ext_map.end()) {
        c.st->note_error(err_at("mft: too many extension records parked", idx));
        return;
    }
    ext_rec& e = c.ext_map[base_frn];

    ntfs::attr_iter ait;
    ntfs::attr_iter_init(&ait, rec, used, attrs_off);
    ntfs::attr_view av;
    while (ntfs::attr_iter_next(&ait, &av)) {
        switch (av.type) {
        case ntfs::kAttrFileName: {
            if (av.non_resident || av.value_len < sizeof(ntfs::file_name)) break;
            const uint8_t* v = rec + av.offset + av.value_off;
            ntfs::file_name fn{};
            std::memcpy(&fn, v, sizeof fn);
            uint32_t avail = (av.value_len - (uint32_t)sizeof(ntfs::file_name)) / 2u;
            uint32_t nlen = fn.name_len;
            if (nlen > avail) {  // never trust the stored length
                c.st->note_error(err_at("mft: FILE_NAME length overruns the attribute", idx));
                nlen = avail;
            }
            if (nlen == 0) break;
            if (nlen > kMaxNameChars) nlen = kMaxNameChars;
            if (e.names.size() > kMaxNames) {   // every link plus the one DOS alias
                c.st->note_error(err_at("mft: too many parked FILE_NAME attributes", idx));
                break;
            }
            name_copy nc;
            nc.parent = fn.parent_ref & ntfs::kFrnMask;
            nc.alloc = fn.alloc_size;
            nc.real = fn.real_size;
            nc.file_flags = fn.file_flags;
            nc.ns = fn.name_space;
            nc.nlen = nlen;
            nc.name.resize(nlen);
            std::memcpy(nc.name.data(), v + 0x42, (size_t)nlen * 2u);
            e.names.push_back(std::move(nc));
            break;
        }
        case ntfs::kAttrData: {
            // Only the lowest_vcn == 0 part carries trustworthy size fields
            // (see stream_part); continuation parts are skipped.
            if (av.lowest_vcn != 0) break;
            uint64_t sz = 0;
            uint64_t al = 0;
            uint64_t al28 = 0;
            uint64_t st = 0;
            data_part_sizes(c, av, idx, sz, al, al28, st);
            stream_part sp;
            sp.have = true;
            sp.size = sz;
            sp.alloc = al;
            sp.alloc28 = al28;
            sp.stored = st;
            sp.flags = av.flags;
            if (av.name_len != 0)
                sp.name.assign((const wchar_t*)(rec + av.offset + av.name_off),
                               av.name_len);
            bool dup = false;
            for (const stream_part& old : e.streams)
                if (old.name == sp.name) { dup = true; break; }
            if (dup) break;
            if (e.streams.size() < kMaxStreams) e.streams.push_back(std::move(sp));
            else c.st->note_error(err_at("mft: too many parked $DATA streams", idx));
            break;
        }
        default:
            break;
        }
    }
    if (ait.malformed) c.st->note_error(err_at("mft: malformed attribute block", idx));
}

// M3: fold the parked extension attributes into the base record's own view.
// FILE_NAMEs dedupe by (parent, name) exactly like same-record POSIX/Win32
// duplicates; authoritative $DATA parts (lowest_vcn == 0) fill in streams the
// base record does not carry - including the case of $DATA living wholly in
// an extension record, where the base record has no sizes at all.
void merge_extension(scan_ctx& c, uint64_t frn, name_hit* hits, uint32_t& nhits,
                     name_hit& dos_hit, bool& have_dos,
                     stream_part& unnamed, stream_part* named, uint32_t& nnamed) {
    auto it = c.ext_map.find(frn);
    if (it == c.ext_map.end()) return;
    const ext_rec& e = it->second;
    for (const name_copy& nc : e.names) {
        name_hit h;
        h.parent = nc.parent;
        h.alloc = nc.alloc;
        h.real = nc.real;
        h.file_flags = nc.file_flags;
        h.name = (const uint8_t*)nc.name.data();  // borrowed; the parked entry outlives this merge
        h.nlen = nc.nlen;
        h.ns = nc.ns;
        if (nc.ns == ntfs::kNsDos) {
            if (!have_dos) { dos_hit = h; have_dos = true; }
            continue;
        }
        if (nc.ns > ntfs::kNsWin32Dos) continue;
        if (name_present(hits, nhits, h.parent, (const uint16_t*)h.name, h.nlen)) continue;
        if (nhits < kMaxNames) hits[nhits++] = h;
        else c.st->note_error(err_at("mft: too many FILE_NAME attributes", frn));
    }
    for (const stream_part& sp : e.streams) {
        if (!sp.have) continue;
        if (sp.name.empty()) {
            if (!unnamed.have) unnamed = sp;  // the base's own part wins
            continue;
        }
        stream_part* slot = nullptr;
        for (uint32_t k = 0; k < nnamed; ++k)
            if (named[k].name == sp.name) { slot = &named[k]; break; }
        if (slot == nullptr && nnamed < kMaxStreams) slot = &named[nnamed++];
        if (slot == nullptr) {
            c.st->note_error(err_at("mft: too many $DATA streams", frn));
            continue;
        }
        if (!slot->have) *slot = sp;  // the base's own part wins
    }
}

stream_metrics base_metrics(const stream_part& unnamed, const stream_part* named,
                            uint32_t nnamed, uint64_t floor_real, uint64_t floor_alloc,
                            bool is_dir) {
    stream_metrics m;
    m.have_data = unnamed.have || nnamed != 0;
    if (!is_dir) {
        // The size of a file is the size of its unnamed stream, which is what
        // Explorer and the walker show. Alternate streams take disk space and
        // have their own figure (ads_bytes). Adding them to the size counted a
        // CompactOS file twice: its unnamed stream already has the full size,
        // with the compressed payload in :WofCompressedData next to it.
        //
        // FILE_NAME's sizes date from when the name was last written, so they
        // only stand in while the unnamed $DATA is unknown.
        m.size = unnamed.have ? unnamed.size : floor_real;
        m.alloc = unnamed.have ? unnamed.alloc : floor_alloc;
        m.slack = m.alloc > m.size ? m.alloc - m.size : 0;
        for (uint32_t k = 0; k < nnamed; ++k) {
            if (named[k].alloc <= UINT64_MAX - m.alloc) m.alloc += named[k].alloc;
            else m.alloc = UINT64_MAX;
        }
    }
    for (uint32_t k = 0; k < nnamed; ++k) {
        if (m.ads_bytes <= UINT64_MAX - named[k].size) m.ads_bytes += named[k].size;
        else m.ads_bytes = UINT64_MAX;
        ++m.ads_streams;
    }
    const auto is_cs = [](uint16_t f) {
        return (f & (ntfs::kAttrFlagCompressed | ntfs::kAttrFlagSparse)) != 0;
    };
    if (unnamed.have && is_cs(unnamed.flags)) {
        m.comp_logical = unnamed.size;
        m.comp_alloc = unnamed.alloc28;
        m.comp_stored = unnamed.stored;
    }
    for (uint32_t k = 0; k < nnamed; ++k) {
        if (!is_cs(named[k].flags)) continue;
        if (m.comp_logical <= UINT64_MAX - named[k].size)
            m.comp_logical += named[k].size;
        else
            m.comp_logical = UINT64_MAX;
        if (m.comp_alloc <= UINT64_MAX - named[k].alloc28)
            m.comp_alloc += named[k].alloc28;
        else
            m.comp_alloc = UINT64_MAX;
        if (m.comp_stored <= UINT64_MAX - named[k].stored)
            m.comp_stored += named[k].stored;
        else
            m.comp_stored = UINT64_MAX;
    }
    return m;
}

// Finish a base record once its names are known: merge parked extension
// attributes, compute sizes under the implausibility guard, build the inode
// breadth and place every name. Returns false when there is still no usable
// FILE_NAME (it may be in an extension record that has not been read yet).
// `rec` is null in the post-pass, when no more records are coming.
bool finalize_base(scan_ctx& c, const uint8_t* rec, uint64_t idx, uint64_t frn,
                   base_core& b, name_hit* hits, uint32_t& nhits,
                   name_hit& dos_hit, bool& have_dos) {
    // M3: fold in the attributes parked in extension records for this base.
    merge_extension(c, frn, hits, nhits, dos_hit, have_dos, b.unnamed, b.named, b.nnamed);

    b.data_attr_flags = b.unnamed.have ? b.unnamed.flags : 0;
    for (uint32_t k = 0; k < b.nnamed; ++k) b.data_attr_flags |= b.named[k].flags;

    if (nhits == 0 && have_dos) {
        // Only the 8.3 alias so far: NTFS moved the long name to an extension
        // record. Wait for it - taking the alias listed 5,550 entries of a
        // real volume as "PROGRA~1", with their true name as a hard link.
        if (rec != nullptr) return false;
        hits[0] = dos_hit;
        nhits = 1;
    }
    if (nhits == 0) return false;
    if (!b.have_mtime && b.have_fn_mtime) b.mtime = b.fn_mtime;
    if (!b.have_ctime && b.have_fn_ctime) b.ctime = b.fn_ctime;

    const name_hit& prim = hits[0];
    const bool is_dir = b.is_dir;
    const stream_metrics m = base_metrics(b.unnamed, b.named, b.nnamed,
                                          prim.real, prim.alloc, is_dir);

    uint64_t size = m.size;
    uint64_t alloc = m.alloc;

    // Records that claim more than NTFS can hold are corrupt or partially mapped -
    // they were reporting exabyte sizes and inflating every rollup above them.
    // Count them as errors so the defect stays visible instead of being summed.
    ent_data ed;
    ed.link_count = nhits;
    ed.hard_links = nhits > 1 ? nhits : b.hard_links;
    if (!weigh(m, ed)) {
        if (rec != nullptr)
            debug_dump_record(c, rec, idx, b.rflags, size, alloc,
                              b.unnamed.size, b.unnamed.alloc, m.have_data,
                              b.data_attr_flags, prim, is_dir);
        c.st->note_error(err_at("mft: implausible record size", idx));
        size = 0;
        alloc = 0;
    }

    if (b.named_overflow != 0)
        c.st->note_error(err_at("mft: too many $DATA streams", idx));

    // NTFS reserves the first 24 records. Beyond that, '$' is just a character:
    // $Recycle.Bin, $Windows.~BT, $WinREAgent and $SysReset are ordinary folders
    // that can hold tens of GB, and calling them metafiles dropped them and
    // re-parented every descendant to the volume root. $Extend's children are
    // still metadata and are filtered by parent.
    const bool meta = (idx < 24) || (prim.parent == 11);
    if (meta && !c.include_meta) {
        // Remember the choice. The contents of $Extend's folders ($RmMetadata,
        // $Deleted) go with them instead of surfacing at the volume root as
        // entries without a parent, and a metafile's late extension record is
        // not reported as one without a base.
        (is_dir ? c.dropped : c.skipped).insert(frn);
        c.st->filtered.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    const uint32_t ff = prim.file_flags | b.std_flags;
    uint16_t nf = NF_NONE;
    if (is_dir) nf |= NF_DIR;
    if (ff & ntfs::kFileHidden) nf |= NF_HIDDEN;
    if (ff & ntfs::kFileSystem) nf |= NF_SYSTEM;
    if (ff & ntfs::kFileReparsePoint) nf |= NF_REPARSE;
    if ((b.data_attr_flags & ntfs::kAttrFlagCompressed) || (ff & ntfs::kFileCompressed))
        nf |= NF_COMPRESSED;
    if ((b.data_attr_flags & ntfs::kAttrFlagSparse) || (ff & ntfs::kFileSparse))
        nf |= NF_SPARSE;
    if (ntfs::attrs_are_cloud_placeholder(ff)) nf |= NF_CLOUD;
    if (meta) nf |= NF_META;

    b.ff = ff;
    b.nf = nf;
    b.prim_real = prim.real;
    b.prim_alloc = prim.alloc;

    place_name(c, prim.parent, frn, (const uint16_t*)prim.name, prim.nlen,
               nf, size, alloc, b.mtime, b.ctime, true, 0, ed);

    // Hardlinks: one inode, several FILE_NAME attributes (one per directory
    // entry). The inode's bytes were counted on the first name; the extra
    // names become zero-sized NF_HARDLINK nodes unless dedupe is off. Only
    // the link count travels to them - the ADS and compression figures live
    // on the primary name alone, so no rollup can see them twice.
    for (uint32_t k = 1; k < nhits; ++k) {
        uint64_t hs = 0;
        uint64_t ha = 0;
        uint16_t hf = nf;
        uint64_t saved = 0;
        ent_data hed;
        hed.link_count = ed.link_count;
        if (c.dedupe) {
            hf |= NF_HARDLINK;
            saved = size;
        } else if (!is_dir) {
            hs = size;     // the inode's size, not the name's stale copy
            ha = alloc;
            hed.slack = ed.slack;
        }
        place_name(c, hits[k].parent, frn, (const uint16_t*)hits[k].name, hits[k].nlen,
                   hf, hs, ha, b.mtime, b.ctime, false, saved, hed);
    }
    return true;
}

// Parse one FILE record into the arena.
//
// Record header offsets (see ntfs.h): 0x00 "FILE", 0x04 usa_offset,
// 0x06 usa_count, 0x14 attrs_offset, 0x16 flags, 0x18 bytes_in_use,
// 0x20 base_file_ref.
void process_base(scan_ctx& c, uint8_t* rec, uint64_t idx, uint64_t frn);

void process_record(scan_ctx& c, uint8_t* rec) {
    const uint64_t idx = c.rec_index++;
    const uint64_t frn = idx & ntfs::kFrnMask;

    if (std::memcmp(rec, "FILE", 4) != 0) {
        uint32_t head = rd32(rec);
        // A zeroed tail is normal when the MFT is preallocated.
        if (head != 0) c.st->note_error(err_at("mft: bad record signature", idx));
        return;
    }
    if (idx == 5) return;  // $Root is node 0, already created by the caller

    uint16_t rflags = rd16(rec + 0x16);
    if ((rflags & ntfs::kRecordInUse) == 0) return;  // deleted record

    // Every record that reaches here came from ReadFile and therefore carries
    // the update sequence array; the fixup is mandatory, not optional -
    // extension records included, they hold tails of split attributes.
    if (!ntfs::apply_fixup(rec, c.rec_size)) {
        c.st->note_error(err_at("mft: update sequence array mismatch", idx));
        return;
    }

    // Since Windows XP a record names its own number. An image that maps the same
    // clusters over and over would otherwise grow 4 MB into millions of files.
    if (c.check_number && rd16(rec + 0x04) >= 0x30 && rd32(rec + 0x2C) != (uint32_t)idx) {
        c.st->note_error(err_at("mft: record carries another record's number", idx));
        ++c.misnumbered;
        return;
    }
    ++c.in_use;

    // The whole reference decides: $MFT's own extension records have base record
    // 0, and only the sequence number above it shows that they are extensions.
    uint64_t base_ref = rd64(rec + 0x20);
    if (base_ref != 0) {
        // M3: an extension record of another inode. Park its attributes;
        // they are merged when the base record is processed (or patched onto
        // it afterwards if the base was already emitted).
        collect_extension(c, rec, base_ref & ntfs::kFrnMask, idx);
        return;
    }

    process_base(c, rec, idx, frn);
    // The parked extension attributes were merged (or the base turned out to
    // be a metafile this scan does not emit) - drop them either way.
    c.ext_map.erase(frn);
}

// The base-record body: attribute walk, extension merge, size accounting and
// placement of every name of the inode.
void process_base(scan_ctx& c, uint8_t* rec, uint64_t idx, uint64_t frn) {
    const uint16_t rflags = rd16(rec + 0x16);

    uint32_t used = rd32(rec + 0x18);
    if (used > c.rec_size) used = c.rec_size;
    if (used < 0x30) {
        c.st->note_error(err_at("mft: record too short", idx));
        return;
    }
    uint16_t attrs_off = rd16(rec + 0x14);
    if (attrs_off > used) {
        c.st->note_error(err_at("mft: attribute offset out of range", idx));
        return;
    }

    name_hit hits[kMaxNames];
    uint32_t nhits = 0;
    name_hit dos_hit{};
    bool have_dos = false;

    base_core b;
    b.idx = idx;
    b.frn = frn;
    b.rflags = rflags;
    b.hard_links = rd16(rec + 0x12);
    b.is_dir = (rflags & ntfs::kRecordDirectory) != 0;

    ntfs::attr_iter ait;
    ntfs::attr_iter_init(&ait, rec, used, attrs_off);
    ntfs::attr_view av;
    while (ntfs::attr_iter_next(&ait, &av)) {
        switch (av.type) {
        case ntfs::kAttrFileName: {
            if (av.non_resident || av.value_len < sizeof(ntfs::file_name)) break;
            const uint8_t* v = rec + av.offset + av.value_off;
            ntfs::file_name fn{};
            std::memcpy(&fn, v, sizeof fn);
            uint32_t avail = (av.value_len - (uint32_t)sizeof(ntfs::file_name)) / 2u;
            uint32_t nlen = fn.name_len;
            if (nlen > avail) {  // never trust the stored length
                c.st->note_error(err_at("mft: FILE_NAME length overruns the attribute", idx));
                nlen = avail;
            }
            if (nlen == 0) break;
            name_hit h;
            h.parent = fn.parent_ref & ntfs::kFrnMask;
            h.alloc = fn.alloc_size;
            h.real = fn.real_size;
            h.file_flags = fn.file_flags;
            h.name = v + offsetof(ntfs::file_name, name_len) + 2;  // 0x42
            h.nlen = nlen;
            h.ns = fn.name_space;
            if (fn.name_space == ntfs::kNsDos) {
                if (!have_dos) { dos_hit = h; have_dos = true; }
                break;
            }
            // M3: namespaces 0 (POSIX), 1 (Win32) and 3 (Win32&DOS) are all
            // real names. POSIX-only records - WSL files and case-sensitive
            // directories - were dropped with all their bytes before.
            if (fn.name_space > ntfs::kNsWin32Dos) break;
            if (!b.have_fn_mtime) {
                b.fn_mtime = ntfs::filetime_to_unix(fn.mtime);
                b.have_fn_mtime = true;
            }
            if (!b.have_fn_ctime) {
                // FILE_NAME carries its own copy of the creation time (0x08).
                // It is the fallback for a record whose $STANDARD_INFORMATION
                // is missing or resident-less.
                b.fn_ctime = ntfs::filetime_to_unix(fn.ctime);
                b.have_fn_ctime = true;
            }
            // The same directory entry can be stored twice: a Win32 name and
            // its POSIX copy. One entry, not a hardlink.
            if (name_present(hits, nhits, h.parent, (const uint16_t*)h.name, h.nlen)) break;
            if (nhits < kMaxNames) hits[nhits++] = h;
            else c.st->note_error(err_at("mft: too many FILE_NAME attributes", idx));
            break;
        }
        case ntfs::kAttrStandardInformation: {
            if (av.non_resident || av.value_len < sizeof(ntfs::std_info_head)) break;
            ntfs::std_info_head si{};
            std::memcpy(&si, rec + av.offset + av.value_off, sizeof si);
            if (!b.have_mtime) {
                b.mtime = ntfs::filetime_to_unix(si.mtime);
                b.have_mtime = true;
            }
            if (!b.have_ctime) {
                // Creation time is the first u64 of the $STANDARD_INFORMATION
                // value (0x00); 0x08 is the modification time. Reading 0x08 for
                // ctime would silently make creation == last write on every
                // file, which is exactly the kind of plausible nonsense a
                // "created within" filter must not be built on.
                b.ctime = ntfs::filetime_to_unix(si.ctime);
                b.have_ctime = true;
            }
            b.std_flags |= si.file_flags;
            break;
        }
        case ntfs::kAttrData: {
            // Only the lowest_vcn == 0 part carries trustworthy size fields
            // (see stream_part); continuation parts are skipped.
            if (av.lowest_vcn != 0) break;
            uint64_t sz = 0;
            uint64_t al = 0;
            uint64_t al28 = 0;
            uint64_t st = 0;
            data_part_sizes(c, av, idx, sz, al, al28, st);
            if (av.name_len == 0) {
                b.unnamed.have = true;
                b.unnamed.size = sz;
                b.unnamed.alloc = al;
                b.unnamed.alloc28 = al28;
                b.unnamed.stored = st;
                b.unnamed.flags = av.flags;
            } else {
                // M2: named streams take space too. WOF/CompactOS files keep
                // their payload in :WofCompressedData; ignoring them made
                // every such file weigh nothing on disk.
                const uint16_t* nm = (const uint16_t*)(rec + av.offset + av.name_off);
                // $BadClus:$Bad claims the size of the whole volume; only its
                // (usually zero) bad clusters exist.
                if (idx == 8 && av.name_len == 4 && std::memcmp(nm, L"$Bad", 8) == 0) break;
                stream_part* slot = nullptr;
                for (uint32_t k = 0; k < b.nnamed; ++k)
                    if (b.named[k].name.size() == av.name_len &&
                        std::memcmp(b.named[k].name.data(), nm,
                                    (size_t)av.name_len * 2u) == 0) { slot = &b.named[k]; break; }
                if (slot == nullptr && b.nnamed < kMaxStreams) slot = &b.named[b.nnamed++];
                if (slot == nullptr) { ++b.named_overflow; break; }
                if (!slot->have)
                    slot->name.assign((const wchar_t*)nm, av.name_len);
                slot->have = true;
                slot->size = sz;
                slot->alloc = al;
                slot->alloc28 = al28;
                slot->stored = st;
                slot->flags = av.flags;
            }
            break;
        }
        default:
            break;
        }
    }
    if (ait.malformed) c.st->note_error(err_at("mft: malformed attribute block", idx));

    if (!finalize_base(c, rec, idx, frn, b, hits, nhits, dos_hit, have_dos)) {
        // The FILE_NAME may live in an extension record that is still ahead
        // in the MFT stream; keep the parsed state, and the 8.3 alias if that
        // is all there is, and complete it in the post-pass.
        if (have_dos) {
            b.have_dos = true;
            b.dos.parent = dos_hit.parent;
            b.dos.alloc = dos_hit.alloc;
            b.dos.real = dos_hit.real;
            b.dos.file_flags = dos_hit.file_flags;
            b.dos.ns = dos_hit.ns;
            b.dos.nlen = dos_hit.nlen;
            b.dos.name.resize(dos_hit.nlen);
            std::memcpy(b.dos.name.data(), dos_hit.name, (size_t)dos_hit.nlen * 2u);
        }
        c.deferred_names.emplace(frn, std::move(b));
        return;
    }
    // A file whose $DATA lives wholly in an extension record that arrives
    // later was emitted with stale FILE_NAME sizes (or none). Keep its parsed
    // state so the late extension can replace them with the real $DATA sizes.
    if (!b.is_dir && !b.unnamed.have) {
        c.deferred_data.emplace(frn, std::move(b));
    }
}

// Gives an entry without a usable parent a place directly under the root.
void place_at_root(scan_ctx& c, const pending_ent& p) {
    const uint32_t id = emit_node(c, 0, (const uint16_t*)p.name.data(), (uint32_t)p.name.size(),
                                  p.flags, p.size, p.alloc, p.mtime, p.ctime, p.ed);
    const bool dir = (p.flags & NF_DIR) != 0;
    // An orphaned inode still owns its FRN: a late extension record or a later
    // name must find this node instead of inventing a second one.
    if (p.primary) c.frn_map->emplace(p.frn, id);
    else if (!dir) c.aliases.push_back({p.frn, id});
    // The node exists in the tree, so the statistics must count it too -
    // otherwise the tree rollups and the scan totals disagree.
    c.st->entries.fetch_add(1, std::memory_order_relaxed);
    if (dir) {
        (p.primary ? c.st->dirs : c.st->links).fetch_add(1, std::memory_order_relaxed);
    } else if ((p.flags & NF_HARDLINK) == 0) {
        c.st->files.fetch_add(1, std::memory_order_relaxed);
        c.st->bytes.fetch_add(p.size, std::memory_order_relaxed);
    } else {
        c.st->links.fetch_add(1, std::memory_order_relaxed);
        c.st->link_saved.fetch_add(p.saved, std::memory_order_relaxed);
    }
}

// Places the entries whose parent came later in the stream. Placing a directory
// releases what was waiting for it, so every entry is looked at once however
// deep or badly ordered the tree is; repeated rounds took a minute on an image
// whose directories each point at the next record. What remains has no parent
// at all. Only the top of such a branch goes to the root (and is counted), and
// everything below keeps its place in it. Returns that count.
uint64_t resolve_pending(scan_ctx& c) {
    std::vector<pending_ent> items;
    items.swap(*c.pending);
    const uint32_t n = (uint32_t)items.size();
    std::vector<uint32_t> by_parent(n);
    std::unordered_map<uint64_t, uint32_t> waiting_dir;   // FRN -> its own entry
    for (uint32_t i = 0; i < n; ++i) {
        by_parent[i] = i;
        if (items[i].primary && (items[i].flags & NF_DIR)) waiting_dir.emplace(items[i].frn, i);
    }
    std::sort(by_parent.begin(), by_parent.end(), [&](uint32_t a, uint32_t b) {
        return items[a].parent_frn != items[b].parent_frn ? items[a].parent_frn < items[b].parent_frn
                                                          : a < b;
    });
    std::vector<char> done(n, 0);
    std::vector<uint32_t> work;
    auto release_children = [&](uint64_t frn) {
        auto at = std::lower_bound(by_parent.begin(), by_parent.end(), frn,
                                   [&](uint32_t i, uint64_t f) { return items[i].parent_frn < f; });
        for (; at != by_parent.end() && items[*at].parent_frn == frn; ++at)
            if (!done[*at]) work.push_back(*at);
    };
    uint64_t steps = 0;
    auto cancelled = [&] {
        if ((++steps & 0xFFFF) == 0 && c.cancel && c.cancel->load(std::memory_order_relaxed))
            c.cancelled = true;
        return c.cancelled;
    };
    auto settle = [&](uint32_t first) {
        work.push_back(first);
        while (!work.empty() && !cancelled()) {
            const uint32_t i = work.back();
            work.pop_back();
            if (done[i]) continue;
            const pending_ent& p = items[i];
            if (!place_resolved(c, p.parent_frn, p.frn, (const uint16_t*)p.name.data(),
                                (uint32_t)p.name.size(), p.flags, p.size, p.alloc, p.mtime,
                                p.ctime, p.primary, p.saved, p.ed))
                continue;
            done[i] = 1;
            if (p.primary && (p.flags & NF_DIR)) release_children(p.frn);
        }
        work.clear();
    };
    for (uint32_t i = 0; i < n && !cancelled(); ++i)
        if (!done[i]) settle(i);

    uint64_t orphans = 0;
    auto to_root = [&](uint32_t i) {
        place_at_root(c, items[i]);
        done[i] = 1;
        ++orphans;
        if (items[i].primary && (items[i].flags & NF_DIR)) {
            const size_t before = work.size();
            release_children(items[i].frn);
            std::vector<uint32_t> children(work.begin() + (ptrdiff_t)before, work.end());
            work.clear();
            for (uint32_t k : children)
                if (!done[k]) settle(k);
        }
    };
    auto parent_entry = [&](uint32_t i) {   // the waiting directory i belongs to, if any
        auto w = waiting_dir.find(items[i].parent_frn);
        return w != waiting_dir.end() && !done[w->second] ? w->second : Node::kNoNode;
    };
    for (uint32_t i = 0; i < n && !cancelled(); ++i)
        if (!done[i] && parent_entry(i) == Node::kNoNode) to_root(i);
    // Only directories that contain each other are left, and what is below them.
    // Walk up until a directory repeats: that one is inside the loop.
    std::vector<uint32_t> seen(n, 0);
    for (uint32_t i = 0; i < n && !cancelled(); ++i) {
        if (done[i]) continue;
        uint32_t at = i;
        while (seen[at] != i + 1) {
            seen[at] = i + 1;
            const uint32_t up = parent_entry(at);
            if (up == Node::kNoNode) break;
            at = up;
        }
        to_root(at);
        if (!done[i]) settle(i);
    }
    return orphans;
}

// Emit the parked names of an inode that has been read already. `base` is a copy
// on purpose: place_name() appends to tree->nodes, which can move the whole
// array, and a reference into it crashed the scan of any volume with more names
// than MFT records.
void emit_late_names(scan_ctx& c, uint64_t base_frn, const Node base,
                     const std::vector<name_copy>& names, uint32_t link_count) {
    // Same rules as finalize_base: weightless when deduping, else full weight.
    const bool weightless = c.dedupe || base.is_dir();
    const uint16_t flags = base.is_dir() ? (uint16_t)NF_HARDLINK
                                         : (uint16_t)(base.flags | (c.dedupe ? NF_HARDLINK : 0));
    ent_data ed;
    ed.link_count = link_count;
    if (!weightless) ed.slack = base.slack;
    for (const name_copy& nc : names) {
        if (nc.ns == ntfs::kNsDos || nc.ns > ntfs::kNsWin32Dos) continue;
        // Every name of an inode shares its times, so the late alias carries
        // the base node's rather than 0.
        place_name(c, nc.parent, base_frn, nc.name.data(), nc.nlen, flags,
                   weightless ? 0 : base.size, weightless ? 0 : base.alloc,
                   base.mtime, base.ctime, false, base.is_dir() ? 0 : base.size, ed);
    }
}

// Base records that were still waiting for their name when the stream ended.
// Every extension record is parked by now, so each is completed from those, or
// from its 8.3 alias, and placed. This has to run before resolve_pending():
// a directory among them may be the parent others are waiting for.
void place_deferred_names(scan_ctx& c) {
    for (auto& kv : c.deferred_names) {
        base_core& b = kv.second;
        name_hit hits[kMaxNames];
        uint32_t nhits = 0;
        name_hit dos_hit{};
        bool have_dos = b.have_dos;
        if (have_dos) {
            dos_hit.parent = b.dos.parent;
            dos_hit.alloc = b.dos.alloc;
            dos_hit.real = b.dos.real;
            dos_hit.file_flags = b.dos.file_flags;
            dos_hit.name = (const uint8_t*)b.dos.name.data();
            dos_hit.nlen = b.dos.nlen;
            dos_hit.ns = b.dos.ns;
        }
        // NTFS keeps records 12-15 in use without a name, on every volume;
        // only an ordinary record without one is a defect.
        if (!finalize_base(c, nullptr, b.idx, kv.first, b, hits, nhits, dos_hit, have_dos) &&
            b.idx >= 24)
            c.st->note_error(err_at("mft: record has no usable FILE_NAME", b.idx));
        c.ext_map.erase(kv.first);
    }
    c.deferred_names.clear();
}

// M3: extension records that arrived after their base record. The base's node
// already exists, so patch the authoritative $DATA sizes in place and emit the
// parked names as further links. A base that was emitted with only stale
// FILE_NAME sizes, because its $DATA lives here, has the node's
// size/alloc/breadth recomputed from the streams. A file whose first name was
// excluded has no node, but the same holds for what was kept of it (c.lost).
// Returns the number of parked extension entries that had no base record.
uint64_t merge_late_extensions(scan_ctx& c) {
    place_deferred_names(c);
    uint64_t orphans = 0;
    for (auto& kv : c.ext_map) {
        const uint64_t base_frn = kv.first;
        Node* np = nullptr;       // valid until emit_late_names() below
        bool in_tree = false;
        if (const uint32_t b = c.frn_map->get(base_frn); b != Node::kNoNode) {
            np = &c.tree->nodes[b];
            in_tree = true;
        } else if (auto lit = c.lost.find(base_frn); lit != c.lost.end()) {
            np = &lit->second;
        } else {
            // A base that was left out on purpose is not a missing one.
            if (c.skipped.count(base_frn) == 0 && c.dropped.count(base_frn) == 0 &&
                c.too_deep.count(base_frn) == 0)
                ++orphans;
            continue;
        }
        Node& n = *np;
        const uint64_t old_size = n.size;
        auto ddit = c.deferred_data.find(base_frn);
        if (ddit != c.deferred_data.end()) {
            // The base was emitted before its $DATA arrived. Recompute its
            // node from the base streams plus the extension's streams.
            base_core b = std::move(ddit->second);
            c.deferred_data.erase(ddit);
            name_hit dummy_hits[kMaxNames];
            uint32_t dnh = 0;
            name_hit ddos{};
            bool dhd = false;
            merge_extension(c, base_frn, dummy_hits, dnh, ddos, dhd,
                            b.unnamed, b.named, b.nnamed);
            b.data_attr_flags = b.unnamed.have ? b.unnamed.flags : 0;
            for (uint32_t k = 0; k < b.nnamed; ++k) b.data_attr_flags |= b.named[k].flags;
            const stream_metrics m = base_metrics(b.unnamed, b.named, b.nnamed,
                                                  b.prim_real, b.prim_alloc, n.is_dir());
            ent_data ed;
            ed.link_count = n.link_count;
            const bool sane = weigh(m, ed);
            if (!sane) c.st->note_error(err_at("mft: implausible record size", b.idx));
            set_weight(n, sane ? m.size : 0, sane ? m.alloc : 0, ed);
            if (b.data_attr_flags & ntfs::kAttrFlagCompressed) n.flags |= NF_COMPRESSED;
            if (b.data_attr_flags & ntfs::kAttrFlagSparse) n.flags |= NF_SPARSE;
        } else {
            for (const stream_part& sp : kv.second.streams) {
                if (!sp.have) continue;
                // A late extension is untrusted input too: never let a size
                // the plausibility guard would reject enter the node here.
                if (!ntfs::plausible_record_size(sp.size, sp.alloc)) {
                    c.st->note_error(err_at(
                        "mft: implausible extension $DATA size", base_frn));
                    continue;
                }
                if (sp.name.empty()) {
                    if (!n.is_dir() && sp.size > n.size) {
                        n.size = sp.size;
                        n.slack = sp.alloc > sp.size ? sp.alloc - sp.size : 0;
                    }
                    if (sp.alloc > n.alloc) n.alloc = sp.alloc;
                } else if (!n.is_dir()) {
                    // Named stream delivered late: same rule as base_metrics(),
                    // it takes space but is not part of the file's size.
                    const bool cs = (sp.flags & (ntfs::kAttrFlagCompressed |
                                                 ntfs::kAttrFlagSparse)) != 0;
                    if (n.alloc <= UINT64_MAX - sp.alloc) n.alloc += sp.alloc;
                    if (n.ads_bytes <= UINT64_MAX - sp.size) n.ads_bytes += sp.size;
                    n.ads_streams =
                        (uint16_t)std::min<uint32_t>((uint32_t)n.ads_streams + 1, 0xFFFFu);
                    if (cs) {
                        if (n.comp_logical <= UINT64_MAX - sp.size)
                            n.comp_logical += sp.size;
                        if (n.comp_alloc <= UINT64_MAX - sp.alloc28)
                            n.comp_alloc += sp.alloc28;
                        if (n.comp_stored <= UINT64_MAX - sp.stored)
                            n.comp_stored += sp.stored;
                        if (sp.flags & ntfs::kAttrFlagCompressed) n.flags |= NF_COMPRESSED;
                        if (sp.flags & ntfs::kAttrFlagSparse) n.flags |= NF_SPARSE;
                    }
                }
            }
        }
        // Keep the statistics in step with the patched node.
        if (in_tree && !n.is_dir()) {
            if (n.size > old_size)
                c.st->bytes.fetch_add(n.size - old_size, std::memory_order_relaxed);
            else
                c.st->bytes.fetch_sub(old_size - n.size, std::memory_order_relaxed);
        }
        // The parked names are FILE_NAME entries of this inode, so the link
        // count on the base (and on every name emitted below) grows by them.
        uint32_t parked = 0;
        for (const name_copy& nc : kv.second.names)
            if (nc.ns != ntfs::kNsDos && nc.ns <= ntfs::kNsWin32Dos) ++parked;
        const uint32_t links = (uint32_t)n.link_count + parked;
        n.link_count = (uint16_t)std::min<uint32_t>(links, 0xFFFFu);
        emit_late_names(c, base_frn, n, kv.second.names, links);
    }
    c.deferred_data.clear();
    c.ext_map.clear();
    return orphans;
}

// Runs last, when every name is placed and every size is final. Ties each extra
// name to the node that carries its file's bytes, so that a later filter can
// hand the bytes over. Three things could not be known earlier: a file whose
// first name was excluded gets its weight on another name, names that were
// placed before a late $DATA arrived get the final size, and link_saved is the
// sum of what really is not counted twice.
void settle_links(scan_ctx& c) {
    const auto before = [](const alias_ref& a, const alias_ref& b) {
        return a.frn != b.frn ? a.frn < b.frn : a.node < b.node;
    };
    // Names are recorded in record order, so usually only late extension records
    // leave anything to sort. The order is total, so both ways give the same list.
    if (!std::is_sorted(c.aliases.begin(), c.aliases.end(), before))
        std::sort(c.aliases.begin(), c.aliases.end(), before);
    if (c.dedupe) c.tree->links.reserve(c.tree->links.size() + c.aliases.size());
    uint64_t saved = 0;
    std::vector<uint32_t> ids;
    for (size_t i = 0; i < c.aliases.size();) {
        const uint64_t frn = c.aliases[i].frn;
        ids.clear();
        for (; i < c.aliases.size() && c.aliases[i].frn == frn; ++i) ids.push_back(c.aliases[i].node);
        uint32_t owner = Node::kNoNode;
        // Read in place: no nodes are added here, so the pointer stays valid.
        const Node* srcp = nullptr;
        if (const uint32_t o = c.frn_map->get(frn); o != Node::kNoNode) {
            owner = o;
            srcp = &c.tree->nodes[owner];
        } else if (auto lit = c.lost.find(frn); lit != c.lost.end()) {
            srcp = &lit->second;
            const Node& src = *srcp;
            if (c.dedupe) {
                owner = hardlink_owner(*c.tree, ids);
                Node& o = c.tree->nodes[owner];
                o.flags = src.flags;
                copy_weight(o, src);
                o.link_count = src.link_count;
                c.st->files.fetch_add(1, std::memory_order_relaxed);
                c.st->links.fetch_sub(1, std::memory_order_relaxed);
                c.st->bytes.fetch_add(src.size, std::memory_order_relaxed);
            }
        } else {
            continue;
        }
        const Node& src = *srcp;
        if (src.is_dir()) continue;
        for (uint32_t id : ids) {
            if (id == owner) continue;
            Node& a = c.tree->nodes[id];
            a.link_count = src.link_count;
            if (c.dedupe) {
                c.tree->links.push_back({id, owner});
                saved += src.size;
            } else {
                c.st->bytes.fetch_add(src.size - a.size, std::memory_order_relaxed);   // modular
                a.size = src.size;
                a.alloc = src.alloc;
                a.slack = src.slack;
            }
        }
    }
    if (c.dedupe) c.st->link_saved.store(saved, std::memory_order_relaxed);
    c.aliases.clear();
    c.lost.clear();
}

// Everything that had to wait for the end of the stream, in the one order that
// works: names that were missing, then children whose parent came later, then
// what late extension records add to inodes that are in the tree by now. That
// last step can queue names behind a parent again, hence the second round.
void finish_stream(scan_ctx& c) {
    const auto unresolved = [&c](uint64_t n) {
        if (n != 0)
            c.st->note_error(fmt("mft: %llu entries had unresolved parents, attached to the root",
                                 (unsigned long long)n));
    };
    const auto mark = [](const char* what, uint64_t n) {
        if (!timing_on()) return;
        char note[96];
        snprintf(note, sizeof note, "mft: %s (%llu)", what, (unsigned long long)n);
        timing_mark(note);
    };
    const uint64_t deferred = c.deferred_names.size();
    place_deferred_names(c);
    mark("late names placed", deferred);
    const uint64_t waiting = c.pending->size();
    unresolved(resolve_pending(c));
    mark("entries placed that came before their folder", waiting);
    if (c.cancelled) return;
    const uint64_t late = c.ext_map.size();
    const uint64_t ext_orphans = merge_late_extensions(c);
    mark("late extension records merged", late);
    if (ext_orphans != 0)
        c.st->note_error(fmt("mft: %llu extension records had no base record",
                             (unsigned long long)ext_orphans));
    if (!c.pending->empty()) unresolved(resolve_pending(c));
    const uint64_t names = c.aliases.size();
    if (!c.cancelled) settle_links(c);
    mark("extra hard-link names settled", names);
}

} // namespace
} // namespace volundex

// ===========================================================================
// ntfs:: helpers (declared at global scope in ntfs.h)
// ===========================================================================
namespace ntfs {

int64_t filetime_to_unix(uint64_t ft) {
    // 1601-01-01 -> 1970-01-01 in 100 ns ticks.
    constexpr int64_t kEpoch = 116444736000000000LL;
    if (ft == 0 || ft > (uint64_t)INT64_MAX) return 0;   // unset or corrupt
    const int64_t v = (int64_t)ft;
    if (v >= kEpoch) return (v - kEpoch) / 10000000LL;
    return -((kEpoch - v) / 10000000LL);
}

bool apply_fixup(uint8_t* rec, uint32_t rec_len) {
    if (rec_len < 0x30) return false;
    uint16_t usa_off = rd16(rec + 0x04);
    uint16_t usa_cnt = rd16(rec + 0x06);
    if (usa_off < 0x2A || (usa_off & 1u) != 0) return false;
    if ((uint32_t)usa_off + (uint32_t)usa_cnt * 2u > rec_len) return false;
    if (usa_cnt < 2) return false;

    // M5: the record itself says how it is divided - stride = rec_len divided
    // by the number of protected strides (usa_count - 1). Taking the stride
    // from bytes_per_sector instead fixes only the last tail on 4K-native
    // volumes, where the sector is 4096 bytes but every MFT record keeps its
    // 512-byte fixup strides.
    const uint32_t strides = usa_cnt - 1u;
    if (rec_len / strides < 0x30) return false;  // absurd stride, refuse

    const uint16_t usn = rd16(rec + usa_off);
    // Verify every stride tail before touching anything, so a record rejected
    // here is left exactly as it was found.
    for (uint32_t i = 1; i <= strides; ++i) {
        const uint32_t pos = i * (rec_len / strides) - 2u;
        if (pos + 2u > rec_len) return false;
        if (rd16(rec + pos) != usn) return false;
    }
    for (uint32_t i = 1; i <= strides; ++i) {
        const uint32_t pos = i * (rec_len / strides) - 2u;
        wr16(rec + pos, rd16(rec + usa_off + i * 2u));
    }
    return true;
}

void runlist_init(runlist_iter* it, const uint8_t* data, uint32_t len) {
    it->data = data;
    it->len = len;
    it->pos = 0;
    it->lcn = 0;
    it->total_clusters = 0;
    it->error = kRunOk;
    it->done = false;
}

bool runlist_next(runlist_iter* it, run* out) {
    if (it->error != kRunOk || it->done) return false;
    if (it->pos >= it->len) {
        it->error = kRunTruncated;  // no 0x00 terminator before the attribute end
        return false;
    }
    const uint8_t hdr = it->data[it->pos++];
    if (hdr == 0) {
        it->done = true;
        return false;
    }
    const uint32_t len_bytes = hdr & 0x0Fu;
    const uint32_t off_bytes = (hdr >> 4) & 0x0Fu;
    if (len_bytes == 0 || len_bytes > 8 || off_bytes > 8) {
        it->error = kRunBadHeader;
        return false;
    }
    if ((uint32_t)it->pos + len_bytes + off_bytes > it->len) {
        it->error = kRunTruncated;
        return false;
    }

    uint64_t clusters = 0;
    for (uint32_t k = 0; k < len_bytes; ++k)
        clusters |= (uint64_t)it->data[it->pos + k] << (8u * k);
    it->pos += len_bytes;
    if (clusters == 0) {
        it->error = kRunZeroLength;
        return false;
    }
    if (clusters > UINT64_MAX - it->total_clusters) {
        it->error = kRunOverflow;
        return false;
    }

    if (off_bytes == 0) {
        // Sparse run: no LCN field, the logical clusters are a hole.
        it->total_clusters += clusters;
        out->lcn = -1;
        out->clusters = clusters;
        out->sparse = true;
        return true;
    }

    uint64_t raw = 0;
    for (uint32_t k = 0; k < off_bytes; ++k)
        raw |= (uint64_t)it->data[it->pos + k] << (8u * k);
    it->pos += off_bytes;
    if (off_bytes < 8 && (raw & ((uint64_t)1 << (8u * off_bytes - 1u))) != 0) {
        raw |= ~(((uint64_t)1 << (8u * off_bytes)) - 1u);  // sign-extend the delta
    }
    const int64_t delta = (int64_t)raw;
    // Signed add with an explicit guard: INT64_MIN - delta would itself
    // overflow for delta == INT64_MIN, so do the arithmetic unsigned.
    if (delta >= 0) {
        if ((uint64_t)it->lcn > (uint64_t)INT64_MAX - (uint64_t)delta) {
            it->error = kRunOverflow;
            return false;
        }
        it->lcn = (int64_t)((uint64_t)it->lcn + (uint64_t)delta);
    } else {
        const uint64_t back = (uint64_t)(-(delta + 1)) + 1u;  // |delta|
        if ((uint64_t)it->lcn < back) {
            it->error = kRunNegativeLcn;
            return false;
        }
        it->lcn = (int64_t)((uint64_t)it->lcn - back);
    }
    it->total_clusters += clusters;
    out->lcn = it->lcn;
    out->clusters = clusters;
    out->sparse = false;
    return true;
}

void attr_iter_init(attr_iter* it, const uint8_t* rec, uint32_t used, uint16_t attrs_off) {
    it->rec = rec;
    it->used = used;
    it->pos = attrs_off;
    it->malformed = false;
}

// Walk one attribute. Everything is bounded by the record's bytes_in_use and
// by the attribute's own length field.
bool attr_iter_next(attr_iter* it, attr_view* out) {
    if (it->malformed || it->rec == nullptr) return false;
    const uint8_t* rec = it->rec;
    const uint32_t used = it->used;
    uint32_t off = it->pos;

    if (off + 4u > used) {
        if (off != used) it->malformed = true;
        return false;
    }
    const uint32_t type = rd32(rec + off);
    if (type == ntfs::kAttrEnd) {   // 0xFFFFFFFF terminator
        it->pos = used;
        return false;
    }
    if (off + sizeof(attr_header) > used) {
        it->malformed = true;
        return false;
    }
    const uint32_t len = rd32(rec + off + 0x04);
    // NTFS keeps attributes, names and values on even offsets; names are read as
    // 16-bit characters, so an odd offset is damage.
    if (len < sizeof(attr_header) || (len & 7u) != 0 || len > used - off || (off & 1u) != 0) {
        it->malformed = true;
        return false;
    }

    const uint8_t* a = rec + off;
    *out = attr_view{};
    out->type = type;
    out->length = len;
    out->offset = off;
    out->non_resident = a[0x08];
    out->name_len = a[0x09];
    out->name_off = rd16(a + 0x0A);
    out->flags = rd16(a + 0x0C);

    if (out->name_len != 0) {
        const uint32_t need = (uint32_t)out->name_off + (uint32_t)out->name_len * 2u;
        if (need > len || (out->name_off & 1u) != 0) {
            it->malformed = true;
            return false;
        }
    }

    if (out->non_resident == 0) {
        if (len < ntfs::kResidentAttrMin) {
            it->malformed = true;
            return false;
        }
        const uint32_t vlen = rd32(a + 0x10);
        const uint16_t voff = rd16(a + 0x14);
        // 64-bit math: value_len is a u32 read from an untrusted record, so
        // (uint32_t)voff + vlen can wrap and pass a 32-bit comparison.
        if (vlen > len || voff > len - vlen || (vlen != 0 && (voff & 1u) != 0)) {
            it->malformed = true;
            return false;
        }
        out->value_len = vlen;
        out->value_off = voff;
    } else {
        // Non-resident attributes are at least 0x40 bytes from the attribute
        // start: 0x10 header, 0x30 of tail (up to initialized_size), with the
        // runlist offset at 0x20. A compressed or sparse attribute adds an
        // 8-byte compressed_size field at 0x40.
        //
        // The optional attribute NAME is stored AFTER these fixed fields (at
        // name_offset, 0x40 or later), not between the header and the tail.
        // Reading the tail after the name - what ntfs::attr_nonresident_tail_off
        // does - land on the runlist and turns named $DATA streams (:Zone.
        // Identifier, :WofCompressedData, :docprops) into random 64-bit sizes
        // and aborted attribute walks. The offsets below are therefore fixed.
        const uint32_t tail = 0x10u;
        if (len < tail + 0x30u) {
            it->malformed = true;
            return false;
        }
        const uint16_t rl = rd16(a + tail + 0x10);
        if (rl < tail + 0x30u || rl > len) {
            it->malformed = true;
            return false;
        }
        out->lowest_vcn = rd64(a + tail);
        out->highest_vcn = rd64(a + tail + 0x08);
        out->runlist_off = rl;
        out->alloc_size = rd64(a + tail + 0x18);
        out->data_size = rd64(a + tail + 0x20);
        out->init_size = rd64(a + tail + 0x28);
        const bool has_cs = (out->flags & (kAttrFlagCompressed | kAttrFlagSparse)) != 0 &&
                            len >= tail + 0x38u;
        out->compressed_size = has_cs ? rd64(a + tail + 0x30) : 0;
        out->runlist_len = len - rl;
    }

    it->pos = off + len;
    return true;
}

} // namespace ntfs

// ===========================================================================
// scan_mft
// ===========================================================================
namespace volundex {

// NTFS geometry of a disk image, parsed from the boot sector through the
// byte-range reader (vhd.cpp). Fills the same volume_data the
// FSCTL_GET_NTFS_VOLUME_DATA IOCTL hands back for a live volume, so everything
// below the seam is shared. Only the fields the scanner consumes are trusted:
// bytes_per_sector (0x0B), sectors_per_cluster (0x0D), $MFT start cluster
// (0x30) and the MFT record size (0x40). mft_valid_data_length is
// filled in later from record 0's own $DATA - the same number the kernel
// reports for a live volume.
bool image_boot_geometry(vhd::VolumeReader& img, ntfs::volume_data& vd, std::string& err) {
    uint8_t boot[512] = {};
    if (img.size() < sizeof boot) {
        err = "vhd: the partition inside the image is smaller than one boot sector";
        return false;
    }
    std::string rerr;
    if (!img.read(0, sizeof boot, boot, rerr)) {
        err = "vhd: cannot read the NTFS boot sector - " + rerr;
        return false;
    }
    if (std::memcmp(boot + 3, "NTFS", 4) != 0) {
        err = "vhd: the target inside the image does not carry an NTFS boot sector "
              "(no NTFS magic at offset 3)";
        return false;
    }
    if (rd16(boot + 510) != 0xAA55) {   // bytes 510/511 are 55 AA (little-endian read)
        err = "vhd: the NTFS boot sector lacks the 0x55AA signature";
        return false;
    }
    const uint32_t bps = rd16(boot + 0x0B);
    if (bps < 512 || bps > 65536 || (bps & (bps - 1)) != 0) {
        err = fmt("vhd: boot sector has an implausible sector size (%lu bytes)",
                  (unsigned long)bps);
        return false;
    }
    const uint32_t spc = boot[0x0D];
    if (spc == 0 || spc > 128 || (spc & (spc - 1)) != 0) {
        err = fmt("vhd: boot sector has an implausible sectors-per-cluster (%u)",
                  (unsigned)spc);
        return false;
    }
    const int8_t rec_c = (int8_t)boot[0x40];
    if (rec_c < -16) {
        err = fmt("vhd: boot sector has an implausible MFT record size (2^%d bytes)", -(int)rec_c);
        return false;
    }
    uint32_t rec_size = rec_c > 0
        ? (uint32_t)rec_c * (uint32_t)bps * (uint32_t)spc
        : 1u << (uint32_t)(-rec_c);
    if (rec_size < 512 || rec_size > 65536 || (rec_size & (rec_size - 1)) != 0) {
        err = fmt("vhd: boot sector has an implausible MFT record size (%lu bytes)",
                  (unsigned long)rec_size);
        return false;
    }
    vd.bytes_per_sector = bps;
    vd.bytes_per_cluster = bps * spc;
    vd.bytes_per_record = rec_size;
    vd.clusters_per_record = rec_size / (bps * spc);
    vd.number_sectors = rd64(boot + 0x28);
    vd.mft_start_lcn = (int64_t)rd64(boot + 0x30);
    if (vd.mft_start_lcn < 0 ||
        (uint64_t)vd.mft_start_lcn * (uint64_t)vd.bytes_per_cluster >= img.size()) {
        err = fmt("vhd: the boot sector points $MFT at cluster %lld, outside the "
                  "partition (%llu bytes)",
                  (long long)vd.mft_start_lcn, (unsigned long long)img.size());
        return false;
    }
    return true;
}

bool scan_mft(const ScanOptions& opt, Tree& tree, ScanStats& st, std::string& err,
              std::atomic<bool>* cancel) {
    // M7: refuse what the MFT engine cannot express before touching the
    // volume. A pattern with a path separator cannot be matched here; failing
    // lets the dispatcher fall back to the walker instead of silently
    // scanning everything.
    mft_filter filter;
    if (!mft_filter_build(opt, filter, err)) {
        st.note_error(err);
        return false;
    }
    try {
        // ------------------------------------------------------------- seam
        // The scan body below reads every byte through one source. For a
        // live volume that source is the \\.\X: handle it has always been;
        // for --engine vhd it is the VHD/VHDX byte-range reader from vhd.cpp
        // (volundex::vhd::VolumeReader), scoped to the NTFS partition found
        // inside the image. Everything past this point - boot sector, $MFT
        // record 0, record sweep - is identical for both.
        std::unique_ptr<vhd::VolumeReader> image;
        if (opt.engine == "vhd") {
            vhd::Info info;
            image = vhd::open(opt.path, info, err);
            if (!image) {
                err = "vhd: " + err;
                return false;
            }
        }

        ntfs::volume_data vd{};
        win_handle vol;
        std::wstring device_path;      // the extra readers open it again
        DWORD ret = 0;
        if (image) {
            if (!image_boot_geometry(*image, vd, err)) return false;
        } else {
            std::wstring device;
            if (!volume_device_path(opt.path, device)) {
                err = "mft: unsupported path \"" + wide_to_utf8(opt.path) +
                      "\" (expected C:, C:\\ or \\\\.\\C:)";
                return false;
            }
            device_path = device;

            vol.reset(CreateFileW(device.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!vol.valid()) {
                const DWORD e = GetLastError();
                if (e == ERROR_ACCESS_DENIED) {
                    err = "MFT engine requires administrator privileges (open the volume handle)";
                } else {
                    err = "mft: cannot open " + wide_to_utf8(device) + " - " + win32_msg(e);
                }
                return false;
            }

            // --------------------------------------------------- volume geometry
            alignas(8) unsigned char vbuf[256] = {};
            if (!DeviceIoControl(vol.get(), kFctlGetNtfsVolumeData, nullptr, 0,
                                 vbuf, (DWORD)sizeof(ntfs::volume_data), &ret, nullptr)) {
                const DWORD e = GetLastError();
                err = "mft: FSCTL_GET_NTFS_VOLUME_DATA failed (" + win32_msg(e) +
                      ") - is this an NTFS volume?";
                return false;
            }
            if (ret < sizeof(ntfs::volume_data)) {
                err = fmt("mft: volume geometry too short (%lu bytes)", (unsigned long)ret);
                return false;
            }
            std::memcpy(&vd, vbuf, sizeof vd);
        }

        uint32_t rec_size = vd.bytes_per_record;
        // A FILE record segment is a power of two, 512 .. 65536; NTFS uses
        // 1024 by default. Fall back rather than fail if the field is junk.
        if (rec_size < 512 || rec_size > 65536 || (rec_size & (rec_size - 1)) != 0)
            rec_size = 1024;
        uint32_t sector = vd.bytes_per_sector;
        if (sector < 256 || sector > 65536 || (sector & (sector - 1)) != 0)
            sector = 512;
        const uint32_t bpc = vd.bytes_per_cluster;
        if (bpc < sector || bpc > (16u << 20)) {
            err = fmt("mft: implausible cluster size (%lu bytes)", (unsigned long)bpc);
            return false;
        }
        // On an image the FSCTL never ran: mft_valid_data_length is taken from
        // record 0's own $DATA further below, so the empty-$MFT refusal is for
        // live volumes only here.
        if (!image && (vd.mft_valid_data_length <= 0 || vd.mft_start_lcn < 0)) {
            err = "mft: volume reports an empty or invalid $MFT";
            return false;
        }

        // --------------------------------------------------- $MFT's own extents
        // FSCTL_GET_NTFS_FILE_RECORD returns record N of the MFT itself. Its
        // unnamed non-resident $DATA attribute holds the runlist that maps the
        // whole table.
        // Extra kFileRecordDataOffset bytes: the IOCTL prefixes the record with
        // NTFS_FILE_RECORD_OUTPUT_BUFFER (8-byte file ref + 4-byte length), so the
        // FILE record itself starts 12 bytes in. Sizing this to exactly 64 KiB let
        // a volume that reports 64 KiB MFT records walk 12 bytes past the heap
        // allocation inside apply_fixup and the attribute scan.
        std::vector<uint8_t> rec0_io((size_t)ntfs::kFileRecordDataOffset + 64u * 1024u, 0);
        uint32_t rec0_written = 0;
        if (image) {
            // On an image record 0 is not behind an IOCTL: it sits at
            // mft_start_lcn inside the partition and is read raw, so the
            // update sequence fixup below is mandatory, not optional.
            uint32_t want = rec_size;
            if (want > 64u * 1024u) want = 64u * 1024u;
            const uint64_t off = (uint64_t)vd.mft_start_lcn * (uint64_t)vd.bytes_per_cluster;
            if (off + want > image->size()) {
                err = fmt("vhd: $MFT start (%llu bytes into the partition) lies "
                          "outside the partition (%llu bytes)",
                          (unsigned long long)off, (unsigned long long)image->size());
                return false;
            }
            std::string rerr;
            if (!image->read(off, want, rec0_io.data() + ntfs::kFileRecordDataOffset, rerr)) {
                err = "vhd: cannot read $MFT record 0 - " + rerr;
                return false;
            }
            rec0_written = want;
        } else {
            ntfs::file_record_input fri{};
            fri.file_ref = 0;
            if (!DeviceIoControl(vol.get(), kFctlGetNtfsFileRecord, &fri, (DWORD)sizeof fri,
                                 rec0_io.data(), (DWORD)rec0_io.size(), &ret, nullptr)) {
                const DWORD e = GetLastError();
                err = "mft: FSCTL_GET_NTFS_FILE_RECORD for $MFT failed (" + win32_msg(e) + ")";
                return false;
            }
            if (ret < ntfs::kFileRecordDataOffset + 0x30u) {
                err = fmt("mft: $MFT record 0 output too short (%lu bytes)", (unsigned long)ret);
                return false;
            }
            rec0_written = (uint32_t)(ret - ntfs::kFileRecordDataOffset);
        }
        uint32_t rec0_len = image ? rec0_written : rd32(rec0_io.data() + 0x08);
        if (rec0_len < 0x30) {
            err = fmt("mft: $MFT record 0 length is %lu", (unsigned long)rec0_len);
            return false;
        }
        rec0_len = ntfs::clamp_record_len(
            rec0_len, rec_size,
            (uint32_t)(rec0_io.size() - (size_t)ntfs::kFileRecordDataOffset),
            rec0_written);

        uint8_t* rec0 = rec0_io.data() + ntfs::kFileRecordDataOffset;
        if (std::memcmp(rec0, "FILE", 4) != 0) {
            err = "mft: $MFT record 0 does not start with FILE";
            return false;
        }
        // Record 0 arrives from FSCTL_GET_NTFS_FILE_RECORD, which the kernel
        // hands back already fixed up - a failing USN check here is normal and
        // must NOT be propagated to the records read raw later with ReadFile.
        // Those always carry the USA, and skipping their fixup corrupts every
        // u64 that straddles a 512-byte stride boundary (0x1FE is 6 mod 8, so
        // the top two bytes of an aligned size field become the USN).
        if (image) {
            // A raw image read always carries the USA: a failing fixup here is
            // real corruption, not the pre-fixed-up IOCTL case.
            if (!ntfs::apply_fixup(rec0, rec0_len)) {
                err = "mft: $MFT record 0 failed the update sequence check";
                return false;
            }
        } else if (!ntfs::apply_fixup(rec0, rec0_len) &&
                   !plausible_record(rec0, rec0_len)) {
            err = "mft: $MFT record 0 failed the update sequence check";
            return false;
        }

        uint32_t used0 = rd32(rec0 + 0x18);
        if (used0 > rec0_len) used0 = rec0_len;
        const uint16_t attrs0 = rd16(rec0 + 0x14);

        std::vector<extent> extents;
        uint64_t mft_all_clusters = 0;  // sparse holes included
        bool mft_has_attr_list = false; // $ATTRIBUTE_LIST in record 0
        {
            ntfs::attr_iter ait;
            ntfs::attr_iter_init(&ait, rec0, used0, attrs0);
            ntfs::attr_view av;
            bool found = false;
            while (ntfs::attr_iter_next(&ait, &av)) {
                if (av.type == ntfs::kAttrAttributeList) mft_has_attr_list = true;
                if (av.type != ntfs::kAttrData || av.name_len != 0 || !av.non_resident)
                    continue;
                if (av.lowest_vcn != 0) continue;  // tail held in an extension record
                ntfs::runlist_iter rit;
                ntfs::runlist_init(&rit, rec0 + av.offset + av.runlist_off, av.runlist_len);
                ntfs::run r{};
                while (ntfs::runlist_next(&rit, &r)) {
                    if (mft_all_clusters > UINT64_MAX - r.clusters) {
                        err = "mft: $MFT runlist cluster count overflows";
                        return false;
                    }
                    mft_all_clusters += r.clusters;
                    // Windows never leaves a hole in $MFT. Skipping one would shift
                    // every later record number and give files the wrong parents.
                    if (r.sparse) {
                        err = "mft: $MFT has a hole in its runlist (damaged volume)";
                        return false;
                    }
                    const uint64_t last = image ? image->size() / bpc
                                          : vd.total_clusters > 0 ? (uint64_t)vd.total_clusters
                                                                  : (uint64_t)INT64_MAX / bpc;
                    if (r.lcn < 0 || r.clusters > last || (uint64_t)r.lcn > last - r.clusters) {
                        err = fmt("mft: $MFT's runlist points outside the volume (cluster %lld)",
                                  (long long)r.lcn);
                        return false;
                    }
                    extents.push_back({r.lcn, r.clusters});
                }
                if (rit.error != ntfs::kRunOk) {
                    err = fmt("mft: $MFT runlist is corrupt (code %u)", (unsigned)rit.error);
                    return false;
                }
                if (!extents.empty()) {
                    // On an image the FSCTL never ran: $MFT's valid length is
                    // the data_size record 0 itself carries (the same number
                    // the kernel reports for a live volume).
                    if (image) vd.mft_valid_data_length = (int64_t)av.data_size;
                    found = true;
                    break;
                }
            }
            if (!found) {
                err = "mft: $MFT has no non-resident unnamed $DATA attribute";
                return false;
            }
        }

        // ------------------------------------------------------------- the read
        uint64_t mft_bytes = (uint64_t)vd.mft_valid_data_length;
        // M4: the old code quietly clamped the byte budget to the decoded
        // extents, silently truncating the scan when $MFT was more fragmented
        // than record 0's runlist. Fail loudly instead - the dispatcher then
        // falls back to the walker.
        const uint64_t covered = mft_all_clusters <= UINT64_MAX / (uint64_t)bpc
                                     ? mft_all_clusters * (uint64_t)bpc
                                     : UINT64_MAX;
        if (!ntfs::mft_extents_cover(mft_all_clusters, bpc, mft_bytes)) {
            // M4: either the runlist decode came up short, or $MFT's own
            // $DATA is split and its runlist continues in an extension record
            // this engine never reads. Fail loudly instead of silently
            // truncating - the dispatcher falls back to the walker.
            err = fmt("mft: $MFT extents cover only %llu of %llu bytes%s - rerun with --engine walk",
                      (unsigned long long)covered, (unsigned long long)mft_bytes,
                      mft_has_attr_list ? " ($MFT's runlist continues in extension records)" : "");
            st.note_error(err);
            return false;
        }
        if (mft_bytes < (uint64_t)rec_size) {
            err = fmt("mft: $MFT valid length %llu is smaller than one record",
                      (unsigned long long)mft_bytes);
            return false;
        }
        const uint64_t rec_estimate = mft_bytes / rec_size;

        // The record count is known up front, so size the arena and the name
        // table once instead of letting them grow (and copy) repeatedly on a
        // multi-million record volume. A failed hint is harmless.
        {
            const uint64_t cap = std::min<uint64_t>(rec_estimate, 8ull << 20);
            const uint64_t hint_nodes = cap + 64;
            const uint64_t hint_names = (cap + 64) * 16;
            try {
                if ((uint64_t)tree.nodes.capacity() < hint_nodes)
                    tree.nodes.reserve((size_t)hint_nodes);
                if ((uint64_t)tree.names.capacity() < hint_names)
                    tree.names.reserve((size_t)hint_names);
            } catch (...) {
                // keep going with whatever capacity we got
            }
        }

        frn_index frn_map;
        frn_map.reserve(rec_estimate + 64);
        frn_map.emplace(5, 0);  // record 5 ($Root) is node 0

        std::vector<pending_ent> pending;
        scan_ctx ctx;
        ctx.tree = &tree;
        ctx.st = &st;
        ctx.opt = &opt;
        ctx.frn_map = &frn_map;
        ctx.pending = &pending;
        ctx.rec_size = rec_size;
        ctx.sector = sector;
        ctx.dedupe = opt.dedupe_hardlinks;
        ctx.include_meta = opt.include_meta;
        ctx.max_depth = opt.max_depth > 0 ? (uint32_t)opt.max_depth : 0;
        ctx.filter = std::move(filter);
        ctx.cancel = cancel;
        ctx.check_number = image != nullptr;

        // Diagnostics only: VOLUNDEX_MFT_DEBUG=<path> (or =1 for <temp>\volundex-
        // mft-debug.log) turns on the implausible-record dump. Unset, this is a
        // null pointer and the dump costs a single branch per scan.
        mft_debug dbg;
        {
            const char* env = std::getenv("VOLUNDEX_MFT_DEBUG");
            if (env != nullptr && *env != '\0') {
                if (std::strcmp(env, "1") == 0) {
                    char tmp[MAX_PATH] = {};
                    if (GetTempPathA(MAX_PATH, tmp) != 0)
                        dbg.path = std::string(tmp) + "volundex-mft-debug.log";
                } else {
                    dbg.path = env;
                }
                if (!dbg.path.empty()) dbg.on = true;
            }
        }
        ctx.dbg = &dbg;

        timing_mark("mft: volume opened, extents known");
        // ---- the read, overlapped with the processing
        // Reading the table and making sense of it took turns: the processor
        // waited for the disk and the disk for the processor. Now several
        // requests are under way at once while this thread processes the pieces
        // strictly in order - the same records, in the same order, as before.
        // They all go through one extra asynchronous handle. Reader threads with
        // a handle each made it slower with every thread (2.3 s of waiting with
        // 4, 13.5 s with 32); one handle with two requests of 4 MiB waits 1.2 s
        // on an NVMe drive, and neither more requests nor unbuffered reads
        // helped worth mentioning (see kReadQueue).
        // A disk image is read piece by piece, because its reader keeps state.
        const size_t piece_bytes = kReadPiece;
        const size_t queue = kReadQueue;
        constexpr size_t kAlign = 4096;
        struct piece { uint64_t off; uint32_t len; };
        std::vector<piece> plan;
        {
            const uint64_t budget = ((mft_bytes + sector - 1) / sector) * sector;
            uint64_t planned = 0;
            for (size_t ei = 0; ei < extents.size() && planned < budget; ++ei) {
                const uint64_t ebytes = extents[ei].clusters * (uint64_t)bpc;
                const int64_t ebase = extents[ei].lcn * (int64_t)bpc;
                for (uint64_t at = 0; at < ebytes && planned < budget;) {
                    // The table can have room behind its valid length. That part is
                    // not read: nothing in it is a record of this volume.
                    uint64_t want = std::min<uint64_t>({ebytes - at, piece_bytes, budget - planned});
                    // Volume handles want sector-aligned transfers.
                    want = ((want + sector - 1) / sector) * sector;
                    if (want > ebytes - at) want = ebytes - at;
                    plan.push_back({(uint64_t)ebase + at, (uint32_t)want});
                    at += want;
                    planned += want;
                }
            }
        }
        struct slot {
            std::vector<uint8_t> raw;
            uint8_t* data = nullptr;
            uint32_t want = 0, got = 0;
            uint64_t off = 0;
            OVERLAPPED ov{};
            HANDLE ev = nullptr;
            bool pending = false;
            std::string err;              // empty: read in full
        };
        win_handle rd;                    // asynchronous; invalid: read through `vol`
        if (!image && plan.size() > 1) {
            rd.reset(CreateFileW(device_path.c_str(), GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_FLAG_OVERLAPPED, nullptr));
        }
        std::vector<slot> slots(std::min<size_t>(rd.valid() ? queue : 1, std::max<size_t>(1, plan.size())));
        for (auto& s : slots) {
            s.raw.resize(piece_bytes + kAlign);
            s.data = s.raw.data() + ((kAlign - (uintptr_t)s.raw.data() % kAlign) % kAlign);
            if (rd.valid()) {
                s.ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!s.ev) rd.reset();    // no events, no asynchronous reads
            }
        }
        // Buffers must not go away while the drive may still write into them.
        struct drain {
            std::vector<slot>& s;
            win_handle& h;
            ~drain() {
                for (auto& x : s) {
                    if (x.pending) {
                        CancelIoEx(h.get(), &x.ov);
                        DWORD n = 0;
                        GetOverlappedResult(h.get(), &x.ov, &n, TRUE);
                        x.pending = false;
                    }
                    if (x.ev) CloseHandle(x.ev);
                }
            }
        } drain_guard{slots, rd};

        auto start = [&](slot& s) {       // request the part of the piece that is still missing
            s.ov = OVERLAPPED{};
            s.ov.Offset = (DWORD)(s.off + s.got);
            s.ov.OffsetHigh = (DWORD)((s.off + s.got) >> 32);
            if (rd.valid()) {
                s.ov.hEvent = s.ev;
                ResetEvent(s.ev);
                if (ReadFile(rd.get(), s.data + s.got, s.want - s.got, nullptr, &s.ov) ||
                    GetLastError() == ERROR_IO_PENDING) {
                    s.pending = true;
                    return;
                }
                s.err = win32_msg(GetLastError());
                return;
            }
            DWORD n = 0;
            if (!ReadFile(vol.get(), s.data + s.got, s.want - s.got, &n, &s.ov)) s.err = win32_msg(GetLastError());
            else if (n == 0) s.err = "zero-length read";
            else s.got += n;
        };
        auto request = [&](slot& s, const piece& p) {
            s.off = p.off;
            s.want = p.len;
            s.got = 0;
            s.err.clear();
            if (image) {
                if (!image->read(p.off, p.len, s.data, s.err)) {
                    if (s.err.empty()) s.err = "read failed";
                } else {
                    s.got = p.len;
                }
                return;
            }
            start(s);
        };
        auto complete = [&](slot& s) {    // wait until the whole piece is there
            for (;;) {
                if (s.pending) {
                    DWORD n = 0;
                    const bool ok = GetOverlappedResult(rd.get(), &s.ov, &n, TRUE) != 0;
                    s.pending = false;
                    if (!ok) { s.err = win32_msg(GetLastError()); return; }
                    if (n == 0) { s.err = "zero-length read"; return; }
                    s.got += n;
                }
                if (!s.err.empty() || s.got >= s.want) return;
                start(s);
                if (!s.pending && !s.err.empty()) return;
            }
        };

        // A record cut in two by the end of a piece is put back together here.
        std::vector<uint8_t> joined(rec_size, 0);
        std::chrono::steady_clock::duration waited{};   // this thread, waiting for pieces
        size_t carry = 0;
        uint64_t processed = 0;
        bool read_failed = false;
        std::string read_err;

        for (size_t i = 0; i < slots.size() && i < plan.size(); ++i) request(slots[i], plan[i]);
        for (size_t i = 0; i < plan.size() && !ctx.cancelled; ++i) {
            if (processed >= kHardCapRecords) break;
            if (processed * (uint64_t)rec_size >= mft_bytes) break;
            // M7: cancellation - checked once per piece, not per record.
            if (ctx.cancel && ctx.cancel->load(std::memory_order_relaxed)) {
                ctx.cancelled = true;
                break;
            }
            slot& s = slots[i % slots.size()];
            {
                const auto w0 = std::chrono::steady_clock::now();
                complete(s);
                waited += std::chrono::steady_clock::now() - w0;
            }
            if (!s.err.empty()) {
                read_failed = true;
                read_err = s.err;
                break;
            }
            uint8_t* data = s.data;
            size_t avail = s.got, at = 0;
            if (carry != 0) {
                const size_t need = rec_size - carry;
                if (avail >= need) {
                    std::memcpy(joined.data() + carry, data, need);
                    if (processed < kHardCapRecords && processed * (uint64_t)rec_size < mft_bytes) {
                        process_record(ctx, joined.data());
                        ++processed;
                    }
                    at = need;
                    carry = 0;
                } else {
                    std::memcpy(joined.data() + carry, data, avail);
                    carry += avail;
                    at = avail;
                }
            }
            for (; carry == 0 && at + rec_size <= avail; at += rec_size) {
                if (processed >= kHardCapRecords) break;
                if (processed * (uint64_t)rec_size >= mft_bytes) break;
                process_record(ctx, data + at);
                ++processed;
            }
            // Keep the partial record so a record split across two reads is
            // still parsed once. A whole record or more is left only when the loop
            // above stopped at the end of the table; `joined` has room for one.
            if (carry == 0 && at < avail && avail - at < rec_size) {
                carry = avail - at;
                std::memcpy(joined.data(), data + at, carry);
            }
            if (i + slots.size() < plan.size()) request(s, plan[i + slots.size()]);
        }
        // Part of the table is part of the volume. It used to be reported as a
        // finished scan with "1 entries could not be read"; now it fails, and the
        // dispatcher uses the walker instead.
        if (read_failed || processed == 0) {
            err = fmt("mft: reading $MFT stopped after %llu of %llu records",
                      (unsigned long long)processed, (unsigned long long)rec_estimate) +
                  (read_failed ? ": " + read_err : std::string());
            st.note_error(err);
            return false;
        }
        // M4: reaching the safety cap with records still unread must not end
        // the scan silently - report it and let the dispatcher fall back.
        if (!ctx.cancelled &&
            ntfs::mft_scan_truncated(processed, rec_size, mft_bytes, kHardCapRecords)) {
            err = fmt("mft: stopped at the %llu-record safety cap with more of $MFT unread - rerun with --engine walk",
                      (unsigned long long)kHardCapRecords);
            st.note_error(err);
            return false;
        }
        if (ctx.misnumbered > ctx.in_use) {
            err = fmt("mft: %llu of %llu records carry another record's number - $MFT is damaged "
                      "or its runlist repeats clusters",
                      (unsigned long long)ctx.misnumbered,
                      (unsigned long long)(ctx.misnumbered + ctx.in_use));
            return false;
        }

        if (timing_on()) {
            char note[96];
            snprintf(note, sizeof note, "mft: %llu records read and processed, %.0f ms of it waiting for the disk",
                     (unsigned long long)processed,
                     std::chrono::duration<double, std::milli>(waited).count());
            timing_mark(note);
        }
        if (!ctx.cancelled) finish_stream(ctx);
        timing_mark("mft: names placed, links resolved");
        if (ctx.cancelled) st.note_error("mft: cancelled");
        return true;
    } catch (const std::bad_alloc&) {
        err = "mft: out of memory while building the file tree";
        return false;
    } catch (const std::exception& e) {
        err = std::string("mft: ") + e.what();
        return false;
    } catch (...) {
        err = "mft: unknown error";
        return false;
    }
}

// ===========================================================================
// mft_record_selftest - synthetic-record tests of the M2/M3/M7 fixes
// ===========================================================================
namespace {

struct test_env {
    Tree tree;
    ScanStats st;
    ScanOptions opt;
    frn_index frn_map;
    std::vector<pending_ent> pending;
    scan_ctx c;

    test_env() {
        frn_map.emplace(5, 0);   // $Root is node 0
        c.tree = &tree;
        c.st = &st;
        c.opt = &opt;
        c.frn_map = &frn_map;
        c.pending = &pending;
        c.rec_size = 1024;
        c.sector = 512;
        c.dedupe = true;
        // Synthetic records carry indices below 24, which the engine treats
        // as metafiles; the tests exercise ordinary emission.
        c.include_meta = true;
    }
};

void tput16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

void tput32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

void tput64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

// Seal a record: FILE signature plus a valid USA for the given stride, so the
// fixup inside process_record succeeds on the synthetic bytes.
void seal_record(uint8_t* rec, uint32_t rec_len, uint32_t stride) {
    std::memset(rec, 0, rec_len);
    rec[0] = 'F'; rec[1] = 'I'; rec[2] = 'L'; rec[3] = 'E';
    const uint32_t n = rec_len / stride;
    tput16(rec + 0x04, 0x30);
    tput16(rec + 0x06, (uint16_t)(n + 1));
    const uint16_t usn = 0x1234;
    tput16(rec + 0x30, usn);
    for (uint32_t i = 1; i <= n; ++i)
        tput16(rec + 0x30 + i * 2, (uint16_t)(0x6000 + i));   // saved tails
    for (uint32_t i = 1; i <= n; ++i)
        tput16(rec + i * stride - 2, usn);
}

// Resident FILE_NAME attribute; returns the attribute length (8-aligned).
// `attrs` lands in the FILE_NAME file-attribute word (0x38), which is where
// NTFS keeps FILE_ATTRIBUTE_* including the cloud recall bits.
uint32_t put_file_name(uint8_t* rec, uint32_t off, uint64_t parent,
                       uint64_t real, uint64_t alloc,
                       const char* name, uint8_t ns, uint32_t attrs = 0) {
    const uint32_t nlen = (uint32_t)std::strlen(name);
    const uint32_t vlen = 0x42 + nlen * 2;            // file_name struct + name
    const uint32_t len = (0x18 + vlen + 7u) & ~7u;
    tput32(rec + off + 0x00, ntfs::kAttrFileName);
    tput32(rec + off + 0x04, len);
    rec[off + 0x08] = 0;                              // resident
    rec[off + 0x09] = 0;                              // no attribute name
    tput16(rec + off + 0x0A, 0x18);                   // value_offset
    tput16(rec + off + 0x0C, 0);                      // flags
    tput32(rec + off + 0x10, vlen);
    tput16(rec + off + 0x14, 0x18);
    uint8_t* v = rec + off + 0x18;
    tput64(v + 0x00, parent);
    tput64(v + 0x28, alloc);                          // FILE_NAME alloc_size
    tput64(v + 0x30, real);                           // FILE_NAME real_size
    tput32(v + 0x38, attrs);                          // file attributes
    tput32(v + 0x3C, 0);
    v[0x40] = (uint8_t)nlen;
    v[0x41] = ns;
    for (uint32_t i = 0; i < nlen; ++i) {
        v[0x42 + 2 * i] = (uint8_t)name[i];
        v[0x42 + 2 * i + 1] = 0;
    }
    return len;
}

// Resident $STANDARD_INFORMATION with explicit ctime (value+0x00) and mtime
// (value+0x08) - the two fields the parser must not confuse. Returns the
// attribute length.
uint32_t put_std_info(uint8_t* rec, uint32_t off, uint64_t ctime_ft,
                      uint64_t mtime_ft, uint32_t attrs = 0) {
    const uint32_t vlen = 0x48;                       // NTFS 3.x SI value
    const uint32_t len = (0x18 + vlen + 7u) & ~7u;
    tput32(rec + off + 0x00, ntfs::kAttrStandardInformation);
    tput32(rec + off + 0x04, len);
    rec[off + 0x08] = 0;                              // resident
    rec[off + 0x09] = 0;
    tput16(rec + off + 0x0A, 0x18);                   // value_offset
    tput16(rec + off + 0x0C, 0);
    tput32(rec + off + 0x10, vlen);                   // value_length
    tput16(rec + off + 0x14, 0x18);
    uint8_t* v = rec + off + 0x18;
    tput64(v + 0x00, ctime_ft);                       // 0x00 ctime
    tput64(v + 0x08, mtime_ft);                       // 0x08 mtime
    tput64(v + 0x10, mtime_ft);                       // 0x10 mft_mtime
    tput64(v + 0x18, mtime_ft);                       // 0x18 atime
    tput32(v + 0x20, attrs);                          // 0x20 file attributes
    return len;
}

// FILETIME for a unix second, so the tests can talk in plain epoch seconds.
uint64_t ft_of(int64_t unix_secs) {
    return (uint64_t)(unix_secs + 11644473600LL) * 10000000ull;
}

// Resident $DATA; returns the attribute length. The attribute must be long
// enough to hold the value (a value_len larger than the attribute is corrupt
// and stops the walk), so the length grows with the value.
uint32_t put_data_resident(uint8_t* rec, uint32_t off, uint32_t vlen) {
    const uint32_t len = (0x18 + vlen + 7u) & ~7u;
    tput32(rec + off + 0x00, ntfs::kAttrData);
    tput32(rec + off + 0x04, len);
    rec[off + 0x08] = 0;
    rec[off + 0x09] = 0;
    tput16(rec + off + 0x0A, 0);
    tput16(rec + off + 0x0C, 0);
    tput32(rec + off + 0x10, vlen);
    tput16(rec + off + 0x14, 0x18);
    return len;
}

// Non-resident $DATA in the REAL on-disk layout: the non-resident fields sit
// at fixed offsets from the attribute start (lowest_vcn 0x10, alloc 0x28,
// data 0x30, init 0x38, compressed_size 0x40), and the optional attribute name
// is stored after them (at 0x40, or 0x48 when compressed_size is present).
// The runlist follows the name on an 8-byte boundary. The old helper put the
// name before the tail, mirroring the parser bug this test now guards against.
// The runlist maps 4 clusters at LCN 0x10. Returns the attribute length.
uint32_t put_data_nonres(uint8_t* rec, uint32_t off, const char* sname,
                         uint64_t data_size, uint64_t alloc_size,
                         uint64_t comp_size, uint16_t flags, bool with_comp_field) {
    const uint32_t nl = sname ? (uint32_t)std::strlen(sname) : 0;
    const uint32_t name_off = with_comp_field ? 0x48u : 0x40u;
    const uint32_t rl = nl ? ((name_off + nl * 2u + 7u) & ~7u) : name_off;
    const uint32_t len = rl + 8;
    tput32(rec + off + 0x00, ntfs::kAttrData);
    tput32(rec + off + 0x04, len);
    rec[off + 0x08] = 1;                              // non-resident
    rec[off + 0x09] = (uint8_t)nl;
    tput16(rec + off + 0x0A, nl ? (uint16_t)name_off : 0);
    tput16(rec + off + 0x0C, flags);
    tput64(rec + off + 0x10, 0);                      // lowest_vcn
    tput64(rec + off + 0x18, 3);                      // highest_vcn
    tput16(rec + off + 0x20, (uint16_t)rl);           // runlist_offset
    tput16(rec + off + 0x22, 0);                      // compression unit
    tput32(rec + off + 0x24, 0);
    tput64(rec + off + 0x28, alloc_size);
    tput64(rec + off + 0x30, data_size);
    tput64(rec + off + 0x38, data_size);              // initialized_size
    if (with_comp_field) tput64(rec + off + 0x40, comp_size);
    if (nl != 0) {
        for (uint32_t i = 0; i < nl; ++i) {
            rec[off + name_off + 2 * i] = (uint8_t)sname[i];
            rec[off + name_off + 2 * i + 1] = 0;
        }
    }
    static const uint8_t rlbytes[8] = {0x11, 0x04, 0x10, 0, 0, 0, 0, 0};
    std::memcpy(rec + off + rl, rlbytes, sizeof rlbytes);
    return len;
}

int find_node(const Tree& t, const char* name) {
    for (uint32_t i = 0; i < t.nodes.size(); ++i)
        if (t.utf8_name(i) == name) return (int)i;
    return -1;
}

struct tcheck {
    std::string out;
    bool all = true;
    void add(bool ok, const char* name, const std::string& detail) {
        out += ok ? "PASS " : "FAIL ";
        out += name;
        if (!detail.empty()) { out += "  ("; out += detail; out += ')'; }
        out += '\n';
        if (!ok) all = false;
    }
};

std::string tf(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return std::string(buf);
}

// Finish a record: set attrs_offset / in-use / bytes_in_use and the end marker.
void finish_record(uint8_t* rec, uint32_t attrs_off, uint32_t used) {
    tput16(rec + 0x14, (uint16_t)attrs_off);
    tput16(rec + 0x16, ntfs::kRecordInUse);
    tput32(rec + 0x18, used);
    tput32(rec + used, ntfs::kAttrEnd);
}

} // namespace

bool mft_record_selftest(std::string& report) {
    tcheck rep;

    // ---- M2: a compressed attribute keeps its on-disk size at 0x40 ---------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0xF000, 0x30000, "comp.bin", 1);
        const uint32_t d = put_data_nonres(rec, off, nullptr, 0xF000, 0x30000,
                                           0x3000, ntfs::kAttrFlagCompressed, true);
        finish_record(rec, 0x38, off + d);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "comp.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0xF000 &&
                        e.tree.nodes[id].alloc == 0x3000 &&
                        (e.tree.nodes[id].flags & NF_COMPRESSED) != 0 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/compressed-size-from-0x40",
                id >= 0 ? tf("size=%llu alloc=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc)
                        : "node missing");
    }

    // ---- M2: a fully sparse attribute has zero bytes on disk ---------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x40000, 0x100000, "sparse.bin", 1);
        const uint32_t d = put_data_nonres(rec, off, nullptr, 0x40000, 0x100000,
                                           0, ntfs::kAttrFlagSparse, true);
        finish_record(rec, 0x38, off + d);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "sparse.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x40000 &&
                        e.tree.nodes[id].alloc == 0 &&
                        (e.tree.nodes[id].flags & NF_SPARSE) != 0;
        rep.add(ok, "mft/sparse-size-from-0x40",
                id >= 0 ? tf("size=%llu alloc=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc)
                        : "node missing");
    }

    // ---- M2: WOF/CompactOS keeps the payload in a named stream -------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x1000, "wof.exe", 1);
        // the unnamed stream keeps the full size, sparse and without clusters
        off += put_data_nonres(rec, off, nullptr, 0x30000, 0, 0, ntfs::kAttrFlagSparse, true);
        const uint32_t d = put_data_nonres(rec, off, "WofCompressedData",
                                           0x20000, 0x28000, 0x8000,
                                           ntfs::kAttrFlagCompressed, true);
        finish_record(rec, 0x38, off + d);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "wof.exe");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x30000 &&     // not 0x50000
                        e.tree.nodes[id].alloc == 0x8000 &&
                        (e.tree.nodes[id].flags & NF_COMPRESSED) != 0;
        rep.add(ok, "mft/wof-named-stream-counted",
                id >= 0 ? tf("size=%llu alloc=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc)
                        : "node missing");
    }

    // ---- M3: a POSIX-only name must not drop the inode ---------------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1234, 0x2000, "posixfile", 0);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "posixfile");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x1234 &&
                        e.st.errors.load() == 0 &&
                        e.st.files.load() == 1;
        rep.add(ok, "mft/posix-namespace-name-kept",
                id >= 0 ? tf("errors=%llu files=%llu",
                             (unsigned long long)e.st.errors.load(),
                             (unsigned long long)e.st.files.load())
                        : "node missing");
    }

    // ---- M3: a Win32 name and its POSIX copy are one entry, not a link -----
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x2000, "dup.txt", 1);
        off += put_file_name(rec, off, 5, 0x1000, 0x2000, "dup.txt", 0);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const bool ok = find_node(e.tree, "dup.txt") >= 0 &&
                        e.st.files.load() == 1 &&
                        e.st.links.load() == 0;
        rep.add(ok, "mft/posix-win32-duplicate-not-a-link",
                tf("files=%llu links=%llu",
                   (unsigned long long)e.st.files.load(),
                   (unsigned long long)e.st.links.load()));
    }

    // ---- M3: extension record arriving before its base ---------------------
    {
        test_env e;
        uint8_t ext[1024];
        seal_record(ext, 1024, 512);
        {
            const uint32_t d = put_data_nonres(ext, 0x38, nullptr, 0x500000,
                                               0x500000, 0, 0, false);
            tput64(ext + 0x20, 1);                       // base is record 1
            finish_record(ext, 0x38, 0x38 + d);
        }
        process_record(e.c, ext);                        // parked, not emitted

        uint8_t base[1024];
        seal_record(base, 1024, 512);
        {
            const uint32_t f = put_file_name(base, 0x38, 5, 0x1000, 0x1000,
                                             "split.bin", 1);
            finish_record(base, 0x38, 0x38 + f);
        }
        process_record(e.c, base);                       // merges the parked $DATA
        const int id = find_node(e.tree, "split.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x500000 &&
                        e.tree.nodes[id].alloc == 0x500000;
        rep.add(ok, "mft/extension-before-base-merged",
                id >= 0 ? tf("size=%llu", (unsigned long long)e.tree.nodes[id].size)
                        : "node missing");
    }

    // ======================================================== review findings
    auto dir_rec = [&](uint8_t* rec, uint64_t parent, const char* name) {
        seal_record(rec, 1024, 512);
        const uint32_t f = put_file_name(rec, 0x38, parent, 0, 0, name, 1);
        finish_record(rec, 0x38, 0x38 + f);
        tput16(rec + 0x16, ntfs::kRecordInUse | ntfs::kRecordDirectory);
    };
    auto path_has = [](const Tree& t, const std::string& p) {
        for (uint32_t i = 1; i < t.nodes.size(); ++i)
            if (t.path_of(i) == p) return (int)i;
        return -1;
    };

    // The first name of a file is excluded, two others are not. The file has to
    // keep its bytes: it used to disappear from the totals as "reclaimed".
    for (int variant = 0; variant < 3; ++variant) {
        // 0: all names in the base record; 1: the surviving names arrive in a
        // late extension record; 2: excluded through the folder that holds it
        test_env e;
        e.tree.names = L"C:";
        e.tree.nodes[0].name_len = 2;
        e.tree.nodes[0].flags = NF_DIR;
        e.opt.excludes = {variant == 2 ? "a" : "first*"};
        std::string ferr;
        mft_filter_build(e.opt, e.c.filter, ferr);
        uint8_t rec[1024];
        dir_rec(rec, 5, "a");
        process_record(e.c, rec);   // record 0
        dir_rec(rec, 5, "b");
        process_record(e.c, rec);   // record 1
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 0, 0x1000, 0x1000, "first.bin", 1);
        if (variant != 1) {
            off += put_file_name(rec, off, 1, 0x1000, 0x1000, "z.bin", 1);
            off += put_file_name(rec, off, 1, 0x1000, 0x1000, "y.bin", 1);
        }
        off += put_data_nonres(rec, off, nullptr, 0x1388, 0x2000, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);   // record 2
        if (variant == 1) {
            seal_record(rec, 1024, 512);
            off = 0x38;
            off += put_file_name(rec, off, 1, 0x1000, 0x1000, "z.bin", 1);
            off += put_file_name(rec, off, 1, 0x1000, 0x1000, "y.bin", 1);
            tput64(rec + 0x20, 2);
            finish_record(rec, 0x38, off);
            process_record(e.c, rec);
        }
        finish_stream(e.c);
        e.tree.aggregate();
        const int y = path_has(e.tree, "C:\\b\\y.bin"), z = path_has(e.tree, "C:\\b\\z.bin");
        const bool ok = y >= 0 && z >= 0 && e.tree.nodes[y].size == 0x1388 &&
                        !(e.tree.nodes[y].flags & NF_HARDLINK) && e.tree.nodes[z].size == 0 &&
                        (e.tree.nodes[z].flags & NF_HARDLINK) && e.st.files.load() == 1 &&
                        e.st.links.load() == 1 && e.st.bytes.load() == 0x1388 &&
                        e.st.link_saved.load() == 0x1388 && e.tree.nodes[0].size == 0x1388 &&
                        e.st.errors.load() == 0;
        rep.add(ok, variant == 0   ? "mft/excluded-first-name-keeps-bytes"
                    : variant == 1 ? "mft/excluded-first-name-late-links"
                                   : "mft/excluded-folder-keeps-linked-bytes",
                tf("files=%llu links=%llu bytes=%llu saved=%llu errors=%llu",
                   (unsigned long long)e.st.files.load(), (unsigned long long)e.st.links.load(),
                   (unsigned long long)e.st.bytes.load(), (unsigned long long)e.st.link_saved.load(),
                   (unsigned long long)e.st.errors.load()));
    }

    // The same through the two filters that run on the finished tree.
    {
        test_env e;
        uint8_t rec[1024];
        for (const char* nm : {"a", "b"}) {
            dir_rec(rec, 5, nm);
            process_record(e.c, rec);
        }
        for (int k = 2; k < 6; ++k) {   // record 5 is the root itself
            std::memset(rec, 0, sizeof rec);
            process_record(e.c, rec);
        }
        for (int k = 0; k < 7; ++k) {
            seal_record(rec, 1024, 512);
            uint32_t off = 0x38;
            off += put_file_name(rec, off, 0, 0, 0, tf("f%d.jpg", k).c_str(), 1);
            off += put_file_name(rec, off, 1, 0, 0, tf("f%d.txt", k).c_str(), 1);
            off += put_file_name(rec, off, 1, 0, 0, tf("g%d.txt", k).c_str(), 1);
            off += put_data_nonres(rec, off, nullptr, 1000, 0x1000, 0, 0, false);
            finish_record(rec, 0x38, off);
            process_record(e.c, rec);
        }
        finish_stream(e.c);
        e.tree.aggregate();
        Tree t2 = e.tree;
        IncludeOnly only;
        only.exts = {"txt"};
        ScanStats s1;
        s1.files = 7; s1.links = 14; s1.bytes = 7000; s1.link_saved = 14000; s1.dirs = 2;
        tree_apply_include_only(e.tree, only, &s1);
        rep.add(s1.files.load() == 7 && s1.links.load() == 7 && s1.bytes.load() == 7000 &&
                    s1.link_saved.load() == 7000 && e.tree.nodes[0].size == 7000 && e.tree.nodes[0].files == 7,
                "filter/only-ext-keeps-linked-bytes",
                tf("files=%llu links=%llu bytes=%llu saved=%llu", (unsigned long long)s1.files.load(),
                   (unsigned long long)s1.links.load(), (unsigned long long)s1.bytes.load(),
                   (unsigned long long)s1.link_saved.load()));
        only.exts = {"jpg"};
        ScanStats s2;
        s2.files = 7; s2.links = 14; s2.bytes = 7000; s2.link_saved = 14000; s2.dirs = 2;
        Tree t3 = t2;
        tree_apply_include_only(t3, only, &s2);
        rep.add(s2.files.load() == 7 && s2.links.load() == 0 && s2.bytes.load() == 7000 &&
                    s2.link_saved.load() == 0 && t3.links.empty(),
                "filter/only-ext-count-does-not-wrap",
                tf("files=%llu links=%llu", (unsigned long long)s2.files.load(),
                   (unsigned long long)s2.links.load()));
        QueryError qe;
        auto q = Query::compile("name:=a", qe);
        ScanStats s3;
        s3.files = 7; s3.links = 14; s3.bytes = 7000; s3.link_saved = 14000; s3.dirs = 2;
        if (q) tree_apply_exclude_query(t2, *q, &s3);
        rep.add(q && s3.files.load() == 7 && s3.links.load() == 7 && s3.bytes.load() == 7000 &&
                    s3.dirs.load() == 1 && t2.nodes[0].size == 7000 && t2.nodes[0].files == 7,
                "filter/exclude-query-keeps-linked-bytes",
                tf("files=%llu dirs=%llu bytes=%llu", (unsigned long long)s3.files.load(),
                   (unsigned long long)s3.dirs.load(), (unsigned long long)s3.bytes.load()));
    }

    // One unreadable directory record. Only what was directly in it goes to the
    // root; the folders below keep their shape.
    {
        test_env e;
        e.tree.names = L"C:";
        e.tree.nodes[0].name_len = 2;
        e.tree.nodes[0].flags = NF_DIR;
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        process_record(e.c, rec);                  // record 0 is missing
        seal_record(rec, 1024, 512);
        uint32_t f = put_file_name(rec, 0x38, 3, 0x10, 0x10, "g.txt", 1);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);                  // 1: file in F
        dir_rec(rec, 0, "E");
        process_record(e.c, rec);                  // 2: E in the missing one
        dir_rec(rec, 2, "F");
        process_record(e.c, rec);                  // 3: F in E
        finish_stream(e.c);
        rep.add(path_has(e.tree, "C:\\E\\F\\g.txt") >= 0 && e.st.errors.load() == 1,
                "mft/orphan-keeps-its-subtree", tf("errors=%llu", (unsigned long long)e.st.errors.load()));
    }

    // Directories that contain each other, with a file below them.
    {
        test_env e;
        uint8_t rec[1024];
        dir_rec(rec, 1, "x");
        process_record(e.c, rec);
        dir_rec(rec, 0, "y");
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        const uint32_t f = put_file_name(rec, 0x38, 1, 0x10, 0x10, "in-y", 1);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);
        finish_stream(e.c);
        bool ordered = true;
        for (uint32_t i = 1; i < e.tree.nodes.size(); ++i) ordered = ordered && e.tree.nodes[i].parent < i;
        rep.add(e.tree.nodes.size() == 4 && ordered && e.st.errors.load() == 1, "mft/parent-loop-ends",
                tf("nodes=%llu", (unsigned long long)e.tree.nodes.size()));
    }

    // Every directory waits for the next record. Rounds made this quadratic:
    // 54 s for these 65,536. Also the depth limit, which is reported.
    {
        test_env e;
        const uint32_t n = 65536;
        uint8_t rec[1024];
        const ULONGLONG t0 = GetTickCount64();
        for (uint32_t i = 0; i < n; ++i) {
            // record 5 is the root itself, so the chain steps over it
            dir_rec(rec, i + 1 == n ? 5 : (i + 1 == 5 ? 6 : i + 1), "d");
            process_record(e.c, rec);
        }
        finish_stream(e.c);
        const ULONGLONG ms = GetTickCount64() - t0;
        uint32_t deepest = 0;
        for (const Node& x : e.tree.nodes) deepest = std::max<uint32_t>(deepest, x.depth);
        rep.add(ms < 10000 && deepest == kWalkMaxDepth && e.st.depth_stops.load() == 1 &&
                    e.st.depth_note.find("depth cap") != std::string::npos && e.st.errors.load() == 0,
                "mft/reverse-chain-is-linear-and-capped",
                tf("%llu ms, deepest %llu", (unsigned long long)ms, (unsigned long long)deepest));
    }

    // --no-dedupe with $DATA in a late record: every name gets the real size and
    // counts as a file, as in the walker.
    {
        test_env e;
        e.c.dedupe = false;
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "one", 1);
        off += put_file_name(rec, off, 5, 0, 0, "two", 1);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        const uint32_t d = put_data_nonres(rec, 0x38, nullptr, 0x2000, 0x2000, 0, 0, false);
        tput64(rec + 0x20, 1);
        finish_record(rec, 0x38, 0x38 + d);
        process_record(e.c, rec);
        finish_stream(e.c);
        const int a = find_node(e.tree, "one"), b = find_node(e.tree, "two");
        rep.add(a >= 0 && b >= 0 && e.tree.nodes[a].size == 0x2000 && e.tree.nodes[b].size == 0x2000 &&
                    e.st.bytes.load() == 0x4000 && e.st.files.load() == 2,
                "mft/no-dedupe-late-data-on-every-name",
                tf("bytes=%llu files=%llu", (unsigned long long)e.st.bytes.load(),
                   (unsigned long long)e.st.files.load()));
    }

    // The same late $DATA with de-duplication: what was not counted twice is the
    // real size, and names from different records agree on how many there are.
    {
        test_env e;
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "one", 1);
        off += put_file_name(rec, off, 5, 0, 0, "two", 1);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "three", 1);
        off += put_data_nonres(rec, off, nullptr, 0x2000, 0x2000, 0, 0, false);
        tput64(rec + 0x20, 1);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        finish_stream(e.c);
        const int b = find_node(e.tree, "two"), c3 = find_node(e.tree, "three");
        rep.add(b >= 0 && c3 >= 0 && e.st.link_saved.load() == 0x4000 && e.tree.nodes[b].link_count == 3 &&
                    e.tree.nodes[c3].link_count == 3 && e.tree.links.size() == 2,
                "mft/late-data-link-saved", tf("saved=%llu", (unsigned long long)e.st.link_saved.load()));
    }

    // Two names on a directory exist only in damaged records. The second one is
    // an extra name, not a file, with and without de-duplication.
    for (int dd = 0; dd < 2; ++dd) {
        test_env e;
        e.c.dedupe = dd != 0;
        uint8_t rec[1024];
        dir_rec(rec, 5, "d");
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        const uint32_t f = put_file_name(rec, 0x38, 5, 0, 0, "d2", 1);
        tput64(rec + 0x20, 1ull << 48);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);
        finish_stream(e.c);
        e.tree.aggregate();
        rep.add(find_node(e.tree, "d2") >= 0 && e.st.files.load() == 0 && e.tree.nodes[0].files == 0,
                dd ? "mft/folder-second-name" : "mft/folder-second-name-no-dedupe",
                tf("files=%llu", (unsigned long long)e.st.files.load()));
    }

    // A file cannot hold other files, whatever a damaged record says.
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t f = put_file_name(rec, 0x38, 5, 0x10, 0x10, "file", 1);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);
        seal_record(rec, 1024, 512);
        f = put_file_name(rec, 0x38, 0, 0x10, 0x10, "child", 1);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);
        finish_stream(e.c);
        const int c1 = find_node(e.tree, "child");
        rep.add(c1 >= 0 && e.tree.nodes[c1].parent == 0 && e.st.errors.load() == 1, "mft/file-is-no-parent", "");
    }

    // $MFT's own extension records name record 0 as their base, sequence 1.
    {
        test_env e;
        e.c.include_meta = false;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        const uint32_t f = put_file_name(rec, 0x38, 5, 0, 0, "$MFT", 3);
        finish_record(rec, 0x38, 0x38 + f);
        process_record(e.c, rec);
        for (int k = 1; k < 30; ++k) { std::memset(rec, 0, sizeof rec); process_record(e.c, rec); }
        seal_record(rec, 1024, 512);
        const uint32_t d = put_data_nonres(rec, 0x38, nullptr, 0x2000, 0x2000, 0, 0, false);
        tput64(rec + 0x20, 1ull << 48);
        finish_record(rec, 0x38, 0x38 + d);
        process_record(e.c, rec);
        finish_stream(e.c);
        rep.add(e.st.errors.load() == 0 && e.tree.nodes.size() == 1, "mft/own-extension-records",
                e.st.last_error);
    }

    // $BadClus:$Bad is as large as the volume and holds nothing.
    {
        test_env e;
        uint8_t rec[1024];
        for (int k = 0; k < 8; ++k) { std::memset(rec, 0, sizeof rec); process_record(e.c, rec); }
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "$BadClus", 3);
        off += put_data_resident(rec, off, 0);
        off += put_data_nonres(rec, off, "$Bad", 1ull << 40, 1ull << 40, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        finish_stream(e.c);
        const int id = find_node(e.tree, "$BadClus");
        rep.add(id >= 0 && e.tree.nodes[id].size == 0 && e.tree.nodes[id].alloc == 0 &&
                    e.tree.nodes[id].ads_bytes == 0,
                "mft/badclus-is-not-data", "");
    }
    rep.add(ntfs::filetime_to_unix(UINT64_MAX) == 0 && ntfs::filetime_to_unix(1ull << 63) == 0,
            "mft/corrupt-timestamp-is-unknown", "");

    // ---- whole images: damage to $MFT itself must fail the scan, not shorten it
    {
        // A fixed VHD without a partition table: boot sector, $MFT from cluster 4
        // (four 1 KiB records per cluster), 24 blank records, then `files` files.
        auto image = [&](const std::vector<std::pair<uint32_t, int64_t>>& runs, uint32_t files,
                         bool number_wrong, int64_t claimed = 0) {
            const uint32_t records = 24 + files;
            uint64_t mapped = 0;   // records; `claimed` more or fewer than the runs hold
            for (const auto& r : runs) mapped += r.first * 4ull;
            mapped = (uint64_t)((int64_t)mapped + claimed);
            std::vector<uint8_t> v((4 + (records + 3) / 4 + 4) * 4096u, 0);
            std::memcpy(v.data() + 3, "NTFS    ", 8);
            tput16(&v[0x0B], 512);
            v[0x0D] = 8;
            tput64(&v[0x28], v.size() / 512);
            tput64(&v[0x30], 4);
            v[0x40] = 0xF6;
            v[510] = 0x55;
            v[511] = 0xAA;
            auto at = [&](uint32_t r) { return v.data() + 4 * 4096 + (size_t)r * 1024; };
            seal_record(at(0), 1024, 512);
            uint32_t off = 0x38 + put_file_name(at(0), 0x38, 5, 0, 0, "$MFT", 3);
            const uint32_t d = put_data_nonres(at(0), off, nullptr, mapped * 1024, mapped * 1024, 0, 0, false);
            // the real runlist, written over the sample one
            uint8_t* rl = at(0) + off + 0x40;
            size_t w = 0;
            for (const auto& r : runs) {
                const bool hole = r.second == INT64_MIN;
                rl[w++] = hole ? 0x02 : 0x42;
                tput16(rl + w, (uint16_t)r.first);
                w += 2;
                if (!hole) { tput32(rl + w, (uint32_t)(int32_t)r.second); w += 4; }
            }
            rl[w++] = 0;
            const uint32_t len = (uint32_t)((0x40 + w + 7) & ~7ull);
            tput32(at(0) + off + 4, std::max(len, d));
            finish_record(at(0), 0x38, off + std::max(len, d));
            for (uint32_t r = 0; r < records; ++r) {
                if (r >= 24) {
                    seal_record(at(r), 1024, 512);
                    uint32_t o = 0x38 + put_file_name(at(r), 0x38, 5, 0, 0, tf("f%u", r).c_str(), 1);
                    o += put_data_nonres(at(r), o, nullptr, 1000, 4096, 0, 0, false);
                    finish_record(at(r), 0x38, o);
                }
                tput32(at(r) + 0x2C, number_wrong && r == 30 ? 31 : r);
            }
            const std::vector<uint8_t> foot = vhd::test_fixed_footer(v.size());
            v.insert(v.end(), foot.begin(), foot.end());
            return v;
        };
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring file = std::wstring(tmp) + L"volundex-selftest-image-" +
                                  std::to_wstring(GetCurrentProcessId()) + L".vhd";
        auto scan = [&](const std::vector<uint8_t>& bytes, ScanStats& st, std::string& err) {
            FILE* f = nullptr;
            _wfopen_s(&f, file.c_str(), L"wb");
            if (!f) return false;
            fwrite(bytes.data(), 1, bytes.size(), f);
            fclose(f);
            ScanOptions o;
            o.path = file;
            o.engine = "vhd";
            Tree t;
            return scan_mft(o, t, st, err, nullptr);
        };
        struct Case { const char* name; std::vector<std::pair<uint32_t, int64_t>> runs; bool wrong, ok; const char* says; int64_t claimed = 0; };
        const Case cases[] = {
            {"mft/image-healthy", {{16, 4}}, false, true, ""},
            // room behind the valid length, as on most real volumes: four clusters
            {"mft/image-spare-room-in-mft", {{20, 4}}, false, true, "", -16},
            {"mft/image-hole-in-mft", {{8, 4}, {1, INT64_MIN}, {7, 9}}, false, false, "hole"},
            {"mft/image-mft-outside-volume", {{8, 4}, {8, 1 << 20}}, false, false, "runlist points outside"},
            {"mft/image-runlist-too-short", {{16, 4}}, false, false, "cover only", 36},
            {"mft/image-foreign-record", {{16, 4}}, true, true, ""},
            // the same four clusters three times over: not a longer $MFT
            {"mft/image-repeated-clusters", {{16, 4}, {16, 0}, {16, 0}}, false, false, "another record"},
        };
        for (const Case& k : cases) {
            ScanStats st;
            std::string err;
            const bool ok = scan(image(k.runs, 40, k.wrong, k.claimed), st, err);
            const uint64_t want = k.wrong ? 39 : 40;
            rep.add(ok == k.ok && (ok ? st.files.load() == want && st.errors.load() == (k.wrong ? 1u : 0u)
                                      : err.find(k.says) != std::string::npos),
                    k.name, tf("files=%llu errors=%llu ", (unsigned long long)st.files.load(),
                               (unsigned long long)st.errors.load()) + err);
        }
        DeleteFileW(file.c_str());
    }

    // ---- M3: extension record arriving after its base ----------------------
    {
        test_env e;
        uint8_t dummy[1024];
        seal_record(dummy, 1024, 512);
        tput16(dummy + 0x16, 0);   // record 0: deleted, consumes the MFT index
        process_record(e.c, dummy);

        uint8_t base[1024];
        seal_record(base, 1024, 512);
        {
            const uint32_t f = put_file_name(base, 0x38, 5, 0x1000, 0x1000,
                                             "late.bin", 1);
            finish_record(base, 0x38, 0x38 + f);
        }
        process_record(e.c, base);                       // record 1, frn 1

        uint8_t ext[1024];
        seal_record(ext, 1024, 512);
        {
            const uint32_t d = put_data_nonres(ext, 0x38, nullptr, 0x500000,
                                               0x500000, 0, 0, false);
            tput64(ext + 0x20, 1);                       // base is record 1
            finish_record(ext, 0x38, 0x38 + d);
        }
        process_record(e.c, ext);                        // parked
        merge_late_extensions(e.c);                      // as scan_mft does
        const int id = find_node(e.tree, "late.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x500000 &&
                        e.st.bytes.load() == 0x500000;
        rep.add(ok, "mft/extension-after-base-patched",
                id >= 0 ? tf("size=%llu bytes=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.st.bytes.load())
                        : "node missing");
    }

    // ---- Late names, hard-link limits, stale sizes (elevated run 2026-12-19) --
    const auto blank = [](test_env& e, uint64_t idx) {   // records up to idx: deleted
        while (e.c.rec_index < idx) {
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            process_record(e.c, rec);
        }
    };
    // An extension record of inode `base` holding `count` names (8 at most: more
    // do not fit in a record) l<first>.. under $Root.
    const auto names_ext = [](test_env& e, uint64_t base, uint32_t first, uint32_t count) {
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        for (uint32_t k = 0; k < count; ++k)
            off += put_file_name(rec, off, 5, 0x10, 0x10, tf("l%03u", first + k).c_str(), 1);
        tput64(rec + 0x20, base);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
    };

    // A full node array moves when the first late name is added. The aliases
    // after it must still get the base's values: a reference kept across the
    // move crashed every scan of a volume with more names than MFT records.
    {
        test_env e;
        blank(e, 1);
        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_std_info(base, off, ft_of(1700000000), ft_of(1710000000));
        off += put_file_name(base, off, 5, 100, 0x1000, "first.bin", 1);
        off += put_data_resident(base, off, 100);
        finish_record(base, 0x38, off);
        process_record(e.c, base);
        names_ext(e, 1, 0, 3);
        // Large enough that the old array goes back to Windows when it moves.
        while (e.tree.nodes.size() < 16384 || e.tree.nodes.size() != e.tree.nodes.capacity())
            e.tree.add_node(0, L"f", 1, NF_NONE);
        const size_t before = e.tree.nodes.capacity();
        merge_late_extensions(e.c);
        uint32_t good = 0;
        for (const char* n : {"l000", "l001", "l002"}) {
            const int id = find_node(e.tree, n);
            if (id >= 0 && e.tree.nodes[id].ctime == 1700000000 &&
                e.tree.nodes[id].mtime == 1710000000 && e.tree.nodes[id].size == 0 &&
                e.tree.nodes[id].link_count == 4 &&
                (e.tree.nodes[id].flags & NF_HARDLINK) != 0) ++good;
        }
        rep.add(good == 3 && e.tree.nodes.capacity() > before && e.st.links.load() == 3 &&
                    e.st.link_saved.load() == 300 && e.st.bytes.load() == 100,
                "mft/late-names-survive-node-growth",
                tf("good=%u links=%llu saved=%llu", good, (unsigned long long)e.st.links.load(),
                   (unsigned long long)e.st.link_saved.load()));
    }

    // Every name of a much-linked file is kept, whichever side its extension
    // records arrive on. 32 was the limit; the rest counted as read errors.
    for (const bool late : {false, true}) {
        test_env e;
        blank(e, 1);
        blank(e, 6);                       // record 5 is $Root, never parsed
        if (!late) {
            for (uint32_t k = 0; k < 25; ++k) names_ext(e, 60, k * 8, 8);
        }
        blank(e, 60);
        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(base, off, 5, 100, 0x1000, "first.bin", 1);
        off += put_data_resident(base, off, 100);
        finish_record(base, 0x38, off);
        process_record(e.c, base);
        if (late) for (uint32_t k = 0; k < 25; ++k) names_ext(e, 60, k * 8, 8);
        merge_late_extensions(e.c);
        const int id = find_node(e.tree, "first.bin");
        rep.add(id >= 0 && e.st.files.load() == 1 && e.st.links.load() == 200 &&
                    e.st.errors.load() == 0 && e.tree.nodes[id].link_count == 201 &&
                    find_node(e.tree, "l199") >= 0,
                late ? "mft/200-links-kept-late" : "mft/200-links-kept-early",
                tf("files=%llu links=%llu errors=%llu", (unsigned long long)e.st.files.load(),
                   (unsigned long long)e.st.links.load(),
                   (unsigned long long)e.st.errors.load()));
    }

    // A file that shrank: FILE_NAME still says 1 MiB, $DATA says 4 KiB. The
    // data attribute decides, also when it arrives late.
    for (const bool late : {false, true}) {
        test_env e;
        blank(e, 1);
        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(base, off, 5, 0x100000, 0x100000, "shrunk.bin", 1);
        if (!late) off += put_data_nonres(base, off, nullptr, 0x1000, 0x1000, 0, 0, false);
        finish_record(base, 0x38, off);
        process_record(e.c, base);
        if (late) {
            uint8_t ext[1024];
            seal_record(ext, 1024, 512);
            const uint32_t d = put_data_nonres(ext, 0x38, nullptr, 0x1000, 0x1000, 0, 0, false);
            tput64(ext + 0x20, 1);
            finish_record(ext, 0x38, 0x38 + d);
            process_record(e.c, ext);
            merge_late_extensions(e.c);
        }
        const int id = find_node(e.tree, "shrunk.bin");
        rep.add(id >= 0 && e.tree.nodes[id].size == 0x1000 && e.tree.nodes[id].alloc == 0x1000 &&
                    e.st.bytes.load() == 0x1000,
                late ? "mft/shrunk-file-size-late" : "mft/shrunk-file-size",
                id >= 0 ? tf("size=%llu bytes=%llu", (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.st.bytes.load()) : "node missing");
    }

    // --no-dedupe: every name carries the inode's size, not its own old copy.
    {
        test_env e;
        e.c.dedupe = false;
        blank(e, 1);
        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(base, off, 5, 0x10, 0x10, "one", 1);
        off += put_file_name(base, off, 5, 0x10, 0x10, "two", 1);
        off += put_data_nonres(base, off, nullptr, 0x2000, 0x2000, 0, 0, false);
        finish_record(base, 0x38, off);
        process_record(e.c, base);
        names_ext(e, 1, 0, 1);
        merge_late_extensions(e.c);
        const int a = find_node(e.tree, "two"), b = find_node(e.tree, "l000");
        rep.add(a >= 0 && b >= 0 && e.tree.nodes[a].size == 0x2000 &&
                    e.tree.nodes[b].size == 0x2000 && e.st.bytes.load() == 0x6000 &&
                    (e.tree.nodes[b].flags & NF_HARDLINK) == 0,
                "mft/no-dedupe-full-size-per-name",
                tf("bytes=%llu", (unsigned long long)e.st.bytes.load()));
    }

    // The long name sits in a later extension record and only the 8.3 alias is
    // in the base. The entry must carry the long name, count as no link, and
    // still be the parent of a child that was read before the name was.
    {
        test_env e;
        blank(e, 30);
        const auto one = [&](uint64_t idx, uint64_t base, uint64_t parent, const char* name,
                             uint8_t ns, bool dir) {
            blank(e, idx);
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            const uint32_t f = name ? put_file_name(rec, 0x38, parent, 0, 0, name, ns) : 0;
            tput64(rec + 0x20, base);
            finish_record(rec, 0x38, 0x38 + f);
            if (dir) tput16(rec + 0x16, (uint16_t)(ntfs::kRecordInUse | ntfs::kRecordDirectory));
            process_record(e.c, rec);
        };
        one(30, 0, 5, "LONGFO~1", ntfs::kNsDos, true);
        one(31, 0, 30, "child.txt", 1, false);
        one(32, 30, 5, "Long folder name", 1, false);
        one(33, 0, 5, "ONLYDO~1", ntfs::kNsDos, false);   // and one with no other name
        finish_stream(e.c);
        const int dir = find_node(e.tree, "Long folder name");
        const int kid = find_node(e.tree, "child.txt");
        rep.add(dir > 0 && kid > 0 && e.tree.nodes[dir].is_dir() &&
                    e.tree.nodes[kid].parent == (uint32_t)dir &&
                    find_node(e.tree, "LONGFO~1") < 0 && find_node(e.tree, "ONLYDO~1") > 0 &&
                    e.st.links.load() == 0 && e.st.errors.load() == 0 &&
                    e.st.dirs.load() == 1 && e.st.files.load() == 2,
                "mft/long-name-beats-the-8.3-alias",
                tf("dir=%d kid=%d links=%llu errors=%llu", dir, kid,
                   (unsigned long long)e.st.links.load(),
                   (unsigned long long)e.st.errors.load()));
    }

    // Records 12-15 are in use and nameless on every NTFS volume. They are not
    // "entries that could not be read"; a nameless ordinary record is.
    {
        test_env e;
        e.c.include_meta = false;
        const auto nameless = [&](uint64_t idx) {
            blank(e, idx);
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            finish_record(rec, 0x38, 0x38);
            process_record(e.c, rec);
        };
        for (uint64_t i = 12; i < 16; ++i) nameless(i);
        finish_stream(e.c);
        const uint64_t reserved = e.st.errors.load();
        nameless(40);
        finish_stream(e.c);
        rep.add(reserved == 0 && e.st.errors.load() == 1, "mft/reserved-records-are-not-errors",
                tf("reserved=%llu ordinary=%llu", (unsigned long long)reserved,
                   (unsigned long long)e.st.errors.load()));
    }

    // NTFS's own metadata is left out whole: what sits in $Extend's folders
    // must not surface at the volume root, and a metafile's late extension is
    // not an orphan. An extension whose base never appears still is one.
    {
        test_env e;
        e.c.include_meta = false;
        const auto put = [&](uint64_t idx, uint64_t parent, const char* name, bool dir) {
            blank(e, idx);
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            const uint32_t f = put_file_name(rec, 0x38, parent, 0, 0, name, 1);
            finish_record(rec, 0x38, 0x38 + f);
            if (dir) tput16(rec + 0x16, (uint16_t)(ntfs::kRecordInUse | ntfs::kRecordDirectory));
            process_record(e.c, rec);
        };
        put(11, 5, "$Extend", true);
        put(24, 27, "$Txf.blf", false);       // before its folder
        put(25, 11, "$UsnJrnl", false);
        put(27, 11, "$RmMetadata", true);
        put(28, 27, "$TxfLog", true);
        put(29, 28, "$Tops", false);
        names_ext(e, 25, 0, 1);
        const uint64_t lost = resolve_pending(e.c);
        const uint64_t none = merge_late_extensions(e.c);
        const size_t nodes = e.tree.nodes.size();
        names_ext(e, 4000, 0, 1);
        rep.add(lost == 0 && none == 0 && nodes == 1 && e.st.errors.load() == 0 &&
                    merge_late_extensions(e.c) == 1,
                "mft/ntfs-metadata-left-out-whole",
                tf("lost=%llu orphans=%llu nodes=%llu", (unsigned long long)lost,
                   (unsigned long long)none, (unsigned long long)nodes));
    }

    // ---- M7: --exclude drops matching names and their subtrees -------------
    {
        test_env e;
        e.opt.excludes = {"*.tmp"};
        std::string ferr;
        const bool built = mft_filter_build(e.opt, e.c.filter, ferr);
        uint8_t keep[1024];
        seal_record(keep, 1024, 512);
        {
            const uint32_t f = put_file_name(keep, 0x38, 5, 0x800, 0x1000,
                                             "keep.log", 1);
            finish_record(keep, 0x38, 0x38 + f);
        }
        process_record(e.c, keep);
        uint8_t junk[1024];
        seal_record(junk, 1024, 512);
        {
            const uint32_t f = put_file_name(junk, 0x38, 5, 0x90000, 0x100000,
                                             "junk.tmp", 1);
            finish_record(junk, 0x38, 0x38 + f);
        }
        process_record(e.c, junk);
        const bool ok = built && ferr.empty() &&
                        find_node(e.tree, "keep.log") >= 0 &&
                        find_node(e.tree, "junk.tmp") < 0 &&
                        e.st.filtered.load() == 1 &&
                        e.st.files.load() == 1;
        rep.add(ok, "mft/filter-excludes-leaf",
                tf("built=%d filtered=%llu files=%llu",
                   built ? 1 : 0,
                   (unsigned long long)e.st.filtered.load(),
                   (unsigned long long)e.st.files.load()));
    }

    // ---- M7: path-shaped excludes - single-name reduces, real path refuses --
    {
        test_env e;
        e.opt.excludes = {"*\\node_modules\\*"};
        std::string ferr;
        const bool built = mft_filter_build(e.opt, e.c.filter, ferr);
        // A single-name path pattern ("*\node_modules\*", the shipped default)
        // is now REDUCED to the leaf name rather than refused - refusing it
        // made `--engine mft` unusable out of the box.
        const bool reduced = built && e.c.filter.leaf_patterns.size() == 1 &&
                             e.c.filter.leaf_patterns[0] == L"node_modules" &&
                             e.c.filter.any;
        rep.add(reduced, "mft/filter-reduces-name-path-pattern", ferr);
    }

    // ---- M7: a genuinely path-anchored exclusion is still refused ----------
    {
        test_env e;
        e.opt.excludes = {"C:\\Windows\\Temp\\*"};
        std::string ferr;
        const bool refused = !mft_filter_build(e.opt, e.c.filter, ferr) &&
                             ferr.find("--engine walk") != std::string::npos;
        rep.add(refused, "mft/filter-refuses-real-path-pattern", ferr);
    }

    // ---- M7: --max-depth caps the tree, subtrees included ------------------
    {
        test_env e;
        e.c.max_depth = 1;
        uint8_t d[1024];
        seal_record(d, 1024, 512);
        {   // record 0: directory "d" at depth 1 - still visible
            const uint32_t f = put_file_name(d, 0x38, 5, 0, 0, "d", 1);
            finish_record(d, 0x38, 0x38 + f);
            tput16(d + 0x16, ntfs::kRecordInUse | ntfs::kRecordDirectory);
        }
        process_record(e.c, d);
        uint8_t sub[1024];
        seal_record(sub, 1024, 512);
        {   // record 1: directory "sub" under d, depth 2 - dropped, frn parked
            const uint32_t f = put_file_name(sub, 0x38, 0, 0, 0, "sub", 1);
            finish_record(sub, 0x38, 0x38 + f);
            tput16(sub + 0x16, ntfs::kRecordInUse | ntfs::kRecordDirectory);
        }
        process_record(e.c, sub);
        uint8_t deep[1024];
        seal_record(deep, 1024, 512);
        {   // record 2: file under the dropped directory - dropped transitively
            const uint32_t f = put_file_name(deep, 0x38, 1, 0x4000, 0x8000,
                                             "deep.bin", 1);
            finish_record(deep, 0x38, 0x38 + f);
        }
        process_record(e.c, deep);
        const bool ok = find_node(e.tree, "d") >= 0 &&
                        find_node(e.tree, "sub") < 0 &&
                        find_node(e.tree, "deep.bin") < 0 &&
                        e.st.dirs.load() == 1 &&
                        e.st.files.load() == 0 &&
                        e.st.filtered.load() == 2;
        rep.add(ok, "mft/max-depth-caps-subtree",
                tf("dirs=%llu files=%llu filtered=%llu",
                   (unsigned long long)e.st.dirs.load(),
                   (unsigned long long)e.st.files.load(),
                   (unsigned long long)e.st.filtered.load()));
    }

    // ---- MFT breadth: named $DATA streams sum into ads_bytes ---------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x2000, "adsfile.txt", 1);
        // unnamed stream, non-resident: 0x1000 logical in 0x2000 allocated
        off += put_data_nonres(rec, off, nullptr, 0x1000, 0x2000, 0, 0, false);
        off += put_data_nonres(rec, off, "Zone.Identifier", 0x80, 0x1000,
                               0, 0, false);
        off += put_data_nonres(rec, off, "docprops", 0x40, 0x1000,
                               0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "adsfile.txt");
        // ads_bytes is the sum of the named streams only, and the size is the
        // unnamed stream only, as Explorer and the walker have it. Both take
        // space on disk.
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].ads_bytes == 0x80 + 0x40 &&
                        e.tree.nodes[id].ads_streams == 2 &&
                        e.tree.nodes[id].size == 0x1000 && e.tree.nodes[id].alloc == 0x4000 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/ads-named-streams-summed",
                id >= 0 ? tf("ads=%llu streams=%u size=%llu",
                             (unsigned long long)e.tree.nodes[id].ads_bytes,
                             (unsigned)e.tree.nodes[id].ads_streams,
                             (unsigned long long)e.tree.nodes[id].size)
                        : "node missing");
    }

    // ---- MFT breadth: the compression triple, 0x40 < 0x28 ------------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0xF000, 0x30000, "triple.bin", 1);
        const uint32_t d = put_data_nonres(rec, off, nullptr, 0xF000, 0x30000,
                                           0x3000, ntfs::kAttrFlagCompressed, true);
        finish_record(rec, 0x38, off + d);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "triple.bin");

        // A file with no compression keeps the triple zeroed: ratio 1.0 by
        // construction, not by division.
        uint8_t rec2[1024];
        seal_record(rec2, 1024, 512);
        uint32_t off2 = 0x38;
        off2 += put_file_name(rec2, off2, 5, 0x2000, 0x2000, "plain.bin", 1);
        const uint32_t d2 = put_data_nonres(rec2, off2, nullptr, 0x2000, 0x2000,
                                            0, 0, false);
        finish_record(rec2, 0x38, off2 + d2);
        process_record(e.c, rec2);
        const int pid = find_node(e.tree, "plain.bin");

        const bool ok = id >= 0 && pid >= 0 &&
                        e.tree.nodes[id].comp_logical == 0xF000 &&
                        e.tree.nodes[id].comp_alloc == 0x30000 &&
                        e.tree.nodes[id].comp_stored == 0x3000 &&
                        e.tree.nodes[id].comp_stored < e.tree.nodes[id].comp_alloc &&
                        e.tree.nodes[id].alloc == 0x3000 &&
                        e.tree.nodes[id].slack == 0 &&
                        e.tree.nodes[pid].comp_logical == 0 &&
                        e.tree.nodes[pid].comp_alloc == 0 &&
                        e.tree.nodes[pid].comp_stored == 0;
        rep.add(ok, "mft/compression-triple-0x40-vs-0x28",
                id >= 0
                    ? tf("logical=%llu alloc28=%llu stored40=%llu plain_zeroed=%d",
                         (unsigned long long)e.tree.nodes[id].comp_logical,
                         (unsigned long long)e.tree.nodes[id].comp_alloc,
                         (unsigned long long)e.tree.nodes[id].comp_stored,
                         pid >= 0 && e.tree.nodes[pid].comp_alloc == 0 ? 1 : 0)
                    : "node missing");
    }

    // ---- MFT breadth: link_count over the FILE_NAME attributes -------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x3000, 0x4000, "link_a", 1);
        off += put_file_name(rec, off, 5, 0x3000, 0x4000, "link_b", 1);
        off += put_file_name(rec, off, 5, 0x3000, 0x4000, "link_c", 1);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int a = find_node(e.tree, "link_a");
        const int b = find_node(e.tree, "link_b");
        const int c3 = find_node(e.tree, "link_c");
        // Every name of the inode reports the same count; only the first name
        // carries the bytes, so the count cannot double count anything.
        const bool ok = a >= 0 && b >= 0 && c3 >= 0 &&
                        e.tree.nodes[a].link_count == 3 &&
                        e.tree.nodes[b].link_count == 3 &&
                        e.tree.nodes[c3].link_count == 3 &&
                        (e.tree.nodes[b].flags & NF_HARDLINK) != 0 &&
                        e.st.files.load() == 1 && e.st.links.load() == 2;
        rep.add(ok, "mft/hardlink-count-three-names",
                a >= 0 && b >= 0 && c3 >= 0
                    ? tf("counts=%u/%u/%u files=%llu links=%llu",
                         (unsigned)e.tree.nodes[a].link_count,
                         (unsigned)e.tree.nodes[b].link_count,
                         (unsigned)e.tree.nodes[c3].link_count,
                         (unsigned long long)e.st.files.load(),
                         (unsigned long long)e.st.links.load())
                    : "node missing");
    }

    // ---- MFT breadth: cluster waste = allocated - size ----------------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x2000, "slack.bin", 1);
        off += put_data_nonres(rec, off, nullptr, 0x1000, 0x2000, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "slack.bin");

        // An exactly cluster-aligned file carries no waste; a compressed file
        // (alloc < size) carries none either - see the triple test above.
        uint8_t rec2[1024];
        seal_record(rec2, 1024, 512);
        uint32_t off2 = 0x38;
        off2 += put_file_name(rec2, off2, 5, 0x2000, 0x2000, "aligned.bin", 1);
        const uint32_t d2 = put_data_nonres(rec2, off2, nullptr, 0x2000, 0x2000,
                                            0, 0, false);
        finish_record(rec2, 0x38, off2 + d2);
        process_record(e.c, rec2);
        const int aid = find_node(e.tree, "aligned.bin");
        const bool ok = id >= 0 && aid >= 0 &&
                        e.tree.nodes[id].slack == 0x1000 &&
                        e.tree.nodes[aid].slack == 0;
        rep.add(ok, "mft/cluster-slack-alloc-minus-size",
                id >= 0 && aid >= 0
                    ? tf("slack=%llu aligned=%llu",
                         (unsigned long long)e.tree.nodes[id].slack,
                         (unsigned long long)e.tree.nodes[aid].slack)
                    : "node missing");
    }

    // ---- creation time: $STANDARD_INFORMATION value+0x00, never +0x08 ------
    // The two u64s are deliberately different: reading 0x08 for ctime would
    // make creation == last write on every file and this case would fail.
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x1000, "created.bin", 1);
        off += put_std_info(rec, off, ft_of(1600000000), ft_of(1700000000));
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "created.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].ctime == 1600000000 &&
                        e.tree.nodes[id].mtime == 1700000000;
        rep.add(ok, "mft/ctime-from-standard-information",
                id >= 0 ? tf("ctime=%lld mtime=%lld",
                             (long long)e.tree.nodes[id].ctime,
                             (long long)e.tree.nodes[id].mtime)
                        : "node missing");
    }

    // ---- ctime falls back to FILE_NAME (0x08) and survives aggregate() -----
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        const uint32_t fn = put_file_name(rec, off, 5, 0x800, 0x1000, "fnonly.bin", 1);
        tput64(rec + off + 0x18 + 0x08, ft_of(1500000000));   // FILE_NAME ctime
        off += fn;
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "fnonly.bin");
        const int64_t before = id >= 0 ? e.tree.nodes[id].ctime : 0;
        // Rollups must leave a node's creation time alone: it is a per-record
        // fact, not an aggregate, so no max/sum is allowed to rewrite it.
        e.tree.aggregate();
        const int64_t after = id >= 0 ? e.tree.nodes[id].ctime : 0;
        const bool ok = id >= 0 && before == 1500000000 && after == before;
        rep.add(ok, "mft/ctime-filename-fallback-and-rollup",
                tf("before=%lld after=%lld", (long long)before, (long long)after));
    }

    // ---- cloud-tiered placeholders: recall bits mark the node --------------
    // A placeholder is still a file with bytes in the tree; the bit exists so
    // that content hashing can skip it and never trigger a download.
    {
        test_env e;
        struct ccase { const char* name; uint32_t attrs; bool cloud; };
        static const ccase cases[] = {
            {"cloud-da.bin", ntfs::kFileRecallOnDataAccess, true},
            {"cloud-ro.bin", ntfs::kFileRecallOnOpen, true},
            {"offline.bin",  ntfs::kFileOffline, false},
            {"plain.bin",    0u, false},
        };
        bool ok = true;
        std::string detail;
        int cloud_id = -1;
        for (const ccase& tc : cases) {
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            uint32_t off = 0x38;
            off += put_file_name(rec, off, 5, 0x400, 0x1000, tc.name, 1, tc.attrs);
            // Full size, nothing on disk: how NTFS stores a placeholder.
            off += put_data_nonres(rec, off, nullptr, 0x400, 0x1000, 0,
                                   ntfs::kAttrFlagSparse, true);
            finish_record(rec, 0x38, off);
            process_record(e.c, rec);
            const int id = find_node(e.tree, tc.name);
            if (id < 0) { ok = false; continue; }
            if (tc.attrs == ntfs::kFileRecallOnDataAccess) cloud_id = id;
            const bool marked = node_is_cloud_placeholder(e.tree.nodes[id]);
            if (marked != tc.cloud) ok = false;
            detail += tf("%s=%d ", tc.name, marked ? 1 : 0);
        }
        // Marking must not change any total: four files, all their bytes.
        ok = ok && e.st.files.load() == 4 && e.st.errors.load() == 0 &&
             cloud_id >= 0 && e.tree.nodes[cloud_id].size == 0x400;
        detail += tf("files=%llu", (unsigned long long)e.st.files.load());
        rep.add(ok, "mft/cloud-placeholder-recall-bits", detail);
    }

    // ---- "--only-created N d": the predicate the include-only pass calls ---
    {
        test_env e;
        const int64_t now = (int64_t)std::time(nullptr);
        struct crate { const char* name; int64_t ctime; };
        const crate recs[] = {
            {"fresh.bin", now - 2 * 86400},
            {"stale.bin", now - 730 * 86400},
        };
        for (const crate& r : recs) {
            uint8_t rec[1024];
            seal_record(rec, 1024, 512);
            uint32_t off = 0x38;
            off += put_file_name(rec, off, 5, 0x200, 0x1000, r.name, 1);
            off += put_std_info(rec, off, ft_of(r.ctime), ft_of(r.ctime));
            finish_record(rec, 0x38, off);
            process_record(e.c, rec);
        }
        const int fresh = find_node(e.tree, "fresh.bin");
        const int stale = find_node(e.tree, "stale.bin");

        IncludeOnly f;
        f.newer_created_days = 30;
        IncludeOnly off;                       // arm off: everything passes

        Node unknown;                          // no creation time (walker today)
        Node boundary;
        boundary.ctime = now - 30 * 86400;     // exactly on the cutoff: passes

        const bool ok = f.any() && !off.any() &&
                        include_only_created_cutoff(f, now) == now - 30 * 86400 &&
                        include_only_created_cutoff(off, now) == 0 &&
                        fresh >= 0 && stale >= 0 &&
                        include_only_created_ok(e.tree.nodes[fresh], f, now) &&
                        !include_only_created_ok(e.tree.nodes[stale], f, now) &&
                        include_only_created_ok(boundary, f, now) &&
                        !include_only_created_ok(unknown, f, now) &&
                        include_only_created_ok(unknown, off, now);
        rep.add(ok, "filter/only-created-days",
                tf("days=%lld cutoff=%lld fresh=%d stale=%d unknown=%d",
                   (long long)f.newer_created_days,
                   (long long)include_only_created_cutoff(f, now),
                   fresh >= 0 ? (include_only_created_ok(e.tree.nodes[fresh], f, now) ? 1 : 0) : -1,
                   stale >= 0 ? (include_only_created_ok(e.tree.nodes[stale], f, now) ? 1 : 0) : -1,
                   include_only_created_ok(unknown, f, now) ? 1 : 0));
    }

    // ---- optical media size: whole 2048-byte sectors ----------------------
    {
        const uint64_t mib = 1024ull * 1024ull;
        const bool ok = optical_size(0) == 0 &&
                        optical_size(1) == 2048 &&
                        optical_size(2047) == 2048 &&
                        optical_size(2048) == 2048 &&
                        optical_size(2049) == 4096 &&
                        optical_size(4097) == 6144 &&
                        optical_size(10 * mib) == 10 * mib &&
                        optical_size(10 * mib + 1) == 10 * mib + 2048 &&
                        optical_size(UINT64_MAX) == UINT64_MAX;   // saturates
        Node n;
        n.size = 3000;
        const bool node_ok = optical_size_of(n) == 4096;
        rep.add(ok && node_ok, "node/optical-size-rounding",
                tf("1=%llu 2049=%llu 4097=%llu node3000=%llu",
                   (unsigned long long)optical_size(1),
                   (unsigned long long)optical_size(2049),
                   (unsigned long long)optical_size(4097),
                   (unsigned long long)optical_size_of(n)));
    }

    // ---- named non-resident $DATA on the REAL on-disk layout ---------------
    // The attribute name sits AFTER the fixed non-resident fields (name_offset
    // 0x40, or 0x48 when compressed_size is present), never between the header
    // and them. Reading the tail at the end of the name lands on the runlist
    // and turns bytes there into 64-bit size fields - the defect that fed
    // impossible sizes into the plausibility guard and aborted the attribute
    // walk on files with an alternate data stream or a WOF payload.
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x2000, "named.bin", 1);
        off += put_data_nonres(rec, off, nullptr, 0x1000, 0x2000, 0, 0, false);
        off += put_data_nonres(rec, off, "Zone.Identifier", 0x200, 0x1000, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "named.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x1000 &&
                        e.tree.nodes[id].alloc == 0x3000 &&
                        e.tree.nodes[id].ads_bytes == 0x200 &&
                        e.tree.nodes[id].ads_streams == 1 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/named-nonresident-real-layout",
                id >= 0 ? tf("size=%llu alloc=%llu ads=%llu errors=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc,
                             (unsigned long long)e.tree.nodes[id].ads_bytes,
                             (unsigned long long)e.st.errors.load())
                        : "node missing");
    }

    // ---- 64-bit sizes: a file and a named stream both above 4 GiB ----------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "huge.bin", 1);
        const uint64_t base_sz = 0x180000000ull;   // 6 GiB
        const uint64_t ads_sz  = 0x140000000ull;   // 5 GiB
        off += put_data_nonres(rec, off, nullptr, base_sz, base_sz, 0, 0, false);
        off += put_data_nonres(rec, off, "HugeStream", ads_sz, ads_sz, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "huge.bin");
        const uint64_t want = base_sz + ads_sz;
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == base_sz &&
                        e.tree.nodes[id].alloc == want &&
                        e.tree.nodes[id].ads_bytes == ads_sz &&
                        e.tree.nodes[id].ads_streams == 1 &&
                        e.st.bytes.load() == base_sz &&
                        e.st.files.load() == 1 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/size-fields-over-4gib",
                id >= 0 ? tf("size=%llu ads=%llu errors=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].ads_bytes,
                             (unsigned long long)e.st.errors.load())
                        : "node missing");
    }

    // ---- zero-length file: resident $DATA with value_len 0 -----------------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0, 0, "empty.txt", 1);
        off += put_data_resident(rec, off, 0);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "empty.txt");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0 &&
                        e.tree.nodes[id].alloc == 0 &&
                        e.st.files.load() == 1 &&
                        e.st.bytes.load() == 0 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/zero-length-file",
                id >= 0 ? tf("size=%llu alloc=%llu files=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc,
                             (unsigned long long)e.st.files.load())
                        : "node missing");
    }

    // ---- impossible size: clamped, counted as an error, never summed ------
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x1000, "impossible.bin", 1);
        const uint64_t bad = 0xFFFFFFFFFF000000ull;   // > 256 TiB
        off += put_data_nonres(rec, off, nullptr, bad, bad, 0, 0, false);
        finish_record(rec, 0x38, off);
        process_record(e.c, rec);
        const int id = find_node(e.tree, "impossible.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0 &&
                        e.tree.nodes[id].alloc == 0 &&
                        e.st.bytes.load() == 0 &&
                        e.st.files.load() == 1 &&
                        e.st.errors.load() == 1;
        rep.add(ok, "mft/impossible-size-clamped-counted",
                id >= 0 ? tf("size=%llu errors=%llu files=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.st.errors.load(),
                             (unsigned long long)e.st.files.load())
                        : "node missing");
    }

    // ---- corrupt record: failed update-sequence check drops it, counts error -
    {
        test_env e;
        uint8_t rec[1024];
        seal_record(rec, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(rec, off, 5, 0x1000, 0x1000, "corrupt.bin", 1);
        off += put_data_resident(rec, off, 4);
        finish_record(rec, 0x38, off);
        tput16(rec + 1022, 0xBAD0);               // corrupt second sector tail
        process_record(e.c, rec);
        const bool ok = find_node(e.tree, "corrupt.bin") < 0 &&
                        e.st.files.load() == 0 &&
                        e.st.bytes.load() == 0 &&
                        e.st.errors.load() == 1;
        rep.add(ok, "mft/corrupt-fixup-dropped-counted",
                tf("errors=%llu files=%llu",
                   (unsigned long long)e.st.errors.load(),
                   (unsigned long long)e.st.files.load()));
    }

    // ---- extension record carrying a base's only FILE_NAME (arrives late) --
    {
        test_env e;
        uint8_t dummy[1024];
        seal_record(dummy, 1024, 512);
        tput16(dummy + 0x16, 0);                 // record 0: deleted placeholder
        process_record(e.c, dummy);

        uint8_t base[1024];
        seal_record(base, 1024, 512);
        finish_record(base, 0x38, 0x38);         // record 1: no FILE_NAME at all
        process_record(e.c, base);               // deferred, not dropped yet

        const bool pending_ok = e.st.files.load() == 0 && e.st.errors.load() == 0 &&
                                find_node(e.tree, "onlyext.bin") < 0;

        uint8_t ext[1024];
        seal_record(ext, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(ext, off, 5, 0x1000, 0x2000, "onlyext.bin", 1);
        off += put_data_nonres(ext, off, nullptr, 0x500000, 0x600000, 0, 0, false);
        tput64(ext + 0x20, 1);                   // base is record 1
        finish_record(ext, 0x38, off);
        process_record(e.c, ext);                // parked
        merge_late_extensions(e.c);

        const int id = find_node(e.tree, "onlyext.bin");
        const bool ok = pending_ok && id >= 0 &&
                        e.tree.nodes[id].size == 0x500000 &&
                        e.tree.nodes[id].alloc == 0x600000 &&
                        e.st.files.load() == 1 &&
                        e.st.bytes.load() == 0x500000 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/extension-late-name-only-base",
                id >= 0 ? tf("size=%llu files=%llu errors=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.st.files.load(),
                             (unsigned long long)e.st.errors.load())
                        : tf("node missing files=%llu errors=%llu",
                             (unsigned long long)e.st.files.load(),
                             (unsigned long long)e.st.errors.load()));
    }

    // ---- extension record delivering a named $DATA stream late ------------
    {
        test_env e;
        uint8_t dummy[1024];
        seal_record(dummy, 1024, 512);
        tput16(dummy + 0x16, 0);
        process_record(e.c, dummy);

        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(base, off, 5, 0x1000, 0x1000, "lateads.bin", 1);
        off += put_data_nonres(base, off, nullptr, 0x1000, 0x1000, 0, 0, false);
        finish_record(base, 0x38, off);
        process_record(e.c, base);               // record 1, node emitted

        uint8_t ext[1024];
        seal_record(ext, 1024, 512);
        uint32_t eo = 0x38;
        eo += put_data_nonres(ext, eo, "Zone.Identifier", 0x200, 0x1000, 0, 0, false);
        tput64(ext + 0x20, 1);
        finish_record(ext, 0x38, eo);
        process_record(e.c, ext);
        merge_late_extensions(e.c);

        const int id = find_node(e.tree, "lateads.bin");
        const bool ok = id >= 0 &&
                        e.tree.nodes[id].size == 0x1000 &&
                        e.tree.nodes[id].alloc == 0x2000 &&
                        e.tree.nodes[id].ads_bytes == 0x200 &&
                        e.tree.nodes[id].ads_streams == 1 &&
                        e.st.bytes.load() == 0x1000 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/extension-late-named-stream",
                id >= 0 ? tf("size=%llu alloc=%llu ads=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc,
                             (unsigned long long)e.tree.nodes[id].ads_bytes)
                        : "node missing");
    }

    // ---- base's only $DATA part is a continuation; first part arrives late -
    {
        test_env e;
        uint8_t dummy[1024];
        seal_record(dummy, 1024, 512);
        tput16(dummy + 0x16, 0);
        process_record(e.c, dummy);

        uint8_t base[1024];
        seal_record(base, 1024, 512);
        uint32_t off = 0x38;
        off += put_file_name(base, off, 5, 0x1000, 0x2000, "splitcont.bin", 1);
        const uint64_t stale = 0xFFFFFFFFFF000000ull;
        const uint32_t d = put_data_nonres(base, off, nullptr, stale, stale, 0, 0, false);
        tput64(base + off + 0x10, 4);            // lowest_vcn = 4: continuation
        off += d;
        finish_record(base, 0x38, off);
        process_record(e.c, base);               // record 1: emitted from FILE_NAME
        const bool before_ok = e.st.errors.load() == 0 && e.st.bytes.load() == 0x1000 &&
                               find_node(e.tree, "splitcont.bin") >= 0;

        uint8_t ext[1024];
        seal_record(ext, 1024, 512);
        uint32_t eo = 0x38;
        eo += put_data_nonres(ext, eo, nullptr, 0x700000, 0x800000, 0, 0, false);
        tput64(ext + 0x20, 1);
        finish_record(ext, 0x38, eo);
        process_record(e.c, ext);
        merge_late_extensions(e.c);

        const int id = find_node(e.tree, "splitcont.bin");
        const bool ok = before_ok && id >= 0 &&
                        e.tree.nodes[id].size == 0x700000 &&
                        e.tree.nodes[id].alloc == 0x800000 &&
                        e.tree.nodes[id].slack == 0x100000 &&
                        e.st.bytes.load() == 0x700000 &&
                        e.st.errors.load() == 0;
        rep.add(ok, "mft/extension-late-data-replaces-fallback",
                id >= 0 ? tf("size=%llu alloc=%llu bytes=%llu errors=%llu",
                             (unsigned long long)e.tree.nodes[id].size,
                             (unsigned long long)e.tree.nodes[id].alloc,
                             (unsigned long long)e.st.bytes.load(),
                             (unsigned long long)e.st.errors.load())
                        : "node missing");
    }

    report = rep.out;
    return rep.all;
}

} // namespace volundex

// ===========================================================================
// ntfs_self_test
// ===========================================================================
namespace ntfs {
namespace {

std::string tf(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return std::string(buf);
}

void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

void put32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

void put64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
}

struct reporter {
    std::string out;
    bool all = true;
    void add(bool ok, const char* name, const std::string& detail) {
        out += ok ? "PASS " : "FAIL ";
        out += name;
        if (!detail.empty()) {
            out += ' ';
            out += detail;
        }
        out += '\n';
        if (!ok) all = false;
    }
};

// Collect every run of a synthetic runlist. Returns false if the list reported
// an error; the caller compares the recorded runs, total and error code.
bool collect_runs(const uint8_t* data, uint32_t len, run* out, size_t cap, size_t& n,
                  uint64_t& total, uint32_t& errcode) {
    runlist_iter it;
    runlist_init(&it, data, len);
    n = 0;
    run r{};
    while (runlist_next(&it, &r)) {
        if (n < cap) out[n] = r;
        ++n;
    }
    total = it.total_clusters;
    errcode = it.error;
    return it.error == kRunOk;
}

} // namespace

bool ntfs_self_test(std::string& report) {
    reporter rep;

    // ---------------------------------------------------------- runlist cases
    {
        // 0x11 -> 1 byte length, 1 byte LCN delta
        //   0x20 clusters @ 0x40
        //   0x01 -> 1 byte length, no LCN bytes = sparse hole of 0x10
        //   0x08 clusters, delta 0xF0 = -16 -> lcn 0x30
        const uint8_t rl[] = {0x11, 0x20, 0x40, 0x01, 0x10, 0x11, 0x08, 0xF0, 0x00};
        run runs[8]{};
        size_t n = 0;
        uint64_t total = 0;
        uint32_t ec = 0;
        bool ok = collect_runs(rl, (uint32_t)sizeof rl, runs, 8, n, total, ec);
        ok = ok && n == 3 && runs[0].lcn == 0x40 && runs[0].clusters == 0x20 &&
             !runs[0].sparse && runs[1].sparse && runs[1].lcn == -1 &&
             runs[1].clusters == 0x10 && runs[2].lcn == 0x30 && runs[2].clusters == 0x08 &&
             total == 0x38;
        rep.add(ok, "runlist/sparse-and-negative-delta",
                tf("runs=%llu total=%llu err=%u", (unsigned long long)n,
                   (unsigned long long)total, (unsigned)ec));
    }
    {
        // 0x33 -> 3 byte length, 3 byte LCN delta (both fields wider than 8 bit)
        const uint8_t rl[] = {0x11, 0x04, 0x10,
                              0x33, 0x23, 0x01, 0x00, 0x34, 0x12, 0x00,
                              0x00};
        run runs[8]{};
        size_t n = 0;
        uint64_t total = 0;
        uint32_t ec = 0;
        bool ok = collect_runs(rl, (uint32_t)sizeof rl, runs, 8, n, total, ec);
        ok = ok && n == 2 && runs[0].lcn == 0x10 && runs[0].clusters == 4 &&
             runs[1].lcn == 0x1244 && runs[1].clusters == 0x123 && total == 0x127;
        rep.add(ok, "runlist/three-byte-fields",
                tf("lcn=%lld clusters=%llu total=%llu",
                   (long long)(n > 1 ? runs[1].lcn : -1),
                   (unsigned long long)(n > 1 ? runs[1].clusters : 0),
                   (unsigned long long)total));
    }
    {
        // Wide (2-byte) negative delta: 0x1000 then 0xFF00 = -256 -> 0x0F00.
        const uint8_t rl[] = {0x21, 0x02, 0x00, 0x10, 0x21, 0x02, 0x00, 0xFF, 0x00};
        run runs[8]{};
        size_t n = 0;
        uint64_t total = 0;
        uint32_t ec = 0;
        bool ok = collect_runs(rl, (uint32_t)sizeof rl, runs, 8, n, total, ec);
        ok = ok && n == 2 && runs[0].lcn == 0x1000 && runs[1].lcn == 0x0F00 &&
             runs[1].clusters == 2 && total == 4;
        rep.add(ok, "runlist/wide-negative-delta",
                tf("second lcn=%lld err=%u", (long long)(n > 1 ? runs[1].lcn : -1),
                   (unsigned)ec));
    }
    {
        // Truncated length field, and a list that ends without the 0x00 marker.
        const uint8_t short_rl[] = {0x11, 0x04};
        const uint8_t no_term[] = {0x11, 0x04, 0x10};
        run runs[8]{};
        size_t n = 0;
        uint64_t total = 0;
        uint32_t ec1 = 0;
        uint32_t ec2 = 0;
        (void)collect_runs(short_rl, (uint32_t)sizeof short_rl, runs, 8, n, total, ec1);
        (void)collect_runs(no_term, (uint32_t)sizeof no_term, runs, 8, n, total, ec2);
        const bool ok = ec1 == kRunTruncated && ec2 == kRunTruncated;
        rep.add(ok, "runlist/truncated-rejected",
                tf("codes=%u,%u", (unsigned)ec1, (unsigned)ec2));
    }

    // ------------------------------------------------------------- USA fixup
    {
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        rec[0] = 'F'; rec[1] = 'I'; rec[2] = 'L'; rec[3] = 'E';
        put16(rec + 0x04, 0x30);   // usa_offset
        put16(rec + 0x06, 3);      // usa_count = 1 + 2 sectors
        put16(rec + 0x30, 0x1234); // update sequence number
        put16(rec + 0x32, 0xAAAA);
        put16(rec + 0x34, 0xBBBB);
        put16(rec + 512 - 2, 0x1234);
        put16(rec + 1024 - 2, 0x1234);
        const bool fixed = apply_fixup(rec, 1024);
        const bool restored = rd16(rec + 510) == 0xAAAA && rd16(rec + 1022) == 0xBBBB;
        rep.add(fixed && restored, "fixup/restore-two-sectors",
                tf("ok=%d tail0=0x%04X tail1=0x%04X", fixed ? 1 : 0,
                   (unsigned)rd16(rec + 510), (unsigned)rd16(rec + 1022)));
    }
    {
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        rec[0] = 'F'; rec[1] = 'I'; rec[2] = 'L'; rec[3] = 'E';
        put16(rec + 0x04, 0x30);
        put16(rec + 0x06, 3);
        put16(rec + 0x30, 0x1234);
        put16(rec + 0x32, 0xAAAA);
        put16(rec + 0x34, 0xBBBB);
        put16(rec + 512 - 2, 0x1234);
        put16(rec + 1024 - 2, 0x9999);   // corrupted sector tail
        const bool rejected = !apply_fixup(rec, 1024);
        const bool untouched = rd16(rec + 510) == 0x1234;
        rep.add(rejected && untouched, "fixup/corrupted-sector-rejected",
                tf("rejected=%d untouched=%d", rejected ? 1 : 0, untouched ? 1 : 0));
    }
    {
        uint8_t rec[512];
        std::memset(rec, 0, sizeof rec);
        put16(rec + 0x04, 0x30);
        put16(rec + 0x06, 1);            // USA with only the USN: invalid
        rep.add(!apply_fixup(rec, 512), "fixup/usa-count-rejected", "count=1");
    }
    {
        // M5: a 4096-byte record with usa_count 9 - eight 512-byte fixup
        // strides. Deriving the stride from bytes_per_sector (4096 on a 4Kn
        // volume) fixed only the last tail and left the rest as USN.
        uint8_t rec[4096];
        std::memset(rec, 0, sizeof rec);
        rec[0] = 'F'; rec[1] = 'I'; rec[2] = 'L'; rec[3] = 'E';
        put16(rec + 0x04, 0x30);
        put16(rec + 0x06, 9);
        put16(rec + 0x30, 0xBEEF);
        for (uint32_t i = 1; i <= 8; ++i)
            put16(rec + 0x30 + i * 2, (uint16_t)(0x7000 + i));  // saved tails
        for (uint32_t i = 1; i <= 8; ++i)
            put16(rec + i * 512 - 2, 0xBEEF);
        const bool ok = apply_fixup(rec, 4096) &&
                        rd16(rec + 510) == 0x7001 &&
                        rd16(rec + 1022) == 0x7002 &&
                        rd16(rec + 2046) == 0x7004 &&
                        rd16(rec + 4094) == 0x7008;
        rep.add(ok, "fixup/4kn-stride-eight-tails",
                tf("tail510=0x%04X tail2046=0x%04X tail4094=0x%04X",
                   (unsigned)rd16(rec + 510), (unsigned)rd16(rec + 2046),
                   (unsigned)rd16(rec + 4094)));
    }

    // ------------------------------------------------ attribute walk (record)
    {
        uint8_t rec[1024];
        std::memset(rec, 0, sizeof rec);
        rec[0] = 'F'; rec[1] = 'I'; rec[2] = 'L'; rec[3] = 'E';
        put16(rec + 0x14, 0x38);          // attrs_offset
        put32(rec + 0x18, 0xE4);          // bytes_in_use

        // ---- resident $STANDARD_INFORMATION at 0x38, length 0x60
        uint8_t* a0 = rec + 0x38;
        put32(a0 + 0x00, kAttrStandardInformation);
        put32(a0 + 0x04, 0x60);
        a0[0x08] = 0;                     // resident
        put32(a0 + 0x10, 0x48);           // value_length
        put16(a0 + 0x14, 0x18);           // value_offset
        const uint64_t ft = 116444736000000000ull + 1700000000ull * 10000000ull;
        put64(a0 + 0x18 + 0x08, ft);      // mtime inside the value (value+8)
        put32(a0 + 0x18 + 0x20, 0x26);    // FILE_ATTRIBUTE_HIDDEN|SYSTEM|ARCHIVE

        // ---- non-resident $DATA at 0x98, length 0x48
        uint8_t* a1 = rec + 0x98;
        put32(a1 + 0x00, kAttrData);
        put32(a1 + 0x04, 0x48);
        a1[0x08] = 1;                     // non-resident
        put16(a1 + 0x10, 0);              // lowest_vcn
        put16(a1 + 0x18, 3);              // highest_vcn (only low word matters here)
        put32(a1 + 0x18, 3);
        put16(a1 + 0x20, 0x40);           // runlist_offset
        put64(a1 + 0x28, 0x1000);         // allocated_size
        put64(a1 + 0x30, 0x2000);         // data_size
        put64(a1 + 0x38, 0x2000);         // initialized_size
        put16(a1 + 0x0C, kAttrFlagSparse);
        put16(a1 + 0x40, 0x0000);
        const uint8_t rl[] = {0x11, 0x04, 0x10, 0x00};
        std::memcpy(a1 + 0x40, rl, sizeof rl);

        // ---- end marker
        put32(rec + 0xE0, kAttrEnd);

        attr_iter it;
        attr_iter_init(&it, rec, 0xE4, 0x38);
        attr_view a{};
        const bool got0 = attr_iter_next(&it, &a);
        const bool a0_ok = got0 && a.type == kAttrStandardInformation && !a.non_resident &&
                           a.value_len == 0x48 && a.value_off == 0x18 && a.offset == 0x38;
        int64_t mt = 0;
        if (a0_ok) {
            uint64_t raw = 0;
            std::memcpy(&raw, rec + a.offset + a.value_off + 0x08, 8);
            mt = filetime_to_unix(raw);
        }
        const bool got1 = attr_iter_next(&it, &a);
        const bool a1_ok = got1 && a.type == kAttrData && a.non_resident &&
                           a.alloc_size == 0x1000 && a.data_size == 0x2000 &&
                           a.runlist_off == 0x40 && a.runlist_len == 8 && a.offset == 0x98;
        run runs[4]{};
        size_t nruns = 0;
        uint64_t total = 0;
        uint32_t ec = 0;
        bool rl_ok = false;
        if (a1_ok) {
            rl_ok = collect_runs(rec + a.offset + a.runlist_off, a.runlist_len,
                                 runs, 4, nruns, total, ec) &&
                    nruns == 1 && runs[0].lcn == 0x10 && runs[0].clusters == 4;
        }
        const bool end_ok = !attr_iter_next(&it, &a) && !it.malformed;
        rep.add(a0_ok && mt == 1700000000 && a1_ok && rl_ok && end_ok,
                "attrs/resident-and-nonresident",
                tf("si=%d mtime=%lld data=%d runlist=%d end=%d",
                   a0_ok ? 1 : 0, (long long)mt, a1_ok ? 1 : 0, rl_ok ? 1 : 0,
                   end_ok ? 1 : 0));
    }
    {
        // An attribute whose length runs past bytes_in_use must be refused.
        uint8_t rec[512];
        std::memset(rec, 0, sizeof rec);
        put32(rec + 0x38, kAttrStandardInformation);
        put32(rec + 0x3C, 0x400);
        attr_iter it;
        attr_iter_init(&it, rec, 0x100, 0x38);
        attr_view a{};
        const bool refused = !attr_iter_next(&it, &a) && it.malformed;
        rep.add(refused, "attrs/overrun-rejected", it.malformed ? "malformed=1" : "malformed=0");
    }
    {
        // Names are 16-bit characters: one at an odd offset is damage.
        uint8_t rec[512];
        std::memset(rec, 0, sizeof rec);
        put32(rec + 0x38, kAttrData);
        put32(rec + 0x3C, 0x28);
        rec[0x38 + 0x09] = 2;              // two characters
        put16(rec + 0x38 + 0x0A, 0x19);
        put16(rec + 0x38 + 0x14, 0x20);
        attr_iter it;
        attr_iter_init(&it, rec, 0x100, 0x38);
        attr_view a{};
        const bool odd = !attr_iter_next(&it, &a) && it.malformed;
        put16(rec + 0x38 + 0x0A, 0x18);
        attr_iter_init(&it, rec, 0x100, 0x38);
        const bool even = attr_iter_next(&it, &a) && a.name_len == 2;
        rep.add(odd && even, "attrs/odd-name-offset-rejected", odd ? "malformed=1" : "malformed=0");
    }
    {
        // Resident value_length larger than the attribute is corruption too.
        uint8_t rec[512];
        std::memset(rec, 0, sizeof rec);
        put32(rec + 0x38, kAttrData);
        put32(rec + 0x3C, 0x28);   // attribute length
        rec[0x38 + 0x08] = 0;      // resident
        put32(rec + 0x38 + 0x10, 0x1000);  // value_length > length
        put16(rec + 0x38 + 0x14, 0x18);
        attr_iter it;
        attr_iter_init(&it, rec, 0x100, 0x38);
        attr_view a{};
        const bool refused = !attr_iter_next(&it, &a) && it.malformed;
        rep.add(refused, "attrs/resident-overflow-rejected",
                it.malformed ? "malformed=1" : "malformed=0");
    }
    {
        // Non-resident NAMED attribute on the real layout: the name sits at
        // 0x40 (after the fixed non-resident fields), the runlist follows the
        // name. The size fields are at 0x28/0x30 regardless of the name and
        // carry 64-bit values above 4 GiB.
        uint8_t rec[512];
        std::memset(rec, 0, sizeof rec);
        put16(rec + 0x14, 0x38);
        put32(rec + 0x18, 0xA4);
        uint8_t* a = rec + 0x38;
        put32(a + 0x00, kAttrData);
        put32(a + 0x04, 0x68);
        a[0x08] = 1;                      // non-resident
        a[0x09] = 15;                     // name length
        put16(a + 0x0A, 0x40);            // name offset after fixed fields
        put16(a + 0x0C, 0);
        put64(a + 0x10, 0);               // lowest_vcn
        put64(a + 0x18, 3);               // highest_vcn
        put16(a + 0x20, 0x60);            // mapping pairs offset
        put64(a + 0x28, 0x300000000ull);  // allocated_size  (12 GiB)
        put64(a + 0x30, 0x280000000ull);  // data_size       (10 GiB)
        put64(a + 0x38, 0x280000000ull);  // initialized_size
        static const char nm[] = "Zone.Identifier";
        for (int i = 0; i < 15; ++i) {
            a[0x40 + 2 * i] = (uint8_t)nm[i];
            a[0x40 + 2 * i + 1] = 0;
        }
        a[0x60] = 0x11; a[0x61] = 0x04; a[0x62] = 0x10; a[0x63] = 0x00;
        put32(rec + 0xA0, kAttrEnd);
        attr_iter it;
        attr_iter_init(&it, rec, 0xA4, 0x38);
        attr_view v{};
        const bool got = attr_iter_next(&it, &v);
        const bool ok = got && v.type == kAttrData && v.non_resident != 0 &&
                        v.name_len == 15 && v.name_off == 0x40 &&
                        v.lowest_vcn == 0 && v.highest_vcn == 3 &&
                        v.alloc_size == 0x300000000ull &&
                        v.data_size == 0x280000000ull &&
                        v.runlist_off == 0x60 && v.runlist_len == 8 &&
                        v.compressed_size == 0 && !it.malformed;
        const bool end_ok = !attr_iter_next(&it, &v) && !it.malformed;
        rep.add(ok && end_ok, "attrs/named-nonresident-fixed-offsets",
                tf("alloc=%llu data=%llu runlist=%u end=%d",
                   (unsigned long long)v.alloc_size,
                   (unsigned long long)v.data_size,
                   (unsigned)v.runlist_off, end_ok ? 1 : 0));
    }

    // ------------------------------------------------------------- FILETIME
    {
        const int64_t epoch = filetime_to_unix(116444736000000000ull);
        const int64_t y2023 = filetime_to_unix(116444736000000000ull + 1700000000ull * 10000000ull);
        const int64_t pre = filetime_to_unix(116444736000000000ull - 86400ull * 10000000ull);
        const bool ok = epoch == 0 && y2023 == 1700000000 && pre == -86400 &&
                        filetime_to_unix(0) == 0;
        rep.add(ok, "time/filetime-to-unix",
                tf("epoch=%lld y2023=%lld pre1970=%lld",
                   (long long)epoch, (long long)y2023, (long long)pre));
    }

    // --------------------------------------------------- M4 truncation guards
    {
        // M4: a split $MFT - record 0's runlist maps only the first part
        // (1 GiB of a 2 GiB table at 4 KiB clusters), the rest lives in
        // $ATTRIBUTE_LIST extension records. The coverage shortfall is what
        // detects it; a whole-table runlist must pass.
        const bool whole = mft_extents_cover(524288, 4096, 2147483648ull);
        const bool split = !mft_extents_cover(262144, 4096, 2147483648ull);
        rep.add(whole && split, "mft/split-mft-extents-detected",
                tf("whole=%d split=%d", whole ? 1 : 0, split ? 1 : 0));
    }
    {
        // The cap counts as truncation only when records remain unread.
        constexpr uint64_t cap = 64ull * 1024ull * 1024ull;
        const bool over = mft_scan_truncated(cap, 1024, cap * 1024 + 1024, cap);
        const bool exact = !mft_scan_truncated(cap, 1024, cap * 1024, cap);
        const bool below = !mft_scan_truncated(100, 1024, 1ull << 40, cap);
        rep.add(over && exact && below, "mft/cap-truncation-detected",
                tf("over=%d exact=%d below=%d", over ? 1 : 0, exact ? 1 : 0,
                   below ? 1 : 0));
    }
    {
        const bool full = mft_extents_cover(1000, 4096, 4096ull * 1000) &&
                          mft_extents_cover(1001, 4096, 4096ull * 1000);
        const bool short_by_one = !mft_extents_cover(999, 4096, 4096ull * 1000);
        const bool junk = !mft_extents_cover(0, 0, 1);
        rep.add(full && short_by_one && junk, "mft/extents-coverage-check",
                tf("full=%d short=%d junk=%d", full ? 1 : 0,
                   short_by_one ? 1 : 0, junk ? 1 : 0));
    }

    report = rep.out;

    // M2/M3/M7: end-to-end record parser tests on synthetic records.
    std::string rec_report;
    const bool rec_ok = volundex::mft_record_selftest(rec_report);
    rep.out += rec_report;
    rep.all = rep.all && rec_ok;

    report = rep.out;
    return rep.all;
}

} // namespace ntfs
