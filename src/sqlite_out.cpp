// Volundex - minimal SQLite 3 file writer, from scratch (no dependency)
// SPDX-License-Identifier: Apache-2.0
#include "sqlite_out.h"
#include "report.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace volundex {

// ===========================================================================
// The report entry point, declared in report.h next to the other writers so
// the CLI export table and the HTTP format= chain see one uniform signature.
// ===========================================================================

namespace {

// --- mirrors of report.cpp's anonymous-namespace helpers --------------------
// The columnar writers live in report.cpp and share those helpers through one
// anonymous namespace; this writer is a separate translation unit by design,
// so the tiny, stable ones are mirrored here. depth_of mirrors the parent
// walk of Tree::path_of including its 512-step guard; row_selected is the one
// row filter every format shares; type_of/ext_of/attrs_of mirror the CSV cell
// rendering so a SQLite column never disagrees with a CSV cell.
uint16_t depth_of(const Tree& t, uint32_t id) {
    if (id == t.root) return 0;
    uint16_t d = 0;
    for (uint32_t c = id; c != Node::kNoNode && c < t.nodes.size() && c != t.root && d < 512;
         c = t.nodes[c].parent) {
        ++d;
    }
    return d;
}

bool row_selected(const Tree& t, uint32_t id, const ReportOptions& o) {
    const Node& n = t.nodes[id];
    if (o.depth > 0 && (int)depth_of(t, id) > o.depth) return false;
    if (o.min_size && n.size < o.min_size) return false;
    if (o.elements == ReportOptions::Folders && !n.is_dir()) return false;
    if (o.elements == ReportOptions::Files && n.is_dir()) return false;
    return true;
}

std::string type_of(const Node& n) {
    if (n.is_dir()) return "dir";
    if (n.flags & NF_HARDLINK) return "hardlink";
    return "file";
}

// Same rule as by_extension(): the last dot decides, and no dot, a leading dot
// (.gitignore), a trailing dot, a separator after the dot or a suffix longer
// than 12 bytes all mean "(none)". Lower-cased byte-wise like the analytics.
std::string ext_of(const Tree& t, uint32_t id) {
    const std::string name = t.utf8_name(id);
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= name.size()) return "(none)";
    if (name.find_first_of(VOLUNDEX_SEPS, dot) != std::string::npos) return "(none)";
    if (name.size() - dot > 12) return "(none)";
    std::string e = name.substr(dot);
    for (char& c : e) c = (char)tolower((unsigned char)c);
    return e;
}

// "D R H S C P L M", absent flags omitted. Mirrors the CSV attrs column.
std::string attrs_of(const Node& n) {
    std::string s;
    if (n.flags & NF_DIR) s += 'D';
    if (n.flags & NF_REPARSE) s += 'R';
    if (n.flags & NF_HIDDEN) s += 'H';
    if (n.flags & NF_SYSTEM) s += 'S';
    if (n.flags & NF_COMPRESSED) s += 'C';
    if (n.flags & NF_SPARSE) s += 'P';
    if (n.flags & NF_HARDLINK) s += 'L';
    if (n.flags & NF_META) s += 'M';
    return s;
}

// Same directory-keyed cache as report.cpp's OwnerCache: one security-API
// lookup per directory, not per row, capped so a pathological tree cannot
// grow it without bound.
class OwnerCache {
public:
    explicit OwnerCache(const Tree& t) : t_(t), side_(t) {}
    const std::string& get(uint32_t row) {
        const Node& n = t_.nodes[row];
        const uint32_t key = n.is_dir() ? row : n.parent;
        auto it = m_.find(key);
        if (it != m_.end()) return it->second;
        std::string v = owner_of_path(t_.path_of(key));
        if (m_.size() >= kMaxEntries) {
            spill_ = std::move(v);
            return spill_;
        }
        return m_.emplace(key, std::move(v)).first->second;
    }
    const std::string& md5(uint32_t row) { return side_.md5(row); }
    const std::string& sha256(uint32_t row) { return side_.sha256(row); }
    const std::string& link_target(uint32_t row) { return side_.link_target(row); }
    const std::string& acl(uint32_t row) { return side_.acl(row); }
    const std::string& hardlinks(uint32_t row) { return side_.hardlinks(row); }
    const std::string& fileversion(uint32_t row) { return side_.fileversion(row); }
    const std::string& filedesc(uint32_t row) { return side_.filedesc(row); }
    const std::string& itemtype(uint32_t row) { return side_.itemtype(row); }
    const std::string& cameramodel(uint32_t row) { return side_.cameramodel(row); }

private:
    static constexpr size_t kMaxEntries = 262144;
    const Tree& t_;
    ReportSideData side_;
    std::unordered_map<uint32_t, std::string> m_;
    std::string spill_;
};

// ---------------------------------------------------------------------------
// SQLite column model. The selectable tokens are the same twelve the CSV
// writer accepts, in the same canonical order. The default (no columns=)
// schema is the fixed one this format was specified with: it carries `type`
// (not selectable) plus `name` and `depth`, and spells the level column
// `depth` the way the product names it; a columns= selection spells it
// `level`, its canonical token.
// ---------------------------------------------------------------------------
enum SCol : uint32_t {
    S_Name = 0, S_Size, S_Alloc, S_Files, S_Dirs, S_Pct, S_Mtime, S_Ext,
    S_Owner, S_Attrs, S_Path, S_Level, S_RelLevel, S_Optical, S_Errors,
    S_Md5, S_Sha256, S_Link, S_Pathlen, S_Created, S_Compr, S_Saved,
    S_Acl, S_Hardlinks, S_FileVersion, S_Filedesc, S_ItemType, S_CameraModel, S_Newest,
    S_Type
};

struct SqCol {
    const char* token;   // selector token; empty when not selectable
    const char* name;    // SQL column name
    const char* type;    // declared SQL type
    SCol       col;
};

const SqCol kSqCols[] = {
    {"name",  "name",  "TEXT",    S_Name},
    {"size",  "size",  "INTEGER", S_Size},
    {"alloc", "alloc", "INTEGER", S_Alloc},
    {"files", "files", "INTEGER", S_Files},
    {"dirs",  "dirs",  "INTEGER", S_Dirs},
    {"pct",   "pct",   "REAL",    S_Pct},
    {"mtime", "mtime", "INTEGER", S_Mtime},
    {"ext",   "ext",   "TEXT",    S_Ext},
    {"owner", "owner", "TEXT",    S_Owner},
    {"attrs", "attrs", "TEXT",    S_Attrs},
    {"path",  "path",  "TEXT",    S_Path},
    {"level", "level", "INTEGER", S_Level},
    {"rellevel", "rellevel", "INTEGER", S_RelLevel},
    {"optical", "optical", "INTEGER", S_Optical},
    {"errors", "errors", "INTEGER", S_Errors},
    {"md5",    "md5",    "TEXT",    S_Md5},
    {"sha256", "sha256", "TEXT",    S_Sha256},
    {"link",   "link",   "TEXT",    S_Link},
    {"pathlen","pathlen","INTEGER", S_Pathlen},
    {"created","created","INTEGER", S_Created},
    {"compr",  "compr",  "REAL",    S_Compr},
    {"saved",  "saved",  "INTEGER", S_Saved},
    {"acl",    "acl",    "TEXT",    S_Acl},
    {"hardlinks", "hardlinks", "INTEGER", S_Hardlinks},
    {"fileversion", "fileversion", "TEXT", S_FileVersion},
    {"filedesc", "filedesc", "TEXT", S_Filedesc},
    {"itemtype", "itemtype", "TEXT", S_ItemType},
    {"cameramodel", "cameramodel", "TEXT", S_CameraModel},
    {"newest", "newest", "INTEGER", S_Newest},
    {"",      "type",  "TEXT",    S_Type},
    {"",      "depth", "INTEGER", S_Level},   // default-schema spelling of level
};

// The default schema, in the documented order: the last column is the
// not-selectable `depth` spelling of the level column.
const SqCol* const kSqDefault[] = {
    &kSqCols[S_Path], &kSqCols[S_Name], &kSqCols[S_Type], &kSqCols[S_Size],
    &kSqCols[S_Alloc], &kSqCols[S_Files], &kSqCols[S_Dirs], &kSqCols[S_Mtime],
    &kSqCols[13],
};

std::vector<const SqCol*> sqlite_columns(const ReportOptions& o) {
    std::vector<const SqCol*> v;
    if (o.columns.empty()) {
        v.assign(std::begin(kSqDefault), std::end(kSqDefault));
        return v;
    }
    uint64_t bits = 0;
    for (const std::string& tok : o.columns) {
        std::string lower;
        lower.reserve(tok.size());
        for (char c : tok) lower.push_back((char)tolower((unsigned char)c));
        if (lower == "permissions") lower = "acl";   // documented alias
        for (const SqCol& sc : kSqCols) {
            if (!*sc.token) continue;
            if (lower == sc.token) bits |= 1ull << (uint32_t)sc.col;
        }
    }
    for (const SqCol& sc : kSqCols) {
        if (!*sc.token) continue;   // default-only spellings (type, depth)
        if (bits & (1ull << (uint32_t)sc.col)) v.push_back(&sc);
    }
    return v;
}

SqlValue cell_value(const Tree& t, uint32_t id, const SqCol& sc, uint64_t total,
                    OwnerCache& owners) {
    const Node& n = t.nodes[id];
    switch (sc.col) {
        case S_Name:  return SqlValue::text_(t.utf8_name(id));
        case S_Size:  return SqlValue::int_((long long)n.size);
        case S_Alloc: return SqlValue::int_((long long)n.alloc);
        case S_Files: return SqlValue::int_((long long)n.files);
        case S_Dirs:  return SqlValue::int_((long long)n.dirs);
        case S_Pct:   return SqlValue::real_(total ? 100.0 * (double)n.size / (double)total : 0.0);
        case S_Mtime: return n.mtime > 0 ? SqlValue::int_((long long)n.mtime) : SqlValue::null_();
        case S_Ext:   return SqlValue::text_(ext_of(t, id));
        case S_Owner: return SqlValue::text_(owners.get(id));
        case S_Attrs: return SqlValue::text_(attrs_of(n));
        case S_Path:  return SqlValue::text_(t.path_of(id));
        case S_Level: return SqlValue::int_((long long)depth_of(t, id));
        case S_RelLevel: {
            const uint16_t d = depth_of(t, id);
            const bool multi = t.multi_root();
            return SqlValue::int_((long long)(d == 0 ? 0 : (multi ? d - 1 : d)));
        }
        case S_Optical: return SqlValue::int_((long long)optical_size_of(n));
        case S_Errors: return SqlValue::int_((long long)n.errors);
        case S_Md5:    return SqlValue::text_(owners.md5(id));
        case S_Sha256: return SqlValue::text_(owners.sha256(id));
        case S_Link:   return SqlValue::text_(owners.link_target(id));
        case S_Pathlen: return SqlValue::int_((long long)report_path_length(t, id));
        case S_Created: return n.ctime > 0 ? SqlValue::int_((long long)n.ctime) : SqlValue::null_();
        case S_Compr: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) return SqlValue::real_(pct);
            return SqlValue::null_();
        }
        case S_Saved: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) return SqlValue::int_((long long)sv);
            return SqlValue::null_();
        }
        case S_Acl:    return SqlValue::text_(owners.acl(id));
        case S_Hardlinks: {
            const std::string& h = owners.hardlinks(id);
            if (h == "-") return SqlValue::null_();
            return SqlValue::int_((long long)strtoll(h.c_str(), nullptr, 10));
        }
        case S_FileVersion: return SqlValue::text_(owners.fileversion(id));
        case S_Filedesc: return SqlValue::text_(owners.filedesc(id));
        case S_ItemType: return SqlValue::text_(owners.itemtype(id));
        case S_CameraModel: return SqlValue::text_(owners.cameramodel(id));
        case S_Newest: return n.newest ? SqlValue::int_((long long)n.newest) : SqlValue::null_();
        case S_Type:  return SqlValue::text_(type_of(n));
    }
    return SqlValue::null_();
}

} // namespace

std::string report_sqlite(const Tree& t, const ReportMeta& m, const ReportOptions& o) {
    (void)m;  // the other writers carry meta in prose headers; a database holds data
    if (t.nodes.empty() || t.root >= t.nodes.size()) return {};

    const std::vector<const SqCol*> cols = sqlite_columns(o);
    const uint64_t total = t.nodes[t.root].size;

    std::vector<SqlColumn> decl;
    decl.reserve(cols.size());
    for (const SqCol* sc : cols) decl.push_back(SqlColumn{sc->name, sc->type});

    const int size_col = [&] {
        for (size_t k = 0; k < cols.size(); ++k)
            if (cols[k]->col == S_Size) return (int)k;
        return -1;
    }();

    SqliteFile db;
    const int nodes_table = db.add_table("nodes", decl);
    if (size_col >= 0) db.add_index("idx_nodes_size", nodes_table, size_col);

    OwnerCache owners(t);
    std::vector<SqlValue> row;
    row.reserve(cols.size());
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        if (!row_selected(t, i, o)) continue;
        row.clear();
        for (const SqCol* sc : cols) row.push_back(cell_value(t, i, *sc, total, owners));
        db.add_row(row);
    }
    return db.finish();
}

// ===========================================================================
// The file format itself. Everything multi-byte in the SQLite file format is
// big-endian, varints included.
// ===========================================================================
namespace {

size_t varint_size(uint64_t v) {
    if (v > 0x00FFFFFFFFFFFFFFull) return 9;   // the 9-byte form
    size_t n = 1;
    while (v > 0x7Fu) {
        v >>= 7;
        ++n;
    }
    return n;
}

void put_varint(std::string& o, uint64_t v) {
    if (v <= 0x7Fu) {
        o.push_back((char)v);
        return;
    }
    unsigned char buf[9];
    int n;
    if (v > 0x00FFFFFFFFFFFFFFull) {
        // 9-byte form: eight 7-bit groups over the top 56 bits, then the low
        // eight bits raw in the ninth byte.
        buf[8] = (unsigned char)(v & 0xFFu);
        v >>= 8;
        for (int k = 7; k >= 0; --k)
            buf[k] = (unsigned char)(((v >> (7 * (7 - k))) & 0x7Fu) | 0x80u);
        n = 9;
    } else {
        unsigned char g[8];
        size_t m = 0;
        do {
            g[m++] = (unsigned char)(v & 0x7Fu);
            v >>= 7;
        } while (v);
        // g[0] least significant .. g[m-1] most significant; most significant
        // group goes first, every byte but the last carries the continuation
        // bit.
        for (size_t k = 0; k < m; ++k) {
            const size_t src = m - 1 - k;
            buf[k] = (unsigned char)(g[src] | (src == 0 ? 0x00u : 0x80u));
        }
        n = (int)m;
    }
    o.append((const char*)buf, (size_t)n);
}

void poke16(char* p, uint32_t v) {
    p[0] = (char)((v >> 8) & 0xFFu);
    p[1] = (char)(v & 0xFFu);
}

void poke32(char* p, uint32_t v) {
    p[0] = (char)((v >> 24) & 0xFFu);
    p[1] = (char)((v >> 16) & 0xFFu);
    p[2] = (char)((v >> 8) & 0xFFu);
    p[3] = (char)(v & 0xFFu);
}

// Signed big-endian two's complement over `bytes` in {1,2,3,4,6,8}.
void put_int_be(std::string& body, int64_t v, int bytes) {
    for (int k = bytes - 1; k >= 0; --k) body.push_back((char)((v >> (8 * k)) & 0xFFu));
}

// Smallest serial type that carries `v`; the payload bytes are appended to
// `body`. Serial types 1..6 mean 1,2,3,4,6,8 signed bytes; 8 and 9 are the
// literals 0 and 1 with no bytes at all.
uint32_t int_serial(int64_t v, std::string& body) {
    if (v == 0) return 8;
    if (v == 1) return 9;
    int n;
    if (v >= -128 && v <= 127) n = 1;
    else if (v >= -32768 && v <= 32767) n = 2;
    else if (v >= -8388608LL && v <= 8388607LL) n = 3;
    else if (v >= -2147483648LL && v <= 2147483647LL) n = 4;
    else if (v >= -140737488355328LL && v <= 140737488355327LL) n = 6;
    else n = 8;
    put_int_be(body, v, n);
    switch (n) {
        case 1: return 1;
        case 2: return 2;
        case 3: return 3;
        case 4: return 4;
        case 6: return 5;
        default: return 6;
    }
}

void put_double_be(std::string& body, double d) {
    uint64_t bits = 0;
    std::memcpy(&bits, &d, 8);
    for (int k = 7; k >= 0; --k) body.push_back((char)((bits >> (8 * k)) & 0xFFu));
}

// One record: varint(header size) + varint serial types + body. The header
// size varint counts itself, so it settles after a couple of corrections.
std::string encode_record(const std::vector<SqlValue>& vals) {
    std::string types, body;
    for (const SqlValue& v : vals) {
        switch (v.kind) {
            case SqlValue::Kind::Null:
                put_varint(types, 0);
                break;
            case SqlValue::Kind::Int:
                put_varint(types, int_serial(v.i, body));
                break;
            case SqlValue::Kind::Real:
                put_varint(types, 7);
                put_double_be(body, v.d);
                break;
            case SqlValue::Kind::Text:
                put_varint(types, (uint64_t)(2 * v.text.size() + 13));
                body += v.text;
                break;
        }
    }
    size_t h = types.size() + 1;
    while (varint_size(h) + types.size() != h) h = types.size() + varint_size(h);
    std::string o;
    o.reserve(h + body.size());
    put_varint(o, h);
    o += types;
    o += body;
    return o;
}

// The local (in-cell) part of a payload of P bytes (fileformat2.html, B-tree
// Pages). index_page selects the index thresholds: table leaves use
// X = usable-35, index pages X = ((usable-12)*64/255)-23, both with the same
// minimum M and the K = M + (P-M) mod (usable-4) spill rule.
size_t local_payload(size_t payload, size_t usable, bool index_page) {
    const size_t x = index_page ? ((usable - 12) * 64 / 255) - 23 : usable - 35;
    if (payload <= x) return payload;
    const size_t m = ((usable - 12) * 32 / 255) - 23;
    const size_t k = m + ((payload - m) % (usable - 4));
    return k <= x ? k : m;
}

// A cell in the level being packed. `payload` indexes the shared payload
// pool; kNoPayload marks table-interior cells, which carry only a child
// pointer and a rowid key.
constexpr size_t kNoPayload = (size_t)-1;

struct CellRef {
    uint64_t key = 0;          // table: rowid (leaf) or divider rowid (interior)
    size_t payload = kNoPayload;
    int child = -1;            // interior cells: left-child page number
};

struct Level {
    std::vector<int> pages;         // page numbers, traversal order
    std::vector<uint64_t> max_key;  // table mode: largest key under each page
    std::vector<size_t> promoted;   // index mode: payload each non-final page
                                    // hands up to its parent (the last cell)
};

// Overflow chain for the payload tail. All page allocations happen while the
// cell image is still a local buffer, so no page reference can be
// invalidated by the page vector growing.
void append_payload(std::string& img, std::vector<std::string>& pages,
                    const std::string& payload, bool index_page, size_t page_size) {
    const size_t p = payload.size();
    const size_t local = local_payload(p, page_size, index_page);
    img.append(payload, 0, local);
    if (local >= p) return;
    std::vector<uint32_t> chain;
    {
        size_t rest = p - local;
        while (rest > 0) {
            pages.emplace_back(page_size, '\0');
            chain.push_back((uint32_t)pages.size());
            rest -= std::min<size_t>(rest, page_size - 4);
        }
    }
    {
        char b[4];
        poke32(b, chain.front());
        img.append(b, 4);
    }
    size_t off = local;
    for (size_t i = 0; i < chain.size(); ++i) {
        char* pg = pages[chain[i] - 1].data();
        const size_t chunk = std::min<size_t>(p - off, page_size - 4);
        poke32(pg, i + 1 < chain.size() ? chain[i + 1] : 0);
        std::memcpy(pg + 4, payload.data() + off, chunk);
        off += chunk;
    }
}

// One complete cell image (what sits inside a page). Table leaf:
// varint(P) varint(rowid) payload [overflow ptr]. Index leaf:
// varint(P) payload [overflow ptr]. Table interior: child ptr varint(key).
// Index interior: child ptr varint(P) payload [overflow ptr].
void build_cell_image(std::string& img, std::vector<std::string>& pages, const CellRef& c,
                      const std::vector<std::string>& payloads, bool is_leaf, bool is_table,
                      size_t page_size) {
    const bool has_payload = c.payload != kNoPayload;
    if (!is_leaf) {
        char b[4];
        poke32(b, (uint32_t)c.child);
        img.append(b, 4);
    }
    if (!has_payload) {          // table interior: key only
        put_varint(img, c.key);
        return;
    }
    const std::string& p = payloads[c.payload];
    put_varint(img, p.size());
    if (is_leaf && is_table) put_varint(img, c.key);   // rowid
    append_payload(img, pages, p, !is_table, page_size);
}

// Pure byte size of one cell (no allocations), so page filling is decided
// before anything is emitted.
size_t cell_size_of(const CellRef& c, const std::vector<size_t>& psz, bool is_leaf,
                    bool is_table, size_t page_size) {
    const bool has_payload = c.payload != kNoPayload;
    size_t s = 0;
    if (!is_leaf) s += 4;
    if (!has_payload) return s + varint_size(c.key);
    s += varint_size(psz[c.payload]);
    if (is_leaf && is_table) s += varint_size(c.key);
    const size_t p = psz[c.payload];
    const size_t local = local_payload(p, page_size, !is_table);
    s += local + (local < p ? 4 : 0);
    return s;
}

// Copies the b-tree page header fields and the cell pointer array into a
// finished page. hdr0 is the byte count reserved before the b-tree header
// (100 on page 1, where the database header lives).
void finish_page_header(std::string& pg, uint8_t type, size_t ncells, size_t content_start,
                        size_t hdr0, size_t hdr, int rightmost, const std::vector<size_t>& off) {
    pg[hdr0] = (char)type;
    poke16(&pg[hdr0 + 1], 0);                       // first freeblock
    poke16(&pg[hdr0 + 3], (uint32_t)ncells);
    poke16(&pg[hdr0 + 5], (uint32_t)content_start);
    pg[hdr0 + 7] = 0;                               // fragmented free bytes
    if (type == 5 || type == 2) poke32(&pg[hdr0 + 8], (uint32_t)rightmost);
    for (size_t k = 0; k < ncells; ++k) poke16(&pg[hdr0 + hdr + 2 * k], (uint32_t)off[k]);
}

// Packs one level of pages. Interior pages of an index b-tree hand their last
// cell up to the parent (the divider key is not duplicated in the child),
// which is why `promoted` exists; every non-final page is filled to capacity,
// so it always keeps at least one cell after the hand-up.
Level pack_level(const std::vector<CellRef>& cells, const std::vector<int>& child_pages,
                 const std::vector<uint64_t>& child_max, const std::vector<std::string>& payloads,
                 bool is_leaf, bool is_table, size_t page_size,
                 std::vector<std::string>& pages) {
    Level out;
    std::vector<size_t> psz(payloads.size());
    for (size_t i = 0; i < payloads.size(); ++i) psz[i] = payloads[i].size();

    struct Range { size_t b, e; };
    std::vector<Range> ranges;
    {
        const size_t avail = page_size - (is_leaf ? 8 : 12);
        size_t pos = 0;
        while (pos < cells.size()) {
            const size_t start = pos;
            size_t used = 0;
            while (pos < cells.size()) {
                const size_t cs = cell_size_of(cells[pos], psz, is_leaf, is_table, page_size);
                if (used + cs + 2 > avail) break;
                used += cs + 2;
                ++pos;
            }
            if (pos == start) ++pos;   // unreachable: any one cell fits a page
            ranges.push_back({start, pos});
        }
    }
    if (ranges.empty()) {
        // An empty b-tree is one empty leaf page, the way SQLite leaves a
        // freshly created empty table.
        pages.emplace_back(page_size, '\0');
        finish_page_header(pages.back(), is_table ? 13 : 10, 0, page_size, 0, 8, -1, {});
        out.pages.push_back((int)pages.size());
        if (is_table) out.max_key.push_back(0);
        return out;
    }

    const bool promote = !is_table && ranges.size() > 1;
    for (size_t r = 0; r < ranges.size(); ++r) {
        const bool is_final = (r + 1 == ranges.size());
        size_t b = ranges[r].b, e = ranges[r].e;
        size_t rmost = e;   // child index of the right-most subtree
        if (promote && !is_final) {
            out.promoted.push_back(cells[e - 1].payload);
            // The handed-up cell's left child becomes this page's right-most
            // pointer: that subtree holds the keys between this page's last
            // divider and the next cell.
            rmost = e - 1;
            --e;
        }
        pages.emplace_back(page_size, '\0');
        const size_t pno = pages.size();

        // Cells are placed from the end of the page downwards, the way
        // SQLite's balance() leaves them; the pointer array stays in key
        // order regardless.
        size_t used = 0;
        std::vector<size_t> off(e - b);
        for (size_t i = e; i-- > b;) {
            std::string cellbuf;
            build_cell_image(cellbuf, pages, cells[i], payloads, is_leaf, is_table, page_size);
            used += cellbuf.size();
            const size_t at = page_size - used;
            std::memcpy(&pages[pno - 1][at], cellbuf.data(), cellbuf.size());
            off[i - b] = at;
        }
        std::string& pg = pages[pno - 1];
        if (is_leaf) {
            finish_page_header(pg, is_table ? 13 : 10, e - b, page_size - used, 0, 8, -1, off);
        } else {
            finish_page_header(pg, is_table ? 5 : 2, e - b, page_size - used, 0, 12,
                               child_pages[rmost], off);
        }
        out.pages.push_back((int)pno);
        if (is_table) out.max_key.push_back(is_leaf ? cells[e - 1].key : child_max[rmost]);
    }
    return out;
}

// Bulk-builds one b-tree bottom-up. Leaves first, then interior levels until
// a single page remains; that page is the root.
int build_btree(const std::vector<CellRef>& cells, const std::vector<std::string>& payloads,
                bool is_table, size_t page_size, std::vector<std::string>& pages) {
    Level lvl = pack_level(cells, {}, {}, payloads, /*is_leaf=*/true, is_table, page_size, pages);
    while (lvl.pages.size() > 1) {
        const size_t m = lvl.pages.size();
        std::vector<CellRef> up(m - 1);
        for (size_t i = 0; i + 1 < m; ++i) {
            CellRef c;
            c.child = lvl.pages[i];
            if (is_table) c.key = lvl.max_key[i];     // divider = max of left child
            else c.payload = lvl.promoted[i];
            up[i] = c;
        }
        lvl = pack_level(up, lvl.pages, lvl.max_key, payloads, false, is_table, page_size, pages);
    }
    return lvl.pages.empty() ? -1 : lvl.pages[0];
}

} // namespace

// ---------------------------------------------------------------------------
// SqliteFile
// ---------------------------------------------------------------------------
SqliteFile::SqliteFile(uint32_t page_size) {
    size_t ps = page_size;
    if (ps < 512 || ps > 32768 || (ps & (ps - 1)) != 0) ps = 4096;
    page_size_ = (uint32_t)ps;
}

int SqliteFile::add_table(const char* name, const std::vector<SqlColumn>& columns) {
    Table tb;
    tb.name = name;
    tb.columns = columns;
    tables_.push_back(std::move(tb));
    return (int)tables_.size() - 1;
}

void SqliteFile::add_row(const std::vector<SqlValue>& values) {
    Table& tb = tables_.back();
    const uint64_t rowid = tb.payloads.size() + 1;
    tb.payloads.push_back(encode_record(values));
    // The index key record carries the rowid after the indexed column, the
    // way SQLite's own index entries do. Only INTEGER columns are indexed;
    // a NULL there simply gets no index entry (size is never NULL).
    if (index_table_ == (int)tables_.size() - 1 && index_col_ >= 0 &&
        index_col_ < (int)values.size() &&
        values[(size_t)index_col_].kind == SqlValue::Kind::Int) {
        index_keys_.push_back({values[(size_t)index_col_].i, rowid});
        index_payloads_.push_back(encode_record({values[(size_t)index_col_],
                                                 SqlValue::int_((long long)rowid)}));
    }
}

void SqliteFile::add_index(const char* name, int table, int column) {
    if (table < 0 || table >= (int)tables_.size()) return;
    index_table_ = table;
    index_col_ = column >= 0 && column < (int)tables_[(size_t)table].columns.size() ? column : -1;
    index_name_ = name;
}

std::string SqliteFile::finish() {
    // Page 1 is allocated first and stays reserved for sqlite_master.
    std::vector<std::string> pages;
    pages.emplace_back(page_size_, '\0');

    struct Entry {
        std::string type, name, tbl, sql;
        int root = 0;
    };
    std::vector<Entry> schema;

    for (const Table& tb : tables_) {
        std::vector<CellRef> cells(tb.payloads.size());
        for (size_t i = 0; i < cells.size(); ++i) {
            cells[i].key = i + 1;
            cells[i].payload = i;
        }
        std::string sql = "CREATE TABLE " + tb.name + "(";
        for (size_t k = 0; k < tb.columns.size(); ++k) {
            if (k) sql += ", ";
            sql += tb.columns[k].name;
            sql += ' ';
            sql += tb.columns[k].type;
        }
        sql += ")";
        const int root = build_btree(cells, tb.payloads, true, page_size_, pages);
        if (root < 0) return {};
        schema.push_back({"table", tb.name, tb.name, std::move(sql), root});
    }

    if (!index_name_.empty() && index_table_ >= 0 && index_table_ < (int)tables_.size()) {
        const Table& tb = tables_[(size_t)index_table_];
        // Sort the key records by (value, rowid): an index b-tree is ordered
        // by the indexed column, ties broken by the rowid that closes each
        // key record.
        std::vector<size_t> order(index_keys_.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [this](size_t a, size_t b) {
            const auto& ka = index_keys_[a];
            const auto& kb = index_keys_[b];
            if (ka.first != kb.first) return ka.first < kb.first;
            return ka.second < kb.second;
        });
        std::vector<std::string> sorted;
        sorted.reserve(order.size());
        std::vector<CellRef> cells(order.size());
        for (size_t k = 0; k < order.size(); ++k) {
            sorted.push_back(index_payloads_[order[k]]);
            cells[k].payload = k;
        }
        std::string sql = "CREATE INDEX " + index_name_ + " ON " + tb.name + "(" +
                          (index_col_ >= 0 ? tb.columns[(size_t)index_col_].name : "") + ")";
        const int root = build_btree(cells, sorted, false, page_size_, pages);
        if (root < 0) return {};
        schema.push_back({"index", index_name_, tb.name, std::move(sql), root});
    }

    // sqlite_master rows: type, name, tbl_name, rootpage, sql.
    std::vector<std::string> mp;
    mp.reserve(schema.size());
    for (const Entry& e : schema) {
        mp.push_back(encode_record({SqlValue::text_(e.type), SqlValue::text_(e.name),
                                    SqlValue::text_(e.tbl), SqlValue::int_(e.root),
                                    SqlValue::text_(e.sql)}));
    }
    std::vector<CellRef> mc(mp.size());
    for (size_t i = 0; i < mp.size(); ++i) {
        mc[i].key = i + 1;
        mc[i].payload = i;
    }

    // The schema b-tree root is page 1: a table leaf whose content area starts
    // 100 bytes in, after the database header. Cells fill from the end.
    constexpr size_t kHdr0 = 100, kHdr = 8;
    size_t used = 0;
    std::vector<size_t> off(mp.size());
    for (size_t i = mc.size(); i-- > 0;) {
        std::string cellbuf;
        build_cell_image(cellbuf, pages, mc[i], mp, true, true, page_size_);
        used += cellbuf.size();
        const size_t at = page_size_ - used;
        if (at < kHdr0 + kHdr + 2 * mc.size()) return {};   // schema outgrew page 1
        std::memcpy(&pages[0][at], cellbuf.data(), cellbuf.size());
        off[i] = at;
    }
    finish_page_header(pages[0], 13, mc.size(), page_size_ - used, kHdr0, kHdr, -1, off);

    // The 100-byte database header.
    char* h = pages[0].data();
    std::memcpy(h, "SQLite format 3\0", 16);
    poke16(h + 16, page_size_);
    h[18] = 1;                    // write version: legacy (rollback journal)
    h[19] = 1;                    // read version
    h[20] = 0;                    // reserved bytes per page
    h[21] = 64;                   // max embedded payload fraction (fixed)
    h[22] = 32;                   // min embedded payload fraction (fixed)
    h[23] = 32;                   // leaf payload fraction (fixed)
    poke32(h + 24, 1);            // change counter
    poke32(h + 28, (uint32_t)pages.size());   // database size in pages
    poke32(h + 32, 0);            // first freelist trunk page
    poke32(h + 36, 0);            // freelist page count
    poke32(h + 40, 1);            // schema cookie
    poke32(h + 44, 4);            // schema format number
    poke32(h + 48, 0);            // default page cache size
    poke32(h + 52, 0);            // largest root b-tree page (autovacuum)
    poke32(h + 56, 1);            // text encoding: UTF-8
    poke32(h + 60, 0);            // user version
    poke32(h + 64, 0);            // incremental vacuum
    poke32(h + 68, 0);            // application id
    // bytes 72..91 are reserved and stay zero
    poke32(h + 92, 1);            // version-valid-for == change counter
    poke32(h + 96, 3046000);      // SQLITE_VERSION_NUMBER of the writer

    std::string out;
    out.reserve(pages.size() * (size_t)page_size_);
    for (const std::string& p : pages) out += p;
    return out;
}

// ===========================================================================
// Reader. The inverse of the writer above: enough of the SQLite file format
// to walk table b-trees back into rows, then rebuild the Tree from the
// `nodes` table. Strict about structure; every refusal names the problem.
// ===========================================================================
namespace {

bool rd_varint(const std::string& b, size_t& p, size_t end, uint64_t& out) {
    out = 0;
    for (int i = 0; i < 8; ++i) {
        if (p >= end) return false;
        const unsigned char c = (unsigned char)b[p++];
        out = (out << 7) | (uint64_t)(c & 0x7Fu);
        if (!(c & 0x80u)) return true;
    }
    if (p >= end) return false;
    out = (out << 8) | (uint64_t)(unsigned char)b[p++];
    return true;
}

uint16_t rd16be(const std::string& b, size_t p) {
    return (uint16_t)(((uint16_t)(unsigned char)b[p] << 8) | (unsigned char)b[p + 1]);
}

uint32_t rd32be(const std::string& b, size_t p) {
    return ((uint32_t)(unsigned char)b[p] << 24) |
           ((uint32_t)(unsigned char)b[p + 1] << 16) |
           ((uint32_t)(unsigned char)b[p + 2] << 8) |
           (uint32_t)(unsigned char)b[p + 3];
}

struct SqlCell {
    bool is_null = true;
    int64_t i = 0;
    double d = 0.0;
    std::string s;
};

int64_t signed_be(const char* d, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; ++i) v = (v << 8) | (unsigned char)d[i];
    if (n < 8 && (v & (1ull << (8 * n - 1)))) v |= ~((1ull << (8 * n)) - 1);
    return (int64_t)v;
}

bool decode_record(const std::string& payload, std::vector<SqlCell>& out, std::string& err) {
    out.clear();
    size_t p = 0;
    uint64_t hsz = 0;
    if (!rd_varint(payload, p, payload.size(), hsz) || hsz < p || hsz > payload.size()) {
        err = "malformed SQLite record header";
        return false;
    }
    std::vector<uint64_t> types;
    while (p < (size_t)hsz) {
        uint64_t st = 0;
        if (!rd_varint(payload, p, (size_t)hsz, st)) {
            err = "truncated SQLite record serial types";
            return false;
        }
        types.push_back(st);
    }
    size_t body = (size_t)hsz;
    for (uint64_t st : types) {
        SqlCell c;
        if (st == 0) {
            out.push_back(c);
            continue;
        }
        size_t n = 0;
        if (st >= 1 && st <= 4) n = (size_t)st;
        else if (st == 5) n = 6;
        else if (st == 6 || st == 7) n = 8;
        else if (st == 8 || st == 9) n = 0;
        else if (st >= 12) n = (size_t)((st - (st & 1u ? 13u : 12u)) / 2);
        else {
            err = "invalid SQLite serial type";
            return false;
        }
        if (n > payload.size() - body) {
            err = "truncated SQLite record body";
            return false;
        }
        if (st >= 1 && st <= 6) {
            c.is_null = false;
            c.i = signed_be(payload.data() + body, n);
            body += n;
        } else if (st == 7) {
            uint64_t bits = 0;
            for (size_t k = 0; k < 8; ++k) bits = (bits << 8) | (unsigned char)payload[body + k];
            std::memcpy(&c.d, &bits, 8);
            c.is_null = false;
            body += 8;
        } else if (st == 8) {
            c.is_null = false;
            c.i = 0;
        } else if (st == 9) {
            c.is_null = false;
            c.i = 1;
        } else {   // text (odd) or blob (even) - both kept as bytes
            c.is_null = false;
            c.s.assign(payload.data() + body, n);
            body += n;
        }
        out.push_back(std::move(c));
    }
    return true;
}

bool read_table_rows(const std::string& db, uint32_t page, size_t page_size, size_t usable,
                     std::vector<std::vector<SqlCell>>& rows, std::string& err, int depth = 0) {
    if (depth > 32) { err = "SQLite b-tree is too deep"; return false; }
    const size_t npages = db.size() / page_size;
    if (page == 0 || page > npages) {
        err = "SQLite page " + std::to_string(page) + " is out of range";
        return false;
    }
    const size_t poff = (size_t)(page - 1) * page_size;
    const size_t hdr0 = page == 1 ? 100 : 0;
    if (poff + hdr0 + 8 > db.size()) { err = "truncated SQLite page"; return false; }
    const unsigned char type = (unsigned char)db[poff + hdr0];
    const size_t ncells = rd16be(db, poff + hdr0 + 3);
    const size_t ptr_base = poff + hdr0 + (type == 5 ? 12 : 8);
    if (ptr_base + 2 * ncells > poff + page_size) {
        err = "SQLite page cell pointer array overflows the page";
        return false;
    }
    if (type == 13) {           // table leaf
        for (size_t k = 0; k < ncells; ++k) {
            const size_t coff = poff + rd16be(db, ptr_base + 2 * k);
            if (coff < poff + hdr0 || coff >= poff + page_size) {
                err = "SQLite cell offset is out of range";
                return false;
            }
            size_t cp = coff;
            const size_t pend = poff + page_size;
            uint64_t psize = 0, rowid = 0;
            if (!rd_varint(db, cp, pend, psize) || !rd_varint(db, cp, pend, rowid)) {
                err = "truncated SQLite table cell";
                return false;
            }
            const size_t local = local_payload((size_t)psize, usable, false);
            if (local > psize || local > pend - cp) {
                err = "SQLite cell payload does not fit its page";
                return false;
            }
            std::string payload = db.substr(cp, local);
            cp += local;
            if (local < psize) {
                if (cp + 4 > pend) { err = "SQLite cell overflow pointer is missing"; return false; }
                uint32_t ov = rd32be(db, cp);
                size_t remaining = (size_t)psize - local;
                size_t guard = 0;
                while (remaining > 0) {
                    if (ov == 0 || ov > npages) {
                        err = "SQLite overflow chain points outside the file";
                        return false;
                    }
                    if (++guard > npages) { err = "SQLite overflow chain loops"; return false; }
                    const size_t ooff = (size_t)(ov - 1) * page_size;
                    if (ooff + usable > db.size()) { err = "truncated SQLite overflow page"; return false; }
                    const uint32_t next = rd32be(db, ooff);
                    const size_t chunk = std::min<size_t>(remaining, usable - 4);
                    payload.append(db, ooff + 4, chunk);
                    remaining -= chunk;
                    ov = next;
                }
            }
            std::vector<SqlCell> rec;
            if (!decode_record(payload, rec, err)) return false;
            rows.push_back(std::move(rec));
        }
        return true;
    }
    if (type == 5) {            // table interior
        for (size_t k = 0; k < ncells; ++k) {
            const size_t coff = poff + rd16be(db, ptr_base + 2 * k);
            if (coff + 4 > poff + page_size) {
                err = "SQLite interior cell offset is out of range";
                return false;
            }
            const uint32_t child = rd32be(db, coff);
            if (!read_table_rows(db, child, page_size, usable, rows, err, depth + 1)) return false;
        }
        const uint32_t right = rd32be(db, poff + hdr0 + 8);
        return read_table_rows(db, right, page_size, usable, rows, err, depth + 1);
    }
    err = "SQLite page " + std::to_string(page) + " is not a table b-tree page";
    return false;
}

std::string trim_ascii(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> parse_create_columns(const std::string& sql) {
    std::vector<std::string> cols;
    const size_t lp = sql.find('(');
    if (lp == std::string::npos) return cols;
    std::string cur;
    int depth = 0;
    char quote = 0;
    for (size_t i = lp + 1; i < sql.size(); ++i) {
        const char c = sql[i];
        if (quote) {
            if (c == quote) quote = 0;
            cur.push_back(c);
            continue;
        }
        if (c == '"' || c == '\'' || c == '`') { quote = c; cur.push_back(c); continue; }
        if (c == '(') { ++depth; cur.push_back(c); continue; }
        if (c == ')') {
            if (depth == 0) break;
            --depth;
            cur.push_back(c);
            continue;
        }
        if (c == ',' && depth == 0) {
            cols.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) cols.push_back(cur);
    std::vector<std::string> names;
    for (std::string part : cols) {
        part = trim_ascii(part);
        if (part.empty()) continue;
        // First token is the column name; strip identifier quoting.
        size_t e = 0;
        while (e < part.size() && part[e] != ' ' && part[e] != '\t' && part[e] != '(') ++e;
        std::string n = part.substr(0, e);
        if (n.size() >= 2 && ((n.front() == '"' && n.back() == '"') ||
                              (n.front() == '`' && n.back() == '`') ||
                              (n.front() == '[' && n.back() == ']')))
            n = n.substr(1, n.size() - 2);
        for (char& c : n) c = (char)tolower((unsigned char)c);
        names.push_back(n);
    }
    return names;
}

std::string cell_str(const std::vector<SqlCell>& row, int idx) {
    if (idx < 0 || (size_t)idx >= row.size() || row[(size_t)idx].is_null) return {};
    return row[(size_t)idx].s;
}

bool cell_int(const std::vector<SqlCell>& row, int idx, int64_t& out) {
    if (idx < 0 || (size_t)idx >= row.size() || row[(size_t)idx].is_null) return false;
    out = row[(size_t)idx].i;
    return true;
}

uint16_t flags_from_attrs(const std::string& a) {
    uint16_t f = 0;
    for (char c : a) {
        switch (c) {
            case 'D': f |= NF_DIR; break;
            case 'R': f |= NF_REPARSE; break;
            case 'H': f |= NF_HIDDEN; break;
            case 'S': f |= NF_SYSTEM; break;
            case 'C': f |= NF_COMPRESSED; break;
            case 'P': f |= NF_SPARSE; break;
            case 'L': f |= NF_HARDLINK; break;
            case 'M': f |= NF_META; break;
            default: break;
        }
    }
    return f;
}

bool path_is_under(const std::string& root, const std::string& p) {
    if (p == root) return true;
    if (root.empty() || p.size() <= root.size()) return false;
    const char last = root.back();
#if !defined(_WIN32)
    if (p.compare(0, root.size(), root) != 0) return false;
    return last == '/' || p[root.size()] == '/';
#else
    if (last == '\\' || last == '/') {
        return _strnicmp(p.c_str(), root.c_str(), root.size()) == 0;
    }
    return _strnicmp(p.c_str(), root.c_str(), root.size()) == 0 &&
           (p[root.size()] == '\\' || p[root.size()] == '/');
#endif
}

} // namespace

bool sqlite_read(const std::string& db, Tree& out, std::string& err) {
    err.clear();
    out.clear();
    if (db.size() < 100 || std::memcmp(db.data(), "SQLite format 3\0", 16) != 0) {
        err = "not a SQLite 3 database (missing the SQLite format 3 header)";
        return false;
    }
    uint32_t page_size = rd16be(db, 16);
    if (page_size == 1) page_size = 65536;
    if (page_size < 512 || page_size > 65536 || (page_size & (page_size - 1)) != 0) {
        err = "SQLite header has an invalid page size";
        return false;
    }
    if (db.size() % page_size != 0) {
        err = "SQLite file size is not a whole number of pages";
        return false;
    }
    const uint32_t reserved = (unsigned char)db[20];
    if (reserved >= page_size) {
        err = "SQLite header reserved-byte count is invalid";
        return false;
    }
    const size_t usable = page_size - reserved;

    std::vector<std::vector<SqlCell>> schema;
    if (!read_table_rows(db, 1, page_size, usable, schema, err)) return false;

    uint32_t nodes_root = 0;
    std::string nodes_sql;
    bool found = false;
    for (const auto& row : schema) {
        if (row.size() < 5) continue;
        if (cell_str(row, 0) == "table" && cell_str(row, 1) == "nodes") {
            int64_t rp = 0;
            if (!cell_int(row, 3, rp) || rp <= 0) {
                err = "SQLite nodes table has an invalid root page";
                return false;
            }
            nodes_root = (uint32_t)rp;
            nodes_sql = cell_str(row, 4);
            found = true;
            break;
        }
    }
    if (!found) {
        err = "SQLite file has no nodes table (expected a Volundex SQLite export)";
        return false;
    }
    const std::vector<std::string> names = parse_create_columns(nodes_sql);
    if (names.empty()) {
        err = "SQLite nodes table schema could not be parsed";
        return false;
    }
    auto col_of = [&](const char* n) -> int {
        for (size_t i = 0; i < names.size(); ++i)
            if (names[i] == n) return (int)i;
        return -1;
    };
    const int c_path  = col_of("path");
    const int c_name  = col_of("name");
    const int c_type  = col_of("type");
    const int c_size  = col_of("size");
    const int c_alloc = col_of("alloc");
    const int c_files = col_of("files");
    const int c_dirs  = col_of("dirs");
    const int c_mtime = col_of("mtime");
    const int c_attrs = col_of("attrs");
    if (c_path < 0) {
        err = "SQLite nodes table has no path column; a reloadable export needs the "
              "default columns or at least path (it was probably written with --columns "
              "that omitted path)";
        return false;
    }

    std::vector<std::vector<SqlCell>> rows;
    if (!read_table_rows(db, nodes_root, page_size, usable, rows, err)) return false;
    if (rows.empty()) {
        err = "SQLite nodes table has no rows";
        return false;
    }

    // Every exported row's path. The first row of a full export is the root;
    // for filtered exports without a root row, rebuild a synthetic root from
    // the common directory prefix.
    std::vector<std::string> paths;
    paths.reserve(rows.size());
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        const auto& row = rows[ri];
        std::string p = cell_str(row, c_path);
        if (p.empty() && ri != 0) {
            err = "SQLite nodes row has an empty path";
            return false;
        }
        paths.push_back(std::move(p));
    }
    std::string root_path = paths[0];
    bool root_ok = true;
    if (!root_path.empty()) {
        for (const auto& p : paths) if (!path_is_under(root_path, p)) { root_ok = false; break; }
    }
    if (!root_ok) {
        // Common prefix up to a separator.
        std::string common = paths[0];
        for (size_t i = 1; i < paths.size(); ++i) {
            size_t k = 0;
            while (k < common.size() && k < paths[i].size() &&
#if defined(_WIN32)
                   tolower((unsigned char)common[k]) == tolower((unsigned char)paths[i][k]))
#else
                   common[k] == paths[i][k])
#endif
                ++k;
            common.resize(k);
        }
        const size_t cut = common.find_last_of(VOLUNDEX_SEPS);
        root_path = cut == std::string::npos ? std::string() : common.substr(0, cut);
        if (root_path.size() == 2 && root_path[1] == ':') root_path += '\\';
        if (root_path.empty()) {
            err = "SQLite nodes rows do not share a root path";
            return false;
        }
    }

    // Which paths are directories: the explicit `type` column when present,
    // otherwise every ancestor of a row path is a directory.
    std::unordered_map<std::string, char> dir_paths;
    for (const auto& p : paths) {
        std::string cur = p;
        for (;;) {
            const size_t sep = cur.find_last_of(VOLUNDEX_SEPS);
            if (sep == std::string::npos || sep < root_path.size()) break;
            cur = cur.substr(0, sep);
            if (cur.size() == 2 && cur[1] == ':') cur += '\\';
            if (cur.size() < root_path.size()) break;
            dir_paths[cur] = 1;
            if (cur == root_path) break;
        }
    }

    struct Saved {
        bool has_size = false, has_alloc = false, has_files = false, has_dirs = false, has_mtime = false;
        uint64_t size = 0, alloc = 0, files = 0, dirs = 0;
        int64_t mtime = 0;
    };
    std::vector<Saved> saved(1);   // grows with nodes

    const std::wstring wroot = utf8_to_wide(root_path);
    out.names = wroot;
    out.nodes[0].name_off = 0;
    out.nodes[0].name_len = (uint32_t)wroot.size();
    out.nodes[0].flags = NF_DIR;

    std::unordered_map<std::string, uint32_t> id_of;
    id_of[root_path] = 0;
    for (size_t ri = 0; ri < rows.size(); ++ri) {
        const auto& row = rows[ri];
        const std::string& path = paths[ri];
        const int64_t v_size = [&] { int64_t v = 0; return cell_int(row, c_size, v) ? v : 0; }();
        const bool h_size = c_size >= 0 && (size_t)c_size < row.size() && !row[(size_t)c_size].is_null;
        const int64_t v_alloc = [&] { int64_t v = 0; return cell_int(row, c_alloc, v) ? v : 0; }();
        const bool h_alloc = c_alloc >= 0 && (size_t)c_alloc < row.size() && !row[(size_t)c_alloc].is_null;
        const int64_t v_files = [&] { int64_t v = 0; return cell_int(row, c_files, v) ? v : 0; }();
        const bool h_files = c_files >= 0 && (size_t)c_files < row.size() && !row[(size_t)c_files].is_null;
        const int64_t v_dirs = [&] { int64_t v = 0; return cell_int(row, c_dirs, v) ? v : 0; }();
        const bool h_dirs = c_dirs >= 0 && (size_t)c_dirs < row.size() && !row[(size_t)c_dirs].is_null;
        const int64_t v_mtime = [&] { int64_t v = 0; return cell_int(row, c_mtime, v) ? v : 0; }();
        const bool h_mtime = c_mtime >= 0 && (size_t)c_mtime < row.size() && !row[(size_t)c_mtime].is_null;

        uint16_t flags = c_attrs >= 0 ? flags_from_attrs(cell_str(row, c_attrs)) : 0;
        bool is_dir = false;
        if (c_type >= 0) {
            const std::string t = cell_str(row, c_type);
            if (t == "dir") is_dir = true;
            else if (t == "hardlink") flags |= NF_HARDLINK;
            else if (t == "file") flags &= (uint16_t)~NF_DIR;
            else if (dir_paths.count(path)) is_dir = true;
        } else {
            is_dir = dir_paths.count(path) != 0;
        }
        if (path == root_path) {
            out.nodes[0].flags = (uint16_t)((flags | NF_DIR) & ~NF_HARDLINK);
            Saved s;
            s.has_size = h_size; s.size = (uint64_t)std::max<int64_t>(0, v_size);
            s.has_alloc = h_alloc; s.alloc = (uint64_t)std::max<int64_t>(0, v_alloc);
            s.has_files = h_files; s.files = (uint64_t)std::max<int64_t>(0, v_files);
            s.has_dirs = h_dirs; s.dirs = (uint64_t)std::max<int64_t>(0, v_dirs);
            s.has_mtime = h_mtime; s.mtime = v_mtime;
            saved[0] = s;
            continue;
        }
        if (id_of.count(path)) {
            err = "SQLite nodes table has a duplicate path: " + path;
            return false;
        }
        if (is_dir) flags |= NF_DIR; else flags &= (uint16_t)~NF_DIR;
        if (flags & NF_HARDLINK) flags &= (uint16_t)~NF_DIR;

        // Parent: strip components until an already-loaded ancestor is found.
        std::string parent_path = path;
        uint32_t parent_id = 0;
        for (;;) {
            const size_t sep = parent_path.find_last_of(VOLUNDEX_SEPS);
            if (sep == std::string::npos) break;
            parent_path = parent_path.substr(0, sep);
            if (parent_path.size() == 2 && parent_path[1] == ':') parent_path += '\\';
            auto it = id_of.find(parent_path);
            if (it != id_of.end()) { parent_id = it->second; break; }
            if (parent_path.size() <= root_path.size()) break;
        }
        std::string nm = c_name >= 0 ? cell_str(row, c_name) : std::string();
        if (nm.empty()) {
            const size_t sep = path.find_last_of(VOLUNDEX_SEPS);
            nm = sep == std::string::npos ? path : path.substr(sep + 1);
        }
        if (nm.empty()) {
            err = "SQLite nodes row has an empty name: " + path;
            return false;
        }
        const std::wstring wnm = utf8_to_wide(nm);
        const uint32_t id = out.add_node(parent_id, wnm.c_str(), wnm.size(), flags);
        id_of[path] = id;
        Saved s;
        s.has_size = h_size; s.size = (uint64_t)std::max<int64_t>(0, v_size);
        s.has_alloc = h_alloc; s.alloc = (uint64_t)std::max<int64_t>(0, v_alloc);
        s.has_files = h_files; s.files = (uint64_t)std::max<int64_t>(0, v_files);
        s.has_dirs = h_dirs; s.dirs = (uint64_t)std::max<int64_t>(0, v_dirs);
        s.has_mtime = h_mtime; s.mtime = v_mtime;
        saved.resize(out.nodes.size());
        saved[id] = s;
    }

    // The dates first: aggregate() takes the newest one in each folder from them.
    if (saved.size() != out.nodes.size()) saved.resize(out.nodes.size());
    for (size_t i = 0; i < out.nodes.size(); ++i)
        if (saved[i].has_mtime) out.nodes[i].mtime = saved[i].mtime;
    out.aggregate();
    // Restore the values the export recorded (a scoped export can legitimately
    // carry folder rollups whose children are not in the file). For a default
    // full export these equal aggregate()'s result, so nothing shifts.
    for (size_t i = 0; i < out.nodes.size(); ++i) {
        const Saved& s = saved[i];
        Node& n = out.nodes[i];
        if (s.has_size) n.size = s.size;
        if (s.has_alloc) n.alloc = s.alloc;
        if (s.has_files) n.files = s.files;
        if (s.has_dirs) n.dirs = s.dirs;
    }
    return true;
}

} // namespace volundex
