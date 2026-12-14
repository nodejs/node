// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <utility>

#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/machine-lowering-reducer-inl.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/simplified-optimization-reducer.h"
#include "src/compiler/turboshaft/variable-reducer.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

#ifdef DEBUG
namespace {

enum class AllocationPlacement {
  kInline,
  kBeforeUnreachable,
  kBeforeOperationAndUnreachable,
};
AllocationPlacement allocation_placement;

// Emits an allocation for WordBinop, which lacks the can_allocate effect.
template <class Next>
class AllocatingWordBinopReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(AllocatingWordBinop)

  OpIndex REDUCE_INPUT_GRAPH(WordBinop)(OpIndex ig_index,
                                        const WordBinopOp& op) {
    if (allocation_placement == AllocationPlacement::kInline) {
      EmitAllocation();
    } else {
      V<Word32> left = V<Word32>::Cast(__ MapToNewGraph(op.left()));
      IF (__ Word32Equal(left, 0)) {
        EmitAllocation();
        if (allocation_placement ==
            AllocationPlacement::kBeforeOperationAndUnreachable) {
          __ Word32Equal(left, 1);
        }
        __ Unreachable();
      }
    }
    return Next::ReduceInputGraphWordBinop(ig_index, op);
  }

 private:
  void EmitAllocation() {
    __ FinishInitialization(
        __ Allocate(kTaggedSize, AllocationType::kYoung, kTaggedAligned));
  }
};

}  // namespace
#endif  // DEBUG

using MachineLoweringReducerTest = ReducerTest;

TEST_F(MachineLoweringReducerTest,
       Float64ToAdditiveSafeIntegerSingleDeoptBranch) {
  base::SmallVector<RegisterRepresentation, 1> reps = {
      RegisterRepresentation::Float64()};
  for (std::pair<CheckForMinusZeroMode, size_t> mode_and_deopts :
       {std::pair{CheckForMinusZeroMode::kDontCheckForMinusZero, size_t{1}},
        std::pair{CheckForMinusZeroMode::kCheckForMinusZero, size_t{2}}}) {
    CheckForMinusZeroMode mode = mode_and_deopts.first;
    TestInstance test =
        CreateFromGraph(base::VectorOf(reps), [mode](TestInstance& t) {
          V<Float64> input = t.GetParameter<Float64>(0);
          V<EagerFrameState> frame_state = t.BuildFrameState();
          V<Word64> converted =
              t.Asm().ChangeFloat64ToAdditiveSafeIntegerOrDeopt(
                  input, frame_state, mode, FeedbackSource{});
          t.Asm().Return(converted);
        });

    test.Run<MachineLoweringReducer, VariableReducer>();
    EXPECT_EQ(test.CountOp(Opcode::kDeoptimizeIf), mode_and_deopts.second);
  }
}

TEST_F(MachineLoweringReducerTest, ConvertObjectToHeapObject) {
  base::SmallVector<RegisterRepresentation, 1> reps = {
      RegisterRepresentation::Tagged()};
  {
    // Unknown Tagged input lowers to an ObjectIsSmi branch and HeapNumber
    // allocation on the Smi arm without deoptimizing.
    TestInstance test =
        CreateFromGraph(base::VectorOf(reps), [](TestInstance& t) {
          V<Object> input = t.GetParameter<Object>(0);
          V<HeapObject> converted = t.Asm().ConvertToHeapObject(input);
          t.Asm().Return(converted);
        });

    test.Run<SimplifiedOptimizationReducer>();
    test.Run<MachineLoweringReducer, VariableReducer>();
    EXPECT_EQ(test.CountOp(Opcode::kDeoptimizeIf), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kBranch), 1u);
    EXPECT_EQ(test.CountOp(Opcode::kAllocate), 1u);
  }
  {
    // Known HeapObject input folds away completely.
    TestInstance test =
        CreateFromGraph(base::VectorOf(reps), [this](TestInstance& t) {
          V<HeapObject> input =
              t.Asm().HeapConstant(isolate()->factory()->null_value());
          V<HeapObject> converted = t.Asm().ConvertToHeapObject(input);
          t.Asm().Return(converted);
        });

    test.Run<SimplifiedOptimizationReducer>();
    test.Run<MachineLoweringReducer, VariableReducer>();
    EXPECT_EQ(test.CountOp(Opcode::kDeoptimizeIf), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kBranch), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kAllocate), 0u);
  }
  {
    // Known Smi input folds directly to unconditional HeapNumber allocation
    // without a runtime ObjectIsSmi branch.
    TestInstance test =
        CreateFromGraph(base::VectorOf(reps), [](TestInstance& t) {
          V<Smi> input = t.Asm().SmiConstant(Smi::FromInt(42));
          V<HeapObject> converted = t.Asm().ConvertToHeapObject(input);
          t.Asm().Return(converted);
        });

    test.Run<SimplifiedOptimizationReducer>();
    test.Run<MachineLoweringReducer, VariableReducer>();
    EXPECT_EQ(test.CountOp(Opcode::kDeoptimizeIf), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kBranch), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kAllocate), 1u);
  }
}

#ifdef DEBUG
class VerifyAllocationEffectsTest : public ReducerTest {
 protected:
  void Run(AllocationPlacement placement) {
    allocation_placement = placement;
    base::SmallVector<RegisterRepresentation, 1> reps = {
        RegisterRepresentation::Word32()};
    TestInstance test =
        CreateFromGraph(base::VectorOf(reps), [](TestInstance& t) {
          V<Word32> x = t.GetParameter<Word32>(0);
          t.Asm().Return(t.Asm().Word32Add(x, 1));
        });
    test.Run<AllocatingWordBinopReducer>();
  }

  static constexpr const char* kFailure =
      "WordBinop is not marked as can_allocate, but its lowering emits "
      "Allocate";
};

TEST_F(VerifyAllocationEffectsTest, Allocation) {
  ASSERT_DEATH_IF_SUPPORTED(Run(AllocationPlacement::kInline), kFailure);
}

TEST_F(VerifyAllocationEffectsTest, AllocationBeforeUnreachable) {
  Run(AllocationPlacement::kBeforeUnreachable);
}

TEST_F(VerifyAllocationEffectsTest, AllocationBeforeOperationAndUnreachable) {
  ASSERT_DEATH_IF_SUPPORTED(
      Run(AllocationPlacement::kBeforeOperationAndUnreachable), kFailure);
}
#endif  // DEBUG

TEST_F(MachineLoweringReducerTest, BigIntComparisonDoesNotAllocate) {
  for (BigIntComparisonOp::Kind kind :
       {BigIntComparisonOp::Kind::kEqual, BigIntComparisonOp::Kind::kLessThan,
        BigIntComparisonOp::Kind::kLessThanOrEqual}) {
    TestInstance test = CreateFromGraph(2, [kind](TestInstance& t) {
      V<BigInt> left = V<BigInt>::Cast(t.GetParameter(0));
      V<BigInt> right = V<BigInt>::Cast(t.GetParameter(1));
      t.Asm().Return(
          t.Capture(t.Asm().BigIntComparison(left, right, kind), "cmp"));
    });
    test.Run<MachineLoweringReducer, VariableReducer>();
    const CallOp* call = test.GetCapture("cmp").GetFirst<CallOp>();
    ASSERT_NE(call, nullptr);
    EXPECT_FALSE(call->Effects().can_allocate);
  }
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
