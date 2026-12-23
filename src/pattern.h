// Volundex - regular expressions that always finish
// SPDX-License-Identifier: Apache-2.0
//
// The regular expressions of the C++ library try one possibility after the
// other. For some short patterns the number of possibilities doubles with every
// letter of the text, so a filter could keep the program busy for hours, and a
// long text could exhaust the stack. This matcher follows all possibilities at
// the same time: the work is at most the length of the text times the size of the
// pattern, and it uses no recursion on the text.
//
// The syntax is that of ECMAScript (JavaScript) without the parts that need the
// other method, back references and look-ahead; those are refused by name.
//   . [a-z] [^a-z] \d \D \w \W \s \S \b \B ^ $ | ( ) (?: ) * + ? {n} {n,} {n,m}
//   *? +? ?? (shortest match)  \t \n \r \f \v \xHH \uHHHH  [[:alpha:]]
// Text and pattern are UTF-8, and one character counts as one, whatever its size.
// Matching is case-sensitive; ^ and $ are the start and the end of the text.
// Whether a pattern matches, and where the match starts, is the same as in
// JavaScript. Only a group that is repeated and prefers to match nothing, as in
// (|a)+, can end sooner here.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace volundex {

class Pattern {
public:
    // False, with the reason in `err`, for a pattern that is not valid or too large.
    bool compile(const std::string& utf8, std::string& err);
    // The first match from byte `from` on, as [begin, end) in bytes.
    bool search(const char* text, size_t len, size_t from, size_t& begin, size_t& end) const;
    bool search(const std::string& text) const {
        size_t b = 0, e = 0;
        return search(text.data(), text.size(), 0, b, e);
    }

private:
    friend class PatternParser;
    enum class Op : uint8_t { Char, Any, Set, Split, Jump, Start, End, Word, NotWord, Match };
    struct Step {
        Op       op = Op::Match;
        uint32_t x = 0;   // character, set number, or the step to try first
        uint32_t y = 0;   // the step to try second
    };
    struct Set {
        bool negated = false;
        std::vector<std::pair<uint32_t, uint32_t>> ranges;   // sorted, not overlapping
        uint64_t ascii[2] = {0, 0};
        bool has(uint32_t c) const;
        void close();
    };
    std::vector<Step> steps_;
    std::vector<Set>  sets_;
    bool first_[256] = {};      // bytes a match can start with
    bool any_start_ = true;     // a match can be empty: no byte can be skipped
};

// PASS/FAIL lines.
bool pattern_selftest(std::string& report);

} // namespace volundex
