// Volundex - Admin mode and deleting over the HTTP API
// SPDX-License-Identifier: Apache-2.0
#include "api_delete.h"
#include "api.h"
#include "audit.h"
#include "jsonread.h"

#include <algorithm>
#include <condition_variable>
#include <thread>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace volundex {
using namespace del;

namespace {
void answer(Response& res, const Json& j, int status = 200) {
    res.status = status;
    res.content_type = "application/json; charset=utf-8";
    res.headers["Cache-Control"] = "no-store";
    res.body = j.out;
}
std::string admin_header(const Request& req) {
    const auto it = req.headers.find("x-volundex-admin");
    return it == req.headers.end() ? std::string() : it->second;
}
[[maybe_unused]] bool flag(const JsonValue& v, const char* key, bool& bad) {
    const JsonValue* f = v.find(key);
    if (!f) return false;
    if (f->type != JsonValue::Bool) bad = true;
    return f->type == JsonValue::Bool && f->b;
}
[[maybe_unused]] std::string text(const JsonValue& v, const char* key) {
    const JsonValue* f = v.find(key);
    return f && f->type == JsonValue::Str ? f->s : std::string();
}
// A whole number from 0 to 2^53, or `bad`.
[[maybe_unused]] uint64_t whole(const JsonValue* f, bool& bad) {
    if (!f) return 0;
    if (f->type != JsonValue::Num || f->num < 0 || f->num > 9007199254740992.0 || f->num != (double)(uint64_t)f->num) {
        bad = true;
        return 0;
    }
    return (uint64_t)f->num;
}
}

struct DeleteApi::Impl {
    struct Job {
        std::string id, scan;
        std::shared_ptr<Plan> plan;
        Progress progress;
        uint64_t started = 0;
        std::mutex mu;                               // guards what follows
        std::condition_variable moved;               // the state is another one
        std::string state = "checking";              // checking, deleting, then an end
        Refusal why;
        Result result;
        std::string new_scan;
        bool scan_lost = false;
        uint64_t last_beat = 0, beat_at = 0;
        bool ended() const { return state != "checking" && state != "deleting"; }
    };

    Gate gate;
    std::string token;
    std::shared_ptr<DeleteSeams> seams;
    AdminMode admin;
    PlanStore plans;
    std::mutex mu;                                   // guards jobs, running, preview_cancel
    std::vector<std::shared_ptr<Job>> jobs;
    std::shared_ptr<Job> running;
    std::condition_variable idle;
    std::mutex preview_mu;                           // one preview at a time
    std::shared_ptr<std::atomic<bool>> preview_cancel;
    std::once_flag who_once;
    Account who_;

    uint64_t now() const { return seams && seams->clock ? seams->clock() : awake_ms(); }
    const Account& who() {
#if defined(_WIN32)
        std::call_once(who_once, [this] { who_ = token_account(); });
#endif
        return who_;
    }
    Limits limits() const { return seams ? seams->limits : Limits(); }

    void audit(const char* action, const Request* req, int status, const std::string& detail) {
        AuditEvent e;
        e.action = action;
        e.method = req ? req->method : "JOB";
        e.path = req ? req->path : "/api/v1/delete";
        e.status = status;
        e.remote = req ? req->remote : "local";
        e.op = who().sid;
        e.detail = detail;
        audit_emit(e, token);
    }
    void refuse(const Request& req, Response& res, const Refusal& why) {
        Json j;
        j.obj();
        refusal_json(j, why);
        j.end_obj();
        answer(res, j, code_info(why.code).http);
        audit("delete.refused", &req, res.status, "code=" + why.code);
    }
    void refuse(const Request& req, Response& res, const std::string& code) {
        Refusal w;
        w.code = code;
        refuse(req, res, w);
    }

    // The gates are asked again for every request, not only when Admin mode
    // goes on. A delete that is running keeps the session alive.
    bool let_in(const Request& req, Response& res) {
        std::string code = gate_refusal(gate);
        if (code.empty()) {
            {
                std::lock_guard<std::mutex> g(mu);
                if (running) admin.touch(now());
            }
            code = admin.check(admin_header(req), now());
        }
        if (code.empty()) return true;
        refuse(req, res, code);
        return false;
    }
    bool body(const Request& req, Response& res, JsonValue& v) {
        JsonReader r(req.body);
        if (r.run(v) && v.type == JsonValue::Obj) return true;
        Refusal w;
        w.code = "bad-request";
        w.message = "The request is not a JSON object. " + r.err();
        refuse(req, res, w);
        return false;
    }

    void facts(Json& j) {
        const std::string code = gate_refusal(gate);
        j.key("available").v(code.empty()).key("reason").v(code);
        j.key("canRecycle").v(code.empty()).key("canPermanent").v(code.empty() && gate.allow_permanent);
        j.key("idleMs").v((unsigned long long)AdminMode::kIdleMs);
        j.key("account").v(code.empty() ? who().name : std::string());
        j.key("sameAccount").v(!code.empty() || who().desktop);
    }

    // ------------------------------------------------------ Admin mode
    void mode_get(const Request& req, Response& res) {
        {
            std::lock_guard<std::mutex> g(mu);
            if (running) admin.touch(now());
        }
        // A page that was loaded again has lost the token. The session it had
        // ends here, instead of staying open for nobody.
        const bool on = gate_refusal(gate).empty() && admin.check(admin_header(req), now()).empty();
        if (!on) admin.disable();
        Json j;
        j.obj();
        facts(j);
        j.key("enabled").v(on).key("leftMs").v((unsigned long long)(on ? admin.left_ms(now()) : 0)).end_obj();
        answer(res, j);
    }
    void mode_post(const Request& req, Response& res) {
        JsonValue v;
        if (!body(req, res, v)) return;
        const JsonValue* on = v.find("enable");
        if (!on || on->type != JsonValue::Bool) { refuse(req, res, "bad-request"); return; }
        Json j;
        if (!on->b) {
            admin.disable();
            plans.drop_all();
            audit("admin.off", &req, 200, "");
            j.obj().key("enabled").v(false).end_obj();
            answer(res, j);
            return;
        }
        if (const std::string code = gate_refusal(gate); !code.empty()) { refuse(req, res, code); return; }
        const std::string t = admin.enable(now());
        plans.drop_all();
        if (t.empty()) { refuse(req, res, "io-error"); return; }
        audit("admin.on", &req, 200, "minutes=10");
        j.obj().key("enabled").v(true).key("token").v(t);
        j.key("leftMs").v((unsigned long long)admin.left_ms(now()));
        facts(j);
        j.end_obj();
        answer(res, j);
    }
    void recycle_bin(const Request& req, Response& res) {
        if (!let_in(req, res)) return;
#if defined(_WIN32)
        // Explorer shows the bin of whoever is signed in. In the other case that
        // would be the wrong one, and empty.
        if (!who().desktop) { refuse(req, res, "recycle-other-account"); return; }
        if (!seams && !open_recycle_bin()) { refuse(req, res, "io-error"); return; }
#endif
        Json j;
        j.obj().key("opened").v(true).end_obj();
        answer(res, j);
    }

    // --------------------------------------------------------- preview
#if defined(_WIN32)
    ShellOps shell() const { return seams && seams->shell.move ? seams->shell : windows_shell(); }

    static ScanView view_of(const ScanJob& s) {
        ScanView v;
        v.tree = &s.tree;
        v.index_scan = s.engine_used == "mft";
        // Reading the index counts Windows' own metafiles as left out.
        v.filtered = !s.req.excludes.empty() || !s.req.exclude_query.empty() || s.req.include_only.any() ||
                     (!v.index_scan && s.stats.filtered.load() != 0);
        v.depth_capped = s.stats.depth_stops.load() != 0 || s.res.depth_capped;
        v.follow_links = s.req.follow_reparse;
        v.with_meta = s.req.include_meta;
        return v;
    }
    // A scan that is reading here would see half of it.
    static bool scan_reads(const std::vector<std::wstring>& paths) {
        for (const auto& s : ScanRegistry::instance().list()) {
            if (s->state.load() != 0) continue;
            for (const std::wstring& p : paths)
                if (path_inside(p, s->path) || path_inside(s->path, p)) return true;
        }
        return false;
    }

    void preview(const Request& req, Response& res) {
        if (!let_in(req, res)) return;
        JsonValue v;
        if (!body(req, res, v)) return;
        BuildInput in;
        bool bad = false;
        const std::string mode = text(v, "mode"), scan = text(v, "scan");
        if (mode == "permanent") in.mode = Mode::permanent;
        else if (mode != "recycle") bad = true;
        in.readonly = flag(v, "includeReadOnly", bad);
        in.hidden = flag(v, "includeHidden", bad);
        in.system = flag(v, "includeSystem", bad);
        const JsonValue* nodes = v.find("nodes");
        if (!nodes || nodes->type != JsonValue::Arr) bad = true;
        if (bad) { refuse(req, res, "bad-request"); return; }
        if (const std::string code = gate_refusal(gate, in.mode == Mode::permanent); !code.empty()) {
            refuse(req, res, code);
            return;
        }
        const std::shared_ptr<ScanJob> s = ScanRegistry::instance().get(scan);
        if (!s) { refuse(req, res, "scan-not-found"); return; }
        if (s->state.load() != 1) { refuse(req, res, "scan-not-complete"); return; }
        if (s->engine_used != "walk" && s->engine_used != "mft") { refuse(req, res, "snapshot-view"); return; }
        if (nodes->items.empty()) { refuse(req, res, "empty-selection"); return; }
        in.limits = limits();
        if (nodes->items.size() > in.limits.max_items) { refuse(req, res, "too-many-items"); return; }
        std::vector<std::wstring> paths;
        for (const JsonValue& n : nodes->items) {
            const uint64_t id = whole(&n, bad);
            if (bad || id >= s->tree.nodes.size()) { refuse(req, res, bad ? "bad-request" : "node-not-found"); return; }
            Target t;
            t.node = (uint32_t)id;
            t.path = utf8_to_wide(s->tree.path_of(t.node));
            paths.push_back(t.path);
            in.targets.push_back(std::move(t));
        }
        if (scan_reads(paths)) { refuse(req, res, "scan-active"); return; }

        // Whoever asks again does not wait for the answer before.
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> g(mu);
            if (running) { refuse(req, res, "delete-busy"); return; }
            if (preview_cancel) preview_cancel->store(true);
            preview_cancel = cancel;
        }
        std::lock_guard<std::mutex> one(preview_mu);
        const ScanView view = view_of(*s);
        const Roots roots = system_roots();
        const ShellOps ops = shell();
        in.scan = &view;
        in.roots = &roots;
        in.shell = &ops;
        in.cancel = cancel.get();
        Refusal why;
        const std::shared_ptr<Plan> p = build_plan(in, why);
        if (!p) { refuse(req, res, why); return; }
        p->scan = scan;
        admin.touch(now());
        const uint64_t gen = admin.generation();
        Json j;
        j.obj();
        if (p->blockers.empty()) {
            j.key("planId").v(plans.add(p, now(), gen));
            j.key("planMs").v((unsigned long long)PlanStore::kGoodForMs);
        }
        j.key("scan").v(scan);
        plan_json(j, *p, who());
        ULARGE_INTEGER avail{};
        if (!p->items.empty() && GetDiskFreeSpaceExW(p->items[0].path.substr(0, 3).c_str(), &avail, nullptr, nullptr))
            j.key("volume").v(wide_to_utf8(p->items[0].path.substr(0, 2))).key("volumeFree").v((unsigned long long)avail.QuadPart);
        // What stands in the way decides the status; the plan comes along, so
        // that the page can show all of it.
        if (!p->blockers.empty()) refusal_json(j, p->blockers[0]);
        j.key("leftMs").v((unsigned long long)admin.left_ms(now())).end_obj();
        answer(res, j, p->blockers.empty() ? 200 : code_info(p->blockers[0].code).http);
        audit("delete.preview", &req, res.status, detail(*p, "") + " blockers=" + std::to_string(p->blockers.size()));
    }

    // Which scan, how and how much. Never a name or a path from the scan.
    static std::string detail(const Plan& p, const std::string& job) {
        return "scan=" + p.scan + (job.empty() ? "" : " job=" + job.substr(0, 8)) + " mode=" + mode_name(p.mode) +
               " items=" + std::to_string(p.totals.items) + " files=" + std::to_string(p.totals.files) + " dirs=" +
               std::to_string(p.totals.dirs) + " bytes=" + std::to_string(p.totals.bytes) + " elevated=1 admin=1";
    }

    // --------------------------------------------------------- execute
    void execute(const Request& req, Response& res, const std::shared_ptr<DeleteApi>& self) {
        if (!let_in(req, res)) return;
        JsonValue v;
        if (!body(req, res, v)) return;
        bool bad = false;
        std::string code;
        const std::string id = text(v, "planId");
        const std::shared_ptr<Plan> p = plans.find(id, now(), admin.generation(), code);
        if (!p) { refuse(req, res, code); return; }
        const uint64_t items = whole(v.find("items"), bad);
        Confirm c;
        c.word = text(v, "confirm");
        c.count = whole(v.find("confirmCount"), bad);
        if (const JsonValue* list = v.find("confirmPaths")) {
            if (list->type != JsonValue::Arr) bad = true;
            for (const JsonValue& s : list->items) {
                if (s.type != JsonValue::Str) bad = true;
                c.paths.push_back(s.s);
            }
        }
        if (bad) { refuse(req, res, "bad-request"); return; }
        code = match_refusal(*p, text(v, "scan"), text(v, "mode"), items);
        if (code.empty()) code = gate_refusal(gate, p->mode == Mode::permanent);
        if (code.empty()) code = confirm_refusal(*p, c);       // a wrong word leaves the plan as it is
        if (code.empty() && !ScanRegistry::instance().get(p->scan)) code = "scan-not-found";
        std::vector<std::wstring> paths;
        for (const Item& i : p->items) paths.push_back(i.path);
        if (code.empty() && scan_reads(paths)) code = "scan-active";
        if (!code.empty()) { refuse(req, res, code); return; }

        auto job = std::make_shared<Job>();
        job->id = random_key();
        job->plan = p;
        job->scan = p->scan;
        job->started = job->beat_at = now();
        {
            std::lock_guard<std::mutex> g(mu);
            if (running) code = "delete-busy";
            else if (!plans.take(id)) code = "plan-consumed";
            else {
                running = job;
                jobs.push_back(job);
                if (jobs.size() > 20) jobs.erase(jobs.begin());
            }
        }
        if (!code.empty()) { refuse(req, res, code); return; }
        admin.touch(now());
        audit("delete.begin", &req, 202, detail(*p, job->id));
        std::thread([self, job] { self->d_->work(job); }).detach();
        // The last check is mostly done at once. Whoever waits for it gets the
        // "no" as the answer, not only from the job.
        std::unique_lock<std::mutex> g(job->mu);
        job->moved.wait_for(g, std::chrono::milliseconds(1500), [&] { return job->state != "checking"; });
        Json j;
        j.obj().key("id").v(job->id).key("state").v(job->state);
        if (job->state == "refused") {
            refusal_json(j, job->why);
            j.end_obj();
            answer(res, j, code_info(job->why.code).http);
            return;
        }
        j.key("total").v((unsigned long long)p->totals.items).key("leftMs").v((unsigned long long)admin.left_ms(now())).end_obj();
        answer(res, j, 202);
    }

    void work(const std::shared_ptr<Job>& job) {
        const Plan& p = *job->plan;
        std::string state = "failed", new_scan;
        bool scan_lost = false;
        Refusal why;
        Result r;
        try {
            Run run(job->plan, limits());
            if (!run.check(system_roots(), why)) state = "refused";
            else {
                {
                    std::lock_guard<std::mutex> g(job->mu);
                    job->state = "deleting";
                }
                job->moved.notify_all();
                r = run.go(shell(), job->progress);
                state = r.state;
            }
        } catch (...) {                              // out of memory
            state = "failed";
            why.code = "io-error";
        }
        if (!r.removed.empty()) {
            try {
                new_scan = ScanRegistry::instance().without(job->scan, r.removed, r.touched, r.done.items);
            } catch (...) {}
            // Better no scan than one that still shows what is gone.
            scan_lost = new_scan.empty();
            if (scan_lost) ScanRegistry::instance().remove(job->scan);
        }
        const std::string sum = " job=" + job->id.substr(0, 8) + " mode=" + mode_name(p.mode) + " result=" + state +
                                " deleted=" + std::to_string(r.done.items) + " bytes=" + std::to_string(r.done.bytes) +
                                " failed=" + std::to_string(r.failed) +
                                (state == "refused" ? " code=" + why.code
                                 : r.failures.empty() ? std::string() : " code=" + r.failures[0].code);
        audit(state == "completed" ? "delete.complete" : state == "cancelled" ? "delete.cancelled"
              : state == "refused" ? "delete.refused" : "delete.failed", nullptr, state == "completed" ? 200 : 409,
              "scan=" + p.scan + sum);
        admin.touch(now());
        {
            std::lock_guard<std::mutex> g(job->mu);
            job->why = why;
            job->result = std::move(r);
            job->new_scan = new_scan;
            job->scan_lost = scan_lost;
            job->state = state;
        }
        job->moved.notify_all();
        std::lock_guard<std::mutex> g(mu);
        running.reset();
        idle.notify_all();
    }
#endif

    std::shared_ptr<Job> find(const std::string& id) {
        std::lock_guard<std::mutex> g(mu);
        for (const auto& x : jobs)
            if (x->id == id) return x;
        return nullptr;
    }
    // The number of a job is as hard to guess as a token, so the access token is
    // enough here: looking at a delete or stopping it is never the risky part.
    void job_route(const Request& req, Response& res) {
        std::string id = req.path.substr(std::string("/api/v1/delete/").size());
        const bool cancel = id.size() > 7 && id.compare(id.size() - 7, 7, "/cancel") == 0;
        if (cancel) id.resize(id.size() - 7);
        const std::shared_ptr<Job> job = find(id);
        if (!job || cancel != (req.method == "POST")) { refuse(req, res, "job-not-found"); return; }
        std::lock_guard<std::mutex> g(job->mu);
        Json j;
        j.obj().key("id").v(job->id);
        if (cancel) {
            if (job->ended()) { refuse(req, res, "job-finished"); return; }
            job->progress.cancel = true;
            j.key("cancelling").v(true).end_obj();
            answer(res, j, 202);
            return;
        }
        const uint64_t beat = job->progress.beat.load() + job->progress.done.load(), t = now();
        if (beat != job->last_beat) {
            job->last_beat = beat;
            job->beat_at = t;
        }
        j.key("state").v(job->state).key("mode").v(mode_name(job->plan->mode)).key("scan").v(job->scan);
        j.key("total").v((unsigned long long)job->plan->totals.items);
        j.key("count").v((unsigned long long)job->progress.done.load());
        j.key("bytes").v((unsigned long long)job->progress.bytes.load());
        j.key("cancelling").v(job->progress.cancel.load());
        if (job->ended()) {
            j.key("newScan").v(job->new_scan).key("scanLost").v(job->scan_lost);
            if (job->why) refusal_json(j, job->why);
            j.key("result").obj();
            result_json(j, job->result, job->plan->mode, who());
            j.end_obj();
        } else {
            j.key("quietMs").v((unsigned long long)(t - job->beat_at));
        }
        j.end_obj();
        answer(res, j);
    }
};

DeleteApi::DeleteApi(const Gate& gate, const std::string& token, std::shared_ptr<DeleteSeams> seams)
    : d_(std::make_unique<Impl>()) {
    d_->gate = gate;
    d_->token = token;
    d_->seams = std::move(seams);
}
DeleteApi::~DeleteApi() = default;

void DeleteApi::meta(Json& j) {
    j.key("admin").obj();
    d_->facts(j);
    j.end_obj();
}

bool DeleteApi::busy_in(const std::wstring& path) {
    std::shared_ptr<Impl::Job> job;
    {
        std::lock_guard<std::mutex> g(d_->mu);
        job = d_->running;
    }
    if (!job) return false;
    for (const Item& i : job->plan->items)
        if (path_inside(i.path, path) || path_inside(path, i.path)) return true;
    return false;
}

void DeleteApi::stop(unsigned wait_ms) {
    std::unique_lock<std::mutex> g(d_->mu);
    if (!d_->running) return;
    d_->running->progress.cancel = true;
    d_->idle.wait_for(g, std::chrono::milliseconds(wait_ms), [this] { return !d_->running; });
}

void DeleteApi::register_routes(HttpServer& srv, const Wrap& auth, const std::shared_ptr<DeleteApi>& self) {
    // Whole paths before "/api/v1/delete/": the server takes the first that fits.
    srv.route("GET", "/api/v1/admin/mode", auth([self](const Request& q, Response& r) { self->d_->mode_get(q, r); }));
    srv.route("POST", "/api/v1/admin/mode", auth([self](const Request& q, Response& r) { self->d_->mode_post(q, r); }));
    srv.route("POST", "/api/v1/admin/recycle-bin", auth([self](const Request& q, Response& r) { self->d_->recycle_bin(q, r); }));
#if defined(_WIN32)
    srv.route("POST", "/api/v1/delete/preview", auth([self](const Request& q, Response& r) { self->d_->preview(q, r); }));
    srv.route("POST", "/api/v1/delete", auth([self](const Request& q, Response& r) { self->d_->execute(q, r, self); }));
#else
    for (const char* p : {"/api/v1/delete/preview", "/api/v1/delete"})
        srv.route("POST", p, auth([self](const Request& q, Response& r) { self->d_->refuse(q, r, "admin-mode-unsupported"); }));
#endif
    srv.route("GET", "/api/v1/delete/", auth([self](const Request& q, Response& r) { self->d_->job_route(q, r); }));
    srv.route("POST", "/api/v1/delete/", auth([self](const Request& q, Response& r) { self->d_->job_route(q, r); }));
}

} // namespace volundex
