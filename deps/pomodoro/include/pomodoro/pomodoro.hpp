// pomodoro -- a small, fast, exception-free TOML 1.1 parser.
//
// SPDX-License-Identifier: MIT
//
// pomodoro parses a TOML document and reports its values as events to a
// handler supplied as a template parameter. It does not build a document
// tree: the handler (for example a binding that creates JavaScript values)
// builds whatever representation it needs directly from the events.
//
//   struct MyHandler : pomodoro::BaseHandler {
//     bool OnString(const pomodoro::Place& place, std::string_view value) {
//       ...; return true;
//     }
//     ...
//   };
//   MyHandler handler;
//   pomodoro::Result result = pomodoro::Parse(input, handler);
//   if (!result) { /* result.message, result.line, result.column */ }
//
// TOML may define a table's contents in several places ([a.b], then [x],
// then [a.c], or dotted keys that extend a table), so the events cannot be a
// nested stream as for JSON. Instead, every table and array gets a small
// integer id when it is created, and every event names the container that
// receives the value: a Place is either (table id, key) or (array id, index).
// The ids are assigned consecutively, starting with 0 for the root table, so
// a handler can keep its own objects in a vector indexed by id.
//
// Design notes:
//  * No exceptions and no RTTI. Errors are reported through Result.
//  * Every handler method returns bool; returning false aborts parsing with
//    Error::kAborted (useful when the embedder has a pending exception).
//  * Events arrive in document order, and each table or array is reported
//    before anything placed in it.
//  * String views passed to the handler are only valid for the duration of
//    the call. Strings and keys are slices of the input whenever possible
//    (no escapes, no CRLF line breaks); otherwise they point into a scratch
//    buffer.
//  * The document is checked completely: duplicate keys, redefined tables,
//    extended inline tables, out of range integers and invalid dates are
//    errors. To do this, the parser keeps an index of the keys it has seen
//    (but not of the values).
//  * Optional dependencies, enabled by defining before including this header:
//      POMODORO_USE_SIMDUTF    use simdutf for UTF-8 validation ("simdutf.h")
//      POMODORO_USE_FAST_FLOAT use fast_float for float parsing
//                              ("fast_float/fast_float.h")
//    Without them, portable fallbacks are used (std::from_chars for floats
//    where the standard library provides it, strtod otherwise; define
//    POMODORO_NO_FROM_CHARS to force strtod, and snprintf in the emitter).

#ifndef POMODORO_POMODORO_HPP_
#define POMODORO_POMODORO_HPP_

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>

// 16-byte vectors for scanning input: GCC and Clang vector extensions where
// available (they compile to SSE2, NEON and so on, or to scalar code),
// otherwise SSE2 intrinsics on x64 MSVC. Define POMODORO_NO_SIMD to use only
// the portable 8-byte loops.
#if !defined(POMODORO_NO_SIMD) && !defined(POMODORO_SSE2) && \
    (defined(__GNUC__) || defined(__clang__))
#define POMODORO_VECTOR_EXTENSIONS 1
#elif !defined(POMODORO_NO_SIMD) && \
    (defined(POMODORO_SSE2) || defined(_M_X64) || defined(__SSE2__))
#undef POMODORO_SSE2
#define POMODORO_SSE2 1
#include <emmintrin.h>
#endif
#include <string>
#include <string_view>
#include <vector>

#if defined(POMODORO_USE_SIMDUTF)
#include "simdutf.h"
#endif

#if defined(POMODORO_USE_FAST_FLOAT)
#include "fast_float/fast_float.h"
#else
#include <charconv>
#endif

#define POMODORO_VERSION_MAJOR 0
#define POMODORO_VERSION_MINOR 1
#define POMODORO_VERSION_PATCH 0

namespace pomodoro {

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

// Identifies a table or an array. The root table is 0; the others are
// numbered consecutively in the order they are created.
using Id = uint32_t;
inline constexpr Id kRootId = 0;

// Where a value goes: under `key` in the table `parent`, or at position
// `index` of the array `parent`.
struct Place {
  Id parent = kRootId;
  uint32_t index = 0;    // when in_array
  std::string_view key;  // when !in_array; may be empty ("" = 1)
  bool in_array = false;
};

enum class DatetimeKind : uint8_t {
  kOffsetDateTime,  // 1979-05-27T07:32:00Z
  kLocalDateTime,   // 1979-05-27T07:32:00
  kLocalDate,       // 1979-05-27
  kLocalTime,       // 07:32:00
};

// A date, time or both, validated (the day exists in its month, and so on).
// Fields that the kind does not have are 0. Omitted seconds are 0, and
// fractional seconds beyond nanoseconds are truncated.
struct Datetime {
  DatetimeKind kind = DatetimeKind::kLocalDate;
  uint16_t year = 0;  // 0-9999
  uint8_t month = 0;  // 1-12
  uint8_t day = 0;    // 1-31
  uint8_t hour = 0;   // 0-23
  uint8_t minute = 0;
  uint8_t second = 0;  // 0-60 (60 is a leap second)
  uint32_t nanosecond = 0;
  int16_t offset_minutes = 0;  // kOffsetDateTime: -1439 to 1439
};

// Writes `dt` in RFC 3339 form ("1979-05-27T07:32:00.5-07:00"; fractional
// seconds without trailing zeros, a zero offset as "Z"), and returns the
// length. `out` must have room for kMaxDatetimeLength characters.
inline constexpr size_t kMaxDatetimeLength = 35;
size_t FormatDatetime(const Datetime& dt, char* out);

enum class Error : uint8_t {
  kNone = 0,
  kInvalidEncoding,   // the input is not UTF-8
  kInvalidCharacter,  // a control character, or CR without LF
  kSyntax,            // the input is not valid TOML
  kInvalidValue,      // an integer out of range, a date that does not exist
  kDuplicateKey,      // a key or table defined twice, or in conflict
  kDepthExceeded,     // nesting exceeded ParseOptions::max_depth
  kAborted,           // a handler method returned false
  kInputTooLarge,     // the input is 4 GiB or larger
};

struct Result {
  Error error = Error::kNone;
  const char* message = "";  // static string, never null
  uint32_t line = 0;         // 1-based line of the error
  uint32_t column = 0;       // 1-based column of the error, in code points
  explicit operator bool() const { return error == Error::kNone; }
};

struct ParseOptions {
  // Maximum nesting depth of arrays and inline tables (including the tables
  // that dotted keys create inside inline tables). Bounds the parser's
  // recursion. Table headers and other dotted keys are not limited.
  uint32_t max_depth = 256;
};

// A handler that accepts every event. Derive from it and shadow the methods
// you need; dispatch is static, so there is no virtual call overhead.
struct BaseHandler {
  // Before any other event, once the input has been checked: `ascii` is
  // true if the input is all ASCII. Then so is every key and string that
  // is a slice of the input; one with escapes, which is not, may still have
  // non-ASCII characters (written as \u escapes).
  bool OnStart(bool /*ascii*/) { return true; }
  // A new table `id` (a [header], a table implied by one, a table created by
  // a dotted key, an inline table, or an element of an array of tables).
  bool OnTable(const Place&, Id /*id*/) { return true; }
  // A new array `id` (an inline array, or an array of tables).
  bool OnArray(const Place&, Id /*id*/) { return true; }
  // The inline array `id` is complete: it gets no more elements. (Arrays of
  // tables can grow until the end of the document, and get no such event.)
  bool OnArrayEnd(Id /*id*/) { return true; }
  // Optional, and not defined here: a handler that has
  //   bool OnArrayOfTables(const Place&, Id id);
  // gets arrays of tables there instead of in OnArray(), so that it can
  // tell them from inline arrays when they start.
  bool OnString(const Place&, std::string_view) { return true; }
  bool OnInteger(const Place&, int64_t) { return true; }
  bool OnFloat(const Place&, double) { return true; }
  bool OnBool(const Place&, bool) { return true; }
  bool OnDatetime(const Place&, const Datetime&) { return true; }
};

template <typename Handler>
Result Parse(std::string_view input, Handler& handler,
             const ParseOptions& options = {});

// ---------------------------------------------------------------------------
// Implementation
// ---------------------------------------------------------------------------

namespace detail {

// --- Character classes -----------------------------------------------------

enum : uint8_t {
  kBare = 1 << 0,    // unquoted key characters: A-Z a-z 0-9 _ -
  kNumber = 1 << 1,  // characters of a number token: A-Z a-z 0-9 _ - + .
  kDigit = 1 << 2,
};

struct CharTable {
  uint8_t bits[256];
  constexpr CharTable() : bits{} {
    for (int c = '0'; c <= '9'; ++c) bits[c] |= kBare | kNumber | kDigit;
    for (int c = 'A'; c <= 'Z'; ++c) bits[c] |= kBare | kNumber;
    for (int c = 'a'; c <= 'z'; ++c) bits[c] |= kBare | kNumber;
    bits[static_cast<uint8_t>('_')] |= kBare | kNumber;
    bits[static_cast<uint8_t>('-')] |= kBare | kNumber;
    bits[static_cast<uint8_t>('+')] |= kNumber;
    bits[static_cast<uint8_t>('.')] |= kNumber;
  }
};

inline constexpr CharTable kChars{};

inline bool Has(char c, uint8_t mask) {
  return (kChars.bits[static_cast<uint8_t>(c)] & mask) != 0;
}
inline bool IsDigit(char c) { return c >= '0' && c <= '9'; }

// --- SWAR (8 bytes at a time, portable) ------------------------------------

#if defined(POMODORO_VECTOR_EXTENSIONS)
typedef uint8_t V16 __attribute__((vector_size(16)));
#endif

inline constexpr uint64_t kOnes = 0x0101010101010101ULL;
inline constexpr uint64_t kHighs = 0x8080808080808080ULL;

// Loads 8 bytes so that the byte at the lowest address is the least
// significant, on any platform.
inline uint64_t LoadWord(const char* p) {
  uint64_t w;
  memcpy(&w, p, 8);
  if constexpr (std::endian::native == std::endian::big) {
#if defined(_MSC_VER)
    w = _byteswap_uint64(w);
#else
    w = __builtin_bswap64(w);
#endif
  }
  return w;
}

// High bit set in (at least) the first byte of `w` equal to `c`; the lowest
// flagged byte is always exact.
inline uint64_t MatchByte(uint64_t w, char c) {
  const uint64_t x = w ^ (kOnes * static_cast<uint8_t>(c));
  return (x - kOnes) & ~x & kHighs;
}

// High bit set in exactly the bytes of `w` equal to `c`.
inline uint64_t ExactByte(uint64_t w, uint8_t c) {
  const uint64_t x = w ^ (kOnes * c);
  return ~(((x & ~kHighs) + ~kHighs) | x) & kHighs;
}

inline int FirstByte(uint64_t mask) { return std::countr_zero(mask) >> 3; }

// Returns the first position in [q, end) holding a, b or c, or end.
inline const char* FindAny3(const char* q, const char* end, char a, char b,
                            char c) {
#if defined(POMODORO_VECTOR_EXTENSIONS)
  while (end - q >= 16) {
    V16 w;
    memcpy(&w, q, 16);
    const V16 m = (V16)(w == static_cast<uint8_t>(a)) |
                  (V16)(w == static_cast<uint8_t>(b)) |
                  (V16)(w == static_cast<uint8_t>(c));
    uint64_t lo, hi;
    memcpy(&lo, &m, 8);
    memcpy(&hi, reinterpret_cast<const char*>(&m) + 8, 8);
    if (lo | hi) {
      if constexpr (std::endian::native == std::endian::big) break;
      return lo ? q + FirstByte(lo) : q + 8 + FirstByte(hi);
    }
    q += 16;
  }
#elif defined(POMODORO_SSE2)
  {
    const __m128i va = _mm_set1_epi8(a);
    const __m128i vb = _mm_set1_epi8(b);
    const __m128i vc = _mm_set1_epi8(c);
    while (end - q >= 16) {
      const __m128i w = _mm_loadu_si128(reinterpret_cast<const __m128i*>(q));
      const int m = _mm_movemask_epi8(
          _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(w, va), _mm_cmpeq_epi8(w, vb)),
                       _mm_cmpeq_epi8(w, vc)));
      if (m) return q + std::countr_zero(static_cast<unsigned>(m));
      q += 16;
    }
  }
#endif
  while (end - q >= 8) {
    const uint64_t w = LoadWord(q);
    const uint64_t m = MatchByte(w, a) | MatchByte(w, b) | MatchByte(w, c);
    if (m) return q + FirstByte(m);
    q += 8;
  }
  while (q < end && *q != a && *q != b && *q != c) ++q;
  return q;
}

// The end of a run of bare key characters (A-Z a-z 0-9 _ -) at q.
inline const char* SkipBare(const char* q, const char* end) {
  while (q < end && Has(*q, kBare)) ++q;
  return q;
}

inline int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline void AppendUtf8(std::string* out, uint32_t cp) {
  char buf[4];
  size_t n;
  if (cp < 0x80) {
    buf[0] = static_cast<char>(cp);
    n = 1;
  } else if (cp < 0x800) {
    buf[0] = static_cast<char>(0xC0 | (cp >> 6));
    buf[1] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp < 0x10000) {
    buf[0] = static_cast<char>(0xE0 | (cp >> 12));
    buf[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    buf[2] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 3;
  } else {
    buf[0] = static_cast<char>(0xF0 | (cp >> 18));
    buf[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = static_cast<char>(0x80 | (cp & 0x3F));
    n = 4;
  }
  out->append(buf, n);
}

// Returns the length of the UTF-8 sequence at s[0] (with `left` bytes
// available), or 0 if it is not valid (overlong, surrogate, above U+10FFFF,
// truncated).
inline size_t Utf8SequenceLength(const uint8_t* s, size_t left) {
  const uint8_t c = s[0];
  size_t n;
  uint32_t cp;
  if ((c & 0xE0) == 0xC0) {
    n = 2;
    cp = c & 0x1F;
  } else if ((c & 0xF0) == 0xE0) {
    n = 3;
    cp = c & 0x0F;
  } else if ((c & 0xF8) == 0xF0) {
    n = 4;
    cp = c & 0x07;
  } else {
    return 0;
  }
  if (n > left) return 0;
  for (size_t k = 1; k < n; ++k) {
    if ((s[k] & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (s[k] & 0x3F);
  }
  if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) ||
      (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
      (cp >= 0xD800 && cp <= 0xDFFF)) {
    return 0;
  }
  return n;
}

// Computes a 1-based line and code point column for an offset.
inline void LocateOffset(std::string_view text, size_t offset, Result* r) {
  if (offset > text.size()) offset = text.size();
  uint32_t line = 1;
  size_t line_start = 0;
  for (size_t i = 0; i < offset; ++i) {
    if (text[i] == '\n') {
      ++line;
      line_start = i + 1;
    }
  }
  uint32_t column = 1;
  for (size_t i = line_start; i < offset; ++i) {
    if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80) ++column;
  }
  r->line = line;
  r->column = column;
}

// Checks the whole document before parsing: it must be valid UTF-8, contain
// no control characters other than tab and line feed, and every carriage
// return must start a CRLF line break. TOML allows control characters
// nowhere else (not in comments, nor in any kind of string), so the parser
// does not need to look for them again. Returns the offset of the first
// problem, or text.size().
inline size_t CheckInput(std::string_view text, Error* error,
                         const char** message, bool* ascii) {
  const char* data = text.data();
  const size_t size = text.size();
  *ascii = true;
#if defined(POMODORO_USE_SIMDUTF)
  *ascii = simdutf::validate_ascii(data, size);
  if (!*ascii && !simdutf::validate_utf8(data, size)) {
    *error = Error::kInvalidEncoding;
    *message = "invalid UTF-8";
    return simdutf::validate_utf8_with_errors(data, size).count;
  }
  constexpr bool kValidated = true;
#else
  constexpr bool kValidated = false;
#endif
  const auto* s = reinterpret_cast<const uint8_t*>(data);
  size_t i = 0;
  for (;;) {
    // 8 bytes at a time: flag bytes below 0x20 (other than tab and LF), DEL,
    // and (unless already validated) bytes above 0x7F.
    uint64_t mask = 0;
    // 16 bytes at a time where the compiler offers vectors (SSE2 on x86-64,
    // NEON on arm64), with the same tests; stops at the block that holds the
    // first flagged byte, which the loop below then finds.
#if defined(POMODORO_VECTOR_EXTENSIONS)
    using V = detail::V16;
    while (i + 16 <= size) {
      V b;
      memcpy(&b, data + i, 16);
      V bad = (V)(b <= 0x1F) & ~((V)(b == '\t') | (V)(b == '\n'));
      bad |= (V)(b == 0x7F);
      if (!kValidated) bad |= (V)(b >= 0x80);
      uint64_t lo, hi;
      memcpy(&lo, &bad, 8);
      memcpy(&hi, reinterpret_cast<const char*>(&bad) + 8, 8);
      if (lo | hi) break;
      i += 16;
    }
#elif defined(POMODORO_SSE2)
    {
      const __m128i k1f = _mm_set1_epi8(0x1F);
      const __m128i tab = _mm_set1_epi8('\t');
      const __m128i lf = _mm_set1_epi8('\n');
      const __m128i del = _mm_set1_epi8(0x7F);
      const __m128i high = _mm_set1_epi8(static_cast<char>(0x80));
      while (i + 16 <= size) {
        const __m128i b =
            _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        // b <= 0x1F (unsigned) but not tab or LF, DEL, and b >= 0x80.
        __m128i bad = _mm_cmpeq_epi8(_mm_min_epu8(b, k1f), b);
        bad = _mm_andnot_si128(
            _mm_or_si128(_mm_cmpeq_epi8(b, tab), _mm_cmpeq_epi8(b, lf)), bad);
        bad = _mm_or_si128(bad, _mm_cmpeq_epi8(b, del));
        if (!kValidated) bad = _mm_or_si128(bad, _mm_and_si128(b, high));
        if (_mm_movemask_epi8(bad)) break;
        i += 16;
      }
    }
#endif
    while (i + 8 <= size) {
      const uint64_t w = LoadWord(data + i);
      const uint64_t control =
          ~(((w & ~kHighs) + kOnes * 0x60) | w) & kHighs &
          ~(ExactByte(w, '\t') | ExactByte(w, '\n'));
      mask = control | ExactByte(w, 0x7F) | (kValidated ? 0 : (w & kHighs));
      if (mask) break;
      i += 8;
    }
    if (mask) {
      i += FirstByte(mask);
    } else {
      // The tail, one byte at a time.
      while (i < size) {
        const uint8_t c = s[i];
        if ((c >= 0x20 && c < 0x7F) || c == '\t' || c == '\n' ||
            (kValidated && c >= 0x80)) {
          ++i;
          continue;
        }
        break;
      }
      if (i >= size) return size;
    }
    const uint8_t c = s[i];
    if (c >= 0x80) {
      *ascii = false;
      const size_t n = Utf8SequenceLength(s + i, size - i);
      if (n == 0) {
        *error = Error::kInvalidEncoding;
        *message = "invalid UTF-8";
        return i;
      }
      i += n;
    } else if (c == '\r' && i + 1 < size && s[i + 1] == '\n') {
      i += 2;
    } else {
      *error = Error::kInvalidCharacter;
      *message = c == '\r' ? "carriage return without a line feed"
                           : "control characters are not allowed";
      return i;
    }
  }
}

// --- Numbers ----------------------------------------------------------------

// Parses a float that matches the TOML grammar, with the underscores
// removed. Overflow gives infinity and underflow zero, as strtod does.
inline bool ParseDouble(std::string_view s, double* out) {
  if (!s.empty() && s[0] == '+') s.remove_prefix(1);
#if defined(POMODORO_USE_FAST_FLOAT) ||                              \
    (defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && \
     !defined(POMODORO_NO_FROM_CHARS))
#if defined(POMODORO_USE_FAST_FLOAT)
  auto r = fast_float::from_chars(s.data(), s.data() + s.size(), *out);
#else
  auto r = std::from_chars(s.data(), s.data() + s.size(), *out);
#endif
  if (r.ptr != s.data() + s.size()) return false;
  if (r.ec == std::errc::result_out_of_range) {
    // from_chars reports both the same way. Tell them apart by the decimal
    // magnitude: with the first significant digit in the place of 10^(m-1),
    // the value lies in [10^(m-1), 10^m), so it is tiny when m <= 0. Out of
    // range values are far from 1, so the digits after the first never matter.
    const bool negative = s[0] == '-';
    size_t i = negative ? 1 : 0;
    int64_t m = 0;
    bool significant = false;
    for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
      significant = significant || s[i] != '0';
      if (significant) ++m;
    }
    if (i < s.size() && s[i] == '.') {
      for (++i; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
        if (!significant && s[i] != '0') significant = true;
        if (!significant) --m;
      }
    }
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
      ++i;
      const bool minus = i < s.size() && s[i] == '-';
      if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
      int64_t exp = 0;
      for (; i < s.size() && s[i] >= '0' && s[i] <= '9'; ++i) {
        if (exp < 1000000000) exp = exp * 10 + (s[i] - '0');
      }
      m += minus ? -exp : exp;
    }
    const bool tiny = m <= 0;
    *out = tiny ? (negative ? -0.0 : 0.0) : (negative ? -HUGE_VAL : HUGE_VAL);
    return true;
  }
  return r.ec == std::errc();
#else
  // Note: strtod honors LC_NUMERIC.
  char buf[128];
  std::string heap;
  const char* cstr;
  if (s.size() < sizeof(buf)) {
    memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    cstr = buf;
  } else {
    heap.assign(s);
    cstr = heap.c_str();
  }
  char* end;
  *out = strtod(cstr, &end);
  return end == cstr + s.size();
#endif
}

inline bool IsLeapYear(unsigned y) {
  return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
}

inline unsigned DaysInMonth(unsigned y, unsigned m) {
  static constexpr uint8_t kDays[] = {31, 28, 31, 30, 31, 30,
                                      31, 31, 30, 31, 30, 31};
  return m == 2 && IsLeapYear(y) ? 29 : kDays[m - 1];
}

// --- Key index ---------------------------------------------------------------
//
// One node per key (and per anonymous table: an element of an array of
// tables, or an inline table in an array), with the flags that the rules for
// defining tables need.
//
// Each table links its children in a list, newest first, and a key is found
// by scanning its parent's list. Most tables are small, and a short scan of
// nodes created close together stays in cache, where a document-wide hash
// table does not. A table with more than kListMax children moves them to a
// hash table keyed by (parent node, key). In particular, the keys of an
// inline table are never hashed unless it is large: once it is closed,
// nothing can look them up.

enum NodeKind : uint8_t {
  kTableNode,
  kArrayOfTablesNode,
  kValueNode,  // any other value, including inline arrays (which are frozen)
};

enum NodeFlags : uint8_t {
  kExplicit = 1 << 0,  // defined by a [header] (or [[header]])
  kDotted = 1 << 1,    // created or extended by a dotted key
  kFrozen = 1 << 2,    // an inline table: nothing may be added to it
  kHashed = 1 << 3,    // a table whose children are in the hash table
};

inline constexpr uint32_t kNoNode = 0xFFFFFFFFu;

struct Node {
  const char* key;
  uint32_t key_size;
  uint32_t parent;
  uint32_t hash;
  Id id;          // tables and arrays of tables: the container id
  uint32_t link;  // tables: the newest child; arrays of tables: the last
                  // element
  uint32_t count;  // tables: children; arrays of tables: elements
  uint32_t next;   // the next (older) sibling
  uint8_t kind;
  uint8_t flags;
};

class KeyIndex {
 public:
  static constexpr uint32_t kListMax = 8;

  void Reset() {
    nodes_.Clear();
    slots_.assign(64, 0);
    mask_ = 63;
    hashed_ = 0;
    range_ = kNoNode;
    // Vary the hash between processes (and parses), so that colliding keys
    // cannot be computed in advance.
    seed_ = Mix(reinterpret_cast<uintptr_t>(this) ^
                (reinterpret_cast<uintptr_t>(&seed_) << 16) ^ ++counter_);
  }

  uint32_t Hash(uint32_t parent, const char* p, size_t n) const {
    // Reads only the key's own bytes: it may end the input.
    uint64_t a, b;
    if (n >= 8) {
      a = LoadWord(p);
      b = LoadWord(p + n - 8);
      for (size_t i = 8; i + 8 < n; i += 8) a = Mix(a ^ LoadWord(p + i)) + b;
    } else if (n >= 4) {
      a = Load32(p);
      b = Load32(p + n - 4);
    } else if (n > 0) {
      a = static_cast<uint8_t>(p[0]) | static_cast<uint8_t>(p[n >> 1]) << 8 |
          static_cast<uint32_t>(static_cast<uint8_t>(p[n - 1])) << 16;
      b = 0;
    } else {
      a = b = 0;
    }
    const uint64_t h = Mix((a ^ seed_) * 0x9E3779B97F4A7C15ULL ^ (b << 1) ^
                           (static_cast<uint64_t>(parent) << 32 | n));
    return static_cast<uint32_t>(h ^ (h >> 32));
  }

  uint32_t Find(uint32_t parent, const char* key, uint32_t size,
                uint32_t hash) const {
    const Node& t = nodes_[parent];
    if (!(t.flags & kHashed)) {
      for (uint32_t c = t.link; c != kNoNode; c = nodes_[c].next) {
        const Node& n = nodes_[c];
        if (n.hash == hash && n.key_size == size &&
            memcmp(n.key, key, size) == 0) {
          return c;
        }
      }
      return kNoNode;
    }
    for (uint32_t i = hash & mask_;; i = (i + 1) & mask_) {
      const uint32_t s = slots_[i];
      if (s == 0) return kNoNode;
      const Node& n = nodes_[s - 1];
      if (n.hash == hash && n.parent == parent && n.key_size == size &&
          memcmp(n.key, key, size) == 0) {
        return s - 1;
      }
    }
  }

  // Adds a node under the table `parent` with a key that stays valid for the
  // whole parse. The key must not be present.
  uint32_t Add(uint32_t parent, const char* key, uint32_t size, uint32_t hash,
               uint8_t kind, uint8_t flags) {
    const uint32_t index = nodes_.size();
    if (parent < range_) range_ok_ = false;
    Node& t = nodes_[parent];
    const uint32_t next = t.link;
    t.link = index;
    const uint32_t count = ++t.count;
    const bool hashed = t.flags & kHashed;
    nodes_.Push(Node{key, size, parent, hash, 0, kNoNode, 0, next, kind, flags});
    if (hashed) {
      AddHashed(index);
    } else if (count > kListMax) {
      nodes_[parent].flags |= kHashed;
      for (uint32_t c = index; c != kNoNode; c = nodes_[c].next) AddHashed(c);
    }
    return index;
  }

  // Adds a node that is not found by key (the root, array elements).
  uint32_t AddAnonymous(uint8_t kind, uint8_t flags) {
    const uint32_t index = nodes_.size();
    nodes_.Push(Node{"", 0, kNoNode, 0, 0, kNoNode, 0, kNoNode, kind, flags});
    return index;
  }

  Node& operator[](uint32_t i) { return nodes_[i]; }

  // Elements of an array of tables: once the next element starts, nothing
  // can reach the previous one (headers name the last element), so its
  // nodes can be reused. StartElement() marks the start of an element;
  // ReuseElement() drops it if every node created since belongs to it.
  void StartElement(uint32_t element) {
    range_ = element;
    range_ok_ = true;
    range_hashed_ = hashed_;
  }
  bool ReuseElement(uint32_t element) {
    if (element != range_ || !range_ok_ || hashed_ != range_hashed_) {
      return false;
    }
    nodes_.Truncate(element);
    return true;
  }

 private:
  static uint64_t Mix(uint64_t h) {
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= h >> 33;
    return h;
  }

  static uint32_t Load32(const char* p) {
    uint32_t w;
    memcpy(&w, p, 4);
    return w;
  }

  void AddHashed(uint32_t index) {
    if (++hashed_ * 2 > slots_.size()) Grow();
    Insert(nodes_[index].hash, index);
  }

  void Insert(uint32_t hash, uint32_t index) {
    uint32_t i = hash & mask_;
    while (slots_[i] != 0) i = (i + 1) & mask_;
    slots_[i] = index + 1;
  }

  void Grow() {
    std::vector<uint32_t> old;
    old.swap(slots_);
    slots_.assign(old.size() * 2, 0);
    mask_ = static_cast<uint32_t>(slots_.size() - 1);
    for (uint32_t s : old) {
      if (s != 0) Insert(nodes_[s - 1].hash, s - 1);
    }
  }

  // Nodes in blocks: growing never copies them, and references stay valid.
  class Nodes {
   public:
    static constexpr uint32_t kBlockBits = 12;
    static constexpr uint32_t kBlockSize = 1u << kBlockBits;
    static constexpr uint32_t kFirstSize = 64;
    Node& operator[](uint32_t i) {
      return blocks_[i >> kBlockBits][i & (kBlockSize - 1)];
    }
    const Node& operator[](uint32_t i) const {
      return blocks_[i >> kBlockBits][i & (kBlockSize - 1)];
    }
    uint32_t size() const { return size_; }
    // The first block starts small and doubles, copying its nodes, until it
    // holds kBlockSize; then whole blocks are added, and nothing is copied.
    // So nodes may move only while there are fewer than kBlockSize.
    void Push(const Node& n) {
      if (size_ == capacity_) {
        if (capacity_ < kBlockSize) {
          const uint32_t grown = capacity_ ? capacity_ * 2 : kFirstSize;
          std::unique_ptr<Node[]> block(new Node[grown]);
          if (size_) memcpy(block.get(), blocks_[0].get(), size_ * sizeof(Node));
          if (blocks_.empty()) blocks_.emplace_back();
          blocks_[0] = std::move(block);
          capacity_ = grown;
        } else {
          blocks_.emplace_back(new Node[kBlockSize]);
          capacity_ += kBlockSize;
        }
      }
      (*this)[size_++] = n;
    }
    // Keep the blocks, for reuse.
    void Clear() { size_ = 0; }
    void Truncate(uint32_t size) { size_ = size; }

   private:
    std::vector<std::unique_ptr<Node[]>> blocks_;
    uint32_t size_ = 0;
    uint32_t capacity_ = 0;
  };

  Nodes nodes_;
  std::vector<uint32_t> slots_;
  uint32_t mask_ = 0;
  size_t hashed_ = 0;
  uint32_t range_ = kNoNode;  // the current element (see StartElement())
  bool range_ok_ = false;
  size_t range_hashed_ = 0;
  uint64_t seed_ = 0;
  uint64_t counter_ = 0;
};

// Stable storage for decoded keys (keys with escapes, which are not slices
// of the input).
class Arena {
 public:
  const char* Copy(const char* p, size_t n) {
    if (n > left_) {
      const size_t size = n > 2048 ? n : 4096;
      blocks_.emplace_back(new char[size]);
      cur_ = blocks_.back().get();
      left_ = size;
    }
    char* out = cur_;
    memcpy(out, p, n);
    cur_ += n;
    left_ -= n;
    return out;
  }

 private:
  std::vector<std::unique_ptr<char[]>> blocks_;
  char* cur_ = nullptr;
  size_t left_ = 0;
};

// --- Parser ------------------------------------------------------------------

template <typename Handler>
class Parser {
 public:
  Parser(std::string_view text, Handler& handler, const ParseOptions& options)
      : begin_(text.data()),
        p_(text.data()),
        end_(text.data() + text.size()),
        handler_(handler),
        options_(options) {}

  Result Run() {
    index_.Reset();
    index_.AddAnonymous(kTableNode, kExplicit);  // the root table, node 0
    section_ = 0;
    while (true) {
      SkipWs();
      if (p_ == end_) break;
      const char c = *p_;
      if (c == '\n') {
        ++p_;
        continue;
      }
      if (c == '\r') {  // CRLF (CheckInput guarantees the LF)
        p_ += 2;
        continue;
      }
      if (c == '#') {
        SkipComment();
        continue;
      }
      if (c == '[') {
        if (!ParseHeader()) break;
      } else {
        if (!ParseKeyval(section_, 0)) break;
      }
      if (!ExpectLineEnd()) break;
    }
    if (!result_) {
      LocateOffset(std::string_view(begin_, end_ - begin_), error_offset_,
                   &result_);
    }
    return result_;
  }

 private:
  // A part of a dotted key. `data` is a slice of the input, or (when the key
  // has escapes) of key_scratch_ at offset `scratch`.
  struct KeyPart {
    const char* data;
    uint32_t size;
    uint32_t scratch;
    std::string_view view() const { return {data, size}; }
  };
  static constexpr uint32_t kInInput = 0xFFFFFFFFu;

  bool Fail(const char* message, const char* at,
            Error error = Error::kSyntax) {
    if (result_) {
      result_.error = error;
      result_.message = message;
      error_offset_ = static_cast<size_t>(at - begin_);
    }
    return false;
  }

  bool Aborted() {
    return Fail("aborted by the handler", p_, Error::kAborted);
  }

  char At(const char* q) const { return q < end_ ? *q : '\0'; }

  void SkipWs() {
    while (p_ < end_ && (*p_ == ' ' || *p_ == '\t')) ++p_;
  }

  // Skips a comment up to (not including) the line break.
  void SkipComment() {
    const void* nl = memchr(p_, '\n', static_cast<size_t>(end_ - p_));
    p_ = nl ? static_cast<const char*>(nl) : end_;
  }

  // Whitespace, comments and line breaks (inside arrays and inline tables).
  void SkipWsCommentNewlines() {
    while (p_ < end_) {
      const char c = *p_;
      if (c == ' ' || c == '\t' || c == '\n') {
        ++p_;
      } else if (c == '\r') {
        p_ += 2;
      } else if (c == '#') {
        SkipComment();
      } else {
        break;
      }
    }
  }

  // After a key/value pair or a header: whitespace, an optional comment,
  // then a line break (left for the main loop) or the end.
  bool ExpectLineEnd() {
    SkipWs();
    if (p_ == end_) return true;
    const char c = *p_;
    if (c == '#') {
      SkipComment();
      return true;
    }
    if (c == '\n' || c == '\r') return true;
    return Fail("expected a line break after a key/value pair or header", p_);
  }

  // --- Strings -------------------------------------------------------------

  // Parses an escape sequence at p_ (the backslash) and appends it to `out`.
  bool ParseEscape(std::string* out) {
    const char* at = p_;
    const char c = At(p_ + 1);
    char simple = 0;
    int digits = 0;
    switch (c) {
      case 'b': simple = '\b'; break;
      case 't': simple = '\t'; break;
      case 'n': simple = '\n'; break;
      case 'f': simple = '\f'; break;
      case 'r': simple = '\r'; break;
      case 'e': simple = '\x1B'; break;
      case '"': simple = '"'; break;
      case '\\': simple = '\\'; break;
      case 'x': digits = 2; break;
      case 'u': digits = 4; break;
      case 'U': digits = 8; break;
      default:
        return Fail("invalid escape sequence", at);
    }
    p_ += 2;
    if (digits == 0) {
      out->push_back(simple);
      return true;
    }
    if (end_ - p_ < digits) return Fail("invalid escape sequence", at);
    uint32_t cp = 0;
    for (int i = 0; i < digits; ++i) {
      const int v = HexValue(p_[i]);
      if (v < 0) return Fail("invalid escape sequence", at);
      cp = (cp << 4) | static_cast<uint32_t>(v);
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return Fail("escape is not a Unicode scalar value", at,
                  Error::kInvalidValue);
    }
    p_ += digits;
    AppendUtf8(out, cp);
    return true;
  }

  // A basic string at p_ ("..."). The value is a slice of the input when it
  // has no escapes (*copied false), otherwise it is appended to `scratch`.
  bool ParseBasicString(std::string* scratch, std::string_view* out,
                        bool* copied) {
    const char* start = p_;
    const char* q = p_ + 1;
    const char* e = FindAny3(q, end_, '"', '\\', '\n');
    if (e < end_ && *e == '"') {
      *out = std::string_view(q, static_cast<size_t>(e - q));
      *copied = false;
      p_ = e + 1;
      return true;
    }
    const size_t base = scratch->size();
    scratch->append(q, static_cast<size_t>(e - q));
    p_ = e;
    while (true) {
      if (p_ == end_ || *p_ == '\n') return Fail("unterminated string", start);
      if (*p_ == '"') {
        ++p_;
        break;
      }
      if (!ParseEscape(scratch)) return false;
      e = FindAny3(p_, end_, '"', '\\', '\n');
      scratch->append(p_, static_cast<size_t>(e - p_));
      p_ = e;
    }
    *out = std::string_view(scratch->data() + base, scratch->size() - base);
    *copied = true;
    return true;
  }

  // A literal string at p_ ('...'), always a slice of the input.
  bool ParseLiteralString(std::string_view* out) {
    const char* q = p_ + 1;
    const char* e = FindAny3(q, end_, '\'', '\n', '\n');
    if (e == end_ || *e != '\'') return Fail("unterminated string", p_);
    *out = std::string_view(q, static_cast<size_t>(e - q));
    p_ = e + 1;
    return true;
  }

  // Counts the quotes `quote` at q (at most 6, which is already too many).
  int QuoteRun(const char* q, char quote) const {
    int n = 0;
    while (n < 6 && q < end_ && *q == quote) {
      ++n;
      ++q;
    }
    return n;
  }

  // A multi-line string at p_ (""" or '''). The value is a slice of the
  // input unless it has escapes or CRLF line breaks (normalized to LF).
  bool ParseMultilineString(char quote, std::string_view* out) {
    const char* start = p_;
    const bool basic = quote == '"';
    const char stop = basic ? '\\' : '\r';
    const char* s = p_ + 3;
    // A line break right after the opening delimiter is trimmed.
    if (At(s) == '\n') {
      s += 1;
    } else if (At(s) == '\r') {
      s += 2;
    }
    // Fast path: no escapes and no CR, so the value is a slice.
    const char* q = s;
    const char* e;
    while (true) {
      e = FindAny3(q, end_, quote, stop, '\r');
      if (e == end_) return Fail("unterminated multi-line string", start);
      if (*e != quote) break;
      const int run = QuoteRun(e, quote);
      if (run >= 3) {
        if (run > 5) return Fail("too many quotes in a multi-line string", e);
        *out = std::string_view(s, static_cast<size_t>(e + run - 3 - s));
        p_ = e + run;
        return true;
      }
      q = e + run;
    }
    // Slow path: build the value in scratch_.
    scratch_.assign(s, static_cast<size_t>(e - s));
    p_ = e;
    while (true) {
      const char c = *p_;
      if (c == quote) {
        const int run = QuoteRun(p_, quote);
        if (run >= 3) {
          if (run > 5) {
            return Fail("too many quotes in a multi-line string", p_);
          }
          scratch_.append(static_cast<size_t>(run - 3), quote);
          p_ += run;
          break;
        }
        scratch_.append(static_cast<size_t>(run), quote);
        p_ += run;
      } else if (c == '\r') {
        scratch_.push_back('\n');
        p_ += 2;
      } else {
        // A backslash in a basic string: a line ending backslash trims the
        // line break and all whitespace after it.
        const char* w = p_ + 1;
        while (w < end_ && (*w == ' ' || *w == '\t')) ++w;
        if (w < end_ && (*w == '\n' || *w == '\r')) {
          while (w < end_ &&
                 (*w == ' ' || *w == '\t' || *w == '\n' || *w == '\r')) {
            ++w;
          }
          p_ = w;
        } else if (!ParseEscape(&scratch_)) {
          return false;
        }
      }
      e = FindAny3(p_, end_, quote, stop, '\r');
      scratch_.append(p_, static_cast<size_t>(e - p_));
      p_ = e;
      if (p_ == end_) return Fail("unterminated multi-line string", start);
    }
    *out = scratch_;
    return true;
  }

  // --- Keys ----------------------------------------------------------------

  // Parses a (possibly dotted) key at p_ into parts_.
  bool ParseKey() {
    parts_.clear();
    key_scratch_.clear();
    while (true) {
      const char* q = p_;
      const char c = At(q);
      if (Has(c, kBare)) {
        const char* e = SkipBare(q + 1, end_);
        parts_.push_back(
            KeyPart{q, static_cast<uint32_t>(e - q), kInInput});
        p_ = e;
      } else if (c == '"' || c == '\'') {
        if (At(q + 1) == c && At(q + 2) == c) {
          return Fail("a multi-line string cannot be a key", q);
        }
        std::string_view v;
        bool copied = false;
        if (c == '"' ? !ParseBasicString(&key_scratch_, &v, &copied)
                     : !ParseLiteralString(&v)) {
          return false;
        }
        const uint32_t size = static_cast<uint32_t>(v.size());
        parts_.push_back(
            copied ? KeyPart{nullptr, size,
                             static_cast<uint32_t>(v.data() -
                                                   key_scratch_.data())}
                   : KeyPart{v.data(), size, kInInput});
      } else {
        return Fail("expected a key", q);
      }
      SkipWs();
      if (At(p_) != '.') break;
      ++p_;
      SkipWs();
    }
    for (KeyPart& part : parts_) {
      if (part.scratch != kInInput) {
        part.data = key_scratch_.data() + part.scratch;
      }
    }
    return true;
  }

  // Returns a copy of a key part that stays valid for the whole parse.
  const char* StableKey(const KeyPart& part) {
    if (part.scratch == kInInput) return part.data;
    return arena_.Copy(part.data, part.size);
  }

  // Creates a table node under `parent` and reports it.
  bool NewTable(uint32_t parent, const KeyPart& part, uint32_t hash,
                uint8_t flags, uint32_t* out) {
    const char* key = StableKey(part);
    const uint32_t node =
        index_.Add(parent, key, part.size, hash, kTableNode, flags);
    const Id id = next_id_++;
    index_[node].id = id;
    *out = node;
    if (!handler_.OnTable(Place{index_[parent].id, 0, {key, part.size}, false},
                          id)) {
      return Aborted();
    }
    return true;
  }

  // Follows (or creates) the table `part` under *node for a dotted key.
  bool DottedChild(uint32_t* node, const KeyPart& part, const char* at) {
    const uint32_t hash = index_.Hash(*node, part.data, part.size);
    const uint32_t child = index_.Find(*node, part.data, part.size, hash);
    if (child == kNoNode) return NewTable(*node, part, hash, kDotted, node);
    Node& n = index_[child];
    if (n.kind != kTableNode) {
      return Fail(n.kind == kValueNode
                      ? "a dotted key cannot extend a value"
                      : "a dotted key cannot extend an array of tables",
                  at, Error::kDuplicateKey);
    }
    if (n.flags & kFrozen) {
      return Fail("an inline table cannot be extended", at,
                  Error::kDuplicateKey);
    }
    if (n.flags & kExplicit) {
      return Fail("a dotted key cannot extend a table defined by a header", at,
                  Error::kDuplicateKey);
    }
    n.flags |= kDotted;
    *node = child;
    return true;
  }

  // Follows (or creates) the table `part` under *node for a header prefix.
  bool HeaderChild(uint32_t* node, const KeyPart& part, const char* at) {
    const uint32_t hash = index_.Hash(*node, part.data, part.size);
    const uint32_t child = index_.Find(*node, part.data, part.size, hash);
    if (child == kNoNode) return NewTable(*node, part, hash, 0, node);
    const Node& n = index_[child];
    if (n.kind == kArrayOfTablesNode) {
      *node = n.link;
      return true;
    }
    if (n.kind == kValueNode) {
      return Fail("a table header cannot extend a value", at,
                  Error::kDuplicateKey);
    }
    if (n.flags & kFrozen) {
      return Fail("an inline table cannot be extended", at,
                  Error::kDuplicateKey);
    }
    *node = child;
    return true;
  }

  // --- Structure -------------------------------------------------------------

  // A [table] or [[array of tables]] header at p_.
  bool ParseHeader() {
    const char* at = p_;
    const bool array = At(p_ + 1) == '[';
    p_ += array ? 2 : 1;
    SkipWs();
    const char* key_at = p_;
    if (!ParseKey()) return false;
    if (At(p_) != ']' || (array && At(p_ + 1) != ']')) {
      return Fail(array ? "expected ']]' to close the header"
                        : "expected ']' to close the header",
                  p_);
    }
    p_ += array ? 2 : 1;
    uint32_t node = 0;
    const size_t n = parts_.size();
    for (size_t i = 0; i + 1 < n; ++i) {
      if (!HeaderChild(&node, parts_[i], key_at)) return false;
    }
    const KeyPart& last = parts_[n - 1];
    const uint32_t hash = index_.Hash(node, last.data, last.size);
    uint32_t child = index_.Find(node, last.data, last.size, hash);
    if (!array) {
      if (child == kNoNode) {
        if (!NewTable(node, last, hash, kExplicit, &child)) return false;
      } else {
        Node& c = index_[child];
        if (c.kind != kTableNode || (c.flags & (kExplicit | kDotted |
                                                kFrozen))) {
          return Fail(c.kind == kArrayOfTablesNode
                          ? "a table header names an array of tables"
                          : "table defined more than once",
                      at, Error::kDuplicateKey);
        }
        c.flags |= kExplicit;
      }
      section_ = child;
      return true;
    }
    if (child == kNoNode) {
      const char* key = StableKey(last);
      child = index_.Add(node, key, last.size, hash, kArrayOfTablesNode, 0);
      const Id id = next_id_++;
      index_[child].id = id;
      const Place place{index_[node].id, 0, {key, last.size}, false};
      bool ok;
      if constexpr (requires { handler_.OnArrayOfTables(place, id); }) {
        ok = handler_.OnArrayOfTables(place, id);
      } else {
        ok = handler_.OnArray(place, id);
      }
      if (!ok) return Aborted();
    } else if (index_[child].kind != kArrayOfTablesNode) {
      return Fail(index_[child].kind == kValueNode
                      ? "an array of tables header names a value"
                      : "an array of tables header names a table",
                  at, Error::kDuplicateKey);
    }
    index_.ReuseElement(index_[child].link);
    const uint32_t element = index_.AddAnonymous(kTableNode, kExplicit);
    index_.StartElement(element);
    const Id id = next_id_++;
    index_[element].id = id;
    Node& aot = index_[child];
    const Place place{aot.id, aot.count, {}, true};
    aot.count++;
    aot.link = element;
    section_ = element;
    if (!handler_.OnTable(place, id)) return Aborted();
    return true;
  }

  // A key/value pair at p_, in the table `table`.
  bool ParseKeyval(uint32_t table, uint32_t depth) {
    const char* key_at = p_;
    if (!ParseKey()) return false;
    // ParseKey() skipped the blanks after the key.
    if (At(p_) != '=') return Fail("expected '=' after a key", p_);
    ++p_;
    if (p_ < end_ && *p_ == ' ' && (p_ + 1 == end_ || p_[1] > ' ')) {
      ++p_;  // the usual single space
    } else {
      SkipWs();
    }
    uint32_t node = table;
    const size_t n = parts_.size();
    // In an inline table, the tables that a dotted key creates are nested
    // inline tables too (and are written that way), so they count.
    if (depth > 0 && n > 1) {
      if (depth + n - 2 >= options_.max_depth) {
        return Fail("nesting too deep", key_at, Error::kDepthExceeded);
      }
      depth += static_cast<uint32_t>(n - 1);
    }
    for (size_t i = 0; i + 1 < n; ++i) {
      if (!DottedChild(&node, parts_[i], key_at)) return false;
    }
    const KeyPart& last = parts_[n - 1];
    const uint32_t hash = index_.Hash(node, last.data, last.size);
    if (index_.Find(node, last.data, last.size, hash) != kNoNode) {
      return Fail("duplicate key", key_at, Error::kDuplicateKey);
    }
    if (p_ == end_) return Fail("expected a value", p_);
    const char* key = StableKey(last);
    const uint32_t size = last.size;
    const uint32_t child = index_.Add(
        node, key, size, hash, *p_ == '{' ? kTableNode : kValueNode, 0);
    // Note: parts_ is reused by nested keys from here on.
    return ParseValue(Place{index_[node].id, 0, {key, size}, false}, child,
                      depth);
  }

  // A value at p_. For an inline table, `node` is its key index node (or
  // kNoNode in an array, where one is created).
  bool ParseValue(const Place& place, uint32_t node, uint32_t depth) {
    if (p_ == end_) return Fail("expected a value", p_);
    bool ok;
    switch (*p_) {
      case '"':
      case '\'': {
        const char q = *p_;
        std::string_view v;
        if (At(p_ + 1) == q && At(p_ + 2) == q) {
          if (!ParseMultilineString(q, &v)) return false;
        } else if (q == '"') {
          bool copied;
          scratch_.clear();
          if (!ParseBasicString(&scratch_, &v, &copied)) return false;
        } else {
          if (!ParseLiteralString(&v)) return false;
        }
        ok = handler_.OnString(place, v);
        break;
      }
      case '[':
        return ParseArray(place, depth);
      case '{':
        return ParseInlineTable(place, node, depth);
      case 't':
        if (end_ - p_ >= 4 && memcmp(p_, "true", 4) == 0) {
          p_ += 4;
          ok = handler_.OnBool(place, true);
          break;
        }
        return Fail("invalid value", p_);
      case 'f':
        if (end_ - p_ >= 5 && memcmp(p_, "false", 5) == 0) {
          p_ += 5;
          ok = handler_.OnBool(place, false);
          break;
        }
        return Fail("invalid value", p_);
      case '0': case '1': case '2': case '3': case '4':
      case '5': case '6': case '7': case '8': case '9':
        // HH: starts a time, YYYY- a date (123e-5 is a float).
        if ((end_ - p_ >= 3 && IsDigit(p_[1]) && p_[2] == ':') ||
            (end_ - p_ >= 5 && IsDigit(p_[1]) && IsDigit(p_[2]) &&
             IsDigit(p_[3]) && p_[4] == '-')) {
          return ParseDatetime(place);
        }
        return ParseNumber(place);
      case '+': case '-': case 'i': case 'n':
        return ParseNumber(place);
      default:
        return Fail("expected a value", p_);
    }
    return ok || Aborted();
  }

  bool ParseArray(const Place& place, uint32_t depth) {
    if (depth >= options_.max_depth) {
      return Fail("nesting too deep", p_, Error::kDepthExceeded);
    }
    const Id id = next_id_++;
    if (!handler_.OnArray(place, id)) return Aborted();
    ++p_;
    uint32_t index = 0;
    while (true) {
      SkipWsCommentNewlines();
      if (At(p_) == ']') {
        ++p_;
        return handler_.OnArrayEnd(id) || Aborted();
      }
      if (!ParseValue(Place{id, index++, {}, true}, kNoNode, depth + 1)) {
        return false;
      }
      SkipWsCommentNewlines();
      const char c = At(p_);
      if (c == ',') {
        ++p_;
      } else if (c == ']') {
        ++p_;
        return handler_.OnArrayEnd(id) || Aborted();
      } else {
        return Fail("expected ',' or ']' in an array", p_);
      }
    }
  }

  bool ParseInlineTable(const Place& place, uint32_t node, uint32_t depth) {
    if (depth >= options_.max_depth) {
      return Fail("nesting too deep", p_, Error::kDepthExceeded);
    }
    if (node == kNoNode) node = index_.AddAnonymous(kTableNode, 0);
    const Id id = next_id_++;
    index_[node].id = id;
    if (!handler_.OnTable(place, id)) return Aborted();
    ++p_;
    while (true) {
      SkipWsCommentNewlines();
      if (At(p_) == '}') {
        ++p_;
        break;
      }
      if (!ParseKeyval(node, depth + 1)) return false;
      SkipWsCommentNewlines();
      const char c = At(p_);
      if (c == ',') {
        ++p_;
      } else if (c == '}') {
        ++p_;
        break;
      } else {
        return Fail("expected ',' or '}' in an inline table", p_);
      }
    }
    index_[node].flags |= kFrozen;
    return true;
  }

  // --- Scalars -------------------------------------------------------------

  // Digits of `base` with single underscores between them, from q (which
  // must start with a digit). Accumulates into *value (if not null) and
  // sets *overflow when the value exceeds `limit`.
  const char* ScanDigits(const char* q, const char* e, int base,
                         uint64_t* value, uint64_t limit, bool* overflow) {
    uint64_t v = value ? *value : 0;
    bool need_digit = true;
    while (q < e) {
      const char c = *q;
      int d;
      if (c == '_') {
        if (need_digit) return nullptr;
        need_digit = true;
        ++q;
        continue;
      }
      d = base == 16 ? HexValue(c) : (IsDigit(c) ? c - '0' : -1);
      if (d < 0 || d >= base) break;
      if (value && !*overflow) {
        const uint64_t ud = static_cast<uint64_t>(d);
        if (v > (limit - ud) / static_cast<uint64_t>(base)) {
          *overflow = true;
        } else {
          v = v * static_cast<uint64_t>(base) + ud;
        }
      }
      need_digit = false;
      ++q;
    }
    if (need_digit) return nullptr;
    if (value) *value = v;
    return q;
  }

  bool ParseNumber(const Place& place) {
    const char* s = p_;
    {
      // Fast path: a decimal integer of up to 18 digits (which cannot
      // overflow) without underscores, not followed by more of a number.
      const char* q = s;
      const bool negative = *q == '-';
      if (*q == '+' || *q == '-') ++q;
      const char* digits = q;
      uint64_t v = 0;
      while (q < end_ && q - digits < 18 && IsDigit(*q)) {
        v = v * 10 + static_cast<uint64_t>(*q - '0');
        ++q;
      }
      if (q > digits && (q == end_ || !Has(*q, kNumber)) &&
          (*digits != '0' || q - digits == 1)) {
        p_ = q;
        const int64_t value = static_cast<int64_t>(v);
        return handler_.OnInteger(place, negative ? -value : value) ||
               Aborted();
      }
    }
    const char* e = s;
    while (e < end_ && Has(*e, kNumber)) ++e;
    p_ = e;
    const char* d = s;
    bool negative = false;
    if (*d == '+' || *d == '-') {
      negative = *d == '-';
      ++d;
    }
    if (d == e) return Fail("invalid number", s);
    // inf and nan.
    if (*d == 'i' || *d == 'n') {
      const std::string_view rest(d, static_cast<size_t>(e - d));
      if (rest == "inf") {
        return handler_.OnFloat(place, negative ? -HUGE_VAL : HUGE_VAL) ||
               Aborted();
      }
      if (rest == "nan") {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        return handler_.OnFloat(place, negative ? -nan : nan) || Aborted();
      }
      return Fail("invalid value", s);
    }
    if (!IsDigit(*d)) return Fail("invalid number", s);
    // 0x, 0o and 0b integers.
    if (*d == '0' && e - d > 1 && (d[1] == 'x' || d[1] == 'o' || d[1] == 'b')) {
      if (d != s) return Fail("a prefixed integer cannot have a sign", s);
      const int base = d[1] == 'x' ? 16 : d[1] == 'o' ? 8 : 2;
      uint64_t value = 0;
      bool overflow = false;
      const char* q = d + 2;
      if (q == e || *q == '_') return Fail("invalid number", s);
      q = ScanDigits(q, e, base, &value,
                     static_cast<uint64_t>(INT64_MAX), &overflow);
      if (q != e) return Fail("invalid number", s);
      if (overflow) {
        return Fail("integer out of range", s, Error::kInvalidValue);
      }
      return handler_.OnInteger(place, static_cast<int64_t>(value)) ||
             Aborted();
    }
    // Decimal: the integer part. No leading zeros.
    if (*d == '0' && d + 1 < e && (IsDigit(d[1]) || d[1] == '_')) {
      return Fail("leading zeros are not allowed", s);
    }
    uint64_t value = 0;
    bool overflow = false;
    const uint64_t limit =
        negative ? static_cast<uint64_t>(INT64_MAX) + 1 : INT64_MAX;
    const char* q = ScanDigits(d, e, 10, &value, limit, &overflow);
    if (!q) return Fail("invalid number", s);
    if (q == e) {
      if (overflow) {
        return Fail("integer out of range", s, Error::kInvalidValue);
      }
      const int64_t v =
          negative ? static_cast<int64_t>(0 - value) : static_cast<int64_t>(value);
      return handler_.OnInteger(place, v) || Aborted();
    }
    // A float: optional fraction, then optional exponent.
    bool dot = false;
    if (*q == '.') {
      dot = true;
      if (q + 1 >= e || !IsDigit(q[1])) return Fail("invalid float", s);
      q = ScanDigits(q + 1, e, 10, nullptr, 0, nullptr);
      if (!q) return Fail("invalid float", s);
    }
    if (q < e && (*q == 'e' || *q == 'E')) {
      ++q;
      if (q < e && (*q == '+' || *q == '-')) ++q;
      if (q >= e || !IsDigit(*q)) return Fail("invalid float", s);
      q = ScanDigits(q, e, 10, nullptr, 0, nullptr);
      if (!q) return Fail("invalid float", s);
    } else if (!dot) {
      return Fail("invalid number", s);
    }
    if (q != e) return Fail("invalid float", s);
    double v;
    const size_t n = static_cast<size_t>(e - s);
    if (!memchr(s, '_', n)) {
      if (!ParseDouble(std::string_view(s, n), &v)) {
        return Fail("invalid float", s);
      }
      return handler_.OnFloat(place, v) || Aborted();
    }
    // Copy without underscores.
    char buf[128];
    std::string heap;
    char* out = buf;
    if (n > sizeof(buf)) {
      heap.resize(n);
      out = heap.data();
    }
    size_t len = 0;
    for (const char* c = s; c < e; ++c) {
      if (*c != '_') out[len++] = *c;
    }
    if (!ParseDouble(std::string_view(out, len), &v)) {
      return Fail("invalid float", s);
    }
    return handler_.OnFloat(place, v) || Aborted();
  }

  // Two digits at q, or -1.
  static int TwoDigits(const char* q) {
    if (!IsDigit(q[0]) || !IsDigit(q[1])) return -1;
    return (q[0] - '0') * 10 + (q[1] - '0');
  }

  // HH:MM[:SS[.fraction]] at *q.
  bool ParseTime(const char** q, Datetime* dt) {
    const char* t = *q;
    const char* s = t;
    if (end_ - t < 5 || t[2] != ':') return Fail("invalid time", s);
    const int hour = TwoDigits(t);
    const int minute = TwoDigits(t + 3);
    if (hour < 0 || minute < 0) return Fail("invalid time", s);
    t += 5;
    int second = 0;
    uint32_t nanosecond = 0;
    if (At(t) == ':') {
      if (end_ - t < 3) return Fail("invalid time", s);
      second = TwoDigits(t + 1);
      if (second < 0) return Fail("invalid time", s);
      t += 3;
      if (At(t) == '.') {
        ++t;
        if (!IsDigit(At(t))) return Fail("invalid time", s);
        int digits = 0;
        while (t < end_ && IsDigit(*t)) {
          if (digits < 9) {
            nanosecond = nanosecond * 10 + static_cast<uint32_t>(*t - '0');
            ++digits;
          }
          ++t;
        }
        for (; digits < 9; ++digits) nanosecond *= 10;
      }
    }
    if (hour > 23 || minute > 59 || second > 60) {
      return Fail("invalid time", s, Error::kInvalidValue);
    }
    dt->hour = static_cast<uint8_t>(hour);
    dt->minute = static_cast<uint8_t>(minute);
    dt->second = static_cast<uint8_t>(second);
    dt->nanosecond = nanosecond;
    *q = t;
    return true;
  }

  bool ParseDatetime(const Place& place) {
    const char* s = p_;
    const char* q = s;
    Datetime dt;
    if (q[2] == ':') {
      dt.kind = DatetimeKind::kLocalTime;
      if (!ParseTime(&q, &dt)) return false;
    } else {
      if (end_ - q < 10 || q[4] != '-' || q[7] != '-') {
        return Fail("invalid date", s);
      }
      const int y1 = TwoDigits(q);
      const int y2 = TwoDigits(q + 2);
      const int month = TwoDigits(q + 5);
      const int day = TwoDigits(q + 8);
      if (y1 < 0 || y2 < 0 || month < 0 || day < 0) {
        return Fail("invalid date", s);
      }
      const unsigned year = static_cast<unsigned>(y1 * 100 + y2);
      if (month < 1 || month > 12 || day < 1 ||
          static_cast<unsigned>(day) > DaysInMonth(year, month)) {
        return Fail("invalid date", s, Error::kInvalidValue);
      }
      dt.year = static_cast<uint16_t>(year);
      dt.month = static_cast<uint8_t>(month);
      dt.day = static_cast<uint8_t>(day);
      q += 10;
      const char c = At(q);
      if (c == 'T' || c == 't' ||
          (c == ' ' && end_ - q >= 4 && IsDigit(q[1]) && IsDigit(q[2]) &&
           q[3] == ':')) {
        ++q;
        if (!ParseTime(&q, &dt)) return false;
        const char o = At(q);
        if (o == 'Z' || o == 'z') {
          dt.kind = DatetimeKind::kOffsetDateTime;
          ++q;
        } else if (o == '+' || o == '-') {
          if (end_ - q < 6 || q[3] != ':') return Fail("invalid offset", q);
          const int oh = TwoDigits(q + 1);
          const int om = TwoDigits(q + 4);
          if (oh < 0 || om < 0) return Fail("invalid offset", q);
          if (oh > 23 || om > 59) {
            return Fail("invalid offset", q, Error::kInvalidValue);
          }
          const int minutes = oh * 60 + om;
          dt.offset_minutes = static_cast<int16_t>(o == '-' ? -minutes : minutes);
          dt.kind = DatetimeKind::kOffsetDateTime;
          q += 6;
        } else {
          dt.kind = DatetimeKind::kLocalDateTime;
        }
      } else {
        dt.kind = DatetimeKind::kLocalDate;
      }
    }
    p_ = q;
    return handler_.OnDatetime(place, dt) || Aborted();
  }

  const char* const begin_;
  const char* p_;
  const char* const end_;
  Handler& handler_;
  const ParseOptions options_;
  Result result_;
  size_t error_offset_ = 0;
  KeyIndex index_;
  Arena arena_;
  Id next_id_ = 1;
  uint32_t section_ = 0;  // the node of the table that keys go into
  std::vector<KeyPart> parts_;
  std::string key_scratch_;
  std::string scratch_;
};

}  // namespace detail

inline size_t FormatDatetime(const Datetime& dt, char* out) {
  char* o = out;
  auto two = [&o](unsigned v) {
    *o++ = static_cast<char>('0' + v / 10 % 10);
    *o++ = static_cast<char>('0' + v % 10);
  };
  if (dt.kind != DatetimeKind::kLocalTime) {
    two(dt.year / 100u);
    two(dt.year % 100u);
    *o++ = '-';
    two(dt.month);
    *o++ = '-';
    two(dt.day);
    if (dt.kind == DatetimeKind::kLocalDate) return static_cast<size_t>(o - out);
    *o++ = 'T';
  }
  two(dt.hour);
  *o++ = ':';
  two(dt.minute);
  *o++ = ':';
  two(dt.second);
  // Fields are reduced to their digits, so that an unvalidated Datetime
  // cannot write past kMaxDatetimeLength bytes.
  if (uint32_t ns = dt.nanosecond % 1000000000u; ns != 0) {
    *o++ = '.';
    char digits[9];
    for (int i = 8; i >= 0; --i) {
      digits[i] = static_cast<char>('0' + ns % 10);
      ns /= 10;
    }
    int n = 9;
    while (digits[n - 1] == '0') --n;
    memcpy(o, digits, static_cast<size_t>(n));
    o += n;
  }
  if (dt.kind == DatetimeKind::kOffsetDateTime) {
    if (dt.offset_minutes == 0) {
      *o++ = 'Z';
    } else {
      const int m = dt.offset_minutes < 0 ? -dt.offset_minutes
                                          : dt.offset_minutes;
      *o++ = dt.offset_minutes < 0 ? '-' : '+';
      two(static_cast<unsigned>(m / 60));
      *o++ = ':';
      two(static_cast<unsigned>(m % 60));
    }
  }
  return static_cast<size_t>(o - out);
}

template <typename Handler>
Result Parse(std::string_view input, Handler& handler,
             const ParseOptions& options) {
  Result result;
  // Offsets, key sizes, node indices and ids are 32-bit.
  if (input.size() >= std::numeric_limits<uint32_t>::max()) {
    result.error = Error::kInputTooLarge;
    result.message = "the input is 4 GiB or larger";
    result.line = 1;
    result.column = 1;
    return result;
  }
  // A UTF-8 byte order mark is ignored.
  if (input.size() >= 3 && memcmp(input.data(), "\xEF\xBB\xBF", 3) == 0) {
    input.remove_prefix(3);
  }
  Error error = Error::kNone;
  const char* message = "";
  bool ascii = true;
  const size_t bad = detail::CheckInput(input, &error, &message, &ascii);
  if (bad != input.size()) {
    result.error = error;
    result.message = message;
    detail::LocateOffset(input, bad, &result);
    return result;
  }
  if (!handler.OnStart(ascii)) {
    result.error = Error::kAborted;
    result.message = "aborted by the handler";
    return result;
  }
  detail::Parser<Handler> parser(input, handler, options);
  return parser.Run();
}

}  // namespace pomodoro

#endif  // POMODORO_POMODORO_HPP_
