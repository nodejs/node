#ifndef SRC_GLOB_GLOB_ASCII_H_
#define SRC_GLOB_GLOB_ASCII_H_

#include <cstdint>

namespace node::glob {

// The last code point whose case mapping is pure ASCII arithmetic; above it
// case folding needs ICU (see Canonicalize).
inline constexpr uint32_t kMaxAsciiCodePoint = 0x7F;

// Avoiding util.h's ASCII + Locale work saves time, so this
// is a simple reimplementation.
inline constexpr uint32_t AsciiLower(uint32_t c) {
  return (c >= 'A' && c <= 'Z') ? c + 0x20 : c;
}
inline constexpr uint32_t AsciiUpper(uint32_t c) {
  return (c >= 'a' && c <= 'z') ? c - 0x20 : c;
}

inline constexpr bool IsAsciiLetter(uint32_t c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

template <typename Char>
inline constexpr bool IsAsciiString(std::basic_string_view<Char> s) {
  return std::ranges::all_of(
      s, [](Char c) { return static_cast<uint32_t>(c) <= kMaxAsciiCodePoint; });
}

}  // namespace node::glob

#endif  // SRC_GLOB_GLOB_ASCII_H_
