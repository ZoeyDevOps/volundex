// Volundex - legacy Excel 97 (BIFF8, .xls) writer: CFB container + Workbook stream
// SPDX-License-Identifier: Apache-2.0
// Layout provenance: record field layouts were taken from a reference
// workbook produced by xlwt (Python port of Spreadsheet::WriteExcel), whose
// output is known to open in Excel, and the result is re-parsed here and by
// xlrd (a strict independent BIFF8 reader) in xls_selftest. See xls.h for the
// user-visible contract.
//
// Workbook stream shape:
//   globals: BOF, CODEPAGE, DSF, WRITEACCESS, WINDOW1, TABID, 4 x FONT,
//            16 style XF + 2 cell XF (16 = normal, 17 = bold), BOUNDSHEET x N,
//            SST (+ CONTINUE records past the 8224-byte record limit), EOF
//   sheet:   BOF, WINDOW2, WSBOOL, COLINFO x N, DIMENSIONS,
//            per row: ROW then its NUMBER/LABELSST cells, EOF
//
// Container shape (CFB/OLE2, version 3, 512-byte sectors, 64-byte mini
// sectors): header, directory stream (1 sector: Root Entry + Workbook),
// Workbook stream either in the mini stream (< 4096 bytes, with miniFAT) or
// in regular sectors, then the miniFAT and the FAT itself. FAT sectors are
// listed in the header's DIFAT; more than 109 FAT sectors (about 7 MB of FAT
// - far past any export we emit) are refused rather than emitting a DIFAT
// chain this writer does not read back.
#include "xls.h"
#include "report.h"
#include "zip.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

namespace volundex {
namespace {

// ---------------------------------------------------------------- constants
constexpr uint16_t kRecBof        = 0x0809;
constexpr uint16_t kRecEof        = 0x000A;
constexpr uint16_t kRecCodepage   = 0x0042;
constexpr uint16_t kRecDsf        = 0x0161;
constexpr uint16_t kRecWriteAcc   = 0x005C;
constexpr uint16_t kRecWindow1    = 0x003D;
constexpr uint16_t kRecTabId      = 0x013D;
constexpr uint16_t kRecFont       = 0x0031;
constexpr uint16_t kRecXf         = 0x00E0;
constexpr uint16_t kRecBoundSheet = 0x0085;
constexpr uint16_t kRecSst        = 0x00FC;
constexpr uint16_t kRecContinue   = 0x003C;
constexpr uint16_t kRecLabelsst   = 0x00FD;
constexpr uint16_t kRecNumber     = 0x0203;
constexpr uint16_t kRecWindow2    = 0x023E;
constexpr uint16_t kRecWsbool     = 0x0081;
constexpr uint16_t kRecColinfo    = 0x007D;
constexpr uint16_t kRecDimensions = 0x0200;
constexpr uint16_t kRecRow        = 0x0208;

// BIFF8 workbook-globals BOF: vers 0x0600, dt, build 0x0DBB, year 0x07CC,
// history flags 0, lowest Excel version 0x0600 (16 bytes of data).
constexpr uint16_t kBiffBuild = 0x0DBB;
constexpr uint16_t kBiffYear  = 0x07CC;

constexpr uint32_t kSstPieceMax = 0x2020;   // 8224: BIFF record data cap

// CFB constants.
constexpr uint32_t kCfbSector      = 512;
constexpr uint32_t kCfbMiniSector  = 64;
constexpr uint32_t kCfbMiniCutoff  = 4096;
constexpr uint32_t kCfbFreeSect    = 0xFFFFFFFFu;
constexpr uint32_t kCfbEndOfChain  = 0xFFFFFFFEu;
constexpr uint32_t kCfbFatSect     = 0xFFFFFFFDu;
constexpr uint32_t kCfbNoStream    = 0xFFFFFFFFu;
constexpr uint32_t kCfbMaxFatSects = 109;   // header DIFAT capacity

// ------------------------------------------------------------------ little-endian put
void put16(std::string& o, uint16_t v) {
    o.push_back((char)(v & 0xFFu));
    o.push_back((char)((v >> 8) & 0xFFu));
}

void put32(std::string& o, uint32_t v) {
    o.push_back((char)(v & 0xFFu));
    o.push_back((char)((v >> 8) & 0xFFu));
    o.push_back((char)((v >> 16) & 0xFFu));
    o.push_back((char)((v >> 24) & 0xFFu));
}

void put64(std::string& o, uint64_t v) {
    for (int i = 0; i < 4; ++i) {
        put16(o, (uint16_t)(v & 0xFFFFu));
        v >>= 16;
    }
}

void put_double(std::string& o, double d) {
    uint64_t bits = 0;
    static_assert(sizeof bits == sizeof d, "64-bit double required");
    std::memcpy(&bits, &d, sizeof bits);
    put64(o, bits);
}

void rec(std::string& o, uint16_t id, const std::string& data) {
    // Every record except SST/CONTINUE is far below the 8224-byte data cap;
    // the SST is the one record the caller splits itself.
    put16(o, id);
    put16(o, (uint16_t)data.size());
    o += data;
}

// ------------------------------------------------------------ BIFF8 strings
// UTF-8 input; BIFF8 storage is either "compressed" (all code points fit in
// one byte each, stored as their low byte, flag 0) or UTF-16LE (flag 1).
// Mirrors xlwt's upack1/upack2, including the character-count semantics (the
// count is in characters for both encodings).
bool utf8_to_biff_chars(const std::string& utf8, std::string& out8, std::string& out16,
                        uint32_t& chars, bool& wide) {
    // Decode UTF-8 to code points first: a Latin-1 code point travels as one
    // compressed byte, everything above goes as UTF-16.
    out8.clear();
    out16.clear();
    chars = 0;
    wide = false;
    std::vector<uint32_t> cps;
    cps.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char c = (unsigned char)utf8[i];
        uint32_t cp = 0;
        size_t len = 0;
        if (c < 0x80) { cp = c; len = 1; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | ((unsigned char)utf8[i + 1] & 0x3Fu);
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((uint32_t)(c & 0x0Fu) << 12) |
                 (((uint32_t)(unsigned char)utf8[i + 1] & 0x3Fu) << 6) |
                 ((unsigned char)utf8[i + 2] & 0x3Fu);
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < utf8.size()) {
            cp = ((uint32_t)(c & 0x07u) << 18) |
                 (((uint32_t)(unsigned char)utf8[i + 1] & 0x3Fu) << 12) |
                 (((uint32_t)(unsigned char)utf8[i + 2] & 0x3Fu) << 6) |
                 ((unsigned char)utf8[i + 3] & 0x3Fu);
            len = 4;
        } else {
            return false;   // malformed UTF-8
        }
        cps.push_back(cp);
        chars = (uint32_t)cps.size();
        i += len;
    }
    wide = false;
    for (uint32_t cp : cps) {
        if (cp > 0xFF) { wide = true; break; }
    }
    if (!wide) {
        out8.reserve(cps.size());
        for (uint32_t cp : cps) out8.push_back((char)(cp & 0xFFu));
    } else {
        out16.reserve(cps.size() * 2);
        for (uint32_t cp : cps) {
            if (cp < 0x10000) {
                out16.push_back((char)(cp & 0xFFu));
                out16.push_back((char)((cp >> 8) & 0xFFu));
            } else {
                // Surrogate pair: BIFF8 strings count UTF-16 code units.
                const uint32_t v = cp - 0x10000u;
                const uint32_t hi = 0xD800u + (v >> 10);
                const uint32_t lo = 0xDC00u + (v & 0x3FFu);
                out16.push_back((char)(hi & 0xFFu));
                out16.push_back((char)((hi >> 8) & 0xFFu));
                out16.push_back((char)(lo & 0xFFu));
                out16.push_back((char)((lo >> 8) & 0xFFu));
                chars++;   // one extra code unit for the second surrogate
            }
        }
    }
    return true;
}

// 8-bit-length string header (BOUNDSHEET / FONT names): cch byte, flags byte,
// then characters.
void put_biff_name(std::string& o, const std::string& utf8) {
    std::string s8, s16;
    uint32_t chars = 0;
    bool wide = false;
    utf8_to_biff_chars(utf8, s8, s16, chars, wide);
    if (chars > 255) return;   // caller validates; guard anyway
    o.push_back((char)(chars & 0xFFu));
    o.push_back(wide ? '\x01' : '\x00');
    o += wide ? s16 : s8;
}

// --------------------------------------------------------------- SST builder
// Shared string table with dedup and xlwt-style CONTINUE records: a record
// holds at most kSstPieceMax bytes of data; when a string's characters cross
// a piece boundary, the piece is closed and the next one starts with the
// single compression-flag byte re-emitted, then the remaining characters.
class Sst {
public:
    // Interns a string, returns its SST index, and remembers one occurrence.
    uint32_t intern(const std::string& utf8) {
        occurrences_++;
        auto it = ids_.find(utf8);
        if (it != ids_.end()) return it->second;
        const uint32_t id = (uint32_t)ids_.size();
        ids_.emplace(utf8, id);
        return id;
    }

    uint32_t lookup(const std::string& utf8) const { return ids_.at(utf8); }

    // Serializes the record. Requires every intern() call to have happened.
    void serialize(std::string& o) const {
        // Unique strings in index order.
        std::vector<std::pair<uint32_t, const std::string*>> ordered;
        ordered.reserve(ids_.size());
        for (const auto& kv : ids_) ordered.emplace_back(kv.second, &kv.first);
        std::sort(ordered.begin(), ordered.end());

        std::vector<std::string> pieces;   // full pieces, in order
        std::string cur;                   // piece being filled
        put32(cur, 0);                     // cstTotal, patched at emit
        put32(cur, 0);                     // cstUnique, patched at emit
        auto close_piece = [&pieces, &cur]() {
            pieces.push_back(std::move(cur));
            cur.clear();
        };

        for (const auto& kv : ordered) {
            std::string s8, s16;
            uint32_t chars = 0;
            bool wide = false;
            utf8_to_biff_chars(*kv.second, s8, s16, chars, wide);
            const char flag = wide ? '\x01' : '\x00';
            // Header atom: cch (2), flags (1). A piece boundary *between*
            // strings starts a fresh string header - the bare compression
            // flag byte is only re-emitted when a string's characters split
            // across pieces (below), which is what Excel and xlrd expect.
            std::string atom;
            put16(atom, (uint16_t)(chars & 0xFFFFu));
            atom.push_back(flag);
            if (kSstPieceMax - cur.size() < atom.size()) {
                close_piece();
            }
            cur += atom;
            const std::string& body = wide ? s16 : s8;
            size_t at = 0;
            while (at < body.size()) {
                size_t room = kSstPieceMax - cur.size();
                if (room == 0) {
                    close_piece();
                    cur.push_back(flag);
                    room = kSstPieceMax - cur.size();
                }
                // Keep 16-bit character halves together.
                if (wide && (room & 1u)) room -= 1;
                const size_t take = std::min(room, body.size() - at);
                cur.append(body, at, take);
                at += take;
                if (at < body.size()) {
                    close_piece();
                    cur.push_back(flag);
                }
            }
        }
        pieces.push_back(std::move(cur));

        // The first piece carries the counts.
        std::string& first = pieces.front();
        if (first.size() >= 8) {
            for (int b = 0; b < 4; ++b) {
                first[(size_t)b] = (char)((occurrences_ >> (8 * b)) & 0xFFu);
                first[4 + (size_t)b] = (char)(((uint64_t)ids_.size() >> (8 * b)) & 0xFFu);
            }
        }
        rec(o, kRecSst, pieces.front());
        for (size_t p = 1; p < pieces.size(); ++p) rec(o, kRecContinue, pieces[p]);
    }

    uint32_t unique() const { return (uint32_t)ids_.size(); }
    uint64_t occurrences() const { return occurrences_; }

private:
    std::unordered_map<std::string, uint32_t> ids_;
    uint64_t occurrences_ = 0;
};

// ------------------------------------------------------------ BIFF8 records
std::string biff_bof(uint16_t dt) {
    std::string d;
    put16(d, 0x0600);          // BIFF8 version
    put16(d, dt);              // workbook globals = 0x0005, worksheet = 0x0010
    put16(d, kBiffBuild);
    put16(d, kBiffYear);
    put32(d, 0);               // file history flags
    put32(d, 0x00000600);      // lowest Excel version that wrote the file
    return d;
}

std::string biff_font(bool bold) {
    std::string d;
    put16(d, 200);             // height in twips = 10 pt
    put16(d, 0);               // option flags
    put16(d, 0x7FFF);          // automatic colour
    put16(d, bold ? 700 : 400);
    put16(d, 0);               // escapement
    d.push_back('\x00');       // underline: none
    d.push_back('\x00');       // family: unknown
    d.push_back('\x01');       // charset: system default
    d.push_back('\x00');       // reserved
    put_biff_name(d, "Arial");
    return d;
}

// One 20-byte XF record. Style XFs (the 16 Excel-default ones, unused by our
// cells but expected by the reader) carry the 0xFFF5 protection word and the
// 0xF4 "attributes used" mask; cell XFs use 0x0001 / 0xF8.
std::string biff_xf(uint16_t font_index, bool style) {
    std::string d;
    put16(d, font_index);
    put16(d, 0);                             // ifmt: General
    put16(d, style ? 0xFFF5u : 0x0001u);     // protection word
    d.push_back('\x20');                     // vertical bottom, horizontal general
    d.push_back('\x00');                     // rotation
    d.push_back('\x00');                     // indent/merge/text direction
    d.push_back(style ? '\xF4' : '\xF8');    // attributes used
    put32(d, 0);                             // border line styles + colours
    put32(d, 0);                             // more borders + pattern
    put16(d, 0x20C0);                        // pattern foreground 0x40, back 0x41
    return d;
}

std::string biff_window1(size_t sheet_count) {
    std::string d;
    put16(d, 0x01E0);          // window x
    put16(d, 0x005A);          // window y
    put16(d, 0x3FCF);          // width
    put16(d, 0x2A4E);          // height
    put16(d, 0x0038);          // option flags
    put16(d, 0);               // selected tab
    put16(d, 0);               // first displayed tab
    put16(d, (uint16_t)(sheet_count ? 1 : 0));   // number of selected tabs
    put16(d, 0x0258);          // tab width ratio
    return d;
}

std::string biff_tabid(size_t sheet_count) {
    std::string d;
    for (size_t i = 0; i < sheet_count; ++i) put16(d, (uint16_t)(i + 1));
    return d;
}

std::string biff_window2(bool active, bool outline) {
    std::string d;
    // grbit 0x02B6/0x00B6: formula bar off, gridlines on, headings off,
    // zero values on, plus the "selected" bit for the active sheet. The
    // fRowSummaryBelow bit lives in WSBOOL, not here.
    (void)outline;
    put16(d, active ? 0x02B6u : 0x00B6u);
    put16(d, 0);               // first displayed row
    put16(d, 0);               // first displayed column
    put16(d, 0x0040);          // automatic header colour
    for (int i = 0; i < 5; ++i) put16(d, 0);   // panes/zoom/reserved
    return d;
}

std::string biff_wsbool(bool outline) {
    std::string d;
    // Word 1: fShowAutoBreaks (bit 0), show row outline symbols (bit 10),
    // show column outline symbols (bit 11). fRowSummaryBelow (bit 6) stays
    // clear, so Excel shows the +/- button on the parent row ("summary
    // above"), which is what a folder tree wants.
    (void)outline;
    put16(d, 0x0C01);
    return d;
}

std::string biff_colinfo(uint16_t col, uint16_t width_chars) {
    std::string d;
    put16(d, col);             // first column covered
    put16(d, col);             // last column covered
    put16(d, (uint16_t)(width_chars * 256));   // width in 1/256 character
    put16(d, 16);              // XF for the column
    put16(d, 0);               // option flags: hidden off, width custom
    put16(d, 0);               // reserved
    return d;
}

std::string biff_dimensions(uint32_t rows, uint16_t cols) {
    std::string d;
    put32(d, 0);               // first row
    put32(d, rows);            // last row + 1
    put16(d, 0);               // first column
    put16(d, cols);            // last column + 1
    put16(d, 0);               // reserved
    return d;
}

std::string biff_row(uint32_t r, uint16_t col_mic, uint16_t col_mac, uint8_t outline,
                     uint16_t xf) {
    std::string d;
    put16(d, (uint16_t)r);
    put16(d, col_mic);
    put16(d, (uint16_t)(col_mac + 1));
    put16(d, 0x00FF);          // height: 255 twips, not marked custom
    put16(d, 0);               // irwMac
    put16(d, 0);               // reserved
    // grbit word: outline level in bits 0-2 (xlwt/Spreadsheet::WriteExcel
    // encoding), bit 7 "row has a default XF", bit 8 always set, and the
    // row's default XF rides in the following 2 bytes as bits 16-27 of the
    // packed 32-bit option word.
    put32(d, (uint32_t)(outline & 0x07u) | 0x0080u | 0x0100u |
                 ((uint32_t)(xf & 0x0FFFu) << 16));
    return d;
}

std::string biff_labelsst(uint32_t r, uint16_t c, uint16_t xf, uint32_t isst) {
    std::string d;
    put16(d, (uint16_t)r);
    put16(d, c);
    put16(d, xf);
    put32(d, isst);
    return d;
}

std::string biff_number(uint32_t r, uint16_t c, uint16_t xf, double v) {
    std::string d;
    put16(d, (uint16_t)r);
    put16(d, c);
    put16(d, xf);
    put_double(d, v);
    return d;
}

std::string biff_writeaccess() {
    std::string d(112, ' ');
    const char who[] = "Volundex";
    std::memcpy(d.data(), who, sizeof who - 1);
    return d;
}

// --------------------------------------------------------- Workbook stream
// Per-sheet BOF offsets are only known after the globals are assembled, so
// the globals are built in three pieces (before the BOUNDSHEETs, the
// BOUNDSHEETs themselves, after them) exactly like xlwt does.
std::string build_workbook_stream(const std::vector<XlsSheet>& sheets, Sst& sst,
                                  std::vector<uint32_t>& cells_per_sheet,
                                  std::vector<uint32_t>& rows_per_sheet) {
    // Pass 1: intern every string so the SST is complete before serializing.
    struct SheetPlan {
        size_t ncols = 0;
        size_t nrows = 0;      // rows that carry at least one cell
    };
    std::vector<SheetPlan> plans(sheets.size());
    for (size_t s = 0; s < sheets.size(); ++s) {
        const XlsSheet& sh = sheets[s];
        plans[s].ncols = sh.columns.empty() ? 0 : std::min(sh.columns.size(), kXlsMaxCols);
        size_t used_rows = 0;
        for (const XlsRow& row : sh.rows) {
            if (!row.cells.empty()) ++used_rows;
        }
        plans[s].nrows = used_rows;
        for (const XlsRow& row : sh.rows) {
            for (size_t c = 0; c < row.cells.size() && c < kXlsMaxCols; ++c) {
                if (row.cells[c].kind == XlsCell::Text) sst.intern(row.cells[c].text);
            }
        }
    }

    // Pass 2: assemble.
    std::string before, boundsheets, after;

    rec(before, kRecBof, biff_bof(0x0005));
    {
        std::string d;
        put16(d, 0x04B0); rec(before, kRecCodepage, d);   // 1200 = UTF-16 capable
        put16(d, 0); rec(before, kRecDsf, d);             // single-stream file
        rec(before, kRecWriteAcc, biff_writeaccess());
        rec(before, kRecWindow1, biff_window1(sheets.size()));
        rec(before, kRecTabId, biff_tabid(sheets.size()));
    }
    for (int f = 0; f < 4; ++f) rec(before, kRecFont, biff_font(f == 1));
    for (int x = 0; x < 16; ++x) rec(before, kRecXf, biff_xf(0, true));
    rec(before, kRecXf, biff_xf(0, false));   // XF16: normal cell
    rec(before, kRecXf, biff_xf(1, false));   // XF17: bold cell

    sst.serialize(after);
    {
        std::string d; rec(after, kRecEof, d);
    }

    // Pass 3: sheet substreams, then the BOUNDSHEET records can be placed.
    std::vector<std::string> sheet_data(sheets.size());
    for (size_t s = 0; s < sheets.size(); ++s) {
        const XlsSheet& sh = sheets[s];
        std::string& o = sheet_data[s];
        rec(o, kRecBof, biff_bof(0x0010));
        rec(o, kRecWindow2, biff_window2(s == 0, sh.outline));
        rec(o, kRecWsbool, biff_wsbool(sh.outline));
        for (size_t c = 0; c < plans[s].ncols; ++c) {
            rec(o, kRecColinfo, biff_colinfo((uint16_t)c, sh.columns[c].width_chars));
        }
        uint32_t last_row = 0;
        uint16_t used_cols = plans[s].ncols ? (uint16_t)plans[s].ncols : 0;
        // DIMENSIONS needs the final extents, so it is emitted after the
        // rows are staged into a temporary buffer.
        std::string rows_buf;
        uint32_t row_index = 0;
        for (const XlsRow& row : sh.rows) {
            if (row.cells.empty()) continue;
            uint16_t col_mic = 0xFFFFu, col_mac = 0;
            for (size_t c = 0; c < row.cells.size() && c < kXlsMaxCols; ++c) {
                col_mic = (uint16_t)std::min<size_t>(col_mic, c);
                col_mac = (uint16_t)std::max<size_t>(col_mac, c);
            }
            rec(rows_buf, kRecRow,
                biff_row(row_index, col_mic, col_mac, row.outline,
                         row.bold ? 17 : 16));
            for (size_t c = 0; c < row.cells.size() && c < kXlsMaxCols; ++c) {
                const XlsCell& cell = row.cells[c];
                if (cell.kind == XlsCell::Text) {
                    rec(rows_buf, kRecLabelsst,
                        biff_labelsst(row_index, (uint16_t)c, row.bold ? 17 : 16,
                                      sst.lookup(cell.text)));
                } else {
                    rec(rows_buf, kRecNumber,
                        biff_number(row_index, (uint16_t)c, row.bold ? 17 : 16,
                                    cell.number));
                }
            }
            last_row = row_index;
            ++row_index;
        }
        rec(o, kRecDimensions, biff_dimensions(row_index, used_cols));
        o += rows_buf;
        {
            std::string d; rec(o, kRecEof, d);
        }
        cells_per_sheet[s] = 0;
        rows_per_sheet[s] = row_index;
        (void)last_row;
    }

    // BOUNDSHEET offsets: every sheet's BOF sits after globals-before, ALL
    // BOUNDSHEET records and globals-after, then past the whole previous
    // sheets' substreams (the sheets come last in the stream).
    boundsheets.clear();
    std::vector<uint32_t> positions(sheets.size(), 0);
    {
        size_t bs_total = 0;
        std::vector<std::string> records(sheets.size());
        for (size_t s = 0; s < sheets.size(); ++s) {
            std::string d;
            d.resize(4, '\x00');           // lbPlyPos, patched below
            d.push_back('\x00');           // visible
            d.push_back('\x00');           // worksheet
            put_biff_name(d, sheets[s].name);
            records[s] = d;
            bs_total += 4 + d.size();
        }
        uint32_t pos = (uint32_t)(before.size() + bs_total + after.size());
        for (size_t s = 0; s < sheets.size(); ++s) {
            positions[s] = pos;
            std::string& d = records[s];
            d[0] = (char)(pos & 0xFFu);
            d[1] = (char)((pos >> 8) & 0xFFu);
            d[2] = (char)((pos >> 16) & 0xFFu);
            d[3] = (char)((pos >> 24) & 0xFFu);
            rec(boundsheets, kRecBoundSheet, d);
            pos += (uint32_t)sheet_data[s].size();
        }
    }

    std::string out;
    out.reserve(before.size() + boundsheets.size() + after.size() + 512);
    out += before;
    out += boundsheets;
    out += after;
    for (const std::string& sd : sheet_data) out += sd;
    return out;
}

// ------------------------------------------------------------- CFB container
// (helper used by cfb_dir_entry below; defined first)
void put64_at(std::string& e, size_t off, uint64_t v) {
    for (size_t i = 0; i < 8; ++i) e[off + i] = (char)((v >> (8 * i)) & 0xFFu);
}

// Name is stored UTF-16LE with a terminating null; the length field counts
// those bytes including the null.
void cfb_dir_entry(std::string& dir, const char* utf8_name, uint8_t type, uint32_t left,
                   uint32_t right, uint32_t child, uint32_t start, uint64_t size) {
    std::string name16;
    for (const char* p = utf8_name; *p; ++p) {
        name16.push_back(*p);
        name16.push_back('\x00');
    }
    name16.push_back('\x00');
    name16.push_back('\x00');
    std::string e(128, '\x00');
    if (name16.size() <= 64) {
        std::memcpy(e.data(), name16.data(), name16.size());
        // name length (bytes incl. null) at offset 64
        e[64] = (char)(name16.size() & 0xFFu);
        e[65] = (char)((name16.size() >> 8) & 0xFFu);
    }
    e[66] = (char)type;
    e[67] = '\x01';                    // colour: black
    auto w32 = [&](size_t off, uint32_t v) {
        e[off] = (char)(v & 0xFFu);
        e[off + 1] = (char)((v >> 8) & 0xFFu);
        e[off + 2] = (char)((v >> 16) & 0xFFu);
        e[off + 3] = (char)((v >> 24) & 0xFFu);
    };
    w32(68, left);
    w32(72, right);
    w32(76, child);
    w32(96, 0);                        // state bits
    w32(116, start);                   // start sector (or mini-sector index)
    put64_at(e, 120, size);            // stream size
    dir += e;
}

std::string build_cfb(const std::string& wbstream, std::string& err) {
    const bool wb_in_mini = wbstream.size() < kCfbMiniCutoff;

    // ---- directory stream: Root Entry + Workbook, padded to whole sectors.
    std::string dir;
    cfb_dir_entry(dir, "Root Entry", 5, kCfbNoStream, kCfbNoStream,
                  1,                       // child = Workbook entry
                  0, 0);                   // start/size patched below
    cfb_dir_entry(dir, "Workbook", 2, kCfbNoStream, kCfbNoStream, kCfbNoStream,
                  0, 0);
    const size_t n_dir_sectors = (dir.size() + kCfbSector - 1) / kCfbSector;
    dir.resize(n_dir_sectors * kCfbSector, '\x00');

    // ---- sector layout
    const size_t wb_pad = wb_in_mini
                              ? ((wbstream.size() + kCfbMiniSector - 1) / kCfbMiniSector) *
                                    kCfbMiniSector
                              : wbstream.size();
    size_t dir_start = 0;
    size_t wb_start = 0, n_wb_sectors = 0;
    size_t mini_start = 0, n_mini_sectors = 0;
    size_t minifat_start = 0, n_minifat_sectors = 0;
    size_t fat_start = 0, n_fat_sectors = 0;

    if (wb_in_mini) {
        n_mini_sectors = (wb_pad + kCfbSector - 1) / kCfbSector;
        const size_t minifat_entries = wb_pad / kCfbMiniSector;
        n_minifat_sectors = (minifat_entries + 127) / 128;
        mini_start = n_dir_sectors;
        minifat_start = mini_start + n_mini_sectors;
        fat_start = minifat_start + n_minifat_sectors;
    } else {
        n_wb_sectors = (wb_pad + kCfbSector - 1) / kCfbSector;
        wb_start = n_dir_sectors;
        mini_start = wb_start + n_wb_sectors;
        minifat_start = mini_start;      // no mini stream
        fat_start = minifat_start;
    }

    // FAT sector count: must be large enough that the FAT sectors (which
    // come after everything else) still cover themselves. Fixed point.
    n_fat_sectors = (fat_start + 127) / 128;
    while (fat_start + n_fat_sectors > 128 * n_fat_sectors) ++n_fat_sectors;
    if (n_fat_sectors > kCfbMaxFatSects) {
        err = "xls: workbook too large for the simple CFB container (more than "
              "109 FAT sectors); split the export";
        return {};
    }
    const size_t total_sectors = fat_start + n_fat_sectors;

    // ---- FAT
    std::vector<uint32_t> fat(total_sectors, kCfbFreeSect);
    auto chain = [&](size_t start, size_t count) {
        for (size_t i = 0; i + 1 < count; ++i) fat[start + i] = (uint32_t)(start + i + 1);
        if (count > 0) fat[start + count - 1] = kCfbEndOfChain;
    };
    chain(dir_start, n_dir_sectors);
    if (wb_in_mini) {
        chain(mini_start, n_mini_sectors);
        chain(minifat_start, n_minifat_sectors);   // miniFAT sectors chain via FAT
        for (size_t f = 0; f < n_fat_sectors; ++f) fat[fat_start + f] = kCfbFatSect;
    } else {
        chain(wb_start, n_wb_sectors);
        for (size_t f = 0; f < n_fat_sectors; ++f) fat[fat_start + f] = kCfbFatSect;
    }

    // ---- header
    std::string out;
    out.reserve((total_sectors + 1) * kCfbSector);
    {
        static const unsigned char magic[8] = {0xD0, 0xCF, 0x11, 0xE0,
                                               0xA1, 0xB1, 0x1A, 0xE1};
        out.append((const char*)magic, 8);
        out.append(16, '\x00');            // CLSID
        put16(out, 0x003E);                // minor version
        put16(out, 0x0003);                // major version (512-byte sectors)
        put16(out, 0xFFFE);                // little endian
        put16(out, 0x0009);                // sector shift
        put16(out, 0x0006);                // mini sector shift
        put16(out, 0);                     // reserved
        put32(out, 0);                     // reserved
        put32(out, 0);                     // number of directory sectors (0 in v3)
        put32(out, (uint32_t)n_fat_sectors);
        put32(out, (uint32_t)dir_start);
        put32(out, 0);                     // transaction signature
        put32(out, kCfbMiniCutoff);
        put32(out, wb_in_mini ? (uint32_t)minifat_start : (uint32_t)kCfbEndOfChain);
        put32(out, wb_in_mini ? (uint32_t)n_minifat_sectors : 0);
        put32(out, kCfbEndOfChain);        // first DIFAT chain sector (unused)
        put32(out, 0);                     // number of DIFAT sectors
        for (size_t f = 0; f < 109; ++f) {
            put32(out, f < n_fat_sectors ? (uint32_t)(fat_start + f) : kCfbFreeSect);
        }
        out.resize(kCfbSector, '\x00');
    }

    // ---- sectors in numeric order
    out += dir;
    if (!wb_in_mini) {
        out += wbstream;
        out.resize((wb_start + n_wb_sectors) * kCfbSector + kCfbSector, '\x00');
    }
    if (wb_in_mini) {
        std::string mini = wbstream;
        mini.resize(wb_pad, '\x00');
        out += mini;
        out.resize((mini_start + n_mini_sectors) * kCfbSector + kCfbSector, '\x00');
        // miniFAT
        std::vector<uint32_t> minifat(wb_pad / kCfbMiniSector, kCfbFreeSect);
        for (size_t i = 0; i + 1 < minifat.size(); ++i) minifat[i] = (uint32_t)(i + 1);
        if (!minifat.empty()) minifat.back() = kCfbEndOfChain;
        std::string mf;
        mf.reserve(minifat.size() * 4 + 8);
        for (uint32_t v : minifat) put32(mf, v);
        mf.resize(n_minifat_sectors * kCfbSector, '\x00');
        out += mf;
    }
    for (uint32_t v : fat) put32(out, v);
    out.resize((total_sectors + 1) * kCfbSector, '\x00');

    // ---- directory entries: now that all starts are known, patch them.
    const size_t root_off = kCfbSector + 0 * 128;
    const size_t wb_off = kCfbSector + 1 * 128;
    if (wb_in_mini) {
        // Root Entry holds the mini stream (regular sectors), Workbook is
        // addressed in mini-sector units inside it.
        put64_at(out, root_off + 116, (uint64_t)mini_start);
        put64_at(out, root_off + 120, wb_pad);
        put64_at(out, wb_off + 116, 0);   // mini sector 0
        put64_at(out, wb_off + 120, wbstream.size());
    } else {
        put64_at(out, root_off + 116, (uint64_t)kCfbEndOfChain);
        put64_at(out, root_off + 120, 0);
        put64_at(out, wb_off + 116, (uint64_t)wb_start);
        put64_at(out, wb_off + 120, wbstream.size());
    }
    return out;
}

// ---------------------------------------------------------- name validation
bool is_illegal_sheet_char(char c) {
    switch (c) {
        case '[': case ']': case ':': case '*': case '?': case '/': case '\\':
            return true;
        default:
            return false;
    }
}

} // namespace

bool xls_valid_sheet_name(const std::string& name, std::string& err) {
    if (name.empty()) {
        err = "xls: sheet name must not be empty";
        return false;
    }
    // Count UTF-8 code points, not bytes.
    size_t chars = 0;
    for (size_t i = 0; i < name.size();) {
        const unsigned char c = (unsigned char)name[i];
        const size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2
                           : (c & 0xF0) == 0xE0 ? 3
                           : (c & 0xF8) == 0xF0 ? 4 : 1;
        i += len;
        ++chars;
        if (chars > 31) {
            err = "xls: sheet name must be at most 31 characters (Excel limit)";
            return false;
        }
    }
    for (char c : name) {
        if (is_illegal_sheet_char(c)) {
            err = "xls: sheet name must not contain [] : * ? / \\ (got \"" + name + "\")";
            return false;
        }
    }
    if (name.front() == '\'' || name.back() == '\'') {
        err = "xls: sheet name must not start or end with an apostrophe";
        return false;
    }
    std::string lower;
    lower.reserve(name.size());
    for (char c : name) lower.push_back((char)tolower((unsigned char)c));
    if (lower == "history") {
        err = "xls: \"History\" is a reserved sheet name in Excel";
        return false;
    }
    return true;
}

std::string xls_write(const std::vector<XlsSheet>& sheets, std::string& err) {
    err.clear();
    if (sheets.empty()) {
        err = "xls: no sheets given";
        return {};
    }
    for (size_t i = 0; i < sheets.size(); ++i) {
        const XlsSheet& sh = sheets[i];
        std::string nerr;
        if (!xls_valid_sheet_name(sh.name, nerr)) {
            err = nerr;
            return {};
        }
        for (size_t j = 0; j < i; ++j) {
            if (sheets[j].name.size() == sh.name.size()) {
                bool same = true;
                for (size_t k = 0; k < sh.name.size(); ++k) {
                    if (tolower((unsigned char)sh.name[k]) !=
                        tolower((unsigned char)sheets[j].name[k])) {
                        same = false;
                        break;
                    }
                }
                if (same) {
                    err = "xls: duplicate sheet name \"" + sh.name + "\"";
                    return {};
                }
            }
        }
        if (sh.rows.size() > kXlsMaxRows) {
            err = "xls: sheet \"" + sh.name + "\" has " + std::to_string(sh.rows.size()) +
                  " rows; BIFF8 supports at most 65536";
            return {};
        }
        for (const XlsRow& row : sh.rows) {
            if (row.cells.size() > kXlsMaxCols) {
                err = "xls: sheet \"" + sh.name + "\" has a row with " +
                      std::to_string(row.cells.size()) +
                      " cells; BIFF8 supports at most 256 columns";
                return {};
            }
            if (row.outline > kXlsMaxOutline) {
                err = "xls: sheet \"" + sh.name + "\" has an outline level above 7";
                return {};
            }
            for (const XlsCell& cell : row.cells) {
                if (cell.kind == XlsCell::Text && cell.text.size() > kXlsMaxStringChars) {
                    err = "xls: sheet \"" + sh.name + "\" carries a string longer than "
                          "32767 characters";
                    return {};
                }
            }
        }
    }

    Sst sst;
    std::vector<uint32_t> cells_per_sheet(sheets.size(), 0);
    std::vector<uint32_t> rows_per_sheet(sheets.size(), 0);
    const std::string wbstream = build_workbook_stream(sheets, sst, cells_per_sheet,
                                                       rows_per_sheet);
    return build_cfb(wbstream, err);
}

// ===========================================================================
// Self-test: build a workbook, then parse it back through the container and
// the record stream. No files touched.
// ===========================================================================
namespace {

bool xst_check(bool ok, std::string& rep, const char* name, const std::string& detail) {
    rep += ok ? "PASS " : "FAIL ";
    rep += name;
    rep.push_back(' ');
    rep += detail;
    rep.push_back('\n');
    return ok;
}

uint32_t xr16(const std::string& s, size_t o) {
    return (uint32_t)(unsigned char)s[o] | ((uint32_t)(unsigned char)s[o + 1] << 8);
}

uint32_t xr32(const std::string& s, size_t o) {
    return (uint32_t)(unsigned char)s[o] | ((uint32_t)(unsigned char)s[o + 1] << 8) |
           ((uint32_t)(unsigned char)s[o + 2] << 16) |
           ((uint32_t)(unsigned char)s[o + 3] << 24);
}

// BIFF string decode (compressed or UTF-16LE) back to UTF-8.
// BOUNDSHEET names carry a one-byte length, every other string a two-byte one.
bool biff_decode(const std::string& data, size_t off, std::string& out, size_t& consumed,
                 bool short_count = false) {
    const size_t head = short_count ? 2 : 3;
    if (off + head > data.size()) return false;
    const uint16_t cch = short_count ? (uint16_t)(unsigned char)data[off]
                                     : (uint16_t)(xr16(data, off));
    const bool wide = ((unsigned char)data[off + head - 1] & 0x01) != 0;
    size_t at = off + head;
    if (at + (size_t)cch * (wide ? 2 : 1) > data.size()) return false;
    for (uint32_t i = 0; i < cch; ++i) {
        if (wide) {
            const uint32_t cp = xr16(data, at);
            at += 2;
            if (cp < 0x80) {
                out.push_back((char)cp);
            } else if (cp < 0x800) {
                out.push_back((char)(0xC0 | (cp >> 6)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            } else if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < cch) {
                const uint32_t lo = xr16(data, at);
                at += 2;
                ++i;
                const uint32_t v = ((cp - 0xD800u) << 10) + (lo - 0xDC00u) + 0x10000u;
                out.push_back((char)(0xF0 | (v >> 18)));
                out.push_back((char)(0x80 | ((v >> 12) & 0x3F)));
                out.push_back((char)(0x80 | ((v >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (v & 0x3F)));
            } else {
                out.push_back((char)(0xE0 | (cp >> 12)));
                out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                out.push_back((char)(0x80 | (cp & 0x3F)));
            }
        } else {
            out.push_back(data[at]);
            ++at;
        }
    }
    consumed = at - off;
    return true;
}

struct SheetInfo {
    std::string name;
    uint32_t bof_pos = 0;
    uint32_t dim_rows = 0;
    uint32_t row_count = 0;
    uint32_t cells = 0;
    std::vector<uint8_t> outline;   // per emitted row
};

struct WorkbookInfo {
    std::vector<SheetInfo> sheets;
    std::vector<std::string> bound_names;   // BOUNDSHEET order == sheet order
    uint32_t sst_total = 0, sst_unique = 0;
    std::vector<std::string> sst_strings;
    uint64_t labelsst = 0, numbers = 0;
};

bool parse_biff(const std::string& wbk, WorkbookInfo& wi, std::string& err) {
    size_t off = 0;
    if (wbk.size() < 4 || xr16(wbk, 0) != kRecBof) {
        err = "xls: workbook stream does not start with BOF";
        return false;
    }
    // Globals.
    bool in_sst = false;
    std::string sst_data;
    while (off + 4 <= wbk.size()) {
        const uint16_t id = (uint16_t)xr16(wbk, off);
        const uint16_t len = (uint16_t)xr16(wbk, off + 2);
        const std::string body = wbk.substr(off + 4, len);
        off += 4 + len;
        if (id == kRecBof) {
            const uint16_t dt = (uint16_t)xr16(body, 2);
            if (dt == 0x0010) {
                // Worksheet substream: walk it.
                SheetInfo si;
                si.bof_pos = (uint32_t)(off - 4 - len);
                bool done = false;
                while (off + 4 <= wbk.size() && !done) {
                    const uint16_t sid = (uint16_t)xr16(wbk, off);
                    const uint16_t slen = (uint16_t)xr16(wbk, off + 2);
                    const std::string sbody = wbk.substr(off + 4, slen);
                    off += 4 + slen;
                    switch (sid) {
                        case kRecDimensions:
                            si.dim_rows = xr32(sbody, 4);
                            break;
                        case kRecRow:
                            ++si.row_count;
                            si.outline.push_back(
                                (uint8_t)(xr32(sbody, 12) & 0x07u));
                            break;
                        case kRecLabelsst:
                            ++si.cells;
                            ++wi.labelsst;
                            break;
                        case kRecNumber:
                            ++si.cells;
                            ++wi.numbers;
                            break;
                        case kRecEof:
                            done = true;
                            break;
                        default:
                            break;
                    }
                }
                if (!done) {
                    err = "xls: worksheet substream not terminated by EOF";
                    return false;
                }
                wi.sheets.push_back(si);
            }
        } else if (id == kRecBoundSheet) {
            std::string nm;
            size_t used = 0;
            if (!biff_decode(body, 6, nm, used, true)) {
                err = "xls: sheet name runs past its record";
                return false;
            }
            wi.bound_names.push_back(nm);
        } else if (id == kRecSst) {
            in_sst = true;
            sst_data += body;
            wi.sst_total = xr32(body, 0);
            wi.sst_unique = xr32(body, 4);
        } else if (id == kRecContinue && in_sst) {
            sst_data += body;
        } else if (id == kRecEof) {
            in_sst = false;
        }
    }
    if (off != wbk.size()) {
        err = "xls: record walk overran the workbook stream";
        return false;
    }
    // Decode SST strings (whole blob, sequential).
    size_t at = 8;
    for (uint32_t i = 0; i < wi.sst_unique && at + 3 <= sst_data.size(); ++i) {
        std::string s;
        size_t used = 0;
        if (!biff_decode(sst_data, at, s, used)) {
            err = "xls: shared string runs past the table";
            return false;
        }
        at += used;
        wi.sst_strings.push_back(s);
    }
    return true;
}

} // namespace

// ===========================================================================
// Modern .xlsx named sheets + true append (ZIP + SpreadsheetML)
// ===========================================================================
namespace {

constexpr uint64_t kXlsxEntryCap = 128ull << 20;   // one sheet/XML part
constexpr uint64_t kXlsxTotalCap = 512ull << 20;   // whole workbook in memory
constexpr uint64_t kXlsxMaxEntries = 65535;

uint32_t xlsx_crc32(const std::string& d) {
    static const struct Tab {
        uint32_t v[256];
        Tab() {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                v[i] = c;
            }
        }
    } tbl;
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : d) c = tbl.v[(c ^ b) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string xlsx_xml_esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;"; break;
            case '>': o += "&gt;"; break;
            case '"': o += "&quot;"; break;
            case '\'': o += "&apos;"; break;
            default:
                if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') o += ' ';
                else o.push_back((char)c);
        }
    }
    return o;
}

std::string xlsx_xml_unescape(const std::string& s) {
    std::string o;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '&') { o += s[i++]; continue; }
        const size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) { o += '&'; ++i; continue; }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") o += '&';
        else if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else { o += '&'; ++i; continue; }
        i = semi + 1;
    }
    return o;
}

// Excel caps a cell at 32767 characters; cut at 32000 UTF-8 bytes on a code
// point boundary and mark the cut, like report.cpp's xlsx_text.
std::string xlsx_cell_text(const std::string& s) {
    if (s.size() <= 32000) return xlsx_xml_esc(s);
    size_t n = 32000;
    while (n > 0 && ((unsigned char)s[n] & 0xC0u) == 0x80u) --n;
    return xlsx_xml_esc(s.substr(0, n)) + "...";
}

std::string xlsx_col_letter(size_t i) {
    std::string s;
    for (;;) {
        s.insert(s.begin(), (char)('A' + (i % 26)));
        if (i < 26) break;
        i = i / 26 - 1;
    }
    return s;
}

void xlsx_str_cell(std::string& o, const std::string& ref, const std::string& v) {
    o += "<c r=\"";
    o += ref;
    o += "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">";
    o += xlsx_cell_text(v);
    o += "</t></is></c>";
}

void xlsx_raw_cell(std::string& o, const std::string& ref, const std::string& v) {
    o += "<c r=\"";
    o += ref;
    o += "\"><v>";
    o += v;
    o += "</v></c>";
}

bool xlsx_number_like(const std::string& s) {
    if (s.empty() || s.size() > 40) return false;
    bool digit = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') { digit = true; continue; }
        if (c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E') continue;
        return false;
    }
    return digit;
}

std::string xlsx_attr(const std::string& tag, const std::string& key) {
    const std::string pat = key + "=\"";
    const size_t p = tag.find(pat);
    if (p == std::string::npos) return {};
    const size_t b = p + pat.size();
    const size_t e = tag.find('"', b);
    if (e == std::string::npos) return {};
    return tag.substr(b, e - b);
}

// Parse an .xlsx zip into (name, uncompressed bytes) pairs: stored and
// deflated entries, CRC-32 verified, bounded in count/per-entry/total size.
// ZIP64 and encrypted entries are refused honestly (the writer never emits
// them; Excel workbooks that small do not need them).
bool xlsx_zip_entries(const std::string& buf,
                      std::vector<std::pair<std::string, std::string>>& out,
                      std::string& err) {
    out.clear();
    const size_t n = buf.size();
    if (n < 22) { err = "not a zip container (too small)"; return false; }
    const size_t floor = n > 22 + 65535 ? n - (22 + 65535) : 0;
    int64_t eocd = -1;
    for (int64_t i = (int64_t)n - 22; i >= (int64_t)floor; --i) {
        if (xr32(buf, (size_t)i) != 0x06054b50u) continue;
        const uint16_t clen = (uint16_t)xr16(buf, (size_t)i + 20);
        if ((size_t)i + 22 + clen <= n) { eocd = i; break; }
    }
    if (eocd < 0) { err = "no end-of-central-directory record"; return false; }
    const uint64_t entries = xr16(buf, (size_t)eocd + 10);
    const uint64_t cd_size = xr32(buf, (size_t)eocd + 12);
    const uint64_t cd_off = xr32(buf, (size_t)eocd + 16);
    if (entries == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
        err = "zip64 workbook is not supported for append";
        return false;
    }
    if (cd_off > n || cd_size > n - cd_off || entries > kXlsxMaxEntries ||
        entries > cd_size / 46) {
        err = "corrupt central directory";
        return false;
    }
    size_t pos = (size_t)cd_off;
    uint64_t total = 0;
    for (uint64_t idx = 0; idx < entries; ++idx) {
        if (pos + 46 > n) { err = "truncated central directory"; return false; }
        if (xr32(buf, pos) != 0x02014b50u) {
            err = "bad central-directory signature";
            return false;
        }
        const uint16_t flags = (uint16_t)xr16(buf, pos + 8);
        const uint16_t method = (uint16_t)xr16(buf, pos + 10);
        const uint32_t crc = (uint32_t)xr32(buf, pos + 16);
        const uint64_t comp = xr32(buf, pos + 20);
        const uint64_t size = xr32(buf, pos + 24);
        const uint16_t name_len = (uint16_t)xr16(buf, pos + 28);
        const uint16_t extra_len = (uint16_t)xr16(buf, pos + 30);
        const uint16_t comment_len = (uint16_t)xr16(buf, pos + 32);
        const uint64_t local = xr32(buf, pos + 42);
        const size_t rec = 46u + name_len + extra_len + comment_len;
        if (rec > n - pos) { err = "truncated central directory"; return false; }
        const std::string name = buf.substr(pos + 46, name_len);
        pos += rec;
        if (!name.empty() && (name.back() == '/' || name.back() == '\\')) continue;
        if (name.empty() || name.size() > 4096) {
            err = "invalid entry name in workbook";
            return false;
        }
        if ((flags & 0x0001) || (flags & 0x0040)) {
            err = "encrypted workbook entry is not supported";
            return false;
        }
        if (method != 0 && method != 8) {
            err = "unsupported compression method in workbook";
            return false;
        }
        if (size == 0xFFFFFFFFu || comp == 0xFFFFFFFFu || local == 0xFFFFFFFFu) {
            err = "zip64 entry is not supported for append";
            return false;
        }
        if (size > kXlsxEntryCap || total + size > kXlsxTotalCap) {
            err = "workbook is too large to append in memory";
            return false;
        }
        if (local + 30 > n) { err = "local header out of bounds"; return false; }
        if (xr32(buf, (size_t)local) != 0x04034b50u) {
            err = "bad local header signature";
            return false;
        }
        const uint64_t data_off = local + 30 + xr16(buf, (size_t)local + 26) +
                                  xr16(buf, (size_t)local + 28);
        if (data_off > n || comp > n - data_off) {
            err = "entry data out of bounds";
            return false;
        }
        std::string data;
        if (method == 0) {
            if (comp != size) { err = "stored entry size mismatch"; return false; }
            data = buf.substr((size_t)data_off, (size_t)comp);
        } else {
            const std::string src = buf.substr((size_t)data_off, (size_t)comp);
            std::string ierr;
            if (!zip_inflate_raw((const uint8_t*)src.data(), src.size(), data, size, ierr)) {
                err = "inflate failed: " + ierr;
                return false;
            }
            if (data.size() != size) {
                err = "entry size mismatch after inflate";
                return false;
            }
        }
        if (xlsx_crc32(data) != crc) { err = "entry fails CRC-32"; return false; }
        total += size;
        out.emplace_back(name, std::move(data));
    }
    return true;
}

std::string xlsx_zip_build(const std::vector<std::pair<std::string, std::string>>& items) {
    const uint16_t dos_time = 0;
    const uint16_t dos_date = (uint16_t)(((2026 - 1980) << 9) | (1 << 5) | 1);
    const uint16_t utf8_flag = 0x0800;
    size_t need = 22;
    for (const auto& it : items)
        need += 30 + it.first.size() + it.second.size() + 46 + it.first.size();
    std::string out;
    out.reserve(need);
    std::vector<uint32_t> offsets(items.size(), 0);
    std::vector<uint32_t> crcs(items.size(), 0);
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        if (it.first.size() > 0xFFFFu || it.second.size() > 0xFFFFFFFFu ||
            out.size() + it.second.size() + 30 > 0xFFFFFFFFu)
            return {};
        offsets[i] = (uint32_t)out.size();
        crcs[i] = xlsx_crc32(it.second);
        const uint32_t sz = (uint32_t)it.second.size();
        put32(out, 0x04034b50u);
        put16(out, 20);
        put16(out, utf8_flag);
        put16(out, 0);
        put16(out, dos_time);
        put16(out, dos_date);
        put32(out, crcs[i]);
        put32(out, sz);
        put32(out, sz);
        put16(out, (uint16_t)it.first.size());
        put16(out, 0);
        out += it.first;
        out += it.second;
    }
    const uint32_t cd_off = (uint32_t)out.size();
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        const uint32_t sz = (uint32_t)it.second.size();
        put32(out, 0x02014b50u);
        put16(out, 20);
        put16(out, 20);
        put16(out, utf8_flag);
        put16(out, 0);
        put16(out, dos_time);
        put16(out, dos_date);
        put32(out, crcs[i]);
        put32(out, sz);
        put32(out, sz);
        put16(out, (uint16_t)it.first.size());
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put16(out, 0);
        put32(out, 0);
        put32(out, offsets[i]);
        out += it.first;
    }
    const uint32_t cd_size = (uint32_t)out.size() - cd_off;
    put32(out, 0x06054b50u);
    put16(out, 0);
    put16(out, 0);
    put16(out, (uint16_t)items.size());
    put16(out, (uint16_t)items.size());
    put32(out, cd_size);
    put32(out, cd_off);
    put16(out, 0);
    return out;
}

size_t xlsx_utf8_cps(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s)
        if ((c & 0xC0u) != 0x80u) ++n;
    return n;
}

std::string xlsx_trim_cps(const std::string& s, size_t max_cp) {
    size_t cp = 0, i = 0;
    while (i < s.size() && cp < max_cp) {
        ++cp;
        ++i;
        while (i < s.size() && ((unsigned char)s[i] & 0xC0u) == 0x80u) ++i;
    }
    return s.substr(0, i);
}

bool xlsx_name_taken(const std::string& name, const std::vector<std::string>& used) {
    auto lower = [](const std::string& s) {
        std::string o = s;
        for (char& c : o) c = (char)tolower((unsigned char)c);
        return o;
    };
    const std::string lo = lower(name);
    for (const std::string& u : used)
        if (lower(u) == lo) return true;
    return false;
}

std::string xlsx_unique_sheet_name(const std::string& base,
                                   const std::vector<std::string>& used) {
    if (!xlsx_name_taken(base, used)) return base;
    for (int i = 2; i < 1000; ++i) {
        const std::string suffix = " (" + std::to_string(i) + ")";
        const size_t room = 31 > xlsx_utf8_cps(suffix) ? 31 - xlsx_utf8_cps(suffix) : 0;
        const std::string cand = xlsx_trim_cps(base, room) + suffix;
        if (!xlsx_name_taken(cand, used)) return cand;
    }
    return base;
}

// Insert `add` just before `close_tag`; for an empty self-closing root element
// (`<Root .../>`) expand it to `<Root ...>add</Root>`.
bool xlsx_insert_before_close(std::string& xml, const std::string& close_tag,
                              const std::string& root_name, const std::string& add) {
    const size_t at = xml.rfind(close_tag);
    if (at != std::string::npos) {
        xml.insert(at, add);
        return true;
    }
    const size_t self = xml.rfind("/>");
    if (self != std::string::npos) {
        const size_t root = xml.rfind("<" + root_name);
        if (root != std::string::npos && root < self) {
            xml.replace(self, 2, ">" + add + close_tag);
            return true;
        }
    }
    return false;
}

struct XlsxSheetTag {
    std::string name;
    int sheet_id = 0;
    int rid = 0;
};

std::vector<XlsxSheetTag> xlsx_sheet_tags(const std::string& wb) {
    std::vector<XlsxSheetTag> tags;
    size_t p = 0;
    while ((p = wb.find("<sheet", p)) != std::string::npos) {
        const size_t after = p + 6;
        const char nx = after < wb.size() ? wb[after] : '>';
        if (!(nx == ' ' || nx == '\t' || nx == '\n' || nx == '\r' || nx == '>' || nx == '/')) {
            p = after;
            continue;
        }
        const size_t e = wb.find('>', after);
        if (e == std::string::npos) break;
        const std::string tag = wb.substr(p, e - p + 1);
        XlsxSheetTag t;
        t.name = xlsx_xml_unescape(xlsx_attr(tag, "name"));
        const std::string sid = xlsx_attr(tag, "sheetId");
        const std::string rid = xlsx_attr(tag, "r:id");
        t.sheet_id = sid.empty() ? 0 : atoi(sid.c_str());
        if (!rid.empty() && rid.size() > 3 && rid.compare(0, 3, "rId") == 0)
            t.rid = atoi(rid.c_str() + 3);
        tags.push_back(t);
        p = e + 1;
    }
    return tags;
}

int xlsx_max_rid(const std::string& rels) {
    int maxrid = 0;
    size_t p = 0;
    while ((p = rels.find("Id=\"", p)) != std::string::npos) {
        const size_t b = p + 4;
        const size_t e = rels.find('"', b);
        if (e == std::string::npos) break;
        const std::string id = rels.substr(b, e - b);
        if (id.size() > 3 && id.compare(0, 3, "rId") == 0) {
            const int v = atoi(id.c_str() + 3);
            if (v > maxrid) maxrid = v;
        }
        p = e + 1;
    }
    return maxrid;
}

const char* const kXlsxWorksheetType =
    "application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml";
const char* const kXlsxWorksheetRel =
    "http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet";

std::string xlsx_build_fresh(const std::vector<std::pair<std::string, std::string>>& sheets,
                             std::string& err) {
    if (sheets.empty()) { err = "no sheets to write"; return {}; }
    std::vector<std::string> used;
    std::vector<std::pair<std::string, std::string>> named;
    for (const auto& sh : sheets) {
        std::string nerr;
        if (!xls_valid_sheet_name(sh.first, nerr)) {
            err = "invalid sheet name '" + sh.first + "': " + nerr;
            return {};
        }
        const std::string name = xlsx_unique_sheet_name(sh.first, used);
        if (!xls_valid_sheet_name(name, nerr)) {
            err = "invalid sheet name '" + name + "': " + nerr;
            return {};
        }
        used.push_back(name);
        named.emplace_back(name, sh.second);
    }

    std::string ct =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>";
    std::string wb =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" "
        "xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\">"
        "<sheets>";
    std::string wbrels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">";
    std::vector<std::pair<std::string, std::string>> entries;
    for (size_t i = 0; i < named.size(); ++i) {
        const std::string idx = std::to_string(i + 1);
        const std::string rid = "rId" + idx;
        ct += "<Override PartName=\"/xl/worksheets/sheet" + idx + ".xml\" ContentType=\"" +
              kXlsxWorksheetType + "\"/>";
        wb += "<sheet name=\"" + xlsx_xml_esc(named[i].first) + "\" sheetId=\"" + idx +
              "\" r:id=\"" + rid + "\"/>";
        wbrels += "<Relationship Id=\"" + rid + "\" Type=\"" + kXlsxWorksheetRel +
                  "\" Target=\"worksheets/sheet" + idx + ".xml\"/>";
        entries.emplace_back("xl/worksheets/sheet" + idx + ".xml", named[i].second);
    }
    ct += "</Types>";
    wb += "</sheets></workbook>";
    wbrels += "</Relationships>";
    const std::string root_rels =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">"
        "<Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/>"
        "</Relationships>";
    std::vector<std::pair<std::string, std::string>> all;
    all.emplace_back("[Content_Types].xml", ct);
    all.emplace_back("_rels/.rels", root_rels);
    all.emplace_back("xl/workbook.xml", wb);
    all.emplace_back("xl/_rels/workbook.xml.rels", wbrels);
    for (auto& e : entries) all.push_back(std::move(e));
    std::string out = xlsx_zip_build(all);
    if (out.empty()) err = "failed to build the .xlsx zip";
    return out;
}

std::string xlsx_append_sheet_internal(const std::string& existing,
                                       const std::string& requested_name,
                                       const std::string& sheet_xml,
                                       std::string& err) {
    err.clear();
    std::vector<std::pair<std::string, std::string>> items;
    if (!xlsx_zip_entries(existing, items, err)) return {};
    auto find_item = [&](const char* name) -> std::string* {
        for (auto& it : items)
            if (it.first == name) return &it.second;
        return nullptr;
    };
    std::string* wb = find_item("xl/workbook.xml");
    std::string* rels = find_item("xl/_rels/workbook.xml.rels");
    std::string* ct = find_item("[Content_Types].xml");
    if (!wb || !rels || !ct) {
        err = "not a readable .xlsx workbook (missing xl/workbook.xml, its rels or [Content_Types].xml)";
        return {};
    }
    std::string nerr;
    if (!xls_valid_sheet_name(requested_name, nerr)) {
        err = "invalid sheet name '" + requested_name + "': " + nerr;
        return {};
    }
    const std::vector<XlsxSheetTag> tags = xlsx_sheet_tags(*wb);
    std::vector<std::string> used;
    int max_sheet_id = 0;
    int max_rid = xlsx_max_rid(*rels);
    for (const auto& t : tags) {
        used.push_back(t.name);
        if (t.sheet_id > max_sheet_id) max_sheet_id = t.sheet_id;
        if (t.rid > max_rid) max_rid = t.rid;
    }
    const std::string name = xlsx_unique_sheet_name(requested_name, used);
    if (!xls_valid_sheet_name(name, nerr)) {
        err = "invalid sheet name '" + name + "': " + nerr;
        return {};
    }
    int next_sheet = 1;
    for (const auto& it : items) {
        const std::string& n = it.first;
        if (n.size() > 23 && n.compare(0, 19, "xl/worksheets/sheet") == 0 &&
            n.compare(n.size() - 4, 4, ".xml") == 0) {
            const std::string mid = n.substr(19, n.size() - 23);
            if (!mid.empty() && mid.find_first_not_of("0123456789") == std::string::npos)
                next_sheet = std::max(next_sheet, atoi(mid.c_str()) + 1);
        }
    }
    const std::string sheet_file = "xl/worksheets/sheet" + std::to_string(next_sheet) + ".xml";
    const std::string rid = "rId" + std::to_string(max_rid + 1);
    const std::string sheet_id = std::to_string(max_sheet_id + 1);

    const std::string wb_add = "<sheet name=\"" + xlsx_xml_esc(name) + "\" sheetId=\"" +
                               sheet_id + "\" r:id=\"" + rid + "\"/>";
    if (!xlsx_insert_before_close(*wb, "</sheets>", "workbook", wb_add)) {
        err = "xl/workbook.xml has no </sheets> element";
        return {};
    }
    const std::string rel_add = "<Relationship Id=\"" + rid + "\" Type=\"" +
                                kXlsxWorksheetRel + "\" Target=\"worksheets/sheet" +
                                std::to_string(next_sheet) + ".xml\"/>";
    if (!xlsx_insert_before_close(*rels, "</Relationships>", "Relationships", rel_add)) {
        err = "xl/_rels/workbook.xml.rels has no </Relationships> element";
        return {};
    }
    const std::string ct_add = "<Override PartName=\"/" + sheet_file + "\" ContentType=\"" +
                               kXlsxWorksheetType + "\"/>";
    if (!xlsx_insert_before_close(*ct, "</Types>", "Types", ct_add)) {
        err = "[Content_Types].xml has no </Types> element";
        return {};
    }
    items.emplace_back(sheet_file, sheet_xml);
    std::string out = xlsx_zip_build(items);
    if (out.empty()) err = "failed to rebuild the .xlsx zip";
    return out;
}

std::string xlsx_table_sheet_xml(const ReportTable& tb, bool headers) {
    std::string o =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
        "<sheetData>";
    size_t row = 1;
    auto emit = [&](const std::vector<std::string>& cells,
                    const std::vector<bool>& numeric, bool header) {
        o += "<row r=\"";
        o += std::to_string(row);
        o += "\">";
        for (size_t k = 0; k < cells.size(); ++k) {
            const std::string ref = xlsx_col_letter(k) + std::to_string(row);
            if (!header && k < numeric.size() && numeric[k] && xlsx_number_like(cells[k]))
                xlsx_raw_cell(o, ref, cells[k]);
            else
                xlsx_str_cell(o, ref, cells[k]);
        }
        o += "</row>";
        ++row;
    };
    if (headers && !tb.headers.empty())
        emit(tb.headers, std::vector<bool>(tb.headers.size(), false), true);
    for (const auto& r : tb.rows) emit(r, tb.numeric, false);
    o += "</sheetData></worksheet>";
    return o;
}

std::string xlsx_files_sheet_xml(const Tree& t, const ReportOptions& base) {
    ReportOptions o = base;
    o.columns = {"name", "path", "size", "alloc", "mtime"};
    o.elements = ReportOptions::Files;
    ReportTable tb = report_tree_table(t, o);
    return xlsx_table_sheet_xml(tb, !o.no_headers);
}

std::string xlsx_folders_sheet_xml(const Tree& t, const ReportOptions& base) {
    ReportOptions o = base;
    o.columns = {"name", "path", "size", "alloc", "files", "dirs", "pct"};
    o.elements = ReportOptions::Folders;
    ReportTable tb = report_tree_table(t, o);
    // Largest folder first, matching the .xls Folders sheet (column index 2
    // is Size for this fixed column set).
    if (tb.headers.size() > 2) {
        std::stable_sort(tb.rows.begin(), tb.rows.end(),
                         [](const std::vector<std::string>& a,
                            const std::vector<std::string>& b) {
                             const double av = a.size() > 2 ? strtod(a[2].c_str(), nullptr) : 0.0;
                             const double bv = b.size() > 2 ? strtod(b[2].c_str(), nullptr) : 0.0;
                             return av > bv;
                         });
    }
    return xlsx_table_sheet_xml(tb, !o.no_headers);
}

std::string xlsx_summary_sheet_xml(const Tree& t, const ReportMeta& m) {
    const Node& root = t.nodes[t.root];
    std::string o =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>"
        "<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\">"
        "<sheetData>";
    size_t row = 1;
    auto emit = [&](const std::string& k, const std::string& v, bool numeric) {
        const std::string rn = std::to_string(row++);
        o += "<row r=\"" + rn + "\">";
        xlsx_str_cell(o, "A" + rn, k);
        if (numeric) xlsx_raw_cell(o, "B" + rn, v);
        else xlsx_str_cell(o, "B" + rn, v);
        o += "</row>";
    };
    emit("root", m.root, false);
    emit("engine", m.engine, false);
    emit("host", m.host, false);
    emit("scanned", iso8601(m.scanned_unix), false);
    char elapsed[48];
    snprintf(elapsed, sizeof elapsed, "%.3f", m.elapsed_s);
    emit("elapsed_s", elapsed, true);
    emit("size", std::to_string((unsigned long long)root.size), true);
    emit("allocated", std::to_string((unsigned long long)root.alloc), true);
    emit("files", std::to_string((unsigned long long)root.files), true);
    emit("folders", std::to_string((unsigned long long)root.dirs), true);
    o += "</sheetData></worksheet>";
    return o;
}

} // namespace

std::string report_xlsx_ex(const Tree& t, const ReportMeta& m, const ReportOptions& o,
                           const XlsxExportOptions& x, const std::string& existing_bytes,
                           std::string& err) {
    err.clear();
    if (t.nodes.empty() || t.root >= t.nodes.size()) {
        err = "empty tree";
        return {};
    }
    std::vector<std::pair<std::string, std::string>> sheets;
    if (!x.sheets.empty()) {
        for (const std::string& tok : x.sheets) {
            std::string lower;
            lower.reserve(tok.size());
            for (char c : tok) lower.push_back((char)tolower((unsigned char)c));
            if (lower == "summary") {
                sheets.emplace_back("Summary", xlsx_summary_sheet_xml(t, m));
            } else if (lower == "files") {
                sheets.emplace_back("Files", xlsx_files_sheet_xml(t, o));
            } else if (lower == "folders") {
                sheets.emplace_back("Folders", xlsx_folders_sheet_xml(t, o));
            } else {
                err = "unknown sheet '" + tok + "' (expected Summary, Files, Folders)";
                return {};
            }
        }
    } else {
        const std::string base = report_xlsx(t, m, o);
        if (base.empty()) {
            err = "the xlsx writer produced no output for this tree";
            return {};
        }
        std::vector<std::pair<std::string, std::string>> items;
        std::string zerr;
        if (!xlsx_zip_entries(base, items, zerr)) {
            err = "internal xlsx error: " + zerr;
            return {};
        }
        std::string sheet_xml;
        for (const auto& it : items)
            if (it.first == "xl/worksheets/sheet1.xml") sheet_xml = it.second;
        if (sheet_xml.empty()) {
            err = "internal xlsx error: sheet1.xml missing";
            return {};
        }
        std::string name = "Nodes";
        if (!x.sheet_name.empty()) {
            std::string nerr;
            if (!xls_valid_sheet_name(x.sheet_name, nerr)) {
                err = "invalid sheet name '" + x.sheet_name + "': " + nerr;
                return {};
            }
            name = x.sheet_name;
        }
        sheets.emplace_back(name, sheet_xml);
    }
    if (!x.append || existing_bytes.empty()) {
        return xlsx_build_fresh(sheets, err);
    }
    std::string current = existing_bytes;
    for (const auto& sh : sheets) {
        std::string aerr;
        std::string next = xlsx_append_sheet_internal(current, sh.first, sh.second, aerr);
        if (next.empty()) {
            err = aerr.empty() ? "failed to append sheet" : aerr;
            return {};
        }
        current.swap(next);
    }
    return current;
}

bool xls_selftest(std::string& report) {
    bool all = true;

    // ---- name rules
    std::string nerr;
    bool ok = !xls_valid_sheet_name("Summary", nerr);
    all = xst_check(!ok, report, "xls/name-valid", "Summary accepted") && all;
    ok = xls_valid_sheet_name("bad[name", nerr);
    all = xst_check(!ok, report, "xls/name-bracket", nerr) && all;
    ok = xls_valid_sheet_name("a:b", nerr);
    all = xst_check(!ok, report, "xls/name-colon", nerr) && all;
    {
        std::string long_name(32, 'x');
        ok = xls_valid_sheet_name(long_name, nerr);
        all = xst_check(!ok, report, "xls/name-31chars", nerr) && all;
        std::string edge(31, 'x');
        ok = xls_valid_sheet_name(edge, nerr);
        all = xst_check(ok, report, "xls/name-31-edge", "31 chars accepted") && all;
    }
    ok = xls_valid_sheet_name("", nerr);
    all = xst_check(!ok, report, "xls/name-empty", nerr) && all;
    ok = xls_valid_sheet_name("History", nerr);
    all = xst_check(!ok, report, "xls/name-history", nerr) && all;

    // ---- workbook build: 3 sheets, outline on the first
    XlsSheet folders;
    folders.name = "Folders";
    folders.outline = true;
    folders.columns = {{"Path", 60, false}, {"Size", 14, true}};
    XlsRow h;
    h.cells = {XlsCell::str("Path"), XlsCell::str("Size")};
    h.bold = true;
    folders.rows.push_back(h);
    const char* paths[] = {"C:\\", "C:\\a", "C:\\a\\b", "C:\\a\\b\\c"};
    const uint8_t levels[] = {0, 1, 2, 3};
    for (int i = 0; i < 4; ++i) {
        XlsRow r;
        r.outline = levels[i];
        r.cells = {XlsCell::str(paths[i]), XlsCell::num(1000.0 * (i + 1))};
        folders.rows.push_back(r);
    }
    XlsSheet summary;
    summary.name = "Summary";
    summary.columns = {{"Key", 20, false}, {"Value", 30, false}};
    XlsRow k1;
    k1.cells = {XlsCell::str("total"), XlsCell::num(4000)};
    summary.rows.push_back(k1);
    XlsRow k2;
    k2.cells = {XlsCell::str("unicode"), XlsCell::str("caf\xC3\xA9 \xE2\x82\xAC")};
    summary.rows.push_back(k2);
    XlsSheet files;
    files.name = "Files";
    files.columns = {{"File", 40, false}};
    XlsRow f1;
    f1.cells = {XlsCell::str("one.bin")};
    files.rows.push_back(f1);

    std::string werr;
    const std::string xls = xls_write({folders, summary, files}, werr);
    all = xst_check(!xls.empty(), report, "xls/write",
                    "bytes=" + std::to_string(xls.size()) +
                        (werr.empty() ? "" : " err=" + werr)) && all;
    if (xls.empty()) return all;

    // ---- container: magic and header fields
    static const unsigned char magic[8] = {0xD0, 0xCF, 0x11, 0xE0,
                                           0xA1, 0xB1, 0x1A, 0xE1};
    bool magic_ok = xls.size() >= 512 &&
                    std::memcmp(xls.data(), magic, 8) == 0 &&
                    xr16(xls, 26) == 3 && xr16(xls, 30) == 9 && xr16(xls, 32) == 6;
    all = xst_check(magic_ok, report, "xls/header",
                    "bytes=" + std::to_string(xls.size())) && all;

    // ---- directory: Workbook stream present with a matching size
    const uint32_t csec_fat = xr32(xls, 44);
    const uint32_t dir_start = xr32(xls, 48);
    const uint32_t minifat_start = xr32(xls, 60);
    const uint32_t minifat_count = xr32(xls, 64);
    const uint32_t total_sectors = (uint32_t)(xls.size() / 512) - 1;
    // FAT is the last block; the first DIFAT entry must point at a FAT
    // sector, and sector 0 of the FAT array chains the directory (a single
    // sector here, so its entry is ENDOFCHAIN).
    bool fat_ok = csec_fat >= 1 && csec_fat <= 109 && dir_start < total_sectors &&
                  xr32(xls, 76) < total_sectors &&
                  xr32(xls, ((size_t)xr32(xls, 76) + 1) * 512) == kCfbEndOfChain;
    // FAT entries: one per possible sector; the array must be indexed by
    // absolute FAT sector id (the DIFAT points at sectors near the end of
    // the file), so it is sized by the highest referenced FAT sector.
    uint32_t max_fat_sect = 0;
    for (uint32_t f = 0; f < csec_fat && f < 109; ++f) {
        max_fat_sect = std::max(max_fat_sect, xr32(xls, 76 + 4 * f));
    }
    std::vector<uint32_t> fat((size_t)(max_fat_sect + 1) * 128, kCfbFreeSect);
    if (fat_ok) {
        for (uint32_t f = 0; f < csec_fat; ++f) {
            // FAT sector number f (the f-th in the DIFAT) holds entries
            // [f*128, (f+1)*128); its own sector id comes from the DIFAT.
            const uint32_t fs = xr32(xls, 76 + 4 * f);
            for (uint32_t i = 0; i < 128; ++i) {
                const size_t off = ((size_t)fs + 1) * 512 + 4 * (size_t)i;
                if (off + 4 <= xls.size()) fat[(size_t)f * 128 + i] = xr32(xls, off);
            }
        }
        for (uint32_t f = 0; f < csec_fat; ++f)
            fat[xr32(xls, 76 + 4 * f)] = kCfbFatSect;
    }
    std::string dir_data;
    bool dir_ok = fat_ok;
    if (dir_ok) {
        uint32_t s = dir_start;
        int guard = 0;
        while (s != kCfbEndOfChain && s != kCfbFreeSect && guard++ < 1024) {
            dir_data.append(xls, (size_t)(s + 1) * 512, 512);
            s = fat[s];
        }
        dir_ok = guard <= 1024;
    }
    all = xst_check(dir_ok, report, "xls/dir-chain",
                    "dir_bytes=" + std::to_string(dir_data.size()) +
                        " fat_ok=" + std::to_string((int)fat_ok) +
                        " csec_fat=" + std::to_string(csec_fat) +
                        " difat0=" + std::to_string(xr32(xls, 76))) && all;
    bool wb_found = false;
    uint64_t wb_size = 0;
    uint32_t wb_start = 0;
    {
        std::string seen;
        for (size_t e = 0; e + 128 <= dir_data.size(); e += 128) {
            const uint16_t nlen = (uint16_t)(unsigned char)dir_data[e + 64] |
                                  ((uint16_t)(unsigned char)dir_data[e + 65] << 8);
            if (nlen == 0 || nlen > 64) {
                seen += "|stop@" + std::to_string(e / 128) + " nlen=" +
                        std::to_string(nlen);
                break;
            }
            seen += "|e" + std::to_string(e / 128) + " t" +
                    std::to_string((int)dir_data[e + 66]);
            if (dir_data[e + 66] == 2) {
                std::string nm;
                // nlen counts the two terminator bytes; take the character
                // bytes only (c + 2 < nlen, not c + 1).
                for (uint32_t c = 0; c + 2 < nlen; c += 2) nm.push_back(dir_data[e + c]);
                seen += "=" + nm;
                if (nm == "Workbook") {
                    wb_found = true;
                    // start sector at entry offset 116, size at 120.
                    wb_size = xr32(dir_data, e + 120);
                    wb_start = xr32(dir_data, e + 116);
                }
            }
        }
        all = xst_check(wb_found, report, "xls/directory",
                        seen + "|found=" + std::to_string((int)wb_found) +
                            " size=" + std::to_string((unsigned long long)wb_size)) && all;
    }

    // ---- extract the stream (mini stream or regular sectors)
    std::string wbk;
    bool stream_ok = wb_found;
    if (stream_ok && wb_size < kCfbMiniCutoff) {
        // Root Entry chain holds the mini stream; miniFAT maps it.
        uint32_t root_start = xr32(dir_data, 116);   // root entry start sector
        std::string mini;
        int guard = 0;
        while (root_start != kCfbEndOfChain && root_start != kCfbFreeSect &&
               guard++ < 1024) {
            mini.append(xls, (size_t)(root_start + 1) * 512, 512);
            root_start = fat[root_start];
        }
        // miniFAT
        std::vector<uint32_t> mf((size_t)minifat_count * 128, kCfbFreeSect);
        uint32_t s = minifat_start;
        size_t filled = 0;
        guard = 0;
        while (s != kCfbEndOfChain && s != kCfbFreeSect && guard++ < 1024) {
            for (uint32_t i = 0; i < 128; ++i)
                mf[filled * 128 + i] = xr32(xls, ((size_t)s + 1) * 512 + 4 * i);
            ++filled;
            s = fat[s];
        }
        uint32_t ms = wb_start;
        guard = 0;
        while (ms != kCfbEndOfChain && ms != kCfbFreeSect && guard++ < 1024 &&
               wbk.size() < wb_size) {
            const size_t take = std::min((uint64_t)kCfbMiniSector, wb_size - wbk.size());
            wbk.append(mini, (size_t)ms * kCfbMiniSector, take);
            ms = ms + 1 < mf.size() ? mf[ms] : kCfbEndOfChain;
            if (ms == kCfbFreeSect) break;
        }
        stream_ok = wbk.size() == wb_size;
    } else if (stream_ok) {
        uint32_t s = wb_start;
        int guard = 0;
        while (s != kCfbEndOfChain && s != kCfbFreeSect && guard++ < 100000 &&
               wbk.size() < wb_size) {
            const size_t take = std::min((uint64_t)kCfbSector, wb_size - wbk.size());
            wbk.append(xls, (size_t)(s + 1) * 512, take);
            s = fat[s];
        }
        stream_ok = wbk.size() == wb_size;
    }
    all = xst_check(stream_ok, report, "xls/stream",
                    "workbook bytes=" + std::to_string(wbk.size())) && all;

    // ---- record walk
    WorkbookInfo wi;
    std::string perr;
    bool walk_ok = !wbk.empty() && parse_biff(wbk, wi, perr);
    all = xst_check(walk_ok, report, "xls/records", perr.empty() ? "walked" : perr) && all;
    if (walk_ok) {
        all = xst_check(wi.sheets.size() == 3, report, "xls/sheet-count",
                        std::to_string(wi.sheets.size()) + " sheets") && all;
        if (wi.sheets.size() == 3) {
            const SheetInfo& f = wi.sheets[0];
            all = xst_check(f.dim_rows == 5 && f.row_count == 5, report, "xls/rows",
                            "Folders dim_rows=" + std::to_string(f.dim_rows) +
                                " rows=" + std::to_string(f.row_count)) && all;
            // Emitted rows: the header (level 0) plus the four folder rows
            // at levels 0,1,2,3.
            const uint8_t want_levels[] = {0, 0, 1, 2, 3};
            bool outline_ok = f.outline.size() == 5;
            for (size_t i = 0; outline_ok && i < f.outline.size(); ++i)
                outline_ok = f.outline[i] == want_levels[i];
            all = xst_check(outline_ok, report, "xls/outline",
                            "levels 0,1,2,3 in ROW grbit") && all;
            const SheetInfo& sm = wi.sheets[1];
            all = xst_check(sm.row_count == 2 && sm.dim_rows == 2, report,
                            "xls/summary-rows",
                            "rows=" + std::to_string(sm.row_count)) && all;
        }
        all = xst_check(wi.sst_unique == wi.sst_strings.size(), report, "xls/sst",
                        "unique=" + std::to_string(wi.sst_unique) + " total=" +
                            std::to_string(wi.sst_total)) && all;
        bool sst_ok = wi.sst_strings.size() == 10;
        if (sst_ok) {
            // Interning order: Path, Size, C:\\, C:\\a, C:\\a\\b, C:\\a\\b\\c,
            // total, unicode, the Unicode probe, one.bin.
            sst_ok = wi.sst_strings[0] == "Path" && wi.sst_strings[2] == paths[0] &&
                     wi.sst_strings[8] == "caf\xC3\xA9 \xE2\x82\xAC";
        }
        all = xst_check(sst_ok, report, "xls/sst-strings", "Path/C:/unicode round-trip") &&
              all;
        // Folders: 6 text + 4 number; Summary: 3 text + 1 number; Files: 1 text.
        all = xst_check(wi.labelsst == 10 && wi.numbers == 5, report, "xls/cells",
                        "labelsst=" + std::to_string(wi.labelsst) + " number=" +
                            std::to_string(wi.numbers)) && all;
    }

    // ---- XLSX: named sheets (--sheet / --sheets) and true append
    {
        Tree t;
        t.names.assign(L"C:\\fx", 5);
        t.nodes[0].name_len = 5;
        t.nodes[0].flags |= NF_DIR;
        const uint32_t docs = t.add_node(0, L"docs", 4, NF_DIR);
        const uint32_t fa = t.add_node(docs, L"alpha.txt", 9, 0);
        const uint32_t fb = t.add_node(docs, L"beta.bin", 8, 0);
        t.nodes[fa].size = 1234;
        t.nodes[fa].alloc = 4096;
        t.nodes[fb].size = 500;
        t.nodes[fb].alloc = 512;
        t.aggregate();
        ReportMeta m;
        m.root = "C:\\fx";
        m.engine = "walk";
        m.host = "testhost";
        m.scanned_unix = 1700000000;
        m.elapsed_s = 0.25;
        ReportOptions o;
        std::string xerr;

        auto entry_of = [](const std::vector<std::pair<std::string, std::string>>& es,
                           const std::string& name) -> std::string {
            for (const auto& e : es)
                if (e.first == name) return e.second;
            return {};
        };
        auto has_sheet = [](const std::string& wb, const std::string& name) {
            return wb.find("name=\"" + name + "\"") != std::string::npos;
        };
        auto count_sheet_tags = [](const std::string& wb) {
            size_t count = 0, p = 0;
            while ((p = wb.find("<sheet ", p)) != std::string::npos) {
                ++count;
                p += 7;
            }
            return count;
        };

        // 1) --sheet NAME names the single flat sheet.
        XlsxExportOptions x1;
        x1.sheet_name = "Budget";
        const std::string book1 = report_xlsx_ex(t, m, o, x1, "", xerr);
        std::vector<std::pair<std::string, std::string>> items1;
        std::string zerr1;
        const bool z1 = !book1.empty() && xlsx_zip_entries(book1, items1, zerr1);
        const std::string wb1 = entry_of(items1, "xl/workbook.xml");
        const bool named_ok = z1 && has_sheet(wb1, "Budget") &&
                              !entry_of(items1, "xl/worksheets/sheet1.xml").empty();
        all = xst_check(named_ok, report, "xlsx/sheet-name",
                        xerr.empty() ? ("bytes=" + std::to_string(book1.size())) : xerr) && all;

        // 2) --sheets Summary,Files,Folders builds three named worksheets.
        XlsxExportOptions x2;
        x2.sheets = {"Summary", "Files", "Folders"};
        const std::string book2 = report_xlsx_ex(t, m, o, x2, "", xerr);
        std::vector<std::pair<std::string, std::string>> items2;
        std::string zerr2;
        const bool z2 = !book2.empty() && xlsx_zip_entries(book2, items2, zerr2);
        const std::string wb2 = entry_of(items2, "xl/workbook.xml");
        const std::string ct2 = entry_of(items2, "[Content_Types].xml");
        const bool multi_ok = z2 && count_sheet_tags(wb2) == 3 &&
                              has_sheet(wb2, "Summary") && has_sheet(wb2, "Files") &&
                              has_sheet(wb2, "Folders") &&
                              !entry_of(items2, "xl/worksheets/sheet3.xml").empty() &&
                              ct2.find("/xl/worksheets/sheet3.xml") != std::string::npos;
        all = xst_check(multi_ok, report, "xlsx/sheets-multiview",
                        z2 ? ("bytes=" + std::to_string(book2.size())) : xerr) && all;

        // 3) append splices a new sheet into an existing workbook, keeping the
        // original sheet XML untouched.
        XlsxExportOptions x3;
        x3.sheet_name = "Second";
        x3.append = true;
        const std::string book3 = report_xlsx_ex(t, m, o, x3, book1, xerr);
        std::vector<std::pair<std::string, std::string>> items3;
        std::string zerr3;
        const bool z3 = !book3.empty() && xlsx_zip_entries(book3, items3, zerr3);
        const std::string wb3 = entry_of(items3, "xl/workbook.xml");
        const std::string rels3 = entry_of(items3, "xl/_rels/workbook.xml.rels");
        const std::string ct3 = entry_of(items3, "[Content_Types].xml");
        const bool append_ok = z3 && count_sheet_tags(wb3) == 2 &&
                               has_sheet(wb3, "Budget") && has_sheet(wb3, "Second") &&
                               entry_of(items3, "xl/worksheets/sheet1.xml") ==
                                   entry_of(items1, "xl/worksheets/sheet1.xml") &&
                               !entry_of(items3, "xl/worksheets/sheet2.xml").empty() &&
                               rels3.find("worksheets/sheet2.xml") != std::string::npos &&
                               ct3.find("/xl/worksheets/sheet2.xml") != std::string::npos;
        all = xst_check(append_ok, report, "xlsx/append-sheet",
                        z3 ? ("bytes=" + std::to_string(book3.size())) : xerr) && all;

        // 4) a name collision gets a suffix instead of replacing the sheet.
        const std::string book4 = report_xlsx_ex(t, m, o, x3, book3, xerr);
        std::vector<std::pair<std::string, std::string>> items4;
        std::string zerr4;
        const bool z4 = !book4.empty() && xlsx_zip_entries(book4, items4, zerr4);
        const std::string wb4 = entry_of(items4, "xl/workbook.xml");
        const bool suffix_ok = z4 && count_sheet_tags(wb4) == 3 &&
                               has_sheet(wb4, "Second (2)") &&
                               !entry_of(items4, "xl/worksheets/sheet3.xml").empty();
        all = xst_check(suffix_ok, report, "xlsx/append-unique-name",
                        z4 ? "Second (2) added" : xerr) && all;

        // 5) invalid sheet name and a non-zip append target are refused.
        XlsxExportOptions x5;
        x5.sheet_name = "bad[name";
        xerr.clear();
        const std::string bad1 = report_xlsx_ex(t, m, o, x5, "", xerr);
        all = xst_check(bad1.empty() && !xerr.empty() &&
                        xerr.find("invalid sheet name") != std::string::npos,
                        report, "xlsx/sheet-name-refused", xerr) && all;
        xerr.clear();
        const std::string bad2 = report_xlsx_ex(t, m, o, x3, "not a zip workbook", xerr);
        all = xst_check(bad2.empty() && !xerr.empty(), report,
                        "xlsx/append-corrupt-refused", xerr) && all;
    }
    return all;
}

} // namespace volundex
