// Volundex - Volume Shadow Copy (VSS) enumeration, path mapping and creation
// SPDX-License-Identifier: Apache-2.0
//
// The VSS API is reached through IVssBackupComponents (vssapi.dll). Not every
// mingw-w64 toolchain ships a declaration of it, so the COM vtable is laid out
// here as a plain struct. The layout is copied from
// vsbackup.h (Windows SDK 10, IID_IVssBackupComponents
// 665c1d5f-c218-414d-a05d-7fef5f9d5c86): every method the interface declares
// before the one we call keeps its slot, the ones we call are typed, the rest
// stay opaque. VSS_SNAPSHOT_PROP is copied the same way, from vss.h.
//
// Enumeration/mapping is read-only by construction. Creation and deletion live
// in vss_create()/vss_delete() and are only reached from the explicit
// `--vss-create` command path (never from selftest or any default path); both
// check for an elevated token before touching COM.
#include "vss.h"

#include "common.h"
#include <windows.h>
#include <objbase.h>  // CoInitializeEx/CoUninitialize (excluded by LEAN_AND_MEAN)
#include <cstdio>
#include <cstring>

namespace volundex {
namespace {

// VSS_SNAPSHOT_PROP (vss.h), field-for-field; defined below, declared here for the vtable.
struct VssSnapshotProp;

// ---------------------------------------------------------------- COM layout
// IVssBackupComponents vtable (vsbackup.h, method order as shipped):
//   0..2  IUnknown            3  GetWriterComponentsCount
//   4     GetWriterComponents 5  InitializeForBackup      6  SetBackupState
//   7     InitializeForRestore 8 SetRestoreState          9  GatherWriterMetadata
//  10     GetWriterMetadataCount 11 GetWriterMetadata      12 FreeWriterMetadata
//  13     AddComponent         14 PrepareForBackup          15 AbortBackup
//  16     GatherWriterStatus   17 GetWriterStatusCount      18 FreeWriterStatus
//  19     GetWriterStatus      20 SetBackupSucceeded        21 SetBackupOptions
//  22     SetSelectedForRestore 23 SetRestoreOptions        24 SetAdditionalRestores
//  25     SetPreviousBackupStamp 26 SaveAsXML               27 BackupComplete
//  28     AddAlternativeLocationMapping 29 AddRestoreSubcomponent
//  30     SetFileRestoreStatus 31 AddNewTarget              32 SetRangesFilePath
//  33     PreRestore           34 PostRestore               35 SetContext
//  36     StartSnapshotSet     37 AddToSnapshotSet          38 DoSnapshotSet
//  39     DeleteSnapshots      40 ImportSnapshots           41 BreakSnapshotSet
//  42     GetSnapshotProperties 43 Query                    44 IsVolumeSupported
//  45     DisableWriterClasses 46 EnableWriterClasses       47 DisableWriterInstances
//  48     ExposeSnapshot       49 RevertToSnapshot          50 QueryRevertStatus
struct VssBackupVtbl {
    void* pre[5];  // QueryInterface, AddRef, Release, GetWriterComponentsCount, GetWriterComponents
    HRESULT (__stdcall *InitializeForBackup)(void* self, const wchar_t* bstr_xml);  // slot 5
    HRESULT (__stdcall *SetBackupState)(void* self, BOOL select_components,
                                        BOOL backup_bootable_system_state,
                                        int component_type, BOOL partial_file_support); // slot 6
    void* mid_restore[7];   // InitializeForRestore .. AddComponent (slots 7..13)
    HRESULT (__stdcall *PrepareForBackup)(void* self, void** pp_async);  // slot 14
    HRESULT (__stdcall *AbortBackup)(void* self);                        // slot 15
    void* mid_writer[11];   // GatherWriterStatus .. SaveAsXML (slots 16..26)
    HRESULT (__stdcall *BackupComplete)(void* self, void** pp_async);    // slot 27
    void* mid_alt[7];       // AddAlternativeLocationMapping .. PostRestore (slots 28..34)
    HRESULT (__stdcall *SetContext)(void* self, long ctx);                          // slot 35
    HRESULT (__stdcall *StartSnapshotSet)(void* self, GUID* p_set_id);              // slot 36
    HRESULT (__stdcall *AddToSnapshotSet)(void* self, const wchar_t* volume_path,
                                          GUID provider_id, GUID* p_snapshot_id);   // slot 37
    HRESULT (__stdcall *DoSnapshotSet)(void* self, void** pp_async);                // slot 38
    HRESULT (__stdcall *DeleteSnapshots)(void* self, GUID source_object_id,
                                         int source_object_type, BOOL force_delete,
                                         long* deleted, GUID* nondeleted_id);       // slot 39
    void* tail_import[2];   // ImportSnapshots, BreakSnapshotSet (slots 40..41)
    HRESULT (__stdcall *GetSnapshotProperties)(void* self, GUID snapshot_id,
                                               VssSnapshotProp* p_prop);            // slot 42
    HRESULT (__stdcall *Query)(void* self, const GUID* queried, int queried_type,
                               int returned_type, void** pp_enum);                  // slot 43
};
struct VssBackup {
    VssBackupVtbl* lpVtbl;
};

// IVssAsync vtable: 0..2 IUnknown, 3 Cancel, 4 Wait, 5 QueryStatus.
struct VssAsyncVtbl {
    void* unknown[3];
    HRESULT (__stdcall *Cancel)(void* self);                       // slot 3
    HRESULT (__stdcall *Wait)(void* self, DWORD milliseconds);     // slot 4
    HRESULT (__stdcall *QueryStatus)(void* self, HRESULT* result,
                                     int* reserved);               // slot 5
};
struct VssAsync {
    VssAsyncVtbl* lpVtbl;
};

// IVssEnumObject vtable: 0..2 IUnknown, 3 Next, 4 Skip, 5 Reset, 6 Clone.
struct VssEnumVtbl {
    void* unknown[3];
    HRESULT (__stdcall *Next)(void* self, unsigned long celt, void* rgelt,
                              unsigned long* fetched);  // rgelt: VSS_OBJECT_PROP*
    void* skip;
    void* reset;
    void* clone;
};
struct VssEnum {
    VssEnumVtbl* lpVtbl;
};

// VSS_SNAPSHOT_PROP (vss.h), field-for-field.
struct VssSnapshotProp {
    GUID     id;
    GUID     set_id;
    long     snapshots_count;
    wchar_t* device;            // \\?\GLOBALROOT\Device\HarddiskVolumeShadowCopyN
    wchar_t* original_volume;   // \\.\C: or \\?\Volume{...}
    wchar_t* originating_machine;
    wchar_t* service_machine;
    wchar_t* exposed_name;
    wchar_t* exposed_path;
    GUID     provider;
    long     attributes;
    long long created_filetime; // VSS_TIMESTAMP (FILETIME storage)
    long     status;
};
// VSS_OBJECT_PROP: Type + Obj union; only the snapshot arm is ever returned.
struct VssObjectProp {
    int             type;       // VSS_OBJECT_SNAPSHOT == 3
    VssSnapshotProp snap;
};

extern "C" {
// vssapi.dll exports, declared instead of pulled from the SDK's vsbackup.h.
HRESULT __stdcall CreateVssBackupComponentsInternal(VssBackup** pp_backup);
void __stdcall VssFreeSnapshotPropertiesInternal(VssSnapshotProp* prop);
}

// IVssAsync results: both "done" and "not done yet" are success codes.
constexpr HRESULT VSS_S_ASYNC_PENDING   = (HRESULT)0x00042309L;
constexpr HRESULT VSS_S_ASYNC_FINISHED  = (HRESULT)0x0004230AL;
constexpr HRESULT VSS_S_ASYNC_CANCELLED = (HRESULT)0x0004230BL;
constexpr HRESULT HR_ASYNC_TIMEOUT      = (HRESULT)0x800705B4L;   // ERROR_TIMEOUT
constexpr HRESULT HR_ASYNC_CANCELLED    = (HRESULT)0x800704C7L;   // ERROR_CANCELLED

// Object types and contexts (vss.h); only the values used below.
constexpr int VSS_OBJECT_NONE     = 1;
constexpr int VSS_OBJECT_SNAPSHOT = 3;
constexpr long VSS_CTX_BACKUP     = 0;
constexpr long VSS_CTX_ALL        = 0xffffffff;
// Creation contexts. Both leave the writers (databases, registry, ...) out: a
// size scan needs a consistent file system, not a restorable application, and
// without writers there is no PrepareForBackup/BackupComplete protocol to run.
constexpr long VSS_CTX_FILE_SHARE_BACKUP = 0x10;  // goes away with its session
constexpr long VSS_CTX_NAS_ROLLBACK      = 0x19;  // persistent, for --vss-keep
constexpr int  VSS_BT_COPY = 5;  // VSS_BACKUP_TYPE; 0 (undefined) is refused

// HRESULTs (vsserror.h / winerror.h) the refusals name explicitly.
constexpr long HR_E_ACCESSDENIED            = 0x80070005L;
constexpr long HR_E_OUTOFMEMORY             = 0x8007000EL;
constexpr long HR_E_INVALIDARG              = 0x80070057L;
constexpr long HR_E_UNEXPECTED              = 0x8000FFFFL;
constexpr long HR_VSS_E_BAD_STATE           = 0x80042301L;
constexpr long HR_VSS_E_UNEXPECTED          = 0x80042302L;
constexpr long HR_VSS_E_PROVIDER_NOT_REGISTERED = 0x80042304L;
constexpr long HR_VSS_E_PROVIDER_VETO       = 0x80042306L;
constexpr long HR_VSS_E_OBJECT_NOT_FOUND    = 0x80042308L;
constexpr long HR_VSS_E_VOLUME_NOT_SUPPORTED= 0x8004230CL;
constexpr long HR_VSS_E_FLUSH_WRITES_TIMEOUT= 0x80042313L;
constexpr long HR_VSS_E_HOLD_WRITES_TIMEOUT = 0x80042314L;
constexpr long HR_VSS_E_SNAPSHOT_SET_IN_PROGRESS = 0x80042316L;
constexpr long HR_VSS_E_INSUFFICIENT_STORAGE= 0x8004231FL;

// ------------------------------------------------------------------- strings
void trim(std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) --b;
    s = s.substr(a, b - a);
}

// VSS pads some property strings with trailing blanks; strip them so device
// paths survive as-is in a shell.
std::string vss_string(const wchar_t* w) {
    std::string s = w ? wide_to_utf8(w) : std::string();
    trim(s);
    return s;
}

std::string vss_hex(unsigned v, int width) {
    char buf[16];
    snprintf(buf, sizeof buf, "%0*X", width, v);
    return buf;
}

std::string vss_guid_to_string(const GUID& g) {
    // "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", braced, uppercase.
    return "{" + vss_hex((unsigned)g.Data1, 8) + "-" + vss_hex(g.Data2, 4) + "-" +
           vss_hex(g.Data3, 4) + "-" + vss_hex(g.Data4[0], 2) + vss_hex(g.Data4[1], 2) +
           "-" + vss_hex(g.Data4[2], 2) + vss_hex(g.Data4[3], 2) + vss_hex(g.Data4[4], 2) +
           vss_hex(g.Data4[5], 2) + vss_hex(g.Data4[6], 2) + vss_hex(g.Data4[7], 2) + "}";
}

int vss_hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Strip \\?\ and \\.\ device prefixes, fold slashes, drop trailing separators.
// Used for volume names and for the live path that gets mapped.
std::string vss_strip_prefix(std::string s) {
    for (char& c : s) if (c == '/') c = '\\';
    if (s.size() >= 4 && s.compare(0, 4, "\\\\?\\") == 0) s = s.substr(4);
    if (s.size() >= 4 && s.compare(0, 4, "\\\\.\\") == 0) s = s.substr(4);
    while (s.size() > 1 && s.back() == '\\') s.pop_back();
    return s;
}

// ---------------------------------------------------------------- service
// VSS is a demand-start service: COM starts it for its first caller and it
// stops itself again when idle, so "not running" is its normal state and no
// reason to refuse. Only a service that cannot start is. Returns "" when the
// VSS API may be called; otherwise what is wrong and how to fix it.
std::string vss_service_refusal(bool installed, DWORD start_type) {
    if (!installed)
        return "the Volume Shadow Copy service (VSS) is not installed on this machine";
    if (start_type == SERVICE_DISABLED)
        return "the Volume Shadow Copy service (VSS) is disabled; allow it to start "
               "with an elevated `sc.exe config VSS start= demand`";
    return {};
}

std::string vss_service_check() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return {};  // cannot ask - let the VSS API answer instead
    std::string why;
    SC_HANDLE svc = OpenServiceW(scm, L"VSS", SERVICE_QUERY_CONFIG);
    if (svc) {
        alignas(QUERY_SERVICE_CONFIGW) BYTE buf[8192];  // the documented maximum
        DWORD need = 0;
        if (QueryServiceConfigW(svc, (QUERY_SERVICE_CONFIGW*)buf, sizeof buf, &need))
            why = vss_service_refusal(true, ((QUERY_SERVICE_CONFIGW*)buf)->dwStartType);
        CloseServiceHandle(svc);
    } else if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
        why = vss_service_refusal(false, 0);
    }
    CloseServiceHandle(scm);
    return why;
}

// VSS names the source volume by GUID (\\?\Volume{...}\), never by letter. Ask
// Windows where it is mounted; "" when it has no drive letter.
std::string vss_letter_of_volume(const std::string& volume) {
    const std::string direct = vss_volume_letter(volume);
    if (!direct.empty()) return direct;
    std::string v = volume;
    if (v.compare(0, 11, "\\\\?\\Volume{") != 0) return {};
    if (v.back() != '\\') v += '\\';
    std::vector<wchar_t> buf(1024);
    DWORD need = 0;
    const std::wstring w = utf8_to_wide(v);
    if (!GetVolumePathNamesForVolumeNameW(w.c_str(), buf.data(), (DWORD)buf.size(), &need)) {
        if (GetLastError() != ERROR_MORE_DATA) return {};
        buf.assign(need + 1, L'\0');
        if (!GetVolumePathNamesForVolumeNameW(w.c_str(), buf.data(), (DWORD)buf.size(), &need))
            return {};
    }
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1)
        if (wcslen(p) == 3 && p[1] == L':') return vss_volume_letter(wide_to_utf8(p));
    return {};
}

void vss_fill_prop(const VssSnapshotProp& p, ShadowCopy& out) {
    out.id = vss_guid_to_string(p.id);
    out.set_id = vss_guid_to_string(p.set_id);
    out.created_unix = vss_filetime_to_unix(p.created_filetime);
    out.creation = vss_ft_to_iso(out.created_unix);
    out.device = vss_string(p.device);
    out.origin_volume = vss_string(p.original_volume);
    out.origin_letter = vss_letter_of_volume(out.origin_volume);
    while (!out.device.empty() && out.device.back() == '\\') out.device.pop_back();
}

} // namespace

// ---------------------------------------------------------------- pure helpers
bool vss_parse_shadow_id(const std::string& raw, std::string& guid, std::string& err) {
    guid.clear();
    err.clear();
    std::string s = raw;
    trim(s);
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
    static const size_t kDashes[] = {8, 13, 18, 23};
    for (size_t d : kDashes)
        if (s[d] != '-') {
            err = "a shadow copy id needs dashes after 8, 13, 18 and 23 hex digits";
            return false;
        }
    static const int kWidth[] = {8, 4, 4, 4, 12};
    size_t idx = 0;
    for (int i = 0; i < 5; ++i) {
        for (int k = 0; k < kWidth[i]; ++k) {
            const int v = vss_hexval(s[idx]);
            if (v < 0) {
                err = std::string("the shadow copy id has a non-hex character at "
                                  "position ") + std::to_string(idx + 1) +
                      (braced ? " inside the braces" : "");
                return false;
            }
            ++idx;
        }
        if (i < 4) ++idx;  // the dash
    }
    // Every character is checked hex at a checked position; canonicalise.
    for (char& c : s) c = (char)toupper((unsigned char)c);
    guid = "{" + s + "}";
    return true;
}

std::string vss_volume_letter(const std::string& volume) {
    const std::string s = vss_strip_prefix(volume);
    if (s.size() >= 2 && ((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= 'A' && s[0] <= 'Z')) &&
        s[1] == ':')
        return std::string(1, (char)toupper((unsigned char)s[0])) + ":";
    return {};
}

bool vss_same_volume(const std::string& a, const std::string& b) {
    const std::string la = vss_volume_letter(a);
    const std::string lb = vss_volume_letter(b);
    if (!la.empty() || !lb.empty()) return !la.empty() && la == lb;
    return vss_strip_prefix(a) == vss_strip_prefix(b);
}

int64_t vss_filetime_to_unix(int64_t filetime) {
    // 116444736000000000 = seconds between 1601-01-01 and 1970-01-01, times 1e7.
    constexpr int64_t kEpochBias = 116444736000000000LL;
    constexpr int64_t kScale = 10000000LL;
    const int64_t d = filetime - kEpochBias;
    // Floor division keeps negative (pre-1970) timestamps from rounding up.
    if (d >= 0) return d / kScale;
    return -((-d + kScale - 1) / kScale);
}

std::string vss_ft_to_iso(int64_t unix_seconds) {
    // Civil-from-days (Howard Hinnant's algorithm), UTC only.
    const int64_t days = unix_seconds >= 0 ? unix_seconds / 86400
                                           : -(((-unix_seconds) + 86399) / 86400);
    const int64_t sod = unix_seconds - days * 86400;  // 0..86399
    int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const uint64_t doe = (uint64_t)(z - era * 146097);            // [0, 146096]
    const uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // [0, 399]
    const int64_t y = (int64_t)yoe + era * 400;
    const uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);  // [0, 365]
    const uint64_t mp = (5 * doy + 2) / 153;                       // [0, 11]
    const uint64_t d = doy - (153 * mp + 2) / 5 + 1;               // [1, 31]
    const uint64_t m = mp + (mp < 10 ? 3 : -9);                    // [1, 12]
    const int year = (int)(y + (m <= 2 ? 1 : 0));
    const int sec = (int)(sod % 60);
    const int minute = (int)((sod / 60) % 60);
    const int hour = (int)(sod / 3600);
    char buf[32];
    snprintf(buf, sizeof buf, "%04d-%02u-%02u %02d:%02d:%02d", year, (unsigned)m,
             (unsigned)d, hour, minute, sec);
    return buf;
}

std::string vss_delete_command(const std::string& shadow_id) {
    // Not vssadmin: it deletes only its own ("client accessible") type and
    // answers "outside of your allowed context" for this one.
    return "powershell \"Get-CimInstance Win32_ShadowCopy | Where-Object ID -eq '" + shadow_id +
           "' | Remove-CimInstance\"";
}

std::string vss_hresult_text(long hr) {
    char hex[16];
    snprintf(hex, sizeof hex, "0x%08lX", (unsigned long)hr);
    if (hr == 0) return "no error";
    switch (hr) {
        case HR_E_ACCESSDENIED:
            return "access denied (" + std::string(hex) +
                   ") - Windows gives the VSS API only to elevated (Run as "
                   "administrator) processes; Volundex never elevates itself or "
                   "prompts for a password";
        case HR_E_OUTOFMEMORY:
            return "out of memory (" + std::string(hex) + ")";
        case HR_E_INVALIDARG:
            return "invalid argument (" + std::string(hex) + ")";
        case HR_E_UNEXPECTED:
            return "a COM call failed (" + std::string(hex) + " E_UNEXPECTED)";
        case HR_VSS_E_UNEXPECTED:
            return "the VSS service reported an internal error (" + std::string(hex) +
                   " VSS_E_UNEXPECTED); restarting the service may help";
        case HR_VSS_E_PROVIDER_NOT_REGISTERED:
            return "the VSS system provider is not registered (" + std::string(hex) +
                   " VSS_E_PROVIDER_NOT_REGISTERED)";
        case HR_VSS_E_BAD_STATE:
            return "VSS was called out of order (" + std::string(hex) +
                   " VSS_E_BAD_STATE)";
        case HR_VSS_E_PROVIDER_VETO:
        case HR_VSS_E_FLUSH_WRITES_TIMEOUT:
        case HR_VSS_E_HOLD_WRITES_TIMEOUT:
            return "Windows could not complete the shadow copy operation right now (" + std::string(hex) +
                   (hr == HR_VSS_E_PROVIDER_VETO ? " VSS_E_PROVIDER_VETO"
                    : hr == HR_VSS_E_FLUSH_WRITES_TIMEOUT ? " VSS_E_FLUSH_WRITES_TIMEOUT"
                                                          : " VSS_E_HOLD_WRITES_TIMEOUT") +
                   "); the volume may be too busy - try again in ten minutes";
        case HR_VSS_E_VOLUME_NOT_SUPPORTED:
            return "this volume does not support shadow copies (" + std::string(hex) +
                   " VSS_E_VOLUME_NOT_SUPPORTED)";
        case HR_VSS_E_OBJECT_NOT_FOUND:
            return "the shadow copy no longer exists (" + std::string(hex) +
                   " VSS_E_OBJECT_NOT_FOUND)";
        case HR_VSS_E_INSUFFICIENT_STORAGE:
            return "not enough space for a shadow copy (" + std::string(hex) +
                   " VSS_E_INSUFFICIENT_STORAGE)";
        case HR_ASYNC_TIMEOUT:
            return "Windows did not finish the shadow copy within five minutes (" + std::string(hex) +
                   "); it was cancelled - try again when the volume is less busy";
        case HR_ASYNC_CANCELLED:
            return "Windows cancelled the shadow copy (" + std::string(hex) + ")";
        case HR_VSS_E_SNAPSHOT_SET_IN_PROGRESS:
            return "another snapshot operation is running (" + std::string(hex) +
                   " VSS_E_SNAPSHOT_SET_IN_PROGRESS)";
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
    std::string s = vss_strip_prefix(path);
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
    if (!vss_same_volume(s, shadow.origin_letter)) {
        err = path + " is on " + letter + " but the shadow copy is of " +
              shadow.origin_letter +
              " - list the shadow copies of " + letter + " first";
        return false;
    }
    std::string rest = s.substr(2);  // everything after "X:"
    while (!rest.empty() && rest.front() == '\\') rest.erase(rest.begin());
    while (!rest.empty() && rest.back() == '\\') rest.pop_back();
    std::string dev = shadow.device;
    while (!dev.empty() && dev.back() == '\\') dev.pop_back();
    out = utf8_to_wide(dev + "\\" + rest);
    return true;
}

bool vss_elevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION el{};
    DWORD sz = sizeof el;
    const bool elevated = GetTokenInformation(tok, TokenElevation, &el, sz, &sz) &&
                          el.TokenIsElevated != 0;
    CloseHandle(tok);
    return elevated;
}

// --------------------------------------------------------------- enumeration
bool vss_list(const std::string& volume, std::vector<ShadowCopy>& out, std::string& err) {
    out.clear();
    err.clear();

    err = vss_service_check();
    if (!err.empty()) return false;

    // COM apartment; a changed-mode answer means COM is already up (STA) and
    // usable on this thread - only undo an init we performed.
    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ours = hr_co == S_OK || hr_co == S_FALSE;
    if (FAILED(hr_co) && hr_co != (HRESULT)0x80010106L /* RPC_E_CHANGED_MODE */) {
        err = vss_hresult_text(hr_co) + " [CoInitializeEx]";
        return false;
    }

    auto fail = [&](const char* stage, HRESULT hr) {
        err = vss_hresult_text(hr) + " [" + stage + "]";
        if (ours) CoUninitialize();
        return false;
    };

    VssBackup* comp = nullptr;
    HRESULT hr = CreateVssBackupComponentsInternal(&comp);
    if (FAILED(hr) || !comp) return fail("CreateVssBackupComponents", hr);

    hr = comp->lpVtbl->InitializeForBackup(comp, nullptr);
    if (FAILED(hr)) {
        auto release = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
        release(comp);
        return fail("InitializeForBackup", hr);
    }

    hr = comp->lpVtbl->SetContext(comp, VSS_CTX_ALL);
    if (FAILED(hr)) hr = comp->lpVtbl->SetContext(comp, VSS_CTX_BACKUP);
    if (FAILED(hr)) {
        auto release = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
        release(comp);
        return fail("SetContext", hr);
    }

    static const GUID kNullGuid = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
    void* enum_raw = nullptr;
    hr = comp->lpVtbl->Query(comp, &kNullGuid, VSS_OBJECT_NONE, VSS_OBJECT_SNAPSHOT,
                             &enum_raw);
    if (FAILED(hr) || !enum_raw) {
        auto release = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
        release(comp);
        return fail("Query", hr);
    }
    VssEnum* penum = (VssEnum*)enum_raw;

    bool loop_ok = true;
    for (;;) {
        VssObjectProp prop{};
        unsigned long fetched = 0;
        const HRESULT hr_next = penum->lpVtbl->Next(penum, 1, &prop, &fetched);
        if (FAILED(hr_next)) {
            err = vss_hresult_text(hr_next) + " [IVssEnumObject::Next]";
            loop_ok = false;
            break;
        }
        if (fetched == 0) break;  // end of the list
        if (prop.type != VSS_OBJECT_SNAPSHOT) continue;  // defensive
        ShadowCopy sc;
        vss_fill_prop(prop.snap, sc);
        VssFreeSnapshotPropertiesInternal(&prop.snap);
        if (sc.device.empty()) continue;  // unusable, and naming it would lie
        if (volume.empty() || vss_same_volume(sc.origin_volume, volume) ||
            vss_same_volume(sc.origin_letter, volume))
            out.push_back(std::move(sc));
    }

    auto release_enum = (unsigned long (__stdcall *)(void *))penum->lpVtbl->unknown[2];
    release_enum(penum);
    auto release_comp = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
    release_comp(comp);
    if (ours) CoUninitialize();

    if (!loop_ok) {
        out.clear();
        return false;
    }

    // Oldest first: a stable order makes the table and diffs reproducible.
    for (size_t i = 1; i < out.size(); ++i)
        for (size_t j = i; j > 0 && out[j - 1].created_unix > out[j].created_unix; --j)
            std::swap(out[j - 1], out[j]);

    if (!volume.empty() && out.empty()) {
        const std::string letter = vss_volume_letter(volume);
        err = "no shadow copy exists for " + (letter.empty() ? volume : letter) +
              " - Windows has none to offer, and scanning the live volume would "
              "silently miss files locked for writing; `volundex scan PATH --vss-create` "
              "from an elevated prompt makes one";
        return false;
    }
    return true;
}

bool vss_map_to_shadow(const std::string& path, const ShadowCopy& shadow,
                       std::wstring& out, std::string& err) {
    if (!vss_build_shadow_path(path, shadow, out, err)) return false;

    // The device root must still answer: a shadow deleted between listing and
    // use would otherwise produce a per-directory failure storm or an empty
    // scan, and neither is honest.
    std::string dev = shadow.device;
    while (!dev.empty() && dev.back() == '\\') dev.pop_back();
    std::wstring wdev = utf8_to_wide(dev) + L"\\";
    if (GetFileAttributesW(wdev.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
            err = "the shadow copy " + dev +
                  " is gone - deleted between listing and use; list the shadow "
                  "copies again [error " + std::to_string((unsigned long)e) + "]";
        } else if (e == ERROR_ACCESS_DENIED) {
            err = "access denied (error 5) opening " + dev +
                  " - traversing a shadow copy needs an elevated process";
        } else {
            err = "cannot open " + dev + " [win32 error " +
                  std::to_string((unsigned long)e) + "]";
        }
        out.clear();
        return false;
    }
    return true;
}

// -------------------------------------------------------- creation/deletion
namespace {

bool vss_guid_from_id(const std::string& raw, GUID& out, std::string& err) {
    std::string canonical;
    if (!vss_parse_shadow_id(raw, canonical, err)) return false;
    // canonical is "{XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX}" (uppercase, 38 chars)
    const std::string s = canonical.substr(1, 36);
    auto hexpart = [&](size_t pos, size_t n, unsigned& v) {
        v = 0;
        for (size_t i = 0; i < n; ++i) v = (v << 4) | (unsigned)vss_hexval(s[pos + i]);
    };
    unsigned a = 0, b = 0, c = 0;
    hexpart(0, 8, a);
    hexpart(9, 4, b);
    hexpart(14, 4, c);
    out.Data1 = (unsigned long)a;
    out.Data2 = (unsigned short)b;
    out.Data3 = (unsigned short)c;
    for (int i = 0; i < 2; ++i) {
        unsigned v = 0;
        hexpart(19 + (size_t)i * 2, 2, v);
        out.Data4[i] = (unsigned char)v;
    }
    for (int i = 0; i < 6; ++i) {
        unsigned v = 0;
        hexpart(24 + (size_t)i * 2, 2, v);
        out.Data4[2 + i] = (unsigned char)v;
    }
    err.clear();
    return true;
}

// Waits for an IVssAsync to finish and returns the operation's own result.
// Consumes (Releases) the async object. On failure err names the stage and
// HRESULT.
HRESULT vss_async_finish(void* raw, std::string& err, const char* stage) {
    err.clear();
    if (!raw) {
        const HRESULT hr = HR_E_UNEXPECTED;
        err = vss_hresult_text(hr) + " [" + std::string(stage) + ": no async object]";
        return hr;
    }
    VssAsync* a = (VssAsync*)raw;
    HRESULT status = S_OK;
    auto wait = [&](DWORD ms) {
        HRESULT h = a->lpVtbl->Wait(a, ms);
        int reserved = 0;
        if (SUCCEEDED(h)) h = a->lpVtbl->QueryStatus(a, &status, &reserved);
        return h;
    };
    // "Still pending" is a success code, so a plain FAILED() check took an
    // unfinished snapshot for a finished one.
    HRESULT final_hr = wait(300000);  // 5 minutes; VSS can be slow
    bool timed_out = false;
    if (SUCCEEDED(final_hr) && status == VSS_S_ASYNC_PENDING) {
        // Stop it and wait for that: left alone it could still complete and
        // leave a snapshot nobody knows about.
        timed_out = true;
        a->lpVtbl->Cancel(a);
        final_hr = wait(60000);
    }
    if (SUCCEEDED(final_hr)) {
        if (FAILED(status)) final_hr = status;
        else if (status == VSS_S_ASYNC_PENDING) final_hr = HR_ASYNC_TIMEOUT;
        else if (status == VSS_S_ASYNC_CANCELLED)
            final_hr = timed_out ? HR_ASYNC_TIMEOUT : HR_ASYNC_CANCELLED;
        else final_hr = S_OK;
    }
    auto release = (unsigned long (__stdcall *)(void*))a->lpVtbl->unknown[2];
    release(a);
    if (FAILED(final_hr)) err = vss_hresult_text(final_hr) + " [" + std::string(stage) + "]";
    return final_hr;
}

// Does the shadow device still answer?
bool vss_device_exists(const std::string& device) {
    const std::wstring root = utf8_to_wide(device) + L"\\";
    return GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES;
}

} // namespace

bool vss_alive(const ShadowCopy& shadow) { return vss_device_exists(shadow.device); }

bool vss_resolve_target(const std::string& path, std::string& resolved, std::string& err) {
    resolved.clear();
    err.clear();
    HANDLE h = CreateFileW(utf8_to_wide(path).c_str(), 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "cannot open " + path + " [win32 error " +
              std::to_string((unsigned long)GetLastError()) + "]";
        return false;
    }
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), (DWORD)buf.size(),
                                              FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    const DWORD e = n == 0 ? GetLastError() : 0;
    CloseHandle(h);
    if (n == 0 || n >= buf.size()) {
        err = e == ERROR_PATH_NOT_FOUND
                  ? path + " is on a volume without a drive letter; give the volume a letter "
                           "to scan a snapshot of it"
                  : "cannot tell where " + path + " really is [win32 error " +
                        std::to_string((unsigned long)e) + "]";
        return false;
    }
    const std::string full = wide_to_utf8(std::wstring(buf.data(), n));
    if (full.size() < 7 || full.compare(0, 4, "\\\\?\\") != 0 || full[5] != ':') {
        err = path + " is on the network; VSS snapshots local volumes only";
        return false;
    }
    resolved = full.substr(4);
    return true;
}

// ------------------------------------------------------------ the session
VssSnapshot::~VssSnapshot() {
    std::string ignored;
    remove(ignored);  // only a snapshot handed over by keep() outlives this
}

void VssSnapshot::release() {
    if (comp_) {
        VssBackup* comp = (VssBackup*)comp_;
        auto rel = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
        rel(comp);
        comp_ = nullptr;
    }
    if (com_) CoUninitialize();
    com_ = false;
    id_.clear();
    device_.clear();
}

void VssSnapshot::keep() { release(); }

bool VssSnapshot::remove(std::string& err) {
    err.clear();
    if (!comp_ || id_.empty()) {
        release();
        return true;  // nothing was created
    }
    const std::string id = id_, device = device_;
    GUID guid{};
    HRESULT hr = HR_E_INVALIDARG;
    long deleted = 0;
    if (vss_guid_from_id(id, guid, err)) {
        GUID nondeleted{};
        VssBackup* comp = (VssBackup*)comp_;
        hr = comp->lpVtbl->DeleteSnapshots(comp, guid, VSS_OBJECT_SNAPSHOT, TRUE, &deleted,
                                           &nondeleted);
    }
    release();  // ends an auto-release snapshot even when the delete was refused
    err.clear();
    if (SUCCEEDED(hr) && deleted >= 1) return true;
    if (!device.empty() && !vss_device_exists(device)) return true;
    err = (FAILED(hr) ? vss_hresult_text(hr) : "Windows deleted 0 snapshots for " + id) +
          " [DeleteSnapshots]";
    return false;
}

bool vss_create(const std::string& volume, bool persistent, VssSnapshot& session,
                ShadowCopy& out, std::string& err) {
    out = ShadowCopy{};
    err.clear();
    if (session.active()) {
        err = "this session already holds a VSS snapshot";
        return false;
    }

    const std::string letter = vss_volume_letter(volume);
    if (letter.empty()) {
        err = "creating a VSS snapshot needs a local volume with a drive letter (got " +
              (volume.empty() ? std::string("(none)") : volume) +
              "); UNC, relative and device-only targets are refused - VSS snapshots one local volume";
        return false;
    }
    if (!vss_elevated()) {
        err = "creating a VSS snapshot requires administrator privileges (Windows refuses the VSS API "
              "to unelevated processes; run from an elevated shell - Volundex never elevates itself)";
        return false;
    }

    err = vss_service_check();
    if (!err.empty()) return false;

    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ours = hr_co == S_OK || hr_co == S_FALSE;
    if (FAILED(hr_co) && hr_co != (HRESULT)0x80010106L /* RPC_E_CHANGED_MODE */) {
        err = vss_hresult_text(hr_co) + " [CoInitializeEx]";
        return false;
    }

    // The session owns the COM apartment and the backup object from here on:
    // Windows deletes an auto-release snapshot with the object that made it, so
    // the object has to live until the scan is done.
    session.com_ = ours;
    auto fail = [&](const char* stage, HRESULT hr) {
        std::string undo;
        session.remove(undo);
        // Elevation was checked above, so the usual explanation would be wrong.
        err = (hr == HR_E_ACCESSDENIED
                   ? std::string("access denied (0x80070005) although Volundex runs as administrator; "
                                 "a security product or policy may block the VSS API")
                   : vss_hresult_text(hr)) +
              " [" + std::string(stage) + "]";
        if (!undo.empty()) err += "; the unfinished snapshot could not be removed: " + undo;
        return false;
    };

    VssBackup* comp = nullptr;
    HRESULT hr = CreateVssBackupComponentsInternal(&comp);
    session.comp_ = comp;
    if (FAILED(hr) || !comp) return fail("CreateVssBackupComponents", hr);
    hr = comp->lpVtbl->InitializeForBackup(comp, nullptr);
    if (FAILED(hr)) return fail("InitializeForBackup", hr);
    hr = comp->lpVtbl->SetContext(comp, persistent ? VSS_CTX_NAS_ROLLBACK
                                                   : VSS_CTX_FILE_SHARE_BACKUP);
    if (FAILED(hr)) return fail("SetContext", hr);
    hr = comp->lpVtbl->SetBackupState(comp, FALSE, FALSE, VSS_BT_COPY, FALSE);
    if (FAILED(hr)) return fail("SetBackupState", hr);

    GUID set_id{}, snap_id{};
    hr = comp->lpVtbl->StartSnapshotSet(comp, &set_id);
    if (FAILED(hr)) return fail("StartSnapshotSet", hr);

    static const GUID kNullGuid = {0, 0, 0, {0, 0, 0, 0, 0, 0, 0, 0}};
    const std::wstring vol_w = utf8_to_wide(letter + "\\");
    hr = comp->lpVtbl->AddToSnapshotSet(comp, vol_w.c_str(), kNullGuid, &snap_id);
    if (hr == HR_VSS_E_OBJECT_NOT_FOUND) {
        fail("AddToSnapshotSet", hr);
        err = letter + " is not a local volume that Windows can snapshot [AddToSnapshotSet, "
                       "0x80042308]";
        return false;
    }
    if (FAILED(hr)) return fail("AddToSnapshotSet", hr);

    // No PrepareForBackup or BackupComplete: those talk to writers, and VSS
    // refuses them in a context that has none.
    void* async = nullptr;
    hr = comp->lpVtbl->DoSnapshotSet(comp, &async);
    if (FAILED(hr)) return fail("DoSnapshotSet", hr);
    std::string aerr;
    hr = vss_async_finish(async, aerr, "DoSnapshotSet");
    if (FAILED(hr)) return fail("DoSnapshotSet", hr);
    session.id_ = vss_guid_to_string(snap_id);  // from here on there is one to remove

    VssSnapshotProp prop{};
    hr = comp->lpVtbl->GetSnapshotProperties(comp, snap_id, &prop);
    if (FAILED(hr)) return fail("GetSnapshotProperties", hr);
    ShadowCopy sc;
    vss_fill_prop(prop, sc);
    VssFreeSnapshotPropertiesInternal(&prop);
    if (sc.device.empty()) return fail("GetSnapshotProperties: no device path", HR_E_UNEXPECTED);
    sc.origin_letter = letter;  // the volume we asked for, whatever else it is mounted as
    session.device_ = sc.device;
    out = std::move(sc);
    return true;
}

bool vss_delete(const std::string& shadow_id, std::string& err) {
    err.clear();
    GUID guid{};
    std::string gerr;
    if (!vss_guid_from_id(shadow_id, guid, gerr)) {
        err = "VSS snapshot delete: " + gerr;
        return false;
    }
    if (!vss_elevated()) {
        err = "deleting a VSS snapshot requires administrator privileges (Windows refuses the VSS API "
              "to unelevated processes; run from an elevated shell)";
        return false;
    }

    const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool ours = hr_co == S_OK || hr_co == S_FALSE;
    if (FAILED(hr_co) && hr_co != (HRESULT)0x80010106L) {
        err = vss_hresult_text(hr_co) + " [CoInitializeEx]";
        return false;
    }
    VssBackup* comp = nullptr;
    auto release_comp = [&]() {
        if (comp) {
            auto release = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
            release(comp);
            comp = nullptr;
        }
        if (ours) CoUninitialize();
    };
    auto fail = [&](const char* stage, HRESULT hr) {
        err = vss_hresult_text(hr) + " [" + std::string(stage) + "]";
        release_comp();
        return false;
    };
    HRESULT hr = CreateVssBackupComponentsInternal(&comp);
    if (FAILED(hr) || !comp) {
        err = vss_hresult_text(hr) + " [CreateVssBackupComponents]";
        if (comp) release_comp();
        else if (ours) CoUninitialize();
        return false;
    }
    hr = comp->lpVtbl->InitializeForBackup(comp, nullptr);
    if (FAILED(hr)) return fail("InitializeForBackup", hr);
    hr = comp->lpVtbl->SetContext(comp, VSS_CTX_ALL);
    if (FAILED(hr)) hr = comp->lpVtbl->SetContext(comp, VSS_CTX_BACKUP);
    if (FAILED(hr)) return fail("SetContext", hr);

    long deleted = 0;
    GUID nondeleted{};
    hr = comp->lpVtbl->DeleteSnapshots(comp, guid, VSS_OBJECT_SNAPSHOT, TRUE, &deleted, &nondeleted);
    if (FAILED(hr)) return fail("DeleteSnapshots", hr);
    release_comp();
    if (deleted < 1) {
        err = "VSS snapshot delete: Windows deleted 0 snapshots for " + shadow_id + " [DeleteSnapshots]";
        return false;
    }
    return true;
}

// ----------------------------------------------------------------- selftests
static std::string unlisted_drive(const std::vector<ShadowCopy>& shadows) {
    for (char c = 'A'; c <= 'Z'; ++c) {
        const std::string letter{c, ':'};
        bool found = false;
        for (const auto& s : shadows)
            if (vss_same_volume(s.origin_letter, letter)) { found = true; break; }
        if (!found) return letter;
    }
    return {};
}

// This check runs before aggregation. Accept only a single, identified
// denial on the protected volume folder, never a generic unreadable subtree.
static bool protected_volume_denial(const Tree& tree, const ScanStats& st) {
    if (st.errors.load() != 1 || st.denied_opens.load() != 1) return false;
    for (uint32_t i = 1; i < tree.node_count(); ++i) {
        const Node& n = tree.nodes[i];
        if (n.errors && n.parent == tree.root && (n.flags & NF_DIR) &&
            tree.name_of(i) == L"System Volume Information")
            return true;
    }
    return false;
}

bool vss_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };
    auto note = [&](const std::string& text) {
        report += "NOTE " + text + "\n";
    };

    // ---- id parsing: braces and case accepted, junk refused with a reason.
    std::string guid, err;
    check("vss/id-braced",
          vss_parse_shadow_id("{12345678-90AB-cdef-1234-567890ABCDEF}", guid, err) &&
              guid == "{12345678-90AB-CDEF-1234-567890ABCDEF}", err + guid);
    check("vss/id-bare",
          vss_parse_shadow_id("12345678-90ab-cdef-1234-567890abcdef", guid, err) &&
              guid == "{12345678-90AB-CDEF-1234-567890ABCDEF}", err + guid);
    check("vss/id-short-rejected",
          !vss_parse_shadow_id("{1234-5678}", guid, err) && !err.empty(), err);
    check("vss/id-nonhex-rejected",
          !vss_parse_shadow_id("{12345678-90AB-CDEF-1234-567890ABCDEG}", guid, err) &&
              err.find("non-hex") != std::string::npos, err);
    check("vss/id-dash-rejected",
          !vss_parse_shadow_id("{12345678-90AB-CDEF-1234567890ABCDEF0}", guid, err) &&
              err.find("dashes") != std::string::npos, err);
    check("vss/id-brace-rejected",
          !vss_parse_shadow_id("{12345678-90AB-CDEF-1234-567890ABCDEF", guid, err) &&
              err.find("braces") != std::string::npos, err);
    check("vss/id-empty-rejected", !vss_parse_shadow_id("  ", guid, err) && !err.empty(),
          err);

    // ---- time conversion: pinned against known pairs.
    check("vss/filetime-epoch",
          vss_filetime_to_unix(116444736000000000LL) == 0,
          std::to_string(vss_filetime_to_unix(116444736000000000LL)));
    check("vss/filetime-known",
          vss_filetime_to_unix(133801632000000000LL) == 1735689600LL,
          std::to_string(vss_filetime_to_unix(133801632000000000LL)));
    check("vss/filetime-fraction-floors",
          vss_filetime_to_unix(116444736000000000LL + 9999999LL) == 0,
          std::to_string(vss_filetime_to_unix(116444736000000000LL + 9999999LL)));
    check("vss/filetime-pre1970",
          vss_filetime_to_unix(116444735990000000LL) == -1,
          std::to_string(vss_filetime_to_unix(116444735990000000LL)));
    check("vss/iso-epoch", vss_ft_to_iso(0) == "1970-01-01 00:00:00", vss_ft_to_iso(0));
    check("vss/iso-known", vss_ft_to_iso(1735689600LL) == "2025-01-01 00:00:00",
          vss_ft_to_iso(1735689600LL));
    check("vss/iso-2026", vss_ft_to_iso(1767225600LL) == "2026-01-01 00:00:00",
          vss_ft_to_iso(1767225600LL));
    check("vss/iso-leap", vss_ft_to_iso(1709251200LL) == "2024-03-01 00:00:00",
          vss_ft_to_iso(1709251200LL));

    // ---- volume naming.
    check("vss/letter-colon", vss_volume_letter("C:") == "C:", vss_volume_letter("C:"));
    check("vss/letter-backslash", vss_volume_letter("d:\\") == "D:",
          vss_volume_letter("d:\\"));
    check("vss/letter-dot", vss_volume_letter("\\\\.\\C:") == "C:",
          vss_volume_letter("\\\\.\\C:"));
    check("vss/letter-what", vss_volume_letter("\\\\?\\e:\\") == "E:",
          vss_volume_letter("\\\\?\\e:\\"));
    check("vss/letter-guid", vss_volume_letter("\\\\?\\Volume{abc}") == "",
          vss_volume_letter("\\\\?\\Volume{abc}"));
    check("vss/letter-empty", vss_volume_letter("") == "");
    check("vss/same-letter", vss_same_volume("c:", "\\\\.\\C:"));
    check("vss/same-different", !vss_same_volume("c:", "\\\\.\\D:"));
    check("vss/same-guid", vss_same_volume("\\\\?\\Volume{A}", "Volume{A}"));

    // ---- hresult texts: name the code, call out the common cases.
    check("vss/hr-accessdenied",
          vss_hresult_text(0x80070005L).find("elevated") != std::string::npos &&
              vss_hresult_text(0x80070005L).find("0x80070005") != std::string::npos,
          vss_hresult_text(0x80070005L));
    check("vss/hr-unexpected",
          vss_hresult_text(0x80042302L).find("VSS_E_UNEXPECTED") != std::string::npos,
          vss_hresult_text(0x80042302L));
    // The codes Windows really returns (vsserror.h). Four of them were wrong.
    {
        const struct { long hr; const char* name; } codes[] = {
            {(long)0x80042301L, "VSS_E_BAD_STATE"},
            {(long)0x80042304L, "VSS_E_PROVIDER_NOT_REGISTERED"},
            {(long)0x80042306L, "VSS_E_PROVIDER_VETO"},
            {(long)0x8004230CL, "VSS_E_VOLUME_NOT_SUPPORTED"},
            {(long)0x80042313L, "VSS_E_FLUSH_WRITES_TIMEOUT"},
            {(long)0x80042314L, "VSS_E_HOLD_WRITES_TIMEOUT"},
            {(long)0x80042316L, "VSS_E_SNAPSHOT_SET_IN_PROGRESS"},
            {(long)0x8004231FL, "VSS_E_INSUFFICIENT_STORAGE"}};
        std::string wrong;
        for (const auto& c : codes)
            if (vss_hresult_text(c.hr).find(c.name) == std::string::npos)
                wrong += std::string(c.name) + " -> " + vss_hresult_text(c.hr) + "; ";
        check("vss/hr-codes-match-the-sdk", wrong.empty(), wrong);
    }
    check("vss/hr-objectnotfound",
          vss_hresult_text(0x80042308L).find("no longer exists") != std::string::npos,
          vss_hresult_text(0x80042308L));
    check("vss/hr-unknown-code",
          vss_hresult_text(0x80042399L).find("0x80042399") != std::string::npos,
          vss_hresult_text(0x80042399L));
    check("vss/hr-ok", vss_hresult_text(0) == "no error", vss_hresult_text(0));

    // ---- path rewriting: the whole point, pinned down without VSS.
    ShadowCopy sc;
    sc.device = "\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3";
    sc.origin_volume = "\\\\.\\D:";
    sc.origin_letter = "D:";
    std::wstring mapped;
    check("vss/map-file",
          vss_build_shadow_path("D:\\data\\a.txt", sc, mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\data\\a.txt",
          wide_to_utf8(mapped));
    check("vss/map-forward-slash",
          vss_build_shadow_path("d:/data/a.txt", sc, mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\data\\a.txt",
          wide_to_utf8(mapped));
    check("vss/map-root",
          vss_build_shadow_path("D:\\", sc, mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\",
          wide_to_utf8(mapped));
    check("vss/map-bare-letter",
          vss_build_shadow_path("D:", sc, mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\",
          wide_to_utf8(mapped));
    check("vss/map-prefixed",
          vss_build_shadow_path("\\\\?\\D:\\data", sc, mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\data",
          wide_to_utf8(mapped));
    check("vss/map-device-trailing",
          vss_build_shadow_path("D:\\x", [&] {
              ShadowCopy s = sc;
              s.device += "\\";
              return s;
          }(), mapped, err) &&
              mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\x",
          wide_to_utf8(mapped));
    check("vss/map-wrong-volume",
          !vss_build_shadow_path("C:\\Users\\Anna", sc, mapped, err) &&
              err.find("C:") != std::string::npos && err.find("D:") != std::string::npos,
          err);
    check("vss/map-unc-rejected",
          !vss_build_shadow_path("\\\\srv\\share\\x", sc, mapped, err) &&
              err.find("drive letter") != std::string::npos, err);
    check("vss/map-relative-rejected",
          !vss_build_shadow_path("data\\a.txt", sc, mapped, err) && !err.empty(), err);
    check("vss/map-empty-rejected",
          !vss_build_shadow_path("", sc, mapped, err) && !err.empty(), err);
    {
        ShadowCopy nodev = sc;
        nodev.device.clear();
        check("vss/map-no-device",
              !vss_build_shadow_path("D:\\x", nodev, mapped, err) && !err.empty(), err);
    }
    {
        ShadowCopy noletter = sc;
        noletter.origin_letter.clear();
        noletter.origin_volume = "\\\\?\\Volume{abc}";
        check("vss/map-no-letter",
              !vss_build_shadow_path("D:\\x", noletter, mapped, err) &&
                  err.find("drive letter") != std::string::npos, err);
    }

    // What Windows hands back names the source volume by GUID. That must map
    // like any other once its letter is known, and the letter must be found.
    {
        ShadowCopy byguid = sc;
        byguid.origin_volume = "\\\\?\\Volume{12345678-90ab-cdef-1234-567890abcdef}\\";
        check("vss/map-guid-origin",
              vss_build_shadow_path("D:\\data", byguid, mapped, err) &&
                  mapped == L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\data",
              err + wide_to_utf8(mapped));
        wchar_t win[MAX_PATH] = {}, name[64] = {};
        GetWindowsDirectoryW(win, MAX_PATH);
        const std::string sysdrive = vss_volume_letter(wide_to_utf8(win));
        const std::wstring mount = utf8_to_wide(sysdrive + "\\");
        const bool named = GetVolumeNameForVolumeMountPointW(mount.c_str(), name, 64) != 0;
        check("vss/letter-from-volume-guid",
              named && vss_letter_of_volume(wide_to_utf8(name)) == sysdrive,
              wide_to_utf8(name) + " -> " + vss_letter_of_volume(wide_to_utf8(name)));
        check("vss/letter-from-unknown-guid",
              vss_letter_of_volume(byguid.origin_volume).empty() &&
                  vss_letter_of_volume("").empty());
    }

    // The service is demand-started, so only "cannot start" is a refusal.
    check("vss/delete-command",
          vss_delete_command("{12345678-90AB-CDEF-1234-567890ABCDEF}") ==
              "powershell \"Get-CimInstance Win32_ShadowCopy | Where-Object ID -eq "
              "'{12345678-90AB-CDEF-1234-567890ABCDEF}' | Remove-CimInstance\"");
    check("vss/service-idle-is-usable", vss_service_refusal(true, SERVICE_DEMAND_START).empty());
    check("vss/service-disabled-refused",
          vss_service_refusal(true, SERVICE_DISABLED).find("disabled") != std::string::npos &&
              vss_service_refusal(false, 0).find("not installed") != std::string::npos,
          vss_service_refusal(true, SERVICE_DISABLED));

    // ---- an unfinished operation is not a finished one. The fake answers with
    // the next status on each QueryStatus call.
    {
        struct Fake {
            VssAsyncVtbl* vt;
            std::vector<HRESULT> answers;
            size_t at;
            int cancelled, released;
            static HRESULT __stdcall cancel(void* p) { ++((Fake*)p)->cancelled; return S_OK; }
            static HRESULT __stdcall wait(void*, DWORD) { return S_OK; }
            static HRESULT __stdcall query(void* p, HRESULT* r, int*) {
                Fake* f = (Fake*)p;
                *r = f->answers[f->at < f->answers.size() - 1 ? f->at++ : f->at];
                return S_OK;
            }
            static unsigned long __stdcall release(void* p) { ++((Fake*)p)->released; return 0; }
        };
        VssAsyncVtbl vt{};
        vt.unknown[2] = (void*)&Fake::release;
        vt.Cancel = &Fake::cancel;
        vt.Wait = &Fake::wait;
        vt.QueryStatus = &Fake::query;
        auto run = [&](std::vector<HRESULT> answers, int& cancelled, std::string& aerr) {
            Fake f{&vt, std::move(answers), 0, 0, 0};
            const HRESULT r = vss_async_finish(&f, aerr, "test");
            cancelled = f.cancelled;
            return f.released == 1 ? r : (HRESULT)HR_E_UNEXPECTED;
        };
        int n = 0;
        std::string aerr;
        check("vss/async-finished", run({VSS_S_ASYNC_FINISHED}, n, aerr) == S_OK && n == 0, aerr);
        check("vss/async-timeout",
              run({VSS_S_ASYNC_PENDING, VSS_S_ASYNC_CANCELLED}, n, aerr) == HR_ASYNC_TIMEOUT && n == 1 &&
                  aerr.find("five minutes") != std::string::npos,
              aerr);
        check("vss/async-finishes-while-cancelling",
              run({VSS_S_ASYNC_PENDING, VSS_S_ASYNC_FINISHED}, n, aerr) == S_OK && n == 1, aerr);
        check("vss/async-cannot-be-cancelled",
              run({VSS_S_ASYNC_PENDING, VSS_S_ASYNC_PENDING}, n, aerr) == HR_ASYNC_TIMEOUT, aerr);
        check("vss/async-failed",
              run({HR_VSS_E_INSUFFICIENT_STORAGE}, n, aerr) == HR_VSS_E_INSUFFICIENT_STORAGE &&
                  aerr.find("not enough space") != std::string::npos,
              aerr);
    }

    // ---- where a folder really is. "Documents and Settings" is a junction to
    // Users on every Windows installation in English; skipped where it is not.
    {
        wchar_t win[MAX_PATH] = {0};
        GetWindowsDirectoryW(win, MAX_PATH);
        const std::string drive = wide_to_utf8(std::wstring(win, 2));
        std::string real, rerr;
        check("vss/resolve-plain",
              vss_resolve_target(drive + "\\", real, rerr) && real == drive + "\\", real + rerr);
        const std::string link = drive + "\\Documents and Settings";
        const DWORD at = GetFileAttributesW(utf8_to_wide(link).c_str());
        if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_REPARSE_POINT))
            check("vss/resolve-junction",
                  vss_resolve_target(link, real, rerr) && real != link && real.find("Users") != std::string::npos,
                  real + rerr);
        else
            note("vss/resolve-junction skipped: " + link + " is not a junction here");
        check("vss/resolve-missing", !vss_resolve_target(drive + "\\no\\such\\folder", real, rerr) && !rerr.empty(),
              rerr);
        check("vss/alive-says-gone", !vss_alive([&] {
                  ShadowCopy g;
                  g.device = "\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy9999";
                  return g;
              }()));
    }

    // ---- creation/deletion preconditions (pure + non-elevated refusal).
    // The success path cannot be exercised here: it needs an elevated token,
    // and `volundex selftest` must never create a real shadow copy as a side
    // effect. The non-elevated refusal is deterministic and is what the CLI
    // surfaces for `--vss-create` without elevation.
    {
        VssSnapshot session;
        ShadowCopy created;
        std::string cerr;
        check("vss/create-unc-refused",
              !vss_create("\\\\srv\\share\\x", false, session, created, cerr) &&
                  cerr.find("drive letter") != std::string::npos,
              cerr);
        check("vss/session-empty-remove",
              !session.active() && session.remove(cerr) && cerr.empty(), cerr);
        std::string derr;
        check("vss/delete-bad-id",
              !vss_delete("{not-a-guid}", derr) &&
                  derr.find("VSS snapshot delete") != std::string::npos,
              derr);
        if (!vss_elevated()) {
            ShadowCopy c2;
            std::string e2;
            check("vss/create-unelevated-refusal",
                  !vss_create("C:\\", true, session, c2, e2) && !session.active() &&
                      e2.find("requires administrator privileges") != std::string::npos,
                  e2);
            std::string e3;
            check("vss/delete-unelevated-refusal",
                  !vss_delete("{00000000-0000-0000-0000-000000000000}", e3) &&
                      e3.find("requires administrator privileges") != std::string::npos,
                  e3);
        } else {
            note("process is elevated: the non-elevated create/delete refusal "
                 "cases are skipped by design");
        }
    }

    // ---- live checks, runnable unelevated.
    note("vss needs an elevated process to enumerate and create shadow copies; "
         "everything above is pure and everything below prints the exact error "
         "Windows returned in this (possibly unelevated) process");

    // The pure part of the live path: vss_map_to_shadow's vanished-device
    // refusal needs no rights, only a device that does not exist.
    {
        ShadowCopy ghost = sc;
        ghost.device = "\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy9999";
        check("vss/map-vanished-device",
              !vss_map_to_shadow("D:\\x", ghost, mapped, err) &&
                  err.find("is gone") != std::string::npos, err);
    }

    {
        Tree sample;
        const std::wstring name = L"System Volume Information";
        const auto id = sample.add_node(0, name.c_str(), name.size(), NF_DIR);
        ScanStats stats;
        sample.nodes[id].errors = 1;
        stats.errors = 1;
        stats.denied_opens = 1;
        check("vss/protected-open-identified", protected_volume_denial(sample, stats));
        stats.errors = 2;
        check("vss/extra-failure-rejected", !protected_volume_denial(sample, stats));
        stats.errors = 1;
        stats.denied_opens = 0;
        check("vss/non-denial-rejected", !protected_volume_denial(sample, stats));
        stats.denied_opens = 1;
        sample.nodes[id].errors = 0;
        const auto other = sample.add_node(0, L"Data", 4, NF_DIR);
        sample.nodes[other].errors = 1;
        check("vss/other-folder-rejected", !protected_volume_denial(sample, stats));
        stats.reset();
        check("vss/denial-reset", stats.errors == 0 && stats.denied_opens == 0);
    }
    {
        std::vector<ShadowCopy> sample(2);
        sample[0].origin_letter = "a:";
        sample[1].origin_letter = "B:";
        check("vss/choose-absent-drive", unlisted_drive(sample) == "C:");
    }

    // An unelevated create attempt: StartSnapshotSet must be refused, and it
    // creates nothing by itself (no DoSnapshotSet is called here; the real
    // creation path is vss_create(), which refuses unelevated before any COM
    // call and is only reached by the explicit `--vss-create` command).
    // Skipped for an elevated process so the selftest can never create a
    // shadow copy, not even by accident in a test.
    bool listed = false;
    if (vss_elevated()) {
        note("process is elevated: the unelevated create-attempt case is skipped "
             "by design, and the enumeration case below may actually succeed");
    } else {
        const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool ours = hr_co == S_OK || hr_co == S_FALSE;
        VssBackup* comp = nullptr;
        HRESULT hr = CreateVssBackupComponentsInternal(&comp);
        bool attempted = SUCCEEDED(hr) && comp;
        if (attempted) {
            const HRESULT hr_init = comp->lpVtbl->InitializeForBackup(comp, nullptr);
            const HRESULT hr_ctx = SUCCEEDED(hr_init)
                                       ? comp->lpVtbl->SetContext(comp, VSS_CTX_ALL)
                                       : hr_init;
            if (SUCCEEDED(hr_ctx)) {
                GUID set_id{};
                const HRESULT hr_start = comp->lpVtbl->StartSnapshotSet(comp, &set_id);
                char hx[16];
                snprintf(hx, sizeof hx, "0x%08lX", (unsigned long)hr_start);
                check("vss/create-attempt-unelevated-fails",
                      FAILED(hr_start),
                      FAILED(hr_start)
                          ? vss_hresult_text(hr_start) + " [StartSnapshotSet " +
                                std::string(hx) + "]"
                          : "unelevated StartSnapshotSet unexpectedly succeeded; "
                            "Volundex never calls DoSnapshotSet, so no shadow was "
                            "created, but this is not the expected refusal");
            } else {
                char hx[16];
                snprintf(hx, sizeof hx, "0x%08lX", (unsigned long)hr_ctx);
                check("vss/create-attempt-unelevated-fails", FAILED(hr_ctx),
                      "refused earlier: " + vss_hresult_text(hr_ctx) + " [" +
                          std::string(hx) + "]");
            }
        } else {
            check("vss/create-attempt-unelevated-fails", FAILED(hr),
                  "CreateVssBackupComponents already refused: " +
                      vss_hresult_text(hr));
        }
        if (comp) {
            auto release = (unsigned long (__stdcall *)(void *))comp->lpVtbl->pre[2];
            release(comp);
        }
        if (ours) CoUninitialize();
    }

    // Enumeration: success or a named refusal, both are acceptable outcomes;
    // the exact HRESULT/message is what the report is for.
    std::vector<ShadowCopy> shadows;
    if (vss_list("", shadows, err)) {
        char cnt[32];
        snprintf(cnt, sizeof cnt, "%zu", shadows.size());
        check("vss/list-all", true, std::string(cnt) + " shadow copy(ies) on the system");
        for (size_t i = 0; i < shadows.size() && i < 4; ++i) {
            const ShadowCopy& s = shadows[i];
            check("vss/list-id-parses-back",
                  vss_parse_shadow_id(s.id, guid, err) && guid == s.id, s.id);
        }
        listed = !shadows.empty();
    } else {
        check("vss/list-refusal-names-error",
              !err.empty() && (err.find("0x") != std::string::npos ||
                               (!vss_service_check().empty() &&
                                err.find(vss_service_check()) != std::string::npos)),
              err);
        note("vss_list refused: " + err + " - the enumeration success path and "
             "any scan of a mapped shadow need an elevated process on this "
             "machine, so they could not be exercised here");
    }

    // When shadows are actually listed, prove the mapping feeds the existing
    // walker: map the first shadow's volume root and scan a bounded depth.
    const ShadowCopy* candidate = nullptr;
    for (const auto& shadow : shadows) {
        if (!shadow.origin_letter.empty()) { candidate = &shadow; break; }
    }
    if (candidate) {
        const ShadowCopy& s = *candidate;
        const std::string root =
            s.origin_letter.empty() ? std::string() : s.origin_letter + "\\";
        std::wstring live_mapped;
        std::string err3;
        if (!root.empty() && vss_map_to_shadow(root, s, live_mapped, err3)) {
            ScanOptions opt;
            opt.path = live_mapped;
            opt.engine = "walk";
            opt.max_depth = 2;
            Tree tree;
            ScanStats st;
            std::string werr;
            const bool ok = scan_walk(opt, tree, st, werr, nullptr);
            char det[384];
            snprintf(det, sizeof det,
                     "files=%llu dirs=%llu errors=%llu device=%s%s%s",
                     (unsigned long long)st.files.load(),
                     (unsigned long long)st.dirs.load(),
                     (unsigned long long)st.errors.load(), s.device.c_str(),
                     ok ? "" : " walker-refused: ", ok ? "" : werr.c_str());
            const bool protected_only = protected_volume_denial(tree, st);
            const std::string detail = protected_only
                ? " protected=System Volume Information (open denied, Windows error 5)"
                : st.errors.load() ? " unexpected read error" : "";
            check("vss/live-scan-mapped-shadow",
                  ok && st.dirs.load() > 0 && (!st.errors.load() || protected_only),
                  std::string(det) + detail);
        } else {
            check("vss/live-scan-mapped-shadow", false,
                  err3.empty() ? "the listed volume has no drive letter" : err3);
        }
    }

    if (listed && !candidate)
        note("vss/live-scan-mapped-shadow skipped: no listed shadow has a drive letter");

    // No shadow for a named volume must be a refusal, never an empty success.
    if (listed) {
        std::vector<ShadowCopy> none;
        std::string err2;
        const std::string missing = unlisted_drive(shadows);
        if (missing.empty()) {
            note("vss/list-no-volume-refuses skipped: every drive letter has a shadow");
        } else {
            const bool found = vss_list(missing, none, err2);
            check("vss/list-no-volume-refuses",
                  !found && none.empty() && err2.find("no shadow copy exists") != std::string::npos, err2);
        }
    } else {
        note("vss/no-volume-refusal and the mapped-shape scan need a shadow copy "
             "to exist, which requires elevation to arrange (or an existing "
             "snapshot); not exercised unelevated");
    }

    return all;
}

} // namespace volundex
