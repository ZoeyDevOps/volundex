// Volundex - minimal streaming JSON writer
// SPDX-License-Identifier: Apache-2.0
#include "common.h"
#include <cstdio>

namespace volundex {

void Json::comma() {
    if (first_.empty()) return;
    // A key has just been written: the value must not be preceded by a comma.
    if (!out.empty() && out.back() == ':') return;
    if (!first_.back()) out.push_back(',');
    first_.back() = false;
}

Json& Json::obj() { comma(); out.push_back('{'); first_.push_back(true); return *this; }
Json& Json::arr() { comma(); out.push_back('['); first_.push_back(true); return *this; }
Json& Json::end_obj() { out.push_back('}'); if (!first_.empty()) first_.pop_back(); return *this; }
Json& Json::end_arr() { out.push_back(']'); if (!first_.empty()) first_.pop_back(); return *this; }

Json& Json::key(const std::string& k) {
    comma();
    out.push_back('"');
    out += esc(k);
    out += "\":";
    return *this;
}

std::string Json::esc(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            case '\b': o += "\\b"; break;
            case '\f': o += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\u%04x", c);
                    o += buf;
                } else {
                    o.push_back((char)c);
                }
        }
    }
    return o;
}

Json& Json::v(const std::string& s) { comma(); out.push_back('"'); out += esc(s); out.push_back('"'); return *this; }
Json& Json::v(const char* s) { return v(std::string(s ? s : "")); }
Json& Json::v(bool b) { comma(); out += b ? "true" : "false"; return *this; }
Json& Json::v(double d, int prec) {
    comma();
    char buf[64];
    if (d != d) { out += "null"; return *this; }          // NaN
    snprintf(buf, sizeof buf, "%.*f", prec, d);
    out += buf;
    return *this;
}
Json& Json::v(long long i) { comma(); char buf[32]; snprintf(buf, sizeof buf, "%lld", i); out += buf; return *this; }
Json& Json::v(unsigned long long i) { comma(); char buf[32]; snprintf(buf, sizeof buf, "%llu", i); out += buf; return *this; }
Json& Json::v_null() { comma(); out += "null"; return *this; }

} // namespace volundex
