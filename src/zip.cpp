// Volundex - read-only ZIP inspection
// SPDX-License-Identifier: Apache-2.0
//
// A disk-space tool meets archives constantly, and Volundex's contract is that it
// never writes to the disk it measures. So this reader only reads: no temporary
// file, no extraction, no network, no new dependency. `zip_open` walks the
// end-of-central-directory record and the central directory (ZIP64 included);
// `zip_read_entry` decodes exactly one entry in memory under a hard cap and
// verifies its CRC-32.
//
// The DEFLATE decoder below is ours (RFC 1951, canonical-Huffman, in the shape
// of Mark Adler's "puff") rather than zlib or miniz: every buffer on the archive
// path is then one we can point at and bound, and the shipped binary gains no
// new code to trust.
#include "zip.h"
#include "common.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace volundex {
namespace {

// ------------------------------------------------------------------ constants
constexpr uint32_t kSigLocal    = 0x04034b50;  // PK\x03\x04
constexpr uint32_t kSigCentral  = 0x02014b50;  // PK\x01\x02
constexpr uint32_t kSigEocd     = 0x06054b50;  // PK\x05\x06
constexpr uint32_t kSigZip64    = 0x06064b50;  // PK\x06\x06
constexpr uint32_t kSigLocator  = 0x07064b50;  // PK\x06\x07

constexpr uint64_t kEocdBytes   = 22;
constexpr uint64_t kMaxComment  = 65535;
constexpr size_t   kMaxName     = 4096;        // bytes of a usable entry name
constexpr size_t   kMaxSkips    = 32;          // records listed in ZipArchive::skipped

inline uint16_t rd16(const uint8_t* p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}
inline uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}
inline uint64_t rd64(const uint8_t* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

std::string hex32(uint32_t v) {
    char b[9];
    snprintf(b, sizeof b, "%08x", (unsigned)v);
    return std::string(b, 8);
}

// ------------------------------------------------------------------- input
// The parser is written against "read `len` bytes at `off`". A file-backed
// source never holds more than one bounded chunk in memory, and the in-memory
// source is what `zip_selftest` drives, so both paths share one parser.
class ByteSource {
public:
    ByteSource() = default;
    ~ByteSource() { close(); }
    ByteSource(const ByteSource&) = delete;
    ByteSource& operator=(const ByteSource&) = delete;

    bool open_file(const std::string& path, std::string& err) {
        const std::wstring w = utf8_to_wide(path);
        if (w.empty()) { err = "archive path is empty"; return false; }
        // A leading "\\" is either UNC (\\host\share - a network round trip
        // inside a "local" scan) or an NT object-manager prefix such as \??\.
        // Neither belongs in an archive read; the API refuses them too, so this
        // is the second lock on the same door.
        if (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\') {
            err = "network (UNC) and device archive paths are refused";
            return false;
        }
        HANDLE h = CreateFileW(scanned_file(w).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            // Bounded, non-absolute echo (pentest P-04): this text reaches a
            // 400 body through the archive routes, so it names the file, not
            // the resolved absolute path.
            const size_t s = path.find_last_of("\\/");
            err = "cannot open archive: " +
                  (s == std::string::npos ? path : path.substr(s + 1)) +
                  " (Windows error " + std::to_string((unsigned long)GetLastError()) + ")";
            return false;
        }
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
            CloseHandle(h);
            err = "cannot size archive";
            return false;
        }
        h_ = h;
        size_ = (uint64_t)sz.QuadPart;
        return true;
    }

    void open_mem(const void* p, size_t n) {
        close();
        mem_ = (const uint8_t*)p;
        size_ = (uint64_t)n;
    }

    uint64_t size() const { return size_; }

    bool read(uint64_t off, void* dst, size_t len, std::string& err) const {
        if (off > size_ || (uint64_t)len > size_ - off) {
            err = "read past the end of the archive";
            return false;
        }
        if (len == 0) return true;
        if (mem_) {
            memcpy(dst, mem_ + off, len);
            return true;
        }
        uint8_t* p = (uint8_t*)dst;
        size_t done = 0;
        while (done < len) {
            LARGE_INTEGER at{};
            at.QuadPart = (LONGLONG)(off + done);
            if (!SetFilePointerEx(h_, at, nullptr, FILE_BEGIN)) {
                err = "seek failed inside the archive (Windows error " +
                      std::to_string((unsigned long)GetLastError()) + ")";
                return false;
            }
            const DWORD want = (DWORD)std::min<size_t>(len - done, 1u << 20);
            DWORD got = 0;
            if (!ReadFile(h_, p + done, want, &got, nullptr) || got == 0) {
                err = "read failed inside the archive (Windows error " +
                      std::to_string((unsigned long)GetLastError()) + ")";
                return false;
            }
            done += got;
        }
        return true;
    }

private:
    void close() {
        if (h_ != INVALID_HANDLE_VALUE) { CloseHandle(h_); h_ = INVALID_HANDLE_VALUE; }
        mem_ = nullptr;
        size_ = 0;
    }

    HANDLE h_ = INVALID_HANDLE_VALUE;
    const uint8_t* mem_ = nullptr;
    uint64_t size_ = 0;
};

// -------------------------------------------------------------------- CRC-32
// IEEE 802.3, reflected polynomial 0xEDB88320, the one a zip stores.
struct Crc32Table {
    uint32_t t[256];
    Crc32Table() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
    }
};

uint32_t crc32_of(const uint8_t* p, size_t n) {
    static const Crc32Table tab;
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = tab.t[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

uint32_t crc32_of(const std::string& s) {
    return crc32_of((const uint8_t*)s.data(), s.size());
}

// ------------------------------------------------------------------ DOS time
// A zip timestamp is local wall-clock with no zone attached. The reader keeps
// the components and reads them as UTC: that is exact and deterministic, and
// mtime_text() always shows the recording machine's wall clock unchanged.
struct Civil {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
};

bool dos_to_civil(uint16_t date, uint16_t time, Civil& c) {
    const int year = 1980 + ((date >> 9) & 0x7F);
    const int month = (date >> 5) & 0x0F;
    const int day = date & 0x1F;
    const int hour = (time >> 11) & 0x1F;
    const int minute = (time >> 5) & 0x3F;
    const int second = (time & 0x1F) * 2;
    if (month < 1 || month > 12 || day < 1 || day > 31) return false;
    if (hour > 23 || minute > 59 || second > 59) return false;
    c.y = year; c.mo = month; c.d = day;
    c.h = hour; c.mi = minute; c.s = second;
    return true;
}

// Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant's
// days_from_civil). Exact, no <ctime>, no timezone database.
int64_t days_from_civil(int y, int m, int d) {
    y -= (m <= 2) ? 1 : 0;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// --------------------------------------------------------------------- names
bool looks_like_utf8(const std::string& s) {
    if (s.empty()) return true;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(),
                               nullptr, 0) > 0;
}

std::string cp437_to_utf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(437, 0, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        // CP437 ships with every Windows install; if the call fails anyway, keep
        // the name readable instead of failing the whole archive.
        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s) out.push_back(c < 0x80 ? (char)c : '?');
        return out;
    }
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(437, 0, s.data(), (int)s.size(), w.data(), n);
    return wide_to_utf8(w);
}

// Turns stored name bytes into UTF-8. Bit 11 says the bytes are UTF-8; without
// it the spec says CP437, but every Windows tool of the last twenty years writes
// UTF-8 without setting the flag, so valid UTF-8 is taken as-is and CP437 is the
// fallback. Both outcomes are recorded in ZipEntry::utf8_name.
bool decode_name(const std::string& raw, bool flagged_utf8, std::string& out,
                 std::string& why) {
    if (raw.empty()) { why = "entry name is empty"; return false; }
    if (flagged_utf8) {
        if (!looks_like_utf8(raw)) { why = "name is not valid UTF-8 although the UTF-8 flag is set"; return false; }
        out = raw;
    } else if (looks_like_utf8(raw)) {
        out = raw;
    } else {
        out = cp437_to_utf8(raw);
    }
    return true;
}

// Normalises a name to "a/b/c" and refuses anything that could address a path
// outside the archive: absolute names, drive letters, NTFS stream separators,
// control bytes and any ".." component. Nothing is ever extracted, but a name
// that escapes the root has no business in a listing either.
bool normalise_name(const std::string& in, std::string& out, std::string& why) {
    std::vector<std::string> parts;
    std::string cur;
    for (char ch : in) {
        const char c = (ch == '\\') ? '/' : ch;
        if (c == '/') {
            if (!cur.empty() && cur != ".") {
                if (cur == "..") { why = "name escapes the archive root (\"..\")"; return false; }
                parts.push_back(cur);
            }
            cur.clear();
            continue;
        }
        const unsigned char u = (unsigned char)c;
        if (u < 0x20 || u == 0x7F) { why = "name contains a control character"; return false; }
        if (c == ':') { why = "name carries a drive letter or NTFS stream separator"; return false; }
        cur.push_back(c);
    }
    if (!cur.empty() && cur != ".") {
        if (cur == "..") { why = "name escapes the archive root (\"..\")"; return false; }
        parts.push_back(cur);
    }
    if (parts.empty()) { why = "name has no usable components"; return false; }
    std::string joined;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) joined.push_back('/');
        joined += parts[i];
        if (joined.size() > kMaxName) { why = "name is longer than 4096 bytes"; return false; }
    }
    if (joined.empty()) { why = "name has no usable components"; return false; }
    // An absolute stored name ("/etc/passwd" or "\\srv\share\x") splits into the
    // same components as a relative one; refuse it explicitly so the listing
    // never suggests the name was rooted at the archive.
    if (!in.empty() && (in[0] == '/' || in[0] == '\\')) {
        why = "name is an absolute path";
        return false;
    }
    out.swap(joined);
    return true;
}

// ----------------------------------------------------------- raw DEFLATE (RFC 1951)
constexpr const char* kInflateOverrun =
    "deflate output exceeds the uncompressed size the entry declares";

// LSB-first bit reader over the compressed bytes. Every getter reports -1 when
// the input runs out, so a truncated stream can never read past its buffer.
struct BitReader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    uint32_t buf = 0;
    int cnt = 0;

    BitReader(const uint8_t* data, size_t len) : p(data), n(len) {}

    int bits(int need) {
        while (cnt < need) {
            if (pos >= n) return -1;
            buf |= (uint32_t)p[pos++] << cnt;
            cnt += 8;
        }
        const int v = (int)(buf & ((1u << need) - 1u));
        buf >>= need;
        cnt -= need;
        return v;
    }

    // Drops the bits of the current byte; stored blocks start byte-aligned.
    void align() {
        const int drop = cnt & 7;
        buf >>= drop;
        cnt -= drop;
    }

    // Bytes after align(): drain what the bit buffer already holds, then copy.
    bool bytes(uint8_t* dst, size_t len) {
        while (len && cnt >= 8) {
            *dst++ = (uint8_t)(buf & 0xFFu);
            buf >>= 8;
            cnt -= 8;
            --len;
        }
        if (len) {
            if (n - pos < len) return false;
            memcpy(dst, p + pos, len);
            pos += len;
        }
        return true;
    }
};

// Canonical Huffman table: counts per code length plus the symbols ordered by
// code. Decoding is one bit at a time (the shape of "puff"); ~20-40 MB/s, which
// is plenty for the caps this reader enforces.
struct Huffman {
    uint16_t count[16]{};    // codes of each length
    uint16_t symbol[288]{};  // symbols ordered by code

    bool build(const uint8_t* len, int n) {
        for (int i = 0; i < 16; ++i) count[i] = 0;
        for (int i = 0; i < n; ++i) {
            if (len[i] > 15) return false;
            count[len[i]]++;
        }
        if (n == 0 || count[0] == n) return true;   // no codes: every decode fails
        int left = 1;
        for (int i = 1; i < 16; ++i) {
            left <<= 1;
            left -= count[i];
            if (left < 0) return false;             // over-subscribed
        }
        uint16_t offs[16]{};
        for (int i = 1; i < 15; ++i) offs[i + 1] = (uint16_t)(offs[i] + count[i]);
        for (int i = 0; i < n; ++i)
            if (len[i]) symbol[offs[len[i]]++] = (uint16_t)i;
        return true;
    }

    int decode(BitReader& br) const {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len) {
            const int b = br.bits(1);
            if (b < 0) return -1;
            code |= b;
            const int c = count[len];
            if (code - first < c) return symbol[index + (code - first)];
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return -1;
    }
};

struct FixedTrees {
    Huffman lit, dist;
    FixedTrees() {
        uint8_t l[288];
        for (int i = 0; i < 144; ++i) l[i] = 8;
        for (int i = 144; i < 256; ++i) l[i] = 9;
        for (int i = 256; i < 280; ++i) l[i] = 7;
        for (int i = 280; i < 288; ++i) l[i] = 8;
        (void)lit.build(l, 288);
        uint8_t d[30];
        for (int i = 0; i < 30; ++i) d[i] = 5;
        (void)dist.build(d, 30);
    }
};

const uint16_t kLenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27,
                               31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
const uint8_t kLenExtra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                               2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
const uint16_t kDistBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129,
                                193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
                                6145, 8193, 12289, 16385, 24577};
const uint8_t kDistExtra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

bool inflate_blocks(const uint8_t* src, size_t n, std::string& out, uint64_t max_out,
                    std::string& err) {
    BitReader br(src, n);
    for (;;) {
        const int last = br.bits(1);
        if (last < 0) { err = "deflate stream ends before its final block"; return false; }
        const int type = br.bits(2);
        if (type < 0) { err = "deflate stream ends inside a block header"; return false; }

        if (type == 0) {
            br.align();
            const int len = br.bits(16);
            const int nlen = br.bits(16);
            if (len < 0 || nlen < 0) { err = "stored deflate block is truncated"; return false; }
            if ((len ^ 0xFFFF) != nlen) { err = "stored deflate block fails its LEN/NLEN check"; return false; }
            if ((uint64_t)len > max_out - out.size()) { err = kInflateOverrun; return false; }
            const size_t at = out.size();
            out.resize(at + (size_t)len);
            if (len && !br.bytes((uint8_t*)out.data() + at, (size_t)len)) {
                out.resize(at);
                err = "stored deflate block runs past the end of the stream";
                return false;
            }
        } else if (type == 1 || type == 2) {
            Huffman lit, dist;
            if (type == 1) {
                static const FixedTrees fixed;
                lit = fixed.lit;
                dist = fixed.dist;
            } else {
                const int hlit = br.bits(5), hdist = br.bits(5), hclen = br.bits(4);
                if (hlit < 0 || hdist < 0 || hclen < 0) {
                    err = "dynamic deflate header is truncated";
                    return false;
                }
                const int nlit = hlit + 257, ndist = hdist + 1, nclen = hclen + 4;
                if (nlit > 286 || ndist > 30) {
                    err = "dynamic deflate block declares too many codes";
                    return false;
                }
                static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5,
                                                  11, 4, 12, 3, 13, 2, 14, 1, 15};
                uint8_t cl[19] = {0};
                for (int i = 0; i < nclen; ++i) {
                    const int v = br.bits(3);
                    if (v < 0) { err = "dynamic deflate code-length list is truncated"; return false; }
                    cl[order[i]] = (uint8_t)v;
                }
                Huffman clh;
                if (!clh.build(cl, 19)) { err = "code-length Huffman tree is over-subscribed"; return false; }

                uint8_t lens[320] = {0};
                const int total = nlit + ndist;
                int i = 0;
                while (i < total) {
                    const int sym = clh.decode(br);
                    if (sym < 0) { err = "dynamic deflate code-length list is invalid"; return false; }
                    if (sym < 16) {
                        lens[i++] = (uint8_t)sym;
                        continue;
                    }
                    int rep = 0, extra = 0;
                    if (sym == 16) {
                        if (i == 0) { err = "repeat code 16 has no previous length"; return false; }
                        extra = br.bits(2);
                        rep = 3;
                    } else if (sym == 17) {
                        extra = br.bits(3);
                        rep = 3;
                    } else {
                        extra = br.bits(7);
                        rep = 11;
                    }
                    if (extra < 0) { err = "dynamic deflate code-length repeat is truncated"; return false; }
                    rep += extra;
                    if (i + rep > total) { err = "code-length repeat overruns the table"; return false; }
                    const uint8_t v = (sym == 16) ? lens[i - 1] : (uint8_t)0;
                    while (rep--) lens[i++] = v;
                }
                if (lens[256] == 0) { err = "dynamic deflate block has no end-of-block code"; return false; }
                if (!lit.build(lens, nlit)) { err = "literal/length Huffman tree is over-subscribed"; return false; }
                if (!dist.build(lens + nlit, ndist)) { err = "distance Huffman tree is over-subscribed"; return false; }
            }

            for (;;) {
                const int sym = lit.decode(br);
                if (sym < 0) { err = "invalid or truncated literal/length code"; return false; }
                if (sym < 256) {
                    if (out.size() >= max_out) { err = kInflateOverrun; return false; }
                    out.push_back((char)sym);
                    continue;
                }
                if (sym == 256) break;
                const int li = sym - 257;
                if (li >= 29) { err = "invalid length code in deflate stream"; return false; }
                int extra = br.bits(kLenExtra[li]);
                if (extra < 0) { err = "truncated length extra bits"; return false; }
                const uint32_t length = (uint32_t)kLenBase[li] + (uint32_t)extra;
                const int dsym = dist.decode(br);
                if (dsym < 0 || dsym >= 30) { err = "invalid distance code in deflate stream"; return false; }
                extra = br.bits(kDistExtra[dsym]);
                if (extra < 0) { err = "truncated distance extra bits"; return false; }
                const uint64_t distance = (uint64_t)kDistBase[dsym] + (uint64_t)extra;
                if (distance > out.size()) {
                    err = "distance points before the start of the deflate output";
                    return false;
                }
                if ((uint64_t)length > max_out - out.size()) { err = kInflateOverrun; return false; }
                const size_t from = out.size() - (size_t)distance;
                for (uint32_t k = 0; k < length; ++k) out.push_back(out[from + k]);
            }
        } else {
            err = "invalid deflate block type 3";
            return false;
        }
        if (last) return true;
    }
}

// --------------------------------------------------------------- central dir
// Reads the ZIP64 extended-information field (id 0x0001), whose members are
// present only for the fields that were saturated in the fixed record.
bool read_zip64_extra(const uint8_t* x, size_t xlen, uint64_t& uncomp, uint64_t& comp,
                      uint64_t& offset, uint32_t& disk) {
    size_t q = 0;
    bool found = false;
    while (q + 4 <= xlen) {
        const uint16_t id = rd16(x + q);
        const uint16_t sz = rd16(x + q + 2);
        q += 4;
        if ((size_t)sz > xlen - q) break;   // malformed: ignore the rest
        if (id == 0x0001) {
            size_t r = q;
            size_t left = sz;
            if (uncomp == 0xFFFFFFFFu && left >= 8) { uncomp = rd64(x + r); r += 8; left -= 8; }
            if (comp == 0xFFFFFFFFu && left >= 8) { comp = rd64(x + r); r += 8; left -= 8; }
            if (offset == 0xFFFFFFFFu && left >= 8) { offset = rd64(x + r); r += 8; left -= 8; }
            if (disk == 0xFFFFu && left >= 4) { disk = rd32(x + r); }
            found = true;
        }
        q += sz;
    }
    return found;
}

bool parse_archive(const ByteSource& src, const ZipLimits& lim, ZipArchive& ar,
                   std::string& err) {
    const uint64_t file = src.size();
    if (file < kEocdBytes) {
        err = "file is too small to be a zip archive (" + std::to_string(file) + " bytes)";
        return false;
    }
    ar.file_bytes = file;

    // ---- end of central directory: scan the tail backwards for PK\x05\x06,
    // accepting only a record whose comment length fits inside the file.
    const uint64_t tail = std::min<uint64_t>(file, kEocdBytes + kMaxComment);
    std::vector<uint8_t> buf((size_t)tail);
    if (!src.read(file - tail, buf.data(), buf.size(), err)) return false;

    int64_t eocd_at = -1;
    for (int64_t i = (int64_t)buf.size() - (int64_t)kEocdBytes; i >= 0; --i) {
        if (rd32(&buf[(size_t)i]) != kSigEocd) continue;
        const uint64_t clen = rd16(&buf[(size_t)i + 20]);
        if ((uint64_t)i + kEocdBytes + clen <= tail) { eocd_at = i; break; }
    }
    if (eocd_at < 0) {
        err = "no ZIP end-of-central-directory record: not a zip archive, or its tail is truncated";
        return false;
    }

    const uint8_t* e = &buf[(size_t)eocd_at];
    const uint16_t disk = rd16(e + 4);
    const uint16_t cd_disk = rd16(e + 6);
    const uint16_t disk_entries = rd16(e + 8);
    uint64_t entries = rd16(e + 10);
    uint64_t cd_size = rd32(e + 12);
    uint64_t cd_off = rd32(e + 16);
    const uint16_t comment_len = rd16(e + 20);
    if (comment_len) ar.comment.assign((const char*)e + 22, comment_len);
    const uint64_t eocd_off = file - tail + (uint64_t)eocd_at;

    if (disk != 0 || cd_disk != 0 ||
        (entries != 0xFFFF && disk_entries != (uint16_t)entries)) {
        err = "spanned (multi-disk) archives are not supported";
        return false;
    }

    if (entries == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
        if (eocd_off < 20) { err = "ZIP64 locator would start before the file"; return false; }
        uint8_t loc[20];
        if (!src.read(eocd_off - 20, loc, sizeof loc, err)) return false;
        if (rd32(loc) != kSigLocator) {
            err = "the 16-bit directory fields are saturated but the ZIP64 locator is missing";
            return false;
        }
        const uint64_t z64_off = rd64(loc + 8);
        uint8_t rec[56];
        if (!src.read(z64_off, rec, sizeof rec, err)) return false;
        if (rd32(rec) != kSigZip64) {
            err = "ZIP64 end-of-central-directory record has a bad signature";
            return false;
        }
        if (rd64(rec + 4) < 44) { err = "ZIP64 end-of-central-directory record is too short"; return false; }
        entries = rd64(rec + 32);
        cd_size = rd64(rec + 40);
        cd_off = rd64(rec + 48);
        ar.zip64 = true;
    }

    if (cd_off > file || cd_size > file - cd_off) {
        err = "central directory points outside the file (truncated archive, or data prepended to it)";
        return false;
    }
    if (cd_size > lim.max_central_dir) {
        err = "central directory is " + std::to_string(cd_size) +
              " bytes, above the " + std::to_string(lim.max_central_dir) + "-byte cap";
        return false;
    }
    // Every record has a 46-byte fixed part, so a directory smaller than
    // entries*46 cannot hold what the end record claims: that is truncation,
    // not an archive to spend time on.
    if (entries > cd_size / 46) {
        err = "central directory claims " + std::to_string(entries) + " entries in " +
              std::to_string(cd_size) + " bytes: truncated archive";
        return false;
    }
    if (entries > lim.max_entries) {
        err = "archive claims " + std::to_string(entries) + " entries, above the " +
              std::to_string(lim.max_entries) + "-entry cap";
        return false;
    }

    std::vector<uint8_t> cd((size_t)cd_size);
    if (cd_size && !src.read(cd_off, cd.data(), cd.size(), err)) return false;

    auto skip = [&](const std::string& raw, const std::string& why) {
        ar.skipped_total++;
        if (ar.skipped.size() < kMaxSkips) {
            ZipSkip s;
            s.raw_name = raw.substr(0, 256);
            s.reason = why;
            ar.skipped.push_back(std::move(s));
        }
    };

    size_t pos = 0;
    for (uint64_t idx = 0; idx < entries; ++idx) {
        const std::string where = "entry " + std::to_string(idx);
        if (pos + 46 > cd.size()) { err = "truncated central directory at " + where; return false; }
        const uint8_t* h = &cd[pos];
        if (rd32(h) != kSigCentral) {
            err = "central directory " + where + " has no PK\\x01\\x02 signature";
            return false;
        }
        const uint16_t flags = rd16(h + 8);
        const uint16_t method = rd16(h + 10);
        const uint16_t dtime = rd16(h + 12);
        const uint16_t ddate = rd16(h + 14);
        const uint32_t crc = rd32(h + 16);
        uint64_t comp = rd32(h + 20);
        uint64_t uncomp = rd32(h + 24);
        const uint16_t name_len = rd16(h + 28);
        const uint16_t extra_len = rd16(h + 30);
        const uint16_t comment_len2 = rd16(h + 32);
        uint32_t disk_start = rd16(h + 34);
        const uint32_t attr = rd32(h + 38);
        uint64_t local = rd32(h + 42);

        const uint64_t rec = 46ull + name_len + extra_len + comment_len2;
        if (rec > cd.size() - pos) { err = "truncated central directory at " + where; return false; }
        const std::string raw((const char*)h + 46, name_len);
        const uint8_t* extra = h + 46 + name_len;

        (void)read_zip64_extra(extra, extra_len, uncomp, comp, local, disk_start);
        if (uncomp == 0xFFFFFFFFu || comp == 0xFFFFFFFFu || local == 0xFFFFFFFFu) {
            skip(raw, "64-bit size or offset without a usable ZIP64 extra field");
            pos += (size_t)rec;
            continue;
        }

        std::string name, why;
        if (!decode_name(raw, (flags & 0x0800) != 0, name, why) ||
            !normalise_name(name, name, why)) {
            skip(raw, why);
            pos += (size_t)rec;
            continue;
        }

        ZipEntry ze;
        ze.name = name;
        ze.flags = flags;
        ze.method = method;
        ze.dos_time = dtime;
        ze.dos_date = ddate;
        ze.crc32 = crc;
        ze.external_attr = attr;
        ze.compressed = comp;
        ze.size = uncomp;
        ze.local_offset = local;
        ze.utf8_name = (flags & 0x0800) != 0;
        ze.encrypted = (flags & 0x0001) != 0 || (flags & 0x0040) != 0;
        ze.supported = !ze.encrypted && (method == 0 || method == 8);
        ze.is_dir = (!raw.empty() && (raw.back() == '/' || raw.back() == '\\')) ||
                    ((((attr & 0x10u) != 0) || ((attr >> 16) & 0xF000u) == 0x4000u) && uncomp == 0);
        Civil civ;
        if (dos_to_civil(ddate, dtime, civ)) {
            ze.mtime = days_from_civil(civ.y, civ.mo, civ.d) * 86400 +
                       (int64_t)civ.h * 3600 + (int64_t)civ.mi * 60 + civ.s;
        }

        // ---- junk defences. A record that merely declares a size this build
        // will not materialise is still listed: the cap belongs to the read, not
        // to the listing, so one huge file does not hide the whole archive.
        if (method == 0 && !ze.is_dir && comp != uncomp) {
            skip(raw, "stored entry whose compressed and uncompressed sizes differ");
            pos += (size_t)rec;
            continue;
        }
        if (uncomp > lim.ratio_floor) {
            if (comp == 0) {
                err = "entry \"" + name + "\" declares " + std::to_string(uncomp) +
                      " bytes from an empty compressed stream: refused as a zip bomb";
                return false;
            }
            if (uncomp / comp > lim.max_ratio) {
                err = "entry \"" + name + "\" expands " + std::to_string(uncomp / comp) +
                      ":1 (" + std::to_string(uncomp) + " bytes from " + std::to_string(comp) +
                      "): refused as a zip bomb";
                return false;
            }
        }
        if (uncomp > lim.max_total_size - ar.total_size) {
            err = "archive expands past the " + std::to_string(lim.max_total_size) +
                  "-byte total cap: refused as a zip bomb";
            return false;
        }

        ar.total_size += uncomp;
        ar.total_compressed += comp;
        ar.entries.push_back(std::move(ze));
        pos += (size_t)rec;
    }

    ar.records = entries;
    return true;
}

bool read_entry_from(const ByteSource& src, const ZipEntry& e, std::string& out,
                     std::string& err, uint64_t max_bytes, const ZipLimits& lim) {
    out.clear();
    std::string key, why;
    if (!normalise_name(e.name, key, why)) {
        err = "entry name is not usable: " + why;
        return false;
    }
    if (e.is_dir) { err = "entry is a directory"; return false; }
    if (e.encrypted) {
        err = "entry is encrypted; Volundex reads archives but does not decrypt them";
        return false;
    }
    if (!e.supported) {
        err = "entry uses " + zip_method_name(e.method) +
              "; Volundex decodes stored and deflate entries only";
        return false;
    }
    if (e.size > max_bytes) {
        err = "entry is " + std::to_string(e.size) + " bytes, above the " +
              std::to_string(max_bytes) + "-byte cap for one read";
        return false;
    }
    if (e.size > lim.max_entry_size) {
        err = "entry is " + std::to_string(e.size) + " bytes, above the " +
              std::to_string(lim.max_entry_size) + "-byte per-entry cap";
        return false;
    }
#if SIZE_MAX < UINT64_MAX
    if (e.size > (uint64_t)SIZE_MAX) { err = "entry is too large for this build"; return false; }
#endif

    // The compressed payload gets 12.5% over the output allowance: deflate never
    // expands that much, so a larger payload is either a lie in the header or an
    // archive we have no reason to materialise.
    const uint64_t comp_cap = max_bytes + max_bytes / 8 + 4096;
    if (e.compressed > comp_cap) {
        err = "entry \"" + e.name + "\" has a " + std::to_string(e.compressed) +
              "-byte compressed payload, above the " + std::to_string(comp_cap) +
              "-byte allowance for a " + std::to_string(max_bytes) + "-byte read";
        return false;
    }

    uint8_t lh[30];
    if (!src.read(e.local_offset, lh, sizeof lh, err)) {
        err = "entry \"" + e.name + "\": " + err;
        return false;
    }
    if (rd32(lh) != kSigLocal) {
        err = "entry \"" + e.name + "\" has no PK\\x03\\x04 local header";
        return false;
    }
    const uint64_t data = e.local_offset + 30 + rd16(lh + 26) + rd16(lh + 28);
    if (data > src.size() || e.compressed > src.size() - data) {
        err = "entry \"" + e.name + "\" runs past the end of the file (truncated archive)";
        return false;
    }

    if (e.method == 0) {
        if (e.compressed != e.size) {
            err = "stored entry \"" + e.name + "\" has mismatched sizes";
            return false;
        }
        out.resize((size_t)e.size);
        if (!out.empty() && !src.read(data, out.data(), out.size(), err)) {
            out.clear();
            err = "entry \"" + e.name + "\": " + err;
            return false;
        }
    } else {
        std::vector<uint8_t> comp((size_t)e.compressed);
        if (!comp.empty() && !src.read(data, comp.data(), comp.size(), err)) {
            err = "entry \"" + e.name + "\": " + err;
            return false;
        }
        if (!zip_inflate_raw(comp.data(), comp.size(), out, e.size, err)) {
            out.clear();
            err = "entry \"" + e.name + "\": " + err;
            return false;
        }
        if (out.size() != e.size) {
            out.clear();
            err = "entry \"" + e.name + "\" inflates to " + std::to_string(out.size()) +
                  " bytes but the directory declares " + std::to_string(e.size);
            return false;
        }
    }

    const uint32_t got = crc32_of(out);
    if (got != e.crc32) {
        out.clear();
        err = "entry \"" + e.name + "\" fails its CRC-32 check (directory " +
              hex32(e.crc32) + ", data " + hex32(got) + ")";
        return false;
    }
    return true;
}

} // namespace

// ------------------------------------------------------------------ public API
double ZipEntry::ratio() const {
    if (compressed == 0) return size == 0 ? 1.0 : 0.0;
    return (double)size / (double)compressed;
}

std::string ZipEntry::mtime_text() const {
    Civil c;
    if (!dos_to_civil(dos_date, dos_time, c)) return {};
    char b[40];
    snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d", c.y, c.mo, c.d, c.h, c.mi, c.s);
    return std::string(b);
}

std::string zip_method_name(uint16_t method) {
    switch (method) {
        case 0: return "stored";
        case 8: return "deflate";
        case 9: return "deflate64";
        case 12: return "bzip2";
        case 14: return "lzma";
        case 93: return "zstandard";
        case 95: return "xz";
        case 98: return "ppmd";
        case 99: return "aes";
        default: return "method " + std::to_string(method);
    }
}

std::string zip_display_name(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    char b[8];
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F) {
            snprintf(b, sizeof b, "%%%02X", c);
            out += b;
        } else {
            out.push_back((char)c);
        }
    }
    return out;
}

bool zip_open(const std::string& path, ZipArchive& out, std::string& err,
              const ZipLimits& lim) {
    out = ZipArchive();
    out.path = path;
    ByteSource src;
    if (!src.open_file(path, err)) return false;
    return parse_archive(src, lim, out, err);
}

const ZipEntry* zip_find(const ZipArchive& ar, const std::string& name) {
    std::string key, why;
    if (!normalise_name(name, key, why)) return nullptr;
    for (const auto& e : ar.entries)
        if (e.name == key) return &e;
    return nullptr;
}

bool zip_read_entry(const std::string& path, const ZipEntry& e, std::string& bytes,
                    std::string& err, uint64_t max_bytes, const ZipLimits& lim) {
    bytes.clear();
    ByteSource src;
    if (!src.open_file(path, err)) return false;
    return read_entry_from(src, e, bytes, err, max_bytes, lim);
}

bool zip_inflate_raw(const uint8_t* src, size_t src_len, std::string& out, uint64_t max_out,
                     std::string& err) {
    out.clear();
    if (src_len == 0) { err = "deflate stream is empty"; return false; }
    const uint64_t hint = std::min<uint64_t>(max_out, (uint64_t)src_len * 4 + 64);
    out.reserve((size_t)hint);
    return inflate_blocks(src, src_len, out, max_out, err);
}

// -------------------------------------------------------------------- selftest
namespace {

// A fixed-Huffman deflate encoder: enough to produce real streams (literals and
// short back-references) for the decoder tests, in about forty lines.
struct Deflater {
    std::vector<uint8_t> bytes;
    uint32_t bit = 0;
    int nbits = 0;

    void put(uint32_t v, int n) {   // low n bits, LSB-first
        for (int i = 0; i < n; ++i) {
            bit |= ((v >> i) & 1u) << nbits;
            if (++nbits == 8) { bytes.push_back((uint8_t)bit); bit = 0; nbits = 0; }
        }
    }
    void code(uint32_t c, int n) {  // Huffman code, most significant bit first
        for (int i = n - 1; i >= 0; --i) put((c >> i) & 1u, 1);
    }
    void literal(uint8_t b) {
        if (b <= 143) code(0x30u + b, 8);
        else code(0x190u + (uint32_t)(b - 144), 9);
    }
    void match(int len, int dist) {                     // 3..10 back, 1..4 back
        code((uint32_t)(257 + (len - 3) - 256), 7);     // length symbol, 7-bit code
        code((uint32_t)(dist - 1), 5);                  // fixed 5-bit distance code
    }
    void end_block() { code(0, 7); }                    // symbol 256
    void flush() { if (nbits) { bytes.push_back((uint8_t)bit); bit = 0; nbits = 0; } }
};

std::string deflate_fixed(const std::string& data) {
    Deflater d;
    d.put(1, 1);   // BFINAL
    d.put(1, 2);   // BTYPE = fixed Huffman
    for (unsigned char c : data) d.literal(c);
    d.end_block();
    d.flush();
    return std::string(d.bytes.begin(), d.bytes.end());
}

// Hand-assembled *dynamic* block: a literal tree with exactly two codes ('A' and
// end-of-block), code lengths written with repeat code 18, one unused distance
// code. This is what exercises the dynamic header, the code-length Huffman and
// the repeat codes, which is where decoder bugs live.
std::string deflate_dynamic_a() {
    Deflater d;
    d.put(1, 1);    // BFINAL
    d.put(2, 2);    // BTYPE = dynamic
    d.put(0, 5);    // HLIT  = 0  -> 257 literal/length codes
    d.put(0, 5);    // HDIST = 0  -> 1 distance code
    d.put(14, 4);   // HCLEN = 14 -> 18 code-length lengths
    static const int order[18] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1};
    for (int i = 0; i < 18; ++i) d.put((order[i] == 18 || order[i] == 1) ? 1u : 0u, 3);
    // Code-length code: symbol 1 -> code 0, symbol 18 -> code 1 (both 1 bit).
    auto zeros = [&](int count) { d.code(1, 1); d.put((uint32_t)(count - 11), 7); };
    auto one = [&]() { d.code(0, 1); };
    zeros(65);      // lengths  0.. 64 = 0
    one();          // length  65      = 1   ('A')
    zeros(138);     // lengths 66..203 = 0
    zeros(52);      // lengths 204..255= 0
    one();          // length 256      = 1   (end of block)
    one();          // the single distance code, never used
    d.code(0, 1);   // 'A'   = first length-1 code
    d.code(1, 1);   // EOB   = second length-1 code
    d.flush();
    return std::string(d.bytes.begin(), d.bytes.end());
}

struct BuiltEntry {
    std::string name;
    uint16_t method = 0;
    uint16_t flags = 0;
    uint32_t crc = 0;
    std::string payload;     // bytes written to the file for this entry
    uint64_t size = 0;       // declared uncompressed size
    uint16_t date = 0;
    uint16_t time = 0;
    uint32_t attr = 0;
    bool zip64_sizes = false;
    bool zip64_offset = false;
};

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

std::string zip64_extra(const std::vector<uint64_t>& vals) {
    std::string x;
    put16(x, 0x0001);
    put16(x, (uint16_t)(8 * vals.size()));
    for (uint64_t v : vals) put64(x, v);
    return x;
}

std::string build_zip(const std::vector<BuiltEntry>& in, bool zip64_eocd) {
    std::string out, cd;
    std::vector<uint64_t> offsets;
    for (const auto& e : in) {
        offsets.push_back(out.size());
        std::string lx;
        if (e.zip64_sizes) lx = zip64_extra({e.size, (uint64_t)e.payload.size()});
        put32(out, kSigLocal);
        put16(out, 45);
        put16(out, e.flags);
        put16(out, e.method);
        put16(out, e.time);
        put16(out, e.date);
        put32(out, e.crc);
        put32(out, e.zip64_sizes ? 0xFFFFFFFFu : (uint32_t)e.payload.size());
        put32(out, e.zip64_sizes ? 0xFFFFFFFFu : (uint32_t)e.size);
        put16(out, (uint16_t)e.name.size());
        put16(out, (uint16_t)lx.size());
        out += e.name;
        out += lx;
        out += e.payload;
    }
    for (size_t i = 0; i < in.size(); ++i) {
        const auto& e = in[i];
        std::vector<uint64_t> vals;
        if (e.zip64_sizes) {
            vals.push_back(e.size);
            vals.push_back((uint64_t)e.payload.size());
        }
        if (e.zip64_offset) vals.push_back(offsets[i]);
        const std::string x = vals.empty() ? std::string() : zip64_extra(vals);
        put32(cd, kSigCentral);
        put16(cd, 45);
        put16(cd, 45);
        put16(cd, e.flags);
        put16(cd, e.method);
        put16(cd, e.time);
        put16(cd, e.date);
        put32(cd, e.crc);
        put32(cd, e.zip64_sizes ? 0xFFFFFFFFu : (uint32_t)e.payload.size());
        put32(cd, e.zip64_sizes ? 0xFFFFFFFFu : (uint32_t)e.size);
        put16(cd, (uint16_t)e.name.size());
        put16(cd, (uint16_t)x.size());
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put32(cd, e.attr);
        put32(cd, e.zip64_offset ? 0xFFFFFFFFu : (uint32_t)offsets[i]);
        cd += e.name;
        cd += x;
    }
    const uint64_t cd_off = out.size();
    out += cd;
    if (zip64_eocd) {
        const uint64_t z64_off = out.size();
        put32(out, kSigZip64);
        put64(out, 44);
        put16(out, 45);
        put16(out, 45);
        put32(out, 0);
        put32(out, 0);
        put64(out, in.size());
        put64(out, in.size());
        put64(out, cd.size());
        put64(out, cd_off);
        put32(out, kSigLocator);
        put32(out, 0);
        put64(out, z64_off);
        put32(out, 1);
    }
    put32(out, kSigEocd);
    put16(out, 0);
    put16(out, 0);
    put16(out, zip64_eocd ? 0xFFFF : (uint16_t)in.size());
    put16(out, zip64_eocd ? 0xFFFF : (uint16_t)in.size());
    put32(out, zip64_eocd ? 0xFFFFFFFFu : (uint32_t)cd.size());
    put32(out, zip64_eocd ? 0xFFFFFFFFu : (uint32_t)cd_off);
    put16(out, 0);
    return out;
}

bool parse_buffer(const std::string& buf, const ZipLimits& lim, ZipArchive& ar,
                  std::string& err) {
    ByteSource src;
    src.open_mem(buf.data(), buf.size());
    ar = ZipArchive();
    return parse_archive(src, lim, ar, err);
}

bool read_buffer_entry(const std::string& buf, const ZipEntry& e, std::string& out,
                       std::string& err, uint64_t cap, const ZipLimits& lim) {
    ByteSource src;
    src.open_mem(buf.data(), buf.size());
    return read_entry_from(src, e, out, err, cap, lim);
}

} // namespace

bool zip_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // ---- CRC-32: the standard check vector.
    check("zip/crc32-vector",
          crc32_of((const uint8_t*)"123456789", 9) == 0xCBF43926u,
          hex32(crc32_of((const uint8_t*)"123456789", 9)));

    // ---- inflate: a stored block.
    {
        std::string s;
        s.push_back((char)0x01);                     // BFINAL=1, BTYPE=00
        const uint16_t len = 5;
        const uint16_t nlen = (uint16_t)~len;
        s.push_back((char)(len & 0xFF));
        s.push_back((char)(len >> 8));
        s.push_back((char)(nlen & 0xFF));
        s.push_back((char)(nlen >> 8));
        s += "abab!";
        std::string out, err;
        const bool ok = zip_inflate_raw((const uint8_t*)s.data(), s.size(), out, 64, err);
        check("zip/inflate-stored", ok && out == "abab!", err);
    }

    // ---- inflate: fixed Huffman literals plus an overlapping back-reference.
    {
        Deflater d;
        d.put(1, 1);
        d.put(1, 2);
        d.literal('a');
        d.literal('b');
        d.match(3, 2);                                // copies "aba"
        d.end_block();
        d.flush();
        std::string out, err;
        const bool ok = zip_inflate_raw(d.bytes.data(), d.bytes.size(), out, 64, err);
        check("zip/inflate-fixed-match", ok && out == "ababa", ok ? out : err);
    }

    // ---- inflate: a hand-built dynamic block.
    {
        const std::string s = deflate_dynamic_a();
        std::string out, err;
        const bool ok = zip_inflate_raw((const uint8_t*)s.data(), s.size(), out, 64, err);
        check("zip/inflate-dynamic", ok && out == "A", ok ? out : err);
    }

    // ---- inflate: a truncated stream must fail, not read past its buffer.
    {
        const std::string full = deflate_fixed("truncate me please");
        const std::string cut = full.substr(0, full.size() / 2);
        std::string out, err;
        check("zip/inflate-truncated",
              !zip_inflate_raw((const uint8_t*)cut.data(), cut.size(), out, 1024, err) &&
                  !err.empty(),
              err);
    }

    // ---- inflate: the output cap is enforced before anything is written.
    {
        const std::string s = deflate_fixed(std::string(100, 'x'));
        std::string out, err;
        const bool ok = zip_inflate_raw((const uint8_t*)s.data(), s.size(), out, 10, err);
        check("zip/inflate-overrun-guard", !ok && err.find("exceeds") != std::string::npos, err);
    }

    // ---- central directory: stored + deflated entries in one archive.
    const std::string payload = "hello, volundex";
    const std::string deflated = deflate_fixed(payload);
    std::string zip;
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "hello.txt";
        a.payload = payload;
        a.size = payload.size();
        a.crc = crc32_of(payload);
        a.date = 0x5A21;                              // 2025-01-01
        es.push_back(a);
        BuiltEntry b;
        b.name = "dir/nested.txt";
        b.method = 8;
        b.flags = 0x0800;                             // UTF-8 name flag
        b.payload = deflated;
        b.size = payload.size();
        b.crc = a.crc;
        es.push_back(b);
        zip = build_zip(es, false);

        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(zip, ZipLimits(), ar, err);
        const bool fields = ok && ar.entries.size() == 2 &&
                            ar.entries[0].name == "hello.txt" &&
                            ar.entries[0].size == payload.size() &&
                            ar.entries[0].compressed == payload.size() &&
                            ar.entries[0].crc32 == a.crc &&
                            ar.entries[0].method == 0 && ar.entries[0].supported &&
                            !ar.entries[0].is_dir && !ar.entries[0].encrypted &&
                            ar.entries[0].mtime_text() == "2025-01-01T00:00:00" &&
                            ar.entries[0].mtime == 1735689600;
        check("zip/parse-stored", fields, err);

        std::string got, rerr;
        const bool rok = read_buffer_entry(zip, ar.entries[0], got, rerr, 4096, ZipLimits());
        check("zip/read-stored", rok && got == payload, rok ? got : rerr);

        got.clear();
        const bool dok = ok && ar.entries.size() == 2 &&
                         read_buffer_entry(zip, ar.entries[1], got, rerr, 4096, ZipLimits());
        check("zip/read-deflate", dok && got == payload, dok ? got : rerr);

        // A stored entry has no compression to hide corruption in, so its CRC
        // is the only integrity signal. The QA pass listed "stored entries skip
        // CRC validation" as an unverified minor; the reader does check it, and
        // this pins that so it cannot regress.
        {
            BuiltEntry bad = es[0];
            bad.crc = a.crc ^ 1u;
            const std::string zb = build_zip({bad}, false);
            ZipArchive arb;
            std::string berr, bout;
            const bool parsed_bad = parse_buffer(zb, ZipLimits(), arb, berr);
            const bool rejected = parsed_bad && !arb.entries.empty() &&
                                  !read_buffer_entry(zb, arb.entries[0], bout, berr, 4096, ZipLimits()) &&
                                  berr.find("fails its CRC-32 check") != std::string::npos;
            check("zip/read-stored-bad-crc", rejected, berr);
        }

        const ZipEntry* found = zip_find(ar, "dir\\nested.txt");
        check("zip/find-normalises", found && found->name == "dir/nested.txt");
        check("zip/find-missing", zip_find(ar, "nope.txt") == nullptr &&
                                      zip_find(ar, "../hello.txt") == nullptr);
        check("zip/method-names",
              zip_method_name(0) == "stored" && zip_method_name(8) == "deflate" &&
                  zip_method_name(12) == "bzip2");
    }

    // ---- a bad CRC is refused and the bytes are not handed back.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "corrupt.txt";
        a.payload = payload;
        a.size = payload.size();
        a.crc = crc32_of(payload) ^ 1u;
        es.push_back(a);
        const std::string z = build_zip(es, false);
        ZipArchive ar;
        std::string err;
        std::string out;
        const bool parsed = parse_buffer(z, ZipLimits(), ar, err);
        const bool refused = parsed && !read_buffer_entry(z, ar.entries[0], out, err, 4096, ZipLimits());
        check("zip/read-bad-crc", refused && out.empty() &&
                                      err.find("CRC") != std::string::npos,
              err);
    }

    // ---- ZIP64: saturated 16/32-bit fields, ZIP64 extras for sizes and offset.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "big64.bin";
        a.payload = payload;
        a.size = payload.size();
        a.crc = crc32_of(payload);
        a.zip64_sizes = true;
        a.zip64_offset = true;
        es.push_back(a);
        const std::string z = build_zip(es, true);
        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(z, ZipLimits(), ar, err);
        std::string out;
        const bool rok = ok && read_buffer_entry(z, ar.entries[0], out, err, 4096, ZipLimits());
        check("zip/parse-zip64",
              ok && ar.zip64 && ar.entries.size() == 1 &&
                  ar.entries[0].size == payload.size() &&
                  ar.entries[0].compressed == payload.size() &&
                  ar.entries[0].local_offset == 0 && rok && out == payload,
              err);
    }

    // ---- a truncated central directory, two ways.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "x.txt";
        a.payload = "x";
        a.size = 1;
        a.crc = crc32_of("x");
        es.push_back(a);
        std::string z = build_zip(es, false);

        // (1) an entry record whose name length points past the directory
        std::string cut = z;
        size_t at = cut.find("PK\x01\x02", 0);
        if (at != std::string::npos && at + 30 <= cut.size()) cut[at + 28] = (char)0xFF;
        ZipArchive ar;
        std::string err;
        const bool bad = !parse_buffer(cut, ZipLimits(), ar, err) &&
                         err.find("truncated central directory") != std::string::npos;
        check("zip/parse-truncated-cd", bad, err);

        // (2) an end record that claims more directory bytes than it has
        std::string shrt = z;
        const size_t eocd = shrt.rfind("PK\x05\x06", std::string::npos);
        if (eocd != std::string::npos && eocd + 22 <= shrt.size()) {
            const uint32_t size = (uint32_t)(shrt[eocd + 12] & 0xFF) |
                                  ((uint32_t)(shrt[eocd + 13] & 0xFF) << 8);
            const uint32_t shrunk = size > 10 ? size - 10 : 0;
            shrt[eocd + 12] = (char)(shrunk & 0xFF);
            shrt[eocd + 13] = (char)((shrunk >> 8) & 0xFF);
            shrt[eocd + 14] = 0;
            shrt[eocd + 15] = 0;
        }
        err.clear();
        const bool bad2 = !parse_buffer(shrt, ZipLimits(), ar, err) &&
                          err.find("truncated") != std::string::npos;
        check("zip/parse-truncated-count", bad2, err);
    }

    // ---- no end record at all.
    {
        const std::string junk(128, 'Z');
        ZipArchive ar;
        std::string err;
        check("zip/parse-no-eocd",
              !parse_buffer(junk, ZipLimits(), ar, err) &&
                  err.find("end-of-central-directory") != std::string::npos,
              err);
    }

    // ---- an archive with no entries is valid.
    {
        ZipArchive ar;
        std::string err;
        check("zip/parse-empty", parse_buffer(build_zip({}, false), ZipLimits(), ar, err) &&
                                      ar.entries.empty() && ar.records == 0,
              err);
    }

    // ---- zip-bomb guards: absurd ratio, per-entry size, total expansion.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry bomb;
        bomb.name = "bomb.bin";
        bomb.method = 8;
        bomb.size = 64ull << 20;                      // declares 64 MiB
        bomb.payload = std::string(64, '\0');         // from 64 bytes
        bomb.crc = 0;
        es.push_back(bomb);
        ZipArchive ar;
        std::string err;
        check("zip/bomb-ratio",
              !parse_buffer(build_zip(es, false), ZipLimits(), ar, err) &&
                  err.find("zip bomb") != std::string::npos,
              err);
    }
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "wide.bin";
        a.payload = std::string(200, 'w');
        a.size = a.payload.size();
        a.crc = crc32_of(a.payload);
        es.push_back(a);
        ZipLimits lim;
        lim.max_entry_size = 10;
        ZipArchive ar;
        std::string err;
        const std::string z = build_zip(es, false);
        // The listing is not size-bound (one huge file must not hide the whole
        // archive); the cap belongs to the read, before it allocates.
        const bool listed = parse_buffer(z, lim, ar, err);
        std::string out, rerr;
        const bool refused = listed &&
                             !read_buffer_entry(z, ar.entries[0], out, rerr, 4096, lim) &&
                             rerr.find("per-entry cap") != std::string::npos;
        check("zip/read-entry-cap", listed && refused, rerr);

        ZipLimits tight;
        tight.max_total_size = 100;
        err.clear();
        check("zip/bomb-total",
              !parse_buffer(z, tight, ar, err) && err.find("total cap") != std::string::npos,
              err);

        // ...and the same archive is accepted under the default limits.
        err.clear();
        check("zip/bomb-total-default-ok", parse_buffer(z, ZipLimits(), ar, err) &&
                                               ar.entries.size() == 1,
              err);
    }

    // ---- a name that climbs out of the archive is dropped, not exposed.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "../evil.txt";
        a.payload = "boom";
        a.size = 4;
        a.crc = crc32_of("boom");
        es.push_back(a);
        BuiltEntry b;
        b.name = "good.txt";
        b.payload = "ok";
        b.size = 2;
        b.crc = crc32_of("ok");
        es.push_back(b);
        const std::string z = build_zip(es, false);
        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(z, ZipLimits(), ar, err);
        check("zip/traversal-skipped",
              ok && ar.entries.size() == 1 && ar.entries[0].name == "good.txt" &&
                  ar.skipped_total == 1 && !ar.skipped.empty() &&
                  ar.skipped[0].reason.find("..") != std::string::npos &&
                  zip_find(ar, "../evil.txt") == nullptr,
              ok ? ar.skipped[0].reason : err);
    }

    // ---- UTF-8 names honour the flag; CP437 names without it are converted.
    {
        const std::string utf8_name = "caf\xC3\xA9/\xE2\x82\xAC.txt";
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = utf8_name;
        a.flags = 0x0800;
        a.payload = "1";
        a.size = 1;
        a.crc = crc32_of("1");
        es.push_back(a);
        BuiltEntry b;
        b.name = "caf\x82.txt";                       // CP437 'é'
        b.payload = "2";
        b.size = 1;
        b.crc = crc32_of("2");
        es.push_back(b);
        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(build_zip(es, false), ZipLimits(), ar, err);
        check("zip/name-utf8-flag",
              ok && ar.entries.size() == 2 && ar.entries[0].name == utf8_name &&
                  ar.entries[0].utf8_name,
              ok ? ar.entries[0].name : err);
        check("zip/name-cp437", ok && ar.entries.size() == 2 &&
                                    ar.entries[1].name == "caf\xC3\xA9.txt" &&
                                    !ar.entries[1].utf8_name,
              ok ? ar.entries[1].name : err);
    }

    // ---- methods we list but cannot decode, and encrypted records.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "notes.bz2";
        a.method = 12;
        a.payload = "xxxx";
        a.size = 4;
        a.crc = 0;
        es.push_back(a);
        BuiltEntry b;
        b.name = "secret.txt";
        b.flags = 0x0001;
        b.payload = "shh";
        b.size = 3;
        b.crc = crc32_of("shh");
        es.push_back(b);
        const std::string z = build_zip(es, false);
        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(z, ZipLimits(), ar, err);
        check("zip/unsupported-method",
              ok && ar.entries.size() == 2 && !ar.entries[0].supported &&
                  ar.entries[0].method == 12,
              ok ? zip_method_name(ar.entries[0].method) : err);
        std::string out, rerr;
        const bool refused = ok && !read_buffer_entry(z, ar.entries[0], out, rerr, 4096, ZipLimits()) &&
                             rerr.find("bzip2") != std::string::npos;
        check("zip/read-unsupported", refused, rerr);

        check("zip/encrypted-flag", ok && ar.entries[1].encrypted && !ar.entries[1].supported);
        rerr.clear();
        const bool enc = ok && !read_buffer_entry(z, ar.entries[1], out, rerr, 4096, ZipLimits()) &&
                         rerr.find("encrypted") != std::string::npos;
        check("zip/read-encrypted", enc, rerr);
    }

    // ---- invalid DOS timestamps degrade to "unknown", not to a wild date.
    {
        std::vector<BuiltEntry> es;
        BuiltEntry a;
        a.name = "undated.txt";
        a.payload = "d";
        a.size = 1;
        a.crc = crc32_of("d");
        a.date = 0;                                   // month 0: invalid
        es.push_back(a);
        ZipArchive ar;
        std::string err;
        const bool ok = parse_buffer(build_zip(es, false), ZipLimits(), ar, err);
        check("zip/dos-time-invalid",
              ok && ar.entries[0].mtime == 0 && ar.entries[0].mtime_text().empty(),
              ok ? ar.entries[0].mtime_text() : err);
    }

    // ---- display form of a stored name (pentest F-2): control bytes escape
    // as %XX so a NUL cannot truncate a C-string render and LF/CR/TAB cannot
    // break the line; two names that differ only after a NUL stay distinct.
    {
        const std::string raw = std::string("nul\0byte\nline\ttab", 17);
        const std::string shown = zip_display_name(raw);
        check("zip/name-display",
              shown == "nul%00byte%0Aline%09tab", shown);
        check("zip/name-display-distinct",
              zip_display_name(std::string("a\0one", 5)) !=
                  zip_display_name(std::string("a\0two", 5)));
        // A refused record's stored name is kept whole (length-carrying), so
        // the tally can name what it refused.
        check("zip/name-display-length",
              zip_display_name(std::string(300, 'x')).size() == 300);
    }

    return all;
}

} // namespace volundex
