// Volundex - XML snapshot I/O: read report.cpp's XML back into a tree
// SPDX-License-Identifier: Apache-2.0
//
// Writer: one thin wrapper over report_xml(), so a saved scan and an /export
// of the same options are byte-identical by construction and the schema has a
// single emitter it cannot drift from.
//
// Reader: a hand-written scanner over the bytes (no library, no dependencies).
// It accepts exactly the schema report_xml() emits, is tolerant of attribute
// order, quoting style, whitespace and comments, and strict about structure.
// Hostile input is met with refusals, not with resource exhaustion: DOCTYPEs
// and entity declarations are rejected outright (XXE, billion-laughs), nesting
// is capped at 4096, the element count at 20,000,000, and every parse error
// names the byte offset it stopped at.
#include "xmlio.h"
#include "snapshot.h"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace volundex {
namespace {

// ------------------------------------------------------------------- limits
constexpr size_t kMaxElements   = 20000000;   // element-count cap
constexpr size_t kMaxDepth      = 4096;       // element-nesting cap
constexpr size_t kMaxAttrBytes  = 1u << 20;   // one attribute value, decoded

bool is_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool name_start_c(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == ':';
}

bool name_char_c(char c) {
    return name_start_c(c) || (c >= '0' && c <= '9') || c == '-' || c == '.';
}

// UTF-8 -> UTF-16, rejecting invalid sequences instead of silently mapping
// them to U+FFFD (a reloaded tree must keep the names the scan saw).
bool utf8_to_wide_strict(const std::string& s, std::wstring& w) {
    w.clear();
    if (s.empty()) return true;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                      s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) return false;
    w.resize((size_t)n);
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                        s.data(), (int)s.size(), w.data(), n);
    return true;
}

void utf8_encode(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

// Days since 1970-01-01 for a proleptic-Gregorian date (Hinnant's algorithm).
// Used for UTC-suffixed timestamps so no platform timegm is needed.
int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

// ------------------------------------------------------------------- parser
// One attribute, value already entity-decoded. `off` is where the name starts,
// so errors can point at the exact attribute.
struct Attr {
    std::string name;
    std::string value;
    size_t      off = 0;
};

enum class El { volundex, meta, root, folder, file };

const char* el_name(El e) {
    switch (e) {
        case El::volundex: return "volundex";
        case El::meta:   return "meta";
        case El::root:   return "root";
        case El::folder: return "folder";
        case El::file:   return "file";
    }
    return "?";
}

bool has_non_ws(const std::string& s, size_t a, size_t b) {
    for (size_t i = a; i < b; ++i) if (!is_ws(s[i])) return true;
    return false;
}

// Digits only, overflow-checked; "" reads as 0.
bool u64_from(const std::string& v, uint64_t& out) {
    out = 0;
    for (char c : v) {
        if (c < '0' || c > '9') return false;
        const uint64_t d = (uint64_t)(c - '0');
        if (out > (UINT64_MAX - d) / 10) return false;
        out = out * 10 + d;
    }
    return true;
}

// "2024-01-02 03:04:05" (the writer's local-time form); "T" as the separator
// and a trailing "Z" / "+HH[:MM]" are also accepted. "-" and "" mean 0, which
// is what the writer emits for an unknown mtime. The local form is converted
// with mktime because the writer rendered it with localtime - the two are
// inverses, so a round trip keeps the second exactly.
bool iso_to_unix(const std::string& v, int64_t& out, bool& utc) {
    out = 0;
    utc = false;
    if (v.empty() || v == "-") return true;
    size_t i = 0;
    auto num = [&](int want, int& val) -> bool {
        int r = 0;
        for (int k = 0; k < want; ++k) {
            if (i >= v.size() || v[i] < '0' || v[i] > '9') return false;
            r = r * 10 + (v[i] - '0');
            ++i;
        }
        val = r;
        return true;
    };
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (!num(4, y)) return false;
    if (i >= v.size() || v[i] != '-') return false;
    ++i;
    if (!num(2, mo) || mo < 1 || mo > 12) return false;
    if (i >= v.size() || v[i] != '-') return false;
    ++i;
    if (!num(2, d) || d < 1 || d > 31) return false;
    if (i >= v.size() || (v[i] != 'T' && v[i] != 't' && v[i] != ' ')) return false;
    ++i;
    if (!num(2, h) || h > 23) return false;
    if (i >= v.size() || v[i] != ':') return false;
    ++i;
    if (!num(2, mi) || mi > 59) return false;
    if (i >= v.size() || v[i] != ':') return false;
    ++i;
    if (!num(2, se) || se > 60) return false;
    int64_t secs = (int64_t)h * 3600 + (int64_t)mi * 60 + se;
    // Optional fraction: read and drop, the writer never emits one.
    if (i < v.size() && v[i] == '.') {
        ++i;
        while (i < v.size() && v[i] >= '0' && v[i] <= '9') ++i;
    }
    int64_t offset = 0;
    if (i < v.size()) {
        if (v[i] == 'Z' || v[i] == 'z') {
            utc = true;
            ++i;
        } else if (v[i] == '+' || v[i] == '-') {
            utc = true;
            const int sign = v[i] == '-' ? -1 : 1;
            ++i;
            int oh = 0, om = 0;
            if (!num(2, oh) || oh > 23) return false;
            if (i < v.size() && v[i] == ':') ++i;
            if (i < v.size()) {
                if (!num(2, om) || om > 59) return false;
            }
            offset = sign * ((int64_t)oh * 3600 + (int64_t)om * 60);
        }
        // Trailing whitespace is tolerated; anything else is not.
        while (i < v.size() && is_ws(v[i])) ++i;
        if (i != v.size()) return false;
    }
    if (utc) {
        out = days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + secs - offset;
    } else {
        struct tm tmv;
        memset(&tmv, 0, sizeof tmv);
        tmv.tm_year = y - 1900;
        tmv.tm_mon = mo - 1;
        tmv.tm_mday = d;
        tmv.tm_hour = h;
        tmv.tm_min = mi;
        tmv.tm_sec = se;
        tmv.tm_isdst = -1;
        const time_t tt = mktime(&tmv);
        if (tt == (time_t)-1) return false;
        out = (int64_t)tt;
    }
    return true;
}

// Flag letters, the same alphabet attrs_of() writes (D R H S C P L M). Unknown
// letters are ignored so a future writer can add bits without breaking reads.
uint16_t flags_from_letters(const std::string& a) {
    uint16_t f = 0;
    for (char c : a) {
        switch (c) {
            case 'D': f |= NF_DIR; break;
            case 'R': f |= NF_REPARSE; break;
            case 'H': f |= NF_HIDDEN; break;
            case 'S': f |= NF_SYSTEM; break;
            case 'C': f |= NF_COMPRESSED; break;
            case 'P': f |= NF_SPARSE; break;
            case 'L': f |= NF_HARDLINK; break;
            case 'M': f |= NF_META; break;
            default: break;
        }
    }
    return f;
}

// The scanner. Everything runs through fail(), so the first error wins and
// every message carries the byte offset it stopped at.
struct XmlParser {
    const std::string& s;
    size_t p = 0;
    std::string& err;
    bool failed = false;

    explicit XmlParser(const std::string& doc, std::string& e) : s(doc), err(e) {}

    bool fail(size_t at, const std::string& msg) {
        if (!failed) {
            err = "XML parse error at byte " + std::to_string(at) + ": " + msg;
            failed = true;
        }
        return false;
    }

    bool decode_value(const std::string& raw, size_t voff, std::string& out) {
        out.clear();
        out.reserve(raw.size());
        for (size_t i = 0; i < raw.size();) {
            const char c = raw[i];
            if (c != '&') { out.push_back(c); ++i; continue; }
            const size_t semi = raw.find(';', i + 1);
            if (semi == std::string::npos)
                return fail(voff + i, "unterminated entity reference");
            const std::string ent = raw.substr(i + 1, semi - i - 1);
            if (ent == "amp")         out.push_back('&');
            else if (ent == "lt")     out.push_back('<');
            else if (ent == "gt")     out.push_back('>');
            else if (ent == "quot")   out.push_back('"');
            else if (ent == "apos")   out.push_back('\'');
            else if (!ent.empty() && ent[0] == '#') {
                const bool hex = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X');
                uint64_t cp = 0;
                for (size_t k = hex ? 2 : 1; k < ent.size(); ++k) {
                    const char d = ent[k];
                    unsigned v;
                    if (d >= '0' && d <= '9') v = (unsigned)(d - '0');
                    else if (hex && d >= 'a' && d <= 'f') v = (unsigned)(d - 'a' + 10);
                    else if (hex && d >= 'A' && d <= 'F') v = (unsigned)(d - 'A' + 10);
                    else return fail(voff + i, "bad character reference \"&" + ent + ";\"");
                    if (cp > 0x10FFFF) return fail(voff + i, "character reference out of range");
                    cp = cp * (hex ? 16u : 10u) + v;
                }
                if (cp == 0 || cp > 0x10FFFF)
                    return fail(voff + i, "character reference out of range");
                utf8_encode((uint32_t)cp, out);
            } else {
                // Named entities beyond the five predefined ones live in a
                // DTD, which is refused wholesale - this is the other half of
                // the billion-laughs refusal.
                return fail(voff + i, "unknown or undeclared entity \"&" + ent +
                                          ";\" (entity declarations are not allowed)");
            }
            i = semi + 1;
        }
        return true;
    }

    // Reads attributes up to '>' or '/>'; consumes the closing bracket.
    bool read_attributes(const std::string& tag, std::vector<Attr>& attrs, bool& self_close) {
        self_close = false;
        for (;;) {
            if (p >= s.size()) return fail(p, "unterminated <" + tag + "> tag");
            const char c = s[p];
            if (c == '>') { ++p; return true; }
            if (c == '/') {
                ++p;
                if (p >= s.size() || s[p] != '>')
                    return fail(p, "expected '>' after '/'");
                ++p;
                self_close = true;
                return true;
            }
            if (is_ws(c)) { ++p; continue; }
            const size_t an = p;
            while (p < s.size() && s[p] != '=' && !is_ws(s[p]) &&
                   s[p] != '/' && s[p] != '>' && s[p] != '"')
                ++p;
            if (an == p) return fail(p, "expected an attribute name in <" + tag + ">");
            const std::string aname = s.substr(an, p - an);
            while (p < s.size() && is_ws(s[p])) ++p;
            if (p >= s.size() || s[p] != '=')
                return fail(p, "expected '=' after attribute \"" + aname + "\"");
            ++p;
            while (p < s.size() && is_ws(s[p])) ++p;
            if (p >= s.size() || (s[p] != '"' && s[p] != '\''))
                return fail(p, "attribute \"" + aname + "\" must be quoted");
            const char q = s[p++];
            std::string raw;
            while (p < s.size() && s[p] != q) {
                if (s[p] == '<')
                    return fail(p, "attribute value of \"" + aname + "\" contains '<'");
                raw.push_back(s[p++]);
                if (raw.size() > kMaxAttrBytes)
                    return fail(p, "attribute value of \"" + aname + "\" is too long");
            }
            if (p >= s.size()) return fail(p, "unterminated attribute value");
            ++p;   // closing quote
            for (const Attr& a : attrs)
                if (a.name == aname)
                    return fail(an, "duplicate attribute \"" + aname + "\"");
            Attr a;
            a.name = aname;
            a.off = an;
            if (!decode_value(raw, an, a.value)) return false;
            attrs.push_back(std::move(a));
        }
    }

    const Attr* find(const std::vector<Attr>& attrs, const char* key) {
        for (const Attr& a : attrs) if (a.name == key) return &a;
        return nullptr;
    }

    bool attr_u64(const std::vector<Attr>& attrs, const char* key, uint64_t& out) {
        out = 0;
        const Attr* a = find(attrs, key);
        if (!a) return true;                        // absent: 0
        if (!u64_from(a->value, out))
            return fail(a->off, "attribute \"" + std::string(key) +
                                    "\" is not a non-negative integer");
        return true;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------
bool xml_write(const Tree& t, const XmlWriteOptions& o, std::string& out, std::string& err) {
    out.clear();
    err.clear();
    if (t.nodes.empty() || t.root >= t.nodes.size()) {
        err = "xml_write: tree has no root node";
        return false;
    }
    out = report_xml(t, o.meta, o.opts);
    if (out.empty()) {
        err = "xml_write: writer produced no output";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Reader
// ---------------------------------------------------------------------------
bool xml_read(const std::string& xml, Tree& t, std::string& err, XmlMeta* meta_out) {
    err.clear();
    if (meta_out) *meta_out = XmlMeta{};
    t.clear();

    XmlParser px(xml, err);
    size_t p = 0;
    if (xml.size() >= 3 && (unsigned char)xml[0] == 0xEF &&
        (unsigned char)xml[1] == 0xBB && (unsigned char)xml[2] == 0xBF)
        p = 3;   // UTF-8 byte-order mark, tolerated
    px.p = p;

    std::vector<El>     stack;
    std::vector<uint32_t> folders;   // node id per open <folder>, parallel to stack
    size_t    elements = 0;
    bool      meta_seen = false, root_seen = false, doc_done = false;
    XmlMeta   meta;
    // Writer-emitted `id` attributes carry the original arena index. Keeping
    // them lets a reloaded tree rebuild the exact row order a .volundex export
    // has (report.cpp xml_file/xml_folder write them; older/hand-written
    // documents without ids keep plain document order).
    std::vector<int64_t> raw_id;     // parsed node id -> original arena id, -1 = absent
    raw_id.push_back(0);             // the root is always arena index 0

    auto fail = [&](size_t at, const std::string& msg) { return px.fail(at, msg); };

    for (;;) {
        // Text run between tags: this schema only ever carries whitespace.
        const size_t text_start = px.p;
        while (px.p < xml.size() && xml[px.p] != '<') ++px.p;
        if (has_non_ws(xml, text_start, px.p))
            return fail(text_start, "unexpected text content outside elements");
        if (px.p >= xml.size()) break;

        // Comments and processing instructions (<?xml ...?>) are skipped.
        if (xml.compare(px.p, 4, "<!--") == 0) {
            const size_t e = xml.find("-->", px.p + 4);
            if (e == std::string::npos) return fail(px.p, "unterminated comment");
            px.p = e + 3;
            continue;
        }
        if (xml.compare(px.p, 2, "<?") == 0) {
            const size_t e = xml.find("?>", px.p + 2);
            if (e == std::string::npos) return fail(px.p, "unterminated processing instruction");
            px.p = e + 2;
            continue;
        }
        // Anything else starting "<!" is a DOCTYPE, an entity declaration or
        // CDATA - all refused. Entity declarations are the billion-laughs and
        // XXE vector, and this schema has no use for any of them.
        if (xml.compare(px.p, 2, "<!") == 0)
            return fail(px.p, "markup declaration refused (DOCTYPE/ENTITY/CDATA declarations are not allowed)");

        const bool end_tag = xml.compare(px.p, 2, "</") == 0;
        if (end_tag) px.p += 2;
        else ++px.p;
        if (px.p >= xml.size() || !name_start_c(xml[px.p]))
            return fail(px.p, end_tag ? "expected an element name after '</'"
                                      : "expected an element name after '<'");
        const size_t nstart = px.p;
        while (px.p < xml.size() && name_char_c(xml[px.p])) ++px.p;
        const std::string name = xml.substr(nstart, px.p - nstart);

        if (doc_done)
            return fail(nstart, "unexpected content after the document element");
        if (++elements > kMaxElements)
            return fail(nstart, "document holds more than 20000000 elements");
        if (!end_tag && stack.size() >= kMaxDepth)
            return fail(nstart, "nesting deeper than 4096 elements");

        if (end_tag) {
            while (px.p < xml.size() && is_ws(xml[px.p])) ++px.p;
            if (px.p >= xml.size() || xml[px.p] != '>')
                return fail(px.p, "expected '>' after </" + name + ">");
            ++px.p;
            if (stack.empty())
                return fail(nstart, "closing </" + name + "> with no open element");
            const El top = stack.back();
            if (name != el_name(top))
                return fail(nstart, "closing </" + name + "> does not match open <" +
                                        el_name(top) + ">");
            if (top == El::folder) folders.pop_back();
            stack.pop_back();
            if (stack.empty()) {
                // </volundex>: the document element closed. <meta> and <root>
                // are both required, in that order.
                if (!meta_seen) return fail(nstart, "document has no <meta> element");
                if (!root_seen) return fail(nstart, "document has no <root> element");
                doc_done = true;
            }
            continue;
        }

        // ------------------------------------------------------------ start tag
        El kind{};
        if (stack.empty()) {
            if (name != "volundex")
                return fail(nstart, "unexpected element <" + name + ">; expected <volundex>");
            kind = El::volundex;
        } else {
            switch (stack.back()) {
                case El::volundex:
                    if (name == "meta") {
                        if (meta_seen)
                            return fail(nstart, "duplicate <meta> element");
                        if (root_seen)
                            return fail(nstart, "<meta> must come before <root>");
                        kind = El::meta;
                    } else if (name == "root") {
                        if (root_seen) return fail(nstart, "duplicate <root> element");
                        kind = El::root;
                    } else {
                        return fail(nstart, "unexpected element <" + name +
                                                ">; expected <meta> or <root>");
                    }
                    break;
                case El::root:
                case El::folder:
                    if (name != "folder" && name != "file")
                        return fail(nstart, "unexpected element <" + name +
                                                ">; expected <folder> or <file>");
                    kind = name == "folder" ? El::folder : El::file;
                    break;
                case El::meta:
                    return fail(nstart, "<meta> cannot contain elements");
                case El::file:
                    return fail(nstart, "<file> cannot contain elements");
            }
        }

        std::vector<Attr> attrs;
        bool self_close = false;
        if (!px.read_attributes(name, attrs, self_close)) return false;

        // -------------------------------------------------- per-element handling
        if (kind == El::meta) {
            const Attr* ra = px.find(attrs, "root");
            if (!ra) return fail(nstart, "<meta> has no root attribute");
            if (ra->value.empty())
                return fail(ra->off, "<meta> root attribute is empty");
            meta.root = ra->value;
            // The scan root path becomes the tree root's name. It has to be
            // interned now, before any child name is appended to the blob.
            std::wstring wroot;
            if (!utf8_to_wide_strict(meta.root, wroot))
                return fail(ra->off, "<meta> root attribute is not valid UTF-8");
            t.names = wroot;
            t.nodes[t.root].name_off = 0;
            t.nodes[t.root].name_len = (uint32_t)t.names.size();
            t.nodes[t.root].flags |= NF_DIR;
            const Attr* e1 = px.find(attrs, "engine");
            if (e1) meta.engine = e1->value;
            const Attr* e2 = px.find(attrs, "host");
            if (e2) meta.host = e2->value;
            const Attr* e3 = px.find(attrs, "scope");
            if (e3) meta.scope = e3->value;
            const Attr* sc = px.find(attrs, "scanned");
            if (sc) {
                bool utc = false;
                if (!iso_to_unix(sc->value, meta.scanned_unix, utc))
                    return fail(sc->off, "attribute \"scanned\" is not an ISO 8601 timestamp");
            }
            const Attr* el = px.find(attrs, "elapsed_s");
            if (el) {
                if (el->value.empty()) {
                    meta.elapsed_s = 0;
                } else {
                    char* end = nullptr;
                    const double d = strtod(el->value.c_str(), &end);
                    if (end == el->value.c_str() || *end != '\0')
                        return fail(el->off, "attribute \"elapsed_s\" is not a number");
                    meta.elapsed_s = d;
                }
            }
            uint64_t v = 0;
            if (!px.attr_u64(attrs, "size", v)) return false;
            meta.size = v;
            if (!px.attr_u64(attrs, "allocated", v)) return false;
            meta.alloc = v;
            if (!px.attr_u64(attrs, "files", v)) return false;
            meta.files = v;
            if (!px.attr_u64(attrs, "folders", v)) return false;
            meta.dirs = v;
            meta_seen = true;
        } else if (kind == El::folder || kind == El::file) {
            const Attr* na = px.find(attrs, "name");
            if (!na) return fail(nstart, "<" + name + "> has no name attribute");
            std::wstring wname;
            if (!utf8_to_wide_strict(na->value, wname))
                return fail(na->off, "name attribute is not valid UTF-8");
            const Attr* la = px.find(attrs, "attrs");
            uint16_t flags = flags_from_letters(la ? la->value : std::string());
            // The element kind decides dir-ness, never the letters.
            if (kind == El::folder) flags |= NF_DIR;
            else flags &= (uint16_t)~NF_DIR;
            const uint32_t parent =
                stack.empty() || stack.back() == El::root ? t.root : folders.back();
            const uint32_t id = t.add_node(parent, wname.c_str(), wname.size(), flags);
            int64_t rid = -1;
            if (const Attr* ia = px.find(attrs, "id")) {
                uint64_t v = 0;
                if (!u64_from(ia->value, v) || v > 0x7FFFFFFFull)
                    return fail(ia->off, "attribute \"id\" is not a valid node index");
                rid = (int64_t)v;
            }
            raw_id.push_back(rid);
            if (kind == El::file) {
                Node& n = t.nodes[id];
                uint64_t v = 0;
                if (!px.attr_u64(attrs, "size", v)) return false;
                n.size = v;
                if (!px.attr_u64(attrs, "allocated", v)) return false;
                n.alloc = v;
            }
            if (const Attr* mo = px.find(attrs, "modified")) {
                bool utc = false;
                if (!iso_to_unix(mo->value, t.nodes[id].mtime, utc))
                    return fail(mo->off, "attribute \"modified\" is not an ISO 8601 timestamp");
            }
            if (!self_close) {
                folders.push_back(id);
                stack.push_back(kind);
            }
        } else if (kind == El::root) {
            root_seen = true;
        }

        // folder/file pushed themselves (with their node id) above; only the
        // container elements go onto the stack here.
        if (!self_close &&
            (kind == El::volundex || kind == El::meta || kind == El::root))
            stack.push_back(kind);
    }

    if (!doc_done)
        return fail(xml.size(), "unexpected end of document: " +
                                    std::to_string(stack.size()) + " element(s) still open");

    // Rebuild the arena in the original node order when every non-root node
    // carries a unique, parent-before-child `id` hint (report_xml always
    // writes one). This is what makes `export scan.xml --format csv`
    // byte-identical to `export scan.volundex --format csv` instead of merely
    // line-permuted. Documents without ids (hand-written, ElementTree) keep
    // document order.
    if (t.nodes.size() > 1 && raw_id.size() == t.nodes.size()) {
        bool ids_ok = true;
        std::vector<uint32_t> order;
        order.reserve(t.nodes.size() - 1);
        for (size_t i = 1; i < t.nodes.size(); ++i) {
            if (raw_id[i] <= 0) { ids_ok = false; break; }
            order.push_back((uint32_t)i);
        }
        if (ids_ok) {
            std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
                return raw_id[a] < raw_id[b];
            });
            std::vector<int64_t> seen;
            seen.reserve(order.size());
            for (uint32_t id : order) {
                if (!seen.empty() && seen.back() == raw_id[id]) { ids_ok = false; break; }
                seen.push_back(raw_id[id]);
                const uint32_t p = t.nodes[id].parent;
                const int64_t pr = p == t.root ? 0 : raw_id[p];
                if (pr >= raw_id[id]) { ids_ok = false; break; }
            }
        }
        if (ids_ok) {
            Tree nt;
            nt.clear();
            const std::wstring root_w = t.name_of(t.root);
            nt.names = root_w;
            nt.nodes[0].name_off = 0;
            nt.nodes[0].name_len = (uint32_t)root_w.size();
            nt.nodes[0].flags = t.nodes[0].flags | NF_DIR;
            std::vector<uint32_t> new_id(t.nodes.size(), Node::kNoNode);
            new_id[t.root] = 0;
            for (uint32_t old : order) {
                const Node& src = t.nodes[old];
                const std::wstring nm = t.name_of(old);
                uint32_t p = src.parent;
                while (p != t.root && new_id[p] == Node::kNoNode) p = t.nodes[p].parent;
                const uint32_t np = p == t.root ? 0 : new_id[p];
                const uint32_t nid = nt.add_node(np, nm.c_str(), nm.size(), src.flags);
                new_id[old] = nid;
                Node& dst = nt.nodes[nid];
                dst.size = src.size;
                dst.alloc = src.alloc;
                dst.files = src.files;
                dst.dirs = src.dirs;
                dst.mtime = src.mtime;
                dst.ctime = src.ctime;
                dst.errors = src.errors;
                dst.ads_streams = src.ads_streams;
                dst.link_count = src.link_count;
                dst.ads_bytes = src.ads_bytes;
                dst.comp_logical = src.comp_logical;
                dst.comp_alloc = src.comp_alloc;
                dst.comp_stored = src.comp_stored;
                dst.slack = src.slack;
            }
            t = std::move(nt);
        }
    }

    // Rollups are recomputed from the arena, which keeps a loaded tree
    // self-consistent even when the document was written scoped or cut at the
    // writer's depth limit. A document with no children has nothing to
    // recompute, so the <meta> totals are the tree totals.
    t.aggregate();
    if (t.nodes.size() == 1) {
        t.nodes[t.root].size  = meta.size;
        t.nodes[t.root].alloc = meta.alloc;
        t.nodes[t.root].files = meta.files;
        t.nodes[t.root].dirs  = meta.dirs;
    }
    if (meta_out) *meta_out = meta;
    return true;
}

// ---------------------------------------------------------------------------
// Selftest
// ---------------------------------------------------------------------------
bool xmlio_selftest(std::string& report) {
    bool all = true;
    auto add = [&](bool ok, const char* name, const std::string& detail) {
        report += ok ? "PASS " : "FAIL ";
        report += name;
        if (!detail.empty()) {
            report += ' ';
            report += detail;
        }
        report += '\n';
        if (!ok) all = false;
    };

    // Synthetic tree: folders, files, a name that needs escaping, flags that
    // only travel through the `attrs` letters, and mtimes away from any DST
    // transition so the local-time text round trips exactly.
    Tree t;
    const std::wstring root_name = L"C:" VOLUNDEX_LSEP L"xmlio-selftest";
    t.names.assign(root_name);
    t.nodes[t.root].name_len = (uint32_t)root_name.size();
    t.nodes[t.root].flags = NF_DIR;
    const uint32_t alpha = t.add_node(t.root, L"alpha", 5, NF_DIR | NF_HIDDEN);
    const uint32_t beta  = t.add_node(t.root, L"beta", 4, NF_DIR | NF_REPARSE);
    const uint32_t f1 = t.add_node(alpha, L"one.bin", 7, NF_COMPRESSED);
    const uint32_t f2 = t.add_node(beta, L"two.txt", 7, NF_SYSTEM);
    const uint32_t f3 = t.add_node(t.root, L"top.log", 7, NF_NONE);
    const uint32_t f4 = t.add_node(alpha, L"a&b<c>.txt", 9, NF_NONE);
    t.nodes[f1].size = 1u << 20;
    t.nodes[f1].alloc = 1u << 20;
    t.nodes[f1].mtime = 1700000000;
    t.nodes[f2].size = 4096;
    t.nodes[f2].alloc = 4096;
    t.nodes[f2].mtime = 1690000000;
    t.nodes[f3].size = 512;
    t.nodes[f3].alloc = 512;
    t.nodes[f3].mtime = 1600000000;
    t.nodes[f4].size = 77;
    t.nodes[f4].alloc = 4096;
    t.nodes[f4].mtime = 1700000100;
    t.aggregate();

    ReportMeta m;
    m.root = "C:" VOLUNDEX_SEP "xmlio-selftest";
    m.engine = "walk";
    m.host = "selftest";
    m.scanned_unix = 1700000000;
    m.elapsed_s = 0.5;

    // Path -> row map, because the reader's arena order follows document
    // order, which the sibling links reverse relative to node ids.
    struct Row {
        uint64_t size, alloc, files, dirs;
        int64_t mtime;
        uint16_t flags;
    };
    auto rows_of = [](const Tree& tr) {
        std::unordered_map<std::string, Row> mp;
        for (uint32_t i = 0; i < tr.nodes.size(); ++i) {
            const Node& n = tr.nodes[i];
            mp.emplace(tr.path_of(i),
                       Row{n.size, n.alloc, n.files, n.dirs, n.mtime, n.flags});
        }
        return mp;
    };
    auto same_rows = [](const std::unordered_map<std::string, Row>& a,
                        const std::unordered_map<std::string, Row>& b,
                        bool with_flags, std::string& why) {
        if (a.size() != b.size()) {
            why = "row count " + std::to_string(a.size()) + " vs " + std::to_string(b.size());
            for (const auto& kv : a) {
                if (b.find(kv.first) == b.end()) why += " [only-a " + kv.first + "]";
            }
            for (const auto& kv : b) {
                if (a.find(kv.first) == a.end()) why += " [only-b " + kv.first + "]";
            }
            return false;
        }
        for (const auto& kv : a) {
            auto it = b.find(kv.first);
            if (it == b.end()) {
                why = "missing path " + kv.first;
                return false;
            }
            const Row& x = kv.second;
            const Row& y = it->second;
            char buf[256];
            if (x.size != y.size || x.alloc != y.alloc || x.files != y.files ||
                x.dirs != y.dirs || x.mtime != y.mtime) {
                snprintf(buf, sizeof buf,
                         "%s size %llu/%llu alloc %llu/%llu files %llu/%llu dirs %llu/%llu mtime %lld/%lld",
                         kv.first.c_str(),
                         (unsigned long long)x.size, (unsigned long long)y.size,
                         (unsigned long long)x.alloc, (unsigned long long)y.alloc,
                         (unsigned long long)x.files, (unsigned long long)y.files,
                         (unsigned long long)x.dirs, (unsigned long long)y.dirs,
                         (long long)x.mtime, (long long)y.mtime);
                why = buf;
                return false;
            }
            // Without the attrs column the writer can only carry dir-ness;
            // with it, every flag letter must survive too.
            const bool same_f = with_flags ? x.flags == y.flags
                                           : ((x.flags & NF_DIR) != 0) ==
                                                 ((y.flags & NF_DIR) != 0);
            if (!same_f) {
                snprintf(buf, sizeof buf, "%s flags %04x/%04x", kv.first.c_str(),
                         (unsigned)x.flags, (unsigned)y.flags);
                why = buf;
                return false;
            }
        }
        return true;
    };

    const std::string meta_xml =
        "<volundex product=\"Volundex\" version=\"1.0.0\">\n"
        "<meta root=\"C:" VOLUNDEX_SEP "xmlio-selftest\" engine=\"walk\" host=\"selftest\" "
        "scanned=\"2023-11-14 23:13:20\" elapsed_s=\"0.500\" size=\"1053261\" "
        "allocated=\"1057280\" files=\"4\" folders=\"2\"/>\n"
        "<root>\n";

    // ---- round trip: xml_write -> xml_read, default columns (sizes, names,
    // mtimes, dir-ness) and then with the attrs column (full flags).
    {
        XmlWriteOptions wo;
        wo.meta = m;
        std::string xml, werr, rerr, why;
        Tree back;
        XmlMeta lm;
        bool ok = xml_write(t, wo, xml, werr) && werr.empty();
        ok = ok && xml_read(xml, back, rerr, &lm) && rerr.empty();
        ok = ok && back.node_count() == t.node_count();
        ok = ok && lm.root == m.root && lm.engine == "walk" && lm.size == t.nodes[t.root].size &&
             lm.files == t.nodes[t.root].files;
        ok = ok && same_rows(rows_of(t), rows_of(back), false, why);
        add(ok, "xmlio/roundtrip",
            "nodes=" + std::to_string(back.node_count()) + " bytes=" +
                std::to_string(xml.size()) + (ok ? std::string() : " " + why));

        // Same tree plus the flags only the attrs letters can carry: a
        // hardlink second name (its bytes roll up to zero, which aggregate()
        // must reproduce) and an NTFS metafile. The tokens are the selector
        // spellings (alloc/mtime), not the XML attribute spellings.
        Tree t2 = t;
        t2.nodes[alpha].flags = NF_DIR | NF_HIDDEN;   // unchanged, for clarity
        const uint32_t alias = t2.add_node(alpha, L"alias.log", 9, NF_HARDLINK);
        t2.nodes[alias].size = 999;
        t2.nodes[alias].alloc = 999;
        t2.add_node(t2.root, L"$mft", 4, NF_META);
        // A copied tree carries the root's rollups; aggregate() only resets
        // nodes 1..n, so the root must be zeroed first or totals double.
        t2.nodes[t2.root].size = 0;
        t2.nodes[t2.root].alloc = 0;
        t2.nodes[t2.root].files = 0;
        t2.nodes[t2.root].dirs = 0;
        t2.nodes[t2.root].mtime = 0;
        t2.aggregate();

        wo.opts.columns = {"name", "attrs", "size", "alloc", "mtime"};
        std::string xml2;
        Tree back2;
        ok = xml_write(t2, wo, xml2, werr) && xml_read(xml2, back2, rerr) &&
             back2.node_count() == t2.node_count() &&
             same_rows(rows_of(t2), rows_of(back2), true, why);
        add(ok, "xmlio/roundtrip-flags",
            ok ? "flags carried through attrs letters" : why);

        // The shipped writer, not xml_write: proves the reader accepts
        // report.cpp's schema exactly.
        std::string rep = report_xml(t, m, ReportOptions{});
        Tree back3;
        ok = !rep.empty() && xml_read(rep, back3, rerr) &&
             back3.node_count() == t.node_count() &&
             same_rows(rows_of(t), rows_of(back3), false, why);
        add(ok, "xmlio/report-xml-reader",
            ok ? "reads report_xml() output byte-for-byte" : why);

        // Reload-and-compare: a report written by the current writer carries
        // `id` hints, so the reloaded arena is in the original node order and
        // the CSV render is byte-identical to the pre-save one (not merely the
        // same rows permuted). Re-exporting the reloaded tree is stable too.
        {
            std::string r = report_xml(t, m, ReportOptions{});
            Tree reloaded;
            std::string rerr;
            const bool read_ok = xml_read(r, reloaded, rerr);
            const std::string csv_before = report_csv(t, m, ReportOptions{});
            const std::string csv_after = report_csv(reloaded, m, ReportOptions{});
            const std::string xml_again = read_ok ? report_xml(reloaded, m, ReportOptions{}) : std::string();
            const bool order_ok = read_ok && !csv_before.empty() && csv_before == csv_after;
            add(order_ok, "xmlio/reload-csv-identical",
                order_ok ? "bytes=" + std::to_string(csv_before.size())
                         : (rerr.empty() ? "CSV row order or bytes differ after reload" : rerr));
            const bool stable = order_ok && xml_again == r;
            add(stable, "xmlio/reload-xml-stable",
                stable ? "re-export byte-identical" : "re-export differs after reload");
        }

        // Diffability: two loaded trees feed snapshot_diff() unchanged. The
        // file that grew and its enclosing folder must both be reported.
        Tree a, b;
        std::string e1, e2;
        XmlMeta ma, mb;
        ReportMeta m2 = m;
        m2.scanned_unix = 1700000100;
        Tree later = t;
        later.nodes[f1].size += 1000;
        later.aggregate();
        const std::string xa = report_xml(t, m, ReportOptions{});
        const std::string xb = report_xml(later, m2, ReportOptions{});
        const bool loaded = xml_read(xa, a, e1, &ma) && xml_read(xb, b, e2, &mb);
        bool diff_ok = loaded && !a.nodes.empty() && !b.nodes.empty();
        if (diff_ok) {
            const std::vector<DiffEntry> d = snapshot_diff(a, b, 10);
            diff_ok = d.size() == 2 && d[1].path == d[0].path + VOLUNDEX_SEP "one.bin" &&
                      d[1].to == d[1].from + 1000 &&
                      d[0].path == "C:" VOLUNDEX_SEP "xmlio-selftest" VOLUNDEX_SEP "alpha" &&
                      d[0].from == (1u << 20) + 77 &&
                      d[0].to == (1u << 20) + 77 + 1000;
        }
        add(diff_ok, "xmlio/diff-loaded", "snapshot_diff over two loaded scans");
    }

    // ---- entity and DTD refusal (XXE / billion laughs)
    {
        struct Bad {
            const char* label;
            std::string doc;
        };
        const std::vector<Bad> bad = {
            {"doctype",
             "<?xml version=\"1.0\"?>\n"
             "<!DOCTYPE volundex [<!ENTITY a \"b\">]>\n" + meta_xml},
            {"billion-laughs",
             "<?xml version=\"1.0\"?>\n"
             "<!DOCTYPE volundex [\n"
             "<!ENTITY a \"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\">\n"
             "<!ENTITY b \"&a;&a;&a;&a;&a;&a;&a;&a;&a;&a;\">\n"
             "<!ENTITY c \"&b;&b;&b;&b;&b;&b;&b;&b;&b;&b;\">\n"
             "]>\n" + meta_xml},
            {"bare-entity",
             "<?xml version=\"1.0\"?>\n"
             "<!ENTITY a \"b\">\n" + meta_xml},
            {"undeclared-ref",
             "<?xml version=\"1.0\"?>\n" +
                 meta_xml.substr(0, meta_xml.find("<root>")) +
                 "<root><folder name=\"&xxe;\"/></root></volundex>\n"},
        };
        for (const Bad& b : bad) {
            std::string err;
            Tree back;
            const bool refused = !xml_read(b.doc, back, err) &&
                                 err.find("byte ") != std::string::npos;
            add(refused, (std::string("xmlio/refuse-") + b.label).c_str(),
                refused ? "refused" : err);
        }
    }

    // ---- nesting depth cap
    {
        std::string doc = "<?xml version=\"1.0\"?>\n" + meta_xml;
        constexpr int kDeep = 5000;
        for (int i = 0; i < kDeep; ++i) doc += "<folder name=\"d\">\n";
        for (int i = 0; i < kDeep; ++i) doc += "</folder>\n";
        doc += "</root>\n</volundex>\n";
        std::string err;
        Tree back;
        const bool refused = !xml_read(doc, back, err) &&
                             err.find("deeper than 4096") != std::string::npos &&
                             err.find("byte ") != std::string::npos;
        add(refused, "xmlio/depth-cap", refused ? "refused" : err);
    }

    // ---- truncated document
    {
        std::string xml;
        XmlWriteOptions wo;
        wo.meta = m;
        std::string werr;
        xml_write(t, wo, xml, werr);
        std::string cut = xml.substr(0, xml.size() / 2);
        std::string err;
        Tree back;
        const bool refused = !xml_read(cut, back, err) &&
                             err.find("byte ") != std::string::npos;
        add(refused, "xmlio/truncated",
            refused ? ("cut at " + std::to_string(cut.size()) + " of " +
                       std::to_string(xml.size()) + " bytes")
                    : err);
    }

    // ---- attribute order shuffled
    {
        std::string xml;
        XmlWriteOptions wo;
        wo.meta = m;
        std::string werr;
        xml_write(t, wo, xml, werr);
        const size_t tag = xml.find("<folder ");
        bool shuffled = tag != std::string::npos;
        std::string shuffled_xml = xml;
        if (shuffled) {
            const size_t end = xml.find('>', tag);
            const std::string body = xml.substr(tag + 8, end - tag - 8);
            // Split on spaces outside quotes: a modified timestamp carries a
            // space inside its quoted value.
            std::vector<std::string> parts;
            {
                std::string cur;
                bool in_q = false;
                for (char c : body) {
                    if (c == '"') in_q = !in_q;
                    if (c == ' ' && !in_q) {
                        if (!cur.empty()) parts.push_back(cur);
                        cur.clear();
                    } else {
                        cur.push_back(c);
                    }
                }
                if (!cur.empty()) parts.push_back(cur);
            }
            if (parts.size() >= 2) {
                // Last attribute moves to the front.
                std::vector<std::string> rot;
                rot.push_back(parts.back());
                for (size_t k = 0; k + 1 < parts.size(); ++k) rot.push_back(parts[k]);
                std::string rebuilt;
                for (size_t k = 0; k < rot.size(); ++k) {
                    if (k) rebuilt += ' ';
                    rebuilt += rot[k];
                }
                shuffled_xml = xml.substr(0, tag + 8) + rebuilt +
                               xml.substr(end);
                shuffled = shuffled_xml != xml;
            } else {
                shuffled = false;
            }
        }
        std::string err, why;
        Tree back;
        const bool ok = shuffled && xml_read(shuffled_xml, back, err) &&
                        back.node_count() == t.node_count() &&
                        same_rows(rows_of(t), rows_of(back), false, why);
        add(ok, "xmlio/attr-order",
            ok ? "same tree from reordered attributes" : (err.empty() ? why : err));
    }

    // ---- structure strictness: an unknown element inside <root>
    {
        const std::string doc = meta_xml + "<weird name=\"x\"/>\n</root>\n</volundex>\n";
        std::string err;
        Tree back;
        const bool refused = !xml_read(doc, back, err) &&
                             err.find("unexpected element <weird>") != std::string::npos &&
                             err.find("byte ") != std::string::npos;
        add(refused, "xmlio/strict-element", refused ? "refused" : err);
    }

    return all;
}

} // namespace volundex
