//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of inline_memmem.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_MEMMEM_H
#define LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_MEMMEM_H

#include "hdr/types/size_t.h"
#include "src/__support/CPP/algorithm.h"     // cpp::max
#include "src/__support/CPP/span.h"          // cpp::span
#include "src/__support/macros/attributes.h" // LIBC_INLINE
#include "src/__support/macros/config.h"     // LIBC_NAMESPACE_DECL

namespace LIBC_NAMESPACE_DECL {
namespace internal {

struct MaximalSuffix {
  size_t index;
  size_t period;
};

// Finds the lexicographically largest suffix of `needle` under `comp` (or the
// reversed order when `Reverse` is true) and its smallest period. Taking the
// later split from both orderings gives a critical factorization of `needle`,
// where the local period at the split equals the global period of `needle`.
template <bool Reverse, typename Comp>
LIBC_INLINE constexpr MaximalSuffix
maximal_suffix(cpp::span<const unsigned char> needle, const Comp &comp) {
  size_t max_suffix = 0;
  size_t candidate = 1;
  size_t offset = 0;
  size_t period = 1;

  while (candidate + offset < needle.size()) {
    unsigned char cand_ch = needle[candidate + offset];
    unsigned char max_ch = needle[max_suffix + offset];
    int cmp = Reverse ? comp(max_ch, cand_ch) : comp(cand_ch, max_ch);

    if (cmp < 0) {
      // Candidate is smaller; skip past it and extend the current period.
      candidate += offset + 1;
      offset = 0;
      period = candidate - max_suffix;
    } else if (cmp == 0) {
      if (offset + 1 != period) {
        ++offset;
      } else {
        // Completed one full period; advance to the next repetition.
        candidate += period;
        offset = 0;
      }
    } else {
      // Candidate is larger; it becomes the new maximal suffix.
      max_suffix = candidate;
      candidate = max_suffix + 1;
      offset = 0;
      period = 1;
    }
  }

  return {max_suffix, period};
}

template <typename Comp>
LIBC_INLINE constexpr bool bytes_equal(cpp::span<const unsigned char> lhs,
                                       cpp::span<const unsigned char> rhs,
                                       const Comp &comp) {
  if (lhs.size() != rhs.size())
    return false;
  for (size_t i = 0; i < lhs.size(); ++i) {
    if (comp(lhs[i], rhs[i]) != 0)
      return false;
  }
  return true;
}

// `u` repeats at `period`, so `period` is the global period of `needle`.
// Track `memory` (already-matched prefix bytes) to avoid re-scanning.
template <typename Comp>
LIBC_INLINE constexpr void *
two_way_search_periodic(cpp::span<const unsigned char> haystack,
                        cpp::span<const unsigned char> needle, size_t split,
                        size_t period, const Comp &comp) {
  size_t max_pos = haystack.size() - needle.size();
  size_t pos = 0;
  size_t memory = 0;
  while (pos <= max_pos) {
    size_t right = cpp::max(split, memory);
    while (right < needle.size() &&
           comp(haystack[pos + right], needle[right]) == 0)
      ++right;
    if (right < needle.size()) {
      pos += right - split + 1;
      memory = 0;
      continue;
    }

    size_t left = split;
    while (left > memory &&
           comp(haystack[pos + left - 1], needle[left - 1]) == 0)
      --left;
    if (left <= memory)
      return const_cast<unsigned char *>(haystack.data() + pos);
    pos += period;
    memory = needle.size() - period;
  }
  return nullptr;
}

// `period` does not extend to `u`, so the global period of `needle` is
// strictly greater than max(|u|, |v|); no `memory` tracking is needed.
template <typename Comp>
LIBC_INLINE constexpr void *
two_way_search_non_periodic(cpp::span<const unsigned char> haystack,
                            cpp::span<const unsigned char> needle, size_t split,
                            const Comp &comp) {
  size_t max_pos = haystack.size() - needle.size();
  size_t step = cpp::max(split, needle.size() - split) + 1;
  size_t pos = 0;
  while (pos <= max_pos) {
    size_t right = split;
    while (right < needle.size() &&
           comp(haystack[pos + right], needle[right]) == 0)
      ++right;
    if (right < needle.size()) {
      pos += right - split + 1;
      continue;
    }

    size_t left = split;
    while (left > 0 && comp(haystack[pos + left - 1], needle[left - 1]) == 0)
      --left;
    if (left == 0)
      return const_cast<unsigned char *>(haystack.data() + pos);
    pos += step;
  }
  return nullptr;
}

} // namespace internal

// Two-Way string matching (Crochemore & Perrin, 1991): worst-case O(n + m)
// time and O(1) space. `comp` must define a three-way total preorder (< 0,
// == 0, > 0).
//
// The needle is split at a critical factorization `needle = u + v` (`split` =
// |u|). At each alignment, `v` is matched left-to-right and then `u` is matched
// right-to-left. A mismatch in `v` skips past the matched prefix of `v`; a
// mismatch in `u` skips by `needle`'s period (or a safe lower bound on it when
// `u` does not share `v`'s period).
// TODO: Consider a fast path for short needles (e.g., Horspool / pair-hash)
// or SIMD/memchr acceleration.
template <typename Comp>
LIBC_INLINE constexpr void *
inline_memmem(const void *haystack, size_t haystack_len, const void *needle,
              size_t needle_len, const Comp &comp) {
  cpp::span<const unsigned char> haystack_span(
      static_cast<const unsigned char *>(haystack), haystack_len);
  cpp::span<const unsigned char> needle_span(
      static_cast<const unsigned char *>(needle), needle_len);

  if (needle_span.empty())
    return const_cast<void *>(haystack);

  if (needle_span.size() > haystack_span.size())
    return nullptr;

  if (needle_span.size() == 1) {
    for (size_t i = 0; i < haystack_span.size(); ++i) {
      if (comp(haystack_span[i], needle_span[0]) == 0)
        return const_cast<unsigned char *>(haystack_span.data() + i);
    }
    return nullptr;
  }

  internal::MaximalSuffix normal =
      internal::maximal_suffix</*Reverse=*/false>(needle_span, comp);
  internal::MaximalSuffix reversed =
      internal::maximal_suffix</*Reverse=*/true>(needle_span, comp);
  internal::MaximalSuffix critical =
      (normal.index >= reversed.index) ? normal : reversed;

  size_t split = critical.index;
  size_t period = critical.period;

  if (internal::bytes_equal(needle_span.first(split),
                            needle_span.subspan(period, split), comp))
    return internal::two_way_search_periodic(haystack_span, needle_span, split,
                                             period, comp);

  return internal::two_way_search_non_periodic(haystack_span, needle_span,
                                               split, comp);
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_MEMMEM_H
