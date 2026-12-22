// Volundex - scan profiles: a versionable JSON description of one scan
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>
#include <vector>

namespace volundex {

// ---------------------------------------------------------------------------
// Scan profile schema ("volundex scan --profile FILE.json")
// ---------------------------------------------------------------------------
// A profile is a JSON document a fleet can put under version control: the same
// paths, excludes, filters and exports for every run, with no hand-assembled
// command line. It is pure data: every value is read as a string, number or
// boolean, and nothing in the file is executed, spawned, included or
// interpreted as a command - there is no code path that could.
//
// The parser accepts strict JSON plus `//` comments (to end of line, never
// inside a string), so the profile `init` writes can carry editable notes and
// still validate with `volundex profile check`.
//
// {
//   "targets": ["C:\\Users", "D:\\Projects\\*", "all-fixed"],
//                     // required, non-empty. Paths, top-level wildcards (one
//                     // level per wildcard component, directories only) or the
//                     // magic "all-fixed" (every fixed local drive).
//   "engine": "auto", // optional: auto | mft | walk (default auto)
//   "threads": 8,     // optional integer >= 0; 0 or absent = all cores
//   "priority": "idle",
//                     // optional: idle | lowest | normal | above | highest
//   "exclude": ["*\\node_modules\\*"],
//                     // optional list of globs the walker never descends into
//   "only-ext": "jpg,png",
//                     // optional CSV of extensions to keep
//   "only-newer": "30d",
//                     // optional age: N, Nd, Nw, Nm or Ny
//   "only-owner": "DOMAIN\\user",
//                     // optional owner glob (case-insensitive)
//   "only-archive-bit": true,
//                     // optional: keep only files with the archive bit set
//   "include-meta": false,
//                     // optional: include NTFS metafiles ($MFT, $Bitmap, ...)
//   "follow-reparse": false,
//                     // optional: descend into junctions/symlinks
//   "no-dedupe": false,
//                     // optional: count hardlinked names on disk twice
//   "export": {       // optional block: one report written after the scan
//     "format": "csv",          // required when the block is configured:
//                               // csv | json | html | pdf | xlsx | xml
//     "out": "C:\\reports\\daily.csv",
//                               // required: where the report is written
//     "columns": "name,size,owner",
//                               // optional report column selection
//     "depth": 3,               // optional: rows at level <= N (root is 0)
//     "min-size": "10M",        // optional: keep rows of at least this size
//     "elements": "folders"     // optional: all | folders | files
//   }
// }
//
// Unknown keys are rejected with the key named (typo protection), wrong types
// are rejected with the field path ("threads: expected an integer"), and an
// empty "targets" list is rejected. The same validation runs after
// command-line overrides, so a bad CLI value fails exactly like a bad
// profile value.
//
// Precedence: an option the user actually typed on the command line wins over
// the profile field; every option the user did not type comes from the
// profile. Whole fields are overridden (a --exclude on the command line
// replaces the profile's exclude list, it does not append to it), so a run is
// always reproducible from one place.
// ---------------------------------------------------------------------------

// The optional "export" block.
struct ProfileExport {
    std::string format;    // csv|json|html|pdf|xlsx|xml; empty = no export
    std::string out;       // destination file
    std::string columns;   // CSV of report columns; empty = writer default
    long long depth = 0;   // rows at level <= depth; 0 = unlimited
    std::string min_size;  // K/M/G/T size string; empty = no minimum
    std::string elements;  // all|folders|files; empty = all
};

struct ScanProfile {
    std::vector<std::string> targets;
    std::string engine;     // "", "auto", "mft" or "walk" ("" = auto)
    long long threads = 0;  // 0 = hardware concurrency
    std::string priority;   // "", or idle|lowest|normal|above|highest
    std::vector<std::string> excludes;
    std::string only_ext;   // CSV of extensions; empty = no filter
    std::string only_newer; // age string; empty = no filter
    std::string only_owner; // owner glob; empty = no filter
    bool only_archive_bit = false;
    bool include_meta = false;
    bool follow_reparse = false;
    bool no_dedupe = false;
    ProfileExport exp;
};

// Command-line values that override profile fields. Only options the user
// actually typed carry their has_* flag; the others are ignored by
// profile_apply_overrides so the profile field stays in force.
struct ProfileOverrides {
    bool has_targets = false;
    std::vector<std::string> targets;
    bool has_engine = false;
    std::string engine;
    bool has_threads = false;
    long long threads = 0;
    bool has_priority = false;
    std::string priority;
    bool has_excludes = false;
    std::vector<std::string> excludes;
    bool has_only_ext = false;
    std::string only_ext;
    bool has_only_newer = false;
    std::string only_newer;
    bool has_only_owner = false;
    std::string only_owner;
    bool has_only_archive_bit = false;
    bool only_archive_bit = false;
    bool has_include_meta = false;
    bool include_meta = false;
    bool has_follow_reparse = false;
    bool follow_reparse = false;
    bool has_no_dedupe = false;
    bool no_dedupe = false;
    bool has_format = false;
    std::string format;
    bool has_out = false;
    std::string out;
    bool has_columns = false;
    std::string columns;
    bool has_depth = false;
    long long depth = 0;
    bool has_min_size = false;
    std::string min_size;
    bool has_elements = false;
    std::string elements;
};

// ---------------------------------------------------------------------------
// Scheduler task plan (parity rows 203/209/211): one JSON document
// per scheduled task, written beside the task definition by `volundex schedule`
// and executed by `volundex run --plan FILE`. It composes the command line the
// task runs: target, schedule, snapshot, export plan, retention, optional
// comparison baseline and formatting options. Pure data, same parser posture
// as a scan profile (unknown keys rejected, no execution).
// ---------------------------------------------------------------------------
struct SchedulePlan {
    std::string name = "Volundex nightly scan";
    std::string path;                    // target directory/volume
    std::string time = "02:00";          // HH:MM local time
    bool weekly = false;
    std::string day = "SUN";             // SUN..SAT when weekly
    long long every_minutes = 0;         // repeat every N minutes instead of daily/weekly (0 = off)
    std::string snapshot;                // .volundex snapshot destination; empty = none
    std::vector<std::string> exports;    // csv|json|html|pdf|xlsx|xml|text
    std::string export_dir;              // directory for the exports
    std::string export_out;              // single export destination file (--out); empty = use export_dir + slug
    long long keep = 0;                  // retained export files per format (0 = keep all)
    std::string compare;                 // saved scan (.volundex/.xml/.sqlite) baseline
    std::string title;                   // report title
    std::string separator;               // text separator: tab|comma|semicolon|space
    std::string columns;                 // report column selection
    long long depth = 0;
    std::string min_size;
    std::string elements;                // all|folders|files
    bool nogui = false;                  // detach/hide the console window
    bool date_names = false;             // add -YYYYMMDD-HHMMSS to export file names
};

bool schedule_plan_parse(const std::string& text, SchedulePlan& out, std::string& err);
std::string schedule_plan_json(const SchedulePlan& p);
bool schedule_plan_check(const SchedulePlan& p, std::string& err);

// Parses text (strict JSON plus `//` comments) into out and validates it.
// On failure err names the field, key or line/column; out is untouched.
bool profile_parse(const std::string& text, ScanProfile& out, std::string& err);

// Validates the values of an already-parsed profile. Runs again after
// profile_apply_overrides so a bad CLI value fails the same way.
bool profile_check(const ScanProfile& p, std::string& err);

// Explicit CLI flags win, profile fields survive everything the user left out.
void profile_apply_overrides(ScanProfile& p, const ProfileOverrides& o);

// The commented, ready-to-edit starter profile `volundex profile init` writes.
std::string profile_default_text();

// Writes profile_default_text() to path; refuses to overwrite an existing file.
bool profile_write_default(const std::string& path, std::string& err);

// Pure-function parse/validate/override cases; touches no files, needs no
// elevation, so the suite passes from a read-only working directory.
bool profile_selftest(std::string& report);

} // namespace volundex
