// Volundex - duplicate-folder search and the unique-files-only tree filter
// SPDX-License-Identifier: Apache-2.0
//
// The design contract (caps, error behaviour, hashing discipline) is
// documented in dupfolders.h; the two passes share one structure signature so
// "duplicate folder" cannot mean two different things inside this module.
#include "dupfolders.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace volundex {

namespace {

// ------------------------------------------------------------------- caps
// 0 in the options struct means "use the default". The defaults mirror the
// duplicate finder (50 groups) and the content-search budget (512 MiB).
constexpr size_t   kDefaultMaxDirs      = 200000;
constexpr uint64_t kDefaultHashBytes     = 512ull << 20;
constexpr size_t   kDefaultMaxGroups    = 50;
constexpr uint64_t kDefaultUniqueBudget  = 512ull << 20;
constexpr size_t   kDefaultUniqueFiles  = 65536;

// content_fingerprint's read pattern: the whole file up to 16 MiB, otherwise
// the two 4 MiB head/tail windows (8 MiB total). The charge against the hash
// budget is exactly the bytes the fingerprint will read - see tree.cpp.
constexpr uint64_t kFpWholeMax    = 16ull << 20;
constexpr uint64_t kFpWindowTotal = 8ull << 20;
uint64_t hash_charge(uint64_t size) {
    return size <= kFpWholeMax ? size : kFpWindowTotal;
}

// ASCII fold, the same rule the query engine applies (nothing here leaves the
// "C" locale, so narrow folding never touches UTF-8 continuation bytes).
inline char dfold(char c) {
#if defined(_WIN32)
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
#else
    return c;   // "README" and "readme" are two names
#endif
}

// ------------------------------------------------------------ sorted kids
struct Kid {
    std::string name;   // folded UTF-8 leaf name
    uint32_t id = 0;
    uint64_t size = 0;  // file bytes; a child dir's whole subtree size
    bool dir = false;
};

// Children in sibling order, folded names, bounds-checked like everywhere
// else in the engine (a damaged arena degrades to an empty name, never a
// read past the blob).
void kids_of(const Tree& t, uint32_t id, std::vector<Kid>& out) {
    out.clear();
    for (uint32_t c = t.nodes[id].first_child;
         c != Node::kNoNode && c < t.nodes.size(); c = t.nodes[c].next_sib) {
        const Node& n = t.nodes[c];
        Kid k;
        k.id = c;
        k.dir = n.is_dir();
        k.size = n.size;
        k.name = t.utf8_name(c);
        for (char& ch : k.name) ch = dfold(ch);
        out.push_back(std::move(k));
    }
}

// Folded-name order, so two copies of one directory produce identical
// signatures even when the engines listed their children differently. Ties
// (impossible on NTFS: same folded name cannot repeat in one dir) still get
// a deterministic order via size then id.
void sort_kids(std::vector<Kid>& kids) {
    std::sort(kids.begin(), kids.end(), [](const Kid& a, const Kid& b) {
        if (a.name != b.name) return a.name < b.name;
        if (a.dir != b.dir) return a.dir;
        if (a.size != b.size) return a.size < b.size;
        return a.id < b.id;
    });
}

// ------------------------------------------------------ structure signature
// Canonical preorder serialization of a directory's subtree, root name
// excluded (the copies being compared are named differently by definition).
// Every element is length-prefixed so no name byte can impersonate a
// delimiter; a file carries its size, a directory its child count, so the
// encoding is unambiguous without any closing marker.
//
//   element := u32 len, name bytes, 'f', u64 size     (file)
//            | u32 len, name bytes, 'd', u32 count    (directory, children follow)
//
// Built with an explicit stack: tree depth is user data, and a recursive walk
// over a deep arena is exactly the stack-overflow shape the query parser
// guards against.
void put_u32(std::string& s, uint32_t v) {
    s.append(reinterpret_cast<const char*>(&v), 4);
}
void put_u64(std::string& s, uint64_t v) {
    s.append(reinterpret_cast<const char*>(&v), 8);
}

void build_signature(const Tree& t, uint32_t dir, std::string& sig) {
    sig.clear();
    struct Frame { std::vector<Kid> kids; size_t idx = 0; };
    std::vector<Frame> st;
    std::vector<Kid> top;
    kids_of(t, dir, top);
    sort_kids(top);
    put_u32(sig, (uint32_t)top.size());
    st.push_back(Frame{std::move(top), 0});
    while (!st.empty()) {
        Frame& f = st.back();
        if (f.idx >= f.kids.size()) { st.pop_back(); continue; }
        const Kid k = f.kids[f.idx];
        ++f.idx;
        put_u32(sig, (uint32_t)k.name.size());
        sig.append(k.name);
        if (k.dir) {
            sig.push_back('d');
            std::vector<Kid> kk;
            kids_of(t, k.id, kk);
            sort_kids(kk);
            put_u32(sig, (uint32_t)kk.size());
            st.push_back(Frame{std::move(kk), 0});   // f not touched after this
        } else {
            sig.push_back('f');
            put_u64(sig, k.size);
        }
    }
}

// ------------------------------------------------------- content comparison
// One memo entry per node id: the fingerprint hex, or "" for a file that
// could not be hashed (also memoised, so a vanished file is not retried on
// every pair it appears in). This is what makes "never hash the same content
// twice" true across groups - a nested duplicate pair's files are hashed by
// the parent's comparison and served from the memo by the child's.
std::string hash_of(const Tree& t, uint32_t id, uint64_t size,
                    std::unordered_map<uint32_t, std::string>& memo,
                    uint64_t& bytes_hashed, uint64_t budget, bool& latched,
                    uint64_t& memo_hits) {
    auto it = memo.find(id);
    if (it != memo.end()) {
        ++memo_hits;
        return it->second;
    }
    if (bytes_hashed >= budget || bytes_hashed + hash_charge(size) > budget) {
        latched = true;   // clean stop: the caller reports the cap
        return {};
    }
    std::string h;
    if (!content_fingerprint(t.path_of(id), size, h)) {
        memo.emplace(id, std::string());
        return {};
    }
    bytes_hashed += hash_charge(size);
    memo.emplace(id, h);
    return h;
}

// Lockstep walk over two structurally-identical directories: same folded
// names, same kinds, same sizes (re-verified cheaply as we go), and - for
// files - the same fingerprint. Cloud placeholders are refused up front: their
// bytes live in the cloud, so equality is unprovable without paying for a
// download, and an unprovable pair is not reported.
bool dirs_content_equal(const Tree& t, uint32_t a, uint32_t b,
                        std::unordered_map<uint32_t, std::string>& memo,
                        uint64_t& bytes_hashed, uint64_t budget, bool& latched,
                        uint64_t& files_compared, uint64_t& memo_hits) {
    struct Frame { std::vector<Kid> a, b; size_t idx = 0; };
    std::vector<Frame> st;
    std::vector<Kid> ka, kb;
    kids_of(t, a, ka); sort_kids(ka);
    kids_of(t, b, kb); sort_kids(kb);
    if (ka.size() != kb.size()) return false;
    st.push_back(Frame{std::move(ka), std::move(kb), 0});
    while (!st.empty()) {
        Frame& f = st.back();
        if (f.idx >= f.a.size()) { st.pop_back(); continue; }
        const Kid x = f.a[f.idx], y = f.b[f.idx];
        ++f.idx;
        if (x.name != y.name || x.dir != y.dir || x.size != y.size) return false;
        if (x.dir) {
            std::vector<Kid> xa, xb;
            kids_of(t, x.id, xa); sort_kids(xa);
            kids_of(t, y.id, xb); sort_kids(xb);
            if (xa.size() != xb.size()) return false;
            st.push_back(Frame{std::move(xa), std::move(xb), 0});
            continue;
        }
        ++files_compared;
        if (node_is_cloud_placeholder(t.nodes[x.id]) ||
            node_is_cloud_placeholder(t.nodes[y.id]))
            return false;
        const std::string hx =
            hash_of(t, x.id, x.size, memo, bytes_hashed, budget, latched, memo_hits);
        if (latched) return false;
        const std::string hy =
            hash_of(t, y.id, y.size, memo, bytes_hashed, budget, latched, memo_hits);
        if (latched) return false;
        if (hx.empty() || hy.empty() || hx != hy) return false;
    }
    return true;
}

} // namespace

// ------------------------------------------------------- duplicate folders
bool find_duplicate_folders(const Tree& t, const DupFolderOptions& opt,
                            std::vector<DupFolderGroup>& out, DupFolderStats* stats,
                            std::string& err) {
    out.clear();
    err.clear();
    DupFolderStats st{};
    if (t.nodes.size() < 2) {
        if (stats) *stats = st;
        return true;
    }
    const size_t max_dirs = opt.max_dirs ? opt.max_dirs : kDefaultMaxDirs;
    const uint64_t max_hash = opt.max_hash_bytes ? opt.max_hash_bytes : kDefaultHashBytes;
    const size_t max_groups = opt.max_groups ? opt.max_groups : kDefaultMaxGroups;

    // ---- 1. candidates ------------------------------------------------------
    // Directories only (reparse points excluded: a junction is a name for
    // somewhere else, not a copy), and only those with something to compare:
    // a dir with no files or no bytes cannot waste anything. The cap is on
    // directories examined; hitting it with candidates still unexamined is
    // the documented clean stop with an error.
    std::vector<uint32_t> dirs;
    for (uint32_t i = 0; i < (uint32_t)t.nodes.size(); ++i) {
        const Node& n = t.nodes[i];
        if (i == t.root || !n.is_dir() || (n.flags & NF_REPARSE)) continue;
        if (n.files == 0 || n.size == 0) continue;
        if (dirs.size() >= max_dirs) {
            err = "duplicate-folder search stopped: reached the " +
                  std::to_string(max_dirs) + " directory cap while collecting "
                  "candidates (raise DupFolderOptions::max_dirs)";
            if (stats) *stats = st;
            return false;
        }
        ++st.dirs_examined;
        dirs.push_back(i);
    }

    // ---- 2. cheap buckets, then full signatures -----------------------------
    // Bucketing by (files, dirs, size) first keeps signature building off the
    // overwhelmingly common case - directories that cannot possibly match
    // anything. Only dirs that share the cheap key pay for a signature.
    struct Key {
        uint64_t files, dirs_n, size;
        bool operator==(const Key& o) const {
            return files == o.files && dirs_n == o.dirs_n && size == o.size;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = k.files * 0x9E3779B97F4A7C15ull ^ k.dirs_n * 0xFF51AFD7ED558CCDull ^
                         (k.size + 0x517CC1B727220A95ull);
            h ^= h >> 33;
            h *= 0xFF51AFD7ED558CCDull;
            h ^= h >> 29;
            return (size_t)h;
        }
    };
    std::unordered_map<Key, std::vector<uint32_t>, KeyHash> cheap;
    for (uint32_t d : dirs) {
        const Node& n = t.nodes[d];
        cheap[Key{n.files, n.dirs, n.size}].push_back(d);
    }

    std::unordered_map<std::string, std::vector<uint32_t>> sigmap;
    std::string sig;
    for (auto& kv : cheap) {
        if (kv.second.size() < 2) continue;
        for (uint32_t d : kv.second) {
            build_signature(t, d, sig);
            sigmap[sig].push_back(d);
        }
    }

    // ---- 3. content pass and group assembly ---------------------------------
    std::unordered_map<uint32_t, std::string> memo;
    bool latched = false;
    std::vector<DupFolderGroup> found;
    for (auto& kv : sigmap) {
        const std::vector<uint32_t>& members = kv.second;
        if (members.size() < 2) continue;
        std::vector<uint32_t> ok;
        if (opt.verify_content) {
            ok.push_back(members[0]);
            for (size_t k = 1; k < members.size() && !latched; ++k) {
                if (dirs_content_equal(t, members[0], members[k], memo, st.bytes_hashed,
                                       max_hash, latched, st.files_compared, st.memo_hits))
                    ok.push_back(members[k]);
            }
            if (latched) break;
        } else {
            ok = members;
        }
        if (ok.size() < 2) continue;
        DupFolderGroup g;
        g.dirs = ok;
        g.size = t.nodes[ok[0]].size;   // equal across members: the signature
        g.files = t.nodes[ok[0]].files; // pins every file size in the subtree
        g.wasted = g.size * (uint64_t)(ok.size() - 1);
        g.content_verified = opt.verify_content;
        for (uint32_t id : ok) g.paths.push_back(t.path_of(id));
        found.push_back(std::move(g));
    }
    if (latched) {
        // Clean stop at the hashing cap: no partial answer that silently
        // under-reports, just the error naming the cap.
        err = "duplicate-folder search stopped: content hashing reached the " +
              std::to_string(max_hash) +
              "-byte cap (raise DupFolderOptions::max_hash_bytes)";
        out.clear();
        if (stats) *stats = st;
        return false;
    }

    // ---- 4. rank and cap ----------------------------------------------------
    // Largest waste first; ties break on the reference path so the output
    // order does not depend on hash-map iteration order. Nested groups are
    // reported as-is: a duplicated parent and its duplicated children are
    // each real answers, but their wasted bytes overlap - the CLI should say
    // so when it sums them.
    std::sort(found.begin(), found.end(),
              [](const DupFolderGroup& a, const DupFolderGroup& b) {
                  if (a.wasted != b.wasted) return a.wasted > b.wasted;
                  if (a.paths.size() != b.paths.size() || a.paths.empty()) return false;
                  return a.paths[0] < b.paths[0];
              });
    if (found.size() > max_groups) found.resize(max_groups);
    out = std::move(found);
    if (stats) *stats = st;
    return true;
}

// ------------------------------------------------------------- unique-only
bool tree_apply_unique_only(Tree& t, const UniqueOnlyOptions& opt, ScanStats* stats,
                            bool* budget_exhausted) {
    if (budget_exhausted) *budget_exhausted = false;
    if (t.nodes.size() <= 1) return true;
    const uint64_t budget = opt.hash_byte_budget ? opt.hash_byte_budget : kDefaultUniqueBudget;
    const size_t file_cap = opt.hash_file_cap ? opt.hash_file_cap : kDefaultUniqueFiles;

    // ---- 1. files bucketed by size ------------------------------------------
    // Hardlink names, reparse points and cloud placeholders never enter the
    // buckets: a hardlink name is an alias for already-counted space (the
    // duplicate finder skips them for the same reason), a reparse point's
    // target is outside the scan, and hashing a placeholder downloads it.
    std::unordered_map<uint64_t, std::vector<uint32_t>> by_size;
    for (uint32_t i = 0; i < (uint32_t)t.nodes.size(); ++i) {
        const Node& n = t.nodes[i];
        if (i == t.root || n.is_dir()) continue;
        if (n.flags & (NF_HARDLINK | NF_CLOUD | NF_REPARSE)) continue;
        by_size[n.size].push_back(i);
    }

    // ---- 2. settle every shared-size group by content -----------------------
    // A size seen once is unique outright - no I/O at all. Sizes seen more
    // than once are grouped by fingerprint; each file is hashed at most once
    // (memo per node id). A file that cannot be hashed, or that is never
    // hashed because the budget ran out first, stays: the mode only removes
    // what it can prove is duplicated.
    std::unordered_map<uint32_t, std::string> memo;
    std::unordered_set<uint32_t> dropped;
    uint64_t bytes_hashed = 0;
    size_t files_hashed = 0;
    bool latched = false;
    for (auto& kv : by_size) {
        if (kv.second.size() < 2) continue;
        std::unordered_map<std::string, size_t> counts;
        for (uint32_t id : kv.second) {
            if (latched) break;
            std::string h;
            auto mit = memo.find(id);
            if (mit != memo.end()) {
                h = mit->second;
            } else {
                const uint64_t charge = hash_charge(t.nodes[id].size);
                if (bytes_hashed >= budget || bytes_hashed + charge > budget ||
                    files_hashed >= file_cap) {
                    latched = true;
                    break;
                }
                if (content_fingerprint(t.path_of(id), t.nodes[id].size, h)) {
                    bytes_hashed += charge;
                    ++files_hashed;
                    memo.emplace(id, h);
                } else {
                    memo.emplace(id, std::string());   // unhashable: stays
                    h.clear();
                }
            }
            if (!h.empty()) ++counts[h];
        }
        for (uint32_t id : kv.second) {
            const auto mit = memo.find(id);
            if (mit == memo.end()) continue;        // never hashed (latched): stays
            if (mit->second.empty()) continue;      // unhashable: stays
            if (counts[mit->second] >= 2) dropped.insert(id);
        }
    }
    if (budget_exhausted) *budget_exhausted = latched;
    if (dropped.empty()) return true;

    // A weightless alias of a removed owner must not survive as a
    // zero-byte "unique" file. It was never in the file or byte totals.
    for (const Tree::Link& link : t.links)
        if (link.name < t.nodes.size() && dropped.count(link.owner) &&
            (t.nodes[link.name].flags & NF_HARDLINK))
            dropped.insert(link.name);

    // ---- 3. rebuild the arena ------------------------------------------------
    // Same mechanics as tree_apply_include_only(): compact the survivors,
    // remap parents, reset the root rollup (aggregate() leaves it untouched),
    // re-aggregate.
    const uint32_t n = (uint32_t)t.nodes.size();
    std::vector<uint32_t> remap(n, Node::kNoNode);
    std::vector<Node> keep;
    std::wstring names_new;
    keep.reserve(n - dropped.size());
    names_new.reserve(t.names.size());
    uint64_t dropped_files = 0, dropped_bytes = 0;

    for (uint32_t i = 0; i < n; ++i) {
        const Node& node = t.nodes[i];
        if (dropped.count(i)) {
            if (!(node.flags & NF_HARDLINK)) {
                ++dropped_files;
                dropped_bytes += node.size;
            }
            continue;
        }
        remap[i] = (uint32_t)keep.size();
        Node c = node;
        const uint32_t src_off = c.name_off, src_len = c.name_len;
        c.name_off = (uint32_t)names_new.size();
        if (src_off <= t.names.size() && src_len <= t.names.size() - src_off) {
            names_new.append(t.names, src_off, src_len);
        } else {
            c.name_len = 0;
        }
        keep.push_back(c);
    }
    for (Node& c : keep) {
        if (c.parent < n && remap[c.parent] != Node::kNoNode)
            c.parent = remap[c.parent];
        else
            c.parent = remap[t.root] != Node::kNoNode ? remap[t.root] : 0;
    }
    // The list of hard-link names holds node ids, which have just moved.
    std::vector<Tree::Link> links_new;
    for (const Tree::Link& l : t.links)
        if (l.name < n && l.owner < n && remap[l.name] != Node::kNoNode &&
            remap[l.owner] != Node::kNoNode)
            links_new.push_back({remap[l.name], remap[l.owner]});
    t.links = std::move(links_new);
    t.nodes = std::move(keep);
    t.names = std::move(names_new);
    t.root = remap[t.root] != Node::kNoNode ? remap[t.root] : 0;
    {
        Node& r = t.nodes[t.root];
        r.size = 0;
        r.alloc = 0;
        r.files = 0;
        r.dirs = 0;
    }
    t.aggregate();

    if (stats) {
        stats->filtered.fetch_add(dropped_files, std::memory_order_relaxed);
        stats->files.fetch_sub(dropped_files, std::memory_order_relaxed);
        stats->bytes.fetch_sub(dropped_bytes, std::memory_order_relaxed);
    }
    return true;
}

// ------------------------------------------------------------------ selftest
bool dupfolders_selftest(std::string& report) {
    bool all = true;
    auto add = [&](bool ok, const std::string& name, const std::string& detail = {}) {
        report += ok ? "PASS " : "FAIL ";
        report += name;
        if (!detail.empty()) {
            report += ' ';
            report += detail;
        }
        report += '\n';
        if (!ok) all = false;
    };

    const int64_t now = (int64_t)time(nullptr);

    // ------------------------------------------- in-memory trees (no hashing)
    // The structure+sizes criterion is pure tree arithmetic, so the core
    // cases never touch the disk: verify_content is off and every file's
    // content would be unreadable anyway.
    auto run = [&](const Tree& t, const DupFolderOptions& opt,
                   std::vector<DupFolderGroup>& out, DupFolderStats* st,
                   std::string& err) {
        return find_duplicate_folders(t, opt, out, st, err);
    };
    DupFolderOptions mem_opt;
    mem_opt.verify_content = false;

    // Case 1: two identical dirs match; a third with one different size does
    // not join. A: {one.txt 100, two.txt 200}, B: same, C: {100, 999}.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        uint32_t a = t.add_node(0, L"A", 1, NF_DIR);
        uint32_t b = t.add_node(0, L"B", 1, NF_DIR);
        uint32_t c = t.add_node(0, L"C", 1, NF_DIR);
        uint32_t af1 = t.add_node(a, L"one.txt", 7, 0);
        uint32_t af2 = t.add_node(a, L"two.txt", 7, 0);
        uint32_t bf1 = t.add_node(b, L"one.txt", 7, 0);
        uint32_t bf2 = t.add_node(b, L"two.txt", 7, 0);
        uint32_t cf1 = t.add_node(c, L"one.txt", 7, 0);
        uint32_t cf2 = t.add_node(c, L"two.txt", 7, 0);
        t.nodes[af1].size = 100;   // A/one.txt
        t.nodes[af2].size = 200;   // A/two.txt
        t.nodes[bf1].size = 100;
        t.nodes[bf2].size = 200;
        t.nodes[cf1].size = 100;
        t.nodes[cf2].size = 999;   // the one difference
        t.aggregate();

        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool okrun = run(t, mem_opt, out, &st, err);
        bool ok = okrun && err.empty() && out.size() == 1 && out[0].dirs.size() == 2 &&
                  out[0].size == 300 && out[0].files == 2 && out[0].wasted == 300 &&
                  !out[0].content_verified;
        if (ok) {
            const bool has_a = out[0].paths[0].find(VOLUNDEX_SEP "A") != std::string::npos ||
                               out[0].paths[1].find(VOLUNDEX_SEP "A") != std::string::npos;
            ok = has_a;
        }
        add(ok, "dupfolders/identical-match",
            okrun ? ("groups=" + std::to_string(out.size())) : err);
        add(okrun && out.size() == 1 && out[0].paths[0].find(VOLUNDEX_SEP "C") == std::string::npos &&
                out[0].paths[1].find(VOLUNDEX_SEP "C") == std::string::npos,
            "dupfolders/one-file-difference-excluded", {});
    }

    // Case 2: same cheap key (files, dirs, size), different structure -> the
    // signature separates them. A: {p 10, q 10}, B: {p 20, q 0}.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        uint32_t a = t.add_node(0, L"A", 1, NF_DIR);
        uint32_t b = t.add_node(0, L"B", 1, NF_DIR);
        uint32_t ap = t.add_node(a, L"p", 1, 0);
        uint32_t aq = t.add_node(a, L"q", 1, 0);
        uint32_t bp = t.add_node(b, L"p", 1, 0);
        uint32_t bq = t.add_node(b, L"q", 1, 0);
        t.nodes[ap].size = 10;
        t.nodes[aq].size = 10;
        t.nodes[bp].size = 20;
        t.nodes[bq].size = 0;
        t.aggregate();
        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool ok = run(t, mem_opt, out, &st, err) && out.empty();
        add(ok, "dupfolders/same-cheap-key-differs", ok ? "" : "groups=" + std::to_string(out.size()));
    }

    // Case 3: nested duplicates - the parent pair and each child pair are all
    // reported, ranked by waste. A{X{f 10}, Y{g 20}}, B{X{f 10}, Y{g 20}}.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        uint32_t a = t.add_node(0, L"A", 1, NF_DIR);
        uint32_t b = t.add_node(0, L"B", 1, NF_DIR);
        uint32_t ax = t.add_node(a, L"X", 1, NF_DIR);
        uint32_t ay = t.add_node(a, L"Y", 1, NF_DIR);
        uint32_t bx = t.add_node(b, L"X", 1, NF_DIR);
        uint32_t by = t.add_node(b, L"Y", 1, NF_DIR);
        uint32_t af = t.add_node(ax, L"f", 1, 0);
        uint32_t ag = t.add_node(ay, L"g", 1, 0);
        uint32_t bf = t.add_node(bx, L"f", 1, 0);
        uint32_t bg = t.add_node(by, L"g", 1, 0);
        t.nodes[af].size = 10;
        t.nodes[bf].size = 10;
        t.nodes[ag].size = 20;
        t.nodes[bg].size = 20;
        t.aggregate();
        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool okrun = run(t, mem_opt, out, &st, err);
        const bool ok = okrun && out.size() == 3 && out[0].wasted == 30 &&
                        out[1].wasted == 20 && out[2].wasted == 10;
        add(ok, "dupfolders/nested-groups-ranked",
            ok ? "" : "groups=" + std::to_string(out.size()) +
                           " w0=" + std::to_string(okrun && out.size() > 0 ? out[0].wasted : 0));
    }

    // Case 4: reparse directories are excluded.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        uint32_t a = t.add_node(0, L"A", 1, NF_DIR | NF_REPARSE);
        uint32_t b = t.add_node(0, L"B", 1, NF_DIR);
        uint32_t f = t.add_node(a, L"f", 1, 0);
        (void)f;
        uint32_t g = t.add_node(b, L"f", 1, 0);
        t.nodes[f].size = 10;
        t.nodes[g].size = 10;
        t.aggregate();
        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool ok = run(t, mem_opt, out, &st, err) && out.empty();
        add(ok, "dupfolders/reparse-skipped", {});
    }

    // Case 5: the directory cap stops the search with an error and an empty
    // result - the documented clean stop.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        for (int k = 0; k < 3; ++k) {
            const std::wstring nm = std::wstring(1, wchar_t(L'D' + k));
            uint32_t d = t.add_node(0, nm.c_str(), 1, NF_DIR);
            uint32_t f = t.add_node(d, L"f", 1, 0);
            t.nodes[f].size = 10;
        }
        t.aggregate();
        DupFolderOptions opt = mem_opt;
        opt.max_dirs = 1;
        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool ok = !run(t, opt, out, &st, err) && out.empty() &&
                        err.find("directory cap") != std::string::npos &&
                        st.dirs_examined == 1;
        add(ok, "dupfolders/dir-cap-error", err);
    }

    // Case 6: the group cap keeps only the largest-waste group.
    {
        Tree t;
        t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
        t.nodes[0].name_len = 3;
        uint32_t a = t.add_node(0, L"A", 1, NF_DIR);
        uint32_t b = t.add_node(0, L"B", 1, NF_DIR);
        uint32_t p = t.add_node(0, L"P", 1, NF_DIR);
        uint32_t q = t.add_node(0, L"Q", 1, NF_DIR);
        uint32_t f1 = t.add_node(a, L"f", 1, 0);
        t.nodes[f1].size = 10;
        uint32_t f2 = t.add_node(b, L"f", 1, 0);
        t.nodes[f2].size = 10;
        uint32_t f3 = t.add_node(p, L"g", 1, 0);
        t.nodes[f3].size = 500;
        uint32_t f4 = t.add_node(q, L"g", 1, 0);
        t.nodes[f4].size = 500;
        t.aggregate();
        DupFolderOptions opt = mem_opt;
        opt.max_groups = 1;
        std::vector<DupFolderGroup> out;
        DupFolderStats st;
        std::string err;
        const bool ok = run(t, opt, out, &st, err) && out.size() == 1 && out[0].wasted == 500;
        add(ok, "dupfolders/group-cap-ranked", ok ? "" : err);
    }

    // --------------------------------------------- content pass (real I/O)
    // verify_content=true needs readable files, so this half mirrors the
    // query suite's temp-dir fixture pattern: a fresh directory under the
    // user's temp path, deleted again afterwards.
    {
        wchar_t tempBase[MAX_PATH + 1] = {0};
        std::wstring dir;
        bool disk_ok = GetTempPathW(MAX_PATH, tempBase) > 0;
        if (disk_ok) {
            const std::wstring base = std::wstring(tempBase) + L"volundex_dupselftest_" +
                                      std::to_wstring(GetCurrentProcessId());
            for (int k = 0; k < 16 && dir.empty(); ++k) {
                const std::wstring cand =
                    k == 0 ? base : base + L"_" + std::to_wstring(k);
                if (CreateDirectoryW(cand.c_str(), nullptr)) dir = cand;
            }
            disk_ok = !dir.empty();
        }
        if (!disk_ok) {
            add(false, "dupfolders/content-disk-setup", "could not create a temp directory");
        } else {
            auto put = [&](const std::wstring& rel, const std::string& bytes) {
                const std::wstring full = dir + VOLUNDEX_LSEP + rel;
                HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
                DWORD wrote = 0;
                const bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(),
                                          &wrote, nullptr) && wrote == bytes.size();
                CloseHandle(h);
                return ok;
            };
            const std::string payload(4096, 'p');
            const std::string other(4096, 'o');
            bool wrote_all = CreateDirectoryW((dir + VOLUNDEX_LSEP L"m1").c_str(), nullptr) ||
                             GetLastError() == ERROR_ALREADY_EXISTS;
            wrote_all = wrote_all &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"m2").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS) &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"m3").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS) &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"n1").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS) &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"n2").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS) &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"n1" VOLUNDEX_LSEP L"inner").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS) &&
                        (CreateDirectoryW((dir + VOLUNDEX_LSEP L"n2" VOLUNDEX_LSEP L"inner").c_str(), nullptr) ||
                         GetLastError() == ERROR_ALREADY_EXISTS);
            wrote_all = wrote_all && put(L"m1" VOLUNDEX_LSEP L"data.bin", payload) &&
                        put(L"m2" VOLUNDEX_LSEP L"data.bin", payload) && put(L"m3" VOLUNDEX_LSEP L"data.bin", other);
            wrote_all = wrote_all && put(L"n1" VOLUNDEX_LSEP L"inner" VOLUNDEX_LSEP L"d.bin", payload) &&
                        put(L"n2" VOLUNDEX_LSEP L"inner" VOLUNDEX_LSEP L"d.bin", payload) &&
                        put(L"n1" VOLUNDEX_LSEP L"x.bin", payload) && put(L"n2" VOLUNDEX_LSEP L"x.bin", payload);

            if (!wrote_all) {
                add(false, "dupfolders/content-disk-setup", "a fixture file could not be written");
            } else {
                // Case 7: same size, different bytes -> the fingerprint splits
                // them, so only m1 and m2 form a verified group.
                Tree t;
                t.names.assign(dir.c_str(), (unsigned)dir.size());
                t.nodes[0].name_len = (unsigned)dir.size();
                uint32_t m1 = t.add_node(0, L"m1", 2, NF_DIR);
                uint32_t m2 = t.add_node(0, L"m2", 2, NF_DIR);
                uint32_t m3 = t.add_node(0, L"m3", 2, NF_DIR);
                for (uint32_t d : {m1, m2, m3}) {
                    uint32_t f = t.add_node(d, L"data.bin", 8, 0);
                    t.nodes[f].size = 4096;
                    t.nodes[f].mtime = now;
                }
                t.aggregate();
                DupFolderOptions opt;   // verify_content = true
                std::vector<DupFolderGroup> out;
                DupFolderStats st;
                std::string err;
                const bool okrun = find_duplicate_folders(t, opt, out, &st, err);
                bool ok = okrun && out.size() == 1 && out[0].dirs.size() == 2 &&
                          out[0].content_verified && out[0].wasted == 4096;
                // m1, m2 and m3 each hashed exactly once: 3 x 4096 bytes; the
                // m1-vs-m3 comparison then serves m1 from the memo (1 hit).
                ok = ok && st.bytes_hashed == 3ull * 4096 && st.memo_hits == 1;
                add(ok, "dupfolders/content-splits-differing",
                    ok ? ("bytes=" + std::to_string(st.bytes_hashed)) :
                         ("groups=" + std::to_string(out.size()) + " dirs=" +
                          (out.empty() ? "-" : std::to_string(out[0].dirs.size())) +
                          " wasted=" + (out.empty() ? "-" : std::to_string(out[0].wasted)) +
                          " bytes=" + std::to_string(st.bytes_hashed) +
                          " memo=" + std::to_string(st.memo_hits) + " " + err));

                // Case 8: nested duplicates hash each distinct file exactly
                // once. The parent comparison hashes all four files; the two
                // child groups then hit the memo instead of re-hashing.
                Tree nt;
                nt.names.assign(dir.c_str(), (unsigned)dir.size());
                nt.nodes[0].name_len = (unsigned)dir.size();
                for (int s = 1; s <= 2; ++s) {
                    const std::wstring outer = L"n" + std::to_wstring(s);
                    uint32_t o = nt.add_node(0, outer.c_str(), 2, NF_DIR);
                    uint32_t in = nt.add_node(o, L"inner", 5, NF_DIR);
                    uint32_t d = nt.add_node(in, L"d.bin", 5, 0);
                    uint32_t x = nt.add_node(o, L"x.bin", 5, 0);
                    nt.nodes[d].size = 4096;
                    nt.nodes[x].size = 4096;
                    nt.nodes[d].mtime = now;
                    nt.nodes[x].mtime = now;
                }
                nt.aggregate();
                std::vector<DupFolderGroup> nout;
                DupFolderStats nst;
                std::string nerr;
                const bool nokrun = find_duplicate_folders(nt, opt, nout, &nst, nerr);
                // Two groups (n1~n2 waste 8192, inner~inner 4096 - x.bin is a
                // file, not a directory); four files hashed once each =
                // 16384 bytes, and every later comparison is served from the
                // memo: 2 hits, whichever order the groups come in.
                const bool nok = nokrun && nout.size() == 2 &&
                                 nout[0].wasted == 8192 && nst.bytes_hashed == 4ull * 4096 &&
                                 nst.memo_hits == 2;
                add(nok, "dupfolders/content-memo-nested",
                    nok ? ("bytes=" + std::to_string(nst.bytes_hashed) +
                           " memo=" + std::to_string(nst.memo_hits)) :
                          ("groups=" + std::to_string(nout.size()) +
                           " wasted0=" + (nout.empty() ? "-" : std::to_string(nout[0].wasted)) +
                           " bytes=" + std::to_string(nst.bytes_hashed) +
                           " compared=" + std::to_string(nst.files_compared) +
                           " memo=" + std::to_string(nst.memo_hits) + " " + nerr));

                // Case 9: the hashing cap is a clean stop with an error.
                DupFolderOptions bopt;
                bopt.max_hash_bytes = 1;
                std::vector<DupFolderGroup> bout;
                DupFolderStats bst;
                std::string berr;
                const bool bok = !find_duplicate_folders(t, bopt, bout, &bst, berr) &&
                                 bout.empty() && berr.find("byte cap") != std::string::npos;
                add(bok, "dupfolders/hash-cap-error", berr);
            }
            // Best-effort cleanup.
            DeleteFileW((dir + VOLUNDEX_LSEP L"m1" VOLUNDEX_LSEP L"data.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"m2" VOLUNDEX_LSEP L"data.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"m3" VOLUNDEX_LSEP L"data.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"n1" VOLUNDEX_LSEP L"inner" VOLUNDEX_LSEP L"d.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"n2" VOLUNDEX_LSEP L"inner" VOLUNDEX_LSEP L"d.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"n1" VOLUNDEX_LSEP L"x.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"n2" VOLUNDEX_LSEP L"x.bin").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"n1" VOLUNDEX_LSEP L"inner").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"n2" VOLUNDEX_LSEP L"inner").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"m1").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"m2").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"m3").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"n1").c_str());
            RemoveDirectoryW((dir + VOLUNDEX_LSEP L"n2").c_str());
            RemoveDirectoryW(dir.c_str());
        }
    }

    // ------------------------------------------------- unique-files-only mode
    // Also needs real files: only sizes are in-memory, the (size, hash) test
    // reads bytes.
    {
        wchar_t tempBase[MAX_PATH + 1] = {0};
        std::wstring dir;
        bool disk_ok = GetTempPathW(MAX_PATH, tempBase) > 0;
        if (disk_ok) {
            const std::wstring base = std::wstring(tempBase) + L"volundex_uniqselftest_" +
                                      std::to_wstring(GetCurrentProcessId());
            for (int k = 0; k < 16 && dir.empty(); ++k) {
                const std::wstring cand =
                    k == 0 ? base : base + L"_" + std::to_wstring(k);
                if (CreateDirectoryW(cand.c_str(), nullptr)) dir = cand;
            }
            disk_ok = !dir.empty();
        }
        if (!disk_ok) {
            add(false, "unique/disk-setup", "could not create a temp directory");
        } else {
            auto put = [&](const std::wstring& name, const std::string& bytes) {
                const std::wstring full = dir + VOLUNDEX_LSEP + name;
                HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
                DWORD wrote = 0;
                const bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(),
                                          &wrote, nullptr) && wrote == bytes.size();
                CloseHandle(h);
                return ok;
            };
            bool wrote_all = put(L"u1.bin", "duplicate-content-100") &&
                             put(L"u2.bin", "duplicate-content-100") &&
                             put(L"u3.bin", "duplicate-content-100") &&
                             put(L"v.bin", std::string(777, 'v')) &&
                             put(L"w1.bin", "same-length-A") && put(L"w2.bin", "same-length-B");
            if (!wrote_all) {
                add(false, "unique/disk-setup", "a fixture file could not be written");
            } else {
                auto build = [&]() {
                    Tree t;
                    t.names.assign(dir.c_str(), (unsigned)dir.size());
                    t.nodes[0].name_len = (unsigned)dir.size();
                    const struct { const wchar_t* n; uint64_t size; } fx[] = {
                        {L"u1.bin", 21}, {L"u2.bin", 21}, {L"u3.bin", 21},
                        {L"v.bin", 777}, {L"w1.bin", 13}, {L"w2.bin", 13},
                    };
                    for (const auto& f : fx) {
                        uint32_t id = t.add_node(0, f.n, (unsigned)wcslen(f.n), 0);
                        t.nodes[id].size = f.size;
                        t.nodes[id].mtime = now;
                    }
                    t.aggregate();
                    return t;
                };

                // Case 10: every copy of duplicated content goes - not all
                // but one - because the mode keeps only files whose
                // (size, hash) appears exactly once. Unique sizes and
                // same-size-different-content files stay.
                {
                    Tree linked = build();
                    auto removed = linked.add_node(0, L"alias-u", 7, NF_HARDLINK);
                    auto kept = linked.add_node(0, L"alias-v", 7, NF_HARDLINK);
                    linked.links = {{removed, 1}, {kept, 4}};
                    ScanStats counters;
                    counters.files = 6;
                    counters.bytes = 866;
                    bool done = tree_apply_unique_only(linked, UniqueOnlyOptions{}, &counters, nullptr);
                    add(done && linked.nodes.size() == 5 && linked.names.find(L"alias-u") == std::wstring::npos,
                        "unique/no-orphan-alias", {});
                    add(done && linked.links.size() == 1 && linked.name_of(linked.links[0].name) == L"alias-v" &&
                        linked.name_of(linked.links[0].owner) == L"v.bin", "unique/surviving-alias-remapped", {});
                    add(done && counters.files == 3 && counters.bytes == 803 && counters.filtered == 3,
                        "unique/aliases-weightless", {});
                }
                Tree t = build();
                UniqueOnlyOptions uo;
                bool exh = false;
                ScanStats st;
                const bool okrun = tree_apply_unique_only(t, uo, &st, &exh);
                const bool ok = okrun && !exh && st.filtered.load() == 3 &&
                                t.nodes[t.root].files == 3 &&
                                t.nodes[t.root].size == 777 + 26;
                add(ok, "unique/removes-all-copies",
                    ok ? ("files=" + std::to_string(t.nodes[t.root].files) +
                          " filtered=" + std::to_string(st.filtered.load()))
                       : ("exhausted=" + std::to_string(exh) +
                          " filtered=" + std::to_string(st.filtered.load())));

                // Case 11: a one-byte budget latches immediately - nothing is
                // removed (nothing is proven), and *budget_exhausted says so.
                Tree t2 = build();
                UniqueOnlyOptions tiny;
                tiny.hash_byte_budget = 1;
                bool exh2 = false;
                ScanStats st2;
                const bool ok2 = tree_apply_unique_only(t2, tiny, &st2, &exh2) && exh2 &&
                                 st2.filtered.load() == 0 && t2.nodes[t2.root].files == 6;
                add(ok2, "unique/budget-latch-keeps", exh2 ? "" : "not latched");

                // Case 12: no budget trouble and a tree with a single file
                // per size is a no-op.
                Tree t3 = build();
                UniqueOnlyOptions uo3;
                // Drop the duplicated trio by making their sizes unique.
                // (Rebuild with distinct sizes instead.)
                t3 = Tree();
                t3.names.assign(dir.c_str(), (unsigned)dir.size());
                t3.nodes[0].name_len = (unsigned)dir.size();
                {
                    const wchar_t* names[3] = {L"a.bin", L"b.bin", L"c.bin"};
                    for (int k = 0; k < 3; ++k) {
                        uint32_t id = t3.add_node(0, names[k], (unsigned)wcslen(names[k]), 0);
                        t3.nodes[id].size = (uint64_t)(100 + k);
                    }
                    t3.aggregate();
                }
                bool exh3 = false;
                ScanStats st3;
                const bool ok3 = tree_apply_unique_only(t3, uo3, &st3, &exh3) && !exh3 &&
                                 st3.filtered.load() == 0 && t3.nodes[t3.root].files == 3;
                add(ok3, "unique/unique-sizes-untouched", {});
            }
            DeleteFileW((dir + VOLUNDEX_LSEP L"u1.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"u2.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"u3.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"v.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"w1.bin").c_str());
            DeleteFileW((dir + VOLUNDEX_LSEP L"w2.bin").c_str());
            RemoveDirectoryW(dir.c_str());
        }
    }

    return all;
}

} // namespace volundex
