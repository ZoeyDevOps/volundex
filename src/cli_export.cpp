// Volundex - `compare`, `diff`, `export`, `chart`, `print`, `zip`, `refresh` and snapshots
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"
#include "benchmark.h"

namespace volundex::cli {

int cmd_snapshot(const Args& a) {
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!do_scan(a, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }
    std::string out = a.get("out");
    if (out.empty()) out = wide_to_utf8(a.path) + ".volundex";
    SnapshotProvenance prov;
    prov.refused_entries = res.refused;
    prov.depth_capped = res.depth_capped;
    prov.warnings = res.warnings;
    if (res.depth_capped) {
        std::lock_guard<std::mutex> g(st.err_mu);
        if (!st.depth_note.empty()) prov.warnings.push_back(st.depth_note);
    }
    if (!snapshot_save(tree, out, err, UsnCheckpoint(), prov)) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    printf("Snapshot written: %s\n", out.c_str());
    return 0;
}

// Loads any report tree Volundex can read back: the .volundex snapshot, the XML
// export or the SQLite index export. One helper so
// `export`, `diff`, `open` and the scheduled-run compare all accept the same
// reloadable containers.
bool load_tree_file(const std::string& in, Tree& tree, std::string& err,
                    TreeFileKind* kind_out, XmlMeta* xml_meta,
                    SnapshotProvenance* prov) {
    err.clear();
    if (kind_out) *kind_out = TreeFileKind::Snapshot;
    auto ends_with_ci = [](const std::string& s, const char* suf) {
        const size_t n = strlen(suf);
        return s.size() >= n && _stricmp(s.c_str() + s.size() - n, suf) == 0;
    };
    if (ends_with_ci(in, ".xml")) {
        std::ifstream f(utf8_to_wide(in).c_str(), std::ios::binary);
        if (!f) { err = "cannot open " + in; return false; }
        const std::string doc((std::istreambuf_iterator<char>(f)),
                              std::istreambuf_iterator<char>());
        if (kind_out) *kind_out = TreeFileKind::Xml;
        return xml_read(doc, tree, err, xml_meta);
    }
    if (ends_with_ci(in, ".sqlite") || ends_with_ci(in, ".sqlite3") || ends_with_ci(in, ".db")) {
        std::ifstream f(utf8_to_wide(in).c_str(), std::ios::binary);
        if (!f) { err = "cannot open " + in; return false; }
        const std::string bytes((std::istreambuf_iterator<char>(f)),
                                std::istreambuf_iterator<char>());
        if (kind_out) *kind_out = TreeFileKind::Sqlite;
        return sqlite_read(bytes, tree, err);
    }
    return snapshot_load(in, tree, err, nullptr, prov);
}

int cmd_diff(const Args& a) {
    auto extra = a.all("_extra");
    std::string ap = wide_to_utf8(a.path), bp = extra.empty() ? std::string() : extra.front();
    if (bp.empty()) {
        auto pos = a.all("_pos");
        if (!pos.empty()) bp = pos.front();
    }
    if (ap.empty() || bp.empty()) {
        fprintf(stderr, "error: diff needs two snapshot paths: volundex diff <A> <B>\n");
        return 2;
    }
    Tree A, B;
    std::string err;
    if (!load_tree_file(ap, A, err)) { fprintf(stderr, "error: a: %s\n", err.c_str()); return 1; }
    if (!load_tree_file(bp, B, err)) { fprintf(stderr, "error: b: %s\n", err.c_str()); return 1; }
    auto entries = snapshot_diff(A, B, (size_t)a.num("top", 40));
    long long delta = (long long)B.nodes[0].size - (long long)A.nodes[0].size;
    printf("\n  %s -> %s\n  total %s -> %s  (%+lld bytes)\n\n", A.path_of(0).c_str(),
           B.path_of(0).c_str(), human_bytes(A.nodes[0].size).c_str(),
           human_bytes(B.nodes[0].size).c_str(), delta);
    for (auto& e : entries) {
        long long d = (long long)e.to - (long long)e.from;
        std::string signed_size = (d < 0 ? "-" : "+") + human_bytes((uint64_t)llabs(d));
        printf("  %12s  %-8s %s\n", signed_size.c_str(), e.kind, e.path.c_str());
    }
    printf("\n");
    return 0;
}

// Make a compare root absolute, then check it is a readable directory. Both
// halves are resolved for the same reason `scan` resolves its path: the walker
// opens with a \\?\ prefix, which Windows only accepts for fully-qualified
// paths, so a relative root would silently scan nothing and the comparison
// would claim two empty trees were identical.
//
// Unlike the HTTP API's normalise_target(), a UNC root is welcome here:
// comparing \\server\share against the local backup copy is the whole point of
// the command, and the user typed the path themselves.
bool compare_abs_root(std::string& p, std::string& err) {
    std::wstring w = utf8_to_wide(p);
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    while (w.size() > 3 && w.back() == L'\\') w.pop_back();   // keep the "C:\" form
    std::vector<wchar_t> full(32768);
    const DWORD n = GetFullPathNameW(w.c_str(), (DWORD)full.size(), full.data(), nullptr);
    if (n == 0 || n >= (DWORD)full.size()) {
        err = "cannot resolve " + p + " to an absolute path";
        return false;
    }
    w.assign(full.data(), n);
    const DWORD attrs = GetFileAttributesW(w.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        err = "cannot read " + wide_to_utf8(w) + ": " + win32_error_text((LSTATUS)GetLastError());
        return false;
    }
    if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        // Comparing a file against a folder would scan it as an empty tree and
        // report "everything was deleted" - the one wrong answer a difference
        // tool must not give.
        err = wide_to_utf8(w) + " is a file, not a directory; compare needs two directories";
        return false;
    }
    p = wide_to_utf8(w);
    return true;
}

// `volundex compare <a> <b>`: a directory-vs-directory diff. Both roots are
// scanned with the SAME options - comparing two halves under different rules
// would report differences that live in the flags rather than in the data -
// and matched on the path below each root, so C:\share and
// D:\backup\share-copy line up even though neither the names nor the volumes
// agree. Exit 0 when identical, 1 when they differ, 2 when the comparison
// could not run; that is the contract a scheduled task alerts on.
int cmd_compare(const Args& a) {
    const auto extra = a.all("_extra");
    if (a.path.empty() || extra.empty() || extra.size() > 1) {
        fprintf(stderr, "error: compare needs exactly two directories: "
                        "volundex compare <A> <B>\n");
        return 2;
    }
    const std::string path_a = wide_to_utf8(a.path);
    const std::string path_b = extra.front();

    std::string root_a = path_a, root_b = path_b;
    std::string err;
    for (std::string* p : {&root_a, &root_b}) {
        if (!compare_abs_root(*p, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
    }

    // The same engine rules `scan` uses for these flags, spelled once and
    // reused for both sides.
    ScanOptions o;
    o.engine = a.has("engine") ? a.get("engine") : "auto";
    o.threads = (int)a.num("threads", 0);
    o.follow_reparse = a.has("follow-reparse");
    o.include_meta = a.has("include-meta");
    o.dedupe_hardlinks = !a.has("no-dedupe");
    for (const std::string& e : a.all("exclude")) o.excludes.push_back(e);
    o.exclude_query = a.get("exclude-query");
    if (o.engine != "auto" && o.engine != "mft" && o.engine != "walk") {
        fprintf(stderr, "error: engine: expected auto, mft or walk (got '%s')\n", o.engine.c_str());
        return 2;
    }

    Tree ta, tb;
    ScanResult ra, rb;
    ScanStats sa, sb;
    auto scan_side = [&o](const std::string& p, Tree& t, ScanResult& r, ScanStats& st) {
        ScanOptions one = o;
        one.path = utf8_to_wide(p);
        if (scan_dispatch(one, t, st, r, nullptr)) return true;
        fprintf(stderr, "error: %s: %s\n", p.c_str(),
                r.error.empty() ? "scan failed" : r.error.c_str());
        return false;
    };
    if (!scan_side(root_a, ta, ra, sa)) return 2;
    if (!scan_side(root_b, tb, rb, sb)) return 2;

    // An unreadable entry simply is not in its tree, so it would be reported as
    // present on the other side only. Say so instead of letting the exit code
    // blame the data for a permissions problem.
    if (ra.errors || rb.errors)
        fprintf(stderr,
                "warning: %llu entr(y/ies) under A and %llu under B could not be read; "
                "they can show up as differences\n",
                (unsigned long long)ra.errors, (unsigned long long)rb.errors);

    CompareOptions co;
    co.min_delta = (uint64_t)std::max<long long>(0, a.num("min-delta", 0));
    const CompareSummary s = compare_trees(ta, tb, co);

    if (a.has("json")) {
        const std::string file = a.get("json");
        const std::string j = compare_json(s, root_a, root_b);
        if (file.empty()) {
            fwrite(j.data(), 1, j.size(), stdout);
            fputc('\n', stdout);
        } else {
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) {
                fprintf(stderr, "error: cannot write %s\n", file.c_str());
                return 2;
            }
            fwrite(j.data(), 1, j.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.size());
        }
        return compare_exit_code(s);
    }

    const size_t limit = (size_t)std::max<long long>(0, a.num("limit", 200));
    const std::string table = compare_table(s, root_a, root_b, limit);
    fwrite(table.data(), 1, table.size(), stdout);
    return compare_exit_code(s);
}

// --separator (tab|comma|semicolon|space) and --no-headers into TextOptions,
// shared by the tree text writer and the per-view list writer so both spell
// the separators one way.
bool text_options_from_args(const Args& a, TextOptions& to, std::string& err) {
    const std::string sep = a.get("separator", "tab");
    if (sep == "tab" || sep == "\\t") to.separator = TextSep::Tab;
    else if (sep == "comma" || sep == ",") to.separator = TextSep::Comma;
    else if (sep == "semicolon" || sep == ";") to.separator = TextSep::Semicolon;
    else if (sep == "space") to.separator = TextSep::Space;
    else {
        err = "--separator takes tab, comma, semicolon or space (got \"" + sep + "\")";
        return false;
    }
    to.headers = !a.has("no-headers");
    return true;
}

// `volundex export <snap>`: any format, from a saved scan or an XML export.
bool export_file_args(const Args& in, Args& out, std::string& why) {
    out = in;
    std::string fmt;
    for (const char* k : {"csv", "json", "html", "pdf", "xlsx", "xls", "xml", "sqlite", "text", "rtf"}) {
        if (!in.has(k)) continue;
        if (!fmt.empty() || (in.has("format") && in.get("format") != k)) {
            why = "export writes one file at a time: give either --" + (fmt.empty() ? "format " + in.get("format") : fmt) +
                  " or --" + k;
            return false;
        }
        fmt = k;
        if (in.get(k).empty()) continue;
        if (in.has("out")) {
            why = std::string("two output files: --") + k + " " + in.get(k) + " and --out " + in.get("out");
            return false;
        }
        out.opt["out"] = {in.get(k)};
    }
    if (!fmt.empty()) out.opt["format"] = {fmt};
    return true;
}

bool stray_argument(const Args& a, const std::string& cmd, std::string& why) {
    for (const char* one : {"export", "zip", "chart", "print", "refresh", "open"}) {
        if (cmd != one || a.all("_extra").empty()) continue;
        why = cmd + " takes one file; \"" + a.all("_extra")[0] + "\" is not used (an output file goes with --out FILE)";
        return true;
    }
    return false;
}

int cmd_export(const Args& given) {
    Args a;
    std::string why;
    if (!export_file_args(given, a, why)) { fprintf(stderr, "error: %s\n", why.c_str()); return 2; }
    Tree tree;
    std::string err;
    std::string in = wide_to_utf8(a.path);
    // A saved scan is re-renderable from any container Volundex writes: the
    // .volundex snapshot, its XML export or its SQLite index export
    //. Accepting all three is what makes them reloadable and
    // comparable rather than dead ends.
    TreeFileKind kind = TreeFileKind::Snapshot;
    XmlMeta xm;
    SnapshotProvenance prov;
    const bool loaded = load_tree_file(in, tree, err, &kind, &xm, &prov);
    if (!loaded) { fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
    ReportMeta m;
    m.root = tree.path_of(0);
    m.engine = kind == TreeFileKind::Xml && !xm.engine.empty()
                   ? xm.engine
                   : (kind == TreeFileKind::Xml ? "xml"
                      : (kind == TreeFileKind::Sqlite ? "sqlite" : "snapshot"));
    if (kind == TreeFileKind::Xml) {
        m.host = xm.host;
        m.scanned_unix = xm.scanned_unix ? xm.scanned_unix : (int64_t)time(nullptr);
    } else {
        m.scanned_unix = (int64_t)time(nullptr);
    }
    // The refusal tally and warnings saved with the scan travel back out of
    // the snapshot, so an exported report still says N entries were refused.
    if (kind == TreeFileKind::Snapshot) {
        m.refused_entries = prov.refused_entries;
        m.depth_capped = prov.depth_capped;
        m.warnings = prov.warnings;
    }

    // Scope comes from the same parser the HTTP API uses, so a CLI flag and a
    // query string can never drift into different meanings. Both the
    // documented --min-size and the historical --min_size spelling are read
    // (the documented flag wins when both appear).
    ReportOptions o;
    const std::string min_size_arg =
        a.has("min-size") ? a.get("min-size")
                          : (a.has("min_size") ? a.get("min_size") : std::string());
    if (!report_options_from_params(a.get("columns"), a.get("depth"), min_size_arg,
                                    a.get("elements"), a.has("no-headers"), o, err,
                                    a.get("title"), a.get("units"), a.get("sort"))) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    // Comparison mode: --compare FILE loads a second
    // saved scan (.volundex, .xml or .sqlite) and feeds the Growth / %Growth
    // columns. Asking for those columns without a baseline is refused rather
    // than rendered as zero.
    if (a.has("compare")) {
        const std::string cpath = a.get("compare");
        if (cpath.empty()) {
            fprintf(stderr, "error: --compare needs a saved scan file\n");
            return 2;
        }
        Tree base;
        std::string berr;
        if (!load_tree_file(cpath, base, berr)) {
            fprintf(stderr, "error: --compare %s: %s\n", cpath.c_str(), berr.c_str());
            return 1;
        }
        auto bm = std::make_shared<std::unordered_map<std::string, uint64_t>>();
        bm->reserve(base.nodes.size() * 2 + 8);
        for (uint32_t i = 0; i < base.nodes.size(); ++i)
            (*bm)[base.path_of(i)] = base.nodes[i].size;
        o.baseline = bm;
    }
    bool wants_growth = false;
    for (const std::string& c : o.columns) {
        std::string lo;
        for (char ch : c) lo.push_back((char)tolower((unsigned char)ch));
        if (lo == "growth" || lo == "pctgrowth") wants_growth = true;
    }
    if (wants_growth && !o.baseline) {
        fprintf(stderr,
                "error: --columns growth/pctgrowth needs --compare FILE (an earlier "
                ".volundex, .xml or .sqlite export of the same tree)\n");
        return 2;
    }

    // ---- per-view list exports: one UI view as a
    // standalone list, in any of the text formats. files/folders reuse the
    // full node table with the matching elements filter; extensions/owners/
    // ages/top/dupes reuse report_view_table(); depth is the per-level
    // profile. The drive list is its own command: volundex drives --json.
    if (a.has("view")) {
        const std::string view = a.get("view");
        std::string vfmt = a.get("format", "csv");
        for (char& c : vfmt) c = (char)tolower((unsigned char)c);
        if (vfmt != "csv" && vfmt != "json" && vfmt != "txt" && vfmt != "text" &&
            vfmt != "html") {
            fprintf(stderr,
                    "error: --format %s cannot carry a view list (expected csv, json, "
                    "txt or html)\n",
                    a.get("format", "csv").c_str());
            return 2;
        }
        ReportTable tb;
        if (view == "files" || view == "folders") {
            ReportOptions ro = o;
            ro.elements = view == "files" ? ReportOptions::Files : ReportOptions::Folders;
            tb = report_tree_table(tree, ro);
        } else {
            ReportView rv;
            if (view == "extensions") rv = ReportView::Extensions;
            else if (view == "owners" || view == "users") rv = ReportView::Owners;
            else if (view == "ages") rv = ReportView::Ages;
            else if (view == "top" || view == "top-files") rv = ReportView::TopFiles;
            else if (view == "dupes" || view == "duplicates") rv = ReportView::Duplicates;
            else if (view == "depth") rv = ReportView::Depth;
            else {
                fprintf(stderr,
                        "error: unknown view '%s' (expected files, folders, extensions, "
                        "owners, ages, top, dupes or depth)\n",
                        view.c_str());
                return 2;
            }
            ReportViewOptions vo;
            vo.limit = (size_t)std::max<long long>(0, a.num("limit", 25));
            if (a.has("min-size"))
                vo.min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 1));
            tb = report_view_table(tree, rv, vo, o);
        }
        const std::string title = view == "files" || view == "folders"
                                      ? std::string("Volundex - ") +
                                            (view == "files" ? "Files" : "Folders")
                                      : std::string("Volundex - ") + view;
        std::string s;
        if (vfmt == "csv") s = report_table_csv(tb, o);
        else if (vfmt == "json") s = report_table_json(tb, view.c_str(), m.root, o);
        else if (vfmt == "html") s = report_table_html(tb, m, title.c_str(), o);
        else {
            TextOptions to;
            std::string serr;
            if (!text_options_from_args(a, to, serr)) {
                fprintf(stderr, "error: %s\n", serr.c_str());
                return 2;
            }
            s = report_table_text(tb, o, to);
        }
        std::string out = a.get("out");
        if (out.empty()) out = in + "." + view + "." + vfmt;
        FILE* f = fopen(out.c_str(), "wb");
        if (!f) { fprintf(stderr, "error: cannot write %s\n", out.c_str()); return 1; }
        fwrite(s.data(), 1, s.size(), f);
        fclose(f);
        printf("Wrote %s (%zu bytes, view %s)\n", out.c_str(), s.size(), view.c_str());
        return 0;
    }

    // A table, not a chain of ternaries: the previous version knew only
    // json/html/csv and silently wrote CSV for --format pdf.
    struct Export {
        const char* name;
        std::string (*fn)(const Tree&, const ReportMeta&, const ReportOptions&);
    };
    const Export exports[] = {
        {"csv", report_csv},   {"json", report_json}, {"html", report_html},
        {"pdf", report_pdf},   {"xlsx", report_xlsx}, {"xml", report_xml},
        {"sqlite", report_sqlite},
        // BIFF8 needs two extra arguments (sheets, outline), so it gets an
        // adapter rather than a different signature in this table.
        {"xls", [](const Tree& t, const ReportMeta& m, const ReportOptions& o) {
             return report_xls(t, m, o);
         }},
        // Fixed-width text; --separator is handled below, so the table entry is
        // the tab-separated default.
        {"text", [](const Tree& t, const ReportMeta& m, const ReportOptions& o) {
             return report_text(t, m, o);
         }},
        {"rtf", report_rtf},
    };
    std::string fmt = a.get("format", "csv");
    const Export* chosen = nullptr;
    for (const auto& e : exports) if (fmt == e.name) { chosen = &e; break; }
    if (!chosen) {
        fprintf(stderr, "error: unknown format '%s' (expected", fmt.c_str());
        for (const auto& e : exports) fprintf(stderr, " %s", e.name);
        fprintf(stderr, ")\n");
        return 2;
    }
    std::string out = a.get("out");
    if (out.empty()) out = in + "." + fmt;
    std::string s;
    std::string writer_err;
    if (fmt == "xls") {
        // --sheets/--outline are Excel-only, so they are handled here rather
        // than widening the shared export signature for one format.
        XlsExportOptions x;
        const std::string sh = a.get("sheets");
        size_t i = 0;
        while (i < sh.size()) {
            size_t c = sh.find(',', i);
            std::string tok = sh.substr(i, c == std::string::npos ? std::string::npos : c - i);
            const size_t b = tok.find_first_not_of(" \t");
            const size_t e = tok.find_last_not_of(" \t");
            if (b != std::string::npos) x.sheets.push_back(tok.substr(b, e - b + 1));
            if (c == std::string::npos) break;
            i = c + 1;
        }
        x.expandable = a.has("outline");
        x.append = a.has("append");
        if (x.append) {
            // Refused by name rather than silently overwriting: a real BIFF8
            // append means reading and rewriting the CFB FAT/miniFAT/directory,
            // splicing the Workbook stream and merging the shared string table.
            fprintf(stderr,
                    "error: --append is not supported for legacy .xls (BIFF8/CFB): a sheet "
                    "cannot be spliced into an existing compound file by this writer "
                    "(the FAT, directory, BOUNDSHEET offsets and shared string table would "
                    "all need rewriting); use --format xlsx --append instead\n");
            return 2;
        }
        s = report_xls(tree, m, o, x);
    } else if (fmt == "xlsx" && (a.has("sheet") || a.has("sheets") || a.has("append"))) {
        // Named sheets (--sheet NAME / --sheets Summary,Files,Folders) and a
        // true append into an existing .xlsx: copy the zip entries, add the
        // new worksheet, a workbook relationship and a content-type Override.
        XlsxExportOptions x;
        x.sheet_name = a.get("sheet");
        x.append = a.has("append");
        const std::string sh = a.get("sheets");
        size_t i = 0;
        while (i < sh.size()) {
            size_t c = sh.find(',', i);
            std::string tok = sh.substr(i, c == std::string::npos ? std::string::npos : c - i);
            const size_t b = tok.find_first_not_of(" \t");
            const size_t e = tok.find_last_not_of(" \t");
            if (b != std::string::npos) x.sheets.push_back(tok.substr(b, e - b + 1));
            if (c == std::string::npos) break;
            i = c + 1;
        }
        std::string existing;
        if (x.append) {
            FILE* rf = fopen(out.c_str(), "rb");
            if (rf) {
                if (fseek(rf, 0, SEEK_END) == 0) {
                    const long long sz = _ftelli64(rf);
                    if (sz > 0 && sz <= (long long)(512ull << 20) &&
                        fseek(rf, 0, SEEK_SET) == 0) {
                        existing.resize((size_t)sz);
                        if (fread(&existing[0], 1, existing.size(), rf) != existing.size())
                            existing.clear();
                    } else if (sz > (long long)(512ull << 20)) {
                        fclose(rf);
                        fprintf(stderr, "error: %s is too large to append to (512 MiB cap)\n",
                                out.c_str());
                        return 1;
                    }
                }
                fclose(rf);
            }
            // A missing output file is a fresh workbook; an existing one that
            // does not parse is refused by report_xlsx_ex rather than replaced.
        }
        s = report_xlsx_ex(tree, m, o, x, existing, writer_err);
        if (s.empty()) {
            fprintf(stderr, "error: %s\n", writer_err.empty() ? "the xlsx writer produced no output"
                                                              : writer_err.c_str());
            return 1;
        }
    } else if (fmt == "text" && (a.has("separator") || a.has("no-headers"))) {
        TextOptions to;
        if (!text_options_from_args(a, to, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
        s = report_text(tree, m, o, to);
    } else {
        s = chosen->fn(tree, m, o);
    }
    // A writer that refuses reports it by returning an empty payload. Writing a
    // 0-byte file and exiting 0 told the caller the export had worked: an 85,000
    // -node tree to .xls did exactly that, because BIFF8 needs DIFAT chains past
    // 109 FAT sectors and this container does not emit them.
    if (s.empty()) {
        fprintf(stderr, "error: the %s writer produced no output for this tree", fmt.c_str());
        if (fmt == "xls")
            fprintf(stderr,
                    " (BIFF8 caps a sheet at 65,536 rows and this container emits no DIFAT "
                    "chains, so a workbook beyond ~109 FAT sectors cannot be written here - "
                    "narrow the scope with --depth/--min-size, or use --format xlsx)");
        fprintf(stderr, "\n");
        return 1;
    }
    FILE* f = fopen(out.c_str(), "wb");
    if (!f) { fprintf(stderr, "error: cannot write %s\n", out.c_str()); return 1; }
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
    printf("Wrote %s (%zu bytes)\n", out.c_str(), s.size());
    return 0;
}

// Print a saved scan: the text render goes to a real printer queue, or to a PDF
// file when --out names one (the Microsoft Print to PDF driver honours it, which
// is also how this is tested without paper).
int cmd_print(const Args& a) {
    Tree tree;
    std::string err;
    const std::string in = wide_to_utf8(a.path);
    if (!snapshot_load(in, tree, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    ReportMeta m;
    m.root = tree.path_of(0);
    m.engine = "snapshot";
    m.scanned_unix = (int64_t)time(nullptr);
    ReportOptions o;
    if (!report_options_from_params(a.get("columns"), a.get("depth"), a.get("min_size"),
                                    a.get("elements"), a.has("no-headers"), o, err,
                                    a.get("title"), a.get("units"), a.get("sort"))) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    const std::string text = report_text(tree, m, o);
    PrintOptions po;
    po.printer = a.get("printer");
    po.header = a.get("header");
    po.output_file = a.get("out");
    po.orientation = a.has("landscape") ? PrintOrientation::landscape
                                        : PrintOrientation::portrait;
    if (a.has("points")) po.font_points = (int)a.num("points", 10);
    // Formatting and chart page: --bold / --color style the title,
    // header and folder rows, --chart adds a labelled bar-chart page drawn on
    // the printer DC from the root's children.
    po.bold = a.has("bold");
    po.color = a.has("color");
    po.table_header_line = o.style.title.empty() ? 0 : 1;
    if (a.has("chart")) {
        std::vector<std::pair<std::string, uint64_t>> items;
        for (uint32_t c = tree.nodes[tree.root].first_child;
             c != Node::kNoNode && c < tree.nodes.size() && items.size() < 64;
             c = tree.nodes[c].next_sib) {
            if (tree.nodes[c].size == 0) continue;
            items.emplace_back(tree.utf8_name(c), tree.nodes[c].size);
        }
        po.bars = print_make_bars(std::move(items), tree.nodes[tree.root].size, 10);
        if (po.bars.empty() && !a.has("quiet"))
            fprintf(stderr, "warning: --chart has no top-level children to draw\n");
    }
    PrintJobInfo job;
    if (!print_text_document(text, po, &job, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    printf("Printed %d page(s) to %s (job %u)%s%s\n", job.pages, job.printer.c_str(),
           job.job_id, job.final_status.empty() ? "" : ": ", job.final_status.c_str());
    if (!po.output_file.empty()) printf("Output: %s\n", po.output_file.c_str());
    return 0;
}

// `volundex chart <snap>`: the squarified treemap of the root's children as a
// 24-bit BMP or PNG. The format comes from the
// --out extension; JPEG and GIF are not implemented and are refused by name
// rather than produced as something else.
int cmd_chart(const Args& a) {
    Tree tree;
    std::string err;
    const std::string in = wide_to_utf8(a.path);
    if (!snapshot_load(in, tree, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const std::string out = a.get("out");
    if (out.empty()) {
        fprintf(stderr, "error: chart needs --out FILE.bmp or FILE.png "
                        "(JPEG and GIF are not implemented)\n");
        return 2;
    }
    int w = 1200, h = 800;
    const std::string size = a.get("size");
    if (!size.empty()) {
        const size_t x = size.find_first_of("xX");
        if (x == std::string::npos) {
            fprintf(stderr, "error: --size takes WIDTHxHEIGHT, e.g. --size 1024x640\n");
            return 2;
        }
        const std::string ws = size.substr(0, x), hs = size.substr(x + 1);
        char* wend = nullptr;
        char* hend = nullptr;
        const long wn = strtol(ws.c_str(), &wend, 10);
        const long hn = strtol(hs.c_str(), &hend, 10);
        if (wend != ws.c_str() + ws.size() || hend != hs.c_str() + hs.size() ||
            wn < 16 || hn < 16 || wn > 8192 || hn > 8192) {
            fprintf(stderr, "error: --size %s: both sides must be integers between "
                            "16 and 8192 pixels\n", size.c_str());
            return 2;
        }
        w = (int)wn;
        h = (int)hn;
    }
    std::string s;
    if (out.size() >= 4 && _stricmp(out.c_str() + out.size() - 4, ".bmp") == 0) {
        s = chart_bmp(tree, w, h, err);
    } else if (out.size() >= 4 && _stricmp(out.c_str() + out.size() - 4, ".png") == 0) {
        s = chart_png(tree, w, h, err);
    } else {
        fprintf(stderr, "error: chart export needs a .bmp or .png --out "
                        "(JPEG and GIF are not implemented)\n");
        return 2;
    }
    if (s.empty()) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    FILE* f = fopen(out.c_str(), "wb");
    if (!f) { fprintf(stderr, "error: cannot write %s\n", out.c_str()); return 1; }
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
    printf("Wrote %s (%zu bytes, %dx%d treemap)\n", out.c_str(), s.size(), w, h);
    return 0;
}

// Zip the results: one archive holding every text render of a saved scan, so a
// ticket or a scheduled job can attach a single file instead of four.
int cmd_zip(const Args& a) {
    Tree tree;
    std::string err;
    const std::string in = wide_to_utf8(a.path);
    SnapshotProvenance prov;
    if (!snapshot_load(in, tree, err, nullptr, &prov)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    ReportMeta m;
    m.root = tree.path_of(0);
    m.engine = "snapshot";
    m.scanned_unix = (int64_t)time(nullptr);
    m.refused_entries = prov.refused_entries;
    m.depth_capped = prov.depth_capped;
    m.warnings = prov.warnings;
    ReportOptions o;

    // --files: archive the scanned files themselves (read-only: the
    // files are opened for reading and copied into the zip under files/...).
    // Optional --query EXPR or --name GLOB selects the found set; otherwise
    // every file in the snapshot is included.
    const bool with_files = a.has("files");
    std::vector<uint32_t> source_ids;
    if (with_files) {
        const bool has_query = a.has("query");
        const std::string glob = a.get("name");
        if (has_query && !glob.empty()) {
            fprintf(stderr, "error: --query and --name are different selectors; give one\n");
            return 2;
        }
        if (!has_query && a.has("name") && glob.empty()) {
            fprintf(stderr, "error: --name needs a glob\n");
            return 2;
        }
        if (has_query) {
            QueryError qe;
            std::unique_ptr<Query> q = Query::compile(a.get("query"), qe);
            if (!q) {
                fprintf(stderr, "error: query error at offset %zu: %s\n", qe.offset, qe.message.c_str());
                return 2;
            }
            std::vector<FindHit> hits;
            bool truncated = false;
            find_by_query(tree, *q, 0, hits, truncated);
            for (const FindHit& h : hits)
                if (h.id < tree.nodes.size() && !tree.nodes[h.id].is_dir()) source_ids.push_back(h.id);
        } else {
            const std::wstring g = utf8_to_wide(glob);
            for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
                if (tree.nodes[i].is_dir()) continue;
                if (!glob.empty() && !match_glob(g, tree.name_of(i))) continue;
                source_ids.push_back(i);
            }
        }
    }

    const std::string out = a.get("out", in + ".zip");
    ZipWrite zw;
    if (!zip_write_create(out, zw, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    struct Item {
        const char* name;
        std::string (*fn)(const Tree&, const ReportMeta&, const ReportOptions&);
    } items[] = {
        {"report.csv", report_csv},
        {"report.json", report_json},
        {"report.txt", report_text},
        {"report.html", report_html},
    };
    for (const auto& it : items) {
        if (!zip_add_bytes(zw, it.fn(tree, m, o), it.name, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            zip_write_abort(zw);
            return 1;
        }
    }
    size_t archived = 0;
    uint64_t archived_bytes = 0;
    if (with_files) {
        const std::string root_path = tree.path_of(tree.root);
        for (uint32_t id : source_ids) {
            const std::string disk = tree.path_of(id);
            const std::string entry = zip_source_entry_name(root_path, tree.path_of(id));
            if (entry.empty()) {
                fprintf(stderr, "error: refusing unsafe archive entry name for %s\n", disk.c_str());
                zip_write_abort(zw);
                return 1;
            }
            if (!zip_add_file(zw, disk, entry, err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                zip_write_abort(zw);
                return 1;
            }
            ++archived;
            archived_bytes += tree.nodes[id].size;
        }
    }
    if (!zip_write_finish(zw, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    if (with_files)
        printf("Wrote %s (4 reports + %zu source file(s), %s)\n", out.c_str(), archived,
               human_bytes(archived_bytes).c_str());
    else
        printf("Wrote %s (4 reports)\n", out.c_str());
    return 0;
}

// Apply the NTFS change journal to a snapshot instead of rescanning the volume.
// Reading only what changed is the one axis where a repeat
// look at a volume can be orders of magnitude cheaper than any full scan.
int cmd_refresh(const Args& a) {
    const std::string in = wide_to_utf8(a.path);
    Tree tree;
    std::string err;
    UsnCheckpoint stored;
    SnapshotProvenance prov;
    if (!snapshot_load(in, tree, err, &stored, &prov)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    if (!stored.has()) {
        fprintf(stderr,
                "error: %s carries no USN checkpoint, so there is nothing to apply.\n"
                "  A checkpoint is written by an elevated scan of a whole volume:\n"
                "    volundex scan C:\\ --engine mft --usn --snapshot %s\n",
                in.c_str(), in.c_str());
        return 2;
    }
    const std::wstring root = utf8_to_wide(tree.path_of(0));
    if (!(root.size() == 3 && root[1] == L':' && (root[2] == L'\\' || root[2] == L'/'))) {
        fprintf(stderr, "error: %s is not a whole-volume snapshot; the journal cannot be "
                        "applied to a subtree. Scan the volume root with --usn.\n",
                wide_to_utf8(root).c_str());
        return 2;
    }
    const std::wstring vol = L"\\\\.\\" + root.substr(0, 2);

    // The position for the next refresh is taken first: what changes from here on
    // is read again then, and reading a change twice is harmless.
    UsnJournalInfo info;
    uint32_t serial = 0;
    if (!usn_query(vol, info, serial, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    switch (usn_checkpoint_verdict(stored, serial, info)) {
    case UsnRefresh::apply: break;
    case UsnRefresh::full_rescan_volume_changed:
        fprintf(stderr, "error: this scan is of another disk than the one in %s now; run a full scan\n",
                wide_to_utf8(root).c_str());
        return 2;
    case UsnRefresh::full_rescan_journal_wrapped:
        fprintf(stderr, "error: this scan is older than the oldest change Windows still knows, so changes "
                        "have been lost; run a full scan\n");
        return 2;
    default:
        fprintf(stderr, "error: Windows started a new change journal since this scan (id %llu, now %llu); "
                        "run a full scan\n",
                (unsigned long long)stored.journal_id, (unsigned long long)info.journal_id);
        return 2;
    }

    std::vector<UsnRecord> records;
    UsnReadStats rs;
    if (!usn_read(vol, stored, records, rs, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    usn_enable_backup_right();   // without it a few of Windows' own folders keep their old numbers
    UsnApplyStats as;
    if (!usn_apply(tree, records, UsnDisk(root), as)) {
        fprintf(stderr, "error: %s is empty; run a full scan\n", in.c_str());
        return 2;
    }

    UsnCheckpoint next;
    next.journal_id = info.journal_id;
    next.next_usn = info.next_usn;
    next.volume_serial = serial;
    if (!snapshot_save(tree, in, err, next, prov)) {
        fprintf(stderr, "error: could not write %s: %s\n", in.c_str(), err.c_str());
        return 1;
    }
    printf("Refreshed %s from %zu journal record(s)\n"
           "  %llu added, %llu removed, %llu measured again\n"
           "  %s in %llu file(s)\n",
           in.c_str(), records.size(), (unsigned long long)as.created, (unsigned long long)as.deleted,
           (unsigned long long)as.measured, human_bytes(tree.nodes[tree.root].size).c_str(),
           (unsigned long long)tree.nodes[tree.root].files);
    if (as.unreadable)
        fprintf(stderr, "warning: Windows did not show %llu changed item(s); they keep their old numbers. "
                        "A full scan as administrator reads everything.\n",
                (unsigned long long)as.unreadable);
    return 0;
}

int cmd_bench(const Args& a) {
    const int repeat = static_cast<int>(a.num("repeat", 3));
    if (repeat < 1) {
        fprintf(stderr, "error: --repeat must be positive\n");
        return 2;
    }
    BenchSeries series;
    for (int i = 0; i < repeat; ++i) {
        Tree tree;
        ScanResult res;
        ScanStats st;
        std::string err;
        if (!do_scan(a, tree, res, st, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return scan_fail_code(err);
        }
        const BenchSample s{i + 1, res.elapsed_s, res.files, res.dirs, res.bytes,
                            res.errors, st.depth_stops.load()};
        series.add(s);
        printf("  run %d: %.3fs  %.0f files/s  %.1f MiB/s  engine=%s\n",
               s.index, s.seconds, s.files_per_second(), s.mib_per_second(), res.engine_used.c_str());
        // Stable, unrounded counts travel with each row, even with --quiet.
        printf("  sample %d: files=%llu folders=%llu bytes=%llu unreadable=%llu depth_stops=%llu\n",
               s.index, (unsigned long long)s.files, (unsigned long long)s.folders,
               (unsigned long long)s.bytes, (unsigned long long)s.unreadable,
               (unsigned long long)s.depth_stops);
    }
    const BenchSample& best = series.best;
    printf("  selected run: %d\n", best.index);
    printf("\n  best of %d: %.3fs  %.0f files/s  %.1f MiB/s\n\n", repeat, best.seconds,
           best.files_per_second(), best.mib_per_second());
    if (series.counts_changed)
        fprintf(stderr, "warning: benchmark counts or logical bytes changed between runs. Repeat on a stable volume.\n");
    if (series.partial)
        fprintf(stderr, "warning: benchmark coverage is partial. Check unreadable entries and depth stops.\n");
    return 0;
}

// Scratch path for the self-test's snapshot round trip. The suite must pass
// from a read-only working directory (Program Files, a locked-down share), so
// nothing is written to the cwd: the file goes to the per-user temp directory
// and is deleted again. Empty string when even temp is unusable.
std::wstring selftest_scratch_path() {
    wchar_t dir[MAX_PATH + 1] = {0};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n > MAX_PATH) return {};
    wchar_t name[80] = {0};
    swprintf_s(name, L"volundex-selftest-%lu-%llu.volundex", GetCurrentProcessId(),
               (unsigned long long)GetTickCount64());
    return std::wstring(dir, n) + name;
}

// The VERSIONINFO resource is the only version metadata Windows, Intune and the
// installer can read from the binary, so the suite proves it exists and its
// fixed version agrees with src/volundex_version.h. A build that lost the .rc
// would otherwise still print a version while registering as unversioned (B4).
bool version_resource_matches(std::string& detail) {
    wchar_t exe[MAX_PATH] = {0};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        detail = "GetModuleFileNameW failed";
        return false;
    }
    const WORD kVersionType = 16;   // RT_VERSION
    HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(kVersionType));
    if (!res) res = FindResourceW(nullptr, L"VS_VERSION_INFO", MAKEINTRESOURCEW(kVersionType));
    if (!res) {
        detail = "no VERSIONINFO resource in " + wide_to_utf8(exe);
        return false;
    }
    HGLOBAL h = LoadResource(nullptr, res);
    const unsigned char* p = h ? (const unsigned char*)LockResource(h) : nullptr;
    const DWORD len = res ? SizeofResource(nullptr, res) : 0;
    if (!p || len < sizeof(VS_FIXEDFILEINFO)) {
        detail = "empty or unreadable version resource";
        return false;
    }

    // VS_VERSIONINFO: WORD wLength, wValueLength, wType; WCHAR szKey[]; padding;
    // VS_FIXEDFILEINFO. Walk the key instead of hard-coding 0x28.
    size_t off = 3 * sizeof(WORD);
    size_t k = 0;
    const wchar_t* key = (const wchar_t*)(p + off);
    while (off + (k + 1) * sizeof(wchar_t) <= len && key[k]) ++k;
    if (k == 0) {
        detail = "malformed version resource";
        return false;
    }
    off += (k + 1) * sizeof(wchar_t);
    off = (off + 3) & ~(size_t)3;
    if (off + sizeof(VS_FIXEDFILEINFO) > len) {
        detail = "version resource truncated";
        return false;
    }

    VS_FIXEDFILEINFO ffi{};
    memcpy(&ffi, p + off, sizeof ffi);
    if (ffi.dwSignature != 0xFEEF04BDu) {
        detail = "bad VS_FIXEDFILEINFO signature";
        return false;
    }
    const unsigned vmajor = (unsigned)(ffi.dwFileVersionMS >> 16);
    const unsigned vminor = (unsigned)(ffi.dwFileVersionMS & 0xFFFF);
    const unsigned vpatch = (unsigned)(ffi.dwFileVersionLS >> 16);
    if (vmajor != VOLUNDEX_VERSION_MAJOR || vminor != VOLUNDEX_VERSION_MINOR || vpatch != VOLUNDEX_VERSION_PATCH) {
        char buf[128];
        snprintf(buf, sizeof buf, "resource %u.%u.%u but header says %s", vmajor, vminor, vpatch,
                 VOLUNDEX_VERSION);
        detail = buf;
        return false;
    }
    detail = std::string("VERSIONINFO ") + VOLUNDEX_VERSION;
    return true;
}

} // namespace volundex::cli
