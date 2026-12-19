// Copyright 2018 The Abseil Authors.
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

#include "absl/hash/internal/hash.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <tuple>
#include <type_traits>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/unaligned_access.h"
#include "absl/base/optimization.h"
#include "absl/base/prefetch.h"
#include "absl/hash/internal/city.h"

#ifdef ABSL_AES_INTERNAL_HAVE_X86_SIMD
#error ABSL_AES_INTERNAL_HAVE_X86_SIMD cannot be directly set
#elif defined(ABSL_HAVE_INTRINSIC_INT128) && defined(__SSE4_2__) && \
    defined(__AES__)
#define ABSL_AES_INTERNAL_HAVE_X86_SIMD
#endif

#ifdef ABSL_AES_INTERNAL_HAVE_X86_SIMD
#include <smmintrin.h>
#include <wmmintrin.h>
#include <xmmintrin.h>
#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD

#ifdef ABSL_AES_INTERNAL_HAVE_ARM_SIMD
#error ABSL_AES_INTERNAL_HAVE_ARM_SIMD cannot be directly set
#elif defined(ABSL_HAVE_INTRINSIC_INT128) && \
    defined(ABSL_INTERNAL_HAVE_ARM_NEON) && defined(__ARM_FEATURE_CRYPTO)
#include <arm_neon.h>
#define ABSL_AES_INTERNAL_HAVE_ARM_SIMD
#endif  // ABSL_INTERNAL_HAVE_ARM_NEON

#ifdef ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
#error ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL cannot be directly set
#elif defined(__clang__)
#define ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL \
  _Pragma("clang loop unroll(disable)")
#else
#define ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace hash_internal {

namespace {

// Software prefetch lookahead distance.
constexpr size_t kPrefetchBytes = 5 * ABSL_CACHELINE_SIZE;
static_assert(kPrefetchBytes >= 128 && kPrefetchBytes < PiecewiseChunkSize(),
              "kPrefetchBytes must lie in [128, PiecewiseChunkSize())");

#ifdef ABSL_HAVE_INTRINSIC_INT128

void PrefetchFutureDataToLocalCache(const uint8_t* ptr) {
  PrefetchToLocalCache(ptr + kPrefetchBytes);
}

template <bool kPrefetch, typename State>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline std::pair<const uint8_t*, size_t>
Hash64ByteBlocks(const uint8_t* ptr, size_t len, State& state) {
  assert(len > 64);
  if constexpr (kPrefetch) {
    assert(len > kPrefetchBytes);
    // Stop prefetching once remaining bytes fit within the prefetch distance
    // so we never read past the end of the buffer.
    ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
    do {
      PrefetchFutureDataToLocalCache(ptr);
      state.Mix64Bytes(ptr);
      ptr += 64;
      len -= 64;
    } while (len > kPrefetchBytes);
  }
  // Already 64B/iter and >1 iteration (>128B, ~2.2% in fleetbench) is rare,
  // so avoid extra unroll bloat (and GPR spills under preserve_most).
  ABSL_HASH_INTERNAL_DISABLE_LOOP_UNROLL
  do {
    state.Mix64Bytes(ptr);
    ptr += 64;
    len -= 64;
  } while (len > 64);
  return {ptr, len};
}

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD) || \
    defined(ABSL_AES_INTERNAL_HAVE_ARM_SIMD)

#if defined(ABSL_AES_INTERNAL_HAVE_X86_SIMD)
using Vector128 = __m128i;

inline Vector128 Load128(const uint8_t* ptr) {
  return _mm_loadu_si128(reinterpret_cast<const Vector128*>(ptr));
}

inline Vector128 Set128(uint64_t a, uint64_t b) {
  return _mm_set_epi64x(static_cast<int64_t>(a), static_cast<int64_t>(b));
}

inline Vector128 Add128(Vector128 a, Vector128 b) {
  return _mm_add_epi64(a, b);
}

inline Vector128 Sub128(Vector128 a, Vector128 b) {
  return _mm_sub_epi64(a, b);
}

// Bits of the second argument to Encrypt128/Decrypt128 are XORed with the
// first argument after encryption/decryption.

inline Vector128 Encrypt128(Vector128 data, Vector128 key) {
  return _mm_aesenc_si128(data, key);
}

inline Vector128 Decrypt128(Vector128 data, Vector128 key) {
  return _mm_aesdec_si128(data, key);
}

// We use each value as the first argument to shuffle all the bits around. We do
// not add any salt to the state or loaded data, instead we vary instructions
// used to mix bits Encrypt128/Decrypt128 and Add128/Sub128. On x86,
// Add128/Sub128 are combined to one instruction with data loading like
// `vpaddq xmm1, xmm0, xmmword ptr [rdi]`.

inline Vector128 MixA(Vector128 a, Vector128 state) {
  return Decrypt128(Add128(state, a), state);
}

inline Vector128 MixB(Vector128 b, Vector128 state) {
  return Decrypt128(Sub128(state, b), state);
}

inline Vector128 MixC(Vector128 c, Vector128 state) {
  return Encrypt128(Add128(state, c), state);
}

inline Vector128 MixD(Vector128 d, Vector128 state) {
  return Encrypt128(Sub128(state, d), state);
}

inline uint64_t ExtractLow64(Vector128 v) {
  return static_cast<uint64_t>(_mm_cvtsi128_si64(v));
}

inline uint64_t ExtractHigh64(Vector128 v) {
  return static_cast<uint64_t>(_mm_extract_epi64(v, 1));
}

inline uint64_t Mix4x16Vectors(Vector128 a, Vector128 b, Vector128 c,
                               Vector128 d) {
  Vector128 res128 =
      Add128(Encrypt128(Add128(a, c), d), Decrypt128(Sub128(b, d), a));
  uint64_t x64 = ExtractLow64(res128);
  uint64_t y64 = ExtractHigh64(res128);
  return x64 ^ y64;
}

#else  // ABSL_AES_INTERNAL_HAVE_ARM_SIMD

using Vector128 = uint8x16_t;

inline Vector128 Load128(const uint8_t* ptr) { return vld1q_u8(ptr); }

inline Vector128 Set128(uint64_t a, uint64_t b) {
  return vreinterpretq_u8_u64(vsetq_lane_u64(a, vdupq_n_u64(b), 1));
}

inline Vector128 Add128(Vector128 a, Vector128 b) {
  return vreinterpretq_u8_u64(
      vaddq_u64(vreinterpretq_u64_u8(a), vreinterpretq_u64_u8(b)));
}

// Bits of the second argument to Decrypt128/Encrypt128 are XORed with the
// state argument BEFORE encryption (in x86 version they are XORed after).

inline Vector128 Encrypt128(Vector128 data, Vector128 key) {
  return vaesmcq_u8(vaeseq_u8(data, key));
}

inline Vector128 Decrypt128(Vector128 data, Vector128 key) {
  return vaesimcq_u8(vaesdq_u8(data, key));
}

// We use decryption for a, b and encryption for c, d. That helps us to avoid
// collisions for trivial byte rotations. Mix4x16Vectors later uses
// encrypted/decrypted pairs differently to ensure that the order of blocks is
// important for the hash value.
// We also avoid using Add128/Sub128 instructions because state is being mixed
// before encryption/decryption. On ARM, there is no fusion of load and add/sub
// instructions so it is more expensive to use them.

inline Vector128 MixA(Vector128 a, Vector128 state) {
  return Decrypt128(a, state);
}

inline Vector128 MixB(Vector128 b, Vector128 state) {
  return Decrypt128(b, state);
}

inline Vector128 MixC(Vector128 c, Vector128 state) {
  return Encrypt128(c, state);
}

inline Vector128 MixD(Vector128 d, Vector128 state) {
  return Encrypt128(d, state);
}

inline uint64_t ExtractLow64(Vector128 v) {
  return vgetq_lane_u64(vreinterpretq_u64_u8(v), 0);
}

inline uint64_t ExtractHigh64(Vector128 v) {
  return vgetq_lane_u64(vreinterpretq_u64_u8(v), 1);
}

uint64_t Mix4x16Vectors(Vector128 a, Vector128 b, Vector128 c, Vector128 d) {
  Vector128 res128 = Add128(Encrypt128(a, c), Decrypt128(b, d));
  uint64_t x64 = ExtractLow64(res128);
  uint64_t y64 = ExtractHigh64(res128);
  return x64 ^ y64;
}

#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD

// Mixing two 128-bit vectors at a time with corresponding states.
// All variables are mixed slightly differently to avoid hash collision
// due to trivial byte rotation.
// We combine state and data with _mm_add_epi64/_mm_sub_epi64 before applying
// AES encryption to make the hash function dependent on the order of blocks.
ABSL_ATTRIBUTE_ALWAYS_INLINE void MixAB(const uint8_t* p, Vector128& state0,
                                        Vector128& state1) {
  Vector128 a = Load128(p);
  Vector128 b = Load128(p + 16);
  state0 = MixA(a, state0);
  state1 = MixB(b, state1);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE void MixCD(const uint8_t* p, Vector128& state2,
                                        Vector128& state3) {
  Vector128 c = Load128(p);
  Vector128 d = Load128(p + 16);
  state2 = MixC(c, state2);
  state3 = MixD(d, state3);
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 32);
  assert(len <= 64);
  Vector128 state0 = Set128(seed, len);
  Vector128 state1 = state0;
  Vector128 state2 = state0;
  Vector128 state3 = state0;
  MixAB(ptr, state0, state1);
  MixCD(ptr + len - 32, state2, state3);

  // Perform another round of encryption to mix bits between two halves of the
  // input.
  return Mix4x16Vectors(state0, state1, state2, state3);
}

struct AesState64Bytes {
  Vector128 s0;
  Vector128 s1;
  Vector128 s2;
  Vector128 s3;

  ABSL_ATTRIBUTE_ALWAYS_INLINE void Mix64Bytes(const uint8_t* p) {
    MixAB(p, s0, s1);
    MixCD(p + 32, s2, s3);
  }
};

template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 64);
  const uint8_t* last_32_ptr = ptr + len - 32;

  // If we have more than 64 bytes, we're going to handle chunks of 64
  // bytes at a time. We're going to build up four separate hash states
  // which we will then hash together. This avoids short dependency chains.
  const Vector128 init = Set128(seed, len);
  AesState64Bytes state{init, init, init, init};

  std::tie(ptr, len) = Hash64ByteBlocks<kPrefetch>(ptr, len, state);

  // We now have a data `ptr` with at most 64 bytes.
  if (len > 32) {
    MixAB(ptr, state.s0, state.s1);
  }
  MixCD(last_32_ptr, state.s2, state.s3);

  return Mix4x16Vectors(state.s0, state.s1, state.s2, state.s3);
}
#else  // !(ABSL_AES_INTERNAL_HAVE_X86_SIMD || ABSL_AES_INTERNAL_HAVE_ARM_SIMD)
uint64_t Mix32Bytes(const uint8_t* ptr, uint64_t current_state) {
  uint64_t a = absl::base_internal::UnalignedLoad64(ptr);
  uint64_t b = absl::base_internal::UnalignedLoad64(ptr + 8);
  uint64_t c = absl::base_internal::UnalignedLoad64(ptr + 16);
  uint64_t d = absl::base_internal::UnalignedLoad64(ptr + 24);

  uint64_t cs0 = Mix(a ^ kStaticRandomData[1], b ^ current_state);
  uint64_t cs1 = Mix(c ^ kStaticRandomData[2], d ^ current_state);
  return cs0 ^ cs1;
}

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 32);
  assert(len <= 64);
  uint64_t current_state = seed ^ kStaticRandomData[0] ^ len;
  const uint8_t* last_32_ptr = ptr + len - 32;
  return Mix32Bytes(last_32_ptr, Mix32Bytes(ptr, current_state));
}

struct ScalarState64Bytes {
  uint64_t s0;
  uint64_t s1;
  uint64_t s2;
  uint64_t s3;

  ABSL_ATTRIBUTE_ALWAYS_INLINE void Mix64Bytes(const uint8_t* p) {
    uint64_t a = absl::base_internal::UnalignedLoad64(p);
    uint64_t b = absl::base_internal::UnalignedLoad64(p + 8);
    uint64_t c = absl::base_internal::UnalignedLoad64(p + 16);
    uint64_t d = absl::base_internal::UnalignedLoad64(p + 24);
    uint64_t e = absl::base_internal::UnalignedLoad64(p + 32);
    uint64_t f = absl::base_internal::UnalignedLoad64(p + 40);
    uint64_t g = absl::base_internal::UnalignedLoad64(p + 48);
    uint64_t h = absl::base_internal::UnalignedLoad64(p + 56);

    s0 = Mix(a ^ kStaticRandomData[1], b ^ s0);
    s1 = Mix(c ^ kStaticRandomData[2], d ^ s1);

    s2 = Mix(e ^ kStaticRandomData[3], f ^ s2);
    s3 = Mix(g ^ kStaticRandomData[4], h ^ s3);
  }
};

template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  assert(len > 64);
  const uint8_t* last_32_ptr = ptr + len - 32;
  // If we have more than 64 bytes, we're going to handle chunks of 64
  // bytes at a time. We're going to build up four separate hash states
  // which we will then hash together. This avoids short dependency chains.
  const uint64_t init = seed ^ kStaticRandomData[0] ^ len;
  ScalarState64Bytes state{init, init, init, init};

  std::tie(ptr, len) = Hash64ByteBlocks<kPrefetch>(ptr, len, state);

  uint64_t current_state = (state.s0 ^ state.s1) ^ (state.s2 + state.s3);
  // We now have a data `ptr` with at most 64 bytes and the current state
  // of the hashing state machine stored in current_state.
  if (len > 32) {
    current_state = Mix32Bytes(ptr, current_state);
  }

  // We now have a data `ptr` with at most 32 bytes and the current state
  // of the hashing state machine stored in current_state. But we can
  // safely read from `ptr + len - 32`.
  return Mix32Bytes(last_32_ptr, current_state);
}
#endif  // ABSL_AES_INTERNAL_HAVE_X86_SIMD || ABSL_AES_INTERNAL_HAVE_ARM_SIMD

#else  // !ABSL_HAVE_INTRINSIC_INT128

ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLen33To64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return hash_internal::CityHash64WithSeed(reinterpret_cast<const char*>(ptr),
                                           len, seed);
}

template <bool kPrefetch>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t Hash64BitLenGt64(
    uint64_t seed, const unsigned char* ptr, size_t len) {
  return hash_internal::CityHash64WithSeed(reinterpret_cast<const char*>(ptr),
                                           len, seed);
}

#endif  // ABSL_HAVE_INTRINSIC_INT128

template <int kSizeofSizeT>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline uint64_t HashBlock(
    uint64_t state, const unsigned char* data, size_t len) {
  if constexpr (kSizeofSizeT == 4) {
    // TODO(b/417141985): expose and use CityHash32WithSeed.
    // Note: we can't use PrecombineLengthMix here because len can be up to
    // 1024.
    return CombineRawImpl(
        state + len,
        hash_internal::CityHash32(reinterpret_cast<const char*>(data), len));
  } else {
    static_assert(kSizeofSizeT == 8);
    return Hash64BitLenGt64</*kPrefetch=*/true>(state, data, len);
  }
}

template <int kSizeofSizeT>
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
SplitAndCombine(uint64_t state, const unsigned char* first, size_t len) {
  while (len >= PiecewiseChunkSize()) {
    state = HashBlock<kSizeofSizeT>(state, first, PiecewiseChunkSize());
    len -= PiecewiseChunkSize();
    first += PiecewiseChunkSize();
  }
  // Do not call CombineContiguousImpl for empty range since it modifies state.
  if (len == 0) {
    return state;
  }
  return CombineContiguousImpl<kSizeofSizeT>(state, first, len);
}

// Hashes inputs larger than the prefetch lookahead distance with bounded
// software prefetching, delegating multi-chunk inputs to chunked hashing.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousImplOn64BitWithPrefetch(uint64_t state,
                                              const unsigned char* first,
                                              size_t len) {
  assert(len > kPrefetchBytes);
  if (ABSL_PREDICT_FALSE(len > PiecewiseChunkSize())) {
    ABSL_INTERNAL_MUSTTAIL return SplitAndCombine<8>(state, first, len);
  }
  return HashBlock<8>(state, first, len);
}

// Skips software prefetching until inputs exceed the prefetch lookahead
// distance, avoiding out-of-bounds prefetches on medium inputs.
ABSL_INTERNAL_PRESERVE_MOST ABSL_ATTRIBUTE_NOINLINE uint64_t
CombineLargeContiguousImplOn64BitLengthGt64(uint64_t state,
                                            const unsigned char* first,
                                            size_t len) {
  assert(len > 64);
  if (ABSL_PREDICT_FALSE(len > kPrefetchBytes)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousImplOn64BitWithPrefetch(
        state, first, len);
  }
  return Hash64BitLenGt64</*kPrefetch=*/false>(state, first, len);
}

}  // namespace

uint64_t CombineLargeContiguousImplOn32BitLengthGt8(uint64_t state,
                                                    const unsigned char* first,
                                                    size_t len) {
  assert(len > 8);
  assert(sizeof(size_t) == 4);  // NOLINT(misc-static-assert)
  if (ABSL_PREDICT_TRUE(len <= PiecewiseChunkSize())) {
    return HashBlock<4>(state, first, len);
  }
  return SplitAndCombine<4>(state, first, len);
}

ABSL_INTERNAL_PRESERVE_MOST ABSL_INTERNAL_VISIBILITY_PROTECTED
    ABSL_ATTRIBUTE_NOINLINE uint64_t
    CombineLargeContiguousImplOn64BitLengthGt32(uint64_t state,
                                                const unsigned char* first,
                                                size_t len) {
  assert(len > 32);
  assert(sizeof(size_t) == 8);  // NOLINT(misc-static-assert)
  if (ABSL_PREDICT_FALSE(len > 64)) {
    ABSL_INTERNAL_MUSTTAIL return CombineLargeContiguousImplOn64BitLengthGt64(
        state, first, len);
  }
  return Hash64BitLen33To64(state, first, len);
}

ABSL_CONST_INIT const void* const MixingHashState::kSeed = &kSeed;

}  // namespace hash_internal
ABSL_NAMESPACE_END
}  // namespace absl
