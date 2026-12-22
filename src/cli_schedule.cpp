// Volundex - `schedule` and `run`: scheduled tasks
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

void silence_console_for_silent_run() {
    // TreeSize /NOGUI: no window and no taskbar entry. A console process owns
    // its console window; FreeConsole detaches it (the window disappears when
    // this is the only attached process and the parent console is unaffected).
    // File outputs keep working because their handles are not console handles.
    if (GetConsoleWindow() != nullptr) FreeConsole();
}

bool ensure_directory_w(const std::wstring& dir, std::string& err) {
    if (dir.empty()) return true;
    const DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) return true;
        err = "not a directory: " + wide_to_utf8(dir);
        return false;
    }
    const size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        if (!ensure_directory_w(dir.substr(0, pos), err)) return false;
    }
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        err = "cannot create directory " + wide_to_utf8(dir);
        return false;
    }
    return true;
}

bool ensure_directory(const std::string& dir, std::string& err) {
    return ensure_directory_w(utf8_to_wide(dir), err);
}

// Runs a command and captures stdout+stderr. Returns the exit code, or -1 when
// the process could not start (err then carries the Win32 error). Used for the
// schtasks queries whose output is parsed (task list / XML export) instead of
// letting schtasks print straight to our stdout.
int run_capture(const std::wstring& cmdline, std::string& out, std::string& err) {
    out.clear();
    err.clear();
    std::wstring app, mutable_cmd;
    if (!system_tool_cmdline(cmdline, app, mutable_cmd)) {
        err = "refusing to start a helper without an absolute image path";
        return -1;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof sa;
    sa.bInheritHandle = TRUE;
    HANDLE r = nullptr, w = nullptr;
    if (!CreatePipe(&r, &w, &sa, 0)) {
        err = "cannot create a pipe for schtasks (Win32 " + std::to_string(GetLastError()) + ")";
        return -1;
    }
    SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = w;
    si.hStdError = w;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(app.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        const DWORD e = GetLastError();
        CloseHandle(r);
        CloseHandle(w);
        err = "could not run schtasks (Win32 " + std::to_string(e) + ")";
        return -1;
    }
    CloseHandle(w);
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(r, buf, sizeof buf, &got, nullptr) && got > 0) out.append(buf, got);
    WaitForSingleObject(pi.hProcess, 60000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(r);
    return (int)code;
}

std::wstring strip_task_slash(std::wstring s) {
    while (!s.empty() && (s[0] == L'\\' || s[0] == L'/')) s.erase(s.begin());
    return s;
}

std::vector<std::vector<std::string>> parse_csv_rows(const std::string& text) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string field;
    bool inq = false;
    bool any_field = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (inq) {
            if (c == '"') {
                if (i + 1 < text.size() && text[i + 1] == '"') { field.push_back('"'); ++i; }
                else inq = false;
            } else {
                field.push_back(c);
            }
            continue;
        }
        if (c == '"') { inq = true; any_field = true; continue; }
        if (c == ',') { row.push_back(field); field.clear(); any_field = true; continue; }
        if (c == '\r') continue;
        if (c == '\n') {
            if (any_field || !field.empty() || !row.empty()) {
                row.push_back(field);
                rows.push_back(row);
            }
            row.clear();
            field.clear();
            any_field = false;
            continue;
        }
        field.push_back(c);
        any_field = true;
    }
    if (any_field || !field.empty() || !row.empty()) {
        row.push_back(field);
        rows.push_back(row);
    }
    return rows;
}

struct SchedTask {
    std::string host, name, next_run, status, logon, last_run, last_result;
    std::string author, action, start_in, comment, state, run_as, schedule;
};

// Parses `schtasks /query /fo CSV /v /nh`. The field order is schtasks' fixed
// column order (localised headers do not matter because /nh omits them):
// HostName, TaskName, Next Run Time, Status, Logon Mode, Last Run Time, Last
// Result, Author, Task To Run, Start In, Comment, Scheduled Task State, ...,
// Run As User, Schedule Type, ...
bool parse_schtasks_csv(const std::string& text, std::vector<SchedTask>& out) {
    out.clear();
    for (const auto& r : parse_csv_rows(text)) {
        if (r.size() < 12) continue;
        if (r.size() >= 2 && (r[1] == "TaskName" || r[0] == "HostName")) continue;   // header
        SchedTask t;
        t.host = r[0];
        t.name = r[1];
        t.next_run = r[2];
        t.status = r[3];
        t.logon = r[4];
        t.last_run = r[5];
        t.last_result = r[6];
        t.author = r[7];
        t.action = r[8];
        t.start_in = r[9];
        t.comment = r[10];
        t.state = r[11];
        if (r.size() > 14) t.run_as = r[14];
        if (r.size() > 15) t.schedule = r[15];
        out.push_back(std::move(t));
    }
    return !out.empty();
}

bool schedule_is_volundex_task(const SchedTask& t) {
    auto has = [](const std::string& s) {
        std::string lo;
        for (char c : s) lo.push_back((char)tolower((unsigned char)c));
        return lo.find("volundex") != std::string::npos;
    };
    return has(t.action) || has(t.name);
}

bool schedule_name_matches(const std::string& a, const std::string& b) {
    const std::string x = wide_to_utf8(strip_task_slash(utf8_to_wide(a)));
    const std::string y = wide_to_utf8(strip_task_slash(utf8_to_wide(b)));
    return _stricmp(x.c_str(), y.c_str()) == 0;
}

std::string schedule_xml_uri_name(const std::string& xml) {
    const size_t p = xml.find("<URI>");
    if (p == std::string::npos) return {};
    const size_t q = xml.find("</URI>", p + 5);
    if (q == std::string::npos) return {};
    std::string s = xml.substr(p + 5, q - (p + 5));
    // Minimal XML entity decode for task names that carry & etc.
    struct Ent { const char* from; const char* to; };
    static const Ent ents[] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"},
                               {"&quot;", "\""}, {"&apos;", "'"}};
    for (const Ent& e : ents) {
        size_t at = 0;
        while ((at = s.find(e.from, at)) != std::string::npos) {
            s.replace(at, strlen(e.from), e.to);
            at += strlen(e.to);
        }
    }
    while (!s.empty() && (s[0] == '\\' || s[0] == '/')) s.erase(s.begin());
    return s;
}

std::string schedule_slug(const std::string& name) {
    std::string o;
    for (char c : name) {
        const unsigned char u = (unsigned char)c;
        if (isalnum(u) || c == '-' || c == '_') o.push_back(c);
        else if (c == ' ' || c == '.' || c == '\\' || c == '/') o.push_back('_');
        else o.push_back('_');
    }
    while (!o.empty() && o.front() == '_') o.erase(o.begin());
    while (!o.empty() && o.back() == '_') o.pop_back();
    if (o.empty()) o = "task";
    if (o.size() > 80) o.resize(80);
    return o;
}

std::string schedule_stamp_now() {
    char b[32] = {0};
    const time_t t = time(nullptr);
    struct tm tmv {};
    if (localtime_s(&tmv, &t) == 0) strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tmv);
    return b;
}

// Retention: keep the newest `keep` files in `dir` matching
// `<slug>*.<ext>`, delete the rest. Returns false with err when the directory
// cannot be listed or a delete fails; removing nothing when keep <= 0.
bool schedule_prune_exports(const std::string& dir, const std::string& slug,
                            const std::string& ext, long long keep, std::string& err) {
    if (keep <= 0) return true;
    const std::wstring wdir = utf8_to_wide(dir);
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((wdir + L"\\" + utf8_to_wide(slug) + L"*." + utf8_to_wide(ext)).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        err = "cannot list exports in " + dir;
        return false;
    }
    struct Hit { std::wstring name; ULARGE_INTEGER when; };
    std::vector<Hit> hits;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring n = fd.cFileName;
        if (n.size() < slug.size() || _wcsnicmp(n.c_str(), utf8_to_wide(slug).c_str(), slug.size()) != 0) continue;
        Hit hit;
        hit.name = n;
        hit.when.LowPart = fd.ftLastWriteTime.dwLowDateTime;
        hit.when.HighPart = fd.ftLastWriteTime.dwHighDateTime;
        hits.push_back(hit);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        if (a.when.QuadPart != b.when.QuadPart) return a.when.QuadPart > b.when.QuadPart;
        return a.name > b.name;
    });
    for (size_t i = (size_t)keep; i < hits.size(); ++i) {
        if (!DeleteFileW((wdir + L"\\" + hits[i].name).c_str())) {
            err = "cannot prune old export " + wide_to_utf8(hits[i].name) + " (Win32 " +
                  std::to_string(GetLastError()) + ")";
            return false;
        }
    }
    return true;
}

std::string schedule_task_table(const std::vector<SchedTask>& rows) {
    if (rows.empty()) return "  no Volundex scheduled tasks\n";
    std::string o = "  Name\tStatus\tLast result\tNext run\tLast run\tRun as\tCommand\n";
    for (const SchedTask& t : rows) {
        o += "  " + wide_to_utf8(strip_task_slash(utf8_to_wide(t.name))) + "\t" + t.status + "\t" +
             t.last_result + "\t" + t.next_run + "\t" + t.last_run + "\t" + t.run_as + "\t" +
             t.action + "\n";
    }
    return o;
}

std::string schedule_tasks_json(const std::vector<SchedTask>& rows) {
    Json j;
    j.obj();
    j.key("tasks").arr();
    for (const SchedTask& t : rows) {
        j.obj();
        j.key("name").v(wide_to_utf8(strip_task_slash(utf8_to_wide(t.name))));
        j.key("status").v(t.status);
        j.key("last_result").v(t.last_result);
        j.key("last_run").v(t.last_run);
        j.key("next_run").v(t.next_run);
        j.key("run_as").v(t.run_as);
        j.key("command").v(t.action);
        j.key("schedule").v(t.schedule);
        j.key("state").v(t.state);
        j.key("author").v(t.author);
        j.end_obj();
    }
    j.end_arr();
    j.end_obj();
    j.out.push_back('\n');
    return j.out;
}

int cmd_schedule(const Args& a) {
    banner();
    const bool modifying = !a.has("list") && !a.has("export-task") && !a.has("run-now");
    if (read_only_mode(a) && modifying)
        return readonly_refuse("modifying scheduled tasks");
    if (restricted_mode(a) && modifying)
        return restricted_refuse("modifying scheduled tasks");
    const std::string name_arg = a.get("name");
    const std::string name = name_arg.empty() ? std::string("Volundex nightly scan") : name_arg;
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);

    wchar_t local[MAX_PATH] = {0};
    GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    const std::wstring root = std::wstring(local) + L"\\Volundex";
    const std::wstring snapdir = root + L"\\snapshots";
    const std::wstring taskdir = root + L"\\tasks";

    // ---- run the task's plan immediately, in-process (TreeSize's "Run now")
    // The saved task stays registered; this only executes its plan file with
    // the same code path `volundex run --plan` uses (scan + snapshot + exports).
    if (a.has("run-now")) {
        std::string plan_file = a.get("plan");
        if (plan_file.empty()) {
            plan_file = wide_to_utf8(taskdir + L"\\" + utf8_to_wide(schedule_slug(name)) + L".json");
        }
        FILE* pf = fopen(plan_file.c_str(), "rb");
        if (!pf) {
            fprintf(stderr, "error: --run-now: no task plan at %s - create one with "
                            "`volundex schedule --path DIR --export csv --out FILE`\n", plan_file.c_str());
            return 2;
        }
        fclose(pf);
        Args ra;
        ra.command = L"run";
        ra.opt["plan"].push_back(plan_file);
        if (a.has("quiet")) ra.opt["quiet"].push_back("");
        return cmd_run(ra);
    }

    // ---- aggregate task list (row 211)
    if (a.has("list")) {
        std::string out, err;
        const int rc = run_capture(L"schtasks /query /fo CSV /v /nh", out, err);
        if (rc != 0 && out.empty()) {
            fprintf(stderr, "error: %s\n", err.empty() ? "schtasks query failed" : err.c_str());
            return 1;
        }
        std::vector<SchedTask> all, rows;
        parse_schtasks_csv(out, all);
        for (const SchedTask& t : all) {
            if (!name_arg.empty()) {
                if (schedule_name_matches(t.name, name_arg)) rows.push_back(t);
            } else if (schedule_is_volundex_task(t)) {
                rows.push_back(t);
            }
        }
        if (a.has("json")) {
            const std::string doc = schedule_tasks_json(rows);
            const std::string file = a.get("json");
            if (file.empty()) {
                fputs(doc.c_str(), stdout);
            } else {
                FILE* f = fopen(file.c_str(), "wb");
                if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
                fwrite(doc.data(), 1, doc.size(), f);
                fclose(f);
                printf("Wrote %s (%zu bytes, %zu task(s))\n", file.c_str(), doc.size(), rows.size());
            }
        } else {
            fputs(schedule_task_table(rows).c_str(), stdout);
        }
        return 0;
    }

    // ---- per-task management (enable / disable / execute / XML export/import)
    auto need_name = [&](const char* what) {
        if (!name_arg.empty()) return true;
        fprintf(stderr, "error: --name is required for --%s\n", what);
        return false;
    };
    if (a.has("enable") || a.has("disable") || a.has("run")) {
        const char* verb = a.has("enable") ? "enable" : (a.has("disable") ? "disable" : "run");
        if (!need_name(verb)) return 2;
        std::wstring cmd;
        if (a.has("run"))
            cmd = L"schtasks /run /tn " + quote_w(utf8_to_wide(name));
        else
            cmd = L"schtasks /change /tn " + quote_w(utf8_to_wide(name)) +
                  (a.has("enable") ? L" /enable" : L" /disable");
        printf("  %s\n", wide_to_utf8(cmd).c_str());
        const int rc = run_and_wait(cmd);
        if (rc != 0) {
            fprintf(stderr, "error: schtasks failed (%d)\n", rc);
            return 1;
        }
        printf("  task %s %s\n", name.c_str(),
               a.has("run") ? "started" : (a.has("enable") ? "enabled" : "disabled"));
        return 0;
    }
    if (a.has("export-task")) {
        if (!need_name("export-task")) return 2;
        const std::string outfile = a.get("export-task");
        if (outfile.empty()) {
            fprintf(stderr, "error: --export-task needs an output file\n");
            return 2;
        }
        std::string xml, err;
        const std::wstring q = L"schtasks /query /xml /tn " + quote_w(utf8_to_wide(name));
        const int rc = run_capture(q, xml, err);
        if (rc != 0 || xml.empty()) {
            fprintf(stderr, "error: could not export task '%s'%s%s\n", name.c_str(),
                    err.empty() ? "" : ": ", err.c_str());
            return 1;
        }
        FILE* f = fopen(outfile.c_str(), "wb");
        if (!f) { fprintf(stderr, "error: cannot write %s\n", outfile.c_str()); return 1; }
        fwrite(xml.data(), 1, xml.size(), f);
        fclose(f);
        printf("Wrote %s (%zu bytes, task %s)\n", outfile.c_str(), xml.size(), name.c_str());
        return 0;
    }
    if (a.has("import-task")) {
        const std::string infile = a.get("import-task");
        if (infile.empty()) {
            fprintf(stderr, "error: --import-task needs an XML file\n");
            return 2;
        }
        FILE* f = fopen(infile.c_str(), "rb");
        if (!f) { fprintf(stderr, "error: cannot read %s\n", infile.c_str()); return 1; }
        std::string xml;
        char buf[8192];
        size_t got = 0;
        while ((got = fread(buf, 1, sizeof buf, f)) > 0) xml.append(buf, got);
        fclose(f);
        std::string task_name = name_arg;
        if (task_name.empty()) task_name = schedule_xml_uri_name(xml);
        if (task_name.empty()) {
            fprintf(stderr, "error: the XML has no <URI> task name; pass --name NAME\n");
            return 2;
        }
        const std::wstring cmd = L"schtasks /create /tn " + quote_w(utf8_to_wide(task_name)) +
                                 L" /xml " + quote_w(utf8_to_wide(infile));
        printf("  task %s\n  %s\n", task_name.c_str(), wide_to_utf8(cmd).c_str());
        if (!a.has("apply")) {
            printf("  dry run - add --apply to register the imported task\n");
            return 0;
        }
        const int rc = run_and_wait(cmd);
        if (rc != 0) { fprintf(stderr, "error: schtasks failed (%d)\n", rc); return 1; }
        printf("  imported task registered: %s\n", task_name.c_str());
        return 0;
    }
    if (a.has("remove")) {
        const std::wstring pf = taskdir + L"\\" + utf8_to_wide(schedule_slug(name)) + L".json";
        const bool had_plan = GetFileAttributesW(pf.c_str()) != INVALID_FILE_ATTRIBUTES;
        std::wstring cmd = L"schtasks /delete /f /tn " + quote_w(utf8_to_wide(name));
        printf("  %s\n", wide_to_utf8(cmd).c_str());
        int rc = run_and_wait(cmd);
        if (rc == 0) {
            printf("  task removed\n");
        } else if (had_plan) {
            // A dry-run plan was never registered with the Task Scheduler:
            // there is nothing for schtasks to delete, but the plan file is
            // still ours to remove. Saying "failed" and keeping the plan
            // stranded it (review pass 4).
            printf("  task not registered (schtasks %d) - removing the plan only\n", rc);
            rc = 0;
        } else {
            printf("  schtasks failed (%d)\n", rc);
            return 1;
        }
        DeleteFileW(pf.c_str());
        return 0;
    }

    // ---- create: build the task plan (row 203)
    SchedulePlan plan;
    if (a.has("plan")) {
        const std::string pf = a.get("plan");
        if (pf.empty()) { fprintf(stderr, "error: --plan needs a JSON file\n"); return 2; }
        FILE* f = fopen(pf.c_str(), "rb");
        if (!f) { fprintf(stderr, "error: cannot read %s\n", pf.c_str()); return 1; }
        std::string text;
        char buf[8192];
        size_t got = 0;
        while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
        fclose(f);
        std::string perr;
        if (!schedule_plan_parse(text, plan, perr)) {
            fprintf(stderr, "error: %s: %s\n", pf.c_str(), perr.c_str());
            return 2;
        }
    }
    if (a.has("name") && !name_arg.empty()) plan.name = name_arg;
    std::string target = a.get("path");
    if (target.empty() && !a.path.empty()) target = wide_to_utf8(a.path);
    if (!target.empty()) plan.path = target;
    if (plan.path.empty()) {
        fprintf(stderr, "error: --path is required (e.g. --path C:\\) or --plan FILE\n");
        return 1;
    }
    ScanOptions probe;
    std::string err;
    if (!normalise_cli_target(plan.path, probe.path, err)) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    plan.path = wide_to_utf8(probe.path);
    if (a.has("time")) plan.time = a.get("time", "02:00");
    if (a.has("weekly")) plan.weekly = true;
    if (a.has("day")) {
        plan.day = a.get("day", "SUN");
        for (char& c : plan.day) c = (char)toupper((unsigned char)c);
    }
    if (a.has("every")) {
        const long long ev = a.num("every", 0);
        if (ev <= 0) {
            fprintf(stderr, "error: --every needs a positive number of minutes (e.g. --every 15)\n");
            return 2;
        }
        plan.every_minutes = ev;
    }
    if (a.has("export") || a.has("exports")) {
        const std::string list = a.has("exports") ? a.get("exports") : a.get("export");
        if (list.empty()) {
            fprintf(stderr, "error: --export needs a comma-separated format list (csv,html,...)\n");
            return 2;
        }
        plan.exports.clear();
        size_t i = 0;
        while (i <= list.size()) {
            size_t c = list.find(',', i);
            std::string tok = list.substr(i, c == std::string::npos ? std::string::npos : c - i);
            const size_t b = tok.find_first_not_of(" \t");
            const size_t e = tok.find_last_not_of(" \t");
            if (b != std::string::npos) {
                tok = tok.substr(b, e - b + 1);
                for (char& ch : tok) ch = (char)tolower((unsigned char)ch);
                if (!tok.empty()) plan.exports.push_back(tok);
            }
            if (c == std::string::npos) break;
            i = c + 1;
        }
    }
    if (a.has("export-dir")) plan.export_dir = a.get("export-dir");
    if (a.has("out")) {
        const std::string of = a.get("out");
        if (of.empty()) {
            fprintf(stderr, "error: --out needs an output file (e.g. --out C:\\Reports\\daily.csv)\n");
            return 2;
        }
        wchar_t full[32768] = {0};
        const std::wstring w = utf8_to_wide(of);
        const DWORD n = GetFullPathNameW(w.c_str(), 32768, full, nullptr);
        if (n == 0 || n >= 32768) {
            fprintf(stderr, "error: cannot resolve --out %s\n", of.c_str());
            return 2;
        }
        plan.export_out = wide_to_utf8(std::wstring(full, n));
        const size_t sep = plan.export_out.find_last_of("\\/");
        if (sep != std::string::npos && sep > 0) {
            std::string oerr;
            if (!ensure_directory(plan.export_out.substr(0, sep), oerr)) {
                fprintf(stderr, "error: %s\n", oerr.c_str());
                return 1;
            }
        }
    }
    if (!plan.exports.empty() && plan.export_dir.empty() && plan.export_out.empty())
        plan.export_dir = wide_to_utf8(root + L"\\reports");
    if (!plan.export_out.empty() && !plan.export_dir.empty()) {
        fprintf(stderr, "error: --out FILE cannot be combined with --export-dir (one destination or a directory)\n");
        return 2;
    }
    if (!plan.export_dir.empty()) {
        wchar_t full[32768] = {0};
        const std::wstring w = utf8_to_wide(plan.export_dir);
        const DWORD n = GetFullPathNameW(w.c_str(), 32768, full, nullptr);
        if (n > 0 && n < 32768) plan.export_dir = wide_to_utf8(std::wstring(full, n));
        std::string derr;
        if (!ensure_directory(plan.export_dir, derr)) {
            fprintf(stderr, "error: %s\n", derr.c_str());
            return 1;
        }
    }
    if (a.has("keep")) plan.keep = a.num("keep", 0);
    if (a.has("compare")) plan.compare = a.get("compare");
    if (a.has("title")) plan.title = a.get("title");
    if (a.has("separator")) plan.separator = a.get("separator");
    if (a.has("columns")) plan.columns = a.get("columns");
    if (a.has("depth")) plan.depth = a.num("depth", 0);
    if (a.has("min-size")) plan.min_size = a.get("min-size");
    if (a.has("elements")) plan.elements = a.get("elements");
    if (a.has("nogui")) plan.nogui = true;
    if (a.has("date-names")) plan.date_names = true;

    // Snapshot destination: relative names live under %LOCALAPPDATA%\Volundex\
    // snapshots; an explicit absolute path is honoured as given.
    std::wstring snap;
    if (plan.snapshot.empty()) {
        snap = snapdir + L"\\scheduled.volundex";
    } else {
        const std::wstring s = utf8_to_wide(plan.snapshot);
        const bool absolute = s.find(L':') != std::wstring::npos ||
                              (!s.empty() && (s[0] == L'\\' || s[0] == L'/'));
        snap = absolute ? s : snapdir + L"\\" + s;
    }
    plan.snapshot = wide_to_utf8(snap);

    std::string perr;
    if (!schedule_plan_check(plan, perr)) {
        fprintf(stderr, "error: %s\n", perr.c_str());
        return 2;
    }
    CreateDirectoryW(root.c_str(), nullptr);
    CreateDirectoryW(snapdir.c_str(), nullptr);
    CreateDirectoryW(taskdir.c_str(), nullptr);
    const std::string slug = schedule_slug(plan.name);
    const std::wstring planpath = taskdir + L"\\" + utf8_to_wide(slug) + L".json";
    {
        FILE* f = nullptr;
        _wfopen_s(&f, planpath.c_str(), L"wb");
        if (!f) {
            fprintf(stderr, "error: cannot write %s\n", wide_to_utf8(planpath).c_str());
            return 1;
        }
        const std::string js = schedule_plan_json(plan);
        fwrite(js.data(), 1, js.size(), f);
        fclose(f);
    }

    const std::wstring action = L"run --plan " + quote_w(planpath);
    const std::wstring xml = task_xml(L"Volundex scheduled scan of " + utf8_to_wide(plan.path),
                                      std::wstring(exe), action, plan.time, plan.weekly, plan.day,
                                      plan.every_minutes);
    const std::wstring xmlpath = root + L"\\scheduled-task.xml";
    FILE* f = nullptr;
    _wfopen_s(&f, xmlpath.c_str(), L"wb");
    if (!f) {
        fprintf(stderr, "error: cannot write %s\n", wide_to_utf8(xmlpath).c_str());
        return 1;
    }
    const unsigned char bom[2] = {0xFF, 0xFE};   // UTF-16LE, as the XML declares
    fwrite(bom, 1, 2, f);
    fwrite(xml.c_str(), sizeof(wchar_t), xml.size(), f);
    fclose(f);

    const std::wstring cmd = L"schtasks /create /f /tn " + quote_w(utf8_to_wide(plan.name)) +
                             L" /xml " + quote_w(xmlpath);

    printf("\n  task    %s\n  scans   %s\n  at      %s %s\n  snapshot %s\n",
           plan.name.c_str(), plan.path.c_str(), plan.weekly ? "weekly on" : "daily",
           plan.time.c_str(), plan.snapshot.c_str());
    if (plan.every_minutes > 0)
        printf("  every   %lld minute(s) (TimeTrigger repetition)\n", plan.every_minutes);
    printf("  plan    %s\n", wide_to_utf8(planpath).c_str());
    if (!plan.exports.empty() && !plan.export_out.empty()) {
        printf("  export  %s -> %s\n", plan.exports[0].c_str(), plan.export_out.c_str());
    } else if (!plan.exports.empty()) {
        printf("  exports %s -> %s%s%s\n", [&] {
            std::string s;
            for (size_t i = 0; i < plan.exports.size(); ++i) {
                if (i) s += ",";
                s += plan.exports[i];
            }
            return s;
        }().c_str(), plan.export_dir.c_str(), plan.keep > 0 ? " (keep " : "",
               plan.keep > 0 ? (std::to_string(plan.keep) + ")").c_str() : "");
    }
    if (!plan.compare.empty()) printf("  compare %s\n", plan.compare.c_str());
    if (plan.nogui) printf("  silent  no window / taskbar entry (--nogui)\n");
    printf("  action  %s\n", wide_to_utf8(action).c_str());
    printf("  runs as you, least privilege, started when the machine wakes\n\n");
    printf("  %s\n\n", wide_to_utf8(cmd).c_str());

    if (!a.has("apply")) {
        printf("  dry run - task definition written to\n    %s\n", wide_to_utf8(xmlpath).c_str());
        printf("  add --apply to register it (no admin needed for a user task)\n");
        return 0;
    }
    const int rc = run_and_wait(cmd);
    if (rc == 0) {
        printf("  registered. Test it now with: schtasks /run /tn \"%s\"\n", plan.name.c_str());
        return 0;
    }
    fprintf(stderr, "  schtasks failed (%d) - the definition is at %s\n", rc,
            wide_to_utf8(xmlpath).c_str());
    return 1;
}

// `volundex run --plan FILE`: executes one scheduler plan in-process: the scan,
// the snapshot, every configured export, optional comparison baseline, then
// export retention. This is what the scheduled task action invokes.
int cmd_run(const Args& a) {
    const std::string pf = a.get("plan");
    if (pf.empty()) {
        fprintf(stderr, "error: run needs --plan FILE (written by `volundex schedule`)\n");
        return 2;
    }
    FILE* f = fopen(pf.c_str(), "rb");
    if (!f) { fprintf(stderr, "error: cannot read %s\n", pf.c_str()); return 1; }
    std::string text;
    char buf[8192];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    SchedulePlan plan;
    std::string perr;
    if (!schedule_plan_parse(text, plan, perr)) {
        fprintf(stderr, "error: %s: %s\n", pf.c_str(), perr.c_str());
        return 2;
    }
    if (plan.nogui || a.has("nogui")) silence_console_for_silent_run();

    Args sa;
    sa.command = L"scan";
    sa.path = utf8_to_wide(plan.path);
    sa.opt["quiet"].push_back("");
    if (!plan.snapshot.empty()) sa.opt["snapshot"].push_back(plan.snapshot);
    if (!plan.columns.empty()) sa.opt["columns"].push_back(plan.columns);
    if (plan.depth > 0) sa.opt["depth"].push_back(std::to_string(plan.depth));
    if (!plan.min_size.empty()) sa.opt["min-size"].push_back(plan.min_size);
    if (!plan.elements.empty()) sa.opt["elements"].push_back(plan.elements);
    if (!plan.title.empty()) sa.opt["title"].push_back(plan.title);
    if (!plan.separator.empty()) sa.opt["separator"].push_back(plan.separator);
    if (!plan.compare.empty()) sa.opt["compare"].push_back(plan.compare);

    const std::string slug = schedule_slug(plan.name);
    const std::string stamp = plan.date_names ? schedule_stamp_now() : std::string();
    if (!plan.exports.empty()) {
        std::string derr;
        if (!plan.export_out.empty()) {
            // Single named destination (--out FILE): the format flag gets the
            // exact path. Create the parent directory if it vanished.
            const size_t sep = plan.export_out.find_last_of("\\/");
            if (sep != std::string::npos && sep > 0 &&
                !ensure_directory(plan.export_out.substr(0, sep), derr)) {
                fprintf(stderr, "error: %s\n", derr.c_str());
                return 1;
            }
            sa.opt[plan.exports.front()].push_back(plan.export_out);
        } else {
            if (!ensure_directory(plan.export_dir, derr)) {
                fprintf(stderr, "error: %s\n", derr.c_str());
                return 1;
            }
            for (const std::string& fmt : plan.exports) {
                const std::string ext = fmt == "text" ? "txt" : fmt;
                const std::string fname = slug + (plan.date_names ? "-" + stamp : "") + "." + ext;
                const std::string full = plan.export_dir + (plan.export_dir.back() == '\\' ||
                                                            plan.export_dir.back() == '/' ? "" : "\\") + fname;
                sa.opt[fmt].push_back(full);
            }
        }
    }
    const int rc = cmd_scan(sa);
    if (rc != 0) return rc;
    if (plan.keep > 0 && !plan.exports.empty() && plan.export_out.empty()) {
        for (const std::string& fmt : plan.exports) {
            const std::string ext = fmt == "text" ? "txt" : fmt;
            std::string rerr;
            if (!schedule_prune_exports(plan.export_dir, slug, ext, plan.keep, rerr)) {
                fprintf(stderr, "error: retention: %s\n", rerr.c_str());
                return 1;
            }
        }
    }
    if (!a.has("quiet"))
        printf("Plan %s: scan %s, %zu export(s)%s%s\n", plan.name.c_str(), plan.path.c_str(),
               plan.exports.size(), plan.export_dir.empty() ? "" : " -> ",
               plan.export_dir.c_str());
    return 0;
}

bool schedule_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    const std::string csv =
        "\"HOST\",\"\\Volundex nightly\",\"12/15/2026 2:00:00 AM\",\"Ready\",\"Interactive only\","
        "\"12/14/2026 2:00:01 AM\",\"0\",\"Anna\",\"C:\\app\\volundex.exe run --plan x.json\","
        "\"C:\\app\",\"\",\"Enabled\",\"Disabled\",\"\",\"Anna\",\"Daily\"\r\n"
        "\"HOST\",\"\\Other\",\"N/A\",\"Disabled\",\"Interactive only\",\"N/A\",\"1\",\"N/A\","
        "\"C:\\Windows\\notepad.exe\",\"\",\"\",\"Disabled\",\"\",\"\",\"SYSTEM\",\"At logon\"\r\n";
    std::vector<SchedTask> tasks;
    const bool parsed = parse_schtasks_csv(csv, tasks) && tasks.size() == 2;
    check("schedule/csv-parse",
          parsed && tasks[0].status == "Ready" && tasks[0].last_result == "0" &&
              tasks[0].action.find("volundex.exe") != std::string::npos &&
              tasks[0].run_as == "Anna" && tasks[1].name == "\\Other",
          parsed ? "2 rows" : "parse failed");
    const bool filtered = parsed && schedule_is_volundex_task(tasks[0]) &&
                          !schedule_is_volundex_task(tasks[1]) &&
                          schedule_name_matches("\\Volundex nightly", "Volundex nightly");
    check("schedule/task-filter", filtered);
    check("schedule/xml-uri-name",
          schedule_xml_uri_name("<Task><URI>\\Volundex nightly</URI></Task>") == "Volundex nightly" &&
              schedule_xml_uri_name("<URI>\\Folder\\A &amp; B</URI>") == "Folder\\A & B" &&
              schedule_xml_uri_name("<Task/>").empty());
    check("schedule/slug",
          schedule_slug("Volundex nightly scan") == "Volundex_nightly_scan" &&
              schedule_slug("  ") == "task" &&
              schedule_slug("a/b:c") == "a_b_c");
    {
        const std::string j = schedule_tasks_json(tasks);
        check("schedule/json",
              j.find("\"tasks\":[") != std::string::npos &&
                  j.find("\"last_result\":\"0\"") != std::string::npos &&
                  j.find("volundex.exe") != std::string::npos);
    }
    {
        // All-tasks tab: the text table lists every Volundex row with its state
        // fields, and an empty query says so instead of printing a bare header.
        const std::string tab = schedule_task_table(tasks);
        const bool ok = tab.find("Name\tStatus\tLast result") != std::string::npos &&
                        tab.find("Volundex nightly") != std::string::npos &&
                        tab.find("Other") != std::string::npos &&
                        schedule_task_table({}) == "  no Volundex scheduled tasks\n";
        check("schedule/task-table", ok);
    }
    // ---- scheduled export destination, interval trigger and plan fields
    {
        const std::wstring daily =
            task_xml(L"desc", L"C:\\volundex.exe", L"run --plan x", "02:00", false, "SUN");
        check("schedule/xml-daily",
              daily.find(L"<CalendarTrigger>") != std::wstring::npos &&
                  daily.find(L"<DaysInterval>1</DaysInterval>") != std::wstring::npos &&
                  daily.find(L"<TimeTrigger>") == std::wstring::npos);
        const std::wstring weekly =
            task_xml(L"desc", L"C:\\volundex.exe", L"run --plan x", "03:15", true, "FRI");
        check("schedule/xml-weekly",
              weekly.find(L"<ScheduleByWeek>") != std::wstring::npos &&
                  weekly.find(L"<FRI/>") != std::wstring::npos &&
                  weekly.find(L"2026-12-14T03:15:00") != std::wstring::npos);
        const std::wstring every =
            task_xml(L"desc", L"C:\\volundex.exe", L"run --plan x", "02:00", false, "SUN", 15);
        check("schedule/task-xml-every",
              every.find(L"<TimeTrigger>") != std::wstring::npos &&
                  every.find(L"<Interval>PT15M</Interval>") != std::wstring::npos &&
                  every.find(L"<StopAtDurationEnd>false</StopAtDurationEnd>") != std::wstring::npos &&
                  every.find(L"<CalendarTrigger>") == std::wstring::npos);
    }
    {
        SchedulePlan sp;
        sp.name = "Nightly export";
        sp.path = "C:\\data";
        sp.time = "02:30";
        sp.exports = {"csv"};
        sp.export_out = "C:\\Reports\\daily.csv";
        sp.every_minutes = 30;
        const std::string js = schedule_plan_json(sp);
        SchedulePlan back;
        std::string err;
        const bool okp = schedule_plan_parse(js, back, err) && back.export_out == sp.export_out &&
                         back.every_minutes == 30 && back.exports.size() == 1 &&
                         back.exports[0] == "csv" && back.export_dir.empty();
        check("schedule/plan-out-roundtrip", okp, err);

        SchedulePlan bad;
        check("schedule/plan-out-with-dir-refused",
              !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"exports\":[\"csv\"],"
                                   "\"export-dir\":\"C:\\\\r\",\"out\":\"C:\\\\r\\\\a.csv\"}",
                                   bad, err) &&
                  err.find("export-dir") != std::string::npos,
              err);
        check("schedule/plan-out-two-formats-refused",
              !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"exports\":[\"csv\",\"html\"],"
                                   "\"out\":\"C:\\\\r\\\\a.csv\"}", bad, err) &&
                  err.find("exactly one") != std::string::npos,
              err);
        check("schedule/plan-out-keep-refused",
              !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"exports\":[\"csv\"],"
                                   "\"out\":\"C:\\\\r\\\\a.csv\",\"keep\":3}", bad, err) &&
                  err.find("keep") != std::string::npos,
              err);
        check("schedule/plan-every-bounds",
              !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"every-minutes\":20000}",
                                   bad, err) &&
                  err.find("every-minutes") != std::string::npos,
              err);
        SchedulePlan fine;
        check("schedule/plan-out-no-exports-refused",
              !schedule_plan_parse("{\"path\":\"C:\\\\x\",\"out\":\"C:\\\\r\\\\a.csv\"}",
                                   fine, err),
              err);
    }
    // O55-06: helpers are started by absolute image path, never by search.
    {
        wchar_t sys[MAX_PATH] = {0};
        const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        const std::wstring want = std::wstring(sys, n) + L"\\schtasks.exe";
        std::wstring app, full;
        const bool bare = system_tool_cmdline(L"schtasks /query /fo CSV /v /nh", app, full);
        check("schedule/helper-pinned-to-system32",
              bare && n > 0 && app == want &&
                  full == L"\"" + want + L"\" /query /fo CSV /v /nh",
              wide_to_utf8(full));
        const bool exe_ext = system_tool_cmdline(L"schtasks.exe", app, full);
        check("schedule/helper-ext-not-doubled",
              exe_ext && app == want && full == L"\"" + want + L"\"", wide_to_utf8(app));
        const bool quoted = system_tool_cmdline(
            L"\"C:\\Program Files\\Volundex\\volundex.exe\" scan C:\\x", app, full);
        check("schedule/helper-absolute-kept",
              quoted && app == L"C:\\Program Files\\Volundex\\volundex.exe" &&
                  full == L"\"C:\\Program Files\\Volundex\\volundex.exe\" scan C:\\x",
              wide_to_utf8(full));
        check("schedule/helper-relative-refused",
              !system_tool_cmdline(L".\\schtasks.exe /query", app, full) &&
                  !system_tool_cmdline(L"tools\\schtasks /query", app, full) &&
                  !system_tool_cmdline(L"\"schtasks /query", app, full) &&
                  !system_tool_cmdline(L"", app, full));
    }
    return ok;
}

} // namespace volundex::cli
