// Volundex - `volundex delete`: the command line side of delete.h
// SPDX-License-Identifier: Apache-2.0
//
// It works on the paths that are named and on nothing else: no wildcards, no
// queries, no scan. Everything is read first, shown, confirmed, and compared
// with the disk once more before the first thing goes.
#include "cli.h"

#include <io.h>

#include <algorithm>

namespace volundex::cli {
using namespace del;

namespace {
const char* const kDeleteHelp =
    "\nUsage: volundex delete <path>... [options]\n"
    "\n"
    "Move the named files and folders to the Recycle Bin, or delete them\n"
    "permanently. Nothing is deleted without --admin-mode, and Volundex itself\n"
    "must be started as administrator: it never raises its own rights.\n"
    "\n"
    "  <path>...              what to delete. A folder means the folder and\n"
    "                         everything in it. No wildcards.\n"
    "  --admin-mode           allow this one command to delete. Not saved and not\n"
    "                         kept for the next command\n"
    "  --permanent            delete permanently instead of moving to the Recycle\n"
    "                         Bin. Needs --confirm DELETE, and --confirm-count or\n"
    "                         --confirm-path when the preview asks for them\n"
    "  --dry-run              show what would happen and change nothing. Works\n"
    "                         without --admin-mode and without administrator rights\n"
    "  --yes                  do not ask before moving to the Recycle Bin. It\n"
    "                         never confirms a permanent delete, and never\n"
    "                         stands for --confirm-path\n"
    "  --confirm DELETE       the word that confirms --permanent\n"
    "  --confirm-count N      the number of items, for more than 100 items or more\n"
    "                         than 1 GiB\n"
    "  --confirm-path PATH    the full path of an important place, such as a user\n"
    "                         profile or Program Files, also for the Recycle\n"
    "                         Bin. Once for each path\n"
    "  --force-readonly       include read-only items\n"
    "  --force-hidden         include hidden items\n"
    "  --force-system         include system files\n"
    "                         Without these such items stay where they are, and the\n"
    "                         preview counts them\n"
    "  --json [FILE]          the preview or the result as JSON, to the screen or to\n"
    "                         a new file. Never asks a question\n"
    "  --quiet                no preview and no progress, only the result and errors\n"
    "  --help                 this text\n"
    "\n"
    "Always refused\n"
    "  Network and removable drives, and drives that are not NTFS. The root of a\n"
    "  drive, C:\\Windows and everything in it, Boot, EFI, Recovery, System Volume\n"
    "  Information, $Recycle.Bin, and the page and hibernation files. A folder that\n"
    "  holds a link to another place. A link itself can be deleted; what it points\n"
    "  to stays. Anything that changed after the preview.\n"
    "\n"
    "How it asks\n"
    "  In a terminal you see the preview and type \"recycle\", or DELETE for a\n"
    "  permanent delete. Anything else cancels. Without a terminal, or with --json,\n"
    "  nothing is asked: pass --yes for the Recycle Bin, or --confirm DELETE.\n"
    "\n"
    "The Recycle Bin frees no space until it is emptied. A permanent delete cannot\n"
    "be undone, and it does not wipe the data from the drive.\n"
    "\n"
    "Exit codes\n"
    "  0  everything was done (--dry-run: it would be allowed)\n"
    "  1  it ran, and something was not deleted\n"
    "  2  refused, cancelled or a wrong option: nothing was deleted\n"
    "\n"
    "Examples\n"
    "  volundex delete D:\\build\\old.log --admin-mode\n"
    "  volundex delete D:\\build\\out --dry-run\n"
    "  volundex delete D:\\build\\out --admin-mode --yes\n"
    "  volundex delete D:\\build\\out --admin-mode --permanent --confirm DELETE\n";

std::atomic<bool>* g_stop = nullptr;
BOOL WINAPI on_ctrl_c(DWORD) {
    if (!g_stop) return FALSE;
    g_stop->store(true);
    return TRUE;
}
struct CtrlC {
    explicit CtrlC(std::atomic<bool>& stop) {
        g_stop = &stop;
        SetConsoleCtrlHandler(on_ctrl_c, TRUE);
    }
    ~CtrlC() {
        SetConsoleCtrlHandler(on_ctrl_c, FALSE);
        g_stop = nullptr;
    }
};

std::string things(uint64_t n, const char* one, const char* more) { return std::to_string(n) + " " + (n == 1 ? one : more); }
std::string quoted(const std::wstring& path) {
    const std::string s = wide_to_utf8(path);
    return s.find(' ') == std::string::npos ? s : "\"" + s + "\"";
}
// The full path of what was typed. A name that ends with a dot or a space means
// another file to Windows than to NTFS, so it has to come with \\?\ in front.
bool full_path(const std::string& typed, std::wstring& out) {
    const std::wstring w = utf8_to_wide(typed);
    out = w;
    if (w.empty() || w.compare(0, 4, L"\\\\?\\") == 0 || w.compare(0, 4, L"\\\\.\\") == 0) return !w.empty();
    size_t from = 0;
    while (from <= w.size()) {
        size_t to = w.find_first_of(L"\\/", from);
        if (to == std::wstring::npos) to = w.size();
        const std::wstring part = w.substr(from, to - from);
        if (!part.empty() && part != L"." && part != L".." && (part.back() == L'.' || part.back() == L' ')) return false;
        from = to + 1;
    }
    std::vector<wchar_t> b(32768);
    const DWORD n = GetFullPathNameW(w.c_str(), (DWORD)b.size(), b.data(), nullptr);
    if (!n || n >= b.size()) return false;
    out.assign(b.data(), n);
    return true;
}
} // namespace

DeleteHost real_delete_host(const Args& a, std::string& err) {
    DeleteHost h;
    h.gate = gate_of_this_process();
    h.gate.service = g_serve_stop_event != nullptr;
    h.gate.restricted = restricted_mode(a);
    h.gate.read_only = read_only_mode(a);
    PolicySettings pol;
    if (!policy_load(pol, err)) return h;
    PolicyEffective eff;
    policy_resolve(RunSettings(), pol, eff);
    g_eventlog_on = eff.values.eventlog;
    audit_set_eventlog(g_eventlog_on);
    h.gate.allow_delete = eff.allow_delete;
    h.gate.allow_permanent = eff.allow_permanent_delete;
    h.shell = windows_shell();
    h.roots = system_roots();
    h.who = token_account();
    h.terminal = _isatty(_fileno(stdin)) && _isatty(_fileno(stdout));
    h.read_line = [] {
        char b[64] = {0};
        return fgets(b, sizeof b, stdin) ? trim_text(b) : std::string();
    };
    h.out = [](const std::string& s) { fwrite(s.data(), 1, s.size(), stdout); };
    h.err = [](const std::string& s) { fwrite(s.data(), 1, s.size(), stderr); };
    return h;
}

int run_delete(const Args& a, const DeleteHost& h) {
    const bool json = a.has("json"), quiet = a.has("quiet"), dry = a.has("dry-run"), permanent = a.has("permanent");
    const Mode mode = permanent ? Mode::permanent : Mode::recycle;
    const std::string file = a.get("json");
    auto audit = [&](const char* action, int code, const std::string& detail) {
        AuditEvent e;
        e.action = action;
        e.method = "CLI";
        e.path = "delete";
        e.status = code;
        e.remote = "local";
        e.op = h.who.sid;
        e.detail = detail;
        audit_emit(e, {});
    };
    auto put_json = [&](const Json& j) {
        if (file.empty()) { h.out(j.out + "\n"); return true; }
        // "x": a file that is there already is never written over.
        FILE* f = _wfopen(utf8_to_wide(file).c_str(), L"wbx");
        const bool ok = f && fwrite(j.out.data(), 1, j.out.size(), f) == j.out.size();
        if (f && fclose(f) != 0) return false;
        return ok;
    };
    std::string text;
    auto refuse = [&](const Refusal& why, const std::string& more = {}) {
        std::string line = why.text();
        if (!why.path.empty()) line += " (" + why.path + ")";
        if (!more.empty()) line += " " + more;
        if (json) {
            Json j;
            j.obj().key("dryRun").v(dry).key("allowed").v(false).key("ok").v(false).key("state").v("refused");
            j.key("mode").v(mode_name(mode));
            refusal_json(j, why);
            j.key("exit").v(2LL).end_obj();
            put_json(j);
        }
        h.err("error: delete: " + line + "\n");
        if (!dry) audit("delete.refused", 2, std::string("mode=") + mode_name(mode) + " code=" + why.code);
        return 2;
    };
    auto usage_error = [&](const std::string& s) {
        h.err("error: delete: " + s + "\n");
        return 2;
    };

    // An option that means something elsewhere (--older-than, --exclude) has to
    // be refused here: ignored, it would delete more than was asked for.
    for (const auto& kv : a.opt) {
        const std::string& k = kv.first;
        bool known = k == "_extra" || k == "_flag";
        for (const char* n : {"admin-mode", "permanent", "dry-run", "yes", "confirm", "confirm-count", "confirm-path", "force-readonly",
                              "force-hidden", "force-system", "json", "quiet", "restricted-mode", "read-only"})
            known = known || k == n;
        if (!known) return usage_error("--" + k + " does not work with delete (see `volundex delete --help`)");
        // --admin-mode=false would otherwise count as "given".
        const bool takes_value = k[0] == '_' || k == "json" || k.rfind("confirm", 0) == 0;
        for (const std::string& v : kv.second)
            if (!takes_value && !v.empty()) return usage_error("--" + k + " takes no value (got \"" + v + "\")");
    }
    if (!a.get("_flag").empty() && a.get("_flag") != "--restricted-mode" && a.get("_flag") != "--read-only")
        return usage_error(a.get("_flag") + " does not work with delete");

    Gate gate = h.gate;
    if (dry) gate.elevated = true;                         // looking needs no rights
    Refusal why;
    why.code = gate_refusal(gate, permanent);
    if (why.code == "admin-mode-requires-elevation")
        why.message = "This needs administrator rights. Start the terminal with 'Run as administrator' and run the command again.";
    if (why) return refuse(why);
    if (!dry && !a.has("admin-mode")) {
        why.code = "admin-mode-required";
        why.message = "This needs --admin-mode. It allows this one command to delete and is never saved.";
        return refuse(why);
    }
    std::vector<std::string> typed;
    if (!a.path.empty()) typed.push_back(wide_to_utf8(a.path));
    for (const std::string& s : a.all("_extra")) typed.push_back(s);
    if (typed.empty()) return usage_error("name at least one path (see `volundex delete --help`)");
    if (json && !file.empty() && GetFileAttributesW(utf8_to_wide(file).c_str()) != INVALID_FILE_ATTRIBUTES)
        return usage_error("--json " + file + " exists already; name a new file, or put --json last to print it");

    BuildInput in;
    for (const std::string& s : typed) {
        Target t;
        if (!full_path(s, t.path)) {
            why.code = "bad-path";
            why.path = s;
            why.message = "A name that ends with a dot or a space needs its full path with \\\\?\\ in front.";
            return refuse(why);
        }
        in.targets.push_back(std::move(t));
    }
    Progress progress;
    const CtrlC ctrl_c(progress.cancel);
    in.mode = mode;
    in.readonly = a.has("force-readonly");
    in.hidden = a.has("force-hidden");
    in.system = a.has("force-system");
    in.roots = &h.roots;
    in.shell = &h.shell;
    in.limits = h.limits;
    in.cancel = &progress.cancel;
    const std::shared_ptr<Plan> p = build_plan(in, why);
    if (!p) return refuse(why);
    p->scan = "-";
    const auto detail = [&] {
        return "mode=" + std::string(mode_name(mode)) + " items=" + std::to_string(p->totals.items) + " files=" + std::to_string(p->totals.files) +
               " dirs=" + std::to_string(p->totals.dirs) + " bytes=" + std::to_string(p->totals.bytes) + " elevated=" +
               (h.gate.elevated ? "1" : "0") + " admin=" + (a.has("admin-mode") ? "1" : "0");
    };

    audit("delete.preview", p->blockers.empty() ? 0 : 2, detail() + " blockers=" + std::to_string(p->blockers.size()));

    // ------------------------------------------------- what still has to be said
    Confirm c;
    c.word = a.get("confirm");
    bool number_ok = true;
    if (a.has("confirm-count")) {
        const std::string n = a.get("confirm-count");
        number_ok = !n.empty() && n.size() < 16 && n.find_first_not_of("0123456789") == std::string::npos;
        c.count = number_ok ? strtoull(n.c_str(), nullptr, 10) : 0;
    }
    c.paths = a.all("confirm-path");
    std::vector<std::string> needs;
    if (!permanent) needs.push_back("--yes");
    if (p->need_word()) needs.push_back("--confirm DELETE");
    if (p->need_count()) needs.push_back("--confirm-count " + std::to_string(p->need_count()));
    for (const std::wstring& s : p->need_paths()) needs.push_back("--confirm-path " + quoted(s));

    // ------------------------------------------------------------- the preview
    if (!quiet && !json && !p->items.empty()) {
        text = std::string("Volundex ") + VOLUNDEX_VERSION + " - open-source disk space intelligence\n\n" +
               (dry ? "delete - preview, nothing has been changed\n\n" : "delete\n\n");
        size_t shown = 0;
        for (const Item& i : p->items) {
            if (++shown > 50) break;
            text += "  " + wide_to_utf8(i.path) + "   " + (i.is_link ? "link, what it points to stays" : i.is_dir ? "folder" : "file") + ", " +
                    (i.totals.items ? things(i.totals.items, "item", "items") + ", " + human_bytes(i.totals.bytes) : std::string("stays")) + "\n";
        }
        if (p->items.size() > 50) text += "  and " + std::to_string(p->items.size() - 50) + " more\n";
        text += "\n  Together " + things(p->totals.items, "item", "items") + ": " + things(p->totals.files, "file", "files") + " and " +
                things(p->totals.dirs, "folder", "folders") + ", " + human_bytes(p->totals.bytes) + "\n";
        auto note = [&](const std::string& s) { text += "  ! " + s + "\n"; };
        if (p->skipped_readonly) note(things(p->skipped_readonly, "read-only item stays", "read-only items stay") + ". Add --force-readonly to include them.");
        if (p->skipped_hidden) note(things(p->skipped_hidden, "hidden item stays", "hidden items stay") + ". Add --force-hidden to include them.");
        if (p->skipped_system) note(things(p->skipped_system, "system file stays", "system files stay") + ". Add --force-system to include them.");
        uint64_t links = 0, used = 0, denied = 0;
        for (const Item& i : p->items) {
            links += i.hardlinks;
            for (const std::string& w : i.warnings) {
                used += w == "file-in-use";
                denied += w == "access-denied";
            }
        }
        if (links) note(things(links, "file has", "files have") + " another name elsewhere, so the space stays in use.");
        if (used) note(things(used, "item is", "items are") + " in use by another program.");
        if (denied) note("Windows may refuse " + things(denied, "item", "items") + ": access denied.");
        if (permanent) text += "\n  Permanent delete. This cannot be undone. Frees " + human_bytes(p->freed) + ".\n";
        else {
            text += "\n  Goes to the Recycle Bin of " + h.who.name + ". That frees no space until the bin is emptied.\n";
            if (std::find(p->warnings.begin(), p->warnings.end(), "recycle-size-unknown") != p->warnings.end())
                note("Windows does not say how much room the Recycle Bin has.");
            if (!h.who.desktop) note("Someone else is signed in to Windows. They do not see it in their own Recycle Bin.");
        }
        text += "\n";
        h.out(text);
    }
    if (dry) {
        const bool allowed = p->blockers.empty();
        if (json) {
            Json j;
            j.obj().key("dryRun").v(true);
            plan_json(j, *p, h.who);
            j.key("needs").arr();
            for (const std::string& s : needs) j.v(s);
            j.end_arr().key("exit").v(allowed ? 0LL : 2LL).end_obj();
            if (!put_json(j)) return usage_error("cannot write " + file);
        }
        for (const Refusal& b : p->blockers) h.err("error: delete: " + b.text() + (b.path.empty() ? "" : " (" + b.path + ")") + "\n");
        if (allowed && !json) {
            std::string s = "Allowed. To do it, run it again without --dry-run and with --admin-mode";
            for (const std::string& n : needs)
                if (n != "--yes") s += " " + n;
            h.out(s + (h.gate.elevated ? ".\n" : ",\nin a terminal that was started with 'Run as administrator'.\n"));
        }
        return allowed ? 0 : 2;
    }
    if (!p->blockers.empty()) {
        for (size_t i = 1; i < p->blockers.size(); ++i)
            h.err("error: delete: " + p->blockers[i].text() + (p->blockers[i].path.empty() ? "" : " (" + p->blockers[i].path + ")") + "\n");
        return refuse(p->blockers[0]);
    }

    // -------------------------------------------------------- the confirmation
    const bool ask = h.terminal && !json;
    if (!number_ok) return usage_error("--confirm-count needs a whole number");
    if (permanent) {
        Confirm typed_later = c;
        if (ask && c.word.empty()) typed_later.word = "DELETE";         // asked for below
        why = {};
        why.code = confirm_refusal(*p, typed_later);
        if (why) {
            std::string list;
            for (const std::string& n : needs) list += " " + n;
            return refuse(why, "This delete needs:" + list + (a.has("yes") ? " (--yes never confirms a permanent delete)" : ""));
        }
        if (c.word.empty()) {
            h.out("Type DELETE to delete permanently, anything else cancels: ");
            if (h.read_line() != "DELETE") { why = {}; why.code = "cancelled"; return refuse(why, "Nothing was deleted."); }
        }
    } else {
        // --yes answers the question. It does not name an important place.
        why = {};
        why.code = confirm_refusal(*p, c);
        if (why) {
            std::string list;
            for (const std::string& n : needs)
                if (n != "--yes" || !(ask || a.has("yes"))) list += " " + n;
            return refuse(why, "This delete needs:" + list);
        }
    }
    if (!permanent && !a.has("yes")) {
        if (!ask) {
            why = {};
            why.code = "confirm-required";
            why.message = "There is no terminal to ask in. Pass --yes to move to the Recycle Bin, or --dry-run to look first.";
            return refuse(why);
        }
        h.out("Type \"recycle\" to go on, anything else cancels: ");
        std::string s = h.read_line();
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        if (s != "recycle") { why = {}; why.code = "cancelled"; return refuse(why, "Nothing was deleted."); }
    }

    // --------------------------------------------------------------- the delete
    Run run(p, h.limits);
    why = {};
    if (!run.check(h.roots, why)) return refuse(why);
    audit("delete.begin", 0, detail());
    std::atomic<bool> over{false};
    std::thread ticker;
    if (!quiet && h.terminal)
        ticker = std::thread([&] {
            while (!over) {
                for (int i = 0; i < 5 && !over; ++i) Sleep(100);
                if (!over) h.err("\r" + std::to_string(progress.done.load()) + " of " + std::to_string(p->totals.items) + " items ");
            }
            h.err("\r                                        \r");
        });
    const Result r = run.go(h.shell, progress);
    over = true;
    if (ticker.joinable()) ticker.join();
    const int code = r.state == "completed" && !r.skipped ? 0 : 1;
    audit(r.state == "completed" ? "delete.complete" : r.state == "cancelled" ? "delete.cancelled" : "delete.failed", code,
          "mode=" + std::string(mode_name(mode)) + " result=" + r.state + " deleted=" + std::to_string(r.done.items) + " bytes=" +
              std::to_string(r.done.bytes) + " failed=" + std::to_string(r.failed) + (r.failures.empty() ? "" : " code=" + r.failures[0].code));
    if (json) {
        Json j;
        j.obj().key("ok").v(code == 0).key("state").v(r.state);
        result_json(j, r, mode, h.who);
        j.key("adminMode").v(true).key("elevated").v(h.gate.elevated).key("operator").v(h.who.sid).key("exit").v((long long)code).end_obj();
        // What happened is worth more than the file it was meant for.
        if (!put_json(j)) {
            h.out(j.out + "\n");
            h.err("error: delete: cannot write " + file + "; the result is above\n");
        }
        return code;
    }
    text = permanent ? "Deleted " + things(r.done.items, "item", "items") + " permanently (" + human_bytes(r.done.bytes) + "). Freed " +
                           human_bytes(r.freed) + ".\n"
                     : "Moved " + things(r.done.items, "item", "items") + " (" + human_bytes(r.done.bytes) + ") to the Recycle Bin of " + h.who.name + ".\n";
    if (r.state == "cancelled") text += "Stopped. The rest was not touched.\n";
    if (r.skipped) text += things(r.skipped, "read-only, hidden or system item was", "read-only, hidden or system items were") + " left in place.\n";
    h.out(text);
    if (r.failed) {
        h.err("Not deleted (" + std::to_string(r.failed) + "):\n");
        for (const Failure& f : r.failures) h.err("  " + wide_to_utf8(f.path) + "   " + f.message + "\n");
        if (r.failed > r.failures.size()) h.err("  and " + std::to_string(r.failed - r.failures.size()) + " more\n");
    }
    return code;
}

int cmd_delete(const Args& a) {
    if (a.has("help") || a.has("h") || a.path == L"-h" || a.path == L"/?") {
        banner();
        fputs(kDeleteHelp, stdout);
        return 0;
    }
    std::string err;
    const DeleteHost h = real_delete_host(a, err);
    if (!err.empty()) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 2;
    }
    return run_delete(a, h);
}

} // namespace volundex::cli
