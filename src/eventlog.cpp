// Volundex - Windows Event Log error reporting and fleet diagnostics
// SPDX-License-Identifier: Apache-2.0
//
// advapi32 only (already imported by the project); no new dependency. Every
// registry access is read-only except eventlog_register_source(), which needs
// an elevated shell and says exactly why when the OS refuses.
#include "eventlog.h"
#include "common.h"

#include <windows.h>

#include <cstdio>
#include <cctype>

namespace volundex {

namespace {

// The registry home of an event source. A source exists when this key exists.
const wchar_t* kEventLogKey =
    L"SYSTEM\\CurrentControlSet\\Services\\EventLog\\Application\\";

std::wstring source_key(const std::wstring& app) {
    return std::wstring(kEventLogKey) + app;
}

// ---- module state: one open session per process ---------------------------

std::wstring g_app;             // source name of the open session
HANDLE g_handle = nullptr;      // from RegisterEventSourceW
bool g_registered = false;      // does Event Viewer know the source?
std::string g_last_error;       // Win32 reason of the last refusal

void note_error(const char* what, DWORD win32) {
    char buf[96];
    snprintf(buf, sizeof buf, "%s failed (Win32 %lu)", what, (unsigned long)win32);
    g_last_error = buf;
}

// Throwaway probe: can this process create a file in dir? The file is deleted
// again immediately, so the data directory is untouched apart from a moment.
bool dir_writable(const std::wstring& dir) {
    const std::wstring probe = dir + L"\\.volundex-write-probe";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    DeleteFileW(probe.c_str());
    return true;
}

// Win32 service state by name: "running", "stopped", the raw state name, or
// "not installed". A missing service manager means the answer is honest too.
std::string service_state(const wchar_t* name) {
    SC_HANDLE mgr = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!mgr) return "service manager unavailable";
    SC_HANDLE svc = OpenServiceW(mgr, name, SERVICE_QUERY_STATUS);
    if (!svc) {
        const DWORD e = GetLastError();
        CloseServiceHandle(mgr);
        return e == ERROR_SERVICE_DOES_NOT_EXIST ? "not installed"
                                                 : "state unknown (Win32 " +
                                                       std::to_string(e) + ")";
    }
    SERVICE_STATUS st{};
    std::string out;
    if (QueryServiceStatus(svc, &st)) {
        switch (st.dwCurrentState) {
            case SERVICE_RUNNING:          out = "running"; break;
            case SERVICE_STOPPED:          out = "stopped"; break;
            case SERVICE_START_PENDING:    out = "starting"; break;
            case SERVICE_STOP_PENDING:     out = "stopping"; break;
            case SERVICE_CONTINUE_PENDING: out = "resuming"; break;
            case SERVICE_PAUSE_PENDING:    out = "pausing"; break;
            case SERVICE_PAUSED:           out = "paused"; break;
            default:                       out = "state " + std::to_string(st.dwCurrentState);
        }
    } else {
        out = "state unknown (Win32 " + std::to_string(GetLastError()) + ")";
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(mgr);
    return out;
}

// Is the service barred from starting? False when that cannot be read.
// True only when Windows said so: the service exists and may be started. A
// state that could not be read is not a yes.
bool service_may_start(const wchar_t* name) {
    SC_HANDLE mgr = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!mgr) return false;
    bool may = false;
    if (SC_HANDLE svc = OpenServiceW(mgr, name, SERVICE_QUERY_CONFIG)) {
        alignas(QUERY_SERVICE_CONFIGW) BYTE buf[8192];  // the documented maximum
        DWORD need = 0;
        if (QueryServiceConfigW(svc, (QUERY_SERVICE_CONFIGW*)buf, sizeof buf, &need))
            may = ((QUERY_SERVICE_CONFIGW*)buf)->dwStartType != SERVICE_DISABLED;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(mgr);
    return may;
}

} // namespace

// ------------------------------------------------------------- registration

bool eventlog_source_registered(const std::string& app_name) {
    if (app_name.empty()) return false;
    HKEY k = nullptr;
    const LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                                  source_key(utf8_to_wide(app_name)).c_str(),
                                  0, KEY_READ | KEY_WOW64_64KEY, &k);
    if (rc == ERROR_SUCCESS) {
        RegCloseKey(k);
        return true;
    }
    return false;
}

bool eventlog_register_source(const std::string& app_name, std::string& err) {
    if (app_name.empty()) {
        err = "eventlog_register_source: a source name is required";
        return false;
    }
    wchar_t exe[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);

    HKEY k = nullptr;
    const DWORD rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                                     source_key(utf8_to_wide(app_name)).c_str(), 0,
                                     nullptr, REG_OPTION_NON_VOLATILE,
                                     KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k,
                                     nullptr);
    if (rc != ERROR_SUCCESS) {
        err = "cannot create HKLM\\" + wide_to_utf8(source_key(utf8_to_wide(app_name))) +
              " (Win32 " + std::to_string(rc) + "); an elevated shell is required -"
              " run `volundex --register-source` from an administrator prompt";
        return false;
    }
    const std::wstring exe_w(exe);
    const DWORD types = EVENTLOG_ERROR_TYPE | EVENTLOG_WARNING_TYPE |
                        EVENTLOG_INFORMATION_TYPE;   // 7
    const bool ok =
        RegSetValueExW(k, L"EventMessageFile", 0, REG_SZ,
                       (const BYTE*)exe_w.c_str(),
                       (DWORD)((exe_w.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS &&
        RegSetValueExW(k, L"TypesSupported", 0, REG_DWORD,
                       (const BYTE*)&types, sizeof types) == ERROR_SUCCESS;
    RegCloseKey(k);
    if (!ok) {
        err = "created the source key but could not set its values (Win32 " +
              std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- pure text

std::string eventlog_compose_message(bool registered, const std::string& app_name,
                                     const std::string& message) {
    if (registered) return message;
    std::string notice = " (event source ";
    if (!app_name.empty()) notice += "'" + app_name + "' ";
    notice += "not registered, run `volundex --register-source` once as administrator)";
    return message + notice;
}

bool eventlog_level_from_string(const std::string& s, EventLevel& out, std::string& err) {
    std::string low;
    low.reserve(s.size());
    for (char c : s) low += (char)towlower((unsigned char)c);
    if (low == "error")               out = EventLevel::Error;
    else if (low == "warning")        out = EventLevel::Warning;
    else if (low == "info")           out = EventLevel::Information;
    else if (low == "information")    out = EventLevel::Information;
    else {
        err = "expected error, warning or info (got '" + s + "')";
        return false;
    }
    return true;
}

std::string eventlog_level_name(EventLevel level) {
    switch (level) {
        case EventLevel::Error:       return "error";
        case EventLevel::Warning:     return "warning";
        default:                      return "info";
    }
}

// ---------------------------------------------------------------- write path

bool eventlog_open(const std::string& app_name) {
    if (g_handle) {
        DeregisterEventSource(g_handle);
        g_handle = nullptr;
    }
    g_app.clear();
    g_registered = false;
    g_last_error.clear();
    if (app_name.empty()) {
        g_last_error = "eventlog_open: a source name is required";
        return false;
    }
    g_app = utf8_to_wide(app_name);
    g_registered = eventlog_source_registered(app_name);
    g_handle = RegisterEventSourceW(nullptr, g_app.c_str());
    if (!g_handle) {
        note_error("RegisterEventSourceW", GetLastError());
        g_app.clear();
        return false;
    }
    return true;
}

bool eventlog_write(EventLevel level, unsigned code, const std::string& message) {
    if (!g_handle && !eventlog_open("Volundex")) return false;

    WORD type;
    switch (level) {
        case EventLevel::Error:   type = EVENTLOG_ERROR_TYPE; break;
        case EventLevel::Warning: type = EVENTLOG_WARNING_TYPE; break;
        default:                  type = EVENTLOG_INFORMATION_TYPE; break;
    }

    const std::string text = eventlog_compose_message(g_registered, wide_to_utf8(g_app), message);
    const std::wstring wtext = utf8_to_wide(text);
    const wchar_t* strings[1] = {wtext.c_str()};
    if (!ReportEventW(g_handle, type, 0, (DWORD)code, nullptr, 1, 0, strings, nullptr)) {
        note_error("ReportEventW", GetLastError());
        return false;
    }
    return true;
}

void eventlog_close() {
    if (g_handle) DeregisterEventSource(g_handle);
    g_handle = nullptr;
    g_app.clear();
    g_registered = false;
}

std::string eventlog_last_error() { return g_last_error; }

// ------------------------------------------------------- fleet diagnostics

Diagnostics diagnostics_collect() {
    Diagnostics d;

    // Elevation decides MFT, VSS and source registration; the token knows.
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION el{};
        DWORD sz = sizeof el;
        if (GetTokenInformation(tok, TokenElevation, &el, sz, &sz))
            d.elevated = el.TokenIsElevated != 0;
        CloseHandle(tok);
    }

    d.vss_state = service_state(L"VSS");
    // Demand-started: idle ("stopped") is its normal state, disabled is not.
    d.vss_available = service_may_start(L"VSS");

    // The one directory Volundex is allowed to write to must accept a write.
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    std::wstring dir;
    if (local) dir = std::wstring(local) + L"\\Volundex";
    else       dir = std::wstring(L".");   // honest fallback: probe the cwd
    CreateDirectoryW(dir.c_str(), nullptr);   // no-op when it exists
    d.data_dir = wide_to_utf8(dir);
    d.data_dir_writable = dir_writable(dir);

    // Scan history is the fleet's continuity record; its size is a health row.
    const std::string hist = history_path_utf8();
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (GetFileAttributesExW(utf8_to_wide(hist).c_str(), GetFileExInfoStandard, &fad)) {
        d.history_present = true;
        d.history_bytes = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    }

    d.event_source = "Volundex";
    d.event_source_registered = eventlog_source_registered(d.event_source);
    return d;
}

std::string diagnostics_json(const Diagnostics& d) {
    std::string o = "{";
    o += "\"elevated\":";      o += d.elevated ? "true" : "false"; o += ",";
    o += "\"vss_available\":"; o += d.vss_available ? "true" : "false"; o += ",";
    o += "\"vss_state\":\"" + Json::esc(d.vss_state) + "\",";
    o += "\"data_dir\":\"" + Json::esc(d.data_dir) + "\",";
    o += "\"data_dir_writable\":"; o += d.data_dir_writable ? "true" : "false"; o += ",";
    o += "\"history_present\":"; o += d.history_present ? "true" : "false"; o += ",";
    o += "\"history_bytes\":" + std::to_string(d.history_bytes) + ",";
    o += "\"event_source\":\"" + Json::esc(d.event_source) + "\",";
    o += "\"event_source_registered\":"; o += d.event_source_registered ? "true" : "false";
    o += "}";
    return o;
}

// ------------------------------------------------------------------- selftest

bool eventlog_selftest(std::string& report) {
    bool ok = true;
    {
        // A Windows path holds backslashes: unescaped, "C:\\Users" became the
        // escape \\U and no strict parser accepted the document.
        Diagnostics d;
        d.data_dir = "C:\\Users\\x \"y\"";
        d.vss_state = "stopped";
        d.event_source = "Volundex";
        const std::string doc = diagnostics_json(d);
        const bool good = doc.find("\"data_dir\":\"C:\\\\Users\\\\x \\\"y\\\"\"") != std::string::npos;
        report += std::string(good ? "PASS " : "FAIL ") + "eventlog/diag-json-escaped  (" + doc + ")\n";
        ok = ok && good;
    }
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };

    // The fallback notice is the contract with the fleet admin: the message is
    // kept AND the fix is named, in one line they can paste into a ticket.
    {
        const std::string msg = "scan of C:\\ failed: access denied";
        const std::string plain = eventlog_compose_message(true, "Volundex", msg);
        check("eventlog/compose-registered", plain == msg, plain);
        const std::string fall = eventlog_compose_message(false, "Volundex", msg);
        check("eventlog/compose-fallback",
              fall.size() > msg.size() && fall.compare(0, msg.size(), msg) == 0 &&
                  fall.find("not registered") != std::string::npos &&
                  fall.find("installer") == std::string::npos &&  // neither one does it
                  fall.find("--register-source") != std::string::npos &&
                  fall.find("Volundex") != std::string::npos,
              fall);
        // An empty application name must not produce "''" noise in the notice.
        const std::string none = eventlog_compose_message(false, "", msg);
        check("eventlog/compose-no-name", none.find("source ''") == std::string::npos, none);
    }

    // Event Viewer finds an entry's text through the exe's own message table.
    // Without one a registered source still showed "the description cannot be
    // found", so every id Volundex writes must render its text, unchanged.
    {
        std::string bad;
        for (const unsigned id : {kEventScanFailed, kEventAudit}) {
            const wchar_t* want = L"scan failed: 100% of C:\\%1 (x)";
            DWORD_PTR args[1] = {(DWORD_PTR)want};
            wchar_t got[256] = {};
            const DWORD n = FormatMessageW(
                FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_ARGUMENT_ARRAY,
                GetModuleHandleW(nullptr), id, 0, got, 256, (va_list*)args);
            if (n == 0 || std::wstring(got) != std::wstring(want) + L"\r\n")
                bad += std::to_string(id) + " -> '" + wide_to_utf8(got) + "' ";
        }
        check("eventlog/message-table-renders", bad.empty(), bad);
    }

    // Level mapping: the three names and their case-insensitive acceptance.
    {
        EventLevel lv = EventLevel::Error;
        std::string err;
        const bool e = eventlog_level_from_string("Error", lv, err) && lv == EventLevel::Error;
        const bool w = eventlog_level_from_string("WARNING", lv, err) && lv == EventLevel::Warning;
        const bool i = eventlog_level_from_string("info", lv, err) && lv == EventLevel::Information;
        const bool inf = eventlog_level_from_string("Information", lv, err) &&
                         lv == EventLevel::Information;
        check("eventlog/level-names", e && w && i && inf, err);
        const bool bad = !eventlog_level_from_string("verbose", lv, err) &&
                         err.find("expected error, warning or info") != std::string::npos;
        check("eventlog/level-refusal", bad, err);
        check("eventlog/level-to-name",
              eventlog_level_name(EventLevel::Error) == "error" &&
                  eventlog_level_name(EventLevel::Warning) == "warning" &&
                  eventlog_level_name(EventLevel::Information) == "info");
    }

    // Registration check against the live registry: one source the OS itself
    // registered must read as registered, a made-up one must not. Enumerating
    // keeps the test off a hard-coded name that could vanish in a service pack.
    {
        bool found_source = false, positive_ok = false;
        HKEY app = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                          L"SYSTEM\\CurrentControlSet\\Services\\EventLog\\Application",
                          0, KEY_READ | KEY_WOW64_64KEY, &app) == ERROR_SUCCESS) {
            DWORD subkeys = 0, maxlen = 0;
            if (RegQueryInfoKeyW(app, nullptr, nullptr, nullptr, &subkeys, &maxlen,
                                 nullptr, nullptr, nullptr, nullptr, nullptr,
                                 nullptr) == ERROR_SUCCESS && subkeys > 0) {
                std::wstring name(maxlen + 1, L'\0');
                DWORD len = (DWORD)name.size();
                if (RegEnumKeyExW(app, 0, &name[0], &len, nullptr, nullptr, nullptr,
                                  nullptr) == ERROR_SUCCESS) {
                    found_source = true;
                    positive_ok = eventlog_source_registered(wide_to_utf8(name.c_str()));
                }
            }
            RegCloseKey(app);
        }
        check("eventlog/registered-source", found_source && positive_ok);
        check("eventlog/unregistered-source", !eventlog_source_registered("Volundex Selftest No Such Source"));
        check("eventlog/empty-source", !eventlog_source_registered(""));
    }

    // The live diagnostics fields must at least be populated and consistent.
    // Nothing here writes to the event log; the probe file lives inside
    // %LOCALAPPDATA%\Volundex and is deleted before the call returns.
    {
        const Diagnostics d = diagnostics_collect();
        check("eventlog/doctor-fields",
              !d.data_dir.empty() && !d.vss_state.empty() && !d.event_source.empty(),
              diagnostics_json(d));
        check("eventlog/doctor-consistency",
              (!d.vss_available || d.vss_state != "not installed") &&
                  (!d.history_present || d.history_bytes > 0),
              diagnostics_json(d));
        // The source this module would use is "Volundex" and the doctor must say
        // exactly that, so an admin can look up the same name.
        check("eventlog/doctor-source-name",
              d.event_source == "Volundex" &&
                  d.event_source_registered == eventlog_source_registered("Volundex"),
              diagnostics_json(d));
    }

    return ok;
}

} // namespace volundex
