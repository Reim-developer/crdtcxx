// Test-only UTF-8 helpers, independent of the library's own
// (src/internal.hxx) so a bug in one cannot mask a bug in the other.
// Indices are code points; byte offsets are derived by walking lead
// bytes. The inputs here always come from the library (valid UTF-8
// by construction: insert_text rejects anything else), so these
// helpers assume valid input.
#pragma once

#include <cstddef>
#include <string>

namespace crdt_test {

// Number of code points in a valid UTF-8 string.
inline std::size_t utf8_count(const std::string& s) {
    std::size_t n = 0;
    for (char ch : s) {
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++n;
    }
    return n;
}

// Byte length of the code point starting at s[byte] (valid input).
inline std::size_t utf8_cp_len(const std::string& s, std::size_t byte) {
    const unsigned char lead = static_cast<unsigned char>(s[byte]);
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    return 4;
}

// Byte offset of the cp_index-th code point (s.size() when at/past
// the end).
inline std::size_t utf8_byte_offset(const std::string& s,
                                    std::size_t cp_index) {
    std::size_t byte = 0;
    std::size_t cp = 0;
    while (byte < s.size() && cp < cp_index) {
        byte += utf8_cp_len(s, byte);
        ++cp;
    }
    return byte;
}

// Insert `text` at code-point index `at` in `s`.
inline void utf8_insert(std::string& s, std::size_t at,
                        const std::string& text) {
    s.insert(utf8_byte_offset(s, at), text);
}

// Erase `len` code points at code-point index `at` in `s`.
inline void utf8_erase(std::string& s, std::size_t at, std::size_t len) {
    const std::size_t begin = utf8_byte_offset(s, at);
    const std::size_t end = utf8_byte_offset(s, at + len);
    s.erase(begin, end - begin);
}

}  // namespace crdt_test
