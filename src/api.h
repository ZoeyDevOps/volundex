// Volundex - scan job registry and HTTP API
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "appsession.h"
#include "common.h"
#include "delete.h"
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace volundex {

struct ScanRequest {
    std::string path;
    std::string engine = "auto";
    int threads = 0;
    bool follow_reparse = false;
    bool include_meta = false;
    bool dedupe_hardlinks = true;
    std::vector<std::string> excludes;
    // Typed exclusion rules in the query language; see ScanOptions::exclude_query.
    std::string exclude_query;
    // Include-only filters (see IncludeOnly in common.h): applied to the
    // finished tree in dispatch/tree, so both engines get them for free.
    // Body keys: only_ext "jpg,png", only_newer "30d" (or days), only_owner
    // "DOMAIN\\user" (glob), only_archive_bit true.
    IncludeOnly include_only;
};

struct ScanJob {
    std::string id;
    ScanRequest req;
    std::wstring path;
    std::atomic<int> state{0};        // 0 running, 1 done, 2 error, 3 cancelled
    std::atomic<bool> cancel{false};
    std::chrono::steady_clock::time_point started;
    int64_t started_unix = 0;
    std::string error;
    std::string engine_used;
    Tree tree;                        // written by the worker, read only after state != 0
    ScanStats stats;
    LiveTotals live;                  // filled while state == 0, emptied before it changes
    ScanResult res;

    // Frozen at the transition out of "running" so a completed scan keeps the
    // duration it actually took instead of reporting wall-clock-since-start
    // forever. -1 = not finished yet.
    std::atomic<double> final_elapsed{-1.0};

    // Things that were deleted with Volundex after this scan was made.
    uint64_t deleted_items = 0;
    int64_t  deleted_unix = 0;

    double elapsed_s() const {
        const double f = final_elapsed.load();
        if (f >= 0.0) return f;
        auto d = std::chrono::steady_clock::now() - started;
        return std::chrono::duration<double>(d).count();
    }
    void freeze_elapsed() {
        auto d = std::chrono::steady_clock::now() - started;
        final_elapsed.store(std::chrono::duration<double>(d).count());
    }
    const char* state_name() const {
        switch (state.load()) {
            case 0: return "running";
            case 1: return "done";
            case 2: return "error";
            default: return "cancelled";
        }
    }
};

class ScanRegistry {
public:
    static ScanRegistry& instance();
    std::shared_ptr<ScanJob> create(const ScanRequest& req, std::string& err);
    // Opens a saved .volundex snapshot as a finished, browsable scan:
    // the job carries the loaded tree and the
    // ordinary /tree, /children, /find, /export routes work on it unchanged.
    std::shared_ptr<ScanJob> open_snapshot(const std::string& path, std::string& err);
    std::shared_ptr<ScanJob> get(const std::string& id);
    std::vector<std::shared_ptr<ScanJob>> list();
    void remove(const std::string& id);
    size_t count();
    // The finished scan `id` after a delete: the same without those nodes. It
    // gets an id of its own and the old one is gone, so that a node number can
    // never come to mean another file. Returns the new id, or "".
    std::string without(const std::string& id, const std::vector<uint32_t>& removed,
                        const std::vector<del::Result::Touched>& dates, uint64_t items);

private:
    std::mutex mu_;
    std::map<std::string, std::shared_ptr<ScanJob>> jobs_;
    uint64_t seq_ = 0;
};

// Normalises "c:", "C:/x", "C:\x\" into "C:\x"; returns false if the target is
// not an existing directory / drive root.
bool normalise_target(const std::string& in, std::wstring& out, std::string& err);

// True when the path ends in ".volundex" (case-insensitive). Kept out of the
// directory scan so the extension rule is testable in `volundex selftest`.
bool is_snapshot_name(const std::string& path);

// Resolves a snapshot path inside base_dir (save, open and diff). Refuses
// escapes and leaf names Windows would silently rewrite (ADS ':', '..',
// trailing dot/space, reserved device names). Exported for `volundex selftest`.
bool resolve_confined_for_selftest(const std::string& raw, const std::string& base_dir,
                                   std::string& out, std::string& err);

// Registers every route on the server. `data_dir` (optional) is the base data
// directory (--data-dir); snapshot writes and loads are confined to its
// "snapshots" subdirectory. Empty means %LOCALAPPDATA%\Volundex, or
// VOLUNDEX_DATA_DIR when that environment variable is set. `eventlog_on` also
// routes the audit trail and failed requests to the Windows Application log
// (source Volundex, Event ID 1002); the audit file is always written.
//
// `app` is what a server behind a window adds to a plain `volundex serve`:
//   prefs    the page's display settings are kept in <data dir>\ui.json. The
//            browser files them per port, and the app gets a new port on every
//            start, so without this it would forget the theme each time.
//   session  the open windows; `volundex serve --app` ends when they are closed.
//   open_key the key in the address the browser is started with (below).
//   routable the server listens on more than this computer (--bind): requests
//            may name it by any IP address or by the computer's own names.
//
// A command line can be read by other programs, on Linux by other users too,
// and an address ends up in the browser's history. So the browser is started
// with a key that is good for one page load within two minutes; the page
// answers with the cookie that carries the real token. The sign-in link that
// `serve` prints in a terminal carries such a key too, good for ten minutes.
class OpenKey {
public:
    // A new key; the one before it stops working.
    std::string issue(uint64_t good_for_ms = 120000);
    bool take(const std::string& key);      // true once
private:
    std::mutex mu_;
    std::string key_;
    uint64_t until_ = 0;                    // awake_ms()
};
struct AppOptions {
    bool prefs = false;
    std::shared_ptr<AppSession> session;
    std::shared_ptr<OpenKey> open_key;
    bool routable = false;
    del::Gate gate;                               // may Admin mode be turned on here
    std::shared_ptr<struct DeleteSeams> seams;    // tests only, see api_delete.h
    std::shared_ptr<class DeleteApi> deletes;     // set by register_api
};
// 32 hexadecimal digits from the system's random source.
std::string random_key();
// A token travels in a header, a cookie and an address: printable ASCII without
// spaces, quotes, commas, semicolons and backslashes, at most 1024 characters.
bool token_text_ok(const std::string& token);
// --token-file: the token in the first line of `path`, so that it is on no
// command line, where other programs can read it. On Linux a file that does
// not exist yet is made with a new token, for its owner only, and one that
// other users can read is refused.
bool token_from_file(const std::string& path, std::string& token, std::string& err);
// "http://127.0.0.1:8080/" for the address `serve` listens on.
std::string serve_base_url(const std::string& bind, int port);
// The address with a key that signs a browser in once, within ten minutes.
std::string sign_in_link(const std::string& base, OpenKey& key);
// What `serve` prints about getting in. Output that is not a terminal ends up
// in log files, so it gets the plain address: no key and no token. `made` says
// that this start made the token itself, `opening` that a browser follows.
std::string serve_greeting(const std::string& base, const std::string& token, bool made,
                           bool terminal, bool opening, OpenKey& key);
void register_api(class HttpServer& srv, const std::string& token,
                  const std::string& data_dir = {}, bool eventlog_on = false,
                  const AppOptions& app = {});
void register_api(class HttpServer& srv, const std::string& token,
                  const std::string& data_dir, bool eventlog_on, AppOptions& app);
std::string http_roundtrip_for_selftest(int port, const std::string& req);

// Milliseconds that stand still while the computer sleeps, so a laptop that
// was closed for the night does not look like a browser that went away.
uint64_t awake_ms();

// Reads one snapshot header (root path) for the snapshot list.
bool snapshot_header(const std::string& path, std::string& root, std::string& err);

// Selftest group for the HTTP API surface: target refusals (device/UNC
// spellings), error-body bounds, and live-server protocol checks (auth, HEAD,
// header cap, slowloris). Lives in api.cpp because it drives api-internal
// helpers directly.
bool api_selftest(std::string& report);

} // namespace volundex
