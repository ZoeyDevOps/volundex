// Volundex - `selftest`: the checks of the program as a whole
// SPDX-License-Identifier: Apache-2.0
#include "delete.h"
#include "cli.h"
#include "pattern.h"
#include "benchmark.h"

namespace volundex::cli {

bool internal_selftest(std::string& out) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        out += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) out += "  (" + detail + ")";
        out += "\n";
        if (!cond) ok = false;
    };

    {
        const std::string duplicate = "{\"threads\":1,\"threads\":2}";
        std::string why;
        RunSettings user;
        PolicySettings machine;
        ScanProfile profile;
        check("settings/duplicate-key", !runsettings_parse(duplicate, user, why) &&
              why.find("duplicate key") != std::string::npos, why);
        why.clear();
        check("policy/duplicate-key", !policy_parse(duplicate, machine, why) &&
              why.find("duplicate key") != std::string::npos, why);
        why.clear();
        check("profile/duplicate-key", !profile_parse(duplicate, profile, why) &&
              why.find("duplicate key") != std::string::npos, why);
    }

    // glob
    check("glob/*.log", match_glob(L"*.log", L"setup.log"));
    check("glob/dir", match_glob(L"*\\node_modules\\*", L"C:\\app\\node_modules\\x.js"));
    check("glob/neg", !match_glob(L"*.log", L"setup.txt"));
    check("glob/q?", match_glob(L"file?.txt", L"file1.txt"));

    // Snapshot naming. The shipped bug was a missing dot, which made the whole
    // snapshot list empty; these six cases pin the rule down permanently.
    check("snapshot/plain", is_snapshot_name("scan.volundex"));
    check("snapshot/upper", is_snapshot_name("SCAN.VOLUNDEX"));
    check("snapshot/ext-only", is_snapshot_name(".volundex"));
    check("snapshot/lookalike", !is_snapshot_name("scan.volundex.bak"));
    check("snapshot/no-ext", !is_snapshot_name("volundex"));
    check("snapshot/too-short", !is_snapshot_name(".den"));

    // API snapshot path resolver: only a plain NTFS leaf inside the
    // snapshot directory is accepted. Windows rewrites ADS colons, reserved
    // device names and trailing dots/spaces at open time, so those are refused
    // by name instead of writing a different file than the caller asked for.
    {
        const std::string base = "C:\\Volundex\\selftest\\snapshots";
        std::string rout, rerr;
        auto accepts = [&](const char* raw) {
            rout.clear();
            rerr.clear();
            return resolve_confined_for_selftest(raw, base, rout, rerr);
        };
        auto rejects = [&](const char* raw, const char* needle) {
            rout.clear();
            rerr.clear();
            const bool refused = !resolve_confined_for_selftest(raw, base, rout, rerr);
            return refused && rerr.find(needle) != std::string::npos;
        };
        check("snapshot/confined-plain",
              accepts("fine.volundex") && rout == base + "\\fine.volundex",
              rout + (rerr.empty() ? "" : " " + rerr));
        check("snapshot/confined-ads", rejects("ok.volundex:stream", "plain file name"), rerr);
        check("snapshot/confined-reserved", rejects("CON.volundex", "reserved Windows device name"),
              rerr);
        check("snapshot/confined-dotdot", rejects("..\\x.volundex", "\"..\""), rerr);
        check("snapshot/confined-trailing-dot", rejects("trail.volundex.", "plain file name"), rerr);
        check("snapshot/confined-trailing-space", rejects("trail.volundex ", "plain file name"),
              rerr);
        // Round-4 follow-up 2 (R4V2): a raw name ending in a separator used to
        // lose the separator in canonicalisation and write a file named
        // "trail"; a missing parent subdirectory answered 500; CONIN$,
        // CONOUT$ and CLOCK$ were missing from the reserved list.
        check("snapshot/confined-raw-trailing-separator",
              rejects("trail\\", "plain file name") && rejects("trail/", "plain file name"),
              rerr);
        check("snapshot/confined-parent-missing",
              rejects("a\\b.volundex", "parent directory does not exist") &&
                  rejects("a/b.volundex", "parent directory does not exist"),
              rerr);
        check("snapshot/confined-reserved-extended",
              rejects("CONIN$.volundex", "reserved Windows device name") &&
                  rejects("CONOUT$.volundex", "reserved Windows device name") &&
                  rejects("clock$.volundex", "reserved Windows device name") &&
                  rejects("CONIN$", "reserved Windows device name"),
              rerr);
        // R4V3: the reserved-name match normalises the stem before the first
        // dot -- superscript digits U+00B9/B2/B3 fold to 1/2/3 and spaces are
        // removed -- so the superscript COM1/LPT2/COM3 forms and "NUL .volundex"
        // are devices; an ordinary double dot in the middle of a name is still
        // accepted.
        check("snapshot/confined-reserved-normalized",
              rejects("COM\xC2\xB9.volundex", "reserved Windows device name") &&
                  rejects("LPT\xC2\xB2.x", "reserved Windows device name") &&
                  rejects("COM\xC2\xB3", "reserved Windows device name") &&
                  rejects("NUL .volundex", "reserved Windows device name"),
              rerr);
        check("snapshot/confined-double-dot-accepted",
              accepts("a..b.volundex") && rout == base + "\\a..b.volundex",
              rout + (rerr.empty() ? "" : " " + rerr));
        // Red-team follow-up: every raw path component is checked, not just the
        // final leaf, and reserved device names are refused at any depth. A
        // drive-prefixed absolute path that stays under the snapshot dir is
        // still a legitimate name.
        {
            const bool subdot = rejects("sub.\\ok3.volundex", "plain file name");
            const std::string subdot_err = rerr;
            check("snapshot/confined-raw-subdir-dot", subdot, subdot_err);
            const bool subres = rejects("sub\\CON.volundex", "reserved Windows device name");
            const std::string subres_err = rerr;
            check("snapshot/confined-subdir-reserved", subres, subres_err);
            const std::string abs_raw = base + "\\abs.volundex";
            check("snapshot/confined-absolute-drive",
                  accepts(abs_raw.c_str()) && rout == abs_raw,
                  rout + (rerr.empty() ? "" : " " + rerr));
        }
    }

    // Exit-code classes: configuration/usage refusals (policy, VSS, engine)
    // are exit 2 in every command; other run failures stay 1.
    check("exit/scan-fail-engine",
          scan_fail_code("engine: expected auto, mft or walk (got 'bogus')") == 2 &&
              scan_fail_code("--engine mft cannot scan an archive (C:\\x.zip); drop --engine "
                             "(auto detects zip)") == 2 &&
              scan_fail_code("scan failed") == 1);
    check("exit/scan-fail-policy-vss",
          scan_fail_code("policy key 'engine' denies engine mft") == 2 &&
              scan_fail_code("VSS shadow copy creation requires administrator privileges") == 2 &&
              scan_fail_code("") == 1);

    // NTFS record size ceiling. Garbage sizes were inflating rollups to
    // exabytes; the boundary is pinned here and enforced in mft.cpp.
    check("size/plausible", ntfs::plausible_record_size(1024, 4096));
    check("size/at-256TiB", ntfs::plausible_record_size(1ull << 48, 1ull << 48));
    check("size/over-256TiB", !ntfs::plausible_record_size((1ull << 48) + 1, 0));
    check("size/alloc-over", !ntfs::plausible_record_size(1024, 1ull << 50));

    // size parsing
    bool pok = false;
    check("parse/1G", parse_size("1G", &pok) == 1073741824ull && pok);
    check("parse/512", parse_size("512", &pok) == 512ull && pok);

    // ---- shell integration. The two Explorer keys are pure functions of
    // (root, target, exe), so what a fleet gets is pinned here without a single
    // registry write; the write/read/delete helpers are then exercised on a
    // scratch key of our own, never on Directory\shell.
    {
        const std::wstring exe = L"C:\\Program Files\\Volundex\\volundex.exe";
        const CtxEntry dir = ctx_entry(L"HKCU", false, exe);
        check("ctx/key-dir", dir.key == L"HKCU\\Software\\Classes\\Directory\\shell\\Volundex",
              wide_to_utf8(dir.key));
        check("ctx/command-dir",
              dir.command == L"\"C:\\Program Files\\Volundex\\volundex.exe\" scan \"%1\" --pause",
              wide_to_utf8(dir.command));
        const std::wstring app = L"C:\\Program Files\\Volundex\\VolundexApp.exe";
        check("ctx/app-dir", ctx_entry(L"HKCU", false, exe, app).command ==
                                 L"\"C:\\Program Files\\Volundex\\VolundexApp.exe\" \"%1\"");
        check("ctx/app-bg", ctx_entry(L"HKCU", true, exe, app).command ==
                                L"\"C:\\Program Files\\Volundex\\VolundexApp.exe\" \"%V\"");
        // What Explorer really passes for a drive, and back to what the server gets.
        auto through = [](const std::wstring& cmdline, size_t arg) {
            int n = 0;
            std::wstring got;
            if (LPWSTR* v = CommandLineToArgvW(cmdline.c_str(), &n)) {
                if ((size_t)n > arg) got = v[arg];
                LocalFree(v);
            }
            return got;
        };
        unsigned path_case = 0;
        for (const wchar_t* p : {L"C:\\", L"D:\\My files", L"C:\\a & b", L"\\\\srv\\share\\x y", L"D:\\x\\"}) {
            const std::wstring got = app_clean_path(through(L"\"" + app + L"\" \"" + p + L"\"", 1));
            check(("app/explorer-path-" + std::to_string(++path_case)).c_str(), got == p, wide_to_utf8(got));
            const std::wstring sent = through(app_server_command(exe, got), 4);
            check(("app/server-path-" + std::to_string(path_case)).c_str(), sent == p, wide_to_utf8(sent));
        }
        check("ctx/command-key", dir.command_key == dir.key + L"\\command");
        check("ctx/label", dir.label == L"Analyse with Volundex", wide_to_utf8(dir.label));
        check("ctx/icon", dir.icon == exe + L",0", wide_to_utf8(dir.icon));

        const CtxEntry bg = ctx_entry(L"HKCU", true, exe);
        check("ctx/key-bg",
              bg.key == L"HKCU\\Software\\Classes\\Directory\\Background\\shell\\Volundex",
              wide_to_utf8(bg.key));
        check("ctx/command-bg",
              bg.command == L"\"C:\\Program Files\\Volundex\\volundex.exe\" scan \"%V\" --pause",
              wide_to_utf8(bg.command));
        check("ctx/separate", bg.key != dir.key && bg.command_key != dir.command_key);

        const CtxEntry mach = ctx_entry(L"HKLM", false, exe);
        check("ctx/key-machine",
              mach.key == L"HKLM\\Software\\Classes\\Directory\\shell\\Volundex",
              wide_to_utf8(mach.key));

        // A path with a space and an ampersand must still be one argument, and
        // the dry-run flag must never end up in what Explorer runs.
        const CtxEntry odd = ctx_entry(L"HKCU", false, L"C:\\Tools & More\\volundex.exe");
        check("ctx/quote",
              odd.command.find(L"\"C:\\Tools & More\\volundex.exe\" scan \"%1\"") == 0,
              wide_to_utf8(odd.command));
        check("ctx/no-dry-run", dir.command.find(L"print-only") == std::wstring::npos);

        const std::wstring scratch =
            L"Software\\Volundex\\selftest-" + std::to_wstring(GetCurrentProcessId());
        std::wstring got;
        const LSTATUS wst = reg_write_sz(HKEY_CURRENT_USER, scratch, L"label", dir.label);
        if (wst != ERROR_SUCCESS) {
            // A policy that locks HKCU is reported, not failed: the suite has to
            // pass on a locked-down endpoint too.
            check("ctx/registry-roundtrip", true,
                  "skipped: HKCU is not writable (" + win32_error_text(wst) + ")");
        } else {
            const LSTATUS rst = reg_read_sz(HKEY_CURRENT_USER, scratch, L"label", got);
            check("ctx/registry-roundtrip", rst == ERROR_SUCCESS && got == dir.label,
                  rst == ERROR_SUCCESS ? wide_to_utf8(got) : win32_error_text(rst));
            reg_delete_value(HKEY_CURRENT_USER, scratch, L"label");
            const LSTATUS gst = reg_read_sz(HKEY_CURRENT_USER, scratch, L"label", got);
            check("ctx/registry-deleted", gst == ERROR_FILE_NOT_FOUND, win32_error_text(gst));
            RegDeleteTreeW(HKEY_CURRENT_USER, scratch.c_str());
            check("ctx/registry-cleaned", !reg_key_exists(HKEY_CURRENT_USER, scratch));
        }
    }

    // tree aggregation: root / a (file 100 + b (file 50))
    {
        Tree t;
        uint32_t a1 = t.add_node(0, L"a", 1, NF_DIR);
        uint32_t f1 = t.add_node(a1, L"one.bin", 7, 0);
        t.nodes[f1].size = 100;
        uint32_t b1 = t.add_node(a1, L"b", 1, NF_DIR);
        uint32_t f2 = t.add_node(b1, L"two.bin", 7, 0);
        t.nodes[f2].size = 50;
        t.aggregate();
        check("tree/root-size", t.nodes[0].size == 150, std::to_string(t.nodes[0].size));
        check("tree/a-size", t.nodes[a1].size == 150);
        check("tree/files", t.nodes[0].files == 2, std::to_string(t.nodes[0].files));
        check("tree/dirs", t.nodes[0].dirs == 2, std::to_string(t.nodes[0].dirs));
        check("tree/child-count", t.nodes[0].first_child != Node::kNoNode &&
                                       t.nodes[t.nodes[0].first_child].next_sib == Node::kNoNode);
        check("tree/path", t.path_of(f2) == "a\\b\\two.bin", t.path_of(f2));
        // snapshot round trip, written to the temp directory: the suite has to
        // pass from a read-only cwd such as Program Files
        const std::wstring scratch = selftest_scratch_path();
        const std::string sp = wide_to_utf8(scratch);
        std::string err;
        if (scratch.empty()) {
            check("snapshot/save", false, "no writable temp directory");
        } else if (snapshot_save(t, sp, err)) {
            Tree t2;
            bool loaded = snapshot_load(sp, t2, err);
            check("snapshot/roundtrip", loaded && t2.nodes.size() == t.nodes.size() &&
                                            t2.nodes[0].size == t.nodes[0].size && t2.path_of(2) == t.path_of(2));
            // Refusal provenance survives save -> load -> report_json,
            // which is the path `export` takes after a snapshot round trip.
            SnapshotProvenance pv;
            pv.refused_entries = 6;
            pv.depth_capped = true;
            pv.warnings.push_back("6 of 9 entries refused");
            SnapshotProvenance got;
            Tree t3;
            bool saved = snapshot_save(t, sp, err, UsnCheckpoint(), pv) &&
                         snapshot_load(sp, t3, err, nullptr, &got);
            ReportMeta pm;
            pm.root = t3.path_of(0);
            pm.refused_entries = got.refused_entries;
            pm.depth_capped = got.depth_capped;
            pm.warnings = got.warnings;
            const std::string pj = report_json(t3, pm, ReportOptions());
            check("snapshot/provenance-export",
                  saved && got.refused_entries == 6 && got.depth_capped &&
                      pj.find("\"refused_entries\":6") != std::string::npos &&
                      pj.find("\"depth_capped\":true") != std::string::npos &&
                      pj.find("6 of 9 entries refused") != std::string::npos,
                  saved ? "" : err);
            DeleteFileW(scratch.c_str());
        } else {
            check("snapshot/save", false, err);
        }
    }

    // views: a zero-byte file still belongs to the extension and age views; a
    // previous filter dropped it from both.
    {
        Tree t;
        t.nodes[0].flags = NF_DIR;   // scan_dispatch() marks the root as a folder
        uint32_t d = t.add_node(0, L"d", 1, NF_DIR);
        uint32_t z = t.add_node(d, L"zero.bin", 8, 0);
        t.nodes[z].size = 0;
        t.nodes[z].mtime = (int64_t)time(nullptr);
        uint32_t o = t.add_node(d, L"one.txt", 7, 0);
        t.nodes[o].size = 100;
        t.nodes[o].mtime = 0;   // no timestamp: sorted into the oldest bucket
        t.aggregate();
        check("tree/zero-totals", t.nodes[0].files == 2 && t.nodes[0].size == 100,
              std::to_string(t.nodes[0].files) + " files, " + std::to_string(t.nodes[0].size) + " B");
        const auto exts = by_extension(t, 10);
        bool zext = false, oext = false;
        uint64_t ext_files = 0;
        for (const auto& e : exts) {
            ext_files += e.second.second;
            if (e.first == ".bin" && e.second.first == 0 && e.second.second == 1) zext = true;
            if (e.first == ".txt" && e.second.first == 100 && e.second.second == 1) oext = true;
        }
        check("view/zero-extensions", zext && oext && ext_files == 2,
              std::to_string(ext_files) + " extension file(s)");
        check("tree/ages-of-damaged-dates",
              age_seconds(1700000000, INT64_MIN) == INT64_MAX && age_seconds(1700000000, 1699999990) == 10 &&
                  age_seconds(10, 1700000000) == -1699999990 &&
                  days_before(1700000000, INT64_MAX) == days_before(1700000000, 1000000) &&
                  days_before(1700000000, 1) == 1699913600);
        const auto ages = by_age(t);
        bool young_zero = false;
        uint64_t age_files = 0, age_bytes = 0;
        for (const auto& b : ages) {
            age_files += b.second.second;
            age_bytes += b.second.first;
            if (b.first == "< 30 days" && b.second.first == 0 && b.second.second == 1) young_zero = true;
        }
        check("view/zero-age", young_zero && age_files == 2 && age_bytes == 100,
              std::to_string(age_files) + " age file(s), " + std::to_string(age_bytes) + " B");
    }

    // dispatch: engine names are a closed set and an archive target refuses an
    // explicit disk engine instead of quietly scanning the zip.
    {
        wchar_t tdir[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tdir);
        const std::wstring zpath =
            tn ? std::wstring(tdir, tn) + L"volundex-engine-selftest-" +
                     std::to_wstring(GetCurrentProcessId()) + L".zip"
               : std::wstring();
        ZipWrite zw;
        std::string zerr;
        bool made = !zpath.empty() && zip_write_create(wide_to_utf8(zpath), zw, zerr) &&
                    zip_add_bytes(zw, "hello world", "one.txt", zerr) &&
                    zip_write_finish(zw, zerr);
        check("dispatch/zip-fixture", made, zerr);
        if (made) {
            auto run = [&](const char* eng, ScanResult& r) {
                ScanOptions so;
                so.path = zpath;
                so.engine = eng;
                Tree t;
                ScanStats st;
                return scan_dispatch(so, t, st, r, nullptr);
            };
            ScanResult r;
            const bool unknown_ok = run("bogus", r);
            check("dispatch/engine-unknown-refused",
                  !unknown_ok && r.error.find("engine: expected") != std::string::npos, r.error);
            const bool mft_ok = run("mft", r);
            check("dispatch/engine-zip-mft-refused",
                  !mft_ok && r.error.find("cannot scan an archive") != std::string::npos, r.error);
            const bool vhd_ok = run("vhd", r);
            check("dispatch/engine-zip-vhd-refused",
                  !vhd_ok && r.error.find("cannot scan an archive") != std::string::npos, r.error);
            const bool auto_ok = run("auto", r);
            check("dispatch/engine-zip-auto",
                  auto_ok && r.engine_used == "zip" && r.files == 1 && r.bytes == 11,
                  r.ok ? r.engine_used + ": " + std::to_string(r.files) + " file(s), " +
                             std::to_string(r.bytes) + " B"
                       : r.error);
            DeleteFileW(zpath.c_str());
        }
    }

    // json escaping
    {
        Json j;
        j.obj().key("a").v("line\n\"quoted\"").end_obj();
        check("json/escape", j.out.find("\\n") != std::string::npos && j.out.find("\\\"") != std::string::npos);
    }

    // ---- search result list: query hits as a
    // structured, persistable JSON list with the same fields the UI/API use.
    {
        Tree ft;
        const std::wstring fr = L"C:\\find-selftest";
        ft.names.assign(fr);
        ft.nodes[ft.root].name_len = (uint32_t)fr.size();
        ft.nodes[ft.root].flags = NF_DIR;
        const uint32_t f1 = ft.add_node(ft.root, L"small.txt", 9, NF_NONE);
        const uint32_t f2 = ft.add_node(ft.root, L"large.bin", 9, NF_NONE);
        ft.nodes[f1].size = 3; ft.nodes[f1].alloc = 8;
        ft.nodes[f2].size = 900; ft.nodes[f2].alloc = 904;
        ft.aggregate();
        QueryError qe;
        auto q = Query::compile("size:>100", qe);
        std::vector<FindHit> hits;
        bool trunc = false;
        const bool qok = q && find_by_query(ft, *q, 10, hits, trunc);
        const std::string jdoc = qok ? find_result_json(ft, "size:>100", hits, trunc) : std::string();
        const bool find_ok = qok && hits.size() == 1 && trunc == false &&
                             jdoc.find("\"count\":1") != std::string::npos &&
                             jdoc.find("\"path\":\"C:\\\\find-selftest\\\\large.bin\"") != std::string::npos &&
                             jdoc.find("\"size\":900") != std::string::npos &&
                             jdoc.find("\"is_dir\":false") != std::string::npos;
        check("find/json-result-list", find_ok, jdoc.substr(0, 120));
        const std::string empty_doc = find_result_json(ft, "size:>100000", {}, false);
        check("find/json-empty", empty_doc.find("\"count\":0") != std::string::npos &&
                                     empty_doc.find("\"results\":[]") != std::string::npos);

        // Basic search box matching + kind selection: plain terms
        // are case-insensitive substrings, wildcard terms are globs, and
        // files/folders/both are distinct choices.
        check("find/search-substring",
              basic_search_match(L"Quarterly Report.PDF", L"report") &&
                  basic_search_match(L"Quarterly Report.PDF", L"QUARTERLY") &&
                  !basic_search_match(L"notes.txt", L"report"));
        check("find/search-glob",
              basic_search_match(L"alpha.txt", L"*.txt") &&
                  !basic_search_match(L"alpha.txt", L"*.log"));
        {
            bool wf = false, wd = false;
            const bool k1 = find_kind_from_arg("files", wf, wd) && wf && !wd;
            const bool k2 = find_kind_from_arg("folders", wf, wd) && !wf && wd;
            const bool k3 = find_kind_from_arg("both", wf, wd) && wf && wd;
            const bool k4 = !find_kind_from_arg("nonsense", wf, wd);
            check("find/kind-values", k1 && k2 && k3 && k4);
        }
        // Multi-root search result JSON: roots array plus per-hit root.
        {
            Tree mt;
            mt.nodes[mt.root].flags = NF_DIR;
            const std::wstring vr = L"(multi)";
            mt.names.assign(vr);
            mt.nodes[mt.root].name_len = (uint32_t)vr.size();
            const uint32_t ra = mt.add_node(mt.root, L"C:\\one", 6, NF_DIR);
            const uint32_t rb = mt.add_node(mt.root, L"C:\\two", 6, NF_DIR);
            const uint32_t fa = mt.add_node(ra, L"aaa.txt", 7, NF_NONE);
            const uint32_t fb = mt.add_node(rb, L"bbb.txt", 7, NF_NONE);
            mt.nodes[fa].size = 10; mt.nodes[fb].size = 20;
            mt.aggregate();
            QueryError mqe;
            auto mq = Query::compile("ext:=.txt", mqe);
            std::vector<FindHit> mh;
            bool mtr = false;
            const bool mok = mq && find_by_query(mt, *mq, 10, mh, mtr);
            const std::string mdoc = mok ? find_result_json(mt, "ext:=.txt", mh, mtr) : std::string();
            check("find/multi-root-json",
                  mok && mh.size() == 2 &&
                      mdoc.find("\"roots\":[\"C:\\\\one\",\"C:\\\\two\"]") != std::string::npos &&
                      mdoc.find("\"root\":\"C:\\\\one\"") != std::string::npos &&
                      mdoc.find("\"root\":\"C:\\\\two\"") != std::string::npos,
                  mdoc.substr(0, 160));
            check("tree/multi-root-path",
                  mt.multi_root() && mt.path_of(fa) == "C:\\one\\aaa.txt" && mt.path_of(ra) == "C:\\one" &&
                      mt.path_of(mt.root) == "(multi)" && mh.size() == 2 && mh[0].path == mt.path_of(mh[0].id),
                  mt.path_of(fa));
        }
        // Two real folders in one scan. Everything that opens a file by its path
        // has to work as it does for one folder: a joined path like
        // "(multi)\\C:\\..." opens nothing, and the hashes came out as "-".
        {
            const std::wstring base = selftest_scratch_path() + L".roots";
            const std::wstring one = base + L"\\one", two = base + L"\\two", empty = one + L"\\empty";
            for (const std::wstring& d : {base, one, two, empty}) CreateDirectoryW(d.c_str(), nullptr);
            auto put = [](const std::wstring& p, const char* text) {
                HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
                if (h == INVALID_HANDLE_VALUE) return;
                DWORD done = 0;
                WriteFile(h, text, (DWORD)strlen(text), &done, nullptr);
                CloseHandle(h);
            };
            put(one + L"\\a.txt", "abc");
            put(two + L"\\b.txt", "a needle in the second folder");
            // 2001-09-09 01:46:40 UTC, long before the files in them.
            const uint64_t ticks = (1000000000ull + 11644473600ull) * 10000000ull;
            const FILETIME old{(DWORD)ticks, (DWORD)(ticks >> 32)};
            for (const std::wstring& d : {empty, one, two}) {
                HANDLE h = CreateFileW(d.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
                if (h == INVALID_HANDLE_VALUE) continue;
                SetFileTime(h, nullptr, nullptr, &old);
                CloseHandle(h);
            }
            Tree rt;
            ScanStats rst;
            ScanResult rres;
            ScanOptions ro;
            ro.engine = "walk";
            const bool rok = scan_targets({one, two}, ro, rt, rst, rres, nullptr, nullptr);
            uint32_t ia = Node::kNoNode, ib = Node::kNoNode, ione = Node::kNoNode, iempty = Node::kNoNode;
            for (uint32_t i = 0; i < rt.nodes.size(); ++i) {
                const std::wstring nm = rt.name_of(i);
                if (nm == L"a.txt") ia = i;
                else if (nm == L"b.txt") ib = i;
                else if (nm == one) ione = i;
                else if (nm == L"empty") iempty = i;
            }
            const bool found = rok && ia != Node::kNoNode && ib != Node::kNoNode &&
                               ione != Node::kNoNode && iempty != Node::kNoNode;
            check("multi/scan", found, rres.error);
            if (found) {
                ReportSideData side(rt);
                const auto owner = owner_of_path(rt.path_of(ia));
                check("multi/owner", !owner.empty() && owner != "-" &&
                      owner == owner_of_path(wide_to_utf8(one + L"\\a.txt")));
                const auto& rights = side.acl(ib);
                check("multi/permissions", !rights.empty() && rights != "-");
                check("multi/hash", side.md5(ia) == "900150983cd24fb0d6963f7d28e17f72", side.md5(ia));
                QueryError qe;
                auto q = Query::compile("content~needle", qe);
                std::vector<FindHit> hits;
                bool cut = false;
                const bool ran = q && find_by_query(rt, *q, 10, hits, cut);
                check("multi/content-search",
                      ran && hits.size() == 1 && hits[0].path == wide_to_utf8(two + L"\\b.txt"),
                      hits.empty() ? qe.message : hits[0].path);
                check("scan/folder-own-date",
                      rt.nodes[ione].mtime == 1000000000 && rt.nodes[iempty].mtime == 1000000000 &&
                          rt.nodes[ione].newest == (uint32_t)rt.nodes[ia].mtime &&
                          rt.nodes[ia].mtime > 1000000000 && rt.nodes[iempty].newest == 0,
                      iso8601(rt.nodes[ione].mtime));
                check("scan/created-date", rt.nodes[ia].ctime > 1000000000 && rt.nodes[ione].ctime > 1000000000,
                      iso8601(rt.nodes[ia].ctime));
                ScanOptions co = ro;
                co.path = one;
                co.include_only.newer_created_days = 1;
                Tree ct;
                ScanStats cst;
                ScanResult cres;
                check("scan/only-created-without-mft",
                      scan_dispatch(co, ct, cst, cres, nullptr) && ct.nodes[ct.root].files == 1, cres.error);
            }
            for (const std::wstring& f : {one + L"\\a.txt", two + L"\\b.txt"}) DeleteFileW(f.c_str());
            for (const std::wstring& d : {empty, one, two, base}) RemoveDirectoryW(d.c_str());
        }
    }

    // ---- saved search templates + search-settings files. Uses a
    // temp LOCALAPPDATA so the user's real template store is never touched.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-templates-selftest-" +
                                             std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        auto slurp = [](const std::string& p) {
            std::string b;
            if (FILE* f = fopen(p.c_str(), "rb")) {
                char buf[8192];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, f)) > 0) b.append(buf, got);
                fclose(f);
            }
            return b;
        };
        auto put = [](const std::wstring& p, const char* t) {
            FILE* f = _wfopen(p.c_str(), L"wb");
            if (!f) return false;
            const bool ok = fwrite(t, 1, strlen(t), f) == strlen(t);
            fclose(f);
            return ok;
        };
        wchar_t oldbuf[32768] = {0};
        const DWORD oldn = GetEnvironmentVariableW(L"LOCALAPPDATA", oldbuf, 32768);
        const std::wstring save_local = oldn > 0 && oldn < 32768 ? std::wstring(oldbuf, oldn)
                                                                 : std::wstring();
        if (base.empty()) {
            check("find/template-save", false, "no temp directory");
        } else {
            const std::wstring root = base + L"\\root";
            CreateDirectoryW(base.c_str(), nullptr);
            CreateDirectoryW(root.c_str(), nullptr);
            put(root + L"\\a.txt", "alpha");
            put(root + L"\\b.log", "bravo");
            put(root + L"\\c.jpg", "charlie");
            _wputenv_s(L"LOCALAPPDATA", base.c_str());
            const std::string store = search_templates_path();
            const std::string tfile = wide_to_utf8(base) + "\\pics-settings.json";
            const std::string lfile = wide_to_utf8(base) + "\\list.json";
            const std::string rfile = wide_to_utf8(base) + "\\docs-results.json";
            const std::string pfile = wide_to_utf8(base) + "\\pics-results.json";
            const std::string sfile = wide_to_utf8(base) + "\\paths-settings.json";
            const std::string ofile = wide_to_utf8(base) + "\\paths-results.json";

            Args sa;
            sa.command = L"find";
            sa.opt["save-template"].push_back("Docs");
            sa.opt["query"].push_back("group:Document files");
            const int save_rc = cmd_find(sa);
            check("find/template-save",
                  save_rc == 0 &&
                      slurp(store).find("\"name\":\"Docs\"") != std::string::npos &&
                      slurp(store).find("group:Document files") != std::string::npos,
                  "rc=" + std::to_string(save_rc) + " store=" + store);

            Args s2;
            s2.command = L"find";
            s2.opt["save-template"].push_back("Pics");
            s2.opt["query"].push_back("group:Image files");
            s2.opt["search-settings"].push_back(tfile);
            const int s2_rc = cmd_find(s2);
            const std::string ttext = slurp(tfile);
            check("find/template-file-save",
                  s2_rc == 0 && ttext.find("\"query\":\"group:Image files\"") != std::string::npos &&
                      ttext.find("\"version\":1") != std::string::npos,
                  "rc=" + std::to_string(s2_rc));

            Args la;
            la.command = L"find";
            la.opt["list-templates"].push_back("");
            la.opt["json"].push_back(lfile);
            const int list_rc = cmd_find(la);
            const std::string ltext = slurp(lfile);
            check("find/template-list",
                  list_rc == 0 && ltext.find("\"count\":2") != std::string::npos &&
                      ltext.find("\"name\":\"Docs\"") != std::string::npos &&
                      ltext.find("\"name\":\"Pics\"") != std::string::npos,
                  ltext.substr(0, 120));

            Args ra;
            ra.command = L"find";
            ra.path = root;
            ra.opt["template"].push_back("Docs");
            ra.opt["json"].push_back(rfile);
            ra.opt["no-history"].push_back("");
            const int replay_rc = cmd_find(ra);
            const std::string rtext = slurp(rfile);
            check("find/template-replay",
                  replay_rc == 0 && rtext.find("\"count\":2") != std::string::npos &&
                      rtext.find("a.txt") != std::string::npos &&
                      rtext.find("b.log") != std::string::npos,
                  rtext.substr(0, 120));

            Args pfa;
            pfa.command = L"find";
            pfa.path = root;
            pfa.opt["search-settings"].push_back(tfile);
            pfa.opt["json"].push_back(pfile);
            pfa.opt["no-history"].push_back("");
            const int pfa_rc = cmd_find(pfa);
            const std::string ptext = slurp(pfile);
            check("find/search-settings-load",
                  pfa_rc == 0 && ptext.find("\"count\":1") != std::string::npos &&
                      ptext.find("c.jpg") != std::string::npos,
                  ptext.substr(0, 120));

            {
                // Paths in a search-settings file are used when no path is on
                // the command line.
                Json pj;
                pj.obj();
                pj.key("version").v((long long)1);
                pj.key("query").v("ext:=.txt");
                pj.key("limit").v((long long)5);
                pj.key("paths").arr();
                pj.v(wide_to_utf8(root));
                pj.end_arr().end_obj();
                if (FILE* f = fopen(sfile.c_str(), "wb")) {
                    fwrite(pj.out.data(), 1, pj.out.size(), f);
                    fclose(f);
                }
                Args sf;
                sf.command = L"find";
                sf.opt["search-settings"].push_back(sfile);
                sf.opt["json"].push_back(ofile);
                sf.opt["no-history"].push_back("");
                const int sf_rc = cmd_find(sf);
                const std::string otext = slurp(ofile);
                check("find/search-settings-paths",
                      sf_rc == 0 && otext.find("\"count\":1") != std::string::npos &&
                          otext.find("a.txt") != std::string::npos,
                      otext.substr(0, 120));
            }

            {
                // Strict parser like settings: unknown key names the key and
                // byte offset, wrong types, duplicate keys and trailing data
                // are all refused.
                SearchSettingsFile sf;
                std::string pe;
                const bool b1 = !search_settings_parse_text("{\"version\":1,\"bogus\":2}", sf, pe) &&
                                pe.find("unknown key 'bogus'") != std::string::npos &&
                                pe.find("at byte") != std::string::npos;
                std::string pe2;
                const bool b2 = !search_settings_parse_text("{\"version\":1,\"query\":5}", sf, pe2) &&
                                pe2.find("expected a string") != std::string::npos;
                std::string pe3;
                const bool b3 = !search_settings_parse_text("{\"query\":\"a\",\"query\":\"b\"}", sf, pe3) &&
                                pe3.find("duplicate key") != std::string::npos;
                std::string pe4;
                const bool b4 = !search_settings_parse_text("{\"version\":1} x", sf, pe4) &&
                                pe4.find("trailing characters") != std::string::npos;
                check("find/template-json-strict", b1 && b2 && b3 && b4,
                      pe.empty() ? pe2 : pe);
            }

            {
                Args ro_del;
                ro_del.command = L"find";
                ro_del.opt["delete-template"].push_back("Docs");
                ro_del.opt["read-only"].push_back("");
                const int rd = cmd_find(ro_del);
                Args ro_save;
                ro_save.command = L"find";
                ro_save.opt["save-template"].push_back("Blocked");
                ro_save.opt["query"].push_back("ext:=.txt");
                ro_save.opt["read-only"].push_back("");
                const int rs = cmd_find(ro_save);
                check("find/template-readonly",
                      rd == 2 && rs == 2 &&
                          slurp(store).find("\"name\":\"Docs\"") != std::string::npos &&
                          slurp(store).find("Blocked") == std::string::npos,
                      "delete rc=" + std::to_string(rd) + " save rc=" + std::to_string(rs));
            }

            {
                Args del;
                del.command = L"find";
                del.opt["delete-template"].push_back("Docs");
                const int drc = cmd_find(del);
                Args la2;
                la2.command = L"find";
                la2.opt["list-templates"].push_back("");
                la2.opt["json"].push_back(lfile + ".2");
                const int lrc = cmd_find(la2);
                const std::string l2 = slurp(lfile + ".2");
                Args miss;
                miss.command = L"find";
                miss.opt["delete-template"].push_back("NoSuch");
                const int mrc = cmd_find(miss);
                check("find/template-delete",
                      drc == 0 && lrc == 0 &&
                          l2.find("\"count\":1") != std::string::npos &&
                          l2.find("\"name\":\"Docs\"") == std::string::npos &&
                          mrc == 1,
                      "delete rc=" + std::to_string(drc) + " missing rc=" + std::to_string(mrc));
            }

            _wputenv_s(L"LOCALAPPDATA", save_local.c_str());
            DeleteFileW(utf8_to_wide(store).c_str());
            DeleteFileW(utf8_to_wide(tfile).c_str());
            DeleteFileW(utf8_to_wide(lfile).c_str());
            DeleteFileW(utf8_to_wide(lfile + ".2").c_str());
            DeleteFileW(utf8_to_wide(rfile).c_str());
            DeleteFileW(utf8_to_wide(pfile).c_str());
            DeleteFileW(utf8_to_wide(sfile).c_str());
            DeleteFileW(utf8_to_wide(ofile).c_str());
            RemoveDirectoryW((base + L"\\Volundex").c_str());
            DeleteFileW((root + L"\\a.txt").c_str());
            DeleteFileW((root + L"\\b.log").c_str());
            DeleteFileW((root + L"\\c.jpg").c_str());
            RemoveDirectoryW(root.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }

    // ---- restricted mode: --restricted-mode or
    // VOLUNDEX_RESTRICTED=1 refuses the admin surface with exit 2 while scans and
    // report output keep working.
    {
        Args rf;
        rf.opt["restricted-mode"].push_back("");
        check("restricted/flag", restricted_mode(rf) && !restricted_mode(Args{}));
        const char* oldenv = std::getenv("VOLUNDEX_RESTRICTED");
        const std::string saved_env = oldenv ? oldenv : "";
        _putenv_s("VOLUNDEX_RESTRICTED", "1");
        const bool env_on = restricted_mode(Args{}) &&
                            restricted_blocks_action("schedule-create");
        _putenv_s("VOLUNDEX_RESTRICTED", "0");
        const bool env_off = !restricted_mode(Args{});
        _putenv_s("VOLUNDEX_RESTRICTED", saved_env.c_str());
        check("restricted/env", env_on && env_off);
        check("restricted/blocks-actions",
              restricted_blocks_action("schedule-create") &&
                  restricted_blocks_action("schedule-remove") &&
                  restricted_blocks_action("settings-import") &&
                  restricted_blocks_action("settings-reset") &&
                  restricted_blocks_action("settings-init") &&
                  restricted_blocks_action("context-menu") &&
                  restricted_blocks_action("register-source") &&
                  restricted_blocks_action("excludes-edit") &&
                  restricted_blocks_action("search-template-edit") &&
                  restricted_blocks_action("history-append"));
        check("restricted/allows-reporting",
              !restricted_blocks_action("scan") && !restricted_blocks_action("export") &&
                  !restricted_blocks_action("list") && !restricted_blocks_action("find"));

        Args sa;
        sa.command = L"schedule";
        sa.opt["path"].push_back("C:\\nope");
        sa.opt["restricted-mode"].push_back("");
        const int sched_rc = cmd_schedule(sa);
        Args se;
        se.command = L"settings";
        se.path = L"reset";
        se.opt["restricted-mode"].push_back("");
        const int set_reset_rc = cmd_settings(se);
        Args si;
        si.command = L"settings";
        si.path = L"import";
        si.opt["_extra"].push_back("no-such-settings.json");
        si.opt["restricted-mode"].push_back("");
        const int set_import_rc = cmd_settings(si);
        check("restricted/refuses-admin-commands",
              sched_rc == 2 && set_reset_rc == 2 && set_import_rc == 2,
              "schedule=" + std::to_string(sched_rc) + " reset=" +
                  std::to_string(set_reset_rc) + " import=" + std::to_string(set_import_rc));

        Args ca;
        ca.opt["register-context-menu"].push_back("");
        ca.opt["print-only"].push_back("");
        ca.opt["restricted-mode"].push_back("");
        const int ctx_rc = cmd_context_menu(ca);
        Args ts;
        ts.command = L"find";
        ts.opt["save-template"].push_back("Blocked");
        ts.opt["query"].push_back("ext:=.txt");
        ts.opt["restricted-mode"].push_back("");
        const int tpl_rc = cmd_find(ts);
        check("restricted/refuses-context-template", ctx_rc == 2 && tpl_rc == 2,
              "context-menu=" + std::to_string(ctx_rc) + " template=" + std::to_string(tpl_rc));

        // Env switch refuses too without the flag.
        _putenv_s("VOLUNDEX_RESTRICTED", "1");
        Args sa2;
        sa2.command = L"schedule";
        sa2.opt["path"].push_back("C:\\nope");
        const int env_sched_rc = cmd_schedule(sa2);
        _putenv_s("VOLUNDEX_RESTRICTED", saved_env.c_str());
        check("restricted/env-refusal", env_sched_rc == 2, std::to_string(env_sched_rc));

        // A scan-driven find and its report still work under restricted mode.
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-restricted-selftest-" +
                                             std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        if (base.empty()) {
            check("restricted/allows-scan-report", false, "no temp directory");
        } else {
            const std::wstring root = base + L"\\root";
            CreateDirectoryW(base.c_str(), nullptr);
            CreateDirectoryW(root.c_str(), nullptr);
            if (FILE* f = _wfopen((root + L"\\one.txt").c_str(), L"wb")) {
                fwrite("x", 1, 1, f);
                fclose(f);
            }
            const std::string out = wide_to_utf8(base) + "\\result.json";
            Args fa;
            fa.command = L"find";
            fa.path = root;
            fa.opt["query"].push_back("ext:=.txt");
            fa.opt["json"].push_back(out);
            fa.opt["restricted-mode"].push_back("");
            fa.opt["no-history"].push_back("");
            const int frc = cmd_find(fa);
            std::string doc;
            if (FILE* f = fopen(out.c_str(), "rb")) {
                char buf[4096];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, f)) > 0) doc.append(buf, got);
                fclose(f);
            }
            check("restricted/allows-scan-report",
                  frc == 0 && doc.find("\"count\":1") != std::string::npos &&
                      doc.find("one.txt") != std::string::npos,
                  "rc=" + std::to_string(frc));
            DeleteFileW(utf8_to_wide(out).c_str());
            DeleteFileW((root + L"\\one.txt").c_str());
            RemoveDirectoryW(root.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }

    // ---- global typed excludes and read-only lockdown
    {
        std::vector<std::string> rules;
        std::string xerr;
        const bool ok_parse = excludes_parse(
            "# comment\n\next:=.tmp\r\nname~*.bak\n", rules, xerr) &&
            rules.size() == 2 && rules[0] == "ext:=.tmp" && rules[1] == "name~*.bak";
        check("excludes/parse-comments", ok_parse, xerr);
        const bool bad_parse = !excludes_parse("ext:=.tmp\nsize:>\n", rules, xerr) &&
                               xerr.find("line 2") != std::string::npos;
        check("excludes/parse-refusal", bad_parse, xerr);
        const std::string comb = excludes_combined("size:>5", {"ext:=.tmp", "name~*.bak"});
        QueryError qe;
        const bool comb_ok = comb == "(size:>5) , (ext:=.tmp) , (name~*.bak)" &&
                             Query::compile(comb, qe) != nullptr;
        check("excludes/combined-query", comb_ok, comb);

        check("readonly/flag", read_only_mode(([]{ Args aa; aa.opt["read-only"].push_back(""); return aa; })()));
        check("readonly/blocks-schedule", readonly_blocks_action("schedule-create") &&
                                             readonly_blocks_action("settings-import") &&
                                             readonly_blocks_action("history-append"));
        check("readonly/allows-reporting", !readonly_blocks_action("scan") &&
                                               !readonly_blocks_action("export") &&
                                               !readonly_blocks_action("list"));
    }

    // ---- scan targets: list parsing, dedupe/overlap rules, globs, drives.
    // Pure string functions first - no filesystem access at all - then wildcard
    // expansion against the temp directory, so the suite still passes from a
    // read-only cwd and without elevation.
    {
        const auto lines = targets_parse_list(
            "C:\\a\nD:\\b\r\n# full-line comment\n\n   \n  # indented comment\nE:\\c");
        check("targets/lines", lines.size() == 3 && lines[0] == "C:\\a" &&
                                   lines[1] == "D:\\b" && lines[2] == "E:\\c",
              std::to_string(lines.size()));

        const auto quoted = targets_parse_list("\"C:\\a b\"\r\n");
        check("targets/quotes", quoted.size() == 1 && quoted[0] == "C:\\a b",
              quoted.empty() ? "(empty)" : quoted[0]);

        check("targets/comments", targets_parse_list("#a\n   #b\n\t#c\n").empty());
        check("targets/utf8-bom", targets_parse_list("\xEF\xBB\xBF" "C:\\a\n").size() == 1);

        std::string u16("\xFF\xFE", 2);
        for (char c : std::string("C:\\a\r\n")) { u16 += c; u16 += '\0'; }
        const auto wlines = targets_parse_list(targets_file_text(u16));
        check("targets/utf16le-bom", wlines.size() == 1 && wlines[0] == "C:\\a",
              wlines.empty() ? "(empty)" : wlines[0]);

        const std::vector<std::wstring> dup_in = {L"C:\\Users", L"c:\\USERS"};
        std::vector<std::wstring> dup_out;
        std::string perr;
        check("targets/dedupe", targets_prune(dup_in, dup_out, perr) && dup_out.size() == 1,
              std::to_string(dup_out.size()));

        const std::vector<std::wstring> nest_in = {L"C:\\Users", L"C:\\", L"D:\\Data"};
        std::vector<std::wstring> nest_out;
        check("targets/nested-rejected",
              !targets_prune(nest_in, nest_out, perr) && nest_out.empty() &&
                  perr.find("inside") != std::string::npos,
              perr);

        const std::vector<std::wstring> keep_in = {L"C:\\Users", L"D:\\Data", L"C:\\Windows"};
        std::vector<std::wstring> keep_out;
        check("targets/disjoint", targets_prune(keep_in, keep_out, perr) && keep_out.size() == 3,
              std::to_string(keep_out.size()));

        check("targets/within", targets_is_within(L"C:\\Users\\Anna", L"C:\\Users") &&
                                    targets_is_within(L"C:\\", L"C:\\") &&
                                    !targets_is_within(L"C:\\Users2", L"C:\\Users") &&
                                    !targets_is_within(L"D:\\Data", L"C:\\Users"));

        std::wstring gdir, gleaf;
        check("targets/glob-split", targets_split_glob(L"D:\\Projects\\*", gdir, gleaf) &&
                                        gdir == L"D:\\Projects" && gleaf == L"*");
        check("targets/glob-none", !targets_split_glob(L"D:\\Projects", gdir, gleaf));

        std::string prerr;
        check("targets/priority",
              targets_priority("idle", prerr) == THREAD_PRIORITY_IDLE &&
                  targets_priority("lowest", prerr) == THREAD_PRIORITY_LOWEST &&
                  targets_priority("above", prerr) == THREAD_PRIORITY_ABOVE_NORMAL &&
                  targets_priority("highest", prerr) == THREAD_PRIORITY_HIGHEST &&
                  targets_priority("normal", prerr) == THREAD_PRIORITY_NORMAL && prerr.empty());
        check("targets/priority-bad",
              targets_priority("ludicrous", prerr) == THREAD_PRIORITY_NORMAL && !prerr.empty(),
              prerr);
    }
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-glob-selftest-" +
                                           std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        if (base.empty()) {
            check("targets/glob-expand", false, "no writable temp directory");
        } else {
            const std::wstring alpha = base + L"\\volundex-glob-alpha";
            const std::wstring beta = base + L"\\volundex-glob-beta";
            CreateDirectoryW(base.c_str(), nullptr);
            CreateDirectoryW(alpha.c_str(), nullptr);
            CreateDirectoryW(beta.c_str(), nullptr);
            CreateDirectoryW((alpha + L"\\leaf").c_str(), nullptr);
            CreateDirectoryW((beta + L"\\leaf").c_str(), nullptr);
            const HANDLE fh = CreateFileW((base + L"\\volundex-glob-loose.txt").c_str(),
                                          GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                          FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);

            std::vector<std::wstring> got;
            std::string gerr;
            const bool okg = targets_expand_glob(wide_to_utf8(base + L"\\volundex-glob-*"), got, gerr);
            check("targets/glob-expand",
                  okg && got.size() == 2 &&
                      got[0].compare(got[0].size() - 5, 5, L"alpha") == 0 &&
                      got[1].compare(got[1].size() - 4, 4, L"beta") == 0,
                  okg ? std::to_string(got.size()) : gerr);

            std::vector<std::wstring> none;
            check("targets/glob-nomatch",
                  !targets_expand_glob(wide_to_utf8(base + L"\\no-such-*"), none, gerr) &&
                      !gerr.empty(), gerr);

            std::vector<std::wstring> one;
            check("targets/glob-dirs-only",
                  !targets_expand_glob(wide_to_utf8(base + L"\\volundex-glob-loose.*"), one, gerr) &&
                      one.empty() && gerr.find("matched nothing") != std::string::npos,
                  gerr);

            // One wildcard component matches one level, not a recursive walk:
            // "<base>\volundex-glob-*\leaf" must reach the leaf under both.
            std::vector<std::wstring> deep;
            check("targets/glob-two-level",
                  targets_expand_glob(wide_to_utf8(base + L"\\volundex-glob-*\\leaf"), deep, gerr) &&
                      deep.size() == 2,
                  std::to_string(deep.size()));

            DeleteFileW((base + L"\\volundex-glob-loose.txt").c_str());
            RemoveDirectoryW((alpha + L"\\leaf").c_str());
            RemoveDirectoryW((beta + L"\\leaf").c_str());
            RemoveDirectoryW(alpha.c_str());
            RemoveDirectoryW(beta.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }
    {
        const auto dv = drives_list();
        bool sane = !dv.empty();
        for (const auto& d : dv) {
            if (d.letter < L'A' || d.letter > L'Z' || d.path.size() != 3) sane = false;
            if (d.type.empty()) sane = false;
        }
        check("drives/list", sane, std::to_string(dv.size()));
    }

    // ---- --paths-file: one independent scan per line of a list, per-path
    // verdicts, exit 1 when any path was refused. Runs the real command
    // against a small fixture tree in the temp directory.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-paths-selftest-" +
                                           std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        if (base.empty()) {
            check("pathsfile/scan", false, "no temp directory");
        } else {
            const std::wstring dir_a = base + L"\\a";
            const std::wstring dir_b = base + L"\\b";
            CreateDirectoryW(base.c_str(), nullptr);
            CreateDirectoryW(dir_a.c_str(), nullptr);
            CreateDirectoryW(dir_b.c_str(), nullptr);
            auto put = [](const std::wstring& p, const char* text) {
                FILE* fh = _wfopen(p.c_str(), L"wb");
                if (!fh) return false;
                const bool ok = fwrite(text, 1, strlen(text), fh) == strlen(text);
                fclose(fh);
                return ok;
            };
            put(dir_a + L"\\a.txt", "alpha\n");
            put(dir_b + L"\\b.txt", "beta\n");
            const std::wstring listf = base + L"\\list.txt";
            const std::string utf8 = wide_to_utf8(base);
            // One good path, a second good path, a missing path, a comment and
            // a duplicate of the first: 3 verdicts that scanned, 1 refused.
            put(listf,
                (utf8 + "\\a\n"
                 "# only full-line comments\n"
                 + utf8 + "\\b\r\n"
                 + utf8 + "\\no-such-folder\n"
                 + utf8 + "\\a\n").c_str());
            const std::wstring jsonf = base + L"\\verdicts.json";
            Args pa;
            pa.command = L"scan";
            pa.opt["paths-file"].push_back(wide_to_utf8(listf));
            pa.opt["engine"].push_back("walk");
            pa.opt["json"].push_back(wide_to_utf8(jsonf));
            const int rc = cmd_scan_paths(pa);
            check("pathsfile/exit-refused", rc == 1, std::to_string(rc));
            std::string jbytes;
            if (FILE* jf = _wfopen(jsonf.c_str(), L"rb")) {
                char jbuf[8192];
                size_t got;
                while ((got = fread(jbuf, 1, sizeof jbuf, jf)) > 0) jbytes.append(jbuf, got);
                fclose(jf);
            }
            check("pathsfile/json-verdicts",
                  jbytes.find("\"refused\":1") != std::string::npos &&
                      jbytes.find("\"scanned\":3") != std::string::npos &&
                      jbytes.find("\"ok\":false") != std::string::npos &&
                      jbytes.find("\"error\":") != std::string::npos &&
                      jbytes.find("no-such-folder") != std::string::npos,
                  jbytes.empty() ? "json not written" : jbytes.substr(0, 160));
            _wremove(listf.c_str());
            _wremove(jsonf.c_str());
            DeleteFileW((dir_a + L"\\a.txt").c_str());
            DeleteFileW((dir_b + L"\\b.txt").c_str());
            RemoveDirectoryW(dir_a.c_str());
            RemoveDirectoryW(dir_b.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }

    // ---- an output file that is named is the one that is written (2026-12-21)
    {
        Args e, r;
        std::string why;
        e.path = L"a.volundex";
        e.opt["csv"] = {"b.csv"};
        check("export/named-file-is-used", export_file_args(e, r, why) && r.get("format") == "csv" && r.get("out") == "b.csv");
        Args two = e, both = e, plain;
        two.opt["pdf"] = {"b.pdf"};
        both.opt["out"] = {"c.csv"};
        plain.opt["format"] = {"json"};
        plain.opt["out"] = {"c.json"};
        check("export/one-file-at-a-time", !export_file_args(two, r, why) && !export_file_args(both, r, why) &&
                                               export_file_args(plain, r, why) && r.get("out") == "c.json");
        e.opt["_extra"] = {"stray"};
        check("cli/unused-argument-is-named", stray_argument(e, "export", why) && why.find("stray") != std::string::npos &&
                                                  !stray_argument(e, "scan", why) && !stray_argument(plain, "export", why));
    }

    // ---- settings export/import: the real command, against temp
    // files only -- the user's active settings at %LOCALAPPDATA%\\Volundex are
    // never touched, because --apply's destination is redirected with --out.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-settings-selftest-" +
                                           std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        auto slurp = [](const std::string& p) {
            std::string b;
            if (FILE* fh = fopen(p.c_str(), "rb")) {
                char buf[8192];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, fh)) > 0) b.append(buf, got);
                fclose(fh);
            }
            return b;
        };
        if (base.empty()) {
            check("settings/cli-roundtrip", false, "no temp directory");
        } else {
            CreateDirectoryW(base.c_str(), nullptr);
            const std::string sb = wide_to_utf8(base);
            const std::string f1 = sb + "\\s1.json";
            const std::string f2 = sb + "\\s2.json";
            const std::string f3 = sb + "\\s3.json";
            const std::string fst = sb + "\\store.json";
            const std::string fbad = sb + "\\bad.json";
            // The source: the canonical defaults, written through the library
            // so the test does not depend on what this machine has applied.
            const std::string c1 = runsettings_canonical_text(RunSettings{});
            if (FILE* fh = fopen(f1.c_str(), "wb")) {
                fwrite(c1.data(), 1, c1.size(), fh);
                fclose(fh);
            }
            if (FILE* fh = fopen(fbad.c_str(), "wb")) {
                const char* bad = "{\"targets\": [\"C:\\\\\\\"], \"widi\": true}";
                fwrite(bad, 1, strlen(bad), fh);
                fclose(fh);
            }
            Args ea;
            ea.command = L"settings";
            ea.path = L"export";
            ea.opt["from"].push_back(f1);
            ea.opt["out"].push_back(f2);
            const int rc_e = cmd_settings(ea);
            Args ia;
            ia.command = L"settings";
            ia.path = L"import";
            ia.opt["_extra"].push_back(f1);
            ia.opt["apply"].push_back("");
            ia.opt["out"].push_back(fst);
            const int rc_i = cmd_settings(ia);
            Args ea2;
            ea2.command = L"settings";
            ea2.path = L"export";
            ea2.opt["from"].push_back(fst);
            ea2.opt["out"].push_back(f3);
            const int rc_e2 = cmd_settings(ea2);
            check("settings/cli-roundtrip",
                  rc_e == 0 && rc_i == 0 && rc_e2 == 0 && !slurp(f1).empty() &&
                      slurp(f1) == slurp(f2) && slurp(f2) == slurp(f3),
                  "export rc=" + std::to_string(rc_e) + " import rc=" +
                      std::to_string(rc_i) + " reexport rc=" + std::to_string(rc_e2));
            // A dry-run import changes nothing and exits 0.
            Args id;
            id.command = L"settings";
            id.path = L"import";
            id.opt["_extra"].push_back(f1);
            check("settings/cli-dryrun", cmd_settings(id) == 0);
            // Unknown keys are still refused through the command, naming the
            // key and the byte offset.
            Args ib;
            ib.command = L"settings";
            ib.path = L"import";
            ib.opt["_extra"].push_back(fbad);
            check("settings/cli-unknown-key", cmd_settings(ib) == 2);
            // Export refuses to overwrite an existing destination.
            Args ec;
            ec.command = L"settings";
            ec.path = L"export";
            ec.opt["from"].push_back(f1);
            ec.opt["out"].push_back(f2);
            check("settings/cli-no-overwrite", cmd_settings(ec) == 1);
            // `--settings FILE --json OUT`: the flag names the export's file,
            // so a settings file without an export block must not be refused.
            {
                Args ra;
                ra.opt["json"].push_back("C:\\out\\report.json");
                ScanProfile rp;
                rp.targets = {"C:\\"};
                std::string rerr;
                profile_apply_overrides(rp, overrides_from_args(ra));
                const bool named = profile_check(rp, rerr) && rp.exp.format == "json" &&
                                   rp.exp.out == "C:\\out\\report.json";
                // A bare flag names no file: still refused, never borrowed.
                Args rb;
                rb.opt["json"].push_back("");
                ScanProfile rq;
                rq.targets = rp.targets;
                std::string berr;
                profile_apply_overrides(rq, overrides_from_args(rb));
                check("settings/cli-report-flag-names-its-file",
                      named && !profile_check(rq, berr) &&
                          berr.find("export.out") != std::string::npos,
                      rerr + " | bare: " + berr);
            }
            DeleteFileW(utf8_to_wide(f1).c_str());
            DeleteFileW(utf8_to_wide(f2).c_str());
            DeleteFileW(utf8_to_wide(f3).c_str());
            DeleteFileW(utf8_to_wide(fst).c_str());
            DeleteFileW(utf8_to_wide(fbad).c_str());
            RemoveDirectoryW(base.c_str());
        }
    }

    // ---- machine policy at the command boundary: --settings overrides the
    // user store, policy refuses a conflicting --settings with exit 2, and
    // serve denies a non-loopback bind by default.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-policy-cli-" +
                                           std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        auto env_get = [](const wchar_t* n) {
            const wchar_t* v = _wgetenv(n);
            return v ? std::wstring(v) : std::wstring();
        };
        auto env_set = [](const wchar_t* n, const std::wstring& v) {
            _wputenv_s(n, v.c_str());
        };
        if (base.empty()) {
            check("policy/cli", false, "no temp directory");
        } else {
            const std::wstring save_file = env_get(L"VOLUNDEX_POLICY_FILE");
            const std::wstring save_reg = env_get(L"VOLUNDEX_POLICY_REGISTRY");
            const std::wstring save_local = env_get(L"LOCALAPPDATA");
            const bool saved_armed = policy_test_hooks_armed;
            policy_test_hooks_armed = true;   // in-process selftest arms the hooks
            const std::wstring target = base + L"\\target";
            const std::wstring data_dir = base + L"\\Volundex";
            CreateDirectoryW(base.c_str(), nullptr);
            CreateDirectoryW(target.c_str(), nullptr);
            CreateDirectoryW(data_dir.c_str(), nullptr);
            auto put = [](const std::wstring& p, const char* text) {
                FILE* f = _wfopen(p.c_str(), L"wb");
                if (!f) return false;
                const bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
                fclose(f);
                return ok;
            };
            put(target + L"\\file.txt", "policy cli fixture\n");
            const std::wstring store_w = base + L"\\Volundex\\settings.json";
            const std::wstring user_w = base + L"\\user.json";
            const std::wstring pol_w = base + L"\\policy.json";
            put(store_w, "{ this store is deliberately corrupt");
            put(user_w, "{\"threads\": 2, \"engine\": \"walk\"}");
            put(pol_w, "{\"threads\": 4}");
            const std::string user_s = wide_to_utf8(user_w);
            env_set(L"LOCALAPPDATA", base);
            env_set(L"VOLUNDEX_POLICY_REGISTRY", L"none");

            // --settings beats the user store: even a corrupt store cannot stop
            // the explicit file, and the file omits targets (CLI supplies it).
            env_set(L"VOLUNDEX_POLICY_FILE", L"none");
            Args sa;
            sa.command = L"scan";
            sa.path = target;
            sa.opt["settings"].push_back(user_s);
            sa.opt["quiet"].push_back("");
            const int rc_s = cmd_scan(sa);
            check("policy/cli-settings-beats-user", rc_s == 0, std::to_string(rc_s));

            // Policy beats --settings: a conflicting policy-controlled key is
            // refused with exit 2 (the error names the policy key on stderr).
            env_set(L"VOLUNDEX_POLICY_FILE", pol_w);
            Args sb;
            sb.command = L"scan";
            sb.path = target;
            sb.opt["settings"].push_back(user_s);
            sb.opt["quiet"].push_back("");
            const int rc_p = cmd_scan(sb);
            check("policy/cli-policy-beats-settings", rc_p == 2, std::to_string(rc_p));

            // serve default deny: even with a token, a non-loopback bind needs
            // policy allow-bind=true. The refusal happens before any listener.
            env_set(L"VOLUNDEX_POLICY_FILE", L"none");
            Args sv;
            sv.command = L"serve";
            sv.opt["bind"].push_back("0.0.0.0");
            sv.opt["token"].push_back("selftest-token");
            const int rc_v = cmd_serve(sv);
            check("policy/cli-serve-default-deny", rc_v == 2, std::to_string(rc_v));

            // Every scan-backed command must use exit 2 for a policy refusal.
            // du and top reach do_scan directly and used to flatten it to 1.
            env_set(L"VOLUNDEX_POLICY_FILE", pol_w);
            Args sd;
            sd.command = L"du";
            sd.path = target;
            sd.opt["threads"].push_back("8");
            const int rc_d = cmd_du(sd);
            check("policy/cli-du-conflict-exit2", rc_d == 2, std::to_string(rc_d));
            Args stp;
            stp.command = L"top";
            stp.path = target;
            stp.opt["threads"].push_back("8");
            const int rc_t = cmd_top(stp);
            check("policy/cli-top-conflict-exit2", rc_t == 2, std::to_string(rc_t));

            env_set(L"VOLUNDEX_POLICY_FILE", save_file);
            env_set(L"VOLUNDEX_POLICY_REGISTRY", save_reg);
            env_set(L"LOCALAPPDATA", save_local);
            policy_test_hooks_armed = saved_armed;
            DeleteFileW(utf8_to_wide(user_s).c_str());
            DeleteFileW(pol_w.c_str());
            DeleteFileW(store_w.c_str());
            DeleteFileW((target + L"\\file.txt").c_str());
            DeleteFileW((base + L"\\Volundex\\history.tsv").c_str());
            RemoveDirectoryW(target.c_str());
            RemoveDirectoryW(data_dir.c_str());
            RemoveDirectoryW(base.c_str());
        }
    }
    // ---- chart export: the real command against a snapshot of a
    // small fixture tree, BMP and PNG written and their headers read back.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = tn ? std::wstring(tmp) + L"volundex-chart-selftest-" +
                                           std::to_wstring(GetCurrentProcessId())
                                     : std::wstring();
        auto slurp = [](const std::string& p) {
            std::string b;
            if (FILE* fh = fopen(p.c_str(), "rb")) {
                char buf[8192];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, fh)) > 0) b.append(buf, got);
                fclose(fh);
            }
            return b;
        };
        if (base.empty()) {
            check("chart/cli", false, "no temp directory");
        } else {
            CreateDirectoryW(base.c_str(), nullptr);
            Tree ft;
            ft.nodes[ft.root].flags = NF_DIR;
            const uint32_t d1 = ft.add_node(ft.root, L"big", 3, NF_DIR);
            const uint32_t f1 = ft.add_node(d1, L"data.bin", 8, NF_NONE);
            ft.nodes[f1].size = 10000;
            ft.nodes[f1].alloc = 10000;
            const uint32_t f2 = ft.add_node(ft.root, L"small.txt", 9, NF_NONE);
            ft.nodes[f2].size = 10;
            ft.nodes[f2].alloc = 10;
            ft.aggregate();
            const std::string sb = wide_to_utf8(base);
            const std::string snap = sb + "\\chart.volundex";
            const std::string bmpf = sb + "\\chart.bmp";
            const std::string pngf = sb + "\\chart.png";
            const std::string jpgf = sb + "\\chart.jpg";
            std::string serr;
            if (!snapshot_save(ft, snap, serr)) {
                check("chart/cli", false, serr);
            } else {
                Args ca;
                ca.command = L"chart";
                ca.path = utf8_to_wide(snap);
                ca.opt["out"].push_back(bmpf);
                ca.opt["size"].push_back("160x120");
                Args cp = ca;
                cp.opt["out"][0] = pngf;
                Args cj = ca;
                cj.opt["out"][0] = jpgf;
                const int rc_b = cmd_chart(ca);
                const int rc_p = cmd_chart(cp);
                const int rc_j = cmd_chart(cj);
                const std::string bmp = slurp(bmpf);
                const std::string png = slurp(pngf);
                auto le32 = [](const std::string& s, size_t o) {
                    return (uint32_t)(unsigned char)s[o] |
                           ((uint32_t)(unsigned char)s[o + 1] << 8) |
                           ((uint32_t)(unsigned char)s[o + 2] << 16) |
                           ((uint32_t)(unsigned char)s[o + 3] << 24);
                };
                auto be32 = [](const std::string& s, size_t o) {
                    return ((uint32_t)(unsigned char)s[o] << 24) |
                           ((uint32_t)(unsigned char)s[o + 1] << 16) |
                           ((uint32_t)(unsigned char)s[o + 2] << 8) |
                           (uint32_t)(unsigned char)s[o + 3];
                };
                const uint32_t row = (160u * 3u + 3u) & ~3u;
                check("chart/cli",
                      rc_b == 0 && rc_p == 0 && rc_j == 2 &&
                          bmp.size() == 54 + (size_t)row * 120 &&
                          le32(bmp, 18) == 160 && le32(bmp, 22) == 120 &&
                          png.size() > 57 && (unsigned char)png[0] == 0x89 &&
                          be32(png, 16) == 160 && be32(png, 20) == 120,
                      "bmp rc=" + std::to_string(rc_b) + " png rc=" +
                          std::to_string(rc_p) + " jpg rc=" + std::to_string(rc_j));
                DeleteFileW(utf8_to_wide(snap).c_str());
                DeleteFileW(utf8_to_wide(bmpf).c_str());
                DeleteFileW(utf8_to_wide(pngf).c_str());
                DeleteFileW(utf8_to_wide(jpgf).c_str());
            }
            RemoveDirectoryW(base.c_str());
        }
    }

    // The exe must carry the version the rest of the program prints. This is
    // the check that would have caught B4 (no VERSIONINFO at all).
    {
        std::string detail;
        check("version/resource", version_resource_matches(detail), detail);
    }

    {
        BenchSeries series;
        series.add({1, 2.0, 1000, 5, 4194304, 0, 0});
        series.add({2, 1.0, 100, 5, 1048576, 0, 0});
        check("bench/one-observation", series.best.index == 2 && series.best.seconds == 1.0 &&
              series.best.files_per_second() == 100 && series.best.mib_per_second() == 1.0);
        series.add({3, 1.0, 1000, 5, 4194304, 1, 0});
        check("bench/tie-keeps-first", series.best.index == 2);
        check("bench/transient-change", series.counts_changed && series.partial);
        BenchSeries resized;
        resized.add({1, 1, 3, 1, 123, 0, 0});
        resized.add({2, 1, 3, 1, 124, 0, 0});
        resized.add({3, 1, 3, 1, 123, 0, 0});
        check("bench/bytes-only-change", resized.counts_changed && !resized.partial);
        BenchSeries stable;
        stable.add({1, 1, 3, 1, 0, 0, 0});
        stable.add({2, 2, 3, 1, 0, 0, 0});
        check("bench/stable", !stable.counts_changed && !stable.partial);
        stable.add({3, 2, 3, 2, 0, 0, 1});
        check("bench/folder-change-and-depth-stop", stable.counts_changed && stable.partial);
    }
    {
        wchar_t tmp[MAX_PATH + 1] = {};
        const DWORD length = GetTempPathW(MAX_PATH, tmp);
        const std::wstring dir = std::wstring(tmp) + L"volundex-root-check-" +
                                 std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        const bool made = length && length < MAX_PATH && CreateDirectoryW(dir.c_str(), nullptr);
        ScanOptions opt;
        opt.engine = "walk";
        opt.threads = 4;
        opt.path = dir;
        Tree tree;
        ScanStats stats;
        std::string err;
        check("walk/empty-root", made && scan_walk(opt, tree, stats, err) && !stats.errors && !stats.files);
        stats.reset();
        tree.clear();
        opt.path += L"\\absent";
        const bool refused = made && !scan_walk(opt, tree, stats, err);
        check("walk/unreadable-root-fails", refused && stats.errors == 1 && tree.nodes[0].errors == 1 &&
              err.find("cannot read scan root") != std::string::npos);
        check("walk/open-captures-win32", refused && err.find("Windows error 2)") != std::string::npos, err);
        // Both list formats of Windows, read into the same tree. Folders in
        // folders, a second name for a file, and names of every length.
        {
            const std::wstring top = dir + L"\\formats";
            std::vector<std::wstring> files, dirs = {top};
            bool ready = made && CreateDirectoryW(top.c_str(), nullptr) != 0;
            for (int d = 0; d < 6; ++d) {
                dirs.push_back(dirs.back() + L"\\" + (d % 2 ? L"next" : L"a folder with a longer name"));
                ready = ready && CreateDirectoryW(dirs.back().c_str(), nullptr);
                for (int f = 0; f < 9; ++f) {
                    files.push_back(dirs.back() + L"\\" + std::wstring((size_t)1 + f * 7, (wchar_t)(L'a' + f)) + L".bin");
                    HANDLE h = CreateFileW(files.back().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
                    const std::string some((size_t)100 * (f + 1) + d, 'x');
                    DWORD n = 0;
                    ready = ready && h != INVALID_HANDLE_VALUE && WriteFile(h, some.data(), (DWORD)some.size(), &n, nullptr);
                    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                }
            }
            files.push_back(top + L"\\second name.bin");
            ready = ready && CreateHardLinkW(files.back().c_str(), files[4].c_str(), nullptr);
            const auto read = [&](bool with_83, ScanStats& st, bool& ok) {
                Tree t;
                ScanOptions o;
                o.engine = "walk";
                o.threads = 3;
                o.path = top;
                std::string e;
                g_walk_test_83_only = with_83;
                ok = scan_walk(o, t, st, e);
                g_walk_test_83_only = false;
                std::vector<std::string> rows;
                for (uint32_t i = 1; i < t.nodes.size(); ++i)
                    rows.push_back(t.path_of(i) + "|" + std::to_string(t.nodes[i].size) + "|" + std::to_string(t.nodes[i].alloc) +
                                   "|" + std::to_string(t.nodes[i].flags) + "|" + std::to_string(t.nodes[i].ctime));
                std::sort(rows.begin(), rows.end());
                return rows;
            };
            ScanStats s1, s2;
            bool ok1 = false, ok2 = false;
            const std::vector<std::string> plain = read(false, s1, ok1), with_83 = read(true, s2, ok2);
            check("walk/list-format-counts", ready && ok1 && s1.files == 54 && s1.links == 1 && s1.dirs == 6 && !s1.errors,
                  "files=" + std::to_string(s1.files) + " links=" + std::to_string(s1.links) + " dirs=" + std::to_string(s1.dirs) +
                      " errors=" + std::to_string(s1.errors));
            check("walk/list-format-with-83-names", ready && ok2 && plain.size() == 61 && plain == with_83 && s1.bytes == s2.bytes && !s2.errors,
                  std::to_string(plain.size()) + " and " + std::to_string(with_83.size()) + " rows");
            for (const std::wstring& f : files) DeleteFileW(f.c_str());
            for (size_t i = dirs.size(); i-- > 0;) RemoveDirectoryW(dirs[i].c_str());
        }
        if (made) RemoveDirectoryW(dir.c_str());
    }

    // ---- a hard-linked file that grew under its other name: the folder seen first
    // still lists the old size, and the scan must not depend on that.
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring base = std::wstring(tmp) + L"volundex-stale-selftest-" + std::to_wstring(GetCurrentProcessId());
        for (const wchar_t* d : {L"", L"\\a", L"\\b"}) CreateDirectoryW((base + d).c_str(), nullptr);
        auto grow = [](const std::wstring& p, DWORD n) {
            const HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            const std::string data(n, 'x');
            DWORD done = 0;
            WriteFile(h, data.data(), n, &done, nullptr);
            CloseHandle(h);
        };
        const std::wstring a = base + L"\\a\\n.bin", b = base + L"\\b\\n.bin";
        grow(a, 100);
        const bool linked = CreateHardLinkW(b.c_str(), a.c_str(), nullptr) != 0;
        grow(b, 199900);
        ScanOptions o;
        o.path = base;
        o.engine = "walk";
        o.threads = 1;             // a before b
        Tree t;
        ScanStats st;
        ScanResult res;
        const bool done = scan_dispatch(o, t, st, res, nullptr);
        const Node& r = t.nodes[t.root];
        check("walk/hardlink-stale-size",
              !linked || (done && r.files == 1 && r.size == 200000 && r.alloc >= 200000 && st.bytes.load() == 200000),
              linked ? "size=" + std::to_string(r.size) + " on disk=" + std::to_string(r.alloc) : "no hard links here");
        DeleteFileW(b.c_str());
        DeleteFileW(a.c_str());
        for (const wchar_t* d : {L"\\a", L"\\b", L""}) RemoveDirectoryW((base + d).c_str());
    }

    // Deny only directory enumeration. The caller retains permission to
    // inspect attributes and remove the folder via OWNER RIGHTS (OW).
    // Do not assume the temporary directory grants inheritable permissions.
    {
        wchar_t tmp[MAX_PATH + 1]{}, name[MAX_PATH + 1]{};
        const DWORD n = GetTempPathW(MAX_PATH, tmp);
        const bool reserved = n && n < MAX_PATH && GetTempFileNameW(tmp, L"vdx", 0, name);
        const std::wstring base = std::wstring(name) + L"-deny";
        const std::wstring child = base + L"\\blocked";
        const bool made = reserved && CreateDirectoryW(base.c_str(), nullptr);
        if (reserved) DeleteFileW(name);
        PSECURITY_DESCRIPTOR sd = nullptr;
        bool blocked = false;
        if (made && ConvertStringSecurityDescriptorToSecurityDescriptorW(
                        L"D:P(D;;0x1;;;WD)(A;;FA;;;OW)", SDDL_REVISION_1, &sd, nullptr)) {
            SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
            blocked = CreateDirectoryW(child.c_str(), &sa) != FALSE;
            LocalFree(sd);
        }
        ScanOptions o;
        o.engine = "walk";
        o.path = child;
        ScanStats rs;
        ScanResult rr;
        Tree rt;
        const bool refused = blocked && !scan_dispatch(o, rt, rs, rr, nullptr);
        check("walk/denied-root", refused && rr.denied_opens == 1 && rr.errors == 1 &&
              rr.error.find("cannot read scan root: access denied (Windows error 5)") != std::string::npos,
              rr.error);
        o.path = base;
        ScanStats cs;
        ScanResult cr;
        Tree ct;
        const bool partial = blocked && scan_dispatch(o, ct, cs, cr, nullptr);
        const bool clean = blocked && RemoveDirectoryW(child.c_str());
        const bool removed = made && RemoveDirectoryW(base.c_str());
        check("walk/denied-child", partial && cr.errors == 1 && cr.denied_opens == 1 &&
              ct.nodes.size() == 2 && ct.nodes[1].errors == 1 && clean && removed,
              "errors=" + std::to_string(cr.errors) + " denied=" + std::to_string(cr.denied_opens) +
              " cleanup=" + (clean && removed ? "ok" : "failed"));
    }

    // ---- depth-cap loudness: a chain deeper than the walker's
    // hard cap stops AT the cap, counts every refused dir, leaves a "depth
    // cap" note and flags the result - it must never silently under-report
    // (the old behaviour: 1024 dirs / 0 files, exit 0, nothing printed).
    {
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        if (!tn) {
            check("walk/depth-cap-counted", false, "no temp directory");
        } else {
            const std::wstring base = std::wstring(tmp) + L"volundex-depth-selftest-" +
                                      std::to_wstring(GetCurrentProcessId());
            std::wstring cur = L"\\\\?\\" + base;   // \\?\ so NTFS accepts the deep path
            // Never reuse a directory left by another process or failed run.
            const bool owned = CreateDirectoryW(cur.c_str(), nullptr) != FALSE;
            // Built and taken down in parts of 64 levels that are moved into each
            // other: with 4,196 levels, one full path per folder takes minutes.
            const std::wstring top = cur;
            constexpr uint32_t kPart = 64, kLevels = kWalkMaxDepth + 100;
            std::wstring part;
            for (uint32_t i = 0; i < kPart; ++i) part += L"\\d";
            auto move = [](const std::wstring& from, const std::wstring& to) {
                for (int i = 0; i < 100; ++i) {   // a virus scanner can hold a new folder for a moment
                    if (MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
                    Sleep(20);
                }
                return false;
            };
            bool made = owned;
            uint32_t levels = 0;
            while (made && levels < kLevels) {
                // `down` first, so that the part built last ends up on top.
                if (levels) made = move(top + L"\\d", top + L"\\down");
                std::wstring at = top;
                for (uint32_t i = 0; i < kPart && made; ++i) {
                    at += L"\\d";
                    made = CreateDirectoryW(at.c_str(), nullptr) != FALSE;
                }
                if (levels && made) made = move(top + L"\\down", at + L"\\d");
                if (made) levels += kPart;
            }
            for (uint32_t i = 0; i < levels; ++i) cur += L"\\d";
            // leaf.txt at the very bottom: past the cap, so never visited
            const HANDLE fh = made ? CreateFileW((cur + L"\\leaf.txt").c_str(), GENERIC_WRITE,
                                     0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)
                                   : INVALID_HANDLE_VALUE;
            if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);

            ScanOptions o;
            o.path = base;
            o.engine = "walk";
            Tree t;
            ScanStats st;
            ScanResult res;
            std::string werr;
            const bool ok = fh != INVALID_HANDLE_VALUE && scan_dispatch(o, t, st, res, nullptr);
            check("walk/depth-cap-counted",
                  ok && t.nodes[t.root].dirs >= kWalkMaxDepth &&
                      t.nodes[t.root].files == 0 && st.depth_stops.load() >= 1,
                  "dirs=" + std::to_string(t.nodes[t.root].dirs) +
                      " stops=" + std::to_string(st.depth_stops.load()) + " " + werr);
            std::string note;
            {
                std::lock_guard<std::mutex> g(st.err_mu);
                note = st.depth_note;
            }
            check("walk/depth-cap-warned",
                  note.find("depth cap") != std::string::npos &&
                      note.find(std::to_string(kWalkMaxDepth)) != std::string::npos,
                  note);
            check("walk/depth-cap-flagged", ok && res.depth_capped);

            // cleanup: the leaf, then part after part from the top
            if (fh != INVALID_HANDLE_VALUE) DeleteFileW((cur + L"\\leaf.txt").c_str());
            for (bool more = owned; more;) {
                more = GetFileAttributesW((top + part + L"\\d").c_str()) != INVALID_FILE_ATTRIBUTES &&
                       move(top + part + L"\\d", top + L"\\rest");
                for (std::wstring at = top + part; at.size() > top.size(); at.resize(at.size() - 2))
                    RemoveDirectoryW(at.c_str());
                if (more) more = move(top + L"\\rest", top + L"\\d");
            }
            check("walk/depth-cap-cleanup", owned && RemoveDirectoryW(base.c_str()));
        }
    }
    return ok;
}

// The five languages of the embedded page: every string is there in each, every
// name the page asks for exists, and no message is typed in English. What the
// page looks like and how it behaves is measured in a browser by
// tools/check_ui.py, which is part of a release run.
bool web_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    const assets::Entry* html = assets::find("/index.html");
    const assets::Entry* css = assets::find("/styles.css");
    const assets::Entry* js = assets::find("/app.js");
    auto has = [](const assets::Entry* e, const char* needle) {
        if (!e || !e->data || !needle) return false;
        return std::string(e->data, e->size).find(needle) != std::string::npos;
    };
    check("web/i18n-selector", has(html, "lang-select") && has(html, "Nederlands") &&
          has(js, "applyI18n") && has(js, "setLocale") && has(js, "navigator.languages"));
    const std::string jss = (js && js->data) ? std::string(js->data, js->size) : std::string();
    const std::string htmls = (html && html->data) ? std::string(html->data, html->size) : std::string();
    const std::string csss = (css && css->data) ? std::string(css->data, css->size) : std::string();
    std::map<std::string, int> keySeen;
    int i18nRows = 0, i18nBad = 0;
    const size_t t0 = jss.find("/* i18n-table:start */");
    const size_t t1 = jss.find("/* i18n-table:end */");
    if (t0 != std::string::npos && t1 != std::string::npos && t1 > t0) {
        const std::string block = jss.substr(t0, t1 - t0);
        size_t pos = 0;
        while (pos < block.size()) {
            size_t nl = block.find('\n', pos);
            if (nl == std::string::npos) nl = block.size();
            std::string line = block.substr(pos, nl - pos);
            pos = nl + 1;
            const size_t first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos) continue;
            line = line.substr(first);
            if (line.empty() || line[0] != '\'') continue;
            const size_t q = line.find('\'', 1);
            if (q == std::string::npos) { i18nBad++; continue; }
            const std::string key = line.substr(1, q - 1);
            keySeen[key]++;
            const size_t b0 = line.find('{'), b1 = line.rfind('}');
            if (b0 == std::string::npos || b1 == std::string::npos || b1 <= b0) { i18nBad++; continue; }
            const std::string body = line.substr(b0 + 1, b1 - b0 - 1);
            const char* codes[5] = {"en", "nl", "de", "fr", "es"};
            int locs = 0;
            for (int li = 0; li < 5; li++) {
                const std::string needle = std::string(codes[li]) + ": '";
                const size_t p = body.find(needle);
                if (p == std::string::npos) continue;
                if (p > 0 && body[p - 1] != ' ' && body[p - 1] != '{') continue;
                const size_t vs = p + needle.size();
                const size_t ve = body.find('\'', vs);
                if (ve == std::string::npos || ve == vs) continue;
                locs++;
            }
            if (locs == 5) i18nRows++; else i18nBad++;
        }
    }
    int i18nDup = 0;
    for (const auto& kv : keySeen) if (kv.second != 1) i18nDup++;
    check("web/i18n-table",
          i18nRows >= 350 && i18nBad == 0 && i18nDup == 0 && keySeen.size() == (size_t)i18nRows,
          std::to_string(i18nRows) + " keys x 5 locales (en,nl,de,fr,es)");
    check("web/no-inline-code", htmls.find("<script>") == std::string::npos &&
          htmls.find("<style") == std::string::npos && htmls.find(" style=") == std::string::npos &&
          htmls.find(" onclick=") == std::string::npos);
    check("web/help-text-locales", keySeen.count("token-note") && keySeen.count("size-input-title"));
    check("web/validation-locales", keySeen.count("err-missing-target") &&
          keySeen.count("toast-enter-path") && keySeen.count("scan-start-failed"));
    check("web/diff-locales", keySeen.count("diff-replaced") && keySeen.count("diff-gone") &&
          keySeen.count("diff-new") && keySeen.count("diff-grew") && keySeen.count("diff-shrank"));
    int htmlRefs = 0, htmlMissing = 0;
    const char* i18nAttrs[4] = {"data-i18n=\"", "data-i18n-aria=\"", "data-i18n-title=\"", "data-i18n-ph=\""};
    for (int ai = 0; ai < 4; ai++) {
        const std::string needle = i18nAttrs[ai];
        size_t p = 0;
        while ((p = htmls.find(needle, p)) != std::string::npos) {
            p += needle.size();
            const size_t e = htmls.find('"', p);
            if (e == std::string::npos) break;
            const std::string key = htmls.substr(p, e - p);
            htmlRefs++;
            if (!keySeen.count(key)) htmlMissing++;
        }
    }
    int jsRefs = 0, jsMissing = 0;
    const char* i18nCalls[2] = {"xlate('", "xlatef('"};
    for (int ci = 0; ci < 2; ci++) {
        const std::string needle = i18nCalls[ci];
        size_t p = 0;
        while ((p = jss.find(needle, p)) != std::string::npos) {
            p += needle.size();
            const size_t e = jss.find('\'', p);
            if (e == std::string::npos) break;
            const std::string key = jss.substr(p, e - p);
            jsRefs++;
            if (!keySeen.count(key)) jsMissing++;
        }
    }
    // String ids held in lookup maps rather than written as xlate('...') calls.
    const char* i18nMapIds[] = {
        "th-name", "th-size", "col-pct", "insp-alloc", "col-cost", "k-files", "pane-folders",
        "insp-modified", "own-th-owner", "col-attrs", "col-flags", "tm-blocks-title", "tm-iso-title",
        "tm-cushion-title", "tm-pie-title", "tm-note-flat", "tm-note-iso", "tm-note-cushion",
        "tm-note-pie", "tm-note-rings", "tm-rings-title", "cplx-note-simple", "cplx-note-normal", "cplx-note-expert", "conn-connected",
        "conn-offline", "conn-connecting", "conn-loading", "conn-error", "conn-gone"
    };
    int mapMissing = 0;
    for (const char* id : i18nMapIds) if (!keySeen.count(id)) mapMissing++;
    check("web/i18n-bindings",
          htmlRefs >= 200 && htmlMissing == 0 && jsRefs >= 80 && jsMissing == 0 && mapMissing == 0 &&
              has(js, "function detectLocale") && has(html, "data-i18n=\"pane-folders\""),
          std::to_string(htmlRefs) + " markup refs, " + std::to_string(jsRefs) + " script refs, missing " +
              std::to_string(htmlMissing + jsMissing + mapMissing));
    // ---- 2026-12-17 UX hardening: lock the accessibility/contrast/short-window fixes ----
    auto count_of = [](const std::string& hay, const char* needle) {
        int n = 0;
        const size_t len = std::string(needle ? needle : "").size();
        if (!len) return n;
        size_t p = 0;
        while ((p = hay.find(needle, p)) != std::string::npos) {
            ++n;
            p += len;
        }
        return n;
    };
    auto toast_raw_literals = [&]() {
        int raw = 0;
        size_t p = 0;
        while ((p = jss.find("toast(", p)) != std::string::npos) {
            size_t q = p + 6;
            while (q < jss.size() && (jss[q] == ' ' || jss[q] == '\t')) ++q;
            if (q < jss.size() && (jss[q] == '\'' || jss[q] == '"')) ++raw;
            p += 6;
        }
        return raw;
    };
    const int rawToasts = toast_raw_literals();
    const int translatedToasts = count_of(jss, "toast(xlate");
    check("web/ux-toast-i18n",
          has(js, "function toast(msg, kind)") && rawToasts == 0 && translatedToasts >= 20,
          std::to_string(translatedToasts) + " translated toast calls, " +
              std::to_string(rawToasts) + " raw literals");

    // ---- Admin mode and delete: the texts, the dialog and the reasons.
    auto part = [](const std::string& s, const std::string& from, const std::string& to) {
        const size_t a = s.find(from), b = a == std::string::npos ? a : s.find(to, a);
        return b == std::string::npos ? std::string() : s.substr(a, b - a);
    };
    auto missing = [&](std::initializer_list<const char*> keys) {
        std::string gone;
        for (const char* k : keys)
            if (!keySeen.count(k)) gone += std::string(gone.empty() ? "" : " ") + k;
        return gone;
    };
    int delTexts = 0;
    for (const auto& kv : keySeen)
        delTexts += kv.first.rfind("admin-", 0) == 0 || kv.first.rfind("del-", 0) == 0;
    std::string gone = missing({"scan-stale-bar", "scan-stale-tab", "scan-stale-rescan", "toast-deleted-recycle",
                                "toast-deleted-perm", "help-h-delete", "help-delete-1", "help-delete-2"});
    check("web/delete-i18n-keys", delTexts >= 145 && gone.empty(), std::to_string(delTexts) + " texts " + gone);

    const std::string box = part(htmls, "<dialog class=\"del-dialog\"", "</dialog>");
    check("web/delete-markup-no-inline", !box.empty() && box.find("<script") == std::string::npos &&
          box.find("<style") == std::string::npos && box.find("style=") == std::string::npos &&
          box.find("onclick=") == std::string::npos && box.find("<form") == std::string::npos);

    std::string lost;
    for (const char* id : {"admin-btn", "admin-chip", "admin-count", "admin-count-text", "admin-off", "admin-live", "insp-delete",
                           "del-dialog", "del-title", "del-close", "del-body", "del-live", "del-foot", "stale-bar", "stale-msg",
                           "stale-rescan", "stale-dismiss"})
        if (htmls.find(std::string("id=\"") + id + "\"") == std::string::npos ||
            jss.find(std::string("$('") + id + "')") == std::string::npos)
            lost += std::string(" ") + id;
    check("web/delete-admin-control-refs", lost.empty(), lost);

    // Cancel is the first thing with the focus, and nothing listens for Enter.
    const std::string dels = part(jss, "// Volundex page - Admin mode and delete", "\n// Volundex page - ");
    check("web/delete-dialog-aria", box.find("role=\"alertdialog\"") != std::string::npos &&
          box.find("aria-modal=\"true\"") != std::string::npos && box.find("aria-labelledby=\"del-title\"") != std::string::npos &&
          box.find("aria-describedby=\"del-sum\"") != std::string::npos && box.find("aria-live=\"polite\"") != std::string::npos &&
          dels.find("label.htmlFor = f.id") != std::string::npos && dels.find("$('del-no').focus()") != std::string::npos &&
          dels.find("'Enter'") == std::string::npos);

    const std::string help = part(htmls, "id=\"help-modal\"", "id=\"del-dialog\"");
    check("web/delete-help-keyboard-refs", help.find("help-h-delete") != std::string::npos &&
          help.find("started as administrator") != std::string::npos && help.find("Recycle Bin is the default") != std::string::npos &&
          help.find("type DELETE") != std::string::npos && help.find("not a security boundary") != std::string::npos);

    // The page knows a text for every "no" of the server, and invents none.
    const std::string map = part(jss, "var DEL_TEXT = {", "};");
    std::string bad;
    size_t rows = 0;
    const std::vector<std::string> codes = del::all_codes();
    for (const std::string& c : codes) {
        const std::string row = part(map, "'" + c + "': '", "\n");
        const size_t a = row.rfind(": '"), b = row.rfind('\'');
        if (row.empty() || b < a + 3 || !keySeen.count(row.substr(a + 3, b - a - 3))) bad += " " + c;
        else ++rows;
    }
    check("web/delete-error-copy-keys", bad.empty() && rows == codes.size() &&
          count_of(map, "': '") == (int)rows, std::to_string(rows) + " codes" + bad);

    gone = missing({"del-done-title-recycle", "del-done-title-perm", "del-done-summary-recycle", "del-done-summary-perm",
                    "del-done-restore", "del-done-freed", "del-partial-title", "del-partial-none", "del-partial-summary-recycle",
                    "del-partial-summary-perm", "del-partial-summary-none", "del-partial-stopped", "del-scan-lost", "del-result-copy"});
    check("web/delete-result-keys", gone.empty(), gone);

    const std::string narrow = part(csss, "@media (max-width: 420px) {\n  .admin-chip", "\n}");
    check("web/delete-320px-safe", narrow.find(".del-foot { flex-direction: column; }") != std::string::npos &&
          narrow.find(".admin-off") != std::string::npos && csss.find("width: min(560px, calc(100vw - 24px))") != std::string::npos);
    return ok;
}

// Static asset delivery + API cache separation: a live
// server on a scratch port checks that embedded assets advertise a strong ETag
// and revalidate with 304, that Accept-Encoding: gzip negotiates a cached gzip
// representation (Content-Encoding, Vary, per-representation ETag, exact
// roundtrip through the repo's own inflate), that API JSON keeps
// Cache-Control: no-store, that HTTP/1.1 keep-alive serves multiple requests
// per socket, and that the auth gate still answers 401.
bool http_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    WSADATA wsa;
    const bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    check("http/winsock", wsa_ok);
    if (!wsa_ok) return false;

    // ---- RFC 1952 header/trailer and roundtrip through
    // the repo's own inflate for every embedded text asset.
    {
        auto le32 = [](const std::string& s, size_t at) -> uint32_t {
            return (uint32_t)(uint8_t)s[at] | ((uint32_t)(uint8_t)s[at + 1] << 8) |
                   ((uint32_t)(uint8_t)s[at + 2] << 16) | ((uint32_t)(uint8_t)s[at + 3] << 24);
        };
        auto crc32_ref = [](const std::string& s) {
            uint32_t c = 0xFFFFFFFFu;
            for (unsigned char b : s) {
                c ^= b;
                for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            return c ^ 0xFFFFFFFFu;
        };
        static const unsigned char kHead[10] = {0x1f, 0x8b, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff};
        const char* names[] = {"/index.html", "/app.js", "/styles.css"};
        bool header_ok = true, roundtrip_ok = true, smaller_ok = true;
        for (const char* name : names) {
            const assets::Entry* e = assets::find(name);
            if (!e || !e->data) { header_ok = roundtrip_ok = smaller_ok = false; continue; }
            const std::string raw(e->data, e->size);
            const std::string gz = gzip_encode(raw);
            if (gz.size() < 18 || memcmp(gz.data(), kHead, sizeof kHead) != 0 ||
                le32(gz, gz.size() - 8) != crc32_ref(raw) ||
                le32(gz, gz.size() - 4) != (uint32_t)(raw.size() & 0xFFFFFFFFu))
                header_ok = false;
            std::string inflated, ierr;
            const bool dec = gz.size() >= 18 &&
                             zip_inflate_raw((const uint8_t*)gz.data() + 10, gz.size() - 18,
                                             inflated, (uint64_t)e->size + 64, ierr);
            if (!dec || inflated != raw) roundtrip_ok = false;
            if (gz.size() >= raw.size()) smaller_ok = false;
        }
        check("http/gzip-header-trailer", header_ok,
              "1f 8b 08 00 00 00 00 00 00 ff + CRC-32 + ISIZE for 3 assets");
        check("http/gzip-roundtrip", roundtrip_ok,
              "zip_inflate_raw(gzip(asset)) == asset for 3 assets");
        check("http/gzip-smaller", smaller_ok, "gzip output smaller than raw for 3 assets");
    }

    auto roundtrip = [](int port, const std::string& req) -> std::string {
        std::string out;
        SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return out;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons((u_short)port);
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::connect(s, (sockaddr*)&a, sizeof a) == 0) {
            const DWORD t = 5000;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof t);
            setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof t);
            size_t sent = 0;
            while (sent < req.size()) {
                const int w = ::send(s, req.data() + sent, (int)(req.size() - sent), 0);
                if (w <= 0) break;
                sent += (size_t)w;
            }
            char buf[8192];
            for (;;) {
                const int n = ::recv(s, buf, sizeof buf, 0);
                if (n <= 0) break;
                out.append(buf, (size_t)n);
                if (out.size() > (1u << 22)) break;
            }
        }
        closesocket(s);
        return out;
    };
    auto lower_str = [](std::string s) {
        for (auto& c : s) c = (char)tolower((unsigned char)c);
        return s;
    };
    auto header_of = [&](const std::string& resp, const char* name) -> std::string {
        const size_t end = resp.find("\r\n\r\n");
        if (end == std::string::npos) return {};
        const std::string hdr = lower_str(resp.substr(0, end));
        const std::string needle = std::string("\r\n") + lower_str(name) + ": ";
        const size_t p = hdr.find(needle);
        if (p == std::string::npos) return {};
        const size_t b = p + needle.size();
        const size_t e = hdr.find("\r\n", b);
        return hdr.substr(b, e == std::string::npos ? std::string::npos : e - b);
    };
    auto body_of = [](const std::string& resp) -> std::string {
        const size_t p = resp.find("\r\n\r\n");
        return p == std::string::npos ? std::string() : resp.substr(p + 4);
    };

    wchar_t tmp[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmp);
    const std::string data_dir =
        wide_to_utf8(tmp) + "volundex-selftest-http-" + std::to_string(GetCurrentProcessId());
    HttpServer srv;
    register_api(srv, "selftest-token", data_dir);
    bool started = false;
    std::string serr;
    for (int port = 8950; port <= 8999 && !started; ++port) {
        serr.clear();
        started = srv.start("127.0.0.1", port, serr);
    }
    check("http/started", started, serr);
    if (started) {
        const int port = srv.port();
        const std::string host = "Host: 127.0.0.1:" + std::to_string(port) + "\r\n";
        const std::string closeh = "Connection: close\r\n\r\n";
        const std::string cc_want = "private, max-age=0, must-revalidate";

        // 1. GET / advertises a strong SHA-256 ETag + private revalidation
        //    policy, keeps the CSP, and never carries no-store.
        const std::string root = roundtrip(port, "GET / HTTP/1.1\r\n" + host + closeh);
        const std::string root_etag = header_of(root, "ETag");
        check("http/csp-same-origin", root.find("script-src 'self'; style-src 'self';") != std::string::npos &&
              root.find("unsafe-inline") == std::string::npos && root.find("font-src 'none'") != std::string::npos);
        const assets::Entry* idx = assets::find("/index.html");
        const bool etag_shape =
            root_etag.size() == 25 && root_etag.rfind("\"sha256-", 0) == 0 && root_etag.back() == '"';
        check("http/static-etag",
              root.find("HTTP/1.1 200") == 0 &&
                  header_of(root, "Cache-Control") == cc_want &&
                  etag_shape && header_of(root, "Content-Encoding").empty() &&
                  header_of(root, "Content-Security-Policy").find("default-src 'none'") != std::string::npos &&
                  idx && body_of(root).size() == idx->size,
              "etag=" + root_etag);

        // 2. If-None-Match returns 304 with an empty body and no Content-Length;
        //    weak tags match too and a stale tag still gets the full 200.
        const std::string not_mod = roundtrip(
            port, "GET / HTTP/1.1\r\n" + host + "If-None-Match: " + root_etag + "\r\n" + closeh);
        const std::string not_mod_weak = roundtrip(
            port, "GET / HTTP/1.1\r\n" + host + "If-None-Match: W/" + root_etag + "\r\n" + closeh);
        const std::string stale = roundtrip(
            port, "GET / HTTP/1.1\r\n" + host + "If-None-Match: \"sha256-0000000000000000\"\r\n" + closeh);
        const size_t nm_end = not_mod.find("\r\n\r\n");
        check("http/static-304",
              not_mod.find("HTTP/1.1 304") == 0 && nm_end != std::string::npos &&
                  nm_end + 4 == not_mod.size() &&
                  header_of(not_mod, "Content-Length").empty() &&
                  header_of(not_mod, "ETag") == root_etag &&
                  header_of(not_mod, "Cache-Control") == cc_want &&
                  header_of(not_mod, "Content-Security-Policy").find("default-src 'none'") != std::string::npos &&
                  not_mod_weak.find("HTTP/1.1 304") == 0 &&
                  stale.find("HTTP/1.1 200") == 0 && !body_of(stale).empty(),
              "304 body bytes=" + std::to_string(not_mod.size() > (nm_end + 4) ? not_mod.size() - (nm_end + 4) : 0));

        // 3. Every embedded text asset gets its own ETag; HEAD keeps the ETag
        //    and Content-Length but sends no body.
        const std::string js = roundtrip(port, "GET /app.js HTTP/1.1\r\n" + host + closeh);
        const std::string css = roundtrip(port, "GET /styles.css HTTP/1.1\r\n" + host + closeh);
        const std::string js_head = roundtrip(port, "HEAD /app.js HTTP/1.1\r\n" + host + closeh);
        const std::string js_etag = header_of(js, "ETag");
        const std::string css_etag = header_of(css, "ETag");
        const assets::Entry* js_e = assets::find("/app.js");
        check("http/static-assets",
              js.find("HTTP/1.1 200") == 0 && css.find("HTTP/1.1 200") == 0 &&
                  header_of(js, "Cache-Control") == cc_want &&
                  header_of(css, "Cache-Control") == cc_want &&
                  !js_etag.empty() && !css_etag.empty() &&
                  js_etag != root_etag && css_etag != root_etag && js_etag != css_etag &&
                  js_head.find("HTTP/1.1 200") == 0 &&
                  js_head.find("\r\n\r\n") + 4 == js_head.size() &&
                  header_of(js_head, "ETag") == js_etag &&
                  js_e && header_of(js_head, "Content-Length") == std::to_string(js_e->size),
              "js=" + js_etag + " css=" + css_etag);

        // 4. API JSON stays no-store and auth-gated; /healthz stays no-store.
        const std::string unauth = roundtrip(port, "GET /api/v1/meta HTTP/1.1\r\n" + host + closeh);
        const std::string meta =
            roundtrip(port, "GET /api/v1/meta HTTP/1.1\r\n" + host +
                               "Authorization: Bearer selftest-token\r\n" + closeh);
        const std::string hz = roundtrip(port, "GET /healthz HTTP/1.1\r\n" + host + closeh);
        check("http/api-no-store",
              unauth.find("HTTP/1.1 401") == 0 &&
                  header_of(unauth, "Cache-Control") == "no-store" &&
                  header_of(unauth, "ETag").empty() &&
                  meta.find("HTTP/1.1 200") == 0 &&
                  header_of(meta, "Cache-Control") == "no-store" &&
                  header_of(meta, "ETag").empty() &&
                  header_of(meta, "Connection") == "close" &&
                  hz.find("HTTP/1.1 200") == 0 &&
                  header_of(hz, "Cache-Control") == "no-store",
              "unauth=" + unauth.substr(0, unauth.find("\r\n") == std::string::npos ? 24 : unauth.find("\r\n")));

        // 5. Accept-Encoding: gzip negotiates a cached gzip
        //    representation of each embedded asset, with Content-Encoding,
        //    Vary, a representation-specific ETag and Content-Length of the
        //    compressed body; the repo's inflate reproduces the raw asset.
        auto gzip_inflate = [&](const std::string& resp, std::string& out) -> bool {
            const std::string b = body_of(resp);
            if (b.size() < 18) return false;
            out.clear();
            std::string err;
            return zip_inflate_raw((const uint8_t*)b.data() + 10, b.size() - 18, out,
                                   (1u << 24), err);
        };
        const std::string js_gz = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: gzip\r\n" + closeh);
        const std::string js_gz_etag = header_of(js_gz, "ETag");
        const std::string js_gz_body = body_of(js_gz);
        std::string js_gz_decoded;
        const bool js_gz_dec_ok = gzip_inflate(js_gz, js_gz_decoded);
        const bool js_gz_etag_ok =
            js_gz_etag != js_etag && js_gz_etag.size() > 25 &&
            js_gz_etag.rfind("\"sha256-") == 0 &&
            js_gz_etag.compare(js_gz_etag.size() - 4, 4, "-gz\"") == 0;
        check("http/gzip-negotiated",
              js_gz.find("HTTP/1.1 200") == 0 &&
                  header_of(js_gz, "Content-Encoding") == "gzip" &&
                  header_of(js_gz, "Vary") == "accept-encoding" &&
                  header_of(js_gz, "Content-Type") == "text/javascript; charset=utf-8" &&
                  header_of(js_gz, "Cache-Control") == cc_want &&
                  js_gz_etag_ok &&
                  header_of(js_gz, "Content-Length") == std::to_string(js_gz_body.size()) &&
                  js_gz_dec_ok && js_gz_decoded == body_of(js) &&
                  js_gz_body.size() < body_of(js).size(),
              "gzip=" + std::to_string(js_gz_body.size()) + " raw=" +
                  std::to_string(body_of(js).size()));

        // Every embedded asset (index via "/", app.js, styles.css) is gzipped;
        // requests without Accept-Encoding stay byte-identical to before
        // (raw bytes, no Content-Encoding, same identity ETag).
        const std::pair<const char*, const char*> asset_paths[] = {
            {"/", "/index.html"}, {"/app.js", "/app.js"}, {"/styles.css", "/styles.css"}};
        const std::string ident_etags[] = {root_etag, js_etag, css_etag};
        bool all_gzip_ok = true, identity_ok = true;
        for (size_t a = 0; a < 3; ++a) {
            const assets::Entry* ae = assets::find(asset_paths[a].second);
            if (!ae || !ae->data) { all_gzip_ok = identity_ok = false; continue; }
            const std::string raw(ae->data, ae->size);
            const std::string gzr = roundtrip(
                port, std::string("GET ") + asset_paths[a].first + " HTTP/1.1\r\n" + host +
                          "Accept-Encoding: gzip\r\n" + closeh);
            std::string dec;
            if (!(gzr.find("HTTP/1.1 200") == 0 &&
                  header_of(gzr, "Content-Encoding") == "gzip" &&
                  header_of(gzr, "Vary") == "accept-encoding" &&
                  gzip_inflate(gzr, dec) && dec == raw &&
                  body_of(gzr).size() < raw.size()))
                all_gzip_ok = false;
            const std::string idr = roundtrip(
                port, std::string("GET ") + asset_paths[a].first + " HTTP/1.1\r\n" + host + closeh);
            if (!(idr.find("HTTP/1.1 200") == 0 &&
                  header_of(idr, "Content-Encoding").empty() &&
                  header_of(idr, "ETag") == ident_etags[a] &&
                  header_of(idr, "Content-Length") == std::to_string(raw.size()) &&
                  body_of(idr) == raw))
                identity_ok = false;
        }
        check("http/gzip-all-assets", all_gzip_ok, "index.html, app.js, styles.css");
        check("http/identity-unchanged", identity_ok,
              "raw bytes + original ETag without Accept-Encoding");

        // q-values: gzip;q=0 (and a non-gzip coding) decline compression;
        // gzip;q=0.5 accepts it.
        const std::string q_zero = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: gzip;q=0, br\r\n" + closeh);
        const std::string q_half = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: br, gzip;q=0.5\r\n" + closeh);
        const std::string br_only = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: br\r\n" + closeh);
        check("http/gzip-q-values",
              q_zero.find("HTTP/1.1 200") == 0 && header_of(q_zero, "Content-Encoding").empty() &&
                  body_of(q_zero) == body_of(js) &&
                  q_half.find("HTTP/1.1 200") == 0 &&
                  header_of(q_half, "Content-Encoding") == "gzip" &&
                  header_of(q_half, "ETag") == js_gz_etag &&
                  br_only.find("HTTP/1.1 200") == 0 &&
                  header_of(br_only, "Content-Encoding").empty() &&
                  body_of(br_only) == body_of(js),
              "q=0 declines; q=0.5 accepts");

        // 304 and HEAD work per representation: the gzip ETag only matches a
        // gzip request, the identity ETag only an identity request.
        const std::string gz_304 = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: gzip\r\nIf-None-Match: " +
                      js_gz_etag + "\r\n" + closeh);
        const std::string gz_vs_ident = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: gzip\r\nIf-None-Match: " +
                      js_etag + "\r\n" + closeh);
        const std::string id_304 = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "If-None-Match: " + js_etag + "\r\n" + closeh);
        const std::string id_vs_gz = roundtrip(
            port, "GET /app.js HTTP/1.1\r\n" + host + "If-None-Match: " + js_gz_etag + "\r\n" + closeh);
        const size_t gz_304_end = gz_304.find("\r\n\r\n");
        const size_t id_304_end = id_304.find("\r\n\r\n");
        check("http/gzip-304",
              gz_304.find("HTTP/1.1 304") == 0 && gz_304_end != std::string::npos &&
                  gz_304_end + 4 == gz_304.size() &&
                  header_of(gz_304, "ETag") == js_gz_etag &&
                  header_of(gz_304, "Vary") == "accept-encoding" &&
                  header_of(gz_304, "Content-Length").empty() &&
                  gz_vs_ident.find("HTTP/1.1 200") == 0 &&
                  header_of(gz_vs_ident, "Content-Encoding") == "gzip" &&
                  body_of(gz_vs_ident) == js_gz_body &&
                  id_304.find("HTTP/1.1 304") == 0 && id_304_end != std::string::npos &&
                  id_304_end + 4 == id_304.size() &&
                  header_of(id_304, "ETag") == js_etag &&
                  header_of(id_304, "Content-Encoding").empty() &&
                  id_vs_gz.find("HTTP/1.1 200") == 0 &&
                  header_of(id_vs_gz, "Content-Encoding").empty() &&
                  body_of(id_vs_gz) == body_of(js),
              "gzip and identity validators are distinct");
        const std::string js_head_gz = roundtrip(
            port, "HEAD /app.js HTTP/1.1\r\n" + host + "Accept-Encoding: gzip\r\n" + closeh);
        check("http/gzip-head",
              js_head_gz.find("HTTP/1.1 200") == 0 &&
                  js_head_gz.find("\r\n\r\n") + 4 == js_head_gz.size() &&
                  header_of(js_head_gz, "Content-Encoding") == "gzip" &&
                  header_of(js_head_gz, "ETag") == js_gz_etag &&
                  header_of(js_head_gz, "Vary") == "accept-encoding" &&
                  header_of(js_head_gz, "Content-Length") == std::to_string(js_gz_body.size()),
              "no body, compressed Content-Length");

        // 6. HTTP/1.1 keep-alive. Two requests over one socket succeed
        //    with Connection: keep-alive and Content-Length framing; a later
        //    Connection: close is honoured (EOF right after the response).
        struct KeepSock { SOCKET s = INVALID_SOCKET; std::string in; };
        auto keep_open = [&](int p, KeepSock& k) -> bool {
            k.s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (k.s == INVALID_SOCKET) return false;
            sockaddr_in a{};
            a.sin_family = AF_INET;
            a.sin_port = htons((u_short)p);
            a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::connect(k.s, (sockaddr*)&a, sizeof a) != 0) return false;
            const DWORD t = 5000;
            setsockopt(k.s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof t);
            setsockopt(k.s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&t, sizeof t);
            return true;
        };
        auto keep_send = [](KeepSock& k, const std::string& req) -> bool {
            size_t sent = 0;
            while (sent < req.size()) {
                const int w = ::send(k.s, req.data() + sent, (int)(req.size() - sent), 0);
                if (w <= 0) return false;
                sent += (size_t)w;
            }
            return true;
        };
        auto keep_read = [&](KeepSock& k, std::string& resp) -> bool {
            static const std::string kCl = "\r\ncontent-length: ";
            for (;;) {
                const size_t e = k.in.find("\r\n\r\n");
                if (e != std::string::npos) {
                    const std::string lh = lower_str(k.in.substr(0, e + 4));
                    size_t need = 0;
                    const size_t clp = lh.find(kCl);
                    if (clp != std::string::npos) {
                        const size_t b = clp + kCl.size();
                        const size_t le = lh.find("\r\n", b);
                        if (le != std::string::npos)
                            need = (size_t)strtoull(lh.substr(b, le - b).c_str(), nullptr, 10);
                    }
                    if (k.in.size() >= e + 4 + need) {
                        resp = k.in.substr(0, e + 4 + need);
                        k.in.erase(0, e + 4 + need);
                        return true;
                    }
                }
                char buf[8192];
                const int n = ::recv(k.s, buf, sizeof buf, 0);
                if (n <= 0) return false;
                k.in.append(buf, (size_t)n);
                if (k.in.size() > (1u << 24)) return false;
            }
        };
        auto keep_close = [](KeepSock& k) {
            if (k.s != INVALID_SOCKET) { closesocket(k.s); k.s = INVALID_SOCKET; }
        };
        KeepSock k;
        std::string r1, r2;
        const bool k_open = keep_open(port, k);
        const bool ka_two = k_open &&
                            keep_send(k, "GET /healthz HTTP/1.1\r\n" + host + "\r\n") &&
                            keep_read(k, r1) && r1.find("HTTP/1.1 200") == 0 &&
                            header_of(r1, "Connection") == "keep-alive" &&
                            header_of(r1, "Content-Length") == std::to_string(body_of(r1).size()) &&
                            keep_send(k, "GET /app.js HTTP/1.1\r\n" + host +
                                              "Accept-Encoding: gzip\r\n\r\n") &&
                            keep_read(k, r2) && r2.find("HTTP/1.1 200") == 0 &&
                            header_of(r2, "Connection") == "keep-alive" &&
                            header_of(r2, "Content-Encoding") == "gzip" &&
                            body_of(r2) == js_gz_body;
        check("http/keep-alive-two-requests", ka_two,
              "r1=" + std::to_string(r1.size()) + " r2=" + std::to_string(r2.size()) + " bytes");
        bool ka_close = false;
        if (ka_two) {
            std::string r3;
            ka_close = keep_send(k, "GET /healthz HTTP/1.1\r\n" + host + "Connection: close\r\n\r\n") &&
                       keep_read(k, r3) && r3.find("HTTP/1.1 200") == 0 &&
                       header_of(r3, "Connection") == "close" && body_of(r3) == body_of(r1);
            if (ka_close) {
                char cbuf[16];
                ka_close = ::recv(k.s, cbuf, sizeof cbuf, 0) == 0;
            }
        }
        keep_close(k);
        check("http/keep-alive-close-honored", ka_close, "EOF after Connection: close response");

        // Two Content-Length fields with different values are refused with 400
        // before a byte of body is read (RFC 9112 section 6.3).
        {
            KeepSock kc;
            std::string r400;
            const bool sent = keep_open(port, kc) &&
                              keep_send(kc, "POST /api/v1/scans HTTP/1.1\r\n" + host +
                                                "Content-Length: 2\r\nContent-Length: 50\r\n"
                                                "Connection: close\r\n\r\n") &&
                              keep_read(kc, r400);
            keep_close(kc);
            check("http/conflicting-content-length",
                  sent && r400.find("HTTP/1.1 400") == 0 &&
                      header_of(r400, "Connection") == "close",
                  r400.substr(0, 40));
        }

        // HTTP/1.0 closes by default; Connection: keep-alive opts in.
        KeepSock k10;
        std::string r10;
        bool http10_close = keep_open(port, k10) &&
                            keep_send(k10, "GET /healthz HTTP/1.0\r\n" + host + "\r\n") &&
                            keep_read(k10, r10) && header_of(r10, "Connection") == "close";
        if (http10_close) {
            char cbuf[16];
            http10_close = ::recv(k10.s, cbuf, sizeof cbuf, 0) == 0;
        }
        keep_close(k10);
        KeepSock k10b;
        std::string r10b1, r10b2;
        const bool http10_keep =
            keep_open(port, k10b) &&
            keep_send(k10b, "GET /healthz HTTP/1.0\r\n" + host + "Connection: keep-alive\r\n\r\n") &&
            keep_read(k10b, r10b1) && header_of(r10b1, "Connection") == "keep-alive" &&
            keep_send(k10b, "GET /healthz HTTP/1.0\r\n" + host + "Connection: close\r\n\r\n") &&
            keep_read(k10b, r10b2) && header_of(r10b2, "Connection") == "close";
        keep_close(k10b);
        check("http/keep-alive-http10", http10_close && http10_keep,
              "close by default, opt-in keep-alive");

        // Idle keep-alive connections must not delay shutdown: the worker's
        // idle wait polls running_, so stop() returns promptly.
        KeepSock idle_ka;
        std::string idle_resp;
        const bool idle_ready = keep_open(port, idle_ka) &&
                                keep_send(idle_ka, "GET /healthz HTTP/1.1\r\n" + host + "\r\n") &&
                                keep_read(idle_ka, idle_resp) &&
                                header_of(idle_resp, "Connection") == "keep-alive";
        const ULONGLONG stop_t0 = GetTickCount64();
        srv.stop();
        const ULONGLONG stop_ms = GetTickCount64() - stop_t0;
        keep_close(idle_ka);
        check("http/keep-alive-idle-stop", idle_ready && stop_ms < 2000,
              "stop took " + std::to_string(stop_ms) + " ms with idle keep-alive socket");

        srv.stop();
    }
    WSACleanup();
    return ok;
}

// What a scan of a snapshot relies on, without VSS: a scratch folder stands in
// for the shadow device of a drive that does not exist. Paths, exclusions and
// reports must use the drive; every file must be read from the folder.
bool scan_source_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    wchar_t tmp[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring dev =
        std::wstring(tmp) + L"volundex-selftest-source-" + std::to_wstring(GetCurrentProcessId());
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::remove_all(dev, ec);
    fs::create_directories(dev + L"\\data\\skip", ec);
    auto put = [&](const wchar_t* rel, const std::string& bytes) {
        FILE* f = nullptr;
        _wfopen_s(&f, (dev + rel).c_str(), L"wb");
        if (f) { fwrite(bytes.data(), 1, bytes.size(), f); fclose(f); }
    };
    const std::string body(5000, 'd');
    put(L"\\data\\one.txt", body);
    put(L"\\data\\two.txt", body);
    put(L"\\data\\skip\\three.txt", body);
    wchar_t letter = 0;
    for (wchar_t c = L'Z'; c >= L'D' && !letter; --c)
        if (!(GetLogicalDrives() & (1u << (c - L'A')))) letter = c;
    if (!letter) {
        report += "NOTE source/* skipped: every drive letter is in use\n";
        return ok;
    }
    const std::wstring vol{letter, L':'};
    const std::string v8 = wide_to_utf8(vol);
    scan_source_redirect(vol, L"\\\\?\\" + dev);
    check("source/maps-the-volume-only",
          scanned_file(v8 + "\\data") == L"\\\\?\\" + dev + L"\\data" &&
              scanned_file(v8) == L"\\\\?\\" + dev + L"\\" &&
              scanned_file(std::string("C:\\x")) == L"C:\\x" &&
              scanned_file(v8 + "stream") == utf8_to_wide(v8 + "stream"));
    ScanOptions o;
    o.path = vol + L"\\data";
    o.engine = "walk";
    o.excludes = {v8 + "\\data\\skip"};   // a full path, as a policy would hold it
    Tree t;
    ScanStats st;
    ScanResult res;
    const bool scanned = scan_dispatch(o, t, st, res, nullptr);
    check("source/tree-has-normal-paths", scanned && t.path_of(t.root) == v8 + "\\data" && res.files == 2,
          res.error + " files=" + std::to_string(res.files));
    check("source/full-path-exclusion-matches", st.filtered.load() == 1,
          std::to_string(st.filtered.load()) + " filtered");
    DupOptions dup;
    dup.min_size = 1;
    const auto groups = find_duplicates(t, dup);
    check("source/duplicates-read-the-source", groups.size() == 1 && groups[0].files.size() == 2,
          std::to_string(groups.size()) + " group(s)");
    ReportMeta m;
    m.root = t.path_of(t.root);
    m.source = "VSS snapshot {x}";
    ReportOptions ro;
    std::string cerr;
    report_set_columns("path,size,owner,hardlinks", ro, cerr);
    const std::string csv = report_csv(t, m, ro);
    check("source/report-columns-read-the-source",
          csv.find(v8 + "\\data\\one.txt,1\n") != std::string::npos && csv.find("5000,,") == std::string::npos,
          csv.substr(0, 200));
    check("source/report-names-the-source",
          report_json(t, m, ReportOptions()).find("\"source\":\"VSS snapshot {x}\"") != std::string::npos);
    scan_source_clear();
    check("source/cleared", scanned_file(v8 + "\\data") == utf8_to_wide(v8 + "\\data"));
    fs::remove_all(dev, ec);

    // A scan root that is itself a junction is scanned, not reported as empty.
    const std::wstring link = std::wstring(tmp) + L"volundex-selftest-link-" + std::to_wstring(GetCurrentProcessId());
    const std::wstring real = std::wstring(tmp) + L"volundex-selftest-real-" + std::to_wstring(GetCurrentProcessId());
    fs::create_directories(real, ec);
    { FILE* f = nullptr; _wfopen_s(&f, (real + L"\\f.bin").c_str(), L"wb"); if (f) { fputs("12345", f); fclose(f); } }
    const std::wstring mk = L"cmd.exe /d /c mklink /J \"" + link + L"\" \"" + real + L"\" >nul";
    std::vector<wchar_t> line(mk.begin(), mk.end());
    line.push_back(0);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 10000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    const DWORD at = GetFileAttributesW(link.c_str());
    if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_REPARSE_POINT)) {
        ScanOptions lo;
        lo.path = link;
        lo.engine = "walk";
        Tree lt;
        ScanStats ls;
        ScanResult lr;
        check("walk/junction-root-is-scanned", scan_dispatch(lo, lt, ls, lr, nullptr) && lr.files == 1 && lr.bytes == 5,
              "files=" + std::to_string(lr.files));
        RemoveDirectoryW(link.c_str());
    } else {
        report += "NOTE walk/junction-root-is-scanned skipped: no junction could be made here\n";
    }
    fs::remove_all(real, ec);
    return ok;
}

// The suites work in %TEMP%, and their files used to stay behind after a green
// run. Removes what this run left there, recognised by its own
// process id: a second selftest may be running, and its files are in use.
void remove_selftest_leftovers() {
    wchar_t tmp[MAX_PATH] = {0};
    if (GetTempPathW(MAX_PATH, tmp) == 0) return;
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    std::vector<std::filesystem::path> mine;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(tmp, ec), end; !ec && it != end; it.increment(ec)) {
        const std::wstring n = it->path().filename().wstring();
        if (n.rfind(L"volundex-selftest-", 0) != 0 && n.rfind(L"volundex_qselftest_", 0) != 0 &&
            n.rfind(L"volundex_dupselftest_", 0) != 0)
            continue;
        for (size_t at = n.find(pid); at != std::wstring::npos; at = n.find(pid, at + 1)) {
            const bool left = at > 0 && !iswdigit(n[at - 1]);
            const bool right = at + pid.size() == n.size() || !iswdigit(n[at + pid.size()]);
            if (left && right) { mine.push_back(it->path()); break; }
        }
    }
    for (const auto& p : mine) std::filesystem::remove_all(p, ec);
}

// Runs after the suites: does the clean-up, and checks that it removed this
// run's files and left those of a run with a similar process id alone.
bool cleanup_selftest(std::string& report) {
    wchar_t tmp[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    const std::wstring base = std::wstring(tmp) + L"volundex-selftest-cleanup-";
    const std::wstring own = base + pid, other = base + pid + L"0";
    for (const std::wstring& p : {own, other}) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, p.c_str(), L"wb") == 0 && f) fclose(f);
    }
    remove_selftest_leftovers();
    const bool own_gone = GetFileAttributesW(own.c_str()) == INVALID_FILE_ATTRIBUTES;
    const bool other_kept = GetFileAttributesW(other.c_str()) != INVALID_FILE_ATTRIBUTES;
    DeleteFileW(other.c_str());
    const bool ok = own_gone && other_kept;
    report += std::string(ok ? "PASS" : "FAIL") + " selftest/cleans-up-after-itself-only  (own files " +
              (own_gone ? "removed" : "left") + ", another run's " + (other_kept ? "kept" : "deleted") + ")\n";
    return ok;
}

int cmd_selftest(const Args& a) {
    // stdout is block-buffered when redirected, so a crash would take the
    // whole report with it; the suite must survive redirection.
    setvbuf(stdout, nullptr, _IONBF, 0);
    banner();
    // Tests that exercise audited paths (settings apply, API scans) must not
    // append to the user's real %LOCALAPPDATA%\Volundex\audit.log.
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring ap = std::wstring(tmp) + L"volundex-selftest-audit-" +
                                std::to_wstring(GetCurrentProcessId()) + L".log";
        DeleteFileW(ap.c_str());
        _wputenv_s(L"VOLUNDEX_AUDIT_LOG", ap.c_str());
    }
    // One table, one accumulation: a new suite is a single line and cannot be
    // added to the printf but forgotten in the return value (the bug this
    // replaces had twelve booleans spelled out twice).
    struct Suite {
        const char* name;
        bool (*fn)(std::string&);
    };
    static const Suite suites[] = {
        {"core",      internal_selftest},
        {"api",       api_selftest},
        {"ntfs",      ntfs_selftest},
        {"report",    report_selftest},
        {"owner",     owner_selftest},
        {"snapshot",  snapshot_selftest},
        {"volumes",   volumes_selftest},
        {"shares",    shares_selftest},
        {"watch",     watch_selftest},
        {"zip",       zip_selftest},
        {"dupfolders", dupfolders_selftest},
        {"ziptree",   ziptree_selftest},
        {"xmlio",     xmlio_selftest},
        {"vss",       vss_selftest},
        {"eventlog",  eventlog_selftest},
        {"runsettings", runsettings_selftest},
        {"audit",     audit_selftest},
        {"delete",    del::delete_selftest},
        {"loglevel",  loglevel_selftest},
        {"zipwrite",  zipwrite_selftest},
        {"print",     print_selftest},
        {"content",   content_selftest},
        {"metadata",  metadata_selftest},
        {"usn",       usn_selftest},
        {"pattern",   pattern_selftest},
        {"profile",   profile_selftest},
        {"vhd",       vhd_selftest},
        {"compare",   compare_selftest},
        {"history",   history_selftest},
        {"schedule",  schedule_selftest},
        {"web",       web_selftest},
        {"http",      http_selftest},
        {"shares-saved", shares_saved_selftest},
        {"service",   service_selftest},
        {"cli",       cli_selftest},
        {"source",    scan_source_selftest},
    };
    std::vector<std::string> wanted;
    if (!a.path.empty()) wanted.push_back(wide_to_utf8(a.path));
    for (const std::string& s : a.all("_extra")) wanted.push_back(s);
    for (const std::string& w : wanted) {
        if (std::any_of(std::begin(suites), std::end(suites), [&](const Suite& s) { return w == s.name; })) continue;
        std::string names;
        for (const Suite& s : suites) names += std::string(names.empty() ? "" : " ") + s.name;
        fprintf(stderr, "error: no selftest group \"%s\"; the groups are: %s\n", w.c_str(), names.c_str());
        return 2;
    }
    std::string all;
    bool ok = true;
    for (const Suite& s : suites) {
        if (!wanted.empty() && std::find(wanted.begin(), wanted.end(), s.name) == wanted.end()) continue;
        std::string out;
        bool r = s.fn(out);
        if (!r) fprintf(stderr, "selftest group failed: %s\n", s.name);
        ok = ok && r;
        all += out;
    }
    if (wanted.empty()) ok = cleanup_selftest(all) && ok;
    printf("\n%s%s\n", all.c_str(), ok ? "ALL TESTS PASSED" : "FAILURES PRESENT");
    return ok ? 0 : 1;
}

// ---- CLI argument parsing, validation and output contract
// Every case spawns the real executable so main()'s pre-dispatch validation
// and the command dispatch are both exercised, exactly as a user types them.
bool cli_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    wchar_t exe_buf[32768] = {0};
    const DWORD exe_n = GetModuleFileNameW(
        nullptr, exe_buf, (DWORD)(sizeof(exe_buf) / sizeof(exe_buf[0])));
    if (exe_n == 0 || exe_n >= sizeof(exe_buf) / sizeof(exe_buf[0])) {
        check("cli/exe", false, "cannot read own executable path");
        return false;
    }
    const std::wstring exe(exe_buf, exe_n);
    auto run = [&](const std::wstring& args, std::string& output) -> int {
        std::string rerr;
        output.clear();
        const int rc = run_capture(quote_w(exe) + L" " + args, output, rerr);
        if (rc < 0) output = rerr;
        return rc;
    };

    wchar_t tmp[MAX_PATH + 1] = {0};
    const DWORD tn = GetTempPathW(MAX_PATH, tmp);
    if (!tn) {
        check("cli/temp", false, "no temp directory");
        return false;
    }
    const std::wstring base = std::wstring(tmp) + L"volundex-cli-selftest-" +
                              std::to_wstring(GetCurrentProcessId());
    const std::wstring fx = base + L"\\fx";
    const std::wstring lad = base + L"\\lad";
    CreateDirectoryW(base.c_str(), nullptr);
    CreateDirectoryW(fx.c_str(), nullptr);
    CreateDirectoryW(lad.c_str(), nullptr);

    auto put_bytes = [](const std::wstring& p, size_t n, char c) -> bool {
        FILE* f = _wfopen(p.c_str(), L"wb");
        if (!f) return false;
        std::string chunk(65536, c);
        bool wrote = true;
        while (n > 0) {
            const size_t take = n < chunk.size() ? n : chunk.size();
            if (fwrite(chunk.data(), 1, take, f) != take) { wrote = false; break; }
            n -= take;
        }
        fclose(f);
        return wrote;
    };
    auto slurp = [](const std::string& p) {
        std::string b;
        if (FILE* f = fopen(p.c_str(), "rb")) {
            char buf[8192];
            size_t got;
            while ((got = fread(buf, 1, sizeof buf, f)) > 0) b.append(buf, got);
            fclose(f);
        }
        return b;
    };
    auto env_get = [](const wchar_t* n) {
        const wchar_t* v = _wgetenv(n);
        return v ? std::wstring(v) : std::wstring();
    };
    auto env_set = [](const wchar_t* n, const std::wstring& v) {
        _wputenv_s(n, v.c_str());
    };

    const bool fixture_ok = put_bytes(fx + L"\\big.bin", 1500000, 'B') &&
                            put_bytes(fx + L"\\small.txt", 4, 's') &&
                            put_bytes(fx + L"\\dup1.txt", 100, 'd') &&
                            put_bytes(fx + L"\\dup2.txt", 100, 'd');
    if (!fixture_ok) {
        check("cli/fixture", false, "cannot create fixture files");
        RemoveDirectoryW(fx.c_str());
        RemoveDirectoryW(lad.c_str());
        RemoveDirectoryW(base.c_str());
        return false;
    }

    const std::wstring save_local = env_get(L"LOCALAPPDATA");
    const std::wstring save_pol_file = env_get(L"VOLUNDEX_POLICY_FILE");
    const std::wstring save_pol_reg = env_get(L"VOLUNDEX_POLICY_REGISTRY");
    const std::wstring save_no_hist = env_get(L"VOLUNDEX_NO_HISTORY");
    env_set(L"LOCALAPPDATA", lad);
    env_set(L"VOLUNDEX_POLICY_FILE", L"none");
    env_set(L"VOLUNDEX_POLICY_REGISTRY", L"none");
    env_set(L"VOLUNDEX_NO_HISTORY", L"");

    std::string out;
    const std::wstring snap = base + L"\\fx.volundex";
    int rc = run(L"snapshot " + quote_w(fx) + L" --out " + quote_w(snap) + L" --no-history", out);
    check("cli/snapshot-fixture", rc == 0, "rc=" + std::to_string(rc) + " " + out.substr(0, 120));

    // Both --min-size and --min_size filter; invalid values exit 2.
    const std::wstring o1 = base + L"\\min1.csv";
    const std::wstring o2 = base + L"\\min2.csv";
    rc = run(L"export " + quote_w(snap) + L" --format csv --min-size 1M --out " + quote_w(o1), out);
    const std::string c1 = slurp(wide_to_utf8(o1));
    check("cli/export-min-size-hyphen",
          rc == 0 && c1.find("big.bin") != std::string::npos &&
              c1.find("small.txt") == std::string::npos,
          "rc=" + std::to_string(rc));
    rc = run(L"export " + quote_w(snap) + L" --format csv --min_size 1M --out " + quote_w(o2), out);
    const std::string c2 = slurp(wide_to_utf8(o2));
    check("cli/export-min-size-underscore",
          rc == 0 && c2.find("big.bin") != std::string::npos &&
              c2.find("small.txt") == std::string::npos,
          "rc=" + std::to_string(rc));
    rc = run(L"export " + quote_w(snap) + L" --format csv --min-size abc --out " +
                 quote_w(base + L"\\bad1.csv"),
             out);
    check("cli/export-min-size-invalid-hyphen",
          rc == 2 && out.find("min-size must be a size such as 4096 or 1M (got \"abc\")") !=
                         std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"export " + quote_w(snap) + L" --format csv --min_size abc --out " +
                 quote_w(base + L"\\bad2.csv"),
             out);
    check("cli/export-min-size-invalid-underscore",
          rc == 2 && out.find("min_size must be a size such as 4096 or 1M (got \"abc\")") !=
                         std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));

    rc = run(L"serve --no-open --open", out);
    check("cli/no-open-conflict", rc == 2 && out.find("--no-open conflicts") != std::string::npos);
    rc = run(L"serve --no-open --app", out);
    check("cli/no-open-app-conflict", rc == 2 && out.find("--no-open conflicts") != std::string::npos);
    // Unparsable numeric/closed-set option values exit 2, whatever the command.
    rc = run(L"find " + quote_w(fx) + L" --name *.txt --min-size abc", out);
    check("cli/find-min-size-abc",
          rc == 2 && out.find("--min-size must be a size") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"bench " + quote_w(fx) + L" --repeat abc", out);
    check("cli/bench-repeat-malformed", rc == 2 && out.find("--repeat must be an integer") != std::string::npos);
    rc = run(L"bench " + quote_w(fx) + L" --repeat 0", out);
    check("cli/bench-repeat-zero", rc == 2 && out.find("--repeat must be positive") != std::string::npos);
    rc = run(L"bench " + quote_w(fx) + L" --repeat 2 --engine walk --quiet", out);
    check("cli/bench-quiet-counts", rc == 0 && out.find("sample 1: files=") != std::string::npos &&
          out.find("sample 2: files=") != std::string::npos &&
          out.find("selected run: ") != std::string::npos && out.find("best of 2:") != std::string::npos);
    rc = run(L"dupes " + quote_w(fx) + L" --keep bogus --json", out);
    check("cli/dupes-keep-bogus",
          rc == 2 && out.find("--keep must be one of: newest, oldest, none (got \"bogus\")") !=
                         std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    {
        struct BadFlag { const wchar_t* args; const char* needle; };
        const BadFlag bad[] = {
            {L"scan %P --threads abc --no-history", "--threads must be an integer"},
            {L"scan %P --depth abc --no-history", "--depth must be an integer"},
            {L"scan %P --fail-over abc --no-history", "--fail-over must be a size"},
            {L"scan %P --older-than abc --no-history", "--older-than must be an integer"},
            {L"scan %P --only-created abc --no-history", "--only-created must be an integer"},
            {L"dupes %P --min-size abc --json", "--min-size must be a size"},
            {L"compare %P %P --limit abc --json", "--limit must be an integer"},
            {L"compare %P %P --min-delta abc --json", "--min-delta must be a size"},
            // --vss-create never falls back to the live volume without saying so.
            {L"scan --paths-file x.txt --vss-create", "cannot be combined with --paths-file"},
            {L"scan %P --print-only --vss-create", "cannot be combined with --print-only"},
            {L"compare %P %P --vss-create", "not with compare"},
            {L"bench %P --vss-create", "not with bench"},
            {L"dupes %P --vss-keep", "--vss-keep requires --vss-create"},
            {L"scan %P --vss-create --follow-reparse --no-history", "leaves the snapshot through every link"},
        };
        bool all_bad = true;
        std::string first_fail;
        for (const BadFlag& b : bad) {
            std::wstring args = b.args;
            size_t at = args.find(L"%P");
            while (at != std::wstring::npos) {
                args.replace(at, 2, quote_w(fx));
                at = args.find(L"%P");
            }
            std::string o;
            const int brc = run(args, o);
            if (brc != 2 || o.find(b.needle) == std::string::npos) {
                all_bad = false;
                if (first_fail.empty())
                    first_fail = wide_to_utf8(args) + " rc=" + std::to_string(brc) + " " +
                                 o.substr(0, 100);
            }
        }
        check("cli/numeric-invalid-values", all_bad, first_fail);
    }
    // A flag with no following value and an integer beyond
    // 32-bit are refused with exit 2 before any work starts.
    rc = run(L"top " + quote_w(fx) + L" --min-size", out);
    check("cli/top-min-size-missing-value",
          rc == 2 && out.find("--min-size needs a value") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"find " + quote_w(fx) + L" --min-size", out);
    check("cli/find-min-size-missing-value",
          rc == 2 && out.find("--min-size needs a value") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"dupes " + quote_w(fx) + L" --keep", out);
    check("cli/dupes-keep-missing-value",
          rc == 2 && out.find("--keep needs a value (newest, oldest or none)") !=
                         std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"scan " + quote_w(fx) + L" --threads 99999999999999999999 --no-history", out);
    check("cli/threads-out-of-range",
          rc == 2 &&
              out.find("--threads is out of range (got \"99999999999999999999\")") !=
                  std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));

    // --limit alias, --json FILE, --csv/--html refusal for top/du.
    rc = run(L"top " + quote_w(fx) + L" --limit 1 --no-history", out);
    check("cli/top-limit-alias",
          rc == 0 && out.find("big.bin") != std::string::npos &&
              out.find("small.txt") == std::string::npos,
          "rc=" + std::to_string(rc));
    const std::wstring topj = base + L"\\top.json";
    const std::wstring duj = base + L"\\du.json";
    rc = run(L"top " + quote_w(fx) + L" --limit 1 --json " + quote_w(topj) + L" --no-history", out);
    const std::string tj = slurp(wide_to_utf8(topj));
    check("cli/top-json-file",
          rc == 0 && tj.find("\"product\":\"Volundex\"") != std::string::npos &&
              tj.find("\"rows\":[") != std::string::npos &&
              tj.find("big.bin") != std::string::npos &&
              tj.find("small.txt") == std::string::npos,
          "rc=" + std::to_string(rc) + " bytes=" + std::to_string(tj.size()));
    rc = run(L"du " + quote_w(fx) + L" --json " + quote_w(duj) + L" --no-history", out);
    const std::string dj = slurp(wide_to_utf8(duj));
    check("cli/du-json-file",
          rc == 0 && dj.find("\"product\":\"Volundex\"") != std::string::npos &&
              dj.find("\"rows\":[") != std::string::npos &&
              dj.find("big.bin") != std::string::npos,
          "rc=" + std::to_string(rc) + " bytes=" + std::to_string(dj.size()));
    rc = run(L"top " + quote_w(fx) + L" --csv " + quote_w(base + L"\\t.csv"), out);
    check("cli/top-refuse-csv-html",
          rc == 2 && out.find("top does not support --csv/--html") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"du " + quote_w(fx) + L" --html " + quote_w(base + L"\\d.html"), out);
    check("cli/du-refuse-csv-html",
          rc == 2 && out.find("du does not support --csv/--html") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));

    // --json stdout starts at the JSON document, no banner line.
    rc = run(L"shares --json", out);
    check("cli/shares-json-pure",
          rc == 0 && !out.empty() && out[0] == '{',
          "rc=" + std::to_string(rc) + " first=" + out.substr(0, 20));
    rc = run(L"shares --saved --json", out);
    check("cli/shares-saved-json-pure",
          rc == 0 && !out.empty() && out[0] == '{',
          "rc=" + std::to_string(rc) + " first=" + out.substr(0, 20));

    // VOLUNDEX_NO_HISTORY=1 suppresses the History first run line.
    env_set(L"VOLUNDEX_NO_HISTORY", L"1");
    rc = run(L"scan " + quote_w(fx) + L" --engine walk", out);
    const bool history_file =
        GetFileAttributesW((lad + L"\\Volundex\\history.tsv").c_str()) != INVALID_FILE_ATTRIBUTES;
    check("cli/no-history-env-suppresses-message",
          rc == 0 && out.find("History first run recorded") == std::string::npos &&
              out.find("Done in") != std::string::npos && !history_file,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 160));
    env_set(L"VOLUNDEX_NO_HISTORY", save_no_hist);

    // The scan header reports the walker's effective 64-thread clamp.
    rc = run(L"scan " + quote_w(fx) + L" --threads 129 --no-history", out);
    check("cli/header-thread-clamp",
          rc == 0 && out.find("64 threads") != std::string::npos &&
              out.find("129 threads") == std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 160));

    // Bare --json does not borrow a settings export.out destination.
    {
        const std::wstring cfg = base + L"\\configured.csv";
        const std::wstring setf = base + L"\\settings.json";
        put_bytes(cfg, 0, ' ');
        {
            FILE* f = _wfopen(cfg.c_str(), L"wb");
            if (f) { fputs("KEEP\n", f); fclose(f); }
        }
        std::wstring posix_out = base + L"\\configured.csv";
        for (wchar_t& ch : posix_out) if (ch == L'\\') ch = L'/';
        const std::string sj = "{\"export\":{\"format\":\"csv\",\"out\":\"" +
                               wide_to_utf8(posix_out) + "\"}}";
        {
            FILE* f = _wfopen(setf.c_str(), L"wb");
            if (f) { fwrite(sj.data(), 1, sj.size(), f); fclose(f); }
        }
        rc = run(L"scan " + quote_w(fx) + L" --settings " + quote_w(setf) +
                     L" --json --no-history",
                 out);
        const std::string after = slurp(wide_to_utf8(cfg));
        check("cli/scan-json-no-file-settings",
              rc == 2 && out.find("the json export needs an output path") != std::string::npos &&
                  after == "KEEP\n",
              "rc=" + std::to_string(rc) + " " + out.substr(0, 160));
        rc = run(L"scan " + quote_w(fx) + L" --json --no-history", out);
        check("cli/scan-json-no-file",
              rc == 2 && out.find("the json export needs an output path") != std::string::npos,
              "rc=" + std::to_string(rc) + " " + out.substr(0, 160));
    }

    // Diff arity, -h/--help, unknown command diagnostics.
    rc = run(L"diff", out);
    check("cli/diff-noargs",
          rc == 2 && out.find("diff needs two snapshot paths") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"diff " + quote_w(snap), out);
    check("cli/diff-onearg",
          rc == 2 && out.find("diff needs two snapshot paths") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"-h", out);
    check("cli/dash-h-help",
          rc == 0 && out.find("Usage: volundex") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"--help", out);
    check("cli/help-flag",
          rc == 0 && out.find("Usage: volundex") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));
    rc = run(L"frobnicate", out);
    check("cli/unknown-command",
          rc == 1 && out.find("unknown command 'frobnicate'") != std::string::npos,
          "rc=" + std::to_string(rc) + " " + out.substr(0, 120));

    env_set(L"LOCALAPPDATA", save_local);
    env_set(L"VOLUNDEX_POLICY_FILE", save_pol_file);
    env_set(L"VOLUNDEX_POLICY_REGISTRY", save_pol_reg);

    DeleteFileW((fx + L"\\big.bin").c_str());
    DeleteFileW((fx + L"\\small.txt").c_str());
    DeleteFileW((fx + L"\\dup1.txt").c_str());
    DeleteFileW((fx + L"\\dup2.txt").c_str());
    DeleteFileW(snap.c_str());
    DeleteFileW(o1.c_str());
    DeleteFileW(o2.c_str());
    DeleteFileW((base + L"\\bad1.csv").c_str());
    DeleteFileW((base + L"\\bad2.csv").c_str());
    DeleteFileW((base + L"\\top.json").c_str());
    DeleteFileW((base + L"\\du.json").c_str());
    DeleteFileW((base + L"\\settings.json").c_str());
    DeleteFileW((base + L"\\configured.csv").c_str());
    DeleteFileW((lad + L"\\Volundex\\history.tsv").c_str());
    RemoveDirectoryW((lad + L"\\Volundex").c_str());
    RemoveDirectoryW(lad.c_str());
    RemoveDirectoryW(fx.c_str());
    RemoveDirectoryW(base.c_str());
    return ok;
}

} // namespace volundex::cli
