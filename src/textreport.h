// Volundex - fixed-width / delimiter-separated text report writer
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "report.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// ---------------------------------------------------------------------------
// TextOptions (parity row 180: /TEXT, fixed-width tab-separated)
// ---------------------------------------------------------------------------
// The default renders the TreeSize-style /TEXT layout: columns padded to a
// shared width and separated by tabs, with a header row. Switching the
// separator to comma/semicolon/space plus pad=false degenerates the writer
// into a plain delimited list.
enum class TextSep : uint8_t { Tab, Comma, Semicolon, Space };

struct TextOptions {
    TextSep separator = TextSep::Tab;  // field delimiter
    bool pad = true;                   // pad columns for fixed-width alignment
    std::vector<size_t> widths;        // per-column minimum width; empty = derive
    bool headers = true;               // header row on/off
    bool is_default() const {
        return separator == TextSep::Tab && pad && widths.empty() && headers;
    }
};

// Quoting rule (RFC 4180, generalised to the active separator): a field that
// contains the separator, a double quote, CR or LF is enclosed in double
// quotes and embedded quotes are doubled. A quoted field is emitted unpadded
// because it cannot keep the column aligned; every other field is padded to
// the column width (numeric columns right-aligned, text left-aligned).
//
// The title from ReportOptions::style is the first line when set; the size
// unit and sort order from the same struct are applied to the cells and row
// order by report_tree_table().
std::string report_text(const Tree& t, const ReportMeta& m, const ReportOptions& o,
                        const TextOptions& to);

// A per-view list (Extensions / Owners / Ages / Top files / Duplicates) as a
// standalone text table, reusing report_view_table()'s aggregation.
std::string report_view_text(const Tree& t, const ReportMeta& m, ReportView v,
                             const ReportViewOptions& vo, const ReportOptions& o,
                             const TextOptions& to);

// Any already-built cell grid as a standalone text table: the CLI's
// --view files/folders feeds it a report_tree_table() grid, the per-view
// writer above feeds it report_view_table(). Same padding/quoting rules.
std::string report_table_text(const ReportTable& tb, const ReportOptions& o,
                              const TextOptions& to);

// Historical-style entry points: tab-separated, padded, headers on, no title.
inline std::string report_text(const Tree& t, const ReportMeta& m,
                               const ReportOptions& o) {
    return report_text(t, m, o, TextOptions{});
}
inline std::string report_text(const Tree& t, const ReportMeta& m) {
    return report_text(t, m, ReportOptions{});
}

} // namespace volundex
