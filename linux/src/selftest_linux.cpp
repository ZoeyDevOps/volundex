// Volundex - Linux selftest suite (`volundex selftest`)
// SPDX-License-Identifier: Apache-2.0
//
// Real checks on the shared modules (tree, query, runsettings, targets) and on
// the POSIX walker. Everything runs in a scratch directory under /tmp that is
// created and removed here, so the suite needs no elevation and leaves
// nothing behind.
#include "selftest_linux.h"

#include "common.h"
#include "query.h"
#include "runsettings.h"
#include "targets.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace volundex {

namespace {

struct Suite {
    std::string out;
    bool ok = true;
    int passed = 0, failed = 0;
    void add(const char* name, bool cond, const std::string& detail = {}) {
        out += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) out += "  (" + detail + ")";
        out += "\n";
        if (cond) ++passed; else { ++failed; ok = false; }
    }
};

bool write_file_bytes(const std::string& path, size_t n, char fill = 'x') {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    std::string b(n, fill);
    const bool ok = n == 0 || write(fd, b.data(), b.size()) == (ssize_t)b.size();
    close(fd);
    return ok;
}

bool mkdir_p(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
    }
    struct stat sb;
    return stat(path.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode);
}

} // namespace

bool linux_selftest(std::string& out) {
    Suite s;

    // ------------------------------------------------------------ tree API
    {
        Tree t;
        const uint32_t a = t.add_node(0, L"a", 1, NF_DIR);
        const uint32_t b = t.add_node(a, L"b.txt", 5, 0);
        t.nodes[b].size = 100;
        const uint32_t c = t.add_node(a, L"c.bin", 5, 0);
        t.nodes[c].size = 50;
        t.aggregate();
        s.add("tree/add", t.node_count() == 4, std::to_string(t.node_count()));
        s.add("tree/root-size", t.nodes[0].size == 150, std::to_string(t.nodes[0].size));
        s.add("tree/files", t.nodes[0].files == 2, std::to_string(t.nodes[0].files));
        s.add("tree/dirs", t.nodes[0].dirs == 1, std::to_string(t.nodes[0].dirs));
        s.add("tree/name_of", t.name_of(b) == L"b.txt");
        s.add("tree/path_of", (t.path_of(b)).find("a/b.txt") != std::string::npos, t.path_of(b));
        s.add("tree/depth", t.nodes[b].depth == 2, std::to_string(t.nodes[b].depth));
        s.add("tree/hardlink-flag",
              (t.nodes[c].flags & NF_DIR) == 0 &&
                  (t.nodes[c].flags & NF_REPARSE) == 0);
    }

    // ------------------------------------------------------------ match_glob
    s.add("glob/star", match_glob(L"*.tmp", L"a.tmp"));
    s.add("glob/case", match_glob(L"*.TMP", L"a.tmp"));
    s.add("glob/nomatch", !match_glob(L"*.tmp", L"a.txt"));
    s.add("glob/question", match_glob(L"a?c", L"abc"));

    // ------------------------------------------------------------ scratch dir
    const std::string base = "/tmp/volundex-linux-selftest-" + std::to_string((long long)getpid());
    // A stale tree from a killed run must not poison the suite.
    std::string rm = "rm -rf '" + base + "'";
    if (system(rm.c_str()) != 0) { /* best effort */ }
    if (!mkdir_p(base)) {
        s.add("scratch/mkdir", false, base);
        out = s.out;
        return false;
    }
    s.add("scratch/mkdir", true, base);

    const std::string d1 = base + "/one";
    const std::string d2 = base + "/one/two";
    const std::string d3 = base + "/skipme";
    if (!mkdir_p(d1) || !mkdir_p(d2) || !mkdir_p(d3)) s.add("scratch/nested-mkdir", false);
    const bool w1 = write_file_bytes(d1 + "/a.txt", 1000);
    const bool w2 = write_file_bytes(d1 + "/b.bin", 2000);
    const bool w3 = write_file_bytes(d2 + "/deep.txt", 500);
    const bool w4 = write_file_bytes(d1 + "/.hidden", 100);
    const bool w5 = write_file_bytes(d1 + "/skip.tmp", 300);
    const bool w6 = write_file_bytes(d3 + "/inner.txt", 4000);
    s.add("scratch/files-written", w1 && w2 && w3 && w4 && w5 && w6);
    // Two names for one inode.
    const bool hl = link((d1 + "/a.txt").c_str(), (d1 + "/a-link.txt").c_str()) == 0;
    s.add("scratch/hardlink", hl);
    // A symlink loop and a symlink to a directory.
    const bool sl = symlink("../..", (d2 + "/loop").c_str()) == 0;
    const bool sd = symlink("../skipme", (d1 + "/to-skipme").c_str()) == 0;
    s.add("scratch/symlinks", sl && sd);

    auto walk = [&](const ScanOptions& o, Tree& t, ScanStats& st, std::string& err) {
        t.clear();
        st.reset();
        std::atomic<bool> cancel{false};
        return scan_walk(o, t, st, err, &cancel);
    };

    // -------------------------------------------------------- basic walk
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/basic-ok", ok && err.empty(), err);
        s.add("walk/basic-root-label",
              (t.path_of(0)) == base, (t.path_of(0)));
        // entries: 3 dirs, 6 regular files, 1 hardlink alias and 2 symlinks.
        // An unfollowed symlink is a file carrying its own link length, so
        // "../.." adds 5 bytes and "../skipme" adds 9.
        s.add("walk/basic-files", st.files.load() == 8, std::to_string(st.files.load()));
        s.add("walk/basic-dirs", st.dirs.load() == 3, std::to_string(st.dirs.load()));
        // bytes: 1000 + 2000 + 500 + 100 + 300 + 4000 + 5 + 9 = 7914
        // (a.txt counted once: its second name is weightless)
        s.add("walk/basic-bytes", st.bytes.load() == 7914, std::to_string(st.bytes.load()));
        s.add("walk/basic-links", st.links.load() == 1, std::to_string(st.links.load()));
        s.add("walk/basic-link-saved", st.link_saved.load() == 1000,
              std::to_string(st.link_saved.load()));
        s.add("walk/basic-entries", st.entries.load() == 12, std::to_string(st.entries.load()));
        s.add("walk/basic-errors", st.errors.load() == 0, st.last_error);
        t.aggregate();
        s.add("walk/basic-root-bytes", t.nodes[0].size == 7914, std::to_string(t.nodes[0].size));
        s.add("walk/basic-files-agree", t.nodes[0].files == st.files.load());
        // root children: one, skipme
        s.add("walk/basic-children", t.nodes[0].dirs == 3, std::to_string(t.nodes[0].dirs));
    }

    // ------------------------------------------------------- walk + exclude
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.excludes = {"*.tmp", "skipme"};
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/exclude-ok", ok);
        s.add("walk/exclude-filtered", st.filtered.load() == 2, std::to_string(st.filtered.load()));
        s.add("walk/exclude-bytes", st.bytes.load() == 1000 + 2000 + 500 + 100 + 5 + 9,
              std::to_string(st.bytes.load()));
        s.add("walk/exclude-dir-not-descended", st.entries.load() == 11,
              std::to_string(st.entries.load()));
        bool has_skip = false;
        for (uint32_t i = 0; i < t.node_count(); ++i)
            if (t.name_of(i) == L"skipme" || t.name_of(i) == L"skip.tmp") has_skip = true;
        s.add("walk/exclude-no-node", !has_skip);
    }

    // ------------------------------------------------ walk + exclude_query
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.exclude_query = "ext:=:.bin, name:glob:.hidden";
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/exclude-query-ok", ok, err);
        s.add("walk/exclude-query-filtered", st.filtered.load() == 2,
              std::to_string(st.filtered.load()));
        s.add("walk/exclude-query-bytes", st.bytes.load() == 1000 + 500 + 300 + 4000 + 5 + 9,
              std::to_string(st.bytes.load()));
        bool has_bin = false;
        for (uint32_t i = 0; i < t.node_count(); ++i)
            if (t.name_of(i) == L"b.bin" || t.name_of(i) == L".hidden") has_bin = true;
        s.add("walk/exclude-query-no-node", !has_bin);
    }

    // --------------------------------------------------- walk + depth cap
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.max_depth = 1;
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/depth-ok", ok);
        // one/, skipme/ are depth 1 and not descended: no children of theirs.
        s.add("walk/depth-dirs", st.dirs.load() == 2, std::to_string(st.dirs.load()));
        s.add("walk/depth-files", st.files.load() == 0, std::to_string(st.files.load()));
        s.add("walk/depth-entries", st.entries.load() == 2, std::to_string(st.entries.load()));
        s.add("walk/depth-no-stop-note", st.depth_stops.load() == 0);
    }

    // ---------------------------------------------------- walk + no dedupe
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.dedupe_hardlinks = false;
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/nodedupe-ok", ok);
        s.add("walk/nodedupe-links", st.links.load() == 0);
        s.add("walk/nodedupe-files", st.files.load() == 9, std::to_string(st.files.load()));
        s.add("walk/nodedupe-bytes", st.bytes.load() == 8914, std::to_string(st.bytes.load()));
    }

    // ------------------------------------------------- walk + follow-reparse
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.follow_reparse = true;
        o.dedupe_hardlinks = false;
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/follow-ok", ok);
        // to-skipme -> skipme: inner.txt counted twice; the loop symlink
        // resolves to an ancestor already walked and is reported as a cycle,
        // never walked twice.
        s.add("walk/follow-cycle-error", st.errors.load() >= 1 &&
                                             st.last_error.find("cycle") != std::string::npos,
              st.last_error);
        s.add("walk/follow-entries-terminate", t.node_count() == 13,
              std::to_string(t.node_count()));
        // The followed link reaches skipme through one name or the other; the
        // visited guard means the directory is walked once, so inner.txt is
        // present exactly once and the second name is the cycle error above.
        int inners = 0;
        std::string inner;
        for (uint32_t i = 0; i < t.node_count(); ++i)
            if (t.name_of(i) == L"inner.txt") {
                ++inners;
                if (inner.empty()) inner = t.path_of(i);
            }
        s.add("walk/follow-descends", inners == 1 && !inner.empty(),
              (inner) + " x" + std::to_string(inners));
    }

    // -------------------------------------------------- follow off: symlinks
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.dedupe_hardlinks = false;
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/symlink-not-followed-ok", ok);
        int links = 0, hidden = 0;
        for (uint32_t i = 0; i < t.node_count(); ++i) {
            if (t.nodes[i].flags & NF_REPARSE) ++links;
            if (t.nodes[i].flags & NF_HIDDEN) ++hidden;
        }
        s.add("walk/symlink-nf-reparse", links == 2, std::to_string(links));
        s.add("walk/symlink-dotfile-hidden", hidden == 1, std::to_string(hidden));
        s.add("walk/symlink-not-dir", st.dirs.load() == 3, std::to_string(st.dirs.load()));
    }

    // ---------------------------------------------------------- include-only
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.dedupe_hardlinks = false;
        o.include_only.exts = {"txt"};
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/include-only-ok", ok);
        const uint64_t before = st.bytes.load();
        tree_apply_include_only(t, o.include_only, &st);
        // .txt files: a.txt (1000), a-link.txt (1000), deep.txt (500) and
        // inner.txt (4000); the symlink names carry no .txt suffix.
        s.add("walk/include-only-bytes", t.nodes[0].size == 6500, std::to_string(t.nodes[0].size));
        s.add("walk/include-only-stats", st.bytes.load() == 6500, std::to_string(st.bytes.load()));
        s.add("walk/include-only-smaller", st.bytes.load() < before);
    }

    // ------------------------------------------------------- error handling
    {
        ScanOptions o;
        o.path = utf8_to_wide(base + "/does-not-exist");
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/missing-root", ok && st.errors.load() == 1 &&
                                       st.last_error.find("open:") != std::string::npos,
              st.last_error);
    }
    {
        ScanOptions o;
        o.path = utf8_to_wide(base);
        o.threads = 4;
        o.excludes = {"*"};
        Tree t; ScanStats st; std::string err;
        const bool ok = walk(o, t, st, err);
        s.add("walk/exclude-all-ok", ok);
        s.add("walk/exclude-all-empty", t.node_count() == 1 && st.bytes.load() == 0 &&
                                            st.filtered.load() >= 1,
              std::to_string(t.node_count()));
    }

    // ------------------------------------------- runsettings (pure, portable)
    {
        RunSettings rs; std::string err;
        const std::string text =
            "{\"targets\": [\"/tmp\"], \"threads\": 4, \"eventlog\": false}";
        s.add("selftest/settings-parse", runsettings_parse(text, rs, err) &&
                                             rs.profile.threads == 4, err);
        const std::string canon = runsettings_canonical_text(rs);
        RunSettings again;
        s.add("selftest/settings-canonical-roundtrip",
              runsettings_parse(canon, again, err) && again.profile.targets.size() == 1 &&
                  again.profile.targets[0] == "/tmp", err);
        RunSettingsOverrides ov;
        ov.profile.has_threads = true;
        ov.profile.threads = 2;
        runsettings_apply_overrides(rs, ov);
        s.add("selftest/settings-overrides", rs.profile.threads == 2);
        std::vector<std::string> changes;
        runsettings_changes(again, rs, changes);
        s.add("selftest/settings-changes", changes.size() == 1 && changes[0] == "threads: 4 -> 2",
              changes.empty() ? std::string() : changes[0]);
        RunSettings bad;
        s.add("selftest/settings-unknown-key",
              !runsettings_parse("{\"nope\": 1}", bad, err) &&
                  err.find("unknown key 'nope'") != std::string::npos, err);
    }

    // ------------------------------------------------------ targets (POSIX)
    {
        std::vector<std::string> list = targets_parse_list(
            "# comment\n\n  \"" + base + "\"\n/tmp\n# tail\n");
        s.add("selftest/targets-list", list.size() == 2 && list[0] == base && list[1] == "/tmp",
              std::to_string(list.size()));
        s.add("selftest/targets-bom",
              targets_file_text("\xEF\xBB\xBF" "a\nb\n") == "a\nb\n");
        s.add("selftest/targets-within",
              targets_is_within(L"/tmp/a/b", L"/tmp/a") && !targets_is_within(L"/tmp/ab", L"/tmp/a"));
        std::wstring dir, leaf;
        s.add("selftest/targets-split-glob",
              targets_split_glob(L"/tmp/*", dir, leaf) && dir == L"/tmp" && leaf == L"*");
        std::string err;
        s.add("selftest/targets-priority",
              targets_priority("idle", err) == -15 && targets_priority("normal", err) == 0 &&
                  targets_priority("bogus", err) == 0 && err.find("unknown priority") != std::string::npos,
              err);
        std::vector<std::wstring> pruned;
        s.add("selftest/targets-prune-nested",
              !targets_prune({L"/tmp", L"/tmp/a"}, pruned, err) && err.find("is inside") != std::string::npos,
              err);
        s.add("selftest/targets-prune-dup",
              targets_prune({L"/tmp", L"/tmp", L"/TMP"}, pruned, err) && pruned.size() == 2);
        std::vector<std::wstring> out;
        s.add("selftest/targets-resolve",
              targets_resolve({"/tmp"}, out, err) && out.size() == 1 &&
                  wide_to_utf8(out[0]) == "/tmp", err);
        std::vector<std::wstring> expanded;
        s.add("selftest/targets-glob",
              targets_expand_glob(base + "/o*", expanded, err) && expanded.size() == 1 &&
                  wide_to_utf8(expanded[0]) == d1, err + " " + std::to_string(expanded.size()));
        s.add("selftest/targets-glob-nothing",
              !targets_expand_glob(base + "/zz*", expanded, err) &&
                  err.find("matched nothing") != std::string::npos, err);
        std::vector<std::wstring> miss;
        s.add("selftest/targets-resolve-missing",
              !targets_resolve({base + "/nope"}, miss, err) &&
                  err.find("does not exist") != std::string::npos, err);
        const std::vector<DriveInfo> drives = drives_list();
        bool has_root = false;
        for (const auto& d : drives)
            if (d.path == "/" && d.ready && d.capacity > 0) has_root = true;
        s.add("selftest/targets-drives", has_root, std::to_string(drives.size()) + " mounts");
    }

    // ---------------------------------------------------------- query parse
    {
        QueryError qe;
        std::unique_ptr<Query> q = Query::compile("ext:=:.txt size:>=100", qe);
        s.add("selftest/query-compile", q != nullptr, qe.message);
        s.add("selftest/query-needs-no-path", q && !q->needs_path());
        QueryError qe2;
        std::unique_ptr<Query> bad = Query::compile("size:>", qe2);
        s.add("selftest/query-reject", bad == nullptr);
    }

    // ------------------------------------------------------------- cleanup
    if (system(rm.c_str()) != 0) { /* best effort */ }
    struct stat gone;
    s.add("scratch/cleanup", stat(base.c_str(), &gone) != 0, base);

    // One summary line so a reader sees the totals even when everything passed.
    s.out += "linux selftest: " + std::to_string(s.passed) + " passed, " +
             std::to_string(s.failed) + " failed\n";
    out = s.out;
    return s.ok;
}

} // namespace volundex
