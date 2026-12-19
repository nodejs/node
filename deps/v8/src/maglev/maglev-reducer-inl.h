// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_REDUCER_INL_H_
#define V8_MAGLEV_MAGLEV_REDUCER_INL_H_

#include "src/maglev/maglev-reducer.h"
// Include the non-inl header before the rest of the headers.
#include <algorithm>
#include <cmath>

#include "src/base/bits.h"
#include "src/base/container-utils.h"
#include "src/base/division-by-constant.h"
#include "src/base/ieee754.h"
#include "src/base/logging.h"
#include "src/builtins/builtins.h"
#include "src/codegen/interface-descriptors.h"
#include "src/common/scoped-modification.h"
#include "src/compiler/access-info.h"
#include "src/compiler/common-utils.h"
#include "src/compiler/frame-states.h"
#include "src/compiler/processed-feedback.h"
#include "src/ic/handler-configuration.h"
#include "src/maglev/maglev-cse.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-map-inference.h"
#include "src/maglev/maglev-node-type.h"
#include "src/numbers/conversions.h"
#include "src/numbers/ieee754.h"
#include "src/objects/heap-number-inl.h"
#ifdef V8_INTL_SUPPORT
#include "src/objects/intl-objects.h"
#endif
#include "src/objects/js-regexp-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/ordered-hash-table.h"
#include "src/utils/utils.h"

#define TRACE(...)                        \
  if (V8_UNLIKELY(is_tracing())) {        \
    TraceLogger(tracer()) << __VA_ARGS__; \
  }

#define MAGLEV_FAIL(...)                                                  \
  TRACE("Failed " << __func__ << ":" << __LINE__ << ": " << __VA_ARGS__); \
  return {};

namespace v8 {
namespace internal {
namespace maglev {

inline void DebugVerifyBuiltinDeoptFrame(
    const DeoptFrame::FrameData& data,
    compiler::ContinuationFrameStateMode mode) {
#ifdef DEBUG
  DCHECK_EQ(data.tag(), DeoptFrame::FrameType::kBuiltinContinuationFrame);
  const DeoptFrame::BuiltinContinuationFrameData& frame =
      data.get<DeoptFrame::BuiltinContinuationFrameData>();
  if (frame.maybe_js_target) {
    int stack_parameter_count =
        Builtins::GetStackParameterCount(frame.builtin_id);
    DCHECK_EQ(stack_parameter_count,
              frame.parameters.length() +
                  compiler::DeoptimizerParameterCountFor(mode));
  } else {
    CallInterfaceDescriptor descriptor =
        Builtins::CallInterfaceDescriptorFor(frame.builtin_id);
    DCHECK_EQ(descriptor.GetParameterCount(),
              frame.parameters.length() +
                  compiler::DeoptimizerParameterCountFor(mode));
  }
#endif
}

template <typename BaseT>
MaglevReducer<BaseT>::LazyDeoptFrameScope::LazyDeoptFrameScope(
    MaglevReducer* reducer, ValueNode* context, Builtin continuation,
    compiler::OptionalJSFunctionRef maybe_js_target,
    base::Vector<ValueNode* const> parameters)
    : reducer_(reducer),
      data_(DeoptFrame::BuiltinContinuationFrameData{
          continuation,
          parameters.empty() ? base::Vector<ValueNode*>{}
                             : reducer->zone()->CloneVector(parameters),
          context, maybe_js_target}),
      parent_(reducer->current_lazy_deopt_scope_) {
  if (!parameters.empty()) {
    if (Allocation* receiver =
            parameters[0]->UnwrapAliases()->TryCast<Allocation>()) {
      // We escape the first argument, since the builtin continuation call can
      // trigger a stack iteration, which expects the receiver to be a
      // materialized object.
      receiver->ForceEscaping();
    }
  }
  DebugVerifyBuiltinDeoptFrame(data_,
                               compiler::ContinuationFrameStateMode::LAZY);
  reducer->current_lazy_deopt_scope_ = this;
}

template <typename BaseT>
MaglevReducer<BaseT>::LazyDeoptFrameScope::LazyDeoptFrameScope(
    MaglevReducer* reducer, ValueNode* context, ValueNode* receiver,
    const MaglevCompilationUnit& unit, SourcePosition position)
    : reducer_(reducer),
      data_(DeoptFrame::ConstructInvokeStubFrameData{unit, position, receiver,
                                                     context}),
      parent_(reducer->current_lazy_deopt_scope_) {
  reducer->current_lazy_deopt_scope_ = this;
}

template <typename BaseT>
MaglevReducer<BaseT>::LazyDeoptFrameScope::~LazyDeoptFrameScope() {
  reducer_->current_lazy_deopt_scope_ = parent_;
  if constexpr (ReducerBaseWithDeoptFrameScopeHooks<BaseT>) {
    reducer_->base_->OnEndDeoptFrameScope();
  }
}

template <typename BaseT>
MaglevReducer<BaseT>::EagerDeoptFrameScope::EagerDeoptFrameScope(
    MaglevReducer* reducer, ValueNode* context, Builtin continuation,
    compiler::OptionalJSFunctionRef maybe_js_target,
    base::Vector<ValueNode* const> parameters, Nesting nesting)
    : reducer_(reducer),
      data_(DeoptFrame::BuiltinContinuationFrameData{
          continuation,
          parameters.empty() ? base::Vector<ValueNode*>{}
                             : reducer->zone()->CloneVector(parameters),
          context, maybe_js_target}),
      parent_(reducer->current_lazy_deopt_scope_),
      previous_(reducer->current_eager_deopt_scope_) {
  DCHECK_IMPLIES(nesting == kMustBeOutermost, previous_ == nullptr);
  if constexpr (ReducerBaseWithDeoptFrameScopeHooks<BaseT>) {
    reducer->base_->OnBeginEagerDeoptFrameScope();
  }
  if (!parameters.empty()) {
    if (Allocation* receiver =
            parameters[0]->UnwrapAliases()->TryCast<Allocation>()) {
      // We escape the first argument, since the builtin continuation call can
      // trigger a stack iteration, which expects the receiver to be a
      // materialized object.
      receiver->ForceEscaping();
    }
  }
  DebugVerifyBuiltinDeoptFrame(data_,
                               compiler::ContinuationFrameStateMode::EAGER);
  reducer->current_eager_deopt_scope_ = this;
}

template <typename BaseT>
MaglevReducer<BaseT>::EagerDeoptFrameScope::~EagerDeoptFrameScope() {
  reducer_->current_eager_deopt_scope_ = previous_;
  if constexpr (ReducerBaseWithDeoptFrameScopeHooks<BaseT>) {
    reducer_->base_->OnEndDeoptFrameScope();
  }
}

template <typename BaseT>
template <typename NodeT, typename Function, typename... Args>
ReduceResult MaglevReducer<BaseT>::AddNewNode(
    size_t input_count, Function&& post_create_input_initializer,
    Args&&... args) {
  NodeT* node =
      NodeBase::New<NodeT>(zone(), input_count, std::forward<Args>(args)...);
  RETURN_IF_ABORT(post_create_input_initializer(node));
  return AttachExtraInfoAndAddToGraph(node);
}

template <typename BaseT>
template <typename NodeT, typename... Args>
ReduceResult MaglevReducer<BaseT>::AddNewNode(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  static_assert(IsFixedInputNode<NodeT>());
  DCHECK_EQ(inputs.size(), NodeT::kInputCount);
  if constexpr (Node::participate_in_cse(Node::opcode_of<NodeT>) &&
                ReducerBaseWithKNA<BaseT>) {
    return AddNewNodeOrGetEquivalent<NodeT>(true, inputs,
                                            std::forward<Args>(args)...);
  } else {
    NodeT* node = NodeBase::New<NodeT>(zone(), inputs.size(),
                                       std::forward<Args>(args)...);
    RETURN_IF_ABORT(SetNodeInputs(node, inputs));
    return AttachExtraInfoAndAddToGraph(node);
  }
}

template <typename BaseT>
template <typename NodeT, typename... Args>
NodeT* MaglevReducer<BaseT>::AddNewNodeNoInputConversion(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  static_assert(IsFixedInputNode<NodeT>());
  DCHECK_EQ(inputs.size(), NodeT::kInputCount);
  if constexpr (Node::participate_in_cse(Node::opcode_of<NodeT>) &&
                ReducerBaseWithKNA<BaseT>) {
    ReduceResult result = AddNewNodeOrGetEquivalent<NodeT>(
        false, inputs, std::forward<Args>(args)...);
    // Without input conversion, AddNewNodeOrGetEquivalent cannot bail out.
    DCHECK(result.IsDoneWithPayload());
    return result.node()->Cast<NodeT>();
  } else {
    NodeT* node = NodeBase::New<NodeT>(zone(), inputs.size(),
                                       std::forward<Args>(args)...);
    SetNodeInputsNoConversion(node, inputs);
    return AttachExtraInfoAndAddToGraph(node);
  }
}

template <typename BaseT>
template <typename NodeT, typename... Args>
NodeT* MaglevReducer<BaseT>::AddUnbufferedNewNodeNoInputConversion(
    BasicBlock* block, std::initializer_list<ValueNode*> inputs,
    Args&&... args) {
  ScopedModification<BasicBlock*> save_block(&current_block_, block);
  DCHECK_EQ(add_new_node_mode_, AddNewNodeMode::kBuffered);
  add_new_node_mode_ = AddNewNodeMode::kUnbuffered;
  NodeT* node =
      AddNewNodeNoInputConversion<NodeT>(inputs, std::forward<Args>(args)...);
  add_new_node_mode_ = AddNewNodeMode::kBuffered;
  return node;
}

template <typename BaseT>
template <typename ControlNodeT, typename... Args>
ReduceResult MaglevReducer<BaseT>::AddNewControlNode(
    std::initializer_list<ValueNode*> raw_inputs, Args&&... args) {
  static_assert(IsFixedInputNode<ControlNodeT>());
  DCHECK_EQ(raw_inputs.size(), ControlNodeT::kInputCount);
  // Convert inputs before creating the control node, since ControlNodeT's
  // constructor links its BasicBlockRefs into jump_targets_ and bailing out
  // after that would leave dangling refs.
  std::array<ValueNode*, ControlNodeT::kInputCount> inputs;
  RETURN_IF_ABORT(ConvertNodeInputs<ControlNodeT>(raw_inputs, inputs));
  ControlNodeT* control_node = NodeBase::New<ControlNodeT>(
      zone(), inputs.size(), std::forward<Args>(args)...);
  SetNodeInputsNoConversion(control_node, inputs);
  AttachEagerDeoptInfo(control_node);
  AttachDeoptCheckpoint(control_node);
  AttachLazyDeoptInfo(control_node);
  AttachExceptionHandlerInfo(control_node);
  static_assert(!ControlNodeT::kProperties.can_write());
  control_node->set_owner(current_block());
  current_block()->set_control_node(control_node);
  if (has_graph_labeller()) {
    RegisterNode(control_node);
    TRACE(TraceNewControlNode(control_node));
  }
  return ReduceResult::Done();
}

template <typename BaseT>
template <typename NodeT, typename... Args>
ReduceResult MaglevReducer<BaseT>::AddNewNodeOrGetEquivalent(
    bool convert_inputs, std::initializer_list<ValueNode*> raw_inputs,
    Args&&... args) {
  static constexpr Opcode op = Node::opcode_of<NodeT>;
  static_assert(Node::participate_in_cse(op));
  using options_result =
      std::invoke_result_t<decltype(&NodeT::options), const NodeT>;
  static_assert(std::is_assignable_v<options_result, std::tuple<Args...>>,
                "Instruction participating in CSE needs options() returning "
                "a tuple matching the constructor arguments");
  static_assert(IsFixedInputNode<NodeT>());

  std::array<ValueNode*, NodeT::kInputCount> inputs;
  // Nodes with zero input count don't have kInputRepresentations defined.
  if constexpr (NodeT::kInputCount > 0) {
    int i = 0;
    constexpr UseReprHintRecording hint = ShouldRecordUseReprHint<NodeT>();
    for (ValueNode* raw_input : raw_inputs) {
      if (convert_inputs) {
        GET_VALUE_OR_ABORT(
            inputs[i],
            ConvertInputTo<hint>(raw_input, NodeT::kInputRepresentations[i]));
      } else {
        CHECK(ValueRepresentationIs(
            raw_input->properties().value_representation(),
            NodeT::kInputRepresentations[i]));
        inputs[i] = raw_input;
      }
      // Unwrap so the hash matches cse::HashNode()/TryCSE, which hash unwrapped
      // inputs.
      inputs[i] = inputs[i]->UnwrapAliases();
      i++;
    }
  }

  uint32_t hash = 0;
  if (v8_flags.maglev_cse) {
    if constexpr (NodeT::kInputCount > 0) {
      cse::CanonicalizeCommutative<NodeT>(inputs);
    }
    hash = static_cast<uint32_t>(cse::fast_hash_combine(
        cse::fast_hash_combine(base::hash_value(op),
                               std::forward<Args>(args)...),
        inputs));
    NodeT* node = known_node_aspects().template FindExpression<NodeT>(
        hash, inputs, std::forward<Args>(args)...);
    if (node) return node;

    if constexpr (Node::opcode_of<NodeT> == Opcode::kLoadFixedArrayElement) {
      if (LoadFixedArrayElement* cached =
              known_node_aspects().TryFindTaggedKeyedProperty(inputs[0],
                                                              inputs[1])) {
        if (cached->options() ==
            std::forward_as_tuple(std::forward<Args>(args)...)) {
          return cached;
        }
      }
    }
  }

  NodeT* node =
      NodeBase::New<NodeT>(zone(), inputs.size(), std::forward<Args>(args)...);
  SetNodeInputsNoConversion(node, inputs);
  DCHECK_EQ(node->options(), std::tuple{std::forward<Args>(args)...});
  if (v8_flags.maglev_cse) {
    known_node_aspects().AddExpression(hash, node);
    if constexpr (Node::opcode_of<NodeT> == Opcode::kLoadFixedArrayElement) {
      known_node_aspects().RecordTaggedKeyedProperty(inputs[0], inputs[1],
                                                     node);
    }
  }
  return AttachExtraInfoAndAddToGraph(node);
}

template <typename BaseT>
void MaglevReducer<BaseT>::AddInitializedNodeToGraph(Node* node) {
  // VirtualObjects should never be add to the Maglev graph.
  DCHECK(!node->Is<VirtualObject>());
  graph_->increment_total_nodes();
  // ~Subgraph() restores current_block() to the block before the splice so that
  // sequential sibling subgraphs within the same reduced node can chain onto
  // the pending splice (see comment in ~Subgraph()). Therefore, when emitting a
  // regular node after a subgraph has finished (active_subgraph_ == nullptr),
  // route it to pending_splice().exit->nodes() so it lands after the splice.
  // When inside an active subgraph (active_subgraph_ != nullptr), add nodes to
  // current_block() as usual.
  if (V8_UNLIKELY(HasPendingSplice() && active_subgraph_ == nullptr)) {
    BasicBlock* exit = pending_splice().exit;
    DCHECK_NOT_NULL(exit);
    exit->nodes().push_back(node);
    node->set_owner(exit);
  } else if (current_block_position_.is_at_end()) {
    if (V8_UNLIKELY(add_new_node_mode_ == AddNewNodeMode::kUnbuffered)) {
      current_block_->nodes().push_back(node);
    } else {
      new_nodes_at_end_.push_back(node);
    }
    node->set_owner(current_block());
  } else {
    DCHECK_EQ(add_new_node_mode_, AddNewNodeMode::kBuffered);
    new_nodes_at_.push_back(
        std::make_pair(current_block_position_.index(), node));
    node->set_owner(current_block());
  }
  if (node->properties().can_throw()) period_added_throwing_node_ = true;
  if (V8_UNLIKELY(has_graph_labeller())) RegisterNode(node);
  TRACE(TraceNewNode{node});
#ifdef DEBUG
  new_nodes_current_period_.insert(node);
#endif  // debug
}

template <typename BaseT>
template <UseReprHintRecording hint>
ReduceResult MaglevReducer<BaseT>::ConvertInputTo(
    ValueNode* input, ValueRepresentation expected) {
  ValueRepresentation repr = input->properties().value_representation();
  if (ValueRepresentationIs(repr, expected)) return input;
  // If the reducer base does not track KNA, it must convert its own input.
  if constexpr (ReducerBaseWithKNA<BaseT>) {
    switch (expected) {
      case ValueRepresentation::kAnyTagged:
      // TODO(496266449): Enforce kTaggedSigned / kTaggedPointer once consumer
      // inputs are annotated.
      case ValueRepresentation::kTaggedSigned:
      case ValueRepresentation::kTaggedPointer:
        return GetTaggedValue(input, hint);
      case ValueRepresentation::kInt32:
        return GetInt32(input);
      case ValueRepresentation::kFloat64:
        return GetFloat64(input);
      case ValueRepresentation::kHoleyFloat64:
        return GetHoleyFloat64(input);
      case ValueRepresentation::kUint32:
      case ValueRepresentation::kIntPtr:
      case ValueRepresentation::kRawPtr:
      case ValueRepresentation::kNone:
        // These conversion should be explicitly done beforehand.
        UNREACHABLE();
    }
    UNREACHABLE();
  } else {
    // If the input's value representation is not equal to the expected one,
    // it must be because of HoleyFloats.
    DCHECK(expected == ValueRepresentation::kHoleyFloat64 &&
           repr == ValueRepresentation::kFloat64);
    return input;
  }
}

template <typename BaseT>
template <typename NodeT, typename InputsT>
ReduceResult MaglevReducer<BaseT>::ConvertNodeInputs(
    InputsT raw_inputs, std::array<ValueNode*, NodeT::kInputCount>& inputs) {
  // Nodes with zero input count don't have kInputRepresentations defined.
  if constexpr (NodeT::kInputCount > 0) {
    constexpr UseReprHintRecording hint = ShouldRecordUseReprHint<NodeT>();
    int i = 0;
    for (ValueNode* raw_input : raw_inputs) {
      DCHECK_NOT_NULL(raw_input);
      GET_VALUE_OR_ABORT(
          inputs[i],
          ConvertInputTo<hint>(raw_input, NodeT::kInputRepresentations[i]));
      i++;
    }
  }
  return ReduceResult::Done();
}

template <typename BaseT>
template <typename NodeT, typename InputsT>
ReduceResult MaglevReducer<BaseT>::SetNodeInputs(NodeT* node, InputsT inputs) {
  // Nodes with zero input count don't have kInputRepresentations defined.
  if constexpr (NodeT::kInputCount > 0) {
    constexpr UseReprHintRecording hint = ShouldRecordUseReprHint<NodeT>();
    int i = 0;
    for (ValueNode* input : inputs) {
      DCHECK_NOT_NULL(input);
      ValueNode* converted;
      GET_VALUE_OR_ABORT(
          converted,
          ConvertInputTo<hint>(input, NodeT::kInputRepresentations[i]));
      node->set_input(i, converted);
      i++;
    }
  }
  return ReduceResult::Done();
}

template <typename BaseT>
template <typename NodeT, typename InputsT>
void MaglevReducer<BaseT>::SetNodeInputsNoConversion(NodeT* node,
                                                     InputsT inputs) {
  // Nodes with zero input count don't have kInputRepresentations defined.
  if constexpr (NodeT::kInputCount > 0) {
    int i = 0;
    for (ValueNode* input : inputs) {
      DCHECK_NOT_NULL(input);
      CHECK(ValueRepresentationIs(input->properties().value_representation(),
                                  NodeT::kInputRepresentations[i]));
      node->set_input(i, input);
      i++;
    }
  }
}

template <typename BaseT>
template <typename NodeT>
NodeT* MaglevReducer<BaseT>::AttachExtraInfoAndAddToGraph(NodeT* node) {
  AttachDeoptCheckpoint(node);
  AttachEagerDeoptInfo(node);
  AttachLazyDeoptInfo(node);
  MarkPossibleSideEffect(node);
  AttachExceptionHandlerInfo(node);
  AddInitializedNodeToGraph(node);
  // MarkPossibleSideEffects coming from the base class.
  if constexpr (ReducerBaseWithEffectTracking<NodeT, BaseT>) {
    base_->template MarkPossibleSideEffect<NodeT>(node);
  }
  MarkForInt32Truncation(node);
  return node;
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::AttachDeoptCheckpoint(NodeT* node) {
  if constexpr (NodeT::kProperties.is_deopt_checkpoint()) {
    static_assert(ReducerBaseWithEagerDeopt<BaseT>);
    DeoptFrame* top_frame = base_->GetDeoptFrameForEagerDeopt();
    node->SetEagerDeoptInfo(zone(), top_frame);
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::AttachEagerDeoptInfo(NodeT* node) {
  if constexpr (NodeT::kProperties.can_eager_deopt()) {
    static_assert(ReducerBaseWithEagerDeopt<BaseT>);
    DeoptFrame* top_frame = base_->GetDeoptFrameForEagerDeopt();
    node->SetEagerDeoptInfo(zone(), top_frame, current_speculation_feedback_);
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::AttachLazyDeoptInfo(NodeT* node) {
  if constexpr (NodeT::kProperties.can_lazy_deopt()) {
    static_assert(ReducerBaseWithLazyDeopt<BaseT>);
    auto [top_frame, result_location, result_size] =
        base_->GetDeoptFrameForLazyDeopt(NodeT::kProperties.can_throw());
    new (node->lazy_deopt_info())
        LazyDeoptInfo(zone(), top_frame, result_location, result_size,
                      current_speculation_feedback_);
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::AttachExceptionHandlerInfo(NodeT* node) {
  if constexpr (NodeT::kProperties.can_throw()) {
    static_assert(ReducerBaseWithLazyDeopt<BaseT>);
    base_->AttachExceptionHandlerInfo(node);
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::MarkPossibleSideEffect(NodeT* node) {
  if constexpr (CanTriggerTruncationPass(Node::opcode_of<NodeT>)) {
    graph()->set_may_have_truncation();
  }

  // Don't do anything for nodes without side effects.
  if constexpr (!NodeT::kProperties.can_write()) return;

  if constexpr (ReducerBaseWithKNA<BaseT>) {
    known_node_aspects().MarkPossibleSideEffect(node, broker(),
                                                is_tracing_enabled());
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::MarkForInt32Truncation(NodeT* node) {
  if (!v8_flags.maglev_truncation) return;
  if constexpr (NodeT::kProperties.value_representation() ==
                ValueRepresentation::kFloat64) {
    UpdateRange(node);
  }
  if constexpr (IsTruncatableInt32WithOverflow(Node::opcode_of<NodeT>) ||
                Node::opcode_of<NodeT> == Opcode::kChangeInt32ToFloat64) {
    node->set_can_truncate_to_int32(true);
  }
}

template <typename BaseT>
template <typename NodeT>
void MaglevReducer<BaseT>::UpdateRange(NodeT* node) {
  static_assert(NodeT::kProperties.value_representation() ==
                ValueRepresentation::kFloat64);
  if constexpr (HasRangeField(Node::opcode_of<NodeT>)) {
    Range r1 = node->input_node(0)->GetStaticRange();
    Range r2 = node->input_node(1)->GetStaticRange();
    DCHECK(!r1.is_empty());
    DCHECK(!r2.is_empty());
    if (r1.is_all() || r2.is_all()) return;
    Range result = Range::All();
    switch (Node::opcode_of<NodeT>) {
      case Opcode::kFloat64SpeculateSafeAdd:
      case Opcode::kFloat64Add:
        result = Range::Add(r1, r2);
        break;
      case Opcode::kFloat64Subtract:
        result = Range::Sub(r1, r2);
        break;
      case Opcode::kFloat64Multiply:
        result = Range::Mul(r1, r2);
        break;
      case Opcode::kFloat64Divide:
        break;
      default:
        UNREACHABLE();
    }
    // TODO(victorgomes): Calculating the range of a LoopPhi might need a
    // fixpoint.
    static_assert(!std::is_same_v<NodeT, Phi>);
    node->set_range(result);
    if (node->range().IsSafeInt()) {
      // The node can be considered for truncation in the truncation pass.
      node->set_can_truncate_to_int32(true);
    }
  }
}

template <typename BaseT>
std::optional<ValueNode*> MaglevReducer<BaseT>::TryGetConstantAlternative(
    ValueNode* node) {
  // Constants already carry their value and must not return themselves as an
  // alternative (callers recurse on the returned constant).
  if (IsConstantNode(node->Unwrap()->opcode())) return {};
  const NodeInfo* info = known_node_aspects().TryGetInfoFor(node);
  if (info) {
    if (auto c = info->alternative().checked_value()) {
      while (c->opcode() == Opcode::kCheckedInternalizedString) {
        c = c->input(0).node();
      }
      if (IsConstantNode(c->opcode())) {
        return c;
      }
    }
  }
  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::RecordTypeAndStableMap(
    ValueNode* value, NodeType type,
    compiler::OptionalMapRef stable_field_map) {
  DCHECK(!value->Is<VirtualObject>());
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 stable_field_map.value().IsJSReceiverMap());
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 stable_field_map.value().is_stable());
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 type == StaticTypeForMap(stable_field_map.value(), broker()));
  if (stable_field_map.has_value()) {
    compiler::ZoneRefSet<Map> maps(stable_field_map.value());
    KnownMapsMerger<compiler::ZoneRefSet<Map>> merger(broker(), zone(), maps);
    merger.IntersectWithKnownNodeAspects(value, known_node_aspects());
    if (merger.intersect_set().is_empty() ||
        !merger.UpdateKnownNodeAspects(value, known_node_aspects())) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    if (is_turbolev() && !merger.known_maps_are_subset_of_requested_maps()) {
      RETURN_IF_ABORT(AddNewNode<AssumeMap>({value}, maps));
    }
    broker()->dependencies()->DependOnStableMap(stable_field_map.value());
  } else if (type != NodeType::kUnknown) {
    RETURN_IF_ABORT(RecordType(value, type));
  }
  return ReduceResult::Done();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadTaggedField(
    ValueNode* object, uint32_t offset, NodeType type,
    PropertyConstness constness, PropertyKey key, IsArrayLength is_array_length,
    compiler::OptionalMapRef stable_field_map) {
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 stable_field_map.value().IsJSReceiverMap());
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 stable_field_map.value().is_stable());
  DCHECK_IMPLIES(stable_field_map.has_value(),
                 type == StaticTypeForMap(stable_field_map.value(), broker()));
  if constexpr (ReducerBaseWithAllocationTracking<BaseT>) {
    if (std::optional<ValueNode*> val =
            base_->TryBuildLoadTaggedFieldFromAllocation(object, offset)) {
      DCHECK(!(*val)->is_conversion());
      // Keep the field's known type and map before folding the load away. If an
      // unstable allocation map was cleared, an unreachable check for a
      // different map can read a kConstAfterInit header slot at the same
      // offset, so `*val` may not match `type` or `stable_field_map`.
      RETURN_IF_ABORT(RecordTypeAndStableMap(*val, type, stable_field_map));
      return *val;
    }
  }
  ValueNode* load;
  GET_VALUE_OR_ABORT(
      load, AddNewNode<LoadTaggedField>({object}, offset, type, constness, key,
                                        is_array_length, stable_field_map));
  if (stable_field_map.has_value()) {
    if (!GetOrCreateInfoFor(load)->SetPossibleMaps(
            PossibleMaps{stable_field_map.value()}, false, type, broker(),
            known_node_aspects())) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    broker()->dependencies()->DependOnStableMap(stable_field_map.value());
  }
  return load;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadFixedDoubleArrayElement(
    ValueNode* elements, ValueNode* index) {
  // We won't try to reason about the type of the elements array and thus also
  // cannot end up with an empty type for it.
  DCHECK(!IsEmptyNodeType(GetType(elements)));
  RETURN_IF_ABORT(AbortIfInvalidFixedArrayIndex<FixedDoubleArray>(index));
  return AddNewNode<LoadFixedDoubleArrayElement>({elements, index});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildStoreTaggedField(
    ValueNode* object, ValueNode* value, int offset, StoreTaggedMode store_mode,
    PropertyKey property_key, MaybeAssignedFlag maybe_assigned) {
  DCHECK_IMPLIES(!IsInitializing(store_mode), !value->is_conversion());

  // Unfortunately we need to check for empty types this late. If you think we
  // can detect them earlier, have a look at
  // test/mjsunit/maglev/regress-538884561-2.js.
  ABORT_IF_EMPTY_TYPE(value);

  if (CanElideWriteBarrier(object, value)) {
    return AddNewNode<StoreTaggedFieldNoWriteBarrier>(
        {object, value}, offset, store_mode, property_key, maybe_assigned);
  } else {
    bool value_can_be_smi =
        GetCheckType(GetType(value)) == CheckType::kCheckHeapObject;
    return AddNewNode<StoreTaggedFieldWithWriteBarrier>(
        {object, value}, offset, store_mode, value_can_be_smi, property_key,
        maybe_assigned);
  }
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildStoreTaggedFieldNoWriteBarrier(
    ValueNode* object, ValueNode* value, int offset, StoreTaggedMode store_mode,
    PropertyKey property_key) {
  DCHECK_IMPLIES(!IsInitializing(store_mode), !value->is_conversion());

  // Unfortunately we need to check for empty types this late. If you think we
  // can detect them earlier, have a look at
  // test/mjsunit/maglev/regress-538884561-2.js.
  ABORT_IF_EMPTY_TYPE(value);

  DCHECK(CanElideWriteBarrier(object, value));
  return AddNewNode<StoreTaggedFieldNoWriteBarrier>({object, value}, offset,
                                                    store_mode, property_key);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildStoreTrustedPointerField(
    ValueNode* object, ValueNode* value, int offset, TrustedPointerTag tag,
    StoreTaggedMode store_mode) {
#ifdef V8_ENABLE_SANDBOX
  return AddNewNode<StoreTrustedPointerFieldWithWriteBarrier>(
      {object, value}, offset, tag, store_mode);
#else
  return BuildStoreTaggedField(object, value, offset, store_mode);
#endif  // V8_ENABLE_SANDBOX
}

template <typename BaseT>
bool MaglevReducer<BaseT>::CanElideWriteBarrier(ValueNode* object,
                                                ValueNode* value) {
  DCHECK(!IsEmptyNodeType(GetType(value)));
  if (value->Is<RootConstant>() || value->Is<ConsStringMap>()) return true;
  CheckTypeResult smi_check = CheckType(value, NodeType::kSmi);
  if (smi_check == CheckTypeResult::kTrue) return true;

  // If tagged and not Smi, we cannot elide write barrier.
  if (value->is_tagged()) return false;

  // If its alternative conversion node is Smi, {value} will be converted to
  // a Smi when tagged.
  if (ValueNode* tagged_alt = known_node_aspects().TryGetAlternativeFor(
          value, UseRepresentation::kTagged)) {
    DCHECK(tagged_alt->is_conversion());
    return CheckType(tagged_alt, NodeType::kSmi) == CheckTypeResult::kTrue;
  }
  return false;
}

template <typename BaseT>
MaybeAssignedFlag MaglevReducer<BaseT>::GetContextMaybeAssigned(
    compiler::ScopeInfoRef scope_info, int index, VariableMode* mode) {
  CHECK_LT(index, scope_info.ContextLength());
  if (index < Context::MIN_CONTEXT_SLOTS) {
    *mode = VariableMode::kConst;
    return kNotAssigned;
  }
  if (scope_info.scope_type() == REPL_MODE_SCOPE) {
    *mode = VariableMode::kVar;
    return kMaybeAssigned;
  }
  int header_length = scope_info.ContextHeaderLength();
  if (index < header_length) {
    DCHECK_EQ(index, Context::EXTENSION_INDEX);
    if (scope_info.SloppyEvalCanExtendVars()) {
      *mode = VariableMode::kVar;
      return kMaybeAssigned;
    }
    *mode = VariableMode::kConst;
    return kNotAssigned;
  }
  if (index == scope_info.FunctionContextSlotIndex()) {
    *mode = VariableMode::kConst;
    return kNotAssigned;
  }
  // Context allocated receivers in derived constructors could be initialized
  // through super() calls in arrow functions or eval. This implies that it's
  // not always possible to know where the `this` binding is finally
  // initialized. Track such bindings as kMaybeAssigned.
  if (index == scope_info.ReceiverContextSlotIndex() &&
      IsDerivedConstructor(scope_info.function_kind())) {
    *mode = VariableMode::kConst;
    return kMaybeAssigned;
  }
  int var_index = index - header_length;
  *mode = scope_info.ContextLocalMode(var_index);
  // The debugger may have mutated a kNotAssigned context slot at runtime.
  if (broker()->is_context_slot_not_assigned_unreliable()) {
    return kMaybeAssigned;
  }
  return scope_info.ContextLocalMaybeAssignedFlag(var_index);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryGetParentContext(ValueNode* node) {
  if (CreateFunctionContext* n = node->TryCast<CreateFunctionContext>()) {
    return n->ContextInput().node()->UnwrapAliases();
  }

  if (Allocation* alloc = node->TryCast<Allocation>()) {
    if (alloc->object()->object_layout() != &ContextShape::kObjectLayout) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    return alloc->object()
        ->get(Context::OffsetOfElementAt(Context::PREVIOUS_INDEX))
        ->UnwrapAliases();
  }

  if (CallRuntime* n = node->TryCast<CallRuntime>()) {
    switch (n->function_id()) {
      case Runtime::kPushBlockContext:
      case Runtime::kPushCatchContext:
      case Runtime::kNewFunctionContext:
        return n->ContextInput().node()->UnwrapAliases();
      default:
        break;
    }
  }

  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryGetConstantContextValue(
    ValueNode* context, int offset, MaybeAssignedFlag assigned,
    VariableMode mode) {
  if (offset == Context::OffsetOfElementAt(Context::PREVIOUS_INDEX)) {
    RETURN_IF_DONE(TryGetParentContext(context));
  }

  auto context_ref = TryGetConstant<Context>(context);
  if (!context_ref) return {};

  int index = (offset - Context::OffsetOfElementAt(0)) / kTaggedSize;
  DCHECK_EQ(Context::OffsetOfElementAt(index), offset);
  compiler::OptionalObjectRef maybe_slot_value =
      context_ref->get(broker(), index);
  if (!maybe_slot_value.has_value()) return {};

  compiler::ObjectRef slot_value = maybe_slot_value.value();
  // The only reachable load from a NativeContext is the JSFunction callee of
  // CallJSRuntime. Other slots (e.g. non-JSAny read-only roots) are only seen
  // via a mismatched constant context in dead code.
  if (context_ref->IsNativeContext() && !slot_value.IsJSFunction()) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (assigned == kMaybeAssigned) {
    if (!slot_value.IsContextCell() || slot_value.IsUndefinedContextCell()) {
      return {};
    }
    compiler::ContextCellRef slot_ref = slot_value.AsContextCell();
    if (slot_ref.state() != ContextCell::kConst) return {};
    maybe_slot_value = slot_ref.tagged_value(broker());
    if (!maybe_slot_value.has_value()) return {};
    broker()->dependencies()->DependOnContextCell(slot_ref,
                                                  ContextCell::kConst);
    slot_value = maybe_slot_value.value();
  } else if (slot_value.IsHeapObject()) {
    // Even though the context slot is immutable, the context might have escaped
    // before the function to which it belongs has initialized the slot. We
    // must be conservative and check if the value in the slot is currently the
    // hole or undefined. Only if it is neither of these, can we be sure that it
    // won't change anymore.
    //
    // See also: JSContextSpecialization::ReduceJSLoadContextNoCell.
    if (slot_value.IsTdzHole()) return {};
    if (mode == VariableMode::kVar && slot_value.IsUndefined()) return {};
    if (IsPrivateMethodOrAccessorVariableMode(mode) &&
        slot_value.IsUndefined()) {
      return {};
    }
    if (slot_value.IsContextCell()) {
      // An immutable context slot cannot hold a ContextCell on a reachable
      // path, so this load must be in dead code (e.g. a mismatched constant
      // context propagated after escape analysis).
      return BuildAbort(AbortReason::kUnreachable);
    }
  }

  return GetConstant(slot_value);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildStoreMap(ValueNode* object,
                                                 compiler::MapRef map,
                                                 StoreMap::Kind kind) {
  RETURN_IF_ABORT(AddNewNode<StoreMap>({object}, map, kind));
  NodeType object_type = StaticTypeForMap(map, broker());
  NodeInfo* node_info = GetOrCreateInfoFor(object);
  if (map.is_stable()) {
    if (!node_info->SetPossibleMaps(PossibleMaps{map}, false, object_type,
                                    broker(), known_node_aspects())) {
      return EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
    }
    broker()->dependencies()->DependOnStableMap(map);
  } else {
    if (!node_info->SetPossibleMaps(PossibleMaps{map}, true, object_type,
                                    broker(), known_node_aspects())) {
      return EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
    }
    known_node_aspects().MarkSideEffectsRequireInvalidation();
  }
  return ReduceResult::Done();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::ConvertForField(ValueNode* value,
                                                   const vobj::Field& desc) {
  switch (desc.type) {
    case vobj::FieldType::kTagged:
      // Canonicalizes Smis and deopts on empty types.
      return GetTaggedValue(value);
    case vobj::FieldType::kTrustedPointer:
      DCHECK(value->Is<TrustedConstant>());
      return value;
    case vobj::FieldType::kInt32:
      DCHECK_EQ(value->properties().value_representation(),
                ValueRepresentation::kInt32);
      return value;
    case vobj::FieldType::kUint32:
      DCHECK_EQ(value->properties().value_representation(),
                ValueRepresentation::kUint32);
      return value;

    case vobj::FieldType::kHoleyFloat64:
      // Only HoleyFloat64Constant may carry hole/undefined NaNs. A dynamic
      // HoleyFloat64 hole means `undefined`, and UnsafeStoreHoleyFloat64 does
      // not convert hole NaNs to undefined NaNs; it stores raw bits and would
      // turn it into an array hole.
      DCHECK_IMPLIES(value->is_holey_float64(),
                     value->Is<HoleyFloat64Constant>());
      return GetHoleyFloat64(value);
    case vobj::FieldType::kFloat64:
      // Deopts on holes and non-numbers.
      return GetFloat64(value);
    case vobj::FieldType::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInitializeStore_Tagged(
    vobj::Field desc, Allocation* object, ValueNode* value,
    StoreTaggedMode store_mode, MaybeAssignedFlag maybe_assigned) {
  DCHECK_EQ(desc.type, vobj::FieldType::kTagged);

  // Intercept stores of constant map objects here.
  if (desc.offset == offsetof(HeapObject, map_)) {
    if (auto map = TryGetConstant<Map>(value)) {
      return BuildStoreMap(object, map.value(),
                           StoreMap::Kind::kInlinedAllocation);
    }
  }

  DCHECK(value->is_tagged());
  Allocation* inlined_value = value->UnwrapAliases()->TryCast<Allocation>();
  const bool value_was_escaped =
      inlined_value != nullptr && inlined_value->escaped_during_build();
  RETURN_IF_ABORT(BuildStoreTaggedField(object, value, desc.offset, store_mode,
                                        PropertyKey::None(), maybe_assigned));
  if (inlined_value != nullptr) {
    // Add to the elided set.
    auto& elided_map = graph()->allocations_elide_map();
    auto elided_deps = elided_map.try_emplace(inlined_value, zone()).first;
    elided_deps->second.push_back(object);
    if (!value_was_escaped) {
      inlined_value->clear_escaped_during_build();
    }
  }

  return ReduceResult::Done();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInitializeStore_TrustedPointer(
    vobj::Field desc, Allocation* object, ValueNode* value) {
  DCHECK_EQ(desc.type, vobj::FieldType::kTrustedPointer);
  DCHECK(value->Is<TrustedConstant>());
  DCHECK(value->is_tagged());

  return BuildStoreTrustedPointerField(object, value, desc.offset,
                                       value->Cast<TrustedConstant>()->tag(),
                                       StoreTaggedMode::kInitializing);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInitializeStore(
    vobj::Field desc, Allocation* object, ValueNode* value,
    StoreTaggedMode store_mode, MaybeAssignedFlag maybe_assigned) {
  DCHECK_EQ(value->Is<TrustedConstant>(),
            desc.type == vobj::FieldType::kTrustedPointer);
  DCHECK(!object->escaped_during_build());
  DCHECK_NE(value->UnwrapAliases(), object);

  switch (desc.type) {
    case vobj::FieldType::kTagged:
      return BuildInitializeStore_Tagged(desc, object, value, store_mode,
                                         maybe_assigned);
    case vobj::FieldType::kTrustedPointer:
      return BuildInitializeStore_TrustedPointer(desc, object, value);
    case vobj::FieldType::kInt32:
      return AddNewNodeNoInputConversion<StoreInt32>({object, value},
                                                     desc.offset);
    case vobj::FieldType::kUint32:
      return AddNewNodeNoInputConversion<StoreUint32>({object, value},
                                                      desc.offset);
    case vobj::FieldType::kFloat64: {
      StoreFloat64Mode mode;
      if (object->object()->object_layout() ==
          &VirtualFixedDoubleArrayShape::kObjectLayout) {
        mode = StoreFloat64Mode::kInitializingSilenced;
      } else {
        DCHECK_EQ(object->object()->object_layout(),
                  &VirtualHeapNumberShape::kObjectLayout);
        mode = StoreFloat64Mode::kInitializing;
      }
      return AddNewNodeNoInputConversion<StoreFloat64>({object, value},
                                                       desc.offset, mode);
    }
    case vobj::FieldType::kHoleyFloat64:
      DCHECK_EQ(object->object()->object_layout(),
                &VirtualHoleyFixedDoubleArrayShape::kObjectLayout);
      return AddNewNodeNoInputConversion<UnsafeStoreHoleyFloat64>(
          {object, value}, desc.offset);
    case vobj::FieldType::kNone:
      UNREACHABLE();
  }
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInlinedAllocation(
    VirtualObject* vobject, AllocationType allocation_type) {
  DCHECK_LE(vobject->size(), kMaxRegularHeapObjectSize);
  SmallZoneVector<std::pair<ValueNode*, vobj::Field>, 8> values(zone());
  bool result =
      vobject->ForEachSlot([&](ValueNode* node, vobj::Field desc) -> bool {
        CHECK_NE(node, VirtualObject::kUninitializedSlotValue);
        if (node->Is<VirtualObject>()) {
          VirtualObject* nested = node->Cast<VirtualObject>();
          ReduceResult result = BuildInlinedAllocation(nested, allocation_type);
          if (result.IsDoneWithAbort()) {
            return false;
          }
          GET_VALUE(node, result);
          // Update the vobject's slot value.
          vobject->set(desc.offset, node);
        }
        ReduceResult result = ConvertForField(node, desc);
        if (result.IsDoneWithAbort()) {
          return false;
        }
        GET_VALUE(node, result);
        values.push_back({node, desc});
        return true;
      });
  if (!result) {
    return ReduceResult::DoneWithAbort();
  }
  Allocation* allocation =
      AddNewNodeNoInputConversion<Allocation>({}, vobject, allocation_type);
  if (!v8_flags.maglev_escape_analysis) {
    allocation->ForceEscaping();
  }
  graph()->set_has_allocations();
  vobject->set_allocation(allocation);
  StoreTaggedMode store_mode = StoreTaggedMode::kInitializing;
  compiler::OptionalScopeInfoRef scope_info;
  if (vobject->has_static_map() && vobject->map()->IsContextMap()) {
    store_mode = StoreTaggedMode::kInitializingToContext;
    if (auto maybe_constant =
            vobject->get(Context::OffsetOfElementAt(Context::SCOPE_INFO_INDEX))
                ->TryGetConstant(broker())) {
      scope_info = maybe_constant->AsScopeInfo();
    }
  }

  for (uint32_t i = 0; i < values.size(); i++) {
    const auto [value, desc] = values[i];
    MaybeAssignedFlag maybe_assigned = kMaybeAssigned;
    if (store_mode == StoreTaggedMode::kInitializingToContext && scope_info &&
        desc.offset >= Context::OffsetOfElementAt(0)) {
      int index = (desc.offset - Context::OffsetOfElementAt(0)) / kTaggedSize;
      VariableMode mode;
      maybe_assigned =
          GetContextMaybeAssigned(scope_info.value(), index, &mode);
    }
    RETURN_IF_ABORT(BuildInitializeStore(desc, allocation, value, store_mode,
                                         maybe_assigned));
    allocation->clear_escaped_during_build();
  }
  if constexpr (ReducerBaseWithLoopEffectTracking<BaseT>) {
    if (base_->loop_effects()) {
      base_->loop_effects()->allocations.insert(allocation);
    }
  }

  return allocation;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildAndAllocateJSArrayIterator(
    ValueNode* array, IterationKind iteration_kind) {
  compiler::MapRef map =
      broker()->target_native_context().initial_array_iterator_map(broker());
  VirtualObject* iterator = CreateJSArrayIterator(map, array, iteration_kind);
  return BuildInlinedAllocation(iterator);
}

inline bool CanInlineArrayIteratingBuiltin(compiler::JSHeapBroker* broker,
                                           const PossibleMaps& maps,
                                           ElementsKind* kind_return) {
  DCHECK_NE(0, maps.size());
  *kind_return = maps.at(0).elements_kind();
  for (compiler::MapRef map : maps) {
    if (!map.supports_fast_array_iteration(broker) ||
        !UnionElementsKindUptoSize(kind_return, map.elements_kind())) {
      return false;
    }
  }
  return true;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadJSArrayLength(
    ValueNode* js_array, NodeType length_type) {
  // TODO(leszeks): JSArray.length is known to be non-constant, don't bother
  // searching the constant values.
  MaybeReduceResult known_length =
      TryReuseKnownPropertyLoad(js_array, broker()->length_string());
  if (known_length.IsDone()) {
    DCHECK(known_length.IsDoneWithValue());
    return known_length.value();
  }

  ValueNode* length;
  GET_VALUE_OR_ABORT(
      length,
      BuildLoadTaggedField(js_array, offsetof(JSArray, length_), length_type,
                           PropertyConstness::kMutable,
                           broker()->length_string(), IsArrayLength::kYes));
  RecordKnownProperty(js_array, broker()->length_string(), length,
                      PropertyConstness::kMutable, compiler::AccessMode::kLoad);
  return length;
}

template <typename BaseT>
template <typename ReducerCb>
MaybeReduceResult MaglevReducer<BaseT>::TryWithFastArrayElements(
    const char* builtin_name, CallArguments& args, ReducerCb Reducer) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = args.receiver();
  if (!receiver) return {};

  MapInference<MaglevReducer<BaseT>> inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    MAGLEV_FAIL("to reduce " << builtin_name << " - receiver map is unknown");
  }

  ElementsKind elements_kind;
  // TODO(42204525): Support polymorphism. I.e., DOUBLE_ELEMENTS and ELEMENTS
  // together.
  if (!CanInlineArrayIteratingBuiltin(broker(), *possible_maps,
                                      &elements_kind)) {
    MAGLEV_FAIL("to reduce " << builtin_name
                             << " - doesn't support fast array iteration or "
                                "incompatible maps");
  }

  if (IsHoleyElementsKind(elements_kind) &&
      !broker()->dependencies()->DependOnNoElementsProtector()) {
    MAGLEV_FAIL("to reduce " << builtin_name
                             << " - invalidated no elements protector");
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadJSArrayLength(receiver));

  ValueNode* elements;
  GET_VALUE_OR_ABORT(elements, BuildLoadElements(receiver, elements_kind));

  ReduceResult res = Reducer(elements_kind, elements, length);
  return res;
}

template <typename BaseT>
template <typename ReducerCb>
MaybeReduceResult MaglevReducer<BaseT>::TryWithArrayIterationArgs(
    const char* builtin_name, CallArguments& args, ReducerCb Reducer) {
  return TryWithFastArrayElements(
      builtin_name, args,
      [&](ElementsKind elements_kind, ValueNode* elements, ValueNode* length) {
        ValueNode* search_element =
            args.count() > 0 ? args[0]
                             : GetRootConstant(RootIndex::kUndefinedValue);

        ValueNode* from_index = GetValueOrZeroIfUndefined(args[1]);
        if (!from_index->Is<Int32Constant>() ||
            from_index->Cast<Int32Constant>()->value() != 0) {
          GET_VALUE_OR_ABORT(from_index, GetInt32(from_index));
          GET_VALUE_OR_ABORT(
              from_index,
              Select(
                  [&](BranchBuilder& builder) {
                    return BuildBranchIfInt32Compare(
                        builder, Operation::kLessThan, from_index,
                        GetInt32Constant(0));
                  },
                  [&]() -> ReduceResult {
                    ValueNode* adjusted;
                    GET_VALUE_OR_ABORT(
                        adjusted, AddNewNode<Int32Add>({length, from_index}));
                    return BuildInt32Max(adjusted, GetInt32Constant(0));
                  },
                  [&]() -> ReduceResult { return from_index; }));
        }

        GET_VALUE_OR_ABORT(from_index, GetSmiValue(from_index));

        return Reducer(elements_kind, elements, search_element, length,
                       from_index);
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayIncludes(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryWithArrayIterationArgs(
      "Array.prototype.includes", args,
      [&](ElementsKind elements_kind, ValueNode* elements,
          ValueNode* search_element, ValueNode* length, ValueNode* from_index) {
        ValueNode* context = GetConstant(broker()->target_native_context());
        switch (elements_kind) {
          case PACKED_SMI_ELEMENTS:
          case HOLEY_SMI_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<Builtin::kArrayIncludesSmi>(
                context, {elements, search_element, length, from_index});
          case PACKED_ELEMENTS:
          case HOLEY_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIncludesSmiOrObject>(
                context, {elements, search_element, length, from_index});
          case PACKED_DOUBLE_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIncludesPackedDoubles>(
                context, {elements, search_element, length, from_index});
          case HOLEY_DOUBLE_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIncludesHoleyDoubles>(
                context, {elements, search_element, length, from_index});
          default:
            UNREACHABLE();
        }
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayIndexOf(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryWithArrayIterationArgs(
      "Array.prototype.indexOf", args,
      [&](ElementsKind elements_kind, ValueNode* elements,
          ValueNode* search_element, ValueNode* length, ValueNode* from_index) {
        ValueNode* context = GetConstant(broker()->target_native_context());
        switch (elements_kind) {
          case PACKED_SMI_ELEMENTS:
          case HOLEY_SMI_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<Builtin::kArrayIndexOfSmi>(
                context, {elements, search_element, length, from_index});
          case PACKED_ELEMENTS:
          case HOLEY_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIndexOfSmiOrObject>(
                context, {elements, search_element, length, from_index});
          case PACKED_DOUBLE_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIndexOfPackedDoubles>(
                context, {elements, search_element, length, from_index});
          case HOLEY_DOUBLE_ELEMENTS:
            return BuildCallBuiltinWithTaggedInputs<
                Builtin::kArrayIndexOfHoleyDoubles>(
                context, {elements, search_element, length, from_index});
          default:
            UNREACHABLE();
        }
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldObjectIsArray(ValueNode* node) {
  NodeType node_type;
  RETURN_IF_CHECK_TYPE(CheckType(node, NodeType::kJSArray, &node_type),
                       GetBooleanConstant(true));

  // A proxy can wrap an array, and even a callable proxy can be revoked.
  constexpr NodeType kNeitherArrayNorProxy =
      UnionType(RemoveType(NodeType::kUnknown, NodeType::kJSReceiver),
                NodeType::kJSFunction, NodeType::kStringWrapper,
                NodeType::kJSDataView, NodeType::kJSGeneratorObject);
  if (NodeTypeIs(node_type, kNeitherArrayNorProxy)) {
    return GetBooleanConstant(false);
  }

  if (compiler::OptionalHeapObjectRef constant =
          TryGetConstant<HeapObject>(node)) {
    if (constant->IsJSProxy()) return {};
    return GetBooleanConstant(constant->IsJSArray());
  }

  // Map transitions preserve whether an object is an array or a proxy, so
  // even stale maps suffice without a new map check.
  if (auto possible_maps = known_node_aspects().TryGetPossibleMaps(node)) {
    bool has_array_map = false;
    bool has_proxy_map = false;
    bool has_other_map = false;
    for (compiler::MapRef map : *possible_maps) {
      InstanceType type = map.instance_type();
      if (InstanceTypeChecker::IsJSArray(type)) {
        has_array_map = true;
      } else if (InstanceTypeChecker::IsJSProxy(type)) {
        has_proxy_map = true;
      } else {
        has_other_map = true;
      }
    }
    if ((has_array_map ^ has_other_map) && !has_proxy_map) {
      if (has_array_map) {
        if (NodeInfo* node_info =
                known_node_aspects().TryGetMutableInfoFor(node)) {
          node_info->IntersectType(NodeType::kJSArray);
        }
      }
      return GetBooleanConstant(has_array_map);
    }
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayIsArray(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) return GetBooleanConstant(false);

  ValueNode* node = args[0];
  RETURN_IF_DONE(TryFoldObjectIsArray(node));
  if (is_turbolev()) {
    return AddNewNode<ObjectIsArray>({node});
  }
  // TODO(dmercadier): consider supporting ObjectIsArray in Maglev.
  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadElements(
    ValueNode* object, std::optional<ElementsKind> kind) {
  ValueNode* known_elements = known_node_aspects().TryFindLoadedProperty(
      object, PropertyKey::Elements());
  if (known_elements) {
    TRACE("  * Reusing non-constant [Elements] "
          << PrintNodeLabel(known_elements) << ": "
          << PrintNode(known_elements));
    return known_elements;
  }

  ValueNode* elements;
  GET_VALUE_OR_ABORT(elements,
                     BuildLoadTaggedField(object, offsetof(JSObject, elements_),
                                          NodeType::kAnyHeapObject,
                                          PropertyConstness::kMutable,
                                          PropertyKey::Elements()));
  RecordKnownProperty(object, PropertyKey::Elements(), elements,
                      PropertyConstness::kMutable, compiler::AccessMode::kLoad);
  if (is_turbolev() && kind.has_value()) {
    // We record a map hint for Turbolev so that LateEscapeAnalysis knows that
    // we just loaded an elements array, which means that it can't alias with
    // a property array.
    // TODO(dmercadier): also record from which object this elements array came
    // from, since 2 elements arrays for objects with different maps cannot
    // alias.
    RETURN_IF_ABORT(BuildAssumeMapForElements(elements, kind.value()));
  }
  return elements;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildAssumeMapForElements(
    ValueNode* elements, ElementsKind kind) {
  DCHECK(is_turbolev());
  const auto maps =
      IsDoubleElementsKind(kind)
          ? compiler::ZoneRefSet<Map>({broker()->fixed_array_map(),
                                       broker()->fixed_double_array_map()},
                                      zone())
          : compiler::ZoneRefSet<Map>(
                {broker()->fixed_array_map(), broker()->fixed_cow_array_map()},
                zone());
  return AddNewNode<AssumeMap>({elements}, maps);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayPrototypeAt(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryWithFastArrayElements(
      "Array.prototype.at", args,
      [&](ElementsKind elements_kind, ValueNode* elements, ValueNode* length) {
        ValueNode* index = GetValueOrZeroIfUndefined(args[0]);
        if (!index->Is<Int32Constant>() ||
            index->Cast<Int32Constant>()->value() != 0) {
          GET_VALUE_OR_ABORT(index, GetInt32(index));
          GET_VALUE_OR_ABORT(index,
                             SelectInt32(
                                 [&](auto& branch) -> BranchResult {
                                   return BuildBranchIfInt32Compare(
                                       branch, Operation::kLessThan, index,
                                       GetInt32Constant(0));
                                 },
                                 [&]() -> ReduceResult {
                                   return AddNewNode<Int32Add>({index, length});
                                 },
                                 [&]() -> ReduceResult { return index; }));
        }

        return Select(
            [&](auto& branch) -> BranchResult {
              return BuildBranchIfInt32Compare(branch,
                                               Operation::kGreaterThanOrEqual,
                                               index, GetInt32Constant(0));
            },
            [&]() {
              return Select(
                  [&](auto& branch) -> BranchResult {
                    return BuildBranchIfInt32Compare(
                        branch, Operation::kLessThan, index, length);
                  },
                  [&]() -> ReduceResult {
                    ValueNode* element;
                    if (elements_kind == HOLEY_DOUBLE_ELEMENTS) {
                      RETURN_IF_ABORT(
                          AbortIfInvalidFixedArrayIndex<FixedDoubleArray>(
                              index));
                      GET_VALUE_OR_ABORT(
                          element, AddNewNode<LoadHoleyFixedDoubleArrayElement>(
                                       {elements, index}));
                    } else if (elements_kind == PACKED_DOUBLE_ELEMENTS) {
                      GET_VALUE_OR_ABORT(
                          element,
                          BuildLoadFixedDoubleArrayElement(elements, index));
                    } else {
                      LoadType type = elements_kind == PACKED_SMI_ELEMENTS
                                          ? LoadType::kSmi
                                          : LoadType::kUnknown;
                      if (auto constant = TryGetInt32Constant(index)) {
                        std::optional<ValueNode*> maybe_element;
                        GET_OPTVALUE_OR_ABORT(
                            maybe_element,
                            TryBuildLoadFixedArrayElementConstantIndex(
                                elements, constant.value(), type));
                        if (maybe_element) {
                          element = *maybe_element;
                        } else {
                          GET_VALUE_OR_ABORT(element,
                                             AddNewNode<LoadFixedArrayElement>(
                                                 {elements, index}, type));
                        }
                      } else {
                        GET_VALUE_OR_ABORT(element,
                                           AddNewNode<LoadFixedArrayElement>(
                                               {elements, index}, type));
                      }
                    }
                    if (IsHoleyElementsKind(elements_kind)) {
                      GET_VALUE_OR_ABORT(
                          element,
                          AddNewNode<ConvertHoleToUndefined>({element}));
                    }

                    return element;
                  },
                  [&]() -> ReduceResult {
                    return GetRootConstant(RootIndex::kUndefinedValue);
                  });
            },
            [&]() -> ReduceResult {
              return GetRootConstant(RootIndex::kUndefinedValue);
            });
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayPrototypeEntries(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  CHECK_TYPE_OR_BAIL(CheckType(receiver, NodeType::kJSReceiver));
  return BuildAndAllocateJSArrayIterator(receiver, IterationKind::kEntries);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayPrototypeKeys(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  CHECK_TYPE_OR_BAIL(CheckType(receiver, NodeType::kJSReceiver));
  return BuildAndAllocateJSArrayIterator(receiver, IterationKind::kKeys);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceArrayPrototypeValues(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  CHECK_TYPE_OR_BAIL(CheckType(receiver, NodeType::kJSReceiver));
  return BuildAndAllocateJSArrayIterator(receiver, IterationKind::kValues);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetTaggedValue(
    ValueNode* value, UseReprHintRecording record_use_repr_hint) {
  if (V8_LIKELY(record_use_repr_hint == UseReprHintRecording::kRecord)) {
    value->MaybeRecordUseReprHint(UseRepresentation::kTagged);
  }

  // TODO(victorgomes): Change identity value representation to unknown. Or
  // modify OpProperties::value_representation to support Identity with multiple
  // representations.
  if (value->Is<Identity>()) {
    return GetTaggedValue(value->input(0).node(), record_use_repr_hint);
  }

  ValueRepresentation representation =
      value->properties().value_representation();
  if (IsTagged(representation)) return value;

  if (auto as_int32_constant = TryGetInt32Constant(value)) {
    if (Smi::IsValid(*as_int32_constant)) {
      return graph()->GetSmiConstant(*as_int32_constant);
    }
  }
  if (auto as_float64_constant =
          TryGetHoleyFloat64Constant(value, NodeType::kNumberOrUndefined)) {
    if (as_float64_constant->is_undefined_or_hole_nan()) {
      return graph()->GetRootConstant(RootIndex::kUndefinedValue);
    }
    if (as_float64_constant->is_nan()) {
      return graph()->GetRootConstant(RootIndex::kNanValue);
    }
    if (IsSmiDouble(as_float64_constant->get_scalar())) {
      return graph()->GetSmiConstant(
          FastD2I(as_float64_constant->get_scalar()));
    }
    if (as_float64_constant->get_scalar() == static_cast<double>(kMaxUInt32)) {
      return graph()->GetRootConstant(RootIndex::kMaxUInt32);
    }
    DCHECK(!IsSmiDouble(as_float64_constant->get_scalar()));
    return graph()->GetHeapNumberConstant(as_float64_constant->get_scalar());
  }

  NodeInfo* node_info =
      known_node_aspects().GetOrCreateInfoFor(broker(), value);
  auto& alternative = node_info->alternative();

  if (ValueNode* alt = alternative.tagged()) {
    return alt;
  }

  // Check for the empty type first, so that we don't emit unsafe conversion
  // nodes below. If the type is already empty, we are in unreachable code.
  if (IsEmptyNodeType(value)) {
    return BuildAbort(AbortReason::kUnreachable);
  }

  switch (representation) {
    case ValueRepresentation::kInt32: {
      if (NodeTypeIsSmi(node_info->type())) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagInt32>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<Int32ToNumber>({value}));
    }
    case ValueRepresentation::kUint32: {
      if (NodeTypeIsSmi(node_info->type())) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagUint32>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<Uint32ToNumber>({value}));
    }
    case ValueRepresentation::kFloat64: {
      if (node_info->is_smi()) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagFloat64>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<Float64ToTagged>({value}));
    }
    case ValueRepresentation::kHoleyFloat64: {
      if (node_info->is_smi()) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagHoleyFloat64>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<HoleyFloat64ToTagged>({value}));
    }

    case ValueRepresentation::kIntPtr:
      if (NodeTypeIsSmi(node_info->type())) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagIntPtr>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<IntPtrToNumber>({value}));

    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetInt32(ValueNode* value,
                                            bool can_be_heap_number) {
  value->MaybeRecordUseReprHint(UseRepresentation::kInt32);

  if (ValueNode* int32_value = TryGetInt32(value)) {
    return int32_value;
  }

  // We could emit unconditional eager deopts for other kinds of constant, but
  // it's not necessary, the appropriate checking conversion nodes will deopt.

  NodeInfo* node_info =
      known_node_aspects().GetOrCreateInfoFor(broker(), value);
  auto& alternative = node_info->alternative();

  switch (value->properties().value_representation()) {
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      if (can_be_heap_number) {
        bool is_smi;
        CHECK_TYPE_OR_ABORT(is_smi, CheckType(value, NodeType::kSmi));
        if (!is_smi) {
          return alternative.set_int32(
              AddNewNodeNoInputConversion<CheckedNumberToInt32>({value}));
        }
      }
      ValueNode* untagged;
      GET_VALUE_OR_ABORT(untagged, BuildSmiUntag(value));
      return alternative.set_int32(untagged);
    }
    case ValueRepresentation::kUint32: {
      // Uint32 values statically bounded to [0, INT32_MAX] convert to Int32
      // losslessly without a runtime range check.
      if (!IsEmptyNodeType(GetType(value)) &&
          (node_info->is_smi() ||
           Range(0, INT32_MAX).contains(value->GetStaticRange()))) {
        return alternative.set_int32(
            AddNewNodeNoInputConversion<UnsafeUint32ToInt32>({value}));
      }
      return alternative.set_int32(
          AddNewNodeNoInputConversion<CheckedUint32ToInt32>({value}));
    }
    case ValueRepresentation::kFloat64: {
      return alternative.set_int32(
          AddNewNodeNoInputConversion<CheckedFloat64ToInt32>({value}));
    }
    case ValueRepresentation::kHoleyFloat64: {
      return alternative.set_int32(
          AddNewNodeNoInputConversion<CheckedHoleyFloat64ToInt32>({value}));
    }

    case ValueRepresentation::kIntPtr:
      return alternative.set_int32(
          AddNewNodeNoInputConversion<CheckedIntPtrToInt32>({value}));

    case ValueRepresentation::kInt32:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
ValueNode* MaglevReducer<BaseT>::TryGetInt32(ValueNode* value) {
  if (value->is_int32()) return value;

  if (value->Is<ChangeInt32ToFloat64>() ||
      value->Is<ChangeInt32ToHoleyFloat64>()) {
    return value->input_node(0);
  }

  if (auto cst = TryGetInt32Constant(value)) {
    return graph()->GetInt32Constant(cst.value());
  }

  if (ValueNode* alt = known_node_aspects().TryGetAlternativeFor(
          value, UseRepresentation::kInt32)) {
    return alt;
  }

  return nullptr;
}

template <typename BaseT>
template <typename NodeT, typename... Args>
ReduceResult MaglevReducer<BaseT>::EmitAbruptBlockEnd(
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  BasicBlock* block = current_block();
  block->set_deferred(true);
  const bool current_block_is_terminated = block->control_node() != nullptr;
  if (current_block_is_terminated) {
    block->RemovePredecessorFollowing(block->reset_control_node());
  }
  ReduceResult result =
      AddNewControlNode<NodeT>(inputs, std::forward<Args>(args)...);
  if (result.IsDoneWithAbort()) {
    // Converting an input already finished the block with a deopt.
    DCHECK(!current_block_is_terminated);
    return ReduceResult::DoneWithAbort();
  }
  if (!current_block_is_terminated) {
    FlushNodesToBlock();
    set_current_block(nullptr);
    if constexpr (ReducerBaseWithAbruptBlockEnd<BaseT>) {
      base_->OnAbruptBlockEnd(block);
    }
  }
  return ReduceResult::DoneWithAbort();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::EmitUnconditionalDeopt(
    DeoptimizeReason reason) {
  return EmitAbruptBlockEnd<Deopt>({}, reason);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildAbort(AbortReason reason) {
  return EmitAbruptBlockEnd<Abort>({}, reason);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::EmitThrow(Throw::Function function,
                                             ValueNode* input) {
  bool has_input;
  if (input == nullptr) {
    has_input = false;
    // To avoid a nullptr input, we use Smi(0) as dummy input.
    input = GetSmiConstant(0);
  } else {
    has_input = true;
  }
  return EmitAbruptBlockEnd<Throw>({input}, function, has_input);
}

template <typename BaseT>
compiler::OptionalHeapObjectRef MaglevReducer<BaseT>::TryGetHeapObjectConstant(
    ValueNode* node, ValueNode** constant_node) {
  if (auto result = node->TryGetConstant(broker())) {
    if (constant_node) *constant_node = node;
    return result;
  }
  if (auto c = TryGetConstantAlternative(node)) {
    return TryGetHeapObjectConstant(*c, constant_node);
  }
  if (node->opcode() == Opcode::kCheckedInternalizedString) {
    return TryGetHeapObjectConstant(node->input(0).node(), constant_node);
  }
  return {};
}

template <typename BaseT>
std::optional<int32_t> MaglevReducer<BaseT>::TryGetInt32Constant(
    ValueNode* value) {
  switch (value->opcode()) {
    case Opcode::kHeapConstant: {
      compiler::ObjectRef object = value->Cast<HeapConstant>()->object();
      if (object.IsHeapNumber() &&
          IsInt32Double(object.AsHeapNumber().value())) {
        return static_cast<int32_t>(object.AsHeapNumber().value());
      }
      return {};
    }
    case Opcode::kInt32Constant:
      return value->Cast<Int32Constant>()->value();
    case Opcode::kUint32Constant: {
      uint32_t uint32_value = value->Cast<Uint32Constant>()->value();
      if (uint32_value <= INT32_MAX) {
        return static_cast<int32_t>(uint32_value);
      }
      return {};
    }
    case Opcode::kSmiConstant:
      return value->Cast<SmiConstant>()->value().value();
    case Opcode::kFloat64Constant: {
      double double_value =
          value->Cast<Float64Constant>()->value().get_scalar();
      if (!IsInt32Double(double_value)) return {};
      return FastD2I(double_value);
    }
    case Opcode::kHoleyFloat64Constant: {
      Float64 float64_value = value->Cast<HoleyFloat64Constant>()->value();
      if (float64_value.is_undefined_or_hole_nan()) return {};
      double double_value = float64_value.get_scalar();
      if (!IsInt32Double(double_value)) return {};
      return FastD2I(double_value);
    }
    default:
      break;
  }
  if (auto c = TryGetConstantAlternative(value)) {
    return TryGetInt32Constant(*c);
  }
  return {};
}

template <typename BaseT>
std::optional<uint32_t> MaglevReducer<BaseT>::TryGetUint32Constant(
    ValueNode* value) {
  switch (value->opcode()) {
    case Opcode::kInt32Constant: {
      int32_t int32_value = value->Cast<Int32Constant>()->value();
      if (int32_value >= 0) {
        return static_cast<uint32_t>(int32_value);
      }
      return {};
    }
    case Opcode::kUint32Constant:
      return value->Cast<Uint32Constant>()->value();
    case Opcode::kSmiConstant: {
      int32_t smi_value = value->Cast<SmiConstant>()->value().value();
      if (smi_value >= 0) {
        return static_cast<uint32_t>(smi_value);
      }
      return {};
    }
    case Opcode::kFloat64Constant: {
      double double_value =
          value->Cast<Float64Constant>()->value().get_scalar();
      if (!IsUint32Double(double_value)) return {};
      return FastD2UI(double_value);
    }
    case Opcode::kHoleyFloat64Constant: {
      Float64 float64_value = value->Cast<HoleyFloat64Constant>()->value();
      if (float64_value.is_undefined_or_hole_nan()) return {};
      double double_value = float64_value.get_scalar();
      if (!IsUint32Double(double_value)) return {};
      return FastD2UI(double_value);
    }
    default:
      break;
  }
  if (auto c = TryGetConstantAlternative(value)) {
    return TryGetUint32Constant(*c);
  }
  return {};
}

template <typename BaseT>
std::optional<intptr_t> MaglevReducer<BaseT>::TryGetIntPtrConstant(
    ValueNode* value) {
  switch (value->opcode()) {
    case Opcode::kIntPtrConstant:
      return value->Cast<IntPtrConstant>()->value();
    default:
      break;
  }
  if (auto c = TryGetConstantAlternative(value)) {
    return TryGetIntPtrConstant(*c);
  }
  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetTruncatedInt32ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  value->MaybeRecordUseReprHint(UseRepresentation::kTruncatedInt32);

  ValueRepresentation representation =
      value->properties().value_representation();
  if (representation == ValueRepresentation::kInt32) return value;

  // Process constants first to avoid allocating NodeInfo for them.
  switch (value->opcode()) {
    case Opcode::kHeapConstant: {
      compiler::ObjectRef object = value->Cast<HeapConstant>()->object();
      if (!object.IsHeapNumber()) break;
      int32_t truncated_value = DoubleToInt32(object.AsHeapNumber().value());
      return GetInt32Constant(truncated_value);
    }
    case Opcode::kSmiConstant:
      return GetInt32Constant(value->Cast<SmiConstant>()->value().value());
    case Opcode::kRootConstant: {
      Tagged<Object> root_object =
          local_isolate()->root(value->Cast<RootConstant>()->index());
      if (!IsOddball(root_object)) break;
      int32_t truncated_value =
          DoubleToInt32(Cast<Oddball>(root_object)->to_number_raw());
      // All oddball ToNumber truncations are valid Smis.
      DCHECK(Smi::IsValid(truncated_value));
      return GetInt32Constant(truncated_value);
    }
    case Opcode::kUint32Constant:
      return GetInt32Constant(
          static_cast<int32_t>(value->Cast<Uint32Constant>()->value()));
    case Opcode::kIntPtrConstant:
      return GetInt32Constant(DoubleToInt32(
          static_cast<double>(value->Cast<IntPtrConstant>()->value())));
    case Opcode::kFloat64Constant: {
      int32_t truncated_value =
          DoubleToInt32(value->Cast<Float64Constant>()->value().get_scalar());
      return GetInt32Constant(truncated_value);
    }

    // We could emit unconditional eager deopts for other kinds of constant, but
    // it's not necessary, the appropriate checking conversion nodes will deopt.
    default:
      break;
  }

  if (representation == ValueRepresentation::kUint32) {
    // This node is cheap (no code gen, just a bitcast), so don't cache it.
    return AddNewNodeNoInputConversion<BitcastUint32ToInt32>({value});
  }

  NodeInfo* node_info = GetOrCreateInfoFor(value);
  auto& alternative = node_info->alternative();

  // If there is an int32_alternative, then that works as a truncated value
  // too.
  if (ValueNode* alt = alternative.int32()) {
    return alt;
  }
  if (ValueNode* alt = alternative.truncated_int32_to_number()) {
    return alt;
  }

  switch (representation) {
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      NodeType old_type;
      RETURN_IF_ABORT(EnsureType(value, assumed_input_type,
                                 DeoptimizeReason::kWrongValue, &old_type));

      if (NodeTypeIsSmi(old_type)) {
        // Smi untagging can be cached as an int32 alternative, not just a
        // truncated alternative.
        ValueNode* int32_value;
        GET_VALUE_OR_ABORT(int32_value, BuildSmiUntag(value));
        return alternative.set_int32(int32_value);
      }
      if (assumed_input_type == NodeType::kSmi) {
        return alternative.set_int32(
            AddNewNodeNoInputConversion<CheckedSmiUntag>({value}));
      }
      if (NodeTypeIs(old_type, assumed_input_type)) {
        return alternative.set_truncated_int32_to_number(
            AddNewNodeNoInputConversion<TruncateUnsafeNumberOrOddballToInt32>(
                {value}, assumed_input_type));
      }
      return alternative.set_truncated_int32_to_number(
          AddNewNodeNoInputConversion<TruncateCheckedNumberOrOddballToInt32>(
              {value}, assumed_input_type));
    }
    case ValueRepresentation::kFloat64:
      return alternative.set_truncated_int32_to_number(
          AddNewNodeNoInputConversion<TruncateFloat64ToInt32>({value}));
    case ValueRepresentation::kHoleyFloat64: {
      // Ignore assumed_input_type for HoleyFloat64, and treat them like
      // Float64. ToNumber of undefined is anyway a NaN, so we'll simply
      // truncate away the NaN-ness of the hole, and don't need to do extra
      // oddball checks so we can ignore the hint (though we'll miss updating
      // the feedback).
      return alternative.set_truncated_int32_to_number(
          AddNewNodeNoInputConversion<TruncateHoleyFloat64ToInt32>({value}));
    }
    case ValueRepresentation::kIntPtr: {
      // This is not an efficient implementation, but this only happens in
      // corner cases.
      ValueNode* value_to_number =
          AddNewNodeNoInputConversion<IntPtrToNumber>({value});
      return alternative.set_truncated_int32_to_number(
          AddNewNodeNoInputConversion<TruncateUnsafeNumberOrOddballToInt32>(
              {value_to_number}, NodeType::kNumber));
    }
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetFloat64ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  value->MaybeRecordUseReprHint(UseRepresentation::kFloat64);

  if (value->is_float64()) return value;

  // Process constants first to avoid allocating NodeInfo for them.
  if (auto cst = TryGetFloat64Constant(value, assumed_input_type)) {
    return graph()->GetFloat64Constant(cst.value());
  }

  // We could emit unconditional eager deopts for other kinds of constant, but
  // it's not necessary, the appropriate checking conversion nodes will deopt.

  if (ValueNode* alt_f64 = known_node_aspects().TryGetAlternativeFor(
          value, UseRepresentation::kFloat64)) {
    return alt_f64;
  }

  NodeType known_type = GetType(value);

  // Check for the empty type first, so that we don't emit unsafe conversion
  // nodes below. If the type is already empty, we are in unreachable code.
  if (IsEmptyNodeType(known_type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }

  auto set_float64_alternative = [&](ValueNode* float64_value) {
    return known_node_aspects()
        .GetOrCreateInfoFor(broker(), value)
        ->alternative()
        .set_float64(float64_value);
  };

  switch (value->properties().value_representation()) {
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      // The conversion only has to cope with inputs that the caller allows it
      // to assume and that the value can actually have, so the arms below pick
      // their check from the intersection of the two.
      auto narrowed_input_type = IntersectType(assumed_input_type, known_type);
      if (IsEmptyNodeType(narrowed_input_type)) {
        // The value can never be what the caller assumes, so whatever we emit
        // deopts at runtime. Emitting a plain check keeps the graph as it is,
        // whereas EmitUnconditionalDeopt aborts the rest of the block and
        // makes every caller deal with the truncated control flow.
        // TODO(victorgomes): Do the unconditional deopt anyway.
        return BuildNumberOrOddballToFloat64(value, assumed_input_type);
      }
      if (NodeTypeIs(narrowed_input_type, NodeType::kSmi)) {
        // Get the float64 value of a Smi value its int32 representation.
        ValueNode* int32_value;
        GET_VALUE_OR_ABORT(int32_value, GetInt32(value));
        return GetFloat64ForToNumber(int32_value, narrowed_input_type);
      }
      if (NodeTypeIs(narrowed_input_type, NodeType::kNumber)) {
        ValueNode* float64_value;
        GET_VALUE_OR_ABORT(float64_value, BuildNumberOrOddballToFloat64(
                                              value, NodeType::kNumber));
        // Number->Float64 conversions are exact alternatives, so they can
        // also become the canonical float64_alternative.
        return set_float64_alternative(float64_value);
      }
      // NumberOrOddball->Float64 conversions are not exact alternatives, since
      // they lose the information that this is an oddball, so they can only
      // become the canonical float64_alternative if they are a known number
      // (and therefore not oddball).
      DCHECK(NodeTypeIs(narrowed_input_type, NodeType::kNumberOrOddball));
      // NumberOrOddball conversions always accept all numbers, so keep kNumber
      // in assumed_input_type even if known_type narrowed it out.
      return BuildNumberOrOddballToFloat64(
          value, UnionType(narrowed_input_type, NodeType::kNumber));
    }
    case ValueRepresentation::kInt32:
      return set_float64_alternative(
          AddNewNodeNoInputConversion<ChangeInt32ToFloat64>({value}));
    case ValueRepresentation::kUint32:
      return set_float64_alternative(
          AddNewNodeNoInputConversion<ChangeUint32ToFloat64>({value}));
    case ValueRepresentation::kIntPtr:
      return set_float64_alternative(
          AddNewNodeNoInputConversion<ChangeIntPtrToFloat64>({value}));
    case ValueRepresentation::kHoleyFloat64: {
      if (NodeTypeIs(assumed_input_type, NodeType::kNumberOrBoolean)) {
        // Number->Float64 conversions are exact alternatives, so they can
        // also become the canonical float64_alternative. The HoleyFloat64
        // representation can represent undefined but no other oddballs, so
        // booleans cannot occur here and kNumberOrBoolean can be grouped with
        // kNumber.
        return set_float64_alternative(
            AddNewNodeNoInputConversion<CheckedHoleyFloat64ToFloat64>({value}));
      }
      DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
      // NumberOrOddball->Float64 conversions are not exact alternatives,
      // since they lose the information that this is an oddball, so they
      // cannot become the canonical float64_alternative.
      return AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({value});
    }
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kNone:
    case ValueRepresentation::kRawPtr:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetHoleyFloat64ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  value->MaybeRecordUseReprHint(UseRepresentation::kHoleyFloat64);

  if (value->is_holey_float64()) {
    // The value is returned as it is, keeping whatever hole or undefined it
    // carries, so a caller assuming a number would not get what it asked for.
    DCHECK_NE(assumed_input_type, NodeType::kNumber);
    return value;
  }

  // Process constants first to avoid allocating NodeInfo for them.
  if (auto cst = TryGetHoleyFloat64Constant(value, assumed_input_type)) {
    return graph()->GetHoleyFloat64Constant(cst.value());
  }

  NodeType known_type = GetType(value);

  // When we want to use the `holey_float64` alternative, we need to make sure
  // that this doesn't contain any values that are not outside of
  // `assumed_input_type`. We do only set this alternative (see below) when
  // this is a (reversible) conversion, which means that it can only represent
  // numbers and undefined. So for us to use this alternative here, the
  // `assumed_input_type` must at least allow those, too. If we ever decide to
  // allow more narrow types (e.g. kSmi) we need to explicitly check for that
  // range, because the `holey_float64` alternative can contain values outside
  // of smi range.
  if (ValueNode* alt_hf64 = known_node_aspects().TryGetAlternativeFor(
          value, UseRepresentation::kHoleyFloat64)) {
    if (NodeTypeIs(IntersectType(NodeType::kNumberOrUndefined, known_type),
                   assumed_input_type)) {
      return alt_hf64;
    }
  }

  // Check for the empty type first, so that we don't emit unsafe conversion
  // nodes below. If the type is already empty, we are in unreachable code.
  if (IsEmptyNodeType(known_type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }

  // An oddball is the only input that is not already a number, so it is the
  // only one that cannot be converted and widened below. It is unboxed into
  // HoleyFloat64 directly, which is what keeps undefined undefined.
  if (value->is_tagged()) {
    auto narrowed_input_type = IntersectType(assumed_input_type, known_type);
    if (IsEmptyNodeType(narrowed_input_type)) {
      // The input cannot be what the caller expects, so a conversion of it
      // could only ever deopt.
      return EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
    }
    if (!NodeTypeIs(narrowed_input_type, NodeType::kNumber)) {
      DCHECK(NodeTypeIs(narrowed_input_type, NodeType::kNumberOrOddball));
      // NumberOrOddball conversions always accept all numbers, so keep kNumber
      // in assumed_input_type even if known_type narrowed it out.
      return BuildNumberOrOddballToHoleyFloat64(
          value, UnionType(narrowed_input_type, NodeType::kNumber));
    }
  }

  ValueNode* float64;
  GET_VALUE_OR_ABORT(float64, GetFloat64ForToNumber(value, assumed_input_type));
  auto& alternative =
      known_node_aspects().GetOrCreateInfoFor(broker(), value)->alternative();
  if (float64->MayBeHoleOrUndefinedNan()) {
    // The value is a number, so its bits must not start meaning the hole or
    // undefined in the wider representation.
    return alternative.set_holey_float64(
        AddNewNodeNoInputConversion<ChangeFloat64ToHoleyFloat64>({float64}));
  }
  return alternative.set_holey_float64(
      AddNewNodeNoInputConversion<UnsafeFloat64ToHoleyFloat64>({float64}));
}

template <typename BaseT>
ValueNode* MaglevReducer<BaseT>::TryGetFloat64ForToNumber(
    ValueNode* value, NodeType assumed_input_type) {
  if (value->is_float64()) return value;

  if (auto cst = TryGetFloat64Constant(value, assumed_input_type)) {
    return graph()->GetFloat64Constant(cst.value());
  }

  if (ValueNode* alt = known_node_aspects().TryGetAlternativeFor(
          value, UseRepresentation::kFloat64)) {
    return alt;
  }

  return nullptr;
}

template <typename BaseT>
ValueNode* MaglevReducer<BaseT>::TryGetFloat64(ValueNode* value) {
  return TryGetFloat64ForToNumber(value, NodeType::kNumber);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetFloat64(ValueNode* value) {
  return GetFloat64ForToNumber(value, NodeType::kNumber);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetHoleyFloat64(ValueNode* value) {
  return GetHoleyFloat64ForToNumber(value, NodeType::kNumberOrUndefined);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::EnsureInt32(ValueNode* value,
                                               bool can_be_heap_number) {
  // Either the value is Int32 already, or we force a conversion to Int32 and
  // cache the value in its alternative representation node.
  return GetInt32(value, can_be_heap_number);
}

template <typename BaseT>
template <UseRepresentation kUseRepr>
std::optional<Float64> MaglevReducer<BaseT>::TryGetFloatConstantImpl(
    ValueNode* value, NodeType assumed_input_type) {
  static_assert(kUseRepr == UseRepresentation::kFloat64 ||
                kUseRepr == UseRepresentation::kHoleyFloat64);
  switch (value->opcode()) {
    case Opcode::kHeapConstant: {
      compiler::ObjectRef object = value->Cast<HeapConstant>()->object();
      if (object.IsHeapNumber()) {
        double cst = object.AsHeapNumber().value();
        if (std::isnan(cst)) {
          return Float64::quiet_nan();
        }
        return Float64{cst};
      }
      // Oddballs should be RootConstants.
      DCHECK(!IsOddball(*object.object()));
      return {};
    }
    case Opcode::kInt32Constant:
      return Float64{
          static_cast<double>(value->Cast<Int32Constant>()->value())};
    case Opcode::kUint32Constant:
      return Float64{
          static_cast<double>(value->Cast<Uint32Constant>()->value())};
    case Opcode::kSmiConstant:
      return Float64{
          static_cast<double>(value->Cast<SmiConstant>()->value().value())};
    case Opcode::kFloat64Constant: {
      Float64 cst = value->Cast<Float64Constant>()->value();
      if constexpr (kUseRepr == UseRepresentation::kHoleyFloat64) {
        // A number must not start meaning the hole or undefined, so silence it
        // like ChangeFloat64ToHoleyFloat64 does.
        if (cst.is_signalling_nan()) return cst.to_quiet_nan();
      }
      return cst;
    }
    case Opcode::kHoleyFloat64Constant: {
      if constexpr (kUseRepr == UseRepresentation::kHoleyFloat64) {
        return value->Cast<HoleyFloat64Constant>()->value();
      }
      // TODO(nicohartmann): We could optimize the Float64 case here, too.
      return {};
    }
    case Opcode::kRootConstant: {
      Tagged<Object> root_object =
          broker()->local_isolate()->root(value->Cast<RootConstant>()->index());
      if (NodeTypeCanBe(assumed_input_type, NodeType::kBoolean) &&
          IsBoolean(root_object)) {
        return Float64{Cast<Oddball>(root_object)->to_number_raw()};
      }
      if (NodeTypeCanBe(assumed_input_type, NodeType::kUndefined) &&
          IsUndefined(root_object)) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
        // We use the undefined nan and silence it to produce the same result
        // as a computation from non-constants would.
        auto ud = Float64::undefined_nan();
        if constexpr (kUseRepr != UseRepresentation::kHoleyFloat64) {
          ud = ud.to_quiet_nan();
        }
        return ud;
#else
        return Float64::FromBits(base::double_to_uint64(
            Cast<Oddball>(root_object)->to_number_raw()));
#endif
      }
      if (NodeTypeCanBe(assumed_input_type, NodeType::kNull) &&
          IsNull(root_object)) {
        return Float64::FromBits(base::double_to_uint64(
            Cast<Oddball>(root_object)->to_number_raw()));
      }
      if (IsHeapNumber(root_object)) {
        double cst = Cast<HeapNumber>(root_object)->value();
        if (std::isnan(cst)) {
          return Float64::quiet_nan();
        }
        return Float64{cst};
      }
      return {};
    }
    default:
      break;
  }
  if (auto c = TryGetConstantAlternative(value)) {
    return TryGetFloatConstantImpl<kUseRepr>(*c, assumed_input_type);
  }
  return {};
}

template <typename BaseT>
void MaglevReducer<BaseT>::FlushNodesToBlock() {
  ZoneVector<Node*>& nodes = current_block()->nodes();
  if (new_nodes_at_end_.size() > 0) {
    size_t old_size = nodes.size();
    nodes.resize(old_size + new_nodes_at_end_.size());
    std::copy(new_nodes_at_end_.begin(), new_nodes_at_end_.end(),
              nodes.begin() + old_size);
    new_nodes_at_end_.clear();
  }

  if (new_nodes_at_.size() > 0) {
    // Sort by index.
    auto pos_cmp = [](const auto& p1, const auto& p2) {
      return p1.first < p2.first;
    };
    std::stable_sort(new_nodes_at_.begin(), new_nodes_at_.end(), pos_cmp);
    // Resize nodes and copy all nodes to the end.
    size_t diff = new_nodes_at_.size();
    DCHECK_GT(diff, 0);
    size_t old_size = nodes.size();
    nodes.resize(old_size + new_nodes_at_.size());
    std::copy_backward(nodes.begin(), nodes.begin() + old_size, nodes.end());
    // Now we move nodes either from the end or from new_nodes_at.
    int orig_idx = 0;
    auto it = nodes.begin();
    auto it_back = nodes.begin() + diff;
    auto it_new_nodes = new_nodes_at_.begin();
    while (it_new_nodes != new_nodes_at_.end()) {
      auto [new_node_idx, new_node] = *it_new_nodes;
      if (new_node_idx == orig_idx) {
        // Add the new node to the block buffer.
        // Do not advance the index.
        *it = new_node;
        it_new_nodes++;
      } else {
        // Add the old node in that index and advance the original index.
        *it = *it_back;
        it_back++;
        orig_idx++;
      }
      it++;
      DCHECK_LE(it, nodes.end());
    }
    new_nodes_at_.clear();
  }
}

#define TRACE_CANNOT_INLINE(...) \
  TRACE_INLINING(TraceSkip(shared) << __VA_ARGS__)

template <typename BaseT>
bool MaglevReducer<BaseT>::CanInlineCall(
    const MaglevCompilationUnit* current_unit,
    compiler::SharedFunctionInfoRef shared,
    compiler::FeedbackCellRef feedback_cell, float call_frequency,
    base::Vector<ValueNode*> arguments, UseRepresentationSet use_repr_hints) {
  auto tracer_ = tracer();
  if (broker()->StackHasOverflowed()) {
    graph()->compilation_info()->set_could_not_inline_all_candidates();
    TRACE_CANNOT_INLINE("stack overflow");
    return false;
  }
  if (graph()->HasReachedMaxInliningId()) {
    graph()->compilation_info()->set_could_not_inline_all_candidates();
    TRACE_CANNOT_INLINE("maximum inlining ids");
    return false;
  }

  if (current_unit && current_unit->shared_function_info().equals(shared)) {
    TRACE_CANNOT_INLINE("direct recursion");
    return false;
  }
  SharedFunctionInfo::Inlineability inlineability =
      shared.GetInlineability(CodeKind::MAGLEV, broker());
  if (inlineability != SharedFunctionInfo::Inlineability::kIsInlineable) {
    TRACE_CANNOT_INLINE(inlineability);
    return false;
  }
  compiler::BytecodeArrayRef bytecode = shared.GetBytecodeArray(broker());
  // Recheck the feedback vector in case it was flushed before bytecode pinning.
  if (!feedback_cell.feedback_vector(broker())) {
    TRACE_CANNOT_INLINE("feedback vector flushed");
    return false;
  }
  const CompilationFlags& flags = graph()->compilation_info()->flags();
  bool is_small =
      IsSmallFunction(bytecode.length(), arguments, use_repr_hints, flags);

  if (!is_small && call_frequency < flags.min_inlining_frequency) {
    TRACE_CANNOT_INLINE("call frequency ("
                        << call_frequency << ") < minimum threshold ("
                        << flags.min_inlining_frequency << ")");
    return false;
  }
  if (bytecode.length() > flags.max_inlined_bytecode_size) {
    TRACE_CANNOT_INLINE("big function, size ("
                        << bytecode.length() << ") >= max-size ("
                        << flags.max_inlined_bytecode_size << ")");
    return false;
  }
  return true;
}
#undef TRACE_CANNOT_INLINE

template <typename BaseT>
template <typename MapContainer>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldCheckConstantMaps(
    compiler::MapRef map, const MapContainer& maps) {
  if (!base::contains(maps, map)) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }
  if (map.IsHeapNumberMap()) return ReduceResult::Done();
  if (map.is_stable()) {
    broker()->dependencies()->DependOnStableMap(map);
    return ReduceResult::Done();
  }
  return {};
}

template <typename BaseT>
template <typename MapContainer>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldCheckConstantMaps(
    ValueNode* object, const MapContainer& maps) {
  NodeType object_type = GetType(object);
  if (IsEmptyNodeType(object_type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  // For constants with stable maps that match one of the desired maps, we
  // don't need to emit a map check, and can use the dependency -- we
  // can't do this for unstable maps because the constant could migrate
  // during compilation.
  if (compiler::OptionalHeapObjectRef constant =
          TryGetConstant<HeapObject>(object)) {
    return TryFoldCheckConstantMaps(constant->map(broker()), maps);
  }

  if (NodeTypeIs(object_type, NodeType::kNumber)) {
    compiler::MapRef heap_number_map =
        MakeRef(broker(), local_isolate()->factory()->heap_number_map());
    return TryFoldCheckConstantMaps(heap_number_map, maps);
  }

  // TODO(verwaest): Support other objects with possible known stable maps as
  // well.

  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldCheckHomomorphicMap(
    ValueNode* object, compiler::NameRef name, int handler_value) {
  NodeType object_type = GetType(object);
  if (IsEmptyNodeType(object_type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (!NodeTypeCanBe(object_type, NodeType::kJSReceiver)) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }
  if (!NodeTypeIs(object_type, NodeType::kAnyHeapObject)) {
    return {};
  }

  MapInference<MaglevReducer<BaseT>> inference(
      this, object, MapInference<MaglevReducer<BaseT>>::kOnlyFresh);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) return {};
  if (possible_maps->is_empty()) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }

  bool is_inobject = LoadHandler::IsInobjectBits::decode(handler_value);
  bool is_double = LoadHandler::IsDoubleBits::decode(handler_value);
  int offset_in_words =
      LoadHandler::StorageOffsetInWordsBits::decode(handler_value);

  bool any_could_match = false;
  bool all_match = true;
  for (compiler::MapRef map : *possible_maps) {
    if (map.is_deprecated() ||
        map.instance_type() == JS_SPECIAL_API_OBJECT_TYPE) {
      // An API object with only an indexed interceptor may still hit the
      // WeakHomomorphicFixedArray cache at runtime; keep the check to avoid a
      // deopt loop.
      return {};
    }
    if (map.instance_type() <= LAST_SPECIAL_RECEIVER_TYPE ||
        map.is_dictionary_map()) {
      all_match = false;
      continue;
    }
    compiler::PropertyAccessInfo info =
        broker()->GetPropertyAccessInfo(map, name, compiler::AccessMode::kLoad);
    // Keep the runtime check for invalid or unmodeled access kinds so newly
    // added PropertyAccessInfo kinds cannot trigger an unconditional deopt.
    if (!info.IsDataField() && !info.IsFastDataConstant()) {
      return {};
    }
    if (info.holder().has_value() ||
        info.field_index().is_inobject() != is_inobject ||
        info.field_index().offset_in_words() != offset_in_words) {
      all_match = false;
      continue;
    }
    if (info.field_representation().IsDouble() != is_double) {
      return {};
    }
    any_could_match = true;
  }

  if (!any_could_match) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }
  if (!all_match) return {};

  // No field dependencies are needed: the subsequent load is an untyped
  // LoadTaggedField, location and offset are fixed per map, non-double fields
  // cannot generalize to Double in place (Smi -> Double deprecates the map),
  // and the is_double path guards Double -> Tagged with a HeapNumber check.
  return ReduceResult::Done();
}

template <typename BaseT>
template <typename FixedArrayT>
MaybeReduceResult MaglevReducer<BaseT>::AbortIfInvalidFixedArrayIndex(
    int32_t index) {
  if (index < 0 || static_cast<uint32_t>(index) >= FixedArrayT::kMaxLength) {
    // This is an out-of-bound access, which means that we have to be in
    // unreachable code.
    return BuildAbort(AbortReason::kUnreachable);
  }
  return {};
}

template <typename BaseT>
template <typename FixedArrayT>
MaybeReduceResult MaglevReducer<BaseT>::AbortIfInvalidFixedArrayIndex(
    ValueNode* index_node) {
  if (std::optional<int32_t> index = TryGetInt32Constant(index_node)) {
    return AbortIfInvalidFixedArrayIndex<FixedArrayT>(*index);
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::TryBuildLoadFixedArrayElementConstantIndex(
    ValueNode* elements, int32_t index, LoadType type) {
  RETURN_IF_ABORT(AbortIfInvalidFixedArrayIndex<FixedArray>(index));
  if (compiler::OptionalFixedArrayRef fixed_array_ref =
          TryGetConstant<FixedArray>(elements)) {
    if (static_cast<uint32_t>(index) < fixed_array_ref->length()) {
      compiler::OptionalObjectRef maybe_value =
          fixed_array_ref->TryGet(broker(), static_cast<uint32_t>(index));
      if (maybe_value) return GetConstant(*maybe_value);
    } else {
      return {};
    }
  }
  int offset = FixedArray::OffsetOfElementAt(index);
  return AddNewNodeNoInputConversion<LoadTaggedField>(
      {elements}, offset, NodeTypeFromLoadType(type),
      PropertyConstness::kMutable, PropertyKey::None(), IsArrayLength::kNo,
      compiler::OptionalMapRef{});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckMaps(
    ValueNode* object, base::Vector<const compiler::MapRef> maps,
    std::optional<ValueNode*> map,
    bool has_deprecated_map_without_migration_target,
    bool migration_done_outside) {
  KnownMapsMerger<base::Vector<const compiler::MapRef>> merger(broker(), zone(),
                                                               maps);
  RETURN_IF_DONE(TryFoldCheckMaps(object, nullptr, maps, merger));

  NodeInfo* known_info = GetOrCreateInfoFor(object);

  // TODO(v8:7700): Check if the {maps} - {known_maps} size is smaller than
  // {maps} \intersect {known_maps}, we can emit CheckNotMaps instead.

  // Emit checks.
  if (merger.emit_check_with_migration() && !migration_done_outside) {
    RETURN_IF_ABORT(AddNewNode<CheckMapsWithMigration>(
        {object}, merger.intersect_set(), GetCheckType(known_info->type())));
  } else if (has_deprecated_map_without_migration_target &&
             !migration_done_outside) {
    RETURN_IF_ABORT(AddNewNode<CheckMapsWithMigrationAndDeopt>(
        {object}, merger.intersect_set(), GetCheckType(known_info->type())));
  } else if (map) {
    RETURN_IF_ABORT(AddNewNode<CheckMapsWithAlreadyLoadedMap>(
        {object, *map}, merger.intersect_set()));
  } else {
    RETURN_IF_ABORT(AddNewNode<CheckMaps>({object}, merger.intersect_set(),
                                          GetCheckType(known_info->type())));
  }

  if (!merger.UpdateKnownNodeAspects(object, known_node_aspects())) {
    // If the type is empty, it means that the Check inserted above will deopt.
    // From here on, the code is dead.
    return BuildAbort(AbortReason::kUnreachable);
  }
  return ReduceResult::Done();
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckValueByReference(
    ValueNode* context, ValueNode* node, compiler::HeapObjectRef ref,
    DeoptimizeReason reason) {
  DCHECK(!ref.IsSmi());
  DCHECK(!ref.IsHeapNumber());
  // We cannot guarantee that a non-internalized string's canonical identity
  // stays the same due to internalization and ThinStrings.
  DCHECK(!ref.IsString() || ref.IsInternalizedString());

  if (!IsInstanceOfNodeType(ref.map(broker()), GetType(node), broker())) {
    return EmitUnconditionalDeopt(reason);
  }
  if (compiler::OptionalHeapObjectRef maybe_constant =
          TryGetConstant<HeapObject>(node)) {
    if (maybe_constant.value().equals(ref)) {
      return ReduceResult::Done();
    }
    return EmitUnconditionalDeopt(reason);
  }
  RETURN_IF_ABORT(AddNewNode<CheckValue>({node}, ref, reason));
  SetKnownValue(node, ref);

  return ReduceResult::Done();
}

template <typename BaseT>
void MaglevReducer<BaseT>::SetKnownValue(
    ValueNode* node, compiler::ObjectRef ref,
    std::optional<NodeType> new_node_type) {
  DCHECK(!node->Is<HeapConstant>());
  DCHECK(!node->Is<RootConstant>());
  DCHECK(!ref.IsString() || ref.IsInternalizedString());
  // Constants already carry their value and must not attach a checked_value
  // alternative (TryGetConstantAlternative ignores constants, so repeated
  // checks would otherwise overwrite checked_value).
  if (IsConstantNode(node->Unwrap()->opcode())) return;
  NodeInfo* known_info = GetOrCreateInfoFor(node);
  ValueNode* constant = GetConstant(ref);
  NodeType constant_type = constant->GetStaticType(broker());
  NodeType type = new_node_type.value_or(constant_type);
  // ref type should be compatible with type.
  DCHECK(NodeTypeIs(constant_type, type));
  if (ref.IsHeapObject()) {
    DCHECK(IsInstanceOfNodeType(ref.AsHeapObject().map(broker()),
                                known_info->type(), broker()));
  } else {
    DCHECK(NodeTypeCanBe(known_info->type(), NodeType::kSmi));
  }
  known_info->IntersectType(type);
  known_info->alternative().set_checked_value(constant);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldTestUndetectable(
    ValueNode* value) {
  if (value->properties().value_representation() ==
      ValueRepresentation::kHoleyFloat64) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    return AddNewNodeNoInputConversion<HoleyFloat64IsUndefinedOrHole>({value});
#else
    return AddNewNodeNoInputConversion<HoleyFloat64IsHole>({value});
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  } else if (!value->is_tagged()) {
    return GetBooleanConstant(false);
  }

  if (auto maybe_constant = TryGetConstant<HeapObject>(value)) {
    auto map = maybe_constant.value().map(broker());
    return GetBooleanConstant(map.is_undetectable());
  }

  NodeType node_type;
  RETURN_IF_CHECK_TYPE(CheckType(value, NodeType::kNotUndetectable, &node_type),
                       GetBooleanConstant(false));

  MapInference<MaglevReducer<BaseT>> inference(
      this, value, MapInference<MaglevReducer<BaseT>>::kOnlyFresh);
  if (auto possible_maps = inference.TryGetPossibleMaps()) {
    DCHECK_GT(possible_maps->size(), 0);
    bool first_is_undetectable = possible_maps->at(0).is_undetectable();
    bool all_the_same_value =
        std::all_of(possible_maps->begin(), possible_maps->end(),
                    [first_is_undetectable](compiler::MapRef map) {
                      bool is_undetectable = map.is_undetectable();
                      return (first_is_undetectable && is_undetectable) ||
                             (!first_is_undetectable && !is_undetectable);
                    });
    if (all_the_same_value) {
      return GetBooleanConstant(first_is_undetectable);
    }
  }

  if (NodeTypeIs(node_type, NodeType::kJSReceiver,
                 NodeTypeIsVariant::kDefault) &&
      broker()->dependencies()->DependOnNoUndetectableObjectsProtector()) {
    return GetBooleanConstant(false);
  }

  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildTestUndetectable(ValueNode* value) {
  RETURN_IF_DONE(TryFoldTestUndetectable(value));
  return AddNewNode<TestUndetectable>({value}, GetCheckType(GetType(value)));
}

template <typename BaseT>
template <bool flip>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldToBoolean(ValueNode* value) {
  value = value->Unwrap();

  if (IsConstantNode(value->opcode())) {
    std::optional<bool> cst = FromConstantToBool(local_isolate(), value);
    if (!cst.has_value()) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    return GetBooleanConstant(*cst ^ flip);
  }

  switch (value->value_representation()) {
    case ValueRepresentation::kHoleyFloat64:
      value = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({value});
      [[fallthrough]];
    case ValueRepresentation::kFloat64:
      return AddNewNodeNoInputConversion<Float64ToBoolean>({value}, flip);

    case ValueRepresentation::kUint32:
      value = AddNewNodeNoInputConversion<BitcastUint32ToInt32>({value});
      [[fallthrough]];
    case ValueRepresentation::kInt32:
      return AddNewNodeNoInputConversion<Int32ToBoolean>({value}, flip);

    case ValueRepresentation::kIntPtr:
      return AddNewNodeNoInputConversion<IntPtrToBoolean>({value}, flip);

    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      break;
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }

  const NodeInfo* node_info = known_node_aspects().TryGetInfoFor(value);
  if (node_info) {
    if (ValueNode* as_int32 = node_info->alternative().int32()) {
      return AddNewNodeNoInputConversion<Int32ToBoolean>({as_int32}, flip);
    }
    if (ValueNode* as_float64 = node_info->alternative().float64()) {
      return AddNewNodeNoInputConversion<Float64ToBoolean>({as_float64}, flip);
    }
  }

  NodeType value_type;
  bool is_receiver;
  CHECK_TYPE_OR_ABORT(is_receiver,
                      CheckType(value, NodeType::kJSReceiver, &value_type));
  if (is_receiver) {
    auto test_result = TryFoldTestUndetectable(value);
    DCHECK(!test_result.IsDoneWithAbort());
    ValueNode* result;
    if (test_result.HasValue()) {
      result = test_result.value();
    } else {
      result = AddNewNodeNoInputConversion<TestUndetectable>(
          {value}, CheckType::kOmitHeapObjectCheck);
    }
    if constexpr (!flip) {
      RETURN_IF_DONE(TryFoldLogicalNot(result));
      return AddNewNode<LogicalNot>({result});
    }
    return result;
  }

  ValueNode* falsy_value = nullptr;
  if (NodeTypeIs(value_type, NodeType::kString, NodeTypeIsVariant::kDefault)) {
    falsy_value = graph()->GetRootConstant(RootIndex::kempty_string);
  } else if (NodeTypeIs(value_type, NodeType::kSmi,
                        NodeTypeIsVariant::kDefault)) {
    falsy_value = graph()->GetSmiConstant(0);
  }
  if (falsy_value != nullptr) {
    return AddNewNode<std::conditional_t<flip, TaggedEqual, TaggedNotEqual>>(
        {value, falsy_value});
  }

  if (NodeTypeIs(value_type, NodeType::kBoolean, NodeTypeIsVariant::kDefault)) {
    if constexpr (flip) {
      RETURN_IF_DONE(TryFoldLogicalNot(value));
      return AddNewNode<LogicalNot>({value});
    }
    return value;
  }

  return {};
}

template <typename BaseT>
template <typename MapContainer>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldCheckMaps(
    ValueNode* object, ValueNode* object_map, const MapContainer& maps,
    KnownMapsMerger<MapContainer>& merger) {
  RETURN_IF_DONE(TryFoldCheckConstantMaps(object, maps));
  if (object_map) {
    if (compiler::OptionalHeapObjectRef constant =
            TryGetConstant<HeapObject>(object_map)) {
      CHECK(constant->IsMap());
      RETURN_IF_DONE(TryFoldCheckConstantMaps(constant->AsMap(), maps));
    }
  }

  // Calculates if known maps are a subset of maps, their map intersection and
  // whether we should emit check with migration.
  merger.IntersectWithKnownNodeAspects(object, known_node_aspects());

  if (IsEmptyNodeType(IntersectType(merger.node_type(), GetType(object)))) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }

  // If the known maps are the subset of the maps to check and the check cannot
  // fail on a Smi, we are done.
  if (merger.known_maps_are_subset_of_requested_maps() &&
      (NodeTypeIs(GetType(object), NodeType::kAnyHeapObject) ||
       merger.RequestedMapsAdmitSmis())) {
    // The node type of known_info can get out of sync with the possible maps.
    // For instance after merging with an effectively dead branch (i.e., check
    // contradicting all possible maps).
    // TODO(olivf) Try to combine node_info and possible maps and ensure that
    // narrowing the type also clears impossible possible_maps.
    NodeInfo* known_info = GetOrCreateInfoFor(object);
    if (!NodeTypeIs(known_info->type(), merger.node_type())) {
      known_info->UnionType(merger.node_type());
    }
#ifdef DEBUG
    // Double check that, for every possible map, it's one of the maps we'd
    // want to check.
    for (compiler::MapRef possible_map :
         known_node_aspects().TryGetInfoFor(object)->possible_maps()) {
      DCHECK_NE(std::find(maps.begin(), maps.end(), possible_map), maps.end());
    }
#endif
    return ReduceResult::Done();
  }

  if (merger.intersect_set().is_empty()) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap);
  }

  return {};
}

template <typename BaseT>
typename MaglevReducer<BaseT>::InferHasInPrototypeChainResult
MaglevReducer<BaseT>::InferHasInPrototypeChain(
    ValueNode* receiver, compiler::HeapObjectRef prototype) {
  MapInference<MaglevReducer<BaseT>> inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  // Since we only consider fresh maps, it is not necessary to emit map checks.
  bool all_maps_are_fresh = false;
  ZoneVector<compiler::MapRef> receiver_map_refs(zone());
  if (possible_maps) {
    // If the set of possible maps is empty, then there's no possible map for
    // this receiver, therefore this path is unreachable at runtime. We're
    // unlikely to ever hit this case, BuildCheckMaps should already
    // unconditionally deopt, but check it in case another checking operation
    // fails to statically unconditionally deopt.
    if (possible_maps->is_empty()) {
      // TODO(leszeks): Add an unreachable assert here.
      return kIsNotInPrototypeChain;
    }
    all_maps_are_fresh = inference.all_maps_are_fresh();
    for (compiler::MapRef map : *possible_maps) {
      receiver_map_refs.push_back(map);
    }
  } else if (compiler::OptionalHeapObjectRef constant =
                 TryGetConstant<HeapObject>(receiver)) {
    receiver_map_refs.push_back(constant->map(broker()));
  } else {
    // We don't know anything about the map of the receiver, so bail.
    return kMayBeInPrototypeChain;
  }

  // Try to determine either that all of the {receiver_maps} have the given
  // {prototype} in their chain, or that none do. If we can't tell, return
  // kMayBeInPrototypeChain.
  bool all = true;
  bool none = true;
  for (compiler::MapRef map : receiver_map_refs) {
    if (!all_maps_are_fresh && !map.is_stable()) {
      return kMayBeInPrototypeChain;
    }
    while (true) {
      if (IsSpecialReceiverInstanceType(map.instance_type())) {
        return kMayBeInPrototypeChain;
      }
      if (!map.IsJSObjectMap()) {
        all = false;
        break;
      }
      compiler::HeapObjectRef map_prototype = map.prototype(broker());
      if (map_prototype.equals(prototype)) {
        none = false;
        break;
      }
      map = map_prototype.map(broker());
      // TODO(v8:11457) Support dictionary mode protoypes here.
      if (!map.is_stable() || map.is_dictionary_map()) {
        return kMayBeInPrototypeChain;
      }
      if (map.oddball_type(broker()) == compiler::OddballType::kNull) {
        all = false;
        break;
      }
    }
  }
  DCHECK(!receiver_map_refs.empty());
  DCHECK_IMPLIES(all, !none);
  if (!all && !none) return kMayBeInPrototypeChain;

  {
    compiler::OptionalJSObjectRef last_prototype;
    if (all) {
      // We don't need to protect the full chain if we found the prototype, we
      // can stop at {prototype}.  In fact we could stop at the one before
      // {prototype} but since we're dealing with multiple receiver maps this
      // might be a different object each time, so it's much simpler to include
      // {prototype}. That does, however, mean that we must check {prototype}'s
      // map stability.
      if (!prototype.IsJSObject() || !prototype.map(broker()).is_stable()) {
        return kMayBeInPrototypeChain;
      }
      last_prototype = prototype.AsJSObject();
    }
    // TODO(jgruber): Investigate whether it's possible for all_maps_are_fresh
    // to be false here, considering we bail out on unstable maps above. For
    // now, match TurboFan behavior in
    // JSNativeContextSpecialization::InferHasInPrototypeChain.
    WhereToStart start =
        all_maps_are_fresh ? kStartAtPrototype : kStartAtReceiver;
    broker()->dependencies()->DependOnStablePrototypeChains(
        receiver_map_refs, start, last_prototype);
  }

  DCHECK_EQ(all, !none);
  return all ? kIsInPrototypeChain : kIsNotInPrototypeChain;
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildFastHasInPrototypeChain(
    ValueNode* object, compiler::HeapObjectRef prototype) {
  auto in_prototype_chain = InferHasInPrototypeChain(object, prototype);
  if (in_prototype_chain == kMayBeInPrototypeChain) return {};

  return GetBooleanConstant(in_prototype_chain == kIsInPrototypeChain);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildFastOrdinaryHasInstance(
    ValueNode* context, ValueNode* object, compiler::JSObjectRef callable,
    ValueNode* callable_node_if_not_constant, int max_depth) {
  const bool is_constant = callable_node_if_not_constant == nullptr;
  if (!is_constant) return {};

  if (callable.IsJSBoundFunction()) {
    if (max_depth == 0) return {};
    compiler::JSBoundFunctionRef function = callable.AsJSBoundFunction();
    compiler::JSReceiverRef bound_target_function =
        function.bound_target_function(broker());

    if (bound_target_function.IsJSObject()) {
      RETURN_IF_DONE(TryBuildFastInstanceOf(context, object,
                                            bound_target_function.AsJSObject(),
                                            nullptr, max_depth - 1));
    }

    return BuildCallBuiltinWithTaggedInputs<Builtin::kInstanceOf>(
        context, {object, GetConstant(bound_target_function)});
  }

  if (callable.IsJSFunctionWithPrototype()) {
    compiler::JSFunctionRef function = callable.AsJSFunction();

    if (!function.has_instance_prototype(broker()) ||
        function.PrototypeRequiresRuntimeLookup(broker())) {
      return {};
    }

    compiler::HeapObjectRef prototype =
        broker()->dependencies()->DependOnPrototypeProperty(function);
    RETURN_IF_DONE(TryBuildFastHasInPrototypeChain(object, prototype));
    return AddNewNode<HasInPrototypeChain>({object, GetConstant(prototype)});
  }

  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildOrdinaryHasInstance(
    ValueNode* context, ValueNode* object, compiler::JSObjectRef callable,
    ValueNode* callable_node_if_not_constant, int max_depth) {
  RETURN_IF_DONE(TryBuildFastOrdinaryHasInstance(
      context, object, callable, callable_node_if_not_constant, max_depth));

  return BuildCallBuiltinWithTaggedInputs<Builtin::kOrdinaryHasInstance>(
      context, {callable_node_if_not_constant ? callable_node_if_not_constant
                                              : GetConstant(callable),
                object});
}

template <typename BaseT>
template <bool flip>
ReduceResult MaglevReducer<BaseT>::BuildToBoolean(ValueNode* value) {
  RETURN_IF_DONE(TryFoldToBoolean<flip>(value));

  return AddNewNode<std::conditional_t<flip, ToBooleanLogicalNot, ToBoolean>>(
      {value}, GetCheckType(GetType(value)));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildFastInstanceOf(
    ValueNode* context, ValueNode* object, compiler::JSObjectRef callable,
    ValueNode* callable_node_if_not_constant, int max_depth) {
  compiler::MapRef receiver_map = callable.map(broker());
  compiler::NameRef name = broker()->has_instance_symbol();
  compiler::PropertyAccessInfo access_info = broker()->GetPropertyAccessInfo(
      receiver_map, name, compiler::AccessMode::kLoad);

  if (access_info.IsInvalid() || access_info.HasDictionaryHolder()) {
    return {};
  }
  access_info.RecordDependencies(broker()->dependencies());

  if (access_info.IsNotFound()) {
    if (!receiver_map.is_callable()) return {};

    broker()->dependencies()->DependOnStablePrototypeChains(
        access_info.lookup_start_object_maps(), kStartAtPrototype);

    if (callable_node_if_not_constant) {
      if (!CanEagerDeopt()) return {};
      RETURN_IF_ABORT(BuildCheckMaps(
          callable_node_if_not_constant,
          base::VectorOf(access_info.lookup_start_object_maps())));
    } else {
      if (receiver_map.is_stable()) {
        broker()->dependencies()->DependOnStableMap(receiver_map);
      } else {
        if (!CanEagerDeopt()) return {};
        RETURN_IF_ABORT(BuildCheckMaps(
            GetConstant(callable),
            base::VectorOf(access_info.lookup_start_object_maps())));
      }
    }

    return BuildOrdinaryHasInstance(context, object, callable,
                                    callable_node_if_not_constant, max_depth);
  }

  if constexpr (!ReducerBaseCanBuildCall<BaseT>) {
    return {};
  }

  if (access_info.IsFastDataConstant()) {
    compiler::OptionalJSObjectRef holder = access_info.holder();
    bool found_on_proto = holder.has_value();
    compiler::JSObjectRef holder_ref =
        found_on_proto ? holder.value() : callable;
    if (access_info.field_representation().IsDouble()) return {};
    compiler::OptionalObjectRef has_instance_field =
        holder_ref.GetOwnFastConstantDataProperty(
            broker(), access_info.field_representation(),
            access_info.field_index(), broker()->dependencies());
    if (!has_instance_field.has_value() ||
        !has_instance_field->IsHeapObject() ||
        !has_instance_field->AsHeapObject().map(broker()).is_callable()) {
      return {};
    }

    if (!has_instance_field->IsJSFunction()) return {};

    if (found_on_proto) {
      broker()->dependencies()->DependOnStablePrototypeChains(
          access_info.lookup_start_object_maps(), kStartAtPrototype,
          holder.value());
    }

    ValueNode* callable_node;
    if (callable_node_if_not_constant) {
      RETURN_IF_ABORT(
          BuildCheckValueByReference(context, callable_node_if_not_constant,
                                     callable, DeoptimizeReason::kWrongValue));
      callable_node = callable_node_if_not_constant;
    } else {
      callable_node = GetConstant(callable);
    }

    // If we reach this point, then we've passed the
    // ReducerBaseCanBuildCall<BaseT> check, which only holds for the
    // GraphBuilder, for which CanEagerDeopt is true, which means that we can
    // emit a CheckMaps.
    DCHECK(CanEagerDeopt());
    RETURN_IF_ABORT(BuildCheckMaps(
        callable_node, base::VectorOf(access_info.lookup_start_object_maps())));

    if (has_instance_field->IsJSFunction()) {
      compiler::JSFunctionRef has_instance_function =
          has_instance_field->AsJSFunction();
      compiler::SharedFunctionInfoRef shared =
          has_instance_function.shared(broker());
      // Only fold Function.prototype[@@hasInstance] within the target native
      // context so that OrdinaryHasInstance errors and prototype-chain access
      // checks use the builtin's realm rather than the caller's.
      if (shared.HasBuiltinId() &&
          shared.builtin_id() == Builtin::kFunctionPrototypeHasInstance &&
          has_instance_function.native_context(broker()) ==
              broker()->target_native_context()) {
        // The CheckValueByReference above pinned {callable_node} to
        // {callable}, so we can treat the callable as a compile-time constant
        // from here on, which lets BuildOrdinaryHasInstance take its fast
        // path instead of calling the OrdinaryHasInstance builtin.
        return BuildOrdinaryHasInstance(context, object, callable, nullptr,
                                        max_depth);
      }
    }

    // TODO(victorgomes): Add support in MaglevReducer for generic calls.
    if constexpr (ReducerBaseCanBuildCall<BaseT>) {
      typename BaseT::CallArguments args(
          ConvertReceiverMode::kNotNullOrUndefined, {callable_node, object});
      ValueNode* call_result;
      {
        LazyDeoptFrameScope continuation_scope(
            this, context, Builtin::kToBooleanLazyDeoptContinuation);

        if (has_instance_field->IsJSFunction()) {
          GET_VALUE_OR_ABORT(call_result,
                             base_->TryReduceCallForConstant(
                                 has_instance_field->AsJSFunction(), args));
        } else {
          GET_VALUE_OR_ABORT(call_result, base_->BuildGenericCall(
                                              GetConstant(*has_instance_field),
                                              Call::TargetType::kAny, args));
        }
      }
      return BuildToBoolean(call_result);
    }

    UNREACHABLE();
  }

  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildFastInstanceOfWithFeedback(
    ValueNode* context, ValueNode* object, ValueNode* callable,
    compiler::FeedbackSource feedback_source) {
  compiler::ProcessedFeedback const& feedback =
      broker()->GetFeedbackForInstanceOf(feedback_source);

  if (feedback.IsInsufficient()) {
    return EmitUnconditionalDeopt(
        DeoptimizeReason::kInsufficientTypeFeedbackForInstanceOf);
  }

  // Check if the right hand side is a known receiver, or
  // we have feedback from the InstanceOfIC.
  if (compiler::OptionalJSObjectRef maybe_constant =
          TryGetConstant<JSObject>(callable)) {
    return TryBuildFastInstanceOf(context, object, maybe_constant.value(),
                                  nullptr);
  }
  if (feedback_source.IsValid()) {
    compiler::OptionalJSObjectRef callable_from_feedback =
        feedback.AsInstanceOf().value();
    if (callable_from_feedback) {
      return TryBuildFastInstanceOf(context, object, *callable_from_feedback,
                                    callable);
    }
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceFunctionPrototypeHasInstance(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  // We can't reduce Function#hasInstance when there is no receiver function.
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }
  if (args.count() != 1) {
    return {};
  }
  compiler::OptionalJSObjectRef maybe_receiver_constant =
      TryGetConstant<JSObject>(args.receiver());
  if (!maybe_receiver_constant) {
    return {};
  }
  if (!maybe_receiver_constant->map(broker()).is_callable()) {
    return {};
  }
  return BuildOrdinaryHasInstance(GetConstant(target.context(broker())),
                                  args[0], maybe_receiver_constant.value(),
                                  nullptr);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceObjectPrototypeIsPrototypeOf(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }
  // The receiver must be known to be a JSReceiver, so that the ToObject step
  // of Object.prototype.isPrototypeOf is a no-op (and cannot throw). The
  // argument needs no checks: primitive values have null as their prototype,
  // so the prototype chain walk immediately aborts and yields false.
  ValueNode* receiver = args.receiver();
  ValueNode* value =
      args.count() == 0 ? GetRootConstant(RootIndex::kUndefinedValue) : args[0];
  if (compiler::OptionalJSReceiverRef receiver_constant =
          TryGetConstant<JSReceiver>(receiver)) {
    RETURN_IF_DONE(TryBuildFastHasInPrototypeChain(value, *receiver_constant));
    return AddNewNode<HasInPrototypeChain>(
        {value, GetConstant(*receiver_constant)});
  }
  CHECK_TYPE_OR_BAIL(CheckType(receiver, NodeType::kJSReceiver));
  return AddNewNode<HasInPrototypeChain>({value, receiver});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildTaggedEqual(ValueNode* lhs,
                                                    ValueNode* rhs) {
  ValueNode* tagged_lhs;
  GET_VALUE_OR_ABORT(tagged_lhs, GetTaggedValue(lhs));
  ValueNode* tagged_rhs;
  GET_VALUE_OR_ABORT(tagged_rhs, GetTaggedValue(rhs));
  if (tagged_lhs == tagged_rhs) {
    return GetBooleanConstant(true);
  }
  if (HaveDisjointTypes(tagged_lhs, tagged_rhs)) {
    return GetBooleanConstant(false);
  }
  // TODO(victorgomes): We could retrieve the HeapObjectRef in HeapConstant and
  // compare them.
  if (IsConstantNode(tagged_lhs->opcode()) &&
      !tagged_lhs->template Is<HeapConstant>() &&
      tagged_lhs->opcode() == tagged_rhs->opcode()) {
    // Constants nodes are canonicalized, except for the node holding
    // HeapObjectRef, so equal constants should have been handled above.
    return GetBooleanConstant(false);
  }
  return AddNewNodeNoInputConversion<TaggedEqual>({tagged_lhs, tagged_rhs});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildTaggedEqual(ValueNode* lhs,
                                                    RootIndex rhs_index) {
  return BuildTaggedEqual(lhs, GetRootConstant(rhs_index));
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildReceiverOrNullOrUndefinedEqual(
    ValueNode* lhs, ValueNode* rhs) {
  NodeType lhs_type;
  CheckTypeResult lhs_res =
      CheckType(lhs, NodeType::kJSReceiverOrNullOrUndefined, &lhs_type);
  if (lhs_res == CheckTypeResult::kEmpty) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  DCHECK_EQ(lhs_res, CheckTypeResult::kTrue);
  NodeType rhs_type;
  CheckTypeResult rhs_res =
      CheckType(rhs, NodeType::kJSReceiverOrNullOrUndefined, &rhs_type);
  if (rhs_res == CheckTypeResult::kEmpty) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  DCHECK_EQ(rhs_res, CheckTypeResult::kTrue);
  if (lhs == rhs) {
    return GetBooleanConstant(true);
  }
  if (NodeTypeIs(lhs_type, NodeType::kNullOrUndefined,
                 NodeTypeIsVariant::kDefault)) {
    if (NodeTypeIs(rhs_type, NodeType::kNullOrUndefined,
                   NodeTypeIsVariant::kDefault)) {
      return GetBooleanConstant(true);
    }
    return BuildTestUndetectable(rhs);
  }
  if (NodeTypeIs(rhs_type, NodeType::kNullOrUndefined,
                 NodeTypeIsVariant::kDefault)) {
    return BuildTestUndetectable(lhs);
  }
  if (NodeTypeIs(lhs_type, NodeType::kDetectableJSReceiver,
                 NodeTypeIsVariant::kDefault) ||
      NodeTypeIs(rhs_type, NodeType::kDetectableJSReceiver,
                 NodeTypeIsVariant::kDefault)) {
    return BuildTaggedEqual(lhs, rhs);
  }

  const bool no_undetectable =
      broker()->dependencies()->DependOnNoUndetectableObjectsProtector();
  if (no_undetectable && (NodeTypeIs(lhs_type, NodeType::kJSReceiver,
                                     NodeTypeIsVariant::kDefault) ||
                          NodeTypeIs(rhs_type, NodeType::kJSReceiver,
                                     NodeTypeIsVariant::kDefault))) {
    return BuildTaggedEqual(lhs, rhs);
  }

  return Select(
      [&](BranchBuilder& builder) {
        return BuildBranchIfReferenceEqual(builder, lhs, rhs);
      },
      [&] { return GetBooleanConstant(true); },
      [&] {
        return Select(
            [&](BranchBuilder& builder) {
              return BuildBranchIfUndefinedOrNull(builder, lhs);
            },
            [&] { return BuildTestUndetectable(rhs); },
            [&]() -> ReduceResult {
              if (no_undetectable) {
                return GetBooleanConstant(false);
              }
              return Select(
                  [&](BranchBuilder& builder) {
                    return BuildBranchIfUndefinedOrNull(builder, rhs);
                  },
                  [&] { return BuildTestUndetectable(lhs); },
                  [&] { return GetBooleanConstant(false); });
            });
      });
}

template <typename BaseT>
bool MaglevReducer<BaseT>::IsNeitherNaNNorZero(ValueNode* node) {
  if (auto constant = TryGetFloat64Constant(node, NodeType::kNumber)) {
    double value = constant->get_scalar();
    // Note that `value != 0` rules out both +0 and -0.
    return !std::isnan(value) && value != 0;
  }
  return false;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildNumberSameValue(ValueNode* lhs,
                                                        ValueNode* rhs) {
  DCHECK_EQ(CheckType(lhs, NodeType::kNumber), CheckTypeResult::kTrue);
  DCHECK_EQ(CheckType(rhs, NodeType::kNumber), CheckTypeResult::kTrue);
  ValueNode* int32_lhs = TryGetInt32(lhs);
  ValueNode* int32_rhs = TryGetInt32(rhs);
  if (int32_lhs != nullptr && int32_rhs != nullptr) {
    return AddNewNodeNoInputConversion<Int32Compare>({int32_lhs, int32_rhs},
                                                     Operation::kEqual);
  }
  // Narrowing a holey float64 to a float64 emits an eager deopt check, so only
  // do that when the call may speculate.
  auto needs_hole_check = [](ValueNode* node) {
    return node->value_representation() == ValueRepresentation::kHoleyFloat64;
  };
  if (!CanSpeculateCall() && (needs_hole_check(lhs) || needs_hole_check(rhs))) {
    return BuildCallBuiltinWithTaggedInputs<Builtin::kSameValue>({lhs, rhs});
  }
  ValueNode* float64_lhs;
  GET_VALUE_OR_ABORT(float64_lhs, GetFloat64(lhs));
  ValueNode* float64_rhs;
  GET_VALUE_OR_ABORT(float64_rhs, GetFloat64(rhs));
  // SameValue and numeric equality disagree only when both sides are NaN, or
  // when one is +0 and the other -0. A side that is neither NaN nor zero rules
  // both out.
  if (IsNeitherNaNNorZero(lhs) || IsNeitherNaNNorZero(rhs)) {
    return AddNewNodeNoInputConversion<Float64Compare>(
        {float64_lhs, float64_rhs}, Operation::kEqual);
  }
  return AddNewNodeNoInputConversion<Float64SameValue>(
      {float64_lhs, float64_rhs});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildSameValue(ValueNode* lhs,
                                                  ValueNode* rhs) {
  // SameValue is reflexive, including for NaN.
  if (lhs == rhs) return GetBooleanConstant(true);

  // Values of disjoint types are never SameValue, with one exception: kSmi and
  // kHeapNumber are disjoint but can hold the same number.
  NodeType lhs_type = GetType(lhs);
  NodeType rhs_type = GetType(rhs);
  if (IsEmptyNodeType(IntersectType(lhs_type, rhs_type)) &&
      !(NodeTypeCanBe(lhs_type, NodeType::kNumber) &&
        NodeTypeCanBe(rhs_type, NodeType::kNumber))) {
    return GetBooleanConstant(false);
  }

  // No value can be SameValue to a JSReceiver, a Symbol or an Oddball without
  // being that very object, so knowing one of the sides is enough here.
  const NodeType kReferenceEqual = UnionType(
      NodeType::kJSReceiver, UnionType(NodeType::kSymbol, NodeType::kOddball));

  if (NodeTypeIs(lhs_type, NodeType::kNumber) &&
      NodeTypeIs(rhs_type, NodeType::kNumber)) {
    return BuildNumberSameValue(lhs, rhs);
  } else if (NodeTypeIs(lhs_type, kReferenceEqual) ||
             NodeTypeIs(rhs_type, kReferenceEqual)) {
    return BuildTaggedEqual(lhs, rhs);
  } else if (NodeTypeIs(lhs_type, NodeType::kString) &&
             NodeTypeIs(rhs_type, NodeType::kString)) {
    return AddNewNode<StringEqual>({lhs, rhs},
                                   StringEqualInputMode::kOnlyStrings);
  }

  return BuildCallBuiltinWithTaggedInputs<Builtin::kSameValue>({lhs, rhs});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceObjectIs(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return BuildSameValue(GetValueOrUndefined(args[0]),
                        GetValueOrUndefined(args[1]));
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckSmi(ValueNode* object) {
  if (object->StaticTypeIs(broker(), NodeType::kSmi)) return object;
  RETURN_IF_DONE(EnsureType(object, NodeType::kSmi, DeoptimizeReason::kSmi));

  // Untagged constants in Smi range don't need runtime checks.
  switch (object->opcode()) {
    case Opcode::kInt32Constant:
      if (Smi::IsValid(object->Cast<Int32Constant>()->value())) return object;
      break;
    case Opcode::kUint32Constant:
      if (Smi::IsValid(object->Cast<Uint32Constant>()->value())) return object;
      break;
    case Opcode::kIntPtrConstant:
      if (Smi::IsValid(object->Cast<IntPtrConstant>()->value())) return object;
      break;
    case Opcode::kFloat64Constant: {
      double value = object->Cast<Float64Constant>()->value().get_scalar();
      if (IsInt32Double(value) && Smi::IsValid(FastD2I(value))) return object;
      break;
    }
    default:
      break;
  }

  switch (object->value_representation()) {
    case ValueRepresentation::kInt32:
      if (!SmiValuesAre32Bits()) {
        AddNewNodeNoInputConversion<CheckInt32IsSmi>({object});
      }
      break;
    case ValueRepresentation::kUint32:
      AddNewNodeNoInputConversion<CheckUint32IsSmi>({object});
      break;
    case ValueRepresentation::kFloat64:
      AddNewNodeNoInputConversion<CheckFloat64IsSmi>({object});
      break;
    case ValueRepresentation::kHoleyFloat64:
      AddNewNodeNoInputConversion<CheckHoleyFloat64IsSmi>({object});
      break;
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      AddNewNodeNoInputConversion<CheckSmi>({object});
      break;
    case ValueRepresentation::kIntPtr:
      AddNewNodeNoInputConversion<CheckIntPtrIsSmi>({object});
      break;
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  return object;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildSmiUntag(ValueNode* node) {
  // This is called when converting inputs in AddNewNode. We might already have
  // an empty type for `node` here. Make sure we don't add unsafe conversion
  // nodes in that case by checking for the empty node type explicitly.
  EnsureTypeResult ensure_res =
      known_node_aspects().EnsureType(broker(), node, NodeType::kSmi);
  if (ensure_res == EnsureTypeResult::kContradiction) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kNotASmi);
  } else if (ensure_res == EnsureTypeResult::kAlreadyHadType) {
    return AddNewNodeNoInputConversion<UnsafeSmiUntag>({node});
  } else {
    return AddNewNodeNoInputConversion<CheckedSmiUntag>({node});
  }
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckString(ValueNode* object) {
  NodeType known_type;
  RETURN_IF_DONE(EnsureType(object, NodeType::kString,
                            DeoptimizeReason::kNotAString, &known_type));
  return AddNewNode<CheckString>({object}, GetCheckType(known_type));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldCheckNotHole(ValueNode* node) {
  if (!node->is_tagged()) return ReduceResult::Done();
  switch (node->IsTheHole()) {
    case Tribool::kTrue:
      return EmitUnconditionalDeopt(DeoptimizeReason::kHole);
    case Tribool::kFalse:
      return ReduceResult::Done();
    case Tribool::kMaybe:
      return MaybeReduceResult::Fail();
  }
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldConvertHoleToUndefined(
    ValueNode* node) {
  if (!node->is_tagged()) return node;
  switch (node->IsTheHole()) {
    case Tribool::kTrue:
      return GetRootConstant(RootIndex::kUndefinedValue);
    case Tribool::kFalse:
      return node;
    case Tribool::kMaybe:
      return MaybeReduceResult::Fail();
  }
  UNREACHABLE();
}

namespace detail {
inline bool CheckConditionIn32(int32_t lhs, int32_t rhs,
                               AssertCondition condition) {
  switch (condition) {
    case AssertCondition::kEqual:
      return lhs == rhs;
    case AssertCondition::kNotEqual:
      return lhs != rhs;
    case AssertCondition::kLessThan:
      return lhs < rhs;
    case AssertCondition::kLessThanEqual:
      return lhs <= rhs;
    case AssertCondition::kGreaterThan:
      return lhs > rhs;
    case AssertCondition::kGreaterThanEqual:
      return lhs >= rhs;
    case AssertCondition::kUnsignedLessThan:
      return static_cast<uint32_t>(lhs) < static_cast<uint32_t>(rhs);
    case AssertCondition::kUnsignedLessThanEqual:
      return static_cast<uint32_t>(lhs) <= static_cast<uint32_t>(rhs);
    case AssertCondition::kUnsignedGreaterThan:
      return static_cast<uint32_t>(lhs) > static_cast<uint32_t>(rhs);
    case AssertCondition::kUnsignedGreaterThanEqual:
      return static_cast<uint32_t>(lhs) >= static_cast<uint32_t>(rhs);
  }
  UNREACHABLE();
}
}  // namespace detail

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::TryBuildCheckInt32Condition(
    ValueNode* lhs, ValueNode* rhs, AssertCondition condition,
    DeoptimizeReason reason) {
  if (auto result = TryFoldInt32Condition(condition, lhs, rhs)) {
    if (result.value()) {
      return ReduceResult::Done();
    }
    return EmitUnconditionalDeopt(reason);
  }
  return AddNewNode<CheckInt32Condition>({lhs, rhs}, condition, reason);
}

template <typename BaseT>
compiler::OptionalObjectRef MaglevReducer<BaseT>::TryFoldLoadConstantDataField(
    compiler::JSObjectRef holder,
    compiler::PropertyAccessInfo const& access_info) {
  DCHECK(!access_info.field_representation().IsDouble());
  compiler::OptionalObjectRef constant = holder.GetOwnFastConstantDataProperty(
      broker(), access_info.field_representation(), access_info.field_index(),
      broker()->dependencies());
  CHECK_IMPLIES(constant.has_value(), !constant->IsAnyHole());
  return constant;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildNumberOrOddballToFloat64(
    ValueNode* node, NodeType assumed_input_type) {
  NodeType old_type;
  EnsureTypeResult ensure_res = known_node_aspects().EnsureType(
      broker(), node, assumed_input_type, &old_type);
  if (ensure_res == EnsureTypeResult::kContradiction) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
  }
  bool needs_check = ensure_res != EnsureTypeResult::kAlreadyHadType;
  DCHECK_IMPLIES(!needs_check, old_type != NodeType::kSmi);
  if (NodeTypeIs(assumed_input_type, NodeType::kNumber)) {
    if (needs_check) return AddNewNode<CheckedNumberToFloat64>({node});
    return AddNewNode<UnsafeNumberToFloat64>({node});
  }
  if (needs_check) {
    return AddNewNode<CheckedNumberOrOddballToFloat64>({node},
                                                       assumed_input_type);
  }
  return AddNewNode<UnsafeNumberOrOddballToFloat64>({node}, assumed_input_type);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildNumberOrOddballToHoleyFloat64(
    ValueNode* node, NodeType assumed_input_type) {
  DCHECK(NodeTypeIs(NodeType::kNumber, assumed_input_type));
  DCHECK(!NodeTypeIs(assumed_input_type, NodeType::kNumber));
  EnsureTypeResult ensure_res =
      known_node_aspects().EnsureType(broker(), node, assumed_input_type);
  if (ensure_res == EnsureTypeResult::kContradiction) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kWrongValue);
  }
  if (ensure_res == EnsureTypeResult::kAlreadyHadType) {
    return AddNewNode<UnsafeNumberOrOddballToHoleyFloat64>({node},
                                                           assumed_input_type);
  }
  return AddNewNode<CheckedNumberOrOddballToHoleyFloat64>({node},
                                                          assumed_input_type);
}

template <typename BaseT>
template <Builtin kBuiltin>
void MaglevReducer<BaseT>::SetCallBuiltinFeedback(
    CallBuiltin* call_builtin, compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  call_builtin->set_feedback(feedback, slot_type);
#ifdef DEBUG
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  int slot_index = call_builtin->InputCountWithoutContext();
  int vector_index = slot_index + 1;
  DCHECK_EQ(slot_index, Descriptor::kSlot);
  // TODO(victorgomes): Rename all kFeedbackVector parameters in the builtins
  // to kVector.
  DCHECK_EQ(vector_index, Descriptor::kVector);
#endif  // DEBUG
}

template <typename BaseT>
template <Builtin kBuiltin>
ReduceResult MaglevReducer<BaseT>::BuildCallBuiltinWithTaggedInputs(
    std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  static_assert(!Descriptor::HasContextParameter());
  return AddNewNode<CallBuiltin>(
      inputs.size(),
      [&](CallBuiltin* call_builtin) {
        int arg_index = 0;
        for (auto* input : inputs) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(input));
          call_builtin->set_arg(arg_index++, tagged_arg);
        }
        return ReduceResult::Done();
      },
      kBuiltin);
}

template <typename BaseT>
template <Builtin kBuiltin>
ReduceResult MaglevReducer<BaseT>::BuildCallBuiltinWithTaggedInputs(
    ValueNode* context, std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  static_assert(Descriptor::HasContextParameter());
  return AddNewNode<CallBuiltin>(
      inputs.size() + 1,
      [&](CallBuiltin* call_builtin) {
        int arg_index = 0;
        for (auto* input : inputs) {
          ValueNode* tagged_arg;
          GET_VALUE_OR_ABORT(tagged_arg, GetTaggedValue(input));
          call_builtin->set_arg(arg_index++, tagged_arg);
        }
        return ReduceResult::Done();
      },
      kBuiltin, context);
}

template <typename BaseT>
template <Builtin kBuiltin>
ReduceResult MaglevReducer<BaseT>::BuildCallBuiltinWithTaggedInputs(
    std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  ReduceResult result = BuildCallBuiltinWithTaggedInputs<kBuiltin>(inputs);
  RETURN_IF_ABORT(result);
  SetCallBuiltinFeedback<kBuiltin>(result.value()->Cast<CallBuiltin>(),
                                   feedback, slot_type);
  return result;
}

template <typename BaseT>
template <Builtin kBuiltin>
ReduceResult MaglevReducer<BaseT>::BuildCallBuiltinWithTaggedInputs(
    ValueNode* context, std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  ReduceResult result =
      BuildCallBuiltinWithTaggedInputs<kBuiltin>(context, inputs);
  RETURN_IF_ABORT(result);
  SetCallBuiltinFeedback<kBuiltin>(result.value()->Cast<CallBuiltin>(),
                                   feedback, slot_type);
  return result;
}

template <typename BaseT>
template <Builtin kBuiltin>
CallBuiltin* MaglevReducer<BaseT>::BuildCallBuiltin(
    std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  static_assert(!Descriptor::HasContextParameter());
  ReduceResult result = AddNewNode<CallBuiltin>(
      inputs.size(),
      [&](CallBuiltin* call_builtin) {
        int arg_index = 0;
        for (auto* input : inputs) {
          call_builtin->set_arg(arg_index++, input);
        }
        return ReduceResult::Done();
      },
      kBuiltin);
  CHECK(result.IsDoneWithValue());
  return result.value()->template Cast<CallBuiltin>();
}

template <typename BaseT>
template <Builtin kBuiltin>
CallBuiltin* MaglevReducer<BaseT>::BuildCallBuiltin(
    ValueNode* context, std::initializer_list<ValueNode*> inputs) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;
  static_assert(Descriptor::HasContextParameter());
  ReduceResult result = AddNewNode<CallBuiltin>(
      inputs.size() + 1,
      [&](CallBuiltin* call_builtin) {
        int arg_index = 0;
        for (auto* input : inputs) {
          call_builtin->set_arg(arg_index++, input);
        }
        return ReduceResult::Done();
      },
      kBuiltin, context);
  CHECK(result.IsDoneWithValue());
  return result.value()->template Cast<CallBuiltin>();
}

template <typename BaseT>
template <Builtin kBuiltin>
CallBuiltin* MaglevReducer<BaseT>::BuildCallBuiltin(
    std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  CallBuiltin* call_builtin = BuildCallBuiltin<kBuiltin>(inputs);
  SetCallBuiltinFeedback<kBuiltin>(call_builtin, feedback, slot_type);
  return call_builtin;
}

template <typename BaseT>
template <Builtin kBuiltin>
CallBuiltin* MaglevReducer<BaseT>::BuildCallBuiltin(
    ValueNode* context, std::initializer_list<ValueNode*> inputs,
    compiler::FeedbackSource const& feedback,
    CallBuiltin::FeedbackSlotType slot_type) {
  CallBuiltin* call_builtin = BuildCallBuiltin<kBuiltin>(context, inputs);
  SetCallBuiltinFeedback<kBuiltin>(call_builtin, feedback, slot_type);
  return call_builtin;
}

#if V8_ENABLE_WEBASSEMBLY
// When calling a JS-to-Wasm wrapper and Turbolev Wasm inlining is enabled,
// callers wrap all arguments with ProcessWasmArgument. This identity node
// carries an eager deopt frame state (the pre-call checkpoint) so that when
// the wrapper is later inlined by Turbolev, the conversion builtins can
// never lazily-deoptimize with a JSReceiver triggering valueOf
// (crbug.com/493307329). We wrap all args here (Maglev doesn't know the wasm
// signature); the reducer only uses the frame state for numeric params.
template <typename BaseT>
bool MaglevReducer<BaseT>::CanInlineJSToWasmWrapper(
    JSDispatchHandle dispatch_handle) {
  if (!is_turbolev()) return false;
  if (!v8_flags.wasm_in_js_inlining_wrapper) return false;
  // The Code installed in the dispatch table for a Wasm exported function can
  // be either:
  //  - The generic kJSToWasmWrapper builtin (used before a per-signature
  //    wrapper has been compiled), or
  //  - A jitted per-signature wrapper (CodeKind::JS_TO_WASM_FUNCTION).
  // Checking CodeKind alone is not sufficient because e.g.
  // Builtin::kWasmPromising also has CodeKind::BUILTIN and carries
  // WasmExportedFunctionData on its SharedFunctionInfo.
  Tagged<Code> code =
      local_isolate()->js_dispatch_table().GetCode(dispatch_handle);
  return code->builtin_id() == Builtin::kJSToWasmWrapper ||
         code->kind() == CodeKind::JS_TO_WASM_FUNCTION;
}
#endif  // V8_ENABLE_WEBASSEMBLY

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCallKnownJSFunction(
    JSDispatchHandle dispatch_handle, compiler::SharedFunctionInfoRef shared,
    ValueNode* tagged_function, ValueNode* tagged_context,
    ValueNode* tagged_receiver, ValueNode* tagged_new_target, int arg_count,
    base::FunctionRef<ReduceResult(int)> get_arg,
    compiler::FeedbackSource const& feedback_source) {
#if V8_ENABLE_WEBASSEMBLY
  const bool can_inline_js_to_wasm_wrapper =
      CanInlineJSToWasmWrapper(dispatch_handle);
#else
  const bool can_inline_js_to_wasm_wrapper = false;
#endif  // V8_ENABLE_WEBASSEMBLY

  size_t input_count = arg_count + CallKnownJSFunction::kFixedInputCount;
  return AddNewNode<CallKnownJSFunction>(
      input_count,
      [&](CallKnownJSFunction* call) {
        for (int i = 0; i < arg_count; i++) {
          ValueNode* arg;
          GET_VALUE_OR_ABORT(arg, get_arg(i));
#if V8_ENABLE_WEBASSEMBLY
          if (can_inline_js_to_wasm_wrapper) {
            GET_VALUE_OR_ABORT(arg, AddNewNode<ProcessWasmArgument>({arg}));
          }
#endif  // V8_ENABLE_WEBASSEMBLY
          call->set_arg(i, arg);
        }
        return ReduceResult::Done();
      },
      dispatch_handle, shared, tagged_function, tagged_context, tagged_receiver,
      tagged_new_target, feedback_source, can_inline_js_to_wasm_wrapper);
}

template <typename BaseT>
compiler::OptionalStringRef MaglevReducer<BaseT>::GetStringFromInt32(
    int32_t value) {
  switch (value) {
    case 0:
      return broker()->zero_string();
    case 1:
      return broker()->one_string();
    case 2:
      return broker()->two_string();
    case 3:
      return broker()->three_string();
    case 4:
      return broker()->four_string();
    case 5:
      return broker()->five_string();
    case 6:
      return broker()->six_string();
    case 7:
      return broker()->seven_string();
    case 8:
      return broker()->eight_string();
    case 9:
      return broker()->nine_string();
    // TODO(victorgomes): Should we embed the string instead?
    default:
      return {};
  }
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldNumberToString(
    ValueNode* value) {
  if (auto cst_value = TryGetInt32Constant(value)) {
    if (auto cst_string = GetStringFromInt32(*cst_value)) {
      return GetConstant(*cst_string);
    }
  }
  return {};
}

template <typename BaseT>
ValueNode* MaglevReducer<BaseT>::GetNumberConstant(double constant) {
  if (IsSmiDouble(constant)) {
    return GetInt32Constant(FastD2I(constant));
  }
  return GetFloat64Constant(constant);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckedSmiSizedInt32(ValueNode* input) {
  if (auto cst = TryGetInt32Constant(input)) {
    if (Smi::IsValid(cst.value())) {
      return ReduceResult::Done();
    }
    // TODO(victorgomes): Emit deopt.
  }
  if (input->Is<CheckedSmiUntag>()) {
    // Smi-ness is already checked!
    return input;
  }
  return AddNewNode<CheckedSmiSizedInt32>({input});
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32UnaryOperation(
    ValueNode* node) {
  auto cst = TryGetInt32Constant(node);
  if (!cst.has_value()) return {};
  switch (kOperation) {
    case Operation::kBitwiseNot:
      return GetInt32Constant(~cst.value());
    case Operation::kIncrement:
      if (cst.value() < INT32_MAX) {
        return GetInt32Constant(cst.value() + 1);
      }
      return {};
    case Operation::kDecrement:
      if (cst.value() > INT32_MIN) {
        return GetInt32Constant(cst.value() - 1);
      }
      return {};
    case Operation::kNegate:
      if (cst.value() == 0) {
        // Deopt since -0 is not representable as Int32.
        return EmitUnconditionalDeopt(DeoptimizeReason::kMinusZero);
      }
      if (cst.value() != INT32_MIN) {
        return GetInt32Constant(-cst.value());
      }
      return {};
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32BinaryOperation(
    ValueNode* left, ValueNode* right) {
  auto cst_right = TryGetInt32Constant(right);
  if (!cst_right.has_value()) return {};
  return TryFoldInt32BinaryOperation<kOperation>(left, cst_right.value());
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32BinaryOperation(
    ValueNode* left, int32_t cst_right) {
  if (auto cst_left = TryGetInt32Constant(left)) {
    return TryFoldInt32BinaryOperation<kOperation>(cst_left.value(), cst_right);
  }
  if (cst_right == Int32Identity<kOperation>()) {
    if (v8_flags.maglev_truncation && IsBitwiseBinaryOperation<kOperation>() &&
        IsTruncatableInt32WithOverflow(left->opcode())) {
      // Don't fold the |0 in (a + b)|0 and similar expressions, so that we can
      // track whether removing the overflow checking from the "a + b" operation
      // is fine. This requires differentiating between the users of the "a + b"
      // node and the users of the "(a + b)|0" node.

      // TODO(marja): To support Int32DivideWithOverflow, we need to be able to
      // reason about ranges.
      return {};
    }

    // Deopt if {left} is not an Int32.
    return EnsureInt32(left);
  }
  // TODO(v8:7700): Add more peephole cases.
  switch (kOperation) {
    case Operation::kAdd:
      // x + 1 => x++
      if (cst_right == 1) {
        return AddNewNode<Int32IncrementWithOverflow>({left});
      }
      return {};
    case Operation::kSubtract:
      // x - 1 => x--
      if (cst_right == 1) {
        return AddNewNode<Int32DecrementWithOverflow>({left});
      }
      return {};
    case Operation::kMultiply:
      // x * 0 = 0
      if (cst_right == 0) {
        RETURN_IF_ABORT(AddNewNode<CheckInt32Condition>(
            {left, GetInt32Constant(0)}, AssertCondition::kGreaterThanEqual,
            DeoptimizeReason::kMinusZero));
        return GetInt32Constant(0);
      }
      return {};
    case Operation::kDivide:
      if (cst_right < 0) {
        // Deopt if division would result in -0.
        RETURN_IF_ABORT(AddNewNode<CheckInt32Condition>(
            {left, GetInt32Constant(0)}, AssertCondition::kNotEqual,
            DeoptimizeReason::kMinusZero));
        if (cst_right == -1) {
          return AddNewNode<Int32SubtractWithOverflow>(
              {GetInt32Constant(0), left});
        }
      }
      if (uint32_t abs_divisor = Abs(cst_right);
          base::bits::IsPowerOfTwo(abs_divisor)) {
        // The shift is exact if clearing the low bits leaves {left} unchanged.
        // Compare against {left} to give it a non-truncating use. Otherwise
        // the truncation pass could drop an overflow check on the dividend.
        int32_t mask = ~static_cast<int32_t>(abs_divisor - 1);
        ValueNode* masked;
        GET_VALUE_OR_ABORT(masked, AddNewNode<Int32BitwiseAnd>(
                                       {left, GetInt32Constant(mask)}));
        RETURN_IF_ABORT(AddNewNode<CheckInt32Condition>(
            {left, masked}, AssertCondition::kEqual,
            DeoptimizeReason::kNotInt32));

        int shift = base::bits::WhichPowerOfTwo(abs_divisor);
        ValueNode* quotient;
        GET_VALUE_OR_ABORT(quotient, AddNewNode<Int32ShiftRight>(
                                         {left, GetInt32Constant(shift)}));
        if (cst_right > 0) return quotient;
        // Since -1 was handled above, negating the quotient cannot overflow.
        return AddNewNode<Int32Subtract>({GetInt32Constant(0), quotient});
      }
      if (cst_right != 0) {
        // x / n = x reciprocal_int_mult(x, n)
        base::MagicNumbersForDivision<int32_t> magic =
            base::SignedDivisionByConstant(cst_right);
        ValueNode* quot;
        GET_VALUE_OR_ABORT(quot,
                           AddNewNode<Int32MultiplyOverflownBits>(
                               {left, GetInt32Constant(magic.multiplier)}));
        if (cst_right > 0 && magic.multiplier < 0) {
          GET_VALUE_OR_ABORT(quot, AddNewNode<Int32Add>({quot, left}));
        } else if (cst_right < 0 && magic.multiplier > 0) {
          GET_VALUE_OR_ABORT(quot, AddNewNode<Int32Subtract>({quot, left}));
        }
        ValueNode* sign_bit;
        GET_VALUE_OR_ABORT(
            sign_bit, AddNewNode<Int32ShiftRightLogical>(
                          {cst_right > 0 ? left : quot, GetInt32Constant(31)}));
        ValueNode* shifted_quot;
        GET_VALUE_OR_ABORT(
            shifted_quot,
            AddNewNode<Int32ShiftRight>({quot, GetInt32Constant(magic.shift)}));
        // TODO(victorgomes): This should actually be NodeType::kInt32, but we
        // don't have it. The idea here is that the value is either 0 or 1, so
        // we can cast Uint32 to Int32 without a check.
        RETURN_IF_ABORT(RecordType(sign_bit, NodeType::kSmi));
        ValueNode* result;
        GET_VALUE_OR_ABORT(result,
                           AddNewNode<Int32Add>({shifted_quot, sign_bit}));
        ValueNode* mult;
        GET_VALUE_OR_ABORT(mult, AddNewNode<Int32Multiply>(
                                     {result, GetInt32Constant(cst_right)}));
        RETURN_IF_ABORT(AddNewNode<CheckInt32Condition>(
            {left, mult}, AssertCondition::kEqual,
            DeoptimizeReason::kNotInt32));
        return result;
      }
      return {};
    case Operation::kBitwiseAnd:
      // x & 0 = 0
      if (cst_right == 0) {
        RETURN_IF_ABORT(EnsureInt32(left));
        return GetInt32Constant(0);
      }
      return {};
    case Operation::kBitwiseOr:
      // x | -1 = -1
      if (cst_right == -1) {
        RETURN_IF_ABORT(EnsureInt32(left));
        return GetInt32Constant(-1);
      }
      return {};
    default:
      return {};
  }
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32BinaryOperation(
    int32_t cst_left, int32_t cst_right) {
  int32_t result;
  switch (kOperation) {
    case Operation::kAdd:
      if (base::bits::SignedAddOverflow32(cst_left, cst_right, &result)) {
        return {};
      }
      return GetInt32Constant(result);
    case Operation::kSubtract:
      if (base::bits::SignedSubOverflow32(cst_left, cst_right, &result)) {
        return {};
      }
      return GetInt32Constant(result);
    case Operation::kMultiply:
      if (base::bits::SignedMulOverflow32(cst_left, cst_right, &result)) {
        return {};
      }
      if (result == 0 && (cst_left < 0 || cst_right < 0)) {
        // Deopt since -0 is not representable as Int32.
        return EmitUnconditionalDeopt(DeoptimizeReason::kMinusZero);
      }
      return GetInt32Constant(result);
    case Operation::kModulus:
      // TODO(v8:7700): Constant fold mod.
      return {};
    case Operation::kDivide:
      if (cst_right == 0) return {};
      if (cst_left == kMinInt && cst_right == -1) return {};
      if (cst_left == 0 && cst_right < 0) {
        // Deopt since -0 is not representable as Int32.
        return EmitUnconditionalDeopt(DeoptimizeReason::kMinusZero);
      }
      if (cst_left % cst_right != 0) return {};
      return GetInt32Constant(cst_left / cst_right);
    case Operation::kBitwiseAnd:
      return GetInt32Constant(cst_left & cst_right);
    case Operation::kBitwiseOr:
      return GetInt32Constant(cst_left | cst_right);
    case Operation::kBitwiseXor:
      return GetInt32Constant(cst_left ^ cst_right);
    case Operation::kShiftLeft:
      return GetInt32Constant(cst_left
                              << (static_cast<uint32_t>(cst_right) % 32));
    case Operation::kShiftRight:
      return GetInt32Constant(cst_left >>
                              (static_cast<uint32_t>(cst_right) % 32));
    case Operation::kShiftRightLogical:
      return GetUint32Constant(static_cast<uint32_t>(cst_left) >>
                               (static_cast<uint32_t>(cst_right) % 32));
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldInt32CompareOperation(
    Operation op, ValueNode* left, ValueNode* right) {
  if (op == Operation::kEqual || op == Operation::kStrictEqual) {
    if (left == right) {
      return true;
    }
  }
  if (auto cst_right = TryGetInt32Constant(right)) {
    return TryFoldInt32CompareOperation(op, left, cst_right.value());
  }
  return {};
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldInt32CompareOperation(
    Operation op, ValueNode* left, int32_t cst_right) {
  if (auto cst_left = TryGetInt32Constant(left)) {
    return TryFoldInt32CompareOperation(op, cst_left.value(), cst_right);
  }
  return {};
}

template <typename BaseT>
bool MaglevReducer<BaseT>::TryFoldInt32CompareOperation(Operation op,
                                                        int32_t left,
                                                        int32_t right) {
  switch (op) {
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
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldInt32Condition(
    AssertCondition condition, ValueNode* left, ValueNode* right) {
  if (left == right) {
    switch (condition) {
      case AssertCondition::kEqual:
      case AssertCondition::kLessThanEqual:
      case AssertCondition::kGreaterThanEqual:
      case AssertCondition::kUnsignedLessThanEqual:
      case AssertCondition::kUnsignedGreaterThanEqual:
        return true;
      case AssertCondition::kNotEqual:
      case AssertCondition::kLessThan:
      case AssertCondition::kGreaterThan:
      case AssertCondition::kUnsignedLessThan:
      case AssertCondition::kUnsignedGreaterThan:
        return false;
    }
  }
  const auto lhs_const = TryGetInt32Constant(left);
  const auto rhs_const = TryGetInt32Constant(right);
  if (lhs_const.has_value() && rhs_const.has_value()) {
    return detail::CheckConditionIn32(lhs_const.value(), rhs_const.value(),
                                      condition);
  }
  return {};
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldUint32CompareOperation(
    Operation op, ValueNode* left, ValueNode* right) {
  if (auto cst_left = TryGetUint32Constant(left)) {
    if (auto cst_right = TryGetUint32Constant(right)) {
      return TryFoldUint32CompareOperation(op, cst_left.value(),
                                           cst_right.value());
    }
  }
  return {};
}

template <typename BaseT>
bool MaglevReducer<BaseT>::TryFoldUint32CompareOperation(Operation op,
                                                         uint32_t left,
                                                         uint32_t right) {
  switch (op) {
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
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldFloat64CompareOperation(
    Operation op, ValueNode* left, ValueNode* right) {
  if (auto cst_right =
          TryGetFloat64Constant(right, NodeType::kNumberOrOddball)) {
    return TryFoldFloat64CompareOperation(op, left, cst_right->get_scalar());
  }
  return {};
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldFloat64CompareOperation(
    Operation op, ValueNode* left, double cst_right) {
  if (auto cst_left = TryGetFloat64Constant(left, NodeType::kNumberOrOddball)) {
    return TryFoldFloat64CompareOperation(op, cst_left->get_scalar(),
                                          cst_right);
  }
  return {};
}

template <typename BaseT>
bool MaglevReducer<BaseT>::TryFoldFloat64CompareOperation(Operation op,
                                                          double left,
                                                          double right) {
  switch (op) {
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
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64UnaryOperationForToNumber(
    NodeType assumed_input_type, ValueNode* value) {
  auto cst = TryGetFloat64Constant(value, assumed_input_type);
  if (!cst.has_value()) return {};
  const double scalar = cst->get_scalar();
  switch (kOperation) {
    case Operation::kNegate:
      return GetNumberConstant(-scalar);
    case Operation::kIncrement:
      return GetNumberConstant(scalar + 1);
    case Operation::kDecrement:
      return GetNumberConstant(scalar - 1);
    default:
      UNREACHABLE();
  }
}

namespace details {
inline bool Float64Equal(std::optional<double> left,
                         std::optional<double> right) {
  if (!left.has_value() || !right.has_value()) return false;
  // This is basically `==` but it returns false for mismatching +0.0/-0.0 and
  // it returns true for NaN.
  return base::bit_cast<uint64_t>(*left) == base::bit_cast<uint64_t>(*right) ||
         (std::isnan(*left) && std::isnan(*right));
}
}  // namespace details

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult
MaglevReducer<BaseT>::TryFoldFloat64BinaryOperationForToNumber(
    NodeType assumed_input_type, ValueNode* left, ValueNode* right) {
  auto cst_right = TryGetFloat64Constant(right, assumed_input_type);
  if (!cst_right.has_value()) return {};
  return TryFoldFloat64BinaryOperationForToNumber<kOperation>(
      assumed_input_type, left, cst_right->get_scalar());
}

template <typename BaseT>
template <Operation kOperation>
MaybeReduceResult
MaglevReducer<BaseT>::TryFoldFloat64BinaryOperationForToNumber(
    NodeType assumed_input_type, ValueNode* left, double cst_right) {
  auto cst_left = TryGetFloat64Constant(left, assumed_input_type);
  if (!cst_left.has_value()) {
    if (details::Float64Equal(cst_right, Float64Identity<kOperation>())) {
      // This needs to return a Float64.
      if (left->is_holey_float64()) {
        // However we can treat Undefineds (Holes) as NaNs.
        left = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({left});
      } else {
        GET_VALUE_OR_ABORT(left, GetFloat64(left));
      }
      return left;
    }
    if (kOperation == Operation::kExponentiate && cst_right == 2.0) {
      return AddNewNode<Float64Multiply>({left, left});
    }
    // TODO(dmercadier): Consider more strength reductions like x * 2 ==> x + x.
    // See REDUCE(FloatBinop) in machine-optimization-reducer.h.
    return {};
  }
  const double left_scalar = cst_left->get_scalar();
  switch (kOperation) {
    case Operation::kAdd:
      return GetNumberConstant(left_scalar + cst_right);
    case Operation::kSubtract:
      return GetNumberConstant(left_scalar - cst_right);
    case Operation::kMultiply:
      return GetNumberConstant(left_scalar * cst_right);
    case Operation::kDivide:
      return GetNumberConstant(left_scalar / cst_right);
    case Operation::kModulus:
      // TODO(v8:7700): Constant fold mod.
      return {};
    case Operation::kExponentiate:
      return GetNumberConstant(math::pow(left_scalar, cst_right));
    default:
      UNREACHABLE();
  }
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32Min(ValueNode* lhs,
                                                        ValueNode* rhs) {
  DCHECK(ValueRepresentationIs(lhs->value_representation(),
                               ValueRepresentation::kInt32));
  DCHECK(ValueRepresentationIs(rhs->value_representation(),
                               ValueRepresentation::kInt32));
  if (lhs == rhs) return lhs;

  std::optional<int32_t> lhs_const = TryGetInt32Constant(lhs);
  std::optional<int32_t> rhs_const = TryGetInt32Constant(rhs);
  if (lhs_const && rhs_const) {
    return GetInt32Constant(std::min(*lhs_const, *rhs_const));
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32Max(ValueNode* lhs,
                                                        ValueNode* rhs) {
  DCHECK(ValueRepresentationIs(lhs->value_representation(),
                               ValueRepresentation::kInt32));
  DCHECK(ValueRepresentationIs(rhs->value_representation(),
                               ValueRepresentation::kInt32));
  if (lhs == rhs) return lhs;

  std::optional<int32_t> lhs_const = TryGetInt32Constant(lhs);
  std::optional<int32_t> rhs_const = TryGetInt32Constant(rhs);
  if (lhs_const && rhs_const) {
    return GetInt32Constant(std::max(*lhs_const, *rhs_const));
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64Min(ValueNode* lhs,
                                                          ValueNode* rhs) {
  // lhs and rhs need to be already converted to Float64. Otherwise
  // equality checking is not valid.
  DCHECK(ValueRepresentationIs(lhs->value_representation(),
                               ValueRepresentation::kFloat64));
  DCHECK(ValueRepresentationIs(rhs->value_representation(),
                               ValueRepresentation::kFloat64));
  if (lhs == rhs) {
    return lhs;
  }

  std::optional<Float64> lhs_const =
      TryGetFloat64Constant(lhs, NodeType::kNumberOrOddball);
  if (!lhs_const) return {};
  std::optional<Float64> rhs_const =
      TryGetFloat64Constant(rhs, NodeType::kNumberOrOddball);
  if (!rhs_const) return {};

  const double lhs_scalar = lhs_const->get_scalar();
  const double rhs_scalar = rhs_const->get_scalar();
  if (std::isnan(lhs_scalar) || std::isnan(rhs_scalar)) {
    return GetFloat64Constant(std::numeric_limits<double>::quiet_NaN());
  }
  if (lhs_scalar == 0 && rhs_scalar == 0) {
    // Handle -0 vs 0.
    if (std::signbit(lhs_scalar)) {
      return GetFloat64Constant(lhs_scalar);
    }
    return GetFloat64Constant(rhs_scalar);
  }
  if (lhs_scalar <= rhs_scalar) {
    return GetFloat64Constant(lhs_scalar);
  }
  return GetFloat64Constant(rhs_scalar);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64Max(ValueNode* lhs,
                                                          ValueNode* rhs) {
  // lhs and rhs need to be already converted to HoleyFloat64. Otherwise
  // equality checking is not valid.
  DCHECK(ValueRepresentationIs(lhs->value_representation(),
                               ValueRepresentation::kFloat64));
  DCHECK(ValueRepresentationIs(rhs->value_representation(),
                               ValueRepresentation::kFloat64));
  if (lhs == rhs) {
    return lhs;
  }

  std::optional<Float64> lhs_const =
      TryGetFloat64Constant(lhs, NodeType::kNumberOrOddball);
  if (!lhs_const) return {};

  std::optional<Float64> rhs_const =
      TryGetFloat64Constant(rhs, NodeType::kNumberOrOddball);
  if (!rhs_const) return {};

  const double lhs_scalar = lhs_const->get_scalar();
  const double rhs_scalar = rhs_const->get_scalar();
  if (std::isnan(lhs_scalar) || std::isnan(rhs_scalar)) {
    return GetFloat64Constant(std::numeric_limits<double>::quiet_NaN());
  }
  if (lhs_scalar == 0 && rhs_scalar == 0) {
    // Handle -0 vs 0.
    if (std::signbit(lhs_scalar)) {
      return GetFloat64Constant(rhs_scalar);
    }
    return GetFloat64Constant(lhs_scalar);
  }
  if (lhs_scalar >= rhs_scalar) {
    return GetFloat64Constant(lhs_scalar);
  }
  return GetFloat64Constant(rhs_scalar);
}

#define IEEE_754_FUNCTION_MAPPER(V) \
  V(Acos, base::ieee754::acos)      \
  V(Acosh, base::ieee754::acosh)    \
  V(Asin, base::ieee754::asin)      \
  V(Asinh, base::ieee754::asinh)    \
  V(Atan, base::ieee754::atan)      \
  V(Atanh, base::ieee754::atanh)    \
  V(Cbrt, base::ieee754::cbrt)      \
  V(Cos, base::ieee754::cos)        \
  V(Cosh, base::ieee754::cosh)      \
  V(Exp, base::ieee754::exp)        \
  V(Expm1, base::ieee754::expm1)    \
  V(Log, base::ieee754::log)        \
  V(Log1p, base::ieee754::log1p)    \
  V(Log10, base::ieee754::log10)    \
  V(Log2, base::ieee754::log2)      \
  V(Sin, base::ieee754::sin)        \
  V(Sinh, base::ieee754::sinh)      \
  V(Tan, base::ieee754::tan)        \
  V(Tanh, base::ieee754::tanh)

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64RoundToFloat32(
    ValueNode* input) {
  if (input->Is<Float64RoundToFloat32>()) return input;
  if (auto cst = TryGetFloat64Constant(input, NodeType::kNumberOrOddball)) {
    return GetFloat64Constant(DoubleToFloat32_NoInline(cst->get_scalar()));
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64Ieee754Unary(
    Float64Ieee754Unary::Ieee754Function ieee_function, ValueNode* input) {
  if (auto cst = TryGetFloat64Constant(input, NodeType::kNumberOrOddball)) {
    double value = cst.value().get_scalar();
    double result;
    switch (ieee_function) {
#define CASE(Name, Func)                              \
  case Float64Ieee754Unary::Ieee754Function::k##Name: \
    result = Func(value);                             \
    break;
      IEEE_754_FUNCTION_MAPPER(CASE)
#undef CASE
    }
    return GetFloat64Constant(result);
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64Ieee754Binary(
    Float64Ieee754Binary::Ieee754Function ieee_function, ValueNode* left,
    ValueNode* right) {
  if (auto lhs = TryGetFloat64Constant(left, NodeType::kNumberOrOddball)) {
    if (auto rhs = TryGetFloat64Constant(right, NodeType::kNumberOrOddball)) {
      double lhs_val = lhs.value().get_scalar();
      double rhs_val = rhs.value().get_scalar();
      double result;
      switch (ieee_function) {
        case Float64Ieee754Binary::Ieee754Function::kAtan2:
          result = base::ieee754::atan2(lhs_val, rhs_val);
          break;
        case Float64Ieee754Binary::Ieee754Function::kPower:
          result = math::pow(lhs_val, rhs_val);
          break;
      }
      return GetFloat64Constant(result);
    }
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldInt32CountLeadingZeros(
    ValueNode* input) {
  if (auto cst = TryGetInt32Constant(input)) {
    return GetInt32Constant(base::bits::CountLeadingZeros32(cst.value()));
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldFloat64CountLeadingZeros(
    ValueNode* input) {
  if (auto cst = TryGetFloat64Constant(input, NodeType::kNumberOrOddball)) {
    uint32_t value = DoubleToUint32(cst.value().get_scalar());
    return GetInt32Constant(base::bits::CountLeadingZeros32(value));
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldLogicalNot(ValueNode* input) {
  if (IsConstantNode(input->opcode())) {
    std::optional<bool> cst = FromConstantToBool(local_isolate(), input);
    if (!cst.has_value()) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    return GetBooleanConstant(!*cst);
  }

  if (auto c = TryGetConstantAlternative(input)) {
    return TryFoldLogicalNot(*c);
  }

  if (auto* is_nan = input->TryCast<Float64IsNan>()) {
    return AddNewNodeNoInputConversion<Float64IsNan>(
        {is_nan->ValueInput().node()}, !is_nan->flip());
  }

  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldTestTypeOf(
    ValueNode* value, interpreter::TestTypeOfFlags::LiteralFlag literal) {
  const auto node_type = GetType(value);
  if (node_type == NodeType::kNone) {
    return BuildAbort(AbortReason::kUnreachable);
  }

  const auto check_type = [&](NodeType match_type,
                              NodeType can_be_type) -> MaybeReduceResult {
    if (NodeTypeIs(node_type, match_type)) {
      return GetBooleanConstant(true);
    }
    if (!NodeTypeCanBe(node_type, can_be_type)) {
      return GetBooleanConstant(false);
    }
    return MaybeReduceResult::Fail();
  };

  using LiteralFlag = interpreter::TestTypeOfFlags::LiteralFlag;
  switch (literal) {
    case LiteralFlag::kNumber:
      return check_type(NodeType::kNumber, NodeType::kNumber);
    case LiteralFlag::kString:
      return check_type(NodeType::kString, NodeType::kString);
    case LiteralFlag::kSymbol:
      return check_type(NodeType::kSymbol, NodeType::kSymbol);
    case LiteralFlag::kBoolean:
      return check_type(NodeType::kBoolean, NodeType::kBoolean);
    case LiteralFlag::kBigInt:
      return check_type(NodeType::kBigInt, NodeType::kBigInt);

    case LiteralFlag::kUndefined:
      return check_type(NodeType::kUndefined,
                        UnionType(NodeType::kUndefined, NodeType::kJSReceiver));

    case LiteralFlag::kFunction:
      return check_type(NodeType::kJSFunction, NodeType::kCallable);

    case LiteralFlag::kObject: {
      constexpr NodeType kObjectTypes = UnionType(
          NodeType::kNull,
          UnionType(NodeType::kJSArray, UnionType(NodeType::kStringWrapper,
                                                  NodeType::kJSDataView)));
      if (NodeTypeIs(node_type, kObjectTypes)) {
        return GetBooleanConstant(true);
      }
      if (!NodeTypeCanBe(node_type,
                         UnionType(NodeType::kJSReceiver, NodeType::kNull)) ||
          NodeTypeIs(node_type, NodeType::kCallable)) {
        return GetBooleanConstant(false);
      }
      return {};
    }

    case LiteralFlag::kOther:
      return GetBooleanConstant(false);
  }

  UNREACHABLE();
}

template <typename BaseT>
bool MaglevReducer<BaseT>::IsTdzHoleConstant(ValueNode* node) {
  if (node != nullptr) {
    if (compiler::OptionalHeapObjectRef maybe_constant =
            TryGetConstant<HeapObject>(node)) {
      return maybe_constant->IsTdzHole();
    }
  }
  return false;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetConvertReceiver(
    compiler::SharedFunctionInfoRef shared, ValueNode* receiver,
    ConvertReceiverMode mode) {
  DCHECK(!IsTdzHoleConstant(receiver));
  if (receiver != nullptr && receiver->IsAnyHoleConstant()) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (shared.native() || shared.language_mode() == LanguageMode::kStrict) {
    if (mode == ConvertReceiverMode::kNullOrUndefined) {
      return GetRootConstant(RootIndex::kUndefinedValue);
    } else {
      return receiver;
    }
  }
  if (mode == ConvertReceiverMode::kNullOrUndefined) {
    return GetConstant(
        broker()->target_native_context().global_proxy_object(broker()));
  }
  RETURN_IF_CHECK_TYPE(CheckType(receiver, NodeType::kJSReceiver), receiver);
  if (compiler::OptionalHeapObjectRef maybe_constant =
          TryGetConstant<HeapObject>(receiver)) {
    compiler::HeapObjectRef constant = maybe_constant.value();
    if (constant.IsNullOrUndefined()) {
      return GetConstant(
          broker()->target_native_context().global_proxy_object(broker()));
    }
  }
  return AddNewNode<ConvertReceiver>({receiver},
                                     broker()->target_native_context(), mode);
}

template <typename BaseT>
template <typename CondFn>
ReduceResult MaglevReducer<BaseT>::Select(
    CondFn cond, base::FunctionRef<ReduceResult()> if_true,
    base::FunctionRef<ReduceResult()> if_false) {
  Subgraph<BaseT> sg(this, /*variable_count=*/1);
  using Variable = typename Subgraph<BaseT>::Variable;
  using Label = typename Subgraph<BaseT>::Label;

  Label else_branch(&sg, /*predecessor_count=*/1);

  BranchBuilder builder(&sg, &else_branch);
  BranchResult br = cond(builder);
  switch (br) {
    case BranchResult::kAbort:
      return ReduceResult::DoneWithAbort();
    case BranchResult::kAlwaysTrue:
      return if_true();
    case BranchResult::kAlwaysFalse:
      return if_false();
    case BranchResult::kDefault:
      break;
  }

  Variable v(0);
  Label done(&sg, /*predecessor_count=*/2, {&v});
  ReduceResult t = if_true();
  CHECK(t.IsDone());
  if (t.IsDoneWithValue()) sg.set(v, t.value());
  sg.GotoOrTrim(&done);

  sg.Bind(&else_branch);
  ReduceResult f = if_false();
  CHECK(f.IsDone());
  if (t.IsDoneWithAbort() && f.IsDoneWithAbort()) {
    return ReduceResult::DoneWithAbort();
  }
  if (f.IsDoneWithValue()) sg.set(v, f.value());
  sg.GotoOrTrim(&done);

  RETURN_IF_ABORT(sg.TrimPredecessorsAndBind(&done));
  return sg.get(v);
}

template <typename BaseT>
template <typename CondFn>
ReduceResult MaglevReducer<BaseT>::SelectInt32(
    CondFn cond, base::FunctionRef<ReduceResult()> if_true,
    base::FunctionRef<ReduceResult()> if_false) {
  ValueNode* result;
  GET_VALUE_OR_ABORT(result, Select(cond, if_true, if_false));
  return GetInt32(result, /*can_be_heap_number=*/true);
}

template <typename BaseT>
template <typename ControlNodeT, typename... Args>
BranchResult MaglevReducer<BaseT>::BranchBuilder::Build(
    std::initializer_list<ValueNode*> control_inputs, Args&&... args) {
  static_assert(IsConditionalControlNode(Node::opcode_of<ControlNodeT>));
  ReduceResult r =
      this->jump_type_ == BranchType::kBranchIfFalse
          ? sub_->template GotoIfFalse<ControlNodeT>(
                else_label_, control_inputs, std::forward<Args>(args)...)
          : sub_->template GotoIfTrue<ControlNodeT>(
                else_label_, control_inputs, std::forward<Args>(args)...);
  if (r.IsDoneWithAbort()) return this->Abort();
  return BranchResult::kDefault;
}

template <typename BaseT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfInt32Compare(BranchBuilder& b,
                                                             Operation op,
                                                             ValueNode* lhs,
                                                             ValueNode* rhs) {
  if (auto cl = TryGetInt32Constant(lhs)) {
    if (auto cr = TryGetInt32Constant(rhs)) {
      return b.FromBool(CompareInt32(*cl, *cr, op));
    }
  }
  return b.template Build<BranchIfInt32Compare>({lhs, rhs}, op);
}

template <typename BaseT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfUint32Compare(BranchBuilder& b,
                                                              Operation op,
                                                              ValueNode* lhs,
                                                              ValueNode* rhs) {
  if (auto cl = TryGetUint32Constant(lhs)) {
    if (auto cr = TryGetUint32Constant(rhs)) {
      return b.FromBool(CompareUint32(*cl, *cr, op));
    }
  }
  return b.template Build<BranchIfUint32Compare>({lhs, rhs}, op);
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfInt32ToBooleanTrue(
    BranchBuilderT& b, ValueNode* node) {
  // Fuse `Int32BitwiseAnd(x, mask)` feeding a ToBoolean branch into a single
  // test-and-branch, avoiding a separate `and` and compare against zero.
  if (auto* and_node = node->TryCast<Int32BitwiseAnd>()) {
    ValueNode* lhs = and_node->input_node(0);
    ValueNode* rhs = and_node->input_node(1);
    if (auto mask = TryGetInt32Constant(rhs); mask && *mask != 0) {
      return b.template Build<BranchIfInt32BitwiseAndNonZero>({lhs}, *mask);
    }
  }
  return b.template Build<BranchIfInt32ToBooleanTrue>({node});
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfIntPtrToBooleanTrue(
    BranchBuilderT& b, ValueNode* node) {
  return b.template Build<BranchIfIntPtrToBooleanTrue>({node});
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfFloat64ToBooleanTrue(
    BranchBuilderT& b, ValueNode* node) {
  return b.template Build<BranchIfFloat64ToBooleanTrue>({node});
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfHoleyFloat64ToBooleanTrue(
    BranchBuilderT& b, ValueNode* node) {
  return b.template Build<BranchIfHoleyFloat64ToBooleanTrue>({node});
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfFloat64IsHole(BranchBuilderT& b,
                                                              ValueNode* node) {
  return b.template Build<BranchIfFloat64IsHole>({node});
}

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfFloat64IsUndefinedOrHole(
    BranchBuilderT& b, ValueNode* node) {
  return b.template Build<BranchIfFloat64IsUndefinedOrHole>({node});
}
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfJSReceiver(BranchBuilderT& b,
                                                           ValueNode* value) {
  if (!value->is_tagged() && !value->is_holey_float64()) {
    return b.AlwaysFalse();
  }
  switch (CheckType(value, NodeType::kJSReceiver)) {
    case CheckTypeResult::kEmpty:
      return b.BuildAbort(AbortReason::kUnreachable);
    case CheckTypeResult::kTrue:
      return b.AlwaysTrue();
    case CheckTypeResult::kFalse:
      break;
  }
  if (HasDisjointType(value, NodeType::kJSReceiver)) {
    return b.AlwaysFalse();
  }
  return b.template Build<BranchIfJSReceiver>({value});
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfUndefined(BranchBuilderT& b,
                                                          ValueNode* node) {
  typename BranchBuilderT::PatchAccumulatorInBranchScope scope(
      b, node, RootIndex::kUndefinedValue);
  if (!node->is_tagged() && !node->is_holey_float64()) {
    return b.AlwaysFalse();
  }
  switch (CheckType(node, NodeType::kUndefined)) {
    case CheckTypeResult::kEmpty:
      return b.BuildAbort(AbortReason::kUnreachable);
    case CheckTypeResult::kTrue:
      return b.AlwaysTrue();
    case CheckTypeResult::kFalse:
      break;
  }
  if (HasDisjointType(node, NodeType::kUndefined)) {
    return b.AlwaysFalse();
  }
  if (node->is_holey_float64()) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    return BuildBranchIfFloat64IsUndefinedOrHole(b, node);
#else
    return BuildBranchIfFloat64IsHole(b, node);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  }
  DCHECK(node->is_tagged());
  return b.template Build<BranchIfRootConstant>({node},
                                                RootIndex::kUndefinedValue);
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfUndefinedOrNull(
    BranchBuilderT& b, ValueNode* node) {
  compiler::OptionalHeapObjectRef maybe_constant =
      TryGetConstant<HeapObject>(node);
  if (maybe_constant.has_value()) {
    return b.FromBool(maybe_constant->IsNullOrUndefined());
  }
  if (!node->is_tagged()) {
    if (node->is_holey_float64()) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      return BuildBranchIfFloat64IsUndefinedOrHole(b, node);
#else
      return BuildBranchIfFloat64IsHole(b, node);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    }
    return b.AlwaysFalse();
  }
  if (HasDisjointType(node, NodeType::kOddball)) {
    return b.AlwaysFalse();
  }
  return b.template Build<BranchIfUndefinedOrNull>({node});
}

// Both overloads avoid TryGetConstant<HeapObject> so identity-changing
// wrappers like CheckedInternalizedString (directly or inside checked_value())
// are never unwrapped. rhs_index must satisfy
// RootsTable::IsImmortalImmovable(rhs_index).
template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldReferenceEqual(
    ValueNode* lhs, RootIndex rhs_index) {
  DCHECK(RootsTable::IsImmortalImmovable(rhs_index));
  if (RootConstant* lhs_root = lhs->TryCast<RootConstant>()) {
    if (lhs_root->index() == rhs_index) return true;
    return local_isolate()->root(lhs_root->index()) ==
           local_isolate()->root(rhs_index);
  }
  // Immortal-immovable roots are canonicalized to RootConstant by
  // Graph::GetConstant.
  if (lhs->Is<HeapConstant>() || lhs->Is<SmiConstant>() ||
      lhs->Is<Allocation>()) {
    return false;
  }
  return std::nullopt;
}

template <typename BaseT>
std::optional<bool> MaglevReducer<BaseT>::TryFoldReferenceEqual(
    ValueNode* lhs, ValueNode* rhs) {
  if (lhs == rhs) {
    return true;
  }
  if (RootConstant* rhs_root = rhs->TryCast<RootConstant>()) {
    return TryFoldReferenceEqual(lhs, rhs_root->index());
  }
  if (RootConstant* lhs_root = lhs->TryCast<RootConstant>()) {
    return TryFoldReferenceEqual(rhs, lhs_root->index());
  }
  // SmiConstant and HeapConstant are canonicalized by Graph, and distinct
  // Allocations never alias.
  if ((lhs->Is<HeapConstant>() || lhs->Is<SmiConstant>() ||
       lhs->Is<Allocation>()) &&
      (rhs->Is<HeapConstant>() || rhs->Is<SmiConstant>() ||
       rhs->Is<Allocation>())) {
    return false;
  }
  return std::nullopt;
}

template <typename BaseT>
template <typename BranchBuilderT>
BranchResult MaglevReducer<BaseT>::BuildBranchIfReferenceEqual(
    BranchBuilderT& b, ValueNode* lhs, ValueNode* rhs) {
  if (std::optional<bool> result = TryFoldReferenceEqual(lhs, rhs)) {
    return b.FromBool(*result);
  }
  if (RootConstant* root_constant = rhs->TryCast<RootConstant>()) {
    return b.template Build<BranchIfRootConstant>({lhs},
                                                  root_constant->index());
  }
  if (RootConstant* root_constant = lhs->TryCast<RootConstant>()) {
    return b.template Build<BranchIfRootConstant>({rhs},
                                                  root_constant->index());
  }
  return b.template Build<BranchIfReferenceEqual>({lhs, rhs});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInt32Max(ValueNode* a, ValueNode* b) {
  ValueNode* lhs;
  GET_VALUE_OR_ABORT(lhs, GetInt32(a));
  ValueNode* rhs;
  GET_VALUE_OR_ABORT(rhs, GetInt32(b));
  RETURN_IF_DONE(TryFoldInt32Max(lhs, rhs));
  return AddNewNodeNoInputConversion<Int32Max>({lhs, rhs});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInt32Min(ValueNode* a, ValueNode* b) {
  ValueNode* lhs;
  GET_VALUE_OR_ABORT(lhs, GetInt32(a));
  ValueNode* rhs;
  GET_VALUE_OR_ABORT(rhs, GetInt32(b));
  RETURN_IF_DONE(TryFoldInt32Min(lhs, rhs));
  return AddNewNodeNoInputConversion<Int32Min>({lhs, rhs});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildInt32Sign(ValueNode* value) {
  return Select(
      [&](auto& branch) -> BranchResult {
        return BuildBranchIfInt32Compare(branch, Operation::kLessThan, value,
                                         GetInt32Constant(0));
      },
      [&]() -> ReduceResult { return GetInt32Constant(-1); },
      [&]() -> ReduceResult {
        return Select(
            [&](auto& branch) -> BranchResult {
              return BuildBranchIfInt32Compare(branch, Operation::kLessThan,
                                               GetInt32Constant(0), value);
            },
            [&]() -> ReduceResult { return GetInt32Constant(1); },
            [&]() -> ReduceResult { return GetInt32Constant(0); });
      });
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildFloat64Sign(ValueNode* value) {
  return Select(
      [&](auto& branch) -> BranchResult {
        return branch.template Build<BranchIfFloat64Compare>(
            {value, GetFloat64Constant(0.0)}, Operation::kLessThan);
      },
      [&]() -> ReduceResult { return GetFloat64Constant(-1.0); },
      [&]() -> ReduceResult {
        return Select(
            [&](auto& branch) -> BranchResult {
              return branch.template Build<BranchIfFloat64Compare>(
                  {GetFloat64Constant(0.0), value}, Operation::kLessThan);
            },
            [&]() -> ReduceResult { return GetFloat64Constant(1.0); },
            // Returning the input rather than zero is what makes NaN, +0 and -0
            // pass through unchanged.
            [&]() -> ReduceResult { return value; });
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathSqrt(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() < 1) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  if (!CanSpeculateCall() && args[0]->is_tagged()) {
    return {};
  }
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, GetFloat64ForToNumber(args[0], NodeType::kNumberOrOddball));
  return AddNewNode<Float64Sqrt>({value});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathMax(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetConstant(broker()->minus_infinity_value());
  }
  return TryReduceMathMinMax(
      args,
      [&](ValueNode* lhs, ValueNode* rhs) -> ReduceResult {
        return BuildInt32Max(lhs, rhs);
      },
      [&](ValueNode* lhs, ValueNode* rhs) -> ReduceResult {
        ValueNode* lhs_float;
        GET_VALUE_OR_ABORT(
            lhs_float, GetFloat64ForToNumber(lhs, NodeType::kNumberOrOddball));
        ValueNode* rhs_float;
        GET_VALUE_OR_ABORT(
            rhs_float, GetFloat64ForToNumber(rhs, NodeType::kNumberOrOddball));
        RETURN_IF_DONE(TryFoldFloat64Max(lhs_float, rhs_float));
        return AddNewNode<Float64Max>({lhs_float, rhs_float});
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathMin(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetConstant(broker()->infinity_value());
  }
  return TryReduceMathMinMax(
      args,
      [&](ValueNode* lhs, ValueNode* rhs) -> ReduceResult {
        return BuildInt32Min(lhs, rhs);
      },
      [&](ValueNode* lhs, ValueNode* rhs) -> ReduceResult {
        ValueNode* lhs_float;
        GET_VALUE_OR_ABORT(
            lhs_float, GetFloat64ForToNumber(lhs, NodeType::kNumberOrOddball));
        ValueNode* rhs_float;
        GET_VALUE_OR_ABORT(
            rhs_float, GetFloat64ForToNumber(rhs, NodeType::kNumberOrOddball));
        RETURN_IF_DONE(TryFoldFloat64Min(lhs_float, rhs_float));
        return AddNewNode<Float64Min>({lhs_float, rhs_float});
      });
}

template <typename BaseT>
template <typename Int32Binop, typename Float64Binop>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathMinMax(
    CallArguments& args, Int32Binop&& int32_case, Float64Binop&& float64_case) {
  bool all_args_are_int32_or_smi = true;
  for (size_t i = 0; i < args.count(); ++i) {
    if (TryGetInt32(args[i]) != nullptr) continue;
    bool is_smi;
    CHECK_TYPE_OR_ABORT(is_smi, CheckType(args[i], NodeType::kSmi));
    if (!is_smi) {
      all_args_are_int32_or_smi = false;
      break;
    }
  }

  if (all_args_are_int32_or_smi) {
    ValueNode* acc = args[0];
    for (size_t i = 1; i < args.count(); ++i) {
      GET_VALUE_OR_ABORT(acc, int32_case(acc, args[i]));
    }
    return acc;
  }

  // TODO(marja): Investigate whether a non-speculative Float64 case helps.
  if (!CanSpeculateCall()) return {};

  // float64_case converts inputs to Float64. Only the first one has to be
  // converted explicitly to seed the accumulator.
  ValueNode* acc;
  GET_VALUE_OR_ABORT(
      acc, GetFloat64ForToNumber(args[0], NodeType::kNumberOrOddball));
  for (size_t i = 1; i < args.count(); ++i) {
    GET_VALUE_OR_ABORT(acc, float64_case(acc, args[i]));
  }
  return acc;
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathAbs(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  ValueNode* arg = args[0];

  switch (arg->value_representation()) {
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
      // TODO(388844115): Rename IntPtr to make it clear it's non-negative.
      return arg;
    case ValueRepresentation::kInt32:
      if (!CanSpeculateCall()) return {};
      return AddNewNode<Int32AbsWithOverflow>({arg});
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      switch (CheckTypes(arg, {NodeType::kSmi, NodeType::kNumberOrOddball})) {
        case NodeType::kNone:
          return BuildAbort(AbortReason::kUnreachable);
        case NodeType::kSmi:
          if (!CanSpeculateCall()) return {};
          return AddNewNode<Int32AbsWithOverflow>({arg});
        case NodeType::kNumberOrOddball: {
          ValueNode* float64_value;
          GET_VALUE_OR_ABORT(
              float64_value,
              GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
          return AddNewNode<Float64Abs>({float64_value});
        }
        // TODO(verwaest): Add support for ToNumberOrNumeric and deopt.
        default:
          break;
      }
      break;
    case ValueRepresentation::kHoleyFloat64:
      arg = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({arg});
      [[fallthrough]];
    case ValueRepresentation::kFloat64:
      return AddNewNode<Float64Abs>({arg});
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathSign(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  ValueNode* arg = args[0];

  if (auto cst = TryGetFloat64Constant(arg, NodeType::kNumberOrOddball)) {
    double value = cst.value().get_scalar();
    // NaN, +0 and -0 are returned unchanged.
    return GetFloat64Constant(value > 0 ? 1.0 : (value < 0 ? -1.0 : value));
  }

  if (!CanSpeculateCall()) {
    CHECK_TYPE_OR_BAIL(CheckType(arg, NodeType::kNumber));
  }

  switch (arg->value_representation()) {
    case ValueRepresentation::kInt32:
      return BuildInt32Sign(arg);
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer: {
      bool is_smi;
      CHECK_TYPE_OR_ABORT(is_smi, CheckType(arg, NodeType::kSmi));
      if (is_smi) {
        ValueNode* int32_value;
        GET_VALUE_OR_ABORT(int32_value, GetInt32(arg));
        return BuildInt32Sign(int32_value);
      }
      break;
    }
    case ValueRepresentation::kHoleyFloat64:
      arg = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({arg});
      break;
    // TODO(victorgomes): Uint32 and IntPtr only need a single comparison
    // against zero.
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kFloat64:
      break;
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }

  ValueNode* float64_value;
  GET_VALUE_OR_ABORT(float64_value,
                     GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
  return BuildFloat64Sign(float64_value);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathCeil(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return DoTryReduceMathRound(context, args, Float64Round::Kind::kCeil);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathFloor(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return DoTryReduceMathRound(context, args, Float64Round::Kind::kFloor);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathRound(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return DoTryReduceMathRound(context, args, Float64Round::Kind::kNearest);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::DoTryReduceMathRound(
    ValueNode* context, CallArguments& args, Float64Round::Kind kind) {
  if (args.count() == 0) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  ValueNode* arg = args[0];
  if (arg->Is<Float64Round>()) return arg;
  auto arg_repr = arg->value_representation();
  if (IsIntegerRepresentation(arg_repr)) return arg;
  NodeType arg_type;
  RETURN_IF_CHECK_TYPE(CheckType(arg, NodeType::kSmi, &arg_type), arg);
  if (!IsSupported(CpuOperation::kFloat64Round)) {
    return {};
  }
  if (arg_repr == ValueRepresentation::kFloat64 ||
      arg_repr == ValueRepresentation::kHoleyFloat64) {
    if (arg_repr == ValueRepresentation::kHoleyFloat64) {
      arg = AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({arg});
    }
    return AddNewNode<Float64Round>({arg}, kind);
  }
  DCHECK(IsTagged(arg_repr));
  if (NodeTypeIs(arg_type, NodeType::kNumberOrOddball,
                 NodeTypeIsVariant::kDefault)) {
    ValueNode* float64_value;
    GET_VALUE_OR_ABORT(float64_value,
                       GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
    return AddNewNode<Float64Round>({float64_value}, kind);
  }
  if (!CanSpeculateCall()) return {};
  LazyDeoptFrameScope continuation_scope(this, context,
                                         Float64Round::continuation(kind));
  ToNumberOrNumeric* conversion;
  GET_VALUE_OR_ABORT(conversion, AddNewNode<ToNumberOrNumeric>(
                                     {arg}, Object::Conversion::kToNumber));
  // TODO(victorgomes): rely on automatic input conversion here rather than
  // calling UncheckedNumberToFloat64 manually.
  ValueNode* float64_value;
  GET_VALUE_OR_ABORT(float64_value,
                     AddNewNode<UnsafeNumberToFloat64>({conversion}));
  return AddNewNode<Float64Round>({float64_value}, kind);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathTrunc(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() < 1) {
    return GetRootConstant(RootIndex::kNanValue);
  }
  ValueNode* arg = args[0];
  if (arg->Is<Float64Round>()) return arg;
  if (IsIntegerRepresentation(arg->value_representation())) return arg;
  RETURN_IF_CHECK_TYPE(CheckType(arg, NodeType::kSmi), arg);

  if (!CanSpeculateCall() && arg->is_tagged()) {
    return {};
  }

  if (!IsSupported(CpuOperation::kFloat64Round)) {
    return {};
  }

  ValueNode* value;
  GET_VALUE_OR_ABORT(value,
                     GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
  return AddNewNode<Float64Round>({value}, Float64Round::Kind::kTrunc);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildFloat64IsNan(ValueNode* value,
                                                     bool flip) {
  DCHECK(value->is_float64());
  if (auto cst = TryGetFloat64Constant(value, NodeType::kNumber)) {
    bool is_nan = cst->is_nan();
    return GetBooleanConstant(flip ? !is_nan : is_nan);
  }
  return AddNewNodeNoInputConversion<Float64IsNan>({value}, flip);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildFloat64IsFinite(ValueNode* value) {
  DCHECK(value->is_float64());
  if (auto cst = TryGetFloat64Constant(value, NodeType::kNumber)) {
    return GetBooleanConstant(!cst->is_nan() &&
                              std::isfinite(cst->get_scalar()));
  }
  ValueNode* diff;
  GET_VALUE_OR_ABORT(
      diff, AddNewNodeNoInputConversion<Float64Subtract>({value, value}));
  return AddNewNodeNoInputConversion<Float64IsNan>({diff}, /*flip=*/true);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildTaggedNumberPredicate(
    ValueNode* arg, NodeType arg_type, bool smi_result,
    base::FunctionRef<ReduceResult(ValueNode*)> heap_number_predicate) {
  DCHECK(arg->is_tagged());
  auto build_heap_object_check = [&]() -> ReduceResult {
    ValueNode* map;
    GET_VALUE_OR_ABORT(map,
                       BuildLoadTaggedField(arg, offsetof(HeapObject, map_),
                                            NodeType::kAnyHeapObject));
    return Select(
        [&](auto& builder) {
          return builder.template Build<BranchIfRootConstant>(
              {map}, RootIndex::kHeapNumberMap);
        },
        [&]() -> ReduceResult {
          ValueNode* f64;
          GET_VALUE_OR_ABORT(
              f64, AddNewNodeNoInputConversion<LoadFloat64>(
                       {arg}, static_cast<int>(offsetof(HeapNumber, value_))));
          return heap_number_predicate(f64);
        },
        [&]() -> ReduceResult { return GetBooleanConstant(false); });
  };

  if (!NodeTypeCanBe(arg_type, NodeType::kSmi)) {
    return build_heap_object_check();
  }
  return Select(
      [&](auto& builder) { return builder.template Build<BranchIfSmi>({arg}); },
      [&]() -> ReduceResult { return GetBooleanConstant(smi_result); },
      build_heap_object_check);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceNumberPredicate(
    CallArguments& args, bool int_result,
    base::FunctionRef<bool(Float64)> fold_constant,
    base::FunctionRef<ReduceResult(ValueNode*)> float64_predicate,
    base::FunctionRef<ReduceResult(ValueNode*)> holey_float64_predicate) {
  if (args.count() == 0) {
    return GetBooleanConstant(false);
  }

  ValueNode* arg = args[0];
  ValueRepresentation arg_repr = arg->value_representation();
  if (arg_repr == ValueRepresentation::kInt32 ||
      arg_repr == ValueRepresentation::kUint32 ||
      arg_repr == ValueRepresentation::kIntPtr) {
    return GetBooleanConstant(int_result);
  }

  NodeType arg_type = NodeType::kUnknown;
  if (arg->is_tagged()) {
    arg_type = GetType(arg);
    if (IsEmptyNodeType(arg_type)) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    if (NodeTypeIsSmi(arg_type)) {
      return GetBooleanConstant(int_result);
    }
    if (!NodeTypeCanBe(arg_type, NodeType::kNumber)) {
      return GetBooleanConstant(false);
    }
    if (known_node_aspects().TryGetAlternativeFor(arg,
                                                  UseRepresentation::kInt32)) {
      return GetBooleanConstant(int_result);
    }
  }

  // Pass NodeType::kNumber (not kNumberOrUndefined): tagged undefined is
  // already folded to false above, and when V8_ENABLE_UNDEFINED_DOUBLE is
  // disabled, TryGetHoleyFloat64Constant with kNumberOrUndefined turns
  // RootConstant(undefined) into a quiet NaN indistinguishable from numeric
  // NaN.
  if (std::optional<Float64> cst =
          TryGetHoleyFloat64Constant(arg, NodeType::kNumber)) {
    return GetBooleanConstant(fold_constant(*cst));
  }

  if (arg->is_float64()) {
    return float64_predicate(arg);
  }
  if (arg->is_holey_float64()) {
    return holey_float64_predicate(arg);
  }
  DCHECK(arg->is_tagged());

  if (ValueNode* alt_f64 = known_node_aspects().TryGetAlternativeFor(
          arg, UseRepresentation::kFloat64)) {
    return float64_predicate(alt_f64);
  }
  if (NodeTypeIs(arg_type, NodeType::kNumber)) {
    ValueNode* f64;
    GET_VALUE_OR_ABORT(f64, GetFloat64ForToNumber(arg, NodeType::kNumber));
    return float64_predicate(f64);
  }
  if (ValueNode* alt_hf64 = known_node_aspects().TryGetAlternativeFor(
          arg, UseRepresentation::kHoleyFloat64)) {
    return holey_float64_predicate(alt_hf64);
  }

  return BuildTaggedNumberPredicate(arg, arg_type, /*smi_result=*/int_result,
                                    float64_predicate);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceNumberIsFinite(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceNumberPredicate(
      args, /*int_result=*/true,
      [](Float64 cst) {
        return !cst.is_nan() && std::isfinite(cst.get_scalar());
      },
      [&](ValueNode* f64) -> ReduceResult { return BuildFloat64IsFinite(f64); },
      [&](ValueNode* hf64) -> ReduceResult {
        // HoleyFloat64 represents a Number or undefined (never boolean or
        // null), and Number.isFinite(undefined) is false. Hole/undefined NaNs
        // produce NaN through Float64Subtract and evaluate to false in
        // Float64IsNan(flip=true) without registering a float64_alternative in
        // KNA.
        ValueNode* f64;
        GET_VALUE_OR_ABORT(
            f64,
            AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({hf64}));
        return BuildFloat64IsFinite(f64);
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceNumberIsNaN(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceNumberPredicate(
      args, /*int_result=*/false,
      [](Float64 cst) {
        return !cst.is_undefined_or_hole_nan() && cst.is_nan();
      },
      [&](ValueNode* f64) -> ReduceResult {
        return BuildFloat64IsNan(f64, /*flip=*/false);
      },
      [&](ValueNode* hf64) -> ReduceResult {
        ValueNode* f64;
        GET_VALUE_OR_ABORT(
            f64,
            AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({hf64}));
        if (HasDisjointType(hf64, NodeType::kUndefined)) {
          return BuildFloat64IsNan(f64, /*flip=*/false);
        }
        // HoleyFloat64 represents a Number or undefined (via hole/undefined
        // NaN). Number.isNaN(undefined) is false, while Number.isNaN(NaN) is
        // true. Check NaN first so the common non-NaN path avoids bit
        // extraction.
        return Select(
            [&](auto& builder) {
              return builder.template Build<BranchIfFloat64IsNan>({f64});
            },
            [&]() -> ReduceResult {
              return Select(
                  [&](auto& builder) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
                    return BuildBranchIfFloat64IsUndefinedOrHole(builder, hf64);
#else
                    return BuildBranchIfFloat64IsHole(builder, hf64);
#endif
                  },
                  [&]() -> ReduceResult { return GetBooleanConstant(false); },
                  [&]() -> ReduceResult { return GetBooleanConstant(true); });
            },
            [&]() -> ReduceResult { return GetBooleanConstant(false); });
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceGlobalNumberPredicate(
    CallArguments& args, bool finite_result,
    base::FunctionRef<bool(Float64)> fold_constant,
    base::FunctionRef<ReduceResult(ValueNode*)> float64_predicate) {
  if (args.count() == 0) {
    // Missing argument is undefined; ToNumber(undefined) is NaN.
    return GetBooleanConstant(!finite_result);
  }

  ValueNode* arg = args[0];
  ValueRepresentation arg_repr = arg->value_representation();
  if (arg_repr == ValueRepresentation::kInt32 ||
      arg_repr == ValueRepresentation::kUint32 ||
      arg_repr == ValueRepresentation::kIntPtr) {
    return GetBooleanConstant(finite_result);
  }

  NodeType arg_type = NodeType::kUnknown;
  if (arg->is_tagged()) {
    arg_type = GetType(arg);
    if (IsEmptyNodeType(arg_type)) {
      return BuildAbort(AbortReason::kUnreachable);
    }
    // Smi, null (ToNumber -> 0), and booleans (ToNumber -> 0/1) are finite
    // non-NaN numbers; undefined (ToNumber -> NaN) is NaN.
    if (NodeTypeIs(arg_type,
                   UnionType(NodeType::kSmi,
                             UnionType(NodeType::kNull, NodeType::kBoolean)))) {
      return GetBooleanConstant(finite_result);
    }
    if (NodeTypeIs(arg_type, NodeType::kUndefined)) {
      return GetBooleanConstant(!finite_result);
    }
    if (known_node_aspects().TryGetAlternativeFor(arg,
                                                  UseRepresentation::kInt32)) {
      return GetBooleanConstant(finite_result);
    }
  }

  if (std::optional<Float64> cst =
          TryGetHoleyFloat64Constant(arg, NodeType::kNumberOrOddball)) {
    return GetBooleanConstant(fold_constant(*cst));
  }

  auto build_holey = [&](ValueNode* hf64) -> ReduceResult {
    // HoleyFloat64 represents a Number or undefined; ToNumber(undefined) is
    // NaN, so hole/undefined NaNs naturally evaluate like NaN without
    // registering a float64_alternative in KNA.
    ValueNode* f64;
    GET_VALUE_OR_ABORT(
        f64, AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({hf64}));
    return float64_predicate(f64);
  };

  if (arg->is_float64()) {
    return float64_predicate(arg);
  }
  if (arg->is_holey_float64()) {
    return build_holey(arg);
  }
  DCHECK(arg->is_tagged());

  if (ValueNode* alt_f64 = known_node_aspects().TryGetAlternativeFor(
          arg, UseRepresentation::kFloat64)) {
    return float64_predicate(alt_f64);
  }
  if (ValueNode* alt_hf64 = known_node_aspects().TryGetAlternativeFor(
          arg, UseRepresentation::kHoleyFloat64)) {
    return build_holey(alt_hf64);
  }
  if (!NodeTypeCanBe(arg_type, NodeType::kNumberOrOddball)) {
    return {};
  }
  if (!CanSpeculateCall() &&
      !NodeTypeIs(arg_type, NodeType::kNumberOrOddball)) {
    return {};
  }

  ValueNode* f64;
  GET_VALUE_OR_ABORT(f64,
                     GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
  return float64_predicate(f64);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceGlobalIsFinite(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceGlobalNumberPredicate(
      args, /*finite_result=*/true,
      [](Float64 cst) {
        return !cst.is_nan() && std::isfinite(cst.get_scalar());
      },
      [&](ValueNode* f64) -> ReduceResult {
        return BuildFloat64IsFinite(f64);
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceGlobalIsNaN(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceGlobalNumberPredicate(
      args, /*finite_result=*/false, [](Float64 cst) { return cst.is_nan(); },
      [&](ValueNode* f64) -> ReduceResult {
        return BuildFloat64IsNan(f64, /*flip=*/false);
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceNumberIsInteger(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetBooleanConstant(false);
  }

  ValueNode* arg = args[0];
  ValueRepresentation arg_repr = arg->value_representation();
  if (arg_repr == ValueRepresentation::kInt32 ||
      arg_repr == ValueRepresentation::kUint32 ||
      arg_repr == ValueRepresentation::kIntPtr) {
    return GetBooleanConstant(true);
  }

  NodeType arg_type = NodeType::kUnknown;
  if (arg->is_tagged()) {
    RETURN_IF_CHECK_TYPE(CheckType(arg, NodeType::kSmi, &arg_type),
                         GetBooleanConstant(true));
    if (!NodeTypeCanBe(arg_type, NodeType::kNumber)) {
      return GetBooleanConstant(false);
    }
    if (known_node_aspects().TryGetAlternativeFor(arg,
                                                  UseRepresentation::kInt32)) {
      return GetBooleanConstant(true);
    }
  }

  if (std::optional<Float64> cst =
          TryGetHoleyFloat64Constant(arg, NodeType::kNumberOrUndefined)) {
    if (cst->is_nan()) return GetBooleanConstant(false);
    double value = cst->get_scalar();
    return GetBooleanConstant(std::isfinite(value) &&
                              std::trunc(value) == value);
  }

  if (!IsSupported(CpuOperation::kFloat64Round)) {
    return {};
  }

  auto build_float64_is_integer = [&](ValueNode* f64) -> ReduceResult {
    ValueNode* trunc;
    GET_VALUE_OR_ABORT(trunc, AddNewNodeNoInputConversion<Float64Round>(
                                  {f64}, Float64Round::Kind::kTrunc));
    ValueNode* diff;
    GET_VALUE_OR_ABORT(
        diff, AddNewNodeNoInputConversion<Float64Subtract>({f64, trunc}));
    return AddNewNodeNoInputConversion<Float64Compare>(
        {diff, GetFloat64Constant(0.0)}, Operation::kEqual);
  };

  auto build_holey_float64_is_integer = [&](ValueNode* hf64) -> ReduceResult {
    // HoleyFloat64 can only represent a Number or undefined (never boolean or
    // null), and Number.isInteger(undefined) is false. Both hole and undefined
    // NaNs produce NaN through Float64Round/Float64Subtract and evaluate to
    // false in Float64Compare(kEqual, 0.0) without registering a
    // float64_alternative in KNA.
    ValueNode* f64;
    GET_VALUE_OR_ABORT(
        f64, AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>({hf64}));
    return build_float64_is_integer(f64);
  };

  if (arg->is_float64()) {
    return build_float64_is_integer(arg);
  }
  if (arg->is_holey_float64()) {
    return build_holey_float64_is_integer(arg);
  }
  DCHECK(arg->is_tagged());

  if (NodeTypeIs(arg_type, NodeType::kNumber)) {
    ValueNode* f64;
    GET_VALUE_OR_ABORT(f64, GetFloat64ForToNumber(arg, NodeType::kNumber));
    return build_float64_is_integer(f64);
  }
  if (ValueNode* alt_hf64 = known_node_aspects().TryGetAlternativeFor(
          arg, UseRepresentation::kHoleyFloat64)) {
    return build_holey_float64_is_integer(alt_hf64);
  }

  return Select(
      [&](auto& builder) { return builder.template Build<BranchIfSmi>({arg}); },
      [&]() -> ReduceResult { return GetBooleanConstant(true); },
      [&]() -> ReduceResult {
        ValueNode* map;
        GET_VALUE_OR_ABORT(map,
                           BuildLoadTaggedField(arg, offsetof(HeapObject, map_),
                                                NodeType::kAnyHeapObject));
        return Select(
            [&](auto& builder) {
              return builder.template Build<BranchIfRootConstant>(
                  {map}, RootIndex::kHeapNumberMap);
            },
            [&]() -> ReduceResult {
              ValueNode* f64;
              GET_VALUE_OR_ABORT(
                  f64,
                  AddNewNodeNoInputConversion<LoadFloat64>(
                      {arg}, static_cast<int>(offsetof(HeapNumber, value_))));
              return build_float64_is_integer(f64);
            },
            [&]() -> ReduceResult { return GetBooleanConstant(false); });
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceNumberIsSafeInteger(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetBooleanConstant(false);
  }

  ValueNode* arg = args[0];
  if (arg->is_int32() || arg->is_uint32()) {
    return GetBooleanConstant(true);
  }
  if (arg->is_tagged()) {
    NodeType arg_type = NodeType::kUnknown;
    RETURN_IF_CHECK_TYPE(CheckType(arg, NodeType::kSmi, &arg_type),
                         GetBooleanConstant(true));
    if (!NodeTypeCanBe(arg_type, NodeType::kNumber)) {
      return GetBooleanConstant(false);
    }
    if (known_node_aspects().TryGetAlternativeFor(arg,
                                                  UseRepresentation::kInt32)) {
      return GetBooleanConstant(true);
    }
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathClz32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() < 1) {
    return GetInt32Constant(32);
  }

  if (!IsSupported(CpuOperation::kMathClz32)) {
    return {};
  }

  ValueNode* arg = args[0];
  auto arg_repr = arg->value_representation();
  if (arg_repr == ValueRepresentation::kInt32 ||
      arg_repr == ValueRepresentation::kUint32 ||
      arg_repr == ValueRepresentation::kIntPtr) {
    GET_VALUE_OR_ABORT(arg,
                       GetTruncatedInt32ForToNumber(arg, NodeType::kNumber));
    RETURN_IF_DONE(TryFoldInt32CountLeadingZeros(arg));
    return AddNewNodeNoInputConversion<Int32CountLeadingZeros>({arg});
  }
  if (arg_repr == ValueRepresentation::kFloat64 ||
      arg_repr == ValueRepresentation::kHoleyFloat64) {
    RETURN_IF_DONE(TryFoldFloat64CountLeadingZeros(arg));
    if (IsSupported(CpuOperation::kFloat64Round)) {
      if (arg_repr == ValueRepresentation::kHoleyFloat64) {
        GET_VALUE_OR_ABORT(
            arg, GetFloat64ForToNumber(arg, NodeType::kNumberOrOddball));
      }
      return AddNewNode<Float64CountLeadingZeros>({arg});
    }
    return {};
  }

  DCHECK(IsTagged(arg_repr));
  RETURN_IF_CHECK_TYPE(CheckType(arg, NodeType::kNumber),
                       AddNewNode<TaggedCountLeadingZeros>({arg}));

  if (!CanSpeculateCall()) {
    return {};
  }

  LazyDeoptFrameScope continuation_scope(
      this, context, Float64CountLeadingZeros::continuation());
  ToNumberOrNumeric* conversion;
  GET_VALUE_OR_ABORT(conversion, AddNewNode<ToNumberOrNumeric>(
                                     {arg}, Object::Conversion::kToNumber));
  // TODO(victorgomes): rely on automatic input conversion here rather than
  // calling UnsafeNumberToFloat64 manually.
  ValueNode* float64_value;
  GET_VALUE_OR_ABORT(float64_value,
                     AddNewNode<UnsafeNumberToFloat64>({conversion}));
  return AddNewNode<Float64CountLeadingZeros>({float64_value});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathImul(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) {
    return GetInt32Constant(0);
  }
  if (args.count() == 1) {
    // Fall back to builtin for 1 argument to ensure ToNumber side-effects.
    return {};
  }
  if (!CanSpeculateCall() && (args[0]->is_tagged() || args[1]->is_tagged())) {
    return {};
  }
  ValueNode *left, *right;
  GET_VALUE_OR_ABORT(
      left, GetTruncatedInt32ForToNumber(args[0], NodeType::kNumberOrOddball));
  GET_VALUE_OR_ABORT(
      right, GetTruncatedInt32ForToNumber(args[1], NodeType::kNumberOrOddball));
  return AddNewNode<Int32Multiply>({left, right});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMathFround(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() < 1) {
    return GetRootConstant(RootIndex::kNanValue);
  }

  if (!CanSpeculateCall() && args[0]->is_tagged()) {
    return {};
  }

  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, GetFloat64ForToNumber(args[0], NodeType::kNumberOrOddball));
  RETURN_IF_DONE(TryFoldFloat64RoundToFloat32(value));
  return AddNewNode<Float64RoundToFloat32>({value});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::BuildSpeculativeCheckInstanceType(
    ValueNode* object, NodeType target_type, InstanceType first,
    InstanceType last) {
  NodeType known_type;
  EnsureTypeResult ensure_res = known_node_aspects().TryEnsureType(
      broker(), object, target_type, &known_type);
  if (ensure_res == EnsureTypeResult::kAlreadyHadType) {
    return ReduceResult::Done();
  }
  if (ensure_res == EnsureTypeResult::kContradiction) {
    return {};
  }
  return AddNewNode<CheckInstanceType>({object}, GetCheckType(known_type),
                                       first, last);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckInstanceType(ValueNode* object,
                                                          NodeType target_type,
                                                          InstanceType first,
                                                          InstanceType last) {
  NodeType known_type;
  RETURN_IF_DONE(EnsureType(object, target_type,
                            DeoptimizeReason::kWrongInstanceType, &known_type));
  return AddNewNode<CheckInstanceType>({object}, GetCheckType(known_type),
                                       first, last);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetInt32ElementIndex(ValueNode* object) {
  object->MaybeRecordUseReprHint(UseRepresentation::kInt32);

  switch (object->properties().value_representation()) {
    case ValueRepresentation::kIntPtr:
      return AddNewNodeNoInputConversion<CheckedIntPtrToInt32>({object});
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      NodeType old_type;
      if (SmiConstant* constant = object->TryCast<SmiConstant>()) {
        return GetInt32Constant(constant->value().value());
      }
      bool is_smi;
      CHECK_TYPE_OR_ABORT(is_smi, CheckType(object, NodeType::kSmi, &old_type));
      if (is_smi) {
        auto& alternative = GetOrCreateInfoFor(object)->alternative();
        bool bailout = false;
        ValueNode* value = alternative.get_or_set_int32([&]() -> ValueNode* {
          ReduceResult result = BuildSmiUntag(object);
          if (result.IsDoneWithAbort()) {
            bailout = true;
            return nullptr;
          }
          return result.value();
        });
        if (bailout) {
          return ReduceResult::DoneWithAbort();
        }
        return value;
      } else {
        // TODO(leszeks): Cache this knowledge/converted value somehow on
        // the node info.
        return AddNewNodeNoInputConversion<CheckedObjectToIndex>(
            {object}, GetCheckType(old_type));
      }
    case ValueRepresentation::kInt32:
      // Already good.
      return object;
    case ValueRepresentation::kUint32:
      return GetInt32(object);
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kHoleyFloat64: {
      if (ValueNode* int32_value = TryGetInt32(object)) {
        return int32_value;
      }
      // Element indices treat -0 like +0, so the -0 check of GetInt32 is not
      // needed.
      if (object->is_float64()) {
        return AddNewNodeNoInputConversion<CheckedFloat64ToIndex>({object});
      }
      return AddNewNodeNoInputConversion<CheckedHoleyFloat64ToIndex>({object});
    }
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReuseKnownPropertyLoad(
    ValueNode* lookup_start_object, compiler::NameRef name) {
  if (ValueNode* property = known_node_aspects().TryFindLoadedProperty(
          lookup_start_object, name)) {
    TRACE("  * Reusing non-constant loaded property "
          << PrintNodeLabel(property) << ": " << PrintNode(property));
    return property;
  }
  if (ValueNode* property = known_node_aspects().TryFindLoadedConstantProperty(
          lookup_start_object, name)) {
    TRACE("  * Reusing constant loaded property "
          << PrintNodeLabel(property) << ": " << PrintNode(property));
    return property;
  }
  return {};
}

template <typename BaseT>
void MaglevReducer<BaseT>::RecordKnownProperty(
    ValueNode* lookup_start_object, PropertyKey key, ValueNode* value,
    PropertyConstness constness, compiler::AccessMode access_mode) {
  value = value->Unwrap();
  if (constness == PropertyConstness::kMutable && IsAnyStore(access_mode)) {
    if constexpr (ReducerBaseWithLoopEffectTracking<BaseT>) {
      if (base_->loop_effects()) {
        base_->loop_effects()->keys_cleared.insert(key);
        if (key.type() == PropertyKey::kName) {
          // Also mark the double-field HeapNumber box key as cleared.
          base_->loop_effects()->keys_cleared.insert(
              PropertyKey::DoubleField(key.name()));
        } else {
          DCHECK_NE(key.type(), PropertyKey::kDoubleField);
        }
      }
    }
    // We don't do any aliasing analysis, so stores clobber all other cached
    // loads of a property with that key. We only need to do this for
    // non-constant properties, since constant properties are known not to
    // change and therefore can't be clobbered.
    // TODO(leszeks): Do some light aliasing analysis here, e.g. checking
    // whether there's an intersection of known maps.
    TRACE("  * Removing all non-constant cached properties with " << key);
    known_node_aspects().ClearLoadedPropertiesForKey(key);
  }

  TRACE("  * Recording " << (constness == PropertyConstness::kConst
                                 ? "constant"
                                 : "non-constant")
                         << " known property "
                         << PrintNodeLabel(lookup_start_object) << ": "
                         << PrintNode(lookup_start_object) << " [" << key
                         << "] = " << PrintNodeLabel(value) << ": "
                         << PrintNode(value));

  known_node_aspects().RecordLoadedProperty(constness, key, lookup_start_object,
                                            value);
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadJSDataViewByteLength(
    ValueNode* js_data_view) {
  PropertyConstness constness = v8_flags.track_array_buffer_views
                                    ? PropertyConstness::kMutable
                                    : PropertyConstness::kConst;
  // Note: We can't use broker()->byte_length_string() here, because it could
  // conflict with redefinitions of the ArrayBufferView byteLength property.
  if (ValueNode* byte_length = known_node_aspects().TryFindLoadedProperty(
          js_data_view, PropertyKey::ArrayBufferViewByteLength(), constness)) {
    return byte_length;
  }

  ValueNode* result;
  GET_VALUE_OR_ABORT(result,
                     AddNewNode<LoadDataViewByteLength>({js_data_view}));
  RecordKnownProperty(js_data_view, PropertyKey::ArrayBufferViewByteLength(),
                      result, constness, compiler::AccessMode::kLoad);
  return result;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadJSDataViewDataPointer(
    ValueNode* js_data_view) {
  PropertyConstness constness = v8_flags.track_array_buffer_views
                                    ? PropertyConstness::kMutable
                                    : PropertyConstness::kConst;
  if (ValueNode* backing_store = known_node_aspects().TryFindLoadedProperty(
          js_data_view, PropertyKey::ArrayBufferViewDataPointer(), constness)) {
    return backing_store;
  }

  ValueNode* result;
  GET_VALUE_OR_ABORT(result,
                     AddNewNode<LoadDataViewDataPointer>({js_data_view}));
  RecordKnownProperty(js_data_view, PropertyKey::ArrayBufferViewDataPointer(),
                      result, constness, compiler::AccessMode::kLoad);
  return result;
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryFoldStringConcat(ValueNode* left,
                                                            ValueNode* right) {
  compiler::OptionalStringRef lhs = TryGetConstant<String>(left);
  if (lhs && lhs->length() == 0) return right;
  compiler::OptionalStringRef rhs = TryGetConstant<String>(right);
  if (rhs && rhs->length() == 0) return left;

  if (!lhs || !rhs || !lhs->IsContentAccessible() ||
      !rhs->IsContentAccessible()) {
    return {};
  }

  Handle<String> result;
  if (!compiler::utils::ConcatenateStrings(lhs->object(), rhs->object(),
                                           broker())
           .ToHandle(&result)) {
    return {};
  }
  return GetConstant(MakeRefAssumeMemoryFence(
      broker(), broker()->CanonicalPersistentHandle(result)));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringLength(
    ValueNode* string) {
  NodeType node_type = GetType(string);
  if (node_type == NodeType::kNone ||
      !NodeTypeCanBe(node_type, NodeType::kString)) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (auto vo_string = string->template TryCast<Allocation>()) {
    VirtualObject* vobj = vo_string->object();
    if (vobj->object_type() == vobj::ObjectType::kConsString) {
      return vobj->get(offsetof(String, length_));
    }
  }
  if (auto const_string = TryGetConstant<String>(string)) {
    return GetInt32Constant(const_string->length());
  }
  if (auto substring = string->template TryCast<StringSubstring>()) {
    return AddNewNode<Int32Subtract>(
        {substring->ToInput().node(), substring->FromInput().node()});
  }
  if (ValueNode* const_length =
          known_node_aspects().TryFindLoadedConstantProperty(
              string, PropertyKey::StringLength())) {
    TRACE("  * Reusing constant [String length]"
          << PrintNodeLabel(const_length) << ": " << PrintNode(const_length));
    return const_length;
  }
  return MaybeReduceResult::Fail();
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceConstantStringAt(
    ValueNode* receiver, ValueNode* index, StringAtOOBMode oob_mode) {
  auto constant_receiver = TryGetConstant<HeapObject>(receiver);
  if (!constant_receiver) return {};
  if (!constant_receiver->IsString()) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kNotAString);
  }
  compiler::StringRef string = constant_receiver->AsString();
  auto maybe_constant_index = TryGetInt32Constant(index);
  if (!maybe_constant_index) return {};
  int32_t constant_index = *maybe_constant_index;

  if (static_cast<uint32_t>(constant_index) >= string.length()) {
    switch (oob_mode) {
      case StringAtOOBMode::kElement:
        // For element access, a negative index triggers a named lookup rather
        // than an element lookup; when this is the case, we shouldn't be trying
        // to optimize an elements access at all, so deopt.
        if (constant_index < 0) {
          return EmitUnconditionalDeopt(DeoptimizeReason::kOutOfBounds);
        }
        // Otherwise, this is hole-like access, so guard against elements on the
        // prototype to return undefined.
        if (broker()->dependencies()->DependOnNoElementsProtector()) {
          return GetRootConstant(RootIndex::kUndefinedValue);
        }
        // If the no elements protector is invalidated, unconditionally deopt.
        // This shouldn't trigger a deopt look because the feedback should
        // transition to megamorphic.
        return EmitUnconditionalDeopt(DeoptimizeReason::kOutOfBounds);
      case StringAtOOBMode::kCharAt: {
        // OOB for charAt is always the empty string.
        return GetRootConstant(RootIndex::kempty_string);
      }
    }
    UNREACHABLE();
  }

  if (std::optional<uint16_t> value =
          string.GetChar(broker(), constant_index)) {
    return GetConstantSingleCharacterStringFromCode(*value);
  }
  return {};
}

template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::GetConstantSingleCharacterStringFromCode(uint16_t code) {
  // Only handle the one-byte character case, which accesses roots.
  if (code <= String::kMaxOneByteCharCode) {
    return GetRootConstant(RootsTable::SingleCharacterStringIndex(code));
  }
  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildStringSubstring(ValueNode* string,
                                                        ValueNode* from,
                                                        ValueNode* to) {
  if (v8_flags.maglev_assert) {
    // The unsigned comparisons also check that the bounds are not negative.
    ValueNode* length;
    GET_VALUE_OR_ABORT(length, BuildLoadStringLength(string));
    RETURN_IF_ABORT(AddNewNode<AssertInt32>(
        {from, to}, AssertCondition::kUnsignedLessThanEqual,
        AbortReason::kUnexpectedValue));
    RETURN_IF_ABORT(AddNewNode<AssertInt32>(
        {to, length}, AssertCondition::kUnsignedLessThanEqual,
        AbortReason::kUnexpectedValue));
  }
  return AddNewNode<StringSubstring>({string, from, to});
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildLoadStringLength(ValueNode* string) {
  RETURN_IF_DONE(TryReduceStringLength(string));
  ValueNode* result;
  GET_VALUE_OR_ABORT(result, AddNewNode<StringLength>({string}));
  RecordKnownProperty(string, PropertyKey::StringLength(), result,
                      PropertyConstness::kConst, compiler::AccessMode::kLoad);
  return result;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildGetCharCodeAt(ValueNode* string,
                                                      ValueNode* index) {
  return AddNewNode<BuiltinStringPrototypeCharCodeOrCodePointAt>(
      {string, index},
      BuiltinStringPrototypeCharCodeOrCodePointAt::kCharCodeAt);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeIndexOfIncludes(
    CallArguments& args, bool is_includes) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_ABORT(BuildCheckString(receiver));

  ValueNode* search_element =
      args.count() > 0 ? args[0]
                       : GetRootConstant(RootIndex::kundefined_string);
  RETURN_IF_ABORT(BuildCheckString(search_element));

  ValueNode* start = GetValueOrZeroIfUndefined(args[1]);
  ValueNode* receiver_length;
  GET_VALUE_OR_ABORT(receiver_length, BuildLoadStringLength(receiver));

  // min(max(start, 0), receiver_length)
  ValueNode* max_value;
  GET_VALUE_OR_ABORT(max_value, BuildInt32Max(start, GetInt32Constant(0)));
  ValueNode* clamped_start;
  GET_VALUE_OR_ABORT(clamped_start, BuildInt32Min(max_value, receiver_length));

  // TODO(496266449): Change StringIndexOf value representation type to
  // kSmi and remove this GetSmiValue call.
  ValueNode* clamped_start_smi;
  GET_VALUE_OR_ABORT(clamped_start_smi, GetSmiValue(clamped_start));

  ValueNode* result;
  GET_VALUE_OR_ABORT(result,
                     (AddNewNode<StringIndexOf>(
                         {receiver, search_element, clamped_start_smi})));

  if (is_includes) {
    return (AddNewNode<Int32Compare>({result, GetInt32Constant(0)},
                                     Operation::kGreaterThanOrEqual));
  }

  return result;
}

template <typename BaseT>
template <typename LoadNode>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildLoadDataView(
    const CallArguments& args, ExternalArrayType type) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_NOT_DONE_WITHOUT_ABORT(BuildSpeculativeCheckInstanceType(
      receiver, NodeType::kJSDataView, JS_DATA_VIEW_TYPE, JS_DATA_VIEW_TYPE));
  bool depend_on_detaching =
      broker()->dependencies()->DependOnArrayBufferDetachingProtector();
  if (!depend_on_detaching) {
    RETURN_IF_ABORT(AddNewNode<CheckTypedArrayValid>(
        {receiver}, TypedArrayAccessMode::kRead));
  }
  // TODO(555676855): Optimize for JS_RAB_GSAB_DATA_VIEW_TYPE too.
  ValueNode* offset;
  if (args[0]) {
    GET_VALUE_OR_ABORT(offset, GetInt32ElementIndex(args[0]));
  } else {
    offset = GetInt32Constant(0);
  }

  ValueNode* byte_length;
  GET_VALUE_OR_ABORT(byte_length, BuildLoadJSDataViewByteLength(receiver));

  RETURN_IF_ABORT(
      AddNewNode<CheckJSDataViewBounds>({offset, byte_length}, type));

  ValueNode* data_pointer;
  GET_VALUE_OR_ABORT(data_pointer, BuildLoadJSDataViewDataPointer(receiver));

  ValueNode* is_little_endian = args[1] ? args[1] : GetBooleanConstant(false);
  return AddNewNode<LoadNode>(
      {receiver, data_pointer, offset, is_little_endian}, type);
}

template <typename BaseT>
template <typename StoreNode, typename Function>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildStoreDataView(
    const CallArguments& args, ExternalArrayType type, Function&& getValue) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_NOT_DONE_WITHOUT_ABORT(BuildSpeculativeCheckInstanceType(
      receiver, NodeType::kJSDataView, JS_DATA_VIEW_TYPE, JS_DATA_VIEW_TYPE));
  bool depend_on_detaching =
      broker()->dependencies()->DependOnArrayBufferDetachingProtector();
  bool depend_on_mutable =
      broker()->dependencies()->DependOnArrayBufferMutableProtector();
  if (!depend_on_detaching || !depend_on_mutable) {
    RETURN_IF_ABORT(AddNewNode<CheckTypedArrayValid>(
        {receiver}, TypedArrayAccessMode::kWrite));
  }
  // TODO(555676855): Optimize for JS_RAB_GSAB_DATA_VIEW_TYPE too.
  ValueNode* offset;
  if (args[0]) {
    GET_VALUE_OR_ABORT(offset, GetInt32ElementIndex(args[0]));
  } else {
    offset = GetInt32Constant(0);
  }
  ValueNode* byte_length;
  GET_VALUE_OR_ABORT(byte_length, BuildLoadJSDataViewByteLength(receiver));

  RETURN_IF_ABORT(
      AddNewNode<CheckJSDataViewBounds>({offset, byte_length}, type));

  ValueNode* data_pointer;
  GET_VALUE_OR_ABORT(data_pointer, BuildLoadJSDataViewDataPointer(receiver));

  ValueNode* value;
  GET_VALUE_OR_ABORT(value, getValue(args[1]));
  ValueNode* is_little_endian = args[2] ? args[2] : GetBooleanConstant(false);
  RETURN_IF_ABORT(AddNewNode<StoreNode>(
      {receiver, data_pointer, offset, value, is_little_endian}, type));
  return GetRootConstant(RootIndex::kUndefinedValue);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildStoreDoubleDataView(
    const CallArguments& args, ExternalArrayType type) {
  return TryBuildStoreDataView<StoreDoubleDataViewElement>(
      args, type, [&](ValueNode* value) {
        return GetFloat64ForToNumber(GetValueOrUndefined(value),
                                     NodeType::kNumberOrOddball);
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetInt8(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt8Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetInt8(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt8Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetUint8(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadInt32DataViewElement>(
      args, ExternalArrayType::kExternalUint8Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetUint8(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalUint8Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetInt16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt16Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetInt16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt16Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetUint16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadInt32DataViewElement>(
      args, ExternalArrayType::kExternalUint16Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetUint16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalUint16Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetInt32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt32Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetInt32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalInt32Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetUint32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadUint32DataViewElement>(
      args, ExternalArrayType::kExternalUint32Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetUint32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDataView<StoreInt32DataViewElement>(
      args, ExternalArrayType::kExternalUint32Array, [&](ValueNode* value) {
        return value ? GetTruncatedInt32ForToNumber(value,
                                                    NodeType::kNumberOrOddball)
                     : GetInt32Constant(0);
      });
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetFloat16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanInlineFloat16()) return {};
  return TryBuildLoadDataView<LoadDoubleDataViewElement>(
      args, ExternalArrayType::kExternalFloat16Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetFloat16(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanInlineFloat16()) return {};
  return TryBuildStoreDoubleDataView(args,
                                     ExternalArrayType::kExternalFloat16Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetFloat32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadDoubleDataViewElement>(
      args, ExternalArrayType::kExternalFloat32Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetFloat32(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDoubleDataView(args,
                                     ExternalArrayType::kExternalFloat32Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeGetFloat64(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildLoadDataView<LoadDoubleDataViewElement>(
      args, ExternalArrayType::kExternalFloat64Array);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDataViewPrototypeSetFloat64(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryBuildStoreDoubleDataView(args,
                                     ExternalArrayType::kExternalFloat64Array);
}

#define MATH_UNARY_IEEE_BUILTIN_REDUCER(MathName, ExtName, EnumName)       \
  template <typename BaseT>                                                \
  MaybeReduceResult MaglevReducer<BaseT>::TryReduce##MathName(             \
      ValueNode* context, compiler::JSFunctionRef target,                  \
      CallArguments& args) {                                               \
    if (args.count() < 1) {                                                \
      return GetRootConstant(RootIndex::kNanValue);                        \
    }                                                                      \
    RETURN_IF_DONE(TryFoldFloat64Ieee754Unary(                             \
        Float64Ieee754Unary::Ieee754Function::k##EnumName, args[0]));      \
    if (!CanSpeculateCall()) {                                             \
      CHECK_TYPE_OR_BAIL(CheckType(args[0], NodeType::kNumber));           \
    }                                                                      \
    ValueNode* value;                                                      \
    GET_VALUE_OR_ABORT(value,                                              \
                       GetFloat64ForToNumber(args[0], NodeType::kNumber)); \
    return AddNewNode<Float64Ieee754Unary>(                                \
        {value}, Float64Ieee754Unary::Ieee754Function::k##EnumName);       \
  }
IEEE_754_UNARY_LIST(MATH_UNARY_IEEE_BUILTIN_REDUCER)
#undef MATH_UNARY_IEEE_BUILTIN_REDUCER

#define MATH_BINARY_IEEE_BUILTIN_REDUCER(MathName, ExtName, EnumName)      \
  template <typename BaseT>                                                \
  MaybeReduceResult MaglevReducer<BaseT>::TryReduce##MathName(             \
      ValueNode* context, compiler::JSFunctionRef target,                  \
      CallArguments& args) {                                               \
    if (args.count() < 2) {                                                \
      if (args.count() == 1) {                                             \
        CHECK_TYPE_OR_BAIL(CheckType(args[0], NodeType::kNumber));         \
      }                                                                    \
      return GetRootConstant(RootIndex::kNanValue);                        \
    }                                                                      \
    RETURN_IF_DONE(TryFoldFloat64Ieee754Binary(                            \
        Float64Ieee754Binary::Ieee754Function::k##EnumName, args[0],       \
        args[1]));                                                         \
    if (!CanSpeculateCall()) {                                             \
      CHECK_TYPE_OR_BAIL(CheckType(args[0], NodeType::kNumber));           \
      CHECK_TYPE_OR_BAIL(CheckType(args[1], NodeType::kNumber));           \
    }                                                                      \
    ValueNode* lhs;                                                        \
    GET_VALUE_OR_ABORT(lhs,                                                \
                       GetFloat64ForToNumber(args[0], NodeType::kNumber)); \
    ValueNode* rhs;                                                        \
    GET_VALUE_OR_ABORT(rhs,                                                \
                       GetFloat64ForToNumber(args[1], NodeType::kNumber)); \
    return AddNewNode<Float64Ieee754Binary>(                               \
        {lhs, rhs}, Float64Ieee754Binary::Ieee754Function::k##EnumName);   \
  }
IEEE_754_BINARY_LIST(MATH_BINARY_IEEE_BUILTIN_REDUCER)
#undef MATH_BINARY_IEEE_BUILTIN_REDUCER

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetFieldPrologue(
    compiler::JSFunctionRef target, CallArguments& args) {
  if (!v8_flags.maglev_inline_date_accessors) return {};
  if (!CanSpeculateCall()) return {};

  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  // If the map set is not found, then we don't know anything about the map of
  // the receiver, so bail.
  MapInference<MaglevReducer<BaseT>> inference(this, receiver);
  auto possible_receiver_maps = inference.TryGetPossibleMaps();
  if (!possible_receiver_maps) {
    return {};
  }

  // If the set of possible maps is empty, then there's no possible map for this
  // receiver, therefore this path is unreachable at runtime. We're unlikely to
  // ever hit this case, BuildCheckMaps should already unconditionally deopt,
  // but check it in case another checking operation fails to statically
  // unconditionally deopt.
  if (possible_receiver_maps->is_empty()) {
    // TODO(leszeks): Add an unreachable assert here.
    return ReduceResult::DoneWithAbort();
  }

  // Don't optimize if any of the known maps is something else than a Date map.
  for (compiler::MapRef map : *possible_receiver_maps) {
    if (map.instance_type() != JS_DATE_TYPE) {
      return {};
    }
  }

  if (!broker()
           ->dependencies()
           ->DependOnNoDateTimeConfigurationChangeProtector()) {
    return {};
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  return ReduceResult::Done();
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetField(
    compiler::JSFunctionRef target, CallArguments& args,
    JSDate::FieldIndex field_index) {
  DCHECK_LT(field_index, JSDate::kFirstUncachedField);
  auto prologue_result = TryReduceDatePrototypeGetFieldPrologue(target, args);
  if (!prologue_result.IsDoneWithoutPayload()) return prologue_result;

  ValueNode* receiver = args.receiver();
  DCHECK_NOT_NULL(receiver);
  int field_offset = offsetof(JSDate, year_) + field_index * kTaggedSize;
  ValueNode* field_value;
  GET_VALUE_OR_ABORT(field_value, BuildLoadTaggedField(receiver, field_offset));
  // All cached JSDate fields are Smi|NaN.
  RETURN_IF_ABORT(BuildCheckSmi(field_value));
  // TODO(jgruber): Presumably NaN time values are rare, so we simply deopt when
  // encountering such an object. Alternatively, to avoid the deopt we could
  // fall back to Number: EnsureType(field_value, NodeType::kNumber);
  return field_value;
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetTime(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  auto prologue_result = TryReduceDatePrototypeGetFieldPrologue(target, args);
  if (!prologue_result.IsDoneWithoutPayload()) return prologue_result;

  ValueNode* receiver = args.receiver();
  DCHECK_NOT_NULL(receiver);
  return AddNewNode<LoadFloat64>({receiver},
                                 static_cast<int>(offsetof(JSDate, value_)));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetFullYear(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kYear);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetMonth(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kMonth);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetDate(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kDay);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetDay(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kWeekday);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetHours(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kHour);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetMinutes(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kMinute);
}
template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceDatePrototypeGetSeconds(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceDatePrototypeGetField(target, args, JSDate::kSecond);
}

#ifdef V8_INTL_SUPPORT
template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::TryReduceStringPrototypeLocaleCompareIntl(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() < 1 || args.count() > 3) return {};

  LocalFactory* factory = local_isolate()->factory();
  compiler::ObjectRef undefined_ref = broker()->undefined_value();

  DirectHandle<Object> locales_handle;
  ValueNode* locales_node = nullptr;
  if (args.count() > 1) {
    compiler::OptionalHeapObjectRef maybe_locales =
        TryGetConstant<HeapObject>(args[1]);
    if (!maybe_locales) return {};
    compiler::HeapObjectRef locales = maybe_locales.value();
    if (locales.equals(undefined_ref)) {
      locales_handle = factory->undefined_value();
      locales_node = GetRootConstant(RootIndex::kUndefinedValue);
    } else {
      if (!locales.IsString()) return {};
      compiler::StringRef sref = locales.AsString();
      std::optional<Handle<String>> maybe_locales_handle =
          sref.ObjectIfContentAccessible(broker());
      if (!maybe_locales_handle) return {};
      locales_handle = *maybe_locales_handle;
      locales_node = args[1];
    }
  } else {
    locales_handle = factory->undefined_value();
    locales_node = GetRootConstant(RootIndex::kUndefinedValue);
  }

  if (args.count() > 2) {
    compiler::OptionalHeapObjectRef maybe_options =
        TryGetConstant<HeapObject>(args[2]);
    if (!maybe_options) return {};
    if (!maybe_options.value().equals(undefined_ref)) return {};
  }

  DCHECK(!locales_handle.is_null());
  DCHECK_NOT_NULL(locales_node);

  if (Intl::CompareStringsOptionsFor(local_isolate(), locales_handle,
                                     factory->undefined_value()) !=
      Intl::CompareStringsOptions::kTryFastPath) {
    return {};
  }
  return AddNewNode<StringLocaleCompareIntl>(
      {GetConstant(target), GetValueOrUndefined(args.receiver()), args[0],
       locales_node});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeToLowerCaseIntl(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_ABORT(BuildCheckString(receiver));
  return AddNewNode<StringToLowerCaseIntl>({receiver});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeToUpperCaseIntl(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_ABORT(BuildCheckString(receiver));
  return AddNewNode<StringToUpperCaseIntl>({receiver});
}
#endif  // V8_INTL_SUPPORT

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::TryReduceGetContinuationPreservedEmbedderData(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return AddNewNode<GetContinuationPreservedEmbedderData>({});
}

template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::TryReduceSetContinuationPreservedEmbedderData(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.count() == 0) return {};

  RETURN_IF_ABORT(AddNewNode<SetContinuationPreservedEmbedderData>({args[0]}));
  return GetRootConstant(RootIndex::kUndefinedValue);
}
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::GetSmiValue(
    ValueNode* value, UseReprHintRecording record_use_repr_hint) {
  if (V8_LIKELY(record_use_repr_hint == UseReprHintRecording::kRecord)) {
    value->MaybeRecordUseReprHint(UseRepresentation::kTagged);
  }

  if (!NodeTypeCanBe(GetType(value), NodeType::kSmi)) {
    return EmitUnconditionalDeopt(DeoptimizeReason::kNotASmi);
  }

  ValueRepresentation representation =
      value->properties().value_representation();
  if (IsTagged(representation)) {
    return BuildCheckSmi(value);
  }

  NodeInfo* node_info = GetOrCreateInfoFor(value);
  auto& alternative = node_info->alternative();

  if (ValueNode* alt = alternative.tagged()) {
    DCHECK_IMPLIES(alt->is_conversion(), !alt->is_tagged_pointer());
    return BuildCheckSmi(alt);
  }

  switch (representation) {
    case ValueRepresentation::kInt32: {
      if (NodeTypeIsSmi(node_info->type())) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagInt32>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<CheckedSmiTagInt32>({value}));
    }
    case ValueRepresentation::kUint32: {
      if (NodeTypeIsSmi(node_info->type())) {
        return alternative.set_tagged(
            AddNewNodeNoInputConversion<UnsafeSmiTagUint32>({value}));
      }
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<CheckedSmiTagUint32>({value}));
    }
    case ValueRepresentation::kFloat64: {
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<CheckedSmiTagFloat64>({value}));
    }
    case ValueRepresentation::kHoleyFloat64: {
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<CheckedSmiTagHoleyFloat64>({value}));
    }
    case ValueRepresentation::kIntPtr:
      return alternative.set_tagged(
          AddNewNodeNoInputConversion<CheckedSmiTagIntPtr>({value}));
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateHeapNumber(ValueNode* value) {
  DCHECK(value->is_float64());
  using Shape = VirtualHeapNumberShape;
  int slot_count = Shape::header_slot_count;
  SBXCHECK_EQ(slot_count, 2);
  compiler::MapRef map = broker()->heap_number_map();
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(HeapNumber, value_), value);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateUninitializedHeapNumber() {
  using Shape = VirtualHeapNumberShape;
  int slot_count = Shape::header_slot_count;
  SBXCHECK_EQ(slot_count, 2);
  compiler::MapRef map = broker()->uninitialized_heap_number_map();
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(HeapNumber, value_), GetFloat64Constant(Float64(0.0)));
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateConsString(ValueNode* map,
                                                      ValueNode* length,
                                                      ValueNode* first,
                                                      ValueNode* second) {
  using Shape = VirtualConsStringShape;
  int slot_count = Shape::header_slot_count;
  SBXCHECK_EQ(slot_count, 5);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout,
      compiler::OptionalMapRef{}, slot_count);
  vobj->set(offsetof(HeapObject, map_), map);
  vobj->set(offsetof(ConsString, raw_hash_field_),
            GetInt32Constant(Name::kEmptyHashField));
  vobj->set(offsetof(ConsString, length_), length);
  vobj->set(offsetof(ConsString, first_), first);
  vobj->set(offsetof(ConsString, second_), second);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSObject(compiler::MapRef map) {
  using Shape = VirtualJSObjectShape;
  DCHECK(!map.is_dictionary_map());
  DCHECK(!map.IsInobjectSlackTrackingInProgress());
  int slot_count = map.instance_size() / kTaggedSize;
  SBXCHECK_GE(slot_count, 3);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));

  // Initialize all in-object property slots to undefined.
  if (map.GetInObjectProperties() > 0) {
    ValueNode* undefined = GetRootConstant(RootIndex::kUndefinedValue);
    for (int i = 0; i < map.GetInObjectProperties(); i++) {
      vobj->set(map.GetInObjectPropertyOffset(i), undefined);
    }
  }

  return vobj;
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::CreateJSArray(compiler::MapRef map,
                                                 int instance_size,
                                                 ValueNode* length) {
  using Shape = VirtualJSArrayShape;
  int slot_count = instance_size / kTaggedSize;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSArray, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  // Either the value is a Smi already, or we force a conversion to Smi and
  // cache the value in its alternative representation node.
  // TODO(454485895): Consider removing this workaround since
  // HoleyFloat64ToTagged now canonicalizes by default.
  RETURN_IF_ABORT(GetSmiValue(length));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSArray, length_), length);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSStringWrapper(ValueNode* value) {
  using Shape = VirtualJSPrimitiveWrapperShape;
  compiler::MapRef map =
      broker()->target_native_context().string_function(broker()).initial_map(
          broker());
  int slot_count = Shape::header_slot_count;
  SBXCHECK_EQ(slot_count, 4);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSPrimitiveWrapper, value_), value);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSArrayIterator(
    compiler::MapRef map, ValueNode* iterated_object, IterationKind kind) {
  using Shape = VirtualJSArrayIteratorShape;
  int slot_count = Shape::header_slot_count;
  SBXCHECK_EQ(slot_count, 6);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSArrayIterator, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSArrayIterator, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSArrayIterator, iterated_object_), iterated_object);
  vobj->set(offsetof(JSArrayIterator, next_index_), GetInt32Constant(0));
  vobj->set(offsetof(JSArrayIterator, kind_),
            GetSmiConstant(static_cast<int>(kind)));
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSConstructor(
    compiler::JSFunctionRef constructor) {
  DCHECK(constructor.has_initial_map(broker()));
  using Shape = VirtualJSObjectShape;
  // TODO(jgruber): SlackTrackingPrediction should store the initial_map.
  compiler::SlackTrackingPrediction prediction =
      broker()->dependencies()->DependOnInitialMapInstanceSizePrediction(
          constructor);
  compiler::MapRef map = constructor.initial_map(broker());
  int slot_count = prediction.instance_size() / kTaggedSize;
  SBXCHECK_GE(slot_count, 3);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  if (prediction.inobject_property_count() != 0) {
    ValueNode* undefined = GetRootConstant(RootIndex::kUndefinedValue);
    for (int i = 0; i < prediction.inobject_property_count(); i++) {
      vobj->set(map.GetInObjectPropertyOffset(i), undefined);
    }
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSFunction(
    compiler::MapRef map, compiler::SharedFunctionInfoRef shared_function_info,
    compiler::FeedbackCellRef feedback_cell, ValueNode* context,
    ValueNode* dispatch_handle,
    compiler::OptionalContextRef specialization_context,
    ContextScopeInfo context_scope_info) {
  DCHECK(!map.IsInobjectSlackTrackingInProgress());
  DCHECK(!map.is_dictionary_map());
  const bool has_prototype =
      InstanceTypeChecker::IsJSFunctionWithPrototype(map.instance_type());
  const vobj::ObjectLayout* layout =
      has_prototype ? &VirtualJSFunctionWithPrototypeShape::kObjectLayout
                    : &VirtualJSFunctionWithoutPrototypeShape::kObjectLayout;
  const int inobject_properties = map.GetInObjectProperties();
  const int slot_count = layout->header_fields.length() + inobject_properties;

  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), layout, map, slot_count);
  DCHECK_EQ(vobj->size(), static_cast<size_t>(map.instance_size()));
  vobj->set_specialization_context_data(
      zone()->template New<VirtualObject::SpecializationContextData>(
          specialization_context, context_scope_info));

  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSFunction, dispatch_handle_), dispatch_handle);
#if TAGGED_SIZE_8_BYTES
  vobj->set(JSFunction::kPaddingOffset, GetInt32Constant(0));
#endif  // TAGGED_SIZE_8_BYTES
  vobj->set(offsetof(JSFunction, shared_function_info_),
            GetConstant(shared_function_info));
  vobj->set(offsetof(JSFunction, context_), context);
  vobj->set(offsetof(JSFunction, feedback_cell_), GetConstant(feedback_cell));
  if (has_prototype) {
    vobj->set(offsetof(JSFunctionWithPrototype, prototype_or_initial_map_),
              GetRootConstant(RootIndex::kTheHoleValue));
  }
  if (inobject_properties != 0) {
    ValueNode* undefined = GetRootConstant(RootIndex::kUndefinedValue);
    for (int i = 0; i < inobject_properties; i++) {
      vobj->set(map.GetInObjectPropertyOffset(i), undefined);
    }
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateFixedArray(
    base::Vector<ValueNode* const> values) {
  const compiler::MapRef& map = broker()->fixed_array_map();

  using Shape = VirtualFixedArrayShape;
  int length = values.length();
  DCHECK_NE(length, 0);  // Use kEmptyFixedArray instead.
  DCHECK_EQ(FixedArray::SizeFor(length) % FieldSizeOf(Shape::kBodyFieldType),
            0);
#if TAGGED_SIZE_8_BYTES
  // FixedArray header fields are: map, length, optional_padding
  DCHECK_EQ(Shape::header_slot_count, 3);
#else
  // FixedArray header fields are: map, length
  DCHECK_EQ(Shape::header_slot_count, 2);
#endif  // TAGGED_SIZE_8_BYTES
  DCHECK_EQ(length,
            (FixedArray::SizeFor(length) - FixedArrayBase::kHeaderSize) /
                FieldSizeOf(Shape::kBodyFieldType));

  int slot_count = Shape::header_slot_count + length;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  DCHECK_EQ(vobj->size(), FixedArray::SizeFor(length));

  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(FixedArrayBase::kLengthOffset, GetInt32Constant(length));
#if TAGGED_SIZE_8_BYTES
  vobj->set(FixedArrayBase::kPaddingOffset, GetInt32Constant(0));
#endif  // TAGGED_SIZE_8_BYTES
  for (int i = 0; i < length; i++) {
    DCHECK_NOT_NULL(values[i]);
    vobj->set(FixedArray::OffsetOfElementAt(i), values[i]);
  }

  return vobj;
}

template <typename BaseT>
template <typename Shape>
VirtualObject* MaglevReducer<BaseT>::CreateFixedDoubleArray(
    base::Vector<ValueNode* const> values) {
  static_assert(std::is_same_v<Shape, VirtualFixedDoubleArrayShape> ||
                std::is_same_v<Shape, VirtualHoleyFixedDoubleArrayShape>);
  compiler::MapRef map = broker()->fixed_double_array_map();

  using T = FixedDoubleArray;
  uint32_t length = values.length();
  DCHECK_NE(length, 0);  // Use kEmptyFixedArray instead.
  if constexpr (Shape::kBodyFieldType == vobj::FieldType::kFloat64) {
    DCHECK(std::ranges::all_of(values,
                               [](ValueNode* v) { return v->is_float64(); }));
  } else {
    // Only constants may carry hole or undefined NaNs, see ConvertForField.
    DCHECK(std::ranges::all_of(values, [](ValueNode* v) {
      return !v->is_holey_float64() || v->Is<HoleyFloat64Constant>();
    }));
  }

  int slot_count = Shape::header_slot_count + length;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  DCHECK_EQ(vobj->size(), T::SizeFor(length));

#if TAGGED_SIZE_8_BYTES
  DCHECK_EQ(Shape::header_slot_count, 3);
#else
  DCHECK_EQ(Shape::header_slot_count, 2);
#endif  // TAGGED_SIZE_8_BYTES
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(FixedArrayBase::kLengthOffset, GetInt32Constant(length));
#if TAGGED_SIZE_8_BYTES
  vobj->set(FixedArrayBase::kPaddingOffset, GetInt32Constant(0));
#endif  // TAGGED_SIZE_8_BYTES
  for (uint32_t i = 0; i < length; i++) {
    vobj->set(T::OffsetOfElementAt(i), values[i]);
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateFixedDoubleArray(
    base::Vector<ValueNode* const> values) {
  // The shape follows the backing store contents, not the ElementsKind. Only
  // holes and undefined are HoleyFloat64.
  return std::ranges::any_of(values,
                             [](ValueNode* v) { return v->is_holey_float64(); })
             ? CreateFixedDoubleArray<VirtualHoleyFixedDoubleArrayShape>(values)
             : CreateFixedDoubleArray<VirtualFixedDoubleArrayShape>(values);
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateContext(
    compiler::MapRef map, int length, compiler::ScopeInfoRef scope_info,
    ValueNode* previous_context, ValueNode* extension) {
  using Shape = ContextShape;
  SBXCHECK_GE(length, Context::MIN_CONTEXT_SLOTS);
  DCHECK_EQ(Context::SizeFor(length) % FieldSizeOf(Shape::kBodyFieldType), 0);
  DCHECK_EQ(Shape::header_slot_count + length,
            Context::SizeFor(length) / FieldSizeOf(Shape::kBodyFieldType));

  int slot_count = Shape::header_slot_count + length;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);

  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(Context, length_), GetSmiConstant(length));
  vobj->set(Context::OffsetOfElementAt(Context::SCOPE_INFO_INDEX),
            GetConstant(scope_info));
  vobj->set(Context::OffsetOfElementAt(Context::PREVIOUS_INDEX),
            previous_context);
  int index = Context::PREVIOUS_INDEX + 1;
  if (extension != nullptr) {
    SBXCHECK_GE(length, Context::MIN_CONTEXT_EXTENDED_SLOTS);
    vobj->set(Context::OffsetOfElementAt(Context::EXTENSION_INDEX), extension);
    index++;
  }
  for (; index < length; index++) {
    vobj->set(Context::OffsetOfElementAt(index),
              GetRootConstant(RootIndex::kUndefinedValue));
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateArgumentsObject(
    compiler::MapRef map, ValueNode* length, ValueNode* elements,
    std::optional<ValueNode*> callee) {
  using Shape = VirtualJSObjectShape;
  DCHECK_EQ(JSSloppyArgumentsObject::kLengthOffset, offsetof(JSArray, length_));
  DCHECK_EQ(JSStrictArgumentsObject::kLengthOffset, offsetof(JSArray, length_));
  int slot_count = map.instance_size() / kTaggedSize;
  SBXCHECK_EQ(slot_count, callee.has_value() ? 5 : 4);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSArray, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_), elements);
  CHECK(length->Is<Int32Constant>() || length->Is<ArgumentsLength>() ||
        length->Is<RestLength>());
  vobj->set(offsetof(JSArray, length_), length);
  if (callee.has_value()) {
    vobj->set(JSSloppyArgumentsObject::kCalleeOffset, callee.value());
  }
  DCHECK(vobj->map()->IsJSArgumentsObjectMap() || vobj->map()->IsJSArrayMap());
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateMappedArgumentsElements(
    compiler::MapRef map, int mapped_count, ValueNode* context,
    ValueNode* unmapped_elements) {
  using Shape = VirtualSloppyArgumentsElementsShape;
  int slot_count = Shape::header_slot_count + mapped_count;
#if TAGGED_SIZE_8_BYTES
  DCHECK_EQ(Shape::header_slot_count, 5);
#else
  DCHECK_EQ(Shape::header_slot_count, 4);
#endif  // TAGGED_SIZE_8_BYTES
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(SloppyArgumentsElements, length_),
            GetInt32Constant(mapped_count));
#if TAGGED_SIZE_8_BYTES
  vobj->set(offsetof(SloppyArgumentsElements, optional_padding_),
            GetInt32Constant(0));
#endif  // TAGGED_SIZE_8_BYTES
  vobj->set(offsetof(SloppyArgumentsElements, context_), context);
  vobj->set(offsetof(SloppyArgumentsElements, arguments_), unmapped_elements);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateRegExpLiteralObject(
    compiler::MapRef map, compiler::RegExpBoilerplateDescriptionRef literal) {
  using Shape = VirtualJSRegExpShape;
  DCHECK_EQ(JSRegExp::Size(), JSRegExp::kLastIndexOffset + kTaggedSize);
  int slot_count = Shape::header_slot_count + JSRegExp::kInObjectFieldCount;
  SBXCHECK_EQ(slot_count, 6);
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSRegExp, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(
      offsetof(JSRegExp, data_),
      GetTrustedConstant(literal.data(broker()), kRegExpDataTrustedPointerTag));
  vobj->set(offsetof(JSRegExp, flags_), GetInt32Constant(literal.flags()));
  vobj->set(JSRegExp::kLastIndexOffset,
            GetInt32Constant(JSRegExp::kInitialLastIndexValue));
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSGeneratorObject(
    compiler::MapRef map, int instance_size, ValueNode* context,
    ValueNode* closure, ValueNode* receiver, ValueNode* register_file) {
  InstanceType instance_type = map.instance_type();
  DCHECK(instance_type == JS_GENERATOR_OBJECT_TYPE ||
         instance_type == JS_ASYNC_GENERATOR_OBJECT_TYPE);
  const bool is_async = instance_type == JS_ASYNC_GENERATOR_OBJECT_TYPE;
  const vobj::ObjectLayout* object_layout =
      is_async ? &VirtualJSAsyncGeneratorObjectShape::kObjectLayout
               : &VirtualJSGeneratorObjectShape::kObjectLayout;

  int slot_count = instance_size / kTaggedSize;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), object_layout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSGeneratorObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSGeneratorObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSGeneratorObject, context_), context);
  vobj->set(offsetof(JSGeneratorObject, function_), closure);
  vobj->set(offsetof(JSGeneratorObject, receiver_), receiver);
  vobj->set(offsetof(JSGeneratorObject, input_),
            GetRootConstant(RootIndex::kUndefinedValue));
  vobj->set(offsetof(JSGeneratorObject, resume_mode_),
            GetInt32Constant(JSGeneratorObject::kNext));
  vobj->set(offsetof(JSGeneratorObject, continuation_),
            GetInt32Constant(JSGeneratorObject::kGeneratorExecuting));
  vobj->set(offsetof(JSGeneratorObject, parameters_and_registers_),
            register_file);
  if (is_async) {
    vobj->set(offsetof(JSAsyncGeneratorObject, queue_),
              GetRootConstant(RootIndex::kUndefinedValue));
    vobj->set(offsetof(JSAsyncGeneratorObject, is_awaiting_),
              GetInt32Constant(0));
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSAsyncFunctionObject(
    ValueNode* context, ValueNode* closure, ValueNode* receiver,
    ValueNode* register_file, ValueNode* promise) {
  compiler::MapRef map =
      broker()->target_native_context().async_function_object_map(broker());
  const vobj::ObjectLayout* object_layout =
      &VirtualJSAsyncFunctionObjectShape::kObjectLayout;

  constexpr int slot_count = sizeof(JSAsyncFunctionObject) / kTaggedSize;
  static_assert(slot_count == 13,
                "If the number of slots in JSAsyncFunctionObject changes, then "
                "the additional slots need to be initialized below");

  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), object_layout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSAsyncFunctionObject, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSAsyncFunctionObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSAsyncFunctionObject, context_), context);
  vobj->set(offsetof(JSAsyncFunctionObject, function_), closure);
  vobj->set(offsetof(JSAsyncFunctionObject, receiver_), receiver);
  vobj->set(offsetof(JSAsyncFunctionObject, input_),
            GetRootConstant(RootIndex::kUndefinedValue));
  vobj->set(offsetof(JSAsyncFunctionObject, resume_mode_),
            GetInt32Constant(JSGeneratorObject::kNext));
  vobj->set(offsetof(JSAsyncFunctionObject, continuation_),
            GetInt32Constant(JSGeneratorObject::kGeneratorExecuting));
  vobj->set(offsetof(JSAsyncFunctionObject, parameters_and_registers_),
            register_file);
  vobj->set(offsetof(JSAsyncFunctionObject, promise_), promise);
  vobj->set(offsetof(JSAsyncFunctionObject, await_resolve_closure_),
            GetRootConstant(RootIndex::kUndefinedValue));
  vobj->set(offsetof(JSAsyncFunctionObject, await_reject_closure_),
            GetRootConstant(RootIndex::kUndefinedValue));

  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSPromiseObject() {
  compiler::MapRef promise_map =
      broker()->target_native_context().promise_function(broker()).initial_map(
          broker());
  int instance_size = promise_map.instance_size();
  int slot_count = instance_size / kTaggedSize;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(),
      &VirtualJSPromiseObjectShape::kObjectLayout, promise_map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(promise_map));
  vobj->set(offsetof(JSPromise, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSPromise, reactions_or_result_), GetSmiConstant(0));
  static_assert(v8::Promise::kPending == 0);
  vobj->set(offsetof(JSPromise, flags_), GetSmiConstant(0));
  static_assert(sizeof(JSPromise) == 5 * kTaggedSize);
  for (int offset = sizeof(JSPromise);
       offset < static_cast<int>(sizeof(JSPromise)) +
                    v8::Promise::kEmbedderFieldCount * kEmbedderDataSlotSize;
       offset += kTaggedSize) {
    vobj->set(offset, GetSmiConstant(0));
  }
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateAsyncResumeTask(ValueNode* generator,
                                                           ValueNode* value,
                                                           ValueNode* kind) {
  compiler::MapRef map = broker()->async_resume_task_map();
  int instance_size = map.instance_size();
  int slot_count = instance_size / kTaggedSize;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(),
      &VirtualAsyncResumeTaskShape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  ValueNode* cped =
      AddNewNodeNoInputConversion<GetContinuationPreservedEmbedderData>({});
  vobj->set(ObjectTraits<Microtask>::kContinuationPreservedEmbedderDataOffset,
            cped);
#endif
  vobj->set(ObjectTraits<AsyncResumeTask>::kGeneratorOffset, generator);
  vobj->set(ObjectTraits<AsyncResumeTask>::kValueOffset, value);
  vobj->set(ObjectTraits<AsyncResumeTask>::kKindOffset, kind);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSIteratorResult(
    compiler::MapRef map, ValueNode* value, ValueNode* done) {
  using Shape = VirtualJSIteratorResultShape;
  static_assert(JSIteratorResult::kSize == 5 * kTaggedSize);
  int slot_count = Shape::header_slot_count;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSIteratorResult, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSObject, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(JSIteratorResult::kValueOffset, value);
  vobj->set(JSIteratorResult::kDoneOffset, done);
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSStringIterator(
    compiler::MapRef map, ValueNode* string) {
  using Shape = VirtualJSStringIteratorShape;
  static_assert(sizeof(JSStringIterator) == 5 * kTaggedSize);
  int slot_count = Shape::header_slot_count;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSStringIterator, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSStringIterator, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSStringIterator, string_), string);
  vobj->set(offsetof(JSStringIterator, index_), GetInt32Constant(0));
  return vobj;
}

template <typename BaseT>
VirtualObject* MaglevReducer<BaseT>::CreateJSCollectionIterator(
    compiler::MapRef map, ValueNode* table) {
  using Shape = VirtualJSCollectionIteratorShape;
  static_assert(sizeof(JSMapIterator) == 5 * kTaggedSize);
  static_assert(sizeof(JSSetIterator) == 5 * kTaggedSize);
  int slot_count = Shape::header_slot_count;
  VirtualObject* vobj = NodeBase::New<VirtualObject>(
      zone(), 0, NewObjectId(), zone(), &Shape::kObjectLayout, map, slot_count);
  vobj->set(offsetof(HeapObject, map_), GetConstant(map));
  vobj->set(offsetof(JSCollectionIterator, properties_or_hash_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSCollectionIterator, elements_),
            GetRootConstant(RootIndex::kEmptyFixedArray));
  vobj->set(offsetof(JSCollectionIterator, table_), table);
  vobj->set(offsetof(JSCollectionIterator, index_), GetInt32Constant(0));
  return vobj;
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReducePromiseThenImpl(
    const char* trace_name, CallArguments& args, ValueNode* on_fulfilled,
    ValueNode* on_rejected, bool needs_then_protector) {
  DCHECK(args.mode() == CallArguments::kDefault);
  if (!CanSpeculateCall()) return {};
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - no receiver");
    return {};
  }
  ValueNode* receiver = GetValueOrUndefined(args.receiver());

  compiler::JSObjectRef promise_prototype =
      broker()->target_native_context().promise_prototype(broker());
  MapInference<MaglevReducer<BaseT>> inference(this, receiver);
  auto possible_maps = inference.TryGetPossibleMaps();
  if (!possible_maps) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - unknown receiver map");
    return {};
  }
  if (possible_maps->is_empty()) {
    return ReduceResult::DoneWithAbort();
  }
  for (compiler::MapRef map : *possible_maps) {
    if (!map.IsJSPromiseMap() ||
        !map.prototype(broker()).equals(promise_prototype)) {
      TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                             << " - not an initial-prototype JSPromise map");
      return {};
    }
  }

  // Non-callable reactions behave like undefined; the fast path only covers
  // arguments that are statically callable or undefined.
  ValueNode* undefined_value = GetRootConstant(RootIndex::kUndefinedValue);
  auto check_callable_or_undefined = [&](ValueNode* value) {
    if (value == undefined_value) return CheckTypeResult::kTrue;
    return CheckType(value, NodeType::kCallable);
  };
  bool is_fulfilled_callable;
  CHECK_TYPE_OR_ABORT(is_fulfilled_callable,
                      check_callable_or_undefined(on_fulfilled));
  if (!is_fulfilled_callable) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - on_fulfilled not callable");
    return {};
  }
  bool is_rejected_callable;
  CHECK_TYPE_OR_ABORT(is_rejected_callable,
                      check_callable_or_undefined(on_rejected));
  if (!is_rejected_callable) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - on_rejected not callable");
    return {};
  }

  // PromiseThenProtector is only required when the caller desugars to a
  // dynamic `then` lookup (e.g. catch/finally); direct Promise.prototype.then
  // invocations dispatch elsewhere if monkeypatched.
  if (needs_then_protector &&
      !broker()->dependencies()->DependOnPromiseThenProtector()) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - promise then protector");
    return {};
  }
  if (!broker()->dependencies()->DependOnPromiseHookProtector()) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - promise hook protector");
    return {};
  }
  if (!broker()->dependencies()->DependOnPromiseSpeciesProtector()) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << trace_name
                           << " - species protector");
    return {};
  }

  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  VirtualObject* result_vobj = CreateJSPromiseObject();
  ValueNode* result_promise;
  GET_VALUE_OR_ABORT(result_promise, BuildInlinedAllocation(result_vobj));

  ValueNode* native_context = GetConstant(broker()->target_native_context());
  return BuildCallBuiltin<Builtin::kPerformPromiseThen>(
      native_context, {receiver, on_fulfilled, on_rejected, result_promise});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReducePromisePrototypeCatch(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.mode() != CallArguments::kDefault) return {};
  ValueNode* undefined_value = GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* on_fulfilled = undefined_value;
  ValueNode* on_rejected =
      args.count() > 0 ? args[0]->UnwrapAliases() : undefined_value;
  return TryReducePromiseThenImpl("Promise.prototype.catch", args, on_fulfilled,
                                  on_rejected, /*needs_then_protector=*/true);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReducePromisePrototypeThen(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (args.mode() != CallArguments::kDefault) return {};
  ValueNode* undefined_value = GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* on_fulfilled =
      args.count() > 0 ? args[0]->UnwrapAliases() : undefined_value;
  ValueNode* on_rejected =
      args.count() > 1 ? args[1]->UnwrapAliases() : undefined_value;
  return TryReducePromiseThenImpl("Promise.prototype.then", args, on_fulfilled,
                                  on_rejected, /*needs_then_protector=*/false);
}

// Like JSNativeContextSpecialization::ReduceJSResolvePromise: returns true
// if {value} provably has no "then" property, in which case ResolvePromise
// can be strength-reduced to FulfillPromise.
template <typename BaseT>
bool MaglevReducer<BaseT>::CanElideResolvePromiseThenLookup(ValueNode* value) {
  SmallZoneVector<compiler::MapRef, 4> maps(zone());
  compiler::OptionalMapRef constant_stable_map;
  if (compiler::OptionalHeapObjectRef c = TryGetConstant<HeapObject>(value)) {
    compiler::MapRef map = c->map(broker());
    if (!map.is_stable()) return false;
    constant_stable_map = map;
    maps.push_back(map);
  } else {
    MapInference<MaglevReducer<BaseT>> inference(
        this, value, MapInference<MaglevReducer<BaseT>>::kOnlyFresh);
    auto possible_maps = inference.TryGetPossibleMaps();
    if (!possible_maps.has_value() || possible_maps->is_empty()) return false;
    for (compiler::MapRef map : *possible_maps) {
      maps.push_back(map);
    }
  }

  // Callers use a successful elision to also skip identity-based spec steps
  // (the self-resolution cycle check in ResolvePromise, PromiseResolve's
  // identity return in Promise.resolve), reasoning that a promise resolution
  // would have "then". That does not hold for a JSPromise whose prototype
  // chain was mutated, so refuse promise values explicitly; instance types
  // are immutable per object, so this needs no map stability.
  ZoneVector<compiler::PropertyAccessInfo> access_infos(zone());
  compiler::AccessInfoFactory access_info_factory(broker(), zone());
  for (compiler::MapRef map : maps) {
    if (map.IsJSPromiseMap()) return false;
    // No map check protects us here, so a deprecated map could still show up
    // at runtime.
    if (map.is_deprecated()) return false;
    access_infos.push_back(broker()->GetPropertyAccessInfo(
        map, broker()->then_string(), compiler::AccessMode::kLoad));
  }
  compiler::PropertyAccessInfo access_info =
      access_info_factory.FinalizePropertyAccessInfosAsOne(
          access_infos, compiler::AccessMode::kLoad);

  // TODO(v8:11457) Support dictionary mode prototypes here.
  if (access_info.IsInvalid() || access_info.HasDictionaryHolder()) {
    return false;
  }
  if (!access_info.IsNotFound()) return false;

  if (constant_stable_map.has_value()) {
    broker()->dependencies()->DependOnStableMap(*constant_stable_map);
  }
  broker()->dependencies()->DependOnStablePrototypeChains(
      access_info.lookup_start_object_maps(), kStartAtPrototype);
  return true;
}

template <typename BaseT>
bool MaglevReducer<BaseT>::IsOriginalRegExpPrototypeMethod(
    compiler::MapRef regexp_initial_map, compiler::NameRef name,
    compiler::JSFunctionRef original) {
  compiler::PropertyAccessInfo access_info = broker()->GetPropertyAccessInfo(
      regexp_initial_map, name, compiler::AccessMode::kLoad);
  if (access_info.IsInvalid() || !access_info.IsFastDataConstant()) {
    return false;
  }
  compiler::OptionalJSObjectRef holder = access_info.holder();
  if (!holder.has_value()) return false;
  if (access_info.field_representation().IsDouble()) return false;
  compiler::OptionalObjectRef value =
      TryFoldLoadConstantDataField(holder.value(), access_info);
  if (!value.has_value() || !value->equals(original)) return false;
  // This includes the dependency on the field staying constant.
  access_info.RecordDependencies(broker()->dependencies());
  broker()->dependencies()->DependOnStablePrototypeChains(
      access_info.lookup_start_object_maps(), kStartAtPrototype,
      holder.value());
  return true;
}

template <typename BaseT>
MaybeReduceResult
MaglevReducer<BaseT>::TryGetKnownNonNegativeSmiRegExpLastIndex(
    ValueNode* regexp) {
  ValueNode* val;
  GET_VALUE_OR_BAIL(
      val, TryReuseKnownPropertyLoad(regexp, broker()->lastIndex_string()));
  // Only reuse values guaranteed Smi-canonicalized in memory (see
  // BuildCheckRegExpLastIndex and TODO(496266449) below).
  if (val->is_tagged() && !val->Is<SmiConstant>()) {
    return {};
  }
  NodeType type = GetType(val);
  if (IsEmptyNodeType(type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (NodeTypeIs(type, NodeType::kSmi, NodeTypeIsVariant::kDefault)) {
    if (auto cst = TryGetInt32Constant(val);
        cst.has_value() && *cst >= 0 && Smi::IsValid(*cst)) {
      return GetInt32Constant(*cst);
    }
  }
  return {};
}

template <typename BaseT>
ReduceResult MaglevReducer<BaseT>::BuildCheckRegExpLastIndex(
    ValueNode* regexp) {
  ValueNode* last_index;
  MaybeReduceResult known_last_index =
      TryReuseKnownPropertyLoad(regexp, broker()->lastIndex_string());
  // Fast RegExp builtins re-read `lastIndex` from memory and require the field
  // itself to hold a Smi, whereas a tagged SSA value (e.g. a Phi later
  // untagged and retagged with Smi canonicalization) can pass a numeric Smi
  // check while memory holds a non-canonical HeapNumber(0.0). Only reuse cached
  // values guaranteed to have been stored Smi-canonicalized.
  // TODO(496266449): Revisit once `kTagged` is split into `kTaggedSigned` and
  // `kTaggedPointer`.
  if (known_last_index.IsDoneWithValue() &&
      (!known_last_index.value()->is_tagged() ||
       known_last_index.value()->Is<SmiConstant>())) {
    last_index = known_last_index.value();
  } else {
    // Omit `lastIndex` as the load's PropertyKey so MaglevGraphOptimizer cannot
    // forward this load back to a tagged Phi before loop peeling / Phi
    // untagging.
    GET_VALUE_OR_ABORT(
        last_index, BuildLoadTaggedField(regexp, JSRegExp::kLastIndexOffset));
    RecordKnownProperty(regexp, broker()->lastIndex_string(), last_index,
                        PropertyConstness::kMutable,
                        compiler::AccessMode::kLoad);
  }
  RETURN_IF_ABORT(BuildCheckSmi(last_index));
  ValueNode* last_index_int32;
  GET_VALUE_OR_ABORT(last_index_int32, GetInt32(last_index));
  RETURN_IF_ABORT(TryBuildCheckInt32Condition(
      last_index_int32, GetInt32Constant(0), AssertCondition::kGreaterThanEqual,
      DeoptimizeReason::kNotASmi));
  return last_index_int32;
}

template <typename BaseT>
ValueNode* MaglevReducer<BaseT>::TryGetFreshRegExpLiteralData(
    ValueNode* regexp, bool* uses_last_index) {
  if constexpr (ReducerBaseWithAllocationTracking<BaseT>) {
    Allocation* alloc = base_->TryGetNonEscapingAllocation(regexp);
    if (alloc == nullptr) return nullptr;
    VirtualObject* object = alloc->object();
    if (object->object_layout() != &VirtualJSRegExpShape::kObjectLayout) {
      return nullptr;
    }
    // Any write to the regexp would be an escaping use, so it still has the
    // fields of the literal.
    ValueNode* data = object->get(offsetof(JSRegExp, data_));
    DCHECK(V8_ENABLE_SANDBOX_BOOL ? data->Is<TrustedConstant>()
                                  : data->Is<HeapConstant>());
    DCHECK_EQ(
        object->get(JSRegExp::kLastIndexOffset)->Cast<Int32Constant>()->value(),
        JSRegExp::kInitialLastIndexValue);
    // Read the flags from the trusted RegExpData, not from the in-sandbox
    // literal, so that they match the data the builtin executes. They are
    // immutable after initialization.
    compiler::HeapObjectRef data_ref =
        V8_ENABLE_SANDBOX_BOOL ? data->Cast<TrustedConstant>()->object()
                               : data->Cast<HeapConstant>()->object();
    int flags = static_cast<int>(
        OutsideSandboxCast<RegExpData>(*data_ref.object())->flags());
    *uses_last_index = (flags & (JSRegExp::kGlobal | JSRegExp::kSticky)) != 0;
    return data;
  }
  return nullptr;
}

template <typename BaseT>
template <typename CallExec>
ReduceResult MaglevReducer<BaseT>::BuildRegExpExecUnlessQuickCheckRejects(
    ValueNode* regexp, ValueNode* literal_data, ValueNode* subject,
    RegExpExecQuickCheckRejects::Mode mode, RootIndex no_match_result,
    CallExec&& call_exec, ValueNode* known_last_index) {
  ValueNode* last_index = known_last_index;
  if (literal_data == nullptr && last_index == nullptr) {
    GET_VALUE_OR_ABORT(last_index, BuildCheckRegExpLastIndex(regexp));
  }
  // Only Turbolev lowers the quick check. In Maglev code the builtin applies
  // the same filters.
  if (!is_turbolev() || !v8_flags.turbolev_regexp_quick_check) {
    return call_exec();
  }

  ValueNode* rejects;
  if (literal_data != nullptr) {
    // The literal starts at index 0 and its lastIndex is 0 already, so there
    // is nothing to reset on a reject.
    GET_VALUE_OR_ABORT(rejects, AddNewNode<RegExpDataQuickCheckRejects>(
                                    {literal_data, subject}));
  } else {
    GET_VALUE_OR_ABORT(rejects, AddNewNode<RegExpExecQuickCheckRejects>(
                                    {regexp, subject, last_index}, mode));
  }
  return Select(
      [&](BranchBuilder& builder) {
        return BuildBranchIfInt32ToBooleanTrue(builder, rejects);
      },
      [&]() -> ReduceResult { return GetRootConstant(no_match_result); },
      call_exec);
}

template <typename BaseT>
template <typename CallBuiltin, typename CallDataBuiltin>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceFastRegExpPrototypeMethod(
    compiler::JSFunctionRef target, CallArguments& args,
    std::string_view method_name, compiler::OptionalJSFunctionRef original_exec,
    RootIndex no_match_result, CallBuiltin&& call_builtin,
    CallDataBuiltin&& call_data_builtin) {
  const bool can_speculate = CanSpeculateCall();
  if (v8_flags.force_slow_path) return {};

  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << method_name
                           << " - no receiver");
    return {};
  }
  if (args.count() < 1) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << method_name
                           << " - no string argument");
    return {};
  }

  compiler::NativeContextRef native_context = broker()->target_native_context();
  // All callers into TryReduceBuiltin guard that target belongs to
  // target_native_context (MaglevGraphBuilder::TryReduceBuiltin,
  // MaglevGraphOptimizer::VisitCall, and CallKnownBuiltin creation).
  DCHECK(target.native_context(broker()).equals(native_context));
  compiler::MapRef regexp_initial_map =
      native_context.regexp_function(broker()).initial_map(broker());

  ValueNode* receiver = args.receiver();
  // Without call speculation we can only reduce if no eager deopt checks are
  // needed (fresh initial map and already-validated lastIndex, plus a
  // non-deopting string check if the subject isn't statically known String).
  MapInference<MaglevReducer<BaseT>> inference(
      this, receiver,
      can_speculate && V8_LIKELY(v8_flags.maglev_use_unreliable_maps)
          ? MapInference<MaglevReducer<BaseT>>::kAll
          : MapInference<MaglevReducer<BaseT>>::kOnlyFresh);
  auto possible_receiver_maps = inference.TryGetPossibleMaps();
  if (!possible_receiver_maps) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << method_name
                           << " - unknown receiver map");
    return {};
  }
  if (possible_receiver_maps->is_empty()) {
    return ReduceResult::DoneWithAbort();
  }
  // Together with the lastIndex check, this is IsFastRegExpNoPrototype. The
  // builtins read the flags off the regexp, so the prototype only matters to
  // a method that looks up exec.
  if (possible_receiver_maps->size() != 1 ||
      !possible_receiver_maps->at(0).equals(regexp_initial_map)) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << method_name
                           << " - not the initial RegExp map");
    return {};
  }

  if (original_exec.has_value() &&
      !IsOriginalRegExpPrototypeMethod(
          regexp_initial_map, broker()->exec_string(), original_exec.value())) {
    TRACE(TraceColor::kRed << "! Failed to reduce " << method_name
                           << " - exec was replaced");
    return {};
  }

  // Check for a fresh literal before InsertMapChecks can add an escaping use.
  bool literal_uses_last_index = false;
  ValueNode* literal_data =
      TryGetFreshRegExpLiteralData(receiver, &literal_uses_last_index);
  ValueNode* string = args[0];
  auto build_fast = [&](ValueNode* known_last_index = nullptr) -> ReduceResult {
    return BuildRegExpExecUnlessQuickCheckRejects(
        receiver, literal_data, string,
        RegExpExecQuickCheckRejects::Mode::kExec, no_match_result,
        [&]() -> ReduceResult {
          if (literal_data != nullptr && !literal_uses_last_index) {
            // The builtin only needs the data, so the literal does not escape.
            return call_data_builtin(GetConstant(native_context), literal_data,
                                     string);
          }
          return call_builtin(GetConstant(native_context), receiver, string);
        },
        known_last_index);
  };

  if (can_speculate) {
    RETURN_IF_ABORT(inference.InsertMapChecks(zone()));
    RETURN_IF_ABORT(BuildCheckString(string));
    return build_fast();
  }

  // Without call speculation, emit no eager deopts: require a possibly-string
  // subject, already-validated lastIndex (or fresh literal), and a runtime
  // typeof check if the subject isn't statically known to be a String.
  NodeType string_type = GetType(string);
  if (IsEmptyNodeType(string_type)) {
    return BuildAbort(AbortReason::kUnreachable);
  }
  if (!NodeTypeCanBe(string_type, NodeType::kString)) {
    return {};
  }
  ValueNode* known_last_index = nullptr;
  if (literal_data == nullptr) {
    GET_VALUE_OR_BAIL(known_last_index,
                      TryGetKnownNonNegativeSmiRegExpLastIndex(receiver));
  }
  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));

  if (NodeTypeIs(string_type, NodeType::kString, NodeTypeIsVariant::kDefault)) {
    return build_fast(known_last_index);
  }

  return Select(
      [&](BranchBuilder& builder) {
        return builder.template Build<BranchIfTypeOf>(
            {string}, interpreter::TestTypeOfFlags::LiteralFlag::kString);
      },
      [&]() { return build_fast(known_last_index); },
      [&]() -> ReduceResult {
        return BuildCallKnownJSFunction(
            target.dispatch_handle(), target.shared(broker()),
            GetConstant(target), GetConstant(target.context(broker())),
            receiver, GetRootConstant(RootIndex::kUndefinedValue), 1,
            [&](int) -> ReduceResult { return GetTaggedValue(string); },
            compiler::FeedbackSource{});
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceRegExpPrototypeTest(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceFastRegExpPrototypeMethod(
      target, args, "RegExp.prototype.test",
      broker()->target_native_context().regexp_exec_function(broker()),
      RootIndex::kFalseValue,
      [&](ValueNode* native_context, ValueNode* regexp, ValueNode* string) {
        return BuildCallBuiltin<Builtin::kRegExpPrototypeTestFast>(
            native_context, {regexp, string});
      },
      [&](ValueNode* native_context, ValueNode* data, ValueNode* string) {
        return BuildCallBuiltin<Builtin::kRegExpTestDataFast>(native_context,
                                                              {data, string});
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceRegExpPrototypeExec(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceFastRegExpPrototypeMethod(
      target, args, "RegExp.prototype.exec", {}, RootIndex::kNullValue,
      [&](ValueNode* native_context, ValueNode* regexp, ValueNode* string) {
        return BuildCallBuiltin<Builtin::kRegExpPrototypeExecFast>(
            native_context, {regexp, string});
      },
      [&](ValueNode* native_context, ValueNode* data, ValueNode* string) {
        return BuildCallBuiltin<Builtin::kRegExpExecDataFast>(native_context,
                                                              {data, string});
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeMatch(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  // Ports the fast path of StringPrototypeMatch: a String receiver and a
  // regexp that passes BranchIfFastRegExpForMatch go to RegExpMatchFast.
  if (!CanSpeculateCall()) return {};
  if (v8_flags.force_slow_path) return {};

  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    TRACE(TraceColor::kRed
          << "! Failed to reduce String.prototype.match - no receiver");
    return {};
  }
  if (args.count() < 1) {
    TRACE(TraceColor::kRed << "! Failed to reduce String.prototype.match - "
                              "no regexp argument");
    return {};
  }

  compiler::NativeContextRef native_context = broker()->target_native_context();
  compiler::MapRef regexp_initial_map =
      native_context.regexp_function(broker()).initial_map(broker());

  ValueNode* regexp = args[0];
  MapInference<MaglevReducer<BaseT>> inference(this, regexp);
  if (auto possible_regexp_maps = inference.TryGetPossibleMaps()) {
    if (possible_regexp_maps->is_empty()) {
      return ReduceResult::DoneWithAbort();
    }
    if (possible_regexp_maps->size() != 1 ||
        !possible_regexp_maps->at(0).equals(regexp_initial_map)) {
      TRACE(TraceColor::kRed << "! Failed to reduce String.prototype.match - "
                                "not the initial RegExp map");
      return {};
    }
  } else {
    // Arguments have no map feedback, and MapInference only knows the map of
    // a constant if it is stable. Speculate on a plain regexp, unless that is
    // known to be wrong.
    compiler::OptionalHeapObjectRef constant =
        TryGetConstant<HeapObject>(regexp);
    const bool maybe_plain_regexp =
        constant.has_value()
            ? !constant->IsAnyHole() &&
                  constant->map(broker()).equals(regexp_initial_map)
            : IsInstanceOfNodeType(regexp_initial_map, GetType(regexp),
                                   broker());
    if (!maybe_plain_regexp) {
      TRACE(TraceColor::kRed << "! Failed to reduce String.prototype.match - "
                                "not a plain RegExp");
      return {};
    }
  }

  // RegExpMatchFast reads the flags off the regexp rather than through the
  // accessors on RegExp.prototype, so the prototype has to be untouched
  // beyond the two methods that are checked by value.
  compiler::MapRef regexp_prototype_map =
      native_context.regexp_prototype_map(broker());
  if (!regexp_prototype_map.is_stable() ||
      !regexp_initial_map.prototype(broker()).map(broker()).equals(
          regexp_prototype_map) ||
      !IsOriginalRegExpPrototypeMethod(
          regexp_initial_map, broker()->exec_string(),
          native_context.regexp_exec_function(broker())) ||
      !IsOriginalRegExpPrototypeMethod(
          regexp_initial_map, broker()->match_symbol(),
          native_context.regexp_match_function(broker()))) {
    TRACE(TraceColor::kRed << "! Failed to reduce String.prototype.match - "
                              "RegExp.prototype was modified");
    return {};
  }
  // The prototype can change concurrently, and the dependencies above are on
  // whatever map it has by the time they are recorded. Depend on the map that
  // was compared.
  broker()->dependencies()->DependOnStableMap(regexp_prototype_map);
  if (!broker()->dependencies()->DependOnRegExpSpeciesProtector()) {
    TRACE(TraceColor::kRed << "! Failed to reduce String.prototype.match - "
                              "RegExp species protector is invalid");
    return {};
  }

  // Check for a fresh literal before the map check can add an escaping use.
  bool literal_uses_last_index = false;
  ValueNode* literal_data =
      TryGetFreshRegExpLiteralData(regexp, &literal_uses_last_index);

  RETURN_IF_ABORT(BuildCheckMaps(regexp, base::VectorOf({regexp_initial_map})));

  ValueNode* receiver = args.receiver();
  RETURN_IF_ABORT(BuildCheckString(receiver));

  return BuildRegExpExecUnlessQuickCheckRejects(
      regexp, literal_data, receiver, RegExpExecQuickCheckRejects::Mode::kMatch,
      RootIndex::kNullValue, [&]() -> ReduceResult {
        if (literal_data != nullptr && !literal_uses_last_index) {
          // Without the global flag, match is exec. The builtin only needs the
          // data, so the literal does not escape.
          return BuildCallBuiltin<Builtin::kRegExpExecDataFast>(
              GetConstant(native_context), {literal_data, receiver});
        }
        return BuildCallBuiltin<Builtin::kRegExpMatchFast>(
            GetConstant(native_context), {regexp, receiver});
      });
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReducePromiseResolveTrampoline(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  // Ports JSCallReducer::ReducePromiseResolveTrampoline combined with
  // JSNativeContextSpecialization::ReduceJSPromiseResolve: Promise.resolve
  // on the %Promise% constructor itself, with a value that provably has no
  // "then" property (which also rules out JSPromise values), produces a
  // fresh fulfilled promise. Allocate it inline instead of going through
  // the PromiseResolveTrampoline and PromiseResolve builtins.
  if (args.mode() != CallArguments::kDefault) return {};
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    TRACE(TraceColor::kRed << "! Failed to reduce Promise.resolve - no "
                              "receiver");
    return {};
  }

  // Only the %Promise% function itself: then the result gets the initial
  // promise map without consulting @@species.
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  compiler::NativeContextRef native_context = broker()->target_native_context();
  compiler::OptionalHeapObjectRef receiver_constant =
      TryGetConstant<HeapObject>(receiver);
  if (!receiver_constant.has_value() ||
      !receiver_constant->equals(native_context.promise_function(broker()))) {
    TRACE(TraceColor::kRed << "! Failed to reduce Promise.resolve - receiver "
                              "is not the Promise function");
    return {};
  }

  ValueNode* value;
  if (args.count() > 0) {
    GET_VALUE_OR_ABORT(value, GetTaggedValue(args[0]));
  } else {
    value = GetRootConstant(RootIndex::kUndefinedValue);
  }

  // The fast path covers values that cannot participate in the implicit
  // "then" chaining: primitives, and objects provably without a "then"
  // property. Thenables stay on the builtin path, and so do promises (the
  // elision helper refuses JSPromise maps), which PromiseResolve would have
  // to return by identity (spec step 1).
  if (!NodeTypeIs(GetType(value), NodeType::kJSPrimitive) &&
      !CanElideResolvePromiseThenLookup(value)) {
    TRACE(TraceColor::kRed << "! Failed to reduce Promise.resolve - value "
                              "could be thenable or a promise");
    return {};
  }

  // Only now that the reduction is committed do we take the promise-hook
  // dependency, so a bail above leaves no dead dependency. This skips the
  // builtin's promise hook and debug notifications.
  if (!broker()->dependencies()->DependOnPromiseHookProtector()) {
    TRACE(TraceColor::kRed << "! Failed to reduce Promise.resolve - promise "
                              "hook protector");
    return {};
  }

  // Allocate the result promise directly in the fulfilled state; a fresh
  // promise has no reactions to trigger.
  VirtualObject* promise = CreateJSPromiseObject();
  promise->set(offsetof(JSPromise, reactions_or_result_), value->Unwrap());
  promise->set(offsetof(JSPromise, flags_),
               GetSmiConstant(v8::Promise::kFulfilled));
  return BuildInlinedAllocation(promise);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceTypedArrayConstructor(
    ValueNode* context, compiler::JSFunctionRef target, ValueNode* new_target,
    CallArguments& args) {
  DCHECK_NOT_NULL(new_target);
  ValueNode* target_node = GetConstant(target);
  ValueNode* arg0 =
      args[0] ? args[0] : GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* arg1 =
      args[1] ? args[1] : GetRootConstant(RootIndex::kUndefinedValue);
  ValueNode* arg2 =
      args[2] ? args[2] : GetRootConstant(RootIndex::kUndefinedValue);

  // The caller (the construct dispatch) is responsible for pushing the
  // construct-stub deopt frame scope.
  DCHECK_NOT_NULL(current_lazy_deopt_scope());
  LazyDeoptFrameScope continuation(
      this, context, Builtin::kGenericLazyDeoptContinuation, target,
      base::VectorOf<ValueNode* const>(
          {GetRootConstant(RootIndex::kTdzHoleValue)}));
  return BuildCallBuiltinWithTaggedInputs<Builtin::kCreateTypedArray>(
      GetConstant(broker()->target_native_context()),
      {target_node, new_target, arg0, arg1, arg2});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryBuildLoadJSCollectionTable(
    CallArguments& args, InstanceType instance_type) {
  if (args.receiver_mode() == ConvertReceiverMode::kNullOrUndefined) {
    return {};
  }
  const bool allow_speculation = CanSpeculateCall();
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  using Inference = MapInference<MaglevReducer<BaseT>>;
  Inference inference = allow_speculation
                            ? Inference(this, receiver)
                            : Inference(this, receiver, Inference::kOnlyFresh);
  auto possible_receiver_maps = inference.TryGetPossibleMaps();
  if (!possible_receiver_maps) return {};
  if (possible_receiver_maps->is_empty()) {
    return allow_speculation
               ? EmitUnconditionalDeopt(DeoptimizeReason::kWrongMap)
               : MaybeReduceResult{};
  }
  if (!std::all_of(possible_receiver_maps->begin(),
                   possible_receiver_maps->end(),
                   [instance_type](compiler::MapRef map) {
                     return map.instance_type() == instance_type;
                   })) {
    return {};
  }
  DCHECK(NodeTypeIs(GetType(receiver), NodeType::kAnyHeapObject));
  RETURN_IF_ABORT(inference.InsertMapChecks(zone()));
  return BuildLoadTaggedField(receiver, offsetof(JSCollection, table_),
                              NodeType::kAnyHeapObject);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceCollectionIteratorCreation(
    compiler::JSFunctionRef target, CallArguments& args,
    InstanceType instance_type, compiler::MapRef iterator_map) {
  if (!CanSpeculateCall()) return {};
  // All callers into TryReduceBuiltin guard that target belongs to
  // target_native_context (MaglevGraphBuilder::TryReduceBuiltin,
  // MaglevGraphOptimizer::VisitCall, and CallKnownBuiltin creation).
  DCHECK(target.native_context(broker()).equals(
      broker()->target_native_context()));
  ValueNode* table;
  GET_VALUE_OR_BAIL(table, TryBuildLoadJSCollectionTable(args, instance_type));
  VirtualObject* iterator = CreateJSCollectionIterator(iterator_map, table);
  return BuildInlinedAllocation(iterator);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceCollectionPrototypeSize(
    CallArguments& args, InstanceType instance_type) {
  // Getters do not have call feedback for CanSpeculateCall;
  // TryBuildLoadJSCollectionTable restricts to fresh known maps when
  // speculation is disallowed so no new map check is emitted.
  ValueNode* table;
  GET_VALUE_OR_BAIL(table, TryBuildLoadJSCollectionTable(args, instance_type));
  static_assert(OrderedHashMap::NumberOfElementsOffset() ==
                OrderedHashSet::NumberOfElementsOffset());
  return BuildLoadTaggedField(table, OrderedHashMap::NumberOfElementsOffset(),
                              NodeType::kSmi);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMapPrototypeEntries(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorCreation(
      target, args, JS_MAP_TYPE,
      broker()->target_native_context().map_key_value_iterator_map(broker()));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMapPrototypeGetSize(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionPrototypeSize(args, JS_MAP_TYPE);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMapPrototypeHas(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (!is_turbolev()) return {};

  ValueNode* table;
  GET_VALUE_OR_BAIL(table, TryBuildLoadJSCollectionTable(args, JS_MAP_TYPE));

  ValueNode* key = GetValueOrUndefined(args[0]);
  if (ValueNode* int32_key = TryGetInt32(key)) {
    return AddNewNode<MapPrototypeHasInt32Key>({table, int32_key});
  }
  return AddNewNode<MapPrototypeHas>({table, key});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMapPrototypeKeys(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorCreation(
      target, args, JS_MAP_TYPE,
      broker()->target_native_context().map_key_iterator_map(broker()));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceMapPrototypeValues(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorCreation(
      target, args, JS_MAP_TYPE,
      broker()->target_native_context().map_value_iterator_map(broker()));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceReturnReceiver(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return GetValueOrUndefined(args.receiver());
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceSetPrototypeEntries(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorCreation(
      target, args, JS_SET_TYPE,
      broker()->target_native_context().set_key_value_iterator_map(broker()));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceSetPrototypeGetSize(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionPrototypeSize(args, JS_SET_TYPE);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceSetPrototypeValues(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceCollectionIteratorCreation(
      target, args, JS_SET_TYPE,
      broker()->target_native_context().set_value_iterator_map(broker()));
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringFromCharCode(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  if (args.count() != 1) return {};
  ValueNode* value;
  GET_VALUE_OR_ABORT(
      value, GetTruncatedInt32ForToNumber(args[0], NodeType::kNumberOrOddball));
  return AddNewNode<BuiltinStringFromCharCode>({value});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeCharAt(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall({SpeculationMode::kDisallowBoundsCheckSpeculation})) {
    return {};
  }

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  ValueNode* index = GetValueOrZeroIfUndefined(args[0]);
  GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index));
  // Any other argument is ignored.

  RETURN_IF_DONE(
      TryReduceConstantStringAt(receiver, index, StringAtOOBMode::kCharAt));

  // Ensure that {receiver} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(receiver));
  // And index is below length.
  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(receiver));

  auto GetCharAt = [&]() -> ReduceResult {
    return AddNewNode<StringAt>({receiver, index});
  };
  if (current_speculation_mode_ ==
      SpeculationMode::kDisallowBoundsCheckSpeculation) {
    return Select(
        [&](BranchBuilder& builder) {
          // Reinterpret index as uint32 (wrapping negative values above length)
          // and convert non-negative length to uint32 for a single unsigned
          // bounds comparison.
          return BuildBranchIfUint32Compare(
              builder, Operation::kLessThan,
              // 'index' and 'length' are both int32, so no input conversion is
              // needed.
              AddNewNodeNoInputConversion<BitcastInt32ToUint32>({index}),
              AddNewNodeNoInputConversion<UnsafeInt32ToUint32>({length}));
        },
        [&]() -> ReduceResult { return GetCharAt(); },
        [&]() -> ReduceResult {
          return GetRootConstant(RootIndex::kempty_string);
        });
  }

  DCHECK_EQ(current_speculation_mode_, SpeculationMode::kAllowSpeculation);
  RETURN_IF_ABORT(TryBuildCheckInt32Condition(
      index, length, AssertCondition::kUnsignedLessThan,
      DeoptimizeReason::kSpeculativeBoundsCheckFailed));
  return GetCharAt();
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeCharCodeAt(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall({SpeculationMode::kDisallowBoundsCheckSpeculation})) {
    return {};
  }
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  ValueNode* index = GetValueOrZeroIfUndefined(args[0]);
  GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index));
  // Any other argument is ignored.

  // Try to constant-fold if receiver and index are constant
  if (auto cst = TryGetConstant<String>(receiver)) {
    if (index->template Is<Int32Constant>()) {
      int idx = index->template Cast<Int32Constant>()->value();
      if (idx >= 0 && static_cast<uint32_t>(idx) < cst->length()) {
        if (std::optional<uint16_t> value = cst->GetChar(broker(), idx)) {
          return GetSmiConstant(*value);
        }
      }
    }
  }

  // Ensure that {receiver} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(receiver));
  // And index is below length.
  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(receiver));

  if (current_speculation_mode_ ==
      SpeculationMode::kDisallowBoundsCheckSpeculation) {
    return Select(
        [&](BranchBuilder& builder) {
          // Reinterpret index as uint32 (wrapping negative values above length)
          // and convert non-negative length to uint32 for a single unsigned
          // bounds comparison.
          return BuildBranchIfUint32Compare(
              builder, Operation::kLessThan,
              // 'index' and 'length' are both int32, so no input conversion is
              // needed.
              AddNewNodeNoInputConversion<BitcastInt32ToUint32>({index}),
              AddNewNodeNoInputConversion<UnsafeInt32ToUint32>({length}));
        },
        [&]() -> ReduceResult { return BuildGetCharCodeAt(receiver, index); },
        [&]() -> ReduceResult {
          return GetRootConstant(RootIndex::kNanValue);
        });
  }

  DCHECK_EQ(current_speculation_mode_, SpeculationMode::kAllowSpeculation);
  RETURN_IF_ABORT(TryBuildCheckInt32Condition(
      index, length, AssertCondition::kUnsignedLessThan,
      DeoptimizeReason::kSpeculativeBoundsCheckFailed));
  return BuildGetCharCodeAt(receiver, index);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeCodePointAt(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall({SpeculationMode::kDisallowBoundsCheckSpeculation})) {
    return {};
  }
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  ValueNode* index = GetValueOrZeroIfUndefined(args[0]);
  GET_VALUE_OR_ABORT(index, GetInt32ElementIndex(index));
  // Any other argument is ignored.
  // Ensure that {receiver} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(receiver));
  // And index is below length.
  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(receiver));

  auto GetCodePointAt = [&]() -> ReduceResult {
    return AddNewNode<BuiltinStringPrototypeCharCodeOrCodePointAt>(
        {receiver, index},
        BuiltinStringPrototypeCharCodeOrCodePointAt::kCodePointAt);
  };

  if (current_speculation_mode_ ==
      SpeculationMode::kDisallowBoundsCheckSpeculation) {
    return Select(
        [&](BranchBuilder& builder) {
          // Reinterpret index as uint32 (wrapping negative values above length)
          // and convert non-negative length to uint32 for a single unsigned
          // bounds comparison.
          return BuildBranchIfUint32Compare(
              builder, Operation::kLessThan,
              // 'index' and 'length' are both int32, so no input conversion is
              // needed.
              AddNewNodeNoInputConversion<BitcastInt32ToUint32>({index}),
              AddNewNodeNoInputConversion<UnsafeInt32ToUint32>({length}));
        },
        [&]() -> ReduceResult { return GetCodePointAt(); },
        [&]() -> ReduceResult {
          return GetRootConstant(RootIndex::kUndefinedValue);
        });
  }

  DCHECK_EQ(current_speculation_mode_, SpeculationMode::kAllowSpeculation);
  RETURN_IF_ABORT(TryBuildCheckInt32Condition(
      index, length, AssertCondition::kUnsignedLessThan,
      DeoptimizeReason::kSpeculativeBoundsCheckFailed));
  return GetCodePointAt();
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeSlice(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  // Ensure that {receiver} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(receiver));

  if (args.count() == 1) {
    // Reduce slice(-1).
    if (std::optional<int32_t> index_const = TryGetInt32Constant(args[0]);
        index_const && *index_const == -1) {
      ValueNode* receiver_length;
      GET_VALUE_OR_ABORT(receiver_length, BuildLoadStringLength(receiver));

      return Select(
          [&](BranchBuilder& builder) {
            return BuildBranchIfInt32Compare(builder, Operation::kEqual,
                                             receiver_length,
                                             GetInt32Constant(0));
          },
          [&] { return GetRootConstant(RootIndex::kempty_string); },
          [&] {
            ValueNode* index_last;
            // TODO(marja): Consider TryReduceConstantStringAt.
            GET_VALUE_OR_ABORT(index_last,
                               (AddNewNode<Int32Subtract>(
                                   {receiver_length, GetInt32Constant(1)})));
            return AddNewNode<StringAt>({receiver, index_last});
          });
    }
  }

  ValueNode* start_index;
  bool start_is_undefined = false;
  if (args.count() >= 1) {
    if (RootConstant* root_cst = args[0]->template TryCast<RootConstant>()) {
      start_is_undefined = (root_cst->index() == RootIndex::kUndefinedValue);
    }
  }
  if (args.count() == 0 || start_is_undefined) {
    start_index = GetInt32Constant(0);
  } else {
    GET_VALUE_OR_ABORT(start_index, GetInt32(args[0]));
  }

  ValueNode* end_index;
  bool end_is_undefined = false;
  if (args.count() >= 2) {
    if (RootConstant* root_cst = args[1]->template TryCast<RootConstant>()) {
      end_is_undefined = (root_cst->index() == RootIndex::kUndefinedValue);
    }
  }
  if (args.count() < 2 || end_is_undefined) {
    // Use String::kMaxLength as sentinel, as it is >= receiver.length it
    // will be set to receiver.length when the node is lowered. This avoids
    // loading the string length here.
    end_index = GetInt32Constant(String::kMaxLength);
  } else {
    GET_VALUE_OR_ABORT(end_index, GetInt32(args[1]));
  }

  return AddNewNode<StringSlice>({receiver, start_index, end_index});
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeSubstr(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_ABORT(BuildCheckString(receiver));

  ValueNode* start_arg = GetValueOrUndefined(args[0]);
  ValueNode* length_arg = GetValueOrUndefined(args[1]);
  bool start_is_undefined;
  CHECK_TYPE_OR_ABORT(start_is_undefined,
                      CheckType(start_arg, NodeType::kUndefined));
  if (start_is_undefined) {
    RETURN_IF_CHECK_TYPE(CheckType(length_arg, NodeType::kUndefined), receiver);
  }

  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(receiver));
  ValueNode* zero = GetInt32Constant(0);

  // Select produces tagged Phis that may hold non-Smi int32 values.
  auto to_int32 = [&](ValueNode* v) -> ReduceResult {
    return GetInt32(v, /*can_be_heap_number=*/true);
  };

  // Compute init_start in [0, length]. A negative start counts from the end.
  ValueNode* init_start;
  GET_VALUE_OR_ABORT(
      init_start,
      Select(
          [&](BranchBuilder& b) {
            return BuildBranchIfUndefined(b, start_arg);
          },
          [&]() -> ReduceResult { return zero; },
          [&]() -> ReduceResult {
            ValueNode* start_index;
            GET_VALUE_OR_ABORT(start_index, GetInt32(start_arg));
            if (auto c = TryGetInt32Constant(start_index); c && *c == 0) {
              return zero;
            }
            auto is_negative = [&](BranchBuilder& b) {
              return BuildBranchIfInt32Compare(b, Operation::kLessThan,
                                               start_index, zero);
            };
            auto from_end = [&]() -> ReduceResult {
              ValueNode* adjusted;
              GET_VALUE_OR_ABORT(adjusted,
                                 AddNewNode<Int32Add>({length, start_index}));
              return BuildInt32Max(adjusted, zero);
            };
            auto from_start = [&]() -> ReduceResult {
              return BuildInt32Min(start_index, length);
            };
            return Select(is_negative, from_end, from_start);
          }));
  GET_VALUE_OR_ABORT(init_start, to_int32(init_start));

  // Compute `to` in [init_start, length]. An undefined length selects the
  // rest of the string.
  ValueNode* to;
  GET_VALUE_OR_ABORT(
      to, Select(
              [&](BranchBuilder& b) {
                return BuildBranchIfUndefined(b, length_arg);
              },
              [&]() -> ReduceResult { return length; },
              [&]() -> ReduceResult {
                ValueNode* sub_length;
                GET_VALUE_OR_ABORT(sub_length, GetInt32(length_arg));
                ValueNode* clamped_len;
                GET_VALUE_OR_ABORT(clamped_len,
                                   BuildInt32Max(sub_length, zero));
                if (clamped_len == zero) return init_start;
                if (init_start == zero) {
                  return BuildInt32Min(clamped_len, length);
                }
                ValueNode* remaining;
                GET_VALUE_OR_ABORT(
                    remaining, AddNewNode<Int32Subtract>({length, init_start}));
                ValueNode* result_len;
                GET_VALUE_OR_ABORT(result_len,
                                   BuildInt32Min(clamped_len, remaining));
                return AddNewNode<Int32Add>({init_start, result_len});
              }));
  GET_VALUE_OR_ABORT(to, to_int32(to));

  return BuildStringSubstring(receiver, init_start, to);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeSubstring(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};

  if (args.count() != 1 && args.count() != 2) return {};

  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  RETURN_IF_ABORT(BuildCheckString(receiver));

  ValueNode* start_index = args[0];
  ValueNode* end_index;
  if (args.count() > 1) {
    end_index = args[1];
  } else {
    GET_VALUE_OR_ABORT(end_index, BuildLoadStringLength(receiver));
  }

  ValueNode* zero = GetInt32Constant(0);
  ValueNode* length;
  GET_VALUE_OR_ABORT(length, BuildLoadStringLength(receiver));

  ValueNode* clamped_start;
  GET_VALUE_OR_ABORT(clamped_start, BuildInt32Max(start_index, zero));
  GET_VALUE_OR_ABORT(clamped_start, BuildInt32Min(clamped_start, length));

  ValueNode* clamped_end;
  GET_VALUE_OR_ABORT(clamped_end, BuildInt32Max(end_index, zero));
  GET_VALUE_OR_ABORT(clamped_end, BuildInt32Min(clamped_end, length));

  ValueNode* from;
  GET_VALUE_OR_ABORT(from, BuildInt32Min(clamped_start, clamped_end));
  ValueNode* to;
  GET_VALUE_OR_ABORT(to, BuildInt32Max(clamped_start, clamped_end));
  return BuildStringSubstring(receiver, from, to);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeIndexOf(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceStringPrototypeIndexOfIncludes(args, false);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeIncludes(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  return TryReduceStringPrototypeIndexOfIncludes(args, true);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceStringPrototypeIterator(
    ValueNode* context, compiler::JSFunctionRef target, CallArguments& args) {
  if (!CanSpeculateCall()) return {};
  ValueNode* receiver = GetValueOrUndefined(args.receiver());
  // Ensure that {receiver} is actually a String.
  RETURN_IF_ABORT(BuildCheckString(receiver));
  compiler::MapRef map =
      broker()->target_native_context().initial_string_iterator_map(broker());
  VirtualObject* string_iterator = CreateJSStringIterator(map, receiver);
  return BuildInlinedAllocation(string_iterator);
}

template <typename BaseT>
MaybeReduceResult MaglevReducer<BaseT>::TryReduceBuiltin(
    Builtin builtin_id, ValueNode* context, compiler::JSFunctionRef target,
    CallArguments& args, const compiler::FeedbackSource& feedback_source) {
  if (args.mode() != CallArguments::kDefault) {
    // TODO(victorgomes): Maybe inline the spread stub? Or call known function
    // directly if arguments list is an array.
    return {};
  }

  const compiler::FeedbackSource saved_feedback = current_speculation_feedback_;
  const SpeculationMode saved_mode = current_speculation_mode_;
  SpeculationMode mode = SpeculationMode::kDisallowSpeculation;
  if (feedback_source.IsValid()) {
    compiler::ProcessedFeedback const& processed_feedback =
        broker_->GetFeedbackForCall(feedback_source);
    if (!processed_feedback.IsInsufficient()) {
      mode = processed_feedback.AsCall().speculation_mode();
    }
  }
  if (mode != SpeculationMode::kDisallowSpeculation) {
    current_speculation_feedback_ = feedback_source;
    current_speculation_mode_ = mode;
  } else {
    current_speculation_feedback_ = compiler::FeedbackSource();
    current_speculation_mode_ = SpeculationMode::kDisallowSpeculation;
  }

  MaybeReduceResult result;
  switch (builtin_id) {
#define CASE(Name, ...)                              \
  case Builtin::k##Name:                             \
    result = TryReduce##Name(context, target, args); \
    break;
    MAGLEV_REDUCER_BUILTIN(CASE)
#undef CASE
    default:
      // Not yet ported. The remaining builtins still go through the
      // bytecode-builder dispatcher.
      break;
  }

  current_speculation_feedback_ = saved_feedback;
  current_speculation_mode_ = saved_mode;
  return result;
}

template <typename DerivedT, typename BaseT>
SubgraphBase<DerivedT, BaseT>::Label::Label(SubgraphBase* sg,
                                            int predecessor_count)
    : predecessor_count_(predecessor_count),
      variable_liveness_(
          sg->reducer_->zone()->template New<compiler::BytecodeLivenessState>(
              sg->dummy_unit_->register_count(), sg->reducer_->zone())) {}

template <typename DerivedT, typename BaseT>
SubgraphBase<DerivedT, BaseT>::Label::Label(
    SubgraphBase* sg, int predecessor_count,
    std::initializer_list<Variable*> vars)
    : Label(sg, predecessor_count) {
  for (Variable* var : vars) {
    variable_liveness_->MarkRegisterLive(var->pseudo_register_.index());
  }
}

template <typename DerivedT, typename BaseT>
SubgraphBase<DerivedT, BaseT>::Label::Label(
    const LabelForTrackingInterpreterFrameState& label)
    : Label(label.sg_, label.predecessor_count_) {
  for (Variable* var : label.vars_) {
    variable_liveness_->MarkRegisterLive(var->pseudo_register_.index());
  }
  future_bind_offset_ = label.future_bind_offset_;
}

template <typename DerivedT, typename BaseT>
void SubgraphBase<DerivedT, BaseT>::ReducePredecessorCount(Label* label,
                                                           unsigned num) {
  DCHECK_GE(label->predecessor_count_, static_cast<int>(num));
  if (num == 0) return;
  label->predecessor_count_ -= num;
  if (label->variable_merge_state_ != nullptr) {
    label->variable_merge_state_->MergeDead(*dummy_unit_, num);
    if (label->ShouldTrackInterpreterFrameState()) {
      static_cast<DerivedT*>(this)->MergeDeadInterpreterFrameState(label, num);
    }
  }
}

template <typename DerivedT, typename BaseT>
ReduceResult SubgraphBase<DerivedT, BaseT>::TrimPredecessorsAndBind(
    Label* label) {
  int predecessors_so_far =
      label->variable_merge_state_ == nullptr
          ? 0
          : label->variable_merge_state_->predecessors_so_far();
  if (label->ShouldTrackInterpreterFrameState()) {
    DCHECK_EQ(predecessors_so_far,
              label->merge_state_ == nullptr
                  ? 0
                  : label->merge_state_->predecessors_so_far());
  }
  CHECK_LE(predecessors_so_far, label->predecessor_count_);
  reducer_->set_current_block(nullptr);
  ReducePredecessorCount(label,
                         label->predecessor_count_ - predecessors_so_far);
  if (predecessors_so_far == 0) return ReduceResult::DoneWithAbort();
  static_cast<DerivedT*>(this)->Bind(label);
  return ReduceResult::Done();
}

template <typename DerivedT, typename BaseT>
template <typename FFast, typename FSlow>
ReduceResult SubgraphBase<DerivedT, BaseT>::WithFallback(
    std::initializer_list<Variable*> vars, FFast&& fast_path_fn,
    FSlow&& fallback_fn, int max_fallback_predecessors) {
  Label fallback(this, max_fallback_predecessors);
  Label done(this, 2, vars);

  MaybeReduceResult fast_result = fast_path_fn(&fallback);
  CHECK(fast_result.IsDone());
  DCHECK_EQ(fast_result.IsDoneWithAbort(),
            reducer_->current_block() == nullptr);
  GotoOrTrim(&done);

  if (!TrimPredecessorsAndBind(&fallback).IsDoneWithAbort()) {
    MaybeReduceResult fallback_result = fallback_fn();
    CHECK(fallback_result.IsDone());
    DCHECK_EQ(fallback_result.IsDoneWithAbort(),
              reducer_->current_block() == nullptr);
  }
  GotoOrTrim(&done);

  return TrimPredecessorsAndBind(&done);
}

inline bool IsFloat64OrHeapNumberConstant(ValueNode* node) {
  node = node->Unwrap();
  if (node->is_float64_or_holey_float64()) return true;
  if (HeapConstant* c = node->TryCast<HeapConstant>()) {
    return c->object().IsHeapNumber();
  }
  if (RootConstant* c = node->TryCast<RootConstant>()) {
    return c->index() >= RootIndex::kFirstHeapNumberRoot &&
           c->index() <= RootIndex::kLastHeapNumberRoot;
  }
  return false;
}

inline bool IsSmallFunction(int bytecode_length,
                            base::Vector<ValueNode*> arguments,
                            UseRepresentationSet use_repr_hints,
                            const CompilationFlags& flags) {
  // TruncatedInt32 uses do not necessarily mean that the input is a
  // HeapNumber, but when emitted operation that truncate their inputs to
  // Int32, Maglev doesn't distinguish between Smis and HeapNumbers.
  // TODO(dmercadier): distinguish between Smis and HeapNumbers in the graph
  // builder for operations that truncate their inputs, and then in turn, make
  // sure that we're not setting {has_heapnumber_input_output} to true for a
  // function that has so far only returned Smis.
  constexpr UseRepresentationSet kHeapNumRepresentations{
      UseRepresentation::kFloat64, UseRepresentation::kHoleyFloat64,
      UseRepresentation::kTruncatedInt32};

  const bool has_heapnumber_input_output =
      use_repr_hints.contains_any(kHeapNumRepresentations) ||
      std::ranges::any_of(arguments, [](ValueNode* input) {
        DCHECK(!input->is_conversion() && !input->Is<Identity>());
        return IsFloat64OrHeapNumberConstant(input);
      });

  const int limit =
      has_heapnumber_input_output
          ? flags.max_inlined_bytecode_size_small_with_heapnum_in_out
          : flags.max_inlined_bytecode_size_small;

  return bytecode_length <= limit;
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#undef TRACE
#undef MAGLEV_FAIL

#endif  // V8_MAGLEV_MAGLEV_REDUCER_INL_H_
