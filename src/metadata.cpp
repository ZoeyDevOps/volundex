// Volundex - document/camera metadata extraction (OOXML, PDF, EXIF, ID3v2)
// SPDX-License-Identifier: Apache-2.0
//
// The format contract lives in metadata.h. Implementation notes:
//
//   - One small in-memory ZIP reader (names sanity-checked, sizes
//     bounds-checked, deflate via zip_inflate_raw, CRC-32 verified, ZIP64
//     refused) covers the OOXML container; it is the same shape as the one in
//     content.cpp because both modules need a buffer-based subset the
//     file-based reader in zip.cpp cannot give the selftest.
//   - The PDF route resolves the trailer's /Info reference to its object
//     anywhere in the file, then falls back to a bounded last-megabyte scan
//     for literal "/Key (" strings when no trailer reference survives
//     (linearised and hand-written PDFs). The fallback can in principle pick
//     up a "/Title (" inside a content stream; it only runs when the honest
//     trailer route found nothing, and it is reported as best effort.
//   - EXIF is parsed from the first Exif APP1 only, with the 64 KiB bound the
//     TIFF-in-JPEG spec places on APP1 payloads, and one level of sub-IFD.
//   - ID3v2 walks at most the first 64 frames of the tag, refuses v2.2 and
//     compressed/encrypted frames, and decodes all four text encodings.
//   - Every string that leaves this module passes utf8_sanitize(), so a
//     corrupt or hostile payload can never produce invalid JSON.
#include "metadata.h"
#include "query.h"
#include "zip.h"

#include <windows.h>

#include <cstring>
#include <string>
#include <vector>

namespace volundex {
namespace {

// ------------------------------------------------------------------ helpers
inline char fold_c(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

// Extension without the dot, lowercase; "" when the leaf has no suffix.
std::string ext_lower(const std::string& path) {
    const size_t leaf = path.find_last_of(VOLUNDEX_SEPS);
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    if (leaf != std::string::npos && dot < leaf) return {};
    std::string e = path.substr(dot + 1);
    for (auto& c : e) c = fold_c(c);
    return e;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// JSON-safe text: invalid UTF-8 becomes '?', control bytes (except newline
// and tab) become a space. Same rules the content excerpts use.
std::string sanitize(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        bool ok = len != 0 && i + len <= s.size();
        if (ok) {
            for (size_t k = 1; k < len; ++k) {
                if (((unsigned char)s[i + k] & 0xC0) != 0x80) { ok = false; break; }
            }
        }
        if (ok) {
            o.append(s, i, len);
            i += len;
            continue;
        }
        if (c < 0x20 && c != '\n' && c != '\t') o += ' ';
        else o += '?';
        ++i;
    }
    return o;
}

inline uint16_t rd16(const std::string& s, size_t at) {
    return (uint16_t)((uint32_t)(unsigned char)s[at] |
                      ((uint32_t)(unsigned char)s[at + 1] << 8));
}

inline uint32_t rd32(const std::string& s, size_t at) {
    return (uint32_t)(unsigned char)s[at] |
           ((uint32_t)(unsigned char)s[at + 1] << 8) |
           ((uint32_t)(unsigned char)s[at + 2] << 16) |
           ((uint32_t)(unsigned char)s[at + 3] << 24);
}

inline uint16_t rd16be(const unsigned char* p) {
    return (uint16_t)(((uint32_t)p[0] << 8) | p[1]);
}

inline uint32_t rd32be(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// ---------------------------------------------------------------------- CRC
// IEEE 802.3, reflected 0xEDB88320 - the polynomial a zip stores. Kept local
// because the container here is decoded in this module (zip.cpp's table is
// private), and a part whose CRC fails is corruption, not metadata.
struct CrcTable {
    uint32_t t[256];
    CrcTable() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
    }
};

uint32_t crc32_of(const std::string& s) {
    static const CrcTable tab;
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : s) c = tab.t[(c ^ b) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

// ----------------------------------------------------------------- unicode
// UTF-16 (BOM-less; the caller strips/consumes the BOM) to UTF-8. Lone
// surrogates become '?'.
std::string utf16_to_utf8(const unsigned char* p, size_t n, bool big_endian) {
    std::string out;
    out.reserve(n / 2 + 2);
    for (size_t i = 0; i + 1 < n; i += 2) {
        const uint32_t u = big_endian ? ((uint32_t)p[i] << 8) | p[i + 1]
                                      : ((uint32_t)p[i + 1] << 8) | p[i];
        uint32_t cp = u;
        if (u >= 0xD800u && u <= 0xDBFFu && i + 3 < n) {
            const uint32_t lo = big_endian ? ((uint32_t)p[i + 2] << 8) | p[i + 3]
                                           : ((uint32_t)p[i + 3] << 8) | p[i + 2];
            if (lo >= 0xDC00u && lo <= 0xDFFFu) {
                cp = 0x10000u + ((u - 0xD800u) << 10) + (lo - 0xDC00u);
                i += 2;
            } else {
                cp = 0x20;   // unpaired high surrogate
            }
        } else if (u >= 0xD800u && u <= 0xDFFFu) {
            cp = 0x20;
        }
        if (cp < 0x80) out += (char)cp;
        else if (cp < 0x800) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
    }
    return out;
}

// Latin-1 (ID3 encoding 0) to UTF-8.
std::string latin1_to_utf8(const unsigned char* p, size_t n) {
    std::string out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = p[i];
        if (c < 0x80) out += (char)c;
        else {
            out += (char)(0xC0 | (c >> 6));
            out += (char)(0x80 | (c & 0x3F));
        }
    }
    return out;
}

// --------------------------------------------------------------------- XML
std::string xml_unescape(const std::string& in) {
    std::string o;
    o.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        if (in[i] != '&') { o += in[i++]; continue; }
        const size_t semi = in.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 10) { o += '&'; ++i; continue; }
        const std::string body = in.substr(i + 1, semi - i - 1);
        if (body == "amp") { o += '&'; i = semi + 1; continue; }
        if (body == "lt") { o += '<'; i = semi + 1; continue; }
        if (body == "gt") { o += '>'; i = semi + 1; continue; }
        if (body == "quot") { o += '"'; i = semi + 1; continue; }
        if (body == "apos") { o += '\''; i = semi + 1; continue; }
        if (!body.empty() && body[0] == '#') {
            const bool hex = body.size() > 1 && (body[1] == 'x' || body[1] == 'X');
            uint32_t cp = 0;
            bool any = false;
            for (size_t k = hex ? 2 : 1; k < body.size(); ++k) {
                const char d = body[k];
                unsigned v;
                if (d >= '0' && d <= '9') v = (unsigned)(d - '0');
                else if (hex && d >= 'a' && d <= 'f') v = (unsigned)(d - 'a' + 10);
                else if (hex && d >= 'A' && d <= 'F') v = (unsigned)(d - 'A' + 10);
                else { any = false; break; }
                cp = cp * (hex ? 16u : 10u) + v;
                any = true;
            }
            if (any && cp <= 0x10FFFFu && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                if (cp < 0x80) o += (char)cp;
                else if (cp < 0x800) {
                    o += (char)(0xC0 | (cp >> 6));
                    o += (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    o += (char)(0xE0 | (cp >> 12));
                    o += (char)(0x80 | ((cp >> 6) & 0x3F));
                    o += (char)(0x80 | (cp & 0x3F));
                } else {
                    o += (char)(0xF0 | (cp >> 18));
                    o += (char)(0x80 | ((cp >> 12) & 0x3F));
                    o += (char)(0x80 | ((cp >> 6) & 0x3F));
                    o += (char)(0x80 | (cp & 0x3F));
                }
                i = semi + 1;
                continue;
            }
        }
        o += '&';   // unknown entity stays literal
        ++i;
    }
    return o;
}

// Text of the first "<tag ...>value</tag>" in `xml`; attributes on the open
// tag are tolerated, self-closing elements yield "". Returns "" when the tag
// is absent (a missing field and an empty field read the same, which is what
// the query contract wants).
std::string xml_field(const std::string& xml, const char* tag) {
    const std::string open = std::string("<") + tag;
    const size_t tlen = open.size();
    const std::string close = std::string("</") + tag + ">";
    size_t p = xml.find(open);
    while (p != std::string::npos) {
        size_t q = p + tlen;
        if (q >= xml.size()) return {};
        const char c = xml[q];
        const bool boundary = c == '>' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '/';
        if (!boundary) { p = xml.find(open, q); continue; }
        // attributes, then the real end of the open tag
        size_t val = xml.find('>', q);
        if (val == std::string::npos) return {};
        ++val;
        if (val > q && xml[val - 2] == '/') return {};   // <tag/> with attributes
        const size_t end = xml.find(close, val);
        if (end == std::string::npos) return {};
        return xml.substr(val, end - val);
    }
    return {};
}

// "2026-01-02T03:04:05Z" and its millisecond variant both read as
// "2026-01-02 03:04:05"; anything else passes through trimmed. The fields are
// displayed as text, never compared as time, so an unparseable value is still
// better than an invented one.
std::string normalise_dt(std::string v) {
    v = trim(v);
    if (v.size() >= 11 && v[10] == 'T' && v[4] == '-' && v[7] == '-') v[10] = ' ';
    if (v.size() > 19 && v[4] == '-' && v[7] == '-' && v[10] == ' ' && v[13] == ':')
        v.resize(19);
    if (v.size() == 20 && !v.empty() && v.back() == 'Z') v.resize(19);
    return v;
}

// ------------------------------------------------ OOXML container (memory)
constexpr uint64_t kPartCap = 8ull << 20;      // one OOXML part
constexpr size_t   kMaxZipEntries = 65535;     // OOXML container entries

struct MemZipEntry {
    std::string name;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint64_t size = 0;
    uint64_t comp = 0;
    uint64_t data_off = 0;
    bool encrypted = false;
    bool dir = false;
};

// Entry names are compared against fixed parts below, so anything that could
// ever address elsewhere ("..", absolute, drive letter, control bytes) is
// dropped before it is compared, not after.
bool entry_name_sane(const std::string& raw, std::string& out) {
    if (raw.empty() || raw.size() > 4096) return false;
    std::string parts;
    std::string cur;
    auto flush = [&]() {
        if (cur.empty() || cur == ".") return true;
        if (cur == "..") return false;
        if (!parts.empty()) parts += '/';
        parts += cur;
        cur.clear();
        return true;
    };
    for (char ch : raw) {
        const char c = (ch == '\\') ? '/' : ch;
        if (c == '/') {
            if (!flush()) return false;
            continue;
        }
        if ((unsigned char)c < 0x20 || c == 0x7F || c == ':') return false;
        cur += c;
    }
    if (!flush()) return false;
    if (parts.empty()) return false;
    out = parts;
    return true;
}

bool memzip_list(const std::string& buf, std::vector<MemZipEntry>& out, std::string& err) {
    out.clear();
    const size_t n = buf.size();
    if (n < 22) { err = "too small to be a zip container"; return false; }
    const size_t floor = n > 22 + 65535 ? n - (22 + 65535) : 0;
    int64_t eocd = -1;
    for (int64_t i = (int64_t)n - 22; i >= (int64_t)floor; --i) {
        if (rd32(buf, (size_t)i) != 0x06054b50u) continue;
        const uint16_t clen = rd16(buf, (size_t)i + 20);
        if ((size_t)i + 22 + clen <= n) { eocd = i; break; }
    }
    if (eocd < 0) { err = "no end-of-central-directory record"; return false; }

    const uint64_t entries = rd16(buf, (size_t)eocd + 10);
    const uint64_t cd_size = rd32(buf, (size_t)eocd + 12);
    const uint64_t cd_off = rd32(buf, (size_t)eocd + 16);
    if (entries == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
        err = "zip64 containers are not supported for metadata extraction";
        return false;
    }
    if (cd_off > n || cd_size > n - cd_off) {
        err = "central directory points outside the file";
        return false;
    }
    if (entries > cd_size / 46 || entries > kMaxZipEntries) {
        err = "truncated or oversized central directory";
        return false;
    }

    size_t pos = (size_t)cd_off;
    for (uint64_t idx = 0; idx < entries; ++idx) {
        if (pos + 46 > n) { err = "truncated central directory"; return false; }
        if (rd32(buf, pos) != 0x02014b50u) { err = "bad central-directory signature"; return false; }
        const uint16_t flags = rd16(buf, pos + 8);
        const uint16_t method = rd16(buf, pos + 10);
        const uint32_t crc = rd32(buf, pos + 16);
        uint64_t comp = rd32(buf, pos + 20);
        uint64_t size = rd32(buf, pos + 24);
        const uint16_t name_len = rd16(buf, pos + 28);
        const uint16_t extra_len = rd16(buf, pos + 30);
        const uint16_t comment_len = rd16(buf, pos + 32);
        const uint64_t local = rd32(buf, pos + 42);
        const size_t rec = 46u + name_len + extra_len + comment_len;
        if (rec > n - pos) { err = "truncated central directory"; return false; }

        MemZipEntry e;
        e.method = method;
        e.crc = crc;
        e.encrypted = (flags & 0x0001) != 0 || (flags & 0x0040) != 0;
        e.dir = name_len > 0 &&
                (buf[pos + 46 + name_len - 1] == '/' || buf[pos + 46 + name_len - 1] == '\\');
        if (size == 0xFFFFFFFFu || comp == 0xFFFFFFFFu || local == 0xFFFFFFFFu) {
            pos += rec;    // a saturated field means zip64, refused above
            continue;
        }
        e.size = size;
        e.comp = comp;
        const std::string raw = buf.substr(pos + 46, name_len);
        pos += rec;
        if (e.encrypted || e.dir) continue;
        if (method != 0 && method != 8) continue;
        if (!entry_name_sane(raw, e.name)) continue;

        // The local header is authoritative for where the data starts.
        if (local + 30 > n) continue;
        if (rd32(buf, (size_t)local) != 0x04034b50u) continue;
        const uint64_t data = local + 30 + rd16(buf, (size_t)local + 26) +
                              rd16(buf, (size_t)local + 28);
        if (data > n || e.comp > n - data) continue;
        e.data_off = data;
        out.push_back(std::move(e));
    }
    return true;
}

bool memzip_read(const std::string& buf, const MemZipEntry& e, std::string& out,
                 std::string& err) {
    out.clear();
    if (e.encrypted) { err = "part is encrypted"; return false; }
    if (e.size > kPartCap) {
        err = "part is " + std::to_string(e.size) + " bytes, above the " +
              std::to_string(kPartCap) + "-byte cap";
        return false;
    }
    if (e.method == 0) {
        if (e.comp != e.size) { err = "stored part has mismatched sizes"; return false; }
        out = buf.substr((size_t)e.data_off, (size_t)e.comp);
    } else {
        const std::string src = buf.substr((size_t)e.data_off, (size_t)e.comp);
        if (!zip_inflate_raw((const uint8_t*)src.data(), src.size(), out, e.size, err)) {
            out.clear();
            return false;
        }
        if (out.size() != e.size) {
            out.clear();
            err = "part inflates to " + std::to_string(out.size()) +
                  " bytes but the directory declares " + std::to_string(e.size);
            return false;
        }
    }
    if (crc32_of(out) != e.crc) {
        out.clear();
        err = "part fails its CRC-32 check";
        return false;
    }
    return true;
}

// ------------------------------------------------------------- bounded read
bool read_file_bounded(const std::string& path, uint64_t cap, std::string& bytes,
                       bool& truncated, std::string& err) {
    bytes.clear();
    truncated = false;
    HANDLE h = CreateFileW(scanned_file(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = "cannot open (Windows error " +
              std::to_string((unsigned long)GetLastError()) + ")";
        return false;
    }
    std::vector<char> chunk(1 << 20);
    uint64_t total = 0;
    for (;;) {
        const uint64_t want = std::min<uint64_t>(chunk.size(), cap - total);
        if (want == 0) { truncated = true; break; }
        DWORD got = 0;
        if (!ReadFile(h, chunk.data(), (DWORD)want, &got, nullptr) || got == 0) break;
        bytes.append(chunk.data(), (size_t)got);
        total += got;
        if (total >= cap) { truncated = true; break; }
    }
    CloseHandle(h);
    return true;
}

// -------------------------------------------------------------------- OOXML
MetaProps ooxml_props(const std::string& bytes, std::string& skip) {
    MetaProps mp;
    std::vector<MemZipEntry> es;
    std::string zerr;
    if (!memzip_list(bytes, es, zerr)) {
        skip = "not a readable OOXML container: " + zerr;
        return mp;
    }
    std::string core, app;
    for (const MemZipEntry& e : es) {
        if (e.name == "docProps/core.xml" && core.empty()) {
            if (!memzip_read(bytes, e, core, zerr)) {
                skip = "cannot decode docProps/core.xml: " + zerr;
                return mp;
            }
        } else if (e.name == "docProps/app.xml" && app.empty()) {
            if (!memzip_read(bytes, e, app, zerr)) {
                skip = "cannot decode docProps/app.xml: " + zerr;
                return mp;
            }
        }
    }
    if (core.empty() && app.empty()) {
        skip = "no readable docProps/core.xml or docProps/app.xml part";
        return mp;
    }
    if (!core.empty()) {
        mp.title = sanitize(trim(xml_unescape(xml_field(core, "dc:title"))));
        mp.author = sanitize(trim(xml_unescape(xml_field(core, "dc:creator"))));
        mp.last_modified_by =
            sanitize(trim(xml_unescape(xml_field(core, "cp:lastModifiedBy"))));
        mp.created = normalise_dt(xml_unescape(xml_field(core, "dcterms:created")));
        mp.modified = normalise_dt(xml_unescape(xml_field(core, "dcterms:modified")));
    }
    if (!app.empty()) {
        mp.company = sanitize(trim(xml_unescape(xml_field(app, "Company"))));
        mp.software = sanitize(trim(xml_unescape(xml_field(app, "Application"))));
    }
    return mp;
}

// ---------------------------------------------------------------------- PDF
// Reads one (...) literal starting at s[at] == '('; `end` receives the offset
// past the closing ')'.
std::string pdf_literal(const std::string& s, size_t at, size_t& end) {
    std::string str;
    end = at;
    int depth = 1;
    size_t i = at + 1;
    while (i < s.size()) {
        char c = s[i++];
        if (c == '\\' && i < s.size()) {
            const char e = s[i++];
            switch (e) {
                case 'n': str += '\n'; break;
                case 'r': str += '\r'; break;
                case 't': str += '\t'; break;
                case '0': case '1': case '2': case '3':
                case '4': case '5': case '6': case '7': {
                    int v = e - '0';
                    for (int k = 0; k < 2 && i < s.size() && s[i] >= '0' && s[i] <= '7'; ++k)
                        v = v * 8 + (s[i++] - '0');
                    str += (char)(v & 0xFF);
                    break;
                }
                case 'b': case 'f': case 'v': break;
                default: str += e; break;   // \( \) \\ and line continuations
            }
            continue;
        }
        if (c == '(') { ++depth; str += c; continue; }
        if (c == ')') {
            if (--depth == 0) { end = i; return str; }
            str += c;
            continue;
        }
        str += c;
    }
    return {};   // truncated literal
}

// Reads one <hex> string starting at s[at] == '<'.
std::string pdf_hex(const std::string& s, size_t at, size_t& end) {
    std::string str;
    end = at;
    size_t i = at + 1;
    int hi = -1;
    while (i < s.size()) {
        const char c = s[i++];
        if (c == '>') { end = i; return str; }
        int v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        else return {};   // not a hex string after all
        if (hi < 0) hi = v;
        else { str += (char)((hi << 4) | v); hi = -1; }
    }
    return {};
}

// A PDF string payload to text: UTF-16 payloads (BOM) are decoded, everything
// else is sanitised as-is.
std::string pdf_text(const std::string& raw) {
    if (raw.size() >= 2 && (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF)
        return sanitize(utf16_to_utf8((const unsigned char*)raw.data() + 2,
                                      raw.size() - 2, true));
    if (raw.size() >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE)
        return sanitize(utf16_to_utf8((const unsigned char*)raw.data() + 2,
                                      raw.size() - 2, false));
    return sanitize(raw);
}

// Value of "/Key (string)" or "/Key <hex>" in one dictionary. A key must be
// followed by a delimiter, so "/TitleExtra" is not a hit for "/Title".
std::string pdf_string_field(const std::string& dict, const char* key) {
    const size_t klen = std::strlen(key);
    size_t p = dict.find(key);
    while (p != std::string::npos) {
        size_t q = p + klen;
        bool real_key = q < dict.size();
        if (real_key) {
            const char c = dict[q];
            real_key = c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                       c == '(' || c == '<' || c == '/' || c == '>';
        }
        if (real_key) {
            while (q < dict.size() &&
                   (dict[q] == ' ' || dict[q] == '\t' || dict[q] == '\n' || dict[q] == '\r'))
                ++q;
            if (q < dict.size() && dict[q] == '(') {
                size_t end = q;
                const std::string lit = pdf_literal(dict, q, end);
                if (!lit.empty() || end > q) return pdf_text(lit);
            } else if (q < dict.size() && dict[q] == '<') {
                size_t end = q;
                const std::string hex = pdf_hex(dict, q, end);
                if (!hex.empty() || end > q) return pdf_text(hex);
            }
        }
        p = dict.find(key, p + klen);
    }
    return {};
}

// "D:20260101120000+01'00'" -> "2026-01-01 12:00:00" (precision as found).
std::string normalise_pdf_date(const std::string& raw) {
    size_t i = 0;
    if (!raw.empty() && raw[0] == 'D') ++i;
    if (i < raw.size() && raw[i] == ':') ++i;
    int part[6] = {0, 1, 1, 0, 0, 0};    // y m d h m s defaults
    const int lens[6] = {4, 2, 2, 2, 2, 2};
    int filled = 0;
    for (int f = 0; f < 6 && filled < 6; ++f) {
        int v = 0;
        bool any = false;
        for (int k = 0; k < lens[f] && i < raw.size(); ++k) {
            if (raw[i] < '0' || raw[i] > '9') break;
            v = v * 10 + (raw[i] - '0');
            ++i;
            any = true;
        }
        if (!any) break;
        part[f] = v;
        ++filled;
        if (f == 1 && part[1] < 1) part[1] = 1;
        if (f == 2 && part[2] < 1) part[2] = 1;
    }
    if (filled == 0) return sanitize(trim(raw));
    static const char* fmt[6] = {"%04d", "-%02d", "-%02d", " %02d", ":%02d", ":%02d"};
    char buf[32];
    std::string o;
    for (int f = 0; f < filled; ++f) {
        snprintf(buf, sizeof buf, fmt[f], part[f]);
        o += buf;
    }
    return o;
}

constexpr size_t kPdfTailWindow = 64u << 10;    // trailer search window
constexpr size_t kPdfFallbackWindow = 1u << 20; // no-trailer fallback window
constexpr size_t kPdfDictCap = 64u << 10;       // one Info object

MetaProps pdf_props(const std::string& bytes, std::string& skip) {
    MetaProps mp;
    const size_t n = bytes.size();
    std::string dict;
    if (n > kPdfTailWindow) {
        const std::string tail = bytes.substr(n - kPdfTailWindow);
        const size_t info = tail.find("/Info");
        if (info != std::string::npos) {
            size_t p = info + 5;
            while (p < tail.size() &&
                   (tail[p] == ' ' || tail[p] == '\t' || tail[p] == '\n' || tail[p] == '\r'))
                ++p;
            long num = 0;
            bool any = false;
            while (p < tail.size() && tail[p] >= '0' && tail[p] <= '9') {
                num = num * 10 + (tail[p] - '0');
                if (num > 100000000) { any = false; break; }
                ++p;
                any = true;
            }
            if (any) {
                const std::string ref = std::to_string(num) + " 0 obj";
                const size_t o = bytes.find(ref);
                if (o != std::string::npos) {
                    size_t d = o + ref.size();
                    const size_t end = bytes.find("endobj", d);
                    size_t len = end == std::string::npos ? n - d : end - d;
                    if (len > kPdfDictCap) len = kPdfDictCap;
                    if (d <= n && len <= n - d) dict = bytes.substr(d, len);
                }
            }
        }
    }
    bool used_fallback = false;
    if (dict.empty()) {
        // Best-effort fallback: no trailer reference survived, so scan the
        // last megabyte for literal /Key strings. Only reached when the honest
        // route found nothing (documented in metadata.h).
        dict = bytes.substr(n > kPdfFallbackWindow ? n - kPdfFallbackWindow : 0);
        used_fallback = true;
    }
    mp.title = pdf_string_field(dict, "/Title");
    mp.author = pdf_string_field(dict, "/Author");
    // /Producer is the software that made the PDF; /Creator is its fallback.
    mp.software = pdf_string_field(dict, "/Producer");
    if (mp.software.empty()) mp.software = pdf_string_field(dict, "/Creator");
    mp.company = pdf_string_field(dict, "/Company");
    std::string subj = pdf_string_field(dict, "/Subject");
    (void)subj;   // parsed for completeness; MetaProps has no Subject slot yet
    const std::string created = pdf_string_field(dict, "/CreationDate");
    if (!created.empty()) mp.created = normalise_pdf_date(created);
    const std::string modified = pdf_string_field(dict, "/ModDate");
    if (!modified.empty()) mp.modified = normalise_pdf_date(modified);
    const bool any = !mp.title.empty() || !mp.author.empty() ||
                     !mp.software.empty() || !mp.company.empty() ||
                     !mp.created.empty() || !mp.modified.empty();
    if (!any) {
        skip = used_fallback ? "pdf: no /Info fields found in the last 1 MB"
                             : "pdf: /Info object not found or carried no fields";
        return mp;
    }
    return mp;
}

// --------------------------------------------------------------------- EXIF
// TIFF reader over the APP1 payload, little- or big-endian, bounds checked at
// every access. One level of sub-IFD (the Exif IFD) is followed.
struct Tiff {
    const unsigned char* p;
    size_t n;
    bool le;

    bool inside(size_t off, size_t len) const { return off <= n && len <= n - off; }
    uint16_t u16(size_t off) const {
        if (le) return (uint16_t)((uint32_t)p[off] | ((uint32_t)p[off + 1] << 8));
        return rd16be(p + off);
    }
    uint32_t u32(size_t off) const {
        if (le) {
            return (uint32_t)p[off] | ((uint32_t)p[off + 1] << 8) |
                   ((uint32_t)p[off + 2] << 16) | ((uint32_t)p[off + 3] << 24);
        }
        return rd32be(p + off);
    }
};

// "2026:01:02 03:04:05" -> "2026-01-02 03:04:05"; unparseable passes through.
std::string normalise_exif_dt(std::string v) {
    v = trim(v);
    if (v.size() >= 10 && v[4] == ':' && v[7] == ':') {
        v[4] = '-';
        v[7] = '-';
    }
    return v;
}

bool case_eq_prefix(const std::string& s, const std::string& pre) {
    if (s.size() < pre.size()) return false;
    for (size_t i = 0; i < pre.size(); ++i)
        if (fold_c(s[i]) != fold_c(pre[i])) return false;
    return true;
}

// Reads one ASCII tag value (type 2): inline for count <= 4, else an offset.
std::string tiff_ascii(const Tiff& t, size_t entry, uint32_t count) {
    if (count == 0 || count > 1024) return {};
    const unsigned char* src;
    if (count <= 4) {
        if (!t.inside(entry + 8, count)) return {};
        src = t.p + entry + 8;
    } else {
        const uint32_t off = t.u32(entry + 8);
        if (!t.inside(off, count)) return {};
        src = t.p + off;
    }
    std::string v;
    v.reserve(count);
    for (uint32_t k = 0; k < count && src[k] != 0; ++k) v += (char)src[k];
    return sanitize(trim(v));
}

bool jpeg_ifd(const Tiff& t, size_t off, int depth, MetaProps& mp, std::string& skip) {
    if (depth > 2 || !t.inside(off, 2)) { skip = "jpeg: IFD out of bounds"; return false; }
    const uint32_t entries = t.u16(off);
    if (entries > 256) { skip = "jpeg: IFD entry count out of range"; return false; }
    if (!t.inside(off + 2, entries * 12 + 4)) {
        skip = "jpeg: IFD truncated";
        return false;
    }
    std::string make, model;
    for (uint32_t e = 0; e < entries; ++e) {
        const size_t entry = off + 2 + e * 12;
        const uint16_t tag = t.u16(entry);
        const uint16_t type = t.u16(entry + 2);
        const uint32_t count = t.u32(entry + 4);
        switch (tag) {
            case 0x010E:   // ImageDescription -> title fallback
                if (type == 2 && mp.title.empty())
                    mp.title = tiff_ascii(t, entry, count);
                break;
            case 0x010F:   // Make
                if (type == 2) make = tiff_ascii(t, entry, count);
                break;
            case 0x0110:   // Model
                if (type == 2) model = tiff_ascii(t, entry, count);
                break;
            case 0x0131:   // Software
                if (type == 2) mp.software = tiff_ascii(t, entry, count);
                break;
            case 0x0132:   // DateTime (IFD0 fallback when no Exif date exists)
                if (type == 2 && mp.created.empty())
                    mp.created = normalise_exif_dt(tiff_ascii(t, entry, count));
                break;
            case 0x013B:   // Artist
                if (type == 2) mp.author = tiff_ascii(t, entry, count);
                break;
            case 0x8769:   // Exif sub-IFD pointer
                if (type == 4 && count == 1) {
                    const uint32_t sub = t.u32(entry + 8);
                    jpeg_ifd(t, sub, depth + 1, mp, skip);
                }
                break;
            case 0x9003:   // DateTimeOriginal (sub-IFD, preferred)
                if (type == 2)
                    mp.created = normalise_exif_dt(tiff_ascii(t, entry, count));
                break;
            case 0x9004:   // DateTimeDigitized (sub-IFD fallback)
                if (type == 2 && mp.created.empty())
                    mp.created = normalise_exif_dt(tiff_ascii(t, entry, count));
                break;
            default:
                break;
        }
    }
    // Camera = Make + Model, folding the "Canon Canon EOS R5" duplication some
    // writers produce.
    if (!make.empty() || !model.empty()) {
        if (!make.empty() && case_eq_prefix(model, make))
            mp.camera = model;
        else
            mp.camera = make.empty() ? model
                                     : (model.empty() ? make : make + " " + model);
    }
    return true;
}

constexpr size_t kExifPayloadCap = 64u << 10;   // APP1 payload bound

MetaProps jpeg_props(const std::string& bytes, std::string& skip) {
    MetaProps mp;
    size_t i = 2;
    std::string exif;
    while (i + 4 <= bytes.size()) {
        if ((unsigned char)bytes[i] != 0xFF) { skip = "jpeg: corrupt marker stream"; return mp; }
        const unsigned char m = (unsigned char)bytes[i + 1];
        if (m == 0xFF) { ++i; continue; }                       // fill bytes
        if (m == 0xD9 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) break;
        if (m == 0xDA) break;                                   // image data begins
        const size_t seglen = rd16be((const unsigned char*)bytes.data() + i + 2);
        if (seglen < 2) { skip = "jpeg: bad segment length"; return mp; }
        if (i + 2 + seglen > bytes.size()) { skip = "jpeg: truncated segment"; return mp; }
        if (m == 0xE1 && seglen >= 8 &&
            bytes.compare(i + 4, 6, "Exif\0\0", 6) == 0) {
            exif = bytes.substr(i + 10, seglen - 8);            // past "Exif\0\0"
            break;
        }
        i += 2 + seglen;
    }
    if (exif.empty()) { skip = "jpeg: no Exif APP1 segment before the image data"; return mp; }
    if (exif.size() > kExifPayloadCap) exif.resize(kExifPayloadCap);
    Tiff t;
    t.p = (const unsigned char*)exif.data();
    t.n = exif.size();
    if (t.n >= 2 && t.p[0] == 'I' && t.p[1] == 'I') t.le = true;
    else if (t.n >= 2 && t.p[0] == 'M' && t.p[1] == 'M') t.le = false;
    else { skip = "jpeg: TIFF header is not II or MM"; return mp; }
    if (t.n < 8 || t.u16(2) != 42) { skip = "jpeg: bad TIFF magic"; return mp; }
    if (!jpeg_ifd(t, t.u32(4), 0, mp, skip)) return mp;
    skip.clear();
    return mp;
}

// -------------------------------------------------------------------- ID3v2
constexpr size_t kId3TagCap = 4u << 20;   // tag body bound
constexpr int kId3MaxFrames = 64;

// ID3 text encodings: 0 Latin-1, 1 UTF-16 with BOM, 2 UTF-16BE, 3 UTF-8.
std::string id3_text(const unsigned char* p, size_t n, unsigned enc) {
    if (n == 0) return {};
    if (enc == 0) return sanitize(latin1_to_utf8(p, n));
    if (enc == 3) return sanitize(std::string((const char*)p, n));
    bool be = enc == 2;
    size_t off = 0;
    if (enc == 1 && n >= 2) {
        be = p[0] == 0xFE;                  // BOM decides; FFFE -> LE
        off = 2;
    }
    return sanitize(utf16_to_utf8(p + off, n - off, be));
}

MetaProps id3_props(const std::string& bytes, std::string& skip) {
    MetaProps mp;
    if (bytes.size() < 10) { skip = "mp3: too small for an ID3v2 header"; return mp; }
    const unsigned major = (unsigned char)bytes[3];
    if (major != 3 && major != 4) {
        skip = "mp3: ID3v2." + std::to_string(major) +
               " frames are not parsed (v2.3/v2.4 only)";
        return mp;
    }
    uint64_t declared = ((uint64_t)(bytes[6] & 0x7F) << 21) |
                        ((uint64_t)(bytes[7] & 0x7F) << 14) |
                        ((uint64_t)(bytes[8] & 0x7F) << 7) |
                        (uint64_t)(bytes[9] & 0x7F);
    size_t body_end = 10;
    if (declared > 0) {
        uint64_t avail = bytes.size() - 10;
        if (declared > kId3TagCap) declared = kId3TagCap;
        if (declared > avail) declared = avail;
        body_end = 10 + (size_t)declared;
    } else {
        body_end = bytes.size();           // unsized tag: walk bounded by the file
        if (body_end > 10 + kId3TagCap) body_end = 10 + kId3TagCap;
    }
    size_t pos = 10;
    int frames = 0;
    while (pos + 10 <= body_end && frames < kId3MaxFrames) {
        const std::string id = bytes.substr(pos, 4);
        bool id_ok = true;
        for (char c : id) {
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) { id_ok = false; break; }
        }
        if (!id_ok) break;                 // padding or corruption: stop cleanly
        const uint64_t fsize = major == 4
            ? (((uint64_t)(bytes[pos + 4] & 0x7F) << 21) |
               ((uint64_t)(bytes[pos + 5] & 0x7F) << 14) |
               ((uint64_t)(bytes[pos + 6] & 0x7F) << 7) |
               (uint64_t)(bytes[pos + 7] & 0x7F))
            : (uint64_t)rd32be((const unsigned char*)bytes.data() + pos + 4);
        if (fsize == 0 || pos + 10 + fsize > body_end || fsize > (1u << 20)) break;
        const uint16_t fflags = rd16be((const unsigned char*)bytes.data() + pos + 8);
        // v2.3 format flags byte: bit7 compression, bit6 encryption.
        // v2.4: bit3 compression, bit2 encryption (in the same byte).
        const bool dodgy = major == 3 ? (fflags & 0x00C0) != 0
                                      : (fflags & 0x000C) != 0;
        if (!dodgy) {
            const unsigned enc = (unsigned char)bytes[pos + 10];
            if (enc <= 3) {
                size_t tn = (size_t)fsize - 1;
                const unsigned char* tp = (const unsigned char*)bytes.data() + pos + 11;
                // Trim at the encoding's terminator (one NUL, or two for UTF-16).
                for (size_t k = 0; k + (enc == 1 || enc == 2 ? 1u : 0u) < tn; ++k) {
                    if (tp[k] == 0 && (enc == 0 || enc == 3 || tp[k + 1] == 0)) {
                        tn = k;
                        break;
                    }
                }
                const std::string text = id3_text(tp, tn, enc);
                if (id == "TIT2" && mp.title.empty()) mp.title = text;
                else if (id == "TPE1" && mp.author.empty()) mp.author = text;
                // TALB (album) has no query property yet, so it is not read;
                // adding one is a header+engine change, not a parser change.
            }
        }
        pos += 10 + (size_t)fsize;
        ++frames;
    }
    if (mp.title.empty() && mp.author.empty()) {
        skip = "mp3: no readable TIT2/TPE1 frame in the ID3v2 tag";
        return mp;
    }
    return mp;
}

} // namespace

// ------------------------------------------------------------- entry points
bool meta_ext_supported(const std::string& ext_no_dot) {
    return ext_no_dot == "docx" || ext_no_dot == "xlsx" || ext_no_dot == "pptx" ||
           ext_no_dot == "pdf" || ext_no_dot == "jpg" || ext_no_dot == "jpeg" ||
           ext_no_dot == "mp3";
}

MetaProps meta_from_buffer(const std::string& path, const std::string& bytes) {
    MetaProps mp;
    const std::string ext = ext_lower(path);
    std::string skip;
    if (ext == "docx" || ext == "xlsx" || ext == "pptx") {
        if (bytes.size() < 4 || rd32(bytes, 0) != 0x04034b50u) {
            mp.skipped = "not a ZIP container (bad PK signature)";
            return mp;
        }
        mp = ooxml_props(bytes, skip);
    } else if (ext == "pdf") {
        if (bytes.size() < 5 || bytes.compare(0, 5, "%PDF-") != 0) {
            mp.skipped = "missing %PDF- header";
            return mp;
        }
        mp = pdf_props(bytes, skip);
    } else if (ext == "jpg" || ext == "jpeg") {
        if (bytes.size() < 4 ||
            (unsigned char)bytes[0] != 0xFF || (unsigned char)bytes[1] != 0xD8) {
            mp.skipped = "missing JPEG SOI marker";
            return mp;
        }
        mp = jpeg_props(bytes, skip);
    } else if (ext == "mp3") {
        if (bytes.size() < 3 || bytes.compare(0, 3, "ID3") != 0) {
            mp.skipped = "no ID3v2 tag (ID3v1-only or raw MPEG frame)";
            return mp;
        }
        mp = id3_props(bytes, skip);
    } else {
        mp.skipped = "unsupported format for ." + (ext.empty() ? std::string("(none)") : ext);
        return mp;
    }
    if (!skip.empty() && mp.skipped.empty()) mp.skipped = skip;
    return mp;
}

MetaProps meta_extract_file(const std::string& path, uint64_t size) {
    MetaProps mp;
    if (size > kMetaMaxFileBytes) {
        mp.skipped = "too big: " + human_bytes(size) + " above the " +
                     human_bytes(kMetaMaxFileBytes) + " cap";
        return mp;
    }
    if (size == 0) {
        mp.skipped = "empty file";
        return mp;
    }
    std::string bytes, err;
    bool partial = false;
    if (!read_file_bounded(path, kMetaMaxFileBytes, bytes, partial, err)) {
        mp.skipped = "read error: " + err;
        return mp;
    }
    mp = meta_from_buffer(path, bytes);
    if (partial && mp.skipped.empty()) mp.skipped = "read stopped at the size cap";
    return mp;
}

// ------------------------------------------------------------------- selftest
namespace {

// ---- stored-entry zip builder (no deflater needed; the reader accepts both
// methods and verifies the CRC, which is exactly what the fixtures should pin).
struct TZipEntry {
    const char* name;
    std::string data;
};

void put16(std::string& s, uint16_t v) {
    s.push_back((char)(v & 0xFF));
    s.push_back((char)((v >> 8) & 0xFF));
}

void put32(std::string& s, uint32_t v) {
    for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
}

void put32be(std::string& s, uint32_t v) {
    for (int i = 3; i >= 0; --i) s.push_back((char)((v >> (8 * i)) & 0xFF));
}

std::string build_stored_zip(const TZipEntry* in, size_t count) {
    std::string out, cd;
    std::vector<uint64_t> offsets;
    for (size_t i = 0; i < count; ++i) {
        const TZipEntry& e = in[i];
        offsets.push_back(out.size());
        put32(out, 0x04034b50u);
        put16(out, 20);
        put16(out, 0);
        put16(out, 0);                       // stored
        put16(out, 0);
        put16(out, 0x5A21);
        put32(out, crc32_of(e.data));
        put32(out, (uint32_t)e.data.size());
        put32(out, (uint32_t)e.data.size());
        put16(out, (uint16_t)std::strlen(e.name));
        put16(out, 0);
        out += e.name;
        out += e.data;
    }
    for (size_t i = 0; i < count; ++i) {
        const TZipEntry& e = in[i];
        put32(cd, 0x02014b50u);
        put16(cd, 20);
        put16(cd, 20);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0x5A21);
        put32(cd, crc32_of(e.data));
        put32(cd, (uint32_t)e.data.size());
        put32(cd, (uint32_t)e.data.size());
        put16(cd, (uint16_t)std::strlen(e.name));
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put16(cd, 0);
        put32(cd, 0);
        put32(cd, (uint32_t)offsets[i]);
        cd += e.name;
    }
    const uint32_t cd_off = (uint32_t)out.size();
    out += cd;
    put32(out, 0x06054b50u);
    put16(out, 0);
    put16(out, 0);
    put16(out, (uint16_t)count);
    put16(out, (uint16_t)count);
    put32(out, (uint32_t)cd.size());
    put32(out, cd_off);
    put16(out, 0);
    return out;
}

// ---- synthetic docx with a core.xml that carries a creator
std::string build_test_docx() {
    const std::string core =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
        "<cp:coreProperties><dc:title>Falcon Budget</dc:title>"
        "<dc:creator>Anna Testerson</dc:creator>"
        "<cp:lastModifiedBy>Second Editor</cp:lastModifiedBy>"
        "<dcterms:created>2026-01-02T03:04:05Z</dcterms:created>"
        "<dcterms:modified>2026-02-03T04:05:06Z</dcterms:modified>"
        "</cp:coreProperties>";
    const std::string app =
        "<?xml version=\"1.0\"?><Properties><Application>Word Test"
        "</Application><Company>Contoso &amp; Co</Company></Properties>";
    const TZipEntry parts[] = {
        {"[Content_Types].xml", "<?xml version=\"1.0\"?><Types/>"},
        {"docProps/core.xml", core},
        {"docProps/app.xml", app},
        {"word/document.xml", "<doc/>"},
    };
    return build_stored_zip(parts, 4);
}

// ---- synthetic JPEG: FFD8 + one Exif APP1 + FFD9, little-endian TIFF with
// IFD0 (ImageDescription, Make, Model, Software, Artist, DateTime, optional
// ExifIFD pointer) and optionally a sub-IFD (DateTimeOriginal). Offsets are
// computed as the builder goes.
std::string build_test_jpeg(bool with_sub_ifd = true) {
    std::string tiff;
    auto p16 = [&](uint16_t v) { put16(tiff, v); };
    auto p32 = [&](uint32_t v) { put32(tiff, v); };

    const std::string make = "Canon";
    const std::string model = "EOS R5";
    const std::string soft = "Test Cam 1.0";
    const std::string artist = "Anna Photo";
    const std::string taken = "2026:03:04 05:06:07";
    const std::string dt0 = "2025:12:31 23:59:58";
    const std::string desc = "Shot Title";

    // layout: header(8) | strings... | IFD0 | sub-IFD
    tiff += "II";
    p16(42);
    p32(0);   // patched below
    const size_t off_make = tiff.size();
    tiff += make;
    tiff += '\0';
    const size_t off_model = tiff.size();
    tiff += model;
    tiff += '\0';
    const size_t off_soft = tiff.size();
    tiff += soft;
    tiff += '\0';
    const size_t off_artist = tiff.size();
    tiff += artist;
    tiff += '\0';
    const size_t off_taken = tiff.size();
    tiff += taken;
    tiff += '\0';
    const size_t off_dt0 = tiff.size();
    tiff += dt0;
    tiff += '\0';
    const size_t off_desc = tiff.size();
    tiff += desc;
    tiff += '\0';

    const size_t ifd0 = tiff.size();
    auto entry = [&](uint16_t tag, uint16_t type, uint32_t count, uint32_t val) {
        p16(tag);
        p16(type);
        p32(count);
        p32(val);
    };
    p16((uint16_t)(with_sub_ifd ? 7 : 6));        // IFD0 entry count
    entry(0x010E, 2, (uint32_t)desc.size() + 1, (uint32_t)off_desc);
    entry(0x010F, 2, (uint32_t)make.size() + 1, (uint32_t)off_make);
    entry(0x0110, 2, (uint32_t)model.size() + 1, (uint32_t)off_model);
    entry(0x0131, 2, (uint32_t)soft.size() + 1, (uint32_t)off_soft);
    entry(0x0132, 2, (uint32_t)dt0.size() + 1, (uint32_t)off_dt0);
    entry(0x013B, 2, (uint32_t)artist.size() + 1, (uint32_t)off_artist);
    size_t ptr_entry = 0;
    if (with_sub_ifd) {
        ptr_entry = tiff.size();                  // 0x8769 goes here
        entry(0x8769, 4, 1, 0);                   // patched below
    }
    p32(0);                                       // next IFD: none
    const size_t sub = tiff.size();
    if (with_sub_ifd) {
        p16(1);
        entry(0x9003, 2, (uint32_t)taken.size() + 1, (uint32_t)off_taken);
        p32(0);
    }

    // patch the two forward references: the header's IFD0 pointer and the
    // ExifIFD pointer entry's value field
    const uint32_t ifd0_v = (uint32_t)ifd0;
    for (int k = 0; k < 4; ++k) tiff[4 + k] = (char)((ifd0_v >> (8 * k)) & 0xFF);
    if (with_sub_ifd) {
        const uint32_t sub_v = (uint32_t)sub;
        for (int k = 0; k < 4; ++k) tiff[ptr_entry + 8 + k] = (char)((sub_v >> (8 * k)) & 0xFF);
    }

    // wrap into an APP1 segment: FF E1 <len BE> "Exif\0\0" <tiff> ... FFD9
    std::string payload = "Exif";
    payload += '\0';
    payload += '\0';
    payload += tiff;
    std::string jpeg;
    jpeg += (char)0xFF;
    jpeg += (char)0xD8;
    jpeg += (char)0xFF;
    jpeg += (char)0xE1;
    const uint16_t alen = (uint16_t)(payload.size() + 2);   // big-endian length
    jpeg += (char)((alen >> 8) & 0xFF);
    jpeg += (char)(alen & 0xFF);
    jpeg += payload;
    jpeg += (char)0xFF;
    jpeg += (char)0xD9;
    return jpeg;
}

// ---- synthetic PDF whose trailer points at an /Info object
std::string build_test_pdf() {
    std::string pdf = "%PDF-1.4\n";
    pdf += "1 0 obj\n<</Title (Quarterly Report)/Author (Anna T)";
    pdf += "/Producer (Volundex Test)/CreationDate (D:20260101120000Z)>>\nendobj\n";
    pdf += "trailer\n<</Size 2/Root 2 0 R/Info 1 0 R>>\n%%EOF\n";
    return pdf;
}

// ---- synthetic MP3: ID3v2.3 tag with a Latin-1 TIT2 and a UTF-8 TPE1
std::string build_test_mp3() {
    std::string body;
    const std::string tit2 = std::string("\x00My Song", 8);
    const std::string tpe1 = std::string("\x03" "Anna T", 7);
    auto frame = [&](const char* id, const std::string& payload) {
        body += id;
        put32be(body, (uint32_t)payload.size());   // ID3v2.3 sizes are big-endian
        body += '\0';
        body += '\0';
        body += payload;
    };
    frame("TIT2", tit2);
    frame("TPE1", tpe1);
    std::string tag = "ID3";
    tag += (char)3;                       // major version 2.3
    tag += (char)0;                       // minor
    tag += (char)0;                       // flags
    const uint32_t sz = (uint32_t)body.size();
    tag += (char)((sz >> 21) & 0x7F);     // syncsafe size
    tag += (char)((sz >> 14) & 0x7F);
    tag += (char)((sz >> 7) & 0x7F);
    tag += (char)(sz & 0x7F);
    tag += body;
    return tag;
}

} // namespace

// ------------------------------------------------------------------- selftest
bool metadata_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // ---- docx: core.xml carries the creator; app.xml the company
    {
        MetaProps mp = meta_from_buffer("C:\\scanroot\\report.docx", build_test_docx());
        check("meta/docx-no-skip", mp.skipped.empty(), mp.skipped);
        check("meta/docx-author", mp.author == "Anna Testerson", mp.author);
        check("meta/docx-title", mp.title == "Falcon Budget", mp.title);
        check("meta/docx-company", mp.company == "Contoso & Co", mp.company);
        check("meta/docx-software", mp.software == "Word Test", mp.software);
        check("meta/docx-lastmod", mp.last_modified_by == "Second Editor", mp.last_modified_by);
        check("meta/docx-created", mp.created == "2026-01-02 03:04:05", mp.created);
        check("meta/docx-modified", mp.modified == "2026-02-03 04:05:06", mp.modified);
    }

    // ---- jpeg: Make/Model fold into camera; Artist, Software, taken time
    {
        MetaProps mp = meta_from_buffer("C:\\scanroot\\IMG_0001.jpg", build_test_jpeg());
        check("meta/jpeg-no-skip", mp.skipped.empty(), mp.skipped);
        check("meta/jpeg-camera", mp.camera == "Canon EOS R5", mp.camera);
        check("meta/jpeg-author", mp.author == "Anna Photo", mp.author);
        check("meta/jpeg-title", mp.title == "Shot Title", mp.title);
        check("meta/jpeg-software", mp.software == "Test Cam 1.0", mp.software);
        check("meta/jpeg-created", mp.created == "2026-03-04 05:06:07", mp.created);

        // No Exif sub-IFD: the IFD0 DateTime tag is the fallback date.
        MetaProps mp2 = meta_from_buffer("C:\\scanroot\\IMG_0002.jpg", build_test_jpeg(false));
        check("meta/jpeg-date-fallback", mp2.skipped.empty() &&
              mp2.created == "2025-12-31 23:59:58", mp2.created);
        check("meta/jpeg-date-camera", mp2.camera == "Canon EOS R5", mp2.camera);
    }

    // ---- pdf: the trailer's /Info reference resolves to the object
    {
        MetaProps mp = meta_from_buffer("C:\\scanroot\\q4.pdf", build_test_pdf());
        check("meta/pdf-no-skip", mp.skipped.empty(), mp.skipped);
        check("meta/pdf-title", mp.title == "Quarterly Report", mp.title);
        check("meta/pdf-author", mp.author == "Anna T", mp.author);
        check("meta/pdf-producer", mp.software == "Volundex Test", mp.software);
        check("meta/pdf-created", mp.created == "2026-01-01 12:00:00", mp.created);
        check("meta/pdf-moddate", mp.modified.empty(), mp.modified);

        // /Producer missing: /Creator is the software fallback; /Company and
        // /ModDate are read when the Info dictionary carries them.
        std::string pdf2 = "%PDF-1.4\n";
        pdf2 += "1 0 obj\n<</Title (Creator Doc)/Author (Anna P)";
        pdf2 += "/Creator (Canvas Fixture)/Company (Contoso Pdf)";
        pdf2 += "/CreationDate (D:20260101120000Z)/ModDate (D:20260202130000Z)>>\nendobj\n";
        pdf2 += "trailer\n<</Size 2/Root 2 0 R/Info 1 0 R>>\n%%EOF\n";
        MetaProps mp2 = meta_from_buffer("C:\\scanroot\\creator.pdf", pdf2);
        check("meta/pdf-creator-fallback", mp2.skipped.empty() &&
              mp2.software == "Canvas Fixture", mp2.software);
        check("meta/pdf-company", mp2.company == "Contoso Pdf", mp2.company);
        check("meta/pdf-moddate-set", mp2.modified == "2026-02-02 13:00:00", mp2.modified);
    }

    // ---- mp3: Latin-1 TIT2 and UTF-8 TPE1 decode
    {
        MetaProps mp = meta_from_buffer("C:\\scanroot\\track.mp3", build_test_mp3());
        check("meta/mp3-no-skip", mp.skipped.empty(), mp.skipped);
        check("meta/mp3-title", mp.title == "My Song", mp.title);
        check("meta/mp3-author", mp.author == "Anna T", mp.author);
    }

    // ---- unsupported binary: skipped with a reason, no exception
    {
        const std::string exe = std::string("MZ\x90\x00\x03", 5) + std::string(64, '\0');
        MetaProps mp = meta_from_buffer("C:\\scanroot\\tool.exe", exe);
        check("meta/unsupported-skip",
              !mp.skipped.empty() && mp.skipped.find("unsupported") != std::string::npos &&
                  mp.author.empty() && mp.title.empty(),
              mp.skipped);
        // A .docx whose bytes lie about being a container is also a skip.
        const std::string bad = "PK\x03\x04" + std::string("garbage without structure", 23);
        MetaProps mp2 = meta_from_buffer("C:\\scanroot\\broken.docx", bad);
        check("meta/corrupt-docx-skip", !mp2.skipped.empty(), mp2.skipped);
        // A PDF missing its header is refused before parsing.
        MetaProps mp3 = meta_from_buffer("C:\\scanroot\\not.pdf", "hello world");
        check("meta/not-pdf-skip", mp3.skipped.find("%PDF-") != std::string::npos, mp3.skipped);
    }

    // ---- size discipline: too big is skipped unread, empty is empty
    {
        MetaProps mp = meta_extract_file("C:\\scanroot\\huge.mp3", kMetaMaxFileBytes + 1);
        check("meta/too-big-skip", mp.skipped.find("too big") != std::string::npos, mp.skipped);
        MetaProps mp2 = meta_extract_file("C:\\scanroot\\empty.pdf", 0);
        check("meta/empty-skip", mp2.skipped.find("empty") != std::string::npos, mp2.skipped);
    }

    // ---- query integration: author~ through the predicate engine
    {
        Tree t;
        t.names.assign(L"C:\\", 3);
        t.nodes[0].name_len = 3;
        const uint32_t docs = t.add_node(0, L"docs", 4, NF_DIR);
        const uint32_t doc = t.add_node(docs, L"plan.docx", 9, 0);
        t.nodes[doc].size = 2000;
        t.aggregate();

        QueryError qe;
        auto q = Query::compile("author~test", qe);
        check("meta/query-compiles", q != nullptr, qe.message);
        check("meta/query-needs-path", q && q->needs_path(), "");

        Query::NodeView v;
        v.t = &t;
        v.id = doc;
        v.node = &t.nodes[doc];
        v.meta.author = "The Test Plan";
        v.meta.title = "Plan";
        v.meta.company = "Contoso";
        v.meta.camera = "Canon EOS R5";
        v.meta.software = "Word";
        v.meta_known = true;
        check("meta/query-author-hit", q && q->matches(v), "");

        auto q2 = Query::compile("author~nomatch", qe);
        check("meta/query-author-miss", q2 && !q2->matches(v), "");
        auto q3 = Query::compile("company:=contoso", qe);
        check("meta/query-company-fold", q3 && q3->matches(v), "");
        auto q4 = Query::compile("camera:contains:EOS", qe);
        check("meta/query-camera", q4 && q4->matches(v), "");
        auto q5 = Query::compile("software:regex:W.rd", qe);
        check("meta/query-software-regex", q5 && q5->matches(v), "");
        auto q6 = Query::compile("title:starts:Pl", qe);
        check("meta/query-title-starts", q6 && q6->matches(v), "");

        // The unknown-property message now names the new set too.
        QueryError qe3;
        Query::compile("authr~x", qe3);
        check("meta/query-unknown-prop", qe3.message.find("author") != std::string::npos,
              qe3.message);

        // The original 12 properties are unchanged and still path-free.
        auto q7 = Query::compile("size:>=1K", qe3);
        check("meta/query-base-unaffected",
              q7 && !q7->needs_path() && !q7->needs_meta() && q7->matches(v), "");
    }

    return all;
}

} // namespace volundex
