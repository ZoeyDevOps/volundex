// Volundex - global excludes, read-only mode and restricted mode
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// ------------------------------------------------------------ global excludes
// Global typed exclude rules (parity row 62): a small editable rule
// list in the query language, applied to a scan/search only when the run opts
// in with --use-excludes (per-search opt-in, matching TreeSize's global
// exclude editor). The file is data: one rule per line, '#' comments allowed,
// every rule compiled before it is stored or used.
std::string excludes_store_path() {
    std::wstring base;
    wchar_t buf[32768] = {0};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    if (n > 0 && n < 32768) base.assign(buf, n);
    else base = L".";
    return wide_to_utf8(base) + "\\Volundex\\excludes.txt";
}

std::string trim_text(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

bool excludes_parse(const std::string& text, std::vector<std::string>& rules, std::string& err) {
    rules.clear();
    err.clear();
    size_t pos = 0;
    int lineno = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        ++lineno;
        if (lineno == 1 && line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
            line = line.substr(3);
        line = trim_text(line);
        if (!line.empty() && line[0] != '#') {
            if (line.size() > 4096) {
                err = "excludes line " + std::to_string(lineno) + ": rule is longer than 4096 bytes";
                return false;
            }
            QueryError qe;
            if (!Query::compile(line, qe)) {
                err = "excludes line " + std::to_string(lineno) + ": query error at offset " +
                      std::to_string(qe.offset) + ": " + qe.message;
                return false;
            }
            rules.push_back(line);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return true;
}

std::string excludes_format(const std::vector<std::string>& rules) {
    std::string out = "# Volundex global typed exclude rules (one query expression per line).\n"
                      "# Applied only when a command passes --use-excludes.\n";
    for (const std::string& r : rules) { out += r; out += '\n'; }
    return out;
}

bool excludes_load_path(const std::string& path, std::vector<std::string>& rules, std::string& err) {
    rules.clear();
    err.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND || errno == ENOENT) return true;   // none yet
        err = "cannot read " + path;
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    return excludes_parse(text, rules, err);
}

bool excludes_save_path(const std::string& path, const std::vector<std::string>& rules, std::string& err) {
    const size_t cut = path.find_last_of("\\/");
    if (cut != std::string::npos)
        CreateDirectoryW(utf8_to_wide(path.substr(0, cut)).c_str(), nullptr);
    return runsettings_write_text(path, excludes_format(rules), err);
}

// Union of the explicit --exclude-query and the selected global rules: every
// rule excludes what it matches, so multiple rules combine as OR (',').
std::string excludes_combined(const std::string& explicit_q,
                              const std::vector<std::string>& rules) {
    std::string out;
    auto add = [&](const std::string& q) {
        if (q.empty()) return;
        if (!out.empty()) out += " , ";
        out += "(" + q + ")";
    };
    add(explicit_q);
    for (const std::string& r : rules) add(r);
    return out;
}

bool excludes_load_active(std::vector<std::string>& rules, std::string& err) {
    return excludes_load_path(excludes_store_path(), rules, err);
}

// ------------------------------------------------------------ read-only mode
// parity row 109 (/READONLYMODE, "reporting only"): Volundex never
// writes to the scanned tree by construction; this lockdown additionally
// refuses the configuration/automation side effects (settings mutation,
// Task Scheduler registration, context-menu/event-log registration, global
// exclude edits, history appends). Explicit report outputs (--out, --snapshot,
// --csv, --json FILE) remain allowed: that is the reporting the mode is for.
bool read_only_mode(const Args& a) {
    return a.has("read-only") || a.get("_flag") == "--read-only";
}

int readonly_refuse(const char* what) {
    fprintf(stderr,
            "error: read-only mode: %s is disabled (drop --read-only for a normal run)\n",
            what);
    return 2;
}

bool readonly_blocks_action(const std::string& action) {
    static const char* const blocked[] = {
        "schedule-create", "schedule-remove", "settings-import", "settings-reset",
        "settings-init", "context-menu", "register-source", "excludes-edit",
        "history-append",
    };
    for (const char* b : blocked) if (action == b) return true;
    return false;
}

// --------------------------------------------------------- restricted mode
// parity row 221 (/RESTRICTEDMODE true): hide the administrator
// surface from non-admin users. --restricted-mode (or VOLUNDEX_RESTRICTED=1) is
// a CLI/env switch, not a policy key: it refuses schedule create/remove,
// context-menu registration, --register-source, settings import/reset/init,
// exclude edits, search-template edits and history appends with exit 2.
// Scanning and report output remain available - that is what restricted users
// are meant to do.
bool restricted_env_on() {
    const char* v = std::getenv("VOLUNDEX_RESTRICTED");
    if (!v || !*v) return false;
    std::string s;
    for (const char* p = v; *p; ++p) s.push_back((char)tolower((unsigned char)*p));
    return s == "1" || s == "true" || s == "yes" || s == "on";
}

bool restricted_mode(const Args& a) {
    return a.has("restricted-mode") || a.get("_flag") == "--restricted-mode" ||
           restricted_env_on();
}

int restricted_refuse(const char* what) {
    fprintf(stderr,
            "error: restricted mode: %s is disabled (drop --restricted-mode or unset "
            "VOLUNDEX_RESTRICTED for a normal run)\n",
            what);
    return 2;
}

bool restricted_blocks_action(const std::string& action) {
    static const char* const blocked[] = {
        "schedule-create", "schedule-remove", "settings-import", "settings-reset",
        "settings-init", "context-menu", "register-source", "excludes-edit",
        "search-template-edit", "history-append",
    };
    for (const char* b : blocked) if (action == b) return true;
    return false;
}

// `volundex excludes`: list or edit the global typed exclude rule list.
int cmd_excludes(const Args& a) {
    const bool json = a.has("json");
    if (!json) banner();
    const std::string path = excludes_store_path();
    std::vector<std::string> rules;
    std::string err;
    if (!excludes_load_path(path, rules, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    const bool editing = a.has("add") || a.has("remove") || a.has("clear");
    if (editing && read_only_mode(a))
        return readonly_refuse("editing global exclude rules");
    if (editing && restricted_mode(a))
        return restricted_refuse("editing global exclude rules");
    if (a.has("clear")) rules.clear();
    if (a.has("add")) {
        for (const std::string& raw : a.all("add")) {
            const std::string rule = trim_text(raw);
            if (rule.empty()) {
                fprintf(stderr, "error: --add needs a query expression, e.g. --add 'ext:=.tmp'\n");
                return 2;
            }
            QueryError qe;
            if (!Query::compile(rule, qe)) {
                fprintf(stderr, "error: --add %s: query error at offset %zu: %s\n",
                        rule.c_str(), qe.offset, qe.message.c_str());
                return 2;
            }
            if (std::find(rules.begin(), rules.end(), rule) == rules.end())
                rules.push_back(rule);
        }
    }
    if (a.has("remove")) {
        for (const std::string& raw : a.all("remove")) {
            const std::string spec = trim_text(raw);
            if (spec.empty()) {
                fprintf(stderr, "error: --remove needs a 1-based rule number or the rule text\n");
                return 2;
            }
            bool removed = false;
            bool numeric = !spec.empty();
            for (char c : spec) if (c < '0' || c > '9') numeric = false;
            if (numeric) {
                const long idx = strtol(spec.c_str(), nullptr, 10);
                if (idx >= 1 && (size_t)idx <= rules.size()) {
                    rules.erase(rules.begin() + (idx - 1));
                    removed = true;
                }
            } else {
                auto it = std::find(rules.begin(), rules.end(), spec);
                if (it != rules.end()) { rules.erase(it); removed = true; }
            }
            if (!removed) {
                fprintf(stderr, "error: --remove %s: no such rule\n", spec.c_str());
                return 1;
            }
        }
    }
    if (editing) {
        if (!excludes_save_path(path, rules, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
    }
    if (json) {
        Json j;
        j.obj();
        j.key("store").v(path);
        j.key("count").v((unsigned long long)rules.size());
        j.key("rules").arr();
        for (const std::string& r : rules) j.v(r);
        j.end_arr().end_obj();
        const std::string file = a.get("json");
        if (!file.empty()) {
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.out.size());
        } else {
            printf("%s\n", j.out.c_str());
        }
        return 0;
    }
    if (editing) printf("Global exclude rules saved: %s\n", path.c_str());
    printf("Global typed exclude rules (%zu) in %s\n", rules.size(), path.c_str());
    for (size_t i = 0; i < rules.size(); ++i)
        printf("  %zu. %s\n", i + 1, rules[i].c_str());
    if (rules.empty()) printf("  (none)\n");
    printf("  apply to a scan/search with --use-excludes\n");
    return 0;
}

int cmd_context_menu(const Args& a) {
    banner();
    if (restricted_mode(a))
        return restricted_refuse("changing the Explorer context menu");
    if (read_only_mode(a) && !a.has("print-only"))
        return readonly_refuse("changing the Explorer context menu");
    if (!a.command.empty()) {
        fprintf(stderr, "error: --register-context-menu and --unregister-context-menu are used "
                        "without a command\n");
        return 2;
    }
    const bool reg = flag_given(a, "register-context-menu");
    const bool unreg = flag_given(a, "unregister-context-menu");
    if (reg == unreg) {
        fprintf(stderr, "error: give exactly one of --register-context-menu or "
                        "--unregister-context-menu\n");
        return 2;
    }
    const CtxScope scope = a.has("machine") ? CtxScope::machine : CtxScope::user;
    const bool print_only = a.has("print-only");

    std::string out, err;
    bool ok = false;
    if (reg) {
        const std::wstring exe = current_exe_path();
        if (exe.empty()) {
            fprintf(stderr, "error: cannot determine the running executable's path "
                            "(GetModuleFileNameW failed)\n");
            return 1;
        }
        ok = ctx_install(scope, exe, print_only, out, err);
    } else {
        ok = ctx_remove(scope, print_only, out, err);
    }
    printf("%s", out.c_str());
    fflush(stdout);   // the plan goes out before any error, in order, on a console
    if (ok) return 0;

    fprintf(stderr, "error: %s\n", err.c_str());
    if (scope == CtxScope::machine && err.find("(Win32 5)") != std::string::npos) {
        fprintf(stderr, "       --machine writes HKLM\\Software\\Classes and needs an elevated "
                        "shell;\n       without one, drop --machine to register for the current "
                        "user only.\n");
    }
    return 1;
}

// Explorer closes the console the instant the process exits, so a context-menu
// run would flash a window and lose the summary. --pause waits for one key, and
// only when there is a console attached: a script that passes it with redirected
// input gets EOF and carries on.
void pause_before_exit() {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (!in || in == INVALID_HANDLE_VALUE || !GetConsoleMode(in, &mode)) return;
    printf("\nPress Enter to close this window.\n");
    fflush(stdout);
    wchar_t ch[2] = {0, 0};
    DWORD got = 0;
    ReadConsoleW(in, ch, 1, &got, nullptr);
}

// The Explorer menu runs `"<exe>" scan "<folder>" --pause`. --print-only prints
// that command line, with the path resolved exactly as a scan would resolve it,
// and exits without touching a disk - it is how the registered command is
// checked end to end.
int scan_print_only(const Args& a) {
    if (a.path.empty()) {
        fprintf(stderr, "error: --print-only needs the path a scan would take, "
                        "e.g. volundex scan C:\\ --print-only\n");
        return 1;
    }
    std::wstring path;
    std::string perr;
    if (!normalise_cli_target(wide_to_utf8(a.path), path, perr)) {
        fprintf(stderr, "error: %s\n", perr.c_str());
        return 1;
    }
    std::wstring cmd = L"\"" + current_exe_path() + L"\" scan \"" + path + L"\"";
    if (a.has("pause")) cmd += L" --pause";
    printf("%s\n", wide_to_utf8(cmd).c_str());
    return 0;
}

} // namespace volundex::cli
