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

#ifndef ABSL_RANDOM_INTERNAL_CHACHA_IMPL_H_
#define ABSL_RANDOM_INTERNAL_CHACHA_IMPL_H_

// Internal ChaCha primitives and Fast-Key-Erasure helpers backing the Abseil
// entropy pool. Uses DJB's original ChaCha state layout (64-bit little-endian
// block counter in words 12..13 and 64-bit nonce in words 14..15, rather than
// RFC 8439's 32-bit counter + 96-bit nonce). Requires no cryptographic library
// dependencies; SIMD kernels and runtime CPU dispatch live in chacha_impl.cc.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "absl/base/config.h"
#include "absl/types/span.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace random_internal {
namespace chacha_internal {

inline constexpr size_t kKeyWords = 8;
inline constexpr size_t kKeyBytes = 4 * kKeyWords;
inline constexpr size_t kNonceWords = 2;
inline constexpr size_t kBlockWords = 16;
inline constexpr size_t kBlockBytes = 4 * kBlockWords;

// Scrubs `size` bytes at `data` without permitting dead-store elimination.
inline void WipeBytes(void* data, size_t size) noexcept {
  if (size == 0) return;
#if defined(__GNUC__) || defined(__clang__)
  std::memset(data, 0, size);
  // NOLINTNEXTLINE
  __asm__ __volatile__("" : : "r"(data) : "memory");
#else
  volatile unsigned char* p = static_cast<volatile unsigned char*>(data);
  while (size-- > 0) *p++ = 0;
#endif
}

// Writes the keystream bytes of blocks [counter, counter + num_blocks) into
// `out`, where `num_blocks = out.size() / kBlockBytes`. Uses DJB's 64-bit
// counter + 64-bit nonce state layout (words 12..13 = counter, words 14..15 =
// nonce). `out.size()` must be a multiple of kBlockBytes, and `rounds` must be
// a positive even number. Uses the fastest implementation which the CPU
// supports.
void GenerateBlocks(const uint32_t (&key)[kKeyWords],
                    const uint32_t (&nonce)[kNonceWords], uint64_t counter,
                    size_t rounds, absl::Span<unsigned char> out);

// Bernstein Fast-Key-Erasure refill: writes `storage.size() / kBlockBytes`
// (>= 1) blocks under (`key`, counter = 0..num_blocks-1, nonce = 0) into
// `storage`, replaces `key` with `storage[0..kKeyBytes)`, and wipes
// `storage[0..kKeyBytes)`. `storage.size()` must be a positive multiple of
// kBlockBytes, and `rounds` must be a positive even number.
void FkeRefillAndRekey(uint32_t (&key)[kKeyWords], size_t rounds,
                       absl::Span<unsigned char> storage);

// An implementation of GenerateBlocks(). All implementations produce the same
// output.
struct Implementation {
  const char* name;
  // The number of blocks computed in parallel.
  size_t parallel_blocks;
  void (*generate_blocks)(const uint32_t (&key)[kKeyWords],
                          const uint32_t (&nonce)[kNonceWords],
                          uint64_t counter, size_t rounds, size_t num_blocks,
                          unsigned char* out);
};

// Returns the implementations which were compiled in and which the CPU
// supports, fastest first. GenerateBlocks() uses front(), and back() is the
// portable scalar reference. Exposed for tests.
absl::Span<const Implementation> SupportedImplementations();

}  // namespace chacha_internal
}  // namespace random_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // ABSL_RANDOM_INTERNAL_CHACHA_IMPL_H_
