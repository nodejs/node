// igname -- a small, fast, exception-free YAML 1.2 event parser.
//
// SPDX-License-Identifier: MIT
//
// igname parses a YAML 1.2 character stream and reports it as a sequence of
// events to a handler supplied as a template parameter. It does not build a
// document tree: the handler (for example a binding that creates JavaScript
// values) builds whatever representation it needs directly, so no intermediate
// copy of the document exists.
//
//   struct MyHandler : igname::BaseHandler {
//     bool OnScalar(std::string_view value, igname::ScalarStyle style,
//                   const igname::NodeInfo& info) { ...; return true; }
//     ...
//   };
//   MyHandler handler;
//   igname::Result result = igname::Parse(input, handler);
//   if (!result) { /* result.message, result.line, result.column */ }
//
// Design notes:
//  * No exceptions and no RTTI. Errors are reported through Result.
//  * Every handler method returns bool; returning false aborts parsing with
//    Error::kAborted (useful when the embedder has a pending exception).
//  * String views passed to the handler are only valid for the duration of
//    the call. Scalars are slices of the input whenever possible (plain
//    single-line scalars, quoted scalars without escapes or line folding);
//    otherwise they point into a scratch buffer that is reused.
//  * The input may be UTF-8 (with or without BOM), UTF-16 or UTF-32 (detected
//    per YAML 1.2 section 5.2). Line breaks are normalized to '\n'.
//  * Optional dependencies, enabled by defining before including this header:
//      IGNAME_USE_SIMDUTF    use simdutf for UTF-8 validation ("simdutf.h")
//      IGNAME_USE_FAST_FLOAT use fast_float for float parsing
//                            ("fast_float/fast_float.h")
//    Without them, portable fallbacks are used (std::from_chars for floats
//    where the standard library provides it, strtod otherwise; define
//    IGNAME_NO_FROM_CHARS to force strtod, and snprintf in the emitter).

#ifndef IGNAME_IGNAME_HPP_
#define IGNAME_IGNAME_HPP_

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(IGNAME_COMPILED) || defined(IGNAME_IMPLEMENTATION)
#if defined(IGNAME_USE_SIMDUTF)
#include "simdutf.h"
#endif

#if defined(IGNAME_USE_FAST_FLOAT)
#include "fast_float/fast_float.h"
#else
#include <charconv>
#endif
#endif

#if defined(IGNAME_COMPILED)
#if defined(IGNAME_SHARED)
#if defined(_WIN32)
#if defined(IGNAME_IMPLEMENTATION)
#define IGNAME_API __declspec(dllexport)
#else
#define IGNAME_API __declspec(dllimport)
#endif
#else
#define IGNAME_API __attribute__((visibility("default")))
#endif
#else
#define IGNAME_API
#endif
#define IGNAME_DEF IGNAME_API
#else
#define IGNAME_API
#define IGNAME_DEF inline
#endif

#define IGNAME_VERSION_MAJOR 0  // x-release-please-major
#define IGNAME_VERSION_MINOR 1  // x-release-please-minor
#define IGNAME_VERSION_PATCH 1  // x-release-please-patch

namespace igname {

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

enum class ScalarStyle : uint8_t {
  kPlain,
  kSingleQuoted,
  kDoubleQuoted,
  kLiteral,
  kFolded,
};

enum class CollectionStyle : uint8_t {
  kBlock,
  kFlow,
};

// A position in the input. Both fields are 1-based; `column` counts bytes.
struct Mark {
  uint32_t line = 0;
  uint32_t column = 0;
};

// Node properties and position. `tag` is the fully resolved tag (for example
// "tag:yaml.org,2002:str"), "!" for the non-specific tag, or empty when the
// node has no tag. `anchor` is empty when the node has no anchor.
struct NodeInfo {
  std::string_view anchor;
  std::string_view tag;
  Mark mark;
};

enum class Error : uint8_t {
  kNone = 0,
  kInvalidEncoding,   // malformed UTF-8/16/32
  kInvalidCharacter,  // a character that may not appear in a YAML stream
  kSyntax,            // the input is not valid YAML
  kDepthExceeded,     // nesting exceeded ParseOptions::max_depth
  kAborted,           // a handler method returned false
  kInputTooLarge,     // the input is 2 GiB or larger
};

struct Result {
  Error error = Error::kNone;
  const char* message = "";  // static string, never null
  uint32_t line = 0;         // 1-based line of the error
  uint32_t column = 0;       // 1-based column of the error, in code points
  explicit operator bool() const { return error == Error::kNone; }
};

struct ParseOptions {
  // Maximum nesting depth of collections. Bounds the parser's recursion.
  uint32_t max_depth = 512;
};

// A handler that accepts every event. Derive from it and shadow the methods
// you need; dispatch is static, so there is no virtual call overhead.
struct BaseHandler {
  bool OnStreamStart() { return true; }
  bool OnStreamEnd() { return true; }
  bool OnDocumentStart(bool /*explicit_start*/) { return true; }
  bool OnDocumentEnd(bool /*explicit_end*/) { return true; }
  bool OnSequenceStart(CollectionStyle, const NodeInfo&) { return true; }
  bool OnSequenceEnd() { return true; }
  bool OnMappingStart(CollectionStyle, const NodeInfo&) { return true; }
  bool OnMappingEnd() { return true; }
  bool OnScalar(std::string_view, ScalarStyle, const NodeInfo&) { return true; }
  bool OnAlias(std::string_view /*name*/, const Mark&) { return true; }
};

template <typename Handler>
Result Parse(std::string_view input, Handler& handler,
             const ParseOptions& options = {});

// --- Core schema (YAML 1.2.2 section 10.3) ---------------------------------

enum class ScalarKind : uint8_t { kNull, kBool, kInt, kFloat, kString };

struct ScalarValue {
  ScalarKind kind = ScalarKind::kString;
  bool boolean = false;
  // kInt: true when the integer does not fit in int64_t. `number` then holds
  // the nearest double, and the source text can be used for a big integer.
  bool overflow = false;
  int64_t integer = 0;
  double number = 0;  // kFloat, or the approximation of an overflowing kInt
};

enum class ResolveStatus : uint8_t {
  kOk,          // `out` holds the value
  kInvalid,     // a core schema tag whose value does not match, e.g. !!int x
  kUnknownTag,  // a tag outside the core schema; `out` is a kString
};

// Resolves a scalar according to the core schema. Untagged plain scalars are
// matched against the null/bool/int/float patterns; other untagged scalars
// and scalars tagged "!" are strings. The core schema tags
// (tag:yaml.org,2002:{null,bool,int,float,str}) force the type.
IGNAME_API ResolveStatus ResolveScalar(std::string_view value,
                                       ScalarStyle style,
                                       std::string_view tag, ScalarValue* out);

// Resolves an untagged plain scalar. Never fails.
IGNAME_API ScalarValue ResolvePlainScalar(std::string_view value);

inline constexpr std::string_view kCoreTagPrefix = "tag:yaml.org,2002:";

// ---------------------------------------------------------------------------
// Implementation
// ---------------------------------------------------------------------------

namespace detail {

enum : uint16_t {
  kWhite = 1 << 0,        // space, tab
  kFlowIndicator = 1 << 1,  // , [ ] { }
  kIndicator = 1 << 2,    // c-indicator
  kWordChar = 1 << 3,     // ns-word-char: [0-9A-Za-z-]
  kUriChar = 1 << 4,      // ns-uri-char (without the %HH form)
  kPlainStopBlock = 1 << 5,  // characters that interrupt a plain scalar scan
  kPlainStopFlow = 1 << 6,
  kAnchorStop = 1 << 7,   // characters that end an anchor or alias name
  kFlowSkipStop = 1 << 8,   // characters of interest when skipping flow
  kQuoteStop = 1 << 9,      // ' and \n
  kDoubleQuoteStop = 1 << 10,  // " \\ and \n
  kNonStringStart = 1 << 11,   // may start a non-string plain scalar
};

struct CharTable {
  uint16_t bits[256];
  constexpr CharTable() : bits{} {
    bits[static_cast<uint8_t>(' ')] |= kWhite | kAnchorStop;
    bits[static_cast<uint8_t>('\t')] |= kWhite | kAnchorStop;
    bits[static_cast<uint8_t>('\n')] |=
        kPlainStopBlock | kPlainStopFlow | kAnchorStop;
    for (char c : std::string_view(",[]{}")) {
      bits[static_cast<uint8_t>(c)] |= kFlowIndicator | kPlainStopFlow |
                                       kAnchorStop;
    }
    for (char c : std::string_view("-?:,[]{}#&*!|>'\"%@`")) {
      bits[static_cast<uint8_t>(c)] |= kIndicator;
    }
    for (int c = '0'; c <= '9'; ++c) bits[c] |= kWordChar | kUriChar;
    for (int c = 'a'; c <= 'z'; ++c) bits[c] |= kWordChar | kUriChar;
    for (int c = 'A'; c <= 'Z'; ++c) bits[c] |= kWordChar | kUriChar;
    bits[static_cast<uint8_t>('-')] |= kWordChar | kUriChar;
    for (char c : std::string_view("#;/?:@&=+$,_.!~*'()[]")) {
      bits[static_cast<uint8_t>(c)] |= kUriChar;
    }
    for (char c : std::string_view(":#")) {
      bits[static_cast<uint8_t>(c)] |= kPlainStopBlock | kPlainStopFlow;
    }
    for (char c : std::string_view("[]{}\"'#\n")) {
      bits[static_cast<uint8_t>(c)] |= kFlowSkipStop;
    }
    // The first characters ResolvePlainScalar() switches on.
    for (char c : std::string_view("~nNtTfF-+.0123456789")) {
      bits[static_cast<uint8_t>(c)] |= kNonStringStart;
    }
    for (char c : std::string_view("'\n")) {
      bits[static_cast<uint8_t>(c)] |= kQuoteStop;
    }
    for (char c : std::string_view("\"\\\n")) {
      bits[static_cast<uint8_t>(c)] |= kDoubleQuoteStop;
    }
  }
};

inline constexpr CharTable kChars{};

inline bool Has(char c, uint16_t mask) {
  return (kChars.bits[static_cast<uint8_t>(c)] & mask) != 0;
}
inline bool IsWhite(char c) { return c == ' ' || c == '\t'; }
inline bool IsFlowIndicator(char c) { return Has(c, kFlowIndicator); }
inline bool IsTagChar(char c) {
  // ns-tag-char: ns-uri-char minus '!' and the flow indicators. '%' escapes
  // are validated separately.
  return (Has(c, kUriChar) && c != '!' && !IsFlowIndicator(c)) || c == '%';
}

// --- SWAR (8 bytes at a time, portable) ------------------------------------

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

inline int FirstByte(uint64_t mask) { return std::countr_zero(mask) >> 3; }

// Returns the first position in [q, end) holding a, b or c, or end.
inline const char* FindAny3(const char* q, const char* end, char a, char b,
                            char c) {
  while (end - q >= 8) {
    const uint64_t w = LoadWord(q);
    const uint64_t m = MatchByte(w, a) | MatchByte(w, b) | MatchByte(w, c);
    if (m) return q + FirstByte(m);
    q += 8;
  }
  while (q < end && *q != a && *q != b && *q != c) ++q;
  return q;
}

// Returns the first position in [q, end) that is not a space.
inline const char* SkipSpaces(const char* q, const char* end) {
  while (end - q >= 8) {
    const uint64_t x = LoadWord(q) ^ (kOnes * ' ');
    if (x) return q + FirstByte(x);
    q += 8;
  }
  while (q < end && *q == ' ') ++q;
  return q;
}

inline int HexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

inline void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// Returns the offset of the first invalid byte, or `size` if `data` is valid
// UTF-8 (no overlong forms, no surrogates, nothing above U+10FFFF).
#if defined(IGNAME_COMPILED) && !defined(IGNAME_IMPLEMENTATION)
IGNAME_API size_t ValidateUtf8(const char* data, size_t size);
IGNAME_API void LocateOffset(std::string_view text, size_t offset, Result* r);
IGNAME_API void FindNonPrintable(std::string_view text,
                                 std::vector<uint32_t>* out);
IGNAME_API bool PrepareInput(std::string_view in, std::string* storage,
                             std::string_view* out, bool* non_printable,
                             Result* r);
#else
IGNAME_DEF size_t ValidateUtf8(const char* data, size_t size) {
#if defined(IGNAME_USE_SIMDUTF)
  if (simdutf::validate_utf8(data, size)) return size;
  return simdutf::validate_utf8_with_errors(data, size).count;
#else
  const auto* s = reinterpret_cast<const uint8_t*>(data);
  size_t i = 0;
  while (i < size) {
    // ASCII fast path, 8 bytes at a time.
    while (i + 8 <= size) {
      uint64_t word;
      memcpy(&word, s + i, 8);
      if (word & 0x8080808080808080ULL) break;
      i += 8;
    }
    if (i >= size) break;
    uint8_t c = s[i];
    if (c < 0x80) {
      ++i;
      continue;
    }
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
      return i;
    }
    if (i + n > size) return i;
    for (size_t k = 1; k < n; ++k) {
      if ((s[i + k] & 0xC0) != 0x80) return i;
      cp = (cp << 6) | (s[i + k] & 0x3F);
    }
    if ((n == 2 && cp < 0x80) || (n == 3 && cp < 0x800) ||
        (n == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
      return i;
    }
    i += n;
  }
  return size;
#endif
}

// Computes a 1-based line and code point column for an offset.
IGNAME_DEF void LocateOffset(std::string_view text, size_t offset,
                                Result* r) {
  uint32_t line = 1;
  size_t line_start = 0;
  for (size_t i = 0; i < offset && i < text.size(); ++i) {
    if (text[i] == '\n') {
      ++line;
      line_start = i + 1;
    }
  }
  uint32_t column = 1;
  for (size_t i = line_start; i < offset && i < text.size(); ++i) {
    if ((static_cast<uint8_t>(text[i]) & 0xC0) != 0x80) ++column;
  }
  r->line = line;
  r->column = column;
}

// Appends the offsets of DEL, the C1 controls other than NEL, U+FFFE and
// U+FFFF in valid UTF-8 `text`.
IGNAME_DEF void FindNonPrintable(std::string_view text,
                                    std::vector<uint32_t>* out) {
  const char* begin = text.data();
  const char* end = begin + text.size();
  for (const char* q = begin;
       (q = FindAny3(q, end, '\x7F', '\xC2', '\xEF')) < end; ++q) {
    const auto c = static_cast<uint8_t>(*q);
    bool bad = c == 0x7F;
    if (c == 0xC2) {
      const auto next = static_cast<uint8_t>(q[1]);  // valid UTF-8: q + 1 < end
      bad = next <= 0x9F && next != 0x85;
    } else if (c == 0xEF) {
      bad = static_cast<uint8_t>(q[1]) == 0xBF &&
            (static_cast<uint8_t>(q[2]) & 0xFE) == 0xBE;
    }
    if (bad) out->push_back(static_cast<uint32_t>(q - begin));
  }
}

inline bool FailInput(Result* r, Error error, const char* message,
                      std::string_view text, size_t offset) {
  r->error = error;
  r->message = message;
  LocateOffset(text, offset, r);
  return false;
}

// Transcodes UTF-16 or UTF-32 input to UTF-8.
inline bool Transcode(std::string_view in, int unit, bool big_endian,
                      std::string* out, Result* r) {
  const auto* s = reinterpret_cast<const uint8_t*>(in.data());
  const size_t n = in.size() / unit;
  if (in.size() % unit != 0) {
    return FailInput(r, Error::kInvalidEncoding, "truncated UTF-16/32 input",
                     {}, 0);
  }
  auto read = [&](size_t i) -> uint32_t {
    const uint8_t* p = s + i * unit;
    if (unit == 2) {
      return big_endian ? (p[0] << 8 | p[1]) : (p[1] << 8 | p[0]);
    }
    return big_endian ? (uint32_t{p[0]} << 24 | p[1] << 16 | p[2] << 8 | p[3])
                      : (uint32_t{p[3]} << 24 | p[2] << 16 | p[1] << 8 | p[0]);
  };
  out->clear();
  out->reserve(in.size());
  for (size_t i = 0; i < n; ++i) {
    uint32_t cp = read(i);
    if (unit == 2 && cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n) {
      uint32_t lo = read(i + 1);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        ++i;
      }
    }
    if ((cp >= 0xD800 && cp <= 0xDFFF) || cp > 0x10FFFF) {
      return FailInput(r, Error::kInvalidEncoding, "invalid UTF-16/32 input",
                       *out, out->size());
    }
    AppendUtf8(out, cp);
  }
  return true;
}

// Prepares the input for parsing: detects the encoding, transcodes to UTF-8
// if needed, strips a leading BOM, validates, rejects C0 control characters
// and normalizes line breaks to '\n'. `storage` receives a copy only when one
// is needed. `*non_printable` is set if the text contains DEL, a C1 control
// other than NEL, U+FFFE or U+FFFF, which YAML allows only in quoted scalars
// (the parser checks where they are).
IGNAME_DEF bool PrepareInput(std::string_view in, std::string* storage,
                                std::string_view* out, bool* non_printable,
                                Result* r) {
  const auto* b = reinterpret_cast<const uint8_t*>(in.data());
  const size_t n = in.size();
  int unit = 1;
  bool big_endian = false;
  size_t skip = 0;
  if (n >= 4 && b[0] == 0 && b[1] == 0 && b[2] == 0xFE && b[3] == 0xFF) {
    unit = 4, big_endian = true, skip = 4;
  } else if (n >= 4 && b[0] == 0xFF && b[1] == 0xFE && b[2] == 0 &&
             b[3] == 0) {
    unit = 4, skip = 4;
  } else if (n >= 4 && b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] != 0) {
    unit = 4, big_endian = true;
  } else if (n >= 4 && b[0] != 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) {
    unit = 4;
  } else if (n >= 2 && b[0] == 0xFE && b[1] == 0xFF) {
    unit = 2, big_endian = true, skip = 2;
  } else if (n >= 2 && b[0] == 0xFF && b[1] == 0xFE) {
    unit = 2, skip = 2;
  } else if (n >= 2 && b[0] == 0 && b[1] != 0) {
    unit = 2, big_endian = true;
  } else if (n >= 2 && b[0] != 0 && b[1] == 0) {
    unit = 2;
  } else if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
    skip = 3;
  }

  std::string_view text = in.substr(skip);
  bool validated = false;
  if (unit != 1) {
    if (!Transcode(text, unit, big_endian, storage, r)) return false;
    text = *storage;
    validated = true;
    // A BOM may remain if one was both implied and present; drop it.
    if (text.size() >= 3 && text.substr(0, 3) == "\xEF\xBB\xBF") {
      text.remove_prefix(3);
    }
  }
#if defined(IGNAME_USE_SIMDUTF)
  if (!validated) {
    if (!simdutf::validate_utf8(text.data(), text.size())) {
      size_t bad = ValidateUtf8(text.data(), text.size());
      return FailInput(r, Error::kInvalidEncoding, "invalid UTF-8", text,
                       bad);
    }
    validated = true;
  }
#endif

  // Reject C0 control characters other than tab and line breaks, note
  // whether there are carriage returns to normalize or non-printable
  // characters and (unless already done) validate UTF-8. Words of eight
  // printable ASCII bytes are skipped without looking at the individual
  // bytes.
  bool has_cr = false;
  bool has_non_printable = false;
  const char* data = text.data();
  const size_t size = text.size();
  size_t i = 0;
  while (i < size) {
    if (i + 8 <= size) {
      uint64_t w;
      memcpy(&w, data + i, 8);
      constexpr uint64_t k7F = 0x7F7F7F7F7F7F7F7FULL;
      constexpr uint64_t k80 = 0x8080808080808080ULL;
      // High bit set in each byte that is < 0x20, exact (no carries).
      const uint64_t control = ~(((w & k7F) + 0x6060606060606060ULL) | w) & k80;
      // ... that is '\n' or '\t' (exact zero-byte tests).
      const uint64_t xn = w ^ 0x0A0A0A0A0A0A0A0AULL;
      const uint64_t xt = w ^ 0x0909090909090909ULL;
      const uint64_t newline = ~(((xn & k7F) + k7F) | xn) & k80;
      const uint64_t tab = ~(((xt & k7F) + k7F) | xt) & k80;
      // High bit set in each byte that is DEL or non-ASCII.
      const uint64_t del_or_non_ascii = ((w & k7F) + 0x0101010101010101ULL) | w;
      if (((control & ~newline & ~tab) | (del_or_non_ascii & k80)) == 0) {
        i += 8;
        continue;
      }
    }
    const auto c = static_cast<uint8_t>(data[i]);
    if (c < 0x20) {
      if (c == '\r') {
        has_cr = true;
      } else if (c != '\n' && c != '\t') {
        return FailInput(r, Error::kInvalidCharacter,
                         "control characters are not allowed", text, i);
      }
      ++i;
    } else if (c >= 0x80) {
      // Validate one UTF-8 sequence, then look for C1 controls (C2 80-9F,
      // but NEL is C2 85) and U+FFFE/U+FFFF (EF BF BE/BF).
      const size_t seq = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
      if (!validated) {
        const size_t len = size - i < seq ? size - i : seq;
        if (ValidateUtf8(data + i, len) != len || len != seq) {
          return FailInput(r, Error::kInvalidEncoding, "invalid UTF-8", text,
                           i);
        }
      }
      if (c == 0xC2) {
        const auto next = static_cast<uint8_t>(data[i + 1]);
        if (next <= 0x9F && next != 0x85) has_non_printable = true;
      } else if (c == 0xEF && static_cast<uint8_t>(data[i + 1]) == 0xBF &&
                 (static_cast<uint8_t>(data[i + 2]) & 0xFE) == 0xBE) {
        has_non_printable = true;
      }
      i += seq;
    } else {
      if (c == 0x7F) has_non_printable = true;
      ++i;
    }
  }
  if (has_cr) {
    std::string normalized;
    normalized.reserve(text.size());
    for (size_t k = 0; k < text.size(); ++k) {
      const char c = text[k];
      if (c == '\r') {
        normalized.push_back('\n');
        if (k + 1 < text.size() && text[k + 1] == '\n') ++k;
      } else {
        normalized.push_back(c);
      }
    }
    *storage = std::move(normalized);
    text = *storage;
  }
  *out = text;
  *non_printable = has_non_printable;
  return true;
}
#endif  // !IGNAME_COMPILED || IGNAME_IMPLEMENTATION

template <typename Handler>
class Parser {
 public:
  // `non_printable` says whether the text may contain characters that are
  // allowed only in quoted scalars (see PrepareInput()).
  Parser(std::string_view text, Handler& handler, const ParseOptions& options,
         bool non_printable)
      : p_(text.data()),
        end_(text.data() + text.size()),
        line_start_(text.data()),
        begin_(text.data()),
        handler_(handler),
        options_(options) {
    if (non_printable) FindNonPrintable(text, &non_printable_);
  }

  Result Run() {
    if (!handler_.OnStreamStart()) Abort();
    if (ok_) ParseStream();
    // Non-printable characters that no quoted scalar contained.
    if (ok_ && next_non_printable_ < non_printable_.size()) {
      FailNonPrintable();
    }
    if (ok_ && !handler_.OnStreamEnd()) Abort();
    return result_;
  }

 private:
  // Context for parsing a node's content.
  struct Props {
    std::string_view anchor;
    bool has_tag = false;
    bool any = false;
    Mark mark;
  };

  // --- Errors -------------------------------------------------------------

  bool Fail(const char* message, Error error = Error::kSyntax) {
    if (ok_) {
      ok_ = false;
      result_.error = error;
      result_.message = message;
      result_.line = line_ + 1;
      uint32_t column = 1;
      for (const char* q = line_start_; q < p_ && q < end_; ++q) {
        if ((static_cast<uint8_t>(*q) & 0xC0) != 0x80) ++column;
      }
      result_.column = column;
    }
    return false;
  }

  bool Abort() { return Fail("aborted by handler", Error::kAborted); }

  // Reports the next non-printable character that is not in a quoted
  // scalar.
  bool FailNonPrintable() {
    if (ok_) {
      ok_ = false;
      result_.error = Error::kInvalidCharacter;
      result_.message = "non-printable characters are allowed only in quoted "
                        "scalars";
      LocateOffset(std::string_view(begin_, end_ - begin_),
                   non_printable_[next_non_printable_], &result_);
    }
    return false;
  }

  // After a quoted scalar that started at `open`: non-printable characters
  // before it are errors, and those inside it are allowed. (Quoted scalars
  // are parsed in input order.)
  bool QuotedScalar(const char* open) {
    if (non_printable_.empty()) return true;  // the common case
    const auto start = static_cast<size_t>(open - begin_);
    const auto stop = static_cast<size_t>(p_ - begin_);
    size_t& i = next_non_printable_;
    if (i < non_printable_.size() && non_printable_[i] < start) {
      return FailNonPrintable();
    }
    while (i < non_printable_.size() && non_printable_[i] < stop) ++i;
    return true;
  }

  struct DepthGuard {
    explicit DepthGuard(Parser* parser) : parser_(parser) {
      ok = ++parser_->depth_ <= parser_->options_.max_depth;
      if (!ok) parser_->Fail("maximum nesting depth exceeded",
                             Error::kDepthExceeded);
    }
    ~DepthGuard() { --parser_->depth_; }
    Parser* parser_;
    bool ok;
  };

  // --- Low-level scanning ---------------------------------------------------

  bool AtEnd() const { return p_ >= end_; }
  char Peek(size_t k = 0) const { return p_ + k < end_ ? p_[k] : '\0'; }
  bool IsBlankZ(const char* q) const {
    return q >= end_ || *q == ' ' || *q == '\t' || *q == '\n';
  }
  int Column() const { return static_cast<int>(p_ - line_start_); }
  Mark Here() const {
    return Mark{line_ + 1, static_cast<uint32_t>(p_ - line_start_) + 1};
  }

  // Number of leading spaces on the current line (cached per line).
  int LineIndent() {
    if (indent_line_ != line_start_) {
      indent_ = static_cast<int>(SkipSpaces(line_start_, end_) - line_start_);
      indent_line_ = line_start_;
    }
    return indent_;
  }

  // True if only whitespace precedes `q` on the current line.
  bool OnlyWhiteBefore(const char* q) const {
    while (q > line_start_ && IsWhite(q[-1])) --q;
    return q == line_start_;
  }

  // Consumes the '\n' at p_.
  void NextLine() {
    ++p_;
    ++line_;
    line_start_ = p_;
  }

  void SkipWhite() {
    p_ = SkipSpaces(p_, end_);
    while (p_ < end_ && IsWhite(*p_)) ++p_;
  }

  void SkipToEol() {
    const void* nl = memchr(p_, '\n', end_ - p_);
    p_ = nl ? static_cast<const char*>(nl) : end_;
  }

  bool IsCommentStart() const {
    return p_ < end_ && *p_ == '#' && (p_ == line_start_ || IsWhite(p_[-1]));
  }

  static bool IsDocMarker(const char* q, const char* end) {
    return end - q >= 3 &&
           ((q[0] == '-' && q[1] == '-' && q[2] == '-') ||
            (q[0] == '.' && q[1] == '.' && q[2] == '.')) &&
           (end - q == 3 || q[3] == ' ' || q[3] == '\t' || q[3] == '\n');
  }

  // A document marker at the start of the current line.
  bool AtDocMarker() const {
    return p_ == line_start_ && IsDocMarker(p_, end_);
  }
  bool AtDocStart() const { return AtDocMarker() && *p_ == '-'; }
  bool AtDocEnd() const { return AtDocMarker() && *p_ == '.'; }

  // Skips whitespace, comments and line breaks. Returns true if p_ ends up at
  // the first non-white character of its line.
  bool SkipToContent() {
    const char* start = p_;
    if (p_ < end_ && !IsWhite(*p_) && *p_ != '\n' && *p_ != '#') {
      return OnlyWhiteBefore(start);
    }
    bool crossed = false;
    for (;;) {
      SkipWhite();
      if (p_ >= end_) break;
      if (*p_ == '#') {
        if (!IsCommentStart()) break;
        SkipToEol();
        continue;
      }
      if (*p_ == '\n') {
        NextLine();
        crossed = true;
        p_ = SkipSpaces(p_, end_);
        indent_ = static_cast<int>(p_ - line_start_);
        indent_line_ = line_start_;
        continue;
      }
      break;
    }
    return crossed || OnlyWhiteBefore(start);
  }

  // Ensures the rest of the line holds only whitespace and a comment.
  bool ExpectLineEnd(const char* message) {
    SkipWhite();
    if (p_ >= end_ || *p_ == '\n') return true;
    if (IsCommentStart()) {
      SkipToEol();
      return true;
    }
    return Fail(message);
  }

  bool IsBlockSeqEntry() const { return Peek() == '-' && IsBlankZ(p_ + 1); }
  bool IsExplicitKey() const { return Peek() == '?' && IsBlankZ(p_ + 1); }
  bool IsBlockValue() const { return Peek() == ':' && IsBlankZ(p_ + 1); }
  bool IsFlowValue(const char* q) const {
    return q < end_ && *q == ':' &&
           (IsBlankZ(q + 1) || IsFlowIndicator(q[1]));
  }

  // ns-plain-first(c)
  bool PlainFirstOk(const char* q, bool flow) const {
    if (q >= end_) return false;
    char c = *q;
    if (IsWhite(c) || c == '\n') return false;
    if (!Has(c, kIndicator)) return true;
    if (c == '-' || c == '?' || c == ':') {
      const char* r = q + 1;
      return !IsBlankZ(r) && !(flow && IsFlowIndicator(*r));
    }
    return false;
  }

  // Scans a line of a plain scalar starting at q. Returns where the scan
  // stopped: a line break, the end of input, a ": " value indicator, a
  // comment, or (in flow context) a flow indicator.
  const char* ScanPlainLine(const char* q, bool flow) const {
    if (!flow) {
      for (;; ++q) {
        q = FindAny3(q, end_, ':', '#', '\n');
        if (q >= end_ || *q == '\n') return q;
        if (*q == ':') {
          if (IsBlankZ(q + 1)) return q;
        } else if (IsWhite(q[-1])) {
          return q;  // a comment
        }
      }
    }
    for (; q < end_; ++q) {
      const char c = *q;
      if (!Has(c, kPlainStopFlow)) continue;
      if (c == ':') {
        if (IsBlankZ(q + 1) || (flow && IsFlowIndicator(q[1]))) break;
        continue;
      }
      if (c == '#') {
        if (IsWhite(q[-1])) break;
        continue;
      }
      break;  // '\n' or a flow indicator
    }
    return q;
  }

  static const char* TrimRight(const char* begin, const char* end) {
    while (end > begin && IsWhite(end[-1])) --end;
    return end;
  }

  // Skips a quoted scalar on the current line, starting at its opening
  // quote. Returns nullptr if it does not end on this line.
  const char* SkipQuotedInLine(const char* q, const char* limit) const {
    const char quote = *q++;
    const uint16_t stop = quote == '"' ? kDoubleQuoteStop : kQuoteStop;
    while (q < limit && *q != '\n') {
      if (!Has(*q, stop)) {
        ++q;
        continue;
      }
      if (quote == '"' && *q == '\\') {
        q += 2;
        continue;
      }
      if (*q == quote) {
        if (quote == '\'' && q + 1 < limit && q[1] == '\'') {
          q += 2;
          continue;
        }
        return q + 1;
      }
      ++q;
    }
    return nullptr;
  }

  // Skips a flow collection on the current line, starting at its opening
  // bracket. Returns nullptr if it does not end on this line. Tracks whether
  // the scan is inside a plain scalar, where quotes and ':' are ordinary
  // characters ("[a 'b, -'c', :'d']" holds no quoted scalars).
  const char* SkipFlowInLine(const char* q, const char* limit) const {
    int depth = 0;
    bool plain = false;     // inside a plain scalar
    bool json_end = false;  // after a quoted scalar or a collection
    while (q < limit) {
      if (plain) {
        // Spaces do not end a plain scalar; ':', '#', flow indicators,
        // quotes and line breaks need a look.
        while (q < limit && !Has(*q, kPlainStopFlow | kFlowSkipStop)) ++q;
        if (q >= limit) break;
      }
      const char c = *q;
      switch (c) {
        case ' ':
        case '\t':
          ++q;
          continue;
        case '\n':
          return nullptr;
        case '[':
        case '{':
          ++depth;
          plain = json_end = false;
          ++q;
          continue;
        case ']':
        case '}':
          if (--depth == 0) return q + 1;
          plain = false;
          json_end = true;
          ++q;
          continue;
        case ',':
          plain = json_end = false;
          ++q;
          continue;
        case '#':
          if (IsWhite(q[-1])) return nullptr;  // a comment
          break;
        case ':': {
          const char next = q + 1 < limit ? q[1] : '\n';
          if (json_end || IsWhite(next) || next == '\n' ||
              IsFlowIndicator(next)) {
            plain = json_end = false;  // a value indicator
            ++q;
            continue;
          }
          break;
        }
        default:
          break;
      }
      if (plain) {  // a quote or ':' inside a plain scalar
        ++q;
        continue;
      }
      // The start of a node.
      json_end = false;
      if (c == '"' || c == '\'') {
        q = SkipQuotedInLine(q, limit);
        if (!q) return nullptr;
        json_end = true;
        continue;
      }
      const char next = q + 1 < limit ? q[1] : '\n';
      if (c == '!' && next == '<') {  // a verbatim tag may hold '[' ']'
        q += 2;
        while (q < limit && *q != '>' && *q != '\n') ++q;
        if (q < limit && *q == '>') ++q;
        continue;
      }
      if (c == '&' || c == '!' || c == '*') {  // properties, aliases
        ++q;
        while (q < limit && !Has(*q, kAnchorStop)) ++q;
        continue;
      }
      if (!((c == '-' || c == '?') && (IsWhite(next) || next == '\n'))) {
        plain = true;
      }
      ++q;
    }
    return nullptr;
  }

  // Looks ahead from q for an implicit key on the current line: optional
  // properties, a single-line node, optional spaces and a ':' value
  // indicator. Implicit keys are limited to 1024 characters (approximated
  // here in bytes with headroom for multi-byte characters).
  bool ImplicitKeyAhead(const char* q, bool flow) {
    if (q == key_memo_pos_ && flow == key_memo_flow_) return key_memo_result_;
    key_memo_pos_ = q;
    key_memo_flow_ = flow;
    key_memo_result_ = ScanImplicitKey(q, flow);
    return key_memo_result_;
  }

  bool ScanImplicitKey(const char* q, bool flow) {
    const char* limit = end_ - q > 4096 ? q + 4096 : end_;
    // Properties.
    for (;;) {
      if (q < limit && *q == '&') {
        ++q;
        while (q < limit && !Has(*q, kAnchorStop)) ++q;
      } else if (q < limit && *q == '!') {
        ++q;
        if (q < limit && *q == '<') {
          while (q < limit && *q != '>' && *q != '\n') ++q;
          if (q < limit && *q == '>') ++q;
        } else {
          while (q < limit && (IsTagChar(*q) || *q == '!')) ++q;
        }
      } else {
        break;
      }
      while (q < limit && IsWhite(*q)) ++q;
    }
    if (q >= limit) return false;
    bool json_like = false;
    const char c = *q;
    if (c == '"' || c == '\'') {
      q = SkipQuotedInLine(q, limit);
      if (!q) return false;
      json_like = true;
    } else if (c == '[' || c == '{') {
      q = SkipFlowInLine(q, limit);
      if (!q) return false;
      json_like = true;
    } else if (c == '*') {
      ++q;
      while (q < limit && !Has(*q, kAnchorStop)) ++q;
    } else if (c == ':' && (flow ? IsFlowValue(q) : IsBlankZ(q + 1))) {
      return true;  // an empty key
    } else {
      if (!PlainFirstOk(q, flow)) return false;
      const char* stop = ScanPlainLine(q, flow);
      plain_memo_start_ = q;
      plain_memo_stop_ = stop;
      plain_memo_flow_ = flow;
      if (stop >= limit) return false;
      q = stop;
    }
    while (q < limit && IsWhite(*q)) ++q;
    if (q >= end_ || *q != ':') return false;
    if (flow) return json_like || IsFlowValue(q);
    return IsBlankZ(q + 1);
  }

  // --- Events ---------------------------------------------------------------

  NodeInfo Info(const Props& props) const {
    NodeInfo info;
    info.anchor = props.anchor;
    if (props.has_tag) info.tag = tag_;
    info.mark = props.mark;
    return info;
  }

  bool EmitScalar(std::string_view value, ScalarStyle style,
                  const Props& props) {
    if (!handler_.OnScalar(value, style, Info(props))) return Abort();
    return true;
  }

  bool EmitEmpty(const Props& props) {
    Props p = props;
    if (!p.any) p.mark = Here();
    return EmitScalar({}, ScalarStyle::kPlain, p);
  }

  // --- Properties -----------------------------------------------------------

  bool ParseAnchorName(std::string_view* name) {
    ++p_;  // '&' or '*'
    const char* start = p_;
    while (p_ < end_ && !Has(*p_, kAnchorStop)) ++p_;
    if (p_ == start) return Fail("expected an anchor or alias name");
    *name = std::string_view(start, p_ - start);
    return true;
  }

  // Appends `s` to tag_, decoding %HH escapes.
  bool AppendUri(std::string_view s) {
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == '%') {
        const int hi = i + 2 < s.size() ? HexValue(s[i + 1]) : -1;
        const int lo = i + 2 < s.size() ? HexValue(s[i + 2]) : -1;
        if (hi < 0 || lo < 0) return Fail("invalid URI escape in tag");
        tag_.push_back(static_cast<char>(hi << 4 | lo));
        i += 2;
      } else {
        tag_.push_back(s[i]);
      }
    }
    return true;
  }

  bool ParseTag() {
    const char* start = p_;
    ++p_;  // '!'
    tag_.clear();
    if (Peek() == '<') {
      ++p_;
      const char* uri = p_;
      while (p_ < end_ && (Has(*p_, kUriChar) || *p_ == '%')) ++p_;
      if (Peek() != '>' || p_ == uri) return Fail("invalid verbatim tag");
      std::string_view verbatim(uri, p_ - uri);
      ++p_;
      if (verbatim == "!") return Fail("invalid verbatim tag");
      return AppendUri(verbatim);
    }
    // Named handle "!word!", secondary handle "!!" or primary handle "!".
    const char* q = p_;
    while (q < end_ && Has(*q, kWordChar)) ++q;
    std::string_view handle("!");
    if (q < end_ && *q == '!') {
      handle = std::string_view(start, q + 1 - start);
      p_ = q + 1;
    }
    const char* suffix = p_;
    while (p_ < end_ && IsTagChar(*p_)) ++p_;
    std::string_view suf(suffix, p_ - suffix);
    if (suf.empty()) {
      if (handle == "!") {
        tag_ = "!";  // non-specific tag
        return true;
      }
      return Fail("expected a tag suffix");
    }
    std::string_view prefix;
    if (!LookupTagHandle(handle, &prefix)) {
      return Fail("undefined tag handle");
    }
    tag_.append(prefix);
    return AppendUri(suf);
  }

  bool LookupTagHandle(std::string_view handle, std::string_view* prefix) {
    for (const auto& [h, p] : tag_handles_) {
      if (h == handle) {
        *prefix = p;
        return true;
      }
    }
    if (handle == "!") {
      *prefix = "!";
      return true;
    }
    if (handle == "!!") {
      *prefix = kCoreTagPrefix;
      return true;
    }
    return false;
  }

  // Parses node properties (an anchor and/or a tag, in either order) on the
  // current line.
  bool ParseProperties(Props* props, bool flow) {
    if (!props->any) {
      props->any = true;
      props->mark = Here();
    }
    bool have_anchor = !props->anchor.empty();
    for (;;) {
      if (Peek() == '&') {
        if (have_anchor) return Fail("a node may have only one anchor");
        if (!ParseAnchorName(&props->anchor)) return false;
        have_anchor = true;
      } else if (Peek() == '!') {
        if (props->has_tag) return Fail("a node may have only one tag");
        if (!ParseTag()) return false;
        props->has_tag = true;
      } else {
        break;
      }
      if (!(IsBlankZ(p_) || (flow && IsFlowIndicator(*p_)))) {
        return Fail("expected whitespace after node properties");
      }
      const char* q = p_;
      while (q < end_ && IsWhite(*q)) ++q;
      if (q < end_ && ((*q == '&' && !have_anchor) ||
                       (*q == '!' && !props->has_tag))) {
        p_ = q;
        continue;
      }
      break;
    }
    return true;
  }

  // --- Scalars --------------------------------------------------------------

  // Parses a plain scalar at p_. Continuation lines must be indented by at
  // least `min_indent` spaces.
  bool ParsePlain(int min_indent, bool flow, bool multiline,
                  std::string_view* out) {
    const char* start = p_;
    const char* stop = p_ == plain_memo_start_ && flow == plain_memo_flow_
                           ? plain_memo_stop_
                           : ScanPlainLine(p_, flow);
    const char* seg_end = TrimRight(p_, stop);
    bool copied = false;
    while (multiline && stop < end_ && *stop == '\n') {
      // Look ahead for a continuation line.
      const char* q = stop;
      uint32_t lines = 0;
      const char* ls = nullptr;
      int breaks = 0;
      const char* text = nullptr;
      for (;;) {
        ++q;  // past '\n'
        ++lines;
        ++breaks;
        ls = q;
        const char* r = SkipSpaces(q, end_);
        const int indent = static_cast<int>(r - q);
        const char* t = r;
        while (t < end_ && IsWhite(*t)) ++t;
        if (t >= end_) break;
        if (*t == '\n') {
          q = t;
          continue;
        }
        if (indent == 0 && IsDocMarker(q, end_)) break;
        if (indent < min_indent || *t == '#') break;
        if (*t == ':' &&
            (IsBlankZ(t + 1) || (flow && IsFlowIndicator(t[1])))) {
          break;
        }
        if (flow && IsFlowIndicator(*t)) break;
        text = t;
        break;
      }
      if (!text) break;
      if (!copied) {
        scratch_.assign(start, seg_end);
        copied = true;
      }
      if (breaks == 1) {
        scratch_.push_back(' ');
      } else {
        scratch_.append(breaks - 1, '\n');
      }
      line_ += lines;
      line_start_ = ls;
      p_ = text;
      stop = ScanPlainLine(p_, flow);
      seg_end = TrimRight(p_, stop);
      scratch_.append(p_, seg_end);
    }
    p_ = seg_end;
    *out = copied ? std::string_view(scratch_)
                  : std::string_view(start, seg_end - start);
    return true;
  }

  // Handles a line break inside a quoted scalar (p_ at '\n'): folds it and
  // any following empty lines, and positions p_ at the next content.
  bool FoldQuotedBreak(int min_indent, bool escaped) {
    int breaks = 0;
    for (;;) {
      NextLine();
      ++breaks;
      const char* r = p_;
      while (r < end_ && *r == ' ') ++r;
      const int indent = static_cast<int>(r - p_);
      const char* t = r;
      while (t < end_ && IsWhite(*t)) ++t;
      if (indent == 0 && IsDocMarker(p_, end_)) {
        return Fail("document marker inside a quoted scalar");
      }
      if (t >= end_) {
        p_ = t;
        return Fail("unterminated quoted scalar");
      }
      if (*t == '\n') {
        p_ = t;
        continue;
      }
      if (indent < min_indent) {
        p_ = t;
        return Fail("insufficient indentation in a quoted scalar");
      }
      p_ = t;
      break;
    }
    if (escaped) {
      scratch_.append(breaks - 1, '\n');
    } else if (breaks == 1) {
      scratch_.push_back(' ');
    } else {
      scratch_.append(breaks - 1, '\n');
    }
    return true;
  }

  bool ParseEscape() {
    // p_ at '\\'
    if (p_ + 1 >= end_) return Fail("unterminated double-quoted scalar");
    const char e = p_[1];
    p_ += 2;
    int digits = 0;
    switch (e) {
      case '0': scratch_.push_back('\0'); return true;
      case 'a': scratch_.push_back('\a'); return true;
      case 'b': scratch_.push_back('\b'); return true;
      case 't':
      case '\t': scratch_.push_back('\t'); return true;
      case 'n': scratch_.push_back('\n'); return true;
      case 'v': scratch_.push_back('\v'); return true;
      case 'f': scratch_.push_back('\f'); return true;
      case 'r': scratch_.push_back('\r'); return true;
      case 'e': scratch_.push_back('\x1B'); return true;
      case ' ': scratch_.push_back(' '); return true;
      case '"': scratch_.push_back('"'); return true;
      case '/': scratch_.push_back('/'); return true;
      case '\\': scratch_.push_back('\\'); return true;
      case 'N': scratch_.append("\xC2\x85"); return true;
      case '_': scratch_.append("\xC2\xA0"); return true;
      case 'L': scratch_.append("\xE2\x80\xA8"); return true;
      case 'P': scratch_.append("\xE2\x80\xA9"); return true;
      case 'x': digits = 2; break;
      case 'u': digits = 4; break;
      case 'U': digits = 8; break;
      default:
        p_ -= 2;
        return Fail("invalid escape sequence");
    }
    uint32_t cp = 0;
    for (int i = 0; i < digits; ++i) {
      const int v = p_ < end_ ? HexValue(*p_) : -1;
      if (v < 0) return Fail("invalid escape sequence");
      cp = cp << 4 | v;
      ++p_;
    }
    if (digits == 4 && cp >= 0xD800 && cp <= 0xDBFF && end_ - p_ >= 6 &&
        p_[0] == '\\' && p_[1] == 'u') {
      // A UTF-16 surrogate pair written as two escapes.
      uint32_t lo = 0;
      bool valid = true;
      for (int i = 2; i < 6; ++i) {
        const int v = HexValue(p_[i]);
        if (v < 0) valid = false;
        lo = lo << 4 | (v < 0 ? 0 : v);
      }
      if (valid && lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        p_ += 6;
      }
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
      return Fail("invalid Unicode escape");
    }
    AppendUtf8(&scratch_, cp);
    return true;
  }

  bool ParseDoubleQuoted(int min_indent, bool single_line,
                         std::string_view* out) {
    const char* open = p_;
    return ParseDoubleQuotedText(min_indent, single_line, out) &&
           QuotedScalar(open);
  }

  bool ParseSingleQuoted(int min_indent, bool single_line,
                         std::string_view* out) {
    const char* open = p_;
    return ParseSingleQuotedText(min_indent, single_line, out) &&
           QuotedScalar(open);
  }

  bool ParseDoubleQuotedText(int min_indent, bool single_line,
                             std::string_view* out) {
    ++p_;
    const char* start = p_;
    const char* q = FindAny3(p_, end_, '"', '\\', '\n');
    if (q < end_ && *q == '"') {
      *out = std::string_view(start, q - start);
      p_ = q + 1;
      return true;
    }
    scratch_.assign(start, q < end_ && *q == '\n' ? TrimRight(start, q) : q);
    p_ = q;
    for (;;) {
      if (p_ >= end_) return Fail("unterminated double-quoted scalar");
      const char c = *p_;
      if (c == '"') {
        ++p_;
        break;
      }
      if (c == '\\') {
        if (p_ + 1 < end_ && p_[1] == '\n') {
          if (single_line) return Fail("unterminated double-quoted scalar");
          ++p_;
          if (!FoldQuotedBreak(min_indent, true)) return false;
          continue;
        }
        if (!ParseEscape()) return false;
        continue;
      }
      if (c == '\n') {
        if (single_line) return Fail("unterminated double-quoted scalar");
        if (!FoldQuotedBreak(min_indent, false)) return false;
        continue;
      }
      const char* run = p_;
      p_ = FindAny3(p_, end_, '"', '\\', '\n');
      scratch_.append(run, p_ < end_ && *p_ == '\n' ? TrimRight(run, p_) : p_);
    }
    *out = scratch_;
    return true;
  }

  bool ParseSingleQuotedText(int min_indent, bool single_line,
                             std::string_view* out) {
    ++p_;
    const char* start = p_;
    const char* q = FindAny3(p_, end_, '\'', '\n', '\n');
    if (q < end_ && *q == '\'' && !(q + 1 < end_ && q[1] == '\'')) {
      *out = std::string_view(start, q - start);
      p_ = q + 1;
      return true;
    }
    scratch_.clear();
    p_ = start;
    for (;;) {
      const char* run = p_;
      p_ = FindAny3(p_, end_, '\'', '\n', '\n');
      if (p_ >= end_) return Fail("unterminated single-quoted scalar");
      if (*p_ == '\'') {
        scratch_.append(run, p_);
        if (p_ + 1 < end_ && p_[1] == '\'') {
          scratch_.push_back('\'');
          p_ += 2;
          continue;
        }
        ++p_;
        break;
      }
      // '\n'
      scratch_.append(run, TrimRight(run, p_));
      if (single_line) return Fail("unterminated single-quoted scalar");
      if (!FoldQuotedBreak(min_indent, false)) return false;
    }
    *out = scratch_;
    return true;
  }

  // Parses a literal or folded block scalar. `n` is the indentation of the
  // parent node.
  bool ParseBlockScalar(int n, const Props& props) {
    Props p = props;
    if (!p.any) p.mark = Here();
    const bool folded = *p_ == '>';
    ++p_;
    int chomp = 0;  // -1 strip, 0 clip, +1 keep
    int explicit_indent = 0;
    for (int i = 0; i < 2; ++i) {
      const char c = Peek();
      if ((c == '-' || c == '+') && chomp == 0) {
        chomp = c == '-' ? -1 : 1;
        ++p_;
      } else if (c >= '1' && c <= '9' && explicit_indent == 0) {
        explicit_indent = c - '0';
        ++p_;
      } else {
        break;
      }
    }
    if (!IsBlankZ(p_)) return Fail("invalid block scalar header");
    if (!ExpectLineEnd("invalid block scalar header")) return false;
    if (p_ < end_) NextLine();

    int indent;
    if (explicit_indent) {
      indent = (n < 0 ? 0 : n) + explicit_indent;
    } else {
      // Detect the indentation from the first non-empty line.
      int max_empty = 0;
      indent = -1;
      for (const char* q = p_; q < end_;) {
        const char* r = q;
        while (r < end_ && *r == ' ') ++r;
        const int spaces = static_cast<int>(r - q);
        if (r >= end_ || *r == '\n') {
          // An empty line (the last line may end at the end of input).
          if (spaces > max_empty) max_empty = spaces;
          q = r + 1;
          continue;
        }
        indent = spaces;
        break;
      }
      if (indent <= n || indent < 0) {
        // No content lines: everything up to the end is empty lines.
        indent = n + 1 > max_empty ? n + 1 : max_empty;
        if (indent < 1 && n >= 0) indent = 1;
      } else if (max_empty > indent) {
        return Fail(
            "leading empty lines of a block scalar are more indented than its "
            "first line");
      }
    }

    scratch_.clear();
    int pending = 0;  // line breaks since the end of the last text line
    bool any_text = false;
    bool prev_spaced = false;
    while (p_ < end_) {
      const char* r = p_;
      const char* lim = end_ - p_ > indent ? p_ + indent : end_;
      while (r < lim && *r == ' ') ++r;
      if (r - p_ < indent) {
        if (r < end_ && *r == '\n') {
          // An empty line.
          ++pending;
          p_ = r;
          NextLine();
          continue;
        }
        if (r >= end_) {
          // Trailing spaces at the end of input: an empty last line.
          ++pending;
          p_ = r;
        } else if (*r == '\t') {
          const char* t = r;
          while (t < end_ && IsWhite(*t)) ++t;
          if (t >= end_ || *t == '\n') {
            p_ = r;
            return Fail("tabs are not allowed as indentation");
          }
        }
        break;  // less indented: the scalar ends
      }
      if (indent == 0 && IsDocMarker(p_, end_)) break;
      const char* text = r;
      const void* nl = memchr(text, '\n', end_ - text);
      const char* eol = nl ? static_cast<const char*>(nl) : end_;
      if (text == eol) {
        // An empty line. The end of input terminates a non-empty last line.
        ++pending;
        p_ = eol;
        if (p_ < end_) NextLine();
        continue;
      }
      const bool spaced = IsWhite(*text);
      if (!folded || !any_text || prev_spaced || spaced) {
        scratch_.append(pending, '\n');
      } else if (pending == 1) {
        scratch_.push_back(' ');
      } else {
        scratch_.append(pending - 1, '\n');
      }
      scratch_.append(text, eol);
      any_text = true;
      prev_spaced = spaced;
      pending = 1;  // the end of input terminates the last line, too
      p_ = eol;
      if (p_ < end_) NextLine();
    }
    if (chomp == 1) {
      scratch_.append(pending, '\n');
    } else if (chomp == 0 && any_text && pending > 0) {
      scratch_.push_back('\n');
    }
    return EmitScalar(scratch_,
                      folded ? ScalarStyle::kFolded : ScalarStyle::kLiteral,
                      p);
  }

  bool ParseAlias(const Props& props) {
    if (props.any) return Fail("an alias cannot have properties");
    const Mark mark = Here();
    std::string_view name;
    if (!ParseAnchorName(&name)) return false;
    if (!handler_.OnAlias(name, mark)) return Abort();
    return true;
  }

  // --- Block collections -------------------------------------------------

  // Parses a block node (s-l+block-node, or s-l+block-indented when
  // `compact` is set). `n` is the indentation of the parent; `block_out`
  // selects the block-out context, in which a block sequence may be
  // indented as much as its parent. On entry p_ follows an indicator, a
  // document start marker, or is at the start of a line.
  bool ParseBlockNode(int n, bool block_out, bool compact) {
    const char* entry = p_;
    bool fresh = SkipToContent();
    if (AtEnd() || (fresh && AtDocMarker())) return EmitEmpty({});

    if (!fresh && compact &&
        !memchr(entry, '\t', static_cast<size_t>(p_ - entry))) {
      if (IsBlockSeqEntry()) return ParseBlockSequence(Column(), {});
      if (IsExplicitKey() || ImplicitKeyAhead(p_, false)) {
        return ParseBlockMapping(Column(), {});
      }
    }

    // Properties may be separated from each other and from the content by
    // line breaks.
    Props props;
    for (;;) {
      if (fresh) {
        const int indent = LineIndent();
        const bool tab = Column() != indent;
        if (IsBlockSeqEntry() && !tab) {
          if (indent > n || (block_out && indent == n)) {
            return ParseBlockSequence(indent, props);
          }
          return EmitEmpty(props);
        }
        if (indent <= n) return EmitEmpty(props);
        if (IsExplicitKey() || ImplicitKeyAhead(p_, false)) {
          if (tab) return Fail("tabs are not allowed as indentation");
          return ParseBlockMapping(indent, props);
        }
      }
      if (!(Peek() == '&' && props.anchor.empty()) &&
          !(Peek() == '!' && !props.has_tag)) {
        break;
      }
      if (!ParseProperties(&props, false)) return false;
      fresh = SkipToContent();
      if (AtEnd() || (fresh && AtDocMarker())) return EmitEmpty(props);
    }

    const char c = *p_;
    if (c == '|' || c == '>') return ParseBlockScalar(n, props);
    if (IsBlockSeqEntry()) {
      return Fail("block sequence entries are not allowed in this context");
    }
    if (fresh && LineIndent() <= n) return EmitEmpty(props);
    if (!ParseFlowNodeInBlock(n, props)) return false;
    return ExpectLineEnd(Peek() == ':'
                             ? "mapping values are not allowed in this context"
                             : "unexpected content after a node");
  }

  // A flow node (scalar, flow collection or alias) used as a block node.
  bool ParseFlowNodeInBlock(int n, const Props& props) {
    Props p = props;
    if (!p.any) p.mark = Here();
    std::string_view value;
    switch (*p_) {
      case '*':
        return ParseAlias(props);
      case '[':
        return ParseFlowSequence(n + 1, p);
      case '{':
        return ParseFlowMapping(n + 1, p);
      case '"':
        return ParseDoubleQuoted(n + 1, false, &value) &&
               EmitScalar(value, ScalarStyle::kDoubleQuoted, p);
      case '\'':
        return ParseSingleQuoted(n + 1, false, &value) &&
               EmitScalar(value, ScalarStyle::kSingleQuoted, p);
      default:
        if (!PlainFirstOk(p_, false)) return InvalidPlainStart();
        return ParsePlain(n + 1, false, true, &value) &&
               EmitScalar(value, ScalarStyle::kPlain, p);
    }
  }

  bool InvalidPlainStart() {
    const char c = Peek();
    if (c == '@' || c == '`') {
      return Fail("reserved indicators cannot start a plain scalar");
    }
    if (c == '\t') return Fail("tabs are not allowed as indentation");
    return Fail("unexpected character");
  }

  bool ParseBlockSequence(int m, const Props& props) {
    DepthGuard guard(this);
    if (!guard.ok) return false;
    Props p = props;
    if (!p.any) p.mark = Here();
    if (!handler_.OnSequenceStart(CollectionStyle::kBlock, Info(p))) {
      return Abort();
    }
    for (;;) {
      ++p_;  // '-'
      if (!ParseBlockNode(m, false, true)) return false;
      const bool fresh = SkipToContent();
      if (AtEnd() || AtDocMarker()) break;
      if (!fresh) return Fail("unexpected content after a sequence entry");
      const int indent = LineIndent();
      if (indent < m) break;
      if (indent > m || Column() != m) {
        if (Column() != indent && indent <= m) {
          return Fail("tabs are not allowed as indentation");
        }
        return Fail("bad indentation of a sequence entry");
      }
      if (!IsBlockSeqEntry()) break;
    }
    if (!handler_.OnSequenceEnd()) return Abort();
    return true;
  }

  // Parses an implicit key (properties and a single-line flow node) and the
  // following ':'.
  bool ParseImplicitKey() {
    Props props;
    if (Peek() == '&' || Peek() == '!') {
      if (!ParseProperties(&props, false)) return false;
      SkipWhite();
    }
    Props p = props;
    if (!p.any) p.mark = Here();
    std::string_view value;
    bool ok;
    switch (IsBlockValue() ? '\0' : Peek()) {
      case '\0':
        ok = EmitEmpty(props);
        break;
      case '*':
        ok = ParseAlias(props);
        break;
      case '"':
        ok = ParseDoubleQuoted(0, true, &value) &&
             EmitScalar(value, ScalarStyle::kDoubleQuoted, p);
        break;
      case '\'':
        ok = ParseSingleQuoted(0, true, &value) &&
             EmitScalar(value, ScalarStyle::kSingleQuoted, p);
        break;
      case '[':
        ok = ParseFlowSequence(0, p);
        break;
      case '{':
        ok = ParseFlowMapping(0, p);
        break;
      default:
        ok = ParsePlain(0, false, false, &value) &&
             EmitScalar(value, ScalarStyle::kPlain, p);
        break;
    }
    if (!ok) return false;
    SkipWhite();
    if (Peek() != ':') return Fail("expected ':' after a mapping key");
    ++p_;
    return true;
  }

  bool ParseBlockMapping(int m, const Props& props) {
    DepthGuard guard(this);
    if (!guard.ok) return false;
    Props p = props;
    if (!p.any) p.mark = Here();
    if (!handler_.OnMappingStart(CollectionStyle::kBlock, Info(p))) {
      return Abort();
    }
    for (;;) {
      bool fresh;
      if (IsExplicitKey()) {
        ++p_;
        if (!ParseBlockNode(m, true, true)) return false;
        fresh = SkipToContent();
        if (!AtEnd() && fresh && !AtDocMarker() && Column() == m &&
            LineIndent() == m && IsBlockValue()) {
          ++p_;
          if (!ParseBlockNode(m, true, true)) return false;
          fresh = SkipToContent();
        } else if (!EmitEmpty({})) {
          return false;
        }
      } else {
        if (!ImplicitKeyAhead(p_, false)) {
          return Fail("could not find the ':' of a mapping entry");
        }
        if (!ParseImplicitKey()) return false;
        if (!ParseBlockNode(m, true, false)) return false;
        fresh = SkipToContent();
      }
      if (AtEnd() || AtDocMarker()) break;
      if (!fresh) return Fail("unexpected content after a mapping entry");
      const int indent = LineIndent();
      if (indent < m) break;
      if (indent > m) return Fail("bad indentation of a mapping entry");
      if (Column() != m) return Fail("tabs are not allowed as indentation");
    }
    if (!handler_.OnMappingEnd()) return Abort();
    return true;
  }

  // --- Flow collections ---------------------------------------------------

  // Skips whitespace, comments and line breaks inside a flow collection.
  // Content lines must be indented by at least `n` spaces.
  bool SkipFlowWhite(int n) {
    // Fast path: at most one space, followed by a token.
    if (p_ < end_ && *p_ == ' ') ++p_;
    if (p_ < end_ && !IsWhite(*p_) && *p_ != '\n' && *p_ != '#') return true;
    return SkipFlowWhiteSlow(n);
  }

  bool SkipFlowWhiteSlow(int n) {
    for (;;) {
      SkipWhite();
      if (p_ >= end_) return true;
      const char c = *p_;
      if (c == '#') {
        if (!IsCommentStart()) return true;
        SkipToEol();
        continue;
      }
      if (c != '\n') return true;
      NextLine();
      const char* r = p_;
      while (r < end_ && *r == ' ') ++r;
      const char* t = r;
      while (t < end_ && IsWhite(*t)) ++t;
      if (t >= end_ || *t == '\n' || *t == '#') {
        p_ = t;
        continue;
      }
      if (IsDocMarker(p_, end_)) {
        return Fail("document marker inside a flow collection");
      }
      if (r - p_ < n) {
        p_ = t;
        return Fail("insufficient indentation in a flow collection");
      }
      p_ = t;
    }
  }

  // Parses a flow node inside a flow collection. Sets *json_like when the
  // node is a quoted scalar or a flow collection (after which a ':' value
  // indicator need not be followed by a space).
  bool ParseFlowNode(int n, bool* json_like) {
    Props props;
    while ((Peek() == '&' && props.anchor.empty()) ||
           (Peek() == '!' && !props.has_tag)) {
      if (!ParseProperties(&props, true)) return false;
      if (!SkipFlowWhite(n)) return false;
    }
    Props p = props;
    if (!p.any) p.mark = Here();
    if (AtEnd()) return Fail("unterminated flow collection");
    std::string_view value;
    *json_like = false;
    switch (*p_) {
      case '*':
        return ParseAlias(props);
      case '[':
        *json_like = true;
        return ParseFlowSequence(n, p);
      case '{':
        *json_like = true;
        return ParseFlowMapping(n, p);
      case '"':
        *json_like = true;
        return ParseDoubleQuoted(n, false, &value) &&
               EmitScalar(value, ScalarStyle::kDoubleQuoted, p);
      case '\'':
        *json_like = true;
        return ParseSingleQuoted(n, false, &value) &&
               EmitScalar(value, ScalarStyle::kSingleQuoted, p);
      default:
        if (props.any && (IsFlowIndicator(*p_) || IsFlowValue(p_))) {
          return EmitEmpty(props);
        }
        if (!PlainFirstOk(p_, true)) return InvalidPlainStart();
        return ParsePlain(n, true, true, &value) &&
               EmitScalar(value, ScalarStyle::kPlain, p);
    }
  }

  // Parses a key/value entry of a flow mapping, or a single-pair mapping
  // inside a flow sequence.
  bool ParseFlowMapEntry(int n, char close) {
    bool json_key = false;
    if (Peek() == '?' && (IsBlankZ(p_ + 1) || IsFlowIndicator(p_[1]))) {
      ++p_;
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow collection");
      if (IsFlowValue(p_) || *p_ == ',' || *p_ == close) {
        if (!EmitEmpty({})) return false;
      } else if (!ParseFlowNode(n, &json_key)) {
        return false;
      }
    } else if (IsFlowValue(p_)) {
      if (!EmitEmpty({})) return false;
    } else if (!ParseFlowNode(n, &json_key)) {
      return false;
    }
    if (!SkipFlowWhite(n)) return false;
    if (Peek() == ':' && (json_key || IsFlowValue(p_))) {
      ++p_;
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow collection");
      if (*p_ == ',' || *p_ == close) return EmitEmpty({});
      bool json_value;
      return ParseFlowNode(n, &json_value);
    }
    return EmitEmpty({});
  }

  bool ParseFlowSequence(int n, const Props& props) {
    DepthGuard guard(this);
    if (!guard.ok) return false;
    ++p_;  // '['
    if (!handler_.OnSequenceStart(CollectionStyle::kFlow, Info(props))) {
      return Abort();
    }
    for (;;) {
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow sequence");
      if (*p_ == ']') {
        ++p_;
        break;
      }
      if ((Peek() == '?' && (IsBlankZ(p_ + 1) || IsFlowIndicator(p_[1]))) ||
          ImplicitKeyAhead(p_, true)) {
        Props pair;
        pair.mark = Here();
        if (!handler_.OnMappingStart(CollectionStyle::kFlow, Info(pair))) {
          return Abort();
        }
        if (!ParseFlowMapEntry(n, ']')) return false;
        if (!handler_.OnMappingEnd()) return Abort();
      } else {
        bool json_like;
        if (!ParseFlowNode(n, &json_like)) return false;
      }
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow sequence");
      if (*p_ == ',') {
        ++p_;
        continue;
      }
      if (*p_ == ']') {
        ++p_;
        break;
      }
      return Fail("expected ',' or ']' in a flow sequence");
    }
    if (!handler_.OnSequenceEnd()) return Abort();
    return true;
  }

  bool ParseFlowMapping(int n, const Props& props) {
    DepthGuard guard(this);
    if (!guard.ok) return false;
    ++p_;  // '{'
    if (!handler_.OnMappingStart(CollectionStyle::kFlow, Info(props))) {
      return Abort();
    }
    for (;;) {
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow mapping");
      if (*p_ == '}') {
        ++p_;
        break;
      }
      if (!ParseFlowMapEntry(n, '}')) return false;
      if (!SkipFlowWhite(n)) return false;
      if (AtEnd()) return Fail("unterminated flow mapping");
      if (*p_ == ',') {
        ++p_;
        continue;
      }
      if (*p_ == '}') {
        ++p_;
        break;
      }
      return Fail("expected ',' or '}' in a flow mapping");
    }
    if (!handler_.OnMappingEnd()) return Abort();
    return true;
  }

  // --- Documents ------------------------------------------------------------

  bool ParseDirective() {
    ++p_;  // '%'
    const char* name = p_;
    while (p_ < end_ && !IsBlankZ(p_)) ++p_;
    const std::string_view directive(name, p_ - name);
    if (directive == "YAML") {
      if (yaml_directive_) return Fail("duplicate %YAML directive");
      yaml_directive_ = true;
      if (!IsWhite(Peek())) return Fail("expected a YAML version");
      SkipWhite();
      const char* v = p_;
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') ++p_;
      if (p_ == v || Peek() != '.') return Fail("invalid YAML version");
      // Not "major" and "minor": some systems define those as macros.
      const std::string_view major_version(v, p_ - v);
      ++p_;
      const char* minor_version = p_;
      while (p_ < end_ && *p_ >= '0' && *p_ <= '9') ++p_;
      if (p_ == minor_version || !IsBlankZ(p_)) {
        return Fail("invalid YAML version");
      }
      if (major_version != "1") return Fail("unsupported YAML version");
      return ExpectLineEnd("unexpected content after a %YAML directive");
    }
    if (directive == "TAG") {
      if (!IsWhite(Peek())) return Fail("expected a tag handle");
      SkipWhite();
      const char* h = p_;
      if (Peek() != '!') return Fail("invalid tag handle");
      ++p_;
      while (p_ < end_ && Has(*p_, kWordChar)) ++p_;
      if (Peek() == '!') {
        ++p_;
      } else if (p_ != h + 1) {
        return Fail("invalid tag handle");
      }
      const std::string_view handle(h, p_ - h);
      if (!IsWhite(Peek())) return Fail("expected a tag prefix");
      SkipWhite();
      const char* prefix = p_;
      while (p_ < end_ && (Has(*p_, kUriChar) || *p_ == '%')) ++p_;
      if (p_ == prefix || !IsBlankZ(p_)) return Fail("invalid tag prefix");
      for (const auto& entry : tag_handles_) {
        if (entry.first == handle) return Fail("duplicate %TAG directive");
      }
      tag_handles_.emplace_back(handle,
                                std::string_view(prefix, p_ - prefix));
      return ExpectLineEnd("unexpected content after a %TAG directive");
    }
    // Reserved directive: ignored.
    SkipToEol();
    return true;
  }

  void ParseStream() {
    for (;;) {
      // Document prefix: comments, blank lines and byte order marks.
      for (;;) {
        SkipToContent();
        if (p_ == line_start_ && end_ - p_ >= 3 &&
            memcmp(p_, "\xEF\xBB\xBF", 3) == 0) {
          p_ += 3;
          continue;
        }
        break;
      }
      if (AtEnd()) return;

      tag_handles_.clear();
      yaml_directive_ = false;
      bool directives = false;
      while (p_ == line_start_ && Peek() == '%') {
        if (!ParseDirective()) return;
        directives = true;
        SkipToContent();
      }

      bool explicit_start = false;
      if (AtDocStart()) {
        explicit_start = true;
        p_ += 3;
      } else if (directives) {
        Fail("expected '---' after directives");
        return;
      } else if (AtDocEnd()) {
        // A document end marker with no document.
        p_ += 3;
        if (!ExpectLineEnd("unexpected content after '...'")) return;
        continue;
      } else if (!OnlyWhiteBefore(p_)) {
        Fail("unexpected content");
        return;
      }

      if (!handler_.OnDocumentStart(explicit_start)) {
        Abort();
        return;
      }
      if (!ParseBlockNode(-1, false, false)) return;
      const bool fresh = SkipToContent();
      bool explicit_end = false;
      if (AtDocEnd()) {
        explicit_end = true;
        p_ += 3;
        if (!ExpectLineEnd("unexpected content after '...'")) return;
      } else if (!AtEnd() && !AtDocStart()) {
        Fail(fresh ? "unexpected content at the end of a document"
                   : "unexpected content after a node");
        return;
      }
      if (!handler_.OnDocumentEnd(explicit_end)) {
        Abort();
        return;
      }
    }
  }

  const char* p_;
  const char* end_;
  const char* line_start_;
  const char* begin_;
  // Offsets of the non-printable characters (see PrepareInput()), and the next
  // one that no quoted scalar has contained yet.
  std::vector<uint32_t> non_printable_;
  size_t next_non_printable_ = 0;
  const char* indent_line_ = nullptr;  // line for which indent_ is valid
  int indent_ = 0;
  // Memoized lookahead results (the same position is often examined twice).
  const char* key_memo_pos_ = nullptr;
  bool key_memo_flow_ = false;
  bool key_memo_result_ = false;
  const char* plain_memo_start_ = nullptr;
  const char* plain_memo_stop_ = nullptr;
  bool plain_memo_flow_ = false;
  uint32_t line_ = 0;
  uint32_t depth_ = 0;
  bool ok_ = true;
  bool yaml_directive_ = false;
  Handler& handler_;
  ParseOptions options_;
  Result result_;
  std::string scratch_;  // scalar content that is not a slice of the input
  std::string tag_;      // the resolved tag of the node being parsed
  std::vector<std::pair<std::string_view, std::string_view>> tag_handles_;
};

// --- Numbers ----------------------------------------------------------------

#if !defined(IGNAME_COMPILED) || defined(IGNAME_IMPLEMENTATION)
inline bool ParseDouble(std::string_view s, double* out) {
  if (!s.empty() && s[0] == '+') s.remove_prefix(1);
#if defined(IGNAME_USE_FAST_FLOAT) ||                                  \
    (defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L && \
     !defined(IGNAME_NO_FROM_CHARS))
#if defined(IGNAME_USE_FAST_FLOAT)
  auto r = fast_float::from_chars(s.data(), s.data() + s.size(), *out);
#else
  auto r = std::from_chars(s.data(), s.data() + s.size(), *out);
#endif
  if (r.ptr != s.data() + s.size()) return false;
  if (r.ec == std::errc::result_out_of_range) {
    // Overflow to infinity or underflow to zero, as strtod does.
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

// Parses digits in `base`. Returns false on overflow of uint64_t.
inline bool ParseUnsigned(std::string_view digits, int base, uint64_t* out) {
  uint64_t value = 0;
  for (char c : digits) {
    const uint64_t d = static_cast<uint64_t>(HexValue(c));
    if (value > (std::numeric_limits<uint64_t>::max() - d) / base) {
      return false;
    }
    value = value * base + d;
  }
  *out = value;
  return true;
}

inline bool AllDigits(std::string_view s, int base) {
  if (s.empty()) return false;
  for (char c : s) {
    const int v = HexValue(c);
    if (v < 0 || v >= base) return false;
  }
  return true;
}

// [-+]? ( \. [0-9]+ | [0-9]+ ( \. [0-9]* )? ) ( [eE] [-+]? [0-9]+ )?
inline bool IsCoreFloat(std::string_view s) {
  size_t i = 0;
  const size_t n = s.size();
  if (i < n && (s[i] == '-' || s[i] == '+')) ++i;
  size_t int_digits = 0;
  while (i < n && s[i] >= '0' && s[i] <= '9') ++i, ++int_digits;
  size_t frac_digits = 0;
  if (i < n && s[i] == '.') {
    ++i;
    while (i < n && s[i] >= '0' && s[i] <= '9') ++i, ++frac_digits;
  }
  if (int_digits == 0 && frac_digits == 0) return false;
  if (i < n && (s[i] == 'e' || s[i] == 'E')) {
    ++i;
    if (i < n && (s[i] == '-' || s[i] == '+')) ++i;
    size_t exp_digits = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') ++i, ++exp_digits;
    if (exp_digits == 0) return false;
  }
  return i == n;
}

inline bool ResolveInt(std::string_view s, ScalarValue* out) {
  out->kind = ScalarKind::kInt;
  out->overflow = false;
  int base = 10;
  bool negative = false;
  std::string_view digits = s;
  if (s.size() > 2 && s[0] == '0' && (s[1] == 'o' || s[1] == 'x')) {
    base = s[1] == 'o' ? 8 : 16;
    digits.remove_prefix(2);
  } else if (!s.empty() && (s[0] == '-' || s[0] == '+')) {
    negative = s[0] == '-';
    digits.remove_prefix(1);
  }
  if (!AllDigits(digits, base)) return false;
  uint64_t magnitude;
  const bool fits = ParseUnsigned(digits, base, &magnitude);
  const uint64_t limit =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + negative;
  if (fits && magnitude <= limit) {
    out->integer = negative ? static_cast<int64_t>(0 - magnitude)
                            : static_cast<int64_t>(magnitude);
    out->number = static_cast<double>(out->integer);
    return true;
  }
  out->overflow = true;
  double value = 0;
  for (char c : digits) value = value * base + HexValue(c);
  out->number = negative ? -value : value;
  if (base == 10) ParseDouble(s, &out->number);  // correctly rounded
  return true;
}

inline bool ResolveFloat(std::string_view s, ScalarValue* out) {
  out->kind = ScalarKind::kFloat;
  std::string_view t = s;
  bool negative = false;
  if (!t.empty() && (t[0] == '-' || t[0] == '+')) {
    negative = t[0] == '-';
    t.remove_prefix(1);
  }
  if (t == ".inf" || t == ".Inf" || t == ".INF") {
    out->number = negative ? -std::numeric_limits<double>::infinity()
                           : std::numeric_limits<double>::infinity();
    return true;
  }
  if (s == ".nan" || s == ".NaN" || s == ".NAN") {
    out->number = std::numeric_limits<double>::quiet_NaN();
    return true;
  }
  return IsCoreFloat(s) && ParseDouble(s, &out->number);
}

inline bool IsCoreNull(std::string_view s) {
  return s.empty() || s == "~" || s == "null" || s == "Null" || s == "NULL";
}

inline int CoreBool(std::string_view s) {
  if (s == "true" || s == "True" || s == "TRUE") return 1;
  if (s == "false" || s == "False" || s == "FALSE") return 0;
  return -1;
}
#endif  // !IGNAME_COMPILED || IGNAME_IMPLEMENTATION

}  // namespace detail

namespace detail {
// True if a plain scalar starting with `c` may resolve to something other
// than a string under the core schema (the cases of ResolvePlainScalar's
// switch below; keep kNonStringStart in sync with them).
inline bool MayResolveToNonString(char c) { return Has(c, kNonStringStart); }
}  // namespace detail

#if !defined(IGNAME_COMPILED) || defined(IGNAME_IMPLEMENTATION)
IGNAME_DEF ScalarValue ResolvePlainScalar(std::string_view s) {
  ScalarValue v;
  if (s.empty()) {
    v.kind = ScalarKind::kNull;
    return v;
  }
  switch (s[0]) {
    case '~':
    case 'n':
    case 'N':
      if (detail::IsCoreNull(s)) v.kind = ScalarKind::kNull;
      return v;
    case 't':
    case 'T':
    case 'f':
    case 'F': {
      const int b = detail::CoreBool(s);
      if (b >= 0) {
        v.kind = ScalarKind::kBool;
        v.boolean = b == 1;
      }
      return v;
    }
    case '-':
    case '+':
    case '.':
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      if (detail::ResolveInt(s, &v) || detail::ResolveFloat(s, &v)) return v;
      v = ScalarValue();
      return v;
    default:
      return v;
  }
}

IGNAME_DEF ResolveStatus ResolveScalar(std::string_view value,
                                          ScalarStyle style,
                                          std::string_view tag,
                                          ScalarValue* out) {
  *out = ScalarValue();
  if (tag.empty()) {
    if (style == ScalarStyle::kPlain) *out = ResolvePlainScalar(value);
    return ResolveStatus::kOk;
  }
  if (tag == "!") return ResolveStatus::kOk;
  if (tag.substr(0, kCoreTagPrefix.size()) != kCoreTagPrefix) {
    return ResolveStatus::kUnknownTag;
  }
  const std::string_view type = tag.substr(kCoreTagPrefix.size());
  if (type == "str") return ResolveStatus::kOk;
  if (type == "null") {
    if (!detail::IsCoreNull(value)) return ResolveStatus::kInvalid;
    out->kind = ScalarKind::kNull;
    return ResolveStatus::kOk;
  }
  if (type == "bool") {
    const int b = detail::CoreBool(value);
    if (b < 0) return ResolveStatus::kInvalid;
    out->kind = ScalarKind::kBool;
    out->boolean = b == 1;
    return ResolveStatus::kOk;
  }
  if (type == "int") {
    if (!detail::ResolveInt(value, out)) {
      *out = ScalarValue();
      return ResolveStatus::kInvalid;
    }
    return ResolveStatus::kOk;
  }
  if (type == "float") {
    ScalarValue v;
    if (detail::ResolveFloat(value, &v)) {
      *out = v;
      return ResolveStatus::kOk;
    }
    if (detail::ResolveInt(value, &v)) {
      out->kind = ScalarKind::kFloat;
      out->number = v.number;
      return ResolveStatus::kOk;
    }
    return ResolveStatus::kInvalid;
  }
  return ResolveStatus::kUnknownTag;
}
#endif  // !IGNAME_COMPILED || IGNAME_IMPLEMENTATION

template <typename Handler>
Result Parse(std::string_view input, Handler& handler,
             const ParseOptions& options) {
  Result result;
  // Columns, indentation and runs of line breaks are counted in ints.
  // (Transcoding UTF-16 can make the text longer than the input.)
  constexpr size_t kMaxInput = size_t{1} << 31;
  auto too_large = [&result] {
    result.error = Error::kInputTooLarge;
    result.message = "the input is 2 GiB or larger";
    result.line = 1;
    result.column = 1;
    return result;
  };
  if (input.size() >= kMaxInput) return too_large();
  std::string storage;
  std::string_view text;
  bool non_printable = false;
  if (!detail::PrepareInput(input, &storage, &text, &non_printable, &result)) {
    return result;
  }
  if (text.size() >= kMaxInput) return too_large();
  detail::Parser<Handler> parser(text, handler, options, non_printable);
  return parser.Run();
}

}  // namespace igname

#endif  // IGNAME_IGNAME_HPP_
