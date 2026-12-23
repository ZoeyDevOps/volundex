// Volundex - scanning: targets, options, live progress, `scan` and its reports
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// ------------------------------------------------------------------ paths file
// `volundex scan --paths-file FILE`: one scan PER LINE, not one merged tree.
// --targets-file (and several positional paths) merge everything into one
// virtual-root tree; a path list from another tool is the opposite job - each
// path is scanned on its own, summarised on its own, and a path that cannot be
// scanned is refused with exit 1 rather than shrinking the merged total.
// The list is decoded with the same reader --targets-file uses
// (targets_file_text + targets_parse_list: UTF-8/UTF-16 BOM, comments, blank
// lines, quoted lines); the per-path independence is what is different here.
struct PathScanItem {
    std::string path;         // as written in the list
    std::string resolved;     // normalised, empty when refused
    bool ok = false;
    std::string error;
    std::string engine_used;
    double elapsed_s = 0;
    uint64_t size = 0, alloc = 0, files = 0, dirs = 0, read_errors = 0, denied_opens = 0;
    std::vector<std::string> warnings;
};

// Scans every line on its own and reports each result. Never stops at the
// first refusal: the value of this mode is the per-path verdicts, so one bad
// path must not hide the answers for the rest. Exact duplicate lines
// (case-insensitively) are scanned once, like targets_resolve() collapses
// them, and count as scanned rather than refused.
bool paths_file_scan(const std::vector<std::string>& lines, const ScanOptions& base,
                     std::vector<PathScanItem>& out, size_t& refused) {
    out.clear();
    refused = 0;
    std::vector<std::wstring> done;   // normalised paths already scanned
    for (const std::string& line : lines) {
        PathScanItem it;
        it.path = line;
        std::wstring w;
        std::string nerr;
        if (normalise_cli_target(line, w, nerr)) {
            bool dup = false;
            for (const auto& p : done)
                if (_wcsicmp(p.c_str(), w.c_str()) == 0) { dup = true; break; }
            it.resolved = wide_to_utf8(w);
            if (dup) {
                // A duplicate line is neither refused nor scanned twice: the
                // first occurrence already carries the verdict.
                it.ok = true;
            } else {
                ScanOptions o = base;
                o.path = w;
                Tree tree;
                ScanResult res;
                ScanStats st;
                auto t0 = GetTickCount64();
                if (scan_dispatch(o, tree, st, res, nullptr)) {
                    it.ok = true;
                    it.engine_used = res.engine_used;
                    it.elapsed_s = (GetTickCount64() - t0) / 1000.0;
                    it.size = res.bytes;
                    it.alloc = res.alloc;
                    it.files = res.files;
                    it.dirs = res.dirs;
                    it.read_errors = res.errors;
                    it.warnings = res.warnings;
                } else {
                    it.error = res.error.empty() ? "the scan failed" : res.error;
                }
                it.denied_opens = res.denied_opens;
                done.push_back(w);
            }
        } else {
            it.error = nerr;
        }
        if (!it.ok) ++refused;
        out.push_back(std::move(it));
    }
    return refused == 0;
}

// `volundex scan --paths-file FILE`: the command shell around
// paths_file_scan(). Per-path summaries on stdout, refusals on stderr with the
// line number, --json [FILE] as a machine-readable verdict list, and exit 1
// when any path was refused - a scheduler must be able to alert on it.
int cmd_scan_paths(const Args& a) {
    PolicySettings pol;
    {
        std::string perr;
        if (!policy_load(pol, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 2;
        }
        if (policy_cli_conflict(a, pol, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 2;
        }
    }
    // One source of targets. The merged-tree flags change the meaning of the
    // list (or bring their own targets), so combining them is refused rather
    // than guessed at.
    if (!a.path.empty() || !a.all("_extra").empty() || a.has("targets") ||
        a.has("targets-file") || a.has("profile") || a.has("settings") || a.has("vhd")) {
        fprintf(stderr,
                "error: --paths-file scans each path in the file on its own; it cannot be "
                "combined with positional paths, --targets, --targets-file, --profile, "
                "--settings or --vhd\n");
        return 2;
    }
    const std::string file = a.get("paths-file");
    if (file.empty()) {
        fprintf(stderr, "error: --paths-file needs the path list file\n");
        return 2;
    }
    const bool json = a.has("json");
    Args quiet = a;
    if (json) quiet.opt["quiet"].push_back("");

    FILE* f = fopen(file.c_str(), "rb");
    if (!f) {
        fprintf(stderr, "error: cannot read paths file: %s\n", file.c_str());
        return 1;
    }
    std::string bytes;
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
    fclose(f);
    const std::vector<std::string> lines =
        targets_parse_list(targets_file_text(bytes));
    if (lines.empty()) {
        fprintf(stderr,
                "error: %s holds no paths (one path per line; blank lines and lines "
                "whose first non-blank character is # are ignored)\n",
                file.c_str());
        return 2;
    }

    // The scan options come from the same flags as an ordinary scan; the list
    // file replaces the targets, not the filters.
    ScanOptions o;
    o.engine = a.has("engine") ? a.get("engine") : std::string("auto");
    o.threads = (int)a.num("threads", 0);
    o.follow_reparse = a.has("follow-reparse");
    o.include_meta = a.has("include-meta");
    o.dedupe_hardlinks = !a.has("no-dedupe");
    for (const auto& e : a.all("exclude")) o.excludes.push_back(e);
    o.exclude_query = a.get("exclude-query");
    for (const std::string& csv : a.all("only-ext")) parse_ext_list(csv, o.include_only.exts);
    o.include_only.newer_days = age_days(a.get("only-newer"));
    o.include_only.newer_created_days = age_days(a.get("only-created"));
    o.include_only.owner = a.get("only-owner");
    o.include_only.archive_bit = a.has("only-archive-bit");
    if (o.engine != "auto" && o.engine != "mft" && o.engine != "walk") {
        fprintf(stderr, "error: engine: expected auto, mft or walk (got '%s')\n", o.engine.c_str());
        return 2;
    }
    // Machine policy overrides the per-command options.
    if (pol.has_engine) o.engine = pol.engine;
    if (pol.has_threads) o.threads = (int)pol.threads;
    if (pol.has_excludes) o.excludes = pol.excludes;
    if (pol.has_only_ext) {
        o.include_only.exts.clear();
        parse_ext_list(pol.only_ext, o.include_only.exts);
    }
    if (pol.has_only_newer) o.include_only.newer_days = age_days(pol.only_newer);
    if (pol.has_only_owner) o.include_only.owner = pol.only_owner;
    if (pol.has_only_archive_bit) o.include_only.archive_bit = pol.only_archive_bit;
    if (pol.has_max_depth) o.max_depth = (int)pol.max_depth;

    int prio = THREAD_PRIORITY_NORMAL;
    std::string err;
    if (a.has("priority")) {
        prio = targets_priority(a.get("priority"), err);
        if (!err.empty()) {
            fprintf(stderr, "error: --priority %s: %s (expected idle|lowest|normal|above|highest)\n",
                    a.get("priority").c_str(), err.c_str());
            return 2;
        }
    }
    if (pol.has_priority) {
        prio = targets_priority(pol.priority, err);
        if (!err.empty()) {
            fprintf(stderr, "error: policy priority '%s': %s (expected idle|lowest|normal|above|highest)\n",
                    pol.priority.c_str(), err.c_str());
            return 2;
        }
    }
    ScanPriority sp(prio);

    std::vector<PathScanItem> items;
    size_t refused = 0;
    if (!json) {
        printf("Scanning %d path(s) from %s individually  [engine %s, %d threads]\n",
               (int)lines.size(), file.c_str(), o.engine.c_str(),
               effective_scan_threads(o.threads));
        fflush(stdout);
    }
    paths_file_scan(lines, o, items, refused);
    for (const PathScanItem& it : items) {
        if (it.ok) {
            if (!json) {
                printf("%s  %s files, %s folders, %s logical, %s on disk  (%s)\n",
                       (it.resolved.empty() ? it.path : it.resolved).c_str(),
                       std::to_string(it.files).c_str(), std::to_string(it.dirs).c_str(),
                       human_bytes(it.size).c_str(), human_bytes(it.alloc).c_str(),
                       it.engine_used.c_str());
                if (it.read_errors)
                    printf("  %llu entries could not be read (access denied or vanished)\n",
                           (unsigned long long)it.read_errors);
                if (it.denied_opens)
                    printf("  Directory opens denied by Windows (error 5): %llu\n",
                           (unsigned long long)it.denied_opens);
                for (const std::string& w : it.warnings)
                    fprintf(stderr, "warning: %s\n", w.c_str());
                fflush(stdout);
            }
        } else {
            fprintf(stderr, "error: %s: %s\n", it.path.c_str(), it.error.c_str());
        }
    }
    if (!json) {
        printf("%d path(s) scanned, %d refused\n",
               (int)(items.size() - refused), (int)refused);
    }
    if (json) {
        Json j;
        j.obj();
        j.key("paths_file").v(file);
        j.key("paths").arr();
        for (const PathScanItem& it : items) {
            j.obj();
            j.key("path").v(it.resolved.empty() ? it.path : it.resolved);
            j.key("ok").v(it.ok);
            j.key("denied_opens").v((unsigned long long)it.denied_opens);
            if (!it.ok) j.key("error").v(it.error);
            if (it.ok) {
                j.key("engine").v(it.engine_used);
                j.key("elapsed_s").v(it.elapsed_s, 3);
                j.key("files").v((unsigned long long)it.files);
                j.key("dirs").v((unsigned long long)it.dirs);
                j.key("size").v((unsigned long long)it.size);
                j.key("alloc").v((unsigned long long)it.alloc);
                if (it.read_errors)
                    j.key("read_errors").v((unsigned long long)it.read_errors);
                if (!it.warnings.empty()) {
                    j.key("warnings").arr();
                    for (const std::string& w : it.warnings) j.v(w);
                    j.end_arr();
                }
            }
            j.end_obj();
        }
        j.end_arr();
        j.key("scanned").v((unsigned long long)(items.size() - refused));
        j.key("refused").v((unsigned long long)refused);
        j.end_obj();
        const std::string ofile = a.get("json");
        if (!ofile.empty()) {
            FILE* of = fopen(ofile.c_str(), "wb");
            if (!of) {
                fprintf(stderr, "error: cannot write %s\n", ofile.c_str());
                return 1;
            }
            fwrite(j.out.data(), 1, j.out.size(), of);
            fclose(of);
            if (!a.has("quiet")) printf("Wrote %s (%zu bytes)\n", ofile.c_str(), j.out.size());
        } else {
            printf("%s\n", j.out.c_str());
        }
    }
    return refused ? 1 : 0;
}

// A machine-policy refusal is an exit-2 condition in EVERY command, like a
// malformed policy file: 2 = "configuration refused", 1 = "the run failed".
// du/top/dupes/find used to return 1 for policy errors.
int scan_fail_code(const std::string& err) {
    if (err.rfind("policy ", 0) == 0 || err.rfind("VSS ", 0) == 0 ||
        err.rfind("engine:", 0) == 0 || err.rfind("--engine ", 0) == 0) return 2;
    return 1;
}

std::unique_ptr<VssScan> g_vss_scan;

const char* const kVssGone =
    "Windows deleted the snapshot before Volundex had finished reading it (its storage area may "
    "be full); results would be incomplete";

// Ends the snapshot and returns the command's exit code, which becomes 1 when
// the snapshot disappeared while the command was still reading from it.
int finish_vss_scan(int rc) {
    if (!g_vss_scan) return rc;
    const std::unique_ptr<VssScan> v = std::move(g_vss_scan);
    scan_source_clear();
    const bool gone = !vss_alive(v->shadow);
    if (gone && rc != 1) {
        fprintf(stderr, "error: VSS snapshot: %s\n", kVssGone);
        rc = 1;
    }
    if (v->keep) {
        v->session.keep();
        if (!v->quiet && !gone)
            printf("VSS   snapshot kept: %s device %s (delete it, elevated, with `%s`)\n",
                   v->shadow.id.c_str(), v->shadow.device.c_str(),
                   vss_delete_command(v->shadow.id).c_str());
        return rc;
    }
    std::string derr;
    if (!v->session.remove(derr))
        fprintf(stderr, "warning: VSS snapshot cleanup failed for %s: %s - delete it, elevated, with `%s`\n",
                v->shadow.id.c_str(), derr.c_str(), vss_delete_command(v->shadow.id).c_str());
    else if (!v->quiet && !gone)
        printf("VSS   snapshot %s deleted\n", v->shadow.id.c_str());
    return rc;
}

// "VSS snapshot {id} taken ..." for the report, "" for a scan of the live volume.
std::string vss_source_note() {
    return g_vss_scan ? "VSS snapshot " + g_vss_scan->shadow.id + " taken " +
                            g_vss_scan->shadow.creation + " UTC"
                      : std::string();
}

// What --vss-create cannot be combined with. An option that silently has no
// effect would scan the live volume while the user believes otherwise.
bool vss_options_refused(const Args& a, const std::string& cmd, std::string& why) {
    if (!a.has("vss-create") && !a.has("vss-keep")) return false;
    static const char* const kCommands[] = {"scan", "du", "top", "find", "dupes", "unique", "snapshot"};
    bool known = false;
    for (const char* c : kCommands) known = known || cmd == c;
    if (!known) {
        why = "VSS snapshot: --vss-create works with scan, du, top, find, dupes, unique and snapshot, not with " + cmd;
        return true;
    }
    if (!a.has("vss-create")) {
        why = "VSS snapshot: --vss-keep requires --vss-create";
        return true;
    }
    for (const char* o : {"paths-file", "print-only"})
        if (a.has(o)) {
            why = std::string("VSS snapshot: --vss-create cannot be combined with --") + o;
            return true;
        }
    return false;
}

// The position in the change journal, taken BEFORE the scan starts: a file that
// changes while the scan runs is then read again by `volundex refresh`, instead of
// staying wrong until the next full scan.
static UsnCheckpoint g_journal_start;
static std::string   g_journal_why;
static void journal_start(const std::vector<std::wstring>& paths, const ScanOptions& o) {
    g_journal_start = UsnCheckpoint{};
    std::wstring p = paths.size() == 1 ? paths[0] : std::wstring();
    if (p.compare(0, 4, L"\\\\.\\") == 0 || p.compare(0, 4, L"\\\\?\\") == 0) p.erase(0, 4);
    while (p.size() > 2 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    if (p.size() != 2 || p[1] != L':') {
        g_journal_why = "the journal belongs to a whole drive, such as C:\\, and this scan is not of one";
        return;
    }
    if (!o.excludes.empty() || !o.exclude_query.empty() || o.include_only.any() || o.max_depth != 0 ||
        o.follow_reparse || !o.dedupe_hardlinks) {
        g_journal_why = "the journal reports every change on the drive, and this scan leaves something out";
        return;
    }
    if (!policy_process_elevated()) {
        g_journal_why = "reading the change journal needs an administrator";
        return;
    }
    UsnJournalInfo info;
    uint32_t serial = 0;
    if (!usn_query(L"\\\\.\\" + p, info, serial, g_journal_why)) return;
    g_journal_start.journal_id = info.journal_id;
    g_journal_start.next_usn = info.next_usn;
    g_journal_start.volume_serial = serial;
}

bool do_scan(const Args& a, Tree& tree, ScanResult& out, ScanStats& st, std::string& err,
             std::vector<RootTotal>* per_root,
             const ScanProfile* prof) {
    // Every scan path honours the machine policy floor. cmd_scan already
    // loaded it (and returned exit 2 on a malformed file); other scan commands
    // reach here directly, so load and validate here too.
    PolicySettings pol;
    {
        std::string perr;
        if (!policy_load(pol, perr)) { err = perr; return false; }
        std::string cerr;
        if (policy_cli_conflict(a, pol, cerr)) { err = cerr; return false; }
    }
    ScanOptions o;
    // Profile first, CLI over it: a field the user typed on the command line
    // wins; everything the user left out comes from the profile (or from the
    // historical defaults when the profile is silent too). Policy overrides
    // both below.
    o.engine = a.has("engine") ? a.get("engine")
                               : (prof && !prof->engine.empty() ? prof->engine : std::string("auto"));
    o.threads = (int)a.num("threads", prof && !a.has("threads") ? prof->threads : 0);
    o.follow_reparse = a.has("follow-reparse") || (prof && prof->follow_reparse);
    o.include_meta = a.has("include-meta") || (prof && prof->include_meta);
    o.dedupe_hardlinks = !a.has("no-dedupe") && !(prof && prof->no_dedupe);
    if (a.has("exclude"))
        for (auto& e : a.all("exclude")) o.excludes.push_back(e);
    else if (prof)
        for (auto& e : prof->excludes) o.excludes.push_back(e);
    o.exclude_query = a.get("exclude-query");
    if (a.has("use-excludes")) {
        std::vector<std::string> rules;
        std::string xerr;
        if (!excludes_load_active(rules, xerr)) {
            err = "global excludes: " + xerr;
            return false;
        }
        o.exclude_query = excludes_combined(o.exclude_query, rules);
    }

    // Include-only filters fill the same struct the API builds from a request
    // body, so a CLI flag, a JSON key and a profile field cannot drift into
    // different meanings.
    if (a.has("only-ext")) {
        for (const std::string& csv : a.all("only-ext")) parse_ext_list(csv, o.include_only.exts);
    } else if (prof && !prof->only_ext.empty()) {
        parse_ext_list(prof->only_ext, o.include_only.exts);
    }
    const std::string newer = a.has("only-newer") ? a.get("only-newer")
                                                  : (prof ? prof->only_newer : std::string());
    o.include_only.newer_days = age_days(newer);
    o.include_only.newer_created_days = age_days(a.get("only-created"));
    o.include_only.owner = a.has("only-owner") ? a.get("only-owner")
                                               : (prof ? prof->only_owner : std::string());
    o.include_only.archive_bit = a.has("only-archive-bit") ||
                                 (prof && prof->only_archive_bit);
    if (o.engine != "auto" && o.engine != "mft" && o.engine != "walk") {
        // An unknown engine name is a usage error, not "auto":
        // `du --engine bogus` used to scan anyway and print engine auto.
        err = "engine: expected auto, mft or walk (got '" + o.engine + "')";
        return false;
    }
    // --vhd: scan a VHD/VHDX disk image through the read-only reader instead of
    // a volume handle. Detection/refusal happens inside the engine (vhd.cpp).
    if (a.has("vhd")) o.engine = "vhd";

    // Machine policy is the ceiling over CLI flags and profiles alike. A
    // conflicting CLI flag was refused above; the policy values are applied
    // last so nothing can weaken an admin's exclusions, filters or limits.
    if (pol.has_engine && !a.has("vhd")) o.engine = pol.engine;
    if (pol.has_threads) o.threads = (int)pol.threads;
    if (pol.has_excludes) o.excludes = pol.excludes;
    if (pol.has_only_ext) {
        o.include_only.exts.clear();
        parse_ext_list(pol.only_ext, o.include_only.exts);
    }
    if (pol.has_only_newer) o.include_only.newer_days = age_days(pol.only_newer);
    if (pol.has_only_owner) o.include_only.owner = pol.only_owner;
    if (pol.has_only_archive_bit) o.include_only.archive_bit = pol.only_archive_bit;
    if (pol.has_max_depth) o.max_depth = (int)pol.max_depth;

    std::vector<std::wstring> paths;
    if (!collect_targets(a, paths, err, prof ? &prof->targets : nullptr)) return false;

    // --vss-create: snapshot the target's volume first and read every file from
    // that snapshot. Paths stay the normal ones everywhere the user sees or
    // matches them; scanned_file() maps them onto the shadow device when a file
    // is opened. Needs elevation; vss_create() refuses unelevated with a message
    // containing "requires administrator privileges" (and scan_fail_code turns
    // that into exit 2). finish_vss_scan() ends the snapshot.
    if (a.has("vss-keep") && !a.has("vss-create")) {
        err = "VSS snapshot: --vss-keep requires --vss-create";
        return false;
    }
    if (a.has("vss-create")) {
        if (o.engine == "mft" || o.engine == "vhd") {
            err = "VSS snapshot: the " + o.engine +
                  " engine cannot scan a shadow device path; drop --engine";
            return false;
        }
        if (paths.size() != 1) {
            err = "VSS snapshot: --vss-create scans one local volume path at a time (got " +
                  std::to_string(paths.size()) + "); scan each volume separately";
            return false;
        }
        if (o.follow_reparse) {
            // A link inside the snapshot still points at the live volume.
            err = "VSS snapshot: --follow-reparse leaves the snapshot through every link; "
                  "drop one of the two options";
            return false;
        }
        std::string target_utf8 = wide_to_utf8(paths[0]);
        if (paths[0].size() >= 2 && paths[0][0] == L'\\' && paths[0][1] == L'\\') {
            err = "VSS snapshot: creating a shadow copy works on a local volume only; "
                  "UNC/network targets are refused";
            return false;
        }
        std::string verr, real;
        if (!vss_resolve_target(target_utf8, real, verr)) {
            err = "VSS snapshot: " + verr;
            return false;
        }
        if (_stricmp(real.c_str(), target_utf8.c_str()) != 0) {
            if (!a.has("quiet"))
                printf("VSS   %s leads to %s; that is what is scanned\n", target_utf8.c_str(), real.c_str());
            target_utf8 = real;
            paths[0] = utf8_to_wide(real);
        }
        const std::string letter = vss_volume_letter(target_utf8);
        if (letter.empty()) {
            err = "VSS snapshot: --vss-create needs a local path with a drive letter "
                  "(got " + target_utf8 + ")";
            return false;
        }
        auto scan = std::make_unique<VssScan>();
        scan->keep = a.has("vss-keep");
        scan->quiet = a.has("quiet");
        if (!vss_create(letter, scan->keep, scan->session, scan->shadow, verr)) {
            err = "VSS snapshot: " + verr;
            return false;
        }
        g_vss_scan = std::move(scan);
        const ShadowCopy& shadow = g_vss_scan->shadow;
        // A kept snapshot takes disk space until someone deletes it. Say so now
        // and on stderr, also with --quiet or --json and before the scan can be
        // interrupted.
        if (g_vss_scan->keep)
            fprintf(stderr, "VSS snapshot %s stays after this command; delete it, elevated, with `%s`\n",
                    shadow.id.c_str(), vss_delete_command(shadow.id).c_str());
        std::wstring mapped;
        if (!vss_map_to_shadow(target_utf8, shadow, mapped, verr)) {
            err = "VSS snapshot: " + verr;
            return false;
        }
        scan_source_redirect(utf8_to_wide(letter), utf8_to_wide(shadow.device));
        o.engine = "walk";   // the MFT engine reads the live volume
        if (!a.has("quiet")) {
            printf("VSS   snapshot %s created (%s) and mapped to %s\n", shadow.id.c_str(),
                   shadow.creation.c_str(), wide_to_utf8(mapped).c_str());
        }
    }

    if (!a.has("quiet")) {
        if (paths.size() == 1) {
            printf("Scanning %s  [engine %s, %d threads]\n", wide_to_utf8(paths[0]).c_str(),
                   o.engine.c_str(), effective_scan_threads(o.threads));
        } else {
            printf("Scanning %d paths:", (int)paths.size());
            for (const auto& p : paths) printf(" %s", wide_to_utf8(p).c_str());
            printf("  [engine %s, %d threads]\n", o.engine.c_str(),
                   effective_scan_threads(o.threads));
        }
        // --vhd: say what the image is and which partition offset the scan
        // used, before the boot sector can invalidate any of it. Only when the
        // image engine was actually asked for - probing every ordinary path
        // made a plain directory walk print "VHD ... cannot open the file"
        // before the scan it was about to do.
        if (o.engine == "vhd") for (const auto& p : paths) {
            vhd::Info info;
            std::string verr;
            if (vhd::probe(p, info, verr))
                printf("VHD   %s: virtual %s, %llu allocated data block(s) of %s, "
                       "%s partition at guest offset %llu (%s bytes)\n",
                       info.kind_name.c_str(), human_bytes(info.virtual_size).c_str(),
                       (unsigned long long)info.block_count,
                       human_bytes(info.block_size).c_str(),
                       info.ntfs_partition ? "NTFS" : "(no NTFS boot sector found)",
                       (unsigned long long)info.partition_offset,
                       human_bytes(info.partition_size).c_str());
            else
                printf("VHD   %s: %s\n", wide_to_utf8(p).c_str(), verr.c_str());
        }
        fflush(stdout);
    }

    int prio = THREAD_PRIORITY_NORMAL;
    if (a.has("priority")) {
        prio = targets_priority(a.get("priority"), err);
        if (!err.empty()) {
            err = "--priority " + a.get("priority") + ": " + err +
                  " (expected idle|lowest|normal|above|highest)";
            return false;
        }
    } else if (prof && !prof->priority.empty()) {
        // Already validated with the profile, but the check is cheap and the
        // same path serves a value overridden on the command line.
        prio = targets_priority(prof->priority, err);
        if (!err.empty()) {
            err = "profile priority '" + prof->priority + "': " + err +
                  " (expected idle|lowest|normal|above|highest)";
            return false;
        }
    }
    if (pol.has_priority) {
        prio = targets_priority(pol.priority, err);
        if (!err.empty()) {
            err = "policy priority '" + pol.priority + "': " + err +
                  " (expected idle|lowest|normal|above|highest)";
            return false;
        }
    }
    ScanPriority sp(prio);

    if (a.has("usn")) journal_start(paths, o);
    auto t0 = GetTickCount64();
    bool ok = scan_targets(paths, o, tree, st, out, per_root, nullptr);
    double el = (GetTickCount64() - t0) / 1000.0;
    if (ok && g_vss_scan && !vss_alive(g_vss_scan->shadow)) {
        err = std::string("VSS snapshot: ") + kVssGone;
        return false;
    }
    if (!ok) { err = out.error; return false; }
    if (out.denied_opens && a.has("quiet"))
        fprintf(stderr, "warning: Directory opens denied by Windows (error 5): %llu\n",
                (unsigned long long)out.denied_opens);
    if (!a.has("quiet")) {
        printf("Done in %.2fs  %s files, %s folders, %s logical, %s on disk  (%s)\n",
               el > 0 ? el : out.elapsed_s,
               std::to_string(out.files).c_str(), std::to_string(out.dirs).c_str(),
               human_bytes(out.bytes).c_str(), human_bytes(out.alloc).c_str(),
               out.engine_used.c_str());
        if (out.errors) printf("  %llu entries could not be read (access denied or vanished)\n",
                              (unsigned long long)out.errors);
        if (const auto denied = out.denied_opens)
            printf("  Directory opens denied by Windows (error 5): %llu\n", (unsigned long long)denied);
        // A truncated tree or a refusal inside an archive is a warning the
        // user must see even when the scan "succeeded"; silence is the bug
        // hostile input can trigger.
        {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (out.depth_capped && !st.depth_note.empty())
                fprintf(stderr, "warning: %s\n", st.depth_note.c_str());
        }
        for (const std::string& w : out.warnings)
            fprintf(stderr, "warning: %s\n", w.c_str());
        // st, not out: the hardlink counters are accumulated by the walker's
        // ScanStats and never copied into ScanResult.
        if (st.links)
            printf("  %llu extra hardlink name(s) not counted twice (%s reclaimed from the total)\n",
                   (unsigned long long)st.links.load(), human_bytes(st.link_saved.load()).c_str());
        // Compression ratio reporting: a summary line when the
        // tree carries NTFS-compressed or sparse files; derived from the
        // logical/allocated pair both engines already capture.
        {
            const std::string cline = compression_summary_line(compression_summary(tree));
            if (!cline.empty()) printf("%s\n", cline.c_str());
        }
    }
    return true;
}

// What the user actually typed on the command line, as profile overrides:
// only these beat the profile; a flag that was not given leaves the profile
// field in force. Per-format export flags (--json/--csv/...) and --format both
// count as an export format override.
ProfileOverrides overrides_from_args(const Args& a) {
    ProfileOverrides ov;
    if (a.has("engine")) { ov.has_engine = true; ov.engine = a.get("engine"); }
    if (a.has("threads")) { ov.has_threads = true; ov.threads = a.num("threads", 0); }
    if (a.has("priority")) { ov.has_priority = true; ov.priority = a.get("priority"); }
    if (a.has("exclude")) { ov.has_excludes = true; ov.excludes = a.all("exclude"); }
    if (a.has("only-ext")) { ov.has_only_ext = true; ov.only_ext = a.get("only-ext"); }
    if (a.has("only-newer")) { ov.has_only_newer = true; ov.only_newer = a.get("only-newer"); }
    if (a.has("only-owner")) { ov.has_only_owner = true; ov.only_owner = a.get("only-owner"); }
    if (a.has("only-archive-bit")) { ov.has_only_archive_bit = true; ov.only_archive_bit = true; }
    if (a.has("include-meta")) { ov.has_include_meta = true; ov.include_meta = true; }
    if (a.has("follow-reparse")) { ov.has_follow_reparse = true; ov.follow_reparse = true; }
    if (a.has("no-dedupe")) { ov.has_no_dedupe = true; ov.no_dedupe = true; }
    for (const char* f : {"json", "csv", "html", "pdf", "xlsx", "xml"}) {
        if (!a.has(f)) continue;
        ov.has_format = true;
        ov.format = f;
        // The file named with the flag is where this export goes. Without it a
        // settings file that has no export block was refused for a missing
        // "out" although the command line had just given one.
        if (!a.get(f).empty()) { ov.has_out = true; ov.out = a.get(f); }
        break;
    }
    if (a.has("format")) { ov.has_format = true; ov.format = a.get("format"); }
    if (a.has("out")) { ov.has_out = true; ov.out = a.get("out"); }
    if (a.has("columns")) { ov.has_columns = true; ov.columns = a.get("columns"); }
    if (a.has("depth")) { ov.has_depth = true; ov.depth = a.num("depth", 0); }
    if (a.has("min-size")) { ov.has_min_size = true; ov.min_size = a.get("min-size"); }
    if (a.has("elements")) { ov.has_elements = true; ov.elements = a.get("elements"); }
    return ov;
}

int cmd_scan(const Args& a) {
    // Machine policy is loaded before any work: a malformed policy is a hard
    // error (exit 2) naming the file, key and byte offset - fail closed.
    PolicySettings pol;
    {
        std::string perr;
        if (!policy_load(pol, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 2;
        }
    }
    if (a.has("print-only")) return scan_print_only(a);
    // --paths-file: one independent scan per line, per-path verdicts and a
    // non-zero exit when any path was refused. It replaces the targets, so it
    // is routed before --profile/--settings are consulted.
    if (a.has("paths-file")) return cmd_scan_paths(a);
    ScanProfile prof;
    bool have_profile = false;
    std::string eff_log_level;
    auto policy_cli_refused = [&]() -> bool {
        std::string cerr;
        if (policy_cli_conflict(a, pol, cerr)) {
            fprintf(stderr, "error: %s\n", cerr.c_str());
            return true;
        }
        return false;
    };
    // --settings carries the same scan fields plus fleet extras (event-log sink,
    // log level, schedule). It is consulted only when --profile is absent, so
    // the more specific flag always wins. Policy sits above both: --settings may
    // override USER settings, never a policy key.
    if (!a.has("profile") && a.has("settings")) {
        const std::string file = a.get("settings");
        RunSettings rs;
        std::string serr;
        if (!runsettings_parse_file(file, rs, serr) || !runsettings_check(rs, serr)) {
            fprintf(stderr, "error: settings %s: %s\n", file.c_str(), serr.c_str());
            return 2;
        }
        std::string conf;
        if (policy_settings_conflict(rs, pol, conf)) {
            fprintf(stderr, "error: --settings %s: %s\n", file.c_str(), conf.c_str());
            return 2;
        }
        if (policy_cli_refused()) return 2;
        PolicyEffective eff;
        policy_resolve(rs, pol, eff);
        prof = eff.values.profile;
        have_profile = true;
        g_eventlog_on = eff.values.eventlog;
        eff_log_level = eff.values.log_level;
        if (g_eventlog_on) eventlog_open("Volundex");
        profile_apply_overrides(prof, overrides_from_args(a));
        apply_policy_profile(pol, prof);   // the policy floor is reapplied last
        std::string perr;
        if (!profile_check_for_scan(prof, perr)) {
            fprintf(stderr, "error: settings %s (after command-line overrides): %s\n",
                    file.c_str(), perr.c_str());
            return 2;
        }
    } else if (a.has("profile")) {
        const std::string file = a.get("profile");
        if (file.empty()) {
            fprintf(stderr, "error: --profile needs the path of a JSON profile file\n");
            return 2;
        }
        FILE* f = fopen(file.c_str(), "rb");
        if (!f) {
            fprintf(stderr, "error: cannot read profile %s\n", file.c_str());
            return 2;
        }
        std::string bytes;
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
        fclose(f);
        std::string perr;
        if (!profile_parse(bytes, prof, perr)) {
            fprintf(stderr, "error: profile %s: %s\n", file.c_str(), perr.c_str());
            return 2;
        }
        if (policy_cli_refused()) return 2;
        // The command line is the last word over a user profile, and policy is
        // the last word over both: explicit flags win, then policy is applied.
        profile_apply_overrides(prof, overrides_from_args(a));
        apply_policy_profile(pol, prof);
        if (!profile_check(prof, perr)) {
            fprintf(stderr, "error: profile %s (after command-line overrides): %s\n",
                    file.c_str(), perr.c_str());
            return 2;
        }
        have_profile = true;
        if (pol.has_eventlog) {
            g_eventlog_on = pol.eventlog;
            if (g_eventlog_on) eventlog_open("Volundex");
        }
        if (!a.has("quiet")) printf("Profile: %s\n", file.c_str());
    } else {
        // No --profile, no --settings: the active settings file that
        // `volundex settings import --apply` wrote (if any) is applied at start.
        // Policy then overrides the user
        // store silently (the store is not an explicit override attempt).
        std::string store, serr;
        RunSettings rs;
        bool have_user = false;
        if (runsettings_store_path(store, serr)) {
            if (FILE* probe = fopen(store.c_str(), "rb")) {
                fclose(probe);
                if (!runsettings_parse_file(store, rs, serr) || !runsettings_check(rs, serr)) {
                    fprintf(stderr, "error: settings %s: %s\n", store.c_str(), serr.c_str());
                    fprintf(stderr,
                            "       volundex settings reset removes the file and puts the "
                            "defaults back in force\n");
                    return 2;
                }
                have_user = true;
            }
        }
        if (policy_cli_refused()) return 2;
        PolicyEffective eff;
        policy_resolve(rs, pol, eff);
        if (have_user || pol.any()) {
            prof = eff.values.profile;
            have_profile = true;
            g_eventlog_on = eff.values.eventlog;
            eff_log_level = eff.values.log_level;
            if (g_eventlog_on) eventlog_open("Volundex");
            profile_apply_overrides(prof, overrides_from_args(a));
            apply_policy_profile(pol, prof);
            if (!profile_check_for_scan(prof, serr)) {
                const std::string src = have_user ? store : std::string("policy");
                fprintf(stderr, "error: settings %s (after command-line overrides): %s\n",
                        src.c_str(), serr.c_str());
                return 2;
            }
            if (have_user && !a.has("quiet")) printf("Settings: %s\n", store.c_str());
        }
    }
    // log-level: CLI flag wins over the settings file; an unset/blank value is
    // the quiet-by-default warn level. --eventlog is a boolean switch; both
    // apply to scan exactly as they do to serve.
    {
        std::string lvl = eff_log_level;
        if (a.has("log-level")) lvl = a.get("log-level");
        LogLevel lg = LogLevel::Warn;
        if (!lvl.empty()) {
            std::string lerr;
            if (!log_level_from_string(lvl, lg, lerr)) {
                fprintf(stderr, "error: %slog-level: %s\n",
                        a.has("log-level") ? "--" : "settings ", lerr.c_str());
                return 2;
            }
        }
        log_set_level(lg);
        if (a.has("eventlog") && !pol.has_eventlog) {
            std::string v;
            for (char c : a.get("eventlog")) v.push_back((char)tolower((unsigned char)c));
            const bool on = !(v == "0" || v == "false" || v == "no" || v == "off");
            g_eventlog_on = on;
            if (on) eventlog_open("Volundex");
        }
    }
    log_debug(std::string("scan: log-level=") + log_level_name(log_get_level()) +
              " eventlog=" + (g_eventlog_on ? "on" : "off"));
    log_info("scan: starting " +
             (a.path.empty() ? std::string("(configured targets)") : wide_to_utf8(a.path)));

    Tree tree;
    ScanResult res;
    ScanStats st;
    std::vector<RootTotal> per_root;
    std::string err;
    if (!do_scan(a, tree, res, st, err, &per_root, have_profile ? &prof : nullptr)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        // A scheduled run has no console to read: when the settings file asked
        // for it, the failure must also land in the Windows Event Log.
        if (g_eventlog_on) {
            eventlog_write(EventLevel::Error, kEventScanFailed, "scan failed: " + err);
            eventlog_close();
        }
        return scan_fail_code(err);
    }
    log_info("scan: done engine=" + res.engine_used +
             " files=" + std::to_string(res.files) + " dirs=" + std::to_string(res.dirs) +
             " bytes=" + std::to_string(res.bytes) +
             " elapsed_s=" + std::to_string(res.elapsed_s));
    ReportMeta m;
    m.root = tree.path_of(tree.root);
    m.engine = res.engine_used;
    m.elapsed_s = res.elapsed_s;
    m.scanned_unix = (int64_t)time(nullptr);
    wchar_t host[256] = {0};
    DWORD hn = 256;
    GetComputerNameW(host, &hn);
    m.host = wide_to_utf8(host);
    // The reports carry what the summary line printed: the refused tally and
    // the depth-cap flag travel with the data, so a --json consumer can tell
    // an honest report from a truncated one. The depth note lives in the
    // stats (the walker wrote it), not in res.warnings, so it is attached
    // here for the reports.
    m.warnings = res.warnings;
    if (res.depth_capped) {
        std::lock_guard<std::mutex> g(st.err_mu);
        if (!st.depth_note.empty()) m.warnings.push_back(st.depth_note);
    }
    m.refused_entries = res.refused;
    m.denied_opens = res.denied_opens;
    m.depth_capped = res.depth_capped;
    m.source = vss_source_note();

    // One table for every export format: a new writer is a one-line addition and
    // the CLI and the HTTP API can never drift apart in which formats exist.
    struct Export {
        const char* flag;
        const char* label;
        std::string (*fn)(const Tree&, const ReportMeta&, const ReportOptions&);
    };
    const Export exports[] = {
        {"json", "JSON ", report_json}, {"csv", "CSV  ", report_csv},
        {"html", "HTML ", report_html}, {"pdf", "PDF  ", report_pdf},
        {"xlsx", "XLSX ", report_xlsx}, {"xml", "XML  ", report_xml},
        {"text", "TEXT ", [](const Tree& t, const ReportMeta& m, const ReportOptions& o) {
             return report_text(t, m, o);
         }},
    };

    // Row selection for the writers: profile export fields, CLI flags over
    // them, and the historical defaults when neither says anything (the
    // default ReportOptions is exactly what Volundex always emitted).
    ReportOptions ro;
    if (have_profile || a.has("columns") || a.has("depth") || a.has("min-size") ||
        a.has("elements")) {
        const std::string cols = a.has("columns") ? a.get("columns") : prof.exp.columns;
        const long long d = a.has("depth") ? a.num("depth", 0) : prof.exp.depth;
        const std::string ds = d > 0 ? std::to_string(d) : std::string();
        const std::string mins = a.has("min-size") ? a.get("min-size") : prof.exp.min_size;
        const std::string elems = a.has("elements") ? a.get("elements") : prof.exp.elements;
        std::string oerr;
        if (!report_options_from_params(cols, ds, mins, elems, false, ro, oerr)) {
            fprintf(stderr, "error: %s\n", oerr.c_str());
            return 2;
        }
    }

    // Comparison against a saved scan (scheduler row 209; also usable directly):
    // --compare FILE loads the baseline (.volundex, XML or SQLite export) and
    // feeds Growth/%Growth. When no columns were selected the default compare
    // shape includes both growth columns so configured exports show differences.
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
            return 2;
        }
        auto bm = std::make_shared<std::unordered_map<std::string, uint64_t>>();
        bm->reserve(base.nodes.size() * 2 + 8);
        for (uint32_t bi = 0; bi < base.nodes.size(); ++bi)
            (*bm)[base.path_of(bi)] = base.nodes[bi].size;
        ro.baseline = bm;
        if (ro.columns.empty()) {
            std::string cerr;
            if (!report_set_columns("path,size,alloc,files,dirs,mtime,growth,pctgrowth", ro, cerr)) {
                fprintf(stderr, "error: %s\n", cerr.c_str());
                return 2;
            }
        }
    }
    bool wants_growth = false;
    for (const std::string& c : ro.columns) {
        std::string lo;
        for (char ch : c) lo.push_back((char)tolower((unsigned char)ch));
        if (lo == "growth" || lo == "pctgrowth") wants_growth = true;
    }
    if (wants_growth && !ro.baseline) {
        fprintf(stderr,
                "error: --columns growth/pctgrowth needs --compare FILE (an earlier "
                ".volundex, .xml or .sqlite export of the same tree)\n");
        return 2;
    }

    // Legacy per-format flags keep writing every format they name. The profile
    // export block (or --format/--out) adds one more write unless the command
    // line already chose that format - the command line wins.
    std::vector<std::pair<size_t, std::string>> writes;   // index into exports, path
    for (size_t i = 0; i < sizeof exports / sizeof exports[0]; ++i) {
        if (!a.has(exports[i].flag)) continue;
        std::string p = a.get(exports[i].flag);
        // `--json` with no path must behave the same with or without a
        // settings export block: a bare --json needs an explicit output path.
        // Never borrow export.out across a CLI format flag.
        if (p.empty() && have_profile && prof.exp.format == exports[i].flag &&
            std::string(exports[i].flag) != "json")
            p = prof.exp.out;
        writes.emplace_back(i, p);
    }
    std::string fmt, fpath;
    if (a.has("format")) {
        fmt = a.get("format");
        fpath = a.get("out");
    } else if (have_profile && !prof.exp.format.empty()) {
        fmt = prof.exp.format;
        fpath = a.has("out") ? a.get("out") : prof.exp.out;
    }
    if (!fmt.empty()) {
        size_t idx = sizeof exports / sizeof exports[0];
        for (size_t i = 0; i < sizeof exports / sizeof exports[0]; ++i)
            if (fmt == exports[i].flag) { idx = i; break; }
        if (idx == sizeof exports / sizeof exports[0]) {
            fprintf(stderr, "error: unknown export format '%s' (expected", fmt.c_str());
            for (const auto& e : exports) fprintf(stderr, " %s", e.flag);
            fprintf(stderr, ")\n");
            return 2;
        }
        bool covered = false;
        for (const auto& w : writes)
            if (w.first == idx) covered = true;
        if (!covered) writes.emplace_back(idx, fpath);
    }
    for (const auto& w : writes) {
        const Export& e = exports[w.first];
        const std::string& p = w.second;
        if (p.empty()) {
            fprintf(stderr,
                    "error: the %s export needs an output path (give the file after the flag, "
                    "--out FILE, or the export block's \"out\")\n", e.flag);
            return 2;
        }
        FILE* f = fopen(p.c_str(), "wb");
        if (!f) { fprintf(stderr, "error: cannot write %s\n", p.c_str()); return 1; }
        std::string s = e.fn(tree, m, ro);
        if (std::string(e.flag) == "text" && (a.has("separator") || a.has("no-headers"))) {
            TextOptions to;
            std::string terr;
            if (!text_options_from_args(a, to, terr)) {
                fclose(f);
                fprintf(stderr, "error: %s\n", terr.c_str());
                return 2;
            }
            s = report_text(tree, m, ro, to);
        }
        fwrite(s.data(), 1, s.size(), f);
        fclose(f);
        if (!a.has("quiet")) printf("%s %s\n", e.label, p.c_str());
    }
    if (a.has("snapshot")) {
        std::string p = a.get("snapshot");
        std::string serr;
        // --usn also saves the position in the change journal, for `volundex refresh`.
        UsnCheckpoint cp;
        if (a.has("usn")) {
            cp = g_journal_start;
            if (!cp.has())
                fprintf(stderr, "warning: --usn: %s. The saved scan is complete, but "
                                "`volundex refresh` cannot update it.\n", g_journal_why.c_str());
            else if (!a.has("quiet"))
                printf("USN   position in the change journal saved (journal %llu, usn %llu)\n",
                       (unsigned long long)cp.journal_id, (unsigned long long)cp.next_usn);
        }
        SnapshotProvenance prov;
        prov.refused_entries = m.refused_entries;
        prov.depth_capped = m.depth_capped;
        prov.warnings = m.warnings;
        if (!snapshot_save(tree, p, serr, cp, prov)) { fprintf(stderr, "error: %s\n", serr.c_str()); return 1; }
        if (!a.has("quiet")) printf("Snap  %s\n", p.c_str());
    }

    // History: what did this same root look like last time? Answers "is this
    // growing?" without the user having to keep snapshot files. Several paths
    // in one tree cannot share one history entry, so each named root is
    // recorded under its own path with its own totals.
    const bool hist_off = !history_enabled() || a.has("no-history") || read_only_mode(a) ||
                          restricted_mode(a) || a.has("vss-create");
    if (!hist_off && per_root.size() > 1) {
        for (const auto& rt : per_root)
            history_append(wide_to_utf8(rt.path), (int64_t)time(nullptr), rt.size,
                           rt.alloc, rt.files, rt.dirs);
        if (!a.has("quiet"))
            printf("History recorded for %d path(s) (%s)\n", (int)per_root.size(),
                   history_path_utf8().c_str());
    } else if (!hist_off) {
        const uint64_t total = tree.nodes[tree.root].size;
        std::string prev = history_json(m.root, 1);
        long long prev_size = -1;
        size_t at = prev.find("\"size\":");
        if (at != std::string::npos) prev_size = atoll(prev.c_str() + at + 7);
        long long prev_ts = -1;
        size_t pt = prev.find("\"ts\":");
        if (pt != std::string::npos) prev_ts = atoll(prev.c_str() + pt + 5);
        history_append(m.root, (int64_t)time(nullptr), total, tree.nodes[tree.root].alloc,
                       res.files, res.dirs);
        if (!a.has("quiet")) {
            if (prev_size >= 0 && prev_ts > 0) {
                const long long d = (long long)total - prev_size;
                char when[32] = {0};
                time_t t = (time_t)prev_ts;
                struct tm tmv {};
                if (localtime_s(&tmv, &t) == 0) strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
                printf("History %s %s since %s\n", d < 0 ? "-" : "+",
                       human_bytes((uint64_t)(d < 0 ? -d : d)).c_str(), when);
            } else {
                printf("History first run recorded (%s)\n", history_path_utf8().c_str());
            }
        }
    }
    long long fo = a.num("fail-over", 0);
    int rc = 0;
    if (fo > 0 && (long long)tree.nodes[tree.root].size > fo) {
        fprintf(stderr, "threshold exceeded: %s > %s\n", human_bytes(tree.nodes[tree.root].size).c_str(),
                human_bytes((uint64_t)fo).c_str());
        rc = 2;
    }
    if (a.has("pause")) pause_before_exit();
    if (g_scan_then_exit) new Tree(std::move(tree));   // see g_scan_then_exit
    timing_mark("scan command: output written");
    return rc;
}

// Shared writer for the JSON report document of `du`/`top`: append `{"path":
// ...,"size":N,"allocated":N}` rows to FILE when --json FILE was given, or
// print the document alone on stdout for a bare --json.
static int emit_cli_json_report(const Args& a, const Json& j) {
    const std::string file = a.get("json");
    if (!file.empty()) {
        FILE* f = fopen(file.c_str(), "wb");
        if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
        fwrite(j.out.data(), 1, j.out.size(), f);
        fclose(f);
        printf("Wrote %s (%zu bytes)\n", file.c_str(), j.out.size());
        return 0;
    }
    printf("%s\n", j.out.c_str());
    return 0;
}

int cmd_du(const Args& a) {
    if (a.has("csv") || a.has("html")) {
        fprintf(stderr, "error: du does not support --csv/--html (use volundex scan "
                        "--csv/--html FILE or volundex export)\n");
        return 2;
    }
    const bool json = a.has("json");
    Args scan_args = a;
    if (json) scan_args.opt["quiet"].push_back("");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!do_scan(scan_args, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }
    const Node& root = tree.nodes[tree.root];
    std::vector<uint32_t> kids;
    for (uint32_t c = root.first_child; c != Node::kNoNode; c = tree.nodes[c].next_sib) kids.push_back(c);
    std::sort(kids.begin(), kids.end(), [&](uint32_t x, uint32_t y) { return tree.nodes[x].size > tree.nodes[y].size; });
    size_t top = (size_t)std::max<long long>(0, a.num("top", 30));
    if (json) {
        Json j;
        j.obj();
        j.key("product").v("Volundex");
        j.key("version").v(VOLUNDEX_VERSION);
        j.key("rows").arr();
        for (size_t i = 0; i < kids.size() && i < top; ++i) {
            const Node& n = tree.nodes[kids[i]];
            j.obj();
            j.key("path").v(tree.path_of(kids[i]));
            j.key("size").v((unsigned long long)n.size);
            j.key("allocated").v((unsigned long long)n.alloc);
            j.end_obj();
        }
        j.end_arr().end_obj();
        return emit_cli_json_report(a, j);
    }
    printf("\n%s\n", tree.path_of(tree.root).c_str());
    for (size_t i = 0; i < kids.size() && i < top; ++i) {
        const Node& n = tree.nodes[kids[i]];
        double pct = root.size ? 100.0 * (double)n.size / (double)root.size : 0.0;
        char b[64];
        printf("  %10s %5.1f%% [%s] %s%s\n", human_bytes(n.size).c_str(), pct, bar(pct, b, sizeof b),
               tree.utf8_name(kids[i]).c_str(), n.is_dir() ? "\\" : "");
    }
    printf("  %10s 100.0%% %s items in %s\n\n", human_bytes(root.size).c_str(),
           std::to_string(root.files).c_str(), tree.path_of(tree.root).c_str());
    return 0;
}

int cmd_top(const Args& a) {
    if (a.has("csv") || a.has("html")) {
        fprintf(stderr, "error: top does not support --csv/--html (use volundex scan "
                        "--csv/--html FILE or volundex export)\n");
        return 2;
    }
    const bool json = a.has("json");
    Args scan_args = a;
    if (json) scan_args.opt["quiet"].push_back("");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!do_scan(scan_args, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }
    uint64_t min_size = (uint64_t)a.num("min-size", 0);
    size_t count = a.has("count") ? (size_t)std::max<long long>(0, a.num("count", 40))
                 : (a.has("limit") ? (size_t)std::max<long long>(0, a.num("limit", 40))
                                   : (size_t)40);
    auto files = largest_files(tree, std::max<size_t>(count * 4, 400));
    if (json) {
        Json j;
        j.obj();
        j.key("product").v("Volundex");
        j.key("version").v(VOLUNDEX_VERSION);
        j.key("rows").arr();
        size_t shown = 0;
        for (auto& f : files) {
            if (f.size < min_size) continue;
            if (shown++ >= count) break;
            j.obj();
            j.key("path").v(f.path);
            j.key("size").v((unsigned long long)f.size);
            j.key("allocated").v((unsigned long long)f.alloc);
            j.end_obj();
        }
        j.end_arr().end_obj();
        return emit_cli_json_report(a, j);
    }
    size_t shown = 0;
    printf("\n");
    for (auto& f : files) {
        if (f.size < min_size) continue;
        if (shown++ >= count) break;
        printf("  %10s  %s  %s\n", human_bytes(f.size).c_str(), iso8601(f.mtime).c_str(), f.path.c_str());
    }
    printf("\n");
    return 0;
}

// Basic search box matching: a plain term is a case-insensitive
// substring of the entry name, while * and ? terms are globs. Pure helper so
// the suite can pin both forms without scanning.
bool basic_search_match(const std::wstring& name, const std::wstring& term) {
    if (term.empty()) return false;
    bool wild = false;
    for (wchar_t c : term)
        if (c == L'*' || c == L'?') { wild = true; break; }
    if (wild) return match_glob(term, name);
    std::wstring n = name, t = term;
    for (wchar_t& c : n) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    for (wchar_t& c : t) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return n.find(t) != std::wstring::npos;
}

// --kind files|folders|both for find. Returns false on a bad value.
bool find_kind_from_arg(const std::string& raw, bool& want_files, bool& want_dirs) {
    std::string v;
    for (char c : raw) v.push_back((char)tolower((unsigned char)c));
    if (v == "files" || v == "file" || v == "f") { want_files = true; want_dirs = false; return true; }
    if (v == "folders" || v == "dirs" || v == "dir" || v == "folders" || v == "d") {
        want_files = false; want_dirs = true; return true;
    }
    if (v == "both" || v == "all") { want_files = true; want_dirs = true; return true; }
    return false;
}

} // namespace volundex::cli
