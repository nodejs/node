// The JSON comment stripping in json_utils.cc. That file includes this one
// more than once, each time in its own namespace, to compile it for
// different instruction sets, so it has no include guard. With
// NODE_JSON_STRIP_AVX2, it classifies 64-unit blocks with AVX2 and must be
// compiled with AVX2 enabled.
// NOLINT(build/header_guard)

// Returns the offset of the first `A`, `B` or `C` in data[i, length), or
// `length` if there is none. Most of a JSON text is not a character that
// StripJsonComments() acts on, so it skips 16 bytes at a time where it can.
template <char A, char B, char C, typename Char>
inline size_t FindFirstOf(const Char* data, size_t i, size_t length) {
  if constexpr (sizeof(Char) == 1) {
    [[maybe_unused]] const uint8_t* p = reinterpret_cast<const uint8_t*>(data);
#if NODE_JSON_UTILS_SSE2
    const __m128i a = _mm_set1_epi8(A);
    const __m128i b = _mm_set1_epi8(B);
    const __m128i c = _mm_set1_epi8(C);
    for (; i + 16 <= length; i += 16) {
      const __m128i v =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
      const __m128i m =
          _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, a), _mm_cmpeq_epi8(v, b)),
                       _mm_cmpeq_epi8(v, c));
      const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
      if (mask != 0) return i + std::countr_zero(mask);
    }
#elif NODE_JSON_UTILS_NEON
    const uint8x16_t a = vdupq_n_u8(A);
    const uint8x16_t b = vdupq_n_u8(B);
    const uint8x16_t c = vdupq_n_u8(C);
    for (; i + 16 <= length; i += 16) {
      const uint8x16_t v = vld1q_u8(p + i);
      const uint8x16_t m =
          vorrq_u8(vorrq_u8(vceqq_u8(v, a), vceqq_u8(v, b)), vceqq_u8(v, c));
      // Narrow each byte of the mask to 4 bits.
      const uint64_t mask = vget_lane_u64(
          vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(m), 4)), 0);
      if (mask != 0) return i + (std::countr_zero(mask) >> 2);
    }
#endif
  } else {
    static_assert(sizeof(Char) == 2);
    [[maybe_unused]] const uint16_t* p =
        reinterpret_cast<const uint16_t*>(data);
#if NODE_JSON_UTILS_SSE2
    const __m128i a = _mm_set1_epi16(A);
    const __m128i b = _mm_set1_epi16(B);
    const __m128i c = _mm_set1_epi16(C);
    for (; i + 8 <= length; i += 8) {
      const __m128i v =
          _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + i));
      const __m128i m = _mm_or_si128(
          _mm_or_si128(_mm_cmpeq_epi16(v, a), _mm_cmpeq_epi16(v, b)),
          _mm_cmpeq_epi16(v, c));
      // Two mask bits per code unit.
      const unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(m));
      if (mask != 0) return i + (std::countr_zero(mask) >> 1);
    }
#elif NODE_JSON_UTILS_NEON
    const uint16x8_t a = vdupq_n_u16(A);
    const uint16x8_t b = vdupq_n_u16(B);
    const uint16x8_t c = vdupq_n_u16(C);
    for (; i + 8 <= length; i += 8) {
      const uint16x8_t v = vld1q_u16(p + i);
      const uint16x8_t m = vorrq_u16(
          vorrq_u16(vceqq_u16(v, a), vceqq_u16(v, b)), vceqq_u16(v, c));
      // Narrow each code unit of the mask to 8 bits.
      const uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(m)), 0);
      if (mask != 0) return i + (std::countr_zero(mask) >> 3);
    }
#endif
  }
  for (; i < length; i++) {
    const Char ch = data[i];
    if (ch == A || ch == B || ch == C) return i;
  }
  return length;
}

// Bitmasks of the characters in a block of 64 code units that
// StripJsonComments() cares about. Bit k is set if code unit k matches.
struct BlockMasks {
  uint64_t quote = 0;
  uint64_t backslash = 0;
  uint64_t slash = 0;
  uint64_t comma = 0;
  uint64_t close = 0;  // `]` or `}`.
  uint64_t whitespace = 0;
};

// The characters that end comments, classified only for blocks that have
// comments.
struct CommentMasks {
  uint64_t star = 0;
  uint64_t newline = 0;  // `\n` or `\r`.
};

#if NODE_JSON_UTILS_SSE2 || NODE_JSON_UTILS_NEON
constexpr bool kHasBlockMasks = true;
#else
constexpr bool kHasBlockMasks = false;
#endif

#if NODE_JSON_STRIP_AVX2
inline __m256i Load32(const uint8_t* p) {
  return _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
}

// Code units above 0xFF saturate to 0 or 0xFF, neither of which is a
// character of interest. Packing works within 128-bit lanes, so the 64-bit
// quarters are put back in order afterwards.
inline __m256i Load32(const uint16_t* p) {
  const __m256i packed = _mm256_packus_epi16(
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p)),
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 16)));
  return _mm256_permute4x64_epi64(packed, 0xD8);
}

inline __m256i Eq(__m256i v, char c) {
  return _mm256_cmpeq_epi8(v, _mm256_set1_epi8(c));
}

inline uint64_t Bits(__m256i m, int shift) {
  return static_cast<uint64_t>(static_cast<uint32_t>(_mm256_movemask_epi8(m)))
         << shift;
}

template <typename Unit>
inline BlockMasks ClassifyBlock(const Unit* p) {
  BlockMasks m;
  for (int k = 0; k < 2; k++) {
    const __m256i v = Load32(p + 32 * k);
    const int shift = 32 * k;
    m.quote |= Bits(Eq(v, '"'), shift);
    m.backslash |= Bits(Eq(v, '\\'), shift);
    m.slash |= Bits(Eq(v, '/'), shift);
    m.comma |= Bits(Eq(v, ','), shift);
    m.close |= Bits(_mm256_or_si256(Eq(v, ']'), Eq(v, '}')), shift);
    m.whitespace |=
        Bits(_mm256_or_si256(_mm256_or_si256(Eq(v, ' '), Eq(v, '\t')),
                             _mm256_or_si256(Eq(v, '\n'), Eq(v, '\r'))),
             shift);
  }
  return m;
}

template <typename Unit>
inline CommentMasks ClassifyCommentChars(const Unit* p) {
  CommentMasks m;
  for (int k = 0; k < 2; k++) {
    const __m256i v = Load32(p + 32 * k);
    const int shift = 32 * k;
    m.star |= Bits(Eq(v, '*'), shift);
    m.newline |= Bits(_mm256_or_si256(Eq(v, '\n'), Eq(v, '\r')), shift);
  }
  return m;
}
#elif NODE_JSON_UTILS_SSE2
inline __m128i Load16(const uint8_t* p) {
  return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
}

// Code units above 0xFF saturate to 0 or 0xFF, neither of which is a
// character of interest.
inline __m128i Load16(const uint16_t* p) {
  return _mm_packus_epi16(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)),
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 8)));
}

template <typename Unit>
inline BlockMasks ClassifyBlock(const Unit* p) {
  BlockMasks m;
  for (int k = 0; k < 4; k++) {
    const __m128i v = Load16(p + 16 * k);
    const auto eq = [&](char c) { return _mm_cmpeq_epi8(v, _mm_set1_epi8(c)); };
    const auto bits = [&](__m128i x) {
      return static_cast<uint64_t>(static_cast<uint16_t>(_mm_movemask_epi8(x)))
             << (16 * k);
    };
    m.quote |= bits(eq('"'));
    m.backslash |= bits(eq('\\'));
    m.slash |= bits(eq('/'));
    m.comma |= bits(eq(','));
    m.close |= bits(_mm_or_si128(eq(']'), eq('}')));
    m.whitespace |= bits(_mm_or_si128(_mm_or_si128(eq(' '), eq('\t')),
                                      _mm_or_si128(eq('\n'), eq('\r'))));
  }
  return m;
}

template <typename Unit>
inline CommentMasks ClassifyCommentChars(const Unit* p) {
  CommentMasks m;
  for (int k = 0; k < 4; k++) {
    const __m128i v = Load16(p + 16 * k);
    const auto eq = [&](char c) { return _mm_cmpeq_epi8(v, _mm_set1_epi8(c)); };
    const auto bits = [&](__m128i x) {
      return static_cast<uint64_t>(static_cast<uint16_t>(_mm_movemask_epi8(x)))
             << (16 * k);
    };
    m.star |= bits(eq('*'));
    m.newline |= bits(_mm_or_si128(eq('\n'), eq('\r')));
  }
  return m;
}
#elif NODE_JSON_UTILS_NEON
inline uint8x16_t Load16(const uint8_t* p) {
  return vld1q_u8(p);
}

// Code units above 0xFF saturate to 0xFF, which is not a character of
// interest.
inline uint8x16_t Load16(const uint16_t* p) {
  return vcombine_u8(vqmovn_u16(vld1q_u16(p)), vqmovn_u16(vld1q_u16(p + 8)));
}

inline uint64_t ToBitmask(uint8x16_t m0,
                          uint8x16_t m1,
                          uint8x16_t m2,
                          uint8x16_t m3) {
  // Bytes 1, 2, 4, ..., 128, twice.
  const uint8x16_t weights =
      vreinterpretq_u8_u64(vdupq_n_u64(0x8040201008040201));
  uint8x16_t sum0 = vpaddq_u8(vandq_u8(m0, weights), vandq_u8(m1, weights));
  const uint8x16_t sum1 =
      vpaddq_u8(vandq_u8(m2, weights), vandq_u8(m3, weights));
  sum0 = vpaddq_u8(sum0, sum1);
  sum0 = vpaddq_u8(sum0, sum0);
  return vgetq_lane_u64(vreinterpretq_u64_u8(sum0), 0);
}

template <typename Unit>
inline BlockMasks ClassifyBlock(const Unit* p) {
  const uint8x16_t v[4] = {
      Load16(p), Load16(p + 16), Load16(p + 32), Load16(p + 48)};
  const auto mask = [&](auto match) {
    return ToBitmask(match(v[0]), match(v[1]), match(v[2]), match(v[3]));
  };
  const auto eq = [](uint8x16_t x, char c) {
    return vceqq_u8(x, vdupq_n_u8(c));
  };
  BlockMasks m;
  m.quote = mask([&](uint8x16_t x) { return eq(x, '"'); });
  m.backslash = mask([&](uint8x16_t x) { return eq(x, '\\'); });
  m.slash = mask([&](uint8x16_t x) { return eq(x, '/'); });
  m.comma = mask([&](uint8x16_t x) { return eq(x, ','); });
  m.close =
      mask([&](uint8x16_t x) { return vorrq_u8(eq(x, ']'), eq(x, '}')); });
  m.whitespace = mask([&](uint8x16_t x) {
    return vorrq_u8(vorrq_u8(eq(x, ' '), eq(x, '\t')),
                    vorrq_u8(eq(x, '\n'), eq(x, '\r')));
  });
  return m;
}

template <typename Unit>
inline CommentMasks ClassifyCommentChars(const Unit* p) {
  const uint8x16_t v[4] = {
      Load16(p), Load16(p + 16), Load16(p + 32), Load16(p + 48)};
  const auto mask = [&](auto match) {
    return ToBitmask(match(v[0]), match(v[1]), match(v[2]), match(v[3]));
  };
  const auto eq = [](uint8x16_t x, char c) {
    return vceqq_u8(x, vdupq_n_u8(c));
  };
  CommentMasks m;
  m.star = mask([&](uint8x16_t x) { return eq(x, '*'); });
  m.newline =
      mask([&](uint8x16_t x) { return vorrq_u8(eq(x, '\n'), eq(x, '\r')); });
  return m;
}
#endif

constexpr size_t kNoComma = SIZE_MAX;

// Bit k of the result is the XOR of bits 0 to k of `x`.
inline uint64_t PrefixXor(uint64_t x) {
  x ^= x << 1;
  x ^= x << 2;
  x ^= x << 4;
  x ^= x << 8;
  x ^= x << 16;
  x ^= x << 32;
  return x;
}

struct BlockSkipState {
  // Below this offset, the character-at-a-time loop is used.
  size_t until = 0;
  // How many times in a row no block could be skipped.
  unsigned misses = 0;

  // Called when the block at `block` cannot be skipped. When that keeps
  // happening, as with comments on every line, wait longer before the next
  // attempt, up to 16 blocks.
  void Stop(size_t block, bool skipped_any) {
    misses = skipped_any ? 0 : std::min(misses + 1, 4u);
    until = block + (size_t{64} << misses);
  }
};

// Skips 64-unit blocks, starting at `i` outside of strings and comments, that
// contain nothing to replace, much like simdjson finds the strings in a
// block: a prefix XOR of the quotes marks the code units inside strings.
// Returns where the character-at-a-time loop must take over, outside of
// strings and comments, and updates `state->until`. This handles most of a
// typical JSON text, in which commas are the only characters outside of
// strings that could need attention.
template <typename Char>
size_t SkipPlainBlocks(const Char* data,
                       size_t i,
                       size_t length,
                       BlockSkipState* state) {
  if constexpr (kHasBlockMasks) {
    const size_t start = i;
    using Unit = std::conditional_t<sizeof(Char) == 1, uint8_t, uint16_t>;
    const Unit* units = reinterpret_cast<const Unit*>(data);
    // A comma at the end of the previous block followed only by whitespace,
    // which depends on the first other character of this block.
    size_t carried = kNoComma;
    // The opening quote of a string that continues into this block.
    size_t open_string = kNoComma;
    // Where the character-at-a-time loop must start if it takes over at the
    // start of this block.
    const auto resume = [&](size_t block) {
      return open_string != kNoComma ? open_string : block;
    };
    for (; i + 64 <= length; i += 64) {
      const BlockMasks m = ClassifyBlock(units + i);
      if (carried != kNoComma) {
        const uint64_t first = ~m.whitespace & (m.whitespace + 1);
        if (first & (m.close | m.slash)) {
          state->Stop(i, i != start);
          return carried;
        }
        if (first != 0) carried = kNoComma;
      }
      // Escapes are rare, so leave blocks with any to the slower loop. A
      // carried comma is only left if this block is all whitespace.
      if (m.backslash != 0) {
        state->Stop(i, i != start);
        return resume(i);
      }
      // Bits from each opening quote up to its closing quote, excluded.
      uint64_t in_string = PrefixXor(m.quote);
      if (open_string != kNoComma) in_string = ~in_string;
      const uint64_t outside = ~(in_string | m.quote);
      uint64_t stop = m.slash & outside;
      const uint64_t commas = m.comma & outside;
      if (commas != 0) {
        // Adding the bit after each comma to the whitespace mask carries
        // through the whitespace after it, onto the next other character.
        const uint64_t next = ((commas << 1) + m.whitespace) & ~m.whitespace;
        uint64_t look_closer = next & (m.close | m.slash) & outside;
        while (look_closer != 0) {
          const uint64_t bit = look_closer & (~look_closer + 1);
          // The comma is the last one before the character it carried to.
          const uint64_t before = commas & (bit - 1);
          stop |= uint64_t{1} << (63 - std::countl_zero(before));
          look_closer ^= bit;
        }
        // The last comma, if only whitespace follows it in this block.
        const int last = 63 - std::countl_zero(commas);
        const uint64_t last_bit = uint64_t{1} << last;
        if ((~m.whitespace & ~(last_bit | (last_bit - 1))) == 0) {
          carried = i + last;
        }
      }
      if (stop != 0) {
        state->Stop(i, i != start);
        return i + std::countr_zero(stop);
      }
      // Track a string that continues into the next block.
      if (in_string >> 63) {
        if (m.quote != 0) {
          open_string = i + 63 - std::countl_zero(m.quote);
        }
      } else {
        open_string = kNoComma;
      }
    }
    if (carried != kNoComma) {
      state->until = length;
      return carried;
    }
    state->until = length;
    return resume(i);
  }
  state->until = length;
  return i;
}

template <typename Char>
inline bool IsJsonWhitespace(Char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

constexpr int kNone = -1;
constexpr size_t kUnterminated = SIZE_MAX;

// Returns the last character in data[start, end) that is not whitespace, or
// `fallback` if there is none.
template <typename Char>
inline int LastSignificant(const Char* data,
                           size_t start,
                           size_t end,
                           int fallback) {
  while (end > start) {
    const Char c = data[--end];
    if (!IsJsonWhitespace(c)) return c;
  }
  return fallback;
}

// Returns the offset after the line comment that starts at `i`.
template <typename Char>
inline size_t LineCommentEnd(const Char* data, size_t i, size_t length) {
  return FindFirstOf<'\n', '\r', '\r'>(data, i + 2, length);
}

// Returns the offset after the block comment that starts at `i`, or
// kUnterminated.
template <typename Char>
inline size_t BlockCommentEnd(const Char* data, size_t i, size_t length) {
  for (size_t j = i + 2;; j++) {
    j = FindFirstOf<'*', '*', '*'>(data, j, length);
    if (j + 1 >= length) return kUnterminated;
    if (data[j + 1] == '/') return j + 2;
  }
}

// Returns the offset after the string whose contents start at `i`.
template <typename Char>
inline size_t StringEnd(const Char* data, size_t i, size_t length) {
  for (;;) {
    i = FindFirstOf<'"', '\\', '\\'>(data, i, length);
    if (i >= length) return length;
    if (data[i] == '"') return i + 1;
    i += 2;
  }
}

// Returns the first character in data[start, end) that is not whitespace, or
// kNone if there is none.
template <typename Char>
inline int FirstSignificant(const Char* data, size_t start, size_t end) {
  for (; start < end; start++) {
    if (!IsJsonWhitespace(data[start])) return data[start];
  }
  return kNone;
}

// Bits 0 to n - 1, for n from 0 to 64.
inline uint64_t BitsBelow(int n) {
  return n >= 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1;
}

// Replaces data[from, to), which holds no line breaks, with spaces.
template <typename Char>
inline void BlankLine(Char* data, size_t from, size_t to) {
  std::fill(data + from, data + to, Char{' '});
}

// Replaces data[from, to) with spaces, except line breaks.
template <typename Char>
inline void BlankComment(Char* data, size_t from, size_t to) {
  while (from < to) {
    const size_t line_end = FindFirstOf<'\n', '\r', '\r'>(data, from, to);
    BlankLine(data, from, line_end);
    from = line_end + 1;
  }
}

// Replaces the code units of the block at `block` whose bits are set in
// `mask` with spaces, except line breaks, whose bits are set in `newlines`.
template <typename Char>
inline void BlankMaskedComments(Char* data,
                                size_t block,
                                uint64_t mask,
                                uint64_t newlines) {
  mask &= ~newlines;
  while (mask != 0) {
    const int from = std::countr_zero(mask);
    const uint64_t rest = ~(mask >> from);
    const int run = rest == 0 ? 64 - from : std::countr_zero(rest);
    BlankLine(data, block + from, block + from + run);
    mask &= ~BitsBelow(from + run);
  }
}

// Returns whether a comma after `prev`, the significant character before it,
// follows a value.
inline bool FollowsValue(int prev) {
  return prev != kNone && prev != '[' && prev != '{' && prev != ',' &&
         prev != ':';
}

// Where the stripped text goes. Code units are copied from `src` to `dst` only
// as far as they need to be before something is written, so that a separate
// copy of the whole text is not needed. With `src == dst`, nothing is copied.
template <typename Char>
struct StripOutput {
  const Char* src;
  Char* dst;
  size_t written = 0;

  // Makes dst[0, upto) hold the text up to `upto`.
  void Flush(size_t upto) {
    if (upto <= written) return;
    if (dst != src) {
      memcpy(dst + written, src + written, (upto - written) * sizeof(Char));
    }
    written = upto;
  }
};

// What continues from one block into the next in StripBlocks(), besides a
// pending comma.
enum class Carry { kNone, kString, kLineComment, kBlockComment };

// Like SkipPlainBlocks(), but replaces the comments and trailing commas in the
// blocks it passes rather than stopping at them, finding the comments in a
// block one after the other: each one changes which code units are in strings
// after it. It still stops for escapes outside of comments, which are rare,
// leaving them to the character-at-a-time loop.
// Reads `out->src` and writes `out->dst`, which it flushes a block at a time.
template <typename Char>
size_t StripBlocks(StripOutput<Char>* out,
                   size_t i,
                   size_t length,
                   BlockSkipState* state,
                   bool* changed) {
  if constexpr (!kHasBlockMasks) {
    state->until = length;
    return i;
  } else {
    const size_t start = i;
    const Char* src = out->src;
    Char* dst = out->dst;
    using Unit = std::conditional_t<sizeof(Char) == 1, uint8_t, uint16_t>;
    const Unit* units = reinterpret_cast<const Unit*>(src);
    Carry carry = Carry::kNone;
    // The opening quote or comment start that `carry` is about.
    size_t carry_pos = 0;
    // For a block comment, whether the previous block ended with a `*` that a
    // `/` at the start of this block would close it with, and how many code
    // units at the start of this block cannot be part of its end.
    bool carry_star = false;
    int carry_skip = 0;
    // A comma after a value with nothing but whitespace and comments after it
    // so far, which is trailing if a closing `]` or `}` comes next.
    size_t pending = kNoComma;
    for (; i + 64 <= length; i += 64) {
      const BlockMasks m = ClassifyBlock(units + i);
      // Copy the block while it is in cache. Everything below writes only to
      // flushed blocks, and looks back only at them.
      out->Flush(i + 64);
      CommentMasks cm;
      bool have_cm = false;
      // The code units at the start of this block that are in a comment from
      // the previous block, which are replaced here.
      uint64_t lead = 0;
      if (carry == Carry::kLineComment) {
        cm = ClassifyCommentChars(units + i);
        have_cm = true;
        if (cm.newline == 0) {
          BlankLine(dst, i, i + 64);
          continue;
        }
        const int end = std::countr_zero(cm.newline);
        BlankLine(dst, i, i + end);
        lead = BitsBelow(end);
        carry = Carry::kNone;
      } else if (carry == Carry::kBlockComment) {
        cm = ClassifyCommentChars(units + i);
        have_cm = true;
        const uint64_t ends = cm.star & (m.slash >> 1) & ~BitsBelow(carry_skip);
        int end;
        if (carry_star && (m.slash & 1)) {
          end = 1;
        } else if (ends != 0) {
          end = std::countr_zero(ends) + 2;
        } else {
          carry_star = (cm.star >> 63) != 0;
          carry_skip = 0;
          continue;
        }
        // Only now is it known that the comment ends.
        BlankComment(dst, carry_pos, i + end);
        *changed = true;
        lead = BitsBelow(end);
        carry = Carry::kNone;
      }
      const bool open_string = carry == Carry::kString;
      // The part of a comment in `lead` has already been replaced.
      if (m.backslash & ~lead) {
        state->Stop(i, i != start);
        if (pending != kNoComma) return pending;
        // Resume after the end of a comment from the previous block, which
        // the source still has.
        return open_string ? carry_pos : i + std::popcount(lead);
      }

      // Find the comments one after the other. A quote in a comment does not
      // start or end a string, so the string bits after each comment are
      // worked out again without the quotes in it.
      uint64_t comments = lead;
      uint64_t quote = m.quote & ~lead;
      uint64_t in_string = PrefixXor(quote);
      if (open_string) in_string = ~in_string;
      uint64_t outside = ~(in_string | quote | comments);
      // A comment that continues into the next block.
      int crossing = -1;
      bool crossing_line = false;
      if (m.slash & outside) {
        if (!have_cm) cm = ClassifyCommentChars(units + i);
        uint64_t unsettled = ~lead;
        for (;;) {
          const uint64_t slashes = m.slash & outside & unsettled;
          uint64_t starts = slashes & ((m.slash | cm.star) >> 1);
          bool line;
          if (starts != 0) {
            line = (m.slash >> (std::countr_zero(starts) + 1)) & 1;
          } else if ((slashes >> 63) && i + 64 < length &&
                     (src[i + 64] == '/' || src[i + 64] == '*')) {
            // A comment that starts with the last code unit of this block.
            starts = uint64_t{1} << 63;
            line = src[i + 64] == '/';
          } else {
            // Any other `/` is not valid JSON, so leave it for the parser.
            break;
          }
          const int c = std::countr_zero(starts);
          // A block comment can end exactly at the end of the block, so
          // whether it ends is not told by `end`.
          bool ends_here = false;
          int end = 64;
          if (line) {
            const uint64_t newlines = cm.newline & ~BitsBelow(c + 2);
            ends_here = newlines != 0;
            if (ends_here) end = std::countr_zero(newlines);
          } else {
            const uint64_t ends = cm.star & (m.slash >> 1) & ~BitsBelow(c + 2);
            ends_here = ends != 0;
            if (ends_here) end = std::countr_zero(ends) + 2;
          }
          const uint64_t comment = BitsBelow(end) & ~BitsBelow(c);
          comments |= comment;
          if (quote & comment) {
            quote &= ~comment;
            in_string = PrefixXor(quote);
            if (open_string) in_string = ~in_string;
            outside = ~(in_string | quote | comments);
          } else {
            outside &= ~comment;
          }
          if (!ends_here) {
            crossing = c;
            crossing_line = line;
            break;
          }
          if (end == 64) break;
          unsettled = ~BitsBelow(end);
        }
        // Comments that end in this block can be replaced at once, which also
        // lets the look back from a trailing comma pass over them.
        const uint64_t ended =
            comments & ~lead &
            (crossing >= 0 ? BitsBelow(crossing) : ~uint64_t{0});
        if (ended != 0) {
          BlankMaskedComments(dst, i, ended, cm.newline);
          *changed = true;
        }
      }

      // Comments count as whitespace when looking for what follows a comma.
      const uint64_t space = m.whitespace | comments;
      if (pending != kNoComma) {
        const uint64_t first = ~space & (space + 1);
        if ((first & m.close) &&
            FollowsValue(LastSignificant(dst, 0, pending, kNone))) {
          dst[pending] = ' ';
          *changed = true;
        }
        if (first != 0) pending = kNoComma;
      }
      const uint64_t commas = m.comma & outside;
      if (commas != 0) {
        const uint64_t next = ((commas << 1) + space) & ~space;
        uint64_t closers = next & m.close & outside;
        while (closers != 0) {
          const uint64_t bit = closers & (~closers + 1);
          const uint64_t before = commas & (bit - 1);
          const size_t comma = i + 63 - std::countl_zero(before);
          if (FollowsValue(LastSignificant(dst, 0, comma, kNone))) {
            dst[comma] = ' ';
            *changed = true;
          }
          closers ^= bit;
        }
        // The last comma, if nothing but whitespace and comments follows it
        // in this block.
        const int last = 63 - std::countl_zero(commas);
        const uint64_t last_bit = uint64_t{1} << last;
        if ((~space & ~(last_bit | (last_bit - 1))) == 0) {
          pending = i + last;
        }
      }

      if (crossing >= 0) {
        carry_pos = i + crossing;
        if (crossing_line) {
          BlankLine(dst, carry_pos, i + 64);
          *changed = true;
          carry = Carry::kLineComment;
        } else {
          carry = Carry::kBlockComment;
          // The opening `/*` takes the first two code units of the comment.
          carry_star = (cm.star >> 63) != 0 && crossing <= 61;
          carry_skip = crossing == 63 ? 1 : 0;
        }
      } else if (in_string >> 63) {
        if (quote != 0) carry_pos = i + 63 - std::countl_zero(quote);
        carry = Carry::kString;
      } else {
        carry = Carry::kNone;
      }
    }
    state->until = length;
    if (carry == Carry::kLineComment) {
      // Finish the comment, so that the slower loop can start before it.
      const size_t end = FindFirstOf<'\n', '\r', '\r'>(src, i, length);
      out->Flush(end);
      BlankLine(dst, i, end);
      i = end;
      carry = Carry::kNone;
    }
    if (pending != kNoComma) return pending;
    if (carry != Carry::kNone) return carry_pos;
    return i;
  }
}

// Rather than track the state at every character, this jumps from one `"`,
// `/` or `,` outside of strings to the next. Whether a comma follows a value
// is decided by looking back at the last character before it that is not
// whitespace. Whether it is trailing is decided once the next character that
// is neither whitespace nor in a comment has been reached.
// With kModify, writes the text with what needs replacing replaced to `dst`,
// which may be `data`, and returns whether there was anything. Otherwise,
// returns the offset JsonStripStart() describes, and `dst` is unused.
template <bool kModify, typename Char>
std::conditional_t<kModify, bool, size_t> ProcessJsonComments(const Char* data,
                                                              Char* dst,
                                                              size_t length,
                                                              size_t start) {
  bool changed = false;
  [[maybe_unused]] StripOutput<Char> out{data, dst};
  // `region` is where the text after the last string, comment or comma
  // starts, and `prev` is the last significant character before it, so that
  // looking back or ahead never crosses a string or a comment.
  size_t region = 0;
  int prev = kNone;
  // A comma after a value that is trailing if the next significant character
  // closes an array or object.
  size_t pending = kNoComma;
  // No comment precedes `start`, so looking back from it is safe.
  size_t i = start;
  BlockSkipState skip;
  for (;;) {
    if (i >= skip.until && pending == kNoComma) {
      if constexpr (kModify) {
        const size_t from = i;
        i = StripBlocks(&out, i, length, &skip, &changed);
        if (i != from) {
          // `data` still has the comments StripBlocks() passed, so look back
          // at what it wrote instead.
          prev = LastSignificant(dst, 0, i, kNone);
          region = i;
        }
      } else {
        i = SkipPlainBlocks(data, i, length, &skip);
      }
    }
    i = FindFirstOf<'"', '/', ','>(data, i, length);
    const bool comment = i + 1 < length && data[i] == '/' &&
                         (data[i + 1] == '/' || data[i + 1] == '*');
    if (pending != kNoComma) {
      int next = FirstSignificant(data, region, i);
      if (next == kNone && i < length && !comment) next = data[i];
      if (next != kNone) {
        if (next == ']' || next == '}') {
          if constexpr (!kModify) {
            return pending;
          } else {
            out.Flush(pending + 1);
            dst[pending] = ' ';
            changed = true;
          }
        }
        pending = kNoComma;
      }
    }
    if (i >= length) break;
    const auto c = data[i];
    if (c == '"') {
      i = StringEnd(data, i + 1, length);
      prev = '"';
      region = i;
      continue;
    }
    if (c == '/') {
      if (!comment) {
        i++;
        continue;
      }
      size_t end;
      if (data[i + 1] == '/') {
        end = LineCommentEnd(data, i, length);
        if constexpr (kModify) {
          out.Flush(end);
          BlankLine(dst, i, end);
        }
      } else {
        end = BlockCommentEnd(data, i, length);
        // Leave an unterminated comment and the rest for the parser.
        if (end == kUnterminated) break;
        if constexpr (kModify) {
          out.Flush(end);
          BlankComment(dst, i, end);
        }
      }
      // A pending comma before the comment may be replaced as well.
      if constexpr (!kModify) return pending != kNoComma ? pending : i;
      changed = true;
      prev = LastSignificant(data, region, i, prev);
      region = i = end;
      continue;
    }
    // A comma.
    const int before = LastSignificant(data, region, i, prev);
    if (before != kNone && before != '[' && before != '{' && before != ',' &&
        before != ':') {
      pending = i;
    }
    prev = ',';
    region = ++i;
  }
  if constexpr (kModify) {
    out.Flush(length);
    return changed;
  } else {
    return length;
  }
}
