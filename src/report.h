// Volundex - report writers (CSV / JSON / HTML / PDF / XLSX / XML / RTF)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace volundex {

struct ReportMeta {
    std::string root;
    std::string engine;
    std::string host;
    int64_t     scanned_unix = 0;
    double      elapsed_s = 0;
    // What the scan itself wants on the record: entries the engine refused to
    // list (counted, never silently dropped) and whether the tree was cut at
    // the walker's depth cap. Empty/false in every historical report, so
    // default output stays byte-identical.
    std::vector<std::string> warnings;
    uint64_t refused_entries = 0;
    bool     depth_capped = false;
    uint64_t denied_opens = 0; // Windows directory opens refused during this scan
    // Where the data was read when that is not the live volume, for example
    // "VSS snapshot {id} taken 2026-12-19 18:49:43". Empty for a normal scan.
    std::string source;
};

// ---------------------------------------------------------------------------
// Column model
// ---------------------------------------------------------------------------
// A report is a *selection*: which columns, how deep, how large, folders or
// files. ReportOptions carries that selection into every writer. A
// default-constructed ReportOptions means "exactly what Volundex 1.0 always
// emitted", so every existing caller keeps byte-identical output.
//
// Selectable column tokens, in the order they are emitted:
//
//   name    leaf name
//   size    logical bytes of the subtree
//   alloc   bytes on disk of the subtree
//   files   files in the subtree
//   dirs    directories in the subtree (excluding the row itself)
//   pct     share of the scan total, two decimals ("12.34")
//   mtime   last write, ISO 8601 UTC, empty when unknown
//   ext     lower-case suffix including the dot, "(none)" when there is none
//   owner   DOMAIN\user of the row's directory, empty when unresolvable
//   attrs   flag letters: D R H S C P L M (directory, reparse, hidden, system,
//           compressed, sparse, hardlink, NTFS metafile); absent flags are not
//           printed, so a plain file has an empty string
//   path    full path from the scan root
//   level   0-based depth below the root (the root itself is 0)
//   rellevel depth below the scan root this row belongs to: the same as level
//           on a single-root scan, and level-1 under a `(multi)` virtual root
//           so each named root starts at 0
//   optical logical size rounded up to the 2048-byte optical-media sector
//           (TreeSize's "Optical media size" column; pure function of size)
//   errors  read failures recorded against this directory by the walker
//   growth  signed byte delta against a baseline tree (parity row 44,
//           "Comparison mode with Growth / %Growth columns"); empty when no
//           baseline was supplied. Requires ReportOptions::baseline.
//   pctgrowth signed percentage change against the same baseline, two decimals
//           ("+12.50", "-3.00"), or "new" when the baseline has no such path
//           (or had size 0 and the current row is non-empty)
//   md5     content MD5 of a regular file, 32 lowercase hex; "-" for folders,
//           reparse points, cloud placeholders, unreadable files and once the
//           per-export hash budget is exhausted (parity rows 133/102)
//   sha256  content SHA-256, 64 lowercase hex, same guards/budget as md5
//   link    reparse-point target (junction/symlink) or .lnk shortcut target,
//           resolved on demand; "-" when the row is not a link or has no target
//   pathlen full path length in UTF-16 code units (the same measure the query
//           property pathlen uses; Windows MAX_PATH counts these)
//   created creation time ISO 8601 UTC, empty when the engine did not record
//           one (the walker leaves Node::ctime zero today)
//   compr   percent saved on disk, two decimals: (size-alloc)/size*100; "-"
//           when size is zero or no allocation figure exists; a fully sparse
//           file (alloc 0 with NF_SPARSE) reads 100.00
//   saved   bytes saved: size-alloc when positive, else 0; "-" when compr is
//           not derivable
//   acl     owner, group and DACL of the row as one SDDL string
//           (GetNamedSecurityInfoW + ConvertSecurityDescriptorToStringSecurity-
//           DescriptorW); files and folders alike, "-" on failure or past the
//           per-export ACL budget. Alias token: permissions.
//   hardlinks number of hard links to a regular file (GetFileInformationByHandle
//           nNumberOfLinks); "-" for folders, failures or past the budget
//   fileversion  VS_FIXEDFILEINFO file version of an .exe/.dll as
//           "a.b.c.d"; "-" for every other file or without a version resource
//   filedesc     version-resource FileDescription of an .exe/.dll; "-" otherwise
//   itemtype     Windows Property System System.ItemTypeText via IPropertyStore
//   cameramodel  Windows Property System System.Photo.CameraModel via
//           IPropertyStore; "-" when the property is absent or unreadable
//
// `type` (dir/file/hardlink) is deliberately NOT selectable. It only exists in
// the historical default column set, where it has to stay for byte-compatible
// output; asking for it is an unknown-column error like any other.
//
// A selection is emitted in the canonical order above, not in request order,
// so two requests for the same set always produce identical documents.
// ---------------------------------------------------------------------------
// Presentation options (parity row 194: title / units / sort /
// headers). One struct threaded into the writers that render free-form text:
// CSV, the fixed-width text writer and HTML honour every field; the
// structured and binary formats ignore what they cannot carry (see the
// per-format table above report_csv in src/report.cpp). Every default
// reproduces the historical output, so existing callers stay byte-identical.
// ---------------------------------------------------------------------------
enum class SizeUnit : uint8_t {
    Bytes,               // raw byte numbers, no suffix (historical output)
    Auto,                // human_bytes(): "1.5 MiB", unit chosen per value
    KiB, MiB, GiB, TiB,  // forced: one decimal plus that unit's suffix
};

enum class ReportSort : uint8_t {
    Scan,                // historical scan order (the default)
    Name, Size, Alloc, Files, Mtime,
};

struct ReportStyle {
    std::string title;   // empty = no title line above the table
    SizeUnit unit = SizeUnit::Bytes;
    ReportSort sort = ReportSort::Scan;
    bool descending = false;   // false = ascending
    bool is_default() const {
        return title.empty() && unit == SizeUnit::Bytes &&
               sort == ReportSort::Scan && !descending;
    }
};

// One size cell exactly as a writer prints it: Bytes -> "1234", Auto ->
// human_bytes(), KiB..TiB -> "4.9 KiB".
std::string report_format_bytes(uint64_t n, SizeUnit u);

struct ReportOptions {
    enum Elements { All = 0, Folders = 1, Files = 2 };

    // Empty = the writer's historical default column set (per format).
    std::vector<std::string> columns;
    // 0 = unlimited. N = keep rows whose level is <= N; the root is level 0.
    int depth = 0;
    // 0 = no minimum. Otherwise keep rows with size >= min_size bytes.
    uint64_t min_size = 0;
    Elements elements = All;
    // CSV/HTML/XLSX: suppress the header row. JSON, XML and PDF have no
    // header row and ignore it.
    bool no_headers = false;
    // Title / size unit / sort order (parity row 194); no_headers
    // above is the fourth option of that row.
    ReportStyle style;
    // Baseline tree for the growth / pctgrowth columns (parity row 44):
    // path -> logical size of the earlier scan. Null means no baseline, and
    // selecting a growth column then yields an empty cell (the CLI refuses the
    // combination up front instead of writing a misleading zero).
    std::shared_ptr<const std::unordered_map<std::string, uint64_t>> baseline;

    bool is_default() const {
        return columns.empty() && depth == 0 && min_size == 0 &&
               elements == All && !no_headers && !baseline && style.is_default();
    }
};

// ---------------------------------------------------------------------------
// Per-view list exports (parity rows 193/202): the Extensions,
// Owners, Ages, Top-files and Duplicates views rendered as a standalone table
// by any of the text / CSV / HTML writers. The aggregation is the existing one
// in report.cpp (by_extension / owner cache / by_age / largest_files /
// find_duplicates) - the writers re-render it, they never re-derive it.
// ---------------------------------------------------------------------------
enum class ReportView : uint8_t { Extensions, Owners, Ages, TopFiles, Duplicates, Depth };

struct ReportViewOptions {
    size_t limit = 25;          // rows (Ages: bucket cap; Duplicates: groups)
    uint64_t min_size = 1;      // Duplicates: group threshold in bytes
    DupBy dup_by = DupBy::size; // Duplicates key; size needs no file content
};

// Format-agnostic cell grid: headers, per-column numeric flag (right-aligned
// and unit-formatted by the writers) and one row of cell text each. Size
// values are already formatted with o.style's unit; o.style's sort has been
// applied to the rows where the view carries that column.
struct ReportTable {
    std::vector<std::string> headers;
    std::vector<bool> numeric;
    std::vector<std::vector<std::string>> rows;
};

// Human name of a per-view export, e.g. "Top files" (default title/description).
const char* report_view_name(ReportView v);

// Aggregated view as a cell grid. Throws nothing; an empty tree yields headers
// with no rows.
ReportTable report_view_table(const Tree& t, ReportView v, const ReportViewOptions& vo,
                              const ReportOptions& o);

// The full node table (same columns/selection/sort rules as the CSV writer)
// as a cell grid; this is what the fixed-width text writer renders.
ReportTable report_tree_table(const Tree& t, const ReportOptions& o);

// Standalone per-view documents; the TextOptions form lives in textreport.h.
std::string report_view_csv(const Tree& t, ReportView v, const ReportViewOptions& vo,
                            const ReportOptions& o);
std::string report_view_html(const Tree& t, const ReportMeta& m, ReportView v,
                             const ReportViewOptions& vo, const ReportOptions& o);

// Format-agnostic renderers for an already-built cell grid: the CLI's
// `--view files|folders` builds its table with report_tree_table() and feeds
// these, and the per-view writers above are thin wrappers over them. The
// writers honour o.style.title / no_headers exactly like the per-view forms.
std::string report_table_csv(const ReportTable& tb, const ReportOptions& o);
std::string report_table_json(const ReportTable& tb, const char* view,
                              const std::string& root, const ReportOptions& o);
std::string report_table_html(const ReportTable& tb, const ReportMeta& m,
                              const char* title, const ReportOptions& o);

// The allowed column tokens, in canonical emission order.
const std::vector<std::string>& report_columns();

// ---------------------------------------------------- detail column side data
// TreeSize-parity detail columns (parity rows 133 and 102) that
// need I/O at export time: content MD5/SHA-256 and a link/reparse target.
// One instance is created per writer call, caches per node id, and obeys a
// hard budget so a column export over a huge tree cannot run away:
//   bytes read for hashing: default 512 MiB, env VOLUNDEX_COLUMN_HASH_MB (0 = unlimited)
//   files hashed:           default 100000, env VOLUNDEX_COLUMN_HASH_CAP
//   link/reparse lookups:   default 4096 per export (fixed)
//   ACL lookups:            default 4096 per export (fixed)
//   hardlink lookups:       default 100000 per export (fixed)
//   version-resource reads: default 4096 per export (fixed)
//   Property System stores: default 4096 per export (fixed)
// Past a budget the affected cell reads "-" and hash_budget_exhausted() turns
// true; nothing is read past the limit. Directories, reparse points and cloud
// placeholders are never opened for hashing.
class ReportSideData {
public:
    explicit ReportSideData(const Tree& t);
    ~ReportSideData();
    ReportSideData(const ReportSideData&) = delete;
    ReportSideData& operator=(const ReportSideData&) = delete;

    const std::string& md5(uint32_t id);
    const std::string& sha256(uint32_t id);
    const std::string& link_target(uint32_t id);
    const std::string& acl(uint32_t id);
    const std::string& hardlinks(uint32_t id);
    const std::string& fileversion(uint32_t id);
    const std::string& filedesc(uint32_t id);
    const std::string& itemtype(uint32_t id);
    const std::string& cameramodel(uint32_t id);

    uint64_t bytes_read() const;
    size_t files_hashed() const;
    bool hash_budget_exhausted() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Path length in UTF-16 code units (same measure as query property pathlen).
uint32_t report_path_length(const Tree& t, uint32_t id);

// Compression figures from the already-captured logical/allocated pair.
// False when not derivable: logical size is zero, or allocated is zero without
// a sparse/compressed flag to explain it. A fully sparse/compressed file reads
// as 100 % saved.
bool report_compression_saved(const Node& n, uint64_t& saved, double& pct);

// Tree-wide compression summary: files flagged NF_COMPRESSED/NF_SPARSE, their
// logical and on-disk bytes, and the bytes saved. Used for the scan summary
// line and by the selftests.
struct CompressionSummary {
    uint64_t compressed_files = 0;
    uint64_t sparse_files = 0;
    uint64_t logical = 0;
    uint64_t alloc = 0;
    uint64_t saved = 0;
    bool any() const { return compressed_files != 0 || sparse_files != 0; }
    double pct_saved() const {
        return logical ? 100.0 * (double)saved / (double)logical : 0.0;
    }
};
CompressionSummary compression_summary(const Tree& t);
// One-line human summary; empty when no compressed/sparse file was seen.
std::string compression_summary_line(const CompressionSummary& s);

// Parse "name,size,owner" into opts.columns. Unknown token -> false and err
// names the token plus the allowed set. Empty input clears the selection (the
// default column set). Names are accepted case-insensitively.
bool report_set_columns(const std::string& csv, ReportOptions& opts, std::string& err);

// Single parser for both front ends, so the CLI flags and the HTTP query string
// can never drift apart. Every string may be empty ("not given"); depth is a
// non-negative integer and min_size accepts the usual K/M/G/T suffixes. The
// last three strings are the presentation options of parity row 194:
// title (any text, empty = none), size-unit (bytes|auto|KiB|MiB|GiB|TiB,
// case-insensitive, kB/MB/GB/TB accepted) and sort (name|size|alloc|files|
// mtime, optionally followed by asc|desc separated by space, colon, dash,
// underscore or comma, e.g. "size desc").
bool report_options_from_params(const std::string& columns, const std::string& depth,
                                const std::string& min_size, const std::string& elements,
                                bool no_headers, ReportOptions& opts, std::string& err,
                                const std::string& title = {}, const std::string& unit = {},
                                const std::string& sort = {});

// One-line human description of a selection, for the headers of the formats
// that carry prose (HTML, PDF, XML).
std::string report_scope_label(const ReportOptions& opts);

// Every writer takes the selection. The two-argument forms are the historical
// entry points and are exactly report_*(t, m, ReportOptions{}).
std::string report_csv(const Tree& t, const ReportMeta& m, const ReportOptions& o);
std::string report_json(const Tree& t, const ReportMeta& m, const ReportOptions& o);
std::string report_html(const Tree& t, const ReportMeta& m, const ReportOptions& o);

// Self-contained PDF 1.4, three A4 pages: overview + top folders, largest
// files, extension/age breakdown. Base-14 fonts, no compression. Columns and
// no_headers do not apply to a fixed layout; depth/min_size/elements do.
std::string report_pdf(const Tree& t, const ReportMeta& m, const ReportOptions& o);

// Store-only ZIP (.xlsx) with one worksheet: one row per selected node, inline
// strings. Caps the sheet at 200,000 data rows and notes the cap in the last
// row.
std::string report_xlsx(const Tree& t, const ReportMeta& m, const ReportOptions& o);

// Legacy Excel 97 binary workbook (BIFF8 in a CFB/OLE2 container), written
// from scratch: see src/xls.h. Numbers are NUMBER cells, strings go through
// the shared string table as LABELSST cells.
//
// Default (no XlsExportOptions): one flat worksheet named "Volundex" with the
// same column selection as the other tabular writers, capped at the BIFF8
// row limit of 65,536 rows (header + data + truncation note).
//
// With sheets requested, the workbook carries one sheet per requested view:
//   Summary = totals (root path, engine, host, scanned, elapsed, size,
//             allocated, files, folders),
//   Files   = one row per file (Name, Path, Size, Allocated, Modified),
//   Folders = one row per folder sorted by size (Name, Path, Size, Allocated,
//             Files, Folders, Share). With expandable=true the folder rows
//             switch to parent-before-child DFS order and each row carries
//             its directory depth as the BIFF8 outline level, so Excel and
//             Calc show collapsible +/- groups ("summary above").
// Sheet tokens are matched case-insensitively and used as the sheet names in
// canonical spelling (Summary/Files/Folders); unknown tokens are skipped.
// Sheet names are validated by xls_valid_sheet_name before the write.
//
// Append (x.append): NOT a true append. TreeSize's /APPENDTOFILES adds a
// sheet to an existing .xls; that needs a full CFB read-modify-write of the
// target file (parse the old FAT/miniFAT/directory, splice the Workbook
// stream, merge the old SST with the new sheet's strings, patch every
// BOUNDSHEET offset). Volundex instead treats --append as overwrite-with-
// sheet-select: the file is rewritten with the selected sheets. The flag is
// accepted and documented here so the CLI can pass it through without
// faking an append.
struct XlsExportOptions {
    std::vector<std::string> sheets;   // empty = one flat sheet
    bool expandable = false;           // outline groups on the Folders sheet
    bool append = false;               // accepted; overwrite-with-sheet-select
};

std::string report_xls(const Tree& t, const ReportMeta& m, const ReportOptions& o,
                       const XlsExportOptions& x);

// The historical three-argument entry point: one flat sheet, exactly the
// shape the export table in main.cpp consumes.
inline std::string report_xls(const Tree& t, const ReportMeta& m,
                              const ReportOptions& o) {
    return report_xls(t, m, o, XlsExportOptions{});
}
inline std::string report_xls(const Tree& t, const ReportMeta& m) {
    return report_xls(t, m, ReportOptions{});
}
// Sheets mode with default row selection.
inline std::string report_xls(const Tree& t, const ReportMeta& m,
                              const XlsExportOptions& x) {
    return report_xls(t, m, ReportOptions{}, x);
}

// Nested <volundex><meta/><root>... document, streamed into a string and cut at
// 12 folder levels with truncated="true" on the folders that were cut. Columns
// become attributes; no_headers does not apply.
std::string report_xml(const Tree& t, const ReportMeta& m, const ReportOptions& o);

// RTF 1.9 document (implementation in src/rtf.cpp, escaping in src/rtf.h):
// font/colour tables, a title paragraph honouring style.title (the HTML
// default heading when empty), a bold shaded header row with rules above and
// below (suppressed by no_headers, like CSV), one table row per selected node
// with right-aligned numeric cells and a footer totals line. Sizes follow
// style.unit, rows follow style.sort; no images and no merged cells.
std::string report_rtf(const Tree& t, const ReportMeta& m, const ReportOptions& o);

// Raster chart export (parity row 192): the squarified treemap of
// the root's children as an image, same layout and palette as the HTML
// report's SVG. BMP is uncompressed 24-bit; PNG uses stored deflate blocks
// with in-tree CRC32/adler32 - no dependency. JPEG and GIF are deliberately
// not implemented; callers must refuse them by name. width/height are clamped
// to 16..8192 pixels; anything else is refused with err, not guessed at.
// Tiles carry no text labels; the labelled charts are the SVG/HTML/PDF ones.
std::string chart_bmp(const Tree& t, int width, int height, std::string& err);
std::string chart_png(const Tree& t, int width, int height, std::string& err);

// Single-file SQLite 3 database, written from scratch (no SQLite dependency):
// one table `nodes(path TEXT, name TEXT, type TEXT, size INTEGER, alloc
// INTEGER, files INTEGER, dirs INTEGER, mtime INTEGER, depth INTEGER)` plus an
// index on size. That is exactly the schema a default export produces; a
// columns= selection builds the table from the selected tokens in canonical
// order instead (type is not selectable, and the level column is then spelled
// `level`, its canonical token). Rows honour depth/min_size/elements exactly
// like the CSV writer; mtime travels as unix seconds (NULL when unknown), not
// as ISO text, so SQL can compare it. no_headers does not apply.
std::string report_sqlite(const Tree& t, const ReportMeta& m, const ReportOptions& o);

inline std::string report_csv(const Tree& t, const ReportMeta& m) {
    return report_csv(t, m, ReportOptions{});
}
inline std::string report_json(const Tree& t, const ReportMeta& m) {
    return report_json(t, m, ReportOptions{});
}
inline std::string report_html(const Tree& t, const ReportMeta& m) {
    return report_html(t, m, ReportOptions{});
}
inline std::string report_pdf(const Tree& t, const ReportMeta& m) {
    return report_pdf(t, m, ReportOptions{});
}
inline std::string report_xlsx(const Tree& t, const ReportMeta& m) {
    return report_xlsx(t, m, ReportOptions{});
}
inline std::string report_xml(const Tree& t, const ReportMeta& m) {
    return report_xml(t, m, ReportOptions{});
}
inline std::string report_rtf(const Tree& t, const ReportMeta& m) {
    return report_rtf(t, m, ReportOptions{});
}

inline std::string report_sqlite(const Tree& t, const ReportMeta& m) {
    return report_sqlite(t, m, ReportOptions{});
}

// Builds a synthetic in-memory tree, runs all three writers above and appends
// "PASS name detail" / "FAIL name detail" lines to `report`. Returns false on
// any failure. Touches no files on disk.
bool report_selftest(std::string& report);

} // namespace volundex
