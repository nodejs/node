#pragma once

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

// Fast, non-cryptographic hash functions for byte sequences.
//
// RapidHash() is rapidhash V3 by Nicolas De Carli, which evolved from wyhash
// by Wang Yi. Both use the same core mixing primitive (MUM: multiply, then
// XOR the high and low halves of the 128-bit result).
//
//   rapidhash: https://github.com/Nicoshev/rapidhash
//     Copyright (C) 2025 Nicolas De Carli — MIT License
//   wyhash:    https://github.com/wangyi-fudan/wyhash
//     Wang Yi — public domain (The Unlicense)
//
// The output is exposed to users through buffer.rapidHash(), so it must stay
// identical to upstream's rapidhash_withSeed() on every platform.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#if defined(_M_X64) && !defined(_M_ARM64EC)
#pragma intrinsic(_umul128)
#endif
#endif

namespace node {

namespace hash_detail {

// 128-bit multiply, then XOR the high and low halves.
// This is the core mixing function ("rapid_mum" / "wymum").
// On 64-bit platforms with __int128, this compiles to a single
// mul instruction + shift + xor.
inline uint64_t RapidMix(uint64_t a, uint64_t b) {
#ifdef __SIZEOF_INT128__
  __uint128_t r = static_cast<__uint128_t>(a) * b;
  a = static_cast<uint64_t>(r);
  b = static_cast<uint64_t>(r >> 64);
#elif defined(_MSC_VER) && (defined(_WIN64) || defined(_M_HYBRID_CHPE_ARM64))
#if defined(_M_X64)
  a = _umul128(a, b, &b);
#else
  uint64_t hi = __umulh(a, b);
  a = a * b;
  b = hi;
#endif
#else
  // Portable 64x64 -> 128-bit multiply fallback for 32-bit platforms.
  uint64_t ha = a >> 32, hb = b >> 32;
  uint64_t la = static_cast<uint32_t>(a), lb = static_cast<uint32_t>(b);
  uint64_t rh = ha * hb, rm0 = ha * lb, rm1 = hb * la, rl = la * lb;
  uint64_t t = rl + (rm0 << 32);
  uint64_t lo = t + (rm1 << 32);
  uint64_t hi = rh + (rm0 >> 32) + (rm1 >> 32) + (t < rl) + (lo < t);
  a = lo;
  b = hi;
#endif
  return a ^ b;
}

// Inline 128-bit multiply WITHOUT the final XOR (used in the
// penultimate mixing step where a and b are updated separately).
inline void RapidMum(uint64_t* a, uint64_t* b) {
#ifdef __SIZEOF_INT128__
  __uint128_t r = static_cast<__uint128_t>(*a) * (*b);
  *a = static_cast<uint64_t>(r);
  *b = static_cast<uint64_t>(r >> 64);
#elif defined(_MSC_VER) && (defined(_WIN64) || defined(_M_HYBRID_CHPE_ARM64))
#if defined(_M_X64)
  *a = _umul128(*a, *b, b);
#else
  uint64_t hi = __umulh(*a, *b);
  *a = (*a) * (*b);
  *b = hi;
#endif
#else
  uint64_t ha = *a >> 32, hb = *b >> 32;
  uint64_t la = static_cast<uint32_t>(*a), lb = static_cast<uint32_t>(*b);
  uint64_t rh = ha * hb, rm0 = ha * lb, rm1 = hb * la, rl = la * lb;
  uint64_t t = rl + (rm0 << 32);
  *a = t + (rm1 << 32);
  *b = rh + (rm0 >> 32) + (rm1 >> 32) + (t < rl) + (*a < t);
#endif
}

// Little-endian reads. The compiler optimizes small fixed-size memcpy calls
// to single load instructions — no actual byte-by-byte copy occurs.
inline uint64_t ReadLE64(const uint8_t* p) {
  if constexpr (std::endian::native == std::endian::little) {
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
  } else {
    return static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) |
           (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) |
           (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) |
           (static_cast<uint64_t>(p[7]) << 56);
  }
}

inline uint64_t ReadLE32(const uint8_t* p) {
  if constexpr (std::endian::native == std::endian::little) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
  } else {
    return static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) |
           (static_cast<uint64_t>(p[3]) << 24);
  }
}

// Default rapidhash secret parameters.
constexpr uint64_t kSecret[8] = {0x2d358dccaa6c78a5ULL,
                                 0x8bb84b93962eacc9ULL,
                                 0x4b33a62ed433d4a3ULL,
                                 0x4d5a2da51de1aa47ULL,
                                 0xa0761d6478bd642fULL,
                                 0xe7037ed1a0b428dbULL,
                                 0x90ed1765281c388cULL,
                                 0xaaaaaaaaaaaaaaaaULL};

}  // namespace hash_detail

// Computes the 64-bit rapidhash of a contiguous byte range. The seed varies
// the output but is not a secret key: see the note on KeyedHashBytes() below.
inline uint64_t RapidHash(const void* data, size_t len, uint64_t seed = 0) {
  using hash_detail::kSecret;
  using hash_detail::RapidMix;
  using hash_detail::ReadLE32;
  using hash_detail::ReadLE64;

  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint64_t a = 0;
  uint64_t b = 0;
  size_t i = len;

  seed ^= RapidMix(seed ^ kSecret[2], kSecret[1]);

  if (len <= 16) {
    if (len >= 4) {
      // Mix length into seed for better distribution of
      // different-length inputs with shared prefixes.
      seed ^= len;
      if (len >= 8) {
        // 8-16 bytes: two 64-bit reads (overlapping from end).
        a = ReadLE64(p);
        b = ReadLE64(p + len - 8);
      } else {
        // 4-7 bytes: two 32-bit reads (overlapping from end).
        a = ReadLE32(p);
        b = ReadLE32(p + len - 4);
      }
    } else if (len > 0) {
      // 1-3 bytes: spread bytes across two values for mixing.
      a = (static_cast<uint64_t>(p[0]) << 45) | p[len - 1];
      b = p[len >> 1];
    }
  } else {
    if (len > 112) {
      // Process 112-byte chunks with seven parallel mix lanes.
      uint64_t see1 = seed;
      uint64_t see2 = seed;
      uint64_t see3 = seed;
      uint64_t see4 = seed;
      uint64_t see5 = seed;
      uint64_t see6 = seed;
      do {
        seed = RapidMix(ReadLE64(p) ^ kSecret[0], ReadLE64(p + 8) ^ seed);
        see1 = RapidMix(ReadLE64(p + 16) ^ kSecret[1], ReadLE64(p + 24) ^ see1);
        see2 = RapidMix(ReadLE64(p + 32) ^ kSecret[2], ReadLE64(p + 40) ^ see2);
        see3 = RapidMix(ReadLE64(p + 48) ^ kSecret[3], ReadLE64(p + 56) ^ see3);
        see4 = RapidMix(ReadLE64(p + 64) ^ kSecret[4], ReadLE64(p + 72) ^ see4);
        see5 = RapidMix(ReadLE64(p + 80) ^ kSecret[5], ReadLE64(p + 88) ^ see5);
        see6 =
            RapidMix(ReadLE64(p + 96) ^ kSecret[6], ReadLE64(p + 104) ^ see6);
        p += 112;
        i -= 112;
      } while (i > 112);
      seed ^= see1 ^ see2 ^ see3 ^ see4 ^ see5 ^ see6;
    }
    // Process the remaining 1-112 bytes in 16-byte steps. The last 16 bytes
    // are always covered by the (possibly overlapping) tail reads below.
    static constexpr uint64_t kTailSecrets[] = {
        kSecret[2], kSecret[2], kSecret[1], kSecret[1], kSecret[2], kSecret[1]};
    for (size_t n = 0; i > (n + 1) * 16; n++) {
      const uint8_t* q = p + n * 16;
      seed = RapidMix(ReadLE64(q) ^ kTailSecrets[n], ReadLE64(q + 8) ^ seed);
    }
    a = ReadLE64(p + i - 16) ^ i;
    b = ReadLE64(p + i - 8);
  }

  // Final mix. This uses the remaining length, not the total length.
  a ^= kSecret[1];
  b ^= seed;
  hash_detail::RapidMum(&a, &b);
  return RapidMix(a ^ kSecret[7], b ^ kSecret[1] ^ i);
}

// Hash a contiguous byte range for use in hash tables.
inline size_t HashBytes(const void* data, size_t len) {
  return static_cast<size_t>(RapidHash(data, len));
}

// HashBytes() is unkeyed and its constants are public, so inputs that
// collide can be computed offline. It must not be used for hash tables
// keyed by attacker-controlled data. Use KeyedHashBytes() with a secret,
// randomly generated SipHashKey for those instead.
struct SipHashKey {
  uint64_t k0;
  uint64_t k1;
};

namespace hash_detail {

inline uint64_t SipRotl(uint64_t x, int b) {
  return (x << b) | (x >> (64 - b));
}

inline void SipRound(uint64_t* v0, uint64_t* v1, uint64_t* v2, uint64_t* v3) {
  *v0 += *v1;
  *v1 = SipRotl(*v1, 13);
  *v1 ^= *v0;
  *v0 = SipRotl(*v0, 32);
  *v2 += *v3;
  *v3 = SipRotl(*v3, 16);
  *v3 ^= *v2;
  *v0 += *v3;
  *v3 = SipRotl(*v3, 21);
  *v3 ^= *v0;
  *v2 += *v1;
  *v1 = SipRotl(*v1, 17);
  *v1 ^= *v2;
  *v2 = SipRotl(*v2, 32);
}

// SipHash-c-d, with c compression rounds per 8 bytes of input and d
// finalization rounds. With a secret key it is a PRF, so a peer cannot
// construct colliding inputs. https://github.com/veorq/SipHash
template <int kCompressionRounds, int kFinalizationRounds>
inline uint64_t SipHash(const SipHashKey& key, const void* data, size_t len) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  uint64_t v0 = key.k0 ^ 0x736f6d6570736575ULL;
  uint64_t v1 = key.k1 ^ 0x646f72616e646f6dULL;
  uint64_t v2 = key.k0 ^ 0x6c7967656e657261ULL;
  uint64_t v3 = key.k1 ^ 0x7465646279746573ULL;

  const uint8_t* end = p + (len & ~static_cast<size_t>(7));
  for (; p != end; p += 8) {
    uint64_t m = ReadLE64(p);
    v3 ^= m;
    for (int i = 0; i < kCompressionRounds; i++) SipRound(&v0, &v1, &v2, &v3);
    v0 ^= m;
  }

  uint64_t b = static_cast<uint64_t>(len) << 56;
  switch (len & 7) {
    case 7:
      b |= static_cast<uint64_t>(p[6]) << 48;
      [[fallthrough]];
    case 6:
      b |= static_cast<uint64_t>(p[5]) << 40;
      [[fallthrough]];
    case 5:
      b |= static_cast<uint64_t>(p[4]) << 32;
      [[fallthrough]];
    case 4:
      b |= static_cast<uint64_t>(p[3]) << 24;
      [[fallthrough]];
    case 3:
      b |= static_cast<uint64_t>(p[2]) << 16;
      [[fallthrough]];
    case 2:
      b |= static_cast<uint64_t>(p[1]) << 8;
      [[fallthrough]];
    case 1:
      b |= static_cast<uint64_t>(p[0]);
      break;
    case 0:
      break;
  }

  v3 ^= b;
  for (int i = 0; i < kCompressionRounds; i++) SipRound(&v0, &v1, &v2, &v3);
  v0 ^= b;

  v2 ^= 0xff;
  for (int i = 0; i < kFinalizationRounds; i++) SipRound(&v0, &v1, &v2, &v3);
  return v0 ^ v1 ^ v2 ^ v3;
}

}  // namespace hash_detail

// The reduced-round variant used for hash tables by Rust's std and CPython.
inline uint64_t SipHash13(const SipHashKey& key, const void* data, size_t len) {
  return hash_detail::SipHash<1, 3>(key, data, len);
}

// The variant recommended by the authors of SipHash, and the usual default of
// other implementations. Slower than SipHash13(), so prefer that one for hash
// tables.
inline uint64_t SipHash24(const SipHashKey& key, const void* data, size_t len) {
  return hash_detail::SipHash<2, 4>(key, data, len);
}

// Returns a random key generated once per process. Use it for hash tables
// keyed by data that a remote peer chooses or influences.
const SipHashKey& GetPerProcessHashKey();

inline size_t KeyedHashBytes(const SipHashKey& key,
                             const void* data,
                             size_t len) {
  return static_cast<size_t>(SipHash13(key, data, len));
}

}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
