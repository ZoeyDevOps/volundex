// Volundex - fixed-width / delimiter-separated text report writer
// SPDX-License-Identifier: Apache-2.0
#include "textreport.h"
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

namespace volundex {
namespace {

char sep_char(TextSep s) {
    switch (s) {
        case TextSep::Comma:    return ',';
        case TextSep::Semicolon: return ';';
        case TextSep::Space:    return ' ';
        default:                return '\t';
    }
}

// RFC 4180 quoting, generalised to the active separator: quote when the field
// carries the separator itself, a double quote, CR or LF.
bool needs_quote(const std::string& s, char sep) {
    for (const char c : s) {
        if (c == sep || c == '"' || c == '\r' || c == '\n') return true;
    }
    return false;
}

void quoted_field(std::string& o, const std::string& s) {
    o.push_back('"');
    for (const char c : s) {
        if (c == '"') o += "\"\"";
        else o.push_back(c);
    }
    o.push_back('"');
}

void emit_field(std::string& o, const std::string& s, char sep, bool pad,
                size_t width, bool right_align) {
    if (needs_quote(s, sep)) {
        quoted_field(o, s);          // cannot be aligned; keep the data exact
        return;
    }
    if (pad && s.size() < width) {
        const size_t fill = width - s.size();
        if (right_align) o.append(fill, ' ');
        o += s;
        if (!right_align) o.append(fill, ' ');
    } else {
        o += s;
    }
}

// One table (headers + rows) into `o`. Shared by the tree writer and the
// per-view writer so both always agree on padding and quoting.
void render_text_table(std::string& o, const ReportTable& tb, const TextOptions& to,
                       const std::string& title) {
    const char sep = sep_char(to.separator);
    std::vector<size_t> w(tb.headers.size(), 0);
    if (to.pad) {
        for (size_t k = 0; k < w.size(); ++k) {
            w[k] = k < to.widths.size() ? to.widths[k] : 0;
            if (to.headers) w[k] = std::max(w[k], tb.headers[k].size());
            for (const auto& r : tb.rows) {
                if (!needs_quote(r[k], sep)) w[k] = std::max(w[k], r[k].size());
            }
        }
    }
    if (!title.empty()) {
        o += title;
        o.push_back('\n');
    }
    if (to.headers) {
        for (size_t k = 0; k < tb.headers.size(); ++k) {
            if (k) o.push_back(sep);
            emit_field(o, tb.headers[k], sep, to.pad, w[k], false);
        }
        o.push_back('\n');
    }
    for (const auto& r : tb.rows) {
        for (size_t k = 0; k < r.size(); ++k) {
            if (k) o.push_back(sep);
            emit_field(o, r[k], sep, to.pad, w[k], k < tb.numeric.size() && tb.numeric[k]);
        }
        o.push_back('\n');
    }
}

} // namespace

std::string report_text(const Tree& t, const ReportMeta& m, const ReportOptions& o,
                        const TextOptions& to) {
    (void)m;   // the text table carries no meta block; the title is the only prose
    const ReportTable tb = report_tree_table(t, o);
    std::string out;
    out.reserve(tb.rows.size() * (tb.headers.size() * 12 + 16) + 256);
    render_text_table(out, tb, to, o.style.title);
    return out;
}

std::string report_table_text(const ReportTable& tb, const ReportOptions& o,
                              const TextOptions& to) {
    std::string out;
    out.reserve(tb.rows.size() * (tb.headers.size() * 12 + 16) + 256);
    render_text_table(out, tb, to, o.style.title);
    return out;
}

std::string report_view_text(const Tree& t, const ReportMeta& m, ReportView v,
                             const ReportViewOptions& vo, const ReportOptions& o,
                             const TextOptions& to) {
    (void)m;
    return report_table_text(report_view_table(t, v, vo, o), o, to);
}

} // namespace volundex
