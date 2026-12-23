// Volundex - CSV / JSON / HTML / RTF report writers
// SPDX-License-Identifier: Apache-2.0
#include "report.h"
#include "volundex_version.h"
#include "query.h"
#include "rtf.h"
#include "snapshot.h"
#include "textreport.h"
#include "xls.h"
#include "sqlite_out.h"

// The detail columns resolve reparse targets on demand with Win32 calls; the
// content hashes stream files from hash.cpp. WIN32_LEAN_AND_MEAN is set by
// CMake, and no winsock header is needed here.
#include <windows.h>
#include <winioctl.h>
#include <aclapi.h>
#include <sddl.h>
#include <winver.h>
#include <objbase.h>
#include <shobjidl.h>
#include <propsys.h>
#include <propkey.h>
#include <propvarutil.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>

namespace volundex {
namespace {

void csv_field(std::string& o, const std::string& s) {
    // Excel and LibreOffice execute a cell whose first character is = + - @
    // (CSV formula injection). On a shared volume every file name is
    // attacker-controlled, so neutralise the leading character and quote.
    const bool formula = !s.empty() &&
        (s[0] == '=' || s[0] == '+' || s[0] == '-' || s[0] == '@' ||
         s[0] == '\t' || s[0] == '\r');
    bool need = formula || s.find_first_of(",\"\r\n") != std::string::npos;
    if (!need) { o += s; return; }
    o.push_back('"');
    if (formula) o.push_back('\'');
    for (char c : s) { if (c == '"') o += "\"\""; else o.push_back(c); }
    o.push_back('"');
}

std::string html_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&#39;"; break;
            default: o.push_back(c);
        }
    }
    return o;
}

std::string type_of(const Node& n) {
    if (n.is_dir()) return "dir";
    if (n.flags & NF_HARDLINK) return "hardlink";
    return "file";
}

// ===========================================================================
// Column model
// ===========================================================================
// The enum order is the canonical emission order: a selection is always
// written in this order, whatever order the caller listed the tokens in. Type
// is last because it is not selectable - it only exists for the historical
// default sets (C_Count must stay last).
enum Col : uint32_t {
    C_Name = 0, C_Size, C_Alloc, C_Files, C_Dirs, C_Pct, C_Mtime, C_Ext,
    C_Owner, C_Attrs, C_Path, C_Level, C_RelLevel, C_Optical, C_Errors,
    C_Growth, C_PctGrowth,
    // Detail columns.
    C_Md5, C_Sha256, C_Link, C_Pathlen, C_Created, C_Compr, C_Saved,
    // Extended detail columns: permissions, hardlink count, version
    // resource, Windows Property System.
    C_Acl, C_Hardlinks, C_FileVersion, C_Filedesc, C_ItemType, C_CameraModel,
    C_Newest,            // date of the newest file below a folder
    C_Type, C_Count
};

// One table drives the parser and all five columnar writers, so a new column is
// one row here plus a case in cell_text()/json_cell()/xlsx_cell()/
// xml_attr_col(). csv/title/json/xml are the per-format names: JSON keeps the
// field names of the 1.0 export (alloc, dirs) while XML keeps its own
// (allocated, folders), so neither document's existing consumers break.
struct ColInfo {
    const char* token;    // selector token; empty when the column is not selectable
    const char* csv;      // CSV header text
    const char* title;    // XLSX and HTML header text
    const char* json;     // JSON key
    const char* xml;      // XML attribute name
    uint16_t    width;    // XLSX column width
    bool        numeric;  // XLSX: numeric cell, and right-aligned in HTML
    Col         col;
};

const ColInfo kColInfo[] = {
    {"name",  "name",      "Name",      "name",      "name",      60, false, C_Name},
    {"size",  "size",      "Size",      "size",      "size",      14, true,  C_Size},
    {"alloc", "allocated", "Allocated", "alloc",     "allocated", 14, true,  C_Alloc},
    {"files", "files",     "Files",     "files",     "files",     12, true,  C_Files},
    {"dirs",  "folders",   "Folders",   "dirs",      "folders",   12, true,  C_Dirs},
    {"pct",   "pct",       "Share",     "pct",       "pct",        9, true,  C_Pct},
    {"mtime", "modified",  "Modified",  "mtime",     "modified",  20, false, C_Mtime},
    {"ext",   "extension", "Extension", "ext",       "ext",       12, false, C_Ext},
    {"owner", "owner",     "Owner",     "owner",     "owner",     28, false, C_Owner},
    {"attrs", "attrs",     "Attributes","attrs",     "attrs",     11, false, C_Attrs},
    {"path",  "path",      "Path",      "path",      "path",      90, false, C_Path},
    {"level", "level",     "Level",     "level",     "level",      7, true,  C_Level},
    {"rellevel", "rellevel", "Rel. level", "rellevel", "rellevel", 10, true, C_RelLevel},
    {"optical", "optical", "Optical",   "optical",   "optical",   14, true,  C_Optical},
    {"errors", "errors",   "Errors",    "errors",    "errors",     8, true,  C_Errors},
    {"growth", "growth",   "Growth",    "growth",    "growth",    14, true,  C_Growth},
    {"pctgrowth", "pctgrowth", "% Growth", "pctgrowth", "pctgrowth", 12, false, C_PctGrowth},
    {"md5",   "md5",       "MD5",       "md5",       "md5",       34, false, C_Md5},
    {"sha256","sha256",    "SHA256",    "sha256",    "sha256",    66, false, C_Sha256},
    {"link",  "link",      "Link target", "link",    "link",      40, false, C_Link},
    {"pathlen","pathlen",  "Path length", "pathlen", "pathlen",   12, true,  C_Pathlen},
    {"created","created",  "Created",   "created",   "created",   20, false, C_Created},
    {"compr", "compr",     "Compr. %",  "compr",     "compr",      9, true,  C_Compr},
    {"saved", "saved",     "Saved",     "saved",     "saved",     14, true,  C_Saved},
    {"acl",   "acl",       "ACL",       "acl",       "acl",       70, false, C_Acl},
    {"hardlinks", "hardlinks", "Hard links", "hardlinks", "hardlinks", 10, true, C_Hardlinks},
    {"fileversion", "fileversion", "File version", "fileversion", "fileversion", 16, false, C_FileVersion},
    {"filedesc", "filedesc", "File description", "filedesc", "filedesc", 36, false, C_Filedesc},
    {"itemtype", "itemtype", "Item type", "itemtype", "itemtype", 24, false, C_ItemType},
    {"cameramodel", "cameramodel", "Camera model", "cameramodel", "cameramodel", 24, false, C_CameraModel},
    {"newest", "newest",   "Newest file", "newest",  "newest",    20, false, C_Newest},
    {"",      "type",      "Type",      "type",      "type",      10, false, C_Type},
};

constexpr uint64_t bit_of(Col c) { return 1ull << (uint32_t)c; }

const ColInfo& info_of(Col c) { return kColInfo[(size_t)c]; }

// Historical default column sets, spelled out literally so the 1.0 byte
// sequence of each format is visible at the definition instead of derived.
const Col kDefaultTable[] = {C_Path, C_Type, C_Size, C_Alloc, C_Files, C_Dirs, C_Mtime};
constexpr size_t kDefaultTableN = sizeof kDefaultTable / sizeof kDefaultTable[0];

// XML carries different attributes on files (no aggregations) and folders.
const Col kDefaultXmlFile[] = {C_Name, C_Size, C_Alloc, C_Mtime};
const Col kDefaultXmlFolder[] = {C_Name, C_Size, C_Alloc, C_Files, C_Dirs, C_Mtime};

// -1 when the token is not a selectable column.
int col_from_token(const std::string& tok) {
    std::string lower;
    lower.reserve(tok.size());
    for (char c : tok) lower.push_back((char)tolower((unsigned char)c));
    if (lower == "permissions") lower = "acl";   // documented alias
    for (const ColInfo& ci : kColInfo) {
        if (!ci.token || !*ci.token) continue;
        if (lower == ci.token) return (int)ci.col;
    }
    return -1;
}

std::string allowed_column_list() {
    std::string s;
    for (const ColInfo& ci : kColInfo) {
        if (!ci.token || !*ci.token) continue;
        if (!s.empty()) s += ", ";
        s += ci.token;
    }
    return s;
}

// Resolve a selection to an ordered column list. `def`/`ndef` is the writer's
// historical set and is used verbatim when no columns were requested, which is
// what makes a default report byte-identical to the 1.0 export.
std::vector<Col> columns_of(const ReportOptions& o, const Col* def, size_t ndef) {
    if (o.columns.empty()) return std::vector<Col>(def, def + ndef);
    uint64_t bits = 0;
    for (const std::string& s : o.columns) {
        const int c = col_from_token(s);
        if (c >= 0) bits |= bit_of((Col)c);
    }
    std::vector<Col> v;
    v.reserve(kDefaultTableN);
    for (const ColInfo& ci : kColInfo) {
        if (ci.col == C_Type) continue;               // not selectable
        if (bits & bit_of(ci.col)) v.push_back(ci.col);
    }
    return v;
}

bool has_col(const std::vector<Col>& v, Col c) {
    return std::find(v.begin(), v.end(), c) != v.end();
}

// ------------------------------------------------------------------ selection
// 0-based depth below the scan root. Tree::add_node guarantees
// parent_index < child_index, so the walk is as long as the real depth; the
// 512 step guard mirrors Tree::path_of and stops a damaged arena from looping.
uint16_t depth_of(const Tree& t, uint32_t id) {
    if (id == t.root) return 0;
    uint16_t d = 0;
    for (uint32_t c = id; c != Node::kNoNode && c < t.nodes.size() && c != t.root && d < 512;
         c = t.nodes[c].parent) {
        ++d;
    }
    return d;
}

// Relative level: 0-based depth inside the scan root this row belongs to.
// A single-root scan is just depth_of(); a `(multi)` virtual root adds one
// level of grouping above its named roots, so each named root is rellevel 0.
uint16_t rellevel_of(const Tree& t, uint32_t id) {
    const uint16_t d = depth_of(t, id);
    if (d == 0) return 0;
    const std::wstring root_name = t.name_of(t.root);
    if (root_name == L"(multi)") return (uint16_t)(d - 1);
    return d;
}

// depth/min_size/elements in one place, so every format filters identically.
bool row_selected(const Tree& t, uint32_t id, const ReportOptions& o) {
    const Node& n = t.nodes[id];
    if (o.depth > 0 && (int)depth_of(t, id) > o.depth) return false;
    if (o.min_size && n.size < o.min_size) return false;
    if (o.elements == ReportOptions::Folders && !n.is_dir()) return false;
    if (o.elements == ReportOptions::Files && n.is_dir()) return false;
    return true;
}

// ----------------------------------------------------------------- row order
// Case-insensitive byte fold, the same comparison the HTML table's client-side
// sort applies (String.toLowerCase on the UTF-8 bytes).
int ci_cmp(const std::string& a, const std::string& b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        const int ca = tolower((unsigned char)a[i]);
        const int cb = tolower((unsigned char)b[i]);
        if (ca != cb) return ca < cb ? -1 : 1;
    }
    if (a.size() == b.size()) return 0;
    return a.size() < b.size() ? -1 : 1;
}

// One style.sort comparison. Ties keep scan order (the caller uses
// std::stable_sort), so a sorted export is deterministic on equal keys.
bool row_less(const Tree& t, uint32_t a, uint32_t b, const ReportStyle& st) {
    int c = 0;
    switch (st.sort) {
        case ReportSort::Name:  c = ci_cmp(t.utf8_name(a), t.utf8_name(b)); break;
        case ReportSort::Size:  { const auto x = t.nodes[a].size, y = t.nodes[b].size;
                                  c = x < y ? -1 : x > y ? 1 : 0; break; }
        case ReportSort::Alloc: { const auto x = t.nodes[a].alloc, y = t.nodes[b].alloc;
                                  c = x < y ? -1 : x > y ? 1 : 0; break; }
        case ReportSort::Files: { const auto x = t.nodes[a].files, y = t.nodes[b].files;
                                  c = x < y ? -1 : x > y ? 1 : 0; break; }
        case ReportSort::Mtime: { const auto x = t.nodes[a].mtime, y = t.nodes[b].mtime;
                                  c = x < y ? -1 : x > y ? 1 : 0; break; }
        default: return false;      // ReportSort::Scan: no reordering
    }
    if (st.descending) c = -c;
    return c < 0;
}

// The selection, in row order: scan order by default, style.sort applied when
// asked. Used by the CSV writer, the HTML data island and report_tree_table so
// all three agree.
std::vector<uint32_t> report_row_ids(const Tree& t, const ReportOptions& o) {
    std::vector<uint32_t> ids;
    ids.reserve(t.nodes.size());
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        if (row_selected(t, i, o)) ids.push_back(i);
    }
    if (o.style.sort != ReportSort::Scan) {
        std::stable_sort(ids.begin(), ids.end(),
                         [&t, &o](uint32_t a, uint32_t b) {
                             return row_less(t, a, b, o.style);
                         });
    }
    return ids;
}

// ----------------------------------------------------- reparse/link resolution
// FSCTL_GET_REPARSE_POINT returns a REPARSE_DATA_BUFFER whose layout depends on
// the tag. Only the two link-shaped tags carry a target path we can show:
// IO_REPARSE_TAG_MOUNT_POINT (junction) and IO_REPARSE_TAG_SYMLINK. Other tags
// (cloud placeholders, WOF, dedupe) are reparse points without a user-facing
// link target, and read as "-".
bool reparse_target_from_buffer(const unsigned char* b, size_t n, std::string& out) {
    out.clear();
    if (n < 8) return false;
    uint32_t tag = 0;
    memcpy(&tag, b, 4);
    const bool mount = tag == 0xA0000003u;     // IO_REPARSE_TAG_MOUNT_POINT
    const bool symlink = tag == 0xA000000Cu;   // IO_REPARSE_TAG_SYMLINK
    if (!mount && !symlink) return false;
    // MountPoint: 8-byte header + 8 bytes path-buffer header.
    // Symlink:    8-byte header + 12 bytes path-buffer header (extra Flags).
    const size_t pb = mount ? 16 : 20;
    if (n < pb) return false;
    uint16_t sub_off = 0, sub_len = 0, print_off = 0, print_len = 0;
    memcpy(&sub_off, b + 8, 2);
    memcpy(&sub_len, b + 10, 2);
    memcpy(&print_off, b + 12, 2);
    memcpy(&print_len, b + 14, 2);
    // Offsets are relative to the start of PathBuffer and lengths are bytes.
    size_t off = sub_off;
    size_t len = sub_len;
    if (print_len >= 2 && pb + print_off + print_len <= n) {
        off = print_off;
        len = print_len;
    }
    if (len < 2 || (len & 1u) != 0 || pb + off + len > n) return false;
    std::wstring w;
    w.reserve(len / 2);
    for (size_t k = 0; k + 1 < len; k += 2) {
        wchar_t ch = 0;
        memcpy(&ch, b + pb + off + k, 2);
        w.push_back(ch);
    }
    // Substitute names use the NT namespace prefix "\??\C:\..." - strip it so
    // the column reads like a path a user recognises.
    if (w.size() >= 4 && w.compare(0, 4, L"\\??\\") == 0) w.erase(0, 4);
    if (w.empty()) return false;
    out = wide_to_utf8(w);
    return !out.empty();
}

std::string resolve_reparse_target(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::vector<unsigned char> buf(16 * 1024);
    DWORD got = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0,
                                    buf.data(), (DWORD)buf.size(), &got, nullptr);
    CloseHandle(h);
    if (!ok || got < 8) return {};
    std::string out;
    if (!reparse_target_from_buffer(buf.data(), got, out)) return {};
    return out;
}

// ------------------------------------------------------------------- owners
// Owners repeat massively: a file's owner is almost always the owner of the
// directory that holds it. One lookup is a GetNamedSecurityInfoW plus a
// LookupAccountSidW - tens of microseconds - so resolving per row would turn a
// 1 M-row export into minutes of security-API calls.
//
// The cache is keyed by *directory node id*, the tree's identity for the
// directory path prefix: every child of a directory shares one key, so a single
// entry per directory covers both "the folder's own owner" (a folder row) and
// "the owner its files inherit" (every file row inside it).
//
//   folder row -> key is the folder itself
//   file row   -> key is its parent folder
//
// A miss calls owner_of_path() once for that directory's path and remembers the
// result, including an empty one (denied ACL, unmapped SID), so a locked-down
// folder costs one failed lookup instead of one per file inside it. In practice
// the number of security calls is the number of directories, not the number of
// rows: 1 M rows over 10 k folders is 10 k calls.
//
// The map is capped so a pathological tree cannot grow it without bound; past
// the cap owners are still resolved correctly but not cached (slower only).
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
    // Detail-column side data (hashes, link target), cached per node id for the
    // life of this writer call so md5+sha256 share one file read.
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
    std::string spill_;   // used once the map is full
};

// ------------------------------------------------------------------- columns
std::string pct_text(uint64_t part, uint64_t total) {
    char b[32];
    snprintf(b, sizeof b, "%.2f", total ? 100.0 * (double)part / (double)total : 0.0);
    return b;
}

// "D R H S C P L M", absent flags omitted (a plain file is empty). Mirrors
// NodeFlags; the letters are documented in report.h.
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

// Textual rendering of one cell, shared by CSV, HTML and XLSX (which overrides
// the numeric columns with real number cells).
struct GrowthInfo {
    bool had = false;        // the path existed in the baseline
    uint64_t base = 0;
    int64_t delta = 0;
};

GrowthInfo growth_of(const Tree& t, uint32_t id,
                     const std::unordered_map<std::string, uint64_t>* baseline) {
    GrowthInfo g;
    if (!baseline) return g;
    auto it = baseline->find(t.path_of(id));
    if (it != baseline->end()) { g.had = true; g.base = it->second; }
    const uint64_t cur = t.nodes[id].size;
    if (cur >= g.base) {
        const uint64_t d = cur - g.base;
        g.delta = d > (uint64_t)LLONG_MAX ? LLONG_MAX : (int64_t)d;
    } else {
        const uint64_t d = g.base - cur;
        g.delta = d > (uint64_t)LLONG_MAX ? LLONG_MIN : -(int64_t)d;
    }
    return g;
}

std::string growth_text(const Tree& t, uint32_t id,
                        const std::unordered_map<std::string, uint64_t>* baseline) {
    if (!baseline) return {};
    return std::to_string(growth_of(t, id, baseline).delta);
}

std::string pctgrowth_text(const Tree& t, uint32_t id,
                           const std::unordered_map<std::string, uint64_t>* baseline) {
    if (!baseline) return {};
    const GrowthInfo g = growth_of(t, id, baseline);
    const uint64_t cur = t.nodes[id].size;
    if (!g.had) return "new";
    if (g.base == 0) return cur > 0 ? "new" : "0.00";
    char b[48];
    snprintf(b, sizeof b, "%+.2f", 100.0 * (double)((long double)cur - (long double)g.base) /
                                         (double)g.base);
    return b;
}

std::string cell_text(const Tree& t, uint32_t id, Col c, uint64_t total, OwnerCache& owners,
                      const std::unordered_map<std::string, uint64_t>* baseline = nullptr) {
    const Node& n = t.nodes[id];
    switch (c) {
        case C_Name:  return t.utf8_name(id);
        case C_Type:  return type_of(n);
        case C_Size:  return std::to_string(n.size);
        case C_Alloc: return std::to_string(n.alloc);
        case C_Files: return std::to_string(n.files);
        case C_Dirs:  return std::to_string(n.dirs);
        case C_Pct:   return pct_text(n.size, total);
        case C_Mtime: return n.mtime > 0 ? iso8601(n.mtime) : std::string();
        case C_Ext:   return ext_of(t, id);
        case C_Owner: return owners.get(id);
        case C_Attrs: return attrs_of(n);
        case C_Path:  return t.path_of(id);
        case C_Level: return std::to_string((unsigned)depth_of(t, id));
        case C_RelLevel: return std::to_string((unsigned)rellevel_of(t, id));
        case C_Optical:  return std::to_string(optical_size_of(n));
        case C_Errors:   return std::to_string((unsigned long long)n.errors);
        case C_Growth:   return growth_text(t, id, baseline);
        case C_PctGrowth: return pctgrowth_text(t, id, baseline);
        case C_Md5:      return owners.md5(id);
        case C_Sha256:   return owners.sha256(id);
        case C_Link:     return owners.link_target(id);
        case C_Pathlen:  return std::to_string((unsigned)report_path_length(t, id));
        case C_Created:  return n.ctime > 0 ? iso8601(n.ctime) : std::string();
        case C_Compr: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (!report_compression_saved(n, sv, pct)) return "-";
            char b[32];
            snprintf(b, sizeof b, "%.2f", pct);
            return b;
        }
        case C_Saved: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (!report_compression_saved(n, sv, pct)) return "-";
            return std::to_string(sv);
        }
        case C_Acl:       return owners.acl(id);
        case C_Hardlinks: return owners.hardlinks(id);
        case C_FileVersion: return owners.fileversion(id);
        case C_Filedesc:  return owners.filedesc(id);
        case C_ItemType:  return owners.itemtype(id);
        case C_CameraModel: return owners.cameramodel(id);
        case C_Newest:    return n.newest ? iso8601(n.newest) : std::string();
        default:      break;
    }
    return {};
}

// Counts the rows a selection would emit. Only used by formats with a cap, and
// it allocates nothing.
size_t count_selected(const Tree& t, const ReportOptions& o) {
    size_t n = 0;
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        if (row_selected(t, i, o)) ++n;
    }
    return n;
}

} // namespace

// ===========================================================================
// Detail column side data: content hashes, link targets,
// permissions, hardlink counts, version resources and Property System values.
// ===========================================================================
// True for the leaf names an Explorer version column applies to.
bool versioned_name(const std::string& name) {
    if (name.size() < 4) return false;
    std::string tail = name.substr(name.size() - 4);
    for (char& c : tail) c = (char)tolower((unsigned char)c);
    return tail == ".exe" || tail == ".dll";
}

// Owner + group + DACL as one SDDL string (e.g. "O:...G:...D:..."). Files and
// directories alike; "-" when the security API refuses the read (FAT, denied).
std::string acl_sddl_of_path(const std::string& utf8_path) {
    if (utf8_path.empty()) return "-";
    const std::wstring w = scanned_file(utf8_path);
    if (w.empty()) return "-";
    const SECURITY_INFORMATION want =
        OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    PSID owner = nullptr, group = nullptr;
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const DWORD rc = GetNamedSecurityInfoW(w.c_str(), SE_FILE_OBJECT, want, &owner, &group,
                                           &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS || sd == nullptr) {
        if (sd) LocalFree(sd);
        return "-";
    }
    LPWSTR sddl = nullptr;
    std::string out = "-";
    if (ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION, want, &sddl,
                                                             nullptr) &&
        sddl) {
        const std::string s = wide_to_utf8(sddl);
        if (!s.empty()) out = s;
    }
    if (sddl) LocalFree(sddl);
    LocalFree(sd);
    return out;
}

struct FileVersionInfo {
    std::string version = "-";
    std::string desc = "-";
};

// VS_FIXEDFILEINFO file version + StringFileInfo FileDescription of an
// .exe/.dll; both stay "-" for anything else or when version.dll finds no
// resource.
FileVersionInfo file_version_of_path(const std::string& utf8_path) {
    FileVersionInfo out;
    const std::wstring w = scanned_file(utf8_path);
    if (w.empty()) return out;
    DWORD dummy = 0;
    const DWORD sz = GetFileVersionInfoSizeW(w.c_str(), &dummy);
    if (sz == 0) return out;
    std::vector<unsigned char> buf(sz);
    if (!GetFileVersionInfoW(w.c_str(), 0, sz, buf.data())) return out;
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT flen = 0;
    if (VerQueryValueW(buf.data(), L"\\", (LPVOID*)&fi, &flen) && fi &&
        flen >= sizeof(VS_FIXEDFILEINFO) && fi->dwSignature == 0xFEEF04BDu) {
        char vb[64];
        snprintf(vb, sizeof vb, "%u.%u.%u.%u", (unsigned)HIWORD(fi->dwFileVersionMS),
                 (unsigned)LOWORD(fi->dwFileVersionMS), (unsigned)HIWORD(fi->dwFileVersionLS),
                 (unsigned)LOWORD(fi->dwFileVersionLS));
        out.version = vb;
    }
    auto query_desc = [&](const wchar_t* sub) -> std::string {
        wchar_t* s = nullptr;
        UINT slen = 0;
        if (VerQueryValueW(buf.data(), sub, (LPVOID*)&s, &slen) && s && slen > 0) {
            const std::string d = wide_to_utf8(std::wstring(s));
            if (!d.empty()) return d;
        }
        return {};
    };
    std::string desc;
    struct LangCp { WORD lang; WORD cp; };
    LangCp* trans = nullptr;
    UINT tlen = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation", (LPVOID*)&trans, &tlen) &&
        trans && tlen >= sizeof(LangCp)) {
        wchar_t sub[64];
        swprintf(sub, 64, L"\\StringFileInfo\\%04X%04X\\FileDescription",
                 (unsigned)trans[0].lang, (unsigned)trans[0].cp);
        desc = query_desc(sub);
    }
    if (desc.empty()) desc = query_desc(L"\\StringFileInfo\\040904B0\\FileDescription");
    if (desc.empty()) desc = query_desc(L"\\StringFileInfo\\040904E4\\FileDescription");
    if (!desc.empty()) out.desc = desc;
    return out;
}

struct ShellProps {
    std::string itemtype = "-";
    std::string cameramodel = "-";
};

// Bounded Windows Property System read: System.ItemTypeText and
// System.Photo.CameraModel through IPropertyStore. Any failure (no shell
// handler, COM refused, property absent) leaves the cell "-".
ShellProps shell_props_of_path(const std::string& utf8_path) {
    ShellProps out;
    const std::wstring w = scanned_file(utf8_path);
    if (w.empty()) return out;
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = (ci == S_OK || ci == S_FALSE);
    IPropertyStore* ps = nullptr;
    if (SUCCEEDED(SHGetPropertyStoreFromParsingName(w.c_str(), nullptr, GPS_DEFAULT,
                                                    IID_IPropertyStore, (void**)&ps)) &&
        ps) {
        auto read = [&](const PROPERTYKEY& key) -> std::string {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            std::string v;
            if (SUCCEEDED(ps->GetValue(key, &pv))) {
                PWSTR s = nullptr;
                if (SUCCEEDED(PropVariantToStringAlloc(pv, &s)) && s) {
                    v = wide_to_utf8(s);
                    CoTaskMemFree(s);
                }
            }
            PropVariantClear(&pv);
            return v.empty() ? std::string("-") : v;
        };
        out.itemtype = read(PKEY_ItemTypeText);
        out.cameramodel = read(PKEY_Photo_CameraModel);
        ps->Release();
    }
    if (uninit) CoUninitialize();
    return out;
}

struct ReportSideData::Impl {
    const Tree& t;
    struct HashEntry {
        bool done = false;
        bool ok = false;
        std::string md5, sha256;
    };
    struct VersionEntry {
        bool done = false;
        FileVersionInfo info;
    };
    struct PropEntry {
        bool done = false;
        ShellProps props;
    };
    std::unordered_map<uint32_t, HashEntry> hashes;
    std::unordered_map<uint32_t, std::string> links;
    std::unordered_map<uint32_t, std::string> acls;
    std::unordered_map<uint32_t, std::string> hardlink_counts;
    std::unordered_map<uint32_t, VersionEntry> versions;
    std::unordered_map<uint32_t, PropEntry> props;
    uint64_t budget_bytes = 512ull << 20;   // VOLUNDEX_COLUMN_HASH_MB (0 = unlimited)
    uint64_t used_bytes = 0;
    size_t file_cap = 100000;               // VOLUNDEX_COLUMN_HASH_CAP
    size_t files = 0;
    bool exhausted = false;
    size_t link_lookups = 0;
    size_t acl_lookups = 0;
    size_t hardlink_lookups = 0;
    size_t version_lookups = 0;
    size_t prop_lookups = 0;
    static constexpr size_t kLinkCap = 4096;
    static constexpr size_t kAclCap = 4096;
    static constexpr size_t kHardlinkCap = 100000;
    static constexpr size_t kVersionCap = 4096;
    static constexpr size_t kPropCap = 4096;

    explicit Impl(const Tree& tr) : t(tr) {
        if (const char* v = std::getenv("VOLUNDEX_COLUMN_HASH_MB")) {
            if (*v) {
                const unsigned long long n = strtoull(v, nullptr, 10);
                budget_bytes = n > (UINT64_MAX >> 20) ? UINT64_MAX : n << 20;
            }
        }
        if (const char* v = std::getenv("VOLUNDEX_COLUMN_HASH_CAP")) {
            if (*v) file_cap = (size_t)strtoull(v, nullptr, 10);
        }
    }

    static std::string hex(const unsigned char* d, size_t n) {
        static const char* k = "0123456789abcdef";
        std::string s;
        s.reserve(n * 2);
        for (size_t i = 0; i < n; ++i) {
            s.push_back(k[d[i] >> 4]);
            s.push_back(k[d[i] & 0x0F]);
        }
        return s;
    }

    // One stream updates both digests, so selecting md5 and sha256 together
    // reads each file once. Budget is charged in bytes actually read; a file
    // that would cross the byte cap is not opened at all (clean stop).
    HashEntry& hash_of(uint32_t id) {
        auto it = hashes.find(id);
        if (it != hashes.end()) return it->second;
        HashEntry e;
        e.done = true;
        e.md5 = e.sha256 = "-";
        if (id >= t.nodes.size()) return hashes.emplace(id, std::move(e)).first->second;
        const Node& n = t.nodes[id];
        if (n.is_dir() || (n.flags & NF_REPARSE) || node_is_cloud_placeholder(n))
            return hashes.emplace(id, std::move(e)).first->second;
        if (exhausted) return hashes.emplace(id, std::move(e)).first->second;
        if (file_cap != 0 && files >= file_cap) {
            exhausted = true;
            return hashes.emplace(id, std::move(e)).first->second;
        }
        const uint64_t remaining = budget_bytes == 0
                                       ? UINT64_MAX
                                       : (used_bytes >= budget_bytes ? 0 : budget_bytes - used_bytes);
        if (budget_bytes != 0 && n.size > remaining) {
            exhausted = true;
            return hashes.emplace(id, std::move(e)).first->second;
        }
        HANDLE h = CreateFileW(scanned_file(t.path_of(id)).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return hashes.emplace(id, std::move(e)).first->second;
        ++files;
        std::vector<char> buf(1 << 20);
        hashx::Sha256 sha;
        hashx::Md5 md5;
        bool ok = true;
        for (;;) {
            DWORD want = (DWORD)buf.size();
            if (budget_bytes != 0) {
                if (used_bytes >= budget_bytes) { exhausted = true; ok = false; break; }
                const uint64_t room = budget_bytes - used_bytes;
                if ((uint64_t)want > room) want = (DWORD)room;
                if (want == 0) { exhausted = true; ok = false; break; }
            }
            DWORD got = 0;
            if (!ReadFile(h, buf.data(), want, &got, nullptr)) { ok = false; break; }
            if (got == 0) break;
            sha.update(buf.data(), got);
            md5.update(buf.data(), got);
            used_bytes += got;
        }
        CloseHandle(h);
        if (!ok) return hashes.emplace(id, std::move(e)).first->second;
        unsigned char ds[32], dm[16];
        sha.finish(ds);
        md5.finish(dm);
        e.sha256 = hex(ds, sizeof ds);
        e.md5 = hex(dm, sizeof dm);
        e.ok = true;
        return hashes.emplace(id, std::move(e)).first->second;
    }

    const std::string& md5(uint32_t id) { return hash_of(id).md5; }
    const std::string& sha256(uint32_t id) { return hash_of(id).sha256; }

    const std::string& link_target(uint32_t id) {
        auto it = links.find(id);
        if (it != links.end()) return it->second;
        std::string val = "-";
        if (id < t.nodes.size() && link_lookups < kLinkCap) {
            const Node& n = t.nodes[id];
            bool need = false;
            bool is_lnk = false;
            if (n.flags & NF_REPARSE) {
                need = true;
            } else if (!n.is_dir()) {
                std::string nm = t.utf8_name(id);
                if (nm.size() >= 4) {
                    std::string tail = nm.substr(nm.size() - 4);
                    for (char& c : tail) c = (char)tolower((unsigned char)c);
                    if (tail == ".lnk") { need = true; is_lnk = true; }
                }
            }
            if (need) {
                ++link_lookups;
                const std::string p = t.path_of(id);
                if (is_lnk) {
                    const std::string tgt = lnk_target_of_path(p);
                    if (!tgt.empty()) val = tgt;
                } else {
                    const std::string tgt = resolve_reparse_target(scanned_file(p));
                    if (!tgt.empty()) val = tgt;
                }
            }
        }
        return links.emplace(id, std::move(val)).first->second;
    }

    const std::string& acl(uint32_t id) {
        auto it = acls.find(id);
        if (it != acls.end()) return it->second;
        std::string val = "-";
        if (id < t.nodes.size() && acl_lookups < kAclCap) {
            ++acl_lookups;
            val = acl_sddl_of_path(t.path_of(id));
        }
        return acls.emplace(id, std::move(val)).first->second;
    }

    const std::string& hardlinks(uint32_t id) {
        auto it = hardlink_counts.find(id);
        if (it != hardlink_counts.end()) return it->second;
        std::string val = "-";
        if (id < t.nodes.size() && hardlink_lookups < kHardlinkCap) {
            const Node& n = t.nodes[id];
            if (!n.is_dir()) {
                ++hardlink_lookups;
                HANDLE h = CreateFileW(scanned_file(t.path_of(id)).c_str(), FILE_READ_ATTRIBUTES,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                                       nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    BY_HANDLE_FILE_INFORMATION bi{};
                    if (GetFileInformationByHandle(h, &bi) && bi.nNumberOfLinks >= 1)
                        val = std::to_string((unsigned long)bi.nNumberOfLinks);
                    CloseHandle(h);
                }
            }
        }
        return hardlink_counts.emplace(id, std::move(val)).first->second;
    }

    // Version resource per node: one file read feeds both fileversion and
    // filedesc. Only .exe/.dll names are opened; everything else is "-".
    VersionEntry& version_of(uint32_t id) {
        auto it = versions.find(id);
        if (it != versions.end()) return it->second;
        VersionEntry e;
        e.done = true;
        if (id < t.nodes.size() && version_lookups < kVersionCap) {
            const Node& n = t.nodes[id];
            if (!n.is_dir() && versioned_name(t.utf8_name(id))) {
                ++version_lookups;
                e.info = file_version_of_path(t.path_of(id));
            }
        }
        return versions.emplace(id, std::move(e)).first->second;
    }
    const std::string& fileversion(uint32_t id) { return version_of(id).info.version; }
    const std::string& filedesc(uint32_t id) { return version_of(id).info.desc; }

    PropEntry& prop_of(uint32_t id) {
        auto it = props.find(id);
        if (it != props.end()) return it->second;
        PropEntry e;
        e.done = true;
        if (id < t.nodes.size() && prop_lookups < kPropCap) {
            ++prop_lookups;
            e.props = shell_props_of_path(t.path_of(id));
        }
        return props.emplace(id, std::move(e)).first->second;
    }
    const std::string& itemtype(uint32_t id) { return prop_of(id).props.itemtype; }
    const std::string& cameramodel(uint32_t id) { return prop_of(id).props.cameramodel; }
};

ReportSideData::ReportSideData(const Tree& t) : impl_(new Impl(t)) {}
ReportSideData::~ReportSideData() = default;
const std::string& ReportSideData::md5(uint32_t id) { return impl_->md5(id); }
const std::string& ReportSideData::sha256(uint32_t id) { return impl_->sha256(id); }
const std::string& ReportSideData::link_target(uint32_t id) { return impl_->link_target(id); }
const std::string& ReportSideData::acl(uint32_t id) { return impl_->acl(id); }
const std::string& ReportSideData::hardlinks(uint32_t id) { return impl_->hardlinks(id); }
const std::string& ReportSideData::fileversion(uint32_t id) { return impl_->fileversion(id); }
const std::string& ReportSideData::filedesc(uint32_t id) { return impl_->filedesc(id); }
const std::string& ReportSideData::itemtype(uint32_t id) { return impl_->itemtype(id); }
const std::string& ReportSideData::cameramodel(uint32_t id) { return impl_->cameramodel(id); }
uint64_t ReportSideData::bytes_read() const { return impl_->used_bytes; }
size_t ReportSideData::files_hashed() const { return impl_->files; }
bool ReportSideData::hash_budget_exhausted() const { return impl_->exhausted; }

uint32_t report_path_length(const Tree& t, uint32_t id) {
    const std::wstring w = utf8_to_wide(t.path_of(id));
    return (uint32_t)std::min<size_t>(w.size(), 0xFFFFFFFFu);
}

bool report_compression_saved(const Node& n, uint64_t& saved, double& pct) {
    saved = 0;
    pct = 0.0;
    if (n.size == 0) return false;
    if (n.alloc == 0 && !(n.flags & (NF_SPARSE | NF_COMPRESSED))) return false;
    saved = n.size > n.alloc ? n.size - n.alloc : 0;
    pct = 100.0 * (double)saved / (double)n.size;
    return true;
}

CompressionSummary compression_summary(const Tree& t) {
    CompressionSummary s;
    for (const Node& n : t.nodes) {
        if (n.is_dir()) continue;
        if (!(n.flags & (NF_COMPRESSED | NF_SPARSE))) continue;
        if (n.flags & NF_COMPRESSED) ++s.compressed_files;
        if (n.flags & NF_SPARSE) ++s.sparse_files;
        s.logical += n.size;
        s.alloc += n.alloc;
        if (n.size > n.alloc) s.saved += n.size - n.alloc;
    }
    return s;
}

std::string compression_summary_line(const CompressionSummary& s) {
    if (!s.any()) return {};
    char pct[32];
    snprintf(pct, sizeof pct, "%.1f", s.pct_saved());
    return "  " + std::to_string(s.compressed_files) + " compressed / " +
           std::to_string(s.sparse_files) + " sparse file(s): " +
           human_bytes(s.logical) + " logical, " + human_bytes(s.alloc) +
           " on disk (" + human_bytes(s.saved) + " saved, " + pct + "%)";
}

// ===========================================================================
// Selection parsing (public: the CLI and the HTTP API both call these)
// ===========================================================================
const std::vector<std::string>& report_columns() {
    static const std::vector<std::string> cols = [] {
        std::vector<std::string> v;
        for (const ColInfo& ci : kColInfo) {
            if (ci.token && *ci.token) v.push_back(ci.token);
        }
        return v;
    }();
    return cols;
}

bool report_set_columns(const std::string& csv, ReportOptions& opts, std::string& err) {
    opts.columns.clear();
    if (csv.empty()) return true;                    // "not given": default columns

    size_t i = 0;
    while (i <= csv.size()) {
        size_t j = csv.find(',', i);
        if (j == std::string::npos) j = csv.size();
        std::string tok = csv.substr(i, j - i);
        // Trim: "name, size" is what a hand-written query string looks like.
        const size_t b = tok.find_first_not_of(" \t");
        const size_t e = tok.find_last_not_of(" \t");
        tok = (b == std::string::npos) ? std::string() : tok.substr(b, e - b + 1);
        if (!tok.empty()) {
            if (col_from_token(tok) < 0) {
                err = "unknown column \"" + tok + "\"; allowed columns: " + allowed_column_list();
                opts.columns.clear();
                return false;
            }
            opts.columns.push_back(tok);
        }
        if (j == csv.size()) break;
        i = j + 1;
    }
    if (opts.columns.empty()) {
        err = "columns is empty; allowed columns: " + allowed_column_list();
        return false;
    }
    return true;
}

bool report_options_from_params(const std::string& columns, const std::string& depth,
                                const std::string& min_size, const std::string& elements,
                                bool no_headers, ReportOptions& opts, std::string& err,
                                const std::string& title, const std::string& unit,
                                const std::string& sort) {
    opts = ReportOptions{};
    if (!report_set_columns(columns, opts, err)) return false;

    if (!depth.empty()) {
        const char* s = depth.c_str();
        char* end = nullptr;
        const long v = strtol(s, &end, 10);
        if (end == s || *end != '\0' || v < 0 || v > 4096) {
            err = "depth must be an integer between 0 and 4096 (got \"" + depth + "\")";
            return false;
        }
        opts.depth = (int)v;
    }
    if (!min_size.empty()) {
        bool ok = false;
        const uint64_t n = parse_size(min_size, &ok);
        if (!ok) {
            err = "min_size must be a size such as 4096 or 1M (got \"" + min_size + "\")";
            return false;
        }
        opts.min_size = n;
    }
    if (!elements.empty()) {
        std::string e;
        e.reserve(elements.size());
        for (char c : elements) e.push_back((char)tolower((unsigned char)c));
        if (e == "all") opts.elements = ReportOptions::All;
        else if (e == "folders" || e == "dirs" || e == "directories") opts.elements = ReportOptions::Folders;
        else if (e == "files") opts.elements = ReportOptions::Files;
        else {
            err = "elements must be all, folders or files (got \"" + elements + "\")";
            return false;
        }
    }
    // ---- presentation options ---------------------
    opts.style.title = title;
    if (!unit.empty()) {
        std::string u;
        u.reserve(unit.size());
        for (char c : unit) u.push_back((char)tolower((unsigned char)c));
        if (u == "bytes" || u == "b") opts.style.unit = SizeUnit::Bytes;
        else if (u == "auto") opts.style.unit = SizeUnit::Auto;
        else if (u == "kib" || u == "kb") opts.style.unit = SizeUnit::KiB;
        else if (u == "mib" || u == "mb") opts.style.unit = SizeUnit::MiB;
        else if (u == "gib" || u == "gb") opts.style.unit = SizeUnit::GiB;
        else if (u == "tib" || u == "tb") opts.style.unit = SizeUnit::TiB;
        else {
            err = "size-unit must be bytes, auto, KiB, MiB, GiB or TiB (got \"" +
                  unit + "\")";
            return false;
        }
    }
    if (!sort.empty()) {
        std::string s;
        s.reserve(sort.size());
        for (char c : sort) s.push_back((char)tolower((unsigned char)c));
        // Direction suffix: "size desc", "size:desc", "size-desc", "size_desc",
        // "size,desc" all parse; the bare token means ascending.
        bool desc = false;
        const size_t pos = s.find_last_of(" \t:_-,");
        if (pos != std::string::npos) {
            const std::string dir = s.substr(pos + 1);
            if (dir == "desc") desc = true;
            else if (dir != "asc") {
                err = "sort must be name, size, alloc, files or mtime, optionally "
                      "followed by asc or desc (got \"" + sort + "\")";
                return false;
            }
            s = s.substr(0, pos);
        }
        if (s == "name") opts.style.sort = ReportSort::Name;
        else if (s == "size") opts.style.sort = ReportSort::Size;
        else if (s == "alloc" || s == "allocated") opts.style.sort = ReportSort::Alloc;
        else if (s == "files") opts.style.sort = ReportSort::Files;
        else if (s == "mtime" || s == "modified") opts.style.sort = ReportSort::Mtime;
        else {
            err = "sort must be name, size, alloc, files or mtime, optionally "
                  "followed by asc or desc (got \"" + sort + "\")";
            return false;
        }
        opts.style.descending = desc;
    }
    opts.no_headers = no_headers;
    return true;
}

std::string report_scope_label(const ReportOptions& opts) {
    std::string s;
    if (!opts.columns.empty()) {
        s += "columns=";
        for (size_t i = 0; i < opts.columns.size(); ++i) {
            if (i) s += ',';
            s += opts.columns[i];
        }
    }
    if (opts.depth > 0) {
        if (!s.empty()) s += ' ';
        s += "depth<=" + std::to_string(opts.depth);
    }
    if (opts.min_size) {
        if (!s.empty()) s += ' ';
        s += "min_size=" + human_bytes(opts.min_size);
    }
    if (opts.elements != ReportOptions::All) {
        if (!s.empty()) s += ' ';
        s += opts.elements == ReportOptions::Folders ? "elements=folders" : "elements=files";
    }
    if (opts.no_headers) {
        if (!s.empty()) s += ' ';
        s += "no_headers";
    }
    return s.empty() ? std::string("all nodes, default columns") : s;
}

// ===========================================================================
// Presentation plumbing shared by the text-carrying writers
// ===========================================================================
// Which writer honours which field of ReportOptions::style / no_headers, and
// why the rest ignore it:
//
//   field       CSV      text     HTML     JSON  XML  PDF  XLSX  XLS  SQLite
//   title       line 1   line 1   <h1>     no    no   no   no    no   no
//   size unit   size/    size/    island   no    no   no   no    no   no
//               alloc    alloc    only(1)
//   sort        rows     rows     island   no    no   no   no    no   no
//   headers     header   header   header   n/a   n/a  n/a  row   row  n/a
//               row      row      row(2)                   only  only
//
//   (1) The HTML data island travels as JSON numbers so the client-side sort
//       stays numeric; forcing a unit would turn the numbers into strings and
//       break every sort on them, so the island keeps raw bytes.
//   (2) The interactive HTML table always shows its header row because the
//       header cells carry the sort controls; no_headers is recorded on the
//       Selection line instead.
//   JSON/XML/SQLite carry no title line and no header row because their
//   consumers parse field names, not prose; their size fields stay raw numbers
//   so a schema or a script cannot break on text. PDF has a fixed three-page
//   layout with its own headings. XLSX/XLS are binary containers: a "title
//   line" would have to become worksheet row 1, shifting every cell reference
//   (the cap note and header logic assume the header is row 1) and changing
//   the documented sheet shape, so they keep numeric cells in raw bytes and
//   their own documented row orders.
// ===========================================================================

std::string report_format_bytes(const uint64_t n, const SizeUnit u) {
    switch (u) {
        case SizeUnit::Bytes: return std::to_string(n);
        case SizeUnit::Auto:  return human_bytes(n);
        default: break;
    }
    static const char* kSuffix[4] = {"KiB", "MiB", "GiB", "TiB"};
    const int k = (int)u - (int)SizeUnit::KiB;   // 0..3
    double d = (double)n;
    for (int i = 0; i <= k; ++i) d /= 1024.0;
    char b[40];
    snprintf(b, sizeof b, "%.1f %s", d, kSuffix[k]);
    return b;
}

const char* report_view_name(const ReportView v) {
    switch (v) {
        case ReportView::Extensions: return "Extensions";
        case ReportView::Owners:     return "Owners";
        case ReportView::Ages:       return "Ages";
        case ReportView::TopFiles:   return "Top files";
        case ReportView::Duplicates: return "Duplicates";
        case ReportView::Depth:      return "Folder depth";
    }
    return "View";
}

// ===========================================================================
// CSV
// ===========================================================================
std::string report_csv(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    (void)m;
    const std::vector<Col> cols = columns_of(opts, kDefaultTable, kDefaultTableN);
    const uint64_t total = t.nodes.empty() ? 0 : t.nodes[t.root].size;

    std::string o;
    // The default path reserves exactly what the 1.0 writer did. A scoped
    // estimate is capped: a depth=1 export of a 20 M-node volume must not
    // reserve a gigabyte for a handful of rows, and std::string grows
    // geometrically when the cap is too small.
    const size_t est = opts.is_default() ? (1 << 22)
                                         : t.nodes.size() * (cols.size() * 6 + 2) + 64;
    o.reserve(std::min<size_t>(est, 1u << 22));
    if (!opts.style.title.empty()) {
        o += opts.style.title;
        o.push_back('\n');
    }
    if (!opts.no_headers) {
        for (size_t k = 0; k < cols.size(); ++k) {
            if (k) o.push_back(',');
            o += info_of(cols[k]).csv;
        }
        o.push_back('\n');
    }
    // Forced unit: only the two byte columns change; pct/mtime/level are not
    // byte counts and stay as they are.
    OwnerCache owners(t);
    const bool fmt_size = opts.style.unit != SizeUnit::Bytes;
    auto emit_row = [&](uint32_t i) {
        const Node& n = t.nodes[i];
        for (size_t k = 0; k < cols.size(); ++k) {
            if (k) o.push_back(',');
            std::string s = cell_text(t, i, cols[k], total, owners, opts.baseline.get());
            if (fmt_size) {
                if (cols[k] == C_Size) s = report_format_bytes(n.size, opts.style.unit);
                else if (cols[k] == C_Alloc) s = report_format_bytes(n.alloc, opts.style.unit);
                else if (cols[k] == C_Optical) s = report_format_bytes(optical_size_of(n), opts.style.unit);
                else if (cols[k] == C_Saved && s != "-")
                    s = report_format_bytes(strtoull(s.c_str(), nullptr, 10), opts.style.unit);
            }
            // Growth cells are generated numbers ("-5", "+12.50", "new"), not
            // file names: writing them raw keeps the sign instead of the CSV
            // formula guard quoting them as text. The "-" sentinel of the
            // hash/link/compression columns is generated too, so quote neither.
            const bool raw_dash =
                s == "-" && (cols[k] == C_Md5 || cols[k] == C_Sha256 ||
                             cols[k] == C_Link || cols[k] == C_Compr ||
                             cols[k] == C_Saved || cols[k] == C_Acl ||
                             cols[k] == C_Hardlinks || cols[k] == C_FileVersion ||
                             cols[k] == C_Filedesc || cols[k] == C_ItemType ||
                             cols[k] == C_CameraModel);
            if (cols[k] == C_Growth || cols[k] == C_PctGrowth || raw_dash) o += s;
            else csv_field(o, s);
        }
        o.push_back('\n');
    };
    if (opts.style.sort == ReportSort::Scan) {
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
            if (!row_selected(t, i, opts)) continue;
            emit_row(i);
        }
    } else {
        for (const uint32_t id : report_row_ids(t, opts)) emit_row(id);
    }
    return o;
}

// ===========================================================================
// JSON
// ===========================================================================
namespace {

// Typed emission, not cell_text(): the 1.0 JSON export has numbers where the
// numbers are (size, alloc, files, dirs, mtime) and those types must not change
// for existing consumers.
void json_cell(Json& j, const Tree& t, uint32_t id, Col c, uint64_t total, OwnerCache& owners,
               const std::unordered_map<std::string, uint64_t>* baseline = nullptr) {
    const Node& n = t.nodes[id];
    switch (c) {
        case C_Name:  j.key("name").v(t.utf8_name(id)); break;
        case C_Type:  j.key("type").v(type_of(n)); break;
        case C_Size:  j.key("size").v((unsigned long long)n.size); break;
        case C_Alloc: j.key("alloc").v((unsigned long long)n.alloc); break;
        case C_Files: j.key("files").v((unsigned long long)n.files); break;
        case C_Dirs:  j.key("dirs").v((unsigned long long)n.dirs); break;
        case C_Pct:   j.key("pct").v(total ? 100.0 * (double)n.size / (double)total : 0.0, 2); break;
        case C_Mtime: j.key("mtime").v((long long)n.mtime); break;
        case C_Ext:   j.key("ext").v(ext_of(t, id)); break;
        case C_Owner: j.key("owner").v(owners.get(id)); break;
        case C_Attrs: j.key("attrs").v(attrs_of(n)); break;
        case C_Path:  j.key("path").v(t.path_of(id)); break;
        case C_Level: j.key("level").v((long long)depth_of(t, id)); break;
        case C_RelLevel: j.key("rellevel").v((long long)rellevel_of(t, id)); break;
        case C_Optical: j.key("optical").v((unsigned long long)optical_size_of(n)); break;
        case C_Errors:  j.key("errors").v((unsigned long long)n.errors); break;
        case C_Growth:
            if (baseline) j.key("growth").v((long long)growth_of(t, id, baseline).delta);
            else j.key("growth").v((long long)0);
            break;
        case C_PctGrowth:
            if (baseline) j.key("pctgrowth").v(pctgrowth_text(t, id, baseline));
            else j.key("pctgrowth").v(std::string());
            break;
        case C_Md5:     j.key("md5").v(owners.md5(id)); break;
        case C_Sha256:  j.key("sha256").v(owners.sha256(id)); break;
        case C_Link:    j.key("link").v(owners.link_target(id)); break;
        case C_Pathlen: j.key("pathlen").v((long long)report_path_length(t, id)); break;
        case C_Created: j.key("created").v((long long)n.ctime); break;
        case C_Compr: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) j.key("compr").v(pct, 2);
            else j.key("compr").v_null();
            break;
        }
        case C_Saved: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) j.key("saved").v((unsigned long long)sv);
            else j.key("saved").v_null();
            break;
        }
        case C_Acl:      j.key("acl").v(owners.acl(id)); break;
        case C_Hardlinks: {
            const std::string& h = owners.hardlinks(id);
            if (h == "-") j.key("hardlinks").v_null();
            else j.key("hardlinks").v((long long)strtoll(h.c_str(), nullptr, 10));
            break;
        }
        case C_FileVersion: j.key("fileversion").v(owners.fileversion(id)); break;
        case C_Filedesc:  j.key("filedesc").v(owners.filedesc(id)); break;
        case C_ItemType:  j.key("itemtype").v(owners.itemtype(id)); break;
        case C_CameraModel: j.key("cameramodel").v(owners.cameramodel(id)); break;
        case C_Newest:  j.key("newest").v((long long)n.newest); break;
        default: break;
    }
}

} // namespace

std::string report_json(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    const std::vector<Col> cols = columns_of(opts, kDefaultTable, kDefaultTableN);
    const uint64_t total = t.nodes.empty() ? 0 : t.nodes[t.root].size;

    Json j;
    j.out.reserve(1 << 22);
    j.obj();
    j.key("product").v("Volundex");
    j.key("version").v(VOLUNDEX_VERSION);
    j.key("root").v(m.root);
    j.key("engine").v(m.engine);
    j.key("host").v(m.host);
    j.key("scanned").v(iso8601(m.scanned_unix));
    j.key("elapsed_s").v(m.elapsed_s, 3);
    // Refusals and degradations travel with the data (absent keys = none, so
    // historical output is unchanged): a consumer must be able to tell an
    // honest report from a truncated one without reading the CLI's stderr.
    if (!m.source.empty()) j.key("source").v(m.source);
    if (m.depth_capped) j.key("depth_capped").v(true);
    if (m.refused_entries) j.key("refused_entries").v((unsigned long long)m.refused_entries);
    if (!m.warnings.empty()) {
        j.key("warnings").arr();
        for (const std::string& w : m.warnings) j.v(w);
        j.end_arr();
    }
    j.key("totals").obj();
    j.key("size").v((unsigned long long)t.nodes[t.root].size);
    j.key("alloc").v((unsigned long long)t.nodes[t.root].alloc);
    j.key("files").v((unsigned long long)t.nodes[t.root].files);
    j.key("dirs").v((unsigned long long)t.nodes[t.root].dirs);
    j.key("denied_opens").v((unsigned long long)m.denied_opens);
    j.end_obj();
    j.key("nodes").arr();
    OwnerCache owners(t);
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        if (!row_selected(t, i, opts)) continue;
        j.obj();
        for (Col c : cols) json_cell(j, t, i, c, total, owners, opts.baseline.get());
        j.end_obj();
    }
    j.end_arr();
    j.end_obj();
    return j.out;
}

// ===========================================================================
// HTML - single self-contained interactive report
// ===========================================================================
// Everything travels inside one file: CSS, a JSON data island and the script
// that turns it into a sortable, searchable, subtree-filterable table plus a
// clickable inline-SVG treemap. No CDN, no fonts, no request of any kind - the
// document works offline from file://. Embedded rows are capped at
// kHtmlMaxRows so a 100k-node tree still lands near 3 MB, and the header says
// so when rows were cut. The interactive table always shows its header row
// because the header cells carry the sort controls; a no_headers selection is
// still recorded on the Selection line.
namespace {

constexpr size_t kHtmlMaxRows = 20000;   // embedded data rows (header excluded)
constexpr size_t kHtmlTreemapTiles = 32; // children drawn before the "other" tile

// --- JSON payload escaping -------------------------------------------------
// Escapes one JSON string into `o`, quotes included. '<' becomes \u003c so no
// name or path can ever close the surrounding <script> island (Windows forbids
// < and > in file names, but a root path is arbitrary user input). Non-ASCII
// UTF-8 passes through raw; the document declares charset=utf-8.
void json_str(std::string& o, const std::string& s) {
    o.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\b': o += "\\b"; break;
            case '\f': o += "\\f"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            case '<':  o += "\\u003c"; break;
            default:
                if (c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof b, "\\u%04x", c);
                    o += b;
                } else {
                    o.push_back((char)c);
                }
                break;
        }
    }
    o.push_back('"');
}

// --- Treemap palette and squarified layout ---------------------------------
// The app's eight stains (web/styles.css, light column) for the eight largest
// items and the unstained tone for every other, so a colour means one folder.
// The order is what keeps neighbours apart for colour-blind readers.
struct TmRgb { int r, g, b; };

constexpr TmRgb kTmStain[8] = {{0xBA, 0x1F, 0x5A}, {0x01, 0x79, 0xA3}, {0xEE, 0x5D, 0x2B}, {0x00, 0x90, 0x85},
                               {0xC5, 0x82, 0x0F}, {0x91, 0x1E, 0x8C}, {0x0A, 0x9B, 0x2B}, {0x7F, 0x57, 0xDE}};
constexpr TmRgb kTmRest = {0xA7, 0x9F, 0xB5};
constexpr TmRgb kTmOther = {0xCF, 0xC8, 0xDB};
TmRgb tm_color(size_t rank) { return rank < 8 ? kTmStain[rank] : kTmRest; }

std::string rgb_hex(const TmRgb& c) {
    char out[8];
    snprintf(out, sizeof out, "#%02X%02X%02X", c.r, c.g, c.b);
    return out;
}

// White or plum, whichever contrasts more with the tile (WCAG 2 luminance).
const char* tm_ink(const TmRgb& c) {
    auto lin = [](int v) {
        const double x = v / 255.0;
        return x <= 0.04045 ? x / 12.92 : std::pow((x + 0.055) / 1.055, 2.4);
    };
    const double lum = 0.2126 * lin(c.r) + 0.7152 * lin(c.g) + 0.0722 * lin(c.b);
    const double plum = 0.0090;                      // #1B1426
    return 1.05 / (lum + 0.05) >= (lum + 0.05) / (plum + 0.05) ? "#FFFFFF" : "#1B1426";
}

// Same Bruls algorithm as the web app (web/js/treemap.js): rows grow along the
// shorter side until adding another tile worsens the worst aspect ratio.
struct TmRect {
    double x, y, w, h;
    size_t idx;   // index into the tile list; >= kept tiles means "other"
};

double tm_worst(const double* row, size_t n, double sum, double side) {
    if (sum <= 0 || side <= 0 || n == 0) return 1e30;
    const double len = sum / side;
    double mx = 0, mn = 1e30;
    for (size_t i = 0; i < n; ++i) {
        mx = std::max(mx, row[i]);
        mn = std::min(mn, row[i]);
    }
    if (mn <= 0 || len <= 0) return 1e30;
    return std::max(len * len / mx, mx / (len * len));
}

void tm_squarify(const std::vector<double>& areas, double x, double y, double w, double h,
                 std::vector<TmRect>& out) {
    if (areas.empty() || w <= 1 || h <= 1) return;
    double total = 0;
    for (double a : areas) total += a;
    if (total <= 0) return;
    const double scale = (w * h) / total;
    std::vector<double> ar(areas.size());
    for (size_t i = 0; i < areas.size(); ++i) ar[i] = std::max(0.0001, areas[i] * scale);

    size_t idx = 0;
    std::vector<double> row, cand;
    while (idx < ar.size() && w > 1 && h > 1) {
        const double side = std::min(w, h);
        row.clear();
        row.push_back(ar[idx]);
        double sum = ar[idx];
        double best = tm_worst(row.data(), row.size(), sum, side);
        size_t j = idx + 1;
        while (j < ar.size()) {
            const double sum2 = sum + ar[j];
            cand = row;
            cand.push_back(ar[j]);
            const double w2 = tm_worst(cand.data(), cand.size(), sum2, side);
            if (w2 > best) break;
            row.swap(cand);
            sum = sum2;
            best = w2;
            ++j;
        }
        const double thick = sum / side;
        double offset = 0;
        const bool horiz = w >= h;
        for (size_t k = 0; k < row.size(); ++k) {
            const double len = thick > 0 ? row[k] / thick : 0;
            if (horiz) out.push_back({x, y + offset, thick, len, idx + k});
            else       out.push_back({x + offset, y, len, thick, idx + k});
            offset += len;
        }
        if (horiz) { x += thick; w -= thick; } else { y += thick; h -= thick; }
        idx = j;
    }
}

// The treemap covers the root's children (folders and files) sorted by size;
// everything past kHtmlTreemapTiles folds into one aggregate tile.
struct TmTile {
    std::string name;
    std::string path;
    uint64_t size = 0;
    bool dir = false;
};

// Reserve room for an ellipsis without splitting a UTF-8 code point.
std::string chart_label(const std::string& name, size_t limit) {
    if (name.size() <= limit) return name;
    size_t end = limit ? limit - 1 : 0;
    while (end && (static_cast<unsigned char>(name[end]) & 0xC0u) == 0x80u) --end;
    return name.substr(0, end) + "\u2026";
}

std::string tm_svg(const Tree& t) {
    const Node& root = t.nodes[t.root];
    std::vector<TmTile> tiles;
    size_t child_count = 0;
    for (uint32_t c = root.first_child; c != Node::kNoNode && c < t.nodes.size() &&
                                      tiles.size() < t.nodes.size(); c = t.nodes[c].next_sib) {
        ++child_count;
        if (t.nodes[c].size == 0) continue;
        TmTile ti;
        ti.name = t.utf8_name(c);
        ti.path = t.path_of(c);
        ti.size = t.nodes[c].size;
        ti.dir = t.nodes[c].is_dir();
        tiles.push_back(std::move(ti));
    }
    if (tiles.empty()) return {};
    std::sort(tiles.begin(), tiles.end(),
              [](const TmTile& a, const TmTile& b) { return a.size > b.size; });
    uint64_t rest = 0;
    for (size_t i = kHtmlTreemapTiles; i < tiles.size(); ++i) rest += tiles[i].size;
    if (tiles.size() > kHtmlTreemapTiles) tiles.resize(kHtmlTreemapTiles);
    const size_t rest_count = child_count - tiles.size();

    std::vector<double> areas;
    areas.reserve(tiles.size() + 1);
    for (const TmTile& ti : tiles) areas.push_back((double)ti.size);
    const bool has_other = rest > 0;
    if (has_other) areas.push_back((double)rest);

    constexpr double W = 920.0, H = 340.0;
    std::vector<TmRect> rects;
    tm_squarify(areas, 1, 1, W - 2, H - 2, rects);

    std::string o;
    o.reserve(8192);
    o += "<svg id=\"tm\" viewBox=\"0 0 920 340\" role=\"img\" aria-label=\"Treemap of the largest top-level children\">";
    for (const TmRect& r : rects) {
        if (r.w < 0.5 || r.h < 0.5) continue;
        const bool other = r.idx >= tiles.size();
        const TmRgb color = other ? kTmOther : tm_color(r.idx);
        std::string name;
        o += "<rect x=\"" + std::to_string((int)r.x) + "\" y=\"" + std::to_string((int)r.y) +
             "\" width=\"" + std::to_string((int)r.w) + "\" height=\"" + std::to_string((int)r.h) +
             "\" fill=\"" + rgb_hex(color) + "\" rx=\"4\" class=\"tile\"";
        if (!other) {
            const TmTile& ti = tiles[r.idx];
            o += " data-p=\"" + html_esc(ti.path) + "\"";
            o += "><title>" + html_esc(ti.name) + " - " + human_bytes(ti.size) +
                 (ti.dir ? " (folder)" : " (file)") + "</title>";
            if (r.w >= 46 && r.h >= 22) {
                const size_t max_chars = (size_t)std::max(3.0, (r.w - 16.0) / 11.0);
                const std::string label = chart_label(ti.name, max_chars);
                // After the tile, not inside it: <rect> may not contain text, so
                // browsers never showed the names that were nested in it.
                name = "<text x=\"" + std::to_string((int)r.x + 8) + "\" y=\"" +
                       std::to_string((int)r.y + 18) + "\" fill=\"" + tm_ink(color) + "\">" + html_esc(label) + "</text>";
            }
        } else {
            o += "><title>" + std::to_string(rest_count) + " more children, " +
                 human_bytes(rest) + "</title>";
        }
        o += "</rect>" + name;
    }
    o += "</svg>";
    return o;
}

// Horizontal bar chart of the root's largest children, with grid lines and
// labels ("Bar chart"): same palette and child order
// as the treemap, rendered beside it in the HTML report behind a switch.
std::string bar_svg(const Tree& t) {
    struct Bar { std::string name; uint64_t size = 0; };
    std::vector<Bar> bars;
    for (uint32_t c = t.nodes[t.root].first_child;
         c != Node::kNoNode && c < t.nodes.size(); c = t.nodes[c].next_sib) {
        if (t.nodes[c].size == 0) continue;
        bars.push_back({t.utf8_name(c), t.nodes[c].size});
    }
    if (bars.empty()) return {};
    std::sort(bars.begin(), bars.end(),
              [](const Bar& a, const Bar& b) { return a.size > b.size; });
    constexpr size_t kMaxBars = 16;
    if (bars.size() > kMaxBars) bars.resize(kMaxBars);
    const uint64_t maxv = bars.front().size;
    const uint64_t total = t.nodes[t.root].size;

    const double W = 920.0, L = 230.0, R = 170.0, T = 26.0, row_h = 26.0;
    const int n = (int)bars.size();
    const double H = T + n * row_h + 34.0;
    const double plot_w = W - L - R;
    std::string o;
    o.reserve(2048 + bars.size() * 220);
    o += "<svg id=\"bar\" viewBox=\"0 0 920 " + std::to_string((int)H) +
         "\" role=\"img\" aria-label=\"Bar chart of the largest top-level children\">";
    // Vertical grid lines at 0/25/50/75/100% of the largest child.
    for (int g = 0; g <= 4; ++g) {
        const double x = L + plot_w * g / 4.0;
        const uint64_t v = as_size((double)maxv * g / 4.0);
        o += "<line class=\"grid\" x1=\"" + std::to_string((int)x) + "\" y1=\"" +
             std::to_string((int)T) + "\" x2=\"" + std::to_string((int)x) + "\" y2=\"" +
             std::to_string((int)(T + n * row_h)) +
             "\"/>";
        o += "<text x=\"" + std::to_string((int)x) + "\" y=\"" +
             std::to_string((int)(T + n * row_h + 18)) +
             "\" text-anchor=\"middle\" class=\"t2\">" +
             html_esc(human_bytes(v)) + "</text>";
    }
    for (int i = 0; i < n; ++i) {
        const Bar& b = bars[(size_t)i];
        const double y = T + i * row_h;
        const double w = maxv ? plot_w * ((double)b.size / (double)maxv) : 0.0;
        const std::string fill = rgb_hex(tm_color((size_t)i));
        o += "<rect x=\"" + std::to_string((int)L) + "\" y=\"" + std::to_string((int)(y + 4)) +
             "\" width=\"" + std::to_string((int)std::max(1.0, w)) + "\" height=\"" +
             std::to_string((int)(row_h - 10)) + "\" fill=\"" + fill +
             "\" rx=\"4\"><title>" + html_esc(b.name) + " - " + human_bytes(b.size) +
             "</title></rect>";
        const std::string label = chart_label(b.name, 19);
        o += "<text x=\"" + std::to_string((int)(L - 8)) + "\" y=\"" +
             std::to_string((int)(y + row_h - 10)) +
             "\" text-anchor=\"end\" class=\"t1\">" + html_esc(label) + "</text>";
        const double pct = total ? 100.0 * (double)b.size / (double)total : 0.0;
        char right[96];
        snprintf(right, sizeof right, "%s (%.1f%%)", human_bytes(b.size).c_str(), pct);
        o += "<text x=\"" + std::to_string((int)(L + std::max(1.0, w) + 8)) + "\" y=\"" +
             std::to_string((int)(y + row_h - 10)) +
             "\" class=\"t2\">" + html_esc(right) + "</text>";
    }
    o += "</svg>";
    return o;
}

// ---- raster chart export -------------------------
// The same squarified layout and palette the HTML report's SVG uses, rastered
// into 24-bit pixels and written as BMP (uncompressed) or PNG (stored
// deflate, in-tree CRC32 + adler32, no dependency). JPEG and GIF are NOT
// implemented; callers refuse them by name. Tiles carry no text labels - a
// raster without a font stack would approximate them, and a wrong label is
// worse than none; the SVG/PDF/HTML reports carry the labelled charts.

// The root's children as tiles: size order, zero-size children skipped,
// everything past kHtmlTreemapTiles folded into one aggregate tile.
std::vector<TmTile> tm_child_tiles(const Tree& t, uint64_t& rest, size_t& rest_count) {
    const Node& root = t.nodes[t.root];
    std::vector<TmTile> tiles;
    size_t child_count = 0;
    for (uint32_t c = root.first_child; c != Node::kNoNode && c < t.nodes.size() &&
                                      tiles.size() < t.nodes.size(); c = t.nodes[c].next_sib) {
        ++child_count;
        if (t.nodes[c].size == 0) continue;
        TmTile ti;
        ti.name = t.utf8_name(c);
        ti.path = t.path_of(c);
        ti.size = t.nodes[c].size;
        ti.dir = t.nodes[c].is_dir();
        tiles.push_back(std::move(ti));
    }
    rest = 0;
    rest_count = 0;
    if (tiles.empty()) return tiles;
    std::sort(tiles.begin(), tiles.end(),
              [](const TmTile& a, const TmTile& b) { return a.size > b.size; });
    for (size_t i = kHtmlTreemapTiles; i < tiles.size(); ++i) rest += tiles[i].size;
    if (tiles.size() > kHtmlTreemapTiles) tiles.resize(kHtmlTreemapTiles);
    rest_count = child_count - tiles.size();
    return tiles;
}

// The layout as pixel rectangles: background, one fill per tile, 1px borders
// in the SVG stroke colour. RGB order, top-down.
std::vector<unsigned char> chart_raster(const Tree& t, int w, int h) {
    std::vector<unsigned char> px((size_t)w * (size_t)h * 3);
    auto put = [&](int x, int y, const TmRgb& c) {
        if (x < 0 || y < 0 || x >= w || y >= h) return;
        unsigned char* p = px.data() + ((size_t)y * (size_t)w + (size_t)x) * 3;
        p[0] = (unsigned char)c.r;
        p[1] = (unsigned char)c.g;
        p[2] = (unsigned char)c.b;
    };
    const TmRgb background{0xFF, 0xFF, 0xFF};
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) put(x, y, background);
    uint64_t rest = 0;
    size_t rest_count = 0;
    std::vector<TmTile> tiles = tm_child_tiles(t, rest, rest_count);
    if (!tiles.empty()) {
        std::vector<double> areas;
        areas.reserve(tiles.size() + 1);
        for (const TmTile& ti : tiles) areas.push_back((double)ti.size);
        if (rest > 0) areas.push_back((double)rest);
        std::vector<TmRect> rects;
        tm_squarify(areas, 1, 1, w - 2.0, h - 2.0, rects);
        const TmRgb stroke = background;
        for (const TmRect& r : rects) {
            if (r.w < 1.0 || r.h < 1.0) continue;
            const int x0 = (int)r.x, y0 = (int)r.y;
            const int x1 = std::min(w - 1, (int)(r.x + r.w) - 1);
            const int y1 = std::min(h - 1, (int)(r.y + r.h) - 1);
            const bool other = r.idx >= tiles.size();
            const TmRgb fill =
                other ? kTmOther : tm_color(r.idx);
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) put(x, y, fill);
            for (int x = x0; x <= x1; ++x) {
                put(x, y0, stroke);
                put(x, y1, stroke);
            }
            for (int y = y0; y <= y1; ++y) {
                put(x0, y, stroke);
                put(x1, y, stroke);
            }
        }
    }
    return px;
}

void put_be32(std::string& o, uint32_t v) {
    o.push_back((char)((v >> 24) & 0xFF));
    o.push_back((char)((v >> 16) & 0xFF));
    o.push_back((char)((v >> 8) & 0xFF));
    o.push_back((char)(v & 0xFF));
}

void put_le32(std::string& o, uint32_t v) {
    o.push_back((char)(v & 0xFF));
    o.push_back((char)((v >> 8) & 0xFF));
    o.push_back((char)((v >> 16) & 0xFF));
    o.push_back((char)((v >> 24) & 0xFF));
}

void put_le16(std::string& o, uint32_t v) {
    o.push_back((char)(v & 0xFF));
    o.push_back((char)((v >> 8) & 0xFF));
}

// 24-bit BMP: 14-byte file header, 40-byte BITMAPINFOHEADER, bottom-up rows
// padded to 4 bytes, biCompression = 0.
std::string bmp_encode(const std::vector<unsigned char>& px, int w, int h) {
    const uint32_t row = ((uint32_t)w * 3u + 3u) & ~3u;
    const uint32_t data = row * (uint32_t)h;
    std::string o;
    o.reserve(54 + (size_t)data);
    o += "BM";
    put_le32(o, 54u + data);
    put_le32(o, 0);
    put_le32(o, 54);
    put_le32(o, 40);
    put_le32(o, (uint32_t)w);
    put_le32(o, (uint32_t)h);
    put_le16(o, 1);
    put_le16(o, 24);
    put_le32(o, 0);           // BI_RGB
    put_le32(o, data);
    put_le32(o, 2835);        // 72 dpi, as every raster tool writes
    put_le32(o, 2835);
    put_le32(o, 0);
    put_le32(o, 0);
    for (int y = h - 1; y >= 0; --y) {
        const unsigned char* line = px.data() + (size_t)y * (size_t)w * 3;
        for (int x = 0; x < w; ++x) {
            o.push_back((char)line[(size_t)x * 3 + 2]);   // B
            o.push_back((char)line[(size_t)x * 3 + 1]);   // G
            o.push_back((char)line[(size_t)x * 3 + 0]);   // R
        }
        const uint32_t used = (uint32_t)w * 3u;
        for (uint32_t p = used; p < row; ++p) o.push_back('\0');
    }
    return o;
}

uint32_t adler32(const unsigned char* p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

void png_chunk(std::string& o, const char* type, const std::string& data) {
    put_be32(o, (uint32_t)data.size());
    o.append(type, 4);
    o += data;
    std::string crc_in(type, 4);
    crc_in += data;
    put_be32(o, snapshot_crc32(crc_in.data(), crc_in.size()));
}

// PNG: 8-bit RGB, one filter-0 byte per scanline, IDAT as zlib with stored
// (uncompressed) deflate blocks. Larger files, trivially correct bytes.
std::string png_encode(const std::vector<unsigned char>& px, int w, int h) {
    // Raw scanlines: filter byte 0, then the RGB row.
    std::string raw;
    raw.reserve((size_t)h * ((size_t)w * 3 + 1));
    for (int y = 0; y < h; ++y) {
        raw.push_back('\0');
        raw.append((const char*)(px.data() + (size_t)y * (size_t)w * 3),
                   (size_t)w * 3);
    }
    std::string idat;
    idat.push_back((char)0x78);   // zlib: CMF (deflate, 32K window)
    idat.push_back((char)0x01);   // FLG: check bits, no dict, fastest
    size_t off = 0;
    while (off < raw.size() || off == 0) {
        const size_t n = std::min<size_t>(65535, raw.size() - off);
        idat.push_back((char)((off + n >= raw.size()) ? 1 : 0));   // BFINAL/BTYPE=00
        put_le16(idat, (uint32_t)n);
        put_le16(idat, (uint32_t)(~n & 0xFFFF));
        idat.append(raw, off, n);
        off += n;
        if (off >= raw.size()) break;
    }
    put_be32(idat, adler32((const unsigned char*)raw.data(), raw.size()));

    std::string o;
    o.reserve(57 + idat.size() + 12);
    o += "\x89PNG\r\n\x1a\n";
    std::string ihdr;
    put_be32(ihdr, (uint32_t)w);
    put_be32(ihdr, (uint32_t)h);
    ihdr.push_back((char)8);      // bit depth
    ihdr.push_back((char)2);      // colour type: truecolour RGB
    ihdr.push_back((char)0);      // compression: deflate
    ihdr.push_back((char)0);      // filter: adaptive (per-row byte above)
    ihdr.push_back((char)0);      // interlace: none
    png_chunk(o, "IHDR", ihdr);
    png_chunk(o, "IDAT", idat);
    png_chunk(o, "IEND", std::string());
    return o;
}

// The data island: header titles, per-column numeric flags, the index of the
// path column (-1 disables subtree filtering) and one array per row, the dir
// flag first. Numeric columns travel as JSON numbers so sorting is numeric;
// mtime travels as Unix seconds so sorting is chronological.
void html_data_island(std::string& o, const Tree& t, const ReportOptions& opts,
                      const std::vector<Col>& cols, uint64_t total, size_t selected,
                      const std::vector<uint32_t>& ids) {
    int path_col = -1;
    for (size_t k = 0; k < cols.size(); ++k) {
        if (cols[k] == C_Path) path_col = (int)k;
    }

    o += "<script id=\"volundex-data\" type=\"application/json\">";
    o += "{\"v\":1,\"c\":[";
    for (size_t k = 0; k < cols.size(); ++k) {
        if (k) o.push_back(',');
        json_str(o, info_of(cols[k]).title);
    }
    o += "],\"n\":[";
    for (size_t k = 0; k < cols.size(); ++k) {
        if (k) o.push_back(',');
        o.push_back(info_of(cols[k]).numeric ? '1' : '0');
    }
    o += "],\"p\":";
    o += std::to_string(path_col);
    o += ",\"s\":";
    json_str(o, VOLUNDEX_SEP);
    o += ",\"t\":";
    o += std::to_string(selected);
    o += ",\"r\":[";
    OwnerCache owners(t);
    size_t emitted = 0;
    for (const uint32_t i : ids) {
        if (emitted >= kHtmlMaxRows) break;
        ++emitted;
        if (emitted > 1) o.push_back(',');
        const Node& n = t.nodes[i];
        o.push_back('[');
        o.push_back(n.is_dir() ? '1' : '0');
        for (Col c : cols) {
            o.push_back(',');
            switch (c) {
                case C_Size:  o += std::to_string(n.size); break;
                case C_Alloc: o += std::to_string(n.alloc); break;
                case C_Files: o += std::to_string(n.files); break;
                case C_Dirs:  o += std::to_string(n.dirs); break;
                case C_Level: o += std::to_string((unsigned)depth_of(t, i)); break;
                case C_RelLevel: o += std::to_string((unsigned)rellevel_of(t, i)); break;
                case C_Optical: o += std::to_string(optical_size_of(n)); break;
                case C_Errors:  o += std::to_string((unsigned long long)n.errors); break;
                case C_Pct:   o += pct_text(n.size, total); break;
                case C_Mtime: o += std::to_string((long long)n.mtime); break;
                case C_Growth:
                    if (opts.baseline) o += growth_text(t, i, opts.baseline.get());
                    else json_str(o, std::string());
                    break;
                case C_PctGrowth:
                    json_str(o, pctgrowth_text(t, i, opts.baseline.get()));
                    break;
                case C_Pathlen: o += std::to_string((unsigned)report_path_length(t, i)); break;
                case C_Compr: {
                    uint64_t sv = 0;
                    double pct = 0.0;
                    if (report_compression_saved(n, sv, pct)) {
                        char b[32];
                        snprintf(b, sizeof b, "%.2f", pct);
                        o += b;
                    } else {
                        json_str(o, "-");
                    }
                    break;
                }
                case C_Saved: {
                    uint64_t sv = 0;
                    double pct = 0.0;
                    if (report_compression_saved(n, sv, pct)) o += std::to_string(sv);
                    else json_str(o, "-");
                    break;
                }
                case C_Hardlinks: {
                    const std::string& h = owners.hardlinks(i);
                    if (h != "-") o += h;
                    else json_str(o, "-");
                    break;
                }
                default:      json_str(o, cell_text(t, i, c, total, owners, opts.baseline.get())); break;
            }
        }
        o.push_back(']');
    }
    o += "]}";
    o += "</script>";
}

// Style + script ship as raw literals: no escaping maze, no accidental
// sequencing. The script text must never contain "</script" and the CSS/JS
// must never contain an external URL - report_selftest asserts both.
const char* const kHtmlCss = R"css(:root{color-scheme:light dark;--bg:#ECE9F2;--panel:#fff;--panel3:#ECE8F2;--line:#D8D2E2;--soft:#E9E5F0;--ctl:#82779A;--text:#1B1426;--muted:#4C435D;--dim:#62587A;--saf:#BA1F5A;--astra:#0A6C92;--pith:#0179A3;--stain:#D283A0;--warn:#7A5200}
@media (prefers-color-scheme:dark){:root{--bg:#120F1A;--panel:#1C1826;--panel3:#2E273D;--line:#393049;--soft:#2A2438;--ctl:#83779B;--text:#ECE8F3;--muted:#BDB4CD;--dim:#A79DBA;--saf:#FF7BA0;--astra:#7CCFF1;--pith:#45B7E2;--stain:#C05A82;--warn:#E8B44A}}
*,*::before,*::after{box-sizing:border-box}
body{overflow-wrap:anywhere;font:13px/1.5 Segoe UI Variable Text,Segoe UI,system-ui,sans-serif;font-variant-numeric:tabular-nums;margin:0;padding:32px;background:var(--bg);color:var(--text)}
h1,h2,.kpi b{font-family:Bahnschrift,DIN Alternate,Segoe UI,system-ui,sans-serif;font-weight:600}
h1{font-size:26px;line-height:1.15;margin:0 0 8px}
h2{font-size:17px;margin:28px 0 12px}
.mark{display:block;width:44px;height:44px;margin:0 0 12px 0}
.mark .a{fill:var(--saf)}.mark .p{fill:var(--pith)}
.meta{color:var(--dim);font-size:12px}
.warn{color:var(--warn)}
.kpis{display:flex;gap:0;margin:20px 0 12px;flex-wrap:wrap;background:var(--panel);border:1px solid var(--soft);border-radius:12px;width:fit-content}
.kpi{padding:12px 24px 12px 20px;min-width:96px}
.kpi b{display:block;font-size:24px;line-height:1.15}
.kpi span{color:var(--dim);font-size:12px}
.top5{display:flex;gap:16px;flex-wrap:wrap;margin:16px 0;align-items:flex-start}
.top5 table{width:auto;max-width:100%;min-width:min(300px,100%)}
table{width:100%;border-collapse:separate;border-spacing:0;background:var(--panel);border:1px solid var(--soft);border-radius:12px;overflow:clip}
th,td{text-align:left;padding:8px 12px;border-bottom:1px solid var(--soft);font-size:13px}
th{color:var(--dim);font-weight:600;position:sticky;top:0;background:var(--panel);cursor:pointer;user-select:none;white-space:nowrap}
th.asc::after{content:" \25B2";color:var(--saf)}
th.desc::after{content:" \25BE";color:var(--saf)}
td.n,th.n{text-align:right;white-space:nowrap}
td.empty{text-align:center;color:var(--dim);padding:24px}
tr.dir td{font-weight:600}
tbody tr:hover{background:var(--panel3)}
.share{width:24%}.bar{display:block;height:8px;width:100%;background:var(--panel3);border-radius:4px}.bar rect{fill:var(--stain)}
.chartswitch{display:flex;gap:8px;margin:0 0 12px}
@media screen and (max-width:720px){
  body{padding:12px}
  th,td{font-size:12px;padding:4px;white-space:normal}
  .kpi{padding:8px}
}
.rows{max-width:100%;overflow-x:auto}
@media print{.rows{overflow:visible}}
code{font:inherit;color:var(--text)}
.toolbar{display:flex;gap:12px;align-items:center;margin:16px 0 12px;flex-wrap:wrap}
#q{background:var(--panel);border:1px solid var(--ctl);color:var(--text);border-radius:8px;padding:8px 12px;font:inherit;min-width:min(260px,100%);max-width:100%}
button{background:var(--panel);border:1px solid var(--ctl);color:var(--text);border-radius:8px;padding:8px 12px;font:inherit;cursor:pointer}
button:hover,button[aria-pressed=true]{background:var(--panel3)}
#q:focus-visible,button:focus-visible{outline:2px solid var(--astra);outline-offset:2px}
#crumbs{color:var(--dim);font-size:12px}
.crumb{cursor:pointer;color:var(--astra)}
.crumb:hover{text-decoration:underline}
.sep{color:var(--dim);margin:0 4px}
#count{color:var(--dim);font-size:12px}
#tm,#bar{width:100%;max-width:960px;height:auto;border:1px solid var(--soft);border-radius:12px;background:var(--panel);display:block}
#tm rect{cursor:pointer}
.tile{stroke:var(--panel);stroke-width:2}
#tm rect[data-p]:hover{opacity:.85}
svg text{font-family:Segoe UI Variable Text,Segoe UI,system-ui,sans-serif;font-size:12px}
#tm text{pointer-events:none}
.t1{fill:var(--text)}.t2{fill:var(--dim)}.grid{stroke:var(--soft)}
@media print{
  :root{--bg:#fff;--panel:#fff;--panel3:#eee;--line:#bbb;--soft:#ccc;--text:#111;--muted:#333;--dim:#555;--saf:#BA1F5A;--astra:#0A6C92;--pith:#0179A3;--stain:#BA1F5A}
  @page{size:A4;margin:14mm}
  body{background:#fff;color:#111;padding:0;font-size:12px}
  .toolbar,.chartswitch,.action-hint{display:none !important}
  .top5{display:block}
  .top5 table{width:100%;margin-bottom:12px}
  h1,h2{break-after:avoid}
  #tm,#bar{break-inside:avoid}
  #tbl th,#tbl td{padding:4px}
  .kpi{padding:8px 12px}.kpi b{font-size:16px}
  table{border-radius:0}
  th,td{font-size:11px;padding:4px 8px;background:#fff}
  th{position:static;overflow-wrap:normal;white-space:normal}
  thead{display:table-header-group}
  tr{page-break-inside:avoid}
  .tile,.bar,#bar rect{-webkit-print-color-adjust:exact;print-color-adjust:exact}
}
)css";

const char* const kHtmlJs = R"js((function () {
  'use strict';
  var island = document.getElementById('volundex-data');
  var D = JSON.parse(island.textContent || island.innerText);
  var rows = D.r, N = rows.length, HEADS = D.c, NUM = D.n;
  var PATH = D.p, SEP = D.s || '\\', SELECTED = D.t || N;
  var state = { q: '', k: -1, dir: 1, sub: '' };
  var tbody = document.getElementById('tbody');
  var countEl = document.getElementById('count');
  var crumbsEl = document.getElementById('crumbs');

  function esc(s) {
    return String(s).replace(/[&<>"']/g, function (c) {
      return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', '\'': '&#39;' }[c];
    });
  }
  function bytes(n) {
    var u = ['B', 'KiB', 'MiB', 'GiB', 'TiB', 'PiB'], i = 0, d = Number(n) || 0;
    while (d >= 1024 && i < 5) { d /= 1024; i++; }
    return (i ? d.toFixed(1) : String(Math.round(d))) + ' ' + u[i];
  }
  function when(t) {
    t = Number(t) || 0;
    if (t <= 0) return '';
    var d = new Date(t * 1000), p = function (x) { return (x < 10 ? '0' : '') + x; };
    return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' +
      p(d.getHours()) + ':' + p(d.getMinutes()) + ':' + p(d.getSeconds());
  }
  // Lowercase search corpus per row, built once at load.
  var low = new Array(N);
  for (var i = 0; i < N; i++) {
    var parts = [];
    for (var k = 0; k < HEADS.length; k++) {
      var v = rows[i][k + 1];
      if (typeof v === 'string') parts.push(v);
    }
    low[i] = parts.join('\n').toLowerCase();
  }
  function disp(k, v) {
    var t = HEADS[k];
    if (t === 'Modified') return when(v);
    if (t === 'Size' || t === 'Allocated') return bytes(v);
    return String(v);
  }
  function view() {
    var out = [], q = state.q, sub = state.sub, i, p;
    for (i = 0; i < N; i++) {
      if (sub) {
        p = PATH >= 0 ? rows[i][1 + PATH] : '';
        if (p !== sub && p.lastIndexOf(sub + SEP, 0) !== 0) continue;
      }
      if (q && low[i].indexOf(q) < 0) continue;
      out.push(i);
    }
    if (state.k >= 0) {
      // kColInfo marks mtime non-numeric for XLSX alignment, but the island
      // carries it as Unix seconds, so sorting must be numeric to stay
      // chronological whatever the epoch length.
      var off = 1 + state.k,
          numeric = !!NUM[state.k] || HEADS[state.k] === 'Modified',
          dir = state.dir;
      out.sort(function (a, b) {
        var va = rows[a][off], vb = rows[b][off], c;
        if (numeric) { c = va < vb ? -1 : va > vb ? 1 : 0; }
        else {
          var la = String(va).toLowerCase(), lb = String(vb).toLowerCase();
          c = la < lb ? -1 : la > lb ? 1 : 0;
        }
        return (c * dir) || (a - b);
      });
    }
    return out;
  }
  function render() {
    var v = view(), h = '', j, k, r, d, val, t;
    for (j = 0; j < v.length; j++) {
      r = rows[v[j]];
      h += '<tr data-i="' + v[j] + '"' + (r[0] ? ' class="dir"' : '') + '>';
      for (k = 0; k < HEADS.length; k++) {
        val = r[k + 1];
        t = HEADS[k];
        d = disp(k, val);
        h += '<td' + (NUM[k] ? ' class="n"' : '') + ' title="' +
             esc(t === 'Size' || t === 'Allocated' ? String(val) : d) + '">' + esc(d) + '</td>';
      }
      h += '</tr>';
    }
    tbody.innerHTML = h ||
      '<tr><td class="empty" colspan="' + HEADS.length + '">No rows match the current filter.</td></tr>';
    countEl.textContent = v.length.toLocaleString() + ' of ' + N.toLocaleString() +
      ' embedded rows shown (' + SELECTED.toLocaleString() + ' rows at export)';
  }
  function crumbs() {
    var h = '<span class="crumb" data-p="">All</span>', acc = '', parts, i;
    if (state.sub) {
      parts = state.sub.split(SEP);
      for (i = 0; i < parts.length; i++) {
        acc = acc ? acc + SEP + parts[i] : parts[i];
        h += ' <span class="sep">\u203A</span> <span class="crumb" data-p="' + esc(acc) + '">' +
             esc(parts[i]) + '</span>';
      }
    }
    crumbsEl.innerHTML = h;
  }
  function go(p) {
    if (PATH < 0) return;
    state.sub = p || '';
    crumbs();
    render();
  }
  function bind() {
    var ths = document.querySelectorAll('#tbl th'), i;
    function sortClick(th, k) {
      return function () {
        if (state.k === k) state.dir = -state.dir; else { state.k = k; state.dir = 1; }
        for (var m = 0; m < ths.length; m++) {
          ths[m].className = '';
          ths[m].removeAttribute('aria-sort');
        }
        th.className = state.dir > 0 ? 'asc' : 'desc';
        th.setAttribute('aria-sort', state.dir > 0 ? 'ascending' : 'descending');
        render();
      };
    }
    for (i = 0; i < ths.length; i++) ths[i].addEventListener('click', sortClick(ths[i], i));
    var q = document.getElementById('q'), tmr = null;
    q.addEventListener('input', function () {
      clearTimeout(tmr);
      tmr = setTimeout(function () { state.q = q.value.toLowerCase(); render(); }, 120);
    });
    crumbsEl.addEventListener('click', function (e) {
      var t = e.target.closest ? e.target.closest('.crumb') : null;
      if (t) go(t.getAttribute('data-p'));
    });
    tbody.addEventListener('click', function (e) {
      var tr = e.target.closest ? e.target.closest('tr[data-i]') : null;
      if (!tr) return;
      var r = rows[Number(tr.getAttribute('data-i'))];
      if (r && r[0]) go(r[1 + PATH]);
    });
    var svg = document.getElementById('tm');
    if (svg) svg.addEventListener('click', function (e) {
      var t = e.target.closest ? e.target.closest('rect[data-p]') : null;
      if (t) go(t.getAttribute('data-p'));
    });
    var rs = document.getElementById('reset');
    if (rs) rs.addEventListener('click', function () {
      state.q = ''; state.sub = ''; state.k = -1; state.dir = 1;
      q.value = '';
      crumbs();
      render();
    });
  }
  crumbs();
  render();
  bind();
})();
)js";

} // namespace

// Raster chart export: the squarified treemap of
// the root's children as an image, same layout and palette as the HTML
// report's SVG. BMP is uncompressed 24-bit; PNG uses stored deflate blocks
// with in-tree CRC32/adler32 - no dependency, no fake formats. JPEG and GIF
// are deliberately not implemented; callers refuse them by name.
std::string chart_bmp(const Tree& t, int width, int height, std::string& err) {
    if (width < 16 || height < 16 || width > 8192 || height > 8192) {
        err = "the chart size must be between 16 and 8192 pixels in each direction";
        return {};
    }
    if (t.nodes.empty() || t.root >= t.nodes.size()) {
        err = "the tree is empty";
        return {};
    }
    return bmp_encode(chart_raster(t, width, height), width, height);
}

std::string chart_png(const Tree& t, int width, int height, std::string& err) {
    if (width < 16 || height < 16 || width > 8192 || height > 8192) {
        err = "the chart size must be between 16 and 8192 pixels in each direction";
        return {};
    }
    if (t.nodes.empty() || t.root >= t.nodes.size()) {
        err = "the tree is empty";
        return {};
    }
    return png_encode(chart_raster(t, width, height), width, height);
}

std::string report_html(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    if (t.nodes.empty() || t.root >= t.nodes.size()) return {};
    const Node& root = t.nodes[t.root];
    const std::vector<Col> cols = columns_of(opts, kDefaultTable, kDefaultTableN);
    const uint64_t total = root.size;
    const size_t selected = count_selected(t, opts);
    const bool truncated = selected > kHtmlMaxRows;
    const size_t data_rows = truncated ? kHtmlMaxRows : selected;
    // The island carries the rows in style order (scan order by default), so
    // the initial table view is already sorted when a sort was requested.
    const std::vector<uint32_t> ids = report_row_ids(t, opts);

    std::string o;
    o.reserve((1 << 21) + data_rows * 128 + strlen(kHtmlCss) + strlen(kHtmlJs));
    o += "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">";
    o += "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">";
    o += "<title>Volundex report - " + html_esc(m.root) + "</title><style>";
    o += kHtmlCss;
    o += "</style></head><body>";
    // Geometry from brand/mark-light.svg. The browser test compares all three paths.
    o += R"svg(<svg class="mark" viewBox="0 0 64 64" role="img" aria-label="Volundex">
<path class="a" d="M4 8.5L27.59 52.86A5 5 0 0 0 36.41 52.86L60 8.5H51.62L33.94 41.74A2.2 2.2 0 0 1 30.06 41.74L12.38 8.5Z"/>
<path class="a" d="M16.46 8.5L29.7 33.41A2.6 2.6 0 0 0 34.3 33.41L47.54 8.5H42.22L32.88 26.06A1 1 0 0 1 31.12 26.06L21.78 8.5Z"/>
<path class="p" d="M25.29 8.5L30.94 19.12A1.2 1.2 0 0 0 33.06 19.12L38.71 8.5Z"/>
</svg>)svg";
    o += "<h1>";
    o += opts.style.title.empty() ? "Disk usage report" : html_esc(opts.style.title);
    o += "</h1><div class=\"meta\">" + html_esc(m.root) +
         " &middot; engine " + html_esc(m.engine) + " &middot; " + html_esc(m.host) +
         " &middot; scanned " + iso8601(m.scanned_unix) + " in " +
         std::to_string((int)(m.elapsed_s * 1000)) + " ms &middot; generated by Volundex " VOLUNDEX_VERSION "</div>";
    // The scope line only exists for a scoped export.
    if (!opts.is_default())
        o += "<div class=\"meta\">Selection: " + html_esc(report_scope_label(opts)) + "</div>";
    if (truncated) {
        o += "<div class=\"meta warn\">Table truncated: showing the first " +
             std::to_string(kHtmlMaxRows) + " of " + std::to_string(selected) +
             " selected rows; CSV, JSON or XLSX carry the complete set.</div>";
    }

    o += "<div class=\"kpis\">";
    auto kpi = [&](const char* label, const std::string& value) {
        o += "<div class=\"kpi\"><b>" + value + "</b><span>" + label + "</span></div>";
    };
    kpi("Size", human_bytes(root.size));
    kpi("On disk", human_bytes(root.alloc));
    kpi("Files", std::to_string(root.files));
    kpi("Folders", std::to_string(root.dirs));

    o += "</div>";

    // Top 5 extensions and top 5 largest files, as requested for the summary.
    o += "<div class=\"top5\">";
    {
        auto top_exts = by_extension(t, 5);
        o += "<table><tr><th colspan=\"3\">Top 5 extensions</th></tr>"
             "<tr><th>Extension</th><th class=\"n\">Size</th><th class=\"n\">Files</th></tr>";
        for (const auto& e : top_exts) {
            o += "<tr><td>" + html_esc(e.first) + "</td><td class=\"n\">" +
                 human_bytes(e.second.first) + "</td><td class=\"n\">" +
                 std::to_string(e.second.second) + "</td></tr>";
        }
        o += "</table>";
        auto top_files = largest_files(t, 5);
        o += "<table><tr><th colspan=\"2\">Top 5 largest files</th></tr>"
             "<tr><th>Path</th><th class=\"n\">Size</th></tr>";
        for (const auto& f : top_files) {
            o += "<tr><td><code>" + html_esc(f.path) + "</code></td><td class=\"n\">" +
                 human_bytes(f.size) + "</td></tr>";
        }
        o += "</table>";
    }
    o += "</div>";

    // Treemap + switchable bar chart: inline SVG over the root's children, app
    // colours; click a treemap tile to filter the table to that subtree. The
    // bar view has grid lines and value labels.
    const std::string svg = tm_svg(t);
    const std::string bars = bar_svg(t);
    if (!svg.empty() || !bars.empty()) {
        o += "<h2>Charts</h2>";
        if (!svg.empty() && !bars.empty()) {
            o += "<div class=\"chartswitch\" role=\"group\" aria-label=\"Chart type\">"
                 "<button type=\"button\" data-chart=\"tm\" aria-pressed=\"true\">Treemap</button>"
                 "<button type=\"button\" data-chart=\"bar\" aria-pressed=\"false\">Bar chart</button>"
                 "</div>";
        }
        if (!svg.empty()) {
            o += "<div id=\"chart-tm\">";
            o += svg;
            o += "<div class=\"meta\">Squarified, sized by allocated bytes, coloured by size rank. "
                 "<span class=\"action-hint\">Select a tile to filter the table to that folder.</span></div></div>";
        }
        if (!bars.empty()) {
            o += svg.empty() ? "<div id=\"chart-bar\">" : "<div id=\"chart-bar\" hidden>";
            o += bars;
            o += "<div class=\"meta\">Horizontal bars sized by logical bytes, grid lines at "
                 "quarter steps of the largest child, value and share labels.</div></div>";
        }
    }

    // Top-level breakdown
    o += "<h2>Top level</h2><table><tr><th>Name</th><th class=\"n\">Size</th><th>Share</th><th class=\"n\">Files</th></tr>";
    std::vector<uint32_t> kids;
    for (uint32_t c = root.first_child; c != Node::kNoNode && c < t.nodes.size();
         c = t.nodes[c].next_sib) {
        kids.push_back(c);
    }
    std::sort(kids.begin(), kids.end(),
              [&](uint32_t a, uint32_t b) { return t.nodes[a].size > t.nodes[b].size; });
    size_t shown = 0;
    for (uint32_t c : kids) {
        if (shown++ >= 40) break;
        const Node& n = t.nodes[c];
        double pct = root.size ? (100.0 * (double)n.size / (double)root.size) : 0.0;
        o += "<tr><td>" + html_esc(t.utf8_name(c)) + "</td><td class=\"n\">" + human_bytes(n.size) +
             "</td><td class=\"share\"><svg class=\"bar\" role=\"img\" aria-label=\"" +
             std::to_string((int)(pct + 0.5)) + "%\"><rect width=\"" +
             std::to_string(pct) + "%\" height=\"8\"/></svg></td><td class=\"n\">" +
             std::to_string(n.files) + "</td></tr>";
    }
    o += "</table>";

    // Largest files
    auto big = largest_files(t, 100);
    o += "<h2>Largest files</h2><table><tr><th>Path</th><th class=\"n\">Size</th><th>Modified</th></tr>";
    for (auto& f : big)
        o += "<tr><td><code>" + html_esc(f.path) + "</code></td><td class=\"n\">" +
             human_bytes(f.size) + "</td><td>" + iso8601(f.mtime) + "</td></tr>";
    o += "</table>";

    // Extensions
    auto exts = by_extension(t, 25);
    o += "<h2>By extension</h2><table><tr><th>Extension</th><th class=\"n\">Size</th><th class=\"n\">Files</th></tr>";
    for (auto& e : exts)
        o += "<tr><td>" + html_esc(e.first) + "</td><td class=\"n\">" + human_bytes(e.second.first) +
             "</td><td class=\"n\">" + std::to_string(e.second.second) + "</td></tr>";
    o += "</table>";

    // Interactive table: the embedded rows honour the same selection as the
    // CSV/JSON writers (columns, depth, min_size, elements), capped at
    // kHtmlMaxRows with the cut announced in the header above.
    o += "<h2>Rows</h2>";
    o += "<div class=\"toolbar\">"
         "<input id=\"q\" type=\"search\" placeholder=\"Filter rows (name, path, owner...)\" "
         "aria-label=\"Filter rows\"><button id=\"reset\" type=\"button\">Reset</button>"
         "<span id=\"count\"></span></div>";
    o += "<div id=\"crumbs\" aria-label=\"Folder path\"></div>";
    o += "<noscript><div class=\"meta warn\">JavaScript is off: sorting, search and the "
         "treemap filter are disabled; the tables above still work.</div></noscript>";
    o += "<div class=\"rows\" tabindex=\"0\" role=\"region\" aria-label=\"Scan rows\"><table id=\"tbl\"><thead><tr>";
    for (Col c : cols) o += "<th>" + html_esc(info_of(c).title) + "</th>";
    o += "</tr></thead><tbody id=\"tbody\"></tbody></table></div>";

    // Payload first, then the script that consumes it.
    html_data_island(o, t, opts, cols, total, selected, ids);
    o += "<script>";
    o += kHtmlJs;
    o += "(function(){var bs=document.querySelectorAll('[data-chart]');"
         "function show(k){var tm=document.getElementById('chart-tm'),"
         "bar=document.getElementById('chart-bar');"
         "if(tm)tm.hidden=k!=='tm';"
         "if(bar)bar.hidden=k!=='bar';"
         "for(var i=0;i<bs.length;i++)bs[i].setAttribute('aria-pressed',bs[i].getAttribute('data-chart')===k?'true':'false');}"
         "for(var i=0;i<bs.length;i++){(function(b){b.addEventListener('click',function(){show(b.getAttribute('data-chart'));});})(bs[i]);}})();";
    o += "</script>";
    o += "</body></html>";
    return o;
}

namespace {

// ===========================================================================
// Shared text helpers
// ===========================================================================

// XML 1.0 escaping, shared by the .xml and .xlsx writers. Control characters
// below 0x20 cannot be represented in XML at all (not even as entities), so
// they collapse to spaces; quotes are always escaped because these strings are
// used as attribute values.
std::string xml_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '&':  o += "&amp;";  break;
            case '<':  o += "&lt;";   break;
            case '>':  o += "&gt;";   break;
            case '"':  o += "&quot;"; break;
            case '\'': o += "&apos;"; break;
            default:
                if (c < 0x20) o.push_back(' ');
                else o.push_back((char)c);
                break;
        }
    }
    return o;
}

// Append one XML attribute. Values are escaped by the caller only when they
// are user text; this helper keeps the folder/file emitters readable.
void xml_attr(std::string& o, const char* key, const std::string& value) {
    o += ' ';
    o += key;
    o += "=\"";
    o += value;
    o += '"';
}

void xml_attr(std::string& o, const char* key, uint64_t value) {
    xml_attr(o, key, std::to_string(value));
}

// PDF literal strings are 7-bit only with the base-14 fonts used below, so a
// non-ASCII UTF-8 code point is transliterated to one '?'. We deliberately do
// NOT use UTF-16BE-with-BOM hex strings: every string in this document is
// plain ASCII. (, ) and \ are escaped as required by the PDF grammar.
std::string pdf_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            o.push_back('?');
            while (i + 1 < s.size() && ((unsigned char)s[i + 1] & 0xC0u) == 0x80u) ++i;
        } else if (c == '(' || c == ')' || c == '\\') {
            o.push_back('\\');
            o.push_back((char)c);
        } else if (c < 0x20 || c == 0x7F) {
            o.push_back(' ');
        } else {
            o.push_back((char)c);
        }
    }
    return o;
}

// Character-count truncation with an ASCII ellipsis. Safe for PDF because the
// table text is transliterated to ASCII by pdf_esc() anyway.
std::string pdf_fit(const std::string& s, size_t max_chars) {
    if (s.size() <= max_chars) return s;
    if (max_chars < 4) return std::string(max_chars, '.');
    return s.substr(0, max_chars - 3) + "...";
}

std::string pdf_pct(uint64_t part, uint64_t total) {
    char b[32];
    snprintf(b, sizeof b, "%.1f%%", total ? (100.0 * (double)part) / (double)total : 0.0);
    return b;
}

// One A4 page worth of content-stream operators. A4 portrait is 595 x 842 pt.
struct PdfPage {
    std::string out;
    void text(double x, double y, double pt, bool bold, const std::string& s) {
        char head[96];
        snprintf(head, sizeof head, "BT /%s %.1f Tf %.1f %.1f Td (",
                 bold ? "F2" : "F1", pt, x, y);
        out += head;
        out += pdf_esc(s);
        out += ") Tj ET\n";
    }
    void hline(double y) {
        char b[96];
        snprintf(b, sizeof b, "0.65 G 0.6 w 50 %.1f m 545 %.1f l S 0 G\n", y, y);
        out += b;
    }
};

void pdf_footer(PdfPage& p, int page_no) {
    char b[64];
    snprintf(b, sizeof b, "Volundex %s - page %d of 3", VOLUNDEX_VERSION, page_no);
    p.text(50, 30, 8, false, b);
}

std::string pdf_page_overview(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    const Node& root = t.nodes[t.root];
    PdfPage p;
    double y = 800.0;
    p.text(50, y, 20, true, "Volundex disk usage report");
    y -= 22.0;
    p.text(50, y, 10, false, "Root: " + pdf_fit(m.root, 92));
    y -= 14.0;
    p.text(50, y, 10, false, "Engine: " + m.engine + "    Host: " + pdf_fit(m.host, 46));
    y -= 14.0;
    {
        char line[192];
        snprintf(line, sizeof line, "Scanned: %s    Elapsed: %.2f s",
                 iso8601(m.scanned_unix).c_str(), m.elapsed_s);
        p.text(50, y, 10, false, line);
    }
    if (!opts.is_default()) {
        y -= 14.0;
        p.text(50, y, 9.5, false, "Scope: " + pdf_fit(report_scope_label(opts), 92));
    }
    y -= 26.0;
    p.text(50, y, 11, true, "Totals");
    y -= 17.0;
    {
        char line[192];
        snprintf(line, sizeof line, "Size: %s (%llu bytes)      On disk: %s (%llu bytes)",
                 human_bytes(root.size).c_str(), (unsigned long long)root.size,
                 human_bytes(root.alloc).c_str(), (unsigned long long)root.alloc);
        p.text(50, y, 9.5, false, line);
        y -= 14.0;
        snprintf(line, sizeof line, "Files: %llu      Folders: %llu",
                 (unsigned long long)root.files, (unsigned long long)root.dirs);
        p.text(50, y, 9.5, false, line);
    }
    y -= 26.0;
    p.text(50, y, 11, true, "Top folders by size");
    y -= 17.0;
    p.text(50, y, 9, true, "Folder");
    p.text(400, y, 9, true, "Size");
    p.text(485, y, 9, true, "Share");
    y -= 4.0;
    p.hline(y);
    y -= 12.0;

    // First-level children. aggregate() links siblings; fall back to a scan for
    // a hand-built tree that was never aggregated. A scoped export lists the
    // folders inside the selection instead.
    std::vector<uint32_t> kids;
    kids.reserve(64);
    if (!opts.is_default()) {
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
            if (i != t.root && t.nodes[i].is_dir() && row_selected(t, i, opts)) kids.push_back(i);
        }
    } else if (root.first_child != Node::kNoNode) {
        for (uint32_t c = root.first_child; c != Node::kNoNode && c < t.nodes.size() &&
                                           kids.size() < t.nodes.size(); c = t.nodes[c].next_sib) {
            if (t.nodes[c].is_dir()) kids.push_back(c);
        }
    } else {
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
            if (i != t.root && t.nodes[i].parent == t.root && t.nodes[i].is_dir()) kids.push_back(i);
        }
    }
    std::sort(kids.begin(), kids.end(),
              [&t](uint32_t a, uint32_t b) { return t.nodes[a].size > t.nodes[b].size; });
    size_t shown = 0;
    for (uint32_t c : kids) {
        if (shown >= 40) break;
        ++shown;
        const Node& n = t.nodes[c];
        p.text(50, y, 9, false, pdf_fit(t.utf8_name(c), 66));
        p.text(400, y, 9, false, human_bytes(n.size));
        p.text(485, y, 9, false, pdf_pct(n.size, root.size));
        y -= 12.5;
    }
    if (shown == 0) {
        p.text(50, y, 9, false, opts.elements == ReportOptions::Files
                                      ? "(folders excluded: elements=files)"
                                      : "(no first-level folders)");
    }
    pdf_footer(p, 1);
    return p.out;
}

std::string pdf_page_largest(const Tree& t, const ReportOptions& opts) {
    PdfPage p;
    p.text(50, 800, 20, true, "Largest files");
    p.text(50, 780, 10, false, "Top 60 files by logical size");
    p.text(50, 758, 8.5, true, "Path");
    p.text(400, 758, 8.5, true, "Size");
    p.text(452, 758, 8.5, true, "Modified");
    p.hline(754);
    std::vector<FileHit> big = largest_files(t, 60);
    // A scoped export lists the largest files that survive the filters. The
    // candidates are bounded at 60 before filtering, so a min_size filter can
    // only shrink the list - never push it past the page.
    if (!opts.is_default()) {
        std::vector<FileHit> keep;
        for (FileHit& f : big) {
            if (row_selected(t, f.id, opts)) keep.push_back(std::move(f));
        }
        big.swap(keep);
    }
    double y = 742.0;
    for (const FileHit& f : big) {
        p.text(50, y, 8.5, false, pdf_fit(f.path, 72));
        p.text(400, y, 8.5, false, human_bytes(f.size));
        p.text(452, y, 8.5, false, f.mtime > 0 ? iso8601(f.mtime) : std::string("-"));
        y -= 11.4;
    }
    if (big.empty()) p.text(50, y, 9, false, "(no files)");
    pdf_footer(p, 2);
    return p.out;
}

std::string pdf_page_breakdown(const Tree& t) {
    PdfPage p;
    p.text(50, 800, 20, true, "Extensions and file age");
    p.text(50, 766, 11, true, "By extension");
    p.text(50, 748, 9, true, "Extension");
    p.text(300, 748, 9, true, "Size");
    p.text(400, 748, 9, true, "Files");
    p.hline(744);
    double y = 730.0;
    auto exts = by_extension(t, 30);
    for (const auto& e : exts) {
        p.text(50, y, 9, false, pdf_fit(e.first, 50));
        p.text(300, y, 9, false, human_bytes(e.second.first));
        p.text(400, y, 9, false, std::to_string(e.second.second));
        y -= 12.0;
    }
    if (exts.empty()) p.text(50, y, 9, false, "(no files)");
    y = 330.0;
    p.text(50, y, 11, true, "File age");
    y -= 18.0;
    p.text(50, y, 9, true, "Bucket");
    p.text(300, y, 9, true, "Size");
    p.text(400, y, 9, true, "Files");
    y -= 4.0;
    p.hline(y);
    y -= 14.0;
    auto ages = by_age(t);
    for (const auto& a : ages) {
        p.text(50, y, 9, false, a.first);
        p.text(300, y, 9, false, human_bytes(a.second.first));
        p.text(400, y, 9, false, std::to_string(a.second.second));
        y -= 13.0;
    }
    pdf_footer(p, 3);
    return p.out;
}

// ===========================================================================
// Store-only ZIP writer (used by the .xlsx writer)
// ===========================================================================
// Layout: [local header + name + data] * N, then [central header + name] * N,
// then the end-of-central-directory record. Method 0 (store) means no deflate
// and no third-party code; every entry is fully in memory before assembly, so
// sizes and CRC-32 values are known up front and no data descriptor is needed.
struct ZipItem {
    std::string name;
    std::string data;
};

struct Crc32Table {
    uint32_t v[256];
    Crc32Table() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            v[i] = c;
        }
    }
};

uint32_t crc32_of(const std::string& d) {
    static const Crc32Table tbl;  // standard (reflected) polynomial 0xEDB88320
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : d) c = tbl.v[(c ^ b) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void zip_put16(std::string& o, uint16_t v) {
    o.push_back((char)(v & 0xFFu));
    o.push_back((char)((v >> 8) & 0xFFu));
}

void zip_put32(std::string& o, uint32_t v) {
    o.push_back((char)(v & 0xFFu));
    o.push_back((char)((v >> 8) & 0xFFu));
    o.push_back((char)((v >> 16) & 0xFFu));
    o.push_back((char)((v >> 24) & 0xFFu));
}

std::string zip_store(const std::vector<ZipItem>& items) {
    // Fixed DOS timestamp 2026-01-01 00:00:00 keeps the archive byte-identical
    // across runs. DOS dates start at 1980.
    const uint16_t dos_time = 0;
    const uint16_t dos_date = (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1);
    const uint16_t utf8_flag = 0x0800;  // general purpose bit 11 (names are ASCII)

    size_t need = 22;
    for (const ZipItem& it : items) need += 30 + it.name.size() + it.data.size() + 46 + it.name.size();
    std::string out;
    out.reserve(need);

    std::vector<uint32_t> offsets(items.size(), 0);
    std::vector<uint32_t> crcs(items.size(), 0);

    for (size_t i = 0; i < items.size(); ++i) {
        const ZipItem& it = items[i];
        if (it.name.size() > 0xFFFFu || it.data.size() > 0xFFFFFFFFu ||
            out.size() + it.data.size() + 30 > 0xFFFFFFFFu) {
            return {};  // 32-bit offset overflow; unreachable with the row cap
        }
        offsets[i] = (uint32_t)out.size();
        crcs[i] = crc32_of(it.data);
        const uint32_t sz = (uint32_t)it.data.size();

        zip_put32(out, 0x04034b50u);        // local file header signature
        zip_put16(out, 20);                 // version needed to extract
        zip_put16(out, utf8_flag);
        zip_put16(out, 0);                  // compression method: store
        zip_put16(out, dos_time);
        zip_put16(out, dos_date);
        zip_put32(out, crcs[i]);
        zip_put32(out, sz);                 // compressed size
        zip_put32(out, sz);                 // uncompressed size
        zip_put16(out, (uint16_t)it.name.size());
        zip_put16(out, 0);                  // extra field length
        out += it.name;
        out += it.data;
    }

    const uint32_t cd_off = (uint32_t)out.size();
    for (size_t i = 0; i < items.size(); ++i) {
        const ZipItem& it = items[i];
        const uint32_t sz = (uint32_t)it.data.size();
        zip_put32(out, 0x02014b50u);        // central directory header signature
        zip_put16(out, 20);                 // version made by
        zip_put16(out, 20);                 // version needed to extract
        zip_put16(out, utf8_flag);
        zip_put16(out, 0);                  // store
        zip_put16(out, dos_time);
        zip_put16(out, dos_date);
        zip_put32(out, crcs[i]);
        zip_put32(out, sz);
        zip_put32(out, sz);
        zip_put16(out, (uint16_t)it.name.size());
        zip_put16(out, 0);                  // extra field length
        zip_put16(out, 0);                  // file comment length
        zip_put16(out, 0);                  // disk number start
        zip_put16(out, 0);                  // internal attributes
        zip_put32(out, 0);                  // external attributes
        zip_put32(out, offsets[i]);         // local header offset
        out += it.name;
    }
    const uint32_t cd_size = (uint32_t)out.size() - cd_off;

    zip_put32(out, 0x06054b50u);            // end of central directory
    zip_put16(out, 0);                      // this disk
    zip_put16(out, 0);                      // disk with central directory
    zip_put16(out, (uint16_t)items.size());
    zip_put16(out, (uint16_t)items.size());
    zip_put32(out, cd_size);
    zip_put32(out, cd_off);
    zip_put16(out, 0);                      // archive comment length
    return out;
}

// ------------------------------------------------------------------- XLSX XML

// Excel caps a cell at 32767 characters. Cut at 32000 UTF-8 bytes on a code
// point boundary (never split a multi-byte sequence) and mark the cut.
std::string xlsx_text(const std::string& s) {
    if (s.size() <= 32000) return xml_esc(s);
    size_t n = 32000;
    while (n > 0 && ((unsigned char)s[n] & 0xC0u) == 0x80u) --n;
    return xml_esc(s.substr(0, n)) + "...";
}

void xlsx_str_cell(std::string& o, const std::string& ref, const std::string& v) {
    o += "<c r=\"";
    o += ref;
    o += "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">";
    o += xlsx_text(v);
    o += "</t></is></c>";
}

void xlsx_num_cell(std::string& o, const std::string& ref, uint64_t v) {
    o += "<c r=\"";
    o += ref;
    o += "\"><v>";
    o += std::to_string(v);
    o += "</v></c>";
}

void xlsx_i64_cell(std::string& o, const std::string& ref, int64_t v) {
    o += "<c r=\"";
    o += ref;
    o += "\"><v>";
    o += std::to_string(v);
    o += "</v></c>";
}

void xlsx_dbl_cell(std::string& o, const std::string& ref, double v) {
    char b[32];
    snprintf(b, sizeof b, "%.2f", v);
    o += "<c r=\"";
    o += ref;
    o += "\"><v>";
    o += b;
    o += "</v></c>";
}

// 0 -> A, 25 -> Z, 26 -> AA
std::string col_letter(size_t i) {
    std::string s;
    for (;;) {
        s.insert(s.begin(), (char)('A' + (i % 26)));
        if (i < 26) break;
        i = i / 26 - 1;
    }
    return s;
}

void xlsx_cell(std::string& o, const std::string& ref, const Tree& t, uint32_t id, Col c,
               uint64_t total, OwnerCache& owners,
               const std::unordered_map<std::string, uint64_t>* baseline = nullptr) {
    const Node& n = t.nodes[id];
    switch (c) {
        case C_Size:  xlsx_num_cell(o, ref, n.size); return;
        case C_Alloc: xlsx_num_cell(o, ref, n.alloc); return;
        case C_Files: xlsx_num_cell(o, ref, n.files); return;
        case C_Dirs:  xlsx_num_cell(o, ref, n.dirs); return;
        case C_Level: xlsx_num_cell(o, ref, depth_of(t, id)); return;
        case C_RelLevel: xlsx_num_cell(o, ref, rellevel_of(t, id)); return;
        case C_Optical: xlsx_num_cell(o, ref, optical_size_of(n)); return;
        case C_Errors:  xlsx_num_cell(o, ref, n.errors); return;
        case C_Pct:
            xlsx_dbl_cell(o, ref, total ? 100.0 * (double)n.size / (double)total : 0.0);
            return;
        case C_Growth:
            if (baseline) xlsx_i64_cell(o, ref, growth_of(t, id, baseline).delta);
            else xlsx_str_cell(o, ref, std::string());
            return;
        case C_Pathlen: xlsx_num_cell(o, ref, report_path_length(t, id)); return;
        case C_Compr: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) xlsx_dbl_cell(o, ref, pct);
            else xlsx_str_cell(o, ref, "-");
            return;
        }
        case C_Saved: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) xlsx_num_cell(o, ref, sv);
            else xlsx_str_cell(o, ref, "-");
            return;
        }
        case C_Hardlinks: {
            const std::string& h = owners.hardlinks(id);
            if (h == "-") xlsx_str_cell(o, ref, "-");
            else xlsx_num_cell(o, ref, strtoull(h.c_str(), nullptr, 10));
            return;
        }
        default: break;
    }
    xlsx_str_cell(o, ref, cell_text(t, id, c, total, owners, baseline));
}

std::string xlsx_sheet(const Tree& t, const ReportOptions& opts) {
    const size_t kMaxRows = 200000;  // data rows, header excluded
    const std::vector<Col> cols = columns_of(opts, kDefaultTable, kDefaultTableN);
    const uint64_t total = t.nodes.empty() ? 0 : t.nodes[t.root].size;

    // Count first: the cap notice needs the real total, and a filtered export
    // must not stop early just because the arena is larger than the cap.
    const size_t selected = count_selected(t, opts);
    const bool truncated = selected > kMaxRows;
    // When cut, the final usable row carries the notice, so the sheet never
    // holds more than kMaxRows data rows.
    const size_t data_rows = truncated ? kMaxRows - 1 : selected;

    std::string o;
    o.reserve(data_rows * 96 + 2048);
    o += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>";
    o += "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">";
    o += "<cols>";
    if (opts.columns.empty()) {
        // The 1.0 width block, grouped, so a default sheet stays byte-identical.
        o += "<col min=\"1\" max=\"1\" width=\"90\" customWidth=\"1\"/>";
        o += "<col min=\"2\" max=\"2\" width=\"10\" customWidth=\"1\"/>";
        o += "<col min=\"3\" max=\"6\" width=\"13\" customWidth=\"1\"/>";
        o += "<col min=\"7\" max=\"7\" width=\"20\" customWidth=\"1\"/>";
    } else {
        for (size_t k = 0; k < cols.size(); ++k) {
            const std::string idx = std::to_string(k + 1);
            o += "<col min=\"" + idx + "\" max=\"" + idx + "\" width=\"" +
                 std::to_string(info_of(cols[k]).width) + "\" customWidth=\"1\"/>";
        }
    }
    o += "</cols><sheetData>";

    size_t row = 1;   // worksheet row number of the next row to write
    if (!opts.no_headers) {
        o += "<row r=\"1\">";
        for (size_t k = 0; k < cols.size(); ++k)
            xlsx_str_cell(o, col_letter(k) + "1", info_of(cols[k]).title);
        o += "</row>";
        row = 2;
    }

    OwnerCache owners(t);
    size_t emitted = 0;
    for (uint32_t i = 0; i < t.nodes.size() && emitted < data_rows; ++i) {
        if (!row_selected(t, i, opts)) continue;
        const std::string rn = std::to_string(row + emitted);
        o += "<row r=\"";
        o += rn;
        o += "\">";
        for (size_t k = 0; k < cols.size(); ++k)
            xlsx_cell(o, col_letter(k) + rn, t, i, cols[k], total, owners, opts.baseline.get());
        o += "</row>";
        ++emitted;
    }
    if (truncated) {
        const std::string rn = std::to_string(row + emitted);
        o += "<row r=\"";
        o += rn;
        o += "\">";
        // The notice always lands in the first selected column, whatever it is.
        xlsx_str_cell(o, col_letter(0) + rn,
                      "[truncated] " + std::to_string(selected - emitted) + " of " +
                          std::to_string(selected) + " nodes not listed (200000-row cap)");
        if (cols.size() > 1) xlsx_str_cell(o, col_letter(1) + rn, "truncated");
        o += "</row>";
    }
    o += "</sheetData></worksheet>";
    return o;
}

const char* const kXlsxContentTypes =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
    "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
    "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
    "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
    "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>"
    "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>"
    "</Types>";

const char* const kXlsxRootRels =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
    "</Relationships>";

const char* const kXlsxWorkbook =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
    "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
    "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
    "<sheets><sheet name=\"Nodes\" sheetId=\"1\" r:id=\"rId1\"/></sheets>"
    "</workbook>";

const char* const kXlsxWorkbookRels =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
    "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
    "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet1.xml\"/>"
    "</Relationships>";

// -------------------------------------------------------------------- XML tree

constexpr int kXmlMaxDepth = 12;

// Everything the recursive XML emitters need, bundled so the signatures stay
// readable. Refs are bound to named locals in report_xml(), never temporaries.
struct XmlCtx {
    const Tree& t;
    const ReportOptions& opt;
    const std::vector<Col>& file_attrs;
    const std::vector<Col>& folder_attrs;
    const std::vector<char>& any_file;   // elements=files: subtree holds a selected file
    uint64_t total;
    OwnerCache& owners;
};

// One attribute per selected column, using the XML spellings from kColInfo, so
// a default document is unchanged (name size allocated files folders modified)
// and a selection gets exactly what it asked for.
void xml_attr_col(std::string& o, const Tree& t, uint32_t id, Col c, uint64_t total,
                  OwnerCache& owners,
                  const std::unordered_map<std::string, uint64_t>* baseline = nullptr) {
    const Node& n = t.nodes[id];
    switch (c) {
        case C_Name:  xml_attr(o, "name", xml_esc(t.utf8_name(id))); break;
        case C_Type:  xml_attr(o, "type", type_of(n)); break;
        case C_Size:  xml_attr(o, "size", n.size); break;
        case C_Alloc: xml_attr(o, "allocated", n.alloc); break;
        case C_Files: xml_attr(o, "files", n.files); break;
        case C_Dirs:  xml_attr(o, "folders", n.dirs); break;
        case C_Pct:   xml_attr(o, "pct", pct_text(n.size, total)); break;
        case C_Mtime: xml_attr(o, "modified", n.mtime > 0 ? iso8601(n.mtime) : std::string("-")); break;
        case C_Ext:   xml_attr(o, "ext", xml_esc(ext_of(t, id))); break;
        case C_Owner: xml_attr(o, "owner", xml_esc(owners.get(id))); break;
        case C_Attrs: xml_attr(o, "attrs", attrs_of(n)); break;
        case C_Path:  xml_attr(o, "path", xml_esc(t.path_of(id))); break;
        case C_Level: xml_attr(o, "level", depth_of(t, id)); break;
        case C_RelLevel: xml_attr(o, "rellevel", rellevel_of(t, id)); break;
        case C_Optical: xml_attr(o, "optical", optical_size_of(n)); break;
        case C_Errors:  xml_attr(o, "errors", n.errors); break;
        case C_Growth:  xml_attr(o, "growth", growth_text(t, id, baseline)); break;
        case C_PctGrowth: xml_attr(o, "pctgrowth", xml_esc(pctgrowth_text(t, id, baseline))); break;
        case C_Md5:     xml_attr(o, "md5", xml_esc(owners.md5(id))); break;
        case C_Sha256:  xml_attr(o, "sha256", xml_esc(owners.sha256(id))); break;
        case C_Link:    xml_attr(o, "link", xml_esc(owners.link_target(id))); break;
        case C_Pathlen: xml_attr(o, "pathlen", report_path_length(t, id)); break;
        case C_Created: xml_attr(o, "created", n.ctime > 0 ? iso8601(n.ctime) : std::string("-")); break;
        case C_Compr: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct)) {
                char b[32];
                snprintf(b, sizeof b, "%.2f", pct);
                xml_attr(o, "compr", std::string(b));
            } else {
                xml_attr(o, "compr", std::string("-"));
            }
            break;
        }
        case C_Saved: {
            uint64_t sv = 0;
            double pct = 0.0;
            if (report_compression_saved(n, sv, pct))
                xml_attr(o, "saved", sv);
            else
                xml_attr(o, "saved", std::string("-"));
            break;
        }
        case C_Acl:      xml_attr(o, "acl", xml_esc(owners.acl(id))); break;
        case C_Hardlinks: xml_attr(o, "hardlinks", owners.hardlinks(id)); break;
        case C_FileVersion: xml_attr(o, "fileversion", xml_esc(owners.fileversion(id))); break;
        case C_Filedesc: xml_attr(o, "filedesc", xml_esc(owners.filedesc(id))); break;
        case C_ItemType: xml_attr(o, "itemtype", xml_esc(owners.itemtype(id))); break;
        case C_CameraModel: xml_attr(o, "cameramodel", xml_esc(owners.cameramodel(id))); break;
        case C_Newest:  xml_attr(o, "newest", n.newest ? iso8601(n.newest) : std::string("-")); break;
        default: break;
    }
}

// Attribute list for one element kind: the selection, or the historical default
// for that kind. `name` is structurally required, so it is prepended when a
// selection leaves it out.
std::vector<Col> xml_attrs(const ReportOptions& o, const Col* def, size_t ndef) {
    if (o.columns.empty()) return std::vector<Col>(def, def + ndef);
    std::vector<Col> v = columns_of(o, def, ndef);
    if (!has_col(v, C_Name)) v.insert(v.begin(), C_Name);
    return v;
}

void xml_file(std::string& o, const XmlCtx& x, uint32_t id) {
    const Node& n = x.t.nodes[id];
    o += "<file";
    // Original arena index: lets the reader rebuild the exact row order a
    // .volundex export has, so the two renders are byte-identical.
    xml_attr(o, "id", id);
    for (Col c : x.file_attrs) xml_attr_col(o, x.t, id, c, x.total, x.owners, x.opt.baseline.get());
    // Flags that would otherwise be lost in the default column set: hardlink
    // (NF_HARDLINK) changes the file count on reload, so it must travel.
    if (!has_col(x.file_attrs, C_Attrs)) {
        const std::string a = attrs_of(n);
        if (!a.empty()) xml_attr(o, "attrs", a);
    }
    o += "/>\n";
}

bool xml_folder_wanted(const XmlCtx& x, uint32_t id) {
    // A folder is a container: with elements=files it is emitted only when some
    // descendant file survives the filters.
    if (x.opt.elements != ReportOptions::Files) return true;
    return id < x.any_file.size() && x.any_file[id] != 0;
}

void xml_folder(std::string& o, const XmlCtx& x, uint32_t id, int depth) {
    const Node& n = x.t.nodes[id];
    // size is an aggregate, so every descendant of a folder below min_size is
    // below it too: pruning the subtree here is exact, not an approximation.
    if (x.opt.min_size && n.size < x.opt.min_size) return;

    o += "<folder";
    xml_attr(o, "id", id);
    for (Col c : x.folder_attrs) xml_attr_col(o, x.t, id, c, x.total, x.owners, x.opt.baseline.get());
    if (!has_col(x.folder_attrs, C_Attrs)) {
        const std::string a = attrs_of(n);
        if (a != "D") xml_attr(o, "attrs", a);
    }
    if (n.first_child == Node::kNoNode) {
        o += "/>\n";
        return;
    }
    const int limit = (x.opt.depth > 0 && x.opt.depth < kXmlMaxDepth) ? x.opt.depth : kXmlMaxDepth;
    if (depth >= limit) {
        o += " truncated=\"true\"/>\n";
        return;
    }
    o += ">\n";
    size_t seen = 0;
    for (uint32_t c = n.first_child; c != Node::kNoNode && c < x.t.nodes.size() &&
                                      seen < x.t.nodes.size(); c = x.t.nodes[c].next_sib, ++seen) {
        if (x.t.nodes[c].is_dir()) {
            if (!xml_folder_wanted(x, c)) continue;
            xml_folder(o, x, c, depth + 1);
        } else {
            if (x.opt.elements == ReportOptions::Folders) continue;
            if (x.opt.min_size && x.t.nodes[c].size < x.opt.min_size) continue;
            xml_file(o, x, c);
        }
    }
    o += "</folder>\n";
}

// elements=files needs to know, per folder, whether any descendant file
// survives. One reverse pass does it: children always sit at higher indices
// than their parent (Tree::add_node), so a flag reaches the root exactly once
// every descendant has been visited.
std::vector<char> compute_any_file(const Tree& t, const ReportOptions& o) {
    const uint32_t n = (uint32_t)t.nodes.size();
    std::vector<char> any(n, 0);
    for (uint32_t i = 0; i < n; ++i) {
        const Node& x = t.nodes[i];
        if (x.is_dir()) continue;
        if (o.min_size && x.size < o.min_size) continue;
        if (o.depth > 0 && (int)depth_of(t, i) > o.depth) continue;
        any[i] = 1;
    }
    for (uint32_t i = n; i-- > 1;) {
        if (!any[i]) continue;
        const uint32_t p = t.nodes[i].parent;
        if (p < n && p != i) any[p] = 1;
    }
    return any;
}

// ------------------------------------------------------------- test helpers

bool st_check(bool ok, std::string& rep, const char* name, const std::string& detail) {
    rep += ok ? "PASS " : "FAIL ";
    rep += name;
    rep.push_back(' ');
    rep += detail;
    rep.push_back('\n');
    return ok;
}

uint32_t rd16(const std::string& s, size_t o) {
    return (uint32_t)(unsigned char)s[o] | ((uint32_t)(unsigned char)s[o + 1] << 8);
}

uint32_t rd32(const std::string& s, size_t o) {
    return (uint32_t)(unsigned char)s[o] | ((uint32_t)(unsigned char)s[o + 1] << 8) |
           ((uint32_t)(unsigned char)s[o + 2] << 16) | ((uint32_t)(unsigned char)s[o + 3] << 24);
}

// The SQLite file format is big-endian throughout, unlike the ZIP fields the
// little-endian readers above cover.
uint32_t rd16be(const std::string& s, size_t o) {
    return (uint32_t)(unsigned char)s[o] * 256u + (uint32_t)(unsigned char)s[o + 1];
}

uint32_t rd32be(const std::string& s, size_t o) {
    return ((uint32_t)(unsigned char)s[o] << 24) | ((uint32_t)(unsigned char)s[o + 1] << 16) |
           ((uint32_t)(unsigned char)s[o + 2] << 8) | (uint32_t)(unsigned char)s[o + 3];
}

} // namespace

// ===========================================================================
// PDF
// ===========================================================================
// Object map (all offsets are recorded while the body is emitted, then written
// into the xref table):
//   1 catalog, 2 page tree, 3 Helvetica, 4 Helvetica-Bold,
//   5/6/7 pages, 8/9/10 their uncompressed content streams.
std::string report_pdf(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    if (t.nodes.empty() || t.root >= t.nodes.size()) return {};

    std::vector<std::string> contents;
    contents.push_back(pdf_page_overview(t, m, opts));
    contents.push_back(pdf_page_largest(t, opts));
    contents.push_back(pdf_page_breakdown(t));

    std::string obj[11];
    obj[1] = "<< /Type /Catalog /Pages 2 0 R >>";
    obj[2] = "<< /Type /Pages /Kids [5 0 R 6 0 R 7 0 R] /Count 3 >>";
    obj[3] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica /Encoding /WinAnsiEncoding >>";
    obj[4] = "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold /Encoding /WinAnsiEncoding >>";
    for (int i = 0; i < 3; ++i) {
        const std::string c = std::to_string(8 + i);
        obj[5 + i] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] "
                     "/Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> /Contents " +
                     c + " 0 R >>";
        // /Length is the exact byte count between "stream\n" and "endstream".
        obj[8 + i] = "<< /Length " + std::to_string(contents[(size_t)i].size()) +
                     " >>\nstream\n" + contents[(size_t)i] + "endstream";
    }

    std::string out;
    out.reserve(1 << 16);
    out += "%PDF-1.4\n";
    out += "%\xE2\xE3\xCF\xD3\n";  // binary marker, per the PDF convention

    size_t off[11] = {0};
    for (int i = 1; i <= 10; ++i) {
        off[i] = out.size();
        out += std::to_string(i);
        out += " 0 obj\n";
        out += obj[i];
        out += "\nendobj\n";
    }

    const size_t xref = out.size();
    out += "xref\n0 11\n0000000000 65535 f \n";
    for (int i = 1; i <= 10; ++i) {
        char b[32];
        snprintf(b, sizeof b, "%010llu 00000 n \n", (unsigned long long)off[i]);
        out += b;
    }
    out += "trailer\n<< /Size 11 /Root 1 0 R >>\nstartxref\n";
    out += std::to_string(xref);
    out += "\n%%EOF\n";
    return out;
}

// ===========================================================================
// XLSX
// ===========================================================================
std::string report_xlsx(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    (void)m;
    if (t.nodes.empty()) return {};
    std::vector<ZipItem> items;
    items.reserve(5);
    items.push_back(ZipItem{"[Content_Types].xml", kXlsxContentTypes});
    items.push_back(ZipItem{"_rels/.rels", kXlsxRootRels});
    items.push_back(ZipItem{"xl/workbook.xml", kXlsxWorkbook});
    items.push_back(ZipItem{"xl/_rels/workbook.xml.rels", kXlsxWorkbookRels});
    items.push_back(ZipItem{"xl/worksheets/sheet1.xml", xlsx_sheet(t, opts)});
    return zip_store(items);
}

// ===========================================================================
// XLS (BIFF8)
// ===========================================================================
// One row cap for every sheet: BIFF8 addresses rows 0..65535, so the header
// plus the data must fit in 65,536 rows; the last row carries the
// truncation note when a sheet is cut.
constexpr uint32_t kXlsDataRows = 65534;   // rows 1..65534, 65535 for the note

// Cell factory shared by the flat and sheet builders: text columns through
// the SST, numeric columns as NUMBER cells.
XlsCell xls_cell(const Tree& t, uint32_t id, Col c, uint64_t total, OwnerCache& owners,
                 const std::unordered_map<std::string, uint64_t>* baseline = nullptr) {
    const ColInfo& ci = info_of(c);
    if (ci.numeric) {
        const std::string text = cell_text(t, id, c, total, owners, baseline);
        if (c == C_Pct) {
            // Two decimals, parsed back so the cell is a real number.
            return XlsCell::num(std::strtod(text.c_str(), nullptr));
        }
        // compr/saved are numbers when derivable but "-" when not: keep the
        // dash as a string instead of pretending zero. hardlinks is the same.
        if (c == C_Compr || c == C_Saved || c == C_Hardlinks) {
            if (text.empty() || text == "-") return XlsCell::str(text);
        }
        return XlsCell::num(std::strtod(text.c_str(), nullptr));
    }
    return XlsCell::str(cell_text(t, id, c, total, owners, baseline));
}

// One flat worksheet, mirroring the XLSX writer's shape.
XlsSheet xls_flat_sheet(const Tree& t, const ReportOptions& opts) {
    XlsSheet sh;
    sh.name = "Volundex";
    const std::vector<Col> cols = columns_of(opts, kDefaultTable, kDefaultTableN);
    const uint64_t total = t.nodes[t.root].size;
    OwnerCache owners(t);
    for (Col c : cols) {
        const ColInfo& ci = info_of(c);
        sh.columns.push_back({ci.title, ci.width, ci.numeric});
    }
    for (uint32_t i = 0; i < t.nodes.size() && sh.rows.size() < kXlsDataRows + 1; ++i) {
        if (!row_selected(t, i, opts)) continue;
        XlsRow r;
        for (Col c : cols) r.cells.push_back(xls_cell(t, i, c, total, owners, opts.baseline.get()));
        sh.rows.push_back(std::move(r));
    }
    return sh;
}

// Summary sheet: the scan totals as label/value pairs.
XlsSheet xls_summary_sheet(const Tree& t, const ReportMeta& m) {
    const Node& root = t.nodes[t.root];
    XlsSheet sh;
    sh.name = "Summary";
    sh.columns = {{"Key", 22, false}, {"Value", 34, false}};
    auto row = [](const std::string& k, XlsCell v) {
        XlsRow r;
        r.cells.push_back(XlsCell::str(k));
        r.cells.push_back(std::move(v));
        r.bold = true;
        return r;
    };
    sh.rows.push_back(row("root", XlsCell::str(m.root)));
    sh.rows.push_back(row("engine", XlsCell::str(m.engine)));
    sh.rows.push_back(row("host", XlsCell::str(m.host)));
    sh.rows.push_back(row("scanned", XlsCell::str(iso8601(m.scanned_unix))));
    sh.rows.push_back(row("elapsed_s", XlsCell::num(m.elapsed_s)));
    sh.rows.push_back(row("size", XlsCell::num((double)root.size)));
    sh.rows.push_back(row("allocated", XlsCell::num((double)root.alloc)));
    sh.rows.push_back(row("files", XlsCell::num((double)root.files)));
    sh.rows.push_back(row("folders", XlsCell::num((double)root.dirs)));
    return sh;
}

// Files sheet: every file the selection allows, scan order.
XlsSheet xls_files_sheet(const Tree& t, const ReportOptions& opts) {
    const uint64_t total = t.nodes[t.root].size;
    OwnerCache owners(t);
    const Col cols[] = {C_Name, C_Path, C_Size, C_Alloc, C_Mtime};
    XlsSheet sh;
    sh.name = "Files";
    for (Col c : cols) {
        const ColInfo& ci = info_of(c);
        sh.columns.push_back({ci.title, ci.width, ci.numeric});
    }
    XlsRow header;
    header.bold = true;
    for (Col c : cols) header.cells.push_back(XlsCell::str(info_of(c).title));
    sh.rows.push_back(header);
    ReportOptions f = opts;
    f.elements = ReportOptions::Files;
    for (uint32_t i = 0; i < t.nodes.size() && sh.rows.size() < kXlsDataRows + 1; ++i) {
        if (!row_selected(t, i, f)) continue;
        XlsRow r;
        for (Col c : cols) r.cells.push_back(xls_cell(t, i, c, total, owners, opts.baseline.get()));
        sh.rows.push_back(std::move(r));
    }
    return sh;
}

// Folders sheet. Sorted by size (largest first) unless expandable: the
// outline needs parent-before-child order, so that mode walks depth-first
// and each row carries its depth as the outline level.
void xls_folders_dfs(const Tree& t, uint32_t id, XlsSheet& sh, uint64_t total,
                     OwnerCache& owners) {
    const uint16_t depth = depth_of(t, id);
    if (depth <= kXlsMaxOutline && sh.rows.size() < kXlsDataRows + 1) {
        const Col cols[] = {C_Name, C_Path, C_Size, C_Alloc, C_Files, C_Dirs, C_Pct};
        if (sh.columns.empty()) {
            for (Col c : cols) {
                const ColInfo& ci = info_of(c);
                sh.columns.push_back({ci.title, ci.width, ci.numeric});
            }
        }
        XlsRow r;
        r.outline = (uint8_t)std::min<uint32_t>(depth, kXlsMaxOutline);
        for (Col c : cols) r.cells.push_back(xls_cell(t, id, c, total, owners));
        sh.rows.push_back(std::move(r));
    }
    for (uint32_t c = t.nodes[id].first_child;
         c != Node::kNoNode && c < t.nodes.size() && sh.rows.size() < kXlsDataRows + 1;
         c = t.nodes[c].next_sib) {
        if (t.nodes[c].is_dir()) xls_folders_dfs(t, c, sh, total, owners);
    }
}

XlsSheet xls_folders_sheet(const Tree& t, const ReportOptions& opts, bool expandable) {
    const uint64_t total = t.nodes[t.root].size;
    OwnerCache owners(t);
    const Col cols[] = {C_Name, C_Path, C_Size, C_Alloc, C_Files, C_Dirs, C_Pct};
    XlsSheet sh;
    sh.name = "Folders";
    sh.outline = expandable;
    for (Col c : cols) {
        const ColInfo& ci = info_of(c);
        sh.columns.push_back({ci.title, ci.width, ci.numeric});
    }
    XlsRow header;
    header.bold = true;
    for (Col c : cols) header.cells.push_back(XlsCell::str(info_of(c).title));
    sh.rows.push_back(header);
    if (expandable) {
        xls_folders_dfs(t, t.root, sh, total, owners);
        return sh;
    }
    std::vector<uint32_t> dirs;
    dirs.reserve(t.nodes.size());
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
        if (t.nodes[i].is_dir() && row_selected(t, i, opts)) dirs.push_back(i);
    }
    std::stable_sort(dirs.begin(), dirs.end(), [&](uint32_t a, uint32_t b) {
        return t.nodes[a].size > t.nodes[b].size;
    });
    for (uint32_t id : dirs) {
        if (sh.rows.size() >= kXlsDataRows + 1) break;
        XlsRow r;
        for (Col c : cols) r.cells.push_back(xls_cell(t, id, c, total, owners));
        sh.rows.push_back(std::move(r));
    }
    return sh;
}

std::string report_xls(const Tree& t, const ReportMeta& m, const ReportOptions& opts,
                       const XlsExportOptions& x) {
    (void)x.append;   // accepted; documented as overwrite-with-sheet-select
    if (t.nodes.empty()) return {};

    std::vector<XlsSheet> sheets;
    if (x.sheets.empty()) {
        sheets.push_back(xls_flat_sheet(t, opts));
    } else {
        for (const std::string& tok : x.sheets) {
            std::string lower;
            lower.reserve(tok.size());
            for (char c : tok) lower.push_back((char)tolower((unsigned char)c));
            if (lower == "summary") {
                sheets.push_back(xls_summary_sheet(t, m));
            } else if (lower == "files") {
                sheets.push_back(xls_files_sheet(t, opts));
            } else if (lower == "folders") {
                sheets.push_back(xls_folders_sheet(t, opts, x.expandable));
            }
            // Unknown tokens are skipped: the CLI validates the set.
        }
        if (sheets.empty()) return {};
    }

    // Truncation notes where a sheet hit the BIFF8 row limit.
    for (XlsSheet& sh : sheets) {
        if (sh.rows.size() > kXlsDataRows) {
            XlsRow note;
            note.bold = true;
            note.cells.push_back(XlsCell::str(
                "truncated: showing the first " + std::to_string(kXlsDataRows) + " of " +
                std::to_string(sh.rows.size()) + " rows (BIFF8 limit 65536)"));
            sh.rows.resize(kXlsDataRows + 1);
            sh.rows.push_back(std::move(note));
            // 65534 data + header + note = 65536 rows.
            sh.rows.resize(kXlsMaxRows);
        }
    }

    std::string err;
    std::string out = xls_write(sheets, err);
    (void)err;   // writers return an empty document on error; the CLI reports
    return out;
}

// ===========================================================================
// XML
// ===========================================================================
std::string report_xml(const Tree& t, const ReportMeta& m, const ReportOptions& opts) {
    if (t.nodes.empty() || t.root >= t.nodes.size()) return {};
    const Node& root = t.nodes[t.root];
    const uint64_t total = root.size;
    const std::vector<char> any_file = opts.elements == ReportOptions::Files
                                           ? compute_any_file(t, opts)
                                           : std::vector<char>();
    OwnerCache owners(t);

    std::string o;
    o.reserve(1 << 20);
    o += "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
    o += "<volundex product=\"Volundex\" version=\"" VOLUNDEX_VERSION "\">\n";
    {
        char elapsed[32];
        snprintf(elapsed, sizeof elapsed, "%.3f", m.elapsed_s);
        o += "<meta";
        xml_attr(o, "root", xml_esc(m.root));
        xml_attr(o, "engine", xml_esc(m.engine));
        xml_attr(o, "host", xml_esc(m.host));
        xml_attr(o, "scanned", iso8601(m.scanned_unix));
        xml_attr(o, "elapsed_s", elapsed);
        // Root totals live on <meta> so <root> stays the plain element from
        // the documented shape (<volundex><meta/><root><folder .../></root>).
        xml_attr(o, "size", root.size);
        xml_attr(o, "allocated", root.alloc);
        xml_attr(o, "files", root.files);
        xml_attr(o, "folders", root.dirs);
        // New in the column-model release, and only when a scope was asked for.
        if (!opts.is_default()) xml_attr(o, "scope", xml_esc(report_scope_label(opts)));
        o += "/>\n";
    }
    o += "<root>\n";
    {
        // Files and folders carry different default attribute sets, and a
        // scoped selection uses one set for both. Named locals, so the XmlCtx
        // references never dangle.
        const std::vector<Col> file_attrs =
            xml_attrs(opts, kDefaultXmlFile, sizeof kDefaultXmlFile / sizeof kDefaultXmlFile[0]);
        const std::vector<Col> folder_attrs =
            xml_attrs(opts, kDefaultXmlFolder, sizeof kDefaultXmlFolder / sizeof kDefaultXmlFolder[0]);
        XmlCtx x{t, opts, file_attrs, folder_attrs, any_file, total, owners};
        size_t seen = 0;
        for (uint32_t c = root.first_child; c != Node::kNoNode && c < t.nodes.size() &&
                                          seen < t.nodes.size(); c = t.nodes[c].next_sib, ++seen) {
            if (t.nodes[c].is_dir()) {
                if (!xml_folder_wanted(x, c)) continue;
                xml_folder(o, x, c, 1);
            } else {
                if (opts.elements == ReportOptions::Folders) continue;
                if (opts.min_size && t.nodes[c].size < opts.min_size) continue;
                xml_file(o, x, c);
            }
        }
    }
    o += "</root>\n";
    o += "</volundex>\n";
    return o;
}

// ===========================================================================
// Per-view list exports
// ===========================================================================
// Every view re-uses the aggregation that already exists in this file / the
// analytics layer; the writers below only re-render it. Rows are built with
// raw numbers first, sorted per ReportOptions::style, and only then
// unit-formatted, so a sort never has to parse a formatted string back.
namespace {

// Column lookup by header text, or -1.
int view_col(const ReportTable& tb, const char* h) {
    for (size_t k = 0; k < tb.headers.size(); ++k) {
        if (tb.headers[k] == h) return (int)k;
    }
    return -1;
}

uint64_t raw_number(const std::string& s) {
    return std::strtoull(s.c_str(), nullptr, 10);
}

} // namespace

ReportTable report_view_table(const Tree& t, const ReportView v,
                              const ReportViewOptions& vo, const ReportOptions& o) {
    ReportTable tb;
    auto col = [&tb](const char* h, bool num) {
        tb.headers.push_back(h);
        tb.numeric.push_back(num);
    };
    size_t rows_limit = vo.limit;

    switch (v) {
        case ReportView::Extensions: {
            col("Extension", false);
            col("Size", true);
            col("Files", true);
            for (const auto& e : by_extension(t, rows_limit)) {
                tb.rows.push_back({e.first, std::to_string(e.second.first),
                                   std::to_string(e.second.second)});
            }
            break;
        }
        case ReportView::Owners: {
            // Files aggregated per owner. The owner of a
            // file is the owner of its directory (the same rule the owner
            // column uses), so the directory-keyed cache answers every row.
            col("Owner", false);
            col("Size", true);
            col("Files", true);
            OwnerCache owners(t);
            std::unordered_map<std::string, std::pair<uint64_t, uint64_t>> agg;
            for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                const Node& n = t.nodes[i];
                if (n.is_dir()) continue;
                std::string own = owners.get(i);
                if (own.empty()) own = "(unknown)";
                auto& slot = agg[own];
                slot.first += n.size;
                slot.second += 1;
            }
            std::vector<std::pair<std::string, std::pair<uint64_t, uint64_t>>> v2(
                agg.begin(), agg.end());
            std::sort(v2.begin(), v2.end(),
                      [](const auto& a, const auto& b) {
                          return a.second.first > b.second.first;
                      });
            if (rows_limit && v2.size() > rows_limit) v2.resize(rows_limit);
            for (const auto& e : v2) {
                tb.rows.push_back({e.first, std::to_string(e.second.first),
                                   std::to_string(e.second.second)});
            }
            break;
        }
        case ReportView::Ages: {
            col("Bucket", false);
            col("Size", true);
            col("Files", true);
            auto ages = by_age(t);
            if (rows_limit && ages.size() > rows_limit) ages.resize(rows_limit);
            for (const auto& a : ages) {
                tb.rows.push_back({a.first, std::to_string(a.second.first),
                                   std::to_string(a.second.second)});
            }
            break;
        }
        case ReportView::TopFiles: {
            col("Path", false);
            col("Size", true);
            col("Modified", false);
            for (const FileHit& f : largest_files(t, rows_limit)) {
                tb.rows.push_back({f.path, std::to_string(f.size),
                                   f.mtime > 0 ? iso8601(f.mtime) : std::string()});
            }
            break;
        }
        case ReportView::Duplicates: {
            // Size-keyed groups by default: a standalone list export must not
            // read file content (it could be terabytes, or cloud-tiered).
            // Group is the 1-based group number, carried on every member row,
            // so a flat CSV/HTML export keeps which copies belong together
            // instead of flattening to an undifferentiated file list.
            col("Group", true);
            col("Path", false);
            col("Size", true);
            col("Copies", true);
            col("Wasted", true);
            DupOptions d;
            d.by = vo.dup_by;
            d.min_size = vo.min_size ? vo.min_size : 1;
            d.max_groups = rows_limit ? rows_limit : 50;
            size_t group_no = 0;
            for (const DupGroup& g : find_duplicates(t, d)) {
                ++group_no;
                for (size_t k = 0; k < g.files.size(); ++k) {
                    tb.rows.push_back({std::to_string(group_no), g.files[k].path,
                                       std::to_string(g.files[k].size),
                                       std::to_string(g.members),
                                       k == 0 ? std::to_string(g.wasted) : std::string("0")});
                }
            }
            break;
        }
        case ReportView::Depth: {
            // One row per directory level below the scan root. "Size" is the
            // sum of the whole subtrees of the folders AT that level (each
            // folder counted once, at its own level), so levels overlap by
            // construction - that is what makes it a depth profile rather
            // than a partition.
            col("Level", true);
            col("Folders", true);
            col("Files", true);
            col("Size", true);
            col("Alloc", true);
            struct LevelAgg {
                uint64_t dirs = 0, files = 0, size = 0, alloc = 0;
            };
            std::vector<LevelAgg> per;
            for (uint32_t i = 0; i < t.nodes.size(); ++i) {
                if (!t.nodes[i].is_dir()) continue;
                const unsigned d = depth_of(t, i);
                if (per.size() <= d) per.resize(d + 1);
                LevelAgg& a = per[d];
                a.dirs += 1;
                a.files += t.nodes[i].files;
                a.size += t.nodes[i].size;
                a.alloc += t.nodes[i].alloc;
            }
            for (size_t d = 0; d < per.size(); ++d) {
                tb.rows.push_back({std::to_string(d), std::to_string(per[d].dirs),
                                   std::to_string(per[d].files),
                                   std::to_string(per[d].size),
                                   std::to_string(per[d].alloc)});
            }
            break;
        }
    }

    // style.sort over the view rows: Name sorts the first column, Size/Files
    // the matching column. Alloc/Mtime are not carried by every view, so those
    // keys keep the view's natural order.
    int key = -1;
    switch (o.style.sort) {
        case ReportSort::Name:  key = 0; break;
        case ReportSort::Size:  key = view_col(tb, "Size"); break;
        case ReportSort::Files: key = view_col(tb, "Files"); break;
        default: break;
    }
    if (key >= 0 && tb.rows.size() > 1) {
        std::vector<size_t> idx(tb.rows.size());
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = i;
        const bool desc = o.style.descending;
        std::stable_sort(idx.begin(), idx.end(), [&](size_t a, size_t b) {
            int c;
            if (key == 0) {
                c = ci_cmp(tb.rows[a][0], tb.rows[b][0]);
            } else {
                const uint64_t x = raw_number(tb.rows[a][key]);
                const uint64_t y = raw_number(tb.rows[b][key]);
                c = x < y ? -1 : x > y ? 1 : 0;
            }
            if (desc) c = -c;
            return c < 0;
        });
        std::vector<std::vector<std::string>> ordered;
        ordered.reserve(idx.size());
        for (size_t i : idx) ordered.push_back(std::move(tb.rows[i]));
        tb.rows.swap(ordered);
    }

    // Unit formatting last, after every sort key has been consumed raw.
    if (o.style.unit != SizeUnit::Bytes) {
        const int size_col = view_col(tb, "Size");
        const int wasted_col = view_col(tb, "Wasted");
        for (auto& r : tb.rows) {
            if (size_col >= 0) r[(size_t)size_col] = report_format_bytes(raw_number(r[(size_t)size_col]), o.style.unit);
            if (wasted_col >= 0) r[(size_t)wasted_col] = report_format_bytes(raw_number(r[(size_t)wasted_col]), o.style.unit);
        }
    }
    return tb;
}

ReportTable report_tree_table(const Tree& t, const ReportOptions& o) {
    ReportTable tb;
    const std::vector<Col> cols = columns_of(o, kDefaultTable, kDefaultTableN);
    const uint64_t total = t.nodes.empty() ? 0 : t.nodes[t.root].size;
    OwnerCache owners(t);
    for (const Col c : cols) {
        const ColInfo& ci = info_of(c);
        tb.headers.push_back(ci.title);
        tb.numeric.push_back(ci.numeric);
    }
    const bool fmt_size = o.style.unit != SizeUnit::Bytes;
    auto cell = [&](uint32_t i, Col c) {
        std::string s = cell_text(t, i, c, total, owners, o.baseline.get());
        if (fmt_size) {
            const Node& n = t.nodes[i];
            if (c == C_Size) s = report_format_bytes(n.size, o.style.unit);
            else if (c == C_Alloc) s = report_format_bytes(n.alloc, o.style.unit);
            else if (c == C_Optical) s = report_format_bytes(optical_size_of(n), o.style.unit);
            else if (c == C_Saved && s != "-")
                s = report_format_bytes(strtoull(s.c_str(), nullptr, 10), o.style.unit);
        }
        return s;
    };
    if (o.style.sort == ReportSort::Scan) {
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
            if (!row_selected(t, i, o)) continue;
            std::vector<std::string> r;
            r.reserve(cols.size());
            for (const Col c : cols) r.push_back(cell(i, c));
            tb.rows.push_back(std::move(r));
        }
    } else {
        for (const uint32_t id : report_row_ids(t, o)) {
            std::vector<std::string> r;
            r.reserve(cols.size());
            for (const Col c : cols) r.push_back(cell(id, c));
            tb.rows.push_back(std::move(r));
        }
    }
    return tb;
}

std::string report_table_csv(const ReportTable& tb, const ReportOptions& o) {
    std::string out;
    out.reserve(tb.rows.size() * (tb.headers.size() * 8 + 8) + 128);
    if (!o.style.title.empty()) {
        out += o.style.title;
        out.push_back('\n');
    }
    if (!o.no_headers) {
        for (size_t k = 0; k < tb.headers.size(); ++k) {
            if (k) out.push_back(',');
            csv_field(out, tb.headers[k]);
        }
        out.push_back('\n');
    }
    for (const auto& r : tb.rows) {
        for (size_t k = 0; k < r.size(); ++k) {
            if (k) out.push_back(',');
            csv_field(out, r[k]);
        }
        out.push_back('\n');
    }
    return out;
}

std::string report_view_csv(const Tree& t, const ReportView v, const ReportViewOptions& vo,
                            const ReportOptions& o) {
    return report_table_csv(report_view_table(t, v, vo, o), o);
}

std::string report_table_json(const ReportTable& tb, const char* view,
                              const std::string& root, const ReportOptions& o) {
    (void)o;
    Json j;
    j.obj();
    j.key("view").v(view ? view : "");
    if (!root.empty()) j.key("root").v(root);
    j.key("headers").arr();
    for (const std::string& h : tb.headers) j.v(h);
    j.end_arr();
    j.key("numeric").arr();
    for (const bool n : tb.numeric) j.v(n);
    j.end_arr();
    j.key("rows").arr();
    for (const auto& r : tb.rows) {
        j.arr();
        for (const std::string& c : r) j.v(c);
        j.end_arr();
    }
    j.end_arr();
    j.end_obj();
    return j.out;
}

std::string report_table_html(const ReportTable& tb, const ReportMeta& m,
                              const char* title, const ReportOptions& o) {
    (void)o;
    const std::string t = title && *title ? std::string(title) : std::string("Volundex view");
    // A view whose first column is Group (the Duplicates list) becomes one
    // <tbody data-group="N"> per group, with a rule between them, so the group
    // structure survives into HTML instead of looking like unrelated rows.
    const bool grouped = !tb.headers.empty() && tb.headers[0] == "Group";
    std::string out;
    out.reserve(tb.rows.size() * 96 + 512);
    out += "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">";
    out += "<title>" + html_esc(t) + "</title>";
    if (grouped) out += "<style>tbody+tbody{border-top:2px solid var(--dim)}</style>";
    out += "</head><body>";
    out += "<h1>" + html_esc(t) + "</h1>";
    out += "<div class=\"meta\">" + html_esc(m.root) + " &middot; scanned " +
           iso8601(m.scanned_unix) + " &middot; generated by Volundex " VOLUNDEX_VERSION "</div>";
    out += "<table><thead><tr>";
    for (size_t k = 0; k < tb.headers.size(); ++k) {
        out += std::string("<th>") + html_esc(tb.headers[k]) + "</th>";
    }
    out += "</tr></thead>";
    if (grouped) {
        std::string cur;
        bool open = false;
        for (const auto& r : tb.rows) {
            const std::string g = r.empty() ? std::string() : r[0];
            if (!open || g != cur) {
                if (open) out += "</tbody>";
                out += "<tbody data-group=\"" + html_esc(g) + "\">";
                cur = g;
                open = true;
            }
            out += "<tr>";
            for (size_t k = 0; k < r.size(); ++k) out += "<td>" + html_esc(r[k]) + "</td>";
            out += "</tr>";
        }
        if (open) out += "</tbody>";
    } else {
        out += "<tbody>";
        for (const auto& r : tb.rows) {
            out += "<tr>";
            for (size_t k = 0; k < r.size(); ++k) {
                out += "<td>" + html_esc(r[k]) + "</td>";
            }
            out += "</tr>";
        }
        out += "</tbody>";
    }
    out += "</table></body></html>";
    return out;
}

std::string report_view_html(const Tree& t, const ReportMeta& m, const ReportView v,
                             const ReportViewOptions& vo, const ReportOptions& o) {
    const ReportTable tb = report_view_table(t, v, vo, o);
    const std::string title =
        o.style.title.empty() ? std::string("Volundex - ") + report_view_name(v)
                              : o.style.title;
    return report_table_html(tb, m, title.c_str(), o);
}

// ===========================================================================
// Self-test: 3-level synthetic tree, no filesystem access
// ===========================================================================
bool report_selftest(std::string& report) {
    Tree t;
    t.nodes[t.root].flags = NF_DIR;
    t.nodes[t.root].mtime = 1700000000;
    const uint32_t alpha = t.add_node(t.root, L"alpha", 5, NF_DIR);
    const uint32_t beta = t.add_node(alpha, L"beta", 4, NF_DIR);
    const uint32_t f1 = t.add_node(alpha, L"one.bin", 7, NF_NONE);
    const uint32_t f2 = t.add_node(beta, L"two.txt", 7, NF_NONE);
    const uint32_t f3 = t.add_node(t.root, L"top.log", 7, NF_NONE);
    t.nodes[f1].size = 1u << 20;
    t.nodes[f1].alloc = 1u << 20;
    t.nodes[f1].mtime = 1700000000;
    t.nodes[f2].size = 4096;
    t.nodes[f2].alloc = 4096;
    t.nodes[f2].mtime = 1690000000;
    t.nodes[f3].size = 512;
    t.nodes[f3].alloc = 512;
    t.nodes[f3].mtime = 1600000000;
    t.aggregate();

    ReportMeta m;
    m.root = "C:\\volundex-test";
    m.engine = "walk";
    m.host = "selftest";
    m.scanned_unix = 1700000000;
    m.elapsed_s = 0.042;

    bool all = true;

    // ---- PDF: header, startxref -> xref, every xref entry -> "N 0 obj".
    std::string pdf = report_pdf(t, m);
    bool pdf_head = pdf.rfind("%PDF-1.4", 0) == 0;
    size_t sx = pdf.rfind("startxref");
    size_t xoff = 0;
    bool have_off = false;
    if (sx != std::string::npos) {
        size_t p = sx + 9;
        while (p < pdf.size() && (pdf[p] == '\r' || pdf[p] == '\n' || pdf[p] == ' ')) ++p;
        const size_t start = p;
        while (p < pdf.size() && pdf[p] >= '0' && pdf[p] <= '9') {
            xoff = xoff * 10 + (size_t)(pdf[p] - '0');
            ++p;
        }
        have_off = p > start;
    }
    const bool pdf_xref = have_off && xoff + 4 <= pdf.size() && pdf.compare(xoff, 4, "xref") == 0;

    bool pdf_objs = pdf_xref;
    if (pdf_xref) {
        const size_t nl = pdf.find('\n', xoff);
        int first = 0, count = 0;
        const bool hdr_ok = nl != std::string::npos &&
                            sscanf(pdf.c_str() + nl + 1, "%d %d", &first, &count) == 2 && count > 0;
        if (!hdr_ok) {
            pdf_objs = false;
        } else {
            size_t e = pdf.find('\n', nl + 1);
            if (e == std::string::npos) {
                pdf_objs = false;
            } else {
                ++e;
                for (int i = 0; pdf_objs && i < count; ++i) {
                    const size_t le = pdf.find('\n', e);
                    if (le == std::string::npos || le < e + 18) {
                        pdf_objs = false;
                        break;
                    }
                    size_t off = 0;
                    for (int d = 0; d < 10; ++d) {
                        const char ch = pdf[e + (size_t)d];
                        if (ch < '0' || ch > '9') {
                            pdf_objs = false;
                            break;
                        }
                        off = off * 10 + (size_t)(ch - '0');
                    }
                    if (!pdf_objs) break;
                    if (i > 0) {
                        const std::string tag = std::to_string(first + i) + " 0 obj";
                        if (off + tag.size() > pdf.size() || pdf.compare(off, tag.size(), tag) != 0) {
                            pdf_objs = false;
                            break;
                        }
                    }
                    e = le + 1;
                }
            }
        }
    }
    const bool pdf_eof = pdf.size() >= 6 && pdf.compare(pdf.size() - 6, 6, "%%EOF\n") == 0;
    all = st_check(pdf_head, report, "pdf/header",
                   "bytes=" + std::to_string(pdf.size())) && all;
    all = st_check(pdf_xref && pdf_objs && pdf_eof, report, "pdf/startxref",
                   "xref=" + std::to_string(xoff) + (pdf_objs ? " objects=ok" : " objects=bad")) && all;

    // ---- XLSX: ZIP signatures, EOCD, required parts inside the central dir.
    std::string xlsx = report_xlsx(t, m);
    const bool zip_head = xlsx.size() >= 4 && xlsx.compare(0, 4, "PK\x03\x04") == 0;
    size_t eocd = std::string::npos;
    if (xlsx.size() >= 22) {
        size_t i = xlsx.size() - 22;
        for (;;) {
            if (rd32(xlsx, i) == 0x06054b50u) {
                eocd = i;
                break;
            }
            if (i == 0) break;
            --i;
        }
    }
    bool zip_ok = zip_head && eocd != std::string::npos;
    uint32_t entries = 0;
    if (zip_ok) {
        entries = rd16(xlsx, eocd + 10);
        const uint32_t cd_size = rd32(xlsx, eocd + 12);
        const uint32_t cd_off = rd32(xlsx, eocd + 16);
        zip_ok = entries == 5 && (size_t)cd_off + cd_size <= eocd;
        if (zip_ok) {
            const std::string cd = xlsx.substr(cd_off, cd_size);
            zip_ok = cd.find("[Content_Types].xml") != std::string::npos &&
                     cd.find("xl/workbook.xml") != std::string::npos &&
                     cd.find("xl/worksheets/sheet1.xml") != std::string::npos;
        }
    }
    all = st_check(zip_ok, report, "xlsx/zip",
                   "bytes=" + std::to_string(xlsx.size()) + " entries=" + std::to_string(entries)) && all;

    // ---- XML: well-formed shape (a real parser is out of scope here).
    const std::string xml = report_xml(t, m);
    const bool xml_ok = xml.rfind("<?xml", 0) == 0 &&
                        xml.find("<meta ") != std::string::npos &&
                        xml.find("<root>") != std::string::npos &&
                        xml.find("</root>") != std::string::npos &&
                        xml.find("<file ") != std::string::npos &&
                        xml.find("</volundex>") != std::string::npos;
    all = st_check(xml_ok, report, "xml/shape", "bytes=" + std::to_string(xml.size())) && all;

    // ---- HTML: one self-contained file, no external URLs, interactive
    // scaffolding present, and the embedded-row cap announced.
    const std::string html = report_html(t, m);
    const bool html_no_http = html.find("http://") == std::string::npos &&
                              html.find("https://") == std::string::npos;
    const bool html_parts = html.find("<svg") != std::string::npos &&
                            html.find("application/json") != std::string::npos &&
                            html.find("@media print") != std::string::npos &&
                            html.find("volundex-data") != std::string::npos;
    int html_open = 0, html_close = 0;
    for (size_t p = html.find("<script"); p != std::string::npos;
         p = html.find("<script", p + 1)) ++html_open;
    for (size_t p = html.find("</script>"); p != std::string::npos;
         p = html.find("</script>", p + 1)) ++html_close;
    all = st_check(html_no_http, report, "html/no-external-urls",
                   "bytes=" + std::to_string(html.size())) && all;
    all = st_check(html_parts, report, "html/parts", "svg+json-island+print-css") && all;
    all = st_check(html.find("M4 8.5L27.59") != std::string::npos &&
                   html.find("M25.29 8.5L30.94") != std::string::npos,
                   report, "html/volundex-mark", "rings and core") && all;
    all = st_check(html.find("overflow-wrap:anywhere") != std::string::npos &&
                   html.find(".chartswitch,.action-hint{display:none") != std::string::npos,
                   report, "html/print-wrap", "long paths and paper controls") && all;
    all = st_check(html.find(" style=\"") == std::string::npos &&
                   html.find("id=\"chart-bar\" hidden") != std::string::npos,
                   report, "html/no-style-attributes", "chart and shares") && all;
    all = st_check(chart_label("abc\xc3\xa9xyz", 5) == "abc\u2026" &&
                   chart_label("short", 5) == "short",
                   report, "html/chart-utf8", "whole characters") && all;
    {
        Tree big = t;   // a file of the largest size there is
        big.nodes[f3].size = UINT64_MAX;
        big.aggregate();
        const std::string h = report_html(big, m);
        all = st_check(h.find("<svg id=\"bar\"") != std::string::npos && as_size(1e300) == UINT64_MAX &&
                       as_size(-1.0) == 0 && as_size(1.5) == 1 && big.nodes[big.root].size == UINT64_MAX,
                       report, "html/largest-size", "a scan with a file of 16 EiB") && all;
    }
    const bool html_bar = html.find("<svg id=\"bar\"") != std::string::npos &&
                          html.find("class=\"grid\"") != std::string::npos &&
                          html.find("data-chart=\"bar\"") != std::string::npos &&
                          html.find("Bar chart") != std::string::npos;
    all = st_check(html_bar, report, "html/bar-chart",
                   "switchable bar SVG with grid lines and labels") && all;
    all = st_check(html_open >= 1 && html_open == html_close, report, "html/script-tags",
                   std::to_string(html_open) + "/" + std::to_string(html_close)) && all;

    // ---- HTML island vs hostile zip-entry names. The archive
    // engine keeps the "/" -> "\" rewrite (Windows semantics), which splits an
    // entry like "</script>/<img src=x onerror=alert(1)>" into a directory "<"
    // and a file "script>..."; but a name that carries "</script>" with no
    // slash survives verbatim, and the JSON data island sits inside a <script>
    // element. Either way the sequence must arrive escaped - a raw close tag
    // would end the island and inject script. Counted: every "<script" must
    // have its own "</script>" (the tree must add none), and "<img" must not
    // appear raw anywhere (static table, island, SVG title).
    {
        Tree h;
        h.nodes[h.root].flags = NF_DIR;
        const std::wstring lt = L"<";                       // the fabricated dir
        const std::wstring img = L"script><img src=x onerror=alert(1)>";
        const std::wstring closer = L"x</script>y.txt";     // no slash: verbatim
        const std::wstring tag = L"a<img src=x onerror=alert(1)";
        const uint32_t dir_lt = h.add_node(h.root, lt.c_str(), lt.size(), NF_DIR);
        h.add_node(dir_lt, img.c_str(), img.size(), NF_NONE);
        h.add_node(h.root, closer.c_str(), closer.size(), NF_NONE);
        h.add_node(h.root, tag.c_str(), tag.size(), NF_NONE);
        h.aggregate();
        ReportMeta hm;
        hm.root = "C:\\x</script>y.zip";   // a root path is arbitrary input too
        hm.engine = "zip";
        hm.host = "selftest";
        hm.scanned_unix = 1700000000;
        const std::string hh = report_html(h, hm);
        int h_open = 0, h_close = 0;
        for (size_t p = hh.find("<script"); p != std::string::npos;
             p = hh.find("<script", p + 1)) ++h_open;
        for (size_t p = hh.find("</script>"); p != std::string::npos;
             p = hh.find("</script>", p + 1)) ++h_close;
        const bool island_safe = h_open >= 1 && h_open == h_close;
        const bool no_raw_img = hh.find("<img") == std::string::npos;
        all = st_check(island_safe && no_raw_img, report, "html/hostile-name-island",
                       std::to_string(h_open) + "/" + std::to_string(h_close) +
                           (no_raw_img ? " <img escaped" : " RAW <img")) && all;

        // --json is a data format, not markup: the name must round-trip
        // verbatim (the close tag is legal inside a JSON string) while the
        // HTML document escapes it everywhere it is rendered.
        const std::string hj = report_json(h, hm);
        all = st_check(hj.find("x</script>y.txt") != std::string::npos &&
                           hj.find("script><img src=x onerror=alert(1)>") != std::string::npos,
                       report, "json/hostile-name", "names round-trip verbatim") && all;
    }

    Tree big;
    big.nodes[big.root].flags = NF_DIR;
    for (int i = 0; i < (int)kHtmlMaxRows + 5; ++i) big.add_node(big.root, L"file", 4, NF_NONE);
    big.aggregate();
    const std::string bhtml = report_html(big, m);
    const bool html_cap = bhtml.find("Table truncated") != std::string::npos &&
                          bhtml.find(std::to_string(kHtmlMaxRows + 5)) != std::string::npos;
    all = st_check(html_cap, report, "html/row-cap",
                   std::to_string(kHtmlMaxRows + 5) + " nodes, truncation noted") && all;

    // ---- SQLite: header magic, page size, page-count sanity, schema text and
    // the schema b-tree page type. The byte-level checks mirror what the other
    // writers assert structurally; the real open-and-query test runs against a
    // produced file (see the verification script), since this suite never
    // touches the disk.
    const std::string db = report_sqlite(t, m);
    bool sqlite_ok = db.size() >= 116 && db.compare(0, 15, "SQLite format 3") == 0 &&
                     db[15] == '\0';
    size_t sqlite_pages = 0;
    if (sqlite_ok) {
        const uint32_t page_size = rd16be(db, 16);
        const uint32_t pages = rd32be(db, 28);
        const uint32_t text_enc = rd32be(db, 56);
        const uint32_t schema_fmt = rd32be(db, 44);
        sqlite_pages = pages;
        sqlite_ok = page_size == 4096 && text_enc == 1 && schema_fmt == 4 &&
                    (size_t)pages * page_size == db.size() &&
                    (unsigned char)db[100] == 13 &&   // schema root: table leaf
                    db.find("CREATE TABLE nodes(") != std::string::npos &&
                    db.find("CREATE INDEX idx_nodes_size ON nodes(size)") != std::string::npos;
    }
    all = st_check(sqlite_ok, report, "sqlite/header",
                   "bytes=" + std::to_string(db.size()) + " pages=" + std::to_string(sqlite_pages)) &&
          all;
    {
        // Reload-and-compare: the SQLite index reads back into a tree whose
        // CSV render is byte-identical to the tree it was exported from.
        Tree sql_back;
        std::string sql_err;
        const bool read_ok = sqlite_read(db, sql_back, sql_err);
        const std::string csv0 = report_csv(t, m, ReportOptions{});
        const std::string csv1 = read_ok ? report_csv(sql_back, m, ReportOptions{}) : std::string();
        const bool eq = read_ok && !csv0.empty() && csv0 == csv1;
        all = st_check(eq, report, "sqlite/reload-csv-identical",
                       read_ok ? ("rows=" + std::to_string(sql_back.nodes.size()))
                               : ("refused: " + sql_err)) && all;
        // Bad input must be refused, not guessed at.
        std::string bad_err;
        Tree bad;
        const bool refused = !sqlite_read("not a database", bad, bad_err) && !bad_err.empty();
        all = st_check(refused, report, "sqlite/refuse-garbage", bad_err) && all;
    }

    // ---- XLS (BIFF8): the writer's own structural suite (container, FAT,
    // directory, record walk, SST, outline levels, name rules) plus two
    // report-level checks: the flat default and the named-sheets mode must
    // both start with the CFB header magic D0 CF 11 E0 A1 B1 1A E1.
    all = xls_selftest(report) && all;
    const std::string xls_flat = report_xls(t, m);
    const bool xls_flat_magic = xls_flat.size() >= 8 &&
        (unsigned char)xls_flat[0] == 0xD0 && (unsigned char)xls_flat[1] == 0xCF &&
        (unsigned char)xls_flat[2] == 0x11 && (unsigned char)xls_flat[3] == 0xE0 &&
        (unsigned char)xls_flat[4] == 0xA1 && (unsigned char)xls_flat[5] == 0xB1 &&
        (unsigned char)xls_flat[6] == 0x1A && (unsigned char)xls_flat[7] == 0xE1;
    all = st_check(xls_flat_magic, report, "xls/flat-header",
                   "bytes=" + std::to_string(xls_flat.size())) && all;
    {
        XlsExportOptions x;
        x.sheets = {"Summary", "Files", "Folders"};
        x.expandable = true;
        const std::string xls_sheets = report_xls(t, m, x);
        const bool xls_sheets_ok = xls_sheets.size() >= 8 &&
            (unsigned char)xls_sheets[0] == 0xD0 && (unsigned char)xls_sheets[1] == 0xCF &&
            (unsigned char)xls_sheets[2] == 0x11 && (unsigned char)xls_sheets[3] == 0xE0;
        all = st_check(xls_sheets_ok, report, "xls/sheets-header",
                       "bytes=" + std::to_string(xls_sheets.size())) && all;
        // An illegal sheet name in the requested set must be refused by the
        // validator (the CLI turns this into a clean error).
        std::string nerr;
        const bool refused = !xls_valid_sheet_name("Files[2019]", nerr);
        all = st_check(refused, report, "xls/name-refused", nerr) && all;
    }

    // ---- text export + presentation options + per-view exports
    //. A second synthetic tree with hostile
    // names; nothing here touches the filesystem except the two Win32 owner
    // probes the Owners view reuses, which fail fast on fake paths.
    Tree txt;
    txt.nodes[txt.root].flags = NF_DIR;
    txt.nodes[txt.root].mtime = 1700000000;
    struct Seed { const wchar_t* name; size_t len; uint64_t size; };
    const Seed seeds[] = {
        {L"a.bin", 5, 5000},
        {L"z.txt", 5, 400},
        {L"dup1.bin", 8, 1000},
        {L"dup2.bin", 8, 1000},
        {L"tiny.dat", 8, 30},
        {L"a\tb", 3, 20},
        {L"say \"hi\"", 8, 10},
        {L"new\nline", 8, 5},
        {L"w", 1, 2},
        {L"wide-name-1234567890", 20, 1},
    };
    uint64_t txt_total = 0;
    for (const Seed& s : seeds) {
        const uint32_t id = txt.add_node(txt.root, s.name, s.len, NF_NONE);
        txt.nodes[id].size = s.size;
        txt.nodes[id].alloc = s.size;
        txt.nodes[id].mtime = 1700000000;
        txt_total += s.size;
    }
    txt.aggregate();

    // text/quoting: tab, quote and newline names survive via RFC 4180 quoting.
    const std::string tx = report_text(txt, m);
    const bool tx_quote = tx.find("\"a\tb\"") != std::string::npos &&
                          tx.find("\"say \"\"hi\"\"\"") != std::string::npos &&
                          tx.find("\"new\nline\"") != std::string::npos;
    all = st_check(tx_quote, report, "text/quoting",
                   "tab+quote+newline fields quoted, quotes doubled") && all;

    // text/alignment: narrow names are padded to the wide name's width, sizes
    // right-aligned to a shared column.
    ReportOptions al;
    al.columns = {"name", "size"};
    al.elements = ReportOptions::Files;
    Tree at;
    at.nodes[at.root].flags = NF_DIR;
    {
        const uint32_t f1 = at.add_node(at.root, L"w", 1, NF_NONE);
        at.nodes[f1].size = 1;
        const uint32_t f2 = at.add_node(at.root, L"wide-name-1234567890", 20, NF_NONE);
        at.nodes[f2].size = 5000;
        at.aggregate();
    }
    const std::string alx = report_text(at, m, al);
    const bool alx_ok =
        alx.find("w                   \t   1\n") != std::string::npos &&
        alx.find("wide-name-1234567890\t5000\n") != std::string::npos;
    all = st_check(alx_ok, report, "text/alignment",
                   "name padded to 20, size right-aligned to 4") && all;

    // text/title: the title line sits above the header when set, and the
    // default keeps the historical header-first shape.
    ReportOptions titled;
    titled.style.title = "Volundex Title";
    const std::string ttx = report_text(at, m, titled);
    const std::string txd = report_text(at, m);
    all = st_check(ttx.rfind("Volundex Title\nPath", 0) == 0 &&
                       txd.rfind("Path", 0) == 0,
                   report, "text/title", "title first line when set, header when not") && all;

    // text/headers-off: data starts at line 1.
    TextOptions th;
    th.headers = false;
    const std::string thx = report_text(at, m, al, th);
    all = st_check(thx.rfind("w                   \t   1\n", 0) == 0, report,
                   "text/headers-off", "no header row, first line is data") && all;

    // text/unit: forced KiB formats the size column.
    ReportOptions unit;
    unit.columns = {"name", "size"};
    unit.elements = ReportOptions::Files;
    unit.style.unit = SizeUnit::KiB;
    const std::string uxt = report_text(at, m, unit);
    ReportOptions ucsv = unit;
    const std::string uxc = report_csv(at, m, ucsv);
    all = st_check(uxt.find("4.9 KiB") != std::string::npos &&
                       uxc.find("4.9 KiB") != std::string::npos,
                   report, "text/unit", "5000 bytes = \"4.9 KiB\" in text and CSV") && all;

    // csv/title and csv/headers-off.
    ReportOptions titled2 = titled;
    titled2.columns = {"name", "size"};
    const std::string tcv = report_csv(at, m, titled2);
    ReportOptions nhc = al;
    nhc.no_headers = true;
    const std::string nhx = report_csv(at, m, nhc);
    const std::string defcsv = report_csv(at, m);
    all = st_check(tcv.rfind("Volundex Title\nname,size\n", 0) == 0 &&
                       nhx.rfind("w,1\n", 0) == 0 &&
                       defcsv.rfind("path,type,size,allocated,files,folders,modified\n", 0) == 0,
                   report, "csv/title-headers", "title line, headers off, default intact") && all;

    // csv/sort: name asc/desc and size desc.
    ReportOptions sname = al;
    sname.style.sort = ReportSort::Name;
    ReportOptions sdesc = al;
    sdesc.style.sort = ReportSort::Name;
    sdesc.style.descending = true;
    ReportOptions ssize = al;
    ssize.style.sort = ReportSort::Size;
    ssize.style.descending = true;
    const std::string sasc = report_csv(at, m, sname);
    const std::string sde = report_csv(at, m, sdesc);
    const std::string ssz = report_csv(at, m, ssize);
    all = st_check(sasc == "name,size\nw,1\nwide-name-1234567890,5000\n" &&
                       sde == "name,size\nwide-name-1234567890,5000\nw,1\n" &&
                       ssz == "name,size\nwide-name-1234567890,5000\nw,1\n",
                   report, "csv/sort", "name asc/desc and size desc applied") && all;

    // optical column: 2048-byte sector rounding
    // wired through the column model, CSV and JSON (5000 -> 6144, 1 -> 2048).
    {
        ReportOptions oo;
        oo.columns = {"name", "size", "optical"};
        oo.elements = ReportOptions::Files;
        const std::string ocsv = report_csv(at, m, oo);
        const std::string ojson = report_json(at, m, oo);
        all = st_check(ocsv.rfind("name,size,optical\n", 0) == 0 &&
                           ocsv.find("w,1,2048\n") != std::string::npos &&
                           ocsv.find("wide-name-1234567890,5000,6144\n") != std::string::npos &&
                           ojson.find("\"optical\":6144") != std::string::npos,
                       report, "column/optical",
                       "5000 -> 6144, 1 -> 2048 in CSV and JSON") && all;
    }

    // relative level column: same as level on a
    // single-root scan, and one less under a `(multi)` virtual root so each
    // named root starts at 0.
    {
        ReportOptions lo;
        lo.columns = {"name", "level", "rellevel"};
        const std::string lcsv = report_csv(t, m, lo);
        bool single_ok = lcsv.find("alpha,1,1\n") != std::string::npos &&
                         lcsv.find("beta,2,2\n") != std::string::npos;
        Tree mt;
        mt.names.assign(L"(multi)");
        mt.nodes[mt.root].name_off = 0;
        mt.nodes[mt.root].name_len = 7;
        mt.nodes[mt.root].flags = NF_DIR;
        const uint32_t r1 = mt.add_node(mt.root, L"r1", 2, NF_DIR);
        const uint32_t f = mt.add_node(r1, L"x.txt", 5, NF_NONE);
        mt.nodes[f].size = 10;
        mt.aggregate();
        const std::string mcsv = report_csv(mt, m, lo);
        const bool multi_ok = mcsv.find("r1,1,0\n") != std::string::npos &&
                              mcsv.find("x.txt,2,1\n") != std::string::npos;
        const auto cols = report_columns();
        const bool listed = std::find(cols.begin(), cols.end(), "optical") != cols.end() &&
                            std::find(cols.begin(), cols.end(), "rellevel") != cols.end();
        all = st_check(single_ok && multi_ok && listed, report, "column/rellevel",
                       "single root level==rellevel, (multi) root starts at 0") && all;
    }

    // growth / pctgrowth columns: comparison mode as
    // real selectable columns, signed byte delta and signed percentage against
    // a baseline tree; new paths read "new" and keep their full size as growth.
    {
        Tree gt;
        const std::wstring gr = L"C:" VOLUNDEX_LSEP L"growth-selftest";
        gt.names.assign(gr);
        gt.nodes[gt.root].name_len = (uint32_t)gr.size();
        gt.nodes[gt.root].flags = NF_DIR;
        const uint32_t fa = gt.add_node(gt.root, L"a.bin", 5, NF_NONE);
        const uint32_t fb = gt.add_node(gt.root, L"b.bin", 5, NF_NONE);
        gt.nodes[fa].size = 100;
        gt.nodes[fa].alloc = 100;
        gt.nodes[fb].size = 200;
        gt.nodes[fb].alloc = 200;
        gt.aggregate();
        auto baseline = std::make_shared<std::unordered_map<std::string, uint64_t>>();
        (*baseline)["C:" VOLUNDEX_SEP "growth-selftest" VOLUNDEX_SEP "a.bin"] = 150;   // shrank 150 -> 100
        ReportOptions go;
        go.columns = {"name", "size", "growth", "pctgrowth"};
        go.elements = ReportOptions::Files;
        go.baseline = baseline;
        const std::string gcsv = report_csv(gt, m, go);
        const std::string gjson = report_json(gt, m, go);
        const bool g_ok = gcsv.rfind("name,size,growth,pctgrowth\n", 0) == 0 &&
                          gcsv.find("a.bin,100,-50,-33.33\n") != std::string::npos &&
                          gcsv.find("b.bin,200,200,new\n") != std::string::npos &&
                          gjson.find("\"growth\":-50") != std::string::npos &&
                          gjson.find("\"pctgrowth\":\"new\"") != std::string::npos;
        all = st_check(g_ok, report, "column/growth",
                       "150->100 reads -50 / -33.33, new path reads 200 / new") && all;
        // Without a baseline the columns must not pretend zero: empty cells.
        ReportOptions no_base = go;
        no_base.baseline.reset();
        const std::string nbcsv = report_csv(gt, m, no_base);
        const bool nb_ok = nbcsv.find("a.bin,100,,\n") != std::string::npos;
        all = st_check(nb_ok, report, "column/growth-no-baseline",
                       "growth cells stay empty without --compare") && all;
    }

    // errors column: per-directory read-failure count
    // rendered by the writers, not just a scan-wide total.
    {
        Tree et;
        et.nodes[et.root].flags = NF_DIR;
        const uint32_t d = et.add_node(et.root, L"locked", 6, NF_DIR);
        et.nodes[d].errors = 3;
        et.aggregate();
        ReportOptions eo;
        eo.columns = {"name", "errors"};
        const std::string ecsv = report_csv(et, m, eo);
        const std::string ejson = report_json(et, m, eo);
        all = st_check(ecsv.rfind("name,errors\n", 0) == 0 &&
                           ecsv.find("locked,3\n") != std::string::npos &&
                           ejson.find("\"errors\":3") != std::string::npos,
                       report, "column/errors",
                       "per-node error count travels through CSV and JSON") && all;
    }

    // ---- detail columns: content hashes,
    // link target, path length, created time, compression percent/saved bytes.
    // Uses one real temp file for the hashes; everything else is synthetic.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        std::wstring dir = tn ? std::wstring(tmp) + L"volundex-cols-selftest-" +
                                     std::to_wstring(GetCurrentProcessId())
                               : std::wstring();
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring abc_path = dir + VOLUNDEX_LSEP L"abc.txt";
        if (FILE* f = _wfopen(abc_path.c_str(), L"wb")) {
            fwrite("abc", 1, 3, f);
            fclose(f);
        }
        Tree ct;
        ct.names.assign(dir);
        ct.nodes[ct.root].name_len = (uint32_t)dir.size();
        ct.nodes[ct.root].flags = NF_DIR;
        const uint32_t abc = ct.add_node(ct.root, L"abc.txt", 7, NF_NONE);
        ct.nodes[abc].size = 3;
        ct.nodes[abc].alloc = 3;
        ct.nodes[abc].ctime = 1700000000;
        const uint32_t sparse = ct.add_node(ct.root, L"sparse.bin", 10, NF_SPARSE);
        ct.nodes[sparse].size = 1000;
        ct.nodes[sparse].alloc = 0;
        const uint32_t emptyf = ct.add_node(ct.root, L"empty.bin", 9, NF_NONE);
        ct.nodes[emptyf].size = 0;
        ct.nodes[emptyf].alloc = 0;
        const uint32_t plain = ct.add_node(ct.root, L"plain.bin", 9, NF_NONE);
        ct.nodes[plain].size = 1000;
        ct.nodes[plain].alloc = 1000;
        ct.aggregate();

        ReportOptions co;
        co.columns = {"name", "md5", "sha256", "link", "pathlen", "created",
                      "compr", "saved"};
        co.elements = ReportOptions::Files;
        const std::string ccsv = report_csv(ct, m, co);
        const std::string cjson = report_json(ct, m, co);
        const std::string abc_plen = std::to_string((unsigned)report_path_length(ct, abc));
        const std::string abc_row =
            "abc.txt,900150983cd24fb0d6963f7d28e17f72,"
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad,"
            "-," + abc_plen + "," + iso8601(1700000000) + ",0.00,0\n";
        const std::string sparse_row =
            "sparse.bin,-,-,-," + std::to_string((unsigned)report_path_length(ct, sparse)) +
            ",,100.00,1000\n";
        const std::string empty_row =
            "empty.bin,-,-,-," + std::to_string((unsigned)report_path_length(ct, emptyf)) +
            ",,-,-\n";
        const bool ccols_ok =
            ccsv.rfind("name,md5,sha256,link,pathlen,created,compr,saved\n", 0) == 0 &&
            ccsv.find(abc_row) != std::string::npos &&
            ccsv.find(sparse_row) != std::string::npos &&
            ccsv.find(empty_row) != std::string::npos;
        all = st_check(ccols_ok, report, "column/detail-csv",
                       "md5+sha256+link+pathlen+created+compr+saved rows") && all;
        const bool cjson_ok =
            cjson.find("\"md5\":\"900150983cd24fb0d6963f7d28e17f72\"") != std::string::npos &&
            cjson.find("\"sha256\":\"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad\"") !=
                std::string::npos &&
            cjson.find("\"compr\":100.00") != std::string::npos &&
            cjson.find("\"saved\":1000") != std::string::npos &&
            cjson.find("\"created\":1700000000") != std::string::npos &&
            cjson.find("\"compr\":null") != std::string::npos;
        all = st_check(cjson_ok, report, "column/detail-json",
                       "typed md5/sha256/created/compr/saved or null") && all;

        // The column tokens are advertised in the canonical list.
        const auto& cols = report_columns();
        bool cols_listed = true;
        for (const char* tok : {"md5", "sha256", "link", "pathlen", "created",
                                "compr", "saved"}) {
            if (std::find(cols.begin(), cols.end(), tok) == cols.end()) cols_listed = false;
        }
        all = st_check(cols_listed, report, "column/detail-tokens",
                       "all seven tokens in report_columns()") && all;

        // Side data: cached digests, budget stop, and reparse-buffer parsing.
        {
            ReportSideData rd(ct);
            const bool d1 = rd.md5(abc) == "900150983cd24fb0d6963f7d28e17f72" &&
                            rd.sha256(abc) ==
                                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad" &&
                            rd.bytes_read() == 3 && rd.files_hashed() == 1 &&
                            !rd.hash_budget_exhausted();
            const bool d2 = rd.md5(ct.root) == "-" && rd.link_target(abc) == "-";
            all = st_check(d1 && d2, report, "column/hash-side-data",
                           "digest matches, 3 bytes read, dirs/links read '-'") && all;
        }
        {
            // File cap of 1: the second file is not opened and the budget latch
            // reports exhaustion instead of reading a whole volume.
            const char* saved = std::getenv("VOLUNDEX_COLUMN_HASH_CAP");
            const std::string saved_cap = saved ? saved : "";
            _putenv("VOLUNDEX_COLUMN_HASH_CAP=1");
            ReportSideData rb(ct);
            const std::string h1 = rb.md5(abc);
            const std::string h2 = rb.md5(sparse);
            _putenv(saved_cap.empty() ? "VOLUNDEX_COLUMN_HASH_CAP="
                                      : ("VOLUNDEX_COLUMN_HASH_CAP=" + saved_cap).c_str());
            const bool ok = h1.size() == 32 && h2 == "-" && rb.hash_budget_exhausted() &&
                            rb.files_hashed() == 1;
            all = st_check(ok, report, "column/hash-budget",
                           "cap=1 stops after one file, later cell '-'") && all;
        }
        {
            // Synthetic IO_REPARSE_TAG_MOUNT_POINT buffer: 8-byte header,
            // 8-byte path header, print name "C:\real target" as UTF-16LE.
            const std::wstring target = L"C:\\real target";
            std::vector<unsigned char> buf(16 + target.size() * 2, 0);
            const uint32_t tag = 0xA0000003u;
            memcpy(buf.data(), &tag, 4);
            const uint16_t zero = 0;
            const uint16_t plen = (uint16_t)(target.size() * 2);
            memcpy(buf.data() + 8, &zero, 2);
            memcpy(buf.data() + 10, &zero, 2);
            memcpy(buf.data() + 12, &zero, 2);
            memcpy(buf.data() + 14, &plen, 2);
            memcpy(buf.data() + 16, target.data(), plen);
            std::string got;
            const bool ok = reparse_target_from_buffer(buf.data(), buf.size(), got) &&
                            got == "C:\\real target";
            all = st_check(ok, report, "column/reparse-target-buffer",
                           ok ? got : "parse failed") && all;
        }
        {
            // Compression summary: 1 compressed (1000->400), 1 sparse
            // (2000->0); 3000 logical, 400 on disk, 2600 saved (86.7%).
            Tree st;
            st.nodes[st.root].flags = NF_DIR;
            const uint32_t a = st.add_node(st.root, L"c.bin", 5, NF_COMPRESSED);
            st.nodes[a].size = 1000;
            st.nodes[a].alloc = 400;
            const uint32_t b = st.add_node(st.root, L"s.bin", 5, NF_SPARSE);
            st.nodes[b].size = 2000;
            st.nodes[b].alloc = 0;
            st.aggregate();
            const CompressionSummary cs = compression_summary(st);
            const std::string line = compression_summary_line(cs);
            const bool ok = cs.compressed_files == 1 && cs.sparse_files == 1 &&
                            cs.logical == 3000 && cs.alloc == 400 && cs.saved == 2600 &&
                            line.find("1 compressed / 1 sparse file(s)") != std::string::npos &&
                            line.find("86.7%") != std::string::npos;
            all = st_check(ok, report, "compression/summary",
                           line.empty() ? "empty line" : line) && all;
        }

        DeleteFileW(abc_path.c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // ---- extended detail columns: permissions/ACL, hardlink count,
    // version resource + description, and Windows Property System values.
    // Real NTFS fixtures in one temp directory; a missing path proves the "-"
    // failure cells. Also proves every writer carries the new selection.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring dir = tn ? std::wstring(tmp) + L"volundex-meta-selftest-" +
                                          std::to_wstring(GetCurrentProcessId())
                                    : std::wstring();
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring file_path = dir + VOLUNDEX_LSEP L"meta.txt";
        const std::wstring link_path = dir + VOLUNDEX_LSEP L"meta_link.txt";
        if (FILE* f = _wfopen(file_path.c_str(), L"wb")) {
            fwrite("abc", 1, 3, f);
            fclose(f);
        }
        const bool linked = CreateHardLinkW(link_path.c_str(), file_path.c_str(), nullptr) != 0;

        Tree mt;
        mt.names.assign(dir);
        mt.nodes[mt.root].name_len = (uint32_t)dir.size();
        mt.nodes[mt.root].flags = NF_DIR;
        const uint32_t fmeta = mt.add_node(mt.root, L"meta.txt", 8, NF_NONE);
        const uint32_t flink = mt.add_node(mt.root, L"meta_link.txt", 13, NF_NONE);
        const uint32_t fmiss = mt.add_node(mt.root, L"missing.txt", 11, NF_NONE);
        mt.nodes[fmeta].size = 3;
        mt.nodes[fmeta].alloc = 3;
        mt.nodes[flink].size = 3;
        mt.nodes[flink].alloc = 3;
        mt.aggregate();

        // tokens + alias
        bool listed = true;
        const auto& cols = report_columns();
        for (const char* tok : {"acl", "hardlinks", "fileversion", "filedesc",
                                "itemtype", "cameramodel"}) {
            if (std::find(cols.begin(), cols.end(), tok) == cols.end()) listed = false;
        }
        ReportOptions alias;
        std::string aerr;
        const bool alias_ok = report_set_columns("permissions", alias, aerr);
        const std::string alias_csv = report_csv(mt, m, alias);
        all = st_check(listed && alias_ok && alias_csv.rfind("acl\n", 0) == 0,
                       report, "column/meta-tokens",
                       "six new tokens listed; permissions aliases acl") && all;

        // ACL (files, folders, failure), hardlink count, Property System
        ReportSideData md(mt);
        const std::string acl_file = md.acl(fmeta);
        const std::string acl_dir = md.acl(mt.root);
        const bool acl_ok = acl_file.rfind("O:", 0) == 0 &&
                            acl_file.find("G:") != std::string::npos &&
                            acl_file.find("D:") != std::string::npos &&
                            acl_dir.rfind("O:", 0) == 0 && md.acl(fmiss) == "-";
        ReportOptions ao;
        ao.columns = {"name", "acl"};
        ao.elements = ReportOptions::Files;
        const std::string acsv = report_csv(mt, m, ao);
        all = st_check(acl_ok && acsv.find("meta.txt,O:") != std::string::npos &&
                           acsv.find("missing.txt,-") != std::string::npos,
                       report, "column/meta-acl",
                       "owner+group+DACL SDDL for file and folder; missing reads -") && all;

        const bool hard_ok = linked && md.hardlinks(fmeta) == "2" &&
                             md.hardlinks(flink) == "2" && md.hardlinks(mt.root) == "-";
        ReportOptions ho;
        ho.columns = {"name", "hardlinks"};
        const std::string hcsv = report_csv(mt, m, ho);
        const std::string hjson = report_json(mt, m, ho);
        all = st_check(hard_ok && hcsv.find("meta.txt,2\n") != std::string::npos &&
                           hcsv.find("meta_link.txt,2\n") != std::string::npos &&
                           hjson.find("\"hardlinks\":2") != std::string::npos,
                       report, "column/meta-hardlinks",
                       "nNumberOfLinks=2 for both hardlinked names, dir reads -") && all;

        // Version resource on the running volundex.exe; a non-PE name reads "-".
        std::vector<wchar_t> exebuf(32768, L'\0');
        const DWORD en = GetModuleFileNameW(nullptr, exebuf.data(), (DWORD)exebuf.size());
        const std::wstring exepath = en && en < exebuf.size()
                                         ? std::wstring(exebuf.data(), en)
                                         : std::wstring();
        const size_t sep = exepath.find_last_of(L"\\/");
        const std::wstring exedir = sep == std::wstring::npos ? std::wstring() : exepath.substr(0, sep);
        const std::wstring exebase = sep == std::wstring::npos ? std::wstring() : exepath.substr(sep + 1);
        bool ver_ok = false;
        if (!exedir.empty() && !exebase.empty()) {
            Tree vt;
            vt.names.assign(exedir);
            vt.nodes[vt.root].name_len = (uint32_t)exedir.size();
            vt.nodes[vt.root].flags = NF_DIR;
            vt.add_node(vt.root, exebase.c_str(), (uint32_t)exebase.size(), NF_NONE);
            const uint32_t notpe = vt.add_node(vt.root, L"notes.txt", 9, NF_NONE);
            vt.aggregate();
            ReportSideData vd(vt);
            const std::string want_ver = std::string(VOLUNDEX_VERSION) + ".0";
            const std::string got_ver = vd.fileversion(1);
            const std::string got_desc = vd.filedesc(1);
            ver_ok = got_ver == want_ver &&
                     got_desc.find("Volundex") != std::string::npos &&
                     vd.fileversion(notpe) == "-" && vd.filedesc(notpe) == "-";
        }
        all = st_check(ver_ok, report, "column/meta-version",
                       "VS_FIXEDFILEINFO version + FileDescription of volundex.exe; non-PE -") && all;

        const bool prop_ok = md.itemtype(fmeta) != "-" && !md.itemtype(fmeta).empty() &&
                             md.cameramodel(fmeta) == "-" && md.itemtype(fmiss) == "-";
        ReportOptions po;
        po.columns = {"name", "itemtype", "cameramodel"};
        po.elements = ReportOptions::Files;
        const std::string pjson = report_json(mt, m, po);
        all = st_check(prop_ok && pjson.find("\"itemtype\":\"") != std::string::npos &&
                           pjson.find("\"cameramodel\":\"-\"") != std::string::npos,
                       report, "column/meta-propsys",
                       "System.ItemTypeText read via IPropertyStore, missing camera -") && all;

        // Every writer carries the extended selection.
        ReportOptions wo;
        wo.columns = {"name", "acl", "hardlinks", "fileversion", "filedesc",
                      "itemtype", "cameramodel"};
        const ReportTable wtb = report_tree_table(mt, wo);
        const bool text_cols = wtb.headers.size() == 7 && wtb.headers[2] == "Hard links" &&
                               wtb.headers[4] == "File description";
        const std::string wcsv = report_csv(mt, m, wo);
        const std::string wjson = report_json(mt, m, wo);
        const std::string wxml = report_xml(mt, m, wo);
        const std::string whtml = report_html(mt, m, wo);
        const std::string wxlsx = report_xlsx(mt, m, wo);
        const std::string wxls = report_xls(mt, m, wo);
        const std::string wsql = report_sqlite(mt, m, wo);
        const std::string wrtf = report_rtf(mt, m, wo);
        const bool writers_ok =
            wcsv.rfind("name,acl,hardlinks,fileversion,filedesc,itemtype,cameramodel\n", 0) == 0 &&
            wjson.find("\"acl\":\"O:") != std::string::npos &&
            wjson.find("\"hardlinks\":2") != std::string::npos &&
            wxml.find("acl=\"O:") != std::string::npos &&
            wxml.find("hardlinks=\"2\"") != std::string::npos &&
            whtml.find("Hard links") != std::string::npos &&
            wxlsx.find("Hard links") != std::string::npos &&
            !wxls.empty() && wrtf.find("Hard links") != std::string::npos &&
            wsql.find("CREATE TABLE nodes(name TEXT, acl TEXT, hardlinks INTEGER") !=
                std::string::npos;
        all = st_check(text_cols && writers_ok, report, "column/meta-writers",
                       "CSV/text/JSON/XML/HTML/XLSX/XLS/SQLite/RTF all carry the selection") && all;

        DeleteFileW(link_path.c_str());
        DeleteFileW(file_path.c_str());
        RemoveDirectoryW(dir.c_str());
    }

    // view/extensions round-trip: the aggregation must match by_extension.
    ReportViewOptions vo;
    vo.limit = 25;
    const std::string evc = report_view_csv(txt, ReportView::Extensions, vo, ReportOptions{});
    all = st_check(evc.rfind("Extension,Size,Files\n", 0) == 0 &&
                       evc.find(".bin,7000,3\n") != std::string::npos &&
                       evc.find(".txt,400,1\n") != std::string::npos &&
                       evc.find("(none),38,5\n") != std::string::npos,
                   report, "view/extensions", "header + exact extension rows") && all;

    // view/sort: Size asc puts the smallest extension first.
    ReportOptions vsort;
    vsort.style.sort = ReportSort::Size;
    const std::string evs = report_view_csv(txt, ReportView::Extensions, vo, vsort);
    all = st_check(evs.find(".dat,30,1\n") != std::string::npos &&
                       evs.find(".dat,30,1\n") < evs.find(".bin,7000,3\n"),
                   report, "view/sort", "extension rows sorted by size ascending") && all;

    // view/owners: every file lands in one aggregated row (unresolvable owner).
    const std::string ovc = report_view_csv(txt, ReportView::Owners, vo, ReportOptions{});
    all = st_check(ovc.rfind("Owner,Size,Files\n", 0) == 0 &&
                   ovc.find("," + std::to_string(txt_total) + ",") != std::string::npos,
                   report, "view/owners", "files aggregated per owner") && all;

    // view/ages: buckets present; fixed 2023 mtimes keep the young buckets at 0.
    const std::string agc = report_view_csv(txt, ReportView::Ages, vo, ReportOptions{});
    all = st_check(agc.rfind("Bucket,Size,Files\n", 0) == 0 &&
                       agc.find("< 30 days,0,0\n") != std::string::npos,
                   report, "view/ages", "bucket rows rendered") && all;

    // view/topfiles and view/duplicates.
    const std::string tfc = report_view_csv(txt, ReportView::TopFiles, vo, ReportOptions{});
    const std::string dpc = report_view_csv(txt, ReportView::Duplicates, vo, ReportOptions{});
    all = st_check(tfc.rfind("Path,Size,Modified\n", 0) == 0 &&
                       tfc.find("a.bin,5000,") != std::string::npos,
                   report, "view/topfiles", "largest file first") && all;
    all = st_check(dpc.rfind("Group,Path,Size,Copies,Wasted\n", 0) == 0 &&
                       dpc.find("1,dup1.bin,1000,2,1000") != std::string::npos &&
                       dpc.find("1,dup2.bin,1000,2,0") != std::string::npos,
                   report, "view/duplicates", "size-keyed group with group id, wasted on first copy") && all;
    // HTML duplicate list: one <tbody data-group> per group, so the export
    // carries the group boundary rather than a flat sequence of rows.
    const std::string dph = report_view_html(txt, m, ReportView::Duplicates, vo, ReportOptions{});
    all = st_check(dph.find("data-group=\"1\"") != std::string::npos &&
                       dph.find("dup1.bin") != std::string::npos &&
                       dph.find("dup2.bin") != std::string::npos,
                   report, "view/duplicates-html", "grouped tbody carries the duplicate group") && all;

    // view/text and view/html: same aggregation through the other writers.
    const std::string evt = report_view_text(txt, m, ReportView::Extensions, vo,
                                             ReportOptions{}, TextOptions{});
    const std::string evh = report_view_html(txt, m, ReportView::Extensions, vo, ReportOptions{});
    all = st_check(evt.find("Extension") != std::string::npos &&
                       evt.find(".bin") != std::string::npos &&
                       evh.find("<h1>") != std::string::npos &&
                       evh.find(".bin") != std::string::npos,
                   report, "view/text-html", "per-view text and HTML writers") && all;

    // ---- per-view CLI exports: the depth profile
    // and the format-agnostic renderers the new `--view` flag drives.
    {
        const ReportTable dt = report_view_table(txt, ReportView::Depth, vo, ReportOptions{});
        // The txt tree is flat: exactly one level, holding the root folder and
        // all ten files, with the tree total as its size.
        all = st_check(dt.rows.size() == 1 && dt.rows[0][0] == "0" &&
                           dt.rows[0][1] == "1" && dt.rows[0][2] == "10" &&
                           dt.rows[0][3] == std::to_string(txt_total),
                       report, "view/depth", "one row per level, root at level 0") && all;

        const std::string dj = report_table_json(dt, "depth", m.root, ReportOptions{});
        all = st_check(dj.find("\"view\":\"depth\"") != std::string::npos &&
                           dj.find("\"headers\":[\"Level\",\"Folders\",\"Files\",\"Size\",\"Alloc\"]") !=
                               std::string::npos &&
                           dj.find("\"numeric\":[true,true,true,true,true]") !=
                               std::string::npos &&
                           dj.find("\"rows\":[[\"0\"") != std::string::npos,
                       report, "view/depth-json", "view/headers/numeric/rows schema") && all;

        const std::string dc = report_table_csv(dt, ReportOptions{});
        all = st_check(dc.rfind("Level,Folders,Files,Size,Alloc\n", 0) == 0,
                       report, "view/depth-csv", "header row") && all;

        // files/folders views: the node table with the elements filter; the
        // two together partition every node.
        ReportOptions fopt;
        fopt.elements = ReportOptions::Files;
        const ReportTable ft = report_tree_table(txt, fopt);
        ReportOptions dopt;
        dopt.elements = ReportOptions::Folders;
        const ReportTable dot = report_tree_table(txt, dopt);
        all = st_check(ft.rows.size() == 10 && dot.rows.size() == 1 &&
                           ft.rows.size() + dot.rows.size() == txt.nodes.size(),
                       report, "view/files-folders", "files+folders partition the tree") && all;

        const std::string dtx = report_table_text(ft, ReportOptions{}, TextOptions{});
        all = st_check(dtx.find("file") != std::string::npos &&
                           dtx.find("dir") == std::string::npos,
                       report, "view/files-text", "no folder rows in a files view") && all;

        const std::string eht = report_table_html(
            report_view_table(txt, ReportView::Extensions, vo, ReportOptions{}), m,
            "Extensions", ReportOptions{});
        all = st_check(eht.find("<h1>Extensions</h1>") != std::string::npos &&
                           eht.find(".bin") != std::string::npos,
                       report, "view/html", "standalone HTML list") && all;
    }

    // ---- raster chart export: BMP and PNG written
    // from the same squarified layout the HTML SVG uses. Structural checks:
    // the BMP header fields against the payload, every PNG chunk CRC against
    // snapshot_crc32, and the IDAT's stored-deflate blocks reassembled and
    // checked against the adler32 trailer.
    {
        std::string cerr;
        const std::string bmp = chart_bmp(t, 320, 200, cerr);
        auto le32 = [](const std::string& s, size_t o) {
            return (uint32_t)(unsigned char)s[o] |
                   ((uint32_t)(unsigned char)s[o + 1] << 8) |
                   ((uint32_t)(unsigned char)s[o + 2] << 16) |
                   ((uint32_t)(unsigned char)s[o + 3] << 24);
        };
        const uint32_t row = ((uint32_t)320 * 3u + 3u) & ~3u;
        all = st_check(bmp.size() >= 54 && bmp[0] == 'B' && bmp[1] == 'M' &&
                           le32(bmp, 2) == (uint32_t)bmp.size() &&
                           le32(bmp, 10) == 54 &&
                           le32(bmp, 18) == 320 && le32(bmp, 22) == 200 &&
                           le32(bmp, 34) == row * 200u &&
                           (uint32_t)bmp.size() == 54 + row * 200u,
                       report, "chart/bmp-header",
                       "bytes=" + std::to_string(bmp.size())) && all;

        all = st_check(chart_bmp(t, 4, 200, cerr).empty() && !cerr.empty() &&
                           chart_png(t, 320, 20000, cerr).empty(),
                       report, "chart/size-refusal", cerr) && all;

        const std::string png = chart_png(t, 320, 200, cerr);
        auto be32 = [](const std::string& s, size_t o) {
            return ((uint32_t)(unsigned char)s[o] << 24) |
                   ((uint32_t)(unsigned char)s[o + 1] << 16) |
                   ((uint32_t)(unsigned char)s[o + 2] << 8) |
                   (uint32_t)(unsigned char)s[o + 3];
        };
        bool png_ok = png.size() > 60 && (unsigned char)png[0] == 0x89 &&
                      png.compare(1, 3, "PNG") == 0 &&
                      (unsigned char)png[6] == 0x1A && (unsigned char)png[7] == 0x0A &&
                      png.compare(12, 4, "IHDR", 4) == 0 &&
                      be32(png, 8) == 13 && be32(png, 16) == 320 &&
                      be32(png, 20) == 200 &&
                      (unsigned char)png[24] == 8 && (unsigned char)png[25] == 2;
        // Every chunk's CRC must match snapshot_crc32(type+data), and the
        // last chunk must be IEND.
        size_t p = 8;
        size_t idat_at = std::string::npos;
        bool last_iend = false;
        while (png_ok && p + 12 <= png.size()) {
            const uint32_t len = be32(png, p);
            if (p + 12 + len > png.size()) { png_ok = false; break; }
            std::string td = png.substr(p + 4, 4 + len);
            if (snapshot_crc32(td.data(), td.size()) != be32(png, p + 8 + len))
                png_ok = false;
            if (png.compare((size_t)p + 4, 4, "IDAT", 4) == 0) idat_at = p;
            if (png.compare((size_t)p + 4, 4, "IEND", 4) == 0) {
                last_iend = len == 0 && p + 12 == png.size();
                break;
            }
            p += 12 + len;
        }
        all = st_check(png_ok && last_iend, report, "chart/png-chunks",
                       "bytes=" + std::to_string(png.size())) && all;
        // IDAT: zlib header, stored blocks (LEN == ~NLEN), and reassembling
        // them must agree with the adler32 trailer - which also proves the
        // stream covers w*h*3 + h bytes (one filter byte per row).
        bool idat_ok = idat_at != std::string::npos;
        if (idat_ok) {
            const uint32_t ilen = be32(png, idat_at);
            const size_t z0 = idat_at + 8;
            idat_ok = (unsigned char)png[z0] == 0x78 && (unsigned char)png[z0 + 1] == 0x01;
            size_t q = z0 + 2;
            std::string raw;
            bool final_seen = false;
            while (idat_ok && q + 5 <= z0 + 2 + (ilen - 2 - 4)) {
                const bool bfinal = (unsigned char)png[q] & 1;
                const uint32_t blen = (uint32_t)(unsigned char)png[q + 1] |
                                      ((uint32_t)(unsigned char)png[q + 2] << 8);
                const uint32_t bnlen = (uint32_t)(unsigned char)png[q + 3] |
                                       ((uint32_t)(unsigned char)png[q + 4] << 8);
                if ((bnlen ^ 0xFFFFu) != blen) { idat_ok = false; break; }
                raw.append(png, q + 5, blen);
                q += 5 + blen;
                if (bfinal) { final_seen = true; break; }
            }
            const uint32_t want = 320u * 200u * 3u + 200u;
            uint32_t a = 1, b = 0;
            for (size_t i = 0; i < raw.size(); ++i) {
                a = (a + (unsigned char)raw[i]) % 65521u;
                b = (b + a) % 65521u;
            }
            idat_ok = idat_ok && final_seen && raw.size() == want &&
                      be32(png, z0 + ilen - 4) == ((b << 16) | a);
        }
        all = st_check(idat_ok, report, "chart/png-idat",
                       "stored blocks + adler32 verified") && all;
    }

    // ---- RTF: document shape, escape correctness,
    // row accounting, unit plumbing and a 500-row size sanity cap. As with the
    // PDF/ZIP/XLSX suites above, the checks are structural: a real RTF parser
    // is out of scope for the self-test.
    const std::string rtf = report_rtf(t, m);
    // Brace balance over the whole file, skipping escape pairs (\{ \} \\).
    int rtf_depth = 0;
    bool rtf_balanced = true;
    for (size_t p = 0; p < rtf.size(); ++p) {
        if (rtf[p] == '\\') {
            if (++p >= rtf.size()) rtf_balanced = false;
            continue;
        }
        if (rtf[p] == '{') ++rtf_depth;
        else if (rtf[p] == '}') {
            if (rtf_depth == 0) rtf_balanced = false; else --rtf_depth;
        }
    }
    const bool rtf_head = rtf.rfind("{\\rtf1", 0) == 0 && rtf_balanced &&
                          rtf.find("\\fonttbl") != std::string::npos &&
                          rtf.find("\\colortbl") != std::string::npos &&
                          !rtf.empty() && rtf.back() == '}';
    size_t rtf_rows = 0;
    for (size_t p = rtf.find("\\row"); p != std::string::npos;
         p = rtf.find("\\row", p + 1)) ++rtf_rows;
    const bool rtf_shape = rtf_head && rtf_rows == t.nodes.size() + 1 &&
                           rtf.find("\\intbl") != std::string::npos &&
                           rtf.find("Totals:") != std::string::npos;
    all = st_check(rtf_shape, report, "rtf/header",
                   "bytes=" + std::to_string(rtf.size()) + " rows=" +
                   std::to_string(rtf_rows)) && all;

    // Escaping: a name with braces, a backslash and a lone '}' cannot break
    // the document; an emoji travels as a well-formed \uN? surrogate pair, and
    // every \uN? in the document is a signed 16-bit decimal with one fallback
    // character (escape-aware scan, so a name like "\ux" - escaped to \\u... -
    // cannot fake a \u token).
    Tree esc;
    esc.nodes[esc.root].flags = NF_DIR;
    static const wchar_t emoji_name[] = L"\U0001F389 pic";   // UTF-16 surrogate pair
    {
        const uint32_t b = esc.add_node(esc.root, L"{back\\slash}*", 13, NF_NONE);
        const uint32_t c = esc.add_node(esc.root, L"}", 1, NF_NONE);
        const uint32_t d = esc.add_node(esc.root, emoji_name,
                                        sizeof(emoji_name) / sizeof(wchar_t) - 1, NF_NONE);
        esc.nodes[b].size = 10;
        esc.nodes[c].size = 20;
        esc.nodes[d].size = 30;
        esc.aggregate();
    }
    const std::string rtfe = report_rtf(esc, m);
    bool rtf_u_ok = true;
    size_t rtf_u_count = 0, rtf_u_neg = 0;
    for (size_t p = 0; p < rtfe.size() && rtf_u_ok;) {
        if (rtfe[p] != '\\') { ++p; continue; }
        const size_t q = p + 1;
        if (q >= rtfe.size()) { rtf_u_ok = false; break; }
        if (rtfe[q] == 'u' && q + 1 < rtfe.size() &&
            !((rtfe[q + 1] >= 'a' && rtfe[q + 1] <= 'z') ||
              (rtfe[q + 1] >= 'A' && rtfe[q + 1] <= 'Z'))) {
            // \uN? : optional '-', 1..5 digits, '?'. \uc1 and friends are other
            // control words starting with the letter u, never \u escapes.
            size_t d2 = q + 1;
            if (d2 < rtfe.size() && rtfe[d2] == '-') { ++rtf_u_neg; ++d2; }
            const size_t ds = d2;
            while (d2 < rtfe.size() && rtfe[d2] >= '0' && rtfe[d2] <= '9') ++d2;
            rtf_u_ok = d2 > ds && d2 - ds <= 5 && d2 < rtfe.size() && rtfe[d2] == '?';
            ++rtf_u_count;
            p = d2 + 1;
        } else {
            p = q + 1;
        }
    }
    const bool rtf_escape_ok = rtf_u_ok && rtf_u_count == rtf_u_neg &&
        rtf_u_neg >= 2 &&   // the emoji: one surrogate pair per column it shows in
        rtfe.find("\\{back\\\\slash\\}*") != std::string::npos &&
        rtfe.find("\\}\\cell") != std::string::npos &&
        rtfe.find("pic") != std::string::npos &&
        rtfe.rfind("{\\rtf1", 0) == 0;
    all = st_check(rtf_escape_ok, report, "rtf/escaping",
                   "braces+backslash+lone-} intact, emoji as \\uN? pair") && all;

    // Units and title: forced KiB reaches the size cells, the numeric column
    // is right-aligned, and a style.title lands in the title paragraph.
    ReportOptions runit;
    runit.columns = {"name", "size"};
    runit.elements = ReportOptions::Files;
    runit.style.unit = SizeUnit::KiB;
    const std::string rtu = report_rtf(at, m, runit);
    ReportOptions rtitle;
    rtitle.style.title = "RTF Title";
    const std::string rtv = report_rtf(at, m, rtitle);
    all = st_check(rtu.find("4.9 KiB") != std::string::npos &&
                       rtu.find("\\qr") != std::string::npos &&
                       rtv.find("RTF Title") != std::string::npos,
                   report, "rtf/unit-title",
                   "5000 bytes = \"4.9 KiB\" right-aligned, title honoured") && all;

    // 500-row report: one \row per node plus the header, still a sane size.
    Tree bigrtf;
    bigrtf.nodes[bigrtf.root].flags = NF_DIR;
    for (int i = 0; i < 500; ++i) {
        const uint32_t id = bigrtf.add_node(bigrtf.root, L"file", 4, NF_NONE);
        bigrtf.nodes[id].size = 1000 + (uint64_t)i;
        bigrtf.nodes[id].alloc = bigrtf.nodes[id].size;
        bigrtf.nodes[id].mtime = 1700000000;
    }
    bigrtf.aggregate();
    const std::string brtf = report_rtf(bigrtf, m);
    size_t brtf_rows = 0;
    for (size_t p = brtf.find("\\row"); p != std::string::npos;
         p = brtf.find("\\row", p + 1)) ++brtf_rows;
    const bool rtf_cap = brtf_rows == 502 && brtf.size() > 1024 &&   // 501 data + header
                         brtf.size() < 512u * 1024u;
    all = st_check(rtf_cap, report, "rtf/row-count-size",
                   "501 table rows, " + std::to_string(brtf.size()) +
                   " bytes < 512 KiB") && all;

    return all;
}

} // namespace volundex
