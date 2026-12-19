// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-graph-builder.h"

#include <algorithm>
#include <iomanip>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>

#include "src/base/bits.h"
#include "src/base/bounds.h"
#include "src/base/container-utils.h"
#include "src/base/division-by-constant.h"
#include "src/base/ieee754.h"
#include "src/base/logging.h"
#include "src/base/small-vector.h"
#include "src/base/vector.h"
#include "src/builtins/builtins-constructor.h"
#include "src/builtins/builtins.h"
#include "src/codegen/bailout-reason.h"
#include "src/codegen/cpu-features.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/common/assert-scope.h"
#include "src/common/globals.h"
#include "src/common/message-template.h"
#include "src/compiler-dispatcher/optimizing-compile-dispatcher.h"
#include "src/compiler/access-info.h"
#include "src/compiler/bytecode-liveness-map.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/feedback-source.h"
#include "src/compiler/frame-states.h"
#include "src/compiler/heap-refs.h"
#include "src/compiler/js-heap-broker-inl.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/processed-feedback.h"
#include "src/compiler/turbofan-types.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/execution/protectors.h"
#include "src/flags/flags.h"
#include "src/handles/maybe-handles-inl.h"
#include "src/ic/handler-configuration-inl.h"
#include "src/interpreter/bytecode-array-iterator.h"
#include "src/interpreter/bytecode-decoder.h"
#include "src/interpreter/bytecode-flags-and-tokens.h"
#include "src/interpreter/bytecode-register.h"
#include "src/interpreter/bytecodes.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-graph-printer.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-known-node-aspects.h"
#include "src/maglev/maglev-map-inference.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-reducer-inl.h"
#include "src/maglev/maglev-reducer.h"
#include "src/numbers/conversions.h"
#include "src/numbers/ieee754.h"
#include "src/objects/arguments.h"
#include "src/objects/contexts.h"
#include "src/objects/elements-kind.h"
#include "src/objects/feedback-vector.h"
#include "src/objects/fixed-array.h"
#include "src/objects/function-kind.h"
#include "src/objects/heap-number-inl.h"
#include "src/objects/heap-object.h"
#include "src/objects/instance-type-inl.h"
#include "src/objects/instance-type.h"
#include "src/objects/js-array.h"
#include "src/objects/js-collection-iterator.h"
#include "src/objects/js-collection.h"
#include "src/objects/js-function.h"
#include "src/objects/js-generator.h"
#include "src/objects/js-objects.h"
#include "src/objects/literal-objects-inl.h"
#include "src/objects/name-inl.h"
#include "src/objects/object-list-macros.h"
#include "src/objects/objects-inl.h"
#include "src/objects/ordered-hash-table.h"
#include "src/objects/property-cell.h"
#include "src/objects/property-details.h"
#include "src/objects/shared-function-info.h"
#include "src/objects/slots-inl.h"
#include "src/objects/string.h"
#include "src/objects/type-hints.h"
#include "src/roots/roots.h"
#include "src/utils/utils.h"
#include "src/zone/zone.h"

namespace v8::internal::maglev {

#define TRACE(...)                        \
  if (V8_UNLIKELY(is_tracing())) {        \
    TraceLogger(tracer()) << __VA_ARGS__; \
  }

#define MAGLEV_FAIL(...)                                                  \
  TRACE("Failed " << __func__ << ":" << __LINE__ << ": " << __VA_ARGS__); \
  return {};

namespace {

class FunctionContextSpecialization final : public AllStatic {
 public:
  static compiler::OptionalContextRef TryToRef(
      const MaglevCompilationUnit* unit, ValueNode* context,
      const ContextScopeInfo& scope_info, size_t* depth) {
    if (HeapConstant* n = context->TryCast<HeapConstant>()) {
      return n->ref().AsContext().previous(unit->broker(), depth);
    }
    if (v8_flags.always_specialize_for_script_context) {
      if (compiler::OptionalContextRef outer = unit->specialization_context()) {
        if (scope_info.has_value()) {
#ifdef DEBUG
          VerifySpecializationContextDistance(unit, *outer, scope_info, *depth);
#endif
          if (std::optional<size_t> distance =
                  scope_info.specialization_context_distance()) {
            if (*distance <= *depth) {
              *depth -= *distance;
              return outer->previous(unit->broker(), depth);
            }
          }
        }
      }
    }
    return {};
  }

 private:
#ifdef DEBUG
  static void VerifySpecializationContextDistance(
      const MaglevCompilationUnit* unit, compiler::ContextRef outer,
      const ContextScopeInfo& scope_info, size_t depth) {
    std::optional<size_t> distance =
        scope_info.specialization_context_distance();
    std::optional<size_t> walked_distance;
    compiler::ScopeInfoRef outer_scope = outer.scope_info(unit->broker());
    compiler::ScopeInfoRef curr = scope_info.value();
    for (size_t dist = 0; dist <= depth; ++dist) {
      if (curr.equals(outer_scope)) {
        walked_distance = dist;
        break;
      }
      if (!curr.HasOuterScopeInfo()) break;
      curr = curr.OuterScopeInfo(unit->broker());
    }
    if (distance.has_value() && *distance <= depth) {
      DCHECK_EQ(distance, walked_distance);
    } else {
      DCHECK(!walked_distance.has_value());
    }
  }
#endif
};

NodeType NodeTypeFromAccessInfo(compiler::JSHeapBroker* broker,
                                const compiler::PropertyAccessInfo& access_info,
                                compiler::OptionalMapRef stable_field_map) {
  if (access_info.field_representation().IsSmi()) {
    return NodeType::kSmi;
  }

  if (access_info.field_representation().IsDouble()) {
    return NodeType::kHeapNumber;
  }

  if (stable_field_map.has_value()) {
    return StaticTypeForMap(stable_field_map.value(), broker);
  }

  const auto type = access_info.field_type();
  if (type.Is(compiler::Type::SignedSmall())) {
    return NodeType::kSmi;
  }
  if (type.Is(compiler::Type::Boolean())) {
    return NodeType::kBoolean;
  }
  if (type.Is(compiler::Type::Receiver())) {
    return NodeType::kJSReceiver;
  }
  if (type.Is(compiler::Type::Object())) {
    return NodeType::kAnyHeapObject;
  }

  // Plain HeapObject-representation fields have Type::NonInternal() as their
  // field type (only class-tracked fields get a narrower type), which none of
  // the branches above match; the representation still guarantees a heap
  // object.
  if (access_info.field_representation().IsHeapObject()) {
    return NodeType::kAnyHeapObject;
  }

  return NodeType::kUnknown;
}

}  // namespace

// Attempts to walk up the context chain through the graph in order to reduce
// depth and thus the number of runtime loads.
void MaglevGraphBuilder::MinimizeContextChainDepth(
    ValueNode** context, size_t* depth, ContextScopeInfo* scope_info) {
  while (*depth > 0) {
    MaybeReduceResult parent_context = reducer_.TryGetParentContext(*context);
    if (parent_context.IsFail()) return;
    CHECK(parent_context.IsDoneWithValue());
    *context = parent_context.value();
    (*depth)--;
    *scope_info = scope_info->OuterScopeInfo(broker());
  }
}

// TODO(victorgomes): This scope should be moved to MaglevReducer after all its
// uses were moved.
class V8_NODISCARD MaglevGraphBuilder::SaveCallSpeculationScope {
 public:
  explicit SaveCallSpeculationScope(
      MaglevGraphBuilder* builder,
      compiler::FeedbackSource feedback_source = compiler::FeedbackSource())
      : builder_(builder),
        saved_(builder->current_speculation_feedback()),
        saved_mode_(builder->reducer_.current_speculation_mode()) {
    // Only set the current speculation feedback if speculation is allowed.
    SpeculationMode mode = MaglevGraphBuilder::GetSpeculationMode(
        builder_->broker(), feedback_source);
    if (mode != SpeculationMode::kDisallowSpeculation) {
      builder_->reducer_.set_current_speculation_feedback(feedback_source);
      builder_->reducer_.set_current_speculation_mode(mode);
    } else {
      builder->reducer_.set_current_speculation_feedback(
          compiler::FeedbackSource());
      builder_->reducer_.set_current_speculation_mode(
          SpeculationMode::kDisallowSpeculation);
    }
  }
  ~SaveCallSpeculationScope() {
    builder_->reducer_.set_current_speculation_feedback(saved_);
    builder_->reducer_.set_current_speculation_mode(saved_mode_);
  }

  const compiler::FeedbackSource& value() { return saved_; }

 private:
  MaglevGraphBuilder* builder_;
  compiler::FeedbackSource saved_;
  SpeculationMode saved_mode_;
};

// static
SpeculationMode MaglevGraphBuilder::GetSpeculationMode(
    compiler::JSHeapBroker* broker, compiler::FeedbackSource feedback_source) {
  if (!feedback_source.IsValid()) return SpeculationMode::kDisallowSpeculation;
  compiler::ProcessedFeedback const& processed_feedback =
      broker->GetFeedbackForCall(feedback_source);
  return processed_feedback.IsInsufficient()
             ? SpeculationMode::kDisallowSpeculation
             : processed_feedback.AsCall().speculation_mode();
}

MaglevGraphBuilder::LazyDeoptResultLocationScope::LazyDeoptResultLocationScope(
    MaglevGraphBuilder* builder, interpreter::Register result_location,
    int result_size)
    : builder_(builder),
      previous_(builder->lazy_deopt_result_location_scope_),
      result_location_(result_location),
      result_size_(result_size) {
  builder_->lazy_deopt_result_location_scope_ = this;
}

MaglevGraphBuilder::LazyDeoptResultLocationScope::
    ~LazyDeoptResultLocationScope() {
  builder_->lazy_deopt_result_location_scope_ = previous_;
}

class V8_NODISCARD MaglevGraphBuilder::MaglevSubGraphBuilder::LoopLabel {
 public:
  LoopLabel(const LoopLabel&) = delete;
  LoopLabel(LoopLabel&&) = delete;
  LoopLabel& operator=(const LoopLabel&) = delete;
  LoopLabel& operator=(LoopLabel&&) = delete;

  ~LoopLabel() {
    if (merge_state_ != nullptr) {
      // An early abort exited the subgraph before EndLoop was reached.
      DCHECK_NULL(sub_builder_->builder_->current_block());
      merge_state_->MergeDeadLoop(*sub_builder_->dummy_unit_);
    }
  }

 private:
  LoopLabel(MaglevSubGraphBuilder* sub_builder,
            LoopMergePointInterpreterFrameState* merge_state,
            BasicBlock* loop_header)
      : sub_builder_(sub_builder),
        merge_state_(merge_state),
        loop_header_(loop_header) {}

  friend class MaglevSubGraphBuilder;
  MaglevSubGraphBuilder* sub_builder_;
  LoopMergePointInterpreterFrameState* merge_state_ = nullptr;
  BasicBlock* loop_header_;
};

class MaglevGraphBuilder::MaglevSubGraphBuilder::BorrowParentKnownNodeAspects {
 public:
  explicit BorrowParentKnownNodeAspects(MaglevSubGraphBuilder* sub_builder)
      : sub_builder_(sub_builder) {
    sub_builder_->TakeKnownNodeAspectsFromParent();
  }
  ~BorrowParentKnownNodeAspects() {
    sub_builder_->MoveKnownNodeAspectsToParent();
  }

 private:
  MaglevSubGraphBuilder* sub_builder_;
};

BranchResult MaglevGraphBuilder::BytecodeBranchBuilder::FromBool(
    bool value) const {
  builder_->MarkBranchDeadAndJumpIfNeeded(ShouldJump(value));
  return BranchResult::kDefault;
}

ValueNode* MaglevGraphBuilder::BytecodeBranchBuilder::PatchedAccumulator(
    BranchType branch_type) const {
  if (specialization_mode_ == BranchSpecializationMode::kAlwaysBoolean) {
    return builder_->GetBooleanConstant(patch_->jump_type == branch_type);
  }
  if (patch_->jump_type == branch_type) {
    return builder_->GetRootConstant(patch_->root_index);
  }
  return patch_->node;
}

template <typename ControlNodeT, typename... Args>
BranchResult MaglevGraphBuilder::BytecodeBranchBuilder::Build(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  static_assert(IsConditionalControlNode(Node::opcode_of<ControlNodeT>));
  BasicBlockRef* jump_ref = &builder_->jump_targets_[jump_target_offset_];
  BasicBlockRef* fallthrough_ref =
      &builder_->jump_targets_[fallthrough_offset_];
  BasicBlockRef* true_target;
  BasicBlockRef* false_target;
  if (jump_type_ == BranchType::kBranchIfTrue) {
    true_target = jump_ref;
    false_target = fallthrough_ref;
  } else {
    DCHECK_EQ(jump_type_, BranchType::kBranchIfFalse);
    true_target = fallthrough_ref;
    false_target = jump_ref;
  }

  auto result = builder_->FinishBlock<ControlNodeT>(
      inputs, std::forward<Args>(args)..., true_target, false_target);
  if (!result) return BranchResult::kAbort;
  BasicBlock* block = *result;

  if (patch_ != nullptr && patch_->node == builder_->GetAccumulator()) {
    builder_->SetAccumulatorInBranch(
        PatchedAccumulator(BranchType::kBranchIfTrue));
    builder_->MergeIntoFrameState(block, jump_target_offset_);
    builder_->SetAccumulatorInBranch(
        PatchedAccumulator(BranchType::kBranchIfFalse));
    builder_->StartFallthroughBlock(fallthrough_offset_, block);
  } else {
    builder_->MergeIntoFrameState(block, jump_target_offset_);
    builder_->StartFallthroughBlock(fallthrough_offset_, block);
  }
  return BranchResult::kDefault;
}

MaglevGraphBuilder::MaglevSubGraphBuilder::MaglevSubGraphBuilder(
    MaglevGraphBuilder* builder, int variable_count)
    : Base(&builder->reducer(),
           MaglevCompilationUnit::NewDummy(builder->zone(),
                                           builder->compilation_unit(),
                                           variable_count, 0, 0)),
      builder_(builder) {
  // We need to set a context, since this is unconditional in the frame state,
  // so set it to the real context.
  variable_frame_.set(interpreter::Register::current_context(),
                      builder_->current_interpreter_frame().get(
                          interpreter::Register::current_context()));
  DCHECK_NULL(variable_frame_.known_node_aspects());
}

MaglevGraphBuilder::MaglevSubGraphBuilder::LoopLabel
MaglevGraphBuilder::MaglevSubGraphBuilder::BeginLoop(
    std::initializer_list<Variable*> loop_vars) {
  // Create fake liveness and loop info for the loop, with all given loop vars
  // set to be live and assigned inside the loop.
  compiler::BytecodeLivenessState* loop_header_liveness =
      builder_->zone()->New<compiler::BytecodeLivenessState>(
          dummy_unit_->register_count(), builder_->zone());
  compiler::LoopInfo* loop_info = builder_->zone()->New<compiler::LoopInfo>(
      -1, 0, kMaxInt, dummy_unit_->parameter_count(),
      dummy_unit_->register_count(), builder_->zone());
  for (Variable* var : loop_vars) {
    loop_header_liveness->MarkRegisterLive(var->pseudo_register_.index());
    loop_info->assignments().Add(var->pseudo_register_);
  }

  // Finish the current block, jumping (as a fallthrough) to the loop header.
  BasicBlockRef loop_header_ref;
  BasicBlock* loop_predecessor =
      builder_->FinishBlockNoAbort<Jump>({}, &loop_header_ref);

  // Create a state for the loop header, with two predecessors (the above jump
  // and the back edge), and initialise with the current state.
  LoopMergePointInterpreterFrameState* loop_state =
      MergePointInterpreterFrameState::NewForLoop(
          *dummy_unit_, builder_->is_inline(), builder_->graph(), 0, 2,
          loop_header_liveness, loop_info);

  {
    BorrowParentKnownNodeAspects borrow(this);
    loop_state->Merge(builder_->graph(), builder_->is_tracing(), *dummy_unit_,
                      variable_frame_, loop_predecessor,
                      builder_->GetCurrentScopeInfo());
  }

  // Start a new basic block for the loop.
  DCHECK_NULL(variable_frame_.known_node_aspects());
  variable_frame_.CopyFrom(*dummy_unit_, *loop_state);
  MoveKnownNodeAspectsToParent();

  builder_->ProcessMergePointPredecessors(*loop_state, loop_header_ref);
  builder_->StartNewBlock(nullptr, loop_state, loop_header_ref);

  return LoopLabel{this, loop_state, loop_header_ref.block_ptr()};
}

template <typename ControlNodeT, typename... Args>
ReduceResult MaglevGraphBuilder::MaglevSubGraphBuilder::GotoIfTrue(
    Label* true_target, std::initializer_list<ValueNode*> control_inputs,
    Args&&... args) {
  static_assert(IsConditionalControlNode(Node::opcode_of<ControlNodeT>));

  BasicBlockRef fallthrough_ref;

  // Pass through to FinishBlock, converting Labels to BasicBlockRefs and the
  // fallthrough label to the fallthrough ref.
  BasicBlock* block;
  GET_BLOCK_OR_ABORT(block, builder_->FinishBlock<ControlNodeT>(
                                control_inputs, std::forward<Args>(args)...,
                                &true_target->ref_, &fallthrough_ref));

  MergeIntoLabel(true_target, block);

  builder_->StartNewBlock(block, nullptr, fallthrough_ref);
  return ReduceResult::Done();
}

template <typename ControlNodeT, typename... Args>
ReduceResult MaglevGraphBuilder::MaglevSubGraphBuilder::GotoIfFalse(
    Label* false_target, std::initializer_list<ValueNode*> control_inputs,
    Args&&... args) {
  static_assert(IsConditionalControlNode(Node::opcode_of<ControlNodeT>));

  BasicBlockRef fallthrough_ref;

  // Pass through to FinishBlock, converting Labels to BasicBlockRefs and the
  // fallthrough label to the fallthrough ref.
  BasicBlock* block;
  GET_BLOCK_OR_ABORT(block, builder_->FinishBlock<ControlNodeT>(
                                control_inputs, std::forward<Args>(args)...,
                                &fallthrough_ref, &false_target->ref_));
  MergeIntoLabel(false_target, block);

  builder_->StartNewBlock(block, nullptr, fallthrough_ref);
  return ReduceResult::Done();
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::Goto(Label* label) {
  CHECK_NOT_NULL(builder_->current_block());
  BasicBlock* block = builder_->FinishBlockNoAbort<Jump>({}, &label->ref_);
  MergeIntoLabel(label, block);
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::MergeDeadInterpreterFrameState(
    Label* label, unsigned num) {
  DCHECK_NOT_NULL(label->merge_state_);
  label->merge_state_->MergeDead(*compilation_unit(), num);
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::EndLoop(LoopLabel* loop_label) {
  // Ensure EndLoop is called only once and disarm ~LoopLabel().
  LoopMergePointInterpreterFrameState* merge_state = loop_label->merge_state_;
  DCHECK_NOT_NULL(merge_state);
  loop_label->merge_state_ = nullptr;
  if (builder_->current_block() == nullptr) {
    merge_state->MergeDeadLoop(*dummy_unit_);
    return;
  }

  BasicBlock* block =
      builder_->FinishBlockNoAbort<JumpLoop>({}, loop_label->loop_header_);
  {
    BorrowParentKnownNodeAspects borrow(this);
    merge_state->MergeLoop(builder_->graph(), builder_->is_tracing(),
                           *dummy_unit_, variable_frame_, block);
  }
  block->set_predecessor_id(merge_state->predecessor_count() - 1);
}

template <typename FBody>
ReduceResult MaglevGraphBuilder::MaglevSubGraphBuilder::BuildLoop(
    std::initializer_list<Variable*> loop_vars, FBody&& body_fn) {
  Label loop_end(this, kMaxLoopExitPredecessors, loop_vars);
  LoopLabel loop_header = BeginLoop(loop_vars);
  MaybeReduceResult body_result = body_fn(&loop_end);
  CHECK(body_result.IsDone());
  DCHECK_EQ(body_result.IsDoneWithAbort(),
            builder_->current_block() == nullptr);
  EndLoop(&loop_header);
  return TrimPredecessorsAndBind(&loop_end);
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::Bind(Label* label) {
  DCHECK_NULL(builder_->current_block());
  CHECK_NOT_NULL(label->variable_merge_state_);

  DCHECK_NULL(variable_frame_.known_node_aspects());
  variable_frame_.CopyFrom(*dummy_unit_, *label->variable_merge_state_);

  if (label->ShouldTrackInterpreterFrameState()) {
    DCHECK_NOT_NULL(label->merge_state_);
    DCHECK_EQ(*label->future_bind_offset_,
              builder_->iterator_.current_offset());
    builder_->current_interpreter_frame_.CopyFrom(*compilation_unit(),
                                                  *label->merge_state_);
    builder_->SetCurrentScopeInfo(label->merge_state_->context_scope_info());
  }

  MoveKnownNodeAspectsToParent();

  CHECK_EQ(label->variable_merge_state_->predecessors_so_far(),
           label->predecessor_count_);
  if (label->ShouldTrackInterpreterFrameState()) {
    DCHECK_EQ(label->merge_state_->predecessors_so_far(),
              label->predecessor_count_);

    // The new block created below only points to label->variable_merge_state_.
    // Move the phis in label->merge_state_ into it, so that they get processed,
    // too.
    label->variable_merge_state_->TakePhisFrom(*label->merge_state_);
  }

  builder_->ProcessMergePointPredecessors(*label->variable_merge_state_,
                                          label->ref_);
  builder_->StartNewBlock(nullptr, label->variable_merge_state_, label->ref_);

  label->variable_merge_state_ = nullptr;
  label->merge_state_ = nullptr;
}

template <typename FCond, typename FTrue, typename FFalse>
ReduceResult Subgraph<MaglevGraphBuilder>::Branch(
    std::initializer_list<Variable*> vars, FCond cond, FTrue if_true,
    FFalse if_false) {
  Label else_branch(this, 1);
  MaglevReducer<MaglevGraphBuilder>::BranchBuilder builder(this, &else_branch);
  BranchResult branch_result = cond(builder);
  switch (branch_result) {
    case BranchResult::kAlwaysTrue:
      return if_true();
    case BranchResult::kAlwaysFalse:
      return if_false();
    case BranchResult::kAbort:
      return ReduceResult::DoneWithAbort();
    case BranchResult::kDefault:
      break;
  }
  Label done(this, 2, vars);
  MaybeReduceResult result_if_true = if_true();
  CHECK(result_if_true.IsDone());
  GotoOrTrim(&done);
  Bind(&else_branch);
  MaybeReduceResult result_if_false = if_false();
  CHECK(result_if_false.IsDone());
  if (result_if_true.IsDoneWithAbort() && result_if_false.IsDoneWithAbort()) {
    return ReduceResult::DoneWithAbort();
  }
  GotoOrTrim(&done);
  Bind(&done);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildInt32Max(ValueNode* a, ValueNode* b) {
  return reducer_.BuildInt32Max(a, b);
}

ReduceResult MaglevGraphBuilder::BuildInt32Min(ValueNode* a, ValueNode* b) {
  return reducer_.BuildInt32Min(a, b);
}

ReduceResult MaglevGraphBuilder::Select(
    base::FunctionRef<BranchResult(BranchBuilder&)> cond,
    base::FunctionRef<ReduceResult()> if_true,
    base::FunctionRef<ReduceResult()> if_false) {
  return reducer_.Select(cond, if_true, if_false);
}

// Known node aspects for the pseudo frame are null aside from when merging --
// before each merge, we should borrow the node aspects from the parent
// builder, and after each merge point, we should copy the node aspects back
// to the parent. This is so that the parent graph builder can update its own
// known node aspects without having to worry about this pseudo frame.
void MaglevGraphBuilder::MaglevSubGraphBuilder::
    TakeKnownNodeAspectsFromParent() {
  DCHECK_NULL(variable_frame_.known_node_aspects());
  variable_frame_.set_known_node_aspects(
      builder_->current_interpreter_frame_.TakeKnownNodeAspects());
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::MoveKnownNodeAspectsToParent() {
  DCHECK_NOT_NULL(variable_frame_.known_node_aspects());
  builder_->current_interpreter_frame_.set_known_node_aspects(
      variable_frame_.TakeKnownNodeAspects());
}

void MaglevGraphBuilder::MaglevSubGraphBuilder::MergeIntoLabel(
    Label* label, BasicBlock* predecessor) {
  if (label->variable_merge_state_ == nullptr) {
    // If there's no merge state, allocate a new one.
    DCHECK_NULL(label->merge_state_);
    {
      BorrowParentKnownNodeAspects borrow(this);
      label->variable_merge_state_ = MergePointInterpreterFrameState::New(
          *dummy_unit_, variable_frame_, 0, label->predecessor_count_,
          predecessor, label->variable_liveness_,
          builder_->GetCurrentScopeInfo());
    }
    if (label->ShouldTrackInterpreterFrameState()) {
      label->merge_state_ = MergePointInterpreterFrameState::New(
          *compilation_unit(), builder_->current_interpreter_frame_, 0,
          label->predecessor_count_, predecessor,
          builder_->GetInLivenessFor(*label->future_bind_offset_),
          builder_->GetCurrentScopeInfo());
    }

  } else {
    // If there already is a frame state, merge.
    CHECK_LT(label->variable_merge_state_->predecessors_so_far(),
             label->predecessor_count_);
    {
      BorrowParentKnownNodeAspects borrow(this);
      label->variable_merge_state_->Merge(
          builder_->graph(), builder_->is_tracing(), *dummy_unit_,
          variable_frame_, predecessor, builder_->GetCurrentScopeInfo());
    }
    if (label->ShouldTrackInterpreterFrameState()) {
      DCHECK_NOT_NULL(label->merge_state_);
      label->merge_state_->Merge(builder_->graph(), builder_->is_tracing(),
                                 *compilation_unit(),
                                 builder_->current_interpreter_frame_,
                                 predecessor, builder_->GetCurrentScopeInfo());
    }
  }
}

MaglevGraphBuilder::MaglevGraphBuilder(LocalIsolate* local_isolate,
                                       MaglevCompilationUnit* compilation_unit,
                                       Graph* graph,
                                       MaglevCallerDetails* caller_details)
    : reducer_(this, graph, compilation_unit),
      local_isolate_(local_isolate),
      compilation_unit_(compilation_unit),
      caller_details_(caller_details),
      flags_(compilation_unit->info()->flags()),
      graph_(graph),
      tracer_(graph->compilation_info()),
      bytecode_analysis_(
          bytecode().object(), zone(), compilation_unit->osr_offset(),
          /*analyze_liveness=*/true,
          /*analyze_function_assignments=*/caller_details == nullptr &&
              IsGeneratorFunction(
                  compilation_unit->shared_function_info().kind())),
      iterator_(bytecode().object()),
      source_position_iterator_(bytecode().SourcePositionTable(broker())),
      allow_loop_peeling_(v8_flags.maglev_loop_peeling),
      loop_effects_stack_(zone()),
      decremented_predecessor_offsets_(zone()),
      loop_headers_(bytecode().length() + 1, zone()),
      loop_headers_to_peel_(bytecode().length(), zone()),
      // Add an extra jump_target slot for the inline exit if needed.
      jump_targets_(zone()->AllocateArray<BasicBlockRef>(
          bytecode().length() + (is_inline() ? 1 : 0))),
      // Overallocate merge_states_ by one to allow always looking up the
      // next offset. This overallocated slot can also be used for the inline
      // exit when needed.
      merge_states_(bytecode().length() + 1, zone()),
      register_scope_infos_(*compilation_unit_),
      current_interpreter_frame_(
          *compilation_unit_,
          is_inline() ? std::move(caller_details->known_node_aspects)
                      : KnownNodeAspects::New(graph_->kna_pool())),
      is_turbolev_(compilation_unit->info()->is_turbolev()),
      entrypoint_(compilation_unit->is_osr()
                      ? bytecode_analysis_.osr_entry_point()
                      : 0),
      catch_block_stack_(zone()),
      unobserved_context_slot_stores_(zone()),
      dead_scope_infos_(zone()),
      is_resumable_function_(IsResumableFunction(
          compilation_unit_->shared_function_info().kind())) {
  if (is_resumable_function_) {
    AnalyzeResumableFunction();
  }
  if (V8_UNLIKELY(v8_flags.print_turbolev_inline_functions)) {
    current_inlining_tree_debug_info_ = zone()->New<InliningTreeDebugInfo>(
        zone(), compilation_unit->shared_function_info(), caller_details);
    if (is_inline()) {
      DCHECK_NOT_NULL(caller_details->parent_inlining_tree_debug_info);
      current_inlining_tree_debug_info_->budget =
          caller_details->is_eager_inline
              ? graph_->total_inlined_bytecode_size_small()
              : graph_->total_inlined_bytecode_size();
      current_inlining_tree_debug_info_->order =
          static_cast<int>(graph_->inlined_functions().size()) + 1;
      caller_details->parent_inlining_tree_debug_info->children.push_back(
          current_inlining_tree_debug_info_);
    } else {
      graph_->set_inlining_tree_debug_info(current_inlining_tree_debug_info_);
    }
  }
  // Default construct basic block refs.
  // TODO(leszeks): This could be a memset of nullptr to ..._jump_targets_.
  for (int i = 0; i < bytecode().length(); ++i) {
    new (&jump_targets_[i]) BasicBlockRef();
  }

  if (is_inline()) {
    DCHECK_NOT_NULL(caller_details);
    caller_details->CheckArgumentsAreUnwrapped();
    DCHECK_GT(compilation_unit->inlining_depth(), 0);
    // The allocation/initialisation logic here relies on inline_exit_offset
    // being the offset one past the end of the bytecode.
    DCHECK_EQ(inline_exit_offset(), bytecode().length());
    new (&jump_targets_[inline_exit_offset()]) BasicBlockRef();
    if (caller_details->loop_effects) {
      loop_effects_ = caller_details->loop_effects;
      loop_effects_stack_.push_back(loop_effects_);
    }
    unobserved_context_slot_stores_ =
        caller_details->unobserved_context_slot_stores;
  }

  CHECK_IMPLIES(compilation_unit_->is_osr(), graph_->is_osr());
  CHECK_EQ(compilation_unit_->info()->toplevel_osr_offset() !=
               BytecodeOffset::None(),
           graph_->is_osr());
  if (compilation_unit_->is_osr()) {
    CHECK(!is_inline());

    // Make sure that we're at a valid OSR entrypoint.
    //
    // This is also a defense-in-depth check to make sure that we're not
    // compiling invalid bytecode if the OSR offset is wrong (e.g. because it
    // belongs to different bytecode).
    //
    // OSR'ing into the middle of a loop is currently not supported. There
    // should not be any issue with OSR'ing outside of loops, just we currently
    // dont do it...
    interpreter::BytecodeArrayIterator it(bytecode().object());
    it.AdvanceTo(compilation_unit_->osr_offset().ToInt());
    CHECK(it.CurrentBytecodeIsValidOSREntry());
    CHECK_EQ(entrypoint_, it.GetJumpTargetOffset());

    iterator_.AdvanceTo(entrypoint_);

    TRACE("- Non-standard entrypoint @"
          << entrypoint_ << " by OSR from @"
          << compilation_unit_->osr_offset().ToInt());
  }
  CHECK_IMPLIES(!compilation_unit_->is_osr(), entrypoint_ == 0);

  CalculatePredecessorCounts();
}

void MaglevGraphBuilder::StartPrologue() {
  set_current_block(zone()->New<BasicBlock>(nullptr, zone()));
}

BasicBlock* MaglevGraphBuilder::EndPrologue() {
  BasicBlock* first_block;
  if (!is_inline() &&
      (v8_flags.maglev_hoist_osr_value_phi_untagging && graph_->is_osr())) {
    first_block =
        FinishBlockNoAbort<CheckpointedJump>({}, &jump_targets_[entrypoint_]);
  } else {
    first_block = FinishBlockNoAbort<Jump>({}, &jump_targets_[entrypoint_]);
  }
  MergeIntoFrameState(first_block, entrypoint_);
  return first_block;
}

void MaglevGraphBuilder::SetArgument(int i, ValueNode* value) {
  interpreter::Register reg = interpreter::Register::FromParameterIndex(i);
  current_interpreter_frame_.set(reg, value);
}

ValueNode* MaglevGraphBuilder::GetArgument(int i) {
  DCHECK_LT(i, parameter_count());
  interpreter::Register reg = interpreter::Register::FromParameterIndex(i);
  return current_interpreter_frame_.get(reg);
}

ValueNode* MaglevGraphBuilder::GetInlinedArgument(int i) {
  DCHECK(is_inline());
  DCHECK_LT(i, argument_count());
  return caller_details_->arguments[i];
}

void MaglevGraphBuilder::BuildRegisterFrameInitialization(
    ValueNode* context, ValueNode* closure, ValueNode* new_target) {
  if (closure == nullptr) {
    if (compilation_unit_->info()->specialize_to_function_context()) {
      compiler::JSFunctionRef function = compiler::MakeRefAssumeMemoryFence(
          broker(), broker()->CanonicalPersistentHandle(
                        compilation_unit_->info()->toplevel_function()));
      closure = GetConstant(function);
      context = GetConstant(function.context(broker()));
    }
  }

  auto InitializeRegister = [&](interpreter::Register reg,
                                ValueNode* value = nullptr,
                                NodeType type = NodeType::kUnknown) {
    auto* res = value
                    ? value
                    : AddNewNodeNoInputConversion<InitialValue>({}, reg, type);
    current_interpreter_frame_.set(reg, res);
    return res;
  };

  initial_context_ = InitializeRegister(
      interpreter::Register::current_context(), context, NodeType::kContext);
  InitializeRegister(interpreter::Register::function_closure(), closure,
                     NodeType::kJSFunction);

  if (compilation_unit_->is_osr()) {
    for (int i = 0; i < register_count(); i++) {
      graph_->osr_values().push_back(
          InitializeRegister(interpreter::Register(i))->Cast<InitialValue>());
    }
    return;
  }

  // TODO(leszeks): Don't emit if not needed.
  ValueNode* undefined_value = GetRootConstant(RootIndex::kUndefinedValue);
  for (int i = 0; i < register_count(); i++) {
    current_interpreter_frame_.set(interpreter::Register(i), undefined_value);
  }

  if (const auto target_or_generator_register =
          bytecode().incoming_new_target_or_generator_register();
      target_or_generator_register.is_valid()) {
    ValueNode* new_target_value =
        new_target ? new_target
                   : GetRegisterInput(kJavaScriptCallNewTargetRegister);
    current_interpreter_frame_.set(target_or_generator_register,
                                   new_target_value);
  }
}

void MaglevGraphBuilder::BuildMergeStates() {
  if (bytecode().handler_table_size() > 0) {
    HandlerTable table(*bytecode().object());
    for (uint32_t i = 0; i < table.NumberOfRangeEntries(); i++) {
      const int offset = table.GetRangeHandler(i);
      if (table.GetRangeStart(i) == table.GetRangeEnd(i)) continue;
      const bool was_used = table.HandlerWasUsed(i);
      const interpreter::Register context_reg(table.GetRangeData(i));
      const compiler::BytecodeLivenessState* liveness =
          GetInLivenessFor(offset);
      DCHECK_EQ(predecessor_count(offset), 0);
      DCHECK_NULL(merge_states_[offset]);
      TRACE("- Creating exception merge state at @"
            << offset << (was_used ? "" : " (never used)")
            << ", context register r" << context_reg.index());
      merge_states_[offset] = MergePointInterpreterFrameState::NewForCatchBlock(
          *compilation_unit_, liveness, offset, was_used, context_reg, graph_,
          {}, resumable_context_may_change_ ? nullptr : initial_context_);
    }
  }
}

namespace {

template <int index, interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper;

// Terminal cases
template <int index>
struct GetResultLocationAndSizeHelper<index> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    // TODO(leszeks): This should probably actually be "UNREACHABLE" but we have
    // lazy deopt info for interrupt budget updates at returns, not for actual
    // lazy deopts, but just for stack iteration purposes.
    return {interpreter::Register::invalid_value(), 0};
  }
  static bool HasOutputRegisterOperand() { return false; }
};

template <int index, interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper<index, interpreter::OperandType::kRegOut,
                                      operands...> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    // We shouldn't have any other output operands than this one.
    return {iterator.GetRegisterOperand(index), 1};
  }
  static bool HasOutputRegisterOperand() { return true; }
};

template <int index, interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper<
    index, interpreter::OperandType::kRegOutPair, operands...> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    // We shouldn't have any other output operands than this one.
    return {iterator.GetRegisterOperand(index), 2};
  }
  static bool HasOutputRegisterOperand() { return true; }
};

template <int index, interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper<
    index, interpreter::OperandType::kRegOutTriple, operands...> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    // We shouldn't have any other output operands than this one.
    DCHECK(!(GetResultLocationAndSizeHelper<
             index + 1, operands...>::HasOutputRegisterOperand()));
    return {iterator.GetRegisterOperand(index), 3};
  }
  static bool HasOutputRegisterOperand() { return true; }
};

// We don't support RegOutList for lazy deopts.
template <int index, interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper<
    index, interpreter::OperandType::kRegOutList, operands...> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    interpreter::RegisterList list = iterator.GetRegisterListOperand(index);
    if (list.register_count() == 0) {
      return {interpreter::Register::invalid_value(), 0};
    }
    return {list.first_register(), list.register_count()};
  }
  static bool HasOutputRegisterOperand() { return true; }
};

// Induction case.
template <int index, interpreter::OperandType operand,
          interpreter::OperandType... operands>
struct GetResultLocationAndSizeHelper<index, operand, operands...> {
  static std::pair<interpreter::Register, int> GetResultLocationAndSize(
      const interpreter::BytecodeArrayIterator& iterator) {
    return GetResultLocationAndSizeHelper<
        index + 1, operands...>::GetResultLocationAndSize(iterator);
  }
  static bool HasOutputRegisterOperand() {
    return GetResultLocationAndSizeHelper<
        index + 1, operands...>::HasOutputRegisterOperand();
  }
};

template <interpreter::Bytecode bytecode,
          interpreter::ImplicitRegisterUse implicit_use,
          interpreter::OperandType... operands>
std::pair<interpreter::Register, int> GetResultLocationAndSizeForBytecode(
    const interpreter::BytecodeArrayIterator& iterator) {
  // We don't support output registers for implicit registers.
  DCHECK(!interpreter::BytecodeOperands::WritesImplicitRegister(implicit_use));
  if (interpreter::BytecodeOperands::WritesAccumulator(implicit_use)) {
    // If we write the accumulator, we shouldn't also write an output register.
    DCHECK(!(GetResultLocationAndSizeHelper<
             0, operands...>::HasOutputRegisterOperand()));
    return {interpreter::Register::virtual_accumulator(), 1};
  }

  // Use template magic to output a the appropriate GetRegisterOperand call and
  // size for this bytecode.
  return GetResultLocationAndSizeHelper<
      0, operands...>::GetResultLocationAndSize(iterator);
}

}  // namespace

std::pair<interpreter::Register, int>
MaglevGraphBuilder::GetResultLocationAndSize() const {
  using Bytecode = interpreter::Bytecode;
  using OperandType = interpreter::OperandType;
  using ImplicitRegisterUse = interpreter::ImplicitRegisterUse;
  Bytecode bytecode = iterator_.current_bytecode();
  // TODO(leszeks): Only emit these cases for bytecodes we know can lazy deopt.
  switch (bytecode) {
#define CASE(Name, ...)                                           \
  case Bytecode::k##Name:                                         \
    return GetResultLocationAndSizeForBytecode<Bytecode::k##Name, \
                                               __VA_ARGS__>(iterator_);
    BYTECODE_LIST(CASE, CASE)
#undef CASE
  }
  UNREACHABLE();
}

#ifdef DEBUG
bool MaglevGraphBuilder::HasOutputRegister(interpreter::Register reg) const {
  interpreter::Bytecode bytecode = iterator_.current_bytecode();
  if (reg == interpreter::Register::virtual_accumulator()) {
    return interpreter::Bytecodes::WritesAccumulator(bytecode);
  }
  for (int i = 0; i < interpreter::Bytecodes::NumberOfOperands(bytecode); ++i) {
    if (interpreter::Bytecodes::IsRegisterOutputOperandType(
            interpreter::Bytecodes::GetOperandType(bytecode, i))) {
      interpreter::Register operand_reg = iterator_.GetRegisterOperand(i);
      int operand_range =
          base::checked_cast<int>(iterator_.GetRegisterOperandRange(i));
      if (base::IsInRange(reg.index(), operand_reg.index(),
                          operand_reg.index() + operand_range)) {
        return true;
      }
    }
  }
  return false;
}
#endif

DeoptFrame* MaglevGraphBuilder::AddInlinedArgumentsToDeoptFrame(
    DeoptFrame* deopt_frame, const MaglevCompilationUnit* unit,
    ValueNode* closure, base::Vector<ValueNode*> args) {
  // Only create InlinedArgumentsDeoptFrame if we have a mismatch between
  // formal parameter and arguments count.
  if (static_cast<int>(args.size()) != unit->parameter_count()) {
    deopt_frame = zone()->New<InlinedArgumentsDeoptFrame>(
        *unit, BytecodeOffset(iterator_.current_offset()), closure, args,
        deopt_frame);
  }
  return deopt_frame;
}

DeoptFrame* MaglevGraphBuilder::GetDeoptFrameForEagerCall(
    const MaglevCompilationUnit* unit, ValueNode* closure,
    base::Vector<ValueNode*> args) {
  // The parent resumes after the call, which is roughly equivalent to a lazy
  // deopt. Use the helper function directly so that we can mark the
  // accumulator as dead (since it'll be overwritten by this function's
  // return value anyway).
  // TODO(leszeks): This is true for our current set of
  // inlinings/continuations, but there might be cases in the future where it
  // isn't. We may need to store the relevant overwritten register in
  // LazyDeoptFrameScope.
  DCHECK(
      interpreter::Bytecodes::WritesAccumulator(iterator_.current_bytecode()) ||
      interpreter::Bytecodes::ClobbersAccumulator(
          iterator_.current_bytecode()));
  DeoptFrame* deopt_frame = GetDeoptFrameForLazyDeoptHelper(
      interpreter::Register::invalid_value(), 0,
      reducer_.current_lazy_deopt_scope(), true, false);
  return AddInlinedArgumentsToDeoptFrame(deopt_frame, unit, closure, args);
}

DeoptFrame* MaglevGraphBuilder::GetCallerDeoptFrame() {
  if (!is_inline()) return nullptr;
  return caller_details_->deopt_frame;
}

DeoptFrame* MaglevGraphBuilder::RecursivelyWrapDeoptFrameWithContinuations(
    const DeoptFrame& frame,
    const MaglevGraphBuilder::LazyDeoptFrameScope* parent_scope) {
  if (!parent_scope) {
    return zone()->New<DeoptFrame>(frame);
  }

  return zone()->New<DeoptFrame>(parent_scope->data(),
                                 RecursivelyWrapDeoptFrameWithContinuations(
                                     frame, parent_scope->parent()));
}

DeoptFrame* MaglevGraphBuilder::GetLatestCheckpointedFrame() {
  if (in_prologue_) {
    return GetDeoptFrameForEntryStackCheck();
  }
  if (!latest_checkpointed_frame_) {
    latest_checkpointed_frame_ = zone()->New<InterpretedDeoptFrame>(
        *compilation_unit_,
        zone()->New<CompactInterpreterFrameState>(
            *compilation_unit_, GetInLiveness(), current_interpreter_frame_),
        GetClosure(), BytecodeOffset(iterator_.current_offset()),
        GetCurrentSourcePosition(), GetCallerDeoptFrame());

    EagerDeoptFrameScope* deopt_scope = reducer_.current_eager_deopt_scope();
    if (deopt_scope != nullptr) {
      latest_checkpointed_frame_ = zone()->New<DeoptFrame>(
          deopt_scope->data(),
          RecursivelyWrapDeoptFrameWithContinuations(
              *latest_checkpointed_frame_, deopt_scope->parent()));
    }
  }
  return latest_checkpointed_frame_;
}

std::tuple<DeoptFrame*, interpreter::Register, int>
MaglevGraphBuilder::GetDeoptFrameForLazyDeopt(bool can_throw) {
  interpreter::Register result_location;
  int result_size;
  if (lazy_deopt_result_location_scope_) {
    result_location = lazy_deopt_result_location_scope_->result_location();
    result_size = lazy_deopt_result_location_scope_->result_size();
  } else {
    std::tie(result_location, result_size) = GetResultLocationAndSize();
  }
  DeoptFrame* top_frame = GetDeoptFrameForLazyDeoptHelper(
      result_location, result_size, reducer_.current_lazy_deopt_scope(), false,
      can_throw);
  if (top_frame->type() != DeoptFrame::FrameType::kInterpretedFrame) {
    // Deopt continuation builtins don't consider the result location or size
    // encoded in the deopt data; they behave like function calls and return
    // into the accumulator.
    return std::make_tuple(top_frame,
                           interpreter::Register::virtual_accumulator(), 1);
  }
  return std::make_tuple(top_frame, result_location, result_size);
}

DeoptFrame* MaglevGraphBuilder::GetDeoptFrameForLazyDeoptHelper(
    interpreter::Register result_location, int result_size,
    LazyDeoptFrameScope* scope, bool mark_accumulator_dead, bool can_throw) {
  if (scope == nullptr) {
    compiler::BytecodeLivenessState* liveness =
        zone()->New<compiler::BytecodeLivenessState>(*GetOutLiveness(), zone());
    // Remove result locations from liveness.
    if (result_location == interpreter::Register::virtual_accumulator()) {
      DCHECK_EQ(result_size, 1);
      liveness->MarkAccumulatorDead();
      mark_accumulator_dead = false;
    } else {
      DCHECK(!result_location.is_parameter());
      if (can_throw && IsInsideTryBlock()) {
        // Exception handlers reuse the frame-state of the lazy deopt, so if a
        // result register is live in the exception handler, keep it alive here.
        const compiler::BytecodeLivenessState* exception_handler_liveness =
            GetCatchBlockFrameState()->frame_state().liveness();
        for (int i = 0; i < result_size; i++) {
          if (!exception_handler_liveness->RegisterIsLive(
                  result_location.index() + i)) {
            liveness->MarkRegisterDead(result_location.index() + i);
          }
        }
      } else {
        for (int i = 0; i < result_size; i++) {
          liveness->MarkRegisterDead(result_location.index() + i);
        }
      }
    }
    // Explicitly drop the accumulator if needed.
    if (mark_accumulator_dead && liveness->AccumulatorIsLive()) {
      liveness->MarkAccumulatorDead();
    }

    // Exception handlers reuse the frame-state of the lazy deopt. Make sure
    // all exception handler registers are live in this liveness.
#ifdef DEBUG
    if (can_throw && IsInsideTryBlock()) {
      const compiler::BytecodeLivenessState* exception_handler_liveness =
          GetCatchBlockFrameState()->frame_state().liveness();
      for (int i = 0; i < register_count(); i++) {
        DCHECK_IMPLIES(exception_handler_liveness->RegisterIsLive(i),
                       liveness->RegisterIsLive(i));
      }
    }
#endif

    InterpretedDeoptFrame* ret = zone()->New<InterpretedDeoptFrame>(
        *compilation_unit_,
        zone()->New<CompactInterpreterFrameState>(*compilation_unit_, liveness,
                                                  current_interpreter_frame_),
        GetClosure(), BytecodeOffset(iterator_.current_offset()),
        GetCurrentSourcePosition(), GetCallerDeoptFrame());
    // Receiver and closure values have to be materialized, even if they don't
    // otherwise escape.
    if (Allocation* alloc =
            current_interpreter_frame_.get(interpreter::Register::receiver())
                ->UnwrapAliases()
                ->TryCast<Allocation>()) {
      alloc->ForceEscaping();
    }
    if (Allocation* alloc =
            ret->closure()->UnwrapAliases()->TryCast<Allocation>()) {
      alloc->ForceEscaping();
    }
    return ret;
  }

  // Currently only support builtin continuations for bytecodes that write to
  // the accumulator
  DCHECK(interpreter::Bytecodes::WritesOrClobbersAccumulator(
      iterator_.current_bytecode()));

  // Mark the accumulator dead in parent frames since we know that the
  // continuation will write it.
  return zone()->New<DeoptFrame>(
      scope->data(), GetDeoptFrameForLazyDeoptHelper(
                         result_location, result_size, scope->parent(),
                         scope->data().tag() ==
                             DeoptFrame::FrameType::kBuiltinContinuationFrame,
                         false));
}

InterpretedDeoptFrame* MaglevGraphBuilder::GetDeoptFrameForEntryStackCheck() {
  if (entry_stack_check_frame_) return entry_stack_check_frame_;
  DCHECK_EQ(iterator_.current_offset(), entrypoint_);
  DCHECK(!is_inline());

  // Neither closure nor receiver should be an Allocation at the entry
  // stack check.
  DCHECK(!GetClosure()->Is<Allocation>());
  DCHECK(!current_interpreter_frame_.get(interpreter::Register::receiver())
              ->Is<Allocation>());

  entry_stack_check_frame_ = zone()->New<InterpretedDeoptFrame>(
      *compilation_unit_,
      zone()->New<CompactInterpreterFrameState>(
          *compilation_unit_,
          GetInLivenessFor(graph_->is_osr() ? bailout_for_entrypoint() : 0),
          current_interpreter_frame_),
      GetClosure(), BytecodeOffset(bailout_for_entrypoint()),
      GetCurrentSourcePosition(), nullptr);

  return entry_stack_check_frame_;
}

ReduceResult MaglevGraphBuilder::GetSmiValue(
    ValueNode* value, UseReprHintRecording record_use_repr_hint) {
  return reducer_.GetSmiValue(value, record_use_repr_hint);
}

ReduceResult MaglevGraphBuilder::GetSmiValue(
    ReduceResult value_result, UseReprHintRecording record_use_repr_hint) {
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, value_result);
  return GetSmiValue(value, record_use_repr_hint);
}

ReduceResult MaglevGraphBuilder::GetInternalizedString(
    interpreter::Register reg) {
  ValueNode* node = current_interpreter_frame_.get(reg);
  NodeType old_type;
  RETURN_IF_CHECK_TYPE(
      CheckType(node, NodeType::kInternalizedString, &old_type), node);
  NodeInfo* known_info = GetOrCreateInfoFor(node);
  if (known_info->alternative().checked_value()) {
    node = known_info->alternative().checked_value();
    RETURN_IF_CHECK_TYPE(
        CheckType(node, NodeType::kInternalizedString, &old_type), node);
  }

  if (!NodeTypeIs(old_type, NodeType::kString)) {
    if (IsEmptyNodeType(IntersectType(old_type, NodeType::kString))) {
      return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kNotAString);
    }
    known_info->IntersectType(NodeType::kString);
  }

  // This node may unwrap ThinStrings.
  ValueNode* maybe_unwrapping_node;
  GET_VALUE_OR_ABORT(
      maybe_unwrapping_node,
      AddNewNode<CheckedInternalizedString>({node}, GetCheckType(old_type)));
  known_info->alternative().set_checked_value(maybe_unwrapping_node);

  current_interpreter_frame_.set(reg, maybe_unwrapping_node);
  return maybe_unwrapping_node;
}

ReduceResult MaglevGraphBuilder::GetTruncatedInt32ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  return reducer_.GetTruncatedInt32ForToNumber(value, assumed_input_type);
}

namespace {
int32_t ClampToUint8(int32_t value) {
  if (value < 0) return 0;
  if (value > 255) return 255;
  return value;
}
}  // namespace

ValueNode* MaglevGraphBuilder::GetUint8ClampedForToNumber(ValueNode* value) {
  switch (value->value_representation()) {
    case ValueRepresentation::kIntPtr:
      // This is not an efficient implementation, but this only happens in
      // corner cases.
      return AddNewNodeNoInputConversion<CheckedNumberOrOddballToUint8Clamped>(
          {AddNewNodeNoInputConversion<IntPtrToNumber>({value})});
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      if (SmiConstant* constant = value->TryCast<SmiConstant>()) {
        return GetInt32Constant(ClampToUint8(constant->value().value()));
      }
      const NodeInfo* info = known_node_aspects().TryGetInfoFor(value);
      if (info && info->alternative().int32()) {
        return AddNewNodeNoInputConversion<Int32ToUint8Clamped>(
            {info->alternative().int32()});
      }
      return AddNewNodeNoInputConversion<CheckedNumberOrOddballToUint8Clamped>(
          {value});
    }
    // HoleyFloat64 is treated like Float64. ToNumber of undefined is anyway a
    // NaN, so we'll simply truncate away the NaN-ness of the hole, and don't
    // need to do extra oddball checks (though we'll miss updating the
    // feedback).
    case ValueRepresentation::kHoleyFloat64:
      value = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({value});
      [[fallthrough]];
    case ValueRepresentation::kFloat64:
      // TODO(leszeks): Handle Float64Constant, which requires the correct
      // rounding for clamping.
      return AddNewNodeNoInputConversion<Float64ToUint8Clamped>({value});
    case ValueRepresentation::kInt32:
      if (auto constant = TryGetInt32Constant(value)) {
        return GetInt32Constant(ClampToUint8(*constant));
      }
      return AddNewNodeNoInputConversion<Int32ToUint8Clamped>({value});
    case ValueRepresentation::kUint32:
      return AddNewNodeNoInputConversion<Uint32ToUint8Clamped>({value});
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

namespace {
template <Operation kOperation>
struct NodeForOperationHelper;

#define NODE_FOR_OPERATION_HELPER(Name)               \
  template <>                                         \
  struct NodeForOperationHelper<Operation::k##Name> { \
    using generic_type = Generic##Name;               \
  };
OPERATION_LIST(NODE_FOR_OPERATION_HELPER)
#undef NODE_FOR_OPERATION_HELPER

template <Operation kOperation>
using GenericNodeForOperation =
    typename NodeForOperationHelper<kOperation>::generic_type;

// Bitwise operations reinterprets the numeric input as Int32 bits for a
// bitwise operation, which means we want to do slightly different conversions.
template <Operation kOperation>
consteval bool BinaryOperationIsBitwiseInt32() {
  switch (kOperation) {
    case Operation::kBitwiseNot:
    case Operation::kBitwiseAnd:
    case Operation::kBitwiseOr:
    case Operation::kBitwiseXor:
    case Operation::kShiftLeft:
    case Operation::kShiftRight:
    case Operation::kShiftRightLogical:
      return true;
    default:
      return false;
  }
}

}  // namespace

namespace {
template <Operation kOperation>
struct Int32NodeForHelper;
#define SPECIALIZATION(op, OpNode, ...)         \
  template <>                                   \
  struct Int32NodeForHelper<Operation::k##op> { \
    using type = OpNode;                        \
  };
MAP_UNARY_OPERATION_TO_INT32_NODE(SPECIALIZATION)
MAP_BINARY_OPERATION_TO_INT32_NODE(SPECIALIZATION)
#undef SPECIALIZATION

template <Operation kOperation>
using Int32NodeFor = typename Int32NodeForHelper<kOperation>::type;

template <Operation kOperation>
struct Float64NodeForHelper;
#define SPECIALIZATION(op, OpNode, ...)           \
  template <>                                     \
  struct Float64NodeForHelper<Operation::k##op> { \
    using type = OpNode;                          \
  };
MAP_OPERATION_TO_FLOAT64_NODE(SPECIALIZATION)
#undef SPECIALIZATION

template <Operation kOperation>
using Float64NodeFor = typename Float64NodeForHelper<kOperation>::type;
}  // namespace

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildGenericUnaryOperationNode() {
  ValueNode* value = GetAccumulator();
  return SetAccumulator(AddNewNode<GenericNodeForOperation<kOperation>>(
      {value}, compiler::EmbeddedFeedbackSource{
                   indirect_handle(iterator_.bytecode_array(), local_isolate()),
                   iterator_.GetEmbeddedFeedbackOffset(
                       kUnaryEmbeddedFeedbackOperandIndex)}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildGenericBinaryOperationNode() {
  ValueNode* left = LoadRegister(0);
  ValueNode* right = GetAccumulator();
  return SetAccumulator(AddNewNode<GenericNodeForOperation<kOperation>>(
      {left, right},
      compiler::EmbeddedFeedbackSource{
          indirect_handle(iterator_.bytecode_array(), local_isolate()),
          iterator_.GetEmbeddedFeedbackOffset(1)}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildGenericBinarySmiOperationNode() {
  ValueNode* left = GetAccumulator();
  int constant = iterator_.GetImmediateOperand(0);
  ValueNode* right = GetSmiConstant(constant);
  return SetAccumulator(AddNewNode<GenericNodeForOperation<kOperation>>(
      {left, right},
      compiler::EmbeddedFeedbackSource{
          indirect_handle(iterator_.bytecode_array(), local_isolate()),
          iterator_.GetEmbeddedFeedbackOffset(1)}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildInt32UnaryOperationNode() {
  // Use BuildTruncatingInt32BitwiseNotForToNumber with Smi input hint
  // for truncating operations.
  static_assert(!BinaryOperationIsBitwiseInt32<kOperation>());
  ValueNode* value = GetAccumulator();
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32UnaryOperation<kOperation>(value), SetAccumulator);
  using OpNodeT = Int32NodeFor<kOperation>;
  return SetAccumulator(AddNewNode<OpNodeT>({value}));
}

ReduceResult MaglevGraphBuilder::BuildTruncatingInt32BitwiseNotForToNumber(
    NodeType assumed_input_type) {
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, GetTruncatedInt32ForToNumber(
                 current_interpreter_frame_.accumulator(), assumed_input_type));
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32UnaryOperation<Operation::kBitwiseNot>(value),
      SetAccumulator);
  return SetAccumulator(AddNewNode<Int32BitwiseNot>({value}));
}

bool MaglevGraphBuilder::IsAccumulatorDeadOrUsedOnlyAsBoolean() const {
  if (!GetOutLiveness()->AccumulatorIsLive()) return true;

  interpreter::Bytecode next = iterator_.next_bytecode();
  bool is_to_boolean = next == interpreter::Bytecode::kToBoolean ||
                       next == interpreter::Bytecode::kToBooleanLogicalNot;
  bool is_jump_if_to_boolean = interpreter::Bytecodes::IsJumpIfToBoolean(next);
  if (!is_to_boolean && !is_jump_if_to_boolean) return false;

  int next_offset = iterator_.next_offset();
  if (IsOffsetAMergePoint(next_offset) || IsLoopHeader(next_offset)) {
    return false;
  }
  if (is_jump_if_to_boolean &&
      GetOutLivenessFor(next_offset)->AccumulatorIsLive()) {
    return false;
  }
  return true;
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildInt32BinaryOperationNode() {
  // Use BuildTruncatingInt32BinaryOperationNodeForToNumber with Smi input hint
  // for truncating operations.
  static_assert(!BinaryOperationIsBitwiseInt32<kOperation>());
  ValueNode* left = LoadRegister(0);
  ValueNode* right = GetAccumulator();
  if constexpr (kOperation == Operation::kModulus) {
    if (is_turbolev() && IsAccumulatorDeadOrUsedOnlyAsBoolean()) {
      return SetAccumulator(AddNewNode<Int32Modulus>({left, right}));
    }
  }
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32BinaryOperation<kOperation>(left, right),
      SetAccumulator);
  using OpNodeT = Int32NodeFor<kOperation>;
  return SetAccumulator(AddNewNode<OpNodeT>({left, right}));
}

template <Operation kOperation>
ReduceResult
MaglevGraphBuilder::BuildTruncatingInt32BinaryOperationNodeForToNumber(
    NodeType assumed_input_type) {
  static_assert(BinaryOperationIsBitwiseInt32<kOperation>());
  ValueNode* left;
  ValueNode* right;
  if (IsRegisterEqualToAccumulator(0)) {
    GET_VALUE_OR_ABORT(
        right,
        GetTruncatedInt32ForToNumber(
            current_interpreter_frame_.get(iterator_.GetRegisterOperand(0)),
            assumed_input_type));
    left = right;
  } else {
    GET_VALUE_OR_ABORT(
        left, GetTruncatedInt32ForToNumber(current_interpreter_frame_.get(
                                               iterator_.GetRegisterOperand(0)),
                                           assumed_input_type));
    GET_VALUE_OR_ABORT(right, GetTruncatedInt32ForToNumber(
                                  current_interpreter_frame_.accumulator(),
                                  assumed_input_type));
  }
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32BinaryOperation<kOperation>(left, right),
      SetAccumulator);
  return SetAccumulator(AddNewNode<Int32NodeFor<kOperation>>({left, right}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildInt32BinarySmiOperationNode() {
  // Truncating Int32 nodes treat their input as a signed int32 regardless
  // of whether it's really signed or not, so we allow Uint32 by loading a
  // TruncatedInt32 value.
  static_assert(!BinaryOperationIsBitwiseInt32<kOperation>());
  ValueNode* left = GetAccumulator();
  int32_t constant = iterator_.GetImmediateOperand(0);
  if constexpr (kOperation == Operation::kModulus) {
    if (is_turbolev() && IsAccumulatorDeadOrUsedOnlyAsBoolean()) {
      ValueNode* right = GetInt32Constant(constant);
      return SetAccumulator(AddNewNode<Int32Modulus>({left, right}));
    }
  }
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32BinaryOperation<kOperation>(left, constant),
      SetAccumulator);
  ValueNode* right = GetInt32Constant(constant);
  using OpNodeT = Int32NodeFor<kOperation>;
  return SetAccumulator(AddNewNode<OpNodeT>({left, right}));
}

template <Operation kOperation>
ReduceResult
MaglevGraphBuilder::BuildTruncatingInt32BinarySmiOperationNodeForToNumber(
    NodeType assumed_input_type) {
  static_assert(BinaryOperationIsBitwiseInt32<kOperation>());
  ValueNode* left;
  GET_VALUE_OR_ABORT(
      left, GetTruncatedInt32ForToNumber(
                current_interpreter_frame_.accumulator(), assumed_input_type));
  int32_t constant = iterator_.GetImmediateOperand(0);
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldInt32BinaryOperation<kOperation>(left, constant),
      SetAccumulator);
  ValueNode* right = GetInt32Constant(constant);
  return SetAccumulator(AddNewNode<Int32NodeFor<kOperation>>({left, right}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildFloat64BinarySmiOperationNodeForToNumber(
    NodeType assumed_input_type) {
  // TODO(v8:7700): Do constant identity folding. Make sure to normalize
  // HoleyFloat64 nodes if folded.
  ValueNode* left;
  GET_VALUE_OR_ABORT(left,
                     GetAccumulatorFloat64ForArithmetic(assumed_input_type));
  double constant = static_cast<double>(iterator_.GetImmediateOperand(0));
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldFloat64BinaryOperationForToNumber<kOperation>(
          assumed_input_type, left, constant),
      SetAccumulator);
  ValueNode* right = GetFloat64Constant(constant);
  return SetAccumulator(AddNewNode<Float64NodeFor<kOperation>>({left, right}));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildFloat64UnaryOperationNodeForToNumber(
    NodeType assumed_input_type) {
  // TODO(v8:7700): Do constant identity folding. Make sure to normalize
  // HoleyFloat64 nodes if folded.
  ValueNode* value;
  GET_VALUE_OR_ABORT(value,
                     GetAccumulatorFloat64ForArithmetic(assumed_input_type));
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldFloat64UnaryOperationForToNumber<kOperation>(
          assumed_input_type, value),
      SetAccumulator);
  switch (kOperation) {
    case Operation::kNegate:
      return SetAccumulator(AddNewNode<Float64Negate>({value}));
    case Operation::kIncrement:
      return SetAccumulator(
          AddNewNode<Float64Add>({value, GetFloat64Constant(1)}));
    case Operation::kDecrement:
      return SetAccumulator(
          AddNewNode<Float64Subtract>({value, GetFloat64Constant(1)}));
    default:
      UNREACHABLE();
  }
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::BuildFloat64BinaryOperationNodeForToNumber(
    NodeType assumed_input_type) {
  // TODO(v8:7700): Do constant identity folding. Make sure to normalize
  // HoleyFloat64 nodes if folded.
  ValueNode* left;
  GET_VALUE_OR_ABORT(left,
                     LoadRegisterFloat64ForArithmetic(0, assumed_input_type));
  ValueNode* right;
  GET_VALUE_OR_ABORT(right,
                     GetAccumulatorFloat64ForArithmetic(assumed_input_type));
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldFloat64BinaryOperationForToNumber<kOperation>(
          assumed_input_type, left, right),
      SetAccumulator);
  return SetAccumulator(AddNewNode<Float64NodeFor<kOperation>>({left, right}));
}

namespace {
NodeType BinopHintToAssumedInputType(BinaryOperationHint hint) {
  switch (hint) {
    case BinaryOperationHint::kSignedSmall:
      return NodeType::kSmi;
    case BinaryOperationHint::kSignedSmallInputs:
    case BinaryOperationHint::kAdditiveSafeInteger:
    case BinaryOperationHint::kNumber:
      return NodeType::kNumber;
    case BinaryOperationHint::kNumberOrOddball:
      return NodeType::kNumberOrOddball;
    case BinaryOperationHint::kNone:
    case BinaryOperationHint::kString:
    case BinaryOperationHint::kStringOrStringWrapper:
    case BinaryOperationHint::kBigInt:
    case BinaryOperationHint::kBigInt64:
    case BinaryOperationHint::kAny:
      UNREACHABLE();
  }
  UNREACHABLE();
}

// Operations for which a BigInt*NoThrow builtin exists, i.e. which can be
// lowered to a BigIntBinaryOperation node. Exponentiate has no such builtin and
// ShiftRightLogical always throws on BigInt, so both stay generic.
constexpr bool BigIntBinaryOperationHasBuiltin(Operation operation) {
  switch (operation) {
    case Operation::kAdd:
    case Operation::kSubtract:
    case Operation::kMultiply:
    case Operation::kDivide:
    case Operation::kModulus:
    case Operation::kBitwiseAnd:
    case Operation::kBitwiseOr:
    case Operation::kBitwiseXor:
    case Operation::kShiftLeft:
    case Operation::kShiftRight:
      return true;
    default:
      return false;
  }
}
}  // namespace

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::VisitUnaryOperation() {
  BinaryOperationHint feedback_hint =
      iterator_.GetEmbeddedOperationHint<BinaryOperationFeedback>();
  switch (feedback_hint) {
    case BinaryOperationHint::kNone:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForBinaryOperation);
    case BinaryOperationHint::kSignedSmall:
    case BinaryOperationHint::kSignedSmallInputs:
    case BinaryOperationHint::kAdditiveSafeInteger:
    case BinaryOperationHint::kNumber:
    case BinaryOperationHint::kNumberOrOddball: {
      auto assumed_input_type = BinopHintToAssumedInputType(feedback_hint);
      if constexpr (BinaryOperationIsBitwiseInt32<kOperation>()) {
        static_assert(kOperation == Operation::kBitwiseNot);
        return BuildTruncatingInt32BitwiseNotForToNumber(assumed_input_type);
      } else if (feedback_hint == BinaryOperationHint::kSignedSmall) {
        return BuildInt32UnaryOperationNode<kOperation>();
      }
      return BuildFloat64UnaryOperationNodeForToNumber<kOperation>(
          assumed_input_type);
      break;
    }
    case BinaryOperationHint::kBigInt:
    case BinaryOperationHint::kBigInt64:
      // Only negation has a dedicated BigInt builtin; increment, decrement and
      // bitwise-not stay generic.
      if constexpr (kOperation == Operation::kNegate) {
        ValueNode* value = GetAccumulator();
        RETURN_IF_ABORT(BuildCheckBigInt(value));
        return SetAccumulator(AddNewNode<BigIntNegate>({value}));
      }
      break;
    case BinaryOperationHint::kString:
    case BinaryOperationHint::kStringOrStringWrapper:
    case BinaryOperationHint::kAny:
      // Fallback to generic node.
      break;
  }
  return BuildGenericUnaryOperationNode<kOperation>();
}

ReduceResult MaglevGraphBuilder::BuildNewConsStringMap(ValueNode* left,
                                                       ValueNode* right) {
  struct Result {
    bool static_map;
    bool is_two_byte;
    // The result map if the other map is known to be one byte.
    ValueNode* result_map;
  };
  // If either is a two byte map, then the result is the kConsTwoByteStringMap.
  // If both are non-two byte maps, then the result is the
  // kConsOneByteStringMap.
  auto GetIsTwoByteAndMap = [&](ValueNode* input) -> Result {
    // Only use static constant nodes, not KnownNodeAspects `checked_value`
    // alternatives (`TryGetConstant<HeapObject>`): a string that was checked to
    // equal a constant has the same contents, but not necessarily the same map.
    if (auto maybe_constant = input->TryGetConstant(broker())) {
      bool two_byte = maybe_constant->map(broker()).IsTwoByteStringMap();
      return {true, two_byte,
              GetRootConstant(two_byte ? RootIndex::kConsTwoByteStringMap
                                       : RootIndex::kConsOneByteStringMap)};
    }
    switch (input->opcode()) {
      case Opcode::kNumberToString:
        return {true, false, GetRootConstant(RootIndex::kConsOneByteStringMap)};
      case Opcode::kAllocation: {
        VirtualObject* cons = input->Cast<Allocation>()->object();
        if (cons->object_type() != vobj::ObjectType::kConsString) break;
        ValueNode* map = cons->get(offsetof(HeapObject, map_));
        if (auto cons_map = TryGetConstant<Map>(map)) {
          return {true, cons_map->IsTwoByteStringMap(), map};
        }
        return {false, false, map};
      }
      default:
        break;
    }
    return {false, false, nullptr};
  };

  auto left_info = GetIsTwoByteAndMap(left);
  auto right_info = GetIsTwoByteAndMap(right);
  if (left_info.static_map) {
    if (left_info.is_two_byte) {
      return GetRootConstant(RootIndex::kConsTwoByteStringMap);
    }
    // If left is known non-twobyte, then the result only depends on right.
    if (right_info.static_map) {
      if (right_info.is_two_byte) {
        return GetRootConstant(RootIndex::kConsTwoByteStringMap);
      } else {
        return GetRootConstant(RootIndex::kConsOneByteStringMap);
      }
    }
    if (right_info.result_map) {
      return right_info.result_map;
    }
  } else if (left_info.result_map) {
    // Left is not constant, but we have a value for the map.
    // If right is known non-twobyte, then the result only depends on left.
    if (right_info.static_map && !right_info.is_two_byte) {
      return left_info.result_map;
    }
  }

  // Since ConsStringMap only cares about the two-byte-ness of its inputs we
  // might as well pass the result map instead if we have one.
  ValueNode* left_map = left_info.result_map;
  if (!left_map) {
    GET_VALUE_OR_ABORT(left_map, BuildLoadMap(left));
  }
  ValueNode* right_map = right_info.result_map;
  if (!right_map) {
    GET_VALUE_OR_ABORT(right_map, BuildLoadMap(right));
  }
  // Sort inputs for CSE. Move constants to the left since the instruction
  // reuses the lhs input.
  if (IsConstantNode(right_map->opcode()) ||
      (!IsConstantNode(left_map->opcode()) && left_map > right_map)) {
    std::swap(left_map, right_map);
  }
  // TODO(olivf): Evaluate if using maglev controlflow to select the map could
  // be faster here.
  return AddNewNode<ConsStringMap>({left_map, right_map});
}

namespace {
bool IsConsString(ValueNode* string) {
  if (auto alloc = string->TryCast<Allocation>()) {
    return alloc->object()->object_type() == vobj::ObjectType::kConsString;
  }
  return string->Is<NewConsString>();
}
}  // namespace

uint32_t MaglevGraphBuilder::StringLengthStaticLowerBound(ValueNode* string,
                                                          int max_depth) {
  string = string->UnwrapAliases();
  // Only use static constant nodes, not path-sensitive KnownNodeAspects
  // `checked_value` alternatives (`TryGetConstant<String>`), as the bound is
  // cached on `StringConcat` nodes across control-flow merges.
  if (auto maybe_constant = string->TryGetConstant(broker())) {
    if (maybe_constant->IsString()) {
      return maybe_constant->AsString().length();
    }
  }
  if (IsConsString(string)) {
    return ConsString::kMinLength;
  }
  switch (string->opcode()) {
    case Opcode::kNumberToString:
    case Opcode::kInt32ToString:
    case Opcode::kFloat64ToString:
    case Opcode::kSmiToString:
      return 1;
    case Opcode::kStringConcat:
      if (max_depth == 0) return 0;
      return string->Cast<StringConcat>()->MinLength([&]() {
        return StringLengthStaticLowerBound(string->input(0).node(),
                                            max_depth - 1) +
               StringLengthStaticLowerBound(string->input(1).node(),
                                            max_depth - 1);
      });
    case Opcode::kPhi: {
      // For the builder pattern where the inputs are cons strings, we will see
      // a phi from the Select that compares against the empty string. We
      // can refine the min_length by checking the phi strings. This might
      // help us elide the Select.
      if (max_depth == 0) return 0;
      auto phi = string->Cast<Phi>();
      if (phi->input_count() == 0 ||
          (phi->is_loop_phi() && phi->is_unmerged_loop_phi())) {
        return 0;
      }
      auto overall_min_length =
          StringLengthStaticLowerBound(phi->input(0).node(), max_depth - 1);
      for (int i = 1; i < phi->input_count(); ++i) {
        auto min =
            StringLengthStaticLowerBound(phi->input(i).node(), max_depth - 1);
        if (min < overall_min_length) {
          overall_min_length = min;
        }
      }
      return overall_min_length;
    }
    default:
      break;
  }
  return 0;
}

MaybeReduceResult MaglevGraphBuilder::TryBuildNewConsString(ValueNode* left,
                                                            ValueNode* right) {
  if (!v8_flags.maglev_cons_string_elision) {
    return ReduceResult::Fail();
  }

  DCHECK(NodeTypeIs(GetType(left), NodeType::kString));
  DCHECK(NodeTypeIs(GetType(right), NodeType::kString));

  size_t left_min_length = StringLengthStaticLowerBound(left);
  size_t right_min_length = StringLengthStaticLowerBound(right);

  // If the right hand side is a ConsString, then we can create a ConsString.
  // This doesn't work with the left hand side, since the right hand side of a
  // ConsString cannot be the empty string except when the left hand side is a
  // SeqString or External string.
  bool unconditionally =
      IsConsString(right) || (right_min_length > 0 && IsConsString(left));

  if (!unconditionally &&
      (left_min_length + right_min_length < ConsString::kMinLength)) {
    return ReduceResult::Fail();
  }

  // Check the string_length_protector since we need to bail on overflow.
  compiler::PropertyCellRef string_length_protector = MakeRef(
      broker(), broker()->isolate()->factory()->string_length_protector());
  string_length_protector.CacheAsProtector(broker());
  if (string_length_protector.value(broker()).AsSmi() !=
      Protectors::kProtectorValid) {
    return ReduceResult::Fail();
  }

  ValueNode* left_length;
  GET_VALUE_OR_ABORT(left_length, BuildLoadStringLength(left));
  if (TryGetInt32Constant(left_length) == 0) return right;

  ValueNode* right_length;
  GET_VALUE_OR_ABORT(right_length, BuildLoadStringLength(right));
  if (TryGetInt32Constant(right_length) == 0) return left;

  ValueNode* new_length;
  MaybeReduceResult folded =
      reducer_.TryFoldInt32BinaryOperation<Operation::kAdd>(left_length,
                                                            right_length);
  if (folded.HasValue()) {
    new_length = folded.value();
  } else {
    GET_VALUE_OR_ABORT(new_length, AddNewNode<Int32AddWithOverflow>(
                                       {left_length, right_length}));
  }

  RETURN_IF_ABORT(TryBuildCheckInt32Condition(
      new_length, GetInt32Constant(String::kMaxLength),
      AssertCondition::kUnsignedLessThanEqual,
      DeoptimizeReason::kStringTooLarge));

  auto BuildConsString = [&]() -> ReduceResult {
    if (is_turbolev()) {
      // TODO(dmercadier): This can be removed once the Turbolev
      // escape analysis can handle VirtualConsStrings.
      return AddNewNode<NewConsString>({new_length, left, right});
    }
    ValueNode* new_map;
    GET_VALUE_OR_ABORT(new_map, BuildNewConsStringMap(left, right));
    VirtualObject* cons_string =
        reducer_.CreateConsString(new_map, new_length, left, right);
    return reducer_.BuildInlinedAllocation(cons_string);
  };

  if (unconditionally) {
    return BuildConsString();
  }

  return Select(
      [&](BranchBuilder& builder) {
        if (left_min_length > 0) return BranchResult::kAlwaysFalse;
        return BuildBranchIfInt32Compare(builder, Operation::kEqual,
                                         left_length, GetInt32Constant(0));
      },
      [&] { return right; },
      [&] {
        return Select(
            [&](BranchBuilder& builder) {
              if (right_min_length > 0) return BranchResult::kAlwaysFalse;
              return BuildBranchIfInt32Compare(builder, Operation::kEqual,
                                               right_length,
                                               GetInt32Constant(0));
            },
            [&] { return left; }, [&] { return BuildConsString(); });
      });
}

ReduceResult MaglevGraphBuilder::BuildUnwrapStringWrapper(ValueNode* input) {
  DCHECK(NodeTypeIs(GetType(input), NodeType::kStringOrStringWrapper));
  if (NodeTypeIs(GetType(input), NodeType::kString)) return input;
  return AddNewNode<UnwrapStringWrapper>({input});
}

MaybeReduceResult MaglevGraphBuilder::TryBuildStringConcat(ValueNode* left,
                                                           ValueNode* right) {
  NodeType left_type = GetType(left);
  NodeType right_type = GetType(right);
  if (IsEmptyNodeType(left_type) || IsEmptyNodeType(right_type)) {
    // We must be in unreachable code.
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }

  bool left_is_string = NodeTypeIs(left_type, NodeType::kString);
  bool right_is_string = NodeTypeIs(right_type, NodeType::kString);

  if (!left_is_string && !right_is_string) {
    return MaybeReduceResult::Fail();
  }

  // Build the necessary ToString conversions.
  //
  // JSReceivers need special handling due to ToPrimitive in
  // https://tc39.es/ecma262/#sec-applystringornumericbinaryoperator
  // which uses preferredType NUMBER, unlike the same call in ToString, which
  // uses STRING. For now, pass these on to StringAddConvertLeft/Right builtins.
  // TODO(jgruber): consider inlining this instead, and properly converting
  // operands using `ToString(ToPrimitive(op))`.
  if (!left_is_string) {
    if (NodeTypeCanBe(left_type, NodeType::kJSReceiver)) {
      constexpr Builtin kTarget = Builtin::kStringAddConvertLeft;
      CallBuiltin* result = BuildCallBuiltin<kTarget>({left, right});
      SetAccumulator(result);
      return result;
    }
    GET_VALUE_OR_ABORT(left, BuildToString(left, ToString::kThrowOnSymbol));
  } else if (!right_is_string) {
    if (NodeTypeCanBe(right_type, NodeType::kJSReceiver)) {
      constexpr Builtin kTarget = Builtin::kStringAddConvertRight;
      CallBuiltin* result = BuildCallBuiltin<kTarget>({left, right});
      SetAccumulator(result);
      return result;
    }
    GET_VALUE_OR_ABORT(right, BuildToString(right, ToString::kThrowOnSymbol));
  }

  return BuildStringConcat(left, right);
}

ReduceResult MaglevGraphBuilder::BuildStringConcat(ValueNode* left,
                                                   ValueNode* right) {
  RETURN_IF_ABORT(BuildCheckString(left));
  RETURN_IF_ABORT(BuildCheckString(right));
  PROCESS_AND_RETURN_IF_DONE(reducer_.TryFoldStringConcat(left, right),
                             SetAccumulator);
  PROCESS_AND_RETURN_IF_DONE(TryBuildNewConsString(left, right),
                             SetAccumulator);
  return SetAccumulator(AddNewNode<StringConcat>({left, right}));
}

ReduceResult MaglevGraphBuilder::BuildFloat64SpeculateSafeAdd(
    ValueNode* left, ValueNode* right) {
  DCHECK(flags_.can_speculative_additive_safe_int);
  PROCESS_AND_RETURN_IF_DONE(
      reducer_.TryFoldFloat64BinaryOperationForToNumber<Operation::kAdd>(
          NodeType::kNumber, left, right),
      SetAccumulator);
  ReduceResult result = AddNewNode<Float64SpeculateSafeAdd>({left, right});
  if (result.IsDoneWithValue()) {
    result.value()->set_can_truncate_to_int32(true);
  }
  return SetAccumulator(result);
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::VisitBinaryOperation() {
  BinaryOperationHint feedback_hint =
      iterator_.GetEmbeddedOperationHint<BinaryOperationFeedback>();
  switch (feedback_hint) {
    case BinaryOperationHint::kNone:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForBinaryOperation);
    case BinaryOperationHint::kAdditiveSafeInteger:
      if (flags_.can_speculative_additive_safe_int) {
        DCHECK_EQ(kOperation, Operation::kAdd);
        ValueNode* left;
        GET_VALUE_OR_ABORT(
            left, LoadRegisterFloat64ForToNumber(0, NodeType::kNumber));
        ValueNode* right;
        GET_VALUE_OR_ABORT(right,
                           GetAccumulatorFloat64ForToNumber(NodeType::kNumber));
        return BuildFloat64SpeculateSafeAdd(left, right);
      }
      [[fallthrough]];
    case BinaryOperationHint::kSignedSmall:
    case BinaryOperationHint::kSignedSmallInputs:
    case BinaryOperationHint::kNumber:
    case BinaryOperationHint::kNumberOrOddball: {
      NodeType assumed_input_type = BinopHintToAssumedInputType(feedback_hint);
      if constexpr (BinaryOperationIsBitwiseInt32<kOperation>()) {
        return BuildTruncatingInt32BinaryOperationNodeForToNumber<kOperation>(
            assumed_input_type);
      } else if (feedback_hint == BinaryOperationHint::kSignedSmall) {
        if constexpr (kOperation == Operation::kExponentiate) {
          // Exponentiate never updates the feedback to be a Smi.
          UNREACHABLE();
        } else {
          return BuildInt32BinaryOperationNode<kOperation>();
        }
      } else {
        return BuildFloat64BinaryOperationNodeForToNumber<kOperation>(
            assumed_input_type);
      }
      break;
    }
    case BinaryOperationHint::kString:
      if constexpr (kOperation == Operation::kAdd) {
        ValueNode* left = LoadRegister(0);
        ValueNode* right = GetAccumulator();
        return BuildStringConcat(left, right);
      }
      break;
    case BinaryOperationHint::kStringOrStringWrapper:
      if constexpr (kOperation == Operation::kAdd) {
        if (broker()
                ->dependencies()
                ->DependOnStringWrapperToPrimitiveProtector()) {
          ValueNode* left = LoadRegister(0);
          ValueNode* right = GetAccumulator();
          RETURN_IF_ABORT(BuildCheckStringOrStringWrapper(left));
          RETURN_IF_ABORT(BuildCheckStringOrStringWrapper(right));
          GET_VALUE_OR_ABORT(left, BuildUnwrapStringWrapper(left));
          GET_VALUE_OR_ABORT(right, BuildUnwrapStringWrapper(right));
          return BuildStringConcat(left, right);
        }
      }
      // Fallback to generic node.
      break;
    case BinaryOperationHint::kBigInt:
    case BinaryOperationHint::kBigInt64:
      // TODO(jgruber): Specialize kBigInt64 with Int64 arithmetic instead of
      // sharing the arbitrary-precision BigInt path.
      if constexpr (BigIntBinaryOperationHasBuiltin(kOperation)) {
        ValueNode* left = LoadRegister(0);
        ValueNode* right = GetAccumulator();
        RETURN_IF_ABORT(BuildCheckBigInt(left));
        RETURN_IF_ABORT(BuildCheckBigInt(right));
        return SetAccumulator(
            AddNewNode<BigIntBinaryOperation>({left, right}, kOperation));
      }
      break;
    case BinaryOperationHint::kAny:
      // Fallback to generic node.
      break;
  }

  if constexpr (kOperation == Operation::kAdd) {
    // Since feedback describes both operands, it is only set to a value if
    // both operands fulfill the condition (e.g. if both are strings).
    // But we can do better for strings, since only one operand must be a
    // string to result in a string-add operation.
    DCHECK_NE(feedback_hint, BinaryOperationHint::kString);
    ValueNode* left = LoadRegister(0);
    ValueNode* right = GetAccumulator();
    RETURN_IF_DONE(TryBuildStringConcat(left, right));
  }

  return BuildGenericBinaryOperationNode<kOperation>();
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::VisitBinarySmiOperation() {
  BinaryOperationHint feedback_hint =
      iterator_.GetEmbeddedOperationHint<BinaryOperationFeedback>();
  switch (feedback_hint) {
    case BinaryOperationHint::kNone:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForBinaryOperation);
    case BinaryOperationHint::kAdditiveSafeInteger:
      if (flags_.can_speculative_additive_safe_int) {
        DCHECK_EQ(kOperation, Operation::kAdd);
        ValueNode* left;
        GET_VALUE_OR_ABORT(left,
                           GetAccumulatorFloat64ForToNumber(NodeType::kNumber));
        double constant = static_cast<double>(iterator_.GetImmediateOperand(0));
        return BuildFloat64SpeculateSafeAdd(left, GetFloat64Constant(constant));
      }
      [[fallthrough]];
    case BinaryOperationHint::kSignedSmall:
    case BinaryOperationHint::kSignedSmallInputs:
    case BinaryOperationHint::kNumber:
    case BinaryOperationHint::kNumberOrOddball: {
      NodeType assumed_input_type = BinopHintToAssumedInputType(feedback_hint);
      if constexpr (BinaryOperationIsBitwiseInt32<kOperation>()) {
        return BuildTruncatingInt32BinarySmiOperationNodeForToNumber<
            kOperation>(assumed_input_type);
      } else if (feedback_hint == BinaryOperationHint::kSignedSmall) {
        if constexpr (kOperation == Operation::kExponentiate) {
          // Exponentiate never updates the feedback to be a Smi.
          UNREACHABLE();
        } else {
          return BuildInt32BinarySmiOperationNode<kOperation>();
        }
      } else {
        return BuildFloat64BinarySmiOperationNodeForToNumber<kOperation>(
            assumed_input_type);
      }
      break;
    }
    case BinaryOperationHint::kString:
    case BinaryOperationHint::kStringOrStringWrapper:
    case BinaryOperationHint::kBigInt:
    case BinaryOperationHint::kBigInt64:
    case BinaryOperationHint::kAny:
      // Fallback to generic node.
      break;
  }
  return BuildGenericBinarySmiOperationNode<kOperation>();
}

template <Operation kOperation, typename type>
bool OperationValue(type left, type right) {
  switch (kOperation) {
    case Operation::kEqual:
    case Operation::kStrictEqual:
      return left == right;
    case Operation::kLessThan:
      return left < right;
    case Operation::kLessThanOrEqual:
      return left <= right;
    case Operation::kGreaterThan:
      return left > right;
    case Operation::kGreaterThanOrEqual:
      return left >= right;
  }
  UNREACHABLE();
}

template <Operation kOperation>
MaybeReduceResult MaglevGraphBuilder::TryReduceCompareEqualAgainstConstant() {
  if (kOperation != Operation::kStrictEqual &&
      kOperation != Operation::kEqual) {
    return {};
  }

  ValueNode* left = LoadRegister(0);
  ValueNode* right = GetAccumulator();

  ValueNode* other = right;
  compiler::OptionalHeapObjectRef maybe_constant =
      TryGetConstant<HeapObject>(left);
  if (!maybe_constant) {
    maybe_constant = TryGetConstant<HeapObject>(right);
    other = left;
  }
  if (!maybe_constant) return {};

  bool is_boolean;
  CHECK_TYPE_OR_ABORT(is_boolean, CheckType(other, NodeType::kBoolean));
  if (is_boolean) {
    auto CompareOtherWith = [&](bool constant) {
      compiler::OptionalHeapObjectRef const_other =
          TryGetConstant<HeapObject>(other);
      if (const_other) {
        auto bool_other = const_other->TryGetBooleanValue(broker());
        if (bool_other.has_value()) {
          SetAccumulator(GetBooleanConstant(constant == *bool_other));
          return ReduceResult::Done();
        }
      }
      if (constant) {
        SetAccumulator(other);
        return ReduceResult::Done();
      } else {
        return SetAccumulator(BuildLogicalNot(other));
      }
    };

    if (maybe_constant.equals(broker_->true_value())) {
      return CompareOtherWith(true);
    } else if (maybe_constant.equals(broker_->false_value())) {
      return CompareOtherWith(false);
    } else if (kOperation == Operation::kEqual) {
      // For `bool == num` we can convert the actual comparison `ToNumber(bool)
      // == num` into `(num == 1) ? bool : ((num == 0) ? !bool : false)`,
      std::optional<double> val = {};
      if (maybe_constant.value().IsSmi()) {
        val = maybe_constant.value().AsSmi();
      } else if (maybe_constant.value().IsHeapNumber()) {
        val = maybe_constant.value().AsHeapNumber().value();
      }
      if (val) {
        if (*val == 0) {
          return CompareOtherWith(false);
        } else if (*val == 1) {
          return CompareOtherWith(true);
        } else {
          // The constant number is neither equal to `ToNumber(true)` nor
          // `ToNumber(false)`.
          SetAccumulator(GetBooleanConstant(false));
          return ReduceResult::Done();
        }
      }
    }
  }

  if (kOperation != Operation::kStrictEqual) return {};

  InstanceType type = maybe_constant.value().map(broker()).instance_type();
  if (!InstanceTypeChecker::IsReferenceComparable(type)) {
    return {};
  }

  // If the constant is the undefined value, we can compare it
  // against holey floats.
  if (maybe_constant->IsUndefined() && other->is_holey_float64()) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    SetAccumulator(
        AddNewNodeNoInputConversion<HoleyFloat64IsUndefinedOrHole>({other}));
#else
    SetAccumulator(AddNewNodeNoInputConversion<HoleyFloat64IsHole>({other}));
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
      return ReduceResult::Done();
  }

  if (!left->is_tagged() || !right->is_tagged()) {
    SetAccumulator(GetBooleanConstant(false));
    return ReduceResult::Done();
  }
  return SetAccumulator(BuildTaggedEqual(left, right));
}

template <Operation kOperation>
ReduceResult MaglevGraphBuilder::VisitCompareOperation() {
  RETURN_IF_DONE(TryReduceCompareEqualAgainstConstant<kOperation>());

  // Compare opcodes are not always commutative. We sort the ones which are for
  // better CSE coverage.
  auto SortCommute = [](ValueNode*& left, ValueNode*& right) {
    if (!v8_flags.maglev_cse) return;
    if (kOperation != Operation::kEqual &&
        kOperation != Operation::kStrictEqual) {
      return;
    }
    if (left > right) {
      std::swap(left, right);
    }
  };

  auto TryConstantFoldInt32 = [&](ValueNode* left, ValueNode* right) {
    if (left->Is<Int32Constant>() && right->Is<Int32Constant>()) {
      int left_value = left->Cast<Int32Constant>()->value();
      int right_value = right->Cast<Int32Constant>()->value();
      SetAccumulator(GetBooleanConstant(
          OperationValue<kOperation>(left_value, right_value)));
      return true;
    }
    return false;
  };

  auto TryConstantFoldUint32ComparedToZero = [&](ValueNode* left,
                                                 ValueNode* right) {
    if (left->is_uint32()) {
      auto right_constant = TryGetInt32Constant(right);
      if ((right_constant && *right_constant <= 0)) {
        if (kOperation == Operation::kGreaterThanOrEqual) {
          SetAccumulator(GetBooleanConstant(true));
          return true;
        } else if (kOperation == Operation::kLessThan) {
          SetAccumulator(GetBooleanConstant(false));
          return true;
        }
      }
    }
    return false;
  };

  auto TryConstantFoldEqual = [&](ValueNode* left, ValueNode* right) {
    if (left == right) {
      SetAccumulator(
          GetBooleanConstant(kOperation == Operation::kEqual ||
                             kOperation == Operation::kStrictEqual ||
                             kOperation == Operation::kLessThanOrEqual ||
                             kOperation == Operation::kGreaterThanOrEqual));
      return true;
    }
    return false;
  };

  auto BothAreNumbers = [&]() -> CheckTypeResult {
    auto IsNumber = [&](ValueNode* value) -> CheckTypeResult {
      ValueRepresentation rep = value->value_representation();
      switch (rep) {
        case ValueRepresentation::kInt32:
        case ValueRepresentation::kUint32:
        case ValueRepresentation::kFloat64:
          return CheckTypeResult::kTrue;
        default:
          break;
      }
      return CheckType(value, NodeType::kNumber);
    };
    CheckTypeResult left_res = IsNumber(LoadRegister(0));
    if (left_res != CheckTypeResult::kTrue) return left_res;
    return IsNumber(GetAccumulator());
  };

  auto GetAssumedInputType = [](CompareOperationHint hint) {
    switch (hint) {
      case CompareOperationHint::kNumber:
        return NodeType::kNumber;
      case CompareOperationHint::kNumberOrBoolean:
        return NodeType::kNumberOrBoolean;
      case CompareOperationHint::kNumberOrOddball:
        return NodeType::kNumberOrOddball;
      default:
        UNREACHABLE();
    }
  };

  auto BuildCheckOneOperandForStrictEqual =
      [&](ValueNode* left, ValueNode* right, NodeType target_type,
          auto build_check) -> ReduceResult {
    // For strict equality on reference-equality types (Symbol, JSReceiver,
    // null, undefined), checking one operand is sufficient because such a
    // value can only strictly equal another value with the exact same tagged
    // pointer. If either operand is already known to have `target_type`, emit
    // zero checks; if `left` cannot have `target_type`, check `right` instead
    // of emitting an unconditional deopt on `left`.
    NodeType left_type;
    bool left_has_type;
    CHECK_TYPE_OR_ABORT(left_has_type,
                        CheckType(left, target_type, &left_type));
    if (!left_has_type) {
      bool right_has_type;
      CHECK_TYPE_OR_ABORT(right_has_type, CheckType(right, target_type));
      if (!right_has_type) {
        ValueNode* to_check =
            NodeTypeCanBe(left_type, target_type) ? left : right;
        RETURN_IF_ABORT((this->*build_check)(to_check));
      }
    }
    return ReduceResult::Done();
  };

  CompareOperationHint hint =
      iterator_.GetEmbeddedOperationHint<CompareOperationFeedback>();

  switch (hint) {
    case CompareOperationHint::kNone:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForCompareOperation);

    case CompareOperationHint::kSignedSmall: {
      // TODO(victorgomes): Add a smart equality operator, that compares for
      // constants in different representations.
      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      if (TryConstantFoldUint32ComparedToZero(left, right)) {
        return ReduceResult::Done();
      }
      GET_VALUE_OR_ABORT(left, GetInt32(left));
      GET_VALUE_OR_ABORT(right, GetInt32(right));
      if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
      if (TryConstantFoldInt32(left, right)) return ReduceResult::Done();
      SortCommute(left, right);
      SetAccumulator(
          AddNewNodeNoInputConversion<Int32Compare>({left, right}, kOperation));
      return ReduceResult::Done();
    }
    case CompareOperationHint::kNumberOrOddball:
      // Equality and strict equality don't perform ToNumber conversions on
      // Oddballs.
      if (kOperation == Operation::kEqual ||
          kOperation == Operation::kStrictEqual) {
        bool both_numbers;
        CHECK_TYPE_OR_ABORT(both_numbers, BothAreNumbers());
        if (!both_numbers) break;
      }
      [[fallthrough]];
    case CompareOperationHint::kNumberOrBoolean:
      if (kOperation == Operation::kStrictEqual) {
        bool both_numbers;
        CHECK_TYPE_OR_ABORT(both_numbers, BothAreNumbers());
        if (!both_numbers) break;
      }
      [[fallthrough]];
    case CompareOperationHint::kNumber: {
      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      if (left->is_int32() && right->is_int32()) {
        if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
        if (TryConstantFoldInt32(left, right)) return ReduceResult::Done();
        SortCommute(left, right);
        SetAccumulator(AddNewNodeNoInputConversion<Int32Compare>({left, right},
                                                                 kOperation));
        return ReduceResult::Done();
      }
      if (TryConstantFoldUint32ComparedToZero(left, right)) {
        return ReduceResult::Done();
      }
      if (left->is_uint32() && right->is_uint32()) {
        if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
        if (auto folded = reducer_.TryFoldUint32CompareOperation(kOperation,
                                                                 left, right)) {
          SetAccumulator(GetBooleanConstant(*folded));
          return ReduceResult::Done();
        }
        SortCommute(left, right);
        SetAccumulator(AddNewNodeNoInputConversion<Uint32Compare>({left, right},
                                                                  kOperation));
        return ReduceResult::Done();
      }
      auto assumed_input_type = GetAssumedInputType(hint);
      GET_VALUE_OR_ABORT(left, GetFloat64ForToNumber(left, assumed_input_type));
      GET_VALUE_OR_ABORT(right,
                         GetFloat64ForToNumber(right, assumed_input_type));
      if (left->Is<Float64Constant>() && right->Is<Float64Constant>()) {
        double left_value = left->Cast<Float64Constant>()->value().get_scalar();
        double right_value =
            right->Cast<Float64Constant>()->value().get_scalar();
        SetAccumulator(GetBooleanConstant(
            OperationValue<kOperation>(left_value, right_value)));
        return ReduceResult::Done();
      }
      SortCommute(left, right);
      SetAccumulator(AddNewNodeNoInputConversion<Float64Compare>({left, right},
                                                                 kOperation));
      return ReduceResult::Done();
    }
    case CompareOperationHint::kInternalizedString: {
      DCHECK(kOperation == Operation::kEqual ||
             kOperation == Operation::kStrictEqual);
      ValueNode *left, *right;
      if (IsRegisterEqualToAccumulator(0)) {
        GET_VALUE_OR_ABORT(
            left, GetInternalizedString(iterator_.GetRegisterOperand(0)));
        right = left;
        SetAccumulator(GetRootConstant(RootIndex::kTrueValue));
        return ReduceResult::Done();
      }
      GET_VALUE_OR_ABORT(
          left, GetInternalizedString(iterator_.GetRegisterOperand(0)));
      GET_VALUE_OR_ABORT(
          right,
          GetInternalizedString(interpreter::Register::virtual_accumulator()));
      if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
      return SetAccumulator(BuildTaggedEqual(left, right));
    }
    case CompareOperationHint::kSymbol: {
      DCHECK(kOperation == Operation::kEqual ||
             kOperation == Operation::kStrictEqual);

      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      if (kOperation == Operation::kStrictEqual) {
        RETURN_IF_ABORT(BuildCheckOneOperandForStrictEqual(
            left, right, NodeType::kSymbol,
            &MaglevGraphBuilder::BuildCheckSymbol));
      } else {
        RETURN_IF_ABORT(BuildCheckSymbol(left));
        RETURN_IF_ABORT(BuildCheckSymbol(right));
      }
      if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
      return SetAccumulator(BuildTaggedEqual(left, right));
    }
    case CompareOperationHint::kString: {
      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      RETURN_IF_ABORT(BuildCheckString(left));
      RETURN_IF_ABORT(BuildCheckString(right));

      ReduceResult result = ReduceResult::Done();
      if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
      switch (kOperation) {
        case Operation::kEqual:
        case Operation::kStrictEqual: {
          result = AddNewNode<StringEqual>({left, right},
                                           StringEqualInputMode::kOnlyStrings);
          break;
        }
        case Operation::kLessThan:
          result = BuildCallBuiltinWithTaggedInputs<Builtin::kStringLessThan>(
              {left, right});
          break;
        case Operation::kLessThanOrEqual:
          result =
              BuildCallBuiltinWithTaggedInputs<Builtin::kStringLessThanOrEqual>(
                  {left, right});
          break;
        case Operation::kGreaterThan:
          result =
              BuildCallBuiltinWithTaggedInputs<Builtin::kStringGreaterThan>(
                  {left, right});
          break;
        case Operation::kGreaterThanOrEqual:
          result = BuildCallBuiltinWithTaggedInputs<
              Builtin::kStringGreaterThanOrEqual>({left, right});
          break;
      }

      return SetAccumulator(result);
    }
    case CompareOperationHint::kStringOrOddball: {
      if (kOperation == Operation::kStrictEqual) {
        ValueNode* left = LoadRegister(0);
        ValueNode* right = GetAccumulator();
        RETURN_IF_ABORT(BuildCheckStringOrOddball(left));
        RETURN_IF_ABORT(BuildCheckStringOrOddball(right));

        if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();

        // TODO(marja): If one of the sides is constant, we can generate better
        // code (e.g., don't need to check its type at run time).

        return SetAccumulator(AddNewNode<StringEqual>(
            {left, right}, StringEqualInputMode::kStringsOrOddballs));
      }
      break;
    }
    case CompareOperationHint::kBigInt64:
    case CompareOperationHint::kBigInt: {
      // TODO(jgruber): Specialize kBigInt64 with Int64 comparisons instead of
      // sharing the arbitrary-precision BigInt path.
      if constexpr (kOperation == Operation::kEqual ||
                    kOperation == Operation::kStrictEqual ||
                    kOperation == Operation::kLessThan ||
                    kOperation == Operation::kLessThanOrEqual ||
                    kOperation == Operation::kGreaterThan ||
                    kOperation == Operation::kGreaterThanOrEqual) {
        ValueNode* left = LoadRegister(0);
        ValueNode* right = GetAccumulator();
        RETURN_IF_ABORT(BuildCheckBigInt(left));
        RETURN_IF_ABORT(BuildCheckBigInt(right));
        if (TryConstantFoldEqual(left, right)) return ReduceResult::Done();
        // The BigInt comparison builtins only implement Equal, LessThan and
        // LessThanOrEqual; map the others onto them. Greater* swap operands;
        // (Strict)Equal both lower to value equality of two BigInts.
        Operation node_op;
        if constexpr (kOperation == Operation::kEqual ||
                      kOperation == Operation::kStrictEqual) {
          node_op = Operation::kEqual;
        } else if constexpr (kOperation == Operation::kLessThan) {
          node_op = Operation::kLessThan;
        } else if constexpr (kOperation == Operation::kLessThanOrEqual) {
          node_op = Operation::kLessThanOrEqual;
        } else if constexpr (kOperation == Operation::kGreaterThan) {
          node_op = Operation::kLessThan;
          std::swap(left, right);
        } else {
          static_assert(kOperation == Operation::kGreaterThanOrEqual);
          node_op = Operation::kLessThanOrEqual;
          std::swap(left, right);
        }
        return SetAccumulator(
            AddNewNode<BigIntCompare>({left, right}, node_op));
      }
      break;
    }
    case CompareOperationHint::kAny:
      break;
    case CompareOperationHint::kReceiverOrNullOrUndefined: {
      DCHECK(kOperation == Operation::kEqual ||
             kOperation == Operation::kStrictEqual);

      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      if (kOperation == Operation::kStrictEqual) {
        RETURN_IF_ABORT(BuildCheckOneOperandForStrictEqual(
            left, right, NodeType::kJSReceiverOrNullOrUndefined,
            &MaglevGraphBuilder::BuildCheckJSReceiverOrNullOrUndefined));
        return SetAccumulator(BuildTaggedEqual(left, right));
      }
      RETURN_IF_ABORT(BuildCheckJSReceiverOrNullOrUndefined(left));
      RETURN_IF_ABORT(BuildCheckJSReceiverOrNullOrUndefined(right));
      return SetAccumulator(BuildReceiverOrNullOrUndefinedEqual(left, right));
    }
    case CompareOperationHint::kReceiver: {
      DCHECK(kOperation == Operation::kEqual ||
             kOperation == Operation::kStrictEqual);

      ValueNode* left = LoadRegister(0);
      ValueNode* right = GetAccumulator();
      if (kOperation == Operation::kStrictEqual) {
        RETURN_IF_ABORT(BuildCheckOneOperandForStrictEqual(
            left, right, NodeType::kJSReceiver,
            &MaglevGraphBuilder::BuildCheckJSReceiver));
      } else {
        RETURN_IF_ABORT(BuildCheckJSReceiver(left));
        RETURN_IF_ABORT(BuildCheckJSReceiver(right));
      }
      return SetAccumulator(BuildTaggedEqual(left, right));
    }
  }

  return BuildGenericBinaryOperationNode<kOperation>();
}

ReduceResult MaglevGraphBuilder::VisitLdar() {
  MoveNodeBetweenRegisters(iterator_.GetRegisterOperand(0),
                           interpreter::Register::virtual_accumulator());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaZero() {
  SetAccumulator(GetSmiConstant(0));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaSmi() {
  int constant = iterator_.GetImmediateOperand(0);
  SetAccumulator(GetSmiConstant(constant));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaUndefined() {
  SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaNull() {
  SetAccumulator(GetRootConstant(RootIndex::kNullValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaTheHole() {
  SetAccumulator(GetRootConstant(RootIndex::kTheHoleValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaTdzHole() {
  SetAccumulator(GetRootConstant(RootIndex::kTdzHoleValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaTrue() {
  SetAccumulator(GetRootConstant(RootIndex::kTrueValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaFalse() {
  SetAccumulator(GetRootConstant(RootIndex::kFalseValue));
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaConstant() {
  SetAccumulator(GetConstant(GetRefOperand<HeapObject>(0)));
  return ReduceResult::Done();
}
ValueNode* MaglevGraphBuilder::TrySpecializeLoadContextCell(
    ValueNode* context_node, int index, MaybeAssignedFlag assigned) {
  auto context = TryGetConstant<Context>(context_node);
  if (!context) return {};
  DCHECK(context->scope_info(broker()).HasContextCells());
  auto maybe_value = context->get(broker(), index);
  if (!maybe_value || maybe_value->IsTdzHole() ||
      maybe_value->IsUndefinedContextCell()) {
    return {};
  }
  int offset = Context::OffsetOfElementAt(index);
  if (!maybe_value->IsContextCell()) {
    // No need to check for context cells anymore.
    RETURN_VALUE(
        AddNewNode<LoadContextSlotNoCells>({context_node}, offset, assigned));
  }
  compiler::ContextCellRef slot_ref = maybe_value->AsContextCell();
  ContextCell::State state = slot_ref.state();
  switch (state) {
    case ContextCell::kConst:
      // Handled by TryGetConstantContextValue.
      return {};
    case ContextCell::kSmi: {
      DCHECK_EQ(assigned, kMaybeAssigned);
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      RETURN_VALUE(BuildLoadTaggedField(GetConstant(slot_ref),
                                        offsetof(ContextCell, tagged_value_),
                                        NodeType::kSmi));
    }
    case ContextCell::kInt32:
      DCHECK_EQ(assigned, kMaybeAssigned);
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      return AddNewNodeNoInputConversion<LoadInt32>(
          {GetConstant(slot_ref)},
          static_cast<int>(offsetof(ContextCell, double_value_)));
    case ContextCell::kFloat64:
      DCHECK_EQ(assigned, kMaybeAssigned);
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      return AddNewNodeNoInputConversion<LoadFloat64>(
          {GetConstant(slot_ref)},
          static_cast<int>(offsetof(ContextCell, double_value_)));
    case ContextCell::kDetached: {
      RETURN_VALUE(
          AddNewNode<LoadContextSlotNoCells>({context_node}, offset, assigned));
    }
  }
  UNREACHABLE();
}

namespace {
bool HasContextCell(ContextMode context_mode, MaybeAssignedFlag assigned) {
  return context_mode == ContextMode::kHasContextCells &&
         assigned == kMaybeAssigned;
}
}  // namespace

ReduceResult MaglevGraphBuilder::LoadAndCacheContextSlot(
    ValueNode* context, int index, ContextMode context_mode,
    compiler::ScopeInfoRef scope_info) {
  DCHECK_IMPLIES(context_mode == ContextMode::kHasContextCells,
                 scope_info.HasContextCells());
  VariableMode mode;
  MaybeAssignedFlag assigned =
      reducer_.GetContextMaybeAssigned(scope_info, index, &mode);
  int offset = Context::OffsetOfElementAt(index);
  RETURN_IF_DONE(
      reducer_.TryGetConstantContextValue(context, offset, assigned, mode));
  if (mode == VariableMode::kVar) assigned = kMaybeAssigned;

  ValueNode*& cached_value =
      known_node_aspects().GetContextCachedValue(context, offset, assigned);
  if (cached_value) {
    TRACE("  * Reusing cached context slot "
          << PrintNodeLabel(context) << "[" << offset
          << "]: " << PrintNode(cached_value));
    return cached_value;
  }
  if (assigned == kMaybeAssigned) {
    known_node_aspects().UpdateMayHaveAliasingContexts(
        broker(), local_isolate(), context);
  }
  if (HasContextCell(context_mode, assigned)) {
    // We collect feedback only for mutable context slots.
    cached_value = TrySpecializeLoadContextCell(context, index, assigned);
    if (cached_value) return cached_value;
    GET_VALUE(cached_value, AddNewNode<LoadContextSlot>({context}, offset));
    return cached_value;
  }
  GET_VALUE(cached_value,
            AddNewNode<LoadContextSlotNoCells>({context}, offset, assigned));
  return cached_value;
}

bool MaglevGraphBuilder::ContextMayAlias(
    ValueNode* context, compiler::OptionalScopeInfoRef scope_info) {
  // TODO(verwaest): Restore something better.
  return true;
}

MaybeReduceResult MaglevGraphBuilder::TrySpecializeStoreContextCell(
    ValueNode* context, int index, ValueNode* value,
    MaybeAssignedFlag assigned) {
  if (!context->Is<HeapConstant>()) {
    DCHECK_EQ(assigned, kMaybeAssigned);
    return AddNewNode<StoreContextSlotWithWriteBarrier>({context, value},
                                                        index);
  }

  if (IsEmptyNodeType(GetType(value))) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
  }

  compiler::ContextRef context_ref =
      context->Cast<HeapConstant>()->ref().AsContext();
  DCHECK(context_ref.scope_info(broker()).HasContextCells());
  auto maybe_value = context_ref.get(broker(), index);
  if (!maybe_value || maybe_value->IsTdzHole() ||
      maybe_value->IsUndefinedContextCell()) {
    DCHECK_EQ(assigned, kMaybeAssigned);
    return AddNewNode<StoreContextSlotWithWriteBarrier>({context, value},
                                                        index);
  }

  int offset = Context::OffsetOfElementAt(index);
  if (!maybe_value->IsContextCell()) {
    return BuildStoreTaggedField(context, value, offset,
                                 StoreTaggedMode::kDefaultToContext,
                                 PropertyKey::None(), assigned);
  }

  compiler::ContextCellRef slot_ref = maybe_value->AsContextCell();
  ContextCell::State state = slot_ref.state();
  switch (state) {
    case ContextCell::kConst: {
      auto constant = slot_ref.tagged_value(broker());
      if (!constant.has_value() ||
          (constant->IsString() && !constant->IsInternalizedString())) {
        DCHECK_EQ(assigned, kMaybeAssigned);
        return AddNewNode<StoreContextSlotWithWriteBarrier>({context, value},
                                                            index);
      }
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      return BuildCheckNumericalValueOrByReference(
          value, *constant, DeoptimizeReason::kStoreToConstant);
    }
    case ContextCell::kSmi:
      // HoleyFloat64ToTagged does not canonicalize Smis by default, use
      // GetSmiValue to force canonicalization for the value if necessary.
      // TODO(454485895): Consider removing this workaround since
      // HoleyFloat64ToTagged now canonicalizes by default.
      RETURN_IF_ABORT(GetSmiValue(value));
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      DCHECK_EQ(assigned, kMaybeAssigned);
      return AddNewNode<StoreSmiContextCell>({GetConstant(slot_ref), value},
                                             context_ref, offset);
    case ContextCell::kInt32:
      RETURN_IF_ABORT(EnsureInt32(value, true));
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      DCHECK_EQ(assigned, kMaybeAssigned);
      return AddNewNode<StoreInt32ContextCell>({GetConstant(slot_ref), value},
                                               context_ref, offset);

    case ContextCell::kFloat64:
      RETURN_IF_ABORT(BuildCheckNumber(value));
      broker()->dependencies()->DependOnContextCell(slot_ref, state);
      DCHECK_EQ(assigned, kMaybeAssigned);
      return AddNewNode<StoreFloat64ContextCell>({GetConstant(slot_ref), value},
                                                 context_ref, offset);
    case ContextCell::kDetached:
      return BuildStoreTaggedField(context, value, offset,
                                   StoreTaggedMode::kDefaultToContext,
                                   PropertyKey::None(), assigned);
  }
  UNREACHABLE();
}

ReduceResult MaglevGraphBuilder::StoreAndCacheContextSlot(
    ValueNode* context, int index, ValueNode* value, ContextMode context_mode,
    compiler::ScopeInfoRef scope_info) {
  // Normalize aliases so stores and LoopEffects::context_slot_written stay
  // keyed on the underlying context.
  context = context->UnwrapAliases();
  DCHECK_IMPLIES(context_mode == ContextMode::kHasContextCells,
                 scope_info.HasContextCells());
  VariableMode mode;
  MaybeAssignedFlag maybe_assigned =
      reducer_.GetContextMaybeAssigned(scope_info, index, &mode);
  if (mode == VariableMode::kVar) maybe_assigned = kMaybeAssigned;
  int offset = Context::OffsetOfElementAt(index);

  DCHECK(!known_node_aspects().HasContextCacheValue(
      context, offset,
      maybe_assigned == kNotAssigned ? kMaybeAssigned : kNotAssigned));

  Node* store = nullptr;
  if (HasContextCell(context_mode, maybe_assigned)) {
    MaybeReduceResult result =
        TrySpecializeStoreContextCell(context, index, value, maybe_assigned);
    RETURN_IF_ABORT(result);
    if (result.IsDoneWithoutPayload()) {
      // If we didn't need to emit any store, there is nothing to cache.
      return result.Checked();
    }
    DCHECK(result.IsDoneWithPayload());
    store = result.node();
  } else {
    GET_NODE_OR_ABORT(
        store, BuildStoreTaggedField(context, value, offset,
                                     StoreTaggedMode::kDefaultToContext,
                                     PropertyKey::None(), maybe_assigned));
  }

  TRACE("  * Recording context slot store " << PrintNodeLabel(context) << "["
                                            << offset
                                            << "]: " << PrintNode(value));

  auto result = known_node_aspects().RecordContextSlotStore(
      graph(), context, offset, value, maybe_assigned);
  auto& aliased_slots = result.aliased_slots;
  bool added_to_cache =
      result.type == KnownNodeAspects::ContextStoreResult::kSetNewValue;

  // Update loop effect state.
  KnownNodeAspects::LoadedContextSlotsKey key =
      KnownNodeAspects::CanonicalizeContextSlotKey(context, offset);
  if (is_loop_effect_tracking()) {
    for (auto slot : aliased_slots) {
      loop_effects_->context_slot_written.insert(slot);
    }
    // Record aliasing even if no cached slot was cleared here (e.g. inside an
    // inner loop whose KNA started empty), so enclosing loops do not treat
    // pre-loop loads from an aliasing context as loop-invariant.
    if (known_node_aspects().may_have_aliasing_contexts() ==
        KnownNodeAspects::ContextSlotLoadsAlias::kAlways) {
      loop_effects_->may_have_aliasing_contexts = true;
    }
    DCHECK_IMPLIES(!aliased_slots.empty(),
                   loop_effects_->may_have_aliasing_contexts);
    loop_effects_->context_slot_written.insert(key);
  }

  // Update last context store cache and kill the previous store.
  // TODO(victorgomes): Port this store-store elimination to the optimizer.
  if (added_to_cache) {
    unobserved_context_slot_stores_[key] = store;
  } else {
    if (known_node_aspects().may_have_aliasing_contexts() !=
        KnownNodeAspects::ContextSlotLoadsAlias::kAlways) {
      auto last_store = unobserved_context_slot_stores_.find(key);
      if (last_store != unobserved_context_slot_stores_.end()) {
        MarkNodeDead(last_store->second);
        last_store->second = store;
      } else {
        unobserved_context_slot_stores_[key] = store;
      }
    }
  }

  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildLoadContextSlot(
    ValueNode* context, size_t depth, int slot_index, ContextMode context_mode,
    ContextScopeInfo scope_info) {
  context = GetContextAtDepth(context, depth, &scope_info);
  return LoadAndCacheContextSlot(context, slot_index, context_mode, scope_info);
}

ReduceResult MaglevGraphBuilder::BuildStoreContextSlot(
    ValueNode* context, size_t depth, int slot_index, ValueNode* value,
    ContextMode context_mode, ContextScopeInfo scope_info) {
  context = GetContextAtDepth(context, depth, &scope_info);
  return StoreAndCacheContextSlot(context, slot_index, value, context_mode,
                                  scope_info);
}

ReduceResult MaglevGraphBuilder::VisitLdaContextSlotNoCell() {
  ValueNode* context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, BuildLoadContextSlot(
                 context, depth, slot_index, ContextMode::kNoContextCells,
                 register_scope_infos_[iterator_.GetRegisterOperand(0)]));
  SetAccumulator(value);
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaContextSlot() {
  ValueNode* context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, BuildLoadContextSlot(
                 context, depth, slot_index, ContextMode::kHasContextCells,
                 register_scope_infos_[iterator_.GetRegisterOperand(0)]));
  SetAccumulator(value);
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaImmutableContextSlot() {
  ValueNode* context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, BuildLoadContextSlot(
                 context, depth, slot_index, ContextMode::kNoContextCells,
                 register_scope_infos_[iterator_.GetRegisterOperand(0)]));
  SetAccumulator(value);
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaCurrentContextSlotNoCell() {
  ValueNode* context = GetContext();
  int slot_index = iterator_.GetContextSlotOperand(0);
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, BuildLoadContextSlot(context, 0, slot_index,
                                                 ContextMode::kNoContextCells,
                                                 GetCurrentScopeInfo()));

  SetAccumulator(value);
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaCurrentContextSlot() {
  ValueNode* context = GetContext();
  int slot_index = iterator_.GetContextSlotOperand(0);
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, BuildLoadContextSlot(context, 0, slot_index,
                                                 ContextMode::kHasContextCells,
                                                 GetCurrentScopeInfo()));

  SetAccumulator(value);
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitLdaImmutableCurrentContextSlot() {
  ValueNode* context = GetContext();
  int slot_index = iterator_.GetContextSlotOperand(0);
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, BuildLoadContextSlot(context, 0, slot_index,
                                                 ContextMode::kNoContextCells,
                                                 GetCurrentScopeInfo()));

  SetAccumulator(value);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitStaContextSlotNoCell() {
  ValueNode* context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  return BuildStoreContextSlot(
      context, depth, slot_index, GetAccumulator(),
      ContextMode::kNoContextCells,
      register_scope_infos_[iterator_.GetRegisterOperand(0)]);
}
ReduceResult MaglevGraphBuilder::VisitStaCurrentContextSlotNoCell() {
  ValueNode* context = GetContext();
  int slot_index = iterator_.GetContextSlotOperand(0);
  return BuildStoreContextSlot(context, 0, slot_index, GetAccumulator(),
                               ContextMode::kNoContextCells,
                               GetCurrentScopeInfo());
}

ReduceResult MaglevGraphBuilder::VisitStaContextSlot() {
  ValueNode* context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  return BuildStoreContextSlot(
      context, depth, slot_index, GetAccumulator(),
      ContextMode::kHasContextCells,
      register_scope_infos_[iterator_.GetRegisterOperand(0)]);
}

ReduceResult MaglevGraphBuilder::VisitStaCurrentContextSlot() {
  ValueNode* context = GetContext();
  int slot_index = iterator_.GetContextSlotOperand(0);
  return BuildStoreContextSlot(context, 0, slot_index, GetAccumulator(),
                               ContextMode::kHasContextCells,
                               GetCurrentScopeInfo());
}

ReduceResult MaglevGraphBuilder::VisitStar() {
  MoveNodeBetweenRegisters(interpreter::Register::virtual_accumulator(),
                           iterator_.GetRegisterOperand(0));
  return ReduceResult::Done();
}
#define SHORT_STAR_VISITOR(Name, ...)                                          \
  ReduceResult MaglevGraphBuilder::Visit##Name() {                             \
    MoveNodeBetweenRegisters(                                                  \
        interpreter::Register::virtual_accumulator(),                          \
        interpreter::Register::FromShortStar(interpreter::Bytecode::k##Name)); \
    return ReduceResult::Done();                                               \
  }
SHORT_STAR_BYTECODE_LIST(SHORT_STAR_VISITOR)
#undef SHORT_STAR_VISITOR

ReduceResult MaglevGraphBuilder::VisitMov() {
  MoveNodeBetweenRegisters(iterator_.GetRegisterOperand(0),
                           iterator_.GetRegisterOperand(1));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitPushContext() {
  register_scope_infos_[iterator_.GetRegisterOperand(0)] =
      GetCurrentScopeInfo();
  MoveNodeBetweenRegisters(interpreter::Register::current_context(),
                           iterator_.GetRegisterOperand(0));
  SetContext(GetAccumulator());
  SetCurrentScopeInfo(accumulator_scope_info_);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitPopContext() {
  SetContext(LoadRegister(0));
  SetCurrentScopeInfo(register_scope_infos_[iterator_.GetRegisterOperand(0)]);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitTestReferenceEqual() {
  ValueNode* lhs = LoadRegister(0);
  ValueNode* rhs = GetAccumulator();
  return SetAccumulator(BuildTaggedEqual(lhs, rhs));
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfUndetectable(
    BranchBuilderT& builder, ValueNode* value) {
  ReduceResult test_result = BuildTestUndetectable(value);
  if (test_result.IsDoneWithAbort()) {
    return builder.Abort();
  }
  ValueNode* result;
  GET_VALUE(result, test_result);
  switch (result->opcode()) {
    case Opcode::kRootConstant:
      switch (result->Cast<RootConstant>()->index()) {
        case RootIndex::kTrueValue:
        case RootIndex::kUndefinedValue:
        case RootIndex::kNullValue:
          return builder.AlwaysTrue();
        default:
          return builder.AlwaysFalse();
      }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    case Opcode::kHoleyFloat64IsUndefinedOrHole:
      return reducer_.BuildBranchIfFloat64IsUndefinedOrHole(
          builder,
          result->Cast<HoleyFloat64IsUndefinedOrHole>()->ValueInput().node());
#else
    case Opcode::kHoleyFloat64IsHole:
      return reducer_.BuildBranchIfFloat64IsHole(
          builder, result->Cast<HoleyFloat64IsHole>()->ValueInput().node());
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    case Opcode::kTestUndetectable:
      return builder.template Build<BranchIfUndetectable>(
          {result->Cast<TestUndetectable>()->ValueInput().node()},
          result->Cast<TestUndetectable>()->check_type());
    default:
      UNREACHABLE();
  }
}

ReduceResult MaglevGraphBuilder::VisitTestUndetectable() {
  return SetAccumulator(BuildTestUndetectable(GetAccumulator()));
}

ReduceResult MaglevGraphBuilder::VisitTestNull() {
  ValueNode* value = GetAccumulator();
  return SetAccumulator(BuildTaggedEqual(value, RootIndex::kNullValue));
}

ReduceResult MaglevGraphBuilder::VisitTestUndefined() {
  ValueNode* value = GetAccumulator();
  return SetAccumulator(BuildTaggedEqual(value, RootIndex::kUndefinedValue));
}

template <typename Function>
MaybeReduceResult MaglevGraphBuilder::TryReduceTypeOf(
    ValueNode* value, const Function& GetResult) {
  // Similar to TF, we assume that all undetectable receiver objects are also
  // callables. In practice, there is only one: document.all.
  switch (CheckTypes(
      value, {NodeType::kBoolean, NodeType::kNumber, NodeType::kString,
              NodeType::kSymbol, NodeType::kCallable, NodeType::kJSArray})) {
    case NodeType::kNone:
      return reducer_.BuildAbort(AbortReason::kUnreachable);
    case NodeType::kBoolean:
      return GetResult(TypeOfLiteralFlag::kBoolean, RootIndex::kboolean_string);
    case NodeType::kNumber:
      return GetResult(TypeOfLiteralFlag::kNumber, RootIndex::knumber_string);
    case NodeType::kString:
      return GetResult(TypeOfLiteralFlag::kString, RootIndex::kstring_string);
    case NodeType::kSymbol:
      return GetResult(TypeOfLiteralFlag::kSymbol, RootIndex::ksymbol_string);
    case NodeType::kCallable:
      return Select(
          [&](BranchBuilder& builder) {
            return BuildBranchIfUndetectable(builder, value);
          },
          [&] {
            return GetResult(TypeOfLiteralFlag::kUndefined,
                             RootIndex::kundefined_string);
          },
          [&] {
            return GetResult(TypeOfLiteralFlag::kFunction,
                             RootIndex::kfunction_string);
          });
    case NodeType::kJSArray:
      // TODO(victorgomes): Track JSReceiver, non-callable types in Maglev.
      return GetResult(TypeOfLiteralFlag::kObject, RootIndex::kobject_string);
    default:
      break;
  }

  if (value->IsNullValue()) {
    return GetResult(TypeOfLiteralFlag::kObject, RootIndex::kobject_string);
  }
  if (value->IsUndefinedValue()) {
    return GetResult(TypeOfLiteralFlag::kUndefined,
                     RootIndex::kundefined_string);
  }

  return {};
}

MaybeReduceResult MaglevGraphBuilder::TryReduceTypeOf(ValueNode* value) {
  return TryReduceTypeOf(value,
                         [&](TypeOfLiteralFlag _, RootIndex idx) -> ValueNode* {
                           return GetRootConstant(idx);
                         });
}

ReduceResult MaglevGraphBuilder::VisitTestTypeOf() {
  const auto literal_flag =
      interpreter::TestTypeOfFlags::Decode(GetFlag8Operand(0));
  if (literal_flag == TypeOfLiteralFlag::kOther) {
    SetAccumulator(GetRootConstant(RootIndex::kFalseValue));
    return ReduceResult::Done();
  }

  ValueNode* value = GetAccumulator();
  PROCESS_AND_RETURN_IF_DONE(reducer_.TryFoldTestTypeOf(value, literal_flag),
                             SetAccumulator);

  return SetAccumulator(AddNewNode<TestTypeOf>({value}, literal_flag));
}

MaybeReduceResult MaglevGraphBuilder::TryBuildScriptContextStore(
    const compiler::GlobalAccessFeedback& global_access_feedback) {
  DCHECK(global_access_feedback.IsScriptContextSlot());
  if (global_access_feedback.immutable()) return {};
  auto script_context_ref = global_access_feedback.script_context();
  auto script_context = GetConstant(script_context_ref);
  compiler::ScopeInfoRef scope_info = script_context_ref.scope_info(broker());
  return StoreAndCacheContextSlot(
      script_context, global_access_feedback.slot_index(), GetAccumulator(),
      scope_info.HasContextCells() ? ContextMode::kHasContextCells
                                   : ContextMode::kNoContextCells,
      scope_info);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyCellStore(
    compiler::PropertyCellRef property_cell,
    base::FunctionRef<ReduceResult()> check_maps) {
  if (!property_cell.Cache(broker())) return {};

  compiler::ObjectRef property_cell_value = property_cell.value(broker());
  if (property_cell_value.IsPropertyCellHole()) {
    // The property cell is no longer valid.
    RETURN_IF_ABORT(check_maps());
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForGenericNamedAccess);
  }

  PropertyDetails property_details = property_cell.property_details();
  DCHECK_EQ(PropertyKind::kData, property_details.kind());

  if (property_details.IsReadOnly()) {
    // Don't even bother trying to lower stores to read-only data
    // properties.
    // TODO(neis): We could generate code that checks if the new value
    // equals the old one and then does nothing or deopts, respectively.
    return {};
  }

  switch (property_details.cell_type()) {
    case PropertyCellType::kUndefined:
      return {};
    case PropertyCellType::kConstant: {
      if (property_cell_value.IsString() &&
          !property_cell_value.IsInternalizedString()) {
        // We cannot guarantee that a non-internalized string's canonical
        // identity stays the same due to internalization and ThinStrings.
        return {};
      }
      RETURN_IF_ABORT(check_maps());
      // Record a code dependency on the cell, and just deoptimize if the new
      // value doesn't match the previous value stored inside the cell.
      broker()->dependencies()->DependOnGlobalProperty(property_cell);
      ValueNode* value = GetAccumulator();
      return BuildCheckNumericalValueOrByReference(
          value, property_cell_value, DeoptimizeReason::kStoreToConstant);
    }
    case PropertyCellType::kConstantType: {
      // We rely on stability further below.
      if (property_cell_value.IsHeapObject() &&
          !property_cell_value.AsHeapObject().map(broker()).is_stable()) {
        return {};
      }
      RETURN_IF_ABORT(check_maps());
      // Record a code dependency on the cell, and just deoptimize if the new
      // value's type doesn't match the type of the previous value in the cell.
      broker()->dependencies()->DependOnGlobalProperty(property_cell);
      ValueNode* value = GetAccumulator();
      if (property_cell_value.IsHeapObject()) {
        compiler::MapRef property_cell_value_map =
            property_cell_value.AsHeapObject().map(broker());
        broker()->dependencies()->DependOnStableMap(property_cell_value_map);
        RETURN_IF_ABORT(BuildCheckHeapObject(value));
        RETURN_IF_ABORT(
            BuildCheckMaps(value, base::VectorOf({property_cell_value_map})));
      } else {
        RETURN_IF_ABORT(GetSmiValue(value));
      }
      ValueNode* property_cell_node = GetConstant(property_cell.AsHeapObject());
      return BuildStoreTaggedField(property_cell_node, value,
                                   offsetof(PropertyCell, value_),
                                   StoreTaggedMode::kDefault);
    }
    case PropertyCellType::kMutable: {
      RETURN_IF_ABORT(check_maps());
      // Record a code dependency on the cell, and just deoptimize if the
      // property ever becomes read-only.
      broker()->dependencies()->DependOnGlobalProperty(property_cell);
      ValueNode* property_cell_node = GetConstant(property_cell.AsHeapObject());
      return BuildStoreTaggedField(property_cell_node, GetAccumulator(),
                                   offsetof(PropertyCell, value_),
                                   StoreTaggedMode::kDefault);
    }
    case PropertyCellType::kInTransition:
      UNREACHABLE();
  }
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildScriptContextLoad(
    const compiler::GlobalAccessFeedback& global_access_feedback) {
  DCHECK(global_access_feedback.IsScriptContextSlot());
  auto script_context_ref = global_access_feedback.script_context();
  auto script_context = GetConstant(script_context_ref);
  compiler::ScopeInfoRef scope_info = script_context_ref.scope_info(broker());
  return LoadAndCacheContextSlot(
      script_context, global_access_feedback.slot_index(),
      scope_info.HasContextCells() ? ContextMode::kHasContextCells
                                   : ContextMode::kNoContextCells,
      scope_info);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyCellLoad(
    compiler::PropertyCellRef property_cell,
    base::FunctionRef<ReduceResult()> check_maps) {
  // TODO(leszeks): A bunch of this is copied from
  // js-native-context-specialization.cc -- I wonder if we can unify it
  // somehow.
  if (!property_cell.Cache(broker())) return {};
  RETURN_IF_ABORT(check_maps());

  compiler::ObjectRef property_cell_value = property_cell.value(broker());
  if (property_cell_value.IsPropertyCellHole()) {
    // The property cell is no longer valid.
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForGenericNamedAccess);
  }

  PropertyDetails property_details = property_cell.property_details();
  PropertyCellType property_cell_type = property_details.cell_type();
  DCHECK_EQ(PropertyKind::kData, property_details.kind());

  if (!property_details.IsConfigurable() && property_details.IsReadOnly()) {
    return GetConstant(property_cell_value);
  }

  // Record a code dependency on the cell if we can benefit from the
  // additional feedback, or the global property is configurable (i.e.
  // can be deleted or reconfigured to an accessor property).
  if (property_cell_type != PropertyCellType::kMutable ||
      property_details.IsConfigurable()) {
    broker()->dependencies()->DependOnGlobalProperty(property_cell);
  }

  // Load from constant/undefined global property can be constant-folded.
  if (property_cell_type == PropertyCellType::kConstant ||
      property_cell_type == PropertyCellType::kUndefined) {
    return GetConstant(property_cell_value);
  }

  auto node_type = NodeType::kUnknown;
  if (property_cell_type == PropertyCellType::kConstantType) {
    if (property_cell_value.IsHeapObject()) {
      compiler::MapRef property_cell_value_map =
          property_cell_value.AsHeapObject().map(broker());
      if (property_cell_value_map.is_stable()) {
        broker()->dependencies()->DependOnStableMap(property_cell_value_map);
        node_type = StaticTypeForMap(property_cell_value_map, broker());
      } else {
        node_type = NodeType::kAnyHeapObject;
      }
    } else {
      node_type = NodeType::kSmi;
    }
  }

  ValueNode* property_cell_node = GetConstant(property_cell.AsHeapObject());
  return BuildLoadTaggedField(property_cell_node,
                              offsetof(PropertyCell, value_), node_type);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildGlobalStore(
    const compiler::GlobalAccessFeedback& global_access_feedback) {
  if (global_access_feedback.IsScriptContextSlot()) {
    return TryBuildScriptContextStore(global_access_feedback);
  } else if (global_access_feedback.IsPropertyCell()) {
    return TryBuildPropertyCellStore(global_access_feedback.property_cell());
  } else {
    DCHECK(global_access_feedback.IsMegamorphic());
    return {};
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildGlobalLoad(
    const compiler::GlobalAccessFeedback& global_access_feedback) {
  if (global_access_feedback.IsScriptContextSlot()) {
    return TryBuildScriptContextLoad(global_access_feedback);
  } else if (global_access_feedback.IsPropertyCell()) {
    return TryBuildPropertyCellLoad(global_access_feedback.property_cell());
  } else {
    DCHECK(global_access_feedback.IsMegamorphic());
    return {};
  }
}

ReduceResult MaglevGraphBuilder::VisitLdaGlobal() {
  // LdaGlobal <name_index> <slot>

  static const int kNameOperandIndex = 0;
  static const int kSlotOperandIndex = 1;

  compiler::NameRef name = GetRefOperand<Name>(kNameOperandIndex);
  FeedbackSlot slot = GetSlotOperand(kSlotOperandIndex);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  return BuildLoadGlobal(name, feedback_source, TypeofMode::kNotInside);
}

ReduceResult MaglevGraphBuilder::VisitLdaGlobalInsideTypeof() {
  // LdaGlobalInsideTypeof <name_index> <slot>

  static const int kNameOperandIndex = 0;
  static const int kSlotOperandIndex = 1;

  compiler::NameRef name = GetRefOperand<Name>(kNameOperandIndex);
  FeedbackSlot slot = GetSlotOperand(kSlotOperandIndex);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  return BuildLoadGlobal(name, feedback_source, TypeofMode::kInside);
}

ReduceResult MaglevGraphBuilder::VisitStaGlobal() {
  // StaGlobal <name_index> <slot>
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& access_feedback =
      broker()->GetFeedbackForGlobalAccess(feedback_source);

  if (access_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForGenericGlobalAccess);
  }

  const compiler::GlobalAccessFeedback& global_access_feedback =
      access_feedback.AsGlobalAccess();
  RETURN_IF_DONE(TryBuildGlobalStore(global_access_feedback));

  ValueNode* value = GetAccumulator();
  compiler::NameRef name = GetRefOperand<Name>(0);
  ValueNode* context = GetContext();
  return AddNewNode<StoreGlobal>({context, value}, name, feedback_source);
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupSlot() {
  // LdaLookupSlot <name_index>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  SetAccumulator(BuildCallRuntime(Runtime::kLoadLookupSlot, {name}).value());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupContextSlotNoCell() {
  // LdaLookupContextSlot <name_index> <feedback_slot> <depth>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  ValueNode* slot = GetTaggedIndexConstant(iterator_.GetContextSlotOperand(1));
  ValueNode* depth =
      GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
  SetAccumulator(BuildCallBuiltin<Builtin::kLookupContextNoCellTrampoline>(
      {name, depth, slot}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupContextSlot() {
  // LdaLookupContextSlot <name_index> <feedback_slot> <depth>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  ValueNode* slot = GetTaggedIndexConstant(iterator_.GetContextSlotOperand(1));
  ValueNode* depth =
      GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
  SetAccumulator(
      BuildCallBuiltin<Builtin::kLookupContextTrampoline>({name, depth, slot}));
  return ReduceResult::Done();
}

bool MaglevGraphBuilder::CheckContextExtensions(size_t depth) {
  ContextScopeInfo scope_info = GetCurrentScopeInfo();
  ValueNode* context = GetContext();
  for (uint32_t d = 0; d < depth; d++) {
    CHECK_NE(scope_info.scope_type(), ScopeType::SCRIPT_SCOPE);
    CHECK_NE(scope_info.scope_type(), ScopeType::REPL_MODE_SCOPE);
    if (scope_info.HasContextExtensionSlot() &&
        !broker()->dependencies()->DependOnEmptyContextExtension(scope_info)) {
      // Using EmptyContextExtension dependency is not possible for this
      // scope_info, so generate dynamic checks.
      compiler::OptionalContextRef context_ref =
          TryGetConstant<Context>(context);
      if (!context_ref) return false;
      compiler::OptionalObjectRef extension_ref =
          context_ref->get(broker(), Context::EXTENSION_INDEX);
      // The extension may be concurrently installed while we're checking the
      // context, in which case it may still be uninitialized. This still
      // means an extension is about to appear, so we should block this
      // optimization.
      if (!extension_ref) return false;
      if (!extension_ref->IsUndefined()) return false;
      ValueNode* extension;
      GET_VALUE(extension, LoadAndCacheContextSlot(
                               context, Context::EXTENSION_INDEX,
                               ContextMode::kNoContextCells, scope_info));
      AddNewNodeNoInputConversion<CheckValue>(
          {extension}, broker()->undefined_value(),
          DeoptimizeReason::kUnexpectedContextExtension);
    }
    CHECK_IMPLIES(!scope_info.HasOuterScopeInfo(), d + 1 == depth);
    if (scope_info.HasOuterScopeInfo()) {
      context = GetContextAtDepth(context, 1, &scope_info);
    }
  }
  return true;
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupGlobalSlot() {
  // LdaLookupGlobalSlot <name_index> <feedback_slot> <depth>
  compiler::NameRef name = GetRefOperand<Name>(0);
  if (CheckContextExtensions(iterator_.GetUnsignedImmediateOperand(2))) {
    FeedbackSlot slot = GetSlotOperand(1);
    compiler::FeedbackSource feedback_source{feedback(), slot};
    return BuildLoadGlobal(name, feedback_source, TypeofMode::kNotInside);
  } else {
    ValueNode* name_node = GetConstant(name);
    ValueNode* slot =
        GetTaggedIndexConstant(iterator_.GetFeedbackSlotOperand(1));
    ValueNode* depth =
        GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
    ValueNode* result;
    if (is_inline()) {
      ValueNode* vector = GetConstant(feedback());
      result = BuildCallBuiltin<Builtin::kLookupGlobalIC>(
          {name_node, depth, slot, vector});
    } else {
      result = BuildCallBuiltin<Builtin::kLookupGlobalICTrampoline>(
          {name_node, depth, slot});
    }
    SetAccumulator(result);
    return ReduceResult::Done();
  }
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupSlotInsideTypeof() {
  // LdaLookupSlotInsideTypeof <name_index>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  SetAccumulator(
      BuildCallRuntime(Runtime::kLoadLookupSlotInsideTypeof, {name}).value());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupContextSlotNoCellInsideTypeof() {
  // LdaLookupContextSlotInsideTypeof <name_index> <context_slot> <depth>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  ValueNode* slot = GetTaggedIndexConstant(iterator_.GetContextSlotOperand(1));
  ValueNode* depth =
      GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
  SetAccumulator(
      BuildCallBuiltin<Builtin::kLookupContextNoCellInsideTypeofTrampoline>(
          {name, depth, slot}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupContextSlotInsideTypeof() {
  // LdaLookupContextSlotInsideTypeof <name_index> <context_slot> <depth>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  ValueNode* slot = GetTaggedIndexConstant(iterator_.GetContextSlotOperand(1));
  ValueNode* depth =
      GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
  SetAccumulator(
      BuildCallBuiltin<Builtin::kLookupContextInsideTypeofTrampoline>(
          {name, depth, slot}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitLdaLookupGlobalSlotInsideTypeof() {
  // LdaLookupGlobalSlotInsideTypeof <name_index> <feedback_slot> <depth>
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  ValueNode* slot = GetTaggedIndexConstant(iterator_.GetFeedbackSlotOperand(1));
  ValueNode* depth =
      GetTaggedIndexConstant(iterator_.GetUnsignedImmediateOperand(2));
  ValueNode* result;
  if (is_inline()) {
    ValueNode* vector = GetConstant(feedback());
    result = BuildCallBuiltin<Builtin::kLookupGlobalICInsideTypeof>(
        {name, depth, slot, vector});
  } else {
    result = BuildCallBuiltin<Builtin::kLookupGlobalICInsideTypeofTrampoline>(
        {name, depth, slot});
  }
  SetAccumulator(result);
  return ReduceResult::Done();
}

namespace {
Runtime::FunctionId StaLookupSlotFunction(uint8_t sta_lookup_slot_flags) {
  using Flags = interpreter::StoreLookupSlotFlags;
  switch (Flags::GetLanguageMode(sta_lookup_slot_flags)) {
    case LanguageMode::kStrict:
      return Runtime::kStoreLookupSlot_Strict;
    case LanguageMode::kSloppy:
      if (Flags::IsLookupHoistingMode(sta_lookup_slot_flags)) {
        return Runtime::kStoreLookupSlot_SloppyHoisting;
      } else {
        return Runtime::kStoreLookupSlot_Sloppy;
      }
  }
  UNREACHABLE();
}
}  // namespace

ReduceResult MaglevGraphBuilder::VisitStaLookupSlot() {
  // StaLookupSlot <name_index> <flags>
  ValueNode* value = GetAccumulator();
  ValueNode* name = GetConstant(GetRefOperand<Name>(0));
  uint32_t flags = GetFlag8Operand(1);
  SetAccumulator(
      BuildCallRuntime(StaLookupSlotFunction(flags), {name, value}).value());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildCheckSmi(ValueNode* object) {
  return reducer_.BuildCheckSmi(object);
}

ReduceResult MaglevGraphBuilder::BuildCheckHeapObject(ValueNode* object) {
  // Check for the empty type first so that we catch the case where
  // GetType(object) is already empty.
  NodeType initial_type = GetType(object);
  if (IsEmptyNodeType(IntersectType(initial_type, NodeType::kAnyHeapObject))) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kSmi);
  }

  if (!object->is_tagged()) {
    // Tagging {object} could produce an object whose static type is known to be
    // Smi. If this happens, we just want to emit an unconditional deopt, so we
    // just recursively call BuildCheckHeapObject and let the initial
    // IsEmptyNodeType check insert the deopt. Note that we could force tagging
    // to produce a HeapObject rather than a Smi but this would also introduce
    // complications: the node could end up having both a Smi and a HeapObject
    // alternative, which is awkward. So, we'll just deopt and we should then
    // reoptimize with better feedback.
    ValueNode* tagged_object;
    GET_VALUE_OR_ABORT(tagged_object, GetTaggedValue(object));
    return BuildCheckHeapObject(tagged_object);
  }
  DCHECK(object->is_tagged());

  RETURN_IF_DONE(reducer_.EnsureType(object, NodeType::kAnyHeapObject,
                                     DeoptimizeReason::kSmi));
  return AddNewNodeNoInputConversion<CheckHeapObject>({object});
}


ReduceResult MaglevGraphBuilder::BuildCheckStringOrStringWrapper(
    ValueNode* object) {
  NodeType known_type;
  RETURN_IF_DONE(reducer_.EnsureType(
      object, NodeType::kStringOrStringWrapper,
      DeoptimizeReason::kNotAStringOrStringWrapper, &known_type));
  return AddNewNode<CheckStringOrStringWrapper>({object},
                                                GetCheckType(known_type));
}

ReduceResult MaglevGraphBuilder::BuildCheckStringOrOddball(ValueNode* object) {
  NodeType known_type;
  RETURN_IF_DONE(reducer_.EnsureType(object, NodeType::kStringOrOddball,
                                     DeoptimizeReason::kNotAStringOrOddball,
                                     &known_type));
  return AddNewNode<CheckStringOrOddball>({object}, GetCheckType(known_type));
}

ReduceResult MaglevGraphBuilder::BuildCheckNumber(ValueNode* object) {
  RETURN_IF_DONE(reducer_.EnsureType(object, NodeType::kNumber,
                                     DeoptimizeReason::kNotANumber));
  if (object->is_holey_float64()) {
    DCHECK(!object->Is<HoleyFloat64Constant>());
    return AddNewNodeNoInputConversion<CheckHoleyFloat64NotHoleOrUndefined>(
        {object});
  }
  DCHECK(object->is_tagged());
  return AddNewNodeNoInputConversion<CheckNumber>(
      {object}, Object::Conversion::kToNumber);
}

ReduceResult MaglevGraphBuilder::BuildCheckSymbol(ValueNode* object) {
  NodeType known_type;
  RETURN_IF_DONE(reducer_.EnsureType(
      object, NodeType::kSymbol, DeoptimizeReason::kNotASymbol, &known_type));
  return AddNewNode<CheckSymbol>({object}, GetCheckType(known_type));
}

ReduceResult MaglevGraphBuilder::BuildCheckBigInt(ValueNode* object) {
  return BuildCheckInstanceType(object, NodeType::kBigInt, BIGINT_TYPE,
                                BIGINT_TYPE);
}

ReduceResult MaglevGraphBuilder::BuildCheckInstanceType(ValueNode* object,
                                                        NodeType target_type,
                                                        InstanceType first,
                                                        InstanceType last) {
  return reducer_.BuildCheckInstanceType(object, target_type, first, last);
}

ReduceResult MaglevGraphBuilder::BuildCheckJSFunction(ValueNode* object) {
  return BuildCheckInstanceType(object, NodeType::kJSFunction,
                                FIRST_JS_FUNCTION_TYPE, LAST_JS_FUNCTION_TYPE);
}

ReduceResult MaglevGraphBuilder::BuildCheckJSReceiver(ValueNode* object) {
  return BuildCheckInstanceType(object, NodeType::kJSReceiver,
                                FIRST_JS_RECEIVER_TYPE, LAST_JS_RECEIVER_TYPE);
}

ReduceResult MaglevGraphBuilder::BuildCheckJSReceiverOrNullOrUndefined(
    ValueNode* object) {
  NodeType known_type;
  RETURN_IF_DONE(reducer_.EnsureType(
      object, NodeType::kJSReceiverOrNullOrUndefined,
      DeoptimizeReason::kNotAJavaScriptObjectOrNullOrUndefined, &known_type));
  return AddNewNode<CheckJSReceiverOrNullOrUndefined>({object},
                                                      GetCheckType(known_type));
}

ReduceResult MaglevGraphBuilder::BuildTransitionElementsKindOrCheckMap(
    ValueNode* heap_object, ValueNode* object_map,
    const ZoneVector<compiler::MapRef>& transition_sources,
    compiler::MapRef transition_target) {
  // TODO(marja): Optimizations based on what we know about the intersection of
  // known maps and transition sources or transition target.

  // TransitionElementsKind doesn't happen in cases where we'd need to do
  // CheckMapsWithMigration instead of CheckMaps.
  CHECK(!transition_target.is_migration_target());
  for (const compiler::MapRef transition_source : transition_sources) {
    CHECK(!transition_source.is_migration_target());
  }

  RETURN_IF_ABORT(AddNewNode<TransitionElementsKindOrCheckMap>(
      {heap_object, object_map}, transition_sources, transition_target));
  // After this operation, heap_object's map is transition_target (or we
  // deopted).
  NodeInfo* known_info = GetOrCreateInfoFor(heap_object);
  if (!known_info->SetPossibleMaps(
          PossibleMaps{transition_target}, !transition_target.is_stable(),
          StaticTypeForMap(transition_target, broker()), broker(),
          known_node_aspects())) {
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }
  DCHECK(transition_target.IsJSReceiverMap());
  if (!transition_target.is_stable()) {
    known_node_aspects().MarkSideEffectsRequireInvalidation();
  } else {
    broker()->dependencies()->DependOnStableMap(transition_target);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildCompareMaps(
    ValueNode* object, ValueNode* object_map,
    base::Vector<const compiler::MapRef> maps, MaglevSubGraphBuilder* sub_graph,
    std::optional<MaglevSubGraphBuilder::Label>& if_not_matched,
    std::optional<int> future_bind_offset) {
  KnownMapsMerger<base::Vector<const compiler::MapRef>> merger(broker(), zone(),
                                                               maps);
  merger.IntersectWithKnownNodeAspects(object, known_node_aspects());

  if (merger.intersect_set().is_empty()) {
    return ReduceResult::DoneWithAbort();
  }

  if (!object->is_tagged() && !object->is_holey_float64()) {
    // TODO(victorgomes): Implement the holey float64 case.
    auto heap_number_map =
        MakeRef(broker(), local_isolate()->factory()->heap_number_map());
    if (std::find(maps.begin(), maps.end(), heap_number_map) != maps.end()) {
      return ReduceResult::Done();
    }
    return ReduceResult::DoneWithAbort();
  }

  // TODO(pthier): Support map packing.
  DCHECK(!V8_MAP_PACKING_BOOL);

  // TODO(pthier): Handle map migrations.
  std::optional<MaglevSubGraphBuilder::Label> map_matched;
  const compiler::ZoneRefSet<Map>& relevant_maps = merger.intersect_set();
  if (relevant_maps.size() > 1) {
    map_matched.emplace(sub_graph, static_cast<int>(relevant_maps.size()));
    for (size_t map_index = 1; map_index < relevant_maps.size(); map_index++) {
      CHECK_NO_ABORT(sub_graph->GotoIfTrue<BranchIfReferenceEqual>(
          &*map_matched,
          {object_map, GetConstant(relevant_maps.at(map_index))}));
    }
  }
  if (future_bind_offset) {
    if_not_matched.emplace(
        MaglevSubGraphBuilder::LabelForTrackingInterpreterFrameState(
            sub_graph, 1, *future_bind_offset));
  } else {
    if_not_matched.emplace(sub_graph, 1);
  }
  CHECK_NO_ABORT(sub_graph->GotoIfFalse<BranchIfReferenceEqual>(
      &*if_not_matched, {object_map, GetConstant(relevant_maps.at(0))}));
  if (map_matched.has_value()) {
    sub_graph->Goto(&*map_matched);
    sub_graph->Bind(&*map_matched);
  }
  if (!merger.UpdateKnownNodeAspects(object, known_node_aspects())) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildTransitionElementsKindAndCompareMaps(
    ValueNode* heap_object, ValueNode* object_map,
    const ZoneVector<compiler::MapRef>& transition_sources,
    compiler::MapRef transition_target, MaglevSubGraphBuilder* sub_graph,
    std::optional<MaglevSubGraphBuilder::Label>& if_not_matched) {
  DCHECK(!transition_target.is_migration_target());

  // TODO(pthier): Calculate and use the intersection of known maps with
  // (transition_sources union transition_target).

  ValueNode* new_map;
  GET_VALUE_OR_ABORT(new_map, AddNewNode<TransitionElementsKind>(
                                  {heap_object, object_map}, transition_sources,
                                  transition_target));

  // TODO(pthier): Support map packing.
  DCHECK(!V8_MAP_PACKING_BOOL);
  if_not_matched.emplace(sub_graph, 1);
  CHECK_NO_ABORT(sub_graph->GotoIfFalse<BranchIfReferenceEqual>(
      &*if_not_matched, {new_map, GetConstant(transition_target)}));
  // After the branch, object's map is transition_target.
  DCHECK(transition_target.IsJSReceiverMap());
  NodeInfo* known_info = GetOrCreateInfoFor(heap_object);
  if (!known_info->SetPossibleMaps(
          PossibleMaps{transition_target}, !transition_target.is_stable(),
          StaticTypeForMap(transition_target, broker()), broker(),
          known_node_aspects())) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
  }
  if (!transition_target.is_stable()) {
    known_node_aspects().MarkSideEffectsRequireInvalidation();
  } else {
    broker()->dependencies()->DependOnStableMap(transition_target);
  }
  return ReduceResult::Done();
}

bool MaglevGraphBuilder::IsEscaping(Allocation* alloc) {
  if (alloc->forced_escaping() || alloc->escaped_during_build()) return true;
  auto it = graph_->allocations_elide_map().find(alloc);
  if (it == graph_->allocations_elide_map().end()) return false;
  for (Allocation* inner_alloc : it->second) {
    if (IsEscaping(inner_alloc)) {
      return true;
    }
  }
  return false;
}

bool MaglevGraphBuilder::IsFieldConstant(ValueNode* receiver, int offset) {
  if (!receiver->Is<Allocation>()) {
    return false;
  }
  Allocation* alloc = receiver->Cast<Allocation>();
  VirtualObject* vobject = alloc->object();
  if (static_cast<size_t>(offset) < vobject->size() &&
      vobject->FieldForOffset(offset).constness ==
          vobj::FieldConstness::kConstAfterInit) {
    DCHECK_NE(static_cast<size_t>(offset), offsetof(HeapObject, map_));
    return true;
  }
  return false;
}

std::optional<ValueNode*>
MaglevGraphBuilder::TryBuildLoadTaggedFieldFromAllocation(ValueNode* object,
                                                          int offset) {
  if (!IsFieldConstant(object, offset)) {
    return std::nullopt;
  }
  VirtualObject* vobject = object->Cast<Allocation>()->object();
  CHECK_EQ(vobject->FieldForOffset(offset).type, vobj::FieldType::kTagged);
  return vobject->get(offset);
}

ReduceResult MaglevGraphBuilder::BuildLoadFixedArrayElement(ValueNode* elements,
                                                            int index,
                                                            LoadType type) {
  // We won't try to reason about the type of the elements array and thus also
  // cannot end up with an empty type for it.
  DCHECK(!IsEmptyNodeType(GetType(elements)));

  RETURN_IF_DONE(reducer_.TryBuildLoadFixedArrayElementConstantIndex(
      elements, index, type));
  return reducer_.BuildAbort(AbortReason::kUnreachable);
}

ReduceResult MaglevGraphBuilder::BuildLoadFixedArrayElement(ValueNode* elements,
                                                            ValueNode* index,
                                                            LoadType type) {
  if (auto constant = TryGetInt32Constant(index)) {
    return BuildLoadFixedArrayElement(elements, constant.value(), type);
  }
  return AddNewNode<LoadFixedArrayElement>({elements, index}, type);
}

// The argument forwarding fast paths in TryGetNonEscapingArgumentsOrArray copy
// the caller's stack frame rather than the heap backing store, so they must be
// disabled once we store into that backing store.
void MaglevGraphBuilder::MarkArgumentsElementsMaybeMutated(
    ValueNode* elements) {
  if (auto* arguments_elements = elements->TryCast<ArgumentsElements>()) {
    arguments_elements->set_maybe_mutated();
  }
}

ReduceResult MaglevGraphBuilder::BuildStoreFixedArrayElement(
    ValueNode* elements, ValueNode* index, ValueNode* value) {
  MarkArgumentsElementsMaybeMutated(elements);

  // Unfortunately we need to check for empty types this late. If you think we
  // can detect them earlier, have a look at
  // test/mjsunit/maglev/regress-538884561-2.js.
  ABORT_IF_EMPTY_TYPE(value);

  RETURN_IF_ABORT(reducer_.AbortIfInvalidFixedArrayIndex<FixedArray>(index));

  if (CanElideWriteBarrier(elements, value)) {
    return AddNewNode<StoreFixedArrayElementNoWriteBarrier>(
        {elements, index, value});
  } else {
    return AddNewNode<StoreFixedArrayElementWithWriteBarrier>(
        {elements, index, value});
  }
}

ReduceResult MaglevGraphBuilder::BuildStoreFixedDoubleArrayElement(
    ElementsKind elements_kind, ValueNode* elements, ValueNode* index,
    ValueNode* value) {
  MarkArgumentsElementsMaybeMutated(elements);
  DCHECK(value->is_float64_or_holey_float64());
  RETURN_IF_ABORT(
      reducer_.AbortIfInvalidFixedArrayIndex<FixedDoubleArray>(index));
  if (value->is_holey_float64()) {
    if (value->MayBeHoleOrUndefinedNan()) {
      // The value can be undefined. Both NaN patterns mean undefined here, but
      // an array element only ever holds the undefined one, so the store
      // rewrites the hole NaN into it.
      DCHECK(IsHoleyElementsKind(elements_kind));
      return AddNewNode<StoreFixedHoleyDoubleArrayElement>(
          {elements, index, value});
    }
    value = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({value});
  }
  return AddNewNode<StoreFixedDoubleArrayElement>({elements, index, value});
}

ReduceResult MaglevGraphBuilder::BuildLoadHoleyFixedDoubleArrayElement(
    ValueNode* elements, ValueNode* index, bool convert_hole) {
  RETURN_IF_ABORT(
      reducer_.AbortIfInvalidFixedArrayIndex<FixedDoubleArray>(index));
  ValueNode* load;
  GET_VALUE_OR_ABORT(
      load, AddNewNode<LoadHoleyFixedDoubleArrayElement>({elements, index}));
  if (convert_hole) return load;
  return GetFloat64(load);
}

bool MaglevGraphBuilder::CanTreatHoleAsUndefined(
    base::Vector<const compiler::MapRef> const& receiver_maps) {
  // Check if all {receiver_maps} have one of the initial Array.prototype
  // or Object.prototype objects as their prototype (in any of the current
  // native contexts, as the global Array protector works isolate-wide).
  for (compiler::MapRef receiver_map : receiver_maps) {
    compiler::ObjectRef receiver_prototype = receiver_map.prototype(broker());
    if (!receiver_prototype.IsJSObject() ||
        !receiver_prototype.AsJSObject().IsArrayOrObjectPrototype(broker())) {
      return false;
    }
  }

  // Check if the array prototype chain is intact.
  return broker()->dependencies()->DependOnNoElementsProtector();
}

compiler::OptionalObjectRef
MaglevGraphBuilder::TryFoldLoadDictPrototypeConstant(
    compiler::PropertyAccessInfo const& access_info) {
  DCHECK(V8_DICT_PROTOTYPES_BOOL);
  DCHECK(access_info.IsDictionaryProtoDataConstant());
  DCHECK(access_info.holder().has_value());

  compiler::OptionalObjectRef constant =
      access_info.holder()->GetOwnDictionaryProperty(
          broker(), access_info.dictionary_index(), broker()->dependencies());
  if (!constant.has_value()) return {};

  for (compiler::MapRef map : access_info.lookup_start_object_maps()) {
    // Non-JSReceivers that passed AccessInfoFactory::ComputePropertyAccessInfo
    // must have different lookup start map.
    if (!map.IsJSReceiverMap()) {
      // Perform the implicit ToObject for primitives here.
      // Implemented according to ES6 section 7.3.2 GetV (V, P).
      compiler::OptionalJSFunctionRef constructor =
          broker()->target_native_context().GetConstructorFunction(broker(),
                                                                   map);
      if (!constructor.has_value()) return {};
      map = constructor->initial_map(broker());
      DCHECK(map.IsJSObjectMap());
    }
    broker()->dependencies()->DependOnConstantInDictionaryPrototypeChain(
        map, access_info.name(), constant.value(), PropertyKind::kData);
  }

  return constant;
}

compiler::OptionalJSObjectRef MaglevGraphBuilder::TryGetConstantDataFieldHolder(
    compiler::PropertyAccessInfo const& access_info,
    ValueNode* lookup_start_object) {
  if (!access_info.IsFastDataConstant()) return {};
  if (access_info.holder().has_value()) {
    return access_info.holder();
  }
  if (compiler::OptionalJSObjectRef c =
          TryGetConstant<JSObject>(lookup_start_object)) {
    return c.value();
  }
  return {};
}

std::optional<Float64> MaglevGraphBuilder::TryFoldLoadConstantDoubleField(
    compiler::JSObjectRef holder,
    compiler::PropertyAccessInfo const& access_info) {
  DCHECK(access_info.field_representation().IsDouble());
  return holder.GetOwnFastConstantDoubleProperty(
      broker(), access_info.field_index(), broker()->dependencies());
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyGetterCall(
    compiler::PropertyAccessInfo const& access_info, ValueNode* receiver,
    ValueNode* lookup_start_object) {
  compiler::ObjectRef constant = access_info.constant().value();

  if (access_info.IsDictionaryProtoAccessorConstant()) {
    // For fast mode holders we recorded dependencies in BuildPropertyLoad.
    for (const compiler::MapRef map : access_info.lookup_start_object_maps()) {
      broker()->dependencies()->DependOnConstantInDictionaryPrototypeChain(
          map, access_info.name(), constant, PropertyKind::kAccessor);
    }
  }

  // Introduce the call to the getter function.
  if (constant.IsJSFunction()) {
    ConvertReceiverMode receiver_mode =
        receiver == lookup_start_object
            ? ConvertReceiverMode::kNotNullOrUndefined
            : ConvertReceiverMode::kAny;
    CallArguments args(receiver_mode, {receiver});
    return TryReduceCallForConstant(constant.AsJSFunction(), args);
  } else {
    // Disable optimizations for super ICs using API getters, so that we get
    // the correct receiver checks.
    if (receiver != lookup_start_object) return {};
    compiler::FunctionTemplateInfoRef templ = constant.AsFunctionTemplateInfo();
    CallArguments args(ConvertReceiverMode::kNotNullOrUndefined, {receiver});

    return TryReduceCallForApiFunction(templ, {}, args);
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertySetterCall(
    compiler::PropertyAccessInfo const& access_info, ValueNode* receiver,
    ValueNode* lookup_start_object, ValueNode* value) {
  // Setting super properties shouldn't end up here.
  DCHECK_EQ(receiver, lookup_start_object);
  compiler::ObjectRef constant = access_info.constant().value();
  if (constant.IsJSFunction()) {
    CallArguments args(ConvertReceiverMode::kNotNullOrUndefined,
                       {receiver, value});
    RETURN_IF_ABORT(TryReduceCallForConstant(constant.AsJSFunction(), args));
  } else {
    compiler::FunctionTemplateInfoRef templ = constant.AsFunctionTemplateInfo();
    CallArguments args(ConvertReceiverMode::kNotNullOrUndefined,
                       {receiver, value});
    RETURN_IF_ABORT(TryReduceCallForApiFunction(templ, {}, args));
  }
  // Ignore the return value of the setter call.
  return ReduceResult::Done();
}

namespace {
PropertyConstness AccessInfoGuaranteedConst(
    compiler::PropertyAccessInfo const& access_info) {
  if (!access_info.IsFastDataConstant() && !access_info.IsStringLength()) {
    return PropertyConstness::kMutable;
  }

  // Even if we have a constant load, if the map is not stable, we cannot
  // guarantee that the load is preserved across side-effecting calls.
  // TODO(v8:7700): It might be possible to track it as const if we know
  // that we're still on the main transition tree; and if we add a
  // dependency on the stable end-maps of the entire tree.
  for (auto& map : access_info.lookup_start_object_maps()) {
    if (!map.is_stable()) {
      return PropertyConstness::kMutable;
    }
  }
  return PropertyConstness::kConst;
}

}  // namespace

ReduceResult MaglevGraphBuilder::BuildLoadField(
    compiler::PropertyAccessInfo const& access_info,
    ValueNode* lookup_start_object, compiler::NameRef name) {
  compiler::OptionalJSObjectRef constant_holder =
      TryGetConstantDataFieldHolder(access_info, lookup_start_object);
  if (constant_holder) {
    if (access_info.field_representation().IsDouble()) {
      std::optional<Float64> constant =
          TryFoldLoadConstantDoubleField(constant_holder.value(), access_info);
      if (constant.has_value()) {
        return GetFloat64Constant(constant.value());
      }
    } else {
      compiler::OptionalObjectRef constant =
          TryFoldLoadConstantDataField(constant_holder.value(), access_info);
      if (constant.has_value()) {
        return GetConstant(constant.value());
      }
    }
  }
  // Resolve property holder.
  ValueNode* load_source;
  if (access_info.holder().has_value()) {
    load_source = GetConstant(access_info.holder().value());
  } else {
    load_source = lookup_start_object;
  }

  FieldIndex field_index = access_info.field_index();
  if (!field_index.is_inobject()) {
    // The field is in the property array, first load it from there.
    GET_VALUE_OR_ABORT(
        load_source, BuildLoadTaggedField(
                         load_source, offsetof(JSReceiver, properties_or_hash_),
                         NodeType::kAnyHeapObject));
    if (is_turbolev()) {
      // We record a map hint for Turbolev so that LateEscapeAnalysis knows that
      // we just loaded a property array, which means that it can't alias with
      // anything that isn't a property array itself.
      // TODO(dmercadier): also record from which object this property array
      // came from, since 2 property array maps for objects with different maps
      // cannot alias.
      RETURN_IF_ABORT(AddNewNode<AssumeMap>(
          {load_source},
          compiler::ZoneRefSet<Map>(broker()->property_array_map())));
    }
  }

  // Do the load.
  if (field_index.is_double()) {
    ValueNode* heap_number;
    GET_VALUE_OR_ABORT(
        heap_number,
        AddNewNode<LoadTaggedField>(
            {load_source}, field_index.offset(), NodeType::kHeapNumber,
            PropertyConstness::kMutable, PropertyKey::DoubleField(name),
            IsArrayLength::kNo, compiler::OptionalMapRef{}));
    return AddNewNode<LoadFloat64>(
        {heap_number}, static_cast<int>(offsetof(HeapNumber, value_)));
  }

  compiler::OptionalMapRef stable_field_map;
  if (access_info.field_representation().IsHeapObject() &&
      access_info.field_map().has_value() &&
      access_info.field_map().value().is_stable()) {
    stable_field_map = access_info.field_map();
  }
  const auto node_type =
      NodeTypeFromAccessInfo(this->broker(), access_info, stable_field_map);
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, BuildLoadTaggedField(load_source, field_index.offset(), node_type,
                                  AccessInfoGuaranteedConst(access_info), name,
                                  IsArrayLength::kNo, stable_field_map));

  ABORT_IF_EMPTY_TYPE(value);
  DCHECK(NodeTypeIs(GetType(value), node_type));
  return value;
}

ValueNode* MaglevGraphBuilder::BuildLoadFixedArrayLength(
    ValueNode* fixed_array) {
  // We won't try to reason about the type of the FixedArray and thus also
  // cannot end up with an empty type for it.
  DCHECK(!IsEmptyNodeType(GetType(fixed_array)));
  ValueNode* length;
  GET_VALUE(length, AddNewNode<LoadInt32>(
                        {fixed_array},
                        static_cast<int>(offsetof(FixedArray, length_))));
  return length;
}

ReduceResult MaglevGraphBuilder::BuildLoadJSDataViewByteLength(
    ValueNode* js_data_view) {
  return reducer_.BuildLoadJSDataViewByteLength(js_data_view);
}

ReduceResult MaglevGraphBuilder::BuildLoadJSDataViewDataPointer(
    ValueNode* js_data_view) {
  return reducer_.BuildLoadJSDataViewDataPointer(js_data_view);
}

ReduceResult MaglevGraphBuilder::BuildLoadJSFunctionFeedbackCell(
    ValueNode* closure) {
  DCHECK(NodeTypeIs(GetType(closure), NodeType::kJSFunction));
  if (auto constant = TryGetConstant<JSFunction>(closure)) {
    return GetConstant(constant->raw_feedback_cell(broker()));
  }
  if (auto fast_closure = closure->TryCast<FastCreateClosure>()) {
    return GetConstant(fast_closure->feedback_cell());
  }
  if (auto slow_closure = closure->TryCast<CreateClosure>()) {
    return GetConstant(slow_closure->feedback_cell());
  }
  // The feedback cell is only set when the JSFunction is allocated, or via
  // LiveEdit, but that doesn't concern optimized code, so treat it as const.
  return BuildLoadTaggedField(closure, offsetof(JSFunction, feedback_cell_),
                              NodeType::kAnyHeapObject,
                              PropertyConstness::kConst);
}

ReduceResult MaglevGraphBuilder::BuildLoadJSFunctionContext(
    ValueNode* closure) {
  DCHECK(NodeTypeIs(GetType(closure), NodeType::kJSFunction));
  if (auto constant = TryGetConstant<JSFunction>(closure)) {
    return GetConstant(constant->context(broker()));
  }
  if (auto fast_closure = closure->TryCast<FastCreateClosure>()) {
    return fast_closure->ContextInput().node();
  }
  if (auto slow_closure = closure->TryCast<CreateClosure>()) {
    return slow_closure->ContextInput().node();
  }
  return BuildLoadTaggedField(closure, offsetof(JSFunction, context_),
                              NodeType::kContext, PropertyConstness::kConst);
}

ReduceResult MaglevGraphBuilder::BuildExtendPropertiesBackingStore(
    compiler::MapRef map, ValueNode* receiver, ValueNode* property_array) {
  FieldStorageLocation offset = map.NextFreeFieldStorageLocation();
  // Under normal circumstances the next free field storage location is out of
  // object, and its offset is larger than
  // OFFSET_OF_DATA_START(FixedArray) / kTaggedSize. However, an attacker able
  // to corrupt heap memory can break either invariant, in which case we would
  // get confused here and potentially cause a sandbox violation. These CHECKs
  // defend against that.
  SBXCHECK(!offset.is_in_object);
  int length =
      offset.offset_in_words - OFFSET_OF_DATA_START(FixedArray) / kTaggedSize;
  SBXCHECK_GE(length, 0);
  return AddNewNode<ExtendPropertiesBackingStore>({property_array, receiver},
                                                  map, length);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildStoreField(
    compiler::PropertyAccessInfo const& access_info, ValueNode* receiver,
    compiler::AccessMode access_mode, compiler::NameRef name) {
  FieldIndex field_index = access_info.field_index();
  Representation field_representation = access_info.field_representation();

  compiler::OptionalMapRef original_map;
  if (access_info.HasTransitionMap()) {
    compiler::MapRef transition = access_info.transition_map().value();
    auto back_pointer = transition.GetBackPointer(broker());
    if (!back_pointer.has_value()) {
      return ReduceResult::Fail();
    }
    original_map = back_pointer->AsMap();

    if (original_map->UnusedPropertyFields() == 0) {
      DCHECK(!field_index.is_inobject());
    }
    if (!field_index.is_inobject()) {
      // If slack tracking ends after this compilation started but before it's
      // finished, then {original_map} could be out-of-sync with {transition}.
      // In particular, its UnusedPropertyFields could be non-zero, which would
      // lead us to not extend the property backing store, while the underlying
      // Map has actually zero UnusedPropertyFields. Thus, we install a
      // dependency on {orininal_map} now, so that if such a situation happens,
      // we'll throw away the code.
      broker()->dependencies()->DependOnNoSlackTrackingChange(*original_map);
    }
  } else if (access_info.IsFastDataConstant() &&
             access_mode != compiler::AccessMode::kStoreInLiteral) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kStoreToConstant);
  }

  ValueNode* value = GetAccumulator();
  if (field_representation.IsSmi()) {
    RETURN_IF_ABORT(GetAccumulatorSmi(UseReprHintRecording::kDoNotRecord));
  } else if (field_representation.IsDouble()) {
    GET_VALUE_OR_ABORT(value, GetFloat64(value));
  } else if (field_representation.IsHeapObject()) {
    // Emit a map check for the field type, if needed, otherwise just a
    // HeapObject check.
    if (access_info.field_map().has_value()) {
      RETURN_IF_ABORT(BuildCheckMaps(
          value, base::VectorOf({access_info.field_map().value()})));
    } else {
      RETURN_IF_ABORT(BuildCheckHeapObject(value));
    }
  }

  ValueNode* store_target;
  if (field_index.is_inobject()) {
    store_target = receiver;
  } else {
    // The field is in the property array, first load it from there.
    GET_VALUE_OR_ABORT(store_target,
                       BuildLoadTaggedField(
                           receiver, offsetof(JSReceiver, properties_or_hash_),
                           NodeType::kAnyHeapObject));
    if (original_map && original_map->UnusedPropertyFields() == 0) {
      GET_VALUE_OR_ABORT(store_target,
                         BuildExtendPropertiesBackingStore(
                             *original_map, receiver, store_target));
    }
  }

#ifdef DEBUG
  if (!access_info.HasTransitionMap() && access_info.IsFastDataConstant()) {
    // In Maglev, only VisitDefineNamedOwnPropertyInLiteral passes
    // AccessMode::kStoreInLiteral to TryBuildStoreField, and store_target is
    // only an Allocation when the literal was allocated from a
    // boilerplate via CreateObjectLiteral (!clone_object_spread), where
    // BytecodeGenerator::VisitObjectLiteral guarantees the boilerplate slot is
    // uninitialized. Note that the representation in vobject may differ from
    // field_representation if the literal's map changed after
    // CreateObjectLiteral (e.g. via Runtime::kInternalSetPrototype for
    // __proto__) or was generalized in-place concurrently.
    DCHECK_EQ(access_mode, compiler::AccessMode::kStoreInLiteral);
    DCHECK_EQ(iterator_.current_bytecode(),
              interpreter::Bytecode::kDefineNamedOwnPropertyInLiteral);
    if (Allocation* alloc = store_target->TryCast<Allocation>()) {
      VirtualObject* vobject = alloc->object();
      ValueNode* existing = vobject->get(field_index.offset());
      bool is_uninitialized_double =
          existing->Is<Allocation>() &&
          existing->Cast<Allocation>()->object()->map()->equals(
              broker()->uninitialized_heap_number_map());
      bool is_uninitialized_tagged =
          (existing->Is<RootConstant>() &&
           existing->Cast<RootConstant>()->index() ==
               RootIndex::kUninitializedValue) ||
          (existing->Is<HeapConstant>() && existing->Cast<HeapConstant>()
                                               ->object()
                                               .IsUninitializedHeapNumber());
      DCHECK(is_uninitialized_double || is_uninitialized_tagged);
    }
  }
#endif

  if (field_representation.IsDouble()) {
    if (access_info.HasTransitionMap()) {
      // Allocate the mutable double box owned by the field.
      ValueNode* heapnumber_value;
      GET_VALUE_OR_ABORT(
          heapnumber_value,
          reducer_.BuildInlinedAllocation(reducer_.CreateHeapNumber(value)));
      RETURN_IF_ABORT(BuildStoreTaggedField(
          store_target, heapnumber_value, field_index.offset(),
          StoreTaggedMode::kTransitioning, PropertyKey::DoubleField(name)));
      return reducer_.BuildStoreMap(receiver,
                                    access_info.transition_map().value(),
                                    StoreMap::Kind::kTransitioning);
    } else {
      ValueNode* heap_number;
      GET_VALUE_OR_ABORT(
          heap_number,
          AddNewNode<LoadTaggedField>(
              {store_target}, field_index.offset(), NodeType::kHeapNumber,
              PropertyConstness::kMutable, PropertyKey::DoubleField(name),
              IsArrayLength::kNo, compiler::OptionalMapRef{}));
      RETURN_IF_ABORT(AddNewNode<StoreFloat64>(
          {heap_number, value},
          static_cast<int>(offsetof(HeapNumber, value_))));
      if (IsDefiningStore(access_mode)) {
        // Use kInitializing since transitioning an UninitializedHeapNumber to
        // HeapNumber cannot invalidate any unstable maps in KnownNodeAspects.
        RETURN_IF_ABORT(reducer_.BuildStoreMap(heap_number,
                                               broker()->heap_number_map(),
                                               StoreMap::Kind::kInitializing));
      }
      return ReduceResult::Done();
    }
  }

  StoreTaggedMode store_mode = access_info.HasTransitionMap()
                                   ? StoreTaggedMode::kTransitioning
                                   : StoreTaggedMode::kDefault;
  if (field_representation.IsSmi()) {
    RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
        store_target, value, field_index.offset(), store_mode, name));
  } else {
    DCHECK(field_representation.IsHeapObject() ||
           field_representation.IsTagged());
    RETURN_IF_ABORT(BuildStoreTaggedField(
        store_target, value, field_index.offset(), store_mode, name));
  }
  if (access_info.HasTransitionMap()) {
    RETURN_IF_ABORT(reducer_.BuildStoreMap(receiver,
                                           access_info.transition_map().value(),
                                           StoreMap::Kind::kTransitioning));
  }

  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildLoadConstantDictionaryProperty(
    ValueNode* lookup_start_object, ValueNode* receiver, ValueNode* load_source,
    compiler::NameRef name, const compiler::PropertyAccessInfo& access_info) {
  DCHECK(access_info.IsDictionaryDataField());
  if (!v8_flags.dict_property_const_folding) return MaybeReduceResult::Fail();
  compiler::OptionalJSObjectRef constant_holder = access_info.holder();
  if (!constant_holder.has_value() && receiver == lookup_start_object) {
    if (auto c = TryGetConstant<JSObject>(lookup_start_object)) {
      compiler::MapRef c_map = c->map(broker());
      if (std::find_if(access_info.lookup_start_object_maps().begin(),
                       access_info.lookup_start_object_maps().end(),
                       [&](compiler::MapRef map) {
                         return map.equals(c_map);
                       }) != access_info.lookup_start_object_maps().end()) {
        constant_holder = c;
      }
    }
  }
  if (!constant_holder.has_value()) return MaybeReduceResult::Fail();

  auto const_prop = constant_holder->GetOwnConstantDictionaryPropertyAndDict(
      broker(), name, access_info.dictionary_index());
  if (!const_prop.has_value()) return MaybeReduceResult::Fail();

  ValueNode* backing_store;
  GET_VALUE_OR_ABORT(
      backing_store,
      BuildLoadTaggedField(load_source,
                           offsetof(JSReceiver, properties_or_hash_)));
  RETURN_IF_ABORT(BuildCheckValueByReference(
      backing_store, const_prop->dictionary, DeoptimizeReason::kWrongValue));

  // `dict_index` was bounds-checked against `const_prop->dictionary` during
  // compilation, and a NameDictionary never shrinks in place (shrinking
  // allocates a new dictionary), so no runtime bounds check is needed before
  // loading from `dict_node`.
  ValueNode* dict_node = GetConstant(const_prop->dictionary);
  InternalIndex dict_index = access_info.dictionary_index();
  ValueNode* loaded_key;
  GET_VALUE_OR_ABORT(
      loaded_key,
      BuildLoadTaggedField(
          dict_node, compiler::NameDictionaryRef::KeyOffsetAt(dict_index)));
  RETURN_IF_ABORT(BuildCheckValueByReference(loaded_key, name,
                                             DeoptimizeReason::kWrongName));

  ValueNode* loaded_value;
  GET_VALUE_OR_ABORT(
      loaded_value,
      BuildLoadTaggedField(
          dict_node, compiler::NameDictionaryRef::ValueOffsetAt(dict_index)));
  RETURN_IF_ABORT(BuildCheckNumericalValueOrByReference(
      loaded_value, const_prop->value, DeoptimizeReason::kWrongValue));

  ValueNode* result = GetConstant(const_prop->value);
  reducer_.RecordKnownProperty(lookup_start_object, name, result,
                               PropertyConstness::kMutable,
                               compiler::AccessMode::kLoad);
  return result;
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyLoad(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::PropertyAccessInfo const& access_info,
    compiler::FeedbackSource const& feedback_source) {
  if (access_info.holder().has_value() && !access_info.HasDictionaryHolder()) {
    broker()->dependencies()->DependOnStablePrototypeChains(
        access_info.lookup_start_object_maps(), kStartAtPrototype,
        access_info.holder().value());
  }

  switch (access_info.kind()) {
    case compiler::PropertyAccessInfo::kInvalid:
      UNREACHABLE();
    case compiler::PropertyAccessInfo::kNotFound:
      return GetRootConstant(RootIndex::kUndefinedValue);
    case compiler::PropertyAccessInfo::kDataField:
    case compiler::PropertyAccessInfo::kFastDataConstant: {
      ValueNode* result;
      GET_VALUE_OR_ABORT(
          result, BuildLoadField(access_info, lookup_start_object, name));
      reducer_.RecordKnownProperty(lookup_start_object, name, result,
                                   AccessInfoGuaranteedConst(access_info),
                                   compiler::AccessMode::kLoad);
      return result;
    }
    case compiler::PropertyAccessInfo::kDictionaryDataField: {
      ValueNode* load_source = access_info.holder().has_value()
                                   ? GetConstant(access_info.holder().value())
                                   : lookup_start_object;
      RETURN_IF_DONE(TryBuildLoadConstantDictionaryProperty(
          lookup_start_object, receiver, load_source, name, access_info));
      ValueNode* result;
      GET_VALUE_OR_ABORT(
          result, AddNewNode<LoadDictionaryField>(
                      {GetContext(), load_source, receiver}, name,
                      access_info.dictionary_index().as_int(), feedback_source,
                      receiver != lookup_start_object));
      return result;
    }
    case compiler::PropertyAccessInfo::kDictionaryProtoDataConstant: {
      compiler::OptionalObjectRef constant =
          TryFoldLoadDictPrototypeConstant(access_info);
      if (!constant.has_value()) return {};
      return GetConstant(constant.value());
    }
    case compiler::PropertyAccessInfo::kFastAccessorConstant:
    case compiler::PropertyAccessInfo::kDictionaryProtoAccessorConstant:
      return TryBuildPropertyGetterCall(access_info, receiver,
                                        lookup_start_object);
    case compiler::PropertyAccessInfo::kModuleExport: {
      ValueNode* cell = GetConstant(access_info.constant().value().AsCell());
      return BuildLoadTaggedField(cell, offsetof(Cell, maybe_value_));
    }
    case compiler::PropertyAccessInfo::kStringLength: {
      DCHECK_EQ(receiver, lookup_start_object);
      ValueNode* result;
      GET_VALUE_OR_ABORT(result, BuildLoadStringLength(receiver));
      reducer_.RecordKnownProperty(lookup_start_object, name, result,
                                   AccessInfoGuaranteedConst(access_info),
                                   compiler::AccessMode::kLoad);
      return result;
    }
    case compiler::PropertyAccessInfo::kStringWrapperLength: {
      // TODO(dmercadier): update KnownNodeInfo.
      ValueNode* string;
      GET_VALUE_OR_ABORT(
          string, BuildLoadTaggedField(lookup_start_object,
                                       offsetof(JSPrimitiveWrapper, value_),
                                       NodeType::kString));
      return AddNewNode<StringLength>({string});
    }
    case compiler::PropertyAccessInfo::kTypedArrayLength: {
      CHECK(!IsRabGsabTypedArrayElementsKind(access_info.elements_kind()));
      if (receiver != lookup_start_object) {
        // The getter uses the receiver, which may itself be a TypedArray.
        // The access info only describes the lookup-start object.
        return {};
      }
      if (!broker()->dependencies()->DependOnArrayBufferDetachingProtector()) {
        RETURN_IF_ABORT(AddNewNode<CheckTypedArrayValid>(
            {lookup_start_object}, TypedArrayAccessMode::kRead));
      }
      return BuildLoadTypedArrayLength(lookup_start_object,
                                       access_info.elements_kind());
    }
  }
  UNREACHABLE();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyStore(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::PropertyAccessInfo const& access_info,
    compiler::AccessMode access_mode) {
  if (access_info.holder().has_value()) {
    broker()->dependencies()->DependOnStablePrototypeChains(
        access_info.lookup_start_object_maps(), kStartAtPrototype,
        access_info.holder().value());
  }

  switch (access_info.kind()) {
    case compiler::PropertyAccessInfo::kFastAccessorConstant: {
      return TryBuildPropertySetterCall(access_info, receiver,
                                        lookup_start_object, GetAccumulator());
    }
    case compiler::PropertyAccessInfo::kDataField:
    case compiler::PropertyAccessInfo::kFastDataConstant: {
      MaybeReduceResult res =
          TryBuildStoreField(access_info, receiver, access_mode, name);
      if (res.IsDone()) {
        reducer_.RecordKnownProperty(
            receiver, name, current_interpreter_frame_.accumulator(),
            AccessInfoGuaranteedConst(access_info), access_mode);
        return res;
      }
      return {};
    }
    case compiler::PropertyAccessInfo::kInvalid:
    case compiler::PropertyAccessInfo::kNotFound:
    case compiler::PropertyAccessInfo::kDictionaryDataField:
    case compiler::PropertyAccessInfo::kDictionaryProtoDataConstant:
    case compiler::PropertyAccessInfo::kDictionaryProtoAccessorConstant:
    case compiler::PropertyAccessInfo::kModuleExport:
    case compiler::PropertyAccessInfo::kStringLength:
    case compiler::PropertyAccessInfo::kStringWrapperLength:
    case compiler::PropertyAccessInfo::kTypedArrayLength:
      UNREACHABLE();
  }
  UNREACHABLE();
}

RootConstant* MaglevGraphBuilder::BuildPropertyTest(
    compiler::PropertyAccessInfo const& access_info) {
  // TODO(v8:11457): Support property tests for dictionary mode prototypes.
  DCHECK(!access_info.HasDictionaryHolder());

  if (access_info.holder().has_value()) {
    broker()->dependencies()->DependOnStablePrototypeChains(
        access_info.lookup_start_object_maps(), kStartAtPrototype,
        access_info.holder().value());
  }

  return GetRootConstant(access_info.IsNotFound() ? RootIndex::kFalseValue
                                                  : RootIndex::kTrueValue);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildPropertyAccess(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::PropertyAccessInfo const& access_info,
    compiler::AccessMode access_mode,
    compiler::FeedbackSource const& feedback_source) {
  switch (access_mode) {
    case compiler::AccessMode::kLoad:
      return TryBuildPropertyLoad(receiver, lookup_start_object, name,
                                  access_info, feedback_source);
    case compiler::AccessMode::kStore:
    case compiler::AccessMode::kStoreInLiteral:
    case compiler::AccessMode::kDefine:
      DCHECK_EQ(receiver, lookup_start_object);
      return TryBuildPropertyStore(receiver, lookup_start_object, name,
                                   access_info, access_mode);
    case compiler::AccessMode::kHas:
      DCHECK_EQ(receiver, lookup_start_object);
      return BuildPropertyTest(access_info);
  }
  UNREACHABLE();
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildNamedAccess(
    ValueNode* receiver, ValueNode* lookup_start_object,
    compiler::NamedAccessFeedback const& feedback,
    compiler::FeedbackSource const& feedback_source,
    compiler::AccessMode access_mode,
    GenericAccessFunc&& build_generic_access) {
  auto try_build_megamorphic_access = [&]() -> MaybeReduceResult {
    if (!feedback.maps().empty() || receiver != lookup_start_object) return {};
    switch (access_mode) {
      case compiler::AccessMode::kLoad:
        return BuildCallBuiltinWithTaggedInputs<Builtin::kLoadIC_Megamorphic>(
            {receiver, GetConstant(feedback.name())}, feedback_source);
      case compiler::AccessMode::kStore:
        DCHECK(IsSetNamedICKind(feedback.slot_kind()));
        return BuildCallBuiltinWithTaggedInputs<Builtin::kStoreIC_Megamorphic>(
            {receiver, GetConstant(feedback.name()), GetAccumulator()},
            feedback_source);
      case compiler::AccessMode::kHas:
        return BuildCallBuiltinWithTaggedInputs<
            Builtin::kKeyedHasIC_Megamorphic>(
            {receiver, GetConstant(feedback.name())});
      case compiler::AccessMode::kDefine:
      case compiler::AccessMode::kStoreInLiteral:
        return {};
    }
  };

  compiler::ZoneRefSet<Map> inferred_maps;

  bool has_deprecated_map_without_migration_target = false;
  if (compiler::OptionalHeapObjectRef c =
          TryGetConstant<HeapObject>(lookup_start_object)) {
    if (c.value().IsAnyHole()) return {};
    if (c.value().IsJSFunctionWithPrototype() &&
        feedback.name().equals(broker()->prototype_string())) {
      compiler::JSFunctionRef function = c.value().AsJSFunction();
      if (!function.has_instance_prototype(broker()) ||
          function.PrototypeRequiresRuntimeLookup(broker()) ||
          access_mode != compiler::AccessMode::kLoad) {
        return try_build_megamorphic_access();
      }
      compiler::HeapObjectRef prototype =
          broker()->dependencies()->DependOnPrototypeProperty(function);
      return GetConstant(prototype);
    }
    compiler::MapRef constant_map = c.value().map(broker());
    inferred_maps = compiler::ZoneRefSet<Map>(constant_map);
  } else if (feedback.maps().empty()) {
    // The IC is megamorphic.

    // We can't do megamorphic loads for lookups where the lookup start isn't
    // the receiver (e.g. load from super).
    if (receiver != lookup_start_object) return {};

    // Use known possible maps if we have any.
    MapInference inference(this, lookup_start_object, MapInference::kOnlyFresh);
    // Require fresh maps here to avoid overeager speculation.
    auto possible_maps = inference.TryGetPossibleMaps();
    if (possible_maps.has_value()) {
      // Map checks are inserted below independently.
      inferred_maps = *possible_maps;
    } else {
      // If we have no known maps, make the access megamorphic.
      return try_build_megamorphic_access();
    }
  } else {
    // TODO(leszeks): This is doing duplicate work with BuildCheckMaps,
    // consider passing the merger into there.
    KnownMapsMerger<ZoneVector<compiler::MapRef>> merger(broker(), zone(),
                                                         feedback.maps());
    merger.IntersectWithKnownNodeAspects(lookup_start_object,
                                         known_node_aspects());
    inferred_maps = merger.intersect_set();
    has_deprecated_map_without_migration_target =
        feedback.has_deprecated_map_without_migration_target();
  }

  if (inferred_maps.is_empty()) {
    return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }

  // Check if we have an access o.x or o.x=v where o is the target native
  // contexts' global proxy, and turn that into a direct access to the
  // corresponding global object instead.
  if (inferred_maps.size() == 1) {
    compiler::MapRef lookup_start_object_map = inferred_maps[0];
    compiler::NativeContextRef native_context =
        broker()->target_native_context();
    if (lookup_start_object_map.equals(
            native_context.global_proxy_object(broker()).map(broker()))) {
      if (!native_context.GlobalIsDetached(broker())) {
        compiler::OptionalPropertyCellRef cell =
            native_context.global_object(broker()).GetPropertyCell(
                broker(), feedback.name(), access_mode);
        if (!cell.has_value()) return try_build_megamorphic_access();
        // Note: The map check generated below ensures that we will deopt
        // when/if GlobalIsDetached becomes true.
        auto check_maps = [&]() {
          return BuildCheckMaps(lookup_start_object,
                                base::VectorOf({lookup_start_object_map}), {},
                                has_deprecated_map_without_migration_target);
        };
        if (access_mode == compiler::AccessMode::kLoad) {
          RETURN_IF_DONE(TryBuildPropertyCellLoad(*cell, check_maps));
        } else if (access_mode == compiler::AccessMode::kStore) {
          DCHECK_EQ(receiver, lookup_start_object);
          RETURN_IF_DONE(TryBuildPropertyCellStore(*cell, check_maps));
        }
        return try_build_megamorphic_access();
      }
    }
  }

  ZoneVector<compiler::PropertyAccessInfo> access_infos(zone());
  ZoneVector<compiler::PropertyAccessInfo> access_infos_for_feedback(zone());

  for (compiler::MapRef map : inferred_maps) {
    if (map.is_deprecated()) continue;

    compiler::OptionalObjectRef handler;
    auto it = std::find(feedback.maps().begin(), feedback.maps().end(), map);
    if (it != feedback.maps().end()) {
      size_t idx = std::distance(feedback.maps().begin(), it);
      if (idx < feedback.handlers().size()) {
        handler = feedback.handlers()[idx];
      }
    }

    compiler::PropertyAccessInfo access_info = broker()->GetPropertyAccessInfo(
        map, feedback.name(), access_mode, handler);
    access_infos_for_feedback.push_back(access_info);
  }

  compiler::AccessInfoFactory access_info_factory(broker(), zone());
  if (!access_info_factory.FinalizePropertyAccessInfos(
          access_infos_for_feedback, access_mode, &access_infos)) {
    return try_build_megamorphic_access();
  }

  // Check for monomorphic case.
  if (access_infos.size() == 1) {
    compiler::PropertyAccessInfo& access_info = access_infos.front();
    base::Vector<const compiler::MapRef> maps =
        base::VectorOf(access_info.lookup_start_object_maps());
    if (HasOnlyStringMaps(maps)) {
      // Check for string maps before checking if we need to do an access
      // check. Primitive strings always get the prototype from the native
      // context they're operated on, so they don't need the access check.
      RETURN_IF_ABORT(BuildCheckString(lookup_start_object));
    } else if (HasOnlyNumberMaps(maps)) {
      RETURN_IF_ABORT(BuildCheckNumber(lookup_start_object));
    } else {
      RETURN_IF_ABORT(
          BuildCheckMaps(lookup_start_object, maps, {},
                         has_deprecated_map_without_migration_target));
    }

    // Generate the actual property
    RETURN_IF_DONE(TryBuildPropertyAccess(receiver, lookup_start_object,
                                          feedback.name(), access_info,
                                          access_mode, feedback_source));
    return try_build_megamorphic_access();
  } else {
    auto build_fallback = [&]() -> ReduceResult {
      RETURN_IF_DONE(try_build_megamorphic_access());
      return build_generic_access();
    };
    // TODO(victorgomes): Unify control flow logic with
    // TryBuildPolymorphicElementAccess.
    return TryBuildPolymorphicPropertyAccess(
        receiver, lookup_start_object, feedback, feedback_source, access_mode,
        access_infos, build_fallback);
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildHomomorphicLoadWithKnownMaps(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::FeedbackSource const& feedback_source) {
  NodeType object_type = GetType(lookup_start_object);
  if (IsEmptyNodeType(object_type)) {
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }
  if (!NodeTypeIs(object_type, NodeType::kAnyHeapObject,
                  NodeTypeIsVariant::kDefault)) {
    return {};
  }
  MapInference inference(this, lookup_start_object, MapInference::kOnlyFresh);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps || possible_maps->is_empty()) return {};

  std::optional<compiler::PropertyAccessInfo> merged_info;
  for (compiler::MapRef map : *possible_maps) {
    if (map.is_deprecated() ||
        map.instance_type() <= LAST_SPECIAL_RECEIVER_TYPE) {
      return {};
    }
    compiler::PropertyAccessInfo info =
        broker()->GetPropertyAccessInfo(map, name, compiler::AccessMode::kLoad);
    if ((!info.IsDataField() && !info.IsFastDataConstant()) ||
        info.holder().has_value()) {
      return {};
    }
    if (!merged_info.has_value()) {
      merged_info = info;
    } else if (!merged_info->Merge(&info, compiler::AccessMode::kLoad,
                                   zone())) {
      return {};
    }
  }
  DCHECK(merged_info.has_value());

  merged_info->RecordDependencies(broker()->dependencies());
  return TryBuildPropertyAccess(receiver, lookup_start_object, name,
                                *merged_info, compiler::AccessMode::kLoad,
                                feedback_source);
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildHomomorphicNamedAccess(
    ValueNode* receiver, ValueNode* lookup_start_object,
    compiler::HomomorphicPropertyAccessFeedback const& feedback,
    compiler::FeedbackSource const& feedback_source,
    compiler::AccessMode access_mode,
    GenericAccessFunc&& build_generic_access) {
  Tagged<Smi> handler = feedback.handler();
  bool is_inobject = LoadHandler::IsInobjectBits::decode(handler.value());
  bool is_double = LoadHandler::IsDoubleBits::decode(handler.value());
  int offset_in_words =
      LoadHandler::StorageOffsetInWordsBits::decode(handler.value());
  int descriptor_index =
      LoadHandler::DescriptorIndexBits::decode(handler.value());

  if (descriptor_index == LoadHandler::kArrayLengthFieldDescriptorIndex) {
    RETURN_IF_ABORT(BuildCheckInstanceType(
        lookup_start_object, NodeType::kJSArray, JS_ARRAY_TYPE, JS_ARRAY_TYPE));
    return BuildLoadJSArrayLength(lookup_start_object, NodeType::kNumber);
  }

  DCHECK_EQ(access_mode, compiler::AccessMode::kLoad);
  RETURN_IF_DONE(TryBuildHomomorphicLoadWithKnownMaps(
      receiver, lookup_start_object, feedback.name(), feedback_source));

  MaybeReduceResult folded = reducer_.TryFoldCheckHomomorphicMap(
      lookup_start_object, feedback.name(), handler.value());
  RETURN_IF_ABORT(folded);
  if (!folded.IsDone()) {
    // Narrow KNA before emitting the check to capture the pre-check `old_type`
    // for GetCheckType (and avoid an AssumeType node; KNA recomputation
    // re-derives kJSReceiver from CheckHomomorphicMap). This cannot contradict
    // because TryFoldCheckHomomorphicMap already aborted/deopted on empty or
    // non-JSReceiver types.
    NodeType old_type;
    [[maybe_unused]] EnsureTypeResult ensure_result =
        known_node_aspects().EnsureType(broker(), lookup_start_object,
                                        NodeType::kJSReceiver, &old_type);
    DCHECK_NE(ensure_result, EnsureTypeResult::kContradiction);
    RETURN_IF_ABORT(AddNewNode<CheckHomomorphicMap>(
        {lookup_start_object}, feedback.name(), feedback.homomorphic_array(),
        handler.value(), GetCheckType(old_type)));
  }

  ValueNode* holder = lookup_start_object;
  if (!is_inobject) {
    GET_VALUE_OR_ABORT(
        holder,
        BuildLoadTaggedField(holder, offsetof(JSReceiver, properties_or_hash_),
                             NodeType::kAnyHeapObject));
  }
  ValueNode* result;
  GET_VALUE_OR_ABORT(result,
                     BuildLoadTaggedField(holder, kTaggedSize * offset_in_words,
                                          NodeType::kUnknown));
  if (is_double) {
    RETURN_IF_ABORT(BuildCheckInstanceType(result, NodeType::kHeapNumber,
                                           HEAP_NUMBER_TYPE, HEAP_NUMBER_TYPE));
    GET_VALUE_OR_ABORT(
        result, AddNewNode<LoadFloat64>(
                    {result}, static_cast<int>(offsetof(HeapNumber, value_))));
  }
  return result;
}

ReduceResult MaglevGraphBuilder::GetInt32ElementIndex(ValueNode* object) {
  return reducer_.GetInt32ElementIndex(object);
}

// TODO(victorgomes): Consider caching the values and adding an
// uint32_alternative in node_info.
ReduceResult MaglevGraphBuilder::GetUint32ElementIndex(ValueNode* object) {
  // Don't record a Uint32 Phi use here, since the tagged path goes via
  // GetInt32ElementIndex, making this an Int32 Phi use.

  switch (object->properties().value_representation()) {
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      // TODO(victorgomes): Consider creating a CheckedObjectToUnsignedIndex.
      if (SmiConstant* constant = object->TryCast<SmiConstant>()) {
        int32_t value = constant->value().value();
        if (value < 0) {
          return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kNotUint32);
        }
        return GetUint32Constant(value);
      }
      ValueNode* index;
      GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(object));
      return AddNewNodeNoInputConversion<CheckedInt32ToUint32>({index});
    }

    case ValueRepresentation::kInt32:
      if (auto constant = TryGetInt32Constant(object)) {
        if (*constant < 0) {
          return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kNotUint32);
        }
        return GetUint32Constant(*constant);
      }
      return AddNewNodeNoInputConversion<CheckedInt32ToUint32>({object});

    case ValueRepresentation::kUint32:
      return object;

    case ValueRepresentation::kFloat64:
      if (auto constant = TryGetFloat64Constant(object, NodeType::kNumber)) {
        uint32_t uint32_value;
        if (!DoubleToUint32IfEqualToSelf(constant->get_scalar(),
                                         &uint32_value)) {
          return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kNotUint32);
        }
        if (Smi::IsValid(uint32_value)) {
          return GetUint32Constant(uint32_value);
        }
      }
      return AddNewNodeNoInputConversion<CheckedFloat64ToUint32>({object});

    case ValueRepresentation::kHoleyFloat64:
      return AddNewNodeNoInputConversion<CheckedHoleyFloat64ToUint32>({object});

    case ValueRepresentation::kIntPtr:
      return AddNewNodeNoInputConversion<CheckedIntPtrToUint32>({object});

    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildElementAccessOnString(
    ValueNode* object, ValueNode* index_object,
    const compiler::ElementAccessFeedback& access_feedback,
    compiler::KeyedAccessMode const& keyed_mode) {
  // Strings are immutable and `in` cannot be used on strings
  if (keyed_mode.access_mode() != compiler::AccessMode::kLoad) {
    return {};
  }

  RETURN_IF_DONE(reducer_.TryReduceConstantStringAt(object, index_object,
                                                    StringAtOOBMode::kElement));

  // Ensure that {object} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(object));

  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(object));
  ValueNode* index;
  GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index_object));
  auto emit_load = [&]() -> ReduceResult {
    return AddNewNode<StringAt>({object, index});
  };

  if (LoadModeHandlesOOB(keyed_mode.load_mode()) &&
      broker()->dependencies()->DependOnNoElementsProtector()) {
    ValueNode* positive_index;
    GET_VALUE_OR_ABORT(positive_index, GetUint32ElementIndex(index));
    ValueNode* uint32_length;
    GET_VALUE_OR_ABORT(uint32_length,
                       AddNewNode<UnsafeInt32ToUint32>({length}));
    return Select(
        [&](BranchBuilder& builder) {
          return BuildBranchIfUint32Compare(builder, Operation::kLessThan,
                                            positive_index, uint32_length);
        },
        emit_load, [&] { return GetRootConstant(RootIndex::kUndefinedValue); });
  } else {
    RETURN_IF_ABORT(TryBuildCheckInt32Condition(
        index, length, AssertCondition::kUnsignedLessThan,
        DeoptimizeReason::kOutOfBounds));
    return emit_load();
  }
}

ReduceResult MaglevGraphBuilder::BuildLoadTypedArrayLength(
    ValueNode* object, ElementsKind elements_kind) {
  DCHECK(IsTypedArrayOrRabGsabTypedArrayElementsKind(elements_kind));
  bool is_variable_length = IsRabGsabTypedArrayElementsKind(elements_kind);
  PropertyConstness constness =
      (!is_variable_length && !v8_flags.track_array_buffer_views)
          ? PropertyConstness::kConst
          : PropertyConstness::kMutable;

  if (!is_variable_length) {
    if (auto const_object = TryGetConstant<JSTypedArray>(object)) {
      auto const_typed_array = const_object.value();
      if (!const_typed_array.is_on_heap() &&
          !IsRabGsabTypedArrayElementsKind(
              const_typed_array.elements_kind(broker()))) {
        size_t length = const_typed_array.length(broker());
        static_assert(ArrayBuffer::kMaxByteLength <=
                      std::numeric_limits<intptr_t>::max());
        return GetIntPtrConstant(static_cast<intptr_t>(length));
      }
    }

    // Note: We can't use broker()->length_string() here, because it could
    // conflict with redefinitions of the TypedArray length property.

    if (ValueNode* length = known_node_aspects().TryFindLoadedProperty(
            object, PropertyKey::TypedArrayLength(), constness)) {
      return length;
    }
  }

  ValueNode* result;
  GET_VALUE_OR_ABORT(result,
                     AddNewNode<LoadTypedArrayLength>({object}, elements_kind));
  if (!is_variable_length) {
    reducer_.RecordKnownProperty(object, PropertyKey::TypedArrayLength(),
                                 result, constness,
                                 compiler::AccessMode::kLoad);
  }
  return result;
}

ReduceResult MaglevGraphBuilder::BuildLoadTypedArrayElement(
    ValueNode* object, ValueNode* index, ElementsKind elements_kind) {
#define BUILD_AND_RETURN_LOAD_TYPED_ARRAY(Type)                     \
  return AddNewNode<Load##Type##TypedArrayElement>({object, index}, \
                                                   elements_kind);

  switch (elements_kind) {
    case INT8_ELEMENTS:
    case INT16_ELEMENTS:
    case INT32_ELEMENTS:
      BUILD_AND_RETURN_LOAD_TYPED_ARRAY(SignedInt);
    case UINT8_CLAMPED_ELEMENTS:
    case UINT8_ELEMENTS:
    case UINT16_ELEMENTS:
    case UINT32_ELEMENTS:
      BUILD_AND_RETURN_LOAD_TYPED_ARRAY(UnsignedInt);
    case FLOAT16_ELEMENTS:
    case FLOAT32_ELEMENTS:
    case FLOAT64_ELEMENTS:
      BUILD_AND_RETURN_LOAD_TYPED_ARRAY(Double);
    default:
      UNREACHABLE();
  }
#undef BUILD_AND_RETURN_LOAD_TYPED_ARRAY
}

ReduceResult MaglevGraphBuilder::BuildLoadConstantTypedArrayElement(
    compiler::JSTypedArrayRef typed_array, ValueNode* index,
    ElementsKind elements_kind) {
#define BUILD_AND_RETURN_LOAD_CONSTANT_TYPED_ARRAY(Type)    \
  return AddNewNode<Load##Type##ConstantTypedArrayElement>( \
      {index}, typed_array, elements_kind);

  switch (elements_kind) {
    case INT8_ELEMENTS:
    case INT16_ELEMENTS:
    case INT32_ELEMENTS:
      BUILD_AND_RETURN_LOAD_CONSTANT_TYPED_ARRAY(SignedInt);
    case UINT8_CLAMPED_ELEMENTS:
    case UINT8_ELEMENTS:
    case UINT16_ELEMENTS:
    case UINT32_ELEMENTS:
      BUILD_AND_RETURN_LOAD_CONSTANT_TYPED_ARRAY(UnsignedInt);
    case FLOAT16_ELEMENTS:
    case FLOAT32_ELEMENTS:
    case FLOAT64_ELEMENTS:
      BUILD_AND_RETURN_LOAD_CONSTANT_TYPED_ARRAY(Double);
    default:
      UNREACHABLE();
  }
#undef BUILD_AND_RETURN_LOAD_CONSTANTTYPED_ARRAY
}

ReduceResult MaglevGraphBuilder::BuildStoreTypedArrayElement(
    ValueNode* object, ValueNode* index, ElementsKind elements_kind,
    ValueNode* value) {
#define BUILD_STORE_TYPED_ARRAY(Type, value)                  \
  RETURN_IF_ABORT(AddNewNode<Store##Type##TypedArrayElement>( \
      {object, index, (value)}, elements_kind));

  switch (elements_kind) {
    case UINT8_CLAMPED_ELEMENTS:
    case INT8_ELEMENTS:
    case INT16_ELEMENTS:
    case INT32_ELEMENTS:
    case UINT8_ELEMENTS:
    case UINT16_ELEMENTS:
    case UINT32_ELEMENTS: {
      BUILD_STORE_TYPED_ARRAY(Int, value)
      break;
    }
    case FLOAT16_ELEMENTS:
    case FLOAT32_ELEMENTS:
    case FLOAT64_ELEMENTS: {
      BUILD_STORE_TYPED_ARRAY(Double, value)
      break;
    }
    default:
      UNREACHABLE();
  }
#undef BUILD_STORE_TYPED_ARRAY
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildStoreConstantTypedArrayElement(
    compiler::JSTypedArrayRef typed_array, ValueNode* index,
    ElementsKind elements_kind, ValueNode* value) {
#define BUILD_STORE_CONSTANT_TYPED_ARRAY(Type, value)                 \
  RETURN_IF_ABORT(AddNewNode<Store##Type##ConstantTypedArrayElement>( \
      {index, (value)}, typed_array, elements_kind));

  switch (elements_kind) {
    case UINT8_CLAMPED_ELEMENTS:
    case INT8_ELEMENTS:
    case INT16_ELEMENTS:
    case INT32_ELEMENTS:
    case UINT8_ELEMENTS:
    case UINT16_ELEMENTS:
    case UINT32_ELEMENTS: {
      BUILD_STORE_CONSTANT_TYPED_ARRAY(Int, value)
      break;
    }
    case FLOAT16_ELEMENTS:
    case FLOAT32_ELEMENTS:
    case FLOAT64_ELEMENTS: {
      BUILD_STORE_CONSTANT_TYPED_ARRAY(Double, value)
      break;
    }
    default:
      UNREACHABLE();
  }
#undef BUILD_STORE_CONSTANT_TYPED_ARRAY
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildElementAccessOnTypedArray(
    ValueNode* object, ValueNode* index_object,
    const compiler::ElementAccessInfo& access_info,
    compiler::KeyedAccessMode const& keyed_mode) {
  DCHECK(HasOnlyJSTypedArrayMaps(
      base::VectorOf(access_info.lookup_start_object_maps())));
  ElementsKind elements_kind = access_info.elements_kind();
  if ((elements_kind == FLOAT16_ELEMENTS && !reducer_.CanInlineFloat16()) ||
      elements_kind == BIGUINT64_ELEMENTS ||
      elements_kind == BIGINT64_ELEMENTS) {
    return {};
  }
  // No point in optimizing access to detached typed arrays.
  for (compiler::MapRef map : access_info.lookup_start_object_maps()) {
    if (map.IsJSDetachedTypedArrayMap()) return {};
  }

  if (keyed_mode.access_mode() == compiler::AccessMode::kStore &&
      elements_kind == UINT8_CLAMPED_ELEMENTS &&
      !IsSupported(CpuOperation::kFloat64Round)) {
    // TODO(victorgomes): Technically we still support if value (in the
    // accumulator) is of type int32. It would be nice to have a roll back
    // mechanism instead, so that we do not need to check this early.
    return {};
  }
  bool is_store = keyed_mode.IsStore();
  bool depend_on_detaching =
      broker()->dependencies()->DependOnArrayBufferDetachingProtector();
  bool depend_on_mutable =
      is_store ? broker()->dependencies()->DependOnArrayBufferMutableProtector()
               : true;
  if (!depend_on_detaching || !depend_on_mutable) {
    // TODO(leszeks): Eliminate this check.
    RETURN_IF_ABORT(AddNewNode<CheckTypedArrayValid>(
        {object},
        is_store ? TypedArrayAccessMode::kWrite : TypedArrayAccessMode::kRead));
  }

  bool is_load_handling_oob =
      keyed_mode.access_mode() == compiler::AccessMode::kLoad &&
      LoadModeHandlesOOB(keyed_mode.load_mode());
  bool is_store_handling_oob =
      keyed_mode.access_mode() == compiler::AccessMode::kStore &&
      StoreModeIgnoresTypeArrayOOB(keyed_mode.store_mode());
  bool is_handling_oob = is_load_handling_oob || is_store_handling_oob;

  ValueNode* index;
  // TODO(mrcvtl): GetInt32 deopts on strings/non-int32s, and
  // GetInt32ElementIndex deopts on negative numbers. We need a variant of
  // CheckedObjectToIndex that accepts negative values to properly support both.
  GET_VALUE_OR_ABORT(index, is_handling_oob
                                ? GetInt32(index_object, true)
                                : GetInt32ElementIndex(index_object));

  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadTypedArrayLength(object, elements_kind));

  if (!is_handling_oob) {
    RETURN_IF_ABORT(AddNewNode<CheckTypedArrayBounds>({index, length}));
  }

  switch (keyed_mode.access_mode()) {
    case compiler::AccessMode::kLoad: {
      const auto emit_load = [&]() -> ReduceResult {
        if (const auto constant = object->TryCast<HeapConstant>()) {
          const auto constant_object = constant->object();
          if (constant_object.IsJSTypedArray() &&
              constant_object.AsJSTypedArray().is_off_heap_non_rab_gsab(
                  broker())) {
            ValueNode* result_node;
            GET_VALUE_OR_ABORT(
                result_node,
                BuildLoadConstantTypedArrayElement(
                    constant_object.AsJSTypedArray(), index, elements_kind));
            return result_node;
          }
        }
        ValueNode* result_node;
        GET_VALUE_OR_ABORT(result_node, BuildLoadTypedArrayElement(
                                            object, index, elements_kind));
        return result_node;
      };

      if (is_load_handling_oob) {
        return Select(
            [&](BranchBuilder& builder) {
              return builder.template Build<BranchIfTypedArrayBounds>(
                  {index, length});
            },
            emit_load,
            [&] { return GetRootConstant(RootIndex::kUndefinedValue); });
      }

      DCHECK(!LoadModeHandlesOOB(keyed_mode.load_mode()));
      return emit_load();
    }
    case compiler::AccessMode::kStore: {
      // We must perform value type conversions (`ToNumber` / clamping) prior to
      // branching on OOB bounds so that side effects and deopts occur reliably.
      // TODO(leszeks): These operations have a deopt loop when the ToNumber
      // conversion sees a type other than number or oddball. Turbofan has the
      // same deopt loop, but ideally we'd avoid it.
      ValueNode* value;
      switch (elements_kind) {
        case UINT8_CLAMPED_ELEMENTS:
          GET_VALUE_OR_ABORT(value, GetAccumulatorUint8ClampedForToNumber());
          break;
        case INT8_ELEMENTS:
        case INT16_ELEMENTS:
        case INT32_ELEMENTS:
        case UINT8_ELEMENTS:
        case UINT16_ELEMENTS:
        case UINT32_ELEMENTS:
          GET_VALUE_OR_ABORT(value, GetAccumulatorTruncatedInt32ForToNumber(
                                        NodeType::kNumberOrOddball));
          break;
        case FLOAT16_ELEMENTS:
        case FLOAT32_ELEMENTS:
        case FLOAT64_ELEMENTS:
          GET_VALUE_OR_ABORT(value, GetAccumulatorFloat64ForToNumber(
                                        NodeType::kNumberOrOddball));
          break;
        default:
          UNREACHABLE();
      }

      const auto emit_store = [&]() -> ReduceResult {
        if (auto constant = object->TryCast<HeapConstant>()) {
          compiler::HeapObjectRef constant_object = constant->object();
          if (constant_object.IsJSTypedArray() &&
              constant_object.AsJSTypedArray().is_off_heap_non_rab_gsab(
                  broker())) {
            return BuildStoreConstantTypedArrayElement(
                constant_object.AsJSTypedArray(), index, elements_kind, value);
          }
        }
        return BuildStoreTypedArrayElement(object, index, elements_kind, value);
      };

      if (is_store_handling_oob) {
        Subgraph<MaglevGraphBuilder> subgraph(&reducer_, 0);
        return subgraph.Branch(
            {},
            [&](BranchBuilder& builder) {
              return builder.Build<BranchIfTypedArrayBounds>({index, length});
            },
            emit_store, [&] { return ReduceResult::Done(); });
      }

      DCHECK(StoreModeIsInBounds(keyed_mode.store_mode()));
      return emit_store();
    }
    case compiler::AccessMode::kHas:
      // TODO(victorgomes): Implement has element access.
      return {};
    case compiler::AccessMode::kStoreInLiteral:
    case compiler::AccessMode::kDefine:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ReduceResult MaglevGraphBuilder::BuildElementLoadOnJSArrayOrJSObject(
    ValueNode* object, ValueNode* index_object,
    base::Vector<const compiler::MapRef> maps, ElementsKind elements_kind,
    KeyedAccessLoadMode load_mode) {
  DCHECK(IsFastElementsKind(elements_kind));
  bool is_jsarray = HasOnlyJSArrayMaps(maps);
  DCHECK(is_jsarray || HasOnlyJSObjectMaps(maps));

  ValueNode* elements_array;
  GET_VALUE_OR_ABORT(elements_array, BuildLoadElements(object, elements_kind));
  ValueNode* index;
  GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index_object));
  ValueNode* length;
  if (is_jsarray) {
    GET_VALUE_OR_ABORT(length, GetInt32(BuildLoadJSArrayLength(object)));
  } else {
    length = BuildLoadFixedArrayLength(elements_array);
  }

  auto emit_load = [&]() -> ReduceResult {
    ValueNode* result;
    if (elements_kind == HOLEY_DOUBLE_ELEMENTS) {
      GET_VALUE_OR_ABORT(
          result, BuildLoadHoleyFixedDoubleArrayElement(
                      elements_array, index, CanTreatHoleAsUndefined(maps)));
    } else if (elements_kind == PACKED_DOUBLE_ELEMENTS) {
      GET_VALUE_OR_ABORT(
          result, BuildLoadFixedDoubleArrayElement(elements_array, index));
    } else {
      DCHECK(!IsDoubleElementsKind(elements_kind));
      bool is_holey = IsHoleyElementsKind(elements_kind);
      bool is_holey_and_treat_hole_as_undefined =
          is_holey && CanTreatHoleAsUndefined(maps) &&
          LoadModeHandlesHoles(load_mode);
      bool is_smi = elements_kind == PACKED_SMI_ELEMENTS;
      GET_VALUE_OR_ABORT(result,
                         BuildLoadFixedArrayElement(
                             elements_array, index,
                             is_smi ? LoadType::kSmi : LoadType::kUnknown));
      if (is_holey) {
        if (is_holey_and_treat_hole_as_undefined) {
          GET_VALUE_OR_ABORT(result, BuildConvertHoleToUndefined(result));
        } else {
          RETURN_IF_ABORT(BuildCheckNotHole(result));
          if (IsSmiElementsKind(elements_kind)) {
            // After the hole-check, we're guaranteed to have a Smi.
            // TODO(dmercadier): reducer_.RecordType doesn't work nicely with
            // the MaglevOptimizer (because the MaglevOptimizer won't insert a
            // RecordType node and thus won't realize that we have a Smi).
            // It would be better to add a new SmiOrHole LoadType, which would
            // be refined to just Smi after we insert a hole check. This isn't
            // trivial because the Maglev type system currently doesn't have a
            // "Hole" type.
            RETURN_IF_ABORT(reducer_.RecordType(result, NodeType::kSmi));
          }
        }
      }
    }
    return result;
  };

  if (CanTreatHoleAsUndefined(maps) && LoadModeHandlesOOB(load_mode)) {
    ValueNode* positive_index;
    GET_VALUE_OR_ABORT(positive_index, GetUint32ElementIndex(index));
    ValueNode* uint32_length;
    GET_VALUE_OR_ABORT(uint32_length,
                       AddNewNode<UnsafeInt32ToUint32>({length}));
    return Select(
        [&](BranchBuilder& builder) {
          return BuildBranchIfUint32Compare(builder, Operation::kLessThan,
                                            positive_index, uint32_length);
        },
        emit_load, [&] { return GetRootConstant(RootIndex::kUndefinedValue); });
  } else {
    RETURN_IF_ABORT(TryBuildCheckInt32Condition(
        index, length, AssertCondition::kUnsignedLessThan,
        DeoptimizeReason::kOutOfBounds));
    return emit_load();
  }
}

ReduceResult MaglevGraphBuilder::ConvertForStoring(ValueNode* value,
                                                   ElementsKind kind) {
  if (IsDoubleElementsKind(kind)) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    if (kind == ElementsKind::HOLEY_DOUBLE_ELEMENTS) {
      value->MaybeRecordUseReprHint(UseRepresentation::kHoleyFloat64);
      return GetHoleyFloat64(value);
    }
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    return GetFloat64(value);
  }
  if (IsSmiElementsKind(kind)) return GetSmiValue(value);
  return value;
}

std::optional<int32_t> MaglevGraphBuilder::CanElideBoundCheckAndResizing(
    ValueNode* elements_array, ValueNode* index_object, bool is_jsarray,
    const compiler::KeyedAccessMode& keyed_mode) {
  if (!is_jsarray) return {};

  if (keyed_mode.access_mode() != compiler::AccessMode::kStoreInLiteral) {
    // We get the length of the array from the vobj, but if the AccessMode is
    // not kStoreInLiteral, then this store could be after the array has shrunk.
    // StoreInLiteral is only used for initializing stores, so there shouldn't
    // be anything in between the allocation and here to shrink the array.
    return {};
  }

  if (keyed_mode.store_mode() == KeyedAccessStoreMode::kHandleCOW) {
    // TODO(dmercadier): we could handle this by still eliding the bounds check
    // but simply calling EnsureWritableElements. However, this currently
    // doesn't seem to ever happen, but it should happen if we improve load
    // elimination.
    return {};
  }

  std::optional<int32_t> int32_index = TryGetInt32Constant(index_object);
  if (!int32_index.has_value()) return {};

  if (!elements_array->Is<Allocation>()) return {};
  VirtualObject* vobj = elements_array->Cast<Allocation>()->object();

  if (!vobj->map() || !vobj->map()->IsJSArrayMap()) return {};

  SmiConstant* array_length =
      vobj->get(offsetof(JSArray, length_))->TryCast<SmiConstant>();
  if (!array_length) return {};

  if (array_length->value().value() <= *int32_index) return {};
  return int32_index;
}

ReduceResult MaglevGraphBuilder::BuildEnsureWritableFastElements(
    ValueNode* object, ValueNode* elements) {
  compiler::MapRef fixed_array_map = broker()->fixed_array_map();
  // {elements} are already writable if they are known to be a non-COW
  // FixedArray.
  if (std::optional<PossibleMaps> maps =
          known_node_aspects().TryGetPossibleMaps(elements);
      maps.has_value() && maps->size() == 1 && maps->at(0) == fixed_array_map) {
    return elements;
  }
  ValueNode* writable_elements;
  GET_VALUE_OR_ABORT(writable_elements, AddNewNode<EnsureWritableFastElements>(
                                            {elements, object}));
  reducer_.RecordKnownProperty(object, PropertyKey::Elements(),
                               writable_elements, PropertyConstness::kMutable,
                               compiler::AccessMode::kStore);
  DCHECK(fixed_array_map.is_stable());
  CHECK(GetOrCreateInfoFor(writable_elements)
            ->SetPossibleMaps(PossibleMaps{fixed_array_map}, false,
                              StaticTypeForMap(fixed_array_map, broker()),
                              broker(), known_node_aspects()));
  return writable_elements;
}

MaybeReduceResult MaglevGraphBuilder::TryBuildElementStoreOnJSArrayOrJSObject(
    ValueNode* object, ValueNode* index_object, ValueNode* value,
    base::Vector<const compiler::MapRef> maps, ElementsKind elements_kind,
    const compiler::KeyedAccessMode& keyed_mode) {
  DCHECK(IsFastElementsKind(elements_kind));

  const bool is_jsarray = HasOnlyJSArrayMaps(maps);
  DCHECK(is_jsarray || HasOnlyJSObjectMaps(maps));

  // Get the elements array.
  ValueNode* elements_array;
  GET_VALUE_OR_ABORT(elements_array, BuildLoadElements(object, elements_kind));
  GET_VALUE_OR_ABORT(value, ConvertForStoring(value, elements_kind));
  ValueNode* index = nullptr;

  if (std::optional<int32_t> int32_index = CanElideBoundCheckAndResizing(
          object, index_object, is_jsarray, keyed_mode)) {
    index = GetInt32Constant(*int32_index);
  } else {
    // Check boundaries.
    ValueNode* elements_array_length = nullptr;
    ValueNode* length;
    if (is_jsarray) {
      GET_VALUE_OR_ABORT(length, GetInt32(BuildLoadJSArrayLength(object)));
    } else {
      length = elements_array_length =
          BuildLoadFixedArrayLength(elements_array);
    }
    GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index_object));
    if (keyed_mode.store_mode() == KeyedAccessStoreMode::kGrowAndHandleCOW) {
      if (elements_array_length == nullptr) {
        elements_array_length = BuildLoadFixedArrayLength(elements_array);
      }

      // Validate the {index} depending on holeyness:
      //
      // For HOLEY_*_ELEMENTS the {index} must not exceed the {elements}
      // backing store capacity plus the maximum allowed gap, as otherwise
      // the (potential) backing store growth would normalize and thus
      // the elements kind of the {receiver} would change to slow mode.
      //
      // For JSArray PACKED_*_ELEMENTS the {index} must be within the range
      // [0,length+1[ to be valid. In case {index} equals {length},
      // the {receiver} will be extended, but kept packed.
      //
      // Non-JSArray PACKED_*_ELEMENTS always grow by adding holes because they
      // lack the magical length property, which requires a map transition.
      // So we can assume that this did not happen if we did not see this map.
      ValueNode* limit;
      if (IsHoleyElementsKind(elements_kind)) {
        GET_VALUE_OR_ABORT(limit, AddNewNode<Int32AddWithOverflow>(
                                      {elements_array_length,
                                       GetInt32Constant(JSObject::kMaxGap)}));
      } else if (is_jsarray) {
        GET_VALUE_OR_ABORT(limit, AddNewNode<Int32AddWithOverflow>(
                                      {length, GetInt32Constant(1)}));
      } else {
        limit = elements_array_length;
      }
      RETURN_IF_ABORT(TryBuildCheckInt32Condition(
          index, limit, AssertCondition::kUnsignedLessThan,
          DeoptimizeReason::kOutOfBounds));

      // Grow backing store if necessary and handle COW.
      GET_VALUE_OR_ABORT(elements_array, AddNewNode<MaybeGrowFastElements>(
                                             {elements_array, object, index,
                                              elements_array_length},
                                             elements_kind));

      // If we didn't grow {elements}, it might still be COW, in which case we
      // copy it now.
      if (IsSmiOrObjectElementsKind(elements_kind)) {
        DCHECK_EQ(keyed_mode.store_mode(),
                  KeyedAccessStoreMode::kGrowAndHandleCOW);
        GET_VALUE_OR_ABORT(elements_array, BuildEnsureWritableFastElements(
                                               object, elements_array));
      }

      // Update length if necessary.
      if (is_jsarray) {
        ValueNode* new_length;
        GET_VALUE_OR_ABORT(new_length, AddNewNode<UpdateJSArrayLength>(
                                           {length, object, index}));
        reducer_.RecordKnownProperty(object, broker()->length_string(),
                                     new_length, PropertyConstness::kMutable,
                                     compiler::AccessMode::kStore);
      }
    } else {
      RETURN_IF_ABORT(TryBuildCheckInt32Condition(
          index, length, AssertCondition::kUnsignedLessThan,
          DeoptimizeReason::kOutOfBounds));

      // Handle COW if needed.
      if (IsSmiOrObjectElementsKind(elements_kind)) {
        if (keyed_mode.store_mode() == KeyedAccessStoreMode::kHandleCOW) {
          GET_VALUE_OR_ABORT(elements_array, BuildEnsureWritableFastElements(
                                                 object, elements_array));
        } else {
          // Ensure that this is not a COW FixedArray.
          RETURN_IF_ABORT(BuildCheckMaps(
              elements_array, base::VectorOf({broker()->fixed_array_map()})));
        }
      }
    }
  }

  // Do the store.
  if (IsDoubleElementsKind(elements_kind)) {
    return BuildStoreFixedDoubleArrayElement(elements_kind, elements_array,
                                             index, value);
  } else {
    return BuildStoreFixedArrayElement(elements_array, index, value);
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildElementAccessOnJSArrayOrJSObject(
    ValueNode* object, ValueNode* index_object,
    const compiler::ElementAccessInfo& access_info,
    compiler::KeyedAccessMode const& keyed_mode) {
  DCHECK(!access_info.is_proxy_on_prototype());
  if (!IsFastElementsKind(access_info.elements_kind())) {
    return {};
  }
  switch (keyed_mode.access_mode()) {
    case compiler::AccessMode::kLoad:
      return BuildElementLoadOnJSArrayOrJSObject(
          object, index_object,
          base::VectorOf(access_info.lookup_start_object_maps()),
          access_info.elements_kind(), keyed_mode.load_mode());
    case compiler::AccessMode::kStoreInLiteral:
    case compiler::AccessMode::kStore: {
      base::Vector<const compiler::MapRef> maps =
          base::VectorOf(access_info.lookup_start_object_maps());
      ElementsKind elements_kind = access_info.elements_kind();
      return TryBuildElementStoreOnJSArrayOrJSObject(object, index_object,
                                                     GetAccumulator(), maps,
                                                     elements_kind, keyed_mode);
    }
    default:
      // TODO(victorgomes): Implement more access types.
      return {};
  }
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildElementAccess(
    ValueNode* object, ValueNode* index_object,
    compiler::ElementAccessFeedback const& feedback,
    compiler::FeedbackSource const& feedback_source,
    GenericAccessFunc&& build_generic_access) {
  const compiler::KeyedAccessMode& keyed_mode = feedback.keyed_mode();
  // Check for the megamorphic case.
  if (feedback.transition_groups().empty()) {
    if (keyed_mode.access_mode() == compiler::AccessMode::kLoad) {
      return BuildCallBuiltinWithTaggedInputs<
          Builtin::kKeyedLoadIC_Megamorphic>({object, index_object},
                                             feedback_source);
    } else if (keyed_mode.access_mode() == compiler::AccessMode::kStore) {
      return BuildCallBuiltinWithTaggedInputs<
          Builtin::kKeyedStoreIC_Megamorphic>(
          {object, index_object, GetAccumulator()}, feedback_source);
    }
    return {};
  }

  // Map checks for these must be inserted below.
  MapInference inference(this, object);
  auto possible_maps = inference.TryGetPossibleMaps();

  compiler::ElementAccessFeedback refined_feedback =
      possible_maps ? feedback.Refine(broker(), *possible_maps) : feedback;

  if (refined_feedback.HasOnlyStringMaps(broker())) {
    return TryBuildElementAccessOnString(object, index_object, refined_feedback,
                                         keyed_mode);
  }

  compiler::AccessInfoFactory access_info_factory(broker(), zone());
  ZoneVector<compiler::ElementAccessInfo> access_infos(zone());
  if (!access_info_factory.ComputeElementAccessInfos(refined_feedback,
                                                     &access_infos) ||
      access_infos.empty()) {
    return {};
  }

  for (const compiler::ElementAccessInfo& access_info : access_infos) {
    if (access_info.is_proxy_on_prototype()) {
      // TODO(jkummerow): Implement support.
      return {};
    }
  }

  // TODO(leszeks): This is copied without changes from TurboFan's native
  // context specialization. We should figure out a way to share this code.
  //
  // For holey stores or growing stores, we need to check that the prototype
  // chain contains no setters for elements, and we need to guard those checks
  // via code dependencies on the relevant prototype maps.
  if (keyed_mode.access_mode() == compiler::AccessMode::kStore) {
    // TODO(v8:7700): We could have a fast path here, that checks for the
    // common case of Array or Object prototype only and therefore avoids
    // the zone allocation of this vector.
    ZoneVector<compiler::MapRef> prototype_maps(zone());
    for (compiler::ElementAccessInfo const& access_info : access_infos) {
      for (compiler::MapRef receiver_map :
           access_info.lookup_start_object_maps()) {
        // If the {receiver_map} has a prototype and its elements backing
        // store is either holey, or we have a potentially growing store,
        // then we need to check that all prototypes have stable maps with
        // with no element accessors and no throwing behavior for elements (and
        // we need to guard against changes to that below).
        if ((IsHoleyOrDictionaryElementsKind(receiver_map.elements_kind()) ||
             StoreModeCanGrow(refined_feedback.keyed_mode().store_mode())) &&
            !receiver_map.PrototypesElementsDoNotHaveAccessorsOrThrow(
                broker(), &prototype_maps)) {
          return {};
        }
      }
    }
    for (compiler::MapRef prototype_map : prototype_maps) {
      broker()->dependencies()->DependOnStableMap(prototype_map);
    }
  }

  // Do not optimize AccessMode::kDefine for typed arrays.
  if (keyed_mode.access_mode() == compiler::AccessMode::kDefine) {
    for (const compiler::ElementAccessInfo& access_info : access_infos) {
      if (IsTypedArrayOrRabGsabTypedArrayElementsKind(
              access_info.elements_kind())) {
        return {};
      }
    }
  }

  // Check for monomorphic case.
  if (access_infos.size() == 1) {
    compiler::ElementAccessInfo const& access_info = access_infos.front();
    // TODO(victorgomes): Support RAB/GSAB backed typed arrays.
    if (IsRabGsabTypedArrayElementsKind(access_info.elements_kind())) {
      return {};
    }

    if (!access_info.transition_sources().empty()) {
      compiler::MapRef transition_target =
          access_info.lookup_start_object_maps().front();
      const ZoneVector<compiler::MapRef>& transition_sources =
          access_info.transition_sources();

      // There are no transitions in heap number maps. If `object` is a SMI, we
      // would anyway fail the transition and deopt later.
      DCHECK_NE(transition_target.instance_type(),
                InstanceType::HEAP_NUMBER_TYPE);
#ifdef DEBUG
      for (auto& transition_source : transition_sources) {
        DCHECK_NE(transition_source.instance_type(),
                  InstanceType::HEAP_NUMBER_TYPE);
      }
#endif  // DEBUG

      RETURN_IF_ABORT(BuildCheckHeapObject(object));
      ValueNode* object_map;
      GET_VALUE_OR_ABORT(object_map, BuildLoadMap(object));

      RETURN_IF_ABORT(BuildTransitionElementsKindOrCheckMap(
          object, object_map, transition_sources, transition_target));
    } else {
      RETURN_IF_ABORT(BuildCheckMaps(
          object, base::VectorOf(access_info.lookup_start_object_maps())));
    }
    if (IsTypedArrayElementsKind(access_info.elements_kind())) {
      return TryBuildElementAccessOnTypedArray(object, index_object,
                                               access_info, keyed_mode);
    }
    return TryBuildElementAccessOnJSArrayOrJSObject(object, index_object,
                                                    access_info, keyed_mode);
  } else {
    return TryBuildPolymorphicElementAccess(object, index_object, keyed_mode,
                                            access_infos, build_generic_access);
  }
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildPolymorphicElementAccess(
    ValueNode* object, ValueNode* index_object,
    const compiler::KeyedAccessMode& keyed_mode,
    const ZoneVector<compiler::ElementAccessInfo>& access_infos,
    GenericAccessFunc&& build_generic_access) {
  if (keyed_mode.access_mode() == compiler::AccessMode::kLoad &&
      LoadModeHandlesOOB(keyed_mode.load_mode())) {
    // TODO(victorgomes): Handle OOB mode.
    return {};
  }

  const bool is_any_store = compiler::IsAnyStore(keyed_mode.access_mode());
  const int access_info_count = static_cast<int>(access_infos.size());
  // Stores don't return a value, so we don't need a variable for the result.
  MaglevSubGraphBuilder sub_graph(this, is_any_store ? 0 : 1);
  std::optional<MaglevSubGraphBuilder::Variable> ret_val;
  std::optional<MaglevSubGraphBuilder::Label> done;
  std::optional<MaglevSubGraphBuilder::Label> generic_access;

  RETURN_IF_ABORT(BuildCheckHeapObject(object));
  ValueNode* object_map;
  GET_VALUE_OR_ABORT(object_map, BuildLoadMap(object));

  // TODO(pthier): We could do better here than just emitting code for each map,
  // as many different maps can produce the exact samce code (e.g. TypedArray
  // access for Uint16/Uint32/Int16/Int32/...).
  for (int i = 0; i < access_info_count; i++) {
    compiler::ElementAccessInfo const& access_info = access_infos[i];
    std::optional<MaglevSubGraphBuilder::Label> check_next_map;
    const bool handle_transitions = !access_info.transition_sources().empty();
    MaybeReduceResult map_check_result;
    if (i == access_info_count - 1) {
      if (handle_transitions) {
        compiler::MapRef transition_target =
            access_info.lookup_start_object_maps().front();
        map_check_result = BuildTransitionElementsKindOrCheckMap(
            object, object_map, access_info.transition_sources(),
            transition_target);
      } else {
        map_check_result = BuildCheckMaps(
            object, base::VectorOf(access_info.lookup_start_object_maps()),
            object_map);
      }
    } else {
      if (handle_transitions) {
        compiler::MapRef transition_target =
            access_info.lookup_start_object_maps().front();
        map_check_result = BuildTransitionElementsKindAndCompareMaps(
            object, object_map, access_info.transition_sources(),
            transition_target, &sub_graph, check_next_map);
      } else {
        map_check_result = BuildCompareMaps(
            object, object_map,
            base::VectorOf(access_info.lookup_start_object_maps()), &sub_graph,
            check_next_map);
      }
    }
    if (map_check_result.IsDoneWithAbort()) {
      // We know from known possible maps that this branch is not reachable,
      // so don't emit any code for it.
      if (check_next_map.has_value()) {
        sub_graph.Bind(&*check_next_map);
      }
      continue;
    }
    MaybeReduceResult result;
    // TODO(victorgomes): Support RAB/GSAB backed typed arrays.
    if (IsRabGsabTypedArrayElementsKind(access_info.elements_kind())) {
      result = MaybeReduceResult::Fail();
    } else if (IsTypedArrayElementsKind(access_info.elements_kind())) {
      result = TryBuildElementAccessOnTypedArray(object, index_object,
                                                 access_info, keyed_mode);
    } else {
      result = TryBuildElementAccessOnJSArrayOrJSObject(
          object, index_object, access_info, keyed_mode);
    }

    switch (result.kind()) {
      case MaybeReduceResult::kDoneWithPayload:
      case MaybeReduceResult::kDoneWithoutPayload:
        DCHECK_EQ(result.HasValue(), !is_any_store);
        if (!done.has_value()) {
          // We initialize the label {done} lazily on the first possible path.
          // If no possible path exists, it is guaranteed that BuildCheckMaps
          // emitted an unconditional deopt and we return DoneWithAbort at the
          // end. We need one extra predecessor to jump from the generic case.
          const int possible_predecessors = access_info_count - i + 1;
          if (is_any_store) {
            done.emplace(&sub_graph, possible_predecessors);
          } else {
            ret_val.emplace(0);
            done.emplace(
                &sub_graph, possible_predecessors,
                std::initializer_list<MaglevSubGraphBuilder::Variable*>{
                    &*ret_val});
          }
        }
        if (!is_any_store) {
          sub_graph.set(*ret_val, result.value());
        }
        sub_graph.Goto(&*done);
        break;
      case MaybeReduceResult::kFail:
        if (!generic_access.has_value()) {
          // Conservatively assume that all remaining branches can go into the
          // generic path, as we have to initialize the predecessors upfront.
          // TODO(pthier): Find a better way to do that.
          generic_access.emplace(&sub_graph, access_info_count - i);
        }
        sub_graph.Goto(&*generic_access);
        break;
      case MaybeReduceResult::kDoneWithAbort:
        break;
    }
    if (check_next_map.has_value()) {
      sub_graph.Bind(&*check_next_map);
    } else if (i != access_info_count - 1) {
      // The map check will always succeed, so we do not need to try other
      // options.
      DCHECK(map_check_result.IsDone());
      DCHECK(!check_next_map.has_value());
      // TODO(victorgomes): We should avoid calling the polymorphic builder in
      // the first place. If we statically know one of the map comparison will
      // always succeed, then we should call the non-polymorphic build access.
      break;
    }
  }
  if (generic_access.has_value()) {
    CHECK_NO_ABORT(sub_graph.TrimPredecessorsAndBind(&*generic_access));
    if (!done.has_value()) {
      return build_generic_access();
    }
    ReduceResult generic_result = build_generic_access();
    if (!generic_result.IsDoneWithAbort() && !is_any_store) {
      sub_graph.set(*ret_val, generic_result.value());
    }
    sub_graph.GotoOrTrim(&*done);
  }
  if (done.has_value()) {
    RETURN_IF_ABORT(sub_graph.TrimPredecessorsAndBind(&*done));
    return is_any_store ? ReduceResult::Done() : sub_graph.get(*ret_val);
  } else {
    return ReduceResult::DoneWithAbort();
  }
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildPolymorphicPropertyAccess(
    ValueNode* receiver, ValueNode* lookup_start_object,
    compiler::NamedAccessFeedback const& feedback,
    compiler::FeedbackSource const& feedback_source,
    compiler::AccessMode access_mode,
    const ZoneVector<compiler::PropertyAccessInfo>& access_infos,
    GenericAccessFunc&& build_generic_access) {
  const bool is_any_store = compiler::IsAnyStore(access_mode);
  const int access_info_count = static_cast<int>(access_infos.size());
  int number_map_index_for_smi = -1;

  bool needs_migration = false;
  bool has_deprecated_map_without_migration_target =
      feedback.has_deprecated_map_without_migration_target();
  for (int i = 0; i < access_info_count; i++) {
    compiler::PropertyAccessInfo const& access_info = access_infos[i];
    DCHECK(!access_info.IsInvalid());
    for (compiler::MapRef map : access_info.lookup_start_object_maps()) {
      if (map.is_migration_target()) {
        needs_migration = true;
      }
      if (map.IsHeapNumberMap()) {
        base::SmallVector<compiler::MapRef, 1> known_maps = {map};
        KnownMapsMerger<base::SmallVector<compiler::MapRef, 1>> merger(
            broker(), zone(), known_maps);
        merger.IntersectWithKnownNodeAspects(lookup_start_object,
                                             known_node_aspects());
        if (!merger.intersect_set().is_empty() &&
            !IsEmptyNodeType(
                IntersectType(GetType(lookup_start_object), NodeType::kSmi))) {
          DCHECK_EQ(number_map_index_for_smi, -1);
          number_map_index_for_smi = i;
        }
      }
    }
  }

  int start_offset = iterator_.current_offset();
  SourcePositionTableIterator::IndexAndPositionState
      start_source_position_iterator_state =
          source_position_iterator_.GetState();
  std::optional<ContinuationOffsets> continuation;
  if (access_mode == compiler::AccessMode::kLoad) {
    continuation = FindContinuationForPolymorphicPropertyLoad();
  }

  // Stores don't return a value, so we don't need a variable for the result.
  MaglevSubGraphBuilder sub_graph(this, is_any_store ? 0 : 1);
  std::optional<MaglevSubGraphBuilder::Variable> ret_val;
  std::optional<MaglevSubGraphBuilder::Label> done;
  std::optional<MaglevSubGraphBuilder::Label> is_number;
  std::optional<MaglevSubGraphBuilder::Label> generic_access;

  if (number_map_index_for_smi >= 0) {
    if (continuation) {
      int future_bind_offset = iterator_.current_offset();
      is_number.emplace(
          MaglevSubGraphBuilder::LabelForTrackingInterpreterFrameState(
              &sub_graph, 2, future_bind_offset));
    } else {
      is_number.emplace(&sub_graph, 2);
    }
    RETURN_IF_ABORT(
        sub_graph.GotoIfTrue<BranchIfSmi>(&*is_number, {lookup_start_object}));
  } else {
    // The lookup start object is a HeapNumber, but we haven't seen the
    // HeapNumber map in the access infos.
    if (!lookup_start_object->is_tagged() &&
        !lookup_start_object->is_holey_float64()) {
      return reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
    }
    RETURN_IF_ABORT(BuildCheckHeapObject(lookup_start_object));
  }
  ValueNode* lookup_start_object_map;
  GET_VALUE(lookup_start_object_map, BuildLoadMap(lookup_start_object));

  if (needs_migration) {
    // TODO(marja, v8:7700): Try migrating only if all comparisons failed.
    // TODO(marja, v8:7700): Investigate making polymorphic map comparison (with
    // migration) a control node (like switch).
    GET_VALUE(lookup_start_object_map,
              AddNewNode<MigrateMapIfNeeded>(
                  {lookup_start_object_map, lookup_start_object}));
  }

  std::optional<MaglevSubGraphBuilder::Label> check_next_map;
  for (int i = 0; i < access_info_count; i++) {
    // Reset the state before generating the next polymorphic arm, in case
    // FindContinuationForPolymorphicPropertyLoad or a continuation in the
    // previous arm changed it.
    iterator_.SetOffset(start_offset);
    source_position_iterator_.RestoreState(
        start_source_position_iterator_state);

    if (check_next_map.has_value()) {
      sub_graph.Bind(&*check_next_map);
      check_next_map.reset();
    }

    compiler::PropertyAccessInfo const& access_info = access_infos[i];
    MaybeReduceResult map_check_result;
    const auto& maps = access_info.lookup_start_object_maps();
    if (i == access_info_count - 1) {
      map_check_result = BuildCheckMaps(
          lookup_start_object, base::VectorOf(maps), {},
          has_deprecated_map_without_migration_target, needs_migration);
    } else {
      std::optional<int> future_bind_offset;
      if (continuation) future_bind_offset = iterator_.current_offset();
      map_check_result = BuildCompareMaps(
          lookup_start_object, lookup_start_object_map, base::VectorOf(maps),
          &sub_graph, check_next_map, future_bind_offset);
    }
    if (map_check_result.IsDoneWithAbort()) {
      DCHECK_NE(i, number_map_index_for_smi);
      // We know from known possible maps that this branch is not reachable,
      // so don't emit any code for it.
      if (continuation) {
        AdvanceThroughContinuationForPolymorphicPropertyLoad(*continuation);
      }
      continue;
    }
    if (i == number_map_index_for_smi) {
      DCHECK(is_number.has_value());
      sub_graph.Goto(&*is_number);
      sub_graph.Bind(&*is_number);
    }

    MaybeReduceResult result =
        TryBuildPropertyAccess(receiver, lookup_start_object, feedback.name(),
                               access_info, access_mode, feedback_source);

    switch (result.kind()) {
      case MaybeReduceResult::kDoneWithPayload:
      case MaybeReduceResult::kDoneWithoutPayload: {
        DCHECK_EQ(result.HasValue(), !is_any_store);
        if (!done.has_value()) {
          // We initialize the label {done} lazily on the first possible path.
          // If no possible path exists, it is guaranteed that BuildCheckMaps
          // emitted an unconditional deopt and we return DoneWithAbort at the
          // end. We need one extra predecessor to jump from the generic case.
          const int possible_predecessors = access_info_count - i + 1;
          if (is_any_store) {
            done.emplace(&sub_graph, possible_predecessors);
          } else {
            ret_val.emplace(0);
            if (continuation) {
              int future_bind_offset = continuation->last_continuation;
              done.emplace(
                  MaglevSubGraphBuilder::LabelForTrackingInterpreterFrameState(
                      &sub_graph, possible_predecessors,
                      std::initializer_list<MaglevSubGraphBuilder::Variable*>{
                          &*ret_val},
                      future_bind_offset));
            } else {
              done.emplace(
                  &sub_graph, possible_predecessors,
                  std::initializer_list<MaglevSubGraphBuilder::Variable*>{
                      &*ret_val});
            }
          }
        }
        if (is_any_store) {
          sub_graph.Goto(&*done);
        } else if (continuation) {
          // Generate code for further bytecodes inside the polymorphic
          // branch.

          // First save the result of the property load in the accumulator.
          SetAccumulator(result.value());

          if (!BuildContinuationForPolymorphicPropertyLoad(*continuation)
                   .IsDoneWithAbort()) {
            // The continuation stored its value into the accumulator. Take
            // that value as our value.
            sub_graph.set(*ret_val,
                          current_interpreter_frame_.get(
                              interpreter::Register::virtual_accumulator()));
            sub_graph.Goto(&*done);
          }
        } else {
          sub_graph.set(*ret_val, result.value());
          sub_graph.Goto(&*done);
        }
        break;
      }
      case MaybeReduceResult::kDoneWithAbort:
        if (continuation) {
          AdvanceThroughContinuationForPolymorphicPropertyLoad(*continuation);
        }
        break;
      case MaybeReduceResult::kFail:
        CHECK(!continuation);
        if (!generic_access.has_value()) {
          // Conservatively assume that all remaining branches can go into the
          // generic path, as we have to initialize the predecessors upfront.
          // TODO(pthier): Find a better way to do that.
          generic_access.emplace(&sub_graph, access_info_count - i);
        }
        sub_graph.Goto(&*generic_access);
        break;
      default:
        UNREACHABLE();
    }
    if (!check_next_map.has_value() && i != access_info_count - 1) {
      // The map check will always succeed, so we do not need to try other
      // options.
      DCHECK(map_check_result.IsDone());

      // TODO(victorgomes): We should avoid calling the polymorphic builder in
      // the first place. If we statically know one of the map comparison will
      // always succeed, then we should call the non-polymorphic build access.
      break;
    }
  }

  if (generic_access.has_value()) {
    CHECK(!continuation);
    iterator_.SetOffset(start_offset);
    source_position_iterator_.RestoreState(
        start_source_position_iterator_state);
    // The generic path is guaranteed to have at least one live predecessor
    // (the kFail arm's jump), so it can never abort.
    CHECK_NO_ABORT(sub_graph.TrimPredecessorsAndBind(&*generic_access));
    if (!done.has_value()) {
      return build_generic_access();
    }
    ReduceResult generic_result = build_generic_access();
    if (!generic_result.IsDoneWithAbort() && !is_any_store) {
      sub_graph.set(*ret_val, generic_result.value());
    }
    sub_graph.GotoOrTrim(&*done);
  }

  if (done.has_value()) {
    if (continuation) {
      DCHECK_EQ(iterator_.current_offset(), continuation->last_continuation);
    }
    RETURN_IF_ABORT(sub_graph.TrimPredecessorsAndBind(&*done));
    return is_any_store ? ReduceResult::Done() : sub_graph.get(*ret_val);
  } else {
    iterator_.SetOffset(start_offset);
    source_position_iterator_.RestoreState(
        start_source_position_iterator_state);
    return ReduceResult::DoneWithAbort();
  }
}

std::optional<MaglevGraphBuilder::ContinuationOffsets>
MaglevGraphBuilder::FindContinuationForPolymorphicPropertyLoad() {
  if (!v8_flags.maglev_poly_calls) {
    return {};
  }

  if (iterator_.current_bytecode() !=
      interpreter::Bytecode::kGetNamedProperty) {
    return {};
  }

  int start_offset = iterator_.current_offset();
#ifdef DEBUG
  SourcePositionTableIterator::IndexAndPositionState
      start_source_position_iterator_state =
          source_position_iterator_.GetState();
#endif

  std::optional<ContinuationOffsets> continuation =
      FindContinuationForPolymorphicPropertyLoadImpl();

  iterator_.SetOffset(start_offset);
  DCHECK_EQ(start_source_position_iterator_state,
            source_position_iterator_.GetState());
  return continuation;
}

std::optional<MaglevGraphBuilder::ContinuationOffsets>
MaglevGraphBuilder::FindContinuationForPolymorphicPropertyLoadImpl() {
  interpreter::Register loaded_property_register =
      interpreter::Register::virtual_accumulator();

  // We generate continuations for this pattern:
  // GetNamedProperty ...
  // Sta-REG
  // <Allowed bytecodes>
  // CallProperty REG ...
  // Where <allowed bytecodes> are:
  // - not affecting control flow
  // - not storing into REG
  // - not the start or end of a try block
  // and the continuation is limited in length.

  // Try-block starts are not visible as control flow or basic blocks, so detect
  // them using the bytecode offset.
  int next_handler_change = kMaxInt;
  HandlerTable table(*bytecode().object());
  if (next_handler_table_index_ < table.NumberOfRangeEntries()) {
    next_handler_change = table.GetRangeStart(next_handler_table_index_);
  }
  // Try-block ends are detected via the top end offset in the current handler
  // stack.
  if (IsInsideTryBlock()) {
    const HandlerTableEntry& entry = catch_block_stack_.top();
    next_handler_change = std::min(next_handler_change, entry.end);
  }

  auto IsOffsetAPolymorphicContinuationInterrupt =
      [this, next_handler_change](int offset) {
        // We can't continue a polymorphic load over a merge, since the
        // other side of the merge will observe the call without the load.
        //
        // TODO(leszeks): I guess we could split that merge if we wanted to,
        // introducing a new merge that has the polymorphic loads+calls on one
        // side and the generic call on the other.
        if (IsOffsetAMergePoint(offset)) return true;

        // The continuation replays bytecodes without BuildBody's loop-header
        // hook, so it must not span a loop header.
        //
        // TODO(leszeks): We could probably make loop peeling work happen on the
        // JumpLoop rather than loop header, and then this continuation code
        // would work for peeled loops. Only for the first peeled iteration
        // though, not for speeling.
        if (IsLoopHeader(offset)) return true;

        // We can't currently continue a polymorphic load over a try-catch
        // start/end -- again, not for any semantic reason, but just because
        // this iteration doesn't consider the catch handler stack.
        //
        // TODO(leszeks): If this saved/restore the handler stack, it would
        // probably work, but we'd need to confirm that later phases don't need
        // strict nesting of handlers (since the first polymorphic call would
        // be inside the handler range, but the second polymorphic load after it
        // in linear scan order would be outside of the handler range).
        if (offset >= next_handler_change) return true;
        return false;
      };

  // Skip GetNamedProperty.
  iterator_.Advance();
  if (IsOffsetAPolymorphicContinuationInterrupt(iterator_.current_offset())) {
    return {};
  }

  // Handle Sta-REG and read REG into loaded_property_register.
  switch (iterator_.current_bytecode()) {
#define CASE(Name, ...)                                                       \
  case interpreter::Bytecode::k##Name:                                        \
    loaded_property_register =                                                \
        interpreter::Register::FromShortStar(interpreter::Bytecode::k##Name); \
    break;

    SHORT_STAR_BYTECODE_LIST(CASE)
#undef CASE
    default:
      return {};
  }

  // TODO(marja): Find out a good limit.
  int limit = 20;
  while (--limit > 0) {
    iterator_.Advance();
    if (IsOffsetAPolymorphicContinuationInterrupt(iterator_.current_offset())) {
      return {};
    }

    switch (iterator_.current_bytecode()) {
#define CALL_CASE(Name, ...)                                           \
  case interpreter::Bytecode::k##Name:                                 \
    if (iterator_.GetRegisterOperand(0) == loaded_property_register) { \
      return ContinuationOffsets{iterator_.current_offset(),           \
                                 iterator_.next_offset()};             \
    }                                                                  \
    break;

      // Call bytecodes (if they call the loaded property) end the continuation.
      CALL_PROPERTY_BYTECODES(CALL_CASE)
#undef CALL_CASE

#define STA_CASE(Name, ...)                                                \
  case interpreter::Bytecode::k##Name:                                     \
    if (interpreter::Register::FromShortStar(                              \
            interpreter::Bytecode::k##Name) == loaded_property_register) { \
      return {};                                                           \
    }                                                                      \
    break;

      // Sta bytecodes might clobber the register we loaded into.
      SHORT_STAR_BYTECODE_LIST(STA_CASE)
#undef STA_CASE

      case interpreter::Bytecode::kStar:
        if (iterator_.GetRegisterOperand(0) == loaded_property_register) {
          return {};
        }
        break;

#define CONTROL_NODE_CASE(Name, ...)   \
  case interpreter::Bytecode::k##Name: \
    return {};

        // The continuation cannot extend beyond control flow altering
        // bytecodes.
        JUMP_BYTECODE_LIST(CONTROL_NODE_CASE)
        RETURN_BYTECODE_LIST(CONTROL_NODE_CASE)
        UNCONDITIONAL_THROW_BYTECODE_LIST(CONTROL_NODE_CASE)
#undef CONTROL_NODE_CASE

      default:
        break;
    }
  }
  return {};

  // TODO(marja): Add other possible continuations.

  // Restriction: the bytecodes which can end the continuation must write
  // their result in the accumulator.
  // TODO(marja): Remove this restriction. To do that, VisitGetNamedProperty
  // can't assume it should call SetAccumulator after TryBuildLoadNamedProperty.
}

ReduceResult MaglevGraphBuilder::BuildContinuationForPolymorphicPropertyLoad(
    const ContinuationOffsets& continuation) {
  ScopedModification<bool> only_inline_small_scope(&only_inline_small_, true);
  while (iterator_.current_offset() < continuation.last_continuation) {
    iterator_.Advance();
    if (VisitSingleBytecode().IsDoneWithAbort()) {
      AdvanceThroughContinuationForPolymorphicPropertyLoad(continuation);
      return ReduceResult::DoneWithAbort();
    }
  }
  return ReduceResult::Done();
}

void MaglevGraphBuilder::AdvanceThroughContinuationForPolymorphicPropertyLoad(
    const ContinuationOffsets& continuation) {
  while (iterator_.current_offset() < continuation.last_continuation) {
    iterator_.Advance();
    UpdateSourceAndBytecodePosition(iterator_.current_offset());
    PrewalkBytecode();
  }
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildProxyPropertyAccess(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::ProxyFeedback const& feedback,
    compiler::FeedbackSource const& feedback_source,
    compiler::AccessMode access_mode,
    GenericAccessFunc&& build_generic_access) {
  // Currently only load is supported
  if (access_mode != compiler::AccessMode::kLoad) {
    return build_generic_access();
  }

  compiler::MapRef expected_target_map = feedback.target_map();
  compiler::MapRef expected_handler_map = feedback.handler_map();
  compiler::ObjectRef trap_method = feedback.trap_method();

  compiler::NameRef trap_name = broker()->get_string();

  compiler::PropertyAccessInfo handler_access_info =
      broker()->GetPropertyAccessInfo(expected_handler_map, trap_name,
                                      compiler::AccessMode::kLoad);

  if (handler_access_info.IsInvalid()) {
    return build_generic_access();
  }

  // 0. Check receiver map.
  RETURN_IF_ABORT(BuildCheckMaps(lookup_start_object,
                                 base::VectorOf({feedback.receiver_map()})));

  // 1. Emit proxy target check.
  ValueNode* proxy_target;
  GET_VALUE_OR_ABORT(
      proxy_target,
      BuildLoadTaggedField(lookup_start_object, offsetof(JSProxy, target_)));
  RETURN_IF_ABORT(
      BuildCheckMaps(proxy_target, base::VectorOf({expected_target_map})));

  // 2. Emit proxy handler check.
  ValueNode* proxy_handler;
  GET_VALUE_OR_ABORT(
      proxy_handler,
      BuildLoadTaggedField(lookup_start_object, offsetof(JSProxy, handler_)));
  RETURN_IF_ABORT(
      BuildCheckMaps(proxy_handler, base::VectorOf({expected_handler_map})));

  // 3. Emit the inlined load of the trap method from the proxy handler.
  MaybeReduceResult maybe_trap =
      TryReuseKnownPropertyLoad(proxy_handler, trap_name);
  if (!maybe_trap.IsDone()) {
    handler_access_info.RecordDependencies(broker()->dependencies());
    maybe_trap = TryBuildPropertyLoad(proxy_handler, proxy_handler, trap_name,
                                      handler_access_info, feedback_source);
  }
  RETURN_IF_ABORT(maybe_trap);
  if (!maybe_trap.IsDone()) {
    return build_generic_access();
  }
  ValueNode* actual_trap = maybe_trap.value();

  RETURN_IF_ABORT(
      BuildCheckValueByReference(actual_trap, trap_method.AsHeapObject(),
                                 DeoptimizeReason::kWrongCallTarget));

  // 3. Call the trap.
  DCHECK(!trap_method.IsUndefined());
  DCHECK(trap_method.IsJSFunction());
  compiler::JSFunctionRef trap_js_function_ref = trap_method.AsJSFunction();

  ValueNode* argument_name = GetConstant(name);
  CallArguments args(ConvertReceiverMode::kNotNullOrUndefined,
                     {proxy_handler, proxy_target, argument_name, receiver});

  ValueNode* result;
  {
    LazyDeoptFrameScope deopt_continuation(
        &reducer_, GetContext(),
        Builtin::kProxyGetPropertyTrapResultLazyDeoptContinuation, {},
        base::VectorOf<ValueNode*>({proxy_target, argument_name}));
    MaybeReduceResult call_result =
        TryReduceCallForConstant(trap_js_function_ref, args, feedback_source);
    if (!call_result.IsDone()) {
      call_result = BuildGenericCall(actual_trap, Call::TargetType::kJSFunction,
                                     args, feedback_source);
    }
    GET_VALUE_OR_ABORT(result, call_result);
  }

  // 4. Verify that the proxy target map didn't change during the trap call.
  const NodeInfo* target_info =
      known_node_aspects().TryGetInfoWithFreshMaps(proxy_target);
  if (target_info == nullptr || target_info->possible_maps().size() != 1 ||
      target_info->possible_maps().at(0) != expected_target_map) {
    ValueNode* target_map;
    GET_VALUE_OR_ABORT(
        target_map,
        BuildLoadTaggedField(proxy_target, offsetof(HeapObject, map_)));
    return Select(
        [&](BranchBuilder& builder) {
          return BuildBranchIfReferenceEqual(builder, target_map,
                                             GetConstant(expected_target_map));
        },
        [&]() -> ReduceResult { return result; },
        [&]() -> ReduceResult {
          // Return the runtime call's result (which forwards `result`) so that
          // a lazy deopt during the check does not overwrite the load result.
          return BuildCallRuntime(Runtime::kCheckProxyGetSetTrapResult,
                                  {argument_name, proxy_target, result,
                                   GetSmiConstant(JSProxy::kGet)});
        });
  }

  return result;
}

template <typename GenericAccessFunc>
MaybeReduceResult MaglevGraphBuilder::TryBuildLoadNamedProperty(
    ValueNode* receiver, ValueNode* lookup_start_object, compiler::NameRef name,
    compiler::FeedbackSource& feedback_source,
    GenericAccessFunc&& build_generic_access) {
  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(feedback_source,
                                             compiler::AccessMode::kLoad, name);
  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericNamedAccess);
    case compiler::ProcessedFeedback::kNamedAccess: {
      RETURN_IF_DONE(TryReuseKnownPropertyLoad(lookup_start_object, name));
      return TryBuildNamedAccess(
          receiver, lookup_start_object, processed_feedback.AsNamedAccess(),
          feedback_source, compiler::AccessMode::kLoad, build_generic_access);
    }
    case compiler::ProcessedFeedback::kHomomorphicPropertyAccess: {
      RETURN_IF_DONE(TryReuseKnownPropertyLoad(lookup_start_object, name));
      return TryBuildHomomorphicNamedAccess(
          receiver, lookup_start_object,
          processed_feedback.AsHomomorphicPropertyAccess(), feedback_source,
          compiler::AccessMode::kLoad, build_generic_access);
    }
    case compiler::ProcessedFeedback::kProxy: {
      return TryBuildProxyPropertyAccess(
          receiver, lookup_start_object, name, processed_feedback.AsProxy(),
          feedback_source, compiler::AccessMode::kLoad, build_generic_access);
    }
    default:
      return {};
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildLoadNamedProperty(
    ValueNode* receiver, compiler::NameRef name,
    compiler::FeedbackSource& feedback_source) {
  auto build_generic_access = [this, &receiver, &name, &feedback_source]() {
    ValueNode* context = GetContext();
    return AddNewNode<LoadNamedGeneric>({context, receiver}, name,
                                        feedback_source);
  };
  return TryBuildLoadNamedProperty(receiver, receiver, name, feedback_source,
                                   build_generic_access);
}

ReduceResult MaglevGraphBuilder::VisitGetNamedProperty() {
  // GetNamedProperty <object> <name_index> <slot>
  ValueNode* object = LoadRegister(0);
  compiler::NameRef name = GetRefOperand<Name>(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  PROCESS_AND_RETURN_IF_DONE(
      TryBuildLoadNamedProperty(object, name, feedback_source), SetAccumulator);
  // Create a generic load in the fallthrough.
  ValueNode* context = GetContext();
  return SetAccumulator(
      AddNewNode<LoadNamedGeneric>({context, object}, name, feedback_source));
}

ReduceResult MaglevGraphBuilder::VisitGetNamedPropertyFromSuper() {
  // GetNamedPropertyFromSuper <receiver> <name_index> <slot>
  ValueNode* receiver = LoadRegister(0);
  ValueNode* home_object = GetAccumulator();
  compiler::NameRef name = GetRefOperand<Name>(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  // {home_object} is guaranteed to be a HeapObject.
  ValueNode* home_object_map;
  GET_VALUE_OR_ABORT(home_object_map, BuildLoadMap(home_object));
  ValueNode* lookup_start_object;
  GET_VALUE_OR_ABORT(
      lookup_start_object,
      BuildLoadTaggedField(home_object_map, offsetof(Map, prototype_),
                           NodeType::kJSReceiverOrNull));

  auto build_generic_access = [this, &receiver, &lookup_start_object, &name,
                               &feedback_source]() {
    ValueNode* context = GetContext();
    return AddNewNode<LoadNamedFromSuperGeneric>(
        {context, receiver, lookup_start_object}, name, feedback_source);
  };

  PROCESS_AND_RETURN_IF_DONE(
      TryBuildLoadNamedProperty(receiver, lookup_start_object, name,
                                feedback_source, build_generic_access),
      SetAccumulator);
  // Create a generic load.
  return SetAccumulator(build_generic_access());
}

MaybeReduceResult MaglevGraphBuilder::TryBuildGetKeyedPropertyWithEnumeratedKey(
    ValueNode* object, const compiler::FeedbackSource& feedback_source,
    const compiler::ProcessedFeedback& processed_feedback) {
  if (current_for_in_state.index != nullptr &&
      current_for_in_state.key == current_interpreter_frame_.accumulator()) {
    bool speculating_receiver_map_matches = false;
    if (current_for_in_state.receiver != object) {
      // When the feedback is uninitialized, it is either a keyed load which
      // always hits the enum cache, or a keyed load that had never been
      // reached. In either case, we can check the map of the receiver and use
      // the enum cache if the map match the {cache_type}.
      if (processed_feedback.kind() !=
          compiler::ProcessedFeedback::kInsufficient) {
        return MaybeReduceResult::Fail();
      }
      if (BuildCheckHeapObject(object).IsDoneWithAbort()) {
        return ReduceResult::DoneWithAbort();
      }
      speculating_receiver_map_matches = true;
    }

    if (current_for_in_state.receiver_needs_map_check ||
        speculating_receiver_map_matches) {
      ValueNode* receiver_map;
      GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(object));
      RETURN_IF_ABORT(AddNewNode<CheckDynamicValue>(
          {receiver_map, current_for_in_state.cache_type},
          DeoptimizeReason::kWrongMapDynamic));
      if (current_for_in_state.receiver == object) {
        current_for_in_state.receiver_needs_map_check = false;
      }
    }
    ValueNode* enum_cache_indices = current_for_in_state.enum_cache_indices;
    if (enum_cache_indices == nullptr) {
      // ForInPrepare wasn't visited (e.g. on OSR into the loop), so load the
      // indices from the {cache_type} map, which ForInNext has checked.
      ValueNode* enum_cache;
      GET_VALUE_OR_ABORT(enum_cache,
                         BuildLoadEnumCache(current_for_in_state.cache_type));
      ValueNode* cache_length;
      GET_VALUE_OR_ABORT(cache_length, AddNewNode<LoadEnumCacheLength>(
                                           {current_for_in_state.cache_type}));
      GET_VALUE_OR_ABORT(enum_cache_indices,
                         BuildLoadEnumCacheIndices(enum_cache, cache_length));
    }
    // TODO(leszeks): Cache the field index per iteration.
    ValueNode* field_index;
    GET_VALUE_OR_ABORT(field_index,
                       BuildLoadFixedArrayElement(enum_cache_indices,
                                                  current_for_in_state.index));
    return SetAccumulator(
        AddNewNode<LoadTaggedFieldByFieldIndex>({object, field_index}));
  }
  return MaybeReduceResult::Fail();
}

ReduceResult MaglevGraphBuilder::BuildGetKeyedProperty(
    ValueNode* object, const compiler::FeedbackSource& feedback_source,
    const compiler::ProcessedFeedback& processed_feedback) {
  RETURN_IF_DONE(TryBuildGetKeyedPropertyWithEnumeratedKey(
      object, feedback_source, processed_feedback));

  auto build_generic_access = [this, object, &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* key = GetAccumulator();
    return AddNewNode<GetKeyedGeneric>({context, object, key}, feedback_source);
  };

  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);

    case compiler::ProcessedFeedback::kElementAccess: {
      // Get the accumulator without conversion. TryBuildElementAccess
      // will try to pick the best representation.
      ValueNode* index = current_interpreter_frame_.accumulator();
      MaybeReduceResult result = TryBuildElementAccess(
          object, index, processed_feedback.AsElementAccess(), feedback_source,
          build_generic_access);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);
      break;
    }

    case compiler::ProcessedFeedback::kNamedAccess: {
      ValueNode* key = GetAccumulator();
      RETURN_IF_ABORT(BuildCheckInternalizedStringValueOrByReference(
          key, processed_feedback.AsNamedAccess().name(),
          DeoptimizeReason::kKeyedAccessChanged));

      compiler::NameRef name = processed_feedback.AsNamedAccess().name();
      MaybeReduceResult result = TryReuseKnownPropertyLoad(object, name);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);

      result = TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          compiler::AccessMode::kLoad, build_generic_access);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);
      break;
    }

    case compiler::ProcessedFeedback::kProxy: {
      ValueNode* key = GetAccumulator();
      RETURN_IF_ABORT(BuildCheckInternalizedStringValueOrByReference(
          key, processed_feedback.AsProxy().name(),
          DeoptimizeReason::kKeyedAccessChanged));

      compiler::NameRef name = processed_feedback.AsProxy().name();
      MaybeReduceResult result = TryBuildProxyPropertyAccess(
          object, object, name, processed_feedback.AsProxy(), feedback_source,
          compiler::AccessMode::kLoad, build_generic_access);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);
      break;
    }

    default:
      break;
  }

  // Create a generic load in the fallthrough.
  return SetAccumulator(build_generic_access());
}

const compiler::ProcessedFeedback&
MaglevGraphBuilder::GetFeedbackForKeyedPropertyAccess(
    const compiler::FeedbackSource& feedback_source,
    compiler::AccessMode access_mode, ValueNode* key) {
  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(feedback_source, access_mode,
                                             std::nullopt);
  // Megamorphic element feedback can still be used for a named access if the
  // key is a constant name.
  if (processed_feedback.kind() !=
          compiler::ProcessedFeedback::kElementAccess ||
      !processed_feedback.AsElementAccess().transition_groups().empty()) {
    return processed_feedback;
  }
  auto constant = TryGetConstant<Name>(key);
  if (!constant.has_value()) return processed_feedback;
  // IsArrayIndex requires IsUniqueName, i.e. thin strings must be unpacked.
  compiler::NameRef name = constant.value().UnpackIfThin(broker());
  if (!name.IsUniqueName() || name.object()->IsArrayIndex()) {
    return processed_feedback;
  }
  return processed_feedback.AsElementAccess().Refine(broker(), name);
}

ReduceResult MaglevGraphBuilder::VisitGetKeyedProperty() {
  // GetKeyedProperty <object> <slot>
  ValueNode* object = LoadRegister(0);
  // TODO(leszeks): We don't need to tag the key if it's an Int32 and a simple
  // monomorphic element load.
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      GetFeedbackForKeyedPropertyAccess(
          feedback_source, compiler::AccessMode::kLoad, GetAccumulator());

  return BuildGetKeyedProperty(object, feedback_source, processed_feedback);
}

ReduceResult MaglevGraphBuilder::VisitGetEnumeratedKeyedProperty() {
  // GetEnumeratedKeyedProperty <object> <enum_index> <cache_type> <slot>
  ValueNode* object = LoadRegister(0);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kLoad, std::nullopt);

  return BuildGetKeyedProperty(object, feedback_source, processed_feedback);
}

ReduceResult MaglevGraphBuilder::VisitLdaModuleVariable() {
  // LdaModuleVariable <cell_index> <depth>
  int cell_index = iterator_.GetImmediateOperand(0);
  size_t depth = iterator_.GetUnsignedImmediateOperand(1);
  ContextScopeInfo scope_info = GetCurrentScopeInfo();

  ValueNode* context = GetContextAtDepth(GetContext(), depth, &scope_info);

  ValueNode* module;
  GET_VALUE_OR_ABORT(module, LoadAndCacheContextSlot(
                                 context, Context::EXTENSION_INDEX,
                                 ContextMode::kNoContextCells, scope_info));
  ValueNode* exports_or_imports;
  if (cell_index > 0) {
    GET_VALUE(exports_or_imports,
              BuildLoadTaggedField(module,
                                   offsetof(SourceTextModule, regular_exports_),
                                   NodeType::kAnyHeapObject));
    // The actual array index is (cell_index - 1).
    cell_index -= 1;
  } else {
    GET_VALUE(exports_or_imports,
              BuildLoadTaggedField(module,
                                   offsetof(SourceTextModule, regular_imports_),
                                   NodeType::kAnyHeapObject));
    // The actual array index is (-cell_index - 1).
    cell_index = -cell_index - 1;
  }
  ValueNode* cell;
  GET_VALUE(cell, BuildLoadFixedArrayElement(exports_or_imports, cell_index));
  ValueNode* value;
  GET_VALUE(value, BuildLoadTaggedField(cell, offsetof(Cell, maybe_value_)));
  SetAccumulator(value);
  return ReduceResult::Done();
}

ValueNode* MaglevGraphBuilder::GetContextAtDepth(ValueNode* context,
                                                 size_t depth,
                                                 ContextScopeInfo* scope_info) {
  MinimizeContextChainDepth(&context, &depth, scope_info);

  compiler::OptionalContextRef maybe_ref =
      FunctionContextSpecialization::TryToRef(compilation_unit_, context,
                                              *scope_info, &depth);
  if (maybe_ref.has_value()) {
    context = GetConstant(maybe_ref.value());
    // `context` is now a `HeapConstant`, so any subsequent `GetContextAtDepth`
    // call on `context` (e.g. in `CheckContextExtensions`) will resolve
    // directly via the `HeapConstant` fast path in `TryToRef` without
    // consulting `scope_info->specialization_context_distance()`.
    *scope_info = ContextScopeInfo(maybe_ref.value().scope_info(broker()));
  }

  for (size_t i = 0; i < depth; i++) {
    GET_VALUE(context, LoadAndCacheContextSlot(context, Context::PREVIOUS_INDEX,
                                               ContextMode::kNoContextCells,
                                               *scope_info));

    reducer_.RecordTypeNoAbort(context, NodeType::kContext);

    DCHECK(!IsEmptyNodeType(GetType(context)));

    CHECK(scope_info->HasOuterScopeInfo());
    *scope_info = scope_info->OuterScopeInfo(broker());
  }

  return context;
}

ReduceResult MaglevGraphBuilder::VisitStaModuleVariable() {
  // StaModuleVariable <cell_index> <depth>
  int cell_index = iterator_.GetImmediateOperand(0);
  if (V8_UNLIKELY(cell_index < 0)) {
    // TODO(verwaest): Make this fail as well.
    return BuildCallRuntime(Runtime::kAbort,
                            {GetSmiConstant(static_cast<int>(
                                AbortReason::kUnsupportedModuleOperation))});
  }

  size_t depth = iterator_.GetUnsignedImmediateOperand(1);
  ContextScopeInfo scope_info = GetCurrentScopeInfo();

  ValueNode* context = GetContextAtDepth(GetContext(), depth, &scope_info);

  ValueNode* module;
  GET_VALUE_OR_ABORT(module, LoadAndCacheContextSlot(
                                 context, Context::EXTENSION_INDEX,
                                 ContextMode::kNoContextCells, scope_info));
  ValueNode* exports;
  GET_VALUE(exports, BuildLoadTaggedField(
                         module, offsetof(SourceTextModule, regular_exports_),
                         NodeType::kAnyHeapObject));
  // The actual array index is (cell_index - 1).
  cell_index -= 1;
  ValueNode* cell;
  GET_VALUE(cell, BuildLoadFixedArrayElement(exports, cell_index));
  return BuildStoreTaggedField(cell, GetAccumulator(),
                               offsetof(Cell, maybe_value_),
                               StoreTaggedMode::kDefault);
}

ReduceResult MaglevGraphBuilder::BuildLoadGlobal(
    compiler::NameRef name, compiler::FeedbackSource& feedback_source,
    TypeofMode typeof_mode) {
  const compiler::ProcessedFeedback& access_feedback =
      broker()->GetFeedbackForGlobalAccess(feedback_source);

  if (access_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForGenericGlobalAccess);
  }

  const compiler::GlobalAccessFeedback& global_access_feedback =
      access_feedback.AsGlobalAccess();
  PROCESS_AND_RETURN_IF_DONE(TryBuildGlobalLoad(global_access_feedback),
                             SetAccumulator);

  ValueNode* context = GetContext();
  return SetAccumulator(
      AddNewNode<LoadGlobal>({context}, name, feedback_source, typeof_mode));
}

ReduceResult MaglevGraphBuilder::VisitSetNamedProperty() {
  // SetNamedProperty <object> <name_index> <slot>
  ValueNode* object = LoadRegister(0);
  compiler::NameRef name = GetRefOperand<Name>(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kStore, name);

  auto build_generic_access = [this, object, &name, &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    return AddNewNode<SetNamedGeneric>({context, object, value}, name,
                                       feedback_source);
  };

  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericNamedAccess);

    case compiler::ProcessedFeedback::kNamedAccess:
      RETURN_IF_DONE(TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          compiler::AccessMode::kStore, build_generic_access));
      break;
    default:
      break;
  }

  // Create a generic store in the fallthrough.
  return build_generic_access();
}

ReduceResult MaglevGraphBuilder::VisitGetPrivateField() {
  ValueNode* current_context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  ValueNode* name;
  GET_VALUE_OR_ABORT(
      name,
      BuildLoadContextSlot(
          current_context, depth, slot_index, ContextMode::kNoContextCells,
          register_scope_infos_[iterator_.GetRegisterOperand(0)]));

  ValueNode* object = LoadRegister(3);
  FeedbackSlot slot = GetSlotOperand(4);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kLoad, std::nullopt);

  auto build_generic_access = [this, object, name, &feedback_source]() {
    ValueNode* current_context = GetContext();
    return AddNewNode<GetKeyedGeneric>({current_context, object, name},
                                       feedback_source);
  };

  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);

    case compiler::ProcessedFeedback::kNamedAccess: {
      RETURN_IF_ABORT(BuildCheckInternalizedStringValueOrByReference(
          name, processed_feedback.AsNamedAccess().name(),
          DeoptimizeReason::kKeyedAccessChanged));

      compiler::NameRef name_ref = processed_feedback.AsNamedAccess().name();
      MaybeReduceResult result = TryReuseKnownPropertyLoad(object, name_ref);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);

      result = TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          compiler::AccessMode::kLoad, build_generic_access);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);
      break;
    }
    default:
      break;
  }

  return SetAccumulator(build_generic_access());
}

ReduceResult MaglevGraphBuilder::VisitSetPrivateField() {
  ValueNode* current_context = LoadRegister(0);
  int slot_index = iterator_.GetContextSlotOperand(1);
  size_t depth = iterator_.GetUnsignedImmediateOperand(2);
  ValueNode* name;
  GET_VALUE_OR_ABORT(
      name,
      BuildLoadContextSlot(
          current_context, depth, slot_index, ContextMode::kNoContextCells,
          register_scope_infos_[iterator_.GetRegisterOperand(0)]));

  ValueNode* object = LoadRegister(3);
  FeedbackSlot slot = GetSlotOperand(4);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kStore, std::nullopt);

  auto build_generic_access = [this, object, name, &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    return AddNewNode<SetKeyedGeneric>({context, object, name, value},
                                       feedback_source);
  };

  return BuildSetKeyedProperty(object, name, compiler::AccessMode::kStore,
                               feedback_source, processed_feedback,
                               build_generic_access);
}

ReduceResult MaglevGraphBuilder::VisitSetPrototypeProperties() {
  // VisitSetPrototypeProperties <name_index>

  ValueNode* acc = GetAccumulator();
  ValueNode* index =
      GetConstant(GetRefOperand<ObjectBoilerplateDescription>(0));
  ValueNode* slot = GetSmiConstant(GetSlotOperand(1).ToInt());

  ValueNode* tagged_acc;
  GET_VALUE_OR_ABORT(tagged_acc, GetTaggedValue(acc));
  return BuildCallRuntime(
      Runtime::kSetPrototypeProperties,
      {// The object (in accumulator) upon whose prototype boilerplate shall be
       // applied
       tagged_acc,
       // Index of the ObjectBoilerplateDescription whose properties will be
       // merged in to the above object
       index,
       // Array of feedback cells. Needed to instantiate ShareFunctionInfo(s)
       // from the boilerplate
       GetConstant(feedback().GetClosureFeedbackCellArrayRef(broker())),
       // Index of the feedback cell of the first ShareFunctionInfo. We may
       // assume all other SFI to be tightly packed.
       slot});
}

ReduceResult MaglevGraphBuilder::VisitDefineNamedOwnProperty() {
  // DefineNamedOwnProperty <object> <name_index> <slot>
  return VisitDefineNamedOwnPropertyHelper(false);
}

ReduceResult MaglevGraphBuilder::VisitDefineNamedOwnPropertyInLiteral() {
  // DefineNamedOwnPropertyInLiteral <object> <name_index> <slot>
  return VisitDefineNamedOwnPropertyHelper(true);
}

ReduceResult MaglevGraphBuilder::VisitDefineNamedOwnPropertyHelper(
    bool in_literal) {
  ValueNode* object = LoadRegister(0);
  compiler::NameRef name = GetRefOperand<Name>(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kStore, name);

  auto build_generic_access = [this, object, &name, in_literal,
                               &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    return AddNewNode<DefineNamedOwnGeneric>({context, object, value}, name,
                                             in_literal, feedback_source);
  };
  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericNamedAccess);

    case compiler::ProcessedFeedback::kNamedAccess:
      RETURN_IF_DONE(TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          in_literal ? compiler::AccessMode::kStoreInLiteral
                     : compiler::AccessMode::kDefine,
          build_generic_access));
      break;

    default:
      break;
  }

  // Create a generic store in the fallthrough.
  return build_generic_access();
}

ReduceResult MaglevGraphBuilder::BuildSetKeyedProperty(
    ValueNode* object, ValueNode* index, compiler::AccessMode access_mode,
    const compiler::FeedbackSource& feedback_source,
    const compiler::ProcessedFeedback& processed_feedback,
    base::FunctionRef<ReduceResult()> generic_setter) {
  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);

    case compiler::ProcessedFeedback::kNamedAccess: {
      RETURN_IF_ABORT(BuildCheckInternalizedStringValueOrByReference(
          index, processed_feedback.AsNamedAccess().name(),
          DeoptimizeReason::kKeyedAccessChanged));

      RETURN_IF_DONE(TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          access_mode, generic_setter));
      break;
    }

    case compiler::ProcessedFeedback::kElementAccess: {
      RETURN_IF_DONE(TryBuildElementAccess(object, index,
                                           processed_feedback.AsElementAccess(),
                                           feedback_source, generic_setter));
      break;
    }

    default:
      break;
  }

  // Create a generic store in the fallthrough.
  return generic_setter();
}

ReduceResult MaglevGraphBuilder::VisitSetKeyedProperty() {
  // SetKeyedProperty <object> <key> <slot>
  ValueNode* object = LoadRegister(0);
  ValueNode* key = LoadRegister(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kStore, std::nullopt);

  auto build_generic_access = [this, object, key, &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    return AddNewNode<SetKeyedGeneric>({context, object, key, value},
                                       feedback_source);
  };

  return BuildSetKeyedProperty(object, key, compiler::AccessMode::kStore,
                               feedback_source, processed_feedback,
                               build_generic_access);
}

ReduceResult MaglevGraphBuilder::VisitDefineKeyedOwnProperty() {
  // DefineKeyedOwnProperty <object> <key> <flags> <slot>
  ValueNode* object = LoadRegister(0);
  ValueNode* key = LoadRegister(1);
  int raw_flags = GetFlag8Operand(2);
  DefineKeyedOwnPropertyFlags flags(raw_flags);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kDefine, std::nullopt);

  auto build_generic_access = [this, object, key, raw_flags,
                               &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    ValueNode* flags_node = GetSmiConstant(raw_flags);
    return AddNewNode<DefineKeyedOwnGeneric>(
        {context, object, key, value, flags_node}, feedback_source);
  };

  if (flags & DefineKeyedOwnPropertyFlag::kSetFunctionName) {
    if (processed_feedback.IsInsufficient()) {
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);
    }
    return build_generic_access();
  }

  return BuildSetKeyedProperty(object, key, compiler::AccessMode::kDefine,
                               feedback_source, processed_feedback,
                               build_generic_access);
}

ReduceResult MaglevGraphBuilder::VisitStaInArrayLiteral() {
  // StaInArrayLiteral <object> <index> <slot>
  ValueNode* object = LoadRegister(0);
  ValueNode* index = LoadRegister(1);
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForPropertyAccess(
          feedback_source, compiler::AccessMode::kStoreInLiteral, std::nullopt);

  auto build_generic_access = [this, object, index, &feedback_source]() {
    ValueNode* context = GetContext();
    ValueNode* value = GetAccumulator();
    return AddNewNode<StoreInArrayLiteralGeneric>(
        {context, object, index, value}, feedback_source);
  };

  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);

    case compiler::ProcessedFeedback::kElementAccess: {
      RETURN_IF_DONE(TryBuildElementAccess(
          object, index, processed_feedback.AsElementAccess(), feedback_source,
          build_generic_access));
      break;
    }

    default:
      break;
  }

  // Create a generic store in the fallthrough.
  return build_generic_access();
}

ReduceResult MaglevGraphBuilder::VisitDefineKeyedOwnPropertyInLiteral() {
  ValueNode* object = LoadRegister(0);
  ValueNode* name = LoadRegister(1);
  ValueNode* value = GetAccumulator();
  ValueNode* flags = GetSmiConstant(GetFlag8Operand(2));
  ValueNode* slot = GetTaggedIndexConstant(GetSlotOperand(3).ToInt());
  ValueNode* feedback_vector = GetConstant(feedback());
  return BuildCallRuntime(Runtime::kDefineKeyedOwnPropertyInLiteral,
                          {object, name, value, flags, feedback_vector, slot});
}

ReduceResult MaglevGraphBuilder::VisitAdd() {
  return VisitBinaryOperation<Operation::kAdd>();
}
ReduceResult MaglevGraphBuilder::VisitAdd_StringConstant_Internalize() {
  ValueNode* left = LoadRegister(0);
  ValueNode* right = GetAccumulator();
  FeedbackNexus nexus = FeedbackNexusForOperand(1);
  ValueNode* slot = GetSmiConstant(nexus.slot().ToInt());
  using ASVariant = AddStringConstantAndInternalizeVariant;
  uint8_t flags = GetFlag8Operand(2);
  CHECK(flags == static_cast<uint8_t>(ASVariant::kLhsIsStringConstant) ||
        flags == static_cast<uint8_t>(ASVariant::kRhsIsStringConstant));
  const ASVariant as_variant = static_cast<ASVariant>(flags);

  ReduceResult result = ReduceResult::Done();
  if (is_inline()) {
    static constexpr auto kTargetL =
        Builtin::kAddLhsIsStringConstantInternalizeWithVector;
    static constexpr auto kTargetR =
        Builtin::kAddRhsIsStringConstantInternalizeWithVector;
    ValueNode* vector = GetConstant(feedback());
    result = as_variant == ASVariant::kLhsIsStringConstant
                 ? BuildCallBuiltinWithTaggedInputs<kTargetL>(
                       {left, right, slot, vector})
                 : BuildCallBuiltinWithTaggedInputs<kTargetR>(
                       {left, right, slot, vector});
  } else {
    static constexpr auto kTargetL =
        Builtin::kAddLhsIsStringConstantInternalizeTrampoline;
    static constexpr auto kTargetR =
        Builtin::kAddRhsIsStringConstantInternalizeTrampoline;
    result =
        as_variant == ASVariant::kLhsIsStringConstant
            ? BuildCallBuiltinWithTaggedInputs<kTargetL>({left, right, slot})
            : BuildCallBuiltinWithTaggedInputs<kTargetR>({left, right, slot});
  }
  return SetAccumulator(result);
}
ReduceResult MaglevGraphBuilder::VisitSub() {
  return VisitBinaryOperation<Operation::kSubtract>();
}
ReduceResult MaglevGraphBuilder::VisitMul() {
  return VisitBinaryOperation<Operation::kMultiply>();
}
ReduceResult MaglevGraphBuilder::VisitDiv() {
  return VisitBinaryOperation<Operation::kDivide>();
}
ReduceResult MaglevGraphBuilder::VisitMod() {
  return VisitBinaryOperation<Operation::kModulus>();
}
ReduceResult MaglevGraphBuilder::VisitExp() {
  return VisitBinaryOperation<Operation::kExponentiate>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseOr() {
  return VisitBinaryOperation<Operation::kBitwiseOr>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseXor() {
  return VisitBinaryOperation<Operation::kBitwiseXor>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseAnd() {
  return VisitBinaryOperation<Operation::kBitwiseAnd>();
}
ReduceResult MaglevGraphBuilder::VisitShiftLeft() {
  return VisitBinaryOperation<Operation::kShiftLeft>();
}
ReduceResult MaglevGraphBuilder::VisitShiftRight() {
  return VisitBinaryOperation<Operation::kShiftRight>();
}
ReduceResult MaglevGraphBuilder::VisitShiftRightLogical() {
  return VisitBinaryOperation<Operation::kShiftRightLogical>();
}

ReduceResult MaglevGraphBuilder::VisitAddSmi() {
  return VisitBinarySmiOperation<Operation::kAdd>();
}
ReduceResult MaglevGraphBuilder::VisitSubSmi() {
  return VisitBinarySmiOperation<Operation::kSubtract>();
}
ReduceResult MaglevGraphBuilder::VisitMulSmi() {
  return VisitBinarySmiOperation<Operation::kMultiply>();
}
ReduceResult MaglevGraphBuilder::VisitDivSmi() {
  return VisitBinarySmiOperation<Operation::kDivide>();
}
ReduceResult MaglevGraphBuilder::VisitModSmi() {
  return VisitBinarySmiOperation<Operation::kModulus>();
}
ReduceResult MaglevGraphBuilder::VisitExpSmi() {
  return VisitBinarySmiOperation<Operation::kExponentiate>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseOrSmi() {
  return VisitBinarySmiOperation<Operation::kBitwiseOr>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseXorSmi() {
  return VisitBinarySmiOperation<Operation::kBitwiseXor>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseAndSmi() {
  return VisitBinarySmiOperation<Operation::kBitwiseAnd>();
}
ReduceResult MaglevGraphBuilder::VisitShiftLeftSmi() {
  return VisitBinarySmiOperation<Operation::kShiftLeft>();
}
ReduceResult MaglevGraphBuilder::VisitShiftRightSmi() {
  return VisitBinarySmiOperation<Operation::kShiftRight>();
}
ReduceResult MaglevGraphBuilder::VisitShiftRightLogicalSmi() {
  return VisitBinarySmiOperation<Operation::kShiftRightLogical>();
}

ReduceResult MaglevGraphBuilder::VisitInc() {
  return VisitUnaryOperation<Operation::kIncrement>();
}
ReduceResult MaglevGraphBuilder::VisitDec() {
  return VisitUnaryOperation<Operation::kDecrement>();
}
ReduceResult MaglevGraphBuilder::VisitNegate() {
  return VisitUnaryOperation<Operation::kNegate>();
}
ReduceResult MaglevGraphBuilder::VisitBitwiseNot() {
  return VisitUnaryOperation<Operation::kBitwiseNot>();
}

ReduceResult MaglevGraphBuilder::VisitToBooleanLogicalNot() {
  return SetAccumulator(
      reducer_.BuildToBoolean</* flip */ true>(GetAccumulator()));
}

ReduceResult MaglevGraphBuilder::BuildLogicalNot(ValueNode* value) {
  RETURN_IF_DONE(reducer_.TryFoldLogicalNot(value));

  return AddNewNode<LogicalNot>({value});
}

ReduceResult MaglevGraphBuilder::VisitLogicalNot() {
  // Invariant: accumulator must already be a boolean value.
  return SetAccumulator(BuildLogicalNot(GetAccumulator()));
}

ReduceResult MaglevGraphBuilder::VisitTypeOf() {
  ValueNode* value = GetAccumulator();
  PROCESS_AND_RETURN_IF_DONE(TryReduceTypeOf(value), SetAccumulator);

  FeedbackNexus nexus = FeedbackNexusForOperand(0);
  TypeOfFeedback::Result feedback = nexus.GetTypeOfFeedback();
  switch (feedback) {
    case TypeOfFeedback::kNone:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForTypeOf);
    case TypeOfFeedback::kSmi:
      RETURN_IF_ABORT(BuildCheckSmi(value));
      SetAccumulator(GetRootConstant(RootIndex::knumber_string));
      return ReduceResult::Done();
    case TypeOfFeedback::kNumber:
      RETURN_IF_ABORT(BuildCheckNumber(value));
      SetAccumulator(GetRootConstant(RootIndex::knumber_string));
      return ReduceResult::Done();
    case TypeOfFeedback::kString:
      RETURN_IF_ABORT(BuildCheckString(value));
      SetAccumulator(GetRootConstant(RootIndex::kstring_string));
      return ReduceResult::Done();
    case TypeOfFeedback::kFunction:
      RETURN_IF_ABORT(AddNewNode<CheckDetectableCallable>(
          {value}, GetCheckType(GetType(value))));
      RETURN_IF_ABORT(reducer_.RecordType(value, NodeType::kCallable));
      SetAccumulator(GetRootConstant(RootIndex::kfunction_string));
      return ReduceResult::Done();
    default:
      break;
  }

  return SetAccumulator(
      BuildCallBuiltinWithTaggedInputs<Builtin::kTypeof>({value}));
}

ReduceResult MaglevGraphBuilder::VisitDeletePropertyStrict() {
  ValueNode* object = LoadRegister(0);
  ValueNode* key = GetAccumulator();
  ValueNode* context = GetContext();
  return SetAccumulator(AddNewNode<DeleteProperty>({context, object, key},
                                                   LanguageMode::kStrict));
}

ReduceResult MaglevGraphBuilder::VisitDeletePropertySloppy() {
  ValueNode* object = LoadRegister(0);
  ValueNode* key = GetAccumulator();
  ValueNode* context = GetContext();
  return SetAccumulator(AddNewNode<DeleteProperty>({context, object, key},
                                                   LanguageMode::kSloppy));
}

ReduceResult MaglevGraphBuilder::VisitGetSuperConstructor() {
  ValueNode* active_function = GetAccumulator();
  // TODO(victorgomes): Maybe BuildLoadTaggedField should support constants
  // instead.
  if (compiler::OptionalHeapObjectRef constant =
          TryGetConstant<HeapObject>(active_function)) {
    compiler::MapRef map = constant->map(broker());
    if (map.is_stable()) {
      broker()->dependencies()->DependOnStableMap(map);
      ValueNode* map_proto = GetConstant(map.prototype(broker()));
      StoreRegister(iterator_.GetRegisterOperand(0), map_proto);
      return ReduceResult::Done();
    }
  }
  ValueNode* map;
  GET_VALUE(map, BuildLoadMap(active_function));
  ValueNode* map_proto;
  GET_VALUE(map_proto, BuildLoadTaggedField(map, offsetof(Map, prototype_),
                                            NodeType::kJSReceiverOrNull));
  StoreRegister(iterator_.GetRegisterOperand(0), map_proto);
  return ReduceResult::Done();
}

bool MaglevGraphBuilder::HasValidInitialMap(
    compiler::JSFunctionRef new_target, compiler::JSFunctionRef constructor) {
  if (!new_target.IsJSFunctionWithPrototype()) return false;
  if (!new_target.map(broker()).is_constructor()) return false;
  if (!new_target.has_initial_map(broker())) return false;
  compiler::MapRef initial_map = new_target.initial_map(broker());
  compiler::OptionalObjectRef ctor = initial_map.GetConstructor(broker());
  return ctor.has_value() && ctor->equals(constructor);
}

MaybeReduceResult
MaglevGraphBuilder::TryBuildFindNonDefaultConstructorOrConstruct(
    ValueNode* super_constructor, ValueNode* new_target,
    std::pair<interpreter::Register, interpreter::Register> result) {
  // See also:
  // JSNativeContextSpecialization::ReduceJSFindNonDefaultConstructorOrConstruct

  compiler::OptionalHeapObjectRef maybe_constant =
      TryGetConstant<HeapObject>(super_constructor);
  if (!maybe_constant) return {};

  compiler::MapRef super_constructor_map = maybe_constant->map(broker());
  compiler::HeapObjectRef current = maybe_constant.value();

  // TODO(v8:13091): Don't produce incomplete stack traces when debug is active.
  // We already deopt when a breakpoint is set. But it would be even nicer to
  // avoid producting incomplete stack traces when when debug is active, even if
  // there are no breakpoints - then a user inspecting stack traces via Dev
  // Tools would always see the full stack trace.

  while (true) {
    if (!current.IsJSFunction()) return {};
    compiler::JSFunctionRef current_function = current.AsJSFunction();

    // If there are class fields, bail out. TODO(v8:13091): Handle them here.
    if (current_function.shared(broker())
            .requires_instance_members_initializer()) {
      return {};
    }

    // If there are private methods, bail out. TODO(v8:13091): Handle them here.
    if (current_function.context(broker())
            .scope_info(broker())
            .ClassScopeHasPrivateBrand()) {
      return {};
    }

    FunctionKind kind = current_function.shared(broker()).kind();
    if (kind != FunctionKind::kDefaultDerivedConstructor) {
      // The hierarchy walk will end here; this is the last change to bail out
      // before creating new nodes.
      compiler::OptionalJSFunctionRef new_target_function;
      if (kind == FunctionKind::kDefaultBaseConstructor) {
        // Creating the instance reads new_target.prototype, which can run user
        // code unless new_target is a JSFunction with a prototype slot (e.g. if
        // it's a Proxy or a bound function). Only reduce if new_target is
        // known to be such a function; otherwise, the generic
        // FindNonDefaultConstructorOrConstruct call leaves creating the
        // instance to the regular Construct path. We don't check a non-constant
        // new_target at runtime.
        // TODO(marja): Handle non-constant new_targets too.
        compiler::OptionalHeapObjectRef new_target_constant =
            TryGetConstant<HeapObject>(new_target);
        if (!new_target_constant ||
            !new_target_constant->IsJSFunctionWithPrototype()) {
          return {};
        }
        new_target_function = new_target_constant->AsJSFunction();
      }

      if (!broker()->dependencies()->DependOnArrayIteratorProtector()) {
        return {};
      }

      if (kind == FunctionKind::kDefaultBaseConstructor) {
        // Store the result register first, so that a lazy deopt in
        // `FastNewObject` writes `true` to this register.
        StoreRegister(result.first, GetBooleanConstant(true));

        ValueNode* object;
        if (HasValidInitialMap(new_target_function.value(), current_function)) {
          GET_VALUE_OR_ABORT(
              object,
              reducer_.BuildInlinedAllocation(
                  reducer_.CreateJSConstructor(new_target_function.value())));
        } else {
          // We've already stored "true" into result.first, so a deopt here just
          // has to store result.second.
          LazyDeoptResultLocationScope new_location(this, result.second, 1);
          GET_VALUE_OR_ABORT(
              object, BuildCallBuiltinWithTaggedInputs<Builtin::kFastNewObject>(
                          {GetConstant(current_function), new_target}));
        }
        StoreRegister(result.second, object);
      } else {
        StoreRegister(result.first, GetBooleanConstant(false));
        StoreRegister(result.second, GetConstant(current));
      }

      if (!maybe_constant->equals(current_function)) {
        broker()->dependencies()->DependOnStablePrototypeChain(
            super_constructor_map, WhereToStart::kStartAtReceiver,
            current_function);
      }
      return ReduceResult::Done();
    }

    // Keep walking up the class tree.
    current = current_function.map(broker()).prototype(broker());
  }
}

ReduceResult MaglevGraphBuilder::VisitFindNonDefaultConstructorOrConstruct() {
  ValueNode* super_constructor = LoadRegister(0);
  ValueNode* new_target = LoadRegister(1);

  auto register_pair = iterator_.GetRegisterPairOperand(2);

  RETURN_IF_DONE(TryBuildFindNonDefaultConstructorOrConstruct(
      super_constructor, new_target, register_pair));

  CallBuiltin* result;
  GET_VALUE_OR_ABORT(result,
                     BuildCallBuiltinWithTaggedInputs<
                         Builtin::kFindNonDefaultConstructorOrConstruct>(
                         {super_constructor, new_target}));
  StoreRegisterPair(register_pair, result);
  return ReduceResult::Done();
}

namespace {
void ForceEscapeIfAllocation(ValueNode* value) {
  if (Allocation* alloc = value->UnwrapAliases()->TryCast<Allocation>()) {
    alloc->ForceEscaping();
  }
}
}  // namespace

// Side-effecting lazy deopts may invoke JS that inspects active sloppy normal
// JS function parameters via Function.prototype.arguments. Mark them as
// escaped during build so TryGetNonEscapingAllocation does not assume they are
// unmutated if they escape later and are not elided; elision remains sound
// because ArgumentsFromDeoptInfo deopts on materialized objects.
void MaglevGraphBuilder::MarkSloppyDeoptParametersEscaped(
    const DeoptFrame& top_frame) {
  DCHECK(graph_->has_allocations());
  auto mark = [](ValueNode* node) {
    if (Allocation* alloc = node->TryCast<Allocation>()) {
      alloc->mark_escaped_during_build();
    }
  };
  const DeoptFrame* caller_frame = GetCallerDeoptFrame();
  for (const DeoptFrame* frame = &top_frame; frame != nullptr;
       frame = frame->parent()) {
    if (frame == caller_frame) {
      // Caller frames are immutable and the mark is never cleared, so one walk
      // per builder suffices.
      if (caller_deopt_frames_marked_escaped_) return;
      caller_deopt_frames_marked_escaped_ = true;
    }
    switch (frame->type()) {
      case DeoptFrame::FrameType::kInterpretedFrame: {
        const InterpretedDeoptFrame& interpreted = frame->as_interpreted();
        if (!interpreted.unit()
                 .shared_function_info()
                 .IsSloppyNormalJSFunction()) {
          break;
        }
        interpreted.frame_state()->ForEachParameter(
            interpreted.unit(),
            [&](ValueNode* node, interpreter::Register reg) {
              if (!reg.is_receiver()) mark(node);
            });
        break;
      }
      case DeoptFrame::FrameType::kInlinedArgumentsFrame: {
        const InlinedArgumentsDeoptFrame& inlined_args =
            frame->as_inlined_arguments();
        if (!inlined_args.unit()
                 .shared_function_info()
                 .IsSloppyNormalJSFunction()) {
          break;
        }
        for (ValueNode* arg : inlined_args.arguments()) {
          mark(arg);
        }
        break;
      }
      case DeoptFrame::FrameType::kConstructInvokeStubFrame:
      case DeoptFrame::FrameType::kBuiltinContinuationFrame:
        break;
    }
  }
}

// Runtime arguments-object fallbacks read inlined arguments from the deopt
// frame via GetCallerArguments; force-escape them so graph-building queries
// treat them as potentially mutated and escape analysis avoids deopt loops.
// TODO(jgruber): TurbolevEscapeAnalysis does not check forced_escaping().
void MaglevGraphBuilder::ForceEscapeInlinedArguments() {
  if (!is_inline()) return;
  for (ValueNode* arg : caller_details_->arguments) {
    ForceEscapeIfAllocation(arg);
  }
}

ReduceResult MaglevGraphBuilder::BuildInlineFunction(
    SourcePosition call_site_position, ValueNode* context, ValueNode* function,
    ValueNode* new_target) {
  DCHECK(is_inline());
  DCHECK_GT(caller_details_->arguments.size(), 0);

  compiler::SharedFunctionInfoRef shared =
      compilation_unit_->shared_function_info();
  compiler::BytecodeArrayRef bytecode = compilation_unit_->bytecode();
  compiler::FeedbackVectorRef feedback = compilation_unit_->feedback();

  // TODO(dmercadier): when inlining a resumable function, we're really just
  // inlining the initialization part, since the rest of the function is only
  // executed when calling .next() on the generator. We're currently relying on
  // optimizations to detect this statically and remove the whole graph except
  // for the initialization of the generator object, but it would make sense to
  // only just inling the initialization part from the start.

  if (compilation_unit_->info()->is_tracing_enabled()) {
    if (v8_flags.maglev_print_inlined && v8_flags.maglev_print_bytecode) {
      std::cout << "\n----- Inlining " << Brief(*shared.object())
                << " with bytecode -----" << std::endl;
      BytecodeArray::Disassemble(bytecode.object(), std::cout);
      if (v8_flags.maglev_print_feedback) {
        i::Print(*feedback.object(), std::cout);
      }
    } else {
      TRACE("== Inlining " << shared.object());
    }
  }

  DCHECK(!graph()->HasReachedMaxInliningId());
  graph()->inlined_functions().push_back(
      OptimizedCompilationInfo::InlinedFunctionHolder(
          shared.object(), bytecode.object(), call_site_position));
  if (feedback.object()->invocation_count_before_stable(kRelaxedLoad) >
      v8_flags.invocation_count_for_early_optimization) {
    compilation_unit_->info()->set_could_not_inline_all_candidates();
  }
  inlining_id_ = static_cast<int>(graph()->inlined_functions().size() - 1);

  if (should_abort_compilation_) {
    // We will abort the compilation at the end.
    return reducer_.BuildAbort(AbortReason::kMaglevGraphBuildingFailed);
  }

  DCHECK_NE(inlining_id_, SourcePosition::kNotInlined);
  reducer_.SetBytecodeOffset(entrypoint_);
  reducer_.SetStartSourcePosition(inlining_id_);

  // Manually create the prologue of the inner function graph, so that we
  // can manually set up the arguments.
  DCHECK_NOT_NULL(current_block());

  // Set receiver.
  SetArgument(0, caller_details_->arguments[0]);

  // The inlined function could call a builtin that iterates the frame, the
  // receiver needs to have been materialized.
  // TODO(victorgomes): Can we relax this requirement? Maybe we can allocate the
  // object lazily? This is also only required if the inlined function is not a
  // leaf (ie. it calls other functions).
  ForceEscapeIfAllocation(caller_details_->arguments[0]);

  // Set remaining arguments.
  RootConstant* undefined_constant =
      GetRootConstant(RootIndex::kUndefinedValue);
  int args_count = static_cast<int>(caller_details_->arguments.size()) - 1;
  int formal_parameter_count = compilation_unit_->parameter_count() - 1;
  for (int i = 0; i < formal_parameter_count; i++) {
    ValueNode* arg_value =
        i < args_count ? caller_details_->arguments[i + 1] : undefined_constant;
    SetArgument(i + 1, arg_value);
  }

  inlined_new_target_ = new_target;

  BuildRegisterFrameInitialization(context, function, new_target);

  BuildMergeStates();

  InitializeScopeInfo();

  EndPrologue();
  in_prologue_ = false;

  // Build the inlined function body.
  BuildBody();

  // All returns in the inlined body jump to a merge point one past the bytecode
  // length (i.e. at offset bytecode.length()). If there isn't one already,
  // create a block at this fake offset and have it jump out of the inlined
  // function, into a new block that we create which resumes execution of the
  // outer function.
  if (!current_block()) {
    // If we don't have a merge state at the inline_exit_offset, then there is
    // no control flow that reaches the end of the inlined function, either
    // because of infinite loops or deopts
    if (merge_states_[inline_exit_offset()] == nullptr) {
      TRACE("== Finished inlining (abort) " << shared.object());
      return ReduceResult::DoneWithAbort();
    }

    ProcessMergePoint(inline_exit_offset(), /*preserve_kna*/ false);
    StartNewBlock(inline_exit_offset(), /*predecessor*/ nullptr);
  }

  if (V8_UNLIKELY(should_abort_compilation_)) {
    // We will abort the compilation at the end.
    TRACE("== Finished inlining (abort) " << shared.object());
    return reducer_.BuildAbort(AbortReason::kMaglevGraphBuildingFailed);
  }

  TRACE("== Finished inlining " << shared.object());

  // Pull the returned accumulator value out of the inlined function's final
  // merged return state.
  return current_interpreter_frame_.accumulator();
}

#define TRACE_CANNOT_INLINE(...) \
  TRACE_INLINING(TraceSkip(shared) << __VA_ARGS__)



bool MaglevGraphBuilder::IsFunctionCandidateForEagerInlining(
    compiler::SharedFunctionInfoRef shared, CallArguments& args) {
  if (V8_UNLIKELY(shared.is_eager_inlining_disabled(broker()))) return false;
  compiler::BytecodeArrayRef bytecode = shared.GetBytecodeArray(broker());
  if (bytecode.length() < flags_.max_eager_inlined_bytecode) {
    TRACE_INLINING(TraceInlineEager(shared)
                   << "Small function, skipping max-depth");
    return true;
  }

  // Small-ish functions that have float64 inputs are considered small.
  // TODO(victorgomes): Evaluate why this is not worth for Maglev, it regresses
  // crypto benchmarks.
  if (is_turbolev() && inlining_depth() <= flags_.max_inline_depth &&
      bytecode.length() <
          flags_.max_inlined_bytecode_size_small_with_heapnum_in_out &&
      args.mode() == CallArguments::kDefault) {
    bool has_float_arg = false;
    for (size_t i = 0; i < args.count(); i++) {
      if (IsFloat64OrHeapNumberConstant(args[i])) {
        has_float_arg = true;
        break;
      }
    }
    if (has_float_arg) {
      TRACE_INLINING(TraceInlineEager(shared)
                     << "Small function with heap number inputs");
      return true;
    }
  }

  return false;
}

bool MaglevGraphBuilder::ShouldEagerInlineCall(
    compiler::SharedFunctionInfoRef shared, CallArguments& args) {
  if (!IsFunctionCandidateForEagerInlining(shared, args)) {
    // Functions that aren't small aren't greedily inlined.
    return false;
  }

  if (graph()->total_inlined_bytecode_size_small() >=
      flags_.max_inlined_bytecode_size_small_total) {
    compilation_unit_->info()->set_could_not_inline_all_candidates();
    TRACE_CANNOT_INLINE("maximum inlined bytecode size for small functions");
    return false;
  }

  // TODO(olivf): This is a temporary stopgap to prevent infinite recursion when
  // inlining, because we currently exempt small functions from some of the
  // negative heuristics. We should refactor these heuristics and make sure they
  // make sense in the presence of (mutually) recursive inlining. Please do
  // *not* return true before this check.
  if (inlining_depth() > flags_.max_inline_depth_small) {
    TRACE_CANNOT_INLINE("inlining depth ("
                        << inlining_depth() << ") > max_inline_depth_small ("
                        << flags_.max_inline_depth_small << ")");
    return false;
  }

  return true;
}

MaybeReduceResult MaglevGraphBuilder::TryBuildInlineCall(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kDefault);
  if (!feedback_cell.feedback_vector(broker())) {
    // TODO(verwaest): Soft deopt instead?
    TRACE_CANNOT_INLINE("it has not been compiled/run with feedback yet");
    return {};
  }

  float feedback_frequency = 0.0f;
  if (feedback_source.IsValid()) {
    compiler::ProcessedFeedback const& feedback =
        broker()->GetFeedbackForCall(feedback_source);
    feedback_frequency =
        feedback.IsInsufficient() ? 0.0f : feedback.AsCall().frequency();
  } else if (IsAccessorFunction(shared.kind()) && is_turbolev()) {
    // Accessors don't have feedback since there's no CallIC. This allows
    // inlining them in turbolev.
    feedback_frequency = 1.0f;
  }
  float call_frequency = feedback_frequency * GetCurrentCallFrequency();

  auto [result, arguments] = GetArgumentsAsArrayOfValueNodes(shared, args);
  RETURN_IF_ABORT(result);

  if (!reducer_.CanInlineCall(compilation_unit(), shared, feedback_cell,
                              call_frequency, arguments, {})) {
    return {};
  }

  compiler::BytecodeArrayRef bytecode = shared.GetBytecodeArray(broker());
  if (ShouldEagerInlineCall(shared, args)) {
    graph()->add_inlined_bytecode_size_small(bytecode.length());
    return BuildEagerInlineCall(context, function, new_target, shared,
                                feedback_cell, arguments, call_frequency);
  }

  if (!is_turbolev() && only_inline_small_) {
    return {};
  }

  if (inlining_depth() > flags_.max_inline_depth) {
    TRACE_CANNOT_INLINE("inlining depth (" << inlining_depth()
                                           << ") > max_inline_depth ("
                                           << flags_.max_inline_depth << ")");
    return {};
  }

  if (flags_.max_inline_depth == 1) {
    if (compiler::OptionalJSFunctionRef target_function =
            TryGetConstant<JSFunction>(function)) {
      if (compiler::OptionalCodeRef code = target_function->code(broker())) {
        if (code->GetInlinedBytecodeSize()) {
          return {};
        }
      }
    }
  }

  if (!flags_.is_non_eager_inlining_enabled) {
    if (V8_UNLIKELY(shared.is_eager_inlining_disabled(broker()))) {
      TRACE_CANNOT_INLINE("eager inlining is disabled");
      return {};
    }
    if (graph()->total_inlined_bytecode_size() >=
        flags_.max_inlined_bytecode_size_cumulative) {
      compilation_unit_->info()->set_could_not_inline_all_candidates();
      TRACE_CANNOT_INLINE("maximum inlined bytecode size");
      return {};
    }

    graph()->add_inlined_bytecode_size(bytecode.length());
    return BuildEagerInlineCall(context, function, new_target, shared,
                                feedback_cell, arguments, call_frequency);
  }

  // Creating the CallKnownJSFUnction node will conservatively clear the
  // unstable maps from the KNA. So, we save them before doing this, since this
  // could clear maps that don't need to be cleared.
  KnownNodeAspects::Ptr call_aspects = known_node_aspects().Clone();

  CallKnownJSFunction* generic_call;
  GET_VALUE_OR_ABORT(generic_call, BuildCallKnownJSFunction(
                                       context, function, new_target,
                                       dispatch_handle, shared, arguments));

  // Note: We point to the generic call exception handler instead of
  // jump_targets_ because the former contains a BasicBlockRef that is
  // guaranteed to be updated correctly upon exception block creation.
  // BuildLoopForPeeling might reset the BasicBlockRef in jump_targets_. If this
  // happens, inlined calls within the peeled loop would incorrectly point to
  // the loop's exception handler instead of the original call's.
  CatchBlockDetails catch_details = GetTryCatchBlockForNonEagerInlining(
      generic_call->exception_handler_info());
  catch_details.deopt_frame_distance++;
  float score =
      (call_frequency / bytecode.length()) * (IsInsideLoop() ? 1.5 : 1.0);
  MaglevCallSiteInfo* call_site = zone()->New<MaglevCallSiteInfo>(
      MaglevCallerDetails{arguments,
                          &generic_call->lazy_deopt_info()->top_frame(),
                          std::move(call_aspects), loop_effects_,
                          unobserved_context_slot_stores_, catch_details,
                          GetLoopDepth(), peeled_iteration_count_,
                          /* is_eager_inline */ false,
                          /* is_small_function */ false, call_frequency,
                          current_inlining_tree_debug_info_},
      generic_call, feedback_cell, score, bytecode.length());
  call_site->caller_details.CheckArgumentsAreUnwrapped();
  TRACE_INLINING(TracePush(shared)
                 << "Score: " << std::right << std::setw(6) << std::fixed
                 << std::setprecision(2) << call_site->score << ", Node: n"
                 << graph_->graph_labeller()->NodeId(
                        call_site->generic_call_node));
  reducer_.PushInlineCandidate(call_site);
  return generic_call;
}

ReduceResult MaglevGraphBuilder::BuildEagerInlineCall(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell,
    const base::Vector<ValueNode*> arguments_vector, float call_frequency) {
  // Merge catch block state if needed.
  CatchBlockDetails catch_block_details = GetCurrentTryCatchBlock();
  if (catch_block_details.ref &&
      catch_block_details.exception_handler_was_used) {
    if (MaglevGraphBuilder* handler = catch_block_details.handler_builder) {
      // Merge the current state into the handler state.
      handler->GetCatchBlockFrameState()->MergeThrow(
          graph(), is_tracing(), handler->current_interpreter_frame(),
          *current_interpreter_frame_.known_node_aspects(),
          handler->compilation_unit());
    }
    catch_block_details.deopt_frame_distance++;
  }

  // Create a new compilation unit.
  MaglevCompilationUnit* inner_unit = MaglevCompilationUnit::NewInner(
      zone(), compilation_unit_, shared, feedback_cell, context, function);

  DeoptFrame* deopt_frame =
      GetDeoptFrameForEagerCall(inner_unit, function, arguments_vector);
  MaglevCallerDetails* caller_details = zone()->New<MaglevCallerDetails>(
      arguments_vector, deopt_frame,
      current_interpreter_frame_.TakeKnownNodeAspects(), loop_effects_,
      unobserved_context_slot_stores_, catch_block_details, GetLoopDepth(),
      peeled_iteration_count_,
      /* is_eager_inline */ true, /* is_small_function */ true, call_frequency,
      current_inlining_tree_debug_info_);

  // Create a new graph builder for the inlined function.
  MaglevGraphBuilder inner_graph_builder(local_isolate_, inner_unit, graph_,
                                         caller_details);

  // Set the inner graph builder to build in the current block.
  reducer_.FlushNodesToBlock();
  inner_graph_builder.set_current_block(current_block());

  // Build inline function.
  ReduceResult result = inner_graph_builder.BuildInlineFunction(
      GetCurrentSourcePosition(), context, function, new_target);

  // Propagate back (or reset) builder state.
  unobserved_context_slot_stores_ =
      inner_graph_builder.unobserved_context_slot_stores_;
  latest_checkpointed_frame_ = nullptr;

  if (inner_graph_builder.should_abort_compilation()) {
    should_abort_compilation_ = true;
  }

  // Propagate frame information back to the caller.
  current_interpreter_frame_.set_known_node_aspects(
      inner_graph_builder.current_interpreter_frame_.TakeKnownNodeAspects());

  if (result.IsDoneWithAbort()) {
    DCHECK_NULL(inner_graph_builder.current_block());
    set_current_block(nullptr);
    return ReduceResult::DoneWithAbort();
  }
  if (inner_graph_builder.may_have_changed_maps()) {
    may_have_changed_maps_ = true;
    current_for_in_state.receiver_needs_map_check = true;
  }

  // Resume execution using the final block of the inner builder.
  inner_graph_builder.reducer_.FlushNodesToBlock();
  set_current_block(inner_graph_builder.current_block());

  DCHECK(result.IsDoneWithValue());
  return result;
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayForEach(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  if (args.count() < 1) {
    MAGLEV_FAIL(" to reduce Array.prototype.forEach - not enough arguments");
  }

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce Array.prototype.forEach - receiver map is unknown");
  }

  // Map checks are inserted by TryReduceArrayIteratingBuiltin below, no need
  // to do so here.

  ElementsKind elements_kind;
  if (!CanInlineArrayIteratingBuiltin(broker(), *possible_maps,
                                      &elements_kind)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.forEach - doesn't support fast array "
        "iteration or incompatible maps");
  }

  // TODO(leszeks): May only be needed for holey elements kinds.
  if (!broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.forEach - invalidated no elements "
        "protector");
  }

  ValueNode* callback = args[0];
  if (!callback->is_tagged()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.forEach - callback is untagged value")
  }

  auto get_lazy_deopt_scope =
      [this](compiler::JSFunctionRef target, ValueNode* receiver,
             ValueNode* callback, ValueNode* this_arg, ValueNode* index_int32,
             ValueNode* next_index_int32, ValueNode* original_length) {
        return LazyDeoptFrameScope(
            &reducer_, GetContext(),
            Builtin::kArrayForEachLoopLazyDeoptContinuation, target,
            base::VectorOf<ValueNode*>({receiver, callback, this_arg,
                                        next_index_int32, original_length}));
      };

  auto get_eager_deopt_scope =
      [this](compiler::JSFunctionRef target, ValueNode* receiver,
             ValueNode* callback, ValueNode* this_arg,
             ValueNode* deopt_index_int32, ValueNode* original_length) {
        return EagerDeoptFrameScope(
            &reducer_, GetContext(),
            Builtin::kArrayForEachLoopEagerDeoptContinuation, target,
            base::VectorOf<ValueNode*>({receiver, callback, this_arg,
                                        deopt_index_int32, original_length}));
      };

  MaybeReduceResult builtin_result = TryReduceArrayIteratingBuiltin(
      "Array.prototype.forEach", target, args, get_eager_deopt_scope,
      get_lazy_deopt_scope);
  if (builtin_result.IsFail() || builtin_result.IsDoneWithAbort()) {
    return builtin_result;
  }
  DCHECK(builtin_result.IsDoneWithoutPayload());
  return GetRootConstant(RootIndex::kUndefinedValue);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayMap(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!is_turbolev()) {
    return {};
  }

  if (!broker()->dependencies()->DependOnArraySpeciesProtector()) {
    MAGLEV_FAIL(
        "  to reduce Array.prototype.map - invalidated array species "
        "protector");
  }

  compiler::NativeContextRef native_context = broker()->target_native_context();
  compiler::MapRef holey_smi_map =
      native_context.GetInitialJSArrayMap(broker(), HOLEY_SMI_ELEMENTS);
  compiler::MapRef holey_map =
      native_context.GetInitialJSArrayMap(broker(), HOLEY_ELEMENTS);
  compiler::MapRef holey_double_map =
      native_context.GetInitialJSArrayMap(broker(), HOLEY_DOUBLE_ELEMENTS);

  ValueNode* result_array = nullptr;

  // We don't need to check the "array constructor inlining" protector (probably
  // Turbofan wouldn't need either for the Array.p.map case, but it does
  // anyway). CanInlineArrayIteratingBuiltin allows only fast mode maps, and if
  // at runtime we encounter a dictionary mode map, we will deopt. If the
  // feedback contains dictionary mode maps to start with, we won't even lower
  // Array.prototype.map here, so there's no risk for a deopt loop.

  // We always inline the Array ctor here, even if Turbofan doesn't. Since the
  // top frame cannot be deopted because of the allocation, we don't need a
  // DeoptFrameScope here.

  auto initial_callback = [this, &result_array,
                           holey_smi_map](ValueNode* length_smi) {
    ValueNode* elements;
    GET_VALUE_OR_ABORT(elements,
                       AddNewNode<CreateFastArrayElements>({length_smi}));
    VirtualObject* array;
    GET_VALUE_OR_ABORT(
        array, reducer_.CreateJSArray(
                   holey_smi_map, holey_smi_map.instance_size(), length_smi));
    array->set(offsetof(JSObject, elements_), elements);
    GET_VALUE_OR_ABORT(result_array, reducer_.BuildInlinedAllocation(array));
    return ReduceResult::Done();
  };

  auto process_element_callback = [this, &holey_map, &holey_double_map,
                                   &result_array](ValueNode* index_int32,
                                                  ValueNode* element) {
    return AddNewNode<TransitionAndStoreArrayElement>(
        {result_array, index_int32, element}, holey_map, holey_double_map);
  };

  auto get_lazy_deopt_scope = [this, &result_array](
                                  compiler::JSFunctionRef target,
                                  ValueNode* receiver, ValueNode* callback,
                                  ValueNode* this_arg, ValueNode* index_int32,
                                  ValueNode* next_index_int32,
                                  ValueNode* original_length) {
    DCHECK_NOT_NULL(result_array);
    return LazyDeoptFrameScope(
        &reducer_, GetContext(), Builtin::kArrayMapLoopLazyDeoptContinuation,
        target,
        base::VectorOf<ValueNode*>({receiver, callback, this_arg, result_array,
                                    index_int32, original_length}));
  };

  auto get_eager_deopt_scope = [this, &result_array](
                                   compiler::JSFunctionRef target,
                                   ValueNode* receiver, ValueNode* callback,
                                   ValueNode* this_arg,
                                   ValueNode* deopt_index_int32,
                                   ValueNode* original_length) {
    DCHECK_NOT_NULL(result_array);
    return EagerDeoptFrameScope(
        &reducer_, GetContext(), Builtin::kArrayMapLoopEagerDeoptContinuation,
        target,
        base::VectorOf<ValueNode*>({receiver, callback, this_arg, result_array,
                                    deopt_index_int32, original_length}));
  };

  MaybeReduceResult builtin_result = TryReduceArrayIteratingBuiltin(
      "Array.prototype.map", target, args, get_eager_deopt_scope,
      get_lazy_deopt_scope, initial_callback, process_element_callback);
  if (builtin_result.IsFail() || builtin_result.IsDoneWithAbort()) {
    return builtin_result;
  }
  DCHECK(builtin_result.IsDoneWithoutPayload());

  // If the result was not fail or abort, the initial callback has successfully
  // created the array which we can return now.
  DCHECK(result_array);
  return result_array;
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayIteratingBuiltin(
    const char* name, compiler::JSFunctionRef target, CallArguments& args,
    GetEagerDeoptScopeCallback get_eager_deopt_scope,
    GetLazyDeoptScopeCallback get_lazy_deopt_scope,
    const std::optional<InitialCallback>& initial_callback,
    const std::optional<ProcessElementCallback>& process_element_callback) {
  DCHECK_EQ(initial_callback.has_value(), process_element_callback.has_value());

  if (!CanSpeculateCall()) return {};
  // Eager deopt continuations cannot be nested, so do not inline array
  // iterating builtins when an EagerDeoptFrameScope is already active.
  if (reducer_.current_eager_deopt_scope() != nullptr) return {};

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  if (args.count() < 1) {
    MAGLEV_FAIL(" to reduce " << name << " - not enough arguments");
  }

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce " << name << " - receiver map is unknown");
  }

  ElementsKind elements_kind;
  if (!CanInlineArrayIteratingBuiltin(broker(), *possible_maps,
                                      &elements_kind)) {
    MAGLEV_FAIL(" to reduce "
                << name
                << " - doesn't support fast array iteration or incompatible"
                << " maps");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  // TODO(leszeks): May only be needed for holey elements kinds.
  if (!broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(" to reduce " << name
                              << " - invalidated no elements protector");
  }

  ValueNode* callback = args[0];
  if (!callback->is_tagged()) {
    MAGLEV_FAIL(" to reduce " << name << " - callback is untagged value");
  }

  ValueNode* this_arg =
      args.count() > 1 ? args[1] : GetRootConstant(RootIndex::kUndefinedValue);

  ValueNode* original_length;
  GET_VALUE_OR_ABORT(original_length, BuildLoadJSArrayLength(receiver));

  if (initial_callback) {
    RETURN_IF_ABORT((*initial_callback)(original_length));
  }

  // Elide the callable check if the node is known callable.
  bool is_callable;
  CHECK_TYPE_OR_ABORT(is_callable,
                      reducer_.CheckType(callback, NodeType::kCallable));
  if (!is_callable) {
    // ThrowIfNotCallable is wrapped in a lazy_deopt_scope to make sure the
    // exception has the right call stack.
    const auto& lazy_deopt_frame_scope = get_lazy_deopt_scope(
        target, receiver, callback, this_arg, GetSmiConstant(0),
        GetSmiConstant(0), original_length);
    AddNewNodeNoInputConversion<ThrowIfNotCallable>({callback});
    RETURN_IF_ABORT(reducer_.RecordType(callback, NodeType::kCallable));
  }

  ValueNode* original_length_int32;
  GET_VALUE_OR_ABORT(original_length_int32, GetInt32(original_length));

  // Remember the receiver map set before entering the loop the call.
  bool receiver_maps_were_unstable = false;
  auto node_info = known_node_aspects().TryGetInfoFor(receiver);
  if (node_info) {
    receiver_maps_were_unstable = node_info->any_map_is_unstable();
  }
  PossibleMaps receiver_maps_before_loop(*possible_maps);

  // Create a sub graph builder with two variables (index and length).
  MaglevSubGraphBuilder sub_builder(this, 2);
  MaglevSubGraphBuilder::Variable var_index(0);
  MaglevSubGraphBuilder::Variable var_length(1);

  // ```
  // index = 0
  // bind loop_header
  // ```
  sub_builder.set(var_index, GetSmiConstant(0));
  sub_builder.set(var_length, original_length);
  RETURN_IF_ABORT(sub_builder.BuildLoop(
      {&var_index, &var_length},
      [&](MaglevSubGraphBuilder::Label* loop_end) -> ReduceResult {
        // Reset known state that is cleared by BeginLoop, but is known to be
        // true on the first iteration, and will be re-checked at the end of the
        // loop.

        // Reload node_info which may have changed in BeginLoop, and reset the
        // known receiver maps if necessary.
        if (receiver_maps_were_unstable) {
          NodeInfo* mutable_info =
              known_node_aspects().TryGetMutableInfoFor(receiver);
          DCHECK_NOT_NULL(mutable_info);
          if (!mutable_info->SetPossibleMaps(
                  receiver_maps_before_loop, receiver_maps_were_unstable,
                  // Node type is monotonic, no need to reset it.
                  NodeType::kUnknown, broker(), known_node_aspects())) {
            return reducer_.EmitUnconditionalDeopt(
                DeoptimizeReason::kWrongValue);
          }
          known_node_aspects().MarkSideEffectsRequireInvalidation();
        } else if (node_info != nullptr) {
          node_info = known_node_aspects().TryGetInfoFor(receiver);
          DCHECK_NOT_NULL(node_info);
          DCHECK_EQ(node_info->possible_maps().size(),
                    receiver_maps_before_loop.size());
        }
        // Reset the cached loaded array length to the length var.
        reducer_.RecordKnownProperty(
            receiver, broker()->length_string(), sub_builder.get(var_length),
            PropertyConstness::kMutable, compiler::AccessMode::kLoad);

        // ```
        // if (index_int32 < length_int32)
        //   fallthrough
        // else
        //   goto end
        // ```
        Phi* index_tagged = sub_builder.get(var_index)->Cast<Phi>();
        RETURN_IF_ABORT(reducer_.RecordType(index_tagged, NodeType::kSmi));
        ValueNode* index_int32;
        GET_VALUE_OR_ABORT(index_int32, GetInt32(index_tagged));

        RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
            loop_end, {index_int32, original_length_int32},
            Operation::kLessThan));

        // ```
        // next_index = index + 1
        // ```
        ValueNode* next_index_int32 = nullptr;
        {
          // Eager deopt scope for index increment overflow.
          // TODO(pthier): In practice this increment can never overflow, as the
          // max possible array length is less than int32 max value. Add a new
          // Int32Increment that asserts no overflow instead of deopting.
          EagerDeoptFrameScope eager_deopt_scope =
              get_eager_deopt_scope(target, receiver, callback, this_arg,
                                    index_int32, original_length);
          GET_VALUE_OR_ABORT(
              next_index_int32,
              AddNewNode<Int32IncrementWithOverflow>({index_int32}));
          RETURN_IF_ABORT(
              reducer_.RecordType(next_index_int32, NodeType::kSmi));
        }
        // TODO(leszeks): Assert Smi.

        // ```
        // element = array.elements[index]
        // ```
        ValueNode* elements;
        GET_VALUE_OR_ABORT(elements,
                           BuildLoadElements(receiver, elements_kind));
        ValueNode* element;
        if (elements_kind == PACKED_DOUBLE_ELEMENTS) {
          GET_VALUE_OR_ABORT(
              element, BuildLoadFixedDoubleArrayElement(elements, index_int32));
        } else if (elements_kind == HOLEY_DOUBLE_ELEMENTS) {
          GET_VALUE_OR_ABORT(element, BuildLoadHoleyFixedDoubleArrayElement(
                                          elements, index_int32, true));
        } else {
          GET_VALUE_OR_ABORT(element,
                             BuildLoadFixedArrayElement(elements, index_int32));
        }

        std::optional<MaglevSubGraphBuilder::Label> skip_call;
        if (IsHoleyElementsKind(elements_kind)) {
          // ```
          // if (element is hole) goto skip_call
          // ```
          skip_call.emplace(
              &sub_builder, 2,
              std::initializer_list<MaglevSubGraphBuilder::Variable*>{
                  &var_length});
          if (elements_kind == HOLEY_DOUBLE_ELEMENTS) {
            RETURN_IF_ABORT(sub_builder.GotoIfTrue<BranchIfFloat64IsHole>(
                &*skip_call, {element}));
          } else {
            RETURN_IF_ABORT(sub_builder.GotoIfTrue<BranchIfRootConstant>(
                &*skip_call, {element}, RootIndex::kTheHoleValue));
          }
        }

        auto emit_call_and_rechecks = [&]() -> ReduceResult {
          // ```
          // callback(this_arg, element, array)
          // ```
          ValueNode* value;
          {
            const EagerDeoptFrameScope& eager_deopt_scope =
                get_eager_deopt_scope(target, receiver, callback, this_arg,
                                      index_int32, original_length);
            const LazyDeoptFrameScope& lazy_deopt_scope = get_lazy_deopt_scope(
                target, receiver, callback, this_arg, index_int32,
                next_index_int32, original_length);
            CallArguments call_args =
                args.count() < 2
                    ? CallArguments(ConvertReceiverMode::kNullOrUndefined,
                                    {element, index_tagged, receiver})
                    : CallArguments(
                          ConvertReceiverMode::kAny,
                          {this_arg, element, index_tagged, receiver});

            SaveCallSpeculationScope saved(this);
            GET_VALUE_OR_ABORT(value,
                               ReduceCall(callback, call_args, saved.value()));
          }

          if (process_element_callback) {
            RETURN_IF_ABORT((*process_element_callback)(index_int32, value));
          }

          // If any of the receiver's maps were unstable maps, we have to
          // re-check the maps on each iteration, in case the callback changed
          // them. That said, we know that the maps are valid on the first
          // iteration, so we can rotate the check to _after_ the callback,
          // and then elide it if the receiver maps are still known to be
          // valid (i.e. the known maps after the call are contained inside
          // the known maps before the call).
          bool recheck_maps_after_call = receiver_maps_were_unstable;
          if (recheck_maps_after_call) {
            // No need to recheck maps if there are known maps...
            MapInference inference_after_call(this, receiver);
            // ... for which no side effect has occurred after recording
            // them...
            if (inference_after_call.all_maps_are_fresh()) {
              if (auto receiver_maps_after_call =
                      inference_after_call.TryGetPossibleMaps()) {
                // ... and those known maps are equal to, or a subset of, the
                // maps before the call.
                recheck_maps_after_call = !receiver_maps_before_loop.contains(
                    *receiver_maps_after_call);
              }
            }
          }

          // Make sure to finish the loop if we eager deopt in the map check
          // or index check.
          const EagerDeoptFrameScope& eager_deopt_scope =
              get_eager_deopt_scope(target, receiver, callback, this_arg,
                                    next_index_int32, original_length);

          if (recheck_maps_after_call) {
            // Build the CheckMap manually, since we're doing it with already
            // known maps rather than feedback, and we don't need to update
            // known node aspects or types since we're at the end of the loop
            // anyway.
            bool emit_check_with_migration = std::any_of(
                receiver_maps_before_loop.begin(),
                receiver_maps_before_loop.end(),
                [](compiler::MapRef map) { return map.is_migration_target(); });
            if (emit_check_with_migration) {
              RETURN_IF_ABORT(AddNewNode<CheckMapsWithMigration>(
                  {receiver}, receiver_maps_before_loop,
                  CheckType::kOmitHeapObjectCheck));
            } else {
              RETURN_IF_ABORT(
                  AddNewNode<CheckMaps>({receiver}, receiver_maps_before_loop,
                                        CheckType::kOmitHeapObjectCheck));
            }
          }

          // Check if the index is still in bounds, in case the callback
          // changed the length.
          ValueNode* current_length;
          GET_VALUE_OR_ABORT(current_length, BuildLoadJSArrayLength(receiver));
          sub_builder.set(var_length, current_length);

          // Reference compare the loaded length against the original length.
          // If this is the same value node, then we didn't have any side
          // effects and didn't clear the cached length.
          if (current_length != original_length) {
            RETURN_IF_ABORT(TryBuildCheckInt32Condition(
                original_length_int32, current_length,
                AssertCondition::kUnsignedLessThanEqual,
                DeoptimizeReason::kArrayLengthChanged));
          }
          return ReduceResult::Done();
        };

        if (skip_call.has_value()) {
          ReduceResult call_result = emit_call_and_rechecks();
          USE(call_result);
          sub_builder.GotoOrTrim(&*skip_call);
          RETURN_IF_ABORT(sub_builder.TrimPredecessorsAndBind(&*skip_call));
        } else {
          RETURN_IF_ABORT(emit_call_and_rechecks());
        }

        // ```
        // index = next_index
        // jump loop_header
        // ```
        sub_builder.set(var_index, next_index_int32);
        return ReduceResult::Done();
      }));
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceGeneratorPrototypeNext(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  // Don't inline Generator.prototype.next across native contexts.
  if (target.native_context(broker()) != broker()->target_native_context()) {
    return {};
  }

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  bool can_use_static_maps = false;
  if (possible_maps && !possible_maps->is_empty()) {
    can_use_static_maps = true;
    for (compiler::MapRef map : *possible_maps) {
      if (map.instance_type() != JS_GENERATOR_OBJECT_TYPE) {
        can_use_static_maps = false;
        break;
      }
      compiler::OptionalObjectRef ctor = map.GetConstructor(broker());
      if (!ctor.has_value() || !ctor->IsJSFunction() ||
          !ctor->AsJSFunction().native_context(broker()).equals(
              target.native_context(broker()))) {
        return {};
      }
    }
  }

  if (can_use_static_maps) {
    RETURN_IF_ABORT(inference.InsertMapChecks(zone()));
  } else {
    RETURN_IF_ABORT(BuildCheckInstanceType(
        receiver, NodeType::kJSGeneratorObject, JS_GENERATOR_OBJECT_TYPE,
        JS_GENERATOR_OBJECT_TYPE));

    ValueNode* context;
    GET_VALUE_OR_ABORT(
        context,
        BuildLoadTaggedField(receiver, offsetof(JSGeneratorObject, context_)));
    ValueNode* context_map;
    GET_VALUE_OR_ABORT(context_map, BuildLoadMap(context));
    ValueNode* native_context;
    GET_VALUE_OR_ABORT(
        native_context,
        BuildLoadTaggedField(
            context_map,
            offsetof(Map, constructor_or_back_pointer_or_native_context_)));
    RETURN_IF_ABORT(BuildCheckValueByReference(native_context,
                                               target.native_context(broker()),
                                               DeoptimizeReason::kWrongValue));
  }

  ValueNode* continuation;
  GET_VALUE_OR_ABORT(continuation,
                     BuildLoadTaggedField(
                         receiver, offsetof(JSGeneratorObject, continuation_)));

  MaglevSubGraphBuilder subgraph(this, 1);
  MaglevSubGraphBuilder::Variable ret_value(0);

  ValueNode* closed_constant =
      GetSmiConstant(JSGeneratorObject::kGeneratorClosed);
  ValueNode* executing_constant =
      GetSmiConstant(JSGeneratorObject::kGeneratorExecuting);
  ValueNode* next_constant = GetSmiConstant(JSGeneratorObject::kNext);
  ValueNode* try_skip_alloc_constant =
      GetSmiConstant(JSGeneratorObject::kNextTrySkipAlloc);
  ValueNode* alloc_skipped_constant =
      GetSmiConstant(JSGeneratorObject::kNextAllocSkipped);

  ValueNode* undefined_constant = GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* false_constant = GetBooleanConstant(false);
  ValueNode* true_constant = GetBooleanConstant(true);
  // Used inside CreateJSIteratorResult.
  ValueNode* empty_fixed_array_constant =
      GetRootConstant(RootIndex::kEmptyFixedArray);

  // If any of the constants have an empty type, we're in dead code, and the
  // write barrier elision logic inside StoreTaggedFieldNoWriteBarrier will be
  // confused. Bail out now. Ideally, this would be done inside
  // BuildStoreTaggedFieldNoWriteBarrier, but in the code below we want to
  // assert there won't be deopts after we've called into user code, and we have
  // no way to distinguish an abort (reducer_.BuildAbort()) from a deopt.
  ABORT_IF_EMPTY_TYPE(closed_constant);
  ABORT_IF_EMPTY_TYPE(executing_constant);
  ABORT_IF_EMPTY_TYPE(next_constant);
  ABORT_IF_EMPTY_TYPE(try_skip_alloc_constant);
  ABORT_IF_EMPTY_TYPE(alloc_skipped_constant);
  ABORT_IF_EMPTY_TYPE(undefined_constant);
  ABORT_IF_EMPTY_TYPE(false_constant);
  ABORT_IF_EMPTY_TYPE(true_constant);
  ABORT_IF_EMPTY_TYPE(empty_fixed_array_constant);

  // The fast path below asks the generator to hand back the bare yielded value
  // rather than allocate a result object, and rebuilds the object here as a
  // VirtualObject that escape analysis can then elide. A current try-catch
  // block, either in this function or in a caller we were inlined into,
  // defeats that as would pay for the protocol and allocate anyway.
  const bool can_skip_allocation = GetCurrentTryCatchBlock().ref == nullptr;

  RETURN_IF_ABORT(subgraph.WithFallback(
      {&ret_value},
      [&](MaglevSubGraphBuilder::Label* generator_already_closed)
          -> ReduceResult {
        RETURN_IF_ABORT(subgraph.GotoIfTrue<BranchIfReferenceEqual>(
            generator_already_closed, {continuation, closed_constant}));

        // Generator was not closed.
        ValueNode* continuation_int32;
        GET_VALUE_OR_ABORT(continuation_int32, BuildSmiUntag(continuation));

        // Deopt if we're calling into the generator recursively.
        RETURN_IF_ABORT(TryBuildCheckInt32Condition(
            continuation_int32,
            GetInt32Constant(JSGeneratorObject::kGeneratorExecuting),
            AssertCondition::kNotEqual, DeoptimizeReason::kWrongValue));

        CHECK_NO_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
            receiver,
            can_skip_allocation ? try_skip_alloc_constant : next_constant,
            offsetof(JSGeneratorObject, resume_mode_),
            StoreTaggedMode::kDefault));

        ValueNode* result;
        {
          LazyDeoptFrameScope lazy_deopt_scope(
              &reducer_, GetContext(),
              Builtin::kGeneratorPrototypeNextLazyDeoptContinuation, target,
              base::VectorOf<ValueNode*>(
                  {receiver, GetRootConstant(RootIndex::kTheHoleValue)}));
          // Generators can accept an optional value when resumed (e.g.
          // g.next("val")). This value becomes the result of the `yield`
          // expression inside the generator.
          ValueNode* value = GetValueOrUndefined(args[0]);
          GET_VALUE_OR_ABORT(result,
                             BuildCallBuiltinWithTaggedInputs<
                                 Builtin::kResumeGeneratorTrampoline_WithCatch>(
                                 {value, receiver}));
        }

        ValueNode* result_continuation;
        GET_VALUE(result_continuation,
                  BuildLoadTaggedField(
                      receiver, offsetof(JSGeneratorObject, continuation_)));

        return subgraph.WithFallback(
            {&ret_value},
            [&](MaglevSubGraphBuilder::Label* generator_finished)
                -> ReduceResult {
              CHECK_NO_ABORT(subgraph.GotoIfTrue<BranchIfReferenceEqual>(
                  generator_finished,
                  {result_continuation, executing_constant}));

              if (can_skip_allocation) {
                return subgraph.WithFallback(
                    {&ret_value},
                    [&](MaglevSubGraphBuilder::Label* allocation_not_skipped)
                        -> ReduceResult {
                      // Check whether skipping allocating the result object was
                      // successful.
                      ValueNode* generator_mode;
                      GET_VALUE(generator_mode,
                                BuildLoadTaggedField(
                                    receiver,
                                    offsetof(JSGeneratorObject, resume_mode_)));
                      CHECK_NO_ABORT(
                          subgraph.GotoIfFalse<BranchIfReferenceEqual>(
                              allocation_not_skipped,
                              {generator_mode, alloc_skipped_constant}));

                      // Was able to avoid allocating the result object.
                      compiler::MapRef map =
                          broker()->target_native_context().iterator_result_map(
                              broker());
                      VirtualObject* iter_result =
                          reducer_.CreateJSIteratorResult(map, result,
                                                          false_constant);
                      ValueNode* alloc_result;
                      GET_VALUE(alloc_result,
                                reducer_.BuildInlinedAllocation(iter_result));
                      subgraph.set(ret_value, alloc_result);
                      return ReduceResult::Done();
                    },
                    [&]() -> ReduceResult {
                      subgraph.set(ret_value, result);
                      return ReduceResult::Done();
                    });
              }
              // The builtin allocated the result object for us.
              subgraph.set(ret_value, result);
              return ReduceResult::Done();
            },
            [&]() -> ReduceResult {
              // Continuation being the executing_constant means the generator
              // has finished.
              CHECK_NO_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
                  receiver, closed_constant,
                  offsetof(JSGeneratorObject, continuation_),
                  StoreTaggedMode::kDefault));

              // When the generator finishes, `result` holds the actual value
              // returned by the generator function. We use it to construct the
              // final {value: result, done: true} IteratorResult object.
              compiler::MapRef map =
                  broker()->target_native_context().iterator_result_map(
                      broker());
              VirtualObject* iter_result =
                  reducer_.CreateJSIteratorResult(map, result, true_constant);
              ValueNode* alloc_result;
              GET_VALUE(alloc_result,
                        reducer_.BuildInlinedAllocation(iter_result));
              subgraph.set(ret_value, alloc_result);
              return ReduceResult::Done();
            });
      },
      [&]() -> ReduceResult {
        compiler::MapRef map =
            broker()->target_native_context().iterator_result_map(broker());
        VirtualObject* iter_result = reducer_.CreateJSIteratorResult(
            map, undefined_constant, true_constant);
        ValueNode* alloc_result;
        GET_VALUE(alloc_result, reducer_.BuildInlinedAllocation(iter_result));
        subgraph.set(ret_value, alloc_result);
        return ReduceResult::Done();
      }));
  return subgraph.get(ret_value);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayIteratorPrototypeNext(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  if (!receiver->Is<Allocation>()) return {};
  VirtualObject* iterator = receiver->Cast<Allocation>()->object();
  if (iterator->object_layout() !=
      &VirtualJSArrayIteratorShape::kObjectLayout) {
    MAGLEV_FAIL("iterator is not a JS array iterator object");
  }

  ValueNode* iterated_object =
      iterator->get(offsetof(JSArrayIterator, iterated_object_));

  MapInference map_inference(this, iterated_object);
  auto possible_maps = map_inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL("iterated object is unknown");
  }
  DCHECK(!possible_maps->is_empty());

  SmallZoneVector<compiler::MapRef, DEFAULT_MAX_POLYMORPHIC_MAP_COUNT>
      double_maps(zone());
  SmallZoneVector<compiler::MapRef, DEFAULT_MAX_POLYMORPHIC_MAP_COUNT>
      tagged_maps(zone());
  for (compiler::MapRef map : *possible_maps) {
    if (!map.supports_fast_array_iteration(broker())) {
      return {};
    }
    if (IsTypedArrayElementsKind(map.elements_kind())) {
      return {};
    }
    if (IsDoubleElementsKind(map.elements_kind())) {
      double_maps.push_back(map);
    } else {
      tagged_maps.push_back(map);
    }
  }

  std::optional<ElementsKind> double_kind;
  if (!double_maps.empty()) {
    double_kind = double_maps[0].elements_kind();
    for (compiler::MapRef map : double_maps) {
      bool union_ok =
          UnionElementsKindUptoSize(&*double_kind, map.elements_kind());
      DCHECK(union_ok);
      USE(union_ok);
    }
  }

  std::optional<ElementsKind> tagged_kind;
  if (!tagged_maps.empty()) {
    tagged_kind = tagged_maps[0].elements_kind();
    for (compiler::MapRef map : tagged_maps) {
      bool union_ok =
          UnionElementsKindUptoSize(&*tagged_kind, map.elements_kind());
      DCHECK(union_ok);
      USE(union_ok);
    }
  }

  if (double_kind.has_value() && IsHoleyElementsKind(*double_kind) &&
      !broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL("no elements protector");
  }
  if (tagged_kind.has_value() && IsHoleyElementsKind(*tagged_kind) &&
      !broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL("no elements protector");
  }

  RETURN_IF_ABORT(map_inference.InsertMapChecks(zone()));

  // Load the [[NextIndex]] from the {iterator}.
  // We can assume index and length fit in Uint32.
  ValueNode* index;
  GET_VALUE_OR_ABORT(
      index,
      BuildLoadTaggedField(receiver, offsetof(JSArrayIterator, next_index_),
                           NodeType::kNumber));
  ValueNode* uint32_index;
  GET_VALUE_OR_ABORT(uint32_index, GetUint32ElementIndex(index));
  ValueNode* length;
  // The array length is a smim since we only handle fast elements kinds
  // (non-fast elements kinds are filtered out above).
  GET_VALUE_OR_ABORT(length,
                     BuildLoadJSArrayLength(iterated_object, NodeType::kSmi));
  ValueNode* uint32_length;
  GET_VALUE_OR_ABORT(uint32_length, GetUint32ElementIndex(length));

  // Check next index is below length
  Subgraph<MaglevGraphBuilder> subgraph(&reducer_, 2);
  Subgraph<MaglevGraphBuilder>::Variable is_done(0);
  Subgraph<MaglevGraphBuilder>::Variable ret_value(1);
  RETURN_IF_ABORT(subgraph.Branch(
      {&is_done, &ret_value},
      [&](BranchBuilder& builder) {
        return BuildBranchIfUint32Compare(builder, Operation::kLessThan,
                                          uint32_index, uint32_length);
      },
      [&] {
        ValueNode* int32_index;
        GET_VALUE_OR_ABORT(int32_index, GetInt32(uint32_index));
        subgraph.set(is_done, GetBooleanConstant(false));
        DCHECK(
            iterator->get(offsetof(JSArrayIterator, kind_))->Is<SmiConstant>());
        IterationKind iteration_kind = static_cast<IterationKind>(
            iterator->get(offsetof(JSArrayIterator, kind_))
                ->Cast<SmiConstant>()
                ->value()
                .value());
        if (iteration_kind == IterationKind::kKeys) {
          subgraph.set(ret_value, index);
        } else {
          if (double_maps.empty() || tagged_maps.empty()) {
            ValueNode* value;
            GET_VALUE_OR_ABORT(
                value, BuildElementLoadOnJSArrayOrJSObject(
                           iterated_object, int32_index,
                           base::VectorOf(double_maps.empty() ? tagged_maps
                                                              : double_maps),
                           double_maps.empty() ? *tagged_kind : *double_kind,
                           KeyedAccessLoadMode::kHandleOOBAndHoles));
            subgraph.set(ret_value, value);
          } else {
            RETURN_IF_ABORT(subgraph.WithFallback(
                {&ret_value},
                [&](MaglevSubGraphBuilder::Label* double_branch)
                    -> ReduceResult {
                  ValueNode* iterated_object_map;
                  GET_VALUE_OR_ABORT(iterated_object_map,
                                     BuildLoadMap(iterated_object));
                  for (compiler::MapRef map : double_maps) {
                    RETURN_IF_ABORT(subgraph.GotoIfTrue<BranchIfReferenceEqual>(
                        double_branch,
                        {iterated_object_map, GetConstant(map)}));
                  }

                  // Tagged path (fallthrough)
                  ValueNode* tagged_value;
                  GET_VALUE_OR_ABORT(
                      tagged_value,
                      BuildElementLoadOnJSArrayOrJSObject(
                          iterated_object, int32_index,
                          base::VectorOf(tagged_maps), *tagged_kind,
                          KeyedAccessLoadMode::kHandleOOBAndHoles));
                  subgraph.set(ret_value, tagged_value);
                  return ReduceResult::Done();
                },
                [&]() -> ReduceResult {
                  // Double path
                  ValueNode* double_value;
                  GET_VALUE_OR_ABORT(
                      double_value,
                      BuildElementLoadOnJSArrayOrJSObject(
                          iterated_object, int32_index,
                          base::VectorOf(double_maps), *double_kind,
                          KeyedAccessLoadMode::kHandleOOBAndHoles));
                  subgraph.set(ret_value, double_value);
                  return ReduceResult::Done();
                },
                static_cast<int>(double_maps.size())));
          }
          if (iteration_kind == IterationKind::kEntries) {
            ValueNode* key_value_array;
            ValueNode* loaded_value = subgraph.get(ret_value);
            GET_VALUE_OR_ABORT(key_value_array, BuildAndAllocateKeyValueArray(
                                                    index, loaded_value));
            subgraph.set(ret_value, key_value_array);
          }
        }
        // Add 1 to index
        ValueNode* next_index;
        GET_VALUE_OR_ABORT(next_index, AddNewNode<Int32AddWithOverflow>(
                                           {int32_index, GetInt32Constant(1)}));
        RETURN_IF_ABORT(reducer_.RecordType(next_index, NodeType::kSmi));
        // Update [[NextIndex]]
        return BuildStoreTaggedFieldNoWriteBarrier(
            receiver, next_index, offsetof(JSArrayIterator, next_index_),
            StoreTaggedMode::kDefault);
      },
      [&] {
        // Index is greater or equal than length.
        subgraph.set(is_done, GetBooleanConstant(true));
        subgraph.set(ret_value, GetRootConstant(RootIndex::kUndefinedValue));
        // Mark the {iterator} as exhausted by setting the [[NextIndex]] to a
        // value that will never pass the length check again (aka the maximum
        // value possible for the specific iterated object). Note that this is
        // different from what the specification says, which is changing the
        // [[IteratedObject]] field to undefined, but that makes it difficult
        // to eliminate the map checks and "length" accesses in for..of loops.

        // If we want to add support for resizable typed arrays, we'll need to
        // use a different max value.
        return BuildStoreTaggedField(
            receiver, GetRootConstant(RootIndex::kMaxUInt32),
            offsetof(JSArrayIterator, next_index_), StoreTaggedMode::kDefault);
      }));

  // Allocate result object and return.
  compiler::MapRef map =
      broker()->target_native_context().iterator_result_map(broker());
  VirtualObject* iter_result = reducer_.CreateJSIteratorResult(
      map, subgraph.get(ret_value), subgraph.get(is_done));
  return reducer_.BuildInlinedAllocation(iter_result);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayPrototypeSlice(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  ValueNode* start = GetValueOrUndefined(args[0]);
  ValueNode* end = GetValueOrUndefined(args[1]);

  if (auto start_value = TryGetInt32Constant(start)) {
    if (*start_value != 0) return {};
  } else if (!start->IsUndefinedValue()) {
    return {};
  }

  if (!end->IsUndefinedValue()) {
    return {};
  }

  CHECK_TYPE_OR_BAIL(CheckType(receiver, NodeType::kJSReceiver));

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    return {};
  }
  bool can_be_holey = false;
  for (compiler::MapRef map : *possible_maps) {
    if (!map.supports_fast_array_iteration(broker())) {
      return {};
    }

    if (IsHoleyElementsKind(map.elements_kind())) {
      can_be_holey = true;
    }
  }

  if (!broker()->dependencies()->DependOnArraySpeciesProtector()) {
    return {};
  }

  if (can_be_holey &&
      !broker()->dependencies()->DependOnNoElementsProtector()) {
    return {};
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  // TODO(maglev): We can do even better here, either adding a CloneArray
  // simplified operator, whose output type indicates that it's an Array,
  // saving subsequent checks, or yet better, by introducing new operators
  // CopySmiOrObjectElements / CopyDoubleElements and inlining the JSArray
  // allocation in here. That way we'd even get escape analysis and scalar
  // replacement to help in some cases.
  return BuildCallBuiltin<Builtin::kCloneFastJSArray>({receiver});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceStringPrototypeStartsWith(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  ValueNode* search_element =
      args[0] ? args[0] : GetRootConstant(RootIndex::kundefined_string);

  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  if (!NodeTypeIs(GetType(search_element), NodeType::kString)) return {};

  ValueNode* start_arg = GetValueOrUndefined(args[1]);
  ValueNode* start =
      start_arg->IsUndefinedValue() ? GetInt32Constant(0) : start_arg;

  RETURN_IF_ABORT(BuildCheckString(receiver));
  RETURN_IF_ABORT(BuildCheckSmi(start));

  ValueNode* receiver_length;
  GET_VALUE_OR_ABORT(receiver_length, BuildLoadStringLength(receiver));

  // min(max(start, 0), receiver_length)
  ValueNode* max_value;
  GET_VALUE_OR_ABORT(max_value, BuildInt32Max(start, GetInt32Constant(0)));
  ValueNode* clamped_start;
  GET_VALUE_OR_ABORT(clamped_start, BuildInt32Min(max_value, receiver_length));

  ValueNode* search_length;
  GET_VALUE_OR_ABORT(search_length, BuildLoadStringLength(search_element));

  // TODO(all): Introduce a ForInt32 helper.
  MaglevSubGraphBuilder sub_graph(this, 2);
  MaglevSubGraphBuilder::Variable ret_val(0);
  MaglevSubGraphBuilder::Variable var_i(1);

  RETURN_IF_ABORT(sub_graph.WithFallback(
      {&ret_val},
      [&](MaglevSubGraphBuilder::Label* return_false) -> ReduceResult {
        // receiver_length - clamped_start < search_length
        ValueNode* remaining;
        GET_VALUE_OR_ABORT(remaining, AddNewNode<Int32Subtract>(
                                          {receiver_length, clamped_start}));
        RETURN_IF_ABORT(sub_graph.GotoIfTrue<BranchIfInt32Compare>(
            return_false, {remaining, search_length}, Operation::kLessThan));

        // i = 0
        sub_graph.set(var_i, GetInt32Constant(0));
        RETURN_IF_ABORT(sub_graph.BuildLoop(
            {&var_i},
            [&](MaglevSubGraphBuilder::Label* return_true) -> ReduceResult {
              ValueNode* index_int32 = sub_graph.get(var_i);

              // if (i < search_length) continue; else exit loop
              RETURN_IF_ABORT(sub_graph.GotoIfFalse<BranchIfInt32Compare>(
                  return_true, {index_int32, search_length},
                  Operation::kLessThan));

              // pos = clamped_start + i
              ValueNode* pos;
              GET_VALUE_OR_ABORT(
                  pos, AddNewNode<Int32Add>({clamped_start, index_int32}));

              // TODO(dmercadier): without static knowledge about maps shapes
              // (which we probably don't have), BuildGetCharCodeAt generates
              // fairly expensive code since it needs to handle all string
              // shapes. It would be more efficient to have a pre-processing
              // before the loop that computes a single linear buffer for each
              // string (+ maybe an index, for SlicedString in particular),
              // that's then accessed directly in the loop (cf
              // StringPrepareForGetCodeUnit in Turboshaft). Here in particular,
              // the loop doesn't contain anything that can trigger a GC, so
              // this should be safe.
              ValueNode* lhs_ch;
              GET_VALUE_OR_ABORT(lhs_ch, BuildGetCharCodeAt(receiver, pos));
              ValueNode* rhs_ch;
              GET_VALUE_OR_ABORT(
                  rhs_ch, BuildGetCharCodeAt(search_element, index_int32));
              ValueNode* is_equal;
              GET_VALUE_OR_ABORT(is_equal, BuildTaggedEqual(lhs_ch, rhs_ch));

              // If chars are not equal, return false.
              RETURN_IF_ABORT(sub_graph.GotoIfFalse<BranchIfRootConstant>(
                  return_false, {is_equal}, RootIndex::kTrueValue));

              // i++; goto loop_header
              ValueNode* next_index_int32;
              GET_VALUE_OR_ABORT(next_index_int32,
                                 AddNewNode<Int32Add>({sub_graph.get(var_i),
                                                       GetInt32Constant(1)}));
              sub_graph.set(var_i, next_index_int32);
              return ReduceResult::Done();
            }));

        sub_graph.set(ret_val, GetRootConstant(RootIndex::kTrueValue));
        return ReduceResult::Done();
      },
      [&]() -> ReduceResult {
        sub_graph.set(ret_val, GetRootConstant(RootIndex::kFalseValue));
        return ReduceResult::Done();
      }));
  return sub_graph.get(ret_val);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceDataViewPrototypeGetByteLength(
    compiler::JSFunctionRef target, CallArguments& args) {
  // We cannot check CanSpeculateCall here, since this is a getter.

  if (!broker()->dependencies()->DependOnArrayBufferDetachingProtector()) {
    // TODO(victorgomes): Add checks whether the array has been detached.
    return {};
  }
  // TODO(victorgomes): Add data view to known types.
  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  MapInference inference(this, receiver);
  auto possible_receiver_maps = inference.TryGetPossibleMaps();
  if (!possible_receiver_maps) {
    MAGLEV_FAIL(" to reduce DataView.get byteLength - unknown receiver map");
  }

  // Don't optimize if any of the known maps is something else than a DataView
  // map.
  for (compiler::MapRef map : *possible_receiver_maps) {
    // TODO(v8:11111): Optimize for JS_RAB_GSAB_DATA_VIEW_TYPE too.
    if (map.instance_type() != JS_DATA_VIEW_TYPE) {
      return {};
    }
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  return BuildLoadJSDataViewByteLength(receiver);
}

namespace {
bool AllOfInstanceTypesUnsafe(const PossibleMaps& maps,
                              std::function<bool(InstanceType)> f) {
  auto instance_type = [f](compiler::MapRef map) {
    return f(map.instance_type());
  };
  return std::all_of(maps.begin(), maps.end(), instance_type);
}
bool AllOfInstanceTypesAre(const PossibleMaps& maps, InstanceType type) {
  CHECK(!InstanceTypeChecker::IsString(type));
  return AllOfInstanceTypesUnsafe(
      maps, [type](InstanceType other) { return type == other; });
}
}  // namespace

MaybeReduceResult MaglevGraphBuilder::TryReduceFunctionPrototypeCall(
    compiler::JSFunctionRef target, CallArguments& args) {
  // We can't reduce Function#call when there is no receiver function.
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  args.PopReceiver(ConvertReceiverMode::kAny);

  SaveCallSpeculationScope saved(this);
  return ReduceCall(receiver, args, saved.value());
}

MaybeReduceResult MaglevGraphBuilder::TryReduceFunctionPrototypeApply(
    compiler::JSFunctionRef target, CallArguments& args) {
  // We should have taken the `BuildCallWithFeedback` path for the typical
  // Function.prototype.apply speculation-based optimization. If we are on this
  // code path, we must be inside an apply inside another inlining and shouldn't
  // use the feedback receiver.
  return TryReduceFunctionPrototypeApplyCallWithReceiver(
      {}, args, current_speculation_feedback());
}

namespace {

template <size_t MaxKindCount, typename KindsToIndexFunc>
bool CanInlineArrayResizingBuiltin(
    compiler::JSHeapBroker* broker, const PossibleMaps& possible_maps,
    std::array<SmallZoneVector<compiler::MapRef, 2>, MaxKindCount>& map_kinds,
    KindsToIndexFunc&& elements_kind_to_index, int* unique_kind_count,
    bool is_loading) {
  uint8_t kind_bitmap = 0;
  for (compiler::MapRef map : possible_maps) {
    if (!map.supports_fast_array_resize(broker)) {
      return false;
    }
    ElementsKind kind = map.elements_kind();
    if (is_loading && kind == HOLEY_DOUBLE_ELEMENTS) {
      return false;
    }
    // Group maps by elements kind, using the provided function to translate
    // elements kinds to indices.
    // kind_bitmap is used to get the unique kinds (predecessor count for the
    // next block).
    uint8_t kind_index = elements_kind_to_index(kind);
    kind_bitmap |= 1 << kind_index;
    map_kinds[kind_index].push_back(map);
  }

  *unique_kind_count = base::bits::CountPopulation(kind_bitmap);
  DCHECK_GE(*unique_kind_count, 1);
  return true;
}

// Collects in-place Smi -> Object initial JSArray map transitions for
// |smi_maps|, or returns empty if any map cannot be transitioned in place.
base::SmallVector<MaglevGraphBuilder::MapTransition, 2>
CollectArrayPushSmiToObjectTransitions(
    compiler::JSHeapBroker* broker,
    base::Vector<const compiler::MapRef> smi_maps) {
  base::SmallVector<MaglevGraphBuilder::MapTransition, 2> transitions;
  compiler::NativeContextRef native_context = broker->target_native_context();
  for (compiler::MapRef smi_map : smi_maps) {
    ElementsKind smi_kind = smi_map.elements_kind();
    DCHECK(IsSmiElementsKind(smi_kind));
    if (smi_map.is_stable() || smi_map.is_migration_target() ||
        !smi_map.equals(
            native_context.GetInitialJSArrayMap(broker, smi_kind))) {
      return {};
    }
    ElementsKind target_kind = FastSmiToObjectElementsKind(smi_kind);
    compiler::MapRef target_map =
        native_context.GetInitialJSArrayMap(broker, target_kind);
    DCHECK(IsSimpleMapChangeTransition(smi_kind, target_kind));
    if (target_map.is_deprecated() || target_map.is_migration_target()) {
      return {};
    }
    transitions.push_back(
        MaglevGraphBuilder::MapTransition{smi_map, target_map});
  }
  return transitions;
}

}  // namespace

ReduceResult MaglevGraphBuilder::SetJSArrayPossibleMaps(
    ValueNode* receiver, const PossibleMaps& maps, bool any_map_is_unstable) {
  NodeInfo* info = GetOrCreateInfoFor(receiver);
  if (!info->SetPossibleMaps(maps, any_map_is_unstable, NodeType::kJSArray,
                             broker(), known_node_aspects())) {
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }
  if (any_map_is_unstable) {
    known_node_aspects().MarkSideEffectsRequireInvalidation();
  }
  return ReduceResult::Done();
}

template <typename MapKindsT, typename IndexToElementsKindFunc,
          typename BuildKindSpecificFunc>
MaybeReduceResult
MaglevGraphBuilder::BuildJSArrayBuiltinMapSwitchOnElementsKind(
    ValueNode* receiver, const MapKindsT& map_kinds,
    MaglevSubGraphBuilder& sub_graph,
    std::optional<MaglevSubGraphBuilder::Label>& do_return,
    int unique_kind_count, IndexToElementsKindFunc&& index_to_elements_kind,
    BuildKindSpecificFunc&& build_kind_specific,
    bool make_smi_fallthrough_to_object) {
  // TODO(pthier): Support map packing.
  DCHECK(!V8_MAP_PACKING_BOOL);
  ValueNode* receiver_map;
  GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(receiver));
  int emitted_kind_checks = 0;
  bool any_successful = false;

  std::optional<MaglevSubGraphBuilder::Label> object_case;
  if (make_smi_fallthrough_to_object) {
    object_case.emplace(&sub_graph, 2);
  }
  auto enter_object_case = [&](const auto& branch_maps) -> ReduceResult {
    DCHECK(object_case.has_value());
    PossibleMaps narrowed;
    bool any_unstable = false;
    for (compiler::MapRef m : branch_maps) {
      narrowed.insert(m, zone());
      if (!m.is_stable()) any_unstable = true;
    }
    if (SetJSArrayPossibleMaps(receiver, narrowed, any_unstable)
            .IsDoneWithAbort()) {
      sub_graph.ReducePredecessorCount(&*object_case);
    } else {
      sub_graph.Goto(&*object_case);
    }
    return sub_graph.TrimPredecessorsAndBind(&*object_case);
  };

  for (size_t kind_index = 0; kind_index < map_kinds.size(); kind_index++) {
    const auto& maps = map_kinds[kind_index];
    // Skip kinds we haven't observed.
    if (maps.empty()) continue;
    ElementsKind kind = index_to_elements_kind(kind_index);
    // Create branches for all but the last elements kind. We don't need
    // to check the maps of the last kind, as all possible maps have already
    // been checked when the property (builtin name) was loaded.
    if (++emitted_kind_checks < unique_kind_count) {
      MaglevSubGraphBuilder::Label check_next_map(&sub_graph, 1);
      std::optional<MaglevSubGraphBuilder::Label> do_kind_specific_action;
      if (maps.size() > 1) {
        do_kind_specific_action.emplace(&sub_graph,
                                        static_cast<int>(maps.size()));
        for (size_t map_index = 1; map_index < maps.size(); map_index++) {
          CHECK_NO_ABORT(sub_graph.GotoIfTrue<BranchIfReferenceEqual>(
              &*do_kind_specific_action,
              {receiver_map, GetConstant(maps[map_index])}));
        }
      }
      CHECK_NO_ABORT(sub_graph.GotoIfFalse<BranchIfReferenceEqual>(
          &check_next_map, {receiver_map, GetConstant(maps[0])}));
      if (do_kind_specific_action.has_value()) {
        sub_graph.Goto(&*do_kind_specific_action);
        sub_graph.Bind(&*do_kind_specific_action);
      }
      if (IsObjectElementsKind(kind) && make_smi_fallthrough_to_object) {
        if (enter_object_case(maps).IsDoneWithAbort()) {
          DCHECK(do_return.has_value());
          sub_graph.GotoOrTrim(&*do_return);
          sub_graph.Bind(&check_next_map);
          continue;
        }
      }
      ReduceResult result = build_kind_specific(kind, receiver_map);
      if (IsSmiElementsKind(kind) && make_smi_fallthrough_to_object) {
        // After building the SMI specific parts (see build_kind_specific call
        // above), jump to the beginning of the case for the object elements
        // kind.
        DCHECK(object_case.has_value());
        sub_graph.GotoOrTrim(&*object_case);

        // Whether the Smi case is successful depends on whether the object case
        // is successful, so don't update any_successful here.
      } else {
        DCHECK(do_return.has_value());
        sub_graph.GotoOrTrim(&*do_return);

        any_successful |= !result.IsDoneWithAbort();
      }
      sub_graph.Bind(&check_next_map);
    } else {
      DCHECK_IMPLIES(make_smi_fallthrough_to_object, !IsSmiElementsKind(kind));
      if (IsObjectElementsKind(kind) && make_smi_fallthrough_to_object) {
        if (enter_object_case(maps).IsDoneWithAbort()) {
          if (do_return.has_value()) {
            sub_graph.GotoOrTrim(&*do_return);
          }
          continue;
        }
      }
      any_successful |=
          (!build_kind_specific(kind, receiver_map).IsDoneWithAbort());
      if (do_return.has_value()) {
        sub_graph.GotoOrTrim(&*do_return);
      }
    }
  }
  DCHECK_IMPLIES(!any_successful, !current_block());
  return any_successful ? ReduceResult::Done() : ReduceResult::DoneWithAbort();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceMapIteratorPrototypeNext(
    compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorPrototypeNext(
      target, args, CollectionKind::kMap, OrderedHashMap::kEntrySize,
      RootIndex::kEmptyOrderedHashMap);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceSetIteratorPrototypeNext(
    compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorPrototypeNext(
      target, args, CollectionKind::kSet, OrderedHashSet::kEntrySize,
      RootIndex::kEmptyOrderedHashSet);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCollectionIteratorPrototypeNext(
    compiler::JSFunctionRef target, CallArguments& args,
    CollectionKind collection_kind, int entry_size,
    RootIndex empty_collection_root) {
  if (!CanSpeculateCall()) return {};
  // The iterator result and the key-value array are built from this native
  // context's maps, which is only correct if the callee's realm is ours.
  if (!target.native_context(broker()).equals(
          broker()->target_native_context())) {
    MAGLEV_FAIL(" to reduce collection iterator next - cross-realm target");
  }
  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  // A bail inside the step reaches the caller as a failed reduction, so that
  // the call falls back to the builtin.
  return BuildCollectionIteratorStep(
      receiver, collection_kind, entry_size, empty_collection_root,
      [&](ValueNode* value, ValueNode* is_done) -> ReduceResult {
        compiler::MapRef iter_result_map =
            broker()->target_native_context().iterator_result_map(broker());
        VirtualObject* iter_result =
            reducer_.CreateJSIteratorResult(iter_result_map, value, is_done);
        return reducer_.BuildInlinedAllocation(iter_result);
      });
}

// Advances a Map/Set iterator by one entry, mirroring TurboFan's
// JSCallReducer::ReduceCollectionIteratorPrototypeNext. {build_result} turns
// the produced value and done flag into the result of the reduction, so a
// for-of consumer can skip materializing a JSIteratorResult.
MaybeReduceResult MaglevGraphBuilder::BuildCollectionIteratorStep(
    ValueNode* receiver, CollectionKind collection_kind, int entry_size,
    RootIndex empty_collection_root,
    BuildIteratorStepResultCallback build_result) {
  compiler::NativeContextRef native_context = broker()->target_native_context();
  bool is_map_collection = collection_kind == CollectionKind::kMap;
  // The iterator kinds of this native context, the common for-of kind first.
  base::SmallVector<std::pair<InstanceType, compiler::MapRef>, 3> kind_maps;
  if (is_map_collection) {
    kind_maps = {{JS_MAP_KEY_VALUE_ITERATOR_TYPE,
                  native_context.map_key_value_iterator_map(broker())},
                 {JS_MAP_KEY_ITERATOR_TYPE,
                  native_context.map_key_iterator_map(broker())},
                 {JS_MAP_VALUE_ITERATOR_TYPE,
                  native_context.map_value_iterator_map(broker())}};
  } else {
    kind_maps = {{JS_SET_VALUE_ITERATOR_TYPE,
                  native_context.set_value_iterator_map(broker())},
                 {JS_SET_KEY_VALUE_ITERATOR_TYPE,
                  native_context.set_key_value_iterator_map(broker())}};
  }

  static_assert(OrderedHashMap::NextTableIndex() ==
                OrderedHashSet::NextTableIndex());
  static_assert(OrderedHashMap::NumberOfElementsIndex() ==
                OrderedHashSet::NumberOfElementsIndex());
  static_assert(OrderedHashMap::NumberOfDeletedElementsIndex() ==
                OrderedHashSet::NumberOfDeletedElementsIndex());
  static_assert(OrderedHashMap::NumberOfBucketsIndex() ==
                OrderedHashSet::NumberOfBucketsIndex());
  static_assert(OrderedHashMap::HashTableStartIndex() ==
                OrderedHashSet::HashTableStartIndex());

  MaglevSubGraphBuilder sub_builder(this, 4);
  MaglevSubGraphBuilder::Variable var_index(0);
  MaglevSubGraphBuilder::Variable var_value(1);
  MaglevSubGraphBuilder::Variable var_done(2);
  MaglevSubGraphBuilder::Variable var_kind(3);

  // The kind is decided by comparing against {kind_maps}, so the receiver has
  // to be one of them. Use its instance type statically when all possible maps
  // agree; otherwise dispatch on the kind at runtime. The dynamic path is not a
  // rare fallback: inside a resumable function nothing is known at the resume
  // merge, and a site can be polymorphic in the iteration kind.
  std::optional<InstanceType> static_instance_type;
  bool kind_is_dynamic = false;

  auto find_kind = [&](compiler::MapRef map) {
    return std::find_if(
        kind_maps.begin(), kind_maps.end(),
        [&](auto& kind_map) { return map.equals(kind_map.second); });
  };

  if (Allocation* allocation = receiver->TryCast<Allocation>()) {
    // A freshly allocated iterator (e.g. from an inlined entries() call)
    // carries its map, and needs no check.
    compiler::OptionalMapRef map = allocation->object()->map();
    if (!map.has_value()) {
      MAGLEV_FAIL(" to reduce collection iterator next - unknown receiver map");
    }
    auto kind_map = find_kind(*map);
    if (kind_map == kind_maps.end()) {
      MAGLEV_FAIL(
          " to reduce collection iterator next - receiver is not an iterator "
          "of this context");
    }
    static_instance_type = kind_map->first;
  } else if (MapInference inference(this, receiver);
             auto possible_maps = inference.TryGetPossibleMaps()) {
    if (possible_maps->is_empty()) {
      return ReduceResult::DoneWithAbort();
    }
    for (compiler::MapRef map : *possible_maps) {
      auto kind_map = find_kind(map);
      if (kind_map == kind_maps.end()) {
        MAGLEV_FAIL(
            " to reduce collection iterator next - receiver is not an iterator "
            "of this context");
      }
      if (!static_instance_type) {
        static_instance_type = kind_map->first;
      } else if (*static_instance_type != kind_map->first) {
        kind_is_dynamic = true;
      }
    }
    if (kind_is_dynamic) {
      static_instance_type.reset();
    }
    RETURN_IF_ABORT(inference.InsertMapChecks(zone()));
  } else {
    base::SmallVector<compiler::MapRef, 3> maps;
    for (auto& [type, map] : kind_maps) maps.push_back(map);
    RETURN_IF_ABORT(BuildCheckMaps(receiver, base::VectorOf(maps)));
    kind_is_dynamic = true;
  }

  if (kind_is_dynamic) {
    // The map is one of {kind_maps} by now, so the last kind needs no
    // comparison of its own.
    MaglevSubGraphBuilder::Label kind_determined(
        &sub_builder, static_cast<int>(kind_maps.size()), {&var_kind});
    ValueNode* receiver_map;
    GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(receiver));
    for (size_t i = 0; i + 1 < kind_maps.size(); i++) {
      sub_builder.set(var_kind, GetInt32Constant(kind_maps[i].first));
      CHECK_NO_ABORT(sub_builder.GotoIfTrue<BranchIfReferenceEqual>(
          &kind_determined, {receiver_map, GetConstant(kind_maps[i].second)}));
    }
    sub_builder.set(var_kind, GetInt32Constant(kind_maps.back().first));
    sub_builder.Goto(&kind_determined);
    sub_builder.Bind(&kind_determined);
    // Without this the phi untagging inserts a CheckedSmiSizedInt32 at the
    // kind comparisons below, which deopt after the index store.
    RETURN_IF_ABORT(
        reducer_.RecordType(sub_builder.get(var_kind), NodeType::kSmi));
  }

  // Transition the iterator to the latest table if there were mutations
  // (rehash/shrink) while iterating: an obsolete table's number-of-elements
  // slot is reused as the link to its replacement, so the hot path only
  // checks that the slot still holds a Smi.
  RETURN_IF_ABORT(sub_builder.BuildLoop(
      {}, [&](MaglevSubGraphBuilder::Label* table_is_current) -> ReduceResult {
        ValueNode* table;
        GET_VALUE_OR_ABORT(
            table, BuildLoadTaggedField(receiver,
                                        offsetof(JSCollectionIterator, table_),
                                        NodeType::kAnyHeapObject));
        ValueNode* next_table;
        GET_VALUE_OR_ABORT(
            next_table,
            AddNewNode<LoadFixedArrayElement>(
                {table, GetInt32Constant(OrderedHashMap::NextTableIndex())},
                LoadType::kUnknown));
        RETURN_IF_ABORT(sub_builder.GotoIfTrue<BranchIfSmi>(table_is_current,
                                                            {next_table}));
        ValueNode* index;
        GET_VALUE_OR_ABORT(
            index, BuildLoadTaggedField(receiver,
                                        offsetof(JSCollectionIterator, index_),
                                        NodeType::kSmi));
        // Nothing has been stored to the iterator yet, so the frame state
        // attached to the call can safely re-execute next() from the beginning.
        ValueNode* healed_index =
            BuildCallBuiltin<Builtin::kOrderedHashTableHealIndex>(
                {table, index});
        RETURN_IF_ABORT(reducer_.RecordType(healed_index, NodeType::kSmi));
        RETURN_IF_ABORT(BuildStoreTaggedField(
            receiver, healed_index, offsetof(JSCollectionIterator, index_),
            StoreTaggedMode::kDefault));
        RETURN_IF_ABORT(BuildStoreTaggedField(
            receiver, next_table, offsetof(JSCollectionIterator, table_),
            StoreTaggedMode::kDefault));
        return ReduceResult::Done();
      }));

  ValueNode* table;
  GET_VALUE_OR_ABORT(
      table,
      BuildLoadTaggedField(receiver, offsetof(JSCollectionIterator, table_),
                           NodeType::kAnyHeapObject));
  ValueNode* index_tagged;
  GET_VALUE_OR_ABORT(
      index_tagged,
      BuildLoadTaggedField(receiver, offsetof(JSCollectionIterator, index_),
                           NodeType::kSmi));

  ValueNode* number_of_buckets;
  GET_VALUE_OR_ABORT(
      number_of_buckets,
      AddNewNode<LoadFixedArrayElement>(
          {table, GetInt32Constant(OrderedHashMap::NumberOfBucketsIndex())},
          LoadType::kSmi));
  ValueNode* number_of_buckets_int32;
  GET_VALUE_OR_ABORT(number_of_buckets_int32, GetInt32(number_of_buckets));
  ValueNode* number_of_elements;
  GET_VALUE_OR_ABORT(
      number_of_elements,
      AddNewNode<LoadFixedArrayElement>(
          {table, GetInt32Constant(OrderedHashMap::NumberOfElementsIndex())},
          LoadType::kSmi));
  ValueNode* number_of_deleted;
  GET_VALUE_OR_ABORT(
      number_of_deleted,
      AddNewNode<LoadFixedArrayElement>(
          {table,
           GetInt32Constant(OrderedHashMap::NumberOfDeletedElementsIndex())},
          LoadType::kSmi));
  ValueNode* number_of_elements_int32;
  GET_VALUE_OR_ABORT(number_of_elements_int32, GetInt32(number_of_elements));
  ValueNode* number_of_deleted_int32;
  GET_VALUE_OR_ABORT(number_of_deleted_int32, GetInt32(number_of_deleted));
  ValueNode* used_capacity;
  GET_VALUE_OR_ABORT(used_capacity,
                     AddNewNode<Int32Add>(
                         {number_of_elements_int32, number_of_deleted_int32}));

  RETURN_IF_ABORT(sub_builder.WithFallback(
      {&var_value, &var_done},
      [&](MaglevSubGraphBuilder::Label* exhausted) -> ReduceResult {
        sub_builder.set(var_index, index_tagged);
        ValueNode* entry_start = nullptr;
        ValueNode* entry_key = nullptr;
        ValueNode* next_index = nullptr;
        RETURN_IF_ABORT(sub_builder.BuildLoop(
            {&var_index},
            [&](MaglevSubGraphBuilder::Label* found) -> ReduceResult {
              Phi* loop_index_tagged = sub_builder.get(var_index)->Cast<Phi>();
              RETURN_IF_ABORT(
                  reducer_.RecordType(loop_index_tagged, NodeType::kSmi));
              ValueNode* loop_index;
              GET_VALUE_OR_ABORT(loop_index, GetInt32(loop_index_tagged));
              RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                  exhausted, {loop_index, used_capacity},
                  Operation::kLessThan));

              ValueNode* entry_times_size;
              GET_VALUE_OR_ABORT(
                  entry_times_size,
                  AddNewNode<Int32Multiply>(
                      {loop_index, GetInt32Constant(entry_size)}));
              ValueNode* entry_offset;
              GET_VALUE_OR_ABORT(entry_offset, AddNewNode<Int32Add>(
                                                   {entry_times_size,
                                                    number_of_buckets_int32}));
              GET_VALUE_OR_ABORT(
                  entry_start,
                  AddNewNode<Int32Add>(
                      {entry_offset,
                       GetInt32Constant(
                           OrderedHashMap::HashTableStartIndex())}));
              GET_VALUE_OR_ABORT(entry_key,
                                 AddNewNode<LoadFixedArrayElement>(
                                     {table, entry_start}, LoadType::kUnknown));
              GET_VALUE_OR_ABORT(next_index,
                                 AddNewNode<Int32Increment>({loop_index}));
              RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfRootConstant>(
                  found, {entry_key}, RootIndex::kHashTableHoleValue));
              sub_builder.set(var_index, next_index);
              return ReduceResult::Done();
            }));

        // No deopts are allowed after this store, since re-executing the
        // builtin would advance the index a second time. The index is bounded
        // by the table capacity, so it is Smi-sized and the store's input
        // conversion tags it without a check.
        RETURN_IF_ABORT(reducer_.RecordType(next_index, NodeType::kSmi));
        RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
            receiver, next_index, offsetof(JSCollectionIterator, index_),
            StoreTaggedMode::kDefault));

        auto load_entry_value = [&]() -> ReduceResult {
          ValueNode* value_offset;
          GET_VALUE_OR_ABORT(
              value_offset,
              AddNewNode<Int32Add>(
                  {entry_start,
                   GetInt32Constant(OrderedHashMap::kValueOffset)}));
          return AddNewNode<LoadFixedArrayElement>({table, value_offset},
                                                   LoadType::kUnknown);
        };

        sub_builder.set(var_done, GetBooleanConstant(false));
        if (static_instance_type.has_value()) {
          ValueNode* value = entry_key;
          switch (*static_instance_type) {
            case JS_MAP_KEY_ITERATOR_TYPE:
            case JS_SET_VALUE_ITERATOR_TYPE:
              break;
            case JS_SET_KEY_VALUE_ITERATOR_TYPE:
              GET_VALUE_OR_ABORT(
                  value, BuildAndAllocateKeyValueArray(entry_key, entry_key));
              break;
            case JS_MAP_VALUE_ITERATOR_TYPE:
            case JS_MAP_KEY_VALUE_ITERATOR_TYPE: {
              ValueNode* entry_value;
              GET_VALUE_OR_ABORT(entry_value, load_entry_value());
              value = entry_value;
              if (*static_instance_type == JS_MAP_KEY_VALUE_ITERATOR_TYPE) {
                GET_VALUE_OR_ABORT(value, BuildAndAllocateKeyValueArray(
                                              entry_key, entry_value));
              }
              break;
            }
            default:
              UNREACHABLE();
          }
          sub_builder.set(var_value, value);
          return ReduceResult::Done();
        }
        if (is_map_collection) {
          ValueNode* kind = sub_builder.get(var_kind);
          // The for-of kind is the common one, so settle it with a single
          // comparison.
          return sub_builder.WithFallback(
              {&var_value},
              [&](MaglevSubGraphBuilder::Label* not_key_value) -> ReduceResult {
                RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                    not_key_value,
                    {kind, GetInt32Constant(JS_MAP_KEY_VALUE_ITERATOR_TYPE)},
                    Operation::kEqual));
                ValueNode* entry_value;
                GET_VALUE_OR_ABORT(entry_value, load_entry_value());
                ValueNode* pair;
                GET_VALUE_OR_ABORT(pair, BuildAndAllocateKeyValueArray(
                                             entry_key, entry_value));
                sub_builder.set(var_value, pair);
                return ReduceResult::Done();
              },
              [&]() -> ReduceResult {
                return sub_builder.WithFallback(
                    {&var_value},
                    [&](MaglevSubGraphBuilder::Label* is_value)
                        -> ReduceResult {
                      RETURN_IF_ABORT(
                          sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                              is_value,
                              {kind,
                               GetInt32Constant(JS_MAP_KEY_ITERATOR_TYPE)},
                              Operation::kEqual));
                      sub_builder.set(var_value, entry_key);
                      return ReduceResult::Done();
                    },
                    [&]() -> ReduceResult {
                      ValueNode* entry_value;
                      GET_VALUE_OR_ABORT(entry_value, load_entry_value());
                      sub_builder.set(var_value, entry_value);
                      return ReduceResult::Done();
                    });
              });
        }
        ValueNode* kind = sub_builder.get(var_kind);
        return sub_builder.WithFallback(
            {&var_value},
            [&](MaglevSubGraphBuilder::Label* is_key_value) -> ReduceResult {
              RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                  is_key_value,
                  {kind, GetInt32Constant(JS_SET_VALUE_ITERATOR_TYPE)},
                  Operation::kEqual));
              sub_builder.set(var_value, entry_key);
              return ReduceResult::Done();
            },
            [&]() -> ReduceResult {
              ValueNode* pair;
              GET_VALUE_OR_ABORT(
                  pair, BuildAndAllocateKeyValueArray(entry_key, entry_key));
              sub_builder.set(var_value, pair);
              return ReduceResult::Done();
            });
      },
      [&]() -> ReduceResult {
        // Mark the iterator as exhausted, releasing the table.
        RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
            receiver, GetRootConstant(empty_collection_root),
            offsetof(JSCollectionIterator, table_), StoreTaggedMode::kDefault));
        sub_builder.set(var_value, GetRootConstant(RootIndex::kUndefinedValue));
        sub_builder.set(var_done, GetBooleanConstant(true));
        return ReduceResult::Done();
      }));
  return build_result(sub_builder.get(var_value), sub_builder.get(var_done));
}

MaybeReduceResult MaglevGraphBuilder::TryReduceMapPrototypeGet(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (!is_turbolev()) {
    // TODO(dmercadier): consider also doing this lowering for Maglev. This is
    // currently not done, because to be efficient, this lowering would need to
    // inline FindOrderedHashMapEntryInt32Key (cf
    // turboshaft/machine-lowering-reducer-inl.h), which might be a bit too
    // low-level for Maglev.
    return {};
  }

  ValueNode* table;
  GET_VALUE_OR_BAIL(table,
                    reducer_.TryBuildLoadJSCollectionTable(args, JS_MAP_TYPE));

  ValueNode* key = GetValueOrUndefined(args[0]);
  if (ValueNode* int32_key = reducer_.TryGetInt32(key)) {
    return AddNewNode<MapPrototypeGetInt32Key>({table, int32_key});
  }
  return AddNewNode<MapPrototypeGet>({table, key});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceWeakMapPrototypeGet(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  // Lowering happens in turboshaft (machine-lowering-reducer); the pure-Maglev
  // GenerateCode for this node is UNREACHABLE.
  if (!is_turbolev()) return {};

  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    MAGLEV_FAIL(" to reduce WeakMap.prototype.Get - no receiver");
  }
  if (args.count() != 1) {
    MAGLEV_FAIL(" to reduce WeakMap.prototype.Get - invalid argument count");
  }

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  MapInference inference(this, receiver);
  auto possible_receiver_maps = inference.TryGetPossibleMaps();
  if (!possible_receiver_maps) {
    MAGLEV_FAIL(" to reduce WeakMap.prototype.Get - unknown receiver map");
  }

  if (possible_receiver_maps->is_empty()) {
    return ReduceResult::DoneWithAbort();
  }

  if (!AllOfInstanceTypesAre(*possible_receiver_maps, JS_WEAK_MAP_TYPE)) {
    MAGLEV_FAIL(" to reduce WeakMap.prototype.Get - wrong receiver maps");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  ValueNode* key = args[0];
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, AddNewNode<WeakMapPrototypeGet>({receiver, key}));
  return value;
}

MaybeReduceResult MaglevGraphBuilder::TryReduceSetPrototypeHas(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (!is_turbolev()) {
    // See the comment in TryReduceMapPrototypeGet.
    return {};
  }

  ValueNode* table;
  GET_VALUE_OR_BAIL(table,
                    reducer_.TryBuildLoadJSCollectionTable(args, JS_SET_TYPE));

  return AddNewNode<SetPrototypeHas>({table, GetValueOrUndefined(args[0])});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayPrototypeSort(
    compiler::JSFunctionRef target, CallArguments& args) {
  // Inline a small insertion-sort directly into the Maglev graph, avoiding
  // the builtin -> JS transition overhead on every comparefn call inside
  // TimSort.
  //
  // Preconditions (all checked before any graph commitment):
  //  1. CanSpeculateCall()
  //  2. receiver has known PACKED_SMI or PACKED maps (holey arrays excluded
  //     because holes require special treatment the insertion sort does not
  //     implement; PACKED_DOUBLE excluded so deopt continuations stay simple
  //     -- see below)
  //  3. a comparefn is provided (args[0])
  //  4. comparefn is a statically-known interpreted JSFunction
  //  (HasBytecodeArray);
  //     deopts from the inlined call body are handled by the
  //     ArraySortContinueFromSnapshot{Eager,Lazy}DeoptContinuation builtins,
  //     which feed the temp_array snapshot to the generic PowerSort tail.
  //
  // The sort operates on a temporary FixedArray copy of the receiver's
  // elements.  This temp_array is the "_items_" snapshot from
  // ECMA-262 23.1.3.30: comparefn side effects on the receiver do not
  // affect the sort result.  On deopt the snapshot is threaded through the
  // deopt frame state so the restarted sort sees the original values, not
  // whatever mid-sort state the receiver currently holds.
  //
  // PACKED_DOUBLE is not handled: the generic PowerSort work_array is a
  // FixedArray of boxed HeapNumbers, so bridging the FixedDoubleArray temp
  // into that format on the deopt path requires either pre-boxing in the
  // inlined sort or a separate unboxing continuation builtin.  TF doesn't
  // handle PACKED_DOUBLE either.
  //
  // For arrays with length > kMaxInlineSortSize the slow path calls the sort
  // builtin normally so that large arrays are unaffected.

  // Suppress for correctness fuzzing (different behavior vs. builtin).
  if (V8_UNLIKELY(v8_flags.correctness_fuzzer_suppressions)) return {};

  if (!CanSpeculateCall()) return {};
  if (reducer_.current_eager_deopt_scope() != nullptr) return {};

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  if (args.count() < 1) {
    MAGLEV_FAIL(" to reduce Array.prototype.sort - no comparefn provided");
  }

  // Require the receiver to have known maps that support fast array iteration.
  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce Array.prototype.sort - unknown receiver maps");
  }

  ElementsKind elements_kind;
  if (!CanInlineArrayIteratingBuiltin(broker(), *possible_maps,
                                      &elements_kind)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - elements kind does not support fast"
        " array iteration");
  }

  // The union kind is only an upper bound on each receiver's own kind. Loads
  // through it widen and are sound; stores narrow and are not. Unlike the
  // iterating builtins, sort writes its snapshot back into the receiver.
  if (std::any_of(possible_maps->begin(), possible_maps->end(),
                  [&](compiler::MapRef map) {
                    return map.elements_kind() != elements_kind;
                  })) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - receiver elements kinds disagree");
  }

  // Holey arrays require holes to be moved to the end of the sorted result
  // (ECMA-262 23.1.3.30 step 5, skip-holes mode).  The insertion sort does
  // not implement this, so bail out for any holey kind.
  if (IsHoleyElementsKind(elements_kind)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - holey elements not supported");
  }

  // See the comment at the top of this function for why PACKED_DOUBLE is
  // not handled (FixedDoubleArray <-> FixedArray bridging on the deopt
  // continuation path).
  if (IsDoubleElementsKind(elements_kind)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - PACKED_DOUBLE not supported");
  }

  if (!broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - no elements protector invalid");
  }

  // Require comparefn to be a statically-known interpreted JSFunction.
  // HasBytecodeArray() is needed so that ReduceCall can attempt to inline the
  // body.  Lazy deopts from the inlined call are handled by
  // kArraySortContinueFromSnapshotLazyDeoptContinuation, which continues
  // the sort by handing the temp_array snapshot to the generic PowerSort
  // tail.
  ValueNode* comparefn = args[0];
  compiler::OptionalSharedFunctionInfoRef comparefn_shared;
  if (auto maybe_fn = TryGetConstant<JSFunction>(comparefn)) {
    comparefn_shared = maybe_fn->shared(broker());
  } else if (auto* alloc = comparefn->TryCast<Allocation>();
             alloc != nullptr &&
             alloc->object()->object_type() == vobj::ObjectType::kJSFunction) {
    comparefn_shared = alloc->object()->shared_function_info(broker());
  } else if (auto* fcc = comparefn->TryCast<FastCreateClosure>()) {
    comparefn_shared = fcc->shared_function_info();
  } else if (auto* cc = comparefn->TryCast<CreateClosure>()) {
    comparefn_shared = cc->shared_function_info();
  } else {
    MAGLEV_FAIL(
        " to reduce Array.prototype.sort - comparefn is not a statically-known"
        " function");
  }

  if (!comparefn_shared->HasBytecodeArray()) {
    MAGLEV_FAIL(" to reduce Array.prototype.sort - comparefn has no bytecode");
  }

  // All static preconditions satisfied.  Commit the reduction.
  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  // Load the array length as int32 (all comparisons use int32).
  ValueNode* length;
  GET_VALUE_OR_ABORT(length,
                     GetInt32(BuildLoadJSArrayLength(receiver).value()));

  // Remember whether the receiver maps were unstable before we enter any loops
  // so we can reset map knowledge after BeginLoop (same pattern as forEach).
  bool receiver_maps_were_unstable = false;
  auto* node_info = known_node_aspects().TryGetInfoFor(receiver);
  if (node_info) {
    receiver_maps_were_unstable = node_info->any_map_is_unstable();
  }
  PossibleMaps receiver_maps_before_loop(*possible_maps);

  static constexpr int32_t kMaxInlineSortSize = JSArray::kMaxInlineSortLength;
  static constexpr Builtin kLazyContinuation =
      Builtin::kArraySortContinueFromSnapshotLazyDeoptContinuation;
  static constexpr Builtin kAfterCallbackContinuation = Builtin::
      kArraySortContinueFromSnapshotAfterCallbackEagerDeoptContinuation;

  // Three SubGraph variables: var_i (outer sort index), var_j (inner sort
  // index), var_copy (reused for the copy-in and copy-back loops).  All hold
  // int32 values; Phi representations are resolved automatically.
  MaglevSubGraphBuilder sub_builder(this, 3);
  MaglevSubGraphBuilder::Variable var_i(0);
  MaglevSubGraphBuilder::Variable var_j(1);
  MaglevSubGraphBuilder::Variable var_copy(2);

  RETURN_IF_ABORT(sub_builder.WithFallback(
      {},
      [&](MaglevSubGraphBuilder::Label* slow_label) -> ReduceResult {
        // Branch: length > kMaxInlineSortSize -> slow path.
        RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
            slow_label, {length, GetInt32Constant(kMaxInlineSortSize)},
            Operation::kLessThanOrEqual));

        // Fast path: inline insertion sort.
        // comparefn is statically known to be a callable function (checked
        // above).

        // Load the elements backing store.
        ValueNode* elements;
        GET_VALUE_OR_ABORT(elements,
                           BuildLoadElements(receiver, elements_kind));

        // Allocate a temporary FixedArray of kMaxInlineSortSize elements and
        // copy the receiver's elements into it.  The sort operates entirely on
        // this copy: comparefn side effects on the receiver do not affect the
        // sort result, matching ECMA-262 23.1.3.30 SortIndexedProperties
        // semantics.  On deopt the temp_array is threaded through the deopt
        // frame so the spec-correct snapshot is preserved.
        ValueNode* temp_array;
        {
          base::SmallVector<ValueNode*, kMaxInlineSortSize> smis;
          for (int k = 0; k < kMaxInlineSortSize; k++) {
            smis.push_back(GetSmiConstant(0));
          }
          VirtualObject* temp_vobj =
              reducer_.CreateFixedArray(base::VectorOf(smis));
          GET_VALUE_OR_ABORT(temp_array,
                             reducer_.BuildInlinedAllocation(temp_vobj));
        }

        // Helper: copy all elements in [0, length) between two FixedArrays.
        // When `check_undefined` is true the copy deopts on the first Undefined
        // value, unwinding to the bytecode-level .sort call so the generic
        // Array.prototype.sort builtin handles the Undefined-compaction step
        // that the inlined insertion sort omits.  Only PACKED_ELEMENTS
        // receivers can hold Undefined; PACKED_SMI_ELEMENTS guarantees every
        // value is a Smi.
        auto BuildCopyLoop = [&](ValueNode* src, ValueNode* dst,
                                 bool check_undefined) -> ReduceResult {
          sub_builder.set(var_copy, GetInt32Constant(0));
          return sub_builder.BuildLoop(
              {&var_copy},
              [&](MaglevSubGraphBuilder::Label* copy_end) -> ReduceResult {
                ValueNode* k = sub_builder.get(var_copy);
                RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                    copy_end, {k, length}, Operation::kLessThan));
                ValueNode* val;
                GET_VALUE_OR_ABORT(val, BuildLoadFixedArrayElement(src, k));
                if (check_undefined) {
                  RETURN_IF_ABORT(AddNewNode<CheckNotUndefined>({val}));
                }
                RETURN_IF_ABORT(BuildStoreFixedArrayElement(dst, k, val));
                ValueNode* k_inc;
                GET_VALUE_OR_ABORT(
                    k_inc, AddNewNode<Int32Add>({k, GetInt32Constant(1)}));
                sub_builder.set(var_copy, k_inc);
                return ReduceResult::Done();
              });
        };

        // Copy-in: temp_array[k] = elements[k] for k in [0, length).
        RETURN_IF_ABORT(BuildCopyLoop(elements, temp_array,
                                      !IsSmiElementsKind(elements_kind)));

        // Outer loop: i = 1 .. length-1.
        sub_builder.set(var_i, GetInt32Constant(1));

        // Eager deopts inside the sort continue from the temp_array snapshot
        // via ArraySortContinueFromSnapshot.  The frame state carries
        // (receiver, comparefn, temp_array, length) so the continuation
        // reproduces the spec's _items_ snapshot and writes back originalLength
        // elements, independent of any cmp side effects on the receiver.
        EagerDeoptFrameScope eager_deopt_scope(
            &reducer_, GetContext(),
            Builtin::kArraySortContinueFromSnapshotEagerDeoptContinuation,
            target,
            base::VectorOf<ValueNode*>(
                {receiver, comparefn, temp_array, length}));

        RETURN_IF_ABORT(sub_builder.BuildLoop(
            {&var_i},
            [&](MaglevSubGraphBuilder::Label* outer_end) -> ReduceResult {
              // After BeginLoop the known map/length info is reset.  Restore it
              // following the same pattern as TryReduceArrayIteratingBuiltin.
              if (receiver_maps_were_unstable) {
                NodeInfo* mutable_info =
                    known_node_aspects().TryGetMutableInfoFor(receiver);
                DCHECK_NOT_NULL(mutable_info);
                if (!mutable_info->SetPossibleMaps(
                        receiver_maps_before_loop, receiver_maps_were_unstable,
                        NodeType::kUnknown, broker(), known_node_aspects())) {
                  return reducer_.EmitUnconditionalDeopt(
                      DeoptimizeReason::kWrongValue);
                }
                known_node_aspects().MarkSideEffectsRequireInvalidation();
              } else if (node_info != nullptr) {
                node_info = known_node_aspects().TryGetInfoFor(receiver);
                DCHECK_NOT_NULL(node_info);
              }
              ValueNode* i_int32 = sub_builder.get(var_i);

              RETURN_IF_ABORT(sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                  outer_end, {i_int32, length}, Operation::kLessThan));

              // Load pivot = temp_array[i].
              ValueNode* pivot;
              {
                LoadType load_type = IsSmiElementsKind(elements_kind)
                                         ? LoadType::kSmi
                                         : LoadType::kUnknown;
                GET_VALUE_OR_ABORT(pivot, BuildLoadFixedArrayElement(
                                              temp_array, i_int32, load_type));
              }

              // Initialize inner-loop index: j = i - 1.
              ValueNode* j_init;
              GET_VALUE_OR_ABORT(j_init, AddNewNode<Int32Add>(
                                             {i_int32, GetInt32Constant(-1)}));
              sub_builder.set(var_j, j_init);

              // Inner loop: j = i-1 down to 0 (or until insertion point found).
              RETURN_IF_ABORT(sub_builder.BuildLoop(
                  {&var_j},
                  [&](MaglevSubGraphBuilder::Label* inner_end) -> ReduceResult {
                    ValueNode* j_int32 = sub_builder.get(var_j);

                    RETURN_IF_ABORT(
                        sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                            inner_end, {j_int32, GetInt32Constant(0)},
                            Operation::kGreaterThanOrEqual));

                    // Load elem = temp_array[j].
                    ValueNode* elem;
                    {
                      LoadType load_type = IsSmiElementsKind(elements_kind)
                                               ? LoadType::kSmi
                                               : LoadType::kUnknown;
                      GET_VALUE_OR_ABORT(
                          elem, BuildLoadFixedArrayElement(temp_array, j_int32,
                                                           load_type));
                    }

                    // Call comparefn(pivot, elem).
                    ValueNode* cmp_result;
                    {
                      CallArguments cmp_args(
                          ConvertReceiverMode::kNullOrUndefined, {pivot, elem});

                      // Lazy deopt at the cmp call boundary: temp_array is a
                      // valid permutation of the original receiver elements at
                      // this point (the pivot is restored to temp_array[j]
                      // after each successful shift in the inner-loop body
                      // below).  The continuation feeds temp_array and the
                      // original length to the generic PowerSort tail.
                      LazyDeoptFrameScope restart_sort(
                          &reducer_, GetContext(), kLazyContinuation, target,
                          base::VectorOf<ValueNode*>(
                              {receiver, comparefn, temp_array, length}));

                      SaveCallSpeculationScope saved(this);
                      GET_VALUE_OR_ABORT(
                          cmp_result,
                          ReduceCall(comparefn, cmp_args, saved.value()));
                    }

                    // Compare cmp_result < 0.  Use int32 when the result is
                    // already integral (raw int32 or tagged Smi); fall back to
                    // float64 otherwise.
                    if (NodeTypeIs(GetType(cmp_result), NodeType::kSmi) ||
                        reducer_.TryGetInt32(cmp_result)) {
                      RETURN_IF_ABORT(
                          sub_builder.GotoIfFalse<BranchIfInt32Compare>(
                              inner_end, {cmp_result, GetInt32Constant(0)},
                              Operation::kLessThan));
                    } else {
                      ValueNode* cmp_f64;
                      {
                        // Unlike the loop-wide continuation, this one applies
                        // ToNumber to cmp_result, which can throw or call
                        // valueOf.
                        EagerDeoptFrameScope convert_result_scope(
                            &reducer_, GetContext(), kAfterCallbackContinuation,
                            target,
                            base::VectorOf<ValueNode*>({receiver, comparefn,
                                                        temp_array, length,
                                                        cmp_result}),
                            EagerDeoptFrameScope::kShadowEnclosing);
                        GET_VALUE_OR_ABORT(
                            cmp_f64, GetFloat64ForToNumber(cmp_result,
                                                           NodeType::kNumber));
                      }
                      RETURN_IF_ABORT(
                          sub_builder.GotoIfFalse<BranchIfFloat64Compare>(
                              inner_end, {cmp_f64, GetFloat64Constant(0.0)},
                              Operation::kLessThan));
                    }

                    // cmp_result < 0: pivot < elem, so shift elem right.
                    // temp_array[j+1] = elem
                    ValueNode* j_plus1;
                    GET_VALUE_OR_ABORT(
                        j_plus1,
                        AddNewNode<Int32Add>({j_int32, GetInt32Constant(1)}));
                    RETURN_IF_ABORT(
                        BuildStoreFixedArrayElement(temp_array, j_plus1, elem));

                    // Store pivot at temp_array[j] to keep temp_array a valid
                    // permutation of the original elements at every cmp call
                    // boundary. The next iteration reads temp_array[j-1], so
                    // overwriting [j] is benign; on inner-loop exit pivot is at
                    // temp_array[j_exit + 1].
                    RETURN_IF_ABORT(BuildStoreFixedArrayElement(
                        temp_array, j_int32, pivot));

                    // j--
                    ValueNode* j_dec;
                    GET_VALUE_OR_ABORT(
                        j_dec,
                        AddNewNode<Int32Add>({j_int32, GetInt32Constant(-1)}));
                    sub_builder.set(var_j, j_dec);
                    return ReduceResult::Done();
                  }));

              // i++
              ValueNode* i_inc;
              GET_VALUE_OR_ABORT(
                  i_inc, AddNewNode<Int32Add>({i_int32, GetInt32Constant(1)}));
              sub_builder.set(var_i, i_inc);
              return ReduceResult::Done();
            }));

        // Guard: comparefn side effects may have changed the receiver's map or
        // length.  Check once here before the copy-back (the sort loop only
        // touches the temp array, so in-loop checks are unnecessary).
        {
          if (receiver_maps_were_unstable) {
            bool emit_check_with_migration = std::any_of(
                receiver_maps_before_loop.begin(),
                receiver_maps_before_loop.end(),
                [](compiler::MapRef map) { return map.is_migration_target(); });
            if (emit_check_with_migration) {
              RETURN_IF_ABORT(AddNewNode<CheckMapsWithMigration>(
                  {receiver}, receiver_maps_before_loop,
                  CheckType::kOmitHeapObjectCheck));
            } else {
              RETURN_IF_ABORT(
                  AddNewNode<CheckMaps>({receiver}, receiver_maps_before_loop,
                                        CheckType::kOmitHeapObjectCheck));
            }
          }

          ValueNode* current_length_int32;
          GET_VALUE_OR_ABORT(
              current_length_int32,
              GetInt32(BuildLoadJSArrayLength(receiver).value()));
          // Deopt if comparefn side effects changed the array length.
          RETURN_IF_ABORT(TryBuildCheckInt32Condition(
              length, current_length_int32, AssertCondition::kEqual,
              DeoptimizeReason::kArrayLengthChanged));
        }

        // Re-load the elements pointer: comparefn may have grown/shrunk the
        // backing store via push/pop, replacing receiver.elements.  The map and
        // length checks above don't catch a same-length push-then-pop sequence.
        ValueNode* writable_elements;
        GET_VALUE_OR_ABORT(writable_elements,
                           BuildLoadElements(receiver, elements_kind));
        // Ensure the elements backing store isn't COW before we write into it.
        // Array literals share a COW FixedArray; writing back without copying
        // it first would corrupt every other invocation of the literal site.
        // elements_kind is always PACKED_SMI or PACKED_ELEMENTS here
        // (PACKED_DOUBLE bailed out above).
        DCHECK(IsSmiOrObjectElementsKind(elements_kind));
        GET_VALUE_OR_ABORT(writable_elements, BuildEnsureWritableFastElements(
                                                  receiver, writable_elements));

        // Copy-back: elements[k] = temp_array[k] for k in [0, length).
        // temp_array was already filtered on copy-in, so no undefined check.
        return BuildCopyLoop(temp_array, writable_elements,
                             /*check_undefined=*/false);
      },
      [&]() -> ReduceResult {
        // Slow path (length > kMaxInlineSortSize): call the unoptimised
        // builtin.
        // TODO(jgruber): When this reduction moves to MaglevGraphOptimizer, the
        // slow-path call to Array.prototype.sort will be re-reduced, causing
        // infinite recursion.  Add a disallow_speculation flag on
        // CallKnownJSFunction to prevent this.
        ValueNode* sort_fn_node = GetConstant(target);
        return BuildGenericCall(sort_fn_node, Call::TargetType::kJSFunction,
                                args);
      }));

  // Array.prototype.sort returns the sorted array (the receiver).
  return receiver;
}

ReduceResult MaglevGraphBuilder::EmitArrayPushSmiToObjectTransitions(
    ValueNode* receiver, ValueNode* receiver_map,
    base::Vector<const MapTransition> transitions) {
  ValueNode* current_map = receiver_map;
  PossibleMaps target_maps;
  bool any_map_is_unstable = false;
  for (const MapTransition& transition : transitions) {
    ZoneVector<compiler::MapRef> sources(zone());
    sources.push_back(transition.source);
    GET_VALUE_OR_ABORT(
        current_map, AddNewNode<TransitionElementsKind>(
                         {receiver, current_map}, sources, transition.target));
    target_maps.insert(transition.target, zone());
    if (transition.target.is_stable()) {
      broker()->dependencies()->DependOnStableMap(transition.target);
    } else {
      any_map_is_unstable = true;
    }
  }
  return SetJSArrayPossibleMaps(receiver, target_maps, any_map_is_unstable);
}

ReduceResult MaglevGraphBuilder::BuildArrayPushCheckOrTransitionSmi(
    MaglevSubGraphBuilder& sub_graph, ValueNode* receiver,
    ValueNode* receiver_map, CallArguments& args,
    base::Vector<ValueNode* const> pretagged_args,
    base::Vector<const MapTransition> transitions) {
  if (transitions.empty()) {
    // Fallback for non-initial Smi JSArray maps: we'll share the Object and
    // Smi storing loop, so insert CheckSmis before falling through to the
    // Object case.
    for (ValueNode*& arg : args) {
      RETURN_IF_ABORT(BuildCheckSmi(arg));
    }
    return ReduceResult::Done();
  }

  // Pushing a HeapNumber (and no non-Number) onto a Smi array transitions
  // it to Double elements, which this arm can't do. Only transition to
  // Object elements for non-Numbers and deopt on HeapNumbers.
  bool has_definitely_non_number = false;
  base::SmallVector<ValueNode*, 16> unknown_tagged_args;
  for (size_t i = 0; i < args.count(); ++i) {
    ValueNode* arg = !pretagged_args.empty() ? pretagged_args[i] : args[i];
    NodeType raw_type = GetType(arg);
    if (IsEmptyNodeType(raw_type)) {
      return reducer_.BuildAbort(AbortReason::kUnreachable);
    }
    if (has_definitely_non_number) continue;
    ValueNode* tagged_arg = arg;
    if (!tagged_arg->is_tagged()) {
      GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(tagged_arg));
    }
    NodeType arg_type = GetType(tagged_arg);
    if (IsEmptyNodeType(arg_type)) {
      return reducer_.BuildAbort(AbortReason::kUnreachable);
    }
    if (NodeTypeIs(arg_type, NodeType::kSmi)) {
      continue;
    }
    if (!NodeTypeCanBe(arg_type, NodeType::kNumber)) {
      has_definitely_non_number = true;
      continue;
    }
    unknown_tagged_args.push_back(tagged_arg);
  }

  if (has_definitely_non_number) {
    return EmitArrayPushSmiToObjectTransitions(receiver, receiver_map,
                                               transitions);
  }

  if (!unknown_tagged_args.empty()) {
    MaglevSubGraphBuilder::Label do_transition(
        &sub_graph, static_cast<int>(unknown_tagged_args.size()));
    MaglevSubGraphBuilder::Label done_smi(&sub_graph, 2);

    for (ValueNode* tagged_arg : unknown_tagged_args) {
      if (!NodeTypeCanBe(GetType(tagged_arg), NodeType::kHeapNumber)) {
        CHECK_NO_ABORT(
            sub_graph.GotoIfFalse<BranchIfSmi>(&do_transition, {tagged_arg}));
        continue;
      }
      MaglevSubGraphBuilder::Label is_smi(&sub_graph, 1);
      CHECK_NO_ABORT(sub_graph.GotoIfTrue<BranchIfSmi>(&is_smi, {tagged_arg}));
      ValueNode* map;
      GET_VALUE(map, BuildLoadMap(tagged_arg));
      CHECK_NO_ABORT(sub_graph.GotoIfFalse<BranchIfReferenceEqual>(
          &do_transition, {map, GetConstant(broker()->heap_number_map())}));
      USE(reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kNotASmi));
      sub_graph.Bind(&is_smi);
    }
    // All arguments are Smis; keep receiver's Smi elements kind.
    sub_graph.Goto(&done_smi);

    sub_graph.Bind(&do_transition);
    if (EmitArrayPushSmiToObjectTransitions(receiver, receiver_map, transitions)
            .IsDoneWithAbort()) {
      sub_graph.ReducePredecessorCount(&done_smi);
    } else {
      sub_graph.Goto(&done_smi);
    }

    sub_graph.Bind(&done_smi);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildArrayPushImpl(ElementsKind kind,
                                                    const ArrayPushContext& ctx,
                                                    CallArguments& args) {
  base::SmallVector<ValueNode*, 16> args_to_store;
  args_to_store.reserve(args.count());
  for (size_t i = 0; i < args.count(); ++i) {
    ValueNode* arg = (!ctx.pretagged_args.empty() && IsObjectElementsKind(kind))
                         ? ctx.pretagged_args[i]
                         : args[i];
    ValueNode* value;
    GET_VALUE_OR_ABORT(value, ConvertForStoring(arg, kind));
    args_to_store.push_back(value);

    // Storing to object kinds don't add conversions; no extra code will be
    // added to the smi case if it falls through the object case.
    DCHECK_IMPLIES(IsObjectElementsKind(kind), value == arg);
  }
  DCHECK_EQ(args_to_store.size(), args.count());

  // All inputs have the right type, we can now extend the array and write.
  ValueNode* writable_elements_array;
  GET_VALUE_OR_ABORT(writable_elements_array,
                     AddNewNode<MaybeGrowFastElements>(
                         {ctx.elements_array, ctx.receiver, ctx.last_index,
                          ctx.elements_array_length},
                         kind));
  // If {MaybeGrowFastElements} doesn't deopt, then we're guaranteed at
  // runtime that the new length fits in a Smi. {RecordType} can still abort
  // if {new_array_length} was reused via CSE with a conflicting type (making
  // this point unreachable).
  RETURN_IF_ABORT(reducer_.RecordType(ctx.new_array_length, NodeType::kSmi));
  ValueNode* new_array_length_smi;
  GET_VALUE_OR_ABORT(new_array_length_smi,
                     AddNewNode<UnsafeSmiTagInt32>({ctx.new_array_length}));
  RETURN_IF_ABORT(AddNewNode<StoreTaggedFieldNoWriteBarrier>(
      {ctx.receiver, new_array_length_smi},
      static_cast<int>(offsetof(JSArray, length_)), StoreTaggedMode::kDefault));

  for (int index = 0; index < static_cast<int>(args_to_store.size()); index++) {
    // The element is stored at index old_length + index; don't emit an
    // "old_length + 0" node for the first element.
    ValueNode* store_index = ctx.old_array_length;
    if (index != 0) {
      GET_VALUE_OR_ABORT(store_index,
                         AddNewNode<Int32Add>(
                             {ctx.old_array_length, GetInt32Constant(index)}));
    }

    ValueNode* value = args_to_store[index];

    // Do the store
    if (IsDoubleElementsKind(kind)) {
      RETURN_IF_ABORT(BuildStoreFixedDoubleArrayElement(
          kind, writable_elements_array, store_index, value));
    } else {
      DCHECK(IsSmiElementsKind(kind) || IsObjectElementsKind(kind));
      RETURN_IF_ABORT(BuildStoreFixedArrayElement(writable_elements_array,
                                                  store_index, value));
    }
  }
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayPrototypePush(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  // We can't reduce Function#call when there is no receiver function.
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    MAGLEV_FAIL(" to reduce Array.prototype.push - no receiver");
  }

  if (args.count() == 0) {
    MAGLEV_FAIL("  to reduce Array.prototype.push - no argument");
  }
  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  // If the map set is not found, then we don't know anything about the map of
  // the receiver, so bail.
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce Array.prototype.push - unknown receiver map");
  }

  // If the set of possible maps is empty, then there's no possible map for this
  // receiver, therefore this path is unreachable at runtime. We're unlikely to
  // ever hit this case, BuildCheckMaps should already unconditionally deopt,
  // but check it in case another checking operation fails to statically
  // unconditionally deopt.
  if (possible_maps->is_empty()) {
    // TODO(leszeks): Add an unreachable assert here.
    return ReduceResult::DoneWithAbort();
  }

  if (!broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.push - NoElementsProtector invalidated");
  }

  // Check that inlining resizing array builtins is supported and group maps
  // by elements kind.
  std::array<SmallZoneVector<compiler::MapRef, 2>, 3> map_kinds = {
      SmallZoneVector<compiler::MapRef, 2>(zone()),
      SmallZoneVector<compiler::MapRef, 2>(zone()),
      SmallZoneVector<compiler::MapRef, 2>(zone())};
  // Function to group maps by elements kind, ignoring packedness. Packedness
  // doesn't matter for push().
  // Kinds we care about are all paired in the first 6 values of ElementsKind,
  // so we can use integer division to truncate holeyness.
  auto elements_kind_to_index = [&](ElementsKind kind) {
    static_assert(kFastElementsKindCount <= 6);
    static_assert(kFastElementsKindPackedToHoley == 1);
    return static_cast<uint8_t>(kind) / 2;
  };
  auto index_to_elements_kind = [&](uint8_t kind_index) {
    return static_cast<ElementsKind>(kind_index * 2);
  };
  int unique_kind_count;
  if (!CanInlineArrayResizingBuiltin(broker(), *possible_maps, map_kinds,
                                     elements_kind_to_index, &unique_kind_count,
                                     false)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.push - Map doesn't support fast resizing");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  // If we have maps for both PACKED_SMI_ELEMENTS / HOLEY_SMI_ELEMENTS and
  // PACKED_ELEMENTS / HOLEY_ELEMENTS, we can make the smi case fallthrough to
  // the object case.
  int smi_index = elements_kind_to_index(PACKED_SMI_ELEMENTS);
  DCHECK_EQ(smi_index, elements_kind_to_index(HOLEY_SMI_ELEMENTS));
  int object_index = elements_kind_to_index(PACKED_ELEMENTS);
  DCHECK_EQ(object_index, elements_kind_to_index(HOLEY_ELEMENTS));
  int double_index = elements_kind_to_index(PACKED_DOUBLE_ELEMENTS);
  bool make_smi_fallthrough_to_object =
      !map_kinds[smi_index].empty() && !map_kinds[object_index].empty();

  // When falling through from Smi to Object elements, prefer transitioning
  // initial Smi JSArray maps in place (PACKED_SMI -> PACKED, HOLEY_SMI ->
  // HOLEY) when pushing non-Smi values instead of emitting an eager CheckSmi
  // deopt. An eager deopt permanently sets kDisallowSpeculation on the call
  // feedback slot, disabling inlined Array.prototype.push in both Maglev and
  // Turbolev.
  base::SmallVector<MapTransition, 2> smi_to_object_transitions;
  if (make_smi_fallthrough_to_object) {
    smi_to_object_transitions = CollectArrayPushSmiToObjectTransitions(
        broker(), base::VectorOf(map_kinds[smi_index]));
  }

  // If there is no Double arm and we can transition Smi -> Object in place,
  // pre-tag arguments once so the Smi arm's BranchIfSmi checks and the shared
  // Object store path operate on the exact same tagged ValueNodes.
  base::SmallVector<ValueNode*, 16> pretagged_args;
  if (!smi_to_object_transitions.empty() && map_kinds[double_index].empty()) {
    pretagged_args.reserve(args.count());
    for (ValueNode* arg : args) {
      ValueNode* tagged;
      GET_VALUE_OR_ABORT(tagged, GetTaggedValue(arg));
      pretagged_args.push_back(tagged);
    }
  }

  MaglevSubGraphBuilder sub_graph(this, 0);

  std::optional<MaglevSubGraphBuilder::Label> do_return;
  if ((!make_smi_fallthrough_to_object && unique_kind_count > 1) ||
      unique_kind_count > 2) {
    do_return.emplace(&sub_graph, unique_kind_count -
                                      (make_smi_fallthrough_to_object ? 1 : 0));
  }

  ValueNode* old_array_length_smi;
  GET_VALUE_OR_ABORT(old_array_length_smi,
                     GetSmiValue(BuildLoadJSArrayLength(receiver)));
  ValueNode* old_array_length;
  GET_VALUE_OR_ABORT(old_array_length,
                     AddNewNode<UnsafeSmiUntag>({old_array_length_smi}));
  // TODO(dmercadier): consider computing on Smis directly rather than untagging
  // and then retagging.
  ValueNode* new_array_length;
  GET_VALUE_OR_ABORT(new_array_length,
                     AddNewNode<Int32AddWithOverflow>(
                         {old_array_length,
                          GetInt32Constant(static_cast<int>(args.count()))}));

  // The last element will be stored at index old_length + count - 1, which
  // for the common single-argument push is just the old length.
  ValueNode* last_index = old_array_length;
  if (args.count() > 1) {
    GET_VALUE_OR_ABORT(last_index,
                       AddNewNode<Int32Decrement>({new_array_length}));
  }

  ValueNode* elements_array;
  GET_VALUE_OR_ABORT(elements_array, BuildLoadElements(receiver));
  ValueNode* elements_array_length = BuildLoadFixedArrayLength(elements_array);

  ArrayPushContext push_ctx{
      .receiver = receiver,
      .elements_array = elements_array,
      .elements_array_length = elements_array_length,
      .old_array_length = old_array_length,
      .new_array_length = new_array_length,
      .last_index = last_index,
      .pretagged_args = base::VectorOf(pretagged_args),
  };

  auto build_array_push = [&](ElementsKind kind, ValueNode* receiver_map) {
    // We first make sure that all inputs have the expected type, so that if we
    // need to deopt, we'll do so before writing anything to the array.
    if (make_smi_fallthrough_to_object && IsSmiElementsKind(kind)) {
      return BuildArrayPushCheckOrTransitionSmi(
          sub_graph, receiver, receiver_map, args, push_ctx.pretagged_args,
          base::VectorOf(smi_to_object_transitions));
    }
    return BuildArrayPushImpl(kind, push_ctx, args);
  };

  RETURN_IF_ABORT(BuildJSArrayBuiltinMapSwitchOnElementsKind(
      receiver, map_kinds, sub_graph, do_return, unique_kind_count,
      index_to_elements_kind, build_array_push,
      make_smi_fallthrough_to_object));

  if (do_return.has_value()) {
    sub_graph.Bind(&*do_return);
  }
  reducer_.RecordKnownProperty(receiver, broker()->length_string(),
                               new_array_length, PropertyConstness::kMutable,
                               compiler::AccessMode::kStore);
  return new_array_length;
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayPrototypePop(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  // We can't reduce Function#call when there is no receiver function.
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    MAGLEV_FAIL(" to reduce Array.prototype.pop - no receiver");
  }

  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  // If the map set is not found, then we don't know anything about the map of
  // the receiver, so bail.
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce Array.prototype.pop - unknown receiver map");
  }

  // If the set of possible maps is empty, then there's no possible map for this
  // receiver, therefore this path is unreachable at runtime. We're unlikely to
  // ever hit this case, BuildCheckMaps should already unconditionally deopt,
  // but check it in case another checking operation fails to statically
  // unconditionally deopt.
  if (possible_maps->is_empty()) {
    // TODO(leszeks): Add an unreachable assert here.
    return ReduceResult::DoneWithAbort();
  }

  if (!broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.pop - NoElementsProtector invalidated");
  }

  constexpr int max_kind_count = 4;
  std::array<SmallZoneVector<compiler::MapRef, 2>, max_kind_count> map_kinds = {
      SmallZoneVector<compiler::MapRef, 2>(zone()),
      SmallZoneVector<compiler::MapRef, 2>(zone()),
      SmallZoneVector<compiler::MapRef, 2>(zone()),
      SmallZoneVector<compiler::MapRef, 2>(zone())};
  // Smi and Object elements kinds are treated as identical for pop, so we can
  // group them together without differentiation.
  // ElementsKind is mapped to an index in the 4 element array using:
  //   - Bit 2 (Only set for double in the fast element range) is mapped to bit
  //   1)
  //   - Bit 0 (packedness)
  // The complete mapping:
  // +-------+----------------------------------------------+
  // | Index |    ElementsKinds                             |
  // +-------+----------------------------------------------+
  // |   0   |    PACKED_SMI_ELEMENTS and PACKED_ELEMENTS   |
  // |   1   |    HOLEY_SMI_ELEMENETS and HOLEY_ELEMENTS    |
  // |   2   |    PACKED_DOUBLE_ELEMENTS                    |
  // |   3   |    HOLEY_DOUBLE_ELEMENTS                     |
  // +-------+----------------------------------------------+
  auto elements_kind_to_index = [&](ElementsKind kind) {
    uint8_t kind_int = static_cast<uint8_t>(kind);
    uint8_t kind_index = ((kind_int & 0x4) >> 1) | (kind_int & 0x1);
    DCHECK_LT(kind_index, max_kind_count);
    return kind_index;
  };
  auto index_to_elements_kind = [&](uint8_t kind_index) {
    uint8_t kind_int;
    kind_int = ((kind_index & 0x2) << 1) | (kind_index & 0x1);
    return static_cast<ElementsKind>(kind_int);
  };

  int unique_kind_count;
  if (!CanInlineArrayResizingBuiltin(broker(), *possible_maps, map_kinds,
                                     elements_kind_to_index, &unique_kind_count,
                                     true)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.pop - Map doesn't support fast resizing");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  MaglevSubGraphBuilder sub_graph(this, 2);
  MaglevSubGraphBuilder::Variable var_value(0);
  MaglevSubGraphBuilder::Variable var_new_array_length(1);

  ValueNode* old_array_length_smi;
  GET_VALUE_OR_ABORT(old_array_length_smi,
                     GetSmiValue(BuildLoadJSArrayLength(receiver)));

  RETURN_IF_ABORT(sub_graph.WithFallback(
      {&var_value, &var_new_array_length},
      [&](MaglevSubGraphBuilder::Label* empty_array) -> ReduceResult {
        // If the array is empty, skip the pop and return undefined.
        RETURN_IF_ABORT(sub_graph.GotoIfTrue<BranchIfReferenceEqual>(
            empty_array, {old_array_length_smi, GetSmiConstant(0)}));

        ValueNode* elements_array;
        GET_VALUE_OR_ABORT(elements_array, BuildLoadElements(receiver));
        ValueNode* new_array_length_smi;
        GET_VALUE_OR_ABORT(
            new_array_length_smi,
            AddNewNode<CheckedSmiDecrement>({old_array_length_smi}));
        ValueNode* new_array_length;
        GET_VALUE_OR_ABORT(new_array_length,
                           AddNewNode<UnsafeSmiUntag>({new_array_length_smi}));
        sub_graph.set(var_new_array_length, new_array_length_smi);

        auto build_array_pop = [&](ElementsKind kind,
                                   ValueNode* /*receiver_map*/) {
          // Handle COW if needed.
          ValueNode* writable_elements_array;
          if (IsSmiOrObjectElementsKind(kind)) {
            GET_VALUE_OR_ABORT(
                writable_elements_array,
                BuildEnsureWritableFastElements(receiver, elements_array));
          } else {
            writable_elements_array = elements_array;
          }

          // Store new length.
          RETURN_IF_ABORT(AddNewNode<StoreTaggedFieldNoWriteBarrier>(
              {receiver, new_array_length_smi},
              static_cast<int>(offsetof(JSArray, length_)),
              StoreTaggedMode::kDefault, broker()->length_string()));

          // Load the value and store the hole in it's place.
          ValueNode* value;
          if (IsDoubleElementsKind(kind)) {
            GET_VALUE_OR_ABORT(
                value, BuildLoadFixedDoubleArrayElement(writable_elements_array,
                                                        new_array_length));
            RETURN_IF_ABORT(AddNewNode<StoreFixedDoubleArrayHole>(
                {writable_elements_array, new_array_length}));
          } else {
            DCHECK(IsSmiElementsKind(kind) || IsObjectElementsKind(kind));
            GET_VALUE_OR_ABORT(
                value, BuildLoadFixedArrayElement(writable_elements_array,
                                                  new_array_length));
            RETURN_IF_ABORT(BuildStoreFixedArrayElement(
                writable_elements_array, new_array_length,
                GetRootConstant(RootIndex::kTheHoleValue)));
          }

          if (IsHoleyElementsKind(kind)) {
            GET_VALUE_OR_ABORT(value,
                               AddNewNode<ConvertHoleToUndefined>({value}));
          }
          sub_graph.set(var_value, value);
          return ReduceResult::Done();
        };

        std::optional<MaglevSubGraphBuilder::Label> do_return;
        if (unique_kind_count > 1) {
          do_return.emplace(
              &sub_graph, unique_kind_count,
              std::initializer_list<MaglevSubGraphBuilder::Variable*>{
                  &var_value, &var_new_array_length});
        }
        RETURN_IF_ABORT(BuildJSArrayBuiltinMapSwitchOnElementsKind(
            receiver, map_kinds, sub_graph, do_return, unique_kind_count,
            index_to_elements_kind, build_array_pop));
        if (do_return.has_value()) {
          RETURN_IF_ABORT(sub_graph.TrimPredecessorsAndBind(&*do_return));
        }
        return ReduceResult::Done();
      },
      [&]() -> ReduceResult {
        sub_graph.set(var_new_array_length, GetSmiConstant(0));
        sub_graph.set(var_value, GetRootConstant(RootIndex::kUndefinedValue));
        return ReduceResult::Done();
      }));

  reducer_.RecordKnownProperty(
      receiver, broker()->length_string(), sub_graph.get(var_new_array_length),
      PropertyConstness::kMutable, compiler::AccessMode::kStore);
  return sub_graph.get(var_value);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayPrototypeShift(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    MAGLEV_FAIL(" to reduce Array.prototype.shift - no receiver");
  }

  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL(" to reduce Array.prototype.shift - unknown receiver map");
  }
  if (possible_maps->is_empty()) {
    return ReduceResult::DoneWithAbort();
  }

  bool has_smi = false;
  bool has_object = false;
  bool has_double = false;
  bool has_holey = false;
  for (compiler::MapRef map : *possible_maps) {
    if (!map.supports_fast_array_resize(broker())) {
      MAGLEV_FAIL(
          " to reduce Array.prototype.shift - Map doesn't support fast resize");
    }
    ElementsKind kind = map.elements_kind();
    has_holey |= IsHoleyElementsKind(kind);
    if (IsDoubleElementsKind(kind)) {
      has_double = true;
    } else if (IsSmiElementsKind(kind)) {
      has_smi = true;
    } else {
      DCHECK(IsObjectElementsKind(kind));
      has_object = true;
    }
  }

  if (has_double && (has_smi || has_object)) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.shift - mixed double and tagged elements");
  }

  // Only holey arrays can return a hole as the shifted element.
  if (has_holey && !broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL(
        " to reduce Array.prototype.shift - NoElementsProtector invalidated");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  if (has_double) {
    return BuildCallBuiltin<Builtin::kFastArrayShiftDouble>({receiver});
  } else if (has_object) {
    return BuildCallBuiltin<Builtin::kFastArrayShiftObject>({receiver});
  } else {
    return BuildCallBuiltin<Builtin::kFastArrayShiftSmi>({receiver});
  }
}

MaybeReduceResult
MaglevGraphBuilder::TryReduceForInObjectPrototypeHasOwnProperty(
    CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }

  // We can constant-fold the {receiver.hasOwnProperty(name)} builtin call to
  // the {True} node in this case:

  //   for (name in receiver) {
  //     if (receiver.hasOwnProperty(name)) {
  //        ...
  //     }
  //   }

  if (args.count() != 1 || args[0] != current_for_in_state.key) {
    return {};
  }
  ValueNode* receiver = args.receiver();
  if (receiver == current_for_in_state.receiver) {
    if (current_for_in_state.receiver_needs_map_check) {
      ValueNode* receiver_map;
      GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(receiver));
      RETURN_IF_ABORT(AddNewNode<CheckDynamicValue>(
          {receiver_map, current_for_in_state.cache_type},
          DeoptimizeReason::kWrongMapDynamic));
      current_for_in_state.receiver_needs_map_check = false;
    }
    return GetRootConstant(RootIndex::kTrueValue);
  }

  // We can also optimize for this case below:

  // receiver(is a heap constant with fast map)
  //  ^
  //  |    object(all keys are enumerable)
  //  |      ^
  //  |      |
  //  |   JSForInNext
  //  |      ^
  //  +----+ |
  //       | |
  //  JSCall[hasOwnProperty]

  // We can replace the {JSCall} with several internalized string
  // comparisons.

  std::optional<MapInference> map_inference;
  compiler::OptionalMapRef maybe_receiver_map;
  compiler::OptionalHeapObjectRef receiver_ref =
      TryGetConstant<HeapObject>(receiver);
  if (receiver_ref.has_value()) {
    compiler::HeapObjectRef receiver_object = receiver_ref.value();
    compiler::MapRef receiver_map = receiver_object.map(broker());
    maybe_receiver_map = receiver_map;
  } else {
    map_inference.emplace(this, receiver);
    std::optional<PossibleMaps> possible_maps =
        map_inference->TryGetPossibleMaps();
    if (possible_maps.has_value() && possible_maps->size() == 1) {
      compiler::MapRef receiver_map = *(possible_maps->begin());
      maybe_receiver_map = receiver_map;
    }
  }
  if (!maybe_receiver_map.has_value()) return {};

  compiler::MapRef receiver_map = maybe_receiver_map.value();
  InstanceType instance_type = receiver_map.instance_type();
  int const nof = receiver_map.NumberOfOwnDescriptors();
  // We set a heuristic value to limit the compare instructions number.
  if (nof > 4 || IsSpecialReceiverInstanceType(instance_type) ||
      receiver_map.is_dictionary_map()) {
    return {};
  }

  if (map_inference.has_value()) {
    RETURN_IF_ABORT(map_inference->InsertMapChecks(zone()));
  }

  RETURN_IF_ABORT(BuildCheckMaps(receiver, base::VectorOf({receiver_map})));
  ValueNode* key;
  GET_VALUE_OR_ABORT(key, GetTaggedValue(args[0]));
  //  Replace builtin call with several internalized string comparisons.
  MaglevSubGraphBuilder sub_graph(this, 1);
  MaglevSubGraphBuilder::Variable var_result(0);
  MaglevSubGraphBuilder::Label done(
      &sub_graph, nof + 1,
      std::initializer_list<MaglevSubGraphBuilder::Variable*>{&var_result});
  const compiler::DescriptorArrayRef descriptor_array =
      receiver_map.instance_descriptors(broker());
  for (InternalIndex key_index : InternalIndex::Range(nof)) {
    compiler::NameRef receiver_key =
        descriptor_array.GetPropertyKey(broker(), key_index);
    ValueNode* lhs = GetConstant(receiver_key);
    sub_graph.set(var_result, GetRootConstant(RootIndex::kTrueValue));
    CHECK_NO_ABORT(
        sub_graph.GotoIfTrue<BranchIfReferenceEqual>(&done, {lhs, key}));
  }
  sub_graph.set(var_result, GetRootConstant(RootIndex::kFalseValue));
  sub_graph.Goto(&done);
  sub_graph.Bind(&done);
  return sub_graph.get(var_result);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceObjectPrototypeHasOwnProperty(
    compiler::JSFunctionRef target, CallArguments& args) {
  RETURN_IF_DONE(TryReduceForInObjectPrototypeHasOwnProperty(args));

  if (IsTdzHoleConstant(args.receiver())) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  ValueNode* key = GetValueOrUndefined(args[0]);
  return BuildCallBuiltinWithTaggedInputs<Builtin::kHasOwnProperty>(
      {receiver, key});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceGetProto(ValueNode* object) {
  // Like TurboFan, we only use fresh maps here.
  MapInference inference(this, object, MapInference::kOnlyFresh);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    return {};
  }
  if (possible_maps->is_empty()) {
    return ReduceResult::DoneWithAbort();
  }
  auto it = possible_maps->begin();
  compiler::MapRef map = *it;
  if (IsSpecialReceiverInstanceType(map.instance_type())) {
    return {};
  }
  DCHECK(!map.IsPrimitiveMap() && map.IsJSReceiverMap());
  compiler::HeapObjectRef proto = map.prototype(broker());
  ++it;
  for (; it != possible_maps->end(); ++it) {
    map = *it;
    if (IsSpecialReceiverInstanceType(map.instance_type()) ||
        !proto.equals(map.prototype(broker()))) {
      return {};
    }
    DCHECK(!map.IsPrimitiveMap() && map.IsJSReceiverMap());
  }
  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));
  return GetConstant(proto);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceObjectPrototypeGetProto(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() != 0) return {};
  if (!args.receiver()) return {};
  return TryReduceGetProto(args.receiver());
}

MaybeReduceResult MaglevGraphBuilder::TryReduceObjectGetPrototypeOf(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() != 1) return {};
  return TryReduceGetProto(args[0]);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceReflectGetPrototypeOf(
    compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceObjectGetPrototypeOf(target, args);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceReflectGet(
    compiler::JSFunctionRef target_function, CallArguments& args) {
  if (args.count() != 2 && args.count() != 3) return {};

  ValueNode* target = args[0];
  ValueNode* key = args[1];

  return Select(
      [&](BranchBuilder& builder) {
        return BuildBranchIfJSReceiver(builder, target);
      },
      [&]() -> ReduceResult {
        if (args.count() == 3) {
          ValueNode* receiver = args[2];
          ValueNode* on_non_existent =
              GetSmiConstant(static_cast<int>(OnNonExistent::kReturnUndefined));
          return BuildCallBuiltinWithTaggedInputs<
              Builtin::kGetPropertyWithReceiver>(
              {target, key, receiver, on_non_existent});
        } else {
          return BuildCallBuiltinWithTaggedInputs<Builtin::kGetProperty>(
              {target, key});
        }
      },
      [&]() -> ReduceResult {
        ValueNode* message_id = GetSmiConstant(
            static_cast<int>(MessageTemplate::kCalledOnNonObject));
        ValueNode* method_name = GetRootConstant(RootIndex::kReflectGet_string);
        return BuildCallRuntime(Runtime::kThrowTypeError,
                                {message_id, method_name});
      });
}

MaybeReduceResult MaglevGraphBuilder::TryReduceReflectHas(
    compiler::JSFunctionRef target_function, CallArguments& args) {
  if (args.count() != 2) return {};

  ValueNode* target = args[0];
  ValueNode* key = args[1];

  return Select(
      [&](BranchBuilder& builder) {
        return BuildBranchIfJSReceiver(builder, target);
      },
      [&]() -> ReduceResult {
        return BuildCallBuiltinWithTaggedInputs<
            Builtin::kKeyedHasIC_Megamorphic>({target, key});
      },
      [&]() -> ReduceResult {
        ValueNode* message_id = GetSmiConstant(
            static_cast<int>(MessageTemplate::kCalledOnNonObject));
        ValueNode* method_name = GetRootConstant(RootIndex::kReflectHas_string);
        return BuildCallRuntime(Runtime::kThrowTypeError,
                                {message_id, method_name});
      });
}

MaybeReduceResult MaglevGraphBuilder::TryReduceReflectApply(
    compiler::JSFunctionRef builtin, CallArguments& args) {
  ValueNode* target =
      args.count() > 0 ? args[0] : GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* this_argument =
      args.count() > 1 ? args[1] : GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* arguments_list =
      args.count() > 2 ? args[2] : GetRootConstant(RootIndex::kUndefinedValue);

  CallArguments new_args(ConvertReceiverMode::kAny,
                         {this_argument, arguments_list},
                         CallArguments::kWithArrayLike);
  return ReduceCallWithArrayLike(target, new_args,
                                 current_speculation_feedback());
}

MaybeReduceResult MaglevGraphBuilder::TryReduceNumberParseInt(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  if (args.count() != 1) {
    if (RootConstant* root_cst = args[1]->TryCast<RootConstant>()) {
      if (root_cst->index() != RootIndex::kUndefinedValue) {
        return {};
      }
    } else if (SmiConstant* smi_cst = args[1]->TryCast<SmiConstant>()) {
      if (smi_cst->value().value() != 10 && smi_cst->value().value() != 0) {
        return {};
      }
    } else {
      return {};
    }
  }

  ValueNode* arg = args[0];

  switch (arg->value_representation()) {
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kIntPtr:
      return arg;
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      switch (CheckTypes(arg, {NodeType::kSmi})) {
        case NodeType::kNone:
          return reducer_.BuildAbort(AbortReason::kUnreachable);
        case NodeType::kSmi:
          return arg;
        default:
          // TODO(verwaest): Support actually parsing strings, converting
          // doubles to ints, ...
          return {};
      }
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kHoleyFloat64:
      return {};
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayConstructor(
    compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceConstructArrayConstructor(target, GetConstant(target), args);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceBooleanConstructor(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kFalseValue);
  }

  return reducer_.BuildToBoolean(args[0]);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceStringConstructor(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kempty_string);
  }

  return BuildToString(args[0], ToString::kConvertSymbol);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceBuiltin(
    compiler::JSFunctionRef target, compiler::SharedFunctionInfoRef shared,
    CallArguments& args, const compiler::FeedbackSource& feedback_source) {
  if (V8_UNLIKELY(v8_flags.maglev_disable_builtin_reducers)) return {};
  if (target.native_context(broker()) != broker()->target_native_context()) {
    return {};
  }
  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known function
    // directly if arguments list is an array.
    return {};
  }
  SaveCallSpeculationScope speculate(this, feedback_source);
  if (!shared.HasBuiltinId()) return {};
  TRACE("  ! Trying to reduce builtin " << Builtins::name(shared.builtin_id()));
  // First try the builtins that have been migrated to MaglevReducer.
  RETURN_IF_DONE(reducer_.TryReduceBuiltin(shared.builtin_id(), GetContext(),
                                           target, args, feedback_source));
  // Then fall back to the builtins that are only reduced in the graph builder.
  switch (shared.builtin_id()) {
#define CASE(Name, ...)  \
  case Builtin::k##Name: \
    return TryReduce##Name(target, args);
    MAGLEV_GRAPH_BUILDER_REDUCED_BUILTINS(CASE)
#undef CASE
    default:
      // TODO(v8:7700): Inline more builtins.
      return {};
  }
}

ReduceResult MaglevGraphBuilder::GetConvertReceiver(
    compiler::SharedFunctionInfoRef shared, const CallArguments& args) {
  return reducer().GetConvertReceiver(shared, args.receiver(),
                                      args.receiver_mode());
}

std::pair<ReduceResult, base::Vector<ValueNode*>>
MaglevGraphBuilder::GetArgumentsAsArrayOfValueNodes(
    compiler::SharedFunctionInfoRef shared, const CallArguments& args) {
  // TODO(victorgomes): Investigate if we can avoid this copy.
  int arg_count = static_cast<int>(args.count());
  auto arguments = zone()->AllocateVector<ValueNode*>(arg_count + 1);
  if (IsTdzHoleConstant(args.receiver())) {
    arguments[0] = args.receiver();
  } else {
    ReduceResult result = GetConvertReceiver(shared, args);
    if (result.IsDoneWithAbort()) {
      return std::make_pair(ReduceResult::DoneWithAbort(), arguments);
    }
    GET_VALUE(arguments[0], result.value());
  }
  for (int i = 0; i < arg_count; i++) {
    arguments[i + 1] = args[i];
  }
  return std::make_pair(ReduceResult::Done(), arguments);
}

template <typename CallNode, typename... Args>
ReduceResult MaglevGraphBuilder::AddNewCallNode(const CallArguments& args,
                                                Args&&... extra_args) {
  size_t input_count = args.count_with_receiver() + CallNode::kFixedInputCount;
  return AddNewNode<CallNode>(
      input_count,
      [&](CallNode* call) {
        int arg_index = 0;
        ValueNode* tagged_receiver;
        GET_VALUE_OR_ABORT(
            tagged_receiver,
            GetTaggedValue(GetValueOrUndefined(args.receiver())));
        call->set_arg(arg_index++, tagged_receiver);
        for (size_t i = 0; i < args.count(); ++i) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
          call->set_arg(arg_index++, tagged_arg);
        }
        return ReduceResult::Done();
      },
      std::forward<Args>(extra_args)...);
}

ReduceResult MaglevGraphBuilder::BuildGenericCall(
    ValueNode* target, Call::TargetType target_type, const CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  ValueNode* tagged_target;
  GET_VALUE_OR_ABORT(tagged_target, GetTaggedValue(target));
  ValueNode* context;
  GET_VALUE(context, GetTaggedValue(GetContext()));
  switch (args.mode()) {
    case CallArguments::kDefault:
      return AddNewCallNode<Call>(args, args.receiver_mode(), target_type,
                                  tagged_target, context, feedback_source);
    case CallArguments::kWithSpread:
      DCHECK_EQ(args.receiver_mode(), ConvertReceiverMode::kAny);
      return AddNewCallNode<CallWithSpread>(args, tagged_target, context);
    case CallArguments::kWithArrayLike:
      DCHECK_EQ(args.receiver_mode(), ConvertReceiverMode::kAny);
      // We don't use AddNewCallNode here, because the number of required
      // arguments is known statically.
      return AddNewNode<CallWithArrayLike>(
          {target, GetValueOrUndefined(args.receiver()), args[0],
           GetContext()});
  }
  UNREACHABLE();
}

MaybeReduceResult MaglevGraphBuilder::BuildCallSelf(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    compiler::SharedFunctionInfoRef shared, CallArguments& args) {
  if (IsTdzHoleConstant(args.receiver())) {
    return {};
  }
  ValueNode* receiver;
  GET_VALUE_OR_ABORT(receiver, GetConvertReceiver(shared, args));
  size_t input_count = args.count() + CallSelf::kFixedInputCount;
  graph()->set_has_recursive_calls(true);
  DCHECK_EQ(
      compilation_unit_->info()->toplevel_compilation_unit()->parameter_count(),
      shared.internal_formal_parameter_count_with_receiver_deprecated());
  ValueNode* tagged_function;
  GET_VALUE_OR_ABORT(tagged_function, GetTaggedValue(function));
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(context));
  ValueNode* tagged_receiver;
  GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(receiver));
  ValueNode* tagged_new_target;
  GET_VALUE(tagged_new_target, GetTaggedValue(new_target));
  return AddNewNode<CallSelf>(
      input_count,
      [&](CallSelf* call) {
        for (int i = 0; i < static_cast<int>(args.count()); i++) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
          call->set_arg(i, tagged_arg);
        }
        return ReduceResult::Done();
      },
      compilation_unit_->info()->toplevel_compilation_unit()->parameter_count(),
      tagged_function, tagged_context, tagged_receiver, tagged_new_target);
}

bool MaglevGraphBuilder::TargetIsCurrentCompilingUnit(
    compiler::JSFunctionRef target) {
  if (compilation_unit_->info()->specialize_to_function_context() &&
      !target.object().equals(compilation_unit_->info()->toplevel_function())) {
    return false;
  }
  MaglevCompilationUnit* toplevel =
      compilation_unit_->info()->toplevel_compilation_unit();
  return target.raw_feedback_cell(broker()).equals(toplevel->feedback_cell()) &&
         target.shared(broker()).equals(toplevel->shared_function_info());
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCallForApiFunction(
    compiler::FunctionTemplateInfoRef api_callback,
    compiler::OptionalSharedFunctionInfoRef maybe_shared, CallArguments& args) {
  if (IsTdzHoleConstant(args.receiver())) {
    // The receiver may be tdz_hole when inlining construct_as_builtin or
    // derived constructors.
    // TODO(jgruber): Support this case.
    return {};
  }
  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known function
    // directly if arguments list is an array.
    return {};
  }
  // Check if the function has an associated C++ code to execute.
  compiler::OptionalObjectRef maybe_callback_data =
      api_callback.callback_data(broker());
  if (!maybe_callback_data.has_value()) {
    // TODO(ishell): consider generating "return undefined" for empty function
    // instead of failing.
    return {};
  }

  size_t input_count = args.count() + CallKnownApiFunction::kFixedInputCount;
  ValueNode* receiver;
  if (maybe_shared.has_value()) {
    GET_VALUE_OR_ABORT(receiver,
                       GetConvertReceiver(maybe_shared.value(), args));
  } else {
    receiver = args.receiver();
    CHECK_NOT_NULL(receiver);
  }

  CallKnownApiFunction::Mode mode =
      broker()->dependencies()->DependOnNoProfilingProtector()
          ? (flags_.is_inline_api_calls_enabled
                 ? CallKnownApiFunction::kNoProfilingInlined
                 : CallKnownApiFunction::kNoProfiling)
          : CallKnownApiFunction::kGeneric;

  ValueNode* tagged_receiver;
  GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(receiver));
  return AddNewNode<CallKnownApiFunction>(
      input_count,
      [&](CallKnownApiFunction* call) {
        for (int i = 0; i < static_cast<int>(args.count()); i++) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
          call->set_arg(i, tagged_arg);
        }
        return ReduceResult::Done();
      },
      mode, api_callback, tagged_receiver);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildCallKnownApiFunction(
    compiler::JSFunctionRef function, compiler::SharedFunctionInfoRef shared,
    CallArguments& args) {
  compiler::OptionalFunctionTemplateInfoRef maybe_function_template_info =
      shared.function_template_info(broker());
  if (!maybe_function_template_info.has_value()) {
    // Not an Api function.
    return {};
  }

  if (IsTdzHoleConstant(args.receiver())) {
    // Not supported by CallFunctionTemplate.
    return {};
  }

  // See if we can optimize this API call.
  compiler::FunctionTemplateInfoRef function_template_info =
      maybe_function_template_info.value();

  compiler::HolderLookupResult api_holder;
  if (function_template_info.accept_any_receiver() &&
      function_template_info.is_signature_undefined(broker())) {
    // We might be able to optimize the API call depending on the
    // {function_template_info}.
    // If the API function accepts any kind of {receiver}, we only need to
    // ensure that the {receiver} is actually a JSReceiver at this point,
    // and also pass that as the {holder}. There are two independent bits
    // here:
    //
    //  a. When the "accept any receiver" bit is set, it means we don't
    //     need to perform access checks, even if the {receiver}'s map
    //     has the "needs access check" bit set.
    //  b. When the {function_template_info} has no signature, we don't
    //     need to do the compatible receiver check, since all receivers
    //     are considered compatible at that point, and the {receiver}
    //     will be pass as the {holder}.

    api_holder =
        compiler::HolderLookupResult{CallOptimization::kHolderIsReceiver};
  } else if (args.receiver()) {
    // Try to infer API holder from the known aspects of the {receiver}.
    // TryInferApiHolderValue may emit map checks that abort graph building; in
    // that case we must not emit further nodes.
    auto maybe_holder =
        TryInferApiHolderValue(function_template_info, args.receiver());
    if (!maybe_holder) return ReduceResult::DoneWithAbort();
    api_holder = *maybe_holder;
  }

  switch (api_holder.lookup) {
    case CallOptimization::kHolderIsReceiver:
    case CallOptimization::kHolderFound:
      return TryReduceCallForApiFunction(function_template_info, shared, args);

    case CallOptimization::kHolderNotFound:
      break;
  }

  // We don't have enough information to eliminate the access check
  // and/or the compatible receiver check, so use the generic builtin
  // that does those checks dynamically. This is still significantly
  // faster than the generic call sequence.
  Builtin builtin_name;
  // TODO(ishell): create no-profiling versions of kCallFunctionTemplate
  // builtins and use them here based on DependOnNoProfilingProtector()
  // dependency state.
  if (function_template_info.accept_any_receiver()) {
    DCHECK(!function_template_info.is_signature_undefined(broker()));
    builtin_name = Builtin::kCallFunctionTemplate_CheckCompatibleReceiver;
  } else if (function_template_info.is_signature_undefined(broker())) {
    builtin_name = Builtin::kCallFunctionTemplate_CheckAccess;
  } else {
    builtin_name =
        Builtin::kCallFunctionTemplate_CheckAccessAndCompatibleReceiver;
  }

  // The CallFunctionTemplate builtin requires the {receiver} to be
  // an actual JSReceiver, so make sure we do the proper conversion
  // first if necessary.
  ValueNode* receiver;
  GET_VALUE_OR_ABORT(receiver, GetConvertReceiver(shared, args));
  int kContext = 1;
  int kFunctionTemplateInfo = 1;
  int kArgc = 1;
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(GetContext()));
  return AddNewNode<CallBuiltin>(
      kFunctionTemplateInfo + kArgc + kContext + args.count_with_receiver(),
      [&](CallBuiltin* call_builtin) {
        int arg_index = 0;
        call_builtin->set_arg(arg_index++, GetConstant(function_template_info));
        call_builtin->set_arg(
            arg_index++,
            GetInt32Constant(JSParameterCount(static_cast<int>(args.count()))));

        ValueNode* tagged_receiver;
        GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(receiver));
        call_builtin->set_arg(arg_index++, tagged_receiver);
        for (int i = 0; i < static_cast<int>(args.count()); i++) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
          call_builtin->set_arg(arg_index++, tagged_arg);
        }
        return ReduceResult::Done();
      },
      builtin_name, tagged_context);
}

bool MaglevGraphBuilder::IsTdzHoleConstant(ValueNode* node) {
  return reducer().IsTdzHoleConstant(node);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildCallKnownJSFunction(
    compiler::JSFunctionRef function, ValueNode* new_target,
    CallArguments& args, const compiler::FeedbackSource& feedback_source) {
  // Don't inline CallFunction stub across native contexts.
  if (function.native_context(broker()) != broker()->target_native_context()) {
    return {};
  }
  compiler::SharedFunctionInfoRef shared = function.shared(broker());
  RETURN_IF_DONE(TryBuildCallKnownApiFunction(function, shared, args));

  ValueNode* closure = GetConstant(function);
  compiler::ContextRef context = function.context(broker());
  ValueNode* context_node = GetConstant(context);
  if (V8_UNLIKELY(MaglevIsTopTier()) &&
      TargetIsCurrentCompilingUnit(function) && !graph_->is_osr()) {
    DCHECK(!shared.HasBuiltinId());
    RETURN_IF_DONE(
        BuildCallSelf(context_node, closure, new_target, shared, args));
  }
  return TryBuildCallKnownJSFunction(
      context_node, closure, new_target, function.dispatch_handle(), shared,
      function.raw_feedback_cell(broker()), args, feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildCallKnownJSFunction(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  ValueNode* receiver = args.receiver();
  if (!IsTdzHoleConstant(receiver)) {
    // The receiver may be tdz_hole when inlining derived constructors and
    // construct_as_builtin constructors. Only insert conversions when that is
    // not the case.
    GET_VALUE_OR_ABORT(receiver, GetConvertReceiver(shared, args));
  }
  ValueNode* tagged_function;
  GET_VALUE_OR_ABORT(tagged_function, GetTaggedValue(function));
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(context));
  ValueNode* tagged_receiver;
  GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(receiver));
  ValueNode* tagged_new_target;
  GET_VALUE(tagged_new_target, GetTaggedValue(new_target));

  // Builtins reducible by MaglevReducer get a CallKnownBuiltin marker node so
  // the optimizer can attempt reduction post-inlining (builder-only builtins
  // cannot be reduced there and would carry an unused EagerDeoptInfo). If
  // reduction never fires, the node codegens as a normal JS builtin call (same
  // as the builtin branch of CallKnownJSFunction). Wasm wrappers don't have a
  // Builtin id so they never take this path.
  if (shared.HasBuiltinId() && IsReducibleBuiltin(shared.builtin_id())) {
    size_t input_count = args.count() + CallKnownBuiltin::kFixedInputCount;
    return AddNewNode<CallKnownBuiltin>(
        input_count,
        [&](CallKnownBuiltin* call) {
          for (int i = 0; i < static_cast<int>(args.count()); i++) {
            ValueNode* tagged_arg;
            GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
            call->set_arg(i, tagged_arg);
          }
          return ReduceResult::Done();
        },
        shared.builtin_id(), dispatch_handle, shared, tagged_function,
        tagged_context, tagged_receiver, tagged_new_target, feedback_source);
  }

  return reducer().BuildCallKnownJSFunction(
      dispatch_handle, shared, tagged_function, tagged_context, tagged_receiver,
      tagged_new_target, static_cast<int>(args.count()),
      [&](int i) { return GetTaggedValue(args[i]); }, feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildCallKnownJSFunction(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    base::Vector<ValueNode*> arguments) {
  DCHECK_GT(arguments.size(), 0);
  constexpr int kSkipReceiver = 1;
  int argcount_without_receiver =
      static_cast<int>(arguments.size()) - kSkipReceiver;
  ValueNode* tagged_function;
  GET_VALUE_OR_ABORT(tagged_function, GetTaggedValue(function));
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(context));
  ValueNode* tagged_receiver;
  GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(arguments[0]));
  ValueNode* tagged_new_target;
  GET_VALUE(tagged_new_target, GetTaggedValue(new_target));
  return reducer().BuildCallKnownJSFunction(
      dispatch_handle, shared, tagged_function, tagged_context, tagged_receiver,
      tagged_new_target, argcount_without_receiver,
      [&](int i) { return GetTaggedValue(arguments[i + kSkipReceiver]); },
      compiler::FeedbackSource{});
}

MaybeReduceResult MaglevGraphBuilder::TryBuildCallKnownJSFunction(
    ValueNode* context, ValueNode* function, ValueNode* new_target,
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  if (args.mode() == CallArguments::kDefault &&
      shared.object()->CanOnlyAccessFixedFormalParameters()) {
    // Truncate args when they are unreachable. Note that `parameter_count`
    // includes the receiver slot, while `args.count()` does not.
    size_t parameter_count = static_cast<size_t>(
        local_isolate_->js_dispatch_table().GetParameterCount(dispatch_handle)
        - kJSArgcReceiverSlots);
    size_t arg_count = args.count();
    if (arg_count > parameter_count) {
      args.ResizeDefaultArguments(parameter_count);
      arg_count = parameter_count;
    }
    // Now replace remaining unused parameters.
    uint32_t unused_parameters = shared.object()->unused_parameter_bits();
    for (size_t i = 0; unused_parameters != 0 && i < arg_count; ++i) {
      if (unused_parameters & uint32_t{0x1}) {
        args.begin()[i] = GetRootConstant(RootIndex::kOptimizedOut);
      }
      unused_parameters >>= 1;
    }
  }
  if (v8_flags.maglev_inlining) {
    RETURN_IF_DONE(TryBuildInlineCall(context, function, new_target,
                                      dispatch_handle, shared, feedback_cell,
                                      args, feedback_source));
  }
  return BuildCallKnownJSFunction(context, function, new_target,
                                  dispatch_handle, shared, feedback_cell, args,
                                  feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildCheckValueByReference(
    ValueNode* node, compiler::HeapObjectRef ref, DeoptimizeReason reason) {
  return reducer_.BuildCheckValueByReference(GetContext(), node, ref, reason);
}

ReduceResult MaglevGraphBuilder::BuildCheckNumericalValueOrByReference(
    ValueNode* node, compiler::ObjectRef ref, DeoptimizeReason reason) {
  if (ref.IsHeapObject() && !ref.IsHeapNumber()) {
    return BuildCheckValueByReference(node, ref.AsHeapObject(), reason);
  }
  return BuildCheckNumericalValue(node, ref, reason);
}

ReduceResult MaglevGraphBuilder::BuildCheckInternalizedStringValueOrByReference(
    ValueNode* node, compiler::HeapObjectRef ref, DeoptimizeReason reason) {
  if (ref.IsInternalizedString()) {
    compiler::InternalizedStringRef expected_string =
        ref.AsInternalizedString();
    compiler::JSHeapBroker* b = broker();
    compiler::OptionalHeapObjectRef expected_primitive;
    NodeType allowed_type = NodeType::kString;

    if (expected_string.equals(b->undefined_string())) {
      expected_primitive = b->undefined_value();
      allowed_type = UnionType(allowed_type, NodeType::kUndefined);
    } else if (expected_string.equals(b->null_string())) {
      expected_primitive = b->null_value();
      allowed_type = UnionType(allowed_type, NodeType::kNull);
    } else if (expected_string.equals(b->true_string())) {
      expected_primitive = b->true_value();
      allowed_type = UnionType(allowed_type, NodeType::kBoolean);
    } else if (expected_string.equals(b->false_string())) {
      expected_primitive = b->false_value();
      allowed_type = UnionType(allowed_type, NodeType::kBoolean);
    }

    if (compiler::OptionalHeapObjectRef constant =
            TryGetConstant<HeapObject>(node)) {
      if (expected_primitive.has_value() &&
          constant->equals(*expected_primitive)) {
        return ReduceResult::Done();
      }
      // The constant may be a ThinString referring to the expected string.
      if (constant->IsString() &&
          constant->AsString().UnpackIfThin(broker()).equals(expected_string)) {
        return ReduceResult::Done();
      }
      // Otherwise it will definitely fail the BuildCheckValueByReference below
      // and deopt.
    } else {
      if (IntersectType(GetType(node), allowed_type) == NodeType::kNone) {
        return reducer_.EmitUnconditionalDeopt(reason);
      }

      if (expected_primitive.has_value()) {
        ReduceResult select_result = Select(
            [&](BranchBuilder& builder) {
              ValueNode* primitive_const = GetConstant(*expected_primitive);
              return BuildBranchIfReferenceEqual(builder, node,
                                                 primitive_const);
            },
            [&]() -> ReduceResult {
              // It is the primitive, we can just bypass the check.
              return node;
            },
            [&]() -> ReduceResult {
              // It is not the primitive, we must do the string check.
              RETURN_IF_ABORT(AddNewNode<CheckValueEqualsString>(
                  {node}, expected_string, reason));
              return node;
            });
        RETURN_IF_ABORT(select_result);
        return ReduceResult::Done();
      } else {
        RETURN_IF_ABORT(AddNewNode<CheckValueEqualsString>(
            {node}, expected_string, reason));
        reducer_.SetKnownValue(node, ref, NodeType::kString);
        return ReduceResult::Done();
      }
    }
  }
  return BuildCheckValueByReference(node, ref, reason);
}

ReduceResult MaglevGraphBuilder::BuildCheckNumericalValue(
    ValueNode* node, compiler::ObjectRef ref, DeoptimizeReason reason) {
  DCHECK(ref.IsSmi() || ref.IsHeapNumber());
  if (ref.IsSmi()) {
    int ref_value = ref.AsSmi();

    if (std::optional<int32_t> cst = TryGetInt32Constant(node)) {
      if (cst.value() == ref_value) {
        return ReduceResult::Done();
      } else {
        return reducer_.EmitUnconditionalDeopt(reason);
      }
    }

    if (TryGetFloat64Constant(node, NodeType::kNumber)) {
      // This a non-smi float64 constant ==> deopting.
      return reducer_.EmitUnconditionalDeopt(reason);
    }

    if (!NodeTypeCanBe(GetType(node), NodeType::kSmi)) {
      return reducer_.EmitUnconditionalDeopt(reason);
    }
    RETURN_IF_ABORT(
        AddNewNode<CheckValueEqualsInt32>({node}, ref_value, reason));
  } else {
    DCHECK(ref.IsHeapNumber());
    Float64 ref_value = Float64::FromBits(ref.AsHeapNumber().value_as_bits());

    if (std::optional<Float64> cst =
            TryGetFloat64Constant(node, NodeType::kNumber)) {
      if (cst->is_nan() && ref_value.is_nan()) {
        return ReduceResult::Done();
      }
      // For non-NaN values, we need to make sure to distinguish 0 and -0.
      if (cst->get_scalar() == ref_value.get_scalar() &&
          std::signbit(cst->get_scalar()) ==
              std::signbit(ref_value.get_scalar())) {
        return ReduceResult::Done();
      }

      return reducer_.EmitUnconditionalDeopt(reason);
    }

    if (!NodeTypeCanBe(GetType(node), NodeType::kHeapNumber)) {
      return reducer_.EmitUnconditionalDeopt(reason);
    }
    RETURN_IF_ABORT(
        AddNewNode<CheckFloat64SameValue>({node}, ref_value, reason));
  }

  reducer_.SetKnownValue(node, ref, NodeType::kNumber);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildConvertHoleToUndefined(ValueNode* node) {
  RETURN_IF_DONE(reducer_.TryFoldConvertHoleToUndefined(node));
  return AddNewNode<ConvertHoleToUndefined>({node});
}

ReduceResult MaglevGraphBuilder::BuildCheckNotHole(ValueNode* node) {
  RETURN_IF_DONE(reducer_.TryFoldCheckNotHole(node));
  return AddNewNode<CheckNotHole>({node});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCallForConstant(
    compiler::JSFunctionRef target, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known function
    // directly if arguments list is an array.
    return {};
  }
  compiler::SharedFunctionInfoRef shared = target.shared(broker());
  ValueNode* target_node = GetConstant(target);
  if (IsClassConstructor(shared.kind())) {
    // If we have a class constructor, we should raise an exception.
    return reducer_.EmitThrow(Throw::kThrowConstructorNonCallableError,
                              target_node);
  }
  DCHECK(target.map(broker()).IsCallableJSFunctionMap());
  // Do not reduce calls to functions with break points.
  if (!shared.HasBreakInfo(broker())) {
    RETURN_IF_DONE(TryReduceBuiltin(target, shared, args, feedback_source));
    RETURN_IF_DONE(TryBuildCallKnownJSFunction(
        target, GetRootConstant(RootIndex::kUndefinedValue), args,
        feedback_source));
  }
  return BuildGenericCall(target_node, Call::TargetType::kJSFunction, args,
                          feedback_source);
}

std::optional<compiler::HolderLookupResult>
MaglevGraphBuilder::TryInferApiHolderValue(
    compiler::FunctionTemplateInfoRef function_template_info,
    ValueNode* receiver) {
  const compiler::HolderLookupResult not_found;

  MapInference inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    // No info about receiver, can't infer API holder.
    return not_found;
  }
  DCHECK(!possible_maps->is_empty());
  compiler::MapRef first_receiver_map = possible_maps->at(0);

  // See if we can constant-fold the compatible receiver checks.
  compiler::HolderLookupResult api_holder =
      function_template_info.LookupHolderOfExpectedType(broker(),
                                                        first_receiver_map);
  if (api_holder.lookup == CallOptimization::kHolderNotFound) {
    // Can't infer API holder.
    return not_found;
  }

  // Check that all {receiver_maps} are actually JSReceiver maps and
  // that the {function_template_info} accepts them without access
  // checks (even if "access check needed" is set for {receiver}).
  //
  // API holder might be a receivers's hidden prototype (i.e. the receiver is
  // a global proxy), so in this case the map check or stability dependency on
  // the receiver guard us from detaching a global object from global proxy.
  CHECK(first_receiver_map.IsJSReceiverMap());
  CHECK(!first_receiver_map.is_access_check_needed() ||
        function_template_info.accept_any_receiver());

  for (compiler::MapRef receiver_map : *possible_maps) {
    compiler::HolderLookupResult holder_i =
        function_template_info.LookupHolderOfExpectedType(broker(),
                                                          receiver_map);

    if (api_holder.lookup != holder_i.lookup) {
      // Different API holders, dynamic lookup is required.
      return not_found;
    }
    DCHECK(holder_i.lookup == CallOptimization::kHolderFound ||
           holder_i.lookup == CallOptimization::kHolderIsReceiver);
    if (holder_i.lookup == CallOptimization::kHolderFound) {
      DCHECK(api_holder.holder.has_value() && holder_i.holder.has_value());
      if (!api_holder.holder->equals(*holder_i.holder)) {
        // Different API holders, dynamic lookup is required.
        return not_found;
      }
    }

    CHECK(receiver_map.IsJSReceiverMap());
    CHECK(!receiver_map.is_access_check_needed() ||
          function_template_info.accept_any_receiver());
  }

  // If we infer the holder, we rely on the map. InsertMapChecks can abort, in
  // which case we must not continue building nodes -- signal abort via nullopt.
  if (inference.InsertMapChecks(zone()).IsDoneWithAbort()) {
    return std::nullopt;
  }

  return api_holder;
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCallForTarget(
    ValueNode* target_node, compiler::JSFunctionRef target, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  RETURN_IF_ABORT(BuildCheckValueByReference(
      target_node, target, DeoptimizeReason::kWrongCallTarget));
  return TryReduceCallForConstant(target, args, feedback_source);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCallForNewClosure(
    ValueNode* target_node, ValueNode* target_context,
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known function
    // directly if arguments list is an array.
    return {};
  }
  if (IsClassConstructor(shared.kind())) {
    // If we have a class constructor, we should raise an exception.
    return reducer_.EmitThrow(Throw::kThrowConstructorNonCallableError,
                              target_node);
  }
  // Do not reduce calls to functions with break points.
  if (!shared.HasBreakInfo(broker())) {
    RETURN_IF_DONE(TryBuildCallKnownJSFunction(
        target_context, target_node,
        GetRootConstant(RootIndex::kUndefinedValue), dispatch_handle, shared,
        feedback_cell, args, feedback_source));
  }
  return BuildGenericCall(target_node, Call::TargetType::kJSFunction, args,
                          feedback_source);
}

MaybeReduceResult
MaglevGraphBuilder::TryReduceFunctionPrototypeApplyCallWithReceiver(
    compiler::OptionalJSFunctionRef maybe_receiver, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  if (args.mode() != CallArguments::kDefault) return {};

  ValueNode* function = GetValueOrUndefined(args.receiver());
  if (maybe_receiver.has_value()) {
    RETURN_IF_ABORT(BuildCheckValueByReference(
        function, maybe_receiver.value(), DeoptimizeReason::kWrongCallTarget));
    function = GetConstant(maybe_receiver.value());
  }

  SaveCallSpeculationScope saved(this);
  if (args.count() == 0) {
    CallArguments empty_args(ConvertReceiverMode::kNullOrUndefined);
    return ReduceCall(function, empty_args, feedback_source);
  }
  auto build_call_only_with_new_receiver = [&] {
    CallArguments new_args(ConvertReceiverMode::kAny, {args[0]});
    return ReduceCall(function, new_args, feedback_source);
  };
  if (args.count() == 1 || args[1]->IsNullValue() ||
      args[1]->IsUndefinedValue()) {
    return build_call_only_with_new_receiver();
  }
  auto build_call_with_array_like = [&] {
    CallArguments new_args(ConvertReceiverMode::kAny, {args[0], args[1]},
                           CallArguments::kWithArrayLike);
    return ReduceCallWithArrayLike(function, new_args, feedback_source);
  };
  if (!known_node_aspects().MayBeNullOrUndefined(broker(), args[1])) {
    return build_call_with_array_like();
  }
  return Select(
      [&](BranchBuilder& builder) {
        return reducer_.BuildBranchIfUndefinedOrNull(builder, args[1]);
      },
      build_call_only_with_new_receiver, build_call_with_array_like);
}

ReduceResult MaglevGraphBuilder::BuildCallWithFeedback(
    ValueNode* target_node, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForCall(feedback_source);
  if (processed_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForCall);
  }

  DCHECK_EQ(processed_feedback.kind(), compiler::ProcessedFeedback::kCall);
  const compiler::CallFeedback& call_feedback = processed_feedback.AsCall();

  if (call_feedback.target().has_value()) {
    if (call_feedback.target()->IsJSFunction()) {
      CallFeedbackContent content = call_feedback.call_feedback_content();
      compiler::JSFunctionRef feedback_target =
          call_feedback.target()->AsJSFunction();
      if (content == CallFeedbackContent::kReceiver) {
        compiler::NativeContextRef native_context =
            broker()->target_native_context();
        compiler::JSFunctionRef apply_function =
            native_context.function_prototype_apply(broker());
        if (compiler::OptionalHeapObjectRef target_constant =
                TryGetConstant<HeapObject>(target_node);
            !target_constant.has_value() ||
            target_constant->equals(apply_function)) {
          RETURN_IF_ABORT(BuildCheckValueByReference(
              target_node, apply_function, DeoptimizeReason::kWrongCallTarget));
          PROCESS_AND_RETURN_IF_DONE(
              TryReduceFunctionPrototypeApplyCallWithReceiver(
                  feedback_target, args, feedback_source),
              SetAccumulator);
        }
      } else {
        DCHECK_EQ(CallFeedbackContent::kTarget, content);
        RETURN_IF_ABORT(BuildCheckValueByReference(
            target_node, feedback_target, DeoptimizeReason::kWrongCallTarget));
      }
    } else if (call_feedback.target()->IsFeedbackCell() &&
               args.mode() == CallArguments::kDefault) {
      DCHECK_EQ(CallFeedbackContent::kTarget,
                call_feedback.call_feedback_content());
      compiler::FeedbackCellRef feedback_cell =
          call_feedback.target()->AsFeedbackCell();
      compiler::OptionalSharedFunctionInfoRef shared =
          feedback_cell.shared_function_info(broker());
      if (shared.has_value() && !shared->HasBreakInfo(broker())) {
        RETURN_IF_ABORT(BuildCheckJSFunction(target_node));
        ValueNode* target_feedback_cell;
        GET_VALUE_OR_ABORT(target_feedback_cell,
                           BuildLoadJSFunctionFeedbackCell(target_node));
        RETURN_IF_ABORT(
            BuildCheckValueByReference(target_feedback_cell, feedback_cell,
                                       DeoptimizeReason::kWrongFeedbackCell));
        if (IsClassConstructor(shared->kind())) {
          // If we have a class constructor, we should raise an exception.
          return reducer_.EmitThrow(Throw::kThrowConstructorNonCallableError,
                                    target_node);
        }
        ValueNode* context;
        GET_VALUE_OR_ABORT(context, BuildLoadJSFunctionContext(target_node));
        PROCESS_AND_RETURN_IF_DONE(
            TryBuildCallKnownJSFunction(
                context, target_node,
                GetRootConstant(RootIndex::kUndefinedValue),
                feedback_cell.dispatch_handle(), shared.value(), feedback_cell,
                args, feedback_source),
            SetAccumulator);
        UNREACHABLE();
      }
    }
  }
  PROCESS_AND_RETURN_IF_DONE(ReduceCall(target_node, args, feedback_source),
                             SetAccumulator);
  UNREACHABLE();
}

template <typename CallNode, typename... Args>
ReduceResult MaglevGraphBuilder::BuildCallForwardArgumentsElements(
    ValueNode* target_node, CallArguments& args, ArgumentsElements* elements,
    Args&&... extra_arg) {
  Call::TargetType target_type = Call::TargetType::kAny;
  if (compiler::OptionalJSFunctionRef maybe_constant =
          TryGetConstant<JSFunction>(target_node)) {
    compiler::SharedFunctionInfoRef shared = maybe_constant->shared(broker());
    if (!IsClassConstructor(shared.kind())) {
      target_type = Call::TargetType::kJSFunction;
    }
  }
  int start_index = 0;
  if (elements->create_arguments_type() ==
      CreateArgumentsType::kRestParameter) {
    start_index = elements->formal_parameter_count();
  }
  ValueNode* tagged_target;
  GET_VALUE_OR_ABORT(tagged_target, GetTaggedValue(target_node));
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(GetContext()));
  return AddNewCallNode<CallNode>(args, tagged_target,
                                  std::forward<Args>(extra_arg)...,
                                  tagged_context, start_index, target_type);
}

std::optional<base::SmallVector<ValueNode*, 8>>
MaglevGraphBuilder::TryExtractArgumentsFromElements(
    VirtualObject* arguments_object, const CallArguments& args,
    size_t num_args_to_copy) {
  constexpr size_t kMaxArityForOptimizedSpread = 32;

  auto build_arguments = [&](int32_t capacity, auto get_element_at)
      -> std::optional<base::SmallVector<ValueNode*, 8>> {
    ValueNode* length_node =
        arguments_object->get(JSStrictArgumentsObject::kLengthOffset);
    std::optional<int32_t> maybe_length = TryGetInt32Constant(length_node);
    if (!maybe_length.has_value() || *maybe_length < 0 ||
        *maybe_length > capacity) {
      return {};
    }
    int32_t length = *maybe_length;

    if (num_args_to_copy + static_cast<size_t>(length) >
        kMaxArityForOptimizedSpread) {
      return {};
    }

    bool has_hole = false;
    base::SmallVector<ValueNode*, 8> arg_list;
    const bool has_receiver =
        args.receiver_mode() != ConvertReceiverMode::kNullOrUndefined;
    arg_list.reserve((has_receiver ? 1 : 0) + num_args_to_copy + length);
    if (has_receiver) {
      DCHECK_NOT_NULL(args.receiver());
      arg_list.push_back(args.receiver());
    }
    for (size_t i = 0; i < num_args_to_copy; i++) {
      arg_list.push_back(args[i]);
    }
    for (int32_t i = 0; i < length; i++) {
      std::optional<ValueNode*> element = get_element_at(i, has_hole);
      if (!element.has_value()) {
        return {};
      }
      arg_list.push_back(*element);
    }
    if (has_hole) {
      if (!broker()->dependencies()->DependOnNoElementsProtector()) {
        return {};
      }
    }
    return arg_list;
  };

  ValueNode* elements_value =
      arguments_object->get(offsetof(JSObject, elements_));

  if (auto* root_constant = elements_value->TryCast<RootConstant>()) {
    if (root_constant->index() != RootIndex::kEmptyFixedArray) {
      return {};
    }
    return build_arguments(
        0, [](int32_t, bool&) -> std::optional<ValueNode*> { UNREACHABLE(); });
  }

  if (auto* constant_value = elements_value->TryCast<HeapConstant>()) {
    if (constant_value->object().IsFixedArray()) {
      compiler::FixedArrayRef elements =
          constant_value->object().AsFixedArray();
      return build_arguments(
          elements.length(),
          [&](int32_t i, bool& has_hole) -> std::optional<ValueNode*> {
            const auto element =
                elements.TryGet(broker(), static_cast<uint32_t>(i));
            if (!element.has_value()) {
              return {};
            }
            if (element->IsTheHole()) {
              has_hole = true;
              return GetRootConstant(RootIndex::kUndefinedValue);
            }
            return GetConstant(element.value());
          });
    }
    if (constant_value->object().IsFixedDoubleArray()) {
      compiler::FixedDoubleArrayRef elements =
          constant_value->object().AsFixedDoubleArray();
      return build_arguments(
          elements.length(),
          [&](int32_t i, bool& has_hole) -> std::optional<ValueNode*> {
            Float64 value = elements.GetFromImmutableFixedDoubleArray(i);
            if (value.is_hole_nan()) {
              has_hole = true;
              return GetRootConstant(RootIndex::kUndefinedValue);
            }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
            if (value.is_undefined_nan()) {
              return GetRootConstant(RootIndex::kUndefinedValue);
            }
#endif
            return GetFloat64Constant(value);
          });
    }
    return {};
  }

  if (auto* inlined_allocation = elements_value->TryCast<Allocation>()) {
    VirtualObject* elements = inlined_allocation->object();
    ValueNode* elements_length_node =
        elements->get(offsetof(FixedArray, length_));
    std::optional<int32_t> maybe_elements_length =
        TryGetInt32Constant(elements_length_node);
    if (!maybe_elements_length.has_value() || *maybe_elements_length < 0) {
      return {};
    }
    int32_t capacity = *maybe_elements_length;
    if (elements->map()->IsFixedArrayMap()) {
      return build_arguments(
          capacity,
          [&](int32_t i, bool& has_hole) -> std::optional<ValueNode*> {
            ValueNode* el = elements->get(FixedArray::OffsetOfElementAt(i));
            if (auto* cst = el->TryCast<RootConstant>()) {
              if (cst->index() == RootIndex::kTheHoleValue) {
                has_hole = true;
                el = GetRootConstant(RootIndex::kUndefinedValue);
              }
            }
            return el;
          });
    }
    if (elements->map()->IsFixedDoubleArrayMap()) {
      return build_arguments(
          capacity,
          [&](int32_t i, bool& has_hole) -> std::optional<ValueNode*> {
            ValueNode* el =
                elements->get(FixedDoubleArray::OffsetOfElementAt(i));
            if (auto* holey_cst = el->TryCast<HoleyFloat64Constant>()) {
              if (holey_cst->value().is_hole_nan()) {
                has_hole = true;
                el = GetRootConstant(RootIndex::kUndefinedValue);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
              } else if (holey_cst->value().is_undefined_nan()) {
                el = GetRootConstant(RootIndex::kUndefinedValue);
#endif
              }
            } else if (el->is_holey_float64()) {
              return {};
            }
            return el;
          });
    }
    return {};
  }

  return {};
}

namespace {
bool IsSloppyMappedArgumentsObject(compiler::JSHeapBroker* broker,
                                   compiler::MapRef map) {
  return broker->target_native_context()
      .fast_aliased_arguments_map(broker)
      .equals(map);
}

#ifdef DEBUG
bool HasUnmutatedArgumentsOrRestLength(VirtualObject* arguments_object) {
  ValueNode* length =
      arguments_object->get(JSStrictArgumentsObject::kLengthOffset);
  return length->Is<ArgumentsLength>() || length->Is<RestLength>();
}
#endif
}  // namespace

ReduceResult MaglevGraphBuilder::ReduceCallWithArrayLikeForArgumentsObject(
    ValueNode* target_node, CallArguments& args,
    VirtualObject* arguments_object,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kWithArrayLike);
  DCHECK(arguments_object->map()->IsJSArgumentsObjectMap() ||
         arguments_object->map()->IsJSArrayMap());
  ValueNode* elements_value =
      arguments_object->get(offsetof(JSObject, elements_));
  if (ArgumentsElements* arguments_elements =
          elements_value->TryCast<ArgumentsElements>()) {
    DCHECK(HasUnmutatedArgumentsOrRestLength(arguments_object));
    args.PopArrayLikeArgument();
    return BuildCallForwardArgumentsElements<CallForwardVarargs>(
        target_node, args, arguments_elements);
  }

  std::optional<base::SmallVector<ValueNode*, 8>> arg_list =
      TryExtractArgumentsFromElements(arguments_object, args, args.count() - 1);
  if (!arg_list.has_value()) {
    // On fallthrough, create a generic call.
    return BuildGenericCall(target_node, Call::TargetType::kAny, args,
                            feedback_source);
  }

  CallArguments new_args(ConvertReceiverMode::kAny, std::move(*arg_list));
  return ReduceCall(target_node, new_args, feedback_source);
}

MaybeReduceResult
MaglevGraphBuilder::TryReduceConstructWithSpreadForArgumentsObject(
    ValueNode* target, ValueNode* new_target, CallArguments& args,
    VirtualObject* arguments_object,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kWithSpread);
  DCHECK(arguments_object->map()->IsJSArgumentsObjectMap() ||
         arguments_object->map()->IsJSArrayMap());

  ValueNode* elements_value =
      arguments_object->get(offsetof(JSObject, elements_));
  if (auto* arguments_elements = elements_value->TryCast<ArgumentsElements>()) {
    DCHECK(HasUnmutatedArgumentsOrRestLength(arguments_object));
    if (!broker()->dependencies()->DependOnArrayIteratorProtector()) {
      return {};
    }
    args.PopSpread();
    ValueNode* tagged_new_target;
    GET_VALUE_OR_ABORT(tagged_new_target, GetTaggedValue(new_target));
    return BuildCallForwardArgumentsElements<ConstructForwardVarargs>(
        target, args, arguments_elements, tagged_new_target);
  }

  std::optional<base::SmallVector<ValueNode*, 8>> arg_list =
      TryExtractArgumentsFromElements(arguments_object, args, args.count() - 1);
  if (!arg_list.has_value()) {
    return {};
  }

  if (!broker()->dependencies()->DependOnArrayIteratorProtector()) {
    return {};
  }

  CallArguments new_args(ConvertReceiverMode::kNullOrUndefined,
                         std::move(*arg_list));
  return BuildConstruct(target, new_target, new_args, feedback_source);
}

Allocation* MaglevGraphBuilder::TryGetNonEscapingAllocation(ValueNode* node) {
  if (!node->Is<Allocation>()) {
    return nullptr;
  }
  Allocation* alloc = node->Cast<Allocation>();
  if (IsInsideLoop() && (!is_loop_effect_tracking() ||
                         !loop_effects_->allocations.contains(alloc))) {
    return nullptr;
  }
  if (IsEscaping(alloc)) {
    return nullptr;
  }
  return alloc;
}

std::optional<VirtualObject*>
MaglevGraphBuilder::TryGetNonEscapingArgumentsOrArray(ValueNode* value) {
  Allocation* alloc = TryGetNonEscapingAllocation(value);
  if (!alloc) {
    return {};
  }

  VirtualObject* object = alloc->object();
  if (!object->has_static_map()) {
    return {};
  }
  compiler::MapRef map = *object->map();
  // TODO(victorgomes): We can loosen the IsSloppyMappedArgumentsObject
  // requirement if there are no stores to the mapped arguments.
  const bool is_unmapped_arguments =
      map.IsJSArgumentsObjectMap() &&
      !IsSloppyMappedArgumentsObject(broker(), map);
  if (!map.IsJSArrayMap() && !is_unmapped_arguments) {
    return {};
  }

  ValueNode* elements = object->get(offsetof(JSObject, elements_));
  if (auto* arguments_elements = elements->TryCast<ArgumentsElements>()) {
    if (ArgumentsElementsMaybeMutated(alloc, arguments_elements)) {
      return {};
    }
  }

  if (is_unmapped_arguments) {
    return object;
  }
  if (!map.supports_fast_array_iteration(broker())) {
    return {};
  }
  // Object is the rest parameter.
  if (elements->Is<ArgumentsElements>()) {
    return object;
  }
  if (TryGetNonEscapingAllocation(elements)) {
    return object;
  }
  if (elements->Is<RootConstant>() || elements->Is<HeapConstant>()) {
    return object;
  }
  return {};
}

bool MaglevGraphBuilder::ArgumentsElementsMaybeMutated(
    Allocation* allocation, ArgumentsElements* elements) {
  // Argument forwarding reads the caller's stack rather than this backing
  // store. The mutation mark only covers stores emitted so far.
  // A store later in bytecode order can only be observed here inside a loop.
  // The allocation must then have been created since the loop header.
  DCHECK(!IsInsideLoop() || (is_loop_effect_tracking() &&
                             loop_effects_->allocations.contains(allocation)));
  // A store in a callee inlined after graph building requires passing the
  // allocation to the pending call, making it escape here.
  DCHECK(!IsEscaping(allocation));
  return elements->maybe_mutated();
}

ReduceResult MaglevGraphBuilder::ReduceCallWithArrayLike(
    ValueNode* target_node, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kWithArrayLike);

  if (std::optional<VirtualObject*> arguments_object =
          TryGetNonEscapingArgumentsOrArray(args.array_like_argument())) {
    RETURN_IF_DONE(ReduceCallWithArrayLikeForArgumentsObject(
        target_node, args, *arguments_object, feedback_source));
  }

  // On fallthrough, create a generic call.
  return BuildGenericCall(target_node, Call::TargetType::kAny, args,
                          feedback_source);
}

ReduceResult MaglevGraphBuilder::ReduceCallWithSpread(
    ValueNode* target_node, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kWithSpread);

  if (std::optional<VirtualObject*> arguments_object =
          TryGetNonEscapingArgumentsOrArray(args.spread())) {
    MaybeReduceResult result = TryReduceCallWithSpreadForArgumentsObject(
        target_node, args, *arguments_object, feedback_source);
    RETURN_IF_DONE(result);
  }

  // On fallthrough, create a generic call.
  return BuildGenericCall(target_node, Call::TargetType::kAny, args,
                          feedback_source);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceCallWithSpreadForArgumentsObject(
    ValueNode* target_node, CallArguments& args,
    VirtualObject* arguments_object,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.mode(), CallArguments::kWithSpread);
  DCHECK_NOT_NULL(arguments_object);
  DCHECK(arguments_object->map()->IsJSArgumentsObjectMap() ||
         arguments_object->map()->IsJSArrayMap());

  auto* elements_value = arguments_object->get(offsetof(JSObject, elements_));
  if (auto* arguments_elements = elements_value->TryCast<ArgumentsElements>()) {
    DCHECK(HasUnmutatedArgumentsOrRestLength(arguments_object));
    if (!broker()->dependencies()->DependOnArrayIteratorProtector()) {
      return {};
    }
    args.PopSpread();
    return BuildCallForwardArgumentsElements<CallForwardVarargs>(
        target_node, args, arguments_elements);
  }

  std::optional<base::SmallVector<ValueNode*, 8>> arg_list =
      TryExtractArgumentsFromElements(arguments_object, args, args.count() - 1);
  if (!arg_list.has_value()) {
    return {};
  }

  if (!broker()->dependencies()->DependOnArrayIteratorProtector()) {
    return {};
  }

  CallArguments new_args(ConvertReceiverMode::kAny, std::move(*arg_list));
  return ReduceCall(target_node, new_args, feedback_source);
}

ReduceResult MaglevGraphBuilder::ReduceCall(
    ValueNode* target_node, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  if (broker()->StackHasOverflowed()) {
    return BuildGenericCall(target_node, Call::TargetType::kAny, args,
                            feedback_source);
  }
  if (args.mode() == CallArguments::kWithArrayLike) {
    return ReduceCallWithArrayLike(target_node, args, feedback_source);
  }
  if (args.mode() == CallArguments::kWithSpread) {
    return ReduceCallWithSpread(target_node, args, feedback_source);
  }
  if (compiler::OptionalJSFunctionRef maybe_constant =
          TryGetConstant<JSFunction>(target_node)) {
    MaybeReduceResult result = TryReduceCallForTarget(
        target_node, maybe_constant.value(), args, feedback_source);
    RETURN_IF_DONE(result);
  }

  // If the implementation here becomes more complex, we could probably
  // deduplicate the code for FastCreateClosure and CreateClosure by using
  // templates or giving them a shared base class.
  if (Allocation* alloc = target_node->TryCast<Allocation>();
      alloc != nullptr &&
      alloc->object()->object_type() == vobj::ObjectType::kJSFunction) {
    const VirtualObject* vobj = alloc->object();
    compiler::FeedbackCellRef feedback_cell = vobj->feedback_cell(broker());
    MaybeReduceResult result = TryReduceCallForNewClosure(
        alloc, vobj->context(), feedback_cell.dispatch_handle(),
        vobj->shared_function_info(broker()), feedback_cell, args,
        feedback_source);
    RETURN_IF_DONE(result);
  } else if (FastCreateClosure* fast_create_closure =
                 target_node->TryCast<FastCreateClosure>()) {
    MaybeReduceResult result = TryReduceCallForNewClosure(
        fast_create_closure, fast_create_closure->ContextInput().node(),
        fast_create_closure->feedback_cell().dispatch_handle(),
        fast_create_closure->shared_function_info(),
        fast_create_closure->feedback_cell(), args, feedback_source);
    RETURN_IF_DONE(result);
  } else if (CreateClosure* create_closure =
                 target_node->TryCast<CreateClosure>()) {
    MaybeReduceResult result = TryReduceCallForNewClosure(
        create_closure, create_closure->ContextInput().node(),
        create_closure->feedback_cell().dispatch_handle(),
        create_closure->shared_function_info(), create_closure->feedback_cell(),
        args, feedback_source);
    RETURN_IF_DONE(result);
  }

  // On fallthrough, create a generic call.
  return BuildGenericCall(target_node, Call::TargetType::kAny, args,
                          feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildCallFromRegisterList(
    ConvertReceiverMode receiver_mode) {
  ValueNode* target = LoadRegister(0);
  interpreter::RegisterList reg_list = iterator_.GetRegisterListOperand(1);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source(feedback(), slot);
  CallArguments args(receiver_mode, reg_list, current_interpreter_frame_);
  return BuildCallWithFeedback(target, args, feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildCallFromRegisters(
    int arg_count, ConvertReceiverMode receiver_mode) {
  ValueNode* target = LoadRegister(0);
  const int receiver_count =
      (receiver_mode == ConvertReceiverMode::kNullOrUndefined) ? 0 : 1;
  const int reg_count = arg_count + receiver_count;
  FeedbackSlot slot = GetSlotOperand(reg_count + 1);
  compiler::FeedbackSource feedback_source(feedback(), slot);
  switch (reg_count) {
    case 0: {
      DCHECK_EQ(receiver_mode, ConvertReceiverMode::kNullOrUndefined);
      CallArguments args(receiver_mode);
      return BuildCallWithFeedback(target, args, feedback_source);
    }
    case 1: {
      CallArguments args(receiver_mode, {LoadRegister(1)});
      return BuildCallWithFeedback(target, args, feedback_source);
    }
    case 2: {
      CallArguments args(receiver_mode, {LoadRegister(1), LoadRegister(2)});
      return BuildCallWithFeedback(target, args, feedback_source);
    }
    case 3: {
      CallArguments args(receiver_mode,
                         {LoadRegister(1), LoadRegister(2), LoadRegister(3)});
      return BuildCallWithFeedback(target, args, feedback_source);
    }
    default:
      UNREACHABLE();
  }
}

ReduceResult MaglevGraphBuilder::VisitCallAnyReceiver() {
  return BuildCallFromRegisterList(ConvertReceiverMode::kAny);
}
ReduceResult MaglevGraphBuilder::VisitCallProperty() {
  return BuildCallFromRegisterList(ConvertReceiverMode::kNotNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallProperty0() {
  return BuildCallFromRegisters(0, ConvertReceiverMode::kNotNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallProperty1() {
  return BuildCallFromRegisters(1, ConvertReceiverMode::kNotNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallProperty2() {
  return BuildCallFromRegisters(2, ConvertReceiverMode::kNotNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallUndefinedReceiver() {
  return BuildCallFromRegisterList(ConvertReceiverMode::kNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallUndefinedReceiver0() {
  return BuildCallFromRegisters(0, ConvertReceiverMode::kNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallUndefinedReceiver1() {
  return BuildCallFromRegisters(1, ConvertReceiverMode::kNullOrUndefined);
}
ReduceResult MaglevGraphBuilder::VisitCallUndefinedReceiver2() {
  return BuildCallFromRegisters(2, ConvertReceiverMode::kNullOrUndefined);
}

ReduceResult MaglevGraphBuilder::VisitCallWithSpread() {
  ValueNode* function = LoadRegister(0);
  interpreter::RegisterList reglist = iterator_.GetRegisterListOperand(1);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source(feedback(), slot);
  CallArguments args(ConvertReceiverMode::kAny, reglist,
                     current_interpreter_frame_, CallArguments::kWithSpread);
  return BuildCallWithFeedback(function, args, feedback_source);
}

ReduceResult MaglevGraphBuilder::VisitCallRuntime() {
  Runtime::FunctionId function_id = iterator_.GetRuntimeIdOperand(0);
  interpreter::RegisterList args = iterator_.GetRegisterListOperand(1);

  switch (function_id) {
    case Runtime::kMajorGCForCompilerTesting:
      RETURN_IF_ABORT(AddNewNode<MajorGCForCompilerTesting>({}));
      SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
      return ReduceResult::Done();
    case Runtime::kTurbofanStaticAssert:
      if (!is_turbolev()) break;
      RETURN_IF_ABORT(AddNewNode<TurbofanStaticAssert>(
          {current_interpreter_frame_.get(args[0])}));
      SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
      return ReduceResult::Done();
    case Runtime::kAssertPeeled:
      if (!is_turbolev()) break;
      RETURN_IF_ABORT(AddNewNode<AssertPeeled>({}, true));
      SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
      return ReduceResult::Done();
    case Runtime::kAssertNotPeeled:
      if (!is_turbolev()) break;
      RETURN_IF_ABORT(AddNewNode<AssertPeeled>({}, false));
      SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
      return ReduceResult::Done();
    case Runtime::kAssertEscapeAnalysisElided:
      if (!is_turbolev()) break;
      RETURN_IF_ABORT(AddNewNode<AssertEscapeAnalysisElided>(
          {current_interpreter_frame_.get(args[0])}));
      SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
      return ReduceResult::Done();
    default:
      break;
  }

  ValueNode* context = GetContext();
  size_t input_count = args.register_count() + CallRuntime::kFixedInputCount;
  CallRuntime* call_runtime;
  GET_VALUE_OR_ABORT(call_runtime,
                     AddNewNode<CallRuntime>(
                         input_count,
                         [&](CallRuntime* call_runtime) {
                           for (int i = 0; i < args.register_count(); ++i) {
                             ValueNode* tagged_arg;
                             GET_VALUE_OR_ABORT(tagged_arg,
                                                GetTaggedValue(args[i]));
                             call_runtime->set_arg(i, tagged_arg);
                           }
                           return ReduceResult::Done();
                         },
                         function_id, context));
  SetAccumulator(call_runtime);
  if (function_id == Runtime::kNewFunctionContext) {
    accumulator_scope_info_ = GetCurrentScopeInfo().Push(
        compilation_unit_->shared_function_info().scope_info(broker()));
  }

  if (RuntimeFunctionWillThrow(function_id)) {
    return reducer_.BuildAbort(AbortReason::kUnexpectedReturnFromThrow);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCallJSRuntime() {
  // Get the function to call from the native context.
  compiler::NativeContextRef native_context = broker()->target_native_context();
  ValueNode* context = GetConstant(native_context);
  uint32_t slot = iterator_.GetNativeContextIndexOperand(0);
  int offset = Context::OffsetOfElementAt(slot);
  ValueNode* callee;
  GET_VALUE(callee, AddNewNode<LoadContextSlotNoCells>({context}, offset,
                                                       kNotAssigned));
  // Call the function.
  interpreter::RegisterList reglist = iterator_.GetRegisterListOperand(1);
  CallArguments args(ConvertReceiverMode::kNullOrUndefined, reglist,
                     current_interpreter_frame_);
  return SetAccumulator(
      BuildGenericCall(callee, Call::TargetType::kJSFunction, args));
}

ReduceResult MaglevGraphBuilder::VisitCallRuntimeForPair() {
  Runtime::FunctionId function_id = iterator_.GetRuntimeIdOperand(0);
  interpreter::RegisterList args = iterator_.GetRegisterListOperand(1);
  ValueNode* context = GetContext();

  size_t input_count = args.register_count() + CallRuntime::kFixedInputCount;
  CallRuntime* call_runtime;
  GET_VALUE_OR_ABORT(call_runtime,
                     AddNewNode<CallRuntime>(
                         input_count,
                         [&](CallRuntime* call_runtime) {
                           for (int i = 0; i < args.register_count(); ++i) {
                             ValueNode* tagged_arg;
                             GET_VALUE_OR_ABORT(tagged_arg,
                                                GetTaggedValue(args[i]));
                             call_runtime->set_arg(i, tagged_arg);
                           }
                           return ReduceResult::Done();
                         },
                         function_id, context));
  auto result = iterator_.GetRegisterPairOperand(3);
  StoreRegisterPair(result, call_runtime);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitInvokeIntrinsic() {
  // InvokeIntrinsic <function_id> <first_arg> <arg_count>
  Runtime::FunctionId intrinsic_id = iterator_.GetIntrinsicIdOperand(0);
  interpreter::RegisterList args = iterator_.GetRegisterListOperand(1);
  switch (intrinsic_id) {
#define CASE(Name, _, arg_count)                                         \
  case Runtime::kInline##Name:                                           \
    DCHECK_IMPLIES(arg_count != -1, arg_count == args.register_count()); \
    return VisitIntrinsic##Name(args);
    INTRINSICS_LIST(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicCopyDataProperties(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* tagged_arg_0;
  GET_VALUE_OR_ABORT(tagged_arg_0, GetTaggedValue(args[0]));
  ValueNode* tagged_arg_1;
  GET_VALUE_OR_ABORT(tagged_arg_1, GetTaggedValue(args[1]));
  SetAccumulator(BuildCallBuiltin<Builtin::kCopyDataProperties>(
      {tagged_arg_0, tagged_arg_1}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::
    VisitIntrinsicCopyDataPropertiesWithExcludedPropertiesOnStack(
        interpreter::RegisterList args) {
  SmiConstant* excluded_property_count =
      GetSmiConstant(args.register_count() - 1);
  int kContext = 1;
  int kExcludedPropertyCount = 1;
  CallBuiltin* call_builtin;
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(GetContext()));
  GET_VALUE_OR_ABORT(
      call_builtin,
      AddNewNode<CallBuiltin>(
          args.register_count() + kContext + kExcludedPropertyCount,
          [&](CallBuiltin* call_builtin) {
            int arg_index = 0;
            ValueNode* tagged_receiver;
            GET_VALUE_OR_ABORT(tagged_receiver, GetTaggedValue(args[0]));
            call_builtin->set_arg(arg_index++, tagged_receiver);
            call_builtin->set_arg(arg_index++, excluded_property_count);
            for (int i = 1; i < args.register_count(); i++) {
              ValueNode* tagged_arg;
              GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[i]));
              call_builtin->set_arg(arg_index++, tagged_arg);
            }
            return ReduceResult::Done();
          },
          Builtin::kCopyDataPropertiesWithExcludedProperties, tagged_context));
  SetAccumulator(call_builtin);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicGeneratorYieldResult(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* value = current_interpreter_frame_.get(args[0]);
  ValueNode* generator = current_interpreter_frame_.get(args[1]);

  compiler::MapRef map =
      broker()->target_native_context().iterator_result_map(broker());

  // Check whether the caller asked to skip result allocation
  // (resume_mode_ == kNextTrySkipAlloc).
  ValueNode* mode;
  GET_VALUE_OR_ABORT(
      mode, BuildLoadTaggedField(generator,
                                 offsetof(JSGeneratorObject, resume_mode_)));

  Subgraph<MaglevGraphBuilder> subgraph(&reducer_, 1);
  Subgraph<MaglevGraphBuilder>::Variable ret_val(0);

  RETURN_IF_ABORT(subgraph.Branch(
      {&ret_val},
      [&](BranchBuilder& builder) {
        return BuildBranchIfReferenceEqual(
            builder, mode,
            GetSmiConstant(JSGeneratorObject::kNextTrySkipAlloc));
      },
      [&] {
        // Skip allocation: ack handshake and return bare value.
        RETURN_IF_ABORT(BuildStoreTaggedField(
            generator, GetSmiConstant(JSGeneratorObject::kNextAllocSkipped),
            offsetof(JSGeneratorObject, resume_mode_),
            StoreTaggedMode::kDefault));
        subgraph.set(ret_val, value);
        return ReduceResult::Done();
      },
      [&] {
        VirtualObject* iter_result = reducer_.CreateJSIteratorResult(
            map, value, GetBooleanConstant(false));
        ValueNode* alloc_result;
        GET_VALUE_OR_ABORT(alloc_result,
                           reducer_.BuildInlinedAllocation(iter_result));
        subgraph.set(ret_val, alloc_result);
        return ReduceResult::Done();
      }));

  SetAccumulator(subgraph.get(ret_val));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicCreateIterResultObject(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* value = current_interpreter_frame_.get(args[0]);
  ValueNode* done = current_interpreter_frame_.get(args[1]);
  compiler::MapRef map =
      broker()->target_native_context().iterator_result_map(broker());
  VirtualObject* iter_result =
      reducer_.CreateJSIteratorResult(map, value, done);
  return SetAccumulator(reducer_.BuildInlinedAllocation(iter_result));
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicCreateAsyncFromSyncIterator(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 1);
  ValueNode* tagged_arg;
  GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(args[0]));
  SetAccumulator(
      BuildCallBuiltin<Builtin::kCreateAsyncFromSyncIteratorBaseline>(
          {tagged_arg}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicCreateJSGeneratorObject(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* closure = current_interpreter_frame_.get(args[0]);
  ValueNode* receiver = current_interpreter_frame_.get(args[1]);
  PROCESS_AND_RETURN_IF_DONE(
      TryBuildAndAllocateJSGeneratorObject(closure, receiver), SetAccumulator);
  return SetAccumulator(
      BuildCallBuiltinWithTaggedInputs<Builtin::kCreateGeneratorObject>(
          {closure, receiver}));
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicGeneratorGetResumeMode(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 1);
  ValueNode* generator = current_interpreter_frame_.get(args[0]);
  return SetAccumulator(BuildLoadTaggedField(
      generator, offsetof(JSGeneratorObject, resume_mode_), NodeType::kSmi));
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicGeneratorClose(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 1);
  ValueNode* generator = current_interpreter_frame_.get(args[0]);
  ValueNode* value = GetSmiConstant(JSGeneratorObject::kGeneratorClosed);
  RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
      generator, value, offsetof(JSGeneratorObject, continuation_),
      StoreTaggedMode::kDefault));
  SetAccumulator(GetRootConstant(RootIndex::kUndefinedValue));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicGetImportMetaObject(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 0);
  SetAccumulator(BuildCallRuntime(Runtime::kGetImportMetaObject, {}).value());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncFunctionAwait(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* async_function_object;
  GET_VALUE_OR_ABORT(async_function_object, GetTaggedValue(args[0]));
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, GetTaggedValue(args[1]));

  if (!broker()->dependencies()->DependOnPromiseHookProtector() ||
      !broker()->dependencies()->DependOnPromiseSpeciesProtector() ||
      !broker()->dependencies()->DependOnPromiseThenProtector()) {
    SetAccumulator(BuildCallBuiltin<Builtin::kAsyncFunctionAwait>(
        {async_function_object, value}));
    return ReduceResult::Done();
  }

  compiler::MapRef promise_map =
      broker()->target_native_context().promise_function(broker()).initial_map(
          broker());

  ValueNode* outer_promise;
  GET_VALUE_OR_ABORT(
      outer_promise,
      BuildLoadTaggedField(async_function_object,
                           offsetof(JSAsyncFunctionObject, promise_),
                           NodeType::kJSReceiver));

  MaglevSubGraphBuilder sub_graph(this, 1);
  MaglevSubGraphBuilder::Variable ret_val(0);

  RETURN_IF_ABORT(sub_graph.WithFallback(
      {&ret_val},
      [&](MaglevSubGraphBuilder::Label* slow_path) -> ReduceResult {
        RETURN_IF_ABORT(sub_graph.GotoIfTrue<BranchIfSmi>(slow_path, {value}));

        ValueNode* value_map;
        GET_VALUE_OR_ABORT(value_map, BuildLoadMap(value));
        RETURN_IF_ABORT(sub_graph.GotoIfFalse<BranchIfReferenceEqual>(
            slow_path, {value_map, GetConstant(promise_map)}));

        ValueNode* flags;
        GET_VALUE_OR_ABORT(
            flags, BuildLoadTaggedField(value, offsetof(JSPromise, flags_),
                                        NodeType::kSmi));
        RETURN_IF_ABORT(sub_graph.GotoIfFalse<BranchIfReferenceEqual>(
            slow_path,
            {flags, GetSmiConstant(static_cast<int>(Promise::kFulfilled))}));

        ValueNode* fulfilled_value;
        GET_VALUE_OR_ABORT(
            fulfilled_value,
            BuildLoadTaggedField(value,
                                 offsetof(JSPromise, reactions_or_result_)));

        RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
            value,
            GetSmiConstant(static_cast<int>(Promise::kFulfilled) |
                           JSPromise::Flags::HasHandlerBit::kMask),
            offsetof(JSPromise, flags_), StoreTaggedMode::kDefault));

        VirtualObject* task = reducer_.CreateAsyncResumeTask(
            async_function_object, fulfilled_value,
            GetSmiConstant(AsyncResumeTask::kAsyncFunctionAwait));
        ValueNode* task_node;
        GET_VALUE_OR_ABORT(task_node, reducer_.BuildInlinedAllocation(task));
        BuildCallBuiltin<Builtin::kEnqueueMicrotask>({task_node});

        sub_graph.set(ret_val, outer_promise);
        return ReduceResult::Done();
      },
      [&]() -> ReduceResult {
        sub_graph.set(ret_val, BuildCallBuiltin<Builtin::kAsyncFunctionAwait>(
                                   {async_function_object, value}));
        return ReduceResult::Done();
      }));

  SetAccumulator(sub_graph.get(ret_val));
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceAsyncFunctionEnter(
    ValueNode* closure, ValueNode* receiver) {
  if (!broker()->dependencies()->DependOnPromiseHookProtector()) return {};

  // We check that we'll be able to allocate the register file here at the start
  // rather than later so that we don't allocate the promise object for nothing.
  int register_count = bytecode().parameter_count_without_receiver() +
                       bytecode().register_count();
  bool can_allocate_array =
      FixedArray::SizeFor(register_count) <= kMaxRegularHeapObjectSize;
  if (!can_allocate_array) return {};

  // Creating the Promise object.
  VirtualObject* promise = reducer_.CreateJSPromiseObject();

  // Creating the AsyncFunction object.
  // Create the register file.
  auto undefined = GetRootConstant(RootIndex::kUndefinedValue);
  base::SmallVector<ValueNode*, 16> values(register_count, undefined);
  VirtualObject* register_file =
      reducer_.CreateFixedArray(base::VectorOf(values));
  VirtualObject* async_function = reducer_.CreateJSAsyncFunctionObject(
      GetContext(), closure, receiver, register_file, promise);

  return reducer_.BuildInlinedAllocation(async_function);
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncFunctionEnter(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);

  ValueNode* closure;
  GET_VALUE_OR_ABORT(closure, GetTaggedValue(args[0]));
  ValueNode* receiver;
  GET_VALUE_OR_ABORT(receiver, GetTaggedValue(args[1]));

  PROCESS_AND_RETURN_IF_DONE(TryReduceAsyncFunctionEnter(closure, receiver),
                             SetAccumulator);

  SetAccumulator(
      BuildCallBuiltin<Builtin::kAsyncFunctionEnter>({closure, receiver}));
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceAsyncFunctionReject(
    ValueNode* async_function_object, ValueNode* reason) {
  if (!broker()->dependencies()->DependOnPromiseHookProtector()) return {};

  ValueNode* promise;
  GET_VALUE_OR_ABORT(
      promise, BuildLoadTaggedField(async_function_object,
                                    offsetof(JSAsyncFunctionObject, promise_),
                                    NodeType::kJSReceiver));

  // Create a nested frame state inside the current method's most-recent
  // {frame_state} that will ensure that lazy deoptimizations at this
  // point will still return the {promise} instead of the result of the
  // JSRejectPromise operation (which yields undefined).
  LazyDeoptFrameScope deopt_continuation(
      &reducer_, GetContext(), Builtin::kAsyncFunctionLazyDeoptContinuation, {},
      base::VectorOf<ValueNode*>({promise}));

  // Disable the additional debug event for the rejection since a
  // debug event already happened for the exception that got us here.
  ValueNode* debug_event = GetRootConstant(RootIndex::kFalseValue);
  BuildCallBuiltin<Builtin::kRejectPromise>({promise, reason, debug_event});

  return promise;
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncFunctionReject(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);

  ValueNode* async_function_object;
  GET_VALUE_OR_ABORT(async_function_object, GetTaggedValue(args[0]));
  ValueNode* reason;
  GET_VALUE_OR_ABORT(reason, GetTaggedValue(args[1]));

  PROCESS_AND_RETURN_IF_DONE(
      TryReduceAsyncFunctionReject(async_function_object, reason),
      SetAccumulator);

  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncFunctionReject>(
      {async_function_object, reason}));

  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceAsyncFunctionResolve(
    ValueNode* async_function_object, ValueNode* value) {
  if (!broker()->dependencies()->DependOnPromiseHookProtector()) return {};

  ValueNode* promise = nullptr;
  if (auto* alloc = async_function_object->TryCast<Allocation>()) {
    VirtualObject* vobj = alloc->object();
    ValueNode* slot = vobj->get(offsetof(JSAsyncFunctionObject, promise_));
    if (slot->Is<Allocation>()) {
      promise = slot;
    }
  }
  if (promise == nullptr) {
    GET_VALUE_OR_ABORT(
        promise, BuildLoadTaggedField(async_function_object,
                                      offsetof(JSAsyncFunctionObject, promise_),
                                      NodeType::kJSReceiver));
  }

  // Reduce to a direct fulfillment when the implicit "then" chaining is a
  // no-op: {value} is primitive, or its maps provably lack "then" (which also
  // excludes a JSPromise, so the self-resolution cycle check can't trigger).
  if (NodeTypeIs(GetType(value), NodeType::kJSPrimitive) ||
      reducer_.CanElideResolvePromiseThenLookup(value)) {
    if (promise->Is<Allocation>()) {
      // A fresh Allocation can't have survived suspend/resume, so the
      // promise has no reactions to trigger; store the fulfilled state
      // directly.
      value = value->Unwrap();
      RETURN_IF_ABORT(BuildStoreTaggedField(
          promise, value, offsetof(JSPromise, reactions_or_result_),
          StoreTaggedMode::kDefault));
      RETURN_IF_ABORT(BuildStoreTaggedField(
          promise, GetSmiConstant(v8::Promise::kFulfilled),
          offsetof(JSPromise, flags_), StoreTaggedMode::kDefault));
    } else {
      AddNewNodeNoInputConversion<FulfillPromise>({promise, value});
    }
  } else {
    // Create a nested frame state inside the current method's most-recent
    // {frame_state} that will ensure that lazy deoptimizations at this
    // point will still return the {promise} instead of the result of the
    // JSResolvePromise operation (which yields undefined).
    LazyDeoptFrameScope deopt_continuation(
        &reducer_, GetContext(), Builtin::kAsyncFunctionLazyDeoptContinuation,
        {}, base::VectorOf<ValueNode*>({promise}));

    BuildCallBuiltin<Builtin::kResolvePromise>({promise, value});
  }

  return promise;
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncFunctionResolve(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);

  ValueNode* async_function_object;
  GET_VALUE_OR_ABORT(async_function_object, GetTaggedValue(args[0]));
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, GetTaggedValue(args[1]));

  PROCESS_AND_RETURN_IF_DONE(
      TryReduceAsyncFunctionResolve(async_function_object, value),
      SetAccumulator);

  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncFunctionResolve>(
      {async_function_object, value}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncGeneratorAwait(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* tagged_arg_0;
  GET_VALUE_OR_ABORT(tagged_arg_0, GetTaggedValue(args[0]));
  ValueNode* tagged_arg_1;
  GET_VALUE_OR_ABORT(tagged_arg_1, GetTaggedValue(args[1]));
  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncGeneratorAwait>(
      {tagged_arg_0, tagged_arg_1}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncGeneratorReject(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* tagged_arg_0;
  GET_VALUE_OR_ABORT(tagged_arg_0, GetTaggedValue(args[0]));
  ValueNode* tagged_arg_1;
  GET_VALUE_OR_ABORT(tagged_arg_1, GetTaggedValue(args[1]));
  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncGeneratorReject>(
      {tagged_arg_0, tagged_arg_1}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncGeneratorResolve(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 3);
  ValueNode* tagged_arg_0;
  GET_VALUE_OR_ABORT(tagged_arg_0, GetTaggedValue(args[0]));
  ValueNode* tagged_arg_1;
  GET_VALUE_OR_ABORT(tagged_arg_1, GetTaggedValue(args[1]));
  ValueNode* tagged_arg_2;
  GET_VALUE_OR_ABORT(tagged_arg_2, GetTaggedValue(args[2]));
  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncGeneratorResolve>(
      {tagged_arg_0, tagged_arg_1, tagged_arg_2}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitIntrinsicAsyncGeneratorYieldWithAwait(
    interpreter::RegisterList args) {
  DCHECK_EQ(args.register_count(), 2);
  ValueNode* tagged_arg_0;
  GET_VALUE_OR_ABORT(tagged_arg_0, GetTaggedValue(args[0]));
  ValueNode* tagged_arg_1;
  GET_VALUE_OR_ABORT(tagged_arg_1, GetTaggedValue(args[1]));
  SetAccumulator(BuildCallBuiltin<Builtin::kAsyncGeneratorYieldWithAwait>(
      {tagged_arg_0, tagged_arg_1}));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildGenericConstruct(
    ValueNode* target, ValueNode* new_target, ValueNode* context,
    const CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(args.receiver_mode(), ConvertReceiverMode::kNullOrUndefined);
  ValueNode* tagged_target;
  GET_VALUE_OR_ABORT(tagged_target, GetTaggedValue(target));
  ValueNode* tagged_new_target;
  GET_VALUE(tagged_new_target, GetTaggedValue(new_target));
  ValueNode* tagged_context;
  GET_VALUE(tagged_context, GetTaggedValue(context));
  switch (args.mode()) {
    case CallArguments::kDefault:
      return AddNewCallNode<Construct>(args, feedback_source, tagged_target,
                                       tagged_new_target, tagged_context);
    case CallArguments::kWithSpread:
      return AddNewCallNode<ConstructWithSpread>(
          args, feedback_source, tagged_target, tagged_new_target,
          tagged_context);
    case CallArguments::kWithArrayLike:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ReduceResult MaglevGraphBuilder::BuildAndAllocateKeyValueArray(
    ValueNode* key, ValueNode* value) {
  VirtualObject* elements =
      reducer_.CreateFixedArray(base::VectorOf({key, value}));
  compiler::MapRef map =
      broker()->target_native_context().js_array_packed_elements_map(broker());
  VirtualObject* array;
  GET_VALUE_OR_ABORT(array, reducer_.CreateJSArray(map, map.instance_size(),
                                                   GetSmiConstant(2)));
  array->set(offsetof(JSObject, elements_), elements);
  return reducer_.BuildInlinedAllocation(array);
}

ReduceResult MaglevGraphBuilder::BuildAndAllocateJSArray(
    compiler::MapRef map, ValueNode* length, ValueNode* elements,
    const compiler::SlackTrackingPrediction& slack_tracking_prediction) {
  VirtualObject* array;
  GET_VALUE_OR_ABORT(
      array, reducer_.CreateJSArray(
                 map, slack_tracking_prediction.instance_size(), length));
  array->set(offsetof(JSObject, elements_), elements);
  for (int i = 0; i < slack_tracking_prediction.inobject_property_count();
       i++) {
    array->set(map.GetInObjectPropertyOffset(i),
               GetRootConstant(RootIndex::kUndefinedValue));
  }
  return reducer_.BuildInlinedAllocation(array);
}

MaybeReduceResult MaglevGraphBuilder::TryBuildAndAllocateJSGeneratorObject(
    ValueNode* closure, ValueNode* receiver) {
  compiler::OptionalJSFunctionRef maybe_constant =
      TryGetConstant<JSFunction>(closure);
  if (!maybe_constant.has_value()) return {};
  compiler::JSFunctionRef function = maybe_constant.value();
  if (!function.has_initial_map(broker())) return {};

  // The shared function info of this JSFunction should be the same as the
  // current one we are compiling. Otherwise an earlier check narrowed the
  // closure to a different function and this block is unreachable.
  if (!function.shared(broker()).equals(
          compilation_unit()->shared_function_info())) {
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }

  // Create the register file.
  int length = parameter_count_without_receiver() + register_count();
  if (FixedArray::SizeFor(length) > kMaxRegularHeapObjectSize) {
    return {};
  }
  auto undefined = GetRootConstant(RootIndex::kUndefinedValue);
  base::SmallVector<ValueNode*, 16> values(length, undefined);
  VirtualObject* register_file =
      reducer_.CreateFixedArray(base::VectorOf(values));

  // Create the JS[Async]GeneratorObject instance. Generator initial maps have
  // no in-object properties and never start slack tracking, so their instance
  // size is final.
  compiler::MapRef initial_map =
      broker()->dependencies()->DependOnInitialMap(function);
  DCHECK(!initial_map.IsInobjectSlackTrackingInProgress());
  DCHECK_EQ(0, initial_map.GetInObjectProperties());
  VirtualObject* generator = reducer_.CreateJSGeneratorObject(
      initial_map, initial_map.instance_size(), GetContext(), closure, receiver,
      register_file);

  return reducer_.BuildInlinedAllocation(generator);
}

namespace {

enum class InlineArrayCtorVariant {
  kZeroArgs,
  kOneArg_InterpretAsLength,
  kOneArg_InterpretAsElementValue,
  kMultipleArgs,
};

// See also: JSFunction::GetDerivedMap.
compiler::OptionalMapRef TryGetDerivedMap(compiler::JSHeapBroker* broker,
                                          compiler::JSFunctionRef target,
                                          compiler::JSFunctionRef new_target) {
  if (!new_target.IsJSFunctionWithPrototype() ||
      !new_target.map(broker).is_constructor() ||
      !new_target.has_initial_map(broker)) {
    return {};
  }
  compiler::MapRef initial_map = new_target.initial_map(broker);
  compiler::OptionalObjectRef ctor = initial_map.GetConstructor(broker);
  if (!ctor.has_value() || !ctor->equals(target)) {
    return {};
  }
  DCHECK(target.map(broker).is_constructor());
  return initial_map;
}

}  // namespace

ValueNode* MaglevGraphBuilder::BuildElementsArray(ElementsKind elements_kind,
                                                  int length) {
  DCHECK_GE(length, 0);
  DCHECK(IsFastElementsKind(elements_kind));
  if (length == 0) {
    return GetRootConstant(RootIndex::kEmptyFixedArray);
  }

  // This DCHECK is slightly hacky since it relies on callers passing
  // kPreallocatedArrayElements for length 0 arrays. The intent is to make sure
  // that callers use a holey elements kind for the `Array(length)` 1-argument
  // constructor.
  DCHECK(IsHoleyElementsKind(elements_kind) ||
         length == JSArray::kPreallocatedArrayElements);

  if (IsDoubleElementsKind(elements_kind)) {
    // Preallocated slack is initialized with holes even for packed elements
    // kinds. `new Array()` may pass a packed elements kind, which is fine
    // because the JSArray has length 0 and all holes are past its end.
    base::SmallVector<ValueNode*, 16> values(
        length, GetHoleyFloat64Constant(Float64::hole_nan()));
    return reducer_.CreateFixedDoubleArray<VirtualHoleyFixedDoubleArrayShape>(
        base::VectorOf(values));
  }

  base::SmallVector<ValueNode*, 16> values(
      length, GetRootConstant(RootIndex::kTheHoleValue));
  return reducer_.CreateFixedArray(base::VectorOf(values));
}

ValueNode* MaglevGraphBuilder::BuildElementsArray(
    ElementsKind elements_kind, base::Vector<ValueNode*> values) {
  DCHECK(IsFastElementsKind(elements_kind));
  DCHECK_GT(static_cast<int>(values.size()), 0);
  return IsDoubleElementsKind(elements_kind)
             ? reducer_.CreateFixedDoubleArray(values)
             : reducer_.CreateFixedArray(values);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceConstructArrayConstructor(
    compiler::JSFunctionRef target_function, ValueNode* new_target,
    CallArguments& args,
    compiler::OptionalAllocationSiteRef maybe_allocation_site) {
  const int arity = static_cast<int>(args.count());
  InlineArrayCtorVariant variant;
  if (arity == 0) {
    variant = InlineArrayCtorVariant::kZeroArgs;
  } else if (arity == 1) {
    // TODO(jgruber): Also handle kOneArg_InterpretAsElementValue, for when the
    // single argument is not a number. That case, once recognized, could be
    // merged with kMultipleArgs.
    variant = InlineArrayCtorVariant::kOneArg_InterpretAsLength;
  } else {
    variant = InlineArrayCtorVariant::kMultipleArgs;
  }

  std::optional<int> maybe_length;
  if (variant == InlineArrayCtorVariant::kOneArg_InterpretAsLength) {
    maybe_length = TryGetInt32Constant(args[0]);
    if (maybe_length.has_value()) {
      if (*maybe_length < 0) return {};
      if (*maybe_length >= JSArray::kInitialMaxFastElementArray) return {};
      static_assert(JSArray::kInitialMaxFastElementArray <
                    JSArray::kMaxFastArrayLength);
    }
  }

  compiler::OptionalJSFunctionRef new_target_constant =
      TryGetConstant<JSFunction>(new_target);
  if (!new_target_constant.has_value()) {
    return {};
  }
  compiler::JSFunctionRef new_target_function = new_target_constant.value();

  compiler::OptionalMapRef maybe_initial_map =
      TryGetDerivedMap(broker(), target_function, new_target_function);
  if (!maybe_initial_map.has_value()) return {};
  ElementsKind elements_kind = maybe_allocation_site.has_value()
                                   ? maybe_allocation_site->GetElementsKind()
                                   : maybe_initial_map->elements_kind();
  DCHECK(IsFastElementsKind(elements_kind));
  if (variant == InlineArrayCtorVariant::kOneArg_InterpretAsLength) {
    // Constructing an Array via new Array(N) where N is an unsigned
    // integer, always creates a holey backing store.
    elements_kind = GetHoleyElementsKind(elements_kind);
  }
  maybe_initial_map =
      maybe_initial_map->AsElementsKind(broker(), elements_kind);
  if (!maybe_initial_map.has_value()) return {};

  compiler::MapRef initial_map = maybe_initial_map.value();
  compiler::SlackTrackingPrediction slack_tracking_prediction =
      broker()->dependencies()->DependOnInitialMapInstanceSizePrediction(
          new_target_function);

  // Tells whether we are protected by either the {site} or a call speculation
  // bit to do certain speculative optimizations. This mechanism protects
  // against deopt loops.
  bool can_speculate_call;

  if (maybe_allocation_site) {
    can_speculate_call = !maybe_allocation_site->IsSpeculationDisabled();
    broker()->dependencies()->DependOnElementsKind(*maybe_allocation_site);
  } else {
    can_speculate_call = CanSpeculateCall();
  }

  // Arity 0, `new Array()`.
  if (variant == InlineArrayCtorVariant::kZeroArgs) {
    return BuildAndAllocateJSArray(
        initial_map, GetSmiConstant(0),
        BuildElementsArray(elements_kind, JSArray::kPreallocatedArrayElements),
        slack_tracking_prediction);
  }

  // Arity 1, `new Array(maybe_length)`.
  if (variant == InlineArrayCtorVariant::kOneArg_InterpretAsLength) {
    if (maybe_length.has_value()) {
      DCHECK_GE(*maybe_length, 0);
      DCHECK_LT(*maybe_length, JSArray::kInitialMaxFastElementArray);
      static constexpr int kElementLoopUnrollLimit = 16;
      if (*maybe_length <= kElementLoopUnrollLimit) {
        return BuildAndAllocateJSArray(
            initial_map, GetSmiConstant(*maybe_length),
            BuildElementsArray(elements_kind, *maybe_length),
            slack_tracking_prediction);
      } else {
        ValueNode* elements;
        GET_VALUE_OR_ABORT(
            elements, AddNewNode<AllocateElementsArray>(
                          {GetInt32Constant(*maybe_length)}, elements_kind));
        return BuildAndAllocateJSArray(initial_map,
                                       GetSmiConstant(*maybe_length), elements,
                                       slack_tracking_prediction);
      }
    }

    // We don't know anything about the length, so we rely on the allocation
    // site to avoid deopt loops.
    if (!can_speculate_call) return {};

    return Select(
        [&](BranchBuilder& builder) {
          return BuildBranchIfInt32Compare(builder,
                                           Operation::kGreaterThanOrEqual,
                                           args[0], GetInt32Constant(0));
        },
        [&] {
          ValueNode* elements;
          GET_VALUE_OR_ABORT(elements, AddNewNode<AllocateElementsArray>(
                                           {args[0]}, elements_kind));
          return BuildAndAllocateJSArray(initial_map, args[0], elements,
                                         slack_tracking_prediction);
        },
        [&] {
          ValueNode* error = GetSmiConstant(
              static_cast<int>(MessageTemplate::kInvalidArrayLength));
          return reducer_.EmitThrow(Throw::kThrowRangeError, error);
        });
  }

  if (arity > JSArray::kInitialMaxFastElementArray) return {};

  // Arity > 1, `new Array(x0, x1, ...)`.
  DCHECK_GT(arity, 1);
  DCHECK_EQ(variant, InlineArrayCtorVariant::kMultipleArgs);

  // Gather the values to store into the newly created array, and remember
  // sufficient information about node types so we can select a suitable
  // elements_kind below.
  bool values_all_smis = true, values_all_numbers = true,
       values_any_nonnumber = false;
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  auto is_undefined = [&](ValueNode* node, NodeType node_type) {
    if (auto* root = node->TryCast<RootConstant>()) {
      return root->index() == RootIndex::kUndefinedValue;
    }
    return NodeTypeIs(node_type, NodeType::kUndefined);
  };
  bool has_undefined = false;
#endif
  base::SmallVector<ValueNode*, 16> values;
  values.reserve(arity);
  for (ValueNode* v : args) {
    NodeType node_type = GetType(v);
    if (!NodeTypeIs(node_type, NodeType::kSmi)) {
      values_all_smis = false;
      if (!NodeTypeIs(node_type, NodeType::kNumber)) {
        values_all_numbers = false;
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
        if (is_undefined(v, node_type)) {
          has_undefined = true;
        } else if (!NodeTypeCanBe(node_type, NodeType::kNumber)) {
          values_any_nonnumber = true;
        }
#else
        if (!NodeTypeCanBe(node_type, NodeType::kNumber)) {
          values_any_nonnumber = true;
        }
#endif
      }
    }
    values.push_back(v);
  }

  if (values_all_smis) {
    // Smis can be stored with any elements kind.
  } else if (values_all_numbers) {
    elements_kind = GetMoreGeneralElementsKind(
        elements_kind, IsHoleyElementsKind(elements_kind)
                           ? HOLEY_DOUBLE_ELEMENTS
                           : PACKED_DOUBLE_ELEMENTS);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  } else if (!values_any_nonnumber && has_undefined) {
    elements_kind =
        GetMoreGeneralElementsKind(elements_kind, HOLEY_DOUBLE_ELEMENTS);
#endif
  } else if (values_any_nonnumber) {
    // We statically know that at least one value is not a number.
    elements_kind = GetMoreGeneralElementsKind(
        elements_kind,
        IsHoleyElementsKind(elements_kind) ? HOLEY_ELEMENTS : PACKED_ELEMENTS);
  } else if (!can_speculate_call) {
    // We cannot precisely determine the elements_kind based on static types,
    // and speculation has already been disabled via feedback.
    return {};
  }

  // Update the initial map based on our potentially changed elements_kind.
  {
    compiler::OptionalMapRef maybe_updated_map =
        initial_map.AsElementsKind(broker(), elements_kind);
    if (!maybe_updated_map.has_value()) return {};
    initial_map = maybe_updated_map.value();
  }

  // Insert type checks as necessary.
  if (IsSmiElementsKind(elements_kind)) {
    for (ValueNode* v : args) {
      if (NodeTypeIs(GetType(v), NodeType::kSmi)) continue;
      RETURN_IF_ABORT(BuildCheckSmi(v));
      // Note that BuildCheckSmi doesn't actually convert the value; it just
      // checks that it *can* be canonicalized. The conversion happens later,
      // see ConvertForField.
    }
  } else if (IsDoubleElementsKind(elements_kind)) {
    for (ValueNode*& v : values) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      if (is_undefined(v, GetType(v))) {
        v = graph()->GetHoleyFloat64Constant(Float64::undefined_nan());
        continue;
      }
#endif
      if (!NodeTypeIs(GetType(v), NodeType::kNumber)) {
        RETURN_IF_ABORT(BuildCheckNumber(v));
      }
      DCHECK(NodeTypeIs(GetType(v), NodeType::kNumber));
      GET_VALUE_OR_ABORT(v, GetFloat64(v));
    }
  }

  return BuildAndAllocateJSArray(
      initial_map, GetSmiConstant(arity),
      BuildElementsArray(elements_kind, base::VectorOf(values)),
      slack_tracking_prediction);
}

MaybeReduceResult MaglevGraphBuilder::TryReduceConstructBuiltin(
    compiler::JSFunctionRef target_function,
    compiler::SharedFunctionInfoRef target_sfi, ValueNode* target,
    ValueNode* new_target, CallArguments& args) {
  DCHECK_EQ(target_function, TryGetConstant<HeapObject>(target).value());
  DCHECK_EQ(target_sfi, target_function.shared(broker()));

  switch (target_sfi.builtin_id()) {
    case Builtin::kArrayConstructor: {
      RETURN_IF_DONE(TryReduceConstructArrayConstructor(target_function,
                                                        new_target, args));
      break;
    }
    case Builtin::kObjectConstructor: {
      if (target != new_target) return {};
      // If no value is passed, we can immediately lower to a simple
      // constructor.
      if (args.count() == 0) {
        return reducer_.BuildInlinedAllocation(
            reducer_.CreateJSConstructor(target_function));
      }
      break;
    }
    case Builtin::kStringConstructor: {
      if (target != new_target) return {};
      ValueNode* value;
      if (args.count() == 0) {
        value = GetRootConstant(RootIndex::kempty_string);
      } else {
        LazyDeoptFrameScope deopt_continuation(
            &reducer_, GetContext(),
            Builtin::kStringCreateLazyDeoptContinuation, target_function,
            base::VectorOf<ValueNode*>(
                {GetRootConstant(RootIndex::kTdzHoleValue)}));
        GET_VALUE_OR_ABORT(value,
                           BuildToString(args[0], ToString::kThrowOnSymbol));
      }
      return reducer_.BuildInlinedAllocation(
          reducer_.CreateJSStringWrapper(value));
    }
    case Builtin::kPromiseConstructor:
      // TODO(victorgomes): specialize more known constants builtin targets.
      break;
    case Builtin::kTypedArrayConstructor: {
      LazyDeoptFrameScope construct(
          &reducer_, GetContext(), GetRootConstant(RootIndex::kTdzHoleValue),
          *compilation_unit(), GetCurrentSourcePosition());
      RETURN_IF_DONE(reducer_.TryReduceTypedArrayConstructor(
          GetContext(), target_function, new_target, args));
      break;
    }
    default:
      break;
  }
  return {};
}

MaybeReduceResult MaglevGraphBuilder::TryReduceJSConstructStub(
    compiler::JSFunctionRef target_constant,
    compiler::SharedFunctionInfoRef shared_function_info, ValueNode* target,
    ValueNode* new_target, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  DCHECK_EQ(target_constant, TryGetConstant<HeapObject>(target).value());

  // Emit an inlined version of the construct stub. This can be either
  // JSConstructStubGeneric, or JSBuiltinsConstructStub if construct_as_builtin
  // is set. The latter is a simplified version of the former: the receiver
  // is always the_hole, and the returned value is unchecked.

  const bool construct_as_builtin = shared_function_info.construct_as_builtin();

  if (IsDerivedConstructor(shared_function_info.kind())) {
    ValueNode* implicit_receiver = GetRootConstant(RootIndex::kTdzHoleValue);
    args.set_receiver(implicit_receiver);
    ValueNode* call_result;
    {
      LazyDeoptFrameScope construct(&reducer_, GetContext(), implicit_receiver,
                                    *compilation_unit(),
                                    GetCurrentSourcePosition());
      MaybeReduceResult result = TryBuildCallKnownJSFunction(
          target_constant, new_target, args, feedback_source);
      RETURN_IF_ABORT(result);
      if (construct_as_builtin) {
        // The invariant of such builtin targets is that the return value is a
        // JSReceiver. Set the type accordingly here.
        RETURN_IF_ABORT(
            reducer_.RecordType(result.value(), NodeType::kJSReceiver));
        return result;
      }
      call_result = result.value();
    }
    RETURN_IF_CHECK_TYPE(CheckType(call_result, NodeType::kJSReceiver),
                         call_result);
    ValueNode* constant_node;
    if (compiler::OptionalJSReceiverRef maybe_constant =
            TryGetConstant<JSReceiver>(call_result, &constant_node)) {
      return constant_node;
    }
    if (!call_result->properties().is_tagged()) {
      return reducer_.EmitThrow(Throw::kThrowConstructorReturnedNonObject);
    }
    return AddNewNode<CheckDerivedConstructResult>({call_result});
  }

  ValueNode* implicit_receiver = nullptr;
  if (construct_as_builtin) {
    implicit_receiver = GetRootConstant(RootIndex::kTdzHoleValue);
  } else {
    // TODO(jgruber): Support ConstructStubCreate for deoptimizing during
    // object construction; for these cases, we have to resume before the
    // `target` call.
    compiler::OptionalJSFunctionRef new_target_function =
        TryGetConstant<JSFunction>(new_target);
    if (!new_target_function ||
        !TryGetDerivedMap(broker(), target_constant, *new_target_function)) {
      return {};
    }
    GET_VALUE_OR_ABORT(implicit_receiver,
                       reducer_.BuildInlinedAllocation(
                           reducer_.CreateJSConstructor(*new_target_function)));
    RETURN_IF_ABORT(
        reducer_.RecordType(implicit_receiver, NodeType::kJSReceiver));
  }

  args.set_receiver(implicit_receiver);
  ValueNode* call_result;
  {
    LazyDeoptFrameScope construct(&reducer_, GetContext(), implicit_receiver,
                                  *compilation_unit(),
                                  GetCurrentSourcePosition());
    MaybeReduceResult result = TryBuildCallKnownJSFunction(
        target_constant, new_target, args, feedback_source);
    RETURN_IF_ABORT(result);
    if (construct_as_builtin) {
      // The invariant of such builtin targets is that the return value is a
      // JSReceiver. Set the type accordingly here.
      RETURN_IF_ABORT(
          reducer_.RecordType(result.value(), NodeType::kJSReceiver));
      return result;
    }
    call_result = result.value();
  }
  RETURN_IF_CHECK_TYPE(CheckType(call_result, NodeType::kJSReceiver),
                       call_result);
  if (!call_result->properties().is_tagged()) return implicit_receiver;
  ValueNode* constant_node;
  if (compiler::OptionalHeapObjectRef maybe_constant =
          TryGetConstant<HeapObject>(call_result, &constant_node)) {
    compiler::HeapObjectRef constant = maybe_constant.value();
    DCHECK_NE(CheckType(implicit_receiver, NodeType::kJSReceiver),
              CheckTypeResult::kFalse);
    if (constant.IsJSReceiver()) return constant_node;
    return implicit_receiver;
  }
  return AddNewNode<CheckConstructResult>({call_result, implicit_receiver});
}

MaybeReduceResult MaglevGraphBuilder::TryReduceConstruct(
    compiler::HeapObjectRef target_constant, ValueNode* target,
    ValueNode* new_target, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  // If we have AllocationSite feedback, we take a different path that calls
  // TryReduceConstructArrayConstructor directly.
  DCHECK(!target_constant.IsAllocationSite());
  DCHECK_EQ(target_constant, TryGetConstant<HeapObject>(target).value());

  if (!target_constant.map(broker()).is_constructor()) {
    // Non-constructor targets throw, let the generic path handle this.
    // See also Runtime::kThrowConstructedNonConstructable.
    return {};
  }

  // TODO(v8:7700): Add fast paths for other callables.
  if (!target_constant.IsJSFunction()) return {};
  compiler::JSFunctionRef target_function = target_constant.AsJSFunction();

  // Do not inline constructors with break points.
  compiler::SharedFunctionInfoRef target_sfi = target_function.shared(broker());
  if (target_sfi.HasBreakInfo(broker())) {
    return {};
  }

  // Do not inline cross-native-context.
  if (target_function.native_context(broker()) !=
      broker()->target_native_context()) {
    return {};
  }

  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known
    // target_function directly if arguments list is an array.
    return {};
  }

  if (target_sfi.HasBuiltinId()) {
    RETURN_IF_DONE(TryReduceConstructBuiltin(target_function, target_sfi,
                                             target, new_target, args));
  }

  return TryReduceJSConstructStub(target_function, target_sfi, target,
                                  new_target, args, feedback_source);
}

ReduceResult MaglevGraphBuilder::BuildConstruct(
    ValueNode* target, ValueNode* new_target, CallArguments& args,
    const compiler::FeedbackSource& feedback_source) {
  compiler::ProcessedFeedback const& processed_feedback =
      broker()->GetFeedbackForCall(feedback_source);
  if (processed_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForConstruct);
  }

  // Enable feedback-based speculation.
  SaveCallSpeculationScope saved(this, feedback_source);

  if (args.mode() == CallArguments::kWithSpread) {
    if (std::optional<VirtualObject*> arguments_object =
            TryGetNonEscapingArgumentsOrArray(args.spread())) {
      PROCESS_AND_RETURN_IF_DONE(
          TryReduceConstructWithSpreadForArgumentsObject(
              target, new_target, args, *arguments_object, feedback_source),
          SetAccumulator);
    }
    return SetAccumulator(BuildGenericConstruct(
        target, new_target, GetContext(), args, feedback_source));
  }

  // Note that for Construct nodes, the `CallFeedback::target` actually refers
  // to new_target.
  compiler::OptionalHeapObjectRef new_target_feedback =
      processed_feedback.AsCall().target();

  if (new_target_feedback.has_value() &&
      new_target_feedback->IsAllocationSite()) {
    // The feedback is an AllocationSite, which means we have called the
    // Array function with new.target equal to Array and collected transition
    // feedback for the resulting arrays. Keep in sync with
    // CollectConstructFeedback in ic-callable.tq.
    compiler::JSFunctionRef array_function =
        broker()->target_native_context().array_function(broker());
    auto could_be_array = [&](ValueNode* node) {
      auto constant = TryGetConstant<HeapObject>(node);
      return !constant.has_value() || constant->equals(array_function);
    };
    if (could_be_array(target) && could_be_array(new_target)) {
      RETURN_IF_ABORT(BuildCheckValueByReference(
          target, array_function, DeoptimizeReason::kWrongConstructor));
      RETURN_IF_ABORT(BuildCheckValueByReference(
          new_target, array_function, DeoptimizeReason::kWrongCallTarget));
      PROCESS_AND_RETURN_IF_DONE(
          TryReduceConstructArrayConstructor(
              array_function, GetConstant(array_function), args,
              new_target_feedback->AsAllocationSite()),
          SetAccumulator);
      return SetAccumulator(BuildGenericConstruct(
          target, new_target, GetContext(), args, feedback_source));
    }
  } else if (new_target_feedback.has_value() &&
             !TryGetConstant<HeapObject>(new_target).has_value() &&
             new_target_feedback->map(broker()).is_constructor()) {
    // Specialize to new_target_feedback if possible.
    RETURN_IF_ABORT(
        BuildCheckValueByReference(new_target, new_target_feedback.value(),
                                   DeoptimizeReason::kWrongCallTarget));
    ValueNode* new_target_constant_node =
        GetConstant(new_target_feedback.value());
    if (target == new_target) {
      target = new_target_constant_node;
    }
    new_target = new_target_constant_node;
  }

  if (compiler::OptionalHeapObjectRef target_constant =
          TryGetConstant<HeapObject>(target)) {
    PROCESS_AND_RETURN_IF_DONE(
        TryReduceConstruct(target_constant.value(), target, new_target, args,
                           feedback_source),
        SetAccumulator);
  }

  return SetAccumulator(BuildGenericConstruct(target, new_target, GetContext(),
                                              args, feedback_source));
}

ReduceResult MaglevGraphBuilder::VisitConstruct() {
  ValueNode* new_target = GetAccumulator();
  ValueNode* target = LoadRegister(0);
  interpreter::RegisterList reg_list = iterator_.GetRegisterListOperand(1);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  CallArguments args(ConvertReceiverMode::kNullOrUndefined, reg_list,
                     current_interpreter_frame_);
  return BuildConstruct(target, new_target, args, feedback_source);
}

ReduceResult MaglevGraphBuilder::VisitConstructWithSpread() {
  ValueNode* new_target = GetAccumulator();
  ValueNode* target = LoadRegister(0);
  interpreter::RegisterList reglist = iterator_.GetRegisterListOperand(1);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source(feedback(), slot);
  CallArguments args(ConvertReceiverMode::kNullOrUndefined, reglist,
                     current_interpreter_frame_, CallArguments::kWithSpread);
  return BuildConstruct(target, new_target, args, feedback_source);
}

ReduceResult MaglevGraphBuilder::VisitConstructForwardAllArgs() {
  ValueNode* new_target = GetAccumulator();
  ValueNode* target = LoadRegister(0);
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  if (is_inline()) {
    constexpr int kSkipReceiver = 1;
    base::SmallVector<ValueNode*, 8> forwarded_args(argument_count() -
                                                    kSkipReceiver);
    for (int i = 1 /* skip receiver */; i < argument_count(); ++i) {
      forwarded_args[i - kSkipReceiver] = GetInlinedArgument(i);
    }
    CallArguments args(ConvertReceiverMode::kNullOrUndefined,
                       std::move(forwarded_args));
    return BuildConstruct(target, new_target, args, feedback_source);
  } else {
    // TODO(syg): Add ConstructForwardAllArgs reductions and support inlining.
    return SetAccumulator(BuildCallBuiltinWithTaggedInputs<
                          Builtin::kConstructForwardAllArgs_WithFeedback>(
        {target, new_target}, feedback_source));
  }
}

ReduceResult MaglevGraphBuilder::VisitTestEqual() {
  return VisitCompareOperation<Operation::kEqual>();
}
ReduceResult MaglevGraphBuilder::VisitTestEqualStrict() {
  return VisitCompareOperation<Operation::kStrictEqual>();
}
ReduceResult MaglevGraphBuilder::VisitTestLessThan() {
  return VisitCompareOperation<Operation::kLessThan>();
}
ReduceResult MaglevGraphBuilder::VisitTestLessThanOrEqual() {
  return VisitCompareOperation<Operation::kLessThanOrEqual>();
}
ReduceResult MaglevGraphBuilder::VisitTestGreaterThan() {
  return VisitCompareOperation<Operation::kGreaterThan>();
}
ReduceResult MaglevGraphBuilder::VisitTestGreaterThanOrEqual() {
  return VisitCompareOperation<Operation::kGreaterThanOrEqual>();
}

ReduceResult MaglevGraphBuilder::VisitTestInstanceOf() {
  // TestInstanceOf <src> <feedback_slot>
  ValueNode* object = LoadRegister(0);
  ValueNode* callable = GetAccumulator();
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  ValueNode* context = GetContext();
  MaybeReduceResult result = reducer_.TryBuildFastInstanceOfWithFeedback(
      context, object, callable, feedback_source);
  PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);

  return SetAccumulator(
      AddNewNode<TestInstanceOf>({context, object, callable}, feedback_source));
}

ReduceResult MaglevGraphBuilder::VisitTestIn() {
  // TestIn <src> <feedback_slot>
  ValueNode* object = GetAccumulator();
  ValueNode* name = LoadRegister(0);
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& processed_feedback =
      GetFeedbackForKeyedPropertyAccess(feedback_source,
                                        compiler::AccessMode::kHas, name);

  auto build_generic_access = [this, object, name, &feedback_source]() {
    return BuildCallBuiltinWithTaggedInputs<Builtin::kKeyedHasIC>(
        {object, name}, feedback_source);
  };

  switch (processed_feedback.kind()) {
    case compiler::ProcessedFeedback::kInsufficient:
      return reducer_.EmitUnconditionalDeopt(
          DeoptimizeReason::kInsufficientTypeFeedbackForGenericKeyedAccess);

    case compiler::ProcessedFeedback::kNamedAccess: {
      RETURN_IF_ABORT(BuildCheckInternalizedStringValueOrByReference(
          name, processed_feedback.AsNamedAccess().name(),
          DeoptimizeReason::kKeyedAccessChanged));
      MaybeReduceResult result = TryBuildNamedAccess(
          object, object, processed_feedback.AsNamedAccess(), feedback_source,
          compiler::AccessMode::kHas, build_generic_access);
      PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);
      break;
    }

    case compiler::ProcessedFeedback::kElementAccess:
      if (processed_feedback.AsElementAccess().transition_groups().empty()) {
        return SetAccumulator(
            BuildCallBuiltinWithTaggedInputs<Builtin::kKeyedHasIC_Megamorphic>(
                {object, name}));
      }
      break;

    default:
      break;
  }

  return SetAccumulator(build_generic_access());
}

ReduceResult MaglevGraphBuilder::VisitToName() {
  // ToObject <dst>
  bool is_name;
  CHECK_TYPE_OR_ABORT(is_name, CheckType(GetAccumulator(), NodeType::kName));
  if (!is_name) {
    return SetAccumulator(AddNewNode<ToName>({GetContext(), GetAccumulator()}));
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::BuildToString(ValueNode* value,
                                               ToString::ConversionMode mode) {
  NodeType value_type;
  RETURN_IF_CHECK_TYPE(CheckType(value, NodeType::kString, &value_type), value);
  RETURN_IF_DONE(reducer_.TryFoldNumberToString(value));
  // TODO(victorgomes): Add fast path for constant primitives.
  if (NodeTypeIs(value_type, NodeType::kSmi, NodeTypeIsVariant::kDefault)) {
    ValueNode* smi_value;
    GET_VALUE_OR_ABORT(smi_value, GetSmiValue(value));
    return AddNewNode<SmiToString>({smi_value});
  }
  if (NodeTypeIs(value_type, NodeType::kNumber, NodeTypeIsVariant::kDefault)) {
    if (ValueNode* int32_value = reducer_.TryGetInt32(value)) {
      return AddNewNode<Int32ToString>({int32_value});
    }
    if (ValueNode* float64_value = reducer_.TryGetFloat64(value)) {
      return AddNewNode<Float64ToString>({float64_value});
    }
    // TODO(victorgomes): Maybe we should have a notion of weak tagged use,
    // meaning, we usually emit a tagged version of the node, but we can at
    // zero-cost change it to a non-tagged equivalent.
    value->MaybeRecordUseReprHint(UseRepresentation::kTaggedForNumberToString);
    return AddNewNode<NumberToString>({value});
  }
  return AddNewNode<ToString>({GetContext(), value}, mode);
}

ReduceResult MaglevGraphBuilder::BuildToNumberOrToNumeric(
    Object::Conversion mode) {
  ValueNode* value = GetAccumulator();
  switch (value->value_representation()) {
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kIntPtr:
      return ReduceResult::Done();

    case ValueRepresentation::kHoleyFloat64: {
      return SetAccumulator(AddNewNode<UnsafeHoleyFloat64ToFloat64>({value}));
    }

    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      // We'll insert the required checks depending on the feedback.
      break;
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }

  switch (iterator_.GetEmbeddedOperationHint<BinaryOperationFeedback>()) {
    case BinaryOperationHint::kSignedSmall:
      RETURN_IF_ABORT(BuildCheckSmi(value));
      break;
    case BinaryOperationHint::kSignedSmallInputs:
    case BinaryOperationHint::kAdditiveSafeInteger:
      UNREACHABLE();
    case BinaryOperationHint::kNumber:
    case BinaryOperationHint::kBigInt:
    case BinaryOperationHint::kBigInt64:
      if (mode == Object::Conversion::kToNumber) {
        RETURN_IF_DONE(reducer_.EnsureType(value, NodeType::kNumber,
                                           DeoptimizeReason::kNotANumber));
      }
      RETURN_IF_ABORT(AddNewNode<CheckNumber>({value}, mode));
      break;
    case BinaryOperationHint::kNone:
    // TODO(leszeks): Faster ToNumber for kNumberOrOddball
    case BinaryOperationHint::kNumberOrOddball:
    case BinaryOperationHint::kString:
    case BinaryOperationHint::kStringOrStringWrapper:
    case BinaryOperationHint::kAny: {
      RETURN_IF_CHECK_TYPE(CheckType(value, NodeType::kNumber),
                           ReduceResult::Done());
      return SetAccumulator(AddNewNode<ToNumberOrNumeric>({value}, mode));
    }
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitToNumber() {
  return BuildToNumberOrToNumeric(Object::Conversion::kToNumber);
}
ReduceResult MaglevGraphBuilder::VisitToNumeric() {
  return BuildToNumberOrToNumeric(Object::Conversion::kToNumeric);
}

ReduceResult MaglevGraphBuilder::VisitToObject() {
  // ToObject <dst>
  ValueNode* value = GetAccumulator();
  interpreter::Register destination = iterator_.GetRegisterOperand(0);
  NodeType old_type;
  bool is_receiver;
  CHECK_TYPE_OR_ABORT(is_receiver,
                      CheckType(value, NodeType::kJSReceiver, &old_type));
  if (is_receiver) {
    MoveNodeBetweenRegisters(interpreter::Register::virtual_accumulator(),
                             destination);
  } else {
    ValueNode* object;
    GET_VALUE_OR_ABORT(object, AddNewNode<ToObject>({GetContext(), value},
                                                    GetCheckType(old_type)));
    StoreRegister(destination, object);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitToString() {
  // ToString
  return SetAccumulator(
      BuildToString(GetAccumulator(), ToString::kThrowOnSymbol));
}

ReduceResult MaglevGraphBuilder::VisitToBoolean() {
  return SetAccumulator(reducer_.BuildToBoolean(GetAccumulator()));
}

ReduceResult MaglevGraphBuilder::VisitCreateRegExpLiteral() {
  // CreateRegExpLiteral <pattern_idx> <literal_idx> <flags>
  compiler::StringRef pattern = GetRefOperand<String>(0);
  FeedbackSlot slot = GetSlotOperand(1);
  uint32_t flags = GetFlag16Operand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  compiler::ProcessedFeedback const& processed_feedback =
      broker()->GetFeedbackForRegExpLiteral(feedback_source);
  if (!processed_feedback.IsInsufficient()) {
    compiler::RegExpBoilerplateDescriptionRef literal =
        processed_feedback.AsRegExpLiteral().value();
    compiler::NativeContextRef native_context =
        broker()->target_native_context();
    compiler::MapRef map =
        native_context.regexp_function(broker()).initial_map(broker());
    return SetAccumulator(reducer_.BuildInlinedAllocation(
        reducer_.CreateRegExpLiteralObject(map, literal)));
  }
  // Fallback.
  return SetAccumulator(
      AddNewNode<CreateRegExpLiteral>({}, pattern, feedback_source, flags));
}

ReduceResult MaglevGraphBuilder::VisitCreateArrayLiteral() {
  compiler::HeapObjectRef constant_elements = GetRefOperand<HeapObject>(0);
  FeedbackSlot slot_index = GetSlotOperand(1);
  int bytecode_flags = GetFlag8Operand(2);
  int literal_flags =
      interpreter::CreateArrayLiteralFlags::FlagsBits::decode(bytecode_flags);
  compiler::FeedbackSource feedback_source(feedback(), slot_index);

  compiler::ProcessedFeedback const& processed_feedback =
      broker()->GetFeedbackForArrayOrObjectLiteral(feedback_source);

  if (processed_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForArrayLiteral);
  }

  MaybeReduceResult result =
      TryBuildFastCreateObjectOrArrayLiteral(processed_feedback.AsLiteral());
  PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);

  if (interpreter::CreateArrayLiteralFlags::FastCloneSupportedBit::decode(
          bytecode_flags)) {
    // TODO(victorgomes): CreateShallowArrayLiteral should not need the
    // boilerplate descriptor. However the current builtin checks that the
    // feedback exists and fallsback to CreateArrayLiteral if it doesn't.
    return SetAccumulator(AddNewNode<CreateShallowArrayLiteral>(
        {}, constant_elements, feedback_source, literal_flags));
  } else {
    return SetAccumulator(AddNewNode<CreateArrayLiteral>(
        {}, constant_elements, feedback_source, literal_flags));
  }
}

ReduceResult MaglevGraphBuilder::VisitCreateArrayFromIterable() {
  ValueNode* iterable = GetAccumulator();
  return SetAccumulator(BuildCallBuiltinWithTaggedInputs<
                        Builtin::kIterableToListWithSymbolLookup>({iterable}));
}

ReduceResult MaglevGraphBuilder::VisitArrayDestructure() {
  ValueNode* receiver = GetAccumulator();
  uint32_t count = iterator_.GetRegisterCountOperand(1);
  interpreter::RegisterList outputs = iterator_.GetRegisterListOperand(0);

  ValueNode* undefined = GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* the_hole = GetRootConstant(RootIndex::kTheHoleValue);
  ValueNode* zero_index = GetTaggedIndexConstant(0);
  ValueNode* first_reg_node = GetSmiConstant(outputs.first_register().index());
  ValueNode* count_node = GetSmiConstant(count);
  ValueNode* minus_one_node = GetSmiConstant(-1);

  ValueNode* iterator;
  {
    LazyDeoptFrameScope lazy_deopt_scope(
        &reducer_, GetContext(),
        Builtin::kArrayDestructureLazyDeoptContinuation, {},
        base::VectorOf<ValueNode*>(
            {the_hole, the_hole, minus_one_node, first_reg_node, count_node}));
    // This is not allowed to return DoneWithAbort (i.e. unconditionally eager
    // deopt) without an eager continuation, since we have to populate the
    // remaining registers if it does. It can, however, lazy deopt, since the
    // continuation handles populating the interpreter registers.
    //
    // TODO(leszeks): This builtin is called "WithFeedback" but we are calling
    // it without feedback.
    GET_VALUE(
        iterator,
        BuildCallBuiltinWithTaggedInputs<Builtin::kGetIteratorWithFeedback>(
            {receiver, zero_index, zero_index, undefined}));
  }

  ValueNode* next_string = GetConstant(broker()->next_string());
  ValueNode* next_method;
  {
    LazyDeoptFrameScope lazy_deopt_scope(
        &reducer_, GetContext(),
        Builtin::kArrayDestructureLazyDeoptContinuation, {},
        base::VectorOf<ValueNode*>(
            {iterator, the_hole, minus_one_node, first_reg_node, count_node}));
    // This is not allowed to return DoneWithAbort (i.e. unconditionally eager
    // deopt) without an eager continuation, since we have to populate the
    // remaining registers if it does. It can, however, lazy deopt, since the
    // continuation handles populating the interpreter registers.
    //
    // TODO(leszeks): The "next" method is loaded without feedback.
    GET_VALUE(next_method,
              BuildCallBuiltinWithTaggedInputs<Builtin::kGetProperty>(
                  {iterator, next_string}));
  }

  if (count == 0) {
    LazyDeoptResultLocationScope result_location_scope(
        this, interpreter::Register::invalid_value(), 0);
    return BuildCallBuiltinWithTaggedInputs<Builtin::kIteratorClose>(
        {iterator});
  }

  ValueNode* true_node = GetBooleanConstant(true);
  ValueNode* false_node = GetBooleanConstant(false);

  Subgraph<MaglevGraphBuilder> subgraph(&reducer_, 2);
  Subgraph<MaglevGraphBuilder>::Variable var_iterator_is_done(0);
  Subgraph<MaglevGraphBuilder>::Variable var_element(1);
  subgraph.set(var_iterator_is_done, false_node);

  for (uint32_t i = 0; i < count; ++i) {
    ValueNode* index_node = GetSmiConstant(i);
    ValueNode* current_is_done = subgraph.get(var_iterator_is_done);

    CHECK_NO_ABORT(subgraph.WithFallback(
        {&var_iterator_is_done, &var_element},
        [&](Subgraph<MaglevGraphBuilder>::Label* iterator_is_done)
            -> ReduceResult {
          if (i == 0) {
            // On the first iteration we know the iterator isn't already done.
            DCHECK_EQ(current_is_done->Cast<RootConstant>()->index(),
                      RootIndex::kFalseValue);
          } else {
            CHECK_NO_ABORT(subgraph.GotoIfTrue<BranchIfRootConstant>(
                iterator_is_done, {current_is_done}, RootIndex::kTrueValue));
          }

          ValueNode* step_result;
          {
            LazyDeoptFrameScope lazy_deopt_scope(
                &reducer_, GetContext(),
                Builtin::kArrayDestructureLazyDeoptContinuation, {},
                base::VectorOf<ValueNode*>({iterator, next_method, index_node,
                                            first_reg_node, count_node}));
            // The lazy deopt continuation will write only from `i` up to count,
            // so change the lazy deopt result location to only include those
            // registers. This ensures that the `i` register values already
            // written with StoreRegister into the DeoptFrame are considered
            // "live" by the compiler.
            LazyDeoptResultLocationScope result_location_scope(this, outputs[i],
                                                               count - i);
            // This is not allowed to return DoneWithAbort (i.e. unconditionally
            // eager deopt) without an eager continuation, since we have to
            // populate the remaining registers if it does. It can, however,
            // lazy deopt, since the continuation handles populating the
            // interpreter registers.
            GET_VALUE(
                step_result,
                BuildCallBuiltinWithTaggedInputs<Builtin::kForOfNext>(
                    {iterator, next_method, undefined, GetSmiConstant(0)}));
          }
          CHECK_NO_ABORT(subgraph.GotoIfTrue<BranchIfRootConstant>(
              iterator_is_done, {step_result}, RootIndex::kTheHoleValue));
          subgraph.set(var_iterator_is_done, false_node);
          subgraph.set(var_element, step_result);
          return ReduceResult::Done();
        },
        [&]() -> ReduceResult {
          subgraph.set(var_iterator_is_done, true_node);
          subgraph.set(var_element, undefined);
          return ReduceResult::Done();
        }));
    StoreRegister(outputs[i], subgraph.get(var_element));
  }

  // If var_is_done is false, the iterator is not done yet, so we must close it.
  return subgraph.Branch(
      {},
      [&](BranchBuilder& builder) {
        return BuildBranchIfRootConstant(
            builder, subgraph.get(var_iterator_is_done), RootIndex::kTrueValue);
      },
      [&] { return ReduceResult::Done(); },
      [&]() -> ReduceResult {
        LazyDeoptResultLocationScope result_location_scope(
            this, interpreter::Register::invalid_value(), 0);
        return BuildCallBuiltinWithTaggedInputs<Builtin::kIteratorClose>(
            {iterator});
      });
}

ReduceResult MaglevGraphBuilder::VisitCreateEmptyArrayLiteral() {
  FeedbackSlot slot_index = GetSlotOperand(0);
  compiler::FeedbackSource feedback_source(feedback(), slot_index);
  compiler::ProcessedFeedback const& processed_feedback =
      broker()->GetFeedbackForArrayOrObjectLiteral(feedback_source);
  if (processed_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForArrayLiteral);
  }
  compiler::AllocationSiteRef site = processed_feedback.AsLiteral().value();

  broker()->dependencies()->DependOnElementsKind(site);
  ElementsKind kind = site.GetElementsKind();

  compiler::NativeContextRef native_context = broker()->target_native_context();
  compiler::MapRef map = native_context.GetInitialJSArrayMap(broker(), kind);
  // Initial JSArray map shouldn't have any in-object properties.
  SBXCHECK_EQ(map.GetInObjectProperties(), 0);
  VirtualObject* array;
  GET_VALUE_OR_ABORT(array, reducer_.CreateJSArray(map, map.instance_size(),
                                                   GetSmiConstant(0)));
  return SetAccumulator(reducer_.BuildInlinedAllocation(array));
}

std::optional<VirtualObject*>
MaglevGraphBuilder::TryReadBoilerplateForFastLiteral(
    compiler::JSObjectRef boilerplate, int max_depth, int* max_properties) {
  DCHECK_GE(max_depth, 0);
  DCHECK_GE(*max_properties, 0);

  if (max_depth == 0) return {};

  // Prevent concurrent migrations of boilerplate objects.
  compiler::JSHeapBroker::BoilerplateMigrationGuardIfNeeded
      boilerplate_access_guard(broker());

  // Now that we hold the migration lock, get the current map.
  compiler::MapRef boilerplate_map = boilerplate.map(broker());
  // Protect against concurrent changes to the boilerplate object by checking
  // for an identical value at the end of the compilation.
  broker()->dependencies()->DependOnObjectSlotValue(
      boilerplate, offsetof(HeapObject, map_), boilerplate_map);
  {
    compiler::OptionalMapRef current_boilerplate_map =
        boilerplate.map_direct_read(broker());
    if (!current_boilerplate_map.has_value() ||
        !current_boilerplate_map->equals(boilerplate_map)) {
      // TODO(leszeks): Emit an eager deopt for this case, so that we can
      // re-learn the boilerplate. This will be easier once we get rid of the
      // two-pass approach, since we'll be able to create the eager deopt here
      // and return a ReduceResult::DoneWithAbort().
      return {};
    }
  }

  // Bail out if the boilerplate map has been deprecated.  The map could of
  // course be deprecated at some point after the line below, but it's not a
  // correctness issue -- it only means the literal won't be created with the
  // most up to date map(s).
  if (boilerplate_map.is_deprecated()) return {};

  // We currently only support in-object properties.
  if (boilerplate.map(broker()).elements_kind() == DICTIONARY_ELEMENTS ||
      boilerplate.map(broker()).is_dictionary_map() ||
      !boilerplate.raw_properties_or_hash(broker()).has_value()) {
    return {};
  }
  {
    compiler::ObjectRef properties =
        *boilerplate.raw_properties_or_hash(broker());
    bool const empty =
        properties.IsSmi() ||
        properties.equals(MakeRef(
            broker(), local_isolate()->factory()->empty_fixed_array())) ||
        properties.equals(MakeRef(
            broker(),
            Cast<Object>(local_isolate()->factory()->empty_property_array())));
    if (!empty) return {};
  }

  compiler::OptionalFixedArrayBaseRef maybe_elements =
      boilerplate.elements(broker(), kRelaxedLoad);
  if (!maybe_elements.has_value()) return {};
  compiler::FixedArrayBaseRef boilerplate_elements = maybe_elements.value();
  broker()->dependencies()->DependOnObjectSlotValue(
      boilerplate, offsetof(JSObject, elements_), boilerplate_elements);
  const uint32_t elements_length = boilerplate_elements.length();

  VirtualObject* fast_literal;
  if (boilerplate_map.IsJSArrayMap()) {
    MaybeReduceResult fast_array = reducer_.CreateJSArray(
        boilerplate_map, boilerplate_map.instance_size(),
        GetConstant(boilerplate.AsJSArray().GetBoilerplateLength(broker())));
    CHECK(fast_array.HasValue());
    fast_literal = fast_array.value()->Cast<VirtualObject>();
  } else {
    fast_literal = reducer_.CreateJSObject(boilerplate_map);
  }

  int inobject_properties = boilerplate_map.GetInObjectProperties();

  // Compute the in-object properties to store first.
  int index = 0;
  for (InternalIndex i :
       InternalIndex::Range(boilerplate_map.NumberOfOwnDescriptors())) {
    PropertyDetails const property_details =
        boilerplate_map.GetPropertyDetails(broker(), i);
    if (property_details.location() != PropertyLocation::kField) continue;
    DCHECK_EQ(PropertyKind::kData, property_details.kind());
    if ((*max_properties)-- == 0) return {};

    int offset = boilerplate_map.GetInObjectPropertyOffset(index);
#ifdef DEBUG
    FieldIndex field_index =
        FieldIndex::ForDetails(*boilerplate_map.object(), property_details);
    DCHECK(field_index.is_inobject());
    DCHECK_EQ(index, field_index.property_index());
    DCHECK_EQ(field_index.offset(), offset);
#endif

    // The index is derived from the in-sandbox `NumberOfOwnDescriptors` value,
    // but the access is out-of-sandbox fast_literal fields.
    SBXCHECK_LT(index, inobject_properties);

    // Note: the use of RawInobjectPropertyAt (vs. the higher-level
    // GetOwnFastConstantDataProperty) here is necessary, since the underlying
    // value may be `uninitialized`, which the latter explicitly does not
    // support.
    compiler::OptionalObjectRef maybe_boilerplate_value =
        boilerplate.RawInobjectPropertyAt(
            broker(),
            FieldIndex::ForInObjectOffset(offset, FieldIndex::kTagged));
    if (!maybe_boilerplate_value.has_value()) return {};

    // Note: We don't need to take a compilation dependency verifying the value
    // of `boilerplate_value`, since boilerplate properties are constant after
    // initialization modulo map migration. We protect against concurrent map
    // migrations (other than elements kind transition, which don't affect us)
    // via the boilerplate_migration_access lock.
    compiler::ObjectRef boilerplate_value = maybe_boilerplate_value.value();

    if (IsUninitializedHole(*boilerplate_value.object())) {
      // It's fine to store the 'uninitialized' Hole into a Smi field since
      // it will get overwritten anyway.
      fast_literal->set(offset, GetConstant(boilerplate_value));
    } else if (boilerplate_value.IsJSObject()) {
      compiler::JSObjectRef boilerplate_object = boilerplate_value.AsJSObject();
      std::optional<VirtualObject*> maybe_object_value =
          TryReadBoilerplateForFastLiteral(boilerplate_object, max_depth - 1,
                                           max_properties);
      if (!maybe_object_value.has_value()) return {};
      fast_literal->set(offset, maybe_object_value.value());
    } else if (property_details.representation().IsDouble()) {
      if (boilerplate_value.IsHeapNumber()) {
        fast_literal->set(
            offset,
            reducer_.CreateHeapNumber(GetFloat64Constant(Float64::FromBits(
                boilerplate_value.AsHeapNumber().value_as_bits()))));
      } else {
        DCHECK(boilerplate_value.IsUninitializedHeapNumber());
        fast_literal->set(offset, reducer_.CreateUninitializedHeapNumber());
      }
    } else {
      fast_literal->set(offset, GetConstant(boilerplate_value));
    }
    index++;
  }

  // Fill inobject_properties with undefined.
  for (; index < inobject_properties; ++index) {
    DCHECK(!V8_MAP_PACKING_BOOL);
    // TODO(wenyuzhao): Fix incorrect MachineType when V8_MAP_PACKING is
    // enabled.
    int offset = boilerplate_map.GetInObjectPropertyOffset(index);
    fast_literal->set(offset, GetRootConstant(RootIndex::kUndefinedValue));
  }

  // Empty or copy-on-write elements just store a constant.
  compiler::MapRef elements_map = boilerplate_elements.map(broker());
  // Protect against concurrent changes to the boilerplate object by checking
  // for an identical value at the end of the compilation.
  broker()->dependencies()->DependOnObjectSlotValue(
      boilerplate_elements, offsetof(HeapObject, map_), elements_map);
  if (boilerplate_elements.length() == 0 ||
      elements_map.IsFixedCowArrayMap(broker())) {
    fast_literal->set(offsetof(JSObject, elements_),
                      GetConstant(boilerplate_elements));
  } else {
    // Compute the elements to store first (might have effects).
    if (boilerplate_elements.IsFixedDoubleArray()) {
      int const size = FixedDoubleArray::SizeFor(elements_length);
      if (size > kMaxRegularHeapObjectSize) return {};

      compiler::FixedDoubleArrayRef boilerplate_elements_as_fda =
          boilerplate_elements.AsFixedDoubleArray();

      // Only holes and undefined are HoleyFloat64, numbers stay Float64 so
      // that the shape follows the actual backing store contents.
      base::SmallVector<ValueNode*, 16> values;
      values.reserve(elements_length);
      bool has_hole = false;
      for (uint32_t i = 0; i < elements_length; i++) {
        Float64 value =
            boilerplate_elements_as_fda.GetFromImmutableFixedDoubleArray(i);
        if (value.is_undefined_or_hole_nan()) {
          has_hole = true;
          values.push_back(GetHoleyFloat64Constant(value));
        } else {
          values.push_back(GetFloat64Constant(value));
        }
      }

      base::Vector<ValueNode* const> elements = base::VectorOf(values);
      VirtualObject* elements_array =
          has_hole
              ? reducer_
                    .CreateFixedDoubleArray<VirtualHoleyFixedDoubleArrayShape>(
                        elements)
              : reducer_.CreateFixedDoubleArray<VirtualFixedDoubleArrayShape>(
                    elements);
      fast_literal->set(offsetof(JSObject, elements_), elements_array);
    } else {
      int const size = FixedArray::SizeFor(elements_length);
      if (size > kMaxRegularHeapObjectSize) return {};

      base::SmallVector<ValueNode*, 16> values(
          elements_length, GetRootConstant(RootIndex::kUndefinedValue));

      compiler::FixedArrayRef boilerplate_elements_as_fixed_array =
          boilerplate_elements.AsFixedArray();
      for (uint32_t i = 0; i < elements_length; ++i) {
        if ((*max_properties)-- == 0) return {};
        compiler::OptionalObjectRef element_value =
            boilerplate_elements_as_fixed_array.TryGet(broker(), i);
        if (!element_value.has_value()) return {};
        if (element_value->IsTheHole()) {
          values[i] = GetConstant(*element_value);
        } else if (element_value->IsJSObject()) {
          std::optional<VirtualObject*> object =
              TryReadBoilerplateForFastLiteral(element_value->AsJSObject(),
                                               max_depth - 1, max_properties);
          if (!object.has_value()) return {};
          values[i] = *object;
        } else {
          values[i] = GetConstant(*element_value);
        }
      }

      VirtualObject* elements =
          reducer_.CreateFixedArray(base::VectorOf(values));
      fast_literal->set(offsetof(JSObject, elements_), elements);
    }
  }

  return fast_literal;
}

ValueNode* MaglevGraphBuilder::BuildInlinedArgumentsElements(int start_index,
                                                             int length) {
  DCHECK(is_inline());
  if (length == 0) {
    return GetRootConstant(RootIndex::kEmptyFixedArray);
  }
  return reducer_.CreateFixedArray(
      base::VectorOf(&caller_details_->arguments[start_index + 1], length));
}

ValueNode* MaglevGraphBuilder::BuildInlinedUnmappedArgumentsElements(
    int mapped_count) {
  int length = argument_count_without_receiver();
  if (length == 0) {
    return GetRootConstant(RootIndex::kEmptyFixedArray);
  }

  base::SmallVector<ValueNode*, 16> values(
      length, GetRootConstant(RootIndex::kTheHoleValue));
  for (int i = mapped_count; i < length; i++) {
    values[i] = caller_details_->arguments[i + 1];
  }

  return reducer_.CreateFixedArray(base::VectorOf(values));
}

template <CreateArgumentsType type>
VirtualObject* MaglevGraphBuilder::BuildVirtualArgumentsObject() {
  switch (type) {
    case CreateArgumentsType::kMappedArguments:
      if (parameter_count_without_receiver() == 0) {
        // If there is no aliasing, the arguments object elements are not
        // special in any way, we can just return an unmapped backing store.
        if (is_inline()) {
          int length = argument_count_without_receiver();
          ValueNode* elements = BuildInlinedArgumentsElements(0, length);
          return reducer_.CreateArgumentsObject(
              broker()->target_native_context().sloppy_arguments_map(broker()),
              GetInt32Constant(length), elements, GetClosure());
        } else {
          ArgumentsLength* length =
              AddNewNodeNoInputConversion<ArgumentsLength>({});
          ValueNode* length_tagged;
          GET_VALUE(length_tagged, GetTaggedValue(length));
          ArgumentsElements* elements =
              AddNewNodeNoInputConversion<ArgumentsElements>(
                  {length_tagged}, CreateArgumentsType::kUnmappedArguments,
                  parameter_count_without_receiver());
          return reducer_.CreateArgumentsObject(
              broker()->target_native_context().sloppy_arguments_map(broker()),
              length, elements, GetClosure());
        }
      } else {
        // If the parameter count is zero, we should have used the unmapped
        // backing store.
        int param_count = parameter_count_without_receiver();
        DCHECK_GT(param_count, 0);
        int param_idx_in_ctxt = compilation_unit_->shared_function_info()
                                    .context_parameters_start() +
                                param_count - 1;
        // The {unmapped_elements} correspond to the extra arguments
        // (overapplication) that do not need be "mapped" to the actual
        // arguments. Mapped arguments are accessed via the context, whereas
        // unmapped arguments are simply accessed via this fixed array. See
        // SloppyArgumentsElements in src/object/arguments.h.
        if (is_inline()) {
          int length = argument_count_without_receiver();
          int mapped_count = std::min(param_count, length);
          ValueNode* unmapped_elements =
              BuildInlinedUnmappedArgumentsElements(mapped_count);
          VirtualObject* elements = reducer_.CreateMappedArgumentsElements(
              broker()->sloppy_arguments_elements_map(), mapped_count,
              GetContext(), unmapped_elements);
          for (int i = 0; i < mapped_count; i++, param_idx_in_ctxt--) {
            elements->set(SloppyArgumentsElements::OffsetOfElementAt(i),
                          GetInt32Constant(param_idx_in_ctxt));
          }
          return reducer_.CreateArgumentsObject(
              broker()->target_native_context().fast_aliased_arguments_map(
                  broker()),
              GetInt32Constant(length), elements, GetClosure());
        } else {
          DCHECK(CanAllocateSloppyArgumentElements());
          ArgumentsLength* length =
              AddNewNodeNoInputConversion<ArgumentsLength>({});
          ValueNode* length_tagged;
          GET_VALUE(length_tagged, GetTaggedValue(length));
          ArgumentsElements* unmapped_elements =
              AddNewNodeNoInputConversion<ArgumentsElements>(
                  {length_tagged}, CreateArgumentsType::kMappedArguments,
                  param_count);
          VirtualObject* elements = reducer_.CreateMappedArgumentsElements(
              broker()->sloppy_arguments_elements_map(), param_count,
              GetContext(), unmapped_elements);
          ValueNode* the_hole_value = GetConstant(broker()->the_hole_value());
          for (int i = 0; i < param_count; i++, param_idx_in_ctxt--) {
            ValueNode* value;
            ReduceResult result = Select(
                [&](BranchBuilder& builder) {
                  return BuildBranchIfInt32Compare(builder,
                                                   Operation::kLessThan,
                                                   GetInt32Constant(i), length);
                },
                [&] { return GetSmiConstant(param_idx_in_ctxt); },
                [&] { return the_hole_value; });
            // Cannot bail out, since we're comparing Int32Cosntant with
            // ArgumentsLength, so no input conversion can go wrong.
            GET_VALUE(value, result);
            elements->set(SloppyArgumentsElements::OffsetOfElementAt(i), value);
          }
          return reducer_.CreateArgumentsObject(
              broker()->target_native_context().fast_aliased_arguments_map(
                  broker()),
              length, elements, GetClosure());
        }
      }
    case CreateArgumentsType::kUnmappedArguments:
      if (is_inline()) {
        int length = argument_count_without_receiver();
        ValueNode* elements = BuildInlinedArgumentsElements(0, length);
        return reducer_.CreateArgumentsObject(
            broker()->target_native_context().strict_arguments_map(broker()),
            GetInt32Constant(length), elements);
      } else {
        ArgumentsLength* length =
            AddNewNodeNoInputConversion<ArgumentsLength>({});
        ValueNode* length_tagged;
        GET_VALUE(length_tagged, GetTaggedValue(length));
        ArgumentsElements* elements =
            AddNewNodeNoInputConversion<ArgumentsElements>(
                {length_tagged}, CreateArgumentsType::kUnmappedArguments,
                parameter_count_without_receiver());
        return reducer_.CreateArgumentsObject(
            broker()->target_native_context().strict_arguments_map(broker()),
            length, elements);
      }
    case CreateArgumentsType::kRestParameter:
      if (is_inline()) {
        int start_index = parameter_count_without_receiver();
        int length =
            std::max(0, argument_count_without_receiver() - start_index);
        ValueNode* elements =
            BuildInlinedArgumentsElements(start_index, length);
        return reducer_.CreateArgumentsObject(
            broker()->target_native_context().js_array_packed_elements_map(
                broker()),
            GetInt32Constant(length), elements);
      } else {
        ArgumentsLength* length =
            AddNewNodeNoInputConversion<ArgumentsLength>({});
        ValueNode* length_tagged;
        GET_VALUE(length_tagged, GetTaggedValue(length));
        ArgumentsElements* elements =
            AddNewNodeNoInputConversion<ArgumentsElements>(
                {length_tagged}, CreateArgumentsType::kRestParameter,
                parameter_count_without_receiver());
        RestLength* rest_length = AddNewNodeNoInputConversion<RestLength>(
            {}, parameter_count_without_receiver());
        return reducer_.CreateArgumentsObject(
            broker()->target_native_context().js_array_packed_elements_map(
                broker()),
            rest_length, elements);
      }
  }
  UNREACHABLE();
}

template <CreateArgumentsType type>
ReduceResult MaglevGraphBuilder::BuildAndAllocateArgumentsObject() {
  auto arguments = BuildVirtualArgumentsObject<type>();
  ValueNode* allocation;
  GET_VALUE_OR_ABORT(allocation, reducer_.BuildInlinedAllocation(arguments));
  return allocation;
}

MaybeReduceResult MaglevGraphBuilder::TryBuildFastCreateObjectOrArrayLiteral(
    const compiler::LiteralFeedback& feedback) {
  compiler::AllocationSiteRef site = feedback.value();
  if (!site.boilerplate(broker()).has_value()) return {};

  // First try to extract out the shape and values of the boilerplate, bailing
  // out on complex boilerplates.
  int max_properties = compiler::kMaxFastLiteralProperties;
  std::optional<VirtualObject*> maybe_value = TryReadBoilerplateForFastLiteral(
      *site.boilerplate(broker()), compiler::kMaxFastLiteralDepth,
      &max_properties);
  if (!maybe_value.has_value()) return {};

  // Then, use the collected information to actually create nodes in the graph.
  // TODO(leszeks): Add support for unwinding graph modifications, so that we
  // can get rid of this two pass approach.
  broker()->dependencies()->DependOnElementsKinds(site);
  return reducer_.BuildInlinedAllocation(*maybe_value);
}

ReduceResult MaglevGraphBuilder::VisitCreateObjectLiteral() {
  compiler::ObjectBoilerplateDescriptionRef boilerplate_desc =
      GetRefOperand<ObjectBoilerplateDescription>(0);
  FeedbackSlot slot_index = GetSlotOperand(1);
  int bytecode_flags = GetFlag8Operand(2);
  int literal_flags =
      interpreter::CreateObjectLiteralFlags::FlagsBits::decode(bytecode_flags);
  compiler::FeedbackSource feedback_source(feedback(), slot_index);

  compiler::ProcessedFeedback const& processed_feedback =
      broker()->GetFeedbackForArrayOrObjectLiteral(feedback_source);
  if (processed_feedback.IsInsufficient()) {
    return reducer_.EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForObjectLiteral);
  }

  MaybeReduceResult result =
      TryBuildFastCreateObjectOrArrayLiteral(processed_feedback.AsLiteral());
  PROCESS_AND_RETURN_IF_DONE(result, SetAccumulator);

  if (interpreter::CreateObjectLiteralFlags::FastCloneSupportedBit::decode(
          bytecode_flags)) {
    // TODO(victorgomes): CreateShallowObjectLiteral should not need the
    // boilerplate descriptor. However the current builtin checks that the
    // feedback exists and fallsback to CreateObjectLiteral if it doesn't.
    return SetAccumulator(AddNewNode<CreateShallowObjectLiteral>(
        {}, boilerplate_desc, feedback_source, literal_flags));
  } else {
    return SetAccumulator(AddNewNode<CreateObjectLiteral>(
        {}, boilerplate_desc, feedback_source, literal_flags));
  }
}

ReduceResult MaglevGraphBuilder::VisitCreateEmptyObjectLiteral() {
  compiler::NativeContextRef native_context = broker()->target_native_context();
  compiler::MapRef map =
      native_context.object_function(broker()).initial_map(broker());
  DCHECK(!map.is_dictionary_map());
  DCHECK(!map.IsInobjectSlackTrackingInProgress());
  return SetAccumulator(
      reducer_.BuildInlinedAllocation(reducer_.CreateJSObject(map)));
}

ReduceResult MaglevGraphBuilder::VisitCloneObject() {
  // CloneObject <source_idx> <flags> <feedback_slot>
  ValueNode* source = LoadRegister(0);
  ValueNode* flags =
      GetSmiConstant(interpreter::CreateObjectLiteralFlags::FlagsBits::decode(
          GetFlag8Operand(1)));
  FeedbackSlot slot = GetSlotOperand(2);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  return SetAccumulator(
      BuildCallBuiltinWithTaggedInputs<Builtin::kCloneObjectIC>(
          {source, flags}, feedback_source));
}

ReduceResult MaglevGraphBuilder::VisitGetTemplateObject() {
  // GetTemplateObject <descriptor_idx> <literal_idx>
  compiler::SharedFunctionInfoRef shared_function_info =
      compilation_unit_->shared_function_info();
  ValueNode* description = GetConstant(GetRefOperand<HeapObject>(0));
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  const compiler::ProcessedFeedback& feedback =
      broker()->GetFeedbackForTemplateObject(feedback_source);
  if (feedback.IsInsufficient()) {
    return SetAccumulator(AddNewNode<GetTemplateObject>(
        {description}, shared_function_info, feedback_source));
  }
  compiler::JSArrayRef template_object = feedback.AsTemplateObject().value();
  SetAccumulator(GetConstant(template_object));
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryBuildInlinedAllocatedClosure(
    compiler::SharedFunctionInfoRef shared_function_info,
    compiler::FeedbackCellRef feedback_cell) {
  compiler::MapRef cell_map = feedback_cell.map(broker());
  DCHECK(cell_map.equals(broker()->no_closures_cell_map()) ||
         cell_map.equals(broker()->one_closure_cell_map()) ||
         cell_map.equals(broker()->many_closures_cell_map()));
  if (!cell_map.equals(broker()->many_closures_cell_map()) ||
      IsClassConstructor(shared_function_info.kind())) {
    return {};
  }

  compiler::MapRef function_map =
      broker()->target_native_context().GetFunctionMapFromIndex(
          broker(), shared_function_info.function_map_index());
  DCHECK(!function_map.IsInobjectSlackTrackingInProgress());
  DCHECK(!function_map.is_dictionary_map());
  DCHECK_NE(feedback_cell.dispatch_handle(), kNullJSDispatchHandle);

  ValueNode* dispatch_handle = AddNewNodeNoInputConversion<LoadUint32>(
      {GetConstant(feedback_cell)},
      static_cast<int>(offsetof(FeedbackCell, dispatch_handle_)));

  VirtualObject* closure = reducer_.CreateJSFunction(
      function_map, shared_function_info, feedback_cell, GetContext(),
      dispatch_handle, compilation_unit_->specialization_context(),
      GetCurrentScopeInfo());
  return reducer_.BuildInlinedAllocation(closure);
}

ReduceResult MaglevGraphBuilder::VisitCreateClosure() {
  compiler::SharedFunctionInfoRef shared_function_info =
      GetRefOperand<SharedFunctionInfo>(0);
  compiler::FeedbackCellRef feedback_cell = feedback().GetClosureFeedbackCell(
      broker(), iterator_.GetFeedbackSlotOperand(1));
  uint32_t flags = GetFlag8Operand(2);

  if (interpreter::CreateClosureFlags::FastNewClosureBit::decode(flags)) {
    MaybeReduceResult inlined =
        TryBuildInlinedAllocatedClosure(shared_function_info, feedback_cell);
    if (inlined.IsDone()) {
      return SetAccumulator(inlined.Checked());
    }
    return SetAccumulator(AddNewNode<FastCreateClosure>(
        {GetContext()}, shared_function_info, feedback_cell,
        compilation_unit_->specialization_context(), GetCurrentScopeInfo()));
  } else {
    return SetAccumulator(AddNewNode<CreateClosure>(
        {GetContext()}, shared_function_info, feedback_cell,
        compilation_unit_->specialization_context(), GetCurrentScopeInfo()));
  }
}

MaybeReduceResult MaglevGraphBuilder::TryBuildInlinedAllocatedContext(
    compiler::MapRef map, int context_length, compiler::ScopeInfoRef scope,
    ValueNode* extension) {
  const int kContextAllocationLimit = 16;
  if (context_length > kContextAllocationLimit) return {};
  DCHECK_GE(context_length, Context::MIN_CONTEXT_SLOTS);
  VirtualObject* context = reducer_.CreateContext(map, context_length, scope,
                                                  GetContext(), extension);
  Allocation* allocation;
  GET_VALUE_OR_ABORT(allocation, reducer_.BuildInlinedAllocation(context));
  reducer_.RecordTypeNoAbort(allocation, NodeType::kContext);
  return allocation;
}

ReduceResult MaglevGraphBuilder::VisitCreateBlockContext() {
  // CreateBlockContext <scope_info_idx>
  compiler::ScopeInfoRef scope_info = GetRefOperand<ScopeInfo>(0);
  compiler::MapRef map =
      broker()->target_native_context().block_context_map(broker());

  auto done = [&](ValueNode* res) {
    SetAccumulator(res);
    accumulator_scope_info_ = GetCurrentScopeInfo().Push(scope_info);
  };

  PROCESS_AND_RETURN_IF_DONE(TryBuildInlinedAllocatedContext(
                                 map, scope_info.ContextLength(), scope_info),
                             done);
  // Fallback.
  done(BuildCallRuntime(Runtime::kPushBlockContext, {GetConstant(scope_info)})
           .value());
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateCatchContext() {
  // CreateCatchContext <exception> <scope_info_idx>
  ValueNode* exception = LoadRegister(0);
  compiler::ScopeInfoRef scope_info = GetRefOperand<ScopeInfo>(1);

  Allocation* allocation;
  GET_VALUE_OR_ABORT(
      allocation,
      TryBuildInlinedAllocatedContext(
          broker()->target_native_context().catch_context_map(broker()),
          Context::MIN_CONTEXT_EXTENDED_SLOTS, scope_info, exception));

  SetAccumulator(allocation);
  accumulator_scope_info_ = GetCurrentScopeInfo().Push(scope_info);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateFunctionContext() {
  compiler::ScopeInfoRef info = GetRefOperand<ScopeInfo>(0);
  uint32_t slot_count = iterator_.GetUnsignedImmediateOperand(1);
  compiler::MapRef map =
      broker()->target_native_context().function_context_map(broker());

  auto done = [&](ValueNode* res) {
    SetAccumulator(res);
    accumulator_scope_info_ = GetCurrentScopeInfo().Push(info);
  };

  PROCESS_AND_RETURN_IF_DONE(
      TryBuildInlinedAllocatedContext(
          map, slot_count + Context::MIN_CONTEXT_SLOTS, info),
      done);
  // Fallback.
  done(AddNewNodeNoInputConversion<CreateFunctionContext>(
      {GetContext()}, info, slot_count, ScopeType::FUNCTION_SCOPE));
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateFunctionContextWithCells() {
  return VisitCreateFunctionContext();
}

ReduceResult MaglevGraphBuilder::VisitCreateEvalContext() {
  compiler::ScopeInfoRef info = GetRefOperand<ScopeInfo>(0);
  uint32_t slot_count = iterator_.GetUnsignedImmediateOperand(1);
  compiler::MapRef map =
      broker()->target_native_context().eval_context_map(broker());

  auto done = [&](ValueNode* res) {
    SetAccumulator(res);
    accumulator_scope_info_ = GetCurrentScopeInfo().Push(info);
  };

  PROCESS_AND_RETURN_IF_DONE(
      TryBuildInlinedAllocatedContext(
          map, slot_count + Context::MIN_CONTEXT_SLOTS, info),
      done);
  if (slot_count <= static_cast<uint32_t>(
                        ConstructorBuiltins::MaximumFunctionContextSlots())) {
    done(AddNewNodeNoInputConversion<CreateFunctionContext>(
        {GetContext()}, info, slot_count, ScopeType::EVAL_SCOPE));
  } else {
    done(BuildCallRuntime(Runtime::kNewFunctionContext, {GetConstant(info)})
             .value());
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateWithContext() {
  // CreateWithContext <register> <scope_info_idx>
  ValueNode* object = LoadRegister(0);
  compiler::ScopeInfoRef scope_info = GetRefOperand<ScopeInfo>(1);

  Allocation* allocation;
  GET_VALUE_OR_ABORT(
      allocation,
      TryBuildInlinedAllocatedContext(
          broker()->target_native_context().with_context_map(broker()),
          Context::MIN_CONTEXT_EXTENDED_SLOTS, scope_info, object));

  SetAccumulator(allocation);
  accumulator_scope_info_ = GetCurrentScopeInfo().Push(scope_info);
  return ReduceResult::Done();
}

bool MaglevGraphBuilder::CanAllocateSloppyArgumentElements() {
  return SloppyArgumentsElements::SizeFor(parameter_count()) <=
         kMaxRegularHeapObjectSize;
}

bool MaglevGraphBuilder::CanAllocateInlinedArgumentElements() {
  DCHECK(is_inline());
  return FixedArray::SizeFor(argument_count_without_receiver()) <=
         kMaxRegularHeapObjectSize;
}

ReduceResult MaglevGraphBuilder::VisitCreateMappedArguments() {
  compiler::SharedFunctionInfoRef shared =
      compilation_unit_->shared_function_info();
  if (!shared.object()->has_duplicate_parameters()) {
    if (((is_inline() && CanAllocateInlinedArgumentElements()) ||
         (!is_inline() && CanAllocateSloppyArgumentElements()))) {
      return SetAccumulator(BuildAndAllocateArgumentsObject<
                            CreateArgumentsType::kMappedArguments>());
    } else if (!is_inline()) {
      SetAccumulator(
          BuildCallBuiltin<Builtin::kFastNewSloppyArguments>({GetClosure()}));
      return ReduceResult::Done();
    }
  }
  // Generic fallback.
  SetAccumulator(
      BuildCallRuntime(Runtime::kNewSloppyArguments, {GetClosure()}).value());
  ForceEscapeInlinedArguments();
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateUnmappedArguments() {
  if (!is_inline() || CanAllocateInlinedArgumentElements()) {
    return SetAccumulator(BuildAndAllocateArgumentsObject<
                          CreateArgumentsType::kUnmappedArguments>());
  }
  // Generic fallback.
  SetAccumulator(
      BuildCallRuntime(Runtime::kNewStrictArguments, {GetClosure()}).value());
  ForceEscapeInlinedArguments();
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitCreateRestParameter() {
  if (!is_inline() || CanAllocateInlinedArgumentElements()) {
    return SetAccumulator(
        BuildAndAllocateArgumentsObject<CreateArgumentsType::kRestParameter>());
  }
  // Generic fallback.
  SetAccumulator(
      BuildCallRuntime(Runtime::kNewRestParameter, {GetClosure()}).value());
  ForceEscapeInlinedArguments();
  return ReduceResult::Done();
}

void MaglevGraphBuilder::PeelLoop() {
  int loop_header = iterator_.current_offset();
  DCHECK(loop_headers_to_peel_.Contains(loop_header));
  DCHECK(!in_peeled_iteration());
  peeled_iteration_count_ = v8_flags.maglev_optimistic_peeled_loops ? 2 : 1;
  any_peeled_loop_ = true;
  allow_loop_peeling_ = false;
  TRACE("  * Begin loop peeling....");
  while (in_peeled_iteration()) {
    BuildLoopForPeeling();
  }
  // Emit the actual (not peeled) loop if needed.
  if (loop_header == iterator_.current_offset()) {
    BuildLoopForPeeling();
  }
  allow_loop_peeling_ = true;
}

BasicBlock* MaglevGraphBuilder::FinishInlinedBlockForCaller(
    ControlNode* control_node, ZoneVector<Node*> rem_nodes_in_call_block) {
  BasicBlock* result = current_block();
  reducer_.FlushNodesToBlock();
  set_current_block(nullptr);
  for (Node* n : rem_nodes_in_call_block) {
    if (n == nullptr) continue;
    n->set_owner(result);
    result->nodes().push_back(n);
  }
  control_node->set_owner(result);
  CHECK_NULL(result->control_node());
  result->set_control_node(control_node);

  // Add the final block to the graph.
  graph_->Add(result);
  return result;
}

void MaglevGraphBuilder::BuildLoopForPeeling() {
  int loop_header = iterator_.current_offset();
  DCHECK(loop_headers_to_peel_.Contains(loop_header));
  // Since peeled loops do not start with a loop merge state, we need to
  // explicitly enter e loop effect tracking scope for the peeled iteration.
  bool track_peeled_effects =
      v8_flags.maglev_optimistic_peeled_loops && peeled_iteration_count_ == 2;
  if (track_peeled_effects) {
    BeginLoopEffects(loop_header);
  }

#ifdef DEBUG
  bool was_in_peeled_iteration = in_peeled_iteration();
#endif  // DEBUG

  while (iterator_.current_bytecode() != interpreter::Bytecode::kJumpLoop) {
    local_isolate_->heap()->Safepoint();
    // TODO(marja): Simplify this. Figure out when / how stop iterating, instead
    // of marking the bytecode dead. Remove decremented_predecessor_offsets_
    // handling.
    if (VisitSingleBytecode().IsDoneWithAbort()) {
      MarkBytecodeDead();
    }
    iterator_.Advance();
  }

  // VisitJumpLoop
  if (VisitSingleBytecode().IsDoneWithAbort()) {
    MarkBytecodeDead();
  }

  DCHECK_EQ(was_in_peeled_iteration, in_peeled_iteration());
  if (!in_peeled_iteration()) {
    return;
  }

  // In case the peeled iteration was mergeable (see TryMergeLoop) or the
  // JumpLoop was dead, we are done.
  if (!current_block()) {
    decremented_predecessor_offsets_.clear();
    KillPeeledLoopTargets(peeled_iteration_count_);
    peeled_iteration_count_ = 0;
    if (track_peeled_effects) {
      EndLoopEffects(loop_header);
    }
    return;
  }

  peeled_iteration_count_--;

  // After processing the peeled iteration and reaching the `JumpLoop`, we
  // re-process the loop body. For this, we need to reset the graph building
  // state roughly as if we didn't process it yet.

  // Reset position in exception handler table to before the loop.
  HandlerTable table(*bytecode().object());
  while (next_handler_table_index_ > 0) {
    int start = table.GetRangeStart(next_handler_table_index_ - 1);
    if (start < loop_header) break;
    next_handler_table_index_--;
  }

  // Re-create catch handler merge states.
  for (int offset = loop_header; offset <= iterator_.current_offset();
       ++offset) {
    if (auto& merge_state = merge_states_[offset]) {
      if (merge_state->is_exception_handler()) {
        merge_state = MergePointInterpreterFrameState::NewForCatchBlock(
            *compilation_unit_, merge_state->frame_state().liveness(), offset,
            merge_state->exception_handler_was_used(),
            merge_state->catch_block_context_register(), graph_,
            merge_state->context_scope_info(),
            resumable_context_may_change_ ? nullptr : initial_context_);

      } else {
        // We only peel innermost loops.
        DCHECK(!merge_state->is_loop());
        merge_state = nullptr;
      }
    }
    new (&jump_targets_[offset]) BasicBlockRef();
  }

  // Reset predecessors as if the loop body had not been visited.
  for (int offset : decremented_predecessor_offsets_) {
    DCHECK_GE(offset, loop_header);
    if (offset <= iterator_.current_offset()) {
      UpdatePredecessorCount(offset, 1);
    }
  }
  decremented_predecessor_offsets_.clear();

  DCHECK(current_block());
  // Finish tracking the peeled iteration's effects before creating the loop
  // header merge state so `EndLoopEffects` does not attach them to the loop.
  LoopEffects* peeled_effects = nullptr;
  if (track_peeled_effects) {
    peeled_effects = loop_effects_;
    EndLoopEffects(loop_header);
  }
  // After resetting, the actual loop header always has exactly 2
  // predecessors: the two copies of `JumpLoop`.
  InitializePredecessorCount(loop_header, 2);
  merge_states_[loop_header] = MergePointInterpreterFrameState::NewForLoop(
      *compilation_unit_, is_inline(), graph(), loop_header, 2,
      GetInLivenessFor(loop_header),
      &bytecode_analysis_.GetLoopInfoFor(loop_header),
      /* has_been_peeled */ true);

  BasicBlock* block = FinishBlockNoAbort<Jump>({}, &jump_targets_[loop_header]);
  // If we ever want more peelings, we should ensure that only the last one
  // creates a loop header.
  DCHECK_LE(peeled_iteration_count_, 1);
  DCHECK_IMPLIES(in_peeled_iteration(),
                 v8_flags.maglev_optimistic_peeled_loops);
  merge_states_[loop_header]->InitializeLoop(
      graph(), is_tracing(), *compilation_unit_, current_interpreter_frame_,
      block, GetCurrentScopeInfo(), in_peeled_iteration(), peeled_effects);

  DCHECK_NE(iterator_.current_offset(), loop_header);
  iterator_.SetOffset(loop_header);
}

void MaglevGraphBuilder::BeginLoopEffects(int loop_header) {
  loop_effects_stack_.push_back(zone()->New<LoopEffects>(loop_header, zone()));
  loop_effects_ = loop_effects_stack_.back();
}

void MaglevGraphBuilder::EndLoopEffects(int loop_header) {
  DCHECK_EQ(loop_effects_, loop_effects_stack_.back());
  DCHECK_EQ(loop_effects_->loop_header, loop_header);
  // TODO(olivf): Update merge states dominated by the loop header with
  // information we know to be unaffected by the loop.
  if (merge_states_[loop_header] && merge_states_[loop_header]->is_loop()) {
    DCHECK(is_loop_effect_tracking_enabled());
    merge_states_[loop_header]->AsLoopHeader()->set_loop_effects(loop_effects_);
  }
  if (loop_effects_stack_.size() > 1) {
    LoopEffects* inner_effects = loop_effects_;
    loop_effects_ = *(loop_effects_stack_.end() - 2);
    loop_effects_->Merge(inner_effects);
  } else {
    loop_effects_ = nullptr;
  }
  loop_effects_stack_.pop_back();
}

ReduceResult MaglevGraphBuilder::VisitJumpLoop() {
  const uint32_t relative_jump_bytecode_offset =
      iterator_.GetUnsignedImmediateOperand(0);
  const int32_t loop_offset = iterator_.GetImmediateOperand(1);
  const FeedbackSlot feedback_slot = iterator_.GetSlotOperand(2);
  int target = iterator_.GetJumpTargetOffset();
  BytecodeOffset jump_loop_osr_offset =
      BytecodeOffset(iterator_.current_offset());

  if (V8_LIKELY(!v8_flags.disable_loop_stack_checks)) {
    bool osr =
        ShouldEmitOsrInterruptBudgetChecks(feedback_slot, jump_loop_osr_offset);
    if (ShouldEmitInterruptBudgetChecks()) {
      int reduction = relative_jump_bytecode_offset *
                      v8_flags.osr_from_maglev_interrupt_scale_factor;
      BytecodeOffset osr_offset =
          osr ? jump_loop_osr_offset : BytecodeOffset::None();
      FeedbackSlot slot = osr ? feedback_slot : FeedbackSlot::Invalid();
      RETURN_IF_ABORT(AddNewNode<ReduceInterruptBudgetForLoop>(
          {GetFeedbackCell()}, reduction > 0 ? reduction : 1, osr_offset,
          loop_offset, slot));
    } else {
      RETURN_IF_ABORT(AddNewNode<HandleNoHeapWritesInterrupt>({}));
    }
  }

  bool is_peeled_loop = loop_headers_to_peel_.Contains(target);
  auto FinishLoopBlock = [&]() {
    return FinishBlockNoAbort<JumpLoop>({}, jump_targets_[target].block_ptr());
  };
  if (is_peeled_loop && in_peeled_iteration()) {
    ClobberAccumulator();
    if (in_optimistic_peeling_iteration()) {
      // Let's see if we can finish this loop without peeling it.
      if (!merge_states_[target]->AsLoopHeader()->TryMergeLoop(
              broker(), graph(), is_tracing(), *compilation_unit(),
              current_interpreter_frame_, FinishLoopBlock)) {
        merge_states_[target]->MergeDeadLoop(*compilation_unit());
      }
      if (is_loop_effect_tracking_enabled()) {
        EndLoopEffects(target);
      }
    }
  } else {
    // The header of such a loop has no Phi for the context, and the merge does
    // not compare the context of the back edge.
    DCHECK_IMPLIES(merge_states_[target]->is_resumable_loop() &&
                       !resumable_context_may_change_,
                   GetContext() == initial_context_);
    BasicBlock* block = FinishLoopBlock();
    merge_states_[target]->AsLoopHeader()->MergeLoop(
        graph(), is_tracing(), *compilation_unit(), current_interpreter_frame_,
        block);
    block->set_predecessor_id(merge_states_[target]->predecessor_count() - 1);
    if (is_peeled_loop) {
      DCHECK(!in_peeled_iteration());
    }
    if (is_loop_effect_tracking_enabled()) {
      EndLoopEffects(target);
    }
  }
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitJump() {
  BasicBlock* block = FinishBlockNoAbort<Jump>(
      {}, &jump_targets_[iterator_.GetJumpTargetOffset()]);
  MergeIntoFrameState(block, iterator_.GetJumpTargetOffset());
  DCHECK_EQ(current_block(), nullptr);
  DCHECK_LT(next_offset(), bytecode().length());
  return ReduceResult::Done();
}
ReduceResult MaglevGraphBuilder::VisitJumpConstant() { return VisitJump(); }
ReduceResult MaglevGraphBuilder::VisitJumpIfNullConstant() {
  return VisitJumpIfNull();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfNotNullConstant() {
  return VisitJumpIfNotNull();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfUndefinedConstant() {
  return VisitJumpIfUndefined();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfNotUndefinedConstant() {
  return VisitJumpIfNotUndefined();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfUndefinedOrNullConstant() {
  return VisitJumpIfUndefinedOrNull();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfTrueConstant() {
  return VisitJumpIfTrue();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfFalseConstant() {
  return VisitJumpIfFalse();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfJSReceiverConstant() {
  return VisitJumpIfJSReceiver();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfForInDoneConstant() {
  return VisitJumpIfForInDone();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfToBooleanTrueConstant() {
  return VisitJumpIfToBooleanTrue();
}
ReduceResult MaglevGraphBuilder::VisitJumpIfToBooleanFalseConstant() {
  return VisitJumpIfToBooleanFalse();
}

void MaglevGraphBuilder::MergeIntoFrameState(BasicBlock* predecessor,
                                             int target) {
  if (merge_states_[target] == nullptr) {
    // If there's no target frame state, allocate a new one.
    merge_states_[target] = MergePointInterpreterFrameState::New(
        *compilation_unit_, current_interpreter_frame_, target,
        predecessor_count(target), predecessor, GetInLivenessFor(target),
        GetCurrentScopeInfo());

  } else {
    // If there already is a frame state, merge.
    DCHECK_IMPLIES(
        merge_states_[target]->has_context_scope_info(),
        merge_states_[target]->context_scope_info() == GetCurrentScopeInfo());
    merge_states_[target]->Merge(graph(), is_tracing(), *compilation_unit(),
                                 current_interpreter_frame_, predecessor,
                                 GetCurrentScopeInfo());
  }
}

void MaglevGraphBuilder::SetCurrentScopeInfo(ContextScopeInfo scope_info) {
  DCHECK(scope_info.has_value());
  if (v8_flags.trace_maglev_scope_info) {
    int offset = iterator_.done() ? -1 : iterator_.current_offset();
    TRACE("  [ScopeInfo] Activated " << scope_info.value() << " at offset "
                                     << offset);
  }
  register_scope_infos_[interpreter::Register::current_context()] = scope_info;
}

void MaglevGraphBuilder::MergeDeadIntoFrameState(int target,
                                                 bool is_fallthrough) {
  // If there already is a frame state, merge.
  auto& merge_state = merge_states_[target];
  if (merge_state) {
    DCHECK_EQ(merge_states_[target]->predecessor_count(),
              predecessor_count(target));
    merge_state->MergeDead(*compilation_unit_);
    if (merge_state->is_resumable_loop() &&
        !merge_state->has_context_scope_info()) {
      merge_state->set_context_scope_info(GetCurrentScopeInfo());
    }
  }
  // Track scope infos for revived mergepoints. Skip the "fallthrough" patch
  // since it's just unnecessarily expensive to stash away to scope infos.
  if (!is_fallthrough && is_resumable_function_) {
    if (merge_state == nullptr) {
      auto jump_it = dead_scope_infos_.find(target);
      if (jump_it == dead_scope_infos_.end()) {
        if (v8_flags.trace_maglev_scope_info) {
          TRACE("  [ScopeInfo] MergeDeadIntoFrameState("
                << target << ") adding to dead_scope_infos_ from "
                << iterator_.current_offset());
        }
        dead_scope_infos_.insert({target, GetCurrentScopeInfo()});
      } else {
        // When inlining a generator, VisitSwitchOnGeneratorState marks all
        // ResumeGenerator targets dead from offset 0 (before
        // CreateFunctionContext or inner scopes), which can disagree with
        // dead jumps after ResumeGenerator.
        DCHECK_IMPLIES(!is_inline(), jump_it->second == GetCurrentScopeInfo());
      }
    } else if (merge_state->has_context_scope_info()) {
      // At inline_exit_offset() (or after dead ResumeGenerator targets in
      // inlined generators), dead returns from different inner scopes can merge
      // with different ScopeInfos.
      DCHECK_IMPLIES(!is_inline(), merge_state->context_scope_info() ==
                                       GetCurrentScopeInfo());
    }
  }
  // If there is no merge state yet, don't create one, but just reduce the
  // number of possible predecessors to zero.
  DecrementDeadPredecessorAndAccountForPeeling(target);
}

void MaglevGraphBuilder::MergeDeadLoopIntoFrameState(int target) {
  // Check if the Loop entry is dead already (e.g. an outer loop from OSR).
  if (V8_UNLIKELY(!merge_states_[target]) && predecessor_count(target) == 0) {
    static_assert(kLoopsMustBeEnteredThroughHeader);
    return;
  }
  // If there already is a frame state, merge.
  if (V8_LIKELY(merge_states_[target])) {
    DCHECK_EQ(merge_states_[target]->predecessor_count(),
              predecessor_count(target));
    if (is_loop_effect_tracking_enabled()) {
      EndLoopEffects(target);
    }
    merge_states_[target]->MergeDeadLoop(*compilation_unit_);
  }
  // If there is no merge state yet, don't create one, but just reduce the
  // number of possible predecessors to zero.
  DecrementDeadPredecessorAndAccountForPeeling(target);
}

void MaglevGraphBuilder::MergeIntoInlinedReturnFrameStateForReturn(
    BasicBlock* predecessor) {
  int target = inline_exit_offset();
  if (merge_states_[target] == nullptr) {
    // All returns should have the same liveness, which is that only the
    // accumulator is live.
    const compiler::BytecodeLivenessState* liveness = GetInLiveness();
    DCHECK(liveness->AccumulatorIsLive());
    DCHECK_EQ(liveness->live_value_count(), 1);

    // If there's no target frame state, allocate a new one.
    merge_states_[target] = MergePointInterpreterFrameState::New(
        *compilation_unit_, current_interpreter_frame_, target,
        predecessor_count(target), predecessor, liveness,
        GetCurrentScopeInfo());

  } else {
    // Again, all returns should have the same liveness, so double check this.
    DCHECK(GetInLiveness()->Equals(
        *merge_states_[target]->frame_state().liveness()));
    merge_states_[target]->Merge(graph(), is_tracing(), *compilation_unit(),
                                 current_interpreter_frame_, predecessor,
                                 GetCurrentScopeInfo());
  }
}

void MaglevGraphBuilder::MergeIntoInlinedReturnFrameStateForSuspendGenerator(
    BasicBlock* predecessor) {
  int target = inline_exit_offset();
  if (merge_states_[target] == nullptr) {
    // All returns should have the same liveness, which is that only the
    // accumulator is live.
    const compiler::BytecodeLivenessState* liveness = GetInLiveness();
    DCHECK(liveness->AccumulatorIsLive());

    // SuspendGenerator can have multiple inputs, and thus {liveness} can have
    // multiple live_value_count. That being said, we don't need to merge any
    // of them at {target}. We thus create a fake liveness that only contains
    // the accumulator live, which will be used for the merge at {target}.
    DCHECK_EQ(iterator_.current_bytecode(),
              interpreter::Bytecode::kSuspendGenerator);
    compiler::BytecodeLivenessState* fake_liveness =
        zone()->New<compiler::BytecodeLivenessState>(liveness->register_count(),
                                                     zone());
    fake_liveness->MarkAccumulatorLive();
    liveness = fake_liveness;

    // If there's no target frame state, allocate a new one.
    merge_states_[target] = MergePointInterpreterFrameState::New(
        *compilation_unit_, current_interpreter_frame_, target,
        predecessor_count(target), predecessor, liveness,
        GetCurrentScopeInfo());

  } else {
    // Just checking that the accumulator is currently live, since this the
    // only thing that we've set in our fake liveness above.
    DCHECK(GetInLiveness()->AccumulatorIsLive());
    DCHECK(
        merge_states_[target]->frame_state().liveness()->AccumulatorIsLive());
    DCHECK_EQ(
        merge_states_[target]->frame_state().liveness()->live_value_count(), 1);
    merge_states_[target]->Merge(graph(), is_tracing(), *compilation_unit(),
                                 current_interpreter_frame_, predecessor,
                                 GetCurrentScopeInfo());
  }
}

void MaglevGraphBuilder::MarkBranchDeadAndJumpIfNeeded(bool is_jump_taken) {
  int jump_offset = iterator_.GetJumpTargetOffset();
  if (is_jump_taken) {
    BasicBlock* block =
        FinishBlockNoAbort<Jump>({}, &jump_targets_[jump_offset]);
    MergeDeadIntoFrameState(next_offset());
    MergeIntoFrameState(block, jump_offset);
  } else {
    MergeDeadIntoFrameState(jump_offset);
  }
}

#ifdef DEBUG
namespace {
bool IsNumberRootConstant(RootIndex root_index) {
  switch (root_index) {
#define CASE(type, name, label) case RootIndex::k##label:
    SMI_ROOT_LIST(CASE)
    STRONG_READ_ONLY_HEAP_NUMBER_ROOT_LIST(CASE)
    return true;
    default:
      return false;
  }
#undef CASE
}
}  // namespace
#endif

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfRootConstant(
    BranchBuilderT& builder, ValueNode* node, RootIndex root_index) {
  // We assume that Maglev never emits a comparison to a root number.
  DCHECK(!IsNumberRootConstant(root_index));

  // If the node we're checking is in the accumulator, swap it in the branch
  // with the checked value. Cache whether we want to swap, since after we've
  // swapped the accumulator isn't the original node anymore.
  typename BranchBuilderT::PatchAccumulatorInBranchScope scope(builder, node,
                                                               root_index);

  if (node->is_holey_float64()) {
    if (root_index == RootIndex::kUndefinedValue) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      return builder.template Build<BranchIfFloat64IsUndefinedOrHole>({node});
#else
      return builder.template Build<BranchIfFloat64IsHole>({node});
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    }
    return builder.AlwaysFalse();
  }

  NodeType node_type;
  switch (CheckType(node, NodeType::kNumber, &node_type)) {
    case CheckTypeResult::kEmpty:
      return builder.BuildAbort(AbortReason::kUnreachable);
    case CheckTypeResult::kTrue:
      return builder.AlwaysFalse();
    case CheckTypeResult::kFalse:
      break;
  }
  CHECK(node->is_tagged());

  if (root_index != RootIndex::kTrueValue &&
      root_index != RootIndex::kFalseValue &&
      NodeTypeIs(node_type, NodeType::kBoolean, NodeTypeIsVariant::kDefault)) {
    return builder.AlwaysFalse();
  }

  while (LogicalNot* logical_not = node->TryCast<LogicalNot>()) {
    // Bypassing logical not(s) on the input and swapping true/false
    // destinations.
    node = logical_not->ValueInput().node();
    builder.SwapTargets();
  }

  if (std::optional<bool> result =
          reducer_.TryFoldReferenceEqual(node, root_index)) {
    return builder.FromBool(*result);
  }

  if (root_index != RootIndex::kTrueValue &&
      root_index != RootIndex::kFalseValue) {
    return builder.template Build<BranchIfRootConstant>({node}, root_index);
  }
  if (root_index == RootIndex::kFalseValue) {
    builder.SwapTargets();
  }
  switch (node->opcode()) {
    case Opcode::kTaggedEqual:
      return BuildBranchIfReferenceEqual(
          builder, node->Cast<TaggedEqual>()->LeftInput().node(),
          node->Cast<TaggedEqual>()->RightInput().node());
    case Opcode::kTaggedNotEqual:
      // Swapped true and false targets.
      builder.SwapTargets();
      return BuildBranchIfReferenceEqual(
          builder, node->Cast<TaggedNotEqual>()->LeftInput().node(),
          node->Cast<TaggedNotEqual>()->RightInput().node());
    case Opcode::kInt32Compare: {
      auto* compare = node->Cast<Int32Compare>();
      return builder.template Build<BranchIfInt32Compare>(
          {compare->LeftInput().node(), compare->RightInput().node()},
          compare->operation());
    }
    case Opcode::kUint32Compare: {
      auto* compare = node->Cast<Uint32Compare>();
      return BuildBranchIfUint32Compare(builder, compare->operation(),
                                        compare->LeftInput().node(),
                                        compare->RightInput().node());
    }
    case Opcode::kFloat64Compare: {
      auto* compare = node->Cast<Float64Compare>();
      return builder.template Build<BranchIfFloat64Compare>(
          {compare->LeftInput().node(), compare->RightInput().node()},
          compare->operation());
    }
    case Opcode::kInt32ToBoolean:
      if (node->Cast<Int32ToBoolean>()->flip()) {
        builder.SwapTargets();
      }
      return reducer_.BuildBranchIfInt32ToBooleanTrue(
          builder, node->Cast<Int32ToBoolean>()->ValueInput().node());
    case Opcode::kIntPtrToBoolean:
      if (node->Cast<IntPtrToBoolean>()->flip()) {
        builder.SwapTargets();
      }
      return builder.template Build<BranchIfIntPtrToBooleanTrue>(
          {node->Cast<IntPtrToBoolean>()->ValueInput().node()});
    case Opcode::kFloat64IsNan:
      if (node->Cast<Float64IsNan>()->flip()) {
        builder.SwapTargets();
      }
      return builder.template Build<BranchIfFloat64IsNan>(
          {node->Cast<Float64IsNan>()->ValueInput().node()});
    case Opcode::kFloat64ToBoolean:
      if (node->Cast<Float64ToBoolean>()->flip()) {
        builder.SwapTargets();
      }
      return builder.template Build<BranchIfFloat64ToBooleanTrue>(
          {node->Cast<Float64ToBoolean>()->ValueInput().node()});
    case Opcode::kToBoolean:
      return BuildBranchIfToBooleanTrue(
          builder, node->Cast<ToBoolean>()->ValueInput().node());
    case Opcode::kToBooleanLogicalNot:
      builder.SwapTargets();
      return BuildBranchIfToBooleanTrue(
          builder, node->Cast<ToBooleanLogicalNot>()->ValueInput().node());
    case Opcode::kTestUndetectable:
      return builder.template Build<BranchIfUndetectable>(
          {node->Cast<TestUndetectable>()->ValueInput().node()},
          node->Cast<TestUndetectable>()->check_type());
    case Opcode::kTestTypeOf: {
      auto* test_typeof = node->Cast<TestTypeOf>();
      return builder.template Build<BranchIfTypeOf>(
          {test_typeof->ValueInput().node()}, test_typeof->literal());
    }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    case Opcode::kHoleyFloat64IsUndefinedOrHole:
      return builder.template Build<BranchIfFloat64IsUndefinedOrHole>(
          {node->Cast<HoleyFloat64IsUndefinedOrHole>()->ValueInput().node()});
#else
    case Opcode::kHoleyFloat64IsHole:
      return builder.template Build<BranchIfFloat64IsHole>(
          {node->Cast<HoleyFloat64IsHole>()->ValueInput().node()});
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    default:
      return builder.template Build<BranchIfRootConstant>(
          {node}, RootIndex::kTrueValue);
  }
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfTrue(
    BranchBuilderT& builder, ValueNode* node) {
  builder.SetBranchSpecializationMode(BranchSpecializationMode::kAlwaysBoolean);
  return BuildBranchIfRootConstant(builder, node, RootIndex::kTrueValue);
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfNull(
    BranchBuilderT& builder, ValueNode* node) {
  return BuildBranchIfRootConstant(builder, node, RootIndex::kNullValue);
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfUndefined(
    BranchBuilderT& builder, ValueNode* node) {
  return reducer_.BuildBranchIfUndefined(builder, node);
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfToBooleanTrue(
    BranchBuilderT& builder, ValueNode* node) {
  node = node->Unwrap();

  // If this is a known boolean, use the non-ToBoolean version.
  NodeType old_type;
  switch (CheckType(node, NodeType::kBoolean, &old_type)) {
    case CheckTypeResult::kEmpty:
      return builder.BuildAbort(AbortReason::kUnreachable);
    case CheckTypeResult::kTrue:
      return BuildBranchIfTrue(builder, node);
    case CheckTypeResult::kFalse:
      break;
  }

  // There shouldn't be any LogicalNots here, for swapping true/false, since
  // these are known to be boolean and should have gone throught the
  // non-ToBoolean path.
  DCHECK(!node->Is<LogicalNot>());

  if (IsConstantNode(node->opcode())) {
    std::optional<bool> cst = FromConstantToBool(local_isolate(), node);
    if (!cst.has_value()) {
      return builder.BuildAbort(AbortReason::kUnreachable);
    }
    return builder.FromBool(*cst);
  }
  // TODO(victorgomes): Unify this with TestUndetectable?
  // JSReceivers are true iff they are not marked as undetectable. Check if
  // all maps have the same detectability, and if yes, the boolean value is
  // known.
  if (const NodeInfo* node_info = known_node_aspects().TryGetInfoFor(node)) {
    DCHECK_NE(node_info->type(), NodeType::kNone);
    if (NodeTypeIs(node_info->type(), NodeType::kJSReceiver,
                   NodeTypeIsVariant::kDefault) &&
        node_info->possible_maps_are_known()) {
      bool all_detectable = true;
      bool all_undetectable = true;
      for (compiler::MapRef map : node_info->possible_maps()) {
        bool is_undetectable = map.is_undetectable();
        all_detectable &= !is_undetectable;
        all_undetectable &= is_undetectable;
      }
      if (all_detectable || all_undetectable) {
        return builder.FromBool(all_detectable);
      }
    }
  } else if (auto alloc = node->TryCast<Allocation>()) {
    if (alloc->object()->has_static_map()) {
      if (alloc->object()->map()->IsJSReceiverMap()) {
        return builder.FromBool(!alloc->object()->map()->is_undetectable());
      }
    }
  }

  switch (node->value_representation()) {
    // The ToBoolean of both the_hole and NaN is false, so we can use the
    // same operation for HoleyFloat64 and Float64.
    case ValueRepresentation::kFloat64:
      return reducer_.BuildBranchIfFloat64ToBooleanTrue(builder, node);

    case ValueRepresentation::kHoleyFloat64:
      return reducer_.BuildBranchIfHoleyFloat64ToBooleanTrue(builder, node);

    case ValueRepresentation::kUint32:
      // Uint32 has the same logic as Int32 when converting ToBoolean, namely
      // comparison against zero, so we can cast it and ignore the signedness.
      node = AddNewNodeNoInputConversion<BitcastUint32ToInt32>({node});
      [[fallthrough]];
    case ValueRepresentation::kInt32:
      return reducer_.BuildBranchIfInt32ToBooleanTrue(builder, node);

    case ValueRepresentation::kIntPtr:
      return reducer_.BuildBranchIfIntPtrToBooleanTrue(builder, node);

    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      break;
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }

  const NodeInfo* node_info = known_node_aspects().TryGetInfoFor(node);
  if (node_info) {
    if (ValueNode* as_int32 = node_info->alternative().int32()) {
      return reducer_.BuildBranchIfInt32ToBooleanTrue(builder, as_int32);
    }
    if (ValueNode* as_float64 = node_info->alternative().float64()) {
      return reducer_.BuildBranchIfFloat64ToBooleanTrue(builder, as_float64);
    }
    if (ValueNode* as_holey_float64 =
            node_info->alternative().holey_float64()) {
      return reducer_.BuildBranchIfHoleyFloat64ToBooleanTrue(builder,
                                                             as_holey_float64);
    }
  }

  BranchResult result = BranchResult::kDefault;
  if (TryFoldToBooleanForNodeType(
          old_type, [&](bool value) { result = builder.FromBool(value); },
          [&](RootIndex root) {
            builder.SwapTargets();
            result = builder.template Build<BranchIfRootConstant>({node}, root);
          },
          [&]() {
            builder.SwapTargets();
            result = builder.template Build<BranchIfUndefinedOrNull>({node});
          })) {
    return result;
  }
  if (NodeTypeIs(old_type, NodeType::kSmi, NodeTypeIsVariant::kDefault)) {
    builder.SwapTargets();
    return builder.template Build<BranchIfReferenceEqual>(
        {node, GetSmiConstant(0)});
  }
  if (NodeTypeIs(old_type, NodeType::kString, NodeTypeIsVariant::kDefault)) {
    builder.SwapTargets();
    return builder.template Build<BranchIfRootConstant>(
        {node}, RootIndex::kempty_string);
  }
  // TODO(verwaest): Number or oddball.
  return builder.template Build<BranchIfToBooleanTrue>({node},
                                                       GetCheckType(old_type));
}

ReduceResult MaglevGraphBuilder::VisitJumpIfToBooleanTrue() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfTrue);
  return BuildBranchIfToBooleanTrue(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfToBooleanFalse() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfFalse);
  return BuildBranchIfToBooleanTrue(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfTrue() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfTrue);
  return BuildBranchIfTrue(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfFalse() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfFalse);
  return BuildBranchIfTrue(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfNull() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfTrue);
  return BuildBranchIfNull(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfNotNull() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfFalse);
  return BuildBranchIfNull(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfUndefined() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfTrue);
  return BuildBranchIfUndefined(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfNotUndefined() {
  auto branch_builder = CreateBranchBuilder(BranchType::kBranchIfFalse);
  return BuildBranchIfUndefined(branch_builder, GetAccumulator());
}
ReduceResult MaglevGraphBuilder::VisitJumpIfUndefinedOrNull() {
  auto branch_builder = CreateBranchBuilder();
  return reducer_.BuildBranchIfUndefinedOrNull(branch_builder,
                                               GetAccumulator());
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfJSReceiver(
    BranchBuilderT& builder, ValueNode* value) {
  return reducer_.BuildBranchIfJSReceiver(builder, value);
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfInt32Compare(
    BranchBuilderT& builder, Operation op, ValueNode* lhs, ValueNode* rhs) {
  auto lhs_const = TryGetInt32Constant(lhs);
  if (lhs_const) {
    auto rhs_const = TryGetInt32Constant(rhs);
    if (rhs_const) {
      return builder.FromBool(
          CompareInt32(lhs_const.value(), rhs_const.value(), op));
    }
  }
  return builder.template Build<BranchIfInt32Compare>({lhs, rhs}, op);
}

template <typename BranchBuilderT>
MaglevGraphBuilder::BranchResult MaglevGraphBuilder::BuildBranchIfUint32Compare(
    BranchBuilderT& builder, Operation op, ValueNode* lhs, ValueNode* rhs) {
  auto lhs_const = TryGetUint32Constant(lhs);
  if (lhs_const) {
    auto rhs_const = TryGetUint32Constant(rhs);
    if (rhs_const) {
      return builder.FromBool(
          CompareUint32(lhs_const.value(), rhs_const.value(), op));
    }
  }
  return builder.template Build<BranchIfUint32Compare>({lhs, rhs}, op);
}

ReduceResult MaglevGraphBuilder::VisitJumpIfJSReceiver() {
  auto branch_builder = CreateBranchBuilder();
  return BuildBranchIfJSReceiver(branch_builder, GetAccumulator());
}

ReduceResult MaglevGraphBuilder::VisitJumpIfForInDone() {
  // JumpIfForInDone <target> <index> <cache_length>
  ValueNode* index = LoadRegister(1);
  ValueNode* cache_length = LoadRegister(2);
  auto branch_builder = CreateBranchBuilder();
  return BuildBranchIfInt32Compare(branch_builder, Operation::kEqual, index,
                                   cache_length);
}

ReduceResult MaglevGraphBuilder::VisitSwitchOnSmiNoFeedback() {
  // SwitchOnSmiNoFeedback <table_start> <table_length> <case_value_base>
  interpreter::JumpTableTargetOffsets offsets =
      iterator_.GetJumpTableTargetOffsets();

  if (offsets.size() == 0) return ReduceResult::Done();

  // Convert the input before constructing BasicBlockRefs, so bailing out does
  // not leave dangling refs in jump_targets_.
  ValueNode* case_value;
  GET_VALUE_OR_ABORT(case_value, GetInt32(GetAccumulator()));

  int case_value_base = (*offsets.begin()).case_value;
  BasicBlockRef* targets = zone()->AllocateArray<BasicBlockRef>(offsets.size());
  for (interpreter::JumpTableTargetOffset offset : offsets) {
    BasicBlockRef* ref = &targets[offset.case_value - case_value_base];
    new (ref) BasicBlockRef(&jump_targets_[offset.target_offset]);
  }

  BasicBlock* block =
      FinishBlockNoAbort<Switch>({case_value}, case_value_base, targets,
                                 offsets.size(), &jump_targets_[next_offset()]);
  for (interpreter::JumpTableTargetOffset offset : offsets) {
    MergeIntoFrameState(block, offset.target_offset);
  }
  StartFallthroughBlock(next_offset(), block);
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitForInEnumerate() {
  // ForInEnumerate <receiver>
  ValueNode* receiver = LoadRegister(0);
  // Pass receiver to ForInPrepare.
  current_for_in_state.receiver = receiver;
  return SetAccumulator(
      BuildCallBuiltinWithTaggedInputs<Builtin::kForInEnumerate>({receiver}));
}

ReduceResult MaglevGraphBuilder::BuildLoadEnumCache(ValueNode* map) {
  ValueNode* descriptor_array;
  GET_VALUE_OR_ABORT(
      descriptor_array,
      BuildLoadTaggedField(map, offsetof(Map, instance_descriptors_),
                           NodeType::kAnyHeapObject));
  return BuildLoadTaggedField(descriptor_array,
                              offsetof(DescriptorArray, enum_cache_),
                              NodeType::kAnyHeapObject);
}

ReduceResult MaglevGraphBuilder::BuildLoadEnumCacheIndices(
    ValueNode* enum_cache, ValueNode* cache_length) {
  ValueNode* cache_indices;
  GET_VALUE(cache_indices,
            BuildLoadTaggedField(enum_cache, offsetof(EnumCache, indices_),
                                 NodeType::kAnyHeapObject));
  RETURN_IF_ABORT(
      AddNewNode<CheckCacheIndicesNotCleared>({cache_indices, cache_length}));
  return cache_indices;
}

ReduceResult MaglevGraphBuilder::VisitForInPrepare() {
  // ForInPrepare <cache_info_triple>
  ValueNode* enumerator = GetAccumulator();
  // Catch the receiver value passed from ForInEnumerate.
  ValueNode* receiver = current_for_in_state.receiver;
  FeedbackSlot slot = GetSlotOperand(1);
  compiler::FeedbackSource feedback_source{feedback(), slot};
  // TODO(v8:7700): Use feedback and create fast path.
  ValueNode* context = GetContext();
  interpreter::Register cache_type_reg = iterator_.GetRegisterOperand(0);
  interpreter::Register cache_array_reg{cache_type_reg.index() + 1};
  interpreter::Register cache_length_reg{cache_type_reg.index() + 2};

  ForInHint hint = broker()->GetFeedbackForForIn(feedback_source);

  current_for_in_state = ForInState();
  switch (hint) {
    case ForInHint::kNone:
    case ForInHint::kEnumCacheKeysAndIndices:
    case ForInHint::kEnumCacheKeys: {
      // Check that the {enumerator} is a Map.
      // The direct IsMap check requires reading of an instance type, so in
      // order to avoid additional load we compare the {enumerator} against
      // receiver's Map instead (by definition, the {enumerator} is either
      // the receiver's Map or a FixedArray).
      ValueNode* receiver_map;
      GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(receiver));
      RETURN_IF_ABORT(AddNewNode<CheckDynamicValue>(
          {receiver_map, enumerator}, DeoptimizeReason::kWrongMapDynamic));

      ValueNode* enum_cache;
      GET_VALUE_OR_ABORT(enum_cache, BuildLoadEnumCache(enumerator));
      ValueNode* cache_array;
      GET_VALUE(cache_array,
                BuildLoadTaggedField(enum_cache, offsetof(EnumCache, keys_),
                                     NodeType::kAnyHeapObject));

      ValueNode* cache_length;
      GET_VALUE_OR_ABORT(cache_length,
                         AddNewNode<LoadEnumCacheLength>({enumerator}));

      if (hint != ForInHint::kEnumCacheKeys) {
        GET_VALUE_OR_ABORT(current_for_in_state.enum_cache_indices,
                           BuildLoadEnumCacheIndices(enum_cache, cache_length));
      }

      MoveNodeBetweenRegisters(interpreter::Register::virtual_accumulator(),
                               cache_type_reg);
      StoreRegister(cache_array_reg, cache_array);
      StoreRegister(cache_length_reg, cache_length);
      break;
    }
    case ForInHint::kAny: {
      // The result of the bytecode is output in registers |cache_info_triple|
      // to |cache_info_triple + 2|, with the registers holding cache_type,
      // cache_array, and cache_length respectively.
      //
      // We set the cache type first (to the accumulator value), and write
      // the other two with a ForInPrepare builtin call. This can lazy deopt,
      // which will write to cache_array and cache_length, with cache_type
      // already set on the translation frame.

      // This move needs to happen before ForInPrepare to avoid lazy deopt
      // extending the lifetime of the {cache_type} register.
      MoveNodeBetweenRegisters(interpreter::Register::virtual_accumulator(),
                               cache_type_reg);
      ForInPrepare* result;
      GET_VALUE_OR_ABORT(result, AddNewNode<ForInPrepare>({context, enumerator},
                                                          feedback_source));
      StoreRegisterPair({cache_array_reg, cache_length_reg}, result);
      // Force a conversion to Int32 for the cache length value.
      RETURN_IF_ABORT(EnsureInt32(cache_length_reg));
      break;
    }
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitForInNext() {
  // ForInNext <receiver> <index> <cache_info_pair>
  ValueNode* receiver = LoadRegister(0);
  interpreter::Register cache_type_reg, cache_array_reg;
  std::tie(cache_type_reg, cache_array_reg) =
      iterator_.GetRegisterPairOperand(2);
  ValueNode* cache_type = current_interpreter_frame_.get(cache_type_reg);
  ValueNode* cache_array = current_interpreter_frame_.get(cache_array_reg);
  FeedbackSlot slot = GetSlotOperand(3);
  compiler::FeedbackSource feedback_source{feedback(), slot};

  ForInHint hint = broker()->GetFeedbackForForIn(feedback_source);

  switch (hint) {
    case ForInHint::kNone:
    case ForInHint::kEnumCacheKeysAndIndices:
    case ForInHint::kEnumCacheKeys: {
      ValueNode* index = LoadRegister(1);
      // Ensure that the expected map still matches that of the {receiver}.
      ValueNode* receiver_map;
      GET_VALUE_OR_ABORT(receiver_map, BuildLoadMap(receiver));
      RETURN_IF_ABORT(AddNewNode<CheckDynamicValue>(
          {receiver_map, cache_type}, DeoptimizeReason::kWrongMapDynamic));
      ValueNode* key;
      GET_VALUE_OR_ABORT(
          key, BuildLoadFixedArrayElement(cache_array, index,
                                          LoadType::kInternalizedString));
      // Keep the enumerator map alive so that a GC before the load cannot
      // right-trim the shared enum cache if the map check above is eliminated.
      RETURN_IF_ABORT(AddNewNode<Retain>({cache_type}));
      SetAccumulator(key);

      current_for_in_state.receiver = receiver;
      if (ToObject* to_object =
              current_for_in_state.receiver->TryCast<ToObject>()) {
        current_for_in_state.receiver = to_object->ValueInput().node();
      }
      current_for_in_state.receiver_needs_map_check = false;
      current_for_in_state.cache_type = cache_type;
      current_for_in_state.key = key;
      // Clear {index} if the indices are unavailable; a previous for-in may
      // have left it set.
      // TODO(jgruber): Assign the ForInState as a whole here and track the
      // hint in a separate field instead of encoding it in {index}.
      current_for_in_state.index =
          hint != ForInHint::kEnumCacheKeys ? index : nullptr;
      // We know that the enum cache entry is not undefined, so skip over the
      // next JumpIfUndefined.
      DCHECK(iterator_.next_bytecode() ==
                 interpreter::Bytecode::kJumpIfUndefined ||
             iterator_.next_bytecode() ==
                 interpreter::Bytecode::kJumpIfUndefinedConstant);
      iterator_.Advance();
      MergeDeadIntoFrameState(iterator_.GetJumpTargetOffset());
      break;
    }
    case ForInHint::kAny: {
      ValueNode* index = LoadRegister(1);
      ValueNode* context = GetContext();
      return SetAccumulator(AddNewNode<ForInNext>(
          {context, receiver, cache_array, cache_type, index},
          feedback_source));
    };
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitForInStep() {
  interpreter::Register index_reg = iterator_.GetRegisterOperand(0);
  ValueNode* index = current_interpreter_frame_.get(index_reg);
  ValueNode* value;
  GET_VALUE_OR_ABORT(value,
                     AddNewNode<Int32NodeFor<Operation::kIncrement>>({index}));
  StoreRegister(index_reg, value);
  if (!in_peeled_iteration()) {
    // With loop peeling, only the `ForInStep` in the non-peeled loop body marks
    // the end of for-in.
    current_for_in_state = ForInState();
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitSetPendingMessage() {
  ValueNode* message = GetAccumulator();
  return SetAccumulator(AddNewNode<SetPendingMessage>({message}));
}

ReduceResult MaglevGraphBuilder::VisitThrow() {
  ValueNode* exception = GetAccumulator();
  return reducer_.EmitThrow(Throw::kThrow, exception);
}
ReduceResult MaglevGraphBuilder::VisitReThrow() {
  ValueNode* exception = GetAccumulator();
  return reducer_.EmitThrow(Throw::kReThrow, exception);
}

ReduceResult MaglevGraphBuilder::VisitReturn() {
  if (is_inline()) {
    // All inlined function returns instead jump to one past the end of the
    // bytecode, where we'll later create a final basic block which resumes
    // execution of the caller. If there is only one return, at the end of the
    // function, we can elide this jump and just continue in the same basic
    // block.
    if (iterator_.next_offset() != inline_exit_offset() ||
        predecessor_count(inline_exit_offset()) > 1) {
      BasicBlock* block =
          FinishBlockNoAbort<Jump>({}, &jump_targets_[inline_exit_offset()]);
      // The context is dead by now, set it to optimized out to avoid creating
      // unnecessary phis.
      SetContext(GetRootConstant(RootIndex::kOptimizedOut));
      MergeIntoInlinedReturnFrameStateForReturn(block);
    }
    return ReduceResult::Done();
  }

  return FinishBlock<Return>({GetAccumulator()}).has_value()
             ? ReduceResult::Done()
             : ReduceResult::DoneWithAbort();
}

ReduceResult MaglevGraphBuilder::VisitThrowReferenceErrorIfTdzHole() {
  // ThrowReferenceErrorIfTdzHole <variable_name>
  compiler::NameRef name = GetRefOperand<Name>(0);
  ValueNode* value = GetAccumulator();
  switch (value->IsTdzHole()) {
    case Tribool::kTrue:
      return reducer_.EmitThrow(Throw::kThrowAccessedUninitializedVariable,
                                GetConstant(name));
    case Tribool::kFalse:
      return ReduceResult::Done();
    case Tribool::kMaybe: {
      DCHECK(value->is_tagged());
      // Temporarily clear the cached constant value before emitting
      // ThrowReferenceErrorIfTdzHole so that known_node_aspects() merged into
      // the exception handler (the catch block) does not cache this load. On
      // the exception path, the value is guaranteed to be tdz_hole, and the
      // catch block may resume a generator that initializes the const variable.
      // Restore the cached value afterward for the non-throwing fallthrough
      // path where the value is known not to be tdz_hole.
      // TODO(verwaest): Look into making loaded_context_constants_ monotonic,
      // e.g. by folding the hole check into the context load rather than
      // temporarily clearing the cached constant here.
      LoadContextSlotNoCells* cached_load = nullptr;
      if (auto* load = value->TryCast<LoadContextSlotNoCells>();
          load && load->maybe_assigned() == kNotAssigned) {
        ValueNode*& slot = known_node_aspects().GetContextCachedValue(
            load->input(0).node(), load->offset(), kNotAssigned);
        if (slot == value) {
          cached_load = load;
          slot = nullptr;
        }
      }
      ReduceResult res =
          AddNewNode<ThrowReferenceErrorIfTdzHole>({value}, name);
      if (cached_load) {
        known_node_aspects().GetContextCachedValue(
            cached_load->input(0).node(), cached_load->offset(), kNotAssigned) =
            value;
      }
      return res;
    }
  }
  UNREACHABLE();
}
ReduceResult MaglevGraphBuilder::VisitThrowSuperNotCalledIfTdzHole() {
  // ThrowSuperNotCalledIfTdzHole
  ValueNode* value = GetAccumulator();
  RETURN_IF_CHECK_TYPE(CheckType(value, NodeType::kJSReceiver),
                       ReduceResult::Done());
  switch (value->IsTdzHole()) {
    case Tribool::kTrue:
      return reducer_.EmitThrow(Throw::kThrowSuperNotCalled);
    case Tribool::kFalse:
      return ReduceResult::Done();
    case Tribool::kMaybe:
      DCHECK(value->is_tagged());
      return AddNewNode<ThrowSuperNotCalledIfTdzHole>({value});
  }
  UNREACHABLE();
}
ReduceResult MaglevGraphBuilder::VisitThrowSuperAlreadyCalledIfNotTdzHole() {
  // ThrowSuperAlreadyCalledIfNotTdzHole
  ValueNode* value = GetAccumulator();
  switch (value->IsTdzHole()) {
    case Tribool::kTrue:
      return ReduceResult::Done();
    case Tribool::kFalse:
      return reducer_.EmitThrow(Throw::kThrowSuperAlreadyCalledError);
    case Tribool::kMaybe:
      DCHECK(value->is_tagged());
      return AddNewNode<ThrowSuperAlreadyCalledIfNotTdzHole>({value});
  }
  UNREACHABLE();
}
ReduceResult MaglevGraphBuilder::VisitThrowIfNotSuperConstructor() {
  // ThrowIfNotSuperConstructor <constructor>
  ValueNode* constructor = LoadRegister(0);
  ValueNode* function = GetClosure();
  if (auto const_constructor = TryGetConstant<HeapObject>(constructor)) {
    if (const_constructor->map(broker()).is_constructor()) {
      return ReduceResult::Done();
    }
  }
  return AddNewNode<ThrowIfNotSuperConstructor>({constructor, function});
}

ReduceResult MaglevGraphBuilder::VisitSwitchOnGeneratorState() {
  // SwitchOnGeneratorState <generator> <table_start> <table_length>
  // It should be the first bytecode in the bytecode array.
  static_assert(interpreter::Bytecodes::kSwitchOnGeneratorStateIsFirstBytecode);
  DCHECK_EQ(iterator_.current_offset(), 0);
  int generator_prologue_block_offset = 1;
  DCHECK_LT(generator_prologue_block_offset, next_offset());

  interpreter::JumpTableTargetOffsets offsets =
      iterator_.GetJumpTableTargetOffsets();
  // If there are no jump offsets, then this generator is not resumable, which
  // means we can skip checking for it and switching on its state.
  if (offsets.size() == 0) return ReduceResult::Done();

  if (is_inline()) {
    // When inlining a generator function, we're really just inlining the
    // initialization part of the generator rather than the whole
    // yielding/resuming part. For instance, consider
    //
    //   function* MyGen() { ... }
    //
    //   ...
    //   let gen = MyGen(); // <--- inlining MyGen here
    //   gen.next();
    //
    // In this example, the only call to `MyGen` that can be inlined is when
    // creating the generator. The parts that access the generator call
    // `.next()` and this is not something that we inline. Hence, when we inline
    // a generator function, the only non-dead part of what we inline is the
    // initialization of the generator object.
    //
    // We thus mark every resume point (the content of {offsets}) as dead, and
    // don't bother emitting the initial generator switch: we just fallthrough
    // into the next block, which is where the initialization of the generator
    // happens.
    for (interpreter::JumpTableTargetOffset offset : offsets) {
      MergeDeadIntoFrameState(offset.target_offset);
    }
    return ReduceResult::Done();
  }

  graph()->set_has_resumable_generator();

  // We create an initial block that checks if the generator is undefined.
  ValueNode* maybe_generator = LoadRegister(0);
  // Neither the true nor the false path jump over any bytecode
  BasicBlock* block_is_generator_undefined;
  GET_BLOCK_OR_ABORT(block_is_generator_undefined,
                     FinishBlock<BranchIfRootConstant>(
                         {maybe_generator}, RootIndex::kUndefinedValue,
                         &jump_targets_[next_offset()],
                         &jump_targets_[generator_prologue_block_offset]));
  MergeIntoFrameState(block_is_generator_undefined, next_offset());

  // We create the generator prologue block.
  StartNewBlock(generator_prologue_block_offset, block_is_generator_undefined);

  // Generator prologue.
  ValueNode* generator = maybe_generator;
  ValueNode* state;
  GET_VALUE_OR_ABORT(
      state, BuildLoadTaggedField(generator,
                                  offsetof(JSGeneratorObject, continuation_),
                                  NodeType::kSmi));
  ValueNode* new_state = GetSmiConstant(JSGeneratorObject::kGeneratorExecuting);
  RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
      generator, new_state, offsetof(JSGeneratorObject, continuation_),
      StoreTaggedMode::kDefault));

  // Guarantee that we have something in the accumulator and registers for the
  // resume targets (which will overwrite live registers and the accumulator in
  // VisitResumeGenerator).
  ValueNode* optimized_out = GetRootConstant(RootIndex::kOptimizedOut);
  current_interpreter_frame_.set_accumulator(optimized_out);
  for (int i = 0; i < register_count(); i++) {
    if (i != iterator_.GetRegisterOperand(0).index()) {
      current_interpreter_frame_.set(interpreter::Register(i), optimized_out);
    }
  }

  // Switch on generator state. Convert the input before constructing
  // BasicBlockRefs, so bailing out does not leave dangling refs in
  // jump_targets_.
  ValueNode* case_value;
  if (state->is_tagged()) {
    GET_VALUE_OR_ABORT(case_value, AddNewNode<UnsafeSmiUntag>({state}));
  } else {
    GET_VALUE_OR_ABORT(case_value, GetInt32(state));
  }
  int case_value_base = (*offsets.begin()).case_value;
  BasicBlockRef* targets = zone()->AllocateArray<BasicBlockRef>(offsets.size());
  for (interpreter::JumpTableTargetOffset offset : offsets) {
    BasicBlockRef* ref = &targets[offset.case_value - case_value_base];
    new (ref) BasicBlockRef(&jump_targets_[offset.target_offset]);
  }
  BasicBlock* generator_prologue_block = FinishBlockNoAbort<Switch>(
      {case_value}, case_value_base, targets, offsets.size());
  for (interpreter::JumpTableTargetOffset offset : offsets) {
    MergeIntoFrameState(generator_prologue_block, offset.target_offset);
  }
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitSuspendGenerator() {
  int next_offset = iterator_.next_offset();
  if (merge_states_[next_offset] != nullptr) {
    merge_states_[next_offset]->set_context_scope_info(GetCurrentScopeInfo());
  }

  // SuspendGenerator <generator> <first input register> <register count>
  // <suspend_id>
  ValueNode* generator = LoadRegister(0);
  // An unchanged context is already in the generator object, so pass optimized
  // out instead to skip the store and avoid keeping the context alive.
  ValueNode* context = resumable_context_may_change_
                           ? GetContext()
                           : GetRootConstant(RootIndex::kOptimizedOut);

  interpreter::RegisterList args = iterator_.GetRegisterListOperand(1);
  uint32_t suspend_id = iterator_.GetUnsignedImmediateOperand(3);

  const int param_count = parameter_count_without_receiver();
  const int slot_count = param_count + args.register_count();
  const int input_count = slot_count + GeneratorStore::kFixedInputCount;
  if (input_count > Node::kMaxInputs) {
    should_abort_compilation_ = true;
    return reducer_.BuildAbort(AbortReason::kUnreachable);
  }

  // Slot layout is all parameters followed by all registers. Unassigned
  // parameters and dead registers already hold the right value in the
  // generator object, so they are passed as optimized out.
  const compiler::BytecodeLivenessState* liveness = GetOutLiveness();
  // The initial yield must store all parameters, later suspends rely on it.
  const bool skip_unassigned_params =
      suspend_id != 0 && can_skip_unassigned_param_stores_;
  auto slot_value = [&](int slot) -> ReduceResult {
    if (slot < param_count) {
      // Argument index 0 is the receiver, which is never stored.
      int arg_index = slot + 1;
      if (skip_unassigned_params &&
          !bytecode_analysis_.function_assignments().ContainsParameter(
              arg_index)) {
        return GetRootConstant(RootIndex::kOptimizedOut);
      }
      return GetTaggedValue(GetArgument(arg_index));
    }
    interpreter::Register reg = args[slot - param_count];
    if (!liveness->RegisterIsLive(reg.index())) {
      return GetRootConstant(RootIndex::kOptimizedOut);
    }
    // The generator register holds the generator itself, which the initial
    // yield stored and which is never reassigned.
    // LINT.IfChange(SkipGeneratorRegisterStore)
    if (suspend_id != 0 && can_skip_generator_object_store_ &&
        reg == iterator_.GetRegisterOperand(0)) {
      return GetRootConstant(RootIndex::kOptimizedOut);
    }
    // LINT.ThenChange(:SkipGeneratorRegisterRestore)
    return GetTaggedValue(reg);
  };

  RETURN_IF_ABORT(AddNewNode<GeneratorStore>(
      input_count,
      [&](GeneratorStore* node) -> ReduceResult {
        for (int slot = 0; slot < slot_count; ++slot) {
          ValueNode* value;
          GET_VALUE_OR_ABORT(value, slot_value(slot));
          node->set_parameters_and_registers(slot, value);
        }
        return ReduceResult::Done();
      },
      context, generator, suspend_id));

  if (is_inline()) {
    // All inlined function returns instead jump to one past the end of the
    // bytecode, where we'll later create a final basic block which resumes
    // execution of the caller. If there is only one return, at the end of the
    // function, we can elide this jump and just continue in the same basic
    // block.
    if (iterator_.next_offset() != inline_exit_offset() ||
        predecessor_count(inline_exit_offset()) > 1) {
      BasicBlock* block =
          FinishBlockNoAbort<Jump>({}, &jump_targets_[inline_exit_offset()]);
      // The context is dead by now, set it to optimized out to avoid creating
      // unnecessary phis.
      SetContext(GetRootConstant(RootIndex::kOptimizedOut));
      MergeIntoInlinedReturnFrameStateForSuspendGenerator(block);
    }
    return ReduceResult::Done();
  }

  return FinishBlock<Return>({GetAccumulator()}).has_value()
             ? ReduceResult::Done()
             : ReduceResult::DoneWithAbort();
}

// Analyzes the bytecode of a resumable function (generator or async function)
// to discover optimization opportunities for suspend and resume.
//
// Context invariance (resumable_context_may_change_): if the function never
// pushes an inner context (block, catch, with or function context), its current
// context is always JSFunction::context_. That is the value stored into
// JSGeneratorObject::context_ when the generator object is created, and the
// value the resume trampoline puts into the context register. Storing the
// context on suspend and loading it on resume can then both be skipped, and
// the header of a loop with a suspend point needs no Phi for the context.
//
// Unassigned parameters (can_skip_unassigned_param_stores_): formal parameters
// that no bytecode ever writes to. Generators (function* and async function*)
// store all parameters at their initial yield (suspend_id 0), which runs
// synchronously when the generator object is created, and resuming never
// clears them. Later suspends can then skip storing unassigned parameters.
// Plain async functions also get here but have no initial yield, so any of
// their suspends can be the first one executed. Inlined generators only run up
// to their initial yield, which stores everything anyway. OSR code is entered
// from an interpreted frame whose parameters the debugger may have changed
// without updating the generator object.
//
// Generator object register (can_skip_generator_object_store_,
// can_skip_generator_object_restore_): the register holding the
// JSGeneratorObject is never reassigned, and resuming does not have to clear
// its slot: a generator object referencing itself keeps nothing else alive.
// The slot is live at every suspend, so each suspend in any tier stores it,
// and the first suspend a generator executes is its initial yield. Later
// suspends can then skip the store, with the same exceptions as above: plain
// async functions have no initial yield, and OSR code may be entered after the
// interpreter cleared the slot on resume. Non-async generators can also skip
// reloading the register on resume; async functions and async generators
// reload from the slot without clearing it so the incoming generator register
// is not kept live across their builtin calls (which causes an entry spill and
// reload).
void MaglevGraphBuilder::AnalyzeResumableFunction() {
  compiler::SharedFunctionInfoRef shared =
      compilation_unit_->shared_function_info();
  auto scope_info = shared.scope_info(broker());
  resumable_context_may_change_ = bytecode_analysis_.has_push_context();
  DCHECK_IMPLIES(scope_info.SloppyEvalCanExtendVars(),
                 resumable_context_may_change_);
  can_skip_unassigned_param_stores_ =
      IsGeneratorFunction(shared.kind()) && !is_inline() &&
      !compilation_unit_->is_osr() && !scope_info.SloppyEvalCanExtendVars() &&
      !scope_info.HasContextExtensionSlot();
  can_skip_generator_object_store_ = IsGeneratorFunction(shared.kind()) &&
                                     !is_inline() &&
                                     !compilation_unit_->is_osr();
  can_skip_generator_object_restore_ = can_skip_generator_object_store_ &&
                                       !IsAsyncGeneratorFunction(shared.kind());
}

ReduceResult MaglevGraphBuilder::VisitResumeGenerator() {
  // OSR code is entered after the generator state switch, and inlined
  // generators only run up to their first suspend.
  DCHECK(!compilation_unit_->is_osr());
  DCHECK(!is_inline());
  // ResumeGenerator <generator> <first output register> <register count>
  ValueNode* generator = LoadRegister(0);
  if (resumable_context_may_change_) {
    ValueNode* context;
    GET_VALUE_OR_ABORT(
        context,
        BuildLoadTaggedField(generator, offsetof(JSGeneratorObject, context_),
                             NodeType::kContext));
    SetContext(context);
  }
  ValueNode* array;
  GET_VALUE_OR_ABORT(
      array,
      BuildLoadTaggedField(
          generator, offsetof(JSGeneratorObject, parameters_and_registers_),
          NodeType::kAnyHeapObject));
  interpreter::RegisterList registers = iterator_.GetRegisterListOperand(1);

  if (v8_flags.maglev_assert) {
    // Check if register count is invalid, that is, larger than the
    // register file length.
    ValueNode* array_length = BuildLoadFixedArrayLength(array);
    ValueNode* register_size = GetInt32Constant(
        parameter_count_without_receiver() + registers.register_count());
    RETURN_IF_ABORT(AddNewNode<AssertInt32>(
        {register_size, array_length}, AssertCondition::kLessThanEqual,
        AbortReason::kInvalidParametersAndRegistersInGenerator));
  }

  const compiler::BytecodeLivenessState* liveness =
      GetOutLivenessFor(next_offset());
  RootConstant* stale = GetRootConstant(RootIndex::kStaleRegister);
  const interpreter::Register generator_register =
      iterator_.GetRegisterOperand(0);
  for (int i = 0; i < registers.register_count(); ++i) {
    interpreter::Register reg = registers[i];
    // LINT.IfChange(SkipGeneratorRegisterRestore)
    if (reg == generator_register) {
      // The generator register already holds the generator object.
      if (can_skip_generator_object_restore_) continue;
      // Restore the generator object register without clearing its slot.
      // Async functions and async generators still reload from the slot
      // because keeping the incoming generator register live across their
      // builtin calls causes an entry spill and reload.
      if (liveness->RegisterIsLive(reg.index())) {
        int array_index = parameter_count_without_receiver() + i;
        ValueNode* value;
        GET_VALUE_OR_ABORT(value,
                           BuildLoadFixedArrayElement(array, array_index));
        StoreRegister(reg, value);
      }
      continue;
    }
    // LINT.ThenChange(:SkipGeneratorRegisterStore)
    if (liveness->RegisterIsLive(reg.index())) {
      int array_index = parameter_count_without_receiver() + i;
      ValueNode* value;
      GET_VALUE_OR_ABORT(value, AddNewNode<GeneratorRestoreRegister>(
                                    {array, stale}, array_index));
      StoreRegister(registers[i], value);
      if (reg == interpreter::Register::current_context()) {
        reducer_.RecordTypeNoAbort(value, NodeType::kContext);
      }
    }
  }
  // Destructively load and clear input_ so it is not kept alive artificially.
  // Sound because BuildStoreTaggedFieldNoWriteBarrier invalidates the cached
  // checkpointed frame and nothing remaining in VisitResumeGenerator can deopt.
  ValueNode* input;
  GET_VALUE_OR_ABORT(
      input,
      BuildLoadTaggedField(generator, offsetof(JSGeneratorObject, input_)));
  RETURN_IF_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
      generator, GetRootConstant(RootIndex::kUndefinedValue),
      offsetof(JSGeneratorObject, input_), StoreTaggedMode::kDefault));
  SetAccumulator(input);
  return ReduceResult::Done();
}

MaybeReduceResult MaglevGraphBuilder::TryReduceGetIterator(
    ValueNode* receiver, int load_slot_index, int call_slot_index) {
  // Load iterator method property.
  FeedbackSlot load_slot = FeedbackVector::ToSlot(load_slot_index);
  compiler::FeedbackSource load_feedback{feedback(), load_slot};
  compiler::NameRef iterator_symbol = broker()->iterator_symbol();
  ValueNode* iterator_method;
  {
    // TryBuildLoadNamedProperty can eager deopt on e.g. a failed map check --
    // this shouldn't pick up this lazy deopt frame.
    LazyDeoptFrameScope deopt_continuation(
        &reducer_, GetContext(),
        Builtin::kGetIteratorWithFeedbackLazyDeoptContinuation, {},
        base::VectorOf<ValueNode*>({receiver, GetSmiConstant(call_slot_index),
                                    GetConstant(feedback())}));
    MaybeReduceResult result_load =
        TryBuildLoadNamedProperty(receiver, iterator_symbol, load_feedback);
    if (result_load.IsDoneWithAbort() || result_load.IsFail()) {
      return result_load;
    }
    DCHECK(result_load.IsDoneWithValue());
    iterator_method = result_load.value();
  }
  auto throw_iterator_error = [&] {
    return reducer_.EmitThrow(Throw::kThrowIteratorError, receiver);
  };
  if (!iterator_method->is_tagged()) {
    return throw_iterator_error();
  }
  auto throw_symbol_iterator_invalid = [&] {
    return reducer_.EmitThrow(Throw::kThrowSymbolIteratorInvalid);
  };
  auto call_iterator_method = [&]() -> ReduceResult {
    // If the call eager deopts (e.g. because of incorrect speculation of the
    // call target), we need to do the full call in the continuation.
    EagerDeoptFrameScope eager_deopt_continuation(
        &reducer_, GetContext(), Builtin::kCallIteratorWithFeedback, {},
        base::VectorOf<ValueNode*>({receiver, iterator_method,
                                    GetSmiConstant(call_slot_index),
                                    GetConstant(feedback())}));
    // If the call lazy deopts, we can assume the call itself happened and the
    // continuation only has to do the post-call checks.
    LazyDeoptFrameScope deopt_continuation(
        &reducer_, GetContext(),
        Builtin::kCallIteratorWithFeedbackLazyDeoptContinuation);

    FeedbackSlot call_slot = FeedbackVector::ToSlot(call_slot_index);
    compiler::FeedbackSource call_feedback{feedback(), call_slot};

    CallArguments args(ConvertReceiverMode::kAny, {receiver});
    ReduceResult result_call =
        BuildCallWithFeedback(iterator_method, args, call_feedback);

    if (result_call.IsDoneWithAbort()) return result_call;
    DCHECK(result_call.IsDoneWithValue());
    return Select(
        [&](BranchBuilder& builder) {
          return BuildBranchIfJSReceiver(builder, result_call.value());
        },
        [&] { return result_call; }, throw_symbol_iterator_invalid);
  };
  // Check if the iterator_method is undefined and call the method otherwise.
  return Select(
      [&](BranchBuilder& builder) {
        return BuildBranchIfUndefined(builder, iterator_method);
      },
      throw_iterator_error, call_iterator_method);
}

ReduceResult MaglevGraphBuilder::VisitGetIterator() {
  // GetIterator <object>
  ValueNode* receiver = LoadRegister(0);
  int load_slot = iterator_.GetFeedbackSlotOperand(1);
  int call_slot = iterator_.GetFeedbackSlotOperand(2);
  PROCESS_AND_RETURN_IF_DONE(
      TryReduceGetIterator(receiver, load_slot, call_slot), SetAccumulator);
  // Fallback to the builtin.
  ValueNode* context = GetContext();
  return SetAccumulator(AddNewNode<GetIterator>({context, receiver}, load_slot,
                                                call_slot, feedback()));
}

MaybeReduceResult MaglevGraphBuilder::TryReduceForOfNext(ValueNode* iterator,
                                                         ValueNode* next_method,
                                                         int call_slot) {
  compiler::FeedbackSource feedback_source{feedback(),
                                           FeedbackVector::ToSlot(call_slot)};

  // The feedback for ForOfNext is laid out as:
  // - Call feedback for the .next() call.
  // - Load feedback for the iterated object (dummy loadic).
  // - Load feedback for the .value property.
  // - Load feedback for the .done property.
  int call_slot_size = FeedbackMetadata::GetSlotSize(FeedbackSlotKind::kCall);
  int load_slot_size =
      FeedbackMetadata::GetSlotSize(FeedbackSlotKind::kLoadProperty);

  FeedbackSlot iterated_object_slot(call_slot + call_slot_size);
  compiler::FeedbackSource iterated_object_feedback(feedback_source.vector,
                                                    iterated_object_slot);

  FeedbackSlot value_slot(iterated_object_slot.ToInt() + load_slot_size);
  compiler::FeedbackSource value_feedback(feedback_source.vector, value_slot);

  FeedbackSlot done_slot(value_slot.ToInt() + load_slot_size);
  compiler::FeedbackSource done_feedback(feedback_source.vector, done_slot);

  const compiler::ProcessedFeedback& processed_feedback =
      broker()->GetFeedbackForCall(feedback_source);
  if (processed_feedback.IsInsufficient()) {
    return {};
  }
  DCHECK_EQ(processed_feedback.kind(), compiler::ProcessedFeedback::kCall);
  const compiler::CallFeedback& call_feedback = processed_feedback.AsCall();
  if (call_feedback.target().has_value() &&
      call_feedback.target()->IsJSFunction()) {
    compiler::JSFunctionRef feedback_target =
        call_feedback.target()->AsJSFunction();
    compiler::SharedFunctionInfoRef shared = feedback_target.shared(broker());
    if (shared.HasBuiltinId() &&
        shared.builtin_id() == Builtin::kArrayIteratorPrototypeNext) {
      PROCESS_AND_RETURN_IF_DONE(
          TryReduceArrayIteratorForOfNext(
              iterator, next_method, feedback_source, done_feedback,
              value_feedback, iterated_object_feedback),
          SetAccumulator);
    }
  }

  return SetAccumulator(BuildForOfNextFallback(
      iterator, next_method, feedback_source, done_feedback, value_feedback));
}

MaybeReduceResult MaglevGraphBuilder::TryReduceArrayIteratorForOfNext(
    ValueNode* iterator, ValueNode* next_method,
    compiler::FeedbackSource& feedback_source,
    compiler::FeedbackSource& done_feedback,
    compiler::FeedbackSource& value_feedback,
    compiler::FeedbackSource& iterated_object_feedback) {
  if (!broker()->dependencies()->DependOnArrayIteratorProtector() ||
      !broker()->dependencies()->DependOnNoElementsProtector()) {
    return {};
  }

  // Check all feedback conditions before emitting any nodes. If the fast path
  // isn't applicable, return {} and let the caller use BuildForOfNextFallback.

  // TODO(marja): The iterated_object_slot is a dummy LoadIC slot that
  // ForOfNextHelper fires as LoadIC(iterated_object, Symbol.iterator) solely to
  // collect the map of the iterated object. Reading it here via
  // GetFeedbackForPropertyAccess is a hack; ideally the bytecode would have a
  // dedicated feedback slot for the iterated object's map.
  const compiler::ProcessedFeedback& iterated_feedback =
      broker()->GetFeedbackForPropertyAccess(iterated_object_feedback,
                                             compiler::AccessMode::kLoad,
                                             broker()->iterator_symbol());
  if (iterated_feedback.kind() != compiler::ProcessedFeedback::kNamedAccess) {
    return {};
  }
  const compiler::NamedAccessFeedback& named_feedback =
      iterated_feedback.AsNamedAccess();
  if (named_feedback.maps().empty()) {
    return {};
  }

  ZoneVector<compiler::MapRef> double_maps(zone());
  ZoneVector<compiler::MapRef> tagged_maps(zone());
  for (compiler::MapRef map : named_feedback.maps()) {
    // TODO(marja): Support other kinds of iterated objects, like TypedArrays.
    if (!map.IsJSArrayMap() || !IsFastElementsKind(map.elements_kind())) {
      return {};
    }
    if (IsDoubleElementsKind(map.elements_kind())) {
      double_maps.push_back(map);
    } else {
      tagged_maps.push_back(map);
    }
  }

  std::optional<ElementsKind> double_kind;
  if (!double_maps.empty()) {
    double_kind = double_maps[0].elements_kind();
    for (compiler::MapRef map : double_maps) {
      bool union_ok =
          UnionElementsKindUptoSize(&*double_kind, map.elements_kind());
      CHECK(union_ok);
    }
  }

  std::optional<ElementsKind> tagged_kind;
  if (!tagged_maps.empty()) {
    tagged_kind = tagged_maps[0].elements_kind();
    for (compiler::MapRef map : tagged_maps) {
      bool union_ok =
          UnionElementsKindUptoSize(&*tagged_kind, map.elements_kind());
      CHECK(union_ok);
    }
  }

  compiler::NativeContextRef nc = broker()->target_native_context();
  compiler::MapRef initial_map = nc.initial_array_iterator_map(broker());

  RETURN_IF_ABORT(BuildCheckMaps(iterator, base::VectorOf({initial_map})));

  ValueNode* iterator_kind;
  GET_VALUE_OR_ABORT(
      iterator_kind,
      BuildLoadTaggedField(iterator, offsetof(JSArrayIterator, kind_),
                           NodeType::kSmi));

  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value,
      Select(
          [&](BranchBuilder& builder) {
            return BuildBranchIfInt32Compare(
                builder, Operation::kEqual, iterator_kind,
                GetSmiConstant(static_cast<int>(IterationKind::kValues)));
          },
          [&]() -> ReduceResult {
            ValueNode* iterated_object;
            GET_VALUE_OR_ABORT(
                iterated_object,
                BuildLoadTaggedField(
                    iterator, offsetof(JSArrayIterator, iterated_object_),
                    NodeType::kJSReceiver));

            RETURN_IF_ABORT(BuildCheckMaps(
                iterated_object, base::VectorOf(named_feedback.maps())));

            ValueNode* index;
            GET_VALUE_OR_ABORT(
                index, BuildLoadTaggedField(
                           iterator, offsetof(JSArrayIterator, next_index_),
                           NodeType::kNumber));

            // Since the array has fast elements, its length is a Smi, and the
            // Smi loads below are safe.
            ValueNode* length;
            GET_VALUE_OR_ABORT(length, BuildLoadJSArrayLength(iterated_object,
                                                              NodeType::kSmi));

            ValueNode* int32_index;
            GET_VALUE_OR_ABORT(int32_index, GetInt32ElementIndex(index));
            ValueNode* int32_length;
            GET_VALUE_OR_ABORT(int32_length, GetInt32ElementIndex(length));

            MaglevSubGraphBuilder subgraph(this, 2);
            MaglevSubGraphBuilder::Variable ret_value(0);
            MaglevSubGraphBuilder::Variable loaded_element(1);

            RETURN_IF_ABORT(subgraph.WithFallback(
                {&ret_value},
                [&](MaglevSubGraphBuilder::Label* out_of_bounds)
                    -> ReduceResult {
                  // Branch: index < length. The index is coming from the array
                  // iterator object, so we can be sure it's not negative.
                  RETURN_IF_ABORT(subgraph.GotoIfFalse<BranchIfInt32Compare>(
                      out_of_bounds, {int32_index, int32_length},
                      Operation::kLessThan));

                  // In-bounds branch:
                  ValueNode* elem = nullptr;
                  if (double_maps.empty()) {
                    // Only tagged maps (already checked via global
                    // BuildCheckMaps)
                    GET_VALUE_OR_ABORT(
                        elem, BuildElementLoadOnJSArrayOrJSObject(
                                  iterated_object, int32_index,
                                  base::VectorOf(tagged_maps), *tagged_kind,
                                  KeyedAccessLoadMode::kHandleHoles));
                  } else if (tagged_maps.empty()) {
                    // Only double maps (already checked via global
                    // BuildCheckMaps)
                    GET_VALUE_OR_ABORT(
                        elem, BuildElementLoadOnJSArrayOrJSObject(
                                  iterated_object, int32_index,
                                  base::VectorOf(double_maps), *double_kind,
                                  KeyedAccessLoadMode::kHandleHoles));
                  } else {
                    // Both tagged and double maps (already checked via global
                    // BuildCheckMaps)
                    ValueNode* iterated_object_map;
                    GET_VALUE_OR_ABORT(iterated_object_map,
                                       BuildLoadMap(iterated_object));

                    RETURN_IF_ABORT(subgraph.WithFallback(
                        {&loaded_element},
                        [&](MaglevSubGraphBuilder::Label* double_branch)
                            -> ReduceResult {
                          for (compiler::MapRef map : double_maps) {
                            RETURN_IF_ABORT(
                                subgraph.GotoIfTrue<BranchIfReferenceEqual>(
                                    double_branch,
                                    {iterated_object_map, GetConstant(map)}));
                          }

                          // Tagged path (fallthrough)
                          // Since it didn't match double_maps, and it must be
                          // one of named_feedback.maps(), it is guaranteed to
                          // be one of tagged_maps.
                          // TODO(marja): BuildElementLoadOnJSArrayOrJSObject
                          // does another bounds check -> refactor that out.
                          ValueNode* tagged_elem;
                          GET_VALUE_OR_ABORT(
                              tagged_elem,
                              BuildElementLoadOnJSArrayOrJSObject(
                                  iterated_object, int32_index,
                                  base::VectorOf(tagged_maps), *tagged_kind,
                                  KeyedAccessLoadMode::kHandleHoles));
                          subgraph.set(loaded_element, tagged_elem);
                          return ReduceResult::Done();
                        },
                        [&]() -> ReduceResult {
                          // Double path
                          // TODO(marja): BuildElementLoadOnJSArrayOrJSObject
                          // does another bounds check -> refactor that out.
                          ValueNode* double_elem;
                          GET_VALUE_OR_ABORT(
                              double_elem,
                              BuildElementLoadOnJSArrayOrJSObject(
                                  iterated_object, int32_index,
                                  base::VectorOf(double_maps), *double_kind,
                                  KeyedAccessLoadMode::kHandleHoles));
                          subgraph.set(loaded_element, double_elem);
                          return ReduceResult::Done();
                        },
                        static_cast<int>(double_maps.size())));
                    elem = subgraph.get(loaded_element);
                  }

                  subgraph.set(ret_value, elem);

                  // Add 1 to index (cannot overflow since the max JSArray
                  // length is below the Smi limit).
                  ValueNode* next_index;
                  GET_VALUE_OR_ABORT(
                      next_index,
                      AddNewNode<Int32Add>({int32_index, GetInt32Constant(1)}));
                  RETURN_IF_ABORT(
                      reducer_.RecordType(next_index, NodeType::kSmi));

                  // Update [[NextIndex]] (store cannot abort).
                  CHECK_NO_ABORT(BuildStoreTaggedFieldNoWriteBarrier(
                      iterator, next_index,
                      offsetof(JSArrayIterator, next_index_),
                      StoreTaggedMode::kDefault));
                  return ReduceResult::Done();
                },
                [&]() -> ReduceResult {
                  // Out-of-bounds branch:
                  subgraph.set(ret_value,
                               GetRootConstant(RootIndex::kTheHoleValue));
                  return ReduceResult::Done();
                }));
            return subgraph.get(ret_value);
          },
          [&]() -> ReduceResult {
            // TODO(marja): support the "keys" and "entries" iteration kinds.
            return BuildForOfNextFallback(iterator, next_method,
                                          feedback_source, done_feedback,
                                          value_feedback);
          }));

  return value;
}

ReduceResult MaglevGraphBuilder::BuildForOfNextFallback(
    ValueNode* iterator, ValueNode* next_method,
    compiler::FeedbackSource& feedback_source,
    compiler::FeedbackSource& done_feedback,
    compiler::FeedbackSource& value_feedback) {
  ValueNode* result_object;
  CallArguments args(ConvertReceiverMode::kAny, {iterator});
  {
    LazyDeoptFrameScope lazy_call_scope(
        &reducer_, GetContext(), Builtin::kForOfNextResultDeoptContinuation, {},
        {});

    GET_VALUE_OR_ABORT(result_object,
                       ReduceCall(next_method, args, feedback_source));
  }

  ValueNode* done;
  {
    EagerDeoptFrameScope eager_done_scope(
        &reducer_, GetContext(), Builtin::kForOfNextResultDeoptContinuation, {},
        base::VectorOf<ValueNode*>({result_object}));

    // Check if result is a JSReceiver.
    RETURN_IF_ABORT(BuildCheckJSReceiver(result_object));

    LazyDeoptFrameScope lazy_done_scope(
        &reducer_, GetContext(),
        Builtin::kForOfNextLoadDoneLazyDeoptContinuation, {},
        base::VectorOf<ValueNode*>({result_object}));

    // Load 'done' property.
    MaybeReduceResult done_result = TryBuildLoadNamedProperty(
        result_object, broker()->done_string(), done_feedback);
    RETURN_IF_ABORT(done_result);
    if (done_result.IsFail()) {
      GET_VALUE_OR_ABORT(done, AddNewNode<LoadNamedGeneric>(
                                   {GetContext(), result_object},
                                   broker()->done_string(), done_feedback));
    } else {
      DCHECK(done_result.IsDoneWithValue());
      done = done_result.value();
    }
  }

  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value,
      Select(
          [&](BranchBuilder& builder) {
            return BuildBranchIfToBooleanTrue(builder, done);
          },
          [&]() -> ReduceResult {
            return GetRootConstant(RootIndex::kTheHoleValue);
          },
          [&]() -> ReduceResult {
            EagerDeoptFrameScope eager_value_scope(
                &reducer_, GetContext(),
                Builtin::kForOfNextLoadValueEagerDeoptContinuation, {},
                base::VectorOf<ValueNode*>({result_object}));
            LazyDeoptFrameScope lazy_value_scope(
                &reducer_, GetContext(),
                Builtin::kForOfNextLoadValueLazyDeoptContinuation, {}, {});
            RETURN_IF_DONE(TryBuildLoadNamedProperty(
                result_object, broker()->value_string(), value_feedback));
            return AddNewNode<LoadNamedGeneric>({GetContext(), result_object},
                                                broker()->value_string(),
                                                value_feedback);
          }));

  return value;
}

ReduceResult MaglevGraphBuilder::VisitForOfNext() {
  // ForOfNext <iterator> <next> <call_slot>

  ValueNode* iterator = LoadRegister(0);
  ValueNode* next_method = LoadRegister(1);

  int call_slot = iterator_.GetFeedbackSlotOperand(2);

  RETURN_IF_DONE(TryReduceForOfNext(iterator, next_method, call_slot));

  return SetAccumulator(BuildCallBuiltinWithTaggedInputs<Builtin::kForOfNext>(
      {iterator, next_method, GetConstant(feedback()),
       GetSmiConstant(call_slot)}));
}

ReduceResult MaglevGraphBuilder::VisitDebugger() {
  return BuildCallRuntime(Runtime::kHandleDebuggerStatement, {});
}

ReduceResult MaglevGraphBuilder::VisitIncBlockCounter() {
  ValueNode* closure = GetClosure();
  ValueNode* tagged_closure;
  GET_VALUE_OR_ABORT(tagged_closure, GetTaggedValue(closure));
  ValueNode* coverage_array_slot =
      GetSmiConstant(iterator_.GetCoverageSlotOperand(0));
  BuildCallBuiltin<Builtin::kIncBlockCounter>(
      {tagged_closure, coverage_array_slot});
  return ReduceResult::Done();
}

ReduceResult MaglevGraphBuilder::VisitAbort() {
  AbortReason reason = static_cast<AbortReason>(GetFlag8Operand(0));
  return reducer_.BuildAbort(reason);
}

ReduceResult MaglevGraphBuilder::VisitWide() { UNREACHABLE(); }
ReduceResult MaglevGraphBuilder::VisitExtraWide() { UNREACHABLE(); }
#define DEBUG_BREAK(Name, ...) \
  ReduceResult MaglevGraphBuilder::Visit##Name() { UNREACHABLE(); }
DEBUG_BREAK_BYTECODE_LIST(DEBUG_BREAK)
#undef DEBUG_BREAK
ReduceResult MaglevGraphBuilder::VisitIllegal() { UNREACHABLE(); }

void MaglevGraphBuilder::InitializeScopeInfo() {
  SetCurrentScopeInfo(compilation_unit_->incoming_context_scope_info());
}

bool MaglevGraphBuilder::Build() {
  DCHECK(!is_inline());
  if (should_abort_compilation_) return false;

  compilation_unit_->InitializeSpecializationContextForTopLevel();

  DCHECK_EQ(inlining_id_, SourcePosition::kNotInlined);
  reducer_.SetBytecodeOffset(entrypoint_);
  reducer_.SetStartSourcePosition(inlining_id_);

  StartPrologue();
  for (int i = 0; i < parameter_count(); i++) {
    // TODO(v8:7700): Consider creating InitialValue nodes lazily.
    ValueNode* v = AddNewNodeNoInputConversion<InitialValue>(
        {}, interpreter::Register::FromParameterIndex(i), NodeType::kUnknown);
    DCHECK_EQ(graph()->parameters().size(), static_cast<size_t>(i));
    graph()->parameters().push_back(v);
    SetArgument(i, v);
    if (i == 0) {
      // This is the receiver (the "this" register).
      if (is_sloppy(
              compilation_unit_->shared_function_info().language_mode()) &&
          !compilation_unit_->shared_function_info().native()) {
        if (reducer_.RecordType(v, NodeType::kJSReceiver).IsDoneWithAbort()) {
          return false;
        }
      }
      // In strict mode (or for native functions), the receiver can be pretty
      // much anything (ie, not just a JSReceiver but also a Smi or undefined,
      // and in derived constructors it can even be the_hole). The type would be
      // NodeType::kUnknown, so we just don't set it.
    }
  }

  BuildRegisterFrameInitialization();

  // Don't use the AddNewNode helper for the function entry stack check, so
  // that we can set a custom deopt frame on it.
  FunctionEntryStackCheck* function_entry_stack_check =
      NodeBase::New<FunctionEntryStackCheck>(zone(), 0);
  new (function_entry_stack_check->lazy_deopt_info()) LazyDeoptInfo(
      zone(), GetDeoptFrameForEntryStackCheck(),
      interpreter::Register::invalid_value(), 0, compiler::FeedbackSource());
  reducer_.AddInitializedNodeToGraph(function_entry_stack_check);

  if (!compilation_unit_->is_osr() && ShouldEmitInterruptBudgetChecks()) {
    DCHECK_GT(bytecode().length(), 0);
    if (AddNewNode<ReduceInterruptBudgetForEntry>({GetFeedbackCell()},
                                                  bytecode().length())
            .IsDoneWithAbort()) {
      return false;
    }
  }

  BuildMergeStates();
  InitializeScopeInfo();
  EndPrologue();
  in_prologue_ = false;

  BuildBody();
  return !should_abort_compilation_;
}

void MaglevGraphBuilder::PrewalkBytecode() {
  switch (iterator_.current_bytecode()) {
    case interpreter::Bytecode::kPushContext: {
      interpreter::Register reg = iterator_.GetRegisterOperand(0);
      register_scope_infos_[reg] = GetCurrentScopeInfo();
      SetCurrentScopeInfo(accumulator_scope_info_);
      break;
    }
    case interpreter::Bytecode::kPopContext: {
      interpreter::Register reg = iterator_.GetRegisterOperand(0);
      SetCurrentScopeInfo(register_scope_infos_[reg]);
      break;
    }
    case interpreter::Bytecode::kCreateBlockContext:
    case interpreter::Bytecode::kCreateEvalContext:
    case interpreter::Bytecode::kCreateFunctionContextWithCells:
    case interpreter::Bytecode::kCreateFunctionContext: {
      accumulator_scope_info_ =
          GetCurrentScopeInfo().Push(GetRefOperand<ScopeInfo>(0));
      break;
    }
    case interpreter::Bytecode::kCreateCatchContext:
    case interpreter::Bytecode::kCreateWithContext: {
      accumulator_scope_info_ =
          GetCurrentScopeInfo().Push(GetRefOperand<ScopeInfo>(1));
      break;
    }
    case interpreter::Bytecode::kCallRuntime: {
      uint16_t function_id = iterator_.GetRuntimeIdOperand(0);
      if (function_id == Runtime::kNewFunctionContext) {
        accumulator_scope_info_ = GetCurrentScopeInfo().Push(
            compilation_unit_->shared_function_info().scope_info(broker()));
      }
      break;
    }
    case interpreter::Bytecode::kMov: {
      interpreter::Register src = iterator_.GetRegisterOperand(0);
      interpreter::Register dst = iterator_.GetRegisterOperand(1);
      register_scope_infos_[dst] = register_scope_infos_[src];
      break;
    }
    case interpreter::Bytecode::kLdar: {
      interpreter::Register src = iterator_.GetRegisterOperand(0);
      accumulator_scope_info_ = register_scope_infos_[src];
      break;
    }
    case interpreter::Bytecode::kStar: {
      interpreter::Register dst = iterator_.GetRegisterOperand(0);
      register_scope_infos_[dst] = accumulator_scope_info_;
      break;
    }
#define SHORT_STAR_CASE(Name, ...) case interpreter::Bytecode::k##Name:
    SHORT_STAR_BYTECODE_LIST(SHORT_STAR_CASE) {
      interpreter::Register dst = interpreter::Register::FromShortStar(
          iterator_.current_bytecode());
      register_scope_infos_[dst] = accumulator_scope_info_;
      break;
    }
#undef SHORT_STAR_CASE
    default:
      break;
  }
}

void MaglevGraphBuilder::OsrPrewalk() {
  if (!compilation_unit_->is_osr()) return;
  // Single forward pass reconstructing the context scope at each
  // reachable offset before the entrypoint.
  const int bytecode_length = bytecode().length();
  const int first_register =
      interpreter::Register::FromParameterIndex(0).index();
  const int last_register =
      interpreter::Register(compilation_unit_->register_count() - 1).index();
  const int registers_size = last_register - first_register + 1;
  const int context_index =
      interpreter::Register::current_context().index() - first_register;
  DCHECK_LE(0, context_index);
  DCHECK_LT(context_index, registers_size);

  struct OsrScopeState {
    base::Vector<ContextScopeInfo> registers;
    ContextScopeInfo accumulator;
  };
  auto snapshot = [&]() -> OsrScopeState {
    base::Vector<ContextScopeInfo> registers =
        zone()->AllocateVector<ContextScopeInfo>(registers_size);
    for (int i = first_register; i <= last_register; ++i) {
      registers[i - first_register] =
          register_scope_infos_[interpreter::Register(i)];
    }
    return OsrScopeState{registers, accumulator_scope_info_};
  };
  auto restore = [&](const OsrScopeState& state) {
    for (int i = first_register; i <= last_register; ++i) {
      register_scope_infos_[interpreter::Register(i)] =
          state.registers[i - first_register];
    }
    accumulator_scope_info_ = state.accumulator;
  };
  auto context_scope_of = [&](const OsrScopeState& state) {
    return state.registers[context_index];
  };

  ZoneMap<int, OsrScopeState> saved_states(zone());
  ZoneVector<bool> is_reachable(bytecode_length + 1, false, zone());

  const bool has_handlers = bytecode().handler_table_size() > 0;
  std::optional<HandlerTable> table;
  if (has_handlers) table.emplace(*bytecode().object());

  auto propagate = [&](int target, const OsrScopeState& state) {
    DCHECK_LE(0, target);
    DCHECK_LE(target, bytecode_length);
    is_reachable[target] = true;
    auto it = saved_states.find(target);
    if (it == saved_states.end()) {
      saved_states.emplace(target, state);
    } else {
      DCHECK_EQ(context_scope_of(it->second), context_scope_of(state));
    }
  };

  is_reachable[0] = true;
  bool previous_fallsthrough = true;
  uint32_t next_handler_record = 0;

  for (iterator_.SetOffset(0); iterator_.current_offset() < entrypoint_;
       iterator_.Advance()) {
    int offset = iterator_.current_offset();
    interpreter::Bytecode bytecode = iterator_.current_bytecode();

    HandleTryBlock(offset, /*set_context_scope_info=*/false);

    if (!is_reachable[offset]) {
      previous_fallsthrough = false;
      continue;
    }

    auto it = saved_states.find(offset);
    if (it != saved_states.end()) {
      if (previous_fallsthrough) {
        DCHECK_EQ(
            context_scope_of(it->second),
            register_scope_infos_[interpreter::Register::current_context()]);
      } else {
        restore(it->second);
      }
    }

    if (has_handlers) {
      while (next_handler_record < table->NumberOfRangeEntries() &&
             static_cast<int>(table->GetRangeStart(next_handler_record)) <
                 offset) {
        next_handler_record++;
      }
      for (uint32_t i = next_handler_record;
           i < table->NumberOfRangeEntries() &&
           static_cast<int>(table->GetRangeStart(i)) == offset;
           ++i) {
        if (table->GetRangeStart(i) == table->GetRangeEnd(i)) continue;
        int handler = table->GetRangeHandler(i);
        interpreter::Register context_reg(table->GetRangeData(i));
        OsrScopeState handler_state = snapshot();
        handler_state.registers[context_index] =
            register_scope_infos_[context_reg];
        propagate(handler, handler_state);
      }
    }

    PrewalkBytecode();

    bool fallsthrough = true;
    if (interpreter::Bytecodes::IsJump(bytecode)) {
      propagate(iterator_.GetJumpTargetOffset(), snapshot());
      if (!interpreter::Bytecodes::IsConditionalJump(bytecode)) {
        fallsthrough = false;
      }
    } else if (bytecode == interpreter::Bytecode::kSwitchOnGeneratorState) {
      propagate(iterator_.next_offset(), snapshot());
      fallsthrough = false;
    } else if (interpreter::Bytecodes::IsSwitch(bytecode)) {
      for (auto table_offset : iterator_.GetJumpTableTargetOffsets()) {
        propagate(table_offset.target_offset, snapshot());
      }
    } else if (bytecode == interpreter::Bytecode::kSuspendGenerator) {
      propagate(iterator_.next_offset(), snapshot());
      fallsthrough = false;
    } else if (interpreter::Bytecodes::Returns(bytecode) ||
               interpreter::Bytecodes::UnconditionallyThrows(bytecode)) {
      fallsthrough = false;
    }
    if (fallsthrough) is_reachable[iterator_.next_offset()] = true;
    previous_fallsthrough = fallsthrough;
  }

  if (!is_reachable[entrypoint_]) {
    should_abort_compilation_ = true;
    return;
  }
  if (!previous_fallsthrough) {
    auto it = saved_states.find(entrypoint_);
    if (it != saved_states.end()) {
      restore(it->second);
    }
  }

  merge_states_[entrypoint_]->set_context_scope_info(GetCurrentScopeInfo());

  for (auto& [offset, state] : saved_states) {
    if (offset <= entrypoint_) continue;
    if (offset >= bytecode_length) continue;
    ContextScopeInfo scope = context_scope_of(state);
    if (!scope.has_value()) continue;
    if (merge_states_[offset] != nullptr) {
      merge_states_[offset]->set_context_scope_info(scope);
    } else if (is_resumable_function_ &&
               dead_scope_infos_.find(offset) == dead_scope_infos_.end()) {
      dead_scope_infos_.insert({offset, scope});
    }
  }
}

void MaglevGraphBuilder::BuildBody() {
  OsrPrewalk();
  if (should_abort_compilation_) return;
  int position = 0;
  while (!source_position_iterator_.done() &&
         source_position_iterator_.code_offset() < entrypoint_) {
    position = source_position_iterator_.source_position().ScriptOffset();
    source_position_iterator_.Advance();
  }
  reducer_.SetSourcePosition(position, inlining_id_);
  for (iterator_.SetOffset(entrypoint_); !iterator_.done();
       iterator_.Advance()) {
    local_isolate_->heap()->Safepoint();
    int offset = iterator_.current_offset();
    if (V8_UNLIKELY(IsLoopHeader(offset))) {
      if (loop_headers_to_peel_.Contains(offset)) {
        PeelLoop();
        DCHECK_EQ(iterator_.current_bytecode(),
                  interpreter::Bytecode::kJumpLoop);
        continue;
      }
      BuildLoopHeader(offset);
    }
    if (VisitSingleBytecode().IsDoneWithAbort()) {
      MarkBytecodeDead();
    }
  }
  DCHECK_EQ(loop_effects_stack_.size(),
            is_inline() && caller_details_->loop_effects ? 1 : 0);
}

SourcePosition MaglevGraphBuilder::GetCurrentSourcePosition() const {
  return reducer_.current_provenance().position;
}

BasicBlock* MaglevGraphBuilder::current_block() const {
  return reducer_.current_block();
}
void MaglevGraphBuilder::set_current_block(BasicBlock* block) {
  reducer_.set_current_block(block);
}

compiler::FeedbackSource MaglevGraphBuilder::current_speculation_feedback() {
  return reducer_.current_speculation_feedback();
}

bool MaglevGraphBuilder::ShouldEmitInterruptBudgetChecks() {
  if (is_inline()) {
    return false;
  }
  if (is_turbolev()) {
    // As the top-tier compiler, Turboshaft doesn't need interrupt budget
    // checks.
    return false;
  }
  return v8_flags.force_emit_interrupt_budget_checks || v8_flags.turbofan;
}

bool MaglevGraphBuilder::ShouldEmitOsrInterruptBudgetChecks(
    FeedbackSlot feedback_slot, BytecodeOffset osr_offset) {
  if (!v8_flags.turbofan || !v8_flags.use_osr || !v8_flags.osr_from_maglev) {
    return false;
  }
  // TODO(olivf) OSR from maglev requires lazy recompilation (see
  // CompileOptimizedOSRFromMaglev for details). Without this we end up in
  // deopt loops, e.g., in chromium content_unittests.
  if (!OptimizingCompileDispatcher::Enabled()) {
    return false;
  }
  // TODO(olivf) OSR'ing from inlined loops is something we might want, but
  // can't with our current osr-from-maglev implementation. The reason is that
  // we OSR up by first going down to the interpreter. For inlined loops this
  // means we would deoptimize to the caller and then probably end up in the
  // same maglev osr code again, before reaching the turbofan OSR code in the
  // callee. The solution is to support osr from maglev without
  // deoptimization.
  if (is_inline()) {
    return false;
  }
  auto osr_from_maglev =
      OsrFromMaglevStrategies::FromIntegral(v8_flags.osr_from_maglev);
  if (osr_from_maglev.contains(OsrFromMaglevStrategy::kAlways)) {
    return true;
  }
  if (osr_from_maglev.contains(OsrFromMaglevStrategy::kOnOsrCompile) &&
      graph_->is_osr()) {
    return true;
  }
  if (osr_from_maglev.contains(OsrFromMaglevStrategy::kIfLoopOsrd)) {
    if (graph_->is_osr() && compilation_unit_->osr_offset() == osr_offset) {
      return true;
    }
    std::optional<Tagged<Code>> maybe_osr_code =
        FeedbackNexusForSlot(feedback_slot)
            .GetOptimizedOsrCode(broker()->isolate());
    if (maybe_osr_code.has_value()) return true;
  }
  return false;
}

BasicBlock* MaglevGraphBuilder::CreateEdgeSplitBlock(
    BasicBlockRef& jump_targets, BasicBlock* predecessor) {
  TRACE(TraceColor::kDarkYellow << "New empty block " << TraceColor::kInfo
                                << TraceNewline{} << known_node_aspects());
  DCHECK_NULL(current_block());
  set_current_block(zone()->New<BasicBlock>(nullptr, zone()));
  BasicBlock* result = FinishBlockNoAbort<Jump>({}, &jump_targets);
  result->set_edge_split_block(predecessor);
#ifdef DEBUG
  reducer_.StartNewPeriod();
#endif  // DEBUG
  return result;
}

void MaglevGraphBuilder::ProcessMergePointAtExceptionHandlerStart(int offset) {
  MergePointInterpreterFrameState& merge_state = *merge_states_[offset];
  DCHECK_EQ(merge_state.predecessor_count(), 0);

  // Copy state.
  current_interpreter_frame_.CopyFrom(*compilation_unit_, merge_state);
  SetCurrentScopeInfo(merge_state.context_scope_info());

  // Expressions would have to be explicitly preserved across exceptions.
  // However, at this point we do not know which ones might be used.
  current_interpreter_frame_.known_node_aspects()->ClearAvailableExpressions();
  current_interpreter_frame_.known_node_aspects()->ClearTaggedKeyedProperties();

  // Merges aren't simple fallthroughs, so we should reset the checkpoint
  // validity.
  ResetBuilderCachedState();

  // Register exception phis.
  if (has_graph_labeller()) {
    for (Phi* phi : *merge_states_[offset]->phis()) {
      graph_labeller()->RegisterNode(phi, compilation_unit_,
                                     BytecodeOffset(offset),
                                     GetCurrentSourcePosition());
      TRACE("  " << phi << "  " << PrintNodeLabel(phi) << ": "
                 << PrintNode(phi));
    }
  }
}

void MaglevGraphBuilder::BuildLoopHeader(int offset) {
  DCHECK(bytecode_analysis().IsLoopHeader(offset));
  DCHECK(!loop_headers_to_peel_.Contains(offset));
  DCHECK_IMPLIES(merge_states_[offset] != nullptr,
                 !merge_states_[offset]->is_loop() &&
                     !merge_states_[offset]->is_exception_handler());
  const compiler::LoopInfo& loop_info =
      bytecode_analysis().GetLoopInfoFor(offset);
  // The nodes below belong to the loop header, not to the bytecode we were
  // building before it.
  UpdateSourceAndBytecodePosition(offset);

  if (current_block() == nullptr && merge_states_[offset] == nullptr) {
    // No live forward edge reaches the header. A resumable loop is also
    // entered through resume edges that bypass its header, so it can still be
    // reached through its back-edge alone. Any other loop is dead, and
    // VisitSingleBytecode aborts it.
    DCHECK_EQ(predecessor_count(offset), 0);
    if (!loop_info.resumable() || is_inline() || graph()->is_osr()) return;
    LoopMergePointInterpreterFrameState* loop_state =
        MergePointInterpreterFrameState::NewForLoop(
            *compilation_unit_, is_inline(), graph(), offset, 1,
            GetInLivenessFor(offset), &loop_info,
            /*has_been_peeled=*/false,
            resumable_context_may_change_ ? nullptr : initial_context_);
    // The forward edges died before reaching the header, but they still carry
    // the context scope info of the loop entry, which MergeDeadIntoFrameState
    // stashed away for us.
    if (auto it = dead_scope_infos_.find(offset);
        it != dead_scope_infos_.end()) {
      loop_state->set_context_scope_info(it->second);
    }
    merge_states_[offset] = loop_state;
    UpdatePredecessorCount(offset, 1);
    return;
  }

  // Merge the fallthrough edge with the other forward edges, if there are any.
  if (current_block() != nullptr && merge_states_[offset] != nullptr) {
    MergeIntoFrameState(FinishBlockNoAbort<Jump>({}, &jump_targets_[offset]),
                        offset);
  }

  // The loop header takes a single forward edge. When the bytecode has
  // several, they are merged in a pre-header block, which becomes the block we
  // are currently building.
  DCHECK_IMPLIES(merge_states_[offset] == nullptr,
                 predecessor_count(offset) == 1);
  if (MergePointInterpreterFrameState* forward = merge_states_[offset]) {
    DCHECK_EQ(forward->predecessors_so_far(), forward->predecessor_count());
    current_interpreter_frame_.CopyFrom(*compilation_unit_, *forward);
    SetCurrentScopeInfo(forward->context_scope_info());
    if (forward->predecessor_count() > 1) {
      TRACE(TraceColor::kDarkYellow
            << "New block (loop pre-header @" << forward << ") at "
            << compilation_unit()->shared_function_info().object());
      ProcessMergePointPredecessors(*forward, jump_targets_[offset]);
      StartNewBlock(/*predecessor*/ nullptr, forward, jump_targets_[offset]);
      // The forward jumps are bound to the pre-header, so the loop header
      // needs a fresh ref list.
      new (&jump_targets_[offset]) BasicBlockRef();
    }
  }

  uint32_t forward_predecessor_count = predecessor_count(offset);
  LoopMergePointInterpreterFrameState* loop_state =
      MergePointInterpreterFrameState::NewForLoop(
          *compilation_unit_, is_inline(), graph(), offset, 2,
          GetInLivenessFor(offset), &loop_info,
          /*has_been_peeled=*/false,
          resumable_context_may_change_ ? nullptr : initial_context_);

  // Close the loop's single forward predecessor, unless the jump that reached
  // this offset already closed it.
  BasicBlock* predecessor;
  if (current_block() != nullptr) {
    predecessor =
        !loop_state->is_resumable_loop() && need_checkpointed_loop_entry()
            ? FinishBlockNoAbort<CheckpointedJump>({}, &jump_targets_[offset])
            : FinishBlockNoAbort<Jump>({}, &jump_targets_[offset]);
  } else {
    predecessor = merge_states_[offset]->predecessor_at(0);
  }

  // From now on the loop header has exactly two predecessors: the forward edge
  // above and the back-edge.
  merge_states_[offset] = loop_state;
  UpdatePredecessorCount(offset,
                         2 - static_cast<int>(forward_predecessor_count));
  DCHECK_IMPLIES(
      loop_state->is_resumable_loop() && !resumable_context_may_change_,
      GetContext() == initial_context_);
  loop_state->Merge(graph(), is_tracing(), *compilation_unit_,
                    current_interpreter_frame_, predecessor,
                    GetCurrentScopeInfo());
}

void MaglevGraphBuilder::ProcessMergePoint(int offset,
                                           bool preserve_known_node_aspects) {
  // First copy the merge state to be the current state.
  MergePointInterpreterFrameState& merge_state = *merge_states_[offset];
  if (merge_state.is_loop() && !merge_state.has_context_scope_info()) {
    merge_state.set_context_scope_info(GetCurrentScopeInfo());
  }
  DCHECK_IMPLIES(
      iterator_.current_bytecode() == interpreter::Bytecode::kResumeGenerator,
      merge_state.context_scope_info() == GetCurrentScopeInfo());
  current_interpreter_frame_.CopyFrom(*compilation_unit_, merge_state,
                                      preserve_known_node_aspects);
  SetCurrentScopeInfo(merge_state.context_scope_info());

  ProcessMergePointPredecessors(merge_state, jump_targets_[offset]);
}

void MaglevGraphBuilder::ProcessMergePointPredecessors(
    MergePointInterpreterFrameState& merge_state, BasicBlockRef& jump_targets) {
  // Merges aren't simple fallthroughs, so we should reset state which is
  // cached directly on the builder instead of on the merge states.
  ResetBuilderCachedState();

  if (merge_state.is_loop()) {
    CHECK_EQ(merge_state.predecessors_so_far(),
             merge_state.predecessor_count() - 1);
  } else {
    CHECK_EQ(merge_state.predecessors_so_far(),
             merge_state.predecessor_count());
  }

  if (merge_state.predecessor_count() == 1) {
    RegisterPhisWithGraphLabeller(merge_state);
    return;
  }

  // Set up edge-split.
  int predecessor_index = merge_state.predecessor_count() - 1;
  if (merge_state.is_loop()) {
    // For loops, the JumpLoop block hasn't been generated yet, and so isn't
    // in the list of jump targets. IT's the last predecessor, so drop the
    // index by one.
    DCHECK(merge_state.is_unmerged_loop());
    predecessor_index--;
  }
  BasicBlockRef* old_jump_targets = jump_targets.Reset();
  while (old_jump_targets != nullptr) {
    SBXCHECK_GE(predecessor_index, 0);
    BasicBlock* predecessor = merge_state.predecessor_at(predecessor_index);
    CHECK(predecessor);
    ControlNode* control = predecessor->control_node();
    if (control->Is<ConditionalControlNode>()) {
      // CreateEmptyBlock automatically registers itself with the offset.
      predecessor = CreateEdgeSplitBlock(jump_targets, predecessor);
      // Set the old predecessor's (the conditional block) reference to
      // point to the new empty predecessor block.
      old_jump_targets = old_jump_targets->SetToBlockAndReturnNext(predecessor);
      merge_state.set_predecessor_at(predecessor_index, predecessor);
    } else {
      // Re-register the block in the offset's ref list.
      old_jump_targets = old_jump_targets->MoveToRefList(&jump_targets);
    }
    // We only set the predecessor id after splitting critical edges, to make
    // sure the edge split blocks pick up the correct predecessor index.
    predecessor->set_predecessor_id(predecessor_index--);
  }
  DCHECK_EQ(predecessor_index, -1);
  RegisterPhisWithGraphLabeller(merge_state);
}

void MaglevGraphBuilder::RegisterPhisWithGraphLabeller(
    MergePointInterpreterFrameState& merge_state) {
  if (!has_graph_labeller()) return;

  for (Phi* phi : *merge_state.phis()) {
    reducer_.RegisterNode(phi);
    TRACE("  " << phi << "  " << PrintNodeLabel(phi) << ": " << PrintNode(phi));
  }
}

void MaglevGraphBuilder::OnAbruptBlockEnd(BasicBlock* block) {
  unobserved_context_slot_stores_.clear();
  graph()->Add(block);
}

void MaglevGraphBuilder::KillPeeledLoopTargets(int peelings) {
  DCHECK_EQ(iterator_.current_bytecode(), interpreter::Bytecode::kJumpLoop);
  int target = iterator_.GetJumpTargetOffset();
  // Since we ended up not peeling we must kill all the doubly accounted
  // jumps out of the loop.
  interpreter::BytecodeArrayIterator iterator(bytecode().object());
  for (iterator.SetOffset(target);
       iterator.current_offset() < iterator_.current_offset();
       iterator.Advance()) {
    interpreter::Bytecode bc = iterator.current_bytecode();
    DCHECK_NE(bc, interpreter::Bytecode::kJumpLoop);
    int kill = -1;
    if (interpreter::Bytecodes::IsJump(bc) &&
        iterator.GetJumpTargetOffset() > iterator_.current_offset()) {
      kill = iterator.GetJumpTargetOffset();
    } else if (is_inline() && interpreter::Bytecodes::Returns(bc)) {
      kill = inline_exit_offset();
    }
    if (kill != -1) {
      if (merge_states_[kill]) {
        for (int i = 0; i < peelings; ++i) {
          merge_states_[kill]->MergeDead(*compilation_unit_);
        }
      }
      UpdatePredecessorCount(kill, -peelings);
    }
  }
}

void MaglevGraphBuilder::MarkBytecodeDead() {
  DCHECK_NULL(current_block());
  if (is_resumable_function_) {
    int current_offset = iterator_.current_offset();
    if (merge_states_[current_offset] != nullptr &&
        merge_states_[current_offset]->has_context_scope_info()) {
      SetCurrentScopeInfo(merge_states_[current_offset]->context_scope_info());
    } else {
      auto it = dead_scope_infos_.find(current_offset);
      if (it != dead_scope_infos_.end()) {
        SetCurrentScopeInfo(it->second);
      }
    }
    HandleTryBlock(current_offset);
    PrewalkBytecode();
  }
  TRACE(TraceColor::kRed << "DEAD " << " : " << TraceBytecode(iterator_));

  // If the current bytecode is a jump to elsewhere, then this jump is
  // also dead and we should make sure to merge it as a dead predecessor.
  interpreter::Bytecode bytecode = iterator_.current_bytecode();
  if (interpreter::Bytecodes::IsForwardJump(bytecode)) {
    // Jumps merge into their target, and conditional jumps also merge into
    // the fallthrough.
    MergeDeadIntoFrameState(iterator_.GetJumpTargetOffset());
    if (interpreter::Bytecodes::IsConditionalJump(bytecode)) {
      MergeDeadIntoFrameState(iterator_.next_offset());
    }
  } else if (bytecode == interpreter::Bytecode::kJumpLoop) {
    // JumpLoop merges into its loop header, which has to be treated
    // specially by the merge.
    if (!in_peeled_iteration() || in_optimistic_peeling_iteration()) {
      MergeDeadLoopIntoFrameState(iterator_.GetJumpTargetOffset());
    }
  } else if (interpreter::Bytecodes::IsSwitch(bytecode)) {
    // Switches merge into their targets, and into the fallthrough.
    for (auto offset : iterator_.GetJumpTableTargetOffsets()) {
      MergeDeadIntoFrameState(offset.target_offset);
    }
    MergeDeadIntoFrameState(iterator_.next_offset());
  } else if (!interpreter::Bytecodes::Returns(bytecode) &&
             !interpreter::Bytecodes::UnconditionallyThrows(bytecode)) {
    // Any other bytecode that doesn't return or throw will merge into the
    // fallthrough.
    MergeDeadIntoFrameState(iterator_.next_offset(), true);
  } else if (bytecode == interpreter::Bytecode::kSuspendGenerator) {
    // Not an actual MergeDeadIntoFrameState since we'll only resume from
    // SwitchOnGeneratorState, but this is the only place where we'll know what
    // scope info we'll have there.
    int next_offset = iterator_.next_offset();
    if (merge_states_[next_offset] != nullptr) {
      merge_states_[next_offset]->set_context_scope_info(GetCurrentScopeInfo());
    }
    if (is_inline()) {
      MergeDeadIntoFrameState(inline_exit_offset());
    }
  } else if (interpreter::Bytecodes::Returns(bytecode) && is_inline()) {
    MergeDeadIntoFrameState(inline_exit_offset());
  }

  // TODO(leszeks): We could now continue iterating the bytecode
}

void MaglevGraphBuilder::UpdateSourceAndBytecodePosition(int offset) {
  reducer_.SetBytecodeOffset(offset);
  if (source_position_iterator_.done()) return;
  if (source_position_iterator_.code_offset() == offset) {
    reducer_.SetSourcePosition(
        source_position_iterator_.source_position().ScriptOffset(),
        inlining_id_);
    source_position_iterator_.Advance();
  } else {
    DCHECK_GT(source_position_iterator_.code_offset(), offset);
  }
}

void MaglevGraphBuilder::HandleTryBlock(int offset,
                                        bool set_context_scope_info) {
  // Handle exceptions if we have a table.
  if (bytecode().handler_table_size() == 0) return;
  // Pop all entries where offset >= end.
  while (IsInsideTryBlock()) {
    HandlerTableEntry& entry = catch_block_stack_.top();
    if (offset < entry.end) break;
    catch_block_stack_.pop();
  }
  // Push new entries from interpreter handler table where offset >= start
  // && offset < end.
  HandlerTable table(*bytecode().object());
  while (next_handler_table_index_ < table.NumberOfRangeEntries()) {
    int start = table.GetRangeStart(next_handler_table_index_);
    if (offset < start) break;
    int end = table.GetRangeEnd(next_handler_table_index_);
    if (offset >= end) {
      next_handler_table_index_++;
      continue;
    }
    int handler = table.GetRangeHandler(next_handler_table_index_);
    catch_block_stack_.push({end, handler});
    DCHECK_NOT_NULL(merge_states_[handler]);
    if (set_context_scope_info) {
      merge_states_[handler]->set_context_scope_info(GetCurrentScopeInfo());
    }
    next_handler_table_index_++;
  }
}

ReduceResult MaglevGraphBuilder::VisitSingleBytecode() {
  TRACE(TraceColor::kDarkCyan << std::setw(4) << iterator_.current_offset()
                              << " : " << TraceBytecode{iterator_});
  int offset = iterator_.current_offset();
  UpdateSourceAndBytecodePosition(offset);

  MergePointInterpreterFrameState* merge_state = merge_states_[offset];
  if (V8_UNLIKELY(merge_state != nullptr)) {
    bool preserve_known_node_aspects = in_optimistic_peeling_iteration() &&
                                       loop_headers_to_peel_.Contains(offset);
    if (merge_state->is_resumable_loop()) {
      current_for_in_state.enum_cache_indices = nullptr;
    }
    if (current_block() != nullptr) {
      // BuildLoopHeader already consumed the fallthrough edge of a loop header.
      DCHECK(!merge_state->is_loop());
      DCHECK(!preserve_known_node_aspects);
      // TODO(leszeks): Re-evaluate this DCHECK, we might hit it if the only
      // bytecodes in this basic block were only register juggling.
      // DCHECK(!node_buffer().empty());
      BasicBlock* predecessor =
          FinishBlockNoAbort<Jump>({}, &jump_targets_[offset]);
      merge_state->Merge(graph(), is_tracing(), *compilation_unit_,
                         current_interpreter_frame_, predecessor,
                         GetCurrentScopeInfo());
    }

    auto block_type = merge_state->is_exception_handler() ? "exception handler"
                      : merge_state->is_loop()            ? "loop header"
                                                          : "merge";
    TRACE(TraceColor::kDarkYellow
          << "New block (" << block_type << " @" << merge_state << ") at "
          << compilation_unit()->shared_function_info().object()
          << TraceColor::kInfo << TraceNewline{} << known_node_aspects());

    if (V8_UNLIKELY(merge_state->is_exception_handler())) {
      CHECK_EQ(predecessor_count(offset), 0);
      // If we have no reference to this block, then the exception handler is
      // dead.
      if (!jump_targets_[offset].has_ref() ||
          !merge_state->exception_handler_was_used()) {
        return ReduceResult::DoneWithAbort();
      }
      ProcessMergePointAtExceptionHandlerStart(offset);
    } else {
      ProcessMergePoint(offset, preserve_known_node_aspects);
    }

    if (is_loop_effect_tracking_enabled() && merge_state->is_loop()) {
      BeginLoopEffects(offset);
    }
    // We pass nullptr for the `predecessor` argument of StartNewBlock because
    // this block is guaranteed to have a merge_state_, and hence to not have
    // a `predecessor_` field.
    StartNewBlock(offset, /*predecessor*/ nullptr);
  } else if (V8_UNLIKELY(current_block() == nullptr)) {
    // If we don't have a current block, the bytecode must be dead (because of
    // some earlier deopt). Mark this bytecode dead too and return.
    // TODO(leszeks): Merge these two conditions by marking dead states with
    // a sentinel value.
    CHECK_EQ(predecessor_count(offset), 0);
    return ReduceResult::DoneWithAbort();
  }

  HandleTryBlock(offset);

  DCHECK_NOT_NULL(current_block());

#ifdef DEBUG
  // Clear new nodes for the next VisitFoo
  reducer_.StartNewPeriod();
#endif  // DEBUG

  if (iterator_.current_bytecode() == interpreter::Bytecode::kJumpLoop &&
      iterator_.GetJumpTargetOffset() < entrypoint_) {
    static_assert(kLoopsMustBeEnteredThroughHeader);
    CHECK(reducer_.EmitUnconditionalDeopt(DeoptimizeReason::kOSREarlyExit)
              .IsDoneWithAbort());
    return ReduceResult::DoneWithAbort();
  }

  switch (iterator_.current_bytecode()) {
#define BYTECODE_CASE(name, ...)       \
  case interpreter::Bytecode::k##name: \
    return Visit##name();
    BYTECODE_LIST(BYTECODE_CASE, BYTECODE_CASE)
#undef BYTECODE_CASE
  }
  UNREACHABLE();
}

// Add a new node with a dynamic set of inputs which are initialized by the
// `post_create_input_initializer` function before the node is added to the
// graph.
template <typename NodeT, typename Function, typename... Args>
ReduceResult MaglevGraphBuilder::AddNewNode(
    size_t input_count, Function&& post_create_input_initializer,
    Args&&... args) {
  static_assert(!std::is_base_of_v<ControlNode, NodeT>,
                "Use FinishBlock instead of AddNewNode to add control nodes");
  return reducer_.AddNewNode<NodeT>(
      input_count, std::forward<Function>(post_create_input_initializer),
      std::forward<Args>(args)...);
}

// Add a new node with a static set of inputs.
template <typename NodeT, typename... Args>
ReduceResult MaglevGraphBuilder::AddNewNode(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  static_assert(!std::is_base_of_v<ControlNode, NodeT>,
                "Use FinishBlock instead of AddNewNode to add control nodes");
  return reducer_.AddNewNode<NodeT>(inputs, std::forward<Args>(args)...);
}

template <typename NodeT, typename... Args>
NodeT* MaglevGraphBuilder::AddNewNodeNoInputConversion(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  static_assert(!std::is_base_of_v<ControlNode, NodeT>,
                "Use FinishBlock instead of AddNewNode to add control nodes");
  return reducer_.AddNewNodeNoInputConversion<NodeT>(
      inputs, std::forward<Args>(args)...);
}

CatchBlockDetails MaglevGraphBuilder::GetCurrentTryCatchBlock() {
  if (IsInsideTryBlock()) {
    // Inside a try-block.
    int offset = catch_block_stack_.top().handler;
    return {&jump_targets_[offset], this,
            merge_states_[offset]->exception_handler_was_used(), false, 0};
  }
  if (!is_inline()) {
    return CatchBlockDetails{};
  }
  return caller_details_->catch_block;
}

CatchBlockDetails MaglevGraphBuilder::GetTryCatchBlockForNonEagerInlining(
    ExceptionHandlerInfo* info) {
  if (!info->HasExceptionHandler()) return CatchBlockDetails{};
  int deopt_frame_distance =
      is_inline() && !IsInsideTryBlock()
          ? caller_details_->catch_block.deopt_frame_distance
          : 0;
  // Since this CatchBlockDetails is stored in a non-eager call site,
  // the catch block will already exist by the time inlining is attempted.
  return {info->catch_block_ref_address(), nullptr, !info->ShouldLazyDeopt(),
          true, deopt_frame_distance};
}

ReduceResult MaglevGraphBuilder::GetTaggedValue(
    ValueNode* value, UseReprHintRecording record_use_repr_hint) {
  return reducer_.GetTaggedValue(value, record_use_repr_hint);
}

ReduceResult MaglevGraphBuilder::GetTaggedValue(
    interpreter::Register reg, UseReprHintRecording record_use_repr_hint) {
  ValueNode* value = current_interpreter_frame_.get(reg);
  return GetTaggedValue(value, record_use_repr_hint);
}

ReduceResult MaglevGraphBuilder::GetInt32(ValueNode* value,
                                          bool can_be_heap_number) {
  return reducer_.GetInt32(value, can_be_heap_number);
}

ReduceResult MaglevGraphBuilder::GetInt32(ReduceResult value_result,
                                          bool can_be_heap_number) {
  ValueNode* value;
  GET_VALUE_OR_ABORT(value, value_result);
  return reducer_.GetInt32(value, can_be_heap_number);
}

ReduceResult MaglevGraphBuilder::EnsureInt32(ValueNode* value,
                                             bool can_be_heap_number) {
  return reducer_.EnsureInt32(value, can_be_heap_number);
}

ReduceResult MaglevGraphBuilder::EnsureInt32(interpreter::Register reg) {
  return EnsureInt32(current_interpreter_frame_.get(reg));
}

ReduceResult MaglevGraphBuilder::GetFloat64(ValueNode* value) {
  return reducer_.GetFloat64(value);
}

ReduceResult MaglevGraphBuilder::GetFloat64(interpreter::Register reg) {
  return GetFloat64(current_interpreter_frame_.get(reg));
}

ReduceResult MaglevGraphBuilder::GetFloat64ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  return reducer_.GetFloat64ForToNumber(value, assumed_input_type);
}

ReduceResult MaglevGraphBuilder::GetFloat64ForToNumber(
    interpreter::Register reg, NodeType assumed_input_type) {
  return GetFloat64ForToNumber(current_interpreter_frame_.get(reg),
                               assumed_input_type);
}

ReduceResult MaglevGraphBuilder::GetHoleyFloat64(ValueNode* value) {
  return reducer_.GetHoleyFloat64(value);
}

std::optional<int32_t> MaglevGraphBuilder::TryGetInt32Constant(
    ValueNode* value) {
  return reducer_.TryGetInt32Constant(value);
}
std::optional<uint32_t> MaglevGraphBuilder::TryGetUint32Constant(
    ValueNode* value) {
  return reducer_.TryGetUint32Constant(value);
}
std::optional<Float64> MaglevGraphBuilder::TryGetFloat64Constant(
    ValueNode* value, NodeType assumed_input_type) {
  return reducer_.TryGetFloat64Constant(value, assumed_input_type);
}

template <Builtin kBuiltin>
ReduceResult MaglevGraphBuilder::BuildCallBuiltinWithTaggedInputs(
    std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  if constexpr (Descriptor::HasContextParameter()) {
    return reducer_.BuildCallBuiltinWithTaggedInputs<kBuiltin>(GetContext(),
                                                               inputs);
  } else {
    return reducer_.BuildCallBuiltinWithTaggedInputs<kBuiltin>(inputs);
  }
}

template <Builtin kBuiltin>
CallBuiltin* MaglevGraphBuilder::BuildCallBuiltin(
    std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  if constexpr (Descriptor::HasContextParameter()) {
    return reducer_.BuildCallBuiltin<kBuiltin>(GetContext(), inputs);
  } else {
    return reducer_.BuildCallBuiltin<kBuiltin>(inputs);
  }
}

template <Builtin kBuiltin>
CallBuiltin* MaglevGraphBuilder::BuildCallBuiltin(
    std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  if constexpr (Descriptor::HasContextParameter()) {
    return reducer_.BuildCallBuiltin<kBuiltin>(GetContext(), inputs, feedback,
                                               slot_type);
  } else {
    return reducer_.BuildCallBuiltin<kBuiltin>(inputs, feedback, slot_type);
  }
}

template <Builtin kBuiltin>
ReduceResult MaglevGraphBuilder::BuildCallBuiltinWithTaggedInputs(
    std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  if constexpr (Descriptor::HasContextParameter()) {
    return reducer_.BuildCallBuiltinWithTaggedInputs<kBuiltin>(
        GetContext(), inputs, feedback, slot_type);
  } else {
    return reducer_.BuildCallBuiltinWithTaggedInputs<kBuiltin>(inputs, feedback,
                                                               slot_type);
  }
}

ReduceResult MaglevGraphBuilder::BuildCallRuntime(
    Runtime::FunctionId function_id, std::initializer_list<ValueNode*> inputs) {
  CallRuntime* result;
  GET_VALUE_OR_ABORT(
      result, AddNewNode<CallRuntime>(
                  inputs.size() + CallRuntime::kFixedInputCount,
                  [&](CallRuntime* call_runtime) {
                    int arg_index = 0;
                    for (auto* input : inputs) {
                      ValueNode* tagged_arg;
                      GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(input));
                      call_runtime->set_arg(arg_index++, tagged_arg);
                    }
                    return ReduceResult::Done();
                  },
                  function_id, GetContext()));

  if (RuntimeFunctionWillThrow(function_id)) {
    return reducer_.BuildAbort(AbortReason::kUnexpectedReturnFromThrow);
  }
  return result;
}

// TODO(victorgomes): Should register inputs be like constants? Ie,
// registered/allocated directly in the graph.
ValueNode* MaglevGraphBuilder::GetRegisterInput(Register reg) {
  DCHECK(!graph_->register_inputs().has(reg));
  graph_->register_inputs().set(reg);
  return AddNewNodeNoInputConversion<RegisterInput>({}, reg);
}

void MaglevGraphBuilder::Print(const char* str) {
  Handle<String> string_handle =
      local_isolate()->factory()->NewStringFromAsciiChecked(
          str, AllocationType::kOld);
  ValueNode* string_node = graph()->GetConstant(MakeRefAssumeMemoryFence(
      broker(), broker()->CanonicalPersistentHandle(string_handle)));
  CHECK(BuildCallRuntime(Runtime::kGlobalPrint, {string_node}).IsDone());
}

void MaglevGraphBuilder::Print(ValueNode* value) {
  CHECK(BuildCallRuntime(Runtime::kDebugPrint, {value}).IsDone());
}

void MaglevGraphBuilder::Print(const char* str, ValueNode* value) {
  Print(str);
  Print(value);
}

ValueNode* MaglevGraphBuilder::GetSecondValue(ValueNode* result) {
  // GetSecondReturnedValue must be added just after a node that calls a
  // builtin that expects 2 returned values. It simply binds kReturnRegister1
  // to a value node. Since the previous node must have been a builtin
  // call, the register is available in the register allocator. No gap moves
  // would be emitted between these two nodes.
  if (result->opcode() == Opcode::kCallRuntime) {
    DCHECK_EQ(result->Cast<CallRuntime>()->ReturnCount(), 2);
  } else if (result->opcode() == Opcode::kCallBuiltin) {
    DCHECK_EQ(result->Cast<CallBuiltin>()->ReturnCount(), 2);
  } else {
    DCHECK_EQ(result->opcode(), Opcode::kForInPrepare);
  }
  // {result} must be the last node in the current block.
  DCHECK_EQ(reducer_.GetLastNewNodeInCurrentBlockPosition(), result);
  return AddNewNodeNoInputConversion<GetSecondReturnedValue>({});
}

#ifdef DEBUG
bool MaglevGraphBuilder::IsNodeCreatedForThisBytecode(ValueNode* node) const {
  return reducer_.WasNodeCreatedDuringCurrentPeriod(node);
}
#endif  // DEBUG

template <typename NodeT>
void MaglevGraphBuilder::StoreRegisterPair(
    std::pair<interpreter::Register, interpreter::Register> target,
    NodeT* value) {
  const interpreter::Register target0 = target.first;
  const interpreter::Register target1 = target.second;

  DCHECK_EQ(interpreter::Register(target0.index() + 1), target1);
  DCHECK_EQ(value->ReturnCount(), 2);

  if (!v8_flags.maglev_cse) {
    // TODO(olivf): CSE might deduplicate this value and the one below.
    DCHECK(IsNodeCreatedForThisBytecode(value));
  }
  DCHECK(HasOutputRegister(target0));
  current_interpreter_frame_.set(target0, value);

  ValueNode* second_value = GetSecondValue(value);
  if (!v8_flags.maglev_cse) {
    DCHECK(IsNodeCreatedForThisBytecode(second_value));
  }
  DCHECK(HasOutputRegister(target1));
  current_interpreter_frame_.set(target1, second_value);

  // Make sure the lazy deopt info of this value, if any, is registered as
  // mutating these registers.
  DCHECK_IMPLIES(value->properties().can_lazy_deopt() &&
                     IsNodeCreatedForThisBytecode(value),
                 value->lazy_deopt_info()->IsResultRegister(target0));
  DCHECK_IMPLIES(value->properties().can_lazy_deopt() &&
                     IsNodeCreatedForThisBytecode(value),
                 value->lazy_deopt_info()->IsResultRegister(target1));
}

void MaglevGraphBuilder::AttachExceptionHandlerInfo(NodeBase* node) {
  CatchBlockDetails catch_block = GetCurrentTryCatchBlock();
  if (catch_block.ref) {
    if (!catch_block.exception_handler_was_used) {
      // Attach an empty live exception handler to mark that there's a
      // matching catch but we'll lazy deopt if we ever throw.
      new (node->exception_handler_info())
          ExceptionHandlerInfo(ExceptionHandlerInfo::kLazyDeopt);
      DCHECK(node->exception_handler_info()->HasExceptionHandler());
      DCHECK(node->exception_handler_info()->ShouldLazyDeopt());
      return;
    }

    DCHECK_IMPLIES(!IsInsideTryBlock(), is_inline());
    if (catch_block.block_already_exists) {
      DCHECK(!IsInsideTryBlock());
      // If we are inlining a function non-eagerly and we are not inside a
      // try block, then the catch block already exists.
      new (node->exception_handler_info()) ExceptionHandlerInfo(
          catch_block.ref->block_ptr(), catch_block.deopt_frame_distance);
    } else {
      // If we are inside a try block for the current builder or if we are
      // inside an eager inlined call inside a try block, the catch basic
      // block doesn't exist yet, use the ref-list mechanism.
      new (node->exception_handler_info()) ExceptionHandlerInfo(
          catch_block.ref, catch_block.deopt_frame_distance);
    }

    DCHECK(node->exception_handler_info()->HasExceptionHandler());
    DCHECK(!node->exception_handler_info()->ShouldLazyDeopt());

    if (MaglevGraphBuilder* handler = catch_block.handler_builder) {
      // Merge the current state into the handler state.
      handler->GetCatchBlockFrameState()->MergeThrow(
          graph(), is_tracing(), handler->current_interpreter_frame(),
          *current_interpreter_frame_.known_node_aspects(),
          handler->compilation_unit());
    }
  } else {
    // Patch no exception handler marker.
    // TODO(victorgomes): Avoid allocating exception handler data in this
    // case.
    new (node->exception_handler_info()) ExceptionHandlerInfo();
    DCHECK(!node->exception_handler_info()->HasExceptionHandler());
  }
}

void MaglevGraphBuilder::StartNewBlock(int offset, BasicBlock* predecessor) {
  StartNewBlock(predecessor, merge_states_[offset], jump_targets_[offset]);
}

void MaglevGraphBuilder::StartNewBlock(
    BasicBlock* predecessor, MergePointInterpreterFrameState* merge_state,
    BasicBlockRef& refs_to_block) {
  DCHECK_NULL(current_block());
  set_current_block(zone()->New<BasicBlock>(merge_state, zone()));
  if (merge_state == nullptr) {
    DCHECK_NOT_NULL(predecessor);
    current_block()->set_predecessor(predecessor);
  } else {
    merge_state->InitializeWithBasicBlock(current_block());
  }
  refs_to_block.Bind(current_block());
}

template <typename ControlNodeT, typename... Args>
std::optional<BasicBlock*> MaglevGraphBuilder::FinishBlock(
    std::initializer_list<ValueNode*> control_inputs, Args&&... args) {
  // Returning from inlined functions needs special care and shouldn't even emit
  // a Return, cf VisitReturn and VisitSuspendGenerator.
  DCHECK_IMPLIES((std::is_same_v<Return, ControlNodeT>), !is_inline());

  ReduceResult result = reducer_.AddNewControlNode<ControlNodeT>(
      control_inputs, std::forward<Args>(args)...);
  if (result.IsDoneWithAbort()) {
    return {};
  }

  // Clear unobserved context slot stores when there is any controlflow.
  // TODO(olivf): More precision could be achieved by tracking dominating
  // stores within known_node_aspects. For this we could use a stack of
  // stores, which we push on split and pop on merge.
  unobserved_context_slot_stores_.clear();

  BasicBlock* block = current_block();
  reducer_.FlushNodesToBlock();
  set_current_block(nullptr);
  graph()->Add(block);
  return block;
}

template <typename ControlNodeT, typename... Args>
BasicBlock* MaglevGraphBuilder::FinishBlockNoAbort(
    std::initializer_list<ValueNode*> control_inputs, Args&&... args) {
  auto result =
      FinishBlock<ControlNodeT>(control_inputs, std::forward<Args>(args)...);
  CHECK(result);
  return *result;
}

void MaglevGraphBuilder::StartFallthroughBlock(int next_block_offset,
                                               BasicBlock* predecessor) {
  // Start a new block for the fallthrough path, unless it's a merge point, in
  // which case we merge our state into it. A loop header always needs a merge
  // state to hold its loop phis, even with a single forward edge.
  DCHECK_NULL(current_block());

  if (predecessor_count(next_block_offset) == 1 &&
      !IsLoopHeader(next_block_offset)) {
    TRACE(TraceColor::kDarkYellow
          << "New block (single fallthrough) at "
          << *compilation_unit_->shared_function_info().object()
          << TraceColor::kInfo << TraceNewline{} << known_node_aspects());
    StartNewBlock(next_block_offset, predecessor);
  } else {
    MergeIntoFrameState(predecessor, next_block_offset);
  }
}

ReduceResult MaglevGraphBuilder::BuildLoadMap(ValueNode* object) {
  if (!object->is_tagged() && !object->is_holey_float64()) {
    // TODO(victorgomes): Implement the holey float64 case.
    return ReduceResult::Done(GetConstant(broker()->heap_number_map()));
  }
  return BuildLoadTaggedField(object, offsetof(HeapObject, map_),
                              NodeType::kAnyHeapObject);
}


void MaglevGraphBuilder::CalculatePredecessorCounts() {
  // Add 1 after the end of the bytecode so we can always write to the offset
  // after the last bytecode.
  uint32_t array_length = bytecode().length() + 1;
  predecessor_count_ = zone()->AllocateArray<uint32_t>(array_length);
  std::fill_n(predecessor_count_, entrypoint_, 0);
  std::fill_n(predecessor_count_ + entrypoint_, array_length - entrypoint_, 1);

  const int max_peelings = v8_flags.maglev_optimistic_peeled_loops ? 2 : 1;
  // We count jumps from peeled loops to outside of the loop twice.
  bool is_loop_peeling_iteration = false;
  std::optional<int> peeled_loop_end;
  interpreter::BytecodeArrayIterator iterator(bytecode().object());
  for (iterator.AdvanceTo(entrypoint_); !iterator.done(); iterator.Advance()) {
    interpreter::Bytecode bytecode = iterator.current_bytecode();
    if (allow_loop_peeling_ &&
        bytecode_analysis().IsLoopHeader(iterator.current_offset())) {
      const compiler::LoopInfo& loop_info =
          bytecode_analysis().GetLoopInfoFor(iterator.current_offset());
      // Generators use irreducible control flow, which makes loop peeling too
      // complicated.
      int size = loop_info.loop_end() - loop_info.loop_start();
      if (loop_info.innermost() && !loop_info.resumable() &&
          iterator.next_offset() < loop_info.loop_end() &&
          size < v8_flags.maglev_loop_peeling_max_size &&
          size + graph_->total_peeled_bytecode_size() <
              v8_flags.maglev_loop_peeling_max_size_cumulative) {
        DCHECK(!is_loop_peeling_iteration);
        graph_->add_peeled_bytecode_size(size);
        if (v8_flags.turbolev_non_eager_loop_peeling &&
            graph_->compilation_info()->is_turbolev() &&
            !(v8_flags.turbolev_eager_loop_peeling_osr && graph_->is_osr())) {
          graph_->peelable_loops().emplace_back(MaglevLoopPeelInfo{
              compilation_unit(), iterator.current_offset(), size});
        } else {
          is_loop_peeling_iteration = true;
          loop_headers_to_peel_.Add(iterator.current_offset());
          peeled_loop_end = bytecode_analysis().GetLoopEndOffsetForInnermost(
              iterator.current_offset());
        }
      }
    }
    if (interpreter::Bytecodes::IsJump(bytecode)) {
      if (is_loop_peeling_iteration &&
          bytecode == interpreter::Bytecode::kJumpLoop) {
        DCHECK_EQ(iterator.next_offset(), peeled_loop_end);
        is_loop_peeling_iteration = false;
        peeled_loop_end = {};
      }
      if (iterator.GetJumpTargetOffset() < entrypoint_) {
        static_assert(kLoopsMustBeEnteredThroughHeader);
        if (predecessor_count(iterator.GetJumpTargetOffset()) == 1) {
          // We encountered a JumpLoop whose loop header is not reachable
          // otherwise. This loop is either dead or the JumpLoop will bail
          // with DeoptimizeReason::kOSREarlyExit.
          InitializePredecessorCount(iterator.GetJumpTargetOffset(), 0);
        }
      } else if (bytecode == interpreter::Bytecode::kJumpLoop) {
        // A loop header is the target of a JumpLoop. It counts its forward
        // edges only, since the back-edge is added when BuildLoopHeader
        // creates the loop merge state.
        loop_headers_.Add(iterator.GetJumpTargetOffset());
      } else {
        UpdatePredecessorCount(iterator.GetJumpTargetOffset(), 1);
      }
      if (is_loop_peeling_iteration &&
          iterator.GetJumpTargetOffset() >= *peeled_loop_end) {
        // Jumps from within the peeled loop to outside need to be counted
        // twice, once for the peeled and once for the regular loop body.
        UpdatePredecessorCount(iterator.GetJumpTargetOffset(), max_peelings);
      }
      if (!interpreter::Bytecodes::IsConditionalJump(bytecode)) {
        UpdatePredecessorCount(iterator.next_offset(), -1);
      }
    } else if (interpreter::Bytecodes::IsSwitch(bytecode)) {
      for (auto offset : iterator.GetJumpTableTargetOffsets()) {
        UpdatePredecessorCount(offset.target_offset, 1);
      }
    } else if (interpreter::Bytecodes::Returns(bytecode) ||
               interpreter::Bytecodes::UnconditionallyThrows(bytecode)) {
      UpdatePredecessorCount(iterator.next_offset(), -1);
      // Collect inline return jumps in the slot after the last bytecode.
      if (is_inline() && interpreter::Bytecodes::Returns(bytecode)) {
        UpdatePredecessorCount(array_length - 1, 1);
        if (is_loop_peeling_iteration) {
          UpdatePredecessorCount(array_length - 1, max_peelings);
        }
      }
    }
    // TODO(leszeks): Also consider handler entries (the bytecode analysis)
    // will do this automatically I guess if we merge this into that.
  }
  if (!is_inline()) {
    DCHECK_EQ(0, predecessor_count(bytecode().length()));
  }
}

bool MaglevGraphBuilder::IsInsideLoopInTheCurrentFunction() const {
  int loop_header_offset =
      bytecode_analysis().GetLoopOffsetFor(iterator_.current_offset());
  if (loop_header_offset != -1) {
    const compiler::LoopInfo& loop_info =
        bytecode_analysis().GetLoopInfoFor(loop_header_offset);
    if (loop_info.parent_offset() == -1) {
      // This is the outmost loop, if we're actually inside the peel, we are
      // not really in a loop.
      return !in_peeled_iteration() || in_optimistic_peeling_iteration();
    }
    return true;
  }
  return false;
}

bool MaglevGraphBuilder::IsInsideLoop() const {
  if (is_inline() && caller_details()->loop_depth > 0) return true;
  return IsInsideLoopInTheCurrentFunction();
}

int MaglevGraphBuilder::GetLoopDepth() const {
  return (is_inline() ? caller_details()->loop_depth : 0) +
         IsInsideLoopInTheCurrentFunction();
}

ReduceResult MaglevGraphBuilder::BuildSmiUntag(ValueNode* node) {
  return reducer_.BuildSmiUntag(node);
}

VirtualObject* MaglevGraphBuilder::CreateJSObject(compiler::MapRef map) {
  return reducer_.CreateJSObject(map);
}

ReduceResult MaglevGraphBuilder::BuildInlinedAllocation(
    VirtualObject* object, AllocationType allocation_type) {
  return reducer_.BuildInlinedAllocation(object, allocation_type);
}

void MaglevGraphBuilder::FlushNodesToBlock() { reducer_.FlushNodesToBlock(); }

#undef TRACE
#undef MAGLEV_FAIL
#undef TRACE_CANNOT_INLINE

}  // namespace v8::internal::maglev
