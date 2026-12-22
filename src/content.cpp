// Volundex - bounded in-file content search
// SPDX-License-Identifier: Apache-2.0
//
// "Search inside files" on a disk-space tool's terms: the file is a candidate
// only when it lives under the scan root the registry vouches for, is not
// bigger than the file cap, and has an extension this build knows how to
// read. Every read is bounded, every decode is bounded, and the whole query
// runs under a wall-clock budget with a hard cap on returned matches - so a
// 40 GB folder of 4 GB videos cannot turn one request into an outage.
//
// Formats, in the order they cost:
//   plain text (txt log csv json xml md ini yaml yml) - searched raw;
//   HTML (htm html) - tags stripped, entities decoded, script/style dropped;
//   Office Open XML (docx xlsx pptx) - the container is walked in memory with
//     a small central-directory reader and the relevant part (word/document.xml,
//     xl/sharedStrings.xml + worksheets, ppt/slides/slide*.xml) is decoded with
//     zip_inflate_raw (stored or deflate, CRC-32 verified) and stripped of XML;
//   PDF - best effort only: streams with no filter, or with /FlateDecode and a
//     zlib wrapper whose adler32 verifies, have their BT/ET text operators
//     read. When nothing can be decoded the file is skipped with a reason
//     rather than searched as raw bytes - an undecodable PDF produces garbage,
//     and garbage matches are worse than an honest skip.
//
// regex=1 reuses the query engine's guards verbatim: the pattern is validated
// by compiling it as a `name:regex:` term (grammar characters escaped), so the
// 256-character cap and the catastrophic-backtracking families are refused
// with the query engine's own messages instead of a drifting copy.
//
// There is no zip writer in the shipped path; the one in the selftest exists
// so the docx/xlsx/pdf cases can be tested without touching a disk.
#include "content.h"
#include "common.h"
#include "query.h"
#include "zip.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <regex>

namespace volundex {
namespace {

// ------------------------------------------------------------------ constants
constexpr size_t   kBinaryScan = 4096;            // NUL-detection window
constexpr size_t   kRegexSubjectCap = 4u << 20;   // regex haystack bound
constexpr uint64_t kPartCap = 8ull << 20;         // one OOXML part / PDF stream
constexpr size_t   kMaxZipEntries = 65535;        // OOXML container entries
constexpr size_t   kMaxSheets = 32;               // xlsx worksheets read
constexpr size_t   kMaxSlides = 256;              // pptx slides read
constexpr size_t   kPdfDictWindow = 600;          // bytes of dict before "stream"

inline char fold_c(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

void fold_in_place(std::string& s) {
    for (auto& c : s) c = fold_c(c);
}

std::string fold_s(const std::string& s) {
    std::string o = s;
    fold_in_place(o);
    return o;
}

// ---------------------------------------------------------------- extensions
// Extension without the dot, lowercase; "" when the leaf has no suffix.
std::string ext_lower(const std::string& path) {
    const size_t leaf = path.find_last_of(VOLUNDEX_SEPS);
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    if (leaf != std::string::npos && dot < leaf) return {};
    std::string e = path.substr(dot + 1);
    fold_in_place(e);
    return e;
}

enum class Kind { Text, Html, Ooxml, Pdf, Zip, Gzip, Other };

Kind kind_of_ext(const std::string& ext) {
    if (ext == "txt" || ext == "log" || ext == "csv" || ext == "json" ||
        ext == "xml" || ext == "md" || ext == "ini" || ext == "yaml" ||
        ext == "yml")
        return Kind::Text;
    if (ext == "htm" || ext == "html") return Kind::Html;
    if (ext == "docx" || ext == "xlsx" || ext == "pptx") return Kind::Ooxml;
    if (ext == "pdf") return Kind::Pdf;
    // Compressed containers. Zip and its document flavours are walked entry by
    // entry (stored/deflate, CRC verified); gzip is a single raw-deflate stream
    // wrapped in a 10+ byte header and an 8-byte CRC/size trailer. Other
    // archive formats (7z, rar, tar/tgz, bz2, xz) are refused by name below
    // rather than guessed at.
    if (ext == "zip" || ext == "odt" || ext == "ods" || ext == "odp" ||
        ext == "epub" || ext == "jar")
        return Kind::Zip;
    if (ext == "gz") return Kind::Gzip;
    return Kind::Other;
}

// True for compressed archives this build deliberately does not decode.
bool known_unsupported_archive(const std::string& ext) {
    return ext == "7z" || ext == "rar" || ext == "tar" || ext == "tgz" ||
           ext == "bz2" || ext == "xz" || ext == "lz4" || ext == "zst" ||
           ext == "cab";
}

// True when the caller's ext= filter names this extension (so a skip is worth
// reporting). An empty filter accepts every supported kind and silences the
// rest: on a mixed tree most files are .dll/.png/.exe, and listing them all
// would drown the interesting skips behind a 64-row cap.
bool filter_names(const std::string& ext, const std::vector<std::string>& exts) {
    if (exts.empty()) return false;
    for (const std::string& e : exts)
        if (fold_s(e) == ext) return true;
    return false;
}

// ------------------------------------------------------------- CRC-32 / adler
// IEEE 802.3, reflected 0xEDB88320 - the polynomial a zip stores. Kept local
// because the OOXML container is decoded here (zip.cpp's table is private).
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

uint32_t adler32_of(const std::string& s) {
    uint32_t a = 1, b = 0;
    for (unsigned char c : s) {
        a = (a + c) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// -------------------------------------------------------------- text helpers
// Replaces invalid UTF-8 with '?' and control characters with a space, so an
// excerpt is always valid JSON payload whatever the file contained.
std::string utf8_sanitize(const std::string& s) {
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

// '&' entities, both named and numeric; an unknown entity stays literal.
std::string decode_entity(const std::string& in, size_t at, size_t& consumed) {
    static const std::map<std::string, std::string> named = {
        {"amp", "&"}, {"lt", "<"}, {"gt", ">"},
        {"quot", "\""}, {"apos", "'"}, {"nbsp", " "},
    };
    consumed = 1;   // just the '&'
    const size_t semi = in.find(';', at + 1);
    if (semi == std::string::npos || semi - at > 10) return "&";
    const std::string body = in.substr(at + 1, semi - at - 1);
    if (body.empty()) return "&";
    auto it = named.find(body);
    if (it != named.end()) {
        consumed = semi - at + 1;
        return it->second;
    }
    if (body[0] == '#') {
        const bool hex = body.size() > 1 && (body[1] == 'x' || body[1] == 'X');
        uint32_t cp = 0;
        bool any = false;
        for (size_t k = hex ? 2 : 1; k < body.size(); ++k) {
            const char d = body[k];
            unsigned v;
            if (d >= '0' && d <= '9') v = (unsigned)(d - '0');
            else if (hex && d >= 'a' && d <= 'f') v = (unsigned)(d - 'a' + 10);
            else if (hex && d >= 'A' && d <= 'F') v = (unsigned)(d - 'A' + 10);
            else return "&";
            cp = cp * (hex ? 16u : 10u) + v;
            if (cp > 0x10FFFFu) return "&";
            any = true;
        }
        if (!any) return "&";
        if (cp < 0x20u || (cp >= 0xD800u && cp <= 0xDFFFu)) cp = 0x20u;
        consumed = semi - at + 1;
        if (cp < 0x80u) return std::string(1, (char)cp);
        std::string out;
        if (cp < 0x800u) {
            out += (char)(0xC0 | (cp >> 6));
            out += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000u) {
            out += (char)(0xE0 | (cp >> 12));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        } else {
            out += (char)(0xF0 | (cp >> 18));
            out += (char)(0x80 | ((cp >> 12) & 0x3F));
            out += (char)(0x80 | ((cp >> 6) & 0x3F));
            out += (char)(0x80 | (cp & 0x3F));
        }
        return out;
    }
    return "&";
}

// Case-insensitive find, for closing tags.
size_t find_ci(const std::string& s, const std::string& needle, size_t from) {
    if (needle.empty()) return from;
    if (needle.size() > s.size()) return std::string::npos;
    const char first = fold_c(needle[0]);
    for (size_t i = from; i + needle.size() <= s.size(); ++i) {
        if (fold_c(s[i]) != first) continue;
        size_t k = 1;
        while (k < needle.size() && fold_c(s[i + k]) == needle[k]) ++k;
        if (k == needle.size()) return i;
    }
    return std::string::npos;
}

// Whitespace runs collapse to one space (or one newline), so excerpts read as
// text rather than as source. Offsets stay self-consistent: they index the
// extracted text, whatever it looks like.
std::string collapse_ws(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    bool sp = false, nl = false;
    for (char c : s) {
        if (c == '\n') { nl = true; sp = false; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { if (!nl) sp = true; continue; }
        if (nl) { o += '\n'; nl = false; }
        else if (sp) { o += ' '; sp = false; }
        o += c;
    }
    if (nl) o += '\n';
    else if (sp) o += ' ';
    return o;
}

// Tags to nothing, block-ish tags to a newline, entities decoded.
std::string strip_markup(const std::string& in, bool html) {
    static const char* const kNewlineTags[] = {
        "p", "br", "tr", "div", "li", "h1", "h2", "h3", "h4", "h5", "h6",
        "w:p", "w:br", "table", "ul", "ol",
    };
    static const char* const kTabTags[] = { "w:tab", "tab" };

    std::string out;
    out.reserve(in.size());
    size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        if (c == '<') {
            if (in.compare(i, 4, "<!--") == 0) {
                const size_t e = in.find("-->", i + 4);
                i = (e == std::string::npos) ? in.size() : e + 3;
                continue;
            }
            size_t e = in.find('>', i + 1);
            if (e == std::string::npos) break;   // truncated tag: stop here
            std::string name;
            for (size_t k = i + 1; k < e; ++k) {
                const char t = in[k];
                if (t == '/' && name.empty()) continue;
                const bool wordish = (t >= 'a' && t <= 'z') || (t >= 'A' && t <= 'Z') ||
                                     (t >= '0' && t <= '9') || t == ':' || t == '-' || t == '_';
                if (!wordish) break;
                name += fold_c(t);
            }
            i = e + 1;
            bool nl = false, tab = false;
            for (const char* t : kNewlineTags) if (name == t) nl = true;
            for (const char* t : kTabTags) if (name == t) tab = true;
            if (html && (name == "script" || name == "style")) {
                // Drop the body too: style rules and javascript are not text.
                static const std::string clo[2] = {"</script", "</style"};
                const std::string& close = clo[name == "script" ? 0 : 1];
                const size_t at = find_ci(in, close, i);
                if (at == std::string::npos) return collapse_ws(out);
                i = at + close.size();
                continue;
            }
            if (nl) out += '\n';
            else if (tab) out += '\t';
            continue;
        }
        if (c == '&') {
            size_t used = 0;
            out += decode_entity(in, i, used);
            i += used;
            continue;
        }
        out += c;
        ++i;
    }
    return collapse_ws(out);
}

// ------------------------------------------------- OOXML container (in memory)
// A small central-directory walk over bytes already in memory. The full zip
// reader in zip.cpp is file-based and its parser is private, so this is the
// bounded subset the OOXML route needs: names sanity-checked like the real
// one, sizes bounds-checked, deflate via zip_inflate_raw, CRC-32 verified,
// per-part output capped. ZIP64 is refused honestly rather than misread.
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

// Entry names are compared against fixed parts below, so anything that could
// ever address elsewhere ("..", absolute, drive letter, control bytes) is
// dropped before it is compared, not after.
bool entry_name_sane(const std::string& raw, std::string& out) {
    if (raw.empty() || raw.size() > 4096) return false;
    std::string parts;
    std::string cur;
    auto flush = [&](bool last) {
        if (cur.empty() || cur == ".") return true;
        if (cur == "..") return false;
        if (!parts.empty()) parts += '/';
        parts += cur;
        cur.clear();
        (void)last;
        return true;
    };
    for (char ch : raw) {
        const char c = (ch == '\\') ? '/' : ch;
        if (c == '/') {
            if (!flush(false)) return false;
            continue;
        }
        if ((unsigned char)c < 0x20 || c == 0x7F || c == ':') return false;
        cur += c;
    }
    if (!flush(true)) return false;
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

    uint64_t entries = rd16(buf, (size_t)eocd + 10);
    const uint64_t cd_size = rd32(buf, (size_t)eocd + 12);
    const uint64_t cd_off = rd32(buf, (size_t)eocd + 16);
    if (entries == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
        err = "zip64 containers are not supported for content extraction";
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
            pos += rec;    // a saturated field means zip64, refused above per archive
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

// Picks and strips the parts whose text a user would call "the document".
bool extract_ooxml(const std::string& buf, const std::string& ext,
                   std::string& text, std::string& skip, uint64_t text_cap) {
    std::vector<MemZipEntry> es;
    std::string zerr;
    if (!memzip_list(buf, es, zerr)) {
        skip = "not a readable OOXML container: " + zerr;
        return false;
    }
    const bool is_docx = ext == "docx";
    const bool is_xlsx = ext == "xlsx";
    // docx: word/document.xml plus the usual text-bearing siblings (headers,
    // footers, footnotes, endnotes, comments) | xlsx: sharedStrings +
    // worksheets | pptx: slides. The part list is fixed, so an archive cannot
    // steer the reader at an arbitrary member.
    const std::string exact = is_docx ? "word/document.xml" : "";
    const std::string prefix = is_xlsx ? "xl/worksheets/"
                                       : (is_docx ? std::string() : "ppt/slides/slide");
    auto docx_text_part = [](const std::string& n) {
        if (n == "word/document.xml") return true;
        if (n.size() <= 5 || n.compare(0, 5, "word/") != 0) return false;
        if (n.size() < 4 || n.compare(n.size() - 4, 4, ".xml") != 0) return false;
        const std::string base = n.substr(5);
        return base.rfind("header", 0) == 0 || base.rfind("footer", 0) == 0 ||
               base == "footnotes.xml" || base == "endnotes.xml" ||
               base == "comments.xml";
    };
    size_t picked = 0, prefix_count = 0;
    for (const MemZipEntry& e : es) {
        bool want = false;
        if (is_docx) {
            want = e.name == exact || (docx_text_part(e.name) && prefix_count < 32);
            if (want && e.name != exact) ++prefix_count;
        } else if (!prefix.empty()) {
            const bool ends_xml = e.name.size() > prefix.size() &&
                                  e.name.compare(e.name.size() - 4, 4, ".xml") == 0 &&
                                  e.name.compare(0, prefix.size(), prefix) == 0;
            if (ends_xml) {
                const size_t cap = is_xlsx ? kMaxSheets : kMaxSlides;
                if (prefix_count >= cap) continue;
                ++prefix_count;
                want = true;
            } else if (is_xlsx) {
                want = e.name == "xl/sharedStrings.xml";
            }
        }
        if (!want) continue;
        std::string part, perr;
        if (!memzip_read(buf, e, part, perr)) {
            skip = "cannot decode " + e.name + ": " + perr;
            return false;
        }
        const std::string stripped = strip_markup(part, false);
        if (text.size() + stripped.size() > text_cap) break;   // text cap, honest stop
        text += stripped;
        text += '\n';
        ++picked;
    }
    if (picked == 0) {
        skip = "no readable content part for a ." + ext + " file";
        return false;
    }
    if (text.empty()) {
        skip = "no text content found in the ." + ext + " parts";
        return false;
    }
    return true;
}

// ------------------------------------------------------------- ZIP / ODF
// A generic zip archive (plain .zip, ODF .odt/.ods/.odp, .epub, .jar): walk
// at most kMaxArchiveEntries entries, inflate each one through memzip_read
// (declared size and per-part cap bounded, CRC verified), strip markup from
// XML/HTML members and NUL-skip binary ones. Total inflated work is bounded
// by the same text budget the OOXML route uses (plus a small header
// allowance), so a zip bomb stops at the cap instead of running away.
constexpr size_t kMaxArchiveEntries = 256;

bool extract_zip(const std::string& buf, std::string& text, std::string& skip,
                 uint64_t text_cap) {
    std::vector<MemZipEntry> es;
    std::string zerr;
    if (!memzip_list(buf, es, zerr)) {
        skip = "not a readable ZIP container: " + zerr;
        return false;
    }
    size_t examined = 0, text_entries = 0, binary_entries = 0, failed_entries = 0;
    uint64_t work = 0;
    const uint64_t work_cap = text_cap + (4ull << 20);
    for (const MemZipEntry& e : es) {
        if (examined >= kMaxArchiveEntries || work >= work_cap) break;
        ++examined;
        if (e.size > work_cap - work) { ++failed_entries; continue; }
        std::string part, perr;
        if (!memzip_read(buf, e, part, perr)) { ++failed_entries; continue; }
        work += part.size();
        const std::string iext = ext_lower(e.name);
        const bool is_html = iext == "html" || iext == "htm";
        const bool is_xml = iext == "xml" || iext == "rels" || iext == "svg" ||
                            iext == "opf" || iext == "xhtml";
        std::string plain;
        if (is_html || is_xml) {
            plain = strip_markup(part, is_html);
        } else {
            if (std::memchr(part.data(), 0, std::min(part.size(), (size_t)kBinaryScan)) != nullptr) {
                ++binary_entries;
                continue;
            }
            plain = part;
        }
        if (plain.empty()) continue;
        const std::string header = "\n[" + e.name + "]\n";
        if (text.size() + header.size() >= text_cap) break;
        text += header;
        const size_t room = (size_t)(text_cap - text.size());
        if (plain.size() > room) plain.resize(room);
        text += plain;
        if (text.back() != '\n') text += '\n';
        ++text_entries;
    }
    if (text_entries == 0) {
        if (examined == 0) {
            skip = "zip: archive has no readable non-directory entries";
        } else {
            skip = "zip: " + std::to_string(examined) +
                   " entry/entries examined, none carried text (" +
                   std::to_string(binary_entries) + " binary, " +
                   std::to_string(failed_entries) + " unreadable/oversized)";
        }
        return false;
    }
    return true;
}

// ------------------------------------------------------------------- gzip
// One RFC 1952 member: 10-byte header (+ optional FEXTRA/FNAME/FCOMMENT/
// FHCRC, each bounds-checked), one raw-deflate stream, then CRC-32 and
// ISIZE. Only single text streams are searched; tar.gz is a tar of binary
// 512-byte headers and is skipped with a reason rather than searched raw.
bool extract_gzip(const std::string& path, const std::string& buf,
                  std::string& text, std::string& skip, uint64_t text_cap) {
    if (buf.size() < 18 || (unsigned char)buf[0] != 0x1F ||
        (unsigned char)buf[1] != 0x8B) {
        skip = "gzip: missing 1f 8b header";
        return false;
    }
    if ((unsigned char)buf[2] != 8) {
        skip = "gzip: unsupported compression method " +
               std::to_string((unsigned)(unsigned char)buf[2]);
        return false;
    }
    const unsigned char flg = (unsigned char)buf[3];
    size_t p = 10;
    auto fail = [&](const std::string& why) {
        skip = "gzip: " + why;
        return false;
    };
    if (flg & 0x04) {
        if (p + 2 > buf.size()) return fail("truncated FEXTRA header");
        const uint16_t xlen = rd16(buf, p);
        p += 2;
        if (xlen > buf.size() - p) return fail("truncated FEXTRA field");
        p += xlen;
    }
    if (flg & 0x08) {
        const size_t z = buf.find('\0', p);
        if (z == std::string::npos) return fail("unterminated FNAME header");
        p = z + 1;
    }
    if (flg & 0x10) {
        const size_t z = buf.find('\0', p);
        if (z == std::string::npos) return fail("unterminated FCOMMENT header");
        p = z + 1;
    }
    if (flg & 0x02) {
        if (p + 2 > buf.size()) return fail("truncated FHCRC header");
        p += 2;
    }
    if (buf.size() < p + 8) return fail("truncated stream");
    const size_t body_len = buf.size() - 8 - p;
    std::string out, ierr;
    const uint64_t cap = std::min<uint64_t>(text_cap, kPartCap);
    if (!zip_inflate_raw((const uint8_t*)buf.data() + p, body_len, out, cap, ierr)) {
        skip = "gzip: deflate stream failed: " + ierr;
        return false;
    }
    const uint32_t want_crc = rd32(buf, buf.size() - 8);
    const uint32_t want_size = rd32(buf, buf.size() - 4);
    if (crc32_of(out) != want_crc ||
        (uint32_t)(out.size() & 0xFFFFFFFFu) != want_size) {
        skip = "gzip: CRC-32/size trailer mismatch";
        return false;
    }
    if (out.empty()) { skip = "gzip: empty payload"; return false; }
    if (std::memchr(out.data(), 0, std::min(out.size(), (size_t)kBinaryScan)) != nullptr) {
        skip = "gzip: inflated content is binary (only single text streams are searched; tar.gz is not parsed)";
        return false;
    }
    // Inner type from the name before ".gz" when there is one.
    const std::string stem = path.size() > 3 ? path.substr(0, path.size() - 3) : std::string();
    const std::string inner = ext_lower(stem);
    if (inner == "html" || inner == "htm") text = strip_markup(out, true);
    else if (inner == "xml" || inner == "svg") text = strip_markup(out, false);
    else text = out;
    if (text.empty()) { skip = "gzip: no text content"; return false; }
    if (text.size() > text_cap) text.resize((size_t)text_cap);
    return true;
}

// ----------------------------------------------------------------------- PDF
// Text-showing operators inside one content stream: "(...) Tj", "(...)'",
// "(...)\\"", "[(...) ...] TJ" and their <hex> forms, BT/ET regions only.
std::string pdf_text_ops(const std::string& s) {
    std::string out;
    auto emit = [&](const std::string& t) {
        if (t.empty()) return;
        if (!out.empty() && out.back() != '\n' && out.back() != ' ') out += ' ';
        out += t;
    };
    auto skip_ws = [&](size_t i) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t'))
            ++i;
        return i;
    };
    // Reads one (...) literal starting at s[i]=='('.
    auto read_literal = [&](size_t& i, std::string& str) {
        str.clear();
        int depth = 1;
        ++i;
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
                if (--depth == 0) return true;
                str += c;
                continue;
            }
            str += c;
        }
        return false;
    };
    // Reads one <hex> string starting at s[i]=='<'.
    auto read_hex = [&](size_t& i, std::string& str) {
        str.clear();
        ++i;
        int hi = -1;
        while (i < s.size()) {
            const char c = s[i++];
            if (c == '>') return true;
            int v;
            if (c >= '0' && c <= '9') v = c - '0';
            else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
            else if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
            else return false;
            if (hi < 0) hi = v;
            else { str += (char)((hi << 4) | v); hi = -1; }
        }
        return false;
    };
    // "BT" / "ET" as an operator token: delimiter before and after.
    auto token = [&](size_t i, const char* t) {
        const size_t len = std::strlen(t);
        if (i + len > s.size() || s.compare(i, len, t) != 0) return false;
        if (i > 0) {
            const char p = s[i - 1];
            if (p != ' ' && p != '\n' && p != '\r' && p != '\t' && p != '>' && p != ']')
                return false;
        }
        const char nx = i + len < s.size() ? s[i + len] : ' ';
        return nx == ' ' || nx == '\n' || nx == '\r' || nx == '\t' || nx == '/' || nx == '<';
    };

    bool in_text = false;
    size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        if (c == '(') {
            std::string str;
            size_t j = i;
            if (!read_literal(j, str)) break;   // truncated literal: stop
            i = j;
            const size_t k = skip_ws(i);
            if (in_text) {
                if (k + 1 < s.size() && s[k] == 'T' && s[k + 1] == 'j') {
                    emit(str);
                    i = k + 2;
                    continue;
                }
                if (k < s.size() && (s[k] == '\'' || s[k] == '"')) {
                    emit(str);
                    i = k + 1;
                    continue;
                }
            }
            continue;
        }
        if (c == '[') {
            std::string joined;
            size_t j = i + 1;
            while (j < s.size() && s[j] != ']') {
                if (s[j] == '(') {
                    std::string str;
                    size_t j2 = j;
                    if (!read_literal(j2, str)) { j = s.size(); break; }
                    joined += str;
                    j = j2;
                } else {
                    ++j;
                }
            }
            i = j < s.size() ? j + 1 : s.size();
            const size_t k = skip_ws(i);
            if (in_text && k + 1 < s.size() && s[k] == 'T' && s[k + 1] == 'J') emit(joined);
            continue;
        }
        if (c == '<' && i + 1 < s.size()) {
            std::string str;
            size_t j = i;
            if (!read_hex(j, str)) { i = j; continue; }
            i = j;
            const size_t k = skip_ws(i);
            if (in_text && k + 1 < s.size() && s[k] == 'T' && s[k + 1] == 'j') {
                emit(str);
                i = k + 2;
                continue;
            }
            continue;
        }
        if (!in_text && token(i, "BT")) { in_text = true; i += 2; continue; }
        if (in_text && token(i, "ET")) { in_text = false; out += '\n'; i += 2; continue; }
        ++i;
    }
    return out;
}

bool extract_pdf(const std::string& buf, std::string& text, std::string& skip,
                 uint64_t text_cap) {
    int streams = 0, decoded = 0;
    size_t pos = 0;
    while (text.size() < text_cap) {
        const size_t s = buf.find("stream", pos);
        if (s == std::string::npos) break;
        if (s >= 3 && buf.compare(s - 3, 3, "end") == 0) {   // "endstream"
            pos = s + 6;
            continue;
        }
        size_t d = s + 6;
        if (d < buf.size() && buf[d] == '\r') ++d;
        if (d < buf.size() && buf[d] == '\n') ++d;
        const size_t e = buf.find("endstream", d);
        if (e == std::string::npos) break;                   // truncated tail
        // PDF writers commonly put one EOL before "endstream". It is not part
        // of the stream payload, and leaving it in breaks the FlateDecode
        // adler32 trailer read, so trim a single trailing CR/LF (or CRLF).
        size_t data_end = e;
        if (data_end > d && buf[data_end - 1] == '\n') {
            --data_end;
            if (data_end > d && buf[data_end - 1] == '\r') --data_end;
        } else if (data_end > d && buf[data_end - 1] == '\r') {
            --data_end;
        }
        const std::string raw = buf.substr(d, data_end - d);
        pos = e + 9;

        size_t dict_at = s > kPdfDictWindow ? s - kPdfDictWindow : 0;
        // Never let the window reach back into the previous object: a plain
        // stream after a FlateDecode one would otherwise inherit its /Filter
        // and be skipped as undecodable.
        const size_t prev_endobj = buf.rfind("endobj", s);
        if (prev_endobj != std::string::npos && prev_endobj + 6 > dict_at)
            dict_at = prev_endobj + 6;
        const std::string dict = buf.substr(dict_at, s - dict_at);
        ++streams;

        std::string body;
        if (dict.find("/FlateDecode") != std::string::npos) {
            // zlib wrapper (RFC 1950): CM=8, CINFO <= 7, checksum folded.
            if (raw.size() >= 3 && (raw[0] & 0x0F) == 8 && (raw[0] >> 4) <= 7 &&
                ((((uint32_t)(unsigned char)raw[0] << 8) |
                  (uint32_t)(unsigned char)raw[1]) % 31u) == 0) {
                std::string out, ierr;
                if (zip_inflate_raw((const uint8_t*)raw.data() + 2, raw.size() - 2,
                                    out, kPartCap, ierr) &&
                    raw.size() >= 6) {
                    const uint32_t want =
                        ((uint32_t)(unsigned char)raw[raw.size() - 4] << 24) |
                        ((uint32_t)(unsigned char)raw[raw.size() - 3] << 16) |
                        ((uint32_t)(unsigned char)raw[raw.size() - 2] << 8) |
                        (uint32_t)(unsigned char)raw[raw.size() - 1];
                    if (adler32_of(out) == want) {
                        body = pdf_text_ops(out);
                        ++decoded;
                    }
                }
            }
        } else if (dict.find("/Filter") == std::string::npos) {
            body = pdf_text_ops(raw);   // an uncompressed content stream
            ++decoded;
        }

        if (!body.empty()) {
            if (text.size() + body.size() > text_cap) break;
            text += body;
        }
    }
    if (streams == 0) {
        skip = "pdf: no content streams found (not a text PDF)";
        return false;
    }
    if (decoded == 0) {
        skip = "pdf: " + std::to_string(streams) +
               " content stream(s), none decodable (unsupported filter or corrupt)";
        return false;
    }
    if (text.empty()) {
        skip = "pdf: no text operators found (likely a scanned or image PDF)";
        return false;
    }
    return true;
}

// ------------------------------------------------------------------- matcher
struct Matcher {
    bool use_regex = false;
    std::string needle;                 // folded, for the substring path
    std::unique_ptr<std::regex> re;     // compiled, for the regex path
};

void find_hits(const std::string& text, const Matcher& m, size_t cap,
               std::vector<std::pair<uint64_t, uint64_t>>& out) {
    if (cap == 0) return;
    if (m.use_regex && m.re) {
        const size_t len = std::min(text.size(), kRegexSubjectCap);
        try {
            // The subject is copied (bounded by kRegexSubjectCap) so the
            // iterator gets a real string range; a 4 MB worst case per file
            // is the price of keeping the regex path decodable.
            const std::string subj = text.substr(0, len);
            std::sregex_iterator it(subj.begin(), subj.end(), *m.re);
            const std::sregex_iterator end;
            for (; it != end && out.size() < cap; ++it)
                out.push_back({(uint64_t)std::max<long long>(0, (long long)it->position(0)),
                               (uint64_t)it->length(0)});
        } catch (const std::regex_error&) {
            // a runtime regex error on one file must not abort the query
        }
        return;
    }
    std::string hay = text;      // bounded by the read cap
    fold_in_place(hay);
    size_t pos = 0;
    while (out.size() < cap) {
        const size_t at = hay.find(m.needle, pos);
        if (at == std::string::npos) break;
        out.push_back({at, m.needle.size()});
        pos = at + m.needle.size();
    }
}

std::string make_excerpt(const std::string& text, size_t off, size_t len,
                         const ContentOptions& opt) {
    constexpr size_t kBefore = 64;
    const size_t start = off > kBefore ? off - kBefore : 0;
    size_t end = off + len + opt.max_excerpt;
    if (end > text.size()) end = text.size();
    std::string w = utf8_sanitize(text.substr(start, end - start));
    size_t b = 0, e = w.size();
    while (b < e && (w[b] == ' ' || w[b] == '\n' || w[b] == '\t')) ++b;
    while (e > b && (w[e - 1] == ' ' || w[e - 1] == '\n' || w[e - 1] == '\t')) --e;
    w = w.substr(b, e - b);
    if (start > 0) w = "..." + w;
    if (end < text.size()) w += "...";
    return w;
}

// --------------------------------------------------------------- bounded read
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

} // namespace

// ---------------------------------------------------------------- containment
bool content_path_inside_root(const std::string& path, const std::string& root) {
    if (root.empty() || path.empty()) return false;
    std::string r = root;
#if !defined(_WIN32)
    if (r.back() != '/') r += '/';
    if (path.size() <= r.size() || path.compare(0, r.size(), r) != 0) return false;
#else
    if (r.back() != '\\' && r.back() != '/') r += '\\';
    if (path.size() <= r.size()) return false;   // the root itself is not a file in it
    for (size_t i = 0; i < r.size(); ++i) {
        char a = path[i], b = r[i];
        if (a == '/') a = '\\';
        if (b == '/') b = '\\';
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
#endif
    // A ".." component is refused outright, matching the API's own path rules:
    // the lexical prefix test alone would accept "C:\root\a\..\..\evil.txt"
    // relative to "C:\root\a", and GetFullPathName would fold it outside.
    size_t comp = r.size();
    while (comp < path.size()) {
        size_t sep = path.find_first_of(VOLUNDEX_SEPS, comp);
        const size_t end = sep == std::string::npos ? path.size() : sep;
        if (end - comp == 2 && path[comp] == '.' && path[comp + 1] == '.') return false;
        if (sep == std::string::npos) break;
        comp = sep + 1;
    }
    return true;
}

// ------------------------------------------------------------------ the search
struct ContentSearch::Impl {
    // The result lives on the outer object (the API reads it directly); Impl
    // works on it through this reference, which is valid because `res` is
    // declared before `impl_` and therefore constructed first.
    ContentResult& res;
    ContentOptions opt;
    Matcher m;
    std::chrono::steady_clock::time_point deadline;

    explicit Impl(ContentResult& r) : res(r) {}

    void add_skip(const std::string& path, uint64_t size, int64_t mtime,
                  const std::string& reason) {
        if (res.rows.size() - res.matches >= opt.max_skips_listed) return;
        ContentRow r;
        r.path = path;
        r.size = size;
        r.mtime = mtime;
        r.skipped = true;
        r.reason = reason;
        res.rows.push_back(std::move(r));
    }

    void scan_buffer(const std::string& path, uint64_t size, int64_t mtime,
                     const std::string& bytes, bool partial) {
        if (res.budget_exhausted) return;
        ++res.files_seen;
        // The clock is read on the first file and then every 16: one
        // steady_clock::now() per file is noise, but a budget that never
        // looks at the clock is decoration.
        const bool sample = res.files_seen == 1 || (res.files_seen & 15u) == 0;
        if (sample && std::chrono::steady_clock::now() >= deadline) {
            res.budget_exhausted = true;
            return;
        }
        if (res.matches >= opt.limit) { res.truncated = true; return; }

        if (!opt.root.empty() && !content_path_inside_root(path, opt.root)) {
            add_skip(path, size, mtime, "path is outside the scan root");
            return;
        }
        const std::string ext = ext_lower(path);
        const Kind k = kind_of_ext(ext);
        // A caller-supplied extension filter narrows the search to those
        // extensions; anything else is ignored before it is opened.
        if (!opt.exts.empty() && !filter_names(ext, opt.exts)) return;
        if (k == Kind::Other) {
            if (filter_names(ext, opt.exts)) {
                if (known_unsupported_archive(ext))
                    add_skip(path, size, mtime,
                             "compressed archive format ." + ext +
                                 " is not searched (zip and gzip are decoded)");
                else
                    add_skip(path, size, mtime, "unsupported file type (." + ext + ")");
            }
            return;
        }
        if (size == 0) return;
        if (size > opt.max_file_bytes) {
            add_skip(path, size, mtime,
                     "too big: " + human_bytes(size) + " above the " +
                         human_bytes(opt.max_file_bytes) + " cap");
            return;
        }
        // OOXML and compressed archives need the tail of the file for their
        // central directory / trailer, so they are read whole or not at all;
        // the other kinds search a bounded prefix.
        if ((k == Kind::Ooxml || k == Kind::Zip || k == Kind::Gzip) &&
            size > opt.max_read_bytes) {
            add_skip(path, size, mtime,
                     "too big to read fully for " +
                         std::string(k == Kind::Ooxml ? "OOXML"
                                     : k == Kind::Zip ? "zip"
                                                      : "gzip") +
                         " extraction (cap " + human_bytes(opt.max_read_bytes) + ")");
            return;
        }
        if ((k == Kind::Text || k == Kind::Html) &&
            std::memchr(bytes.data(), 0, std::min(bytes.size(), (size_t)kBinaryScan)) != nullptr) {
            add_skip(path, size, mtime, "binary: NUL byte in the first 4 KB");
            return;
        }

        std::string text, skip;
        bool ok = true;
        switch (k) {
            case Kind::Text:
                text = bytes;
                break;
            case Kind::Html:
                text = strip_markup(bytes, true);
                break;
            case Kind::Ooxml:
                ok = extract_ooxml(bytes, ext, text, skip, opt.max_text_bytes);
                break;
            case Kind::Pdf:
                ok = extract_pdf(bytes, text, skip, opt.max_text_bytes);
                break;
            case Kind::Zip:
                ok = extract_zip(bytes, text, skip, opt.max_text_bytes);
                break;
            case Kind::Gzip:
                ok = extract_gzip(path, bytes, text, skip, opt.max_text_bytes);
                break;
            default:
                return;
        }
        if (!ok) { add_skip(path, size, mtime, skip); return; }
        if (text.empty()) return;

        ++res.files_read;
        std::vector<std::pair<uint64_t, uint64_t>> hits;
        find_hits(text, m, opt.max_hits_per_file, hits);
        for (const auto& h : hits) {
            if (res.matches >= opt.limit) { res.truncated = true; break; }
            ContentRow r;
            r.path = path;
            r.size = size;
            r.mtime = mtime;
            r.partial = partial;
            r.offset = h.first;
            r.excerpt = make_excerpt(text, (size_t)h.first, (size_t)h.second, opt);
            res.rows.push_back(std::move(r));
            ++res.matches;
        }
    }
};

ContentSearch::ContentSearch() : impl_(std::make_unique<Impl>(res)) {}
ContentSearch::~ContentSearch() = default;

bool ContentSearch::init(const ContentOptions& opt, std::string& err) {
    err.clear();
    impl_->opt = opt;
    impl_->res = ContentResult();
    if (opt.query.empty()) { err = "query is empty"; return false; }
    if (opt.regex) {
        // Validate with the query engine's own guards: the pattern becomes the
        // value of a `name:regex:` term, with the grammar characters escaped so
        // the engine sees exactly the pattern the caller sent. Its messages
        // (256-character cap, catastrophic-backtracking families, invalid
        // syntax) are then this route's messages, and cannot drift.
        std::string esc;
        esc.reserve(opt.query.size() + 8);
        for (char c : opt.query) {
            if (c == '\\' || c == ' ' || c == ',' || c == '(' || c == ')') esc += '\\';
            esc += c;
        }
        QueryError qe;
        if (!Query::compile("name:regex:" + esc, qe)) {
            err = qe.message;
            return false;
        }
        try {
            impl_->m.re = std::make_unique<std::regex>(opt.query, std::regex::ECMAScript);
        } catch (const std::regex_error&) {
            err = "invalid regular expression \"" + opt.query + '"';
            return false;
        }
        impl_->m.use_regex = true;
        impl_->m.needle.clear();
    } else {
        impl_->m.needle = fold_s(opt.query);
        impl_->m.re.reset();
        impl_->m.use_regex = false;
    }
    impl_->deadline = std::chrono::steady_clock::now() +
                      std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                          std::chrono::duration<double>(opt.time_budget_s));
    return true;
}

void ContentSearch::scan_file(const std::string& path, uint64_t size, int64_t mtime) {
    if (impl_->res.budget_exhausted || impl_->res.matches >= impl_->opt.limit) {
        if (impl_->res.matches >= impl_->opt.limit) impl_->res.truncated = true;
        return;
    }
    std::string bytes, rerr;
    bool truncated_read = false;
    if (!read_file_bounded(path, impl_->opt.max_read_bytes, bytes, truncated_read, rerr)) {
        impl_->add_skip(path, size, mtime, "read error: " + rerr);
        return;
    }
    impl_->scan_buffer(path, size, mtime, bytes, truncated_read);
}

void ContentSearch::scan_buffer(const std::string& path, uint64_t size, int64_t mtime,
                                const std::string& bytes, bool partial) {
    impl_->scan_buffer(path, size, mtime, bytes, partial);
}

bool ContentSearch::budget_exhausted() const {
    return impl_->res.budget_exhausted;
}

// ------------------------------------------------------------------- selftest
namespace {

// --- test-only fixed-Huffman deflater (RFC 1951), the shape of the one in
// zip.cpp's selftest, so fixtures can be real deflate streams.
struct TestDeflater {
    std::string bytes;
    uint32_t bit = 0;
    int nbits = 0;

    void put(uint32_t v, int n) {
        for (int i = 0; i < n; ++i) {
            bit |= ((v >> i) & 1u) << nbits;
            if (++nbits == 8) { bytes.push_back((char)bit); bit = 0; nbits = 0; }
        }
    }
    void code(uint32_t c, int n) {
        for (int i = n - 1; i >= 0; --i) put((c >> i) & 1u, 1);
    }
    void literal(uint8_t b) {
        if (b <= 143) code(0x30u + b, 8);
        else code(0x190u + (uint32_t)(b - 144), 9);
    }
    void end_block() { code(0, 7); }
    void flush() { if (nbits) { bytes.push_back((char)bit); bit = 0; nbits = 0; } }
};

std::string deflate_fixed(const std::string& data) {
    TestDeflater d;
    d.put(1, 1);
    d.put(1, 2);
    for (unsigned char c : data) d.literal(c);
    d.end_block();
    d.flush();
    return d.bytes;
}

// RFC 1950 wrapper: CMF/FLG pair whose checksum folds, raw deflate, adler32.
std::string zlib_wrap(const std::string& raw) {
    const std::string body = deflate_fixed(raw);
    std::string out;
    out.push_back((char)0x78);
    out.push_back((char)0x01);
    out += body;
    const uint32_t ad = adler32_of(raw);
    for (int i = 3; i >= 0; --i) out.push_back((char)((ad >> (8 * i)) & 0xFF));
    return out;
}

struct TestZipEntry {
    std::string name;
    std::string data;       // uncompressed payload
    bool deflate = false;
};

std::string build_test_zip(const std::vector<TestZipEntry>& in) {
    std::string out, cd;
    std::vector<uint64_t> offsets;
    auto put16 = [](std::string& s, uint16_t v) {
        s.push_back((char)(v & 0xFF));
        s.push_back((char)((v >> 8) & 0xFF));
    };
    auto put32 = [](std::string& s, uint32_t v) {
        for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
    };
    for (const TestZipEntry& e : in) {
        offsets.push_back(out.size());
        const std::string payload =
            e.deflate ? deflate_fixed(e.data) : e.data;
        put32(out, 0x04034b50u);
        put16(out, 20);
        put16(out, 0);
        put16(out, e.deflate ? 8 : 0);
        put16(out, 0);
        put16(out, 0x5A21);
        put32(out, crc32_of(e.data));
        put32(out, (uint32_t)payload.size());
        put32(out, (uint32_t)e.data.size());
        put16(out, (uint16_t)e.name.size());
        put16(out, 0);
        out += e.name;
        out += payload;
    }
    for (size_t i = 0; i < in.size(); ++i) {
        const TestZipEntry& e = in[i];
        const std::string payload = e.deflate ? deflate_fixed(e.data) : e.data;
        put32(cd, 0x02014b50u);
        put16(cd, 20);
        put16(cd, 20);
        put16(cd, 0);
        put16(cd, e.deflate ? 8 : 0);
        put16(cd, 0);
        put16(cd, 0x5A21);
        put32(cd, crc32_of(e.data));
        put32(cd, (uint32_t)payload.size());
        put32(cd, (uint32_t)e.data.size());
        put16(cd, (uint16_t)e.name.size());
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
    put16(out, (uint16_t)in.size());
    put16(out, (uint16_t)in.size());
    put32(out, (uint32_t)cd.size());
    put32(out, cd_off);
    put16(out, 0);
    return out;
}

// RFC 1952 single-member gzip fixture (header + fixed-Huffman deflate + CRC/size).
std::string build_test_gzip(const std::string& raw, bool corrupt_crc = false) {
    auto put32le = [](std::string& s, uint32_t v) {
        for (int i = 0; i < 4; ++i) s.push_back((char)((v >> (8 * i)) & 0xFF));
    };
    std::string out;
    out.push_back((char)0x1F);
    out.push_back((char)0x8B);
    out.push_back((char)0x08);
    out.push_back((char)0x00);
    out.append(4, '\0');            // mtime
    out.push_back((char)0x00);      // xfl
    out.push_back((char)0x03);      // OS: Unix
    out += deflate_fixed(raw);
    uint32_t crc = crc32_of(raw);
    if (corrupt_crc) crc ^= 1u;
    put32le(out, crc);
    put32le(out, (uint32_t)raw.size());
    return out;
}

} // namespace

bool content_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // ---- containment: case-insensitive, boundary-aware, root itself refused.
#if !defined(_WIN32)
    check("content/path-inside",
          content_path_inside_root("/root/a/b.txt", "/root") &&
              content_path_inside_root("/a.txt", "/") &&
              content_path_inside_root("/root/x\\y", "/root") &&
              !content_path_inside_root("/ROOT/x.md", "/root") &&
              !content_path_inside_root("/root2/a.txt", "/root") &&
              !content_path_inside_root("/root", "/root"),
          "");
    check("content/path-dotdot",
          !content_path_inside_root("/root/a/../b.txt", "/root") &&
              !content_path_inside_root("/root/a/../../evil.txt", "/root/a") &&
              content_path_inside_root("/root/..\\x", "/root"),
          "any .. component is refused; a name that contains a backslash is one component");
#else
    check("content/path-inside",
          content_path_inside_root("C:\\root\\a\\b.txt", "C:\\root") &&
              content_path_inside_root("C:/ROOT/x.md", "C:\\root") &&
              !content_path_inside_root("C:\\root2\\a.txt", "C:\\root") &&
              !content_path_inside_root("C:\\root", "C:\\root") &&
              !content_path_inside_root("D:\\root\\a.txt", "C:\\root"),
          "");
    // ".." is refused outright: a lexical prefix test alone would accept
    // "C:\root\a\..\..\evil.txt" against root "C:\root\a", and folding it
    // away would land outside.
    check("content/path-dotdot",
          !content_path_inside_root("C:\\root\\a\\..\\b.txt", "C:\\root") &&
              !content_path_inside_root("C:\\root\\a\\..\\..\\evil.txt", "C:\\root\\a"),
          "any .. component is refused");
#endif

    // ---- plain text: case-insensitive hit with the exact offset.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "QUICK";
        ContentSearch cs;
        std::string err;
        check("content/text-init", cs.init(o, err), err);
        const std::string body = "intake notes\nthe Quick Brown fox\nsecond line\n";
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "notes.txt", body.size(), 1700000000, body, false);
        const bool ok = cs.res.matches == 1 && cs.res.rows.size() == 1 &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].offset == body.find("Quick") &&
                        cs.res.rows[0].excerpt.find("uick") != std::string::npos &&
                        cs.res.rows[0].size == body.size();
        check("content/text-hit", ok,
              ok ? "offset=" + std::to_string(cs.res.rows[0].offset) : "no hit");
    }

    // ---- docx: a real container built in memory, deflated part, CRC verified.
    {
        const std::string doc_xml =
            "<?xml version=\"1.0\"?><w:document><w:body>"
            "<w:p><w:t>Project Falcon kickoff</w:t></w:p>"
            "<w:p><w:t>budget approved</w:t></w:p>"
            "</w:body></w:document>";
        const std::string docx = build_test_zip({
            {"[Content_Types].xml",
             "<?xml version=\"1.0\"?><Types/>", false},
            {"word/document.xml", doc_xml, true},
        });
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "falcon";
        ContentSearch cs;
        std::string err;
        check("content/docx-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "report.docx", docx.size(), 1700000100, docx, false);
        const bool ok = cs.res.matches == 1 && cs.res.rows.size() == 1 &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("Project Falcon kickoff") !=
                            std::string::npos &&
                        cs.res.rows[0].excerpt.find("<w:") == std::string::npos;
        check("content/docx-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty()
                                                 ? "no row"
                                                 : cs.res.rows[0].reason));

        // An ext filter that does not name the file's extension ignores it
        // even though docx is a supported kind.
        ContentOptions o_txt = o;
        o_txt.exts = {"txt"};
        ContentSearch cs_txt;
        check("content/ext-filter-init", cs_txt.init(o_txt, err), err);
        cs_txt.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "report.docx", docx.size(), 1700000100, docx, false);
        check("content/ext-filter", cs_txt.res.matches == 0 && cs_txt.res.rows.empty(),
              "docx not searched when ext=txt");
    }

    // ---- xlsx: sharedStrings is where cell text lives.
    {
        const std::string xlsx = build_test_zip({
            {"xl/workbook.xml", "<wb/>", false},
            {"xl/sharedStrings.xml",
             "<sst><si><t>Quarterly review draft</t></si></sst>", false},
        });
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "quarterly review";
        o.exts = {"xlsx"};
        ContentSearch cs;
        std::string err;
        check("content/xlsx-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "numbers.xlsx", xlsx.size(), 1700000200, xlsx, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("Quarterly review") !=
                            std::string::npos;
        check("content/xlsx-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty()
                                                 ? "no row"
                                                 : cs.res.rows[0].reason));
    }

    // ---- html: tags and entities are not text.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "fish & chips";
        ContentSearch cs;
        std::string err;
        check("content/html-init", cs.init(o, err), err);
        const std::string body =
            "<html><head><style>p{color:red}</style></head>"
            "<body><p>fish &amp; chips</p><p>caf&#233;</p></body></html>";
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "menu.html", body.size(), 1700000300, body, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("fish & chips") != std::string::npos &&
                        cs.res.rows[0].excerpt.find("color:red") == std::string::npos;
        check("content/html-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty()
                                                 ? "no row"
                                                 : cs.res.rows[0].reason));
    }

    // ---- pdf: one uncompressed and one FlateDecode stream, both read.
    {
        const std::string flat = "BT /F1 12 Tf (secret phrase) Tj ET\n";
        const std::string zl = zlib_wrap("BT (hidden treasure) Tj ET\n");
        const std::string flat2 = "BT (trailing plain phrase) Tj ET\n";
        std::string pdf = "%PDF-1.4\n";
        pdf += "1 0 obj\n<</Length " + std::to_string(flat.size()) + ">>\nstream\n";
        pdf += flat + "endstream\nendobj\n";
        pdf += "2 0 obj\n<</Length " + std::to_string(zl.size()) +
               "/Filter/FlateDecode>>\nstream\n";
        pdf += zl + "\nendstream\nendobj\n";
        pdf += "3 0 obj\n<</Length " + std::to_string(flat2.size()) + ">>\nstream\n";
        pdf += flat2 + "endstream\nendobj\n%%EOF\n";
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "treasure";
        ContentSearch cs;
        std::string err;
        check("content/pdf-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "scan.pdf", pdf.size(), 1700000400, pdf, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("hidden treasure") != std::string::npos;
        check("content/pdf-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty()
                                                 ? "no row"
                                                 : cs.res.rows[0].reason));
        // A plain stream after a FlateDecode one must not inherit its /Filter
        // from the previous object (dict window is object-bounded).
        ContentOptions o_plain = o;
        o_plain.query = "trailing plain";
        ContentSearch cs_plain;
        check("content/pdf-plain-after-flate-init", cs_plain.init(o_plain, err), err);
        cs_plain.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "scan.pdf", pdf.size(), 1700000400, pdf, false);
        const bool plain_ok = cs_plain.res.matches == 1 && !cs_plain.res.rows.empty() &&
                              !cs_plain.res.rows[0].skipped &&
                              cs_plain.res.rows[0].excerpt.find("trailing plain phrase") !=
                                  std::string::npos;
        check("content/pdf-plain-after-flate", plain_ok,
              plain_ok ? cs_plain.res.rows[0].excerpt
                       : (cs_plain.res.rows.empty() ? "no row" : cs_plain.res.rows[0].reason));
        // ...and the honest skip when nothing can be decoded.
        std::string bad_pdf = "%PDF-1.4\n1 0 obj\n<</Length 9/Filter/FlateDecode>>\nstream\n";
        bad_pdf += std::string("\x01\x02\x03\x04\x05\x06\x07\x08\x09", 9);
        bad_pdf += "endstream\nendobj\n%%EOF\n";
        ContentSearch cs2;
        check("content/pdf-init2", cs2.init(o, err), err);
        cs2.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "broken.pdf", bad_pdf.size(), 1700000500, bad_pdf, false);
        const bool skipped = cs2.res.matches == 0 && cs2.res.rows.size() == 1 &&
                             cs2.res.rows[0].skipped &&
                             cs2.res.rows[0].reason.find("none decodable") !=
                                 std::string::npos;
        check("content/pdf-undecodable-skip", skipped,
              skipped ? cs2.res.rows[0].reason : "matched garbage");
    }

    // ---- zip archive: deflated text entry is inflated; binary entry skipped.
    {
        const std::string archive = build_test_zip({
            {"notes/readme.txt", "archive secret phrase lives here\n", true},
            {"data/blob.bin", std::string("\x00\x01secret\x00junk", 13), true},
            {"meta/extra.xml", "<root><item>zip xml needle</item></root>", false},
        });
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "secret phrase";
        ContentSearch cs;
        std::string err;
        check("content/zip-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "bundle.zip", archive.size(), 1700000450, archive, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("archive secret phrase") != std::string::npos &&
                        cs.res.rows[0].excerpt.find("notes/readme.txt") != std::string::npos;
        check("content/zip-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty() ? "no row" : cs.res.rows[0].reason));

        ContentOptions o2 = o;
        o2.query = "zip xml needle";
        ContentSearch cs2;
        check("content/zip-xml-init", cs2.init(o2, err), err);
        cs2.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "bundle.zip", archive.size(), 1700000450, archive, false);
        const bool ok2 = cs2.res.matches == 1 && !cs2.res.rows.empty() &&
                         cs2.res.rows[0].excerpt.find("zip xml needle") != std::string::npos &&
                         cs2.res.rows[0].excerpt.find("<item>") == std::string::npos;
        check("content/zip-xml-stripped", ok2, ok2 ? cs2.res.rows[0].excerpt : "no stripped hit");

        // A zip holding only binary entries is skipped with a reason, not matched.
        const std::string binary_only = build_test_zip({
            {"only.bin", std::string("\x00\x01needle\x00", 9), true},
        });
        ContentSearch cs3;
        check("content/zip-bin-init", cs3.init(o, err), err);
        cs3.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "only.zip", binary_only.size(), 1700000451,
                        binary_only, false);
        const bool skipok = cs3.res.matches == 0 && cs3.res.rows.size() == 1 &&
                            cs3.res.rows[0].skipped &&
                            cs3.res.rows[0].reason.find("none carried text") != std::string::npos;
        check("content/zip-binary-skip", skipok,
              skipok ? cs3.res.rows[0].reason : "no skip row");
    }

    // ---- ODF (.odt): a zip whose content.xml is the readable part.
    {
        const std::string odt = build_test_zip({
            {"mimetype", "application/vnd.oasis.opendocument.text", false},
            {"content.xml", "<office:document><text:p>odf archive needle content</text:p></office:document>", true},
        });
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "archive needle";
        ContentSearch cs;
        std::string err;
        check("content/odt-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "notes.odt", odt.size(), 1700000460, odt, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("odf archive needle content") != std::string::npos;
        check("content/odt-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty() ? "no row" : cs.res.rows[0].reason));
    }

    // ---- gzip: single text stream, inflate + CRC verified; bad CRC is a skip.
    {
        const std::string raw = "gzip compressed needle text line\nsecond line\n";
        const std::string gz = build_test_gzip(raw);
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "compressed needle";
        ContentSearch cs;
        std::string err;
        check("content/gzip-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "compressed.txt.gz", gz.size(), 1700000470, gz, false);
        const bool ok = cs.res.matches == 1 && !cs.res.rows.empty() &&
                        !cs.res.rows[0].skipped &&
                        cs.res.rows[0].excerpt.find("gzip compressed needle") != std::string::npos;
        check("content/gzip-hit", ok,
              ok ? cs.res.rows[0].excerpt : (cs.res.rows.empty() ? "no row" : cs.res.rows[0].reason));

        const std::string bad = build_test_gzip(raw, true);
        ContentSearch cs2;
        check("content/gzip-bad-init", cs2.init(o, err), err);
        cs2.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "bad.txt.gz", bad.size(), 1700000471, bad, false);
        const bool skipok = cs2.res.matches == 0 && cs2.res.rows.size() == 1 &&
                            cs2.res.rows[0].skipped &&
                            cs2.res.rows[0].reason.find("CRC-32") != std::string::npos;
        check("content/gzip-crc-skip", skipok,
              skipok ? cs2.res.rows[0].reason : "bad CRC matched");
    }

    // ---- zip/gzip over the read cap are refused unread, like OOXML.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        o.max_read_bytes = 64;
        ContentSearch cs;
        std::string err;
        check("content/zip-cap-init", cs.init(o, err), err);
        const std::string archive = build_test_zip({{"a.txt", "needle", true}});
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "big.zip", 128, 1700000480, archive, true);
        const bool ok = cs.res.matches == 0 && cs.res.rows.size() == 1 &&
                        cs.res.rows[0].skipped &&
                        cs.res.rows[0].reason.find("too big to read fully for zip") !=
                            std::string::npos;
        check("content/zip-read-cap", ok,
              ok ? cs.res.rows[0].reason : "read past the cap");
        // ...and an archive format left out is refused by name, not searched raw.
        ContentOptions o2 = o;
        o2.max_read_bytes = 16ull << 20;
        o2.exts = {"7z"};
        ContentSearch cs2;
        check("content/7z-init", cs2.init(o2, err), err);
        cs2.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "pack.7z", 20, 1700000481, "needle 7z bytes", false);
        const bool skip7z = cs2.res.matches == 0 && cs2.res.rows.size() == 1 &&
                            cs2.res.rows[0].skipped &&
                            cs2.res.rows[0].reason.find("not searched") != std::string::npos;
        check("content/7z-refused-by-name", skip7z,
              skip7z ? cs2.res.rows[0].reason : "7z searched raw");
    }

    // ---- binary: a NUL byte in the first 4 KB refuses a text extension.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        ContentSearch cs;
        std::string err;
        check("content/binary-init", cs.init(o, err), err);
        std::string body = "text-like data with a needle inside\n";
        body.insert(8, 1, '\0');
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "db.txt", body.size(), 1700000600, body, false);
        const bool ok = cs.res.matches == 0 && cs.res.rows.size() == 1 &&
                        cs.res.rows[0].skipped &&
                        cs.res.rows[0].reason.find("binary") != std::string::npos;
        check("content/binary-skip", ok,
              ok ? cs.res.rows[0].reason : "matched a binary file");
    }

    // ---- too big: refused before a byte is read.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        o.max_file_bytes = 1024;
        ContentSearch cs;
        std::string err;
        check("content/big-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "huge.log", 64ull << 20, 1700000700,
                       std::string("needle"), false);
        const bool ok = cs.res.matches == 0 && cs.res.rows.size() == 1 &&
                        cs.res.rows[0].skipped &&
                        cs.res.rows[0].reason.find("too big") != std::string::npos;
        check("content/too-big-skip", ok,
              ok ? cs.res.rows[0].reason : "matched a huge file");
    }

    // ---- regex guards come from the query engine.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "(a+)+b";
        o.regex = true;
        ContentSearch cs;
        std::string err;
        const bool refused = !cs.init(o, err) &&
                             err.find("catastrophic") != std::string::npos;
        check("content/regex-guard-catastrophic", refused, err);
        ContentOptions o2 = o;
        o2.query = "a{2000}";
        ContentSearch cs2;
        err.clear();
        const bool refused2 = !cs2.init(o2, err) &&
                              err.find("repetition count") != std::string::npos;
        check("content/regex-guard-count", refused2, err);
        // ...and a guard-passing pattern really matches.
        ContentOptions o3 = o;
        o3.query = "[Ff]alcon|budget";
        ContentSearch cs3;
        err.clear();
        check("content/regex-init3", cs3.init(o3, err), err);
        const std::string body = "plain text about budget and the Falcon\n";
        cs3.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "p.txt", body.size(), 1700000800, body, false);
        check("content/regex-hit", cs3.res.matches == 2, "hits=" +
                                                               std::to_string(cs3.res.matches));
    }

    // ---- out-of-root refusal, through the same gate the API route uses.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        ContentSearch cs;
        std::string err;
        check("content/root-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot2" VOLUNDEX_SEP "note.txt", 10, 1700000900, "needle here", false);
        const bool ok = cs.res.matches == 0 && cs.res.rows.size() == 1 &&
                        cs.res.rows[0].skipped &&
                        cs.res.rows[0].reason.find("outside the scan root") !=
                            std::string::npos;
        check("content/out-of-root", ok,
              ok ? cs.res.rows[0].reason : "searched outside the root");
    }

    // ---- unsupported extensions: silent unless the caller asked for them.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        ContentSearch cs;
        std::string err;
        check("content/unsupported-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "app.exe", 100, 1700001000, "needle", false);
        check("content/unsupported-silent", cs.res.rows.empty(), "no row for an unasked type");
        ContentOptions o2 = o;
        o2.exts = {"exe"};
        ContentSearch cs2;
        check("content/unsupported-init2", cs2.init(o2, err), err);
        cs2.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "app.exe", 100, 1700001000, "needle", false);
        const bool ok = cs2.res.rows.size() == 1 && cs2.res.rows[0].skipped &&
                        cs2.res.rows[0].reason.find("unsupported") != std::string::npos;
        check("content/unsupported-reported", ok,
              ok ? cs2.res.rows[0].reason : "no row for an asked type");
    }

    // ---- the wall-clock budget stops the walk.
    {
        ContentOptions o;
        o.root = "C:" VOLUNDEX_SEP "scanroot";
        o.query = "needle";
        o.time_budget_s = 0.0;
        ContentSearch cs;
        std::string err;
        check("content/budget-init", cs.init(o, err), err);
        cs.scan_buffer("C:" VOLUNDEX_SEP "scanroot" VOLUNDEX_SEP "a.txt", 10, 1700001100, "needle here", false);
        check("content/budget-stop", cs.res.budget_exhausted && cs.res.rows.empty(),
              "budget exhausted before any read");
    }

    return all;
}

} // namespace volundex
