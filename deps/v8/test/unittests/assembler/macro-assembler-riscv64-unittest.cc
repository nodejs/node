// Copyright 2021 the V8 project authors. All rights reserved.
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

#include <iostream>

#include "src/base/utils/random-number-generator.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/macro-assembler.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/simulator.h"
#include "src/numbers/conversions-inl.h"
#include "src/objects/objects-inl.h"
#include "test/common/assembler-tester.h"
#include "test/common/value-helper.h"
#include "test/unittests/assembler/test-helper-riscv64.h"
#include "test/unittests/assembler/write-barrier-test-helper.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {

const float qnan_f = std::numeric_limits<float>::quiet_NaN();
const float snan_f = std::numeric_limits<float>::signaling_NaN();
const double qnan_d = std::numeric_limits<double>::quiet_NaN();
const double snan_d = std::numeric_limits<double>::signaling_NaN();

const float inf_f = std::numeric_limits<float>::infinity();
const double inf_d = std::numeric_limits<double>::infinity();
const float minf_f = -inf_f;
const double minf_d = -inf_d;

using FV = void*(int64_t x, int64_t y, int p2, int p3, int p4);
using F1 = void*(int x, int p1, int p2, int p3, int p4);
using F3 = void*(void* p, int p1, int p2, int p3, int p4);
using F4 = void*(void* p0, void* p1, int p2, int p3, int p4);

#define __ masm.

class MacroAssemblerTest : public TestWithIsolate {
 public:
  uint64_t run_CalcScaledAddress(uint64_t rt, uint64_t rs, int8_t sa) {
    Isolate* isolate = i_isolate();
    HandleScope scope(isolate);

    auto fn = [sa](MacroAssembler& masm) {
      __ CalcScaledAddress(a0, a0, a1, sa);
    };
    auto f = AssembleCode<FV>(isolate, fn);

    uint64_t res = reinterpret_cast<uint64_t>(f.Call(rt, rs, 0, 0, 0));

    return res;
  }

  template <typename VTYPE, typename Func>
  VTYPE run_Unaligned(char* memory_buffer, int32_t in_offset,
                      int32_t out_offset, VTYPE value,
                      Func GenerateUnalignedInstructionFunc) {
    Isolate* isolate = i_isolate();
    HandleScope scope(isolate);

    auto fn = [in_offset, out_offset,
               GenerateUnalignedInstructionFunc](MacroAssembler& masm) {
      GenerateUnalignedInstructionFunc(masm, in_offset, out_offset);
    };
    auto f = AssembleCode<int32_t(char*)>(isolate, fn);

    MemCopy(memory_buffer + in_offset, &value, sizeof(VTYPE));
    f.Call(memory_buffer);
    VTYPE res;
    MemCopy(&res, memory_buffer + out_offset, sizeof(VTYPE));

    return res;
  }
};

TEST_F(MacroAssemblerTest, TestHardAbort) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);
  __ set_abort_hard(true);
  __ Abort(AbortReason::kNoReason);

  CodeDesc desc;
  masm.GetCode(static_cast<LocalIsolate*>(nullptr), &desc);
  buffer->MakeExecutable();
  // We need an isolate here to execute in the simulator.
  auto f = GeneratedCode<void>::FromBuffer(isolate(), buffer->start());
  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(); }, v8_flags.debug_code ? "abort: no reason" : "");
}

TEST_F(MacroAssemblerTest, TestCheck) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  __ set_root_array_available(false);
  __ set_abort_hard(true);

  // Fail if the first parameter (in {a0}) is 17.
  __ Check(Condition::ne, AbortReason::kNoReason, a0, Operand(17));
  __ Ret();

  CodeDesc desc;
  masm.GetCode(static_cast<LocalIsolate*>(nullptr), &desc);
  buffer->MakeExecutable();
  // We need an isolate here to execute in the simulator.
  auto f = GeneratedCode<void, int>::FromBuffer(isolate(), buffer->start());

  f.Call(0);
  f.Call(18);
  ASSERT_DEATH_IF_SUPPORTED(
      { f.Call(17); }, v8_flags.debug_code ? "abort: no reason" : "");
}

TEST_F(MacroAssemblerTest, PreCheckSkippedWriteBarrier) {
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate(), AssemblerOptions{}, CodeObjectRequired{false},
                      buffer->CreateView());
  Label ok, done;
  __ Push(kRootRegister, ra);
  __ Move(kRootRegister, a2);
  __ PreCheckSkippedWriteBarrier(a0, a1, a3, &ok);
  __ li(a0, 0);
  __ Branch(&done);
  __ bind(&ok);
  __ li(a0, 1);
  __ bind(&done);
  __ Pop(kRootRegister, ra);
  __ Ret();

  CodeDesc desc;
  masm.GetCode(isolate(), &desc);
  buffer->MakeExecutable();
  auto f = GeneratedCode<int, Address, Address, Address>::FromBuffer(
      isolate(), buffer->start());
  TestPreCheckSkippedWriteBarrier(isolate(), f);
}

// The outer range check treats -1 MiB as out of range, but the long-call
// helper accepts it as a JAL displacement. Exercise that exact boundary.
TEST_F(MacroAssemblerTest, BranchAndLinkLongBackwardJalBoundary) {
  constexpr int kJalBackwardRange = 1 << (Assembler::kJumpOffsetBits - 1);
  auto f = AssembleCode<int()>(isolate(), [](MacroAssembler& masm) {
    Label target;
    Label entry;
    masm.j(&entry);
    masm.bind(&target);
    masm.Ret();
    masm.bind(&entry);
    masm.li(a0, 1);
    masm.Move(t0, ra);

    const int padding = kJalBackwardRange - (masm.pc_offset() - target.pos());
    CHECK_GE(padding, 0);
    CHECK_EQ(0, padding % kInstrSize);
    for (int i = 0; i < padding / kInstrSize; ++i) {
      masm.addi(zero_reg, zero_reg, 0);  // addi x0, x0, 0
    }
    CHECK_EQ(target.pos() + kJalBackwardRange, masm.pc_offset());

    masm.Call(&target);
    masm.Move(ra, t0);
    masm.li(a0, 42);
    masm.Ret();
  });
  EXPECT_EQ(42, f.Call());
}

TEST_F(MacroAssemblerTest, ComputeCodeStartAddressAtNonzeroOffset) {
  auto f = AssembleCode<int()>(isolate(), [](MacroAssembler& masm) {
    masm.ComputeCodeStartAddress(t0);
    masm.addi(zero_reg, zero_reg, 0);
    masm.ComputeCodeStartAddress(t1);
    masm.SubWord(a0, t1, t0);
    masm.Ret();
  });
  EXPECT_EQ(0, f.Call());
}

TEST_F(MacroAssemblerTest, LoadConstants) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  int64_t refConstants[64];
  int64_t result[64];

  int64_t mask = 1;
  for (int i = 0; i < 64; i++) {
    refConstants[i] = ~(mask << i);
  }

  auto fn = [&refConstants](MacroAssembler& masm) {
    __ mv(a4, a0);
    for (int i = 0; i < 64; i++) {
      // Load constant.
      __ li(a5, Operand(refConstants[i]));
      __ Sd(a5, MemOperand(a4));
      __ Add64(a4, a4, Operand(kSystemPointerSize));
    }
  };
  auto f = AssembleCode<FV>(isolate, fn);

  (void)f.Call(reinterpret_cast<int64_t>(result), 0, 0, 0, 0);
  // Check results.
  for (int i = 0; i < 64; i++) {
    CHECK(refConstants[i] == result[i]);
  }
}

TEST_F(MacroAssemblerTest, LoadAddress) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});
  Label to_jump, skip;
  __ mv(a4, a0);

  __ Branch(&skip);
  __ bind(&to_jump);
  __ nop();
  __ nop();
  __ jr(ra);
  __ nop();
  __ bind(&skip);
  __ LoadAddress(a4, &to_jump);
  int check_size = masm.SizeOfCodeGeneratedSince(&skip);
  if (CpuFeatures::IsSupported(RVC)) {
    CHECK_EQ(6, check_size);  // auipc, c.addi
  } else {
    CHECK_EQ(8, check_size);  // auipc, addi
  }
  __ jr(a4);
  __ nop();
  __ stop();
  __ stop();
  __ stop();
  __ stop();
  __ stop();

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
  auto f = GeneratedCode<FV>::FromCode(isolate, *code);

  (void)f.Call(0, 0, 0, 0, 0);
  // Check results.
}

TEST_F(MacroAssemblerTest, jump_tables4) {
  // Similar to test-assembler-mips jump_tables1, with extra test for branch
  // trampoline required before emission of the dd table (where trampolines are
  // blocked), and proper transition to long-branch mode.
  // Regression test for v8:4294.

  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});

  const int kNumCases = 128;
  int values[kNumCases];
  isolate->random_number_generator()->NextBytes(values, sizeof(values));
  Label labels[kNumCases];
  Label near_start, end, done;

  __ Push(ra);
  __ mv(a1, zero_reg);

  __ Branch(&end);
  __ bind(&near_start);

  // Generate slightly less than 32K instructions, which will soon require
  // trampoline for branch distance fixup.
  for (int i = 0; i < 32768 - 256; ++i) {
    __ addi(a1, a1, 1);
  }

  __ GenerateSwitchTable(a0, kNumCases,
                         [&labels](size_t i) { return labels + i; });

  for (int i = 0; i < kNumCases; ++i) {
    __ bind(&labels[i]);
    __ RV_li(a0, values[i]);
    __ Branch(&done);
  }

  __ bind(&done);
  __ Pop(ra);
  __ jr(ra);

  __ bind(&end);
  __ Branch(&near_start);

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
#ifdef OBJECT_PRINT
  Print(*code, std::cout);
#endif
  auto f = GeneratedCode<F1>::FromCode(isolate, *code);
  for (int i = 0; i < kNumCases; ++i) {
    int64_t res = reinterpret_cast<int64_t>(f.Call(i, 0, 0, 0, 0));
    // ::printf("f(%d) = %" PRId64 "\n", i, res);
    CHECK_EQ(values[i], res);
  }
}

TEST_F(MacroAssemblerTest, jump_tables6) {
  // Similar to test-assembler-mips jump_tables1, with extra test for branch
  // trampoline required after emission of the dd table (where trampolines are
  // blocked). This test checks if number of really generated instructions is
  // greater than number of counted instructions from code, as we are expecting
  // generation of trampoline in this case (when number of kFillInstr
  // instructions is close to 32K)

  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});

  const int kSwitchTableCases = 40;

  const int kMaxBranchOffset = Assembler::kMaxBranchOffset;
  const int kTrampolineSlotsSize = Assembler::kTrampolineSlotsSize;
  const int kSwitchTablePrologueSize = MacroAssembler::kSwitchTablePrologueSize;

  const int kMaxOffsetForTrampolineStart =
      kMaxBranchOffset - 16 * kTrampolineSlotsSize;
  const int kFillInstr = (kMaxOffsetForTrampolineStart / kInstrSize) -
                         (kSwitchTablePrologueSize + 2 * kSwitchTableCases) -
                         20;

  int values[kSwitchTableCases];
  isolate->random_number_generator()->NextBytes(values, sizeof(values));
  Label labels[kSwitchTableCases];
  Label near_start, end, done;

  __ Push(ra);
  __ mv(a1, zero_reg);

  int offs1 = masm.pc_offset();
  int gen_insn = 0;

  __ Branch(&end);
  gen_insn += 1;
  __ bind(&near_start);

  // Generate slightly less than 32K instructions, which will soon require
  // trampoline for branch distance fixup.
  for (int i = 0; i < kFillInstr; ++i) {
    __ addi(a1, a1, 1);
  }
  gen_insn += kFillInstr;

  __ GenerateSwitchTable(a0, kSwitchTableCases,
                         [&labels](size_t i) { return labels + i; });
  gen_insn += (kSwitchTablePrologueSize + 2 * kSwitchTableCases);

  for (int i = 0; i < kSwitchTableCases; ++i) {
    __ bind(&labels[i]);
    __ li(a0, Operand(values[i]));
    __ Branch(&done);
  }
  gen_insn += 3 * kSwitchTableCases;

  // If offset from here to first branch instr is greater than max allowed
  // offset for trampoline ...
  CHECK_LT(kMaxOffsetForTrampolineStart, masm.pc_offset() - offs1);
  // ... number of generated instructions must be greater then "gen_insn",
  // as we are expecting trampoline generation
  CHECK_LT(gen_insn, (masm.pc_offset() - offs1) / kInstrSize);

  __ bind(&done);
  __ Pop(ra);
  __ jr(ra);
  __ nop();

  __ bind(&end);
  __ Branch(&near_start);

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
#ifdef OBJECT_PRINT
  Print(*code, std::cout);
#endif
  auto f = GeneratedCode<F1>::FromCode(isolate, *code);
  for (int i = 0; i < kSwitchTableCases; ++i) {
    int64_t res = reinterpret_cast<int64_t>(f.Call(i, 0, 0, 0, 0));
    // ::printf("f(%d) = %" PRId64 "\n", i, res);
    CHECK_EQ(values[i], res);
  }
}

// Emits an always-taken branch to a label bound more than a branch's reach
// away, which forces the trampoline pool out.
static void EmitTrampolinePool(MacroAssembler& masm) {
  Label pending;
  __ Branch(&pending, eq, a0, Operand(a0));
  for (int i = 0; i < Assembler::kMaxBranchOffset / kInstrSize; ++i) {
    __ addi(a1, a1, 1);
  }
  __ bind(&pending);
}

TEST_F(MacroAssemblerTest, far_jump_pool) {
  // Past the trampoline pool, a branch to a label not bound yet is a jal, and
  // a far-jump pool keeps it in reach of a label bound further away than a
  // jal reaches.
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});

  const int kFillInstr = Assembler::kMaxJumpOffset / kInstrSize + 1024;
  Label far, far_cond, done;

  __ mv(a1, zero_reg);
  EmitTrampolinePool(masm);

  // The conditional branch skips a jal, and the unconditional one is one.
  int cond_pos = masm.pc_offset();
  __ Branch(&far_cond, eq, a0, Operand(zero_reg));
  CHECK(Assembler::IsJal(masm.instr_at(cond_pos + kInstrSize)));
  int jump_pos = masm.pc_offset();
  __ Branch(&far);
  CHECK(Assembler::IsJal(masm.instr_at(jump_pos)));

  for (int i = 0; i < kFillInstr; ++i) {
    __ addi(a1, a1, 1);
  }
  __ bind(&far);
  __ li(a0, Operand(1));
  __ Branch(&done);
  __ bind(&far_cond);
  __ li(a0, Operand(2));
  __ bind(&done);
  // a1 counts any filler that ran, which none should.
  __ add(a0, a0, a1);
  __ jr(ra);

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
  auto f = GeneratedCode<F1>::FromCode(isolate, *code);
  CHECK_EQ(2, reinterpret_cast<int64_t>(f.Call(0, 0, 0, 0, 0)));
  CHECK_EQ(1, reinterpret_cast<int64_t>(f.Call(1, 0, 0, 0, 0)));
}

TEST_F(MacroAssemblerTest, far_jump_pool_waits_for_short_branch) {
  // A far-jump pool must not be inserted between a short branch and the label
  // it branches to: the branch reaches only kMaxBranchOffset bytes and, unlike
  // a jump, has no pool slot to fall back on. The pool waits for the branch to
  // be bound. Sweep back-to-back short-branch blocks across the whole window
  // where the pool could come due, so it is due inside some block wherever
  // exactly the deadline falls; a single block could miss it (on main the
  // pool lands past the block, splitting nothing).
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});

  // Enough pending jumps that the pool they need is larger than a short
  // branch reaches, so the pool cannot be placed inside a branch's span.
  const int kPendingJumps = 600;
  // Body each branch skips. Well inside a branch's reach on its own, so only
  // a pool inserted here could put the label out of reach.
  const int kBodyInstr = 250;

  Label far, body;
  __ mv(a1, zero_reg);
  EmitTrampolinePool(masm);

  // Skip the block of pending jumps on the path this test runs; both of its
  // calls take the branch. The jump to `body` is the first pending jump, so
  // it sets the start the far-jump check is measured from.
  int far_start = masm.pc_offset();
  __ Branch(&body, eq, a0, Operand(a0));

  for (int i = 0; i < kPendingJumps; ++i) {
    __ Branch(&far);
    CHECK(Assembler::IsJal(masm.instr_at(masm.pc_offset() - kInstrSize)));
  }
  __ bind(&body);

  // The pool is due somewhere within kMaxJumpOffset of the first pending
  // jump, earlier by its size, the room reserved for a pending short branch
  // (see Assembler::UpdateFarJumpCheck) and a BlockPoolsScope's kGap. Start
  // before the last possible point by the whole reserve and sweep past it,
  // covering the deadline without repeating its formula.
  int pool_size = Assembler::kTrampolinePoolOverhead +
                  kPendingJumps * Assembler::kTrampolineSlotsSize;
  int sweep_start = far_start + Assembler::kMaxJumpOffset - pool_size -
                    Assembler::kShortBranchWaitReserve -
                    Assembler::BlockPoolsScope::kGap;
  int sweep_end = far_start + Assembler::kMaxJumpOffset;
  while (masm.pc_offset() + 2 * kInstrSize < sweep_start) {
    __ addi(a2, a2, 1);
  }

  int blocks = 0;
  while (masm.pc_offset() < sweep_end) {
    Label near;
    __ BranchShort(&near, ne, a0, Operand(zero_reg));
    // Capture after emission: BranchShort's own BlockPoolsScope may emit the
    // pool before the branch, which is legal.
    int branch_pos = masm.pc_offset() - kInstrSize;
    CHECK(Assembler::IsBranch(masm.instr_at(branch_pos)));
    for (int i = 0; i < kBodyInstr; ++i) {
      __ addi(a1, a1, 1);
    }
    int near_pos = masm.pc_offset();
    __ bind(&near);

    // Nothing was inserted in the branch's span: the body is still the
    // sequence of addis emitted for it, and the branch still points at its
    // own label. A pool here would be one it cannot jump over.
    for (int pos = branch_pos + kInstrSize; pos < near_pos; pos += kInstrSize) {
      CHECK(Assembler::IsAddi(masm.instr_at(pos)));
    }
    CHECK_EQ(Assembler::BranchOffset(masm.instr_at(branch_pos)),
             near_pos - branch_pos);
    ++blocks;
  }
  __ bind(&far);

  __ mv(a0, a1);
  __ jr(ra);

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
  auto f = GeneratedCode<F1>::FromCode(isolate, *code);
  // The first call has a0 == 0, so it runs every body the branches skip; the
  // second one branches over them. Neither runs the block of pending jumps.
  CHECK_EQ(blocks * kBodyInstr,
           reinterpret_cast<int64_t>(f.Call(0, 0, 0, 0, 0)));
  CHECK_EQ(0, reinterpret_cast<int64_t>(f.Call(1, 0, 0, 0, 0)));
}

TEST_F(MacroAssemblerTest, far_jump_chain) {
  // A jal to a label not bound yet also holds the link to the label's
  // previous use. Where that use is beyond a jal's reach, the branch is
  // auipc+jr instead.
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true});

  const int kFillInstr = Assembler::kMaxJumpOffset / kInstrSize + 1024;
  Label target;

  __ mv(a1, zero_reg);
  EmitTrampolinePool(masm);

  int first_pos = masm.pc_offset();
  __ Branch(&target, eq, a0, Operand(zero_reg));
  CHECK(Assembler::IsJal(masm.instr_at(first_pos + kInstrSize)));
  for (int i = 0; i < kFillInstr; ++i) {
    __ addi(a1, a1, 1);
  }
  int second_pos = masm.pc_offset();
  __ Branch(&target);
  CHECK(Assembler::IsAuipc(masm.instr_at(second_pos)));
  __ bind(&target);
  __ mv(a0, a1);
  __ jr(ra);

  CodeDesc desc;
  masm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
  auto f = GeneratedCode<F1>::FromCode(isolate, *code);
  CHECK_EQ(0, reinterpret_cast<int64_t>(f.Call(0, 0, 0, 0, 0)));
  CHECK_EQ(kFillInstr, reinterpret_cast<int64_t>(f.Call(1, 0, 0, 0, 0)));
}

TEST_F(MacroAssemblerTest, CalcScaledAddress) {
  struct TestCaseLsa {
    int64_t rt;
    int64_t rs;
    uint8_t sa;
    uint64_t expected_res;
  };

  struct TestCaseLsa tc[] = {// rt, rs, sa, expected_res
                             {0x4, 0x1, 1, 0x6},
                             {0x4, 0x1, 2, 0x8},
                             {0x4, 0x1, 3, 0xC},
                             {0x4, 0x1, 4, 0x14},
                             {0x4, 0x1, 5, 0x24},
                             {0x0, 0x1, 1, 0x2},
                             {0x0, 0x1, 2, 0x4},
                             {0x0, 0x1, 3, 0x8},
                             {0x0, 0x1, 4, 0x10},
                             {0x0, 0x1, 5, 0x20},
                             {0x4, 0x0, 1, 0x4},
                             {0x4, 0x0, 2, 0x4},
                             {0x4, 0x0, 3, 0x4},
                             {0x4, 0x0, 4, 0x4},
                             {0x4, 0x0, 5, 0x4},

                             // Shift overflow.
                             {0x4, INT64_MAX, 1, 0x2},
                             {0x4, INT64_MAX >> 1, 2, 0x0},
                             {0x4, INT64_MAX >> 2, 3, 0xFFFFFFFFFFFFFFFC},
                             {0x4, INT64_MAX >> 3, 4, 0xFFFFFFFFFFFFFFF4},
                             {0x4, INT64_MAX >> 4, 5, 0xFFFFFFFFFFFFFFE4},

                             // Signed addition overflow.
                             {INT64_MAX - 1, 0x1, 1, 0x8000000000000000},
                             {INT64_MAX - 3, 0x1, 2, 0x8000000000000000},
                             {INT64_MAX - 7, 0x1, 3, 0x8000000000000000},
                             {INT64_MAX - 15, 0x1, 4, 0x8000000000000000},
                             {INT64_MAX - 31, 0x1, 5, 0x8000000000000000},

                             // Addition overflow.
                             {-2, 0x1, 1, 0x0},
                             {-4, 0x1, 2, 0x0},
                             {-8, 0x1, 3, 0x0},
                             {-16, 0x1, 4, 0x0},
                             {-32, 0x1, 5, 0x0}};

  size_t nr_test_cases = sizeof(tc) / sizeof(TestCaseLsa);
  for (size_t i = 0; i < nr_test_cases; ++i) {
    uint64_t res = run_CalcScaledAddress(tc[i].rt, tc[i].rs, tc[i].sa);
    CHECK_EQ(tc[i].expected_res, res);
  }
}

static const std::vector<uint32_t> cvt_trunc_uint32_test_values() {
  static const uint32_t kValues[] = {0x00000000, 0x00000001, 0x00FFFF00,
                                     0x7FFFFFFF, 0x80000000, 0x80000001,
                                     0x80FFFF00, 0x8FFFFFFF};
  return std::vector<uint32_t>(&kValues[0], &kValues[arraysize(kValues)]);
}

static const std::vector<int32_t> cvt_trunc_int32_test_values() {
  static const int32_t kValues[] = {
      static_cast<int32_t>(0x00000000), static_cast<int32_t>(0x00000001),
      static_cast<int32_t>(0x00FFFF00), static_cast<int32_t>(0x7FFFFFFF),
      static_cast<int32_t>(0x80000000), static_cast<int32_t>(0x80000001),
      static_cast<int32_t>(0x80FFFF00), static_cast<int32_t>(0x8FFFFFFF),
      static_cast<int32_t>(0xFFFFFFFF)};
  return std::vector<int32_t>(&kValues[0], &kValues[arraysize(kValues)]);
}

static const std::vector<uint64_t> cvt_trunc_uint64_test_values() {
  static const uint64_t kValues[] = {
      0x0000000000000000, 0x0000000000000001, 0x0000FFFFFFFF0000,
      0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0x8000000000000001,
      0x8000FFFFFFFF0000, 0x8FFFFFFFFFFFFFFF /*, 0xFFFFFFFFFFFFFFFF*/};
  return std::vector<uint64_t>(&kValues[0], &kValues[arraysize(kValues)]);
}

static const std::vector<int64_t> cvt_trunc_int64_test_values() {
  static const int64_t kValues[] = {static_cast<int64_t>(0x0000000000000000),
                                    static_cast<int64_t>(0x0000000000000001),
                                    static_cast<int64_t>(0x0000FFFFFFFF0000),
                                    // static_cast<int64_t>(0x7FFFFFFFFFFFFFFF),
                                    static_cast<int64_t>(0x8000000000000000),
                                    static_cast<int64_t>(0x8000000000000001),
                                    static_cast<int64_t>(0x8000FFFFFFFF0000),
                                    static_cast<int64_t>(0x8FFFFFFFFFFFFFFF),
                                    static_cast<int64_t>(0xFFFFFFFFFFFFFFFF)};
  return std::vector<int64_t>(&kValues[0], &kValues[arraysize(kValues)]);
}

#define FOR_INPUTS3(ctype, var, test_vector)    \
  std::vector<ctype> var##_vec = test_vector(); \
  for (ctype var : var##_vec)

#define FOR_INT32_INPUTS3(var, test_vector) \
  FOR_INPUTS3(int32_t, var, test_vector)
#define FOR_INT64_INPUTS3(var, test_vector) \
  FOR_INPUTS3(int64_t, var, test_vector)
#define FOR_UINT32_INPUTS3(var, test_vector) \
  FOR_INPUTS3(uint32_t, var, test_vector)
#define FOR_UINT64_INPUTS3(var, test_vector) \
  FOR_INPUTS3(uint64_t, var, test_vector)

#define FOR_TWO_INPUTS(ctype, var1, var2, test_vector)      \
  std::vector<ctype> var##_vec = test_vector();             \
  std::vector<ctype>::iterator var1;                        \
  std::vector<ctype>::reverse_iterator var2;                \
  for (var1 = var##_vec.begin(), var2 = var##_vec.rbegin(); \
       var1 != var##_vec.end(); ++var1, ++var2)

#define FOR_INT32_TWO_INPUTS(var1, var2, test_vector) \
  FOR_TWO_INPUTS(int32_t, var1, var2, test_vector)

TEST_F(MacroAssemblerTest, Cvt_s_uw_Trunc_uw_s) {
  auto fn = [](MacroAssembler& masm) {
    __ Cvt_s_uw(fa0, a0);
    __ Trunc_uw_s(a0, fa0);
  };
  FOR_UINT32_INPUTS3(i, cvt_trunc_uint32_test_values) {
    // some integers cannot be represented precisely in float,  input may
    // not directly match the return value of GenAndRunTest
    CHECK_EQ(static_cast<uint32_t>(static_cast<float>(i)),
             GenAndRunTest<uint32_t>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, Cvt_s_ul_Trunc_ul_s) {
  auto fn = [](MacroAssembler& masm) {
    __ Cvt_s_ul(fa0, a0);
    __ Trunc_ul_s(a0, fa0);
  };
  FOR_UINT64_INPUTS3(i, cvt_trunc_uint64_test_values) {
    CHECK_EQ(static_cast<uint64_t>(static_cast<float>(i)),
             GenAndRunTest<uint64_t>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, Cvt_d_ul_Trunc_ul_d) {
  auto fn = [](MacroAssembler& masm) {
    __ Cvt_d_ul(fa0, a0);
    __ Trunc_ul_d(a0, fa0);
  };
  FOR_UINT64_INPUTS3(i, cvt_trunc_uint64_test_values) {
    CHECK_EQ(static_cast<uint64_t>(static_cast<double>(i)),
             GenAndRunTest<uint64_t>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, cvt_d_l_Trunc_l_d) {
  auto fn = [](MacroAssembler& masm) {
    __ fcvt_d_l(fa0, a0);
    __ Trunc_l_d(a0, fa0);
  };
  FOR_INT64_INPUTS3(i, cvt_trunc_int64_test_values) {
    CHECK_EQ(static_cast<int64_t>(static_cast<double>(i)),
             GenAndRunTest<int64_t>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, cvt_d_w_Trunc_w_d) {
  auto fn = [](MacroAssembler& masm) {
    __ fcvt_d_w(fa0, a0);
    __ Trunc_w_d(a0, fa0);
  };
  FOR_INT32_INPUTS3(i, cvt_trunc_int32_test_values) {
    CHECK_EQ(static_cast<int32_t>(static_cast<double>(i)),
             GenAndRunTest<int32_t>(i, fn));
  }
}

static const std::vector<int64_t> overflow_int64_test_values() {
  static const int64_t kValues[] = {static_cast<int64_t>(0xF000000000000000),
                                    static_cast<int64_t>(0x0000000000000001),
                                    static_cast<int64_t>(0xFF00000000000000),
                                    static_cast<int64_t>(0x0000F00111111110),
                                    static_cast<int64_t>(0x0F00001000000000),
                                    static_cast<int64_t>(0x991234AB12A96731),
                                    static_cast<int64_t>(0xB0FFFF0F0F0F0F01),
                                    static_cast<int64_t>(0x00006FFFFFFFFFFF),
                                    static_cast<int64_t>(0xFFFFFFFFFFFFFFFF)};
  return std::vector<int64_t>(&kValues[0], &kValues[arraysize(kValues)]);
}

TEST_F(MacroAssemblerTest, OverflowInstructions) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  struct T {
    int64_t lhs;
    int64_t rhs;
    int64_t output_add;
    int64_t output_add2;
    int64_t output_sub;
    int64_t output_sub2;
    int64_t output_mul;
    int64_t output_mul2;
    int64_t overflow_add;
    int64_t overflow_add2;
    int64_t overflow_sub;
    int64_t overflow_sub2;
    int64_t overflow_mul;
    int64_t overflow_mul2;
  } t;

  FOR_INT64_INPUTS3(i, overflow_int64_test_values) {
    FOR_INT64_INPUTS3(j, overflow_int64_test_values) {
      auto ii = i;
      auto jj = j;
      int64_t expected_add, expected_sub;
      int32_t ii32 = static_cast<int32_t>(ii);
      int32_t jj32 = static_cast<int32_t>(jj);
      int32_t expected_mul;
      int64_t expected_add_ovf, expected_sub_ovf, expected_mul_ovf;

      auto fn = [](MacroAssembler& masm) {
        __ Ld(t0, MemOperand(a0, offsetof(T, lhs)));
        __ Ld(t1, MemOperand(a0, offsetof(T, rhs)));

        __ AddOverflowWord(t2, t0, Operand(t1), a1);
        __ Sd(t2, MemOperand(a0, offsetof(T, output_add)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add)));
        __ mv(a1, zero_reg);
        __ AddOverflowWord(t0, t0, Operand(t1), a1);
        __ Sd(t0, MemOperand(a0, offsetof(T, output_add2)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add2)));

        __ Ld(t0, MemOperand(a0, offsetof(T, lhs)));
        __ Ld(t1, MemOperand(a0, offsetof(T, rhs)));

        __ SubOverflowWord(t2, t0, Operand(t1), a1);
        __ Sd(t2, MemOperand(a0, offsetof(T, output_sub)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub)));
        __ mv(a1, zero_reg);
        __ SubOverflowWord(t0, t0, Operand(t1), a1);
        __ Sd(t0, MemOperand(a0, offsetof(T, output_sub2)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub2)));

        __ Ld(t0, MemOperand(a0, offsetof(T, lhs)));
        __ Ld(t1, MemOperand(a0, offsetof(T, rhs)));
        __ SignExtendWord(t0, t0);
        __ SignExtendWord(t1, t1);
        __ MulOverflow32(t2, t0, Operand(t1), a1);
        __ Sd(t2, MemOperand(a0, offsetof(T, output_mul)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_mul)));
        __ mv(a1, zero_reg);
        __ MulOverflow32(t0, t0, Operand(t1), a1);
        __ Sd(t0, MemOperand(a0, offsetof(T, output_mul2)));
        __ Sd(a1, MemOperand(a0, offsetof(T, overflow_mul2)));
      };
      auto f = AssembleCode<F3>(isolate, fn);

      t.lhs = ii;
      t.rhs = jj;
      f.Call(&t, 0, 0, 0, 0);

      expected_add_ovf = base::bits::SignedAddOverflow64(ii, jj, &expected_add);
      expected_sub_ovf = base::bits::SignedSubOverflow64(ii, jj, &expected_sub);
      expected_mul_ovf =
          base::bits::SignedMulOverflow32(ii32, jj32, &expected_mul);

      CHECK_EQ(expected_add_ovf, t.overflow_add < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub < 0);
      CHECK_EQ(expected_mul_ovf, t.overflow_mul != 0);

      CHECK_EQ(t.overflow_add, t.overflow_add2);
      CHECK_EQ(t.overflow_sub, t.overflow_sub2);
      CHECK_EQ(t.overflow_mul, t.overflow_mul2);

      CHECK_EQ(expected_add, t.output_add);
      CHECK_EQ(expected_add, t.output_add2);
      CHECK_EQ(expected_sub, t.output_sub);
      CHECK_EQ(expected_sub, t.output_sub2);
      if (!expected_mul_ovf) {
        CHECK_EQ(expected_mul, t.output_mul);
        CHECK_EQ(expected_mul, t.output_mul2);
      }
    }
  }
}

// The right operand as an immediate, which is how Maglev's SmiAddConstant
// and SmiSubConstant call these: li puts it in the scratch register that the
// overflow computation also writes.
TEST_F(MacroAssemblerTest, OverflowImmediate) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  struct T {
    int64_t lhs;
    int64_t output_add;
    int64_t output_add2;
    int64_t output_sub;
    int64_t output_sub2;
    int64_t overflow_add;
    int64_t overflow_add2;
    int64_t overflow_sub;
    int64_t overflow_sub2;
  } t;

  // Small immediates, and Smis as they are without pointer compression.
  static const int64_t kImmediates[] = {1,
                                        -1,
                                        2047,
                                        -2048,
                                        int64_t{1} << 32,
                                        -(int64_t{1} << 32),
                                        int64_t{0x7FFFFFFF} << 32,
                                        std::numeric_limits<int64_t>::min()};
  std::vector<int64_t> lhs_values = overflow_int64_test_values();
  lhs_values.push_back(std::numeric_limits<int64_t>::max());
  lhs_values.push_back(std::numeric_limits<int64_t>::min());
  lhs_values.push_back(int64_t{0x7FFFFFFF} << 32);
  lhs_values.push_back(0);

  for (int64_t imm : kImmediates) {
    auto fn = [imm](MacroAssembler& masm) {
      __ Ld(t0, MemOperand(a0, offsetof(T, lhs)));
      __ AddOverflowWord(t2, t0, Operand(imm), a1);
      __ Sd(t2, MemOperand(a0, offsetof(T, output_add)));
      __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add)));
      __ mv(a1, zero_reg);
      __ AddOverflowWord(t0, t0, Operand(imm), a1);
      __ Sd(t0, MemOperand(a0, offsetof(T, output_add2)));
      __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add2)));

      __ Ld(t0, MemOperand(a0, offsetof(T, lhs)));
      __ SubOverflowWord(t2, t0, Operand(imm), a1);
      __ Sd(t2, MemOperand(a0, offsetof(T, output_sub)));
      __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub)));
      __ mv(a1, zero_reg);
      __ SubOverflowWord(t0, t0, Operand(imm), a1);
      __ Sd(t0, MemOperand(a0, offsetof(T, output_sub2)));
      __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub2)));
    };
    auto f = AssembleCode<F3>(isolate, fn);

    for (int64_t lhs : lhs_values) {
      t.lhs = lhs;
      f.Call(&t, 0, 0, 0, 0);

      int64_t expected_add, expected_sub;
      bool expected_add_ovf =
          base::bits::SignedAddOverflow64(lhs, imm, &expected_add);
      bool expected_sub_ovf =
          base::bits::SignedSubOverflow64(lhs, imm, &expected_sub);

      CHECK_EQ(expected_add_ovf, t.overflow_add < 0);
      CHECK_EQ(expected_add_ovf, t.overflow_add2 < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub2 < 0);
      CHECK_EQ(expected_add, t.output_add);
      CHECK_EQ(expected_add, t.output_add2);
      CHECK_EQ(expected_sub, t.output_sub);
      CHECK_EQ(expected_sub, t.output_sub2);
    }
  }
}

TEST_F(MacroAssemblerTest, Overflow32Instructions) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  struct T {
    int64_t lhs;
    int64_t rhs;
    int64_t output_add;   // dst aliases neither input
    int64_t output_add2;  // dst == left
    int64_t output_add3;  // dst == right
    int64_t output_sub;
    int64_t output_sub2;
    int64_t output_sub3;
    int64_t overflow_add;
    int64_t overflow_add2;
    int64_t overflow_add3;
    int64_t overflow_sub;
    int64_t overflow_sub2;
    int64_t overflow_sub3;
  } t;

  auto fn = [](MacroAssembler& masm) {
    __ Lw(t0, MemOperand(a0, offsetof(T, lhs)));
    __ Lw(t1, MemOperand(a0, offsetof(T, rhs)));
    __ AddOverflow32(t2, t0, Operand(t1), a1);
    __ Sd(t2, MemOperand(a0, offsetof(T, output_add)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add)));
    __ AddOverflow32(t0, t0, Operand(t1), a1);
    __ Sd(t0, MemOperand(a0, offsetof(T, output_add2)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add2)));
    __ Lw(t0, MemOperand(a0, offsetof(T, lhs)));
    __ AddOverflow32(t1, t0, Operand(t1), a1);
    __ Sd(t1, MemOperand(a0, offsetof(T, output_add3)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_add3)));

    __ Lw(t0, MemOperand(a0, offsetof(T, lhs)));
    __ Lw(t1, MemOperand(a0, offsetof(T, rhs)));
    __ SubOverflow32(t2, t0, Operand(t1), a1);
    __ Sd(t2, MemOperand(a0, offsetof(T, output_sub)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub)));
    __ SubOverflow32(t0, t0, Operand(t1), a1);
    __ Sd(t0, MemOperand(a0, offsetof(T, output_sub2)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub2)));
    __ Lw(t0, MemOperand(a0, offsetof(T, lhs)));
    __ SubOverflow32(t1, t0, Operand(t1), a1);
    __ Sd(t1, MemOperand(a0, offsetof(T, output_sub3)));
    __ Sd(a1, MemOperand(a0, offsetof(T, overflow_sub3)));
  };
  auto f = AssembleCode<F3>(isolate, fn);

  static const int32_t kValues[] = {0,
                                    1,
                                    -1,
                                    12345,
                                    0x40000000,
                                    -0x40000000,
                                    0x7FFFFFFE,
                                    std::numeric_limits<int32_t>::max(),
                                    std::numeric_limits<int32_t>::min()};
  for (int32_t lhs : kValues) {
    for (int32_t rhs : kValues) {
      t.lhs = lhs;
      t.rhs = rhs;
      f.Call(&t, 0, 0, 0, 0);

      int32_t expected_add, expected_sub;
      bool expected_add_ovf =
          base::bits::SignedAddOverflow32(lhs, rhs, &expected_add);
      bool expected_sub_ovf =
          base::bits::SignedSubOverflow32(lhs, rhs, &expected_sub);

      CHECK_EQ(expected_add_ovf, t.overflow_add < 0);
      CHECK_EQ(expected_add_ovf, t.overflow_add2 < 0);
      CHECK_EQ(expected_add_ovf, t.overflow_add3 < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub2 < 0);
      CHECK_EQ(expected_sub_ovf, t.overflow_sub3 < 0);
      CHECK_EQ(expected_add, t.output_add);
      CHECK_EQ(expected_add, t.output_add2);
      CHECK_EQ(expected_add, t.output_add3);
      CHECK_EQ(expected_sub, t.output_sub);
      CHECK_EQ(expected_sub, t.output_sub2);
      CHECK_EQ(expected_sub, t.output_sub3);
    }
  }
}

TEST_F(MacroAssemblerTest, min_max_nan) {
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);

  struct TestFloat {
    double a;
    double b;
    double c;
    double d;
    float e;
    float f;
    float g;
    float h;
  } test;

  const int kTableLength = 13;

  double inputsa[kTableLength] = {2.0,   3.0,    -0.0,  0.0,    42.0,
                                  inf_d, minf_d, inf_d, qnan_d, 3.0,
                                  inf_d, qnan_d, qnan_d};
  double inputsb[kTableLength] = {3.0,    2.0,   0.0,    -0.0, inf_d,
                                  42.0,   inf_d, minf_d, 3.0,  qnan_d,
                                  qnan_d, inf_d, qnan_d};
  double outputsdmin[kTableLength] = {2.0,    2.0,    -0.0,   -0.0,   42.0,
                                      42.0,   minf_d, minf_d, qnan_d, qnan_d,
                                      qnan_d, qnan_d, qnan_d};
  double outputsdmax[kTableLength] = {3.0,    3.0,    0.0,   0.0,    inf_d,
                                      inf_d,  inf_d,  inf_d, qnan_d, qnan_d,
                                      qnan_d, qnan_d, qnan_d};

  float inputse[kTableLength] = {2.0,   3.0,    -0.0,  0.0,    42.0,
                                 inf_f, minf_f, inf_f, qnan_f, 3.0,
                                 inf_f, qnan_f, qnan_f};
  float inputsf[kTableLength] = {3.0,    2.0,   0.0,    -0.0, inf_f,
                                 42.0,   inf_f, minf_f, 3.0,  qnan_f,
                                 qnan_f, inf_f, qnan_f};
  float outputsfmin[kTableLength] = {2.0,    2.0,    -0.0,   -0.0,   42.0,
                                     42.0,   minf_f, minf_f, qnan_f, qnan_f,
                                     qnan_f, qnan_f, qnan_f};
  float outputsfmax[kTableLength] = {3.0,    3.0,    0.0,   0.0,    inf_f,
                                     inf_f,  inf_f,  inf_f, qnan_f, qnan_f,
                                     qnan_f, qnan_f, qnan_f};

  auto fn = [](MacroAssembler& masm) {
    __ push(s6);
    __ push(s11);
    __ InitializeRootRegister();
    __ LoadDouble(fa3, MemOperand(a0, offsetof(TestFloat, a)));
    __ LoadDouble(fa4, MemOperand(a0, offsetof(TestFloat, b)));
    __ LoadFloat(fa1, MemOperand(a0, offsetof(TestFloat, e)));
    __ LoadFloat(fa2, MemOperand(a0, offsetof(TestFloat, f)));
    __ Float64Min(fa5, fa3, fa4);
    __ Float64Max(fa6, fa3, fa4);
    __ Float32Min(fa7, fa1, fa2);
    __ Float32Max(fa0, fa1, fa2);
    __ StoreDouble(fa5, MemOperand(a0, offsetof(TestFloat, c)));
    __ StoreDouble(fa6, MemOperand(a0, offsetof(TestFloat, d)));
    __ StoreFloat(fa7, MemOperand(a0, offsetof(TestFloat, g)));
    __ StoreFloat(fa0, MemOperand(a0, offsetof(TestFloat, h)));
    __ pop(s11);
    __ pop(s6);
  };
  auto f = AssembleCode<F3>(isolate, fn);

  for (int i = 0; i < kTableLength; i++) {
    test.a = inputsa[i];
    test.b = inputsb[i];
    test.e = inputse[i];
    test.f = inputsf[i];

    f.Call(&test, 0, 0, 0, 0);

    CHECK_EQ(0, memcmp(&test.c, &outputsdmin[i], sizeof(test.c)));
    CHECK_EQ(0, memcmp(&test.d, &outputsdmax[i], sizeof(test.d)));
    CHECK_EQ(0, memcmp(&test.g, &outputsfmin[i], sizeof(test.g)));
    CHECK_EQ(0, memcmp(&test.h, &outputsfmax[i], sizeof(test.h)));
  }
}


TEST_F(MacroAssemblerTest, Sltu) {
  FOR_UINT64_INPUTS(i) {
    FOR_UINT64_INPUTS(j) {
      // compare against immediate value
      auto fn_1 = [j](MacroAssembler& masm) { __ Sltu(a0, a0, Operand(j)); };
      CHECK_EQ(i < j, GenAndRunTest<int32_t>(i, fn_1));
      // compare against registers
      auto fn_2 = [](MacroAssembler& masm) { __ Sltu(a0, a0, a1); };
      CHECK_EQ(i < j, GenAndRunTest<int32_t>(i, j, fn_2));
    }
  }
}

template <typename T, typename Inputs, typename Results>
static void GenerateMacroFloat32MinMax(MacroAssembler& masm) {
  T a = T::from_code(5);  // ft5
  T b = T::from_code(6);  // ft6
  T c = T::from_code(7);  // ft7

#define FLOAT_MIN_MAX(fminmax, res, x, y, res_field)        \
  __ LoadFloat(x, MemOperand(a0, offsetof(Inputs, src1_))); \
  __ LoadFloat(y, MemOperand(a0, offsetof(Inputs, src2_))); \
  __ fminmax(res, x, y);                                    \
  __ StoreFloat(res, MemOperand(a1, offsetof(Results, res_field)))

  // a = min(b, c);
  FLOAT_MIN_MAX(Float32Min, a, b, c, min_abc_);
  // a = min(a, b);
  FLOAT_MIN_MAX(Float32Min, a, a, b, min_aab_);
  // a = min(b, a);
  FLOAT_MIN_MAX(Float32Min, a, b, a, min_aba_);

  // a = max(b, c);
  FLOAT_MIN_MAX(Float32Max, a, b, c, max_abc_);
  // a = max(a, b);
  FLOAT_MIN_MAX(Float32Max, a, a, b, max_aab_);
  // a = max(b, a);
  FLOAT_MIN_MAX(Float32Max, a, b, a, max_aba_);

#undef FLOAT_MIN_MAX
}

TEST_F(MacroAssemblerTest, macro_float_minmax_f32) {
  // Test the Float32Min and Float32Max macros.

  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);

  struct Inputs {
    float src1_;
    float src2_;
  };

  struct Results {
    // Check all register aliasing possibilities in order to exercise all
    // code-paths in the macro masm.
    float min_abc_;
    float min_aab_;
    float min_aba_;
    float max_abc_;
    float max_aab_;
    float max_aba_;
  };

  auto f = AssembleCode<F4>(
      isolate, GenerateMacroFloat32MinMax<FPURegister, Inputs, Results>);

#define CHECK_MINMAX(src1, src2, min, max)                                \
  do {                                                                    \
    Inputs inputs = {src1, src2};                                         \
    Results results;                                                      \
    f.Call(&inputs, &results, 0, 0, 0);                                   \
    CHECK_EQ(base::bit_cast<uint32_t>(min),                               \
             base::bit_cast<uint32_t>(results.min_abc_));                 \
    CHECK_EQ(base::bit_cast<uint32_t>(min),                               \
             base::bit_cast<uint32_t>(results.min_aab_));                 \
    CHECK_EQ(base::bit_cast<uint32_t>(min),                               \
             base::bit_cast<uint32_t>(results.min_aba_));                 \
    CHECK_EQ(base::bit_cast<uint32_t>(max),                               \
             base::bit_cast<uint32_t>(results.max_abc_));                 \
    CHECK_EQ(base::bit_cast<uint32_t>(max),                               \
             base::bit_cast<uint32_t>(results.max_aab_));                 \
    CHECK_EQ(base::bit_cast<uint32_t>(max),                               \
             base::bit_cast<uint32_t>(                                    \
                 results.max_aba_)); /* Use a base::bit_cast to correctly \
                              identify -0.0 and NaNs. */                  \
  } while (0)

  float nan_a = std::numeric_limits<float>::quiet_NaN();
  float nan_b = std::numeric_limits<float>::quiet_NaN();

  CHECK_MINMAX(1.0f, -1.0f, -1.0f, 1.0f);
  CHECK_MINMAX(-1.0f, 1.0f, -1.0f, 1.0f);
  CHECK_MINMAX(0.0f, -1.0f, -1.0f, 0.0f);
  CHECK_MINMAX(-1.0f, 0.0f, -1.0f, 0.0f);
  CHECK_MINMAX(-0.0f, -1.0f, -1.0f, -0.0f);
  CHECK_MINMAX(-1.0f, -0.0f, -1.0f, -0.0f);
  CHECK_MINMAX(0.0f, 1.0f, 0.0f, 1.0f);
  CHECK_MINMAX(1.0f, 0.0f, 0.0f, 1.0f);

  CHECK_MINMAX(0.0f, 0.0f, 0.0f, 0.0f);
  CHECK_MINMAX(-0.0f, -0.0f, -0.0f, -0.0f);
  CHECK_MINMAX(-0.0f, 0.0f, -0.0f, 0.0f);
  CHECK_MINMAX(0.0f, -0.0f, -0.0f, 0.0f);

  CHECK_MINMAX(0.0f, nan_a, nan_a, nan_a);
  CHECK_MINMAX(nan_a, 0.0f, nan_a, nan_a);
  CHECK_MINMAX(nan_a, nan_b, nan_a, nan_a);
  CHECK_MINMAX(nan_b, nan_a, nan_b, nan_b);

#undef CHECK_MINMAX
}

template <typename T, typename Inputs, typename Results>
static void GenerateMacroFloat64MinMax(MacroAssembler& masm) {
  T a = T::from_code(5);  // ft5
  T b = T::from_code(6);  // ft6
  T c = T::from_code(7);  // ft7

#define FLOAT_MIN_MAX(fminmax, res, x, y, res_field)         \
  __ LoadDouble(x, MemOperand(a0, offsetof(Inputs, src1_))); \
  __ LoadDouble(y, MemOperand(a0, offsetof(Inputs, src2_))); \
  __ fminmax(res, x, y);                                     \
  __ StoreDouble(res, MemOperand(a1, offsetof(Results, res_field)))

  // a = min(b, c);
  FLOAT_MIN_MAX(Float64Min, a, b, c, min_abc_);
  // a = min(a, b);
  FLOAT_MIN_MAX(Float64Min, a, a, b, min_aab_);
  // a = min(b, a);
  FLOAT_MIN_MAX(Float64Min, a, b, a, min_aba_);

  // a = max(b, c);
  FLOAT_MIN_MAX(Float64Max, a, b, c, max_abc_);
  // a = max(a, b);
  FLOAT_MIN_MAX(Float64Max, a, a, b, max_aab_);
  // a = max(b, a);
  FLOAT_MIN_MAX(Float64Max, a, b, a, max_aba_);

#undef FLOAT_MIN_MAX
}

TEST_F(MacroAssemblerTest, macro_float_minmax_f64) {
  // Test the Float64Min and Float64Max macros.

  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);

  struct Inputs {
    double src1_;
    double src2_;
  };

  struct Results {
    // Check all register aliasing possibilities in order to exercise all
    // code-paths in the macro masm.
    double min_abc_;
    double min_aab_;
    double min_aba_;
    double max_abc_;
    double max_aab_;
    double max_aba_;
  };

  auto f = AssembleCode<F4>(
      isolate, GenerateMacroFloat64MinMax<DoubleRegister, Inputs, Results>);

#define CHECK_MINMAX(src1, src2, min, max)                          \
  do {                                                              \
    Inputs inputs = {src1, src2};                                   \
    Results results;                                                \
    f.Call(&inputs, &results, 0, 0, 0);                             \
    CHECK_EQ(base::bit_cast<uint64_t>(min),                         \
             base::bit_cast<uint64_t>(results.min_abc_));           \
    CHECK_EQ(base::bit_cast<uint64_t>(min),                         \
             base::bit_cast<uint64_t>(results.min_aab_));           \
    CHECK_EQ(base::bit_cast<uint64_t>(min),                         \
             base::bit_cast<uint64_t>(results.min_aba_));           \
    CHECK_EQ(base::bit_cast<uint64_t>(max),                         \
             base::bit_cast<uint64_t>(results.max_abc_));           \
    CHECK_EQ(base::bit_cast<uint64_t>(max),                         \
             base::bit_cast<uint64_t>(results.max_aab_));           \
    CHECK_EQ(base::bit_cast<uint64_t>(max),                         \
             base::bit_cast<uint64_t>(results.max_aba_));           \
    /* Use a base::bit_cast to correctly identify -0.0 and NaNs. */ \
  } while (0)

  double nan_a = qnan_d;
  double nan_b = qnan_d;

  CHECK_MINMAX(1.0, -1.0, -1.0, 1.0);
  CHECK_MINMAX(-1.0, 1.0, -1.0, 1.0);
  CHECK_MINMAX(0.0, -1.0, -1.0, 0.0);
  CHECK_MINMAX(-1.0, 0.0, -1.0, 0.0);
  CHECK_MINMAX(-0.0, -1.0, -1.0, -0.0);
  CHECK_MINMAX(-1.0, -0.0, -1.0, -0.0);
  CHECK_MINMAX(0.0, 1.0, 0.0, 1.0);
  CHECK_MINMAX(1.0, 0.0, 0.0, 1.0);

  CHECK_MINMAX(0.0, 0.0, 0.0, 0.0);
  CHECK_MINMAX(-0.0, -0.0, -0.0, -0.0);
  CHECK_MINMAX(-0.0, 0.0, -0.0, 0.0);
  CHECK_MINMAX(0.0, -0.0, -0.0, 0.0);

  CHECK_MINMAX(0.0, nan_a, nan_a, nan_a);
  CHECK_MINMAX(nan_a, 0.0, nan_a, nan_a);
  CHECK_MINMAX(nan_a, nan_b, nan_a, nan_a);
  CHECK_MINMAX(nan_b, nan_a, nan_b, nan_b);

#undef CHECK_MINMAX
}

template <typename T>
static bool CompareF(T input1, T input2, FPUCondition cond) {
  switch (cond) {
    case EQ:
      return (input1 == input2);
    case LT:
      return (input1 < input2);
    case LE:
      return (input1 <= input2);
    case NE:
      return (input1 != input2);
    case GT:
      return (input1 > input2);
    case GE:
      return (input1 >= input2);
    default:
      UNREACHABLE();
  }
}

static bool CompareU(uint64_t input1, uint64_t input2, Condition cond) {
  switch (cond) {
    case eq:
      return (input1 == input2);
    case ne:
      return (input1 != input2);

    case Uless:
      return (input1 < input2);
    case Uless_equal:
      return (input1 <= input2);
    case Ugreater:
      return (input1 > input2);
    case Ugreater_equal:
      return (input1 >= input2);

    case less:
      return (static_cast<int64_t>(input1) < static_cast<int64_t>(input2));
    case less_equal:
      return (static_cast<int64_t>(input1) <= static_cast<int64_t>(input2));
    case greater:
      return (static_cast<int64_t>(input1) > static_cast<int64_t>(input2));
    case greater_equal:
      return (static_cast<int64_t>(input1) >= static_cast<int64_t>(input2));

    default:
      UNREACHABLE();
  }
}

static void FCompare32Helper(FPUCondition cond) {
  auto fn = [cond](MacroAssembler& masm) { __ CompareF32(a0, cond, fa0, fa1); };
  FOR_FLOAT32_INPUTS(i) {
    FOR_FLOAT32_INPUTS(j) {
      bool comp_res = CompareF(i, j, cond);
      CHECK_EQ(comp_res, GenAndRunTest<int32_t>(i, j, fn));
    }
  }
}

static void FCompare64Helper(FPUCondition cond) {
  auto fn = [cond](MacroAssembler& masm) { __ CompareF64(a0, cond, fa0, fa1); };
  FOR_FLOAT64_INPUTS(i) {
    FOR_FLOAT64_INPUTS(j) {
      bool comp_res = CompareF(i, j, cond);
      CHECK_EQ(comp_res, GenAndRunTest<int32_t>(i, j, fn));
    }
  }
}

TEST_F(MacroAssemblerTest, FCompare32_Branch) {
  FCompare32Helper(EQ);
  FCompare32Helper(LT);
  FCompare32Helper(LE);
  FCompare32Helper(NE);
  FCompare32Helper(GT);
  FCompare32Helper(GE);

  // test CompareIsNanF32: return true if any operand isnan
  auto fn = [](MacroAssembler& masm) { __ CompareIsNanF32(a0, fa0, fa1); };
  CHECK_EQ(false, GenAndRunTest<int32_t>(1023.01f, -100.23f, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(1023.01f, snan_f, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(snan_f, -100.23f, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(snan_f, qnan_f, fn));
}

TEST_F(MacroAssemblerTest, FCompare64_Branch) {
  FCompare64Helper(EQ);
  FCompare64Helper(LT);
  FCompare64Helper(LE);
  FCompare64Helper(NE);
  FCompare64Helper(GT);
  FCompare64Helper(GE);

  // test CompareIsNanF64: return true if any operand isnan
  auto fn = [](MacroAssembler& masm) { __ CompareIsNanF64(a0, fa0, fa1); };
  CHECK_EQ(false, GenAndRunTest<int32_t>(1023.01, -100.23, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(1023.01, snan_d, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(snan_d, -100.23, fn));
  CHECK_EQ(true, GenAndRunTest<int32_t>(snan_d, qnan_d, fn));
}

static void CompareIHelper(Condition cond) {
  FOR_UINT64_INPUTS(i) {
    FOR_UINT64_INPUTS(j) {
      auto input1 = i;
      auto input2 = j;
      bool comp_res = CompareU(input1, input2, cond);
      // test compare against immediate value
      auto fn1 = [cond, input2](MacroAssembler& masm) {
        __ CompareI(a0, a0, Operand(input2), cond);
      };
      CHECK_EQ(comp_res, GenAndRunTest<int32_t>(input1, fn1));
      // test compare registers
      auto fn2 = [cond](MacroAssembler& masm) {
        __ CompareI(a0, a0, Operand(a1), cond);
      };
      CHECK_EQ(comp_res, GenAndRunTest<int32_t>(input1, input2, fn2));
    }
  }
}

TEST_F(MacroAssemblerTest, CompareI) {
  CompareIHelper(eq);
  CompareIHelper(ne);

  CompareIHelper(greater);
  CompareIHelper(greater_equal);
  CompareIHelper(less);
  CompareIHelper(less_equal);

  CompareIHelper(Ugreater);
  CompareIHelper(Ugreater_equal);
  CompareIHelper(Uless);
  CompareIHelper(Uless_equal);
}

TEST_F(MacroAssemblerTest, Clz32) {
  auto fn = [](MacroAssembler& masm) { __ Clz32(a0, a0); };
  FOR_UINT32_INPUTS(i) {
    // __builtin_clzll(0) is undefined
    if (i == 0) continue;
    CHECK_EQ(__builtin_clz(i), GenAndRunTest<int>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, Ctz32) {
  auto fn = [](MacroAssembler& masm) { __ Ctz32(a0, a0); };
  FOR_UINT32_INPUTS(i) {
    // __builtin_clzll(0) is undefined
    if (i == 0) continue;
    CHECK_EQ(__builtin_ctz(i), GenAndRunTest<int>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, Clz64) {
  auto fn = [](MacroAssembler& masm) { __ Clz64(a0, a0); };
  FOR_UINT64_INPUTS(i) {
    // __builtin_clzll(0) is undefined
    if (i == 0) continue;
    CHECK_EQ(__builtin_clzll(i), GenAndRunTest<int>(i, fn));
  }
}

TEST_F(MacroAssemblerTest, Ctz64) {
  auto fn = [](MacroAssembler& masm) { __ Ctz64(a0, a0); };
  FOR_UINT64_INPUTS(i) {
    // __builtin_clzll(0) is undefined
    if (i == 0) continue;
    CHECK_EQ(__builtin_ctzll(i), GenAndRunTest<int>(i, fn));
  }
}

template <int NBYTES, bool USE_SCRATCH>
static void ByteSwapHelper() {
  DCHECK(NBYTES == 4 || NBYTES == 8);
  Func fn;
  if (USE_SCRATCH) {
    fn = [](MacroAssembler& masm) { __ ByteSwap(a0, a0, NBYTES, t0); };
  } else {
    fn = [](MacroAssembler& masm) { __ ByteSwap(a0, a0, NBYTES); };
  }

  if (NBYTES == 4) {
    CHECK_EQ((int32_t)0x89ab'cdef, GenAndRunTest<int32_t>(0xefcd'ab89, fn));
  } else {
    CHECK_EQ((int64_t)0x0123'4567'89ab'cdef,
             GenAndRunTest<int64_t>(0xefcd'ab89'6745'2301, fn));
  }
}

TEST_F(MacroAssemblerTest, ByteSwap) {
  ByteSwapHelper<4, true>();
  ByteSwapHelper<8, true>();
}

TEST_F(MacroAssemblerTest, ByteSwap_no_scratch) {
  ByteSwapHelper<4, false>();
  ByteSwapHelper<8, false>();
}

TEST_F(MacroAssemblerTest, Dpopcnt) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  uint64_t in[9];
  uint64_t out[9];
  uint64_t result[9];
  uint64_t val = 0xffffffffffffffffl;
  uint64_t cnt = 64;

  for (int i = 0; i < 7; i++) {
    in[i] = val;
    out[i] = cnt;
    cnt >>= 1;
    val >>= cnt;
  }

  in[7] = 0xaf1000000000000bl;
  out[7] = 10;
  in[8] = 0xe030000f00003000l;
  out[8] = 11;

  auto fn = [&in](MacroAssembler& masm) {
    __ mv(a4, a0);
    for (int i = 0; i < 7; i++) {
      // Load constant.
      __ li(a3, Operand(in[i]));
      __ Popcnt64(a5, a3, t0);
      __ Sd(a5, MemOperand(a4));
      __ Add64(a4, a4, Operand(kSystemPointerSize));
    }
    __ li(a3, Operand(in[7]));
    __ Popcnt64(a5, a3, t0);
    __ Sd(a5, MemOperand(a4));
    __ Add64(a4, a4, Operand(kSystemPointerSize));

    __ li(a3, Operand(in[8]));
    __ Popcnt64(a5, a3, t0);
    __ Sd(a5, MemOperand(a4));
    __ Add64(a4, a4, Operand(kSystemPointerSize));
  };
  auto f = AssembleCode<FV>(isolate, fn);

  (void)f.Call(reinterpret_cast<int64_t>(result), 0, 0, 0, 0);
  // Check results.
  for (int i = 0; i < 9; i++) {
    CHECK(out[i] == result[i]);
  }
}

TEST_F(MacroAssemblerTest, Popcnt) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  uint64_t in[8];
  uint64_t out[8];
  uint64_t result[8];
  uint64_t val = 0xffffffff;
  uint64_t cnt = 32;

  for (int i = 0; i < 6; i++) {
    in[i] = val;
    out[i] = cnt;
    cnt >>= 1;
    val >>= cnt;
  }

  in[6] = 0xaf10000b;
  out[6] = 10;
  in[7] = 0xe03f3000;
  out[7] = 11;

  auto fn = [&in](MacroAssembler& masm) {
    __ mv(a4, a0);
    for (int i = 0; i < 6; i++) {
      // Load constant.
      __ li(a3, Operand(in[i]));
      __ Popcnt32(a5, a3, t0);
      __ Sd(a5, MemOperand(a4));
      __ Add64(a4, a4, Operand(kSystemPointerSize));
    }

    __ li(a3, Operand(in[6]));
    __ Popcnt64(a5, a3, t0);
    __ Sd(a5, MemOperand(a4));
    __ Add64(a4, a4, Operand(kSystemPointerSize));

    __ li(a3, Operand(in[7]));
    __ Popcnt64(a5, a3, t0);
    __ Sd(a5, MemOperand(a4));
    __ Add64(a4, a4, Operand(kSystemPointerSize));
  };
  auto f = AssembleCode<FV>(isolate, fn);

  (void)f.Call(reinterpret_cast<int64_t>(result), 0, 0, 0, 0);
  // Check results.
  for (int i = 0; i < 8; i++) {
    CHECK(out[i] == result[i]);
  }
}

TEST_F(MacroAssemblerTest, Move) {
  union {
    double dval;
    int32_t ival[2];
  } t;

  {
    auto fn = [](MacroAssembler& masm) { __ ExtractHighWordFromF64(a0, fa0); };
    t.ival[0] = 256;
    t.ival[1] = -123;
    CHECK_EQ(static_cast<int64_t>(t.ival[1]),
             GenAndRunTest<int64_t>(t.dval, fn));
    t.ival[0] = 645;
    t.ival[1] = 127;
    CHECK_EQ(static_cast<int64_t>(t.ival[1]),
             GenAndRunTest<int64_t>(t.dval, fn));
  }

  {
    auto fn = [](MacroAssembler& masm) { __ ExtractLowWordFromF64(a0, fa0); };
    t.ival[0] = 256;
    t.ival[1] = -123;
    CHECK_EQ(static_cast<int64_t>(t.ival[0]),
             GenAndRunTest<int64_t>(t.dval, fn));
    t.ival[0] = -645;
    t.ival[1] = 127;
    CHECK_EQ(static_cast<int64_t>(t.ival[0]),
             GenAndRunTest<int64_t>(t.dval, fn));
  }
}

TEST_F(MacroAssemblerTest, DeoptExitSizeIsFixed) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);
  auto buffer = AllocateAssemblerBuffer();
  MacroAssembler masm(isolate, v8::internal::CodeObjectRequired{true},
                      buffer->CreateView());
  static_assert(static_cast<int>(kFirstDeoptimizeKind) == 0);
  for (int i = 0; i < kDeoptimizeKindCount; i++) {
    DeoptimizeKind kind = static_cast<DeoptimizeKind>(i);
    Label before_exit;
    Builtin target = Deoptimizer::GetDeoptimizationEntry(kind);
    // Mirroring logic in code-generator.cc.
    if (kind == DeoptimizeKind::kLazy) {
      // CFI emits an extra instruction here.
      masm.BindExceptionHandler(&before_exit);
    } else {
      masm.bind(&before_exit);
    }
    masm.CallForDeoptimization(target, 42, &before_exit, kind, &before_exit,
                               &before_exit);
    CHECK_EQ(masm.SizeOfCodeGeneratedSince(&before_exit),
             kind == DeoptimizeKind::kLazy ? Deoptimizer::kLazyDeoptExitSize
                                           : Deoptimizer::kEagerDeoptExitSize);
  }
}

TEST_F(MacroAssemblerTest, AddWithImm) {
#define Test(Op, Input, Expected)                                       \
  {                                                                     \
    auto fn = [](MacroAssembler& masm) { __ Op(a0, zero_reg, Input); }; \
    CHECK_EQ(static_cast<int64_t>(Expected), GenAndRunTest(fn));        \
  }

  Test(Add64, 4095, 4095);
  Test(Add32, 4095, 4095);
  Test(Sub64, 4095, -4095);
  Test(Sub32, 4095, -4095);
#undef Test
}

// =============================================================================
// FLI (Floating-Point Load Immediate) Tests - Zfa Extension
// =============================================================================

// Test data from RISC-V Zfa specification Table 1:
// Immediate values loaded by the FLI.S instruction
struct FLISCASE {
  uint8_t imm5;
  float expected_float;
  uint32_t expected_bits;  // IEEE 754 bit representation
  const char* description;
};

struct FLIDCASE {
  uint8_t imm5;
  double expected_float;
  uint64_t expected_bits;  // IEEE 754 bit representation
  const char* description;
};

// All 32 FLI.S constants from the Zfa specification
static const FLISCASE kFLISTestCases[] = {
    {0, -1.0f, 0xBF800000, "-1.0"},
    {1, 1.17549435082228750796873653722e-38f, 0x00800000,
     "minimum positive normal"},
    {2, 1.52587890625e-5f, 0x37800000, "1.0 * 2^-16"},
    {3, 3.0517578125e-05f, 0x38000000, "1.0 * 2^-15"},
    {4, 3.90625e-03f, 0x3B800000, "1.0 * 2^-8"},
    {5, 7.8125e-03f, 0x3C000000, "1.0 * 2^-7"},
    {6, 0.0625f, 0x3D800000, "0.0625 (2^-4)"},
    {7, 0.125f, 0x3E000000, "0.125 (2^-3)"},
    {8, 0.25f, 0x3E800000, "0.25"},
    {9, 0.3125f, 0x3EA00000, "0.3125"},
    {10, 0.375f, 0x3EC00000, "0.375"},
    {11, 0.4375f, 0x3EE00000, "0.4375"},
    {12, 0.5f, 0x3F000000, "0.5"},
    {13, 0.625f, 0x3F200000, "0.625"},
    {14, 0.75f, 0x3F400000, "0.75"},
    {15, 0.875f, 0x3F600000, "0.875"},
    {16, 1.0f, 0x3F800000, "1.0"},
    {17, 1.25f, 0x3FA00000, "1.25"},
    {18, 1.5f, 0x3FC00000, "1.5"},
    {19, 1.75f, 0x3FE00000, "1.75"},
    {20, 2.0f, 0x40000000, "2.0"},
    {21, 2.5f, 0x40200000, "2.5"},
    {22, 3.0f, 0x40400000, "3.0"},
    {23, 4.0f, 0x40800000, "4.0"},
    {24, 8.0f, 0x41000000, "8.0"},
    {25, 16.0f, 0x41800000, "16.0"},
    {26, 128.0f, 0x43000000, "128 (2^7)"},
    {27, 256.0f, 0x43800000, "256 (2^8)"},
    {28, 32768.0f, 0x47000000, "2^15"},
    {29, 65536.0f, 0x47800000, "2^16"},
    {30, std::numeric_limits<float>::infinity(), 0x7F800000, "+inf"},
    {31, std::numeric_limits<float>::quiet_NaN(), 0x7FC00000, "Canonical NaN"},
};

// All 32 FLI.D constants from the Zfa specification
static const FLIDCASE kFLIDTestCases[] = {
    {0, -1.0, 0xBFF0000000000000, "-1.0"},
    {1, 2.2250738585072014e-308, 0x0010000000000000, "minimum positive normal"},
    {2, 1.52587890625e-5, 0x3EF0000000000000, "1.0 * 2^-16"},
    {3, 3.0517578125e-05, 0x3F00000000000000, "1.0 * 2^-15"},
    {4, 3.90625e-03, 0x3F70000000000000, "1.0 * 2^-8"},
    {5, 7.8125e-03, 0x3F80000000000000, "1.0 * 2^-7"},
    {6, 0.0625, 0x3FB0000000000000, "0.0625 (2^-4)"},
    {7, 0.125, 0x3FC0000000000000, "0.125 (2^-3)"},
    {8, 0.25, 0x3FD0000000000000, "0.25"},
    {9, 0.3125, 0x3FD4000000000000, "0.3125"},
    {10, 0.375, 0x3FD8000000000000, "0.375"},
    {11, 0.4375, 0x3FDC000000000000, "0.4375"},
    {12, 0.5, 0x3FE0000000000000, "0.5"},
    {13, 0.625, 0x3FE4000000000000, "0.625"},
    {14, 0.75, 0x3FE8000000000000, "0.75"},
    {15, 0.875, 0x3FEC000000000000, "0.875"},
    {16, 1.0, 0x3FF0000000000000, "1.0"},
    {17, 1.25, 0x3FF4000000000000, "1.25"},
    {18, 1.5, 0x3FF8000000000000, "1.5"},
    {19, 1.75, 0x3FFC000000000000, "1.75"},
    {20, 2.0, 0x4000000000000000, "2.0"},
    {21, 2.5, 0x4004000000000000, "2.5"},
    {22, 3.0, 0x4008000000000000, "3.0"},
    {23, 4.0, 0x4010000000000000, "4.0"},
    {24, 8.0, 0x4020000000000000, "8.0"},
    {25, 16.0, 0x4030000000000000, "16.0"},
    {26, 128.0, 0x4060000000000000, "128 (2^7)"},
    {27, 256.0, 0x4070000000000000, "256 (2^8)"},
    {28, 32768.0, 0x40E0000000000000, "2^15"},
    {29, 65536.0, 0x40F0000000000000, "2^16"},
    {30, std::numeric_limits<double>::infinity(), 0x7FF0000000000000, "+inf"},
    {31, std::numeric_limits<double>::quiet_NaN(), 0x7FF8000000000000,
     "Canonical NaN"},
};

TEST_F(MacroAssemblerTest, GetFLISValue_AllConstants) {
  // Test all 32 FLI.S constants match the specification
  for (const auto& tc : kFLISTestCases) {
    float result = GetFLISValue(tc.imm5);
    uint32_t result_bits = base::bit_cast<uint32_t>(result);
    CHECK_EQ(tc.expected_bits, result_bits);
  }
}

TEST_F(MacroAssemblerTest, GetImm5ForFLIS_AllConstants) {
  // Test that GetImm5ForFLIS returns the correct imm5 for all encodable values
  for (const auto& tc : kFLISTestCases) {
    float value = base::bit_cast<float>(tc.expected_bits);
    int result = GetImm5ForFLIS(value);
    CHECK_EQ(static_cast<int>(tc.imm5), result);
  }
}

TEST_F(MacroAssemblerTest, GetImm5ForFLIS_NonEncodableValues) {
  // Test that non-encodable values return -1

  // Zero cannot be encoded
  CHECK_EQ(-1, GetImm5ForFLIS(0.0f));
  CHECK_EQ(-1, GetImm5ForFLIS(-0.0f));

  // Negative infinity cannot be encoded (only +inf)
  CHECK_EQ(-1, GetImm5ForFLIS(-std::numeric_limits<float>::infinity()));

  // Non-canonical NaN cannot be encoded
  float non_canonical_nan = base::bit_cast<float>(0x7FC00001U);
  CHECK(std::isnan(non_canonical_nan));
  CHECK_EQ(-1, GetImm5ForFLIS(non_canonical_nan));

  // Signaling NaN cannot be encoded
  float signaling_nan = base::bit_cast<float>(0x7F800001U);
  CHECK(std::isnan(signaling_nan));
  CHECK_EQ(-1, GetImm5ForFLIS(signaling_nan));

  // Values not in the FLI constant table
  CHECK_EQ(-1, GetImm5ForFLIS(1.1f));
  CHECK_EQ(-1, GetImm5ForFLIS(2.71828f));
  CHECK_EQ(-1, GetImm5ForFLIS(3.14159f));
  CHECK_EQ(-1, GetImm5ForFLIS(-0.5f));  // Only -1.0 is encodable as negative
  CHECK_EQ(-1, GetImm5ForFLIS(-2.0f));  // Only -1.0 is encodable as negative
  CHECK_EQ(-1, GetImm5ForFLIS(0.123f));
  CHECK_EQ(-1, GetImm5ForFLIS(100.0f));

  // Denormal numbers cannot be encoded (except min positive normal)
  float denormal = base::bit_cast<float>(0x007FFFFFU);  // Largest denormal
  CHECK_EQ(-1, GetImm5ForFLIS(denormal));
}

TEST_F(MacroAssemblerTest, GetFLIDValue_AllConstants) {
  // Test all 32 FLI.D constants - they should be the same values as FLI.S
  // but represented as double precision
  for (const auto& tc : kFLIDTestCases) {
    double result = GetFLIDValue(tc.imm5);
    uint64_t result_bits = base::bit_cast<uint64_t>(result);
    CHECK_WITH_MSG(tc.expected_bits == result_bits, tc.description);
  }
}

TEST_F(MacroAssemblerTest, GetImm5ForFLID_AllConstants) {
  // Test that GetImm5ForFLID returns the correct imm5 for all encodable doubles
  for (const auto& tc : kFLIDTestCases) {
    double value = base::bit_cast<double>(tc.expected_bits);
    int result = GetImm5ForFLID(value);
    CHECK_WITH_MSG(static_cast<int>(tc.imm5) == result, tc.description);
  }
}

TEST_F(MacroAssemblerTest, GetImm5ForFLID_NonEncodableValues) {
  // Test that non-encodable double values return -1

  // Values that cannot be exactly represented in float (precision loss)
  CHECK_EQ(-1, GetImm5ForFLID(1.1));  // 1.1 cannot be exactly represented
  CHECK_EQ(-1, GetImm5ForFLID(3.141592653589793));

  // Zero cannot be encoded
  CHECK_EQ(-1, GetImm5ForFLID(0.0));
  CHECK_EQ(-1, GetImm5ForFLID(-0.0));

  // Negative infinity cannot be encoded
  CHECK_EQ(-1, GetImm5ForFLID(-std::numeric_limits<double>::infinity()));

  // Non-canonical NaN cannot be encoded
  double non_canonical_nan = base::bit_cast<double>(0x7FF8000000000001ULL);
  CHECK(std::isnan(non_canonical_nan));
  CHECK_EQ(-1, GetImm5ForFLID(non_canonical_nan));

  // FLT_MIN (2^-126) is encodable by FLI.S (imm5=1) but NOT by FLI.D.
  // FLI.D imm5=1 is DBL_MIN (2^-1022), which is a different value.
  CHECK_EQ(-1, GetImm5ForFLID(std::pow(2.0, -126)));
  // Also verify that DBL_MIN IS encodable (should return imm5=1)
  CHECK_EQ(1, GetImm5ForFLID(std::pow(2.0, -1022)));
}

TEST_F(MacroAssemblerTest, FLI_RoundTrip) {
  // Test that GetImm5ForFLIS(GetFLISValue(imm5)) returns imm5 for all constants
  for (const auto& tc : kFLISTestCases) {
    float value = GetFLISValue(tc.imm5);
    int recovered_imm5 = GetImm5ForFLIS(value);

    CHECK_EQ(static_cast<int>(tc.imm5), recovered_imm5);
  }

  // Same for double precision
  for (const auto& tc : kFLISTestCases) {
    double value = GetFLIDValue(tc.imm5);
    int recovered_imm5 = GetImm5ForFLID(value);

    CHECK_EQ(static_cast<int>(tc.imm5), recovered_imm5);
  }
}

TEST_F(MacroAssemblerTest, LoadFPRImmediate_Float_UsesFLI) {
  if (!CpuFeatures::IsSupported(ZFA)) return;

  for (const auto& tc : kFLISTestCases) {
    auto fn = [&tc](MacroAssembler& masm) {
      Label start;
      masm.bind(&start);
      masm.LoadFPRImmediate(fa0, tc.expected_float);
      int count = masm.InstructionsGeneratedSince(&start);
      CHECK_EQ(1, count);
      masm.fmv_x_w(a0, fa0);
    };
    int64_t res = GenAndRunTest(fn);
    uint32_t result_bits = static_cast<uint32_t>(res);
    CHECK_EQ(tc.expected_bits, result_bits);
  }
}

TEST_F(MacroAssemblerTest, LoadFPRImmediate_Double_UsesFLI) {
  if (!CpuFeatures::IsSupported(ZFA)) return;

  for (const auto& tc : kFLIDTestCases) {
    auto fn = [&tc](MacroAssembler& masm) {
      Label start;
      masm.bind(&start);
      masm.LoadFPRImmediate(fa0, tc.expected_float);
      int count = masm.InstructionsGeneratedSince(&start);
      CHECK_EQ(1, count);
      masm.fmv_x_d(a0, fa0);
    };
    int64_t res = GenAndRunTest(fn);
    uint64_t result_bits = base::bit_cast<uint64_t>(res);
    CHECK_EQ(tc.expected_bits, result_bits);
  }
}

TEST_F(MacroAssemblerTest, LoadFPRImmediate_Float_NonEncodable_Fallback) {
  uint32_t cases[] = {
      0x00000000,  // 0.0
      0x80000000,  // -0.0
      0x3F8CCCCD,  // 1.1
      0x40490FDB,  // pi
  };
  for (auto bits : cases) {
    auto fn = [bits](MacroAssembler& masm) {
      masm.LoadFPRImmediate(fa0, bits);
      masm.fmv_x_w(a0, fa0);
    };
    int64_t res = GenAndRunTest(fn);
    CHECK_EQ(bits, static_cast<uint32_t>(res));
  }
}

TEST_F(MacroAssemblerTest, LoadFPRImmediate_Double_NonEncodable_Fallback) {
  uint64_t cases[] = {
      0x0000000000000000ULL,  // 0.0
      0x8000000000000000ULL,  // -0.0
      0x3FF199999999999AULL,  // 1.1
      0x400921FB54442D18ULL,  // pi
  };
  for (auto bits : cases) {
    auto fn = [bits](MacroAssembler& masm) {
      masm.LoadFPRImmediate(fa0, bits);
      masm.fmv_x_d(a0, fa0);
    };
    int64_t res = GenAndRunTest(fn);
    CHECK_EQ(bits, base::bit_cast<uint64_t>(res));
  }
}

TEST_F(MacroAssemblerTest, HeapNumberRequestNotDeduplicatedWithEmbeddedObject) {
  Isolate* isolate = i_isolate();
  HandleScope handles(isolate);

  // A heap number request carries the raw bits of the double it materializes.
  // Those bits must not be mistaken for the location of an object's handle,
  // because constant-pool entries are deduplicated by handle location. Use the
  // location of a real handle as the double's bit pattern so that a buggy
  // implementation deterministically merges both constants into one entry.
  Handle<HeapObject> object = isolate->factory()->NewFixedArray(1);
  int smi_value;
  double value =
      base::bit_cast<double>(static_cast<uint64_t>(object.address()));
  CHECK(!DoubleToSmiInteger(value, &smi_value));

  auto fn = [&](MacroAssembler& masm) {
    __ li(a0, Operand(object, RelocInfo::FULL_EMBEDDED_OBJECT));
    __ li(a1, Operand::EmbeddedNumber(value));
  };
  int64_t result = GenAndRunTest(fn);

  // Loading the embedded object must still yield `object`; if the heap number
  // request was deduplicated with it, the request would overwrite the shared
  // constant-pool slot and this would be the heap number instead.
  CHECK_EQ(object->ptr(), static_cast<Address>(result));
}

#undef __

}  // namespace internal
}  // namespace v8
