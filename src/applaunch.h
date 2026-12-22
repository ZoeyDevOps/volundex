// Volundex - starting the app without a console window
// SPDX-License-Identifier: Apache-2.0
//
// Shared by VolundexApp.exe (what the Start menu, the desktop shortcut and
// Explorer run) and by volundex.exe itself when it is double-clicked. Both start
// `volundex.exe serve --app` hidden and stay only until it says it is ready.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace volundex {

// Quotes one argument the way CommandLineToArgvW undoes it: backslashes are
// doubled only in front of a quote, so "C:\" survives as C:\ .
inline std::wstring app_quote_arg(const std::wstring& a) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++slashes; continue; }
        if (c == L'"') out.append(slashes * 2 + 1, L'\\');
        else out.append(slashes, L'\\');
        slashes = 0;
        out.push_back(c);
    }
    out.append(slashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

// Explorer passes "%1" for a drive as "C:\", which Windows parses as C:" .
// A quote can never be part of a path, so it is the lost backslash.
inline std::wstring app_clean_path(std::wstring p) {
    while (!p.empty() && (p.back() == L' ' || p.back() == L'\t')) p.pop_back();
    if (!p.empty() && p.back() == L'"') p.back() = L'\\';
    return p;
}

inline std::wstring app_server_command(const std::wstring& exe, const std::wstring& start) {
    std::wstring cmd = app_quote_arg(exe) + L" serve --app";
    if (!start.empty()) cmd += L" --start " + app_quote_arg(start);
    return cmd;
}

// Starts the server hidden and waits until it closes its error pipe (it is up
// and its window is opening) or ends. Returns true when it is running; on
// failure `message` holds what it wrote.
inline bool app_start_server(const std::wstring& exe, const std::wstring& start,
                             std::string& message, DWORD& code) {
    message.clear();
    code = 0;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { code = GetLastError(); return false; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    // Hand the child these two handles and nothing else.
    HANDLE list[2] = {nul, wr};
    SIZE_T need = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &need);
    std::vector<unsigned char> buf(need ? need : 1);
    auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul;
    si.StartupInfo.hStdOutput = nul;
    si.StartupInfo.hStdError = wr;
    PROCESS_INFORMATION pi{};
    BOOL ok = nul != INVALID_HANDLE_VALUE &&
              InitializeProcThreadAttributeList(attrs, 1, 0, &need);
    if (ok) {
        si.lpAttributeList = attrs;
        ok = UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list,
                                       sizeof list, nullptr, nullptr);
        if (ok) {
            std::wstring cmd = app_server_command(exe, start);
            ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                &si.StartupInfo, &pi);
        }
        if (!ok) code = GetLastError();
        DeleteProcThreadAttributeList(attrs);
    } else {
        code = GetLastError();
    }
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return false; }

    // Without this the browser window may open behind the folder window the
    // user just clicked in.
    AllowSetForegroundWindow(pi.dwProcessId);
    char chunk[1024];
    DWORD got = 0;
    while (ReadFile(rd, chunk, sizeof chunk, &got, nullptr) && got)
        if (message.size() < 8192) message.append(chunk, got);
    CloseHandle(rd);
    // The pipe closes either because the server is ready or because it ended;
    // an ending process needs a moment to be signalled.
    const bool ended = WaitForSingleObject(pi.hProcess, 400) == WAIT_OBJECT_0;
    if (ended) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return !ended;
}

} // namespace volundex
