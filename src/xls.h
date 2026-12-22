// Volundex - legacy Excel 97 (BIFF8, .xls) writer
// SPDX-License-Identifier: Apache-2.0
// A from-scratch writer with no dependencies: the CFB/OLE2 compound-file
// container (header, FAT, mini FAT, directory, mini stream) and the Workbook
// stream (BOF/BOUNDSHEET/SST/ROW/NUMBER/LABELSST/EOF records) are both built
// here. Numbers travel as NUMBER records (IEEE doubles), strings through the
// shared string table referenced by LABELSST, exactly as the BIFF8 spec and
// every Excel/Calc reader expect.
//
// Byte-level provenance: the record field layouts were extracted from a
// reference workbook produced by xlwt (the Python port of John McNamara's
// Spreadsheet::WriteExcel), whose output opens in Excel 97-2019, and checked
// against xlrd 2.x, a strict independent BIFF8 reader. Outline levels ride in
// the ROW record's grbit bits 0-2, the same encoding xlwt uses for its
// outline groups, so Excel/Calc show collapsible +/- groups without any
// extra record.
//
// Limits enforced by the writer: 65,536 rows and 256 columns per sheet
// (BIFF8's hard limits), 7 outline levels, strings up to 32,767 characters,
// and sheet names that follow Excel's rules (see xls_valid_sheet_name).
#pragma once
#include "common.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

struct ReportMeta;
struct ReportOptions;

// One cell: either text (goes through the SST as a LABELSST cell) or a
// number (a NUMBER cell with the IEEE double). Deliberately minimal - the
// report layer above decides what each column carries.
struct XlsCell {
    enum Kind { Text, Number } kind = Text;
    std::string text;
    double number = 0.0;

    static XlsCell str(const std::string& s) {
        XlsCell c;
        c.kind = Text;
        c.text = s;
        return c;
    }
    static XlsCell num(double d) {
        XlsCell c;
        c.kind = Number;
        c.number = d;
        return c;
    }
};

// Column definition: header text plus a display width in characters.
struct XlsColumn {
    std::string title;
    uint16_t width_chars = 12;
    bool numeric = false;   // cosmetic only today; cells decide their own type
};

// One row of cells. `outline` is the BIFF8 outline level (0-7): rows below a
// deeper level than their predecessor collapse into a +/- group in Excel and
// Calc. `bold` selects the bold header font (XF 17 instead of 16).
struct XlsRow {
    std::vector<XlsCell> cells;
    uint8_t outline = 0;
    bool bold = false;
};

// One worksheet. `outline` marks the sheet as carrying outline groups (rows
// must then be in parent-before-child order for the groups to read
// correctly); the outline flag only changes the sheet's WSBOOL summary-above
// setting, the row levels themselves are always emitted.
struct XlsSheet {
    std::string name;
    std::vector<XlsColumn> columns;
    std::vector<XlsRow> rows;
    bool outline = false;
};

// BIFF8 hard limits the writer enforces (error out rather than corrupt).
constexpr size_t kXlsMaxRows = 65536;   // rows 0..65535
constexpr size_t kXlsMaxCols = 256;     // columns 0..255
constexpr size_t kXlsMaxOutline = 7;
constexpr size_t kXlsMaxStringChars = 32767;

// Excel's sheet-name rules: not empty, at most 31 characters (counted as
// UTF-8 code points), none of [] : * ? / \ anywhere, not exactly "History"
// (case-insensitive - Excel reserves it), no leading/trailing apostrophe.
// Names are additionally checked for uniqueness (case-insensitive) by
// xls_write; this function only validates a single name.
bool xls_valid_sheet_name(const std::string& name, std::string& err);

// Serialize a whole workbook. Every sheet must have a valid, pairwise unique
// name (validated first), at most kXlsMaxRows rows and kXlsMaxCols columns.
// On any violation the function returns an empty string and fills `err`
// (matching this codebase's writer conventions). The result is a complete
// CFB/OLE2 compound file: header D0 CF 11 E0 A1 B1 1A E1, one directory
// stream, one "Workbook" stream, and the mini-stream machinery for streams
// under the 4 KiB cutoff.
std::string xls_write(const std::vector<XlsSheet>& sheets, std::string& err);

// Modern .xlsx named sheets / append (parity row 183). The default
// single-sheet writer report_xlsx() in report.cpp is unchanged; this entry
// point adds:
//   - sheet_name: name the flat table sheet (default "Nodes") or the sheet
//     being appended;
//   - sheets: multi-view workbook with named "Summary", "Files" and "Folders"
//     sheets, same views as the .xls writer, case-insensitive tokens;
//   - append: splice the new sheet(s) into existing_bytes instead of
//     overwriting them. Every existing zip entry is copied, workbook.xml gets
//     a new <sheet>, workbook.xml.rels a new worksheet relationship and
//     [Content_Types].xml a new Override; a name collision gets a " (2)"-style
//     suffix so no sheet is ever replaced. Sheet names follow the same Excel
//     rules as .xls (xls_valid_sheet_name).
// Returns an empty string and fills err on any failure (invalid name, corrupt
// existing workbook, non-zip append target, oversized workbook).
struct XlsxExportOptions {
    std::vector<std::string> sheets;
    std::string sheet_name;
    bool append = false;
};

std::string report_xlsx_ex(const Tree& t, const ReportMeta& m, const ReportOptions& o,
                           const XlsxExportOptions& x, const std::string& existing_bytes,
                           std::string& err);

// Structural self-test, appended as PASS/FAIL lines to `report` in the same
// format the other suites use (see st_check in report.cpp). Parses its own
// output back through the CFB container and the BIFF record stream: header
// magic, FAT chain, directory entry for "Workbook", stream size, record walk,
// sheet count, row/cell counts, SST contents, outline levels and the
// sheet-name rules. Touches no files.
bool xls_selftest(std::string& report);

} // namespace volundex
