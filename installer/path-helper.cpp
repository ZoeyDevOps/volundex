// volundex-path.exe - installer helper for Volundex.
//
// Appends or removes one directory in the PATH without going through NSIS
// string variables. NSIS caps strings at 1024 characters and a PATH can legally
// be much longer (this machine's is already >1024), so the registry value is
// read and written here with dynamically sized buffers.
//
// The value keeps its original registry type (REG_EXPAND_SZ in practice, so
// %USERPROFILE%-style entries keep working) and WM_SETTINGCHANGE is broadcast
// so newly started processes see the change. Nothing else in PATH is touched.
//
// Usage:
//   volundex-path.exe add    "C:\path\to\dir"             user PATH   (HKCU\Environment)
//   volundex-path.exe add    "C:\path\to\dir" --machine   system PATH (HKLM\...\Session Manager\Environment)
//   volundex-path.exe remove "C:\path\to\dir" [--machine]
//
// The per-user default is the shape scripts\install.ps1 has always used. The
// per-machine NSIS/MSI installs pass --machine: an estate install runs as the
// SYSTEM account, and a PATH entry written into that profile's hive would only
// ever be visible to the SYSTEM account - useless to the users it is for.
//
// Exit codes: 0 success (including "already present" / "not present"),
//             2 usage error, 3 registry error.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <cstdio>
#include <vector>
#include <string>

namespace {

constexpr int kExitUsage = 2;
constexpr int kExitRegistry = 3;

std::wstring TrimTrailingSlashes(std::wstring s) {
    while (s.size() > 1 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
    return s;
}

std::wstring ToLower(std::wstring s) {
    if (!s.empty()) {
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    }
    return s;
}

bool SamePath(const std::wstring& a, const std::wstring& b) {
    return ToLower(TrimTrailingSlashes(a)) == ToLower(TrimTrailingSlashes(b));
}

std::vector<std::wstring> Split(const std::wstring& value) {
    // Empty segments are kept so the stored value can be reconstructed
    // byte-for-byte (a trailing ';' is common in hand-edited PATHs).
    std::vector<std::wstring> parts;
    std::wstring current;
    for (wchar_t ch : value) {
        if (ch == L';') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    parts.push_back(current);
    return parts;
}

std::wstring Join(const std::vector<std::wstring>& parts) {
    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) {
            out.push_back(L';');
        }
        out += parts[i];
    }
    return out;
}

bool ReadPathValue(HKEY key, std::wstring* value, DWORD* type) {
    DWORD bytes = 0;
    DWORD value_type = 0;
    LONG rc = RegQueryValueExW(key, L"Path", nullptr, &value_type, nullptr, &bytes);
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    if (value_type != REG_SZ && value_type != REG_EXPAND_SZ) {
        return false;
    }
    // Trailing NUL(s) are included in the size; keep room for an empty value.
    std::vector<wchar_t> buffer(bytes / sizeof(wchar_t) + 2, L'\0');
    bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    for (int attempt = 0; attempt < 3; ++attempt) {
        rc = RegQueryValueExW(key, L"Path", nullptr, &value_type,
                              reinterpret_cast<LPBYTE>(buffer.data()), &bytes);
        if (rc == ERROR_SUCCESS) {
            break;
        }
        if (rc == ERROR_MORE_DATA) {
            buffer.assign(bytes / sizeof(wchar_t) + 2, L'\0');
            bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
            continue;
        }
        return false;
    }
    if (rc != ERROR_SUCCESS) {
        return false;
    }
    *value = buffer.data();
    *type = value_type;
    return true;
}

void BroadcastEnvironmentChange() {
    DWORD_PTR result = 0;
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
                        reinterpret_cast<LPARAM>(L"Environment"),
                        SMTO_ABORTIFHUNG | SMTO_NOTIMEOUTIFNOTHUNG, 3000, &result);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // args: add|remove <dir> [--machine]. Per-user (HKCU) is the default so
    // scripts\install.ps1 keeps working unchanged.
    if (argc < 3 || argc > 4) {
        fwprintf(stderr, L"usage: volundex-path.exe add|remove <directory> [--machine]\n");
        return kExitUsage;
    }

    const std::wstring mode = argv[1];
    const std::wstring dir = TrimTrailingSlashes(argv[2]);
    bool machine = false;
    if (argc == 4) {
        if (std::wstring(argv[3]) != L"--machine") {
            fwprintf(stderr, L"volundex-path: unknown fourth argument '%ls' (expected --machine)\n", argv[3]);
            return kExitUsage;
        }
        machine = true;
    }
    if (mode != L"add" && mode != L"remove") {
        fwprintf(stderr, L"volundex-path: unknown mode '%ls'\n", mode.c_str());
        return kExitUsage;
    }
    if (dir.empty()) {
        fwprintf(stderr, L"volundex-path: empty directory\n");
        return kExitUsage;
    }

    HKEY key = nullptr;
    LONG rc = ERROR_SUCCESS;
    if (machine) {
        // SYSTEM PATH. Requires the elevated token the per-machine installers
        // run with; a non-elevated call fails here with access denied and the
        // caller treats that as the PATH step having failed.
        rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                           L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment",
                           0, KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &key);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"volundex-path: cannot open HKLM Session Manager Environment (%ld)\n", rc);
            return kExitRegistry;
        }
    } else {
        rc = RegOpenKeyExW(HKEY_CURRENT_USER, L"Environment", 0,
                           KEY_QUERY_VALUE | KEY_SET_VALUE, &key);
        if (rc != ERROR_SUCCESS) {
            fwprintf(stderr, L"volundex-path: cannot open HKCU\\Environment (%ld)\n", rc);
            return kExitRegistry;
        }
    }

    std::wstring current;
    DWORD type = REG_EXPAND_SZ;
    const bool have_value = ReadPathValue(key, &current, &type);

    std::vector<std::wstring> parts = Split(current);
    bool found = false;
    for (const auto& part : parts) {
        if (!part.empty() && SamePath(part, dir)) {
            found = true;
            break;
        }
    }

    if (mode == L"add" && found) {
        RegCloseKey(key);
        return 0;  // already present, leave the value byte-for-byte alone
    }
    if (mode == L"remove" && !found) {
        RegCloseKey(key);
        return 0;  // nothing to do
    }

    std::wstring new_value;
    if (mode == L"add") {
        // Pure append: never rewrite the existing value, so no entry is
        // expanded, reordered or lost. Keep a pre-existing trailing ';' at
        // the end so add/remove round-trips exactly.
        new_value = current;
        if (!new_value.empty() && new_value.back() != L';') {
            new_value.push_back(L';');
        }
        new_value += dir;
        if (!current.empty() && current.back() == L';') {
            new_value.push_back(L';');
        }
    } else {
        std::vector<std::wstring> kept;
        kept.reserve(parts.size());
        for (const auto& part : parts) {
            if (!part.empty() && SamePath(part, dir)) {
                continue;  // drop only the matching entry
            }
            kept.push_back(part);
        }
        new_value = Join(kept);
    }
    const DWORD bytes = static_cast<DWORD>((new_value.size() + 1) * sizeof(wchar_t));
    rc = RegSetValueExW(key, L"Path", 0, have_value ? type : REG_EXPAND_SZ,
                        reinterpret_cast<const BYTE*>(new_value.c_str()), bytes);
    RegCloseKey(key);

    if (rc != ERROR_SUCCESS) {
        fwprintf(stderr, L"volundex-path: cannot write the %ls Path value (%ld)\n",
                 machine ? L"system" : L"user", rc);
        return kExitRegistry;
    }

    BroadcastEnvironmentChange();
    return 0;
}
