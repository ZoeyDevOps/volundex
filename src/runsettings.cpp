// Volundex - settings file applied at start: parsing, validation, CLI merge
// SPDX-License-Identifier: Apache-2.0
//
// The JSON reader here is a small sibling of the profile parser: same strict
// subset (no scripts, no inclusion, depth-limited) plus one difference this
// module needs - every value records its byte offset, so a malformed file can
// be fixed by pointing at the byte, not just the line. The profile part of the
// file is validated with profile_check(), reused from profile.h, so a bad
// value fails exactly the same way in both files.
#include "runsettings.h"
#include "jsonread.h"
#include "profile.h"
#include "common.h"
#include "audit.h"

#include <windows.h>

#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace volundex {

bool policy_test_hooks_armed = false;

bool policy_process_elevated(void) {
    HANDLE tok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION el{};
        DWORD sz = sizeof el;
        if (GetTokenInformation(tok, TokenElevation, &el, sz, &sz))
            elevated = el.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    return elevated;
}

bool policy_env_hooks_allowed(void) {
    return policy_test_hooks_armed || policy_process_elevated();
}

namespace {

// ------------------------------------------------------------ decoding

bool j_str(const JsonValue& v, const std::string& path, std::string& out, std::string& err) {
    if (v.type != JsonValue::Str) {
        err = path + ": expected a string (got " + json_kind(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    out = v.s;
    return true;
}

bool j_bool(const JsonValue& v, const std::string& path, bool& out, std::string& err) {
    if (v.type != JsonValue::Bool) {
        err = path + ": expected true or false (got " + json_kind(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    out = v.b;
    return true;
}

bool j_int(const JsonValue& v, const std::string& path, long long& out, std::string& err) {
    if (v.type != JsonValue::Num || v.num != std::floor(v.num)) {
        err = path + ": expected an integer (got " + json_kind(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    if (v.num < -9007199254740992.0 || v.num > 9007199254740992.0) {
        err = path + ": integer out of range (at byte " + std::to_string(v.offset) + ")";
        return false;
    }
    out = (long long)v.num;
    return true;
}

bool j_strlist(const JsonValue& v, const std::string& path, std::vector<std::string>& out,
               std::string& err) {
    if (v.type != JsonValue::Arr) {
        err = path + ": expected an array of strings (got " + json_kind(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    for (const JsonValue& e : v.items) {
        if (e.type != JsonValue::Str) {
            err = path + ": every entry must be a string (got " + json_kind(e) + ") (at byte " +
                  std::to_string(e.offset) + ")";
            return false;
        }
        out.push_back(e.s);
    }
    return true;
}

// Every key a settings file may carry: the profile keys, validated the same
// way, plus the fleet extras. Anything else is a typo and is refused.
const char* const kProfileKeys[] = {
    "targets", "engine", "threads", "priority", "exclude", "only-ext",
    "only-newer", "only-owner", "only-archive-bit", "include-meta",
    "follow-reparse", "no-dedupe", "export",
};
const char* const kSettingsKeys[] = {
    "version", "schedule-minutes", "log-level", "eventlog",
};

bool is_known_key(const std::string& k) {
    for (const char* p : kProfileKeys) if (k == p) return true;
    for (const char* p : kSettingsKeys) if (k == p) return true;
    return false;
}

// Decodes the whole tree. p gets the profile part, s the fleet extras.
bool build_settings(const JsonValue& root, RunSettings& out, std::string& err) {
    if (root.type != JsonValue::Obj) {
        err = "the settings must be a JSON object (got " + json_kind(root) + ") (at byte " +
              std::to_string(root.offset) + ")";
        return false;
    }
    for (const auto& kv : root.keys) {
        if (!is_known_key(kv.name)) {
            err = "unknown key '" + kv.name + "' (at byte " +
                  std::to_string(kv.offset) + ")";
            return false;
        }
    }
    for (const auto& kv : root.keys) out.present_keys.push_back(kv.name);
    ScanProfile& p = out.profile;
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
    if (const JsonValue* v = root.find("schedule-minutes"))
        if (!j_int(*v, "schedule-minutes", out.schedule_minutes, err)) return false;
    if (const JsonValue* v = root.find("log-level"))
        if (!j_str(*v, "log-level", out.log_level, err)) return false;
    if (const JsonValue* v = root.find("eventlog"))
        if (!j_bool(*v, "eventlog", out.eventlog, err)) return false;
    if (const JsonValue* v = root.find("version")) {
        long long ver = 0;
        if (!j_int(*v, "version", ver, err)) return false;
        if (ver != 1) {
            err = "version: expected 1 (got " + std::to_string(ver) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
    }
    if (const JsonValue* v = root.find("export")) {
        if (v->type != JsonValue::Obj) {
            err = "export: expected an object (got " + json_kind(*v) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
        for (const auto& kv : v->keys) {
            bool ok = false;
            for (const char* k : {"format", "out", "columns", "depth", "min-size",
                                  "elements"})
                if (kv.name == k) { ok = true; break; }
            if (!ok) {
                err = "export: unknown key '" + kv.name + "' (at byte " +
                      std::to_string(kv.offset) + ")";
                return false;
            }
        }
        ProfileExport& e = p.exp;
        if (const JsonValue* x = v->find("format"))
            if (!j_str(*x, "export.format", e.format, err)) return false;
        if (const JsonValue* x = v->find("out"))
            if (!j_str(*x, "export.out", e.out, err)) return false;
        if (const JsonValue* x = v->find("columns"))
            if (!j_str(*x, "export.columns", e.columns, err)) return false;
        if (const JsonValue* x = v->find("depth"))
            if (!j_int(*x, "export.depth", e.depth, err)) return false;
        if (const JsonValue* x = v->find("min-size"))
            if (!j_str(*x, "export.min-size", e.min_size, err)) return false;
        if (const JsonValue* x = v->find("elements"))
            if (!j_str(*x, "export.elements", e.elements, err)) return false;
    }
    return true;
}

// profile_check() validates values without knowing the byte layout. This
// appends the byte offset of the field it names, so every settings error ends
// with "(at byte N)": split the "field.path: message" head, then walk the
// parsed tree. The offset points at the byte with the problem - the value when
// the field is present, otherwise the object that lacks it.
void append_byte_offset(const JsonValue& root, std::string& err) {
    if (err.find("(at byte ") != std::string::npos) return;
    const size_t colon = err.find(": ");
    if (colon == std::string::npos) return;
    const std::string path = err.substr(0, colon);
    const JsonValue* node = &root;
    size_t start = 0;
    for (;;) {
        if (node->type != JsonValue::Obj) break;
        const size_t dot = path.find('.', start);
        const std::string part =
            path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        const JsonValue* child = node->find(part);
        if (!child) break;   // missing field: node stays the parent object
        node = child;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    err += " (at byte " + std::to_string(node->offset) + ")";
}

// Range rules for the settings-only fields. The profile fields are already
// covered by profile_check(); this adds schedule and log level.
bool check_extras(const RunSettings& s, std::string& err) {
    if (s.schedule_minutes < 0 || s.schedule_minutes > 1000000) {
        err = "schedule-minutes: expected an integer between 0 and 1000000";
        return false;
    }
    if (!s.log_level.empty()) {
        LogLevel lv = LogLevel::Warn;
        std::string lerr;
        if (!log_level_from_string(s.log_level, lv, lerr)) {
            err = "log-level: " + lerr;
            return false;
        }
    }
    return true;
}

// A settings file is a defaults file: "targets" may be left out (the command
// line then decides what is scanned), so the profile part is validated with a
// stand-in target when the file carries none. Everything else - wrong types,
// bad ranges, a half-configured export - still fails exactly as profiles do.
bool check_profile_part(const ScanProfile& p, std::string& err) {
    ScanProfile tmp = p;
    if (tmp.targets.empty()) tmp.targets = {"(no targets: command line decides)"};
    return profile_check(tmp, err);
}

} // namespace

// ---------------------------------------------------------------- parse

bool runsettings_parse(const std::string& text, RunSettings& out, std::string& err) {
    JsonReader jp(text);
    JsonValue root;
    if (!jp.run(root)) {
        err = jp.err();
        return false;
    }
    RunSettings s;
    if (!build_settings(root, s, err)) return false;
    if (!check_profile_part(s.profile, err)) {
        append_byte_offset(root, err);
        return false;
    }
    if (!check_extras(s, err)) {
        append_byte_offset(root, err);
        return false;
    }
    out = std::move(s);
    err.clear();
    return true;
}

bool runsettings_parse_file(const std::string& path, RunSettings& out, std::string& err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    // A UTF-8 BOM is common in fleet-touched files; skip it, not the content.
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    if (!runsettings_parse(text, out, err)) {
        err += " (file " + path + ")";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- validate

bool runsettings_check(const RunSettings& s, std::string& err) {
    if (!check_profile_part(s.profile, err)) return false;
    return check_extras(s, err);
}

// ---------------------------------------------------------------- overrides

void runsettings_apply_overrides(RunSettings& s, const RunSettingsOverrides& o) {
    // Same rule as profiles: a flag the user typed wins, everything the CLI
    // left alone keeps the file's value. Reused verbatim for the profile part.
    profile_apply_overrides(s.profile, o.profile);
    if (o.has_schedule_minutes) s.schedule_minutes = o.schedule_minutes;
    if (o.has_log_level) s.log_level = o.log_level;
    if (o.has_eventlog) s.eventlog = o.eventlog;
}

// ------------------------------------------------------------- starter text

std::string runsettings_default_text() {
    return
        "// Volundex settings, applied at start:   volundex --settings <this file>\n"
        "// Validate edits with:                 volundex settings check <this file>\n"
        "//\n"
        "// This file is data, not a script: Volundex reads the values and never\n"
        "// executes anything from it. Unknown keys and wrong types are rejected\n"
        "// with the field name and the byte offset (exit 2), so a typo cannot\n"
        "// silently change a run. `//` comments like these are allowed.\n"
        "//\n"
        "// Command line wins: a flag you type overrides the same field here; the\n"
        "// rest of the file stays in force. Whole fields are replaced, not merged.\n"
        "{\n"
        "  \"version\": 1,\n"
        "\n"
        "  // ... every scan-profile field is valid here: targets, engine,\n"
        "  // threads, priority, exclude, only-ext, only-newer, only-owner,\n"
        "  // only-archive-bit, include-meta, follow-reparse, no-dedupe. Run the\n"
        "  // fields a run should inherit; leave targets out and the command line\n"
        "  // decides what is scanned.\n"
        "  \"priority\": \"idle\",\n"
        "  \"exclude\": [\"*\\\\node_modules\\\\*\"],\n"
        "\n"
        "  // Default export: one report written after a scan. \"format\"\n"
        "  // (csv|json|html|pdf|xlsx|xml) and \"out\" are required together.\n"
        "  // \"export\": {\n"
        "  //   \"format\": \"csv\",\n"
        "  //   \"out\": \"C:\\\\reports\\\\daily.csv\"\n"
        "  // },\n"
        "\n"
        "  // Schedule interval in minutes; 0 means no schedule is carried.\n"
        "  \"schedule-minutes\": 1440,\n"
        "\n"
        "  // Logging: \"\" (stderr only), \"error\", \"warning\" or \"info\".\n"
        "  \"log-level\": \"info\",\n"
        "\n"
        "  // Errors also go to the Windows Event Log (Application). Register the\n"
        "  // source once, as administrator, with `volundex --register-source`.\n"
        "  \"eventlog\": false\n"
        "}\n";
}

bool runsettings_write_default(const std::string& path, std::string& err) {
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
    const std::string text = runsettings_default_text();
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        err = "short write to " + path;
        return false;
    }
    return true;
}

// ------------------------------------------------- export / import / the store

std::string runsettings_canonical_text(const RunSettings& s) {
    const ScanProfile& p = s.profile;
    Json j;
    j.obj();
    // kProfileKeys order (runsettings.cpp), then the kSettingsKeys order.
    j.key("targets").arr();
    for (const std::string& t : p.targets) j.v(t);
    j.end_arr();
    j.key("engine").v(p.engine);
    j.key("threads").v((long long)p.threads);
    j.key("priority").v(p.priority);
    j.key("exclude").arr();
    for (const std::string& e : p.excludes) j.v(e);
    j.end_arr();
    j.key("only-ext").v(p.only_ext);
    j.key("only-newer").v(p.only_newer);
    j.key("only-owner").v(p.only_owner);
    j.key("only-archive-bit").v(p.only_archive_bit);
    j.key("include-meta").v(p.include_meta);
    j.key("follow-reparse").v(p.follow_reparse);
    j.key("no-dedupe").v(p.no_dedupe);
    j.key("export").obj();
    j.key("format").v(p.exp.format);
    j.key("out").v(p.exp.out);
    j.key("columns").v(p.exp.columns);
    j.key("depth").v((long long)p.exp.depth);
    j.key("min-size").v(p.exp.min_size);
    j.key("elements").v(p.exp.elements);
    j.end_obj();
    j.key("version").v(1ll);
    j.key("schedule-minutes").v((long long)s.schedule_minutes);
    j.key("log-level").v(s.log_level);
    j.key("eventlog").v(s.eventlog);
    j.end_obj();
    return j.out;
}

namespace {

// Quoted human form of one value for the change report: strings keep their
// quotes so "0 -> 8" cannot be confused with "0 -> 8" on a string field.
std::string change_show(const std::string& s) { return "\"" + s + "\""; }
std::string change_show(const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o += ", ";
        o += "\"" + v[i] + "\"";
    }
    return o + "]";
}
std::string change_show(long long v) { return std::to_string(v); }
std::string change_show(bool b) { return b ? "true" : "false"; }

template <typename T>
void change_push(std::vector<std::string>& out, const char* key,
                 const T& from, const T& to) {
    if (from == to) return;
    out.push_back(std::string(key) + ": " + change_show(from) + " -> " +
                  change_show(to));
}

} // namespace

void runsettings_changes(const RunSettings& from, const RunSettings& to,
                         std::vector<std::string>& out) {
    out.clear();
    const ScanProfile& a = from.profile;
    const ScanProfile& b = to.profile;
    change_push(out, "targets", a.targets, b.targets);
    change_push(out, "engine", a.engine, b.engine);
    change_push(out, "threads", a.threads, b.threads);
    change_push(out, "priority", a.priority, b.priority);
    change_push(out, "exclude", a.excludes, b.excludes);
    change_push(out, "only-ext", a.only_ext, b.only_ext);
    change_push(out, "only-newer", a.only_newer, b.only_newer);
    change_push(out, "only-owner", a.only_owner, b.only_owner);
    change_push(out, "only-archive-bit", a.only_archive_bit, b.only_archive_bit);
    change_push(out, "include-meta", a.include_meta, b.include_meta);
    change_push(out, "follow-reparse", a.follow_reparse, b.follow_reparse);
    change_push(out, "no-dedupe", a.no_dedupe, b.no_dedupe);
    change_push(out, "export.format", a.exp.format, b.exp.format);
    change_push(out, "export.out", a.exp.out, b.exp.out);
    change_push(out, "export.columns", a.exp.columns, b.exp.columns);
    change_push(out, "export.depth", a.exp.depth, b.exp.depth);
    change_push(out, "export.min-size", a.exp.min_size, b.exp.min_size);
    change_push(out, "export.elements", a.exp.elements, b.exp.elements);
    change_push(out, "schedule-minutes", from.schedule_minutes, to.schedule_minutes);
    change_push(out, "log-level", from.log_level, to.log_level);
    change_push(out, "eventlog", from.eventlog, to.eventlog);
}

bool runsettings_store_path(std::string& path, std::string& err) {
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    if (!local || !*local) {
        err = "LOCALAPPDATA is not set; there is no per-user settings location";
        return false;
    }
    path = wide_to_utf8(local) + "\\Volundex\\settings.json";
    return true;
}

bool runsettings_write_text(const std::string& path, const std::string& text,
                            std::string& err) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot write " + path + ": " + strerror(errno);
        return false;
    }
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        err = "short write to " + path;
        return false;
    }
    return true;
}

// ------------------------------------------------------------ machine policy
// The policy schema is a deliberately small, safe subset of the settings
// schema: fields that can only restrict a run (filters, resource limits,
// logging), allow-bind, whose default is deny, and the two switches that take
// deleting away (allow-delete, allow-permanent-delete). Keys that could redirect
// output, read arbitrary targets or expand the surface (targets, export,
// include-meta, follow-reparse, no-dedupe, log-level) are rejected as unknown.
namespace {

const char* const kPolicyKeys[] = {
    "version", "engine", "threads", "priority", "exclude", "only-ext",
    "only-newer", "only-owner", "only-archive-bit", "max-depth", "eventlog",
    "schedule-minutes", "allow-bind", "allow-remote", "allow-delete",
    "allow-permanent-delete",
};

bool is_policy_key(const std::string& k) {
    for (const char* p : kPolicyKeys)
        if (k == p) return true;
    return false;
}

// Shared value validation: the profile part reuses profile_check() verbatim,
// so a bad policy value fails exactly like a bad settings/profile value. The
// policy-only extras (max-depth, schedule-minutes) are checked here.
bool policy_check_values(const PolicySettings& s, std::string& err) {
    ScanProfile tmp;
    tmp.targets.push_back("(policy stand-in)");
    if (s.has_engine) tmp.engine = s.engine;
    if (s.has_threads) tmp.threads = s.threads;
    if (s.has_priority) tmp.priority = s.priority;
    if (s.has_excludes) tmp.excludes = s.excludes;
    if (s.has_only_ext) tmp.only_ext = s.only_ext;
    if (s.has_only_newer) tmp.only_newer = s.only_newer;
    if (s.has_only_owner) tmp.only_owner = s.only_owner;
    if (s.has_only_archive_bit) tmp.only_archive_bit = s.only_archive_bit;
    if (!profile_check(tmp, err)) return false;
    if (s.has_max_depth && (s.max_depth < 0 || s.max_depth > (long long)kWalkMaxDepth)) {
        err = "max-depth: expected an integer between 0 and " +
              std::to_string(kWalkMaxDepth);
        return false;
    }
    if (s.has_schedule_minutes &&
        (s.schedule_minutes < 0 || s.schedule_minutes > 1000000)) {
        err = "schedule-minutes: expected an integer between 0 and 1000000";
        return false;
    }
    return true;
}

bool build_policy(const JsonValue& root, PolicySettings& out, std::string& err) {
    if (root.type != JsonValue::Obj) {
        err = "the policy must be a JSON object (got " + json_kind(root) +
              ") (at byte " + std::to_string(root.offset) + ")";
        return false;
    }
    for (const auto& kv : root.keys) {
        if (!is_policy_key(kv.name)) {
            err = "unknown key '" + kv.name + "' (at byte " +
                  std::to_string(kv.offset) + ")";
            return false;
        }
    }
    PolicySettings s;
    if (const JsonValue* v = root.find("engine")) {
        if (!j_str(*v, "engine", s.engine, err)) return false;
        s.has_engine = true;
    }
    if (const JsonValue* v = root.find("threads")) {
        if (!j_int(*v, "threads", s.threads, err)) return false;
        s.has_threads = true;
    }
    if (const JsonValue* v = root.find("priority")) {
        if (!j_str(*v, "priority", s.priority, err)) return false;
        s.has_priority = true;
    }
    if (const JsonValue* v = root.find("exclude")) {
        if (!j_strlist(*v, "exclude", s.excludes, err)) return false;
        s.has_excludes = true;
    }
    if (const JsonValue* v = root.find("only-ext")) {
        if (!j_str(*v, "only-ext", s.only_ext, err)) return false;
        s.has_only_ext = true;
    }
    if (const JsonValue* v = root.find("only-newer")) {
        if (!j_str(*v, "only-newer", s.only_newer, err)) return false;
        s.has_only_newer = true;
    }
    if (const JsonValue* v = root.find("only-owner")) {
        if (!j_str(*v, "only-owner", s.only_owner, err)) return false;
        s.has_only_owner = true;
    }
    if (const JsonValue* v = root.find("only-archive-bit")) {
        if (!j_bool(*v, "only-archive-bit", s.only_archive_bit, err)) return false;
        s.has_only_archive_bit = true;
    }
    if (const JsonValue* v = root.find("max-depth")) {
        if (!j_int(*v, "max-depth", s.max_depth, err)) return false;
        s.has_max_depth = true;
    }
    if (const JsonValue* v = root.find("eventlog")) {
        if (!j_bool(*v, "eventlog", s.eventlog, err)) return false;
        s.has_eventlog = true;
    }
    if (const JsonValue* v = root.find("schedule-minutes")) {
        if (!j_int(*v, "schedule-minutes", s.schedule_minutes, err)) return false;
        s.has_schedule_minutes = true;
    }
    if (const JsonValue* v = root.find("allow-bind")) {
        if (!j_bool(*v, "allow-bind", s.allow_bind, err)) return false;
        s.has_allow_bind = true;
    }
    if (const JsonValue* v = root.find("allow-delete")) {
        if (!j_bool(*v, "allow-delete", s.allow_delete, err)) return false;
        s.has_allow_delete = true;
    }
    if (const JsonValue* v = root.find("allow-permanent-delete")) {
        if (!j_bool(*v, "allow-permanent-delete", s.allow_permanent_delete, err)) return false;
        s.has_allow_permanent_delete = true;
    }
    if (const JsonValue* v = root.find("allow-remote")) {
        bool ar = false;
        if (!j_bool(*v, "allow-remote", ar, err)) return false;
        if (s.has_allow_bind && ar != s.allow_bind) {
            err = "allow-remote: conflicts with allow-bind (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
        s.allow_bind = ar;
        s.has_allow_bind = true;
    }
    if (const JsonValue* v = root.find("version")) {
        long long ver = 0;
        if (!j_int(*v, "version", ver, err)) return false;
        if (ver != 1) {
            err = "version: expected 1 (got " + std::to_string(ver) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
    }
    out = std::move(s);
    return true;
}

std::string win32_reason(LSTATUS st) {
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
            FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, (DWORD)st, 0, (LPWSTR)&text, 0, nullptr);
    std::string msg;
    if (n && text) {
        std::wstring w(text, n);
        while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L' '))
            w.pop_back();
        msg = wide_to_utf8(w);
    }
    LocalFree(text);
    if (msg.empty()) msg = "unknown error";
    return msg + " (Win32 " + std::to_string((long long)st) + ")";
}

const char* reg_type_name(DWORD t) {
    switch (t) {
        case REG_SZ: return "REG_SZ";
        case REG_EXPAND_SZ: return "REG_EXPAND_SZ";
        case REG_MULTI_SZ: return "REG_MULTI_SZ";
        case REG_DWORD: return "REG_DWORD";
        case REG_QWORD: return "REG_QWORD";
        case REG_BINARY: return "REG_BINARY";
        default: return "unknown registry type";
    }
}

std::string trim_ws(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' ||
                     s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

std::string wide_bytes_to_utf8(const std::vector<BYTE>& data) {
    if (data.size() < sizeof(wchar_t)) return std::string();
    size_t chars = data.size() / sizeof(wchar_t);
    std::wstring w(chars, L'\0');
    memcpy(w.data(), data.data(), chars * sizeof(wchar_t));
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return wide_to_utf8(w);
}

std::vector<std::string> multi_sz_to_list(const std::vector<BYTE>& data) {
    std::vector<std::string> out;
    const size_t chars = data.size() / sizeof(wchar_t);
    std::wstring w(chars, L'\0');
    if (chars) memcpy(w.data(), data.data(), chars * sizeof(wchar_t));
    size_t i = 0;
    while (i < w.size()) {
        size_t j = i;
        while (j < w.size() && w[j] != L'\0') ++j;
        if (j == i) { ++i; continue; }
        out.push_back(wide_to_utf8(w.substr(i, j - i)));
        i = j + 1;
    }
    return out;
}

bool reg_as_long_long(DWORD type, const std::vector<BYTE>& data, long long& out,
                      std::string& why) {
    if (type == REG_DWORD) {
        if (data.size() < 4) { why = "short REG_DWORD"; return false; }
        DWORD v = 0;
        memcpy(&v, data.data(), sizeof v);
        out = (long long)v;
        return true;
    }
    if (type == REG_QWORD) {
        if (data.size() < 8) { why = "short REG_QWORD"; return false; }
        LONGLONG v = 0;
        memcpy(&v, data.data(), sizeof v);
        out = (long long)v;
        return true;
    }
    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        const std::string s = trim_ws(wide_bytes_to_utf8(data));
        if (s.empty()) { why = "expected an integer (got an empty string)"; return false; }
        char* end = nullptr;
        errno = 0;
        const long long v = strtoll(s.c_str(), &end, 10);
        if (errno != 0 || !end || *end != '\0') {
            why = "expected an integer (got '" + s + "')";
            return false;
        }
        out = v;
        return true;
    }
    why = std::string("expected REG_DWORD or REG_SZ (got ") + reg_type_name(type) + ")";
    return false;
}

bool reg_as_bool(DWORD type, const std::vector<BYTE>& data, bool& out, std::string& why) {
    if (type == REG_DWORD) {
        if (data.size() < 4) { why = "short REG_DWORD"; return false; }
        DWORD v = 0;
        memcpy(&v, data.data(), sizeof v);
        if (v > 1) { why = "expected 0 or 1 (got " + std::to_string((long long)v) + ")"; return false; }
        out = v != 0;
        return true;
    }
    if (type == REG_SZ || type == REG_EXPAND_SZ) {
        std::string s = trim_ws(wide_bytes_to_utf8(data));
        for (char& c : s) c = (char)tolower((unsigned char)c);
        if (s == "1" || s == "true" || s == "yes") { out = true; return true; }
        if (s == "0" || s == "false" || s == "no") { out = false; return true; }
        why = "expected true/false or 1/0 (got '" + s + "')";
        return false;
    }
    why = std::string("expected REG_DWORD or REG_SZ (got ") + reg_type_name(type) + ")";
    return false;
}

bool policy_registry_location(HKEY& root, std::wstring& sub, std::string& display,
                              bool& skip, std::string& err) {
    skip = false;
    std::wstring loc = L"HKLM\\SOFTWARE\\Policies\\Volundex";
    const wchar_t* ov = policy_env_hooks_allowed() ? _wgetenv(L"VOLUNDEX_POLICY_REGISTRY")
                                                   : nullptr;
    if (ov && *ov) {
        std::wstring v = ov;
        if (_wcsicmp(v.c_str(), L"none") == 0) { skip = true; return true; }
        loc = v;
    }
    display = wide_to_utf8(loc);
    const size_t pos = loc.find(L'\\');
    if (pos == std::wstring::npos || pos == 0 || pos + 1 >= loc.size()) {
        err = "policy registry " + display + ": expected HKLM\\<key> or HKCU\\<key>";
        return false;
    }
    const std::wstring r = loc.substr(0, pos);
    sub = loc.substr(pos + 1);
    if (_wcsicmp(r.c_str(), L"HKLM") == 0 || _wcsicmp(r.c_str(), L"HKEY_LOCAL_MACHINE") == 0)
        root = HKEY_LOCAL_MACHINE;
    else if (_wcsicmp(r.c_str(), L"HKCU") == 0 || _wcsicmp(r.c_str(), L"HKEY_CURRENT_USER") == 0)
        root = HKEY_CURRENT_USER;
    else {
        err = "policy registry " + display + ": unsupported hive '" + wide_to_utf8(r) +
              "' (use HKLM or HKCU)";
        return false;
    }
    return true;
}

bool policy_read_registry(PolicySettings& out, std::string& err) {
    HKEY root = HKEY_LOCAL_MACHINE;
    std::wstring sub;
    std::string display;
    bool skip = false;
    if (!policy_registry_location(root, sub, display, skip, err)) return false;
    if (skip) return true;

    HKEY k = nullptr;
    LSTATUS st = RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ | KEY_QUERY_VALUE, &k);
    if (st == ERROR_FILE_NOT_FOUND) return true;
    if (st != ERROR_SUCCESS) {
        err = "policy registry " + display + ": cannot open: " + win32_reason(st);
        return false;
    }

    PolicySettings s;
    bool ok = true;
    std::vector<BYTE> data;
    std::vector<wchar_t> name;
    for (DWORD idx = 0; ok; ++idx) {
        DWORD name_len = 16383;
        name.assign(16384, L'\0');
        DWORD type = 0;
        DWORD data_size = 0;
        LSTATUS es = RegEnumValueW(k, idx, name.data(), &name_len, nullptr, &type,
                                   nullptr, &data_size);
        if (es == ERROR_NO_MORE_ITEMS) break;
        if (es != ERROR_SUCCESS && es != ERROR_MORE_DATA) {
            err = "policy registry " + display + ": cannot enumerate values: " +
                  win32_reason(es);
            ok = false;
            break;
        }
        if (data_size > (1u << 20)) {
            err = "policy registry " + display + ": value too large";
            ok = false;
            break;
        }
        data.assign((size_t)data_size + 8, 0);
        DWORD got = data_size;
        const wchar_t* vname = name.data();
        LSTATUS qs = RegQueryValueExW(k, vname, nullptr, &type,
                                      data.empty() ? nullptr : data.data(), &got);
        if (qs != ERROR_SUCCESS) {
            err = "policy registry " + display + ": cannot read value '" +
                  wide_to_utf8(std::wstring(vname, name_len)) + "': " + win32_reason(qs);
            ok = false;
            break;
        }
        data.resize(got);
        const std::string orig = wide_to_utf8(std::wstring(vname, name_len));
        std::string key = orig;
        for (char& c : key) c = (char)tolower((unsigned char)c);
        const std::string where = "policy registry " + display + " value '" + orig + "'";
        if (!is_policy_key(key) || key == "version") {
            err = "policy registry " + display + ": unknown key '" + orig + "'";
            ok = false;
            break;
        }
        auto wrong_type = [&](const char* expected) {
            err = where + ": expected " + expected + " (got " + reg_type_name(type) + ")";
            ok = false;
        };
        if (key == "exclude") {
            if (type == REG_SZ || type == REG_EXPAND_SZ) {
                const std::string raw = wide_bytes_to_utf8(data);
                s.excludes.clear();
                size_t start = 0;
                while (start <= raw.size()) {
                    size_t cut = raw.find_first_of(";\n", start);
                    if (cut == std::string::npos) cut = raw.size();
                    const std::string one = trim_ws(raw.substr(start, cut - start));
                    if (!one.empty()) s.excludes.push_back(one);
                    if (cut == raw.size()) break;
                    start = cut + 1;
                }
                s.has_excludes = true;
            } else if (type == REG_MULTI_SZ) {
                s.excludes = multi_sz_to_list(data);
                s.has_excludes = true;
            } else {
                wrong_type("REG_SZ (semicolon-separated) or REG_MULTI_SZ");
            }
        } else if (key == "engine" || key == "priority" || key == "only-ext" || key == "only-newer" || key == "only-owner") {
            if (type != REG_SZ && type != REG_EXPAND_SZ) {
                wrong_type("REG_SZ");
            } else {
                const std::string v = wide_bytes_to_utf8(data);
                if (key == "engine") { s.engine = v; s.has_engine = true; }
                else if (key == "priority") { s.priority = v; s.has_priority = true; }
                else if (key == "only-ext") { s.only_ext = v; s.has_only_ext = true; }
                else if (key == "only-newer") { s.only_newer = v; s.has_only_newer = true; }
                else { s.only_owner = v; s.has_only_owner = true; }
            }
        } else if (key == "threads" || key == "max-depth" || key == "schedule-minutes") {
            long long n = 0;
            std::string why;
            if (!reg_as_long_long(type, data, n, why)) {
                err = where + ": " + why;
                ok = false;
            } else if (key == "threads") { s.threads = n; s.has_threads = true; }
            else if (key == "max-depth") { s.max_depth = n; s.has_max_depth = true; }
            else { s.schedule_minutes = n; s.has_schedule_minutes = true; }
        } else if (key == "eventlog") {
            bool b = false;
            std::string why;
            if (!reg_as_bool(type, data, b, why)) { err = where + ": " + why; ok = false; }
            else { s.eventlog = b; s.has_eventlog = true; }
        } else if (key == "only-archive-bit") {
            bool b = false;
            std::string why;
            if (!reg_as_bool(type, data, b, why)) { err = where + ": " + why; ok = false; }
            else { s.only_archive_bit = b; s.has_only_archive_bit = true; }
        } else if (key == "allow-bind" || key == "allow-remote") {
            bool b = false;
            std::string why;
            if (!reg_as_bool(type, data, b, why)) { err = where + ": " + why; ok = false; }
            else if (s.has_allow_bind && s.allow_bind != b) {
                err = where + ": conflicts with another allow-bind/allow-remote value";
                ok = false;
            } else { s.allow_bind = b; s.has_allow_bind = true; }
        } else if (key == "allow-delete" || key == "allow-permanent-delete") {
            bool b = false;
            std::string why;
            if (!reg_as_bool(type, data, b, why)) { err = where + ": " + why; ok = false; }
            else if (key == "allow-delete") { s.allow_delete = b; s.has_allow_delete = true; }
            else { s.allow_permanent_delete = b; s.has_allow_permanent_delete = true; }
        }
    }
    RegCloseKey(k);
    if (!ok) return false;

    std::string verr;
    if (!policy_check_values(s, verr)) {
        err = "policy registry " + display + ": " + verr;
        return false;
    }
    out = std::move(s);
    return true;
}

void policy_merge(PolicySettings& dst, const PolicySettings& src) {
    if (src.has_engine) { dst.engine = src.engine; dst.has_engine = true; }
    if (src.has_threads) { dst.threads = src.threads; dst.has_threads = true; }
    if (src.has_priority) { dst.priority = src.priority; dst.has_priority = true; }
    if (src.has_excludes) { dst.excludes = src.excludes; dst.has_excludes = true; }
    if (src.has_only_ext) { dst.only_ext = src.only_ext; dst.has_only_ext = true; }
    if (src.has_only_newer) { dst.only_newer = src.only_newer; dst.has_only_newer = true; }
    if (src.has_only_owner) { dst.only_owner = src.only_owner; dst.has_only_owner = true; }
    if (src.has_only_archive_bit) {
        dst.only_archive_bit = src.only_archive_bit;
        dst.has_only_archive_bit = true;
    }
    if (src.has_max_depth) { dst.max_depth = src.max_depth; dst.has_max_depth = true; }
    if (src.has_eventlog) { dst.eventlog = src.eventlog; dst.has_eventlog = true; }
    if (src.has_schedule_minutes) {
        dst.schedule_minutes = src.schedule_minutes;
        dst.has_schedule_minutes = true;
    }
    if (src.has_allow_bind) { dst.allow_bind = src.allow_bind; dst.has_allow_bind = true; }
    if (src.has_allow_delete) {
        dst.allow_delete = src.allow_delete;
        dst.has_allow_delete = true;
    }
    if (src.has_allow_permanent_delete) {
        dst.allow_permanent_delete = src.allow_permanent_delete;
        dst.has_allow_permanent_delete = true;
    }
}

} // namespace

bool policy_parse(const std::string& text, PolicySettings& out, std::string& err) {
    JsonReader jp(text);
    JsonValue root;
    if (!jp.run(root)) {
        err = jp.err();
        return false;
    }
    PolicySettings s;
    if (!build_policy(root, s, err)) return false;
    if (!policy_check_values(s, err)) {
        append_byte_offset(root, err);
        return false;
    }
    out = std::move(s);
    err.clear();
    return true;
}

bool policy_parse_file(const std::string& path, PolicySettings& out, std::string& err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "policy file " + path + ": cannot read: " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    std::string perr;
    if (!policy_parse(text, out, perr)) {
        err = "policy file " + path + ": " + perr;
        return false;
    }
    return true;
}

bool policy_file_path(std::string& path, std::string& err) {
    path.clear();
    const wchar_t* ov = policy_env_hooks_allowed() ? _wgetenv(L"VOLUNDEX_POLICY_FILE")
                                                   : nullptr;
    if (ov && *ov) {
        const std::wstring v = ov;
        if (_wcsicmp(v.c_str(), L"none") == 0) return true;
        path = wide_to_utf8(v);
        return true;
    }
    // Next to the running executable: the installed layout puts volundex.exe in
    // %ProgramFiles%\Volundex, so this is %ProgramFiles%\Volundex\policy.json and
    // the directory is admin-writable. Fall back to the ProgramFiles path when
    // the module path cannot be read.
    {
        std::vector<wchar_t> buf(MAX_PATH);
        for (;;) {
            const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
            if (n == 0) break;
            if (n < buf.size()) {
                const std::wstring exe(buf.data(), n);
                const size_t cut = exe.find_last_of(L"\\/");
                if (cut != std::wstring::npos) {
                    path = wide_to_utf8(exe.substr(0, cut)) + "\\policy.json";
                    return true;
                }
                break;
            }
            buf.resize(buf.size() * 2);
        }
    }
    const wchar_t* pf = _wgetenv(L"ProgramFiles");
    if (!pf || !*pf) pf = _wgetenv(L"ProgramW6432");
    if (!pf || !*pf) {
        err = "ProgramFiles is not set; cannot locate the machine policy file";
        return false;
    }
    path = wide_to_utf8(pf) + "\\Volundex\\policy.json";
    return true;
}

bool policy_load(PolicySettings& out, std::string& err) {
    PolicySettings merged;
    std::string path, perr;
    if (!policy_file_path(path, perr)) {
        err = perr;
        return false;
    }
    if (!path.empty()) {
        FILE* probe = fopen(path.c_str(), "rb");
        if (probe) {
            fclose(probe);
            PolicySettings fp;
            if (!policy_parse_file(path, fp, err)) return false;
            merged = fp;
        } else if (errno != ENOENT) {
            err = "policy file " + path + ": cannot read: " + strerror(errno);
            return false;
        }
    }
    PolicySettings regp;
    if (!policy_read_registry(regp, err)) return false;
    policy_merge(merged, regp);
    out = std::move(merged);
    return true;
}

namespace {

bool key_in_present(const RunSettings& s, const std::string& k) {
    for (const std::string& p : s.present_keys)
        if (p == k) return true;
    return false;
}

bool runsettings_key_set(const RunSettings& s, const std::string& k) {
    if (key_in_present(s, k)) return true;
    const ScanProfile& p = s.profile;
    if (k == "targets") return !p.targets.empty();
    if (k == "engine") return !p.engine.empty();
    if (k == "threads") return p.threads != 0;
    if (k == "priority") return !p.priority.empty();
    if (k == "exclude") return !p.excludes.empty();
    if (k == "only-ext") return !p.only_ext.empty();
    if (k == "only-newer") return !p.only_newer.empty();
    if (k == "only-owner") return !p.only_owner.empty();
    if (k == "only-archive-bit") return p.only_archive_bit;
    if (k == "include-meta") return p.include_meta;
    if (k == "follow-reparse") return p.follow_reparse;
    if (k == "no-dedupe") return p.no_dedupe;
    if (k == "export.format") return !p.exp.format.empty();
    if (k == "export.out") return !p.exp.out.empty();
    if (k == "export.columns") return !p.exp.columns.empty();
    if (k == "export.depth") return p.exp.depth != 0;
    if (k == "export.min-size") return !p.exp.min_size.empty();
    if (k == "export.elements") return !p.exp.elements.empty();
    if (k == "schedule-minutes") return s.schedule_minutes != 0;
    if (k == "log-level") return !s.log_level.empty();
    if (k == "eventlog") return s.eventlog;
    return false;
}

bool user_key_for_conflict(const RunSettings& s, const std::string& k) {
    return key_in_present(s, k) || runsettings_key_set(s, k);
}

} // namespace

bool policy_settings_conflict(const RunSettings& user, const PolicySettings& pol,
                              std::string& err) {
    auto fail = [&](const char* key, const std::string& pv, const std::string& uv) {
        err = "policy key '" + std::string(key) + "' is enforced by machine policy " +
              "(" + pv + ") and cannot be overridden by --settings (" + uv + ")";
        return true;
    };
    if (pol.has_engine && user_key_for_conflict(user, "engine") &&
        user.profile.engine != pol.engine)
        return fail("engine", "\"" + pol.engine + "\"", "\"" + user.profile.engine + "\"");
    if (pol.has_threads && user_key_for_conflict(user, "threads") &&
        user.profile.threads != pol.threads)
        return fail("threads", std::to_string(pol.threads),
                    std::to_string(user.profile.threads));
    if (pol.has_priority && user_key_for_conflict(user, "priority") &&
        user.profile.priority != pol.priority)
        return fail("priority", "\"" + pol.priority + "\"", "\"" + user.profile.priority + "\"");
    if (pol.has_excludes && user_key_for_conflict(user, "exclude") &&
        user.profile.excludes != pol.excludes)
        return fail("exclude", change_show(pol.excludes), change_show(user.profile.excludes));
    if (pol.has_only_ext && user_key_for_conflict(user, "only-ext") &&
        user.profile.only_ext != pol.only_ext)
        return fail("only-ext", "\"" + pol.only_ext + "\"", "\"" + user.profile.only_ext + "\"");
    if (pol.has_only_newer && user_key_for_conflict(user, "only-newer") &&
        user.profile.only_newer != pol.only_newer)
        return fail("only-newer", "\"" + pol.only_newer + "\"",
                    "\"" + user.profile.only_newer + "\"");
    if (pol.has_only_owner && user_key_for_conflict(user, "only-owner") &&
        user.profile.only_owner != pol.only_owner)
        return fail("only-owner", "\"" + pol.only_owner + "\"",
                    "\"" + user.profile.only_owner + "\"");
    if (pol.has_only_archive_bit && user_key_for_conflict(user, "only-archive-bit") &&
        user.profile.only_archive_bit != pol.only_archive_bit)
        return fail("only-archive-bit", change_show(pol.only_archive_bit),
                    change_show(user.profile.only_archive_bit));
    if (pol.has_eventlog && user_key_for_conflict(user, "eventlog") &&
        user.eventlog != pol.eventlog)
        return fail("eventlog", change_show(pol.eventlog), change_show(user.eventlog));
    if (pol.has_schedule_minutes && user_key_for_conflict(user, "schedule-minutes") &&
        user.schedule_minutes != pol.schedule_minutes)
        return fail("schedule-minutes", std::to_string(pol.schedule_minutes),
                    std::to_string(user.schedule_minutes));
    err.clear();
    return false;
}

void policy_resolve(const RunSettings& user, const PolicySettings& pol,
                    PolicyEffective& out) {
    out = PolicyEffective{};
    out.values = user;
    static const char* const keys[] = {
        "targets", "engine", "threads", "priority", "exclude", "only-ext",
        "only-newer", "only-owner", "only-archive-bit", "include-meta",
        "follow-reparse", "no-dedupe", "export.format", "export.out",
        "export.columns", "export.depth", "export.min-size", "export.elements",
        "schedule-minutes", "log-level", "eventlog",
    };
    for (const char* k : keys)
        out.source[k] = runsettings_key_set(user, k) ? "user" : "default";
    out.source["max-depth"] = "default";
    out.source["allow-bind"] = "default";
    out.source["allow-delete"] = "default";
    out.source["allow-permanent-delete"] = "default";

    ScanProfile& p = out.values.profile;
    if (pol.has_engine) { p.engine = pol.engine; out.source["engine"] = "policy"; }
    if (pol.has_threads) { p.threads = pol.threads; out.source["threads"] = "policy"; }
    if (pol.has_priority) { p.priority = pol.priority; out.source["priority"] = "policy"; }
    if (pol.has_excludes) { p.excludes = pol.excludes; out.source["exclude"] = "policy"; }
    if (pol.has_only_ext) { p.only_ext = pol.only_ext; out.source["only-ext"] = "policy"; }
    if (pol.has_only_newer) { p.only_newer = pol.only_newer; out.source["only-newer"] = "policy"; }
    if (pol.has_only_owner) { p.only_owner = pol.only_owner; out.source["only-owner"] = "policy"; }
    if (pol.has_only_archive_bit) {
        p.only_archive_bit = pol.only_archive_bit;
        out.source["only-archive-bit"] = "policy";
    }
    if (pol.has_eventlog) {
        out.values.eventlog = pol.eventlog;
        out.source["eventlog"] = "policy";
    }
    if (pol.has_schedule_minutes) {
        out.values.schedule_minutes = pol.schedule_minutes;
        out.source["schedule-minutes"] = "policy";
    }
    if (pol.has_max_depth) {
        out.max_depth = (int)pol.max_depth;
        out.source["max-depth"] = "policy";
    }
    if (pol.has_allow_bind) {
        out.allow_bind = pol.allow_bind;
        out.source["allow-bind"] = "policy";
    } else {
        out.allow_bind = false;   // default deny
    }
    // Deleting is off until someone turns on Admin mode, whatever these say. They
    // can only take it away: the default is "allowed", never "on".
    out.allow_delete = !pol.has_allow_delete || pol.allow_delete;
    if (pol.has_allow_delete) out.source["allow-delete"] = "policy";
    out.allow_permanent_delete =
        out.allow_delete && (!pol.has_allow_permanent_delete || pol.allow_permanent_delete);
    if (pol.has_allow_permanent_delete) out.source["allow-permanent-delete"] = "policy";
}

// ------------------------------------------------------------------- selftest

bool runsettings_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // A complete settings file: every field, with // comments, as a fleet
    // would keep it under version control.
    const std::string full =
        "{\n"
        "  // nightly fleet run\n"
        "  \"version\": 1,\n"
        "  \"targets\": [\"C:\\\\Users\", \"D:\\\\Data\"],\n"
        "  \"engine\": \"mft\",\n"
        "  \"threads\": 8,\n"
        "  \"priority\": \"idle\",\n"
        "  \"exclude\": [\"*\\\\node_modules\\\\*\"],\n"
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
        "  },\n"
        "  \"schedule-minutes\": 1440,\n"
        "  \"log-level\": \"info\",\n"
        "  \"eventlog\": true\n"
        "}\n";
    {
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(full, s, err);
        check("settings/full",
              got && s.profile.targets.size() == 2 && s.profile.targets[1] == "D:\\Data" &&
                  s.profile.engine == "mft" && s.profile.threads == 8 &&
                  s.profile.priority == "idle" && s.profile.excludes.size() == 1 &&
                  s.profile.only_ext == "jpg,png" && s.profile.only_newer == "30d" &&
                  s.profile.only_owner == "DOMAIN\\user" && s.profile.only_archive_bit &&
                  s.profile.include_meta && !s.profile.follow_reparse &&
                  s.profile.no_dedupe &&
                  s.profile.exp.format == "csv" &&
                  s.profile.exp.out == "C:\\reports\\daily.csv" &&
                  s.profile.exp.columns == "name,size" && s.profile.exp.depth == 3 &&
                  s.profile.exp.min_size == "1M" && s.profile.exp.elements == "folders" &&
                  s.schedule_minutes == 1440 && s.log_level == "info" && s.eventlog,
              err);
    }

    // Wrong type: refused, field named, byte offset of the offending value.
    {
        const std::string text = "{\"targets\": [\"C:\\\\\"], \"schedule-minutes\": \"daily\"}";
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(text, s, err);
        const std::string want = "at byte " + std::to_string(text.find("\"daily\""));
        check("settings/wrong-type",
              !got && err.find("schedule-minutes") != std::string::npos &&
                  err.find("expected an integer") != std::string::npos &&
                  err.find(want) != std::string::npos,
              err);
    }

    // Unknown key: refused, key named, byte offset of the key.
    {
        const std::string text = "{\"targets\": [\"C:\\\\\"], \"widi\": true}";
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(text, s, err);
        const std::string want = "at byte " + std::to_string(text.find("\"widi\""));
        check("settings/unknown-key",
              !got && err.find("unknown key 'widi'") != std::string::npos &&
                  err.find(want) != std::string::npos,
              err);
    }

    // Missing field: an export configured without its required format is a
    // refusal that names the missing field and points at the export block.
    {
        const std::string text = "{\"targets\": [\"C:\\\\\"], \"export\": {\"out\": \"C:\\\\r.csv\"}}";
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(text, s, err);
        // The offset points at the object that lacks the field, not the key.
        const std::string want =
            "at byte " + std::to_string(text.find("{", text.find("\"export\"")));
        check("settings/missing-field",
              !got && err.find("export.format") != std::string::npos &&
                  err.find("required") != std::string::npos &&
                  err.find(want) != std::string::npos,
              err);
    }

    // Malformed JSON: byte offset of the mistake.
    {
        const std::string text = "{\n  \"targets\": [\"C:\\\\\"],\n  \"threads\": 8\n";
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(text, s, err);
        check("settings/malformed",
              !got && err.find("parse error at byte") != std::string::npos &&
                  err.find("expected ',' or '}'") != std::string::npos,
              err);
    }

    // A bad profile value fails through the reused profile_check and still
    // gets a byte offset.
    {
        const std::string text = "{\"targets\": [\"C:\\\\\"], \"threads\": \"eight\"}";
        RunSettings s;
        std::string err;
        const bool got = runsettings_parse(text, s, err);
        const std::string want = "at byte " + std::to_string(text.find("\"eight\""));
        check("settings/profile-field",
              !got && err.find("threads") != std::string::npos &&
                  err.find("integer") != std::string::npos &&
                  err.find(want) != std::string::npos,
              err);
    }

    // Settings-only validation: log level and schedule range.
    {
        RunSettings s;
        std::string err;
        check("settings/log-level-refusal",
              !runsettings_parse("{\"targets\": [\"C:\\\\\"], \"log-level\": \"verbose\"}",
                                 s, err) &&
                  err.find("log-level") != std::string::npos,
              err);
        check("settings/schedule-refusal",
              !runsettings_parse("{\"targets\": [\"C:\\\\\"], \"schedule-minutes\": -5}",
                                 s, err) &&
                  err.find("schedule-minutes") != std::string::npos,
              err);
    }

    // Precedence: the file is the floor, typed flags are the ceiling. Fields
    // the CLI leaves alone survive; typed fields replace whole values.
    {
        RunSettings s;
        std::string err;
        if (!runsettings_parse(full, s, err)) {
            check("settings/precedence", false, err);
        } else {
            RunSettingsOverrides ov;
            ov.profile.has_threads = true;  ov.profile.threads = 2;
            ov.profile.has_engine = true;   ov.profile.engine = "walk";
            ov.profile.has_format = true;   ov.profile.format = "json";
            // schedule-minutes, log-level, targets, export.out NOT typed.
            runsettings_apply_overrides(s, ov);
            std::string cerr;
            check("settings/precedence",
                  s.profile.threads == 2 && s.profile.engine == "walk" &&
                      s.profile.exp.format == "json" &&
                      // file values survive where the CLI was silent
                      s.schedule_minutes == 1440 && s.log_level == "info" &&
                      s.eventlog && s.profile.targets.size() == 2 &&
                      s.profile.exp.out == "C:\\reports\\daily.csv" &&
                      runsettings_check(s, cerr),
                  cerr);
        }
    }

    // The starter file `volundex settings init` writes must itself validate.
    {
        RunSettings s;
        std::string err;
        check("settings/init-default",
              runsettings_parse(runsettings_default_text(), s, err) &&
                  s.schedule_minutes == 1440 && s.log_level == "info" && !s.eventlog &&
                  s.profile.targets.empty() && s.profile.priority == "idle",
              err);
    }

    // A comment-only (or otherwise JSON-less) file is refused with the byte
    // offset of the end of input, not silently ignored: a truncated settings
    // file must never look like "all defaults".
    {
        RunSettings s;
        std::string err;
        check("settings/comments-only",
              !runsettings_parse("// nothing yet\n", s, err) &&
                  err.find("parse error at byte 15") != std::string::npos,
              err);
    }

    // ---- export/import round trip: the canonical writer must cover
    // every allowed key, so parsing its own output and re-emitting it is
    // byte-identical, for the defaults and for a fully-populated file.
    {
        const std::string c1 = runsettings_canonical_text(RunSettings{});
        RunSettings d;
        std::string err;
        check("settings/canonical-defaults",
              c1.find("\"version\":1") != std::string::npos &&
                  runsettings_parse(c1, d, err) && !d.eventlog &&
                  d.schedule_minutes == 0 && d.profile.targets.empty() &&
                  d.profile.threads == 0,
              err);
        check("settings/canonical-stable", runsettings_canonical_text(d) == c1);

        RunSettings f;
        if (!runsettings_parse(full, f, err)) {
            check("settings/canonical-roundtrip", false, err);
        } else {
            const std::string f1 = runsettings_canonical_text(f);
            RunSettings f2;
            std::string err2;
            check("settings/canonical-roundtrip",
                  runsettings_parse(f1, f2, err2) &&
                      runsettings_canonical_text(f2) == f1,
                  err2);
            // The change report: defaults -> the full file names the fields
            // that move, and a file against itself is an empty list.
            RunSettings def;
            std::string derr;
            std::vector<std::string> ch, none;
            bool parsed = runsettings_parse(c1, def, derr);
            runsettings_changes(def, f, ch);
            runsettings_changes(f, f, none);
            bool saw_threads = false, saw_eventlog = false, saw_sched = false;
            for (const std::string& c : ch) {
                if (c.find("threads: 0 -> 8") != std::string::npos) saw_threads = true;
                if (c.find("eventlog: false -> true") != std::string::npos) saw_eventlog = true;
                if (c.find("schedule-minutes: 0 -> 1440") != std::string::npos) saw_sched = true;
            }
            check("settings/changes",
                  parsed && saw_threads && saw_eventlog && saw_sched && none.empty(),
                  parsed ? "" : derr);
        }
    }

    // ---- machine policy: parse, validation, precedence, fail-closed files
    // and the registry-over-file rule. All diagnostics use the same reader as
    // settings, so the key + byte offset contract is pinned here.
    {
        auto env_get = [](const wchar_t* n) {
            const wchar_t* v = _wgetenv(n);
            return v ? std::wstring(v) : std::wstring();
        };
        auto env_set = [](const wchar_t* n, const std::wstring& v) {
            _wputenv_s(n, v.c_str());
        };
        const std::wstring save_file = env_get(L"VOLUNDEX_POLICY_FILE");
        const std::wstring save_reg = env_get(L"VOLUNDEX_POLICY_REGISTRY");
        const bool saved_armed = policy_test_hooks_armed;
        policy_test_hooks_armed = true;   // in-process selftest arms the hooks
        env_set(L"VOLUNDEX_POLICY_FILE", L"none");
        env_set(L"VOLUNDEX_POLICY_REGISTRY", L"none");

        // The gate: unarmed hooks are honoured only by an elevated process.
        // The suite itself runs unelevated and arms the flag above, so an
        // unprivileged invocation of this test proves the denial path.
        {
            const bool keep = policy_test_hooks_armed;
            policy_test_hooks_armed = false;
            const bool elev = policy_process_elevated();
            check("policy/hook-gate-unarmed",
                  policy_env_hooks_allowed() == elev,
                  elev ? "elevated process allows the hooks"
                       : "unarmed process denies the hooks");
            policy_test_hooks_armed = true;
            check("policy/hook-gate-armed", policy_env_hooks_allowed());
            policy_test_hooks_armed = keep;
        }

        // Full policy: every allowed key decodes and validates.
        {
            const std::string text =
                "{\n"
                "  \"version\": 1,\n"
                "  \"engine\": \"walk\",\n"
                "  \"threads\": 4,\n"
                "  \"priority\": \"idle\",\n"
                "  \"exclude\": [\"*\\\\node_modules\\\\*\", \"*.tmp\"],\n"
                "  \"only-ext\": \"jpg,png\",\n"
                "  \"only-newer\": \"30d\",\n"
                "  \"only-owner\": \"DOMAIN\\\\user\",\n"
                "  \"only-archive-bit\": true,\n"
                "  \"max-depth\": 12,\n"
                "  \"eventlog\": true,\n"
                "  \"schedule-minutes\": 1440,\n"
                "  \"allow-bind\": true\n"
                "}\n";
            PolicySettings p;
            std::string err;
            const bool got = policy_parse(text, p, err);
            check("policy/parse-full",
                  got && p.has_engine && p.engine == "walk" && p.has_threads &&
                      p.threads == 4 && p.has_priority && p.priority == "idle" &&
                      p.has_excludes && p.excludes.size() == 2 &&
                      p.has_only_ext && p.only_ext == "jpg,png" &&
                      p.has_only_newer && p.only_newer == "30d" &&
                      p.has_only_owner && p.only_owner == "DOMAIN\\user" &&
                      p.has_only_archive_bit && p.only_archive_bit &&
                      p.has_max_depth && p.max_depth == 12 && p.has_eventlog &&
                      p.eventlog && p.has_schedule_minutes &&
                      p.schedule_minutes == 1440 && p.has_allow_bind && p.allow_bind,
                  err);
        }

        // Unknown keys in policy are refused like settings: settings-only keys
        // such as targets/export are not part of the safe policy subset.
        {
            const std::string text = "{\"targets\": [\"C:\\\\\"], \"threads\": 4}";
            PolicySettings p;
            std::string err;
            const bool got = policy_parse(text, p, err);
            const std::string want = "at byte " + std::to_string(text.find("\"targets\""));
            check("policy/unknown-key",
                  !got && err.find("unknown key 'targets'") != std::string::npos &&
                      err.find(want) != std::string::npos,
                  err);
        }

        // Wrong type and out-of-range use the same diagnostics as settings.
        {
            const std::string bad = "{\"threads\": \"four\"}";
            PolicySettings p;
            std::string err;
            const bool got = policy_parse(bad, p, err);
            const std::string want = "at byte " + std::to_string(bad.find("\"four\""));
            check("policy/wrong-type",
                  !got && err.find("threads") != std::string::npos &&
                      err.find("expected an integer") != std::string::npos &&
                      err.find(want) != std::string::npos,
                  err);
            check("policy/range-check",
                  !policy_parse("{\"threads\": 99999}", p, err) &&
                      err.find("threads") != std::string::npos &&
                      !policy_parse("{\"priority\": \"ludicrous\"}", p, err) &&
                      err.find("priority") != std::string::npos &&
                      !policy_parse("{\"max-depth\": 99999}", p, err) &&
                      err.find("max-depth") != std::string::npos,
                  err);
        }

        // Malformed JSON is refused with byte offset, never silently ignored.
        {
            PolicySettings p;
            std::string err;
            const std::string bad = "{\"threads\": 4";
            const bool got = policy_parse(bad, p, err);
            check("policy/malformed-json",
                  !got && err.find("parse error at byte") != std::string::npos, err);
        }

        // Precedence helpers: how the values are resolved and where each key
        // comes from. Also the --settings conflict rule.
        {
            RunSettings user;
            std::string err;
            const bool uok = runsettings_parse(
                "{\"threads\": 8, \"priority\": \"idle\"}", user, err);
            PolicySettings pol;
            const bool pok = policy_parse("{\"threads\": 4, \"engine\": \"mft\"}", pol, err);
            std::string conf;
            const bool conflict = uok && pok && policy_settings_conflict(user, pol, conf);
            check("policy/settings-conflict",
                  conflict && conf.find("'threads'") != std::string::npos && conf.empty() == false,
                  conf);

            // User setting a key the policy does not control survives; policy
            // keys override user values and are labelled policy.
            RunSettings user2;
            std::string err2;
            runsettings_parse("{\"priority\": \"idle\"}", user2, err2);
            PolicySettings pol2;
            policy_parse("{\"threads\": 4}", pol2, err2);
            std::string conf2;
            const bool conflict2 = policy_settings_conflict(user2, pol2, conf2);
            PolicyEffective eff;
            policy_resolve(user2, pol2, eff);
            check("policy/resolve-policy-beats-user",
                  !conflict2 && eff.values.profile.threads == 4 &&
                      eff.values.profile.priority == "idle" &&
                      eff.source["threads"] == "policy" &&
                      eff.source["priority"] == "user" &&
                      eff.source["max-depth"] == "default" &&
                      eff.source["allow-bind"] == "default" &&
                      !eff.allow_bind && eff.max_depth == 0,
                  conf2);

            // An explicit --settings file (user layer) wins over the saved
            // user store: here the resolved values come from that file, with
            // policy above it when policy sets the key.
            RunSettings cli;
            std::string err3;
            runsettings_parse("{\"threads\": 8, \"priority\": \"lowest\"}", cli, err3);
            PolicySettings empty;
            PolicyEffective eff2;
            policy_resolve(cli, empty, eff2);
            check("policy/settings-beats-user",
                  eff2.values.profile.threads == 8 &&
                      eff2.values.profile.priority == "lowest" &&
                      eff2.source["threads"] == "user" &&
                      eff2.source["engine"] == "default",
                  err3);

            // The two delete switches: allowed unless policy says no, and no
            // permanent delete without the right to delete at all.
            {
                std::string perr;
                auto got = [&](const char* json, PolicyEffective& e) {
                    PolicySettings p;
                    RunSettings nobody;
                    e = {};
                    if (!policy_parse(json, p, perr)) return false;
                    policy_resolve(nobody, p, e);
                    return true;
                };
                PolicyEffective e;
                check("policy/allow-delete-default", got("{}", e) && e.allow_delete && e.source["allow-delete"] == "default");
                check("policy/allow-permanent-default",
                      e.allow_permanent_delete && e.source["allow-permanent-delete"] == "default");
                check("policy/allow-delete-false", got("{\"allow-delete\": false}", e) && !e.allow_delete &&
                      !e.allow_permanent_delete && e.source["allow-delete"] == "policy");
                check("policy/allow-permanent-false", got("{\"allow-permanent-delete\": false}", e) && e.allow_delete &&
                      !e.allow_permanent_delete && e.source["allow-permanent-delete"] == "policy");
                check("policy/allow-delete-wrong-type", !got("{\"allow-delete\": \"no\"}", e) &&
                      perr.find("allow-delete") != std::string::npos, perr);
                check("policy/allow-permanent-wrong-type", !got("{\"allow-permanent-delete\": 0}", e) &&
                      perr.find("allow-permanent-delete") != std::string::npos, perr);
            }

            // allow-bind alias and default deny.
            PolicySettings pa, pr;
            std::string perr;
            check("policy/allow-bind",
                  policy_parse("{\"allow-bind\": true}", pa, perr) && pa.allow_bind &&
                      policy_parse("{\"allow-remote\": true}", pr, perr) && pr.allow_bind &&
                      !policy_parse("{\"allow-bind\": \"yes\"}", pa, perr) &&
                      perr.find("allow-bind") != std::string::npos,
                  perr);
        }

        // Temp files + a scratch HKCU key: policy file fail-closed diagnostics
        // and registry > file precedence (the test hooks redirect both paths).
        wchar_t tmp[MAX_PATH + 1] = {0};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        const std::wstring base =
            tn ? std::wstring(tmp) + L"volundex-policy-selftest-" +
                     std::to_wstring(GetCurrentProcessId())
               : std::wstring();
        if (base.empty()) {
            check("policy/file-precedence", false, "no temp directory");
        } else {
            const std::wstring good_w = base + L"-good.json";
            const std::wstring bad_w = base + L"-bad.json";
            const std::string good = wide_to_utf8(good_w);
            const std::string bad = wide_to_utf8(bad_w);
            auto put = [](const std::wstring& p, const std::string& text) {
                FILE* f = _wfopen(p.c_str(), L"wb");
                if (!f) return false;
                const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
                fclose(f);
                return ok;
            };
            put(good_w,
                "{\"threads\": 2, \"engine\": \"mft\", \"priority\": \"lowest\", "
                "\"exclude\": [\"*\\\\temp\\\\*\"]}\n");
            put(bad_w, "{\"threads\": \"four\"}\n");

            // Malformed policy file names the file, key and byte offset; the
            // scan/serve callers fail closed on it.
            env_set(L"VOLUNDEX_POLICY_FILE", utf8_to_wide(bad));
            PolicySettings pbad;
            std::string berr;
            const bool ok_bad = policy_load(pbad, berr);
            check("policy/malformed-file",
                  !ok_bad && berr.find(bad) != std::string::npos &&
                      berr.find("threads") != std::string::npos &&
                      berr.find("at byte 12") != std::string::npos,
                  berr);

            // Registry overrides file on the same key, file supplies the rest.
            const std::wstring regsub = L"Software\\Volundex\\selftest-policy-" +
                                        std::to_wstring(GetCurrentProcessId());
            HKEY k = nullptr;
            const LSTATUS cst = RegCreateKeyExW(HKEY_CURRENT_USER, regsub.c_str(), 0,
                                                nullptr, 0, KEY_SET_VALUE, nullptr, &k,
                                                nullptr);
            if (cst != ERROR_SUCCESS) {
                check("policy/registry-file-precedence", true,
                      "skipped: HKCU is not writable (Win32 " +
                          std::to_string((long long)cst) + ")");
            } else {
                DWORD dw = 1;
                RegSetValueExW(k, L"threads", 0, REG_DWORD, (const BYTE*)&dw, sizeof dw);
                const std::wstring eng = L"walk";
                RegSetValueExW(k, L"engine", 0, REG_SZ, (const BYTE*)eng.c_str(),
                               (DWORD)((eng.size() + 1) * sizeof(wchar_t)));
                RegCloseKey(k);

                env_set(L"VOLUNDEX_POLICY_FILE", utf8_to_wide(good));
                env_set(L"VOLUNDEX_POLICY_REGISTRY", L"HKCU\\" + regsub);
                PolicySettings pm;
                std::string merr;
                const bool ok_m = policy_load(pm, merr);
                check("policy/registry-file-precedence",
                      ok_m && pm.has_threads && pm.threads == 1 &&
                          pm.has_engine && pm.engine == "walk" &&
                          pm.has_priority && pm.priority == "lowest" &&
                          pm.has_excludes && pm.excludes.size() == 1,
                      ok_m ? "" : merr);

                // An unknown registry value is refused like an unknown JSON key.
                HKEY k2 = nullptr;
                if (RegOpenKeyExW(HKEY_CURRENT_USER, regsub.c_str(), 0, KEY_SET_VALUE, &k2) ==
                    ERROR_SUCCESS) {
                    DWORD one = 1;
                    RegSetValueExW(k2, L"bogus", 0, REG_DWORD, (const BYTE*)&one,
                                   sizeof one);
                    RegCloseKey(k2);
                }
                PolicySettings pu;
                std::string uerr;
                const bool ok_u = policy_load(pu, uerr);
                check("policy/registry-unknown-value",
                      !ok_u && uerr.find("bogus") != std::string::npos, uerr);

                // Unarmed and unelevated: the env hooks must be ignored. A
                // clean baseline (no hook variables) is compared with the
                // hooks pointed at the malformed file and the bogus scratch
                // key; the result must match and never name either hook.
                {
                    const bool keep = policy_test_hooks_armed;
                    policy_test_hooks_armed = false;
                    if (!policy_env_hooks_allowed()) {
                        env_set(L"VOLUNDEX_POLICY_FILE", L"");
                        env_set(L"VOLUNDEX_POLICY_REGISTRY", L"");
                        PolicySettings pbase;
                        std::string base_err;
                        const bool base_ok = policy_load(pbase, base_err);

                        env_set(L"VOLUNDEX_POLICY_FILE", utf8_to_wide(bad));
                        env_set(L"VOLUNDEX_POLICY_REGISTRY", L"HKCU\\" + regsub);
                        PolicySettings phook;
                        std::string hook_err;
                        const bool hook_ok = policy_load(phook, hook_err);
                        check("policy/env-ignored-unarmed",
                              hook_ok == base_ok && hook_err == base_err &&
                                  hook_err.find(bad) == std::string::npos &&
                                  hook_err.find("bogus") == std::string::npos,
                              hook_err.empty() ? "hooks ignored" : hook_err);

                        std::string ppath, perr2;
                        const bool p_ok = policy_file_path(ppath, perr2);
                        check("policy/hook-file-path-ignored",
                              p_ok && ppath != bad &&
                                  ppath.find("-bad.json") == std::string::npos,
                              p_ok ? ppath : perr2);
                    } else {
                        check("policy/env-ignored-unarmed", true,
                              "skipped: process is elevated");
                        check("policy/hook-file-path-ignored", true,
                              "skipped: process is elevated");
                    }
                    policy_test_hooks_armed = keep;
                }

                RegDeleteTreeW(HKEY_CURRENT_USER, regsub.c_str());
            }
            DeleteFileW(good_w.c_str());
            DeleteFileW(bad_w.c_str());
        }

        policy_test_hooks_armed = saved_armed;
        env_set(L"VOLUNDEX_POLICY_FILE", save_file);
        env_set(L"VOLUNDEX_POLICY_REGISTRY", save_reg);
    }

    return ok;
}

} // namespace volundex
