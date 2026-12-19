// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "test/unittests/compiler/backend/turboshaft-instruction-selector-unittest.h"

#include "src/codegen/code-factory.h"
#include "src/codegen/tick-counter.h"
#include "src/compiler/compiler-source-position-table.h"
#include "src/compiler/frame.h"
#include "src/compiler/schedule.h"
#include "src/compiler/turbofan-graph.h"
#include "src/compiler/turboshaft/instruction-selection-phase.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/flags/flags.h"
#include "src/objects/objects-inl.h"
#include "test/unittests/compiler/compiler-test-utils.h"

namespace v8::internal::compiler::turboshaft {

TurboshaftInstructionSelectorTest::TurboshaftInstructionSelectorTest()
    : rng_(v8_flags.random_seed) {}

TurboshaftInstructionSelectorTest::~TurboshaftInstructionSelectorTest() =
    default;

TurboshaftInstructionSelectorTest::Stream
TurboshaftInstructionSelectorTest::StreamBuilder::Build(
    CpuFeatureSet features,
    TurboshaftInstructionSelectorTest::StreamBuilderMode mode,
    InstructionSelector::SourcePositionMode source_position_mode,
    InstructionSelector::EnableScheduling scheduling_mode) {
  if (v8_flags.trace_turbo) {
    StdoutStream{} << "=== Graph before instruction selection ===" << std::endl
                   << output_graph();
  }
  size_t const node_count = output_graph().NumberOfOperationsForDebugging();
  EXPECT_NE(0u, node_count);
  Linkage linkage(call_descriptor());

  Graph& graph = output_graph();

  // Compute special RPO order....
  TurboshaftSpecialRPONumberer numberer(graph, test_->zone());
  auto schedule = numberer.ComputeSpecialRPO();
  graph.ReorderBlocks(base::VectorOf(schedule));

  // Determine deferred blocks.
  PropagateDeferred(graph);

  // Initialize an instruction sequence.
  InstructionBlocks* instruction_blocks =
      InstructionSequence::InstructionBlocksFor(test_->zone(), graph);
  bool is_wasm = false;
#if V8_ENABLE_WEBASSEMBLY
  is_wasm = call_descriptor()->IsAnyWasmFunctionCall();
#endif  // V8_ENABLE_WEBASSEMBLY
  InstructionSequence sequence(is_wasm ? nullptr : test_->isolate(),
                               test_->zone(), instruction_blocks);

  TickCounter tick_counter;
  size_t max_unoptimized_frame_height = 0;
  size_t max_pushed_argument_count = 0;
  Frame frame(call_descriptor()->CalculateFixedFrameSize(
                  is_wasm ? CodeKind::WASM_FUNCTION : CodeKind::FOR_TESTING),
              test_->zone());
  InstructionSelector selector = InstructionSelector::ForTurboshaft(
      test_->zone(), graph.op_id_count(), &linkage, &sequence, &graph, &frame,
      InstructionSelector::kEnableSwitchJumpTable, &tick_counter, nullptr,
      &max_unoptimized_frame_height, &max_pushed_argument_count,
      source_position_mode, features, scheduling_mode,
      is_wasm ? InstructionSelector::kDisableRootsRelativeAddressing
              : InstructionSelector::kEnableRootsRelativeAddressing,
      InstructionSelector::kDisableTraceTurboJson,
      InstructionSelector::kNoDeterministicNan);

  selector.SelectInstructions();

  if (v8_flags.trace_turbo) {
    StdoutStream{} << "=== Code sequence after instruction selection ==="
                   << std::endl
                   << sequence;
  }
  Stream s;
  s.virtual_registers_ = selector.GetVirtualRegistersForTesting();
  s.instruction_blocks_ = instruction_blocks;
  // Map virtual registers.
  for (Instruction* const instr : sequence) {
    if (instr->opcode() < 0) continue;
    if (mode == kTargetInstructions) {
      switch (instr->arch_opcode()) {
#define CASE(Name) \
  case k##Name:    \
    break;
        TARGET_ARCH_OPCODE_LIST(CASE)
#undef CASE
        default:
          continue;
      }
    }
    if (mode == kAllExceptNopInstructions && instr->arch_opcode() == kArchNop) {
      continue;
    }
    for (size_t i = 0; i < instr->OutputCount(); ++i) {
      InstructionOperand* output = instr->OutputAt(i);
      EXPECT_NE(InstructionOperand::IMMEDIATE, output->kind());
      if (output->IsConstant()) {
        int vreg = ConstantOperand::cast(output)->virtual_register();
        s.constants_.insert(std::make_pair(vreg, sequence.GetConstant(vreg)));
      }
    }
    for (size_t i = 0; i < instr->InputCount(); ++i) {
      InstructionOperand* input = instr->InputAt(i);
      EXPECT_NE(InstructionOperand::CONSTANT, input->kind());
      if (input->IsImmediate()) {
        auto imm = ImmediateOperand::cast(input);
        if (imm->type() == ImmediateOperand::INDEXED_IMM) {
          int index = imm->indexed_value();
          s.immediates_.insert(
              std::make_pair(index, sequence.GetImmediate(imm)));
        }
      }
    }
    s.instructions_.push_back(instr);
  }
  for (auto i : s.virtual_registers_) {
    int const virtual_register = i.second;
    if (sequence.IsFP(virtual_register)) {
      EXPECT_FALSE(sequence.IsReference(virtual_register));
      s.doubles_.insert(virtual_register);
    }
    if (sequence.IsReference(virtual_register)) {
      EXPECT_FALSE(sequence.IsFP(virtual_register));
      s.references_.insert(virtual_register);
    }
  }
  for (int i = 0; i < sequence.GetDeoptimizationEntryCount(); i++) {
    s.deoptimization_entries_.push_back(
        sequence.GetDeoptimizationEntry(i).descriptor());
  }
  return s;
}

int TurboshaftInstructionSelectorTest::Stream::ToVreg(OpIndex index) const {
  VirtualRegisters::const_iterator i = virtual_registers_.find(index.id());
  CHECK(i != virtual_registers_.end());
  return i->second;
}

bool TurboshaftInstructionSelectorTest::Stream::IsFixed(
    const InstructionOperand* operand, Register reg) const {
  if (!operand->IsUnallocated()) return false;
  const UnallocatedOperand* unallocated = UnallocatedOperand::cast(operand);
  if (!unallocated->HasFixedRegisterPolicy()) return false;
  return unallocated->fixed_register_index() == reg.code();
}

bool TurboshaftInstructionSelectorTest::Stream::IsSameAsFirst(
    const InstructionOperand* operand) const {
  if (!operand->IsUnallocated()) return false;
  const UnallocatedOperand* unallocated = UnallocatedOperand::cast(operand);
  return unallocated->HasSameAsInputPolicy();
}

bool TurboshaftInstructionSelectorTest::Stream::IsSameAsInput(
    const InstructionOperand* operand, int input_index) const {
  if (!operand->IsUnallocated()) return false;
  const UnallocatedOperand* unallocated = UnallocatedOperand::cast(operand);
  return unallocated->HasSameAsInputPolicy() &&
         unallocated->input_index() == input_index;
}

bool TurboshaftInstructionSelectorTest::Stream::IsUsedAtStart(
    const InstructionOperand* operand) const {
  if (!operand->IsUnallocated()) return false;
  const UnallocatedOperand* unallocated = UnallocatedOperand::cast(operand);
  return unallocated->IsUsedAtStart();
}

const FrameStateFunctionInfo*
TurboshaftInstructionSelectorTest::StreamBuilder::GetFrameStateFunctionInfo(
    uint16_t parameter_count, int local_count) {
  const uint16_t max_arguments = 0;
  return test_->zone()->New<FrameStateFunctionInfo>(
      FrameStateType::kUnoptimizedFunction, parameter_count, max_arguments,
      local_count, Handle<SharedFunctionInfo>(), Handle<BytecodeArray>());
}

// -----------------------------------------------------------------------------
// Return.

TARGET_TEST_F(TurboshaftInstructionSelectorTest, ReturnFloat32Constant) {
  const float kValue = 4.2f;
  StreamBuilder m(this, MachineType::Float32());
  m.Return(m.Float32Constant(kValue));
  Stream s = m.Build(kAllInstructions);
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArchNop, s[0]->arch_opcode());
  ASSERT_EQ(InstructionOperand::CONSTANT, s[0]->OutputAt(0)->kind());
  EXPECT_FLOAT_EQ(kValue, s.ToFloat32(s[0]->OutputAt(0)));
  EXPECT_EQ(kArchRet, s[1]->arch_opcode());
  EXPECT_EQ(2U, s[1]->InputCount());
}

TARGET_TEST_F(TurboshaftInstructionSelectorTest, ReturnParameter) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Int32());
  m.Return(m.Parameter(0));
  Stream s = m.Build(kAllInstructions);
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArchNop, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(kArchRet, s[1]->arch_opcode());
  EXPECT_EQ(2U, s[1]->InputCount());
}

TARGET_TEST_F(TurboshaftInstructionSelectorTest, ReturnZero) {
  StreamBuilder m(this, MachineType::Int32());
  m.Return(m.Int32Constant(0));
  Stream s = m.Build(kAllInstructions);
  ASSERT_EQ(2U, s.size());
  EXPECT_EQ(kArchNop, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(InstructionOperand::CONSTANT, s[0]->OutputAt(0)->kind());
  EXPECT_EQ(0, s.ToInt32(s[0]->OutputAt(0)));
  EXPECT_EQ(kArchRet, s[1]->arch_opcode());
  EXPECT_EQ(2U, s[1]->InputCount());
}

// -----------------------------------------------------------------------------
// Conversions.

TARGET_TEST_F(TurboshaftInstructionSelectorTest,
              TruncateFloat64ToWord32WithParameter) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::Float64());
  m.Return(m.JSTruncateFloat64ToWord32(m.Parameter(0)));
  Stream s = m.Build(kAllInstructions);
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArchNop, s[0]->arch_opcode());
  EXPECT_EQ(kArchTruncateDoubleToI, s[1]->arch_opcode());
  EXPECT_EQ(1U, s[1]->InputCount());
  EXPECT_EQ(1U, s[1]->OutputCount());
  EXPECT_EQ(kArchRet, s[2]->arch_opcode());
}

// -----------------------------------------------------------------------------
// Parameters.

TARGET_TEST_F(TurboshaftInstructionSelectorTest, DoubleParameter) {
  StreamBuilder m(this, MachineType::Float64(), MachineType::Float64());
  OpIndex param = m.Parameter(0);
  m.Return(param);
  Stream s = m.Build(kAllInstructions);
  EXPECT_TRUE(s.IsDouble(param));
}

TARGET_TEST_F(TurboshaftInstructionSelectorTest, ReferenceParameter) {
  StreamBuilder m(this, MachineType::AnyTagged(), MachineType::AnyTagged());
  OpIndex param = m.Parameter(0);
  m.Return(param);
  Stream s = m.Build(kAllInstructions);
  EXPECT_TRUE(s.IsReference(param));
}

// -----------------------------------------------------------------------------
// Phi.

using TurboshaftInstructionSelectorPhiTest =
    TurboshaftInstructionSelectorTestWithParam<MachineType>;

TARGET_TEST_P(TurboshaftInstructionSelectorPhiTest, Doubleness) {
  const MachineType type = GetParam();
  StreamBuilder m(this, type, type, type);
  OpIndex param0 = m.Parameter(0);
  OpIndex param1 = m.Parameter(1);
  Block *a = m.NewBlock(), *b = m.NewBlock(), *c = m.NewBlock();
  m.Branch(m.Int32Constant(0), a, b);
  m.Bind(a);
  m.Goto(c);
  m.Bind(b);
  m.Goto(c);
  m.Bind(c);
  OpIndex phi = m.Phi(type.representation(), param0, param1);
  m.Return(phi);
  Stream s = m.Build(kAllInstructions);
  EXPECT_EQ(s.IsDouble(phi), s.IsDouble(param0));
  EXPECT_EQ(s.IsDouble(phi), s.IsDouble(param1));
}

TARGET_TEST_P(TurboshaftInstructionSelectorPhiTest, Referenceness) {
  const MachineType type = GetParam();
  StreamBuilder m(this, type, type, type);
  OpIndex param0 = m.Parameter(0);
  OpIndex param1 = m.Parameter(1);
  Block *a = m.NewBlock(), *b = m.NewBlock(), *c = m.NewBlock();
  m.Branch(m.Int32Constant(1), a, b);
  m.Bind(a);
  m.Goto(c);
  m.Bind(b);
  m.Goto(c);
  m.Bind(c);
  OpIndex phi = m.Phi(type.representation(), param0, param1);
  m.Return(phi);
  Stream s = m.Build(kAllInstructions);
  EXPECT_EQ(s.IsReference(phi), s.IsReference(param0));
  EXPECT_EQ(s.IsReference(phi), s.IsReference(param1));
}

TARGET_TEST_P(TurboshaftInstructionSelectorPhiTest, SingleInput) {
  const MachineType type = GetParam();
  StreamBuilder m(this, type, type);
  OpIndex param0 = m.Parameter(0);
  Block* a = m.NewBlock();
  m.Goto(a);
  m.Bind(a);
  OpIndex phi = m.Phi(type.representation(), param0);
  m.Return(phi);
  Stream s = m.Build(kAllInstructions);
  EXPECT_TRUE(s.BlockAt(1)->phis().empty());
  ASSERT_EQ(3U, s.size());
  EXPECT_EQ(kArchNop, s[0]->arch_opcode());
  ASSERT_EQ(1U, s[0]->OutputCount());
  EXPECT_EQ(s.ToVreg(param0), s.ToVreg(s[0]->OutputAt(0)));
  EXPECT_EQ(kArchJmp, s[1]->arch_opcode());
  EXPECT_EQ(kArchRet, s[2]->arch_opcode());
  ASSERT_EQ(2U, s[2]->InputCount());
  EXPECT_EQ(s.ToVreg(param0), s.ToVreg(s[2]->InputAt(1)));
}

INSTANTIATE_TEST_SUITE_P(
    TurboshaftInstructionSelectorTest, TurboshaftInstructionSelectorPhiTest,
    ::testing::Values(MachineType::Float64(), MachineType::Int8(),
                      MachineType::Uint8(), MachineType::Int16(),
                      MachineType::Uint16(), MachineType::Int32(),
                      MachineType::Uint32(), MachineType::Int64(),
                      MachineType::Uint64(), MachineType::Pointer(),
                      MachineType::AnyTagged()));

TARGET_TEST_F(TurboshaftInstructionSelectorTest,
              DeoptimizeWithWrappedConstantInputs) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::AnyTagged());
  OpIndex closure = m.Parameter(0);

  OpIndex c_i32 = m.Word32Constant(42);
  OpIndex c_f64 = m.Float64Constant(3.5);
  OpIndex c_undef = m.UndefinedConstant();
  OpIndex c_opt_out = m.HeapConstant(isolate()->factory()->optimized_out());
  OpIndex c_smi_word = m.WordPtrConstant(Smi::FromInt(19).ptr());
#if V8_TARGET_ARCH_64_BIT
  OpIndex c_u32_pos = m.Word32Constant(0x70000001);
  OpIndex c_i64 = m.Int64Constant(0x123456789abcdef0LL);
  OpIndex c_neg_i32 = m.Word32Constant(-7);
#endif

  Block* merge = m.NewBlock();
  m.Goto(merge);
  m.Bind(merge);

  OpIndex phi_undef = m.Phi(MachineRepresentation::kTagged, c_undef);
  OpIndex phi_i32 = m.Phi(MachineRepresentation::kWord32, c_i32);
  OpIndex phi_f64 = m.Phi(MachineRepresentation::kFloat64, c_f64);
  OpIndex phi_opt_out = m.Phi(MachineRepresentation::kTagged, c_opt_out);
  OpIndex smi_cast = m.BitcastWordPtrToSmi(c_smi_word);

  FrameStateData::Builder builder;
  // Closure
  builder.AddInput(MachineType::AnyTagged(), closure);
  // Context (uses FrameStateInputKind::kStackSlot)
  builder.AddInput(MachineType::AnyTagged(), phi_undef);
  // Locals (use FrameStateInputKind::kAny)
  builder.AddInput(MachineType::Int32(), phi_i32);
  builder.AddInput(MachineType::Float64(), phi_f64);
  builder.AddInput(MachineType::AnyTagged(), phi_opt_out);
  builder.AddInput(MachineType::AnyTagged(), smi_cast);
#if V8_TARGET_ARCH_64_BIT
  builder.AddInput(MachineType::Int64(), m.ChangeUint32ToUint64(c_u32_pos));
  builder.AddInput(MachineType::Int32(), m.TruncateWord64ToWord32(c_i64));
  builder.AddInput(MachineType::Int64(), m.ChangeInt32ToInt64(c_neg_i32));
#endif
  const int local_count = static_cast<int>(builder.Inputs().size()) - 2;
  // Accumulator
  builder.AddUnusedRegister();

  const FrameStateInfo* frame_state_info = zone()->New<FrameStateInfo>(
      BytecodeOffset(0), OutputFrameStateCombine::Ignore(),
      m.GetFrameStateFunctionInfo(0, local_count));
  V<EagerFrameState> frame_state = m.FrameState<EagerFrameState>(
      builder.Inputs(), builder.inlined(),
      builder.AllocateFrameStateData(*frame_state_info, zone()));
  m.Deoptimize(frame_state, DeoptimizeReason::kUnknown, FeedbackSource());

  Stream s = m.Build(kAllExceptNopInstructions);
  const Instruction* deopt_instr = nullptr;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i]->arch_opcode() == kArchDeoptimize) {
      deopt_instr = s[i];
      break;
    }
  }
  ASSERT_NE(nullptr, deopt_instr);
  // Input 0: deopt state id; Input 1: closure; Input 2: context;
  // Inputs 3..: locals.
  ASSERT_EQ(static_cast<size_t>(3 + local_count), deopt_instr->InputCount());
  EXPECT_EQ(s.ToVreg(closure), s.ToVreg(deopt_instr->InputAt(1)));

  for (size_t i = 2; i <= 6; ++i) {
    EXPECT_TRUE(deopt_instr->InputAt(i)->IsImmediate());
  }
  EXPECT_TRUE(IsUndefined(*s.ToHeapObject(deopt_instr->InputAt(2))));
  EXPECT_EQ(42, s.ToInt32(deopt_instr->InputAt(3)));
  EXPECT_EQ(3.5, s.ToFloat64(deopt_instr->InputAt(4)));
  EXPECT_EQ(int{FrameStateDescriptor::kImpossibleValue},
            s.ToInt32(deopt_instr->InputAt(5)));
#if V8_TARGET_ARCH_64_BIT
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(19).ptr()),
            s.ToInt64(deopt_instr->InputAt(6)));
#else
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(19).ptr()),
            s.ToInt32(deopt_instr->InputAt(6)));
#endif
  // Which integer conversions fold to an identity rename (and therefore become
  // immediates in the deopt input list) depends on the target backend.
#if V8_TARGET_ARCH_X64
  EXPECT_EQ(0x70000001LL, s.ToInt64(deopt_instr->InputAt(7)));
#elif V8_TARGET_ARCH_ARM64
  EXPECT_EQ(static_cast<int32_t>(0x9abcdef0u),
            s.ToInt32(deopt_instr->InputAt(8)));
#elif V8_TARGET_ARCH_LOONG64
  EXPECT_EQ(-7LL, s.ToInt64(deopt_instr->InputAt(9)));
#endif
}

TARGET_TEST_F(TurboshaftInstructionSelectorTest,
              DeoptimizeWithBitcastNumberConstantInputs) {
  StreamBuilder m(this, MachineType::Int32(), MachineType::AnyTagged());
  OpIndex closure = m.Parameter(0);

  OpIndex c_num_zero = m.NumberConstant(0.0);
  OpIndex c_num_pos = m.NumberConstant(5.0);
  OpIndex c_num_neg = m.NumberConstant(-3.0);
  OpIndex c_num_min_smi = m.NumberConstant(static_cast<double>(Smi::kMinValue));
  OpIndex c_num_max_smi = m.NumberConstant(static_cast<double>(Smi::kMaxValue));
  OpIndex c_num_non_smi = m.NumberConstant(3.5);
  OpIndex c_num_minus_zero = m.NumberConstant(-0.0);
  OpIndex c_num_below_min =
      m.NumberConstant(static_cast<double>(Smi::kMinValue) - 1.0);
  OpIndex c_num_above_max =
      m.NumberConstant(static_cast<double>(Smi::kMaxValue) + 1.0);
  OpIndex c_num_nan =
      m.NumberConstant(std::numeric_limits<double>::quiet_NaN());

  auto bitcast_wordptr = [&](OpIndex c) {
    return m.TaggedBitcast(c, RegisterRepresentation::Tagged(),
                           RegisterRepresentation::WordPtr(),
                           TaggedBitcastOp::Kind::kSmi);
  };

  FrameStateData::Builder builder;
  // Closure
  builder.AddInput(MachineType::AnyTagged(), closure);
  // Context
  builder.AddInput(MachineType::AnyTagged(), m.UndefinedConstant());
  // Locals: WordPtr bitcasts (lowered via EmitIdentity on all architectures).
  MachineType wordptr_type =
      Is64() ? MachineType::Int64() : MachineType::Int32();
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_zero));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_pos));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_neg));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_min_smi));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_max_smi));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_non_smi));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_minus_zero));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_below_min));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_above_max));
  builder.AddInput(wordptr_type, bitcast_wordptr(c_num_nan));
  // Word32 bitcasts: lowered via EmitIdentity on 64-bit pointer-compressed
  // architectures except Loong64 and RISCV64, which sign-extend 32-bit Smis.
#if V8_TARGET_ARCH_64_BIT && defined(V8_COMPRESS_POINTERS) && \
    !defined(V8_TARGET_ARCH_LOONG64) && !defined(V8_TARGET_ARCH_RISCV64)
  auto bitcast_word32 = [&](OpIndex c) {
    return m.TaggedBitcast(c, RegisterRepresentation::Tagged(),
                           RegisterRepresentation::Word32(),
                           TaggedBitcastOp::Kind::kSmi);
  };
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_zero));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_pos));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_neg));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_min_smi));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_max_smi));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_non_smi));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_minus_zero));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_below_min));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_above_max));
  builder.AddInput(MachineType::Int32(), bitcast_word32(c_num_nan));
#endif
  const int local_count = static_cast<int>(builder.Inputs().size()) - 2;
  // Accumulator
  builder.AddUnusedRegister();

  const FrameStateInfo* frame_state_info = zone()->New<FrameStateInfo>(
      BytecodeOffset(0), OutputFrameStateCombine::Ignore(),
      m.GetFrameStateFunctionInfo(0, local_count));
  V<EagerFrameState> frame_state = m.FrameState<EagerFrameState>(
      builder.Inputs(), builder.inlined(),
      builder.AllocateFrameStateData(*frame_state_info, zone()));
  m.Deoptimize(frame_state, DeoptimizeReason::kUnknown, FeedbackSource());

  Stream s = m.Build(kAllExceptNopInstructions);
  const Instruction* deopt_instr = nullptr;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i]->arch_opcode() == kArchDeoptimize) {
      deopt_instr = s[i];
      break;
    }
  }
  ASSERT_NE(nullptr, deopt_instr);
  ASSERT_EQ(static_cast<size_t>(3 + local_count), deopt_instr->InputCount());

  for (size_t i = 3; i < deopt_instr->InputCount(); ++i) {
    EXPECT_TRUE(deopt_instr->InputAt(i)->IsImmediate());
  }
#if V8_TARGET_ARCH_64_BIT
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(0).ptr()),
            s.ToInt64(deopt_instr->InputAt(3)));
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(5).ptr()),
            s.ToInt64(deopt_instr->InputAt(4)));
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(-3).ptr()),
            s.ToInt64(deopt_instr->InputAt(5)));
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(Smi::kMinValue).ptr()),
            s.ToInt64(deopt_instr->InputAt(6)));
  EXPECT_EQ(static_cast<int64_t>(Smi::FromInt(Smi::kMaxValue).ptr()),
            s.ToInt64(deopt_instr->InputAt(7)));
#else
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(0).ptr()),
            s.ToInt32(deopt_instr->InputAt(3)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(5).ptr()),
            s.ToInt32(deopt_instr->InputAt(4)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(-3).ptr()),
            s.ToInt32(deopt_instr->InputAt(5)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(Smi::kMinValue).ptr()),
            s.ToInt32(deopt_instr->InputAt(6)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(Smi::kMaxValue).ptr()),
            s.ToInt32(deopt_instr->InputAt(7)));
#endif
  for (size_t i = 8; i <= 12; ++i) {
    EXPECT_EQ(int{FrameStateDescriptor::kImpossibleValue},
              s.ToInt32(deopt_instr->InputAt(i)));
  }

#if V8_TARGET_ARCH_64_BIT && defined(V8_COMPRESS_POINTERS) && \
    !defined(V8_TARGET_ARCH_LOONG64) && !defined(V8_TARGET_ARCH_RISCV64)
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(0).ptr()),
            s.ToInt32(deopt_instr->InputAt(13)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(5).ptr()),
            s.ToInt32(deopt_instr->InputAt(14)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(-3).ptr()),
            s.ToInt32(deopt_instr->InputAt(15)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(Smi::kMinValue).ptr()),
            s.ToInt32(deopt_instr->InputAt(16)));
  EXPECT_EQ(static_cast<int32_t>(Smi::FromInt(Smi::kMaxValue).ptr()),
            s.ToInt32(deopt_instr->InputAt(17)));
  for (size_t i = 18; i <= 22; ++i) {
    EXPECT_EQ(int{FrameStateDescriptor::kImpossibleValue},
              s.ToInt32(deopt_instr->InputAt(i)));
  }
#endif
}

// TODO(dmercadier): port following tests to Turboshaft.
#if 0

// -----------------------------------------------------------------------------
// Calls with deoptimization.

TARGET_TEST_F(TurboshaftInstructionSelectorTest, CallJSFunctionWithDeopt) {
  StreamBuilder m(this, MachineType::AnyTagged(), MachineType::AnyTagged(),
                  MachineType::AnyTagged(), MachineType::AnyTagged());

  BytecodeOffset bailout_id(42);

  Node* function_node = m.Parameter(0);
  Node* receiver = m.Parameter(1);
  Node* context = m.Parameter(2);

  ZoneVector<MachineType> int32_type(1, MachineType::Int32(), zone());
  ZoneVector<MachineType> tagged_type(1, MachineType::AnyTagged(), zone());
  ZoneVector<MachineType> empty_type(zone());

  auto call_descriptor = Linkage::GetJSCallDescriptor(
      zone(), false, 1, CallDescriptor::kNeedsFrameState);

  // Build frame state for the state before the call.
  Node* parameters = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(1));
  Node* locals = m.AddNode(
      m.common()->TypedStateValues(&empty_type, SparseInputMask::Dense()));
  Node* stack = m.AddNode(
      m.common()->TypedStateValues(&tagged_type, SparseInputMask::Dense()),
      m.UndefinedConstant());
  Node* context_sentinel = m.Int32Constant(0);
  Node* state_node = m.AddNode(
      m.common()->FrameState(bailout_id, OutputFrameStateCombine::PokeAt(0),
                             m.GetFrameStateFunctionInfo(1, 0)),
      parameters, locals, stack, context_sentinel, function_node,
      m.graph()->start());

  // Build the call.
  Node* nodes[] = {function_node,      receiver, m.UndefinedConstant(),
                   m.Int32Constant(1), context,  state_node};
  Node* call = m.CallNWithFrameState(call_descriptor, arraysize(nodes), nodes);
  m.Return(call);

  Stream s = m.Build(kAllExceptNopInstructions);

  // Skip until kArchCallJSFunction.
  size_t index = 0;
  for (; index < s.size() && s[index]->arch_opcode() != kArchCallJSFunction;
       index++) {
  }
  // Now we should have two instructions: call and return.
  ASSERT_EQ(index + 2, s.size());

  EXPECT_EQ(kArchCallJSFunction, s[index++]->arch_opcode());
  EXPECT_EQ(kArchRet, s[index++]->arch_opcode());

  // TODO(jarin) Check deoptimization table.
}

TARGET_TEST_F(InstructionSelectorTest, CallStubWithDeopt) {
  StreamBuilder m(this, MachineType::AnyTagged(), MachineType::AnyTagged(),
                  MachineType::AnyTagged(), MachineType::AnyTagged());

  BytecodeOffset bailout_id_before(42);

  // Some arguments for the call node.
  Node* function_node = m.Parameter(0);
  Node* receiver = m.Parameter(1);
  Node* context = m.Int32Constant(1);  // Context is ignored.

  ZoneVector<MachineType> int32_type(1, MachineType::Int32(), zone());
  ZoneVector<MachineType> float64_type(1, MachineType::Float64(), zone());
  ZoneVector<MachineType> tagged_type(1, MachineType::AnyTagged(), zone());

  Callable callable = Builtins::CallableFor(isolate(), Builtin::kToObject);
  auto call_descriptor = Linkage::GetStubCallDescriptor(
      zone(), callable.descriptor(), 1, CallDescriptor::kNeedsFrameState,
      Operator::kNoProperties);

  // Build frame state for the state before the call.
  Node* parameters = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(43));
  Node* locals = m.AddNode(
      m.common()->TypedStateValues(&float64_type, SparseInputMask::Dense()),
      m.Float64Constant(0.5));
  Node* stack = m.AddNode(
      m.common()->TypedStateValues(&tagged_type, SparseInputMask::Dense()),
      m.UndefinedConstant());
  Node* context_sentinel = m.Int32Constant(0);
  Node* state_node =
      m.AddNode(m.common()->FrameState(bailout_id_before,
                                       OutputFrameStateCombine::PokeAt(0),
                                       m.GetFrameStateFunctionInfo(1, 1)),
                parameters, locals, stack, context_sentinel, function_node,
                m.graph()->start());

  // Build the call.
  Node* stub_code = m.HeapConstant(callable.code());
  Node* nodes[] = {stub_code, function_node, receiver, context, state_node};
  Node* call = m.CallNWithFrameState(call_descriptor, arraysize(nodes), nodes);
  m.Return(call);

  Stream s = m.Build(kAllExceptNopInstructions);

  // Skip until kArchCallCodeObject.
  size_t index = 0;
  for (; index < s.size() && s[index]->arch_opcode() != kArchCallCodeObject;
       index++) {
  }
  // Now we should have two instructions: call, return.
  ASSERT_EQ(index + 2, s.size());

  // Check the call instruction
  const Instruction* call_instr = s[index++];
  EXPECT_EQ(kArchCallCodeObject, call_instr->arch_opcode());
  size_t num_operands =
      1 +  // Code object.
      6 +  // Frame state deopt id + one input for each value in frame state.
      1 +  // Function.
      1 +  // Context.
      1;   // Entrypoint tag.
  ASSERT_EQ(num_operands, call_instr->InputCount());

  // Code object.
  EXPECT_TRUE(call_instr->InputAt(0)->IsImmediate());

  // Deoptimization id.
  int32_t deopt_id_before = s.ToInt32(call_instr->InputAt(1));
  FrameStateDescriptor* desc_before =
      s.GetFrameStateDescriptor(deopt_id_before);
  EXPECT_EQ(bailout_id_before, desc_before->bailout_id());
  EXPECT_EQ(1u, desc_before->parameters_count());
  EXPECT_EQ(1u, desc_before->locals_count());
  EXPECT_EQ(1u, desc_before->stack_count());
  EXPECT_EQ(43, s.ToInt32(call_instr->InputAt(3)));
  EXPECT_EQ(0, s.ToInt32(call_instr->InputAt(4)));  // This should be a context.
                                                    // We inserted 0 here.
  EXPECT_EQ(0.5, s.ToFloat64(call_instr->InputAt(5)));
  EXPECT_TRUE(IsUndefined(*s.ToHeapObject(call_instr->InputAt(6))));

  // Function.
  EXPECT_EQ(s.ToVreg(function_node), s.ToVreg(call_instr->InputAt(7)));
  // Context.
  EXPECT_EQ(s.ToVreg(context), s.ToVreg(call_instr->InputAt(8)));
  // Entrypoint tag.
  EXPECT_TRUE(call_instr->InputAt(9)->IsImmediate());

  EXPECT_EQ(kArchRet, s[index++]->arch_opcode());

  EXPECT_EQ(index, s.size());
}

TARGET_TEST_F(InstructionSelectorTest, CallStubWithDeoptRecursiveFrameState) {
  StreamBuilder m(this, MachineType::AnyTagged(), MachineType::AnyTagged(),
                  MachineType::AnyTagged(), MachineType::AnyTagged());

  BytecodeOffset bailout_id_before(42);
  BytecodeOffset bailout_id_parent(62);

  // Some arguments for the call node.
  Node* function_node = m.Parameter(0);
  Node* receiver = m.Parameter(1);
  Node* context = m.Int32Constant(66);
  Node* context2 = m.Int32Constant(46);

  ZoneVector<MachineType> int32_type(1, MachineType::Int32(), zone());
  ZoneVector<MachineType> float64_type(1, MachineType::Float64(), zone());

  Callable callable = Builtins::CallableFor(isolate(), Builtin::kToObject);
  auto call_descriptor = Linkage::GetStubCallDescriptor(
      zone(), callable.descriptor(), 1, CallDescriptor::kNeedsFrameState,
      Operator::kNoProperties);

  // Build frame state for the state before the call.
  Node* parameters = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(63));
  Node* locals = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(64));
  Node* stack = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(65));
  Node* frame_state_parent = m.AddNode(
      m.common()->FrameState(bailout_id_parent,
                             OutputFrameStateCombine::Ignore(),
                             m.GetFrameStateFunctionInfo(1, 1)),
      parameters, locals, stack, context, function_node, m.graph()->start());

  Node* parameters2 = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(43));
  Node* locals2 = m.AddNode(
      m.common()->TypedStateValues(&float64_type, SparseInputMask::Dense()),
      m.Float64Constant(0.25));
  Node* stack2 = m.AddNode(
      m.common()->TypedStateValues(&int32_type, SparseInputMask::Dense()),
      m.Int32Constant(44));
  Node* state_node =
      m.AddNode(m.common()->FrameState(bailout_id_before,
                                       OutputFrameStateCombine::PokeAt(0),
                                       m.GetFrameStateFunctionInfo(1, 1)),
                parameters2, locals2, stack2, context2, function_node,
                frame_state_parent);

  // Build the call.
  Node* stub_code = m.HeapConstant(callable.code());
  Node* nodes[] = {stub_code, function_node, receiver, context2, state_node};
  Node* call = m.CallNWithFrameState(call_descriptor, arraysize(nodes), nodes);
  m.Return(call);

  Stream s = m.Build(kAllExceptNopInstructions);

  // Skip until kArchCallCodeObject.
  size_t index = 0;
  for (; index < s.size() && s[index]->arch_opcode() != kArchCallCodeObject;
       index++) {
  }
  // Now we should have three instructions: call, return.
  EXPECT_EQ(index + 2, s.size());

  // Check the call instruction
  const Instruction* call_instr = s[index++];
  EXPECT_EQ(kArchCallCodeObject, call_instr->arch_opcode());
  size_t num_operands =
      1 +  // Code object.
      1 +  // Frame state deopt id
      5 +  // One input for each value in frame state + context.
      5 +  // One input for each value in the parent frame state + context.
      1 +  // Function.
      1 +  // Context.
      1;   // Entrypoint tag.
  EXPECT_EQ(num_operands, call_instr->InputCount());
  // Code object.
  EXPECT_TRUE(call_instr->InputAt(0)->IsImmediate());

  // Deoptimization id.
  int32_t deopt_id_before = s.ToInt32(call_instr->InputAt(1));
  FrameStateDescriptor* desc_before =
      s.GetFrameStateDescriptor(deopt_id_before);
  FrameStateDescriptor* desc_before_outer = desc_before->outer_state();
  EXPECT_EQ(bailout_id_before, desc_before->bailout_id());
  EXPECT_EQ(1u, desc_before_outer->parameters_count());
  EXPECT_EQ(1u, desc_before_outer->locals_count());
  EXPECT_EQ(1u, desc_before_outer->stack_count());
  // Values from parent environment.
  EXPECT_EQ(63, s.ToInt32(call_instr->InputAt(3)));
  // Context:
  EXPECT_EQ(66, s.ToInt32(call_instr->InputAt(4)));
  EXPECT_EQ(64, s.ToInt32(call_instr->InputAt(5)));
  EXPECT_EQ(65, s.ToInt32(call_instr->InputAt(6)));
  // Values from the nested frame.
  EXPECT_EQ(1u, desc_before->parameters_count());
  EXPECT_EQ(1u, desc_before->locals_count());
  EXPECT_EQ(1u, desc_before->stack_count());
  EXPECT_EQ(43, s.ToInt32(call_instr->InputAt(8)));
  EXPECT_EQ(46, s.ToInt32(call_instr->InputAt(9)));
  EXPECT_EQ(0.25, s.ToFloat64(call_instr->InputAt(10)));
  EXPECT_EQ(44, s.ToInt32(call_instr->InputAt(11)));

  // Function.
  EXPECT_EQ(s.ToVreg(function_node), s.ToVreg(call_instr->InputAt(12)));
  // Context.
  EXPECT_EQ(s.ToVreg(context2), s.ToVreg(call_instr->InputAt(13)));
  // Entrypoint tag.
  EXPECT_TRUE(call_instr->InputAt(14)->IsImmediate());
  // Continuation.

  EXPECT_EQ(kArchRet, s[index++]->arch_opcode());
  EXPECT_EQ(index, s.size());
}

#endif

}  // namespace v8::internal::compiler::turboshaft
