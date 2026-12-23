// Volundex - Linux command line entry point
// SPDX-License-Identifier: Apache-2.0
//
// The Windows CLI (src/main.cpp) owns the reference semantics; this file is
// the Linux front end over the same public APIs (common.h, query.h,
// snapshot.h, compare.h, report.h, textreport.h, history.h, api.h, ...).
// Everything that only exists on Windows (the NTFS/MFT engine, VSS shadow
// copies, the USN journal, the service host, printing, SMB shares) is refused
// by name with "not supported on Linux" and exit code 2 rather than being
// silently ignored.
#include "common.h"
#include "audit.h"
#include "compare.h"
#include "content.h"
#include "volundex_version.h"
#include "dupfolders.h"
#include "history.h"
#include "http.h"
#include "native_path.h"
#include "api.h"
#include "profile.h"
#include "query.h"
#include "report.h"
#include "runsettings.h"
#include "snapshot.h"
#include "textreport.h"
#include "xls.h"
#include "xmlio.h"
#include "sqlite_out.h"
#include "targets.h"
#include "assets.h"
#include "selftest_linux.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sys/utsname.h>
#include <unistd.h>

namespace volundex {
namespace {

namespace fs = std::filesystem;

void banner();

// ------------------------------------------------------------------ arguments
// What each command understands. An option that a command does not read is an
// error, not a no-op: `scan --csv out.csv` used to exit 0 without writing a
// file, because the name was known but nothing acted on it.
struct CommandOptions {
    const char* command;
    bool scans;                          // takes the shared scan options too
    std::vector<const char*> own;
};

const std::vector<const char*>& scan_option_names() {
    static const std::vector<const char*> names = {
        "engine", "exclude", "excludes", "exclude-query", "only-ext", "only-newer",
        "only-created", "follow", "follow-reparse", "threads", "no-dedupe", "priority",
    };
    return names;
}

const std::vector<CommandOptions>& command_options() {
    static const std::vector<CommandOptions> table = {
        {"scan", true,
         {"json", "csv", "html", "pdf", "xlsx", "xml", "text", "format", "out", "separator",
          "columns", "depth", "elements", "min-size", "min_size", "no-headers", "sort", "title",
          "units", "compare", "snapshot", "top", "fail-over", "no-history", "profile", "settings",
          "log-level"}},
        {"du", true, {"top", "json", "csv", "html"}},
        {"top", true, {"top", "count", "limit", "min-size", "json", "csv", "html"}},
        {"find", true,
         {"name", "search", "query", "kind", "min-size", "older-than", "limit", "json", "author",
          "company", "camera", "software", "title", "content", "regex", "ext"}},
        {"dupes", true,
         {"by", "keep", "limit", "min-size", "folders", "no-verify", "max-dirs", "max-hash-mb",
          "json"}},
        {"unique", true, {"hash-budget-mb", "hash-cap", "json"}},
        {"snapshot", true, {"out", "json", "top"}},
        {"diff", false, {"top"}},
        {"compare", true, {"json", "limit", "min-delta"}},
        {"history", false, {"path", "limit", "svg", "html"}},
        {"export", false,
         {"format", "out", "view", "limit", "columns", "compare", "depth", "elements", "min-size",
          "min_size", "no-headers", "separator", "sheet", "sheets", "append", "outline", "sort",
          "title", "units"}},
        {"serve", false,
         {"port", "bind", "data-dir", "token", "token-file", "no-token", "open", "no-history", "log-level"}},
        {"doctor", false, {"data-dir"}},
        {"profile", false, {"out"}},
        {"settings", false, {"json", "settings", "out", "from", "apply"}},
        {"selftest", false, {}},
    };
    return table;
}

bool option_is_global(const std::string& k) {
    return k == "help" || k == "h" || k == "version" || k == "quiet";
}

bool option_known(const std::string& k) {
    if (option_is_global(k)) return true;
    for (const char* n : scan_option_names())
        if (k == n) return true;
    for (const CommandOptions& c : command_options())
        for (const char* n : c.own)
            if (k == n) return true;
    return false;
}

// True when `command` acts on option `k`. Unknown commands answer true: they
// are refused later, by name.
bool option_applies(const std::string& command, const std::string& k) {
    if (option_is_global(k)) return true;
    for (const CommandOptions& c : command_options()) {
        if (command != c.command) continue;
        if (c.scans)
            for (const char* n : scan_option_names())
                if (k == n) return true;
        for (const char* n : c.own)
            if (k == n) return true;
        return false;
    }
    return true;
}

// Options that must not swallow the positional argument after them.
bool flag_takes_no_value(const std::string& key) {
    static const char* const names[] = {
        "help", "h", "version", "quiet", "follow", "follow-reparse", "no-dedupe",
        "folders", "no-verify", "no-headers", "no-token", "open",
        "no-history", "regex", "apply", "append", "outline",
        "vss-create", "vss-keep", "usn", "vhd", "include-meta", "eventlog",
        "register-source", "register-context-menu", "unregister-context-menu",
        "machine", "print-only", "pause", "nogui",
    };
    for (const char* n : names)
        if (key == n) return true;
    return false;
}

struct Args {
    std::string command;
    std::vector<std::string> pos;
    std::map<std::string, std::vector<std::string>> opt;

    bool has(const std::string& k) const { return opt.count(k) != 0; }
    std::string get(const std::string& k, const std::string& def = {}) const {
        auto it = opt.find(k);
        return (it == opt.end() || it->second.empty()) ? def : it->second.back();
    }
    std::vector<std::string> all(const std::string& k) const {
        auto it = opt.find(k);
        return it == opt.end() ? std::vector<std::string>{} : it->second;
    }
    long long num(const std::string& k, long long def) const {
        const std::string v = get(k);
        if (v.empty()) return def;
        bool ok = false;
        const uint64_t n = parse_size(v, &ok);
        return ok ? (long long)n : def;
    }
};

// GNU-ish spelling, the same grammar the Windows CLI accepts: `--key value`,
// `--key=value`, flags without a value, `--` ends the options.
void parse_args(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
            std::string key = s.substr(2);
            std::string val;
            const size_t eq = key.find('=');
            if (eq != std::string::npos) {
                val = key.substr(eq + 1);
                key = key.substr(0, eq);
            }
            if (val.empty() && !flag_takes_no_value(key) && i + 1 < argc) {
                const std::string next = argv[i + 1];
                // A lone "-" is a value (standard output), not an option.
                if (next == "-" || next.empty() || next[0] != '-') {
                    val = next;
                    ++i;
                }
            }
            a.opt[key].push_back(val);
        } else if (s == "-h" || s == "--help") {
            a.opt["help"].push_back("");
        } else if (s == "-v") {
            a.opt["version"].push_back("");
        } else if (s == "--") {
            for (++i; i < argc; ++i) a.pos.push_back(argv[i]);
            break;
        } else {
            a.pos.push_back(s);
        }
    }
    if (!a.pos.empty()) {
        a.command = a.pos.front();
        a.pos.erase(a.pos.begin());
    }
}

bool text_options_from_args(const Args& a, TextOptions& to, std::string& err);

struct Unsupported {
    const char* name;
    const char* why;
};

// Commands that exist on Windows and have no meaning here. Refused before any
// option validation so the message names the feature, not some flag it takes.
const Unsupported kUnsupportedCommands[] = {
    {"refresh",  "applying the NTFS change journal (USN) is not supported on Linux"},
    {"schedule", "Windows Task Scheduler integration is not supported on Linux"},
    {"run",      "scheduled scan plans are not supported on Linux"},
    {"service",  "the Windows service host is not supported on Linux"},
    {"shares",   "listing SMB shares is not supported on Linux"},
    {"drives",   "drive-letter enumeration is not supported on Linux"},
    {"watch",    "the filesystem watch command is not supported on Linux"},
    {"print",    "printing is not supported on Linux"},
    {"chart",    "chart image export is not supported in this Linux build"},
    {"zip",      "the zip report bundle is not supported in this Linux build"},
    {"open",     "the Windows shell open command is not supported on Linux"},
    {"excludes", "the global typed exclude store is not supported on Linux"},
    {"bench",    "the bench command is not supported in this Linux build"},
    {"delete",   "deleting is only available on Windows"},
};

// Options that ask for a Windows-only facility. Refused with exit 2.
const Unsupported kUnsupportedOptions[] = {
    {"vss-create",  "VSS snapshot creation is not supported on Linux"},
    {"vss-keep",    "VSS snapshot creation is not supported on Linux"},
    {"usn",         "USN journal checkpoints are not supported on Linux"},
    {"vhd",         "VHD/VHDX image scanning is not supported on Linux"},
    {"include-meta", "NTFS metafiles are not supported on Linux"},
    {"only-archive-bit", "the Windows archive attribute is not supported on Linux"},
    {"only-owner",  "filtering on the file owner is not supported on Linux"},
    {"eventlog",    "the Windows Event Log is not supported on Linux"},
    {"register-source", "the Windows Event Log is not supported on Linux"},
    {"register-context-menu", "the Explorer context menu is not supported on Linux"},
    {"unregister-context-menu", "the Explorer context menu is not supported on Linux"},
    {"machine",     "the Explorer context menu is not supported on Linux"},
    {"print-only",  "the Explorer context menu is not supported on Linux"},
    {"pause",       "the console pause (Explorer menu) is not supported on Linux"},
    {"nogui",       "detaching from the console is not supported on Linux"},
};

// ------------------------------------------------------------------- helpers
std::string lower_ascii(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

bool ends_with_ci(const std::string& s, const char* suf) {
    const size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char a = (unsigned char)s[s.size() - n + i];
        const unsigned char b = (unsigned char)suf[i];
        if (tolower(a) != tolower(b)) return false;
    }
    return true;
}

std::string host_name() {
    char buf[256] = {0};
    if (gethostname(buf, sizeof buf - 1) != 0) return {};
    return std::string(buf);
}

// Where the API, the history and the audit log keep their files.
std::string default_data_dir() { return linux_data_dir(); }

std::string snapshots_dir(const std::string& data) { return data + "/snapshots"; }

// A path for a person to read: the file's own bytes, so it can be pasted into a
// shell. On a terminal a control character becomes '?', as in ls, because a
// file name must not be able to move the cursor or recolour the screen.
std::string shown_path(const std::string& path) {
    std::string s = utf8_to_native(path);
    static const bool tty = isatty(STDOUT_FILENO) != 0;
    if (tty)
        for (char& c : s)
            if ((unsigned char)c < 0x20 || c == 0x7F) c = '?';
    return s;
}

bool read_bytes(const std::string& path, std::string& out, std::string& err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    out.clear();
    char buf[65536];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    const bool bad = ferror(f) != 0;
    fclose(f);
    if (bad) {
        err = "cannot read " + path;
        return false;
    }
    return true;
}

int write_out_file(const std::string& path, const std::string& s) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        fprintf(stderr, "error: cannot write %s\n", path.c_str());
        return 1;
    }
    const size_t n = fwrite(s.data(), 1, s.size(), f);
    const bool bad = n != s.size();
    if (fclose(f) != 0 || bad) {
        fprintf(stderr, "error: cannot write %s\n", path.c_str());
        return 1;
    }
    return 0;
}

// JSON document to stdout (no trailing noise) or to FILE with a note.
int emit_doc(const std::string& file, const std::string& doc) {
    if (file.empty()) {
        fwrite(doc.data(), 1, doc.size(), stdout);
        if (doc.empty() || doc.back() != '\n') fputc('\n', stdout);
        return 0;
    }
    const int rc = write_out_file(file, doc);
    if (rc == 0) printf("Wrote %s (%zu bytes)\n", file.c_str(), doc.size());
    return rc;
}

// ------------------------------------------------------------------ paths
// An existing directory, made absolute and normalised. No trailing separator
// (except for "/"), so the walker and the tree root agree on one spelling.
bool resolve_dir(const std::string& in, std::string& out, std::string& err) {
    out.clear();
    if (in.empty()) {
        err = "empty path";
        return false;
    }
    std::error_code ec;
    fs::path p(in);
    fs::path abs = fs::absolute(p, ec);
    if (ec) {
        err = "cannot resolve " + in + ": " + ec.message();
        return false;
    }
    abs = abs.lexically_normal();
    std::string s = abs.string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    std::error_code sec;
    const fs::file_status st = fs::status(s, sec);
    if (sec || !fs::exists(st)) {
        err = "cannot read " + s + ": " + (sec ? sec.message() : std::string("No such file or directory"));
        return false;
    }
    if (!fs::is_directory(st)) {
        err = s + " is not a directory";
        return false;
    }
    out = s;
    return true;
}

// a is b itself or lies inside b. Both are normalised absolute paths.
bool path_within(const std::string& a, const std::string& b) {
    if (a.size() < b.size()) return false;
    if (a.compare(0, b.size(), b) != 0) return false;
    if (a.size() == b.size()) return true;
    if (b == "/") return true;
    return a[b.size()] == '/';
}

bool resolve_paths(const std::vector<std::string>& raw, std::vector<std::string>& out,
                   std::string& err) {
    out.clear();
    for (const std::string& r : raw) {
        std::string abs;
        if (!resolve_dir(r, abs, err)) return false;
        bool dup = false;
        for (const std::string& p : out)
            if (p == abs) dup = true;
        if (!dup) out.push_back(abs);
    }
    return true;
}

// Two targets where one contains the other would count the same files twice.
bool check_overlap(const std::vector<std::string>& paths, std::string& err) {
    for (size_t i = 0; i < paths.size(); ++i) {
        for (size_t j = 0; j < paths.size(); ++j) {
            if (i == j) continue;
            if (path_within(paths[i], paths[j])) {
                err = paths[i] + " is inside " + paths[j] +
                      " - drop the nested path; scanning " + paths[j] +
                      " already covers it, and keeping both would count the same files twice";
                return false;
            }
        }
    }
    return true;
}

// ------------------------------------------------------------------ sizes/ages
// "30", "30d", "6w", "3m", "1y" -> days. Zero or unparsable -> 0.
long long age_days(const std::string& s) {
    if (s.empty()) return 0;
    long long n = 0;
    size_t i = 0;
    while (i < s.size() && isdigit((unsigned char)s[i])) n = n * 10 + (s[i++] - '0');
    if (n <= 0) return 0;
    const char u = i < s.size() ? (char)tolower((unsigned char)s[i]) : 'd';
    switch (u) {
        case 'w': return n * 7;
        case 'm': return n * 30;
        case 'y': return n * 365;
        default:  return n;
    }
}

// "--only-ext jpg, .png" -> one entry per extension. Dots and spaces are left
// to IncludeOnly's normaliser.
void parse_ext_list(const std::string& csv, std::vector<std::string>& out) {
    size_t i = 0;
    while (i <= csv.size()) {
        const size_t j = csv.find(',', i);
        std::string one = csv.substr(i, j == std::string::npos ? std::string::npos : j - i);
        const size_t b = one.find_first_not_of(" \t.");
        const size_t e = one.find_last_not_of(" \t");
        one = (b == std::string::npos) ? std::string() : one.substr(b, e - b + 1);
        if (!one.empty()) out.push_back(one);
        if (j == std::string::npos) break;
        i = j + 1;
    }
}

void parse_csv_list(const std::string& csv, std::vector<std::string>& out) {
    size_t i = 0;
    while (i <= csv.size()) {
        const size_t j = csv.find(',', i);
        std::string one = csv.substr(i, j == std::string::npos ? std::string::npos : j - i);
        const size_t b = one.find_first_not_of(" \t");
        const size_t e = one.find_last_not_of(" \t");
        one = (b == std::string::npos) ? std::string() : one.substr(b, e - b + 1);
        if (!one.empty()) out.push_back(one);
        if (j == std::string::npos) break;
        i = j + 1;
    }
}

// The walker clamps its worker pool to 1..64; report the count actually used.
int effective_scan_threads(int requested) {
    const int t = requested > 0 ? requested : (int)std::thread::hardware_concurrency();
    return std::clamp(t, 1, 64);
}

// exit 2 is "configuration refused", 1 is "the run failed".
int scan_fail_code(const std::string& err) {
    if (err.rfind("engine:", 0) == 0 || err.rfind("--engine ", 0) == 0 ||
        err.rfind("exclude-query:", 0) == 0 || err.rfind("policy ", 0) == 0 ||
        err.rfind("not supported on Linux", 0) == 0)
        return 2;
    if (err.find("is not supported on Linux") != std::string::npos) return 2;
    return 1;
}

// One path or several; several are joined under one root (src/multiscan.cpp).
bool scan_all(const std::vector<std::string>& paths, const ScanOptions& base, Tree& tree,
              ScanResult& res, ScanStats& st, std::vector<RootTotal>& per_root,
              std::string& err) {
    std::vector<std::wstring> wide;
    for (const std::string& p : paths) wide.push_back(native_to_wide(p));
    st.reset();
    if (scan_targets(wide, base, tree, st, res, &per_root, nullptr)) return true;
    err = res.error.empty() ? "the scan failed" : res.error;
    return false;
}

// ------------------------------------------------------------ machine policy
// Same rules as the Windows CLI: /etc/volundex/policy.json is the administrator's
// word. A flag that contradicts a policy key is refused by name, and the policy
// value is applied last so nothing can weaken it.
std::vector<std::string> excludes_from_args(const Args& a) {
    std::vector<std::string> v;
    for (const std::string& e : a.all("exclude")) v.push_back(e);
    for (const std::string& csv : a.all("excludes")) parse_csv_list(csv, v);
    return v;
}

bool policy_cli_conflict(const Args& a, const PolicySettings& pol, std::string& err) {
    auto fail = [&](const char* key, const std::string& pv, const std::string& uv) {
        err = "policy key '" + std::string(key) + "' is enforced by machine policy (" + pv +
              ") and cannot be overridden on the command line (" + uv + ")";
        return true;
    };
    auto list = [](const std::vector<std::string>& v) {
        std::string o = "[";
        for (size_t i = 0; i < v.size(); ++i) o += (i ? ", \"" : "\"") + v[i] + "\"";
        return o + "]";
    };
    if (pol.has_engine && a.has("engine") && a.get("engine") != pol.engine)
        return fail("engine", pol.engine, a.get("engine"));
    if (pol.has_threads && a.has("threads") && a.num("threads", 0) != pol.threads)
        return fail("threads", std::to_string(pol.threads), a.get("threads"));
    if (pol.has_priority && a.has("priority") && a.get("priority") != pol.priority)
        return fail("priority", pol.priority, a.get("priority"));
    if (pol.has_excludes && (a.has("exclude") || a.has("excludes")) &&
        excludes_from_args(a) != pol.excludes)
        return fail("exclude", list(pol.excludes), list(excludes_from_args(a)));
    if (pol.has_only_ext && a.has("only-ext") && a.get("only-ext") != pol.only_ext)
        return fail("only-ext", pol.only_ext, a.get("only-ext"));
    if (pol.has_only_newer && a.has("only-newer") && a.get("only-newer") != pol.only_newer)
        return fail("only-newer", pol.only_newer, a.get("only-newer"));
    return false;
}

// ScanOptions from the profile (or settings file), the command line over it and
// the machine policy over both. The caller resolves the paths.
bool scan_options_from_args(const Args& a, ScanOptions& o, std::string& err,
                            const ScanProfile* prof = nullptr) {
    o = ScanOptions{};
    PolicySettings pol;
    if (!policy_load(pol, err)) return false;
    if (policy_cli_conflict(a, pol, err)) return false;

    std::string engine = a.has("engine") ? a.get("engine")
                         : prof && !prof->engine.empty() ? prof->engine : std::string("auto");
    if (pol.has_engine) engine = pol.engine;
    if (engine == "auto" || engine == "walk") {
        o.engine = "walk";
    } else if (engine == "mft" || engine == "vhd") {
        err = "--engine " + engine + ": not supported on Linux (only --engine walk is available)";
        return false;
    } else {
        err = "engine: expected auto or walk on Linux (got '" + engine + "')";
        return false;
    }
    o.threads = (int)std::max<long long>(0, a.num("threads", prof ? prof->threads : 0));
    if (pol.has_threads) o.threads = (int)pol.threads;
    o.follow_reparse = a.has("follow") || a.has("follow-reparse") || (prof && prof->follow_reparse);
    o.dedupe_hardlinks = !a.has("no-dedupe") && !(prof && prof->no_dedupe);
    if (a.has("exclude") || a.has("excludes")) o.excludes = excludes_from_args(a);
    else if (prof) o.excludes = prof->excludes;
    if (pol.has_excludes) o.excludes = pol.excludes;
    o.exclude_query = a.get("exclude-query");

    std::vector<std::string> exts;
    if (a.has("only-ext")) exts = a.all("only-ext");
    else if (prof && !prof->only_ext.empty()) exts = {prof->only_ext};
    if (pol.has_only_ext) exts = {pol.only_ext};
    for (const std::string& csv : exts) parse_ext_list(csv, o.include_only.exts);
    std::string newer = a.has("only-newer") ? a.get("only-newer")
                                            : (prof ? prof->only_newer : std::string());
    if (pol.has_only_newer) newer = pol.only_newer;
    o.include_only.newer_days = age_days(newer);
    o.include_only.newer_created_days = age_days(a.get("only-created"));
    if (pol.has_max_depth) o.max_depth = (int)pol.max_depth;

    // A file that asks for a filter this platform cannot apply must not scan as
    // if the filter were in force.
    const bool owner = pol.has_only_owner ? !pol.only_owner.empty()
                                          : prof && !prof->only_owner.empty();
    const bool archive = pol.has_only_archive_bit ? pol.only_archive_bit
                                                  : prof && prof->only_archive_bit;
    const char* unsupported = owner ? "only-owner"
                              : archive ? "only-archive-bit"
                              : prof && prof->include_meta ? "include-meta" : nullptr;
    if (unsupported) {
        err = std::string("the setting '") + unsupported + "' is not supported on Linux";
        return false;
    }

    std::string prio = a.has("priority") ? a.get("priority")
                                         : (prof ? prof->priority : std::string());
    if (pol.has_priority) prio = pol.priority;
    if (!prio.empty() || a.has("priority")) {
        std::string perr;
        const int p = targets_priority(prio, perr);
        if (!perr.empty() || p > 0) {
            err = "priority '" + prio + "' is not supported on Linux (use idle, lowest or normal)";
            return false;
        }
        ScanPriority lower(p);   // lowers the process; the scan threads inherit it
    }
    return true;
}

ProfileOverrides overrides_from_args(const Args& a) {
    ProfileOverrides ov;
    if (a.has("engine")) { ov.has_engine = true; ov.engine = a.get("engine"); }
    if (a.has("threads")) { ov.has_threads = true; ov.threads = a.num("threads", 0); }
    if (a.has("priority")) { ov.has_priority = true; ov.priority = a.get("priority"); }
    if (a.has("exclude") || a.has("excludes")) {
        ov.has_excludes = true;
        ov.excludes = excludes_from_args(a);
    }
    if (a.has("only-ext")) { ov.has_only_ext = true; ov.only_ext = a.get("only-ext"); }
    if (a.has("only-newer")) { ov.has_only_newer = true; ov.only_newer = a.get("only-newer"); }
    if (a.has("follow") || a.has("follow-reparse")) {
        ov.has_follow_reparse = true;
        ov.follow_reparse = true;
    }
    if (a.has("no-dedupe")) { ov.has_no_dedupe = true; ov.no_dedupe = true; }
    for (const char* f : {"json", "csv", "html", "pdf", "xlsx", "xml"}) {
        if (!a.has(f)) continue;
        ov.has_format = true;
        ov.format = f;
        ov.has_out = true;   // "-" stands for standard output here
        ov.out = a.get(f).empty() ? a.get("out", "-") : a.get(f);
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

// --profile FILE, else --settings FILE, else the settings that
// `volundex settings import --apply` made active. Returns 0, or the exit code
// after printing why the file was refused.
int load_scan_profile(const Args& a, ScanProfile& prof, bool& have, std::string& log_level) {
    have = false;
    std::string err, source, label;
    if (a.has("profile")) {
        source = a.get("profile");
        label = "profile";
        if (source.empty()) {
            fprintf(stderr, "error: --profile needs the path of a JSON profile file\n");
            return 2;
        }
        std::string bytes;
        if (!read_bytes(source, bytes, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
        if (!profile_parse(bytes, prof, err)) {
            fprintf(stderr, "error: profile %s: %s\n", source.c_str(), err.c_str());
            return 2;
        }
    } else {
        label = "settings";
        if (a.has("settings")) {
            source = a.get("settings");
            if (source.empty()) {
                fprintf(stderr, "error: --settings needs the path of a JSON settings file\n");
                return 2;
            }
        } else {
            std::string serr;
            if (!runsettings_store_path(source, serr)) return 0;   // no per-user location
            std::error_code ec;
            if (!fs::exists(source, ec)) return 0;
        }
        RunSettings rs;
        if (!runsettings_parse_file(source, rs, err) || !runsettings_check(rs, err)) {
            fprintf(stderr, "error: settings %s: %s\n", source.c_str(), err.c_str());
            if (!a.has("settings"))
                fprintf(stderr, "       volundex settings reset removes the file and puts the "
                                "defaults back in force\n");
            return 2;
        }
        prof = rs.profile;
        log_level = rs.log_level;
        if (rs.eventlog)
            fprintf(stderr, "note: \"eventlog\" in %s has no effect on Linux\n", source.c_str());
    }
    have = true;
    profile_apply_overrides(prof, overrides_from_args(a));
    ScanProfile tmp = prof;   // targets may come from the command line instead
    if (tmp.targets.empty()) tmp.targets.push_back("(command line decides)");
    if (!profile_check(tmp, err)) {
        fprintf(stderr, "error: %s %s (after command-line overrides): %s\n", label.c_str(),
                source.c_str(), err.c_str());
        return 2;
    }
    const bool to_stdout = a.has("json") && (a.get("json").empty() || a.get("json") == "-");
    if (!a.has("quiet") && !to_stdout)
        printf("%s: %s\n", a.has("profile") ? "Profile" : "Settings", source.c_str());
    return 0;
}

int apply_log_level(const Args& a, const std::string& from_settings) {
    const std::string lvl = a.has("log-level") ? a.get("log-level") : from_settings;
    LogLevel lg = LogLevel::Warn;
    std::string err;
    if (!lvl.empty() && !log_level_from_string(lvl, lg, err)) {
        fprintf(stderr, "error: %slog-level: %s\n", a.has("log-level") ? "--" : "settings ",
                err.c_str());
        return 2;
    }
    log_set_level(lg);
    return 0;
}

void print_scan_summary(const Tree& tree, const ScanResult& res, const ScanStats& st) {
    printf("Done in %.2fs  %llu files, %llu folders, %s logical, %s on disk  (%s)\n",
           res.elapsed_s, (unsigned long long)res.files, (unsigned long long)res.dirs,
           human_bytes(res.bytes).c_str(), human_bytes(res.alloc).c_str(),
           res.engine_used.c_str());
    if (res.errors)
        printf("  %llu entries could not be read (access denied or vanished)\n",
               (unsigned long long)res.errors);
    if (res.depth_capped) {
        std::string note;
        {
            std::lock_guard<std::mutex> g(const_cast<ScanStats&>(st).err_mu);
            note = st.depth_note;
        }
        if (!note.empty()) fprintf(stderr, "warning: %s\n", note.c_str());
    }
    for (const std::string& w : res.warnings)
        fprintf(stderr, "warning: %s\n", w.c_str());
    if (st.links.load())
        printf("  %llu extra hardlink name(s) not counted twice (%s reclaimed from the total)\n",
               (unsigned long long)st.links.load(), human_bytes(st.link_saved.load()).c_str());
    const std::string cline = compression_summary_line(compression_summary(tree));
    if (!cline.empty()) printf("%s\n", cline.c_str());
}

void print_top_files(const Tree& tree, size_t count, uint64_t min_size) {
    auto files = largest_files(tree, std::max<size_t>(count * 4, 400));
    size_t shown = 0;
    printf("\n");
    for (const FileHit& f : files) {
        if (f.size < min_size) continue;
        if (shown++ >= count) break;
        printf("  %10s  %s  %s\n", human_bytes(f.size).c_str(), iso8601(f.mtime).c_str(),
               shown_path(f.path).c_str());
    }
    printf("\n");
}

// False when the account has no home directory and no override is set.
bool history_location_usable() { return linux_data_dir().rfind("/dev/null", 0) != 0; }

void record_history(const std::string& root, uint64_t size, uint64_t alloc, uint64_t files,
                    uint64_t dirs, bool quiet) {
    if (!history_location_usable()) return;
    const std::vector<HistoryPoint> prev = history_points(root, 1);
    if (!history_append(root, (int64_t)std::time(nullptr), size, alloc, files, dirs)) {
        if (!quiet)
            fprintf(stderr, "note: scan history was not recorded, %s is not writable\n",
                    history_path_utf8().c_str());
        return;
    }
    if (quiet) return;
    if (!prev.empty() && prev[0].ts > 0) {
        const long long d = (long long)size - (long long)prev[0].size;
        char when[32] = {0};
        const time_t t = (time_t)prev[0].ts;
        struct tm tmv {};
        localtime_r(&t, &tmv);
        strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
        printf("History %s %s since %s\n", d < 0 ? "-" : "+",
               human_bytes((uint64_t)(d < 0 ? -d : d)).c_str(), when);
    } else {
        printf("History first run recorded (%s)\n", history_path_utf8().c_str());
    }
}

ReportMeta make_meta(const Tree& tree, const char* engine, int64_t scanned = 0,
                     double elapsed = 0.0) {
    ReportMeta m;
    m.root = tree.path_of(tree.root);
    m.engine = engine ? engine : "";
    m.host = host_name();
    m.scanned_unix = scanned ? scanned : (int64_t)std::time(nullptr);
    m.elapsed_s = elapsed;
    return m;
}

std::string bar(double pct, char* buf, size_t n) {
    int filled = (int)(pct / 100.0 * 28.0 + 0.5);
    filled = std::clamp(filled, 0, 28);
    size_t k = 0;
    for (int i = 0; i < filled && k + 1 < n; ++i) buf[k++] = '#';
    for (int i = filled; i < 28 && k + 1 < n; ++i) buf[k++] = '.';
    buf[k] = 0;
    return std::string(buf);
}

// ------------------------------------------------------------------- loaders
enum class TreeFileKind { Snapshot, Xml, Sqlite };

// Any container Volundex can write: the .volundex snapshot, an XML export or a
// SQLite index export.
bool load_tree_file(const std::string& in, Tree& tree, std::string& err,
                    TreeFileKind* kind_out = nullptr, XmlMeta* xml_meta = nullptr,
                    SnapshotProvenance* prov = nullptr) {
    err.clear();
    if (kind_out) *kind_out = TreeFileKind::Snapshot;
    if (ends_with_ci(in, ".xml")) {
        std::string doc;
        if (!read_bytes(in, doc, err)) return false;
        if (kind_out) *kind_out = TreeFileKind::Xml;
        return xml_read(doc, tree, err, xml_meta);
    }
    if (ends_with_ci(in, ".sqlite") || ends_with_ci(in, ".sqlite3") || ends_with_ci(in, ".db")) {
        std::string bytes;
        if (!read_bytes(in, bytes, err)) return false;
        if (kind_out) *kind_out = TreeFileKind::Sqlite;
        return sqlite_read(bytes, tree, err);
    }
    return snapshot_load(in, tree, err, nullptr, prov);
}

bool wants_growth(const ReportOptions& o) {
    for (const std::string& c : o.columns) {
        const std::string lo = lower_ascii(c);
        if (lo == "growth" || lo == "pctgrowth") return true;
    }
    return false;
}

// ReportOptions from the shared parser (the same one the HTTP API uses).
bool report_opts_from_args(const Args& a, ReportOptions& o, std::string& err) {
    const std::string min_size = a.has("min-size") ? a.get("min-size") : a.get("min_size");
    return report_options_from_params(a.get("columns"), a.get("depth"), min_size,
                                     a.get("elements"), a.has("no-headers"), o, err,
                                     a.get("title"), a.get("units"), a.get("sort"));
}

bool add_baseline(const std::string& cpath, ReportOptions& o, std::string& err) {
    Tree base;
    std::string berr;
    if (!load_tree_file(cpath, base, berr)) {
        err = "--compare " + cpath + ": " + berr;
        return false;
    }
    auto bm = std::make_shared<std::unordered_map<std::string, uint64_t>>();
    bm->reserve(base.nodes.size() * 2 + 8);
    for (uint32_t i = 0; i < base.nodes.size(); ++i) (*bm)[base.path_of(i)] = base.nodes[i].size;
    o.baseline = bm;
    return true;
}

// Basic search box: case-insensitive substring, or a glob when * or ? is used.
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

bool find_kind_from_arg(const std::string& raw, bool& want_files, bool& want_dirs) {
    const std::string v = lower_ascii(raw);
    if (v == "files" || v == "file" || v == "f") { want_files = true; want_dirs = false; return true; }
    if (v == "folders" || v == "dirs" || v == "dir" || v == "d") { want_files = false; want_dirs = true; return true; }
    if (v == "both" || v == "all") { want_files = true; want_dirs = true; return true; }
    return false;
}

// One scan for du/top/dupes/unique/find, with the Windows "Scanning"/"Done"
// chatter unless `quiet`.
bool run_scan(const Args& a, Tree& tree, ScanResult& res, ScanStats& st, bool quiet,
              std::string& err, std::vector<std::string>* paths_out = nullptr) {
    std::vector<std::string> paths;
    ScanOptions o;
    if (!resolve_paths(a.pos, paths, err)) return false;
    if (paths.empty()) {
        err = "a path is required. Try `volundex --help`.";
        return false;
    }
    if (!scan_options_from_args(a, o, err)) return false;
    if (!check_overlap(paths, err)) return false;
    if (!quiet) {
        if (paths.size() == 1) {
            printf("Scanning %s  [engine walk, %d threads]\n", paths[0].c_str(),
                   effective_scan_threads(o.threads));
        } else {
            printf("Scanning %d paths:", (int)paths.size());
            for (const std::string& p : paths) printf(" %s", p.c_str());
            printf("  [engine walk, %d threads]\n", effective_scan_threads(o.threads));
        }
        fflush(stdout);
    }
    std::vector<RootTotal> per_root;
    if (!scan_all(paths, o, tree, res, st, per_root, err)) return false;
    if (paths_out) *paths_out = paths;
    if (!quiet) print_scan_summary(tree, res, st);
    return true;
}

// -------------------------------------------------------------------- scan
// Every report `scan` can write, in the order it writes them.
struct ScanReport {
    const char* format;
    std::string (*fn)(const Tree&, const ReportMeta&, const ReportOptions&);
};
const ScanReport kScanReports[] = {
    {"json", report_json}, {"csv", report_csv},   {"html", report_html}, {"pdf", report_pdf},
    {"xlsx", report_xlsx}, {"xml", report_xml},
    {"text", [](const Tree& t, const ReportMeta& m, const ReportOptions& o) {
         return report_text(t, m, o);
     }},
};

const ScanReport* scan_report(const std::string& format) {
    for (const ScanReport& r : kScanReports)
        if (format == r.format) return &r;
    return nullptr;
}

int cmd_scan(const Args& a) {
    ScanProfile prof;
    bool have_profile = false;
    std::string settings_log_level;
    if (const int rc = load_scan_profile(a, prof, have_profile, settings_log_level)) return rc;
    if (const int rc = apply_log_level(a, settings_log_level)) return rc;

    // Which reports to write, decided and checked before the scan: a missing
    // file name should fail in a second, not after an hour of walking. An empty
    // path means standard output, which only JSON may use.
    struct Write {
        const ScanReport* report;
        std::string path;
    };
    std::vector<Write> writes;
    for (const ScanReport& r : kScanReports) {
        if (!a.has(r.format)) continue;
        std::string p = a.get(r.format);
        if (p.empty() && !a.has("format")) p = a.get("out");
        writes.push_back({&r, p});
    }
    std::string fmt, fpath;
    if (a.has("format")) {
        fmt = lower_ascii(a.get("format"));
        fpath = a.get("out");
    } else if (have_profile && writes.empty() && !prof.exp.format.empty()) {
        fmt = prof.exp.format;
        fpath = prof.exp.out;
    }
    if (!fmt.empty()) {
        const ScanReport* r = scan_report(fmt);
        if (!r) {
            fprintf(stderr, "error: unknown export format '%s' (expected", fmt.c_str());
            for (const ScanReport& k : kScanReports) fprintf(stderr, " %s", k.format);
            fprintf(stderr, "; `volundex export` writes xls, sqlite and rtf from a snapshot)\n");
            return 2;
        }
        bool covered = false;
        for (const Write& w : writes) covered = covered || w.report == r;
        if (!covered) writes.push_back({r, fpath});
    } else if (a.has("out") && writes.empty()) {
        fprintf(stderr, "error: --out needs a report format, such as --csv or --format csv\n");
        return 2;
    }
    bool stdout_json = false;
    for (Write& w : writes) {
        if (w.path == "-") w.path.clear();
        if (!w.path.empty()) continue;
        if (std::string(w.report->format) != "json") {
            fprintf(stderr, "error: the %s export needs an output path (give the file after the "
                            "flag, or --out FILE)\n", w.report->format);
            return 2;
        }
        stdout_json = true;
    }
    const bool quiet = a.has("quiet") || stdout_json;

    std::vector<std::string> paths;
    ScanOptions o;
    std::string err;
    if (!a.pos.empty()) {
        if (!resolve_paths(a.pos, paths, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
    } else if (have_profile && !prof.targets.empty()) {
        std::vector<std::wstring> targets;
        if (!targets_resolve(prof.targets, targets, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        std::vector<std::string> raw;
        for (const std::wstring& t : targets) raw.push_back(wide_to_native(t));
        if (!resolve_paths(raw, paths, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
    }
    if (paths.empty()) {
        fprintf(stderr, "error: a path is required. Try `volundex --help`.\n");
        return 1;
    }
    if (!scan_options_from_args(a, o, err, have_profile ? &prof : nullptr)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    if (!check_overlap(paths, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    int fail_over_rc = 0;
    long long fail_over = a.num("fail-over", 0);

    // Report selection is validated before the scan: a bad --columns should
    // fail in a second, not after an hour of walking.
    ReportOptions ro;
    {
        const std::string cols = a.has("columns") ? a.get("columns") : prof.exp.columns;
        const std::string depth = a.has("depth") ? a.get("depth")
                                  : prof.exp.depth > 0 ? std::to_string(prof.exp.depth)
                                                       : std::string();
        const std::string mins = a.has("min-size") ? a.get("min-size")
                                 : a.has("min_size") ? a.get("min_size") : prof.exp.min_size;
        const std::string elems = a.has("elements") ? a.get("elements") : prof.exp.elements;
        if (!report_options_from_params(cols, depth, mins, elems, a.has("no-headers"), ro, err,
                                        a.get("title"), a.get("units"), a.get("sort"))) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
    }
    if (a.has("compare")) {
        if (a.get("compare").empty()) {
            fprintf(stderr, "error: --compare needs a saved scan file\n");
            return 2;
        }
        if (!add_baseline(a.get("compare"), ro, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
        // Without a column choice the comparison itself should be visible.
        if (ro.columns.empty() &&
            !report_set_columns("path,size,alloc,files,dirs,mtime,growth,pctgrowth", ro, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
    }
    if (wants_growth(ro) && !ro.baseline) {
        fprintf(stderr,
                "error: --columns growth/pctgrowth needs --compare FILE (an earlier "
                ".volundex or .xml export of the same tree)\n");
        return 2;
    }
    TextOptions text_opts;
    if (!text_options_from_args(a, text_opts, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    if (writes.empty()) {
        for (const char* k : {"columns", "depth", "elements", "min-size", "min_size", "no-headers",
                              "sort", "title", "units", "compare", "separator"}) {
            if (!a.has(k)) continue;
            fprintf(stderr, "error: --%s shapes a report; add one, such as --csv FILE\n", k);
            return 2;
        }
    }

    if (!quiet) {
        if (paths.size() == 1) {
            printf("Scanning %s  [engine walk, %d threads]\n", paths[0].c_str(),
                   effective_scan_threads(o.threads));
        } else {
            printf("Scanning %d paths:", (int)paths.size());
            for (const std::string& p : paths) printf(" %s", p.c_str());
            printf("  [engine walk, %d threads]\n", effective_scan_threads(o.threads));
        }
        fflush(stdout);
    }

    Tree tree;
    ScanResult res;
    ScanStats st;
    std::vector<RootTotal> per_root;
    if (!scan_all(paths, o, tree, res, st, per_root, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    if (!quiet) print_scan_summary(tree, res, st);

    if (a.has("snapshot")) {
        const std::string sp = a.get("snapshot");
        if (sp.empty()) {
            fprintf(stderr, "error: --snapshot needs an output file\n");
            return 2;
        }
        SnapshotProvenance prov;
        prov.refused_entries = res.refused;
        prov.depth_capped = res.depth_capped;
        prov.warnings = res.warnings;
        if (res.depth_capped) {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (!st.depth_note.empty()) prov.warnings.push_back(st.depth_note);
        }
        std::string serr;
        if (!snapshot_save(tree, sp, serr, UsnCheckpoint(), prov)) {
            fprintf(stderr, "error: %s\n", serr.c_str());
            return 1;
        }
        if (!quiet) printf("Snap  %s\n", sp.c_str());
    }

    if (!writes.empty()) {
        ReportMeta m = make_meta(tree, res.engine_used.c_str(), (int64_t)std::time(nullptr),
                                 res.elapsed_s);
        // Carry what the summary line showed: refused entries, the depth cap
        // and its note, so a report's reader can tell a truncated scan.
        m.warnings = res.warnings;
        if (res.depth_capped) {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (!st.depth_note.empty()) m.warnings.push_back(st.depth_note);
        }
        m.refused_entries = res.refused;
        m.depth_capped = res.depth_capped;
        for (const Write& w : writes) {
            const std::string format = w.report->format;
            const std::string doc = format == "text" ? report_text(tree, m, ro, text_opts)
                                                     : w.report->fn(tree, m, ro);
            if (doc.empty()) {
                fprintf(stderr, "error: the %s writer produced no output for this tree\n",
                        w.report->format);
                return 1;
            }
            if (w.path.empty()) {
                if (const int rc = emit_doc(std::string(), doc)) return rc;
            } else {
                if (const int rc = write_out_file(w.path, doc)) return rc;
                if (!quiet) printf("Wrote %s (%zu bytes)\n", w.path.c_str(), doc.size());
            }
        }
    }

    if (!a.has("no-history")) {
        const bool quiet_h = quiet;
        if (per_root.size() > 1) {
            for (const RootTotal& rt : per_root)
                record_history(wide_to_utf8(rt.path), rt.size, rt.alloc, rt.files, rt.dirs, quiet_h);
            if (!quiet_h)
                printf("History recorded for %d path(s) (%s)\n", (int)per_root.size(),
                       history_path_utf8().c_str());
        } else if (per_root.size() == 1) {
            const uint64_t total = tree.nodes[tree.root].size;
            record_history(tree.path_of(tree.root), total, tree.nodes[tree.root].alloc,
                           res.files, res.dirs, quiet_h);
        }
    }

    if (a.has("top") && !stdout_json) {
        const size_t n = (size_t)std::max<long long>(0, a.num("top", 10));
        print_top_files(tree, n, 0);
    }

    const uint64_t total = tree.nodes[tree.root].size;
    if (fail_over > 0 && (long long)total > fail_over) {
        fprintf(stderr, "threshold exceeded: %s > %s\n", human_bytes(total).c_str(),
                human_bytes((uint64_t)fail_over).c_str());
        fail_over_rc = 2;
    }
    return fail_over_rc;
}

// ---------------------------------------------------------------------- du
int cmd_du(const Args& a) {
    if (a.has("csv") || a.has("html")) {
        fprintf(stderr, "error: du does not support --csv/--html (use volundex scan "
                        "--csv/--html FILE or volundex export)\n");
        return 2;
    }
    const bool json = a.has("json");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!run_scan(a, tree, res, st, json || a.has("quiet"), err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    const Node& root = tree.nodes[tree.root];
    std::vector<uint32_t> kids;
    for (uint32_t c = root.first_child; c != Node::kNoNode; c = tree.nodes[c].next_sib)
        kids.push_back(c);
    std::sort(kids.begin(), kids.end(), [&](uint32_t x, uint32_t y) {
        return tree.nodes[x].size > tree.nodes[y].size;
    });
    const size_t top = (size_t)std::max<long long>(0, a.num("top", 30));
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
        j.end_arr();
        j.end_obj();
        return emit_doc(a.get("json") == "-" ? std::string() : a.get("json"), j.out);
    }
    printf("\n%s\n", shown_path(tree.path_of(tree.root)).c_str());
    for (size_t i = 0; i < kids.size() && i < top; ++i) {
        const Node& n = tree.nodes[kids[i]];
        const double pct = root.size ? 100.0 * (double)n.size / (double)root.size : 0.0;
        char b[64];
        printf("  %10s %5.1f%% [%s] %s%s\n", human_bytes(n.size).c_str(), pct,
               bar(pct, b, sizeof b).c_str(), shown_path(tree.utf8_name(kids[i])).c_str(),
               n.is_dir() ? "/" : "");
    }
    printf("  %10s 100.0%% %s items in %s\n\n", human_bytes(root.size).c_str(),
           std::to_string(root.files).c_str(), shown_path(tree.path_of(tree.root)).c_str());
    return 0;
}

// --------------------------------------------------------------------- top
int cmd_top(const Args& a) {
    if (a.has("csv") || a.has("html")) {
        fprintf(stderr, "error: top does not support --csv/--html (use volundex scan "
                        "--csv/--html FILE or volundex export)\n");
        return 2;
    }
    const bool json = a.has("json");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!run_scan(a, tree, res, st, json || a.has("quiet"), err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    const uint64_t min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 0));
    size_t count = 40;
    if (a.has("top")) count = (size_t)std::max<long long>(0, a.num("top", 40));
    else if (a.has("count")) count = (size_t)std::max<long long>(0, a.num("count", 40));
    else if (a.has("limit")) count = (size_t)std::max<long long>(0, a.num("limit", 40));
    auto files = largest_files(tree, std::max<size_t>(count * 4, 400));
    if (json) {
        Json j;
        j.obj();
        j.key("product").v("Volundex");
        j.key("version").v(VOLUNDEX_VERSION);
        j.key("rows").arr();
        size_t shown = 0;
        for (const FileHit& f : files) {
            if (f.size < min_size) continue;
            if (shown++ >= count) break;
            j.obj();
            j.key("path").v(f.path);
            j.key("size").v((unsigned long long)f.size);
            j.key("allocated").v((unsigned long long)f.alloc);
            j.end_obj();
        }
        j.end_arr();
        j.end_obj();
        return emit_doc(a.get("json") == "-" ? std::string() : a.get("json"), j.out);
    }
    size_t shown = 0;
    printf("\n");
    for (const FileHit& f : files) {
        if (f.size < min_size) continue;
        if (shown++ >= count) break;
        printf("  %10s  %s  %s\n", human_bytes(f.size).c_str(), iso8601(f.mtime).c_str(),
               shown_path(f.path).c_str());
    }
    printf("\n");
    return 0;
}

// -------------------------------------------------------------------- find
int cmd_find(const Args& a) {
    if (a.pos.empty()) {
        fprintf(stderr, "error: a path is required. Try `volundex --help`.\n");
        return 1;
    }
    if (a.has("content")) {
        fprintf(stderr, "error: --content search is not available in this Linux build "
                        "(use --name, --search or --query)\n");
        return 2;
    }
    const bool json = a.has("json");
    std::string glob = a.get("name");
    const bool has_query = a.has("query");
    const std::string search = a.get("search");
    const bool has_search = a.has("search");
    std::string query_expr = a.get("query");

    if (has_search && search.empty()) {
        fprintf(stderr, "error: --search needs a search term\n");
        return 2;
    }
    if (has_query && has_search) {
        fprintf(stderr, "error: --search and --query are different search modes; give one\n");
        return 2;
    }
    if (has_query && a.has("kind")) {
        fprintf(stderr, "error: --kind applies to --name/--search; --query has its own kind: filter\n");
        return 2;
    }
    const bool has_meta = a.has("author") || a.has("company") || a.has("camera") ||
                          a.has("software") || a.has("title");
    if (glob.empty() && !has_query && !has_search && !has_meta) {
        fprintf(stderr, "error: --name GLOB, --query EXPR, --search TEXT or a metadata flag "
                        "(--author/--title/--company/--camera/--software) is required\n");
        return 1;
    }

    bool want_files = true, want_dirs = false;
    if (has_search) want_dirs = true;
    if (a.has("kind")) {
        const std::string kr = a.get("kind");
        if (!find_kind_from_arg(kr, want_files, want_dirs)) {
            fprintf(stderr, "error: --kind takes files, folders or both (got \"%s\")\n", kr.c_str());
            return 2;
        }
    }
    if (!glob.empty() || has_search) {
        const std::string pat = has_search ? search : glob;
        if (pat.find('/') != std::string::npos) {
            fprintf(stderr, "error: %s matches the entry name only; a pattern with a path "
                            "separator can never match (got \"%s\")\n",
                    has_search ? "--search" : "--name", pat.c_str());
            return 2;
        }
        const bool wild = has_search && pat.find('*') == std::string::npos &&
                          pat.find('?') == std::string::npos;
        if (!wild) {
            int open = 0;
            for (char c : pat) {
                if (c == '[') ++open;
                else if (c == ']' && open > 0) --open;
            }
            if (open != 0) {
                fprintf(stderr, "error: %s: unclosed '[' character class (got \"%s\")\n",
                        has_search ? "--search" : "--name", pat.c_str());
                return 2;
            }
        }
    }

    // Metadata flags fold into the query engine (author/title/company/camera/
    // software are compiled predicates in query.cpp), so the convenience flags
    // and the query language cannot drift apart.
    auto qesc = [](const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '\\' || c == ' ' || c == ',' || c == '(' || c == ')') o += '\\';
            o += c;
        }
        return o;
    };
    std::vector<std::string> meta_terms;
    for (const char* key : {"author", "company", "camera", "software", "title"}) {
        if (!a.has(key)) continue;
        const std::string v = a.get(key);
        if (v.empty()) {
            fprintf(stderr, "error: --%s needs a value\n", key);
            return 2;
        }
        meta_terms.push_back(std::string(key) + "~" + qesc(v));
    }
    bool use_query = has_query;
    if (!meta_terms.empty()) {
        std::vector<std::string> parts;
        if (has_query) {
            parts.push_back("(" + query_expr + ")");
        } else if (has_search || !glob.empty()) {
            if (has_search) {
                const bool globish = search.find('*') != std::string::npos ||
                                     search.find('?') != std::string::npos;
                parts.push_back(std::string(globish ? "name:glob:" : "name~") + qesc(search));
            } else {
                parts.push_back("name:glob:" + qesc(glob));
            }
            if (!want_files) parts.push_back("kind:=dir");
            else if (!want_dirs) parts.push_back("kind:=file");
            const long long ms = a.num("min-size", 0);
            if (a.has("min-size") && ms > 0) parts.push_back("size:>=" + std::to_string(ms));
            const long long ot = a.num("older-than", 0);
            if (a.has("older-than") && ot > 0) parts.push_back("age:>" + std::to_string(ot) + "d");
        }
        for (const std::string& t : meta_terms) parts.push_back(t);
        query_expr.clear();
        for (size_t k = 0; k < parts.size(); ++k) {
            if (k) query_expr += ' ';
            query_expr += parts[k];
        }
        use_query = true;
    }

    std::vector<std::string> paths;
    std::string err;
    if (!resolve_paths(a.pos, paths, err) || !check_overlap(paths, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    ScanOptions o;
    if (!scan_options_from_args(a, o, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    const bool quiet = json || a.has("quiet");
    if (!quiet) {
        std::string names;
        for (const std::string& p : paths) names += (names.empty() ? "" : " ") + p;
        printf("Scanning %s  [engine walk, %d threads]\n", names.c_str(),
               effective_scan_threads(o.threads));
        fflush(stdout);
    }
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::vector<RootTotal> per_root;
    if (!scan_all(paths, o, tree, res, st, per_root, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    if (!quiet) print_scan_summary(tree, res, st);

    const size_t limit = (size_t)std::max<long long>(0, a.num("limit", 200));
    auto emit_json = [&](const std::string& label, const std::vector<FindHit>& hits,
                         bool truncated) -> int {
        const std::string doc = find_result_json(tree, label, hits, truncated);
        std::string file = a.get("json");
        if (file == "-") file.clear();
        return emit_doc(file, doc);
    };

    if (use_query) {
        QueryError qe;
        std::unique_ptr<Query> q = Query::compile(query_expr, qe);
        if (!q) {
            fprintf(stderr, "error: query error at offset %zu: %s\n", qe.offset, qe.message.c_str());
            return 2;
        }
        std::vector<FindHit> hits;
        bool truncated = false;
        find_by_query(tree, *q, limit, hits, truncated);
        if (json) return emit_json(query_expr, hits, truncated);
        printf("\n");
        for (const FindHit& h : hits) {
            const std::string& p = h.path.empty() ? tree.path_of(h.id) : h.path;
            printf("  %10s  %s  %s\n", human_bytes(h.size).c_str(), iso8601(h.mtime).c_str(),
                   p.c_str());
        }
        if (truncated) printf("  ... (limit reached)\n");
        printf("\n  %zu match(es)\n", hits.size());
        return 0;
    }

    if (has_search) {
        const std::wstring term = utf8_to_wide(search);
        const uint64_t min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 0));
        const long long older = a.num("older-than", 0);
        const int64_t cutoff = days_before((int64_t)std::time(nullptr), older);
        size_t shown = 0;
        bool truncated = false;
        std::vector<FindHit> hits;
        if (!json) printf("\n");
        for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
            if (i == tree.root) continue;
            const Node& n = tree.nodes[i];
            if (n.is_dir() && !want_dirs) continue;
            if (!n.is_dir() && !want_files) continue;
            if (!n.is_dir() && n.size < min_size) continue;
            if (older > 0 && n.last_change() > cutoff) continue;
            if (!basic_search_match(tree.name_of(i), term)) continue;
            if (shown >= limit) {
                truncated = true;
                if (!json) printf("  ... (limit reached)\n");
                break;
            }
            ++shown;
            if (json) {
                FindHit h;
                h.id = i;
                h.name = wide_to_utf8(tree.name_of(i));
                h.path = tree.path_of(i);
                h.size = n.size;
                h.alloc = n.alloc;
                h.mtime = n.mtime;
                h.is_dir = n.is_dir();
                hits.push_back(std::move(h));
            } else {
                printf("  %10s  %s  %s\n", human_bytes(n.size).c_str(), iso8601(n.mtime).c_str(),
                       shown_path(tree.path_of(i)).c_str());
            }
        }
        if (json) return emit_json("search:" + search, hits, truncated);
        printf("\n  %zu match(es)\n\n", shown);
        return 0;
    }

    // --name GLOB (files only unless --kind says otherwise)
    const std::wstring g = utf8_to_wide(glob);
    const uint64_t min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 0));
    const long long older = a.num("older-than", 0);
    const int64_t cutoff = days_before((int64_t)std::time(nullptr), older);
    size_t shown = 0;
    bool truncated = false;
    std::vector<FindHit> hits;
    if (!json) printf("\n");
    for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
        if (i == tree.root) continue;
        const Node& n = tree.nodes[i];
        if (n.is_dir() && !want_dirs) continue;
        if (!n.is_dir() && !want_files) continue;
        if (!n.is_dir() && n.size < min_size) continue;
        if (older > 0 && n.last_change() > cutoff) continue;
        if (!match_glob(g, tree.name_of(i))) continue;
        if (shown >= limit) {
            truncated = true;
            if (!json) printf("  ... (limit reached)\n");
            break;
        }
        ++shown;
        if (json) {
            FindHit h;
            h.id = i;
            h.name = wide_to_utf8(tree.name_of(i));
            h.path = tree.path_of(i);
            h.size = n.size;
            h.alloc = n.alloc;
            h.mtime = n.mtime;
            h.is_dir = n.is_dir();
            hits.push_back(std::move(h));
        } else {
            printf("  %10s  %s  %s\n", human_bytes(n.size).c_str(), iso8601(n.mtime).c_str(),
                   shown_path(tree.path_of(i)).c_str());
        }
    }
    if (json) return emit_json("name:" + glob, hits, truncated);
    printf("\n  %zu match(es)\n\n", shown);
    return 0;
}

// ------------------------------------------------------------------ unique
int cmd_unique(const Args& a) {
    const bool json = a.has("json");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!run_scan(a, tree, res, st, json || a.has("quiet"), err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }

    UniqueOnlyOptions uo;
    const long long mb = a.num("hash-budget-mb", 512);
    uo.hash_byte_budget = (uint64_t)std::max<long long>(0, mb) * 1024ull * 1024ull;
    uo.hash_file_cap = (size_t)std::max<long long>(0, a.num("hash-cap", 65536));

    bool exhausted = false;
    tree_apply_unique_only(tree, uo, &st, &exhausted);
    // No aggregate() here: the function rebuilds the arena and re-aggregates.

    const uint64_t kept_files = tree.nodes.empty() ? 0 : tree.nodes[tree.root].files;
    const uint64_t kept_bytes = tree.nodes.empty() ? 0 : tree.nodes[tree.root].size;
    const uint64_t removed = res.files > kept_files ? res.files - kept_files : 0;
    const uint64_t freed = res.bytes > kept_bytes ? res.bytes - kept_bytes : 0;

    if (json) {
        Json j;
        j.obj();
        j.key("root").v(tree.path_of(tree.root));
        j.key("engine").v(res.engine_used);
        j.key("scanned_files").v((unsigned long long)res.files);
        j.key("scanned_bytes").v((unsigned long long)res.bytes);
        j.key("unique_files").v((unsigned long long)kept_files);
        j.key("unique_bytes").v((unsigned long long)kept_bytes);
        j.key("duplicate_files").v((unsigned long long)removed);
        j.key("duplicate_bytes").v((unsigned long long)freed);
        j.key("budget_exhausted").v((unsigned long long)(exhausted ? 1 : 0));
        j.end_obj();
        std::string file = a.get("json");
        if (file == "-") file.clear();
        return emit_doc(file, j.out);
    }
    printf("scanned  %llu file(s), %s\n", (unsigned long long)res.files,
           human_bytes(res.bytes).c_str());
    printf("unique   %llu file(s), %s\n", (unsigned long long)kept_files,
           human_bytes(kept_bytes).c_str());
    printf("duplicate %llu file(s), %s (reported, never deleted)\n", (unsigned long long)removed,
           human_bytes(freed).c_str());
    if (exhausted)
        fprintf(stderr, "warning: the hashing budget ran out before the whole tree was proven; "
                        "files left unhashed are counted as unique\n");
    return 0;
}

// ------------------------------------------------------------------- dupes
int cmd_dupes(const Args& a) {
    const bool json = a.has("json");
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!run_scan(a, tree, res, st, json || a.has("quiet"), err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    std::string file = a.get("json");
    if (file == "-") file.clear();

    if (a.has("folders")) {
        DupFolderOptions fo;
        fo.verify_content = !a.has("no-verify");
        fo.max_dirs = (size_t)std::max<long long>(0, a.num("max-dirs", 0));
        const long long fo_mb = a.num("max-hash-mb", 0);
        fo.max_hash_bytes = fo_mb > 0 ? (uint64_t)fo_mb * 1024ull * 1024ull : 0;
        fo.max_groups = (size_t)std::max<long long>(0, a.num("limit", 50));

        std::vector<DupFolderGroup> fgroups;
        DupFolderStats fstats;
        std::string ferr;
        if (!find_duplicate_folders(tree, fo, fgroups, &fstats, ferr)) {
            fprintf(stderr, "error: %s\n", ferr.c_str());
            return 1;
        }
        uint64_t fwasted = 0;
        for (const DupFolderGroup& g : fgroups) fwasted += g.wasted;

        if (json) {
            Json j;
            j.obj();
            j.key("root").v(tree.path_of(tree.root));
            j.key("engine").v(res.engine_used);
            j.key("verify_content").v((unsigned long long)(fo.verify_content ? 1 : 0));
            j.key("dirs_examined").v((unsigned long long)fstats.dirs_examined);
            j.key("bytes_hashed").v((unsigned long long)fstats.bytes_hashed);
            j.key("groups").arr();
            for (const DupFolderGroup& g : fgroups) {
                j.obj();
                j.key("files").v((unsigned long long)g.files);
                j.key("size").v((unsigned long long)g.size);
                j.key("members").v((unsigned long long)g.dirs.size());
                j.key("wasted").v((unsigned long long)g.wasted);
                j.key("content_verified").v((unsigned long long)(g.content_verified ? 1 : 0));
                j.key("paths").arr();
                for (const std::string& p : g.paths) j.v(p);
                j.end_arr();
                j.end_obj();
            }
            j.end_arr();
            j.key("total_wasted").v((unsigned long long)fwasted);
            j.end_obj();
            return emit_doc(file, j.out);
        }
        if (fgroups.empty()) {
            printf("no duplicate folders (%llu directories examined, %s hashed)\n",
                   (unsigned long long)fstats.dirs_examined,
                   human_bytes(fstats.bytes_hashed).c_str());
            return 0;
        }
        for (const DupFolderGroup& g : fgroups) {
            printf("\n  %zu copies, %s each, %s wasted (%s)\n", g.dirs.size(),
                   human_bytes(g.size).c_str(), human_bytes(g.wasted).c_str(),
                   g.content_verified ? "bytes verified" : "structure only");
            for (const std::string& p : g.paths) printf("        %s\n", shown_path(p).c_str());
        }
        printf("\n%zu group(s), %s wasted across copies\n", fgroups.size(),
               human_bytes(fwasted).c_str());
        return 0;
    }

    DupOptions o;
    const std::string by = a.get("by", "content");
    if (by == "content" || by == "mmdc") o.by = DupBy::content;
    else if (by == "name" || by == "nn") o.by = DupBy::name;
    else if (by == "size" || by == "mm") o.by = DupBy::size;
    else if (by == "size+name" || by == "mdn") o.by = DupBy::size_name;
    else if (by == "size+date" || by == "mdd") o.by = DupBy::size_date;
    else if (by == "name-noext" || by == "nw") o.by = DupBy::name_noext;
    else if (by == "size+name+date" || by == "mmn") o.by = DupBy::size_name_date;
    else {
        fprintf(stderr,
                "error: --by %s: expected content, name, size, size+name, size+date, "
                "name-noext or size+name+date (or the codes mmdc, nn, mm, mdn, mdd, nw, mmn)\n",
                by.c_str());
        return 2;
    }
    const std::string keep = a.get("keep", "newest");
    o.keep = keep == "newest" ? DupKeep::newest
                             : keep == "oldest" ? DupKeep::oldest : DupKeep::none;
    o.min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 1 << 20));
    o.max_groups = (size_t)std::max<long long>(0, a.num("limit", 50));
    for (const std::string& csv : a.all("only-ext")) parse_ext_list(csv, o.include_only.exts);
    for (const std::string& e : a.all("exclude")) o.excludes.push_back(e);
    for (const std::string& csv : a.all("excludes")) parse_csv_list(csv, o.excludes);

    const auto groups = find_duplicates(tree, o);
    uint64_t wasted = 0, reclaim = 0;
    for (const DupGroup& g : groups) {
        wasted += g.wasted;
        reclaim += g.reclaimable;
    }
    const uint64_t shared = wasted > reclaim ? wasted - reclaim : 0;

    if (json) {
        Json j;
        j.obj();
        j.key("root").v(tree.path_of(tree.root));
        j.key("engine").v(res.engine_used);
        j.key("by").v(by);
        j.key("keep").v(keep == "newest" || keep == "oldest" ? keep : "none");
        j.key("min_size").v((unsigned long long)o.min_size);
        j.key("groups").arr();
        for (const DupGroup& g : groups) {
            j.obj();
            j.key("size").v((unsigned long long)g.size);
            j.key("members").v((unsigned long long)g.members);
            j.key("count").v((unsigned long long)g.files.size());
            j.key("total").v((unsigned long long)g.total);
            j.key("wasted").v((unsigned long long)g.wasted);
            j.key("reclaimable").v((unsigned long long)g.reclaimable);
            j.key("files").arr();
            for (const FileHit& f : g.files) {
                j.obj();
                j.key("path").v(f.path);
                j.key("size").v((unsigned long long)f.size);
                j.key("mtime").v((long long)f.mtime);
                j.key("keep").v(f.keep);
                j.key("links").v((unsigned long long)f.links);
                j.end_obj();
            }
            j.end_arr();
            j.end_obj();
        }
        j.end_arr();
        j.key("total_wasted").v((unsigned long long)wasted);
        j.key("total_reclaimable").v((unsigned long long)reclaim);
        j.key("total_shared").v((unsigned long long)shared);
        j.end_obj();
        return emit_doc(file, j.out);
    }

    for (const DupGroup& g : groups) {
        if (o.by == DupBy::name)
            printf("\n  %zu name(s), %s together, %s wasted\n", g.files.size(),
                   human_bytes(g.total).c_str(), human_bytes(g.wasted).c_str());
        else
            printf("\n  %s x %zu  = %s wasted\n", human_bytes(g.size).c_str(),
                   g.files.size(), human_bytes(g.wasted).c_str());
        for (const FileHit& f : g.files) {
            if (o.keep == DupKeep::none) printf("        %s\n", shown_path(f.path).c_str());
            else printf("   %s %s\n", f.keep ? "keep" : " dup", shown_path(f.path).c_str());
        }
    }
    if (shared != 0)
        printf("\n  %zu group(s), %s wasted, %s reclaimable (%s held by hardlink aliases)\n\n",
               groups.size(), human_bytes(wasted).c_str(), human_bytes(reclaim).c_str(),
               human_bytes(shared).c_str());
    else
        printf("\n  %zu group(s), %s wasted, %s reclaimable\n\n", groups.size(),
               human_bytes(wasted).c_str(), human_bytes(reclaim).c_str());
    return 0;
}

// ----------------------------------------------------------------- snapshot
int snapshot_header_cmd(const std::vector<std::string>& rest, const Args& a) {
    if (rest.size() != 1) {
        fprintf(stderr, "error: snapshot header needs one file: volundex snapshot header FILE\n");
        return 2;
    }
    const std::string& path = rest[0];
    std::string root, err;
    if (!snapshot_header(path, root, err)) {
        fprintf(stderr, "error: %s: %s\n", path.c_str(), err.c_str());
        return 1;
    }
    int64_t mtime = 0;
    uint64_t fsize = 0;
    file_mtime(path, mtime, fsize);
    if (a.has("json")) {
        Json j;
        j.obj();
        j.key("path").v(path);
        j.key("root").v(root);
        j.key("file_size").v((unsigned long long)fsize);
        j.key("mtime").v((long long)mtime);
        j.end_obj();
        std::string file = a.get("json");
        if (file == "-") file.clear();
        return emit_doc(file, j.out);
    }
    printf("Snapshot: %s\n", path.c_str());
    printf("  root      %s\n", root.c_str());
    printf("  file size %s\n", human_bytes(fsize).c_str());
    printf("  modified  %s\n", iso8601(mtime).c_str());
    return 0;
}

int snapshot_load_cmd(const std::vector<std::string>& rest, const Args& a) {
    if (rest.size() != 1) {
        fprintf(stderr, "error: snapshot load needs one file: volundex snapshot load FILE\n");
        return 2;
    }
    Tree tree;
    std::string err;
    if (!snapshot_load(rest[0], tree, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const Node& root = tree.nodes[tree.root];
    if (a.has("json")) {
        Json j;
        j.obj();
        j.key("path").v(rest[0]);
        j.key("root").v(tree.path_of(tree.root));
        j.key("files").v((unsigned long long)root.files);
        j.key("folders").v((unsigned long long)root.dirs);
        j.key("size").v((unsigned long long)root.size);
        j.key("allocated").v((unsigned long long)root.alloc);
        j.end_obj();
        std::string file = a.get("json");
        if (file == "-") file.clear();
        return emit_doc(file, j.out);
    }
    printf("%s\n", tree.path_of(tree.root).c_str());
    printf("  files     %llu\n", (unsigned long long)root.files);
    printf("  folders   %llu\n", (unsigned long long)root.dirs);
    printf("  size      %s\n", human_bytes(root.size).c_str());
    printf("  allocated %s\n", human_bytes(root.alloc).c_str());
    return 0;
}

int snapshot_list_cmd(const std::vector<std::string>& rest, const Args& a) {
    std::string dir = rest.empty() ? snapshots_dir(default_data_dir()) : rest[0];
    if (rest.size() > 1) {
        fprintf(stderr, "error: snapshot list takes one directory (got %d)\n", (int)rest.size());
        return 2;
    }
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        if (a.has("json")) {
            Json j;
            j.obj();
            j.key("dir").v(dir);
            j.key("count").v((unsigned long long)0);
            j.key("snapshots").arr();
            j.end_arr();
            j.end_obj();
            std::string file = a.get("json");
            if (file == "-") file.clear();
            return emit_doc(file, j.out);
        }
        printf("no snapshots in %s (directory does not exist)\n", dir.c_str());
        return 0;
    }
    struct Item {
        std::string name, path, root;
        uint64_t file_size = 0;
        int64_t mtime = 0;
    };
    std::vector<Item> items;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const std::string name = it->path().filename().string();
        if (!ends_with_ci(name, ".volundex")) continue;
        Item x;
        x.name = name;
        x.path = it->path().string();
        file_mtime(x.path, x.mtime, x.file_size);
        std::string rerr;
        snapshot_header(x.path, x.root, rerr);
        items.push_back(std::move(x));
    }
    std::sort(items.begin(), items.end(), [](const Item& x, const Item& y) {
        if (x.mtime != y.mtime) return x.mtime > y.mtime;
        return x.name < y.name;
    });
    if (a.has("json")) {
        Json j;
        j.obj();
        j.key("dir").v(dir);
        j.key("count").v((unsigned long long)items.size());
        j.key("snapshots").arr();
        for (const Item& x : items) {
            j.obj();
            j.key("path").v(x.path);
            j.key("name").v(x.name);
            j.key("file_size").v((unsigned long long)x.file_size);
            j.key("mtime").v((long long)x.mtime);
            j.key("root").v(x.root);
            j.end_obj();
        }
        j.end_arr();
        j.end_obj();
        std::string file = a.get("json");
        if (file == "-") file.clear();
        return emit_doc(file, j.out);
    }
    printf("Snapshots in %s (%zu)\n", dir.c_str(), items.size());
    if (items.empty()) return 0;
    printf("  %-22s  %12s  %s\n", "modified", "file size", "root / name");
    for (const Item& x : items) {
        printf("  %-22s  %12s  %s\n", iso8601(x.mtime).c_str(), human_bytes(x.file_size).c_str(),
               x.root.empty() ? x.path.c_str() : x.root.c_str());
    }
    return 0;
}

int diff_impl(const std::string& ap, const std::string& bp, const Args& a) {
    Tree A, B;
    std::string err;
    if (!load_tree_file(ap, A, err)) {
        fprintf(stderr, "error: a: %s\n", err.c_str());
        return 1;
    }
    if (!load_tree_file(bp, B, err)) {
        fprintf(stderr, "error: b: %s\n", err.c_str());
        return 1;
    }
    auto entries = snapshot_diff(A, B, (size_t)std::max<long long>(0, a.num("top", 40)));
    const long long delta = (long long)B.nodes[B.root].size - (long long)A.nodes[A.root].size;
    printf("\n  %s -> %s\n  total %s -> %s  (%+lld bytes)\n\n", A.path_of(A.root).c_str(),
           B.path_of(B.root).c_str(), human_bytes(A.nodes[A.root].size).c_str(),
           human_bytes(B.nodes[B.root].size).c_str(), delta);
    for (const DiffEntry& e : entries) {
        const long long d = (long long)e.to - (long long)e.from;
        const std::string signed_size =
            (d < 0 ? "-" : "+") + human_bytes((uint64_t)llabs(d));
        printf("  %12s  %-8s %s\n", signed_size.c_str(), e.kind, shown_path(e.path).c_str());
    }
    printf("\n");
    return 0;
}

int cmd_snapshot(const Args& a) {
    const std::string first = a.pos.empty() ? std::string() : a.pos[0];
    if (first == "save" || first == "load" || first == "list" || first == "diff" ||
        first == "header") {
        std::vector<std::string> rest(a.pos.begin() + 1, a.pos.end());
        if (first == "load") return snapshot_load_cmd(rest, a);
        if (first == "list") return snapshot_list_cmd(rest, a);
        if (first == "header") return snapshot_header_cmd(rest, a);
        if (first == "diff") {
            if (rest.size() != 2) {
                fprintf(stderr, "error: snapshot diff needs two files: volundex snapshot diff A B\n");
                return 2;
            }
            return diff_impl(rest[0], rest[1], a);
        }
        // save: the classic scan-and-write with an optional explicit name.
        if (rest.size() != 1) {
            fprintf(stderr, "error: snapshot save needs one path: volundex snapshot save PATH "
                            "[--out FILE]\n");
            return 1;
        }
        Args b = a;
        b.pos = {rest[0]};
        Tree tree;
        ScanResult res;
        ScanStats st;
        std::string err;
        if (!run_scan(b, tree, res, st, a.has("quiet"), err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return scan_fail_code(err);
        }
        std::string out = a.get("out");
        if (out.empty()) out = rest[0] + ".volundex";
        SnapshotProvenance prov;
        prov.refused_entries = res.refused;
        prov.depth_capped = res.depth_capped;
        prov.warnings = res.warnings;
        if (res.depth_capped) {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (!st.depth_note.empty()) prov.warnings.push_back(st.depth_note);
        }
        if (!snapshot_save(tree, out, err, UsnCheckpoint(), prov)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        printf("Snapshot written: %s\n", out.c_str());
        return 0;
    }

    if (a.pos.size() != 1) {
        fprintf(stderr, "error: snapshot needs a path: volundex snapshot PATH [--out FILE]\n"
                        "       or a subcommand: save PATH | load FILE | list [DIR] | "
                        "header FILE | diff A B\n");
        return 1;
    }
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!run_scan(a, tree, res, st, a.has("quiet"), err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return scan_fail_code(err);
    }
    std::string out = a.get("out");
    if (out.empty()) out = a.pos[0] + ".volundex";
    SnapshotProvenance prov;
    prov.refused_entries = res.refused;
    prov.depth_capped = res.depth_capped;
    prov.warnings = res.warnings;
    if (res.depth_capped) {
        std::lock_guard<std::mutex> g(st.err_mu);
        if (!st.depth_note.empty()) prov.warnings.push_back(st.depth_note);
    }
    if (!snapshot_save(tree, out, err, UsnCheckpoint(), prov)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    printf("Snapshot written: %s\n", out.c_str());
    return 0;
}

// -------------------------------------------------------------------- diff
int cmd_diff(const Args& a) {
    if (a.pos.size() != 2) {
        fprintf(stderr, "error: diff needs two snapshot paths: volundex diff <A> <B>\n");
        return 2;
    }
    return diff_impl(a.pos[0], a.pos[1], a);
}

// ----------------------------------------------------------------- compare
int cmd_compare(const Args& a) {
    if (a.pos.size() != 2) {
        fprintf(stderr, "error: compare needs exactly two directories: "
                        "volundex compare <A> <B>\n");
        return 2;
    }
    std::string root_a, root_b, err;
    if (!resolve_dir(a.pos[0], root_a, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    if (!resolve_dir(a.pos[1], root_b, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    ScanOptions o;
    if (!scan_options_from_args(a, o, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    Tree ta, tb;
    ScanResult ra, rb;
    ScanStats sa, sb;
    auto scan_side = [&o](const std::string& p, Tree& t, ScanResult& r, ScanStats& st,
                          std::string& serr) {
        ScanOptions one = o;
        one.path = native_to_wide(p);
        const bool ok = scan_dispatch(one, t, st, r, nullptr);
        if (!ok) serr = r.error;
        return ok;
    };
    if (!scan_side(root_a, ta, ra, sa, err)) {
        fprintf(stderr, "error: %s: %s\n", root_a.c_str(), err.c_str());
        return 2;
    }
    if (!scan_side(root_b, tb, rb, sb, err)) {
        fprintf(stderr, "error: %s: %s\n", root_b.c_str(), err.c_str());
        return 2;
    }
    if (ra.errors || rb.errors)
        fprintf(stderr,
                "warning: %llu entr(y/ies) under A and %llu under B could not be read; "
                "they can show up as differences\n",
                (unsigned long long)ra.errors, (unsigned long long)rb.errors);

    CompareOptions co;
    co.min_delta = (uint64_t)std::max<long long>(0, a.num("min-delta", 0));
    const CompareSummary s = compare_trees(ta, tb, co);

    if (a.has("json")) {
        std::string file = a.get("json");
        if (file == "-") file.clear();
        const std::string j = compare_json(s, root_a, root_b);
        if (file.empty()) {
            fwrite(j.data(), 1, j.size(), stdout);
            fputc('\n', stdout);
        } else {
            const int rc = write_out_file(file, j);
            if (rc != 0) return 2;
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.size());
        }
        return compare_exit_code(s);
    }
    const size_t limit = (size_t)std::max<long long>(0, a.num("limit", 200));
    const std::string table = compare_table(s, root_a, root_b, limit);
    fwrite(table.data(), 1, table.size(), stdout);
    return compare_exit_code(s);
}

// ----------------------------------------------------------------- history
int cmd_history(const Args& a) {
    banner();
    std::string target = a.get("path");
    if (target.empty() && !a.pos.empty()) target = a.pos[0];
    if (target.empty()) target = ".";
    std::string root, err;
    if (!resolve_dir(target, root, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const int limit = (int)std::max<long long>(0, a.num("limit", 20));
    const std::vector<HistoryPoint> pts = history_points(root, limit);
    if (pts.empty()) {
        if (a.has("svg") || a.has("html")) {
            fprintf(stderr, "error: no history for %s yet - run `volundex scan` on it first\n",
                    root.c_str());
            return 1;
        }
        printf("  no history for %s yet - run `volundex scan` on it\n", root.c_str());
        return 0;
    }
    if (a.has("svg") || a.has("html")) {
        bool wrote = false;
        for (const char* which : {"svg", "html"}) {
            if (!a.has(which)) continue;
            const std::string out = a.get(which);
            if (out.empty()) {
                fprintf(stderr, "error: --%s needs an output file\n", which);
                return 2;
            }
            const std::string doc = std::string(which) == "svg" ? history_svg(root, pts)
                                                                : history_html(root, pts);
            const int rc = write_out_file(out, doc);
            if (rc != 0) return rc;
            printf("Wrote %s (%zu bytes, %zu point(s))\n", out.c_str(), doc.size(), pts.size());
            wrote = true;
        }
        if (wrote) return 0;
    }
    printf("  %s\n\n", root.c_str());
    printf("  %-16s  %12s  %12s  %10s  %8s\n", "when", "size", "change", "files", "folders");
    long long prev = -1;
    for (const HistoryPoint& p : pts) {
        char when[32] = {0};
        const time_t t = (time_t)p.ts;
        struct tm tmv {};
        localtime_r(&t, &tmv);
        strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
        char change[32] = {0};
        if (prev >= 0) {
            const long long d = (long long)p.size - prev;
            snprintf(change, sizeof change, "%s%s", d < 0 ? "-" : "+",
                     human_bytes((uint64_t)(d < 0 ? -d : d)).c_str());
        }
        printf("  %-16s  %12s  %12s  %10llu  %8llu\n", when, human_bytes(p.size).c_str(),
               change, (unsigned long long)p.files, (unsigned long long)p.dirs);
        prev = (long long)p.size;
    }
    printf("\n  stored in %s\n", history_path_utf8().c_str());
    return 0;
}

// ------------------------------------------------------------------ export
int cmd_export(const Args& a) {
    if (a.pos.size() != 1) {
        fprintf(stderr, "error: export needs one saved scan: volundex export <snap> [--format F]\n");
        return 2;
    }
    const std::string in = a.pos[0];
    Tree tree;
    std::string err;
    TreeFileKind kind = TreeFileKind::Snapshot;
    XmlMeta xm;
    SnapshotProvenance prov;
    if (!load_tree_file(in, tree, err, &kind, &xm, &prov)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    ReportMeta m;
    m.root = tree.path_of(tree.root);
    m.host = host_name();
    m.engine = kind == TreeFileKind::Xml && !xm.engine.empty()
                   ? xm.engine
                   : (kind == TreeFileKind::Xml ? "xml"
                      : (kind == TreeFileKind::Sqlite ? "sqlite" : "snapshot"));
    if (kind == TreeFileKind::Xml) {
        if (m.host.empty()) m.host = xm.host;
        m.scanned_unix = xm.scanned_unix ? xm.scanned_unix : (int64_t)std::time(nullptr);
        m.elapsed_s = xm.elapsed_s;
    } else {
        m.scanned_unix = (int64_t)std::time(nullptr);
    }
    if (kind == TreeFileKind::Snapshot) {
        m.refused_entries = prov.refused_entries;
        m.depth_capped = prov.depth_capped;
        m.warnings = prov.warnings;
    }

    ReportOptions o;
    if (!report_opts_from_args(a, o, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    if (a.has("compare")) {
        if (a.get("compare").empty()) {
            fprintf(stderr, "error: --compare needs a saved scan file\n");
            return 2;
        }
        if (!add_baseline(a.get("compare"), o, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
    }
    if (wants_growth(o) && !o.baseline) {
        fprintf(stderr,
                "error: --columns growth/pctgrowth needs --compare FILE (an earlier "
                ".volundex or .xml export of the same tree)\n");
        return 2;
    }

    // Per-view lists: one UI view as a standalone list (files, folders,
    // extensions, owners/users, ages, top/top-files, dupes/duplicates, depth).
    if (a.has("view")) {
        const std::string view = a.get("view");
        std::string vfmt = a.get("format", "csv");
        vfmt = lower_ascii(vfmt);
        if (vfmt != "csv" && vfmt != "json" && vfmt != "txt" && vfmt != "text" &&
            vfmt != "html") {
            fprintf(stderr,
                    "error: --format %s cannot carry a view list (expected csv, json, txt or html)\n",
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
                        "error: unknown view '%s' (expected files, folders, extensions, owners, "
                        "ages, top, dupes or depth)\n",
                        view.c_str());
                return 2;
            }
            ReportViewOptions vo;
            vo.limit = (size_t)std::max<long long>(0, a.num("limit", 25));
            if (a.has("min-size"))
                vo.min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 1));
            tb = report_view_table(tree, rv, vo, o);
        }
        const std::string title =
            view == "files" || view == "folders"
                ? std::string("Volundex - ") + (view == "files" ? "Files" : "Folders")
                : std::string("Volundex - ") + view;
        std::string s;
        if (vfmt == "csv") s = report_table_csv(tb, o);
        else if (vfmt == "json") s = report_table_json(tb, view.c_str(), m.root, o);
        else if (vfmt == "html") s = report_table_html(tb, m, title.c_str(), o);
        else {
            TextOptions to;
            if (!text_options_from_args(a, to, err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                return 2;
            }
            s = report_table_text(tb, o, to);
        }
        std::string out = a.get("out");
        if (out.empty()) out = in + "." + view + "." + vfmt;
        const int rc = write_out_file(out, s);
        if (rc != 0) return rc;
        printf("Wrote %s (%zu bytes, view %s)\n", out.c_str(), s.size(), view.c_str());
        return 0;
    }

    // The table writers report an unknown format instead of falling back to CSV.
    static const char* const kFormats[] = {"csv", "json", "html",  "pdf", "xlsx",
                                           "xls", "xml",  "sqlite", "text", "rtf"};
    const std::string fmt = lower_ascii(a.get("format", "csv"));
    bool known = false;
    for (const char* f : kFormats)
        if (fmt == f) known = true;
    if (!known) {
        fprintf(stderr, "error: unknown format '%s' (expected", fmt.c_str());
        for (const char* f : kFormats) fprintf(stderr, " %s", f);
        fprintf(stderr, ")\n");
        return 2;
    }
    std::string out = a.get("out");
    if (out.empty()) out = in + "." + fmt;

    std::string s;
    std::string werr;
    if (fmt == "csv") {
        s = report_csv(tree, m, o);
    } else if (fmt == "json") {
        s = report_json(tree, m, o);
    } else if (fmt == "html") {
        s = report_html(tree, m, o);
    } else if (fmt == "pdf") {
        s = report_pdf(tree, m, o);
    } else if (fmt == "xml") {
        s = report_xml(tree, m, o);
    } else if (fmt == "sqlite") {
        s = report_sqlite(tree, m, o);
    } else if (fmt == "rtf") {
        s = report_rtf(tree, m, o);
    } else if (fmt == "xls") {
        XlsExportOptions x;
        parse_csv_list(a.get("sheets"), x.sheets);
        x.expandable = a.has("outline");
        x.append = a.has("append");
        if (x.append) {
            fprintf(stderr,
                    "error: --append is not supported for legacy .xls (BIFF8/CFB): a sheet "
                    "cannot be spliced into an existing compound file by this writer; use "
                    "--format xlsx --append instead\n");
            return 2;
        }
        s = report_xls(tree, m, o, x);
    } else if (fmt == "xlsx") {
        if (a.has("sheet") || a.has("sheets") || a.has("append")) {
            XlsxExportOptions x;
            x.sheet_name = a.get("sheet");
            x.append = a.has("append");
            parse_csv_list(a.get("sheets"), x.sheets);
            std::string existing;
            if (x.append) {
                std::error_code ec;
                if (fs::exists(out, ec)) {
                    std::string rerr;
                    if (read_bytes(out, existing, rerr)) {
                        if (existing.size() > (512ull << 20)) {
                            fprintf(stderr, "error: %s is too large to append to (512 MiB cap)\n",
                                    out.c_str());
                            return 1;
                        }
                    } else {
                        existing.clear();
                    }
                }
            }
            s = report_xlsx_ex(tree, m, o, x, existing, werr);
            if (s.empty()) {
                fprintf(stderr, "error: %s\n", werr.empty() ? "the xlsx writer produced no output"
                                                             : werr.c_str());
                return 1;
            }
        } else {
            s = report_xlsx(tree, m, o);
        }
    } else {   // text
        if (a.has("separator") || a.has("no-headers")) {
            TextOptions to;
            if (!text_options_from_args(a, to, err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                return 2;
            }
            s = report_text(tree, m, o, to);
        } else {
            s = report_text(tree, m, o);
        }
    }
    // A writer that refuses reports it by returning an empty payload; writing a
    // 0-byte file and exiting 0 would tell the caller the export worked.
    if (s.empty()) {
        fprintf(stderr, "error: the %s writer produced no output for this tree\n", fmt.c_str());
        return 1;
    }
    const int rc = write_out_file(out, s);
    if (rc != 0) return rc;
    printf("Wrote %s (%zu bytes)\n", out.c_str(), s.size());
    return 0;
}

// --separator (tab|comma|semicolon|space) and --no-headers into TextOptions.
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

// -------------------------------------------------------------------- serve
int cmd_serve(const Args& a) {
    // A client that leaves early must not end the process (the socket layer
    // also asks for this per send), and neither must a closed log pipe.
    std::signal(SIGPIPE, SIG_IGN);
    PolicySettings pol;
    std::string pol_err;
    if (!policy_load(pol, pol_err)) {
        fprintf(stderr, "error: %s\n", pol_err.c_str());
        return 2;
    }
    if (const int rc = apply_log_level(a, std::string())) return rc;
    if (a.has("no-history")) history_set_enabled(false);
    if (a.has("data-dir")) {
        if (a.get("data-dir").empty()) {
            fprintf(stderr, "error: --data-dir needs a directory\n");
            return 2;
        }
        // History, snapshots and the audit log all follow this one setting.
        std::error_code dec;
        const std::string abs = fs::absolute(a.get("data-dir"), dec).lexically_normal().string();
        setenv("VOLUNDEX_DATA_DIR", dec ? a.get("data-dir").c_str() : abs.c_str(), 1);
    }
    const long long requested = a.num("port", 0);
    if (requested < 0 || requested > 65535) {
        fprintf(stderr, "error: --port %lld is out of range (1-65535, or 0 for an OS-chosen port)\n",
                requested);
        return 1;
    }
    const std::string bind = a.get("bind", "127.0.0.1");
    std::string token = a.get("token");
    const bool no_token = a.has("no-token");
    if (a.has("token-file")) {
        std::string why = "--token-file cannot be combined with --token or --no-token";
        if (a.has("token") || no_token || !token_from_file(a.get("token-file"), token, why)) {
            fprintf(stderr, "error: %s\n", why.c_str());
            return 2;
        }
    }
    if (a.has("token") && !token_text_ok(token)) {
        fprintf(stderr, "error: --token must be 1 to 1024 printable characters without spaces, quotes, "
                        "commas, semicolons or backslashes\n");
        return 2;
    }
    const bool made = token.empty() && !no_token;
    if (made) token = random_key();
    const bool loopback = bind == "127.0.0.1" || bind == "localhost" || bind == "::1";
    // Loopback only, unless the administrator allows more. `volundex settings
    // show` reports this key, so the server has to honour it.
    if (!loopback && !(pol.has_allow_bind && pol.allow_bind)) {
        AuditEvent bev;
        bev.action = "bind.refused";
        bev.method = "SERVE";
        bev.path = bind;
        bev.status = 2;
        bev.remote = "-";
        bev.detail = "policy allow-bind=false";
        audit_emit(bev, token);
        std::string where, werr;
        policy_file_path(where, werr);
        fprintf(stderr,
                "error: policy key 'allow-bind' denies binding to %s.\n"
                "       serve listens on loopback only unless the machine policy\n"
                "       (%s) sets \"allow-bind\": true.\n",
                bind.c_str(), where.empty() ? "/etc/volundex/policy.json" : where.c_str());
        return 2;
    }
    if (!loopback && token.empty()) {
        fprintf(stderr,
                "error: refusing to listen on %s without --token.\n"
                "       Volundex indexes file names and sizes; exposing that on a routable\n"
                "       interface requires an access token. Use --bind 127.0.0.1 (default)\n"
                "       or add --token <secret>.\n",
                bind.c_str());
        return 2;
    }
    const std::string data_dir = default_data_dir();
    HttpServer srv;
    AppOptions app;
    app.prefs = loopback && a.has("open");   // this user's own window, see api.h
    app.routable = !loopback;
    app.open_key = std::make_shared<OpenKey>();
    register_api(srv, token, data_dir, false, app);
    std::string err;
    const int port = (int)requested;
    if (!srv.start(bind, port, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    const int bound = srv.port();
    const std::string base = serve_base_url(bind, bound);
    const char* disp = getenv("DISPLAY");
    const char* wayl = getenv("WAYLAND_DISPLAY");
    const bool screen = (disp && *disp) || (wayl && *wayl);
    const bool terminal = isatty(STDOUT_FILENO) != 0;
    // What to browse to when no browser could be opened from here.
    auto browse_to = [&] { return terminal && !token.empty() ? sign_in_link(base, *app.open_key) : base; };
    banner();
    fputs(serve_greeting(base, token, made, terminal, a.has("open"), *app.open_key).c_str(), stdout);
    if (requested == 0)
        printf("  port %d was chosen by the OS (pass --port N to pin one)\n", bound);
    printf("  data dir %s\n", data_dir.c_str());
    printf("  press Ctrl+C to stop\n");
    fflush(stdout);
    if (a.has("open")) {
        if (screen) {
            // Every user can read this command line (/proc), so it carries the
            // key that works once and not the token. Both parts are ours: no
            // quote can reach the shell.
            const std::string once = token.empty() ? base : base + "?key=" + app.open_key->issue();
            const std::string cmd = "xdg-open '" + once + "' >/dev/null 2>&1 &";
            if (system(cmd.c_str()) == 0) printf("  opened in the default browser\n");
            else printf("  could not open a browser - browse to %s\n", browse_to().c_str());
        } else {
            printf("  no graphical session (DISPLAY/WAYLAND_DISPLAY unset) - browse to %s\n",
                   browse_to().c_str());
        }
    }
    for (;;) std::this_thread::sleep_for(std::chrono::seconds(1));
}

// ----------------------------------------------------------------- selftest
int cmd_selftest() {
    // stdout is block-buffered when redirected; a crash would take the report.
    setvbuf(stdout, nullptr, _IONBF, 0);
    banner();
    std::string report;
    bool ok = linux_selftest(report);
    fputs(report.c_str(), stdout);
    std::string more;
    ok = linux_regression_selftest(more) && ok;
    fputs(more.c_str(), stdout);
    if (!report.empty() && report.back() != '\n') report.push_back('\n');
    report += more;
    size_t pass = 0, fail = 0, skip = 0;
    {
        size_t i = 0;
        while (i < report.size()) {
            const size_t e = report.find('\n', i);
            const size_t len = (e == std::string::npos ? report.size() : e) - i;
            if (len > 5 && report.compare(i, 5, "PASS ") == 0) ++pass;
            else if (len > 5 && report.compare(i, 5, "FAIL ") == 0) ++fail;
            else if (len > 5 && report.compare(i, 5, "SKIP ") == 0) ++skip;
            if (e == std::string::npos) break;
            i = e + 1;
        }
    }
    printf("\n%zu passed, %zu failed, %zu skipped\n", pass, fail, skip);
    printf("%s\n", (ok && fail == 0) ? "ALL TESTS PASSED" : "SELFTEST FAILED");
    return (ok && fail == 0) ? 0 : 1;
}

// ------------------------------------------------------------------- doctor
bool dir_writable(const std::string& dir, std::string& why) {
    std::error_code ec;
    const fs::path p(dir);
    if (fs::exists(p, ec)) {
        if (!fs::is_directory(p, ec)) {
            why = "exists but is not a directory";
            return false;
        }
        if (access(dir.c_str(), W_OK) != 0) {
            why = strerror(errno);
            return false;
        }
        why = "writable";
        return true;
    }
    fs::path q = p;
    while (!q.empty() && !fs::exists(q, ec)) {
        const fs::path parent = q.parent_path();
        if (parent == q) break;
        q = parent;
    }
    if (q.empty() || !fs::exists(q, ec)) {
        why = "no existing parent directory";
        return false;
    }
    if (access(q.string().c_str(), W_OK) != 0) {
        why = "parent " + q.string() + " is not writable: " + strerror(errno);
        return false;
    }
    why = "writable (will be created on first use)";
    return true;
}

int cmd_doctor(const Args& a) {
    banner();
    std::string platform = "linux";
    {
        struct utsname u {};
        if (uname(&u) == 0) {
            platform = std::string(u.sysname) + " " + u.machine;
            platform = lower_ascii(platform);
        }
    }
    const std::string data = a.has("data-dir") ? a.get("data-dir") : default_data_dir();
    std::string why;
    dir_writable(data, why);
    printf("  platform      %s\n", platform.c_str());
    printf("  host          %s\n", host_name().c_str());
    printf("  data dir      %s (%s)\n", data.c_str(), why.c_str());
    std::error_code ec;
    const std::string snap = snapshots_dir(data);
    printf("  snapshots     %s (%s)\n", snap.c_str(),
           fs::is_directory(snap, ec) ? "exists" : "not created yet");
    if (history_location_usable())
        printf("  history       %s (%s)\n", history_path_utf8().c_str(),
               history_has_data() ? "recorded" : "no scans recorded yet");
    else
        printf("  history       unavailable (this account has no home directory; set "
               "VOLUNDEX_DATA_DIR)\n");
    // The embedded web UI is what `serve` hands out; check it is really there.
    const char* const kWeb[] = {"/index.html", "/app.js", "/styles.css"};
    size_t web_files = 0, web_bytes = 0;
    for (const char* n : kWeb) {
        const assets::Entry* e = assets::find(n);
        if (e && e->data && e->size) {
            ++web_files;
            web_bytes += e->size;
        }
    }
    printf("  web ui        %zu/%zu embedded asset(s), %s\n", web_files,
           sizeof kWeb / sizeof kWeb[0], human_bytes(web_bytes).c_str());
    printf("  engine        walk (the NTFS/MFT engine, VSS and USN are Windows-only)\n");

    std::string report;
    const bool ok = linux_selftest(report);
    size_t pass = 0, fail = 0;
    std::vector<std::string> failures;
    {
        size_t i = 0;
        while (i < report.size()) {
            const size_t e = report.find('\n', i);
            const size_t len = (e == std::string::npos ? report.size() : e) - i;
            if (len > 5 && report.compare(i, 5, "PASS ") == 0) ++pass;
            else if (len > 5 && report.compare(i, 5, "FAIL ") == 0) {
                ++fail;
                failures.push_back(report.substr(i, len));
            }
            if (e == std::string::npos) break;
            i = e + 1;
        }
    }
    printf("  selftest      %zu passed, %zu failed\n", pass, fail);
    for (size_t i = 0; i < failures.size() && i < 20; ++i)
        printf("    %s\n", failures[i].c_str());
    if (failures.size() > 20)
        printf("    ... %zu more (run `volundex selftest`)\n", failures.size() - 20);
    return (ok && fail == 0) ? 0 : 1;
}

// ------------------------------------------------------------------ profile
int cmd_profile(const Args& a) {
    const std::string sub = a.pos.empty() ? std::string() : a.pos[0];
    std::vector<std::string> rest(a.pos.begin() + (a.pos.empty() ? 0 : 1), a.pos.end());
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
            fprintf(stderr, "error: volundex profile check needs a file: "
                            "volundex profile check FILE.json\n");
            return 2;
        }
        const std::string file = rest.front();
        std::string bytes, err;
        if (!read_bytes(file, bytes, err)) {
            fprintf(stderr, "error: cannot read profile %s\n", file.c_str());
            return 2;
        }
        ScanProfile p;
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

// ----------------------------------------------------------------- settings
int cmd_settings(const Args& a) {
    const std::string sub = a.pos.empty() ? std::string() : a.pos[0];
    std::vector<std::string> rest(a.pos.begin() + (a.pos.empty() ? 0 : 1), a.pos.end());
    const bool banner_needed = !(sub == "show" && a.has("json"));
    if (banner_needed) banner();

    // The active settings: the store file when it exists, otherwise defaults.
    auto active_or_fail = [&](RunSettings& out, std::string& err) -> bool {
        std::string store, serr;
        if (!runsettings_store_path(store, serr)) {
            err = serr;
            return false;
        }
        FILE* probe = fopen(store.c_str(), "rb");
        if (!probe) {
            out = RunSettings{};
            return true;
        }
        fclose(probe);
        if (!runsettings_parse_file(store, out, serr) || !runsettings_check(out, serr)) {
            err = serr;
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
            std::string serr;
            if (!active_or_fail(user, serr)) {
                fprintf(stderr, "error: %s\n", serr.c_str());
                store_refusal();
                return 1;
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
        auto list_text = [](const std::vector<std::string>& v) {
            std::string s = "[";
            for (size_t i = 0; i < v.size(); ++i) {
                if (i) s += ", ";
                s += "\"" + Json::esc(v[i]) + "\"";
            }
            return s + "]";
        };
        auto show_value = [&](const char* k) -> std::string {
            const std::string key = k;
            const ScanProfile& p = eff.values.profile;
            if (key == "targets") return list_text(p.targets);
            if (key == "engine") return p.engine.empty() ? "\"\"" : p.engine;
            if (key == "threads") return std::to_string(p.threads);
            if (key == "priority") return p.priority.empty() ? "\"\"" : p.priority;
            if (key == "exclude") return list_text(p.excludes);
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
            std::string err;
            if (!active_or_fail(s, err)) {
                fprintf(stderr, "error: %s\n", err.c_str());
                store_refusal();
                return 1;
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
        printf("Settings written: %s (%zu bytes, every key, canonical order)\n", out.c_str(),
               text.size());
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
        std::string aerr;
        if (!active_or_fail(act, aerr)) {
            fprintf(stderr, "error: %s\n", aerr.c_str());
            store_refusal();
            return 1;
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
            const size_t cut = dest.find_last_of("/\\");
            if (cut != std::string::npos) {
                std::error_code ec;
                fs::create_directories(fs::path(dest.substr(0, cut)), ec);
            }
        }
        std::string werr;
        const std::string applied_text = runsettings_canonical_text(s);
        if (!runsettings_write_text(dest, applied_text, werr)) {
            fprintf(stderr, "error: %s\n", werr.c_str());
            return 1;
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
            if (std::remove(store.c_str()) != 0) {
                fprintf(stderr, "error: cannot delete %s: %s\n", store.c_str(), strerror(errno));
                return 1;
            }
            printf("Reset: removed %s. The built-in defaults are back in force.\n", store.c_str());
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

// ------------------------------------------------------------------ output
void banner() {
    printf("Volundex %s - open-source disk space intelligence\n", VOLUNDEX_VERSION);
}

void usage() {
    banner();
    printf(
        "\nUsage: volundex <command> [path] [options]\n"
        "\nCommands\n"
        "  scan <path>...      scan one or more paths into ONE combined tree\n"
        "                     (overlapping paths are rejected; duplicates collapse)\n"
        "                       --engine walk        walker engine (default and only\n"
        "                                            engine on Linux)\n"
        "                       --exclude GLOB       glob to skip, repeatable\n"
        "                       --excludes A,B       the same as one comma list\n"
        "                       --exclude-query E    typed exclusion rule in the query\n"
        "                                            language, applied before descent\n"
        "                       --only-ext LIST      keep only these extensions (jpg,png)\n"
        "                       --only-newer AGE     keep files modified within AGE\n"
        "                                            (30d, 6w, 1y)\n"
        "                       --only-created AGE   keep files created within AGE\n"
        "                       --follow             descend into symlinks\n"
        "                       --threads N          walker threads (default: all cores)\n"
        "                       --snapshot FILE      write a .volundex snapshot\n"
        "                       --json [FILE]        write the JSON report (stdout when\n"
        "                                            FILE is omitted)\n"
        "                       --csv FILE  --html FILE  --pdf FILE  --xlsx FILE\n"
        "                       --xml FILE  --text FILE\n"
        "                                            write these reports; several at once\n"
        "                                            is fine, and --columns, --depth,\n"
        "                                            --min-size, --elements and --sort\n"
        "                                            shape them\n"
        "                       --profile FILE       run a scan profile (`profile init`)\n"
        "                       --settings FILE      use this settings file for one scan\n"
        "                       --priority P         idle, lowest or normal\n"
        "                       --no-history         do not record this scan's totals\n"
        "                       --top N              list the N largest files afterwards\n"
        "                       --fail-over SIZE     exit 2 when the total exceeds SIZE\n"
        "  du <path>           largest subdirectories, du-style\n"
        "                       [--top N] [--json [FILE]]\n"
        "  top <path>          largest files under a path\n"
        "                       [--top N | --count N | --limit N] [--min-size SIZE]\n"
        "                       [--json [FILE]]\n"
        "  find <path>         find files/folders: --name GLOB, --search TEXT or\n"
        "                       --query EXPR; --search is the basic search box\n"
        "                       (case-insensitive name substring or glob, files and\n"
        "                       folders; --kind files|folders|both)\n"
        "                       EXPR is property:operator:value with AND (space),\n"
        "                       OR (,), parentheses and backslash escapes, e.g.\n"
        "                       'size:>1G age:<30d ext~iso' or \"group:Video files\"\n"
        "                       metadata shortcuts: --author/--title/--company/\n"
        "                       --camera/--software TEXT (ANDed with the rest)\n"
        "                       --min-size SIZE, --older-than DAYS, --limit N,\n"
        "                       --json [FILE]\n"
        "  dupes <path>        find duplicate files (--min-size, --limit, --json [FILE],\n"
        "                       --by content|name|size|size+name|size+date|\n"
        "                       name-noext|size+name+date, --keep newest|oldest|none,\n"
        "                       --only-ext LIST, --folders [--no-verify] [--max-dirs N]\n"
        "                       [--max-hash-mb N])\n"
        "  unique <path>       list files with no byte-identical twin; reports what a\n"
        "                       dedupe would remove without removing anything\n"
        "                       (--hash-budget-mb, --hash-cap, --json [FILE])\n"
        "  snapshot <path>     scan and write <path>.volundex (--out FILE names it)\n"
        "  snapshot save P     scan P and write P.volundex (--out FILE)\n"
        "  snapshot load FILE  load a snapshot and print its totals\n"
        "                       [--json [FILE]]\n"
        "  snapshot list [DIR] list snapshots (default: <data dir>/snapshots)\n"
        "                       [--json [FILE]]\n"
        "  snapshot header F   print one snapshot's header and file details\n"
        "  snapshot diff A B   compare two snapshots (--top N)\n"
        "  diff <a> <b>        compare two snapshots (--top N)\n"
        "  compare <a> <b>     compare two directories by the path relative to each\n"
        "                       root: what is only in A, only in B, or differs in\n"
        "                       size or shape. The roots may be named differently\n"
        "                       --limit N       rows printed, largest delta first\n"
        "                                       (default 200, 0 = all)\n"
        "                       --min-delta S   hide rows below S bytes (512, 1M)\n"
        "                       --json [FILE]   every row that survived --min-delta\n"
        "                       exit 0 identical, 1 differences, 2 error\n"
        "  history [path]      recorded sizes over time (--limit N)\n"
        "                       --svg FILE | --html FILE  draw the line chart\n"
        "  export <snap>       write csv/json/html/pdf/xlsx/xls/xml/sqlite/text/rtf\n"
        "                       --format F, --out FILE\n"
        "                       --view files|folders|extensions|owners|ages|top|dupes|\n"
        "                              depth  one UI view as a standalone list\n"
        "                              (--format csv|json|txt|html, --limit N)\n"
        "                       --columns name,size,owner  (canonical order applied)\n"
        "                       --depth N  --min-size SIZE  --elements all|folders|files\n"
        "                       --no-headers  --title TEXT  --units bytes|auto|KiB..TiB\n"
        "                       --sort name|size|alloc|files|mtime\n"
        "                       --compare FILE  baseline for growth/pctgrowth columns\n"
        "                       --sheets A,B  --sheet NAME  --append  (Excel only)\n"
        "                       --separator tab|comma|semicolon|space  (text only)\n"
        "  serve               start the HTTP API + web UI\n"
        "                       --port N (0 = OS picks)  --bind 127.0.0.1\n"
        "                       --data-dir D  --token TOKEN | --token-file FILE | --no-token\n"
        "                       --open\n"
        "  doctor              print a platform and deployment self-report\n"
        "  selftest            run the built-in test suite\n"
        "  profile init [--out FILE] | profile check FILE.json\n"
        "  settings show [--json] | export | import FILE [--apply] | reset |\n"
        "           init [--out FILE] | check FILE.json\n"
        "  --version           print the version (Volundex %s)\n"
        "  --help, -h          this text\n"
        "\nOptions\n"
        "  --quiet             no progress chatter; errors still reach stderr\n"
        "  --no-history        do not append this scan to history.tsv\n"
        "  --json [FILE]       machine-readable output (stdout when FILE is omitted)\n"
        "  --out FILE          output file for snapshot/export artefacts\n"
        "  --engine walk       walker engine (default and only engine on Linux)\n"
        "  --threads N         walker threads (default: all cores)\n"
        "  --exclude GLOB      skip paths matching the glob (repeatable)\n"
        "  --excludes A,B      the same as one comma-separated list\n"
        "  --exclude-query E   typed exclusion rule in the query language\n"
        "  --only-ext LIST     keep only these extensions (jpg,png)\n"
        "  --only-newer AGE    keep files modified within AGE (30d, 6w, 1y)\n"
        "  --follow            descend into symlinks\n"
        "  --snapshot FILE     write a .volundex snapshot after the scan\n"
        "  --min-size SIZE     filter rows below SIZE (K/M/G/T suffixes, binary)\n"
        "  --limit N           row cap (command-specific default)\n"
        "  --top N             row cap for du/top/diff\n"
        "\nLinux notes\n"
        "  Sizes accept K/M/G/T suffixes (binary, 1024-based).\n"
        "  The NTFS/MFT engine, VSS shadow copies, USN refresh, the Windows\n"
        "  service host, printing, SMB shares, Explorer integration and the\n"
        "  Task Scheduler commands exist on Windows only: asking for any of\n"
        "  them here prints \"not supported on Linux\" and exits 2.\n"
        "  The data directory is $VOLUNDEX_DATA_DIR, else $XDG_DATA_HOME/volundex,\n"
        "  else $HOME/.local/share/volundex (override with --data-dir).\n",
        VOLUNDEX_VERSION);
}

// -------------------------------------------------------------------- main
int cli_main(int argc, char** argv) {
    Args a;
    parse_args(argc, argv, a);

    // Commands that exist on Windows only are answered before option
    // validation, so the feature is named, not one of its flags.
    for (const Unsupported& u : kUnsupportedCommands) {
        if (a.command == u.name) {
            fprintf(stderr, "error: %s\n", u.why);
            return 2;
        }
    }

    // Reject an unknown option before any work happens: silently accepting
    // `--exlude` would scan everything the user meant to skip.
    for (const auto& kv : a.opt) {
        if (!kv.first.empty() && kv.first[0] == '_') continue;
        for (const Unsupported& u : kUnsupportedOptions) {
            if (kv.first == u.name) {
                fprintf(stderr, "error: %s\n", u.why);
                return 2;
            }
        }
        if (!option_known(kv.first)) {
            fprintf(stderr, "error: unknown option --%s (see `volundex --help`)\n",
                    kv.first.c_str());
            return 2;
        }
        if (!option_applies(a.command, kv.first)) {
            fprintf(stderr, "error: `volundex %s` has no option --%s (see `volundex --help`)\n",
                    a.command.c_str(), kv.first.c_str());
            return 2;
        }
    }

    // Numeric options are validated before dispatch: Args::num() falls back to
    // the default when parse_size() fails, which would silently disable a
    // filter and still report success.
    {
        auto digits_only = [](const std::string& v) {
            if (v.empty()) return false;
            for (char c : v)
                if (!isdigit((unsigned char)c)) return false;
            return true;
        };
        auto age_ok = [](const std::string& v) {
            size_t i = 0;
            while (i < v.size() && isdigit((unsigned char)v[i])) ++i;
            if (i == 0) return false;
            if (i == v.size()) return true;
            if (i + 1 != v.size()) return false;
            const char u = (char)tolower((unsigned char)v[i]);
            return u == 'd' || u == 'w' || u == 'm' || u == 'y';
        };
        auto validate_size = [&](const char* n) -> bool {
            if (!a.has(n)) return true;
            const std::string v = a.get(n);
            if (v.empty()) {
                fprintf(stderr, "error: --%s needs a value\n", n);
                return false;
            }
            bool ok = false;
            parse_size(v, &ok);
            if (!ok) {
                fprintf(stderr, "error: --%s must be a size such as 4096 or 1M (got \"%s\")\n",
                        n, v.c_str());
                return false;
            }
            return true;
        };
        auto validate_int = [&](const char* n) -> bool {
            if (!a.has(n)) return true;
            const std::string v = a.get(n);
            if (v.empty()) {
                fprintf(stderr, "error: --%s needs a value\n", n);
                return false;
            }
            if (!digits_only(v)) {
                fprintf(stderr, "error: --%s must be an integer (got \"%s\")\n", n, v.c_str());
                return false;
            }
            errno = 0;
            const long long val = strtoll(v.c_str(), nullptr, 10);
            if (errno == ERANGE || val > 2147483647LL) {
                fprintf(stderr, "error: --%s is out of range (got \"%s\")\n", n, v.c_str());
                return false;
            }
            return true;
        };
        for (const char* n : {"min-size", "min_size", "min-delta", "fail-over"})
            if (!validate_size(n)) return 2;
        for (const char* n : {"threads", "depth", "older-than", "limit", "count", "top",
                              "port", "max-dirs", "max-hash-mb", "hash-budget-mb",
                              "hash-cap"})
            if (!validate_int(n)) return 2;
        for (const char* n : {"only-created", "only-newer"}) {
            if (!a.has(n)) continue;
            const std::string v = a.get(n);
            if (v.empty()) {
                fprintf(stderr, "error: --%s needs a value\n", n);
                return 2;
            }
            if (!age_ok(v)) {
                fprintf(stderr, "error: --%s must be an age such as 30d, 6w or 1y (got \"%s\")\n",
                        n, v.c_str());
                return 2;
            }
        }
        if (a.command == "dupes" && a.has("keep")) {
            const std::string v = a.get("keep");
            if (v != "newest" && v != "oldest" && v != "none") {
                fprintf(stderr, "error: --keep must be one of: newest, oldest, none (got \"%s\")\n",
                        v.c_str());
                return 2;
            }
        }
        if (a.command == "serve" && a.has("port")) {
            const long long p = a.num("port", 0);
            if (p < 0 || p > 65535) {
                fprintf(stderr, "error: --port %lld is out of range (1-65535, or 0 for an "
                                "OS-chosen port)\n", p);
                return 1;
            }
        }
    }

    // help / version, in either order
    const bool help = a.command.empty() || a.command == "help" || a.command == "-h" ||
                      a.command == "--help" || a.has("help") || a.has("h");
    if (a.command == "version" || a.has("version")) {
        printf("Volundex %s\n", VOLUNDEX_VERSION);
        return 0;
    }
    if (help) {
        usage();
        return 0;
    }

    const std::string cmd = a.command;
    if (cmd == "selftest") return cmd_selftest();
    if (cmd == "doctor") return cmd_doctor(a);
    if (cmd == "serve") return cmd_serve(a);
    if (cmd == "scan") return cmd_scan(a);
    if (cmd == "du") return cmd_du(a);
    if (cmd == "top") return cmd_top(a);
    if (cmd == "find") return cmd_find(a);
    if (cmd == "dupes") return cmd_dupes(a);
    if (cmd == "unique") return cmd_unique(a);
    if (cmd == "snapshot") return cmd_snapshot(a);
    if (cmd == "diff") return cmd_diff(a);
    if (cmd == "compare") return cmd_compare(a);
    if (cmd == "history") return cmd_history(a);
    if (cmd == "export") return cmd_export(a);
    if (cmd == "profile") return cmd_profile(a);
    if (cmd == "settings") return cmd_settings(a);

    fprintf(stderr, "error: unknown command '%s'. Try `volundex --help`.\n", cmd.c_str());
    return 1;
}

} // namespace
} // namespace volundex

int main(int argc, char** argv) {
    return volundex::cli_main(argc, argv);
}
