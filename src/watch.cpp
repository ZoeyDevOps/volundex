// Volundex - live directory watcher (ReadDirectoryChangesW)
// SPDX-License-Identifier: Apache-2.0
//
// One directory handle, one bounded notification buffer, one overlapped read at
// a time. The loop coalesces notifications into batches (one printed line per
// --interval window), optionally re-measures the changed directories and prints
// the byte delta, and exits through the console control handler so Ctrl+C
// prints a summary instead of killing the process. Every handle is owned by an
// RAII guard; the kernel queue is drained even when the display list is full,
// so a storm costs bounded memory and never a lost handle.
#include "watch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <vector>

namespace volundex {
namespace {

constexpr DWORD kNotifyFilter = FILE_NOTIFY_CHANGE_FILE_NAME |
                                FILE_NOTIFY_CHANGE_DIR_NAME |
                                FILE_NOTIFY_CHANGE_ATTRIBUTES |
                                FILE_NOTIFY_CHANGE_SIZE |
                                FILE_NOTIFY_CHANGE_LAST_WRITE |
                                FILE_NOTIFY_CHANGE_CREATION;

// 64 KiB is the documented maximum for a network handle and is plenty for a
// local batch; the kernel reports overflow (0 bytes) instead of growing.
constexpr size_t kBufferBytes = 64 * 1024;
constexpr size_t kMaxShown = 20000;       // events kept for display per batch
constexpr size_t kMaxDescribe = 6;        // paths printed per batch line
constexpr size_t kMaxRescanDirs = 6;      // distinct directories re-measured
constexpr size_t kMaxRescanEntries = 200000;  // entries per re-measure
constexpr size_t kMaxTrackedDirs = 1024;  // memory bound for rescan history

HANDLE g_cancel_event = nullptr;
std::atomic<bool> g_cancelled{false};

BOOL WINAPI watch_console_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_cancelled.store(true);
            if (g_cancel_event) SetEvent(g_cancel_event);  // async-signal-safe enough
            return TRUE;                                    // keep the process alive
        default:
            return FALSE;
    }
}

struct HandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    HandleGuard() = default;
    explicit HandleGuard(HANDLE v) : h(v) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
    ~HandleGuard() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
    }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

struct ConsoleCtrlGuard {
    bool installed = false;
    ConsoleCtrlGuard() {
        g_cancelled.store(false);
        installed = SetConsoleCtrlHandler(watch_console_handler, TRUE) != FALSE;
    }
    ~ConsoleCtrlGuard() {
        if (installed) SetConsoleCtrlHandler(watch_console_handler, FALSE);
        g_cancel_event = nullptr;
    }
};

std::string win32_text(DWORD err) {
    wchar_t buf[512] = {0};
    DWORD n = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                             buf, 512, nullptr);
    if (!n) return "win32 error " + std::to_string((unsigned long)err);
    std::wstring w(buf, n);
    while (!w.empty() && (w.back() == L'\r' || w.back() == L'\n' || w.back() == L' '))
        w.pop_back();
    return wide_to_utf8(w);
}

// Absolute path with the \\?\ prefix so >MAX_PATH subtrees can be measured.
std::wstring absolute_long_path(const std::wstring& p) {
    wchar_t buf[32768] = {0};
    DWORD n = GetFullPathNameW(p.c_str(), 32768, buf, nullptr);
    if (!n || n >= 32768) return p;
    std::wstring s(buf, n);
    if (s.rfind(L"\\\\?\\", 0) == 0) return s;
    if (s.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + s.substr(2);
    return L"\\\\?\\" + s;
}

// Parent of a displayed path, keeping "C:\" and UNC roots intact.
std::wstring parent_dir(const std::wstring& p) {
    size_t end = p.size();
    while (end > 0 && (p[end - 1] == L'\\' || p[end - 1] == L'/')) --end;
    if (end == 0) return p;
    size_t slash = p.find_last_of(L"\\/", end - 1);
    if (slash == std::wstring::npos) return p;
    if (slash == 2 && p.size() > 1 && p[1] == L':') return p.substr(0, 3);  // "C:\"
    return p.substr(0, slash);
}

struct DirSize {
    uint64_t bytes = 0;
    uint64_t files = 0;
    uint64_t dirs = 0;
    bool truncated = false;
};

// Recursive size of one subtree, iterative and bounded. Reparse points are not
// followed, so a junction loop cannot hang a rescan.
DirSize measure_dir(const std::wstring& long_dir, size_t max_entries) {
    DirSize m;
    std::vector<std::wstring> stack;
    stack.push_back(long_dir);
    size_t seen = 0;
    while (!stack.empty()) {
        if (seen >= max_entries) {
            m.truncated = true;
            break;
        }
        const std::wstring dir = std::move(stack.back());
        stack.pop_back();
        WIN32_FIND_DATAW fd{};
        HANDLE fh = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd,
                                     FindExSearchNameMatch, nullptr,
                                     FIND_FIRST_EX_LARGE_FETCH);
        if (fh == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == 0 ||
                 (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0)))
                continue;
            if (++seen > max_entries) {
                m.truncated = true;
                break;
            }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                ++m.dirs;
                stack.push_back(dir + L"\\" + fd.cFileName);
            } else {
                ++m.files;
                m.bytes += ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    return m;
}

std::string clock_now() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    snprintf(buf, sizeof buf, "%02u:%02u:%02u.%03u", (unsigned)st.wHour,
             (unsigned)st.wMinute, (unsigned)st.wSecond, (unsigned)st.wMilliseconds);
    return buf;
}

// True when `p` is `base` or lies under it, case-insensitively. Used to keep a
// batch from re-measuring a directory inside another one it already measured,
// which would count the same bytes twice.
bool path_within(const std::wstring& p, const std::wstring& base) {
    if (p.size() < base.size()) return false;
    for (size_t i = 0; i < base.size(); ++i)
        if (towlower(p[i]) != towlower(base[i])) return false;
    if (p.size() == base.size()) return true;
    return base.back() == L'\\' || p[base.size()] == L'\\';
}

struct Batch {
    std::vector<WatchEvent> shown;
    uint64_t added = 0, removed = 0, modified = 0, renamed = 0;
    uint64_t extra = 0;   // events beyond kMaxShown, still counted
    bool overflow = false;
    bool malformed = false;

    void note(const WatchEvent& e) {
        switch (e.action) {
            case FILE_ACTION_ADDED: ++added; break;
            case FILE_ACTION_REMOVED: ++removed; break;
            case FILE_ACTION_MODIFIED: ++modified; break;
            case FILE_ACTION_RENAMED_OLD_NAME: ++renamed; break;
            case FILE_ACTION_RENAMED_NEW_NAME: break;  // counted with its partner
            default: break;
        }
        if (shown.size() < kMaxShown)
            shown.push_back(e);
        else
            ++extra;
    }
};

} // namespace

// ---------------------------------------------------------------- pure helpers
bool watch_parse_buffer(const uint8_t* data, size_t bytes, std::vector<WatchEvent>& out) {
    out.clear();
    if (!data) return false;
    size_t off = 0;
    while (off + 12 <= bytes) {
        DWORD next = 0, action = 0, name_len = 0;
        memcpy(&next, data + off, sizeof next);
        memcpy(&action, data + off + 4, sizeof action);
        memcpy(&name_len, data + off + 8, sizeof name_len);
        const size_t base = off + 12;
        if ((name_len & 1u) != 0 || name_len > bytes - base) return false;
        WatchEvent e;
        e.action = action;
        e.name.assign(name_len / 2, L'\0');
        if (name_len) memcpy(e.name.data(), data + base, name_len);
        out.push_back(std::move(e));
        if (next == 0) return true;
        if (next < 12 || next > bytes - off) return false;
        off += next;
    }
    return off == bytes;  // trailing garbage shorter than a header is malformed
}

std::wstring watch_join(const std::wstring& base, const std::wstring& rel) {
    if (base.empty()) return rel;
    if (rel.empty()) return base;
    std::wstring out = base;
    if (out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    out += rel;
    // A root typed as C:/work should still print C:\work\file, so the two
    // separators do not appear in one path.
    for (wchar_t& c : out)
        if (c == L'/') c = L'\\';
    return out;
}

const char* watch_action_name(DWORD action) {
    switch (action) {
        case FILE_ACTION_ADDED: return "added";
        case FILE_ACTION_REMOVED: return "removed";
        case FILE_ACTION_MODIFIED: return "modified";
        case FILE_ACTION_RENAMED_OLD_NAME: return "renamed-old";
        case FILE_ACTION_RENAMED_NEW_NAME: return "renamed-new";
        default: return "unknown";
    }
}

std::string watch_counts(uint64_t added, uint64_t removed, uint64_t modified,
                         uint64_t renamed) {
    char buf[128];
    snprintf(buf, sizeof buf, "+%llu -%llu ~%llu >%llu",
             (unsigned long long)added, (unsigned long long)removed,
             (unsigned long long)modified, (unsigned long long)renamed);
    return buf;
}

std::string watch_delta(int64_t bytes) {
    if (bytes == 0) return "0 B";
    const uint64_t mag = bytes < 0 ? (uint64_t)(-(bytes + 1)) + 1 : (uint64_t)bytes;
    return (bytes < 0 ? "-" : "+") + human_bytes(mag);
}

// One rescan result line. With no prior measurement the byte count is the
// whole subtree, not a change; it is labelled as such instead of being printed
// as a positive delta that reads like growth (final review R-08).
std::string watch_rescan_line(const std::string& path, uint64_t bytes, int64_t delta,
                              bool have_baseline) {
    if (!have_baseline)
        return "    rescan " + path + "  " + human_bytes(bytes) +
               "  no baseline, showing full tree";
    char buf[96];
    snprintf(buf, sizeof buf, "delta %+lld B (%s)", (long long)delta,
             watch_delta(delta).c_str());
    return "    rescan " + path + "  " + human_bytes(bytes) + "  " + buf;
}

std::string watch_describe(const std::vector<WatchEvent>& events, size_t max_paths) {
    std::string out;
    size_t shown = 0, i = 0;
    while (i < events.size()) {
        if (shown == max_paths) {
            out += "; ...";
            break;
        }
        const WatchEvent& e = events[i];
        if (e.action == FILE_ACTION_RENAMED_OLD_NAME && i + 1 < events.size() &&
            events[i + 1].action == FILE_ACTION_RENAMED_NEW_NAME) {
            if (!out.empty()) out += "; ";
            out += wide_to_utf8(e.name) + " -> " + wide_to_utf8(events[i + 1].name) +
                   " (renamed)";
            i += 2;
        } else {
            if (!out.empty()) out += "; ";
            out += wide_to_utf8(e.name) + " (" + watch_action_name(e.action) + ")";
            ++i;
        }
        ++shown;
    }
    return out;
}

// ------------------------------------------------------------------- watching
int watch_run(const WatchOptions& opt) {
    if (opt.path.empty()) {
        fprintf(stderr, "error: watch needs a directory, e.g. volundex watch C:\\Users\n");
        return 1;
    }
    const DWORD attrs = GetFileAttributesW(opt.path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        fprintf(stderr, "error: not a directory: %s\n", wide_to_utf8(opt.path).c_str());
        return 1;
    }

    HandleGuard dir(CreateFileW(absolute_long_path(opt.path).c_str(), FILE_LIST_DIRECTORY,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr));
    if (!dir.valid()) {
        const DWORD err = GetLastError();
        fprintf(stderr, "error: cannot watch %s: %s\n", wide_to_utf8(opt.path).c_str(),
                win32_text(err).c_str());
        return 1;
    }

    HandleGuard change(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    HandleGuard cancel(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!change.valid() || !cancel.valid()) {
        fprintf(stderr, "error: cannot create watcher events: %s\n",
                win32_text(GetLastError()).c_str());
        return 1;
    }
    g_cancel_event = cancel.h;
    ConsoleCtrlGuard ctrl;
    if (!ctrl.installed) {
        fprintf(stderr, "error: cannot install the Ctrl+C handler\n");
        return 1;
    }

    const int interval = std::clamp(opt.interval_ms, 0, 60000);
    if (!opt.quiet) {
        printf("Watching %s (subtree, %d ms batches, rescan %s)\n",
               wide_to_utf8(opt.path).c_str(), interval, opt.rescan ? "on" : "off");
        printf("Ctrl+C stops it and prints a summary.\n");
        fflush(stdout);
    }

    WatchTotals totals;
    std::map<std::wstring, uint64_t> last_size;  // long path -> last measured bytes
    // No seeded baseline: a directory first measured after a change has no
    // prior number, and inventing 0 made the whole tree print as a positive
    // delta (final review R-08). First measurements say "no baseline".
    const auto run_start = std::chrono::steady_clock::now();
    bool fatal = false;
    std::string read_error;

    while (!g_cancelled.load()) {
        if (opt.max_batches > 0 && (long)totals.batches >= opt.max_batches) break;

        Batch batch;
        bool batch_started = false;
        fatal = false;
        read_error.clear();
        auto batch_start = std::chrono::steady_clock::now();

        for (;;) {
            std::vector<uint8_t> buf(kBufferBytes);
            OVERLAPPED ov{};
            ov.hEvent = change.h;
            // Any exit from this iteration while a read may be in flight must
            // cancel AND reap it first: the OVERLAPPED and buffer live on this
            // frame, and a late completion would write into a dead stack slot.
            auto cancel_and_reap = [&]() {
                CancelIoEx(dir.h, &ov);
                DWORD n = 0;
                GetOverlappedResult(dir.h, &ov, &n, TRUE);
            };

            if (!ReadDirectoryChangesW(dir.h, buf.data(), (DWORD)buf.size(), TRUE,
                                       kNotifyFilter, nullptr, &ov, nullptr)) {
                read_error = win32_text(GetLastError());
                fatal = true;
                break;
            }

            DWORD timeout = INFINITE;
            if (batch_started) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - batch_start).count();
                timeout = elapsed >= interval ? 0 : (DWORD)(interval - (int)elapsed);
            }

            HANDLE waits[2] = {change.h, cancel.h};
            const DWORD w = WaitForMultipleObjects(2, waits, FALSE, timeout);
            if (w == WAIT_OBJECT_0) {
                DWORD n = 0;
                if (!GetOverlappedResult(dir.h, &ov, &n, FALSE)) {
                    read_error = win32_text(GetLastError());
                    fatal = true;
                    break;
                }
                if (!batch_started) {
                    batch_started = true;
                    batch_start = std::chrono::steady_clock::now();
                }
                if (n == 0) {
                    batch.overflow = true;  // kernel queue wrapped; changes were lost
                } else {
                    std::vector<WatchEvent> events;
                    if (!watch_parse_buffer(buf.data(), n, events)) batch.malformed = true;
                    for (auto& e : events) {
                        e.name = watch_join(opt.path, e.name);  // display path
                        batch.note(e);
                    }
                }
                if (interval == 0) break;  // flush every notification
                continue;
            }
            if (w == WAIT_OBJECT_0 + 1) {
                cancel_and_reap();  // Ctrl+C
                break;
            }
            if (w == WAIT_TIMEOUT) {
                if (batch_started) {
                    cancel_and_reap();  // batch window closed, read still pending
                    break;
                }
                continue;
            }
            read_error = "waiting for directory changes failed: " +
                         win32_text(GetLastError());
            fatal = true;
            cancel_and_reap();
            break;
        }

        if (batch_started) {
            ++totals.batches;
            totals.added += batch.added;
            totals.removed += batch.removed;
            totals.modified += batch.modified;
            totals.renamed += batch.renamed;
            if (batch.overflow) ++totals.overflows;
            if (batch.malformed) ++totals.malformed;

            std::string line = clock_now() + "  " +
                               watch_counts(batch.added, batch.removed, batch.modified,
                                            batch.renamed);
            if (!batch.shown.empty()) line += "  " + watch_describe(batch.shown, kMaxDescribe);
            if (batch.extra) line += " (+" + std::to_string(batch.extra) + " more)";
            if (batch.overflow) line += "  [queue overflow, changes lost]";
            if (batch.malformed) line += "  [malformed notification buffer]";
            printf("%s\n", line.c_str());

            if (opt.rescan) {
                std::vector<std::wstring> dirs;
                for (const auto& e : batch.shown) {
                    const std::wstring d = parent_dir(e.name);
                    if (std::find(dirs.begin(), dirs.end(), d) == dirs.end() &&
                        dirs.size() < kMaxRescanDirs)
                        dirs.push_back(d);
                }
                // A parent and a child can both appear in one batch; measuring
                // both would count the child's bytes twice. Keep the topmost.
                std::sort(dirs.begin(), dirs.end(),
                          [](const std::wstring& a, const std::wstring& b) {
                              return a.size() < b.size();
                          });
                std::vector<std::wstring> top;
                for (const auto& d : dirs) {
                    bool nested = false;
                    for (const auto& t : top)
                        if (path_within(d, t)) {
                            nested = true;
                            break;
                        }
                    if (!nested) top.push_back(d);
                }
                dirs.swap(top);
                for (const auto& d : dirs) {
                    const std::wstring long_dir = absolute_long_path(d);
                    const DirSize now = measure_dir(long_dir, kMaxRescanEntries);
                    auto it = last_size.find(long_dir);
                    const bool fresh = it == last_size.end();
                    const int64_t delta = fresh ? 0
                                                : (int64_t)now.bytes - (int64_t)it->second;
                    last_size[long_dir] = now.bytes;
                    ++totals.rescans;
                    if (!fresh) totals.rescan_delta += delta;
                    printf("%s\n",
                           watch_rescan_line(wide_to_utf8(d), now.bytes, delta, !fresh).c_str());
                    if (now.truncated) printf("    rescan %s  truncated at %zu entries\n",
                                              wide_to_utf8(d).c_str(), kMaxRescanEntries);
                }
                while (last_size.size() > kMaxTrackedDirs) last_size.erase(last_size.begin());
            }
            fflush(stdout);
        }

        if (fatal) {
            fprintf(stderr, "error: %s\n", read_error.c_str());
            break;
        }
    }

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                                      run_start).count();
    printf("\nStopped after %llu batch(es) in %.1f s: +%llu -%llu ~%llu >%llu, %llu overflow(s), "
           "%llu malformed\n",
           (unsigned long long)totals.batches, secs, (unsigned long long)totals.added,
           (unsigned long long)totals.removed, (unsigned long long)totals.modified,
           (unsigned long long)totals.renamed, (unsigned long long)totals.overflows,
           (unsigned long long)totals.malformed);
    if (opt.rescan)
        printf("Rescans: %llu, sum of deltas %s (%+lld B)\n",
               (unsigned long long)totals.rescans,
               watch_delta(totals.rescan_delta).c_str(), (long long)totals.rescan_delta);
    return fatal ? 1 : 0;
}

// ----------------------------------------------------------------- selftests
bool watch_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // One syntactically valid buffer with four records: added, modified and a
    // rename pair. Built byte-wise so the layout is exactly what the API
    // hands over (NextEntryOffset / Action / FileNameLength / UTF-16 name).
    std::vector<uint8_t> buf;
    auto append_record = [&](DWORD action, const std::wstring& name, bool last) {
        const size_t at = buf.size();
        const DWORD name_bytes = (DWORD)(name.size() * 2);
        const DWORD next = last ? 0 : (DWORD)(12 + name_bytes);
        buf.resize(at + 12 + name_bytes);
        memcpy(buf.data() + at, &next, 4);
        memcpy(buf.data() + at + 4, &action, 4);
        memcpy(buf.data() + at + 8, &name_bytes, 4);
        if (name_bytes) memcpy(buf.data() + at + 12, name.data(), name_bytes);
    };
    append_record(FILE_ACTION_ADDED, L"a.txt", false);
    append_record(FILE_ACTION_MODIFIED, L"b.txt", false);
    append_record(FILE_ACTION_RENAMED_OLD_NAME, L"old.txt", false);
    append_record(FILE_ACTION_RENAMED_NEW_NAME, L"new.txt", true);

    std::vector<WatchEvent> events;
    check("watch/parse-count", watch_parse_buffer(buf.data(), buf.size(), events) &&
                                   events.size() == 4,
          std::to_string(events.size()));
    check("watch/parse-name",
          events.size() == 4 && events[0].name == L"a.txt" &&
              events[3].name == L"new.txt" &&
              events[2].action == FILE_ACTION_RENAMED_OLD_NAME);

    // A truncated record (name length beyond the buffer) is rejected, and so is
    // a next offset pointing outside it.
    {
        std::vector<uint8_t> bad = buf;
        DWORD huge = 4000;
        memcpy(bad.data() + 8, &huge, 4);
        std::vector<WatchEvent> ev;
        check("watch/parse-truncated", !watch_parse_buffer(bad.data(), bad.size(), ev), "");
    }
    {
        std::vector<uint8_t> bad = buf;
        DWORD bad_next = 3;
        memcpy(bad.data(), &bad_next, 4);
        std::vector<WatchEvent> ev;
        check("watch/parse-bad-offset", !watch_parse_buffer(bad.data(), bad.size(), ev), "");
    }
    {
        std::vector<WatchEvent> ev;
        check("watch/parse-empty", !watch_parse_buffer(nullptr, 0, ev) && ev.empty(), "");
    }

    check("watch/action-name", std::string(watch_action_name(FILE_ACTION_ADDED)) == "added" &&
                                   std::string(watch_action_name(0xDEAD)) == "unknown");
    check("watch/counts", watch_counts(2, 1, 3, 1) == "+2 -1 ~3 >1", watch_counts(2, 1, 3, 1));
    check("watch/delta-pos", watch_delta(1536) == "+1.5 KiB", watch_delta(1536));
    check("watch/delta-neg", watch_delta(-800) == "-800 B", watch_delta(-800));
    check("watch/delta-zero", watch_delta(0) == "0 B", watch_delta(0));

    // R-08: first measurement of a directory has no baseline and must say so
    // instead of printing the whole subtree as a positive delta; a later
    // measurement against a stored baseline prints the real delta.
    {
        const std::string fresh = watch_rescan_line("C:\\w", 1024, 0, false);
        check("watch/rescan-no-baseline",
              fresh.find("no baseline, showing full tree") != std::string::npos &&
                  fresh.find("delta") == std::string::npos &&
                  fresh.find("1.0 KiB") != std::string::npos,
              fresh);
        const std::string based = watch_rescan_line("C:\\w", 1047, 23, true);
        check("watch/rescan-delta",
              based.find("delta +23 B (+23 B)") != std::string::npos &&
                  based.find("no baseline") == std::string::npos,
              based);
    }

    check("watch/join", watch_join(L"C:\\root", L"a\\b.txt") == L"C:\\root\\a\\b.txt",
          wide_to_utf8(watch_join(L"C:\\root", L"a\\b.txt")));
    check("watch/join-slash", watch_join(L"C:\\root\\", L"a") == L"C:\\root\\a");
    check("watch/join-root", watch_join(L"C:\\", L"a") == L"C:\\a");
    check("watch/join-mixed", watch_join(L"C:/root", L"a") == L"C:\\root\\a",
          wide_to_utf8(watch_join(L"C:/root", L"a")));

    std::vector<WatchEvent> display;
    display.push_back({FILE_ACTION_ADDED, L"C:\\w\\a.txt"});
    display.push_back({FILE_ACTION_RENAMED_OLD_NAME, L"C:\\w\\old.txt"});
    display.push_back({FILE_ACTION_RENAMED_NEW_NAME, L"C:\\w\\new.txt"});
    const std::string described = watch_describe(display, 8);
    check("watch/describe",
          described.find("a.txt (added)") != std::string::npos &&
              described.find("old.txt -> C:\\w\\new.txt (renamed)") != std::string::npos,
          described);
    check("watch/describe-limit",
          watch_describe(display, 1).find("...") != std::string::npos,
          watch_describe(display, 1));
    return all;
}

} // namespace volundex
