// Volundex - read-only ZIP inspection (central directory + raw deflate)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// One central-directory record. Sizes, CRC and the method come from the
// central directory, which is authoritative: when the "data descriptor" flag
// is set, the per-entry local header carries zeros instead.
struct ZipEntry {
    std::string name;            // UTF-8, '/' separators, no leading/trailing '/'
    uint16_t flags = 0;          // general-purpose bit flag
    uint16_t method = 0;         // 0 = stored, 8 = deflate (the two we decode)
    uint16_t dos_time = 0;       // raw MS-DOS time word
    uint16_t dos_date = 0;       // raw MS-DOS date word
    uint32_t crc32 = 0;          // CRC-32 of the uncompressed bytes
    uint32_t external_attr = 0;  // host attributes; DOS bits in the low byte
    uint64_t compressed = 0;
    uint64_t size = 0;           // uncompressed
    uint64_t local_offset = 0;   // offset of this entry's local file header
    int64_t mtime = 0;           // unix seconds, DOS wall clock read as UTC
    bool utf8_name = false;      // bit 11 of `flags` was set
    bool is_dir = false;
    bool encrypted = false;      // bit 0 (or strong encryption, bit 6)
    bool supported = false;      // stored or deflate, and not encrypted

    // size / compressed, 1.0 for an empty entry. Always finite for an accepted
    // record: the reader refuses one that declares output with no input.
    double ratio() const;
    // "YYYY-MM-DDTHH:MM:SS" from the DOS words; "" when they are invalid.
    std::string mtime_text() const;
};

// A central-directory record the reader declined to expose, with the reason.
struct ZipSkip {
    std::string raw_name;   // as stored; not necessarily valid UTF-8
    std::string reason;
};

// Every limit the reader enforces. The defaults are policy, not magic: they are
// what a local single-user inspection tool can afford to materialise.
struct ZipLimits {
    uint64_t max_entries = 250000;           // central-directory records
    uint64_t max_entry_size = 1ull << 30;    // 1 GiB of output for one read
    uint64_t max_total_size = 256ull << 30;  // 256 GiB declared expansion
    // Deflate cannot expand more than 1032:1 (32 KiB window, 258-byte matches),
    // so a ratio above 1100 is a header that lies rather than a stream anyone
    // can decode - which is exactly what a zip bomb's directory says. The floor
    // keeps the test away from small files, whose ratios are naturally noisy.
    uint64_t max_ratio = 1100;
    uint64_t ratio_floor = 4ull << 20;       // ...applied above this size only
    uint64_t max_central_dir = 64ull << 20;  // bytes of directory records
};

struct ZipArchive {
    std::string path;             // as opened, for display
    uint64_t file_bytes = 0;
    uint64_t records = 0;         // records the end-of-directory claims
    uint64_t total_size = 0;      // sum of the accepted entries' uncompressed size
    uint64_t total_compressed = 0;
    uint64_t skipped_total = 0;   // records declined; `skipped` holds the first 32
    bool zip64 = false;
    std::string comment;          // archive comment, UTF-8
    std::vector<ZipEntry> entries;
    std::vector<ZipSkip> skipped;
};

// Walks the end-of-central-directory record (ZIP64 included) and the central
// directory. Read-only, bounded, and never writes to disk. Returns false with a
// message in `err` for anything that is not a sane archive.
bool zip_open(const std::string& path, ZipArchive& out, std::string& err,
              const ZipLimits& lim = ZipLimits());

// Entry lookup that tolerates '\\' vs '/' and a trailing separator. Returns
// null when the normalised name is absent, or when the query itself is not a
// safe entry name.
const ZipEntry* zip_find(const ZipArchive& ar, const std::string& name);

// Decodes one entry into `bytes`. Refuses anything above `max_bytes` (or the
// limits' per-entry cap) *before* allocating, verifies the CRC-32, and leaves
// `bytes` empty on any failure.
bool zip_read_entry(const std::string& path, const ZipEntry& e, std::string& bytes,
                    std::string& err, uint64_t max_bytes,
                    const ZipLimits& lim = ZipLimits());

// Raw RFC 1951 inflate into `out`, failing the moment the output would pass
// `max_out`. Exposed for the selftest and for callers that already hold a
// deflate stream.
bool zip_inflate_raw(const uint8_t* src, size_t src_len, std::string& out,
                     uint64_t max_out, std::string& err);

// Human name for a compression method ("stored", "deflate", "bzip2", ...).
std::string zip_method_name(uint16_t method);

// Renderable form of a stored entry name for consoles and text reports: every
// C0 control byte (LF, CR, TAB and the NUL that would truncate a C-string
// render) and DEL becomes %XX, everything else passes through unchanged. The
// result is length-carrying, so two entries that differ only after a NUL still
// display differently and no name can smuggle a raw control byte into output.
std::string zip_display_name(const std::string& raw);

// Proves the parser, the inflate decoder and the guards on synthetic archives
// built in memory; never touches the disk. One PASS/FAIL line per case.
bool zip_selftest(std::string& report);

} // namespace volundex
