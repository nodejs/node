// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <vector>

#ifdef V8_ENABLE_SPARKPLUG

#include "src/baseline/baseline-assembler-inl.h"
#include "src/baseline/baseline-compiler.h"
#include "src/interpreter/bytecode-array-builder.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/objects/objects-inl.h"
#include "src/utils/bit-vector.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"

#ifdef V8_ENABLE_SPARKPLUG_REG_CACHE

namespace v8 {
namespace internal {
namespace baseline {
namespace reg_cache {

using interpreter::BytecodeArrayBuilder;
using interpreter::BytecodeArrayIterator;
using interpreter::Register;

class RegCacheTest : public TestWithIsolateAndZone {
 protected:
  // Runs the scan with jump targets at `targets` and indirect jump targets
  // (loop headers, handlers) at `indirect_targets`.
  RegCacheSlotRemaps Scan(Handle<BytecodeArray> bytecode, int pool_size,
                          std::vector<int> targets = {},
                          std::vector<int> indirect_targets = {}) {
    BitVector label_tags(kLabelTagsPerOffset * bytecode->length(), zone());
    for (int offset : targets) label_tags.Add(JumpTargetTag(offset));
    for (int offset : indirect_targets) {
      label_tags.Add(IndirectJumpTargetTag(offset));
    }
    RegCacheSlotRemaps remaps(zone());
    BytecodeArrayIterator it(bytecode);
    ScanRegCacheWindows(bytecode, it, pool_size, label_tags, &remaps, zone());
    return remaps;
  }

  // Bytecode offsets in order.
  static std::vector<int> Offsets(Handle<BytecodeArray> bytecode) {
    std::vector<int> offsets;
    for (BytecodeArrayIterator it(bytecode); !it.done(); it.Advance()) {
      offsets.push_back(it.current_offset());
    }
    return offsets;
  }

  static void ExpectRemap(const RegCacheSlotRemap& remap, uint32_t offset,
                          int pool_index, Register reg) {
    EXPECT_EQ(offset, remap.offset);
    EXPECT_EQ(pool_index, remap.pool_index);
    EXPECT_EQ(reg, remap.reg);
  }

  // Keeps the bytecode exactly as written.
  FlagScope<bool> no_reo_{&v8_flags.ignition_reo, false};
  FlagScope<bool> no_elide_{&v8_flags.ignition_elide_noneffectful_bytecodes,
                            false};
};

// WindowAllocator ------------------------------------------------------------

TEST_F(RegCacheTest, ReadCopyGetsAnEntry) {
  RegisterIndexSpace space(0, 4);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 1, &remaps, zone());
  allocator.Open(0, 10, 0);
  allocator.Hit(0, 1);
  allocator.EndWindow();
  ASSERT_EQ(1u, remaps.size());
  ExpectRemap(remaps[0], 10, 0, Register(0));
}

TEST_F(RegCacheTest, UnreadCopyIsDropped) {
  RegisterIndexSpace space(0, 4);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 1, &remaps, zone());
  allocator.Open(0, 10, 0);
  allocator.EndWindow();
  EXPECT_TRUE(remaps.empty());
}

TEST_F(RegCacheTest, OverlappingCopiesExhaustThePool) {
  for (int pool_size = 1;
       pool_size <= std::min(2, BaselineAssembler::kMaxRegCacheRegs);
       ++pool_size) {
    RegisterIndexSpace space(0, 4);
    RegCacheSlotRemaps remaps(zone());
    WindowAllocator allocator(space, pool_size, &remaps, zone());
    allocator.Open(0, 0, 0);
    allocator.Open(1, 2, 1);
    allocator.Hit(0, 2);
    allocator.Hit(1, 3);
    allocator.EndWindow();
    ASSERT_EQ(static_cast<size_t>(pool_size), remaps.size());
    ExpectRemap(remaps[0], 0, 0, Register(0));
    if (pool_size == 2) ExpectRemap(remaps[1], 2, 1, Register(1));
  }
}

TEST_F(RegCacheTest, DisjointCopiesShareAnEntry) {
  RegisterIndexSpace space(0, 4);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 1, &remaps, zone());
  allocator.Open(0, 0, 0);
  allocator.Hit(0, 1);
  allocator.Open(1, 4, 2);
  allocator.Hit(1, 3);
  allocator.EndWindow();
  ASSERT_EQ(2u, remaps.size());
  ExpectRemap(remaps[0], 0, 0, Register(0));
  ExpectRemap(remaps[1], 4, 0, Register(1));
}

// Mov r0, r0 (accepted by the verifier, though BytecodeArrayBuilder never
// emits it): read and rewrite in the same bytecode.
TEST_F(RegCacheTest, ReadThenRewriteInOneBytecode) {
  RegisterIndexSpace space(0, 4);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 1, &remaps, zone());
  allocator.Open(0, 0, 0);
  allocator.Hit(0, 1);
  allocator.Settle(0);
  allocator.Open(0, 2, 1);
  allocator.Hit(0, 2);
  allocator.EndWindow();
  ASSERT_EQ(2u, remaps.size());
  ExpectRemap(remaps[0], 0, 0, Register(0));
  ExpectRemap(remaps[1], 2, 0, Register(0));
}

TEST_F(RegCacheTest, RegisterKeepsItsEntry) {
  if (BaselineAssembler::kMaxRegCacheRegs < 2) GTEST_SKIP();
  RegisterIndexSpace space(0, 4);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 2, &remaps, zone());
  allocator.Open(1, 0, 0);  // r1 -> entry 0
  allocator.Open(0, 1, 1);  // r0 -> entry 1
  allocator.Hit(1, 2);
  allocator.Hit(0, 3);
  allocator.Settle(0);
  allocator.Open(0, 4, 4);  // Entry 0 is free too, but r0 stays in entry 1.
  allocator.Hit(0, 5);
  allocator.EndWindow();
  ASSERT_EQ(3u, remaps.size());
  ExpectRemap(remaps[2], 4, 1, Register(0));
}

TEST_F(RegCacheTest, ParametersHaveNegativeIndices) {
  const int param = Register::FromParameterIndex(1).index();
  RegisterIndexSpace space(param, 2);
  RegCacheSlotRemaps remaps(zone());
  WindowAllocator allocator(space, 1, &remaps, zone());
  allocator.Open(param, 0, 0);
  allocator.Hit(param, 1);
  allocator.EndWindow();
  ASSERT_EQ(1u, remaps.size());
  ExpectRemap(remaps[0], 0, 0, Register(param));
}

// ScanRegCacheWindows --------------------------------------------------------

TEST_F(RegCacheTest, StoreThenLoadIsCached) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(1))
      .StoreAccumulatorInRegister(Register(0))
      .LoadAccumulatorWithRegister(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  std::vector<int> offsets = Offsets(bytecode);
  RegCacheSlotRemaps remaps = Scan(bytecode, 1);
  ASSERT_EQ(1u, remaps.size());
  ExpectRemap(remaps[0], offsets[1], 0, Register(0));
}

TEST_F(RegCacheTest, LoadMissDoesNotOpenACopy) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadAccumulatorWithRegister(Register(0))
      .LoadAccumulatorWithRegister(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  EXPECT_TRUE(Scan(bytecode, 1).empty());
}

TEST_F(RegCacheTest, JumpTargetEndsTheWindow) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(1))
      .StoreAccumulatorInRegister(Register(0))
      .LoadAccumulatorWithRegister(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  std::vector<int> offsets = Offsets(bytecode);
  EXPECT_TRUE(Scan(bytecode, 1, {offsets[2]}).empty());
}

// Loop headers and handlers are only tagged as indirect targets.
TEST_F(RegCacheTest, IndirectJumpTargetEndsTheWindow) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(1))
      .StoreAccumulatorInRegister(Register(0))
      .LoadAccumulatorWithRegister(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  std::vector<int> offsets = Offsets(bytecode);
  EXPECT_TRUE(Scan(bytecode, 1, {}, {offsets[2]}).empty());
}

TEST_F(RegCacheTest, BoundaryBytecodeEndsTheWindow) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(1))
      .StoreAccumulatorInRegister(Register(0))
      .LogicalNot(BytecodeArrayBuilder::ToBooleanMode::kConvertToBoolean)
      .LoadAccumulatorWithRegister(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  EXPECT_TRUE(Scan(bytecode, 1).empty());
}

// ForInStep increments its slot in place, bypassing the cache.
TEST_F(RegCacheTest, ForInStepIsNotAHit) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(0))
      .StoreAccumulatorInRegister(Register(0))
      .ForInStep(Register(0))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  EXPECT_TRUE(Scan(bytecode, 1).empty());
}

TEST_F(RegCacheTest, PoolSizeLimitsConcurrentCopies) {
  BytecodeArrayBuilder builder(zone(), 1, 2);
  builder.LoadLiteral(Smi::FromInt(1))
      .StoreAccumulatorInRegister(Register(0))
      .StoreAccumulatorInRegister(Register(1))
      .LoadAccumulatorWithRegister(Register(0))
      .LoadAccumulatorWithRegister(Register(1))
      .Return();
  Handle<BytecodeArray> bytecode = builder.ToBytecodeArray(isolate());
  std::vector<int> offsets = Offsets(bytecode);
  RegCacheSlotRemaps one = Scan(bytecode, 1);
  ASSERT_EQ(1u, one.size());
  ExpectRemap(one[0], offsets[1], 0, Register(0));
  if (BaselineAssembler::kMaxRegCacheRegs < 2) return;
  RegCacheSlotRemaps two = Scan(bytecode, 2);
  ASSERT_EQ(2u, two.size());
  ExpectRemap(two[1], offsets[2], 1, Register(1));
}

// ChooseRegCachePool ---------------------------------------------------------

#if V8_TARGET_ARCH_X64
TEST_F(RegCacheTest, ChooseRegCachePool) {
#ifdef V8_ENABLE_APX_F
  FlagScope<bool> no_egpr(&v8_flags.enable_apx_f_egpr, false);
#endif
  BaselineAssembler::RegCachePoolChoice pool = detail::ChooseRegCachePool();
  ASSERT_EQ(1, pool.size);
  EXPECT_EQ(r15, pool.regs[0]);
#ifdef V8_ENABLE_APX_F
  // Only selects code, so it also runs on hosts without APX.
  const bool apx_supported = CpuFeatures::IsSupported(APX_F);
  CpuFeatures::SetSupported(APX_F);
  pool = detail::ChooseRegCachePool();
  EXPECT_EQ(1, pool.size) << "--enable-apx-f-egpr is off";
  {
    FlagScope<bool> egpr(&v8_flags.enable_apx_f_egpr, true);
    pool = detail::ChooseRegCachePool();
    EXPECT_EQ(2, pool.size);
    EXPECT_EQ(r15, pool.regs[0]);
    EXPECT_EQ(r16, pool.regs[1]);
    CpuFeatures::SetUnsupported(APX_F);
    pool = detail::ChooseRegCachePool();
    EXPECT_EQ(1, pool.size) << "APX_F is unsupported";
  }
  if (apx_supported) CpuFeatures::SetSupported(APX_F);
#endif  // V8_ENABLE_APX_F
}
#endif  // V8_TARGET_ARCH_X64

}  // namespace reg_cache
}  // namespace baseline
}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_SPARKPLUG_REG_CACHE

#endif  // V8_ENABLE_SPARKPLUG
