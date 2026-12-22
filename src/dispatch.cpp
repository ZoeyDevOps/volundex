// Volundex - engine dispatch (MFT first, walker fallback)
// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include "query.h"
#include "ziptree.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace ntfs {
// implemented in mft.cpp / mft_none.cpp
bool ntfs_self_test(std::string& report);
} // namespace ntfs

namespace volundex {

bool ntfs_selftest(std::string& report) { return ntfs::ntfs_self_test(report); }

namespace {

// A volume root is the only place the MFT engine can start: "\\.\C:".
bool volume_root(const std::wstring& p, wchar_t& letter) {
    if (p.size() < 2 || p.size() > 3) return false;
    if (!iswalpha(p[0]) || p[1] != L':') return false;
    if (p.size() == 3 && p[2] != L'\\') return false;
    letter = (wchar_t)towupper(p[0]);
    return true;
}

bool can_open_volume(wchar_t letter) {
    std::wstring dev = L"\\\\.\\";
    dev.push_back(letter);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

void set_root(Tree& tree, const std::wstring& name) {
    tree.nodes[0].name_off = 0;
    tree.nodes[0].name_len = (uint32_t)name.size();
    tree.nodes[0].flags = NF_DIR;
    tree.nodes[0].parent = 0;
    tree.names.assign(name);
}

// The scanners list what is IN a folder, so nobody has seen the dates of the
// scanned folder itself yet.
void set_root_dates(Tree& tree, const std::wstring& path) {
    Node& r = tree.nodes[tree.root];
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(scanned_file(path).c_str(), GetFileExInfoStandard, &fa)) return;
    auto unix_of = [](const FILETIME& f) {
        ULARGE_INTEGER u;
        u.LowPart = f.dwLowDateTime;
        u.HighPart = f.dwHighDateTime;
        return u.QuadPart ? (int64_t)(u.QuadPart / 10000000ull) - 11644473600ll : 0;
    };
    r.mtime = std::max<int64_t>(0, unix_of(fa.ftLastWriteTime));
    r.ctime = std::max<int64_t>(0, unix_of(fa.ftCreationTime));
#else
    struct stat sb {};
    if (stat(wide_to_utf8(path).c_str(), &sb) == 0) r.mtime = (int64_t)sb.st_mtime;
#endif
}

// A .zip is a scan target in its own right. The extension is the trigger, but
// the file must exist and not be a directory - a folder called "archive.zip" is
// still a folder.
bool looks_like_zip(const std::wstring& p) {
    if (p.size() < 5) return false;
    std::wstring ext = p.substr(p.size() - 4);
    for (auto& ch : ext) ch = (wchar_t)towlower(ch);
    if (ext != L".zip") return false;
    const DWORD a = GetFileAttributesW(scanned_file(p).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace

bool scan_dispatch(const ScanOptions& opt, Tree& tree, ScanStats& st, ScanResult& out,
                   std::atomic<bool>* cancel) {
    auto t0 = std::chrono::steady_clock::now();
    timing_mark("scan: started");
    tree.clear();
    set_root(tree, opt.path);

    // Engine names are a closed set everywhere (API too): an unknown value
    // must not quietly fall through to the walker (review round 4).
    if (opt.engine != "auto" && opt.engine != "mft" && opt.engine != "walk" &&
        opt.engine != "vhd") {
        out.error = "engine: expected auto, mft or walk (got '" + opt.engine + "')";
        return false;
    }

    // Typed exclusion rules: compile once so a malformed expression fails the
    // scan with a byte-offset error instead of silently scanning everything.
    std::unique_ptr<Query> exclude_q;
    if (!opt.exclude_query.empty()) {
        QueryError qe;
        exclude_q = Query::compile(opt.exclude_query, qe);
        if (!exclude_q) {
            out.error = "exclude-query: query error at offset " +
                        std::to_string(qe.offset) + ": " + qe.message;
            return false;
        }
    }

    // Checked before the volume/MFT logic: an archive is neither, and reading
    // the central directory means a 50 GB zip costs milliseconds, not minutes.
    if (looks_like_zip(opt.path)) {
        // An explicit disk engine cannot read an archive; saying so beats
        // printing "engine mft" and quietly scanning it as a zip (round 4).
        if (opt.engine != "auto") {
            out.error = "--engine " + opt.engine + " cannot scan an archive (" +
                        wide_to_utf8(opt.path) + "); drop --engine (auto detects zip)";
            return false;
        }
        std::string zerr;
        ZipTreeCounts zc;
        if (!build_tree_from_zip(opt.path, tree, zerr, 1000000, &zc)) {
            out.error = zerr;
            return false;
        }
        if (exclude_q) {
            tree.aggregate();
            tree_apply_exclude_query(tree, *exclude_q, nullptr);
        }
        out.ok = true;
        out.engine_used = "zip";
        out.files = tree.nodes[tree.root].files;
        out.dirs = tree.nodes[tree.root].dirs;
        out.bytes = tree.nodes[tree.root].size;
        out.alloc = tree.nodes[tree.root].alloc;
        // A refusal inside the archive is a counted, printed event, never a
        // silent drop: the caller shows these and --json carries them.
        out.refused = zc.skipped_total + zc.encrypted + zc.unsafe + zc.duplicates;
        if (out.refused) {
            out.warnings.push_back(std::to_string(out.refused) + " of " +
                                   std::to_string(zc.records) +
                                   " archive entries refused, not in this report:");
            for (const std::string& note : zc.refused_notes) out.warnings.push_back(note);
        }
        return true;
    }

    wchar_t letter = 0;
    const bool is_volume = volume_root(opt.path, letter);
    bool want_mft = false;
    if (opt.engine == "mft") want_mft = is_volume;
    else if (opt.engine == "auto") want_mft = is_volume && can_open_volume(letter);

    if (opt.engine == "mft" && !is_volume) {
#if defined(_WIN32)
        out.error = "the MFT engine only accepts a volume root such as C:\\";
#else
        out.error = "the MFT engine reads NTFS volumes and exists on Windows only; use auto or walk";
#endif
        return false;
    }

    std::string err;
    bool ok = false;
    if (opt.engine == "vhd") {
        // A disk image (--vhd) is scanned through the read-only byte-range
        // reader in vhd.cpp via scan_mft's seam. The walker cannot look
        // inside an image, so there is no fallback: a refusal here is final.
        ok = scan_mft(opt, tree, st, err, cancel);
        out.engine_used = "vhd";
        if (!ok) {
            out.error = err;
            return false;
        }
    } else if (want_mft) {
        ok = scan_mft(opt, tree, st, err, cancel);
        if (ok && tree.nodes.size() > 1) {
            out.engine_used = "mft";
            out.error.clear();
        } else {
            // MFT produced nothing usable - rebuild from scratch with the walker.
            std::string mft_err = ok ? "MFT returned an empty tree" : err;
            if (opt.engine == "mft") {
                out.error = mft_err;
                return false;
            }
            tree.clear();
            set_root(tree, opt.path);
            st.reset();
            ok = scan_walk(opt, tree, st, err, cancel);
            out.engine_used = "walk";
            if (!ok) out.error = err;
            else if (cancel && cancel->load()) out.error = "cancelled";
        }
    } else {
        ok = scan_walk(opt, tree, st, err, cancel);
        out.engine_used = "walk";
        if (!ok) out.error = err;
        else if (cancel && cancel->load()) out.error = "cancelled";
    }

    // A refused root returns false but still has a useful diagnostic count.
    out.denied_opens = st.denied_opens.load();
    if (!ok) {
        out.errors = st.errors.load();
        return false;
    }
    timing_mark("scan: engine done");
    if (opt.engine != "vhd") set_root_dates(tree, opt.path);   // an image has no folder on this PC
    tree.aggregate();
    timing_mark("scan: totals added up");
    // Typed exclusions first (walk pre-skipped them; MFT/zip/VHD need the
    // finished-tree pass), then include-only filters. Both leave the rollups
    // and ScanStats consistent before the totals below are read.
    if (exclude_q) tree_apply_exclude_query(tree, *exclude_q, &st);
    // Include-only scan filters (ScanOptions::include_only): a post-scan pass
    // in tree.cpp covers both engines. Runs before the totals below are read,
    // so ScanResult and the tree rollups describe the filtered tree; the
    // removed counts are subtracted from the ScanStats atomics in the same
    // call, which keeps tree.files == st.files.
    tree_apply_include_only(tree, opt.include_only, &st);
    out.ok = true;
    out.files = st.files.load();
    out.dirs = st.dirs.load();
    out.errors = st.errors.load();
    // A depth-cap stop is a truncation of the tree, and the caller must say
    // so; the walker's note names the cap and the stopping directory. It is
    // not added to `warnings` here: the CLI prints it straight from the
    // stats (once), and the JSON report attaches it in cmd_scan.
    out.depth_capped = st.depth_stops.load() != 0;
#if !defined(_WIN32)
    linux_kernel_mount_note(st, out.warnings);
#endif
    {
        std::lock_guard<std::mutex> g(st.err_mu);
        if (out.error.empty()) out.error = st.last_error;
    }
    out.bytes = tree.nodes[tree.root].size;
    out.alloc = tree.nodes[tree.root].alloc;
    timing_mark("scan: filters applied, result complete");
    auto d = std::chrono::steady_clock::now() - t0;
    out.elapsed_s = std::chrono::duration<double>(d).count();
    return true;
}

} // namespace volundex
