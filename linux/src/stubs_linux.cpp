// Volundex - Linux replacements for the Windows-only modules
// SPDX-License-Identifier: Apache-2.0
//
// Every non-inline function declared in vss.h, usn.h, eventlog.h, print.h,
// shares.h, watch.h, runsettings.h, targets.h, volumes.h and vhd.h is defined
// here exactly once, so the portable core (api.cpp, report.cpp, audit.cpp,
// main_linux.cpp, ...) links on Linux without the Windows-only translation
// units (vss.cpp, usn.cpp, eventlog.cpp, print.cpp, shares.cpp, watch.cpp,
// runsettings.cpp, targets.cpp, volumes.cpp, vhd.cpp).
//
// A Windows *facility* (VSS/COM, the USN FSCTL, the Event Log registry, the
// print spooler, SMB, ReadDirectoryChangesW, DeviceIoControl, VHD files) is
// refused with a message naming the Linux limitation - never a silent success
// and never invented data. A *pure* helper keeps its Windows answer: the
// settings/policy JSON reader and validator, the target-list / nesting /
// priority rules and the runsettings store are the real implementation, ported
// from src/runsettings.cpp (ranges copied verbatim below) and src/targets.cpp
// with $XDG_CONFIG_HOME/volundex/runsettings.json and /proc/self/mountinfo in
// place of %LOCALAPPDATA% and the registry.
#include "common.h"
#include "native_path.h"
#include <cmath>
#include "audit.h"
#include "eventlog.h"
#include "print.h"
#include "runsettings.h"
#include "shares.h"
#include "targets.h"
#include "usn.h"
#include "vhd.h"
#include "volumes.h"
#include "vss.h"
#include "watch.h"

#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <map>
#include <string>
#include <vector>

namespace volundex {

// ===========================================================================
// VSS: shadow copies are a Windows service; Linux has no equivalent.
// ===========================================================================
bool vss_parse_shadow_id(const std::string& raw, std::string& guid, std::string& err) {
    guid.clear();
    err.clear();
    std::string s = raw;
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    if (s.empty()) {
        err = "no shadow copy id given: expected {XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}";
        return false;
    }
    const bool braced = s.front() == '{';
    if (braced != (s.back() == '}')) {
        err = "unbalanced braces around the shadow copy id";
        return false;
    }
    if (braced) s = s.substr(1, s.size() - 2);
    if (s.size() != 36) {
        err = "a shadow copy id is 36 characters (8-4-4-4-12 hex), not " +
              std::to_string(s.size());
        return false;
    }
    for (char& c : s) c = (char)toupper((unsigned char)c);
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool dash = (i == 8 || i == 13 || i == 18 || i == 23);
        const bool hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
        if (dash ? c != '-' : !hex) {
            err = "a shadow copy id is 8-4-4-4-12 hex digits: bad character at position " +
                  std::to_string(i + 1) + (braced ? " inside the braces" : "");
            return false;
        }
    }
    guid = "{" + s + "}";
    return true;
}

std::string vss_volume_letter(const std::string& volume) {
    std::string s = volume;
    if (s.size() >= 4 && s.compare(0, 4, "\\\\?\\") == 0) s = s.substr(4);
    if (s.size() >= 4 && s.compare(0, 4, "\\\\.\\") == 0) s = s.substr(4);
    if (s.size() >= 2 && ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z')) &&
        s[1] == ':')
        return std::string(1, (char)toupper((unsigned char)s[0])) + ":";
    return {};
}

bool vss_same_volume(const std::string& a, const std::string& b) {
    const std::string la = vss_volume_letter(a);
    const std::string lb = vss_volume_letter(b);
    if (!la.empty() || !lb.empty()) return !la.empty() && la == lb;
    return a == b;
}

int64_t vss_filetime_to_unix(int64_t filetime) {
    constexpr int64_t kEpochBias = 116444736000000000LL;
    constexpr int64_t kScale = 10000000LL;
    const int64_t d = filetime - kEpochBias;
    if (d >= 0) return d / kScale;
    return -((-d + kScale - 1) / kScale);
}

std::string vss_ft_to_iso(int64_t unix_seconds) {
    const int64_t days = unix_seconds >= 0 ? unix_seconds / 86400
                                           : -(((-unix_seconds) + 86399) / 86400);
    const int64_t sod = unix_seconds - days * 86400;
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint64_t doe = (uint64_t)(z - era * 146097);
    const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t y = (int64_t)yoe + era * 400;
    const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const uint64_t mp = (5 * doy + 2) / 153;
    const uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    const uint64_t m = mp + (mp < 10 ? 3 : -9);
    const int year = (int)(y + (m <= 2 ? 1 : 0));
    char buf[32];
    snprintf(buf, sizeof buf, "%04d-%02u-%02u %02d:%02d:%02d", year, (unsigned)m,
             (unsigned)d, (int)(sod / 3600), (int)((sod / 60) % 60), (int)(sod % 60));
    return buf;
}

std::string vss_hresult_text(long hr) {
    char hex[16];
    snprintf(hex, sizeof hex, "0x%08lX", (unsigned long)hr);
    if (hr == 0) return "no error";
    switch (hr) {
        case 0x80070005L:
            return "access denied (" + std::string(hex) +
                   ") - Windows gives the VSS API only to elevated processes; Volundex "
                   "never elevates itself or prompts for a password";
        case 0x80042308L:
            return "the shadow copy no longer exists (" + std::string(hex) +
                   " VSS_E_OBJECT_NOT_FOUND)";
        default:
            return "the VSS call failed (" + std::string(hex) + ")";
    }
}

bool vss_build_shadow_path(const std::string& path, const ShadowCopy& shadow,
                           std::wstring& out, std::string& err) {
    out.clear();
    err.clear();
    if (shadow.device.empty()) {
        err = "the shadow copy has no device path - list the shadow copies again";
        return false;
    }
    if (shadow.origin_letter.empty()) {
        err = "the shadow copy does not name a drive letter (origin volume " +
              (shadow.origin_volume.empty() ? "(none)" : shadow.origin_volume) +
              ") - list the shadow copies of a specific volume first";
        return false;
    }
    std::string s = path;
    if (s.size() >= 4 && s.compare(0, 4, "\\\\?\\") == 0) s = s.substr(4);
    if (s.size() >= 4 && s.compare(0, 4, "\\\\.\\") == 0) s = s.substr(4);
    if (s.empty()) {
        err = "give a live path such as C:\\Users to map onto the shadow copy";
        return false;
    }
    const std::string letter = vss_volume_letter(s);
    if (letter.empty()) {
        err = "only a local path with a drive letter can be mapped onto a shadow "
              "copy; UNC, relative and device-style paths are refused: " + path;
        return false;
    }
    if (!vss_same_volume(s, shadow.origin_volume)) {
        err = path + " is on " + letter + " but the shadow copy is of " +
              shadow.origin_letter + " - list the shadow copies of " + letter + " first";
        return false;
    }
    std::string rest = s.substr(2);
    while (!rest.empty() && rest.front() == '\\') rest.erase(rest.begin());
    while (!rest.empty() && rest.back() == '\\') rest.pop_back();
    std::string dev = shadow.device;
    while (!dev.empty() && dev.back() == '\\') dev.pop_back();
    out = utf8_to_wide(dev + "\\" + rest);
    return true;
}

bool vss_elevated() { return geteuid() == 0; }

namespace {
const char* const kVssWindowsOnly =
    "VSS shadow copies are Windows-only: Linux has no Volume Shadow Copy "
    "service to list, create, delete or map a snapshot";
} // namespace

bool vss_list(const std::string&, std::vector<ShadowCopy>& out, std::string& err) {
    out.clear();
    err = kVssWindowsOnly;
    return false;
}

bool vss_map_to_shadow(const std::string& path, const ShadowCopy& shadow,
                       std::wstring& out, std::string& err) {
    out.clear();
    std::wstring mapped;
    std::string perr;
    if (vss_build_shadow_path(path, shadow, mapped, perr)) {
        struct stat sb;
        if (stat(shadow.device.c_str(), &sb) == 0) {
            out = mapped;
            return true;
        }
    }
    err = kVssWindowsOnly;
    return false;
}

bool vss_create(const std::string&, ShadowCopy& out, std::string& err) {
    out = ShadowCopy{};
    err = kVssWindowsOnly;
    return false;
}

bool vss_delete(const std::string&, std::string& err) {
    err = kVssWindowsOnly;
    return false;
}

bool vss_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* n, bool c, const std::string& d = {}) {
        report += std::string(c ? "PASS " : "FAIL ") + n;
        if (!d.empty()) report += "  (" + d + ")";
        report += "\n";
        if (!c) ok = false;
    };
    std::string guid, err;
    check("vss/id/braced",
          vss_parse_shadow_id("{12345678-9abc-def0-1234-56789abcdef0}", guid, err) &&
              guid == "{12345678-9ABC-DEF0-1234-56789ABCDEF0}", guid + " " + err);
    check("vss/id/empty", !vss_parse_shadow_id("", guid, err) &&
                              err.find("no shadow copy id") != std::string::npos, err);
    check("vss/id/nonhex", !vss_parse_shadow_id("{12345678-9abc-def0-1234-56789abcdeg0}", guid, err), err);
    check("vss/letter/device", vss_volume_letter("\\\\.\\C:") == "C:",
          vss_volume_letter("\\\\.\\C:"));
    check("vss/letter/guid-empty", vss_volume_letter("\\\\?\\Volume{1}\\").empty());
    check("vss/same/C:", vss_same_volume("C:", "\\\\.\\C:\\"));
    check("vss/same/different", !vss_same_volume("C:", "D:"));
    check("vss/time/epoch", vss_filetime_to_unix(116444736000000000LL) == 0);
    check("vss/time/pre-1970", vss_filetime_to_unix(116444736000000000LL - 10000000LL) == -1);
    check("vss/iso/epoch", vss_ft_to_iso(0) == "1970-01-01 00:00:00", vss_ft_to_iso(0));
    check("vss/iso/leap", vss_ft_to_iso(1709164800LL) == "2024-02-29 00:00:00", vss_ft_to_iso(1709164800LL));
    check("vss/hr/zero", vss_hresult_text(0) == "no error");
    ShadowCopy sc;
    sc.device = "\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3";
    sc.origin_volume = "\\\\.\\D:";
    sc.origin_letter = "D:";
    std::wstring out;
    check("vss/path/mapped",
          vss_build_shadow_path("D:\\Users\\Anna", sc, out, err) &&
              out == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\Users\\Anna",
          wide_to_utf8(out));
    check("vss/path/other-volume", !vss_build_shadow_path("C:\\Users", sc, out, err), err);
    check("vss/elevated/root", vss_elevated() == (geteuid() == 0));
    std::vector<ShadowCopy> list;
    check("vss/list/refused", !vss_list("C:", list, err) && err.find("Windows-only") != std::string::npos, err);
    ShadowCopy made;
    check("vss/create/refused", !vss_create("C:", made, err) && err.find("Windows-only") != std::string::npos, err);
    check("vss/delete/refused", !vss_delete("{12345678-9abc-def0-1234-56789abcdef0}", err) &&
                                    err.find("Windows-only") != std::string::npos, err);
    return ok;
}

// ===========================================================================
// USN journal: FSCTL_QUERY_USN_JOURNAL / FSCTL_READ_USN_JOURNAL are NTFS on
// Windows only. The buffer decoder is pure and keeps its Windows answer.
// ===========================================================================
bool usn_decode_buffer(const void* data, size_t bytes, std::vector<UsnRecord>& out,
                       UsnReadStatsLite& st, std::string& err) {
    out.clear();
    st = UsnReadStatsLite{};
    err.clear();
    if (!data || bytes < 8) {
        err = "USN buffer too small for the 8-byte NextUsn header";
        return false;
    }
    const unsigned char* p = static_cast<const unsigned char*>(data);
    std::memcpy(&st.next_usn, p, 8);
    size_t off = 8;
    while (off + 4 <= bytes) {
        uint32_t len = 0;
        std::memcpy(&len, p + off, 4);
        if (len == 0) {
            err = "USN record at offset " + std::to_string(off) + " declares zero length";
            return false;
        }
        if (off + len > bytes) {
            ++st.records_partial;
            break;
        }
        uint16_t major = 0;
        std::memcpy(&major, p + off + 4, 2);
        ++st.records_decoded;
        if (major == 2 && len >= 60) {
            uint16_t nlen = 0, noff = 0;
            std::memcpy(&nlen, p + off + 56, 2);
            std::memcpy(&noff, p + off + 58, 2);
            if (noff < 60 || (size_t)noff + nlen > len || (nlen & 1u) != 0 ||
                off + noff + nlen > bytes) {
                err = "USN record at offset " + std::to_string(off) + " has an out-of-range name";
                return false;
            }
            uint32_t reason = 0;
            std::memcpy(&reason, p + off + 40, 4);
            const uint32_t tracked = kUsnDataExtend | kUsnDataTruncation | kUsnFileCreate |
                                     kUsnFileDelete | kUsnRenameOld | kUsnRenameNew | kUsnClose;
            if ((reason & tracked) != 0) {
                UsnRecord r;
                uint64_t frn = 0, parent = 0, ts = 0;
                int64_t usn = 0;
                std::memcpy(&frn, p + off + 8, 8);
                std::memcpy(&parent, p + off + 16, 8);
                std::memcpy(&usn, p + off + 24, 8);
                std::memcpy(&ts, p + off + 32, 8);
                std::memcpy(&r.attributes, p + off + 52, 4);
                r.file_id = frn;
                r.file_ref = frn & 0x0000FFFFFFFFFFFFull;
                r.parent_ref = parent & 0x0000FFFFFFFFFFFFull;
                r.usn = usn;
                r.timestamp = ts;
                r.reason = reason;
                const unsigned char* np = p + off + noff;
                size_t chars = (size_t)nlen / 2;
                while (chars > 0 && np[(chars - 1) * 2] == 0 && np[(chars - 1) * 2 + 1] == 0)
                    --chars;
                for (size_t i = 0; i < chars; ++i)
                    r.name.push_back((wchar_t)((uint32_t)np[i * 2] | ((uint32_t)np[i * 2 + 1] << 8)));
                out.push_back(std::move(r));
                ++st.records_kept;
            } else {
                ++st.records_skipped;
            }
        } else {
            ++st.records_skipped;
        }
        off += ((size_t)len + 7) & ~(size_t)7;
    }
    return true;
}

UsnRefresh usn_checkpoint_verdict(const UsnCheckpoint& stored, uint32_t live_serial,
                                  const UsnJournalInfo& live) {
    if (!stored.has() || live.journal_id == 0) return UsnRefresh::full_rescan_no_checkpoint;
    if (stored.volume_serial != 0 && live_serial != 0 && stored.volume_serial != live_serial)
        return UsnRefresh::full_rescan_volume_changed;
    if (stored.journal_id != live.journal_id) return UsnRefresh::full_rescan_journal_changed;
    if (stored.next_usn < live.first_usn) return UsnRefresh::full_rescan_journal_wrapped;
    if (stored.next_usn > live.next_usn) return UsnRefresh::full_rescan_journal_changed;
    return UsnRefresh::apply;
}

namespace {
const char* const kUsnWindowsOnly =
    "the USN change journal is Windows-only (NTFS FSCTL_QUERY_USN_JOURNAL / "
    "FSCTL_READ_USN_JOURNAL on \\\\.\\X:); Linux has no equivalent, so a "
    "refresh must rescan";
} // namespace

bool usn_query(const std::wstring&, UsnJournalInfo& info, uint32_t& volume_serial,
               std::string& err) {
    info = UsnJournalInfo{};
    volume_serial = 0;
    err = kUsnWindowsOnly;
    return false;
}

bool usn_read(const std::wstring&, const UsnCheckpoint&, std::vector<UsnRecord>& out,
              UsnReadStats& st, std::string& err) {
    out.clear();
    st = UsnReadStats{};
    st.verdict = UsnRefresh::full_rescan_no_checkpoint;
    err = kUsnWindowsOnly;
    return false;
}

UsnVolumeResolver::UsnVolumeResolver(std::wstring volume_path)
    : volume_(std::move(volume_path)) {}
UsnVolumeResolver::~UsnVolumeResolver() = default;
bool UsnVolumeResolver::resolve(uint64_t, std::wstring& out_path, std::string& err) {
    out_path.clear();
    err = "resolving a file reference number (OpenFileById) is Windows-only";
    return false;
}

bool usn_node_for_path(const Tree& t, const std::wstring& path, uint32_t& out) {
    // Pure path -> node walk; the root label may cover leading components
    // ("\\.\C:\" or a full directory path), components fold case.
    auto comps = [](const std::wstring& in) {
        std::wstring s = in;
        if (s.compare(0, 4, L"\\\\?\\") == 0) s.erase(0, 4);
        else if (s.compare(0, 4, L"\\\\.\\") == 0) s.erase(0, 4);
        for (wchar_t& c : s) {
            if (c == L'/') c = L'\\';
            c = (wchar_t)towlower(c);
        }
        while (!s.empty() && s.back() == L'\\') s.pop_back();
        std::vector<std::wstring> v;
        size_t start = 0;
        while (start <= s.size()) {
            size_t sep = s.find(L'\\', start);
            if (sep == std::wstring::npos) sep = s.size();
            if (sep > start) v.push_back(s.substr(start, sep - start));
            start = sep + 1;
        }
        return v;
    };
    const std::vector<std::wstring> p = comps(path);
    if (p.empty()) return false;
    const std::vector<std::wstring> rootc = comps(t.name_of(t.root));
    size_t consumed = 0;
    if (!rootc.empty()) {
        if (rootc.size() > p.size()) return false;
        for (size_t i = 0; i < rootc.size(); ++i)
            if (rootc[i] != p[i]) return false;
        consumed = rootc.size();
    }
    uint32_t cur = t.root;
    for (size_t i = consumed; i < p.size(); ++i) {
        uint32_t found = Node::kNoNode;
        for (uint32_t c = t.nodes[cur].first_child; c != Node::kNoNode; c = t.nodes[c].next_sib) {
            std::wstring n = t.name_of(c);
            for (wchar_t& ch : n) ch = (wchar_t)towlower(ch);
            if (n == p[i]) { found = c; break; }
        }
        if (found == Node::kNoNode) return false;
        cur = found;
    }
    out = cur;
    return true;
}

bool usn_apply(Tree&, const std::vector<UsnRecord>& records, UsnApplyStats& st,
               const UsnFrnIndex*, const UsnFrnResolver*) {
    st = UsnApplyStats{};
    st.ambiguous = records.size();
    st.full_rescan = true;
    return false;
}

bool usn_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* n, bool c, const std::string& d = {}) {
        report += std::string(c ? "PASS " : "FAIL ") + n;
        if (!d.empty()) report += "  (" + d + ")";
        report += "\n";
        if (!c) ok = false;
    };
    // One synthetic USN_RECORD_V2 in a buffer: header (8) + record.
    std::wstring name = L"hello.txt";
    size_t len = (60 + name.size() * 2 + 2 + 7) & ~(size_t)7;
    std::string rec(len, '\0');
    const uint32_t l32 = (uint32_t)len;
    const uint16_t major = 2, nlen = (uint16_t)(name.size() * 2), noff = 60;
    const uint64_t frn = 0x1000000000001ull, parent = 0x1000000000005ull;
    const int64_t usn = 100;
    const uint32_t reason = kUsnFileCreate;
    std::memcpy(&rec[0], &l32, 4);
    std::memcpy(&rec[4], &major, 2);
    std::memcpy(&rec[8], &frn, 8);
    std::memcpy(&rec[16], &parent, 8);
    std::memcpy(&rec[24], &usn, 8);
    std::memcpy(&rec[40], &reason, 4);
    std::memcpy(&rec[56], &nlen, 2);
    std::memcpy(&rec[58], &noff, 2);
    for (size_t i = 0; i < name.size(); ++i) {
        const uint16_t ch = (uint16_t)name[i];
        std::memcpy(&rec[60 + i * 2], &ch, 2);
    }
    std::string buf(8, '\0');
    const int64_t next = 4242;
    std::memcpy(&buf[0], &next, 8);
    buf += rec;
    std::vector<UsnRecord> recs;
    UsnReadStatsLite st;
    std::string err;
    const bool got = usn_decode_buffer(buf.data(), buf.size(), recs, st, err);
    check("usn/decode/one", got && recs.size() == 1 && st.records_kept == 1 && st.next_usn == 4242,
          err);
    check("usn/decode/frn48", !recs.empty() && recs[0].file_ref == 1 && recs[0].parent_ref == 5 &&
                                   recs[0].file_id == frn);
    check("usn/decode/name", !recs.empty() && recs[0].name == L"hello.txt");
    check("usn/decode/short-buffer", !usn_decode_buffer(buf.data(), 4, recs, st, err) &&
                                         err.find("too small") != std::string::npos, err);
    UsnJournalInfo live;
    live.journal_id = 1; live.first_usn = 50; live.next_usn = 500;
    UsnCheckpoint ck;
    check("usn/verdict/no-checkpoint", usn_checkpoint_verdict(ck, 7, live) ==
                                           UsnRefresh::full_rescan_no_checkpoint);
    ck.journal_id = 1; ck.volume_serial = 7; ck.next_usn = 100;
    check("usn/verdict/apply", usn_checkpoint_verdict(ck, 7, live) == UsnRefresh::apply);
    check("usn/verdict/volume-changed", usn_checkpoint_verdict(ck, 8, live) ==
                                            UsnRefresh::full_rescan_volume_changed);
    ck.next_usn = 10;
    check("usn/verdict/wrapped", usn_checkpoint_verdict(ck, 7, live) ==
                                     UsnRefresh::full_rescan_journal_wrapped);
    uint32_t serial0 = 0;
    check("usn/query/refused", !usn_query(L"C:", live, serial0, err) ||
                                   err.find("Windows-only") != std::string::npos, err);
    return ok;
}

// ===========================================================================
// Event log: there is no event log on Linux. Entries compose the same text
// (including the "not registered" notice) and go to stderr.
// ===========================================================================
namespace {
std::string g_eventlog_app;
std::string g_eventlog_error;
bool g_eventlog_open = false;
} // namespace

bool eventlog_source_registered(const std::string&) { return false; }

bool eventlog_register_source(const std::string& app_name, std::string& err) {
    err = "the Windows Event Log does not exist on Linux; '" + app_name +
          "' cannot be registered - entries are written to stderr instead";
    return false;
}

bool eventlog_open(const std::string& app_name) {
    g_eventlog_app = app_name.empty() ? "Volundex" : app_name;
    g_eventlog_open = true;
    g_eventlog_error.clear();
    return true;
}

bool eventlog_write(EventLevel level, unsigned code, const std::string& message) {
    const std::string text = eventlog_compose_message(false, g_eventlog_app, message);
    fprintf(stderr, "volundex[eventlog %s %u]: %s\n", eventlog_level_name(level).c_str(), code,
            text.c_str());
    g_eventlog_error.clear();
    return true;
}

void eventlog_close() {
    g_eventlog_open = false;
    g_eventlog_app.clear();
}

std::string eventlog_last_error() { return g_eventlog_error; }

std::string eventlog_compose_message(bool registered, const std::string& app_name,
                                     const std::string& message) {
    if (registered) return message;
    std::string notice = " (event source ";
    if (!app_name.empty()) notice += "'" + app_name + "' ";
    notice += "not registered, run installer or use --register-source)";
    return message + notice;
}

bool eventlog_level_from_string(const std::string& s, EventLevel& out, std::string& err) {
    std::string low;
    for (char c : s) low += (char)tolower((unsigned char)c);
    if (low == "error")            out = EventLevel::Error;
    else if (low == "warning")     out = EventLevel::Warning;
    else if (low == "info")        out = EventLevel::Information;
    else if (low == "information") out = EventLevel::Information;
    else {
        err = "expected error, warning or info (got '" + s + "')";
        return false;
    }
    return true;
}

std::string eventlog_level_name(EventLevel level) {
    switch (level) {
        case EventLevel::Error:   return "error";
        case EventLevel::Warning: return "warning";
        default:                  return "info";
    }
}

Diagnostics diagnostics_collect() {
    Diagnostics d;
    d.elevated = geteuid() == 0;
    d.vss_state = "not installed";
    d.vss_available = false;
    d.data_dir = linux_data_dir();
    // Probe: create the directory chain and one throwaway file, remove it.
    {
        linux_make_dirs(d.data_dir);
        const std::string probe = d.data_dir + "/.write-probe-" + std::to_string((long long)getpid());
        const int fd = open(probe.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            d.data_dir_writable = write(fd, "probe", 5) == 5;
            close(fd);
            unlink(probe.c_str());
        }
    }
    const std::string hist = history_path_utf8();
    if (!hist.empty()) {
        struct stat sb;
        if (stat(hist.c_str(), &sb) == 0 && S_ISREG(sb.st_mode)) {
            d.history_present = true;
            d.history_bytes = (uint64_t)sb.st_size;
        }
    }
    d.event_source = "Volundex";
    d.event_source_registered = eventlog_source_registered(d.event_source);
    return d;
}

std::string diagnostics_json(const Diagnostics& d) {
    std::string o = "{";
    o += "\"elevated\":";          o += d.elevated ? "true" : "false"; o += ",";
    o += "\"vss_available\":";     o += d.vss_available ? "true" : "false"; o += ",";
    o += "\"vss_state\":\"" + Json::esc(d.vss_state) + "\",";
    o += "\"data_dir\":\"" + Json::esc(d.data_dir) + "\",";
    o += "\"data_dir_writable\":"; o += d.data_dir_writable ? "true" : "false"; o += ",";
    o += "\"history_present\":";   o += d.history_present ? "true" : "false"; o += ",";
    o += "\"history_bytes\":" + std::to_string(d.history_bytes) + ",";
    o += "\"event_source\":\"" + Json::esc(d.event_source) + "\",";
    o += "\"event_source_registered\":"; o += d.event_source_registered ? "true" : "false";
    o += "}";
    return o;
}

bool eventlog_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* n, bool c, const std::string& d = {}) {
        report += std::string(c ? "PASS " : "FAIL ") + n;
        if (!d.empty()) report += "  (" + d + ")";
        report += "\n";
        if (!c) ok = false;
    };
    check("eventlog/compose/registered",
          eventlog_compose_message(true, "Volundex", "scan failed") == "scan failed");
    const std::string f = eventlog_compose_message(false, "Volundex", "scan failed");
    check("eventlog/compose/fallback",
          f.find("scan failed") == 0 && f.find("'Volundex'") != std::string::npos &&
              f.find("not registered") != std::string::npos, f);
    EventLevel lv = EventLevel::Information;
    std::string err;
    check("eventlog/level/error", eventlog_level_from_string("Error", lv, err) && lv == EventLevel::Error);
    check("eventlog/level/warning", eventlog_level_from_string("WARNING", lv, err) && lv == EventLevel::Warning);
    check("eventlog/level/info", eventlog_level_from_string("info", lv, err) && lv == EventLevel::Information);
    check("eventlog/level/bad", !eventlog_level_from_string("loud", lv, err), err);
    check("eventlog/level/name", std::string(eventlog_level_name(EventLevel::Warning)) == "warning");
    const Diagnostics d = diagnostics_collect();
    check("eventlog/diag/vss-absent", !d.vss_available && d.vss_state == "not installed");
    check("eventlog/diag/elevated-matches-uid", d.elevated == (geteuid() == 0));
    check("eventlog/diag/data-dir-writable", d.data_dir_writable, d.data_dir);
    check("eventlog/diag/source-unregistered", !d.event_source_registered && d.event_source == "Volundex");
    const std::string j = diagnostics_json(d);
    check("eventlog/diag/json", j.find("\"vss_available\":false") != std::string::npos &&
                                    j.find("\"history_bytes\":") != std::string::npos &&
                                    j.find('\n') == std::string::npos && j.back() == '}', j);
    check("eventlog/register-source/refused",
          !eventlog_register_source("Volundex", err) && err.find("does not exist on Linux") != std::string::npos, err);
    check("eventlog/open+succeeds", eventlog_open("Volundex") && eventlog_last_error().empty());
    eventlog_close();
    eventlog_close();
    return ok;
}


// ---- runsettings: ported verbatim from src/runsettings.cpp ----
namespace {

// ---------------------------------------------------------------------------
// A minimal JSON reader that keeps the byte offset of every value and key.
// Depth-limited so a hostile file cannot exhaust the stack; `//` comments are
// tolerated outside strings, as in profiles.
// ---------------------------------------------------------------------------
struct JNode {
    enum Type { Null, Bool, Num, Str, Arr, Obj };
    Type type = Null;
    bool b = false;
    double num = 0;
    std::string s;
    std::vector<JNode> items;
    struct Member;       // a key, the byte offset it starts at, and its value
    std::vector<Member> keys;
    size_t offset = 0;   // byte offset where this value starts

    const JNode* find(const std::string& k) const;
};

struct JNode::Member {
    std::string name;
    size_t offset = 0;
    JNode value;
};

inline const JNode* JNode::find(const std::string& k) const {
    for (const Member& m : keys)
        if (m.name == k) return &m.value;
    return nullptr;
}

std::string tname(const JNode& v) {
    switch (v.type) {
        case JNode::Null: return "null";
        case JNode::Bool: return "true/false";
        case JNode::Num:  return "a number";
        case JNode::Str:  return "a string";
        case JNode::Arr:  return "an array";
        default:          return "an object";
    }
}

class JParser {
public:
    explicit JParser(const std::string& text) : t_(text) {}

    bool run(JNode& out) {
        if (!value(out, 0)) return false;
        skip();
        if (i_ < t_.size()) return fail("trailing characters after the JSON value");
        return true;
    }
    const std::string& err() const { return err_; }

private:
    const std::string& t_;
    size_t i_ = 0;
    std::string err_;

    bool fail(const std::string& msg) {
        if (err_.empty()) {
            char buf[64];
            snprintf(buf, sizeof buf, "parse error at byte %zu: ", i_);
            err_ = std::string(buf) + msg;
        }
        return false;
    }
    static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
    void skip() {
        for (;;) {
            while (i_ < t_.size() && is_space(t_[i_])) ++i_;
            // `//` to end of line; JSON strings never reach skip().
            if (i_ + 1 < t_.size() && t_[i_] == '/' && t_[i_ + 1] == '/') {
                while (i_ < t_.size() && t_[i_] != '\n') ++i_;
                continue;
            }
            return;
        }
    }

    bool lit(const char* word, JNode& out) {
        for (const char* p = word; *p; ++p) {
            if (i_ >= t_.size() || t_[i_] != *p) return fail("invalid literal");
            ++i_;
        }
        out.type = strcmp(word, "true") == 0 || strcmp(word, "false") == 0
                       ? JNode::Bool : JNode::Null;
        if (out.type == JNode::Bool) out.b = word[0] == 't';
        return true;
    }

    void append_utf8(std::string& out, unsigned u) {
        if (u < 0x80) {
            out.push_back((char)u);
        } else if (u < 0x800) {
            out.push_back((char)(0xC0 | (u >> 6)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        } else if (u < 0x10000) {
            out.push_back((char)(0xE0 | (u >> 12)));
            out.push_back((char)(0x80 | ((u >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (u >> 18)));
            out.push_back((char)(0x80 | ((u >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((u >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        }
    }

    bool hex4(unsigned& u) {
        u = 0;
        for (int k = 0; k < 4; ++k) {
            if (i_ >= t_.size()) return fail("truncated \\u escape");
            const char c = t_[i_];
            unsigned d;
            if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
            else return fail("bad \\u escape");
            u = u * 16 + d;
            ++i_;
        }
        return true;
    }

    bool string_(std::string& out) {
        ++i_;   // opening quote
        out.clear();
        for (;;) {
            if (i_ >= t_.size()) return fail("unterminated string");
            const char c = t_[i_];
            if (c == '"') { ++i_; return true; }
            if (c == '\\') {
                ++i_;
                if (i_ >= t_.size()) return fail("unterminated escape");
                const char e = t_[i_];
                ++i_;
                switch (e) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        unsigned u = 0;
                        if (!hex4(u)) return false;
                        if (u >= 0xD800 && u <= 0xDBFF) {
                            if (i_ + 1 < t_.size() && t_[i_] == '\\' && t_[i_ + 1] == 'u') {
                                ++i_;
                                unsigned lo = 0;
                                if (!hex4(lo)) return false;
                                if (lo < 0xDC00 || lo > 0xDFFF)
                                    return fail("unpaired surrogate in \\u escape");
                                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                return fail("unpaired surrogate in \\u escape");
                            }
                        } else if (u >= 0xDC00 && u <= 0xDFFF) {
                            return fail("unpaired surrogate in \\u escape");
                        }
                        append_utf8(out, u);
                        break;
                    }
                    default: return fail("invalid escape character");
                }
                continue;
            }
            if ((unsigned char)c < 0x20) return fail("control character in string");
            out += c;   // raw UTF-8 bytes pass through
            ++i_;
        }
    }

    bool number(JNode& out) {
        const size_t start = i_;
        if (i_ < t_.size() && t_[i_] == '-') ++i_;
        if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
            return fail("invalid number");
        while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        if (i_ < t_.size() && t_[i_] == '.') {
            ++i_;
            if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
                return fail("invalid number");
            while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        }
        if (i_ < t_.size() && (t_[i_] == 'e' || t_[i_] == 'E')) {
            ++i_;
            if (i_ < t_.size() && (t_[i_] == '+' || t_[i_] == '-')) ++i_;
            if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
                return fail("invalid number");
            while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        }
        out.type = JNode::Num;
        out.num = strtod(t_.c_str() + start, nullptr);
        return true;
    }

    static const int kMaxDepth = 64;

    bool value(JNode& out, int depth) {
        if (depth > kMaxDepth) return fail("structures nested too deeply");
        skip();
        out.offset = i_;
        if (i_ >= t_.size()) return fail("unexpected end of input");
        const char c = t_[i_];
        if (c == '{') return object(out, depth);
        if (c == '[') return array(out, depth);
        if (c == '"') {
            out.type = JNode::Str;
            return string_(out.s);
        }
        if (c == 't') return lit("true", out);
        if (c == 'f') return lit("false", out);
        if (c == 'n') return lit("null", out);
        if (c == '-' || isdigit((unsigned char)c)) return number(out);
        return fail("unexpected character");
    }

    bool object(JNode& out, int depth) {
        out.type = JNode::Obj;
        ++i_;   // '{'
        skip();
        if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
        for (;;) {
            skip();
            if (i_ >= t_.size() || t_[i_] != '"') return fail("expected a key string");
            const size_t key_off = i_;
            std::string k;
            if (!string_(k)) return false;
            skip();
            if (i_ >= t_.size() || t_[i_] != ':') return fail("expected ':' after a key");
            ++i_;
            JNode v;
            if (!value(v, depth + 1)) return false;
            out.keys.push_back({std::move(k), key_off, std::move(v)});
            skip();
            if (i_ < t_.size() && t_[i_] == ',') {
                ++i_;
                skip();
                if (i_ < t_.size() && t_[i_] == '}') return fail("trailing comma");
                continue;
            }
            if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
            return fail("expected ',' or '}'");
        }
    }

    bool array(JNode& out, int depth) {
        out.type = JNode::Arr;
        ++i_;   // '['
        skip();
        if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
        for (;;) {
            JNode v;
            if (!value(v, depth + 1)) return false;
            out.items.push_back(std::move(v));
            skip();
            if (i_ < t_.size() && t_[i_] == ',') {
                ++i_;
                skip();
                if (i_ < t_.size() && t_[i_] == ']') return fail("trailing comma");
                continue;
            }
            if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
            return fail("expected ',' or ']'");
        }
    }
};

// ------------------------------------------------------------ decoding

bool j_str(const JNode& v, const std::string& path, std::string& out, std::string& err) {
    if (v.type != JNode::Str) {
        err = path + ": expected a string (got " + tname(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    out = v.s;
    return true;
}

bool j_bool(const JNode& v, const std::string& path, bool& out, std::string& err) {
    if (v.type != JNode::Bool) {
        err = path + ": expected true or false (got " + tname(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    out = v.b;
    return true;
}

bool j_int(const JNode& v, const std::string& path, long long& out, std::string& err) {
    if (v.type != JNode::Num || v.num != std::floor(v.num)) {
        err = path + ": expected an integer (got " + tname(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    if (v.num < -9007199254740992.0 || v.num > 9007199254740992.0) {
        err = path + ": integer out of range (at byte " + std::to_string(v.offset) + ")";
        return false;
    }
    out = (long long)v.num;
    return true;
}

bool j_strlist(const JNode& v, const std::string& path, std::vector<std::string>& out,
               std::string& err) {
    if (v.type != JNode::Arr) {
        err = path + ": expected an array of strings (got " + tname(v) + ") (at byte " +
              std::to_string(v.offset) + ")";
        return false;
    }
    for (const JNode& e : v.items) {
        if (e.type != JNode::Str) {
            err = path + ": every entry must be a string (got " + tname(e) + ") (at byte " +
                  std::to_string(e.offset) + ")";
            return false;
        }
        out.push_back(e.s);
    }
    return true;
}

// Every key a settings file may carry: the profile keys, validated the same
// way, plus the fleet extras. Anything else is a typo and is refused.
const char* const kProfileKeys[] = {
    "targets", "engine", "threads", "priority", "exclude", "only-ext",
    "only-newer", "only-owner", "only-archive-bit", "include-meta",
    "follow-reparse", "no-dedupe", "export",
};
const char* const kSettingsKeys[] = {
    "version", "schedule-minutes", "log-level", "eventlog",
};

bool is_known_key(const std::string& k) {
    for (const char* p : kProfileKeys) if (k == p) return true;
    for (const char* p : kSettingsKeys) if (k == p) return true;
    return false;
}

// Decodes the whole tree. p gets the profile part, s the fleet extras.
bool build_settings(const JNode& root, RunSettings& out, std::string& err) {
    if (root.type != JNode::Obj) {
        err = "the settings must be a JSON object (got " + tname(root) + ") (at byte " +
              std::to_string(root.offset) + ")";
        return false;
    }
    for (const auto& kv : root.keys) {
        if (!is_known_key(kv.name)) {
            err = "unknown key '" + kv.name + "' (at byte " +
                  std::to_string(kv.offset) + ")";
            return false;
        }
    }
    for (const auto& kv : root.keys) out.present_keys.push_back(kv.name);
    ScanProfile& p = out.profile;
    if (const JNode* v = root.find("targets"))
        if (!j_strlist(*v, "targets", p.targets, err)) return false;
    if (const JNode* v = root.find("engine"))
        if (!j_str(*v, "engine", p.engine, err)) return false;
    if (const JNode* v = root.find("threads"))
        if (!j_int(*v, "threads", p.threads, err)) return false;
    if (const JNode* v = root.find("priority"))
        if (!j_str(*v, "priority", p.priority, err)) return false;
    if (const JNode* v = root.find("exclude"))
        if (!j_strlist(*v, "exclude", p.excludes, err)) return false;
    if (const JNode* v = root.find("only-ext"))
        if (!j_str(*v, "only-ext", p.only_ext, err)) return false;
    if (const JNode* v = root.find("only-newer"))
        if (!j_str(*v, "only-newer", p.only_newer, err)) return false;
    if (const JNode* v = root.find("only-owner"))
        if (!j_str(*v, "only-owner", p.only_owner, err)) return false;
    if (const JNode* v = root.find("only-archive-bit"))
        if (!j_bool(*v, "only-archive-bit", p.only_archive_bit, err)) return false;
    if (const JNode* v = root.find("include-meta"))
        if (!j_bool(*v, "include-meta", p.include_meta, err)) return false;
    if (const JNode* v = root.find("follow-reparse"))
        if (!j_bool(*v, "follow-reparse", p.follow_reparse, err)) return false;
    if (const JNode* v = root.find("no-dedupe"))
        if (!j_bool(*v, "no-dedupe", p.no_dedupe, err)) return false;
    if (const JNode* v = root.find("schedule-minutes"))
        if (!j_int(*v, "schedule-minutes", out.schedule_minutes, err)) return false;
    if (const JNode* v = root.find("log-level"))
        if (!j_str(*v, "log-level", out.log_level, err)) return false;
    if (const JNode* v = root.find("eventlog"))
        if (!j_bool(*v, "eventlog", out.eventlog, err)) return false;
    if (const JNode* v = root.find("version")) {
        long long ver = 0;
        if (!j_int(*v, "version", ver, err)) return false;
        if (ver != 1) {
            err = "version: expected 1 (got " + std::to_string(ver) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
    }
    if (const JNode* v = root.find("export")) {
        if (v->type != JNode::Obj) {
            err = "export: expected an object (got " + tname(*v) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
        for (const auto& kv : v->keys) {
            bool ok = false;
            for (const char* k : {"format", "out", "columns", "depth", "min-size",
                                  "elements"})
                if (kv.name == k) { ok = true; break; }
            if (!ok) {
                err = "export: unknown key '" + kv.name + "' (at byte " +
                      std::to_string(kv.offset) + ")";
                return false;
            }
        }
        ProfileExport& e = p.exp;
        if (const JNode* x = v->find("format"))
            if (!j_str(*x, "export.format", e.format, err)) return false;
        if (const JNode* x = v->find("out"))
            if (!j_str(*x, "export.out", e.out, err)) return false;
        if (const JNode* x = v->find("columns"))
            if (!j_str(*x, "export.columns", e.columns, err)) return false;
        if (const JNode* x = v->find("depth"))
            if (!j_int(*x, "export.depth", e.depth, err)) return false;
        if (const JNode* x = v->find("min-size"))
            if (!j_str(*x, "export.min-size", e.min_size, err)) return false;
        if (const JNode* x = v->find("elements"))
            if (!j_str(*x, "export.elements", e.elements, err)) return false;
    }
    return true;
}

// profile_check() validates values without knowing the byte layout. This
// appends the byte offset of the field it names, so every settings error ends
// with "(at byte N)": split the "field.path: message" head, then walk the
// parsed tree. The offset points at the byte with the problem - the value when
// the field is present, otherwise the object that lacks it.
void append_byte_offset(const JNode& root, std::string& err) {
    if (err.find("(at byte ") != std::string::npos) return;
    const size_t colon = err.find(": ");
    if (colon == std::string::npos) return;
    const std::string path = err.substr(0, colon);
    const JNode* node = &root;
    size_t start = 0;
    for (;;) {
        if (node->type != JNode::Obj) break;
        const size_t dot = path.find('.', start);
        const std::string part =
            path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        const JNode* child = node->find(part);
        if (!child) break;   // missing field: node stays the parent object
        node = child;
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    err += " (at byte " + std::to_string(node->offset) + ")";
}

// Range rules for the settings-only fields. The profile fields are already
// covered by profile_check(); this adds schedule and log level.
bool check_extras(const RunSettings& s, std::string& err) {
    if (s.schedule_minutes < 0 || s.schedule_minutes > 1000000) {
        err = "schedule-minutes: expected an integer between 0 and 1000000";
        return false;
    }
    if (!s.log_level.empty()) {
        LogLevel lv = LogLevel::Warn;
        std::string lerr;
        if (!log_level_from_string(s.log_level, lv, lerr)) {
            err = "log-level: " + lerr;
            return false;
        }
    }
    return true;
}

// A settings file is a defaults file: "targets" may be left out (the command
// line then decides what is scanned), so the profile part is validated with a
// stand-in target when the file carries none. Everything else - wrong types,
// bad ranges, a half-configured export - still fails exactly as profiles do.
bool check_profile_part(const ScanProfile& p, std::string& err) {
    ScanProfile tmp = p;
    if (tmp.targets.empty()) tmp.targets = {"(no targets: command line decides)"};
    return profile_check(tmp, err);
}

} // namespace
// ---------------------------------------------------------------- parse

bool runsettings_parse(const std::string& text, RunSettings& out, std::string& err) {
    JParser jp(text);
    JNode root;
    if (!jp.run(root)) {
        err = jp.err();
        return false;
    }
    RunSettings s;
    if (!build_settings(root, s, err)) return false;
    if (!check_profile_part(s.profile, err)) {
        append_byte_offset(root, err);
        return false;
    }
    if (!check_extras(s, err)) {
        append_byte_offset(root, err);
        return false;
    }
    out = std::move(s);
    err.clear();
    return true;
}

bool runsettings_parse_file(const std::string& path, RunSettings& out, std::string& err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    // A UTF-8 BOM is common in fleet-touched files; skip it, not the content.
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    if (!runsettings_parse(text, out, err)) {
        err += " (file " + path + ")";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- validate

bool runsettings_check(const RunSettings& s, std::string& err) {
    if (!check_profile_part(s.profile, err)) return false;
    return check_extras(s, err);
}

// ---------------------------------------------------------------- overrides

void runsettings_apply_overrides(RunSettings& s, const RunSettingsOverrides& o) {
    // Same rule as profiles: a flag the user typed wins, everything the CLI
    // left alone keeps the file's value. Reused verbatim for the profile part.
    profile_apply_overrides(s.profile, o.profile);
    if (o.has_schedule_minutes) s.schedule_minutes = o.schedule_minutes;
    if (o.has_log_level) s.log_level = o.log_level;
    if (o.has_eventlog) s.eventlog = o.eventlog;
}
// ------------------------------------------------------------- starter text

std::string runsettings_default_text() {
    return
        "// Volundex settings, applied at start:   volundex --settings <this file>\n"
        "// Validate edits with:                 volundex settings check <this file>\n"
        "//\n"
        "// This file is data, not a script: Volundex reads the values and never\n"
        "// executes anything from it. Unknown keys and wrong types are rejected\n"
        "// with the field name and the byte offset (exit 2), so a typo cannot\n"
        "// silently change a run. `//` comments like these are allowed.\n"
        "//\n"
        "// Command line wins: a flag you type overrides the same field here; the\n"
        "// rest of the file stays in force. Whole fields are replaced, not merged.\n"
        "{\n"
        "  \"version\": 1,\n"
        "\n"
        "  // ... every scan-profile field is valid here: targets, engine,\n"
        "  // threads, priority, exclude, only-ext, only-newer, only-owner,\n"
        "  // only-archive-bit, include-meta, follow-reparse, no-dedupe. Run the\n"
        "  // fields a run should inherit; leave targets out and the command line\n"
        "  // decides what is scanned.\n"
        "  \"priority\": \"idle\",\n"
        "  \"exclude\": [\"*/node_modules/*\"],\n"
        "\n"
        "  // Default export: one report written after a scan. \"format\"\n"
        "  // (csv|json|html|pdf|xlsx|xml) and \"out\" are required together.\n"
        "  // \"export\": {\n"
        "  //   \"format\": \"csv\",\n"
        "  //   \"out\": \"/var/tmp/daily.csv\"\n"
        "  // },\n"
        "\n"
        "  // Schedule interval in minutes; 0 means no schedule is carried.\n"
        "  \"schedule-minutes\": 1440,\n"
        "\n"
        "  // Logging: \"\" (stderr only), \"error\", \"warning\" or \"info\".\n"
        "  \"log-level\": \"info\",\n"
        "\n"
        "  // Errors also go to the Windows Event Log (Application). The source is\n"
        "  // registered by the installer, or once with `volundex --register-source`.\n"
        "  \"eventlog\": false\n"
        "}\n";
}

bool runsettings_write_default(const std::string& path, std::string& err) {
    FILE* probe = fopen(path.c_str(), "rb");
    if (probe) {
        fclose(probe);
        err = path + " already exists; choose another name with --out";
        return false;
    }
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot write " + path;
        return false;
    }
    const std::string text = runsettings_default_text();
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        err = "short write to " + path;
        return false;
    }
    return true;
}
// ------------------------------------------------- export / import / the store

std::string runsettings_canonical_text(const RunSettings& s) {
    const ScanProfile& p = s.profile;
    Json j;
    j.obj();
    // kProfileKeys order (runsettings.cpp), then the kSettingsKeys order.
    j.key("targets").arr();
    for (const std::string& t : p.targets) j.v(t);
    j.end_arr();
    j.key("engine").v(p.engine);
    j.key("threads").v((long long)p.threads);
    j.key("priority").v(p.priority);
    j.key("exclude").arr();
    for (const std::string& e : p.excludes) j.v(e);
    j.end_arr();
    j.key("only-ext").v(p.only_ext);
    j.key("only-newer").v(p.only_newer);
    j.key("only-owner").v(p.only_owner);
    j.key("only-archive-bit").v(p.only_archive_bit);
    j.key("include-meta").v(p.include_meta);
    j.key("follow-reparse").v(p.follow_reparse);
    j.key("no-dedupe").v(p.no_dedupe);
    j.key("export").obj();
    j.key("format").v(p.exp.format);
    j.key("out").v(p.exp.out);
    j.key("columns").v(p.exp.columns);
    j.key("depth").v((long long)p.exp.depth);
    j.key("min-size").v(p.exp.min_size);
    j.key("elements").v(p.exp.elements);
    j.end_obj();
    j.key("version").v(1ll);
    j.key("schedule-minutes").v((long long)s.schedule_minutes);
    j.key("log-level").v(s.log_level);
    j.key("eventlog").v(s.eventlog);
    j.end_obj();
    return j.out;
}

namespace {

// Quoted human form of one value for the change report: strings keep their
// quotes so "0 -> 8" cannot be confused with "0 -> 8" on a string field.
std::string change_show(const std::string& s) { return "\"" + s + "\""; }
std::string change_show(const std::vector<std::string>& v) {
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) o += ", ";
        o += "\"" + v[i] + "\"";
    }
    return o + "]";
}
std::string change_show(long long v) { return std::to_string(v); }
std::string change_show(bool b) { return b ? "true" : "false"; }

template <typename T>
void change_push(std::vector<std::string>& out, const char* key,
                 const T& from, const T& to) {
    if (from == to) return;
    out.push_back(std::string(key) + ": " + change_show(from) + " -> " +
                  change_show(to));
}

} // namespace

void runsettings_changes(const RunSettings& from, const RunSettings& to,
                         std::vector<std::string>& out) {
    out.clear();
    const ScanProfile& a = from.profile;
    const ScanProfile& b = to.profile;
    change_push(out, "targets", a.targets, b.targets);
    change_push(out, "engine", a.engine, b.engine);
    change_push(out, "threads", a.threads, b.threads);
    change_push(out, "priority", a.priority, b.priority);
    change_push(out, "exclude", a.excludes, b.excludes);
    change_push(out, "only-ext", a.only_ext, b.only_ext);
    change_push(out, "only-newer", a.only_newer, b.only_newer);
    change_push(out, "only-owner", a.only_owner, b.only_owner);
    change_push(out, "only-archive-bit", a.only_archive_bit, b.only_archive_bit);
    change_push(out, "include-meta", a.include_meta, b.include_meta);
    change_push(out, "follow-reparse", a.follow_reparse, b.follow_reparse);
    change_push(out, "no-dedupe", a.no_dedupe, b.no_dedupe);
    change_push(out, "export.format", a.exp.format, b.exp.format);
    change_push(out, "export.out", a.exp.out, b.exp.out);
    change_push(out, "export.columns", a.exp.columns, b.exp.columns);
    change_push(out, "export.depth", a.exp.depth, b.exp.depth);
    change_push(out, "export.min-size", a.exp.min_size, b.exp.min_size);
    change_push(out, "export.elements", a.exp.elements, b.exp.elements);
    change_push(out, "schedule-minutes", from.schedule_minutes, to.schedule_minutes);
    change_push(out, "log-level", from.log_level, to.log_level);
    change_push(out, "eventlog", from.eventlog, to.eventlog);
}
bool runsettings_write_text(const std::string& path, const std::string& text,
                            std::string& err) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot write " + path + ": " + strerror(errno);
        return false;
    }
    const bool ok = fwrite(text.data(), 1, text.size(), f) == text.size();
    fclose(f);
    if (!ok) {
        remove(path.c_str());
        err = "short write to " + path;
        return false;
    }
    return true;
}
namespace {

const char* const kPolicyKeys[] = {
    "version", "engine", "threads", "priority", "exclude", "only-ext",
    "only-newer", "only-owner", "only-archive-bit", "max-depth", "eventlog",
    "schedule-minutes", "allow-bind", "allow-remote",
};

bool is_policy_key(const std::string& k) {
    for (const char* p : kPolicyKeys)
        if (k == p) return true;
    return false;
}

// Shared value validation: the profile part reuses profile_check() verbatim,
// so a bad policy value fails exactly like a bad settings/profile value. The
// policy-only extras (max-depth, schedule-minutes) are checked here.
bool policy_check_values(const PolicySettings& s, std::string& err) {
    ScanProfile tmp;
    tmp.targets.push_back("(policy stand-in)");
    if (s.has_engine) tmp.engine = s.engine;
    if (s.has_threads) tmp.threads = s.threads;
    if (s.has_priority) tmp.priority = s.priority;
    if (s.has_excludes) tmp.excludes = s.excludes;
    if (s.has_only_ext) tmp.only_ext = s.only_ext;
    if (s.has_only_newer) tmp.only_newer = s.only_newer;
    if (s.has_only_owner) tmp.only_owner = s.only_owner;
    if (s.has_only_archive_bit) tmp.only_archive_bit = s.only_archive_bit;
    if (!profile_check(tmp, err)) return false;
    if (s.has_max_depth && (s.max_depth < 0 || s.max_depth > (long long)kWalkMaxDepth)) {
        err = "max-depth: expected an integer between 0 and " +
              std::to_string(kWalkMaxDepth);
        return false;
    }
    if (s.has_schedule_minutes &&
        (s.schedule_minutes < 0 || s.schedule_minutes > 1000000)) {
        err = "schedule-minutes: expected an integer between 0 and 1000000";
        return false;
    }
    return true;
}

bool build_policy(const JNode& root, PolicySettings& out, std::string& err) {
    if (root.type != JNode::Obj) {
        err = "the policy must be a JSON object (got " + tname(root) +
              ") (at byte " + std::to_string(root.offset) + ")";
        return false;
    }
    for (const auto& kv : root.keys) {
        if (!is_policy_key(kv.name)) {
            err = "unknown key '" + kv.name + "' (at byte " +
                  std::to_string(kv.offset) + ")";
            return false;
        }
    }
    PolicySettings s;
    if (const JNode* v = root.find("engine")) {
        if (!j_str(*v, "engine", s.engine, err)) return false;
        s.has_engine = true;
    }
    if (const JNode* v = root.find("threads")) {
        if (!j_int(*v, "threads", s.threads, err)) return false;
        s.has_threads = true;
    }
    if (const JNode* v = root.find("priority")) {
        if (!j_str(*v, "priority", s.priority, err)) return false;
        s.has_priority = true;
    }
    if (const JNode* v = root.find("exclude")) {
        if (!j_strlist(*v, "exclude", s.excludes, err)) return false;
        s.has_excludes = true;
    }
    if (const JNode* v = root.find("only-ext")) {
        if (!j_str(*v, "only-ext", s.only_ext, err)) return false;
        s.has_only_ext = true;
    }
    if (const JNode* v = root.find("only-newer")) {
        if (!j_str(*v, "only-newer", s.only_newer, err)) return false;
        s.has_only_newer = true;
    }
    if (const JNode* v = root.find("only-owner")) {
        if (!j_str(*v, "only-owner", s.only_owner, err)) return false;
        s.has_only_owner = true;
    }
    if (const JNode* v = root.find("only-archive-bit")) {
        if (!j_bool(*v, "only-archive-bit", s.only_archive_bit, err)) return false;
        s.has_only_archive_bit = true;
    }
    if (const JNode* v = root.find("max-depth")) {
        if (!j_int(*v, "max-depth", s.max_depth, err)) return false;
        s.has_max_depth = true;
    }
    if (const JNode* v = root.find("eventlog")) {
        if (!j_bool(*v, "eventlog", s.eventlog, err)) return false;
        s.has_eventlog = true;
    }
    if (const JNode* v = root.find("schedule-minutes")) {
        if (!j_int(*v, "schedule-minutes", s.schedule_minutes, err)) return false;
        s.has_schedule_minutes = true;
    }
    if (const JNode* v = root.find("allow-bind")) {
        if (!j_bool(*v, "allow-bind", s.allow_bind, err)) return false;
        s.has_allow_bind = true;
    }
    if (const JNode* v = root.find("allow-remote")) {
        bool ar = false;
        if (!j_bool(*v, "allow-remote", ar, err)) return false;
        if (s.has_allow_bind && ar != s.allow_bind) {
            err = "allow-remote: conflicts with allow-bind (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
        s.allow_bind = ar;
        s.has_allow_bind = true;
    }
    if (const JNode* v = root.find("version")) {
        long long ver = 0;
        if (!j_int(*v, "version", ver, err)) return false;
        if (ver != 1) {
            err = "version: expected 1 (got " + std::to_string(ver) + ") (at byte " +
                  std::to_string(v->offset) + ")";
            return false;
        }
    }
    out = std::move(s);
    return true;
}
[[maybe_unused]] void policy_merge(PolicySettings& dst, const PolicySettings& src) {
    if (src.has_engine) { dst.engine = src.engine; dst.has_engine = true; }
    if (src.has_threads) { dst.threads = src.threads; dst.has_threads = true; }
    if (src.has_priority) { dst.priority = src.priority; dst.has_priority = true; }
    if (src.has_excludes) { dst.excludes = src.excludes; dst.has_excludes = true; }
    if (src.has_only_ext) { dst.only_ext = src.only_ext; dst.has_only_ext = true; }
    if (src.has_only_newer) { dst.only_newer = src.only_newer; dst.has_only_newer = true; }
    if (src.has_only_owner) { dst.only_owner = src.only_owner; dst.has_only_owner = true; }
    if (src.has_only_archive_bit) {
        dst.only_archive_bit = src.only_archive_bit;
        dst.has_only_archive_bit = true;
    }
    if (src.has_max_depth) { dst.max_depth = src.max_depth; dst.has_max_depth = true; }
    if (src.has_eventlog) { dst.eventlog = src.eventlog; dst.has_eventlog = true; }
    if (src.has_schedule_minutes) {
        dst.schedule_minutes = src.schedule_minutes;
        dst.has_schedule_minutes = true;
    }
    if (src.has_allow_bind) { dst.allow_bind = src.allow_bind; dst.has_allow_bind = true; }
}
} // namespace
bool policy_parse(const std::string& text, PolicySettings& out, std::string& err) {
    JParser jp(text);
    JNode root;
    if (!jp.run(root)) {
        err = jp.err();
        return false;
    }
    PolicySettings s;
    if (!build_policy(root, s, err)) return false;
    if (!policy_check_values(s, err)) {
        append_byte_offset(root, err);
        return false;
    }
    out = std::move(s);
    err.clear();
    return true;
}

bool policy_parse_file(const std::string& path, PolicySettings& out, std::string& err) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "policy file " + path + ": cannot read: " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    fclose(f);
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    std::string perr;
    if (!policy_parse(text, out, perr)) {
        err = "policy file " + path + ": " + perr;
        return false;
    }
    return true;
}
namespace {

bool key_in_present(const RunSettings& s, const std::string& k) {
    for (const std::string& p : s.present_keys)
        if (p == k) return true;
    return false;
}

bool runsettings_key_set(const RunSettings& s, const std::string& k) {
    if (key_in_present(s, k)) return true;
    const ScanProfile& p = s.profile;
    if (k == "targets") return !p.targets.empty();
    if (k == "engine") return !p.engine.empty();
    if (k == "threads") return p.threads != 0;
    if (k == "priority") return !p.priority.empty();
    if (k == "exclude") return !p.excludes.empty();
    if (k == "only-ext") return !p.only_ext.empty();
    if (k == "only-newer") return !p.only_newer.empty();
    if (k == "only-owner") return !p.only_owner.empty();
    if (k == "only-archive-bit") return p.only_archive_bit;
    if (k == "include-meta") return p.include_meta;
    if (k == "follow-reparse") return p.follow_reparse;
    if (k == "no-dedupe") return p.no_dedupe;
    if (k == "export.format") return !p.exp.format.empty();
    if (k == "export.out") return !p.exp.out.empty();
    if (k == "export.columns") return !p.exp.columns.empty();
    if (k == "export.depth") return p.exp.depth != 0;
    if (k == "export.min-size") return !p.exp.min_size.empty();
    if (k == "export.elements") return !p.exp.elements.empty();
    if (k == "schedule-minutes") return s.schedule_minutes != 0;
    if (k == "log-level") return !s.log_level.empty();
    if (k == "eventlog") return s.eventlog;
    return false;
}

bool user_key_for_conflict(const RunSettings& s, const std::string& k) {
    return key_in_present(s, k) || runsettings_key_set(s, k);
}

} // namespace

bool policy_settings_conflict(const RunSettings& user, const PolicySettings& pol,
                              std::string& err) {
    auto fail = [&](const char* key, const std::string& pv, const std::string& uv) {
        err = "policy key '" + std::string(key) + "' is enforced by machine policy " +
              "(" + pv + ") and cannot be overridden by --settings (" + uv + ")";
        return true;
    };
    if (pol.has_engine && user_key_for_conflict(user, "engine") &&
        user.profile.engine != pol.engine)
        return fail("engine", "\"" + pol.engine + "\"", "\"" + user.profile.engine + "\"");
    if (pol.has_threads && user_key_for_conflict(user, "threads") &&
        user.profile.threads != pol.threads)
        return fail("threads", std::to_string(pol.threads),
                    std::to_string(user.profile.threads));
    if (pol.has_priority && user_key_for_conflict(user, "priority") &&
        user.profile.priority != pol.priority)
        return fail("priority", "\"" + pol.priority + "\"", "\"" + user.profile.priority + "\"");
    if (pol.has_excludes && user_key_for_conflict(user, "exclude") &&
        user.profile.excludes != pol.excludes)
        return fail("exclude", change_show(pol.excludes), change_show(user.profile.excludes));
    if (pol.has_only_ext && user_key_for_conflict(user, "only-ext") &&
        user.profile.only_ext != pol.only_ext)
        return fail("only-ext", "\"" + pol.only_ext + "\"", "\"" + user.profile.only_ext + "\"");
    if (pol.has_only_newer && user_key_for_conflict(user, "only-newer") &&
        user.profile.only_newer != pol.only_newer)
        return fail("only-newer", "\"" + pol.only_newer + "\"",
                    "\"" + user.profile.only_newer + "\"");
    if (pol.has_only_owner && user_key_for_conflict(user, "only-owner") &&
        user.profile.only_owner != pol.only_owner)
        return fail("only-owner", "\"" + pol.only_owner + "\"",
                    "\"" + user.profile.only_owner + "\"");
    if (pol.has_only_archive_bit && user_key_for_conflict(user, "only-archive-bit") &&
        user.profile.only_archive_bit != pol.only_archive_bit)
        return fail("only-archive-bit", change_show(pol.only_archive_bit),
                    change_show(user.profile.only_archive_bit));
    if (pol.has_eventlog && user_key_for_conflict(user, "eventlog") &&
        user.eventlog != pol.eventlog)
        return fail("eventlog", change_show(pol.eventlog), change_show(user.eventlog));
    if (pol.has_schedule_minutes && user_key_for_conflict(user, "schedule-minutes") &&
        user.schedule_minutes != pol.schedule_minutes)
        return fail("schedule-minutes", std::to_string(pol.schedule_minutes),
                    std::to_string(user.schedule_minutes));
    err.clear();
    return false;
}

void policy_resolve(const RunSettings& user, const PolicySettings& pol,
                    PolicyEffective& out) {
    out = PolicyEffective{};
    out.values = user;
    static const char* const keys[] = {
        "targets", "engine", "threads", "priority", "exclude", "only-ext",
        "only-newer", "only-owner", "only-archive-bit", "include-meta",
        "follow-reparse", "no-dedupe", "export.format", "export.out",
        "export.columns", "export.depth", "export.min-size", "export.elements",
        "schedule-minutes", "log-level", "eventlog",
    };
    for (const char* k : keys)
        out.source[k] = runsettings_key_set(user, k) ? "user" : "default";
    out.source["max-depth"] = "default";
    out.source["allow-bind"] = "default";

    ScanProfile& p = out.values.profile;
    if (pol.has_engine) { p.engine = pol.engine; out.source["engine"] = "policy"; }
    if (pol.has_threads) { p.threads = pol.threads; out.source["threads"] = "policy"; }
    if (pol.has_priority) { p.priority = pol.priority; out.source["priority"] = "policy"; }
    if (pol.has_excludes) { p.excludes = pol.excludes; out.source["exclude"] = "policy"; }
    if (pol.has_only_ext) { p.only_ext = pol.only_ext; out.source["only-ext"] = "policy"; }
    if (pol.has_only_newer) { p.only_newer = pol.only_newer; out.source["only-newer"] = "policy"; }
    if (pol.has_only_owner) { p.only_owner = pol.only_owner; out.source["only-owner"] = "policy"; }
    if (pol.has_only_archive_bit) {
        p.only_archive_bit = pol.only_archive_bit;
        out.source["only-archive-bit"] = "policy";
    }
    if (pol.has_eventlog) {
        out.values.eventlog = pol.eventlog;
        out.source["eventlog"] = "policy";
    }
    if (pol.has_schedule_minutes) {
        out.values.schedule_minutes = pol.schedule_minutes;
        out.source["schedule-minutes"] = "policy";
    }
    if (pol.has_max_depth) {
        out.max_depth = (int)pol.max_depth;
        out.source["max-depth"] = "policy";
    }
    if (pol.has_allow_bind) {
        out.allow_bind = pol.allow_bind;
        out.source["allow-bind"] = "policy";
    } else {
        out.allow_bind = false;   // default deny
    }
}

// ===========================================================================
// runsettings: Linux runtime half (store, policy file, elevation)
// ===========================================================================
bool policy_test_hooks_armed = false;

bool policy_process_elevated(void) { return geteuid() == 0; }

bool policy_env_hooks_allowed(void) {
    return policy_test_hooks_armed || policy_process_elevated();
}

bool runsettings_store_path(std::string& path, std::string& err) {
    // $XDG_CONFIG_HOME/volundex/runsettings.json, else ~/.config/volundex/...
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");
    if (xdg && *xdg) {
        path = std::string(xdg) + "/volundex/runsettings.json";
        return true;
    }
    if (home && *home) {
        path = std::string(home) + "/.config/volundex/runsettings.json";
        return true;
    }
    err = "neither XDG_CONFIG_HOME nor HOME is set; there is no per-user settings location";
    return false;
}

bool policy_file_path(std::string& path, std::string& err) {
    path.clear();
    (void)err;
    const char* ov = policy_env_hooks_allowed() ? getenv("VOLUNDEX_POLICY_FILE") : nullptr;
    if (ov && *ov) {
        if (std::string(ov) == "none") return true;   // file layer disabled
        path = ov;
        return true;
    }
    // Linux has no registry and no ProgramFiles: the machine-wide policy is
    // /etc/volundex/policy.json, which only root can write.
    path = "/etc/volundex/policy.json";
    return true;
}

bool policy_load(PolicySettings& out, std::string& err) {
    // No registry layer on Linux: the machine policy is the policy file only.
    PolicySettings merged;
    std::string path, perr;
    if (!policy_file_path(path, perr)) {
        err = perr;
        return false;
    }
    if (!path.empty()) {
        FILE* probe = fopen(path.c_str(), "rb");
        if (probe) {
            fclose(probe);
            PolicySettings fp;
            if (!policy_parse_file(path, fp, err)) return false;
            merged = fp;
        } else if (errno != ENOENT) {
            err = "policy file " + path + ": cannot read: " + strerror(errno);
            return false;
        }
    }
    out = std::move(merged);
    return true;
}

bool runsettings_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    const std::string full =
        "{\n  // nightly fleet run\n  \"version\": 1,\n"
        "  \"targets\": [\"/home\", \"/srv\"],\n  \"engine\": \"walk\",\n"
        "  \"threads\": 8,\n  \"priority\": \"idle\",\n"
        "  \"exclude\": [\"*node_modules*\"],\n  \"only-ext\": \"jpg,png\",\n"
        "  \"only-newer\": \"30d\",\n  \"only-owner\": \"root\",\n"
        "  \"only-archive-bit\": true,\n  \"include-meta\": true,\n"
        "  \"follow-reparse\": false,\n  \"no-dedupe\": true,\n"
        "  \"export\": {\"format\": \"csv\", \"out\": \"/tmp/daily.csv\",\n"
        "             \"columns\": \"name,size\", \"depth\": 3, \"min-size\": \"1M\",\n"
        "             \"elements\": \"folders\"},\n"
        "  \"schedule-minutes\": 1440,\n  \"log-level\": \"info\",\n  \"eventlog\": true\n}\n";
    {
        RunSettings s; std::string err;
        const bool got = runsettings_parse(full, s, err);
        check("settings/full", got && s.profile.targets.size() == 2 &&
                                   s.profile.targets[1] == "/srv" && s.profile.threads == 8 &&
                                   s.profile.excludes.size() == 1 && s.profile.exp.depth == 3 &&
                                   s.schedule_minutes == 1440 && s.eventlog && err.empty(), err);
        check("settings/present-keys", s.present_keys.size() == 17,
              std::to_string(s.present_keys.size()));
    }
    {
        const std::string text = "{\"targets\": [\"/\"], \"schedule-minutes\": \"daily\"}";
        RunSettings s; std::string err;
        const bool got = runsettings_parse(text, s, err);
        check("settings/wrong-type", !got && err.find("schedule-minutes") != std::string::npos &&
                                         err.find("expected an integer") != std::string::npos &&
                                         err.find("at byte " + std::to_string(text.find("\"daily\""))) !=
                                             std::string::npos, err);
    }
    {
        const std::string text = "{\"targets\": [\"/\"], \"widi\": true}";
        RunSettings s; std::string err;
        check("settings/unknown-key", !runsettings_parse(text, s, err) &&
                                          err.find("unknown key 'widi'") != std::string::npos, err);
    }
    {
        const std::string text = "{\"targets\": [\"/\"], \"export\": {\"out\": \"/tmp/r.csv\"}}";
        RunSettings s; std::string err;
        check("settings/export-format-required", !runsettings_parse(text, s, err) &&
                                                     err.find("export.format") != std::string::npos, err);
    }
    {
        RunSettings s; std::string err;
        check("settings/malformed", !runsettings_parse("{\n \"targets\": [\"/\"],\n \"threads\": 8\n", s, err) &&
                                        err.find("parse error at byte") != std::string::npos, err);
    }
    {
        RunSettings s; std::string err;
        check("settings/empty-object", runsettings_parse("{}", s, err), err);
    }
    {
        RunSettings a, b; std::string err;
        runsettings_parse(full, a, err);
        runsettings_parse(full, b, err);
        std::vector<std::string> ch;
        runsettings_changes(a, b, ch);
        check("settings/changes/equal", ch.empty());
        b.profile.threads = 4;
        b.eventlog = false;
        runsettings_changes(a, b, ch);
        check("settings/changes/diff", ch.size() == 2 && ch[0] == "threads: 8 -> 4" &&
                                           ch[1] == "eventlog: true -> false",
              ch.empty() ? std::string() : ch[0]);
        const std::string canon = runsettings_canonical_text(a);
        RunSettings c;
        check("settings/canonical-round-trip",
              runsettings_parse(canon, c, err) && c.profile.threads == 8 && c.schedule_minutes == 1440 &&
                  c.profile.exp.out == "/tmp/daily.csv", err);
    }
    {
        RunSettings s; std::string err;
        runsettings_parse("{\"targets\": [\"/\"], \"threads\": 2, \"schedule-minutes\": 60,\n"
                          " \"log-level\": \"debug\"}", s, err);
        RunSettingsOverrides o;
        o.has_schedule_minutes = true; o.schedule_minutes = 5;
        o.has_log_level = true; o.log_level = "quiet";
        o.profile.has_threads = true; o.profile.threads = 16;
        runsettings_apply_overrides(s, o);
        check("settings/overrides", s.schedule_minutes == 5 && s.log_level == "quiet" &&
                                        s.profile.threads == 16, err);
        check("settings/check", runsettings_check(s, err), err);
        RunSettings bad; bad.schedule_minutes = -1;
        check("settings/check/range", !runsettings_check(bad, err) &&
                                          err.find("schedule-minutes") != std::string::npos, err);
    }
    {
        std::string path, err;
        const bool got = runsettings_store_path(path, err);
        check("settings/store-path", got && path.find("volundex/runsettings.json") != std::string::npos,
              path + " " + err);
        const std::string def = runsettings_default_text();
        RunSettings s;
        check("settings/default-text-parses", runsettings_parse(def, s, err), err);
    }
    {
        // policy: safe subset only, registry keys rejected
        PolicySettings p; std::string err;
        check("policy/ok", policy_parse("{\"threads\": 4, \"allow-bind\": true, \"max-depth\": 10}", p, err) &&
                               p.has_threads && p.threads == 4 && p.allow_bind && p.max_depth == 10, err);
        check("policy/unknown-key", !policy_parse("{\"targets\": [\"/\"]}", p, err) &&
                                        err.find("unknown key 'targets'") != std::string::npos, err);
        check("policy/allow-remote-conflict",
              !policy_parse("{\"allow-bind\": true, \"allow-remote\": false}", p, err), err);
        check("policy/bad-type", !policy_parse("{\"threads\": \"many\"}", p, err), err);
        PolicySettings pol;
        policy_parse("{\"threads\": 4, \"allow-bind\": true}", pol, err);
        RunSettings user; user.profile.threads = 8;
        check("policy/conflict", policy_settings_conflict(user, pol, err) &&
                                     err.find("threads") != std::string::npos, err);
        user.profile.threads = 4;
        check("policy/no-conflict", !policy_settings_conflict(user, pol, err), err);
        PolicyEffective eff;
        policy_resolve(user, pol, eff);
        check("policy/resolve", eff.values.profile.threads == 4 &&
                                    eff.source["threads"] == "policy" && eff.allow_bind &&
                                    eff.source["max-depth"] == "default", err);
    }
    {
        PolicySettings p; std::string err;
        policy_parse("{\"allow-bind\": false}", p, err);
        PolicyEffective eff;
        policy_resolve(RunSettings{}, p, eff);
        check("policy/allow-bind-deny-by-default", !eff.allow_bind, eff.source["allow-bind"]);
    }
    return ok;
}

// ===========================================================================
// targets: POSIX path handling (realpath, opendir globs, /proc mounts)
// ===========================================================================
std::string targets_file_text(const std::string& bytes) {
    if (bytes.size() >= 3 && (unsigned char)bytes[0] == 0xEF &&
        (unsigned char)bytes[1] == 0xBB && (unsigned char)bytes[2] == 0xBF)
        return bytes.substr(3);
    if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFF &&
        (unsigned char)bytes[1] == 0xFE) {
        std::wstring w;
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            w.push_back((wchar_t)((unsigned char)bytes[i] | ((unsigned char)bytes[i + 1] << 8)));
        return wide_to_utf8(w);
    }
    if (bytes.size() >= 2 && (unsigned char)bytes[0] == 0xFE &&
        (unsigned char)bytes[1] == 0xFF) {
        std::wstring w;
        for (size_t i = 2; i + 1 < bytes.size(); i += 2)
            w.push_back((wchar_t)(((unsigned char)bytes[i] << 8) | (unsigned char)bytes[i + 1]));
        return wide_to_utf8(w);
    }
    return bytes;
}

std::vector<std::string> targets_parse_list(const std::string& body) {
    std::vector<std::string> out;
    std::string text = body;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF)
        text.erase(0, 3);
    size_t i = 0;
    while (i <= text.size()) {
        size_t nl = text.find('\n', i);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(i, nl - i);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        i = nl + 1;
        size_t b = 0;
        while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
        if (b >= line.size()) continue;
        if (line[b] == '#') continue;
        line = line.substr(b);
        if (line.size() >= 2 && line.front() == '"' && line.back() == '"')
            line = line.substr(1, line.size() - 2);
        if (!line.empty()) out.push_back(line);
        if (nl == text.size()) break;
    }
    return out;
}

namespace {
} // namespace

bool targets_is_within(const std::wstring& a, const std::wstring& b) {
    if (a.size() < b.size()) return false;
    if (a.compare(0, b.size(), b) != 0) return false;   // names are case-sensitive
    if (a.size() == b.size()) return true;
    if (b.back() == L'/') return true;
    return a[b.size()] == L'/';
}

bool targets_split_glob(const std::wstring& pattern, std::wstring& dir, std::wstring& leaf) {
    const size_t star = pattern.find_first_of(L"*?");
    if (star == std::wstring::npos) return false;
    const size_t sep = pattern.find_last_of(L'/');
    if (sep == std::wstring::npos) {
        dir.clear();
        leaf = pattern;
        return true;
    }
    dir = pattern.substr(0, sep);
    leaf = pattern.substr(sep + 1);
    return true;
}

bool targets_prune(const std::vector<std::wstring>& in, std::vector<std::wstring>& out,
                   std::string& err) {
    out.clear();
    err.clear();
    for (const auto& p : in) {
        bool dup = false;
        for (const auto& q : out)
            if (p == q) { dup = true; break; }
        if (!dup) out.push_back(p);
    }
    for (size_t i = 0; i < out.size(); ++i) {
        for (size_t j = 0; j < out.size(); ++j) {
            if (i == j) continue;
            if (targets_is_within(out[i], out[j])) {
                err = wide_to_utf8(out[i]) + " is inside " + wide_to_utf8(out[j]) +
                      " - drop the nested path; scanning " + wide_to_utf8(out[j]) +
                      " already covers it, and keeping both would count the same files twice";
                out.clear();
                return false;
            }
        }
    }
    return true;
}

int targets_priority(const std::string& name, std::string& err) {
    // THREAD_PRIORITY_* values; the Linux ScanPriority applies nice(2) by the
    // same scale, so the mapping is kept for the caller's comparison.
    err.clear();
    if (name == "idle")    return -15;
    if (name == "lowest")  return -2;
    if (name == "normal")  return 0;
    if (name == "above")   return 1;
    if (name == "highest") return 2;
    err = "unknown priority '" + name + "'";
    return 0;
}

namespace {
// POSIX normalisation: absolute, realpath()-canonical, no trailing '/' except
// the root. Returns false with a message when the path does not exist.
bool lin_normalise_target(const std::string& in, std::wstring& out, std::string& err) {
    if (in.empty()) { err = "path is required"; return false; }
    if (in.find('\0') != std::string::npos) { err = "path contains a NUL byte"; return false; }
    char buf[PATH_MAX];
    if (!realpath(utf8_to_native(in).c_str(), buf)) {
        err = "target does not exist: " + in;
        return false;
    }
    std::string s = buf;
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    out = native_to_wide(s);
    return true;
}
} // namespace

bool targets_expand_glob(const std::string& pattern, std::vector<std::wstring>& out,
                         std::string& err) {
    out.clear();
    err.clear();
    // Component by component; each wildcard component matches exactly one
    // level (the children of its prefix), never descendants.
    std::vector<std::string> prefixes;
    prefixes.push_back(pattern.find('/') == 0 ? "/" : ".");
    size_t start = pattern.find('/') == 0 ? 1 : 0;
    while (start <= pattern.size()) {
        size_t sep = pattern.find('/', start);
        if (sep == std::string::npos) sep = pattern.size();
        const std::string comp = pattern.substr(start, sep - start);
        start = sep + 1;
        if (comp.empty()) continue;
        std::vector<std::string> next;
        const bool wildcard = comp.find('*') != std::string::npos || comp.find('?') != std::string::npos;
        for (const std::string& pre : prefixes) {
            if (!wildcard) {
                next.push_back((pre == "/" ? "/" : pre + "/") + utf8_to_native(comp));
                continue;
            }
            DIR* d = opendir(pre.c_str());
            if (!d) continue;
            struct dirent* de;
            while ((de = readdir(d)) != nullptr) {
                if (de->d_name[0] == '.' && (de->d_name[1] == 0 ||
                    (de->d_name[1] == '.' && de->d_name[2] == 0))) continue;
                const std::string leaf = de->d_name;
                if (!linux_exclude_glob(utf8_to_wide(comp), native_to_wide(leaf))) continue;
                const std::string child = pre == "/" ? "/" + leaf : pre + "/" + leaf;
                struct stat sb;
                if (stat(child.c_str(), &sb) != 0 || !S_ISDIR(sb.st_mode)) continue;
                next.push_back(child);
            }
            closedir(d);
        }
        prefixes.swap(next);
        if (prefixes.empty()) break;
    }
    if (prefixes.empty()) {
        err = "wildcard matched nothing: " + pattern;
        return false;
    }
    std::sort(prefixes.begin(), prefixes.end());
    prefixes.erase(std::unique(prefixes.begin(), prefixes.end()), prefixes.end());
    for (const auto& p : prefixes) {
        std::wstring w;
        std::string e;
        if (!lin_normalise_target(native_to_utf8(p), w, e)) {
            err = "wildcard target " + pattern + ": " + e;
            return false;
        }
        out.push_back(w);
    }
    return true;
}

bool targets_resolve(const std::vector<std::string>& raw, std::vector<std::wstring>& out,
                     std::string& err) {
    out.clear();
    err.clear();
    std::vector<std::wstring> norm;
    for (const auto& r : raw) {
        if (r.find('*') == std::string::npos && r.find('?') == std::string::npos) {
            std::wstring w;
            if (!lin_normalise_target(r, w, err)) return false;
            norm.push_back(w);
        } else {
            std::vector<std::wstring> expanded;
            if (!targets_expand_glob(r, expanded, err)) return false;
            for (const auto& e : expanded) norm.push_back(e);
        }
    }
    std::vector<std::wstring> pruned;
    if (!targets_prune(norm, pruned, err)) return false;
    out.swap(pruned);
    return true;
}

std::vector<DriveInfo> drives_list() {
    // Every mounted filesystem with a device, in mount-point order. Linux has
    // no drive letters: letter stays 0 and path is the mount point.
    std::vector<DriveInfo> out;
    FILE* f = fopen("/proc/self/mounts", "rb");
    if (!f) return out;
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        char dev[512], mnt[512], fs[128];
        if (sscanf(line, "%511s %511s %127s", dev, mnt, fs) != 3) continue;
        DriveInfo d;
        d.letter = 0;
        d.path = mnt;
        d.fs = fs;
        d.type = strncmp(dev, "//", 2) == 0 ? "network" : "fixed";
        d.fixed = d.type == "fixed";
        struct statvfs vfs;
        if (statvfs(mnt, &vfs) == 0) {
            d.ready = true;
            d.capacity = (uint64_t)vfs.f_blocks * (uint64_t)vfs.f_frsize;
            d.free = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        }
        out.push_back(d);
    }
    fclose(f);
    return out;
}

// ScanPriority: Linux has no per-thread priority scan of another process's
// threads; a scan runs at the process's own nice level. The class keeps the
// requested value so callers compile unchanged.
struct ScanPriority::Impl { int priority = 0; };
ScanPriority::ScanPriority(int priority) {
    impl_ = new Impl();
    impl_->priority = priority;
    // Every thread started after this inherits it. There is no way back up for
    // an ordinary user, so it holds for the rest of the process.
    if (priority < 0 && nice(priority <= -15 ? 19 : 10) == -1) { /* already nicer */ }
}
ScanPriority::~ScanPriority() { delete impl_; impl_ = nullptr; }
void ScanPriority::priority_pass(Impl&) {}

// ===========================================================================
// volumes: /proc/self/mounts + statvfs capacity; S.M.A.R.T. is Windows-only
// ===========================================================================
std::string volume_verdict(bool answered, bool failing, DWORD) {
    if (!answered) return "unknown";
    return failing ? "predicted-failure" : "ok";
}

std::string volume_error_text(DWORD err) {
    switch (err) {
        case 0: return "no error";
        case 5:
            return "access denied (error 5) - Windows withholds S.M.A.R.T. from "
                   "unelevated processes; try an elevated shell";
        default: {
            char buf[96];
            snprintf(buf, sizeof buf,
                     "S.M.A.R.T. failure prediction is Windows-only (win32 error %lu)",
                     (unsigned long)err);
            return buf;
        }
    }
}

std::string volume_bus_name(uint32_t bus_type) {
    switch (bus_type) {
        case 0x00: return "unknown bus";
        case 0x01: return "scsi";
        case 0x02: return "atapi";
        case 0x03: return "ata";
        case 0x06: return "fibre";
        case 0x07: return "usb";
        case 0x08: return "raid";
        case 0x09: return "iscsi";
        case 0x0A: return "sas";
        case 0x0B: return "sata";
        case 0x0C: return "sd";
        case 0x0D: return "mmc";
        case 0x0E: return "virtual";
        case 0x0F: return "file-backed virtual";
        case 0x10: return "storage spaces";
        case 0x11: return "nvme";
        case 0x12: return "scm";
        case 0x13: return "ufs";
        default:   return "unknown bus";
    }
}

bool volume_parse_predict(const uint8_t* data, size_t len, bool& failing, bool& smart,
                          uint32_t& reallocated, uint32_t& pending, std::string& detail) {
    failing = false;
    smart = false;
    reallocated = 0;
    pending = 0;
    detail.clear();
    if (!data || len < 4) {
        detail = "the device returned no failure-prediction data";
        return false;
    }
    uint32_t flag = 0;
    std::memcpy(&flag, data, 4);
    failing = flag != 0;
    detail = failing ? "the device predicts an imminent failure (S.M.A.R.T. status)"
                     : "the device answers and predicts no failure";
    return true;
}

std::vector<VolumeHealth> volumes_health() {
    // Capacity and free space come from statvfs; the device answers no
    // geometry and no failure prediction on Linux (those are DeviceIoControl),
    // so `answered` stays false and the verdict stays "unknown" - never "ok".
    std::vector<VolumeHealth> out;
    for (const DriveInfo& d : drives_list()) {
        VolumeHealth vh;
        vh.drive = d;
        vh.geometry_answered = false;
        vh.bus_answered = false;
        vh.predict_answered = false;
        vh.verdict = volume_verdict(vh.predict_answered, vh.predict_failure, 5);
        vh.detail = "S.M.A.R.T. failure prediction is Windows-only; capacity and "
                    "free space come from statvfs";
        out.push_back(vh);
    }
    return out;
}

bool volumes_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* n, bool c, const std::string& d = {}) {
        report += std::string(c ? "PASS " : "FAIL ") + n;
        if (!d.empty()) report += "  (" + d + ")";
        report += "\n";
        if (!c) ok = false;
    };
    check("volumes/verdict/unknown", volume_verdict(false, true, 5) == "unknown");
    check("volumes/verdict/ok", volume_verdict(true, false, 0) == "ok");
    check("volumes/verdict/failing", volume_verdict(true, true, 0) == "predicted-failure");
    check("volumes/error/success", volume_error_text(0) == "no error");
    check("volumes/error/denied", volume_error_text(5).find("access denied") != std::string::npos);
    check("volumes/error/other", volume_error_text(1).find("Windows-only") != std::string::npos);
    check("volumes/bus/nvme", volume_bus_name(0x11) == "nvme");
    check("volumes/bus/sata", volume_bus_name(0x0B) == "sata");
    check("volumes/bus/unknown", volume_bus_name(0xFF) == "unknown bus");
    const uint8_t good[4] = {0, 0, 0, 0};
    bool failing = true, smart = true;
    uint32_t re = 1, pe = 1;
    std::string detail;
    check("volumes/predict/ok", volume_parse_predict(good, sizeof good, failing, smart, re, pe, detail) &&
                                    !failing && !smart && re == 0 && pe == 0 &&
                                    detail.find("predicts no failure") != std::string::npos, detail);
    const uint8_t bad[4] = {1, 0, 0, 0};
    check("volumes/predict/failing", volume_parse_predict(bad, sizeof bad, failing, smart, re, pe, detail) &&
                                         failing && detail.find("imminent failure") != std::string::npos,
          detail);
    check("volumes/predict/short", !volume_parse_predict(good, 2, failing, smart, re, pe, detail) &&
                                       detail.find("no failure-prediction data") != std::string::npos,
          detail);
    const std::vector<VolumeHealth> vhs = volumes_health();
    bool any_unknown = !vhs.empty();
    for (const auto& v : vhs)
        if (v.verdict != "unknown" || v.predict_answered) any_unknown = false;
    check("volumes/health/unknown-never-ok", any_unknown, std::to_string(vhs.size()) + " mounts");
    return ok;
}

// ===========================================================================
// VHD / VHDX images: the reader opens the file through Win32 share modes and
// is written for Windows; Linux refuses instead of returning a broken image.
// ===========================================================================
namespace vhd {

std::unique_ptr<VolumeReader> open(const std::wstring&, Info& info, std::string& err) {
    info = Info{};
    err = "VHD/VHDX images are Windows-only: the image reader is not ported to Linux";
    return nullptr;
}

bool probe(const std::wstring&, Info& info, std::string& err) {
    info = Info{};
    err = "VHD/VHDX images are Windows-only: the image reader is not ported to Linux";
    return false;
}

bool selftest(std::string& report) {
    report += "SKIP vhd (VHD/VHDX images are Windows-only)\n";
    return true;
}

} // namespace vhd

bool vhd_selftest(std::string& report) { return vhd::selftest(report); }

} // namespace volundex
