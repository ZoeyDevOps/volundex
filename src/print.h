// Volundex - Windows print spooler output for plain-text reports
// SPDX-License-Identifier: Apache-2.0
//
// parity row 190 ("Print report"): a fleet admin printing a
// per-machine report is a real workflow. This module renders a UTF-8 plain
// text document (the /TEXT table from textreport.cpp) onto the default or a
// named printer through the GDI print pipeline (StartDocW/StartPageW/
// TextOutW/EndDocW), so the job goes through the spooler like any other
// application's. Everything a print dialog would have asked for lives in
// PrintOptions, so a CLI can drive the same code a GUI would.
//
// Pagination is pure arithmetic (print_content_box / print_page_grid /
// print_total_pages / print_wrap_lines) and unit-testable without a printer;
// the spooler call itself is the thin shell around it. The spooler derives a
// job's TotalPages from the StartPage/EndPage delimiters itself (SetJob is
// documented to ignore a caller-set TotalPages), so "Page N of M" is rendered
// from our own page math and then verified against the spooler's own job
// record (JOB_INFO_1.TotalPages) after EndDoc.
//
// Refusals are explicit and immediate - never a hang:
//   * no printers installed,
//   * the Print Spooler service not running,
//   * a document too large for the spooler,
//   * a job cancelled through the GDI abort callback.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

enum class PrintOrientation : uint8_t { portrait, landscape };

// One bar of the printed chart page.
struct PrintBar {
    std::string label;
    uint64_t bytes = 0;
    double fraction = 0;    // 0..1 relative to the largest bar / total
    std::string value;      // human-readable size + share
};

struct PrintOptions {
    std::string printer;      // UTF-8 queue name; empty = the Windows default printer
    std::string doc_name;     // spooler job title ("Volundex report" when empty)
    std::string font_face = "Consolas";
    int font_points = 10;     // 1..500
    double margin_mm = 15;    // all four sides, unless a specific side is set >= 0
    double margin_left_mm = -1;
    double margin_right_mm = -1;
    double margin_top_mm = -1;
    double margin_bottom_mm = -1;
    PrintOrientation orientation = PrintOrientation::portrait;
    std::string header;       // repeated at the top of every page; empty = none
    // When set, the driver writes its output here (StartDocW's lpszOutput)
    // instead of the port: "Microsoft Print to PDF" then produces a PDF at
    // that path with no save dialog, which is also how tests print without
    // touching paper.
    std::string output_file;
    // Formatting (parity row 190): bold/colour runs in the printed
    // report and a bar-chart graphic page. All off by default so the plain
    // text print stays byte-identical to the historical output.
    bool bold = false;          // bold title, column header and folder rows
    bool color = false;         // coloured title/header/folder rows and bars
    int table_header_line = -1; // wrapped-line index of the table header
    // Non-empty: a chart page is drawn as page 1 (top-level children as
    // horizontal bars, filled with GDI rectangles and labelled).
    std::vector<PrintBar> bars;
};

// What actually happened, so a caller can report job id and final spooler
// status instead of a bare "ok". final_status is the JOB_STATUS_* picture at
// the moment EndDoc returned; a fast job is usually already gone from the
// queue, which is success, not an error.
struct PrintJobInfo {
    uint32_t job_id = 0;
    int pages = 0;
    std::string printer;        // queue the job went to (UTF-8)
    std::string final_status;   // spooler's view at completion, human readable
};

// ------------------------------- pure layout (no printer needed) -----------
// Monospace cell in device pixels: advance of one character and one line.
// For the fixed-pitch faces Volundex prints with, tmAveCharWidth is exact.
struct PrintTextMetrics {
    int char_w_px = 0;
    int line_h_px = 0;
};

// The box text is drawn into, in device pixels inside the driver's printable
// area ((0,0) is the printable corner, not the paper corner).
struct PrintPageBox {
    int x0_px = 0;
    int y0_px = 0;
    int width_px = 0;
    int height_px = 0;
};

// How many characters fit across and how many body lines fit down one page,
// after reserving the repeated header, its blank separator and the footer.
struct PrintPageGrid {
    int chars_per_line = 0;
    int body_lines = 0;
    int header_lines = 0;   // 1 when PrintOptions::header is set
    int footer_lines = 1;   // "Page N of M"
    bool ok = false;
};

// GDI font height for a point size: negative cell height, rounded half up
// ((points * dpi + 36) / 72, no floating point).
int print_font_height_px(int points, int dpi);

// Millimetre margins onto the printable area. printable_* is what
// GetDeviceCaps(HORZRES/VERTRES) reported for the orientation actually set.
PrintPageBox print_content_box(const PrintOptions& o, int dpi_x, int dpi_y,
                               int printable_w_px, int printable_h_px);

// Fills the grid; *err (when given) says why a page/margin/font combination
// leaves no room for text.
PrintPageGrid print_page_grid(const PrintOptions& o, const PrintPageBox& box,
                              const PrintTextMetrics& tm, std::string* err = nullptr);

// ceil(body_line_count / grid.body_lines); a document that fits is 1 page.
int print_total_pages(const PrintPageGrid& g, size_t body_line_count);

// Splits text into printable lines: '\n' breaks, '\r' dropped, tabs expanded
// to 4 spaces, then greedy wrapping at chars_per_line - at the last space
// when one exists inside the window, otherwise a hard break (long paths).
// chars_per_line <= 0 disables wrapping.
std::vector<std::string> print_wrap_lines(const std::string& text, int chars_per_line);

// Spooler sanity before a job is started: false + err when the document would
// never fit (text bytes cap, page count cap). The messages say what to do
// instead (narrow the report, export to HTML/PDF/XLSX).
bool print_size_check(size_t text_bytes, int estimated_pages, std::string& err);

// The refusal messages for an unknown --printer NAME, so callers (and tests)
// can pin the exact wording, including the installed alternatives.
std::string print_unknown_printer_error(const std::string& name,
                                        const std::vector<std::string>& have);
std::string print_spooler_stopped_error(const std::string& service_state);

// Parses the buffer EnumPrintersW returned for level 4 (PRINTER_INFO_4W
// array with the strings in the same allocation) into UTF-8 queue names.
// Exposed because the enumeration is otherwise untestable without hardware:
// tests feed it a synthetic buffer with the real layout.
bool print_parse_printer_list(const void* enum4_buf, uint32_t count,
                              std::vector<std::string>& out);

// ------------------------------- spooler calls ------------------------------
// Installed print queues (local + connections), UTF-8. False + err when the
// spooler could not be asked at all (service down); an empty list with true
// means the spooler answered and there genuinely are no printers.
bool print_available_printers(std::vector<std::string>& out, std::string& err);

// The queue Windows would use for an empty PrintOptions::printer.
bool print_default_printer(std::string& name_utf8, std::string& err);

// Renders `text` to the spooler. job (when not null) receives job id, page
// count, queue and the spooler's status at completion. `cancel` (when given)
// is polled by the GDI abort callback between GDI calls: setting it stops the
// job mid-flight and the function reports the cancellation. Returns false +
// err for every refusal above; never blocks on user interaction.
bool print_text_document(const std::string& text, const PrintOptions& o,
                         PrintJobInfo* job, std::string& err,
                         const std::atomic<bool>* cancel = nullptr);

// Builds the chart-page bar list from (label, bytes) pairs: top `max_bars`
// largest entries, fraction relative to the largest (so the longest bar fills
// the plot), value text as human size plus share of `total`. Pure, so the
// suite can pin the arithmetic without a printer.
std::vector<PrintBar> print_make_bars(
    std::vector<std::pair<std::string, uint64_t>> items, uint64_t total,
    size_t max_bars = 10);

// True for a rendered report line that looks like a folder row (the "dir"
// type cell between separators), so bold/colour formatting can pick it out.
bool print_line_is_dir_row(const std::string& line);
inline bool print_text_document(const std::string& text, const PrintOptions& o,
                                std::string& err) {
    return print_text_document(text, o, nullptr, err);
}

// Tests for everything that needs no printer: pagination arithmetic, line
// wrapping, the printer-list parser, the refusal messages and the abort
// callback. Appends PASS/FAIL lines to report; true when all passed.
// Run via the print_harness target (main.cpp owns the shipped suite).
bool print_selftest(std::string& report);

} // namespace volundex
