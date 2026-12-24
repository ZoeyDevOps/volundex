// Volundex - checks of the delete engine
// SPDX-License-Identifier: Apache-2.0
//
// The rules are checked on made-up paths. What touches a disk happens in a
// folder of its own in %TEMP%, and the engine itself is told to refuse anything
// outside it. The real Recycle Bin is never used here: a stand-in takes its place.
#include "delete.h"
#include "cli.h"
#include "api_delete.h"
#include "jsonread.h"

#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>

#include <algorithm>

namespace volundex::del {
namespace {

std::wstring temp_folder() {
    wchar_t t[MAX_PATH] = {0}, l[MAX_PATH * 2] = {0};
    if (!GetTempPathW(MAX_PATH, t) || !GetLongPathNameW(t, l, MAX_PATH * 2)) return {};
    std::wstring s(l);
    while (s.size() > 3 && s.back() == L'\\') s.pop_back();
    return s;
}
std::wstring ex(const std::wstring& p) { return L"\\\\?\\" + p; }
bool there(const std::wstring& p) { return GetFileAttributesW(ex(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

void clear_out(const std::wstring& dir) {
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((ex(dir) + L"\\*").c_str(), &f);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = f.cFileName;
            if (n == L"." || n == L"..") continue;
            const std::wstring p = dir + L"\\" + n;
            if (f.dwFileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_HIDDEN))
                SetFileAttributesW(ex(p).c_str(), FILE_ATTRIBUTE_NORMAL);
            if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW(ex(p).c_str());
            else if (f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) RemoveDirectoryW(ex(p).c_str());
            else clear_out(p);
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    RemoveDirectoryW(ex(dir).c_str());
}

bool set_acl(const std::wstring& p, const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) return false;
    const bool ok = SetFileSecurityW(p.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd) != 0;
    LocalFree(sd);
    return ok;
}

bool make_junction(const std::wstring& at, const std::wstring& target) {
    if (!CreateDirectoryW(at.c_str(), nullptr)) return false;
    HANDLE h = CreateFileW(at.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const std::wstring sub = L"\\??\\" + target;
    const USHORT sb = (USHORT)(sub.size() * 2), pb = (USHORT)(target.size() * 2);
    std::vector<char> b(16 + sb + 2 + pb + 2, 0);
    *(DWORD*)&b[0] = IO_REPARSE_TAG_MOUNT_POINT;
    *(USHORT*)&b[4] = (USHORT)(b.size() - 8);
    *(USHORT*)&b[10] = sb;
    *(USHORT*)&b[12] = (USHORT)(sb + 2);
    *(USHORT*)&b[14] = pb;
    memcpy(&b[16], sub.data(), sb);
    memcpy(&b[16 + sb + 2], target.data(), pb);
    DWORD n = 0;
    const bool ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, b.data(), (DWORD)b.size(), nullptr, 0, &n, nullptr) != 0;
    CloseHandle(h);
    return ok;
}

// A folder of our own with a scan of it.
struct Place {
    std::wstring dir;
    Tree tree;
    ScanStats st;
    ScanView view;
    Roots roots;
    Limits limits;
    ShellOps shell;
    std::vector<std::wstring> binned;
    std::string move_code;                 // what the stand-in Recycle Bin answers
    BinInfo bin{"", 0, 1ull << 40};

    explicit Place(const wchar_t* name) {
        dir = temp_folder() + L"\\volundex-delete-" + std::to_wstring(GetCurrentProcessId()) + L"-" + name;
        if (delete_fixture_path_ok(dir)) {
            clear_out(dir);
            CreateDirectoryW(dir.c_str(), nullptr);
        }
        limits.only_under = dir;
        roots.never = {L"C:\\Windows"};
        shell.bin = [this](const std::wstring&) { return bin; };
        shell.move = [this](const std::wstring& p, const std::function<bool()>& same, const std::atomic<bool>&) {
            if (!same()) return MoveOutcome{"changed-since-preview", {}};
            if (!move_code.empty()) return MoveOutcome{move_code, {}};
            const std::wstring to = dir + L"-bin";
            CreateDirectoryW(to.c_str(), nullptr);
            if (!MoveFileW(p.c_str(), (to + L"\\" + std::to_wstring(binned.size())).c_str()))
                return MoveOutcome{"recycle-refused-by-shell", {}};
            binned.push_back(p);
            return MoveOutcome{};
        };
        shell.holds = [this](const std::wstring& at) { return path_inside(at, dir + L"-bin"); };
    }
    ~Place() {
        for (const std::wstring& d : {dir, dir + L"-bin"})
            if (delete_fixture_path_ok(d)) clear_out(d);
    }
    std::wstring at(const std::wstring& rel) const { return dir + L"\\" + rel; }
    void folder(const std::wstring& rel) const { CreateDirectoryW(ex(at(rel)).c_str(), nullptr); }
    void file(const std::wstring& rel, size_t bytes = 10, char fill = 'a') const {
        HANDLE h = CreateFileW(ex(at(rel)).c_str(), GENERIC_WRITE, 7, nullptr, CREATE_ALWAYS, 0, nullptr);
        const std::string s(bytes, fill);
        DWORD n = 0;
        if (bytes) WriteFile(h, s.data(), (DWORD)s.size(), &n, nullptr);
        CloseHandle(h);
    }
    bool has(const std::wstring& rel) const { return there(at(rel)); }
    std::string text(const std::wstring& rel) const {
        HANDLE h = CreateFileW(ex(at(rel)).c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr);
        char b[256];
        DWORD n = 0;
        if (h == INVALID_HANDLE_VALUE) return "(gone)";
        ReadFile(h, b, sizeof b, &n, nullptr);
        CloseHandle(h);
        return std::string(b, n);
    }
    bool scan() {
        ScanOptions o;
        o.path = dir;
        o.engine = "walk";
        o.threads = 2;
        ScanResult r;
        tree.clear();
        st.reset();
        scan_dispatch(o, tree, st, r, nullptr);
        view = {};
        view.tree = &tree;
        return r.ok;
    }
    uint32_t node(const std::wstring& rel) const {
        const std::string want = wide_to_utf8(at(rel));
        for (uint32_t i = 0; i < tree.nodes.size(); ++i)
            if (tree.path_of(i) == want) return i;
        return Entry::kNone;
    }
    BuildInput ask(const std::vector<std::wstring>& rels, Mode m = Mode::permanent) const {
        BuildInput in;
        for (const auto& r : rels) in.targets.push_back({at(r), node(r)});
        in.scan = &view;
        in.mode = m;
        in.roots = &roots;
        in.shell = &shell;
        in.limits = limits;
        return in;
    }
    std::shared_ptr<Plan> plan(const std::vector<std::wstring>& rels, Mode m = Mode::permanent) {
        return build_plan(ask(rels, m), why);
    }
    Result run(const std::shared_ptr<Plan>& p) {
        Result none;
        none.state = "refused";
        if (!p) return none;
        Run r(p, limits);
        if (!r.check(roots, why)) return none;
        if (between) between();
        return r.go(shell, progress);
    }
    Refusal why;
    Progress progress;
    std::function<void()> between;         // runs after the last check
};

std::string first_block(const std::shared_ptr<Plan>& p, const Refusal& why) {
    if (!p) return why.code;
    return p->blockers.empty() ? "" : p->blockers[0].code;
}
std::string first_fail(const Result& r) { return r.failures.empty() ? r.state : r.failures[0].code; }
std::string num(uint64_t n) { return std::to_string(n); }
} // namespace

bool delete_fixture_path_ok(const std::wstring& path) {
    const std::wstring head = temp_folder() + L"\\volundex-delete-";
    if (head.size() < 24 || path.size() <= head.size() || !same_name(path.substr(0, head.size()), head)) return false;
    if (path.find(L"..") != std::wstring::npos || path.find(L'/') != std::wstring::npos) return false;
    for (size_t cut = 3; cut != std::wstring::npos; cut = path.find(L'\\', cut + 1)) {
        const DWORD a = GetFileAttributesW(ex(path.substr(0, cut)).c_str());
        if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
    }
    const DWORD self = GetFileAttributesW(ex(path).c_str());
    return self == INVALID_FILE_ATTRIBUTES || !(self & FILE_ATTRIBUTE_REPARSE_POINT);
}

namespace {
// An environment variable for as long as a check needs it.
struct Env {
    const wchar_t* name;
    std::wstring old;
    bool had;
    Env(const wchar_t* n, const std::wstring& v) : name(n) {
        const wchar_t* o = _wgetenv(n);
        had = o != nullptr;
        if (o) old = o;
        _wputenv_s(n, v.c_str());
    }
    ~Env() { _wputenv_s(name, had ? old.c_str() : L""); }
};
std::wstring log_file(const wchar_t* name) {
    const std::wstring p = temp_folder() + L"\\volundex-delete-" + name + L"-" + std::to_wstring(GetCurrentProcessId()) + L".log";
    DeleteFileW(p.c_str());
    return p;
}
} // namespace

// ------------------------------------------------------------ over HTTP
namespace {
struct Reply {
    int status = 0;
    std::string raw;
    JsonValue v;
    std::string text(const char* k) const {
        const JsonValue* f = v.find(k);
        return f && f->type == JsonValue::Str ? f->s : std::string();
    }
    double num(const char* k) const {
        const JsonValue* f = v.find(k);
        return f && f->type == JsonValue::Num ? f->num : -1;
    }
    const JsonValue& at(const char* k) const {
        static const JsonValue none;
        const JsonValue* f = v.find(k);
        return f ? *f : none;
    }
    std::string why() const { return std::to_string(status) + " " + text("code"); }
};

// A server of its own with Admin mode allowed, and what a page would send it.
struct Server {
    std::shared_ptr<DeleteSeams> seams = std::make_shared<DeleteSeams>();
    AppOptions app;
    HttpServer srv;
    std::string admin;                     // the token of Admin mode
    bool up = false;

    explicit Server(const Place& f) {
        seams->limits = f.limits;
        seams->shell = f.shell;
        app.seams = seams;
        app.gate.supported = app.gate.elevated = true;
    }
    ~Server() {
        if (app.deletes) app.deletes->stop(5000);
        srv.stop();
    }
    void start() {
        register_api(srv, "delete-selftest", {}, false, app);
        std::string err;
        for (int port = 8900; port <= 8949 && !up; ++port) up = srv.start("127.0.0.1", port, err);
    }
    Reply ask(const std::string& method, const std::string& path, const std::string& body = {}, bool with_admin = true,
              const char* auth = "delete-selftest", const char* type = "application/json") {
        Reply r;
        std::string q = method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(srv.port()) + "\r\n";
        if (*auth) q += "Authorization: Bearer " + std::string(auth) + "\r\n";
        if (with_admin && !admin.empty()) q += "X-Volundex-Admin: " + admin + "\r\n";
        if (method == "POST") q += "Content-Type: " + std::string(type) + "\r\nContent-Length: " + num(body.size()) + "\r\n";
        r.raw = http_roundtrip_for_selftest(srv.port(), q + "Connection: close\r\n\r\n" + body);
        if (r.raw.size() > 12) r.status = atoi(r.raw.c_str() + 9);
        const size_t at = r.raw.find("\r\n\r\n");
        if (at == std::string::npos) return r;
        r.raw.erase(0, at + 4);
        JsonReader(r.raw).run(r.v);
        return r;
    }
    Reply enable() {
        Reply r = ask("POST", "/api/v1/admin/mode", "{\"enable\":true}");
        admin = r.text("token");
        return r;
    }
    std::string scan(const std::wstring& dir) {
        const std::string id = ask("POST", "/api/v1/scans", "{\"engine\":\"walk\",\"path\":\"" + Json::esc(wide_to_utf8(dir)) + "\"}").text("id");
        for (int i = 0; i < 500; ++i) {
            const auto j = ScanRegistry::instance().get(id);
            if (!j || j->state.load() != 0) break;
            Sleep(10);
        }
        return id;
    }
    static std::string node(const std::string& scan, const std::wstring& path) {
        const auto j = ScanRegistry::instance().get(scan);
        for (uint32_t i = 0; j && i < j->tree.nodes.size(); ++i)
            if (j->tree.path_of(i) == wide_to_utf8(path)) return num(i);
        return "999999";
    }
    Reply preview(const std::string& scan, const std::string& nodes, const char* mode = "permanent", const std::string& more = {}) {
        return ask("POST", "/api/v1/delete/preview",
                   "{\"scan\":\"" + scan + "\",\"nodes\":[" + nodes + "],\"mode\":\"" + mode + "\"" + more + "}");
    }
    Reply go(const Reply& plan, const std::string& confirm = "DELETE", const char* mode = nullptr, const std::string& more = {}) {
        return ask("POST", "/api/v1/delete", "{\"planId\":\"" + plan.text("planId") + "\",\"scan\":\"" + plan.text("scan") +
                   "\",\"mode\":\"" + (mode ? mode : plan.text("mode")) + "\",\"items\":" + num((uint64_t)std::max(0.0, plan.num("selected"))) +
                   ",\"confirm\":\"" + confirm + "\"" + more + "}");
    }
    Reply wait(const Reply& job) {
        Reply r = job;
        for (int i = 0; i < 1000; ++i) {
            r = ask("GET", "/api/v1/delete/" + job.text("id"));
            const std::string s = r.text("state");
            if (s != "checking" && s != "deleting") break;
            Sleep(10);
        }
        return r;
    }
};

std::string read_all(const std::wstring& path) {
    std::string s;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char b[4096];
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;) s.append(b, n);
        fclose(f);
    }
    return s;
}
// The last line of the audit log with this action.
std::string audit_line(const std::string& log, const std::string& action) {
    const size_t at = log.rfind("\"action\":\"" + action + "\"");
    if (at == std::string::npos) return {};
    const size_t from = log.rfind('\n', at), to = log.find('\n', at);
    return log.substr(from == std::string::npos ? 0 : from + 1, to == std::string::npos ? to : to - (from == std::string::npos ? 0 : from + 1));
}
bool holds(const std::string& s, std::initializer_list<const char*> all) {
    for (const char* x : all)
        if (s.find(x) == std::string::npos) return false;
    return true;
}
} // namespace

static bool delete_api_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool ok, const std::string& detail = {}) {
        report += std::string(ok ? "PASS " : "FAIL ") + name + (detail.empty() || ok ? "" : "  (" + detail + ")") + "\n";
        all = all && ok;
    };
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const std::wstring log_path = log_file(L"audit");
    const Env e1(L"VOLUNDEX_AUDIT_LOG", log_path), e2(L"VOLUNDEX_NO_HISTORY", L"1");

    // ------------------------------------------------- who may turn it on
    {
        Place f(L"gates");
        f.file(L"a");
        auto refused = [&](const std::function<void(Gate&)>& change) {
            Server s(f);
            change(s.app.gate);
            s.start();
            const Reply r = s.enable();
            const Reply m = s.ask("GET", "/api/v1/meta");
            const JsonValue* reason = m.at("admin").find("reason");
            const bool told = reason && reason->s == r.text("code") && !m.at("admin").find("available")->b;
            const bool closed = s.preview("s1", "1").status == 403;
            return r.why() + (told && closed && s.admin.empty() ? "" : " but not closed");
        };
        std::string r = refused([](Gate& g) { g.elevated = false; });
        check("api/admin-mode-disabled-403-not-elevated", r == "403 admin-mode-requires-elevation", r);
        r = refused([](Gate& g) { g.restricted = true; });
        check("api/admin-mode-restricted-403", r == "403 admin-mode-restricted", r);
        r = refused([](Gate& g) { g.read_only = true; });
        check("api/admin-mode-read-only-403", r == "403 admin-mode-read-only", r);
        r = refused([](Gate& g) { g.allow_delete = false; });
        check("api/admin-mode-policy-403", r == "403 delete-disabled-by-policy", r);
        r = refused([](Gate& g) { g.service = true; });
        const std::string r0 = refused([](Gate& g) { g.session0 = true; }), r1 = refused([](Gate& g) { g.no_token = true; }),
                          r2 = refused([](Gate& g) { g.routable = true; });
        check("api/admin-mode-service-403", r == "403 admin-mode-service" && r0 == "403 admin-mode-not-interactive" &&
              r1 == "403 admin-mode-requires-token" && r2 == "403 admin-mode-loopback-only", r + ", " + r0 + ", " + r1 + ", " + r2);
    }

    // ------------------------------------------------------ one long visit
    Place f(L"api");
    f.folder(L"d");
    for (int i = 0; i < 120; ++i) f.file(L"d\\secret-name-" + std::to_wstring(i), 5000, 's');
    for (const wchar_t* n : {L"a", L"b", L"c", L"k1", L"k2", L"late"}) f.file(n, 3000);
    f.folder(L"part");
    f.file(L"part\\open");
    f.file(L"part\\shut");
    f.folder(L"dated");
    f.file(L"dated\\one");
    f.file(L"dated\\two");
    if (HANDLE h = CreateFileW(f.at(L"dated").c_str(), FILE_WRITE_ATTRIBUTES, 7, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        h != INVALID_HANDLE_VALUE) {
        const FILETIME long_ago{0, 0x01D00000};
        SetFileTime(h, nullptr, nullptr, &long_ago);
        CloseHandle(h);
    }
    auto clock = std::make_shared<std::atomic<uint64_t>>(1000);
    Server s(f);
    s.seams->clock = [clock] { return clock->load(); };
    s.start();
    check("api/delete-server-started", s.up);
    if (!s.up) return false;
    const std::string on = "{\"enable\":true}", off = "{\"enable\":false}";
    const Reply anon = s.ask("POST", "/api/v1/admin/mode", on, false, "");
    check("api/admin-mode-requires-auth", anon.status == 401 && anon.text("token").empty() &&
          s.preview("s1", "1").text("code") == "admin-mode-required", anon.why());
    check("api/admin-mode-wrong-content-type-415", s.ask("POST", "/api/v1/admin/mode", on, false, "delete-selftest", "text/plain").status == 415);

    std::string scan = s.scan(f.dir);
    const Reply early = s.preview(scan, s.node(scan, f.at(L"a")));
    check("api/file-delete-preview-403-no-admin", early.why() == "403 admin-mode-required", early.why());
    const Reply en = s.enable();
    check("api/admin-mode-enable-200", en.status == 200 && s.admin.size() >= 32 && en.num("leftMs") == 600000 &&
          s.ask("GET", "/api/v1/admin/mode").at("enabled").b, en.raw.substr(0, 200));

    const std::string old = s.admin;
    s.ask("POST", "/api/v1/admin/mode", off);
    const Reply gone = s.preview(scan, s.node(scan, f.at(L"a")));
    const bool cleared = gone.status == 403;
    s.enable();
    const std::string fresh = s.admin;
    s.admin = old;
    const Reply stale = s.preview(scan, s.node(scan, f.at(L"a")));
    s.admin = fresh;
    check("api/admin-mode-disable-clears-token", cleared && old != fresh && stale.status == 403, gone.why() + ", " + stale.why());
    // A page that was loaded again asks without the token: the session is over.
    s.ask("GET", "/api/v1/admin/mode", {}, false);
    const bool reload = s.preview(scan, "1").status == 403;
    s.enable();
    *clock += AdminMode::kIdleMs + 1;
    const Reply late = s.preview(scan, "1");
    check("api/admin-mode-ends-by-itself", reload && late.why() == "403 admin-mode-expired", late.why());
    s.enable();

    const Reply d = s.preview(scan, s.node(scan, f.at(L"d")));
    const JsonValue* need = d.at("needsConfirm").find("count");
    check("api/file-delete-preview-200", d.status == 200 && !d.text("planId").empty() && d.at("totals").find("items")->num == 121 &&
          d.at("items").items.size() == 1 && need && need->num == 121 && d.at("needsConfirm").find("deleteWord")->b &&
          d.at("blockers").items.empty() && d.at("warnings").type == JsonValue::Arr && f.has(L"d\\secret-name-0"), d.raw.substr(0, 300));
    const Reply c1 = s.go(d, ""), c2 = s.go(d, "delete", nullptr, ",\"confirmCount\":121"), c3 = s.go(d),
                c4 = s.go(d, "DELETE", nullptr, ",\"confirmCount\":120");
    check("api/file-delete-exec-400-confirm", c1.why() == "400 confirm-required" && c2.why() == c1.why() &&
          c3.why() == "400 confirm-count-mismatch" && c4.why() == c3.why() && c1.text("id").empty() && f.has(L"d\\secret-name-5"),
          c1.why() + ", " + c2.why() + ", " + c3.why() + ", " + c4.why());
    const Reply swapped = s.go(d, "DELETE", "recycle", ",\"confirmCount\":121");
    check("api/file-delete-409-mode-swap", swapped.why() == "409 plan-mismatch" && f.has(L"d\\secret-name-5"), swapped.why());
    const Reply bare = s.ask("POST", "/api/v1/delete", "{\"planId\":\"" + d.text("planId") + "\"}", false);
    check("api/file-delete-exec-403-no-token", bare.why() == "403 admin-mode-required" && f.has(L"d"), bare.why());
    const Reply g1 = s.ask("GET", "/api/v1/delete"), g2 = s.ask("GET", "/api/v1/delete/preview");
    check("api/file-delete-get-not-route", (g1.status == 404 || g1.status == 405) && (g2.status == 404 || g2.status == 405) && f.has(L"d"),
          num(g1.status) + ", " + num(g2.status));

    const uint64_t files_before = ScanRegistry::instance().get(scan)->res.files;
    const std::string id_a = s.node(scan, f.at(L"a"));
    const Reply run = s.go(d, "DELETE", nullptr, ",\"confirmCount\":121");
    const std::string log1 = read_all(log_path);
    check("api/file-delete-exec-202-job", run.status == 202 && !run.text("id").empty() && !audit_line(log1, "delete.begin").empty(), run.raw.substr(0, 200));
    const Reply done = s.wait(run), again = s.wait(run);
    const JsonValue* sum = done.at("result").find("done");
    const std::string next = done.text("newScan");
    check("api/file-delete-job-poll", done.text("state") == "completed" && sum && sum->find("items")->num == 121 &&
          again.text("state") == "completed" && !f.has(L"d") && f.has(L"a"), done.raw.substr(0, 300));
    const auto after = ScanRegistry::instance().get(next);
    check("api/file-delete-new-scan", !next.empty() && next != scan && !ScanRegistry::instance().get(scan) && after &&
          after->res.files == files_before - 120 && after->deleted_items == 121 && s.node(next, f.at(L"d")) == "999999" &&
          s.preview(scan, id_a).why() == "404 scan-not-found", next);
    const Reply twice = s.go(d, "DELETE", nullptr, ",\"confirmCount\":121");
    check("api/file-delete-exec-409-plan-consumed", twice.why() == "409 plan-consumed", twice.why());
    if (!after) return false;
    scan = next;

    // The trimmed scan is good for the next delete, also of a whole folder.
    const Reply again_a = s.preview(scan, s.node(scan, f.at(L"a")), "recycle");
    const Reply moved = s.wait(s.go(again_a, ""));
    check("api/file-delete-twice-in-a-row", again_a.status == 200 && moved.text("state") == "completed" && f.binned.size() == 1 && !f.has(L"a"),
          again_a.why() + " " + moved.raw.substr(0, 200));
    if (!moved.text("newScan").empty()) scan = moved.text("newScan");

    // Taking something out of a folder gives the folder a new date. That is no
    // change from outside.
    const Reply one = s.wait(s.go(s.preview(scan, s.node(scan, f.at(L"dated\\one")))));
    if (!one.text("newScan").empty()) scan = one.text("newScan");
    const Reply rest = s.preview(scan, s.node(scan, f.at(L"dated")));
    check("api/file-delete-own-change-is-no-news", one.text("state") == "completed" && rest.status == 200, one.raw.substr(0, 200) + rest.why());

    f.file(L"b", 4000);
    const Reply news = s.preview(scan, s.node(scan, f.at(L"b")));
    const JsonValue* changed = news.at("details").find("changed");
    check("api/file-delete-preview-409-changed", news.why() == "409 changed-since-scan" && news.text("planId").empty() && changed &&
          changed->num == 1 && f.has(L"b"), news.raw.substr(0, 300));
    const Reply fine = s.preview(scan, s.node(scan, f.at(L"late")));
    f.file(L"late", 4000);
    const Reply too_late = s.go(fine);
    check("api/file-delete-exec-409-changed", fine.status == 200 && too_late.status == 409 && too_late.text("code").rfind("changed-since", 0) == 0 &&
          f.has(L"late"), too_late.why());
    const Reply top = s.preview(scan, num(ScanRegistry::instance().get(scan)->tree.root));
    check("api/file-delete-scan-root", top.why() == "403 scan-root", top.why());
    const Reply bad1 = s.preview(scan, "\"1\""), bad2 = s.preview(scan, "-1"), bad3 = s.preview(scan, "1.5"), bad4 = s.preview(scan, ""),
                bad5 = s.preview(scan, "1", "shred"), bad6 = s.preview(scan, "1", "recycle", ",\"includeHidden\":1"), bad7 = s.preview(scan, "888888");
    check("api/file-delete-bad-request", bad1.why() == "400 bad-request" && bad2.why() == bad1.why() && bad3.why() == bad1.why() &&
          bad4.why() == "400 empty-selection" && bad5.why() == bad1.why() && bad6.why() == bad1.why() && bad7.why() == "404 node-not-found",
          bad1.why() + ", " + bad3.why() + ", " + bad5.why() + ", " + bad7.why());

    // A file that somebody has open stays, and is counted.
    HANDLE shut = CreateFileW(f.at(L"part\\shut").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const Reply part = s.wait(s.go(s.preview(scan, s.node(scan, f.at(L"part")))));
    CloseHandle(shut);
    const JsonValue* failures = part.at("result").find("failures");
    const bool in_use = failures && !failures->items.empty() && failures->items[0].find("code")->s == "file-in-use";
    check("api/file-delete-partial", part.text("state") == "partial" && in_use && !f.has(L"part\\open") && f.has(L"part\\shut"), part.raw.substr(0, 300));

    {
        Server p(f);
        p.app.gate.allow_permanent = false;
        p.start();
        p.enable();
        const std::string sc = p.scan(f.dir), n = p.node(sc, f.at(L"k1"));
        const Reply ok = p.preview(sc, n, "recycle"), no = p.preview(sc, n);
        check("api/file-delete-403-policy-permanent", ok.status == 200 && no.why() == "403 permanent-delete-disabled-by-policy", ok.why() + ", " + no.why());
        ScanRegistry::instance().remove(sc);
    }
    // A scan that runs here and a delete that runs here keep out of each other's way.
    {
        const std::string sc = s.scan(f.dir);
        const Reply before = s.preview(sc, s.node(sc, f.at(L"k1")), "recycle");
        std::atomic<bool> let_go{false};
        s.seams->shell.move = [&](const std::wstring& path, const std::function<bool()>& same, const std::atomic<bool>& c) {
            for (int i = 0; i < 1000 && !let_go; ++i) Sleep(5);
            return f.shell.move(path, same, c);
        };
        const Reply slow = s.go(before, "");
        const Reply scan_now = s.ask("POST", "/api/v1/scans", "{\"engine\":\"walk\",\"path\":\"" + Json::esc(wide_to_utf8(f.dir)) + "\"}");
        const Reply second = s.preview(sc, s.node(sc, f.at(L"k2")), "recycle");
        const Reply stop = s.ask("POST", "/api/v1/delete/" + slow.text("id") + "/cancel", "{}");
        let_go = true;
        const Reply end = s.wait(slow);
        const Reply over = s.ask("POST", "/api/v1/delete/" + slow.text("id") + "/cancel", "{}");
        check("api/file-delete-one-at-a-time", slow.status == 202 && scan_now.status == 409 && second.why() == "409 delete-busy" && stop.status == 202 &&
              over.why() == "409 job-finished" && !end.text("state").empty(),
              slow.why() + ", " + num(scan_now.status) + ", " + second.why() + ", " + num(stop.status) + ", " + over.why());
        if (const std::string n = end.text("newScan"); !n.empty()) ScanRegistry::instance().remove(n);
        ScanRegistry::instance().remove(sc);
    }
    for (const auto& j : ScanRegistry::instance().list())
        if (path_inside(j->path, f.dir)) ScanRegistry::instance().remove(j->id);

    // ------------------------------------------------------------ the log
    const std::string log = read_all(log_path);
    const std::string pv = audit_line(log, "delete.preview"), be = audit_line(log, "delete.begin"), ok = audit_line(log, "delete.complete"),
                      fa = audit_line(log, "delete.failed"), re = audit_line(log, "delete.refused");
    check("audit/delete-preview-fields", holds(pv, {"\"ts\":", "scan=s", "mode=", "items=", "files=", "dirs=", "bytes=", "elevated=1", "admin=1", "\"op\":\"S-1-"}) &&
          holds(audit_line(log, "admin.on"), {"\"op\":\"S-1-"}) && !audit_line(log, "admin.off").empty(), pv);
    check("audit/delete-complete-fields", holds(be, {"job=", "items=", "\"op\":\"S-1-"}) &&
          holds(ok, {"job=", "result=completed", "deleted=", "failed=0", "\"op\":\"S-1-"}), be + ok);
    check("audit/delete-failed-count", holds(fa, {"result=partial", "failed=2", "code=file-in-use"}) && holds(re, {"code="}), fa + re);
    check("audit/delete-no-content", !log.empty() && log.find("secret-name") == std::string::npos && log.find("sssss") == std::string::npos &&
          log.find("DELETE\\\"") == std::string::npos && log.find("confirm=") == std::string::npos && log.find(fresh) == std::string::npos &&
          log.find(s.admin) == std::string::npos && log.find(d.text("planId")) == std::string::npos);
    DeleteFileW(log_path.c_str());
    return all;
}

// ----------------------------------------------------- on the command line
static bool delete_cli_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool ok, const std::string& detail = {}) {
        report += std::string(ok ? "PASS " : "FAIL ") + name + (detail.empty() || ok ? "" : "  (" + detail + ")") + "\n";
        all = all && ok;
    };
    const std::wstring log_path = log_file(L"cli");
    const Env e1(L"VOLUNDEX_AUDIT_LOG", log_path);
    Place f(L"cli");
    for (const wchar_t* n : {L"a", L"b", L"c", L"e", L"ro", L"secret-name"}) f.file(n, 3000);
    f.folder(L"many");
    for (int i = 0; i < 101; ++i) f.file(L"many\\" + std::to_wstring(i));
    f.folder(L"home");
    f.file(L"home\\x");
    SetFileAttributesW(f.at(L"ro").c_str(), FILE_ATTRIBUTE_READONLY);
    f.roots.high = {f.at(L"home")};

    std::string out, err, answer;
    cli::DeleteHost h;
    h.gate.supported = h.gate.elevated = true;
    h.shell = f.shell;
    h.limits = f.limits;
    h.roots = f.roots;
    h.who = token_account();
    h.read_line = [&] { return answer; };
    h.out = [&](const std::string& s) { out += s; };
    h.err = [&](const std::string& s) { err += s; };
    // Runs `volundex delete <what> <options>` with the parser of the program.
    auto run = [&](const std::vector<std::wstring>& words) {
        std::vector<std::wstring> v{L"volundex", L"delete"};
        for (const std::wstring& w : words) v.push_back(w);
        cli::Args a;
        std::string perr;
        cli::parse_args(v, a, perr);
        out.clear();
        err.clear();
        return cli::run_delete(a, h);
    };
    const std::wstring a = f.at(L"a"), b = f.at(L"b"), many = f.at(L"many"), home = f.at(L"home");

    int rc = run({a, L"--yes"});
    check("cli/delete-without-admin-exit2", rc == 2 && holds(err, {"--admin-mode"}) && f.has(L"a"), err);
    h.gate.elevated = false;
    rc = run({a, L"--admin-mode", L"--yes"});
    const bool needs_rights = rc == 2 && holds(err, {"administrator"}) && f.has(L"a");
    rc = run({a, L"--dry-run", L"--json"});
    JsonValue v;
    check("cli/delete-dry-run-unelevated-ok", needs_rights && rc == 0 && JsonReader(out).run(v) && v.find("dryRun")->b && v.find("allowed")->b &&
          v.find("mode")->s == "recycle" && f.has(L"a"), num(rc) + " " + err + out);
    h.gate.elevated = true;
    rc = run({a, L"--admin-mode", L"--permanent"});
    const bool bare = rc == 2 && holds(err, {"--confirm DELETE"});
    rc = run({a, L"--admin-mode", L"--permanent", L"--yes"});
    const bool yes = rc == 2 && holds(err, {"--yes never confirms"});
    rc = run({a, L"--admin-mode", L"--permanent", L"--confirm", L"delete"});
    check("cli/delete-requires-confirm-exit2", bare && yes && rc == 2 && f.has(L"a"), err);
    rc = run({many, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE"});
    const bool no_count = rc == 2 && holds(err, {"--confirm-count 102"});
    rc = run({many, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE", L"--confirm-count", L"101"});
    check("cli/delete-confirm-count-flag-exit2", no_count && rc == 2 && f.has(L"many\\100"), err);
    rc = run({home, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE"});
    const bool no_path = rc == 2 && holds(err, {"--confirm-path", "home"});
    rc = run({home, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE", L"--confirm-path", f.dir});
    check("cli/delete-confirm-path-flag-exit2", no_path && rc == 2 && f.has(L"home\\x"), err);
    rc = run({home, L"--admin-mode", L"--yes"});
    const bool yes_only = rc == 2 && holds(err, {"needs: --confirm-path"}) && f.has(L"home\\x");
    rc = run({home, L"--admin-mode"});
    const bool nothing = rc == 2 && holds(err, {"needs: --yes --confirm-path"}) && f.has(L"home\\x");
    h.terminal = true;
    answer = "recycle";
    rc = run({home, L"--admin-mode"});
    const bool typed_word = rc == 2 && holds(err, {"needs: --confirm-path"}) && f.has(L"home\\x");
    h.terminal = false;
    rc = run({home, L"--admin-mode", L"--yes", L"--confirm-path", f.dir});
    check("cli/delete-recycle-needs-path-too", yes_only && nothing && typed_word && rc == 2 && f.has(L"home\\x") && f.binned.empty(), err);
    rc = run({a, many, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE", L"--confirm-count", L"103", L"--json"});
    v = {};
    check("cli/delete-confirm-flag-exit0", rc == 0 && JsonReader(out).run(v) && v.find("ok")->b && v.find("done")->find("items")->num == 103 &&
          !f.has(L"a") && !f.has(L"many"), num(rc) + " " + err);
    bool schema = v.find("operator") && v.find("operator")->s.rfind("S-1-", 0) == 0 && v.find("exit") && v.find("failures") && v.find("freed") &&
                  v.find("state")->s == "completed" && v.find("mode")->s == "permanent" && err.empty();
    rc = run({home, L"--permanent", L"--dry-run", L"--json"});
    v = {};
    schema = schema && rc == 0 && JsonReader(out).run(v) && v.find("needs") && v.find("needs")->items.size() == 2 && v.find("totals") && v.find("items");
    rc = run({L"C:\\Windows", L"--dry-run", L"--json"});
    v = {};
    schema = schema && rc == 2 && JsonReader(out).run(v) && !v.find("allowed")->b && !v.find("blockers")->items.empty();
    check("cli/delete-json-schema", schema, out + err);

    h.gate.restricted = true;
    rc = run({b, L"--admin-mode", L"--yes"});
    check("cli/delete-restricted-exit2", rc == 2 && holds(err, {"restricted mode"}) && cli::restricted_blocks_action("delete"), err);
    h.gate.restricted = false;
    h.gate.read_only = true;
    rc = run({b, L"--dry-run"});
    check("cli/delete-read-only-exit2", rc == 2 && holds(err, {"read-only mode"}) && cli::readonly_blocks_action("delete"), err);
    h.gate.read_only = false;
    h.gate.allow_delete = false;
    rc = run({b, L"--admin-mode", L"--yes"});
    const bool off = rc == 2 && holds(err, {"allow-delete"});
    h.gate.allow_delete = true;
    h.gate.allow_permanent = false;
    rc = run({b, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE"});
    check("cli/delete-policy-disabled-exit2", off && rc == 2 && holds(err, {"allow-permanent-delete"}), err);
    h.gate.allow_permanent = true;

    // What someone types, or does not.
    f.binned.clear();
    rc = run({f.at(L"c"), L"--admin-mode"});
    const bool silent = rc == 2 && holds(err, {"--yes"}) && f.has(L"c");
    h.terminal = true;
    answer = "yes";
    rc = run({f.at(L"c"), L"--admin-mode"});
    const bool other_word = rc == 2 && f.has(L"c") && holds(out, {"Recycle Bin", "Type \"recycle\""});
    answer = "recycle";
    rc = run({f.at(L"c"), L"--admin-mode"});
    const bool moved = rc == 0 && f.binned.size() == 1 && !f.has(L"c");
    rc = run({f.at(L"e"), L"--admin-mode", L"--permanent"});
    const bool wrong = rc == 2 && f.has(L"e") && f.binned.size() == 1;
    answer = "DELETE";
    rc = run({f.at(L"e"), L"--admin-mode", L"--permanent"});
    check("cli/delete-asks", silent && other_word && moved && wrong && rc == 0 && !f.has(L"e") && f.binned.size() == 1, out + err);
    h.terminal = false;

    // An option of another command must not be dropped: it would delete more.
    bool strict = true;
    for (const std::vector<std::wstring>& x : std::vector<std::vector<std::wstring>>{
             {L"--older-than", L"30"}, {L"--exclude", L"b"}, {L"--only-ext", L"tmp"}, {L"--query", L"size:>1G"}, {L"--admin-mode=false"}, {L"--threads", L"4"}}) {
        std::vector<std::wstring> w{b, L"--yes", L"--admin-mode"};
        w.insert(w.end(), x.begin(), x.end());
        strict = strict && run(w) == 2 && f.has(L"b");
    }
    strict = strict && run({L"--admin-mode", L"--yes"}) == 2 && run({f.at(L"*"), L"--admin-mode", L"--yes"}) == 2 &&
             run({f.at(L"b."), L"--admin-mode", L"--yes"}) == 2 && run({f.at(L"b "), L"--admin-mode", L"--yes"}) == 2;
    rc = run({b, L"--admin-mode", L"--yes", L"--json", f.at(L"secret-name")});
    check("cli/delete-strict-options", strict && rc == 2 && f.has(L"b") && f.text(L"secret-name").substr(0, 3) == "aaa", err);

    rc = run({f.at(L"ro"), b, L"--admin-mode", L"--permanent", L"--confirm", L"DELETE"});
    const bool left = rc == 1 && holds(out, {"1 read-only item stays", "left in place"}) && f.has(L"ro") && !f.has(L"b");
    rc = run({f.at(L"ro"), L"--admin-mode", L"--permanent", L"--confirm", L"DELETE", L"--force-readonly", L"--quiet"});
    check("cli/delete-readonly-stays", left && rc == 0 && !f.has(L"ro"), out + err);

    // The program itself, as far as it goes without a delete.
    wchar_t exe[32768] = {0};
    GetModuleFileNameW(nullptr, exe, 32767);
    auto start = [&](const std::wstring& args, std::string& text) {
        std::string e;
        text.clear();
        return cli::run_capture(cli::quote_w(exe) + L" delete " + args, text, e);
    };
    std::string t1, t2, t3, t4;
    const std::wstring target = cli::quote_w(f.at(L"secret-name"));
    const int r1 = start(L"--help", t1), r2 = start(target + L" --yes", t2), r3 = start(target + L" --dry-run", t3), r4 = start(target + L" --bogus", t4);
    check("cli/delete-program", r1 == 0 && holds(t1, {"--admin-mode", "Exit codes"}) && r2 == 2 && r4 == 2 && f.has(L"secret-name") &&
          (r3 == 0 ? holds(t3, {"nothing has been changed"}) : r3 == 2 && holds(t3, {"signed in"})), num(r1) + num(r2) + num(r3) + num(r4) + t3);
    const std::string log = read_all(log_path);
    check("cli/delete-audit", holds(audit_line(log, "delete.complete"), {"\"method\":\"CLI\"", "result=completed", "\"op\":\"S-1-"}) &&
          !audit_line(log, "delete.preview").empty() && !audit_line(log, "delete.begin").empty() && !audit_line(log, "delete.refused").empty() &&
          log.find("secret-name") == std::string::npos, log.substr(0, 300));
    DeleteFileW(log_path.c_str());
    return all;
}

bool delete_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool ok, const std::string& detail = {}) {
        all = all && ok;
        report += std::string(ok ? "PASS " : "FAIL ") + name + (detail.empty() ? "" : "  (" + detail + ")") + "\n";
    };

    // ------------------------------------------------------- Admin mode
    const uint64_t t0 = 1000000, sec = 1000;
    Gate open;
    open.supported = open.elevated = true;
    {
        AdminMode a;
        check("delete/admin-default-off", a.left_ms(t0) == 0 && a.check("", t0) == "admin-mode-required" &&
              a.check("0123", t0) == "admin-mode-required" && gate_refusal(Gate{}) == "admin-mode-unsupported");
        auto code = [&](auto set) { Gate g = open; set(g); return gate_refusal(g); };
        check("delete/admin-needs-elevation", code([](Gate& g) { g.elevated = false; }) == "admin-mode-requires-elevation" &&
              gate_refusal(open).empty());
        check("delete/admin-blocked-restricted", code([](Gate& g) { g.restricted = true; }) == "admin-mode-restricted");
        check("delete/admin-blocked-read-only", code([](Gate& g) { g.read_only = true; }) == "admin-mode-read-only");
        check("delete/admin-blocked-policy", code([](Gate& g) { g.allow_delete = false; }) == "delete-disabled-by-policy");
        check("delete/admin-blocked-service", code([](Gate& g) { g.service = true; }) == "admin-mode-service");
        check("delete/admin-blocked-session0", code([](Gate& g) { g.session0 = true; }) == "admin-mode-not-interactive");
        check("delete/admin-blocked-no-token", code([](Gate& g) { g.no_token = true; }) == "admin-mode-requires-token");
        check("delete/admin-blocked-network", code([](Gate& g) { g.routable = true; }) == "admin-mode-loopback-only");
        Gate g = open;
        g.allow_permanent = false;
        check("delete/admin-policy-permanent-only", gate_refusal(g).empty() &&
              gate_refusal(g, true) == "permanent-delete-disabled-by-policy");

        const std::string k = a.enable(t0);
        check("delete/admin-idle-expiry", k.size() == 32 && a.check(k, t0 + 599 * sec).empty() &&
              a.check(k, t0 + 600 * sec) == "admin-mode-expired");
        const std::string k2 = a.enable(t0);
        a.touch(t0 + 540 * sec);
        check("delete/admin-delete-resets-idle", a.check(k2, t0 + 800 * sec).empty() &&
              a.check(k2, t0 + 1140 * sec) == "admin-mode-expired");
        const std::string k3 = a.enable(t0);
        a.disable();
        check("delete/admin-turn-off", a.left_ms(t0) == 0 && a.check(k3, t0) == "admin-mode-required");
        const std::string k4 = a.enable(t0);
        check("delete/admin-reenable", k4 != k3 && a.check(k4, t0).empty() && a.check(k3, t0) == "admin-mode-token-invalid");
        AdminMode next_start;
        check("delete/admin-not-persisted", next_start.left_ms(t0) == 0 && !next_start.check(k4, t0).empty());
        check("delete/admin-expiry-reported", a.left_ms(t0) == 600 * sec && a.left_ms(t0 + 590 * sec) == 10 * sec &&
              a.left_ms(t0 + 900 * sec) == 0);
    }

    // ------------------------------------------------------------ plans
    {
        AdminMode a;
        a.enable(t0);
        PlanStore s;
        std::string code;
        auto p = std::make_shared<Plan>();
        p->scan = "s1";
        p->items.resize(2);
        const std::string id = s.add(p, t0, a.generation());
        const bool found = s.find(id, t0, a.generation(), code) == p && s.take(id);
        check("delete/plan-single-use", found && !s.take(id) && !s.find(id, t0, a.generation(), code) && code == "plan-consumed");
        const std::string id2 = s.add(std::make_shared<Plan>(), t0, a.generation());
        const bool at300 = s.find(id2, t0 + 300 * sec, a.generation(), code) != nullptr;
        check("delete/plan-expired", at300 && !s.find(id2, t0 + 301 * sec, a.generation(), code) && code == "plan-expired");
        check("delete/plan-scan-mismatch", match_refusal(*p, "s1", "recycle", 2).empty() &&
              match_refusal(*p, "s2", "recycle", 2) == "plan-mismatch");
        check("delete/plan-mode-mismatch", match_refusal(*p, "s1", "permanent", 2) == "plan-mismatch" &&
              match_refusal(*p, "s1", "", 2) == "plan-mismatch");
        check("delete/plan-count-mismatch", match_refusal(*p, "s1", "recycle", 3) == "plan-mismatch");
        const std::string id3 = s.add(std::make_shared<Plan>(), t0, a.generation());
        a.disable();
        a.enable(t0);
        check("delete/plan-token-invalidated", !s.find(id3, t0, a.generation(), code) && code == "plan-not-found");
        for (int i = 0; i < 20; ++i) s.add(std::make_shared<Plan>(), t0, 1);
        const bool empty_id = !s.find("", t0, 1, code) && code == "plan-required";
        check("delete/plan-required", empty_id && !s.find("nope", t0, 1, code) && code == "plan-not-found");
    }

    // ---------------------------------------------------- confirmations
    {
        Plan p;
        p.mode = Mode::permanent;
        p.totals.items = 100;
        const bool none = p.need_count() == 0;
        p.totals.items = 101;
        check("delete/preview-needs-count", none && p.need_count() == 101);
        p.totals.items = 1;
        p.totals.bytes = 1ull << 30;
        const bool exactly = p.need_count() == 0;
        ++p.totals.bytes;
        check("delete/preview-needs-bytes", exactly && p.need_count() == 1);
        p.totals = {};
        bool words = confirm_refusal(p, {"DELETE", 0, {}}).empty();
        for (const char* w : {"", "delete", "DELETE ", " DELETE", "DELET", "Delete", "recycle"})
            words = words && confirm_refusal(p, {w, 0, {}}) == "confirm-required";
        check("delete/confirm-typed-delete", words);
        p.totals.items = 250;
        check("delete/confirm-count-required", confirm_refusal(p, {"DELETE", 0, {}}) == "confirm-count-mismatch" &&
              confirm_refusal(p, {"DELETE", 249, {}}) == "confirm-count-mismatch" && confirm_refusal(p, {"DELETE", 250, {}}).empty());
        p.totals.items = 1;
        Item it;
        it.path = L"C:\\Users\\Ann";
        it.tier = 1;
        it.totals.items = 1;
        p.items = {it};
        check("delete/preview-needs-path", p.need_paths() == std::vector<std::wstring>{L"C:\\Users\\Ann"});
        check("delete/confirm-path-required", confirm_refusal(p, {"DELETE", 0, {}}) == "confirm-path-required" &&
              confirm_refusal(p, {"DELETE", 0, {"C:\\Users\\Anna"}}) == "confirm-path-required" &&
              confirm_refusal(p, {"DELETE", 0, {"Ann"}}) == "confirm-path-required");
        check("delete/confirm-path-case-insensitive", confirm_refusal(p, {"DELETE", 0, {"c:\\users\\ANN\\"}}).empty());
        p.mode = Mode::recycle;
        check("delete/confirm-recycle-needs-path-too", confirm_refusal(p, {"", 0, {}}) == "confirm-path-required" &&
              p.need_count() == 0 && !p.need_word());
        p.items[0].tier = 2;
        p.items[0].system = 1;
        const bool left_out = p.need_paths().empty();
        p.system = true;
        check("delete/confirm-system-needs-path", left_out && p.need_paths().size() == 1);
    }

    // ------------------------------------------------- protected places
    {
        Roots r;
        r.never = {L"C:\\Windows", L"E:\\Sys\\Win"};
        r.high = {L"C:\\Users\\Zoe", L"D:\\Mine\\Documents", L"C:\\Program Files", L"C:\\ProgramData"};
        auto tiers = [&](int want, std::initializer_list<const wchar_t*> list) {
            std::string bad;
            for (const wchar_t* p : list)
                if (tier_of(p, r) != want) bad += wide_to_utf8(p) + "=" + num((uint64_t)tier_of(p, r)) + " ";
            return bad;
        };
        std::string b;
        auto t = [&](const char* name, int want, std::initializer_list<const wchar_t*> list) {
            b = tiers(want, list);
            check(name, b.empty(), b);
        };
        t("delete/tier0-windows", 0, {L"C:\\Windows", L"C:\\Windows\\System32\\drivers\\etc\\hosts", L"c:\\WINDOWS\\x"});
        t("delete/tier0-system-volume-information", 0, {L"C:\\System Volume Information", L"\\\\?\\D:\\System Volume Information\\x",
                                                        L"D:\\system volume information. "});
        t("delete/tier0-recycle-bin", 0, {L"C:\\$Recycle.Bin", L"D:\\$RECYCLE.BIN\\S-1-5-21-1\\$R1.txt"});
        t("delete/tier0-pagefile", 0, {L"C:\\pagefile.sys", L"D:\\hiberfil.sys", L"D:\\swapfile.sys", L"C:\\DumpStack.log.tmp"});
        t("delete/tier0-boot", 0, {L"C:\\Boot", L"C:\\EFI\\Microsoft", L"C:\\Recovery", L"C:\\$WinREAgent", L"C:\\$SysReset\\a", L"C:\\bootmgr"});
        t("delete/tier0-volume-root", 0, {L"C:\\", L"D:", L"D:\\", L"\\\\?\\D:\\", L"\\\\?\\Volume{1b3b1146-4076-11e1-84aa-806e6f6e6963}\\"});
        t("delete/tier0-share-root", 0, {L"\\\\server\\share", L"\\\\?\\UNC\\server\\share\\x"});
        t("delete/tier0-ancestor", 0, {L"E:\\Sys", L"E:\\Sys\\Win", L"E:\\Sys\\Win\\x"});
        t("delete/tier0-metafile", 0, {L"C:\\$MFT", L"C:\\$Extend\\$UsnJrnl", L"D:\\$LogFile"});
        t("delete/tier1-profile-root", 1, {L"C:\\Users", L"C:\\Users\\Zoe", L"C:\\Users\\Someone", L"D:\\Users\\X"});
        t("delete/tier1-known-folder", 1, {L"C:\\Users\\Bo\\Desktop", L"C:\\Users\\Bo\\Documents", L"C:\\Users\\Bo\\Downloads",
                                           L"C:\\Users\\Bo\\Pictures", L"C:\\Users\\Bo\\Music", L"C:\\Users\\Bo\\Videos",
                                           L"C:\\Users\\Bo\\AppData\\Roaming", L"D:\\Mine\\Documents", L"D:\\Mine"});
        t("delete/tier1-programfiles", 1, {L"C:\\Program Files", L"C:\\Program Files (x86)", L"C:\\Program Files\\Common Files"});
        t("delete/tier1-programdata", 1, {L"C:\\ProgramData", L"C:\\Windows.old", L"c:\\windows.OLD\\"});
        t("delete/tier2-child-allowed", 2, {L"C:\\Users\\Bo\\Downloads\\a.zip", L"C:\\ProgramData\\x", L"C:\\Windows.old\\x",
                                            L"C:\\temp", L"D:\\Mine\\Documents\\a", L"C:\\Program Files\\App", L"C:\\WindowsX",
                                            L"D:\\a\\pagefile.sys", L"E:\\System"});
        t("delete/canon-trailing-dot", 0, {L"C:\\Windows.", L"C:\\Windows ", L"C:\\Windows\\", L"C:\\\\Windows"});
        t("delete/canon-long-prefix", 0, {L"\\\\?\\C:\\Windows", L"\\\\?\\C:\\Windows\\System32", L"\\??\\C:\\Windows"});
        t("delete/canon-relative", 0, {L"..\\..\\Windows", L"C:Windows", L"Windows", L"", L"\\Windows"});
        auto clean = [](const wchar_t* p) {
            std::wstring o;
            Refusal why;
            return clean_path(p, o, why) ? "ok " + wide_to_utf8(o) : why.code;
        };
        check("delete/canon-refuses", clean(L"..\\x") == "bad-path" && clean(L"C:x") == "bad-path" && clean(L"C:\\a\\..\\Windows") == "bad-path" &&
              clean(L"C:\\a\\.\\b") == "bad-path" && clean(L"C:\\a:stream") == "bad-path" && clean(L"C:\\a*") == "bad-path" && clean(L"") == "bad-path");
        check("delete/canon-extended-unc", clean(L"\\\\?\\UNC\\s\\x") == "not-local-fixed-disk" && clean(L"\\\\s\\x\\y") == "not-local-fixed-disk" &&
              clean(L"\\\\.\\C:") == "not-local-fixed-disk" && clean(L"\\\\?\\Volume{1b3b1146}\\x") == "not-local-fixed-disk" &&
              clean(L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolumeShadowCopy3\\x") == "shadow-view");
        check("delete/canon-keeps-the-rest", clean(L"\\\\?\\c:\\a\\b\\") == "ok C:\\a\\b" && clean(L"d:/x/y") == "ok D:\\x\\y" &&
              clean(L"C:\\a. ") == "ok C:\\a. ");
        const Roots real = system_roots();
        wchar_t win[MAX_PATH] = {0};
        GetSystemWindowsDirectoryW(win, MAX_PATH);
        check("delete/roots-of-this-computer", tier_of(win, real) == 0 && tier_of(std::wstring(win) + L"\\System32", real) == 0 &&
              tier_of(temp_folder() + L"\\x", real) == 2 && real.high.size() >= 12, num(real.high.size()) + " known folders");
        const std::wstring temp = temp_folder();
        check("delete/guard-fixture-only", !delete_fixture_path_ok(temp) && !delete_fixture_path_ok(temp + L"\\..") &&
              !delete_fixture_path_ok(temp + L"\\volundex-delete-") && !delete_fixture_path_ok(temp + L"\\volundex-other") &&
              !delete_fixture_path_ok(temp + L"\\volundex-delete-1\\..\\x") && !delete_fixture_path_ok(L"C:\\volundex-delete-1") &&
              delete_fixture_path_ok(temp + L"\\volundex-delete-1"));
        std::string twice;
        for (const char* c : {"admin-mode-required", "changed-since-scan", "file-in-use", "recycle-not-in-bin", "plan-consumed"})
            if (std::string(code_info(c).code) != c || !*code_info(c).message) twice += c;
        check("delete/codes-known", twice.empty() && code_info("no such code").http == 500, twice);
    }

    // -------------------------------------------- the plan, on real files
    {
        Place f(L"plan");
        f.folder(L"d");
        f.folder(L"d\\e");
        f.file(L"d\\1.bin", 5000);
        f.file(L"d\\e\\2.bin", 70000);
        f.file(L"a.txt", 10);
        f.file(L"b.txt", 20);
        const bool scanned = f.scan();
        auto p = f.plan({L"a.txt", L"d", L"b.txt"});
        const Node& d = f.tree.nodes[f.node(L"d")];
        check("delete/preview-totals", scanned && p && p->blockers.empty() && p->totals.items == 6 && p->totals.files == 4 &&
              p->totals.dirs == 2 && p->totals.bytes == 75030 && p->items[1].totals.bytes == d.size &&
              p->items[1].totals.alloc == d.alloc, p ? num(p->totals.items) + " items, " + num(p->totals.bytes) + " bytes" : f.why.code);
        auto q = f.plan({L"d\\e\\2.bin", L"b.txt", L"d", L"a.txt", L"d", L"d\\1.bin"});
        check("delete/plan-set-equality", p && q && q->items.size() == 3 && q->totals.items == p->totals.items && q->totals.bytes == p->totals.bytes);
        const bool all_there = f.has(L"a.txt") && f.has(L"d\\e\\2.bin");
        check("delete/preview-only-reads", all_there && p && p->freed == p->totals.alloc);

        BuildInput in = f.ask({L"a.txt"});
        in.targets[0] = {f.dir, f.tree.root};
        auto root = build_plan(in, f.why);
        check("delete/tier0-scan-root", first_block(root, f.why) == "scan-root" && !f.run(root).done.items && f.has(L"a.txt"), first_block(root, f.why));

        auto with = [&](auto set, const std::vector<std::wstring>& what) {
            ScanView keep = f.view;
            set(f.view);
            auto r = f.plan(what);
            f.view = keep;
            return first_block(r, f.why);
        };
        check("delete/incomplete-exclude", with([](ScanView& v) { v.filtered = true; }, {L"d"}) == "folder-not-fully-scanned");
        check("delete/incomplete-max-depth", with([](ScanView& v) { v.depth_capped = true; }, {L"d"}) == "folder-not-fully-scanned");
        check("delete/incomplete-follow-links", with([](ScanView& v) { v.follow_links = true; }, {L"d"}) == "folder-not-fully-scanned");
        check("delete/incomplete-with-metafiles", with([](ScanView& v) { v.with_meta = true; }, {L"d"}) == "folder-not-fully-scanned");
        check("delete/incomplete-file-allowed", with([](ScanView& v) { v.filtered = v.depth_capped = true; }, {L"a.txt"}).empty());
        auto marked = [&](uint16_t flag, uint32_t errors, const wchar_t* at) {
            Node& n = f.tree.nodes[f.node(at)];
            const Node keep = n;
            n.flags |= flag;
            n.errors = errors;
            auto r = f.plan({L"d"});
            n = keep;
            return first_block(r, f.why);
        };
        check("delete/incomplete-node-errors", marked(0, 1, L"d\\e") == "folder-not-fully-scanned");
        check("delete/incomplete-reparse-skipped", marked(NF_REPARSE, 0, L"d\\e") == "contains-link" &&
              marked(NF_CLOUD, 0, L"d\\e\\2.bin") == "contains-cloud-placeholder");
        check("delete/metafile-refused", marked(NF_META, 0, L"d\\e\\2.bin") == "protected-system-path");
        f.limits.max_below = 2;
        const std::string large = first_block(f.plan({L"d"}), f.why);
        f.limits.max_below = 3;
        const std::string fits = first_block(f.plan({L"d"}), f.why);
        f.limits.max_below = 250000;
        f.limits.max_items = 1;
        const bool many = !f.plan({L"a.txt", L"b.txt"}) && f.why.code == "too-many-items";
        f.limits.max_items = 5000;
        check("delete/caps", large == "too-large-to-verify" && fits.empty() && many && !f.plan({}) && f.why.code == "empty-selection", large + fits);

        Sleep(1100);                                           // the scan keeps whole seconds
        f.file(L"a.txt", 11);
        const bool changed = !f.plan({L"a.txt", L"b.txt"}) && f.why.code == "changed-since-scan" && f.why.changed == 1;
        f.scan();
        f.file(L"d\\e\\2.bin", 70000, 'b');                      // same size, other date
        const bool date = !f.plan({L"d"}) && f.why.code == "changed-since-scan" && f.why.changed >= 1;
        f.scan();
        SetFileAttributesW(f.at(L"b.txt").c_str(), FILE_ATTRIBUTE_HIDDEN);
        const bool attr = !f.plan({L"b.txt"}) && f.why.code == "changed-since-scan";
        SetFileAttributesW(f.at(L"b.txt").c_str(), FILE_ATTRIBUTE_NORMAL);
        check("delete/reconcile-changed", changed && date && attr && f.has(L"a.txt"));
        f.scan();
        f.file(L"d\\e\\new.txt");
        const bool extra = !f.plan({L"d"}) && f.why.code == "changed-since-scan" && f.why.added == 1;
        DeleteFileW(f.at(L"d\\e\\new.txt").c_str());
        f.scan();
        DeleteFileW(f.at(L"d\\1.bin").c_str());
        const bool missing = !f.plan({L"d"}) && f.why.removed == 1 && f.why.sample.size() >= 1;
        const bool gone_item = !f.plan({L"d\\1.bin"}) && f.why.code == "changed-since-scan" && f.why.removed == 1;
        check("delete/reconcile-extra-missing", extra && missing && gone_item && f.has(L"d\\e\\2.bin"));

        // The parent's list has an old date for a folder until someone opens it.
        f.folder(L"fresh");
        Sleep(1100);
        f.file(L"fresh\\x");
        f.scan();
        check("delete/reconcile-folder-date", first_block(f.plan({L"fresh"}), f.why).empty(), f.why.code);
        std::atomic<bool> cancel{true};
        BuildInput c = f.ask({L"d"});
        c.cancel = &cancel;
        const bool cancelled = !build_plan(c, f.why) && f.why.code == "cancelled";
        Limits none = f.limits;
        none.budget_ms = 0;
        c = f.ask({L"d"});
        c.limits = none;
        check("delete/reconcile-can-stop", cancelled && !build_plan(c, f.why) && f.why.code == "verify-timeout", f.why.code);
    }
    {
        Place f(L"links");
        f.file(L"h1", 9000);
        CreateHardLinkW(f.at(L"h2").c_str(), f.at(L"h1").c_str(), nullptr);
        CreateHardLinkW(f.at(L"h3").c_str(), f.at(L"h1").c_str(), nullptr);
        f.folder(L"target");
        f.file(L"target\\keep", 4, 'k');
        f.folder(L"d");
        make_junction(f.at(L"d\\j"), f.at(L"target"));
        make_junction(f.at(L"j"), f.at(L"target"));
        f.scan();
        auto one = f.plan({L"h2"});
        auto three = f.plan({L"h1", L"h2", L"h3"});
        check("delete/hardlink-preview", one && one->blockers.empty() && one->freed == 0 && one->items[0].hardlinks == 1 &&
              one->hardlinks_stay && one->entries[0].links == 3 && three && three->freed == three->entries[0].alloc &&
              three->freed > 0 && !three->hardlinks_stay, one ? num(one->freed) : f.why.code);
        auto j = f.plan({L"j"});
        check("delete/reparse-leaf-classify", j && j->blockers.empty() && j->items[0].is_link && j->totals.items == 1 &&
              j->totals.bytes == 0 && j->items[0].warnings.size() == 1 && j->items[0].warnings[0] == "link-target-stays", first_block(j, f.why));
        check("delfs/folder-with-junction-refused", first_block(f.plan({L"d"}), f.why) == "contains-link" && f.has(L"d\\j"));
        BuildInput in = f.ask({L"j"});
        in.targets[0] = {f.at(L"j\\keep"), f.node(L"target\\keep")};
        check("delfs/path-through-junction-refused", first_block(build_plan(in, f.why), f.why) == "path-through-link");
        const Result r = f.run(j);
        check("delfs/junction-leaf-target-untouched", r.state == "completed" && !f.has(L"j") && f.text(L"target\\keep") == "kkkk" &&
              f.has(L"d\\j"), first_fail(r));
        const Result h = f.run(one);
        f.scan();
        check("delfs/hardlink-other-name-kept", h.state == "completed" && h.freed == 0 && !f.has(L"h2") &&
              f.text(L"h1").substr(0, 3) == "aaa" && f.has(L"h3"), first_fail(h));
        const Result l = f.run(f.plan({L"h1", L"h3"}));
        check("delfs/hardlink-last-name-freed", l.state == "completed" && l.freed >= 9000 && l.done.items == 2 && !f.has(L"h1") &&
              !f.has(L"h3"), num(l.freed));
    }

    // ------------------------------------------------- deleting for good
    {
        Place f(L"perm");
        f.file(L"one", 100);
        f.file(L"two", 100, 'z');
        f.folder(L"tree");
        for (int i = 0; i < 12; ++i) {
            const std::wstring n = L"tree\\" + std::to_wstring(i);
            f.folder(n);
            f.folder(n + L"\\empty");
            for (int k = 0; k < 25; ++k) f.file(n + L"\\" + std::to_wstring(k), (size_t)k);
        }
        f.scan();
        auto p = f.plan({L"one"});
        const Result r = f.run(p);
        check("delfs/permanent-file-disposition", r.state == "completed" && !f.has(L"one") && f.text(L"two") == std::string(100, 'z') &&
              r.done.bytes == 100 && r.removed == std::vector<uint32_t>{f.node(L"one")}, first_fail(r));
        const Result again = f.run(p);
        check("delfs/permanent-twice-refused", again.state == "refused" && f.why.code == "changed-since-preview" && f.has(L"two"));
        auto t = f.plan({L"tree"});
        const uint64_t items = t ? t->totals.items : 0;
        const Result d = f.run(t);
        check("delfs/permanent-dir-recursive", d.state == "completed" && !f.has(L"tree") && items == 325 && d.done.items == items &&
              d.done.dirs == 25 && d.done.files == 300 && f.has(L"two") && d.removed == std::vector<uint32_t>{f.node(L"tree")} &&
              f.progress.done.load() == 326, first_fail(d) + ", " + num(d.done.items));
    }
    {
        Place f(L"attrs");
        for (const wchar_t* n : {L"ro", L"hi", L"sy", L"ro2"}) f.file(n);
        f.folder(L"d");
        f.file(L"d\\plain");
        f.file(L"d\\ro");
        SetFileAttributesW(f.at(L"ro").c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW(f.at(L"ro2").c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW(f.at(L"d\\ro").c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW(f.at(L"hi").c_str(), FILE_ATTRIBUTE_HIDDEN);
        SetFileAttributesW(f.at(L"sy").c_str(), FILE_ATTRIBUTE_SYSTEM);
        f.scan();
        auto p = f.plan({L"ro", L"d"});
        const bool counted = p && p->blockers.empty() && p->skipped_readonly == 2 && p->totals.items == 1;
        const Result r = f.run(p);
        check("delfs/permanent-readonly-skip-default", counted && r.state == "completed" && r.skipped == 2 && f.has(L"ro") &&
              f.has(L"d\\ro") && !f.has(L"d\\plain") && r.done.items == 1, first_fail(r) + " " + num(r.skipped));
        auto only = f.plan({L"ro"});
        check("delfs/permanent-nothing-left", first_block(only, f.why) == "nothing-to-delete" && f.run(only).state == "refused");
        BuildInput in = f.ask({L"ro"});
        in.readonly = true;
        const Result forced = f.run(build_plan(in, f.why));
        check("delfs/permanent-readonly-forced", forced.state == "completed" && !f.has(L"ro") && f.has(L"ro2") &&
              (GetFileAttributesW(f.at(L"ro2").c_str()) & FILE_ATTRIBUTE_READONLY), first_fail(forced));
        auto h = f.plan({L"hi", L"ro2"});
        in = f.ask({L"hi"});
        in.hidden = true;
        const bool skipped = h && h->skipped_hidden == 1 && first_block(h, f.why) == "nothing-to-delete";
        check("delfs/permanent-hidden-skip", skipped && f.run(build_plan(in, f.why)).state == "completed" && !f.has(L"hi"));
        in = f.ask({L"sy"});
        in.system = true;
        auto s = build_plan(in, f.why);
        const bool asks = s && s->need_paths().size() == 1 && confirm_refusal(*s, {"DELETE", 0, {}}) == "confirm-path-required";
        check("delfs/permanent-system-needs-confirm", first_block(f.plan({L"sy"}), f.why) == "nothing-to-delete" && asks && f.has(L"sy"));
        f.scan();
        check("delfs/recycle-skipped-inside", first_block(f.plan({L"d"}, Mode::recycle), f.why) == "recycle-skipped-inside" && f.has(L"d\\ro"));
    }
    {
        Place f(L"busy");
        f.file(L"used");
        f.file(L"free");
        f.folder(L"d");
        f.folder(L"d\\deep");
        f.file(L"d\\deep\\used");
        f.file(L"d\\deep\\free");
        f.file(L"d\\side");
        f.scan();
        HANDLE a = CreateFileW(f.at(L"used").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        HANDLE b = CreateFileW(f.at(L"d\\deep\\used").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        auto p = f.plan({L"used", L"free", L"d"});
        const bool warned = p && p->items[0].warnings == std::vector<std::string>{"file-in-use"};
        const Result r = f.run(p);
        CloseHandle(a);
        CloseHandle(b);
        check("delfs/permanent-in-use-reported", warned && r.state == "partial" && f.has(L"used") && !f.has(L"free") &&
              first_fail(r) == "file-in-use" && f.has(L"d\\deep\\used") && !f.has(L"d\\side"), first_fail(r));
        bool top_named = false;
        for (const Failure& x : r.failures) top_named = top_named || (x.code == "dir-not-empty" && x.path == f.at(L"d"));
        check("delfs/permanent-adds-up", p && top_named && r.done.items + r.failed == p->totals.items && r.done.items == 3 && r.failed == 4,
              num(r.done.items) + " + " + num(r.failed));
    }
    {
        Place f(L"acl");
        f.folder(L"d");
        f.file(L"d\\no");
        f.file(L"yes");
        f.scan();
        const bool set = set_acl(f.at(L"d\\no"), L"D:P(D;;SD;;;WD)(A;;FA;;;WD)") && set_acl(f.at(L"d"), L"D:P(D;;0x40;;;WD)(A;;FA;;;WD)");
        const Result r = f.run(f.plan({L"d\\no", L"yes"}));
        const bool kept = f.has(L"d\\no");
        set_acl(f.at(L"d"), L"D:P(A;;FA;;;WD)");
        set_acl(f.at(L"d\\no"), L"D:P(A;;FA;;;WD)");
        check("delfs/permanent-acl-denied-reported", set && r.state == "partial" && first_fail(r) == "access-denied" && kept && !f.has(L"yes"),
              first_fail(r));
    }
    {
        Place f(L"race");
        f.folder(L"d");
        f.file(L"d\\1");
        f.folder(L"e");
        f.file(L"e\\1");
        f.file(L"x", 10, 'o');
        f.scan();
        f.between = [&] { f.file(L"d\\late"); };
        const Result r = f.run(f.plan({L"d"}));
        check("delfs/permanent-dir-not-empty", r.state == "failed" && first_fail(r) == "changed-since-preview" && f.has(L"d\\late") &&
              f.has(L"d\\1") && r.done.items == 0, first_fail(r));
        f.between = [&] {
            MoveFileW(f.at(L"x").c_str(), f.at(L"moved").c_str());
            f.file(L"x", 10, 'n');
        };
        const Result s = f.run(f.plan({L"x"}));
        check("delfs/permanent-toctou-identity", s.state == "failed" && first_fail(s) == "changed-since-preview" &&
              f.text(L"x") == std::string(10, 'n') && f.text(L"moved") == std::string(10, 'o'), first_fail(s));
        f.between = nullptr;
        f.scan();
        auto p = f.plan({L"e", L"x"});
        f.file(L"e\\2");
        const bool all_or_none = f.run(p).state == "refused" && f.why.code == "changed-since-preview" && f.why.added == 1;
        check("delfs/changed-after-preview-stops-all", all_or_none && f.has(L"x") && f.has(L"e\\1"), f.why.code);
        f.scan();
        auto q = f.plan({L"x"});
        MoveFileW(f.at(L"x").c_str(), f.at(L"y").c_str());
        f.file(L"x", 10, 'n');
        check("delfs/replaced-after-preview", f.run(q).state == "refused" && f.has(L"x") && f.has(L"y"));
    }
    {
        Place f(L"names");
        std::wstring deep = L"long";
        f.folder(deep);
        for (int i = 0; i < 8; ++i) {
            deep += L"\\" + std::wstring(60, (wchar_t)(L'a' + i));
            f.folder(deep);
        }
        f.file(deep + L"\\end.txt");
        f.folder(L"odd");
        for (const wchar_t* n : {L"odd\\trailing dot.", L"odd\\trailing space ", L"odd\\nul", L"odd\\\u00fcml\u00e4ut \u4e2d\u6587", L"odd\\a'b&c"}) f.file(n);
        f.scan();
        auto r = f.plan({L"long"}, Mode::recycle);
        check("delfs/recycle-path-too-long", first_block(r, f.why) == "recycle-path-too-long" && f.has(deep));
        const Result l = f.run(f.plan({L"long"}));
        check("delfs/permanent-long-path", l.state == "completed" && l.done.items == 10 && !f.has(L"long"), first_fail(l));
        const Result o = f.run(f.plan({L"odd\\trailing dot.", L"odd"}));
        check("delfs/permanent-odd-names", o.state == "completed" && o.done.items == 6 && !f.has(L"odd"), first_fail(o) + " " + f.why.code);
        f.file(L"Mixed Case Name.txt");
        BuildInput in;
        in.targets = {{f.dir + L"\\MIXED case name.TXT", Entry::kNone}};
        in.roots = &f.roots;
        in.mode = Mode::permanent;
        in.limits = f.limits;
        auto c = build_plan(in, f.why);
        check("delfs/command-line-spelling", c && c->blockers.empty() && c->items[0].path == f.at(L"Mixed Case Name.txt"), first_block(c, f.why));
        in.targets = {{L"C:\\Windows\\notepad.exe", Entry::kNone}};
        const std::string outside = first_block(build_plan(in, f.why), f.why);
        in.targets = {{f.at(L"nothing here"), Entry::kNone}};
        check("delfs/outside-or-missing", outside == "bad-path" && first_block(build_plan(in, f.why), f.why) == "not-found", outside);
    }
    {
        Place f(L"cancel");
        for (int i = 0; i < 4; ++i) f.file(std::to_wstring(i));
        f.folder(L"d");
        for (int i = 0; i < 50; ++i) f.file(L"d\\" + std::to_wstring(i));
        f.scan();
        f.between = [&] { f.progress.cancel = true; };
        const Result none = f.run(f.plan({L"0", L"d"}));
        check("delfs/cancel-before-first", none.state == "cancelled" && none.done.items == 0 && f.has(L"0") && f.has(L"d\\49"));
        f.progress.cancel = false;
        f.between = nullptr;
        // The stand-in cancels after its second item, the way a click would.
        const auto move = f.shell.move;
        f.shell.move = [&](const std::wstring& p, const std::function<bool()>& same, const std::atomic<bool>& c) {
            const MoveOutcome m = move(p, same, c);
            if (f.binned.size() == 2) f.progress.cancel = true;
            return m;
        };
        const Result r = f.run(f.plan({L"0", L"1", L"2", L"3"}, Mode::recycle));
        check("delfs/recycle-cancel", r.state == "cancelled" && r.done.items == 2 && !f.has(L"1") && f.has(L"2") && f.has(L"3") &&
              r.removed.size() == 2, r.state);
    }

    // --------------------------------- the Recycle Bin, with a stand-in
    {
        Place f(L"bin");
        f.folder(L"d");
        f.file(L"d\\x", 5000);
        for (const wchar_t* n : {L"a", L"b", L"c"}) f.file(n, 3000);
        f.scan();
        auto p = f.plan({L"a", L"d"}, Mode::recycle);
        const bool receipt = p && p->freed == 0 && p->totals.items == 3 && !p->need_word() &&
                             std::find(p->warnings.begin(), p->warnings.end(), "recycle-frees-nothing") != p->warnings.end();
        const Account who = token_account();
        check("delete/confirm-recycle-receipt", receipt && who.sid.rfind("S-1-", 0) == 0 && !who.name.empty());
        const Result r = f.run(p);
        check("delfs/recycle-moves", r.state == "completed" && f.binned.size() == 2 && r.done.items == 3 && r.freed == 0 && !f.has(L"d"), first_fail(r));

        f.move_code = "recycle-refused-by-shell";
        const Result refused = f.run(f.plan({L"b"}, Mode::recycle));
        check("delete/confirm-recycle-not-permanent", refused.state == "failed" && f.has(L"b") && refused.done.items == 0);
        // Windows says it is gone, and it is not.
        f.move_code = "recycle-not-in-bin";
        const Result still = f.run(f.plan({L"b"}, Mode::recycle));
        check("delfs/recycle-still-there", still.state == "failed" && first_fail(still) == "recycle-refused-by-shell" && f.has(L"b") &&
              still.removed.empty(), first_fail(still));
        f.move_code.clear();
        const auto move = f.shell.move;
        // It is gone and not in the bin: a failure that says so, with any answer.
        std::string told;
        for (const char* answer : {"", "recycle-not-in-bin", "recycle-refused-by-shell", "access-denied"})
            for (const wchar_t* n : {L"gone", L"gone2"}) {
                f.file(n, 3000);
                if (n[4]) CreateHardLinkW(f.at(L"other").c_str(), f.at(n).c_str(), nullptr);
                f.scan();
                f.shell.move = [&](const std::wstring& path, const std::function<bool()>&, const std::atomic<bool>&) {
                    DeleteFileW(path.c_str());
                    return MoveOutcome{answer, "not this text"};
                };
                const Result lost = f.run(f.plan({n}, Mode::recycle));
                if (lost.state != "failed" || first_fail(lost) != "recycle-not-in-bin" || lost.removed.size() != 1 || lost.done.items ||
                    lost.failures[0].message.find("not in the Recycle Bin") == std::string::npos)
                    told += std::string(answer) + ": " + lost.state + " " + first_fail(lost) + "; ";
                DeleteFileW(f.at(L"other").c_str());
            }
        check("delfs/recycle-not-in-bin-is-a-failure", told.empty(), told);
        // And the other way round: it is in the bin, whatever the answer was.
        f.file(L"moved", 3000);
        f.scan();
        f.shell.move = [&](const std::wstring& path, const std::function<bool()>& same, const std::atomic<bool>& c) {
            move(path, same, c);
            return MoveOutcome{"shell-not-responding", {}};
        };
        const Result late = f.run(f.plan({L"moved"}, Mode::recycle));
        check("delfs/recycle-late-answer", late.state == "completed" && late.done.items == 1 && !f.has(L"moved"), first_fail(late));
        f.shell.move = move;
        f.scan();
        f.shell.move = [&](const std::wstring& path, const std::function<bool()>& same, const std::atomic<bool>& c) {
            return path == f.at(L"c") ? MoveOutcome{"access-denied", {}} : move(path, same, c);
        };
        const Result part = f.run(f.plan({L"b", L"c"}, Mode::recycle));
        check("delfs/recycle-shell-seam-partial", part.state == "partial" && part.done.items == 1 && part.failed == 1 && f.has(L"c"));
        f.shell.move = [](const std::wstring&, const std::function<bool()>&, const std::atomic<bool>&) { return MoveOutcome{}; };
        check("delfs/recycle-lie-is-found", first_fail(f.run(f.plan({L"c"}, Mode::recycle))) == "verify-failed" && f.has(L"c"));
        f.bin = {"", 1000000, 1001000};
        check("delfs/recycle-preflight-capacity", first_block(f.plan({L"c"}, Mode::recycle), f.why) == "recycle-capacity" && f.has(L"c"));
        // A file with a hole takes almost no room on the disk. Windows looks at its length.
        f.file(L"hole", 10);
        const uint64_t length = 50ull << 20;
        {
            HANDLE h = CreateFileW(f.at(L"hole").c_str(), GENERIC_WRITE, 7, nullptr, OPEN_EXISTING, 0, nullptr);
            DWORD n = 0;
            LARGE_INTEGER to;
            to.QuadPart = (LONGLONG)length;
            DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &n, nullptr);
            SetFilePointerEx(h, to, nullptr, FILE_BEGIN);
            SetEndOfFile(h);
            CloseHandle(h);
        }
        f.scan();
        f.bin = {"", 0, length - 1};
        auto hole = f.plan({L"hole"}, Mode::recycle);
        const bool too_long = first_block(hole, f.why) == "recycle-capacity" && hole && hole->totals.alloc < length;
        f.bin = {"", 0, length};
        check("delfs/recycle-capacity-is-length", too_long && first_block(f.plan({L"hole"}, Mode::recycle), f.why).empty() && f.has(L"hole"));
        f.bin = {"recycle-unavailable", 0, 0};
        auto off = f.plan({L"c"}, Mode::recycle);
        check("delfs/recycle-off-is-refused", first_block(off, f.why) == "recycle-unavailable" && f.run(off).state == "refused" && f.has(L"c") &&
              first_block(f.plan({L"c"}), f.why).empty());
        BuildInput in = f.ask({L"c"}, Mode::recycle);
        in.shell = nullptr;
        check("delfs/recycle-needs-a-shell", first_block(build_plan(in, f.why), f.why) == "recycle-unavailable");
        in = f.ask({L"c"});
        in.targets[0] = {L"\\\\localhost\\c$\\x", 1};
        const std::string share = first_block(build_plan(in, f.why), f.why);
        in.limits.only_under.clear();
        std::wstring other;
        for (wchar_t d = L'Z'; d > L'C' && other.empty(); --d)
            if (GetDriveTypeW((std::wstring(1, d) + L":\\").c_str()) == DRIVE_NO_ROOT_DIR) other = std::wstring(1, d) + L":\\x";
        in.targets[0] = {other, f.node(L"c")};
        const bool no_drive = first_block(build_plan(in, f.why), f.why) != "";
        check("delfs/recycle-preflight-volume-type", share == "not-local-fixed-disk" && no_drive, share);
    }
    if (!delete_api_selftest(report)) all = false;
    if (!delete_cli_selftest(report)) all = false;
    return all;
}

} // namespace volundex::del
