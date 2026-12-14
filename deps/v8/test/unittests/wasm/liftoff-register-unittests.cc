// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <limits>

#include "src/wasm/baseline/liftoff-assembler-defs.h"
#if V8_TARGET_ARCH_X64
#include "src/codegen/safepoint-table.h"
#include "src/execution/x64/frame-constants-x64.h"
#include "src/wasm/baseline/liftoff-assembler-inl.h"
#include "test/common/assembler-tester.h"
#include "test/common/flag-utils.h"
#include "test/unittests/test-utils.h"
#elif V8_TARGET_ARCH_IA32
#include "src/execution/ia32/frame-constants-ia32.h"
#elif V8_TARGET_ARCH_MIPS64
#include "src/execution/mips64/frame-constants-mips64.h"
#elif V8_TARGET_ARCH_LOONG64
#include "src/execution/loong64/frame-constants-loong64.h"
#elif V8_TARGET_ARCH_ARM
#include "src/execution/arm/frame-constants-arm.h"
#elif V8_TARGET_ARCH_ARM64
#include "src/execution/arm64/frame-constants-arm64.h"
#elif V8_TARGET_ARCH_S390X
#include "src/execution/s390/frame-constants-s390.h"
#elif V8_TARGET_ARCH_PPC64
#include "src/execution/ppc/frame-constants-ppc.h"
#elif V8_TARGET_ARCH_RISCV32 || V8_TARGET_ARCH_RISCV64
#include "src/execution/riscv/frame-constants-riscv.h"
#endif

#include "src/wasm/baseline/liftoff-register.h"
#include "src/wasm/baseline/liftoff-varstate.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {
namespace wasm {

// The registers used by Liftoff and the registers spilled by the
// WasmDebugBreak builtin should match.
static_assert(kLiftoffAssemblerGpCacheRegs ==
              WasmDebugBreakFrameConstants::kPushedGpRegs);

static_assert(kLiftoffAssemblerFpCacheRegs ==
              WasmDebugBreakFrameConstants::kPushedFpRegs);

class WasmRegisterTest : public ::testing::Test {};

TEST_F(WasmRegisterTest, SpreadSetBitsToAdjacentFpRegs) {
  LiftoffRegList input(
  // GP reg selection criteria: an even and an odd register belonging to
  // separate adjacent pairs, and contained in kLiftoffAssemblerGpCacheRegs
  // for the given platform.
#if V8_TARGET_ARCH_S390X || V8_TARGET_ARCH_PPC64 || V8_TARGET_ARCH_LOONG64
      LiftoffRegister::from_code(kGpReg, 4),
      LiftoffRegister::from_code(kGpReg, 7),
#elif V8_TARGET_ARCH_RISCV32 || V8_TARGET_ARCH_RISCV64
      LiftoffRegister::from_code(kGpReg, 10),
      LiftoffRegister::from_code(kGpReg, 13),
#else
      LiftoffRegister::from_code(kGpReg, 1),
      LiftoffRegister::from_code(kGpReg, 2),
#endif
      LiftoffRegister::from_code(kFpReg, 1),
      LiftoffRegister::from_code(kFpReg, 4));
  // GP regs are left alone, FP regs are spread to adjacent pairs starting
  // at an even index: 1 → (0, 1) and 4 → (4, 5).
#if V8_TARGET_ARCH_RISCV32 || V8_TARGET_ARCH_RISCV64 || V8_TARGET_ARCH_IA32 || \
    V8_TARGET_ARCH_PPC64
  // These platforms don't have code 0 in kLiftoffAssemblerFpCacheRegs
  LiftoffRegList expected =
      input | LiftoffRegList(LiftoffRegister::from_code(kFpReg, 5));
#else
  LiftoffRegList expected =
      input | LiftoffRegList(LiftoffRegister::from_code(kFpReg, 0),
                             LiftoffRegister::from_code(kFpReg, 5));
#endif
  LiftoffRegList actual = input.SpreadSetBitsToAdjacentFpRegs();
  EXPECT_EQ(expected, actual);
}

TEST_F(WasmRegisterTest, LiftoffVarStatePacking) {
  constexpr int kMax = LiftoffVarState::kMaxSpillOffset;
  LiftoffRegister gp_reg = kGpCacheRegList.GetLastRegSet();
  LiftoffRegister fp_reg = kFpCacheRegList.GetLastRegSet();

  // Verify stack slots across all ValueKinds (kVoid..kBottom) and boundary
  // 4-byte offsets.
  for (int raw_kind = static_cast<int>(kVoid);
       raw_kind <= static_cast<int>(kBottom); ++raw_kind) {
    ValueKind kind = static_cast<ValueKind>(raw_kind);
    for (int offset : {0, 4, 128, kMax - 4, kMax}) {
      LiftoffVarState state(kind, offset);
      EXPECT_TRUE(state.is_stack());
      EXPECT_FALSE(state.is_reg());
      EXPECT_FALSE(state.is_const());
      EXPECT_EQ(kind, state.kind());
      EXPECT_EQ(offset, state.offset());
    }
  }

  // Verify register slots (GP and FP) and offset updates.
  LiftoffVarState gp_state(kI32, gp_reg, 16);
  EXPECT_TRUE(gp_state.is_reg());
  EXPECT_EQ(kI32, gp_state.kind());
  EXPECT_EQ(gp_reg, gp_state.reg());
  EXPECT_EQ(16, gp_state.offset());

  LiftoffVarState moved = gp_state.WithOffset(kMax);
  EXPECT_TRUE(moved.is_reg());
  EXPECT_EQ(gp_reg, moved.reg());
  EXPECT_EQ(kMax, moved.offset());

  LiftoffVarState fp_state(kF64, fp_reg, 32);
  EXPECT_TRUE(fp_state.is_reg());
  EXPECT_EQ(kF64, fp_state.kind());
  EXPECT_EQ(fp_reg, fp_state.reg());
  EXPECT_EQ(32, fp_state.offset());

  if constexpr (kNeedI64RegPair) {
    LiftoffRegister low_reg = kGpCacheRegList.GetFirstRegSet();
    LiftoffRegister pair_reg =
        LiftoffRegister::ForPair(low_reg.gp(), gp_reg.gp());
    LiftoffVarState pair_state(kI64, pair_reg, 48);
    EXPECT_TRUE(pair_state.is_reg());
    EXPECT_EQ(kI64, pair_state.kind());
    EXPECT_EQ(pair_reg, pair_state.reg());
    EXPECT_EQ(48, pair_state.offset());
  }

  if constexpr (kNeedS128RegPair) {
    DoubleRegister low_fp =
        kFpCacheRegList.GetAdjacentFpRegsSet().GetLastRegSet().fp();
    LiftoffRegister fp_pair_reg = LiftoffRegister::ForFpPair(low_fp);
    LiftoffVarState fp_pair_state(kS128, fp_pair_reg, 48);
    EXPECT_TRUE(fp_pair_state.is_reg());
    EXPECT_TRUE(fp_pair_state.is_fp_reg_pair());
    EXPECT_EQ(kS128, fp_pair_state.kind());
    EXPECT_EQ(fp_pair_reg, fp_pair_state.reg());
    EXPECT_EQ(48, fp_pair_state.offset());
  }

  // Verify signed constant round-trips and WithOffset on constants.
  for (int32_t c : {std::numeric_limits<int32_t>::min(), -1, 0, 1,
                    std::numeric_limits<int32_t>::max()}) {
    LiftoffVarState const_state(kI64, c, kMax);
    EXPECT_TRUE(const_state.is_const());
    EXPECT_EQ(kI64, const_state.kind());
    EXPECT_EQ(c, const_state.i32_const());
    EXPECT_EQ(kMax, const_state.offset());

    LiftoffVarState moved_const = const_state.WithOffset(12);
    EXPECT_TRUE(moved_const.is_const());
    EXPECT_EQ(kI64, moved_const.kind());
    EXPECT_EQ(c, moved_const.i32_const());
    EXPECT_EQ(12, moved_const.offset());
  }

  // Verify MakeRegister / MakeStack / Copy preserve offset and cleanly
  // overwrite non-zero payloads.
  LiftoffVarState dst(kI32, -42, 64);
  EXPECT_TRUE(dst.is_const());
  EXPECT_EQ(-42, dst.i32_const());
  EXPECT_EQ(64, dst.offset());

  dst.MakeRegister(gp_reg);
  EXPECT_TRUE(dst.is_reg());
  EXPECT_EQ(gp_reg, dst.reg());
  EXPECT_EQ(64, dst.offset());

  dst.MakeStack();
  EXPECT_TRUE(dst.is_stack());
  EXPECT_EQ(64, dst.offset());
  // MakeStack must clear payload_ so IsIdenticalTo matches a fresh stack slot.
  EXPECT_TRUE(dst.IsIdenticalTo(LiftoffVarState(kI32, 64)));
  EXPECT_FALSE(dst.IsIdenticalTo(LiftoffVarState(kI32, 68)));

  dst.Copy(fp_state);
  EXPECT_TRUE(dst.is_reg());
  EXPECT_EQ(kF64, dst.kind());
  EXPECT_EQ(fp_reg, dst.reg());
  EXPECT_EQ(64, dst.offset());
}

TEST_F(WasmRegisterTest, LiftoffVarStateInvalidSpillOffset) {
  constexpr int kMax = LiftoffVarState::kMaxSpillOffset;
  // Exceeding 256 MiB (4-byte aligned) aborts via FatalProcessOutOfMemory.
  EXPECT_DEATH_IF_SUPPORTED((void)LiftoffVarState(kI32, kMax + 4),
                            "Liftoff frame too large");
  EXPECT_DEATH_IF_SUPPORTED(
      {
        LiftoffVarState state(kI32, 0);
        state.set_offset(kMax + 4);
      },
      "Liftoff frame too large");

#if V8_LOGGING_LEVEL == 0
  constexpr const char* kNegativeMsg = "";
  constexpr const char* kMisalignedMsg = "";
#else
  constexpr const char* kNegativeMsg = "Check failed: 0 <= offset";
  constexpr const char* kMisalignedMsg = "Check failed: 0 == offset & 3";
#endif
  // Negative offsets hit CHECK_LE(0, offset).
  EXPECT_DEATH_IF_SUPPORTED((void)LiftoffVarState(kI32, -4), kNegativeMsg);
  EXPECT_DEATH_IF_SUPPORTED(
      (void)LiftoffVarState(kI32, std::numeric_limits<int>::min()),
      kNegativeMsg);
  EXPECT_DEATH_IF_SUPPORTED(
      {
        LiftoffVarState state(kI32, 0);
        state.set_offset(-4);
      },
      kNegativeMsg);

  // Misaligned offsets hit CHECK_EQ(0, offset & 3).
  EXPECT_DEATH_IF_SUPPORTED((void)LiftoffVarState(kI32, 1), kMisalignedMsg);
  EXPECT_DEATH_IF_SUPPORTED((void)LiftoffVarState(kI32, kMax + 1),
                            kMisalignedMsg);
  EXPECT_DEATH_IF_SUPPORTED(
      (void)LiftoffVarState(kI32, std::numeric_limits<int>::max()),
      kMisalignedMsg);
  EXPECT_DEATH_IF_SUPPORTED(
      {
        LiftoffVarState state(kI32, 0);
        state.set_offset(2);
      },
      kMisalignedMsg);
}

#if V8_TARGET_ARCH_X64
using LiftoffFrameAlignmentTest = TestWithIsolateAndZone;

TEST_F(LiftoffFrameAlignmentTest, AlignFrameSizeAndPatchPrepareStackFrame) {
  auto check_frame_alignment = [&](bool feedback_vector_slot,
                                   int used_spill_offset) {
    auto buffer = AllocateAssemblerBuffer();
    LiftoffAssembler assm(zone(), buffer->CreateView());
    assm.set_root_array_available(false);
    SafepointTableBuilder safepoint_table_builder(
        zone(), SafepointTableBuilder::LazyDeoptSupport::kNo);

    // Set up the fixed header slots below rbp the same way Liftoff does:
    // - Without feedback_vector_slot: EnterFrame(StackFrame::WASM) pushes 2
    //   slots (frame type marker and instance data).
    // - With feedback_vector_slot: WasmLiftoffFrameSetup pushes 3 slots (frame
    //   type marker, instance data, and feedback vector), plus a zero into the
    //   4th slot (the OSR target slot at rbp - kOSRTargetOffset) when
    //   V8_X64_16BYTE_STACK_ALIGNMENT_BOOL is enabled.
    assm.EnterFrame(StackFrame::WASM);
    if (feedback_vector_slot) {
      assm.Push(Immediate(0));
      if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
        assm.Push(Immediate(0));
      }
    }

    int prepare_offset = assm.PrepareStackFrame();
    assm.RecordUsedSpillOffset(used_spill_offset);
    assm.AlignFrameSize();
    assm.PatchPrepareStackFrame(prepare_offset, &safepoint_table_builder,
                                feedback_vector_slot, /*stack_param_slots=*/0,
                                /*stack_return_slots=*/0);

    assm.movq(rax, rbp);
    assm.subq(rax, rsp);
    assm.movq(rcx, rsp);
    assm.andq(rcx, Immediate(0xF));
    assm.shlq(rcx, Immediate(32));
    assm.orq(rax, rcx);
    assm.LeaveFrame(StackFrame::WASM);
    assm.ret(0);

    CodeDesc desc;
    assm.GetCode(isolate(), &desc);
    buffer->MakeExecutable();
    auto fn = GeneratedCode<int64_t>::FromBuffer(isolate(), buffer->start());
    int64_t result = fn.Call();
    int32_t allocated_bytes_below_rbp =
        static_cast<int32_t>(result & 0xFFFFFFFF);
    int32_t rsp_misalignment = static_cast<int32_t>(result >> 32);

    EXPECT_EQ(allocated_bytes_below_rbp, assm.GetTotalFrameSize());
    if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      int expected_bytes = RoundUp(used_spill_offset, 2 * kSystemPointerSize);
      EXPECT_EQ(expected_bytes, assm.GetTotalFrameSize());
      EXPECT_EQ(0, allocated_bytes_below_rbp % (2 * kSystemPointerSize));
      EXPECT_EQ(0, rsp_misalignment);
    } else {
      int expected_bytes = RoundUp(used_spill_offset, kSystemPointerSize);
      EXPECT_EQ(expected_bytes, assm.GetTotalFrameSize());
    }
  };

  // Test spill offsets spanning even, odd, and sub-slot (4-byte) boundaries:
  // 32 bytes (4 slots), 36 bytes (4.5 slots), 40 bytes (5 slots, odd),
  // 44 bytes (5.5 slots), 48 bytes (6 slots, even).
  for (bool feedback_vector_slot : {false, true}) {
    for (int spill_offset : {32, 36, 40, 44, 48}) {
      check_frame_alignment(feedback_vector_slot, spill_offset);
    }
  }
}

TEST_F(LiftoffFrameAlignmentTest, PushAndPopRegistersAlignment) {
  auto check_push_pop = [&](LiftoffRegList regs) {
    auto buffer = AllocateAssemblerBuffer();
    LiftoffAssembler assm(zone(), buffer->CreateView());
    assm.set_root_array_available(false);
    SafepointTableBuilder safepoint_table_builder(
        zone(), SafepointTableBuilder::LazyDeoptSupport::kNo);

    assm.EnterFrame(StackFrame::WASM);
    assm.movq(r8, rsp);
    assm.PushRegisters(regs);
    SafepointTableBuilder::Safepoint safepoint =
        safepoint_table_builder.DefineSafepoint(&assm);
    assm.RecordSpillsInSafepoint(safepoint, regs, LiftoffRegList{}, 0);
    // Measure how many bytes PushRegisters allocated on the stack and check
    // {rsp & 15 == 0} while registers are pushed.
    assm.movq(r9, r8);
    assm.subq(r9, rsp);
    assm.movq(r11, rsp);
    assm.andq(r11, Immediate(0xF));
    assm.PopRegisters(regs);
    // Verify PopRegisters restored rsp back to r8.
    assm.subq(r8, rsp);
    assm.shlq(r8, Immediate(16));
    assm.orq(r8, r11);
    assm.shlq(r8, Immediate(32));
    assm.orq(r9, r8);
    assm.movq(rax, r9);
    assm.LeaveFrame(StackFrame::WASM);
    assm.ret(0);

    CodeDesc desc;
    assm.GetCode(isolate(), &desc);
    buffer->MakeExecutable();
    auto fn = GeneratedCode<int64_t>::FromBuffer(isolate(), buffer->start());
    int64_t result = fn.Call();
    int32_t pushed_bytes = static_cast<int32_t>(result & 0xFFFFFFFF);
    int32_t rsp_misalignment = static_cast<int32_t>((result >> 32) & 0xFFFF);
    int32_t leftover_bytes = static_cast<int32_t>(result >> 48);

    EXPECT_EQ(0, leftover_bytes);
    int expected_gp_slots = (regs & kGpCacheRegList).GetNumRegsSet();
    if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL && (expected_gp_slots & 1) != 0) {
      ++expected_gp_slots;
    }
    int expected_fp_bytes =
        (regs & kFpCacheRegList).GetNumRegsSet() * kSimd128Size;
    int expected_bytes =
        expected_gp_slots * kSystemPointerSize + expected_fp_bytes;
    EXPECT_EQ(expected_bytes, pushed_bytes);
    EXPECT_EQ(expected_bytes / kSystemPointerSize, assm.OolSpillCount());
    if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      EXPECT_EQ(0, pushed_bytes % (2 * kSystemPointerSize));
      EXPECT_EQ(0, rsp_misalignment);
    }
  };

  LiftoffRegister gp0 = LiftoffRegister(rax);
  LiftoffRegister gp1 = LiftoffRegister(rcx);
  LiftoffRegister gp2 = LiftoffRegister(rdx);
  LiftoffRegister fp0 = LiftoffRegister(xmm0);

  check_push_pop(LiftoffRegList{gp0});
  check_push_pop(LiftoffRegList{gp0, gp1});
  check_push_pop(LiftoffRegList{gp0, gp1, gp2});
  check_push_pop(LiftoffRegList{gp0, fp0});
  check_push_pop(LiftoffRegList{gp0, gp1, fp0});
}

TEST_F(LiftoffFrameAlignmentTest, AllocateAndDeallocateStackSlotAlignment) {
  for (uint32_t size : {8u, 16u, 40u}) {
    auto buffer = AllocateAssemblerBuffer();
    LiftoffAssembler assm(zone(), buffer->CreateView());
    assm.set_root_array_available(false);

    assm.EnterFrame(StackFrame::WASM);
    assm.movq(r8, rsp);
    assm.AllocateStackSlot(rcx, size);
    assm.movq(rax, r8);
    assm.subq(rax, rsp);
    assm.movq(r9, rsp);
    assm.andq(r9, Immediate(0xF));
    assm.DeallocateStackSlot(size);
    assm.subq(r8, rsp);
    assm.shlq(r8, Immediate(16));
    assm.orq(r8, r9);
    assm.shlq(r8, Immediate(32));
    assm.orq(rax, r8);
    assm.LeaveFrame(StackFrame::WASM);
    assm.ret(0);

    CodeDesc desc;
    assm.GetCode(isolate(), &desc);
    buffer->MakeExecutable();
    auto fn = GeneratedCode<int64_t>::FromBuffer(isolate(), buffer->start());
    int64_t result = fn.Call();
    int32_t allocated_bytes = static_cast<int32_t>(result & 0xFFFFFFFF);
    int32_t rsp_misalignment = static_cast<int32_t>((result >> 32) & 0xFFFF);
    int32_t leftover_bytes = static_cast<int32_t>(result >> 48);

    EXPECT_EQ(0, leftover_bytes);
    if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
      int expected_bytes = RoundUp(size, 2 * kSystemPointerSize);
      EXPECT_EQ(expected_bytes, allocated_bytes);
      EXPECT_EQ(0, allocated_bytes % (2 * kSystemPointerSize));
      EXPECT_EQ(0, rsp_misalignment);
    } else {
      EXPECT_EQ(static_cast<int32_t>(size), allocated_bytes);
    }
  }
}
#endif  // V8_TARGET_ARCH_X64

}  // namespace wasm
}  // namespace internal
}  // namespace v8
