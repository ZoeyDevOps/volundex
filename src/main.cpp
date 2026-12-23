// Volundex - the command line: arguments, output, and which command runs
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// ------------------------------------------------------------------ arguments
// Every long option the CLI understands. An unrecognised one is an error, not a
// no-op: `--exlude` silently scanning everything the admin meant to skip is a
// wrong answer delivered with exit 0. Keep in sync when adding a flag.
const char* const kKnownOptions[] = {
    "_extra", "_flag", "_pos", "append", "apply", "bind", "browser", "by", "columns", "count",
    "day", "depth", "elements", "engine", "exclude",    "exclude-query", "fail-over", "files", "follow-reparse", "format", "from", "h",
    "health", "help", "include-meta", "interval", "json", "keep", "limit", "list", "machine", "bold", "color", "chart",
    "min_size", "min-delta", "min-size", "name", "kind", "no-dedupe", "no-headers", "no-history", "no-open", "no-token",
    "older-than", "only-archive-bit", "only-created", "only-ext", "only-newer", "only-owner", "open",
    "out", "outline", "path", "paths-file", "pause", "port", "print-only", "priority", "profile", "query", "quiet",
    "remote", "remove", "repeat", "rescan", "search", "sheets", "snapshot", "svg", "targets", "targets-file", "threads",
    "time", "token", "token-file", "top", "usn", "vhd", "view", "weekly",
    // Chart export image size (--size WxH).
    "size",
    // These normally arrive as the leading _flag, but are accepted after a
    // command too; listing them keeps both spellings legal.
    "version", "register-context-menu", "unregister-context-menu",
    // Report-format shorthands (`volundex top src --csv`), read through a helper
    // rather than a.get(), so the first sweep of the table missed them.
    "csv", "html", "pdf", "xlsx", "xml",
    // Fleet operations: settings file, event-log sink and source registration.
    "settings", "eventlog", "register-source", "log-level", "schedule-minutes",
    // Report presentation (title / size unit / sort order / text separator).
    "title", "units", "sort", "separator",
    // Content search and metadata predicates on `find` (--content, --author,
    // --company, --camera, --software; --title doubles for find) plus the
    // Excel named-sheet flag.
    "content", "regex", "ext", "author", "company", "camera", "software", "sheet",
    // Printing.
    "printer", "header", "landscape", "points",
    // Duplicate folders and unique filtering.
    "folders", "no-verify", "max-dirs", "max-hash-mb", "hash-budget-mb", "hash-cap",
    // Comparison columns and the scheduler's export plan.
    "compare", "plan", "export", "exports", "export-dir",
    // Global typed exclude list and read-only lockdown.
    "add", "clear", "use-excludes", "read-only", "restricted-mode",
    // Saved search templates and search-settings files.
    "save-template", "template", "list-templates", "delete-template", "search-settings",
    // Scheduler task management, silent run and date-stamped exports.
    "nogui", "enable", "disable", "run", "export-task", "import-task", "date-names",
    // Scheduler export destination, repeat interval and in-process run.
    "every", "run-now",
    // VSS snapshot creation for a scan (elevated; auto-deleted unless kept).
    "vss-create", "vss-keep",
    // Saved SMB share list (--saved/--add/--remove) and service toggle.
    "saved",
    // The app window: `serve --app [--start FOLDER]`.
    "app", "start",
    // `delete`, which refuses every option that is not its own.
    "admin-mode", "permanent", "dry-run", "yes", "confirm", "confirm-count", "confirm-path",
    "force-readonly", "force-hidden", "force-system",
};

bool option_known(const std::string& k) {
    for (const char* n : kKnownOptions)
        if (k == n) return true;
    return false;
}

bool g_eventlog_on = false;

bool g_scan_then_exit = false;

std::vector<std::wstring> command_line_args() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> out;
    if (!argv) return out;
    for (int i = 0; i < argc; ++i) out.emplace_back(argv[i]);
    LocalFree(argv);
    return out;
}

// Mode flags (no value): they must not swallow the positional path that
// follows them, so `volundex scan --print-only C:\` and `volundex scan C:\
// --print-only` parse the same way.
bool flag_takes_no_value(const std::string& key) {
    static const char* const names[] = {"print-only", "pause", "machine", "vhd",
                                        "register-context-menu", "unregister-context-menu",
                                        "folders", "files", "no-verify", "read-only", "restricted-mode",
                                        "use-excludes",
                                        "eventlog", "bold", "color", "chart", "nogui", "enable",
                                        "disable", "run", "date-names", "append", "outline", "regex",
                                        "vss-create", "vss-keep", "run-now", "saved",
                                        "list-templates", "app", "no-open", "open",
                                        "admin-mode", "permanent", "dry-run", "yes", "quiet",
                                        "force-readonly", "force-hidden", "force-system"};
    for (const char* n : names)
        if (key == n) return true;
    return false;
}

bool parse_args(const std::vector<std::wstring>& raw, Args& a, std::string& err) {
    size_t i = 1;
    if (i < raw.size()) {
        std::wstring c = raw[i];
        if (!c.empty() && c[0] == L'-' && c[1] == L'-') {
            a.opt["_flag"] = {wide_to_utf8(c)};
            ++i;
        } else {
            a.command = c;
            ++i;
        }
    }
    for (; i < raw.size(); ++i) {
        std::string s = wide_to_utf8(raw[i]);
        if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
            std::string key = s.substr(2);
            std::string val;
            size_t eq = key.find('=');
            if (eq != std::string::npos) { val = key.substr(eq + 1); key = key.substr(0, eq); }
            if (val.empty() && !flag_takes_no_value(key) && i + 1 < raw.size()) {
                std::string next = wide_to_utf8(raw[i + 1]);
                if (!(next.size() > 2 && next[0] == '-' && next[1] == '-')) { val = next; ++i; }
            }
            a.opt[key].push_back(val);
        } else if (a.path.empty()) {
            a.path = raw[i];
        } else {
            a.opt["_extra"].push_back(s);
        }
    }
    (void)err;
    return true;
}

// -------------------------------------------------------------------- output
// One version, printed three ways. The numbers live in src/volundex_version.h;
// CMake turns them into the VERSIONINFO resource and the installers read the
// resource, so the banner, --version, doctor and the ARP entry cannot disagree.
void banner() {
    printf("Volundex %s - open-source disk space intelligence\n", VOLUNDEX_VERSION);
}

void usage() {
    banner();
    printf(
        "\nUsage: volundex <command> [path] [options]\n"
        "\nCommands\n"
        "  scan <path>...     scan one or more paths into ONE combined tree\n"
        "                     (overlapping paths are rejected; duplicates collapse)\n"
        "  du <path>          largest subdirectories, du-style\n"
        "  top <path>         largest files under a path\n"
        "  find <path>...     find files/folders: --name GLOB, --search TEXT or --query EXPR; --search is the basic search box (case-insensitive name substring or glob, files and folders; --kind files|folders|both)\n"
        "                     EXPR is property:operator:value with AND (space),\n"
        "                     OR (','), parentheses and backslash escapes, e.g.\n"
        "                     'size:>1G age:<30d ext~iso' or \"group:Video files\"\n"
        "                     --template NAME  replay a saved search template\n"
        "                     --save-template NAME --query EXPR  save one (no scan);\n"
        "                        add --search-settings FILE to also write the template\n"
        "                        as a reusable settings file\n"
        "                     --list-templates  list saved templates (--json [FILE]);\n"
        "                     --delete-template NAME  remove one (refused by --read-only)\n"
        "                     --search-settings FILE  load a search-settings JSON file\n"
        "                        (query/glob/search, kind, limit, paths); CLI flags win\n"
        "                     metadata shortcuts: --author/--title/--company/--camera/\n"
        "                     --software TEXT (ANDed with --query/--name/--search)\n"
        "                     --content TEXT searches inside files (first 64 KiB of\n"
        "                     text/HTML; docx/xlsx/pptx XML; PDF streams; zip/odt\n"
        "                     entries; gzip text) with --ext LIST and --regex\n"
        "  dupes <path>       find duplicate files (--min-size, --limit)\n"
        "                     --folders compares whole directories (--no-verify, --max-dirs)\n"
        "                     --by content|name|size|size+name|size+date|name-noext\n"
        "                        (or codes mmdc|nn|mm|mdn|mdd|nw|mmn) - compare\n"
        "                        full content, the basename anywhere, length only,\n"
        "                        or one of the combined keys\n"
        "                     --keep newest|oldest|none marks which copy to retain\n"
        "                     --only-ext LIST / --exclude PATTERN narrow the search\n"
        "                     --json [FILE]  group list for scripts (path, size,\n"
        "                        keep flag, hardlink count, reclaimable bytes)\n"
        "  unique <path>      list files with no byte-identical twin; reports what\n"
        "                     a dedupe would remove without removing anything\n"
        "                     (--hash-budget-mb, --hash-cap, --json [FILE])\n"
        "  snapshot <path>    scan and write a .volundex snapshot\n"
        "  diff <a> <b>       compare two snapshots\n"
        "  compare <a> <b>    compare two directories by the path relative to each\n"
        "                     root: what is only in A, only in B, or differs in\n"
        "                     size or shape (file vs folder). The roots may be\n"
        "                     named differently and sit on different volumes\n"
        "                     --limit N       rows printed, largest byte delta\n"
        "                                     first (default 200, 0 = all)\n"
        "                     --min-delta S   hide rows below S bytes (512, 1M)\n"
        "                     --json [FILE]   every row that survived --min-delta,\n"
        "                                     exact bytes, for scripts\n"
        "                     --engine/--threads/--exclude as for scan\n"
        "                     exit 0 identical, 1 differences, 2 error\n"
        "  refresh <snap>     apply the NTFS change journal to a snapshot instead of\n"
        "                     rescanning (needs the checkpoint that `scan --usn` writes)\n"
        "  export <snap>      write csv/json/html/pdf/xlsx/xls/xml/sqlite/text/rtf:\n"
        "                     --csv FILE, --pdf FILE ... or --format F --out FILE\n"
        "      --view V       export one UI view as a standalone list: files, folders,\n"
        "                     extensions, owners, ages, top, dupes or depth (one row per\n"
        "                     directory level); --format csv|json|txt|html, --limit N,\n"
        "                     --out FILE (the drive list is `volundex drives --json`)\n"
        "  zip <snap>         write one .zip holding report.csv/json/txt/html\n"
        "  chart <snap>       write the treemap as an image: --out FILE.bmp or FILE.png\n"
        "                     --size WxH (default 1200x800; JPEG and GIF are NOT\n"
        "                     implemented - the command refuses them by name)\n"
        "  print <snap>       print the text report (--printer, --out FILE.pdf to a\n"
        "                     PDF queue, --landscape, --header, --points; --bold/--color style title/header/folder rows, --chart adds a bar-chart page)\n"
        "      --sheets A,B   xls/xlsx: one named sheet per view (Summary,Files,Folders)\n"
        "      --sheet NAME   xlsx: name the single sheet, or the sheet appended\n"
        "      --append       xlsx: splice a new sheet into an existing .xlsx;\n"
        "                     legacy .xls refuses true append by name\n"
        "      --outline      xls only: collapsible outline groups on the Folders sheet\n"
        "                     --format F  --out FILE\n"
        "      --columns name,size,owner  (canonical order is applied)\n"
        "                     detail columns: md5, sha256 (content hashes, budgeted), link\n"
        "                     (reparse/shortcut target), pathlen, created, compr (%% saved),\n"
        "                     saved (bytes saved), acl (SDDL permissions; alias\n"
        "                     permissions), hardlinks, fileversion/filedesc (exe/dll\n"
        "                     version resource), itemtype/cameramodel (Windows Property\n"
        "                     System); see --restricted-mode below\n"
        "                     --depth N  --min-size 1M  --elements all|folders|files\n"
        "                     --no-headers\n"
        "  serve              start the HTTP API + web UI\n"
        "  schedule           register a scan as a user task (schtasks)\n"
        "                     --path P [--time 02:00] [--weekly --day SUN] [--apply]\n"
        "                     --export FORMAT --out FILE  one export written to FILE\n"
        "                     (or --export-dir DIR [--keep N] [--date-names])\n"
        "                     --every MINUTES  repeat on a TimeTrigger interval\n"
        "                     [--list] [--remove] [--name \"...\"] [--run-now]\n"
        "                     [--snapshot f.volundex]; the task runs run --plan FILE\n"
        "  history <path>     recorded sizes over time (--limit N), from scan history; --svg FILE or --html FILE draw the line chart\n"
        "  open <file>        open a saved scan (.volundex, XML export or SQLite\n"
        "                     index export) as a browsable tree\n"
        "  excludes           list or edit global typed exclude rules (--add EXPR,\n"
        "                     --remove N|EXPR, --clear, --json [FILE]); apply them\n"
        "                     to a scan or search with --use-excludes\n"
        "  bench <path>       measure scan throughput\n"
        "  drives             list drives: type, filesystem, label, capacity, free\n"
        "                     --json [FILE] prints the same list as JSON\n"
        "                     --health  add per-volume disk health: geometry, bus,\n"
        "                               S.M.A.R.T. failure prediction; says\n"
        "                               'unknown' when the device will not answer\n"
        "  shares             list local SMB shares: name, path, remark, users\n"
        "                     --remote \\\\HOST  another machine's shares, with the\n"
        "                                      current logon; never prompts, never\n"
        "                                      writes\n"
        "                     --saved | --list  saved UNC share list\n"
        "                     --add \\\\host\\share [--name LABEL] / --remove N|UNC\n"
        "                                      edit %%LOCALAPPDATA%%\\Volundex\\shares.json\n"
        "                     --json [FILE] prints the same list as JSON\n"
        "  service            install|uninstall|status Windows service hosting:\n"
        "                     install [--token FILE] [--port N] registers this exe\n"
        "                     as the service Volundex (\"<exe>\" service run, loopback\n"
        "                     HTTP with a token; needs an elevated shell);\n"
        "                     uninstall needs elevation; status is readable by all\n"
        "  delete <path>...   move files or folders to the Recycle Bin, or delete them\n"
        "                     (--permanent). Needs --admin-mode in an elevated prompt\n"
        "                     and a confirmation; --dry-run only shows what would\n"
        "                     happen. See `volundex delete --help`\n"
        "  watch <path>       print filesystem changes as they happen\n"
        "                     --interval MS  batch window (default 500)\n"
        "                     --rescan       re-measure changed folders, print the\n"
        "                                    delta in bytes\n"
        "                     --count N      stop after N batches (automation)\n"
        "  doctor             print a security and deployment self-report\n"
        "  selftest [GROUP...]  run the built-in test suite, or only those groups\n"
        "  profile init       write a ready-to-edit scan profile (JSON with //\n"
        "                     comments); [--out FILE] picks the file, which must\n"
        "                     not exist yet\n"
        "  profile check F    validate one profile without scanning (exit 0 when\n"
        "                     valid, exit 2 with the offending field otherwise)\n"
        "  settings show      print effective values with their source (policy,\n"
        "                     user or default) per key; --json for scripts,\n"
        "                     --settings FILE to preview a user file\n"
        "  settings export    write the active settings as canonical JSON (--out FILE,\n"
        "                     default volundex-settings.json; --from FILE re-emits a\n"
        "                     file instead of the active settings)\n"
        "  settings import F  validate a settings file and report what would change;\n"
        "                     nothing is written unless --apply is given (--apply\n"
        "                     [--out FILE] makes them the active settings, which every\n"
        "                     volundex scan then applies at start; --settings FILE\n"
        "                     on one scan still wins)\n"
        "  settings reset     delete the active settings file: defaults again\n"
        "  settings init      write a commented starter settings file (--out FILE)\n"
        "  settings check F   validate one settings file (exit 2 with field + byte\n"
        "                     offset when it is wrong)\n"
        "\nShell integration (Explorer right-click menu)\n"
        "  --register-context-menu    add \"Analyse with Volundex\" to the right-click\n"
        "                             menu of every folder. Writes two keys under\n"
        "                             HKCU\\Software\\Classes, so a standard user can\n"
        "                             do it: no administrator rights needed, and no\n"
        "                             shell extension DLL is loaded into Explorer.\n"
        "                             --machine writes the same two keys under HKLM\n"
        "                             (all users) and needs an elevated shell.\n"
        "  --unregister-context-menu  delete them again (--machine for the HKLM form)\n"
        "  --print-only               with either flag: print the keys and values that\n"
        "                             would be written and change nothing\n"
        "                             check what the menu runs with:\n"
        "                               volundex scan <folder> --print-only\n"
        "\nOptions\n"
        "  --profile FILE           load the whole scan configuration from a JSON\n"
        "                           profile (volundex profile init writes one); every\n"
        "                           field the command line does not override comes\n"
        "                           from it, explicit flags win. The file is data:\n"
        "                           nothing in it is ever executed\n"
        "  --targets T              extra scan target: a path, a top-level wildcard\n"
        "                           such as 'D:\\Projects\\*' (one level per wildcard\n"
        "                           component, directories only, sorted), or all-fixed\n"
        "                           (every fixed local drive)\n"
        "  --targets-file FILE      paths from a text file, one per line; lines whose\n"
        "                           first non-blank character is # are comments; blank\n"
        "                           lines ignored; UTF-8/UTF-16 BOM tolerated\n"
        "  --paths-file FILE        scan each path in a text file ON ITS OWN (not one\n"
        "                           merged tree): a per-path summary per line, --json\n"
        "                           [FILE] for the verdicts, and exit 1 when any path\n"
        "                           was refused. Accepts # comments, blank lines and\n"
        "                           UTF-8/UTF-16 BOMs like --targets-file\n"
        "  --priority P             scan-thread priority: idle, lowest, normal,\n"
        "                           above or highest (SetThreadPriority; a scheduled\n"
        "                           scan can stay a good citizen)\n"
        "  --engine auto|mft|walk   mft needs an elevated shell and a volume root\n"
        "  --threads N              walker threads (default: all cores)\n"
        "  --exclude PATTERN        glob to skip, repeatable (e.g. \"*\\\\node_modules\\\\*\")\n"
        "  --exclude-query EXPR     typed exclusion rule in the query language,\n"
        "                           applied before descent in the walker (name/path/\n"
        "                           ext/size/mtime/age/attrs/depth/kind, AND/OR/parens),\n"
        "                           e.g. 'ext:tmp,size:>1G' or 'name:glob:*_cache'\n"
        "  --only-ext LIST          keep only these extensions (e.g. jpg,png)\n"
        "  --vhd                    scan a VHD/VHDX disk image file instead of a\n"
        "                           folder: the image is read without mounting, no\n"
        "                           administrator rights, and the NTFS volume inside\n"
        "                           produces a normal tree (volundex du/top/find work)\n"
        "  --only-newer AGE         keep files modified within AGE (30d, 6w, 1y)\n"
        "  --only-created AGE       keep files CREATED within AGE (needs ctime)\n"
        "  --only-owner GLOB        keep files whose owner matches (DOMAIN\\user)\n"
        "  --only-archive-bit       keep only files with the archive bit set\n"
        "  --follow-reparse         descend into junctions/symlinks\n"
        "  --include-meta           include NTFS metafiles ($MFT, $Bitmap, ...)\n"
        "  --json/--csv/--html FILE write a report (also --pdf, --xlsx, --xml)\n"
        "  --snapshot FILE          write a snapshot\n"
        "  --usn                    with --snapshot: save the position in the change\n"
        "                           journal, for `refresh` (whole drive, administrator)\n"
        "  --vss-create             scan a VSS snapshot of the target's volume\n"
        "                           (creating it requires administrator privileges;\n"
        "                           the shadow is deleted after the scan unless\n"
        "                           --vss-keep is given)\n"
        "  --vss-keep               keep the created shadow copy and print its id\n"
        "  --no-history             do not record this scan in the history file\n"
        "  --log-level LEVEL        stderr diagnostics: quiet, error, warn, info or\n"
        "                           debug (default warn; settings file 'log-level'\n"
        "                           is the same setting; --log-level wins)\n"
        "  --eventlog               also write audit/serve/scan failures to the\n"
        "                           Windows Application log (Event ID 1001/1002)\n"
        "  --fail-over SIZE         exit 2 when total size exceeds SIZE\n"
        "  --depth N / --top N / --count N / --limit N\n"
        "  --min-size SIZE / --older-than DAYS / --name GLOB\n"
        "  --format csv|json|html / --out FILE\n"
        "  --port N                 TCP port (default: the OS picks a free one)\n"
        "  --bind ADDR / --open / --no-open / --token TOKEN\n"
        "  --app                    serve: open the app window and stop when it is\n"
        "                           closed (what VolundexApp.exe and a double-click run);\n"
        "                           --start FOLDER scans that folder right away\n"
        "  --browser                open in the default browser, not an app window\n"
        "  --token-file FILE        read the API token from the first line of FILE\n"
        "  --no-token               disable the auto-generated API token (any local\n"
        "                           process could then call the API; not recommended)\n"
        "  --pause                  wait for a key before exiting, when a console is\n"
        "                           attached (the Explorer menu passes this so its\n"
        "                           window stays readable)\n"
        "  --print-only             print the exact command line a scan would run and\n"
        "                           exit without scanning: this is what the Explorer\n"
        "                           menu runs, and no disk is touched\n"
        "  --read-only              reporting only: refuse settings/schedule/context-menu/\n"
        "                           event-log/excludes/template edits, history appends\n"
        "                           and delete;\n"
        "                           scans and explicit report outputs still run\n"
        "  --restricted-mode        hide admin features for non-admins (or set\n"
        "                           VOLUNDEX_RESTRICTED=1): refuses schedule create/remove,\n"
        "                           context-menu, --register-source, settings import/reset/\n"
        "                           init, exclude edits, template edits, history appends\n"
        "                           and delete;\n"
        "                           scans and reports still work. Exit code 2 on refusal\n"
        "  --quiet\n"
        "\nSizes accept K/M/G/T suffixes (binary).\n");
}

const char* bar(double pct, char* buf, size_t n) {
    int filled = (int)(pct / 100.0 * 28.0 + 0.5);
    filled = std::clamp(filled, 0, 28);
    size_t k = 0;
    for (int i = 0; i < filled && k + 1 < n; ++i) buf[k++] = '#';
    for (int i = filled; i < 28 && k + 1 < n; ++i) buf[k++] = '.';
    buf[k] = 0;
    return buf;
}

// ------------------------------------------------------------------ scanning
// CLI-side target resolution. The HTTP API's normalise_target() refuses every
// UNC target because an unauthenticated HTTP verb that makes Windows
// authenticate to a remote host leaks the caller's NTLM hash; the comment on
// that function notes the user's own command line is a different trust case.
// `normalise_cli_target` keeps the API refusal untouched and adds the narrow
// CLI allowance: a plain \\host\share[\path] the user typed (or put in a
// targets file) is validated, exists-checked and returned; device forms,
// wildcards, control characters and ".." components stay refused, and
// everything that is not a UNC path goes straight to normalise_target().
bool normalise_cli_target(const std::string& in, std::wstring& out, std::string& err) {
    out.clear();
    err.clear();
    std::wstring w = utf8_to_wide(in);
    for (auto& c : w) if (c == L'/') c = L'\\';
    const bool unc_like = w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\';
    if (!unc_like) return normalise_target(in, out, err);

    std::string shown = in.size() > 200 ? in.substr(0, 200) + "..." : in;
    if (w.size() >= 3 && w.compare(0, 3, L"\\??") == 0) {
        err = "device-style \\??\\ targets are refused: " + shown;
        return false;
    }
    if (w.size() >= 4 && w.compare(0, 4, L"\\\\.\\") == 0) {
        err = "device \\\\.\\ targets are refused: " + shown;
        return false;
    }
    if (w.size() >= 4 && w.compare(0, 4, L"\\\\?\\") == 0) {
        // Long-path spelling of a UNC path: \\?\UNC\host\share -> \\host\share
        if (w.size() >= 8 && _wcsnicmp(w.c_str() + 4, L"UNC\\", 4) == 0) {
            w = L"\\\\" + w.substr(8);
        } else {
            err = "device-style \\\\?\\ paths are not network targets (use \\\\host\\share): " + shown;
            return false;
        }
    }
    const std::wstring rest = w.substr(2);
    if (rest.empty()) {
        err = "a UNC target needs \\\\host\\share (got " + shown + ")";
        return false;
    }
    if (rest.find_first_of(L"*?") != std::wstring::npos) {
        err = "wildcards are not supported in a UNC target: " + shown;
        return false;
    }
    for (wchar_t c : rest) {
        if (c < 0x20) {
            err = "a UNC target cannot contain control characters: " + shown;
            return false;
        }
    }
    // Split host\share and reject anything that is not at least two components.
    const size_t sep1 = rest.find(L'\\');
    if (sep1 == std::wstring::npos || sep1 == 0) {
        err = "a UNC target needs \\\\host\\share (got " + shown + ")";
        return false;
    }
    const std::wstring host = rest.substr(0, sep1);
    const size_t sep2 = rest.find(L'\\', sep1 + 1);
    const std::wstring share =
        sep2 == std::wstring::npos ? rest.substr(sep1 + 1) : rest.substr(sep1 + 1, sep2 - sep1 - 1);
    if (share.empty()) {
        err = "a UNC target needs \\\\host\\share (got " + shown + ")";
        return false;
    }
    if (host.find_first_of(L" \t") != std::wstring::npos) {
        err = "a UNC host name cannot contain whitespace: " + shown;
        return false;
    }
    // Refuse ".." components before touching the network, like the API's
    // canonical_request_path does for request paths.
    {
        size_t comp = 0;
        while (comp <= w.size()) {
            size_t sep = w.find(L'\\', comp);
            size_t end = sep == std::wstring::npos ? w.size() : sep;
            if (end - comp == 2 && w[comp] == L'.' && w[comp + 1] == L'.') {
                err = "UNC targets may not contain \"..\" components: " + shown;
                return false;
            }
            if (sep == std::wstring::npos) break;
            comp = sep + 1;
        }
    }
    // Drop trailing separators beyond the share root (\\host\share stays).
    const size_t root_len = 2 + host.size() + 1 + share.size();
    while (w.size() > root_len && w.back() == L'\\') w.pop_back();
    const DWORD attr = GetFileAttributesW(w.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        err = "UNC target is not reachable or does not exist: " + shown + " (Win32 " +
              std::to_string((unsigned long)e) + ")";
        return false;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        err = "UNC target is not a folder: " + shown;
        return false;
    }
    out = w;
    return true;
}

bool is_unc_cli_target(const std::string& raw) {
    std::string s = raw;
    size_t b = s.find_first_not_of(" \t");
    if (b != std::string::npos) s = s.substr(b);
    return s.size() >= 2 && (s[0] == '\\' || s[0] == '/') && (s[1] == '\\' || s[1] == '/');
}

bool cli_path_within(const std::wstring& a, const std::wstring& b) {
    if (a.size() < b.size()) return false;
    if (_wcsnicmp(a.c_str(), b.c_str(), b.size()) != 0) return false;
    if (a.size() == b.size()) return true;
    if (b.back() == L'\\') return true;
    return a[b.size()] == L'\\';
}

// Collects everything the user pointed the scan at, in the order given:
// positional paths (the first one plus any extras), --targets entries and the
// lines of --targets-file. Wildcards and all-fixed expand here; duplicates
// collapse and overlaps are rejected in targets_resolve(). Profile targets
// join in only when the command line gave none at all: explicit CLI targets
// win, the profile's list is the default. UNC targets are resolved by
// normalise_cli_target() above (the CLI's own typed-path allowance).
bool collect_targets(const Args& a, std::vector<std::wstring>& paths, std::string& err,
                     const std::vector<std::string>* profile_targets) {
    // --vhd: the target is a disk-image FILE, not a folder. targets_resolve()
    // normalises targets through normalise_target(), which demands an existing
    // directory, so an image is resolved here directly - absolute, duplicates
    // collapsed, existence checked with a VHD-shaped error message.
    if (a.has("vhd")) {
        paths.clear();
        std::vector<std::string> raw;
        if (!a.path.empty()) raw.push_back(wide_to_utf8(a.path));
        for (const auto& e : a.all("_extra")) raw.push_back(e);
        for (const auto& t : a.all("targets"))
            if (_stricmp(t.c_str(), "all-fixed") != 0) raw.push_back(t);
        if (raw.empty()) {
            err = "no scan targets (give an image path, e.g. volundex scan backup.vhd --vhd)";
            return false;
        }
        for (const auto& r : raw) {
            std::wstring w = utf8_to_wide(r);
            for (auto& c : w) if (c == L'/') c = L'\\';
            std::vector<wchar_t> full(32768);
            DWORD n = GetFullPathNameW(w.c_str(), (DWORD)full.size(), full.data(), nullptr);
            if (n == 0 || n >= full.size()) {
                err = "cannot resolve the path: " + r;
                return false;
            }
            w.assign(full.data(), n);
            DWORD attr = GetFileAttributesW(w.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) {
                err = "image does not exist: " + wide_to_utf8(w);
                return false;
            }
            if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                err = "--vhd needs a disk-image file, not a folder: " + wide_to_utf8(w);
                return false;
            }
            bool dup = false;
            for (const auto& p : paths)
                if (_wcsicmp(p.c_str(), w.c_str()) == 0) dup = true;
            if (!dup) paths.push_back(w);
        }
        return true;
    }
    std::vector<std::string> raw;
    if (!a.path.empty()) raw.push_back(wide_to_utf8(a.path));
    for (const auto& e : a.all("_extra")) raw.push_back(e);
    // The one magic value: every fixed, ready local drive, expanded in letter
    // order. Anything else is a path or a wildcard.
    auto push_target = [&](const std::string& t) {
        if (_stricmp(t.c_str(), "all-fixed") == 0) {
            for (const auto& d : drives_list())
                if (d.fixed && d.ready) raw.push_back(d.path);
            return;
        }
        raw.push_back(t);
    };
    for (const auto& t : a.all("targets")) push_target(t);
    const std::string tf = a.get("targets-file");
    if (!tf.empty()) {
        FILE* f = fopen(tf.c_str(), "rb");
        if (!f) { err = "cannot read targets file: " + tf; return false; }
        std::string bytes;
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) bytes.append(buf, n);
        fclose(f);
        for (const auto& line : targets_parse_list(targets_file_text(bytes)))
            raw.push_back(line);
    }
    const bool cli_gave_targets = !a.path.empty() || !a.all("_extra").empty() ||
                                  a.has("targets") || a.has("targets-file");
    if (!cli_gave_targets && profile_targets)
        for (const auto& t : *profile_targets) push_target(t);

    // Split UNC rows (resolved by the CLI allowance) from local rows (still
    // through targets_resolve/normalise_target, wildcards included).
    std::vector<std::string> local_raw;
    std::vector<std::wstring> unc_paths;
    for (const auto& r : raw) {
        if (is_unc_cli_target(r)) {
            std::wstring w;
            if (!normalise_cli_target(r, w, err)) return false;
            unc_paths.push_back(w);
        } else {
            local_raw.push_back(r);
        }
    }
    std::vector<std::wstring> combined;
    if (!local_raw.empty() && !targets_resolve(local_raw, combined, err)) return false;
    for (const auto& u : unc_paths) {
        bool dup = false;
        for (const auto& p : combined)
            if (_wcsicmp(p.c_str(), u.c_str()) == 0) { dup = true; break; }
        if (!dup) combined.push_back(u);
    }
    // Same overlap rule targets_prune() applies inside one list: two targets
    // where one contains the other would count the same files twice.
    for (size_t i = 0; i < combined.size(); ++i) {
        for (size_t j = 0; j < combined.size(); ++j) {
            if (i == j) continue;
            if (cli_path_within(combined[i], combined[j])) {
                err = wide_to_utf8(combined[i]) + " is inside " + wide_to_utf8(combined[j]) +
                      " - drop the nested path; scanning " + wide_to_utf8(combined[j]) +
                      " already covers it, and keeping both would count the same files twice";
                return false;
            }
        }
    }
    paths.swap(combined);
    if (paths.empty()) {
        err = "no scan targets (give a path, --targets or --targets-file)";
        return false;
    }
    return true;
}

// "30", "30d", "6w", "3m", "1y" -> days. Zero or unparsable -> 0 (no filter).
long long age_days(const std::string& s) {
    if (s.empty()) return 0;
    long long n = 0; size_t i = 0;
    while (i < s.size() && isdigit((unsigned char)s[i])) n = n * 10 + (s[i++] - '0');
    if (n <= 0) return 0;
    char u = i < s.size() ? (char)tolower((unsigned char)s[i]) : 'd';
    switch (u) {
    case 'w': return n * 7;
    case 'm': return n * 30;
    case 'y': return n * 365;
    default:  return n;
    }
}

// The walker clamps its worker pool to 1..64 (walk.cpp). Report the count
// actually used in the scan header instead of the requested value above the cap.
int effective_scan_threads(int requested) {
    const int t = requested > 0 ? requested : (int)std::thread::hardware_concurrency();
    return std::clamp(t, 1, 64);
}

// "--only-ext jpg, .png" -> one entry per extension. Dots and spaces are left
// to IncludeOnly's normaliser, so the scan filter and the duplicate search read
// the same list the same way.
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

std::string policy_list_text(const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o += ", ";
        o += "\"" + v[i] + "\"";
    }
    return o + "]";
}

bool policy_cli_conflict(const Args& a, const PolicySettings& pol, std::string& err) {
    auto fail = [&](const char* key, const std::string& pv, const std::string& uv) {
        err = "policy key '" + std::string(key) + "' is enforced by machine policy (" +
              pv + ") and cannot be overridden on the command line (" + uv + ")";
        return true;
    };
    if (pol.has_engine && a.has("engine") && a.get("engine") != pol.engine)
        return fail("engine", "\"" + pol.engine + "\"", "\"" + a.get("engine") + "\"");
    if (pol.has_threads && a.has("threads")) {
        const long long v = a.num("threads", 0);
        if (v != pol.threads) return fail("threads", std::to_string(pol.threads), std::to_string(v));
    }
    if (pol.has_priority && a.has("priority") && a.get("priority") != pol.priority)
        return fail("priority", "\"" + pol.priority + "\"", "\"" + a.get("priority") + "\"");
    if (pol.has_excludes && a.has("exclude") && a.all("exclude") != pol.excludes)
        return fail("exclude", policy_list_text(pol.excludes), policy_list_text(a.all("exclude")));
    if (pol.has_only_ext && a.has("only-ext") && a.get("only-ext") != pol.only_ext)
        return fail("only-ext", "\"" + pol.only_ext + "\"", "\"" + a.get("only-ext") + "\"");
    if (pol.has_only_newer && a.has("only-newer") && a.get("only-newer") != pol.only_newer)
        return fail("only-newer", "\"" + pol.only_newer + "\"", "\"" + a.get("only-newer") + "\"");
    if (pol.has_only_owner && a.has("only-owner") && a.get("only-owner") != pol.only_owner)
        return fail("only-owner", "\"" + pol.only_owner + "\"", "\"" + a.get("only-owner") + "\"");
    if (pol.has_only_archive_bit && a.has("only-archive-bit") && !pol.only_archive_bit)
        return fail("only-archive-bit", "false", "true");
    err.clear();
    return false;
}

void apply_policy_profile(const PolicySettings& pol, ScanProfile& p) {
    if (pol.has_engine) p.engine = pol.engine;
    if (pol.has_threads) p.threads = pol.threads;
    if (pol.has_priority) p.priority = pol.priority;
    if (pol.has_excludes) p.excludes = pol.excludes;
    if (pol.has_only_ext) p.only_ext = pol.only_ext;
    if (pol.has_only_newer) p.only_newer = pol.only_newer;
    if (pol.has_only_owner) p.only_owner = pol.only_owner;
    if (pol.has_only_archive_bit) p.only_archive_bit = pol.only_archive_bit;
}

// The settings parser allows targets to be left out (the command line then
// decides what is scanned); profile_check demands non-empty targets. This is
// the same stand-in rule runsettings_parse uses, for re-checks after merging.
bool profile_check_for_scan(const ScanProfile& p, std::string& err) {
    ScanProfile tmp = p;
    if (tmp.targets.empty()) tmp.targets.push_back("(command line decides)");
    return profile_check(tmp, err);
}

} // namespace volundex::cli

int main() {
    SetConsoleOutputCP(CP_UTF8);
    using namespace volundex;
    using namespace volundex::cli;
    auto raw = command_line_args();
    // Double-clicked in Explorer: no arguments, and a console window that was
    // made for this process alone. Help text in a window that closes at once
    // helps nobody, so open the app.
    if (raw.size() == 1) {
        DWORD pids[2] = {0, 0}, mode = 0;
        if (GetConsoleProcessList(pids, 2) == 1 && GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode)) {
            std::string message;
            DWORD code = 0;
            if (app_start_server(current_exe_path(), L"", message, code)) return 0;
            fprintf(stderr, "Volundex can't start.\n%s", message.c_str());
            if (message.empty()) fprintf(stderr, "Windows error %lu\n", (unsigned long)code);
            pause_before_exit();
            return 1;
        }
    }
    Args a;
    std::string err;
    parse_args(raw, a, err);

    // Reject an unknown option before any work happens. Silent acceptance is
    // the worst option for a tool driven by scheduled tasks: `--exlude` would
    // scan everything the admin meant to skip and still report success.
    for (const auto& kv : a.opt) {
        if (!kv.first.empty() && kv.first[0] == '_') continue;
        if (!option_known(kv.first)) {
            fprintf(stderr, "error: unknown option --%s (see `volundex help`)\n", kv.first.c_str());
            return 2;
        }
    }
    {
        const std::string lead = a.get("_flag");
        if (lead.rfind("--", 0) == 0 && !option_known(lead.substr(2))) {
            fprintf(stderr, "error: unknown option %s (see `volundex help`)\n", lead.c_str());
            return 2;
        }
    }

    // A negative value for a numeric option used to be swallowed by Args::num():
    // parse_size() fails on "-5", num() falls back to the default, and the run
    // proceeds as if the flag had never been given. `--threads 4294967296` was
    // refused with exit 2 while `--threads=-5` silently meant 32 threads,
    // so it is refused here, before any work starts.
    {
        static const char* const numeric[] = {
            "threads", "depth", "min-size", "min-delta", "limit", "count", "top",
            "day", "repeat", "interval", "schedule-minutes", "max-dirs",
            "max-hash-mb", "hash-budget-mb", "hash-cap", "points", "port", "every",
        };
        for (const char* n : numeric) {
            const std::string v = a.get(n);
            if (v.size() >= 2 && v[0] == '-' && v[1] >= '0' && v[1] <= '9') {
                fprintf(stderr, "error: --%s must not be negative (got \"%s\")\n",
                        n, v.c_str());
                return 2;
            }
        }
    }

    // Every numeric option is validated before dispatch, whatever the command:
    // Args::num() falls back to the default when parse_size() fails, so an
    // unparsable value used to disable a filter silently and report success.
    // Size flags use the parse_size grammar, integer flags digits
    // only, and the age flags keep the documented AGE grammar (30d, 6w, 3m, 1y).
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
        const std::string cmd_name = wide_to_utf8(a.command);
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
            // Overflowing values ("--threads 99999999999999999999") used to
            // wrap/default silently; refuse anything beyond 32-bit range.
            errno = 0;
            const long long val = strtoll(v.c_str(), nullptr, 10);
            if (errno == ERANGE || val > 2147483647LL) {
                fprintf(stderr, "error: --%s is out of range (got \"%s\")\n", n, v.c_str());
                return false;
            }
            return true;
        };
        for (const char* n : {"min-size", "min-delta", "fail-over"})
            if (!validate_size(n)) return 2;
        for (const char* n : {"threads", "depth", "older-than", "limit", "count", "newer-than", "repeat"})
            if (!validate_int(n)) return 2;
        // --size is a chart geometry (WIDTHxHEIGHT) there; elsewhere it is an
        // integer when present.
        if (cmd_name != "chart" && !validate_int("size")) return 2;
        for (const char* n : {"only-created", "only-newer"}) {
            if (!a.has(n)) continue;
            const std::string v = a.get(n);
            if (v.empty()) {
                fprintf(stderr, "error: --%s needs a value\n", n);
                return 2;
            }
            if (!age_ok(v)) {
                fprintf(stderr, "error: --%s must be an integer (got \"%s\")\n", n, v.c_str());
                return 2;
            }
        }
        if (cmd_name == "dupes" && a.has("keep")) {
            const std::string v = a.get("keep");
            if (v.empty()) {
                fprintf(stderr, "error: --keep needs a value (newest, oldest or none)\n");
                return 2;
            }
            if (v != "newest" && v != "oldest" && v != "none") {
                fprintf(stderr, "error: --keep must be one of: newest, oldest, none (got \"%s\")\n",
                        v.c_str());
                return 2;
            }
        }
    }

    // Silent scheduled run (--nogui): detach from the console
    // so no window or taskbar entry remains. File outputs keep working.
    if (a.has("nogui")) silence_console_for_silent_run();

    // Shell integration is a flag, not a command: `volundex --register-context-menu`
    // carries no positional command, so it has to be answered before the usage
    // branch below turns it into help.
    if (flag_given(a, "register-context-menu") || flag_given(a, "unregister-context-menu"))
        return cmd_context_menu(a);

    // Creating an event-log source needs Administrator once per machine; doing
    // it here keeps the installer simple and gives the admin a command they can
    // put in a deployment script.
    if (flag_given(a, "register-source")) {
        if (read_only_mode(a)) return readonly_refuse("registering the event-log source");
        if (restricted_mode(a)) return restricted_refuse("registering the event-log source");
        std::string rerr;
        if (!eventlog_register_source("Volundex", rerr)) {
            fprintf(stderr, "error: %s\n", rerr.c_str());
            return 1;
        }
        printf("registered the \"Volundex\" event-log source\n");
        return 0;
    }

    if (a.command == L"delete" || (a.command == L"help" && a.path == L"delete")) {
        if (a.command == L"help") a.opt["help"];
        return cmd_delete(a);
    }
    if (a.command.empty() || a.command == L"help" || a.command == L"-h" ||
        a.command == L"--help" || a.has("help") || a.has("h")) {
        std::string f = a.get("_flag");
        if (f == "--version" || a.command == L"--version") { printf("Volundex %s\n", VOLUNDEX_VERSION); return 0; }
        usage();
        return 0;
    }
    if (a.command == L"--version" || a.command == L"version") { printf("Volundex %s\n", VOLUNDEX_VERSION); return 0; }
    std::string cmd = wide_to_utf8(a.command);
    {
        std::string why;
        if (vss_options_refused(a, cmd, why) || stray_argument(a, cmd, why)) {
            fprintf(stderr, "error: %s\n", why.c_str());
            return 2;
        }
    }
    const VssScanGuard vss_guard;   // the commands below end the snapshot themselves

    if (cmd == "serve") return cmd_serve(a);
    if (cmd == "profile") return cmd_profile(a);
    if (cmd == "settings") return cmd_settings(a);
    if (cmd == "schedule") return cmd_schedule(a);
    if (cmd == "run") return cmd_run(a);
    if (cmd == "excludes") return cmd_excludes(a);
    if (cmd == "open") return cmd_open(a);
    if (cmd == "history") return cmd_history(a);
    if (cmd == "selftest") return cmd_selftest(a);
    if (cmd == "doctor") return cmd_doctor(a);
    if (cmd == "diff") return cmd_diff(a);
    if (cmd == "compare") return cmd_compare(a);
    if (cmd == "refresh") return cmd_refresh(a);
    if (cmd == "zip") return cmd_zip(a);
    if (cmd == "chart") return cmd_chart(a);
    if (cmd == "print") return cmd_print(a);
    if (cmd == "export") return cmd_export(a);
    if (cmd == "drives") return cmd_drives(a);
    if (cmd == "shares") return cmd_shares(a);
    if (cmd == "service") return cmd_service(a);
    if (cmd == "watch") return cmd_watch(a);
    // find answers its template administration commands without a path, so it
    // is dispatched before the generic path-required check.
    if (cmd == "find") return finish_vss_scan(cmd_find(a));

    const bool path_command = cmd == "scan" || cmd == "du" || cmd == "top" ||
                              cmd == "dupes" || cmd == "unique" || cmd == "snapshot" ||
                              cmd == "bench";
    if (!path_command) {
        fprintf(stderr, "error: unknown command '%s'. Try `volundex help`.\n", cmd.c_str());
        return 1;
    }
    if (a.path.empty() && !a.has("targets") && !a.has("targets-file") &&
        !a.has("paths-file") && !a.has("profile") && !a.has("settings")) {
        fprintf(stderr, "error: a path is required. Try `volundex help`.\n");
        return 1;
    }
    if (cmd == "scan") {
        g_scan_then_exit = true;
        timing_mark("process: arguments read");
        return finish_vss_scan(cmd_scan(a));
    }
    if (cmd == "du") return finish_vss_scan(cmd_du(a));
    if (cmd == "top") return finish_vss_scan(cmd_top(a));
    if (cmd == "dupes") return finish_vss_scan(cmd_dupes(a));
    if (cmd == "unique") return finish_vss_scan(cmd_unique(a));
    if (cmd == "snapshot") return finish_vss_scan(cmd_snapshot(a));
    if (cmd == "bench") return cmd_bench(a);

    fprintf(stderr, "error: unknown command '%s'. Try `volundex help`.\n", cmd.c_str());
    return 1;
}
