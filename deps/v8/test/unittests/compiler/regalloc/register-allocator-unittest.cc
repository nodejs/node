// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/assembler-inl.h"
#include "src/compiler/pipeline.h"
#include "src/compiler/turboshaft/pipelines.h"
#include "test/unittests/compiler/backend/instruction-sequence-unittest.h"

namespace v8 {
namespace internal {
namespace compiler {

namespace {

// We can't just use the size of the moves collection, because of
// redundant moves which need to be discounted.
int GetMoveCount(const ParallelMove& moves) {
  int move_count = 0;
  for (auto move : moves) {
    if (move->IsEliminated() || move->IsRedundant()) continue;
    ++move_count;
  }
  return move_count;
}

bool AreOperandsOfSameType(
    const AllocatedOperand& op,
    const InstructionSequenceTest::TestOperand& test_op) {
  bool test_op_is_reg =
      (test_op.type_ ==
           InstructionSequenceTest::TestOperandType::kFixedRegister ||
       test_op.type_ == InstructionSequenceTest::TestOperandType::kRegister);

  return (op.IsRegister() && test_op_is_reg) ||
         (op.IsStackSlot() && !test_op_is_reg);
}

bool AllocatedOperandMatches(
    const AllocatedOperand& op,
    const InstructionSequenceTest::TestOperand& test_op) {
  return AreOperandsOfSameType(op, test_op) &&
         ((op.IsRegister() ? op.GetRegister().code() : op.index()) ==
              test_op.value_ ||
          test_op.value_ == InstructionSequenceTest::kNoValue);
}

int GetParallelMoveCount(int instr_index, Instruction::GapPosition gap_pos,
                         const InstructionSequence* sequence) {
  const ParallelMove* moves =
      sequence->InstructionAt(instr_index)->GetParallelMove(gap_pos);
  if (moves == nullptr) return 0;
  return GetMoveCount(*moves);
}

bool IsParallelMovePresent(int instr_index, Instruction::GapPosition gap_pos,
                           const InstructionSequence* sequence,
                           const InstructionSequenceTest::TestOperand& src,
                           const InstructionSequenceTest::TestOperand& dest) {
  const ParallelMove* moves =
      sequence->InstructionAt(instr_index)->GetParallelMove(gap_pos);
  EXPECT_NE(nullptr, moves);

  bool found_match = false;
  for (auto move : *moves) {
    if (move->IsEliminated() || move->IsRedundant()) continue;
    if (AllocatedOperandMatches(AllocatedOperand::cast(move->source()), src) &&
        AllocatedOperandMatches(AllocatedOperand::cast(move->destination()),
                                dest)) {
      found_match = true;
      break;
    }
  }
  return found_match;
}


class RegisterAllocatorTest : public InstructionSequenceTest {
 public:
  void Allocate() {
    WireBlocks();

    InstructionSequence* sequence = this->sequence();

    OptimizedCompilationInfo info("testing", sequence->zone(),
                                  CodeKind::FOR_TESTING);
    ZoneStats zone_stats(sequence->isolate()->allocator());
    turboshaft::PipelineData data(
        &zone_stats, turboshaft::TurboshaftPipelineKind::kCSA, nullptr, &info,
        AssemblerOptions(sequence->isolate()));
    data.InitializeCodegenComponent(nullptr);
    data.InitializeFrameData(nullptr);
    data.InitializeInstructionComponentWithSequence(sequence);

    if (info.trace_turbo_json()) {
      TurboJsonFile json_of(&info, std::ios_base::trunc);
      json_of << "{\"function\":\"" << info.GetDebugName().get()
              << "\", \"source\":\"\",\n\"phases\":[";
    }

    turboshaft::Pipeline pipeline(&data, turboshaft::kNoLinkage);
    CHECK(pipeline.AllocateRegisters(config(), true));
  }
};

TEST_F(RegisterAllocatorTest, CanAllocateThreeRegisters) {
  // return p0 + p1;
  StartBlock();
  auto a_reg = Parameter();
  auto b_reg = Parameter();
  auto c_reg = EmitOI(Reg(1), Reg(a_reg, 1), Reg(b_reg, 0));
  Return(c_reg);
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, CombineFPAliasingSimd128InactiveDouble) {
  if (kFPAliasing != AliasingKind::kCombine) return;
  // Four double registers give two Simd128 registers under combine aliasing;
  // the second Simd128 register aliases the two upper double registers.
  SetNumRegs(4, 4);

  StartBlock();
  // Occupy the first Simd128 register for the whole block.
  auto blocker = Define(FPReg(0, kSimd128));
  // The Simd128 value below has to share resources with the fixed double
  // definition that follows, since that double aliases the only remaining
  // Simd128 register.
  auto simd = EmitOI(FPReg(kNoValue, kSimd128));
  EmitOI(FPReg(2, kFloat64));
  Instruction* use = EmitI(Reg(simd));
  EmitI(Reg(blocker, 0));
  EndBlock(Last());

  Allocate();

  AllocatedOperand d2(LocationOperand::REGISTER, kFloat64, 2);
  EXPECT_TRUE(use->InputAt(0)->IsAnyLocationOperand());
  EXPECT_FALSE(use->InputAt(0)->InterferesWith(d2));
}

TEST_F(RegisterAllocatorTest, CombineFPAliasingActiveSpillableUsesMinPos) {
  if (kFPAliasing != AliasingKind::kCombine) return;
  // Two double registers give four float32 registers (s0..s3) under combine
  // aliasing: d0 aliases s0 and s1, and d1 aliases s2 and s3.
  SetNumRegs(2, 2);

  StartBlock();
  // Active spillable float32 ranges aliasing d0: s0 (visited first in
  // active_live_ranges()) is used soon, and s1 (visited second) much later.
  auto s0 = EmitOI(FPReg(0, kFloat32));
  auto s1 = EmitOI(FPReg(1, kFloat32));
  // Active spillable double value in d1, used after s0 but before s1.
  auto d1 = EmitOI(FPReg(1, kFloat64));

  // All FP registers are occupied when allocating `val` (kFloat64).
  // AllocateBlockedReg evicts the register whose next beneficial use is
  // furthest away. Because d0's earliest use (s0) is before d1's, it should
  // evict d1 rather than letting s1's later use overwrite s0's.
  auto val = EmitOI(FPReg(kNoValue, kFloat64));
  Instruction* use_val = EmitI(Reg(val));
  EmitI(Reg(s0));
  EmitI(Reg(d1));
  EmitI(Reg(s1));
  EndBlock(Last());

  Allocate();

  AllocatedOperand expected_d1(LocationOperand::REGISTER, kFloat64, 1);
  EXPECT_EQ(expected_d1, *use_val->InputAt(0));
}

TEST_F(RegisterAllocatorTest, CanAllocateFPRegisters) {
  StartBlock();
  TestOperand inputs[] = {
      Reg(FPParameter(kFloat64)), Reg(FPParameter(kFloat64)),
      Reg(FPParameter(kFloat32)), Reg(FPParameter(kFloat32)),
      Reg(FPParameter(kSimd128)), Reg(FPParameter(kSimd128))};
  VReg out1 = EmitOI(FPReg(1, kFloat64), arraysize(inputs), inputs);
  Return(out1);
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, SimpleLoop) {
  // i = K;
  // while(true) { i++ }
  StartBlock();
  auto i_reg = DefineConstant();
  // Add a branch around the loop to ensure the end-block
  // is connected.
  EndBlock(Branch(Reg(DefineConstant()), 3, 1));

  StartBlock();
  EndBlock();

  {
    StartLoop(1);

    StartBlock();
    auto phi = Phi(i_reg, 2);
    auto ipp = EmitOI(Same(), Reg(phi), Use(DefineConstant()));
    SetInput(phi, 1, ipp);
    EndBlock(Jump(0));

    EndLoop();
  }

  StartBlock();
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, SimpleBranch) {
  // return i ? K1 : K2
  StartBlock();
  auto i = DefineConstant();
  EndBlock(Branch(Reg(i), 1, 2));

  StartBlock();
  Return(DefineConstant());
  EndBlock(Last());

  StartBlock();
  Return(DefineConstant());
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, SimpleDiamond) {
  // return p0 ? p0 : p0
  StartBlock();
  auto param = Parameter();
  EndBlock(Branch(Reg(param), 1, 2));

  StartBlock();
  EndBlock(Jump(2));

  StartBlock();
  EndBlock(Jump(1));

  StartBlock();
  Return(param);
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, SimpleDiamondPhi) {
  // return i ? K1 : K2
  StartBlock();
  EndBlock(Branch(Reg(DefineConstant()), 1, 2));

  StartBlock();
  auto t_val = DefineConstant();
  EndBlock(Jump(2));

  StartBlock();
  auto f_val = DefineConstant();
  EndBlock(Jump(1));

  StartBlock();
  Return(Reg(Phi(t_val, f_val)));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, DiamondManyPhis) {
  constexpr int kPhis = Register::kNumRegisters * 2;

  StartBlock();
  EndBlock(Branch(Reg(DefineConstant()), 1, 2));

  StartBlock();
  VReg t_vals[kPhis];
  for (int i = 0; i < kPhis; ++i) {
    t_vals[i] = DefineConstant();
  }
  EndBlock(Jump(2));

  StartBlock();
  VReg f_vals[kPhis];
  for (int i = 0; i < kPhis; ++i) {
    f_vals[i] = DefineConstant();
  }
  EndBlock(Jump(1));

  StartBlock();
  TestOperand merged[kPhis];
  for (int i = 0; i < kPhis; ++i) {
    merged[i] = Use(Phi(t_vals[i], f_vals[i]));
  }
  Return(EmitCall(Slot(-1), kPhis, merged));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, DoubleDiamondManyRedundantPhis) {
  constexpr int kPhis = Register::kNumRegisters * 2;

  // First diamond.
  StartBlock();
  VReg vals[kPhis];
  for (int i = 0; i < kPhis; ++i) {
    vals[i] = Parameter(Slot(-1 - i));
  }
  EndBlock(Branch(Reg(DefineConstant()), 1, 2));

  StartBlock();
  EndBlock(Jump(2));

  StartBlock();
  EndBlock(Jump(1));

  // Second diamond.
  StartBlock();
  EndBlock(Branch(Reg(DefineConstant()), 1, 2));

  StartBlock();
  EndBlock(Jump(2));

  StartBlock();
  EndBlock(Jump(1));

  StartBlock();
  TestOperand merged[kPhis];
  for (int i = 0; i < kPhis; ++i) {
    merged[i] = Use(Phi(vals[i], vals[i]));
  }
  Return(EmitCall(Reg(0), kPhis, merged));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, RegressionPhisNeedTooManyRegisters) {
  const size_t kNumRegs = 3;
  const size_t kParams = kNumRegs + 1;
  // Override number of registers.
  SetNumRegs(kNumRegs, kNumRegs);

  StartBlock();
  auto constant = DefineConstant();
  VReg parameters[kParams];
  for (size_t i = 0; i < arraysize(parameters); ++i) {
    parameters[i] = DefineConstant();
  }
  EndBlock();

  PhiInstruction* phis[kParams];
  {
    StartLoop(2);

    // Loop header.
    StartBlock();

    for (size_t i = 0; i < arraysize(parameters); ++i) {
      phis[i] = Phi(parameters[i], 2);
    }

    // Perform some computations.
    // something like phi[i] += const
    for (size_t i = 0; i < arraysize(parameters); ++i) {
      auto result = EmitOI(Same(), Reg(phis[i]), Use(constant));
      SetInput(phis[i], 1, result);
    }

    EndBlock(Branch(Reg(DefineConstant()), 1, 2));

    // Jump back to loop header.
    StartBlock();
    EndBlock(Jump(-1));

    EndLoop();
  }

  StartBlock();
  Return(DefineConstant());
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, SpillPhi) {
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  auto left = Define(Reg(0));
  EndBlock(Jump(2));

  StartBlock();
  auto right = Define(Reg(0));
  EndBlock();

  StartBlock();
  auto phi = Phi(left, right);
  EmitCall(Slot(-1));
  Return(Reg(phi));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, MoveLotsOfConstants) {
  StartBlock();
  VReg constants[Register::kNumRegisters];
  for (size_t i = 0; i < arraysize(constants); ++i) {
    constants[i] = DefineConstant();
  }
  TestOperand call_ops[Register::kNumRegisters * 2];
  for (int i = 0; i < Register::kNumRegisters; ++i) {
    call_ops[i] = Reg(constants[i], i);
  }
  for (int i = 0; i < Register::kNumRegisters; ++i) {
    call_ops[i + Register::kNumRegisters] = Slot(constants[i], i);
  }
  EmitCall(Slot(-1), arraysize(call_ops), call_ops);
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, SplitBeforeInstruction) {
  const int kNumRegs = 6;
  SetNumRegs(kNumRegs, kNumRegs);

  StartBlock();

  // Stack parameters/spilled values.
  auto p_0 = Define(Slot(-1));
  auto p_1 = Define(Slot(-2));

  // Fill registers.
  VReg values[kNumRegs];
  for (size_t i = 0; i < arraysize(values); ++i) {
    values[i] = Define(Reg(static_cast<int>(i)));
  }

  // values[0] will be split in the second half of this instruction.
  // Models Intel mod instructions.
  EmitOI(Reg(0), Reg(p_0, 1), UniqueReg(p_1));
  EmitI(Reg(values[0], 0));
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, SplitBeforeInstruction2) {
  const int kNumRegs = 6;
  SetNumRegs(kNumRegs, kNumRegs);

  StartBlock();

  // Stack parameters/spilled values.
  auto p_0 = Define(Slot(-1));
  auto p_1 = Define(Slot(-2));

  // Fill registers.
  VReg values[kNumRegs];
  for (size_t i = 0; i < arraysize(values); ++i) {
    values[i] = Define(Reg(static_cast<int>(i)));
  }

  // values[0] and [1] will be split in the second half of this instruction.
  EmitOOI(Reg(0), Reg(1), Reg(p_0, 0), Reg(p_1, 1));
  EmitI(Reg(values[0]), Reg(values[1]));
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, NestedDiamondPhiMerge) {
  // Outer diamond.
  StartBlock();
  EndBlock(Branch(Imm(), 1, 5));

  // Diamond 1
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  auto ll = Define(Reg());
  EndBlock(Jump(2));

  StartBlock();
  auto lr = Define(Reg());
  EndBlock();

  StartBlock();
  auto l_phi = Phi(ll, lr);
  EndBlock(Jump(5));

  // Diamond 2
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  auto rl = Define(Reg());
  EndBlock(Jump(2));

  StartBlock();
  auto rr = Define(Reg());
  EndBlock();

  StartBlock();
  auto r_phi = Phi(rl, rr);
  EndBlock();

  // Outer diamond merge.
  StartBlock();
  auto phi = Phi(l_phi, r_phi);
  Return(Reg(phi));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, NestedDiamondPhiMergeDifferent) {
  // Outer diamond.
  StartBlock();
  EndBlock(Branch(Imm(), 1, 5));

  // Diamond 1
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  auto ll = Define(Reg(0));
  EndBlock(Jump(2));

  StartBlock();
  auto lr = Define(Reg(1));
  EndBlock();

  StartBlock();
  auto l_phi = Phi(ll, lr);
  EndBlock(Jump(5));

  // Diamond 2
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  auto rl = Define(Reg(2));
  EndBlock(Jump(2));

  StartBlock();
  auto rr = Define(Reg(3));
  EndBlock();

  StartBlock();
  auto r_phi = Phi(rl, rr);
  EndBlock();

  // Outer diamond merge.
  StartBlock();
  auto phi = Phi(l_phi, r_phi);
  Return(Reg(phi));
  EndBlock();

  Allocate();
}

TEST_F(RegisterAllocatorTest, RegressionSplitBeforeAndMove) {
  StartBlock();

  // Fill registers.
  VReg values[Register::kNumRegisters];
  for (size_t i = 0; i < arraysize(values); ++i) {
    if (i == 0 || i == 1) continue;  // Leave a hole for c_1 to take.
    values[i] = Define(Reg(static_cast<int>(i)));
  }

  auto c_0 = DefineConstant();
  auto c_1 = DefineConstant();

  EmitOI(Reg(1), Reg(c_0, 0), UniqueReg(c_1));

  // Use previous values to force c_1 to split before the previous instruction.
  for (size_t i = 0; i < arraysize(values); ++i) {
    if (i == 0 || i == 1) continue;
    EmitI(Reg(values[i], static_cast<int>(i)));
  }

  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, RegressionSpillTwice) {
  StartBlock();
  auto p_0 = Parameter(Reg(1));
  EmitCall(Slot(-2), Unique(p_0), Reg(p_0, 1));
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, RegressionLoadConstantBeforeSpill) {
  StartBlock();
  // Fill registers.
  VReg values[Register::kNumRegisters];
  for (size_t i = arraysize(values); i > 0; --i) {
    values[i - 1] = Define(Reg(static_cast<int>(i - 1)));
  }
  auto c = DefineConstant();
  auto to_spill = Define(Reg());
  EndBlock(Jump(1));

  {
    StartLoop(1);

    StartBlock();
    // Create a use for c in second half of prev block's last gap
    Phi(c);
    for (size_t i = arraysize(values); i > 0; --i) {
      Phi(values[i - 1]);
    }
    EndBlock(Jump(1));

    EndLoop();
  }

  StartBlock();
  // Force c to split within to_spill's definition.
  EmitI(Reg(c));
  EmitI(Reg(to_spill));
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, DiamondWithCallFirstBlock) {
  StartBlock();
  auto x = EmitOI(Reg(0));
  EndBlock(Branch(Reg(x), 1, 2));

  StartBlock();
  EmitCall(Slot(-1));
  auto occupy = EmitOI(Reg(0));
  EndBlock(Jump(2));

  StartBlock();
  EndBlock(FallThrough());

  StartBlock();
  Use(occupy);
  Return(Reg(x));
  EndBlock();
  Allocate();
}

TEST_F(RegisterAllocatorTest, DiamondWithCallSecondBlock) {
  StartBlock();
  auto x = EmitOI(Reg(0));
  EndBlock(Branch(Reg(x), 1, 2));

  StartBlock();
  EndBlock(Jump(2));

  StartBlock();
  EmitCall(Slot(-1));
  auto occupy = EmitOI(Reg(0));
  EndBlock(FallThrough());

  StartBlock();
  Use(occupy);
  Return(Reg(x));
  EndBlock();
  Allocate();
}

TEST_F(RegisterAllocatorTest, SingleDeferredBlockSpill) {
  StartBlock();  // B0
  auto var = EmitOI(Reg(0));
  EndBlock(Branch(Reg(var), 1, 2));

  StartBlock();  // B1
  EndBlock(Jump(2));

  StartBlock(true);  // B2
  EmitCall(Slot(-1), Slot(var));
  EndBlock();

  StartBlock();  // B3
  EmitNop();
  EndBlock();

  StartBlock();  // B4
  Return(Reg(var, 0));
  EndBlock();

  Allocate();

  const int var_def_index = 1;
  const int call_index = 3;

  // We should have no parallel moves at the "var_def_index" position.
  EXPECT_EQ(
      0, GetParallelMoveCount(var_def_index, Instruction::START, sequence()));

  // The spill should be performed at the position "call_index".
  EXPECT_TRUE(IsParallelMovePresent(call_index, Instruction::START, sequence(),
                                    Reg(0), Slot(0)));
}

TEST_F(RegisterAllocatorTest, ValidMultipleDeferredBlockSpills) {
  StartBlock();  // B0
  auto var1 = EmitOI(Reg(0));
  auto var2 = EmitOI(Reg(1));
  auto var3 = EmitOI(Reg(2));
  EndBlock(Branch(Reg(var1, 0), 1, 2));

  StartBlock(true);  // B1
  EmitCall(Slot(-2), Slot(var1));
  EndBlock(Jump(5));

  StartBlock();  // B2
  EmitNop();
  EndBlock();

  StartBlock();  // B3
  EmitNop();
  EndBlock(Branch(Reg(var2, 0), 1, 2));

  StartBlock(true);  // B4
  EmitCall(Slot(-1), Slot(var2));
  EndBlock(Jump(2));

  StartBlock();  // B5
  EmitNop();
  EndBlock();

  StartBlock();  // B6
  Return(Reg(var3, 2));
  EndBlock();

  const int def_of_v2 = 2;
  const int call_in_b1 = 4;
  const int call_in_b4 = 10;
  const int end_of_b1 = 5;
  const int end_of_b4 = 11;
  const int start_of_b6 = 14;

  Allocate();

  const int var3_reg = 2;
  const int var3_slot = 2;

  EXPECT_FALSE(IsParallelMovePresent(def_of_v2, Instruction::START, sequence(),
                                     Reg(var3_reg), Slot()));
  EXPECT_TRUE(IsParallelMovePresent(call_in_b1, Instruction::START, sequence(),
                                    Reg(var3_reg), Slot(var3_slot)));
  EXPECT_TRUE(IsParallelMovePresent(end_of_b1, Instruction::START, sequence(),
                                    Slot(var3_slot), Reg()));

  EXPECT_TRUE(IsParallelMovePresent(call_in_b4, Instruction::START, sequence(),
                                    Reg(var3_reg), Slot(var3_slot)));
  EXPECT_TRUE(IsParallelMovePresent(end_of_b4, Instruction::START, sequence(),
                                    Slot(var3_slot), Reg()));

  EXPECT_EQ(0,
            GetParallelMoveCount(start_of_b6, Instruction::START, sequence()));
}

namespace {

enum class ParameterType { kFixedSlot, kSlot, kRegister, kFixedRegister };

const ParameterType kParameterTypes[] = {
    ParameterType::kFixedSlot, ParameterType::kSlot, ParameterType::kRegister,
    ParameterType::kFixedRegister};

class SlotConstraintTest : public RegisterAllocatorTest,
                           public ::testing::WithParamInterface<
                               ::testing::tuple<ParameterType, int>> {
 public:
  static const int kMaxVariant = 5;

 protected:
  ParameterType parameter_type() const {
    return ::testing::get<0>(B::GetParam());
  }
  int variant() const { return ::testing::get<1>(B::GetParam()); }

 private:
  using B = ::testing::WithParamInterface<::testing::tuple<ParameterType, int>>;
};

}  // namespace

TEST_P(SlotConstraintTest, SlotConstraint) {
  StartBlock();
  VReg p_0;
  switch (parameter_type()) {
    case ParameterType::kFixedSlot:
      p_0 = Parameter(Slot(-1));
      break;
    case ParameterType::kSlot:
      p_0 = Parameter(Slot(-1));
      break;
    case ParameterType::kRegister:
      p_0 = Parameter(Reg());
      break;
    case ParameterType::kFixedRegister:
      p_0 = Parameter(Reg(1));
      break;
  }
  switch (variant()) {
    case 0:
      EmitI(Slot(p_0), Reg(p_0));
      break;
    case 1:
      EmitI(Slot(p_0));
      break;
    case 2:
      EmitI(Reg(p_0));
      EmitI(Slot(p_0));
      break;
    case 3:
      EmitI(Slot(p_0));
      EmitI(Reg(p_0));
      break;
    case 4:
      EmitI(Slot(p_0, -1), Slot(p_0), Reg(p_0), Reg(p_0, 1));
      break;
    default:
      UNREACHABLE();
  }
  EndBlock(Last());

  Allocate();
}

INSTANTIATE_TEST_SUITE_P(
    RegisterAllocatorTest, SlotConstraintTest,
    ::testing::Combine(::testing::ValuesIn(kParameterTypes),
                       ::testing::Range(0, SlotConstraintTest::kMaxVariant)));

TEST_F(RegisterAllocatorTest, AllocateBlockedRegDeferredClampBelowStart) {
  SetNumRegs(3, 1);

  // B0 (non-deferred): branch selector `c`, value `d` used at the deferred
  // jump, and phi inputs `w0..w2` creating register pressure.
  StartBlock();
  VReg c = Parameter(Reg());
  VReg d = Define(Reg());
  VReg w0 = Define(Reg());
  VReg w1 = Define(Reg());
  VReg w2 = Define(Reg());
  EndBlock(Branch(Reg(c), 1, 2));  // succs: B1 (deferred), B2

  // B1 (deferred): a call clobbers all registers, defs re-occupy all
  // registers, ending with a jump that uses `d` in a register. The next block
  // in RPO order (B2) is not deferred.
  StartBlock(true);
  EmitCall(Slot(-1));
  VReg z0 = Define(Reg());
  VReg z1 = Define(Reg());
  VReg z2 = Define(Reg());
  EndBlock(Jump(2, Reg(d)));  // succ: B3

  // B2 (non-deferred; predecessor B0).
  StartBlock();
  EmitNop();
  EndBlock(Jump(1));  // succ: B3

  // B3: merge with phis keeping `z0..z2` live out of B1, and a late use of `d`
  // so that its split child survives past the B2 block boundary.
  StartBlock();
  VReg p0 = Phi(z0, w0);
  VReg p1 = Phi(z1, w1);
  VReg p2 = Phi(z2, w2);
  EmitI(Use(d));
  EmitI(Use(p0), Use(p1), Use(p2));
  Return(p0);
  EndBlock(Last());

  Allocate();
}

#if V8_LOGGING_LEVEL == 0
constexpr const char* kOversubscribedDeathRegex = ".*";
#else
constexpr const char* kOversubscribedDeathRegex =
    "Register oversubscription: instruction requires more registers than "
    "available";
#endif

TEST_F(RegisterAllocatorTest, OversubscribedRegistersAtGapEnd) {
  SetNumRegs(2, 1);

  StartBlock();
  VReg c0 = DefineConstant();
  VReg c1 = DefineConstant();
  VReg c2 = DefineConstant();
  EmitCall(Slot(-1));
  EmitI(DeoptArg(c0), DeoptArg(c1), DeoptArg(c2));
  Return(Reg(c0));
  EndBlock(Last());

  ASSERT_DEATH_IF_SUPPORTED(Allocate(), kOversubscribedDeathRegex);
}

TEST_F(RegisterAllocatorTest, OversubscribedRegistersAtInstructionStart) {
  SetNumRegs(2, 1);

  StartBlock();
  VReg v0 = Define(Reg());
  VReg v1 = Define(Reg());
  VReg out = EmitOI(Reg(), UniqueReg(v0), UniqueReg(v1));
  Return(Reg(out));
  EndBlock(Last());

  ASSERT_DEATH_IF_SUPPORTED(Allocate(), kOversubscribedDeathRegex);
}

TEST_F(RegisterAllocatorTest, SpillTailWhenBlockedAtInstructionStart) {
  SetNumRegs(3, 3);

  StartBlock();  // B0
  auto v_range = EmitOI(Reg(0));
  auto v_act = EmitOI(Reg(1));
  auto v_curr = EmitOI(Reg(2));
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();  // B1
  EmitOOI(Reg(1), Reg(2), Reg(v_range), Reg(v_act), DeoptArg(v_act),
          Reg(v_curr));
  EmitI(Reg(v_curr), DeoptArg(v_act));
  EndBlock(Last());

  StartBlock();  // B2
  EmitI(Reg(v_range), Reg(v_curr));
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, DeferredFixedConflictSplitsAtPrevGap) {
  SetNumRegs(2, 1);

  StartBlock();  // B0
  auto v0 = EmitOI(Reg(0));
  auto v1 = EmitOI(Reg(1));
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock(true);  // B1 (deferred)
  EmitNop();
  EmitOI(Reg(1), Reg(v0), Reg(v1));
  EmitI(Reg(v1));
  EndBlock(Last());

  StartBlock();  // B2 (non-deferred)
  EmitI(Reg(v0, 0), Reg(v1, 1));
  Return(Imm());
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest,
       OversubscribedUsedAtEndBlockedAtInstructionStart) {
  SetNumRegs(2, 1);

  StartBlock();
  auto v0 = EmitOI(Reg(0));
  auto v1 = EmitOI(Reg(1));
  EmitOOI(Reg(0), Reg(1), Reg(v0), Reg(v1), UniqueReg(v1));
  EmitI(Reg(v1));
  EndBlock(Last());

  ASSERT_DEATH_IF_SUPPORTED(Allocate(), kOversubscribedDeathRegex);
}

TEST_F(RegisterAllocatorTest,
       PickRegisterTieBreakAvoidsImmediatelyBlockedHint) {
  SetNumRegs(2, 1);

  StartBlock();  // B0
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();  // B1
  auto v_a = EmitOI(Reg(1));
  EndBlock(Jump(2));  // succ: B3

  StartBlock();  // B2
  auto v_b = EmitOI(Reg(1));
  EndBlock(Jump(1));  // succ: B3

  StartBlock();  // B3
  auto v_curr = Phi(v_a, v_b);
  auto v_spill = EmitOI(Reg(0));
  // Fixed output Reg(1) splits v_curr at Gap::END with bundle hint r1,
  // while r1 is blocked at Instruction::START (4*k + 2) and r0 holds spillable
  // v_spill ending at 4*k + 3 (same instruction index). Tie-breaking must
  // override the r1 hint and spill v_spill in r0 instead of oversubscribing.
  EmitOI(Reg(1), UniqueReg(v_curr), DeoptArg(v_spill));
  Return(Imm());
  EndBlock(Last());

  Allocate();
}

TEST_F(RegisterAllocatorTest, EvictInactiveRangeWithRegisterUseInCurrentHole) {
  SetNumRegs(1, 1);

  StartBlock();  // B0 -> {B1, B3}: keep `a` and `b` spilled at B0 end.
  VReg b = Parameter(Slot(-1));
  VReg a = Parameter(Slot(-2));
  EndBlock(Branch(Imm(), 1, 3));

  StartBlock();  // B1 -> {B2, B4}: reload `b` into Reg(0) for B1/B3/B4.
  EndBlock(Branch(Reg(b), 1, 3));

  StartBlock();  // B2: `b` has a hole; `a` steals Reg(0) with a hole over B3.
  VReg d = Define(Reg());
  EmitI(Reg(a));
  Return(Slot(d));
  EndBlock(Last());

  StartBlock();  // B3 (pred B0, `b` spilled): register use inside `a`'s hole.
  Return(Reg(b));
  EndBlock(Last());

  StartBlock();  // B4 (pred B1): `a` and `b` intersect at B4_start.
  EmitI(Slot(a), Slot(b));
  EndBlock(Last());

  Allocate();
}

}  // namespace
}  // namespace compiler
}  // namespace internal
}  // namespace v8
