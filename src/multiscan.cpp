// Volundex - one scan over several folders, and the search result that names them
//
// Shared by the Windows and the Ubuntu program. Each folder is scanned on its
// own; the results are joined under a root called "(multi)" that is no folder
// itself, so Tree::path_of() leaves it out of every path.
//
// SPDX-License-Identifier: Apache-2.0
#include "targets.h"
#include "api.h"
#include "query.h"
#include <algorithm>
#include <chrono>
#include <mutex>

namespace volundex {

// ------------------------------------------------------------- multi-path scan
namespace {

// Deep copy of one source node (and its subtree) into the merged tree. Sizes,
// allocation and flags are copied per node; rollups are rebuilt by
// Tree::aggregate() at the end, which also relinks the sibling lists. The
// recursion depth is bounded by the walker's kMaxDepth, so the stack cannot blow
// up on a hostile tree.
// `moved` receives the new id of every copied node.
void copy_subtree(Tree& dst, uint32_t dst_parent, const Tree& src, uint32_t src_node,
                  std::vector<uint32_t>& moved) {
    const Node& sn = src.nodes[src_node];
    const uint32_t id = dst.add_node(dst_parent, src.names.data() + sn.name_off,
                                     sn.name_len, sn.flags);
    Node& dn = dst.nodes[id];
    dn.size = sn.size;
    dn.alloc = sn.alloc;
    dn.mtime = sn.mtime;
    dn.ctime = sn.ctime;
    dn.errors = sn.errors;
    dn.ads_streams = sn.ads_streams;
    dn.link_count = sn.link_count;
    dn.ads_bytes = sn.ads_bytes;
    dn.comp_logical = sn.comp_logical;
    dn.comp_alloc = sn.comp_alloc;
    dn.comp_stored = sn.comp_stored;
    dn.slack = sn.slack;
    moved[src_node] = id;
    for (uint32_t c = sn.first_child; c != Node::kNoNode; c = src.nodes[c].next_sib)
        copy_subtree(dst, id, src, c, moved);
}

} // namespace

bool scan_targets(const std::vector<std::wstring>& paths, const ScanOptions& opt,
                  Tree& tree, ScanStats& st, ScanResult& out,
                  std::vector<RootTotal>* per_root, std::atomic<bool>* cancel) {
    out = ScanResult{};
    if (paths.empty()) { out.error = "no scan targets"; return false; }

    if (per_root) per_root->clear();
    if (paths.size() == 1) {
        // The single-path path is the historical path: same options, same
        // dispatcher, same tree shape - byte-identical behaviour.
        ScanOptions single = opt;
        single.path = paths[0];
        const bool ok = scan_dispatch(single, tree, st, out, cancel);
        if (ok && per_root) {
            RootTotal rt;
            rt.path = paths[0];
            rt.size = tree.nodes[tree.root].size;
            rt.alloc = tree.nodes[tree.root].alloc;
            rt.files = out.files;
            rt.dirs = out.dirs;
            per_root->push_back(rt);
        }
        return ok;
    }

    const auto t0 = std::chrono::steady_clock::now();
    tree.clear();
    tree.nodes[0].flags = NF_DIR;
    tree.nodes[0].name_off = 0;
    tree.nodes[0].name_len = (uint32_t)(sizeof(kMultiRoot) / sizeof(wchar_t) - 1);
    tree.names.assign(kMultiRoot);

    std::string engine;
    bool same_engine = true;
    for (const auto& p : paths) {
        Tree sub;
        ScanStats sub_st;
        ScanResult sub_res;
        ScanOptions so = opt;
        so.path = p;
        if (!scan_dispatch(so, sub, sub_st, sub_res, cancel)) {
            out.error = wide_to_utf8(p) + ": " + sub_res.error;
            st.denied_opens += sub_res.denied_opens;
            st.errors += sub_res.errors;
            out.denied_opens = st.denied_opens.load();
            out.errors = st.errors.load();
            return false;
        }
        if (engine.empty()) engine = sub_res.engine_used;
        else if (engine != sub_res.engine_used) same_engine = false;

        const uint32_t top = tree.add_node(0, p.data(), p.size(), NF_DIR);
        tree.nodes[top].mtime = sub.nodes[sub.root].mtime;
        tree.nodes[top].ctime = sub.nodes[sub.root].ctime;
        tree.nodes[top].errors = sub.nodes[sub.root].errors;
        std::vector<uint32_t> moved(sub.nodes.size(), Node::kNoNode);
        for (uint32_t c = sub.nodes[sub.root].first_child; c != Node::kNoNode;
             c = sub.nodes[c].next_sib)
            copy_subtree(tree, top, sub, c, moved);
        for (const Tree::Link& l : sub.links)
            if (l.name < moved.size() && l.owner < moved.size() &&
                moved[l.name] != Node::kNoNode && moved[l.owner] != Node::kNoNode)
                tree.links.push_back({moved[l.name], moved[l.owner]});

        if (per_root) {
            RootTotal rt;
            rt.path = p;
            rt.size = sub.nodes[sub.root].size;
            rt.alloc = sub.nodes[sub.root].alloc;
            rt.files = sub_res.files;
            rt.dirs = sub_res.dirs;
            per_root->push_back(rt);
        }

        // The sub-scan owned its own counters; hand their totals to the caller's
        // stats so the printed line and any hardlink note cover the whole set.
        st.files.fetch_add(sub_st.files.load(), std::memory_order_relaxed);
        st.dirs.fetch_add(sub_st.dirs.load(), std::memory_order_relaxed);
        st.bytes.fetch_add(sub_st.bytes.load(), std::memory_order_relaxed);
        st.errors.fetch_add(sub_st.errors.load(), std::memory_order_relaxed);
        st.denied_opens.fetch_add(sub_st.denied_opens.load(), std::memory_order_relaxed);
        st.links.fetch_add(sub_st.links.load(), std::memory_order_relaxed);
        st.link_saved.fetch_add(sub_st.link_saved.load(), std::memory_order_relaxed);
        st.filtered.fetch_add(sub_st.filtered.load(), std::memory_order_relaxed);
        st.entries.fetch_add(sub_st.entries.load(), std::memory_order_relaxed);
        st.depth_stops.fetch_add(sub_st.depth_stops.load(), std::memory_order_relaxed);
        if (!sub_st.depth_note.empty()) {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (st.depth_note.empty()) st.depth_note = sub_st.depth_note;
        }
        if (!sub_st.last_error.empty()) {
            std::lock_guard<std::mutex> g(st.err_mu);
            if (st.last_error.empty()) st.last_error = sub_st.last_error;
        }
        // Refusals are per root; keep every root's tally visible.
        for (const std::string& w : sub_res.warnings) out.warnings.push_back(w);
        out.refused += sub_res.refused;
    }

    tree.aggregate();
    out.ok = true;
    out.engine_used = same_engine ? engine : "mixed";
    out.depth_capped = st.depth_stops.load() != 0;
    // Rollups from the merged tree, not the raw counters: the named-root nodes
    // are directories in the combined tree, and every export counts them that
    // way, so the summary line must agree with the exports. (For files the two
    // agree by the hardlink invariant; for dirs the rollup is the honest number.)
    out.files = tree.nodes[tree.root].files;
    out.dirs = tree.nodes[tree.root].dirs;
    out.errors = st.errors.load();
    out.denied_opens = st.denied_opens.load();
    {
        std::lock_guard<std::mutex> g(st.err_mu);
        if (out.error.empty()) out.error = st.last_error;
    }
    out.bytes = tree.nodes[tree.root].size;
    out.alloc = tree.nodes[tree.root].alloc;
    const auto d = std::chrono::steady_clock::now() - t0;
    out.elapsed_s = std::chrono::duration<double>(d).count();
    return true;
}

// ------------------------------------------------------------- search result
// Structured search result list (parity row 54): the same hit list
// the CLI prints, as JSON, optionally written to a file so a search can be
// kept and worked through after the command exits. Shape mirrors the HTTP
// /search response so scripts can consume either surface unchanged.
std::string find_result_json(const Tree& tree, const std::string& query_label,
                             const std::vector<FindHit>& hits, bool truncated) {
    // Multi-root search (row 156): when the scan combined several paths under
    // the `(multi)` virtual root, name the roots and tag each hit with the root
    // it came from, matching the HTTP /find?roots= shape.
    const std::string root_label = tree.path_of(tree.root);
    std::vector<std::string> roots;
    if (root_label == "(multi)") {
        for (uint32_t c = tree.nodes[tree.root].first_child;
             c != Node::kNoNode && c < tree.nodes.size() &&
             roots.size() < tree.nodes.size(); c = tree.nodes[c].next_sib) {
            roots.push_back(wide_to_utf8(tree.name_of(c)));
        }
        // Children are linked newest-first; restore the original scan order.
        std::reverse(roots.begin(), roots.end());
    }
    auto ci_prefix = [](const std::string& s, const std::string& p) {
        if (s.size() < p.size()) return false;
        for (size_t i = 0; i < p.size(); ++i) {
            unsigned char a = (unsigned char)s[i], b = (unsigned char)p[i];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
            if (a != b) return false;
        }
        return true;
    };
    auto root_of = [&](const std::string& path) {
        for (const std::string& r : roots) {
            // "C:\\" ends in a separator itself; a longer root needs one after it.
            if (ci_prefix(path, r) && (path.size() == r.size() || r.back() == '\\' || r.back() == '/' ||
                                       path[r.size()] == '\\' || path[r.size()] == '/'))
                return r;
        }
        return std::string();
    };
    Json j;
    j.obj();
    j.key("root").v(root_label);
    j.key("query").v(query_label);
    j.key("truncated").v(truncated);
    j.key("count").v((unsigned long long)hits.size());
    if (roots.size() > 1) {
        j.key("roots").arr();
        for (const std::string& r : roots) j.v(r);
        j.end_arr();
    }
    j.key("results").arr();
    for (const FindHit& h : hits) {
        const std::string hp = h.path.empty() ? tree.path_of(h.id) : h.path;
        j.obj();
        j.key("id").v((unsigned long long)h.id);
        j.key("name").v(h.name);
        j.key("path").v(hp);
        if (roots.size() > 1) j.key("root").v(root_of(hp));
        j.key("size").v((unsigned long long)h.size);
        j.key("alloc").v((unsigned long long)h.alloc);
        j.key("mtime").v((long long)h.mtime);
        j.key("is_dir").v(h.is_dir);
        if (!h.ext.empty()) j.key("ext").v(h.ext);
        j.end_obj();
    }
    j.end_arr();
    j.end_obj();
    return j.out;
}

} // namespace volundex
