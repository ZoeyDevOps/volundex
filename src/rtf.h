// Volundex - RTF 1.9 escaping primitives (shared with the RTF report writer)
// SPDX-License-Identifier: Apache-2.0
// The writer itself is report_rtf() in src/rtf.cpp (declared in report.h).
// The escape function lives here so tests - and any future text emitter that
// must survive hostile file names - can exercise it without building a tree.
#pragma once
#include <string>

namespace volundex {

// Escape one UTF-8 string for use inside an RTF document body:
//   '\'  -> '\\'      '{' -> '\{'      '}' -> '\}'
//   '\n' -> '\par '   '\t' -> '\tab '  (CRLF collapses to one '\par')
//   every other control byte, every non-ASCII code point and every invalid
//   UTF-8 byte -> '\uN?' (signed 16-bit decimal, one fallback char as \uc1
//   promises; code points above the BMP travel as the two \uN? surrogates).
// 7-bit printable text passes through byte-for-byte, so ASCII output is
// readable and diffs stay small.
std::string rtf_escape(const std::string& utf8);

} // namespace volundex
