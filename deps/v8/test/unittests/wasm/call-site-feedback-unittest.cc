// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <initializer_list>
#include <type_traits>
#include <utility>

#include "src/base/unique-array.h"
#include "src/wasm/wasm-module.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8::internal::wasm {
namespace {

CallSiteFeedback MakePolymorphic(
    std::initializer_list<CallSiteFeedback::PolymorphicCase> cases) {
  return CallSiteFeedback{base::UniqueCopyOf(cases)};
}

static_assert(!std::is_copy_constructible_v<CallSiteFeedback>);
static_assert(!std::is_copy_assignable_v<CallSiteFeedback>);
static_assert(std::is_move_constructible_v<CallSiteFeedback>);
static_assert(std::is_move_assignable_v<CallSiteFeedback>);
#if defined(__clang__)
static_assert(std::is_nothrow_move_constructible_v<CallSiteFeedback>);
static_assert(std::is_nothrow_move_assignable_v<CallSiteFeedback>);
#endif

TEST(WasmCallSiteFeedbackTest, MoveConstructResetsSource) {
  CallSiteFeedback src = MakePolymorphic({{1, 10}, {2, 20}});
  src.set_has_non_inlineable_targets(true);

  CallSiteFeedback dst(std::move(src));
  EXPECT_EQ(dst.num_cases(), 2);
  EXPECT_EQ(dst.function_index(0), 1);
  EXPECT_EQ(dst.call_count(0), 10);
  EXPECT_EQ(dst.function_index(1), 2);
  EXPECT_EQ(dst.call_count(1), 20);
  EXPECT_TRUE(dst.has_non_inlineable_targets());
  EXPECT_FALSE(dst.is_megamorphic());

  // Moved-from instance is reset to the invalid state.
  EXPECT_EQ(src.num_cases(), 0);
  EXPECT_FALSE(src.has_non_inlineable_targets());
  EXPECT_FALSE(src.is_megamorphic());
}

TEST(WasmCallSiteFeedbackTest, MoveAssignOverwritesAndResetsSource) {
  CallSiteFeedback dst = MakePolymorphic({{1, 10}, {2, 20}});
  CallSiteFeedback src = MakePolymorphic({{3, 30}, {4, 40}, {5, 50}});
  src.set_has_non_inlineable_targets(true);

  // Overwriting a polymorphic instance must free its old storage without leak.
  dst = std::move(src);
  EXPECT_EQ(dst.num_cases(), 3);
  EXPECT_EQ(dst.function_index(0), 3);
  EXPECT_EQ(dst.call_count(0), 30);
  EXPECT_EQ(dst.function_index(2), 5);
  EXPECT_EQ(dst.call_count(2), 50);
  EXPECT_TRUE(dst.has_non_inlineable_targets());
  EXPECT_FALSE(dst.is_megamorphic());

  EXPECT_EQ(src.num_cases(), 0);
  EXPECT_FALSE(src.has_non_inlineable_targets());
  EXPECT_FALSE(src.is_megamorphic());

  // Overwrite polymorphic storage with monomorphic, then megamorphic.
  dst = CallSiteFeedback{7, 70};
  EXPECT_EQ(dst.num_cases(), 1);
  EXPECT_EQ(dst.function_index(0), 7);
  EXPECT_EQ(dst.call_count(0), 70);
  EXPECT_FALSE(dst.has_non_inlineable_targets());
  EXPECT_FALSE(dst.is_megamorphic());

  CallSiteFeedback mega = CallSiteFeedback::CreateMegamorphic();
  mega.set_has_non_inlineable_targets(true);
  dst = std::move(mega);
  EXPECT_EQ(dst.num_cases(), 0);
  EXPECT_TRUE(dst.is_megamorphic());
  EXPECT_TRUE(dst.has_non_inlineable_targets());
  EXPECT_FALSE(mega.is_megamorphic());
  EXPECT_FALSE(mega.has_non_inlineable_targets());
}

TEST(WasmCallSiteFeedbackTest, SelfMoveAssignPreservesState) {
  CallSiteFeedback feedback = MakePolymorphic({{11, 110}, {12, 120}});
  feedback.set_has_non_inlineable_targets(true);

  CallSiteFeedback& alias = feedback;
  feedback = std::move(alias);

  EXPECT_EQ(feedback.num_cases(), 2);
  EXPECT_EQ(feedback.function_index(0), 11);
  EXPECT_EQ(feedback.call_count(0), 110);
  EXPECT_EQ(feedback.function_index(1), 12);
  EXPECT_EQ(feedback.call_count(1), 120);
  EXPECT_TRUE(feedback.has_non_inlineable_targets());
  EXPECT_FALSE(feedback.is_megamorphic());
}

}  // namespace
}  // namespace v8::internal::wasm
