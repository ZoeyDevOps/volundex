// Volundex - lossless file names on Linux. SPDX-License-Identifier: Apache-2.0
//
// A Linux file name is bytes; Volundex keeps names as text. Most names are valid
// UTF-8 and convert both ways. A byte that is not valid UTF-8 is kept as one
// private-use character, U+10FF00 + (byte - 0x80), so the name still converts
// back to exactly the same bytes and the file can be opened. The text stays
// valid Unicode, which JSON, XML and the other reports require. A name that
// really contains one of those characters is kept byte by byte in the same way,
// so two different names never become the same text.
//
// Nothing here touches '\\' or "C:": both are ordinary characters in a Linux
// file name.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace volundex {

constexpr uint32_t kRawByteFirst = 0x10FF00;   // stands for byte 0x80
constexpr uint32_t kRawByteLast  = 0x10FF7F;   // stands for byte 0xFF

// Decodes one strict UTF-8 sequence at s[i] (no overlong forms, surrogates or
// values past U+10FFFF). Returns its length, or 0 when the bytes are invalid.
size_t utf8_decode_one(const char* s, size_t n, size_t i, uint32_t& cp);

// File-name bytes from the kernel or the command line -> text.
std::wstring native_to_wide(const char* s, size_t n);
inline std::wstring native_to_wide(const std::string& s) { return native_to_wide(s.data(), s.size()); }
// The same, as the UTF-8 text the rest of Volundex uses.
std::string native_to_utf8(const std::string& s);

// Text -> the original file-name bytes.
std::string wide_to_native(const std::wstring& w);
std::string utf8_to_native(const std::string& s);

} // namespace volundex
