#ifndef SRC_JSON5_PARSER_H_
#define SRC_JSON5_PARSER_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

// A validating scanner for JSON5 (https://spec.json5.org/, version 1.0.0).
// It reads the input once and reports each value, key and container to a
// sink, without decoding strings or numbers itself. The sinks decide how to
// turn them into values, with the helpers below.

namespace node::json5 {

// Returns whether the code point is an ECMAScript 5.1 IdentifierStart or
// IdentifierPart character outside of ASCII. Defined in node_json5.cc.
bool IsNonAsciiIdentifierStart(uint32_t c);
bool IsNonAsciiIdentifierPart(uint32_t c);

constexpr int kMaxDepth = 1000;

inline bool IsAsciiDigit(uint32_t c) {
  return c - '0' < 10;
}

inline int HexValue(uint32_t c) {
  if (c - '0' < 10) return static_cast<int>(c - '0');
  const uint32_t lower = c | 0x20;
  if (lower - 'a' < 6) return static_cast<int>(lower - 'a' + 10);
  return -1;
}

inline bool IsLineTerminator(uint32_t c) {
  return c == '\n' || c == '\r' || c == 0x2028 || c == 0x2029;
}

// WhiteSpace and LineTerminator characters outside of ASCII: the Zs
// category, U+FEFF, U+2028 and U+2029.
inline bool IsNonAsciiWhitespace(uint32_t c) {
  switch (c) {
    case 0x00A0:
    case 0x1680:
    case 0x2028:
    case 0x2029:
    case 0x202F:
    case 0x205F:
    case 0x3000:
    case 0xFEFF:
      return true;
    default:
      return c >= 0x2000 && c <= 0x200A;
  }
}

// Classes of ASCII characters, for the scanner's inner loops.
enum : uint8_t {
  kIdentifierStart = 1,
  kIdentifierPart = 2,
  kStringSpecial = 4,  // A quote, a backslash or a control character.
};

struct CharClassTable {
  uint8_t classes[128];
  constexpr CharClassTable() : classes() {
    for (int c = 0; c < 0x20; c++) classes[c] = kStringSpecial;
    classes[static_cast<int>('"')] = kStringSpecial;
    classes[static_cast<int>('\'')] = kStringSpecial;
    classes[static_cast<int>('\\')] = kStringSpecial;
    for (int c = 'a'; c <= 'z'; c++) {
      classes[c] = kIdentifierStart | kIdentifierPart;
      classes[c - 'a' + 'A'] = kIdentifierStart | kIdentifierPart;
    }
    classes[static_cast<int>('$')] = kIdentifierStart | kIdentifierPart;
    classes[static_cast<int>('_')] = kIdentifierStart | kIdentifierPart;
    for (int c = '0'; c <= '9'; c++) classes[c] = kIdentifierPart;
  }
};

inline constexpr CharClassTable kCharClasses;

inline uint8_t AsciiClass(uint32_t c) {
  return c < 0x80 ? kCharClasses.classes[c] : 0;
}

// On little-endian targets, the scanner reads 8 bytes at a time, 8 one-byte
// or 4 two-byte code units, to skip runs of spaces, of plain string
// characters and of comment text. Each function below returns a mask with the
// high bit of each matching lane set. Only the lowest set bit is exact, which
// is all that the scanner needs: it gives the first match.
template <typename Char>
struct Lanes {
  static constexpr bool kEnabled = std::endian::native == std::endian::little;
  static constexpr size_t kCount = sizeof(uint64_t) / sizeof(Char);
  static constexpr uint64_t kOnes =
      sizeof(Char) == 1 ? 0x0101010101010101ULL : 0x0001000100010001ULL;
  static constexpr uint64_t kHighs = kOnes << (8 * sizeof(Char) - 1);

  static uint64_t Load(const Char* p) {
    uint64_t value;
    memcpy(&value, p, sizeof(value));
    return value;
  }

  // The index of the lane of the lowest set bit of a nonzero mask.
  static size_t FirstLane(uint64_t mask) {
    return std::countr_zero(mask) / (8 * sizeof(Char));
  }

  static uint64_t Equal(uint64_t v, uint32_t c) {
    const uint64_t x = v ^ (kOnes * c);
    return (x - kOnes) & ~x & kHighs;
  }

  static uint64_t Less(uint64_t v, uint32_t c) {
    return (v - kOnes * c) & ~v & kHighs;
  }

  // Nonzero in the lanes other than a space. Its lowest set bit is in the
  // first such lane.
  static uint64_t NotSpace(uint64_t v) { return v ^ (kOnes * ' '); }

  // A quote, a backslash or a control character.
  static uint64_t StringSpecial(uint64_t v) {
    return Equal(v, '"') | Equal(v, '\'') | Equal(v, '\\') | Less(v, 0x20);
  }

  // A character that ends a line comment. U+2028 and U+2029 are left to the
  // scalar check that follows.
  static uint64_t LineEnd(uint64_t v) {
    uint64_t mask = Equal(v, '\n') | Equal(v, '\r');
    if constexpr (sizeof(Char) == 2)
      mask |= Equal(v, 0x2028) | Equal(v, 0x2029);
    return mask;
  }
};

inline bool IsAsciiIdentifierStart(uint32_t c) {
  return ((c | 0x20) - 'a' < 26) || c == '$' || c == '_';
}

inline bool IsAsciiIdentifierPart(uint32_t c) {
  return IsAsciiIdentifierStart(c) || IsAsciiDigit(c);
}

enum class NumberKind : uint8_t {
  kDecimal,
  kHex,
  kInfinity,
  kNaN,
};

// A string or an identifier. `begin` and `end` delimit the content, without
// the quotes. An identifier's only escapes are \uXXXX.
struct StringToken {
  size_t begin;
  size_t end;
  // Whether the content has a backslash.
  bool has_escapes;
};

// A number. `begin` and `end` delimit the whole literal, sign included.
struct NumberToken {
  size_t begin;
  size_t end;
  NumberKind kind;
  bool negative;
};

enum class Literal : uint8_t { kNull, kTrue, kFalse };

// The sink interface:
//   bool BeginObject();
//   bool BeginArray();
//   bool EndObject();
//   bool EndArray();
//   bool Key(const StringToken&);
//   bool String(const StringToken&);
//   bool Number(const NumberToken&);
//   bool Literal(Literal);
// A sink returns false to stop the parser, for example because of a pending
// JavaScript exception.

enum class Status : uint8_t {
  kOk,
  kSyntaxError,
  kAborted,
};

template <typename Char, typename Sink>
class Parser {
 public:
  Parser(const Char* data, size_t length, Sink* sink)
      : data_(data), length_(length), sink_(sink) {}

  Status Parse();

  // For a syntax error: the offset, in code units, and a description.
  size_t error_offset() const { return error_offset_; }
  const char* error_message() const { return error_message_; }

 private:
  using L = Lanes<Char>;

  enum class State : uint8_t {
    kValue,
    // At the start of an array or after a comma in one: a value or `]`.
    kArrayValue,
    // At the start of an object or after a comma in one: a key or `}`.
    kObjectKey,
    kAfterValue,
  };

  bool Fail(size_t offset, const char* message) {
    error_offset_ = offset;
    error_message_ = message;
    return false;
  }

  bool FailUnexpected(size_t offset) {
    return Fail(
        offset,
        offset >= length_ ? "Unexpected end of input" : "Unexpected character");
  }

  // Reads one code point at `pos`, combining a surrogate pair, and sets
  // `*units` to the number of code units it takes.
  uint32_t CodePointAt(size_t pos, size_t* units) const {
    const uint32_t c = data_[pos];
    *units = 1;
    if constexpr (sizeof(Char) == 2) {
      if (c >= 0xD800 && c <= 0xDBFF && pos + 1 < length_) {
        const uint32_t next = data_[pos + 1];
        if (next >= 0xDC00 && next <= 0xDFFF) {
          *units = 2;
          return 0x10000 + ((c - 0xD800) << 10) + (next - 0xDC00);
        }
      }
    }
    return c;
  }

  // Most tokens are followed by a token or by a short run of ASCII
  // whitespace: those are handled inline.
  bool SkipWhitespace() {
    while (pos_ < length_) {
      const uint32_t c = data_[pos_];
      if (c == ' ' || c - '\t' < 5) {  // Tab, LF, VT, FF and CR.
        pos_++;
        // Indentation.
        if constexpr (L::kEnabled) {
          while (length_ - pos_ >= L::kCount) {
            const uint64_t other = L::NotSpace(L::Load(data_ + pos_));
            if (other != 0) {
              pos_ += L::FirstLane(other);
              break;
            }
            pos_ += L::kCount;
          }
        }
        continue;
      }
      if (c == '/' || c >= 0x80) return SkipWhitespaceSlow();
      return true;
    }
    return true;
  }
  bool SkipWhitespaceSlow();
  bool ScanString();
  bool ScanIdentifier();
  bool ScanNumberOrLiteral();
  bool ScanUnicodeEscape(size_t pos, uint32_t* c);
  bool MatchWord(size_t pos, const char* word, size_t length) const {
    if (length_ - pos < length) return false;
    for (size_t i = 0; i < length; i++) {
      if (data_[pos + i] != static_cast<Char>(word[i])) return false;
    }
    return true;
  }

  const Char* data_;
  size_t length_;
  size_t pos_ = 0;
  Sink* sink_;
  // One entry per open container: true for an object.
  bool stack_[kMaxDepth];
  size_t depth_ = 0;
  // Whether ScanString() reads a key.
  bool state_is_key_ = false;
  size_t error_offset_ = 0;
  const char* error_message_ = nullptr;
};

template <typename Char, typename Sink>
bool Parser<Char, Sink>::SkipWhitespaceSlow() {
  while (pos_ < length_) {
    const uint32_t c = data_[pos_];
    if (c == ' ' || c - '\t' < 5) {
      pos_++;
    } else if (c == '/') {
      if (pos_ + 1 >= length_) return Fail(pos_, "Unexpected character");
      const uint32_t next = data_[pos_ + 1];
      if (next == '/') {
        pos_ += 2;
        if constexpr (L::kEnabled) {
          while (length_ - pos_ >= L::kCount) {
            const uint64_t end = L::LineEnd(L::Load(data_ + pos_));
            if (end != 0) {
              pos_ += L::FirstLane(end);
              break;
            }
            pos_ += L::kCount;
          }
        }
        while (pos_ < length_ && !IsLineTerminator(data_[pos_])) pos_++;
      } else if (next == '*') {
        const size_t start = pos_;
        pos_ += 2;
        for (;;) {
          if constexpr (L::kEnabled) {
            while (length_ - pos_ >= L::kCount) {
              const uint64_t star = L::Equal(L::Load(data_ + pos_), '*');
              if (star != 0) {
                pos_ += L::FirstLane(star);
                break;
              }
              pos_ += L::kCount;
            }
          }
          if (pos_ + 1 >= length_) {
            return Fail(start, "Unterminated block comment");
          }
          if (data_[pos_] == '*' && data_[pos_ + 1] == '/') {
            pos_ += 2;
            break;
          }
          pos_++;
        }
      } else {
        return Fail(pos_, "Unexpected character");
      }
    } else if (c >= 0x80 && IsNonAsciiWhitespace(c)) {
      pos_++;
    } else {
      break;
    }
  }
  return true;
}

// Reads the escape \uXXXX at `pos`, which is the position of the `u`. An
// error is reported at the backslash.
template <typename Char, typename Sink>
bool Parser<Char, Sink>::ScanUnicodeEscape(size_t pos, uint32_t* c) {
  if (length_ - pos < 5) return Fail(pos - 1, "Invalid Unicode escape");
  uint32_t value = 0;
  for (size_t i = 1; i <= 4; i++) {
    const int digit = HexValue(data_[pos + i]);
    if (digit < 0) return Fail(pos - 1, "Invalid Unicode escape");
    value = (value << 4) | static_cast<uint32_t>(digit);
  }
  *c = value;
  return true;
}

template <typename Char, typename Sink>
bool Parser<Char, Sink>::ScanString() {
  const Char quote = data_[pos_];
  const size_t start = pos_;
  StringToken token{pos_ + 1, 0, false};
  size_t i = pos_ + 1;
  for (;;) {
    // Skip the characters that need no attention.
    if constexpr (L::kEnabled) {
      while (length_ - i >= L::kCount) {
        const uint64_t special = L::StringSpecial(L::Load(data_ + i));
        if (special != 0) {
          i += L::FirstLane(special);
          break;
        }
        i += L::kCount;
      }
    }
    while (i < length_ && !(AsciiClass(data_[i]) & kStringSpecial)) i++;
    if (i >= length_) return Fail(start, "Unterminated string");
    const uint32_t c = data_[i];
    if (c == quote) break;
    if (c == '\'' || c == '"') {
      i++;  // The other quote.
    } else if (c == '\\') {
      token.has_escapes = true;
      if (i + 1 >= length_) return Fail(start, "Unterminated string");
      const uint32_t e = data_[i + 1];
      if (e == 'x') {
        if (length_ - i < 4 || HexValue(data_[i + 2]) < 0 ||
            HexValue(data_[i + 3]) < 0) {
          return Fail(i, "Invalid hexadecimal escape");
        }
        i += 4;
      } else if (e == 'u') {
        uint32_t ignored;
        if (!ScanUnicodeEscape(i + 1, &ignored)) return false;
        i += 6;
      } else if (e == '0') {
        if (i + 2 < length_ && IsAsciiDigit(data_[i + 2])) {
          return Fail(i, "Invalid escape");
        }
        i += 2;
      } else if (e >= '1' && e <= '9') {
        return Fail(i, "Invalid escape");
      } else if (e == '\r') {
        i += (i + 2 < length_ && data_[i + 2] == '\n') ? 3 : 2;
      } else {
        // A single character escape, a line continuation or an identity
        // escape.
        i += 2;
      }
    } else if (c == '\n' || c == '\r') {
      return Fail(i, "Unterminated string");
    } else {
      i++;  // Another control character.
    }
  }
  token.end = i;
  pos_ = i + 1;
  return state_is_key_ ? sink_->Key(token) : sink_->String(token);
}

template <typename Char, typename Sink>
bool Parser<Char, Sink>::ScanIdentifier() {
  StringToken token{pos_, 0, false};
  size_t i = pos_;
  bool first = true;
  // The common case: an ASCII identifier.
  if (i < length_ && (AsciiClass(data_[i]) & kIdentifierStart)) {
    i++;
    while (i < length_ && (AsciiClass(data_[i]) & kIdentifierPart)) i++;
    first = false;
  }
  while (i < length_) {
    uint32_t c = data_[i];
    size_t units = 1;
    if (c == '\\') {
      if (i + 1 >= length_ || data_[i + 1] != 'u') {
        return Fail(i, "Invalid identifier escape");
      }
      if (!ScanUnicodeEscape(i + 1, &c)) return false;
      units = 6;
      token.has_escapes = true;
      const bool valid = c < 0x80 ? (first ? IsAsciiIdentifierStart(c)
                                           : IsAsciiIdentifierPart(c))
                                  : (first ? IsNonAsciiIdentifierStart(c)
                                           : IsNonAsciiIdentifierPart(c));
      if (!valid) return Fail(i, "Invalid identifier escape");
    } else if (c < 0x80) {
      if (!(first ? IsAsciiIdentifierStart(c) : IsAsciiIdentifierPart(c))) {
        break;
      }
    } else {
      c = CodePointAt(i, &units);
      if (!(first ? IsNonAsciiIdentifierStart(c)
                  : IsNonAsciiIdentifierPart(c))) {
        break;
      }
    }
    first = false;
    i += units;
  }
  if (first) return FailUnexpected(pos_);
  token.end = i;
  pos_ = i;
  return sink_->Key(token);
}

template <typename Char, typename Sink>
bool Parser<Char, Sink>::ScanNumberOrLiteral() {
  const size_t start = pos_;
  size_t i = pos_;
  uint32_t c = data_[i];
  if (c == 'n' && MatchWord(i, "null", 4)) {
    pos_ += 4;
    return sink_->Literal(Literal::kNull);
  }
  if (c == 't' && MatchWord(i, "true", 4)) {
    pos_ += 4;
    return sink_->Literal(Literal::kTrue);
  }
  if (c == 'f' && MatchWord(i, "false", 5)) {
    pos_ += 5;
    return sink_->Literal(Literal::kFalse);
  }

  NumberToken token{start, 0, NumberKind::kDecimal, false};
  if (c == '+' || c == '-') {
    token.negative = c == '-';
    if (++i >= length_) return FailUnexpected(i);
    c = data_[i];
  }
  if (c == 'I') {
    if (!MatchWord(i, "Infinity", 8)) return FailUnexpected(i);
    token.kind = NumberKind::kInfinity;
    i += 8;
  } else if (c == 'N') {
    if (!MatchWord(i, "NaN", 3)) return FailUnexpected(i);
    token.kind = NumberKind::kNaN;
    i += 3;
  } else if (c == '0' && i + 1 < length_ &&
             (data_[i + 1] == 'x' || data_[i + 1] == 'X')) {
    i += 2;
    const size_t digits = i;
    while (i < length_ && HexValue(data_[i]) >= 0) i++;
    if (i == digits) return FailUnexpected(i);
    token.kind = NumberKind::kHex;
  } else {
    const size_t digits_start = i;
    size_t int_digits = 0;
    if (c == '0') {
      i++;
      int_digits = 1;
    } else {
      while (i < length_ && IsAsciiDigit(data_[i])) {
        i++;
        int_digits++;
      }
    }
    size_t frac_digits = 0;
    if (i < length_ && data_[i] == '.') {
      i++;
      while (i < length_ && IsAsciiDigit(data_[i])) {
        i++;
        frac_digits++;
      }
    }
    if (int_digits == 0 && frac_digits == 0) {
      return FailUnexpected(digits_start);
    }
    if (i < length_ && (data_[i] == 'e' || data_[i] == 'E')) {
      i++;
      if (i < length_ && (data_[i] == '+' || data_[i] == '-')) i++;
      const size_t digits = i;
      while (i < length_ && IsAsciiDigit(data_[i])) i++;
      if (i == digits) return FailUnexpected(i);
    }
  }
  token.end = i;
  pos_ = i;
  return sink_->Number(token);
}

template <typename Char, typename Sink>
Status Parser<Char, Sink>::Parse() {
  // Separate from the sink's result: a sink stops the parser for a pending
  // exception, the parser stops itself for a syntax error.
  State state = State::kValue;
  auto fail = [&]() {
    return error_message_ != nullptr ? Status::kSyntaxError : Status::kAborted;
  };

  for (;;) {
    if (!SkipWhitespace()) return fail();
    switch (state) {
      case State::kValue:
      case State::kArrayValue: {
        if (pos_ >= length_) {
          FailUnexpected(pos_);
          return fail();
        }
        const Char c = data_[pos_];
        if (c == ']' && state == State::kArrayValue) {
          pos_++;
          depth_--;
          if (!sink_->EndArray()) return fail();
          state = State::kAfterValue;
          break;
        }
        if (c == '{' || c == '[') {
          if (depth_ >= kMaxDepth) {
            Fail(pos_, "Nesting too deep");
            return fail();
          }
          pos_++;
          const bool object = c == '{';
          stack_[depth_++] = object;
          if (!(object ? sink_->BeginObject() : sink_->BeginArray())) {
            return fail();
          }
          state = object ? State::kObjectKey : State::kArrayValue;
          break;
        }
        state_is_key_ = false;
        if (!(c == '"' || c == '\'' ? ScanString() : ScanNumberOrLiteral())) {
          return fail();
        }
        state = State::kAfterValue;
        break;
      }
      case State::kObjectKey: {
        if (pos_ >= length_) {
          FailUnexpected(pos_);
          return fail();
        }
        const Char c = data_[pos_];
        if (c == '}') {
          pos_++;
          depth_--;
          if (!sink_->EndObject()) return fail();
          state = State::kAfterValue;
          break;
        }
        state_is_key_ = true;
        if (!(c == '"' || c == '\'' ? ScanString() : ScanIdentifier())) {
          return fail();
        }
        state_is_key_ = false;
        if (!SkipWhitespace()) return fail();
        if (pos_ >= length_ || data_[pos_] != ':') {
          FailUnexpected(pos_);
          return fail();
        }
        pos_++;
        state = State::kValue;
        break;
      }
      case State::kAfterValue: {
        if (depth_ == 0) {
          if (pos_ < length_) {
            FailUnexpected(pos_);
            return fail();
          }
          return Status::kOk;
        }
        if (pos_ >= length_) {
          FailUnexpected(pos_);
          return fail();
        }
        const Char c = data_[pos_];
        const bool object = stack_[depth_ - 1];
        if (c == ',') {
          pos_++;
          state = object ? State::kObjectKey : State::kArrayValue;
        } else if (c == (object ? '}' : ']')) {
          pos_++;
          depth_--;
          if (!(object ? sink_->EndObject() : sink_->EndArray())) {
            return fail();
          }
        } else {
          FailUnexpected(pos_);
          return fail();
        }
        break;
      }
    }
  }
}

// Helpers for sinks.

// Calls `emit(code_unit)` for each UTF-16 code unit of the decoded content of
// a string token that the parser accepted.
template <typename Char, typename Emit>
void DecodeString(const Char* data, const StringToken& token, Emit&& emit) {
  size_t i = token.begin;
  const size_t end = token.end;
  while (i < end) {
    const uint32_t c = data[i];
    if (c != '\\') {
      emit(static_cast<char16_t>(c));
      i++;
      continue;
    }
    const uint32_t e = data[i + 1];
    switch (e) {
      case 'b':
        emit(u'\b');
        i += 2;
        break;
      case 'f':
        emit(u'\f');
        i += 2;
        break;
      case 'n':
        emit(u'\n');
        i += 2;
        break;
      case 'r':
        emit(u'\r');
        i += 2;
        break;
      case 't':
        emit(u'\t');
        i += 2;
        break;
      case 'v':
        emit(u'\v');
        i += 2;
        break;
      case '0':
        emit(u'\0');
        i += 2;
        break;
      case 'x':
        emit(static_cast<char16_t>((HexValue(data[i + 2]) << 4) |
                                   HexValue(data[i + 3])));
        i += 4;
        break;
      case 'u':
        emit(static_cast<char16_t>(
            (HexValue(data[i + 2]) << 12) | (HexValue(data[i + 3]) << 8) |
            (HexValue(data[i + 4]) << 4) | HexValue(data[i + 5])));
        i += 6;
        break;
      case '\n':
      case 0x2028:
      case 0x2029:
        i += 2;  // A line continuation.
        break;
      case '\r':
        i += (i + 2 < end && data[i + 2] == '\n') ? 3 : 2;
        break;
      default:
        emit(static_cast<char16_t>(e));
        i += 2;
        break;
    }
  }
}

// Returns the value of a hexadecimal literal's digits, correctly rounded.
template <typename Char>
double HexDigitsToDouble(const Char* data, size_t begin, size_t end) {
  while (begin < end && data[begin] == '0') begin++;
  uint64_t mantissa = 0;
  int exponent = 0;
  bool sticky = false;
  size_t i = begin;
  // Read up to 60 bits exactly, then keep track of what is left.
  for (; i < end && mantissa < (uint64_t{1} << 56); i++) {
    mantissa = (mantissa << 4) | static_cast<uint64_t>(HexValue(data[i]));
  }
  for (; i < end; i++) {
    if (HexValue(data[i]) != 0) sticky = true;
    exponent += 4;
    if (exponent > 2000) return std::numeric_limits<double>::infinity();
  }
  if (mantissa == 0) return 0;
  // Reduce the mantissa to 53 bits, rounding to nearest, ties to even.
  const int bits = std::bit_width(mantissa);
  if (bits > 53) {
    const int shift = bits - 53;
    const uint64_t dropped = mantissa & ((uint64_t{1} << shift) - 1);
    const uint64_t half = uint64_t{1} << (shift - 1);
    mantissa >>= shift;
    exponent += shift;
    if (dropped > half || (dropped == half && (sticky || (mantissa & 1)))) {
      mantissa++;
    }
    if (mantissa == (uint64_t{1} << 53)) {
      mantissa >>= 1;
      exponent++;
    }
  }
  return std::ldexp(static_cast<double>(mantissa), exponent);
}

}  // namespace node::json5

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_JSON5_PARSER_H_
