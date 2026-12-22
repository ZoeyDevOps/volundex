// Volundex - directory-vs-directory comparison
// SPDX-License-Identifier: Apache-2.0
#include "compare.h"

#include <algorithm>
#include <cstdio>
#include <limits>

namespace volundex {
namespace {

constexpr int32_t kNoParent = -1;

// --------------------------------------------------------------------- model
// One path in one tree, flattened out of the arena. `key` is what matching
// looks at - the relative path with ASCII letters folded to lower case - and
// `path` keeps the spelling the tree carried, so the report shows real names.
// Both hold the full relative path, which is the one real cost of matching on
// paths instead of inodes: comparing a million-file share holds a million
// relative paths, and nothing more per node than that.
struct Flat {
    std::string key;
    std::string path;
    int32_t     parent = kNoParent;   // index into the same vector
    uint64_t    size = 0;             // files: node length; dirs: rolled up below
    bool        is_dir = false;
    bool        has_files = false;    // dirs: at least one file beneath
};

// Windows paths are case-insensitive. Folding is ASCII-only on purpose: it is
// locale independent (two machines running compare on the same pair of trees
// always agree) and it cannot corrupt a UTF-8 sequence, because every byte it
// rewrites is < 0x80.
std::string fold_ascii(const std::string& s) {
    std::string o = s;
#if defined(_WIN32)
    for (char& c : o)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
#endif
    return o;
}

uint64_t magnitude(int64_t d) {
    // Unsigned negation: well defined for INT64_MIN, where -d would overflow.
    return d >= 0 ? (uint64_t)d : (uint64_t)0 - (uint64_t)d;
}

int64_t signed_diff(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = (uint64_t)std::numeric_limits<int64_t>::max();
    if (b >= a) {
        const uint64_t d = b - a;
        return d > kMax ? std::numeric_limits<int64_t>::max() : (int64_t)d;
    }
    const uint64_t d = a - b;
    return d > kMax ? std::numeric_limits<int64_t>::min() : -(int64_t)d;
}

// Flatten one tree into relative-path rows. Node ids are visited in index order,
// which is already parent-before-child (Tree::add_node only ever takes an
// existing parent), so the path of a parent is always built before its
// children and no recursion - or child link - is needed. That keeps a 20M-node
// volume tree off the C++ stack, and it works on a tree that was never
// aggregated, so a caller cannot get an empty comparison by forgetting a step.
std::vector<Flat> flatten(const Tree& t) {
    std::vector<Flat> out;
    const uint32_t n = t.node_count();
    if (n == 0) return out;
    const uint32_t root = t.root < n ? t.root : 0;
    std::vector<int32_t> index_of(n, -1);   // node id -> row index
    out.reserve(n);

    for (uint32_t id = 0; id < n; ++id) {
        if (id == root) continue;
        const Node& nd = t.nodes[id];
        const std::string name = t.utf8_name(id);

        Flat f;
        f.is_dir = nd.is_dir();
        f.size = f.is_dir ? 0 : nd.size;
        // A damaged parent pointer is attached at the root instead of being
        // dropped: a listing that silently loses an entry is worse than one
        // that shows it in the wrong place.
        const uint32_t p = nd.parent;
        const int32_t pidx = (p != id && p < n && p != root && index_of[p] >= 0) ? index_of[p] : kNoParent;
        f.parent = pidx;
        if (pidx == kNoParent) {
            f.path = name;
            f.key = fold_ascii(name);
        } else {
            const Flat& par = out[(size_t)pidx];
            f.path.assign(par.path).append(VOLUNDEX_SEP).append(name);
            f.key.assign(par.key).append(VOLUNDEX_SEP).append(fold_ascii(name));
        }
        index_of[id] = (int32_t)out.size();
        out.push_back(std::move(f));
    }

    // Roll subtree bytes and "holds a file" up from the deepest row. Descending
    // index order visits every child before its parent, so one pass is enough.
    for (size_t i = out.size(); i-- > 0;) {
        const Flat& f = out[i];
        if (f.parent == kNoParent) continue;
        Flat& par = out[(size_t)f.parent];
        par.size += f.size;
        if (!f.is_dir || f.has_files) par.has_files = true;
    }
    return out;
}

// ------------------------------------------------------------------- output
std::string pad_right(const std::string& s, size_t w) {
    return s.size() >= w ? s : s + std::string(w - s.size(), ' ');
}

std::string pad_left(const std::string& s, size_t w) {
    return s.size() >= w ? s : std::string(w - s.size(), ' ') + s;
}

// Keep the tail of a long path - the part that names the file - behind "...".
// The cut is moved forward off a UTF-8 continuation byte so a multi-byte
// character is never split.
std::string clip_path(const std::string& p, size_t w) {
    if (p.size() <= w) return p;
    if (w <= 3) return p.substr(0, w);
    size_t start = p.size() - (w - 3);
    while (start < p.size() && ((unsigned char)p[start] & 0xC0) == 0x80) ++start;
    return "..." + p.substr(start);
}

std::string signed_bytes(int64_t d) {
    return (d < 0 ? "-" : "+") + human_bytes(magnitude(d));
}

} // namespace

// ------------------------------------------------------------------ summary
int64_t CompareSummary::net_delta() const { return signed_diff(bytes_a, bytes_b); }

const char* compare_status_label(CompareStatus s) {
    switch (s) {
        case CompareStatus::OnlyA:       return "only in A";
        case CompareStatus::OnlyB:       return "only in B";
        case CompareStatus::SizeDiffers: return "size differs";
        case CompareStatus::TypeDiffers: return "type differs";
    }
    return "?";
}

const char* compare_status_token(CompareStatus s) {
    switch (s) {
        case CompareStatus::OnlyA:       return "only_a";
        case CompareStatus::OnlyB:       return "only_b";
        case CompareStatus::SizeDiffers: return "size_differs";
        case CompareStatus::TypeDiffers: return "type_differs";
    }
    return "unknown";
}

int compare_exit_code(const CompareSummary& s) { return s.identical() ? 0 : 1; }

// ------------------------------------------------------------- compare_trees
CompareSummary compare_trees(const Tree& a, const Tree& b, const CompareOptions& opt) {
    CompareSummary s;
    std::vector<Flat> fa = flatten(a);
    std::vector<Flat> fb = flatten(b);

    // Totals come from the flattened rows rather than from Node::size rollups,
    // so both sides are described the same way whatever produced the trees.
    for (const Flat& f : fa)
        if (!f.is_dir) {
            s.files_a++;
            s.bytes_a += f.size;
        }
    for (const Flat& f : fb)
        if (!f.is_dir) {
            s.files_b++;
            s.bytes_b += f.size;
        }

    const auto by_key = [](const Flat& x, const Flat& y) { return x.key < y.key; };
    std::sort(fa.begin(), fa.end(), by_key);
    std::sort(fb.begin(), fb.end(), by_key);

    std::vector<CompareEntry> rows;

    const auto only_a = [&rows](const Flat& f) {
        // A folder whose contents are listed in their own right needs no row of
        // its own: every byte under it is already accounted for by a file row.
        if (f.is_dir && f.has_files) return;
        CompareEntry e;
        e.path = f.path;
        e.size_a = f.size;
        e.delta = -(int64_t)std::min<uint64_t>(f.size, (uint64_t)std::numeric_limits<int64_t>::max());
        e.status = CompareStatus::OnlyA;
        e.a_dir = f.is_dir;
        rows.push_back(std::move(e));
    };
    const auto only_b = [&rows](const Flat& f) {
        if (f.is_dir && f.has_files) return;
        CompareEntry e;
        e.path = f.path;
        e.size_b = f.size;
        e.delta = (int64_t)std::min<uint64_t>(f.size, (uint64_t)std::numeric_limits<int64_t>::max());
        e.status = CompareStatus::OnlyB;
        e.b_dir = f.is_dir;
        rows.push_back(std::move(e));
    };

    size_t i = 0, j = 0;
    while (i < fa.size() || j < fb.size()) {
        int cmp;
        if (i == fa.size()) cmp = 1;
        else if (j == fb.size()) cmp = -1;
        else cmp = fa[i].key.compare(fb[j].key);

        if (cmp < 0) {
            only_a(fa[i]);
            ++i;
            continue;
        }
        if (cmp > 0) {
            only_b(fb[j]);
            ++j;
            continue;
        }
        const Flat& x = fa[i];
        const Flat& y = fb[j];
        if (x.is_dir != y.is_dir) {
            CompareEntry e;
            e.path = x.path;   // both spellings match; A's is the one being checked
            e.size_a = x.size;
            e.size_b = y.size;
            e.delta = signed_diff(x.size, y.size);
            e.status = CompareStatus::TypeDiffers;
            e.a_dir = x.is_dir;
            e.b_dir = y.is_dir;
            rows.push_back(std::move(e));
        } else if (x.is_dir) {
            // Two folders always match: their byte difference, if any, is the
            // file rows beneath them.
            s.matched_dirs++;
        } else if (x.size != y.size) {
            CompareEntry e;
            e.path = x.path;
            e.size_a = x.size;
            e.size_b = y.size;
            e.delta = signed_diff(x.size, y.size);
            e.status = CompareStatus::SizeDiffers;
            rows.push_back(std::move(e));
        } else {
            s.matched_files++;
        }
        ++i;
        ++j;
    }

    // Largest absolute difference first, so the table opens with what matters.
    std::sort(rows.begin(), rows.end(), [](const CompareEntry& x, const CompareEntry& y) {
        const uint64_t mx = magnitude(x.delta), my = magnitude(y.delta);
        if (mx != my) return mx > my;
        const int c = x.path.compare(y.path);
        if (c != 0) return c < 0;
        return (int)x.status < (int)y.status;
    });

    // Counts cover every row; only the listing is filtered.
    for (const CompareEntry& e : rows) {
        switch (e.status) {
            case CompareStatus::OnlyA:
                s.removed++;
                s.removed_bytes += e.size_a;
                break;
            case CompareStatus::OnlyB:
                s.added++;
                s.added_bytes += e.size_b;
                break;
            case CompareStatus::SizeDiffers:
            case CompareStatus::TypeDiffers:
                s.changed++;
                s.changed_bytes += magnitude(e.delta);
                break;
        }
    }
    s.rows_total = rows.size();
    s.rows.reserve(rows.size());
    for (CompareEntry& e : rows)
        if (magnitude(e.delta) >= opt.min_delta) s.rows.push_back(std::move(e));
    return s;
}

// --------------------------------------------------------------- the table
std::string compare_table(const CompareSummary& s, const std::string& root_a,
                          const std::string& root_b, size_t limit) {
    std::string o;
    o.reserve(512 + s.rows.size() * 96);
    o += "  A  " + root_a + "  (" + std::to_string(s.files_a) + " files, " +
         human_bytes(s.bytes_a) + ")\n";
    o += "  B  " + root_b + "  (" + std::to_string(s.files_b) + " files, " +
         human_bytes(s.bytes_b) + ")\n\n";

    const size_t shown = (limit == 0 || limit >= s.rows.size()) ? s.rows.size() : limit;
    constexpr size_t kSizeW = 10, kDeltaW = 12;
    constexpr size_t kStatusW = 12;   // "size differs" / "type differs"

    if (s.rows.empty()) {
        if (s.rows_total == 0) {
            o += "  no differences\n";
        } else {
            // Rows exist but the filter hid them all. Saying "no differences"
            // here would contradict the summary two lines down.
            o += "  no difference at or above --min-delta (" + std::to_string(s.rows_total) +
                 " hidden)\n";
        }
    } else {
        size_t pw = 4;
        for (size_t i = 0; i < shown; ++i) pw = std::max(pw, s.rows[i].path.size());
        pw = std::min<size_t>(std::max<size_t>(pw, 20), 56);

        o += "  " + pad_right("Path", pw) + " " + pad_left("A", kSizeW) + " " +
             pad_left("B", kSizeW) + " " + pad_left("Delta", kDeltaW) + "  " + "Status\n";
        o += "  " + std::string(pw + kSizeW + kSizeW + kDeltaW + 2 + kStatusW + 4, '-') + "\n";
        for (size_t i = 0; i < shown; ++i) {
            const CompareEntry& e = s.rows[i];
            o += "  " + pad_right(clip_path(e.path, pw), pw) + " " +
                 pad_left(human_bytes(e.size_a), kSizeW) + " " +
                 pad_left(human_bytes(e.size_b), kSizeW) + " " +
                 pad_left(signed_bytes(e.delta), kDeltaW) + "  " +
                 compare_status_label(e.status) + "\n";
        }
        if (shown < s.rows.size())
            o += "\n  " + std::to_string(s.rows.size() - shown) + " more row(s); --limit " +
                 std::to_string(s.rows.size()) + " (or 0) for all\n";
    }

    o += "\n  added " + std::to_string(s.added) + " (" + human_bytes(s.added_bytes) +
         "), removed " + std::to_string(s.removed) + " (" + human_bytes(s.removed_bytes) +
         "), changed " + std::to_string(s.changed) + " (" + human_bytes(s.changed_bytes) +
         "), net " + signed_bytes(s.net_delta()) + "\n";
    o += s.identical() ? "  no differences (exit 0)\n" : "  differences found (exit 1)\n";
    return o;
}

// ---------------------------------------------------------------- the JSON
std::string compare_json(const CompareSummary& s, const std::string& root_a,
                         const std::string& root_b) {
    Json j;
    j.obj();
    j.key("a").obj();
    j.key("root").v(root_a);
    j.key("files").v((unsigned long long)s.files_a);
    j.key("bytes").v((unsigned long long)s.bytes_a);
    j.end_obj();
    j.key("b").obj();
    j.key("root").v(root_b);
    j.key("files").v((unsigned long long)s.files_b);
    j.key("bytes").v((unsigned long long)s.bytes_b);
    j.end_obj();
    j.key("identical").v(s.identical());
    j.key("summary").obj();
    j.key("added").v((unsigned long long)s.added);
    j.key("added_bytes").v((unsigned long long)s.added_bytes);
    j.key("removed").v((unsigned long long)s.removed);
    j.key("removed_bytes").v((unsigned long long)s.removed_bytes);
    j.key("changed").v((unsigned long long)s.changed);
    j.key("changed_bytes").v((unsigned long long)s.changed_bytes);
    j.key("net_delta").v((long long)s.net_delta());
    j.key("matched_files").v((unsigned long long)s.matched_files);
    j.key("matched_dirs").v((unsigned long long)s.matched_dirs);
    j.key("rows").v((unsigned long long)s.rows.size());
    j.key("rows_total").v((unsigned long long)s.rows_total);
    j.end_obj();
    j.key("entries").arr();
    for (const CompareEntry& e : s.rows) {
        const bool in_a = e.status != CompareStatus::OnlyB;
        const bool in_b = e.status != CompareStatus::OnlyA;
        j.obj();
        j.key("path").v(e.path);
        j.key("a_size").v((unsigned long long)e.size_a);
        j.key("b_size").v((unsigned long long)e.size_b);
        j.key("delta").v((long long)e.delta);
        j.key("status").v(compare_status_token(e.status));
        j.key("a_type");
        if (!in_a) j.v_null();
        else j.v(e.a_dir ? "folder" : "file");
        j.key("b_type");
        if (!in_b) j.v_null();
        else j.v(e.b_dir ? "folder" : "file");
        j.end_obj();
    }
    j.end_arr();
    j.end_obj();
    return j.out;
}

// ------------------------------------------------------------------- tests
namespace {

// Test-tree builder: "docs\\a.bin:1200" is a file of 1200 bytes, "empty\\" or
// "docs" (no colon) is a folder. Specs are relative paths - the root name is a
// separate argument, which is exactly what the differing-roots case needs.
uint64_t parse_digits(const std::wstring& s, size_t pos) {
    uint64_t v = 0;
    for (size_t i = pos; i < s.size(); ++i) {
        if (s[i] < L'0' || s[i] > L'9') return 0;
        v = v * 10 + (uint64_t)(s[i] - L'0');
    }
    return v;
}

uint32_t child_named(const Tree& t, uint32_t parent, const std::wstring& name) {
    for (uint32_t i = 1; i < t.node_count(); ++i)
        if (t.nodes[i].parent == parent && t.name_of(i) == name) return i;
    return Node::kNoNode;
}

uint32_t ensure_dir(Tree& t, const std::wstring& path) {
    uint32_t cur = 0;
    size_t i = 0;
    while (i < path.size()) {
        size_t j = path.find(VOLUNDEX_WSEP, i);
        if (j == std::wstring::npos) j = path.size();
        const std::wstring part = path.substr(i, j - i);
        if (!part.empty()) {
            uint32_t c = child_named(t, cur, part);
            if (c == Node::kNoNode) c = t.add_node(cur, part.data(), part.size(), NF_DIR);
            cur = c;
        }
        i = j + 1;
    }
    return cur;
}

uint32_t add_file(Tree& t, const std::wstring& path, uint64_t size) {
    const size_t slash = path.find_last_of(VOLUNDEX_WSEP);
    const uint32_t parent = slash == std::wstring::npos ? 0 : ensure_dir(t, path.substr(0, slash));
    const std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const uint32_t id = t.add_node(parent, name.data(), name.size(), 0);
    t.nodes[id].size = size;
    return id;
}

Tree make_tree(const wchar_t* root_name, std::initializer_list<const wchar_t*> specs) {
    Tree t;
    const std::wstring root = root_name;
    t.nodes[0].name_off = 0;
    t.nodes[0].name_len = (uint32_t)root.size();
    t.nodes[0].flags = NF_DIR;
    t.names.assign(root);
    for (const wchar_t* spec : specs) {
        const std::wstring s = spec;
        if (s.empty()) continue;
        if (s.back() == VOLUNDEX_WSEP) {
            ensure_dir(t, s.substr(0, s.size() - 1));
            continue;
        }
        const size_t colon = s.find_last_of(L':');
        if (colon == std::wstring::npos) ensure_dir(t, s);
        else add_file(t, s.substr(0, colon), parse_digits(s, colon + 1));
    }
    t.aggregate();
    return t;
}

const CompareEntry* row_of(const CompareSummary& s, const std::string& path) {
    for (const CompareEntry& e : s.rows)
        if (e.path == path) return &e;
    return nullptr;
}

} // namespace

bool compare_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // Two differently named roots holding the same three entries. Everything
    // below is a variation on this pair, which is the case a snapshot diff
    // cannot express at all.
    const Tree base_a = make_tree(L"C:" VOLUNDEX_LSEP L"share", {L"docs" VOLUNDEX_LSEP L"report.docx:1200", L"docs" VOLUNDEX_LSEP L"notes.txt:60", L"root.txt:100"});
    const Tree base_b = make_tree(L"D:" VOLUNDEX_LSEP L"backup" VOLUNDEX_LSEP L"share-copy", {L"docs" VOLUNDEX_LSEP L"report.docx:1200", L"docs" VOLUNDEX_LSEP L"notes.txt:60", L"root.txt:100"});

    {
        const CompareSummary s = compare_trees(base_a, base_b);
        check("compare/identical", s.identical() && s.rows.empty() && s.rows_total == 0);
        check("compare/identical-files", s.matched_files == 3 && s.matched_dirs == 1,
              std::to_string(s.matched_files) + "/" + std::to_string(s.matched_dirs));
        check("compare/identical-bytes", s.bytes_a == 1360 && s.bytes_b == 1360 && s.net_delta() == 0);
        check("compare/identical-exit", compare_exit_code(s) == 0);
    }

    // added: one extra file on the B side.
    {
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"backup", {L"docs" VOLUNDEX_LSEP L"report.docx:1200", L"docs" VOLUNDEX_LSEP L"notes.txt:60",
                                                 L"root.txt:100", L"docs" VOLUNDEX_LSEP L"new.bin:700"});
        const CompareSummary s = compare_trees(base_a, b);
        const CompareEntry* e = row_of(s, "docs" VOLUNDEX_SEP "new.bin");
        check("compare/added-count", s.added == 1 && s.removed == 0 && s.changed == 0);
        check("compare/added-bytes", s.added_bytes == 700 && s.removed_bytes == 0);
        check("compare/added-row", e && e->status == CompareStatus::OnlyB && e->delta == 700 &&
                                       e->size_a == 0 && e->size_b == 700);
        check("compare/added-exit", compare_exit_code(s) == 1);
        check("compare/added-total", s.bytes_a == 1360 && s.bytes_b == 2060 && s.net_delta() == 700);
    }

    // removed: one file gone from the B side.
    {
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"backup", {L"docs" VOLUNDEX_LSEP L"report.docx:1200", L"docs" VOLUNDEX_LSEP L"notes.txt:60"});
        const CompareSummary s = compare_trees(base_a, b);
        const CompareEntry* e = row_of(s, "root.txt");
        check("compare/removed-count", s.removed == 1 && s.added == 0 && s.changed == 0);
        check("compare/removed-bytes", s.removed_bytes == 100 && s.removed == 1);
        check("compare/removed-row", e && e->status == CompareStatus::OnlyA && e->delta == -100 &&
                                        e->size_b == 0);
        check("compare/removed-net", s.net_delta() == -100);
    }

    // changed: same path, different length. The folder above it must not get a
    // row of its own - the whole point of not listing ancestors.
    {
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"backup", {L"docs" VOLUNDEX_LSEP L"report.docx:1500", L"docs" VOLUNDEX_LSEP L"notes.txt:60", L"root.txt:100"});
        const CompareSummary s = compare_trees(base_a, b);
        const CompareEntry* e = row_of(s, "docs" VOLUNDEX_SEP "report.docx");
        check("compare/size-count", s.changed == 1 && s.added == 0 && s.removed == 0);
        check("compare/size-row", e && e->status == CompareStatus::SizeDiffers && e->delta == 300 &&
                                     e->size_a == 1200 && e->size_b == 1500);
        check("compare/size-bytes", s.changed_bytes == 300);
        check("compare/size-no-ancestor", s.rows.size() == 1 && row_of(s, "docs") == nullptr,
              std::to_string(s.rows.size()) + " row(s)");
        check("compare/size-delta-total", s.bytes_b - s.bytes_a == 300);
    }

    // type change: a file where the other side has a folder.
    {
        const Tree a = make_tree(L"C:\\a", {L"swap:100"});
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"b", {L"swap" VOLUNDEX_LSEP L"inner.bin:100"});
        const CompareSummary s = compare_trees(a, b);
        const CompareEntry* e = row_of(s, "swap");
        check("compare/type-row", e && e->status == CompareStatus::TypeDiffers && e->a_dir == false &&
                                    e->b_dir == true && e->size_a == 100 && e->size_b == 100);
        // The file that replaced the folder is a real, separate change.
        check("compare/type-child", row_of(s, "swap" VOLUNDEX_SEP "inner.bin") != nullptr && s.added == 1 && s.changed == 1);
        // And the other way round.
        const CompareSummary r = compare_trees(b, a);
        const CompareEntry* re = row_of(r, "swap");
        check("compare/type-reverse", re && re->status == CompareStatus::TypeDiffers &&
                                        re->a_dir == true && re->b_dir == false && re->delta == 0);
    }

    // A folder that exists on one side only and holds files: only the files are
    // rows, so a deleted folder cannot produce a phantom 30-byte "changed" row
    // for the folder itself.
    {
        const Tree a = make_tree(L"C:\\a", {L"gone\\a.bin:10", L"gone\\sub\\b.bin:20"});
        const Tree b = make_tree(L"D:\\b", {L"keep.txt:1"});
        const CompareSummary s = compare_trees(a, b);
        check("compare/folder-not-a-row", row_of(s, "gone") == nullptr);
        check("compare/folder-contents", s.removed == 2 && s.removed_bytes == 30,
              std::to_string(s.removed) + "/" + std::to_string(s.removed_bytes));
        check("compare/folder-exit", compare_exit_code(s) == 1);
    }

    // An empty folder is the one folder shape that has to be a row: nothing
    // beneath it would otherwise report its loss.
    {
        const Tree a = make_tree(L"C:" VOLUNDEX_LSEP L"a", {L"keep.txt:1", L"empty-lost" VOLUNDEX_LSEP});
        const Tree b = make_tree(L"D:\\b", {L"keep.txt:1"});
        const CompareSummary s = compare_trees(a, b);
        const CompareEntry* e = row_of(s, "empty-lost");
        check("compare/empty-dir", e && e->status == CompareStatus::OnlyA && e->a_dir && e->delta == 0);
        check("compare/empty-dir-count", s.removed == 1 && s.removed_bytes == 0);
    }

    // Case folding: Windows can restore report.TXT as report.txt and the
    // comparison must call that identical, not an add plus a remove.
    {
        const Tree a = make_tree(L"C:" VOLUNDEX_LSEP L"a", {L"Docs" VOLUNDEX_LSEP L"Report.TXT:500"});
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"b", {L"docs" VOLUNDEX_LSEP L"report.txt:500"});
        const CompareSummary s = compare_trees(a, b);
#if defined(_WIN32)
        check("compare/case-fold", s.identical() && s.matched_files == 1 && s.matched_dirs == 1,
              std::to_string(s.rows.size()) + " row(s)");
#else
        // On Linux these are two folders, and treating them as one hides both
        // the folder that is gone and the one that is new.
        check("compare/case-sensitive", !s.identical() && s.added == 1 && s.removed == 1,
              std::to_string(s.rows.size()) + " row(s)");
#endif
        // ... but the spelling reported for an added path is the tree's own.
        const Tree c = make_tree(L"D:" VOLUNDEX_LSEP L"c", {L"Docs" VOLUNDEX_LSEP L"Report.TXT:500"});
        const Tree d = make_tree(L"D:\\d", {});
        const CompareSummary t = compare_trees(c, d);
        check("compare/case-display", row_of(t, "Docs" VOLUNDEX_SEP "Report.TXT") != nullptr);
    }

    // Both roots empty and differently named: nothing to compare, no rows, exit
    // 0. A root name must never leak into a relative path.
    {
        const Tree a = make_tree(L"C:\\share", {});
        const Tree b = make_tree(L"\\\\server\\share-copy", {});
        const CompareSummary s = compare_trees(a, b);
        check("compare/empty-roots", s.identical() && s.rows.empty() && s.files_a == 0);
        check("compare/root-not-a-path", row_of(s, "C:\\share") == nullptr);
    }

    // Ordering: largest absolute difference first, whatever its sign.
    {
        const Tree a = make_tree(L"C:\\a", {});
        const Tree b = make_tree(L"D:\\b", {L"small-add.bin:40", L"big-add.bin:900", L"mid-add.bin:300"});
        const CompareSummary s = compare_trees(a, b);   // +40, +900, +300
        check("compare/sort", s.rows.size() == 3 && s.rows[0].path == "big-add.bin" &&
                                  s.rows[1].path == "mid-add.bin" && s.rows[2].path == "small-add.bin",
              s.rows.empty() ? "no rows" : s.rows[0].path);
        check("compare/sort-sign", s.rows.size() == 3 && s.rows[0].delta == 900 && s.rows[2].delta == 40);
        // The sign of the delta does not move a row: a big removal outranks a
        // small addition.
        const CompareSummary r = compare_trees(b, a);   // -40, -900, -300
        check("compare/sort-negative", r.rows.size() == 3 && r.rows[0].path == "big-add.bin" &&
                                           r.rows[0].delta == -900 && r.rows[2].delta == -40);
    }

    // --min-delta hides rows from the listing but never from the counts.
    {
        const Tree a = make_tree(L"C:\\a", {});
        const Tree b = make_tree(L"D:\\b", {L"a.bin:10", L"b.bin:200"});
        CompareOptions o;
        o.min_delta = 100;
        const CompareSummary s = compare_trees(a, b, o);
        check("compare/min-delta-rows", s.rows.size() == 1 && s.rows[0].path == "b.bin");
        check("compare/min-delta-counts", s.added == 2 && s.added_bytes == 210 && s.rows_total == 2);
        check("compare/min-delta-exit", compare_exit_code(s) == 1);
    }

    // The table: limit caps printed rows, the summary line is always whole.
    {
        const Tree a = make_tree(L"C:\\a", {});
        const Tree b = make_tree(L"D:\\b", {L"a.bin:10", L"b.bin:200", L"c.bin:3000"});
        const CompareSummary s = compare_trees(a, b);
        const std::string t = compare_table(s, "C:\\a", "D:\\b", 1);
        check("compare/table-header", t.find("A  C:\\a") != std::string::npos &&
                                          t.find("B  D:\\b") != std::string::npos);
        check("compare/table-limit", t.find("2 more row(s)") != std::string::npos);
        const size_t at = t.find("  added ");
        const std::string summary_line =
            at == std::string::npos ? std::string("<no summary line>")
                                    : t.substr(at, t.find('\n', at) - at);
        check("compare/table-summary",
              summary_line == "  added 3 (3.1 KiB), removed 0 (0 B), changed 0 (0 B), net +3.1 KiB",
              summary_line);
        check("compare/table-exit", t.find("differences found (exit 1)") != std::string::npos);
        const std::string all = compare_table(s, "C:\\a", "D:\\b", 0);
        check("compare/table-unlimited", all.find("more row(s)") == std::string::npos);
        // Identical trees say so, and say exit 0.
        const std::string same = compare_table(compare_trees(base_a, base_a), "C:\\a", "C:\\a", 200);
        check("compare/table-identical", same.find("no differences (exit 0)") != std::string::npos);
    }

    // JSON: stable machine-readable status tokens and exact byte counts.
    {
        const Tree b = make_tree(L"D:" VOLUNDEX_LSEP L"b", {L"docs" VOLUNDEX_LSEP L"report.docx:1500", L"docs" VOLUNDEX_LSEP L"notes.txt:60", L"root.txt:100"});
        const CompareSummary s = compare_trees(base_a, b);
        const std::string j = compare_json(s, "C:\\share", "D:\\backup");
        check("compare/json-roots", j.find("\"root\":\"C:\\\\share\"") != std::string::npos);
        check("compare/json-identical", j.find("\"identical\":false") != std::string::npos);
        check("compare/json-status", j.find("\"status\":\"size_differs\"") != std::string::npos &&
                                         j.find("\"delta\":300") != std::string::npos);
        check("compare/json-summary", j.find("\"added\":0,\"added_bytes\":0,\"removed\":0") !=
                                          std::string::npos);
        check("compare/json-types", j.find("\"a_type\":\"file\",\"b_type\":\"file\"") != std::string::npos);
        const std::string j2 = compare_json(compare_trees(base_a, base_a), "C:\\share", "C:\\share");
        check("compare/json-same", j2.find("\"identical\":true") != std::string::npos &&
                                       j2.find("\"entries\":[]") != std::string::npos);
    }

    // A hand-built tree that was never aggregated still compares: flatten()
    // walks parent pointers, not the child links aggregate() rebuilds.
    {
        Tree a, b;
        a.nodes[0].flags = NF_DIR;
        b.nodes[0].flags = NF_DIR;
        const uint32_t f1 = a.add_node(0, L"x.bin", 5, 0);
        a.nodes[f1].size = 42;
        const uint32_t f2 = b.add_node(0, L"x.bin", 5, 0);
        b.nodes[f2].size = 42;
        const CompareSummary s = compare_trees(a, b);
        check("compare/unaggregated", s.identical() && s.files_a == 1 && s.bytes_a == 42);
    }

    return ok;
}

} // namespace volundex
