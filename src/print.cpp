// Volundex - Windows print spooler output for plain-text reports
// SPDX-License-Identifier: Apache-2.0
//
// See print.h for the design. Everything here is winspool + gdi32 + advapi32
// (the service check) - no other dependency. The harness main at the bottom
// (VOLUNDEX_PRINT_HARNESS) exists because cmd_selftest() in main.cpp owns the
// shipped suite and this file may not edit main.cpp.
#include "print.h"
#include "common.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winspool.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace volundex {
namespace {

// ---------------------------------------------------------------- limits
// A text report past this would spool an EMF job of comparable size; refuse
// before a single byte hits %SYSTEMROOT%\System32\spool\PRINTERS.
constexpr size_t kMaxTextBytes = size_t(256) << 20;   // 256 MiB
constexpr int kMaxPages = 20000;

// ---------------------------------------------------------------- string glue
std::wstring to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                                (int)s.size(), nullptr, 0);
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (n <= 0) {
        // Malformed UTF-8 must not fail a print: let the converter substitute.
        flags = 0;
        n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
        if (n <= 0) return {};
    }
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, flags, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                      nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n,
                        nullptr, nullptr);
    return s;
}

// A Win32 error as text, never empty: the numeric value is always there.
std::string win_err(DWORD e) {
    wchar_t* buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER |
                                       FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, e, 0, (LPWSTR)&buf, 0, nullptr);
    std::string s = "Win32 error " + std::to_string(e);
    if (buf) {
        if (n > 0) {
            std::string t = to_utf8(std::wstring(buf, n));
            while (!t.empty() &&
                   (t.back() == '\r' || t.back() == '\n' || t.back() == ' ' ||
                    t.back() == '.'))
                t.pop_back();
            if (!t.empty()) s += " (" + t + ")";
        }
        LocalFree(buf);
    }
    return s;
}

// ------------------------------------------------------- spooler service
std::string service_state_text(DWORD state) {
    switch (state) {
        case SERVICE_STOPPED:     return "STOPPED";
        case SERVICE_START_PENDING: return "START_PENDING";
        case SERVICE_STOP_PENDING:  return "STOP_PENDING";
        case SERVICE_RUNNING:     return "RUNNING";
        case SERVICE_CONTINUE_PENDING: return "CONTINUE_PENDING";
        case SERVICE_PAUSE_PENDING: return "PAUSE_PENDING";
        case SERVICE_PAUSED:      return "PAUSED";
        default:                  return "UNKNOWN(" + std::to_string(state) + ")";
    }
}

// Explicit, instant check of the Print Spooler service: OpenPrinterW against
// a stopped spooler reports a driver-shaped error that does not say "service
// stopped", and a fleet admin reading that at 2 a.m. needs the actual fix.
// When the service cannot even be opened (hardened SCM, non-Windows oddity)
// this returns true and the real spooler calls decide - the check must never
// turn a working print into a false refusal.
bool spooler_ready(std::string& err) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return true;
    SC_HANDLE svc = OpenServiceW(scm, L"Spooler", SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return true;
    }
    SERVICE_STATUS st{};
    const BOOL ok = QueryServiceStatus(svc, &st);
    const DWORD state = ok ? st.dwCurrentState : 0;
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    if (ok && state == SERVICE_RUNNING) return true;
    err = print_spooler_stopped_error(ok ? service_state_text(state) : "UNKNOWN");
    return false;
}

// ------------------------------------------------------- default printer
bool default_printer_w(std::wstring& name, std::string& err) {
    DWORD n = 0;
    GetDefaultPrinterW(nullptr, &n);
    if (n == 0) {
        err = "no default printer is configured; pass --printer NAME (installed "
              "queues are listed by the printer selector)";
        return false;
    }
    name.assign(n, L'\0');
    if (!GetDefaultPrinterW(name.data(), &n)) {
        err = "cannot read the default printer: " + win_err(GetLastError());
        return false;
    }
    name.resize(wcslen(name.c_str()));
    return true;
}

// ------------------------------------------------------- abort callback
// The one hook GDI gives an app to stop a job mid-flight: polled between GDI
// calls, returning FALSE makes the spooler drop the job. Thread-local so two
// prints on two threads cannot see each other's flag.
thread_local const std::atomic<bool>* t_print_cancel = nullptr;

BOOL CALLBACK print_abort_proc(HDC, int) {
    if (t_print_cancel && t_print_cancel->load(std::memory_order_relaxed))
        return FALSE;
    return TRUE;
}

// ------------------------------------------------------- page renderer
// One page: StartPage, re-set all DC state (the driver resets it per page),
// draw the repeated header, this page's slice of body lines and the footer,
// EndPage. False + err when the driver rejects a call.
bool draw_page(HDC dc, HFONT font, HFONT bold_font, int page, int pages, int text_page,
               const PrintPageGrid& g, const PrintPageBox& box, const PrintTextMetrics& tm,
               const std::vector<std::string>& lines, const std::wstring& header_w,
               const PrintOptions& opt, std::string& err) {
    if (StartPage(dc) <= 0) {
        err = "the printer rejected StartPage: " + win_err(GetLastError());
        return false;
    }
    SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0, 0, 0));
    SetTextAlign(dc, TA_LEFT | TA_TOP);

    const int slots = g.body_lines + g.header_lines * 2 + g.footer_lines;
    int slot = 0;
    if (!header_w.empty()) {
        SelectObject(dc, opt.bold && bold_font ? bold_font : font);
        if (opt.color) SetTextColor(dc, RGB(31, 78, 140));
        TextOutW(dc, box.x0_px, box.y0_px, header_w.c_str(), (int)header_w.size());
        SelectObject(dc, font);
        SetTextColor(dc, RGB(0, 0, 0));
        slot = g.header_lines * 2;   // header line + one blank separator
    }
    const size_t begin = (size_t)(text_page - 1) * (size_t)g.body_lines;
    const size_t end = std::min(lines.size(), begin + (size_t)g.body_lines);
    for (size_t i = begin; i < end; ++i, ++slot) {
        if (lines[i].empty()) continue;
        const std::wstring w = to_wide(lines[i]);
        if (w.empty()) continue;
        const bool is_header = (int)i == opt.table_header_line;
        const bool is_title = !is_header && i == 0 && opt.table_header_line > 0;
        const bool is_dir = print_line_is_dir_row(lines[i]);
        HFONT use = font;
        COLORREF col = RGB(0, 0, 0);
        if (opt.bold && (is_header || is_title || is_dir) && bold_font) use = bold_font;
        if (opt.color) {
            if (is_title || is_header) col = RGB(31, 78, 140);
            else if (is_dir) col = RGB(20, 104, 72);
            else col = RGB(0, 0, 0);
        }
        SelectObject(dc, use);
        SetTextColor(dc, col);
        TextOutW(dc, box.x0_px, box.y0_px + slot * tm.line_h_px, w.c_str(),
                 (int)w.size());
    }
    SelectObject(dc, font);
    if (opt.color) SetTextColor(dc, RGB(110, 118, 128));
    else SetTextColor(dc, RGB(0, 0, 0));
    wchar_t footer[64];
    swprintf(footer, 64, L"Page %d of %d", page, pages);
    TextOutW(dc, box.x0_px, box.y0_px + (slots - 1) * tm.line_h_px, footer,
             (int)wcslen(footer));
    if (EndPage(dc) <= 0) {
        err = "the printer rejected EndPage: " + win_err(GetLastError());
        return false;
    }
    return true;
}

// The chart page (row 190 graphics): title, a labelled horizontal bar per
// top-level child, filled rectangles, baseline and a value label. Drawn with
// GDI on the same printer DC the text pages use.
bool draw_chart_page(HDC dc, HFONT font, HFONT bold_font, int page, int pages,
                     const PrintPageBox& box, const PrintTextMetrics& tm,
                     const PrintOptions& opt, std::string& err) {
    if (StartPage(dc) <= 0) {
        err = "the printer rejected StartPage: " + win_err(GetLastError());
        return false;
    }
    SelectObject(dc, opt.bold && bold_font ? bold_font : font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, opt.color ? RGB(31, 78, 140) : RGB(0, 0, 0));
    SetTextAlign(dc, TA_LEFT | TA_TOP);
    const wchar_t* title = L"Size distribution (top-level children)";
    TextOutW(dc, box.x0_px, box.y0_px, title, (int)wcslen(title));
    SelectObject(dc, font);
    SetTextColor(dc, RGB(0, 0, 0));

    const double line_h = std::max(12, tm.line_h_px);
    const double top = box.y0_px + line_h * 2.2;
    const double avail = std::max(0.0, (double)box.height_px - line_h * 3.2);
    const int n = (int)opt.bars.size();
    const double row_h = n > 0 ? std::min(44.0, avail / n) : 0;
    const double label_w = std::min((double)box.width_px * 0.34, (double)tm.char_w_px * 34.0);
    const double value_w = std::min((double)box.width_px * 0.24, (double)tm.char_w_px * 24.0);
    const double plot_x = box.x0_px + label_w;
    const double plot_w = std::max(20.0, (double)box.width_px - label_w - value_w);
    const COLORREF palette[] = {RGB(79, 140, 255), RGB(57, 197, 163), RGB(224, 172, 69),
                                RGB(220, 104, 88), RGB(155, 130, 232), RGB(88, 168, 220),
                                RGB(180, 200, 90), RGB(210, 120, 180)};
    for (int i = 0; i < n; ++i) {
        const PrintBar& b = opt.bars[(size_t)i];
        const double y = top + i * row_h;
        const double bar_h = std::max(4.0, row_h * 0.55);
        const double bar_y = y + (row_h - bar_h) / 2.0;
        const double fr = std::clamp(b.fraction, 0.0, 1.0);
        const double bw = std::max(1.0, plot_w * fr);
        // label
        std::wstring lw = to_wide(b.label);
        if ((int)lw.size() > 34) lw = lw.substr(0, 33) + L"\u2026";
        TextOutW(dc, box.x0_px, (int)(bar_y + (bar_h - line_h) / 2.0), lw.c_str(),
                 (int)lw.size());
        // bar (filled rectangle with a border)
        RECT rc{(LONG)plot_x, (LONG)bar_y, (LONG)(plot_x + bw), (LONG)(bar_y + bar_h)};
        const COLORREF fill = opt.color ? palette[(size_t)i % (sizeof palette / sizeof palette[0])]
                                        : RGB(120, 128, 138);
        HBRUSH br = CreateSolidBrush(fill);
        FillRect(dc, &rc, br);
        DeleteObject(br);
        FrameRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        // value at the end of the bar
        const std::wstring vw = to_wide(b.value);
        TextOutW(dc, (int)(plot_x + bw + 6), (int)(bar_y + (bar_h - line_h) / 2.0),
                 vw.c_str(), (int)vw.size());
    }
    // Baseline and quarter grid marks.
    HPEN pen = CreatePen(PS_SOLID, 1, opt.color ? RGB(70, 84, 98) : RGB(160, 166, 172));
    HGDIOBJ oldpen = SelectObject(dc, pen);
    MoveToEx(dc, (int)plot_x, (int)top, nullptr);
    LineTo(dc, (int)plot_x, (int)(top + n * row_h));
    for (int g = 1; g <= 4; ++g) {
        const int gx = (int)(plot_x + plot_w * g / 4.0);
        MoveToEx(dc, gx, (int)top, nullptr);
        LineTo(dc, gx, (int)(top + n * row_h));
    }
    SelectObject(dc, oldpen);
    DeleteObject(pen);
    if (opt.bars.empty()) {
        const wchar_t* none = L"(no child data for a chart)";
        TextOutW(dc, box.x0_px, (int)top, none, (int)wcslen(none));
    }
    wchar_t footer[64];
    swprintf(footer, 64, L"Page %d of %d", page, pages);
    SetTextColor(dc, opt.color ? RGB(110, 118, 128) : RGB(0, 0, 0));
    TextOutW(dc, box.x0_px, box.y0_px + box.height_px - tm.line_h_px, footer,
             (int)wcslen(footer));
    if (EndPage(dc) <= 0) {
        err = "the printer rejected EndPage: " + win_err(GetLastError());
        return false;
    }
    return true;
}

// The spooler's own view of the finished job, so the caller reports facts
// ("printed 3/3, PRINTED") rather than a bare ok. A fast job is typically
// already gone from the queue when EndDoc returns - that is success.
std::string job_status_text(HANDLE hp, DWORD job_id, DWORD* total_pages) {
    DWORD need = 0;
    GetJobW(hp, job_id, 1, nullptr, 0, &need);
    if (need == 0) {
        if (total_pages) *total_pages = 0;
        return "finished (job no longer in the queue)";
    }
    std::vector<uint8_t> buf(need);
    if (!GetJobW(hp, job_id, 1, buf.data(), need, &need)) {
        if (total_pages) *total_pages = 0;
        return "finished (job already removed from the queue)";
    }
    const JOB_INFO_1W* j = (const JOB_INFO_1W*)buf.data();
    if (total_pages) *total_pages = j->TotalPages;
    std::string s;
    const struct { DWORD bit; const char* name; } bits[] = {
        {JOB_STATUS_PAUSED, "paused"},
        {JOB_STATUS_ERROR, "error"},
        {JOB_STATUS_DELETING, "deleting"},
        {JOB_STATUS_SPOOLING, "spooling"},
        {JOB_STATUS_PRINTING, "printing"},
        {JOB_STATUS_OFFLINE, "printer offline"},
        {JOB_STATUS_PAPEROUT, "out of paper"},
        {JOB_STATUS_PRINTED, "printed"},
        {JOB_STATUS_DELETED, "deleted"},
        {JOB_STATUS_BLOCKED_DEVQ, "blocked"},
        {JOB_STATUS_USER_INTERVENTION, "user intervention"},
        {JOB_STATUS_RESTART, "restarted"},
        {JOB_STATUS_COMPLETE, "complete"},
    };
    for (const auto& b : bits) {
        if (j->Status & b.bit) {
            if (!s.empty()) s += "+";
            s += b.name;
        }
    }
    if (s.empty()) s = "queued";
    s += "; pages " + std::to_string(j->PagesPrinted) + "/" +
         std::to_string(j->TotalPages);
    return s;
}

// ------------------------------------------------------- shared cleanup
struct PrintGuard {
    HANDLE hp = nullptr;
    HDC dc = nullptr;
    HFONT font = nullptr;
    HFONT bold_font = nullptr;
    ~PrintGuard() {
        if (dc) DeleteDC(dc);
        if (font) DeleteObject(font);
        if (bold_font) DeleteObject(bold_font);
        if (hp) ClosePrinter(hp);
    }
};

HFONT create_print_font(const PrintOptions& o, int dpi_y, bool bold) {
    const std::wstring face =
        to_wide(o.font_face.empty() ? std::string("Consolas") : o.font_face);
    // FIXED_PITCH | FF_MODERN: a text report must keep its columns aligned, so
    // a proportional face request is snapped to a monospace substitute.
    return CreateFontW(print_font_height_px(o.font_points, dpi_y), 0, 0, 0,
                       bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                       FIXED_PITCH | FF_MODERN, face.c_str());
}

} // namespace

std::vector<PrintBar> print_make_bars(
    std::vector<std::pair<std::string, uint64_t>> items, uint64_t total,
    size_t max_bars) {
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    if (items.size() > max_bars) items.resize(max_bars);
    uint64_t maxv = 0;
    for (const auto& it : items) maxv = std::max(maxv, it.second);
    std::vector<PrintBar> bars;
    bars.reserve(items.size());
    for (const auto& it : items) {
        PrintBar b;
        b.label = it.first;
        b.bytes = it.second;
        b.fraction = maxv ? (double)it.second / (double)maxv : 0.0;
        const double pct = total ? 100.0 * (double)it.second / (double)total : 0.0;
        char vb[96];
        snprintf(vb, sizeof vb, "%s (%.1f%%)", human_bytes(it.second).c_str(), pct);
        b.value = vb;
        bars.push_back(std::move(b));
    }
    return bars;
}

bool print_line_is_dir_row(const std::string& line) {
    if (line.size() < 5) return false;
    // The default text table separates cells with tabs; accept the other
    // separators the text writer supports too so bold/colour survives them.
    for (const char sep : {'\t', ',', ';', ' '}) {
        std::string cell;
        cell.push_back(sep);
        cell += "dir";
        cell.push_back(sep);
        if (line.find(cell) != std::string::npos) return true;
    }
    return false;
}

// ------------------------------------------------------------------ layout
int print_font_height_px(int points, int dpi) {
    if (dpi <= 0) dpi = 96;
    return -((points * dpi + 36) / 72);   // negative cell height, half up
}

PrintPageBox print_content_box(const PrintOptions& o, int dpi_x, int dpi_y,
                               int printable_w_px, int printable_h_px) {
    const double ml = o.margin_left_mm >= 0 ? o.margin_left_mm : o.margin_mm;
    const double mr = o.margin_right_mm >= 0 ? o.margin_right_mm : o.margin_mm;
    const double mt = o.margin_top_mm >= 0 ? o.margin_top_mm : o.margin_mm;
    const double mb = o.margin_bottom_mm >= 0 ? o.margin_bottom_mm : o.margin_mm;
    const auto px = [](double mm, int dpi) {
        return (int)((mm * dpi / 25.4) + 0.5);
    };
    PrintPageBox b;
    b.x0_px = px(ml, dpi_x);
    b.y0_px = px(mt, dpi_y);
    b.width_px = std::max(0, printable_w_px - px(ml, dpi_x) - px(mr, dpi_x));
    b.height_px = std::max(0, printable_h_px - px(mt, dpi_y) - px(mb, dpi_y));
    return b;
}

PrintPageGrid print_page_grid(const PrintOptions& o, const PrintPageBox& box,
                              const PrintTextMetrics& tm, std::string* err) {
    PrintPageGrid g;
    g.header_lines = o.header.empty() ? 0 : 1;
    g.footer_lines = 1;
    const auto fail = [&](const std::string& why) {
        if (err) *err = why;
        return g;   // ok stays false
    };
    if (tm.line_h_px <= 0 || tm.char_w_px <= 0)
        return fail("the printer reported an unusable font cell");
    const int slots = box.height_px / tm.line_h_px;
    const int reserved = g.header_lines * 2 + g.footer_lines;
    if (slots <= reserved)
        return fail("the margins and font size leave no line for text (" +
                    std::to_string(slots) + " line slot(s) on the page)");
    g.body_lines = slots - reserved;
    g.chars_per_line = box.width_px / tm.char_w_px;
    if (g.chars_per_line < 8)
        return fail("the margins and font size leave no room for a readable "
                    "line width (" + std::to_string(g.chars_per_line) +
                    " characters)");
    g.ok = true;
    return g;
}

int print_total_pages(const PrintPageGrid& g, size_t body_line_count) {
    if (g.body_lines <= 0) return 1;
    // A document with no text lines still prints one page (header + footer).
    return std::max(1, (int)((body_line_count + (size_t)g.body_lines - 1) /
                             (size_t)g.body_lines));
}

std::vector<std::string> print_wrap_lines(const std::string& text,
                                          int chars_per_line) {
    std::vector<std::string> out;
    const bool wrap = chars_per_line > 0;
    const size_t width = wrap ? (size_t)chars_per_line : 0;
    std::string line;
    auto emit = [&](const std::string& s) {
        if (!wrap || s.size() <= width) {
            out.push_back(s);
            return;
        }
        size_t start = 0;
        while (start < s.size()) {
            size_t chunk = std::min(width, s.size() - start);
            if (start + chunk < s.size()) {
                // Prefer the last space inside the window (a break point that
                // is not the whole remaining text): break on it and drop it.
                // Paths without spaces hard-break at the full width.
                const size_t brk = s.find_last_of(' ', start + chunk - 1);
                if (brk != std::string::npos && brk > start) chunk = brk - start;
            }
            out.push_back(s.substr(start, chunk));
            start += chunk;
            if (start < s.size() && s[start] == ' ') ++start;
        }
    };
    for (const char c : text) {
        if (c == '\r') continue;
        if (c == '\n') {
            emit(line);
            line.clear();
            continue;
        }
        if (c == '\t') {
            line.append(4, ' ');
            continue;
        }
        line.push_back(c);
    }
    emit(line);   // a trailing newline ends a real (possibly empty) line
    return out;
}

bool print_size_check(size_t text_bytes, int estimated_pages, std::string& err) {
    if (text_bytes > kMaxTextBytes) {
        err = "document too large for the print spooler (" +
              std::to_string(text_bytes >> 20) +
              " MiB of text); write an HTML/PDF/XLSX export or narrow the "
              "report instead";
        return false;
    }
    if (estimated_pages > kMaxPages) {
        err = "document too large for the print spooler (" +
              std::to_string(estimated_pages) + " pages, limit " +
              std::to_string(kMaxPages) +
              "); narrow the report or raise the font size";
        return false;
    }
    err.clear();
    return true;
}

std::string print_unknown_printer_error(const std::string& name,
                                        const std::vector<std::string>& have) {
    if (have.empty())
        return "unknown printer '" + name +
               "': no printers are installed on this machine";
    std::string list;
    for (size_t i = 0; i < have.size(); ++i) {
        if (i) list += ", ";
        list += have[i];
    }
    return "unknown printer '" + name + "'. Installed printers: " + list;
}

std::string print_spooler_stopped_error(const std::string& service_state) {
    return "the Windows Print Spooler service is not running (state " +
           service_state + "); start it with: net start spooler";
}

bool print_parse_printer_list(const void* enum4_buf, uint32_t count,
                              std::vector<std::string>& out) {
    out.clear();
    if (count == 0) return true;
    if (!enum4_buf) return false;
    const PRINTER_INFO_4W* arr = (const PRINTER_INFO_4W*)enum4_buf;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (!arr[i].pPrinterName) return false;
        out.push_back(to_utf8(arr[i].pPrinterName));
    }
    return true;
}

// ------------------------------------------------------------------ spooler
bool print_available_printers(std::vector<std::string>& out, std::string& err) {
    out.clear();
    err.clear();
    DWORD needed = 0, returned = 0;
    if (!EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr,
                       4, nullptr, 0, &needed, &returned) &&
        GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        err = "cannot enumerate printers: " + win_err(GetLastError()) +
              " (is the Print Spooler service running?)";
        return false;
    }
    std::vector<uint8_t> buf(needed);
    if (!EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr,
                       4, buf.data(), needed, &needed, &returned)) {
        err = "cannot enumerate printers: " + win_err(GetLastError());
        return false;
    }
    if (!print_parse_printer_list(buf.data(), returned, out)) {
        err = "the printer list returned by the spooler is malformed";
        return false;
    }
    std::sort(out.begin(), out.end());
    return true;
}

bool print_default_printer(std::string& name_utf8, std::string& err) {
    std::wstring w;
    if (!default_printer_w(w, err)) return false;
    name_utf8 = to_utf8(w);
    return true;
}

bool print_text_document(const std::string& text, const PrintOptions& o,
                         PrintJobInfo* job, std::string& err,
                         const std::atomic<bool>* cancel) {
    if (job) *job = PrintJobInfo{};
    err.clear();

    // ---- refusals that must happen before anything touches the spooler
    if (o.font_points < 1 || o.font_points > 500) {
        err = "invalid font size " + std::to_string(o.font_points) + " pt (1-500)";
        return false;
    }
    if (o.margin_mm < 0 || o.margin_left_mm < -1 || o.margin_right_mm < -1 ||
        o.margin_top_mm < -1 || o.margin_bottom_mm < -1) {
        err = "invalid margins (negative)";
        return false;
    }
    std::string serr;
    if (!print_size_check(text.size(), 0, serr)) {
        err = serr;
        return false;
    }
    if (!spooler_ready(err)) return false;

    // ---- resolve the queue, naming the alternatives on a bad name
    std::vector<std::string> have;
    if (!print_available_printers(have, err)) return false;
    if (have.empty()) {
        err = "no printers are installed on this machine (install one, or "
              "print to 'Microsoft Print to PDF')";
        return false;
    }
    std::wstring wname;
    if (o.printer.empty()) {
        if (!default_printer_w(wname, err)) return false;
        // A stale default (deleted queue): fall back to the first installed.
        const std::string def = to_utf8(wname);
        const bool known = std::find_if(have.begin(), have.end(),
                                        [&](const std::string& s) {
                                            return _stricmp(s.c_str(), def.c_str()) == 0;
                                        }) != have.end();
        if (!known) wname = to_wide(have[0]);
    } else {
        const bool known = std::find_if(have.begin(), have.end(),
                                        [&](const std::string& s) {
                                            return _stricmp(s.c_str(), o.printer.c_str()) == 0;
                                        }) != have.end();
        if (!known) {
            err = print_unknown_printer_error(o.printer, have);
            return false;
        }
        wname = to_wide(o.printer);
    }
    const std::string name_utf8 = to_utf8(wname);

    PrintGuard guard;
    if (!OpenPrinterW((LPWSTR)wname.c_str(), &guard.hp, nullptr)) {
        err = "cannot open printer '" + name_utf8 + "': " + win_err(GetLastError());
        return false;
    }

    // ---- DEVMODE: orientation is the one setting we override
    std::vector<uint8_t> dmbuf;
    DEVMODEW* pdm = nullptr;
    const LONG dmsz = DocumentPropertiesW(nullptr, guard.hp, (LPWSTR)wname.c_str(),
                                          nullptr, nullptr, 0);
    if (dmsz >= (LONG)sizeof(DEVMODEW)) {
        dmbuf.assign((size_t)dmsz, 0);
        pdm = (DEVMODEW*)dmbuf.data();
        if (DocumentPropertiesW(nullptr, guard.hp, (LPWSTR)wname.c_str(), pdm,
                                nullptr, DM_OUT_BUFFER) != IDOK) {
            pdm = nullptr;
        }
    }
    if (pdm) {
        pdm->dmFields |= DM_ORIENTATION;
        pdm->dmOrientation = o.orientation == PrintOrientation::landscape
                                 ? DMORIENT_LANDSCAPE
                                 : DMORIENT_PORTRAIT;
        // Let the driver validate our override and fix dependent fields.
        DocumentPropertiesW(nullptr, guard.hp, (LPWSTR)wname.c_str(), pdm, pdm,
                            DM_IN_BUFFER | DM_OUT_BUFFER);
    }

    guard.dc = CreateDCW(L"WINSPOOL", wname.c_str(), nullptr, pdm);
    if (!guard.dc) {
        err = "cannot create a device context for printer '" + name_utf8 + "'" +
              (pdm ? "" : " (no usable DEVMODE from the driver)");
        return false;
    }
    const int horz = GetDeviceCaps(guard.dc, HORZRES);
    const int vert = GetDeviceCaps(guard.dc, VERTRES);
    const int dx = GetDeviceCaps(guard.dc, LOGPIXELSX);
    const int dy = GetDeviceCaps(guard.dc, LOGPIXELSY);
    if (horz <= 0 || vert <= 0 || dx <= 0 || dy <= 0) {
        err = "printer '" + name_utf8 + "' reported no usable page geometry";
        return false;
    }

    guard.font = create_print_font(o, dy, false);
    if (!guard.font) {
        err = "cannot create the print font '" + o.font_face + "'";
        return false;
    }
    if (o.bold) {
        guard.bold_font = create_print_font(o, dy, true);
        if (!guard.bold_font) {
            err = "cannot create the bold print font '" + o.font_face + "'";
            return false;
        }
    }
    SelectObject(guard.dc, guard.font);
    TEXTMETRICW wtm{};
    if (!GetTextMetricsW(guard.dc, &wtm) || wtm.tmAveCharWidth <= 0 ||
        wtm.tmHeight <= 0) {
        err = "printer '" + name_utf8 + "' reported unusable font metrics";
        return false;
    }
    // tmHeight + tmExternalLeading: the real line pitch, including the gap so
    // lines never touch. For a fixed-pitch face tmAveCharWidth is exact.
    const PrintTextMetrics tm{wtm.tmAveCharWidth,
                              wtm.tmHeight + wtm.tmExternalLeading};

    // ---- pagination before the first spooler byte
    const PrintPageBox box = print_content_box(o, dx, dy, horz, vert);
    std::string gerr;
    const PrintPageGrid grid = print_page_grid(o, box, tm, &gerr);
    if (!grid.ok) {
        err = "printer '" + name_utf8 + "': " + gerr;
        return false;
    }
    const std::vector<std::string> lines = print_wrap_lines(text, grid.chars_per_line);
    const int text_pages = print_total_pages(grid, lines.size());
    const bool chart_page = !o.bars.empty();
    const int pages = text_pages + (chart_page ? 1 : 0);
    if (!print_size_check(text.size(), pages, serr)) {
        err = serr;
        return false;
    }

    // ---- the job
    DOCINFOW di{};
    di.cbSize = sizeof di;
    const std::wstring wdoc =
        to_wide(o.doc_name.empty() ? std::string("Volundex report") : o.doc_name);
    di.lpszDocName = wdoc.c_str();
    std::wstring wout;
    if (!o.output_file.empty()) {
        wout = to_wide(o.output_file);
        di.lpszOutput = wout.c_str();
    }
    t_print_cancel = cancel;
    SetAbortProc(guard.dc, print_abort_proc);
    const int job_id = StartDocW(guard.dc, &di);
    if (job_id <= 0) {
        t_print_cancel = nullptr;
        err = "the print spooler refused the job for '" + name_utf8 +
              "': " + win_err(GetLastError());
        return false;
    }

    const std::wstring header_w = to_wide(o.header);
    bool ok = true;
    const int chart_offset = chart_page ? 1 : 0;
    for (int p = 1; p <= pages && ok; ++p) {
        if (chart_page && p == 1)
            ok = draw_chart_page(guard.dc, guard.font, guard.bold_font, p, pages, box, tm,
                                 o, err);
        else
            ok = draw_page(guard.dc, guard.font, guard.bold_font, p, pages, p - chart_offset,
                           grid, box, tm, lines, header_w, o, err);
    }
    if (ok && EndDoc(guard.dc) <= 0) {
        ok = false;
        if (cancel && cancel->load(std::memory_order_relaxed))
            err = "the print job was cancelled";
        else
            err = "the print spooler failed to finish the job for '" +
                  name_utf8 + "': " + win_err(GetLastError());
    }
    if (!ok && cancel && cancel->load(std::memory_order_relaxed) && err.empty())
        err = "the print job was cancelled";
    t_print_cancel = nullptr;

    if (job) {
        job->job_id = (uint32_t)job_id;
        job->pages = pages;
        job->printer = name_utf8;
        job->final_status = ok
                                ? job_status_text(guard.hp, (DWORD)job_id, nullptr)
                                : (err.empty() ? std::string("failed") : err);
    }
    return ok;
}

// ------------------------------------------------------------------ selftest
bool print_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };
    auto eq = [](const std::vector<std::string>& got, size_t n) {
        return got.size() == n;
    };

    // ---- wrapping: the cases a directory tree actually produces
    check("wrap/short-untouched", eq(print_wrap_lines("hello", 10), 1) &&
                                      print_wrap_lines("hello", 10)[0] == "hello");
    {
        const auto w = print_wrap_lines("C:\\very\\deep\\folder\\with\\a\\long-path.bin", 10);
        bool hard = true;
        for (const auto& l : w) hard = hard && l.size() <= 10;
        check("wrap/long-path-hard-break", w.size() == 4 && hard,
              "lines " + std::to_string(w.size()));
    }
    check("wrap/space-preferred",
          print_wrap_lines("aaa bbb ccc", 7) ==
              std::vector<std::string>({"aaa", "bbb ccc"}));
    check("wrap/no-space-when-short",
          print_wrap_lines("aaa bbb", 10).size() == 1);
    check("wrap/tab-expanded",
          print_wrap_lines("\tx", 10)[0] == "    x");
    check("wrap/cr-dropped",
          print_wrap_lines("a\r\nb", 10) == std::vector<std::string>({"a", "b"}));
    check("wrap/disabled", print_wrap_lines(std::string(80, 'x'), 0).size() == 1);
    check("wrap/empty-text", print_wrap_lines("", 10).size() == 1);
    check("wrap/newline-ends-line",
          print_wrap_lines("a\n", 10).size() == 2);

    // ---- pagination arithmetic: point size, margins, line slots
    check("font-height/10pt-96dpi", print_font_height_px(10, 96) == -13);
    check("font-height/10pt-300dpi", print_font_height_px(10, 300) == -42);
    check("font-height/12pt-96dpi", print_font_height_px(12, 96) == -16);
    {
        // A4 portrait at 300 dpi: 2481 x 3507 printable, 15 mm margins.
        PrintOptions o;
        const PrintPageBox b = print_content_box(o, 300, 300, 2481, 3507);
        check("box/margins-mm", b.x0_px == 177 && b.y0_px == 177 &&
                                    b.width_px == 2127 && b.height_px == 3153,
              std::to_string(b.x0_px) + "," + std::to_string(b.width_px));
        PrintOptions huge;
        huge.margin_mm = 100;
        check("box/oversized-margins-clamp",
              print_content_box(huge, 96, 96, 200, 200).width_px == 0 &&
                  print_content_box(huge, 96, 96, 200, 200).height_px == 0);
        PrintOptions lo;
        lo.margin_left_mm = 5;
        const PrintPageBox lb =
            print_content_box(lo, 300, 300, 2481, 3507);
        check("box/per-side-override",
              lb.x0_px == 59 && lb.width_px == 2481 - 59 - 177);
    }
    {
        PrintOptions o;
        o.header = "Volundex";
        const PrintPageBox b{0, 0, 2127, 3153};
        const PrintPageGrid g = print_page_grid(o, b, PrintTextMetrics{12, 30});
        check("grid/header-page", g.ok && g.chars_per_line == 177 &&
                                      g.body_lines == 102 && g.header_lines == 1,
              std::to_string(g.body_lines));
        o.header.clear();
        const PrintPageGrid g2 = print_page_grid(o, b, PrintTextMetrics{12, 30});
        check("grid/no-header", g2.ok && g2.body_lines == 104,
              std::to_string(g2.body_lines));
        PrintOptions tiny;
        tiny.header = "h";
        std::string err;
        const PrintPageGrid g3 =
            print_page_grid(tiny, PrintPageBox{0, 0, 2127, 60}, PrintTextMetrics{12, 30}, &err);
        check("grid/too-few-slots", !g3.ok && !err.empty(), err);
        std::string err2;
        const PrintPageGrid g4 =
            print_page_grid(tiny, PrintPageBox{0, 0, 50, 3153}, PrintTextMetrics{10, 30}, &err2);
        check("grid/too-narrow", !g4.ok && !err2.empty(), err2);
    }
    {
        PrintPageGrid g;
        g.body_lines = 102;
        g.ok = true;
        check("pages/one", print_total_pages(g, 1) == 1);
        check("pages/exact", print_total_pages(g, 102) == 1);
        check("pages/spill", print_total_pages(g, 103) == 2);
        check("pages/empty", print_total_pages(g, 0) == 1);
    }

    // ---- refusals, pinned as text
    {
        std::string err;
        check("size/ok", print_size_check(1000, 5, err) && err.empty());
        check("size/text-cap",
              !print_size_check((size_t(256) << 20) + 1, 1, err) &&
                  err.find("too large") != std::string::npos,
              err);
        check("size/text-at-cap", print_size_check(size_t(256) << 20, 1, err));
        check("size/page-cap",
              !print_size_check(1000, kMaxPages + 1, err) &&
                  err.find("too large") != std::string::npos,
              err);
        // The constants must agree with the messages the refusals quote.
        check("size/constants-visible", kMaxTextBytes == (size_t(256) << 20) &&
                                            kMaxPages == 20000);
    }
    check("unknown-printer/none-installed",
          print_unknown_printer_error("HP Laser", {})
              .find("no printers are installed") != std::string::npos);
    check("unknown-printer/names-alternatives",
          print_unknown_printer_error("HP Laser", {"Microsoft Print to PDF", "Fax"})
              .find("Installed printers: Microsoft Print to PDF, Fax") !=
              std::string::npos);
    check("spooler-stopped/message",
          print_spooler_stopped_error("STOPPED")
                  .find("net start spooler") != std::string::npos &&
              print_spooler_stopped_error("STOPPED").find("STOPPED") !=
                  std::string::npos);

    // ---- the abort callback: the cancelled-job path
    {
        std::atomic<bool> cancel{false};
        t_print_cancel = &cancel;
        check("abort/continue", print_abort_proc(nullptr, 0) == TRUE);
        cancel.store(true);
        check("abort/cancels", print_abort_proc(nullptr, 0) == FALSE);
        t_print_cancel = nullptr;
        check("abort/unset-continues", print_abort_proc(nullptr, 0) == TRUE);
    }

    // ---- the printer-list parser against a synthetic EnumPrinters buffer
    {
        const std::vector<std::wstring> names = {L"Microsoft Print to PDF",
                                                 L"Fax",
                                                 L"\\\\srv\\Laser 4250"};
        size_t str_bytes = 0;
        for (const auto& n : names) str_bytes += (n.size() + 1) * sizeof(wchar_t);
        std::vector<uint8_t> buf(names.size() * sizeof(PRINTER_INFO_4W) + str_bytes);
        auto* arr = (PRINTER_INFO_4W*)buf.data();
        uint8_t* sp = buf.data() + names.size() * sizeof(PRINTER_INFO_4W);
        for (size_t i = 0; i < names.size(); ++i) {
            arr[i].pPrinterName = (LPWSTR)sp;
            memcpy(sp, names[i].c_str(), (names[i].size() + 1) * sizeof(wchar_t));
            sp += (names[i].size() + 1) * sizeof(wchar_t);
            arr[i].pServerName = nullptr;   // this SDK's PRINTER_INFO_4W field
            arr[i].Attributes = PRINTER_ATTRIBUTE_LOCAL;
        }
        std::vector<std::string> got;
        check("printer-list/parse",
              print_parse_printer_list(buf.data(), (uint32_t)names.size(), got) &&
                  got.size() == names.size() &&
                  got[0] == "Microsoft Print to PDF" && got[2] == "\\\\srv\\Laser 4250");
        got.clear();
        check("printer-list/zero",
              print_parse_printer_list(buf.data(), 0, got) && got.empty());
        arr[1].pPrinterName = nullptr;
        check("printer-list/malformed",
              !print_parse_printer_list(buf.data(), 3, got));
        arr[1].pPrinterName = (LPWSTR)L"Fax";   // restore for the buffer's dtor sanity
        got.clear();
        check("printer-list/null-buffer",
              !print_parse_printer_list(nullptr, 2, got));
    }

    // ---- formatting and chart-page preparation (row 190)
    {
        const auto bars = print_make_bars({{"beta", 500}, {"alpha", 1000}, {"gamma", 250}}, 2000, 2);
        check("style/bar-top-and-fractions",
              bars.size() == 2 && bars[0].label == "alpha" && bars[0].bytes == 1000 &&
                  bars[0].fraction == 1.0 && bars[0].value.find("50.0%") != std::string::npos &&
                  bars[1].label == "beta" && bars[1].fraction > 0.49 && bars[1].fraction < 0.51);
        check("style/dir-row-detect",
              print_line_is_dir_row("C:\\data\\sub\tdir\t1000\t1024") &&
                  !print_line_is_dir_row("C:\\data\\a.txt\tfile\t10\t10") &&
                  print_line_is_dir_row("C:\\x,dir,5"));
        PrintOptions fmt;
        check("style/defaults-off", !fmt.bold && !fmt.color && fmt.bars.empty());
    }

    // ---- font creation path on a screen DC (needs no printer)
    {
        HDC sdc = GetDC(nullptr);
        HFONT f = CreateFontW(print_font_height_px(10, 96), 0, 0, 0, FW_NORMAL,
                              FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                              CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
                              FIXED_PITCH | FF_MODERN, L"Consolas");
        bool ok = f != nullptr;
        if (ok) {
            HGDIOBJ old = SelectObject(sdc, f);
            TEXTMETRICW tm{};
            ok = GetTextMetricsW(sdc, &tm) && tm.tmAveCharWidth > 0 &&
                 tm.tmHeight > 0;
            SelectObject(sdc, old);
            DeleteObject(f);
        }
        ReleaseDC(nullptr, sdc);
        check("font/screen-metrics", ok);
    }

    // ---- live machine state, read-only: what print would do right now
    {
        std::vector<std::string> have;
        std::string err;
        const bool listed = print_available_printers(have, err);
        check("live/enum-or-explain", listed || !err.empty(), err);
        PrintOptions o;
        std::string perr;
        if (!listed || have.empty()) {
            check("live/no-printer-refusal",
                  !print_text_document("x", o, perr) &&
                      perr.find("no printers are installed") != std::string::npos,
                  perr);
        } else {
            o.printer = "@@no-such-printer@@";
            check("live/unknown-refusal",
                  !print_text_document("x", o, perr) &&
                      perr == print_unknown_printer_error(o.printer, have),
                  perr);
        }
    }

    return all;
}

#ifdef VOLUNDEX_PRINT_HARNESS
// ------------------------------------------------------------- harness main
// print_harness selftest
// print_harness printers
// print_harness print FILE [--printer NAME] [--out FILE] [--landscape]
//                     [--points N] [--face NAME] [--margin-mm N]
//                     [--header TEXT] [--doc-name NAME]
int print_harness_main(int argc, char** argv) {
    const std::string cmd = argc > 1 ? argv[1] : "selftest";
    if (cmd == "selftest") {
        std::string rep;
        const bool ok = print_selftest(rep);
        fputs(rep.c_str(), stdout);
        puts(ok ? "PRINT SELFTEST PASSED" : "PRINT SELFTEST FAILURES");
        return ok ? 0 : 1;
    }
    if (cmd == "printers") {
        std::vector<std::string> ps;
        std::string err;
        if (!print_available_printers(ps, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        if (ps.empty()) {
            puts("no printers are installed on this machine");
            return 0;
        }
        for (const auto& p : ps) printf("%s\n", p.c_str());
        return 0;
    }
    if (cmd == "print") {
        if (argc < 3) {
            fprintf(stderr, "usage: print_harness print FILE [options]\n");
            return 2;
        }
        std::ifstream in(argv[2], std::ios::binary);
        if (!in) {
            fprintf(stderr, "error: cannot read %s\n", argv[2]);
            return 1;
        }
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        PrintOptions o;
        for (int i = 3; i < argc; ++i) {
            const std::string a = argv[i];
            auto val = [&](void) -> const char* {
                return i + 1 < argc ? argv[++i] : "";
            };
            if (a == "--printer") o.printer = val();
            else if (a == "--out") o.output_file = val();
            else if (a == "--landscape") o.orientation = PrintOrientation::landscape;
            else if (a == "--points") o.font_points = atoi(val());
            else if (a == "--face") o.font_face = val();
            else if (a == "--margin-mm") o.margin_mm = atof(val());
            else if (a == "--header") o.header = val();
            else if (a == "--doc-name") o.doc_name = val();
            else {
                fprintf(stderr, "error: unknown option %s\n", a.c_str());
                return 2;
            }
        }
        PrintJobInfo job;
        std::string err;
        std::atomic<bool> cancel{false};
        if (!print_text_document(text, o, &job, err, &cancel)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        printf("job %u: %d page(s) on %s - %s\n", job.job_id, job.pages,
               job.printer.c_str(), job.final_status.c_str());
        return 0;
    }
    fprintf(stderr,
            "usage: print_harness selftest | printers | print FILE [options]\n");
    return 2;
}
} // namespace volundex

int main(int argc, char** argv) { return volundex::print_harness_main(argc, argv); }
#else
} // namespace volundex
#endif
