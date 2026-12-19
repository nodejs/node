// Copyright 2017 The Abseil Authors.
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

#include "absl/strings/match.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <string>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/internal/endian.h"
#include "absl/base/optimization.h"
#include "absl/numeric/bits.h"
#include "absl/strings/ascii.h"
#include "absl/strings/internal/memutil.h"
#include "absl/strings/internal/string_search.h"
#include "absl/strings/string_view.h"

namespace absl {
ABSL_NAMESPACE_BEGIN

bool EqualsIgnoreCase(absl::string_view piece1,
                      absl::string_view piece2) noexcept {
  return (piece1.size() == piece2.size() &&
          0 == absl::strings_internal::memcasecmp(piece1.data(), piece2.data(),
                                                  piece1.size()));
  // memcasecmp uses absl::ascii_tolower().
}

namespace {

// Substring search overview:
//
// A naive search can become quadratic (O(N * M)) on repetitive inputs such as
// searching for "aaa...ab" inside "aaa...aa", where nearly the entire pattern
// matches before failing near the end. At the same time, setting up tables or
// analysis upfront would slow down ordinary searches. To stay fast in the
// common case while guaranteeing O(N + M) worst-case time and O(1) extra space,
// case-sensitive and case-insensitive search each start with a lightweight fast
// path and converge onto a shared `FindBMH` -> `FindTwoWay` engine when needed:
//
//   * Case-sensitive fast path (`FindSubstringImpl`): Scans for the needle's
//     first byte with `std::char_traits<char>::find` and verifies matches
//     inline, escalating to `FindBMH` if false positives outpace forward
//     progress.
//   * Case-insensitive fast path (`StrContainsIgnoreCase`): Scans short inputs
//     directly without table setup and enters `FindBMH` directly for longer
//     inputs (since `std::char_traits<char>::find` is case-sensitive).
//   * Boyer-Moore-Horspool (`FindBMH`, shared): Builds a stack shift table to
//     skip ahead by checking the last byte of each window.
//   * Two-Way fallback (`FindTwoWay`, shared): Handles repetitive patterns
//     (e.g., "abab...cc...abab" inside "abab...") that stall `FindBMH`, using
//     Two-Way search (Crochemore & Perrin, 1991) to avoid unbounded re-reading.

// Normalizes a single byte for comparison: lowercases ASCII when `kIgnoreCase`
// is true, or returns the raw unsigned byte otherwise.
template <bool kIgnoreCase>
inline unsigned char CanonicalByte(char ch) noexcept {
  const unsigned char u = static_cast<unsigned char>(ch);
  if constexpr (kIgnoreCase) {
    return static_cast<unsigned char>(absl::ascii_tolower(u));
  } else {
    return u;
  }
}

// Compares two equal-length byte slices using case-insensitive or exact
// matching and returns true if they match.
template <bool kIgnoreCase>
inline bool SliceEquals(const char* a, const char* b, size_t len) noexcept {
  if (len == 0) return true;
  if constexpr (kIgnoreCase) {
    return EqualsIgnoreCase(absl::string_view(a, len),
                            absl::string_view(b, len));
  } else {
    return std::char_traits<char>::compare(a, b, len) == 0;
  }
}

// Compares the interior bytes of equal-length candidates whose first and last
// bytes already match, unrolling short needles to avoid variable-length
// comparisons. Both inputs must have at least `m` readable bytes.
inline bool MatchInterior(const char* a, const char* b, size_t m) noexcept {
  using Traits = std::char_traits<char>;
  assert(m >= 2);
  if (m == 2) return true;
  if (m == 3) return a[1] == b[1];
  if (m == 4) return Traits::compare(a + 1, b + 1, 2) == 0;
  // Intentionally overlaps the already-matched last byte when `m == 5`.
  if (m <= 6) return Traits::compare(a + 1, b + 1, 4) == 0;
  if (m <= 10) {
    return Traits::compare(a + 1, b + 1, 4) == 0 &&
           Traits::compare(a + m - 5, b + m - 5, 4) == 0;
  }
  return Traits::compare(a + 1, b + 1, m - 2) == 0;
}

struct MaximalSuffixResult {
  size_t start;
  size_t period;
};

// Scans `needle` once to find its lexicographically largest suffix (under
// normal or reversed byte order) and its period. Callers can invoke this twice
// (once in each byte order) to pick the later suffix start as the split point
// between `needle`'s left and right halves. Returns `{start, period}` where
// `start` (in [0, m)) is the starting index of that suffix and `period` is its
// smallest period.
template <bool kIgnoreCase, bool kReverseOrder>
MaximalSuffixResult MaximalSuffix(absl::string_view needle) noexcept {
  assert(needle.size() <= static_cast<size_t>(PTRDIFF_MAX));
  const ptrdiff_t m = static_cast<ptrdiff_t>(needle.size());
  const char* const ptr = needle.data();
  // `ms`: index just before the best suffix found so far (`needle[ms + 1..]`).
  // `j`: index just before the candidate suffix currently tested (`j > ms`).
  // `k`: 1-based offset comparing `needle[ms + k]` with `needle[j + k]`.
  // `p`: candidate period of the maximal suffix starting at `ms + 1`.
  ptrdiff_t ms = -1;
  ptrdiff_t j = 0;
  ptrdiff_t k = 1;
  ptrdiff_t p = 1;
  while (j + k < m) {
    const unsigned char a = CanonicalByte<kIgnoreCase>(ptr[j + k]);
    const unsigned char b = CanonicalByte<kIgnoreCase>(ptr[ms + k]);
    const bool less = kReverseOrder ? (a > b) : (a < b);
    if (less) {
      // Candidate `j` lost, so no suffix starting in `(ms, j + k]` can beat
      // `ms`; jump `j` past the mismatch and widen period `p = j - ms`.
      j += k;
      k = 1;
      p = j - ms;
    } else if (a == b) {
      if (k != p) {
        ++k;
      } else {
        // Matched a full period `p`; advance `j` by `p` and restart `k`.
        j += p;
        k = 1;
      }
    } else {
      // Candidate `j` beat `ms`; promote it and restart period measurement.
      ms = j;
      j = ms + 1;
      k = 1;
      p = 1;
    }
  }
  return {static_cast<size_t>(ms + 1), static_cast<size_t>(p)};
}

struct CriticalSplit {
  size_t split;
  size_t period;
};

// Splits `needle` at a "critical factorization" point `c`, a boundary between
// `u = needle[0..c)` and `v = needle[c..m)` where no shorter repetition can
// straddle `c` without being a global period of the whole `needle` (found by
// taking the later maximal suffix across normal and reversed byte orders).
// Returns `{c, period}`, where `period` is the repeating period of `v` (and
// thus `needle`'s smallest global period whenever `u` repeats at `period`).
template <bool kIgnoreCase>
inline CriticalSplit CriticalFactorization(absl::string_view needle) noexcept {
  const MaximalSuffixResult s1 = MaximalSuffix<kIgnoreCase, false>(needle);
  const MaximalSuffixResult s2 = MaximalSuffix<kIgnoreCase, true>(needle);
  const MaximalSuffixResult best = s1.start > s2.start ? s1 : s2;
  return {best.start, best.period};
}

// Fallback from `FindBMH` when partial matches trigger adversarial quadratic
// behavior. Uses Two-Way substring search (Crochemore & Perrin, 1991)
// to guarantee O(N + M) worst-case time and O(1) space by splitting `needle`
// into left and right halves, scanning the right half outward from the split,
// verifying the left half, and remembering matched prefix overlap across
// shifts—while still reusing `FindBMH`'s `shift` table to skip windows.
// Returns the starting index of the first match in `haystack`, or
// `absl::string_view::npos` if not found.
//
// Preconditions:
//   * `haystack.size() >= needle.size()` and `needle.size() >= 3`.
//   * `default_shift > 0`.
//   * `shift` is a valid Horspool shift table for `needle` (under
//     `CanonicalByte<kIgnoreCase>`) with `shift[b] <= default_shift` for all
//     `b` (required for `max_3_shifts` bounds safety) and `shift[b] == 0` iff
//     `b` matches `needle.back()` (required because the right-half scan skips
//     index `m - 1`).
template <bool kIgnoreCase>
ABSL_ATTRIBUTE_NOINLINE size_t FindTwoWay(absl::string_view haystack,
                                          absl::string_view needle,
                                          const std::array<uint8_t, 256>& shift,
                                          uint8_t default_shift) noexcept {
  assert(haystack.size() >= needle.size());
  assert(needle.size() >= 3);
  assert(default_shift > 0);
  const size_t n = haystack.size();
  const size_t m = needle.size();
  const char* const hay_ptr = haystack.data();
  const char* const needle_ptr = needle.data();
  const char* const hay_last = hay_ptr + m - 1;
  const size_t limit = n - m;

  // Split `needle` at its critical factorization `c` into `u = needle[0..c)`
  // and `v = needle[c..m)`, where `period` is the smallest period of `v`.
  const CriticalSplit factor = CriticalFactorization<kIgnoreCase>(needle);
  const size_t c = factor.split;
  const size_t period = factor.period;

  // If `u` matches `needle[period .. period + c)`, `period` is a global period
  // of `needle`: after a left-half mismatch we can shift by `period` and
  // memorize `m - period` overlapping prefix bytes. Otherwise any match after a
  // left-half mismatch must skip past `max(c, m - c) + 1` with `memory = 0`.
  const bool periodic =
      SliceEquals<kIgnoreCase>(needle_ptr, needle_ptr + period, c);
  const size_t tw_shift = periodic ? period : (std::max)(c, m - c) + 1;

  // Reserve 3 maximal Horspool shifts before `limit` so the 3-step unrolled
  // skip loop stays in bounds without per-step checks.
  const size_t max_3_shifts = 3 * size_t{default_shift};
  const bool has_fast_limit = limit >= max_3_shifts;
  const size_t fast_limit = has_fast_limit ? limit - max_3_shifts : 0;

  size_t memory = 0;
  size_t j = 0;
  while (j <= limit) {
    // Only run the unrolled Horspool loop when `memory == 0` (no memorized
    // prefix to preserve). Because `shift[needle.back()] == 0`, landing on a
    // matching last byte adds 0 and parks `j` until the 3-step block exits.
    if (memory == 0 && has_fast_limit && j <= fast_limit) {
      uint8_t k;
      do {
        j += shift[static_cast<unsigned char>(hay_last[j])];
        j += shift[static_cast<unsigned char>(hay_last[j])];
        k = shift[static_cast<unsigned char>(hay_last[j])];
        if (k == 0) break;
        j += k;
      } while (j <= fast_limit);
    }
    size_t skip = shift[static_cast<unsigned char>(hay_last[j])];
    if (skip > 0) {
      // When `memory > 0`, `needle` has period `tw_shift = m - memory` and
      // `hay[j..j+memory) == needle[0..memory)`. For any valid alignment at
      // `j + d` (`0 < d < memory`), `hay[j + memory - 1]` equals both
      // `needle[memory - 1]` (memorized prefix) and `needle[memory - 1 - d]`
      // (alignment at `j + d`); applying period `tw_shift` to both gives
      // `needle[m - 1 - d] == needle[m - 1]`, and the alignment gives
      // `hay[j + m - 1] == needle[m - 1 - d] == needle[m - 1]`, contradicting
      // `skip > 0`. Thus jumping by `max(skip, memory)` is safe and pays for
      // resetting `memory`.
      skip = (std::max)(skip, memory);
      memory = 0;
      j += skip;
      continue;
    }

    // Right-most byte (`m - 1`) matched; scan right part
    // `[max(c, memory), m - 1)`.
    size_t i = (std::max)(c, memory);
    if constexpr (!kIgnoreCase) {
      // Scan 8 bytes at a time; `countr_zero(diff) >> 3` locates the first
      // differing byte offset within the differing 64-bit word.
      while (i + 8 <= m - 1) {
        const uint64_t diff = absl::little_endian::Load64(needle_ptr + i) ^
                              absl::little_endian::Load64(hay_ptr + j + i);
        if (diff != 0) {
          i += static_cast<size_t>(absl::countr_zero(diff) >> 3);
          break;
        }
        i += 8;
      }
    }
    while (i < m - 1 && CanonicalByte<kIgnoreCase>(needle_ptr[i]) ==
                            CanonicalByte<kIgnoreCase>(hay_ptr[j + i])) {
      ++i;
    }
    if (i < m - 1) {
      // Because no shorter repetition can straddle the split `c`, mismatching
      // at `i` rules out alignments in `(j, j + i - c]`, so shift past them
      // and drop `memory`.
      j += i - c + 1;
      memory = 0;
      continue;
    }

    // Right part matched. Bytes `[0, memory)` are already known to match from
    // the previous periodic shift, so only check `[memory, c)`.
    if (c <= memory ||
        SliceEquals<kIgnoreCase>(needle_ptr + memory, hay_ptr + j + memory,
                                 c - memory)) {
      return j;
    }
    // Left part mismatched; shift by `tw_shift` and retain overlapping matched
    // prefix bytes when `needle` is periodic.
    j += tw_shift;
    if (periodic) {
      memory = m - tw_shift;
    }
  }
  return absl::string_view::npos;
}

// Boyer-Moore-Horspool search used directly by `StrContainsIgnoreCase` for
// longer inputs and by `FindSubstringImpl` after escalation. Builds a shift
// table with a 0-sentinel skip loop so non-matching end characters advance
// quickly, and escalates to `FindTwoWay` once failed interior comparisons
// accumulate. Returns the starting index of the first match in `haystack`, or
// `absl::string_view::npos` if not found.
//
// Preconditions: `haystack.size() >= needle.size()` and `needle.size() >= 3`.
//
// Marked `ABSL_ATTRIBUTE_NOINLINE` so fast-path callers never pay the 256-byte
// stack frame allocation for the shift table.
template <bool kIgnoreCase>
ABSL_ATTRIBUTE_NOINLINE size_t FindBMH(absl::string_view haystack,
                                       absl::string_view needle) noexcept {
  assert(haystack.size() >= needle.size());
  assert(needle.size() >= 3);
  const size_t n = haystack.size();
  const size_t m = needle.size();
  const char* const hay_ptr = haystack.data();
  const char* const needle_ptr = needle.data();

  // Initialize the 256-entry shift table.
  // Cap shifts at 255 so the table fits in 256 bytes (4 cache lines) on the
  // stack, uses scale-1 byte loads in the inner loop, and scans at most 254
  // needle bytes. Any character occurring only earlier in `needle` has distance
  // >= 255 from the end, so shifting by 255 never skips a valid alignment.
  constexpr size_t kMaxShift = 255;
  const uint8_t default_shift = static_cast<uint8_t>((std::min)(m, kMaxShift));
  std::array<uint8_t, 256> shift;
  absl::c_fill(shift, default_shift);

  // Only the last `min(m - 1, 254)` interior bytes have shift < 255. Scanning
  // left-to-right overwrites duplicates so each byte retains its rightmost
  // distance from the end (`m - 1 - i`, excluding index `m - 1`).
  const size_t scan_start = m - 1 - (std::min)(m - 1, kMaxShift - 1);
  for (size_t i = scan_start; i < m - 1; ++i) {
    const unsigned char c = static_cast<unsigned char>(needle_ptr[i]);
    const uint8_t dist = static_cast<uint8_t>(m - 1 - i);
    if constexpr (kIgnoreCase) {
      shift[static_cast<unsigned char>(absl::ascii_tolower(c))] = dist;
      shift[static_cast<unsigned char>(absl::ascii_toupper(c))] = dist;
    } else {
      shift[c] = dist;
    }
  }

  // Save the Horspool shift for the right-most needle byte (>= 1), then set its
  // table entry (or both case variants) to 0 as a sentinel. This lets the inner
  // skip loop check for a candidate match and look up the shift distance in a
  // single table access, with no per-byte `ascii_tolower` calls.
  const unsigned char last_needle =
      static_cast<unsigned char>(needle_ptr[m - 1]);
  uint8_t skip;
  if constexpr (kIgnoreCase) {
    const unsigned char lower_last =
        static_cast<unsigned char>(absl::ascii_tolower(last_needle));
    const unsigned char upper_last =
        static_cast<unsigned char>(absl::ascii_toupper(last_needle));
    skip = shift[lower_last];
    shift[lower_last] = 0;
    shift[upper_last] = 0;
  } else {
    skip = shift[last_needle];
    shift[last_needle] = 0;
  }

  const unsigned char first_needle = CanonicalByte<kIgnoreCase>(needle_ptr[0]);

  // Search loop across candidate window offsets.
  // Reserve 3 maximal shifts before `limit` so the 3-step unrolled skip loop
  // stays within `[0, limit]`.
  const char* const hay_last = hay_ptr + m - 1;
  const size_t limit = n - m;
  const size_t max_3_shifts = 3 * size_t{default_shift};
  const bool has_fast_limit = limit >= max_3_shifts;
  const size_t fast_limit = has_fast_limit ? limit - max_3_shifts : 0;

  size_t failed_interior_bytes = 0;
  size_t pos = 0;
  while (pos <= limit) {
    uint8_t k;
    if (has_fast_limit && pos <= fast_limit) {
      // Unrolled skip loop: because `shift` is 0 on `last_needle`, adding 0
      // keeps `pos` parked on a candidate match until the 3-step block exits.
      do {
        pos += shift[static_cast<unsigned char>(hay_last[pos])];
        pos += shift[static_cast<unsigned char>(hay_last[pos])];
        k = shift[static_cast<unsigned char>(hay_last[pos])];
        if (k == 0) break;
        pos += k;
      } while (pos <= fast_limit);
      // If the loop exited via `pos > fast_limit` rather than `k == 0`, `k`
      // still holds the previous step's shift; re-read at the final `pos`.
      if (k != 0) {
        k = shift[static_cast<unsigned char>(hay_last[pos])];
      }
    } else {
      k = shift[static_cast<unsigned char>(hay_last[pos])];
    }
    if (k != 0) {
      pos += k;
      continue;
    }

    // Right-most byte matched; pre-filter on first byte, then compare interior.
    // Loop directly while `pos + skip` continues to land on `last_needle` so
    // runs of `last_needle` advance with constant stride `skip` without
    // re-entering the 3-load unrolled skip block.
    do {
      if (CanonicalByte<kIgnoreCase>(hay_ptr[pos]) == first_needle) {
        if (SliceEquals<kIgnoreCase>(hay_ptr + pos + 1, needle_ptr + 1,
                                     m - 2)) {
          return pos;
        }
        // Bound BMH's worst-case quadratic behavior: after 256 bytes of failed
        // interior matches, hand the remaining suffix and `shift` table off to
        // O(N + M) Two-Way search.
        failed_interior_bytes += m - 2;
        if (failed_interior_bytes >= 256) {
          pos += skip;
          if (pos > limit) {
            return absl::string_view::npos;
          }
          const size_t rel = FindTwoWay<kIgnoreCase>(
              haystack.substr(pos), needle, shift, default_shift);
          return rel == absl::string_view::npos ? rel : pos + rel;
        }
      }

      pos += skip;
    } while (pos <= limit &&
             shift[static_cast<unsigned char>(hay_last[pos])] == 0);
  }
  return absl::string_view::npos;
}

}  // namespace

namespace strings_internal {

// Finds the shortest repeating period `p <= needle.size() / 2` (or 0 if none)
// via critical factorization: the right half's period is the smallest global
// period whenever the left half repeats at that same period.
size_t ComputeShortPeriod(absl::string_view needle) noexcept {
  const size_t m = needle.size();
  if (m < 2) return 0;
  const CriticalSplit factor = CriticalFactorization<false>(needle);
  if (factor.period <= m / 2 &&
      SliceEquals<false>(needle.data(), needle.data() + factor.period,
                         factor.split)) {
    return factor.period;
  }
  return 0;
}

// Fast-path case-sensitive substring search. Scans with
// `std::char_traits<char>::find` on `needle[0]`, verifies `needle.back()`
// before comparing the middle, and escalates through a one-shot
// `std::char_traits<char>::find` on `needle.back()` to `FindBMH` when
// false-positive comparisons outpace forward progress. Returns the starting
// index of the first match in `haystack`, or `absl::string_view::npos` if not
// found.
//
// Preconditions: `needle.size() >= 2` and `haystack.size() > needle.size()`.
size_t FindSubstringImpl(absl::string_view haystack,
                         absl::string_view needle) noexcept {
  assert(needle.size() >= 2);
  assert(haystack.size() > needle.size());
  assert(haystack.size() <= static_cast<size_t>(PTRDIFF_MAX));
  const char first_needle = needle[0];
  const char last_needle = needle.back();
  const char* const hay_last = haystack.data() + needle.size() - 1;
  const size_t limit = haystack.size() - needle.size();

  // Track wasted comparison work against forward progress, weighting per-hit
  // overhead higher for longer needles where BMH skips pay off sooner and
  // skipping escalation for 2-byte needles.
  constexpr size_t kEscalateBudget = 256;
  constexpr size_t kEscalateMinRemaining = 256;
  constexpr size_t kEscalateLongNeedle = 64;
  const size_t hit_cost =
      needle.size() >= 32 ? 64 : (needle.size() == 2 ? 0 : 8);
  size_t wasted_work = 0;
  size_t pos = 0;
  while (pos <= limit) {
    const char* match_first = std::char_traits<char>::find(
        haystack.data() + pos, limit - pos + 1, first_needle);
    if (match_first == nullptr) {
      return absl::string_view::npos;
    }
    assert(match_first >= haystack.data() + pos);
    const size_t match_pos = static_cast<size_t>(match_first - haystack.data());
    assert(match_pos <= limit);
    if (hay_last[match_pos] == last_needle) {
      if (MatchInterior(haystack.data() + match_pos, needle.data(),
                        needle.size())) {
        return match_pos;
      }
      wasted_work += needle.size();
    }
    wasted_work += hit_cost;

    pos = match_pos + 1;
    // Escalate once wasted work outpaces forward progress and enough text
    // remains to amortize BMH setup: probe the last byte once to jump to the
    // next viable window, returning early if none remains.
    if (ABSL_PREDICT_FALSE(wasted_work > match_pos + kEscalateBudget) &&
        needle.size() >= 3 &&
        (limit - match_pos >= kEscalateMinRemaining ||
         needle.size() >= kEscalateLongNeedle)) {
      if (pos > limit) {
        return absl::string_view::npos;
      }
      const char* match_last = std::char_traits<char>::find(
          hay_last + pos, limit - match_pos, last_needle);
      if (match_last == nullptr) {
        return absl::string_view::npos;
      }
      assert(match_last >= hay_last + pos);
      pos = static_cast<size_t>(match_last - hay_last);
      assert(pos <= limit);
      // If the probe jumped close to the end, reset the work counter and finish
      // with the lightweight scan instead of building a BMH table.
      if (pos == limit || (limit - pos < kEscalateMinRemaining &&
                           needle.size() < kEscalateLongNeedle)) {
        wasted_work = 0;
        continue;
      }
      const size_t rel = FindBMH<false>(haystack.substr(pos), needle);
      return rel == absl::string_view::npos ? rel : pos + rel;
    }
  }
  return absl::string_view::npos;
}

}  // namespace strings_internal

bool StrContainsIgnoreCase(absl::string_view haystack,
                           absl::string_view needle) noexcept {
  const size_t n = haystack.size();
  const size_t m = needle.size();
  if (m == 0) return true;
  if (n < m) return false;
  if (m == 1) return StrContainsIgnoreCase(haystack, needle[0]);

  // For short haystacks (n < 256) or small needles (m == 2), avoid the
  // initialization overhead of a 256-entry shift table. Instead, use a fast
  // first-and-last character prefilter before inspecting interior bytes.
  if (n < 256 || m == 2) {
    const char first_needle =
        absl::ascii_tolower(static_cast<unsigned char>(needle[0]));
    const char last_needle =
        absl::ascii_tolower(static_cast<unsigned char>(needle[m - 1]));

    for (size_t pos = 0; pos <= n - m; ++pos) {
      const unsigned char first_hay = static_cast<unsigned char>(haystack[pos]);
      if (absl::ascii_tolower(first_hay) != first_needle) continue;

      const unsigned char last_hay =
          static_cast<unsigned char>(haystack[pos + m - 1]);
      if (absl::ascii_tolower(last_hay) != last_needle) continue;

      if (m == 2 || EqualsIgnoreCase(haystack.substr(pos + 1, m - 2),
                                     needle.substr(1, m - 2))) {
        return true;
      }
    }
    return false;
  }

  return FindBMH<true>(haystack, needle) != absl::string_view::npos;
}

bool StrContainsIgnoreCase(absl::string_view haystack,
                           char needle) noexcept {
  char upper_needle = absl::ascii_toupper(static_cast<unsigned char>(needle));
  char lower_needle = absl::ascii_tolower(static_cast<unsigned char>(needle));
  if (upper_needle == lower_needle) {
    return StrContains(haystack, needle);
  }
  if (haystack.size() < 64) {
    for (char c : haystack) {
      if (c == lower_needle || c == upper_needle) return true;
    }
    return false;
  }
  const char both_cstr[3] = {lower_needle, upper_needle, '\0'};
  return haystack.find_first_of(both_cstr) != absl::string_view::npos;
}

bool StartsWithIgnoreCase(absl::string_view text,
                          absl::string_view prefix) noexcept {
  return (text.size() >= prefix.size()) &&
         EqualsIgnoreCase(text.substr(0, prefix.size()), prefix);
}

bool EndsWithIgnoreCase(absl::string_view text,
                        absl::string_view suffix) noexcept {
  return (text.size() >= suffix.size()) &&
         EqualsIgnoreCase(text.substr(text.size() - suffix.size()), suffix);
}

absl::string_view FindLongestCommonPrefix(absl::string_view a,
                                          absl::string_view b) {
  const absl::string_view::size_type limit = std::min(a.size(), b.size());
  const char* const pa = a.data();
  const char* const pb = b.data();
  absl::string_view::size_type count = (unsigned) 0;

  if (ABSL_PREDICT_FALSE(limit < 8)) {
    while (ABSL_PREDICT_TRUE(count + 2 <= limit)) {
      uint16_t xor_bytes = absl::little_endian::Load16(pa + count) ^
                           absl::little_endian::Load16(pb + count);
      if (ABSL_PREDICT_FALSE(xor_bytes != 0)) {
        if (ABSL_PREDICT_TRUE((xor_bytes & 0xff) == 0)) ++count;
        return absl::string_view(pa, count);
      }
      count += 2;
    }
    if (ABSL_PREDICT_TRUE(count != limit)) {
      if (ABSL_PREDICT_TRUE(pa[count] == pb[count])) ++count;
    }
    return absl::string_view(pa, count);
  }

  do {
    uint64_t xor_bytes = absl::little_endian::Load64(pa + count) ^
                         absl::little_endian::Load64(pb + count);
    if (ABSL_PREDICT_FALSE(xor_bytes != 0)) {
      count += static_cast<uint64_t>(absl::countr_zero(xor_bytes) >> 3);
      return absl::string_view(pa, count);
    }
    count += 8;
  } while (ABSL_PREDICT_TRUE(count + 8 < limit));

  count = limit - 8;
  uint64_t xor_bytes = absl::little_endian::Load64(pa + count) ^
                       absl::little_endian::Load64(pb + count);
  if (ABSL_PREDICT_TRUE(xor_bytes != 0)) {
    count += static_cast<uint64_t>(absl::countr_zero(xor_bytes) >> 3);
    return absl::string_view(pa, count);
  }
  return absl::string_view(pa, limit);
}

absl::string_view FindLongestCommonSuffix(absl::string_view a,
                                          absl::string_view b) {
  const absl::string_view::size_type limit = std::min(a.size(), b.size());
  if (limit == 0) return absl::string_view();

  const char* pa = a.data() + a.size() - 1;
  const char* pb = b.data() + b.size() - 1;
  absl::string_view::size_type count = (unsigned) 0;
  while (count < limit && *pa == *pb) {
    --pa;
    --pb;
    ++count;
  }

  return absl::string_view(++pa, count);
}

ABSL_NAMESPACE_END
}  // namespace absl
