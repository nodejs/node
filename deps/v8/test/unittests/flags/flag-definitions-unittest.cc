// Copyright 2006-2008 the V8 project authors. All rights reserved.
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
//     * Neither the name of Google Inc. nor the names of its
//       contributors may be used to endorse or promote products derived
//       from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <stdlib.h>

#include "src/flags/flags-impl.h"
#include "src/flags/flags.h"
#include "src/init/v8.h"
#include "test/common/flag-utils.h"
#include "test/unittests/fuzztest.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal {

class FlagDefinitionsTest : public ::testing::Test {
 public:
  void SetUp() override { FlagList::EnforceFlagImplications(); }
};

void TestDefault() {
  CHECK(v8_flags.testing_bool_flag);
  CHECK_EQ(13, v8_flags.testing_int_flag);
  CHECK_EQ(2.5, v8_flags.testing_float_flag);
  CHECK_EQ(0, strcmp(v8_flags.testing_string_flag, "Hello, world!"));
}

TEST_F(FlagDefinitionsTest, Default) { TestDefault(); }

TEST_F(FlagDefinitionsTest, Flags1) { FlagList::PrintHelp(); }

TEST_F(FlagDefinitionsTest, Flags2) {
  int argc = 8;
  const char* argv[] = {"Test2",
                        "-notesting-bool-flag",
                        "--notesting-maybe-bool-flag",
                        "notaflag",
                        "--testing_int_flag=77",
                        "-testing_float_flag=.25",
                        "--testing_string_flag",
                        "no way!"};
  CHECK_EQ(0, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                false));
  CHECK_EQ(8, argc);
  CHECK(!v8_flags.testing_bool_flag);
  CHECK(v8_flags.testing_maybe_bool_flag.value().has_value());
  CHECK(!v8_flags.testing_maybe_bool_flag.value().value());
  CHECK_EQ(77, v8_flags.testing_int_flag);
  CHECK_EQ(.25, v8_flags.testing_float_flag);
  CHECK_EQ(0, strcmp(v8_flags.testing_string_flag, "no way!"));
}

TEST_F(FlagDefinitionsTest, Flags2b) {
  const char* str =
      " -notesting-bool-flag notaflag   --testing_int_flag=77 "
      "-notesting-maybe-bool-flag   "
      "-testing_float_flag=.25  "
      "--testing_string_flag   no_way!  ";
  CHECK_EQ(0, FlagList::SetFlagsFromString(str, strlen(str)));
  CHECK(!v8_flags.testing_bool_flag);
  CHECK(v8_flags.testing_maybe_bool_flag.value().has_value());
  CHECK(!v8_flags.testing_maybe_bool_flag.value().value());
  CHECK_EQ(77, v8_flags.testing_int_flag);
  CHECK_EQ(.25, v8_flags.testing_float_flag);
  CHECK_EQ(0, strcmp(v8_flags.testing_string_flag, "no_way!"));
}

TEST_F(FlagDefinitionsTest, Flags3) {
  int argc = 9;
  const char* argv[] = {"Test3",
                        "--testing_bool_flag",
                        "--testing-maybe-bool-flag",
                        "notaflag",
                        "--testing_int_flag",
                        "-666",
                        "--testing_float_flag",
                        "-12E10",
                        "-testing-string-flag=foo-bar"};
  CHECK_EQ(0, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK_EQ(2, argc);
  CHECK(v8_flags.testing_bool_flag);
  CHECK(v8_flags.testing_maybe_bool_flag.value().has_value());
  CHECK(v8_flags.testing_maybe_bool_flag.value().value());
  CHECK_EQ(-666, v8_flags.testing_int_flag);
  CHECK_EQ(-12E10, v8_flags.testing_float_flag);
  CHECK_EQ(0, strcmp(v8_flags.testing_string_flag, "foo-bar"));
}

TEST_F(FlagDefinitionsTest, Flags3b) {
  const char* str =
      "--testing_bool_flag --testing-maybe-bool-flag notaflag "
      "--testing_int_flag -666 "
      "--testing_float_flag -12E10 "
      "-testing-string-flag=foo-bar";
  CHECK_EQ(0, FlagList::SetFlagsFromString(str, strlen(str)));
  CHECK(v8_flags.testing_bool_flag);
  CHECK(v8_flags.testing_maybe_bool_flag.value().has_value());
  CHECK(v8_flags.testing_maybe_bool_flag.value().value());
  CHECK_EQ(-666, v8_flags.testing_int_flag);
  CHECK_EQ(-12E10, v8_flags.testing_float_flag);
  CHECK_EQ(0, strcmp(v8_flags.testing_string_flag, "foo-bar"));
}

TEST_F(FlagDefinitionsTest, Flags4) {
  int argc = 3;
  const char* argv[] = {"Test4", "--testing_bool_flag", "--foo"};
  CHECK_EQ(0, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK_EQ(2, argc);
  CHECK(!v8_flags.testing_maybe_bool_flag.value().has_value());
}

TEST_F(FlagDefinitionsTest, Flags4b) {
  const char* str = "--testing_bool_flag --foo";
  CHECK_EQ(2, FlagList::SetFlagsFromString(str, strlen(str)));
  CHECK(!v8_flags.testing_maybe_bool_flag.value().has_value());
}

TEST_F(FlagDefinitionsTest, Flags5) {
  int argc = 2;
  const char* argv[] = {"Test5", "--testing_int_flag=\"foobar\""};
  CHECK_EQ(1, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK_EQ(2, argc);
}

TEST_F(FlagDefinitionsTest, Flags5b) {
  const char* str = "                     --testing_int_flag=\"foobar\"";
  CHECK_EQ(1, FlagList::SetFlagsFromString(str, strlen(str)));
}

TEST_F(FlagDefinitionsTest, Flags6) {
  int argc = 4;
  const char* argv[] = {"Test5", "--testing-int-flag", "0",
                        "--testing_float_flag"};
  CHECK_EQ(3, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK_EQ(2, argc);
}

TEST_F(FlagDefinitionsTest, Flags6b) {
  const char* str = "       --testing-int-flag 0      --testing_float_flag    ";
  CHECK_EQ(3, FlagList::SetFlagsFromString(str, strlen(str)));
}

TEST_F(FlagDefinitionsTest, AssignReadOnlyStringFlag) {
  const char* str = "--print-opt-code-filter=MEH";
  CHECK_EQ(0, FlagList::SetFlagsFromString(str, strlen(str)));
}

TEST_F(FlagDefinitionsTest, RejectNegativeUnsignedFlagAndKeepDefault) {
  int argc = 2;
  const char* argv[] = {"Test", "--cpu-profiler-sampling-interval=-100"};
  CHECK_EQ(1, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK_EQ(1000u, v8_flags.cpu_profiler_sampling_interval.value());
}

TEST_F(FlagDefinitionsTest, FlagsRemoveIncomplete) {
  // Test that processed command line arguments are removed, even
  // if the list of arguments ends unexpectedly.
  int argc = 3;
  const char* argv[] = {"", "--testing-bool-flag", "--expose-gc-as"};
  CHECK_EQ(2, FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv),
                                                true));
  CHECK(argv[1]);
  CHECK_EQ(2, argc);
}

TEST_F(FlagDefinitionsTest, FlagsJitlessImplications) {
  if (v8_flags.jitless) {
    // Double-check implications work as expected. Our implication system is
    // fairly primitive and can break easily depending on the implication
    // definition order in flag-definitions.h.
    CHECK(!v8_flags.turbofan);
    CHECK(!v8_flags.maglev);
    CHECK(!v8_flags.sparkplug);
#if V8_ENABLE_WEBASSEMBLY
    CHECK(!v8_flags.wasm_lazy_compilation);
#endif  // V8_ENABLE_WEBASSEMBLY
  }
}

TEST_F(FlagDefinitionsTest, FlagsDisableOptimizingCompilersImplications) {
  if (v8_flags.disable_optimizing_compilers) {
    // Double-check implications work as expected. Our implication system is
    // fairly primitive and can break easily depending on the implication
    // definition order in flag-definitions.h.
    CHECK(!v8_flags.turbofan);
    CHECK(!v8_flags.turboshaft);
    CHECK(!v8_flags.maglev);
#ifdef V8_ENABLE_WEBASSEMBLY
    CHECK(!v8_flags.wasm_tier_up);
    CHECK(!v8_flags.wasm_dynamic_tiering);
#endif  // V8_ENABLE_WEBASSEMBLY
  }
}

TEST_F(FlagDefinitionsTest, FreezeFlags) {
  // Before freezing, we can arbitrarily change values.
  CHECK_EQ(13, v8_flags.testing_int_flag);  // Initial (default) value.
  v8_flags.testing_int_flag.Set(27);
  CHECK_EQ(27, v8_flags.testing_int_flag);

  // Get a direct pointer to the flag storage.
  static_assert(sizeof(v8_flags.testing_int_flag) == sizeof(int));
  int* direct_testing_int_ptr =
      reinterpret_cast<int*>(&v8_flags.testing_int_flag);
  CHECK_EQ(27, *direct_testing_int_ptr);
  *direct_testing_int_ptr = 42;
  CHECK_EQ(42, v8_flags.testing_int_flag);

  // Now freeze flags. Accesses via the API and via the direct pointer should
  // both crash.
  FlagList::FreezeFlags();
  // Accessing via the API fails with a CHECK.
  ASSERT_DEATH_IF_SUPPORTED(v8_flags.testing_int_flag.Set(41),
                            "Check failed: !IsFrozen\\(\\)");
  ASSERT_DEATH_IF_SUPPORTED(v8_flags.testing_int_flag.Overwrite(41),
                            "Check failed: !IsFrozen\\(\\)");
  // Writing to the memory directly results in a segfault.
  ASSERT_DEATH_IF_SUPPORTED(*direct_testing_int_ptr = 41, "");
  // We can still read the old value.
  CHECK_EQ(42, v8_flags.testing_int_flag);
  CHECK_EQ(42, *direct_testing_int_ptr);
}

struct FlagAndName {
  FlagValue<bool>* value;
  const char* name;
  const char* test_name;
};

class ExperimentalFlagImplicationTest
    : public ::testing::TestWithParam<FlagAndName> {};

// Check that no experimental feature is enabled; this is executed for different
// {FlagAndName} combinations.
TEST_P(ExperimentalFlagImplicationTest, TestExperimentalNotEnabled) {
  SaveFlags save_flags;
  FlagList::EnforceFlagImplications();

  // --experimental should normally be disabled by default. Note that unittests
  // do not normally get executed in variants for experimental features.
  // However, there may be exceptions and also the tests may run locally with
  // experimental flags explicitly set. In such cases, i.e., if experimental was
  // already enabled, this test must take it into account.
  bool already_in_experimental = v8_flags.experimental;

  auto [flag_value, flag_name, test_name] = GetParam();
  CHECK_EQ(flag_value == nullptr, flag_name == nullptr);

  if (flag_name) {
    int argc = 2;
    const char* argv[] = {"", flag_name};
    CHECK_EQ(0, FlagList::SetFlagsFromCommandLine(
                    &argc, const_cast<char**>(argv), false));
    CHECK(*flag_value);
  }

  // Always enforce implications before checking if --experimental is set.
  FlagList::EnforceFlagImplications();

  // If experimental was already enabled, we don't expect this to have changed.
  if (already_in_experimental) {
    if (!v8_flags.experimental) {
      FATAL("--experimental was enabled and then disabled");
    }
    return;
  }

  if (v8_flags.experimental) {
    if (flag_value == nullptr) {
      FATAL("--experimental is enabled by default");
    } else {
      FATAL("--experimental is implied by %s", flag_name);
    }
  }
}

// Check that --test-only-unsafe is not enabled by default or implied by any of
// the tested {FlagAndName} combinations.
TEST_P(ExperimentalFlagImplicationTest, TestUnsafeNotEnabled) {
  SaveFlags save_flags;
  FlagList::EnforceFlagImplications();

  // In case unittests are executed with an unsafe flag (e.g. on PKU bots with
  // --force-memory-protection-keys), this test must take it into account.
  bool already_in_unsafe = v8_flags.test_only_unsafe;

  auto [flag_value, flag_name, test_name] = GetParam();
  CHECK_EQ(flag_value == nullptr, flag_name == nullptr);

  if (flag_name) {
    int argc = 2;
    const char* argv[] = {"", flag_name};
    CHECK_EQ(0, FlagList::SetFlagsFromCommandLine(
                    &argc, const_cast<char**>(argv), false));
    CHECK(*flag_value);
    FlagList::EnforceFlagImplications();
  }

  if (already_in_unsafe) {
    if (!v8_flags.test_only_unsafe) {
      FATAL("--test-only-unsafe was enabled and then disabled");
    }
    return;
  }

  if (v8_flags.test_only_unsafe) {
    if (flag_value == nullptr) {
      FATAL("--test-only-unsafe is enabled by default");
    } else {
      FATAL("--test-only-unsafe is implied by %s", flag_name);
    }
  }
}

std::string FlagNameToTestName(::testing::TestParamInfo<FlagAndName> info) {
  return info.param.test_name;
}

// MVSC does not like an "#if" inside of a macro, hence define this list outside
// of INSTANTIATE_TEST_SUITE_P.
auto GetFlagImplicationTestVariants() {
  return ::testing::Values(
      FlagAndName{nullptr, nullptr, "Default"},
      FlagAndName{&v8_flags.future, "--future", "Future"},
#if V8_ENABLE_WEBASSEMBLY
      FlagAndName{&v8_flags.wasm_staging, "--wasm-staging", "WasmStaging"},
#endif  // V8_ENABLE_WEBASSEMBLY
      FlagAndName{&v8_flags.harmony, "--harmony", "Harmony"});
}

INSTANTIATE_TEST_SUITE_P(ExperimentalFlagImplication,
                         ExperimentalFlagImplicationTest,
                         GetFlagImplicationTestVariants(), FlagNameToTestName);

TEST(FlagContradictionsTest, ResolvesContradictions) {
#ifdef V8_ENABLE_MAGLEV
  {
    SaveFlags save_flags;
    int argc = 4;
    const char* argv[] = {"Test", "--fuzzing", "--stress-maglev", "--jitless"};
    FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv), false);
    CHECK(v8_flags.fuzzing);
    CHECK(v8_flags.jitless);
    CHECK(v8_flags.stress_maglev);
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.fuzzing);
    CHECK(!v8_flags.jitless);
    CHECK(v8_flags.stress_maglev);
  }
#endif
  {
    SaveFlags save_flags;
    int argc = 4;
    const char* argv[] = {"Test", "--fuzzing", "--hole-fuzzing",
                          "--assert-types"};
    FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv), false);
    CHECK(v8_flags.fuzzing);
    CHECK(v8_flags.hole_fuzzing);
    CHECK(v8_flags.assert_types);
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.fuzzing);
    CHECK(v8_flags.hole_fuzzing);
    CHECK(!v8_flags.assert_types);
  }
}

TEST(FlagContradictionsTest, ResolvesNegContradictions) {
#ifdef V8_ENABLE_MAGLEV
  {
    int argc = 4;
    const char* argv[] = {"Test", "--fuzzing", "--no-turbofan",
                          "--always-osr-from-maglev"};
    FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv), false);
    CHECK(v8_flags.fuzzing);
    CHECK(!v8_flags.turbofan);
    CHECK(v8_flags.always_osr_from_maglev);
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.fuzzing);
    CHECK(!v8_flags.turbofan);
    CHECK(!v8_flags.always_osr_from_maglev);
    CHECK_EQ(v8_flags.osr_from_maglev, 0);
  }
  {
    int argc = 4;
    const char* argv[] = {"Test", "--fuzzing", "--no-turbofan",
                          "--osr-from-maglev=4"};
    FlagList::SetFlagsFromCommandLine(&argc, const_cast<char**>(argv), false);
    CHECK(v8_flags.fuzzing);
    CHECK(!v8_flags.turbofan);
    CHECK_EQ(v8_flags.osr_from_maglev, 4);
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.fuzzing);
    CHECK(!v8_flags.turbofan);
    CHECK_EQ(v8_flags.osr_from_maglev, 0);
  }
#endif
}

const char* smallerValues[] = {"", "--a", "--a-b-c", "--a_b_c"};
const char* largerValues[] = {"--a-c-b", "--a_c_b",   "--a_b_d",
                              "--a-b-d", "--a_b_c_d", "--a-b-c-d"};

TEST(FlagHelpersTest, CompareDifferentFlags) {
  TRACED_FOREACH(const char*, smaller, smallerValues) {
    TRACED_FOREACH(const char*, larger, largerValues) {
      CHECK_EQ(-1, FlagHelpers::FlagNamesCmp(smaller, larger));
      CHECK_EQ(1, FlagHelpers::FlagNamesCmp(larger, smaller));
    }
  }
}

void CheckEqualFlags(const char* f1, const char* f2) {
  CHECK(FlagHelpers::EqualNames(f1, f2));
  CHECK(FlagHelpers::EqualNames(f2, f1));
}

TEST(FlagHelpersTest, CompareSameFlags) {
  CheckEqualFlags("", "");
  CheckEqualFlags("--a", "--a");
  CheckEqualFlags("--a-b-c", "--a_b_c");
  CheckEqualFlags("--a-b-c", "--a-b-c");
}

void CheckFlagInvariants(const std::string& s1, const std::string& s2) {
  const char* f1 = s1.c_str();
  const char* f2 = s2.c_str();
  CHECK_EQ(-FlagHelpers::FlagNamesCmp(f1, f2),
           FlagHelpers::FlagNamesCmp(f2, f1));
  CHECK(FlagHelpers::EqualNames(f1, f1));
  CHECK(FlagHelpers::EqualNames(f2, f2));
}

V8_FUZZ_TEST(FlagHelpersFuzzTest, CheckFlagInvariants)
    .WithDomains(fuzztest::AsciiString(), fuzztest::AsciiString());

TEST(FlagInternalsTest, LookupFlagByName) {
  CHECK_EQ(0, strcmp("trace_opt", FindFlagByName("trace_opt")->name()));
  CHECK_EQ(0, strcmp("trace_opt", FindFlagByName("trace-opt")->name()));
  CHECK_EQ(nullptr, FindFlagByName("trace?opt"));
#ifdef V8_ENABLE_TURBOFAN
  CHECK_EQ(FindFlagByName("turbofan"), FindFlagByName("opt"));
#endif
  CHECK_EQ(
      0, strcmp("float-flag", FindFlagByName("testing_float_flag")->comment()));
#if defined(V8_ENABLE_WEBASSEMBLY) && !defined(V8_ENABLE_DRUMBRAKE)
  CHECK_EQ(0, strcmp("", FindFlagByName("wasm_jitless_if_available_for_testing")
                             ->comment()));
#endif
#ifndef V8_ENABLE_DEBUG_CODE
  CHECK_EQ(0, strcmp("", FindFlagByName("debug_code")->comment()));
#endif
}

TEST(FlagInternalsTest, LookupAllFlagsByName) {
  for (const Flag& flag : Flags()) {
    CHECK_EQ(&flag, FindFlagByName(flag.name()));
  }
}

TEST(FlagInternalsTest, LookupAllFlagsByPointer) {
  for (const Flag& flag : Flags()) {
    if (flag.IsReadOnly()) continue;
    CHECK_EQ(&flag, FindFlagByPointer(flag.valptr_));
  }
}

TEST(FlagInternalsTest, LookupAllImplicationFlagsByName) {
  for (const Flag& flag : Flags()) {
    CHECK_EQ(&flag, FindImplicationFlagByName(flag.name()));
    auto name_with_suffix = std::string(flag.name()) + " < 3";
    CHECK_EQ(&flag, FindImplicationFlagByName(name_with_suffix.c_str()));
  }
}

TEST(FlagInternalsTest, ImplicationOrderShouldNotMatter) {
  v8_flags.testing_bool_flag_C.Set(true);
  FlagList::EnforceFlagImplications();
  CHECK(v8_flags.testing_bool_flag_C);
  CHECK(!v8_flags.testing_bool_flag_B);
  CHECK(!v8_flags.testing_bool_flag_A);
}

TEST_F(FlagDefinitionsTest, FlagValueSetChecksContradictions) {
  SaveFlags save_flags;
  v8_flags.flag_processing_mode.Set("abort-on-error");
  {
    SaveFlags inner_save;
    v8_flags.testing_bool_flag.Set(true);
    // Setting the same boolean value again is allowed.
    v8_flags.testing_bool_flag.Set(true);
    // Setting a contradictory boolean value fails.
    ASSERT_DEATH_IF_SUPPORTED(
        v8_flags.testing_bool_flag.Set(false),
        "Command-line provided flag --testing-bool-flag specified as both true "
        "and false");
    // Overwriting bypasses contradiction checks.
    v8_flags.testing_bool_flag.Overwrite(false);
    CHECK(!v8_flags.testing_bool_flag);
  }
  // {SaveFlags} and {FlagScope} restore flag metadata, so setting the flag to
  // different values across sequential scopes succeeds.
  {
    FlagScope<bool> scope(&v8_flags.testing_bool_flag, false);
    CHECK(!v8_flags.testing_bool_flag);
  }
  {
    FlagScope<bool> scope(&v8_flags.testing_bool_flag, true);
    CHECK(v8_flags.testing_bool_flag);
  }
}

TEST_F(FlagDefinitionsTest, UnsafeFlagImpliesTestOnlyUnsafe) {
  if (v8_flags.test_only_unsafe) {
    // Unittests were invoked with an explicit unsafe flag (e.g. PKU bots with
    // --force-memory-protection-keys).
    return;
  }
  {
    SaveFlags save_flags;
    v8_flags.expose_trigger_failure.Set(true);
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.expose_trigger_failure);
    CHECK(v8_flags.test_only_unsafe);
  }
  {
    SaveFlags save_flags;
    v8_flags.parallel_compile_tasks_for_eager_toplevel.Set(true);
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.parallel_compile_tasks_for_eager_toplevel);
    CHECK(v8_flags.lazy_compile_dispatcher);
    CHECK(v8_flags.test_only_unsafe);
  }
#if V8_ENABLE_WEBASSEMBLY
  {
    SaveFlags save_flags;
    v8_flags.wasm_bounds_checks.Set(false);
    FlagList::EnforceFlagImplications();
    CHECK(!v8_flags.wasm_bounds_checks);
    CHECK(v8_flags.test_only_unsafe);
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  {
    SaveFlags save_flags;
    v8_flags.gc_fake_mmap.Set("/tmp/foo");
    FlagList::EnforceFlagImplications();
    CHECK_EQ(0, strcmp(v8_flags.gc_fake_mmap, "/tmp/foo"));
    CHECK(v8_flags.test_only_unsafe);
  }
  {
    // Test conditional DISALLOW_UNSAFE_FLAG_IF: a non-default valid stack size
    // should not imply --test-only-unsafe, but an invalid one should.
    SaveFlags save_flags;
    v8_flags.stack_size.Set(100);
    FlagList::EnforceFlagImplications();
    CHECK_EQ(100, v8_flags.stack_size);
    CHECK(!v8_flags.test_only_unsafe);
  }
  {
    SaveFlags save_flags;
    v8_flags.stack_size.Set(40);
    FlagList::EnforceFlagImplications();
    CHECK_EQ(40, v8_flags.stack_size);
    CHECK(v8_flags.test_only_unsafe);
  }
}

TEST_F(FlagDefinitionsTest, FuzzingImpliesDisallowUnsafeFlags) {
  {
    // Setting --disallow-unsafe-flags alone should not imply --fuzzing.
    SaveFlags save_flags;
    v8_flags.disallow_unsafe_flags.Set(true);
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.disallow_unsafe_flags);
    CHECK(!v8_flags.fuzzing);
  }
  {
    // Setting --fuzzing should imply --disallow-unsafe-flags and reset unsafe
    // flags to their defaults without aborting.
    SaveFlags save_flags;
    const char* str =
        "--fuzzing --mock-arraybuffer-allocator --gc-fake-mmap=/tmp/x "
        "--csa-trap-on-node=stub,1"
#ifdef DEBUG
        " --turboshaft-opt-bisect-break=50 --turboshaft-opt-bisect-limit=100"
#endif
#if V8_ENABLE_WEBASSEMBLY
        " --wasm-max-code-space-size-mb=2000"
#endif
        " --expose-trigger-failure --stack-size=40"
        " --parallel-compile-tasks-for-eager-toplevel"
        " --parallel-compile-tasks-for-lazy --lazy-compile-dispatcher";
    CHECK_EQ(0, FlagList::SetFlagsFromString(str, strlen(str)));
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.fuzzing);
    CHECK(v8_flags.disallow_unsafe_flags);
    CHECK(!v8_flags.mock_arraybuffer_allocator);
    CHECK_EQ(0, strcmp("/tmp/__v8_gc__", v8_flags.gc_fake_mmap));
    CHECK_EQ(nullptr, v8_flags.csa_trap_on_node);
#ifdef DEBUG
    CHECK_EQ(std::numeric_limits<uint64_t>::max(),
             v8_flags.turboshaft_opt_bisect_break);
    CHECK_EQ(std::numeric_limits<uint64_t>::max(),
             v8_flags.turboshaft_opt_bisect_limit);
#endif
#if V8_ENABLE_WEBASSEMBLY
    CHECK_EQ(kDefaultMaxWasmCodeSpaceSizeMb,
             v8_flags.wasm_max_code_space_size_mb);
#endif
    CHECK(!v8_flags.expose_trigger_failure);
    CHECK_EQ(V8_DEFAULT_STACK_SIZE_KB, v8_flags.stack_size);
    CHECK(!v8_flags.parallel_compile_tasks_for_eager_toplevel);
    CHECK(!v8_flags.parallel_compile_tasks_for_lazy);
    CHECK(!v8_flags.lazy_compile_dispatcher);
    CHECK(!v8_flags.test_only_unsafe);
  }
}

TEST_F(FlagDefinitionsTest, CorrectnessFuzzerSuppressionsIsDeveloperOnly) {
  SaveFlags save_flags;
  v8_flags.correctness_fuzzer_suppressions.Set(true);
  FlagList::EnforceFlagImplications();
  CHECK(v8_flags.correctness_fuzzer_suppressions);
  CHECK(v8_flags.developer_only_features);
}

#ifdef V8_CODE_COMMENTS
TEST_F(FlagDefinitionsTest, CodeCommentsIsDeveloperOnly) {
  SaveFlags save_flags;
  v8_flags.code_comments.Set(true);
  FlagList::EnforceFlagImplications();
  CHECK(v8_flags.code_comments);
  CHECK(v8_flags.developer_only_features);
}
#endif  // V8_CODE_COMMENTS

#ifdef ENABLE_GDB_JIT_INTERFACE
TEST_F(FlagDefinitionsTest, GdbJitFlagsAreDeveloperOnly) {
  {
    SaveFlags save_flags;
    v8_flags.gdbjit.Set(true);
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.gdbjit);
    CHECK(v8_flags.developer_only_features);
  }
  {
    SaveFlags save_flags;
    const char* str =
        "--fuzzing --disallow-developer-only-features --gdbjit --gdbjit-full "
        "--gdbjit-dump --maglev-gdbjit --torque-dwarf";
    CHECK_EQ(0, FlagList::SetFlagsFromString(str, strlen(str)));
    FlagList::ResolveContradictionsWhenFuzzing();
    FlagList::EnforceFlagImplications();
    CHECK(v8_flags.disallow_developer_only_features);
    CHECK(!v8_flags.gdbjit);
    CHECK(!v8_flags.gdbjit_full);
    CHECK(!v8_flags.gdbjit_dump);
    CHECK(!v8_flags.maglev_gdbjit);
    CHECK(!v8_flags.torque_dwarf);
  }
}
#endif  // ENABLE_GDB_JIT_INTERFACE

TEST_F(FlagDefinitionsTest, HeapSizeFlagsIgnoredInHash) {
  SaveFlags save_flags;
  const uint32_t base_hash = FlagList::Hash();
  v8_flags.min_semi_space_size.Set(v8_flags.min_semi_space_size + 1);
  v8_flags.max_semi_space_size.Set(v8_flags.max_semi_space_size + 1);
  v8_flags.min_old_space_size.Set(v8_flags.min_old_space_size + 1);
  v8_flags.max_old_space_size.Set(v8_flags.max_old_space_size + 1);
  v8_flags.max_heap_size.Set(v8_flags.max_heap_size + 1);
  v8_flags.initial_old_space_size.Set(v8_flags.initial_old_space_size + 1);
  v8_flags.initial_heap_size.Set(v8_flags.initial_heap_size + 1);
  EXPECT_EQ(base_hash, FlagList::Hash());
}

TEST_F(FlagDefinitionsTest, ExposeGcIgnoredInHash) {
  SaveFlags save_flags;
  const uint32_t base_hash = FlagList::Hash();
  v8_flags.expose_gc.Set(true);
  EXPECT_EQ(base_hash, FlagList::Hash());
  v8_flags.expose_gc_as.Set("collect");
  EXPECT_EQ(base_hash, FlagList::Hash());
}

}  // namespace v8::internal
