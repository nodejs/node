// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/objects/simd.h"

#include <cstring>
#include <memory>
#include <vector>

#include "src/base/utils/random-number-generator.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

#ifdef V8_SIMD_ONE_BYTE_SEARCH

namespace {

int NaiveSearch(const std::vector<uint8_t>& subject,
                const std::vector<uint8_t>& pattern, int start_index) {
  const int last_valid =
      static_cast<int>(subject.size()) - static_cast<int>(pattern.size());
  for (int i = start_index; i <= last_valid; i++) {
    if (memcmp(subject.data() + i, pattern.data(), pattern.size()) == 0) {
      return i;
    }
  }
  return -1;
}

// Checks SimdSearchOneByte against a naive search, and returns its result
// with bailouts allowed. The subject is copied into an exactly sized heap
// allocation so that ASan catches reads past its end.
int CheckSearch(const std::vector<uint8_t>& subject,
                const std::vector<uint8_t>& pattern, int start_index) {
  auto copy = std::make_unique<uint8_t[]>(subject.size());
  memcpy(copy.get(), subject.data(), subject.size());
  base::Vector<const uint8_t> subject_vector(copy.get(),
                                             static_cast<int>(subject.size()));
  base::Vector<const uint8_t> pattern_vector(pattern.data(),
                                             static_cast<int>(pattern.size()));
  const int expected = NaiveSearch(subject, pattern, start_index);

  int resume_index = -1;
  EXPECT_EQ(expected, SimdSearchOneByte(subject_vector, pattern_vector,
                                        start_index, false, &resume_index));

  int result = SimdSearchOneByte(subject_vector, pattern_vector, start_index,
                                 true, &resume_index);
  if (result == kSimdSearchBailout) {
    // No match may be skipped, and the search stopped right after a false
    // positive.
    const int last_valid =
        static_cast<int>(subject.size()) - static_cast<int>(pattern.size());
    if (resume_index <= start_index || resume_index > last_valid + 1) {
      ADD_FAILURE() << "resume_index " << resume_index << " out of range";
      return result;
    }
    if (expected != -1) EXPECT_GE(expected, resume_index);
    const int candidate = resume_index - 1;
    EXPECT_EQ(pattern.front(), subject[candidate]);
    EXPECT_EQ(pattern.back(), subject[candidate + pattern.size() - 1]);
    EXPECT_NE(candidate, NaiveSearch(subject, pattern, candidate));
  } else {
    EXPECT_EQ(expected, result);
  }
  return result;
}

std::vector<uint8_t> Repeat(uint8_t c, int n) {
  return std::vector<uint8_t>(n, c);
}

void Append(std::vector<uint8_t>& v, const std::vector<uint8_t>& tail) {
  v.insert(v.end(), tail.begin(), tail.end());
}

}  // namespace

TEST(SimdSearchOneByteTest, MatchAtEveryPosition) {
  // On a background of the first pattern character, the kernel checks all but
  // the first candidate if there are enough of them, and only the match passes
  // its filter. On another background, memchr finds the match.
  for (int pattern_length : {2, 3, 7, 32, 33, 65}) {
    std::vector<uint8_t> pattern = Repeat('x', pattern_length);
    pattern.front() = 'A';
    pattern.back() = 'Z';
    for (uint8_t background : {'b', 'A'}) {
      for (int candidates = 1; candidates <= 160; candidates++) {
        const int subject_length = pattern_length + candidates - 1;
        CheckSearch(Repeat(background, subject_length), pattern, 0);
        for (int pos = 0; pos < candidates; pos++) {
          std::vector<uint8_t> subject = Repeat(background, subject_length);
          std::copy(pattern.begin(), pattern.end(), subject.begin() + pos);
          for (int start_index : {0, pos, pos + 1}) {
            CheckSearch(subject, pattern, start_index);
          }
        }
      }
    }
  }
}

TEST(SimdSearchOneByteTest, FalsePositivesBeforeMatch) {
  // Every candidate before the match is a false positive. Before the match,
  // the work budget runs out in the memchr loop if there are too few
  // candidates for the kernel, and in the kernel otherwise.
  for (int pattern_length : {2, 3, 6, 7, 8, 33, 300}) {
    std::vector<uint8_t> pattern = Repeat('A', pattern_length);
    pattern[1] = 'B';
    for (int prefix = 0; prefix < 200; prefix++) {
      std::vector<uint8_t> subject = Repeat('A', prefix);
      Append(subject, pattern);
      subject.resize(subject.size() + 40, 'c');
      const int result = CheckSearch(subject, pattern, 0);
      // Fewer than 20 false positives exhaust the budget for these lengths.
      if (pattern_length >= 7 && prefix >= 20) {
        EXPECT_EQ(kSimdSearchBailout, result);
      }
    }
  }
}

TEST(SimdSearchOneByteTest, FirstCharacterDensity) {
  // The search runs on memchr for the first pattern character, and switches to
  // a SIMD kernel for a limited number of candidates while occurrences are at
  // most kDenseDistance apart. These mirror the constants in simd-search.cc.
  constexpr int kDenseDistance = 256;
  constexpr int kMinCandidates = 64;
  constexpr int kMinWindow = 1024;
  // Far enough from the start of the search to not count as dense.
  constexpr int kFirst = 300;
  for (int pattern_length : {2, 3, 8, 33}) {
    std::vector<uint8_t> pattern = Repeat('x', pattern_length);
    pattern.front() = 'A';
    pattern.back() = 'Z';

    // No occurrence and one occurrence.
    for (int subject_length : {pattern_length, 100, 3000}) {
      std::vector<uint8_t> subject = Repeat('b', subject_length);
      CheckSearch(subject, pattern, 0);
      subject[subject_length / 2] = 'A';
      CheckSearch(subject, pattern, 0);
    }

    // Occurrences |distance| apart. The kernel runs if they are dense.
    for (int distance : {kDenseDistance, kDenseDistance + 1, 600}) {
      std::vector<uint8_t> subject = Repeat('b', 3000);
      for (int i = kFirst; i < 3000; i += distance) subject[i] = 'A';
      CheckSearch(subject, pattern, 0);
      Append(subject, pattern);
      CheckSearch(subject, pattern, 0);
    }

    // Two occurrences |distance| apart, followed by |candidates| candidates.
    // If they are dense, a kernel run covers the first kMinWindow candidates
    // after the second occurrence, if there are at least kMinCandidates. An
    // occurrence right after them keeps the search dense, so a second kernel
    // run covers the next 4 * kMinWindow candidates. Offsets count candidates
    // from the second occurrence: the first run covers [1, kMinWindow], the
    // occurrence after it is at kMinWindow + 1.
    constexpr int kSecondRun = kMinWindow + 2;
    constexpr int kSecondRunEnd = kSecondRun + 4 * kMinWindow;
    for (int distance : {1, 17, kDenseDistance, kDenseDistance + 1}) {
      for (int candidates :
           {kMinCandidates - 1, kMinCandidates, kMinCandidates + 1, 95, 96, 97,
            kMinWindow - 1, kMinWindow, kMinWindow + 1,
            kSecondRun + kMinCandidates - 2, kSecondRun + kMinCandidates - 1,
            kSecondRun + kMinCandidates, kSecondRunEnd - 1, kSecondRunEnd,
            kSecondRunEnd + 1}) {
        const int second = kFirst + distance;
        const int subject_length = second + candidates + pattern_length;
        std::vector<uint8_t> base = Repeat('b', subject_length);
        base[kFirst] = 'A';
        base[second] = 'A';
        if (candidates >= kSecondRun - 1) base[second + kSecondRun - 1] = 'A';
        CheckSearch(base, pattern, 0);
        for (int offset :
             {1, 2, 16, 17, 32, 33, kMinCandidates, kMinCandidates + 1,
              kMinWindow, kMinWindow + 1, kSecondRun - 1, kSecondRun,
              kSecondRun + 1, kSecondRunEnd - 1, kSecondRunEnd, candidates - 1,
              candidates}) {
          if (offset > candidates) continue;
          // A match at |offset| candidates after the second occurrence.
          std::vector<uint8_t> subject = base;
          std::copy(pattern.begin(), pattern.end(),
                    subject.begin() + second + offset);
          CheckSearch(subject, pattern, 0);
          // Only the first character there: memchr continues from it.
          subject = base;
          subject[second + offset] = 'A';
          CheckSearch(subject, pattern, 0);
        }
      }
    }
  }
}

TEST(SimdSearchOneByteTest, FalsePositivesAfterSwitch) {
  // Sparse false positives in the memchr loop, then dense ones. The work
  // budget runs out in the memchr loop if few candidates are left, or in a
  // kernel.
  constexpr int kSparseGap = 256;
  for (int pattern_length : {7, 8, 33}) {
    std::vector<uint8_t> pattern = Repeat('B', pattern_length);
    pattern.front() = 'A';
    pattern.back() = 'Z';
    // A single false positive, which takes the search back to memchr.
    std::vector<uint8_t> sparse = Repeat('c', kSparseGap);
    sparse.push_back('A');
    sparse.resize(sparse.size() + pattern_length - 2, 'c');
    sparse.push_back('Z');
    // A dense run, in which each 'A' starts a false positive.
    std::vector<uint8_t> dense = Repeat('A', pattern_length - 1);
    dense.resize(2 * (pattern_length - 1), 'Z');
    for (int sparse_count : {0, 1, 3}) {
      for (int dense_count : {1, 2, 40}) {
        std::vector<uint8_t> subject;
        for (int i = 0; i < sparse_count; i++) Append(subject, sparse);
        subject.resize(subject.size() + kSparseGap, 'c');
        for (int i = 0; i < dense_count; i++) Append(subject, dense);
        // With one dense run, there are too few candidates for the kernel. The
        // budget runs out in the memchr loop only for long patterns, after
        // few sparse false positives.
        const bool bailout =
            dense_count == 40 ||
            (pattern_length == 33 && dense_count == 1 && sparse_count <= 1);
        int result = CheckSearch(subject, pattern, 0);
        if (bailout) EXPECT_EQ(kSimdSearchBailout, result);
        Append(subject, pattern);
        result = CheckSearch(subject, pattern, 0);
        if (bailout) EXPECT_EQ(kSimdSearchBailout, result);
      }
    }
  }
}

TEST(SimdSearchOneByteTest, Random) {
  base::RandomNumberGenerator rng(42);
  for (int iteration = 0; iteration < 20000; iteration++) {
    // A small alphabet, including characters >= 0x80, produces many false
    // positives.
    static constexpr uint8_t kAlphabet[] = {'a', 'b', 0x80, 0xFF};
    const int alphabet_size = 1 + rng.NextInt(4);
    const int pattern_length = 2 + rng.NextInt(rng.NextBool() ? 8 : 80);
    const int start_index = rng.NextInt(20);
    const int subject_length =
        start_index + pattern_length + rng.NextInt(300) - 1;
    std::vector<uint8_t> subject(subject_length);
    std::vector<uint8_t> pattern(pattern_length);
    for (uint8_t& c : subject) c = kAlphabet[rng.NextInt(alphabet_size)];
    for (uint8_t& c : pattern) c = kAlphabet[rng.NextInt(alphabet_size)];
    if (rng.NextBool() && subject_length - start_index >= pattern_length) {
      const int pos = start_index + rng.NextInt(subject_length - start_index -
                                                pattern_length + 1);
      std::copy(pattern.begin(), pattern.end(), subject.begin() + pos);
    }
    CheckSearch(subject, pattern, start_index);
  }
}

namespace {

std::vector<int32_t> NaiveSearchBatch(const std::vector<uint8_t>& subject,
                                      const std::vector<uint8_t>& pattern,
                                      int start_index, int max_matches) {
  std::vector<int32_t> expected;
  const int pat_len = static_cast<int>(pattern.size());
  const int last_valid = static_cast<int>(subject.size()) - pat_len;
  int i = start_index;
  while (i <= last_valid &&
         static_cast<int>(expected.size()) < max_matches * 2) {
    if (memcmp(subject.data() + i, pattern.data(), pat_len) == 0) {
      expected.push_back(i);
      expected.push_back(i + pat_len);
      i += pat_len;
    } else {
      i++;
    }
  }
  return expected;
}

// Sets |*bailed_out|, if given, to whether the search bailed out.
void CheckSearchBatch(const std::vector<uint8_t>& subject,
                      const std::vector<uint8_t>& pattern, int start_index,
                      int max_matches, bool allow_bailout,
                      bool* bailed_out = nullptr) {
  auto copy = std::make_unique<uint8_t[]>(subject.size());
  if (!subject.empty()) memcpy(copy.get(), subject.data(), subject.size());
  base::Vector<const uint8_t> subject_vector(copy.get(),
                                             static_cast<int>(subject.size()));
  base::Vector<const uint8_t> pattern_vector(pattern.data(),
                                             static_cast<int>(pattern.size()));
  const std::vector<int32_t> expected =
      NaiveSearchBatch(subject, pattern, start_index, max_matches);

  std::vector<int32_t> output(max_matches * 2, -99);
  int resume_index = -99;
  const int matches = SimdSearchOneByteBatch(
      subject_vector, pattern_vector, start_index, output.data(),
      max_matches * 2, allow_bailout, &resume_index);
  if (bailed_out != nullptr) *bailed_out = resume_index != -1;

  if (allow_bailout && resume_index != -1) {
    EXPECT_LE(matches, static_cast<int>(expected.size()) / 2);
    for (int i = 0; i < matches * 2; i++) {
      EXPECT_EQ(expected[i], output[i]);
    }
    const int last_valid =
        static_cast<int>(subject.size()) - static_cast<int>(pattern.size());
    EXPECT_GT(resume_index, start_index);
    EXPECT_LE(resume_index, last_valid + 1);
    if (matches > 0) {
      EXPECT_GT(resume_index, output[matches * 2 - 1]);
    }
    // Every remaining match from expected must start at or after resume_index.
    const std::vector<int32_t> tail =
        NaiveSearchBatch(subject, pattern, resume_index, max_matches - matches);
    ASSERT_EQ(expected.size(), static_cast<size_t>(matches * 2) + tail.size());
    for (size_t i = 0; i < tail.size(); i++) {
      EXPECT_EQ(expected[matches * 2 + i], tail[i]);
    }
  } else {
    EXPECT_EQ(-1, resume_index);
    ASSERT_EQ(static_cast<int>(expected.size()) / 2, matches);
    for (int i = 0; i < matches * 2; i++) {
      EXPECT_EQ(expected[i], output[i]);
    }
  }
}

}  // namespace

TEST(SimdSearchOneByteBatchTest, SingleAndMultiCharBoundaries) {
  for (int pattern_length :
       {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 33}) {
    std::vector<uint8_t> pattern(pattern_length, 'x');
    pattern.front() = 'A';
    if (pattern_length > 1) pattern.back() = 'Z';
    for (int candidates :
         {0, 1, 2, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127, 128, 129, 260}) {
      const int subject_length = pattern_length + candidates - 1;
      std::vector<uint8_t> subject = Repeat('b', subject_length);
      for (int pos = 0; pos < candidates; pos += pattern_length + 7) {
        std::copy(pattern.begin(), pattern.end(), subject.begin() + pos);
      }
      for (int max_matches : {0, 1, 2, 3, 50}) {
        CheckSearchBatch(subject, pattern, 0, max_matches, false);
        CheckSearchBatch(subject, pattern, 0, max_matches, true);
        if (subject_length > 5) {
          CheckSearchBatch(subject, pattern, 5, max_matches, true);
        }
      }
    }
  }
}

TEST(SimdSearchOneByteBatchTest, OverlappingAndBailout) {
  // Overlapping repetitions like "aa", "aaa", "aba", "aaaaaaa".
  for (int pat_len : {1, 2, 3, 4, 5, 7, 16, 33}) {
    std::vector<uint8_t> pattern = Repeat('A', pat_len);
    for (int subj_len :
         {pat_len, pat_len + 1, 15, 16, 17, 31, 32, 33, 64, 150, 500}) {
      if (subj_len < pat_len) continue;
      std::vector<uint8_t> subject = Repeat('A', subj_len);
      for (int max_matches : {1, 2, 5, 50}) {
        CheckSearchBatch(subject, pattern, 0, max_matches, false);
        CheckSearchBatch(subject, pattern, 0, max_matches, true);
      }
    }
  }

  // Bailout after dense false positives, both with and without earlier matches.
  for (int pat_len : {7, 8, 17, 33}) {
    std::vector<uint8_t> pattern = Repeat('A', pat_len);
    pattern[1] = 'B';
    std::vector<uint8_t> subject = Repeat('A', 400);
    // Insert a match early, then many false positives, then another match.
    std::copy(pattern.begin(), pattern.end(), subject.begin() + 5);
    std::copy(pattern.begin(), pattern.end(), subject.begin() + 300);
    bool bailed_out = false;
    CheckSearchBatch(subject, pattern, 0, 50, true, &bailed_out);
    EXPECT_TRUE(bailed_out);
    CheckSearchBatch(subject, pattern, 0, 50, false);
  }
}

TEST(SimdSearchOneByteBatchTest, BailoutInEachMode) {
  // Every position of the subject is a false positive.
  std::vector<uint8_t> pattern = Repeat('A', 10);
  pattern[1] = 'B';
  bool bailed_out = false;
  // Fewer candidates than one SIMD block are checked one by one.
  CheckSearchBatch(Repeat('A', 24), pattern, 0, 50, true, &bailed_out);
  EXPECT_TRUE(bailed_out);
  // Too few candidates for memchr, so the search starts in the kernel.
  CheckSearchBatch(Repeat('A', 100), pattern, 0, 50, true, &bailed_out);
  EXPECT_TRUE(bailed_out);

  // False positives that are too far apart to count as dense stay in the
  // memchr loop. Only a long pattern runs out of budget there.
  std::vector<uint8_t> long_pattern = Repeat('x', 600);
  long_pattern.front() = 'A';
  long_pattern.back() = 'Z';
  std::vector<uint8_t> subject = Repeat('b', 4000);
  for (int pos = 300; pos <= 1800; pos += 300) {
    subject[pos] = 'A';
    subject[pos + 599] = 'Z';
  }
  std::copy(long_pattern.begin(), long_pattern.end(), subject.begin() + 3000);
  CheckSearchBatch(subject, long_pattern, 0, 50, true, &bailed_out);
  EXPECT_TRUE(bailed_out);
}

TEST(SimdSearchOneByteBatchTest, MultiWindowAndSparse) {
  // Subjects spanning multiple 4096-byte windows, both dense and sparse.
  for (int pat_len : {1, 2, 5, 8, 20}) {
    std::vector<uint8_t> pattern = Repeat('x', pat_len);
    pattern.front() = 'N';
    if (pat_len > 1) pattern.back() = 'Q';

    // Sparse: matches separated by > 4096 bytes.
    std::vector<uint8_t> sparse = Repeat('b', 12000);
    for (int pos : {10, 5000, 11900}) {
      std::copy(pattern.begin(), pattern.end(), sparse.begin() + pos);
    }
    CheckSearchBatch(sparse, pattern, 0, 50, true);

    // Dense: > 50 matches across > 5000 bytes (exercises output_size cap).
    std::vector<uint8_t> dense = Repeat('b', 6000);
    for (int pos = 20; pos + pat_len < 6000; pos += 70) {
      std::copy(pattern.begin(), pattern.end(), dense.begin() + pos);
    }
    CheckSearchBatch(dense, pattern, 0, 50, true);
    CheckSearchBatch(dense, pattern, 0, 100, true);
  }
}

TEST(SimdSearchOneByteBatchTest, MiddleCharacterMismatch) {
  // False positives that differ from the pattern in a single middle
  // character, for every such character.
  for (int pattern_length = 3; pattern_length <= 18; pattern_length++) {
    std::vector<uint8_t> pattern(pattern_length);
    for (int i = 0; i < pattern_length; i++) pattern[i] = 'A' + i;
    for (int k = 1; k <= pattern_length - 2; k++) {
      std::vector<uint8_t> false_positive = pattern;
      false_positive[k] = 'z';
      for (int padding : {0, 40}) {
        std::vector<uint8_t> subject = Repeat('b', padding);
        Append(subject, false_positive);
        Append(subject, false_positive);
        Append(subject, pattern);
        Append(subject, false_positive);
        subject.resize(subject.size() + padding, 'b');
        CheckSearchBatch(subject, pattern, 0, 50, false);
        CheckSearch(subject, pattern, 0);
      }
    }
  }
}

TEST(SimdSearchOneByteBatchTest, MatchAcrossWindowEnd) {
  // A match at 0 sends the search to the kernel, whose first window ends
  // 4096 candidates later.
  constexpr int kWindow = 4096;
  for (int pattern_length : {2, 3, 5, 8, 20}) {
    std::vector<uint8_t> pattern = Repeat('x', pattern_length);
    pattern.front() = 'N';
    pattern.back() = 'Q';
    const int window_end = pattern_length + kWindow;
    for (int delta = -2 * pattern_length; delta <= 1; delta++) {
      // Two adjacent matches around the window end.
      std::vector<uint8_t> subject = Repeat('b', window_end + 300);
      std::copy(pattern.begin(), pattern.end(), subject.begin());
      for (int pos :
           {window_end + delta, window_end + delta + pattern_length}) {
        std::copy(pattern.begin(), pattern.end(), subject.begin() + pos);
      }
      CheckSearchBatch(subject, pattern, 0, 50, false);

      // A run of a self-overlapping pattern around the window end. The
      // candidates after the window end that overlap the last match of the
      // window must be skipped.
      std::vector<uint8_t> repeated = Repeat('A', pattern_length);
      subject = Repeat('b', window_end + 300);
      std::fill_n(subject.begin(), pattern_length, 'A');
      std::fill_n(subject.begin() + window_end + delta, 3 * pattern_length + 1,
                  'A');
      CheckSearchBatch(subject, repeated, 0, 50, false);
    }
  }
}

TEST(SimdSearchOneByteBatchTest, Random) {
  base::RandomNumberGenerator rng(123);
  for (int iteration = 0; iteration < 10000; iteration++) {
    static constexpr uint8_t kAlphabet[] = {'a', 'b', 0x80, 0xFF};
    const int alphabet_size = 1 + rng.NextInt(4);
    const int pattern_length = 1 + rng.NextInt(rng.NextBool() ? 10 : 50);
    const int start_index = rng.NextInt(20);
    const int subject_length = start_index + pattern_length + rng.NextInt(350);
    std::vector<uint8_t> subject(subject_length);
    std::vector<uint8_t> pattern(pattern_length);
    for (uint8_t& c : subject) c = kAlphabet[rng.NextInt(alphabet_size)];
    for (uint8_t& c : pattern) c = kAlphabet[rng.NextInt(alphabet_size)];
    const int max_matches = 1 + rng.NextInt(60);
    CheckSearchBatch(subject, pattern, start_index, max_matches, true);
    CheckSearchBatch(subject, pattern, start_index, max_matches, false);
  }
}

#endif  // V8_SIMD_ONE_BYTE_SEARCH

}  // namespace internal
}  // namespace v8
