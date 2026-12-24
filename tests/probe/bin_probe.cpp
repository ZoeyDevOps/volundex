// What does Windows do with an item that does not fit in the Recycle Bin?
// Only for the virtual disk of this temporary branch.
//   bin_probe info <root>                     what Windows says about the bin
//   bin_probe move <flags> <file>             one IFileOperation, everything the sink hears
#ifndef UNICODE
#define UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include <atomic>
#include <thread>

static std::wstring key_of(const wchar_t* root) {
    wchar_t vol[MAX_PATH] = {0};
    if (!GetVolumeNameForVolumeMountPointW(root, vol, MAX_PATH)) return L"";
    std::wstring v(vol);
    const size_t a = v.find(L'{'), b = v.find(L'}');
    return L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\Volume\\" + v.substr(a, b - a + 1);
}
static void number(const std::wstring& key, const wchar_t* name) {
    DWORD v = 0, n = sizeof v;
    const LSTATUS s = RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_DWORD, nullptr, &v, &n);
    if (s) wprintf(L" %ls=(none)", name); else wprintf(L" %ls=%lu", name, v);
}
static void info(const wchar_t* root) {
    ULARGE_INTEGER total{}, avail{};
    GetDiskFreeSpaceExW(root, nullptr, &total, &avail);
    wprintf(L"info total=%llu MB free=%llu MB", total.QuadPart >> 20, avail.QuadPart >> 20);
    const std::wstring key = key_of(root);
    number(key, L"MaxCapacity");
    number(key, L"NukeOnDelete");
    SHQUERYRBINFO q{};
    q.cbSize = sizeof q;
    const HRESULT hr = SHQueryRecycleBinW(root, &q);
    wprintf(L" query=0x%08lX items=%lld bytes=%lld\n", (unsigned long)hr, q.i64NumItems, q.i64Size);
}
struct Sink final : IFileOperationProgressSink {
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (id != __uuidof(IUnknown) && id != __uuidof(IFileOperationProgressSink)) { *out = nullptr; return E_NOINTERFACE; }
        *out = this;
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP StartOperations() override { return S_OK; }
    STDMETHODIMP FinishOperations(HRESULT h) override { wprintf(L"  finish=0x%08lX", (unsigned long)h); return S_OK; }
    STDMETHODIMP PreRenameItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostRenameItem(DWORD, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { wprintf(L"  premove"); return S_OK; }
    STDMETHODIMP PostMoveItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostCopyItem(DWORD, IShellItem*, IShellItem*, LPCWSTR, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP PreDeleteItem(DWORD f, IShellItem*) override { wprintf(L"  pre=0x%lX", f); return S_OK; }
    STDMETHODIMP PostDeleteItem(DWORD f, IShellItem*, HRESULT hr, IShellItem* now) override {
        wprintf(L"  post=0x%lX hr=0x%08lX new=%d", f, (unsigned long)hr, now != nullptr);
        PWSTR p = nullptr;
        if (now && SUCCEEDED(now->GetDisplayName(SIGDN_FILESYSPATH, &p))) { wprintf(L" at=%ls", p); CoTaskMemFree(p); }
        return S_OK;
    }
    STDMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return S_OK; }
    STDMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR, LPCWSTR, DWORD, HRESULT, IShellItem*) override { return S_OK; }
    STDMETHODIMP UpdateProgress(UINT, UINT) override { return S_OK; }
    STDMETHODIMP ResetTimer() override { return S_OK; }
    STDMETHODIMP PauseTimer() override { return S_OK; }
    STDMETHODIMP ResumeTimer() override { return S_OK; }
};
static int move(DWORD flags, const wchar_t* path) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    IFileOperation* op = nullptr;
    IShellItem* item = nullptr;
    Sink sink;
    DWORD cookie = 0;
    BOOL aborted = FALSE;
    HRESULT hr = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op));
    if (SUCCEEDED(hr)) hr = op->SetOperationFlags(flags);
    if (SUCCEEDED(hr)) hr = SHCreateItemFromParsingName(path, nullptr, IID_PPV_ARGS(&item));
    if (SUCCEEDED(hr)) hr = op->Advise(&sink, &cookie);
    if (SUCCEEDED(hr)) hr = op->DeleteItem(item, nullptr);
    wprintf(L"  set=0x%08lX", (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        hr = op->PerformOperations();
        op->GetAnyOperationsAborted(&aborted);
    }
    wchar_t at[1024] = {0};
    FILE_STANDARD_INFO si{};
    GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si);
    const DWORD n = GetFinalPathNameByHandleW(h, at, 1024, FILE_NAME_NORMALIZED);
    wprintf(L"  perform=0x%08lX aborted=%d  still-there=%d  handle: links=%lu pending=%d path=%ls (%lu)\n", (unsigned long)hr, aborted,
            GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES, si.NumberOfLinks, si.DeletePending, n ? at : L"-", n ? 0 : GetLastError());
    return 0;
}
// The same move, while another thread looks for windows and closes them.
static DWORD g_worker = 0;
static BOOL CALLBACK child(HWND w, LPARAM) {
    wchar_t t[300] = {0};
    GetWindowTextW(w, t, 300);
    if (t[0]) wprintf(L" / %ls", t);
    return TRUE;
}
static BOOL CALLBACK top(HWND w, LPARAM close) {
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w)) return TRUE;
    wchar_t cls[100] = {0}, t[300] = {0};
    GetClassNameW(w, cls, 100);
    GetWindowTextW(w, t, 300);
    wprintf(L"\n     window class=%ls title=%ls worker-thread=%d", cls, t, tid == g_worker);
    EnumChildWindows(w, child, 0);
    if (close) PostMessageW(w, WM_CLOSE, 0, 0);
    return TRUE;
}
static int closing(DWORD flags, const wchar_t* path) {
    std::atomic<bool> done{false};
    std::thread t([&] { g_worker = GetCurrentThreadId(); move(flags, path); done = true; });
    const ULONGLONG from = GetTickCount64();
    while (!done && GetTickCount64() - from < 12000) { Sleep(150); if (!done) EnumWindows(top, 1); }
    if (!done) { wprintf(L"\n     still waiting, file there=%d\n", GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES); ExitProcess(3); }
    t.join();
    return 0;
}
static void registry(const wchar_t* root) { wprintf(L"registry"); const std::wstring k = key_of(root); number(k, L"MaxCapacity"); number(k, L"NukeOnDelete"); wprintf(L"\n"); }
int wmain(int c, wchar_t** v) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (c == 3 && !wcscmp(v[1], L"info")) { info(v[2]); return 0; }
    if (c == 4 && !wcscmp(v[1], L"move")) return move(wcstoul(v[2], nullptr, 0), v[3]);
    if (c == 3 && !wcscmp(v[1], L"registry")) { registry(v[2]); return 0; }
    if (c == 4 && !wcscmp(v[1], L"close")) return closing(wcstoul(v[2], nullptr, 0), v[3]);
    return 2;
}
