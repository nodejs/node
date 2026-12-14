// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/move-optimizer.h"

#include "src/compiler/backend/register-allocator-verifier.h"
#include "src/utils/ostreams.h"
#include "test/unittests/compiler/backend/instruction-sequence-unittest.h"

namespace v8 {
namespace internal {
namespace compiler {

class MoveOptimizerTest : public InstructionSequenceTest {
 public:
  // FP register indices which don't interfere under simple or complex aliasing.
  static const int kF64_1 = 0;
  static const int kF64_2 = 1;
  static const int kF32_1 = 4;
  static const int kF32_2 = 5;
  static const int kS128_1 = 2;
  static const int kS128_2 = 3;

  Instruction* LastInstruction() { return sequence()->instructions().back(); }

  // Unlike Const(), which encodes the virtual register only, this registers
  // an actual constant value for it, as required by paths that inspect the
  // value (such as the one-instruction-constant heuristic on arm64). Unlike
  // InstructionSequenceTest::DefineConstant(), it emits no instruction.
  TestOperand ConstWithValue(int32_t value) {
    int virtual_register = sequence()->NextVirtualRegister();
    sequence()->AddConstant(virtual_register, Constant(value));
    return Const(virtual_register);
  }

  void AddMove(Instruction* instr, TestOperand from, TestOperand to,
               Instruction::GapPosition pos = Instruction::START) {
    auto parallel_move = instr->GetOrCreateParallelMove(pos, zone());
    parallel_move->AddMove(ConvertMoveArg(from), ConvertMoveArg(to));
  }

  int NonRedundantSize(ParallelMove* moves) {
    int i = 0;
    for (auto move : *moves) {
      if (move->IsRedundant()) continue;
      i++;
    }
    return i;
  }

  bool Contains(ParallelMove* moves, TestOperand from_op, TestOperand to_op) {
    auto from = ConvertMoveArg(from_op);
    auto to = ConvertMoveArg(to_op);
    for (auto move : *moves) {
      if (move->IsRedundant()) continue;
      if (move->source().Equals(from) && move->destination().Equals(to)) {
        return true;
      }
    }
    return false;
  }

  // TODO(dcarney): add a verifier.
  void Optimize() {
    WireBlocks();
    if (v8_flags.trace_turbo) {
      StdoutStream{}
          << "----- Instruction sequence before move optimization -----\n"
          << *sequence();
    }
    MoveOptimizer move_optimizer(zone(), sequence());
    move_optimizer.Run();
    if (v8_flags.trace_turbo) {
      StdoutStream{}
          << "----- Instruction sequence after move optimization -----\n"
          << *sequence();
    }
  }

 private:
  bool DoesRegisterAllocation() const override { return false; }

  InstructionOperand ConvertMoveArg(TestOperand op) {
    CHECK_EQ(kNoValue, op.vreg_.value_);
    CHECK_NE(kNoValue, op.value_);
    switch (op.type_) {
      case kConstant:
        return ConstantOperand(op.value_);
      case kFixedSlot: {
        MachineRepresentation rep =
            op.rep_ == kNoRep ? MachineRepresentation::kWord32 : op.rep_;
        return AllocatedOperand(LocationOperand::STACK_SLOT, rep, op.value_);
      }
      case kFixedRegister: {
        MachineRepresentation rep =
            op.rep_ == kNoRep ? InstructionSequence::DefaultRepresentation()
                              : op.rep_;
        CHECK(0 <= op.value_ && op.value_ < GetNumRegs(rep));
        return AllocatedOperand(LocationOperand::REGISTER, rep, op.value_);
      }
      default:
        break;
    }
    UNREACHABLE();
  }
};

TEST_F(MoveOptimizerTest, RemovesRedundant) {
  StartBlock();
  auto first_instr = EmitNop();
  auto last_instr = EmitNop();

  AddMove(first_instr, Reg(0), Reg(1));
  AddMove(last_instr, Reg(1), Reg(0));

  AddMove(first_instr, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128));
  AddMove(last_instr, FPReg(kS128_2, kSimd128), FPReg(kS128_1, kSimd128));
  AddMove(first_instr, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64));
  AddMove(last_instr, FPReg(kF64_2, kFloat64), FPReg(kF64_1, kFloat64));
  AddMove(first_instr, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32));
  AddMove(last_instr, FPReg(kF32_2, kFloat32), FPReg(kF32_1, kFloat32));

  EndBlock(Last());

  Optimize();

  CHECK_EQ(0, NonRedundantSize(first_instr->parallel_moves()[0]));
  auto move = last_instr->parallel_moves()[0];
  CHECK_EQ(4, NonRedundantSize(move));
  CHECK(Contains(move, Reg(0), Reg(1)));
  CHECK(Contains(move, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128)));
  CHECK(Contains(move, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64)));
  CHECK(Contains(move, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32)));
}

TEST_F(MoveOptimizerTest, SplitsConstants) {
  StartBlock();
  EndBlock(Last());

  auto gap = LastInstruction();
  AddMove(gap, Const(1), Slot(0));
  AddMove(gap, Const(1), Slot(1));
  AddMove(gap, Const(1), Reg(0));
  AddMove(gap, Const(1), Slot(2));

  Optimize();

  auto move = gap->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(move));
  CHECK(Contains(move, Const(1), Reg(0)));

  move = gap->parallel_moves()[1];
  CHECK_EQ(3, NonRedundantSize(move));
  CHECK(Contains(move, Reg(0), Slot(0)));
  CHECK(Contains(move, Reg(0), Slot(1)));
  CHECK(Contains(move, Reg(0), Slot(2)));
}

TEST_F(MoveOptimizerTest, KeepsCheapConstantsIndependent) {
  StartBlock();
  EndBlock(Last());

  auto gap = LastInstruction();
  TestOperand cheap = ConstWithValue(1);
  AddMove(gap, cheap, Reg(0));
  AddMove(gap, cheap, Reg(1));

  Optimize();

  auto move = gap->parallel_moves()[0];
#if V8_TARGET_ARCH_ARM64
  // A one-instruction constant rematerializes into each register; grouping
  // would only make the second move depend on the first.
  CHECK_EQ(2, NonRedundantSize(move));
  CHECK(Contains(move, cheap, Reg(0)));
  CHECK(Contains(move, cheap, Reg(1)));
  auto follow = gap->parallel_moves()[1];
  CHECK(follow == nullptr || NonRedundantSize(follow) == 0);
#else
  CHECK_EQ(1, NonRedundantSize(move));
  CHECK(Contains(move, cheap, Reg(0)));
  auto follow = gap->parallel_moves()[1];
  CHECK_EQ(1, NonRedundantSize(follow));
  CHECK(Contains(follow, Reg(0), Reg(1)));
#endif
}

TEST_F(MoveOptimizerTest, GroupsExpensiveConstants) {
  StartBlock();
  EndBlock(Last());

  auto gap = LastInstruction();
  // 0x12345678 is no single MOVZ/MOVN/ORR-immediate on arm64, so grouping
  // still pays off: materialize once, then copy.
  TestOperand expensive = ConstWithValue(0x12345678);
  AddMove(gap, expensive, Reg(0));
  AddMove(gap, expensive, Reg(1));

  Optimize();

  auto move = gap->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(move));
  CHECK(Contains(move, expensive, Reg(0)));
  auto follow = gap->parallel_moves()[1];
  CHECK_EQ(1, NonRedundantSize(follow));
  CHECK(Contains(follow, Reg(0), Reg(1)));
}

TEST_F(MoveOptimizerTest, SimpleMerge) {
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  EndBlock(Jump(2));
  AddMove(LastInstruction(), Reg(0), Reg(1));
  AddMove(LastInstruction(), FPReg(kS128_1, kSimd128),
          FPReg(kS128_2, kSimd128));
  AddMove(LastInstruction(), FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64));
  AddMove(LastInstruction(), FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32));

  StartBlock();
  EndBlock(Jump(1));
  AddMove(LastInstruction(), Reg(0), Reg(1));
  AddMove(LastInstruction(), FPReg(kS128_1, kSimd128),
          FPReg(kS128_2, kSimd128));
  AddMove(LastInstruction(), FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64));
  AddMove(LastInstruction(), FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32));

  StartBlock();
  EndBlock(Last());

  auto last = LastInstruction();

  Optimize();

  auto move = last->parallel_moves()[0];
  CHECK_EQ(4, NonRedundantSize(move));
  CHECK(Contains(move, Reg(0), Reg(1)));
  CHECK(Contains(move, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128)));
  CHECK(Contains(move, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64)));
  CHECK(Contains(move, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32)));
}

TEST_F(MoveOptimizerTest, SimpleMergeCycle) {
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  EndBlock(Jump(2));
  auto gap_0 = LastInstruction();
  AddMove(gap_0, Reg(0), Reg(1));
  AddMove(LastInstruction(), Reg(1), Reg(0));

  AddMove(gap_0, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128));
  AddMove(LastInstruction(), FPReg(kS128_2, kSimd128),
          FPReg(kS128_1, kSimd128));
  AddMove(gap_0, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64));
  AddMove(LastInstruction(), FPReg(kF64_2, kFloat64), FPReg(kF64_1, kFloat64));
  AddMove(gap_0, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32));
  AddMove(LastInstruction(), FPReg(kF32_2, kFloat32), FPReg(kF32_1, kFloat32));

  StartBlock();
  EndBlock(Jump(1));
  auto gap_1 = LastInstruction();
  AddMove(gap_1, Reg(0), Reg(1));
  AddMove(gap_1, Reg(1), Reg(0));
  AddMove(gap_1, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128));
  AddMove(gap_1, FPReg(kS128_2, kSimd128), FPReg(kS128_1, kSimd128));
  AddMove(gap_1, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64));
  AddMove(gap_1, FPReg(kF64_2, kFloat64), FPReg(kF64_1, kFloat64));
  AddMove(gap_1, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32));
  AddMove(gap_1, FPReg(kF32_2, kFloat32), FPReg(kF32_1, kFloat32));

  StartBlock();
  EndBlock(Last());

  auto last = LastInstruction();

  Optimize();

  CHECK(gap_0->AreMovesRedundant());
  CHECK(gap_1->AreMovesRedundant());
  auto move = last->parallel_moves()[0];
  CHECK_EQ(8, NonRedundantSize(move));
  CHECK(Contains(move, Reg(0), Reg(1)));
  CHECK(Contains(move, Reg(1), Reg(0)));
  CHECK(Contains(move, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128)));
  CHECK(Contains(move, FPReg(kS128_2, kSimd128), FPReg(kS128_1, kSimd128)));
  CHECK(Contains(move, FPReg(kF64_1, kFloat64), FPReg(kF64_2, kFloat64)));
  CHECK(Contains(move, FPReg(kF64_2, kFloat64), FPReg(kF64_1, kFloat64)));
  CHECK(Contains(move, FPReg(kF32_1, kFloat32), FPReg(kF32_2, kFloat32)));
  CHECK(Contains(move, FPReg(kF32_2, kFloat32), FPReg(kF32_1, kFloat32)));
}

TEST_F(MoveOptimizerTest, GapsCanMoveOverInstruction) {
  StartBlock();
  int const_index = 1;
  DefineConstant(const_index);
  Instruction* ctant_def = LastInstruction();
  AddMove(ctant_def, Reg(1), Reg(0));

  Instruction* last = EmitNop();
  AddMove(last, Const(const_index), Reg(0));
  AddMove(last, Reg(0), Reg(1));
  EndBlock(Last());
  Optimize();

  ParallelMove* inst1_start =
      ctant_def->GetParallelMove(Instruction::GapPosition::START);
  ParallelMove* inst1_end =
      ctant_def->GetParallelMove(Instruction::GapPosition::END);
  ParallelMove* last_start =
      last->GetParallelMove(Instruction::GapPosition::START);
  CHECK(inst1_start == nullptr || NonRedundantSize(inst1_start) == 0);
  CHECK(inst1_end == nullptr || NonRedundantSize(inst1_end) == 0);
  CHECK_EQ(2, last_start->size());
  int redundants = 0;
  int assignment = 0;
  for (MoveOperands* move : *last_start) {
    if (move->IsRedundant()) {
      ++redundants;
    } else {
      ++assignment;
      CHECK(move->destination().IsRegister());
      CHECK(move->source().IsConstant());
    }
  }
  CHECK_EQ(1, redundants);
  CHECK_EQ(1, assignment);
}

TEST_F(MoveOptimizerTest, SubsetMovesMerge) {
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  EndBlock(Jump(2));
  Instruction* last_move_b1 = LastInstruction();
  AddMove(last_move_b1, Reg(0), Reg(1));
  AddMove(last_move_b1, Reg(2), Reg(3));

  StartBlock();
  EndBlock(Jump(1));
  Instruction* last_move_b2 = LastInstruction();
  AddMove(last_move_b2, Reg(0), Reg(1));
  AddMove(last_move_b2, Reg(4), Reg(5));

  StartBlock();
  EndBlock(Last());

  Instruction* last = LastInstruction();

  Optimize();

  ParallelMove* last_move = last->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(last_move));
  CHECK(Contains(last_move, Reg(0), Reg(1)));

  ParallelMove* b1_move = last_move_b1->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(b1_move));
  CHECK(Contains(b1_move, Reg(2), Reg(3)));

  ParallelMove* b2_move = last_move_b2->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(b2_move));
  CHECK(Contains(b2_move, Reg(4), Reg(5)));
}

TEST_F(MoveOptimizerTest, GapConflictSubsetMovesDoNotMerge) {
  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  EndBlock(Jump(2));
  Instruction* last_move_b1 = LastInstruction();
  AddMove(last_move_b1, Reg(0), Reg(1));
  AddMove(last_move_b1, Reg(2), Reg(0));
  AddMove(last_move_b1, Reg(4), Reg(5));

  StartBlock();
  EndBlock(Jump(1));
  Instruction* last_move_b2 = LastInstruction();
  AddMove(last_move_b2, Reg(0), Reg(1));
  AddMove(last_move_b2, Reg(4), Reg(5));

  StartBlock();
  EndBlock(Last());

  Instruction* last = LastInstruction();

  Optimize();

  ParallelMove* last_move = last->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(last_move));
  CHECK(Contains(last_move, Reg(4), Reg(5)));

  ParallelMove* b1_move = last_move_b1->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(b1_move));
  CHECK(Contains(b1_move, Reg(0), Reg(1)));
  CHECK(Contains(b1_move, Reg(2), Reg(0)));

  ParallelMove* b2_move = last_move_b2->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(b2_move));
  CHECK(Contains(b1_move, Reg(0), Reg(1)));
}

TEST_F(MoveOptimizerTest, ClobberedDestinationsAreEliminated) {
  StartBlock();
  EmitNop();
  Instruction* first_instr = LastInstruction();
  AddMove(first_instr, Reg(0), Reg(1));
  EmitOI(Reg(1), 0, nullptr);
  Instruction* last_instr = LastInstruction();
  EndBlock();
  Optimize();

  ParallelMove* first_move = first_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(first_move));

  ParallelMove* last_move = last_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(last_move));
}

TEST_F(MoveOptimizerTest, ClobberedFPDestinationsAreEliminated) {
  StartBlock();
  EmitNop();
  Instruction* first_instr = LastInstruction();
  AddMove(first_instr, FPReg(4, kFloat64), FPReg(1, kFloat64));
  if (kFPAliasing == AliasingKind::kCombine) {
    // We clobber q0 below. This is aliased by d0, d1, s0, s1, s2, and s3.
    // Add moves to registers s2 and s3.
    AddMove(first_instr, FPReg(10, kFloat32), FPReg(0, kFloat32));
    AddMove(first_instr, FPReg(11, kFloat32), FPReg(1, kFloat32));
  }
  // Clobbers output register 0.
  EmitOI(FPReg(0, kSimd128), 0, nullptr);
  Instruction* last_instr = LastInstruction();
  EndBlock();
  Optimize();

  ParallelMove* first_move = first_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(first_move));

  ParallelMove* last_move = last_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(last_move));
}

TEST_F(MoveOptimizerTest,
       CompressesMultiSlotStackDestinationOverMultipleNarrowSlots) {
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  if (kSimd128Slots <= 1) return;

  StartBlock();
  Instruction* first_instr = EmitNop();
  Instruction* last_instr = EmitNop();

  AddMove(first_instr, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128));
  for (int i = 0; i < kSimd128Slots; ++i) {
    AddMove(first_instr, Reg(i % 2), Slot(i));
  }
  AddMove(last_instr, FPReg(kS128_2, kSimd128),
          Slot(kSimd128Slots - 1, kSimd128));

  EndBlock(Last());
  Optimize();

  ParallelMove* first_move = first_instr->parallel_moves()[0];
  CHECK(first_move == nullptr || NonRedundantSize(first_move) == 0);

  ParallelMove* last_move = last_instr->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(last_move));
  CHECK(
      Contains(last_move, FPReg(kS128_1, kSimd128), FPReg(kS128_2, kSimd128)));
  CHECK(Contains(last_move, FPReg(kS128_1, kSimd128),
                 Slot(kSimd128Slots - 1, kSimd128)));
}

TEST_F(MoveOptimizerTest, ClobberedMultiSlotStackDestinationsAreEliminated) {
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  StartBlock();
  Instruction* first_instr = EmitNop();
  for (int i = 0; i < kSimd128Slots; ++i) {
    AddMove(first_instr, Reg(0), Slot(i));
  }
  EmitOI(Slot(kSimd128Slots - 1, kSimd128), 0, nullptr);
  Instruction* last_instr = LastInstruction();
  EndBlock();
  Optimize();

  ParallelMove* first_move = first_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(first_move));

  ParallelMove* last_move = last_instr->parallel_moves()[0];
  CHECK_EQ(0, NonRedundantSize(last_move));
}

TEST_F(MoveOptimizerTest, MultiSlotStackWriteBlocksOverlappingReadMigration) {
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  if (kSimd128Slots <= 1) return;

  StartBlock();
  EmitOI(Slot(kSimd128Slots - 1, kSimd128), 0, nullptr);
  Instruction* write_instr = LastInstruction();
  AddMove(write_instr, Slot(0), Reg(0));
  Instruction* after_instr = EmitNop();
  EndBlock(Last());

  Optimize();

  // Reading Slot(0) must happen before write_instr overwrites
  // Slot(0..kSimd128Slots-1), so the move cannot migrate down to after_instr.
  ParallelMove* write_move = write_instr->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(write_move));
  CHECK(Contains(write_move, Slot(0), Reg(0)));

  ParallelMove* after_move = after_instr->parallel_moves()[0];
  CHECK(after_move == nullptr || NonRedundantSize(after_move) == 0);
}

TEST_F(MoveOptimizerTest, MergeConflictWithOverlappingMultiSlotStackMove) {
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  if (kSimd128Slots <= 1) return;

  StartBlock();
  EndBlock(Branch(Imm(), 1, 2));

  StartBlock();
  EndBlock(Jump(2));
  Instruction* b1_last = LastInstruction();
  AddMove(b1_last, Slot(0), Reg(0));
  AddMove(b1_last, FPReg(kS128_1, kSimd128), Slot(kSimd128Slots - 1, kSimd128));

  StartBlock();
  EndBlock(Jump(1));
  Instruction* b2_last = LastInstruction();
  AddMove(b2_last, Slot(0), Reg(0));

  StartBlock();
  EndBlock(Last());
  Instruction* merge_last = LastInstruction();

  Optimize();

  // Slot(0) -> Reg(0) cannot be hoisted into the merge block because b1_last
  // overwrites Slot(0..kSimd128Slots-1) in parallel with reading Slot(0).
  ParallelMove* merge_move = merge_last->parallel_moves()[0];
  CHECK(merge_move == nullptr || NonRedundantSize(merge_move) == 0);
  CHECK(Contains(b1_last->parallel_moves()[0], Slot(0), Reg(0)));
  CHECK(Contains(b2_last->parallel_moves()[0], Slot(0), Reg(0)));
}

TEST_F(MoveOptimizerTest, VerifierDropsOverlappingMultiSlotStackAssessments) {
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  if (kSimd128Slots <= 1) return;

  WireBlocks();
  BlockAssessments assessments(zone(), 0, sequence());

  InstructionOperand q0 =
      AllocatedOperand(LocationOperand::REGISTER, kSimd128, kS128_1);
  InstructionOperand r0 = AllocatedOperand(LocationOperand::REGISTER,
                                           MachineRepresentation::kWord32, 0);
  InstructionOperand slot0 = AllocatedOperand(
      LocationOperand::STACK_SLOT, MachineRepresentation::kWord32, 0);
  InstructionOperand wide_slot = AllocatedOperand(LocationOperand::STACK_SLOT,
                                                  kSimd128, kSimd128Slots - 1);

  assessments.AddDefinition(q0, 10);
  assessments.AddDefinition(r0, 11);
  for (int i = 0; i < kSimd128Slots; ++i) {
    InstructionOperand narrow = AllocatedOperand(
        LocationOperand::STACK_SLOT, MachineRepresentation::kWord32, i);
    assessments.AddDefinition(narrow, 20 + i);
  }

  // Overwriting with a multi-slot move must drop all covered narrower slots.
  ParallelMove* wide_pm = zone()->New<ParallelMove>(zone());
  wide_pm->AddMove(q0, wide_slot);
  assessments.PerformParallelMoves(wide_pm);
  CHECK_EQ(assessments.map().end(), assessments.map().find(slot0));
  auto wide_it = assessments.map().find(wide_slot);
  CHECK_NE(assessments.map().end(), wide_it);
  CHECK_EQ(10, FinalAssessment::cast(wide_it->second)->virtual_register());

  // Subsequently writing a narrower overlapping slot (index 0) must drop the
  // wider assessment anchored at index kSimd128Slots - 1.
  ParallelMove* narrow_pm = zone()->New<ParallelMove>(zone());
  narrow_pm->AddMove(r0, slot0);
  assessments.PerformParallelMoves(narrow_pm);
  CHECK_EQ(assessments.map().end(), assessments.map().find(wide_slot));
  auto slot0_it = assessments.map().find(slot0);
  CHECK_NE(assessments.map().end(), slot0_it);
  CHECK_EQ(11, FinalAssessment::cast(slot0_it->second)->virtual_register());
}

TEST_F(MoveOptimizerTest, NarrowingStackSelfMoveNarrowsPrecedingSpill) {
  const int kSimd256Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd256);
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  CHECK_GT(kSimd256Slots, kSimd128Slots);

  const int top = kSimd256Slots - 1;
  const int upper_dead_slot = top - kSimd128Slots;
  const int src_slot = top + kSimd256Slots;

  StartBlock();
  Instruction* instr = EmitNop();
  // START gap spills a wide s256 slot.
  AddMove(instr, Slot(src_slot, MachineRepresentation::kSimd256),
          Slot(top, MachineRepresentation::kSimd256), Instruction::START);
  // END gap narrows the anchor slot to s128 while overwriting a dead upper
  // slot. CompressGaps must narrow the spill to s128 instead of dropping it.
  AddMove(instr, Slot(top, MachineRepresentation::kSimd256),
          Slot(top, kSimd128), Instruction::END);
  AddMove(instr, Reg(0), Slot(upper_dead_slot), Instruction::END);
  EndBlock(Last());

  Optimize();

  ParallelMove* start_moves = instr->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(start_moves));
  CHECK(Contains(start_moves, Slot(src_slot, MachineRepresentation::kSimd256),
                 Slot(top, kSimd128)));
  CHECK(Contains(start_moves, Reg(0), Slot(upper_dead_slot)));
}

TEST_F(MoveOptimizerTest, FinalizeMovesKeepsNarrowingStackSelfMoveInSlot0) {
  const int kSimd256Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd256);
  const int top = kSimd256Slots - 1;

  StartBlock();
  Instruction* instr = EmitNop();
  AddMove(instr, Slot(top, MachineRepresentation::kSimd256),
          FPReg(kS128_1, kSimd128), Instruction::START);
  AddMove(instr, Slot(top, MachineRepresentation::kSimd256),
          Slot(top, kSimd128), Instruction::START);
  EndBlock(Last());

  Optimize();

  ParallelMove* slot0 = instr->parallel_moves()[0];
  ParallelMove* slot1 = instr->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot0));
  CHECK(Contains(slot0, Slot(top, MachineRepresentation::kSimd256),
                 FPReg(kS128_1, kSimd128)));
  CHECK(Contains(slot0, Slot(top, MachineRepresentation::kSimd256),
                 Slot(top, kSimd128)));
  CHECK(slot1 == nullptr || NonRedundantSize(slot1) == 0);
}

TEST_F(MoveOptimizerTest, VerifierNarrowsMultiSlotStackAssessment) {
  const int kSimd256Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd256);
  const int kSimd128Slots =
      ElementSizeInPointers(MachineRepresentation::kSimd128);
  CHECK_GT(kSimd256Slots, kSimd128Slots);

  WireBlocks();
  BlockAssessments assessments(zone(), 0, sequence());

  const int top = kSimd256Slots - 1;
  const int upper_dead_slot_idx = top - kSimd128Slots;
  const int lower_live_slot_idx = top - kSimd128Slots + 1;

  InstructionOperand wide_slot = AllocatedOperand(
      LocationOperand::STACK_SLOT, MachineRepresentation::kSimd256, top);
  InstructionOperand narrow_slot =
      AllocatedOperand(LocationOperand::STACK_SLOT, kSimd128, top);
  InstructionOperand upper_slot =
      AllocatedOperand(LocationOperand::STACK_SLOT,
                       MachineRepresentation::kWord32, upper_dead_slot_idx);
  InstructionOperand lower_slot =
      AllocatedOperand(LocationOperand::STACK_SLOT,
                       MachineRepresentation::kWord32, lower_live_slot_idx);
  InstructionOperand r0 = AllocatedOperand(LocationOperand::REGISTER,
                                           MachineRepresentation::kWord32, 0);

  assessments.AddDefinition(wide_slot, 10);
  assessments.AddDefinition(r0, 11);

  // Narrowing [fp_stack:top|s128] = [fp_stack:top|s256] in parallel with
  // overwriting a dead upper slot must preserve slot `top` as s128.
  ParallelMove* pm1 = zone()->New<ParallelMove>(zone());
  pm1->AddMove(wide_slot, narrow_slot);
  pm1->AddMove(r0, upper_slot);
  assessments.PerformParallelMoves(pm1);
  auto it = assessments.map().find(narrow_slot);
  CHECK_NE(assessments.map().end(), it);
  CHECK_EQ(10, FinalAssessment::cast(it->second)->virtual_register());
  CHECK_EQ(kSimd128, LocationOperand::cast(it->first).representation());

  // A subsequent write to the dead upper slot must still leave s128 intact.
  ParallelMove* pm2 = zone()->New<ParallelMove>(zone());
  pm2->AddMove(r0, upper_slot);
  assessments.PerformParallelMoves(pm2);
  it = assessments.map().find(narrow_slot);
  CHECK_NE(assessments.map().end(), it);
  CHECK_EQ(10, FinalAssessment::cast(it->second)->virtual_register());

  // Writing a slot inside the narrowed s128 range must drop it.
  ParallelMove* pm3 = zone()->New<ParallelMove>(zone());
  pm3->AddMove(r0, lower_slot);
  assessments.PerformParallelMoves(pm3);
  CHECK_EQ(assessments.map().end(), assessments.map().find(narrow_slot));
}

TEST_F(MoveOptimizerTest, MixedWidthFPLoadDoesNotRewriteWiderSlotFromNarrower) {
  if (kFPAliasing == AliasingKind::kCombine) return;

  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // kSimd128 slot copied to both a kSimd128 stack slot and a narrower FP reg.
  AddMove(gap, Slot(3, kSimd128), FPReg(kF64_1, kFloat64));
  AddMove(gap, Slot(3, kSimd128), Slot(7, kSimd128));

  AddMove(gap, Slot(11, kSimd128), FPReg(kF32_1, kFloat32));
  AddMove(gap, Slot(11, kSimd128), Slot(15, kSimd128));

  // kFloat64 slot copied to both a kFloat64 stack slot and a kFloat32 reg.
  AddMove(gap, Slot(19, kFloat64), FPReg(kF32_2, kFloat32));
  AddMove(gap, Slot(19, kFloat64), Slot(23, kFloat64));

  Optimize();

  // None of the wider stack destinations may be rewritten to source from a
  // narrower FP register, as that would truncate the upper bytes.
  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(6, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, kSimd128), FPReg(kF64_1, kFloat64)));
  CHECK(Contains(slot_0, Slot(3, kSimd128), Slot(7, kSimd128)));
  CHECK(Contains(slot_0, Slot(11, kSimd128), FPReg(kF32_1, kFloat32)));
  CHECK(Contains(slot_0, Slot(11, kSimd128), Slot(15, kSimd128)));
  CHECK(Contains(slot_0, Slot(19, kFloat64), FPReg(kF32_2, kFloat32)));
  CHECK(Contains(slot_0, Slot(19, kFloat64), Slot(23, kFloat64)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK(slot_1 == nullptr || NonRedundantSize(slot_1) == 0);
}

TEST_F(MoveOptimizerTest, MixedWidthFPLoadPrefersWiderRegAsRepresentative) {
  if (kFPAliasing == AliasingKind::kCombine) return;

  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // kF64_1 (0) has a lower register index than kS128_1 (2), so width ordering
  // must take precedence over register index ordering.
  AddMove(gap, Slot(3, kSimd128), FPReg(kF64_1, kFloat64));
  AddMove(gap, Slot(3, kSimd128), FPReg(kS128_1, kSimd128));
  AddMove(gap, Slot(3, kSimd128), Slot(7, kSimd128));
  AddMove(gap, Slot(3, kSimd128), Slot(11, kFloat64));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(1, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, kSimd128), FPReg(kS128_1, kSimd128)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(3, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, FPReg(kS128_1, kSimd128), FPReg(kF64_1, kFloat64)));
  CHECK(Contains(slot_1, FPReg(kS128_1, kSimd128), Slot(7, kSimd128)));
  CHECK(Contains(slot_1, FPReg(kS128_1, kSimd128), Slot(11, kFloat64)));
}

TEST_F(MoveOptimizerTest, MixedWidthFPLoadDoesNotMergeIncompatibleOnCombine) {
  if (kFPAliasing != AliasingKind::kCombine) return;

  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // On AliasingKind::kCombine (ARM32), FP moves across representations violate
  // LocationOperand::IsCompatible, so each FP representation must stay in its
  // own load group even when sharing a canonicalized stack slot index.
  AddMove(gap, Slot(3, kSimd128), FPReg(kS128_1, kSimd128));
  AddMove(gap, Slot(3, kSimd128), Slot(7, kSimd128));
  AddMove(gap, Slot(3, kFloat64), FPReg(kF64_1, kFloat64));
  AddMove(gap, Slot(3, kFloat64), Slot(11, kFloat64));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, kSimd128), FPReg(kS128_1, kSimd128)));
  CHECK(Contains(slot_0, Slot(3, kFloat64), FPReg(kF64_1, kFloat64)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, FPReg(kS128_1, kSimd128), Slot(7, kSimd128)));
  CHECK(Contains(slot_1, FPReg(kF64_1, kFloat64), Slot(11, kFloat64)));
}

TEST_F(MoveOptimizerTest, MixedWidthFPLoadSplitsNarrowerGroupAfterWiderSlot) {
  if (kFPAliasing == AliasingKind::kCombine) return;

  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  AddMove(gap, Slot(3, kSimd128), Slot(7, kSimd128));
  AddMove(gap, Slot(3, kSimd128), FPReg(kF64_1, kFloat64));
  AddMove(gap, Slot(3, kSimd128), Slot(11, kFloat64));

  Optimize();

  // The wider stack slot stays in slot 0, while the narrower register can
  // still serve as representative for the narrower stack slot in slot 1.
  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, kSimd128), Slot(7, kSimd128)));
  CHECK(Contains(slot_0, Slot(3, kSimd128), FPReg(kF64_1, kFloat64)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(1, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, FPReg(kF64_1, kFloat64), Slot(11, kFloat64)));
}

TEST_F(MoveOptimizerTest, MixedSourceWidthFPLoadDoesNotTruncateWiderSource) {
  if (kFPAliasing == AliasingKind::kCombine) return;

  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // Loading Slot(3, kFloat64) into a kSimd128 register only loads 8 bytes from
  // memory, so it must not be used as representative for a 16-byte load from
  // Slot(3, kSimd128).
  AddMove(gap, Slot(3, kFloat64), FPReg(kS128_1, kSimd128));
  AddMove(gap, Slot(3, kSimd128), Slot(7, kSimd128));

  // Likewise, an 8-byte load from Slot(11, kFloat64) into kF64_1 (0) must not
  // serve 16-byte loads from Slot(11, kSimd128) into narrower-typed registers
  // kF64_2 (1) or kF32_1 (4), whereas kF64_2 (which loads all 16 bytes) may
  // still serve kF32_1.
  AddMove(gap, Slot(11, kFloat64), FPReg(kF64_1, kFloat64));
  AddMove(gap, Slot(11, kSimd128), FPReg(kF64_2, kFloat64));
  AddMove(gap, Slot(11, kSimd128), FPReg(kF32_1, kFloat32));

  // An 8-byte load into a kSimd128 register must also not serve a 16-byte load
  // into a kFloat32 register.
  AddMove(gap, Slot(19, kFloat64), FPReg(kS128_2, kSimd128));
  AddMove(gap, Slot(19, kSimd128), FPReg(kF32_2, kFloat32));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(6, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, kFloat64), FPReg(kS128_1, kSimd128)));
  CHECK(Contains(slot_0, Slot(3, kSimd128), Slot(7, kSimd128)));
  CHECK(Contains(slot_0, Slot(11, kFloat64), FPReg(kF64_1, kFloat64)));
  CHECK(Contains(slot_0, Slot(11, kSimd128), FPReg(kF64_2, kFloat64)));
  CHECK(Contains(slot_0, Slot(19, kFloat64), FPReg(kS128_2, kSimd128)));
  CHECK(Contains(slot_0, Slot(19, kSimd128), FPReg(kF32_2, kFloat32)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(1, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, FPReg(kF64_2, kFloat64), FPReg(kF32_1, kFloat32)));
}

TEST_F(MoveOptimizerTest, GPAndFPStackLoadsSameIndexStaySeparate) {
  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // GP kWord32 and FP kFloat32 have the same 4-byte source width and share a
  // canonicalized stack slot value, so they must still be placed in separate
  // groups without tripping destination compatibility checks.
  AddMove(gap, Slot(3, MachineRepresentation::kWord32),
          Reg(0, MachineRepresentation::kWord32));
  AddMove(gap, Slot(3, kFloat32), FPReg(kF32_1, kFloat32));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(2, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(3, MachineRepresentation::kWord32),
                 Reg(0, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(3, kFloat32), FPReg(kF32_1, kFloat32)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK(slot_1 == nullptr || NonRedundantSize(slot_1) == 0);
}

#if V8_TARGET_ARCH_X64
TEST_F(MoveOptimizerTest, MixedWidthSimd256LoadPrefersWiderDestination) {
  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // kS128_1 (2) has a lower register index than kS128_2 (3).
  AddMove(gap, Slot(7, MachineRepresentation::kSimd256),
          FPReg(kS128_1, kSimd128));
  AddMove(gap, Slot(7, MachineRepresentation::kSimd256),
          FPReg(kS128_2, MachineRepresentation::kSimd256));
  AddMove(gap, Slot(7, MachineRepresentation::kSimd256),
          Slot(15, MachineRepresentation::kSimd256));

  // A kSimd128 register must not become representative for a kSimd256 slot.
  AddMove(gap, Slot(23, MachineRepresentation::kSimd256),
          FPReg(kF64_1, kSimd128));
  AddMove(gap, Slot(23, MachineRepresentation::kSimd256),
          Slot(31, MachineRepresentation::kSimd256));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(3, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(7, MachineRepresentation::kSimd256),
                 FPReg(kS128_2, MachineRepresentation::kSimd256)));
  CHECK(Contains(slot_0, Slot(23, MachineRepresentation::kSimd256),
                 FPReg(kF64_1, kSimd128)));
  CHECK(Contains(slot_0, Slot(23, MachineRepresentation::kSimd256),
                 Slot(31, MachineRepresentation::kSimd256)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, FPReg(kS128_2, MachineRepresentation::kSimd256),
                 FPReg(kS128_1, kSimd128)));
  CHECK(Contains(slot_1, FPReg(kS128_2, MachineRepresentation::kSimd256),
                 Slot(15, MachineRepresentation::kSimd256)));
}
#endif  // V8_TARGET_ARCH_X64

#if V8_TARGET_ARCH_64_BIT
TEST_F(MoveOptimizerTest, MixedWidthGPLoadPrefersWiderDestination) {
  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  AddMove(gap, Slot(0, MachineRepresentation::kWord64),
          Reg(0, MachineRepresentation::kWord32));
  AddMove(gap, Slot(0, MachineRepresentation::kWord64),
          Reg(1, MachineRepresentation::kWord64));
  AddMove(gap, Slot(0, MachineRepresentation::kWord64),
          Slot(1, MachineRepresentation::kWord64));

  AddMove(gap, Slot(2, MachineRepresentation::kTagged),
          Reg(2, MachineRepresentation::kCompressed));
  AddMove(gap, Slot(2, MachineRepresentation::kTagged),
          Slot(3, MachineRepresentation::kTagged));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(3, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(0, MachineRepresentation::kWord64),
                 Reg(1, MachineRepresentation::kWord64)));
  CHECK(Contains(slot_0, Slot(2, MachineRepresentation::kTagged),
                 Reg(2, MachineRepresentation::kCompressed)));
  CHECK(Contains(slot_0, Slot(2, MachineRepresentation::kTagged),
                 Slot(3, MachineRepresentation::kTagged)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, Reg(1, MachineRepresentation::kWord64),
                 Reg(0, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_1, Reg(1, MachineRepresentation::kWord64),
                 Slot(1, MachineRepresentation::kWord64)));
}

TEST_F(MoveOptimizerTest, MixedWidthGPLoadPreserves64BitSourceFor32BitDest) {
  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  // Two 64-bit-source loads into 32-bit GP registers must not be rewritten via
  // a 32-bit register-to-register move (which would emit movl and zero the
  // upper 32 bits).
  AddMove(gap, Slot(0, MachineRepresentation::kWord64),
          Reg(0, MachineRepresentation::kWord32));
  AddMove(gap, Slot(0, MachineRepresentation::kWord64),
          Reg(1, MachineRepresentation::kWord32));

  // A 64-bit-source load into Reg(2) (lower register index) must not serve a
  // 32-bit-source stack-to-stack move (which on x64 would leak non-zero upper
  // 32 bits via movq instead of zeroing them), while the 32-bit-source load
  // into Reg(3) still serves Slot(4).
  AddMove(gap, Slot(2, MachineRepresentation::kWord64),
          Reg(2, MachineRepresentation::kWord32));
  AddMove(gap, Slot(2, MachineRepresentation::kWord32),
          Reg(3, MachineRepresentation::kWord32));
  AddMove(gap, Slot(2, MachineRepresentation::kWord64),
          Slot(3, MachineRepresentation::kWord32));
  AddMove(gap, Slot(2, MachineRepresentation::kWord32),
          Slot(4, MachineRepresentation::kWord32));

  // Reverse register order: a 32-bit-source load into Reg(4) (lower register
  // index) must not serve 64-bit-source loads into Reg(5) or Slot(6), while
  // still serving Slot(7).
  AddMove(gap, Slot(5, MachineRepresentation::kWord32),
          Reg(4, MachineRepresentation::kWord32));
  AddMove(gap, Slot(5, MachineRepresentation::kWord64),
          Reg(5, MachineRepresentation::kWord32));
  AddMove(gap, Slot(5, MachineRepresentation::kWord64),
          Slot(6, MachineRepresentation::kWord32));
  AddMove(gap, Slot(5, MachineRepresentation::kWord32),
          Slot(7, MachineRepresentation::kWord32));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(8, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, Slot(0, MachineRepresentation::kWord64),
                 Reg(0, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(0, MachineRepresentation::kWord64),
                 Reg(1, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(2, MachineRepresentation::kWord64),
                 Reg(2, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(2, MachineRepresentation::kWord32),
                 Reg(3, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(2, MachineRepresentation::kWord64),
                 Slot(3, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(5, MachineRepresentation::kWord32),
                 Reg(4, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(5, MachineRepresentation::kWord64),
                 Reg(5, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, Slot(5, MachineRepresentation::kWord64),
                 Slot(6, MachineRepresentation::kWord32)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, Reg(3, MachineRepresentation::kWord32),
                 Slot(4, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_1, Reg(4, MachineRepresentation::kWord32),
                 Slot(7, MachineRepresentation::kWord32)));
}

TEST_F(MoveOptimizerTest, MixedWidthGPLoad64BitConstantFor32BitDest) {
  StartBlock();
  EndBlock(Last());

  Instruction* gap = LastInstruction();
  int vreg64 = sequence()->NextVirtualRegister();
  sequence()->AddConstant(vreg64, Constant(int64_t{0x7123456789ABCDEFLL}));
  TestOperand c64 = Const(vreg64);
  // Multi-instruction int32 constant so arm64 also splits reg-to-reg copies.
  TestOperand c32 = ConstWithValue(0x12345678);

  // Two loads of a 64-bit constant into 32-bit GP registers must not be
  // rewritten via a 32-bit reg-to-reg move (movl on x64), while a 32-bit stack
  // destination can still copy from the first register (movq on x64).
  AddMove(gap, c64, Reg(0, MachineRepresentation::kWord32));
  AddMove(gap, c64, Reg(1, MachineRepresentation::kWord32));
  AddMove(gap, c64, Slot(0, MachineRepresentation::kWord32));

  // A 32-bit constant into 32-bit GP registers can still split normally.
  AddMove(gap, c32, Reg(2, MachineRepresentation::kWord32));
  AddMove(gap, c32, Reg(3, MachineRepresentation::kWord32));

  Optimize();

  ParallelMove* slot_0 = gap->parallel_moves()[0];
  CHECK_EQ(3, NonRedundantSize(slot_0));
  CHECK(Contains(slot_0, c64, Reg(0, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, c64, Reg(1, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_0, c32, Reg(2, MachineRepresentation::kWord32)));

  ParallelMove* slot_1 = gap->parallel_moves()[1];
  CHECK_EQ(2, NonRedundantSize(slot_1));
  CHECK(Contains(slot_1, Reg(0, MachineRepresentation::kWord32),
                 Slot(0, MachineRepresentation::kWord32)));
  CHECK(Contains(slot_1, Reg(2, MachineRepresentation::kWord32),
                 Reg(3, MachineRepresentation::kWord32)));
}
#endif  // V8_TARGET_ARCH_64_BIT

}  // namespace compiler
}  // namespace internal
}  // namespace v8
