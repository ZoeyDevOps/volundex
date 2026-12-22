// Volundex - POSIX implementation of the Win32 compatibility shim.
// SPDX-License-Identifier: Apache-2.0
//
// One translation unit holds the whole shim: file I/O over open/read/write,
// directory enumeration over opendir/readdir/lstat, time, threads/events,
// sockets' WSA bookkeeping, and the failing stubs for the Windows-only
// subsystems (registry, services, ACL/SDDL, COM property store, printing).
//
// Path model: the portable sources were written for Win32, so they join
// names with '\\' and sometimes hand us a drive-style or mixed path. This
// shim maps both '\\' and '/' to the POSIX separator, collapses duplicate
// slashes, ignores a leading "\\\\?\\" and maps a drive prefix ("C:") to the
// POSIX root. Every wstring is UTF-32 (Linux wchar_t); the narrow side is
// UTF-8. GetFullPathNameW returns POSIX-separator absolute paths.
#include "windows.h"
#include "winsock2.h"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

thread_local DWORD g_last_error = 0;

std::string g_cmdline_storage;      // UTF-8 command line, kept alive for GetCommandLineA
std::wstring g_cmdline_w;

// ---------------------------------------------------------------- UTF-8 <-> wstring
void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back((char)cp);
    } else if (cp <= 0x7FF) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

std::string w2u8(const wchar_t* s, size_t n = (size_t)-1) {
    std::string out;
    if (!s) return out;
    size_t i = 0;
    while (n == (size_t)-1 ? s[i] != 0 : i < n) {
        uint32_t cp = (uint32_t)s[i++];
        // wchar_t is UTF-32; fold a stray UTF-16 surrogate pair if one exists.
        if (cp >= 0xD800 && cp <= 0xDBFF && (n == (size_t)-1 ? s[i] != 0 : i < n)) {
            const uint32_t lo = (uint32_t)s[i];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            } else {
                cp = 0xFFFD;
            }
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        } else if (cp > 0x10FFFF) {
            cp = 0xFFFD;
        }
        append_utf8(out, cp);
    }
    return out;
}

std::wstring u82w(const char* s, size_t n = (size_t)-1) {
    std::wstring out;
    if (!s) return out;
    const unsigned char* p = (const unsigned char*)s;
    size_t i = 0;
    while (n == (size_t)-1 ? p[i] != 0 : i < n) {
        const unsigned c = p[i];
        uint32_t cp = 0xFFFD;
        size_t need = 0;
        if (c < 0x80) { cp = c; need = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; need = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; need = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; need = 3; }
        else { out.push_back((wchar_t)0xFFFD); ++i; continue; }
        if (i + need >= (n == (size_t)-1 ? (size_t)-1 : n) && n != (size_t)-1) {
            out.push_back((wchar_t)0xFFFD); break;
        }
        bool ok = (i + need < (n == (size_t)-1 ? (size_t)-1 : n)) || n == (size_t)-1;
        if (ok) {
            for (size_t k = 1; k <= need; ++k) {
                if ((p[i + k] & 0xC0) != 0x80) { ok = false; break; }
                cp = (cp << 6) | (p[i + k] & 0x3F);
            }
        }
        if (!ok) { out.push_back((wchar_t)0xFFFD); ++i; continue; }
        out.push_back((wchar_t)cp);
        i += need + 1;
    }
    return out;
}

std::wstring u82w(const std::string& s) { return u82w(s.data(), s.size()); }
std::string w2u8(const std::wstring& s) { return w2u8(s.data(), s.size()); }

// ---------------------------------------------------------------- paths
std::string collapse_slashes(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (char c : in) {
        if (c == '\\') c = '/';
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    return out;
}

// Convert a shim-visible path (Win32 or POSIX) to the bytes POSIX syscalls want.
std::string to_posix(const wchar_t* w) {
    if (!w) return std::string();
    std::wstring s(w);
    if (s.size() >= 4 && s.compare(0, 4, L"\\\\?\\") == 0) s.erase(0, 4);
    else if (s.size() >= 4 && s.compare(0, 4, L"\\??\\") == 0) s.erase(0, 4);
    // Drive prefix: every drive in this shim is the POSIX root.
    if (s.size() >= 2 && s[1] == L':' &&
        ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'a' && s[0] <= L'z'))) {
        s.erase(0, 2);
    }
    std::string p = collapse_slashes(w2u8(s));
    if (p.empty()) p = ".";
    // A single leading separator is the root; a double one is a UNC-ish form
    // we map to the root as well (there are no network shares here).
    while (p.size() > 1 && p[0] == '/' && p[1] == '/') p.erase(0, 1);
    return p;
}

std::string to_posix(const std::string& s) { return to_posix(u82w(s).c_str()); }

std::string dirname_of(const std::string& p) {
    const size_t s = p.find_last_of('/');
    if (s == std::string::npos) return ".";
    if (s == 0) return "/";
    return p.substr(0, s);
}

DWORD error_from_errno(int e, const std::string& path) {
    switch (e) {
        case ENOENT: {
            // Windows distinguishes "the file itself is missing" from "a parent
            // directory is missing".
            struct stat st{};
            const std::string d = dirname_of(path);
            if (::stat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return ERROR_FILE_NOT_FOUND;
            return ERROR_PATH_NOT_FOUND;
        }
        case EACCES:
        case EPERM:
        case EROFS:          return ERROR_ACCESS_DENIED;
        case EEXIST:         return ERROR_ALREADY_EXISTS;
        case ENOTDIR:        return ERROR_PATH_NOT_FOUND;
        case EISDIR:         return ERROR_ACCESS_DENIED;
        case ENAMETOOLONG:   return ERROR_FILENAME_EXCED_RANGE;
        case EMFILE:
        case ENFILE:         return ERROR_TOO_MANY_OPEN_FILES;
        case ENOSPC:         return ERROR_DISK_FULL;
        case EXDEV:          return ERROR_NOT_SAME_DEVICE;
        case ELOOP:          return ERROR_CANT_RESOLVE_FILENAME;
        case ENOTEMPTY:      return ERROR_DIR_NOT_EMPTY;
        case EINVAL:         return ERROR_INVALID_PARAMETER;
        case EBADF:          return ERROR_INVALID_HANDLE;
        case ENOMEM:         return ERROR_NOT_ENOUGH_MEMORY;
        case EAGAIN:         return ERROR_SHARING_VIOLATION;
        case EBUSY:          return ERROR_BUSY;
        case EINTR:          return ERROR_OPERATION_ABORTED;
        case EIO:            return ERROR_GEN_FAILURE;
        default:             return ERROR_GEN_FAILURE;
    }
}

DWORD set_errno_error(int e, const std::string& path) {
    const DWORD d = error_from_errno(e, path);
    g_last_error = d;
    return d;
}

// ---------------------------------------------------------------- FILETIME helpers
constexpr int64_t kEpochDiff100ns = 11644473600LL * 10000000LL;  // 1601 -> 1970

FILETIME ft_from_timespec(time_t sec, long nsec) {
    FILETIME ft{};
    int64_t t = (int64_t)sec * 10000000LL + (int64_t)nsec / 100LL + kEpochDiff100ns;
    if (t < 0) t = 0;
    ft.dwLowDateTime = (DWORD)(uint32_t)((uint64_t)t & 0xFFFFFFFFu);
    ft.dwHighDateTime = (DWORD)(uint32_t)((uint64_t)t >> 32);
    return ft;
}

int64_t timespec_from_ft(const FILETIME& ft) {
    const int64_t t = ((int64_t)ft.dwHighDateTime << 32) | (uint32_t)ft.dwLowDateTime;
    return (t - kEpochDiff100ns) / 10000000LL;
}

void fill_win32_attrs(DWORD* out, const struct stat& st, const std::string& path) {
    DWORD a = 0;
    if (S_ISDIR(st.st_mode)) a |= FILE_ATTRIBUTE_DIRECTORY;
    if (S_ISLNK(st.st_mode)) a |= FILE_ATTRIBUTE_REPARSE_POINT;
    if (!(st.st_mode & S_IWUSR)) a |= FILE_ATTRIBUTE_READONLY;
    const std::string base = path.substr(path.find_last_of('/') == std::string::npos
                                            ? 0 : path.find_last_of('/') + 1);
    if (!base.empty() && base[0] == '.') a |= FILE_ATTRIBUTE_HIDDEN;
    if (a == 0) a = FILE_ATTRIBUTE_NORMAL;
    *out = a;
}

void fill_find_data(const struct stat& st, const std::string& full, const std::string& name,
                    WIN32_FIND_DATAW& fd) {
    std::memset(&fd, 0, sizeof fd);
    fill_win32_attrs(&fd.dwFileAttributes, st, full);
    fd.ftCreationTime = ft_from_timespec(st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    fd.ftLastAccessTime = ft_from_timespec(st.st_atim.tv_sec, st.st_atim.tv_nsec);
    fd.ftLastWriteTime = ft_from_timespec(st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    const uint64_t sz = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
    fd.nFileSizeHigh = (DWORD)(sz >> 32);
    fd.nFileSizeLow = (DWORD)(sz & 0xFFFFFFFFu);
    const std::wstring wname = u82w(name);
    size_t n = std::min<size_t>(wname.size(), MAX_PATH - 1);
    for (size_t i = 0; i < n; ++i) fd.cFileName[i] = wname[i];
    fd.cFileName[n] = 0;
}

// ---------------------------------------------------------------- find handles
struct FindHandle {
    DIR*           dir = nullptr;
    std::wstring   pattern;
    std::string    dir_path;
    bool           single = false;
};

} // namespace

// (the placeholder above is never instantiated; kept out of the public header)
