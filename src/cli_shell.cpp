// Volundex - Explorer: the right-click menu entries
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"

namespace volundex::cli {

// VolundexApp.exe next to this exe, or empty. The portable volundex.exe has none.
std::wstring app_exe_path() {
    std::wstring p = current_exe_path();
    const size_t cut = p.find_last_of(L'\\');
    if (cut == std::wstring::npos) return {};
    p = p.substr(0, cut + 1) + L"VolundexApp.exe";
    const DWORD a = GetFileAttributesW(p.c_str());
    return a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY) ? std::wstring() : p;
}

std::wstring current_exe_path() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0) return {};
        if (n < buf.size()) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2);   // long path: grow and ask again
    }
}

std::wstring ctx_subkey(bool background) {
    std::wstring s = L"Software\\Classes\\Directory\\";
    if (background) s += L"Background\\";
    s += L"shell\\Volundex";
    return s;
}

// `app` is the full path of VolundexApp.exe, or empty when only volundex.exe is there.
CtxEntry ctx_entry(const std::wstring& root, bool background, const std::wstring& exe,
                   const std::wstring& app) {
    CtxEntry e;
    e.root = root;
    e.subkey = ctx_subkey(background);
    e.command_subkey = e.subkey + L"\\command";
    e.key = root + L"\\" + e.subkey;
    e.command_key = root + L"\\" + e.command_subkey;
    e.label = L"Analyse with Volundex";
    e.icon = exe + L",0";
    // %1 is the folder that was clicked, %V the folder whose empty space was
    // clicked; Explorer substitutes either inside the quotes. --pause keeps the
    // console window on screen: Explorer destroys it the moment the process
    // exits, and the size summary is the whole point of the click.
    e.command = L"\"" + exe + L"\" scan \"" + (background ? L"%V" : L"%1") + L"\" --pause";
    // With the app installed the click opens the folder in it instead.
    if (!app.empty()) e.command = L"\"" + app + L"\" \"" + (background ? L"%V" : L"%1") + L"\"";
    return e;
}

std::string win32_error_text(LSTATUS st) {
    wchar_t* text = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, (DWORD)st, 0, (LPWSTR)&text, 0, nullptr);
    std::string msg;
    if (n && text) {
        std::wstring w(text, n);
        while (!w.empty() && (w.back() == L'\n' || w.back() == L'\r' || w.back() == L' ')) w.pop_back();
        msg = wide_to_utf8(w);
    }
    LocalFree(text);
    if (msg.empty()) msg = "unknown error";
    return msg + " (Win32 " + std::to_string((long long)st) + ")";
}

LSTATUS reg_write_sz(HKEY hroot, const std::wstring& subkey, const wchar_t* name,
                     const std::wstring& value) {
    HKEY k = nullptr;
    LSTATUS st = RegCreateKeyExW(hroot, subkey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k,
                                 nullptr);
    if (st != ERROR_SUCCESS) return st;
    st = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)value.c_str(),
                        (DWORD)((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
    return st;
}

LSTATUS reg_read_sz(HKEY hroot, const std::wstring& subkey, const wchar_t* name,
                    std::wstring& out) {
    HKEY k = nullptr;
    LSTATUS st = RegOpenKeyExW(hroot, subkey.c_str(), 0, KEY_QUERY_VALUE, &k);
    if (st != ERROR_SUCCESS) return st;
    DWORD type = 0, bytes = 0;
    st = RegQueryValueExW(k, name, nullptr, &type, nullptr, &bytes);
    if (st == ERROR_SUCCESS) {
        if (type != REG_SZ && type != REG_EXPAND_SZ) {
            st = ERROR_DATATYPE_MISMATCH;
        } else {
            std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1, L'\0');
            DWORD got = (DWORD)(buf.size() * sizeof(wchar_t));
            st = RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf.data(), &got);
            if (st == ERROR_SUCCESS) {
                out.assign(buf.data(), buf.size());
                const size_t z = out.find(L'\0');
                if (z != std::wstring::npos) out.resize(z);
            }
        }
    }
    RegCloseKey(k);
    return st;
}

LSTATUS reg_delete_value(HKEY hroot, const std::wstring& subkey, const wchar_t* name) {
    HKEY k = nullptr;
    LSTATUS st = RegOpenKeyExW(hroot, subkey.c_str(), 0, KEY_SET_VALUE, &k);
    if (st != ERROR_SUCCESS) return st;
    st = RegDeleteValueW(k, name);
    RegCloseKey(k);
    return st;
}

bool reg_key_exists(HKEY hroot, const std::wstring& subkey) {
    HKEY k = nullptr;
    const LSTATUS st = RegOpenKeyExW(hroot, subkey.c_str(), 0, KEY_READ, &k);
    if (st == ERROR_SUCCESS) RegCloseKey(k);
    return st == ERROR_SUCCESS;
}

// What a key held before this command touched it, so a failure halfway through
// can put it back instead of leaving a menu entry with no command (which
// Explorer still shows, and which does nothing when clicked).
struct CtxSnapshot {
    bool key_existed = false;
    bool has_label = false, has_icon = false, has_command = false;
    std::wstring label, icon, command;
};

CtxSnapshot ctx_snapshot(HKEY hroot, const CtxEntry& e) {
    CtxSnapshot s;
    s.key_existed = reg_key_exists(hroot, e.subkey);
    if (!s.key_existed) return s;
    s.has_label = reg_read_sz(hroot, e.subkey, L"", s.label) == ERROR_SUCCESS;
    s.has_icon = reg_read_sz(hroot, e.subkey, L"Icon", s.icon) == ERROR_SUCCESS;
    s.has_command = reg_read_sz(hroot, e.command_subkey, L"", s.command) == ERROR_SUCCESS;
    return s;
}

void ctx_restore(HKEY hroot, const CtxEntry& e, const CtxSnapshot& s, std::string& problems) {
    // A key or value that is already gone is the state we wanted to get back to:
    // only a real refusal is worth reporting.
    auto note = [&](const std::wstring& key, LSTATUS st) {
        if (st != ERROR_SUCCESS && st != ERROR_FILE_NOT_FOUND)
            problems += "       " + wide_to_utf8(key) + ": " + win32_error_text(st) + "\n";
    };
    if (!s.key_existed) {
        note(e.key, RegDeleteTreeW(hroot, e.subkey.c_str()));
        return;
    }
    if (s.has_label) note(e.key, reg_write_sz(hroot, e.subkey, L"", s.label));
    else note(e.key, reg_delete_value(hroot, e.subkey, L""));
    if (s.has_icon) note(e.key, reg_write_sz(hroot, e.subkey, L"Icon", s.icon));
    else note(e.key, reg_delete_value(hroot, e.subkey, L"Icon"));
    if (s.has_command) note(e.command_key, reg_write_sz(hroot, e.command_subkey, L"", s.command));
    else note(e.command_key, RegDeleteTreeW(hroot, e.command_subkey.c_str()));
}

bool ctx_write(HKEY hroot, const CtxEntry& e, std::string& err) {
    const std::wstring* subkeys[3] = {&e.subkey, &e.subkey, &e.command_subkey};
    const wchar_t* names[3] = {L"", L"Icon", L""};
    const std::wstring* values[3] = {&e.label, &e.icon, &e.command};
    const std::wstring shown[3] = {e.key + L" (Default)", e.key + L"\\Icon",
                                   e.command_key + L" (Default)"};
    for (int i = 0; i < 3; ++i) {
        const LSTATUS st = reg_write_sz(hroot, *subkeys[i], names[i], *values[i]);
        if (st == ERROR_SUCCESS) continue;
        err = "cannot write " + wide_to_utf8(shown[i]) + "\n       " + win32_error_text(st);
        return false;
    }
    return true;
}

// Reads every value back out of the registry and compares it with what the pure
// functions say should be there: the menu counts as registered only when the
// bytes on disk agree with the command that was printed.
bool ctx_verify(HKEY hroot, const CtxEntry* entries, size_t n, std::string& err) {
    auto one = [&](const std::wstring& subkey, const wchar_t* name, const std::wstring& want,
                   const std::wstring& shown) {
        std::wstring got;
        const LSTATUS st = reg_read_sz(hroot, subkey, name, got);
        if (st == ERROR_SUCCESS && got == want) return true;
        err = "read back " + wide_to_utf8(shown) + ": ";
        if (st == ERROR_SUCCESS) err += "holds \"" + wide_to_utf8(got) + "\", expected \"" +
                                        wide_to_utf8(want) + "\"";
        else err += win32_error_text(st);
        return false;
    };
    for (size_t i = 0; i < n; ++i) {
        const CtxEntry& e = entries[i];
        if (!one(e.subkey, L"", e.label, e.key + L" (Default)")) return false;
        if (!one(e.subkey, L"Icon", e.icon, e.key + L"\\Icon")) return false;
        if (!one(e.command_subkey, L"", e.command, e.command_key + L" (Default)")) return false;
    }
    return true;
}

CtxState ctx_state(HKEY hroot, bool background) {
    CtxState s;
    const std::wstring subkey = ctx_subkey(background);
    if (!reg_key_exists(hroot, subkey)) return s;
    s.present = true;
    if (reg_read_sz(hroot, subkey + L"\\command", L"", s.command) != ERROR_SUCCESS)
        s.command.clear();
    return s;
}

bool ctx_install(CtxScope scope, const std::wstring& exe, bool print_only, std::string& out,
                 std::string& err) {
    const bool machine = scope == CtxScope::machine;
    // Volundex is a 64-bit binary, so this writes the 64-bit view of
    // Software\Classes - the one 64-bit Explorer reads. A 32-bit installer
    // would land in Wow6432Node\Classes instead, which is why the PowerShell
    // wrapper shells out to the binary rather than writing these keys itself.
    const std::wstring root = machine ? L"HKLM" : L"HKCU";
    const HKEY hroot = machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    const std::wstring app = app_exe_path();
    const CtxEntry entries[2] = {ctx_entry(root, false, exe, app), ctx_entry(root, true, exe, app)};

    out += std::string("  ") + (print_only ? "would register" : "registering") +
           " \"Analyse with Volundex\" for ";
    out += machine ? "every user on this PC (HKLM; needs an elevated shell)"
                   : "the current user (HKCU; no administrator rights needed)";
    out += "\n  Explorer runs the command directly - no shell extension is loaded.\n";
    for (const CtxEntry& e : entries) {
        out += "\n  " + wide_to_utf8(e.key) + "\n";
        out += "      (Default) = \"" + wide_to_utf8(e.label) + "\"\n";
        out += "      Icon      = \"" + wide_to_utf8(e.icon) + "\"\n";
        out += "  " + wide_to_utf8(e.command_key) + "\n";
        out += "      (Default) = " + wide_to_utf8(e.command) + "\n";
    }
    if (print_only) {
        out += "\n  --print-only: nothing was written to the registry.\n";
        return true;
    }

    CtxSnapshot snap[2] = {ctx_snapshot(hroot, entries[0]), ctx_snapshot(hroot, entries[1])};

    // Put both keys back the way the snapshot found them. A menu entry with no
    // command still shows in Explorer and does nothing when clicked, so a
    // half-written registration is worse than none.
    auto rollback = [&](std::string& e) {
        std::string back;
        for (int i = 0; i < 2; ++i) ctx_restore(hroot, entries[i], snap[i], back);
        if (back.empty()) {
            e += "\n       rolled back: the keys are as they were before this command";
        } else {
            e += "\n       rollback did not fully succeed; remove these by hand:\n" + back;
        }
    };

    for (const CtxEntry& e : entries) {
        if (ctx_write(hroot, e, err)) continue;
        rollback(err);
        return false;
    }
    if (!ctx_verify(hroot, entries, 2, err)) {
        rollback(err);
        return false;
    }

    out += "\n  [ok] read back: both keys hold the label, icon and command above\n";
    out += "\n  right-click a folder (or the empty space inside one) and choose\n"
           "  \"Analyse with Volundex\".\n";
    out += std::string("  remove it with: volundex --unregister-context-menu") +
           (machine ? " --machine\n" : "\n");
    return true;
}

bool ctx_remove(CtxScope scope, bool print_only, std::string& out, std::string& err) {
    const bool machine = scope == CtxScope::machine;
    const std::wstring root = machine ? L"HKLM" : L"HKCU";
    const HKEY hroot = machine ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;

    int present = 0;
    for (int i = 0; i < 2; ++i) {
        const bool background = i == 1;
        const std::wstring subkey = ctx_subkey(background);
        const std::wstring key = root + L"\\" + subkey;
        if (!reg_key_exists(hroot, subkey)) {
            out += "  " + wide_to_utf8(key) + " was not registered\n";
            continue;
        }
        ++present;
        if (print_only) {
            out += "  would delete " + wide_to_utf8(key) + "\n";
            continue;
        }
        const LSTATUS st = RegDeleteTreeW(hroot, subkey.c_str());
        if (st != ERROR_SUCCESS) {
            err = "cannot delete " + wide_to_utf8(key) + "\n       " + win32_error_text(st);
            return false;
        }
        out += "  deleted " + wide_to_utf8(key) + "\n";
    }

    if (print_only) {
        out += present ? "\n  --print-only: nothing was deleted.\n"
                       : "\n  nothing to remove.\n";
        return true;
    }
    // Read back: "deleted" on stdout is a claim, an absent key is the evidence.
    for (int i = 0; i < 2; ++i) {
        const std::wstring subkey = ctx_subkey(i == 1);
        if (reg_key_exists(hroot, subkey)) {
            err = "the key is still present after deletion: " + wide_to_utf8(root + L"\\" + subkey);
            return false;
        }
    }
    out += present ? "\n  [ok] read back: neither key exists now\n" : "\n";
    return true;
}

// A leading flag lands in opt["_flag"] (that is how --version has always
// worked); anywhere else it is an ordinary option. Both spellings select the
// same action.
bool flag_given(const Args& a, const char* name) {
    return a.has(name) || a.get("_flag") == std::string("--") + name;
}

} // namespace volundex::cli
