// Volundex - local and remote SMB share enumeration (NetShareEnum)
// SPDX-License-Identifier: Apache-2.0
//
// Read-only by construction: the only API that touches SMB is NetShareEnum,
// which lists shares with the credentials of the current logon. There is no
// NetUseAdd, no password prompt, no file write and no path traversal here.
#include "shares.h"

#include <windows.h>
#include <lm.h>
#include <algorithm>
#include <cstring>

namespace volundex {
namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    return s.substr(a, b - a);
}

std::string lower(const std::string& s) {
    std::string o = s;
    for (char& c : o) c = (char)tolower((unsigned char)c);
    return o;
}

} // namespace

// ---------------------------------------------------------------- pure helpers
std::string shares_type_label(uint32_t type) {
    std::string label;
    switch (type & 0x0000FFFFu) {
        case 0:  label = "disk"; break;
        case 1:  label = "print"; break;
        case 2:  label = "device"; break;
        case 3:  label = "ipc"; break;
        default: label = "type-" + std::to_string(type & 0x0000FFFFu); break;
    }
    if (type & 0x80000000u) label += " (special)";
    if (type & 0x40000000u) label += " (temporary)";
    return label;
}

bool shares_unlimited(uint32_t max_uses) { return max_uses == 0xFFFFFFFFu; }

bool shares_parse_remote(const std::string& raw, std::string& host, std::string& err) {
    host.clear();
    err.clear();
    std::string s = trim(raw);
    if (s.empty()) {
        err = "give a machine name, e.g. --remote \\\\HOST";
        return false;
    }
    // One or two leading separators are the UNC prefix, not part of the name.
    if (s.size() >= 2 && (s[0] == '\\' || s[0] == '/') && (s[1] == '\\' || s[1] == '/'))
        s = s.substr(2);
    else if (s[0] == '\\' || s[0] == '/')
        s = s.substr(1);
    while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    if (s.empty()) {
        err = "give a machine name, e.g. --remote \\\\HOST";
        return false;
    }
    if (s.find('@') != std::string::npos) {
        err = "credentials are not accepted: Volundex uses the current Windows logon "
              "and never prompts for a user or password";
        return false;
    }
    if (s.find_first_of("\\/") != std::string::npos) {
        err = "give the machine name only, not a share path: --remote \\\\HOST "
              "lists every share of HOST";
        return false;
    }
    for (unsigned char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            err = "a machine name cannot contain whitespace";
            return false;
        }
        if (c < 0x20) {
            err = "a machine name cannot contain control characters";
            return false;
        }
    }
    host = s;
    return true;
}

std::string shares_unc(const std::string& host, const std::string& name) {
    return "\\\\" + host + "\\" + name;
}

std::string shares_local_host() {
    wchar_t buf[256] = {0};
    DWORD n = 256;
    if (!GetComputerNameW(buf, &n)) return {};
    return wide_to_utf8(std::wstring(buf, n));
}

std::string shares_error_text(long status, const std::string& host) {
    const std::string where = host.empty() ? "this machine" : ("\\\\" + host);
    switch (status) {
        case 0:
            return "ok";
        case ERROR_ACCESS_DENIED:
            return "access denied - the current credentials cannot read the share list of " +
                   where + "; Volundex never prompts for credentials";
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_REM_NOT_LIST:
        case ERROR_NETWORK_UNREACHABLE:
        case ERROR_HOST_UNREACHABLE:
            return where + " could not be found or reached (machine offline, name wrong, or "
                   "file and printer sharing disabled)";
        case ERROR_LOGON_FAILURE:
        case ERROR_LOGON_TYPE_NOT_GRANTED:
        case ERROR_NO_LOGON_SERVERS:
        case ERROR_SESSION_CREDENTIAL_CONFLICT:
            return "the current logon was refused by " + where +
                   "; Volundex does not prompt for other credentials";
        case 1722:  // RPC_S_SERVER_UNAVAILABLE
        case 1726:  // RPC_S_CALL_FAILED
        case 1727:  // RPC_S_CALL_FAILED_DNE
        case 1728:  // RPC_S_PROTOCOL_ERROR
        case 6118:  // ERROR_NO_ENDPOINTS
            return "the RPC service on " + where +
                   " did not answer (the Server service may be stopped, or a firewall blocks "
                   "SMB/RPC)";
        case ERROR_NOT_SUPPORTED:
        case ERROR_CALL_NOT_IMPLEMENTED:
            return where + " does not support share enumeration";
        case ERROR_INVALID_PARAMETER:
            return "invalid machine name: " + where;
        case ERROR_NOT_ENOUGH_MEMORY:
            return "out of memory while reading the share list of " + where;
        case 2114:  // NERR_ServerNotStarted
            return "the Server service is not running on " + where;
        default:
            return "share enumeration on " + where + " failed (status " +
                   std::to_string(status) + ")";
    }
}

// ------------------------------------------------------------------ enumeration
std::vector<ShareRecord> shares_enumerate(const std::string& server, std::string& err) {
    err.clear();
    std::vector<ShareRecord> out;

    std::wstring wserver;
    if (!server.empty()) wserver = L"\\\\" + utf8_to_wide(server);

    DWORD resume = 0;
    NET_API_STATUS st = NERR_Success;
    bool more = true;
    while (more) {
        BYTE* buf = nullptr;
        DWORD read = 0, total = 0;
        st = NetShareEnum(wserver.empty() ? nullptr : const_cast<LPWSTR>(wserver.c_str()),
                          2, &buf, MAX_PREFERRED_LENGTH, &read, &total, &resume);
        if (st != NERR_Success && st != ERROR_MORE_DATA) {
            if (buf) NetApiBufferFree(buf);
            break;
        }
        if (buf) {
            const auto* rows = reinterpret_cast<const SHARE_INFO_2*>(buf);
            for (DWORD i = 0; i < read; ++i) {
                const SHARE_INFO_2& r = rows[i];
                ShareRecord rec;
                rec.name = r.shi2_netname ? wide_to_utf8(r.shi2_netname) : "";
                rec.remark = r.shi2_remark ? wide_to_utf8(r.shi2_remark) : "";
                rec.path = r.shi2_path ? wide_to_utf8(r.shi2_path) : "";
                rec.type = (uint32_t)r.shi2_type;
                rec.max_users = (uint32_t)r.shi2_max_uses;
                rec.current_users = (uint32_t)r.shi2_current_uses;
                if (!rec.name.empty()) out.push_back(std::move(rec));
            }
            NetApiBufferFree(buf);
        }
        more = (st == ERROR_MORE_DATA);
        if (more && read == 0) more = false;  // defensive: never spin on a bad resume
    }

    if (st != NERR_Success) {
        out.clear();
        err = shares_error_text((long)st, server) + " [status " + std::to_string((long)st) + "]";
        return out;
    }

    // NetShareEnum makes no ordering promise; a stable list is easier to diff.
    std::sort(out.begin(), out.end(), [](const ShareRecord& a, const ShareRecord& b) {
        return lower(a.name) < lower(b.name);
    });
    return out;
}

// ----------------------------------------------------------------- selftests
bool shares_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // Type labels, including the two flag bits level 2 sets.
    check("shares/type-disk", shares_type_label(0) == "disk", shares_type_label(0));
    check("shares/type-print", shares_type_label(1) == "print", shares_type_label(1));
    check("shares/type-device", shares_type_label(2) == "device", shares_type_label(2));
    check("shares/type-ipc", shares_type_label(3) == "ipc", shares_type_label(3));
    check("shares/type-special", shares_type_label(0x80000000u) == "disk (special)",
          shares_type_label(0x80000000u));
    check("shares/type-temporary",
          shares_type_label(0x40000002u) == "device (temporary)",
          shares_type_label(0x40000002u));
    check("shares/type-both",
          shares_type_label(0xC0000003u) == "ipc (special) (temporary)",
          shares_type_label(0xC0000003u));
    check("shares/type-numbered", shares_type_label(9).rfind("type-9", 0) == 0,
          shares_type_label(9));

    check("shares/unlimited", shares_unlimited(0xFFFFFFFFu) && !shares_unlimited(0));

    // --remote parsing: machine names in, share paths and credentials out.
    std::string host, err;
    check("shares/remote-unc", shares_parse_remote("\\\\HOST", host, err) && host == "HOST",
          host);
    check("shares/remote-bare", shares_parse_remote("FS01", host, err) && host == "FS01", host);
    check("shares/remote-forward",
          shares_parse_remote("//fs01/", host, err) && host == "fs01", host);
    check("shares/remote-ip", shares_parse_remote("\\\\10.0.0.5", host, err) && host == "10.0.0.5",
          host);
    check("shares/remote-share-rejected",
          !shares_parse_remote("\\\\HOST\\data", host, err) &&
              err.find("not a share path") != std::string::npos,
          err);
    check("shares/remote-credentials-rejected",
          !shares_parse_remote("DOMAIN\\user@HOST", host, err) && !err.empty(), err);
    check("shares/remote-empty-rejected", !shares_parse_remote("\\\\", host, err) && !err.empty(),
          err);
    check("shares/remote-space-rejected", !shares_parse_remote("my host", host, err), err);

    check("shares/unc", shares_unc("HOST", "C$") == "\\\\HOST\\C$", shares_unc("HOST", "C$"));

    check("shares/error-access",
          shares_error_text(ERROR_ACCESS_DENIED, "HOST").find("never prompts") !=
              std::string::npos,
          shares_error_text(ERROR_ACCESS_DENIED, "HOST"));
    check("shares/error-local", shares_error_text(5, "").find("this machine") !=
                                    std::string::npos,
          shares_error_text(5, ""));
    check("shares/error-status",
          shares_error_text(12345, "HOST").find("12345") != std::string::npos,
          shares_error_text(12345, "HOST"));

    // The local host name is used only for display, but it must never be empty
    // on a machine that can enumerate shares (the local path below prints it).
    check("shares/local-host", !shares_local_host().empty(), shares_local_host());
    return all;
}

} // namespace volundex
