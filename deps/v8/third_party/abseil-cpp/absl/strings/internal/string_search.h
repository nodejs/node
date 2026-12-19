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

#ifndef ABSL_STRINGS_INTERNAL_STRING_SEARCH_H_
#define ABSL_STRINGS_INTERNAL_STRING_SEARCH_H_

#include <cstddef>

#include "absl/base/config.h"
#include "absl/strings/string_view.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace strings_internal {

// Returns the smallest period `p` of `needle` (`needle[i] == needle[i + p]` for
// all valid `i`) if `p <= needle.size() / 2`, or 0 otherwise. Runs in
// O(needle.size()) time and O(1) space. Defined in `match.cc` to share the
// internal critical factorization implementation.
size_t ComputeShortPeriod(absl::string_view needle) noexcept;

// Worst-case O(N + M) substring search for `needle.size() >= 2` and
// `haystack.size() > needle.size()`. Defined in `match.cc` so case-sensitive
// and case-insensitive search share the internal BMH/Two-Way implementation.
size_t FindSubstringImpl(absl::string_view haystack,
                         absl::string_view needle) noexcept;

// Worst-case O(N + M) substring search, matching `haystack.find(needle, pos)`.
inline size_t FindSubstring(absl::string_view haystack,
                            absl::string_view needle, size_t pos = 0) noexcept {
  if (pos > haystack.size()) return absl::string_view::npos;
  if (needle.size() <= 1) {
    return needle.empty() ? pos : haystack.find(needle[0], pos);
  }
  const size_t rem = haystack.size() - pos;
  if (rem <= needle.size()) {
    return (rem == needle.size() && haystack.substr(pos, rem) == needle)
               ? pos
               : absl::string_view::npos;
  }
  const size_t rel = FindSubstringImpl(haystack.substr(pos, rem), needle);
  return rel == absl::string_view::npos ? rel : pos + rel;
}

}  // namespace strings_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // ABSL_STRINGS_INTERNAL_STRING_SEARCH_H_
