// Volundex - regular expressions that always finish
// SPDX-License-Identifier: Apache-2.0
//
// The pattern becomes a list of small steps. A search keeps the set of steps the
// text so far can lead to, in order of preference, and moves all of them one
// character further at a time. A step is in the set at most once, which is what
// bounds the work.
#include "pattern.h"

#include <algorithm>
#include <chrono>

namespace volundex {
namespace {

constexpr size_t kMaxSteps = 2000;    // after {n,m} is written out
constexpr int kMaxNesting = 50;
constexpr uint32_t kMaxRepeat = 1000;
constexpr uint32_t kLastChar = 0x10FFFF;

// One character. A byte that is not UTF-8 is a character of its own, outside the
// range of real ones, so it never equals anything a pattern can say.
uint32_t next_char(const char* s, size_t len, size_t& at) {
    const auto b = [&](size_t i) { return (uint8_t)s[i]; };
    const uint8_t c = b(at);
    size_t n = c < 0x80 ? 1 : c >= 0xC2 && c <= 0xDF ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (n == 1) { ++at; return c; }
    if (n != 0 && at + n <= len) {
        uint32_t v = c & (0xFFu >> (n + 1));
        size_t i = 1;
        for (; i < n && (b(at + i) & 0xC0) == 0x80; ++i) v = (v << 6) | (b(at + i) & 0x3Fu);
        if (i == n && v >= (n == 2 ? 0x80u : n == 3 ? 0x800u : 0x10000u) && v <= kLastChar) {
            at += n;
            return v;
        }
    }
    ++at;
    return 0x200000u + c;
}

bool word_char(uint32_t c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
bool line_end(uint32_t c) { return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029; }

using Ranges = std::vector<std::pair<uint32_t, uint32_t>>;
const Ranges kDigit = {{'0', '9'}};
const Ranges kWord = {{'0', '9'}, {'A', 'Z'}, {'_', '_'}, {'a', 'z'}};
const Ranges kSpace = {{9, 13}, {' ', ' '}, {0xA0, 0xA0}, {0x1680, 0x1680}, {0x2000, 0x200A},
                       {0x2028, 0x2029}, {0x202F, 0x202F}, {0x205F, 0x205F}, {0x3000, 0x3000}, {0xFEFF, 0xFEFF}};

Ranges other(const Ranges& in) {   // everything else
    Ranges out;
    uint32_t from = 0;
    for (const auto& r : in) {
        if (r.first > from) out.push_back({from, r.first - 1});
        from = r.second + 1;
    }
    if (from <= kLastChar) out.push_back({from, kLastChar});
    return out;
}

} // namespace

bool Pattern::Set::has(uint32_t c) const {
    if (c < 128) return ((ascii[c >> 6] >> (c & 63)) & 1u) != 0;
    const auto it = std::upper_bound(ranges.begin(), ranges.end(), c,
                                     [](uint32_t v, const std::pair<uint32_t, uint32_t>& r) { return v < r.first; });
    return (it != ranges.begin() && c <= std::prev(it)->second) != negated;
}

void Pattern::Set::close() {
    std::sort(ranges.begin(), ranges.end());
    std::vector<std::pair<uint32_t, uint32_t>> joined;
    for (const auto& r : ranges) {
        if (!joined.empty() && r.first <= joined.back().second + 1)
            joined.back().second = std::max(joined.back().second, r.second);
        else
            joined.push_back(r);
    }
    ranges.swap(joined);
    for (const auto& r : ranges)
        for (uint32_t c = r.first; c <= r.second && c < 128; ++c) ascii[c >> 6] |= 1ull << (c & 63);
    if (negated) {
        ascii[0] = ~ascii[0];
        ascii[1] = ~ascii[1];
    }
}

// Reads the pattern into a tree, then writes the steps.
class PatternParser {
public:
    PatternParser(const std::string& s, Pattern& out, std::string& err) : s_(s), p_(out), err_(err) {}

    bool run() {
        const int top = either(0);
        if (top < 0) return false;
        if (at_ < s_.size()) return fail("a ) without its (");
        if (!write(top)) return false;
        step(Pattern::Op::Match);
        return p_.steps_.size() <= kMaxSteps || fail("the pattern is too large");
    }

private:
    enum class Kind { Empty, One, Both, Either, Repeat };
    struct Item {
        Kind kind = Kind::Empty;
        Pattern::Step one;           // One
        int a = -1, b = -1;          // Both, Either; Repeat uses a
        uint32_t min = 0, max = 0;   // Repeat; max 0 = no limit
        bool shortest = false;
    };

    bool fail(const char* why) {
        if (err_.empty()) err_ = why;
        return false;
    }
    int no(const char* why) { fail(why); return -1; }
    int put(Item i) { items_.push_back(i); return (int)items_.size() - 1; }
    int one(Pattern::Op op, uint32_t x = 0) {
        Item i;
        i.kind = Kind::One;
        i.one.op = op;
        i.one.x = x;
        return put(i);
    }
    int pair(Kind k, int a, int b) {
        Item i;
        i.kind = k;
        i.a = a;
        i.b = b;
        return put(i);
    }
    int set(Ranges r, bool negated) {
        Pattern::Set st;
        st.ranges = std::move(r);
        st.negated = negated;
        st.close();
        p_.sets_.push_back(std::move(st));
        return one(Pattern::Op::Set, (uint32_t)p_.sets_.size() - 1);
    }
    bool more() const { return at_ < s_.size(); }
    char peek(size_t n = 0) const { return at_ + n < s_.size() ? s_[at_ + n] : '\0'; }

    int either(int nesting) {
        if (nesting > kMaxNesting) return no("the groups are nested too deeply");
        // A list, joined at the end into a balanced tree: a pattern with many
        // parts must not become a deep one.
        std::vector<int> all;
        for (;;) {
            const int a = sequence(nesting);
            if (a < 0) return -1;
            all.push_back(a);
            if (peek() != '|' || !more()) break;
            ++at_;
        }
        return join(Kind::Either, all, 0, all.size());
    }
    int sequence(int nesting) {
        std::vector<int> all;
        while (more() && peek() != '|' && peek() != ')') {
            const int a = repeated(nesting);
            if (a < 0) return -1;
            all.push_back(a);
        }
        return all.empty() ? put(Item{}) : join(Kind::Both, all, 0, all.size());
    }
    int join(Kind k, const std::vector<int>& all, size_t from, size_t to) {
        if (to - from == 1) return all[from];
        const size_t mid = from + (to - from) / 2;
        const int a = join(k, all, from, mid);
        return pair(k, a, join(k, all, mid, to));
    }

    bool number(uint32_t& v) {
        if (peek() < '0' || peek() > '9') return false;
        v = 0;
        while (peek() >= '0' && peek() <= '9') v = std::min<uint32_t>(kMaxRepeat + 1, v * 10 + (uint32_t)(s_[at_++] - '0'));
        return true;
    }

    int repeated(int nesting) {
        const char first = peek();
        if (first == '*' || first == '+' || first == '?') return no("nothing to repeat");
        int a = atom(nesting);
        if (a < 0) return -1;
        Item r;
        r.kind = Kind::Repeat;
        const char c = more() ? peek() : '\0';
        if (c == '*') { ++at_; }
        else if (c == '+') { ++at_; r.min = 1; }
        else if (c == '?') { ++at_; r.max = 1; }
        else if (c == '{') {
            const size_t back = at_++;
            uint32_t lo = 0, hi = 0;
            bool ok = number(lo);
            hi = lo;
            if (ok && peek() == ',') {
                ++at_;
                if (!number(hi)) hi = 0;
                else if (hi < lo) return no("a repetition count ends below its start");
            }
            if (!ok || peek() != '}') {   // not a count: the brace is a character
                at_ = back;
                return a;
            }
            ++at_;
            if (lo > kMaxRepeat || hi > kMaxRepeat) return no("repetition count above 1000");
            const bool open = s_[at_ - 2] == ',';
            if (!open && hi == 0) a = put(Item{});   // {0}: nothing
            r.min = lo;
            r.max = open ? 0 : std::max<uint32_t>(hi, 1);
            if (!open && hi == 0) return a;
        } else {
            return a;
        }
        if (peek() == '?') { ++at_; r.shortest = true; }
        const char again = more() ? peek() : '\0';
        if (again == '*' || again == '+' || again == '?') return no("a repetition of a repetition; put the first one in a group");
        r.a = a;
        return put(r);
    }

    int atom(int nesting) {
        const char c = peek();
        if (c == '(') {
            ++at_;
            if (peek() == '?') {
                if (peek(1) != ':') return no("look-ahead, look-behind and named groups are not supported");
                at_ += 2;
            }
            const int a = either(nesting + 1);
            if (a < 0) return -1;
            if (!more()) return no("a ( without its )");
            ++at_;
            return a;
        }
        if (c == '[') return bracket();
        if (c == '.') { ++at_; return one(Pattern::Op::Any); }
        if (c == '^') { ++at_; return one(Pattern::Op::Start); }
        if (c == '$') { ++at_; return one(Pattern::Op::End); }
        if (c == '\\') {
            if (at_ + 1 >= s_.size()) return no("a \\ at the end");
            const char e = peek(1);
            if (e == 'b') { at_ += 2; return one(Pattern::Op::Word); }
            if (e == 'B') { at_ += 2; return one(Pattern::Op::NotWord); }
            Ranges r;
            uint32_t v = 0;
            const int kind = escape(r, v);
            if (kind < 0) return -1;
            return kind == 1 ? set(std::move(r), false) : one(Pattern::Op::Char, v);
        }
        return one(Pattern::Op::Char, next_char(s_.data(), s_.size(), at_));
    }

    // At a backslash. 0: one character in v, 1: a set in r, -1: an error.
    int escape(Ranges& r, uint32_t& v) {
        ++at_;
        if (!more()) return no("a \\ at the end");
        const char e = peek();
        switch (e) {
        case 'd': ++at_; r = kDigit; return 1;
        case 'D': ++at_; r = other(kDigit); return 1;
        case 'w': ++at_; r = kWord; return 1;
        case 'W': ++at_; r = other(kWord); return 1;
        case 's': ++at_; r = kSpace; return 1;
        case 'S': ++at_; r = other(kSpace); return 1;
        case 't': ++at_; v = '\t'; return 0;
        case 'n': ++at_; v = '\n'; return 0;
        case 'r': ++at_; v = '\r'; return 0;
        case 'f': ++at_; v = '\f'; return 0;
        case 'v': ++at_; v = '\v'; return 0;
        case '0': ++at_; v = 0; return 0;
        case 'x': case 'u': {
            const int digits = e == 'x' ? 2 : 4;
            ++at_;
            for (int i = 0; i < digits; ++i, ++at_) {
                const char h = peek();
                const int n = h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : -1;
                if (n < 0) return no("\\x needs two and \\u four hexadecimal digits");
                v = v * 16 + (uint32_t)n;
            }
            return 0;
        }
        default: break;
        }
        if (e >= '1' && e <= '9') return no("back references are not supported");
        if ((e >= 'a' && e <= 'z') || (e >= 'A' && e <= 'Z')) return no("an unknown escape");
        v = next_char(s_.data(), s_.size(), at_);
        return 0;
    }

    bool named_set(Ranges& r) {   // at "[:"
        const size_t end = s_.find(":]", at_ + 2);
        if (end == std::string::npos) return fail("[: without its :]");
        const std::string n = s_.substr(at_ + 2, end - at_ - 2);
        at_ = end + 2;
        static const struct { const char* name; Ranges r; } kNames[] = {
            {"alpha", {{'A', 'Z'}, {'a', 'z'}}}, {"digit", kDigit}, {"d", kDigit}, {"w", kWord}, {"s", kSpace},
            {"alnum", {{'0', '9'}, {'A', 'Z'}, {'a', 'z'}}}, {"upper", {{'A', 'Z'}}}, {"lower", {{'a', 'z'}}},
            {"space", kSpace}, {"blank", {{'\t', '\t'}, {' ', ' '}}}, {"xdigit", {{'0', '9'}, {'A', 'F'}, {'a', 'f'}}},
            {"punct", {{'!', '/'}, {':', '@'}, {'[', '`'}, {'{', '~'}}}, {"cntrl", {{0, 31}, {127, 127}}},
            {"print", {{' ', '~'}}}, {"graph", {{'!', '~'}}}};
        for (const auto& k : kNames)
            if (n == k.name) { r = k.r; return true; }
        return fail("an unknown name between [: and :]");
    }

    int bracket() {
        ++at_;
        const bool negated = peek() == '^' && more();
        if (negated) ++at_;
        Ranges all;
        for (;;) {
            if (!more()) return no("a [ without its ]");
            if (peek() == ']') { ++at_; break; }
            Ranges r;
            uint32_t lo = 0, hi = 0;
            int kind = member(r, lo);
            if (kind < 0) return -1;
            if (peek() == '-' && more() && peek(1) != ']' && at_ + 1 < s_.size()) {
                ++at_;
                Ranges r2;
                const int kind2 = member(r2, hi);
                if (kind2 < 0) return -1;
                if (kind == 1 || kind2 == 1) return no("a range in [ ] needs one character on each side");
                if (hi < lo) return no("a range in [ ] ends below its start");
                all.push_back({lo, hi});
                continue;
            }
            if (kind == 1) all.insert(all.end(), r.begin(), r.end());
            else all.push_back({lo, lo});
        }
        return set(std::move(all), negated);
    }
    int member(Ranges& r, uint32_t& v) {
        if (peek() == '[' && peek(1) == ':') return named_set(r) ? 1 : -1;
        if (peek() == '\\') {
            if (peek(1) == 'b') { at_ += 2; v = 8; return 0; }
            return escape(r, v);
        }
        v = next_char(s_.data(), s_.size(), at_);
        return 0;
    }

    // ---- steps
    size_t step(Pattern::Op op, uint32_t x = 0, uint32_t y = 0) {
        Pattern::Step st;
        st.op = op;
        st.x = x;
        st.y = y;
        p_.steps_.push_back(st);
        return p_.steps_.size() - 1;
    }
    void to(size_t split, bool shortest, size_t in, size_t past) {
        p_.steps_[split].x = (uint32_t)(shortest ? past : in);
        p_.steps_[split].y = (uint32_t)(shortest ? in : past);
    }
    bool write(int id) {
        if (p_.steps_.size() > kMaxSteps) return fail("the pattern is too large");
        const Item it = items_[(size_t)id];
        auto& st = p_.steps_;
        switch (it.kind) {
        case Kind::Empty: return true;
        case Kind::One: st.push_back(it.one); return true;
        case Kind::Both: return write(it.a) && write(it.b);
        case Kind::Either: {
            const size_t split = step(Pattern::Op::Split);
            if (!write(it.a)) return false;
            const size_t jump = step(Pattern::Op::Jump);
            to(split, false, split + 1, st.size());
            if (!write(it.b)) return false;
            st[jump].x = (uint32_t)st.size();
            return true;
        }
        case Kind::Repeat: break;
        }
        for (uint32_t i = 0; i < it.min; ++i)
            if (!write(it.a)) return false;
        if (it.max == 0) {
            const size_t split = step(Pattern::Op::Split);
            if (!write(it.a)) return false;
            step(Pattern::Op::Jump, (uint32_t)split);
            to(split, it.shortest, split + 1, st.size());
            return true;
        }
        std::vector<size_t> splits;
        for (uint32_t i = it.min; i < it.max; ++i) {
            splits.push_back(step(Pattern::Op::Split));
            if (!write(it.a)) return false;
        }
        for (size_t s : splits) to(s, it.shortest, s + 1, st.size());
        return true;
    }

    const std::string& s_;
    Pattern& p_;
    std::string& err_;
    size_t at_ = 0;
    std::vector<Item> items_;
};

bool Pattern::compile(const std::string& utf8, std::string& err) {
    steps_.clear();
    sets_.clear();
    err.clear();
    PatternParser parser(utf8, *this, err);
    if (!parser.run()) {
        steps_.clear();
        return false;
    }
    // Which bytes can start a match. Most of a text is then skipped at once.
    std::fill(std::begin(first_), std::end(first_), false);
    any_start_ = false;
    std::vector<bool> seen(steps_.size(), false);
    std::vector<uint32_t> todo{0};
    while (!todo.empty() && !any_start_) {
        const uint32_t i = todo.back();
        todo.pop_back();
        if (seen[i]) continue;
        seen[i] = true;
        const Step& s = steps_[i];
        switch (s.op) {
        case Op::Split: todo.push_back(s.x); todo.push_back(s.y); break;
        case Op::Jump: todo.push_back(s.x); break;
        case Op::Char:
            if (s.x < 128) first_[s.x] = true;
            else for (int b = 128; b < 256; ++b) first_[b] = true;
            break;
        case Op::Set:
            for (uint32_t b = 0; b < 128; ++b) if (sets_[s.x].has(b)) first_[b] = true;
            for (int b = 128; b < 256; ++b) first_[b] = true;
            break;
        case Op::Any:
            for (uint32_t b = 0; b < 256; ++b) if (!line_end(b)) first_[b] = true;
            break;
        default: any_start_ = true; break;   // ^ $ \b and an empty match need every position
        }
    }
    return true;
}

bool Pattern::search(const char* text, size_t len, size_t from, size_t& begin, size_t& end) const {
    if (steps_.empty() || from > len) return false;
    struct Way { uint32_t step; size_t begin; };
    std::vector<Way> now, next;
    std::vector<uint32_t> mark(steps_.size(), 0), stack;
    uint32_t round = 0;
    now.reserve(steps_.size());
    next.reserve(steps_.size());
    bool found = false;

    // Adds a step and everything that can be reached from it without reading a
    // character, the preferred way first.
    const auto follow = [&](std::vector<Way>& to, uint32_t start, size_t started, size_t at, bool word_before, bool word_after) {
        stack.push_back(start);
        while (!stack.empty()) {
            const uint32_t i = stack.back();
            stack.pop_back();
            if (mark[i] == round) continue;
            mark[i] = round;
            const Step& s = steps_[i];
            switch (s.op) {
            case Op::Split: stack.push_back(s.y); stack.push_back(s.x); break;
            case Op::Jump: stack.push_back(s.x); break;
            case Op::Start: if (at == 0) stack.push_back(i + 1); break;
            case Op::End: if (at == len) stack.push_back(i + 1); break;
            case Op::Word: if (word_before != word_after) stack.push_back(i + 1); break;
            case Op::NotWord: if (word_before == word_after) stack.push_back(i + 1); break;
            default: to.push_back({i, started}); break;
            }
        }
    };
    const auto word_at = [&](size_t i) { return i < len && word_char((uint8_t)text[i]); };

    size_t at = from;
    ++round;
    for (;;) {
        if (now.empty()) {
            if (found) break;
            if (!any_start_) {
                while (at < len && !first_[(uint8_t)text[at]]) ++at;
                if (at >= len) break;
            }
        }
        // A match that begins later is worth less than every one under way.
        if (!found) follow(now, 0, at, at, at > 0 && word_at(at - 1), word_at(at));
        size_t past = at;
        const uint32_t c = at < len ? next_char(text, len, past) : 0;
        ++round;
        next.clear();
        const bool before = word_at(at), after = word_at(past);
        for (const Way& w : now) {
            const Step& s = steps_[w.step];
            if (s.op == Op::Match) {
                found = true;
                begin = w.begin;
                end = at;
                break;   // what follows in the list is less preferred
            }
            if (at >= len) continue;
            const bool ok = s.op == Op::Char ? s.x == c : s.op == Op::Any ? !line_end(c) : sets_[s.x].has(c);
            if (ok) follow(next, w.step + 1, w.begin, past, before, after);
        }
        now.swap(next);
        if (at >= len) break;
        at = past;
    }
    return found;
}

// ----------------------------------------------------------------- selftest
bool pattern_selftest(std::string& report) {
    bool ok = true;
    const auto check = [&](const std::string& name, bool cond, const std::string& detail = {}) {
        report += (cond ? "PASS pattern/" : "FAIL pattern/") + name + (detail.empty() ? "" : "  (" + detail + ")") + "\n";
        if (!cond) ok = false;
    };
    // pattern, text, and the match that must be found ("-" = none)
    static const struct { const char* name; const char* pat; const char* text; const char* want; } kCases[] = {
        {"plain", "abc", "xxabcxx", "abc"}, {"none", "abc", "abxabd", "-"}, {"case", "ABC", "abc", "-"},
        {"dot", "a.c", "abc", "abc"}, {"dot-no-line-end", "a.c", "a\nc", "-"},
        {"star-longest", "a*", "aaab", "aaa"}, {"star-shortest", "a+?", "aaab", "a"},
        {"plus", "ab+c", "ac abbbc", "abbbc"}, {"question", "colou?r", "my color", "color"},
        {"empty", "x*", "abc", ""}, {"either", "cat|dog", "hotdog", "dog"}, {"either-first-wins", "a|ab", "ab", "a"},
        {"either-empty", "a(|b)c", "ac", "ac"}, {"group", "(ab)+", "xababab", "ababab"}, {"group-plain", "(?:ab){2}", "ababab", "abab"},
        {"leftmost", "b+|a", "xxabb", "a"}, {"set", "[a-c]+", "xxabcabd", "abcab"}, {"set-not", "[^0-9]+", "12ab34", "ab"},
        {"set-minus", "[a-]+", "x-a-", "-a-"}, {"set-close", "[\\]]", "a]", "]"}, {"set-class", "[\\d_]+", "ab1_2c", "1_2"},
        {"set-name", "[[:alpha:]]+", "12ab34", "ab"}, {"digit", "\\d{4}", "in 2026.", "2026"}, {"not-digit", "\\D+", "12ab", "ab"},
        {"word", "\\bcat\\b", "concat cat", "cat"}, {"word-none", "\\bcat\\b", "concat cats", "-"}, {"not-word", "\\Bcat", "cat concat", "cat"},
        {"start", "^ab", "abab", "ab"}, {"start-none", "^b", "ab", "-"}, {"end", "ab$", "abxab", "ab"}, {"both-ends", "^$", "", ""},
        {"count", "a{2,3}", "aaaa", "aaa"}, {"count-open", "a{2,}", "aaaa", "aaaa"}, {"count-shortest", "a{2,3}?", "aaaa", "aa"},
        {"count-zero", "xa{0}y", "xy", "xy"}, {"brace", "a{b}", "a{b}", "a{b}"}, {"brace-open", "{2", "x{2", "{2"},
        {"escape", "\\.\\*\\\\", "a.*\\", ".*\\"}, {"hex", "\\x41\\u0042", "AB", "AB"}, {"space", "a\\sb", "a\tb", "a\tb"},
        {"utf8", "caf\xC3\xA9", "un caf\xC3\xA9", "caf\xC3\xA9"}, {"utf8-dot", "^.{4}$", "caf\xC3\xA9", "caf\xC3\xA9"},
        {"utf8-set", "[\xC3\xA0-\xC3\xBF]+", "caf\xC3\xA9s", "\xC3\xA9"}, {"utf8-bad", "a.b", "a\xFF" "b", "a\xFF" "b"},
        {"loop-in-loop", "(a*)*b", "aaab", "aaab"}, {"loop-of-nothing", "(|a)+$", "aa", "aa"}, {"extension", "\\.(jpe?g|png)$", "x.jpg.jpeg", ".jpeg"},
    };
    for (const auto& c : kCases) {
        Pattern p;
        std::string err;
        const std::string text = c.text;
        size_t b = 0, e = 0;
        std::string got = "error";
        if (p.compile(c.pat, err)) got = p.search(text.data(), text.size(), 0, b, e) ? text.substr(b, e - b) : "-";
        check(c.name, got == c.want, got == c.want ? "" : "got \"" + got + "\" " + err);
    }
    static const struct { const char* name; const char* pat; const char* want; } kBad[] = {
        {"bad-open", "(a", "without its )"}, {"bad-close", "a)", "without its ("}, {"bad-set", "[a", "without its ]"},
        {"bad-star", "*a", "nothing to repeat"}, {"bad-double", "a**", "repetition of a repetition"}, {"bad-range", "[z-a]", "ends below"},
        {"bad-count", "a{3,2}", "ends below"}, {"bad-count-large", "a{1001}", "above 1000"}, {"bad-large", "(a{100}){100}", "too large"},
        {"bad-back-reference", "(a)\\1", "back references"}, {"bad-look-ahead", "a(?=b)", "look-ahead"}, {"bad-escape", "\\q", "unknown escape"},
        {"bad-end", "a\\", "at the end"},
    };
    for (const auto& c : kBad) {
        Pattern p;
        std::string err;
        const bool refused = !p.compile(c.pat, err) && err.find(c.want) != std::string::npos;
        check(c.name, refused && !p.search("aaa"), err);
    }
    {
        Pattern p;
        std::string err;
        check("bad-nesting", !p.compile(std::string(200, '(') + std::string(200, ')'), err) && err.find("nested") != std::string::npos, err);
    }
    // Patterns that keep the usual matcher busy for years, and a long text.
    static const char* const kSlow[] = {"(a+)+$", "(a|a)*c", "a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?a?aaaaaaaaaaaaaaaaaaaab",
                                        "(.*)(.*)(.*)(.*)(.*)(.*)(.*)(.*)(.*)x", "((a*)*)*c"};
    const std::string text(200000, 'a');
    const auto t0 = std::chrono::steady_clock::now();
    bool all = true;
    for (const char* s : kSlow) {
        Pattern p;
        std::string err;
        const std::string end = std::string(s).back() == '$' ? "b" : "";
        all = all && p.compile(s, err) && !p.search(text + end);
    }
    const double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    check("always-finishes", all && sec < 20, std::to_string(sec) + " s for five patterns and 200,000 characters each");
    return ok;
}

} // namespace volundex
