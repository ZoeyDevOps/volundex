// Volundex - RTF report writer
// SPDX-License-Identifier: Apache-2.0
// A single {\rtf1 ...} document: font/colour tables, a title paragraph
// honouring ReportStyle::title, one bold bordered header row, one table row
// per selected node with right-aligned numeric cells, and a footer totals
// line. Sizes are formatted by report_tree_table() with style.unit (the same
// unit logic the CSV and text writers use); rows follow style.sort.
//
// No images, no merged cells, no nested tables - a flat one-table document
// that every Windows text consumer (Wordpad, Word, LibreOffice) opens
// natively. File names are escaped through rtf_escape(), so braces,
// backslashes, emoji and embedded newlines cannot break the document.
#include "rtf.h"
#include "report.h"
#include "common.h"
#include "volundex_version.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {
namespace {

// One \uN? escape: N is a signed 16-bit decimal as the RTF spec reads it
// (values above 32767 come out negative), and the '?' is the one fallback
// character \uc1 promises to non-Unicode readers.
void u_escape(std::string& o, const uint32_t cp) {
    const auto emit = [&](const uint32_t c16) {
        o += "\\u" + std::to_string((int)(int16_t)(uint16_t)c16) + "?";
    };
    if (cp > 0xFFFF) {
        const uint32_t u = cp - 0x10000;
        emit(0xD800 + (u >> 10));       // high surrogate
        emit(0xDC00 + (u & 0x3FF));     // low surrogate
    } else {
        emit(cp);
    }
}

} // namespace

std::string rtf_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 16);
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        if (c == '\\') { o += "\\\\"; ++i; continue; }
        if (c == '{')  { o += "\\{";  ++i; continue; }
        if (c == '}')  { o += "\\}";  ++i; continue; }
        if (c == '\t') { o += "\\tab "; ++i; continue; }
        if (c == '\r' && i + 1 < s.size() && s[i + 1] == '\n') {
            o += "\\par "; i += 2; continue;    // CRLF is one paragraph break
        }
        if (c == '\r' || c == '\n') { o += "\\par "; ++i; continue; }
        if (c < 0x20) { u_escape(o, c); ++i; continue; }   // other control bytes
        if (c < 0x80) { o.push_back((char)c); ++i; continue; }
        // A UTF-8 multi-byte sequence. An invalid lead or continuation byte is
        // escaped as its own byte value rather than dropped, so nothing in the
        // input is silently lost and the document stays well-formed.
        const auto cont = [&](const size_t k) {
            return i + k < s.size() && ((unsigned char)s[i + k] & 0xC0) == 0x80;
        };
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0 && cont(1)) { cp = c & 0x1Fu; len = 2; }
        else if ((c & 0xF0) == 0xE0 && cont(1) && cont(2)) { cp = c & 0x0Fu; len = 3; }
        else if ((c & 0xF8) == 0xF0 && cont(1) && cont(2) && cont(3)) { cp = c & 0x07u; len = 4; }
        if (len == 0) { u_escape(o, c); ++i; continue; }
        for (size_t k = 1; k < len; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3Fu);
        i += len;
        u_escape(o, cp);
    }
    return o;
}

std::string report_rtf(const Tree& t, const ReportMeta& m, const ReportOptions& o) {
    if (t.nodes.empty() || t.root >= t.nodes.size()) return {};
    const ReportTable tb = report_tree_table(t, o);
    const Node& root = t.nodes[t.root];
    const size_t cols = tb.headers.size();
    const std::string title =
        o.style.title.empty() ? std::string("Disk usage report") : o.style.title;

    std::string out;
    out.reserve(tb.rows.size() * (cols * 32 + 64) + 1024);

    out += "{\\rtf1\\ansi\\ansicpg1252\\deff0\\deftab720\\viewkind4\\uc1";
    out += "{\\fonttbl{\\f0\\froman\\fcharset0 Times New Roman;}"
           "{\\f1\\fswiss\\fcharset0 Arial;}"
           "{\\f2\\fmodern\\fcharset0 Consolas;}}";
    // 0=auto, 1=black text, 2=white, 3=header-rule grey, 4=header shading.
    out += "{\\colortbl;\\red0\\green0\\blue0;\\red255\\green255\\blue255;"
           "\\red203\\green208\\blue214;\\red243\\green244\\blue246;}";

    // Title + scan metadata + (when scoped) the selection line.
    out += "\\pard\\ql\\sa180{\\b\\fs32\\f1 " + rtf_escape(title) + "}\\par";
    out += "\\pard\\ql\\sa60\\fs16\\f1\\cf1 " + rtf_escape(m.root) +
           " \\bullet scanned " + rtf_escape(iso8601(m.scanned_unix)) +
           " by Volundex " VOLUNDEX_VERSION " (" + rtf_escape(m.engine) + ", " +
           rtf_escape(m.host) + ")\\par";
    if (!o.is_default())
        out += "\\pard\\ql\\sa60\\fs16\\f1\\cf1 Selection: " +
               rtf_escape(report_scope_label(o)) + "\\par";

    // Column geometry: wide cells for text columns, narrow for numbers.
    std::vector<int32_t> cx(cols);
    int32_t x = 0;
    for (size_t k = 0; k < cols; ++k) {
        x += (k < tb.numeric.size() && tb.numeric[k]) ? 1300 : 2900;
        cx[k] = x;
    }
    const auto rowd = [&](const bool header) {
        out += "\\trowd\\trgaph108\\trleft0";
        if (header)   // a boxed header row: rules above and below, grey
            out += "\\trbrdrt\\brdrs\\brdrw10\\brdrcf3"
                   "\\trbrdrb\\brdrs\\brdrw10\\brdrcf3";
        for (size_t k = 0; k < cols; ++k) {
            if (header) out += "\\clcbpat4";   // light shading behind the header
            out += "\\cellx" + std::to_string(cx[k]);
        }
    };

    // Header row: bold, shaded, bordered. Suppressed by no_headers exactly
    // like the CSV and text writers.
    if (!o.no_headers) {
        rowd(true);
        for (size_t k = 0; k < cols; ++k) {
            const bool num = k < tb.numeric.size() && tb.numeric[k];
            out += "\\pard\\intbl\\f1\\fs16";
            out += num ? "\\qr{\\b " : "\\ql{\\b ";
            out += rtf_escape(tb.headers[k]) + "}\\cell";
        }
        out += "\\row\n";
    }

    // Data rows: text cells left-aligned, numeric cells right-aligned.
    for (const auto& r : tb.rows) {
        rowd(false);
        for (size_t k = 0; k < cols; ++k) {
            const bool num = k < tb.numeric.size() && tb.numeric[k];
            out += "\\pard\\intbl\\f2\\fs16";
            out += num ? "\\qr " : "\\ql ";
            out += rtf_escape(k < r.size() ? r[k] : std::string()) + "\\cell";
        }
        out += "\\row\n";
    }

    // Footer totals in the same unit logic as the size columns.
    out += "\\pard\\sa180\\ql\\f1\\fs16\\cf1{\\b Totals: \\b0}" +
           std::to_string(tb.rows.size()) + " rows \\bullet size " +
           rtf_escape(report_format_bytes(root.size, o.style.unit)) +
           " \\bullet on disk " +
           rtf_escape(report_format_bytes(root.alloc, o.style.unit)) +
           " \\bullet " + std::to_string(root.files) + " files, " +
           std::to_string(root.dirs) + " folders\\par";
    out += "}";
    return out;
}

} // namespace volundex
