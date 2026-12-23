// Volundex - Linux regression checks and the shared suites
// SPDX-License-Identifier: Apache-2.0
//
// Two parts. First, every self-test suite of the shared sources: they ran on
// Windows only for a while, and the Linux build shipped with a server that died
// when a client left and an audit log that overwrote itself, both of which the
// shared API and audit suites catch. Second, checks for behaviour that only
// exists on Linux. Those run the program itself (/proc/self/exe) with a time
// limit, so a hang is a failed check and not a hung suite.
//
// Everything happens in one scratch directory. HOME, TMPDIR and the data
// directory point into it, so a run cannot touch the user's own history.
#include "selftest_linux.h"

#include "common.h"
#include "native_path.h"
#include "snapshot.h"
#include "zipwrite.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace volundex {

bool api_selftest(std::string&);
bool audit_selftest(std::string&);
bool loglevel_selftest(std::string&);
bool compare_selftest(std::string&);
bool content_selftest(std::string&);
bool pattern_selftest(std::string&);
bool history_selftest(std::string&);
bool metadata_selftest(std::string&);
bool profile_selftest(std::string&);
bool report_selftest(std::string&);
bool snapshot_selftest(std::string&);
bool owner_selftest(std::string&);   // includes the query and duplicate-folder suites
bool xmlio_selftest(std::string&);
bool zip_selftest(std::string&);
bool ziptree_selftest(std::string&);
bool zipwrite_selftest(std::string&);
bool runsettings_selftest(std::string&);
bool eventlog_selftest(std::string&);
bool volumes_selftest(std::string&);

namespace {

namespace fs = std::filesystem;

// Shared checks that need NTFS, a PE file or the Windows property store. They
// are reported as SKIP, by name, so nothing else can hide behind the list.
const std::set<std::string>& windows_only() {
    static const std::set<std::string> names = {
        "column/reparse-target-buffer", "column/meta-acl", "column/meta-version",
        "column/meta-propsys", "column/meta-writers",
    };
    return names;
}

struct Run {
    int rc = -1;            // exit code, 128+N when killed by signal N
    bool timed_out = false;
    std::string out;        // stdout and stderr together
};

pid_t spawn(const std::vector<std::string>& args, int out_fd) {
    const pid_t pid = fork();
    if (pid != 0) return pid;
    dup2(out_fd, 1);
    dup2(out_fd, 2);
    const int null = open("/dev/null", O_RDONLY);
    if (null >= 0) dup2(null, 0);
    signal(SIGPIPE, SIG_DFL);   // whatever the parent does must not help the child
    std::vector<char*> argv;
    static char self[] = "volundex";
    argv.push_back(self);
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execv("/proc/self/exe", argv.data());
    _exit(127);
}

Run run(const std::vector<std::string>& args, int seconds = 20) {
    Run r;
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0) return r;
    const pid_t pid = spawn(args, p[1]);
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return r;
    }
    // A watchdog ends the child at the limit; reading until end of file then
    // always finishes.
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        for (int i = 0; i < seconds * 50 && !done; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!done) {
            r.timed_out = true;
            kill(pid, SIGKILL);
        }
    });
    char buf[8192];
    ssize_t n;
    while ((n = read(p[0], buf, sizeof buf)) > 0 || (n < 0 && errno == EINTR))
        if (n > 0) r.out.append(buf, (size_t)n);
    close(p[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    done = true;
    watchdog.join();
    r.rc = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    return r;
}

bool write_file(const std::string& path, const std::string& bytes) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    return fclose(f) == 0 && ok;
}

std::string read_file(const std::string& path) {
    std::string s;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[8192];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
        fclose(f);
    }
    return s;
}

bool has(const std::string& s, const std::string& what) { return s.find(what) != std::string::npos; }

std::string one_line(std::string s) {
    for (char& c : s)
        if ((unsigned char)c < 0x20) c = ' ';
    return s.size() > 160 ? s.substr(0, 157) + "..." : s;
}

int dial(int port) {
    const int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    timeval tv{10, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (connect(s, (sockaddr*)&a, sizeof a) != 0) {
        close(s);
        return -1;
    }
    return s;
}

std::string http(int port, const std::string& method, const std::string& path,
                 const std::string& body = {}, const std::string& token = "t0ken") {
    const int s = dial(port);
    if (s < 0) return {};
    std::string q = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                    "\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
    if (!token.empty()) q += "Authorization: Bearer " + token + "\r\n";
    if (!body.empty()) q += "Content-Type: application/json\r\n";
    q += "\r\n" + body;
    if (send(s, q.data(), q.size(), MSG_NOSIGNAL) < 0) { /* the read below reports it */ }
    std::string r;
    char buf[8192];
    ssize_t n;
    while ((n = recv(s, buf, sizeof buf, 0)) > 0) r.append(buf, (size_t)n);
    close(s);
    return r;
}

std::string json_text(const std::string& doc, const std::string& key) {
    const std::string k = "\"" + key + "\":\"";
    const size_t a = doc.find(k);
    if (a == std::string::npos) return {};
    const size_t b = doc.find('"', a + k.size());
    return b == std::string::npos ? std::string() : doc.substr(a + k.size(), b - a - k.size());
}

struct Report {
    std::string out;
    bool ok = true;
    void add(const std::string& name, bool cond, const std::string& detail = {}) {
        out += (cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) out += "  (" + one_line(detail) + ")";
        out += "\n";
        if (!cond) ok = false;
    }
    void skip(const std::string& name, const std::string& why) {
        out += "SKIP " + name + "  (" + why + ")\n";
    }
};

void shared_suites(Report& r) {
    bool (*const suites[])(std::string&) = {
        owner_selftest, snapshot_selftest, history_selftest, profile_selftest, compare_selftest,
        metadata_selftest, pattern_selftest, content_selftest, report_selftest, xmlio_selftest, // report_selftest already exercises XLS and XLSX
        zip_selftest, ziptree_selftest, zipwrite_selftest, loglevel_selftest, audit_selftest,
        runsettings_selftest, eventlog_selftest, volumes_selftest, api_selftest,
    };
    for (auto suite : suites) {
        std::string text;
        const bool ok = suite(text);
        size_t failed = 0, i = 0;
        while (i < text.size()) {
            size_t e = text.find('\n', i);
            if (e == std::string::npos) e = text.size();
            std::string line = text.substr(i, e - i);
            i = e + 1;
            if (line.rfind("FAIL ", 0) == 0) {
                const std::string name = line.substr(5, line.find(' ', 5) - 5);
                if (windows_only().count(name)) {
                    r.skip(name, "Windows only");
                    ++failed;
                    continue;
                }
                r.ok = false;
                ++failed;
            }
            r.out += line + "\n";
        }
        // A suite that fails without naming a check must not pass unseen.
        if (!ok && failed == 0) r.add("shared/unnamed-failure", false);
    }
}

// ------------------------------------------------------------------- names
void name_checks(Report& r, const std::string& base) {
    bool round = true;
    for (int b = 1; b < 256; ++b) {
        const std::string s = std::string("a") + (char)b + "z" + (char)b;
        if (b != '/') round = round && wide_to_native(native_to_wide(s)) == s;
    }
    const std::string mixed = "h\xC3\xA9 \xFF\xFE \xF4\x8F\xBC\x80 \xC0\xAF \xED\xA0\x80 \xF0\x9F\x8E\x89";
    round = round && wide_to_native(native_to_wide(mixed)) == mixed &&
            utf8_to_native(native_to_utf8(mixed)) == mixed;
    r.add("linux/name-bytes-round-trip", round);
    r.add("linux/name-stays-distinct", native_to_wide("\xFF") != native_to_wide("\xFE") &&
                                           native_to_wide("\xFF") != native_to_wide("\xF4\x8F\xBD\xBF"));
    r.add("linux/name-valid-utf8-untouched",
          native_to_wide("\xC3\xA9\xE6\xBC\xA2") == std::wstring(L"\u00e9\u6f22"));

    // A backslash is part of a name. Read as a separator it made "x\y" (unique)
    // look like a copy of z, and "..\out" read a file outside the folder.
    const std::string d = base + "/names";
    fs::create_directories(d + "/in/x");
    const std::string A(4096, 'A'), B(4096, 'B'), C(4096, 'C'), D(4096, 'D');
    write_file(d + "/in/x\\y", A);
    write_file(d + "/in/x/y", B);
    write_file(d + "/in/z", B);
    write_file(d + "/out.bin", C);
    write_file(d + "/in/..\\out.bin", D);
    write_file(d + "/in/copy-of-out", C);
    Run q = run({"dupes", d + "/in", "--min-size", "1", "--json=-"});
    const std::string groups = q.out.substr(std::min(q.out.size(), q.out.find("\"groups\"")));
    r.add("linux/backslash-name-no-false-duplicate",
          q.rc == 0 && has(groups, "/in/x/y\"") && has(groups, "/in/z\"") && !has(groups, "x\\\\y"), q.out);
    r.add("linux/backslash-name-stays-in-folder", q.rc == 0 && !has(groups, "out"), q.out);

    const std::string u = base + "/bytes";
    fs::create_directories(u);
    for (const char* n : {"\xFF" "1", "\xFE" "2", "plain", "new\nline"}) write_file(u + "/" + n, A);
    q = run({"dupes", u, "--min-size", "1", "--quiet"});
    r.add("linux/invalid-utf8-names-compared",
          q.rc == 0 && has(q.out, " x 4 ") && has(q.out, u + "/\xFF" "1\n"), q.out);
    q = run({"scan", u, "--quiet", "--json", base + "/u.json"});
    const std::string js = read_file(base + "/u.json");
    bool valid = !js.empty();
    for (size_t i = 0; i < js.size() && valid;) {
        uint32_t cp = 0;
        const size_t n = utf8_decode_one(js.data(), js.size(), i, cp);
        valid = n != 0;
        i += n;
    }
    r.add("linux/report-is-valid-utf8", q.rc == 0 && valid);
    q = run({"top", d + "/in", "--quiet"});
    r.add("linux/paths-use-slash", q.rc == 0 && has(q.out, d + "/in/x/y\n") && has(q.out, d + "/in/x\\y\n"),
          q.out);
}

// ------------------------------------------------------- case, pipes, mounts
// Distinct names on a POSIX file system can collapse when converted to UTF-16,
// normalized or treated as Windows paths. Verify identity and size both before
// and after the on-disk snapshot boundary, independent of enumeration order.
void snapshot_names(Report& r, const std::string& base) {
    const std::string dir = base + "/snapshot-names", snap = base + "/names.volundex";
    const struct { const char* id; std::string name; } cases[] = {
        {"case-upper", "File"}, {"case-lower", "file"}, {"dot", "file."},
        {"space", "file "}, {"colon", "file:stream"}, {"backslash", "a\\b"},
        {"tab", "a\tb"}, {"newline", "a\nb"}, {"quote", "a\"b"},
        {"composed", "\xc3\xa9"}, {"decomposed", "e\xcc\x81"},
        {"supplementary", "\xf0\x9f\x8e\x89"}, {"hidden", ".local"},
        {"name-max", std::string(255, 'x')}
    };
    fs::create_directories(dir);
    size_t size = 0;
    for (const auto& test : cases) write_file(dir + "/" + test.name, std::string(++size, 'x'));
    ScanOptions opts;
    opts.path = native_to_wide(dir);
    Tree live, loaded;
    ScanStats stats;
    std::string error;
    const bool scanned = scan_walk(opts, live, stats, error, nullptr);
    const bool saved = scanned && snapshot_save(live, snap, error) && snapshot_load(snap, loaded, error);
    size = 0;
    for (const auto& test : cases) {
        ++size;
        auto found = [&](const Tree& tree) {
            for (uint32_t i = 1; i < tree.nodes.size(); ++i)
                if (tree.nodes[i].size == size && wide_to_native(tree.name_of(i)) == test.name)
                    return true;
            return false;
        };
        r.add(std::string("linux/walk-name-") + test.id, scanned && found(live), error);
        r.add(std::string("linux/snapshot-name-") + test.id, saved && found(loaded), error);
    }
}

void tree_checks(Report& r, const std::string& base) {
    const std::string d = base + "/case";
    fs::create_directories(d + "/Data");
    fs::create_directories(d + "/data");
    write_file(d + "/Data/f", std::string(1000, 'x'));
    write_file(d + "/data/f", std::string(5000, 'x'));
    run({"snapshot", d, "--out", base + "/c1.volundex", "--quiet"});
    write_file(d + "/data/f", std::string(90000, 'x'));
    run({"snapshot", d, "--out", base + "/c2.volundex", "--quiet"});
    Tree a, b;
    std::string err;
    const bool loaded = snapshot_load(base + "/c1.volundex", a, err) && snapshot_load(base + "/c2.volundex", b, err);
    const std::vector<DiffEntry> diff = loaded ? snapshot_diff(a, b, 10) : std::vector<DiffEntry>();
    r.add("linux/diff-case-sensitive",
          diff.size() == 2 && diff[1].path == d + "/data/f" && diff[0].path == d + "/data" && diff[0].from == 5000 && diff[0].to == 90000 &&
              std::string(diff[0].kind) == "grew",
          diff.empty() ? err : diff[0].path + " " + diff[0].kind);
    r.add("linux/diff-with-itself-is-empty", loaded && snapshot_diff(b, b, 10).empty());

    // Two folders in one scan: files are opened by their real path, and a
    // folder shows its own date.
    fs::create_directories(d + "/two");
    fs::create_directories(d + "/one/empty");
    write_file(d + "/two/n.txt", "a needle in the second folder");
    write_file(d + "/one/a.txt", "abc");
    const timespec old[2] = {{1000000000, 0}, {1000000000, 0}};
    utimensat(AT_FDCWD, (d + "/one/empty").c_str(), old, 0);
    utimensat(AT_FDCWD, (d + "/one").c_str(), old, 0);
    // Columns come in one fixed order, whatever the order asked for: date, path, hash.
    run({"scan", d + "/one", d + "/two", "--csv", base + "/multi.csv", "--columns", "path,md5,mtime", "--no-history"});
    const std::string csv = read_file(base + "/multi.csv");
    r.add("linux/multi-hash", has(csv, d + "/one/a.txt,900150983cd24fb0d6963f7d28e17f72"), one_line(csv));
    auto own = [&](const std::string& p) {
        const size_t at = csv.find("," + p + ",");
        const size_t bol = at == std::string::npos ? at : csv.rfind('\n', at) + 1;
        return bol != std::string::npos && csv.compare(bol, 10, "2001-09-09") == 0;
    };
    r.add("linux/folder-own-date", own(d + "/one") && own(d + "/one/empty"), one_line(csv));
    const auto hit = run({"find", d + "/one", d + "/two", "--query", "content~needle"});
    r.add("linux/multi-content-search", has(hit.out, d + "/two/n.txt"), one_line(hit.out));
    fs::remove_all(d + "/one");
    fs::remove_all(d + "/two");

    ScanOptions o;
    o.path = native_to_wide(d);
    o.excludes = {"DATA"};
    Tree t;
    ScanStats st;
    r.add("linux/exclude-case-sensitive", scan_walk(o, t, st, err, nullptr) && st.files == 2 && st.filtered == 0,
          std::to_string(st.files.load()) + " files");
    o.excludes = {"data"};
    Tree t2;
    ScanStats st2;
    r.add("linux/exclude-exact-name", scan_walk(o, t2, st2, err, nullptr) && st2.files == 1 && st2.filtered == 1,
          std::to_string(st2.files.load()) + " files");

    // Opening a named pipe waits for a writer. These two commands waited forever.
    const std::string p = base + "/pipes";
    for (const char* s : {"one", "two"}) {
        fs::create_directories(p + "/" + s);
        mkfifo((p + "/" + s + "/pipe").c_str(), 0600);
        write_file(p + "/" + s + "/f.txt", "same");
    }
    Run q = run({"unique", p}, 10);
    r.add("linux/unique-does-not-wait-on-pipe", !q.timed_out && q.rc == 0, q.out);
    q = run({"dupes", p, "--folders"}, 10);
    r.add("linux/folder-dupes-do-not-wait-on-pipe", !q.timed_out && q.rc == 0, q.out);
    q = run({"dupes", p, "--min-size", "0"}, 10);
    r.add("linux/dupes-do-not-wait-on-pipe", !q.timed_out && q.rc == 0, q.out);

    const std::string n = base + "/samename";
    for (const char* s : {"one/README", "two/readme"}) {
        fs::create_directories(fs::path(n + "/" + s).parent_path());
        write_file(n + "/" + s, std::string(4096, 'r'));
    }
    q = run({"dupes", n, "--folders"}, 10);
    r.add("linux/folder-dupes-case-sensitive", q.rc == 0 && has(q.out, "no duplicate folders"), q.out);

    const std::string l = base + "/links";
    fs::create_directories(l);
    write_file(l + "/file", std::string(8192, 'q'));
    if (symlink("file", (l + "/link").c_str()) != 0) { /* the check below fails */ }
    ScanOptions lo;
    lo.path = native_to_wide(l);
    Tree lt;
    ScanStats ls;
    bool link_seen = false, link_sparse = false;
    if (scan_walk(lo, lt, ls, err, nullptr))
        for (uint32_t i = 1; i < lt.nodes.size(); ++i)
            if (lt.name_of(i) == L"link") {
                link_seen = true;
                link_sparse = (lt.nodes[i].flags & NF_SPARSE) != 0;
            }
    r.add("linux/symlink-is-not-sparse", link_seen && !link_sparse);

    struct statfs sf;
    if (statfs("/proc", &sf) == 0 && (unsigned long)sf.f_type == PROC_SUPER_MAGIC) {
        ScanOptions ro;
        ro.path = L"/";
        ro.max_depth = 2;
        Tree rt;
        ScanStats rs;
        const bool scanned = scan_walk(ro, rt, rs, err, nullptr);
        bool listed = false;
        uint64_t below = 0;
        for (uint32_t i = 1; i < rt.nodes.size(); ++i) {
            if (rt.path_of(i) == "/proc") listed = true;
            if (rt.path_of(i).rfind("/proc/", 0) == 0) ++below;
        }
        const bool noted = std::count(rs.kernel_mounts.begin(), rs.kernel_mounts.end(), "/proc (proc)") == 1;
        r.add("linux/proc-not-counted", scanned && listed && below == 0 && noted,
              std::to_string(below) + " entries below /proc");
        std::vector<std::string> warn;
        linux_kernel_mount_note(rs, warn);
        r.add("linux/proc-is-reported", warn.size() == 1 && has(warn[0], "/proc (proc)"),
              warn.empty() ? "" : warn[0]);
    } else {
        r.skip("linux/proc-not-counted", "no /proc here");
    }
}

// ---------------------------------------------------------------- commands
void command_checks(Report& r, const std::string& base) {
    const std::string d = base + "/cmd";
    fs::create_directories(d + "/keep");
    fs::create_directories(d + "/skip");
    write_file(d + "/keep/a.txt", std::string(3000, 'a'));
    write_file(d + "/skip/b.log", std::string(7000, 'b'));

    // Every report asked for is written, and looks like its format.
    const struct { const char* flag; const char* head; } formats[] = {
        {"csv", "path,type,size"}, {"html", "<!doctype html>"}, {"pdf", "%PDF-"},
        {"xlsx", "PK\x03\x04"},    {"xml", "<?xml"},            {"text", "Path"},
        {"json", "{\"product\""},
    };
    std::vector<std::string> args = {"scan", d, "--quiet"};
    for (const auto& f : formats) {
        args.push_back(std::string("--") + f.flag);
        args.push_back(base + "/r." + f.flag);
    }
    Run q = run(args);
    for (const auto& f : formats)
        r.add(std::string("linux/scan-writes-") + f.flag,
              q.rc == 0 && read_file(base + "/r." + f.flag).rfind(f.head, 0) == 0, q.out);
    q = run({"scan", d, "--quiet", "--format", "csv", "--out", base + "/f.csv"});
    r.add("linux/scan-format-out", q.rc == 0 && has(read_file(base + "/f.csv"), d + "/keep/a.txt,file,3000"), q.out);
    q = run({"scan", d, "--csv"});
    r.add("linux/scan-csv-needs-a-file", q.rc == 2 && has(q.out, "needs an output path"), q.out);
    q = run({"scan", d, "--quiet", "--fail-over", "1K"});
    r.add("linux/scan-fail-over", q.rc == 2 && has(q.out, "threshold exceeded"), q.out);
    q = run({"dupes", d, "--json", "-"});
    r.add("linux/dash-means-stdout", q.rc == 0 && q.out.rfind("{", 0) == 0, q.out);

    // An option the command does not act on is an error, never a no-op.
    const std::vector<std::vector<std::string>> refused = {
        {"scan", d, "--only-owner", "root"}, {"diff", "a", "b", "--csv", "x"}, {"history", "--json"},
        {"serve", "--read-only"},            {"export", "x", "--threads", "2"}, {"scan", d, "--paths-file", "x"},
        {"scan", d, "--usn"},                {"scan", d, "--columns", "name"},  {"scan", d, "--priority", "highest"},
    };
    std::string accepted;
    for (const auto& c : refused) {
        q = run(c, 5);
        if (q.rc != 2 || !has(q.out, "error:")) accepted += " [" + c[0] + " " + c.back() + " rc=" + std::to_string(q.rc) + "]";
    }
    r.add("linux/ignored-options-are-errors", accepted.empty(), accepted);

    // Profile, settings file and the saved settings all reach the scan.
    const std::string prof = base + "/p.json";
    write_file(prof, "{\"targets\": [\"" + d + "\"], \"exclude\": [\"skip\"], \"priority\": \"idle\",\n"
                     " \"export\": {\"format\": \"csv\", \"out\": \"" + base + "/p.csv\"}}\n");
    q = run({"scan", "--profile", prof, "--quiet"});
    const std::string pcsv = read_file(base + "/p.csv");
    r.add("linux/profile-drives-the-scan", q.rc == 0 && has(pcsv, "a.txt") && !has(pcsv, "b.log"), q.out + pcsv);
    write_file(base + "/s.json", "{\"version\": 1, \"exclude\": [\"keep\"]}\n");
    q = run({"scan", d, "--settings", base + "/s.json", "--json=-"});
    r.add("linux/settings-file-applies", q.rc == 0 && has(q.out, "b.log") && !has(q.out, "a.txt"), q.out);
    q = run({"settings", "import", base + "/s.json", "--apply"});
    const Run q2 = run({"scan", d, "--json=-"});
    run({"settings", "reset"});
    const Run q3 = run({"scan", d, "--json=-"});
    r.add("linux/saved-settings-apply",
          q.rc == 0 && has(q2.out, "b.log") && !has(q2.out, "a.txt") && has(q3.out, "a.txt"), q.out + q2.out);
    write_file(base + "/owner.json", "{\"version\": 1, \"only-owner\": \"root\"}\n");
    q = run({"scan", d, "--settings", base + "/owner.json"});
    r.add("linux/unsupported-setting-refused", q.rc == 2 && has(q.out, "not supported on Linux"), q.out);
    q = run({"profile", "init", "--out", base + "/init.json"});
    r.add("linux/sample-profile-has-linux-paths",
          q.rc == 0 && run({"profile", "check", base + "/init.json"}).rc == 0 &&
              has(read_file(base + "/init.json"), "\"/home\"") && !has(read_file(base + "/init.json"), "C:"));

    if (geteuid() == 0) {   // the policy file can be redirected by root only
        const std::string pol = base + "/policy.json";
        write_file(pol, "{\"exclude\": [\"skip\"]}\n");
        setenv("VOLUNDEX_POLICY_FILE", pol.c_str(), 1);
        q = run({"scan", d, "--json=-"});
        r.add("linux/policy-applies", q.rc == 0 && has(q.out, "a.txt") && !has(q.out, "b.log"), q.out);
        q = run({"scan", d, "--exclude", "keep"});
        r.add("linux/policy-cannot-be-overridden", q.rc == 2 && has(q.out, "policy key 'exclude'"), q.out);
        unsetenv("VOLUNDEX_POLICY_FILE");
    } else {
        r.skip("linux/policy-applies", "needs root");
    }
    q = run({"serve", "--port", "0", "--bind", "0.0.0.0", "--token", "t0ken"}, 5);
    r.add("linux/serve-network-bind-needs-policy", q.rc == 2 && has(q.out, "allow-bind"), q.out);
}

// ------------------------------------------------------------------ server
void server_checks(Report& r, const std::string& base) {
    const std::string cwd = base + "/cwd", data = base + "/srv/data";
    fs::create_directories(cwd);
    const std::string log = base + "/serve.log";
    const int fd = open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (chdir(cwd.c_str()) != 0) { /* the litter check below still holds */ }
    unsetenv("VOLUNDEX_DATA_DIR");
    const pid_t pid = spawn({"serve", "--port", "0", "--token", "t0ken", "--data-dir", data}, fd);
    close(fd);
    int port = 0;
    for (int i = 0; i < 500 && port == 0; ++i) {
        const std::string s = read_file(log);
        const size_t at = s.find("http://127.0.0.1:");
        if (at != std::string::npos && s.find('/', at + 17) != std::string::npos) port = atoi(s.c_str() + at + 17);
        else std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    auto alive = [&] { return has(http(port, "GET", "/healthz", "", ""), "HTTP/1.1 200"); };
    r.add("linux/serve-starts", port != 0 && alive(), read_file(log));

    {   // a document whose properties the API can read
        ZipWrite zw;
        std::string zerr;
        const bool made_doc =
            zip_write_create(base + "/cmd/r.docx", zw, zerr) &&
            zip_add_bytes(zw, "<cp:coreProperties><dc:title>Falcon Budget</dc:title></cp:coreProperties>",
                          "docProps/core.xml", zerr) &&
            zip_write_finish(zw, zerr);
        r.add("linux/sample-document", made_doc, zerr);
    }
    const std::string meta = http(port, "GET", "/api/v1/meta");
    r.add("linux/meta-names-the-platform", has(meta, "\"os\":\"linux\"") && has(meta, "\"mft\":false"), meta);
    const std::string made = http(port, "POST", "/api/v1/scans", "{\"path\":\"" + base + "/cmd\"}");
    const std::string id = json_text(made, "id");
    std::string state;
    for (int i = 0; i < 500 && !id.empty(); ++i) {
        state = http(port, "GET", "/api/v1/scans/" + id);
        if (has(state, "\"state\":\"done\"") || has(state, "\"state\":\"error\"")) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    r.add("linux/api-scan", has(state, "\"state\":\"done\""), made + state);
    // The routes that open files check each path against the scan root first.
    r.add("linux/api-grep-finds-text",
          has(http(port, "GET", "/api/v1/scans/" + id + "/grep?q=aaaa"), base + "/cmd/keep/a.txt\""));
    r.add("linux/api-content-finds-text",
          has(http(port, "GET", "/api/v1/scans/" + id + "/content?q=aaaa"), base + "/cmd/keep/a.txt\""));
    const std::string props = http(port, "GET", "/api/v1/scans/" + id + "/meta");
    r.add("linux/api-properties-read-files", has(props, "Falcon Budget") && has(props, "/cmd/r.docx\""), props);
    const std::string saved = http(port, "POST", "/api/v1/scans/" + id + "/snapshot", "{}");
    r.add("linux/api-snapshot-saved", has(saved, "HTTP/1.1 201") && has(saved, data + "/snapshots/"), saved);
    r.add("linux/api-snapshot-listed", has(http(port, "GET", "/api/v1/snapshots"), ".volundex\""));
    r.add("linux/api-history-filled", has(http(port, "GET", "/api/v1/history"), base + "/cmd\""));
    r.add("linux/api-owner-filter-refused",
          has(http(port, "POST", "/api/v1/scans", "{\"path\":\"" + base + "/cmd\",\"only_owner\":\"root\"}"),
              "HTTP/1.1 400"));
    // Deleting is for Windows. Here every way to it says no, and nothing goes.
    std::string no;
    for (const char* path : {"/api/v1/admin/mode", "/api/v1/delete/preview", "/api/v1/delete"}) {
        const std::string got = http(port, "POST", path, "{\"enable\":true,\"scan\":\"" + id + "\",\"nodes\":[1],\"mode\":\"permanent\"}");
        if (!has(got, "HTTP/1.1 403") || !has(got, "\"code\":\"admin-mode-unsupported\"")) no += path + (" " + got);
    }
    r.add("linux/delete-refused", has(meta, "\"available\":false,\"reason\":\"admin-mode-unsupported\"") && no.empty() &&
          fs::exists(base + "/cmd/keep/a.txt"), no);
    const std::string audit = read_file(data + "/audit.log");
    r.add("linux/audit-log-keeps-every-event",
          has(audit, "scan.start") && has(audit, "snapshot.write") && std::count(audit.begin(), audit.end(), '\n') >= 2,
          audit);

    // A client that asks and leaves. The second answer met a closed connection
    // and SIGPIPE ended the server, without any token.
    bool survived = true;
    for (int n = 0; n < 5 && survived; ++n) {
        const int s = dial(port);
        std::string q;
        for (int k = 0; k < 20; ++k)
            q += "GET /app.js HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) + "\r\n\r\n";
        if (s >= 0) {
            if (send(s, q.data(), q.size(), MSG_NOSIGNAL) < 0) { /* the server closed first */ }
            close(s);
        }
        for (int k = 0; k < 10 && survived; ++k) {
            survived = alive();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    r.add("linux/serve-survives-a-leaving-client", survived && kill(pid, 0) == 0);

    struct stat sb;
    r.add("linux/data-directory-is-private", stat(data.c_str(), &sb) == 0 && (sb.st_mode & 077) == 0);
    std::string litter;
    for (const std::string& dir : {cwd, base + "/srv"})
        for (const auto& e : fs::directory_iterator(dir))
            if (e.path() != data) litter += " " + e.path().string();
    r.add("linux/serve-leaves-no-files-behind", litter.empty(), litter);

    kill(pid, SIGTERM);
    int st = 0;
    waitpid(pid, &st, 0);
    r.add("linux/serve-stops-on-sigterm", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);
    if (chdir("/") != 0) { /* leave the scratch directory before it is removed */ }
}

} // namespace

bool linux_regression_selftest(std::string& out) {
    Report r;
    char tmpl[] = "/tmp/volundex-selftest-XXXXXX";
    const char* made = mkdtemp(tmpl);
    if (!made) {
        r.add("linux/scratch", false, strerror(errno));
        out += r.out;
        return false;
    }
    const std::string base = made;
    for (const char* v : {"XDG_DATA_HOME", "XDG_CONFIG_HOME", "VOLUNDEX_DATA_DIR", "VOLUNDEX_AUDIT_LOG",
                          "VOLUNDEX_NO_HISTORY", "VOLUNDEX_POLICY_FILE", "LOCALAPPDATA"})
        unsetenv(v);
    fs::create_directories(base + "/home");
    fs::create_directories(base + "/tmp");
    setenv("HOME", (base + "/home").c_str(), 1);
    setenv("TMPDIR", (base + "/tmp").c_str(), 1);

    shared_suites(r);
    name_checks(r, base);
    snapshot_names(r, base);
    tree_checks(r, base);
    command_checks(r, base);
    server_checks(r, base);

    std::error_code ec;
    fs::remove_all(base, ec);
    r.add("linux/scratch-removed", !fs::exists(base));
    out += r.out;
    return r.ok;
}

} // namespace volundex
