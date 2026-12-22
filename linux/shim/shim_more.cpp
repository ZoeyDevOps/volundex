// Volundex - POSIX implementations for the Win32 surface declared in windows.h
// SPDX-License-Identifier: Apache-2.0
//
// This translation unit holds the public shim entry points: file I/O over
// open/read/write/lseek, path handling, directory creation, time conversion,
// and the failing stubs for Windows-only facilities (security descriptors, COM
// property stores, version resources, device control). The helpers in
// shim_core.cpp are file-local, so the small UTF-8/path utilities are repeated
// here in an anonymous namespace.
#include "windows.h"
#include "winsock2.h"
#include "native_path.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <sys/time.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <algorithm>
#include <string>
#include <vector>

#undef setsockopt

namespace {

thread_local DWORD g_last = 0;

constexpr int64_t kEpochDiff100ns = 11644473600LL * 10000000LL;  // 1601 -> 1970
constexpr VARTYPE kVT_EMPTY = 0;
constexpr VARTYPE kVT_BSTR = 8;
constexpr VARTYPE kVT_LPWSTR = 31;

int fd_of(HANDLE h) {
    if (h == INVALID_HANDLE_VALUE || h == nullptr) return -1;
    return (int)(intptr_t)h;
}

HANDLE handle_of(int fd) { return (HANDLE)(intptr_t)fd; }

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

// `bad` receives whether an invalid sequence was replaced with U+FFFD, which is
// what MB_ERR_INVALID_CHARS asks about.
std::wstring u82w(const char* s, size_t n, bool* bad = nullptr) {
    std::wstring out;
    if (bad) *bad = false;
    if (!s) return out;
    out.reserve(n);
    for (size_t i = 0; i < n;) {
        uint32_t cp = 0;
        const size_t len = volundex::utf8_decode_one(s, n, i, cp);
        if (len == 0) {
            out.push_back((wchar_t)0xFFFD);
            if (bad) *bad = true;
            ++i;
            continue;
        }
        out.push_back((wchar_t)cp);
        i += len;
    }
    return out;
}

std::wstring u82w(const std::string& s) { return u82w(s.data(), s.size()); }

// Upper half of code page 437, the encoding of old ZIP entry names.
const uint16_t kCp437[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7,
    0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9,
    0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA,
    0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F,
    0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B,
    0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4,
    0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248,
    0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

// The path as the kernel wants it. Only '/' separates components, and '\\' or
// "C:" in a name stay what they are: an earlier version turned '\\' into '/',
// so a file called "x\\y" was read as y inside x, and "..\\y" left the folder.
std::string to_posix(const wchar_t* w) {
    if (!w) return std::string();
    const std::string p = volundex::wide_to_native(w);
    return p.empty() ? std::string(".") : p;
}

std::string dirname_of(const std::string& p) {
    const size_t s = p.find_last_of('/');
    if (s == std::string::npos) return ".";
    if (s == 0) return "/";
    return p.substr(0, s);
}

DWORD err_from(int e, const std::string& path) {
    switch (e) {
        case ENOENT: {
            struct stat st{};
            const std::string d = dirname_of(path);
            if (::stat(d.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return ERROR_FILE_NOT_FOUND;
            return ERROR_PATH_NOT_FOUND;
        }
        case EACCES:
        case EPERM:
        case EROFS:        return ERROR_ACCESS_DENIED;
        case EEXIST:       return ERROR_ALREADY_EXISTS;
        case ENOTDIR:      return ERROR_PATH_NOT_FOUND;
        case EISDIR:       return ERROR_ACCESS_DENIED;
        case ENAMETOOLONG: return ERROR_FILENAME_EXCED_RANGE;
        case EMFILE:
        case ENFILE:       return ERROR_TOO_MANY_OPEN_FILES;
        case ENOSPC:       return ERROR_DISK_FULL;
        case EXDEV:        return ERROR_NOT_SAME_DEVICE;
        case ELOOP:        return ERROR_CANT_RESOLVE_FILENAME;
        case ENOTEMPTY:    return ERROR_DIR_NOT_EMPTY;
        case EINVAL:       return ERROR_INVALID_PARAMETER;
        case EBADF:        return ERROR_INVALID_HANDLE;
        case ENOMEM:       return ERROR_NOT_ENOUGH_MEMORY;
        case EAGAIN:       return ERROR_SHARING_VIOLATION;
        case EBUSY:        return ERROR_BUSY;
        case EINTR:        return ERROR_OPERATION_ABORTED;
        default:           return ERROR_GEN_FAILURE;
    }
}

DWORD fail(int e, const std::string& path) {
    g_last = err_from(e, path);
    return g_last;
}

FILETIME ft_from_sec(int64_t sec, long nsec) {
    FILETIME ft{};
    int64_t t = sec * 10000000LL + (int64_t)nsec / 100LL + kEpochDiff100ns;
    if (t < 0) t = 0;
    ft.dwLowDateTime = (DWORD)(uint32_t)((uint64_t)t & 0xFFFFFFFFu);
    ft.dwHighDateTime = (DWORD)(uint32_t)((uint64_t)t >> 32);
    return ft;
}

int64_t sec_from_ft(const FILETIME& ft) {
    const int64_t t = ((int64_t)ft.dwHighDateTime << 32) | (uint32_t)ft.dwLowDateTime;
    return (t - kEpochDiff100ns) / 10000000LL;
}

void set_attrs(DWORD* out, const struct stat& st) {
    DWORD a = 0;
    if (S_ISDIR(st.st_mode)) a |= FILE_ATTRIBUTE_DIRECTORY;
    if (S_ISLNK(st.st_mode)) a |= FILE_ATTRIBUTE_REPARSE_POINT;
    if (!(st.st_mode & S_IWUSR)) a |= FILE_ATTRIBUTE_READONLY;
    if (a == 0) a = FILE_ATTRIBUTE_NORMAL;
    *out = a;
}

void fill_systemtime(LPSYSTEMTIME st, const struct tm& tm, int ms) {
    st->wYear = (WORD)(tm.tm_year + 1900);
    st->wMonth = (WORD)(tm.tm_mon + 1);
    st->wDayOfWeek = (WORD)(tm.tm_wday % 7);
    st->wDay = (WORD)tm.tm_mday;
    st->wHour = (WORD)tm.tm_hour;
    st->wMinute = (WORD)tm.tm_min;
    st->wSecond = (WORD)tm.tm_sec;
    st->wMilliseconds = (WORD)ms;
}

std::string normalize_abs(const std::string& in) {
    std::string abs = in;
    if (abs.empty() || abs[0] != '/') {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        abs = std::string(cwd) + "/" + in;
    }
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < abs.size()) {
        size_t j = abs.find('/', i);
        if (j == std::string::npos) j = abs.size();
        const std::string seg = abs.substr(i, j - i);
        if (seg.empty() || seg == ".") {
            // skip
        } else if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(seg);
        }
        i = j + 1;
    }
    std::string out;
    for (const auto& s : parts) { out += "/"; out += s; }
    if (out.empty()) out = "/";
    return out;
}

std::string getenv_or(const char* name, const char* fallback) {
    const char* v = ::getenv(name);
    return (v && *v) ? std::string(v) : std::string(fallback);
}

} // namespace

// ---------------------------------------------------------------- errors
DWORD GetLastError(void) { return g_last; }

// ---------------------------------------------------------------- UTF-8 <-> UTF-16/32
int MultiByteToWideChar(UINT CodePage, DWORD dwFlags, LPCSTR lpMultiByteStr, int cbMultiByte,
                        LPWSTR lpWideCharStr, int cchWideChar) {
    if (!lpMultiByteStr || cbMultiByte == 0) return 0;
    const size_t n = cbMultiByte < 0 ? std::strlen(lpMultiByteStr) + 1 : (size_t)cbMultiByte;
    std::wstring w;
    if (CodePage == 437) {
        for (size_t i = 0; i < n; ++i) {
            const unsigned char c = (unsigned char)lpMultiByteStr[i];
            w.push_back((wchar_t)(c < 0x80 ? c : kCp437[c - 0x80]));
        }
    } else {
        bool bad = false;
        w = u82w(lpMultiByteStr, n, &bad);
        if (bad && (dwFlags & MB_ERR_INVALID_CHARS)) {
            g_last = ERROR_NO_UNICODE_TRANSLATION;
            return 0;
        }
    }
    const int need = (int)w.size();
    if (cchWideChar == 0) return need;
    if (cchWideChar < need) {
        g_last = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    for (int i = 0; i < need; ++i) lpWideCharStr[i] = w[(size_t)i];
    return need;
}

int WideCharToMultiByte(UINT CodePage, DWORD dwFlags, LPCWSTR lpWideCharStr, int cchWideChar,
                        LPSTR lpMultiByteStr, int cbMultiByte, LPCSTR lpDefaultChar,
                        LPBOOL lpUsedDefaultChar) {
    (void)CodePage;
    (void)dwFlags;
    (void)lpDefaultChar;
    if (lpUsedDefaultChar) *lpUsedDefaultChar = FALSE;
    if (!lpWideCharStr || cchWideChar == 0) return 0;
    std::string s;
    if (cchWideChar < 0) {
        s = w2u8(lpWideCharStr);
        s.push_back('\0');
    } else {
        s = w2u8(lpWideCharStr, (size_t)cchWideChar);
    }
    const int need = (int)s.size();
    if (cbMultiByte == 0) return need;
    if (cbMultiByte < need) {
        g_last = ERROR_INSUFFICIENT_BUFFER;
        return 0;
    }
    for (int i = 0; i < need; ++i) lpMultiByteStr[i] = s[(size_t)i];
    return need;
}

// ---------------------------------------------------------------- file I/O
HANDLE CreateFileW(LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
                   LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
                   DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {
    (void)dwShareMode;
    (void)lpSecurityAttributes;
    (void)hTemplateFile;
    const std::string path = to_posix(lpFileName);
    const bool data_access =
        (dwDesiredAccess & ~(DWORD)(FILE_READ_ATTRIBUTES | SYNCHRONIZE | READ_CONTROL)) != 0;
    if (dwCreationDisposition == OPEN_EXISTING && !data_access) {
        // Only metadata is wanted. O_PATH does not open the file itself, so a
        // named pipe cannot block here and no read permission is needed.
        const int pfd = ::open(path.c_str(),
                               O_PATH | O_CLOEXEC |
                                   ((dwFlagsAndAttributes & FILE_FLAG_OPEN_REPARSE_POINT) ? O_NOFOLLOW : 0));
        if (pfd < 0) {
            fail(errno, path);
            return INVALID_HANDLE_VALUE;
        }
        return handle_of(pfd);
    }
    int oflags = 0;
    const bool want_read = (dwDesiredAccess &
                            (GENERIC_READ | GENERIC_EXECUTE | FILE_READ_DATA | FILE_READ_ATTRIBUTES |
                             FILE_READ_EA | FILE_LIST_DIRECTORY)) != 0;
    const bool want_write = (dwDesiredAccess &
                             (GENERIC_WRITE | FILE_WRITE_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA |
                              FILE_APPEND_DATA)) != 0;
    if (want_read && want_write) oflags = O_RDWR;
    else if (want_write) oflags = O_WRONLY;
    else oflags = O_RDONLY;
    // FILE_APPEND_DATA without FILE_WRITE_DATA means every write goes to the end.
    // Without O_APPEND each audit event overwrote the one before it.
    if ((dwDesiredAccess & FILE_APPEND_DATA) && !(dwDesiredAccess & (GENERIC_WRITE | FILE_WRITE_DATA)))
        oflags |= O_APPEND;

    switch (dwCreationDisposition) {
        case CREATE_NEW:        oflags |= O_CREAT | O_EXCL; break;
        case CREATE_ALWAYS:     oflags |= O_CREAT | O_TRUNC; break;
        case OPEN_EXISTING:     break;
        case OPEN_ALWAYS:       oflags |= O_CREAT; break;
        case TRUNCATE_EXISTING: oflags |= O_TRUNC; break;
        default:                oflags |= O_RDONLY; break;
    }
    if (dwFlagsAndAttributes & FILE_FLAG_OPEN_REPARSE_POINT) oflags |= O_NOFOLLOW;
    struct stat st{};
    if ((dwFlagsAndAttributes & FILE_FLAG_BACKUP_SEMANTICS) && ::stat(path.c_str(), &st) == 0 &&
        S_ISDIR(st.st_mode)) {
        oflags = (oflags & ~(O_WRONLY | O_RDWR | O_TRUNC | O_CREAT | O_EXCL)) | O_RDONLY | O_DIRECTORY;
    }
    // Reading a tree means reading files. Opening a named pipe waits for a
    // writer that may never come, and a device may be endless or react to being
    // opened, so only regular files and folders are opened for reading. The
    // check is repeated on the open descriptor because the name can be replaced
    // in between; O_NONBLOCK keeps that case from waiting as well.
    const bool read_only = !want_write && dwCreationDisposition == OPEN_EXISTING;
    if (read_only) {
        struct stat rs{};
        if (::stat(path.c_str(), &rs) == 0 && !S_ISREG(rs.st_mode) && !S_ISDIR(rs.st_mode)) {
            g_last = ERROR_NOT_SUPPORTED;
            return INVALID_HANDLE_VALUE;
        }
        oflags |= O_NONBLOCK;
    }
    const int fd = ::open(path.c_str(), oflags | O_CLOEXEC, 0666);
    if (fd < 0) {
        fail(errno, path);
        return INVALID_HANDLE_VALUE;
    }
    if (read_only) {
        struct stat rs{};
        if (::fstat(fd, &rs) != 0 || (!S_ISREG(rs.st_mode) && !S_ISDIR(rs.st_mode))) {
            ::close(fd);
            g_last = ERROR_NOT_SUPPORTED;
            return INVALID_HANDLE_VALUE;
        }
        ::fcntl(fd, F_SETFL, oflags & ~O_NONBLOCK);
    }
    if (dwFlagsAndAttributes & FILE_FLAG_DELETE_ON_CLOSE) ::unlink(path.c_str());
    return handle_of(fd);
}

BOOL ReadFile(HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead,
              LPDWORD lpNumberOfBytesRead, LPOVERLAPPED lpOverlapped) {
    if (lpOverlapped) { g_last = ERROR_INVALID_PARAMETER; return FALSE; }
    const int fd = fd_of(hFile);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    DWORD total = 0;
    char* dst = (char*)lpBuffer;
    while (total < nNumberOfBytesToRead) {
        const ssize_t r = ::read(fd, dst + total, (size_t)(nNumberOfBytesToRead - total));
        if (r < 0) {
            if (errno == EINTR) continue;
            fail(errno, "");
            if (lpNumberOfBytesRead) *lpNumberOfBytesRead = total;
            return FALSE;
        }
        if (r == 0) break;
        total += (DWORD)r;
    }
    if (lpNumberOfBytesRead) *lpNumberOfBytesRead = total;
    return TRUE;
}

BOOL WriteFile(HANDLE hFile, LPCVOID lpBuffer, DWORD nNumberOfBytesToWrite,
               LPDWORD lpNumberOfBytesWritten, LPOVERLAPPED lpOverlapped) {
    if (lpOverlapped) { g_last = ERROR_INVALID_PARAMETER; return FALSE; }
    const int fd = fd_of(hFile);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    DWORD total = 0;
    const char* src = (const char*)lpBuffer;
    while (total < nNumberOfBytesToWrite) {
        const ssize_t r = ::write(fd, src + total, (size_t)(nNumberOfBytesToWrite - total));
        if (r < 0) {
            if (errno == EINTR) continue;
            fail(errno, "");
            if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = total;
            return FALSE;
        }
        if (r == 0) break;
        total += (DWORD)r;
    }
    if (lpNumberOfBytesWritten) *lpNumberOfBytesWritten = total;
    return TRUE;
}

BOOL CloseHandle(HANDLE hObject) {
    const int fd = fd_of(hObject);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    if (::close(fd) != 0) { fail(errno, ""); return FALSE; }
    return TRUE;
}

BOOL DeleteFileW(LPCWSTR lpFileName) {
    const std::string path = to_posix(lpFileName);
    if (::unlink(path.c_str()) != 0) { fail(errno, path); return FALSE; }
    return TRUE;
}

BOOL CreateDirectoryW(LPCWSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) {
    (void)lpSecurityAttributes;
    const std::string path = to_posix(lpPathName);
    if (::mkdir(path.c_str(), 0777) != 0) { fail(errno, path); return FALSE; }
    return TRUE;
}

BOOL RemoveDirectoryW(LPCWSTR lpPathName) {
    const std::string path = to_posix(lpPathName);
    if (::rmdir(path.c_str()) != 0) { fail(errno, path); return FALSE; }
    return TRUE;
}

BOOL MoveFileExW(LPCWSTR lpExistingFileName, LPCWSTR lpNewFileName, DWORD dwFlags) {
    const std::string src = to_posix(lpExistingFileName);
    const std::string dst = to_posix(lpNewFileName);
    if (!(dwFlags & MOVEFILE_REPLACE_EXISTING)) {
        struct stat st{};
        if (::lstat(dst.c_str(), &st) == 0) { g_last = ERROR_ALREADY_EXISTS; return FALSE; }
    }
    if (::rename(src.c_str(), dst.c_str()) == 0) return TRUE;
    const int e = errno;
    if (e == EXDEV && (dwFlags & MOVEFILE_COPY_ALLOWED)) {
        const int in = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
        if (in < 0) { fail(errno, src); return FALSE; }
        const int out = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (out < 0) { fail(errno, dst); ::close(in); return FALSE; }
        char buf[1 << 16];
        bool ok = true;
        for (;;) {
            const ssize_t r = ::read(in, buf, sizeof buf);
            if (r < 0) { if (errno == EINTR) continue; ok = false; break; }
            if (r == 0) break;
            ssize_t off = 0;
            while (off < r) {
                const ssize_t w = ::write(out, buf + off, (size_t)(r - off));
                if (w < 0) { if (errno == EINTR) continue; ok = false; break; }
                off += w;
            }
            if (!ok) break;
        }
        ::close(in);
        ::close(out);
        if (!ok) { fail(errno, src); return FALSE; }
        ::unlink(src.c_str());
        return TRUE;
    }
    fail(e, src);
    return FALSE;
}

DWORD GetFileAttributesW(LPCWSTR lpFileName) {
    const std::string path = to_posix(lpFileName);
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) { fail(errno, path); return INVALID_FILE_ATTRIBUTES; }
    DWORD a = 0;
    set_attrs(&a, st);
    return a;
}

BOOL GetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId,
                          LPVOID lpFileInformation) {
    if (fInfoLevelId != GetFileExInfoStandard || !lpFileInformation) {
        g_last = ERROR_INVALID_PARAMETER;
        return FALSE;
    }
    const std::string path = to_posix(lpFileName);
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) { fail(errno, path); return FALSE; }
    WIN32_FILE_ATTRIBUTE_DATA* d = (WIN32_FILE_ATTRIBUTE_DATA*)lpFileInformation;
    std::memset(d, 0, sizeof *d);
    set_attrs(&d->dwFileAttributes, st);
    d->ftCreationTime = ft_from_sec((int64_t)st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    d->ftLastAccessTime = ft_from_sec((int64_t)st.st_atim.tv_sec, st.st_atim.tv_nsec);
    d->ftLastWriteTime = ft_from_sec((int64_t)st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    const uint64_t sz = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
    d->nFileSizeHigh = (DWORD)(sz >> 32);
    d->nFileSizeLow = (DWORD)(sz & 0xFFFFFFFFu);
    return TRUE;
}

DWORD GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer,
                       LPWSTR* lpFilePart) {
    if (!lpFileName) { g_last = ERROR_INVALID_PARAMETER; return 0; }
    const std::string norm = normalize_abs(to_posix(lpFileName));
    const std::wstring w = volundex::native_to_wide(norm);
    if (lpFilePart) *lpFilePart = nullptr;
    if (!lpBuffer || nBufferLength == 0) return (DWORD)w.size() + 1;
    if (w.size() + 1 > nBufferLength) return (DWORD)w.size() + 1;
    for (size_t i = 0; i < w.size(); ++i) lpBuffer[i] = w[i];
    lpBuffer[w.size()] = 0;
    if (lpFilePart) {
        size_t cut = w.size();
        while (cut > 1 && lpBuffer[cut - 1] != L'/') --cut;
        *lpFilePart = lpBuffer + cut;
    }
    return (DWORD)w.size();
}

DWORD GetTempPathW(DWORD nBufferLength, LPWSTR lpBuffer) {
    std::string t = getenv_or("TMPDIR", "/tmp");
    if (t.empty() || t.back() != '/') t.push_back('/');
    const std::wstring w = volundex::native_to_wide(t);
    if (!lpBuffer || nBufferLength == 0 || nBufferLength < w.size() + 1) {
        return (DWORD)w.size() + 1;
    }
    for (size_t i = 0; i < w.size(); ++i) lpBuffer[i] = w[i];
    lpBuffer[w.size()] = 0;
    return (DWORD)w.size();
}

DWORD GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize) {
    (void)hModule;
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n < 0) { fail(errno, ""); return 0; }
    buf[n] = 0;
    const std::wstring w = volundex::native_to_wide(buf, (size_t)n);
    if (!lpFilename || nSize == 0) return 0;
    const size_t copy = std::min<size_t>(w.size(), (size_t)nSize - 1);
    for (size_t i = 0; i < copy; ++i) lpFilename[i] = w[i];
    lpFilename[copy] = 0;
    if (copy < w.size()) {
        g_last = ERROR_INSUFFICIENT_BUFFER;
        return nSize;
    }
    return (DWORD)copy;
}

DWORD GetCompressedFileSizeW(LPCWSTR lpFileName, LPDWORD lpFileSizeHigh) {
    const std::string path = to_posix(lpFileName);
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) { fail(errno, path); return 0xFFFFFFFFu; }
    const uint64_t sz = (uint64_t)st.st_size;
    if (lpFileSizeHigh) *lpFileSizeHigh = (DWORD)(sz >> 32);
    return (DWORD)(sz & 0xFFFFFFFFu);
}

BOOL CreateHardLinkW(LPCWSTR lpFileName, LPCWSTR lpExistingFileName,
                     LPSECURITY_ATTRIBUTES lpSecurityAttributes) {
    (void)lpSecurityAttributes;
    const std::string dst = to_posix(lpFileName);
    const std::string src = to_posix(lpExistingFileName);
    if (::link(src.c_str(), dst.c_str()) != 0) { fail(errno, dst); return FALSE; }
    return TRUE;
}

BOOL SetFilePointerEx(HANDLE hFile, LARGE_INTEGER liDistanceToMove, PLARGE_INTEGER lpNewFilePointer,
                      DWORD dwMoveMethod) {
    const int fd = fd_of(hFile);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    int whence = SEEK_SET;
    if (dwMoveMethod == FILE_CURRENT) whence = SEEK_CUR;
    else if (dwMoveMethod == FILE_END) whence = SEEK_END;
    const off_t pos = ::lseek(fd, (off_t)liDistanceToMove.QuadPart, whence);
    if (pos == (off_t)-1) { fail(errno, ""); return FALSE; }
    if (lpNewFilePointer) lpNewFilePointer->QuadPart = (LONGLONG)pos;
    return TRUE;
}

BOOL SetEndOfFile(HANDLE hFile) {
    const int fd = fd_of(hFile);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    const off_t pos = ::lseek(fd, 0, SEEK_CUR);
    if (pos == (off_t)-1) { fail(errno, ""); return FALSE; }
    if (::ftruncate(fd, pos) != 0) { fail(errno, ""); return FALSE; }
    return TRUE;
}

BOOL GetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize) {
    const int fd = fd_of(hFile);
    if (fd < 0 || !lpFileSize) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    struct stat st{};
    if (::fstat(fd, &st) != 0) { fail(errno, ""); return FALSE; }
    lpFileSize->QuadPart = S_ISDIR(st.st_mode) ? 0 : (LONGLONG)st.st_size;
    return TRUE;
}

BOOL GetFileTime(HANDLE hFile, LPFILETIME lpCreationTime, LPFILETIME lpLastAccessTime,
                 LPFILETIME lpLastWriteTime) {
    const int fd = fd_of(hFile);
    if (fd < 0) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    struct stat st{};
    if (::fstat(fd, &st) != 0) { fail(errno, ""); return FALSE; }
    if (lpCreationTime) *lpCreationTime = ft_from_sec((int64_t)st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    if (lpLastAccessTime) *lpLastAccessTime = ft_from_sec((int64_t)st.st_atim.tv_sec, st.st_atim.tv_nsec);
    if (lpLastWriteTime) *lpLastWriteTime = ft_from_sec((int64_t)st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    return TRUE;
}

BOOL GetFileInformationByHandle(HANDLE hFile, LPBY_HANDLE_FILE_INFORMATION lpFileInformation) {
    const int fd = fd_of(hFile);
    if (fd < 0 || !lpFileInformation) { g_last = ERROR_INVALID_HANDLE; return FALSE; }
    struct stat st{};
    if (::fstat(fd, &st) != 0) { fail(errno, ""); return FALSE; }
    std::memset(lpFileInformation, 0, sizeof *lpFileInformation);
    set_attrs(&lpFileInformation->dwFileAttributes, st);
    lpFileInformation->ftCreationTime = ft_from_sec((int64_t)st.st_ctim.tv_sec, st.st_ctim.tv_nsec);
    lpFileInformation->ftLastAccessTime = ft_from_sec((int64_t)st.st_atim.tv_sec, st.st_atim.tv_nsec);
    lpFileInformation->ftLastWriteTime = ft_from_sec((int64_t)st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    lpFileInformation->dwVolumeSerialNumber = (DWORD)st.st_dev;
    const uint64_t sz = S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size;
    lpFileInformation->nFileSizeHigh = (DWORD)(sz >> 32);
    lpFileInformation->nFileSizeLow = (DWORD)(sz & 0xFFFFFFFFu);
    lpFileInformation->nNumberOfLinks = (DWORD)st.st_nlink;
    const uint64_t ino = (uint64_t)st.st_ino;
    lpFileInformation->nFileIndexHigh = (DWORD)(ino >> 32);
    lpFileInformation->nFileIndexLow = (DWORD)(ino & 0xFFFFFFFFu);
    return TRUE;
}

BOOL DeviceIoControl(HANDLE hDevice, DWORD dwIoControlCode, LPVOID lpInBuffer, DWORD nInBufferSize,
                     LPVOID lpOutBuffer, DWORD nOutBufferSize, LPDWORD lpBytesReturned,
                     LPOVERLAPPED lpOverlapped) {
    (void)hDevice; (void)dwIoControlCode; (void)lpInBuffer; (void)nInBufferSize;
    (void)lpOutBuffer; (void)nOutBufferSize; (void)lpOverlapped;
    if (lpBytesReturned) *lpBytesReturned = 0;
    g_last = ERROR_NOT_SUPPORTED;
    return FALSE;
}

// ---------------------------------------------------------------- time
void Sleep(DWORD dwMilliseconds) {
    struct timespec ts;
    ts.tv_sec = (time_t)(dwMilliseconds / 1000);
    ts.tv_nsec = (long)((dwMilliseconds % 1000) * 1000000L);
    while (::nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
}

ULONGLONG GetTickCount64(void) {
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return (ULONGLONG)ts.tv_sec * 1000ull + (ULONGLONG)(ts.tv_nsec / 1000000L);
}

DWORD GetCurrentProcessId(void) { return (DWORD)::getpid(); }

void GetLocalTime(LPSYSTEMTIME lpSystemTime) {
    if (!lpSystemTime) return;
    struct timeval tv{};
    ::gettimeofday(&tv, nullptr);
    struct tm lt{};
    localtime_r(&tv.tv_sec, &lt);
    fill_systemtime(lpSystemTime, lt, (int)(tv.tv_usec / 1000));
}

BOOL FileTimeToSystemTime(const FILETIME* lpFileTime, LPSYSTEMTIME lpSystemTime) {
    if (!lpFileTime || !lpSystemTime) { g_last = ERROR_INVALID_PARAMETER; return FALSE; }
    const time_t sec = (time_t)sec_from_ft(*lpFileTime);
    struct tm gt{};
    gmtime_r(&sec, &gt);
    fill_systemtime(lpSystemTime, gt, 0);
    return TRUE;
}

BOOL FileTimeToLocalFileTime(const FILETIME* lpFileTime, LPFILETIME lpLocalFileTime) {
    if (!lpFileTime || !lpLocalFileTime) { g_last = ERROR_INVALID_PARAMETER; return FALSE; }
    const time_t sec = (time_t)sec_from_ft(*lpFileTime);
    struct tm lt{};
    localtime_r(&sec, &lt);
    lt.tm_isdst = -1;
    const time_t lsec = mktime(&lt);
    const int64_t off = (int64_t)lsec - (int64_t)sec;
    *lpLocalFileTime = ft_from_sec((int64_t)sec + off, 0);
    return TRUE;
}

// ---------------------------------------------------------------- computer name
BOOL GetComputerNameW(LPWSTR lpBuffer, LPDWORD nSize) {
    if (!lpBuffer || !nSize) { g_last = ERROR_INVALID_PARAMETER; return FALSE; }
    std::string host = "localhost";
    FILE* f = ::fopen("/etc/hostname", "rb");
    if (f) {
        char buf[256];
        const size_t n = ::fread(buf, 1, sizeof buf - 1, f);
        ::fclose(f);
        if (n > 0) {
            buf[n] = 0;
            std::string h(buf);
            while (!h.empty() && (h.back() == '\n' || h.back() == '\r' || h.back() == ' ')) h.pop_back();
            if (!h.empty()) host = h;
        }
    }
    const std::wstring w = u82w(host);
    if (*nSize <= w.size()) {
        *nSize = (DWORD)w.size() + 1;
        g_last = ERROR_BUFFER_OVERFLOW;
        return FALSE;
    }
    for (size_t i = 0; i < w.size(); ++i) lpBuffer[i] = w[i];
    lpBuffer[w.size()] = 0;
    *nSize = (DWORD)w.size();
    return TRUE;
}

// ---------------------------------------------------------------- ACL / security stubs
DWORD GetNamedSecurityInfoW(LPCWSTR pObjectName, SE_OBJECT_TYPE_SHIM ObjectType,
                            SECURITY_INFORMATION SecurityInfo, PSID* ppsidOwner,
                            PSID* ppsidGroup, PACL* ppDacl, PACL* ppSacl,
                            PSECURITY_DESCRIPTOR* ppSecurityDescriptor) {
    (void)pObjectName; (void)ObjectType; (void)SecurityInfo;
    if (ppsidOwner) *ppsidOwner = nullptr;
    if (ppsidGroup) *ppsidGroup = nullptr;
    if (ppDacl) *ppDacl = nullptr;
    if (ppSacl) *ppSacl = nullptr;
    if (ppSecurityDescriptor) *ppSecurityDescriptor = nullptr;
    return ERROR_NOT_SUPPORTED;
}

BOOL ConvertSecurityDescriptorToStringSecurityDescriptorW(PSECURITY_DESCRIPTOR SecurityDescriptor,
                                                         DWORD RequestedStringSDRevision,
                                                         SECURITY_INFORMATION SecurityInformation,
                                                         LPWSTR* StringSecurityDescriptor,
                                                         PULONG StringSecurityDescriptorLen) {
    (void)SecurityDescriptor; (void)RequestedStringSDRevision; (void)SecurityInformation;
    if (StringSecurityDescriptor) *StringSecurityDescriptor = nullptr;
    if (StringSecurityDescriptorLen) *StringSecurityDescriptorLen = 0;
    g_last = ERROR_NOT_SUPPORTED;
    return FALSE;
}

BOOL LookupAccountSidW(LPCWSTR lpSystemName, PSID lpSid, LPWSTR lpName, LPDWORD cchName,
                       LPWSTR lpReferencedDomainName, LPDWORD cchReferencedDomainName,
                       SID_NAME_USE* peUse) {
    (void)lpSystemName; (void)lpSid;
    if (lpName && cchName) lpName[0] = 0;
    if (lpReferencedDomainName && cchReferencedDomainName) lpReferencedDomainName[0] = 0;
    if (peUse) *peUse = (SID_NAME_USE)0;
    g_last = ERROR_NOT_SUPPORTED;
    return FALSE;
}

HLOCAL LocalFree(HLOCAL hMem) {
    if (hMem) std::free(hMem);
    return nullptr;
}

// ---------------------------------------------------------------- COM / property store
HRESULT CoInitializeEx(LPVOID pvReserved, DWORD dwCoInit) {
    (void)pvReserved; (void)dwCoInit;
    return (HRESULT)0;
}

void CoUninitialize(void) {}

LPVOID CoTaskMemAlloc(SIZE_T cb) { return std::malloc(cb ? cb : 1); }

void CoTaskMemFree(LPVOID pv) { std::free(pv); }

HRESULT SHGetPropertyStoreFromParsingName(PCWSTR pszPath, void* pbc, GETPROPERTYSTOREFLAGS flags,
                                          REFIID riid, void** ppv) {
    (void)pszPath; (void)pbc; (void)flags; (void)riid;
    if (ppv) *ppv = nullptr;
    return (HRESULT)0x80004001L;  // E_NOTIMPL: no property store on Linux
}

void PropVariantInit(PROPVARIANT* pvar) {
    if (pvar) std::memset(pvar, 0, sizeof *pvar);
}

HRESULT PropVariantClear(PROPVARIANT* pvar) {
    if (!pvar) return (HRESULT)0x80004003L;
    if ((pvar->vt == kVT_LPWSTR || pvar->vt == kVT_BSTR) && pvar->pwszVal) {
        std::free(pvar->pwszVal);
    }
    std::memset(pvar, 0, sizeof *pvar);
    return (HRESULT)0;
}

HRESULT PropVariantToStringAlloc(REFPROPVARIANT propvar, PWSTR* ppszOut) {
    if (!ppszOut) return (HRESULT)0x80004003L;
    *ppszOut = nullptr;
    if (propvar.vt == kVT_LPWSTR || propvar.vt == kVT_BSTR) {
        if (!propvar.pwszVal) return (HRESULT)0x80004005L;
        const size_t n = std::wcslen(propvar.pwszVal) + 1;
        wchar_t* out = (wchar_t*)std::malloc(n * sizeof(wchar_t));
        if (!out) return (HRESULT)0x8007000EL;
        std::wmemcpy(out, propvar.pwszVal, n);
        *ppszOut = out;
        return (HRESULT)0;
    }
    return (HRESULT)0x80070057L;  // E_INVALIDARG
}

// The property set identifiers are declared extern in windows.h. The shim never
// returns an IPropertyStore, so these exist only to satisfy the linker.
extern const IID IID_IPropertyStore = {0x886d8eeb, 0x8cf2, 0x4446,
                                      {0x8d, 0x02, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}};
extern const PROPERTYKEY PKEY_ItemTypeText = {
    {0x28636aa6, 0x953d, 0x11d2, {0xb5, 0xd6, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0xd0}}, 4};
extern const PROPERTYKEY PKEY_Photo_CameraModel = {
    {0xa0e74609, 0xb84d, 0x4f49, {0xb8, 0x60, 0x46, 0x2b, 0xd9, 0x97, 0x1f, 0x98}}, 100};

// ---------------------------------------------------------------- version resources
DWORD GetFileVersionInfoSizeW(LPCWSTR lptstrFilename, LPDWORD lpdwHandle) {
    (void)lptstrFilename;
    if (lpdwHandle) *lpdwHandle = 0;
    return 0;
}

BOOL GetFileVersionInfoW(LPCWSTR lptstrFilename, DWORD dwHandle, DWORD dwLen, LPVOID lpData) {
    (void)lptstrFilename; (void)dwHandle; (void)dwLen; (void)lpData;
    g_last = ERROR_NOT_SUPPORTED;
    return FALSE;
}

BOOL VerQueryValueW(LPCVOID pBlock, LPCWSTR lpSubBlock, LPVOID* lplpBuffer, PUINT puLen) {
    (void)pBlock; (void)lpSubBlock;
    if (lplpBuffer) *lplpBuffer = nullptr;
    if (puLen) *puLen = 0;
    g_last = ERROR_NOT_SUPPORTED;
    return FALSE;
}

// ---------------------------------------------------------------- winsock bookkeeping
int WSAStartup(WORD wVersionRequested, LPWSADATA lpWSAData) {
    if (lpWSAData) {
        std::memset(lpWSAData, 0, sizeof *lpWSAData);
        lpWSAData->wVersion = wVersionRequested ? wVersionRequested : 0x0202;
        lpWSAData->wHighVersion = 0x0202;
        lpWSAData->iMaxSockets = 0;
        lpWSAData->iMaxUdpDg = 0;
    }
    return 0;
}

int WSACleanup(void) { return 0; }

int shim_setsockopt(SOCKET s, int level, int optname, const void* optval, int optlen) {
    if (optname == SO_EXCLUSIVEADDRUSE) return 0;
    if ((optname == SO_RCVTIMEO || optname == SO_SNDTIMEO) && optval && optlen >= 4) {
        DWORD ms = 0;
        std::memcpy(&ms, optval, 4);
        struct timeval tv{};
        tv.tv_sec = (time_t)(ms / 1000);
        tv.tv_usec = (suseconds_t)((ms % 1000) * 1000);
        return ::setsockopt(s, level, optname, &tv, sizeof tv);
    }
    return ::setsockopt(s, level, optname, optval, (socklen_t)optlen);
}

// ---------------------------------------------------------------- MSVC CRT aliases
FILE* _wfopen(const wchar_t* filename, const wchar_t* mode) {
    if (!filename || !mode) return nullptr;
    return ::fopen(to_posix(filename).c_str(), w2u8(mode).c_str());
}

errno_t _wfopen_s(FILE** pFile, const wchar_t* filename, const wchar_t* mode) {
    if (!pFile) return EINVAL;
    *pFile = nullptr;
    FILE* f = _wfopen(filename, mode);
    if (!f) return errno ? errno : ENOENT;
    *pFile = f;
    return 0;
}

int _fseeki64(FILE* stream, long long offset, int whence) {
    return ::fseeko(stream, (off_t)offset, whence);
}

long long _ftelli64(FILE* stream) {
    return (long long)::ftello(stream);
}

unsigned long long _strtoui64(const char* str, char** endptr, int base) {
    return std::strtoull(str, endptr, base);
}

int _putenv(const char* envstring) {
    if (!envstring) return -1;
    const std::string s(envstring);
    const size_t eq = s.find('=');
    if (eq == std::string::npos) return ::unsetenv(s.c_str());
    const std::string name = s.substr(0, eq);
    const std::string value = s.substr(eq + 1);
    if (value.empty()) return ::unsetenv(name.c_str());
    return ::setenv(name.c_str(), value.c_str(), 1);
}

wchar_t* _wgetenv(const wchar_t* varname) {
    if (!varname) return nullptr;
    const char* v = ::getenv(w2u8(varname).c_str());
    if (!v) return nullptr;
    static thread_local std::wstring buf;
    buf = volundex::native_to_wide(v, std::strlen(v));
    return const_cast<wchar_t*>(buf.c_str());
}

errno_t _wputenv_s(const wchar_t* name, const wchar_t* value) {
    if (!name) return EINVAL;
    const std::string n = w2u8(name);
    if (!value || !*value) return ::unsetenv(n.c_str());
    return ::setenv(n.c_str(), volundex::wide_to_native(value).c_str(), 1);
}

int gmtime_s(struct tm* tmDest, const time_t* sourceTime) {
    if (!tmDest || !sourceTime) return EINVAL;
    return ::gmtime_r(sourceTime, tmDest) ? 0 : EINVAL;
}

int localtime_s(struct tm* tmDest, const time_t* sourceTime) {
    if (!tmDest || !sourceTime) return EINVAL;
    return ::localtime_r(sourceTime, tmDest) ? 0 : EINVAL;
}
