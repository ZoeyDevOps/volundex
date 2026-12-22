// VolundexApp.exe - opens Volundex as an app, without a console window
// SPDX-License-Identifier: Apache-2.0
//
//   VolundexApp.exe             open Volundex
//   VolundexApp.exe "<folder>"  open Volundex and scan that folder
//
// It starts volundex.exe from its own folder, waits until that is ready and
// ends. volundex.exe ends by itself when its last window is closed.
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "applaunch.h"
#include <commctrl.h>
#include <shellapi.h>

namespace {

struct Texts {
    const wchar_t* title;
    const wchar_t* failed;
    const wchar_t* missing;
    const wchar_t* more;
};

Texts texts() {
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
        case LANG_DUTCH:
            return {L"Volundex kan niet starten", L"Probeer het opnieuw. Blijft dit gebeuren, geef dan de details door aan je IT-beheerder.",
                    L"volundex.exe ontbreekt in de installatiemap. Installeer Volundex opnieuw.", L"Details"};
        case LANG_GERMAN:
            return {L"Volundex kann nicht gestartet werden", L"Versuchen Sie es erneut. Tritt das Problem weiter auf, geben Sie die Details an Ihre IT weiter.",
                    L"volundex.exe fehlt im Installationsordner. Installieren Sie Volundex neu.", L"Details"};
        case LANG_FRENCH:
            return {L"Volundex ne peut pas d\u00e9marrer", L"R\u00e9essayez. Si le probl\u00e8me persiste, transmettez les d\u00e9tails \u00e0 votre service informatique.",
                    L"volundex.exe est absent du dossier d\u2019installation. R\u00e9installez Volundex.", L"D\u00e9tails"};
        case LANG_SPANISH:
            return {L"Volundex no puede iniciarse", L"Vuelve a intentarlo. Si sigue ocurriendo, env\u00eda los detalles a tu equipo de TI.",
                    L"Falta volundex.exe en la carpeta de instalaci\u00f3n. Vuelve a instalar Volundex.", L"Detalles"};
        default:
            return {L"Volundex can't start", L"Try again. If it keeps happening, send the details to your IT team.",
                    L"volundex.exe is missing from the installation folder. Reinstall Volundex.", L"Details"};
    }
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

void show_error(const wchar_t* body, std::wstring details) {
    const Texts t = texts();
    while (!details.empty() && (details.back() == L'\n' || details.back() == L'\r')) details.pop_back();
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof c;
    c.hInstance = GetModuleHandleW(nullptr);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    c.dwCommonButtons = TDCBF_CLOSE_BUTTON;
    c.pszWindowTitle = L"Volundex";
    c.pszMainIcon = TD_ERROR_ICON;
    c.pszMainInstruction = t.title;
    c.pszContent = body;
    if (!details.empty()) {
        c.pszExpandedInformation = details.c_str();
        c.pszCollapsedControlText = t.more;
        c.pszExpandedControlText = t.more;
    }
    if (FAILED(TaskDialogIndirect(&c, nullptr, nullptr, nullptr)))
        MessageBoxW(nullptr, (std::wstring(body) + L"\n\n" + details).c_str(), t.title,
                    MB_OK | MB_ICONERROR);
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    std::wstring self(32768, L'\0');
    self.resize(GetModuleFileNameW(nullptr, self.data(), (DWORD)self.size()));
    const size_t cut = self.find_last_of(L'\\');
    const std::wstring server = (cut == std::wstring::npos ? std::wstring() : self.substr(0, cut + 1)) + L"volundex.exe";

    std::wstring start;
    int argc = 0;
    if (LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        if (argc > 1) start = volundex::app_clean_path(argv[1]);
        LocalFree(argv);
    }
    if (GetFileAttributesW(server.c_str()) == INVALID_FILE_ATTRIBUTES) {
        show_error(texts().missing, server);
        return 2;
    }
    std::string message;
    DWORD code = 0;
    if (volundex::app_start_server(server, start, message, code)) return 0;
    show_error(texts().failed, message.empty() ? L"volundex.exe: " + std::to_wstring(code) : widen(message));
    return 1;
}
