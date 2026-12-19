// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_SELF_DIFF_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_SELF_DIFF_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace redline {

class Builder;

namespace fast {
class Tree;
}  // namespace fast

// The line prefixes that a `SelfDiff` harness writes to fuzzout.
inline constexpr std::string_view kSelfDiffSentinel = "__SELFDIFF__ ";
inline constexpr std::string_view kSelfDiffBailSentinel = "__SELFDIFF_BAIL__ ";

// How one run of a `SelfDiff` harness ends. Each harness writes one of these
// names after `kSelfDiffBailSentinel` if it runs to its end.
enum class SelfDiffOutcome : uint8_t {
  kImpure,     // the 2 unoptimized runs gave different results
  kClone,      // the harness cannot clone the arguments
  kEarlyTier,  // optimized code was active after the unoptimized runs
  kThrow,      // the unoptimized run threw and optimized code ran
  kOk,         // the unoptimized run returned and optimized code ran
  kUnopt,      // no optimized code ran in the last call
};
inline constexpr int kNumSelfDiffOutcomes = 6;
const char* SelfDiffOutcomeName(SelfDiffOutcome outcome);

// The optimization tier that a `SelfDiff` harness requests.
enum class SelfDiffTier : uint8_t {
  kMaglev,
  kTopTier,
};

// A difference between the unoptimized run and the optimized run of one
// function, as a harness reports it after `kSelfDiffSentinel`.
struct SelfDiffReport {
  std::string fn;    // the name of the function
  std::string tier;  // "maglev" or "turbofan"
  std::string kind;  // "exc", "ret" or "arg"
  std::string ref;   // the canonical text of the unoptimized result
  std::string opt;   // the canonical text of the optimized result
  std::string id;    // identifies the harness (`VerifySelfDiffReport`)

  // The text that identifies equal reports of different programs.
  std::string Key() const;
};

// True when `kind` is "exc" and `ref` or `opt` is a `RangeError` with a
// stack-limit or allocation-limit message from V8. The tiers and the state of
// the heap change these limits. A `RangeError` without a message returns
// false. Keep this rule equal to `is_known_diff` in
// `tools/confirm_self_diff.py`.
bool IsKnownSelfDiff(const SelfDiffReport& report);

// Reads the `SelfDiff` lines of `fuzzout`. Adds each difference of an
// optimized tier to `reports`, and counts each outcome line in `outcomes`
// (`kNumSelfDiffOutcomes` entries). For a difference whose tier is "unopt",
// no optimized code ran in the last call: the tier request had no effect or
// the code deoptimized. When `unopt_diffs` is non-null, counts such
// differences in `*unopt_diffs` and does not add them to `reports`.
void ScanSelfDiffOutput(std::string_view fuzzout,
                        std::vector<SelfDiffReport>* reports,
                        uint64_t* outcomes, uint64_t* unopt_diffs = nullptr);

// True if `report` comes from a harness of `tree` that is as `SelfDiff` made
// it, and if the function of this harness passes the purity filter.
// A corpus file can already contain a harness, and a light mutation of
// `redline selfdiff` can change it or its function. A program can also write
// a sentinel line itself. Each harness has an id: the hash of its text.
// `redline selfdiff` calls this function for each report and saves only a
// report that passes.
bool VerifySelfDiffReport(fast::Tree* tree, const SelfDiffReport& report);

// Decides whether to save a report of a program and assigns its file name.
// Each report of a program gets at most 1 file, up to `selfdiff.max_saved`
// files in total and `selfdiff.max_saved_per_key` files for one report key.
class SelfDiffClaimer {
 public:
  // Returns `diff_<hash>.js`, or an empty string if the claimer already saw
  // this report for `source` or reached a file limit.
  std::string Claim(const SelfDiffReport& report, const std::string& source);

 private:
  std::mutex mutex_;
  std::unordered_set<std::string> seen_;
  std::unordered_map<std::string, int> key_counts_;
  int claimed_ = 0;
};

// Inserts a `SelfDiff` harness for one pure function of `builder`, and
// requests `tier`. The harness clones the arguments, calls the function 2
// times without optimization, requests `tier`, and calls the function again.
// If the results differ, the harness writes one `kSelfDiffSentinel` line to
// fuzzout. It never stops the target.
bool InsertSelfDiffHarness(Builder& builder, SelfDiffTier tier);

// For the selftest: why the purity filter of `SelfDiff` rejects the function
// that the binding `name` of the tree of `builder` holds. Returns an empty
// text if the filter accepts the function.
std::string SelfDiffRejectReasonForTest(Builder& builder,
                                        std::string_view name);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_SELF_DIFF_H_
