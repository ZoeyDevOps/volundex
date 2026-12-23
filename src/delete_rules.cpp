// Volundex - deleting: the rules that need no disk (see delete.h)
// SPDX-License-Identifier: Apache-2.0
#include "delete.h"
#include "api.h"

#include <algorithm>
#include <cwctype>
#if defined(_WIN32)
#include <windows.h>
#endif

namespace volundex::del {

const char* mode_name(Mode m) { return m == Mode::permanent ? "permanent" : "recycle"; }

// -------------------------------------------------------------- reasons
namespace {
const CodeInfo kCodes[] = {
    // who may delete
    {"admin-mode-required", 403, "Admin mode is off. Turn it on to delete."},
    {"admin-mode-expired", 403, "Admin mode ended after 10 minutes without a delete. Turn it on again."},
    {"admin-mode-token-invalid", 403, "This Admin mode session is not valid any more. Turn on Admin mode again."},
    {"admin-mode-requires-elevation", 403,
     "Admin mode needs Volundex started as administrator. Close it, choose 'Run as administrator' and try again."},
    {"admin-mode-restricted", 403, "Deleting is off in restricted mode."},
    {"admin-mode-read-only", 403, "Deleting is off in read-only mode."},
    {"admin-mode-service", 403, "The Volundex service never deletes: nobody sits in front of it."},
    {"admin-mode-not-interactive", 403, "Deleting only works in the session of someone who is signed in."},
    {"admin-mode-requires-token", 403, "Deleting needs an access token; this server was started with --no-token."},
    {"admin-mode-loopback-only", 403, "Deleting only works on a server that listens on this computer alone."},
    {"admin-mode-unsupported", 403, "Deleting is only available on Windows."},
    {"delete-disabled-by-policy", 403, "Deleting is turned off by machine policy (allow-delete)."},
    {"permanent-delete-disabled-by-policy", 403,
     "Permanent delete is turned off by machine policy (allow-permanent-delete). The Recycle Bin still works."},
    // the request
    {"bad-request", 400, "The request is not complete."},
    {"empty-selection", 400, "Nothing is selected."},
    {"too-many-items", 400, "Too many items for one delete. Select fewer."},
    {"bad-path", 400, "This is not a full path to a file or folder on this computer."},
    {"plan-required", 400, "A delete starts with a preview."},
    {"plan-not-found", 404, "This preview does not exist any more. Preview again."},
    {"plan-expired", 409, "This preview is more than 5 minutes old. Preview again."},
    {"plan-consumed", 409, "This preview has been used already. Preview again."},
    {"plan-mismatch", 409, "The request does not match this preview. Preview again."},
    {"plan-blocked", 409, "This selection cannot be deleted; the preview says why."},
    {"confirm-required", 400, "Type DELETE to confirm a permanent delete."},
    {"confirm-count-mismatch", 400, "The number of items does not match the preview."},
    {"confirm-path-required", 400, "This is an important place. Type its full path to confirm."},
    // the scan
    {"scan-not-found", 404, "This scan does not exist any more. Scan again."},
    {"node-not-found", 404, "This item is not part of the scan."},
    {"scan-not-complete", 409, "The scan has not finished."},
    {"snapshot-view", 409, "This is a saved scan, an archive or a disk image. Scan the folder itself to delete in it."},
    {"scan-active", 409, "A scan is reading this place. Wait until it is done."},
    {"delete-busy", 409, "Another delete is still running."},
    {"delete-in-progress", 409, "A delete is running in this place. Scan again when it is done."},
    {"job-not-found", 404, "No such delete."},
    {"job-finished", 409, "This delete has ended already."},
    {"folder-not-fully-scanned", 409,
     "The scan did not read all of this folder (a filter, the depth limit, or folders it could not open). "
     "Scan it again without filters, or select files."},
    {"changed-since-scan", 409, "This changed since the scan. Scan the folder again."},
    {"changed-since-preview", 409, "This changed after the preview. Preview again."},
    {"verify-timeout", 409, "Checking the selection took too long. Select less."},
    // the place
    {"protected-system-path", 403, "Windows needs this. Volundex never deletes it."},
    {"scan-root", 403, "The folder that was scanned cannot be deleted itself. Select something in it."},
    {"not-local-fixed-disk", 403, "Deleting only works on the drives in this computer, not on network or removable drives."},
    {"not-ntfs", 403, "Deleting only works on NTFS drives."},
    {"recycle-other-account", 403, "The Recycle Bin belongs to another account than the one that is signed in."},
    {"shadow-view", 403, "This is a shadow copy. It cannot be changed."},
    {"path-through-link", 403, "This path runs through a link. Scan the real folder instead."},
    {"contains-link", 409, "This folder holds a link to another place. Select its items one by one."},
    {"special-file", 409, "Windows keeps this file in a special way (not a normal file or link). Volundex leaves it alone."},
    {"cloud-placeholder", 409, "The content of this file is in the cloud. Delete it in the cloud app."},
    {"contains-cloud-placeholder", 409, "This folder holds files whose content is in the cloud. Delete them in the cloud app."},
    {"too-large-to-verify", 409, "This folder has too many items to check. Select folders in it."},
    // the Recycle Bin
    {"recycle-unavailable", 409, "The Recycle Bin is off for this drive or account, so this cannot go there."},
    {"recycle-capacity", 409, "This does not fit in the Recycle Bin."},
    {"recycle-path-too-long", 409, "A path in this is too long for the Recycle Bin."},
    {"recycle-skipped-inside", 409,
     "This folder holds read-only, hidden or system items. Include them, because the Recycle Bin takes the folder as a whole."},
    {"recycle-refused-by-shell", 200, "Windows did not move it to the Recycle Bin."},
    {"recycle-not-in-bin", 200, "Windows removed it, but it is not in the Recycle Bin."},
    {"shell-not-responding", 200, "Windows did not answer. Look in the Recycle Bin before you try again."},
    // one item
    {"skipped-readonly", 200, "Read-only, left in place."},
    {"skipped-hidden", 200, "Hidden, left in place."},
    {"skipped-system", 200, "A system file, left in place."},
    {"nothing-to-delete", 409, "Everything in this selection is read-only, hidden or a system file, and those are left in place."},
    {"access-denied", 200, "Access denied, or a program is running from it."},
    {"file-in-use", 200, "Another program is using it."},
    {"dir-not-empty", 200, "The folder stays, because something in it could not be deleted."},
    {"not-found", 200, "It no longer exists."},
    {"verify-failed", 200, "It is still there after the delete."},
    {"io-error", 200, "Windows reported an error."},
    {"cancelled", 200, "Cancelled."},
};
const CodeInfo kUnknown = {"io-error", 500, "Windows reported an error."};

bool same_text(const std::wstring& a, const std::wstring& b) {
#if defined(_WIN32)
    // The comparison NTFS itself makes, not one of a language.
    return CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
#else
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
                                              [](wchar_t x, wchar_t y) { return towlower(x) == towlower(y); });
#endif
}
} // namespace

bool same_name(const std::wstring& a, const std::wstring& b) { return same_text(a, b); }

namespace {
std::vector<std::wstring> parts_of(const std::wstring& p) {
    std::vector<std::wstring> v;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find_first_of(L"\\/", i);
        if (j == std::wstring::npos) j = p.size();
        std::wstring s = p.substr(i, j - i);
        // "C:\Windows. " opens C:\Windows for most programs, so it is judged as that.
        while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) s.pop_back();
        if (!s.empty()) v.push_back(std::move(s));
        if (j == p.size()) break;
        i = j + 1;
    }
    return v;
}
bool starts_with(const std::vector<std::wstring>& p, const std::vector<std::wstring>& head) {
    if (head.empty() || p.size() < head.size()) return false;
    for (size_t i = 0; i < head.size(); ++i)
        if (!same_text(p[i], head[i])) return false;
    return true;
}
bool one_of(const std::wstring& s, std::initializer_list<const wchar_t*> list) {
    for (const wchar_t* x : list)
        if (same_text(s, x)) return true;
    return false;
}
} // namespace

const CodeInfo& code_info(const std::string& code) {
    for (const CodeInfo& c : kCodes)
        if (code == c.code) return c;
    return kUnknown;
}
std::vector<std::string> all_codes() {
    std::vector<std::string> v;
    for (const CodeInfo& c : kCodes) v.push_back(c.code);
    return v;
}

// ------------------------------------------------------- who may delete
std::string gate_refusal(const Gate& g, bool permanent) {
    if (!g.supported) return "admin-mode-unsupported";
    if (g.service) return "admin-mode-service";
    if (g.session0) return "admin-mode-not-interactive";
    if (g.restricted) return "admin-mode-restricted";
    if (g.read_only) return "admin-mode-read-only";
    if (g.no_token) return "admin-mode-requires-token";
    if (g.routable) return "admin-mode-loopback-only";
    if (!g.allow_delete) return "delete-disabled-by-policy";
    if (permanent && !g.allow_permanent) return "permanent-delete-disabled-by-policy";
    if (!g.elevated) return "admin-mode-requires-elevation";
    return {};
}

void AdminMode::expire(uint64_t now) {
    if (token_.empty() || now < until_) return;
    token_.clear();
    ran_out_ = true;
    ++gen_;
}
std::string AdminMode::enable(uint64_t now) {
    std::string t = random_key();
    std::lock_guard<std::mutex> g(mu_);
    if (t.size() < 32) return {};          // no random source, no session
    token_ = t;
    until_ = now + kIdleMs;
    ran_out_ = false;
    ++gen_;
    return t;
}
void AdminMode::disable() {
    std::lock_guard<std::mutex> g(mu_);
    if (!token_.empty()) ++gen_;
    token_.clear();
    ran_out_ = false;
}
std::string AdminMode::check(const std::string& token, uint64_t now) {
    std::lock_guard<std::mutex> g(mu_);
    expire(now);
    if (token_.empty()) return ran_out_ ? "admin-mode-expired" : "admin-mode-required";
    if (token.empty()) return "admin-mode-required";
    unsigned char diff = token.size() == token_.size() ? 0 : 1;
    for (size_t i = 0; i < token_.size(); ++i)
        diff |= (unsigned char)(token_[i] ^ (i < token.size() ? token[i] : 0));
    return diff ? "admin-mode-token-invalid" : "";
}
void AdminMode::touch(uint64_t now) {
    std::lock_guard<std::mutex> g(mu_);
    expire(now);
    if (!token_.empty()) until_ = now + kIdleMs;
}
uint64_t AdminMode::left_ms(uint64_t now) {
    std::lock_guard<std::mutex> g(mu_);
    expire(now);
    return token_.empty() ? 0 : until_ - now;
}
uint64_t AdminMode::generation() {
    std::lock_guard<std::mutex> g(mu_);
    return gen_;
}

// ------------------------------------------------------ protected places
bool path_inside(const std::wstring& path, const std::wstring& folder) {
    return starts_with(parts_of(path), parts_of(folder));
}

int tier_of(const std::wstring& path, const Roots& roots) {
    std::wstring p = path;
    if (p.compare(0, 4, L"\\\\?\\") == 0 || p.compare(0, 4, L"\\??\\") == 0) p = p.substr(4);
    // Only "X:\..." can be anything but untouchable.
    if (p.size() < 3 || p[1] != L':' || (p[2] != L'\\' && p[2] != L'/') || !iswalpha(p[0])) return 0;
    const std::vector<std::wstring> at = parts_of(p);
    if (at.size() < 2) return 0;                                   // the drive itself
    if (one_of(at[1], {L"Boot", L"EFI", L"Recovery", L"$WinREAgent", L"$SysReset", L"System Volume Information",
                       L"$Recycle.Bin", L"$Extend", L"pagefile.sys", L"hiberfil.sys", L"swapfile.sys",
                       L"DumpStack.log", L"DumpStack.log.tmp", L"bootmgr", L"BOOTNXT", L"BOOTSECT.BAK",
                       L"$MFT", L"$MFTMirr", L"$LogFile", L"$Volume", L"$AttrDef", L"$Bitmap", L"$Boot",
                       L"$BadClus", L"$Secure", L"$UpCase"}))
        return 0;
    for (const std::wstring& r : roots.never) {
        const auto root = parts_of(r);
        if (starts_with(at, root) || starts_with(root, at)) return 0;
    }
    if (at.size() == 2 && one_of(at[1], {L"Users", L"Program Files", L"Program Files (x86)", L"ProgramData", L"Windows.old"}))
        return 1;
    if (at.size() == 3 && same_text(at[2], L"Common Files") && one_of(at[1], {L"Program Files", L"Program Files (x86)"}))
        return 1;
    if (same_text(at[1], L"Users")) {
        // Every profile, not only the one of whoever started Volundex.
        if (at.size() == 3) return 1;
        if (at.size() == 4 && one_of(at[3], {L"Desktop", L"Documents", L"Downloads", L"Pictures", L"Music", L"Videos",
                                             L"OneDrive", L"AppData"}))
            return 1;
        if (at.size() == 5 && same_text(at[3], L"AppData") && one_of(at[4], {L"Local", L"LocalLow", L"Roaming"}))
            return 1;
    }
    for (const std::wstring& r : roots.high)
        if (starts_with(parts_of(r), at)) return 1;
    return 2;
}

bool clean_path(const std::wstring& in, std::wstring& out, Refusal& why) {
    out.clear();
    why = {};
    why.path = wide_to_utf8(in);
    auto no = [&](const char* code) {
        why.code = code;
        return false;
    };
    std::wstring p = in;
    for (wchar_t& c : p)
        if (c == L'/') c = L'\\';
    if (p.find(L"HarddiskVolumeShadowCopy") != std::wstring::npos) return no("shadow-view");
    if (p.compare(0, 4, L"\\\\?\\") == 0 || p.compare(0, 4, L"\\??\\") == 0) p = p.substr(4);
    if (p.compare(0, 2, L"\\\\") == 0 || p.compare(0, 4, L"UNC\\") == 0) return no("not-local-fixed-disk");
    if (p.compare(0, 6, L"Volume") == 0 || p.compare(0, 10, L"GLOBALROOT") == 0) return no("not-local-fixed-disk");
    if (p.size() < 3 || !iswalpha(p[0]) || p[1] != L':' || p[2] != L'\\') return no("bad-path");
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    size_t i = 3;
    while (i < p.size()) {
        size_t j = p.find(L'\\', i);
        if (j == std::wstring::npos) j = p.size();
        const std::wstring part = p.substr(i, j - i);
        if (part.empty() || part == L"." || part == L"..") return no("bad-path");
        for (wchar_t c : part)
            if (c < 0x20 || wcschr(L"<>:\"|?*", c)) return no("bad-path");
        i = j + 1;
    }
    p[0] = (wchar_t)towupper(p[0]);
    out = p;
    return true;
}

// ---------------------------------------------------------------- the plan
uint64_t Plan::need_count() const {
    return mode == Mode::permanent && (totals.items > 100 || totals.bytes > (1ull << 30)) ? totals.items : 0;
}
std::vector<std::wstring> Plan::need_paths() const {
    std::vector<std::wstring> v;
    for (const Item& i : items)
        if (i.totals.items && (i.tier == 1 || (system && i.system))) v.push_back(i.path);
    return v;
}
std::wstring Plan::path_of(uint32_t entry) const {
    std::vector<uint32_t> up;
    for (uint32_t e = entry; e != Entry::kNone; e = entries[e].parent) up.push_back(e);
    if (up.empty()) return {};
    std::wstring p;
    for (const Item& i : items)
        if (i.entry == up.back()) p = i.path;
    for (size_t k = up.size() - 1; k-- > 0;) {
        p += L'\\';
        p += name_of(entries[up[k]]);
    }
    return p;
}

std::string match_refusal(const Plan& p, const std::string& scan, const std::string& mode, uint64_t items) {
    return scan == p.scan && mode == mode_name(p.mode) && items == p.items.size() ? "" : "plan-mismatch";
}

std::string confirm_refusal(const Plan& p, const Confirm& c) {
    if (p.need_word() && c.word != "DELETE") return "confirm-required";
    if (const uint64_t n = p.need_count(); n && c.count != n) return "confirm-count-mismatch";
    for (const std::wstring& want : p.need_paths()) {
        bool typed = false;
        for (const std::string& s : c.paths) {
            std::wstring w = utf8_to_wide(s);
            while (w.size() > 3 && (w.back() == L'\\' || w.back() == L'/')) w.pop_back();
            typed = typed || same_text(w, want);
        }
        if (!typed) return "confirm-path-required";
    }
    return {};
}

// ------------------------------------------------------------- as JSON
namespace {
void totals_json(Json& j, const Totals& t) {
    j.obj().key("items").v((unsigned long long)t.items).key("files").v((unsigned long long)t.files);
    j.key("dirs").v((unsigned long long)t.dirs).key("bytes").v((unsigned long long)t.bytes);
    j.key("alloc").v((unsigned long long)t.alloc).end_obj();
}
void account_json(Json& j, const Account& who) {
    j.key("account").v(who.name).key("sameAccount").v(who.desktop);
}
}

void refusal_json(Json& j, const Refusal& why) {
    j.key("error").v(why.text()).key("code").v(why.code);
    if (why.path.empty() && !why.added && !why.removed && !why.changed) return;
    j.key("details").obj().key("path").v(why.path);
    if (why.added || why.removed || why.changed) {
        j.key("added").v((unsigned long long)why.added).key("removed").v((unsigned long long)why.removed);
        j.key("changed").v((unsigned long long)why.changed).key("sample").arr();
        for (const std::string& s : why.sample) j.v(s);
        j.end_arr();
    }
    j.end_obj();
}

void plan_json(Json& j, const Plan& p, const Account& who) {
    const size_t listed = std::min<size_t>(p.items.size(), 50);
    j.key("mode").v(mode_name(p.mode)).key("allowed").v(p.blockers.empty());
    j.key("totals");
    totals_json(j, p.totals);
    j.key("freed").v((unsigned long long)p.freed);
    j.key("items").arr();
    uint64_t readonly = 0, hidden = 0, system = 0, hardlinks = 0, links = 0, used = 0, denied = 0;
    for (size_t i = 0; i < p.items.size(); ++i) {
        const Item& it = p.items[i];
        readonly += it.readonly;
        hidden += it.hidden;
        system += it.system;
        hardlinks += it.hardlinks;
        links += it.is_link;
        for (const std::string& w : it.warnings) {
            used += w == "file-in-use";
            denied += w == "access-denied";
        }
        if (i >= listed) continue;
        const Entry& e = p.entries[it.entry];
        j.obj().key("path").v(wide_to_utf8(it.path)).key("name").v(wide_to_utf8(p.name_of(e)));
        j.key("isDir").v(it.is_dir).key("isLink").v(it.is_link).key("skipped").v(e.keep == Entry::skipped);
        j.key("links").v((unsigned long long)(it.is_dir ? 1 : e.links)).key("important").v(it.tier == 1);
        j.key("totals");
        totals_json(j, it.totals);
        j.key("warnings").arr();
        for (const std::string& w : it.warnings) j.v(w);
        j.end_arr().end_obj();
    }
    j.end_arr();
    j.key("listed").v((unsigned long long)listed).key("selected").v((unsigned long long)p.items.size());
    j.key("warnings").arr();
    auto warn = [&](const char* code, uint64_t count, const char* param = nullptr, bool included = false) {
        if (!count) return;
        j.obj().key("code").v(code).key("count").v((unsigned long long)count);
        if (param) j.key("param").v(param).key("included").v(included);
        j.end_obj();
    };
    warn("readonly", readonly, "includeReadOnly", p.readonly);
    warn("hidden", hidden, "includeHidden", p.hidden);
    warn("system", system, "includeSystem", p.system);
    warn("hardlink", hardlinks);
    warn("link", links);
    warn("file-in-use", used);
    warn("access-denied", denied);
    if (p.mode == Mode::recycle) {
        for (const std::string& w : p.warnings) warn(w.c_str(), 1);
        warn("recycle-other-account", !who.desktop);
    }
    j.end_arr();
    j.key("blockers").arr();
    for (const Refusal& b : p.blockers) {
        j.obj();
        refusal_json(j, b);
        j.end_obj();
    }
    j.end_arr();
    j.key("needsConfirm").obj().key("deleteWord").v(p.need_word()).key("count").v((unsigned long long)p.need_count());
    j.key("paths").arr();
    for (const std::wstring& s : p.need_paths()) j.v(wide_to_utf8(s));
    j.end_arr().end_obj();
    if (p.mode == Mode::recycle) {
        j.key("recycleBin").obj();
        account_json(j, who);
        j.key("used").v((unsigned long long)p.bin.used).key("capacity").v((unsigned long long)p.bin.capacity).end_obj();
    }
}

void result_json(Json& j, const Result& r, Mode mode, const Account& who) {
    j.key("mode").v(mode_name(mode)).key("done");
    totals_json(j, r.done);
    j.key("freed").v((unsigned long long)r.freed).key("failed").v((unsigned long long)r.failed);
    j.key("failures").arr();
    for (const Failure& f : r.failures)
        j.obj().key("path").v(wide_to_utf8(f.path)).key("code").v(f.code).key("error").v(f.message).end_obj();
    j.end_arr();
    j.key("skipped").v((unsigned long long)r.skipped);
    if (mode == Mode::recycle) account_json(j, who);
}

std::string PlanStore::add(std::shared_ptr<Plan> p, uint64_t now, uint64_t admin_gen) {
    p->id = random_key();
    p->made = now;
    p->admin_gen = admin_gen;
    std::lock_guard<std::mutex> g(mu_);
    if (plans_.size() >= kMaxPlans) plans_.erase(plans_.begin());
    plans_.push_back(p);
    return p->id;
}
std::shared_ptr<Plan> PlanStore::find(const std::string& id, uint64_t now, uint64_t admin_gen, std::string& code) {
    code.clear();
    std::lock_guard<std::mutex> g(mu_);
    if (id.empty()) { code = "plan-required"; return nullptr; }
    if (std::find(used_.begin(), used_.end(), id) != used_.end()) { code = "plan-consumed"; return nullptr; }
    for (size_t i = 0; i < plans_.size(); ++i) {
        if (plans_[i]->id != id) continue;
        auto p = plans_[i];
        // A plan belongs to the Admin mode session it was made in.
        if (p->admin_gen != admin_gen) code = "plan-not-found";
        else if (now - p->made > kGoodForMs) code = "plan-expired";
        else return p;
        plans_.erase(plans_.begin() + (long)i);
        return nullptr;
    }
    code = "plan-not-found";
    return nullptr;
}
bool PlanStore::take(const std::string& id) {
    std::lock_guard<std::mutex> g(mu_);
    for (size_t i = 0; i < plans_.size(); ++i) {
        if (plans_[i]->id != id) continue;
        plans_.erase(plans_.begin() + (long)i);
        used_.push_back(id);
        if (used_.size() > 256) used_.erase(used_.begin());
        return true;
    }
    return false;
}
void PlanStore::drop_all() {
    std::lock_guard<std::mutex> g(mu_);
    plans_.clear();
}

} // namespace volundex::del
