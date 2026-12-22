// Volundex - a .zip archive as a scan target (TreeSize parity)
// SPDX-License-Identifier: Apache-2.0
//
// The tree is built from the central directory alone. Nothing here opens an
// entry, inflates a stream or touches the disk beyond reading the archive
// file's directory records - which is zip_open()'s job, reused unchanged so
// the tree sees exactly the records the API path sees: normalised names,
// hostile "../x" and absolute names already refused, ZIP64 already resolved,
// encrypted and bomb-shaped records already flagged or skipped.
#include "ziptree.h"
#include "zip.h"
#include "common.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace volundex {
namespace {

// A 4096-byte name (zip.cpp's kMaxName) cannot split into more components
// than this; the bound only keeps the directory chain from running away.
constexpr size_t kMaxComponents = 2048;

// DOS attribute bits in the low byte of the central-directory external
// attributes, mapped to the same node flags the filesystem engines set.
constexpr uint32_t kDosReadonly = 0x01;
constexpr uint32_t kDosHidden   = 0x02;
constexpr uint32_t kDosSystem   = 0x04;
constexpr uint32_t kDosArchive  = 0x20;

uint16_t flags_from_attr(uint32_t attr, bool is_dir) {
    uint16_t f = is_dir ? NF_DIR : NF_NONE;
    if (attr & kDosReadonly) f |= NF_READONLY;
    if (attr & kDosHidden)   f |= NF_HIDDEN;
    if (attr & kDosSystem)   f |= NF_SYSTEM;
    if (attr & kDosArchive)  f |= NF_ARCHIVE;
    return f;
}

// Creates the directory `key` under `parent` unless it already exists. The
// key is the joined UTF-8 path ("a/b"), the tree keeps UTF-16 names. An
// explicit directory record that arrives after an implicit one only bumps
// the timestamp. Fails (false, message in `err`) when the node cap is hit;
// a file/dir name conflict cannot reach this point (the caller skips it).
bool ensure_dir(Tree& t, std::unordered_map<std::string, uint32_t>& index,
                uint32_t parent, const std::string& parent_key,
                const std::wstring& name_w, const std::string& name_u8,
                int64_t mtime, uint64_t max_entries, uint32_t& out_id,
                std::string& err) {
    const std::string key = parent_key.empty() ? name_u8 : parent_key + "/" + name_u8;
    const auto it = index.find(key);
    if (it != index.end()) {
        Node& n = t.nodes[it->second];
        if (!n.is_dir()) {
            err = "archive has both a file and a directory named \"" + key + "\"";
            return false;
        }
        if (mtime > n.mtime) n.mtime = mtime;
        out_id = it->second;
        return true;
    }
    if (t.nodes.size() - 1 >= max_entries) {
        err = "archive needs more than " + std::to_string(max_entries) +
              " tree nodes (files plus synthesised directories), above the entry cap";
        return false;
    }
    const uint32_t id = t.add_node(parent, name_w.c_str(), name_w.size(),
                                   NF_DIR);   // implicit dirs carry no DOS bits
    t.nodes[id].mtime = mtime;
    index.emplace(key, id);
    out_id = id;
    return true;
}

// The tree builder proper, over an archive zip_open() already vetted. The
// root is named `root_name`; every record becomes parent/child nodes without
// one byte of entry data being read.
bool build_from_archive(const ZipArchive& ar, const std::wstring& root_name,
                        Tree& out, std::string& err, uint64_t max_entries,
                        ZipTreeCounts* counts) {
    err.clear();
    out.clear();
    if (max_entries == 0) { err = "entry cap is zero"; return false; }
    // zip_open() already enforced the same number against the directory's own
    // record count, so this is the cheap early exit.
    if ((uint64_t)ar.entries.size() > max_entries) {
        err = "archive has " + std::to_string(ar.entries.size()) +
              " entries, above the " + std::to_string(max_entries) + "-entry cap";
        return false;
    }

    // Root: named after the archive file, a directory like any scan root.
    out.names.assign(root_name);
    out.nodes[0].name_len = (uint32_t)root_name.size();
    out.nodes[0].flags = NF_DIR;

    std::unordered_map<std::string, uint32_t> index;
    index.reserve(ar.entries.size() * 2 + 16);

    ZipTreeCounts c;
    c.skipped_total = ar.skipped_total;
    c.records = ar.records;
    bool ok = true;

    for (const ZipEntry& e : ar.entries) {
        if (e.encrypted) { ++c.encrypted; continue; }   // no tree entry, no data read

        // Split into components. zip_open's normalise_name() has already
        // refused "..", absolute names, drive letters and control bytes, so
        // this split is only ever safe names; the checks below are the
        // belt-and-braces that keep a future zip.cpp change from leaking an
        // escaping name into the tree unnoticed.
        std::vector<std::string> parts;
        parts.reserve(8);
        std::string cur;
        for (char ch : e.name) {
            if (ch == '/') {
                if (!cur.empty()) parts.push_back(std::move(cur));
                cur.clear();
            } else {
                cur.push_back(ch);
            }
        }
        if (!cur.empty()) parts.push_back(std::move(cur));
        if (parts.empty() || parts.size() > kMaxComponents ||
            e.name[0] == '/' || e.name[0] == '\\') {
            ++c.unsafe;
            continue;
        }
        bool hostile = false;
        for (const std::string& p : parts)
            if (p == ".." || p == ".") { hostile = true; break; }
        if (hostile) { ++c.unsafe; continue; }

        // Walk/create the directory chain.
        uint32_t parent = out.root;
        std::string key;
        const size_t last = parts.size() - 1;
        for (size_t i = 0; i < last; ++i) {
            const std::wstring w = utf8_to_wide(parts[i]);
            if (w.empty()) { ok = false; break; }       // name was not valid UTF-8
            uint32_t dir = 0;
            if (!ensure_dir(out, index, parent, key, w, parts[i], 0,
                            max_entries, dir, err)) { ok = false; break; }
            parent = dir;
            key = key.empty() ? parts[i] : key + "/" + parts[i];
        }
        if (!ok) break;

        const std::wstring leaf = utf8_to_wide(parts[last]);
        if (leaf.empty()) { ++c.unsafe; continue; }

        if (e.is_dir) {
            const std::string dir_key = key.empty() ? parts[last] : key + "/" + parts[last];
            const auto seen = index.find(dir_key);
            if (seen != index.end() && !out.nodes[seen->second].is_dir()) {
                // A file already owns this path: the record has nowhere to go.
                ++c.duplicates;
                continue;
            }
            uint32_t dir = 0;
            if (!ensure_dir(out, index, parent, key, leaf, parts[last], e.mtime,
                            max_entries, dir, err)) { ok = false; break; }
            continue;
        }

        // A file: the leaf must not collide with anything already placed
        // (a duplicate record would double-count bytes the archive holds once).
        const std::string file_key = key.empty() ? parts[last] : key + "/" + parts[last];
        if (index.find(file_key) != index.end()) { ++c.duplicates; continue; }
        if (out.nodes.size() - 1 >= max_entries) {
            err = "archive needs more than " + std::to_string(max_entries) +
                  " tree nodes (files plus synthesised directories), above the entry cap";
            ok = false;
            break;
        }
        const uint16_t flags = flags_from_attr(e.external_attr, false);
        const uint32_t id = out.add_node(parent, leaf.c_str(), leaf.size(), flags);
        out.nodes[id].size = e.size;   // uncompressed size from the directory
        out.nodes[id].alloc = e.size;  // no per-file allocation inside an archive
        out.nodes[id].mtime = e.mtime;
        index.emplace(file_key, id);
        ++c.files;
    }

    if (!ok) {
        out.clear();
        return false;
    }
    // Every node but the root is either a file or a directory (explicit or
    // synthesised); counting from the arena keeps the tally honest when a
    // chain is shared by several records.
    c.dirs = (uint64_t)out.nodes.size() - 1 - c.files;
    // The refusal tally is only useful when it can be *read*: name every class
    // and every skipped record (display-escaped, so a NUL or a newline in a
    // stored name shows as %00/%0A instead of truncating or breaking the line).
    if (c.encrypted)
        c.refused_notes.push_back(std::to_string(c.encrypted) +
            " encrypted record(s) refused: Volundex reads archives, it does not decrypt");
    if (c.unsafe)
        c.refused_notes.push_back(std::to_string(c.unsafe) +
            " record(s) refused: unusable or escaping name");
    if (c.duplicates)
        c.refused_notes.push_back(std::to_string(c.duplicates) +
            " duplicate record(s) refused: another entry already owns the path");
    if (c.skipped_total) {
        for (const ZipSkip& s : ar.skipped)
            c.refused_notes.push_back("entry \"" + zip_display_name(s.raw_name) +
                                      "\" refused: " + s.reason);
        if (ar.skipped.size() < c.skipped_total)
            c.refused_notes.push_back("... and " +
                std::to_string(c.skipped_total - ar.skipped.size()) +
                " more refused record(s) (the first 32 are named)");
    }
    if (counts) *counts = c;
    out.aggregate();   // parent/child links and the size/files/dirs rollups
    return true;
}

// -------------------------------------------------------- synthetic archives
// A minimal zip writer for the selftest: local headers + central directory +
// EOCD, all stored entries (the tree never decodes payloads, so a deflate
// encoder would be dead weight here). ZIP64 EOCD is emitted when `zip64`, so
// an entry count above 65535 is representable.
void put16(std::string& s, uint16_t v) {
    s.push_back((char)(v & 0xFF));
    s.push_back((char)((v >> 8) & 0xFF));
}
void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
}
void put64(std::string& s, uint64_t v) {
    for (int i = 0; i < 8; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
}

struct BuiltEntry {
    std::string name;      // stored name; a trailing '/' makes it a directory
    std::string payload;   // not read by the tree builder; only sizes matter
    uint16_t flags = 0;
    uint32_t attr = 0;
};

std::string build_zip(const std::vector<BuiltEntry>& in, bool zip64) {
    std::string out, cd;
    std::vector<uint64_t> offsets;
    offsets.reserve(in.size());
    for (const BuiltEntry& e : in) {
        offsets.push_back(out.size());
        put32(out, 0x04034b50);           // PK\3\4
        put16(out, 20);                   // version needed
        put16(out, e.flags);
        put16(out, 0);                    // method: stored
        put16(out, 0); put16(out, 0);     // DOS time/date
        put32(out, 0);                    // CRC (the tree never reads data)
        put32(out, (uint32_t)e.payload.size());
        put32(out, (uint32_t)e.payload.size());
        put16(out, (uint16_t)e.name.size());
        put16(out, 0);                    // extra length
        out += e.name;
        out += e.payload;
    }
    const uint64_t cd_off = out.size();
    for (size_t i = 0; i < in.size(); ++i) {
        const BuiltEntry& e = in[i];
        put32(cd, 0x02014b50);            // PK\1\2
        put16(cd, 20); put16(cd, 20);
        put16(cd, e.flags);
        put16(cd, 0);                     // method: stored
        put16(cd, 0); put16(cd, 0);
        put32(cd, 0);                     // CRC
        put32(cd, (uint32_t)e.payload.size());
        put32(cd, (uint32_t)e.payload.size());
        put16(cd, (uint16_t)e.name.size());
        put16(cd, 0); put16(cd, 0);       // extra, comment
        put16(cd, 0);                     // disk start
        put16(cd, 0);                     // internal attrs
        put32(cd, e.attr);
        put32(cd, (uint32_t)offsets[i]);
        cd += e.name;
    }
    const uint64_t cd_size = cd.size();
    out += cd;
    if (zip64) {
        const uint64_t z64_off = out.size();
        put32(out, 0x06064b50);           // PK\6\6
        put64(out, 44);
        put16(out, 45); put16(out, 45);
        put32(out, 0); put32(out, 0);     // disk numbers
        put64(out, in.size()); put64(out, in.size());
        put64(out, cd_size); put64(out, cd_off);
        put32(out, 0x07064b50);           // PK\6\7 locator
        put32(out, 0);
        put64(out, z64_off);
        put32(out, 1);
    }
    put32(out, 0x06054b50);               // PK\5\6
    put16(out, 0); put16(out, 0);
    put16(out, zip64 ? 0xFFFF : (uint16_t)in.size());
    put16(out, zip64 ? 0xFFFF : (uint16_t)in.size());
    put32(out, zip64 ? 0xFFFFFFFFu : (uint32_t)cd_size);
    put32(out, zip64 ? 0xFFFFFFFFu : (uint32_t)cd_off);
    put16(out, 0);                        // comment length
    return out;
}

// The selftest must pass from a read-only working directory (the house rule
// the snapshot suite already lives by), so the synthetic archives go to the
// per-user temp directory and are deleted again.
bool write_temp_zip(const std::string& bytes, std::wstring& path) {
    wchar_t dir[MAX_PATH + 1] = {0};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n > MAX_PATH) return false;
    static unsigned seq = 0;
    wchar_t name[96] = {0};
    swprintf(name, 96, L"volundex-ziptree-selftest-%lu-%llu-%u.zip",
             (unsigned long)GetCurrentProcessId(),
             (unsigned long long)GetTickCount64(), ++seq);
    path = std::wstring(dir, n) + name;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = bytes.size() <= 0xFFFFFFFFull &&
                    WriteFile(h, bytes.data(), (DWORD)bytes.size(), &written, nullptr) &&
                    written == bytes.size();
    CloseHandle(h);
    if (!ok) { DeleteFileW(path.c_str()); path.clear(); return false; }
    return true;
}

// Builds an archive to a temp file, runs build_tree_from_zip() on it, deletes
// the file. Returns false (and leaves a reason in `err`) when even the file
// could not be staged; the tree call's own verdict is in `built`.
bool scan_synthetic(const std::vector<BuiltEntry>& in, bool zip64,
                    uint64_t max_entries, Tree& tree, std::string& err,
                    bool& built, ZipTreeCounts* counts = nullptr) {
    built = false;
    err.clear();
    const std::string bytes = build_zip(in, zip64);
    std::wstring path;
    if (!write_temp_zip(bytes, path)) {
        err = "could not stage the synthetic archive in the temp directory";
        return false;
    }
    built = build_tree_from_zip(path, tree, err, max_entries, counts);
    DeleteFileW(path.c_str());
    return true;
}

} // namespace

// -------------------------------------------------------------- public API
bool build_tree_from_zip(const std::wstring& path, Tree& out, std::string& err,
                         uint64_t max_entries, ZipTreeCounts* counts) {
    if (counts) *counts = ZipTreeCounts();
    err.clear();
    std::string path8 = wide_to_utf8(path);
    if (path8.empty()) { err = "archive path is empty"; return false; }

    // Basename of the archive, the root node's name (TreeSize shows the file
    // as the top of the archive tree).
    std::string base = path8;
    const size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    const std::wstring root_name = utf8_to_wide(base);
    if (root_name.empty()) { err = "archive path has no file name: " + path8; return false; }

    // The same cap governs the directory walk (zip_open) and the node build,
    // so an over-large archive is refused before a single record is shaped.
    ZipLimits lim;
    lim.max_entries = max_entries;
    ZipArchive ar;
    if (!zip_open(path8, ar, err, lim)) {
        out.clear();
        err = "cannot scan " + path8 + ": " + err;
        return false;
    }
    return build_from_archive(ar, root_name, out, err, max_entries, counts);
}

// ------------------------------------------------------------------ selftest
bool ziptree_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // ---- flat archive: two files at the root, sizes rolled up.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"one.txt", "aaaa", 0, 0x20},
             BuiltEntry{"two.txt", "bb", 0, 0x20}},
            false, 1000000, t, err, built, &c);
        const bool ok = staged && built && t.node_count() == 3 &&
                        (t.nodes[0].flags & NF_DIR) && t.nodes[0].size == 6 &&
                        t.nodes[0].files == 2 && c.files == 2 && c.dirs == 0;
        // Root name comes from the staged path; assert the shape instead of
        // the exact temp path.
        const std::string root = t.utf8_name(t.root);
        const bool named = staged && built && root.size() > 4 &&
                           root.compare(root.size() - 4, 4, ".zip") == 0;
        check("ziptree/flat-archive",
              ok && named && !t.nodes[1].is_dir() && !t.nodes[2].is_dir(),
              staged ? err : "staging failed");
    }

    // ---- nested-only paths: implicit directories are synthesised.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"docs/2024/january/report.pdf", "1234567", 0, 0}},
            false, 1000000, t, err, built, &c);
        // root -> docs -> 2024 -> january -> report.pdf (5 nodes)
        const bool ok = staged && built && t.node_count() == 5 &&
                        t.nodes[1].is_dir() && t.name_of(1) == L"docs" &&
                        t.nodes[2].is_dir() && t.nodes[3].is_dir() &&
                        !t.nodes[4].is_dir() && t.nodes[4].size == 7 &&
                        t.nodes[4].depth == 4 && c.dirs == 3 && c.files == 1;
        char dbg[160];
        snprintf(dbg, sizeof dbg,
                 "nodes=%zu d1=%ls d1dir=%d d2dir=%d d3dir=%d f4=%llu depth=%u dirs=%llu files=%llu err=%s",
                 t.nodes.size(), t.name_of(1).c_str(), (int)t.nodes[1].is_dir(),
                 (int)t.nodes[2].is_dir(), (int)t.nodes[3].is_dir(),
                 (unsigned long long)t.nodes[4].size, t.nodes[4].depth,
                 (unsigned long long)c.dirs, (unsigned long long)c.files, err.c_str());
        check("ziptree/nested-implicit", ok, dbg);
    }

    // ---- explicit directory entries, including an empty one.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"empty/", "", 0, 0x10},
             BuiltEntry{"full/data.bin", "zz", 0, 0}},
            false, 1000000, t, err, built, &c);
        const bool ok = staged && built && t.node_count() == 4 &&
                        t.nodes[1].is_dir() && t.nodes[1].files == 0 &&
                        t.nodes[2].is_dir() && t.nodes[2].files == 1 &&
                        c.dirs == 2 && c.files == 1;
        char dbg[160];
        snprintf(dbg, sizeof dbg,
                 "nodes=%zu n1dir=%d n1files=%llu n2dir=%d n2files=%llu dirs=%llu files=%llu err=%s",
                 t.nodes.size(), (int)t.nodes[1].is_dir(),
                 (unsigned long long)t.nodes[1].files, (int)t.nodes[2].is_dir(),
                 (unsigned long long)t.nodes[2].files,
                 (unsigned long long)c.dirs, (unsigned long long)c.files, err.c_str());
        check("ziptree/explicit-empty-dir", ok, dbg);
    }

    // ---- an encrypted record is skipped, not listed, and counted.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"secret.txt", "shh", 0x0001, 0},   // bit 0: encrypted
             BuiltEntry{"open.txt", "hi", 0, 0}},
            false, 1000000, t, err, built, &c);
        const bool ok = staged && built && t.node_count() == 2 &&
                        t.nodes[0].files == 1 && c.encrypted == 1 && c.files == 1;
        check("ziptree/encrypted-skipped", ok,
              staged ? err : "staging failed");
    }

    // ---- hostile names: ../x and /absolute are refused. zip_open's
    // normalise_name() does the refusing; the tree must see only the rest.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"../evil.txt", "boom", 0, 0},
             BuiltEntry{"/abs/path.txt", "boom", 0, 0},
             BuiltEntry{"good.txt", "ok", 0, 0}},
            false, 1000000, t, err, built, &c);
        const bool ok = staged && built && t.node_count() == 2 &&
                        c.unsafe == 0 && c.skipped_total == 2 && c.files == 1;
        check("ziptree/traversal-refused", ok,
              staged ? ("skipped=" + std::to_string(c.skipped_total) + " " + err)
                     : "staging failed");
    }

    // ---- hostile names are refused with a counted, printed tally (pentest
    // F-1): LF/CR/TAB names and traversal/absolute components leave a note
    // naming each one, display-escaped, and the totals balance. Silence was
    // the bug: a root-only 0-byte report with exit 0 and no warning.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"new\nline.txt", "a", 0, 0},
             BuiltEntry{"crlf\r\nname.txt", "b", 0, 0},
             BuiltEntry{"tab\tname.txt", "c", 0, 0},
             BuiltEntry{"../..\\evil.txt", "d", 0, 0},
             BuiltEntry{"abs/C:/x.txt", "e", 0, 0},
             BuiltEntry{"good.txt", "ok", 0, 0}},
            false, 1000000, t, err, built, &c);
        bool balanced = staged && built && c.records == 6 && c.files == 1 &&
                        c.skipped_total == 5 && c.dirs == 0 &&
                        c.files + c.dirs + c.skipped_total == c.records;
        // Every refusal is named, with the control bytes escaped for display,
        // and no note carries a raw control byte.
        bool named = true, clean = true;
        for (const std::string& note : c.refused_notes) {
            for (unsigned char ch : note)
                if (ch < 0x20 || ch == 0x7F) clean = false;
            if (note.find("new%0Aline.txt") != std::string::npos ||
                note.find("crlf%0D%0Aname.txt") != std::string::npos ||
                note.find("tab%09name.txt") != std::string::npos ||
                note.find("abs/C:/x.txt") != std::string::npos)
                named = named && true;
            else if (note.find("../..") == std::string::npos)
                named = false;   // the traversal note names the path too
        }
        check("ziptree/hostile-names-counted", balanced && named && clean,
              staged ? ("skipped=" + std::to_string(c.skipped_total) +
                        " notes=" + std::to_string(c.refused_notes.size()))
                     : "staging failed");
    }

    // ---- a NUL in a stored name is refused and displayed escaped, never
    // truncated to "nul" and never merged with a shorter lookalike (F-2).
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{std::string("nul\0byte.txt", 12), "xxxxxxxxxxxxxxxx", 0, 0},
             BuiltEntry{"plain.txt", "y", 0, 0}},
            false, 1000000, t, err, built, &c);
        bool clean = true;
        for (const std::string& note : c.refused_notes)
            for (unsigned char ch : note)
                if (ch == 0) clean = false;
        bool named = false;
        for (const std::string& note : c.refused_notes)
            if (note.find("nul%00byte.txt") != std::string::npos) named = true;
        check("ziptree/nul-name-counted",
              staged && built && c.records == 2 && c.files == 1 &&
                  c.skipped_total == 1 && named && clean,
              staged ? ("notes=" + std::to_string(c.refused_notes.size()))
                     : "staging failed");
    }

    // ---- a directory chain too deep for the reader's 4096-byte name cap is
    // refused and counted, never silently cut at an arbitrary depth (F-4,
    // archive side: one entry name carries the whole chain).
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        std::string deep;
        for (int i = 0; i < 3000; ++i) deep += "a/";   // 6000 bytes, no payload
        deep.pop_back();                               // 5999: one component more than 4096 allows
        const bool staged = scan_synthetic(
            {BuiltEntry{deep, "", 0, 0},
             BuiltEntry{"top.txt", "x", 0, 0}},
            false, 1000000, t, err, built, &c);
        bool named = false;
        for (const std::string& note : c.refused_notes)
            if (note.find("longer than 4096") != std::string::npos) named = true;
        check("ziptree/deep-chain-refused",
              staged && built && c.records == 2 && c.files == 1 &&
                  c.skipped_total == 1 && named,
              staged ? ("notes=" + std::to_string(c.refused_notes.size()))
                     : "staging failed");
    }

    // ---- the 65535-entry cap: 65536 records (ZIP64 EOCD, since a plain EOCD
    // cannot count past 65535) must be refused when the cap is 65535, and the
    // same cap is passed to zip_open so the refusal happens before any tree
    // is built.
    {
        std::vector<BuiltEntry> es;
        es.reserve(65536);
        for (int i = 0; i < 65536; ++i) {
            char name[32];
            snprintf(name, sizeof name, "f%05d.bin", i);
            es.push_back(BuiltEntry{name, "d", 0, 0});
        }
        Tree t;
        std::string err;
        bool built = false;
        const bool staged = scan_synthetic(es, true, 65535, t, err, built);
        check("ziptree/entry-cap-65535",
              staged && !built && err.find("cap") != std::string::npos,
              staged ? err : "staging failed");

        // The same cap enforced on the node build: 3 nested files need
        // 2 synthesised directories + 3 files = 5 nodes, above a cap of 4.
        err.clear();
        built = false;
        Tree t2;
        const bool staged2 = scan_synthetic(
            {BuiltEntry{"a/b/1.txt", "x", 0, 0},
             BuiltEntry{"a/b/2.txt", "x", 0, 0},
             BuiltEntry{"a/b/3.txt", "x", 0, 0}},
            false, 4, t2, err, built);
        check("ziptree/node-cap-implied-dirs",
              staged2 && !built && err.find("cap") != std::string::npos,
              staged2 ? err : "staging failed");
    }

    // ---- a duplicate record (same normalised path twice) counts once.
    {
        Tree t;
        std::string err;
        bool built = false;
        ZipTreeCounts c;
        const bool staged = scan_synthetic(
            {BuiltEntry{"dup.txt", "aaaa", 0, 0},
             BuiltEntry{"dup.txt", "bbbb", 0, 0},
             BuiltEntry{"other.txt", "c", 0, 0}},
            false, 1000000, t, err, built, &c);
        const bool ok = staged && built && t.node_count() == 3 &&
                        t.nodes[0].size == 5 && c.duplicates == 1 && c.files == 2;
        check("ziptree/duplicate-counted-once", ok,
              staged ? err : "staging failed");
    }

    // ---- non-archive input fails with zip_open's message, tree untouched.
    {
        Tree t;
        std::string err;
        bool built = false;
        const bool staged = scan_synthetic({}, false, 1000000, t, err, built);
        // (an empty archive is valid: root only)
        const bool empty_ok = staged && built && t.node_count() == 1;

        Tree t2;
        std::string err2;
        bool built2 = false;
        std::wstring path;
        const bool wrote = write_temp_zip(std::string(64, 'Z'), path);
        bool refused = false;
        if (wrote) {
            built2 = build_tree_from_zip(path, t2, err2);
            refused = !built2 && t2.node_count() == 1 && t2.nodes[0].name_len == 0 &&
                      err2.find("not a zip") != std::string::npos;
            DeleteFileW(path.c_str());
        }
        check("ziptree/empty-archive", empty_ok, staged ? "" : "staging failed");
        check("ziptree/not-a-zip", wrote && refused, wrote ? err2 : "temp file failed");
    }

    return all;
}

} // namespace volundex
