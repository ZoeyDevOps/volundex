// Volundex - what the parts of the command line program share
// SPDX-License-Identifier: Apache-2.0
//
// The program is one executable in several files, one per group of commands:
//   main.cpp          the command line: arguments, output, and which command runs
//   cli_shell.cpp     Explorer: the right-click menu entries
//   cli_restrict.cpp  global excludes, read-only mode and restricted mode
//   cli_scan.cpp      scanning: targets, options, live progress, `scan` and its reports
//   cli_find.cpp      `find` with its saved searches, `unique` and `dupes`
//   cli_export.cpp    `compare`, `diff`, `export`, `chart`, `print`, `zip`, `refresh` and snapshots
//   cli_selftest.cpp  `selftest`: the checks of the program as a whole
//   cli_shares.cpp    `drives`, `shares` and the saved list of network shares
//   cli_settings.cpp  `history`, `settings` and `profile`
//   cli_serve.cpp     `doctor`, `open` and `serve`: the local server and its window
//   cli_schedule.cpp  `schedule` and `run`: scheduled tasks
//   cli_service.cpp   `service`: Volundex as a Windows service
//   cli_delete.cpp    `delete`: the only command that takes something off a disk
// Everything here is in volundex::cli and only for those files.
#pragma once
#include "api.h"
#include "applaunch.h"
#include "audit.h"
#include "common.h"
#include "compare.h"
#include "delete.h"
#include "volundex_version.h"
#include "ntfs.h"
#include "http.h"
#include "assets.h"
#include "content.h"
#include "metadata.h"
#include "usn.h"
#include "query.h"
#include "report.h"
#include "xls.h"
#include "profile.h"
#include "eventlog.h"
#include "history.h"
#include "runsettings.h"
#include "textreport.h"
#include "zipwrite.h"
#include "print.h"
#include "snapshot.h"
#include "targets.h"
#include "dupfolders.h"
#include "vhd.h"
#include "zip.h"
#include "ziptree.h"
#include "xmlio.h"
#include "sqlite_out.h"
#include "vss.h"

// winsock2.h must precede windows.h; WIN32_LEAN_AND_MEAN (set by CMake) keeps
// windows.h from pulling the old winsock.h in behind our back.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <sddl.h>   // ConvertStringSecurityDescriptorToSecurityDescriptorW (service DACLs)
#include <aclapi.h> // GetNamedSecurityInfoW (service token-file DACL selftest)
#include <shellapi.h>
#include <winver.h>

// The three sysadmin probes. They include <windows.h> themselves, so they come
// after the winsock block above.
#include "shares.h"
#include "volumes.h"
#include "watch.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace volundex::cli {

struct Args {
    std::wstring command;
    std::wstring path;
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
        std::string v = get(k);
        if (v.empty()) return def;
        bool ok = false;
        uint64_t n = parse_size(v, &ok);
        return ok ? (long long)n : def;
    }
};

struct CtxEntry {
    std::wstring root;            // "HKCU" or "HKLM", the form reg.exe shows
    std::wstring subkey;          // Software\Classes\Directory\shell\Volundex
    std::wstring command_subkey;  // the same, plus \command
    std::wstring key;             // root\subkey, for printing and reading back
    std::wstring command_key;     // root\command_subkey
    std::wstring label;           // the menu text
    std::wstring icon;            // "<exe>,0"
    std::wstring command;         // "<exe>" scan "<folder>" --pause
};

// What the registry says right now: used by doctor and by ctx_remove's read-back.
struct CtxState {
    bool present = false;   // the key exists
    std::wstring command;   // its command value, empty when present but broken
};

enum class CtxScope { user, machine };

// ------------------------------------------------------- scanning a snapshot
// --vss-create. The snapshot has to outlive the scan: dupes, unique, find and
// several report columns read files after the tree is built, and they used to
// find the snapshot already deleted and report "no duplicates" with exit 0. So
// the command owns it, and finish_vss_scan() ends it after the last read.
struct VssScan {
    VssSnapshot session;
    ShadowCopy  shadow;
    bool keep = false;
    bool quiet = false;
};

extern std::unique_ptr<VssScan> g_vss_scan;

// Covers a command that ends with an exception.
struct VssScanGuard {
    ~VssScanGuard() {
        if (!g_vss_scan) return;
        scan_source_clear();
        g_vss_scan.reset();
    }
};

enum class TreeFileKind { Snapshot, Xml, Sqlite };

struct SearchSettingsFile {
    std::string name;
    std::string template_ref;
    std::string query, glob, search;
    std::string kind;
    long long limit = -1;
    std::string min_size;
    long long older_than = -1;
    std::vector<std::string> paths;
};

// How long a stopping service waits for requests in flight. Below Windows'
// default 5 s service shutdown budget (WaitToKillServiceTimeout).
inline constexpr DWORD kServeStopGraceMs = 3000;

// Set when a settings file (or --eventlog) asks for errors to reach the Windows
// Event Log; the scan failure paths consult it.
extern bool g_eventlog_on;

// Set by main() for `volundex scan`: the process ends right after the command, so
// the tree of a whole drive - a gigabyte in millions of small pieces - is left
// for Windows to take back at once instead of being freed piece by piece (about
// half a second). Scans inside serve, schedules and the selftest free as usual.
extern bool g_scan_then_exit;

// Set only by the Windows service host (volundex_service_main) before it calls
// cmd_serve. Signalled by the service control handler; null for a console
// `volundex serve`, which runs until Ctrl+C ends the process.
extern HANDLE g_serve_stop_event;

// ---- main.cpp
void banner();
bool parse_args(const std::vector<std::wstring>& raw, Args& a, std::string& err);
const char* bar(double pct, char* buf, size_t n);
bool normalise_cli_target(const std::string& in, std::wstring& out, std::string& err);
bool collect_targets(const Args& a, std::vector<std::wstring>& paths, std::string& err,
                     const std::vector<std::string>* profile_targets = nullptr);
long long age_days(const std::string& s);
int effective_scan_threads(int requested);
void parse_ext_list(const std::string& csv, std::vector<std::string>& out);
std::string policy_list_text(const std::vector<std::string>& v);
bool policy_cli_conflict(const Args& a, const PolicySettings& pol, std::string& err);
void apply_policy_profile(const PolicySettings& pol, ScanProfile& p);
bool profile_check_for_scan(const ScanProfile& p, std::string& err);

// ---- cli_shell.cpp
std::wstring current_exe_path();
CtxEntry ctx_entry(const std::wstring& root, bool background, const std::wstring& exe,
                   const std::wstring& app = {});
std::string win32_error_text(LSTATUS st);
LSTATUS reg_write_sz(HKEY hroot, const std::wstring& subkey, const wchar_t* name,
                     const std::wstring& value);
LSTATUS reg_read_sz(HKEY hroot, const std::wstring& subkey, const wchar_t* name,
                    std::wstring& out);
LSTATUS reg_delete_value(HKEY hroot, const std::wstring& subkey, const wchar_t* name);
bool reg_key_exists(HKEY hroot, const std::wstring& subkey);
CtxState ctx_state(HKEY hroot, bool background);
bool ctx_install(CtxScope scope, const std::wstring& exe, bool print_only, std::string& out,
                 std::string& err);
bool ctx_remove(CtxScope scope, bool print_only, std::string& out, std::string& err);
bool flag_given(const Args& a, const char* name);

// ---- cli_restrict.cpp
std::string trim_text(const std::string& s);
bool excludes_parse(const std::string& text, std::vector<std::string>& rules, std::string& err);
std::string excludes_combined(const std::string& explicit_q,
                              const std::vector<std::string>& rules);
bool excludes_load_active(std::vector<std::string>& rules, std::string& err);
bool read_only_mode(const Args& a);
int readonly_refuse(const char* what);
bool readonly_blocks_action(const std::string& action);
bool restricted_mode(const Args& a);
int restricted_refuse(const char* what);
bool restricted_blocks_action(const std::string& action);
int cmd_excludes(const Args& a);
int cmd_context_menu(const Args& a);
void pause_before_exit();
int scan_print_only(const Args& a);

// ---- cli_scan.cpp
int cmd_scan_paths(const Args& a);
int scan_fail_code(const std::string& err);
int finish_vss_scan(int rc);
bool vss_options_refused(const Args& a, const std::string& cmd, std::string& why);
bool do_scan(const Args& a, Tree& tree, ScanResult& out, ScanStats& st, std::string& err,
             std::vector<RootTotal>* per_root = nullptr,
             const ScanProfile* prof = nullptr);
ProfileOverrides overrides_from_args(const Args& a);
int cmd_scan(const Args& a);
int cmd_du(const Args& a);
int cmd_top(const Args& a);
bool basic_search_match(const std::wstring& name, const std::wstring& term);
bool find_kind_from_arg(const std::string& raw, bool& want_files, bool& want_dirs);

// ---- cli_find.cpp
std::string search_templates_path();
bool search_settings_parse_text(const std::string& text, SearchSettingsFile& out,
                                std::string& err);
int cmd_find(const Args& a_in);
int cmd_unique(const Args& a);
int cmd_dupes(const Args& a);

// ---- cli_export.cpp
bool text_options_from_args(const Args& a, TextOptions& to, std::string& err);
bool load_tree_file(const std::string& in, Tree& tree, std::string& err,
                    TreeFileKind* kind_out = nullptr, XmlMeta* xml_meta = nullptr,
                    SnapshotProvenance* prov = nullptr);
int cmd_snapshot(const Args& a);
int cmd_diff(const Args& a);
int cmd_compare(const Args& a);
// `export SNAP --csv FILE` means `--format csv --out FILE`, as in `scan`.
bool export_file_args(const Args& in, Args& out, std::string& why);
// Commands that read one file: names an argument they would have ignored.
bool stray_argument(const Args& a, const std::string& cmd, std::string& why);
int cmd_export(const Args& a);
int cmd_print(const Args& a);
int cmd_zip(const Args& a);
int cmd_refresh(const Args& a);
int cmd_bench(const Args& a);
std::wstring selftest_scratch_path();
bool version_resource_matches(std::string& detail);
// Same, for the chart command (defined after this suite).
int cmd_chart(const Args& a);

// ---- cli_selftest.cpp
bool cli_selftest(std::string& report);
int cmd_selftest(const Args& a);

// ---- cli_shares.cpp
int cmd_drives(const Args& a);
bool shares_saved_selftest(std::string& report);
int cmd_shares(const Args& a);

// ---- cli_settings.cpp
// Defined after internal_selftest; declared here so the suite can exercise the
// settings command end to end.
int cmd_settings(const Args& a);

// ---- cli_delete.cpp
// What `delete` needs from the outside. The checks put their own here.
struct DeleteHost {
    del::Gate gate;
    del::ShellOps shell;
    del::Limits limits;
    del::Roots roots;
    del::Account who;
    bool terminal = false;                 // someone can type an answer
    std::function<std::string()> read_line;
    std::function<void(const std::string&)> out, err;
};
DeleteHost real_delete_host(const Args& a, std::string& err);
int run_delete(const Args& a, const DeleteHost& h);
int cmd_delete(const Args& a);
int cmd_watch(const Args& a);
int cmd_open(const Args& a);
int cmd_history(const Args& a);
int cmd_profile(const Args& a);

// ---- cli_serve.cpp
// Same, for serve's policy refusal test (never starts a listener on denial).
int cmd_serve(const Args& a);
int cmd_doctor(const Args& a);
bool system_tool_cmdline(const std::wstring& cmdline, std::wstring& app, std::wstring& full);
int run_and_wait(const std::wstring& cmdline);
std::wstring quote_w(const std::wstring& s);
std::wstring task_xml(const std::wstring& desc, const std::wstring& exe,
                      const std::wstring& args, const std::string& time,
                      bool weekly, const std::string& day, long long every_minutes = 0);
bool serve_stop_bounded(std::shared_ptr<HttpServer> srv, DWORD grace_ms);

// ---- cli_schedule.cpp
int cmd_schedule(const Args& a);
// Scheduler helpers/self-test, defined after the suite.
bool schedule_selftest(std::string& report);
int cmd_run(const Args& a);
void silence_console_for_silent_run();
int run_capture(const std::wstring& cmdline, std::string& out, std::string& err);

// ---- cli_service.cpp
bool service_selftest(std::string& report);
int cmd_service(const Args& a);

} // namespace volundex::cli
