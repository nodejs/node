// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_KNA_PROCESSOR_H_
#define V8_MAGLEV_MAGLEV_KNA_PROCESSOR_H_

#include <algorithm>
#include <type_traits>

#include "src/base/base-export.h"
#include "src/base/logging.h"
#include "src/codegen/bailout-reason.h"
#include "src/compiler/heap-refs.h"
#include "src/compiler/js-heap-broker.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-known-node-aspects.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-post-hoc-optimizations-processors.h"
#include "src/maglev/maglev-reducer.h"
#include "src/maglev/maglev-tracer.h"
#include "src/objects/map.h"
#include "src/zone/zone-containers.h"

namespace v8 {
namespace internal {
namespace maglev {

#define TRACE_KNA(...)                   \
  if (V8_UNLIKELY(is_tracing())) {       \
    TraceLogger(tracer_) << __VA_ARGS__; \
  }

template <typename T>
concept IsNodeT = std::is_base_of_v<Node, T>;

// Recomputes the Known Node Aspects (KNA) for the entire graph. KNA tracks
// information about nodes that can be used for optimizations, such as
// eliminating redundant checks or loads.
//
// It performs a forward data-flow analysis over the graph. Starting with
// empty KNA, it iterates through nodes in each basic block. When it
// encounters a node with potential side effects (e.g., writing to an array or
// field), it updates the KNA to reflect that some previously known information
// may no longer be valid. This updated information is then merged into
// successor basic blocks.
class RecomputeKnownNodeAspectsProcessor {
 public:
  RecomputeKnownNodeAspectsProcessor(Graph* graph,
                                     ReachableExceptionHandlerTracker& tracker)
      : graph_(graph),
        known_node_aspects_(nullptr),
        tracker_(tracker),
        tracer_(graph->compilation_info()),
        reducer_(this, graph),
        edge_split_kna_(graph->zone()),
        incoming_phi_types_(graph->zone()) {}

  void PreProcessGraph(Graph* graph) {
    known_node_aspects_ = KnownNodeAspects::New(graph->kna_pool());
    for (BasicBlock* block : graph->blocks()) {
      if (block->has_state()) {
        block->state()->ClearKnownNodeAspects();
      }
    }
  }
  void PostProcessGraph(Graph* graph) { DCHECK(edge_split_kna_.empty()); }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }

  NodeBase* current_node() const { return current_node_; }

  bool CanEagerDeopt() const {
    return current_node()->properties().has_eager_deopt_info();
  }

  DeoptFrame* GetDeoptFrameForEagerDeopt() {
    CHECK(CanEagerDeopt());
    return &current_node()->eager_deopt_info()->top_frame();
  }

  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    // TODO(victorgomes): Clean up set_current_block usage; now both
    // MaglevGraphOptimizer and RecomputeKnownNodeAspectsProcessor set it.
    reducer_.set_current_block(block);
    bool is_fallthrough = false;
    if (block->is_loop() && block->state()->is_resumable_loop()) {
      // TODO(victorgomes): Ideally, we should use the loop backedge KNA cache
      // for all loops.
      block->state()->ClearKnownNodeAspects();
      known_node_aspects_ = KnownNodeAspects::New(graph_->kna_pool());
    } else if (block->is_loop()) {
      DCHECK_EQ(block->predecessor_count(), 2);
      known_node_aspects_ = block->state()->TakeKnownNodeAspects();
      KnownNodeAspects* backedge_known_node_aspects =
          block->state()->AsLoopHeader()->backedge_known_node_aspects();
      // Merge saved backedge KNA to the forward one.
      TRACE_KNA("Merging KNA at loop header B"
                << block->id() << ":" << TraceNewline{}
                << "## Forward KNA:" << TraceNewline{} << *known_node_aspects_
                << TraceNewline{} << "## Backward KNA:" << TraceNewline{}
                << *backedge_known_node_aspects);
      backedge_known_node_aspects->UnwrapAliasesInKeys();
      known_node_aspects_->MergeForLoop(
          *backedge_known_node_aspects, zone(),
          block->state()->AsLoopHeader()->loop_effects(),
          block->state()->AsLoopHeader()->loop_has_effects());
    } else if (block->has_state()) {
      known_node_aspects_ = block->state()->TakeKnownNodeAspects();
    } else if (block->is_edge_split_block()) {
      auto it = edge_split_kna_.find(block);
      CHECK_NE(it, edge_split_kna_.end());
      known_node_aspects_ = std::move(it->second);
      edge_split_kna_.erase(it);
    } else {
      is_fallthrough = true;
    }
    DCHECK_NOT_NULL(known_node_aspects_);

    if (block->is_exception_handler_block()) {
      known_node_aspects_->ClearAvailableExpressions();
      known_node_aspects_->ClearTaggedKeyedProperties();
    }

    // We might now have more accurate types for phi inputs; recompute the phi
    // types based on them.
    RecomputePhiTypes(block);

    if (!is_fallthrough) {
      TRACE_KNA("KNA at entry of block B" << block->id() << ":"
                                          << TraceNewline{}
                                          << *known_node_aspects_);
    }

    return BlockProcessResult::kContinue;
  }

  void RecomputePhiTypes(BasicBlock* block) {
    if (!block->has_state()) return;
    if (block->is_exception_handler_block()) return;
    if (!block->has_phi()) return;
    if (!block->is_loop() && block->predecessor_count() > 1) {
      for (Phi* phi : *block->state()->phis()) {
        auto it = incoming_phi_types_.find(phi);
        CHECK_NE(it, incoming_phi_types_.end());
        NodeType new_type = it->second;
        incoming_phi_types_.erase(it);
        NodeInfo* info = known_node_aspects_->GetOrCreateInfoFor(broker(), phi);
        info->IntersectType(new_type);
        phi->set_type(info->type());
      }
      return;
    }
    // Loop-header phis can use other phis of the same block
    // as input, so we iterate until we reach a fixpoint.
    bool changed;
    do {
      changed = false;
      for (Phi* phi : *block->state()->phis()) {
        DCHECK_GE(phi->input_count(), 1);
        NodeType new_type = NodeType::kNone;
        for (int i = 0; i < phi->input_count(); ++i) {
          ValueNode* input = phi->input_node(i)->UnwrapAliases();
          NodeType input_type =
              known_node_aspects_->GetTypeUnchecked(broker(), input);
          new_type = UnionType(new_type, input_type);
        }
        NodeInfo* info = known_node_aspects_->GetOrCreateInfoFor(broker(), phi);
        NodeType old_type = info->type();
        info->IntersectType(new_type);
        changed |= info->type() != old_type;
        phi->set_type(info->type());
      }
    } while (changed && block->is_loop());
  }

  void PostPhiProcessing() {}

  void ProcessThrowingNode(NodeBase* node, bool mark_handler_reachable = true) {
    ProcessThrowingNode(node, mark_handler_reachable, known_node_aspects());
  }

  void ProcessThrowingNode(NodeBase* node, bool mark_handler_reachable,
                           KnownNodeAspects& kna) {
    DCHECK(node->properties().can_throw());
    ExceptionHandlerInfo* info = node->exception_handler_info();
    if (info->HasExceptionHandler() && !info->ShouldLazyDeopt()) {
      BasicBlock* exception_handler = info->catch_block();
      if (mark_handler_reachable) {
        tracker_.MarkReachable(exception_handler);
      }
      // Temporarily clear the cached constant value before merging into the
      // exception handler so that the catch block does not cache this load. On
      // the exception path, the value is guaranteed to be the_hole, and the
      // catch block may resume a generator that initializes the variable.
      // Restore the cached value afterward for the non-throwing fallthrough
      // path where the value is known not to be the_hole.
      // TODO(verwaest): Look into making loaded_context_constants_ monotonic,
      // e.g. by folding the hole check into the context load rather than
      // temporarily clearing the cached constant here.
      LoadContextSlotNoCells* cached_load = nullptr;
      if (auto* throw_if_hole = node->TryCast<ThrowReferenceErrorIfTdzHole>()) {
        ValueNode* value = throw_if_hole->ValueInput().node();
        if (auto* load = value->TryCast<LoadContextSlotNoCells>();
            load && load->maybe_assigned() == kNotAssigned) {
          ValueNode*& slot = kna.GetContextCachedValue(
              load->input(0).node(), load->offset(), kNotAssigned);
          if (slot == value) {
            cached_load = load;
            slot = nullptr;
          }
        }
      }
      Merge(/*pred=*/nullptr, exception_handler, kna);
      if (cached_load) {
        kna.GetContextCachedValue(cached_load->input(0).node(),
                                  cached_load->offset(), kNotAssigned) =
            cached_load;
      }
    }
  }

  template <IsNodeT NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    current_node_ = node;
    if constexpr (!std::is_same_v<NodeT, TransitionElementsKind>) {
      MarkPossibleSideEffect(node);
    } else {
      static_assert(!TransitionElementsKind::kProperties.can_throw());
    }
    if constexpr (NodeT::kProperties.can_throw()) {
      ProcessThrowingNode(node);
    }
    return ProcessNode(node);
  }

  ProcessResult Process(Switch* node, const ProcessingState& state) {
    BasicBlock* pred = state.block();
    for (int i = 0; i < node->size(); i++) {
      Merge(pred, node->targets()[i].block_ptr());
    }
    if (node->has_fallthrough()) {
      Merge(pred, node->fallthrough());
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(BranchIfSmi* node, const ProcessingState& state) {
    // Mirror the graph builder's edge refinements so post-peeling merge phis
    // preserve !Smi when CheckHeapObject was elided on the false path.
    // MaglevGraphOptimizer::VisitBranchIfSmi folds contradictory branches
    // first, so neither EnsureType can contradict here.
    ValueNode* input = node->ConditionInput().node();
    return ProcessBranch(
        node, state,
        [&](KnownNodeAspects& kna) {
          CHECK_NE(kna.EnsureType(broker(), input, NodeType::kSmi),
                   EnsureTypeResult::kContradiction);
        },
        [&](KnownNodeAspects& kna) {
          CHECK_NE(kna.EnsureType(broker(), input, NodeType::kAnyHeapObject),
                   EnsureTypeResult::kContradiction);
        });
  }

  ProcessResult Process(BranchControlNode* node, const ProcessingState& state) {
    BasicBlock* pred = state.block();
    Merge(pred, node->if_true());
    Merge(pred, node->if_false());
    return ProcessResult::kContinue;
  }

  ProcessResult Process(Jump* node, const ProcessingState& state) {
    MergeFromDeadSource(state, node->target());
    return ProcessResult::kContinue;
  }

  ProcessResult Process(CheckpointedJump* node, const ProcessingState& state) {
    MergeFromDeadSource(state, node->target());
    return ProcessResult::kContinue;
  }

  ProcessResult Process(JumpLoop* node, const ProcessingState& state) {
    known_node_aspects_ = nullptr;
    return ProcessResult::kContinue;
  }

  ProcessResult Process(Throw* node, const ProcessingState& state) {
    ProcessThrowingNode(node);
    known_node_aspects_ = nullptr;
    return ProcessResult::kContinue;
  }

  ProcessResult Process(TerminalControlNode* node,
                        const ProcessingState& state) {
    known_node_aspects_ = nullptr;
    return ProcessResult::kContinue;
  }

  ProcessResult Process(ControlNode* node, const ProcessingState& state) {
    UNREACHABLE();
  }

  KnownNodeAspects& known_node_aspects() {
    DCHECK_NOT_NULL(known_node_aspects_);
    return *known_node_aspects_;
  }

  // Move or replace the active KNA pointer. Used by
  // Subgraph<MaglevGraphOptimizer> to maintain a per-branch KNA snapshot during
  // off-graph subgraph construction.
  KnownNodeAspects::Ptr TakeKnownNodeAspects() {
    return std::move(known_node_aspects_);
  }
  void set_known_node_aspects(KnownNodeAspects::Ptr known_node_aspects) {
    known_node_aspects_ = std::move(known_node_aspects);
  }

 private:
  bool is_tracing() const {
    return v8_flags.trace_maglev_kna_processor &&
           graph_->compilation_info()->is_tracing_enabled();
  }

  Graph* graph_;
  KnownNodeAspects::Ptr known_node_aspects_;
  ReachableExceptionHandlerTracker& tracker_;
  Tracer tracer_;
  MaglevReducer<RecomputeKnownNodeAspectsProcessor> reducer_;
  NodeBase* current_node_ = nullptr;
  ZoneAbslFlatHashMap<BasicBlock*, KnownNodeAspects::Ptr> edge_split_kna_;
  ZoneAbslFlatHashMap<Phi*, NodeType> incoming_phi_types_;

  Zone* zone() { return graph_->zone(); }
  compiler::JSHeapBroker* broker() { return graph_->broker(); }

  NodeInfo* GetOrCreateInfoFor(ValueNode* node) {
    return known_node_aspects().GetOrCreateInfoFor(broker(), node);
  }

  V8_NODISCARD ProcessResult RecordType(ValueNode* node, NodeType type);
  V8_NODISCARD ProcessResult RecordMaps(ValueNode* object,
                                        const compiler::ZoneRefSet<Map>& maps);
  V8_NODISCARD ProcessResult OnContradiction();
  V8_NODISCARD ProcessResult
  AbortAndTruncate(AbortReason reason = AbortReason::kUnreachable) {
    CHECK(reducer_.BuildAbort(reason).IsDoneWithAbort());
    return ProcessResult::kTruncateBlock;
  }

  // Records each non-loop phi input's type in its predecessor's outgoing KNA
  // before KnownNodeAspects::Merge destructively intersects node_infos_ across
  // predecessors.
  void RecordIncomingPhiTypes(BasicBlock* pred, BasicBlock* block,
                              const KnownNodeAspects& kna) {
    if (block->is_loop() || block->is_exception_handler_block() ||
        !block->has_phi() || block->predecessor_count() <= 1) {
      return;
    }
    DCHECK_NOT_NULL(pred);
    auto* control = pred->control_node()->TryCast<UnconditionalControlNode>();
    CHECK_NOT_NULL(control);
    int pred_id = control->predecessor_id();
    CHECK_GE(pred_id, 0);
    CHECK_LT(pred_id, block->predecessor_count());
    CHECK_EQ(block->predecessor_at(pred_id), pred);
    for (Phi* phi : *block->state()->phis()) {
      ValueNode* input = phi->input_node(pred_id)->UnwrapAliases();
      NodeType input_type = kna.GetTypeUnchecked(broker(), input);
      auto [it, inserted] = incoming_phi_types_.emplace(phi, input_type);
      if (!inserted) {
        it->second = UnionType(it->second, input_type);
      }
    }
  }

  // Consuming merge: moves `kna` into `block` (or installs it as the active
  // KNA when `block` is the stateless fallthrough block processed next).
  void Merge(const ProcessingState& state, BasicBlock* block,
             KnownNodeAspects::Ptr kna) {
    BasicBlock* pred = state.block();
    if (block->is_edge_split_block()) {
      DCHECK_EQ(block->predecessor(), pred);
      bool inserted = edge_split_kna_.emplace(block, std::move(kna)).second;
      CHECK(inserted);
      return;
    }
    // If we don't have state, this must be the fallthrough basic block.
    if (!block->has_state()) {
      DCHECK_EQ(block, state.next_block());
      DCHECK_NULL(known_node_aspects_);
      known_node_aspects_ = std::move(kna);
      return;
    }
    RecordIncomingPhiTypes(pred, block, *kna);
    block->state()->MergeNodeAspects(zone(), std::move(kna));
  }

  void Merge(BasicBlock* pred, BasicBlock* block) {
    Merge(pred, block, *known_node_aspects_);
  }

  void Merge(BasicBlock* pred, BasicBlock* block, const KnownNodeAspects& kna) {
    if (block->is_edge_split_block()) {
      DCHECK_EQ(block->predecessor(), pred);
      bool inserted = edge_split_kna_.emplace(block, kna.Clone()).second;
      CHECK(inserted);
      return;
    }
    // If we don't have state, this must be a fallthrough basic block.
    if (!block->has_state()) return;
    RecordIncomingPhiTypes(pred, block, kna);
    block->state()->MergeNodeAspects(zone(), kna);
  }

  // Like Merge, but consume known_node_aspects_ instead of copying it.
  void MergeFromDeadSource(const ProcessingState& state, BasicBlock* block) {
    Merge(state, block, std::move(known_node_aspects_));
  }

  template <typename RefineTrue, typename RefineFalse>
  ProcessResult ProcessBranch(BranchControlNode* node,
                              const ProcessingState& state,
                              RefineTrue&& refine_true,
                              RefineFalse&& refine_false) {
    BasicBlock* if_true = node->if_true();
    BasicBlock* if_false = node->if_false();
    DCHECK_NE(if_true, if_false);
    KnownNodeAspects::Ptr true_kna = known_node_aspects_->Clone();
    KnownNodeAspects::Ptr false_kna = std::move(known_node_aspects_);
    refine_true(*true_kna);
    refine_false(*false_kna);
    Merge(state, if_true, std::move(true_kna));
    Merge(state, if_false, std::move(false_kna));
    return ProcessResult::kContinue;
  }

  template <typename NodeT>
  void MarkPossibleSideEffect(NodeT* node) {
    known_node_aspects().MarkPossibleSideEffect(node, broker(),
                                                graph_->is_tracing_enabled());
  }

#define PROCESS_CHECK(Type)                                    \
  ProcessResult ProcessNode(Check##Type* node) {               \
    return RecordType(node->input_node(0), NodeType::k##Type); \
  }
  PROCESS_CHECK(Smi)
  PROCESS_CHECK(String)
  PROCESS_CHECK(StringOrStringWrapper)
  PROCESS_CHECK(StringOrOddball)
  PROCESS_CHECK(Symbol)
  PROCESS_CHECK(JSReceiverOrNullOrUndefined)
#undef PROCESS_CHECK

  ProcessResult ProcessNode(CheckHeapObject* node) {
    return RecordType(node->input_node(0), NodeType::kAnyHeapObject);
  }

  ProcessResult ProcessNode(CheckDetectableCallable* node) {
    return RecordType(node->input_node(0), NodeType::kCallable);
  }

  ProcessResult ProcessNode(CheckInstanceType* node) {
    NodeType type = (node->first_instance_type() == HEAP_NUMBER_TYPE &&
                     node->last_instance_type() == HEAP_NUMBER_TYPE)
                        ? NodeType::kHeapNumber
                        : NodeType::kAnyHeapObject;
    return RecordType(node->input_node(0), type);
  }

  ProcessResult ProcessNode(CheckValue* node) {
    return RecordType(
        node->input_node(0),
        graph_->GetConstant(node->value())->GetStaticType(broker()));
  }

  ProcessResult ProcessNode(CheckValueEqualsString* node) {
    return RecordType(node->input_node(0), NodeType::kString);
  }

  ProcessResult ProcessNode(CheckedInternalizedString* node) {
    // The node deopts unless its input is an internalized string or a
    // ThinString (which it unwraps), so the input is only known to be a string.
    return RecordType(node->input_node(0), NodeType::kString);
  }

  ProcessResult ProcessNode(CheckNumber* node) {
    switch (node->mode()) {
      case Object::Conversion::kToNumber:
        return RecordType(node->input_node(0), NodeType::kNumber);
      case Object::Conversion::kToNumeric:
        // Smi, HeapNumber or BigInt.
        return RecordType(node->input_node(0), NodeType::kNumeric);
    }
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(CheckHoleyFloat64NotHoleOrUndefined* node) {
    return RecordType(node->input_node(0), NodeType::kNumber);
  }

  ProcessResult ProcessNode(CheckedHoleyFloat64ToUint32* node) {
    return RecordType(node->input_node(0), NodeType::kNumber);
  }

  ProcessResult ProcessNode(CheckedHoleyFloat64ToIndex* node) {
    return RecordType(node->input_node(0), NodeType::kNumber);
  }

#define SAFE_CONVERSION_LIST(V)                                       \
  V(CheckedSmiUntag, int32, Smi)                                      \
  V(CheckedSmiTagInt32, tagged, Smi)                                  \
  V(CheckedSmiTagUint32, tagged, Smi)                                 \
  V(CheckedSmiTagIntPtr, tagged, Smi)                                 \
  V(CheckedSmiTagFloat64, tagged, Smi)                                \
  V(CheckedSmiTagHoleyFloat64, tagged, Smi)                           \
  V(TruncateCheckedNumberOrOddballToInt32, truncated_int32_to_number, \
    NumberOrOddball)                                                  \
  V(CheckedUint32ToInt32, int32, Number)                              \
  V(CheckedIntPtrToInt32, int32, Number)                              \
  V(CheckedFloat64ToInt32, int32, Number)                             \
  V(CheckedFloat64ToSmiSizedInt32, int32, Smi)                        \
  V(CheckedHoleyFloat64ToInt32, int32, Number)                        \
  V(CheckedHoleyFloat64ToSmiSizedInt32, int32, Smi)                   \
  V(CheckedNumberToInt32, int32, Number)                              \
  V(CheckedNumberToFloat64, float64, Number)                          \
  V(CheckedHoleyFloat64ToFloat64, float64, Number)                    \
  V(ChangeInt32ToFloat64, float64, Number)                            \
  V(ChangeInt32ToHoleyFloat64, holey_float64, Number)

#define DECLARE_ProcessNode(Node, Alt, Type) \
  ProcessResult ProcessNode(Node* node);

  SAFE_CONVERSION_LIST(DECLARE_ProcessNode)
#undef DECLARE_ProcessNode

  ProcessResult RecordFloat64AlternativeIfNumber(ValueNode* node);
  ProcessResult ProcessNode(CheckedNumberOrOddballToFloat64* node);
  ProcessResult ProcessNode(UnsafeNumberOrOddballToFloat64* node) {
    return RecordFloat64AlternativeIfNumber(node);
  }
  ProcessResult ProcessNode(UnsafeHoleyFloat64ToFloat64* node) {
    return RecordFloat64AlternativeIfNumber(node);
  }

// TODO(victorgomes): Ideally we would like to check we already know the type,
// but currently we cannot. The issue is that if the GraphBuilder emits a
// node A and then Ensure(A, kSmi), we are not able to recover that A is an Smi.
// This happens for instance for LoadProperty.
#define PROCESS_UNSAFE_CONV(Node, Alt, Type)                                   \
  ProcessResult ProcessNode(Node* node) {                                      \
    NodeInfo* info = GetOrCreateInfoFor(node->input_node(0));                  \
    if (!info->alternative().Alt()) {                                          \
      /* TODO(victorgomes): What happens if we we have an alternative already? \
       * Should we remove this one as well? */                                 \
      info->alternative().set_##Alt(node);                                     \
    }                                                                          \
    /* CHECK(NodeTypeIs(GetType(node->input_node(0)), NodeType::k##Type)); */  \
    return ProcessResult::kContinue;                                           \
  }
  PROCESS_UNSAFE_CONV(UnsafeSmiUntag, int32, Smi)
  PROCESS_UNSAFE_CONV(UnsafeSmiTagInt32, tagged, Smi)
  PROCESS_UNSAFE_CONV(UnsafeSmiTagUint32, tagged, Smi)
  PROCESS_UNSAFE_CONV(UnsafeSmiTagIntPtr, tagged, Smi)
  PROCESS_UNSAFE_CONV(UnsafeSmiTagFloat64, tagged, Smi)
  PROCESS_UNSAFE_CONV(UnsafeSmiTagHoleyFloat64, tagged, Smi)
  PROCESS_UNSAFE_CONV(TruncateUnsafeNumberOrOddballToInt32,
                      truncated_int32_to_number, NumberOrOddball)
  PROCESS_UNSAFE_CONV(UnsafeFloat64ToInt32, int32, Number)
  PROCESS_UNSAFE_CONV(UnsafeHoleyFloat64ToInt32, int32, Number)
  PROCESS_UNSAFE_CONV(UnsafeUint32ToInt32, int32, Number)
  PROCESS_UNSAFE_CONV(ChangeIntPtrToFloat64, float64, Number)
  PROCESS_UNSAFE_CONV(UnsafeNumberToFloat64, float64, Number)
  // Note: NumberOrOddball->Float64 conversions (such as
  // UnsafeNumberOrOddballToFloat64 and UnsafeHoleyFloat64ToFloat64) lose
  // oddball identity and are promoted to float64 alternative by explicit
  // handlers if and only if KNA has statically proven the input is strictly
  // NodeType::kNumber without oddballs.
#undef PROCESS_UNSAFE_CONV

  // Records a Smi-canonicalizing tagging conversion `tagged` as the tagged
  // alternative of its input, so a later tagging use can reuse it.
  template <typename NodeT>
  void RegisterTaggedAlternative(NodeT* tagged) {
    static_assert(NodeT::kProperties.value_representation() !=
                  ValueRepresentation::kTaggedPointer);
    // Like in GetTaggedValue, an existing tagged alternative is kept, even if
    // the input later gets a Smi type and an UnsafeSmiTag would be possible.
    NodeInfo* info = GetOrCreateInfoFor(tagged->input_node(0));
    if (!info->alternative().tagged()) {
      info->alternative().set_tagged(tagged);
    }
  }

// Int32ToHeapNumber, Float64ToHeapNumber, and
// HoleyFloat64ToHeapNumberOrUndefined are intentionally omitted because
// GetTaggedValue / GetSmiValue assume alternative().tagged() is
// Smi-canonicalizing.
// TODO(496266449): Cache kTaggedPointer conversions once alternative() tracks
// them separately.
#define PROCESS_TAGGING_CONV(Node)        \
  ProcessResult ProcessNode(Node* node) { \
    RegisterTaggedAlternative(node);      \
    return ProcessResult::kContinue;      \
  }
  PROCESS_TAGGING_CONV(Int32ToNumber)
  PROCESS_TAGGING_CONV(Uint32ToNumber)
  PROCESS_TAGGING_CONV(IntPtrToNumber)
  PROCESS_TAGGING_CONV(Float64ToTagged)
  PROCESS_TAGGING_CONV(HoleyFloat64ToTagged)
  PROCESS_TAGGING_CONV(ReturnedValue)
#undef PROCESS_TAGGING_CONV

  ProcessResult ProcessNode(CheckMaps* node) {
    // Re-establish map knowledge implied by an emitted check, so that later
    // phases re-running check building (e.g. the graph optimizer) do not
    // pessimize checks that the graph builder could fold.
    return RecordMaps(node->ReceiverInput().node(), node->maps());
  }

  ProcessResult ProcessNode(CheckMapsWithMigration* node) {
    return RecordMaps(node->ReceiverInput().node(), node->maps());
  }

  ProcessResult ProcessNode(CheckMapsWithMigrationAndDeopt* node) {
    return RecordMaps(node->ReceiverInput().node(), node->maps());
  }

  ProcessResult ProcessNode(CheckMapsWithAlreadyLoadedMap* node) {
    return RecordMaps(node->ReceiverInput().node(), node->maps());
  }

  ProcessResult ProcessNode(CheckHomomorphicMap* node) {
    // Homomorphic IC caches reject Smis and all instance types <=
    // LAST_SPECIAL_RECEIVER_TYPE, so a passing check guarantees a JSReceiver.
    static_assert(FIRST_JS_RECEIVER_TYPE <= LAST_SPECIAL_RECEIVER_TYPE);
    static_assert(LAST_JS_RECEIVER_TYPE == LAST_HEAP_OBJECT_TYPE);
    return RecordType(node->ObjectInput().node(), NodeType::kJSReceiver);
  }

  ProcessResult ProcessNode(StoreMap* node) {
    compiler::MapRef map = node->map();
    ValueNode* object = node->ValueInput().node();
    if (!GetOrCreateInfoFor(object)->SetPossibleMaps(
            PossibleMaps{map}, !map.is_stable(),
            StaticTypeForMap(map, broker()), broker(), known_node_aspects())) {
      return OnContradiction();
    }
    if (!map.is_stable()) {
      known_node_aspects().MarkSideEffectsRequireInvalidation();
    }
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(TransitionElementsKind* node) {
    ValueNode* object = node->ObjectInput().node();
    // Capture {object}'s fresh possible maps before MarkPossibleSideEffect
    // marks source-map aliases stale. Only refresh {object}'s maps if they
    // were already fresh and matched at least one transition source; otherwise
    // keep the existing unknown/stale state.
    PossibleMaps updated_maps;
    bool matched_source = false;
    bool any_map_is_unstable = false;
    NodeType updated_type = NodeType::kNone;
    if (const NodeInfo* info =
            known_node_aspects().TryGetInfoWithFreshMaps(object)) {
      compiler::MapRef target = node->transition_target();
      for (compiler::MapRef map : info->possible_maps()) {
        compiler::MapRef next = map;
        if (std::ranges::any_of(
                node->transition_sources(),
                [&](compiler::MapRef source) { return source.equals(map); })) {
          next = target;
          matched_source = true;
        }
        updated_maps.insert(next, zone());
        any_map_is_unstable |= !next.is_stable();
        updated_type =
            UnionType(updated_type, StaticTypeForMap(next, broker()));
      }
    }
    MarkPossibleSideEffect(node);
    if (matched_source) {
      if (!GetOrCreateInfoFor(object)->SetPossibleMaps(
              updated_maps, any_map_is_unstable, updated_type, broker(),
              known_node_aspects())) {
        return OnContradiction();
      }
      if (any_map_is_unstable) {
        known_node_aspects().MarkSideEffectsRequireInvalidation();
      }
    }
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(TransitionElementsKindOrCheckMap* node) {
    compiler::MapRef target = node->transition_target();
    ValueNode* object = node->ObjectInput().node();
    if (!GetOrCreateInfoFor(object)->SetPossibleMaps(
            PossibleMaps{target}, !target.is_stable(),
            StaticTypeForMap(target, broker()), broker(),
            known_node_aspects())) {
      return OnContradiction();
    }
    if (!target.is_stable()) {
      known_node_aspects().MarkSideEffectsRequireInvalidation();
    }
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(EnsureWritableFastElements* node) {
    compiler::MapRef fixed_array_map = broker()->fixed_array_map();
    DCHECK(fixed_array_map.is_stable());
    if (!GetOrCreateInfoFor(node)->SetPossibleMaps(
            PossibleMaps{fixed_array_map}, false,
            StaticTypeForMap(fixed_array_map, broker()), broker(),
            known_node_aspects())) {
      return OnContradiction();
    }
    known_node_aspects().RecordLoadedProperty(PropertyConstness::kMutable,
                                              PropertyKey::Elements(),
                                              node->ObjectInput().node(), node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadTaggedField* node) {
    // Re-establish the static type recorded at graph building time (field
    // representation / stable field map derived).
    if (node->type() != NodeType::kUnknown) {
      ProcessResult result = RecordType(node, node->type());
      if (result != ProcessResult::kContinue) return result;
    }
    if (node->stable_field_map().has_value()) {
      compiler::MapRef map = node->stable_field_map().value();
      if (!GetOrCreateInfoFor(node)->SetPossibleMaps(
              PossibleMaps{map}, false, StaticTypeForMap(map, broker()),
              broker(), known_node_aspects())) {
        return OnContradiction();
      }
    }
    if (!node->property_key().is_none()) {
      known_node_aspects().RecordLoadedProperty(
          node->constness(), node->property_key(), node->ValueInput().node(),
          node);
    }
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadFixedArrayElement* node) {
    known_node_aspects().RecordTaggedKeyedProperty(
        node->ElementsInput().node(), node->IndexInput().node(), node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadDataViewByteLength* node) {
    PropertyConstness constness = v8_flags.track_array_buffer_views
                                      ? PropertyConstness::kMutable
                                      : PropertyConstness::kConst;
    known_node_aspects().RecordLoadedProperty(
        constness, PropertyKey::ArrayBufferViewByteLength(),
        node->ValueInput().node(), node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadDataViewDataPointer* node) {
    PropertyConstness constness = v8_flags.track_array_buffer_views
                                      ? PropertyConstness::kMutable
                                      : PropertyConstness::kConst;
    known_node_aspects().RecordLoadedProperty(
        constness, PropertyKey::ArrayBufferViewDataPointer(),
        node->ValueInput().node(), node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadTypedArrayLength* node) {
    if (!IsRabGsabTypedArrayElementsKind(node->elements_kind())) {
      PropertyConstness constness = v8_flags.track_array_buffer_views
                                        ? PropertyConstness::kMutable
                                        : PropertyConstness::kConst;
      known_node_aspects().RecordLoadedProperty(
          constness, PropertyKey::TypedArrayLength(), node->ValueInput().node(),
          node);
    }
    return ProcessResult::kContinue;
  }

  void ProcessStoreContextSlot(ValueNode* context, ValueNode* value, int offset,
                               MaybeAssignedFlag maybe_assigned) {
    known_node_aspects().RecordContextSlotStore(graph_, context, offset, value,
                                                maybe_assigned);
  }

  template <typename NodeT>
  void ProcessStoreTaggedField(NodeT* node) {
    // If a store to a context, we use the specialized context slot cache.
    if (node->is_store_to_context()) {
      return ProcessStoreContextSlot(node->ObjectInput().node(),
                                     node->ValueInput().node(), node->offset(),
                                     node->maybe_assigned());
    }
    // ... otherwise we try the properties cache.
    if (node->property_key().is_none()) return;
    // Transitioning stores only mark maps as stale without clearing
    // loaded_properties_, so a store to a tagged field must also invalidate
    // any cached double-field HeapNumber box for the same property name (and
    // vice versa for transitioning double-field box stores).
    if (node->property_key().type() == PropertyKey::kName) {
      known_node_aspects().ClearLoadedPropertiesForKey(
          PropertyKey::DoubleField(node->property_key().name()));
    } else if (node->property_key().type() == PropertyKey::kDoubleField) {
      known_node_aspects().ClearLoadedPropertiesForKey(
          PropertyKey(node->property_key().name()));
    }
    // We don't do any aliasing analysis, so stores clobber all other cached
    // loads of a property with that key. We only need to do this for
    // non-constant properties, since constant properties are known not to
    // change and therefore can't be clobbered.
    // TODO(leszeks): Do some light aliasing analysis here, e.g. checking
    // whether there's an intersection of known maps.
    known_node_aspects().ClearLoadedPropertiesForKey(node->property_key());
    known_node_aspects().RecordLoadedProperty(
        PropertyConstness::kMutable, node->property_key(),
        node->ObjectInput().node(), node->ValueInput().node());
  }

  ProcessResult ProcessNode(StoreTaggedFieldNoWriteBarrier* node) {
    ProcessStoreTaggedField(node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(StoreTaggedFieldWithWriteBarrier* node) {
    ProcessStoreTaggedField(node);
    return ProcessResult::kContinue;
  }

  template <typename NodeT>
  void ProcessLoadContextSlot(NodeT* node) {
    ValueNode* context = node->input_node(0);
    MaybeAssignedFlag assigned = node->maybe_assigned();
    ValueNode*& cached_value = known_node_aspects().GetContextCachedValue(
        context, node->offset(), assigned);
    if (!cached_value) cached_value = node;
    if (assigned == kMaybeAssigned) {
      known_node_aspects().UpdateMayHaveAliasingContexts(
          broker(), broker()->local_isolate(), context);
    }
  }

  ProcessResult ProcessNode(LoadContextSlot* node) {
    ProcessLoadContextSlot(node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(LoadContextSlotNoCells* node) {
    ProcessLoadContextSlot(node);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(StoreContextSlotWithWriteBarrier* node) {
    ProcessStoreContextSlot(node->ContextInput().node(),
                            node->NewValueInput().node(), node->offset(),
                            kMaybeAssigned);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(StoreSmiContextCell* node) {
    ProcessStoreContextSlot(graph_->GetConstant(node->context()),
                            node->ValueInput().node(), node->slot_offset(),
                            kMaybeAssigned);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(StoreInt32ContextCell* node) {
    ProcessStoreContextSlot(graph_->GetConstant(node->context()),
                            node->ValueInput().node(), node->slot_offset(),
                            kMaybeAssigned);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(StoreFloat64ContextCell* node) {
    ProcessStoreContextSlot(graph_->GetConstant(node->context()),
                            node->ValueInput().node(), node->slot_offset(),
                            kMaybeAssigned);
    return ProcessResult::kContinue;
  }

  ProcessResult ProcessNode(AssumeMap* node);

  ProcessResult ProcessNode(AssumeType* node) {
    return RecordType(node->input_node(0), node->asserted_type());
  }

#define PROCESS_SMI_CHECK(Node)                             \
  ProcessResult ProcessNode(Node* node) {                   \
    return RecordType(node->input_node(0), NodeType::kSmi); \
  }
  PROCESS_SMI_CHECK(CheckedSmiSizedInt32)
  PROCESS_SMI_CHECK(CheckInt32IsSmi)
  PROCESS_SMI_CHECK(CheckUint32IsSmi)
  PROCESS_SMI_CHECK(CheckIntPtrIsSmi)
  PROCESS_SMI_CHECK(CheckFloat64IsSmi)
  PROCESS_SMI_CHECK(CheckHoleyFloat64IsSmi)
#undef PROCESS_SMI_CHECK

  ProcessResult ProcessNode(Node* node) { return ProcessResult::kContinue; }
};

#undef TRACE_KNA

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_KNA_PROCESSOR_H_
