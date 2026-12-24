// Volundex - deleting files and folders in Admin mode
// SPDX-License-Identifier: Apache-2.0
//
// Volundex reads. The one exception is here: someone who started it as
// administrator can switch on Admin mode for a while and move what a scan
// showed to the Recycle Bin, or delete it for good. The rules:
//
//   - Off at every start, never saved, over after ten minutes without a delete.
//   - Every delete starts with a plan (build_plan), and only reads until the
//     whole selection has been compared with the disk again (Run::check).
//   - What is deleted is the file that was checked: a permanent delete works on
//     the open handle, never on a path that could lead somewhere else by then.
//   - Links are never followed. Windows itself and its drives are out of reach.
//   - The Recycle Bin never turns into a permanent delete.
//
// Admin mode prevents accidents. It is not a security boundary: that is what
// administrator rights and the access token are for.
#pragma once
#include "common.h"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace volundex::del {

enum class Mode { recycle, permanent };
const char* mode_name(Mode m);

// -------------------------------------------------------------- reasons
// Every "no" has a short code that never changes: the page translates it, a
// script can test it. The message is the English text.
struct CodeInfo {
    const char* code;
    int http;
    const char* message;
};
const CodeInfo& code_info(const std::string& code);
std::vector<std::string> all_codes();

struct Refusal {
    std::string code;              // empty: nothing is wrong
    std::string message;           // empty: the message of the code
    std::string path;              // UTF-8, what it is about
    uint64_t added = 0, removed = 0, changed = 0;
    std::vector<std::string> sample;   // the first differences, UTF-8 paths

    explicit operator bool() const { return !code.empty(); }
    std::string text() const { return message.empty() ? code_info(code).message : message; }
};

// ------------------------------------------------------- who may delete
// Everything is "no" until it is filled in, so a server that forgets to say
// what it is cannot delete.
struct Gate {
    bool supported = false;        // Windows
    bool elevated = false;
    bool service = false;
    bool session0 = false;         // nobody sits in front of session 0
    bool restricted = false;
    bool read_only = false;
    bool no_token = false;
    bool routable = false;
    bool allow_delete = true;      // machine policy
    bool allow_permanent = true;
};
// The code of the first gate that is closed, or "".
std::string gate_refusal(const Gate& g, bool permanent = false);

class AdminMode {
public:
    static constexpr uint64_t kIdleMs = 10ull * 60 * 1000;

    std::string enable(uint64_t now);      // the new token; an earlier one stops working
    void disable();
    // "" when `token` is the live one, else the code that says why not.
    std::string check(const std::string& token, uint64_t now);
    void touch(uint64_t now);              // an accepted preview or delete
    uint64_t left_ms(uint64_t now);        // 0 = off
    uint64_t generation();                 // changes whenever a session starts or ends
private:
    void expire(uint64_t now);
    std::mutex mu_;
    std::string token_;
    uint64_t until_ = 0;
    uint64_t gen_ = 0;
    bool ran_out_ = false;
};

// ------------------------------------------------------ protected places
struct Roots {
    std::vector<std::wstring> never;       // these, all in them and all above them
    std::vector<std::wstring> high;        // these and all above them: type the full path
};
// 0 never, 1 only with the full path typed, 2 everything else.
int tier_of(const std::wstring& path, const Roots& roots);
// "C:\a\b" for any local spelling of it (\\?\C:\a\b\). Refuses shares, devices,
// shadow copies, relative paths and "..".
bool clean_path(const std::wstring& in, std::wstring& out, Refusal& why);
// Is `path` equal to or inside `folder`? Letters count as equal in either case.
bool path_inside(const std::wstring& path, const std::wstring& folder);

// ---------------------------------------------------------------- the plan
struct Limits {
    size_t   max_items = 5000;             // selected things
    size_t   max_below = 250000;           // entries below one of them
    size_t   max_entries = 500000;         // in one plan
    uint64_t budget_ms = 60000;            // for one check of everything
    std::wstring only_under;               // tests: refuse anything outside this folder
};

// One file, folder or link that a plan covers, as it was on disk.
struct Entry {
    static constexpr uint32_t kNone = 0xFFFFFFFFu;
    enum Keep : uint8_t { goes = 0, skipped = 1, holds_skipped = 2 };
    uint32_t parent = kNone, first_child = kNone, next_sib = kNone;
    uint32_t node = kNone;                 // in the scan's tree
    uint32_t name_off = 0, name_len = 0;
    uint32_t attrs = 0, links = 0;
    uint64_t id = 0, size = 0, alloc = 0;
    int64_t  mtime = 0, ctime = 0;         // 100 ns, as Windows has them
    uint8_t  keep = goes;
    bool     deleted = false;
};

struct Totals {
    uint64_t items = 0, files = 0, dirs = 0, bytes = 0, alloc = 0;
};

struct Item {
    std::wstring path, parent_path;
    uint64_t parent_id = 0;
    uint32_t volume = 0;
    uint32_t entry = Entry::kNone;
    int      tier = 2;
    bool     is_dir = false, is_link = false;
    Totals   totals;                       // what goes, not what is skipped
    uint64_t readonly = 0, hidden = 0, system = 0, hardlinks = 0;
    std::vector<std::string> warnings;     // codes
};

struct BinInfo {
    std::string code;                      // "" = the Recycle Bin works
    uint64_t used = 0, capacity = 0;       // bytes; capacity 0 = Windows does not say
};

struct Account {
    std::string name, sid;                 // whose Recycle Bin it is
    bool desktop = true;                   // the same as the one who is signed in
};

struct Plan {
    std::string id, scan;
    Mode mode = Mode::recycle;
    bool readonly = false, hidden = false, system = false;   // asked to include
    std::vector<Item> items;
    std::vector<Entry> entries;
    std::wstring names;
    Totals totals;
    uint64_t skipped_readonly = 0, skipped_hidden = 0, skipped_system = 0;
    uint64_t freed = 0;                    // disk space, for names that are the last one
    bool hardlinks_stay = false;           // some data has another name outside the plan
    std::vector<Refusal> blockers;         // not empty: this plan cannot be used
    std::vector<std::string> warnings;     // codes
    BinInfo bin;
    uint64_t made = 0;                     // clock of AdminMode
    uint64_t admin_gen = 0;

    // What has to be typed.
    bool     need_word() const { return mode == Mode::permanent; }
    uint64_t need_count() const;           // 0 = not asked
    std::vector<std::wstring> need_paths() const;

    std::wstring name_of(const Entry& e) const { return names.substr(e.name_off, e.name_len); }
    std::wstring path_of(uint32_t entry) const;
};

// A delete names the scan, the way and the number of things it is about; they
// have to be those of the plan. "" or plan-mismatch.
std::string match_refusal(const Plan& p, const std::string& scan, const std::string& mode, uint64_t items);

struct Confirm {
    std::string word;
    uint64_t count = 0;
    std::vector<std::string> paths;
};
// "" or confirm-required, confirm-count-mismatch, confirm-path-required.
std::string confirm_refusal(const Plan& p, const Confirm& c);

// Plans wait here for their confirmation: five minutes, one use.
class PlanStore {
public:
    static constexpr uint64_t kGoodForMs = 5ull * 60 * 1000;
    static constexpr size_t kMaxPlans = 8;
    std::string add(std::shared_ptr<Plan> p, uint64_t now, uint64_t admin_gen);
    // Looks without using it up. Null with the reason in `code`.
    std::shared_ptr<Plan> find(const std::string& id, uint64_t now, uint64_t admin_gen, std::string& code);
    bool take(const std::string& id);      // true once
    void drop_all();
private:
    std::mutex mu_;
    std::vector<std::shared_ptr<Plan>> plans_;
    std::vector<std::string> used_;
};

// What a scan has to say about the things that were picked in it.
struct ScanView {
    const Tree* tree = nullptr;
    bool index_scan = false;               // read from the NTFS index, not folder by folder
    bool filtered = false;                 // the scan was told to leave something out
    bool depth_capped = false;
    bool follow_links = false;
    bool with_meta = false;
};
struct Target {
    std::wstring path;
    uint32_t node = Entry::kNone;
};
struct Failure {
    std::wstring path;
    std::string code, message;
};
struct Result {
    std::string state = "completed";       // completed, partial, failed, cancelled
    Totals done;
    uint64_t freed = 0;
    uint64_t failed = 0;                   // all of them; `failures` holds the first ones
    std::vector<Failure> failures;
    uint64_t skipped = 0;
    std::vector<uint32_t> removed;         // scan nodes that are gone, topmost only
    // Folders that are still there and lost something. Their date changed with
    // that, which is our doing and no news from elsewhere. Unix seconds.
    struct Touched { uint32_t node; bool parent_of; int64_t before, after; };
    std::vector<Touched> touched;
};
struct Progress {
    std::atomic<bool> cancel{false};
    std::atomic<uint64_t> done{0}, bytes{0}, beat{0};
};

// Letters count as equal in either case, the way NTFS compares names.
bool same_name(const std::wstring& a, const std::wstring& b);

// What the page and `volundex delete --json` get. A plan lists its first items.
void plan_json(Json& j, const Plan& p, const Account& who);
void result_json(Json& j, const Result& r, Mode mode, const Account& who);
void refusal_json(Json& j, const Refusal& why);

#if defined(_WIN32)
Gate gate_of_this_process();               // supported, elevated, session0
Roots system_roots();
Account token_account();
bool open_recycle_bin();

// What only the Windows shell can do. Tests put their own here.
struct MoveOutcome {
    std::string code;                      // "" = it is in the Recycle Bin
    std::string message;
};
struct ShellOps {
    std::function<BinInfo(const std::wstring& root)> bin;
    // `still_the_one` is asked at the last moment before Windows takes over.
    std::function<MoveOutcome(const std::wstring& path, const std::function<bool()>& still_the_one,
                              const std::atomic<bool>& cancel)> move;
    // Is this path in the Recycle Bin? Where an item is afterwards decides what
    // the result says, not what Windows answered.
    std::function<bool(const std::wstring& at)> holds;
};
ShellOps windows_shell();

struct BuildInput {
    std::vector<Target> targets;
    const ScanView* scan = nullptr;        // null: the command line names paths itself
    Mode mode = Mode::recycle;
    bool readonly = false, hidden = false, system = false;
    const Roots* roots = nullptr;
    const ShellOps* shell = nullptr;
    Limits limits;
    const std::atomic<bool>* cancel = nullptr;
};
// Reads only. Null when the request as a whole is refused; a plan that has
// blockers says what is wrong with single items and cannot be carried out.
std::shared_ptr<Plan> build_plan(const BuildInput& in, Refusal& why);

// One plan being carried out. check() compares the whole selection with the
// disk again and keeps it open; nothing has changed when it says no.
class Run {
public:
    Run(std::shared_ptr<Plan> plan, const Limits& limits);
    ~Run();
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;
    bool check(const Roots& roots, Refusal& why);
    Result go(const ShellOps& shell, Progress& progress);
private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

bool delete_selftest(std::string& report);
// Tests delete only in "%TEMP%\\volundex-delete-...", with no link on the way.
bool delete_fixture_path_ok(const std::wstring& path);
#endif

} // namespace volundex::del
