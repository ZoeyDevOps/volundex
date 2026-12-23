// Volundex - tree arena, utilities and analytics
// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include "query.h"
#include <windows.h>
#include <winioctl.h>   // FSCTL_SET_SPARSE: the sparse-file read-bound selftest
#include <aclapi.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwctype>
#include <map>
#include <unordered_map>
#include <unordered_set>

namespace volundex {

// ------------------------------------------------------------------ encoding
std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

// ------------------------------------------------------------------ the tree
void Tree::clear() {
    nodes.clear();
    links.clear();
    names.clear();
    names.reserve(1 << 16);
    nodes.reserve(1 << 16);
    nodes.emplace_back();      // id 0 = root
    root = 0;
}

uint32_t Tree::add_node(uint32_t parent, const wchar_t* name, size_t len, uint16_t flags) {
    if (nodes.empty()) clear();
    if (parent >= nodes.size()) parent = root;
    Node n;
    n.parent = parent;
    n.name_off = (uint32_t)names.size();
    n.name_len = (uint32_t)len;
    n.flags = flags;
    n.depth = (uint16_t)std::min<unsigned>(65535u, (unsigned)nodes[parent].depth + 1);
    if (len) names.append(name, len);
    nodes.push_back(n);
    return (uint32_t)nodes.size() - 1;
}

std::wstring Tree::name_of(uint32_t id) const {
    if (id >= nodes.size()) return {};
    const Node& n = nodes[id];
    if (n.name_off > names.size() || n.name_len > names.size() - n.name_off) return {};
    return names.substr(n.name_off, n.name_len);
}

std::string Tree::utf8_name(uint32_t id) const { return wide_to_utf8(name_of(id)); }

// Root-first name walk into a caller-owned buffer. Every name offset is
// bounds-checked against the blob, so a damaged arena yields a short path
// instead of reading past it. Shared by path_of() and the hardlink owner choice
// so both see exactly the same text for a node. The chain cannot outgrow the
// node count; that bound (not a fixed depth) is what stops a damaged parent
// cycle from looping forever while still giving every legitimate depth - up to
// the walker's 4096-level cap - its full path.
bool Tree::multi_root() const {
    constexpr size_t len = sizeof kMultiRoot / sizeof kMultiRoot[0] - 1;
    if (root >= nodes.size()) return false;
    const Node& r = nodes[root];
    return r.name_len == len && r.name_off <= names.size() && len <= names.size() - r.name_off &&
           names.compare(r.name_off, len, kMultiRoot) == 0;
}

static void path_w(const Tree& t, uint32_t id, std::wstring& out) {
    out.clear();
    if (id >= t.nodes.size()) return;
    std::vector<uint32_t> chain;
    chain.reserve(32);
    for (uint32_t c = id; c != Node::kNoNode && c < t.nodes.size() && chain.size() < t.nodes.size();
         c = t.nodes[c].parent) {
        chain.push_back(c);
        if (c == t.root) break;
    }
    for (size_t i = chain.size(); i-- > 0;) {
        // The joining root is not part of a path: "(multi)\\C:\\a" opens nothing.
        if (i != 0 && chain[i] == t.root && t.multi_root()) continue;
        const Node& n = t.nodes[chain[i]];
        if (n.name_off <= t.names.size() && n.name_len <= t.names.size() - n.name_off)
            out.append(t.names, n.name_off, n.name_len);
        if (i != 0 && !out.empty()) {
            wchar_t last = out.back();
            if (!VOLUNDEX_IS_SEP(last)) out.push_back(VOLUNDEX_WSEP);
        }
    }
}

std::string Tree::path_of(uint32_t id) const {
    std::wstring w;
    path_w(*this, id, w);
    return wide_to_utf8(w);
}

// Children are linked in reverse discovery order (cheap O(1) prepend); queries
// sort anyway. Aggregation relies on the invariant parent_index < child_index,
// which holds because add_node always receives an already-existing parent.
void Tree::aggregate() {
    const uint32_t n = (uint32_t)nodes.size();
    for (uint32_t i = 0; i < n; ++i) {
        Node& c = nodes[i];
        c.next_sib = c.prev_sib = Node::kNoNode;
        c.first_child = Node::kNoNode;
        // A folder keeps its own date in mtime; what is in it goes to newest.
        c.newest = c.is_dir() || c.mtime <= 0 ? 0u
                                              : (uint32_t)std::min<int64_t>(c.mtime, UINT32_MAX);
    }
    for (uint32_t i = 1; i < n; ++i) {
        uint32_t p = nodes[i].parent;
        if (p >= n || p == i) { nodes[i].parent = root; p = root; }
        uint32_t old = nodes[p].first_child;
        nodes[i].next_sib = old;
        nodes[i].prev_sib = Node::kNoNode;
        if (old != Node::kNoNode) nodes[old].prev_sib = i;
        nodes[p].first_child = i;
    }
    // Reset rollups, then accumulate deepest-first.
    for (uint32_t i = 1; i < n; ++i) {
        Node& c = nodes[i];
        c.dirs = 0;
        if (c.is_dir()) {
            c.files = 0;
            c.size = 0;
            c.alloc = 0;
        } else if (c.flags & NF_HARDLINK) {
            // A second name for an inode that is already in the tree. It is not
            // another file and it owns no bytes, so it must contribute to no
            // rollup: that is what makes tree.files agree with ScanStats.files,
            // which counts inodes. Zeroing here (rather than trusting the
            // scanner) keeps the invariant true for snapshots written before
            // this rule existed, and for engines that flag links but keep a
            // stale FILE_NAME size on them.
            c.files = 0;
            c.size = 0;
            c.alloc = 0;
        } else {
            c.files = 1;
        }
    }
    for (uint32_t i = n; i-- > 1;) {
        Node& c = nodes[i];
        Node& p = nodes[c.parent];
        // Sparse files can say they are millions of terabytes. A total stops at
        // the largest number, so that it is never smaller than one of its parts.
        p.size = c.size > UINT64_MAX - p.size ? UINT64_MAX : p.size + c.size;
        p.alloc = c.alloc > UINT64_MAX - p.alloc ? UINT64_MAX : p.alloc + c.alloc;
        p.files += c.files;
        p.dirs += c.dirs + (c.is_dir() ? 1u : 0u);
        if (c.newest > p.newest) p.newest = c.newest;
    }
}

// -------------------------------------------------- hardlink attribution rule
// Which name of a multi-name inode owns the inode's bytes.
//
// Naming one owner is what stops hardlinks from inflating a directory total, but
// *which* name was named used to be "whichever worker saw the inode first", so
// the same tree attributed the same bytes to different directories on different
// runs (WinSxS moved by 100-200 MB between identical scans, and a
// weekly diff reported growth that never happened). The rule below is a function
// of the names alone - the lexicographically smallest full path - so it cannot
// depend on the thread schedule.
//
// Comparison is ordinal wchar_t order over the path text produced by path_w(),
// root segment first: no locale, no case folding, no normalisation, so the answer
// is the same on every machine and every run. Node id only breaks a tie, which
// needs two names of one inode to produce identical path text.
uint32_t hardlink_owner(const Tree& t, const std::vector<uint32_t>& names) {
    uint32_t best = Node::kNoNode;
    std::wstring best_path, p;
    for (uint32_t id : names) {
        if (id >= t.nodes.size()) continue;
        if (best == Node::kNoNode) {
            best = id;
            path_w(t, id, best_path);
            continue;
        }
        path_w(t, id, p);
        if (p < best_path || (p == best_path && id < best)) {
            best = id;
            best_path.swap(p);
        }
    }
    return best;
}

// ------------------------------------------------------------------ analytics
// ---------------------------------------------------------------- extensions
// Extension of one name, read in place from the interned UTF-16 blob. Only the
// suffix is ever converted, and the answer lands in a caller-owned buffer so a
// full-tree sweep allocates nothing per node; the old path converted the whole
// name to UTF-8 first, which is what made /extensions cost 131 ms.
//
// Rules are unchanged from the UTF-8 original: no dot, a leading dot
// (".gitignore"), a trailing dot, a dot that follows a path separator, or a
// suffix longer than 12 UTF-8 bytes all mean "(none)". The dot is kept and
// letters are lowered. Lowering stays byte-wise for non-ASCII suffixes, exactly
// like the original (tolower on bytes >= 0x80 is a no-op in the C locale this
// process never leaves), so identical names still produce identical groups.
static void ext_of_blob(const wchar_t* nm, size_t len, std::string& out) {
    constexpr size_t kNone = static_cast<size_t>(-1);
    out.clear();
    // Scan backwards: the last dot decides, and a separator *after* that dot
    // rejects the name. Both facts are settled within the first few characters
    // instead of walking the whole name as the UTF-8 version had to.
    size_t dot = kNone;
    bool sep_after = false;
    for (size_t i = len; i-- > 0;) {
        const wchar_t c = nm[i];
        if (c == L'.') { dot = i; break; }
        if (VOLUNDEX_IS_SEP(c)) { sep_after = true; break; }
    }
    if (dot == kNone || dot == 0 || dot + 1 >= len || sep_after) {
        out.append("(none)");
        return;
    }
    // Fold and copy in one pass. A suffix outside ASCII takes the same byte-wise
    // path as before; the overwhelmingly common ASCII case never leaves UTF-16.
    out.reserve(std::min<size_t>(len - dot, 12));
    for (size_t i = dot; i < len; ++i) {
        wchar_t c = nm[i];
        if (c >= 0x80) {
            // Each UTF-16 unit is at least one UTF-8 byte, so anything past the
            // 12-byte cap can be rejected before converting.
            if (i - dot >= 12) { out.assign("(none)"); return; }
            out = wide_to_utf8(std::wstring(nm + dot, len - dot));
            for (auto& ch : out) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            if (out.empty() || out.size() > 12) out.assign("(none)");
            return;
        }
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + (L'a' - L'A'));
        if (i - dot >= 12) { out.assign("(none)"); return; }
        out.push_back(static_cast<char>(c));
    }
}

// Same, for a node: the name offset is trusted only when it sits inside the
// blob, so a damaged arena degrades to "(none)" instead of reading past it.
static void ext_of_node(const Tree& t, const Node& n, std::string& out) {
    const size_t off = n.name_off, len = n.name_len;
    if (off <= t.names.size() && len <= t.names.size() - off)
        ext_of_blob(t.names.data() + off, len, out);
    else
        out.assign("(none)");
}

// Public wrapper for the query engine and the include-only filters (the same
// canonical extension text the /extensions view uses).
void node_extension(const Tree& t, uint32_t id, std::string& out) {
    if (id >= t.nodes.size()) { out.assign("(none)"); return; }
    ext_of_node(t, t.nodes[id], out);
}

std::vector<FileHit> largest_files(const Tree& t, size_t limit) {
    std::vector<FileHit> hits;
    const uint32_t total = (uint32_t)t.nodes.size();
    if (limit == 0 || total == 0) return hits;

    // Bounded selection: keep at most `limit` (size, id) candidates in a heap
    // whose front is the weakest survivor, so a node only displaces something
    // when it beats that one. O(n log k) compares over the arena and no string
    // construction at all until the survivors are known - the old code built a
    // path and an extension for every file in the tree (1.53 M of them here)
    // and then threw all but `limit` away.
    struct Cand { uint64_t size; uint32_t id; };
    auto better = [](const Cand& a, const Cand& b) {
        if (a.size != b.size) return a.size > b.size;   // larger file ranks first
        return a.id < b.id;                             // deterministic on ties
    };
    std::vector<Cand> heap;
    heap.reserve(std::min<size_t>(limit, total));
    for (uint32_t i = 0; i < total; ++i) {
        const Node& n = t.nodes[i];
        if (n.is_dir() || n.size == 0) continue;
        const Cand c{n.size, i};
        if (heap.size() < limit) {
            heap.push_back(c);
            std::push_heap(heap.begin(), heap.end(), better);
        } else if (better(c, heap.front())) {
            std::pop_heap(heap.begin(), heap.end(), better);
            heap.back() = c;
            std::push_heap(heap.begin(), heap.end(), better);
        }
    }

    // Materialise path/extension for the survivors only.
    hits.resize(heap.size());
    std::string ext;
    for (size_t k = 0; k < heap.size(); ++k) {
        const uint32_t id = heap[k].id;
        const Node& n = t.nodes[id];
        FileHit& h = hits[k];
        h.id = id; h.size = n.size; h.alloc = n.alloc; h.mtime = n.mtime;
        ext_of_node(t, n, ext);
        h.ext = ext;
        h.path = t.path_of(id);
    }
    // Largest first; equal sizes fall back to the path so the answer does not
    // depend on arena order.
    std::sort(hits.begin(), hits.end(), [](const FileHit& a, const FileHit& b) {
        if (a.size != b.size) return a.size > b.size;
        return a.path < b.path;
    });
    return hits;
}

std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> by_extension(const Tree& t, size_t limit) {
    std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> m;
    const uint32_t total = (uint32_t)t.nodes.size();
    // One reused key buffer, plus the last suffix seen: the walker emits a
    // directory's files as one run, so neighbouring names nearly always share an
    // extension and the hash lookup can be skipped for them. Pointer and
    // reference stability across rehashes is guaranteed for unordered_map, so
    // holding a bucket pointer is safe.
    std::string ext, last_ext;
    std::pair<uint64_t, uint64_t>* last_bucket = nullptr;
    for (uint32_t i = 0; i < total; ++i) {
        const Node& n = t.nodes[i];
        if (n.is_dir() || (n.flags & NF_HARDLINK)) continue;
        ext_of_node(t, n, ext);
        std::pair<uint64_t, uint64_t>* e;
        if (last_bucket && ext == last_ext) {
            e = last_bucket;
        } else {
            auto it = m.find(ext);
            if (it == m.end()) it = m.emplace(ext, std::pair<uint64_t, uint64_t>{0, 0}).first;
            e = &it->second;
            last_ext = ext;
            last_bucket = e;
        }
        e->first += n.size;
        e->second += 1;
    }
    std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> v(m.begin(), m.end());
    size_t k = std::min(limit, v.size());
    std::partial_sort(v.begin(), v.begin() + k, v.end(),
                      [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
    v.resize(k);
    return v;
}

std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> by_age(const Tree& t) {
    static const char* names[6] = {"< 30 days", "< 6 months", "< 1 year", "< 2 years", "< 5 years", "older"};
    static const int64_t days[6] = {30, 182, 365, 730, 1825, 0};
    std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> out;
    out.resize(6);
    for (int i = 0; i < 6; ++i) out[i].first = names[i];
    int64_t now = (int64_t)time(nullptr);
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        const Node& n = t.nodes[i];
        // Zero-byte files belong to an age band; a second name of a file does
        // not, or the bands add up to more files than the scan reports.
        if (n.is_dir() || (n.flags & NF_HARDLINK)) continue;
        const int64_t age = age_seconds(now, n.mtime);
        if (n.mtime <= 0) { out[5].second.first += n.size; out[5].second.second += 1; continue; }
        int bucket = 5;
        for (int b = 0; b < 5; ++b) {
            if (age < days[b] * 86400) { bucket = b; break; }
        }
        out[bucket].second.first += n.size;
        out[bucket].second.second += 1;
    }
    return out;
}

// 128-bit content fingerprint: two seeded FNV-1a lanes over head+tail windows
// (whole file when small). Used to reject candidates that share a size, and -
// exported as content_fingerprint, declared in dupfolders.h - reused by the
// duplicate-folder search and the unique-only filter so the codebase has one
// content hash, not three. A false negative is impossible for files up to
// 8 MiB (WINDOW * 2), which are read whole; beyond that it samples head and
// tail only, so it is a prefilter and the full-content digest is the verdict.
bool content_fingerprint(const std::string& path, uint64_t size, std::string& out) {
    HANDLE h = CreateFileW(scanned_file(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint64_t WINDOW = 4ull << 20;
    uint64_t a = 1469598103934665603ull, b = 1099511628211ull ^ 0x9E3779B97F4A7C15ull;
    std::vector<char> buf((size_t)std::min<uint64_t>(WINDOW, std::max<uint64_t>(size, 4096)));
    auto mix = [&](const char* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            a = (a ^ (unsigned char)p[i]) * 1099511628211ull;
            b = (b + (unsigned char)p[i] + (b << 6) + (b >> 2)) * 0xff51afd7ed558ccdull;
        }
    };
    bool ok = true;
    auto read_at = [&](uint64_t off, uint64_t len) {
        LARGE_INTEGER li; li.QuadPart = (LONGLONG)off;
        if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
        while (len) {
            DWORD want = (DWORD)std::min<uint64_t>(len, buf.size());
            DWORD got = 0;
            if (!ReadFile(h, buf.data(), want, &got, nullptr) || got == 0) return false;
            mix(buf.data(), got);
            len -= got;
        }
        return true;
    };
    if (size <= WINDOW * 2) {
        ok = read_at(0, size);
    } else {
        ok = read_at(0, WINDOW) && read_at(size - WINDOW, WINDOW);
    }
    CloseHandle(h);
    if (!ok) return false;
    char hex[40];
    snprintf(hex, sizeof hex, "%016llx%016llx", (unsigned long long)a, (unsigned long long)b);
    out = hex;
    return true;
}

// Full-content digest, streamed in 1 MiB chunks with a real cryptographic
// hash (SHA-256 or MD5, from-scratch in hash.cpp). Used only to *confirm*
// groups the quick fingerprint already narrowed down, so the cost is paid on
// candidates, not on every file. bytes_read reports exactly how much of the
// file was read, so the caller can charge it against the byte budget and
// tests can pin it against the file's logical size.
static bool hash_full(const std::string& path, HashAlgo algo,
                      std::string& out, uint64_t& bytes_read) {
    HANDLE h = CreateFileW(scanned_file(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::vector<char> buf(1 << 20);
    hashx::FullHasher hasher(algo);
    bytes_read = 0;
    bool ok = true;
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), (DWORD)buf.size(), &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        hasher.update(buf.data(), got);
        bytes_read += got;
    }
    CloseHandle(h);
    if (!ok) return false;
    hasher.finish_hex(out);
    return true;
}

// ------------------------------------------------------------ duplicate search
//
// One pipeline, seven comparisons. Candidates are filtered first (extension,
// path globs, minimum size), then bucketed by the chosen property, then ranked
// by naive waste; only the survivors are materialised (paths, inode identity,
// keeper flags). Content is the only mode that reads file data: the six other
// modes bucket by length, folded basename, folded basename without extension
// and/or the mtime second, without a single ReadFile.
//
// Hardlinks: two names for one inode occupy one inode's worth of space, so
// deleting one of them frees nothing. "wasted" counts names - the number the
// report has always shown - while "reclaimable" counts inodes. The MFT engine's
// per-node link count settles the single-name case without any I/O; every other
// member costs one read-only FILE_READ_ATTRIBUTES open, never a data read.
namespace {

// Normalised extension keys: lowercase, spaces stripped, dot-prefixed, "none"
// meaning extensionless names. Shared with tree_apply_include_only() below so
// "--only-ext" cannot mean one thing at scan time and another in the search.
void normalise_exts(const std::vector<std::string>& in, std::vector<std::string>& out) {
    for (const std::string& e : in) {
        std::string k;
        for (char c : e) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != ' ' && c != '\t') k.push_back(c);
        }
        if (k.empty() || k == ".") continue;
        if (k == "none") k = "(none)";
        else if (k.front() != '.') k.insert(k.begin(), '.');
        out.push_back(std::move(k));
    }
}

bool ext_selected(const std::vector<std::string>& keys, const std::string& ext) {
    for (const std::string& k : keys)
        if (k == ext) return true;
    return false;
}

// Basename with its extension removed, for the "name without extension"
// comparison. The same rules ext_of_blob() applies decide what an extension is:
// no dot, a leading dot, a trailing dot, or a dot behind a separator all mean
// "no usable extension", and the whole name is the stem. Folded lowercase with
// towlower, like the name mode, so Report.TXT and report.doc are one stem.
void stem_of_name(const wchar_t* nm, size_t len, std::wstring& out) {
    out.assign(nm, len);
    size_t dot = std::wstring::npos;
    for (size_t i = len; i-- > 0;) {
        const wchar_t c = nm[i];
        if (c == L'.') { dot = i; break; }
        if (VOLUNDEX_IS_SEP(c)) { dot = std::wstring::npos; break; }
    }
    if (dot != std::wstring::npos && dot != 0 && dot + 1 < len) out.resize(dot);
#if defined(_WIN32)
    for (wchar_t& c : out) c = static_cast<wchar_t>(towlower(c));
#endif
}

// Inode identity: volume serial + file index. `local` is a synthetic key for a
// node the engine already proved has a single name, so no call is needed; it is
// never zero, and real keys always have it zero.
struct InodeKey {
    uint64_t vol = 0;
    uint64_t idx = 0;
    uint64_t local = 0;
    bool operator==(const InodeKey& o) const {
        return vol == o.vol && idx == o.idx && local == o.local;
    }
};

struct InodeKeyHash {
    size_t operator()(const InodeKey& k) const {
        uint64_t h = k.local ? k.local
                             : (k.vol * 0x9E3779B97F4A7C15ull ^ (k.idx + 0x517CC1B727220A95ull));
        h ^= h >> 33;
        h *= 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
        return static_cast<size_t>(h);
    }
};

// Pure accounting over one entry per *name*. Names sharing an inode are one
// copy: deleting the extras frees nothing, so only distinct inodes count, and
// the largest of them is the one worth keeping.
uint64_t reclaim_from_names(const std::vector<std::pair<InodeKey, uint64_t>>& names) {
    std::unordered_set<InodeKey, InodeKeyHash> seen;
    uint64_t total = 0, top = 0;
    size_t inodes = 0;
    for (const auto& n : names) {
        if (!seen.insert(n.first).second) continue;   // another name for a counted inode
        ++inodes;
        total += n.second;
        if (n.second > top) top = n.second;
    }
    return inodes < 2 ? 0 : total - top;
}

// One read-only metadata open: which inode is this name, and how many names
// does the inode have? No file data is read.
bool inode_of_path(const std::string& path, InodeKey& key, uint32_t& links) {
    HANDLE h = CreateFileW(scanned_file(path).c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION bi{};
    const bool ok = GetFileInformationByHandle(h, &bi) != 0;
    CloseHandle(h);
    if (!ok) return false;
    key.vol = bi.dwVolumeSerialNumber;
    key.idx = ((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow;
    key.local = 0;
    if (bi.nNumberOfLinks) links = bi.nNumberOfLinks;
    return true;
}

} // namespace

std::vector<DupGroup> find_duplicates(const Tree& t, const DupOptions& opt) {
    return find_duplicates(t, opt, nullptr);
}

std::vector<DupGroup> find_duplicates(const Tree& t, const DupOptions& opt, DupRunStats* stats) {
    std::vector<DupGroup> out;
    DupRunStats local;
    if (!stats) stats = &local;   // one code path; the caller opts into the numbers
    *stats = DupRunStats{};
    stats->hash_budget_bytes = opt.hash_byte_budget;
    if (t.nodes.size() < 2 || opt.max_groups == 0) return out;
    const size_t max_groups = opt.max_groups;
    const size_t max_files = opt.max_files_per_group;

    // ---- 1. candidates: extension, path globs, minimum size -----------------
    std::vector<std::string> ext_keys;
    normalise_exts(opt.include_only.exts, ext_keys);
    std::vector<std::wstring> excl;
    bool excl_paths = false;
    for (const std::string& e : opt.excludes) {
        std::wstring w = utf8_to_wide(e);
        if (w.empty()) continue;
        // The walker's rule, so a dupes glob matches the same entries: the leaf
        // name always, the full path only when the pattern contains a separator.
        if (w.find(L'\\') != std::wstring::npos || w.find(L'/') != std::wstring::npos)
            excl_paths = true;
        excl.push_back(std::move(w));
    }

    std::vector<uint32_t> cand;
    cand.reserve(t.nodes.size() / 8 + 16);
    {
        std::string ext_buf;
        std::wstring leaf, full;
        for (uint32_t i = 0; i < (uint32_t)t.nodes.size(); ++i) {
            const Node& n = t.nodes[i];
            if (i == t.root || n.is_dir() || (n.flags & NF_HARDLINK))
                continue;
            // The one skip a caller can act on: below the minimum size. Counted
            // per run, so a CLI report can say why a file is absent instead of
            // leaving the 1 MiB default silent.
            if (n.size < opt.min_size) {
                ++stats->skipped_too_small;
                continue;
            }
            if (!ext_keys.empty()) {
                ext_of_node(t, n, ext_buf);
                if (!ext_selected(ext_keys, ext_buf)) continue;
            }
            if (!excl.empty()) {
                if (n.name_off <= t.names.size() && n.name_len <= t.names.size() - n.name_off)
                    leaf.assign(t.names.data() + n.name_off, n.name_len);
                else
                    leaf.clear();
                bool hit = false;
                for (const std::wstring& p : excl)
                    if (VOLUNDEX_EXCLUDE_GLOB(p, leaf)) { hit = true; break; }
                if (!hit && excl_paths) {
                    full = utf8_to_wide(t.path_of(i));
                    for (const std::wstring& p : excl)
                        if (VOLUNDEX_EXCLUDE_GLOB(p, full)) { hit = true; break; }
                }
                if (hit) continue;
            }
            cand.push_back(i);
        }
    }

    // ---- 2. buckets, one per comparison mode --------------------------------
    struct DupRaw {
        uint64_t size = 0;       // bytes per copy
        uint64_t total = 0;
        uint64_t wasted = 0;
        std::vector<uint32_t> ids;
        std::string proof;       // evidence mode; copied into DupGroup.proof
    };
    std::vector<DupRaw> raw;

    if (opt.by == DupBy::content) {
        // One hard byte budget for every byte the search reads for hashing:
        // the quick fingerprints charge what content_fingerprint() reads (the
        // whole file up to 8 MiB, else the two 4 MiB windows), and the
        // full-content confirmations charge the whole file. 0 = unlimited.
        const bool budgeted = opt.hash_byte_budget != 0;
        uint64_t left = opt.hash_byte_budget;
        bool exhausted = false;   // the budget stopped hashing early
        auto quick_charge = [](uint64_t size) {
            return size <= (8ull << 20) ? size : (8ull << 20);
        };
        auto take = [&](uint64_t bytes) {
            if (budgeted && left < bytes) { exhausted = true; return false; }
            if (budgeted) left -= bytes;
            return true;
        };

        std::unordered_map<uint64_t, std::vector<uint32_t>> by_size;
        by_size.reserve(1 << 16);
        for (uint32_t id : cand) by_size[t.nodes[id].size].push_back(id);
        struct Bucket { uint64_t size; std::vector<uint32_t> ids; };
        std::vector<Bucket> buckets;
        buckets.reserve(by_size.size());
        for (auto& kv : by_size)
            if (kv.second.size() >= 2) buckets.push_back(Bucket{kv.first, std::move(kv.second)});
        // Expensive hashing last: big groups first, capped so a pathological
        // volume cannot turn the query into a multi-hour job.
        std::sort(buckets.begin(), buckets.end(),
                  [](const Bucket& a, const Bucket& b) { return a.size > b.size; });
        size_t budget = opt.hash_budget;
        for (const Bucket& b : buckets) {
            if (exhausted || budget == 0 || raw.size() >= max_groups) break;
            std::unordered_map<std::string, std::vector<uint32_t>> by_fp;
            for (uint32_t id : b.ids) {
                if (budget == 0 || exhausted) break;
                --budget;
                // A cloud placeholder's bytes live in the cloud: hashing it
                // would pull the file down and bill the customer for the
                // egress. NF_CLOUD is set by the MFT engine from attribute
                // bits alone, so this costs nothing.
                if (t.nodes[id].flags & NF_CLOUD) continue;
                if (!take(quick_charge(t.nodes[id].size))) break;   // clean stop
                const std::string p = t.path_of(id);
                std::string fp;
                if (!content_fingerprint(p, t.nodes[id].size, fp)) continue;
                if (stats) stats->bytes_hashed += quick_charge(t.nodes[id].size);
                by_fp[std::move(fp)].push_back(id);
            }
            for (auto& g : by_fp) {
                if (g.second.size() < 2) continue;
                // The fast pass samples head and tail only, so for files larger
                // than two windows it is a prefilter, not a verdict: two
                // different 40 GB disks that share a partition header would
                // otherwise be reported as duplicates. Files that fit inside
                // two windows were hashed whole and need no confirmation.
                if (b.size <= (8ull << 20)) {
                    const size_t n = g.second.size();
                    if (stats) stats->files_quick_exact += n;
                    raw.push_back(DupRaw{0, 0, 0, std::move(g.second), "quick-whole"});
                } else if (!opt.full_confirm) {
                    // Full confirmation switched off: the group stays on its
                    // sampled evidence, labelled so it is never read as proof.
                    const size_t n = g.second.size();
                    if (stats) stats->files_probabilistic += n;
                    raw.push_back(DupRaw{0, 0, 0, std::move(g.second), "quick-sampled"});
                } else {
                    // Confirm with a real full-content digest, streamed in
                    // 1 MiB chunks. The group is only "full" proof when every
                    // member in it was digested and the digests agree; a
                    // member that could not be hashed (vanished, unreadable,
                    // or the budget ran out first) keeps the group from being
                    // presented as proven.
                    std::unordered_map<std::string, std::vector<uint32_t>> exact;
                    size_t hashed = 0;
                    bool stopped = false;
                    for (uint32_t id : g.second) {
                        if (budget == 0 || !take(t.nodes[id].size)) { stopped = true; break; }
                        std::string full;
                        uint64_t bytes_read = 0;
                        if (!hash_full(t.path_of(id), opt.full_algo, full, bytes_read)) continue;
                        if (stats) stats->bytes_hashed += bytes_read;
                        ++hashed;
                        exact[std::move(full)].push_back(id);
                    }
                    if (stopped || hashed < g.second.size()) {
                        // Not every member could be confirmed: emit the whole
                        // quick group on its sampled evidence and say so.
                        const size_t n = g.second.size();
                        raw.push_back(DupRaw{0, 0, 0, std::move(g.second), "quick-sampled"});
                        if (stats) {
                            stats->files_probabilistic += n - hashed;
                            stats->files_full_confirmed += hashed;
                        }
                    } else {
                        const std::string proof =
                            std::string("full-") + hashx::algo_name(opt.full_algo);
                        for (auto& e : exact) {
                            if (e.second.size() < 2) continue;
                            if (stats) stats->files_full_confirmed += e.second.size();
                            raw.push_back(DupRaw{0, 0, 0, std::move(e.second), proof});
                        }
                    }
                }
                if (raw.size() >= max_groups) break;
            }
            if (exhausted) break;   // clean stop: no hashing beyond the budget
        }
        stats->budget_exhausted = exhausted;
    } else {
        // Every non-content mode: bucket by the properties the mode names, and
        // read no file data. One key type covers all of them - the fields a
        // mode does not use stay zero for every candidate, so the equality
        // below compares exactly the properties that mode means.
        struct DupKey {
            uint64_t size = 0;    // wanted by size, size_name, size_date, size_name_date
            int64_t mtime = 0;    // wanted by size_date, size_name_date
            std::wstring name;    // wanted by name, size_name, name_noext, size_name_date
            bool operator==(const DupKey& o) const {
                return size == o.size && mtime == o.mtime && name == o.name;
            }
        };
        struct DupKeyHash {
            size_t operator()(const DupKey& k) const {
                uint64_t h = k.size * 0x9E3779B97F4A7C15ull;
                h += (uint64_t)k.mtime + 0x517CC1B727220A95ull + (h << 6) + (h >> 2);
                for (wchar_t c : k.name) {
                    h = (h ^ (uint64_t)(uint16_t)c) * 1099511628211ull;
                    h ^= h >> 29;
                }
                h ^= h >> 32;
                return static_cast<size_t>(h);
            }
        };

        const bool want_size = (opt.by == DupBy::size || opt.by == DupBy::size_name ||
                                opt.by == DupBy::size_date || opt.by == DupBy::size_name_date);
        const bool want_date = (opt.by == DupBy::size_date || opt.by == DupBy::size_name_date);
        const bool want_name = (opt.by == DupBy::name || opt.by == DupBy::size_name ||
                                opt.by == DupBy::size_name_date);
        const bool want_stem = (opt.by == DupBy::name_noext);

        const char* proof = "size";
        switch (opt.by) {
            case DupBy::size:           proof = "size"; break;
            case DupBy::size_name:      proof = "size+name"; break;
            case DupBy::size_date:      proof = "size+date"; break;
            case DupBy::name:           proof = "name"; break;
            case DupBy::name_noext:     proof = "name-noext"; break;
            case DupBy::size_name_date: proof = "size+name+date"; break;
            case DupBy::content:        break;   // handled above, never reaches here
        }

        std::unordered_map<DupKey, std::vector<uint32_t>, DupKeyHash> by_key;
        by_key.reserve(1 << 16);
        std::wstring name_buf, stem_buf;
        for (uint32_t id : cand) {
            const Node& n = t.nodes[id];
            DupKey k;
            if (want_size) k.size = n.size;
            if (want_date) k.mtime = n.mtime;   // seconds; equality is the same second
            if (want_name || want_stem) {
                if (n.name_off <= t.names.size() && n.name_len <= t.names.size() - n.name_off) {
                    if (want_name) {
                        name_buf.assign(t.names.data() + n.name_off, (size_t)n.name_len);
#if defined(_WIN32)
                        for (wchar_t& c : name_buf) c = static_cast<wchar_t>(towlower(c));
#endif
                        k.name = std::move(name_buf);   // buffer refills next round
                    } else {
                        stem_of_name(t.names.data() + n.name_off, (size_t)n.name_len, stem_buf);
                        k.name = std::move(stem_buf);
                    }
                }
                // An unreadable name keeps an empty key, exactly as the name
                // mode has always treated it.
            }
            by_key[std::move(k)].push_back(id);
        }
        for (auto& kv : by_key)
            if (kv.second.size() >= 2)
                raw.push_back(DupRaw{0, 0, 0, std::move(kv.second), proof});
    }

    // ---- 3. totals over the whole group, then rank --------------------------
    for (DupRaw& r : raw) {
        uint64_t top = 0;
        for (uint32_t id : r.ids) {
            const uint64_t s = t.nodes[id].size;
            r.total += s;
            if (s > top) top = s;
        }
        r.size = top;              // unit size: identical for length-keyed groups
        r.wasted = r.total - top;  // keep one copy, the largest
    }
    std::sort(raw.begin(), raw.end(), [](const DupRaw& a, const DupRaw& b) {
        if (a.wasted != b.wasted) return a.wasted > b.wasted;
        if (a.size != b.size) return a.size > b.size;
        return a.ids.front() < b.ids.front();   // deterministic on a tie
    });
    if (raw.size() > max_groups) raw.resize(max_groups);

    // ---- 4. materialise: inode identity, keeper, listing --------------------
    // Metadata opens are bounded per search; past the budget a member counts as
    // its own inode, which is the assumption the old report made everywhere.
    size_t probes_left = 65536;
    std::vector<std::pair<InodeKey, uint64_t>> named;
    std::vector<uint16_t> links;
    for (const DupRaw& r : raw) {
        DupGroup dg;
        dg.size = r.size;
        dg.total = r.total;
        dg.wasted = r.wasted;
        dg.members = r.ids.size();
        dg.proof = r.proof;

        links.assign(r.ids.size(), 1);
        named.clear();
        named.reserve(r.ids.size());
        for (size_t i = 0; i < r.ids.size(); ++i) {
            const uint32_t id = r.ids[i];
            const Node& n = t.nodes[id];
            if (n.link_count) links[i] = n.link_count;
            InodeKey k;
            if (n.link_count == 1) {
                k.local = (uint64_t)id + 1;     // the engine proved a single name
            } else if (probes_left != 0) {
                --probes_left;
                uint32_t nlinks = links[i];
                if (inode_of_path(t.path_of(id), k, nlinks)) links[i] = (uint16_t)nlinks;
                else k.local = (uint64_t)id + 1;    // vanished or denied
            } else {
                k.local = (uint64_t)id + 1;
            }
            named.emplace_back(k, n.size);
        }
        dg.reclaimable = reclaim_from_names(named);

        // A group bigger than this cap is sampled in tree order *before* the
        // path sort: one path string per file for a 200k-file length bucket
        // would cost more than the whole report.
        const size_t want = r.ids.size() <= 4096 ? r.ids.size()
                                                 : std::min(r.ids.size(), max_files);
        dg.files.reserve(want);
        for (size_t i = 0; i < want; ++i) {
            const uint32_t id = r.ids[i];
            FileHit h;
            h.id = id;
            h.size = t.nodes[id].size;
            h.mtime = t.nodes[id].mtime;
            h.links = links[i];
            h.path = t.path_of(id);
            dg.files.push_back(std::move(h));
        }
        std::sort(dg.files.begin(), dg.files.end(),
                  [](const FileHit& x, const FileHit& y) { return x.path < y.path; });
        if (dg.files.size() > max_files) dg.files.resize(max_files);

        // Which copy survives? The shipped rule, first copy wins a tie, so the
        // answer depends on the group contents and not on hash-map order.
        if (opt.keep != DupKeep::none && !dg.files.empty()) {
            size_t keeper = 0;
            for (size_t i = 1; i < dg.files.size(); ++i) {
                const int64_t m = dg.files[i].mtime, k = dg.files[keeper].mtime;
                if (opt.keep == DupKeep::newest ? m > k : m < k) keeper = i;
            }
            dg.files[keeper].keep = true;
        }
        out.push_back(std::move(dg));
    }
    return out;
}

std::vector<DupGroup> find_duplicates(const Tree& t, uint64_t min_size, size_t max_groups,
                                      size_t max_files_per_group) {
    DupOptions opt;
    opt.min_size = min_size;
    opt.max_groups = max_groups;
    opt.max_files_per_group = max_files_per_group;
    return find_duplicates(t, opt);
}

// -------------------------------------------------------------------- format
std::string human_bytes(uint64_t n) {
    static const char* u[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB"};
    double d = (double)n;
    int i = 0;
    while (d >= 1024.0 && i < 5) { d /= 1024.0; ++i; }
    char buf[64];
    if (i == 0) snprintf(buf, sizeof buf, "%.0f %s", d, u[i]);
    else snprintf(buf, sizeof buf, "%.1f %s", d, u[i]);
    return buf;
}

std::string iso8601(int64_t s) {
    if (s <= 0) return "-";
    time_t tt = (time_t)s;
    struct tm tmv;
    localtime_s(&tmv, &tt);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tmv);
    return buf;
}

// ------------------------------------------------------------------- globbing
bool match_glob(const std::wstring& pat, const std::wstring& txt) {
    size_t p = 0, t = 0, star = std::wstring::npos, mark = 0;
    auto lc = [](wchar_t c) { return (wchar_t)towlower(c); };
    while (t < txt.size()) {
        if (p < pat.size() && pat[p] == L'*') {
            star = p++; mark = t;
        } else if (p < pat.size() && (pat[p] == L'?' || lc(pat[p]) == lc(txt[t]))) {
            ++p; ++t;
        } else if (star != std::wstring::npos) {
            p = star + 1; t = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && (pat[p] == L'*' || pat[p] == L'?')) {
        if (pat[p] == L'?') return false;   // '?' needs a character to consume
        ++p;
    }
    return p == pat.size();
}

// -------------------------------------------------------- scanned files
namespace {
std::wstring g_source_volume;   // "C:" while a shadow copy stands in for it
std::wstring g_source_device;
} // namespace

void scan_source_redirect(const std::wstring& volume, const std::wstring& device) {
    g_source_volume = volume.substr(0, 2);
    g_source_device = device;
    while (!g_source_device.empty() && g_source_device.back() == L'\\') g_source_device.pop_back();
}

void scan_source_clear() {
    g_source_volume.clear();
    g_source_device.clear();
}

std::wstring scanned_file(const std::wstring& path) {
    if (g_source_volume.empty() || path.size() < 2 || path[1] != L':' ||
        towupper(path[0]) != towupper(g_source_volume[0]) ||
        (path.size() > 2 && path[2] != L'\\' && path[2] != L'/'))
        return path;
    return g_source_device + (path.size() == 2 ? std::wstring(L"\\") : path.substr(2));
}

std::wstring scanned_file(const std::string& utf8_path) {
    return scanned_file(utf8_to_wide(utf8_path));
}

// "10", "10K", "1.5G" -> bytes.
//
// Hand-parsed rather than handed to strtod. strtod also accepts "inf", "nan",
// "0x10" and exponent forms, and converting any of those - or a negative value,
// or 1e30 - to uint64_t is undefined behaviour, which is exactly what the old
// version did with "--min-size 1e30" (unchecked float conversion).
// Only "digits [. digits] [unit]" is a size, every digit is range-checked, and
// the final multiply is checked in integer arithmetic, so a size either fits in
// 64 bits or is rejected.
uint64_t parse_size(const std::string& s, bool* ok) {
    if (ok) *ok = false;
    constexpr uint64_t kMax = (uint64_t)-1;

    size_t i = 0;
    const size_t n = s.size();
    while (i < n && (s[i] == ' ' || s[i] == '\t')) ++i;

    uint64_t whole = 0;
    size_t digits = 0;
    for (; i < n && s[i] >= '0' && s[i] <= '9'; ++i) {
        const uint64_t d = (uint64_t)(s[i] - '0');
        if (whole > (kMax - d) / 10) return 0;          // would wrap
        whole = whole * 10 + d;
        ++digits;
    }

    // Fractional part, as a decimal fraction of one unit. Six digits pin any
    // suffix exactly; more only changes a sub-byte remainder, so they are read
    // and dropped rather than allowed to overflow the accumulator.
    uint64_t frac = 0, scale = 1;
    if (i < n && s[i] == '.') {
        ++i;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            if (scale < 1000000) {
                frac = frac * 10 + (uint64_t)(s[i] - '0');
                scale *= 10;
            }
            ++i;
            ++digits;
        }
    }
    if (digits == 0) return 0;                          // "", "-5", "inf", ".x"
    while (i < n && (s[i] == ' ' || s[i] == '\t')) ++i;

    uint64_t mul = 1;
    if (i < n) {
        switch (s[i]) {
            case 'k': case 'K': mul = 1024ull; break;
            case 'm': case 'M': mul = 1024ull * 1024; break;
            case 'g': case 'G': mul = 1024ull * 1024 * 1024; break;
            case 't': case 'T': mul = 1024ull * 1024 * 1024 * 1024; break;
            case 'b': case 'B': mul = 1; break;
            default: return 0;                          // "8x", "1e30", "1,000"
        }
        ++i;
        // A unit may carry the byte suffix: "1KB", "1KiB", "1MB".
        if (mul != 1 && i < n && (s[i] == 'i' || s[i] == 'I') && i + 1 < n &&
            (s[i + 1] == 'b' || s[i + 1] == 'B'))
            i += 2;
        else if (mul != 1 && i < n && (s[i] == 'b' || s[i] == 'B'))
            ++i;
    }
    while (i < n && (s[i] == ' ' || s[i] == '\t')) ++i;
    if (i != n) return 0;                               // trailing garbage

    if (whole > kMax / mul) return 0;                   // rejects 1e30-sized input
    uint64_t total = whole * mul;
    if (frac) {
        // frac < scale <= 10^6 and mul <= 2^40, so this product cannot wrap.
        const uint64_t part = (frac * mul) / scale;
        if (total > kMax - part) return 0;
        total += part;
    }
    if (ok) *ok = true;
    return total;
}

// A TCP port: a bare decimal in 1..65535, nothing else.
//
// Deliberately not parse_size. "--port 8k" used to mean 8192 because the port
// went through the size parser, and values above 65535 or below 1 were truncated
// into an int and handed to bind() (the same parser reads --port).
// The error text names the problem so the caller can print it verbatim.
bool parse_port(const std::string& s, int& port, std::string& err) {
    err.clear();
    size_t i = 0, n = s.size();
    while (i < n && (s[i] == ' ' || s[i] == '\t')) ++i;
    while (n > i && (s[n - 1] == ' ' || s[n - 1] == '\t')) --n;
    if (i == n) {
        err = "invalid port: empty value, expected 1-65535";
        return false;
    }
    uint64_t v = 0;
    for (size_t k = i; k < n; ++k) {
        const char c = s[k];
        if (c < '0' || c > '9') {
            err = "invalid port \"" + s + "\": expected a number from 1 to 65535";
            if (c == 'k' || c == 'K' || c == 'm' || c == 'M' || c == 'g' || c == 'G' ||
                c == 't' || c == 'T')
                err += " (K/M/G/T are size suffixes; a port takes plain digits)";
            return false;
        }
        v = v * 10 + (uint64_t)(c - '0');
        if (v > 65535) {
            err = "invalid port \"" + s + "\": expected a number from 1 to 65535";
            return false;
        }
    }
    if (v == 0) {
        err = "invalid port \"0\": expected a number from 1 to 65535";
        return false;
    }
    port = (int)v;
    return true;
}

// -------------------------------------------------- ownership / compression
// Both helpers below are UI metadata: a scan must never fail because a single
// owner could not be resolved or a file has no allocation to compare against.
std::string owner_of_path(const std::string& utf8_path) {
    if (utf8_path.empty()) return {};
    std::wstring wpath = scanned_file(utf8_path);
    if (wpath.empty()) return {};

    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    // Takes LPWSTR but only reads it. A "\\?\C:\..." path is fine here too, so
    // callers can pass whatever the walker produced without rewriting it.
    DWORD rc = GetNamedSecurityInfoW(wpath.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                     &owner, nullptr, nullptr, nullptr, &sd);
    if (rc != ERROR_SUCCESS || sd == nullptr) {
        // The descriptor is only guaranteed on success, but the API can hand one
        // back on some failure paths, so free it rather than leak per call.
        if (sd) LocalFree(sd);
        return {};
    }

    std::string out;
    if (owner) {
        SID_NAME_USE use = SidTypeUnknown;
        DWORD name_len = 256, dom_len = 256;
        std::vector<wchar_t> name(name_len), dom(dom_len);
        BOOL ok = LookupAccountSidW(nullptr, owner, name.data(), &name_len,
                                    dom.data(), &dom_len, &use);
        if (!ok && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            // The first call reports the sizes in the same parameters, so the
            // retry can be exact instead of guessing at a bigger fixed buffer.
            if (name_len > 0) name.resize(name_len);
            if (dom_len > 0) dom.resize(dom_len);
            ok = LookupAccountSidW(nullptr, owner, name.data(), &name_len,
                                   dom.data(), &dom_len, &use);
        }
        if (ok && name_len > 0) {
            std::wstring full;
            if (dom_len > 0) {
                full.assign(dom.data(), dom_len);
                full.push_back(L'\\');
            }
            full.append(name.data(), name_len);
            out = wide_to_utf8(full);
        }
    }
    LocalFree(sd);   // the SID inside it dies with the descriptor
    return out;
}

// Logical bytes over bytes actually allocated. Nothing allocated (a resident
// file, a fully sparse file, a device) has no meaningful ratio, so it reads as
// 1.0. Note that a plain NTFS file lands just under 1.0 because allocation is
// rounded up to a cluster; > 1.0 is what compression or sparse holes produce.
double compression_ratio(uint64_t logical, uint64_t allocated) {
    if (allocated == 0) return 1.0;
    return (double)logical / (double)allocated;
}

// Moves what an inode weighs from one of its names to another.
void copy_weight(Node& to, const Node& from) {
    to.size = from.size;
    to.alloc = from.alloc;
    to.ads_bytes = from.ads_bytes;
    to.ads_streams = from.ads_streams;
    to.comp_logical = from.comp_logical;
    to.comp_alloc = from.comp_alloc;
    to.comp_stored = from.comp_stored;
    to.slack = from.slack;
}

// Removes the marked nodes, compacts the arena and rebuilds the rollups. Shared
// by the include-only filters and the typed exclusions, which used to have their
// own copies with the same two defects: when the name that carried a file's
// bytes was removed and another name of the file stayed, the bytes were gone
// from the totals, and removed extra names were subtracted from a file count
// that had never included them, down to 18446744073709551605 files.
static void prune_nodes(Tree& t, const std::vector<char>& drop, ScanStats* stats,
                        std::vector<uint32_t>* new_ids = nullptr) {
    const uint32_t n = (uint32_t)t.nodes.size();
    uint64_t saved_less = 0;

    // ---- 1. hand the bytes to a name that stays
    std::sort(t.links.begin(), t.links.end(), [](const Tree::Link& a, const Tree::Link& b) {
        return a.owner != b.owner ? a.owner < b.owner : a.name < b.name;
    });
    std::vector<uint32_t> kept;
    for (size_t i = 0; i < t.links.size();) {
        const size_t first = i;
        const uint32_t owner = t.links[i].owner;
        uint64_t gone = 0;
        kept.clear();
        for (; i < t.links.size() && t.links[i].owner == owner; ++i) {
            if (drop[t.links[i].name]) ++gone;
            else kept.push_back(t.links[i].name);
        }
        const uint64_t size = t.nodes[owner].size;
        if (drop[owner] && !kept.empty()) {
            const uint32_t heir = hardlink_owner(t, kept);
            copy_weight(t.nodes[heir], t.nodes[owner]);
            t.nodes[heir].flags = (uint16_t)(t.nodes[heir].flags & ~NF_HARDLINK);
            // The two names trade places, so the old one leaves as an extra name.
            copy_weight(t.nodes[owner], Node());
            t.nodes[owner].flags |= NF_HARDLINK;
            for (size_t k = first; k < i; ++k) {
                if (t.links[k].name == heir) t.links[k].name = owner;
                t.links[k].owner = heir;
            }
            ++gone;
        }
        saved_less += gone * size;
    }

    // ---- 2. compact
    uint64_t dropped = 0, files = 0, dirs = 0, links = 0, bytes = 0;
    std::vector<uint32_t> remap(n, Node::kNoNode);
    std::vector<Node> keep;
    std::wstring names_new;
    keep.reserve(n);
    names_new.reserve(t.names.size());
    for (uint32_t i = 0; i < n; ++i) {
        const Node& node = t.nodes[i];
        if (drop[i]) {
            ++dropped;
            if (node.is_dir()) {
                if (node.flags & NF_HARDLINK) ++links;
                else ++dirs;
            } else {
                if (node.flags & NF_HARDLINK) ++links;
                else ++files;
                bytes += node.size;
            }
            continue;
        }
        remap[i] = (uint32_t)keep.size();
        Node c = node;
        const uint32_t src_off = c.name_off, src_len = c.name_len;
        c.name_off = (uint32_t)names_new.size();
        if (src_off <= t.names.size() && src_len <= t.names.size() - src_off)
            names_new.append(t.names, src_off, src_len);
        else
            c.name_len = 0;
        keep.push_back(c);
    }
    for (Node& c : keep) {
        if (c.parent < n && remap[c.parent] != Node::kNoNode)
            c.parent = remap[c.parent];
        else
            c.parent = remap[t.root] != Node::kNoNode ? remap[t.root] : 0;
    }
    std::vector<Tree::Link> links_new;
    for (const Tree::Link& l : t.links)
        if (remap[l.name] != Node::kNoNode && remap[l.owner] != Node::kNoNode)
            links_new.push_back({remap[l.name], remap[l.owner]});
    t.links = std::move(links_new);
    t.nodes = std::move(keep);
    t.names = std::move(names_new);
    t.root = remap[t.root] != Node::kNoNode ? remap[t.root] : 0;
    // aggregate() resets rollups for nodes 1..n only; the root keeps whatever
    // the earlier aggregate left in it, so a pruned tree would double-count.
    {
        Node& r = t.nodes[t.root];
        r.size = 0;
        r.alloc = 0;
        r.files = 0;
        r.dirs = 0;
    }
    t.aggregate();
    if (new_ids) *new_ids = std::move(remap);

    if (!stats) return;
    stats->filtered.fetch_add(dropped, std::memory_order_relaxed);
    // ScanStats has no alloc counter (ScanResult.alloc is read from the tree
    // root after this call), so the dropped allocation is not tracked here.
    auto less = [](std::atomic<uint64_t>& v, uint64_t by) {
        const uint64_t now = v.load(std::memory_order_relaxed);
        v.store(now >= by ? now - by : 0, std::memory_order_relaxed);
    };
    less(stats->files, files);
    less(stats->dirs, dirs);
    less(stats->links, links);
    less(stats->bytes, bytes);
    less(stats->link_saved, saved_less);
}

void tree_remove(Tree& t, const std::vector<uint32_t>& gone, ScanStats* stats, std::vector<uint32_t>& new_ids) {
    std::vector<char> drop(t.nodes.size(), 0);
    std::vector<uint32_t> todo;
    for (uint32_t id : gone)
        if (id < t.nodes.size() && id != t.root) todo.push_back(id);
    while (!todo.empty()) {
        const uint32_t id = todo.back();
        todo.pop_back();
        if (drop[id]) continue;
        drop[id] = 1;
        for (uint32_t c = t.nodes[id].first_child; c != Node::kNoNode; c = t.nodes[c].next_sib) todo.push_back(c);
    }
    const uint64_t filtered = stats ? stats->filtered.load() : 0;
    prune_nodes(t, drop, stats, &new_ids);
    if (stats) stats->filtered = filtered;                 // gone from the disk, not left out by a rule
}

// ------------------------------------------------------- include-only filters
// Positively formulated scan filters (ScanOptions::include_only). Files that
// fail the filter are removed from the finished tree and the tree is
// re-aggregated, so every total (size, alloc, files) shrinks to what passed -
// this is what makes "only count image files" change the whole tree, not just
// a view. Directories stay as structure; the scan root always stays.
//
// Living in tree.cpp is deliberate: both engines produce a Tree through
// Tree::aggregate(), so one post-scan pass here covers the MFT engine and the
// walker without either engine knowing about filters.
//
// Costs: ext and newer are pure arithmetic over the arena. owner resolves
// through GetNamedSecurityInfoW per file (cached per node id) and the archive
// bit through GetFileAttributesW per file (cached) - both are I/O bound on
// large volumes, which is inherent to the feature.
bool tree_apply_include_only(Tree& t, const IncludeOnly& f, ScanStats* stats) {
    if (!f.any() || t.nodes.size() <= 1) return true;

    // Normalised extension set: lowercase, dots stripped, "none" preserved
    // so "--only-ext none" can select extensionless names. One helper, so the
    // scan filter and the duplicate search cannot disagree about ".JPG".
    std::vector<std::string> exts;
    normalise_exts(f.exts, exts);
    const bool has_exts = !exts.empty();
    const bool has_newer = f.newer_days > 0;
    const int64_t cutoff = has_newer ? days_before((int64_t)time(nullptr), f.newer_days) : 0;
    const bool has_owner = !f.owner.empty();
    std::wstring owner_pat = has_owner ? utf8_to_wide(f.owner) : std::wstring();
    const bool has_archive = f.archive_bit;
    // Created-within is a separate arm: it reads Node::ctime (the file's own
    // creation time, parsed by the MFT engine), not mtime. A node whose ctime
    // is unknown cannot satisfy "created in the last N days".
    const int64_t created_cutoff = include_only_created_cutoff(f);
    const bool has_created = created_cutoff != 0;

    auto passes = [&](uint32_t id, const Node& n, std::string& ext_buf, std::string& path_buf,
                      std::wstring& wpath_buf, std::unordered_map<uint32_t, bool>& arch_cache,
                      std::unordered_map<uint32_t, std::string>& owner_cache) {
        if (has_exts) {
            ext_of_node(t, n, ext_buf);
            if (!ext_selected(exts, ext_buf)) return false;
        }
        if (has_newer) {
            if (n.mtime <= 0) return false;      // unknown age cannot pass "newer"
            if (n.mtime < cutoff) return false;
        }
        if (has_created) {
            if (n.ctime <= 0) return false;      // unknown creation cannot pass
            if (n.ctime < created_cutoff) return false;
        }
        if (has_archive) {
            auto it = arch_cache.find(id);
            bool arch;
            if (it != arch_cache.end()) {
                arch = it->second;
            } else {
                path_buf = t.path_of(id);
                DWORD at = GetFileAttributesW(scanned_file(path_buf).c_str());
                arch = at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_ARCHIVE) != 0;
                arch_cache.emplace(id, arch);
            }
            if (!arch) return false;
        }
        if (has_owner) {
            auto it = owner_cache.find(id);
            std::string owner;
            if (it != owner_cache.end()) {
                owner = it->second;
            } else {
                owner = owner_of_path(t.path_of(id));
                if (owner_cache.size() >= 65536) owner_cache.clear();
                owner_cache.emplace(id, owner);
            }
            if (owner.empty()) return false;
            wpath_buf = utf8_to_wide(owner);
            if (!match_glob(owner_pat, wpath_buf)) return false;
        }
        return true;
    };

    std::string ext_buf, path_buf;
    std::wstring wpath_buf;
    std::unordered_map<uint32_t, bool> arch_cache;
    std::unordered_map<uint32_t, std::string> owner_cache;
    const uint32_t n = (uint32_t)t.nodes.size();
    std::vector<char> drop(n, 0);
    bool any = false;
    for (uint32_t i = 0; i < n; ++i) {
        const Node& node = t.nodes[i];
        if (i == t.root || node.is_dir()) continue;
        if (passes(i, node, ext_buf, path_buf, wpath_buf, arch_cache, owner_cache)) continue;
        drop[i] = 1;
        any = true;
    }
    if (any) prune_nodes(t, drop, stats);
    return true;
}

// Typed exclusion rules: every node matching the
// compiled query predicate is removed with its subtree, then the arena is
// compacted and re-aggregated. Matching a directory drops the whole directory
// (its descendants are gone from the tree, not left as orphans). The scan root
// itself is never removed. The walker also skips matching entries before
// descent; this pass is the guarantee for engines that cannot (MFT/zip/VHD).
bool tree_apply_exclude_query(Tree& t, const Query& q, ScanStats* stats) {
    if (t.nodes.size() <= 1) return true;
    const uint32_t n = (uint32_t)t.nodes.size();
    std::vector<char> drop(n, 0);
    const bool need_path = q.needs_path();
    bool any = false;

    Query::NodeView v;
    v.t = &t;
    for (uint32_t i = 1; i < n; ++i) {
        const Node& node = t.nodes[i];
        if (node.parent < n && drop[node.parent]) {
            drop[i] = 1;
        } else {
            std::wstring wp;
            v.id = i;
            v.node = &node;
            v.ext.clear();
            v.u8name.clear();
            v.u8path.clear();
            v.fs_attrs_known = false;
            v.meta_known = false;
            if (need_path) {
                wp = utf8_to_wide(t.path_of(i));
                v.wpath = &wp;
            } else {
                v.wpath = nullptr;
            }
            if (q.matches(v)) drop[i] = 1;
        }
        any = any || drop[i];
    }
    if (any) prune_nodes(t, drop, stats);
    return true;
}

// ----------------------------------------------------------------- selftests
// Same line format as the NTFS suite so `volundex --selftest` output stays one
// block: "PASS name detail" / "FAIL name detail".
// The selftest entry point lives in main.cpp, which is outside this cluster's
// ownership, so the query-language suite rides on this one until main.cpp can
// call query_selftest() directly. Same line format, same pass/fail rule.
bool owner_selftest(std::string& report) {
    bool all = true;
    auto add = [&](bool ok, const char* name, const std::string& detail) {
        report += ok ? "PASS " : "FAIL ";
        report += name;
        if (!detail.empty()) {
            report += ' ';
            report += detail;
        }
        report += '\n';
        if (!ok) all = false;
    };

    // The three ratios that matter: the guard, a compressed file and a plain
    // one. All are exactly representable, so this is not a tolerance test.
    {
        struct case_ {
            uint64_t logical, alloc;
            double want;
            const char* name;
        };
        static const case_ cases[] = {
            {0, 0, 1.0, "compression_ratio/no-allocation"},
            {100, 50, 2.0, "compression_ratio/compressed"},
            {100, 100, 1.0, "compression_ratio/uncompressed"},
        };
        for (const case_& k : cases) {
            const double got = compression_ratio(k.logical, k.alloc);
            char detail[128];
            std::snprintf(detail, sizeof detail, "%llu/%llu=%.3f want %.3f",
                          (unsigned long long)k.logical, (unsigned long long)k.alloc,
                          got, k.want);
            add(std::fabs(got - k.want) <= 1e-9, k.name, detail);
        }
    }

    // ------------------------------------------------------------- size parsing
    // Every one of these used to be either undefined behaviour or a silently
    // wrong number (unchecked float conversion, "--port 8k").
    {
        struct sc { const char* in; uint64_t want; bool ok; };
        static const sc cases[] = {
            {"1G", 1073741824ull, true},
            {"512", 512ull, true},
            {"10K", 10240ull, true},
            {"1.5G", 1610612736ull, true},
            {" 4 M ", 4194304ull, true},
            {"1KiB", 1024ull, true},
            {"0", 0ull, true},
            {"inf", 0ull, false},
            {"nan", 0ull, false},
            {"-5", 0ull, false},
            {"1e30", 0ull, false},
            {"1G extra", 0ull, false},
            {"18446744073709551616", 0ull, false},   // 2^64: one bit past the max
            {"", 0ull, false},
            {"K", 0ull, false},
            {"0.5x", 0ull, false},
        };
        for (const sc& k : cases) {
            bool ok = true;
            const uint64_t got = parse_size(k.in, &ok);
            const std::string label = "parse_size/" + std::to_string(&k - &cases[0]) + "-" + (*k.in ? k.in : "(empty)");
            add(ok == k.ok && (!k.ok || got == k.want), label.c_str(),
                (ok ? std::string("=") + std::to_string(got) : std::string("rejected")));
        }
    }
    {
        struct pc { const char* in; bool ok; int want; };
        static const pc cases[] = {
            {"8787", true, 8787},
            {"1", true, 1},
            {"65535", true, 65535},
            {" 80 ", true, 80},
            {"8k", false, 0},        // the bug: this used to bind port 8192
            {"inf", false, 0},
            {"-5", false, 0},
            {"1e30", false, 0},
            {"0", false, 0},
            {"65536", false, 0},
            {"", false, 0},
            {"80x", false, 0},
        };
        for (const pc& k : cases) {
            int port = -1;
            std::string perr;
            const bool ok = parse_port(k.in, port, perr);
            const std::string label = std::string("parse_port/") + (*k.in ? k.in : "(empty)");
            add(ok == k.ok && (!ok || port == k.want), label.c_str(),
                ok ? std::to_string(port) : perr);
        }
    }

    // ------------------------------------------------- hardlink attribution (M6)
    // The owner of an inode's bytes has to be a function of the names alone: the
    // same set handed over in any order must answer the same node, or two scans
    // of an unchanged tree disagree.
    {
        Tree t;
        t.names.assign(L"root", 4);
        t.nodes[0].name_len = 4;
        uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
        uint32_t b = t.add_node(0, L"b", 1, NF_DIR);
        uint32_t in_a_z = t.add_node(a, L"z.bin", 5, 0);
        uint32_t in_b_z = t.add_node(b, L"z.bin", 5, 0);
        uint32_t in_a_y = t.add_node(a, L"y.bin", 5, 0);
        const uint32_t o1 = hardlink_owner(t, {in_b_z, in_a_z, in_a_y});
        const uint32_t o2 = hardlink_owner(t, {in_a_y, in_b_z, in_a_z});
        add(o1 == o2 && o1 == in_a_y, "attribution/order-independent",
            "owner=" + t.path_of(o1));
        add(hardlink_owner(t, {in_b_z}) == in_b_z, "attribution/single", t.path_of(in_b_z));
        // Ordinal order, separators included: "a2\q" < "a\y" because '2' < '\'.
        uint32_t a2 = t.add_node(0, L"a2", 2, NF_DIR);
        uint32_t in_a2 = t.add_node(a2, L"q.bin", 5, 0);
        const uint32_t o3 = hardlink_owner(t, {in_a_y, in_a2});
#if !defined(_WIN32)
        // '/' sorts before '2', so the order is the other way round here.
        add(o3 == in_a_y, "attribution/ordinal", t.path_of(o3));
#else
        add(o3 == in_a2, "attribution/ordinal",
            t.path_of(in_a2) + " < " + t.path_of(in_a_y));
#endif
        add(hardlink_owner(t, {}) == Node::kNoNode, "attribution/empty", "no candidates");
    }

    // ------------------------------------------------- duplicate search (D)
    // Synthetic trees: find_duplicates() only reads the arena, so the three
    // comparisons, the extension filter and the hardlink arithmetic are pinned
    // without a disk. The root name is a path that cannot exist, so the inode
    // probe of the reclaim pass fails fast instead of matching something real.
    {
        auto fresh = [](Tree& t) {
            const std::wstring root = L"C:\\volundex-selftest-root";
            t.names.assign(root);
            t.nodes[0].name_len = (uint32_t)root.size();
        };
        auto put = [](Tree& t, uint32_t parent, const wchar_t* name, uint64_t bytes) {
            const uint32_t id = t.add_node(parent, name, std::wstring(name).size(), 0);
            t.nodes[id].size = bytes;
            t.nodes[id].alloc = bytes;
            t.nodes[id].mtime = (int64_t)id;   // deterministic keeper order
            return id;
        };
        auto at = [](const std::vector<DupGroup>& g, size_t i) {
            return i < g.size() ? g[i].files.size() : (size_t)-1;
        };

        // --by name: the same basename in two folders, different case and size.
        // Content comparison would never see them (different lengths), which is
        // the point of a name comparison.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            const uint32_t b = t.add_node(0, L"b", 1, NF_DIR);
            put(t, a, L"Report.TXT", 100);
#if defined(_WIN32)
            put(t, b, L"report.txt", 60);
#else
            put(t, b, L"Report.TXT", 60);
            put(t, b, L"REPORT.txt", 61);   // another name on Linux
#endif
            put(t, b, L"other.txt", 100);
            DupOptions o;
            o.by = DupBy::name;
            const auto g = find_duplicates(t, o);
            const bool ok = g.size() == 1 && at(g, 0) == 2 && g[0].wasted == 60;
            add(ok, "dupes/by-name",
                "groups=" + std::to_string(g.size()) + " members=" +
                    std::to_string(at(g, 0)) + " wasted=" +
                    std::to_string(g.empty() ? 0 : g[0].wasted));
        }

        // --by size: identical length, nothing read, so the three 4096-byte
        // files group even though their contents differ.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            put(t, a, L"one.bin", 4096);
            put(t, a, L"two.bin", 4096);
            put(t, a, L"three.bin", 4096);
            put(t, a, L"solo.bin", 8192);
            DupOptions o;
            o.by = DupBy::size;
            const auto g = find_duplicates(t, o);
            const bool ok = g.size() == 1 && at(g, 0) == 3 && g[0].size == 4096 &&
                            g[0].wasted == 8192 && g[0].reclaimable == 8192;
            add(ok, "dupes/by-size",
                "groups=" + std::to_string(g.size()) + " members=" +
                    std::to_string(at(g, 0)) + " wasted=" +
                    std::to_string(g.empty() ? 0 : g[0].wasted));
        }

        // --by size+date (mdd): the same length AND the same second group even
        // when the names differ; a one-second difference keeps a file out,
        // while the size-only comparison still reports all three. This is the
        // pair that matches under mdd but not under mdn.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            const uint32_t p1 = put(t, a, L"alpha.bin", 4096);
            const uint32_t p2 = put(t, a, L"beta.bin", 4096);
            const uint32_t p3 = put(t, a, L"gamma.bin", 4096);
            t.nodes[p1].mtime = 1700000000;
            t.nodes[p2].mtime = 1700000000;
            t.nodes[p3].mtime = 1700000001;   // one second later: no mdd match
            DupOptions o;
            o.by = DupBy::size_date;
            const auto g = find_duplicates(t, o);
            DupOptions mm;
            mm.by = DupBy::size;
            const auto gmm = find_duplicates(t, mm);
            const bool ok = g.size() == 1 && at(g, 0) == 2 &&
                            !g.empty() && g[0].proof == "size+date" &&
                            gmm.size() == 1 && at(gmm, 0) == 3;
            add(ok, "dupes/by-size-date",
                "mdd groups alpha+beta on the shared second, gamma excluded, mm=3");
        }

        // --by size+name (mdn): the same basename in two folders, same length,
        // different dates. mdn pairs them and the date mode must refuse them.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            const uint32_t b = t.add_node(0, L"b", 1, NF_DIR);
            const uint32_t p1 = put(t, a, L"data.bin", 4096);
            const uint32_t p2 = put(t, b, L"data.bin", 4096);
            t.nodes[p1].mtime = 1700000000;
            t.nodes[p2].mtime = 1800000000;
            DupOptions o;
            o.by = DupBy::size_name;
            const auto g = find_duplicates(t, o);
            DupOptions mmn;
            mmn.by = DupBy::size_name_date;
            const auto gmmn = find_duplicates(t, mmn);
            const bool ok = g.size() == 1 && at(g, 0) == 2 &&
                            !g.empty() && g[0].proof == "size+name" && gmmn.empty();
            add(ok, "dupes/by-size-name",
                "same name+size in two folders match, mmn refuses the date gap");
        }

        // The size-only false positive: identical length, different names.
        // mm reports them; mdn must not.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            put(t, a, L"one.bin", 4096);
            put(t, a, L"two.bin", 4096);
            DupOptions mm;
            mm.by = DupBy::size;
            const auto gmm = find_duplicates(t, mm);
            DupOptions o;
            o.by = DupBy::size_name;
            const auto g = find_duplicates(t, o);
            const bool ok = gmm.size() == 1 && at(gmm, 0) == 2 && g.empty();
            add(ok, "dupes/by-size-name-splits",
                "mm groups the equal-length pair, mdn does not");
        }

        // --by size+name+date (mmn): every property must agree. The same name
        // and length one second apart is refused; all three matching is what
        // groups.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            const uint32_t b = t.add_node(0, L"b", 1, NF_DIR);
            const uint32_t p1 = put(t, a, L"same.bin", 4096);
            const uint32_t p2 = put(t, b, L"same.bin", 4096);
            t.nodes[p1].mtime = 1700000000;
            t.nodes[p2].mtime = 1700000000;
            const uint32_t p3 = put(t, a, L"drift.bin", 4096);
            const uint32_t p4 = put(t, b, L"drift.bin", 4096);
            t.nodes[p3].mtime = 1700000000;
            t.nodes[p4].mtime = 1700000001;
            DupOptions o;
            o.by = DupBy::size_name_date;
            const auto g = find_duplicates(t, o);
            bool only_same = g.size() == 1 && at(g, 0) == 2;
            for (const FileHit& f : g.empty() ? std::vector<FileHit>() : g[0].files)
                if (f.path.find("drift.bin") != std::string::npos) only_same = false;
            const bool ok = only_same && !g.empty() && g[0].proof == "size+name+date";
            add(ok, "dupes/by-size-name-date",
                "same.bin pairs, drift.bin one second apart refused");
        }

        // --by name without extension (nw): stems match across folders and
        // across different extensions, size plays no part, and a name with a
        // further dotted suffix keeps its own stem. The plain name mode finds
        // none of these pairs, because every basename differs.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            const uint32_t b = t.add_node(0, L"b", 1, NF_DIR);
            put(t, a, L"Report.TXT", 100);
#if defined(_WIN32)
            put(t, b, L"report.doc", 999);       // different size: nw ignores it
            put(t, b, L"report.txt.bak", 4096);  // stem "report.txt": its own group
            put(t, a, L"README", 7);             // no extension: the whole name
            put(t, b, L"readme.md", 11);
#else
            put(t, b, L"Report.doc", 999);
            put(t, b, L"report.txt", 4096);      // "report" is another stem on Linux
            put(t, a, L"README", 7);
            put(t, b, L"README.md", 11);
#endif
            DupOptions o;
            o.by = DupBy::name_noext;
            const auto g = find_duplicates(t, o);
            DupOptions nn;
            nn.by = DupBy::name;
            const auto gnn = find_duplicates(t, nn);
            const bool ok = g.size() == 2 && at(g, 0) == 2 && at(g, 1) == 2 &&
                            !g.empty() && g[0].proof == "name-noext" && gnn.empty();
            add(ok, "dupes/by-name-noext",
                "Report.TXT/report.doc and README/readme.md pair, extension variants split, nn=0");
        }

        // skipped_too_small: files below min_size are rejected before bucketing
        // and counted, so a caller can say why nothing showed up under the
        // 1 MiB default instead of shrinking it blind.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            put(t, a, L"small.bin", 100);
            put(t, a, L"smaller.bin", 50);
            put(t, a, L"tiny.bin", 1);
            put(t, a, L"big.bin", 4096);
            put(t, a, L"big2.bin", 4096);
            DupOptions o;
            o.by = DupBy::size;
            o.min_size = 1000;
            DupRunStats st;
            const auto g = find_duplicates(t, o, &st);
            const bool ok = g.size() == 1 && at(g, 0) == 2 && st.skipped_too_small == 3;
            add(ok, "dupes/skipped-too-small",
                "3 files under min_size counted, the 2 files at 4096 grouped");
        }

        // Hardlink arithmetic, pure: one entry per name, keyed by inode. Two
        // names for one inode free nothing when one goes; a second inode is
        // reclaimable. This is where "wasted" and "reclaimable" part company.
        {
            InodeKey one, two, three;
            one.vol = 0x2C7A; one.idx = 11;
            two.vol = 0x2C7A; two.idx = 12;
            three.vol = 0x2C7A; three.idx = 13;
            const uint64_t alias = reclaim_from_names({{one, 100}, {one, 100}});
            const uint64_t mixed = reclaim_from_names({{one, 100}, {one, 100}, {two, 100}});
            const uint64_t distinct = reclaim_from_names({{one, 100}, {two, 60}});
            const uint64_t single = reclaim_from_names({{three, 100}});
            add(alias == 0 && mixed == 100 && distinct == 60 && single == 0,
                "dupes/hardlink-reclaim",
                "alias=" + std::to_string(alias) + " mixed=" + std::to_string(mixed) +
                    " distinct=" + std::to_string(distinct));
        }

        // --only-ext: one normalised key, ".jpg" from " .JPG ", keeps both
        // spellings and drops the png that has the same length.
        {
            Tree t;
            fresh(t);
            const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
            put(t, a, L"one.jpg", 4096);
            put(t, a, L"two.JPG", 4096);
            put(t, a, L"three.png", 4096);
            DupOptions o;
            o.by = DupBy::size;
            o.include_only.exts = {" .JPG "};
            const auto g = find_duplicates(t, o);
            const bool ok = g.size() == 1 && at(g, 0) == 2;
            add(ok, "dupes/only-ext",
                "groups=" + std::to_string(g.size()) + " members=" + std::to_string(at(g, 0)));
        }
    }

    // A second name is not a second file: the rollup must agree with
    // ScanStats.files, which counts inodes (the API returned two
    // different `files` values for one scan).
    {
        Tree t;
        t.nodes[0].flags = NF_DIR;    // scan_dispatch() marks the root as a folder
        uint32_t d = t.add_node(0, L"d", 1, NF_DIR);
        uint32_t n1 = t.add_node(d, L"one.bin", 7, 0);
        t.nodes[n1].size = 4096;
        t.nodes[n1].alloc = 4096;
        uint32_t n2 = t.add_node(d, L"two.bin", 7, NF_HARDLINK);
        t.nodes[n2].size = 4096;      // stale bytes on a link name must be ignored
        t.aggregate();
        add(t.nodes[0].files == 1 && t.nodes[d].files == 1, "tree/hardlink-files",
            "files=" + std::to_string(t.nodes[0].files));
        add(t.nodes[0].size == 4096 && t.nodes[0].alloc == 4096, "tree/hardlink-size",
            "size=" + std::to_string(t.nodes[0].size));
        uint64_t banded = 0;
        for (const auto& b : by_age(t)) banded += b.second.second;
        add(banded == t.nodes[0].files, "tree/hardlink-ages", "files in the age bands=" + std::to_string(banded));
    }

    // The preview of a running scan: cells count into their parents, loose
    // files do not count twice, and a full level falls back to the parent.
    {
        LiveTotals live;
        LiveTotals::Cell* a = live.add(nullptr, L"a", 1, true);
        LiveTotals::Cell* b = live.add(a, L"b", 1, true);
        LiveTotals::count(b, 100, 128, 2, 1);
        LiveTotals::count(a, 10, 16, 1, 1);
        LiveTotals::count(nullptr, 1, 1, 1, 1);
        auto rows = live.rows();
        add(rows.size() == 2 && rows[0].parent == LiveTotals::kNone && rows[1].parent == rows[0].key &&
                rows[0].bytes == 110 && rows[0].alloc == 144 && rows[0].files == 3 && rows[0].dirs == 2 &&
                rows[1].bytes == 100,
            "live/rollup", "a=" + std::to_string(rows.empty() ? 0 : rows[0].bytes));
        size_t made = 1;
        while (made < LiveTotals::kMaxPerLevel && live.add(nullptr, L"x", 1, true)) ++made;
        add(made == LiveTotals::kMaxPerLevel && !live.add(nullptr, L"x", 1, true) && live.add(a, L"c", 1, true),
            "live/level-limit", "first level=" + std::to_string(made));
        live.clear();
        add(live.rows().empty() && live.add(nullptr, L"x", 1, true) != nullptr, "live/clear", "");
    }

    // Owner lookup against the directory this binary was loaded from: it always
    // exists and is readable, and it exercises the directory path (files go
    // through the same call).
    {
        std::vector<wchar_t> exe(MAX_PATH);
        DWORD n = GetModuleFileNameW(nullptr, exe.data(), (DWORD)exe.size());
        // Truncation is reported as "filled the buffer", so grow and retry.
        while (n == (DWORD)exe.size() && exe.size() < 32768) {
            exe.resize(exe.size() * 2);
            n = GetModuleFileNameW(nullptr, exe.data(), (DWORD)exe.size());
        }
        std::string dir;
        if (n == 0) {
            add(true, "owner_of_path/exe-dir", "skipped: GetModuleFileNameW failed");
        } else {
            std::wstring path(exe.data(), n);
            const size_t slash = path.find_last_of(L"\\/");
            if (slash != std::wstring::npos) path.resize(slash);
            dir = wide_to_utf8(path);
            const std::string owner = owner_of_path(dir);
            if (owner.empty()) {
                // Either the SID has no mapping on this machine or the volume
                // cannot report security (FAT, some network shares). Neither is
                // a bug in the helper, so report it and move on.
                add(true, "owner_of_path/exe-dir",
                    "skipped: owner unavailable for " + dir);
            } else if (owner.find('\\') == std::string::npos) {
                add(false, "owner_of_path/exe-dir", "no domain in '" + owner + "'");
            } else {
                add(true, "owner_of_path/exe-dir", owner);
            }
        }
    }

    // ------------------------------------------- full-content digest tests (D2)
    // Real files, real reads. The quick fingerprint samples head and tail only
    // once a file exceeds two 4 MiB windows, so two large files with identical
    // ends and a different middle would be reported as duplicates without a
    // full-content confirmation. These tests build exactly that case on disk
    // and pin the pipeline's answer, budget behaviour included.
    if (!hashx::selftest(report)) all = false;
    {
        std::vector<char> base(9 << 20), variant;
        uint32_t s = 0x12345678u;
        for (size_t i = 0; i < base.size(); ++i) {
            s = s * 1664525u + 1013904223u;
            base[i] = (char)(unsigned char)(s >> 24);
        }
        variant = base;
        const size_t mid = 4 << 20;
        for (size_t i = 0; i < 4096; ++i) variant[mid + i] ^= 0x5A;

        wchar_t tmpdir[MAX_PATH];
        const DWORD tn = GetTempPathW(MAX_PATH, tmpdir);
        std::wstring dir;
        bool dir_ok = tn > 0 && tn < MAX_PATH;
        if (dir_ok) {
            dir.assign(tmpdir, tn);
            if (!dir.empty() && dir.back() == VOLUNDEX_WSEP) dir.pop_back();
            dir += VOLUNDEX_LSEP L"volundex-selftest-dup-" + std::to_wstring(GetCurrentProcessId());
            dir_ok = CreateDirectoryW(dir.c_str(), nullptr) ||
                     GetLastError() == ERROR_ALREADY_EXISTS;
        }
        auto write_all = [&](const std::wstring& path, const std::vector<char>& data) {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return false;
            const DWORD want = (DWORD)data.size();
            DWORD got = 0;
            const BOOL ok = WriteFile(h, data.data(), want, &got, nullptr);
            CloseHandle(h);
            return ok && got == want;
        };
        bool files_ok = dir_ok;
        if (files_ok) {
            files_ok = write_all(dir + VOLUNDEX_LSEP L"base.bin", base) &&
                       write_all(dir + VOLUNDEX_LSEP L"copy.bin", base) &&
                       write_all(dir + VOLUNDEX_LSEP L"variant.bin", variant);
        }
        if (!files_ok) {
            add(true, "dupes/full-hash-suite", "skipped: scratch files could not be written");
        } else {
            Tree t;
            t.names.assign(dir);
            t.nodes[0].name_len = (uint32_t)dir.size();
            for (const wchar_t* name : {L"base.bin", L"copy.bin", L"variant.bin"}) {
                const uint32_t id = t.add_node(0, name, wcslen(name), 0);
                t.nodes[id].size = base.size();
                t.nodes[id].alloc = base.size();
                t.nodes[id].mtime = (int64_t)id;
            }

            // The files really do differ, in the one place the quick
            // fingerprint cannot see.
            const bool differ = std::memcmp(base.data() + mid, variant.data() + mid, 4096) != 0;
            add(differ, "dupes/fixture-middles-differ", "4 KiB at offset 4 MiB of 9 MiB");

            // The OLD evidence, shown: for a 9 MiB file the fingerprint reads
            // head and tail only, so base, copy AND variant all share one
            // fingerprint - exactly the false positive the fix removes.
            std::string fp[3];
            bool fps_ok = true;
            for (uint32_t i = 1; i <= 3; ++i)
                fps_ok &= content_fingerprint(t.path_of(i), t.nodes[i].size, fp[i - 1]);
            const bool fp_equal = fps_ok && fp[0] == fp[1] && fp[1] == fp[2];
            add(fp_equal, "dupes/quick-fp-false-positive",
                fp_equal ? ("base/copy/variant share " + fp[0].substr(0, 16) +
                            "... despite the middle diff")
                         : std::string("fingerprint unavailable"));

            // The NEW pipeline: size pre-filter, quick fingerprint, then a
            // full-content SHA-256 that keeps the true pair and refuses the
            // false one. Quick charges (3 x 8 MiB) plus full reads (2 x 9 MiB).
            {
                DupOptions o;                 // defaults: SHA-256 confirmation on
                DupRunStats st;
                const auto g = find_duplicates(t, o, &st);
                bool ok = g.size() == 1 && g[0].files.size() == 2 &&
                          g[0].proof == "full-sha256" &&
                          st.files_full_confirmed == 2 && st.files_quick_exact == 0 &&
                          st.files_probabilistic == 0 && !st.budget_exhausted &&
                          // 3 quick fingerprints (8 MiB each) + 3 full digests:
                          // the variant shares the quick fingerprint, so it is
                          // confirmed too - and then dropped as a singleton.
                          st.bytes_hashed == 3 * (8ull << 20) + 3 * base.size();
                bool no_variant = ok;
                for (const FileHit& f : g.empty() ? std::vector<FileHit>() : g[0].files)
                    if (f.path.find("variant") != std::string::npos) no_variant = false;
                add(ok && no_variant, "dupes/full-hash-splits",
                    "1 group, proof=full-sha256, 2 members, variant excluded, bytes_hashed=" +
                        std::to_string(st.bytes_hashed));
            }

            // The same confirmation under MD5, for the algorithm switch.
            {
                DupOptions o;
                o.full_algo = HashAlgo::md5;
                DupRunStats st;
                const auto g = find_duplicates(t, o, &st);
                const bool ok = g.size() == 1 && g[0].proof == "full-md5" &&
                                g[0].files.size() == 2 && st.files_full_confirmed == 2;
                add(ok, "dupes/full-hash-md5-option",
                    "proof=" + (g.empty() ? std::string("(none)") : g[0].proof));
            }

            // Budget exhaustion: hashing stops cleanly, the surviving group is
            // marked probabilistic and nothing is presented as proof.
            {
                DupOptions o;
                o.hash_byte_budget = 20ull << 20;   // two quick fingerprints fit
                DupRunStats st;
                const auto g = find_duplicates(t, o, &st);
                const bool ok = st.budget_exhausted && st.bytes_hashed == (16ull << 20) &&
                                g.size() == 1 && g[0].proof == "quick-sampled" &&
                                st.files_full_confirmed == 0 && st.files_probabilistic == 2;
                add(ok, "dupes/budget-exhaustion",
                    "stopped after 16 of 20 MiB, group marked quick-sampled, 0 confirmed");
            }

            // Partial confirmation: one member digested before the budget ran
            // out - the group says so, and the counts say which is which.
            // All three files share the quick fingerprint, so the quick group
            // has 3 members; the budget covers exactly one full digest.
            {
                DupOptions o;
                o.hash_byte_budget = 38ull << 20;   // 3x8 quick + 9 full + 5 spare
                DupRunStats st;
                const auto g = find_duplicates(t, o, &st);
                const bool ok = st.budget_exhausted && st.bytes_hashed == (33ull << 20) &&
                                g.size() == 1 && g[0].proof == "quick-sampled" &&
                                g[0].files.size() == 3 &&
                                st.files_full_confirmed == 1 && st.files_probabilistic == 2;
                add(ok, "dupes/budget-partial",
                    "1 of 3 members digested, group marked quick-sampled");
            }
        }

        // Sparse file read bound: 64 MiB logical, ~1 MiB allocated. The hash
        // loop requests exactly the logical size; the OS serves the holes as
        // zeros without materialising them, so the allocation must not grow
        // and the digest must match the same content hashed from memory.
        std::vector<char> pat;
        bool sparse_ok = files_ok;
        const std::wstring spath = dir + VOLUNDEX_LSEP L"sparse.bin";
        if (sparse_ok) {
            HANDLE h = CreateFileW(spath.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                   nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            sparse_ok = h != INVALID_HANDLE_VALUE;
            if (sparse_ok) {
                DWORD br = 0;
                sparse_ok &= DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0,
                                             nullptr, 0, &br, nullptr) != 0;
                if (sparse_ok) {
                    pat.resize(1 << 20);
                    uint32_t s2 = 0xCAFEBABEu;
                    for (size_t i = 0; i < pat.size(); ++i) {
                        s2 = s2 * 1664525u + 1013904223u;
                        pat[i] = (char)(unsigned char)(s2 >> 24);
                    }
                    LARGE_INTEGER li;
                    li.QuadPart = 32 << 20;
                    sparse_ok &= SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
                    DWORD w = 0;
                    sparse_ok &= WriteFile(h, pat.data(), (DWORD)pat.size(), &w, nullptr) &&
                                 w == pat.size();
                    li.QuadPart = 64 << 20;
                    // SetEndOfFile extends to the CURRENT file pointer, so the
                    // seek has to happen first: without it the file ends where
                    // the write stopped and the holes never exist.
                    sparse_ok &= SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != 0;
                    sparse_ok &= SetEndOfFile(h) != 0;
                }
                CloseHandle(h);
            }
        }
        if (!sparse_ok) {
            add(true, "hash/sparse-read-bound", "skipped: sparse fixture could not be created");
        } else {
            auto alloc_of = [&](const std::wstring& p) {
                DWORD high = 0;
                const DWORD low = GetCompressedFileSizeW(p.c_str(), &high);
                return ((uint64_t)high << 32) | low;
            };
            const uint64_t alloc_before = alloc_of(spath);
            std::string hex;
            uint64_t bytes_read = 0;
            const bool hashed = hash_full(wide_to_utf8(spath), HashAlgo::sha256, hex, bytes_read);
            const uint64_t alloc_after = alloc_of(spath);
            // Expected digest: the same logical content - 64 MiB, all zeros
            // except the 1 MiB pattern - hashed one-shot from memory.
            std::vector<char> logical(64ull << 20, 0);
            std::memcpy(logical.data() + (32 << 20), pat.data(), pat.size());
            const std::string want = hashx::sha256_hex(logical.data(), logical.size());
            const bool ok = hashed && bytes_read == (64ull << 20) && hex == want &&
                            alloc_before == alloc_after && alloc_before < (4ull << 20);
            char det[192];
            snprintf(det, sizeof det,
                     "alloc=%llu logical=%llu read=%llu alloc unchanged, digest matches one-shot",
                     (unsigned long long)alloc_before, 64ull << 20, (unsigned long long)bytes_read);
            add(ok, "hash/sparse-read-bound", det);
        }

        if (files_ok) {
            DeleteFileW((dir + VOLUNDEX_LSEP L"base.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"copy.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"variant.bin").c_str());
            DeleteFileW(spath.c_str());
            RemoveDirectoryW(dir.c_str());
        }
    }

    // Query language: parser, predicate, legacy-flag translation and the
    // include-only filters (implemented in query.cpp / this file).
    if (!query_selftest(report)) all = false;

    return all;
}

} // namespace volundex
