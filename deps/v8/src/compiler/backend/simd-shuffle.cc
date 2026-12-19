// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/simd-shuffle.h"

#include <algorithm>

#include "src/common/globals.h"

namespace v8 {
namespace internal {
namespace compiler {

namespace {

// Sentinel value to pad upper half of 'half-only' shuffles to full-size.
static constexpr uint8_t kShuffleSentinel = 0xFF;

// Take a lane-wise shuffle and expand to a |kSimd128Size| shuffle, filling
// [0..kActiveBytes-1] to the full shuffle indices and
// [kActiveBytes...kSimd128Size-1] set to the sentinel value.
template <size_t N, int kActiveBytes = kSimd128Size>
  requires((kActiveBytes == kSimd128Size || kActiveBytes == kSimd128HalfSize ||
            kActiveBytes == kSimd128QuarterSize) &&
           kActiveBytes % N == 0)
constexpr SimdShuffle::ShuffleArray<kSimd128Size> expand(
    const std::array<uint8_t, N>& in) {
  SimdShuffle::ShuffleArray<kSimd128Size> res{};

  // Fill kActiveBytes with the lane indices.
  constexpr std::size_t lane_bytes = kActiveBytes / N;
  for (unsigned i = 0; i < N; ++i) {
    for (unsigned j = 0; j < lane_bytes; ++j) {
      res[i * lane_bytes + j] = lane_bytes * in[i] + j;
    }
  }
  // Fill the rest with the sentinel value.
  for (unsigned i = kActiveBytes; i < kSimd128Size; ++i) {
    res[i] = kShuffleSentinel;
  }

  return res;
}
template <size_t N>
constexpr SimdShuffle::ShuffleArray<kSimd128Size> expandHalf(
    const std::array<uint8_t, N>& in) {
  return expand<N, kSimd128HalfSize>(in);
}
template <size_t N>
constexpr SimdShuffle::ShuffleArray<kSimd128Size> expandQuarter(
    const std::array<uint8_t, N>& in) {
  return expand<N, kSimd128QuarterSize>(in);
}

using CanonicalShuffle = SimdShuffle::CanonicalShuffle;
using CanonicalPair = std::pair<const SimdShuffle::ShuffleArray<kSimd128Size>,
                                const CanonicalShuffle>;
static constexpr auto canonical_shuffle_list = std::to_array<CanonicalPair>({
    {expand<2>({0, 1}), CanonicalShuffle::kIdentity},
    {expandHalf<1>({0}), CanonicalShuffle::kIdentity},
    {expand<2>({0, 2}), CanonicalShuffle::kS64x2Even},
    {expand<2>({1, 3}), CanonicalShuffle::kS64x2Odd},
    {expand<2>({1, 0}), CanonicalShuffle::kS64x2Reverse},
    {expand<4>({0, 2, 4, 6}), CanonicalShuffle::kS32x4Even},
    {expand<4>({1, 3, 5, 7}), CanonicalShuffle::kS32x4Odd},
    {expand<4>({0, 4, 1, 5}), CanonicalShuffle::kS32x4InterleaveLowHalves},
    {expand<4>({2, 6, 3, 7}), CanonicalShuffle::kS32x4InterleaveHighHalves},
    {expand<4>({3, 2, 1, 0}), CanonicalShuffle::kS32x4Reverse},
    {expand<4>({0, 4, 2, 6}), CanonicalShuffle::kS32x4TransposeEven},
    {expand<4>({1, 5, 3, 7}), CanonicalShuffle::kS32x4TransposeOdd},
    {expand<4>({1, 0, 3, 2}), CanonicalShuffle::kS32x2Reverse},
    {expandHalf<4>({0, 2, 8, 10}), CanonicalShuffle::kS16x4Even},
    {expandHalf<4>({1, 3, 9, 11}), CanonicalShuffle::kS16x4Odd},
    {expand<8>({0, 2, 4, 6, 8, 10, 12, 14}), CanonicalShuffle::kS16x8Even},
    {expand<8>({1, 3, 5, 7, 9, 11, 13, 15}), CanonicalShuffle::kS16x8Odd},
    {expand<8>({0, 8, 1, 9, 2, 10, 3, 11}),
     CanonicalShuffle::kS16x8InterleaveLowHalves},
    {expandHalf<4>({2, 10, 3, 11}),
     CanonicalShuffle::kS16x4InterleaveHighHalves},
    {expand<8>({4, 12, 5, 13, 6, 14, 7, 15}),
     CanonicalShuffle::kS16x8InterleaveHighHalves},
    {expand<8>({0, 8, 2, 10, 4, 12, 6, 14}),
     CanonicalShuffle::kS16x8TransposeEven},
    {expand<8>({1, 9, 3, 11, 5, 13, 7, 15}),
     CanonicalShuffle::kS16x8TransposeOdd},
    {expand<8>({0, 4, 1, 5, 2, 6, 3, 7}),
     CanonicalShuffle::kS16x8TopBottomInterleave},
    {expand<8>({1, 0, 3, 2, 5, 4, 7, 6}), CanonicalShuffle::kS16x2Reverse},
    {expand<8>({3, 2, 1, 0, 7, 6, 5, 4}), CanonicalShuffle::kS16x4Reverse},
    {{7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8},
     CanonicalShuffle::kS64x2ReverseBytes},
    {{3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12},
     CanonicalShuffle::kS32x4ReverseBytes},
    {{1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14},
     CanonicalShuffle::kS16x8ReverseBytes},
    {{0, 16, 1, 17, 2, 18, 3, 19, 4, 20, 5, 21, 6, 22, 7, 23},
     CanonicalShuffle::kS8x16InterleaveLowHalves},
    {expandHalf<8>({4, 20, 5, 21, 6, 22, 7, 23}),
     CanonicalShuffle::kS8x8InterleaveHighHalves},
    {{8, 24, 9, 25, 10, 26, 11, 27, 12, 28, 13, 29, 14, 30, 15, 31},
     CanonicalShuffle::kS8x16InterleaveHighHalves},
    {expandHalf<8>({0, 2, 4, 6, 16, 18, 20, 22}), CanonicalShuffle::kS8x8Even},
    {expandHalf<8>({1, 3, 5, 7, 17, 19, 21, 23}), CanonicalShuffle::kS8x8Odd},
    {{0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30},
     CanonicalShuffle::kS8x16Even},
    {{1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31},
     CanonicalShuffle::kS8x16Odd},
    {{0, 16, 2, 18, 4, 20, 6, 22, 8, 24, 10, 26, 12, 28, 14, 30},
     CanonicalShuffle::kS8x16TransposeEven},
    {{1, 17, 3, 19, 5, 21, 7, 23, 9, 25, 11, 27, 13, 29, 15, 31},
     CanonicalShuffle::kS8x16TransposeOdd},
    {expandHalf<8>({0, 4, 8, 12, 16, 20, 24, 28}),
     CanonicalShuffle::kS8x8DeinterleaveEvenEven},
    {expandHalf<8>({1, 5, 9, 13, 17, 21, 25, 29}),
     CanonicalShuffle::kS8x8DeinterleaveOddEven},
    {expandHalf<8>({2, 6, 10, 14, 18, 22, 26, 30}),
     CanonicalShuffle::kS8x8DeinterleaveEvenOdd},
    {expandHalf<8>({3, 7, 11, 15, 19, 23, 27, 31}),
     CanonicalShuffle::kS8x8DeinterleaveOddOdd},
    {expandHalf<4>({0, 4, 8, 12}),
     CanonicalShuffle::kS16x4DeinterleaveEvenEven},
    {expandHalf<4>({1, 5, 9, 13}), CanonicalShuffle::kS16x4DeinterleaveOddEven},
    {expandHalf<4>({2, 6, 10, 14}),
     CanonicalShuffle::kS16x4DeinterleaveEvenOdd},
    {expandHalf<4>({3, 7, 11, 15}), CanonicalShuffle::kS16x4DeinterleaveOddOdd},
    {expandQuarter<4>({0, 8, 16, 24}),
     CanonicalShuffle::kS8x4DeinterleaveEvenEvenEven},
    {expandQuarter<4>({1, 9, 17, 25}),
     CanonicalShuffle::kS8x4DeinterleaveOddEvenEven},
    {expandQuarter<4>({2, 10, 18, 26}),
     CanonicalShuffle::kS8x4DeinterleaveEvenOddEven},
    {expandQuarter<4>({3, 11, 19, 27}),
     CanonicalShuffle::kS8x4DeinterleaveOddOddEven},
    {expandQuarter<4>({4, 12, 20, 28}),
     CanonicalShuffle::kS8x4DeinterleaveEvenEvenOdd},
    {expandQuarter<4>({5, 13, 21, 29}),
     CanonicalShuffle::kS8x4DeinterleaveOddEvenOdd},
    {expandQuarter<4>({6, 14, 22, 30}),
     CanonicalShuffle::kS8x4DeinterleaveEvenOddOdd},
    {expandQuarter<4>({7, 15, 23, 31}),
     CanonicalShuffle::kS8x4DeinterleaveOddOddOdd},
});

// A single matcher for both full- and half-size shuffles, where the half-size
// only shuffles are padded with the sentinel value. Half-size shuffles
// only match the first half of each shuffle pattern. When `is_swizzle` is true,
// both inputs are the same, so pattern lanes selecting from the second input
// match the corresponding lane of the first.
template <size_t N>
  requires(N == kSimd128QuarterSize || N == kSimd128HalfSize ||
           N == kSimd128Size)
SimdShuffle::CanonicalShuffle TryMatchCanonicalImpl(
    const SimdShuffle::ShuffleArray<N>& shuffle, bool is_swizzle) {
  auto match_lane = [is_swizzle](uint8_t expected, uint8_t actual) {
    if (is_swizzle && expected != kShuffleSentinel) {
      expected &= kSimd128Size - 1;
    }
    return expected == actual;
  };
  for (const auto& [lanes, canonical] : canonical_shuffle_list) {
    if (std::equal(lanes.begin(), lanes.begin() + N, shuffle.begin(),
                   match_lane)) {
      return canonical;
    }
  }
  return CanonicalShuffle::kUnknown;
}

}  // namespace

std::optional<SimdShuffle::ShuffleArray<kSimd128Size>>
SimdShuffle::TryGetCanonicalMask(
    const SimdShuffle::CanonicalShuffle canonical) {
  for (const auto& [mask, kind] : canonical_shuffle_list) {
    if (kind == canonical) {
      return mask;
    }
  }

  return {};
}

std::optional<SimdShuffle::CanonicalShuffleSequence>
SimdShuffle::TryGetCanonicalDeinterleaveSequence(
    const SimdShuffle::CanonicalShuffle canonical) {
  using Canonical = CanonicalShuffle;
  constexpr Canonical kU = Canonical::kUnknown;
  constexpr Canonical kE8 = Canonical::kS8x16Even;
  constexpr Canonical kO8 = Canonical::kS8x16Odd;
  constexpr Canonical kE16 = Canonical::kS16x8Even;
  constexpr Canonical kO16 = Canonical::kS16x8Odd;
  switch (canonical) {
    case Canonical::kS8x8DeinterleaveEvenEven:
      return CanonicalShuffleSequence{{kE8, kE8, kU}, 2};
    case Canonical::kS8x8DeinterleaveOddEven:
      return CanonicalShuffleSequence{{kO8, kE8, kU}, 2};
    case Canonical::kS8x8DeinterleaveEvenOdd:
      return CanonicalShuffleSequence{{kE8, kO8, kU}, 2};
    case Canonical::kS8x8DeinterleaveOddOdd:
      return CanonicalShuffleSequence{{kO8, kO8, kU}, 2};
    case Canonical::kS16x4DeinterleaveEvenEven:
      return CanonicalShuffleSequence{{kE16, kE16, kU}, 2};
    case Canonical::kS16x4DeinterleaveOddEven:
      return CanonicalShuffleSequence{{kO16, kE16, kU}, 2};
    case Canonical::kS16x4DeinterleaveEvenOdd:
      return CanonicalShuffleSequence{{kE16, kO16, kU}, 2};
    case Canonical::kS16x4DeinterleaveOddOdd:
      return CanonicalShuffleSequence{{kO16, kO16, kU}, 2};
    case Canonical::kS8x4DeinterleaveEvenEvenEven:
      return CanonicalShuffleSequence{{kE8, kE8, kE8}, 3};
    case Canonical::kS8x4DeinterleaveOddEvenEven:
      return CanonicalShuffleSequence{{kO8, kE8, kE8}, 3};
    case Canonical::kS8x4DeinterleaveEvenOddEven:
      return CanonicalShuffleSequence{{kE8, kO8, kE8}, 3};
    case Canonical::kS8x4DeinterleaveOddOddEven:
      return CanonicalShuffleSequence{{kO8, kO8, kE8}, 3};
    case Canonical::kS8x4DeinterleaveEvenEvenOdd:
      return CanonicalShuffleSequence{{kE8, kE8, kO8}, 3};
    case Canonical::kS8x4DeinterleaveOddEvenOdd:
      return CanonicalShuffleSequence{{kO8, kE8, kO8}, 3};
    case Canonical::kS8x4DeinterleaveEvenOddOdd:
      return CanonicalShuffleSequence{{kE8, kO8, kO8}, 3};
    case Canonical::kS8x4DeinterleaveOddOddOdd:
      return CanonicalShuffleSequence{{kO8, kO8, kO8}, 3};
    default:
      return {};
  }
}

SimdShuffle::CanonicalShuffle SimdShuffle::TryMatchCanonical(
    const ShuffleArray<kSimd128Size>& shuffle, bool is_swizzle) {
  return TryMatchCanonicalImpl<kSimd128Size>(shuffle, is_swizzle);
}

SimdShuffle::CanonicalShuffle SimdShuffle::TryMatchCanonical(
    const ShuffleArray<kSimd128HalfSize>& shuffle, bool is_swizzle) {
  return TryMatchCanonicalImpl<kSimd128HalfSize>(shuffle, is_swizzle);
}

SimdShuffle::CanonicalShuffle SimdShuffle::TryMatchCanonical(
    const ShuffleArray<kSimd128QuarterSize>& shuffle, bool is_swizzle) {
  return TryMatchCanonicalImpl<kSimd128QuarterSize>(shuffle, is_swizzle);
}

bool SimdShuffle::TryMatchIdentity(const uint8_t* shuffle) {
  for (int i = 0; i < kSimd128Size; ++i) {
    if (shuffle[i] != i) return false;
  }
  return true;
}

bool SimdShuffle::TryMatch32x4Rotate(const uint8_t* shuffle,
                                     uint8_t* shuffle32x4, bool is_swizzle) {
  uint8_t offset;
  bool is_concat = TryMatchConcat(shuffle, &offset);
  DCHECK_NE(offset, 0);  // 0 is identity, it should not be matched.
  // Since we already have a concat shuffle, we know that the indices goes from:
  // [ offset, ..., 15, 0, ... ], it suffices to check that the offset points
  // to the low byte of a 32x4 element.
  if (!is_concat || !is_swizzle || offset % 4 != 0) {
    return false;
  }

  uint8_t offset_32 = offset / 4;
  for (int i = 0; i < 4; i++) {
    shuffle32x4[i] = (offset_32 + i) % 4;
  }
  return true;
}

bool SimdShuffle::TryMatch32x4Reverse(const uint8_t* shuffle32x4) {
  return shuffle32x4[0] == 3 && shuffle32x4[1] == 2 && shuffle32x4[2] == 1 &&
         shuffle32x4[3] == 0;
}

bool SimdShuffle::TryMatch32x4OneLaneSwizzle(const uint8_t* shuffle32x4,
                                             uint8_t* from_lane,
                                             uint8_t* to_lane) {
  constexpr uint32_t patterns[12]{
      0x03020000,  // 0 -> 1
      0x03000100,  // 0 -> 2
      0x00020100,  // 0 -> 3
      0x03020101,  // 1 -> 0
      0x03010100,  // 1 -> 2
      0x01020100,  // 1 -> 3
      0x03020102,  // 2 -> 0
      0x03020200,  // 2 -> 1
      0x02020100,  // 2 -> 3
      0x03020103,  // 3 -> 0
      0x03020300,  // 3 -> 1
      0x03030100   // 3 -> 2
  };

  unsigned pattern_idx = 0;
  uint32_t shuffle = base::ReadUnalignedValue<uint32_t>(shuffle32x4);
#ifdef V8_TARGET_BIG_ENDIAN
  shuffle = base::bits::ReverseBytes(shuffle);
#endif
  for (unsigned from = 0; from < 4; ++from) {
    for (unsigned to = 0; to < 4; ++to) {
      if (from == to) {
        continue;
      }
      if (shuffle == patterns[pattern_idx]) {
        *from_lane = from;
        *to_lane = to;
        return true;
      }
      ++pattern_idx;
    }
  }
  return false;
}

bool SimdShuffle::TryMatch64x2Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle64x2) {
  constexpr std::array<std::array<uint8_t, 8>, 4> element_patterns = {
      {{0, 1, 2, 3, 4, 5, 6, 7},
       {8, 9, 10, 11, 12, 13, 14, 15},
       {16, 17, 18, 19, 20, 21, 22, 23},
       {24, 25, 26, 27, 28, 29, 30, 31}}};

  for (unsigned i = 0; i < 2; ++i) {
    uint64_t element = base::ReadUnalignedValue<uint64_t>(&shuffle[i * 8]);
    for (unsigned j = 0; j < 4; ++j) {
      uint64_t pattern =
          base::ReadUnalignedValue<uint64_t>(element_patterns[j].data());
      if (pattern == element) {
        shuffle64x2[i] = j;
        break;
      }
      if (j == 3) {
        return false;
      }
    }
  }
  return true;
}

template <int kLanes, int kLaneBytes>
bool MatchHelper(const uint8_t* input, uint8_t* output) {
  for (int i = 0; i < kLanes; ++i) {
    if (input[i * kLaneBytes] % kLaneBytes != 0) return false;
    for (int j = 1; j < kLaneBytes; ++j) {
      if (input[i * kLaneBytes + j] - input[i * kLaneBytes + j - 1] != 1) {
        return false;
      }
    }
    output[i] = input[i * kLaneBytes] / kLaneBytes;
  }
  return true;
}

bool SimdShuffle::TryMatch64x1Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle64x1) {
  return MatchHelper<1, 8>(shuffle, shuffle64x1);
}

bool SimdShuffle::TryMatch32x1Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle32x1) {
  return MatchHelper<1, 4>(shuffle, shuffle32x1);
}

bool SimdShuffle::TryMatch32x2Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle32x2) {
  return MatchHelper<2, 4>(shuffle, shuffle32x2);
}

bool SimdShuffle::TryMatch32x4Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle32x4) {
  return MatchHelper<4, 4>(shuffle, shuffle32x4);
}

bool SimdShuffle::TryMatch32x8Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle32x8) {
  return MatchHelper<8, 4>(shuffle, shuffle32x8);
}

bool SimdShuffle::TryMatch16x1Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle16x1) {
  return MatchHelper<1, 2>(shuffle, shuffle16x1);
}

bool SimdShuffle::TryMatch16x2Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle16x2) {
  return MatchHelper<2, 2>(shuffle, shuffle16x2);
}

bool SimdShuffle::TryMatch16x4Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle16x4) {
  return MatchHelper<4, 2>(shuffle, shuffle16x4);
}

bool SimdShuffle::TryMatch16x8Shuffle(const uint8_t* shuffle,
                                      uint8_t* shuffle16x8) {
  return MatchHelper<8, 2>(shuffle, shuffle16x8);
}

bool SimdShuffle::TryMatchConcat(const uint8_t* shuffle, uint8_t* offset) {
  // Don't match the identity shuffle (e.g. [0 1 2 ... 15]).
  uint8_t start = shuffle[0];
  if (start == 0) return false;
  DCHECK_GT(kSimd128Size, start);  // The shuffle should be canonicalized.
  // A concatenation is a series of consecutive indices, with at most one jump
  // in the middle from the last lane to the first.
  for (int i = 1; i < kSimd128Size; ++i) {
    if ((shuffle[i]) != ((shuffle[i - 1] + 1))) {
      if (shuffle[i - 1] != 15) return false;
      if (shuffle[i] % kSimd128Size != 0) return false;
    }
  }
  *offset = start;
  return true;
}

bool SimdShuffle::TryMatchBlend(const uint8_t* shuffle) {
  for (int i = 0; i < 16; ++i) {
    if ((shuffle[i] & 0xF) != i) return false;
  }
  return true;
}

bool SimdShuffle::TryMatchByteToDwordZeroExtend(const uint8_t* shuffle) {
  for (int i = 0; i < 16; ++i) {
    if ((i % 4 != 0) && (shuffle[i] < 16)) return false;
    if ((i % 4 == 0) &&
        (shuffle[i] > 15 || (shuffle[i] != shuffle[0] + i / 4))) {
      return false;
    }
  }
  return true;
}

namespace {
// Try to match the first step in a 32x4 pairwise shuffle.
bool TryMatch32x4Pairwise(const uint8_t* shuffle) {
  // Pattern to select 32-bit element 1.
  constexpr uint8_t low_pattern_arr[4] = {4, 5, 6, 7};
  // And we'll check that element 1 is shuffled into element 0.
  uint32_t low_shuffle = base::ReadUnalignedValue<uint32_t>(shuffle);
  // Pattern to select 32-bit element 3.
  constexpr uint8_t high_pattern_arr[4] = {12, 13, 14, 15};
  // And we'll check that element 3 is shuffled into element 2.
  uint32_t high_shuffle = base::ReadUnalignedValue<uint32_t>(&shuffle[8]);
  uint32_t low_pattern = base::ReadUnalignedValue<uint32_t>(low_pattern_arr);
  uint32_t high_pattern = base::ReadUnalignedValue<uint32_t>(high_pattern_arr);
  return low_shuffle == low_pattern && high_shuffle == high_pattern;
}

// Try to match the final step in a 32x4, now 32x2, pairwise shuffle.
bool TryMatch32x2Pairwise(const uint8_t* shuffle) {
  // Pattern to select 32-bit element 2.
  constexpr uint8_t pattern_arr[4] = {8, 9, 10, 11};
  // And we'll check that element 2 is shuffled to element 0.
  uint32_t low_shuffle = base::ReadUnalignedValue<uint32_t>(shuffle);
  uint32_t pattern = base::ReadUnalignedValue<uint32_t>(pattern_arr);
  return low_shuffle == pattern;
}

// Try to match the first step in a upper-to-lower half shuffle.
bool TryMatchUpperToLowerFirst(const uint8_t* shuffle) {
  // There's 16 'active' bytes, so the pattern to select the upper half starts
  // at byte 8.
  constexpr uint8_t low_pattern_arr[8] = {8, 9, 10, 11, 12, 13, 14, 15};
  // And we'll check that the top half is shuffled into the lower.
  uint64_t low_shuffle = base::ReadUnalignedValue<uint64_t>(shuffle);
  uint64_t low_pattern = base::ReadUnalignedValue<uint64_t>(low_pattern_arr);
  return low_shuffle == low_pattern;
}

// Try to match the second step in a upper-to-lower half shuffle.
bool TryMatchUpperToLowerSecond(const uint8_t* shuffle) {
  // There's 8 'active' bytes, so the pattern to select the upper half starts
  // at byte 4.
  constexpr uint8_t low_pattern_arr[4] = {4, 5, 6, 7};
  // And we'll check that the top half is shuffled into the lower.
  uint32_t low_shuffle = base::ReadUnalignedValue<uint32_t>(shuffle);
  uint32_t low_pattern = base::ReadUnalignedValue<uint32_t>(low_pattern_arr);
  return low_shuffle == low_pattern;
}

// Try to match the third step in a upper-to-lower half shuffle.
bool TryMatchUpperToLowerThird(const uint8_t* shuffle) {
  // The vector now has 4 'active' bytes, select the top two.
  constexpr uint8_t low_pattern_arr[2] = {2, 3};
  // And check they're shuffled to the lower half.
  uint16_t low_shuffle = base::ReadUnalignedValue<uint16_t>(shuffle);
  uint16_t low_pattern = base::ReadUnalignedValue<uint16_t>(low_pattern_arr);
  return low_shuffle == low_pattern;
}

// Try to match the fourth step in a upper-to-lower half shuffle.
bool TryMatchUpperToLowerFourth(const uint8_t* shuffle) {
  return shuffle[0] == 1;
}
}  // end namespace

bool SimdShuffle::TryMatch8x16UpperToLowerReduce(const uint8_t* shuffle1,
                                                 const uint8_t* shuffle2,
                                                 const uint8_t* shuffle3,
                                                 const uint8_t* shuffle4) {
  return TryMatchUpperToLowerFirst(shuffle1) &&
         TryMatchUpperToLowerSecond(shuffle2) &&
         TryMatchUpperToLowerThird(shuffle3) &&
         TryMatchUpperToLowerFourth(shuffle4);
}

bool SimdShuffle::TryMatch16x8UpperToLowerReduce(const uint8_t* shuffle1,
                                                 const uint8_t* shuffle2,
                                                 const uint8_t* shuffle3) {
  return TryMatchUpperToLowerFirst(shuffle1) &&
         TryMatchUpperToLowerSecond(shuffle2) &&
         TryMatchUpperToLowerThird(shuffle3);
}

bool SimdShuffle::TryMatch32x4UpperToLowerReduce(const uint8_t* shuffle1,
                                                 const uint8_t* shuffle2) {
  return TryMatchUpperToLowerFirst(shuffle1) &&
         TryMatchUpperToLowerSecond(shuffle2);
}

bool SimdShuffle::TryMatch32x4PairwiseReduce(const uint8_t* shuffle1,
                                             const uint8_t* shuffle2) {
  return TryMatch32x4Pairwise(shuffle1) && TryMatch32x2Pairwise(shuffle2);
}

bool SimdShuffle::TryMatch64x2Reduce(const uint8_t* shuffle64x2) {
  return shuffle64x2[0] == 1;
}

uint8_t SimdShuffle::PackShuffle4(uint8_t* shuffle) {
  return (shuffle[0] & 3) | ((shuffle[1] & 3) << 2) | ((shuffle[2] & 3) << 4) |
         ((shuffle[3] & 3) << 6);
}

uint8_t SimdShuffle::PackBlend8(const uint8_t* shuffle16x8) {
  int8_t result = 0;
  for (int i = 0; i < 8; ++i) {
    result |= (shuffle16x8[i] >= 8 ? 1 : 0) << i;
  }
  return result;
}

uint8_t SimdShuffle::PackBlend4(const uint8_t* shuffle32x4) {
  int8_t result = 0;
  for (int i = 0; i < 4; ++i) {
    result |= (shuffle32x4[i] >= 4 ? 0x3 : 0) << (i * 2);
  }
  return result;
}

int32_t SimdShuffle::Pack4Lanes(const uint8_t* shuffle) {
  int32_t result = 0;
  for (int i = 3; i >= 0; --i) {
    result <<= 8;
    result |= shuffle[i];
  }
  return result;
}

void SimdShuffle::Pack16Lanes(uint32_t* dst, const uint8_t* shuffle) {
  for (int i = 0; i < 4; i++) {
    dst[i] = SimdShuffle::Pack4Lanes(shuffle + (i * 4));
  }
}

#ifdef V8_TARGET_ARCH_X64
// static
bool SimdShuffle::TryMatchVpshufd(const uint8_t* shuffle32x8,
                                  uint8_t* control) {
  *control = 0;
  for (int i = 0; i < 4; ++i) {
    uint8_t mask;
    if (shuffle32x8[i] < 4 && shuffle32x8[i + 4] - shuffle32x8[i] == 4) {
      mask = shuffle32x8[i];
      *control |= mask << (2 * i);
      continue;
    }
    return false;
  }
  return true;
}

// static
bool SimdShuffle::TryMatchShufps256(const uint8_t* shuffle32x8,
                                    uint8_t* control) {
  *control = 0;
  for (int i = 0; i < 4; ++i) {
    // low 128-bits and high 128-bits should have the same shuffle order.
    if (shuffle32x8[i + 4] - shuffle32x8[i] == 4) {
      // [63:0]   bits select from SRC1,
      // [127:64] bits select from SRC2
      if ((i < 2 && shuffle32x8[i] < 4) ||
          (i >= 2 && shuffle32x8[i] >= 8 && shuffle32x8[i] < 12)) {
        *control |= (shuffle32x8[i] % 4) << (2 * i);
        continue;
      }
      return false;
    }
    return false;
  }
  return true;
}
#endif  // V8_TARGET_ARCH_X64

bool SimdSwizzle::AllInRangeOrTopBitSet(
    std::array<uint8_t, kSimd128Size> shuffle) {
  return std::all_of(shuffle.begin(), shuffle.end(),
                     [](auto i) { return (i < kSimd128Size) || (i & 0x80); });
}

}  // namespace compiler
}  // namespace internal
}  // namespace v8
