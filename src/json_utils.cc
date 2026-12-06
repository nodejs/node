#include "json_utils.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <type_traits>

#if defined(__SSE2__) || defined(_M_X64)
#define NODE_JSON_UTILS_SSE2 1
#include <emmintrin.h>
// AVX2 is chosen at run time where the compiler can tell whether the CPU
// supports it.
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#define NODE_JSON_UTILS_AVX2 1
#include <immintrin.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define NODE_JSON_UTILS_NEON 1
#include <arm_neon.h>
#endif

namespace node {

std::string EscapeJsonChars(std::string_view str) {
  // 'static constexpr' is slightly better than static const
  // since the initialization occurs at compile time.
  // See https://lemire.me/blog/I3Cah
  static constexpr std::string_view control_symbols[0x20] = {
      "\\u0000", "\\u0001", "\\u0002", "\\u0003", "\\u0004", "\\u0005",
      "\\u0006", "\\u0007", "\\b",     "\\t",     "\\n",     "\\u000b",
      "\\f",     "\\r",     "\\u000e", "\\u000f", "\\u0010", "\\u0011",
      "\\u0012", "\\u0013", "\\u0014", "\\u0015", "\\u0016", "\\u0017",
      "\\u0018", "\\u0019", "\\u001a", "\\u001b", "\\u001c", "\\u001d",
      "\\u001e", "\\u001f"};

  std::string ret;
  size_t last_pos = 0;
  size_t pos = 0;
  for (; pos < str.size(); ++pos) {
    std::string replace;
    char ch = str[pos];
    if (ch == '\\') {
      replace = "\\\\";
    } else if (ch == '\"') {
      replace = "\\\"";
    } else {
      size_t num = static_cast<size_t>(ch);
      if (num < 0x20) replace = control_symbols[num];
    }
    if (!replace.empty()) {
      if (pos > last_pos) {
        ret += str.substr(last_pos, pos - last_pos);
      }
      last_pos = pos + 1;
      ret += replace;
    }
  }
  // Append any remaining symbols.
  if (last_pos < str.size()) {
    ret += str.substr(last_pos, pos - last_pos);
  }
  return ret;
}

std::string Reindent(const std::string& str, int indent_depth) {
  if (indent_depth <= 0) return str;
  const std::string indent(indent_depth, ' ');
  std::string out;
  std::string::size_type pos = 0;
  for (;;) {
    std::string::size_type prev_pos = pos;
    pos = str.find('\n', pos);

    out.append(indent);

    if (pos == std::string::npos) {
      out.append(str, prev_pos, std::string::npos);
      break;
    } else {
      pos++;
      out.append(str, prev_pos, pos - prev_pos);
    }
  }

  return out;
}

#if NODE_JSON_UTILS_AVX2
// Compile the stripping code a second time with AVX2, and pick one at run
// time.
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))),                  \
                             apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
namespace {
namespace avx2 {
#define NODE_JSON_STRIP_AVX2 1
#include "json_strip_impl.h"  // NOLINT(build/include)
#undef NODE_JSON_STRIP_AVX2
}  // namespace avx2
}  // namespace
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#endif  // NODE_JSON_UTILS_AVX2

namespace {
namespace baseline {
#include "json_strip_impl.h"  // NOLINT(build/include)
}  // namespace baseline

#if NODE_JSON_UTILS_AVX2
bool avx2_allowed = true;

bool UseAvx2() {
  static const bool supported = [] {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return supported && avx2_allowed;
}
#endif

}  // namespace

bool SetJsonStripAvx2Allowed(bool allowed) {
#if NODE_JSON_UTILS_AVX2
  const bool previous = avx2_allowed;
  avx2_allowed = allowed;
  return previous;
#else
  return false;
#endif
}

template <typename Char>
bool StripJsonComments(const Char* src,
                       Char* dst,
                       size_t length,
                       size_t start) {
#if NODE_JSON_UTILS_AVX2
  if (UseAvx2()) {
    return avx2::ProcessJsonComments<true>(src, dst, length, start);
  }
#endif
  return baseline::ProcessJsonComments<true>(src, dst, length, start);
}

template <typename Char>
bool StripJsonComments(Char* data, size_t length, size_t start) {
  return StripJsonComments<Char>(data, data, length, start);
}

template <typename Char>
size_t JsonStripStart(const Char* data, size_t length) {
#if NODE_JSON_UTILS_AVX2
  if (UseAvx2())
    return avx2::ProcessJsonComments<false>(
        data, static_cast<Char*>(nullptr), length, 0);
#endif
  return baseline::ProcessJsonComments<false>(
      data, static_cast<Char*>(nullptr), length, 0);
}

template bool StripJsonComments(char*, size_t, size_t);
template bool StripJsonComments(uint8_t*, size_t, size_t);
template bool StripJsonComments(uint16_t*, size_t, size_t);
template bool StripJsonComments(char16_t*, size_t, size_t);
template bool StripJsonComments(const char*, char*, size_t, size_t);
template bool StripJsonComments(const uint8_t*, uint8_t*, size_t, size_t);
template bool StripJsonComments(const uint16_t*, uint16_t*, size_t, size_t);
template bool StripJsonComments(const char16_t*, char16_t*, size_t, size_t);
template size_t JsonStripStart(const char*, size_t);
template size_t JsonStripStart(const uint8_t*, size_t);
template size_t JsonStripStart(const uint16_t*, size_t);
template size_t JsonStripStart(const char16_t*, size_t);

}  // namespace node
