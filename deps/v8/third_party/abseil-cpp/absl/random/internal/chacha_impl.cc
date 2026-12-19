// Copyright 2026 The Abseil Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/random/internal/chacha_impl.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/cpu_detect.h"
#include "absl/base/internal/endian.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/optimization.h"
#include "absl/numeric/bits.h"
#include "absl/types/span.h"

// Architecture-specific SIMD backends selected via
// absl::base_internal::GetCpuFeatures():
//   * x86: SSSE3 (4 lanes), AVX2 (8 lanes), and on x86-64 AVX-512F (16 lanes),
//     compiled with function-level target attributes on GCC/Clang/clang-cl.
//   * Little-endian AArch64: hybrid 3xNEON + 1xIALU (4 blocks, Clang/GCC/MSVC)
//     and, when supported at run time, SVE2 XAR (4 or 8 lanes, Clang/GCC).
//   * Little-endian 32-bit ARM: 4-lane NEON (ARMv7/ARMv8 AArch32).
//   * PowerPC (little- and big-endian): 4-lane VSX/AltiVec using vrlw rotates.
//   * All targets: portable endian-independent scalar fallback.
#if !defined(__CUDA_ARCH__)
#if defined(ABSL_INTERNAL_CPU_DETECT_X86) && \
    (defined(__GNUC__) || defined(__clang__))
#define ABSL_RANDOM_INTERNAL_CHACHA_X86 1
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3 1
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2 1
#if defined(__SSSE3__)
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3
#else
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3 \
  __attribute__((target("ssse3")))
#endif
#if defined(__AVX2__)
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2
#else
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2 __attribute__((target("avx2")))
#endif
#if defined(__x86_64__)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512 1
#if defined(__AVX512F__)
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512
#else
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512 \
  __attribute__((target("avx512f")))
#endif
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_X86) && defined(_MSC_VER)
#define ABSL_RANDOM_INTERNAL_CHACHA_X86 1
#if defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3
#endif
#if defined(__AVX2__)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2
#endif
#if defined(_M_X64) && defined(__AVX512F__)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM) &&                                \
    defined(ABSL_IS_LITTLE_ENDIAN) &&                                         \
    (((defined(__aarch64__) || defined(__arm64__)) && defined(__ARM_NEON)) || \
     (defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)))
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON 1
#if defined(__ARM_FEATURE_SVE2)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2
#elif (defined(__linux__) || defined(__ANDROID__) || defined(__Fuchsia__)) && \
    defined(__clang__) && __clang_major__ >= 16
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 __attribute__((target("+sve2")))
#elif (defined(__linux__) || defined(__ANDROID__)) && !defined(__clang__) && \
    defined(__GNUC__) && __GNUC__ >= 10
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2 1
#define ABSL_RANDOM_INTERNAL_CHACHA_GCC_SVE2_PRAGMA 1
#define ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 __attribute__((target("+sve2")))
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM) && \
    defined(ABSL_IS_LITTLE_ENDIAN) && defined(__arm__) && defined(__ARM_NEON)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON32 1
#elif defined(ABSL_INTERNAL_CPU_DETECT_PPC) &&                           \
    (defined(__GNUC__) || defined(__clang__)) && defined(__ALTIVEC__) && \
    defined(__VSX__)
#define ABSL_RANDOM_INTERNAL_CHACHA_HAVE_PPC_VSX 1
#endif
#endif  // !defined(__CUDA_ARCH__)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_X86)
#include <immintrin.h>
#if defined(__clang__) && defined(_MSC_VER)
// Clang < 19 skips sub-arch headers in <immintrin.h> when _MSC_VER is defined
// unless enabled globally; include them in dependency order for per-function
// target attributes.
// clang-format off
#include <emmintrin.h>
#include <tmmintrin.h>
#include <avxintrin.h>
#include <avx2intrin.h>
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512)
#include <avx512fintrin.h>
#endif
// clang-format on
#endif
#elif defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON) || \
    defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON32)
#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <arm64_neon.h>
#else
#include <arm_neon.h>
#endif
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2)
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_GCC_SVE2_PRAGMA)
#pragma GCC push_options
#pragma GCC target("+sve2")
#include <arm_sve.h>
#pragma GCC pop_options
#else
#include <arm_sve.h>
#endif
#endif
#elif defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_PPC_VSX)
#include <altivec.h>
#undef vector
#undef pixel
#undef bool
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace random_internal {
namespace chacha_internal {
namespace {

// "expand 32-byte k" as little-endian 32-bit words.
constexpr uint32_t kSigma[4] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void LoadKeyFromBlock(
    const unsigned char* block, uint32_t (&key)[kKeyWords]) {
  for (size_t i = 0; i < kKeyWords; ++i) {
    key[i] = absl::little_endian::Load32(block + 4 * i);
  }
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void ScalarQuarterRound(uint32_t& a,
                                                            uint32_t& b,
                                                            uint32_t& c,
                                                            uint32_t& d) {
  a += b;
  d = absl::rotl(d ^ a, 16);
  c += d;
  b = absl::rotl(b ^ c, 12);
  a += b;
  d = absl::rotl(d ^ a, 8);
  c += d;
  b = absl::rotl(b ^ c, 7);
}

// Portable reference implementation of GenerateBlocks().
void GenerateBlocksScalar(const uint32_t (&key)[kKeyWords],
                          const uint32_t (&nonce)[kNonceWords],
                          uint64_t counter, size_t rounds, size_t num_blocks,
                          unsigned char* out) {
  if (num_blocks == 0 || rounds < 2 || (rounds & 1) != 0) return;
  const uint32_t k0 = key[0], k1 = key[1], k2 = key[2], k3 = key[3];
  const uint32_t k4 = key[4], k5 = key[5], k6 = key[6], k7 = key[7];
  const uint32_t n0 = nonce[0], n1 = nonce[1];
  for (; num_blocks > 0; --num_blocks, ++counter, out += kBlockBytes) {
    const uint32_t c0 = static_cast<uint32_t>(counter);
    const uint32_t c1 = static_cast<uint32_t>(counter >> 32);
    uint32_t x0 = kSigma[0], x1 = kSigma[1], x2 = kSigma[2], x3 = kSigma[3];
    uint32_t x4 = k0, x5 = k1, x6 = k2, x7 = k3;
    uint32_t x8 = k4, x9 = k5, x10 = k6, x11 = k7;
    uint32_t x12 = c0, x13 = c1, x14 = n0, x15 = n1;
    for (size_t i = 0; i < rounds; i += 2) {
      ScalarQuarterRound(x0, x4, x8, x12);
      ScalarQuarterRound(x1, x5, x9, x13);
      ScalarQuarterRound(x2, x6, x10, x14);
      ScalarQuarterRound(x3, x7, x11, x15);
      ScalarQuarterRound(x0, x5, x10, x15);
      ScalarQuarterRound(x1, x6, x11, x12);
      ScalarQuarterRound(x2, x7, x8, x13);
      ScalarQuarterRound(x3, x4, x9, x14);
    }
    absl::little_endian::Store32(out + 0, x0 + kSigma[0]);
    absl::little_endian::Store32(out + 4, x1 + kSigma[1]);
    absl::little_endian::Store32(out + 8, x2 + kSigma[2]);
    absl::little_endian::Store32(out + 12, x3 + kSigma[3]);
    absl::little_endian::Store32(out + 16, x4 + k0);
    absl::little_endian::Store32(out + 20, x5 + k1);
    absl::little_endian::Store32(out + 24, x6 + k2);
    absl::little_endian::Store32(out + 28, x7 + k3);
    absl::little_endian::Store32(out + 32, x8 + k4);
    absl::little_endian::Store32(out + 36, x9 + k5);
    absl::little_endian::Store32(out + 40, x10 + k6);
    absl::little_endian::Store32(out + 44, x11 + k7);
    absl::little_endian::Store32(out + 48, x12 + c0);
    absl::little_endian::Store32(out + 52, x13 + c1);
    absl::little_endian::Store32(out + 56, x14 + n0);
    absl::little_endian::Store32(out + 60, x15 + n1);
  }
}

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_X86)
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3)
// Byte-shuffle masks implementing 32-bit left rotations by 16 and by 8 within
// each 128-bit lane via PSHUFB.
alignas(32) constexpr uint8_t kRot16Mask[32] = {
    2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
    2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13};
alignas(32) constexpr uint8_t kRot8Mask[32] = {
    3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14,
    3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14};
alignas(64) constexpr int32_t kLaneOffsets[16] = {0, 1, 2,  3,  4,  5,  6,  7,
                                                  8, 9, 10, 11, 12, 13, 14, 15};
#endif

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2)
alignas(32) constexpr uint32_t kSigmaAvx2[4][8] = {
    {kSigma[0], kSigma[0], kSigma[0], kSigma[0], kSigma[0], kSigma[0],
     kSigma[0], kSigma[0]},
    {kSigma[1], kSigma[1], kSigma[1], kSigma[1], kSigma[1], kSigma[1],
     kSigma[1], kSigma[1]},
    {kSigma[2], kSigma[2], kSigma[2], kSigma[2], kSigma[2], kSigma[2],
     kSigma[2], kSigma[2]},
    {kSigma[3], kSigma[3], kSigma[3], kSigma[3], kSigma[3], kSigma[3],
     kSigma[3], kSigma[3]},
};
#endif

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_X86)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3)

// Loads a 16-byte PSHUFB rotation mask. On Clang, hides the constant behind a
// volatile pointer so LLVM keeps `_mm_shuffle_epi8` as a single `pshufb`
// instead of lowering rot16 to `pshuflw` + `pshufhw` and distributing rot8
// across `pxor` (which doubles shuffle uops per double-round). On GCC, direct
// constexpr loads let GCC fold RIP-relative memory operands into `pshufb`
// without tying up two XMM registers.
ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3 inline __m128i LoadShuffleMask128(
    const uint8_t (&mask)[32]) {
#if defined(__clang__)
  const void* volatile ptr = mask;
  return _mm_load_si128(static_cast<const __m128i*>(ptr));
#else
  return _mm_load_si128(reinterpret_cast<const __m128i*>(mask));
#endif
}

ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3 inline void QuarterRoundSsse3(
    __m128i& a, __m128i& b, __m128i& c, __m128i& d, __m128i r16, __m128i r8) {
  a = _mm_add_epi32(a, b);
  d = _mm_shuffle_epi8(_mm_xor_si128(d, a), r16);
  c = _mm_add_epi32(c, d);
  b = _mm_xor_si128(b, c);
  b = _mm_xor_si128(_mm_slli_epi32(b, 12), _mm_srli_epi32(b, 20));
  a = _mm_add_epi32(a, b);
  d = _mm_shuffle_epi8(_mm_xor_si128(d, a), r8);
  c = _mm_add_epi32(c, d);
  b = _mm_xor_si128(b, c);
  b = _mm_xor_si128(_mm_slli_epi32(b, 7), _mm_srli_epi32(b, 25));
}

ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3 inline void StoreTransposed4Ssse3(
    __m128i a, __m128i b, __m128i c, __m128i d, unsigned char* out) {
  const __m128i ab0 = _mm_unpacklo_epi32(a, b);
  const __m128i ab1 = _mm_unpackhi_epi32(a, b);
  const __m128i cd0 = _mm_unpacklo_epi32(c, d);
  const __m128i cd1 = _mm_unpackhi_epi32(c, d);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 0 * kBlockBytes),
                   _mm_unpacklo_epi64(ab0, cd0));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 1 * kBlockBytes),
                   _mm_unpackhi_epi64(ab0, cd0));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 2 * kBlockBytes),
                   _mm_unpacklo_epi64(ab1, cd1));
  _mm_storeu_si128(reinterpret_cast<__m128i*>(out + 3 * kBlockBytes),
                   _mm_unpackhi_epi64(ab1, cd1));
}

ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SSSE3 void GenerateBlocksSsse3(
    const uint32_t (&key)[kKeyWords], const uint32_t (&nonce)[kNonceWords],
    uint64_t counter, size_t rounds, size_t num_blocks, unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 4) {
    // Keep a 40-byte alias-safe scalar copy instead of a 256-byte vector array
    // so WipeBytes scrubs only 40 bytes on exit.
    alignas(16) uint32_t k[kKeyWords];
    uint32_t n[kNonceWords];
    std::memcpy(k, key, sizeof(k));
    std::memcpy(n, nonce, sizeof(n));
    const __m128i offsets =
        _mm_load_si128(reinterpret_cast<const __m128i*>(kLaneOffsets));
    const __m128i r16 = LoadShuffleMask128(kRot16Mask);
    const __m128i r8 = LoadShuffleMask128(kRot8Mask);

    do {
      __m128i c0, c1;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - 3)) {
        c0 = _mm_add_epi32(_mm_set1_epi32(static_cast<int>(lo)), offsets);
        c1 = _mm_set1_epi32(static_cast<int>(counter >> 32));
      } else {
        alignas(16) uint32_t lo_arr[4], hi_arr[4];
        for (size_t i = 0; i < 4; ++i) {
          const uint64_t b = counter + i;
          lo_arr[i] = static_cast<uint32_t>(b);
          hi_arr[i] = static_cast<uint32_t>(b >> 32);
        }
        c0 = _mm_load_si128(reinterpret_cast<const __m128i*>(lo_arr));
        c1 = _mm_load_si128(reinterpret_cast<const __m128i*>(hi_arr));
      }

      __m128i x0 = _mm_set1_epi32(static_cast<int>(kSigma[0]));
      __m128i x1 = _mm_set1_epi32(static_cast<int>(kSigma[1]));
      __m128i x2 = _mm_set1_epi32(static_cast<int>(kSigma[2]));
      __m128i x3 = _mm_set1_epi32(static_cast<int>(kSigma[3]));
      __m128i x4 = _mm_set1_epi32(static_cast<int>(k[0]));
      __m128i x5 = _mm_set1_epi32(static_cast<int>(k[1]));
      __m128i x6 = _mm_set1_epi32(static_cast<int>(k[2]));
      __m128i x7 = _mm_set1_epi32(static_cast<int>(k[3]));
      __m128i x8 = _mm_set1_epi32(static_cast<int>(k[4]));
      __m128i x9 = _mm_set1_epi32(static_cast<int>(k[5]));
      __m128i x10 = _mm_set1_epi32(static_cast<int>(k[6]));
      __m128i x11 = _mm_set1_epi32(static_cast<int>(k[7]));
      __m128i x12 = c0, x13 = c1;
      __m128i x14 = _mm_set1_epi32(static_cast<int>(n[0]));
      __m128i x15 = _mm_set1_epi32(static_cast<int>(n[1]));

      for (size_t i = 0; i < rounds; i += 2) {
        QuarterRoundSsse3(x0, x4, x8, x12, r16, r8);
        QuarterRoundSsse3(x1, x5, x9, x13, r16, r8);
        QuarterRoundSsse3(x2, x6, x10, x14, r16, r8);
        QuarterRoundSsse3(x3, x7, x11, x15, r16, r8);
        QuarterRoundSsse3(x0, x5, x10, x15, r16, r8);
        QuarterRoundSsse3(x1, x6, x11, x12, r16, r8);
        QuarterRoundSsse3(x2, x7, x8, x13, r16, r8);
        QuarterRoundSsse3(x3, x4, x9, x14, r16, r8);
      }

      StoreTransposed4Ssse3(
          _mm_add_epi32(x0, _mm_set1_epi32(static_cast<int>(kSigma[0]))),
          _mm_add_epi32(x1, _mm_set1_epi32(static_cast<int>(kSigma[1]))),
          _mm_add_epi32(x2, _mm_set1_epi32(static_cast<int>(kSigma[2]))),
          _mm_add_epi32(x3, _mm_set1_epi32(static_cast<int>(kSigma[3]))),
          out + 0);
      StoreTransposed4Ssse3(
          _mm_add_epi32(x4, _mm_set1_epi32(static_cast<int>(k[0]))),
          _mm_add_epi32(x5, _mm_set1_epi32(static_cast<int>(k[1]))),
          _mm_add_epi32(x6, _mm_set1_epi32(static_cast<int>(k[2]))),
          _mm_add_epi32(x7, _mm_set1_epi32(static_cast<int>(k[3]))), out + 16);
      StoreTransposed4Ssse3(
          _mm_add_epi32(x8, _mm_set1_epi32(static_cast<int>(k[4]))),
          _mm_add_epi32(x9, _mm_set1_epi32(static_cast<int>(k[5]))),
          _mm_add_epi32(x10, _mm_set1_epi32(static_cast<int>(k[6]))),
          _mm_add_epi32(x11, _mm_set1_epi32(static_cast<int>(k[7]))), out + 32);
      StoreTransposed4Ssse3(
          _mm_add_epi32(x12, c0), _mm_add_epi32(x13, c1),
          _mm_add_epi32(x14, _mm_set1_epi32(static_cast<int>(n[0]))),
          _mm_add_epi32(x15, _mm_set1_epi32(static_cast<int>(n[1]))), out + 48);

      counter += 4;
      out += 4 * kBlockBytes;
      num_blocks -= 4;
    } while (num_blocks >= 4);
    WipeBytes(k, sizeof(k));
    WipeBytes(n, sizeof(n));
  }
  if (num_blocks > 0) {
    GenerateBlocksScalar(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2)

// Loads a 32-byte VPSHUFB rotation mask. On Clang, hides the constant behind a
// volatile pointer so LLVM keeps `_mm256_shuffle_epi8` as a single `vpshufb`
// instead of lowering rot16 to `vpshuflw` + `vpshufhw` and distributing rot8
// across `vpxor` (which doubles shuffle uops from 16 to 32 per double-round).
// On GCC, direct constexpr loads let GCC fold RIP-relative memory operands into
// `vpshufb` without tying up two YMM registers.
ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2 inline __m256i LoadShuffleMask256(
    const uint8_t (&mask)[32]) {
#if defined(__clang__)
  const void* volatile ptr = mask;
  return _mm256_load_si256(static_cast<const __m256i*>(ptr));
#else
  return _mm256_load_si256(reinterpret_cast<const __m256i*>(mask));
#endif
}

ABSL_ATTRIBUTE_ALWAYS_INLINE ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2 inline void
QuarterRoundAvx2(__m256i& a, __m256i& b, __m256i& c, __m256i& d, __m256i r16,
                 __m256i r8) {
  a = _mm256_add_epi32(a, b);
  d = _mm256_shuffle_epi8(_mm256_xor_si256(d, a), r16);
  c = _mm256_add_epi32(c, d);
  b = _mm256_xor_si256(b, c);
  b = _mm256_xor_si256(_mm256_slli_epi32(b, 12), _mm256_srli_epi32(b, 20));
  a = _mm256_add_epi32(a, b);
  d = _mm256_shuffle_epi8(_mm256_xor_si256(d, a), r8);
  c = _mm256_add_epi32(c, d);
  b = _mm256_xor_si256(b, c);
  b = _mm256_xor_si256(_mm256_slli_epi32(b, 7), _mm256_srli_epi32(b, 25));
}

// Transposes an 8-word half (two consecutive 4-word groups) of 8 blocks and
// stores 32 contiguous bytes into each block. Processing two groups at a time
// keeps the transpose within 10 live YMM registers.
ABSL_ATTRIBUTE_ALWAYS_INLINE ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2 inline void
StoreHalfTransposed8Avx2(__m256i a0, __m256i b0, __m256i c0, __m256i d0,
                         __m256i a1, __m256i b1, __m256i c1, __m256i d1,
                         unsigned char* out) {
  const __m256i ab0_lo = _mm256_unpacklo_epi32(a0, b0);
  const __m256i ab0_hi = _mm256_unpackhi_epi32(a0, b0);
  const __m256i cd0_lo = _mm256_unpacklo_epi32(c0, d0);
  const __m256i cd0_hi = _mm256_unpackhi_epi32(c0, d0);
  const __m256i u0 = _mm256_unpacklo_epi64(ab0_lo, cd0_lo);
  const __m256i u1 = _mm256_unpackhi_epi64(ab0_lo, cd0_lo);
  const __m256i u2 = _mm256_unpacklo_epi64(ab0_hi, cd0_hi);
  const __m256i u3 = _mm256_unpackhi_epi64(ab0_hi, cd0_hi);

  const __m256i ab1_lo = _mm256_unpacklo_epi32(a1, b1);
  const __m256i ab1_hi = _mm256_unpackhi_epi32(a1, b1);
  const __m256i cd1_lo = _mm256_unpacklo_epi32(c1, d1);
  const __m256i cd1_hi = _mm256_unpackhi_epi32(c1, d1);
  const __m256i v0 = _mm256_unpacklo_epi64(ab1_lo, cd1_lo);
  const __m256i v1 = _mm256_unpackhi_epi64(ab1_lo, cd1_lo);
  const __m256i v2 = _mm256_unpacklo_epi64(ab1_hi, cd1_hi);
  const __m256i v3 = _mm256_unpackhi_epi64(ab1_hi, cd1_hi);

  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 0 * kBlockBytes),
                      _mm256_permute2x128_si256(u0, v0, 0x20));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 1 * kBlockBytes),
                      _mm256_permute2x128_si256(u1, v1, 0x20));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 2 * kBlockBytes),
                      _mm256_permute2x128_si256(u2, v2, 0x20));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 3 * kBlockBytes),
                      _mm256_permute2x128_si256(u3, v3, 0x20));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 4 * kBlockBytes),
                      _mm256_permute2x128_si256(u0, v0, 0x31));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 5 * kBlockBytes),
                      _mm256_permute2x128_si256(u1, v1, 0x31));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 6 * kBlockBytes),
                      _mm256_permute2x128_si256(u2, v2, 0x31));
  _mm256_storeu_si256(reinterpret_cast<__m256i*>(out + 7 * kBlockBytes),
                      _mm256_permute2x128_si256(u3, v3, 0x31));
}

ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX2 void GenerateBlocksAvx2(
    const uint32_t (&key)[kKeyWords], const uint32_t (&nonce)[kNonceWords],
    uint64_t counter, size_t rounds, size_t num_blocks, unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 8) {
    // Keep a 40-byte alias-safe scalar copy instead of staging 12 broadcast YMM
    // vectors + 8 output vectors on the stack (avoiding 640 B of stack writes
    // and WipeBytes). `alignas(32)` on `k` is load-bearing: it forces Clang to
    // realign %rsp to 32 bytes so compiler YMM spill slots use aligned
    // `vmovdqa` instead of unaligned `vmovdqu` that split 64-byte cache lines
    // under ASLR.
    alignas(32) uint32_t k[kKeyWords];
    uint32_t n[kNonceWords];
    std::memcpy(k, key, sizeof(k));
    std::memcpy(n, nonce, sizeof(n));
    const __m256i offsets =
        _mm256_load_si256(reinterpret_cast<const __m256i*>(kLaneOffsets));
    const __m256i r16 = LoadShuffleMask256(kRot16Mask);
    const __m256i r8 = LoadShuffleMask256(kRot8Mask);

    do {
      __m256i c0, c1;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - 7)) {
        c0 = _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(lo)), offsets);
        c1 = _mm256_set1_epi32(static_cast<int>(counter >> 32));
      } else {
        alignas(32) uint32_t lo_arr[8], hi_arr[8];
        for (size_t i = 0; i < 8; ++i) {
          const uint64_t b = counter + i;
          lo_arr[i] = static_cast<uint32_t>(b);
          hi_arr[i] = static_cast<uint32_t>(b >> 32);
        }
        c0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(lo_arr));
        c1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(hi_arr));
      }

      __m256i x0 =
          _mm256_load_si256(reinterpret_cast<const __m256i*>(kSigmaAvx2[0]));
      __m256i x1 =
          _mm256_load_si256(reinterpret_cast<const __m256i*>(kSigmaAvx2[1]));
      __m256i x2 =
          _mm256_load_si256(reinterpret_cast<const __m256i*>(kSigmaAvx2[2]));
      __m256i x3 =
          _mm256_load_si256(reinterpret_cast<const __m256i*>(kSigmaAvx2[3]));
      __m256i x4 = _mm256_set1_epi32(static_cast<int>(k[0]));
      __m256i x5 = _mm256_set1_epi32(static_cast<int>(k[1]));
      __m256i x6 = _mm256_set1_epi32(static_cast<int>(k[2]));
      __m256i x7 = _mm256_set1_epi32(static_cast<int>(k[3]));
      __m256i x8 = _mm256_set1_epi32(static_cast<int>(k[4]));
      __m256i x9 = _mm256_set1_epi32(static_cast<int>(k[5]));
      __m256i x10 = _mm256_set1_epi32(static_cast<int>(k[6]));
      __m256i x11 = _mm256_set1_epi32(static_cast<int>(k[7]));
      __m256i x12 = c0, x13 = c1;
      __m256i x14 = _mm256_set1_epi32(static_cast<int>(n[0]));
      __m256i x15 = _mm256_set1_epi32(static_cast<int>(n[1]));

      // With opaque shuffle masks and 32-byte-aligned spills, sequential C++
      // quarter-rounds match hand-scheduled AVX2 inline asm on Clang/GCC while
      // staying portable (`-masm=intel`, MSVC, sanitizers, and coverage).
      // Interleaving pairs of independent quarter-rounds step-by-step (4 paired
      // calls per double-round) is another portable option that can cut spills
      // by ~3-4% on newer LLVM versions (e.g., Clang 22), though it adds spill
      // stores (~2-3% slower) on current toolchains.
      for (size_t i = 0; i < rounds; i += 2) {
        QuarterRoundAvx2(x0, x4, x8, x12, r16, r8);
        QuarterRoundAvx2(x1, x5, x9, x13, r16, r8);
        QuarterRoundAvx2(x2, x6, x10, x14, r16, r8);
        QuarterRoundAvx2(x3, x7, x11, x15, r16, r8);
        QuarterRoundAvx2(x0, x5, x10, x15, r16, r8);
        QuarterRoundAvx2(x1, x6, x11, x12, r16, r8);
        QuarterRoundAvx2(x2, x7, x8, x13, r16, r8);
        QuarterRoundAvx2(x3, x4, x9, x14, r16, r8);
      }

      StoreHalfTransposed8Avx2(
          _mm256_add_epi32(
              x0, _mm256_load_si256(
                      reinterpret_cast<const __m256i*>(kSigmaAvx2[0]))),
          _mm256_add_epi32(
              x1, _mm256_load_si256(
                      reinterpret_cast<const __m256i*>(kSigmaAvx2[1]))),
          _mm256_add_epi32(
              x2, _mm256_load_si256(
                      reinterpret_cast<const __m256i*>(kSigmaAvx2[2]))),
          _mm256_add_epi32(
              x3, _mm256_load_si256(
                      reinterpret_cast<const __m256i*>(kSigmaAvx2[3]))),
          _mm256_add_epi32(x4, _mm256_set1_epi32(static_cast<int>(k[0]))),
          _mm256_add_epi32(x5, _mm256_set1_epi32(static_cast<int>(k[1]))),
          _mm256_add_epi32(x6, _mm256_set1_epi32(static_cast<int>(k[2]))),
          _mm256_add_epi32(x7, _mm256_set1_epi32(static_cast<int>(k[3]))),
          out + 0);
      StoreHalfTransposed8Avx2(
          _mm256_add_epi32(x8, _mm256_set1_epi32(static_cast<int>(k[4]))),
          _mm256_add_epi32(x9, _mm256_set1_epi32(static_cast<int>(k[5]))),
          _mm256_add_epi32(x10, _mm256_set1_epi32(static_cast<int>(k[6]))),
          _mm256_add_epi32(x11, _mm256_set1_epi32(static_cast<int>(k[7]))),
          _mm256_add_epi32(x12, c0), _mm256_add_epi32(x13, c1),
          _mm256_add_epi32(x14, _mm256_set1_epi32(static_cast<int>(n[0]))),
          _mm256_add_epi32(x15, _mm256_set1_epi32(static_cast<int>(n[1]))),
          out + 32);

      counter += 8;
      out += 8 * kBlockBytes;
      num_blocks -= 8;
    } while (num_blocks >= 8);
    WipeBytes(k, sizeof(k));
    WipeBytes(n, sizeof(n));
  }
  if (num_blocks > 0) {
    GenerateBlocksSsse3(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512)

// AVX-512F provides native 32-bit vector rotate (VPROLD) and 32 ZMM registers:
// all 16 state vectors and all 16 initial-state vectors live in registers with
// zero spills and only 96 instructions per double-round for 16 blocks (1 KiB).
ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512 inline void QuarterRoundAvx512(
    __m512i& a, __m512i& b, __m512i& c, __m512i& d) {
  a = _mm512_add_epi32(a, b);
  d = _mm512_rol_epi32(_mm512_xor_si512(d, a), 16);
  c = _mm512_add_epi32(c, d);
  b = _mm512_rol_epi32(_mm512_xor_si512(b, c), 12);
  a = _mm512_add_epi32(a, b);
  d = _mm512_rol_epi32(_mm512_xor_si512(d, a), 8);
  c = _mm512_add_epi32(c, d);
  b = _mm512_rol_epi32(_mm512_xor_si512(b, c), 7);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512 inline void TransposeGroupAvx512(
    __m512i a, __m512i b, __m512i c, __m512i d, __m512i& r0, __m512i& r1,
    __m512i& r2, __m512i& r3) {
  const __m512i ab0 = _mm512_unpacklo_epi32(a, b);
  const __m512i ab1 = _mm512_unpackhi_epi32(a, b);
  const __m512i cd0 = _mm512_unpacklo_epi32(c, d);
  const __m512i cd1 = _mm512_unpackhi_epi32(c, d);
  r0 = _mm512_unpacklo_epi64(ab0, cd0);
  r1 = _mm512_unpackhi_epi64(ab0, cd0);
  r2 = _mm512_unpacklo_epi64(ab1, cd1);
  r3 = _mm512_unpackhi_epi64(ab1, cd1);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE
ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512 inline void StoreBlocksQuadAvx512(
    __m512i p0, __m512i p1, __m512i p2, __m512i p3, unsigned char* out) {
  const __m512i q0 = _mm512_shuffle_i32x4(p0, p1, 0x44);
  const __m512i q1 = _mm512_shuffle_i32x4(p2, p3, 0x44);
  const __m512i q2 = _mm512_shuffle_i32x4(p0, p1, 0xee);
  const __m512i q3 = _mm512_shuffle_i32x4(p2, p3, 0xee);
  _mm512_storeu_si512(out + 0 * kBlockBytes,
                      _mm512_shuffle_i32x4(q0, q1, 0x88));
  _mm512_storeu_si512(out + 4 * kBlockBytes,
                      _mm512_shuffle_i32x4(q0, q1, 0xdd));
  _mm512_storeu_si512(out + 8 * kBlockBytes,
                      _mm512_shuffle_i32x4(q2, q3, 0x88));
  _mm512_storeu_si512(out + 12 * kBlockBytes,
                      _mm512_shuffle_i32x4(q2, q3, 0xdd));
}

ABSL_RANDOM_INTERNAL_CHACHA_TARGET_AVX512 void GenerateBlocksAvx512(
    const uint32_t (&key)[kKeyWords], const uint32_t (&nonce)[kNonceWords],
    uint64_t counter, size_t rounds, size_t num_blocks, unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 16) {
    const __m512i s0 = _mm512_set1_epi32(static_cast<int>(kSigma[0]));
    const __m512i s1 = _mm512_set1_epi32(static_cast<int>(kSigma[1]));
    const __m512i s2 = _mm512_set1_epi32(static_cast<int>(kSigma[2]));
    const __m512i s3 = _mm512_set1_epi32(static_cast<int>(kSigma[3]));
    const __m512i s4 = _mm512_set1_epi32(static_cast<int>(key[0]));
    const __m512i s5 = _mm512_set1_epi32(static_cast<int>(key[1]));
    const __m512i s6 = _mm512_set1_epi32(static_cast<int>(key[2]));
    const __m512i s7 = _mm512_set1_epi32(static_cast<int>(key[3]));
    const __m512i s8 = _mm512_set1_epi32(static_cast<int>(key[4]));
    const __m512i s9 = _mm512_set1_epi32(static_cast<int>(key[5]));
    const __m512i s10 = _mm512_set1_epi32(static_cast<int>(key[6]));
    const __m512i s11 = _mm512_set1_epi32(static_cast<int>(key[7]));
    const __m512i s14 = _mm512_set1_epi32(static_cast<int>(nonce[0]));
    const __m512i s15 = _mm512_set1_epi32(static_cast<int>(nonce[1]));
    const __m512i offsets = _mm512_load_si512(kLaneOffsets);

    do {
      __m512i s12, s13;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - 15)) {
        s12 =
            _mm512_add_epi32(_mm512_set1_epi32(static_cast<int>(lo)), offsets);
        s13 = _mm512_set1_epi32(static_cast<int>(counter >> 32));
      } else {
        alignas(64) uint32_t lo_arr[16], hi_arr[16];
        for (size_t i = 0; i < 16; ++i) {
          const uint64_t b = counter + i;
          lo_arr[i] = static_cast<uint32_t>(b);
          hi_arr[i] = static_cast<uint32_t>(b >> 32);
        }
        s12 = _mm512_load_si512(lo_arr);
        s13 = _mm512_load_si512(hi_arr);
      }

      __m512i x0 = s0, x1 = s1, x2 = s2, x3 = s3;
      __m512i x4 = s4, x5 = s5, x6 = s6, x7 = s7;
      __m512i x8 = s8, x9 = s9, x10 = s10, x11 = s11;
      __m512i x12 = s12, x13 = s13, x14 = s14, x15 = s15;

      for (size_t i = 0; i < rounds; i += 2) {
        QuarterRoundAvx512(x0, x4, x8, x12);
        QuarterRoundAvx512(x1, x5, x9, x13);
        QuarterRoundAvx512(x2, x6, x10, x14);
        QuarterRoundAvx512(x3, x7, x11, x15);
        QuarterRoundAvx512(x0, x5, x10, x15);
        QuarterRoundAvx512(x1, x6, x11, x12);
        QuarterRoundAvx512(x2, x7, x8, x13);
        QuarterRoundAvx512(x3, x4, x9, x14);
      }

      __m512i r00, r01, r02, r03;
      __m512i r10, r11, r12, r13;
      __m512i r20, r21, r22, r23;
      __m512i r30, r31, r32, r33;
      TransposeGroupAvx512(_mm512_add_epi32(x0, s0), _mm512_add_epi32(x1, s1),
                           _mm512_add_epi32(x2, s2), _mm512_add_epi32(x3, s3),
                           r00, r01, r02, r03);
      TransposeGroupAvx512(_mm512_add_epi32(x4, s4), _mm512_add_epi32(x5, s5),
                           _mm512_add_epi32(x6, s6), _mm512_add_epi32(x7, s7),
                           r10, r11, r12, r13);
      TransposeGroupAvx512(_mm512_add_epi32(x8, s8), _mm512_add_epi32(x9, s9),
                           _mm512_add_epi32(x10, s10),
                           _mm512_add_epi32(x11, s11), r20, r21, r22, r23);
      TransposeGroupAvx512(_mm512_add_epi32(x12, s12),
                           _mm512_add_epi32(x13, s13),
                           _mm512_add_epi32(x14, s14),
                           _mm512_add_epi32(x15, s15), r30, r31, r32, r33);
      StoreBlocksQuadAvx512(r00, r10, r20, r30, out + 0 * kBlockBytes);
      StoreBlocksQuadAvx512(r01, r11, r21, r31, out + 1 * kBlockBytes);
      StoreBlocksQuadAvx512(r02, r12, r22, r32, out + 2 * kBlockBytes);
      StoreBlocksQuadAvx512(r03, r13, r23, r33, out + 3 * kBlockBytes);

      counter += 16;
      out += 16 * kBlockBytes;
      num_blocks -= 16;
    } while (num_blocks >= 16);
  }
  if (num_blocks > 0) {
    GenerateBlocksAvx2(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON)

// Interleaves 3 horizontal NEON blocks (12 vector registers, zero post-round
// transpose) with 1 scalar block in general-purpose registers (where AArch64
// fuses XOR + ROR into single-cycle EOR instructions on otherwise-idle integer
// ALUs), producing 4 blocks per iteration across baseline ARMv8-A.
ABSL_ATTRIBUTE_ALWAYS_INLINE inline void TripleColumnStepNeon(
    uint32x4_t& a0, uint32x4_t& b0, uint32x4_t& c0, uint32x4_t& d0,
    uint32x4_t& a1, uint32x4_t& b1, uint32x4_t& c1, uint32x4_t& d1,
    uint32x4_t& a2, uint32x4_t& b2, uint32x4_t& c2, uint32x4_t& d2,
    uint8x16_t rot8, uint32_t& sa0, uint32_t& sb0, uint32_t& sc0, uint32_t& sd0,
    uint32_t& sa1, uint32_t& sb1, uint32_t& sc1, uint32_t& sd1, uint32_t& sa2,
    uint32_t& sb2, uint32_t& sc2, uint32_t& sd2, uint32_t& sa3, uint32_t& sb3,
    uint32_t& sc3, uint32_t& sd3) {
  a0 = vaddq_u32(a0, b0);
  a1 = vaddq_u32(a1, b1);
  a2 = vaddq_u32(a2, b2);
  sa0 += sb0;
  sa1 += sb1;
  sa2 += sb2;
  sa3 += sb3;

  d0 = vreinterpretq_u32_u16(
      vrev32q_u16(vreinterpretq_u16_u32(veorq_u32(d0, a0))));
  d1 = vreinterpretq_u32_u16(
      vrev32q_u16(vreinterpretq_u16_u32(veorq_u32(d1, a1))));
  d2 = vreinterpretq_u32_u16(
      vrev32q_u16(vreinterpretq_u16_u32(veorq_u32(d2, a2))));
  sd0 = absl::rotl(sd0 ^ sa0, 16);
  sd1 = absl::rotl(sd1 ^ sa1, 16);
  sd2 = absl::rotl(sd2 ^ sa2, 16);
  sd3 = absl::rotl(sd3 ^ sa3, 16);

  c0 = vaddq_u32(c0, d0);
  c1 = vaddq_u32(c1, d1);
  c2 = vaddq_u32(c2, d2);
  sc0 += sd0;
  sc1 += sd1;
  sc2 += sd2;
  sc3 += sd3;

  b0 = veorq_u32(b0, c0);
  b1 = veorq_u32(b1, c1);
  b2 = veorq_u32(b2, c2);
  b0 = vsliq_n_u32(vshrq_n_u32(b0, 20), b0, 12);
  b1 = vsliq_n_u32(vshrq_n_u32(b1, 20), b1, 12);
  b2 = vsliq_n_u32(vshrq_n_u32(b2, 20), b2, 12);
  sb0 = absl::rotl(sb0 ^ sc0, 12);
  sb1 = absl::rotl(sb1 ^ sc1, 12);
  sb2 = absl::rotl(sb2 ^ sc2, 12);
  sb3 = absl::rotl(sb3 ^ sc3, 12);

  a0 = vaddq_u32(a0, b0);
  a1 = vaddq_u32(a1, b1);
  a2 = vaddq_u32(a2, b2);
  sa0 += sb0;
  sa1 += sb1;
  sa2 += sb2;
  sa3 += sb3;

  d0 = vreinterpretq_u32_u8(
      vqtbl1q_u8(vreinterpretq_u8_u32(veorq_u32(d0, a0)), rot8));
  d1 = vreinterpretq_u32_u8(
      vqtbl1q_u8(vreinterpretq_u8_u32(veorq_u32(d1, a1)), rot8));
  d2 = vreinterpretq_u32_u8(
      vqtbl1q_u8(vreinterpretq_u8_u32(veorq_u32(d2, a2)), rot8));
  sd0 = absl::rotl(sd0 ^ sa0, 8);
  sd1 = absl::rotl(sd1 ^ sa1, 8);
  sd2 = absl::rotl(sd2 ^ sa2, 8);
  sd3 = absl::rotl(sd3 ^ sa3, 8);

  c0 = vaddq_u32(c0, d0);
  c1 = vaddq_u32(c1, d1);
  c2 = vaddq_u32(c2, d2);
  sc0 += sd0;
  sc1 += sd1;
  sc2 += sd2;
  sc3 += sd3;

  b0 = veorq_u32(b0, c0);
  b1 = veorq_u32(b1, c1);
  b2 = veorq_u32(b2, c2);
  b0 = vsliq_n_u32(vshrq_n_u32(b0, 25), b0, 7);
  b1 = vsliq_n_u32(vshrq_n_u32(b1, 25), b1, 7);
  b2 = vsliq_n_u32(vshrq_n_u32(b2, 25), b2, 7);
  sb0 = absl::rotl(sb0 ^ sc0, 7);
  sb1 = absl::rotl(sb1 ^ sc1, 7);
  sb2 = absl::rotl(sb2 ^ sc2, 7);
  sb3 = absl::rotl(sb3 ^ sc3, 7);
}

void GenerateBlocksNeon(const uint32_t (&key)[kKeyWords],
                        const uint32_t (&nonce)[kNonceWords], uint64_t counter,
                        size_t rounds, size_t num_blocks, unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 4) {
    alignas(16) static constexpr uint8_t kRot8[16] = {
        3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14};
    alignas(16) static constexpr uint64_t kAdd1[2] = {1, 0};
    alignas(16) static constexpr uint64_t kAdd2[2] = {2, 0};
    alignas(16) static constexpr uint64_t kAdd3[2] = {3, 0};
    const uint8x16_t rot8 = vld1q_u8(kRot8);
    const uint32x4_t init_a = vld1q_u32(kSigma);
    const uint32x4_t init_b = vld1q_u32(key + 0);
    const uint32x4_t init_c = vld1q_u32(key + 4);
    const uint64x2_t add1 = vld1q_u64(kAdd1);
    const uint64x2_t add2 = vld1q_u64(kAdd2);
    const uint64x2_t add3 = vld1q_u64(kAdd3);

    do {
      const uint32_t d_words[4] = {static_cast<uint32_t>(counter),
                                   static_cast<uint32_t>(counter >> 32),
                                   nonce[0], nonce[1]};
      const uint64x2_t d_base = vreinterpretq_u64_u32(vld1q_u32(d_words));
      const uint32x4_t init_d0 = vreinterpretq_u32_u64(vaddq_u64(d_base, add1));
      const uint32x4_t init_d1 = vreinterpretq_u32_u64(vaddq_u64(d_base, add2));
      const uint32x4_t init_d2 = vreinterpretq_u32_u64(vaddq_u64(d_base, add3));

      uint32x4_t a0 = init_a, b0 = init_b, c0 = init_c, d0 = init_d0;
      uint32x4_t a1 = init_a, b1 = init_b, c1 = init_c, d1 = init_d1;
      uint32x4_t a2 = init_a, b2 = init_b, c2 = init_c, d2 = init_d2;

      uint32_t s0 = kSigma[0], s1 = kSigma[1], s2 = kSigma[2], s3 = kSigma[3];
      uint32_t s4 = key[0], s5 = key[1], s6 = key[2], s7 = key[3];
      uint32_t s8 = key[4], s9 = key[5], s10 = key[6], s11 = key[7];
      uint32_t s12 = d_words[0], s13 = d_words[1];
      uint32_t s14 = nonce[0], s15 = nonce[1];

      for (size_t i = 0; i < rounds; i += 2) {
        TripleColumnStepNeon(a0, b0, c0, d0, a1, b1, c1, d1, a2, b2, c2, d2,
                             rot8, s0, s4, s8, s12, s1, s5, s9, s13, s2, s6,
                             s10, s14, s3, s7, s11, s15);
        b0 = vextq_u32(b0, b0, 1);
        b1 = vextq_u32(b1, b1, 1);
        b2 = vextq_u32(b2, b2, 1);
        c0 = vextq_u32(c0, c0, 2);
        c1 = vextq_u32(c1, c1, 2);
        c2 = vextq_u32(c2, c2, 2);
        d0 = vextq_u32(d0, d0, 3);
        d1 = vextq_u32(d1, d1, 3);
        d2 = vextq_u32(d2, d2, 3);
        TripleColumnStepNeon(a0, b0, c0, d0, a1, b1, c1, d1, a2, b2, c2, d2,
                             rot8, s0, s5, s10, s15, s1, s6, s11, s12, s2, s7,
                             s8, s13, s3, s4, s9, s14);
        b0 = vextq_u32(b0, b0, 3);
        b1 = vextq_u32(b1, b1, 3);
        b2 = vextq_u32(b2, b2, 3);
        c0 = vextq_u32(c0, c0, 2);
        c1 = vextq_u32(c1, c1, 2);
        c2 = vextq_u32(c2, c2, 2);
        d0 = vextq_u32(d0, d0, 1);
        d1 = vextq_u32(d1, d1, 1);
        d2 = vextq_u32(d2, d2, 1);
      }

      absl::little_endian::Store32(out + 0, s0 + kSigma[0]);
      absl::little_endian::Store32(out + 4, s1 + kSigma[1]);
      absl::little_endian::Store32(out + 8, s2 + kSigma[2]);
      absl::little_endian::Store32(out + 12, s3 + kSigma[3]);
      absl::little_endian::Store32(out + 16, s4 + key[0]);
      absl::little_endian::Store32(out + 20, s5 + key[1]);
      absl::little_endian::Store32(out + 24, s6 + key[2]);
      absl::little_endian::Store32(out + 28, s7 + key[3]);
      absl::little_endian::Store32(out + 32, s8 + key[4]);
      absl::little_endian::Store32(out + 36, s9 + key[5]);
      absl::little_endian::Store32(out + 40, s10 + key[6]);
      absl::little_endian::Store32(out + 44, s11 + key[7]);
      absl::little_endian::Store32(out + 48, s12 + d_words[0]);
      absl::little_endian::Store32(out + 52, s13 + d_words[1]);
      absl::little_endian::Store32(out + 56, s14 + nonce[0]);
      absl::little_endian::Store32(out + 60, s15 + nonce[1]);

      vst1q_u8(out + 1 * kBlockBytes + 0,
               vreinterpretq_u8_u32(vaddq_u32(a0, init_a)));
      vst1q_u8(out + 1 * kBlockBytes + 16,
               vreinterpretq_u8_u32(vaddq_u32(b0, init_b)));
      vst1q_u8(out + 1 * kBlockBytes + 32,
               vreinterpretq_u8_u32(vaddq_u32(c0, init_c)));
      vst1q_u8(out + 1 * kBlockBytes + 48,
               vreinterpretq_u8_u32(vaddq_u32(d0, init_d0)));

      vst1q_u8(out + 2 * kBlockBytes + 0,
               vreinterpretq_u8_u32(vaddq_u32(a1, init_a)));
      vst1q_u8(out + 2 * kBlockBytes + 16,
               vreinterpretq_u8_u32(vaddq_u32(b1, init_b)));
      vst1q_u8(out + 2 * kBlockBytes + 32,
               vreinterpretq_u8_u32(vaddq_u32(c1, init_c)));
      vst1q_u8(out + 2 * kBlockBytes + 48,
               vreinterpretq_u8_u32(vaddq_u32(d1, init_d1)));

      vst1q_u8(out + 3 * kBlockBytes + 0,
               vreinterpretq_u8_u32(vaddq_u32(a2, init_a)));
      vst1q_u8(out + 3 * kBlockBytes + 16,
               vreinterpretq_u8_u32(vaddq_u32(b2, init_b)));
      vst1q_u8(out + 3 * kBlockBytes + 32,
               vreinterpretq_u8_u32(vaddq_u32(c2, init_c)));
      vst1q_u8(out + 3 * kBlockBytes + 48,
               vreinterpretq_u8_u32(vaddq_u32(d2, init_d2)));

      counter += 4;
      out += 4 * kBlockBytes;
      num_blocks -= 4;
    } while (num_blocks >= 4);
  }
  if (num_blocks > 0) {
    GenerateBlocksScalar(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2)

// ARMv9 SVE2 fuses XOR + ROR32 into a single unpredicated XAR instruction
// (8 SVE2 instructions per quarter-round vs 14 in NEON), scaling cleanly with
// hardware SVE vector length (4 lanes on 128-bit, 8 on >=256-bit).
ABSL_ATTRIBUTE_ALWAYS_INLINE ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 inline void
QuadRoundSve2(svbool_t pg, svuint32_t& a0, svuint32_t& b0, svuint32_t& c0,
              svuint32_t& d0, svuint32_t& a1, svuint32_t& b1, svuint32_t& c1,
              svuint32_t& d1, svuint32_t& a2, svuint32_t& b2, svuint32_t& c2,
              svuint32_t& d2, svuint32_t& a3, svuint32_t& b3, svuint32_t& c3,
              svuint32_t& d3) {
  a0 = svadd_u32_x(pg, a0, b0);
  a1 = svadd_u32_x(pg, a1, b1);
  a2 = svadd_u32_x(pg, a2, b2);
  a3 = svadd_u32_x(pg, a3, b3);
  d0 = svxar_n_u32(d0, a0, 16);
  d1 = svxar_n_u32(d1, a1, 16);
  d2 = svxar_n_u32(d2, a2, 16);
  d3 = svxar_n_u32(d3, a3, 16);
  c0 = svadd_u32_x(pg, c0, d0);
  c1 = svadd_u32_x(pg, c1, d1);
  c2 = svadd_u32_x(pg, c2, d2);
  c3 = svadd_u32_x(pg, c3, d3);
  b0 = svxar_n_u32(b0, c0, 20);
  b1 = svxar_n_u32(b1, c1, 20);
  b2 = svxar_n_u32(b2, c2, 20);
  b3 = svxar_n_u32(b3, c3, 20);
  a0 = svadd_u32_x(pg, a0, b0);
  a1 = svadd_u32_x(pg, a1, b1);
  a2 = svadd_u32_x(pg, a2, b2);
  a3 = svadd_u32_x(pg, a3, b3);
  d0 = svxar_n_u32(d0, a0, 24);
  d1 = svxar_n_u32(d1, a1, 24);
  d2 = svxar_n_u32(d2, a2, 24);
  d3 = svxar_n_u32(d3, a3, 24);
  c0 = svadd_u32_x(pg, c0, d0);
  c1 = svadd_u32_x(pg, c1, d1);
  c2 = svadd_u32_x(pg, c2, d2);
  c3 = svadd_u32_x(pg, c3, d3);
  b0 = svxar_n_u32(b0, c0, 25);
  b1 = svxar_n_u32(b1, c1, 25);
  b2 = svxar_n_u32(b2, c2, 25);
  b3 = svxar_n_u32(b3, c3, 25);
}

// Transposes the low 128-bit (4-lane) segment of rows (a, b, c, d) into 4
// strided blocks. Because svtrn1/2 operate within each 128-bit segment, this
// is exact regardless of hardware SVE vector length.
ABSL_ATTRIBUTE_ALWAYS_INLINE ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 inline void
StoreTransposed4Sve2(svbool_t pg16, svuint32_t a, svuint32_t b, svuint32_t c,
                     svuint32_t d, unsigned char* out) {
  const svuint64_t ab0 = svreinterpret_u64_u32(svtrn1_u32(a, b));
  const svuint64_t ab1 = svreinterpret_u64_u32(svtrn2_u32(a, b));
  const svuint64_t cd0 = svreinterpret_u64_u32(svtrn1_u32(c, d));
  const svuint64_t cd1 = svreinterpret_u64_u32(svtrn2_u32(c, d));
  svst1_u8(pg16, out + 0 * kBlockBytes,
           svreinterpret_u8_u64(svtrn1_u64(ab0, cd0)));
  svst1_u8(pg16, out + 1 * kBlockBytes,
           svreinterpret_u8_u64(svtrn1_u64(ab1, cd1)));
  svst1_u8(pg16, out + 2 * kBlockBytes,
           svreinterpret_u8_u64(svtrn2_u64(ab0, cd0)));
  svst1_u8(pg16, out + 3 * kBlockBytes,
           svreinterpret_u8_u64(svtrn2_u64(ab1, cd1)));
}

ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 void GenerateBlocksSve2(
    const uint32_t (&key)[kKeyWords], const uint32_t (&nonce)[kNonceWords],
    uint64_t counter, size_t rounds, size_t num_blocks, unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  const size_t lanes = svcntw() >= 8 ? 8 : 4;
  if (num_blocks >= 4) {
    const svbool_t pg = svptrue_b32();
    const svbool_t pg16 = svptrue_pat_b8(SV_VL16);
    const svuint32_t offsets = svindex_u32(0, 1);
    const svuint32_t s0 = svdup_n_u32(kSigma[0]);
    const svuint32_t s1 = svdup_n_u32(kSigma[1]);
    const svuint32_t s2 = svdup_n_u32(kSigma[2]);
    const svuint32_t s3 = svdup_n_u32(kSigma[3]);
    const svuint32_t s4 = svdup_n_u32(key[0]);
    const svuint32_t s5 = svdup_n_u32(key[1]);
    const svuint32_t s6 = svdup_n_u32(key[2]);
    const svuint32_t s7 = svdup_n_u32(key[3]);
    const svuint32_t s8 = svdup_n_u32(key[4]);
    const svuint32_t s9 = svdup_n_u32(key[5]);
    const svuint32_t s10 = svdup_n_u32(key[6]);
    const svuint32_t s11 = svdup_n_u32(key[7]);
    const svuint32_t s14 = svdup_n_u32(nonce[0]);
    const svuint32_t s15 = svdup_n_u32(nonce[1]);

    while (num_blocks >= 4) {
      const size_t step = (lanes == 8 && num_blocks >= 8) ? 8 : 4;
      svuint32_t s12, s13;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - (step - 1))) {
        s12 = svadd_u32_x(pg, svdup_n_u32(lo), offsets);
        s13 = svdup_n_u32(static_cast<uint32_t>(counter >> 32));
      } else {
        uint32_t lo_arr[8] = {}, hi_arr[8] = {};
        for (size_t i = 0; i < step; ++i) {
          const uint64_t b = counter + i;
          lo_arr[i] = static_cast<uint32_t>(b);
          hi_arr[i] = static_cast<uint32_t>(b >> 32);
        }
        const svbool_t pgl =
            step == 8 ? svptrue_pat_b32(SV_VL8) : svptrue_pat_b32(SV_VL4);
        s12 = svld1_u32(pgl, lo_arr);
        s13 = svld1_u32(pgl, hi_arr);
      }

      svuint32_t x0 = s0, x1 = s1, x2 = s2, x3 = s3;
      svuint32_t x4 = s4, x5 = s5, x6 = s6, x7 = s7;
      svuint32_t x8 = s8, x9 = s9, x10 = s10, x11 = s11;
      svuint32_t x12 = s12, x13 = s13, x14 = s14, x15 = s15;

      for (size_t i = 0; i < rounds; i += 2) {
        QuadRoundSve2(pg, x0, x4, x8, x12, x1, x5, x9, x13, x2, x6, x10, x14,
                      x3, x7, x11, x15);
        QuadRoundSve2(pg, x0, x5, x10, x15, x1, x6, x11, x12, x2, x7, x8, x13,
                      x3, x4, x9, x14);
      }

      x0 = svadd_u32_x(pg, x0, s0);
      x1 = svadd_u32_x(pg, x1, s1);
      x2 = svadd_u32_x(pg, x2, s2);
      x3 = svadd_u32_x(pg, x3, s3);
      x4 = svadd_u32_x(pg, x4, s4);
      x5 = svadd_u32_x(pg, x5, s5);
      x6 = svadd_u32_x(pg, x6, s6);
      x7 = svadd_u32_x(pg, x7, s7);
      x8 = svadd_u32_x(pg, x8, s8);
      x9 = svadd_u32_x(pg, x9, s9);
      x10 = svadd_u32_x(pg, x10, s10);
      x11 = svadd_u32_x(pg, x11, s11);
      x12 = svadd_u32_x(pg, x12, s12);
      x13 = svadd_u32_x(pg, x13, s13);
      x14 = svadd_u32_x(pg, x14, s14);
      x15 = svadd_u32_x(pg, x15, s15);

      StoreTransposed4Sve2(pg16, x0, x1, x2, x3, out + 0);
      StoreTransposed4Sve2(pg16, x4, x5, x6, x7, out + 16);
      StoreTransposed4Sve2(pg16, x8, x9, x10, x11, out + 32);
      StoreTransposed4Sve2(pg16, x12, x13, x14, x15, out + 48);
      if (step == 8) {
        unsigned char* hi_out = out + 4 * kBlockBytes;
        StoreTransposed4Sve2(pg16, svext_u32(x0, x0, 4), svext_u32(x1, x1, 4),
                             svext_u32(x2, x2, 4), svext_u32(x3, x3, 4),
                             hi_out + 0);
        StoreTransposed4Sve2(pg16, svext_u32(x4, x4, 4), svext_u32(x5, x5, 4),
                             svext_u32(x6, x6, 4), svext_u32(x7, x7, 4),
                             hi_out + 16);
        StoreTransposed4Sve2(pg16, svext_u32(x8, x8, 4), svext_u32(x9, x9, 4),
                             svext_u32(x10, x10, 4), svext_u32(x11, x11, 4),
                             hi_out + 32);
        StoreTransposed4Sve2(pg16, svext_u32(x12, x12, 4),
                             svext_u32(x13, x13, 4), svext_u32(x14, x14, 4),
                             svext_u32(x15, x15, 4), hi_out + 48);
      }

      counter += step;
      out += step * kBlockBytes;
      num_blocks -= step;
    }
  }
  if (num_blocks > 0) {
    GenerateBlocksScalar(key, nonce, counter, rounds, num_blocks, out);
  }
}

ABSL_RANDOM_INTERNAL_CHACHA_TARGET_SVE2 size_t Sve2ParallelBlocks() {
  return svcntw() >= 8 ? 8 : 4;
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON32)

// 4-lane strided ChaCha for 32-bit ARMv7/ARMv8 NEON (16 Q registers, no
// AArch64-only vqtbl1q_u8 dependency).
ABSL_ATTRIBUTE_ALWAYS_INLINE inline void QuarterRoundNeon32(uint32x4_t& a,
                                                            uint32x4_t& b,
                                                            uint32x4_t& c,
                                                            uint32x4_t& d) {
  a = vaddq_u32(a, b);
  d = vreinterpretq_u32_u16(
      vrev32q_u16(vreinterpretq_u16_u32(veorq_u32(d, a))));
  c = vaddq_u32(c, d);
  b = veorq_u32(b, c);
  b = vsliq_n_u32(vshrq_n_u32(b, 20), b, 12);
  a = vaddq_u32(a, b);
  d = veorq_u32(d, a);
  d = vsliq_n_u32(vshrq_n_u32(d, 24), d, 8);
  c = vaddq_u32(c, d);
  b = veorq_u32(b, c);
  b = vsliq_n_u32(vshrq_n_u32(b, 25), b, 7);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void StoreTransposed4Neon32(
    uint32x4_t a, uint32x4_t b, uint32x4_t c, uint32x4_t d,
    unsigned char* out) {
  const uint32x4x2_t ab = vtrnq_u32(a, b);
  const uint32x4x2_t cd = vtrnq_u32(c, d);
  const uint64x2_t ab0 = vreinterpretq_u64_u32(ab.val[0]);
  const uint64x2_t ab1 = vreinterpretq_u64_u32(ab.val[1]);
  const uint64x2_t cd0 = vreinterpretq_u64_u32(cd.val[0]);
  const uint64x2_t cd1 = vreinterpretq_u64_u32(cd.val[1]);
  vst1q_u8(out + 0 * kBlockBytes, vreinterpretq_u8_u64(vcombine_u64(
                                      vget_low_u64(ab0), vget_low_u64(cd0))));
  vst1q_u8(out + 1 * kBlockBytes, vreinterpretq_u8_u64(vcombine_u64(
                                      vget_low_u64(ab1), vget_low_u64(cd1))));
  vst1q_u8(out + 2 * kBlockBytes, vreinterpretq_u8_u64(vcombine_u64(
                                      vget_high_u64(ab0), vget_high_u64(cd0))));
  vst1q_u8(out + 3 * kBlockBytes, vreinterpretq_u8_u64(vcombine_u64(
                                      vget_high_u64(ab1), vget_high_u64(cd1))));
}

void GenerateBlocksNeon32(const uint32_t (&key)[kKeyWords],
                          const uint32_t (&nonce)[kNonceWords],
                          uint64_t counter, size_t rounds, size_t num_blocks,
                          unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 4) {
    alignas(16) static constexpr uint32_t kOffsets[4] = {0, 1, 2, 3};
    alignas(16) uint32x4_t init[16];
    for (size_t i = 0; i < 4; ++i) init[i] = vdupq_n_u32(kSigma[i]);
    for (size_t i = 0; i < kKeyWords; ++i) init[4 + i] = vdupq_n_u32(key[i]);
    init[14] = vdupq_n_u32(nonce[0]);
    init[15] = vdupq_n_u32(nonce[1]);
    const uint32x4_t offsets = vld1q_u32(kOffsets);

    do {
      uint32x4_t c0, c1;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - 3)) {
        c0 = vaddq_u32(vdupq_n_u32(lo), offsets);
        c1 = vdupq_n_u32(static_cast<uint32_t>(counter >> 32));
      } else {
        alignas(16) uint32_t lo_arr[4], hi_arr[4];
        for (size_t i = 0; i < 4; ++i) {
          const uint64_t b = counter + i;
          lo_arr[i] = static_cast<uint32_t>(b);
          hi_arr[i] = static_cast<uint32_t>(b >> 32);
        }
        c0 = vld1q_u32(lo_arr);
        c1 = vld1q_u32(hi_arr);
      }
      init[12] = c0;
      init[13] = c1;

      uint32x4_t x0 = init[0], x1 = init[1], x2 = init[2], x3 = init[3];
      uint32x4_t x4 = init[4], x5 = init[5], x6 = init[6], x7 = init[7];
      uint32x4_t x8 = init[8], x9 = init[9], x10 = init[10], x11 = init[11];
      uint32x4_t x12 = c0, x13 = c1, x14 = init[14], x15 = init[15];

      for (size_t i = 0; i < rounds; i += 2) {
        QuarterRoundNeon32(x0, x4, x8, x12);
        QuarterRoundNeon32(x1, x5, x9, x13);
        QuarterRoundNeon32(x2, x6, x10, x14);
        QuarterRoundNeon32(x3, x7, x11, x15);
        QuarterRoundNeon32(x0, x5, x10, x15);
        QuarterRoundNeon32(x1, x6, x11, x12);
        QuarterRoundNeon32(x2, x7, x8, x13);
        QuarterRoundNeon32(x3, x4, x9, x14);
      }

      StoreTransposed4Neon32(vaddq_u32(x0, init[0]), vaddq_u32(x1, init[1]),
                             vaddq_u32(x2, init[2]), vaddq_u32(x3, init[3]),
                             out + 0);
      StoreTransposed4Neon32(vaddq_u32(x4, init[4]), vaddq_u32(x5, init[5]),
                             vaddq_u32(x6, init[6]), vaddq_u32(x7, init[7]),
                             out + 16);
      StoreTransposed4Neon32(vaddq_u32(x8, init[8]), vaddq_u32(x9, init[9]),
                             vaddq_u32(x10, init[10]), vaddq_u32(x11, init[11]),
                             out + 32);
      StoreTransposed4Neon32(vaddq_u32(x12, init[12]), vaddq_u32(x13, init[13]),
                             vaddq_u32(x14, init[14]), vaddq_u32(x15, init[15]),
                             out + 48);

      counter += 4;
      out += 4 * kBlockBytes;
      num_blocks -= 4;
    } while (num_blocks >= 4);
    WipeBytes(init, sizeof(init));
  }
  if (num_blocks > 0) {
    GenerateBlocksScalar(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON32)

#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_PPC_VSX)

// 4-lane strided ChaCha for PowerPC VSX/AltiVec (little- and big-endian).
// AltiVec provides single-instruction 32-bit vector rotate (`vrlw` via vec_rl)
// for all four ChaCha rotation distances, and VSX offers 64 128-bit registers.
using PpcChaChaU8 = __vector unsigned char;
using PpcChaChaU32 = __vector unsigned int;
using PpcChaChaU64 = __vector unsigned long long;  // NOLINT(runtime/int)

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void QuarterRoundPpcVsx(
    PpcChaChaU32& a, PpcChaChaU32& b, PpcChaChaU32& c, PpcChaChaU32& d,
    PpcChaChaU32 r16, PpcChaChaU32 r12, PpcChaChaU32 r8, PpcChaChaU32 r7) {
  a = vec_add(a, b);
  d = vec_rl(vec_xor(d, a), r16);
  c = vec_add(c, d);
  b = vec_rl(vec_xor(b, c), r12);
  a = vec_add(a, b);
  d = vec_rl(vec_xor(d, a), r8);
  c = vec_add(c, d);
  b = vec_rl(vec_xor(b, c), r7);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void StoreWordsLEPpcVsx(
    PpcChaChaU64 row, unsigned char* out) {
  PpcChaChaU8 bytes = reinterpret_cast<PpcChaChaU8>(row);
  if constexpr (absl::endian::native == absl::endian::big) {
    const PpcChaChaU8 bswap32 = {3,  2,  1, 0, 7,  6,  5,  4,
                                 11, 10, 9, 8, 15, 14, 13, 12};
    bytes = vec_perm(bytes, bytes, bswap32);
  }
  std::memcpy(out, &bytes, sizeof(bytes));
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline void StoreTransposed4PpcVsx(
    PpcChaChaU32 a, PpcChaChaU32 b, PpcChaChaU32 c, PpcChaChaU32 d,
    unsigned char* out) {
  const PpcChaChaU64 ab0 = reinterpret_cast<PpcChaChaU64>(vec_mergeh(a, b));
  const PpcChaChaU64 ab1 = reinterpret_cast<PpcChaChaU64>(vec_mergel(a, b));
  const PpcChaChaU64 cd0 = reinterpret_cast<PpcChaChaU64>(vec_mergeh(c, d));
  const PpcChaChaU64 cd1 = reinterpret_cast<PpcChaChaU64>(vec_mergel(c, d));
  StoreWordsLEPpcVsx(vec_mergeh(ab0, cd0), out + 0 * kBlockBytes);
  StoreWordsLEPpcVsx(vec_mergel(ab0, cd0), out + 1 * kBlockBytes);
  StoreWordsLEPpcVsx(vec_mergeh(ab1, cd1), out + 2 * kBlockBytes);
  StoreWordsLEPpcVsx(vec_mergel(ab1, cd1), out + 3 * kBlockBytes);
}

void GenerateBlocksPpcVsx(const uint32_t (&key)[kKeyWords],
                          const uint32_t (&nonce)[kNonceWords],
                          uint64_t counter, size_t rounds, size_t num_blocks,
                          unsigned char* out) {
  if (rounds < 2 || (rounds & 1) != 0) return;
  if (num_blocks >= 4) {
    const PpcChaChaU32 s0 = vec_splats(kSigma[0]);
    const PpcChaChaU32 s1 = vec_splats(kSigma[1]);
    const PpcChaChaU32 s2 = vec_splats(kSigma[2]);
    const PpcChaChaU32 s3 = vec_splats(kSigma[3]);
    const PpcChaChaU32 s4 = vec_splats(key[0]);
    const PpcChaChaU32 s5 = vec_splats(key[1]);
    const PpcChaChaU32 s6 = vec_splats(key[2]);
    const PpcChaChaU32 s7 = vec_splats(key[3]);
    const PpcChaChaU32 s8 = vec_splats(key[4]);
    const PpcChaChaU32 s9 = vec_splats(key[5]);
    const PpcChaChaU32 s10 = vec_splats(key[6]);
    const PpcChaChaU32 s11 = vec_splats(key[7]);
    const PpcChaChaU32 s14 = vec_splats(nonce[0]);
    const PpcChaChaU32 s15 = vec_splats(nonce[1]);
    const PpcChaChaU32 offsets = {0U, 1U, 2U, 3U};
    const PpcChaChaU32 r16 = vec_splats(16U);
    const PpcChaChaU32 r12 = vec_splats(12U);
    const PpcChaChaU32 r8 = vec_splats(8U);
    const PpcChaChaU32 r7 = vec_splats(7U);

    do {
      PpcChaChaU32 s12, s13;
      const uint32_t lo = static_cast<uint32_t>(counter);
      if (ABSL_PREDICT_TRUE(lo <= ~uint32_t{0} - 3)) {
        s12 = vec_add(vec_splats(lo), offsets);
        s13 = vec_splats(static_cast<uint32_t>(counter >> 32));
      } else {
        const uint64_t b0 = counter + 0;
        const uint64_t b1 = counter + 1;
        const uint64_t b2 = counter + 2;
        const uint64_t b3 = counter + 3;
        s12 =
            PpcChaChaU32{static_cast<uint32_t>(b0), static_cast<uint32_t>(b1),
                         static_cast<uint32_t>(b2), static_cast<uint32_t>(b3)};
        s13 = PpcChaChaU32{
            static_cast<uint32_t>(b0 >> 32), static_cast<uint32_t>(b1 >> 32),
            static_cast<uint32_t>(b2 >> 32), static_cast<uint32_t>(b3 >> 32)};
      }

      PpcChaChaU32 x0 = s0, x1 = s1, x2 = s2, x3 = s3;
      PpcChaChaU32 x4 = s4, x5 = s5, x6 = s6, x7 = s7;
      PpcChaChaU32 x8 = s8, x9 = s9, x10 = s10, x11 = s11;
      PpcChaChaU32 x12 = s12, x13 = s13, x14 = s14, x15 = s15;

      for (size_t i = 0; i < rounds; i += 2) {
        QuarterRoundPpcVsx(x0, x4, x8, x12, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x1, x5, x9, x13, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x2, x6, x10, x14, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x3, x7, x11, x15, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x0, x5, x10, x15, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x1, x6, x11, x12, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x2, x7, x8, x13, r16, r12, r8, r7);
        QuarterRoundPpcVsx(x3, x4, x9, x14, r16, r12, r8, r7);
      }

      StoreTransposed4PpcVsx(vec_add(x0, s0), vec_add(x1, s1), vec_add(x2, s2),
                             vec_add(x3, s3), out + 0);
      StoreTransposed4PpcVsx(vec_add(x4, s4), vec_add(x5, s5), vec_add(x6, s6),
                             vec_add(x7, s7), out + 16);
      StoreTransposed4PpcVsx(vec_add(x8, s8), vec_add(x9, s9),
                             vec_add(x10, s10), vec_add(x11, s11), out + 32);
      StoreTransposed4PpcVsx(vec_add(x12, s12), vec_add(x13, s13),
                             vec_add(x14, s14), vec_add(x15, s15), out + 48);

      counter += 4;
      out += 4 * kBlockBytes;
      num_blocks -= 4;
    } while (num_blocks >= 4);
  }
  if (num_blocks > 0) {
    GenerateBlocksScalar(key, nonce, counter, rounds, num_blocks, out);
  }
}

#endif  // defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_PPC_VSX)

using GenerateBlocksFn = void (*)(const uint32_t (&key)[kKeyWords],
                                  const uint32_t (&nonce)[kNonceWords],
                                  uint64_t counter, size_t rounds,
                                  size_t num_blocks, unsigned char* out);

void GenerateBlocksInit(const uint32_t (&key)[kKeyWords],
                        const uint32_t (&nonce)[kNonceWords], uint64_t counter,
                        size_t rounds, size_t num_blocks, unsigned char* out);

// Constant-initialized lock-free dispatch pointer. Steady-state calls compile
// to a single indirect jump with no guard-variable branch.
ABSL_CONST_INIT std::atomic<GenerateBlocksFn> g_generate_blocks{
    &GenerateBlocksInit};

void GenerateBlocksInit(const uint32_t (&key)[kKeyWords],
                        const uint32_t (&nonce)[kNonceWords], uint64_t counter,
                        size_t rounds, size_t num_blocks, unsigned char* out) {
  const GenerateBlocksFn fn =
      SupportedImplementations().front().generate_blocks;
  g_generate_blocks.store(fn, std::memory_order_relaxed);
  fn(key, nonce, counter, rounds, num_blocks, out);
}

}  // namespace

absl::Span<const Implementation> SupportedImplementations() {
  static const absl::Span<const Implementation> kList = [] {
    static Implementation implementations[4];
    size_t count = 0;
    [[maybe_unused]] const base_internal::CpuFeatures f =
        base_internal::GetCpuFeatures();
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_X86)
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX512)
    if (f.has_ssse3 && f.has_avx2 && f.has_avx512f) {
      implementations[count++] = {"16 lanes (AVX-512)", 16,
                                  &GenerateBlocksAvx512};
    }
#endif
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_AVX2)
    if (f.has_ssse3 && f.has_avx2) {
      implementations[count++] = {"8 lanes (AVX2)", 8, &GenerateBlocksAvx2};
    }
#endif
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SSSE3)
    if (f.has_ssse3) {
      implementations[count++] = {"4 lanes (SSSE3)", 4, &GenerateBlocksSsse3};
    }
#endif
#elif defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON)
#if defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_SVE2)
    if (f.has_sve2) {
      const size_t lanes = Sve2ParallelBlocks();
      implementations[count++] = {
          lanes == 8 ? "8 lanes (SVE2)" : "4 lanes (SVE2)", lanes,
          &GenerateBlocksSve2};
    }
#endif
    if (f.has_neon) {
      implementations[count++] = {"4 blocks (NEON+IALU)", 4,
                                  &GenerateBlocksNeon};
    }
#elif defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_NEON32)
    if (f.has_neon) {
      implementations[count++] = {"4 lanes (ARM NEON)", 4,
                                  &GenerateBlocksNeon32};
    }
#elif defined(ABSL_RANDOM_INTERNAL_CHACHA_HAVE_PPC_VSX)
    if (f.has_vsx) {
      implementations[count++] = {"4 lanes (PPC VSX)", 4,
                                  &GenerateBlocksPpcVsx};
    }
#endif
    implementations[count++] = {"scalar", 1, &GenerateBlocksScalar};
    return absl::MakeConstSpan(implementations, count);
  }();
  return kList;
}

void GenerateBlocks(const uint32_t (&key)[kKeyWords],
                    const uint32_t (&nonce)[kNonceWords], uint64_t counter,
                    size_t rounds, absl::Span<unsigned char> out) {
  ABSL_RAW_CHECK(out.size() % kBlockBytes == 0 &&
                     (out.empty() || out.data() != nullptr),
                 "out size must be a multiple of kBlockBytes");
  ABSL_RAW_CHECK(rounds >= 2 && (rounds & 1) == 0,
                 "rounds must be a positive even number");
  if (out.empty()) return;
  g_generate_blocks.load(std::memory_order_relaxed)(
      key, nonce, counter, rounds, out.size() / kBlockBytes, out.data());
}

void FkeRefillAndRekey(uint32_t (&key)[kKeyWords], size_t rounds,
                       absl::Span<unsigned char> storage) {
  ABSL_RAW_CHECK(storage.data() != nullptr && storage.size() >= kBlockBytes &&
                     storage.size() % kBlockBytes == 0,
                 "storage must be a non-empty multiple of kBlockBytes");
  ABSL_RAW_CHECK(rounds >= 2 && (rounds & 1) == 0,
                 "rounds must be a positive even number");
  static constexpr uint32_t kZeroNonce[kNonceWords] = {0, 0};
  g_generate_blocks.load(std::memory_order_relaxed)(
      key, kZeroNonce, /*counter=*/0, rounds, storage.size() / kBlockBytes,
      storage.data());
  LoadKeyFromBlock(storage.data(), key);
  WipeBytes(storage.data(), kKeyBytes);
}

}  // namespace chacha_internal
}  // namespace random_internal
ABSL_NAMESPACE_END
}  // namespace absl
