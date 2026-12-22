// Volundex - snapshot persistence and diffing
//
// Format (little endian, versioned):
//
//   version 6 (current - keeps every field a scan fills in)
//    0  char[8]  "DNDRSNAP"
//    8  u32      version = 6
//   12  u32      flags (bit 0, version 6: a file's cluster waste is its
//                allocated minus its logical size; otherwise it is 0)
//   16  u64      node_count
//   24  u64      name_chars
//   32  u32      root_len, char[root_len]  UTF-8 root label
//   36  ...      nodes[]  (48 bytes each; 40 before version 6)
//        nodes: u32 parent, u32 name_off, u32 name_len, u16 flags,
//               u16 hard-link count (0 before version 6),
//               u64 size, u64 alloc, i64 mtime, i64 ctime (version 6)
//        names: u16[name_chars] UTF-16LE
//   +..  details (version 6, always present even when empty):
//        u64      extra_count
//        extra_count x 56 bytes, only for nodes that have any of it:
//                 u32 node, u32 read errors, u32 named streams, u32 0,
//                 u64 bytes in named streams, u64 x 3 compression (logical,
//                 allocated, stored), u64 cluster waste
//        u64      link_count
//        link_count x (u32 node of an extra hard-link name, u32 node that
//                 carries the file's bytes)
//   +..  provenance (version 5 and 6, always present even when empty):
//        u64      refused_entries (records the engine declined to list)
//        u32      flags (bit 0: the walk stopped at its depth cap)
//        u32      warning_count
//        warning_count x (u32 byte length + UTF-8 bytes)
//   +20  checkpoint (version 4 and later):
//        u64      usn journal id (0 = no checkpoint, e.g. a save without refresh)
//        u64      highest USN the tree already reflects
//        u32      volume serial number the checkpoint belongs to
//        u32      payload_crc32: CRC-32 (IEEE 802.3, the zlib polynomial)
//                 of every byte above, from offset 0 up to but not including
//                 this 4-byte trailer. Written last, checked before use.
//
//   version 5 (readable, 40-byte nodes, no details)
//   A folder's date in versions 3 to 5 was the date of the newest file in it,
//   not its own, so it is not read; aggregate() works the newest one out again.
//
//   version 4 (readable, no provenance)
//   Byte-for-byte the same layout without the provenance block. A v5 file
//   saved with no warnings carries a 16-byte empty provenance block; cutting
//   that block and setting the version to 4 gives a valid v4 file. The version
//   guard makes an older build refuse a v5 file cleanly ("unsupported snapshot
//   version 5") instead of parsing the new block as the checkpoint/trailer.
//
//   version 3 (readable, no checkpoint, no provenance)
//   Byte-for-byte the v4 layout without the checkpoint block; a v4 file with
//   the last 20 bytes cut and the version field set back to 3 is a valid v3
//   file whose checksum still verifies. v4/v5 files saved with a zero
//   checkpoint are the "no checkpoint yet" case for the refresh command.
//
//   versions 1-2 (refused)
//   Byte-for-byte the same layout without the CRC trailer. Because they carry
//   no checksum, a v3, v4 or v5 file whose version byte was flipped down to 1
//   or 2 would parse with the wrong layout and verify nothing, so both are
//   rejected outright (kMinSnapshotVersion). Nothing was released with them.
//
// The checksum is an integrity check, not a MAC and not a signature: it makes
// truncation, a half-written file and edits that keep the structure valid
// detectable (COMPLIANCE G-6). It does not stop an attacker who can rewrite the
// whole file, and snapshots remain plaintext by design.
//
// The format is order independent: names live in a blob, so the writer can
// stream nodes as the arena grows and the reader rebuilds identical geometry.
//
// SPDX-License-Identifier: Apache-2.0
#include "snapshot.h"
#include <windows.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

namespace volundex {

namespace {
#pragma pack(push, 1)
struct Header {
    char  magic[8];
    uint32_t version;
    uint32_t flags;
    uint64_t node_count;
    uint64_t name_chars;
    uint32_t root_len;
};
static_assert(sizeof(Header) == 36, "header must stay 36 bytes");
#pragma pack(pop)

struct DiskNode {
    uint32_t parent;
    uint32_t name_off;
    uint32_t name_len;
    uint16_t flags;
    uint16_t links;      // Node::link_count; padding, always 0, before version 6
    uint64_t size;
    uint64_t alloc;
    int64_t  mtime;
    int64_t  ctime;      // version 6; earlier files end at mtime
};
static_assert(sizeof(DiskNode) == 48, "node must stay 48 bytes");
constexpr size_t kOldNodeBytes = 40;   // versions 3 to 5

// The rare per-node facts, stored only for nodes that have them.
struct DiskExtra {
    uint32_t node;
    uint32_t errors;
    uint32_t ads_streams;
    uint32_t reserved;
    uint64_t ads_bytes;
    uint64_t comp_logical;
    uint64_t comp_alloc;
    uint64_t comp_stored;
    uint64_t slack;
};
static_assert(sizeof(DiskExtra) == 56, "extra must stay 56 bytes");
struct DiskLink { uint32_t name, owner; };
static_assert(sizeof(DiskLink) == 8, "link must stay 8 bytes");

constexpr uint32_t kFlagWasteDerived = 1u;   // Header::flags bit 0
uint64_t derived_waste(const Node& n, bool derived) {
    return derived && !n.is_dir() && n.alloc > n.size ? n.alloc - n.size : 0;
}

// CRC-32 with the reflected 0xEDB88320 polynomial, one byte at a time. The
// table is built at compile time: no dependency and no runtime initialisation.
struct Crc32Table {
    uint32_t t[256];
    constexpr Crc32Table() : t{} {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
    }
};
constexpr Crc32Table kCrcTable{};

struct Crc32 {
    uint32_t state = 0xFFFFFFFFu;

    void update(const void* data, size_t len) {
        const unsigned char* p = static_cast<const unsigned char*>(data);
        for (size_t i = 0; i < len; ++i)
            state = kCrcTable.t[(state ^ p[i]) & 0xFFu] ^ (state >> 8);
    }
    uint32_t value() const { return state ^ 0xFFFFFFFFu; }
};
} // namespace

uint32_t snapshot_crc32(const void* data, size_t len) {
    Crc32 c;
    c.update(data, len);
    return c.value();
}

constexpr uint32_t kSnapshotVersion = 6;
// Oldest version this build will load. v1 and v2 have no checksum trailer, so a
// file whose version byte was flipped down to 1 passes no integrity check at
// all and parses with the wrong layout - the QA pass showed that producing
// zeroed aggregates with exit 0. A genuine v1/v2 file cannot be distinguished
// from a downgraded v3, so both are refused; nothing was ever released with
// them and re-saving recreates the file in the current format.
constexpr uint32_t kMinSnapshotVersion = 3;
constexpr uint64_t kCheckpointBytes = 20;   // u64 journal id + u64 usn + u32 serial
constexpr uint64_t kProvenanceFixedBytes = 16;   // u64 refused + u32 flags + u32 warning_count
constexpr uint64_t kDetailFixedBytes = 16;       // u64 extra_count + u64 link_count

std::string snapshot_layout_problem(uint64_t node_count, uint64_t name_chars, uint32_t root_len,
                                    uint64_t file_bytes, bool has_trailer, bool has_checkpoint,
                                    bool has_provenance, bool has_details) {
    // The same ceilings snapshot_load has always applied, reported by the one
    // function that also proves they fit in the file we are actually holding.
    constexpr uint64_t kMaxNodes = 200'000'000ull;
    constexpr uint64_t kMaxNameChars = 4'000'000'000ull;
    constexpr uint32_t kMaxRoot = 32768;

    if (node_count == 0) return "snapshot header claims zero nodes";
    if (node_count > kMaxNodes)
        return "snapshot header claims " + std::to_string(node_count) + " nodes, more than the " +
               std::to_string(kMaxNodes) + "-node limit";
    if (name_chars > kMaxNameChars)
        return "snapshot header claims " + std::to_string(name_chars) + " name characters, more than the " +
               std::to_string(kMaxNameChars) + "-character limit";
    if (root_len > kMaxRoot)
        return "snapshot header claims a " + std::to_string(root_len) + "-byte root label";

    // Every term is bounded by the checks above, so this cannot overflow in
    // 64 bits: 36 + 32768 + 200M*48 + 4G*2 + 24 + 16 fits comfortably.
    const uint64_t need = (uint64_t)sizeof(Header) + (uint64_t)root_len +
                          node_count * (has_details ? (uint64_t)sizeof(DiskNode) : (uint64_t)kOldNodeBytes) +
                          name_chars * (uint64_t)sizeof(wchar_t) +
                          (has_trailer ? 4ull : 0ull) +
                          (has_checkpoint ? kCheckpointBytes : 0ull) +
                          (has_provenance ? kProvenanceFixedBytes : 0ull) +
                          (has_details ? kDetailFixedBytes : 0ull);
    if (file_bytes < need)
        return "snapshot header describes " + std::to_string(node_count) + " nodes but the file is only " +
               std::to_string(file_bytes) + " bytes (needs at least " + std::to_string(need) +
               "); refusing to allocate";
    // A v3/v4 file is exactly header + payload + trailer. Extra bytes mean the
    // trailer is not where the header says it is, so verify nothing at all.
    // A v5 file legitimately has variable-length provenance after the fixed
    // prefix; snapshot_load bounds that and checks the exact end position.
    if (has_trailer && !has_provenance && file_bytes > need)
        return "snapshot has " + std::to_string(file_bytes - need) +
               " unexpected trailing bytes after the checksum trailer";
    return {};
}

// Snapshot format version 2: directories store their OWN size (0), not the
// subtree rollup, so loading can rebuild the rollup with aggregate(). Writing
// rollup values and then aggregating would double-count every directory.
// Version 3 keeps that rule and appends the CRC-32 trailer described above.
// Version 4 keeps v3's payload and appends the 20-byte USN refresh checkpoint
// between the name blob and the trailer.
// Version 5 appends the scan-provenance block before the checkpoint.
// Version 6 stores a folder's own date and every other per-node field.
#pragma pack(push, 1)
struct CheckpointBlock {
    uint64_t journal_id;
    uint64_t next_usn;
    uint32_t volume_serial;
};
static_assert(sizeof(CheckpointBlock) == kCheckpointBytes, "checkpoint must stay 20 bytes");

struct ProvenanceHeader {
    uint64_t refused_entries;
    uint32_t flags;           // bit 0: depth_capped
    uint32_t warning_count;
};
static_assert(sizeof(ProvenanceHeader) == kProvenanceFixedBytes,
              "provenance prefix must stay 16 bytes");
#pragma pack(pop)

bool snapshot_save(const Tree& t, const std::string& path, std::string& err,
                   const UsnCheckpoint& checkpoint, const SnapshotProvenance& provenance) {
    FILE* f = nullptr;
    std::wstring wpath = utf8_to_wide(path);
    if (_wfopen_s(&f, wpath.c_str(), L"wb") != 0 || !f) {
        err = "cannot open " + path + " for writing";
        return false;
    }
    std::wstring root_name = t.name_of(t.root);
    std::string root_utf8 = wide_to_utf8(root_name);

    Header h{};
    memcpy(h.magic, "DNDRSNAP", 8);
    h.version = kSnapshotVersion;
    bool waste = false;
    for (const Node& n : t.nodes)
        if (n.slack != 0) { waste = true; break; }
    h.flags = waste ? kFlagWasteDerived : 0u;
    h.node_count = t.nodes.size();
    h.name_chars = t.names.size();
    h.root_len = (uint32_t)root_utf8.size();
    Crc32 crc;   // covers every byte written before the trailer
    bool ok = fwrite(&h, sizeof h, 1, f) == 1;
    crc.update(&h, sizeof h);
    ok = ok && (root_utf8.empty() || fwrite(root_utf8.data(), 1, root_utf8.size(), f) == root_utf8.size());
    if (ok && !root_utf8.empty()) crc.update(root_utf8.data(), root_utf8.size());

    std::vector<DiskNode> batch;
    batch.reserve(1 << 16);
    for (size_t i = 0; i < t.nodes.size() && ok; ++i) {
        const Node& n = t.nodes[i];
        DiskNode d{};
        d.parent = n.parent;
        d.name_off = n.name_off;
        d.name_len = n.name_len;
        d.flags = n.flags;
        d.links = n.link_count;
        // own size only: files keep theirs, directories are rebuilt on load
        d.size = n.is_dir() ? 0 : n.size;
        d.alloc = n.is_dir() ? 0 : n.alloc;
        d.mtime = n.mtime;
        d.ctime = n.ctime;
        batch.push_back(d);
        if (batch.size() == batch.capacity()) {
            ok = fwrite(batch.data(), sizeof(DiskNode), batch.size(), f) == batch.size();
            if (ok) crc.update(batch.data(), batch.size() * sizeof(DiskNode));
            batch.clear();
        }
    }
    if (ok && !batch.empty()) {
        ok = fwrite(batch.data(), sizeof(DiskNode), batch.size(), f) == batch.size();
        if (ok) crc.update(batch.data(), batch.size() * sizeof(DiskNode));
    }
    if (ok && t.names.size()) {
        ok = fwrite(t.names.data(), sizeof(wchar_t), t.names.size(), f) == t.names.size();
        if (ok) crc.update(t.names.data(), t.names.size() * sizeof(wchar_t));
    }
    if (ok) {
        // The v6 details: first the count, so the reader can check the size.
        auto put = [&](const void* data, size_t len) {
            if (!ok || len == 0) return;
            ok = fwrite(data, 1, len, f) == len;
            if (ok) crc.update(data, len);
        };
        std::vector<DiskExtra> extras;
        for (size_t i = 0; i < t.nodes.size(); ++i) {
            const Node& n = t.nodes[i];
            if (!n.errors && !n.ads_streams && !n.ads_bytes && !n.comp_logical && !n.comp_alloc &&
                !n.comp_stored && n.slack == derived_waste(n, waste))
                continue;
            extras.push_back({(uint32_t)i, n.errors, n.ads_streams, 0, n.ads_bytes, n.comp_logical,
                              n.comp_alloc, n.comp_stored, n.slack});
        }
        std::vector<DiskLink> links;
        links.reserve(t.links.size());
        for (const Tree::Link& l : t.links)
            if (l.name < t.nodes.size() && l.owner < t.nodes.size()) links.push_back({l.name, l.owner});
        const uint64_t extra_count = extras.size(), link_count = links.size();
        put(&extra_count, sizeof extra_count);
        put(extras.data(), extras.size() * sizeof(DiskExtra));
        put(&link_count, sizeof link_count);
        put(links.data(), links.size() * sizeof(DiskLink));
    }
    if (ok) {
        // The v5 provenance block: always written, zeroed when the caller has
        // nothing to store, so the fixed prefix has one position for every v5
        // writer. Warnings follow as length-prefixed UTF-8.
        ProvenanceHeader pb{};
        pb.refused_entries = provenance.refused_entries;
        pb.flags = provenance.depth_capped ? 1u : 0u;
        pb.warning_count = (uint32_t)provenance.warnings.size();
        ok = fwrite(&pb, sizeof pb, 1, f) == 1;
        if (ok) crc.update(&pb, sizeof pb);
        for (const std::string& w : provenance.warnings) {
            if (!ok) break;
            const uint32_t len = (uint32_t)w.size();
            ok = fwrite(&len, sizeof len, 1, f) == 1;
            if (ok) crc.update(&len, sizeof len);
            if (ok && len) {
                ok = fwrite(w.data(), 1, len, f) == len;
                if (ok) crc.update(w.data(), len);
            }
        }
    }
    if (ok) {
        // The v4 checkpoint block: always written, zeroed when the caller has
        // nothing to store, so the file size and the trailer position stay
        // fixed for every v4/v5 writer.
        CheckpointBlock cb{};
        cb.journal_id = checkpoint.journal_id;
        cb.next_usn = checkpoint.next_usn;
        cb.volume_serial = checkpoint.volume_serial;
        ok = fwrite(&cb, sizeof cb, 1, f) == 1;
        if (ok) crc.update(&cb, sizeof cb);
    }
    if (ok) {
        const uint32_t sum = crc.value();
        ok = fwrite(&sum, sizeof sum, 1, f) == 1;
    }
    const bool flushed = fflush(f) == 0;
    fclose(f);
    if (!ok || !flushed) { err = "short write to " + path; return false; }
    return true;
}

bool snapshot_header(const std::string& path, std::string& root, std::string& err) {
    FILE* f = nullptr;
    std::wstring wpath = utf8_to_wide(path);
    if (_wfopen_s(&f, wpath.c_str(), L"rb") != 0 || !f) { err = "cannot open"; return false; }
    Header h{};
    bool ok = fread(&h, sizeof h, 1, f) == 1 && memcmp(h.magic, "DNDRSNAP", 8) == 0 &&
              h.version >= 1 && h.version <= kSnapshotVersion;
    if (ok && h.root_len && h.root_len < 32768) {
        root.resize(h.root_len);
        ok = fread(root.data(), 1, h.root_len, f) == h.root_len;
    }
    fclose(f);
    if (!ok) err = "not a Volundex snapshot";
    return ok;
}

bool snapshot_load(const std::string& path, Tree& t, std::string& err,
                   UsnCheckpoint* checkpoint, SnapshotProvenance* provenance) {
    FILE* f = nullptr;
    std::wstring wpath = utf8_to_wide(path);
    if (_wfopen_s(&f, wpath.c_str(), L"rb") != 0 || !f) { err = "cannot open " + path; return false; }
    Header h{};
    if (fread(&h, sizeof h, 1, f) != 1 || memcmp(h.magic, "DNDRSNAP", 8) != 0) {
        fclose(f); err = "not a Volundex snapshot"; return false;
    }
    if (h.version < kMinSnapshotVersion || h.version > kSnapshotVersion) {
        fclose(f);
        if (h.version >= 1 && h.version < kMinSnapshotVersion) {
            err = "snapshot version " + std::to_string(h.version) +
                  " predates the checksum trailer, so a downgraded file cannot be told from a "
                  "genuine one; re-save it with this build";
            return false;
        }
        err = "unsupported snapshot version " + std::to_string(h.version) + " (this build reads " +
              std::to_string(kMinSnapshotVersion) + "-" + std::to_string(kSnapshotVersion) + ")";
        return false;
    }
    // v1/v2 predate the trailer, v3 predates the checkpoint, v4 predates
    // provenance. They are read exactly as they were written so a snapshot
    // taken before an upgrade still opens; only the trailer actually present
    // is verified.
    const bool has_trailer = h.version >= 3;
    const bool has_checkpoint = h.version >= 4;
    const bool has_provenance = h.version >= 5;
    const bool has_details = h.version >= 6;

    // Refuse to allocate on a claim we have not checked against the file we
    // actually have (COMPLIANCE G-6, load-time size guard). A 36-byte file
    // claiming 200M nodes would otherwise ask for ~8 GB before the first
    // failed read.
    _fseeki64(f, 0, SEEK_END);
    const uint64_t actual = (uint64_t)_ftelli64(f);
    _fseeki64(f, (long long)sizeof(Header), SEEK_SET);
    const std::string problem = snapshot_layout_problem(h.node_count, h.name_chars, h.root_len,
                                                       actual, has_trailer, has_checkpoint,
                                                       has_provenance, has_details);
    if (!problem.empty()) { fclose(f); err = problem; return false; }

    Crc32 crc;
    crc.update(&h, sizeof h);

    std::string root_utf8;
    if (h.root_len) {
        root_utf8.resize(h.root_len);
        if (fread(root_utf8.data(), 1, h.root_len, f) != h.root_len) { fclose(f); err = "truncated root"; return false; }
        crc.update(root_utf8.data(), h.root_len);
    }

    t.clear();
    t.nodes.resize((size_t)h.node_count);
    DiskNode d{};   // an old, shorter record leaves ctime at 0
    const size_t node_bytes = has_details ? sizeof d : kOldNodeBytes;
    for (size_t i = 0; i < (size_t)h.node_count; ++i) {
        if (fread(&d, node_bytes, 1, f) != 1) { fclose(f); err = "truncated node table"; return false; }
        crc.update(&d, node_bytes);
        Node& n = t.nodes[i];
        // A parent that points at itself or forward would never be reached by
        // the rollup, so clamp anything not strictly behind this node.
        n.parent = (i == 0 || d.parent >= i) ? 0 : d.parent;
        n.name_off = d.name_off;
        n.name_len = d.name_len;
        n.flags = d.flags;
        n.size = d.size;
        n.alloc = d.alloc;
        n.mtime = has_details || !n.is_dir() ? d.mtime : 0;
        n.ctime = d.ctime;
        n.link_count = has_details ? d.links : 0;
        n.slack = derived_waste(n, has_details && (h.flags & kFlagWasteDerived) != 0);
        if (i == 0) { n.flags |= NF_DIR; n.size = 0; n.alloc = 0; }
    }
    t.names.resize((size_t)h.name_chars);
    if (h.name_chars && fread(t.names.data(), sizeof(wchar_t), (size_t)h.name_chars, f) != (size_t)h.name_chars) {
        fclose(f); err = "truncated name blob"; return false;
    }
    if (h.name_chars) crc.update(t.names.data(), (size_t)h.name_chars * sizeof(wchar_t));

    if (has_details) {
        // Both lists are bounded by what is left in the file before anything is
        // allocated, and every id by the node table.
        auto left = [&]() -> uint64_t {
            const long long p = _ftelli64(f);
            return p >= 0 && (uint64_t)p <= actual ? actual - (uint64_t)p : 0;
        };
        auto fail = [&](const char* what) { fclose(f); err = what; return false; };
        uint64_t count = 0;
        if (fread(&count, sizeof count, 1, f) != 1) return fail("snapshot is truncated: the details are missing");
        crc.update(&count, sizeof count);
        if (count > h.node_count || count > left() / sizeof(DiskExtra))
            return fail("snapshot details claim more entries than the file holds");
        DiskExtra x{};
        for (uint64_t i = 0; i < count; ++i) {
            if (fread(&x, sizeof x, 1, f) != 1) return fail("snapshot is truncated: a detail is missing");
            crc.update(&x, sizeof x);
            if (x.node >= h.node_count) return fail("snapshot detail names a node that does not exist");
            Node& n = t.nodes[x.node];
            n.errors = x.errors;
            n.ads_streams = (uint16_t)std::min<uint32_t>(x.ads_streams, 0xFFFFu);
            n.ads_bytes = x.ads_bytes;
            n.comp_logical = x.comp_logical;
            n.comp_alloc = x.comp_alloc;
            n.comp_stored = x.comp_stored;
            n.slack = x.slack;
        }
        if (fread(&count, sizeof count, 1, f) != 1) return fail("snapshot is truncated: the hard links are missing");
        crc.update(&count, sizeof count);
        if (count > h.node_count || count > left() / sizeof(DiskLink))
            return fail("snapshot claims more hard links than the file holds");
        t.links.reserve((size_t)count);
        for (uint64_t i = 0; i < count; ++i) {
            DiskLink l{};
            if (fread(&l, sizeof l, 1, f) != 1) return fail("snapshot is truncated: a hard link is missing");
            crc.update(&l, sizeof l);
            if (l.name >= h.node_count || l.owner >= h.node_count)
                return fail("snapshot hard link names a node that does not exist");
            t.links.push_back({l.name, l.owner});
        }
    }

    if (provenance) *provenance = SnapshotProvenance{};
    if (has_provenance) {
        ProvenanceHeader pb{};
        if (fread(&pb, sizeof pb, 1, f) != 1) {
            fclose(f); err = "snapshot is truncated: the provenance block is missing"; return false;
        }
        crc.update(&pb, sizeof pb);
        if (provenance) {
            provenance->refused_entries = pb.refused_entries;
            provenance->depth_capped = (pb.flags & 1u) != 0;
        }
        // Everything after the warnings must be exactly the checkpoint and
        // the checksum trailer. Bound the count and each length against that
        // before allocating anything.
        const uint64_t tail = kCheckpointBytes + 4;
        const long long here = _ftelli64(f);
        if (here < 0 || (uint64_t)here > actual || actual - (uint64_t)here < tail) {
            fclose(f);
            err = "snapshot is truncated: the provenance block has no room for the trailer";
            return false;
        }
        const uint64_t budget = actual - (uint64_t)here - tail;
        if ((uint64_t)pb.warning_count > budget / 4) {
            fclose(f);
            err = "snapshot provenance claims " + std::to_string(pb.warning_count) +
                  " warnings but only " + std::to_string(budget) + " bytes remain";
            return false;
        }
        for (uint32_t i = 0; i < pb.warning_count; ++i) {
            uint32_t len = 0;
            if (fread(&len, sizeof len, 1, f) != 1) {
                fclose(f); err = "snapshot is truncated: a provenance warning is missing"; return false;
            }
            crc.update(&len, sizeof len);
            const long long p = _ftelli64(f);
            const uint64_t left = (p >= 0 && (uint64_t)p <= actual) ? actual - (uint64_t)p : 0;
            if (p < 0 || len > left || left - len < tail) {
                fclose(f);
                err = "snapshot provenance warning " + std::to_string(i) + " claims " +
                      std::to_string(len) + " bytes, past the end of the file";
                return false;
            }
            std::string w(len, '\0');
            if (len && fread(w.data(), 1, len, f) != len) {
                fclose(f); err = "snapshot is truncated: a provenance warning is incomplete"; return false;
            }
            if (len) crc.update(w.data(), len);
            if (provenance) provenance->warnings.push_back(std::move(w));
        }
        const long long after = _ftelli64(f);
        if (after < 0 || (uint64_t)after + tail != actual) {
            const uint64_t extra = (after >= 0 && actual >= (uint64_t)after + tail)
                                       ? actual - (uint64_t)after - tail : 0;
            fclose(f);
            err = "snapshot provenance leaves " + std::to_string(extra) +
                  " unexpected byte(s) before the checksum trailer";
            return false;
        }
    }

    if (has_checkpoint) {
        CheckpointBlock cb{};
        if (fread(&cb, sizeof cb, 1, f) != 1) {
            fclose(f); err = "snapshot is truncated: the USN checkpoint is missing"; return false;
        }
        crc.update(&cb, sizeof cb);
        if (checkpoint) {
            checkpoint->journal_id = cb.journal_id;
            checkpoint->next_usn = cb.next_usn;
            checkpoint->volume_serial = cb.volume_serial;
        }
    } else if (checkpoint) {
        *checkpoint = UsnCheckpoint{};   // v1-v3: no checkpoint, refresh falls back to a full scan
    }

    if (has_trailer) {
        uint32_t stored = 0;
        if (fread(&stored, sizeof stored, 1, f) != 1) {
            fclose(f); err = "snapshot is truncated: the checksum trailer is missing"; return false;
        }
        const uint32_t computed = crc.value();
        if (computed != stored) {
            char buf[192];
            snprintf(buf, sizeof buf,
                     "snapshot checksum mismatch: payload CRC32 is 0x%08x but the trailer says 0x%08x "
                     "(the file is truncated, corrupt or was edited)",
                     computed, stored);
            fclose(f); err = buf;
            return false;
        }
    }
    fclose(f);
    if (t.nodes.empty()) { err = "empty snapshot"; return false; }
    if (root_utf8.size()) {
        std::wstring rw = utf8_to_wide(root_utf8);
        const Node& r = t.nodes[0];
        if (r.name_off > t.names.size() || r.name_len > t.names.size() - r.name_off || r.name_len == 0) {
            t.nodes[0].name_off = (uint32_t)t.names.size();
            t.nodes[0].name_len = (uint32_t)rw.size();
            t.names += rw;
        }
    }
    t.root = 0;
    // v2+ stores per-node own sizes, so the rollup has to be rebuilt; v1 files
    // already carry rollups and must not be aggregated again.
    if (h.version >= 2) t.aggregate();
    return true;
}

// ---------------------------------------------------------------- self-test
namespace {

std::wstring selftest_path() {
    wchar_t dir[MAX_PATH + 1] = {0};
    const DWORD n = GetTempPathW(MAX_PATH, dir);
    if (n == 0 || n > MAX_PATH) return {};
    wchar_t name[80] = {0};
    swprintf_s(name, L"volundex-snaptest-%lu-%llu.volundex", GetCurrentProcessId(),
               (unsigned long long)GetTickCount64());
    return std::wstring(dir, n) + name;
}

bool read_whole(const std::wstring& path, std::string& out) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    char buf[65536];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, got);
    const bool ok = ferror(f) == 0;
    fclose(f);
    return ok;
}

bool write_whole(const std::wstring& path, const std::string& data) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f) return false;
    const bool ok = data.empty() || fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

} // namespace

bool snapshot_selftest(std::string& report) {
    bool ok = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) ok = false;
    };
    auto hex32 = [](uint32_t v) {
        char b[16];
        snprintf(b, sizeof b, "0x%08x", v);
        return std::string(b);
    };

    // The published CRC-32 check value for "123456789": pins polynomial,
    // reflection and the init/final XOR in one comparison.
    const uint32_t vec = snapshot_crc32("123456789", 9);
    check("snapshot/crc32-vector", vec == 0xCBF43926u, hex32(vec));

    // A tree with two files so the node table and the name blob are both real.
    Tree t;
    uint32_t dir = t.add_node(0, L"root", 4, NF_DIR);
    uint32_t f1 = t.add_node(dir, L"one.bin", 7, 0);
    t.nodes[f1].size = 100;
    t.nodes[f1].alloc = 128;
    uint32_t f2 = t.add_node(dir, L"two.bin", 7, 0);
    t.nodes[f2].size = 50;
    t.nodes[f2].alloc = 64;
    t.aggregate();

    {
        Tree old = t, changed = t;
        changed.nodes[f1].size += 25;
        changed.nodes[f2].size -= 25;
        auto d = snapshot_diff(old, changed, 10);
        check("diff/same-total-files", d.size() == 2 && d[0].from + d[1].from == d[0].to + d[1].to);
        check("diff/grew", d.size() == 2 && std::string(d[1].kind) == "grew" && d[1].to == 125);
        check("diff/shrank", d.size() == 2 && std::string(d[0].kind) == "shrank" && d[0].to == 25);
        check("diff/zero-limit", snapshot_diff(old, changed, 0).empty());
        auto extra = changed.add_node(dir, L"Empty", 5, 0);
        changed.aggregate();
        d = snapshot_diff(old, changed, 10);
        check("diff/new-zero", d.size() == 3 && d.back().path == changed.path_of(extra) &&
              std::string(d.back().kind) == "new");
        d = snapshot_diff(changed, old, 10);
        check("diff/gone-zero", d.size() == 3 && std::string(d.back().kind) == "gone");
        changed.nodes[extra].size = 10000;
        d = snapshot_diff(old, changed, 5, 1);
        check("diff/top-across-budget", d.size() == 1 && d[0].to == 10000);
        uint32_t sub = dir;
        for (int i = 0; i < 128; ++i) sub = old.add_node(sub, L"Dir", 3, NF_DIR);
        auto leaf = old.add_node(sub, L"Case.TXT", 8, 0);
        old.aggregate();
        changed = old;
        changed.nodes[leaf].size = 42;
        changed.aggregate();
        d = snapshot_diff(old, changed, 150);
        check("diff/deep-folders", d.size() == 130);
        check("diff/deep-leaf-case", !d.empty() && d.back().path == old.path_of(leaf));
        d = snapshot_diff(t, changed, 150);
        check("diff/new-subtree", d.size() == 130 && std::string(d.back().kind) == "new");
        d = snapshot_diff(changed, t, 150);
        check("diff/gone-subtree", d.size() == 130 && std::string(d.back().kind) == "gone");
        changed = t;
        changed.nodes[f1].flags |= NF_DIR;
        d = snapshot_diff(t, changed, 1);
        check("diff/type-replaced", d.size() == 1 && std::string(d.front().kind) == "replaced");
        check("diff/identical", snapshot_diff(t, t, 10).empty());
    }

    const std::wstring p1w = selftest_path();
    if (p1w.empty()) {
        check("snapshot/temp", false, "no writable temp directory");
        return ok;
    }
    const std::string p1 = wide_to_utf8(p1w);
    std::string err;
    if (!snapshot_save(t, p1, err)) {
        check("snapshot/save", false, err);
        return ok;
    }
    std::string bytes;
    if (!read_whole(p1w, bytes) || bytes.size() <= 4) {
        check("snapshot/save", false, "short file");
        DeleteFileW(p1w.c_str());
        return ok;
    }

    // The writer's trailer must equal the checksum of everything before it.
    uint32_t stored = 0;
    memcpy(&stored, bytes.data() + bytes.size() - 4, 4);
    const uint32_t computed = snapshot_crc32(bytes.data(), bytes.size() - 4);
    check("snapshot/checksum-on-disk", stored == computed,
          hex32(stored) + (stored == computed ? "" : " != " + hex32(computed)));

    // Where the fixed (warning-free) provenance block starts, and the payload
    // the way versions 3 to 5 wrote it: 40-byte nodes, no details. The legacy
    // fixtures below are built from these.
    const size_t prov_off = bytes.size() - (kProvenanceFixedBytes + kCheckpointBytes + 4);
    uint32_t root_len = 0;
    memcpy(&root_len, bytes.data() + 32, sizeof root_len);
    const size_t nodes_off = sizeof(Header) + root_len;
    const size_t names_off = nodes_off + t.nodes.size() * sizeof(DiskNode);
    const size_t names_end = names_off + t.names.size() * sizeof(wchar_t);
    std::string no_prov = bytes.substr(0, nodes_off);
    for (size_t i = 0; i < t.nodes.size(); ++i)
        no_prov += bytes.substr(nodes_off + i * sizeof(DiskNode), kOldNodeBytes);
    no_prov += bytes.substr(names_off, names_end - names_off);
    const std::string checkpoint_bytes =
        bytes.substr(prov_off + kProvenanceFixedBytes, kCheckpointBytes);

    // One flipped payload byte: the load must refuse with a checksum error.
    // The flip is in the last name character, which no structural check would
    // otherwise notice.
    std::string corrupt = bytes;
    corrupt[names_end - 1] ^= 0x01;
    const std::wstring p2w = p1w + L".corrupt";
    bool rejected = false;
    std::string detail;
    if (write_whole(p2w, corrupt)) {
        Tree c;
        std::string cerr;
        rejected = !snapshot_load(wide_to_utf8(p2w), c, cerr) && cerr.find("checksum mismatch") != std::string::npos;
        if (!rejected) detail = cerr;
        DeleteFileW(p2w.c_str());
    }
    check("snapshot/checksum-corrupt", rejected, detail);

    // A flipped byte in the trailer itself: no structural change at all, and
    // still rejected - the checksum is what decides, not the reader's luck.
    std::string badsum = bytes;
    badsum[badsum.size() - 1] ^= 0x80;
    const std::wstring p5w = p1w + L".badsum";
    bool badsum_rejected = false;
    detail.clear();
    if (write_whole(p5w, badsum)) {
        Tree b;
        std::string berr;
        badsum_rejected = !snapshot_load(wide_to_utf8(p5w), b, berr) &&
                          berr.find("checksum mismatch") != std::string::npos;
        if (!badsum_rejected) detail = berr;
        DeleteFileW(p5w.c_str());
    }
    check("snapshot/trailer-corrupt", badsum_rejected, detail);

    // A header claiming more nodes than the file can hold is rejected by the
    // layout guard before any allocation, not by a failed read afterwards.
    std::string inflated = bytes;
    const uint64_t claimed = (uint64_t)t.nodes.size() + 1000;
    memcpy(inflated.data() + 16, &claimed, sizeof claimed);
    const std::wstring p3w = p1w + L".inflated";
    bool guard = false;
    detail.clear();
    if (write_whole(p3w, inflated)) {
        Tree g;
        std::string gerr;
        guard = !snapshot_load(wide_to_utf8(p3w), g, gerr) && gerr.find("header describes") != std::string::npos;
        if (!guard) detail = gerr;
        DeleteFileW(p3w.c_str());
    }
    check("snapshot/header-vs-file", guard, detail);

    // Downgrade path: the same payload with the trailer stripped and the
    // version field set back to 2 must be REFUSED. v1/v2 predate the checksum,
    // so accepting them means a one-byte edit to the version turns a corrupt
    // file into a silently wrong one (found by the QA pass; see QA-FINDINGS F-2).
    std::string legacy = no_prov;
    uint32_t v2 = 2;
    memcpy(legacy.data() + 8, &v2, sizeof v2);
    const std::wstring p4w = p1w + L".v2";
    bool downgrade_refused = false;
    detail.clear();
    if (write_whole(p4w, legacy)) {
        Tree l;
        std::string lerr;
        downgrade_refused = !snapshot_load(wide_to_utf8(p4w), l, lerr) &&
                            lerr.find("predates the checksum") != std::string::npos;
        if (!downgrade_refused) detail = lerr.empty() ? "loaded without complaint" : lerr;
        DeleteFileW(p4w.c_str());
    }
    check("snapshot/downgrade-v2-refused", downgrade_refused, detail);

    // v3 files load too: the v3 fixture is the payload (checkpoint and
    // provenance stripped) with its CRC-32 recomputed over exactly the bytes
    // the loader covers - computed here, never hard-coded, because a zero
    // trailer IS corruption and must be rejected.
    std::string v3file = no_prov;
    uint32_t v3 = 3;
    memcpy(v3file.data() + 8, &v3, sizeof v3);
    {
        const uint32_t v3sum = snapshot_crc32(v3file.data(), v3file.size());
        v3file.append(reinterpret_cast<const char*>(&v3sum), sizeof v3sum);
    }
    const std::wstring p6w = p1w + L".v3";
    bool v3_ok = false;
    detail.clear();
    if (write_whole(p6w, v3file)) {
        Tree v;
        UsnCheckpoint vcp;
        std::string verr;
        v3_ok = snapshot_load(wide_to_utf8(p6w), v, verr, &vcp) &&
                v.nodes.size() == t.nodes.size() &&
                v.nodes[v.root].size == t.nodes[t.root].size && !vcp.has();
        if (!v3_ok) detail = verr + (vcp.has() ? " / unexpected checkpoint" : "");
        DeleteFileW(p6w.c_str());
    }
    check("snapshot/legacy-v3", v3_ok, detail);

    // The check stays live for v3: one flipped payload byte must be refused.
    std::string v3bad = v3file;
    v3bad[v3bad.size() - 5] ^= 0x01;   // inside the payload, before the trailer
    const std::wstring p8w = p1w + L".v3bad";
    bool v3_rejected = false;
    detail.clear();
    if (write_whole(p8w, v3bad)) {
        Tree v;
        std::string verr;
        v3_rejected = !snapshot_load(wide_to_utf8(p8w), v, verr) &&
                      verr.find("checksum mismatch") != std::string::npos;
        if (!v3_rejected) detail = verr;
        DeleteFileW(p8w.c_str());
    }
    check("snapshot/legacy-v3-corrupt", v3_rejected, detail);

    // v4 files (the previous current version) keep loading: payload plus the
    // checkpoint block, no provenance. Its provenance comes back empty rather
    // than as an error.
    {
        std::string v4file = no_prov + checkpoint_bytes;
        uint32_t v4 = 4;
        memcpy(v4file.data() + 8, &v4, sizeof v4);
        const uint32_t v4sum = snapshot_crc32(v4file.data(), v4file.size());
        v4file.append(reinterpret_cast<const char*>(&v4sum), sizeof v4sum);
        const std::wstring p10w = p1w + L".v4";
        bool v4_ok = false;
        detail.clear();
        if (write_whole(p10w, v4file)) {
            Tree v;
            UsnCheckpoint vcp;
            SnapshotProvenance vprov;
            std::string verr;
            v4_ok = snapshot_load(wide_to_utf8(p10w), v, verr, &vcp, &vprov) &&
                    v.nodes.size() == t.nodes.size() && !vcp.has() &&
                    vprov.refused_entries == 0 && !vprov.depth_capped &&
                    vprov.warnings.empty();
            if (!v4_ok) detail = verr;
            DeleteFileW(p10w.c_str());
        }
        check("snapshot/legacy-v4", v4_ok, detail);
    }

    // Version 5, what this build wrote before: the same with the provenance back.
    {
        std::string v5file = no_prov + bytes.substr(prov_off, kProvenanceFixedBytes) + checkpoint_bytes;
        const uint32_t v5 = 5;
        memcpy(v5file.data() + 8, &v5, sizeof v5);
        const uint32_t v5sum = snapshot_crc32(v5file.data(), v5file.size());
        v5file.append(reinterpret_cast<const char*>(&v5sum), sizeof v5sum);
        const std::wstring p12w = p1w + L".v5";
        bool v5_ok = false;
        detail.clear();
        if (write_whole(p12w, v5file)) {
            Tree v;
            std::string verr;
            v5_ok = snapshot_load(wide_to_utf8(p12w), v, verr) && v.nodes.size() == t.nodes.size() &&
                    v.nodes[v.root].size == t.nodes[t.root].size && v.nodes[f1].ctime == 0 &&
                    v.links.empty();
            if (!v5_ok) detail = verr;
            DeleteFileW(p12w.c_str());
        }
        check("snapshot/legacy-v5", v5_ok, detail);
    }

    // Everything a scan can put on a node comes back, field by field: exports
    // and the API must not differ between a live scan and its snapshot.
    {
        Tree full = t;
        full.nodes[full.root].flags = NF_DIR;    // as every scanner marks it
        const uint32_t extra = full.add_node(dir, L"one-again.bin", 13, NF_HARDLINK);
        full.nodes[dir].mtime = 1000000000;      // 2001; the files in it are newer
        full.nodes[dir].ctime = 900000000;
        full.nodes[dir].errors = 3;
        full.nodes[f1].mtime = 1700000000;
        full.nodes[f1].ctime = 1600000000;
        full.nodes[f1].link_count = 2;
        full.nodes[f1].ads_streams = 2;
        full.nodes[f1].ads_bytes = 77;
        full.nodes[f1].comp_logical = 100;
        full.nodes[f1].comp_alloc = 96;
        full.nodes[f1].comp_stored = 32;
        full.nodes[f1].slack = 28;               // 128 - 100, the derived value
        full.nodes[f2].slack = 5;                // not 64 - 50: must be stored
        full.links.push_back({extra, f1});
        full.nodes[full.root].size = full.nodes[full.root].alloc = 0;
        full.nodes[full.root].files = full.nodes[full.root].dirs = 0;
        full.aggregate();
        const std::wstring p13w = p1w + L".full";
        Tree back;
        std::string why = "not saved";
        bool same = snapshot_save(full, wide_to_utf8(p13w), err) &&
                    snapshot_load(wide_to_utf8(p13w), back, err) &&
                    back.nodes.size() == full.nodes.size() && back.links.size() == 1 &&
                    back.links[0].name == extra && back.links[0].owner == f1;
        for (size_t i = 0; same && i < full.nodes.size(); ++i) {
            const Node &x = full.nodes[i], &y = back.nodes[i];
            same = x.size == y.size && x.alloc == y.alloc && x.files == y.files && x.dirs == y.dirs &&
                   x.mtime == y.mtime && x.ctime == y.ctime && x.newest == y.newest &&
                   x.flags == y.flags && x.errors == y.errors && x.ads_streams == y.ads_streams &&
                   x.link_count == y.link_count && x.ads_bytes == y.ads_bytes &&
                   x.comp_logical == y.comp_logical && x.comp_alloc == y.comp_alloc &&
                   x.comp_stored == y.comp_stored && x.slack == y.slack;
            if (!same) why = "node " + std::to_string(i) + " differs";
        }
        check("snapshot/every-field", same, same ? "" : (err.empty() ? why : err));
        check("snapshot/folder-own-date",
              same && back.nodes[dir].mtime == 1000000000 && back.nodes[dir].newest == 1700000000,
              "own 2001, newest file 2023");

        // An id outside the node table is refused, also with a valid checksum.
        std::string bad;
        bool refused = false;
        detail.clear();
        if (read_whole(p13w, bad)) {
            const size_t at = nodes_off + full.nodes.size() * sizeof(DiskNode) +
                              full.names.size() * sizeof(wchar_t) + 8;   // first extra's node id
            const uint32_t nowhere = 0x7FFFFFFFu;
            memcpy(bad.data() + at, &nowhere, sizeof nowhere);
            const uint32_t sum = snapshot_crc32(bad.data(), bad.size() - 4);
            memcpy(bad.data() + bad.size() - 4, &sum, sizeof sum);
            Tree b;
            std::string berr;
            refused = write_whole(p13w, bad) && !snapshot_load(wide_to_utf8(p13w), b, berr) &&
                      berr.find("does not exist") != std::string::npos;
            if (!refused) detail = berr;
        }
        DeleteFileW(p13w.c_str());
        check("snapshot/detail-bounds", refused, detail);
    }

    // v5 provenance round-trips exactly: refusal tally, depth-cap flag and
    // every warning string survive save/load (final review R-07).
    {
        SnapshotProvenance pv;
        pv.refused_entries = 6;
        pv.depth_capped = true;
        pv.warnings.push_back("6 of 9 entries refused");
        pv.warnings.push_back("unsafe entry skipped: ..\\escape");
        const std::wstring p9w = p1w + L".prov";
        bool round = false;
        detail.clear();
        if (snapshot_save(t, wide_to_utf8(p9w), err, UsnCheckpoint(), pv)) {
            Tree p;
            SnapshotProvenance got;
            UsnCheckpoint cp2;
            round = snapshot_load(wide_to_utf8(p9w), p, err, &cp2, &got) &&
                    p.nodes.size() == t.nodes.size() && !cp2.has() &&
                    got.refused_entries == 6 && got.depth_capped &&
                    got.warnings.size() == 2 && got.warnings[0] == pv.warnings[0] &&
                    got.warnings[1] == pv.warnings[1];
            if (!round) detail = err;
        } else {
            detail = err;
        }
        DeleteFileW(p9w.c_str());
        check("snapshot/provenance-roundtrip", round, detail);
    }

    // A corrupted provenance warning count with a valid checksum must still be
    // refused by the bounds check before allocating, not loop or crash.
    {
        std::string badprov = bytes;
        const uint32_t huge = 0xFFFFFFFFu;
        memcpy(badprov.data() + prov_off + 12, &huge, sizeof huge);
        const uint32_t badsum2 = snapshot_crc32(badprov.data(), badprov.size() - 4);
        memcpy(badprov.data() + badprov.size() - 4, &badsum2, sizeof badsum2);
        const std::wstring p11w = p1w + L".badprov";
        bool refused = false;
        detail.clear();
        if (write_whole(p11w, badprov)) {
            Tree b;
            std::string berr;
            refused = !snapshot_load(wide_to_utf8(p11w), b, berr) &&
                      berr.find("provenance") != std::string::npos;
            if (!refused) detail = berr;
            DeleteFileW(p11w.c_str());
        }
        check("snapshot/provenance-bounds", refused, detail);
    }

    // The v4 checkpoint round-trips: save with one, load it back unchanged;
    // a zero checkpoint reads back as "no checkpoint".
    {
        UsnCheckpoint cp{0x1111222233334444ull, 0x5555666677778888ull, 0xAABBCCDDu};
        const std::wstring p7w = p1w + L".cp";
        bool round = false;
        detail.clear();
        UsnCheckpoint zero_cp;
        if (snapshot_save(t, wide_to_utf8(p7w), err, cp) &&
            snapshot_save(t, p1, err, zero_cp)) {   // p1 overwritten: zero checkpoint
            Tree c2;
            UsnCheckpoint got;
            round = snapshot_load(p1, c2, err, &got) && !got.has() &&
                    snapshot_load(wide_to_utf8(p7w), c2, err, &got) &&
                    got.journal_id == cp.journal_id && got.next_usn == cp.next_usn &&
                    got.volume_serial == cp.volume_serial;
            if (!round) detail = err;
        } else {
            detail = err;
        }
        DeleteFileW(p7w.c_str());
        check("snapshot/checkpoint-roundtrip", round, detail);
    }

    DeleteFileW(p1w.c_str());
    return ok;
}

// ------------------------------------------------------------------- diffing
//
// Rank the entire scan, building paths only for the winners. An explicit
// stack lets deep snapshots use the same traversal as shallow ones.
std::vector<DiffEntry> snapshot_diff(const Tree& a, const Tree& b, size_t top, size_t budget) {
    const size_t limit = std::min(top, budget);
    if (!limit || a.root >= a.nodes.size() || b.root >= b.nodes.size()) return {};
    constexpr uint32_t none = Node::kNoNode;
    struct Change {
        uint32_t x, y;
        uint64_t magnitude;
        size_t ordinal;
        const char* kind;
    };
    auto better = [](const Change& x, const Change& y) {
        return x.magnitude != y.magnitude ? x.magnitude > y.magnitude : x.ordinal < y.ordinal;
    };
    std::vector<Change> best;
    std::vector<std::pair<uint32_t, uint32_t>> todo{{a.root, b.root}};
    size_t order = 0;
    auto visit = [&](uint32_t x, uint32_t y) {
        const bool od = x != none && a.nodes[x].is_dir();
        const bool nd = y != none && b.nodes[y].is_dir();
        if (od || nd) todo.emplace_back(od ? x : none, nd ? y : none);
        const uint64_t from = x == none ? 0 : a.nodes[x].size;
        const uint64_t to = y == none ? 0 : b.nodes[y].size;
        if (x != none && y != none && from == to && od == nd) return;
        const char* kind = x == none ? "new" : y == none ? "gone" : od != nd ? "replaced" :
                           to > from ? "grew" : "shrank";
        Change item{x, y, to > from ? to - from : from - to, order++, kind};
        if (best.size() == limit) {
            if (!better(item, best.front())) return;
            std::pop_heap(best.begin(), best.end(), better);
            best.pop_back();
        }
        best.push_back(item);
        std::push_heap(best.begin(), best.end(), better);
    };
    while (!todo.empty()) {
        auto [left, right] = todo.back();
        todo.pop_back();
        // Prefer exact names even on NTFS, which can have case-sensitive
        // directories. A match can only be consumed once.
        std::unordered_multimap<std::wstring, uint32_t> remaining;
        for (auto y = right == none ? none : b.nodes[right].first_child; y != none; y = b.nodes[y].next_sib)
            remaining.emplace(b.name_of(y), y);
        std::vector<uint32_t> unmatched;
        for (auto x = left == none ? none : a.nodes[left].first_child; x != none; x = a.nodes[x].next_sib) {
            auto it = remaining.find(a.name_of(x));
            if (it == remaining.end()) unmatched.push_back(x);
            else { visit(x, it->second); remaining.erase(it); }
        }
#ifdef _WIN32
        if (!unmatched.empty() && !remaining.empty()) {
            auto folded = [](std::wstring s) {
                for (auto& ch : s) ch = (wchar_t)towlower(ch);
                return s;
            };
            decltype(remaining) by_case;
            for (const auto& pair : remaining) by_case.emplace(folded(pair.first), pair.second);
            remaining.swap(by_case);
            for (auto x : unmatched) {
                auto it = remaining.find(folded(a.name_of(x)));
                if (it == remaining.end()) visit(x, none);
                else { visit(x, it->second); remaining.erase(it); }
            }
            unmatched.clear();
        }
#endif
        for (auto x : unmatched) visit(x, none);
        for (const auto& pair : remaining) visit(none, pair.second);
    }
    std::sort_heap(best.begin(), best.end(), better);
    std::vector<DiffEntry> out;
    out.reserve(best.size());
    for (const auto& e : best)
        out.push_back({e.y == none ? a.path_of(e.x) : b.path_of(e.y),
                       e.x == none ? 0 : a.nodes[e.x].size,
                       e.y == none ? 0 : b.nodes[e.y].size, e.kind});
    return out;
}

bool file_mtime(const std::string& path, int64_t& mtime, uint64_t& size) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(utf8_to_wide(path).c_str(), GetFileExInfoStandard, &fad)) return false;
    ULARGE_INTEGER ul;
    ul.LowPart = fad.ftLastWriteTime.dwLowDateTime;
    ul.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    mtime = (int64_t)((ul.QuadPart - 116444736000000000ULL) / 10000000ULL);
    size = ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    return true;
}

} // namespace volundex
