// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/wasm-code-manager.h"

#include "src/wasm/compilation-environment-inl.h"
#include "src/wasm/function-compiler.h"
#include "src/wasm/jump-table-assembler.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-objects-inl.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/common/wasm/wasm-module-runner.h"
#include "test/unittests/test-utils.h"
#include "testing/gmock/include/gmock/gmock.h"

namespace v8 {
namespace internal {
namespace wasm {
namespace wasm_heap_unittest {

class DisjointAllocationPoolTest : public ::testing::Test {
 public:
  void CheckPool(const DisjointAllocationPool& mem,
                 std::initializer_list<base::AddressRegion> expected_regions);
  void CheckRange(base::AddressRegion region1, base::AddressRegion region2);
  DisjointAllocationPool Make(
      std::initializer_list<base::AddressRegion> regions);
};

void DisjointAllocationPoolTest::CheckPool(
    const DisjointAllocationPool& mem,
    std::initializer_list<base::AddressRegion> expected_regions) {
  const auto& regions = mem.regions();
  EXPECT_EQ(regions.size(), expected_regions.size());
  auto iter = expected_regions.begin();
  for (auto it = regions.begin(), e = regions.end(); it != e; ++it, ++iter) {
    EXPECT_EQ(*it, *iter);
  }
}

void DisjointAllocationPoolTest::CheckRange(base::AddressRegion region1,
                                            base::AddressRegion region2) {
  EXPECT_EQ(region1, region2);
}

DisjointAllocationPool DisjointAllocationPoolTest::Make(
    std::initializer_list<base::AddressRegion> regions) {
  DisjointAllocationPool ret;
  for (auto& region : regions) {
    ret.Merge(region);
  }
  return ret;
}

TEST_F(DisjointAllocationPoolTest, ConstructEmpty) {
  DisjointAllocationPool a;
  EXPECT_TRUE(a.IsEmpty());
  CheckPool(a, {});
  a.Merge({1, 4});
  CheckPool(a, {{1, 4}});
}

TEST_F(DisjointAllocationPoolTest, ConstructWithRange) {
  DisjointAllocationPool a({1, 4});
  EXPECT_FALSE(a.IsEmpty());
  CheckPool(a, {{1, 4}});
}

TEST_F(DisjointAllocationPoolTest, SimpleExtract) {
  DisjointAllocationPool a = Make({{1, 4}});
  base::AddressRegion b = a.Allocate(2);
  CheckPool(a, {{3, 2}});
  CheckRange(b, {1, 2});
  a.Merge(b);
  CheckPool(a, {{1, 4}});
  EXPECT_EQ(a.regions().size(), uint32_t{1});
  EXPECT_EQ(a.regions().begin()->begin(), uint32_t{1});
  EXPECT_EQ(a.regions().begin()->end(), uint32_t{5});
}

TEST_F(DisjointAllocationPoolTest, ExtractAll) {
  DisjointAllocationPool a({1, 4});
  base::AddressRegion b = a.Allocate(4);
  CheckRange(b, {1, 4});
  EXPECT_TRUE(a.IsEmpty());
  a.Merge(b);
  CheckPool(a, {{1, 4}});
}

TEST_F(DisjointAllocationPoolTest, FailToExtract) {
  DisjointAllocationPool a = Make({{1, 4}});
  base::AddressRegion b = a.Allocate(5);
  CheckPool(a, {{1, 4}});
  EXPECT_TRUE(b.is_empty());
}

TEST_F(DisjointAllocationPoolTest, FailToExtractExact) {
  DisjointAllocationPool a = Make({{1, 4}, {10, 4}});
  base::AddressRegion b = a.Allocate(5);
  CheckPool(a, {{1, 4}, {10, 4}});
  EXPECT_TRUE(b.is_empty());
}

TEST_F(DisjointAllocationPoolTest, ExtractExact) {
  DisjointAllocationPool a = Make({{1, 4}, {10, 5}});
  base::AddressRegion b = a.Allocate(5);
  CheckPool(a, {{1, 4}});
  CheckRange(b, {10, 5});
}

TEST_F(DisjointAllocationPoolTest, Merging) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}});
  a.Merge({15, 5});
  CheckPool(a, {{10, 15}});
}

TEST_F(DisjointAllocationPoolTest, MergingFirst) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}});
  a.Merge({5, 5});
  CheckPool(a, {{5, 10}, {20, 5}});
}

TEST_F(DisjointAllocationPoolTest, MergingAbove) {
  DisjointAllocationPool a = Make({{10, 5}, {25, 5}});
  a.Merge({20, 5});
  CheckPool(a, {{10, 5}, {20, 10}});
}

TEST_F(DisjointAllocationPoolTest, MergingMore) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}, {30, 5}});
  a.Merge({15, 5});
  a.Merge({25, 5});
  CheckPool(a, {{10, 25}});
}

TEST_F(DisjointAllocationPoolTest, MergingSkip) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}, {30, 5}});
  a.Merge({25, 5});
  CheckPool(a, {{10, 5}, {20, 15}});
}

TEST_F(DisjointAllocationPoolTest, MergingSkipLargerSrc) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}, {30, 5}});
  a.Merge({25, 5});
  a.Merge({35, 5});
  CheckPool(a, {{10, 5}, {20, 20}});
}

TEST_F(DisjointAllocationPoolTest, MergingSkipLargerSrcWithGap) {
  DisjointAllocationPool a = Make({{10, 5}, {20, 5}, {30, 5}});
  a.Merge({25, 5});
  a.Merge({36, 4});
  CheckPool(a, {{10, 5}, {20, 15}, {36, 4}});
}

using WasmCodeLookupCacheTest = TestWithNativeContext;

TEST_F(WasmCodeLookupCacheTest, StaleNegativeEntryInvalidatedOnNewCodeSpace) {
  if (v8_flags.jitless || v8_flags.wasm_jitless) return;
  Isolate* isolate = i_isolate();
  HandleScope handle_scope(isolate);
  ErrorThrower thrower(isolate, "WasmCodeLookupCacheTest");

  auto compile_module = [&](uint8_t value) {
    // Distinct module bytes avoid hitting the NativeModule cache so each call
    // reserves a new Wasm code space.
    const uint8_t bytes[] = {
        WASM_MODULE_HEADER,
        SECTION(Type, ENTRY_COUNT(1), SIG_ENTRY_x(kI32Code)),
        SECTION(Function, ENTRY_COUNT(1), SIG_INDEX(0)),
        SECTION(Code, ENTRY_COUNT(1),
                ADD_COUNT(0 /* locals */, kExprI32Const, value, kExprEnd))};
    MaybeDirectHandle<WasmModuleObject> maybe_module =
        testing::CompileForTesting(isolate, &thrower, base::VectorOf(bytes));
    EXPECT_FALSE(thrower.error()) << thrower.error_msg();
    return maybe_module.ToHandleChecked();
  };

  DirectHandle<WasmModuleObject> module1 = compile_module(42);
  CppGCManaged<NativeModule>::Ptr native_module1 = module1->native_module();
  CompilationEnv env = CompilationEnv::ForModule(native_module1.raw());
  WasmDetectedFeatures detected;
  WasmCompilationResult result;
  // Liftoff can bail out under --wasm-tier-mask-for-testing or without ARMv7;
  // fall back to TurboFan as in WasmCompilationUnit::CompileWasmFunction.
  for (ExecutionTier tier :
       {ExecutionTier::kLiftoff, ExecutionTier::kTurbofan}) {
    WasmCompilationUnit unit(0, tier, kNotForDebugging, kAlreadyValidated);
    result = unit.ExecuteCompilation(
        &env, native_module1->compilation_state()->GetWireBytesStorage().get(),
        native_module1->counter_updates(), &detected);
    if (result.succeeded()) break;
  }
  ASSERT_TRUE(result.succeeded());
  UnpublishedWasmCode unpublished = native_module1->AddCompiledCode(result);
  Address pc = unpublished.code->instruction_start();

  // Populate a negative entry in the isolate's WasmCodeLookupCache.
  EXPECT_EQ(nullptr, GetWasmCodeManager()->LookupCode(isolate, pc));

  // Reserving a new Wasm code space must invalidate cached negative entries.
  DirectHandle<WasmModuleObject> module2 = compile_module(43);
  USE(module2);

  WasmCodeRefScope code_ref_scope;
  WasmCode* published = native_module1->PublishCode(std::move(unpublished));
  ASSERT_NE(nullptr, published);

  EXPECT_EQ(published, GetWasmCodeManager()->LookupCode(isolate, pc));
  // Repeat to exercise the positive cache hit path.
  EXPECT_EQ(published, GetWasmCodeManager()->LookupCode(isolate, pc));
}

}  // namespace wasm_heap_unittest
}  // namespace wasm
}  // namespace internal
}  // namespace v8
