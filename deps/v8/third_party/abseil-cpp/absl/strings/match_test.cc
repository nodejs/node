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

#include <cstddef>
#include <string>
#include <utility>

#include "gtest/gtest.h"
#include "absl/strings/ascii.h"
#include "absl/strings/internal/string_search.h"
#include "absl/strings/string_view.h"

namespace {

struct BrokenDcabCase {
  std::string haystack;
  std::string needle;
};

// Builds a long periodic needle (`M >> 255`) and an adversarial haystack whose
// first block escalates to Two-Way and whose subsequent blocks match Two-Way's
// full right half before failing the left half (`memory = 65532`) and hitting
// 'z' (`skip = max(255, 65532)`).
BrokenDcabCase BuildBrokenDcabCase() {
  std::string dcab_needle;
  dcab_needle.reserve(65536);
  for (int i = 0; i < 16384; ++i) {
    dcab_needle.append("dcab");
  }
  const std::string broken_dcab = "ddab" + dcab_needle.substr(4) + "zzzz";
  std::string dcab_haystack;
  dcab_haystack.reserve(broken_dcab.size() * 8 + dcab_needle.size());
  for (int i = 0; i < 8; ++i) {
    dcab_haystack.append(broken_dcab);
  }
  return {std::move(dcab_haystack), std::move(dcab_needle)};
}

TEST(MatchTest, StartsWith) {
  const std::string s1("123\0abc", 7);
  const absl::string_view a("foobar");
  const absl::string_view b(s1);
  const absl::string_view e;
  EXPECT_TRUE(absl::StartsWith(a, a));
  EXPECT_TRUE(absl::StartsWith(a, "foo"));
  EXPECT_TRUE(absl::StartsWith(a, e));
  EXPECT_TRUE(absl::StartsWith(b, s1));
  EXPECT_TRUE(absl::StartsWith(b, b));
  EXPECT_TRUE(absl::StartsWith(b, e));
  EXPECT_TRUE(absl::StartsWith(e, ""));
  EXPECT_FALSE(absl::StartsWith(a, b));
  EXPECT_FALSE(absl::StartsWith(b, a));
  EXPECT_FALSE(absl::StartsWith(e, a));
}

TEST(MatchTest, EndsWith) {
  const std::string s1("123\0abc", 7);
  const absl::string_view a("foobar");
  const absl::string_view b(s1);
  const absl::string_view e;
  EXPECT_TRUE(absl::EndsWith(a, a));
  EXPECT_TRUE(absl::EndsWith(a, "bar"));
  EXPECT_TRUE(absl::EndsWith(a, e));
  EXPECT_TRUE(absl::EndsWith(b, s1));
  EXPECT_TRUE(absl::EndsWith(b, b));
  EXPECT_TRUE(absl::EndsWith(b, e));
  EXPECT_TRUE(absl::EndsWith(e, ""));
  EXPECT_FALSE(absl::EndsWith(a, b));
  EXPECT_FALSE(absl::EndsWith(b, a));
  EXPECT_FALSE(absl::EndsWith(e, a));
}

TEST(MatchTest, Contains) {
  absl::string_view a("abcdefg");
  absl::string_view b("abcd");
  absl::string_view c("efg");
  absl::string_view d("gh");
  EXPECT_TRUE(absl::StrContains(a, a));
  EXPECT_TRUE(absl::StrContains(a, b));
  EXPECT_TRUE(absl::StrContains(a, c));
  EXPECT_FALSE(absl::StrContains(a, d));
  EXPECT_TRUE(absl::StrContains("", ""));
  EXPECT_TRUE(absl::StrContains("abc", ""));
  EXPECT_FALSE(absl::StrContains("", "a"));
}

TEST(MatchTest, ContainsChar) {
  absl::string_view a("abcdefg");
  absl::string_view b("abcd");
  EXPECT_TRUE(absl::StrContains(a, 'a'));
  EXPECT_TRUE(absl::StrContains(a, 'b'));
  EXPECT_TRUE(absl::StrContains(a, 'e'));
  EXPECT_FALSE(absl::StrContains(a, 'h'));

  EXPECT_TRUE(absl::StrContains(b, 'a'));
  EXPECT_TRUE(absl::StrContains(b, 'b'));
  EXPECT_FALSE(absl::StrContains(b, 'e'));
  EXPECT_FALSE(absl::StrContains(b, 'h'));

  EXPECT_FALSE(absl::StrContains("", 'a'));
  EXPECT_FALSE(absl::StrContains("", 'a'));
}

TEST(MatchTest, ContainsNull) {
  const std::string s = "foo";
  const char* cs = "foo";
  const absl::string_view sv("foo");
  const absl::string_view sv2("foo\0bar", 4);
  EXPECT_EQ(s, "foo");
  EXPECT_EQ(sv, "foo");
  EXPECT_NE(sv2, "foo");
  EXPECT_TRUE(absl::EndsWith(s, sv));
  EXPECT_TRUE(absl::StartsWith(cs, sv));
  EXPECT_TRUE(absl::StrContains(cs, sv));
  EXPECT_FALSE(absl::StrContains(cs, sv2));

  const absl::string_view null_sv;
  EXPECT_TRUE(absl::StrContains(null_sv, null_sv));
  EXPECT_TRUE(absl::StrContains(null_sv, ""));
  EXPECT_FALSE(absl::StrContains(null_sv, "a"));
  EXPECT_FALSE(absl::StrContains(null_sv, "ab"));
}

TEST(MatchTest, ContainsLinearScaling) {
  const std::string haystack(1 << 18, 'a');  // 256 KiB

  // 1. Suffix mismatch: 'a' * 128 KiB + 'b'.
  std::string suffix_mismatch(1 << 17, 'a');
  suffix_mismatch.push_back('b');
  EXPECT_FALSE(absl::StrContains(haystack, suffix_mismatch));

  // 2. Prefix mismatch: 'b' + 'a' * 128 KiB.
  std::string prefix_mismatch = "b" + std::string(1 << 17, 'a');
  EXPECT_FALSE(absl::StrContains(haystack, prefix_mismatch));

  // 3. Interior mismatch: 'a'*64K + 'b' + 'a'*64K.
  std::string interior_mismatch =
      std::string(1 << 16, 'a') + "b" + std::string(1 << 16, 'a');
  EXPECT_FALSE(absl::StrContains(haystack, interior_mismatch));

  // 4. Period-2 Two-Way adversarial case: ("ab")^k + "cc" + ("ab")^k.
  constexpr size_t kAbSize = 1 << 19;  // 512 KiB
  std::string ab_haystack;
  ab_haystack.reserve(kAbSize);
  while (ab_haystack.size() < kAbSize) {
    ab_haystack.append("ab");
  }
  std::string ab_needle;
  ab_needle.reserve(kAbSize / 2 + 2);
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_needle.append("ab");
  }
  ab_needle.append("cc");
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_needle.append("ab");
  }
  EXPECT_FALSE(absl::StrContains(ab_haystack, ab_needle));

  std::string ab_with_match = ab_haystack;
  ab_with_match.replace(kAbSize / 4, ab_needle.size(), ab_needle);
  EXPECT_TRUE(absl::StrContains(ab_with_match, ab_needle));

  // 5. Broken long periodic needle.
  BrokenDcabCase dcab = BuildBrokenDcabCase();
  EXPECT_FALSE(absl::StrContains(dcab.haystack, dcab.needle));
  dcab.haystack.append(dcab.needle);
  EXPECT_TRUE(absl::StrContains(dcab.haystack, dcab.needle));
}

TEST(MatchTest, FindSubstringEdgeCasesAndShortNeedles) {
  // Empty needle.
  EXPECT_EQ(absl::strings_internal::FindSubstring("", "", 0), size_t{0});
  EXPECT_EQ(absl::strings_internal::FindSubstring("", "", 1),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "", 0), size_t{0});
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "", 2), size_t{2});
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "", 3), size_t{3});
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "", 4),
            absl::string_view::npos);

  // Single-character needle.
  EXPECT_EQ(absl::strings_internal::FindSubstring("", "a", 0),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "a", 0), size_t{0});
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "a", 1), size_t{2});
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "a", 4), size_t{4});
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "a", 5),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "a", 6),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("ababa", "z", 0),
            absl::string_view::npos);

  // `pos` boundary values and `rem <= needle.size()`.
  EXPECT_EQ(absl::strings_internal::FindSubstring("ab", "abc", 0),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "abc", 0), size_t{0});
  EXPECT_EQ(absl::strings_internal::FindSubstring("abc", "abd", 0),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("xxabc", "abc", 2),
            size_t{2});
  EXPECT_EQ(absl::strings_internal::FindSubstring("xxabd", "abc", 2),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("xxabc", "abc", 3),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("xxabc", "abc", 5),
            absl::string_view::npos);
  EXPECT_EQ(absl::strings_internal::FindSubstring("xxabc", "abc", 6),
            absl::string_view::npos);

  // Non-zero `pos` entering `FindSubstringImpl` (`rem > needle.size()`).
  EXPECT_EQ(absl::strings_internal::FindSubstring("abxxaby", "ab", 1),
            size_t{4});
  EXPECT_EQ(absl::strings_internal::FindSubstring("abxxaby", "ac", 1),
            absl::string_view::npos);

  // Unrolled short-needle lengths (`MatchInterior`) with matches and interior
  // mismatches at every interior byte position.
  for (size_t m = 2; m <= 12; ++m) {
    std::string needle(m, '\0');
    for (size_t i = 0; i < m; ++i) {
      needle[i] = static_cast<char>('a' + i);
    }

    EXPECT_EQ(absl::strings_internal::FindSubstring(needle + "...", needle),
              size_t{0});
    EXPECT_EQ(absl::strings_internal::FindSubstring(needle + "..." + needle,
                                                    needle, 1),
              m + 3);
    EXPECT_EQ(absl::strings_internal::FindSubstring("..." + needle, needle),
              size_t{3});

    for (size_t mismatch_idx = 1; mismatch_idx + 1 < m; ++mismatch_idx) {
      std::string decoy = needle;
      decoy[mismatch_idx] = '!';
      std::string h = "." + decoy + ".";
      EXPECT_EQ(absl::strings_internal::FindSubstring(h, needle),
                absl::string_view::npos)
          << "m=" << m << " mismatch_idx=" << mismatch_idx;
      h.append(needle);
      EXPECT_EQ(absl::strings_internal::FindSubstring(h, needle),
                decoy.size() + 2)
          << "m=" << m << " mismatch_idx=" << mismatch_idx;
    }
  }
}

TEST(MatchTest, FindSubstringLinearScaling) {
  // Adversarial patterns where naive substring search or pure Horspool search
  // exhibits quadratic O(N * M) time.
  const std::string haystack(1 << 18, 'a');  // 256 KiB

  // 1. Mismatch on right-most byte: 'a' * 128 KiB + 'b'.
  std::string suffix_mismatch(1 << 17, 'a');
  suffix_mismatch.push_back('b');
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, suffix_mismatch),
            absl::string_view::npos);

  // 2. Mismatch on left-most byte: 'b' + 'a' * 128 KiB.
  std::string prefix_mismatch = "b" + std::string(1 << 17, 'a');
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, prefix_mismatch),
            absl::string_view::npos);

  // 3. Mismatch buried in the middle (both ends 'a'): 'a'*64K + 'b' + 'a'*64K.
  std::string interior_mismatch =
      std::string(1 << 16, 'a') + "b" + std::string(1 << 16, 'a');
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, interior_mismatch),
            absl::string_view::npos);

  // Verify small `n - m` (< 256) with large `m` still runs in linear time.
  const std::string tight_haystack((1 << 17) + 200, 'a');
  EXPECT_EQ(
      absl::strings_internal::FindSubstring(tight_haystack, interior_mismatch),
      absl::string_view::npos);

  // 4. All-identical-char needle in periodic mismatch haystack.
  std::string periodic_haystack;
  periodic_haystack.reserve(1 << 18);
  const std::string block = std::string(4095, 'a') + "b";
  for (int i = 0; i < 64; ++i) {
    periodic_haystack.append(block);
  }
  const std::string all_a_needle(4096, 'a');
  EXPECT_EQ(
      absl::strings_internal::FindSubstring(periodic_haystack, all_a_needle),
      absl::string_view::npos);
  periodic_haystack.append(all_a_needle);
  EXPECT_EQ(
      absl::strings_internal::FindSubstring(periodic_haystack, all_a_needle),
      periodic_haystack.size() - all_a_needle.size());

  // 5. Period-2 Two-Way adversarial case: ("ab")^k + "cc" + ("ab")^k in
  // ("ab")^(N/2), where BMH alone would be O(N * M).
  constexpr size_t kAbSize = 1 << 19;  // 512 KiB
  std::string ab_haystack;
  ab_haystack.reserve(kAbSize);
  while (ab_haystack.size() < kAbSize) {
    ab_haystack.append("ab");
  }
  std::string ab_needle;
  ab_needle.reserve(kAbSize / 2 + 2);
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_needle.append("ab");
  }
  ab_needle.append("cc");
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_needle.append("ab");
  }
  EXPECT_EQ(absl::strings_internal::FindSubstring(ab_haystack, ab_needle),
            absl::string_view::npos);

  std::string ab_with_match = ab_haystack;
  ab_with_match.replace(kAbSize / 4, ab_needle.size(), ab_needle);
  EXPECT_EQ(absl::strings_internal::FindSubstring(ab_with_match, ab_needle),
            kAbSize / 4);

  // 6. Long periodic needle (M >> 255) interrupted by non-needle bytes after
  // Two-Way `memory` is populated.
  BrokenDcabCase dcab = BuildBrokenDcabCase();
  EXPECT_EQ(absl::strings_internal::FindSubstring(dcab.haystack, dcab.needle),
            absl::string_view::npos);
  dcab.haystack.append(dcab.needle);
  EXPECT_EQ(absl::strings_internal::FindSubstring(dcab.haystack, dcab.needle),
            dcab.haystack.size() - dcab.needle.size());

  const std::string matching_needle(1 << 17, 'a');
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, matching_needle),
            size_t{0});
}

TEST(MatchTest, FindSubstringEscalateAtExactLimit) {
  const std::string needle =
      std::string(250, 'a') + "c" + std::string(249, 'a');
  const std::string haystack_plus_one = "b" + std::string(500, 'a');
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack_plus_one, needle),
            absl::string_view::npos);
  const std::string haystack_offset_limit =
      std::string(100, 'b') + std::string(500, 'a');
  EXPECT_EQ(
      absl::strings_internal::FindSubstring(haystack_offset_limit, needle),
      absl::string_view::npos);
}

TEST(MatchTest, FindSubstringBMHPositionsAndBoundaries) {
  // Construct haystacks with enough false-positive leading matches and trailing
  // text to trigger escalation to `FindBMH` across needle lengths.
  for (size_t m : {size_t{3}, size_t{16}, size_t{255}, size_t{256}, size_t{257},
                   size_t{600}}) {
    std::string needle(m, '\0');
    for (size_t i = 0; i < m; ++i) {
      needle[i] = static_cast<char>('A' + (i % 26));
    }
    const size_t n = m + 1500;
    const std::string base_haystack =
        std::string(40, needle[0]) + std::string(n - 40, '.');

    // Mismatch (both when `last_needle` is absent and when `last_needle` is
    // present so BMH runs across the full haystack).
    EXPECT_EQ(absl::strings_internal::FindSubstring(base_haystack, needle),
              absl::string_view::npos);
    std::string bmh_haystack = base_haystack;
    bmh_haystack[42 + m - 1] = needle[m - 1];
    EXPECT_EQ(absl::strings_internal::FindSubstring(bmh_haystack, needle),
              absl::string_view::npos);

    // Match at exact transition point, across consecutive offsets (covering all
    // steps of the 3x unrolled skip loop), near tail, and at exact end.
    const size_t offsets[] = {0,           40,        42,   43,  44,
                              45,          500,       501,  502, n - m - 260,
                              n - m - 255, n - m - 1, n - m};
    for (size_t pos : offsets) {
      std::string h = bmh_haystack;
      h.replace(pos, m, needle);
      EXPECT_EQ(absl::strings_internal::FindSubstring(h, needle), pos)
          << "m=" << m << " pos=" << pos;
    }

    // Interior mismatch inside BMH followed by a valid match at the end.
    std::string h = bmh_haystack;
    h.replace(300, m, needle);
    h[300 + m / 2] = '#';
    EXPECT_EQ(absl::strings_internal::FindSubstring(h, needle),
              absl::string_view::npos);
    h.replace(n - m, m, needle);
    EXPECT_EQ(absl::strings_internal::FindSubstring(h, needle), n - m);
  }
}

TEST(MatchTest, FindSubstringBMHEmbeddedNullAndNonAscii) {
  std::string needle(300, '\0');
  for (size_t i = 0; i < 300; ++i) {
    needle[i] = static_cast<char>((i * 37) & 0xFF);
  }
  // Ensure embedded '\0' and high-bit bytes (> 127) are present.
  needle[50] = '\0';
  needle[150] = '\x80';
  needle[250] = '\xFF';

  std::string haystack(1500, needle[0]);
  for (size_t i = 10; i < 1500; ++i) {
    haystack[i] = '\x7F';
  }
  haystack[20 + 299] = needle[299];
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, needle),
            absl::string_view::npos);

  haystack.replace(900, 300, needle);
  EXPECT_EQ(absl::strings_internal::FindSubstring(haystack, needle),
            size_t{900});
}

TEST(MatchTest, FindSubstringTwoWayOverlapEdgeCases) {
  // Explicit Two-Way long-period (`period > m / 2`) overlap edge cases.
  EXPECT_EQ(absl::strings_internal::FindSubstring("bzzzaazzza", "azzza"),
            size_t{5});
  EXPECT_EQ(absl::strings_internal::FindSubstring("bbbzaaaazaaa", "aaazaaa"),
            size_t{5});
  EXPECT_EQ(
      absl::strings_internal::FindSubstring("bbbbzaaaaazaaaa", "aaaazaaaa"),
      size_t{6});

  // Scaled long-period (`periodic == false`) Two-Way edge cases where decoys
  // force `FindSubstringImpl` -> `FindBMH` -> `FindTwoWay` before the overlap.
  {
    const std::string needle1 = "a" + std::string(300, 'z') + "a";
    const std::string decoy1 =
        "a" + std::string(150, 'z') + "y" + std::string(149, 'z') + "a";
    const std::string hay1 = decoy1 + "x" + decoy1 + "x" + "b" +
                             std::string(300, 'z') + "a" + needle1;
    EXPECT_EQ(absl::strings_internal::FindSubstring(hay1, needle1),
              hay1.size() - needle1.size());

    const std::string needle2 =
        std::string(200, 'a') + "z" + std::string(200, 'a');
    const std::string decoy2 =
        std::string(200, 'a') + "y" + std::string(200, 'a');
    const std::string hay2 = decoy2 + "x" + decoy2 + "x" +
                             std::string(200, 'b') + "z" + "a" + needle2;
    EXPECT_EQ(absl::strings_internal::FindSubstring(hay2, needle2),
              hay2.size() - needle2.size());
  }
}

TEST(MatchTest, EqualsIgnoreCase) {
  std::string text = "the";
  absl::string_view data(text);

  EXPECT_TRUE(absl::EqualsIgnoreCase(data, "The"));
  EXPECT_TRUE(absl::EqualsIgnoreCase(data, "THE"));
  EXPECT_TRUE(absl::EqualsIgnoreCase(data, "the"));
  EXPECT_FALSE(absl::EqualsIgnoreCase(data, "Quick"));
  EXPECT_FALSE(absl::EqualsIgnoreCase(data, "then"));
}

TEST(MatchTest, StartsWithIgnoreCase) {
  EXPECT_TRUE(absl::StartsWithIgnoreCase("foo", "foo"));
  EXPECT_TRUE(absl::StartsWithIgnoreCase("foo", "Fo"));
  EXPECT_TRUE(absl::StartsWithIgnoreCase("foo", ""));
  EXPECT_FALSE(absl::StartsWithIgnoreCase("foo", "fooo"));
  EXPECT_FALSE(absl::StartsWithIgnoreCase("", "fo"));
}

TEST(MatchTest, EndsWithIgnoreCase) {
  EXPECT_TRUE(absl::EndsWithIgnoreCase("foo", "foo"));
  EXPECT_TRUE(absl::EndsWithIgnoreCase("foo", "Oo"));
  EXPECT_TRUE(absl::EndsWithIgnoreCase("foo", ""));
  EXPECT_FALSE(absl::EndsWithIgnoreCase("foo", "fooo"));
  EXPECT_FALSE(absl::EndsWithIgnoreCase("", "fo"));
}

TEST(MatchTest, ContainsIgnoreCase) {
  EXPECT_TRUE(absl::StrContainsIgnoreCase("foo", "foo"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("FOO", "Foo"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("--FOO", "Foo"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("FOO--", "Foo"));
  EXPECT_FALSE(absl::StrContainsIgnoreCase("BAR", "Foo"));
  EXPECT_FALSE(absl::StrContainsIgnoreCase("BAR", "Foo"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("123456", "123456"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("123456", "234"));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("", ""));
  EXPECT_TRUE(absl::StrContainsIgnoreCase("abc", ""));
  EXPECT_FALSE(absl::StrContainsIgnoreCase("", "a"));
}

TEST(MatchTest, ContainsCharIgnoreCase) {
  absl::string_view a("AaBCdefg!");
  absl::string_view b("AaBCd!");
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'a'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'A'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'b'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'B'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'e'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, 'E'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(a, 'h'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(a, 'H'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(a, '!'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(a, '?'));

  EXPECT_TRUE(absl::StrContainsIgnoreCase(b, 'a'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(b, 'A'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(b, 'b'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(b, 'B'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(b, 'e'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(b, 'E'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(b, 'h'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(b, 'H'));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(b, '!'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(b, '?'));

  EXPECT_FALSE(absl::StrContainsIgnoreCase("", 'a'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase("", 'A'));
  EXPECT_FALSE(absl::StrContainsIgnoreCase("", '0'));
}

TEST(MatchTest, ContainsIgnoreCaseLinearScaling) {
  // Adversarial patterns where naive scan or pure Horspool search exhibits
  // quadratic O(N * M) time.
  const std::string haystack(1 << 18, 'a');  // 256 KiB
  std::string needle(1 << 17, 'a');          // 128 KiB
  needle.push_back('b');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle));

  std::string matching_needle(1 << 17, 'A');
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, matching_needle));

  // Mismatch buried in the middle (both ends 'a'): 'a'*64K + 'b' + 'a'*64K.
  std::string interior_mismatch =
      std::string(1 << 16, 'a') + "b" + std::string(1 << 16, 'a');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, interior_mismatch));

  // Verify small `n - m` (< 256) with large `m` still runs in linear time.
  const std::string tight_haystack((1 << 17) + 200, 'a');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(tight_haystack, interior_mismatch));

  // All-identical-char needle in periodic mismatch haystack.
  std::string periodic_haystack;
  periodic_haystack.reserve(1 << 18);
  const std::string block = std::string(4095, 'a') + "b";
  for (int i = 0; i < 64; ++i) {
    periodic_haystack.append(block);
  }
  const std::string all_a_needle(4096, 'a');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(periodic_haystack, all_a_needle));
  periodic_haystack.append(all_a_needle);
  EXPECT_TRUE(absl::StrContainsIgnoreCase(periodic_haystack, all_a_needle));

  // Period-2 Two-Way adversarial case: ("aB")^k + "cC" + ("Ab")^k in
  // ("ab")^(N/2), where BMH alone would be O(N * M).
  constexpr size_t kAbSize = 1 << 19;  // 512 KiB
  std::string ab_haystack;
  ab_haystack.reserve(kAbSize);
  while (ab_haystack.size() < kAbSize) {
    ab_haystack.append("ab");
  }
  std::string ab_mixed_needle;
  ab_mixed_needle.reserve(kAbSize / 2 + 2);
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_mixed_needle.append("aB");
  }
  ab_mixed_needle.append("cC");
  for (size_t i = 0; i < kAbSize / 8; ++i) {
    ab_mixed_needle.append("Ab");
  }
  EXPECT_FALSE(absl::StrContainsIgnoreCase(ab_haystack, ab_mixed_needle));

  std::string ab_with_match = ab_haystack;
  ab_with_match.replace(kAbSize / 4, ab_mixed_needle.size(),
                        absl::AsciiStrToLower(ab_mixed_needle));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(ab_with_match, ab_mixed_needle));

  // Long periodic needle (M >> 255) interrupted by non-needle bytes after
  // Two-Way `memory` is populated.
  BrokenDcabCase dcab = BuildBrokenDcabCase();
  EXPECT_FALSE(absl::StrContainsIgnoreCase(dcab.haystack, dcab.needle));
  dcab.haystack.append(dcab.needle);
  EXPECT_TRUE(absl::StrContainsIgnoreCase(dcab.haystack, dcab.needle));
}

std::string MakeBMHNeedle(size_t m) {
  std::string needle(m, 'y');
  for (size_t i = 0; i < m; i += 2) {
    needle[i] = static_cast<char>('A' + (i % 26));
    needle[i + 1] = static_cast<char>('a' + ((i + 1) % 26));
  }
  return needle;
}

TEST(MatchTest, ContainsIgnoreCaseBMHMatchAtStart) {
  // Test BMH search (N >= 256, M >= 256) when match occurs at pos == 0.
  constexpr size_t n = 1000;
  constexpr size_t m = 300;
  std::string needle = MakeBMHNeedle(m);
  std::string haystack(n, 'x');
  haystack.replace(0, m, needle);

  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHMatchInMiddle) {
  // Test BMH search (N >= 256, M >= 256) when match occurs in the middle of
  // haystack.
  constexpr size_t n = 1000;
  constexpr size_t m = 300;
  std::string needle = MakeBMHNeedle(m);
  std::string haystack(n, 'x');
  haystack.replace(200, m, needle);

  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHMatchAtEnd) {
  // Test BMH search (N >= 256, M >= 256) when match occurs at the very end (pos
  // == n - m). Verifies that while (pos <= n - m) boundary condition includes
  // the final window.
  constexpr size_t n = 1000;
  constexpr size_t m = 300;
  std::string needle = MakeBMHNeedle(m);
  std::string haystack(n, 'x');
  haystack.replace(n - m, m, needle);

  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHMismatchAtEnd) {
  // Test BMH search (N >= 256, M >= 256) when needle is placed at pos == n - m
  // but fails on the last character.
  constexpr size_t n = 1000;
  constexpr size_t m = 300;
  std::string needle = MakeBMHNeedle(m);
  std::string haystack(n, 'x');
  haystack.replace(n - m, m, needle);
  haystack.back() = 'Z';

  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHInteriorMismatch) {
  // Test BMH search (N >= 256, M >= 256) when the first and last characters
  // of a window match, but interior bytes mismatch.
  // This exercises the false branch of EqualsIgnoreCase(...) inside BMH,
  // falling through line 91 to advance the window.
  constexpr size_t n = 1000;
  constexpr size_t m = 300;
  std::string needle = MakeBMHNeedle(m);

  // 1. First and last chars match at pos == 100, but interior byte 10
  // mismatches.
  std::string haystack(n, 'x');
  haystack.replace(100, m, needle);
  haystack[100 + 10] = (needle[10] == 'Q') ? 'W' : 'Q';

  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle));

  // 2. Add a valid match at the end to verify BMH continues scanning after
  // falling through an interior mismatch.
  haystack.replace(n - m, m, needle);
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHMixedCaseAndShifts) {
  // Test large needle (M >= 256) with mixed casing and partial matches
  // triggering multi-byte skip shifts during BMH scanning.
  std::string needle;
  needle.reserve(300);
  for (size_t i = 0; i < 300; ++i) {
    needle.push_back(static_cast<char>('a' + (i % 10)));
  }

  std::string haystack;
  haystack.reserve(2000);
  for (int i = 0; i < 5; ++i) {
    haystack.append(needle.substr(0, 250));
    haystack.append("XYZ");
  }

  std::string needle_upper = needle;
  for (char& c : needle_upper) {
    c = static_cast<char>(absl::ascii_toupper(static_cast<unsigned char>(c)));
  }

  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle_upper));

  haystack.append(needle_upper);
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseHaystackThresholdBoundary) {
  // Test haystack threshold boundary N = 255 (prefilter branch) vs N = 256 (BMH
  // branch).
  std::string needle = "AbC";

  // N = 255 (prefilter branch)
  std::string h255(255, '.');
  h255.replace(100, 3, "aBc");
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h255, needle));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h255, "abc"));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(std::string(255, '.'), needle));

  // N = 256 (BMH branch)
  std::string h256(256, '.');
  h256.replace(100, 3, "aBc");
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h256, needle));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h256, "abc"));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(std::string(256, '.'), needle));
}

TEST(MatchTest, ContainsIgnoreCaseSmallNeedleFastPath) {
  // Test small needle (M = 2) fast path, which uses prefilter regardless of
  // haystack size (N >= 256).
  std::string needle = "xY";
  std::string h1000(1000, 'a');

  // Match at start
  h1000.replace(0, 2, "Xy");
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h1000, needle));

  // Match at end (pos == 998)
  h1000 = std::string(1000, 'a');
  h1000.replace(998, 2, "Xy");
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h1000, needle));

  // Mismatch
  h1000 = std::string(1000, 'a');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(h1000, needle));
}

TEST(MatchTest, ContainsIgnoreCaseNeedleThresholdBoundary) {
  // Test needle length boundaries M = 255, M = 256, and M = 257 in N = 300
  // haystack.
  std::string h300(300, 'a');
  std::string n255(255, 'A');
  std::string n256(256, 'A');
  std::string n257(257, 'A');

  EXPECT_TRUE(absl::StrContainsIgnoreCase(h300, n255));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h300, n256));
  EXPECT_TRUE(absl::StrContainsIgnoreCase(h300, n257));

  n255.back() = 'B';
  n256.back() = 'B';
  n257.back() = 'B';

  EXPECT_FALSE(absl::StrContainsIgnoreCase(h300, n255));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(h300, n256));
  EXPECT_FALSE(absl::StrContainsIgnoreCase(h300, n257));
}

TEST(MatchTest, ContainsIgnoreCaseBMHNonAsciiBytes) {
  // Test BMH algorithm handling of high-bit non-ASCII bytes (values > 127) in
  // needle and haystack.
  std::string needle(300, '\0');
  for (size_t i = 0; i < 300; ++i) {
    needle[i] = static_cast<char>(128 + (i % 128));
  }
  std::string haystack(1000, '\x7F');
  haystack.replace(500, 300, needle);
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));

  haystack[799] = '\x00';
  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHExactLengthMatch) {
  // Test BMH search when haystack size equals needle size (N == M == 300).
  std::string needle(300, 'X');
  std::string haystack(300, 'x');
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));

  haystack.back() = 'y';
  EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, needle));
}

TEST(MatchTest, ContainsIgnoreCaseBMHAllIdenticalCharNeedle) {
  // Test BMH search with needle consisting of all identical characters (M >=
  // 256).
  std::string needle(300, 'K');
  std::string haystack(1000, 'k');
  EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, needle));

  std::string short_haystack(299, 'k');
  EXPECT_FALSE(absl::StrContainsIgnoreCase(short_haystack, needle));
}

TEST(MatchTest, ContainsCharIgnoreCaseLargeHaystack) {
  // Test StrContainsIgnoreCase(haystack, char) for N >= 64, exercising the
  // find_first_of fallback branch.
  constexpr size_t sizes[] = {64, 100, 1000};
  for (size_t n : sizes) {
    std::string haystack(n, '.');

    // 1. Alphabetic character (exercises find_first_of fallback branch)
    haystack[0] = 'z';
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'Z'));
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'z'));

    haystack = std::string(n, '.');
    haystack[n / 2] = 'Z';
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'z'));
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'Z'));

    haystack = std::string(n, '.');
    haystack[n - 1] = 'z';
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'Z'));
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, 'z'));

    haystack = std::string(n, '.');
    EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, 'z'));
    EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, 'Z'));

    // 2. Non-alphabetic character (upper_needle == lower_needle)
    haystack[n / 2] = '9';
    EXPECT_TRUE(absl::StrContainsIgnoreCase(haystack, '9'));
    EXPECT_FALSE(absl::StrContainsIgnoreCase(haystack, '8'));
  }
}

TEST(MatchTest, FindLongestCommonPrefix) {
  EXPECT_EQ(absl::FindLongestCommonPrefix("", ""), "");
  EXPECT_EQ(absl::FindLongestCommonPrefix("", "abc"), "");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abc", ""), "");
  EXPECT_EQ(absl::FindLongestCommonPrefix("ab", "abc"), "ab");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abc", "ab"), "ab");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abc", "abd"), "ab");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abc", "abcd"), "abc");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abcd", "abcd"), "abcd");
  EXPECT_EQ(absl::FindLongestCommonPrefix("abcd", "efgh"), "");

  // "abcde" v. "abc" but in the middle of other data
  EXPECT_EQ(absl::FindLongestCommonPrefix(
                absl::string_view("1234 abcdef").substr(5, 5),
                absl::string_view("5678 abcdef").substr(5, 3)),
            "abc");
}

// Since the little-endian implementation involves a bit of if-else and various
// return paths, the following tests aims to provide full test coverage of the
// implementation.
TEST(MatchTest, FindLongestCommonPrefixLoad16Mismatch) {
  const std::string x1 = "abcdefgh";
  const std::string x2 = "abcde_";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcde");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcde");
}

TEST(MatchTest, FindLongestCommonPrefixLoad16MatchesNoLast) {
  const std::string x1 = "abcdef";
  const std::string x2 = "abcdef";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcdef");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcdef");
}

TEST(MatchTest, FindLongestCommonPrefixLoad16MatchesLastCharMismatches) {
  const std::string x1 = "abcdefg";
  const std::string x2 = "abcdef_h";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcdef");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcdef");
}

TEST(MatchTest, FindLongestCommonPrefixLoad16MatchesLastMatches) {
  const std::string x1 = "abcde";
  const std::string x2 = "abcdefgh";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcde");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcde");
}

TEST(MatchTest, FindLongestCommonPrefixSize8Load64Mismatches) {
  const std::string x1 = "abcdefghijk";
  const std::string x2 = "abcde_g_";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcde");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcde");
}

TEST(MatchTest, FindLongestCommonPrefixSize8Load64Matches) {
  const std::string x1 = "abcdefgh";
  const std::string x2 = "abcdefgh";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "abcdefgh");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "abcdefgh");
}

TEST(MatchTest, FindLongestCommonPrefixSize15Load64Mismatches) {
  const std::string x1 = "012345670123456";
  const std::string x2 = "0123456701_34_6";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "0123456701");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "0123456701");
}

TEST(MatchTest, FindLongestCommonPrefixSize15Load64Matches) {
  const std::string x1 = "012345670123456";
  const std::string x2 = "0123456701234567";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "012345670123456");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "012345670123456");
}

TEST(MatchTest, FindLongestCommonPrefixSizeFirstByteOfLast8BytesMismatch) {
  const std::string x1 = "012345670123456701234567";
  const std::string x2 = "0123456701234567_1234567";
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), "0123456701234567");
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), "0123456701234567");
}

TEST(MatchTest, FindLongestCommonPrefixLargeLastCharMismatches) {
  const std::string x1(300, 'x');
  std::string x2 = x1;
  x2.back() = '#';
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), std::string(299, 'x'));
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), std::string(299, 'x'));
}

TEST(MatchTest, FindLongestCommonPrefixLargeFullMatch) {
  const std::string x1(300, 'x');
  const std::string x2 = x1;
  EXPECT_EQ(absl::FindLongestCommonPrefix(x1, x2), std::string(300, 'x'));
  EXPECT_EQ(absl::FindLongestCommonPrefix(x2, x1), std::string(300, 'x'));
}

TEST(MatchTest, FindLongestCommonSuffix) {
  EXPECT_EQ(absl::FindLongestCommonSuffix("", ""), "");
  EXPECT_EQ(absl::FindLongestCommonSuffix("", "abc"), "");
  EXPECT_EQ(absl::FindLongestCommonSuffix("abc", ""), "");
  EXPECT_EQ(absl::FindLongestCommonSuffix("bc", "abc"), "bc");
  EXPECT_EQ(absl::FindLongestCommonSuffix("abc", "bc"), "bc");
  EXPECT_EQ(absl::FindLongestCommonSuffix("abc", "dbc"), "bc");
  EXPECT_EQ(absl::FindLongestCommonSuffix("bcd", "abcd"), "bcd");
  EXPECT_EQ(absl::FindLongestCommonSuffix("abcd", "abcd"), "abcd");
  EXPECT_EQ(absl::FindLongestCommonSuffix("abcd", "efgh"), "");

  // "abcde" v. "cde" but in the middle of other data
  EXPECT_EQ(absl::FindLongestCommonSuffix(
                absl::string_view("1234 abcdef").substr(5, 5),
                absl::string_view("5678 abcdef").substr(7, 3)),
            "cde");
}

TEST(MatchTest, ComputeShortPeriod) {
  using absl::strings_internal::ComputeShortPeriod;
  EXPECT_EQ(ComputeShortPeriod(""), size_t{0});
  EXPECT_EQ(ComputeShortPeriod("a"), size_t{0});
  EXPECT_EQ(ComputeShortPeriod("aa"), size_t{1});
  EXPECT_EQ(ComputeShortPeriod("ab"), size_t{0});
  EXPECT_EQ(ComputeShortPeriod("aaaa"), size_t{1});
  EXPECT_EQ(ComputeShortPeriod(std::string(200, 'a')), size_t{1});
  EXPECT_EQ(ComputeShortPeriod("ababab"), size_t{2});
  EXPECT_EQ(ComputeShortPeriod("abababa"), size_t{2});
  EXPECT_EQ(ComputeShortPeriod("abcabcab"), size_t{3});
  EXPECT_EQ(ComputeShortPeriod("dcabdcabdc"), size_t{4});

  // Exact boundary: p == m / 2 vs p == m / 2 + 1 (even and odd lengths).
  EXPECT_EQ(ComputeShortPeriod("abcdeabcde"), size_t{5});
  EXPECT_EQ(ComputeShortPeriod("abcdefabcd"), size_t{0});
  EXPECT_EQ(ComputeShortPeriod("abcdeabcdea"), size_t{5});
  EXPECT_EQ(ComputeShortPeriod("abcdefabcde"), size_t{0});

  // Near-periodic long strings.
  std::string ba100;
  ba100.reserve(200);
  for (int i = 0; i < 100; ++i) {
    ba100.append("ba");
  }
  EXPECT_EQ(ComputeShortPeriod(ba100 + "c"), size_t{0});
  EXPECT_EQ(ComputeShortPeriod("c" + ba100), size_t{0});
  EXPECT_EQ(
      ComputeShortPeriod(ba100.substr(0, 100) + "c" + ba100.substr(0, 100)),
      size_t{0});

  // Embedded NUL and high-bit bytes.
  EXPECT_EQ(ComputeShortPeriod(std::string("a\0\xFF"
                                           "a\0\xFF"
                                           "a",
                                           7)),
            size_t{3});
  EXPECT_EQ(ComputeShortPeriod(std::string("a\0\x80"
                                           "a\0\xFF",
                                           6)),
            size_t{0});
}

}  // namespace
