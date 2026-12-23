// Volundex - `doctor`, `open` and `serve`: the local server and its window
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"
#include "api_delete.h"

#include <io.h>

namespace volundex::cli {

int cmd_doctor(const Args& a) {
    // --json is what a fleet admin's monitoring agent can consume; the text
    // report stays the default for a human at a console.
    if (a.has("json")) {
        printf("%s\n", diagnostics_json(diagnostics_collect()).c_str());
        return 0;
    }
    banner();
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    uint64_t size = 0;
    if (GetFileAttributesExW(exe, GetFileExInfoStandard, &fad))
        size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;

    HANDLE tok = nullptr;
    TOKEN_ELEVATION el{};
    DWORD tsz = sizeof el;
    bool elevated = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        if (GetTokenInformation(tok, TokenElevation, &el, tsz, &tsz)) elevated = el.TokenIsElevated != 0;
        CloseHandle(tok);
    }

    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    std::wstring data_dir = local ? std::wstring(local) + L"\\Volundex" : std::wstring(L"(unset)");
    std::wstring snap_dir_w = data_dir + L"\\snapshots";
    uint64_t snap_bytes = 0;
    int snap_count = 0;
    {
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((snap_dir_w + L"\\*.volundex").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                snap_count++;
                snap_bytes += ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }

    printf("\n  Build\n");
    printf("    product        Volundex %s (x64, static, no runtime dependencies)\n", VOLUNDEX_VERSION);
    printf("    executable     %s\n", wide_to_utf8(exe).c_str());
    printf("    size           %s (%llu bytes)\n", human_bytes(size).c_str(), (unsigned long long)size);
    printf("    elevated       %s\n", elevated ? "yes (MFT engine available)" : "no (walker only; MFT needs an elevated shell)");

    printf("\n  Shell integration\n");
    {
        const HKEY roots[2] = {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER};
        const wchar_t* names[2] = {L"HKLM", L"HKCU"};
        for (int i = 0; i < 2; ++i) {
            const CtxState st = ctx_state(roots[i], false);
            if (st.present && !st.command.empty()) {
                printf("    %-4s           \"Analyse with Volundex\" -> %s\n",
                       wide_to_utf8(names[i]).c_str(), wide_to_utf8(st.command).c_str());
            } else if (st.present) {
                printf("    %-4s           key present with no command value: a dead menu entry\n",
                       wide_to_utf8(names[i]).c_str());
            } else {
                printf("    %-4s           not registered\n", wide_to_utf8(names[i]).c_str());
            }
        }
        printf("    per-user registration needs no administrator rights;\n");
        printf("    remove either form with volundex --unregister-context-menu [--machine]\n");
    }

    printf("\n  Data\n");
    printf("    data dir       %s\n", wide_to_utf8(data_dir).c_str());
    printf("    snapshots      %d file(s), %s\n", snap_count, human_bytes(snap_bytes).c_str());
    printf("    writes only to the data dir, plus any export path you name\n");

    printf("\n  Network surface\n");
    printf("    listener       loopback only by default; a routable --bind requires --token\n");
    printf("    outbound       none. The binary imports WS2_32 for its own listener and no\n");
    printf("                   HTTP client (no wininet, winhttp, urlmon, dnsapi), so it has\n");
    printf("                   no code path that can contact a remote host.\n");
    printf("    telemetry      none, by construction: no endpoint, no identifier, no queue\n");

    printf("\n  Integrity\n");
    printf("    verify hash    Get-FileHash '%s' -Algorithm SHA256\n", wide_to_utf8(exe).c_str());
    printf("    self-test      volundex selftest   (core, NTFS parser, MFT decoding, exports, snapshots, query, filters, zip, content search, metadata, USN, drives, shares, watch, shell integration)\n");
    printf("\n");
    return 0;
}

// Opens the UI as a chromeless app window rather than a browser tab. Edge and
// Chrome both support --app=, which gives its own window, its own taskbar entry
// and no address bar or tab strip - indistinguishable from a desktop app for the
// user, with no extra runtime to package or patch.
//
// Where the browser is comes from its own registration: App Paths covers other
// drives and per-user installs. The per-user half can be written by anything the
// user runs, so an elevated Volundex reads the machine half only.
std::wstring browser_path(HKEY root, const wchar_t* exe) {
    const std::wstring key = std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + exe;
    std::wstring p;
    if (reg_read_sz(root, key, nullptr, p) != ERROR_SUCCESS) return {};
    if (p.size() > 1 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
    const bool absolute = p.size() > 3 && p[1] == L':' && p[2] == L'\\';
    return absolute && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES ? p : std::wstring();
}

// The token of the signed-in user's desktop, for starting a program with that
// user's ordinary rights. Null when there is no desktop to borrow it from, and
// `same` is set when the desktop is elevated itself (UAC switched off): then
// there are no lesser rights to go back to.
HANDLE desktop_user_token(bool& same) {
    same = false;
    DWORD pid = 0;
    const HWND shell = GetShellWindow();
    if (!shell || !GetWindowThreadProcessId(shell, &pid)) return nullptr;
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) return nullptr;
    HANDLE tok = nullptr, primary = nullptr;
    if (OpenProcessToken(proc, TOKEN_DUPLICATE | TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION el{};
        DWORD sz = sizeof el;
        same = GetTokenInformation(tok, TokenElevation, &el, sizeof el, &sz) && el.TokenIsElevated != 0;
        if (!same)
            DuplicateTokenEx(tok, TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT |
                                      TOKEN_ADJUST_SESSIONID,
                             nullptr, SecurityImpersonation, TokenPrimary, &primary);
        CloseHandle(tok);
    }
    CloseHandle(proc);
    return primary;
}

// Starts `exe` for the window. A Volundex that runs as administrator hands the
// browser the desktop user's ordinary rights: a browser with administrator
// rights would give every web page's bugs those rights too.
bool start_browser(const std::wstring& exe, const std::wstring& args) {
    if (policy_process_elevated()) {
        bool same = false;
        const HANDLE tok = desktop_user_token(same);
        if (!same) {
            if (!tok) return false;
            wchar_t dir[MAX_PATH] = {0};
            GetSystemDirectoryW(dir, MAX_PATH);
            std::wstring cmd = L"\"" + exe + L"\" " + args;
            STARTUPINFOW si{};
            si.cb = sizeof si;
            PROCESS_INFORMATION pi{};
            const BOOL ok = CreateProcessWithTokenW(tok, 0, exe.c_str(), cmd.data(), 0, nullptr, dir, &si, &pi);
            CloseHandle(tok);
            if (!ok) return false;
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            return true;
        }
    }
    return (INT_PTR)ShellExecuteW(nullptr, L"open", exe.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL) > 32;
}

bool launch_app_window(const std::string& url, bool force_default, std::string& how) {
    std::wstring u = utf8_to_wide(url);
    if (!force_default) {
        std::vector<std::wstring> candidates;
        for (const wchar_t* exe : {L"msedge.exe", L"chrome.exe"}) {
            candidates.push_back(browser_path(HKEY_LOCAL_MACHINE, exe));
            if (!policy_process_elevated()) candidates.push_back(browser_path(HKEY_CURRENT_USER, exe));
        }
        for (const wchar_t* exe : {L"C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
                                   L"C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
                                   L"C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
                                   L"C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe"})
            candidates.push_back(exe);
        // Fits the screen it opens on: never larger than the space beside the taskbar.
        RECT wa{0, 0, 1440, 900};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        const int w = std::min<int>(1520, (wa.right - wa.left) * 94 / 100);
        const int h = std::min<int>(960, (wa.bottom - wa.top) * 94 / 100);
        std::wstring args = L"--app=" + u + L" --window-size=" + std::to_wstring(w) + L"," + std::to_wstring(h) +
                            L" --no-first-run --no-default-browser-check";
        for (const std::wstring& exe : candidates) {
            if (exe.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            if (start_browser(exe, args)) { how = "app window"; return true; }
        }
    }
    bool opened;
    if (policy_process_elevated()) {
        // Explorer opens an address in the user's default browser, with the
        // rights it is started with.
        wchar_t win[MAX_PATH] = {0};
        GetWindowsDirectoryW(win, MAX_PATH);
        opened = start_browser(std::wstring(win) + L"\\explorer.exe", L"\"" + u + L"\"");
    } else {
        opened = (INT_PTR)ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
    }
    how = opened ? "default browser" : "could not launch";
    return opened;
}

// Pins the program a helper command line starts with to an absolute image path,
// so CreateProcessW never searches for it (CWE-427).
// With a NULL lpApplicationName, Windows looks in the application directory
// and the parent's current directory BEFORE System32: `volundex schedule` run
// from a folder holding a planted schtasks.exe would start that file instead,
// elevated if volundex was. A bare tool name ("schtasks") is resolved against
// GetSystemDirectoryW; an explicit path (quoted or not) must be absolute.
// `app` receives the image for lpApplicationName and `full` the command line
// with argv[0] rewritten as that quoted path. Returns false when the image
// cannot be pinned (relative path, unterminated quote, no system directory).
bool system_tool_cmdline(const std::wstring& cmdline, std::wstring& app, std::wstring& full) {
    app.clear();
    full.clear();
    std::wstring first, rest;
    if (!cmdline.empty() && cmdline[0] == L'"') {
        const size_t close = cmdline.find(L'"', 1);
        if (close == std::wstring::npos) return false;
        first = cmdline.substr(1, close - 1);
        rest = cmdline.substr(close + 1);
    } else {
        const size_t sp = cmdline.find(L' ');
        first = cmdline.substr(0, sp);
        if (sp != std::wstring::npos) rest = cmdline.substr(sp);
    }
    if (first.empty()) return false;
    if (first.find_first_of(L"\\/:") != std::wstring::npos) {
        const bool drive_abs = first.size() >= 3 && iswalpha(first[0]) && first[1] == L':' &&
                               (first[2] == L'\\' || first[2] == L'/');
        const bool unc = first.size() >= 3 && first[0] == L'\\' && first[1] == L'\\';
        if (!drive_abs && !unc) return false;
        app = first;
    } else {
        wchar_t sys[MAX_PATH] = {0};
        const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        app.assign(sys, n);
        app += L'\\';
        app += first;
        std::wstring lower = first;
        for (wchar_t& c : lower) c = (wchar_t)towlower(c);
        if (lower.size() < 4 || lower.compare(lower.size() - 4, 4, L".exe") != 0) app += L".exe";
    }
    full = L"\"" + app + L"\"" + rest;
    return true;
}

// Runs schtasks.exe and waits, returning its exit code. Used by `volundex schedule`
// so scheduling works without a service, a driver or an admin right.
int run_and_wait(const std::wstring& cmdline) {
    std::wstring app, mutable_cmd;
    if (!system_tool_cmdline(cmdline, app, mutable_cmd)) {
        fprintf(stderr, "error: refusing to start a helper without an absolute image path\n");
        return -1;
    }
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(app.c_str(), mutable_cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        fprintf(stderr, "error: could not run schtasks (Win32 %lu)\n", GetLastError());
        return -1;
    }
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_TIMEOUT) {
        // Never read STILL_ACTIVE (259) back as schtasks' answer.
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        fprintf(stderr, "error: schtasks did not finish within 60 s and was stopped\n");
        return -1;
    }
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

std::wstring quote_w(const std::wstring& s) { return L"\"" + s + L"\""; }

std::wstring xml_escape(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&': o += L"&amp;"; break;
            case L'<': o += L"&lt;"; break;
            case L'>': o += L"&gt;"; break;
            case L'"': o += L"&quot;"; break;
            default: o += c;
        }
    }
    return o;
}

// Task Scheduler XML rather than `/tr "..."` with nested quotes: /tr cannot
// represent an action whose arguments are themselves quoted, and the XML form
// also lets us set LeastPrivilege and StartWhenAvailable (a laptop that was
// asleep at 02:00 still gets its scan).
std::wstring task_xml(const std::wstring& desc, const std::wstring& exe,
                      const std::wstring& args, const std::string& time,
                      bool weekly, const std::string& day, long long every_minutes) {
    std::wstring start = utf8_to_wide("2026-12-14T" + time + ":00");
    std::wstring trigger;
    if (every_minutes > 0) {
        // Repeating TimeTrigger: starts at `time` and repeats every N minutes
        // (no Duration = indefinitely). Task Scheduler Intervals are ISO 8601
        // durations; PT<n>M is accepted for any positive minute count.
        trigger = L"<TimeTrigger><StartBoundary>" + start + L"</StartBoundary>" +
                  L"<Enabled>true</Enabled><Repetition><Interval>PT" +
                  utf8_to_wide(std::to_string(every_minutes)) +
                  L"M</Interval><StopAtDurationEnd>false</StopAtDurationEnd></Repetition></TimeTrigger>";
    } else {
        std::wstring sched;
        if (weekly) {
            sched = L"<ScheduleByWeek><DaysOfWeek><" + utf8_to_wide(day) +
                    L"/></DaysOfWeek><WeeksInterval>1</WeeksInterval></ScheduleByWeek>";
        } else {
            sched = L"<ScheduleByDay><DaysInterval>1</DaysInterval></ScheduleByDay>";
        }
        trigger = L"<CalendarTrigger><StartBoundary>" + start + L"</StartBoundary>" +
                  L"<Enabled>true</Enabled>" + sched + L"</CalendarTrigger>";
    }
    return L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n"
           L"<Task version=\"1.4\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n"
           L"  <RegistrationInfo><Description>" + xml_escape(desc) + L"</Description></RegistrationInfo>\n"
           L"  <Triggers>" + trigger + L"</Triggers>\n"
           L"  <Principals><Principal id=\"Author\"><LogonType>InteractiveToken</LogonType>"
           L"<RunLevel>LeastPrivilege</RunLevel></Principal></Principals>\n"
           L"  <Settings><MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>"
           L"<StartWhenAvailable>true</StartWhenAvailable>"
           L"<DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>"
           L"<StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>"
           L"<ExecutionTimeLimit>PT2H</ExecutionTimeLimit><Enabled>true</Enabled></Settings>\n"
           L"  <Actions Context=\"Author\"><Exec><Command>" + xml_escape(exe) + L"</Command>"
           L"<Arguments>" + xml_escape(args) + L"</Arguments></Exec></Actions>\n"
           L"</Task>\n";
}

// Asks the OS for a free port on the bind address: bind a throwaway socket to
// port 0, read back what it was given, close it. The server socket uses
// SO_EXCLUSIVEADDRUSE, so a fixed port means the second user session on an
// RDS/AVD/Citrix host fails to bind, prints an error and exits - the shortcut
// then appears to do nothing. An OS-chosen port gives every
// session its own. The probe and the real bind are two calls, so the caller
// retries with a fresh port if the server reports a bind failure.
bool pick_free_port(const std::string& bind_addr, int& port) {
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { WSACleanup(); return false; }
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&yes, sizeof yes);

    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = 0;
    if (bind_addr == "0.0.0.0") a.sin_addr.s_addr = INADDR_ANY;
    else if (inet_pton(AF_INET, bind_addr.c_str(), &a.sin_addr) != 1) a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    bool ok = false;
    if (bind(s, (sockaddr*)&a, sizeof a) == 0) {
        sockaddr_in got{};
        int len = sizeof got;
        if (getsockname(s, (sockaddr*)&got, &len) == 0) {
            const int p = (int)ntohs(got.sin_port);
            if (p > 0) { port = p; ok = true; }
        }
    }
    closesocket(s);
    WSACleanup();
    return ok;
}

HANDLE g_serve_stop_event = nullptr;

// Stops `srv`, waiting at most `grace_ms` for its workers. HttpServer::stop()
// joins them, and a trickled request body may hold one for 30 s, so the join
// runs on its own thread, which shares ownership: on a timeout the caller can
// return without destroying a server whose workers are still running. Returns
// true when everything drained in time.
bool serve_stop_bounded(std::shared_ptr<HttpServer> srv, DWORD grace_ms) {
    std::promise<void> done;
    std::future<void> finished = done.get_future();
    std::thread([srv = std::move(srv), done = std::move(done)]() mutable {
        srv->stop();
        done.set_value();
    }).detach();
    return finished.wait_for(std::chrono::milliseconds(grace_ms)) == std::future_status::ready;
}

[[noreturn]] void audit_flush_and_exit(int code) {
    fflush(nullptr);
    ExitProcess((UINT)code);
}

int cmd_serve(const Args& a) {
    if (a.has("no-open") && (a.has("app") || a.has("open"))) {
        fprintf(stderr, "error: --no-open conflicts with --open and --app\n");
        return 2;
    }
    // Machine policy is loaded at start: malformed is a hard error (exit 2),
    // and allow-bind defaults to false (loopback only).
    PolicySettings pol;
    {
        std::string perr;
        if (!policy_load(pol, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 2;
        }
    }
    // Fleet settings apply to serve too: log-level (stderr diagnostics) and
    // eventlog (Event ID 1002 for audit/serve failures and refusals). The
    // user store is read exactly as scan reads it; --settings is explicit and
    // may not contradict machine policy.
    RunSettings user_rs;
    std::string store, serr;
    if (a.has("settings")) {
        const std::string file = a.get("settings");
        if (!runsettings_parse_file(file, user_rs, serr) || !runsettings_check(user_rs, serr)) {
            fprintf(stderr, "error: settings %s: %s\n", file.c_str(), serr.c_str());
            return 2;
        }
        std::string conf;
        if (policy_settings_conflict(user_rs, pol, conf)) {
            fprintf(stderr, "error: --settings %s: %s\n", file.c_str(), conf.c_str());
            return 2;
        }
    } else if (runsettings_store_path(store, serr)) {
        if (FILE* probe = fopen(store.c_str(), "rb")) {
            fclose(probe);
            if (!runsettings_parse_file(store, user_rs, serr) || !runsettings_check(user_rs, serr)) {
                fprintf(stderr, "error: settings %s: %s\n", store.c_str(), serr.c_str());
                return 2;
            }
        }
    }
    PolicyEffective eff;
    policy_resolve(user_rs, pol, eff);
    {
        std::string lvl = eff.values.log_level;
        if (a.has("log-level")) lvl = a.get("log-level");
        LogLevel lg = LogLevel::Warn;
        if (!lvl.empty()) {
            std::string lerr;
            if (!log_level_from_string(lvl, lg, lerr)) {
                fprintf(stderr, "error: %slog-level: %s\n",
                        a.has("log-level") ? "--" : "settings ", lerr.c_str());
                return 2;
            }
        }
        log_set_level(lg);
    }
    g_eventlog_on = eff.values.eventlog;
    if (a.has("eventlog") && !pol.has_eventlog) {
        std::string v;
        for (char c : a.get("eventlog")) v.push_back((char)tolower((unsigned char)c));
        g_eventlog_on = !(v == "0" || v == "false" || v == "no" || v == "off");
    }
    audit_set_eventlog(g_eventlog_on);
    if (g_eventlog_on) eventlog_open("Volundex");
    // `serve --no-history` is the same switch the CLI scan flag flips; API
    // scans then skip history.tsv (VOLUNDEX_NO_HISTORY still wins at runtime).
    if (a.has("no-history")) history_set_enabled(false);
    // 0 means "let the OS choose": the default, so that a machine-wide shortcut
    // works for every interactive session on a multi-session host.
    const int requested = (int)a.num("port", 0);
    if (requested < 0 || requested > 65535) {
        fprintf(stderr, "error: --port %d is out of range (1-65535, or 0 for an OS-chosen port)\n",
                requested);
        return 1;
    }
    std::string bind = a.get("bind", "127.0.0.1");
    std::string token = a.get("token");
    // Loopback is not per-user isolation on Windows: any local account can
    // connect to 127.0.0.1. Generating a session token by default means the API
    // answers only requests that already hold it (the UI gets it as a cookie, in
    // exchange for a key that works once). --no-token turns it off.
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
    // Enterprise default: loopback only. A routable bind is an admin decision:
    // machine policy must explicitly set allow-bind=true, or it is refused
    // naming the policy key (default deny), and it still requires a token.
    const bool loopback = bind == "127.0.0.1" || bind == "localhost" || bind == "::1";
    const bool as_app = a.has("app");
    if (as_app && !loopback) {
        fprintf(stderr, "error: --app is the window on this computer; it cannot be combined with --bind %s\n",
                bind.c_str());
        return 2;
    }
    if (!loopback && !pol.allow_bind) {
        AuditEvent bev;
        bev.action = "bind.refused";
        bev.method = "SERVE";
        bev.path = bind;
        bev.status = 2;
        bev.remote = "-";
        bev.detail = "policy allow-bind=false";
        audit_emit(bev, token);
        log_error("serve: refusing to bind " + bind + " (policy allow-bind=false)");
        fprintf(stderr,
                "error: policy key 'allow-bind' denies binding to %s.\n"
                "       serve listens on loopback only unless machine policy sets\n"
                "       allow-bind=true (default deny).\n",
                bind.c_str());
        return 2;
    }
    if (!loopback && token.empty()) {
        AuditEvent bev;
        bev.action = "bind.refused";
        bev.method = "SERVE";
        bev.path = bind;
        bev.status = 2;
        bev.remote = "-";
        bev.detail = "non-loopback bind requires --token";
        audit_emit(bev, token);
        log_error("serve: refusing non-loopback bind " + bind + " without --token");
        fprintf(stderr,
                "error: refusing to listen on %s without --token.\n"
                "       Volundex indexes file names and sizes; exposing that on a routable\n"
                "       interface requires an access token. Use --bind 127.0.0.1 (default)\n"
                "       or add --token <secret>.\n", bind.c_str());
        return 2;
    }
    auto srv_owner = std::make_shared<HttpServer>();
    HttpServer& srv = *srv_owner;
    AppOptions app;
    // A service answers many people; only a server for this user's own window
    // keeps the window's settings.
    app.prefs = loopback && !g_serve_stop_event && (as_app || a.has("open"));
    if (as_app) {
        app.session = std::make_shared<AppSession>();
        app.session->start_path = a.get("start");
        app.session->close_key = random_key();
        app.session->begin(awake_ms());
    }
    app.routable = !loopback;
    app.open_key = std::make_shared<OpenKey>();
    // Admin mode is for the person at this computer who started Volundex as
    // administrator, and for nobody else.
    app.gate = del::gate_of_this_process();
    app.gate.service = g_serve_stop_event != nullptr;
    app.gate.restricted = restricted_mode(a);
    app.gate.read_only = read_only_mode(a);
    app.gate.no_token = token.empty();
    app.gate.routable = !loopback;
    app.gate.allow_delete = eff.allow_delete;
    app.gate.allow_permanent = eff.allow_permanent_delete;
    register_api(srv, token, {}, g_eventlog_on, app);
    std::string err;
    int port = requested;
    bool started = false;
    if (requested == 0) {
        for (int attempt = 0; attempt < 8 && !started; ++attempt) {
            int candidate = 0;
            if (!pick_free_port(bind, candidate)) break;
            if (srv.start(bind, candidate, err)) { port = candidate; started = true; }
        }
        if (!started && err.empty()) err = "could not obtain a free TCP port on " + bind;
    } else {
        started = srv.start(bind, port, err);
    }
    if (!started) {
        AuditEvent bev;
        bev.action = "bind.failed";
        bev.method = "SERVE";
        bev.path = bind;
        bev.status = 1;
        bev.remote = "-";
        bev.detail = err;
        audit_emit(bev, token);
        log_error("serve: cannot listen on " + bind + ": " + err);
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    {
        AuditEvent bev;
        bev.action = "bind.listen";
        bev.method = "SERVE";
        bev.path = bind + ":" + std::to_string(port);
        bev.status = 0;
        bev.remote = "-";
        audit_emit(bev, token);
    }
    log_info("serve: listening on " + bind + ":" + std::to_string(port) +
             " (log-level " + log_level_name(log_get_level()) + ")");
    const std::string base = serve_base_url(bind, port);
    const bool terminal = _isatty(_fileno(stdout)) != 0;
    banner();
    fputs(serve_greeting(base, token, made, terminal, a.has("open") || as_app, *app.open_key).c_str(), stdout);
    if (requested == 0)
        printf("  port %d was chosen by the OS; each session gets its own, so users on\n"
               "  RDS/AVD/Citrix hosts do not collide (pass --port N to pin one)\n", port);
    printf("  press Ctrl+C to stop\n");
    fflush(stdout);
    if (a.has("open") || as_app) {
        std::string how;
        // The browser's command line gets a key that works once, never the token.
        const std::string once = token.empty() ? base : base + "?key=" + app.open_key->issue();
        if (launch_app_window(once, a.has("browser"), how)) {
            printf("  opened in %s\n", how.c_str());
        } else if (as_app) {
            // Nobody can see this server, so it must not stay behind.
            fprintf(stderr, "error: no web browser could be opened. Volundex shows its window in "
                            "Microsoft Edge, Google Chrome or the default browser.\n");
            serve_stop_bounded(std::move(srv_owner), kServeStopGraceMs);
            return 1;
        } else {
            printf("  could not open a window - browse to %s\n",
                   (terminal && !token.empty() ? sign_in_link(base, *app.open_key) : base).c_str());
        }
    }
    if (as_app) {
        // Closing the error pipe is what tells the launcher that all is well.
        fflush(stdout);
        FILE* nul = nullptr;
        if (freopen_s(&nul, "NUL", "w", stderr) != 0) fclose(stderr);
        SetStdHandle(STD_ERROR_HANDLE, nullptr);
        while (!app.session->should_exit(awake_ms())) Sleep(500);
        for (auto& job : ScanRegistry::instance().list()) job->cancel.store(true);
        app.deletes->stop(5000);
        const bool drained = serve_stop_bounded(std::move(srv_owner), kServeStopGraceMs);
        log_info(std::string("serve: last window closed") +
                 (drained ? "" : " (requests still in flight were abandoned)"));
        // Scan workers may still be inside a slow disk call; nothing they hold
        // outlives the process, so it does not wait for them.
        audit_flush_and_exit(0);
    }
    if (g_serve_stop_event) {
        WaitForSingleObject(g_serve_stop_event, INFINITE);
        const bool drained = serve_stop_bounded(std::move(srv_owner), kServeStopGraceMs);
        log_info(std::string("serve: stopped on service request") +
                 (drained ? "" : " (requests still in flight were abandoned)"));
        return 0;
    }
    for (;;) Sleep(1000);
}

} // namespace volundex::cli
