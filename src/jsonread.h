// Volundex - reads the JSON files a person or an administrator writes: profiles,
// settings, policies and saved searches
// SPDX-License-Identifier: Apache-2.0
//
// Strict where a typing mistake would otherwise pass unnoticed: a key that is
// there twice, a trailing comma and anything after the value are errors. Depth
// is limited so that a hostile file cannot exhaust the stack. `//` comments are
// allowed outside strings.
#pragma once
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace volundex {

struct JsonValue {
    enum Type { Null, Bool, Num, Str, Arr, Obj };
    Type type = Null;
    bool b = false;
    double num = 0;
    std::string s;
    std::vector<JsonValue> items;
    struct Member;       // a key, the byte offset it starts at, and its value
    std::vector<Member> keys;
    size_t offset = 0;   // byte offset where this value starts

    const JsonValue* find(const std::string& k) const;
};

struct JsonValue::Member {
    std::string name;
    size_t offset = 0;
    JsonValue value;
};

inline const JsonValue* JsonValue::find(const std::string& k) const {
    for (const Member& m : keys)
        if (m.name == k) return &m.value;
    return nullptr;
}

inline std::string json_kind(const JsonValue& v) {
    switch (v.type) {
        case JsonValue::Null: return "null";
        case JsonValue::Bool: return "true/false";
        case JsonValue::Num:  return "a number";
        case JsonValue::Str:  return "a string";
        case JsonValue::Arr:  return "an array";
        default:          return "an object";
    }
}

class JsonReader {
public:
    // Settings and policies report the byte an error is at, files written by hand
    // the line and column.
    enum class At { Byte, LineColumn };
    explicit JsonReader(const std::string& text, At at = At::Byte) : t_(text), at_(at) {}

    bool run(JsonValue& out) {
        if (!value(out, 0)) return false;
        skip();
        if (i_ < t_.size()) return fail("trailing characters after the JSON value");
        return true;
    }
    const std::string& err() const { return err_; }

private:
    const std::string& t_;
    At at_;
    size_t i_ = 0;
    std::string err_;

    bool fail(const std::string& msg) {
        if (err_.empty()) {
            char buf[80];
            if (at_ == At::Byte) {
                snprintf(buf, sizeof buf, "parse error at byte %zu: ", i_);
            } else {
                size_t line = 1, column = 1;
                for (size_t k = 0; k < i_ && k < t_.size(); ++k) {
                    if (t_[k] == '\n') { ++line; column = 1; } else { ++column; }
                }
                snprintf(buf, sizeof buf, "parse error at line %zu, column %zu: ", line, column);
            }
            err_ = std::string(buf) + msg;
        }
        return false;
    }
    static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
    void skip() {
        for (;;) {
            while (i_ < t_.size() && is_space(t_[i_])) ++i_;
            // `//` to end of line; JSON strings never reach skip().
            if (i_ + 1 < t_.size() && t_[i_] == '/' && t_[i_ + 1] == '/') {
                while (i_ < t_.size() && t_[i_] != '\n') ++i_;
                continue;
            }
            return;
        }
    }

    bool lit(const char* word, JsonValue& out) {
        for (const char* p = word; *p; ++p) {
            if (i_ >= t_.size() || t_[i_] != *p) return fail("invalid literal");
            ++i_;
        }
        out.type = strcmp(word, "true") == 0 || strcmp(word, "false") == 0
                       ? JsonValue::Bool : JsonValue::Null;
        if (out.type == JsonValue::Bool) out.b = word[0] == 't';
        return true;
    }

    void append_utf8(std::string& out, unsigned u) {
        if (u < 0x80) {
            out.push_back((char)u);
        } else if (u < 0x800) {
            out.push_back((char)(0xC0 | (u >> 6)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        } else if (u < 0x10000) {
            out.push_back((char)(0xE0 | (u >> 12)));
            out.push_back((char)(0x80 | ((u >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (u >> 18)));
            out.push_back((char)(0x80 | ((u >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((u >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (u & 0x3F)));
        }
    }

    bool hex4(unsigned& u) {
        u = 0;
        for (int k = 0; k < 4; ++k) {
            if (i_ >= t_.size()) return fail("truncated \\u escape");
            const char c = t_[i_];
            unsigned d;
            if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
            else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A' + 10);
            else return fail("bad \\u escape");
            u = u * 16 + d;
            ++i_;
        }
        return true;
    }

    bool string_(std::string& out) {
        ++i_;   // opening quote
        out.clear();
        for (;;) {
            if (i_ >= t_.size()) return fail("unterminated string");
            const char c = t_[i_];
            if (c == '"') { ++i_; return true; }
            if (c == '\\') {
                ++i_;
                if (i_ >= t_.size()) return fail("unterminated escape");
                const char e = t_[i_];
                ++i_;
                switch (e) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        unsigned u = 0;
                        if (!hex4(u)) return false;
                        if (u >= 0xD800 && u <= 0xDBFF) {
                            if (i_ + 1 < t_.size() && t_[i_] == '\\' && t_[i_ + 1] == 'u') {
                                ++i_;
                                unsigned lo = 0;
                                if (!hex4(lo)) return false;
                                if (lo < 0xDC00 || lo > 0xDFFF)
                                    return fail("unpaired surrogate in \\u escape");
                                u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                            } else {
                                return fail("unpaired surrogate in \\u escape");
                            }
                        } else if (u >= 0xDC00 && u <= 0xDFFF) {
                            return fail("unpaired surrogate in \\u escape");
                        }
                        append_utf8(out, u);
                        break;
                    }
                    default: return fail("invalid escape character");
                }
                continue;
            }
            if ((unsigned char)c < 0x20) return fail("control character in string");
            out += c;   // raw UTF-8 bytes pass through
            ++i_;
        }
    }

    bool number(JsonValue& out) {
        const size_t start = i_;
        if (i_ < t_.size() && t_[i_] == '-') ++i_;
        if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
            return fail("invalid number");
        while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        if (i_ < t_.size() && t_[i_] == '.') {
            ++i_;
            if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
                return fail("invalid number");
            while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        }
        if (i_ < t_.size() && (t_[i_] == 'e' || t_[i_] == 'E')) {
            ++i_;
            if (i_ < t_.size() && (t_[i_] == '+' || t_[i_] == '-')) ++i_;
            if (i_ >= t_.size() || !isdigit((unsigned char)t_[i_]))
                return fail("invalid number");
            while (i_ < t_.size() && isdigit((unsigned char)t_[i_])) ++i_;
        }
        out.type = JsonValue::Num;
        out.num = strtod(t_.c_str() + start, nullptr);
        return true;
    }

    static const int kMaxDepth = 64;

    bool value(JsonValue& out, int depth) {
        if (depth > kMaxDepth) return fail("structures nested too deeply");
        skip();
        out.offset = i_;
        if (i_ >= t_.size()) return fail("unexpected end of input");
        const char c = t_[i_];
        if (c == '{') return object(out, depth);
        if (c == '[') return array(out, depth);
        if (c == '"') {
            out.type = JsonValue::Str;
            return string_(out.s);
        }
        if (c == 't') return lit("true", out);
        if (c == 'f') return lit("false", out);
        if (c == 'n') return lit("null", out);
        if (c == '-' || isdigit((unsigned char)c)) return number(out);
        return fail("unexpected character");
    }

    bool object(JsonValue& out, int depth) {
        out.type = JsonValue::Obj;
        ++i_;   // '{'
        skip();
        if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
        for (;;) {
            skip();
            if (i_ >= t_.size() || t_[i_] != '"') return fail("expected a key string");
            const size_t key_off = i_;
            std::string k;
            if (!string_(k)) return false;
            if (out.find(k)) {
                i_ = key_off;
                return fail("duplicate key \"" + k + "\"");
            }
            skip();
            if (i_ >= t_.size() || t_[i_] != ':') return fail("expected ':' after a key");
            ++i_;
            JsonValue v;
            if (!value(v, depth + 1)) return false;
            out.keys.push_back({std::move(k), key_off, std::move(v)});
            skip();
            if (i_ < t_.size() && t_[i_] == ',') {
                ++i_;
                skip();
                if (i_ < t_.size() && t_[i_] == '}') return fail("trailing comma");
                continue;
            }
            if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
            return fail("expected ',' or '}'");
        }
    }

    bool array(JsonValue& out, int depth) {
        out.type = JsonValue::Arr;
        ++i_;   // '['
        skip();
        if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
        for (;;) {
            JsonValue v;
            if (!value(v, depth + 1)) return false;
            out.items.push_back(std::move(v));
            skip();
            if (i_ < t_.size() && t_[i_] == ',') {
                ++i_;
                skip();
                if (i_ < t_.size() && t_[i_] == ']') return fail("trailing comma");
                continue;
            }
            if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
            return fail("expected ',' or ']'");
        }
    }
};

} // namespace volundex
