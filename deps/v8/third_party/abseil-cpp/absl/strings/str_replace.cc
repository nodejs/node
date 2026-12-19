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

#include "absl/strings/str_replace.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/config.h"
#include "absl/base/nullability.h"
#include "absl/strings/internal/string_search.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace strings_internal {
namespace {

constexpr size_t kLongPatternThreshold = 64;

struct ActiveSubstitution {
  ViableSubstitution sub;
  size_t short_period = 0;
  bool period_computed = false;
};

// Advances `entry.sub.offset` (known to be a valid match < `pos`) to the first
// occurrence of `entry.sub.old` at or after `pos` in amortized O(1) time per
// byte advanced, even when `entry.sub.old` overlaps itself periodically.
size_t FindNextAfterOverlap(absl::string_view s, ActiveSubstitution& entry,
                            size_t pos) noexcept {
  assert(entry.sub.offset < pos);
  assert(entry.sub.offset + entry.sub.old.size() <= s.size());
  const absl::string_view old = entry.sub.old;
  const size_t m = old.size();
  // Short patterns do at most O(64) re-scan work per replaced byte, so a direct
  // search suffices.
  if (m <= kLongPatternThreshold) {
    return FindSubstring(s, old, pos);
  }
  if (!entry.period_computed) {
    entry.short_period = ComputeShortPeriod(old);
    entry.period_computed = true;
  }
  const size_t p = entry.short_period;
  size_t last = entry.sub.offset;
  // Without a short period <= `m / 2`, no occurrence can overlap `last` within
  // `m / 2` bytes, so jump straight past `last + m / 2`.
  if (p == 0) {
    return FindSubstring(s, old, (std::max)(pos, last + m / 2 + 1));
  }
  // When `pos` still lies inside the periodic overlap window of `last`, each
  // `p`-byte shift preserves the matched `(m - p)`-byte prefix. Only check the
  // `p` newly exposed trailing bytes against `old[m - p .. m)`.
  if (pos <= last + m - p) {
    while (last < pos) {
      if (p > s.size() - last - m) {
        return absl::string_view::npos;
      }
      if (std::char_traits<char>::compare(s.data() + last + m,
                                          old.data() + m - p, p) != 0) {
        return FindSubstring(s, old, (std::max)(pos, last + m - p + 1));
      }
      last += p;
    }
    return last;
  }
  // Past the overlap window of `last`; search freshly starting at `pos`.
  return FindSubstring(s, old, pos);
}

template <typename Entry, typename GetSub, typename AdvanceOverlap>
int ApplySubstitutionsLoop(absl::string_view s, std::vector<Entry>& entries,
                           std::string* absl_nonnull result_ptr, GetSub get_sub,
                           AdvanceOverlap advance_overlap) {
  int substitutions = 0;
  size_t pos = 0;
  while (!entries.empty()) {
    auto& entry = entries.back();
    ViableSubstitution& sub = get_sub(entry);
    if (sub.offset >= pos) {
      if (pos <= s.size()) {
        StrAppend(result_ptr, s.substr(pos, sub.offset - pos), sub.replacement);
      }
      pos = sub.offset + sub.old.size();
      substitutions += 1;
      sub.offset = FindSubstring(s, sub.old, pos);
    } else {
      sub.offset = advance_overlap(entry, pos);
    }
    if (sub.offset == s.npos) {
      entries.pop_back();
    } else {
      // Insertion sort to keep `entries` in reverse occurrence order so
      // `entries.back()` is always the earliest upcoming substitution.
      size_t index = entries.size();
      while (
          --index &&
          get_sub(entries[index - 1]).OccursBefore(get_sub(entries[index]))) {
        std::swap(entries[index], entries[index - 1]);
      }
    }
  }
  StrAppend(result_ptr, s.substr(pos));
  return substitutions;
}

}  // namespace

using FixedMapping =
    std::initializer_list<std::pair<absl::string_view, absl::string_view>>;

// Applies the ViableSubstitutions in subs_ptr to the absl::string_view s, and
// stores the result in *result_ptr. Returns the number of substitutions that
// occurred.
int ApplySubstitutions(
    absl::string_view s,
    std::vector<strings_internal::ViableSubstitution>* absl_nonnull subs_ptr,
    std::string* absl_nonnull result_ptr) {
  auto& subs = *subs_ptr;
  // A single pattern never overlaps another replacement, and short patterns
  // (<= 64 bytes) do bounded overlap work; only track periodic overlap state
  // when multiple patterns are active and at least one is longer than 64 bytes.
  bool has_long_sub = false;
  if (subs.size() >= 2) {
    for (const auto& sub : subs) {
      if (sub.old.size() > kLongPatternThreshold) {
        has_long_sub = true;
        break;
      }
    }
  }

  if (!has_long_sub) {
    return ApplySubstitutionsLoop(
        s, subs, result_ptr,
        [](ViableSubstitution& sub) -> ViableSubstitution& { return sub; },
        [s](ViableSubstitution& sub, size_t pos) {
          return FindSubstring(s, sub.old, pos);
        });
  }

  std::vector<ActiveSubstitution> active;
  active.reserve(subs.size());
  for (const auto& sub : subs) {
    active.push_back(ActiveSubstitution{sub});
  }
  subs.clear();

  return ApplySubstitutionsLoop(
      s, active, result_ptr,
      [](ActiveSubstitution& entry) -> ViableSubstitution& {
        return entry.sub;
      },
      [s](ActiveSubstitution& entry, size_t pos) {
        return FindNextAfterOverlap(s, entry, pos);
      });
}

}  // namespace strings_internal

// We can implement this in terms of the generic StrReplaceAll, but
// we must specify the template overload because C++ cannot deduce the type
// of an initializer_list parameter to a function, and also if we don't specify
// the type, we just call ourselves.
//
// Note that we implement them here, rather than in the header, so that they
// aren't inlined.

std::string StrReplaceAll(absl::string_view s,
                          strings_internal::FixedMapping replacements) {
  return StrReplaceAll<strings_internal::FixedMapping>(s, replacements);
}

int StrReplaceAll(strings_internal::FixedMapping replacements,
                  std::string* absl_nonnull target) {
  return StrReplaceAll<strings_internal::FixedMapping>(replacements, target);
}

ABSL_NAMESPACE_END
}  // namespace absl
