// Volundex - `service`: Volundex as a Windows service
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// ------------------------------------------------------------------ service
// Minimal in-binary Windows service host (parity row "Windows
// service hosting"). Install registers the running exe itself as the service
// "Volundex" with the binary path `"<exe>" service run` and stores the API token
// and port in the service's Environment registry value (HKLM\SYSTEM\
// CurrentControlSet\Services\Volundex\Environment, read by services.exe before
// any user code runs). `service run` only works when the SCM starts it: outside
// the SCM, StartServiceCtrlDispatcher fails with ERROR_FAILED_SERVICE_
// CONTROLLER_CONNECT and the command exits 2 with a clear refusal. When the SCM
// starts it, ServiceMain registers the control handler, reports RUNNING, and
// serves the HTTP API on 127.0.0.1 with the token; a STOP/SHUTDOWN control
// reports STOP_PENDING, signals the serve loop and returns, and ServiceMain
// reports STOPPED once the server has drained. Install/uninstall need an
// elevated shell and refuse with "requires administrator privileges"
// otherwise. The elevated install/start/stop/uninstall path is exercised by
// deployment/Elevated-Checks.ps1, not by the selftest.
const wchar_t* const kVolundexServiceName = L"Volundex";

// The service key's Environment value holds the API bearer token. The inherited
// services-key DACL lets Builtin Users read it, so install replaces it with a
// protected SYSTEM + Administrators DACL (round 4). Success path is elevated
// and UNVERIFIED; the string is pinned by service/key-sddl.
const wchar_t* const kServiceKeySddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";

// The service-token fallback file (%ProgramData%\Volundex\service-token.txt)
// holds the same bearer token. It is created WITH this protected DACL so the
// bytes never exist under the inherited ProgramData ACL that grants Builtin
// Users read (round-4 red-team follow-up). Pinned by service/token-file-sddl.
const wchar_t* const kServiceTokenFileSddl = L"D:P(A;;FA;;;SY)(A;;FA;;;BA)";

// Its folder: the same, handed down to what is made in it.
// Its owner may use it too; that is one of the two, or it is not trusted.
const wchar_t* const kServiceTokenDirSddl = L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)";

std::wstring service_binary_path(const std::wstring& exe) {
    return L"\"" + exe + L"\" service run";
}

// Rights that let a principal tamper with what the service would load.
constexpr DWORD kSvcUnsafeOnExe = FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE | WRITE_DAC | WRITE_OWNER;

constexpr DWORD kSvcUnsafeOnExeDir =
    FILE_ADD_FILE | FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER;

constexpr DWORD kSvcUnsafeOnAncestor = FILE_DELETE_CHILD | DELETE | WRITE_DAC | WRITE_OWNER;

std::string service_sid_text(PSID sid) {
    LPWSTR s = nullptr;
    if (!sid || !ConvertSidToStringSidW(sid, &s) || !s) return "?";
    std::string out = wide_to_utf8(s);
    LocalFree(s);
    return out;
}

std::vector<BYTE> service_sid_bytes(PSID sid) {
    if (!sid || !IsValidSid(sid)) return {};
    const DWORD n = GetLengthSid(sid);
    const BYTE* p = (const BYTE*)sid;
    return std::vector<BYTE>(p, p + n);
}

// Returns a non-empty reason when `sd` lets any SID in `untrusted` exercise a
// right in `unsafe_mask` (after file generic mapping), or when one of them
// owns the object (an owner can always rewrite the DACL). Inherit-only ACEs
// do not apply to the object itself and are skipped. Deny ACEs are ignored on
// purpose: ignoring them can only make the verdict stricter, never laxer.
std::string service_sd_unsafe_reason(PSECURITY_DESCRIPTOR sd,
                                     const std::vector<std::vector<BYTE>>& untrusted,
                                     DWORD unsafe_mask) {
    if (!sd) return "no security descriptor";
    auto is_untrusted = [&](PSID sid) {
        for (const auto& u : untrusted) {
            if (!u.empty() && EqualSid(sid, (PSID)u.data())) return true;
        }
        return false;
    };
    PSID owner = nullptr;
    BOOL owner_defaulted = FALSE;
    if (GetSecurityDescriptorOwner(sd, &owner, &owner_defaulted) && owner && is_untrusted(owner)) {
        return "owned by " + service_sid_text(owner);
    }
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted)) return "unreadable DACL";
    if (!present || !dacl) return "no DACL (everyone has full access)";
    ACL_SIZE_INFORMATION info{};
    if (!GetAclInformation(dacl, &info, sizeof info, AclSizeInformation)) return "unreadable DACL";
    GENERIC_MAPPING fm = {FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    for (DWORD i = 0; i < info.AceCount; ++i) {
        LPVOID ace = nullptr;
        if (!GetAce(dacl, i, &ace) || !ace) continue;
        const ACE_HEADER* h = (const ACE_HEADER*)ace;
        if (h->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        if (h->AceFlags & INHERIT_ONLY_ACE) continue;
        const ACCESS_ALLOWED_ACE* a = (const ACCESS_ALLOWED_ACE*)ace;
        PSID sid = (PSID)&a->SidStart;
        if (!is_untrusted(sid)) continue;
        DWORD mask = a->Mask;
        MapGenericMask(&mask, &fm);
        if (mask & unsafe_mask) {
            char buf[16];
            snprintf(buf, sizeof buf, "0x%08lx", (unsigned long)(mask & unsafe_mask));
            return "grants " + service_sid_text(sid) + " " + buf;
        }
    }
    return {};
}

// Every principal a process that is NOT an elevated administrator could run
// as: this token's user and groups (what a non-elevated process of the same
// user holds) minus Administrators, SYSTEM, TrustedInstaller and integrity
// labels, plus Users, Authenticated Users, Everyone and INTERACTIVE (any other
// local user).
std::vector<std::vector<BYTE>> service_untrusted_sids() {
    std::vector<std::vector<BYTE>> out;
    auto add_str = [&](const wchar_t* s) {
        PSID sid = nullptr;
        if (ConvertStringSidToSidW(s, &sid) && sid) {
            out.push_back(service_sid_bytes(sid));
            LocalFree(sid);
        }
    };
    add_str(L"S-1-5-32-545");  // BUILTIN\Users
    add_str(L"S-1-5-11");      // Authenticated Users
    add_str(L"S-1-1-0");       // Everyone
    add_str(L"S-1-5-4");       // INTERACTIVE
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return out;
    auto query = [&](TOKEN_INFORMATION_CLASS cls) {
        DWORD need = 0;
        GetTokenInformation(tok, cls, nullptr, 0, &need);
        std::vector<BYTE> buf(need ? need : 1);
        if (!need || !GetTokenInformation(tok, cls, buf.data(), need, &need)) buf.clear();
        return buf;
    };
    std::vector<BYTE> user = query(TokenUser);
    if (!user.empty()) {
        PSID us = ((TOKEN_USER*)user.data())->User.Sid;
        if (service_sid_text(us) != "S-1-5-18") out.push_back(service_sid_bytes(us));
    }
    std::vector<BYTE> groups = query(TokenGroups);
    if (!groups.empty()) {
        const TOKEN_GROUPS* g = (const TOKEN_GROUPS*)groups.data();
        for (DWORD i = 0; i < g->GroupCount; ++i) {
            const SID_AND_ATTRIBUTES& ga = g->Groups[i];
            if (ga.Attributes & SE_GROUP_INTEGRITY) continue;
            const std::string s = service_sid_text(ga.Sid);
            if (s == "S-1-5-32-544" || s == "S-1-5-18" ||
                s == "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464" ||
                s.rfind("S-1-16-", 0) == 0) {
                continue;
            }
            out.push_back(service_sid_bytes(ga.Sid));
        }
    }
    CloseHandle(tok);
    return out;
}

// Resolves `exe` to its final path (junctions and symlinks followed, so what
// is checked is what the SCM will start) and checks the file, its folder and
// every folder above it up to the volume root. Returns a non-empty reason to
// refuse; `canonical` receives the resolved drive path to register.
std::string service_location_unsafe_reason(const std::wstring& exe,
                                           const std::vector<std::vector<BYTE>>& untrusted,
                                           std::wstring& canonical) {
    canonical.clear();
    HANDLE h = CreateFileW(exe.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "cannot open " + wide_to_utf8(exe);
    std::vector<wchar_t> buf(MAX_PATH);
    DWORD n = GetFinalPathNameByHandleW(h, buf.data(), (DWORD)buf.size(), VOLUME_NAME_DOS);
    if (n >= buf.size()) {
        buf.resize(n + 1);
        n = GetFinalPathNameByHandleW(h, buf.data(), (DWORD)buf.size(), VOLUME_NAME_DOS);
    }
    CloseHandle(h);
    if (n == 0 || n >= buf.size()) return "cannot resolve the final path of " + wide_to_utf8(exe);
    std::wstring p(buf.data(), n);
    if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) return "the executable is on a network share";
    if (p.rfind(L"\\\\?\\", 0) == 0) p.erase(0, 4);
    if (p.size() < 4 || !iswalpha(p[0]) || p[1] != L':' || p[2] != L'\\') {
        return "unsupported path " + wide_to_utf8(p);
    }
    auto check = [&](const std::wstring& path, DWORD mask) -> std::string {
        PSECURITY_DESCRIPTOR sd = nullptr;
        const DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT,
                                               OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                               nullptr, nullptr, nullptr, nullptr, &sd);
        if (rc != ERROR_SUCCESS || !sd) {
            return "cannot read the ACL of " + wide_to_utf8(path) + " (Win32 " + std::to_string(rc) + ")";
        }
        std::string why = service_sd_unsafe_reason(sd, untrusted, mask);
        LocalFree(sd);
        return why.empty() ? why : wide_to_utf8(path) + " " + why;
    };
    std::string why = check(p, kSvcUnsafeOnExe);
    if (!why.empty()) return why;
    std::wstring dir = p.substr(0, p.find_last_of(L'\\'));
    if (dir.size() == 2) dir += L'\\';  // "C:" -> "C:\"
    why = check(dir, kSvcUnsafeOnExeDir);
    if (!why.empty()) return why;
    while (dir.size() > 3) {
        dir = dir.substr(0, dir.find_last_of(L'\\'));
        if (dir.size() == 2) dir += L'\\';
        why = check(dir, kSvcUnsafeOnAncestor);
        if (!why.empty()) return why;
    }
    canonical = p;
    return {};
}

std::string service_verb(const std::string& raw) {
    std::string s;
    for (char c : raw) s.push_back((char)tolower((unsigned char)c));
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    s = s.substr(b, e - b);
    if (s == "install" || s == "uninstall" || s == "status" || s == "run") return s;
    return {};
}

bool service_token_valid(const std::string& token) {
    return token_text_ok(token);
}

std::string service_trim_copy(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string service_random_token() {
    std::random_device rd;
    char buf[33] = {0};
    for (int i = 0; i < 32; i += 8) snprintf(buf + i, 9, "%08x", (unsigned)rd());
    return std::string(buf, 32);
}

std::wstring service_env_block(const std::string& token, int port) {
    std::wstring env = L"VOLUNDEX_SERVICE_TOKEN=" + utf8_to_wide(token);
    env.push_back(L'\0');
    env += L"VOLUNDEX_SERVICE_PORT=" + utf8_to_wide(std::to_string(port));
    env.push_back(L'\0');
    env.push_back(L'\0');
    return env;
}

std::string service_token_file_path() {
    wchar_t buf[32768] = {0};
    const DWORD n = GetEnvironmentVariableW(L"ProgramData", buf, 32768);
    std::wstring base;
    if (n > 0 && n < 32768) base.assign(buf, n);
    else base = L"C:\\ProgramData";
    return wide_to_utf8(base) + "\\Volundex\\service-token.txt";
}

std::string service_token_from_file(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return {};
    char buf[2049];
    const size_t got = fread(buf, 1, 2048, f);
    fclose(f);
    std::string s = service_trim_copy(std::string(buf, got));
    return service_token_valid(s) ? s : std::string();
}

// True when only an administrator can have made this file or folder: it belongs
// to SYSTEM, Administrators or TrustedInstaller and is no link to elsewhere.
// Everybody may create folders in %ProgramData%, so one that was there before
// us may be a trap with a token its maker knows.
bool service_owned_by_admins(const std::wstring& path) {
    const DWORD at = GetFileAttributesW(path.c_str());
    if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr,
                              nullptr, nullptr, &sd) != ERROR_SUCCESS || !sd)
        return false;
    const std::string sid = service_sid_text(owner);
    LocalFree(sd);
    return sid == "S-1-5-18" || sid == "S-1-5-32-544" ||
           sid == "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
}

using ServiceTrust = bool (*)(const std::wstring& path);

// The folder of the token file, for SYSTEM and Administrators only. One we
// cannot trust is moved aside, with everything in it, and made anew.
bool service_make_token_dir(const std::wstring& dir, ServiceTrust trust, std::string& err) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    const bool have_sd = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                             kServiceTokenDirSddl, SDDL_REVISION_1, &sd, nullptr) && sd;
    if (!have_sd) { err = "cannot build the token-folder security descriptor"; return false; }
    bool ok = false;
    if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES && !trust(dir)) {
        const std::wstring aside = dir + L".untrusted-" + std::to_wstring(GetTickCount64());
        if (!MoveFileExW(dir.c_str(), aside.c_str(), 0)) {
            LocalFree(sd);
            err = "the folder " + wide_to_utf8(dir) + " was not made by an administrator and cannot be moved aside";
            return false;
        }
    }
    SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
    if (CreateDirectoryW(dir.c_str(), &sa)) {
        ok = true;
    } else if (GetLastError() == ERROR_ALREADY_EXISTS && trust(dir)) {
        ok = SetFileSecurityW(dir.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd) != FALSE;
    }
    LocalFree(sd);
    if (!ok) err = "cannot create or protect the folder " + wide_to_utf8(dir);
    return ok;
}

bool service_write_token_file(const std::string& path, const std::string& token, std::string& err,
                              ServiceTrust trust = service_owned_by_admins) {
    const size_t sep = path.find_last_of("\\/");
    if (sep != std::string::npos && sep > 0 &&
        !service_make_token_dir(utf8_to_wide(path.substr(0, sep)), trust, err))
        return false;
    // Create the file WITH its restrictive DACL (SYSTEM + Administrators
    // only) so the token never exists under the inherited ProgramData ACL
    // that grants Builtin Users read (round-4 red-team follow-up).
    const std::wstring wpath = utf8_to_wide(path);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kServiceTokenFileSddl, SDDL_REVISION_1, &sd, nullptr) || !sd) {
        err = "cannot build the token-file security descriptor";
        return false;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, &sa, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LocalFree(sd);
        err = "cannot write " + path;
        return false;
    }
    // CREATE_ALWAYS keeps an existing file's DACL: enforce the restrictive one
    // before any token byte is written (older installs could have a permissive
    // file from before the SDDL fix).
    if (!SetFileSecurityW(wpath.c_str(), DACL_SECURITY_INFORMATION, sd)) {
        CloseHandle(h);
        LocalFree(sd);
        err = "cannot restrict the token file ACL";
        return false;
    }
    DWORD wrote = 0;
    const BOOL okw = WriteFile(h, token.data(), (DWORD)token.size(), &wrote, nullptr) &&
                     wrote == (DWORD)token.size();
    CloseHandle(h);
    LocalFree(sd);
    if (!okw) { err = "cannot write " + path; return false; }
    return true;
}

// Re-apply the SYSTEM+Administrators DACL to an existing token file: startup
// reuses a valid token file without rewriting it, so a file left permissive
// by an older install would otherwise stay readable (R4V3-02).
bool service_secure_token_file(const std::string& path) {
    const std::wstring wpath = utf8_to_wide(path);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            kServiceTokenFileSddl, SDDL_REVISION_1, &sd, nullptr) || !sd) {
        return false;
    }
    const BOOL ok = SetFileSecurityW(wpath.c_str(), DACL_SECURITY_INFORMATION, sd);
    LocalFree(sd);
    return ok != FALSE;
}

// The API token a starting service enforces. A valid token from the service
// Environment (what `service install` stored and the administrator was given)
// always wins; the ProgramData file is only a fallback for a missing or invalid
// one. Review O55-22: a missing file used to count as "cannot be secured", so
// the first start silently replaced the install token with a fresh one.
// Returns an empty string when no token could be established and persisted.
// The file counts only when administrators own both it and its folder.
std::string service_resolve_token(const std::string& env_token, const std::string& tfile,
                                  ServiceTrust trust = service_owned_by_admins) {
    if (service_token_valid(env_token)) {
        // A leftover fallback file from an older install may hold this same
        // token: re-apply its DACL, or remove it if that fails. Never mint.
        const std::wstring wfile = utf8_to_wide(tfile);
        if (GetFileAttributesW(wfile.c_str()) != INVALID_FILE_ATTRIBUTES &&
            !service_secure_token_file(tfile)) {
            DeleteFileW(wfile.c_str());
        }
        return env_token;
    }
    const std::wstring wtoken = utf8_to_wide(tfile);
    const size_t cut = wtoken.find_last_of(L"\\/");
    const bool ours = cut != std::wstring::npos && trust(wtoken.substr(0, cut)) && trust(wtoken);
    std::string token = ours ? service_token_from_file(tfile) : std::string();
    // Could not tighten an inherited permissive ACL: do not trust that token.
    if (!token.empty() && !service_secure_token_file(tfile)) token.clear();
    if (token.empty()) {
        token = service_random_token();
        std::string werr;
        if (!service_write_token_file(tfile, token, werr, trust)) token.clear();
    }
    return token;
}

SERVICE_STATUS_HANDLE g_volundex_svc_handle = nullptr;

SERVICE_STATUS g_volundex_svc_status{};

std::mutex g_volundex_svc_mu;

// Reports a state to the SCM. The control handler (dispatcher thread) and
// ServiceMain both report, so updates are serialised, and nothing follows
// STOPPED: the SCM may already consider the process gone.
bool service_report(DWORD state, DWORD accepted, DWORD checkpoint, DWORD wait_hint,
                    DWORD win32_exit = NO_ERROR, DWORD specific_exit = 0) {
    std::lock_guard<std::mutex> lk(g_volundex_svc_mu);
    if (!g_volundex_svc_handle || g_volundex_svc_status.dwCurrentState == SERVICE_STOPPED) return false;
    g_volundex_svc_status.dwCurrentState = state;
    g_volundex_svc_status.dwControlsAccepted = accepted;
    g_volundex_svc_status.dwCheckPoint = checkpoint;
    g_volundex_svc_status.dwWaitHint = wait_hint;
    g_volundex_svc_status.dwWin32ExitCode = win32_exit;
    g_volundex_svc_status.dwServiceSpecificExitCode = specific_exit;
    return SetServiceStatus(g_volundex_svc_handle, &g_volundex_svc_status) != FALSE;
}

// Must return promptly: the SCM relays this return value to whoever asked for
// the stop. Review O55-21: exiting the process from in here left sc stop and
// Stop-Service with an error although the service did stop.
DWORD WINAPI volundex_service_ctrl(DWORD control, DWORD, LPVOID, LPVOID) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            service_report(SERVICE_STOP_PENDING, 0, 1, kServeStopGraceMs + 2000);
            if (g_serve_stop_event) SetEvent(g_serve_stop_event);
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI volundex_service_main(DWORD argc, LPWSTR* argv) {
    const wchar_t* svc_name =
        (argc > 0 && argv && argv[0] && argv[0][0]) ? argv[0] : kVolundexServiceName;
    g_volundex_svc_status = {};
    g_volundex_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_volundex_svc_handle = RegisterServiceCtrlHandlerExW(svc_name, volundex_service_ctrl, nullptr);
    if (!g_volundex_svc_handle) return;
    service_report(SERVICE_START_PENDING, 0, 1, 5000);

    auto fail_start = [&](DWORD winerr) {
        service_report(SERVICE_STOPPED, 0, 0, 0, ERROR_SERVICE_SPECIFIC_ERROR, winerr);
    };

    g_serve_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_serve_stop_event) {
        fail_start(GetLastError());
        return;
    }

    std::string env_token;
    {
        wchar_t tbuf[4096] = {0};
        const DWORD tn = GetEnvironmentVariableW(L"VOLUNDEX_SERVICE_TOKEN", tbuf, 4096);
        if (tn > 0 && tn < 4096) env_token = service_trim_copy(wide_to_utf8(std::wstring(tbuf, tn)));
    }
    const std::string token = service_resolve_token(env_token, service_token_file_path());
    if (token.empty()) {
        fail_start(ERROR_INVALID_PARAMETER);
        return;
    }
    int port = 8787;
    {
        wchar_t pbuf[32] = {0};
        const DWORD pn = GetEnvironmentVariableW(L"VOLUNDEX_SERVICE_PORT", pbuf, 32);
        if (pn > 0 && pn < 32) {
            const long v = wcstol(pbuf, nullptr, 10);
            if (v >= 1 && v <= 65535) port = (int)v;
        }
    }

    if (!service_report(SERVICE_RUNNING, SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN, 0, 0)) return;

    Args sa;
    sa.command = L"serve";
    sa.opt["bind"].push_back("127.0.0.1");
    sa.opt["port"].push_back(std::to_string(port));
    sa.opt["token"].push_back(token);
    const int rc = cmd_serve(sa);
    service_report(SERVICE_STOPPED, 0, 0, 0, rc == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR, (DWORD)rc);
}

int cmd_service_run() {
    SERVICE_TABLE_ENTRYW table[] = {
        {(LPWSTR)kVolundexServiceName, volundex_service_main},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) {
        const DWORD e = GetLastError();
        if (e == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            fprintf(stderr,
                    "error: `service run` is refused outside the Windows Service Control Manager: "
                    "this is the SCM entry point for the installed \"Volundex\" service, not a console "
                    "command. Install it with `volundex service install --token FILE`, then start it "
                    "with `sc start Volundex`.\n");
        } else {
            fprintf(stderr,
                    "error: `service run` refused: StartServiceCtrlDispatcher failed (Win32 %lu)\n",
                    (unsigned long)e);
        }
        return 2;
    }
    // The service has reported STOPPED. Detached scan threads may still run, so
    // end the process here rather than destroy globals underneath them.
    fflush(nullptr);
    ExitProcess(0);
}

int cmd_service_install(const Args& a) {
    if (!vss_elevated()) {
        fprintf(stderr,
                "error: installing the Volundex service requires administrator privileges "
                "(CreateService needs an elevated shell; Volundex never elevates itself)\n");
        return 2;
    }
    std::string token;
    const bool token_given = a.has("token");
    if (token_given) {
        const std::string tf = a.get("token");
        if (tf.empty()) {
            fprintf(stderr, "error: --token needs a file containing the API token (one line)\n");
            return 2;
        }
        FILE* f = fopen(tf.c_str(), "rb");
        if (!f) {
            fprintf(stderr, "error: cannot read token file %s\n", tf.c_str());
            return 2;
        }
        char buf[2049];
        const size_t got = fread(buf, 1, 2048, f);
        fclose(f);
        token = service_trim_copy(std::string(buf, got));
        if (!service_token_valid(token)) {
            fprintf(stderr,
                    "error: token file %s must contain one non-empty token without whitespace "
                    "(at most 1024 characters)\n", tf.c_str());
            return 2;
        }
    } else {
        token = service_random_token();
    }
    const long long pv = a.has("port") ? a.num("port", 8787) : 8787;
    if (pv < 1 || pv > 65535) {
        fprintf(stderr, "error: --port must be between 1 and 65535 (got %lld)\n", pv);
        return 2;
    }
    const int port = (int)pv;
    const std::wstring exe = current_exe_path();
    if (exe.empty()) {
        fprintf(stderr, "error: cannot determine the running executable's path\n");
        return 2;
    }
    std::wstring canonical_exe;
    const std::string unsafe =
        service_location_unsafe_reason(exe, service_untrusted_sids(), canonical_exe);
    if (!unsafe.empty()) {
        fprintf(stderr,
                "error: refusing to register %s as a LocalSystem service: %s.\n"
                "       A non-administrator could replace it (or plant a DLL beside it) and run as SYSTEM.\n"
                "       Install Volundex with the MSI or the setup (%%ProgramFiles%%\\Volundex) and run\n"
                "       `volundex service install` from that copy.\n",
                wide_to_utf8(exe).c_str(), unsafe.c_str());
        return 2;
    }
    const std::wstring bin = service_binary_path(canonical_exe);

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        const DWORD e = GetLastError();
        fprintf(stderr,
                "error: installing the Volundex service requires administrator privileges "
                "(OpenSCManager failed, Win32 %lu)\n", (unsigned long)e);
        return 2;
    }
    SC_HANDLE existing = OpenServiceW(scm, kVolundexServiceName, SERVICE_QUERY_STATUS);
    if (existing) {
        CloseServiceHandle(existing);
        CloseServiceHandle(scm);
        fprintf(stderr,
                "error: service Volundex is already installed; run `volundex service uninstall` first\n");
        return 2;
    }
    SC_HANDLE svc = CreateServiceW(
        scm, kVolundexServiceName, L"Volundex disk-space scanner (loopback HTTP API)",
        SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        bin.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr);
    if (!svc) {
        const DWORD e = GetLastError();
        CloseServiceHandle(scm);
        fprintf(stderr, "error: cannot create service Volundex (CreateService failed, Win32 %lu)\n",
                (unsigned long)e);
        return 2;
    }

    // Store token/port in the service's Environment value; services.exe
    // reads REG_MULTI_SZ "NAME=value" entries before the process starts.
    bool env_ok = false;
    std::string acl_err;
    {
        HKEY hk = nullptr;
        const wchar_t* key = L"SYSTEM\\CurrentControlSet\\Services\\Volundex";
        // Create with the restrictive DACL already attached: no window where
        // the key inherits the services-key ACL that grants Builtin Users read
        // (round-4 red-team). For a pre-existing key, set the DACL and verify
        // it BEFORE any value is written below.
        PSECURITY_DESCRIPTOR sd = nullptr;
        const bool have_sd = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                                 kServiceKeySddl, SDDL_REVISION_1, &sd, nullptr) && sd;
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = have_sd ? sd : nullptr;
        sa.bInheritHandle = FALSE;
        const LSTATUS st = RegCreateKeyExW(HKEY_LOCAL_MACHINE, key, 0, nullptr, 0,
                                           KEY_SET_VALUE | READ_CONTROL | WRITE_DAC,
                                           have_sd ? &sa : nullptr, &hk, nullptr);
        if (st == ERROR_SUCCESS && hk) {
            const SECURITY_INFORMATION si = (SECURITY_INFORMATION)(
                DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION);
            if (!have_sd || RegSetKeySecurity(hk, si, sd) != ERROR_SUCCESS) {
                acl_err = have_sd
                    ? "RegSetKeySecurity failed (Win32 " +
                      std::to_string((long long)GetLastError()) + ")"
                    : "cannot build the service key security descriptor";
            } else {
                const std::wstring env = service_env_block(token, port);
                const LSTATUS ws = RegSetValueExW(hk, L"Environment", 0, REG_MULTI_SZ,
                                                  (const BYTE*)env.data(),
                                                  (DWORD)(env.size() * sizeof(wchar_t)));
                env_ok = ws == ERROR_SUCCESS;
            }
            RegCloseKey(hk);
        }
        if (sd) LocalFree(sd);
    }
    if (!env_ok) {
        DeleteService(svc);
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        fprintf(stderr,
                "error: service Volundex was created but %s (Win32 %lu); the service was removed again\n",
                acl_err.empty() ? "storing its token/port environment failed" : acl_err.c_str(),
                (unsigned long)(acl_err.empty() ? GetLastError() : 0));
        return 2;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    printf("service Volundex installed\n");
    printf("  binary  %s\n", wide_to_utf8(bin).c_str());
    printf("  listen  http://127.0.0.1:%d/ (loopback only, token required)\n", port);
    if (token_given) {
        printf("  token   stored from the file you gave in the service environment (not echoed)\n");
    } else {
        printf("  token   generated: %s\n", token.c_str());
        printf("          stored in the service environment; pass --token FILE to choose your own\n");
    }
    printf("  start   sc start Volundex   (or: net start Volundex)\n");
    printf("  runs as LocalSystem; scan targets must be readable by that account\n");
    return 0;
}

int cmd_service_uninstall() {
    if (!vss_elevated()) {
        fprintf(stderr,
                "error: removing the Volundex service requires administrator privileges "
                "(DeleteService needs an elevated shell; Volundex never elevates itself)\n");
        return 2;
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        const DWORD e = GetLastError();
        fprintf(stderr, "error: cannot open the Service Control Manager (Win32 %lu)\n",
                (unsigned long)e);
        return 2;
    }
    SC_HANDLE svc = OpenServiceW(scm, kVolundexServiceName,
                                 DELETE | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST) {
            fprintf(stderr, "error: service Volundex is not installed\n");
        } else if (e == ERROR_ACCESS_DENIED) {
            fprintf(stderr, "error: removing the Volundex service requires administrator privileges "
                            "(Win32 5)\n");
        } else {
            fprintf(stderr, "error: cannot open service Volundex (Win32 %lu)\n", (unsigned long)e);
        }
        return 2;
    }
    SERVICE_STATUS st{};
    if (QueryServiceStatus(svc, &st) && st.dwCurrentState != SERVICE_STOPPED) {
        SERVICE_STATUS ctl{};
        ControlService(svc, SERVICE_CONTROL_STOP, &ctl);
        for (int i = 0; i < 50; ++i) {
            Sleep(100);
            if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
        }
    }
    if (!DeleteService(svc)) {
        const DWORD e = GetLastError();
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        fprintf(stderr, "error: cannot remove service Volundex (DeleteService failed, Win32 %lu)\n",
                (unsigned long)e);
        return 2;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    // The ProgramData token file from `service install` goes with the service
    // (it was created SYSTEM+Administrators-only; round-4 follow-up).
    const std::wstring left = utf8_to_wide(service_token_file_path());
    DeleteFileW(left.c_str());
    RemoveDirectoryW(left.substr(0, left.find_last_of(L'\\')).c_str());   // only when nothing else is in it
    printf("service Volundex removed\n");
    return 0;
}

int cmd_service_status(const Args&) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        const DWORD e = GetLastError();
        fprintf(stderr, "error: cannot open the Service Control Manager (Win32 %lu)\n",
                (unsigned long)e);
        return 2;
    }
    SC_HANDLE svc = OpenServiceW(scm, kVolundexServiceName, SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD e = GetLastError();
        CloseServiceHandle(scm);
        if (e == ERROR_SERVICE_DOES_NOT_EXIST) {
            printf("service Volundex: not installed\n");
            return 0;
        }
        fprintf(stderr, "error: cannot open service Volundex (Win32 %lu)\n", (unsigned long)e);
        return 2;
    }
    SERVICE_STATUS st{};
    if (!QueryServiceStatus(svc, &st)) {
        const DWORD e = GetLastError();
        CloseServiceHandle(svc);
        CloseServiceHandle(scm);
        fprintf(stderr, "error: cannot query service Volundex (Win32 %lu)\n", (unsigned long)e);
        return 2;
    }
    const char* state = "unknown";
    switch (st.dwCurrentState) {
        case SERVICE_STOPPED: state = "STOPPED"; break;
        case SERVICE_START_PENDING: state = "START_PENDING"; break;
        case SERVICE_STOP_PENDING: state = "STOP_PENDING"; break;
        case SERVICE_RUNNING: state = "RUNNING"; break;
        case SERVICE_CONTINUE_PENDING: state = "CONTINUE_PENDING"; break;
        case SERVICE_PAUSE_PENDING: state = "PAUSE_PENDING"; break;
        case SERVICE_PAUSED: state = "PAUSED"; break;
    }
    printf("service Volundex: installed, state %s (0x%08lX)\n", state,
           (unsigned long)st.dwCurrentState);
    // Best-effort binary path; not all callers can read the service config.
    SC_HANDLE svc2 = OpenServiceW(scm, kVolundexServiceName, SERVICE_QUERY_CONFIG);
    if (svc2) {
        std::vector<BYTE> buf(8192);
        DWORD needed = 0;
        if (QueryServiceConfigW(svc2, (LPQUERY_SERVICE_CONFIGW)buf.data(), (DWORD)buf.size(),
                                &needed)) {
            auto* cfg = (LPQUERY_SERVICE_CONFIGW)buf.data();
            if (cfg->lpBinaryPathName)
                printf("  binary  %s\n", wide_to_utf8(cfg->lpBinaryPathName).c_str());
            if (cfg->lpDisplayName)
                printf("  name    %s\n", wide_to_utf8(cfg->lpDisplayName).c_str());
        }
        CloseServiceHandle(svc2);
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
}

bool service_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };
    check("service/binary-path",
          service_binary_path(L"C:\\Program Files\\Volundex\\volundex.exe") ==
              L"\"C:\\Program Files\\Volundex\\volundex.exe\" service run",
          wide_to_utf8(service_binary_path(L"C:\\Program Files\\Volundex\\volundex.exe")));
    check("service/verb",
          service_verb("INSTALL") == "install" && service_verb(" Uninstall ") == "uninstall" &&
              service_verb("status") == "status" && service_verb("run") == "run" &&
              service_verb("bogus").empty(),
          service_verb("bogus"));
    check("service/token-valid",
          service_token_valid("abc-123_XYZ") && !service_token_valid("") &&
              !service_token_valid("a b") && !service_token_valid("a\nb") &&
              !service_token_valid(std::string(1025, 'x')));
    // O55-07: the service binary's location must not be writable by a
    // non-administrator. Synthetic descriptors pin the evaluator's rules.
    {
        std::vector<std::vector<BYTE>> u;
        auto addsid = [&](const wchar_t* s) {
            PSID sid = nullptr;
            if (ConvertStringSidToSidW(s, &sid) && sid) {
                u.push_back(service_sid_bytes(sid));
                LocalFree(sid);
            }
        };
        addsid(L"S-1-5-32-545");
        addsid(L"S-1-5-11");
        addsid(L"S-1-1-0");
        addsid(L"S-1-5-21-1000-2000-3000-1001");
        auto verdict = [&](const wchar_t* sddl, DWORD mask) -> std::string {
            PSECURITY_DESCRIPTOR sd = nullptr;
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd,
                                                                      nullptr) || !sd) {
                return "<sddl parse failed>";
            }
            std::string r = service_sd_unsafe_reason(sd, u, mask);
            LocalFree(sd);
            return r;
        };
        const std::string admin_only =
            verdict(L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;0x1200a9;;;BU)", kSvcUnsafeOnExeDir);
        check("service/location-admin-only-ok", admin_only.empty(), admin_only);
        const std::string user_full =
            verdict(L"O:BAD:(A;;FA;;;SY)(A;;FA;;;S-1-5-21-1000-2000-3000-1001)", kSvcUnsafeOnExe);
        check("service/location-user-writable-refused",
              user_full.rfind("grants S-1-5-21-1000-2000-3000-1001", 0) == 0, user_full);
        const std::string owned =
            verdict(L"O:S-1-5-21-1000-2000-3000-1001D:P(A;;FA;;;SY)", kSvcUnsafeOnExe);
        check("service/location-user-owner-refused", owned.rfind("owned by", 0) == 0, owned);
        const std::string generic = verdict(L"O:BAD:(A;;GW;;;BU)", kSvcUnsafeOnExe);
        check("service/location-generic-write-mapped",
              !generic.empty() && generic != "<sddl parse failed>", generic);
        // A volume root's usual shape: Authenticated Users may create folders
        // (0x4) and hold Modify only inherit-only - neither replaces a child.
        const std::string root = verdict(
            L"O:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICIIO;SDGXGWGR;;;AU)(A;;0x4;;;AU)",
            kSvcUnsafeOnAncestor);
        check("service/location-root-shape-ok", root.empty(), root);
        const std::string plant = verdict(L"O:BAD:P(A;;FA;;;SY)(A;;0x2;;;AU)", kSvcUnsafeOnExeDir);
        check("service/location-dll-plant-refused", !plant.empty() && plant != "<sddl parse failed>",
              plant);
        const std::string nulldacl = verdict(L"O:BAD:NO_ACCESS_CONTROL", kSvcUnsafeOnExe);
        check("service/location-null-dacl-refused",
              !nulldacl.empty() && nulldacl != "<sddl parse failed>", nulldacl);
    }
    // The same check through the real walker: %TEMP% belongs to this user, so
    // a file there is refused; System32's cmd.exe passes.
    {
        const auto live = service_untrusted_sids();
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring f = std::wstring(tmp) + L"volundex-selftest-svcloc-" +
                               std::to_wstring(GetCurrentProcessId()) + L".exe";
        HANDLE fh = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
        std::wstring canon;
        const std::string temp_why = service_location_unsafe_reason(f, live, canon);
        DeleteFileW(f.c_str());
        check("service/location-live-temp-refused", !temp_why.empty() && canon.empty(), temp_why);
        wchar_t sys[MAX_PATH] = {0};
        const UINT sn = GetSystemDirectoryW(sys, MAX_PATH);
        const std::wstring cmd = std::wstring(sys, sn) + L"\\cmd.exe";
        const std::string sys_why = service_location_unsafe_reason(cmd, live, canon);
        check("service/location-live-system32-ok", sn > 0 && sys_why.empty() && !canon.empty(),
              sys_why.empty() ? wide_to_utf8(canon) : sys_why);
    }
    // The service-key DACL (round 4): protected, SYSTEM + Administrators only.
    // The elevated RegSetKeySecurity success path is UNVERIFIED here; the
    // constant at least has to parse into a real security descriptor.
    {
        PSECURITY_DESCRIPTOR ksd = nullptr;
        const bool kparsed = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                                 kServiceKeySddl, SDDL_REVISION_1, &ksd, nullptr) && ksd;
        if (ksd) LocalFree(ksd);
        check("service/key-sddl",
              std::wstring(kServiceKeySddl) == L"D:P(A;;GA;;;SY)(A;;GA;;;BA)" && kparsed,
              wide_to_utf8(kServiceKeySddl));
    }
    // The token-file fallback SDDL is a named constant, parses, and is
    // actually applied to a file created through service_write_token_file.
    {
        PSECURITY_DESCRIPTOR tsd = nullptr;
        const bool tparsed = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                                 kServiceTokenFileSddl, SDDL_REVISION_1, &tsd, nullptr) && tsd;
        if (tsd) LocalFree(tsd);
        check("service/token-file-sddl",
              std::wstring(kServiceTokenFileSddl) == L"D:P(A;;FA;;;SY)(A;;FA;;;BA)" && tparsed,
              wide_to_utf8(kServiceTokenFileSddl));
    }
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring sdir = std::wstring(tmp) + L"volundex-selftest-service-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring spath = sdir + L"\\token.txt";
        std::string werr;
        const bool written = service_write_token_file(
            wide_to_utf8(spath), "selftest-service-token", werr, [](const std::wstring&) { return true; });
        std::string got_sddl;
        if (written) {
            PSECURITY_DESCRIPTOR fsd = nullptr;
            if (GetNamedSecurityInfoW(spath.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &fsd) == ERROR_SUCCESS &&
                fsd) {
                LPWSTR txt = nullptr;
                if (ConvertSecurityDescriptorToStringSecurityDescriptorW(
                        fsd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &txt, nullptr) &&
                    txt) {
                    got_sddl = wide_to_utf8(txt);
                    LocalFree(txt);
                }
            }
            if (fsd) LocalFree(fsd);
        }
        check("service/token-file-dacl",
              written && got_sddl.find("D:P") != std::string::npos &&
                  got_sddl.find("FA;;;SY") != std::string::npos &&
                  got_sddl.find("FA;;;BA") != std::string::npos &&
                  got_sddl.find(";;;BU") == std::string::npos &&
                  got_sddl.find(";;;WD") == std::string::npos &&
                  got_sddl.find(";;;AU") == std::string::npos,
              written ? got_sddl : werr);
        DeleteFileW(spath.c_str());
        RemoveDirectoryW(sdir.c_str());
    }
    // An existing token file with a permissive DACL (older installs) must be
    // re-secured before the token bytes are replaced: CREATE_ALWAYS keeps the
    // old DACL, so service_write_token_file calls SetFileSecurityW first.
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring sdir = std::wstring(tmp) + L"volundex-selftest-service2-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring spath = sdir + L"\\token.txt";
        std::string werr;
        const bool first = service_write_token_file(
            wide_to_utf8(spath), "selftest-service-token", werr, [](const std::wstring&) { return true; });
        bool loosened = false;
        if (first) {
            PSECURITY_DESCRIPTOR wide_sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;;FA;;;WD)(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &wide_sd,
                    nullptr) &&
                wide_sd) {
                loosened = SetFileSecurityW(spath.c_str(), DACL_SECURITY_INFORMATION, wide_sd) !=
                           FALSE;
                LocalFree(wide_sd);
            }
        }
        const bool rewritten =
            first && loosened &&
            service_write_token_file(wide_to_utf8(spath), "selftest-service-token-2", werr, [](const std::wstring&) { return true; });
        std::string got_sddl;
        if (rewritten) {
            PSECURITY_DESCRIPTOR fsd = nullptr;
            if (GetNamedSecurityInfoW(spath.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &fsd) == ERROR_SUCCESS &&
                fsd) {
                LPWSTR txt = nullptr;
                if (ConvertSecurityDescriptorToStringSecurityDescriptorW(
                        fsd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &txt, nullptr) &&
                    txt) {
                    got_sddl = wide_to_utf8(txt);
                    LocalFree(txt);
                }
            }
            if (fsd) LocalFree(fsd);
        }
        check("service/token-file-dacl-existing",
              rewritten && got_sddl.find("D:P") != std::string::npos &&
                  got_sddl.find("FA;;;SY") != std::string::npos &&
                  got_sddl.find("FA;;;BA") != std::string::npos &&
                  got_sddl.find(";;;WD") == std::string::npos &&
                  got_sddl.find(";;;BU") == std::string::npos,
              rewritten ? got_sddl : werr);
        DeleteFileW(spath.c_str());
        RemoveDirectoryW(sdir.c_str());
    }
    // Service startup reuses an existing valid token file without rewriting
    // it; service_secure_token_file() must re-apply SYSTEM+Administrators to
    // any inherited permissive DACL (R4V3-02).
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring sdir = std::wstring(tmp) + L"volundex-selftest-service3-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring spath = sdir + L"\\token.txt";
        std::string werr;
        const bool first = service_write_token_file(
            wide_to_utf8(spath), "selftest-service-token", werr, [](const std::wstring&) { return true; });
        bool loosened = false;
        if (first) {
            PSECURITY_DESCRIPTOR wide_sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;;FA;;;WD)(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &wide_sd,
                    nullptr) &&
                wide_sd) {
                loosened = SetFileSecurityW(spath.c_str(), DACL_SECURITY_INFORMATION, wide_sd) !=
                           FALSE;
                LocalFree(wide_sd);
            }
        }
        const bool resecured = first && loosened && service_secure_token_file(wide_to_utf8(spath));
        std::string got_sddl;
        if (resecured) {
            PSECURITY_DESCRIPTOR fsd = nullptr;
            if (GetNamedSecurityInfoW(spath.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, nullptr, nullptr, &fsd) == ERROR_SUCCESS &&
                fsd) {
                LPWSTR txt = nullptr;
                if (ConvertSecurityDescriptorToStringSecurityDescriptorW(
                        fsd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &txt, nullptr) &&
                    txt) {
                    got_sddl = wide_to_utf8(txt);
                    LocalFree(txt);
                }
            }
            if (fsd) LocalFree(fsd);
        }
        check("service/token-file-dacl-resecured-existing",
              resecured && got_sddl.find("D:P") != std::string::npos &&
                  got_sddl.find("FA;;;SY") != std::string::npos &&
                  got_sddl.find("FA;;;BA") != std::string::npos &&
                  got_sddl.find(";;;WD") == std::string::npos &&
                  got_sddl.find(";;;BU") == std::string::npos &&
                  got_sddl.find(";;;AU") == std::string::npos,
              resecured ? got_sddl : werr);
        DeleteFileW(spath.c_str());
        RemoveDirectoryW(sdir.c_str());
    }
    // Anybody may make a folder in %ProgramData%. One that was there first, with
    // a token its maker knows, must be neither used nor lost.
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring trap = std::wstring(tmp) + L"volundex-selftest-trap-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring planted = trap + L"\\token.txt";
        CreateDirectoryW(trap.c_str(), nullptr);
        HANDLE h = CreateFileW(planted.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD done = 0;
            WriteFile(h, "known-to-attacker", 17, &done, nullptr);
            CloseHandle(h);
        }
        const std::string got = service_resolve_token("", wide_to_utf8(planted),
                                                      [](const std::wstring&) { return false; });
        std::wstring aside;
        WIN32_FIND_DATAW fd{};
        const HANDLE ff = FindFirstFileW((trap + L".untrusted-*").c_str(), &fd);
        if (ff != INVALID_HANDLE_VALUE) {
            aside = std::wstring(tmp) + fd.cFileName;
            FindClose(ff);
        }
        check("service/planted-token-not-used", got.size() == 32 && got != "known-to-attacker",
              got.empty() ? "no token" : "a new one was made");
        check("service/planted-folder-moved-aside",
              !aside.empty() && GetFileAttributesW((aside + L"\\token.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
        for (const std::wstring& d : {trap, aside}) {
            if (d.empty()) continue;
            DeleteFileW((d + L"\\token.txt").c_str());
            RemoveDirectoryW(d.c_str());
        }
        wchar_t sys[MAX_PATH] = {0};
        GetSystemDirectoryW(sys, MAX_PATH);
        bool user_dir = false;
        if (!policy_process_elevated()) {        // an administrator's folders do belong to Administrators
            CreateDirectoryW(trap.c_str(), nullptr);
            user_dir = service_owned_by_admins(trap);
            RemoveDirectoryW(trap.c_str());
        }
        check("service/owner-decides-trust", service_owned_by_admins(sys) && !user_dir);
    }
    // O55-22: the token `service install` stored is the one enforced; the file
    // is only read or minted when the Environment has none.
    {
        wchar_t tmp[MAX_PATH] = {0};
        GetTempPathW(MAX_PATH, tmp);
        const std::wstring sdir = std::wstring(tmp) + L"volundex-selftest-service4-" +
                                  std::to_wstring(GetCurrentProcessId());
        const std::wstring spath = sdir + L"\\token.txt";
        const std::string tfile = wide_to_utf8(spath);
        auto exists = [](const std::wstring& w) {
            return GetFileAttributesW(w.c_str()) != INVALID_FILE_ATTRIBUTES;
        };
        // The owner may rewrite the DACL of a SYSTEM+Administrators-only file,
        // which is how an unelevated selftest gets to read it back.
        auto read_back = [&]() {
            PSECURITY_DESCRIPTOR open_sd = nullptr;
            if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    L"D:(A;;FA;;;WD)", SDDL_REVISION_1, &open_sd, nullptr) && open_sd) {
                SetFileSecurityW(spath.c_str(), DACL_SECURITY_INFORMATION, open_sd);
                LocalFree(open_sd);
            }
            return service_token_from_file(tfile);
        };
        const std::string first = service_resolve_token("install-token-1", tfile);
        check("service/token-install-kept-at-first-start",
              first == "install-token-1" && !exists(sdir) && !exists(spath),
              first == "install-token-1" ? "no fallback file created" : "token was replaced");
        const ServiceTrust any = [](const std::wstring&) { return true; };   // these files are ours
        const std::string minted = service_resolve_token("", tfile, any);
        const std::string stored = read_back();
        check("service/token-fallback-minted-and-stored",
              service_token_valid(minted) && minted.size() == 32 && stored == minted);
        check("service/token-fallback-file-reused",
              service_resolve_token("not a valid token", tfile, any) == minted);
        const std::string over = service_resolve_token("install-token-2", tfile);
        check("service/token-install-wins-over-file",
              over == "install-token-2" && read_back() == minted);
        DeleteFileW(spath.c_str());
        RemoveDirectoryW(sdir.c_str());
    }
    // O55-21: the control handler answers the SCM and leaves the process alone
    // (it used to exit right here, which would end this selftest).
    {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE saved = g_serve_stop_event;
        g_serve_stop_event = ev;
        const DWORD answered = volundex_service_ctrl(SERVICE_CONTROL_STOP, 0, nullptr, nullptr);
        const bool signalled = ev && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0;
        g_serve_stop_event = saved;
        if (ev) CloseHandle(ev);
        check("service/stop-handler-returns-and-signals",
              answered == NO_ERROR && signalled &&
                  volundex_service_ctrl(SERVICE_CONTROL_PAUSE, 0, nullptr, nullptr) ==
                      ERROR_CALL_NOT_IMPLEMENTED);
    }
    // Stopping drains an idle server, and is bounded when a request is stuck.
    {
        auto idle = std::make_shared<HttpServer>();
        std::string serr;
        const bool up = idle->start("127.0.0.1", 0, serr);
        std::weak_ptr<HttpServer> idle_ref = idle;
        const bool drained = up && serve_stop_bounded(std::move(idle), 10000);
        check("service/stop-drains-idle-server", drained, serr);
    }
    {
        auto busy = std::make_shared<HttpServer>();
        std::promise<void> entered_p, release_p;
        std::future<void> entered = entered_p.get_future();
        std::shared_future<void> release = release_p.get_future().share();
        busy->route("GET", "/stuck", [&entered_p, release](const Request&, Response& res) {
            entered_p.set_value();
            release.wait();
            res.body = "{}";
        });
        std::string serr;
        bool entered_ok = false, drained = true;
        long long waited = -1;
        std::weak_ptr<HttpServer> ref = busy;
        WSADATA wsa{};
        const bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
        SOCKET c = INVALID_SOCKET;
        if (wsa_ok && busy->start("127.0.0.1", 0, serr)) {
            c = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in sa{};
            sa.sin_family = AF_INET;
            sa.sin_port = htons((u_short)busy->port());
            sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            const std::string rq = "GET /stuck HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
            if (c != INVALID_SOCKET && ::connect(c, (sockaddr*)&sa, sizeof sa) == 0 &&
                ::send(c, rq.data(), (int)rq.size(), 0) == (int)rq.size()) {
                entered_ok = entered.wait_for(std::chrono::seconds(10)) == std::future_status::ready;
            }
            const ULONGLONG t0 = GetTickCount64();
            drained = serve_stop_bounded(std::move(busy), 200);
            waited = (long long)(GetTickCount64() - t0);
        }
        release_p.set_value();
        // The stop thread owns the server now; it must let go once unblocked.
        for (int i = 0; i < 1000 && !ref.expired(); ++i) {
            busy.reset();
            Sleep(10);
        }
        if (c != INVALID_SOCKET) closesocket(c);
        if (wsa_ok) WSACleanup();
        check("service/stop-bounded-with-stuck-request",
              entered_ok && !drained && waited >= 0 && waited < 5000 && ref.expired(),
              "returned after " + std::to_string(waited) + " ms");
    }
    {
        const std::wstring env = service_env_block("tok", 8787);
        const std::wstring want = L"VOLUNDEX_SERVICE_TOKEN=tok";
        bool found_token = false, found_port = false;
        // REG_MULTI_SZ: "NAME=value\0NAME=value\0\0"
        const bool dbl_nul = env.size() >= 2 && env[env.size() - 1] == L'\0' &&
                             env[env.size() - 2] == L'\0';
        size_t pos = 0;
        while (pos < env.size()) {
            size_t end = env.find(L'\0', pos);
            if (end == std::wstring::npos || end == pos) break;
            const std::wstring one = env.substr(pos, end - pos);
            if (one == want) found_token = true;
            if (one == L"VOLUNDEX_SERVICE_PORT=8787") found_port = true;
            pos = end + 1;
        }
        check("service/env-block", found_token && found_port && dbl_nul);
    }
    return all;
}

int cmd_service(const Args& a) {
    const std::string sub = a.path.empty() ? std::string() : service_verb(wide_to_utf8(a.path));
    if (sub.empty()) {
        fprintf(stderr, "error: service needs a subcommand: install [--token FILE] [--port N] | "
                        "uninstall | status | run (got \"%s\")\n",
                a.path.empty() ? "" : wide_to_utf8(a.path).c_str());
        return 2;
    }
    if (sub == "run") return cmd_service_run();
    if (sub == "status") return cmd_service_status(a);
    if (sub == "install") {
        if (read_only_mode(a)) return readonly_refuse("installing the Volundex service");
        return cmd_service_install(a);
    }
    if (read_only_mode(a)) return readonly_refuse("removing the Volundex service");
    return cmd_service_uninstall();
}

} // namespace volundex::cli
