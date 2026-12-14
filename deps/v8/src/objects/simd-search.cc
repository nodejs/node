// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/objects/simd.h"

#ifdef V8_SIMD_ONE_BYTE_SEARCH

#include <algorithm>
#include <cstring>

// Highway compiles this file once per target; see foreach_target.h.
#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "src/objects/simd-search.cc"
#include "hwy/foreach_target.h"
#include "hwy/highway.h"
#include "src/base/bits.h"
#include "src/base/logging.h"
#include "src/base/memory.h"

HWY_BEFORE_NAMESPACE();
namespace v8::internal::HWY_NAMESPACE {
namespace {

namespace hw = hwy::HWY_NAMESPACE;

// Each false positive costs up to |pattern_length| character comparisons. The
// search bails out once their total exceeds the distance scanned plus an
// allowance of kSimdSearchBaseAllowance + 2 * |pattern_length|, so the verify
// work stays linear in the subject length while a few early false positives
// do not trigger a switch to the slower fallback.
constexpr int kSimdSearchBaseAllowance = 64;

// Checks the candidates flagged by the first+last character filter, in
// ascending order.
class OneByteCandidateVerifier {
 public:
  OneByteCandidateVerifier(base::Vector<const uint8_t> subject,
                           base::Vector<const uint8_t> pattern, int start_index,
                           bool allow_bailout, int* resume_index)
      : subject_(subject.data()),
        pattern_(pattern.data()),
        pattern_length_(pattern.length()),
        start_index_(start_index),
        allow_bailout_(allow_bailout),
        badness_(-kSimdSearchBaseAllowance - 2 * pattern.length()),
        resume_index_(resume_index) {}

  const uint8_t* subject() const { return subject_; }
  int last_offset() const { return pattern_length_ - 1; }
  uint8_t first_char() const { return pattern_[0]; }
  uint8_t last_char() const { return pattern_[pattern_length_ - 1]; }

  // Checks the candidate at |pos|, which must have passed the filter. Returns
  // |pos| on a match, -1 otherwise, or kSimdSearchBailout.
  V8_INLINE int Verify(int pos) {
    if (MiddleMatches(pos)) return pos;
    if (allow_bailout_) {
      badness_ += pattern_length_;
      if (badness_ > pos - start_index_) {
        *resume_index_ = pos + 1;
        return kSimdSearchBailout;
      }
    }
    return -1;
  }

  // Bit k of |mask| stands for the candidate at |base| + k. Returns the match
  // index, -1 if none of the candidates match, or kSimdSearchBailout.
  V8_INLINE int VerifyMask(int base, uint64_t mask) {
    while (mask != 0) {
      int result = Verify(base + base::bits::CountTrailingZeros64(mask));
      if (result != -1) return result;
      mask &= mask - 1;
    }
    return -1;
  }

 private:
  // Whether |s| and the pattern agree on sizeof(T) bytes at |offset|.
  template <typename T>
  V8_INLINE bool EqualAt(const uint8_t* s, int offset) const {
    return base::ReadUnalignedValue<T>(s + offset) ==
           base::ReadUnalignedValue<T>(pattern_ + offset);
  }

  V8_INLINE bool MiddleMatches(int pos) const {
    if (pattern_length_ == 2) return true;
    const uint8_t* s = subject_ + pos;
    if (pattern_length_ == 3) return s[1] == pattern_[1];
    if (pattern_length_ <= 6) {
      // Covers [0..3] for length 4 and [1..4] for lengths 5 and 6; first and
      // last characters already matched.
      const int offset = pattern_length_ == 4 ? 0 : 1;
      return EqualAt<uint32_t>(s, offset);
    }
    if (pattern_length_ == 7) {
      // Two overlapping 4-byte loads cover the middle bytes [1..5].
      return EqualAt<uint32_t>(s, 1) && EqualAt<uint32_t>(s, 2);
    }
    if (pattern_length_ <= 10) {
      // Covers [0..7] for length 8 and [1..8] for lengths 9 and 10.
      const int offset = pattern_length_ == 8 ? 0 : 1;
      return EqualAt<uint64_t>(s, offset);
    }
    if (pattern_length_ <= 18) {
      // Two overlapping 8-byte loads cover all middle bytes [1..len-2].
      return EqualAt<uint64_t>(s, 1) &&
             EqualAt<uint64_t>(s, pattern_length_ - 9);
    }
    // Most false positives differ in the second character already; avoid the
    // memcmp call for those.
    if (s[1] != pattern_[1]) return false;
    return memcmp(s + 2, pattern_ + 2, pattern_length_ - 3) == 0;
  }

  const uint8_t* subject_;
  const uint8_t* pattern_;
  int pattern_length_;
  int start_index_;
  bool allow_bailout_;
  int badness_;
  int* resume_index_;
};

// The kernel filters a block of up to 32 candidates at a time: 32 with AVX2
// and up, 16 with SSE and NEON.
using SimdSearchTag = hw::CappedTag<uint8_t, 32>;

// Lane k is set if candidate |p| + k matches the first and last pattern
// character, which are held in all lanes of |first| and |last|.
V8_INLINE hw::MFromD<SimdSearchTag> SimdSearchCandidates(
    const uint8_t* p, int last_offset, hw::VFromD<SimdSearchTag> first,
    hw::VFromD<SimdSearchTag> last) {
  const SimdSearchTag tag;
  return hw::And(hw::Eq(hw::LoadU(tag, p), first),
                 hw::Eq(hw::LoadU(tag, p + last_offset), last));
}

// Returns a mask with bit k set if lane k of |mask| is set.
V8_INLINE uint64_t SimdSearchMaskBits(hw::MFromD<SimdSearchTag> mask) {
  return hw::BitsFromMask(SimdSearchTag(), mask);
}

// Checks the candidates in [start_index, end), all of which must be valid
// match positions in the subject. |state| carries the work budget from one
// call to the next.
//
// The kernel ends with a block that overlaps the previous one and ends at
// |end|, so it requires at least one block's worth of candidates.
V8_NOINLINE int SimdSearchOneByteKernel(int start_index, int end,
                                        OneByteCandidateVerifier* state) {
  const SimdSearchTag tag;
  const int block = static_cast<int>(hw::Lanes(tag));
  // Work on a copy, so that the verifier's fields can live in registers.
  OneByteCandidateVerifier verifier = *state;
  DCHECK_GE(end - start_index, block);
  const uint8_t* s = verifier.subject();
  const int last_offset = verifier.last_offset();
  const auto first = hw::Set(tag, verifier.first_char());
  const auto last = hw::Set(tag, verifier.last_char());
  auto verify_block = [&](int pos, uint64_t keep_mask = ~uint64_t{0}) HWY_ATTR {
    const auto eq = SimdSearchCandidates(s + pos, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
      return verifier.VerifyMask(pos, SimdSearchMaskBits(eq) & keep_mask);
    }
    return -1;
  };

  int i = start_index;
  for (; i <= end - 2 * block; i += 2 * block) {
    const auto eq0 = SimdSearchCandidates(s + i, last_offset, first, last);
    const auto eq1 =
        SimdSearchCandidates(s + i + block, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, hw::Or(eq0, eq1)))) {
      if (int r = verifier.VerifyMask(i, SimdSearchMaskBits(eq0)); r != -1) {
        return r;
      }
      if (int r = verifier.VerifyMask(i + block, SimdSearchMaskBits(eq1));
          r != -1) {
        return r;
      }
    }
  }
  if (i <= end - block) {
    if (int r = verify_block(i); r != -1) {
      return r;
    }
    i += block;
  }
  if (i < end) {
    // The final block ends at |end| and overlaps candidates before |i|,
    // which have already been checked.
    const int pos = end - block;
    if (int r = verify_block(pos, ~uint64_t{0} << (i - pos)); r != -1) {
      return r;
    }
  }
  *state = verifier;
  return -1;
}

// SimdSearchOneByte looks for the first pattern character with memchr while
// its occurrences are sparse, and runs the kernel while they are dense. The
// kernel scans more slowly than memchr, but handles an occurrence faster than
// a memchr call does.
//
// An occurrence at most this many characters after the previous one counts as
// dense.
constexpr int kSimdSearchDenseDistance = 256;
// A kernel run covers at least this many candidates. For fewer, switching to
// the kernel costs more than it saves.
constexpr int kSimdSearchMinCandidates = 64;
// A kernel run covers at most this many candidates. After it, memchr checks
// whether occurrences are still dense. The limit starts at the minimum and
// quadruples each time they are, so the kernel scans at most a small multiple
// of the dense text seen so far.
constexpr int kSimdSearchMinWindow = 1024;
constexpr int kSimdSearchMaxWindow = 1 << 20;
static_assert(kSimdSearchMinCandidates >= hw::MaxLanes(SimdSearchTag()));

// SimdSearchOneByteBatch uses the same two modes and window growth, but starts
// with a larger window and stays in the kernel while kernel runs contain
// matches.
//
// The window until memchr finds a sparse occurrence.
constexpr int kSimdSearchBatchInitialWindow = 4096;
// With fewer candidates left, the batch search does not use memchr.
constexpr int kSimdSearchBatchMemchrThreshold = 128;

enum class BatchKernelStatus {
  // All candidates were handled.
  kContinue,
  // The output is full.
  kFull,
  // Too many false positives; see OneByteCandidateVerifier.
  kBailout,
};

// Records a match of length 1 for every bit of |mask|, in which bit k stands
// for position |base| + k. Returns true once the output is full.
V8_INLINE bool EmitCharMask(int base, uint64_t mask, MatchOffsetsWriter& out) {
  DCHECK_NE(mask, 0u);
  do {
    const int pos = base + base::bits::CountTrailingZeros64(mask);
    out.Add(pos, pos + 1);
    if (out.is_full()) return true;
    mask &= mask - 1;
  } while (mask != 0);
  return false;
}

// Finds the occurrences of |needle| at or after |start_index|. Every lane that
// compares equal is a match, so there is nothing to verify and no bailout.
// Returns the number of matches.
V8_NOINLINE int SimdSearchOneByteCharBatchKernel(
    base::Vector<const uint8_t> subject, uint8_t needle, int start_index,
    int32_t* output, int output_size) {
  const SimdSearchTag tag;
  const int block = static_cast<int>(hw::Lanes(tag));
  // Two blocks of lane bits fit into one mask.
  static_assert(2 * hw::MaxLanes(SimdSearchTag()) <= 64);
  const uint8_t* s = subject.data();
  const int end = subject.length();
  const auto target = hw::Set(tag, needle);
  MatchOffsetsWriter out(output, output_size);

  int i = start_index;
  for (; i <= end - 2 * block; i += 2 * block) {
    const auto eq0 = hw::Eq(hw::LoadU(tag, s + i), target);
    const auto eq1 = hw::Eq(hw::LoadU(tag, s + i + block), target);
    if (V8_UNLIKELY(!hw::AllFalse(tag, hw::Or(eq0, eq1)))) {
      const uint64_t mask =
          SimdSearchMaskBits(eq0) | (SimdSearchMaskBits(eq1) << block);
      if (EmitCharMask(i, mask, out)) return out.match_count();
    }
  }
  if (i <= end - block) {
    const auto eq = hw::Eq(hw::LoadU(tag, s + i), target);
    if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
      if (EmitCharMask(i, SimdSearchMaskBits(eq), out)) {
        return out.match_count();
      }
    }
    i += block;
  }
  if (i < end) {
    if (end - start_index >= block) {
      // The final block ends at |end| and overlaps positions before |i|,
      // which have already been handled.
      const int pos = end - block;
      const auto eq = hw::Eq(hw::LoadU(tag, s + pos), target);
      if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
        const uint64_t mask =
            SimdSearchMaskBits(eq) & (~uint64_t{0} << (i - pos));
        if (mask != 0) EmitCharMask(pos, mask, out);
      }
    } else {
      // The subject is shorter than one block.
      for (; i < end; ++i) {
        if (s[i] == needle) {
          out.Add(i, i + 1);
          if (out.is_full()) break;
        }
      }
    }
  }
  return out.match_count();
}

// Checks the candidates in |mask|, in which bit k stands for position
// |base| + k, and records the matches. |span| is the number of positions the
// mask covers.
//
// Matches must not overlap: |min_pos| is the end of the last match, and
// candidates below it are skipped. A match that reaches the end of the span
// overlaps all remaining candidates, so the function returns right away.
template <bool kLengthTwo>
V8_INLINE BatchKernelStatus VerifyMaskBatch(int base, uint64_t mask, int span,
                                            int pattern_length,
                                            OneByteCandidateVerifier& verifier,
                                            int& min_pos,
                                            MatchOffsetsWriter& out) {
  DCHECK_NE(mask, 0u);
  do {
    const int pos = base + base::bits::CountTrailingZeros64(mask);
    mask &= mask - 1;
    if (pos < min_pos) continue;
    if constexpr (!kLengthTwo) {
      const int result = verifier.Verify(pos);
      if (result == kSimdSearchBailout) return BatchKernelStatus::kBailout;
      if (result < 0) continue;
    }
    out.Add(pos, pos + pattern_length);
    min_pos = pos + pattern_length;
    if (out.is_full()) return BatchKernelStatus::kFull;
    if (min_pos >= base + span) return BatchKernelStatus::kContinue;
  } while (mask != 0);
  return BatchKernelStatus::kContinue;
}

// Like SimdSearchOneByteKernel, but records all non-overlapping matches among
// the candidates in [start_index, end) instead of returning the first one.
// The two blocks of an iteration share one 64-bit candidate mask.
//
// On kContinue, |*next_index| is the next candidate to check. It lies past
// |end| if the last match extends beyond it.
//
// With |kLengthTwo|, the pattern has two characters. The first+last filter is
// then exact and candidates need no verification.
template <bool kLengthTwo>
V8_NOINLINE BatchKernelStatus SimdSearchOneByteBatchKernel(
    int start_index, int end, OneByteCandidateVerifier* state,
    MatchOffsetsWriter* writer, int* next_index) {
  const SimdSearchTag tag;
  const int block = static_cast<int>(hw::Lanes(tag));
  static_assert(2 * hw::MaxLanes(SimdSearchTag()) <= 64);
  // Work on copies, so that the fields can live in registers.
  OneByteCandidateVerifier verifier = *state;
  MatchOffsetsWriter out = *writer;
  DCHECK_GE(end - start_index, block);
  const uint8_t* s = verifier.subject();
  const int last_offset = kLengthTwo ? 1 : verifier.last_offset();
  const int pattern_length = last_offset + 1;
  const auto first = hw::Set(tag, verifier.first_char());
  const auto last = hw::Set(tag, verifier.last_char());
  int min_pos = start_index;

  int i = start_index;
  while (i <= end - 2 * block) {
    const auto eq0 = SimdSearchCandidates(s + i, last_offset, first, last);
    const auto eq1 =
        SimdSearchCandidates(s + i + block, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, hw::Or(eq0, eq1)))) {
      const uint64_t mask =
          SimdSearchMaskBits(eq0) | (SimdSearchMaskBits(eq1) << block);
      BatchKernelStatus status = VerifyMaskBatch<kLengthTwo>(
          i, mask, 2 * block, pattern_length, verifier, min_pos, out);
      if (status != BatchKernelStatus::kContinue) {
        *writer = out;
        return status;
      }
      if (min_pos > i + 2 * block) {
        // The last match extends past both blocks.
        i = min_pos;
        continue;
      }
    }
    i += 2 * block;
  }
  DCHECK_LE(min_pos, i);
  if (i <= end - block) {
    const auto eq = SimdSearchCandidates(s + i, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
      BatchKernelStatus status =
          VerifyMaskBatch<kLengthTwo>(i, SimdSearchMaskBits(eq), block,
                                      pattern_length, verifier, min_pos, out);
      if (status != BatchKernelStatus::kContinue) {
        *writer = out;
        return status;
      }
    }
    i += block;
    if (min_pos > i) i = min_pos;
  }
  if (i < end) {
    // The final block ends at |end| and overlaps candidates before |i|,
    // which have already been handled.
    const int pos = end - block;
    DCHECK_GE(pos, start_index);
    DCHECK_GT(i, pos);
    const auto eq = SimdSearchCandidates(s + pos, last_offset, first, last);
    if (V8_UNLIKELY(!hw::AllFalse(tag, eq))) {
      const uint64_t mask =
          SimdSearchMaskBits(eq) & (~uint64_t{0} << (i - pos));
      if (mask != 0) {
        BatchKernelStatus status = VerifyMaskBatch<kLengthTwo>(
            pos, mask, block, pattern_length, verifier, min_pos, out);
        if (status != BatchKernelStatus::kContinue) {
          *writer = out;
          return status;
        }
      }
    }
  }
  if constexpr (!kLengthTwo) *state = verifier;
  *writer = out;
  *next_index = std::max(end, min_pos);
  return BatchKernelStatus::kContinue;
}

}  // namespace

int SimdSearchOneByteImpl(base::Vector<const uint8_t> subject,
                          base::Vector<const uint8_t> pattern, int start_index,
                          bool allow_bailout, int* resume_index) {
  CHECK_GE(start_index, 0);
  CHECK_GE(pattern.length(), 2);
  const uint8_t* s = subject.data();
  const int end = subject.length() - pattern.length() + 1;
  const int last_offset = pattern.length() - 1;
  const uint8_t first = pattern[0];
  const uint8_t last = pattern[last_offset];
  OneByteCandidateVerifier verifier(subject, pattern, start_index,
                                    allow_bailout, resume_index);
  int window = kSimdSearchMinWindow;
  int i = start_index;
  while (i < end) {
    const void* hit = memchr(s + i, first, end - i);
    if (hit == nullptr) return -1;
    const int pos = static_cast<int>(static_cast<const uint8_t*>(hit) - s);
    if (s[pos + last_offset] == last) {
      int result = verifier.Verify(pos);
      if (result != -1) return result;
    }
    const bool dense = pos - i < kSimdSearchDenseDistance;
    i = pos + 1;
    if (!dense) {
      window = kSimdSearchMinWindow;
      continue;
    }
    const int candidates = std::min(window, end - i);
    if (candidates < kSimdSearchMinCandidates) continue;
    int result = SimdSearchOneByteKernel(i, i + candidates, &verifier);
    if (result != -1) return result;
    i += candidates;
    window = std::min(window * 4, kSimdSearchMaxWindow);
  }
  return -1;
}

// Alternates between two ways of finding candidates, until the output is full
// or the subject is exhausted:
//
// - memchr on the first pattern character. It skips text without candidates
//   quickly and is used while occurrences are sparse.
// - The batch kernel. It handles an occurrence faster than a memchr call does.
//   The search switches to it after a match or a dense occurrence, and runs it
//   on one window at a time. A window without a match sends the search back
//   to memchr. The window grows with each run and is reset when memchr finds
//   a sparse occurrence.
//
// Fewer candidates than one SIMD block are checked one by one.
int SimdSearchOneByteBatchImpl(base::Vector<const uint8_t> subject,
                               base::Vector<const uint8_t> pattern,
                               int start_index, int32_t* output,
                               int output_size, bool allow_bailout,
                               int* resume_index) {
  CHECK_GE(start_index, 0);
  CHECK_GE(pattern.length(), 1);
  CHECK_GE(output_size, 0);
  CHECK_EQ(output_size % MatchOffsetsWriter::kOffsetsPerMatch, 0);
  *resume_index = -1;
  if (output_size == 0) return 0;

  const int pattern_length = pattern.length();
  // One past the last position at which a match can start.
  const int end = subject.length() - pattern_length + 1;
  if (start_index >= end) return 0;

  if (pattern_length == 1) {
    return SimdSearchOneByteCharBatchKernel(subject, pattern[0], start_index,
                                            output, output_size);
  }

  const uint8_t* s = subject.data();
  const int last_offset = pattern_length - 1;
  const uint8_t first = pattern[0];
  const uint8_t last = pattern[last_offset];
  const int block = static_cast<int>(hw::Lanes(SimdSearchTag()));
  OneByteCandidateVerifier verifier(subject, pattern, start_index,
                                    allow_bailout, resume_index);
  MatchOffsetsWriter out(output, output_size);

  int i = start_index;
  bool use_memchr = (end - i) >= kSimdSearchBatchMemchrThreshold;
  int window = kSimdSearchBatchInitialWindow;

  while (i < end && !out.is_full()) {
    if (use_memchr) {
      const void* hit = memchr(s + i, first, end - i);
      if (hit == nullptr) break;
      const int pos = static_cast<int>(static_cast<const uint8_t*>(hit) - s);
      const bool dense = pos - i < kSimdSearchDenseDistance;
      bool matched = false;
      i = pos + 1;
      if (s[pos + last_offset] == last) {
        const int result = verifier.Verify(pos);
        if (result == kSimdSearchBailout) break;
        if (result >= 0) {
          out.Add(pos, pos + pattern_length);
          i = pos + pattern_length;
          matched = true;
        }
      }
      if (!dense) window = kSimdSearchMinWindow;
      if (matched || dense) use_memchr = false;
      continue;
    }

    if (end - i < block) {
      for (int pos = i; pos < end && !out.is_full();) {
        if (s[pos] == first && s[pos + last_offset] == last) {
          const int result = verifier.Verify(pos);
          if (result == kSimdSearchBailout) break;
          if (result >= 0) {
            out.Add(pos, pos + pattern_length);
            pos += pattern_length;
            continue;
          }
        }
        ++pos;
      }
      break;
    }

    const int window_end = i + std::min(window, end - i);
    const int matches_before = out.match_count();
    const BatchKernelStatus status =
        pattern_length == 2 ? SimdSearchOneByteBatchKernel<true>(
                                  i, window_end, &verifier, &out, &i)
                            : SimdSearchOneByteBatchKernel<false>(
                                  i, window_end, &verifier, &out, &i);
    if (status != BatchKernelStatus::kContinue) break;
    window = std::min(window * 4, kSimdSearchMaxWindow);
    if (out.match_count() == matches_before) {
      use_memchr = (end - i) >= kSimdSearchBatchMemchrThreshold;
    }
  }
  return out.match_count();
}

}  // namespace v8::internal::HWY_NAMESPACE
HWY_AFTER_NAMESPACE();

#if HWY_ONCE
namespace v8::internal {

HWY_EXPORT(SimdSearchOneByteImpl);
HWY_EXPORT(SimdSearchOneByteBatchImpl);

int SimdSearchOneByte(base::Vector<const uint8_t> subject,
                      base::Vector<const uint8_t> pattern, int start_index,
                      bool allow_bailout, int* resume_index) {
  return HWY_DYNAMIC_DISPATCH(SimdSearchOneByteImpl)(
      subject, pattern, start_index, allow_bailout, resume_index);
}

int SimdSearchOneByteBatch(base::Vector<const uint8_t> subject,
                           base::Vector<const uint8_t> pattern, int start_index,
                           int32_t* output, int output_size, bool allow_bailout,
                           int* resume_index) {
  return HWY_DYNAMIC_DISPATCH(SimdSearchOneByteBatchImpl)(
      subject, pattern, start_index, output, output_size, allow_bailout,
      resume_index);
}

}  // namespace v8::internal
#endif  // HWY_ONCE

#endif  // V8_SIMD_ONE_BYTE_SEARCH
