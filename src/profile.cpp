// Volundex - scan profiles: JSON parsing, validation and CLI override merge
// SPDX-License-Identifier: Apache-2.0
#include "profile.h"
#include "jsonread.h"
#include "common.h"
#include "report.h"
#include "targets.h"

#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace volundex {

namespace {

// ------------------------------------------------------------------ decoding

bool j_str(const JsonValue& v, const std::string& path, std::string& out, std::string& err) {
    if (v.type != JsonValue::Str) {
        err = path + ": expected a string (got " + json_kind(v) + ")";
        return false;
    }
    out = v.s;
    return true;
}

bool j_bool(const JsonValue& v, const std::string& path, bool& out, std::string& err) {
    if (v.type != JsonValue::Bool) {
        err = path + ": expected true or false (got " + json_kind(v) + ")";
        return false;
    }
    out = v.b;
    return true;
}

bool j_int(const JsonValue& v, const std::string& path, long long& out, std::string& err) {
    if (v.type != JsonValue::Num || v.num != std::floor(v.num)) {
        err = path + ": expected an integer (got " + json_kind(v) + ")";
        return false;
    }
    if (v.num < -9007199254740992.0 || v.num > 9007199254740992.0) {
        err = path + ": integer out of range";
        return false;
    }
    out = (long long)v.num;
    return true;
}

bool j_strlist(const JsonValue& v, const std::string& path, std::vector<std::string>& out,
               std::string& err) {
    if (v.type != JsonValue::Arr) {
        err = path + ": expected an array of strings (got " + json_kind(v) + ")";
        return false;
    }
    for (const JsonValue& e : v.items) {
        if (e.type != JsonValue::Str) {
            err = path + ": every entry must be a string (got " + json_kind(e) + ")";
            return false;
        }
        out.push_back(e.s);
    }
    return true;
}

bool build_profile(const JsonValue& root, ScanProfile& p, std::string& err) {
    static const char* const known[] = {
        "targets", "engine", "threads", "priority", "exclude", "only-ext",
        "only-newer", "only-owner", "only-archive-bit", "include-meta",
        "follow-reparse", "no-dedupe", "export",
    };
    if (root.type != JsonValue::Obj) {
        err = "the profile must be a JSON object (got " + json_kind(root) + ")";
        return false;
    }
    for (const auto& kv : root.keys) {
        bool ok = false;
        for (const char* k : known)
            if (kv.first == k) { ok = true; break; }
        if (!ok) {
            err = "unknown key '" + kv.first + "'";
            return false;
        }
    }
    if (const JsonValue* v = root.find("targets"))
        if (!j_strlist(*v, "targets", p.targets, err)) return false;
    if (const JsonValue* v = root.find("engine"))
        if (!j_str(*v, "engine", p.engine, err)) return false;
    if (const JsonValue* v = root.find("threads"))
        if (!j_int(*v, "threads", p.threads, err)) return false;
    if (const JsonValue* v = root.find("priority"))
        if (!j_str(*v, "priority", p.priority, err)) return false;
    if (const JsonValue* v = root.find("exclude"))
        if (!j_strlist(*v, "exclude", p.excludes, err)) return false;
    if (const JsonValue* v = root.find("only-ext"))
        if (!j_str(*v, "only-ext", p.only_ext, err)) return false;
    if (const JsonValue* v = root.find("only-newer"))
        if (!j_str(*v, "only-newer", p.only_newer, err)) return false;
    if (const JsonValue* v = root.find("only-owner"))
        if (!j_str(*v, "only-owner", p.only_owner, err)) return false;
    if (const JsonValue* v = root.find("only-archive-bit"))
        if (!j_bool(*v, "only-archive-bit", p.only_archive_bit, err)) return false;
    if (const JsonValue* v = root.find("include-meta"))
        if (!j_bool(*v, "include-meta", p.include_meta, err)) return false;
    if (const JsonValue* v = root.find("follow-reparse"))
        if (!j_bool(*v, "follow-reparse", p.follow_reparse, err)) return false;
    if (const JsonValue* v = root.find("no-dedupe"))
        if (!j_bool(*v, "no-dedupe", p.no_dedupe, err)) return false;
    if (const JsonValue* v = root.find("export")) {
        if (v->type != JsonValue::Obj) {
            err = "export: expected an object (got " + json_kind(*v) + ")";
            return false;
        }
        static const char* const ekeys[] = {"format", "out", "columns", "depth",
                                            "min-size", "elements"};
        for (const auto& kv : v->keys) {
            bool ok = false;
            for (const char* k : ekeys)
                if (kv.first == k) { ok = true; break; }
            if (!ok) {
                err = "export: unknown key '" + kv.first + "'";
                return false;
            }
        }
        if (const JsonValue* e = v->find("format"))
            if (!j_str(*e, "export.format", p.exp.format, err)) return false;
        if (const JsonValue* e = v->find("out"))
            if (!j_str(*e, "export.out", p.exp.out, err)) return false;
        if (const JsonValue* e = v->find("columns"))
            if (!j_str(*e, "export.columns", p.exp.columns, err)) return false;
        if (const JsonValue* e = v->find("depth"))
            if (!j_int(*e, "export.depth", p.exp.depth, err)) return false;
        if (const JsonValue* e = v->find("min-size"))
            if (!j_str(*e, "export.min-size", p.exp.min_size, err)) return false;
        if (const JsonValue* e = v->find("elements"))
            if (!j_str(*e, "export.elements", p.exp.elements, err)) return false;
    }
    return true;
}

// "30", "30d", "6w", "3m", "1y"; empty is allowed (the field is unset).
bool profile_age_valid(const std::string& s) {
    if (s.empty()) return true;
    size_t i = 0;
    while (i < s.size() && isdigit((unsigned char)s[i])) ++i;
    if (i == 0) return false;
    if (i == s.size()) return true;
    if (i + 1 != s.size()) return false;
    const char u = (char)tolower((unsigned char)s[i]);
    return u == 'd' || u == 'w' || u == 'm' || u == 'y';
}

} // namespace

// ---------------------------------------------------------------- validation

bool profile_check(const ScanProfile& p, std::string& err) {
    if (p.targets.empty()) {
        err = "targets: expected a non-empty list of paths";
        return false;
    }
    for (const std::string& t : p.targets)
        if (t.empty()) {
            err = "targets: entries must be non-empty";
            return false;
        }
    if (!p.engine.empty() && p.engine != "auto" && p.engine != "mft" && p.engine != "walk") {
        err = "engine: expected auto, mft or walk (got '" + p.engine + "')";
        return false;
    }
    if (p.threads < 0 || p.threads > 4096) {
        err = "threads: expected an integer between 0 and 4096";
        return false;
    }
    if (!p.priority.empty()) {
        std::string perr;
        targets_priority(p.priority, perr);
        if (!perr.empty()) {
            err = "priority: expected idle, lowest, normal, above or highest (got '" +
                  p.priority + "')";
            return false;
        }
    }
    for (const std::string& e : p.excludes)
        if (e.empty()) {
            err = "exclude: entries must be non-empty";
            return false;
        }
    if (!profile_age_valid(p.only_newer)) {
        err = "only-newer: expected an age such as 30d, 6w or 1y (got '" + p.only_newer + "')";
        return false;
    }

    const bool export_given =
        !p.exp.format.empty() || !p.exp.out.empty() || !p.exp.columns.empty() ||
        p.exp.depth != 0 || !p.exp.min_size.empty() || !p.exp.elements.empty();
    if (export_given) {
        if (p.exp.format.empty()) {
            err = "export.format: required when an export is configured";
            return false;
        }
        bool okf = false;
        for (const char* f : {"csv", "json", "html", "pdf", "xlsx", "xml"})
            if (p.exp.format == f) { okf = true; break; }
        if (!okf) {
            err = "export.format: expected csv, json, html, pdf, xlsx or xml (got '" +
                  p.exp.format + "')";
            return false;
        }
        if (p.exp.out.empty()) {
            err = "export.out: required when an export is configured";
            return false;
        }
        if (p.exp.depth < 0) {
            err = "export.depth: expected a non-negative integer";
            return false;
        }
        if (!p.exp.elements.empty() && p.exp.elements != "all" &&
            p.exp.elements != "folders" && p.exp.elements != "files") {
            err = "export.elements: expected all, folders or files (got '" +
                  p.exp.elements + "')";
            return false;
        }
        if (!p.exp.min_size.empty()) {
            bool ok = false;
            parse_size(p.exp.min_size, &ok);
            if (!ok) {
                err = "export.min-size: expected a size such as 1M or 10G (got '" +
                      p.exp.min_size + "')";
                return false;
            }
        }
        if (!p.exp.columns.empty()) {
            ReportOptions ro;
            std::string cerr;
            if (!report_set_columns(p.exp.columns, ro, cerr)) {
                err = "export.columns: " + cerr;
                return false;
            }
        }
    }
    return true;
}

bool profile_parse(const std::string& text, ScanProfile& out, std::string& err) {
    JsonReader jp(text, JsonReader::At::LineColumn);
    JsonValue root;
    if (!jp.run(root)) {
        err = jp.err();
        return false;
    }
    ScanProfile p;
    if (!build_profile(root, p, err)) return false;
    if (!profile_check(p, err)) return false;
    out = std::move(p);
    err.clear();
    return true;
}

// --------------------------------------------------------- scheduler plan

bool schedule_plan_check(const SchedulePlan& p, std::string& err) {
    if (p.name.empty()) { err = "name must not be empty"; return false; }
    if (p.path.empty()) { err = "path must not be empty"; return false; }
    if (p.time.size() != 5 || p.time[2] != ':' ||
        !isdigit((unsigned char)p.time[0]) || !isdigit((unsigned char)p.time[1]) ||
        !isdigit((unsigned char)p.time[3]) || !isdigit((unsigned char)p.time[4])) {
        err = "time must be HH:MM (got '" + p.time + "')";
        return false;
    }
    const int hh = (p.time[0] - '0') * 10 + (p.time[1] - '0');
    const int mm = (p.time[3] - '0') * 10 + (p.time[4] - '0');
    if (hh > 23 || mm > 59) { err = "time must be between 00:00 and 23:59 (got '" + p.time + "')"; return false; }
    static const char* const days[] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
    bool day_ok = false;
    for (const char* d : days) if (p.day == d) { day_ok = true; break; }
    if (!day_ok) {
        err = "day must be SUN, MON, TUE, WED, THU, FRI or SAT (got '" + p.day + "')";
        return false;
    }
    static const char* const fmts[] = {"csv", "json", "html", "pdf", "xlsx", "xml", "text"};
    for (const std::string& f : p.exports) {
        bool ok = false;
        for (const char* known : fmts) if (f == known) { ok = true; break; }
        if (!ok) {
            err = "exports: unknown format '" + f + "' (expected csv, json, html, pdf, xlsx, xml or text)";
            return false;
        }
    }
    if (!p.exports.empty() && p.export_dir.empty() && p.export_out.empty()) {
        err = "export-dir is required when exports are configured (or --out FILE for one export)";
        return false;
    }
    if (!p.export_out.empty()) {
        if (!p.export_dir.empty()) {
            err = "--out FILE cannot be combined with --export-dir (one destination or a directory)";
            return false;
        }
        if (p.exports.size() != 1) {
            err = "--out FILE takes exactly one export format (got " +
                  std::to_string(p.exports.size()) + ")";
            return false;
        }
        if (p.keep > 0) {
            err = "--keep needs --export-dir; --out FILE names one file and retention does not apply";
            return false;
        }
    }
    if (p.every_minutes < 0 || p.every_minutes > 10080) {
        err = "every-minutes must be between 1 and 10080 (0 = daily/weekly schedule)";
        return false;
    }
    if (p.keep < 0) { err = "keep must be zero or a positive integer"; return false; }
    if (!p.separator.empty() && p.separator != "tab" && p.separator != "comma" &&
        p.separator != "semicolon" && p.separator != "space") {
        err = "separator must be tab, comma, semicolon or space (got '" + p.separator + "')";
        return false;
    }
    if (!p.elements.empty() && p.elements != "all" && p.elements != "folders" &&
        p.elements != "files") {
        err = "elements must be all, folders or files (got '" + p.elements + "')";
        return false;
    }
    if (p.depth < 0 || p.depth > 4096) { err = "depth must be between 0 and 4096"; return false; }
    if (!p.min_size.empty()) {
        bool ok = false;
        parse_size(p.min_size, &ok);
        if (!ok) { err = "min-size: expected a size such as 1M or 10G (got '" + p.min_size + "')"; return false; }
    }
    if (!p.columns.empty()) {
        ReportOptions ro;
        std::string cerr;
        if (!report_set_columns(p.columns, ro, cerr)) { err = "columns: " + cerr; return false; }
    }
    return true;
}

bool schedule_plan_parse(const std::string& text, SchedulePlan& out, std::string& err) {
    JsonReader jp(text, JsonReader::At::LineColumn);
    JsonValue root;
    if (!jp.run(root)) { err = jp.err(); return false; }
    if (root.type != JsonValue::Obj) {
        err = "the schedule plan must be a JSON object (got " + json_kind(root) + ")";
        return false;
    }
    static const char* const known[] = {
        "name", "path", "time", "weekly", "day", "every-minutes", "snapshot", "exports",
        "export-dir", "out", "keep", "compare", "title", "separator", "columns", "depth",
        "min-size", "elements", "nogui", "date-names",
    };
    for (const auto& kv : root.keys) {
        bool ok = false;
        for (const char* k : known) if (kv.first == k) { ok = true; break; }
        if (!ok) { err = "unknown key '" + kv.first + "'"; return false; }
    }
    SchedulePlan p;
    if (const JsonValue* v = root.find("name")) if (!j_str(*v, "name", p.name, err)) return false;
    if (const JsonValue* v = root.find("path")) if (!j_str(*v, "path", p.path, err)) return false;
    if (const JsonValue* v = root.find("time")) if (!j_str(*v, "time", p.time, err)) return false;
    if (const JsonValue* v = root.find("weekly")) if (!j_bool(*v, "weekly", p.weekly, err)) return false;
    if (const JsonValue* v = root.find("day")) if (!j_str(*v, "day", p.day, err)) return false;
    if (const JsonValue* v = root.find("every-minutes")) if (!j_int(*v, "every-minutes", p.every_minutes, err)) return false;
    if (const JsonValue* v = root.find("snapshot")) if (!j_str(*v, "snapshot", p.snapshot, err)) return false;
    if (const JsonValue* v = root.find("exports")) if (!j_strlist(*v, "exports", p.exports, err)) return false;
    if (const JsonValue* v = root.find("export-dir")) if (!j_str(*v, "export-dir", p.export_dir, err)) return false;
    if (const JsonValue* v = root.find("out")) if (!j_str(*v, "out", p.export_out, err)) return false;
    if (const JsonValue* v = root.find("keep")) if (!j_int(*v, "keep", p.keep, err)) return false;
    if (const JsonValue* v = root.find("compare")) if (!j_str(*v, "compare", p.compare, err)) return false;
    if (const JsonValue* v = root.find("title")) if (!j_str(*v, "title", p.title, err)) return false;
    if (const JsonValue* v = root.find("separator")) if (!j_str(*v, "separator", p.separator, err)) return false;
    if (const JsonValue* v = root.find("columns")) if (!j_str(*v, "columns", p.columns, err)) return false;
    if (const JsonValue* v = root.find("depth")) if (!j_int(*v, "depth", p.depth, err)) return false;
    if (const JsonValue* v = root.find("min-size")) if (!j_str(*v, "min-size", p.min_size, err)) return false;
    if (const JsonValue* v = root.find("elements")) if (!j_str(*v, "elements", p.elements, err)) return false;
    if (const JsonValue* v = root.find("nogui")) if (!j_bool(*v, "nogui", p.nogui, err)) return false;
    if (const JsonValue* v = root.find("date-names")) if (!j_bool(*v, "date-names", p.date_names, err)) return false;
    if (!schedule_plan_check(p, err)) return false;
    out = std::move(p);
    err.clear();
    return true;
}

std::string schedule_plan_json(const SchedulePlan& p) {
    Json j;
    j.obj();
    j.key("name").v(p.name);
    j.key("path").v(p.path);
    j.key("time").v(p.time);
    j.key("weekly").v(p.weekly);
    j.key("day").v(p.day);
    j.key("every-minutes").v(p.every_minutes);
    j.key("snapshot").v(p.snapshot);
    j.key("exports").arr();
    for (const std::string& f : p.exports) j.v(f);
    j.end_arr();
    j.key("export-dir").v(p.export_dir);
    j.key("out").v(p.export_out);
    j.key("keep").v(p.keep);
    j.key("compare").v(p.compare);
    j.key("title").v(p.title);
    j.key("separator").v(p.separator);
    j.key("columns").v(p.columns);
    j.key("depth").v(p.depth);
    j.key("min-size").v(p.min_size);
    j.key("elements").v(p.elements);
    j.key("nogui").v(p.nogui);
    j.key("date-names").v(p.date_names);
    j.end_obj();
    j.out.push_back('\n');
    return j.out;
}

// ----------------------------------------------------------------- overrides

void profile_apply_overrides(ScanProfile& p, const ProfileOverrides& o) {
    if (o.has_targets) p.targets = o.targets;
    if (o.has_engine) p.engine = o.engine;
    if (o.has_threads) p.threads = o.threads;
    if (o.has_priority) p.priority = o.priority;
    if (o.has_excludes) p.excludes = o.excludes;
    if (o.has_only_ext) p.only_ext = o.only_ext;
    if (o.has_only_newer) p.only_newer = o.only_newer;
    if (o.has_only_owner) p.only_owner = o.only_owner;
    if (o.has_only_archive_bit) p.only_archive_bit = o.only_archive_bit;
    if (o.has_include_meta) p.include_meta = o.include_meta;
    if (o.has_follow_reparse) p.follow_reparse = o.follow_reparse;
    if (o.has_no_dedupe) p.no_dedupe = o.no_dedupe;
    if (o.has_format) p.exp.format = o.format;
    if (o.has_out) p.exp.out = o.out;
    if (o.has_columns) p.exp.columns = o.columns;
    if (o.has_depth) p.exp.depth = o.depth;
    if (o.has_min_size) p.exp.min_size = o.min_size;
    if (o.has_elements) p.exp.elements = o.elements;
}

// ----------------------------------------------------------- profile init

#if defined(_WIN32)
#define SAMPLE_TARGET  "C:\\\\Users"
#define SAMPLE_EXCLUDE "*\\\\node_modules\\\\*"
#define SAMPLE_OUT     "C:\\\\reports\\\\daily.csv"
#else
#define SAMPLE_TARGET  "/home"
#define SAMPLE_EXCLUDE "*/node_modules/*"
#define SAMPLE_OUT     "/var/tmp/daily.csv"
#endif

std::string profile_default_text() {
    return
        "// Volundex scan profile. Run it with:   volundex scan --profile <this file>\n"
        "// Validate edits with:               volundex profile check <this file>\n"
        "//\n"
        "// This file is data, not a script: Volundex reads the values and never\n"
        "// executes anything from it. Unknown keys and wrong types are rejected\n"
        "// with the field name (exit 2), so a typo cannot silently change a scan.\n"
        "// `//` comments like these are allowed on their own lines.\n"
        "{\n"
        "  // What to scan: paths, top-level wildcards (one level per wildcard\n"
        "  // component, directories only) or the magic \"all-fixed\" (every fixed\n"
        "  // local drive). Several entries are scanned into one combined tree.\n"
        "  \"targets\": [\"" SAMPLE_TARGET "\"],\n"
        "\n"
        "  // Scan engine: \"auto\" (default), \"mft\" (fastest, needs an elevated\n"
        "  // shell and a volume root) or \"walk\".\n"
        "  \"engine\": \"auto\",\n"
        "\n"
        "  // Walker threads. 0 or absent uses every core.\n"
        "  \"threads\": 0,\n"
        "\n"
        "  // Scan-thread priority, so a scheduled scan stays a good citizen:\n"
        "  // idle | lowest | normal | above | highest. Delete the line for normal.\n"
        "  \"priority\": \"idle\",\n"
        "\n"
        "  // Globs to skip entirely: the walker never descends into them.\n"
        "  \"exclude\": [\"" SAMPLE_EXCLUDE "\"],\n"
        "\n"
        "  // Include-only filters, same meaning as the CLI flags. Leave a value\n"
        "  // empty (or a boolean false) to switch the filter off.\n"
        "  \"only-ext\": \"\",\n"
        "  \"only-newer\": \"\",\n"
        "  \"only-owner\": \"\",\n"
        "  \"only-archive-bit\": false,\n"
        "  \"include-meta\": false,\n"
        "  \"follow-reparse\": false,\n"
        "  \"no-dedupe\": false\n"
        "\n"
        "  // One optional report written after the scan. To enable it, uncomment\n"
        "  // the block: \"format\" (csv|json|html|pdf|xlsx|xml) and \"out\" are\n"
        "  // required, the rest refines which rows the report carries.\n"
        "  // \"export\": {\n"
        "  //   \"format\": \"csv\",\n"
        "  //   \"out\": \"" SAMPLE_OUT "\",\n"
        "  //   \"columns\": \"name,size,owner\",\n"
        "  //   \"depth\": 3,\n"
        "  //   \"min-size\": \"10M\",\n"
        "  //   \"elements\": \"folders\"\n"
        "  // }\n"
        "}\n";
}

bool profile_write_default(const std::string& path, std::string& err) {
    FILE* probe = fopen(path.c_str(), "rb");
    if (probe) {
        fclose(probe);
        err = path + " already exists; choose another name with --out";
        return false;
    }
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot write " + path;
        return false;
    }
    const std::string text = profile_default_text();
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        err = "short write to " + path;
        return false;
    }
    return true;
}

// ------------------------------------------------------------------- selftest

bool profile_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // A complete profile: every field, with // comments, exactly as a fleet
    // would keep it in version control.
    const std::string full =
        "{\n"
        "  // nightly fleet run\n"
        "  \"targets\": [\"C:\\\\Users\", \"D:\\\\Data\"],\n"
        "  \"engine\": \"mft\",\n"
        "  \"threads\": 8,\n"
        "  \"priority\": \"idle\",\n"
        "  \"exclude\": [\"*\\\\node_modules\\\\*\", \"*.tmp\"],\n"
        "  \"only-ext\": \"jpg,png\",\n"
        "  \"only-newer\": \"30d\",\n"
        "  \"only-owner\": \"DOMAIN\\\\user\",\n"
        "  \"only-archive-bit\": true,\n"
        "  \"include-meta\": true,\n"
        "  \"follow-reparse\": false,\n"
        "  \"no-dedupe\": true,\n"
        "  \"export\": {\n"
        "    \"format\": \"csv\",\n"
        "    \"out\": \"C:\\\\reports\\\\daily.csv\",\n"
        "    \"columns\": \"name,size\",\n"
        "    \"depth\": 3,\n"
        "    \"min-size\": \"1M\",\n"
        "    \"elements\": \"folders\"\n"
        "  }\n"
        "}\n";
    {
        ScanProfile p;
        std::string err;
        const bool got = profile_parse(full, p, err);
        check("profile/full",
              got && p.targets.size() == 2 && p.targets[1] == "D:\\Data" &&
                  p.engine == "mft" && p.threads == 8 && p.priority == "idle" &&
                  p.excludes.size() == 2 && p.excludes[0] == "*\\node_modules\\*" &&
                  p.only_ext == "jpg,png" && p.only_newer == "30d" &&
                  p.only_owner == "DOMAIN\\user" && p.only_archive_bit &&
                  p.include_meta && !p.follow_reparse && p.no_dedupe &&
                  p.exp.format == "csv" && p.exp.out == "C:\\reports\\daily.csv" &&
                  p.exp.columns == "name,size" && p.exp.depth == 3 &&
                  p.exp.min_size == "1M" && p.exp.elements == "folders",
              err);
    }

    // An unknown key is rejected and the key is named.
    {
        ScanProfile p;
        std::string err;
        const bool got = profile_parse("{\"targets\":[\"C:\\\\\"], \"wifi\": true}", p, err);
        check("profile/unknown-key",
              !got && err.find("unknown key") != std::string::npos &&
                  err.find("wifi") != std::string::npos,
              err);
    }

    // A wrong type is rejected and the field path is named.
    {
        ScanProfile p;
        std::string err;
        const bool got = profile_parse("{\"targets\":[\"C:\\\\\"], \"threads\": \"eight\"}", p, err);
        check("profile/wrong-type",
              !got && err.find("threads") != std::string::npos &&
                  err.find("integer") != std::string::npos,
              err);
    }

    // An empty targets list is invalid: a scan with nowhere to go is a typo.
    {
        ScanProfile p;
        std::string err;
        const bool got = profile_parse("{\"targets\": []}", p, err);
        check("profile/empty-targets",
              !got && err.find("targets") != std::string::npos, err);
    }

    // Explicit CLI flags win; profile fields the CLI left alone stay in force.
    {
        ScanProfile p;
        std::string err;
        if (!profile_parse("{\"targets\":[\"C:\\\\x\"], \"engine\": \"walk\", \"threads\": 4,"
                           " \"exclude\": [\"*.tmp\"], \"no-dedupe\": true}",
                           p, err)) {
            check("profile/cli-overrides", false, err);
        } else {
            ProfileOverrides ov;
            ov.has_engine = true;   ov.engine = "mft";
            ov.has_threads = true;  ov.threads = 2;
            ov.has_targets = true;  ov.targets = {"D:\\y"};
            // --exclude and --no-dedupe NOT typed: profile values must survive.
            profile_apply_overrides(p, ov);
            std::string cerr;
            check("profile/cli-overrides",
                  p.engine == "mft" && p.threads == 2 && p.targets.size() == 1 &&
                      p.targets[0] == "D:\\y" && p.excludes.size() == 1 &&
                      p.excludes[0] == "*.tmp" && p.no_dedupe &&
                      profile_check(p, cerr),
                  cerr);
        }
    }

    // Scheduler plan (rows 203/209/211): full round-trip, unknown-key refusal,
    // invalid format/time refusal.
    {
        SchedulePlan sp;
        sp.name = "Nightly data";
        sp.path = "C:\\data";
        sp.time = "02:30";
        sp.weekly = true;
        sp.day = "FRI";
        sp.snapshot = "C:\\r\\data.volundex";
        sp.exports = {"csv", "html"};
        sp.export_dir = "C:\\r";
        sp.keep = 3;
        sp.compare = "C:\\r\\prev.volundex";
        sp.title = "Nightly";
        sp.separator = "comma";
        sp.columns = "name,size,growth,pctgrowth";
        sp.depth = 2;
        sp.min_size = "1M";
        sp.elements = "folders";
        sp.nogui = true;
        sp.date_names = true;
        const std::string js = schedule_plan_json(sp);
        SchedulePlan back;
        std::string err;
        const bool ok = schedule_plan_parse(js, back, err) && back.name == sp.name &&
                        back.path == sp.path && back.time == "02:30" && back.weekly &&
                        back.day == "FRI" && back.exports.size() == 2 &&
                        back.exports[1] == "html" && back.export_dir == "C:\\r" &&
                        back.keep == 3 && back.compare == "C:\\r\\prev.volundex" &&
                        back.title == "Nightly" && back.separator == "comma" &&
                        back.columns == "name,size,growth,pctgrowth" && back.depth == 2 &&
                        back.min_size == "1M" && back.elements == "folders" &&
                        back.nogui && back.date_names;
        check("schedule/plan-roundtrip", ok, err);
        SchedulePlan bad;
        const bool unk = !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"wifi\":true}", bad, err) &&
                         err.find("wifi") != std::string::npos;
        check("schedule/plan-unknown-key", unk, err);
        const bool badfmt = !schedule_plan_parse(
            "{\"path\":\"C:\\\\x\",\"exports\":[\"exe\"],\"export-dir\":\"C:\\\\r\"}", bad, err) &&
            err.find("unknown format") != std::string::npos;
        check("schedule/plan-bad-export", badfmt, err);
        const bool badtime = !schedule_plan_parse(
            "{\"path\":\"C:\\\\x\",\"time\":\"25:99\"}", bad, err) &&
            err.find("time") != std::string::npos;
        check("schedule/plan-bad-time", badtime, err);
    }

    // The starter profile that `volundex profile init` writes must itself
    // validate: it is a fleet's first profile and cannot ship broken.
    {
        ScanProfile p;
        std::string err;
        check("profile/init-default", profile_parse(profile_default_text(), p, err) &&
                                          p.targets.size() == 1 && p.priority == "idle",
              err);
    }

    return ok;
}

} // namespace volundex
