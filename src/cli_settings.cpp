// Volundex - `history`, `settings` and `profile`
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// `volundex watch <path>`: live ReadDirectoryChangesW loop, one line per batch.
int cmd_watch(const Args& a) {
    WatchOptions o;
    o.path = a.path;
    if (o.path.empty()) {
        fprintf(stderr, "error: watch needs a directory, e.g. volundex watch C:\\Users\n");
        return 1;
    }
    const long long iv = a.num("interval", 500);
    o.interval_ms = (int)std::clamp<long long>(iv, 0, 60000);
    o.rescan = a.has("rescan");
    const long long mb = a.num("count", 0);
    o.max_batches = mb > 0 ? (long)mb : 0;
    o.quiet = a.has("quiet");
    return watch_run(o);
}

// `volundex open <file>`: load a saved scan (.volundex, XML export or SQLite
// index export) as a browsable tree and print its root + largest children.
int cmd_open(const Args& a) {
    if (a.path.empty()) {
        fprintf(stderr, "error: open needs a saved scan: volundex open FILE\n");
        return 2;
    }
    const std::string in = wide_to_utf8(a.path);
    Tree tree;
    std::string err;
    if (!load_tree_file(in, tree, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const Node& root = tree.nodes[tree.root];
    printf("Opened %s\n", in.c_str());
    printf("  root   %s\n", tree.path_of(tree.root).c_str());
    printf("  totals %llu files, %llu folders, %s logical, %s on disk\n",
           (unsigned long long)root.files, (unsigned long long)root.dirs,
           human_bytes(root.size).c_str(), human_bytes(root.alloc).c_str());
    std::vector<uint32_t> kids;
    for (uint32_t c = root.first_child; c != Node::kNoNode && c < tree.nodes.size();
         c = tree.nodes[c].next_sib)
        kids.push_back(c);
    std::sort(kids.begin(), kids.end(),
              [&](uint32_t x, uint32_t y) { return tree.nodes[x].size > tree.nodes[y].size; });
    const size_t lim = (size_t)std::max<long long>(0, a.num("limit", 10));
    for (size_t i = 0; i < kids.size() && i < lim; ++i) {
        const Node& k = tree.nodes[kids[i]];
        printf("  %10s  %s%s\n", human_bytes(k.size).c_str(),
               tree.utf8_name(kids[i]).c_str(), k.is_dir() ? "\\" : "");
    }
    return 0;
}

int cmd_history(const Args& a) {
    banner();
    std::string target = a.get("path");
    if (target.empty() && !a.path.empty()) target = wide_to_utf8(a.path);
    if (target.empty()) target = ".";
    std::wstring w;
    std::string err;
    if (!normalise_cli_target(target, w, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const int limit = (int)a.num("limit", 20);
    const std::string json = history_json(wide_to_utf8(w), limit);
    if (json == "[]") {
        if (a.has("svg") || a.has("html")) {
            fprintf(stderr, "error: no history for %s yet - run `volundex scan` on it first\n",
                    wide_to_utf8(w).c_str());
            return 1;
        }
        printf("  no history for %s yet - run `volundex scan` on it\n", wide_to_utf8(w).c_str());
        return 0;
    }
    // Line chart renderings: --svg FILE or --html FILE; both use the
    // same points the table below prints.
    if (a.has("svg") || a.has("html")) {
        const std::vector<HistoryPoint> pts = history_points(wide_to_utf8(w), limit);
        bool wrote = false;
        for (const char* which : {"svg", "html"}) {
            if (!a.has(which)) continue;
            const std::string out = a.get(which);
            if (out.empty()) {
                fprintf(stderr, "error: --%s needs an output file\n", which);
                return 2;
            }
            const std::string doc = std::string(which) == "svg" ? history_svg(wide_to_utf8(w), pts)
                                                                 : history_html(wide_to_utf8(w), pts);
            FILE* f = fopen(out.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", out.c_str()); return 1; }
            fwrite(doc.data(), 1, doc.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes, %zu point(s))\n", out.c_str(), doc.size(), pts.size());
            wrote = true;
        }
        if (wrote) return 0;
    }
    printf("  %s\n\n", wide_to_utf8(w).c_str());
    printf("  %-16s  %12s  %12s  %10s  %8s\n", "when", "size", "change", "files", "folders");
    long long prev = -1;
    size_t i = 0;
    while (i < json.size()) {
        size_t at = json.find("\"ts\":", i);
        if (at == std::string::npos) break;
        long long ts = atoll(json.c_str() + at + 5);
        size_t sa = json.find("\"size\":", at);
        long long size = sa == std::string::npos ? 0 : atoll(json.c_str() + sa + 7);
        size_t fa = json.find("\"files\":", at);
        long long files = fa == std::string::npos ? 0 : atoll(json.c_str() + fa + 8);
        size_t da = json.find("\"folders\":", at);
        long long dirs = da == std::string::npos ? 0 : atoll(json.c_str() + da + 10);
        char when[32] = {0};
        time_t t = (time_t)ts;
        struct tm tmv {};
        if (localtime_s(&tmv, &t) == 0) strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
        char change[32] = {0};
        if (prev >= 0) {
            const long long d = size - prev;
            snprintf(change, sizeof change, "%s%s", d < 0 ? "-" : "+",
                     human_bytes((uint64_t)(d < 0 ? -d : d)).c_str());
        }
        printf("  %-16s  %12s  %12s  %10lld  %8lld\n", when,
               human_bytes((uint64_t)size).c_str(), change, files, dirs);
        prev = size;
        i = da == std::string::npos ? json.size() : da;
    }
    printf("\n  stored in %s\n", history_path_utf8().c_str());
    return 0;
}

// `volundex settings`: export / import / reset / init / check. The "active settings" live in
// %LOCALAPPDATA%\Volundex\settings.json once `settings import --apply` has run;
// until then they are the built-in defaults. Export writes them in canonical
// key order; import validates a file with the same parser and diagnostics as
// --settings (unknown key 'X' (at byte N)), reports what would change and only
// writes with --apply. The file is data: nothing in it is executed.
int cmd_settings(const Args& a) {
    std::string sub;
    std::vector<std::string> rest;
    if (!a.path.empty()) {
        sub = wide_to_utf8(a.path);
        rest = a.all("_extra");
    }
    // `settings show --json` is a machine-readable object; keep the banner out
    // of stdout so a parser sees only JSON.
    if (read_only_mode(a) && (sub == "import" || sub == "reset" || sub == "init"))
        return readonly_refuse("changing settings");
    if (restricted_mode(a) && (sub == "import" || sub == "reset" || sub == "init"))
        return restricted_refuse("changing settings");
    if (!(sub == "show" && a.has("json"))) banner();

    // The active settings: the store file when it exists, otherwise the
    // built-in defaults. A corrupt store is a refusal that names the file and
    // the way out, never a silent fall back to defaults.
    auto active_or_fail = [&](RunSettings& out, int& rc, std::string& err) {
        rc = 0;
        std::string store, serr;
        if (!runsettings_store_path(store, serr)) {
            err = serr;
            rc = 1;
            return false;
        }
        FILE* probe = fopen(store.c_str(), "rb");
        if (!probe) {
            out = RunSettings{};   // no file yet: the defaults are active
            return true;
        }
        fclose(probe);
        if (!runsettings_parse_file(store, out, serr) || !runsettings_check(out, serr)) {
            err = serr;
            rc = 1;
            return false;
        }
        return true;
    };
    auto store_refusal = [&]() {
        fprintf(stderr,
                "       volundex settings reset removes the file and puts the "
                "defaults back in force\n");
    };

    if (sub == "show") {
        RunSettings user;
        if (a.has("settings")) {
            const std::string file = a.get("settings");
            std::string serr;
            if (!runsettings_parse_file(file, user, serr) || !runsettings_check(user, serr)) {
                fprintf(stderr, "error: settings %s: %s\n", file.c_str(), serr.c_str());
                return 2;
            }
        } else {
            int rc = 0;
            std::string serr;
            if (!active_or_fail(user, rc, serr)) {
                fprintf(stderr, "error: %s\n", serr.c_str());
                store_refusal();
                return rc;
            }
        }
        PolicySettings pol;
        std::string perr;
        if (!policy_load(pol, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 2;
        }
        PolicyEffective eff;
        policy_resolve(user, pol, eff);
        static const char* const keys[] = {
            "targets", "engine", "threads", "priority", "exclude", "only-ext",
            "only-newer", "only-owner", "only-archive-bit", "include-meta",
            "follow-reparse", "no-dedupe", "export.format", "export.out",
            "export.columns", "export.depth", "export.min-size", "export.elements",
            "schedule-minutes", "log-level", "eventlog", "max-depth", "allow-bind",
            "allow-delete", "allow-permanent-delete",
        };
        auto show_value = [&](const char* k) -> std::string {
            const std::string key = k;
            const ScanProfile& p = eff.values.profile;
            if (key == "targets") return policy_list_text(p.targets);
            if (key == "engine") return p.engine.empty() ? "\"\"" : p.engine;
            if (key == "threads") return std::to_string(p.threads);
            if (key == "priority") return p.priority.empty() ? "\"\"" : p.priority;
            if (key == "exclude") return policy_list_text(p.excludes);
            if (key == "only-ext") return p.only_ext.empty() ? "\"\"" : p.only_ext;
            if (key == "only-newer") return p.only_newer.empty() ? "\"\"" : p.only_newer;
            if (key == "only-owner") return p.only_owner.empty() ? "\"\"" : p.only_owner;
            if (key == "only-archive-bit") return p.only_archive_bit ? "true" : "false";
            if (key == "include-meta") return p.include_meta ? "true" : "false";
            if (key == "follow-reparse") return p.follow_reparse ? "true" : "false";
            if (key == "no-dedupe") return p.no_dedupe ? "true" : "false";
            if (key == "export.format") return p.exp.format.empty() ? "\"\"" : p.exp.format;
            if (key == "export.out") return p.exp.out.empty() ? "\"\"" : p.exp.out;
            if (key == "export.columns") return p.exp.columns.empty() ? "\"\"" : p.exp.columns;
            if (key == "export.depth") return std::to_string(p.exp.depth);
            if (key == "export.min-size") return p.exp.min_size.empty() ? "\"\"" : p.exp.min_size;
            if (key == "export.elements") return p.exp.elements.empty() ? "\"\"" : p.exp.elements;
            if (key == "schedule-minutes") return std::to_string(eff.values.schedule_minutes);
            if (key == "log-level") return eff.values.log_level.empty() ? "\"\"" : eff.values.log_level;
            if (key == "eventlog") return eff.values.eventlog ? "true" : "false";
            if (key == "max-depth") return std::to_string(eff.max_depth);
            if (key == "allow-bind") return eff.allow_bind ? "true" : "false";
            if (key == "allow-delete") return eff.allow_delete ? "true" : "false";
            if (key == "allow-permanent-delete")
                return eff.allow_permanent_delete ? "true" : "false";
            return std::string();
        };
        auto source_of = [&](const char* k) -> std::string {
            auto it = eff.source.find(k);
            return it == eff.source.end() ? std::string("default") : it->second;
        };
        if (a.has("json")) {
            Json j;
            j.obj();
            j.key("settings").arr();
            for (const char* k : keys) {
                j.obj();
                j.key("key").v(k);
                j.key("value").v(show_value(k));
                j.key("source").v(source_of(k));
                j.end_obj();
            }
            j.end_arr();
            j.end_obj();
            printf("%s\n", j.out.c_str());
            return 0;
        }
        printf("Effective settings (policy > user > defaults)\n");
        for (const char* k : keys)
            printf("  %-18s = %-24s (source: %s)\n", k, show_value(k).c_str(),
                   source_of(k).c_str());
        return 0;
    }

    if (sub == "export") {
        RunSettings s;
        if (!rest.empty() || !a.get("from").empty()) {
            const std::string src = !a.get("from").empty() ? a.get("from") : rest.front();
            std::string err;
            if (!runsettings_parse_file(src, s, err) || !runsettings_check(s, err)) {
                fprintf(stderr, "error: settings %s: %s\n", src.c_str(), err.c_str());
                return 2;
            }
        } else {
            int rc = 0;
            std::string err;
            if (!active_or_fail(s, rc, err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                store_refusal();
                return rc;
            }
        }
        std::string out = a.get("out");
        if (out.empty()) out = "volundex-settings.json";
        if (FILE* probe = fopen(out.c_str(), "rb")) {
            fclose(probe);
            fprintf(stderr, "error: %s already exists; choose another name with --out\n",
                    out.c_str());
            return 1;
        }
        const std::string text = runsettings_canonical_text(s);
        std::string werr;
        if (!runsettings_write_text(out, text, werr)) {
            fprintf(stderr, "error: %s\n", werr.c_str());
            return 1;
        }
        printf("Settings written: %s (%zu bytes, every key, canonical order)\n",
               out.c_str(), text.size());
        return 0;
    }

    if (sub == "import") {
        if (rest.empty()) {
            fprintf(stderr, "error: volundex settings import needs the file: "
                            "volundex settings import FILE.json\n");
            return 2;
        }
        const std::string file = rest.front();
        RunSettings s;
        std::string err;
        if (!runsettings_parse_file(file, s, err) || !runsettings_check(s, err)) {
            fprintf(stderr, "error: settings %s: %s\n", file.c_str(), err.c_str());
            return 2;
        }
        RunSettings act;
        int rc = 0;
        std::string aerr;
        if (!active_or_fail(act, rc, aerr)) {
            fprintf(stderr, "error: %s\n", aerr.c_str());
            store_refusal();
            return rc;
        }
        std::vector<std::string> ch;
        runsettings_changes(act, s, ch);
        printf("Settings %s: %d change(s)\n", file.c_str(), (int)ch.size());
        for (const std::string& c : ch) printf("  %s\n", c.c_str());
        if (ch.empty())
            printf("  (nothing would change: the file matches the active settings)\n");
        if (!a.has("apply")) {
            printf("Validated. Nothing was changed; add --apply to make these the "
                   "active settings.\n");
            return 0;
        }
        std::string dest = a.get("out");
        if (dest.empty()) {
            std::string store, serr;
            if (!runsettings_store_path(store, serr)) {
                fprintf(stderr, "error: %s\n", serr.c_str());
                return 1;
            }
            dest = store;
            // The data directory may not exist yet on a fresh machine.
            const size_t cut = dest.find_last_of("\\/");
            if (cut != std::string::npos)
                CreateDirectoryW(utf8_to_wide(dest.substr(0, cut)).c_str(), nullptr);
        }
        std::string werr;
        const std::string applied_text = runsettings_canonical_text(s);
        if (!runsettings_write_text(dest, applied_text, werr)) {
            fprintf(stderr, "error: %s\n", werr.c_str());
            return 1;
        }
        {
            // No settings-mutation API endpoint exists; the CLI is the write
            // path, so it records the change in the same audit file.
            AuditEvent ev;
            ev.action = "settings.change";
            ev.method = "CLI";
            ev.path = dest;
            ev.status = 0;
            ev.remote = "local";
            ev.bytes = applied_text.size();
            ev.detail = "settings import --apply";
            audit_emit(ev, "");
        }
        printf("Applied: %s\n"
               "  volundex scan applies it at start (an explicit --settings wins).\n"
               "  Remove it again with: volundex settings reset\n",
               dest.c_str());
        return 0;
    }

    if (sub == "reset") {
        std::string store, serr;
        if (!runsettings_store_path(store, serr)) {
            fprintf(stderr, "error: %s\n", serr.c_str());
            return 1;
        }
        if (FILE* probe = fopen(store.c_str(), "rb")) {
            fclose(probe);
            if (_wremove(utf8_to_wide(store).c_str()) != 0) {
                fprintf(stderr, "error: cannot delete %s (Win32 %lu)\n", store.c_str(),
                        GetLastError());
                return 1;
            }
            {
                AuditEvent ev;
                ev.action = "settings.change";
                ev.method = "CLI";
                ev.path = store;
                ev.status = 0;
                ev.remote = "local";
                ev.detail = "settings reset";
                audit_emit(ev, "");
            }
            printf("Reset: removed %s. The built-in defaults are back in force.\n",
                   store.c_str());
        } else {
            printf("No settings file at %s; nothing to reset.\n", store.c_str());
        }
        return 0;
    }

    if (sub == "init") {
        std::string out = a.get("out");
        if (out.empty()) out = "volundex-settings.json";
        std::string err;
        if (!runsettings_write_default(out, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        printf("Settings starter written: %s\n"
               "  edit it, then validate: volundex settings check %s\n"
               "  apply it: volundex settings import %s --apply\n",
               out.c_str(), out.c_str(), out.c_str());
        return 0;
    }

    if (sub == "check") {
        if (rest.empty()) {
            fprintf(stderr, "error: volundex settings check needs a file: "
                            "volundex settings check FILE.json\n");
            return 2;
        }
        const std::string file = rest.front();
        RunSettings s;
        std::string err;
        if (!runsettings_parse_file(file, s, err) || !runsettings_check(s, err)) {
            fprintf(stderr, "error: settings %s: %s\n", file.c_str(), err.c_str());
            return 2;
        }
        printf("Settings OK: %s\n", file.c_str());
        return 0;
    }

    fprintf(stderr,
            "error: volundex settings needs a subcommand:\n"
            "  show [--json] [--settings FILE]    effective values with their\n"
            "                                      source (policy, user, default)\n"
            "  export [--out FILE] [--from FILE]   write the active (or named) settings\n"
            "                                      as canonical JSON\n"
            "  import FILE [--apply] [--out FILE]  validate and (only with --apply) make\n"
            "                                      active\n"
            "  reset | init [--out FILE] | check FILE.json\n");
    return 2;
}

// `volundex profile init|check`: the fleet-facing half of scan profiles. init
// writes the commented starter profile (which never overwrites an existing
// file); check validates one without scanning, naming the offending field.
int cmd_profile(const Args& a) {
    std::string sub;
    std::vector<std::string> rest;
    if (!a.path.empty()) {
        sub = wide_to_utf8(a.path);
        rest = a.all("_extra");
    }
    if (sub == "init") {
        std::string out = a.get("out");
        if (out.empty()) out = "volundex-profile.json";
        std::string err;
        if (!profile_write_default(out, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        printf("Profile written: %s\n"
               "  edit it, then validate: volundex profile check %s\n"
               "  run it: volundex scan --profile %s\n",
               out.c_str(), out.c_str(), out.c_str());
        return 0;
    }
    if (sub == "check") {
        if (rest.empty()) {
            fprintf(stderr, "error: volundex profile check needs a file: volundex profile check FILE.json\n");
            return 2;
        }
        const std::string file = rest.front();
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
        ScanProfile p;
        std::string err;
        if (!profile_parse(bytes, p, err)) {
            fprintf(stderr, "error: profile %s: %s\n", file.c_str(), err.c_str());
            return 2;
        }
        printf("Profile OK: %s  (%d target(s), engine %s, %d exclude(s))\n", file.c_str(),
               (int)p.targets.size(), p.engine.empty() ? "auto" : p.engine.c_str(),
               (int)p.excludes.size());
        return 0;
    }
    fprintf(stderr,
            "error: volundex profile needs a subcommand: init [--out FILE] or check FILE.json\n");
    return 2;
}

} // namespace volundex::cli
