// Volundex - settings file applied at start
// SPDX-License-Identifier: Apache-2.0
//
// runsettings.h - a JSON settings file that carries the same fields a scan
// profile carries, plus the fleet-wide extras: the default export
// (format/out/path through the profile's "export" block), the schedule
// interval and the logging level. The file is pure data: values are read, and
// nothing in it is executed, spawned or included - there is no code path that
// could. `//` comments are tolerated outside strings, as in profiles.
//
//   {
//     "version": 1,                    // optional; must be 1
//     "targets": ["C:\\Users"],        // ... every scan-profile field is valid
//     "engine": "auto",                // ... and is validated by profile_check
//     "threads": 8,
//     "priority": "idle",
//     "exclude": ["*\\node_modules\\*"],
//     "only-ext": "", "only-newer": "", "only-owner": "",
//     "only-archive-bit": false, "include-meta": false,
//     "follow-reparse": false, "no-dedupe": false,
//     "export": {                      // default report written after a scan
//       "format": "csv",               // csv | json | html | pdf | xlsx | xml
//       "out": "C:\\reports\\daily.csv"
//     },
//     "schedule-minutes": 1440,        // schedule interval; 0 = not scheduled
//     "log-level": "info",             // "" (warn) | quiet | error | warn | info | debug
//     "eventlog": false                // errors also go to the Windows Event Log
//   }
//
// Unknown keys and wrong types are rejected with the field named AND the byte
// offset where the value sits ("threads: expected an integer ... (at byte 43)"),
// so a fleet can fix the file without opening a JSON editor. Malformed JSON is
// refused with the byte offset of the mistake.
//
// Precedence, highest first (mirrors the profile rule): every option the user
// actually typed on the command line wins over the settings file; every field
// the user did not type comes from the file. Whole fields are overridden, not
// appended to, so a run is always reproducible from one place.
#pragma once
#include <map>
#include <string>
#include <vector>
#include "profile.h"   // ScanProfile, ProfileOverrides, profile_check, overrides

namespace volundex {

// The settings a run carries before any command-line flag is merged in.
struct RunSettings {
    ScanProfile profile;              // every scan-profile field, validated by profile_check
    long long schedule_minutes = 0;   // "schedule-minutes": 0 = not scheduled
    std::string log_level;            // "", "quiet", "error", "warn"/"warning", "info" or "debug"
    bool eventlog = false;            // errors are also written to the Windows Event Log
    // Keys literally present in the parsed file, in document order. Used by the
    // policy layer to tell an explicit --settings attempt from a default, and
    // by `settings show` to name the source of each key. Empty for the
    // built-in defaults.
    std::vector<std::string> present_keys;
};

// Command-line values that override settings fields. Only options the user
// actually typed carry their has_* flag; the others are ignored so the file
// field stays in force. The profile flags ride inside ProfileOverrides and are
// applied by profile_apply_overrides, so both files share one code path.
struct RunSettingsOverrides {
    ProfileOverrides profile;
    bool has_schedule_minutes = false;
    long long schedule_minutes = 0;
    bool has_log_level = false;
    std::string log_level;
    bool has_eventlog = false;
    bool eventlog = false;
};

// Parses text (strict JSON plus `//` comments) and validates it. On failure
// err names the field, key or syntax mistake with the byte offset; out is
// untouched. Never reads a file, touches the network or writes anything.
bool runsettings_parse(const std::string& text, RunSettings& out, std::string& err);

// Reads path and parses it. A read failure (missing, locked) is reported with
// the path and the OS reason; a malformed file reports field + byte offset.
bool runsettings_parse_file(const std::string& path, RunSettings& out, std::string& err);

// Validates the values of an already-parsed settings object: the profile part
// through profile_check, the extras (schedule, log-level) here.
bool runsettings_check(const RunSettings& s, std::string& err);

// Explicit CLI flags win; settings fields the CLI left alone stay in force.
void runsettings_apply_overrides(RunSettings& s, const RunSettingsOverrides& o);

// The commented, ready-to-edit starter settings `volundex settings init` writes.
std::string runsettings_default_text();

// Writes runsettings_default_text() to path; refuses to overwrite an existing
// file, exactly like `volundex profile init`.
bool runsettings_write_default(const std::string& path, std::string& err);

// ------------------------------------------------- export / import / the store
// The canonical settings document: every allowed key, in the order of
// kProfileKeys + kSettingsKeys (runsettings.cpp), no comments. Export writes
// it; import re-reads it with the same parser and diagnostics as --settings,
// so the two directions are one schema, not two.
std::string runsettings_canonical_text(const RunSettings& s);

// Per-key differences between two settings objects, in canonical key order:
// "targets: [] -> [\"C:\\Users\"]", "threads: 0 -> 8", "eventlog: false ->
// true". Empty when the two are equal. Pure function over the values.
void runsettings_changes(const RunSettings& from, const RunSettings& to,
                         std::vector<std::string>& out);

// The active settings file: %LOCALAPPDATA%\Volundex\settings.json. Written by
// `volundex settings import --apply`, read back by `volundex settings export` and
// applied by every `volundex scan` that gets no explicit --settings/--profile.
// False with err when LOCALAPPDATA is unset.
bool runsettings_store_path(std::string& path, std::string& err);

// Writes `text` to path, replacing whatever is there (the caller decides
// whether overwriting is wanted: export refuses an existing destination
// itself). Returns false with err on any write problem and removes the
// partial file.
bool runsettings_write_text(const std::string& path, const std::string& text,
                            std::string& err);

// ------------------------------------------------------------ machine policy
// A machine-wide floor that user settings and --settings cannot weaken.
// Sources, highest precedence first:
//   (a) HKLM\SOFTWARE\Policies\Volundex registry values (REG_SZ or REG_DWORD)
//   (b) %ProgramFiles%\Volundex\policy.json (admin-writable)
//   (c) user settings (%LOCALAPPDATA%\Volundex\settings.json or --settings)
//   (d) built-in defaults
// Every policy key is a safe subset of the settings schema. Unknown keys and
// wrong types are refused with the same diagnostics as settings (key + byte
// offset for JSON). A malformed policy is a hard error, never ignored.
struct PolicySettings {
    bool has_engine = false;            std::string engine;
    bool has_threads = false;           long long threads = 0;
    bool has_priority = false;          std::string priority;
    bool has_excludes = false;          std::vector<std::string> excludes;
    bool has_only_ext = false;          std::string only_ext;
    bool has_only_newer = false;        std::string only_newer;
    bool has_only_owner = false;        std::string only_owner;
    bool has_only_archive_bit = false;  bool only_archive_bit = false;
    bool has_max_depth = false;         long long max_depth = 0;
    bool has_eventlog = false;          bool eventlog = false;
    bool has_schedule_minutes = false;  long long schedule_minutes = 0;
    // Whether `serve` may bind a non-loopback address. Default deny.
    bool has_allow_bind = false;        bool allow_bind = false;
    bool has_allow_delete = false;      bool allow_delete = true;
    bool has_allow_permanent_delete = false; bool allow_permanent_delete = true;

    bool any() const {
        return has_engine || has_threads || has_priority || has_excludes ||
               has_only_ext || has_only_newer || has_only_owner ||
               has_only_archive_bit || has_max_depth || has_eventlog ||
               has_schedule_minutes || has_allow_bind || has_allow_delete ||
               has_allow_permanent_delete;
    }
};

// Parses policy JSON (the same strict JSON + // comments reader as settings;
// unknown keys, wrong types and out-of-range values are refused with the key
// and byte offset). out is untouched on failure.
bool policy_parse(const std::string& text, PolicySettings& out, std::string& err);

// Reads and parses a policy JSON file. A malformed file names the file, the
// key (or syntax position) and the byte offset; a read failure names the path.
bool policy_parse_file(const std::string& path, PolicySettings& out, std::string& err);

// The policy.json path read at start: %ProgramFiles%\Volundex\policy.json.
// VOLUNDEX_POLICY_FILE overrides it only when the env hooks are allowed
// (in-process selftest armed it, or the process is elevated); "none" disables
// the file layer. Empty path means the file layer is disabled.
bool policy_file_path(std::string& path, std::string& err);

// Loads both machine policy sources and merges them: registry values win over
// the same key in policy.json. Missing sources are normal (no policy); a
// malformed source is a hard error (fail closed). VOLUNDEX_POLICY_REGISTRY
// overrides the registry location only when the env hooks are allowed
// ("none" or HKLM\... / HKCU\...).
bool policy_load(PolicySettings& out, std::string& err);

// Machine policy environment test hooks (VOLUNDEX_POLICY_FILE /
// VOLUNDEX_POLICY_REGISTRY). They are honoured only when the in-process
// selftest has armed them (process-global flag below, never settable from the
// environment or command line) or when the process is elevated (support /
// diagnostics escape hatch for an administrator). An unprivileged user cannot
// disable machine policy through the environment.
bool policy_process_elevated(void);
extern bool policy_test_hooks_armed;
bool policy_env_hooks_allowed(void);

// True when `user` (parsed from an explicit --settings file) explicitly sets a
// policy-controlled key to a value different from the policy. err names the
// policy key and both values. A user file that agrees with the policy, or only
// sets keys the policy does not control, is not a conflict.
bool policy_settings_conflict(const RunSettings& user, const PolicySettings& pol,
                              std::string& err);

// Effective settings after defaults -> user -> policy, plus the per-key source
// ("policy" | "user" | "default") for `volundex settings show`. max_depth and
// allow_bind are policy-only keys (not part of the settings file schema).
struct PolicyEffective {
    RunSettings values;
    int max_depth = 0;
    bool allow_bind = false;             // default deny
    bool allow_delete = true;            // policy can only take it away
    bool allow_permanent_delete = true;  // false too when allow_delete is false
    std::map<std::string, std::string> source;   // canonical key -> policy|user|default
};

void policy_resolve(const RunSettings& user, const PolicySettings& pol,
                    PolicyEffective& out);

// Pure-function parse/validate/override cases; touches no files, needs no
// elevation, writes nothing, so the suite passes from a read-only directory.
bool runsettings_selftest(std::string& report);

} // namespace volundex
