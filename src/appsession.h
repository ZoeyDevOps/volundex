// Volundex - lifetime of the desktop app (the server behind the app window)
// SPDX-License-Identifier: Apache-2.0
//
// `volundex serve --app` has no console to close and no Ctrl+C, so the windows
// themselves decide when it ends: each page reports "open" when it loads and
// every 30 s after that, "closed" when it goes away, and "frozen" when the
// browser suspends it. The rules live here, with the clock passed in, so the
// selftest can walk through hours in a microsecond.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>

namespace volundex {

class AppSession {
public:
    // A first browser start on a cold machine can take a minute.
    static constexpr uint64_t kFirstWindowMs = 3 * 60 * 1000;
    // A reload is "closed" followed by "open" from the new page.
    static constexpr uint64_t kReloadGraceMs = 5 * 1000;
    // Chromium lets a hidden page run its timers once a minute, so five silent
    // minutes mean the browser is gone (crashed or killed), not minimised.
    static constexpr uint64_t kSilentMs = 5 * 60 * 1000;
    // A suspended page sends nothing at all until the user comes back to it.
    static constexpr uint64_t kFrozenMs = 24ull * 60 * 60 * 1000;
    static constexpr size_t kMaxWindows = 64;

    // Opens exactly one door: reporting a window as closed. When the app's
    // window is the last one, the browser drops its session cookies while it
    // shuts down, so the page's goodbye arrives without the token cookie.
    std::string close_key;

    // Optional folder the page scans as soon as it opens (UTF-8).
    std::string start_path;

    void begin(uint64_t now) {
        std::lock_guard<std::mutex> g(mu_);
        began_ = now;
        empty_since_ = now;
    }

    // Returns false for an unknown state or an unusable id.
    bool note(const std::string& id, const std::string& state, uint64_t now) {
        if (id.empty() || id.size() > 64) return false;
        const bool open = state == "open", frozen = state == "frozen";
        if (!open && !frozen && state != "closed") return false;
        std::lock_guard<std::mutex> g(mu_);
        drop_silent(now);
        if (open || frozen) {
            if (!windows_.count(id) && windows_.size() >= kMaxWindows) return false;
            windows_[id] = Window{now, frozen};
            seen_ = true;
            return true;
        }
        if (windows_.erase(id) && windows_.empty()) empty_since_ = now;
        return true;
    }

    bool should_exit(uint64_t now) {
        std::lock_guard<std::mutex> g(mu_);
        drop_silent(now);
        if (!windows_.empty()) return false;
        return now - empty_since_ >= (seen_ ? kReloadGraceMs : kFirstWindowMs);
    }

    size_t windows() {
        std::lock_guard<std::mutex> g(mu_);
        return windows_.size();
    }

private:
    struct Window { uint64_t last = 0; bool frozen = false; };

    void drop_silent(uint64_t now) {
        bool dropped = false;
        for (auto it = windows_.begin(); it != windows_.end();) {
            const uint64_t limit = it->second.frozen ? kFrozenMs : kSilentMs;
            if (now - it->second.last >= limit) { it = windows_.erase(it); dropped = true; }
            else ++it;
        }
        if (dropped && windows_.empty()) empty_since_ = now;
    }

    std::mutex mu_;
    std::map<std::string, Window> windows_;
    uint64_t began_ = 0;
    uint64_t empty_since_ = 0;
    bool seen_ = false;
};

} // namespace volundex
