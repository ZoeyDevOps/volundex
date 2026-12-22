// Volundex - streaming ZIP writer + paths-list reader (TreeSize parity rows 196/197)
// SPDX-License-Identifier: Apache-2.0
//
// The writer emits the three zip structures by hand - local file headers as
// entries are added, the central directory and the end-of-central-directory
// record at finish - with every entry STORED. Deflate stays out until the
// writer needs it: the reader in zip.cpp already inflates, and a stored entry
// is still a valid archive for every consumer, including Python's zipfile.
//
// CRC-32 is snapshot.cpp's snapshot_crc32() - the same reflected 0xEDB88320
// polynomial the reader verifies against, so there is exactly one CRC in the
// tree (crc32_of in zip.cpp computes the identical function but sits in an
// anonymous namespace, i.e. internal linkage, and cannot be declared from
// another translation unit). snapshot_crc32 is one-shot, so a streamed file's
// checksum is stitched chunk to chunk with the CRC algebra:
//
//     crc(m1 || m2) = A^(8 * |m2|) . crc(m1)  xor  crc(m2)
//
// where A is the zero-bit operator of the reflected CRC (bit 0 -> 0xEDB88320,
// bit n -> bit n-1), applied as GF(2) matrix powers - the algorithm behind
// zlib's crc32_combine. The selftest proves the stitching against a one-shot
// CRC of the same bytes, so a mistake here cannot ship silently.
//
// ZIP64 is refused, never emulated: past 4 GiB of archive, past 65,535 entries
// or past a 4 GiB entry the caller gets a clear error and no half-written file.
#include "zipwrite.h"

#include "common.h"
#include "snapshot.h"
#include "zip.h"      // zip_open / zip_read_entry: the round-trip in the selftest

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace volundex {
namespace {

// ------------------------------------------------------------------ constants
constexpr uint32_t kSigLocal  = 0x04034b50;  // PK\x03\x04
constexpr uint32_t kSigCentral = 0x02014b50; // PK\x01\x02
constexpr uint32_t kSigEocd   = 0x06054b50;  // PK\x05\x06
constexpr uint32_t kSigData   = 0x08074b50;  // PK\x07\x08 data-descriptor sentinel

constexpr uint64_t kMaxEntries = 65535;       // EOCD's 16-bit count field
constexpr uint64_t kMaxOffset  = 0xFFFFFFFFull; // EOCD's 32-bit offset field
constexpr size_t   kMaxName    = 4096;        // bytes of a usable entry name
constexpr size_t   kChunk      = 1u << 20;    // streamed file reads
constexpr size_t   kFlush      = 1u << 20;    // buffered archive writes

void put16(std::string& s, uint32_t v) {
    s.push_back((char)(v & 0xFFu));
    s.push_back((char)((v >> 8) & 0xFFu));
}
void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFFu));
}

std::string win_err(const char* what, const std::string& path) {
    return std::string(what) + ": " + path +
           " (Windows error " + std::to_string((unsigned long)GetLastError()) + ")";
}

bool flush_pending(ZipWrite& zw);

// ------------------------------------------------------------------ CRC stitch
// A 32x32 GF(2) matrix as 32 rows, row i the image of basis vector e_i.
uint32_t gf2_apply(const uint32_t op[32], uint32_t v) {
    uint32_t s = 0;
    for (int i = 0; i < 32; ++i)
        if ((v >> i) & 1u) s ^= op[i];
    return s;
}
void gf2_mul(uint32_t out[32], const uint32_t a[32], const uint32_t b[32]) {
    for (int i = 0; i < 32; ++i) out[i] = gf2_apply(a, b[i]);
}

uint32_t crc32_combine(uint32_t crc1, uint32_t crc2, uint64_t len2) {
    if (len2 == 0) return crc1;
    // A, the one-zero-bit operator, then A^8 (one zero byte) by squaring.
    uint32_t odd[32], base[32], op[32], tmp[32];
    odd[0] = 0xEDB88320u;
    for (int i = 1; i < 32; ++i) odd[i] = 1u << (i - 1);
    gf2_mul(base, odd, odd);   // A^2
    gf2_mul(odd, base, base);  // A^4
    gf2_mul(base, odd, odd);   // A^8
    // (A^8)^len2 by binary exponentiation, into the identity.
    for (int i = 0; i < 32; ++i) op[i] = 1u << i;
    uint64_t e = len2;
    while (e) {
        if (e & 1u) { gf2_mul(tmp, op, base); memcpy(op, tmp, sizeof op); }
        e >>= 1;
        if (e == 0) break;
        gf2_mul(tmp, base, base);
        memcpy(base, tmp, sizeof base);
    }
    return gf2_apply(op, crc1) ^ crc2;
}

// -------------------------------------------------------------------- plumbing
bool append(ZipWrite& zw, const char* p, size_t n) {
    if (zw.failed) return false;
    if (zw.handle) {
        zw.pending.append(p, n);
        zw.bytes += n;
        if (zw.pending.size() >= kFlush) return flush_pending(zw);
        return true;
    }
    zw.mem.append(p, n);
    zw.bytes += n;
    return true;
}

bool flush_pending(ZipWrite& zw) {
    if (zw.pending.empty()) return true;
    const char* p = zw.pending.data();
    size_t left = zw.pending.size();
    while (left > 0) {
        const DWORD want = (DWORD)std::min<size_t>(left, kChunk);
        DWORD got = 0;
        if (!WriteFile((HANDLE)zw.handle, p, want, &got, nullptr) || got != want) {
            zw.failed = true;
            zw.why = "write failed (Windows error " +
                     std::to_string((unsigned long)GetLastError()) + ")";
            return false;
        }
        p += got;
        left -= got;
    }
    zw.pending.clear();
    return true;
}

// The two names one entry spends: a local header (30 + name) plus its central
// record (46 + name), the streamed entry's data descriptor and the EOCD.
constexpr uint64_t kEntryFrame = 30 + 46 + 22 + 16;

// ZIP64 refusal policy, evaluated before anything is written for the entry.
// Returns true (and fills `err`) when the entry cannot be represented.
bool refuse_zip64(ZipWrite& zw, uint64_t payload, const std::string& name,
                  std::string& err) {
    if (zw.recs.size() >= kMaxEntries) {
        err = "ZIP64 needed: the archive already holds " +
              std::to_string(kMaxEntries) + " entries and \"" + name +
              "\" would be one more; volundex's writer refuses ZIP64 - start a new archive";
        return true;
    }
    if (payload >= kMaxOffset) {
        err = "ZIP64 needed: \"" + name + "\" is " + std::to_string(payload) +
              " bytes, past the 4 GiB a zip entry can declare; "
              "volundex's writer refuses ZIP64";
        return true;
    }
    const uint64_t frame = kEntryFrame + 2 * name.size() + payload;
    if (zw.bytes + frame > kMaxOffset) {
        err = "ZIP64 needed: adding \"" + name + "\" would pass the 4 GiB zip limit; "
              "volundex's writer refuses ZIP64 - split the archive";
        return true;
    }
    return false;
}

bool valid_archive_name(const std::string& name, std::string& err) {
    if (name.empty()) { err = "archive entry name is empty"; return false; }
    if (name.size() > kMaxName) {
        err = "archive entry name is over " + std::to_string(kMaxName) + " bytes";
        return false;
    }
    for (const unsigned char c : name) {
        if (c < 0x20u) {
            err = "archive entry name contains a control character";
            return false;
        }
        if (c == '\\') {
            err = "archive entry name uses '\\'; write '/' separators";
            return false;
        }
        if (c == ':') {
            err = "archive entry name contains ':'; write a relative archive path";
            return false;
        }
    }
    if (name[0] == '/') {
        err = "archive entry name is absolute; write a relative archive path";
        return false;
    }
    if (name.back() == '/') {
        err = "archive entry name ends in '/'; the writer stores files, not directories";
        return false;
    }
    // ".." as a whole component would let a name escape its own archive.
    size_t start = 0;
    while (start <= name.size()) {
        size_t end = name.find('/', start);
        if (end == std::string::npos) end = name.size();
        if (end - start == 2 && name.compare(start, 2, "..") == 0) {
            err = "archive entry name contains a \"..\" component";
            return false;
        }
        if (end == name.size()) break;
        start = end + 1;
    }
    return true;
}

void dos_now(uint16_t& t, uint16_t& d) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    if (st.wYear < 1980 || st.wYear > 2107) { t = 0; d = 0; return; }
    d = (uint16_t)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
    t = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond >> 1));
}

void close_handle(ZipWrite& zw) {
    if (zw.handle != nullptr) {
        CloseHandle((HANDLE)zw.handle);
        zw.handle = nullptr;
    }
}

// UTF-16 (LE or BE) body, BOM already stripped, back to UTF-8.
bool utf16_body_to_utf8(const std::string& bytes, bool big_endian,
                        std::string& out, std::string& err) {
    if (bytes.size() % 2 != 0) {
        err = "path list ends in a truncated UTF-16 character";
        return false;
    }
    std::wstring w;
    w.reserve(bytes.size() / 2);
    for (size_t i = 0; i < bytes.size(); i += 2) {
        const unsigned a = (unsigned char)bytes[i];
        const unsigned b = (unsigned char)bytes[i + 1];
        w.push_back((wchar_t)(big_endian ? ((a << 8) | b) : (a | (b << 8))));
    }
    out = wide_to_utf8(w);
    if (out.empty() && !w.empty()) {
        err = "path list is not valid UTF-16 text";
        return false;
    }
    return true;
}

} // namespace

// --------------------------------------------------------------------- create

bool zip_write_create(const std::string& path, ZipWrite& zw, std::string& err) {
    zw = ZipWrite{};
    const std::wstring w = utf8_to_wide(path);
    if (w.empty()) {
        err = "archive path is empty or not valid UTF-8";
        return false;
    }
    HANDLE h = CreateFileW(w.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = win_err("cannot create archive", path);
        return false;
    }
    zw.handle = (void*)h;
    zw.path = path;
    return true;
}

bool zip_write_create_mem(ZipWrite& zw, std::string& err) {
    (void)err;
    zw = ZipWrite{};
    return true;
}

// -------------------------------------------------------------------- entries

bool zip_add_bytes(ZipWrite& zw, const std::string& data,
                   const std::string& archive_name, std::string& err) {
    if (zw.closed) { err = "the archive is already finished"; return false; }
    if (zw.failed) { err = zw.why; return false; }
    if (!valid_archive_name(archive_name, err)) return false;
    if (refuse_zip64(zw, data.size(), archive_name, err)) return false;

    uint16_t t = 0, d = 0;
    dos_now(t, d);
    const uint32_t crc = snapshot_crc32(data.data(), data.size());

    std::string head;
    put32(head, kSigLocal);
    put16(head, 20);              // version needed
    put16(head, 0x0800);          // flags: UTF-8 name
    put16(head, 0);               // method: stored
    put16(head, t);
    put16(head, d);
    put32(head, crc);
    put32(head, (uint32_t)data.size());
    put32(head, (uint32_t)data.size());
    put16(head, (uint32_t)archive_name.size());
    put16(head, 0);               // extra field length
    head += archive_name;

    const uint64_t local_off = zw.bytes;
    if (!append(zw, head.data(), head.size()) ||
        (!data.empty() && !append(zw, data.data(), data.size()))) {
        err = zw.why;
        return false;
    }

    ZipWrite::Rec r;
    r.name = archive_name;
    r.crc = crc;
    r.size = r.csize = data.size();
    r.local_off = local_off;
    r.dos_time = t;
    r.dos_date = d;
    zw.recs.push_back(std::move(r));
    return true;
}

bool zip_add_file(ZipWrite& zw, const std::string& disk_path,
                  const std::string& archive_name, std::string& err) {
    if (zw.closed) { err = "the archive is already finished"; return false; }
    if (zw.failed) { err = zw.why; return false; }
    if (!valid_archive_name(archive_name, err)) return false;

    const std::wstring wpath = scanned_file(disk_path);
    if (wpath.empty()) {
        err = "disk path is empty or not valid UTF-8: " + disk_path;
        return false;
    }
    HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = win_err("cannot open file to archive", disk_path);
        return false;
    }
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0) {
        CloseHandle(h);
        err = "cannot size file to archive: " + disk_path;
        return false;
    }
    const uint64_t fsize = (uint64_t)sz.QuadPart;
    if (refuse_zip64(zw, fsize, archive_name, err)) {
        CloseHandle(h);
        return false;
    }

    // The entry keeps the file's own last-write time (local wall clock, as the
    // DOS fields always are), falling back to now when Windows will not say.
    uint16_t t = 0, d = 0;
    FILETIME ft{};
    if (GetFileTime(h, nullptr, nullptr, &ft)) {
        FILETIME loc{};
        SYSTEMTIME st{};
        if (FileTimeToLocalFileTime(&ft, &loc) && FileTimeToSystemTime(&loc, &st) &&
            st.wYear >= 1980 && st.wYear <= 2107) {
            d = (uint16_t)(((st.wYear - 1980) << 9) | (st.wMonth << 5) | st.wDay);
            t = (uint16_t)((st.wHour << 11) | (st.wMinute << 5) | (st.wSecond >> 1));
        }
    }
    if (d == 0) dos_now(t, d);

    // Streaming: the payload is read after the header is written, so the
    // header carries zeros with the data-descriptor flag set (bit 3) and the
    // real CRC/sizes follow the payload in a descriptor. The central directory
    // at finish carries the authoritative values either way.
    std::string head;
    put32(head, kSigLocal);
    put16(head, 20);              // version needed
    put16(head, 0x0800 | 0x0008); // flags: UTF-8 name + data descriptor
    put16(head, 0);               // method: stored
    put16(head, t);
    put16(head, d);
    put32(head, 0);
    put32(head, 0);
    put32(head, 0);
    put16(head, (uint32_t)archive_name.size());
    put16(head, 0);
    head += archive_name;

    const uint64_t local_off = zw.bytes;
    if (!append(zw, head.data(), head.size())) {
        err = zw.why;
        CloseHandle(h);
        return false;
    }

    uint32_t crc = 0;
    uint64_t done = 0;
    bool first = true;
    std::vector<uint8_t> buf(kChunk);
    while (done < fsize) {
        const DWORD want = (DWORD)std::min<uint64_t>(kChunk, fsize - done);
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), want, &got, nullptr) || got == 0) {
            err = win_err("read failed while archiving", disk_path);
            CloseHandle(h);
            return false;
        }
        const uint32_t cc = snapshot_crc32(buf.data(), got);
        crc = first ? cc : crc32_combine(crc, cc, got);
        first = false;
        if (!append(zw, (const char*)buf.data(), got)) {
            err = zw.why;
            CloseHandle(h);
            return false;
        }
        done += got;
    }
    CloseHandle(h);

    std::string desc;
    put32(desc, kSigData);
    put32(desc, crc);
    put32(desc, (uint32_t)fsize);
    put32(desc, (uint32_t)fsize);
    if (!append(zw, desc.data(), desc.size())) {
        err = zw.why;
        return false;
    }

    ZipWrite::Rec r;
    r.name = archive_name;
    r.crc = crc;
    r.size = r.csize = fsize;
    r.local_off = local_off;
    r.dos_time = t;
    r.dos_date = d;
    r.flags = 0x0800 | 0x0008;
    zw.recs.push_back(std::move(r));
    return true;
}

// --------------------------------------------------------------------- finish

bool zip_write_finish(ZipWrite& zw, std::string& err) {
    if (zw.closed) { err = "the archive is already finished"; return false; }
    if (zw.failed || !flush_pending(zw)) {
        err = zw.failed ? zw.why : "write failed at finish";
        zip_write_abort(zw);
        return false;
    }

    std::string cd;
    cd.reserve(zw.recs.size() * (46 + 16));
    for (const ZipWrite::Rec& r : zw.recs) {
        put32(cd, kSigCentral);
        put16(cd, 20);                  // version made by: MS-DOS
        put16(cd, 20);                  // version needed
        put16(cd, r.flags);             // 0x0800, + bit 3 for streamed entries
        put16(cd, 0);                   // method: stored
        put16(cd, r.dos_time);
        put16(cd, r.dos_date);
        put32(cd, r.crc);
        put32(cd, (uint32_t)r.csize);
        put32(cd, (uint32_t)r.size);
        put16(cd, (uint32_t)r.name.size());
        put16(cd, 0);                   // extra field length
        put16(cd, 0);                   // comment length
        put16(cd, 0);                   // disk where the file starts
        put16(cd, 0);                   // internal attributes
        put32(cd, 0x20);                // external attributes: DOS archive bit
        put32(cd, (uint32_t)r.local_off);
        cd += r.name;
    }

    std::string tail;
    const uint64_t cd_off = zw.bytes;
    put32(tail, kSigEocd);
    put16(tail, 0);                     // disk number
    put16(tail, 0);                     // disk with the central directory
    put16(tail, (uint32_t)zw.recs.size());
    put16(tail, (uint32_t)zw.recs.size());
    put32(tail, (uint32_t)cd.size());
    put32(tail, (uint32_t)cd_off);
    put16(tail, 0);                     // comment length
    zw.entries = zw.recs.size();

    if (!append(zw, cd.data(), cd.size()) || !append(zw, tail.data(), tail.size()) ||
        !flush_pending(zw)) {
        err = zw.failed ? zw.why : "write failed at finish";
        zip_write_abort(zw);
        return false;
    }
    close_handle(zw);
    zw.closed = true;
    return true;
}

void zip_write_abort(ZipWrite& zw) {
    const bool disk = zw.handle != nullptr;
    const std::wstring w = utf8_to_wide(zw.path);
    close_handle(zw);
    if (disk && !w.empty()) DeleteFileW(w.c_str());
    zw.pending.clear();
    zw.mem.clear();
    zw.closed = true;
}

// ------------------------------------------------------------- paths list

std::string zip_source_entry_name(const std::string& root, const std::string& path) {
    auto norm = [](std::string s) {
        for (char& c : s) if (c == '\\') c = '/';
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    };
    std::string r = norm(root), p = norm(path);
    if (r == "(multi)") r.clear();   // virtual root is not part of the entry name
    std::string rel;
    if (!r.empty() && p.size() > r.size()) {
        bool pref = true;
        for (size_t i = 0; i < r.size(); ++i) {
            char a = r[i], b = p[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) { pref = false; break; }
        }
        if (pref && p[r.size()] == '/') rel = p.substr(r.size() + 1);
    }
    if (rel.empty()) {
        // Multi-root paths start with "(multi)/" or another absolute path; use
        // the path itself minus virtual-root/drive punctuation.
        rel = p;
        if (rel.rfind("(multi)/", 0) == 0) rel = rel.substr(8);
        for (char& c : rel) if (c == ':') c = '_';
        while (!rel.empty() && (rel[0] == '/' || rel[0] == '\\')) rel.erase(rel.begin());
    }
    if (rel.empty()) return {};
    // Sanitise components: reject traversal, dot segments, control bytes and
    // colon (not valid in a Windows extraction path), collapse duplicate '/'.
    std::string out = "files/";
    std::string comp;
    auto flush = [&]() -> bool {
        if (comp.empty() || comp == "." || comp == "..") return false;
        if (!out.empty() && out.back() != '/') out += '/';
        out += comp;
        comp.clear();
        return true;
    };
    for (char c : rel) {
        if (c == '/') {
            if (!flush()) return {};
        } else {
            if ((unsigned char)c < 0x20 || c == 0x7F || c == ':' || c == '|' ||
                c == '*' || c == '?' || c == '"' || c == '<' || c == '>')
                return {};
            comp += c;
        }
    }
    if (!comp.empty() && !flush()) return {};
    if (out.size() <= 6) return {};
    return out;
}

bool paths_list_read(const std::string& text, std::vector<std::string>& paths,
                     std::string& err) {
    paths.clear();
    std::string body = text;

    // BOM: UTF-16LE, UTF-16BE or UTF-8; anything else is read as UTF-8.
    if (body.size() >= 2 && (unsigned char)body[0] == 0xFF &&
        (unsigned char)body[1] == 0xFE) {
        if (!utf16_body_to_utf8(body.substr(2), false, body, err)) return false;
    } else if (body.size() >= 2 && (unsigned char)body[0] == 0xFE &&
               (unsigned char)body[1] == 0xFF) {
        if (!utf16_body_to_utf8(body.substr(2), true, body, err)) return false;
    } else if (body.size() >= 3 && memcmp(body.data(), "\xEF\xBB\xBF", 3) == 0) {
        body.erase(0, 3);
    }

    size_t line_no = 0;
    size_t pos = 0;
    while (pos < body.size()) {
        const size_t eol = body.find('\n', pos);
        const bool last = eol == std::string::npos;
        std::string line = body.substr(pos, (last ? body.size() : eol) - pos);
        pos = last ? body.size() : eol + 1;
        ++line_no;

        const size_t b = line.find_first_not_of(" \t\r");
        if (b == std::string::npos) continue;               // blank line
        const size_t e = line.find_last_not_of(" \t\r");
        line = line.substr(b, e - b + 1);
        if (line[0] == '#') continue;                       // whole-line comment

        if (line.size() >= 2 && line.front() == '"' && line.back() == '"')
            line = line.substr(1, line.size() - 2);
        if (line.empty()) {
            err = "line " + std::to_string(line_no) + ": empty path";
            return false;
        }

        const std::wstring w = utf8_to_wide(line);
        if (w.empty() ||
            GetFileAttributesW(w.c_str()) == INVALID_FILE_ATTRIBUTES) {
            err = "line " + std::to_string(line_no) +
                  ": path does not exist or is not valid UTF-8: " + line;
            return false;
        }
        paths.push_back(line);
    }
    return true;
}

// ------------------------------------------------------------------- selftest

namespace {

std::string scratch_dir() {
    const char* t = std::getenv("TMPDIR");
    if (t == nullptr || *t == '\0') t = std::getenv("TEMP");
    if (t == nullptr || *t == '\0') t = ".";
    return std::string(t);
}

std::string scratch_subdir() {
    char tag[48];
    snprintf(tag, sizeof tag, "volundex-zipwrite-%lu", (unsigned long)GetCurrentProcessId());
    return scratch_dir() + VOLUNDEX_SEP + tag;
}

void write_scratch_file(const std::string& path, const std::string& bytes) {
    HANDLE h = CreateFileW(utf8_to_wide(path).c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD got = 0;
    if (!bytes.empty()) WriteFile(h, bytes.data(), (DWORD)bytes.size(), &got, nullptr);
    CloseHandle(h);
}

bool file_exists(const std::string& path) {
    return !utf8_to_wide(path).empty() &&
           GetFileAttributesW(utf8_to_wide(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

uint32_t lcg(uint32_t& s) {
    s = s * 1103515245u + 12345u;
    return s;
}

std::string pseudo_bytes(size_t n, uint32_t seed) {
    std::string out;
    out.reserve(n);
    uint32_t s = seed;
    while (out.size() < n) {
        const uint32_t v = lcg(s);
        out.push_back((char)(v & 0xFFu));
        out.push_back((char)((v >> 8) & 0xFFu));
        out.push_back((char)((v >> 16) & 0xFFu));
        out.push_back((char)((v >> 24) & 0xFFu));
    }
    out.resize(n);
    return out;
}

std::string utf16_bytes(const std::string& utf8, bool big_endian) {
    const std::wstring w = utf8_to_wide(utf8);
    std::string out;
    out.reserve(w.size() * 2 + 2);
    out.push_back(big_endian ? '\xFE' : '\xFF');
    out.push_back(big_endian ? '\xFF' : '\xFE');
    for (const wchar_t c : w) {
        const unsigned u = (unsigned)c;
        if (big_endian) {
            out.push_back((char)((u >> 8) & 0xFFu));
            out.push_back((char)(u & 0xFFu));
        } else {
            out.push_back((char)(u & 0xFFu));
            out.push_back((char)((u >> 8) & 0xFFu));
        }
    }
    return out;
}

} // namespace

bool zipwrite_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    const std::string dir = scratch_subdir();
    CreateDirectoryW(utf8_to_wide(dir).c_str(), nullptr);

    // ---- 1. in-memory archive: 3 entries, one of them empty
    {
        ZipWrite zw;
        std::string err;
        const std::string bin = pseudo_bytes(1000, 7);
        const bool ok = zip_write_create_mem(zw, err) &&
                        zip_add_bytes(zw, "hello world", "docs/readme.txt", err) &&
                        zip_add_bytes(zw, "", "docs/empty.txt", err) &&
                        zip_add_bytes(zw, bin, "data.bin", err) &&
                        zip_write_finish(zw, err);
        const bool structure = ok && zw.entries == 3 && zw.bytes > 0 &&
                               zw.mem.size() == zw.bytes &&
                               zw.mem.compare(0, 4, "PK\x03\x04", 4) == 0 &&
                               zw.mem.compare(zw.mem.size() - 22, 4, "PK\x05\x06", 4) == 0;
        check("zipwrite/mem-3-entries", structure, err);
    }

    // ---- 2. file archive, round-tripped through the reader in zip.cpp
    {
        ZipWrite zw;
        std::string err;
        const std::string zip_path = dir + VOLUNDEX_SEP "three.zip";
        const std::string bin = pseudo_bytes(1000, 11);
        bool ok = zip_write_create(zip_path, zw, err) &&
                  zip_add_bytes(zw, "hello world", "one.txt", err) &&
                  zip_add_bytes(zw, "", "empty.txt", err) &&
                  zip_add_bytes(zw, bin, "two.bin", err) &&
                  zip_write_finish(zw, err);
        ZipArchive ar;
        ok = ok && zip_open(zip_path, ar, err) && ar.records == 3 &&
             ar.entries.size() == 3;
        ok = ok && ar.entries[0].name == "one.txt" && ar.entries[0].size == 11 &&
             ar.entries[0].method == 0 && !ar.entries[0].encrypted &&
             ar.entries[0].supported &&
             ar.entries[1].name == "empty.txt" && ar.entries[1].size == 0 &&
             ar.entries[2].name == "two.bin" && ar.entries[2].size == bin.size();
        ok = ok && ar.entries[0].crc32 == snapshot_crc32("hello world", 11) &&
             ar.entries[1].crc32 == 0 &&
             ar.entries[2].crc32 == snapshot_crc32(bin.data(), bin.size());
        std::string out;
        ok = ok && zip_read_entry(zip_path, ar.entries[0], out, err, 1u << 20) &&
             out == "hello world";
        ok = ok && zip_read_entry(zip_path, ar.entries[1], out, err, 1u << 20) &&
             out.empty();
        ok = ok && zip_read_entry(zip_path, ar.entries[2], out, err, 1u << 20) &&
             out == bin;
        check("zipwrite/file-3-entries-roundtrip", ok, err);
    }

    // ---- 3. streamed disk file: CRC stitched chunk by chunk (2.5 MiB)
    {
        ZipWrite zw;
        std::string err;
        const std::string big = pseudo_bytes(5u << 19, 13);
        const std::string src = dir + VOLUNDEX_SEP "big file.bin";
        const std::string zip_path = dir + VOLUNDEX_SEP "streamed.zip";
        write_scratch_file(src, big);
        bool ok = zip_write_create(zip_path, zw, err) &&
                  zip_add_file(zw, src, "big/big.bin", err) &&
                  zip_write_finish(zw, err);
        ZipArchive ar;
        ok = ok && zip_open(zip_path, ar, err) && ar.entries.size() == 1 &&
             ar.entries[0].name == "big/big.bin" &&
             ar.entries[0].size == big.size() && ar.entries[0].method == 0;
        std::string out;
        ok = ok && zip_read_entry(zip_path, ar.entries[0], out, err, 1u << 22) &&
             out == big;
        check("zipwrite/add-file-streamed-roundtrip", ok, err);
    }

    // ---- 4. the CRC stitch, checked against a one-shot CRC of the same bytes
    {
        const std::string all = pseudo_bytes(300001, 17);
        const uint32_t whole = snapshot_crc32(all.data(), all.size());
        bool ok = true;
        const size_t sizes[] = {1, 2, 7, 4096, 65536};
        for (const size_t step : sizes) {
            uint32_t stitched = 0;
            for (size_t off = 0; off < all.size(); off += step) {
                const size_t len = std::min(step, all.size() - off);
                const uint32_t cc = snapshot_crc32(all.data() + off, len);
                stitched = crc32_combine(stitched, cc, len);
            }
            if (stitched != whole) ok = false;
        }
        check("zipwrite/crc-combine", ok,
              ok ? "" : "stitched CRC differs from the one-shot CRC");
    }

    // ---- 5. ZIP64 refusal: one entry past 65,535
    {
        ZipWrite zw;
        std::string err;
        bool ok = zip_write_create_mem(zw, err);
        char name[16];
        bool streamed = true;
        for (int i = 0; streamed && i < 65535; ++i) {
            snprintf(name, sizeof name, "e%05d", i);
            streamed = zip_add_bytes(zw, "", name, err);
        }
        const bool refused = streamed &&
                             !zip_add_bytes(zw, "", "e65535", err) &&
                             err.find("ZIP64") != std::string::npos;
        zip_write_abort(zw);
        check("zipwrite/zip64-entry-count", ok && streamed && refused, err);
    }

    // ---- 6. name guards: hostile names refused, a good one still passes
    {
        ZipWrite zw;
        std::string err;
        bool ok = zip_write_create_mem(zw, err);
        const char* bad[] = {"", "a\\b", "/abs", "../up", "a/../b", "C:/x",
                             "dir/", "ct\x01rl"};
        bool refused_all = true;
        for (const char* n : bad)
            if (zip_add_bytes(zw, "x", n, err)) refused_all = false;
        ok = ok && refused_all && zip_add_bytes(zw, "x", "ok/name.txt", err) &&
             zip_write_finish(zw, err) && zw.entries == 1;
        check("zipwrite/name-guards", ok, err);
    }

    // ---- 6b. source-archive entry names (row 196)
    {
        const bool ok =
            zip_source_entry_name("C:\\data", "C:\\data\\reports\\q1.csv") == "files/reports/q1.csv" &&
            zip_source_entry_name("C:\\data\\", "c:\\DATA\\a.txt") == "files/a.txt" &&
            zip_source_entry_name("(multi)", "(multi)\\C:\\data\\a.txt") == "files/C_/data/a.txt" &&
            zip_source_entry_name("C:\\data", "C:\\data\\..\\evil.txt").empty() &&
            zip_source_entry_name("D:\\x", "D:\\x\\bad:name.txt").empty();
        check("zipwrite/source-entry-name", ok, "relative + sanitised + unsafe refused");
    }

    // ---- 7. paths list: BOM, comments, blank lines, spaces, quotes, a directory
    {
        const std::string f1 = dir + VOLUNDEX_SEP "one file.txt";
        const std::string f2 = dir + VOLUNDEX_SEP "two file.txt";
        write_scratch_file(f1, "first");
        write_scratch_file(f2, "second");
        const std::string body = "# generated by volundex\r\n"     // 1
                                 "\r\n"                          // 2
                                 "   " + f1 + "  \r\n"           // 3
                                 "#  another comment\n"          // 4
                                 "\"" + f2 + "\"\n"              // 5
                                 "  " + dir + "  ";              // 6, no newline
        std::vector<std::string> paths;
        std::string err;
        bool ok = paths_list_read("\xEF\xBB\xBF" + body, paths, err) &&
                  paths.size() == 3 && paths[0] == f1 && paths[1] == f2 &&
                  paths[2] == dir;
        check("paths-list/utf8-bom-comments-spaces", ok, err);
    }

    // ---- 8. the same list in UTF-16LE and UTF-16BE
    {
        const std::string f1 = dir + VOLUNDEX_SEP "one file.txt";
        const std::string body = "# bom\n\n" + f1 + "\n";
        std::vector<std::string> paths;
        std::string err;
        bool ok = paths_list_read(utf16_bytes(body, false), paths, err) &&
                  paths.size() == 1 && paths[0] == f1;
        paths.clear();
        ok = ok && paths_list_read(utf16_bytes(body, true), paths, err) &&
             paths.size() == 1 && paths[0] == f1;
        check("paths-list/utf16-bom", ok, err);
    }

    // ---- 9. a missing path fails and names its line
    {
        const std::string f1 = dir + VOLUNDEX_SEP "one file.txt";
        const std::string body = "# header\n"           // 1
                                 "\n"                   // 2
                                 + f1 + "\n"            // 3
                                 + dir + VOLUNDEX_SEP "not-here.txt\n"; // 4
        std::vector<std::string> paths;
        std::string err;
        const bool ok = !paths_list_read(body, paths, err) &&
                        err.find("line 4") != std::string::npos &&
                        err.find("not-here.txt") != std::string::npos;
        check("paths-list/bad-line-names-its-number", ok, err);
    }

    // ---- 10. abort deletes the partial file
    {
        ZipWrite zw;
        std::string err;
        const std::string zip_path = dir + VOLUNDEX_SEP "aborted.zip";
        const bool ok = zip_write_create(zip_path, zw, err) &&
                        zip_add_bytes(zw, "half", "a.txt", err);
        zip_write_abort(zw);
        check("zipwrite/abort-deletes-partial",
              ok && !file_exists(zip_path), err);
    }

    // ---- scratch cleanup (best effort; a leak is a visible temp dir, not a failure)
    {
        const std::string files[] = {"three.zip", "streamed.zip", "aborted.zip",
                                     "big file.bin", "one file.txt", "two file.txt"};
        for (const std::string& f : files) DeleteFileW(utf8_to_wide(dir + VOLUNDEX_SEP + f).c_str());
        RemoveDirectoryW(utf8_to_wide(dir).c_str());
    }

    return all;
}

} // namespace volundex
