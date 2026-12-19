// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_POST_HOC_OPTIMIZATIONS_PROCESSORS_H_
#define V8_MAGLEV_MAGLEV_POST_HOC_OPTIMIZATIONS_PROCESSORS_H_

#include <type_traits>
#include <utility>

#include "absl/container/flat_hash_set.h"
#include "src/base/iterator.h"
#include "src/compiler/heap-refs.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-cse.h"
#include "src/maglev/maglev-deopt-frame-visitor.h"
#include "src/maglev/maglev-graph-printer.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-known-node-aspects.h"
#include "src/numbers/conversions.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::maglev {

// Recomputes the use hints for all Phi nodes in the graph. This is
// necessary after inlining, as the original use hints may be out of date.
// For example, a Phi node in the caller's graph might now be used by a node
// from the inlined function, and this new use needs to be recorded.
//
// This processor first clears all existing use hints on all Phi nodes. Then,
// it iterates through all nodes in the graph and re-calculates the use hints
// for any Phi nodes that are used as inputs.
class RecomputePhiUseHintsProcessor {
 public:
  // Lowerings in MaglevGraphOptimizer buffer newly created nodes (often
  // replacing and removing the original node). Visit them in program order so
  // Phi use representation hints stay accurate (and loop-phi tracking matches
  // before JumpLoop clears live_loop_phis_).
  static constexpr bool kVisitInsertedNodes = true;

#define TRACE_PHI_USE_HINTS(x)                                \
  do {                                                        \
    if (V8_UNLIKELY(v8_flags.trace_maglev_phi_untagging)) {   \
      StdoutStream() << "[phi use hints] " << x << std::endl; \
    }                                                         \
  } while (false)

  explicit RecomputePhiUseHintsProcessor(Zone* zone) : live_loop_phis_(zone) {}

  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    if (!block->has_phi()) return BlockProcessResult::kContinue;
    Phi::List& phis = *block->phis();
    bool is_loop_header = block->is_loop();
    for (auto it = phis.begin(); it != phis.end(); ++it) {
      TRACE_PHI_USE_HINTS(
          "cleaning use hints for "
          << PrintNodeLabel(*it)
          << " previous values:  use_reprs=" << (*it)->use_repr_hints()
          << " and same_loop_use_reprs=" << (*it)->same_loop_use_repr_hints());
      it->ClearUseHints();
      if (is_loop_header) {
        live_loop_phis_.insert(*it);
      }
    }
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(JumpLoop* node, const ProcessingState& state) {
    BasicBlock* loop_header = node->target();
    DCHECK(loop_header->is_loop());
    if (loop_header->has_phi()) {
      Phi::List& phis = *loop_header->phis();
      for (auto it = phis.begin(); it != phis.end(); ++it) {
        for (Input input : it->inputs()) {
          if (!input.node()) continue;
          if (Phi* input_phi = input.node()->TryCast<Phi>()) {
            input_phi->RecordUseReprHint((*it)->use_repr_hints());
            TRACE_PHI_USE_HINTS("updating use hints for "
                                << PrintNodeLabel(input_phi)
                                << ": use_reprs=" << input_phi->use_repr_hints()
                                << " and same_loop_use_reprs="
                                << input_phi->same_loop_use_repr_hints());
          }
        }
        DCHECK(live_loop_phis_.contains(*it));
        live_loop_phis_.erase(*it);
      }
    }
    RecordDeoptUses(node);
    return ProcessResult::kContinue;
  }

  ProcessResult Process(Phi* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }

  ProcessResult Process(CheckSmi* node, const ProcessingState& state) {
    RecordDeoptUses(node);
    return ProcessResult::kContinue;
  }

  ProcessResult Process(AssumeType* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    DCHECK(!node->Is<Phi>());
    for (Input input : node->inputs()) {
      if (!input.node()) continue;
      // Follow aliases (Identity chains and single-input Phis) left by in-place
      // overwrites (e.g. forwarded optimizer-inserted nodes that bypassed
      // MaglevGraphOptimizer's UnwrapInputs, or CheckedSmiSizedInt32
      // overwritten by BoundsCheckEliminationProcessor).
      if (Phi* phi = input.node()->UnwrapAliases()->TryCast<Phi>()) {
        UseRepresentation use_repr = UseRepresentation::kTagged;
        if (node->Is<ReturnedValue>()) {
          use_repr = UseRepresentationFromValue(phi->value_representation());
        } else if (UsesAnyUntaggedRepresentation(node->opcode())) {
          // Checked before is_conversion() because CheckedObjectToIndex is an
          // Int32 conversion that also accepts Float64/HoleyFloat64 phis.
          // These nodes accept Int32 (preferred), Float64, or HoleyFloat64
          // phis, but must not allow TruncatedInt32 untagging.
          use_repr = UseRepresentation::kAnyUntagged;
        } else if (node->is_conversion()) {
          use_repr = UseRepresentationFromValue(
              node->Cast<ValueNode>()->value_representation());
        } else if (IsTruncatingToInt32(node->opcode())) {
          use_repr = UseRepresentation::kTruncatedInt32;
        } else if (node->Is<NumberToString>()) {
          use_repr = UseRepresentation::kTaggedForNumberToString;
        }
        phi->RecordUseReprHint(UseRepresentationSet{use_repr},
                               live_loop_phis_.contains(phi));
        TRACE_PHI_USE_HINTS(
            "updating use hints for "
            << PrintNodeLabel(phi) << ": use_reprs=" << phi->use_repr_hints()
            << " and same_loop_use_reprs=" << phi->same_loop_use_repr_hints()
            << " after visiting input " << PrintNode(node));
      }
    }
    RecordDeoptUses(node);
    return ProcessResult::kContinue;
  }

 private:
  void RecordDeoptInputHint(ValueNode* input) {
    Phi* phi = input->TryCast<Phi>();
    if (!phi) return;
    phi->RecordUseReprHint(
        UseRepresentationSet{UseRepresentation::kNonTruncated},
        /*force_same_loop=*/false);
    TRACE_PHI_USE_HINTS("updating deopt-frame use hints for "
                        << PrintNodeLabel(phi)
                        << ": use_reprs=" << phi->use_repr_hints());
  }

  void RecordDeoptUses(NodeBase* node) {
    if (node->properties().has_eager_deopt_info()) {
      EagerDeoptInfo* deopt_info = node->eager_deopt_info();
      if (&deopt_info->top_frame() != last_eager_top_frame_) {
        last_eager_top_frame_ = &deopt_info->top_frame();
        DeoptInfoVisitor<EagerDeoptInfo>::VisitDeduplicated(
            deopt_info, visited_deopt_frames_,
            [&](ValueNode* input) { RecordDeoptInputHint(input); });
      }
    }
    if (node->properties().can_lazy_deopt()) {
      DeoptInfoVisitor<LazyDeoptInfo>::VisitDeduplicated(
          node->lazy_deopt_info(), visited_deopt_frames_,
          [&](ValueNode* input) { RecordDeoptInputHint(input); });
    }
  }

  ZoneAbslFlatHashSet<Phi*> live_loop_phis_;
  absl::flat_hash_set<const DeoptFrame*> visited_deopt_frames_;
  DeoptFrame* last_eager_top_frame_ = nullptr;

  static constexpr bool UsesAnyUntaggedRepresentation(Opcode opcode) {
    switch (opcode) {
      case Opcode::kCheckedObjectToIndex:
      case Opcode::kTruncateCheckedNumberAsSafeIntToInt32:
      case Opcode::kTruncateUnsafeNumberAsSafeIntToInt32:
      case Opcode::kTruncateFloat64AsSafeIntToInt32:
      case Opcode::kTruncateHoleyFloat64AsSafeIntToInt32:
      case Opcode::kCheckedNumberOrOddballToUint8Clamped:
      case Opcode::kCheckedNumberOrOddballToHoleyFloat64:
      case Opcode::kUnsafeNumberOrOddballToHoleyFloat64:
      case Opcode::kCheckedNumberOrOddballToFloat64:
      case Opcode::kUnsafeNumberOrOddballToFloat64:
      case Opcode::kCheckNumber:
      case Opcode::kBranchIfToBooleanTrue:
      case Opcode::kToBoolean:
      case Opcode::kToBooleanLogicalNot:
        return true;
      default:
        return false;
    }
  }

  constexpr UseRepresentation UseRepresentationFromValue(
      ValueRepresentation repr) {
    switch (repr) {
      case ValueRepresentation::kInt32:
        return UseRepresentation::kInt32;
      case ValueRepresentation::kUint32:
        return UseRepresentation::kUint32;
      case ValueRepresentation::kFloat64:
        return UseRepresentation::kFloat64;
      case ValueRepresentation::kHoleyFloat64:
        return UseRepresentation::kHoleyFloat64;
      default:
        return UseRepresentation::kTagged;
    }
    UNREACHABLE();
  }
#undef TRACE_PHI_USE_HINTS
};

// Deopt checkpoints (CheckpointedJump, JumpLoop) only exist so that phi
// untagging can attach their frame to the conversions it inserts. Once phi
// untagging ran, they would only keep dead values alive, so drop them before
// marking uses.
class DeoptCheckpointRemovalProcessor {
 public:
  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(CheckpointedJump* node, const ProcessingState& state) {
    node->OverwriteWith<Jump>();
    return ProcessResult::kRevisit;
  }
  ProcessResult Process(JumpLoop* node, const ProcessingState& state) {
    node->DropDeoptCheckpoint();
    return ProcessResult::kContinue;
  }
  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }
};

// Marks the value nodes that are needed to execute the graph: the inputs and
// deopt frame inputs of every node that has to stay, transitively. Also
// unwraps Identity inputs and live deopt frames in place (force-escaping any
// Allocation uncovered by unwrapping). Whatever is left unmarked is removed by
// DeadNodeSweepingProcessor.
class AnyUseMarkingProcessor {
 public:
  static constexpr bool kComputesLiveness = true;

  void PreProcessGraph(Graph* graph) {
    worklist_.clear();
    visited_deopt_frames_.clear();
    last_eager_top_frame_ = nullptr;
    // OSR values that were removed from the graph are not visited, so reset
    // them upfront before marking.
    for (InitialValue* val : graph->osr_values()) {
      val->mark_unused();
    }
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    if (ValueNode* val = node->TryCast<ValueNode>()) {
      // Uses are only marked by nodes that come after the definition, or in
      // PostProcessGraph. So this resets the mark of a previous run before any
      // use of {val} sets it.
      val->mark_unused();
      if (!node->properties().is_required_when_unused() ||
          node->Is<ArgumentsElements>()) {
        // Only needed if used, in which case MarkUsed queues it.
        return ProcessResult::kContinue;
      }
    } else if (CanBeStoreToNonEscapedObject(node->opcode())) {
      Allocation* alloc = UnwrapInput(node, 0)->TryCast<Allocation>();
      if (alloc != nullptr && alloc->HasBeenAnalysed() &&
          alloc->HasBeenElided()) {
        return ProcessResult::kContinue;
      }
    }
    MarkInputsUsed(node);
    if (node->properties().has_eager_deopt_info()) {
      MarkDeoptInputsUsed(node->eager_deopt_info());
    }
    if (node->properties().can_lazy_deopt()) {
      MarkDeoptInputsUsed(node->lazy_deopt_info());
    }
    return ProcessResult::kContinue;
  }

  void PostProcessGraph(Graph* graph) { DrainWorklist(); }

 protected:
  void MarkUsed(ValueNode* node) {
    DCHECK(!node->Is<Identity>());
    DCHECK(!node->Is<VirtualObject>());
    if (node->is_used()) {
      node->mark_has_multiple_uses();
      return;
    }
    node->mark_single_use();
    // Nodes required when unused (other than ArgumentsElements) already had
    // their inputs marked by Process(); skipping worklist_ avoids visiting
    // their inputs a second time and marking them as kMultipleUses.
    if (node->input_count() > 0 &&
        (!node->properties().is_required_when_unused() ||
         node->Is<ArgumentsElements>())) {
      worklist_.push_back(node);
    }
  }

  static ValueNode* UnwrapInput(NodeBase* node, int index) {
    ValueNode* input = node->input_node(index);
    if (input->Is<Identity>()) {
      do {
        input = input->input_node(0);
      } while (input->Is<Identity>());
      node->change_input(index, input);
    }
    return input;
  }

  void MarkInputsUsed(NodeBase* node) {
    for (int i = 0; i < node->input_count(); i++) {
      MarkUsed(UnwrapInput(node, i));
    }
  }

  void DrainWorklist() {
    // Nodes with deopt info are required when unused, so their frames were
    // already visited by Process.
    while (!worklist_.empty()) {
      ValueNode* node = worklist_.back();
      worklist_.pop_back();
      MarkInputsUsed(node);
    }
  }

 private:
  void MarkDeoptInputsUsed(EagerDeoptInfo* deopt_info) {
    // Consecutive nodes commonly share their checkpoint, and everything it
    // references was marked when it was first visited.
    if (&deopt_info->top_frame() == last_eager_top_frame_) return;
    last_eager_top_frame_ = &deopt_info->top_frame();
    // Non-const VisitDeduplicated also unwraps frame slots in place.
    DeoptInfoVisitor<EagerDeoptInfo>::VisitDeduplicated(
        deopt_info, visited_deopt_frames_,
        [&](ValueNode* node) { MarkUsed(node); });
  }

  void MarkDeoptInputsUsed(LazyDeoptInfo* deopt_info) {
    DeoptInfoVisitor<LazyDeoptInfo>::VisitDeduplicated(
        deopt_info, visited_deopt_frames_,
        [&](ValueNode* node) { MarkUsed(node); });
  }

  base::SmallVector<ValueNode*, 32> worklist_;
  absl::flat_hash_set<const DeoptFrame*> visited_deopt_frames_;
  const DeoptFrame* last_eager_top_frame_ = nullptr;
};

static_assert(detail::HasOnlyNodeBaseProcess<AnyUseMarkingProcessor>);
#define ASSERT_VALUE_NODE_NOT_STORE(Name) \
  static_assert(!CanBeStoreToNonEscapedObject(Opcode::k##Name));
VALUE_NODE_LIST(ASSERT_VALUE_NODE_NOT_STORE)
#undef ASSERT_VALUE_NODE_NOT_STORE

// TODO(crbug.com/582696367): Remove once Turbolev escape analysis replaces
// Maglev escape analysis.
// Extends AnyUseMarkingProcessor with Maglev's single-pass escape analysis.
// Initializing stores of unanalysed Allocations and deopt frames referencing
// them do not count as uses. An allocation without any other use is elided: its
// initializing stores die with it and deopt frames materialize it from its
// VirtualObject.
class AnyUseMarkingAndMaglevEscapeAnalysisProcessor
    : public AnyUseMarkingProcessor {
 public:
  void PreProcessGraph(Graph* graph) {
    AnyUseMarkingProcessor::PreProcessGraph(graph);
    allocations_.clear();
    stores_to_allocations_.clear();
  }

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    if (Allocation* alloc = node->TryCast<Allocation>()) {
      allocations_.push_back(alloc);
    } else if (CanBeStoreToNonEscapedObject(node->opcode()) &&
               TryDeferInitializingStore(node->Cast<Node>())) {
      return ProcessResult::kContinue;
    }
    return AnyUseMarkingProcessor::Process(node, state);
  }

  void PostProcessGraph(Graph* graph) {
    DrainWorklist();
    // An initializing store is needed iff its allocation is, and reviving it
    // can make the allocations it stores needed in turn. The stores are
    // recorded in definition order, so walking them backwards sees the store
    // that makes an allocation needed before that allocation's own stores.
    // Only allocations that become needed through a loop phi take another
    // round.
    bool needs_another_round;
    do {
      needs_another_round = false;
      bool skipped = false;
      for (Node*& store : base::Reversed(stores_to_allocations_)) {
        if (store == nullptr) continue;
        if (!store->input_node(0)->is_used()) {
          skipped = true;
          continue;
        }
        MarkInputsUsed(std::exchange(store, nullptr));
        DrainWorklist();
        // Only a store already skipped earlier in this reverse pass could have
        // missed an allocation made live by this revival.
        if (skipped) needs_another_round = true;
      }
    } while (needs_another_round);
    for (Allocation* alloc : allocations_) {
      DCHECK(!alloc->HasBeenAnalysed());
      if (alloc->is_used()) {
        alloc->SetEscaped();
      } else {
        alloc->SetElided();
      }
    }
    VerifyEscapeAnalysis(graph);
  }

 private:
  bool TryDeferInitializingStore(Node* node) {
    Allocation* alloc = UnwrapInput(node, 0)->TryCast<Allocation>();
    if (alloc == nullptr || alloc->HasBeenAnalysed()) return false;
    if (!IsInlinedAllocationInitializingStore(node)) return false;
    stores_to_allocations_.push_back(node);
    return true;
  }

  void VerifyEscapeAnalysis(Graph* graph) {
#ifdef DEBUG
    for (Allocation* alloc : allocations_) {
      DCHECK(alloc->HasBeenAnalysed());
    }
    for (const auto& [inner, outers] : graph->allocations_elide_map()) {
      for (Allocation* outer : outers) {
        if (!outer->HasBeenAnalysed()) continue;
        DCHECK_IMPLIES(outer->HasEscaped(),
                       inner->HasBeenAnalysed() && inner->HasEscaped());
      }
    }
#endif  // DEBUG
  }

  base::SmallVector<Allocation*, 16> allocations_;
  base::SmallVector<Node*, 16> stores_to_allocations_;
};

static_assert(detail::HasOnlyNodeBaseProcess<
              AnyUseMarkingAndMaglevEscapeAnalysisProcessor>);

class DeadNodeSweepingProcessor {
 public:
  void PreProcessGraph(Graph* graph) {
    if (graph->has_graph_labeller()) {
      labeller_ = graph->graph_labeller();
    }
  }
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    DCHECK(!node->properties().is_deopt_checkpoint());
    if (Allocation* alloc = node->TryCast<Allocation>()) {
      if (!alloc->is_used()) {
        if (V8_UNLIKELY(v8_flags.trace_maglev_escape_analysis)) {
          std::cout << "* Removing allocation node " << PrintNodeLabel(alloc)
                    << std::endl;
        }
        return ProcessResult::kRemove;
      }
      CHECK(!alloc->HasBeenAnalysed() || alloc->HasEscaped());
      return ProcessResult::kContinue;
    }

    if (IsSweepableDeadNode(node)) {
      if (V8_UNLIKELY(v8_flags.trace_maglev_escape_analysis) &&
          CanBeStoreToNonEscapedObject(node->opcode())) {
        Allocation* object = node->input_node(0)->Cast<Allocation>();
        std::cout << "* Removing store node " << PrintNodeLabel(node)
                  << " to allocation " << PrintNodeLabel(object) << std::endl;
      }
      return ProcessResult::kRemove;
    }

    return ProcessResult::kContinue;
  }

  static bool IsSweepableDeadNode(const NodeBase* node) {
    if (node->Is<Dead>() || node->Is<Identity>()) return true;
    if (const ValueNode* val = node->TryCast<ValueNode>()) {
      return !val->is_used() &&
             (!val->properties().is_required_when_unused() ||
              val->Is<ArgumentsElements>() || val->Is<Allocation>());
    }
    if (CanBeStoreToNonEscapedObject(node->opcode())) {
      if (const Allocation* object =
              node->input_node(0)->TryCast<Allocation>()) {
        if (object->HasBeenAnalysed() && !object->HasEscaped()) {
          DCHECK(!object->is_used());
          return true;
        }
      }
    }
    return false;
  }

 private:
  MaglevGraphLabeller* labeller_ = nullptr;
};

static_assert(detail::HasOnlyNodeBaseProcess<DeadNodeSweepingProcessor>);

// Moves single-use non-deopting tagging conversions for tagged phi inputs out
// of their branching block into the edge-split block so the other arm skips
// the conversion.
class PhiInputTaggingSinkingProcessor {
 public:
  static constexpr bool kNeedsLivenessInPostProcess = true;

  void PreProcessGraph(Graph* graph) { edge_split_merge_blocks_.clear(); }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    if (block->has_phi() && !block->is_exception_handler_block()) {
      for (int i = 0; i < block->predecessor_count(); i++) {
        if (block->predecessor_at(i)->is_edge_split_block()) {
          edge_split_merge_blocks_.push_back(block);
          break;
        }
      }
    }
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }

  void PostProcessGraph(Graph* graph) {
    for (BasicBlock* block : edge_split_merge_blocks_) {
      for (Phi* phi : *block->phis()) {
        if (!phi->is_tagged() || !phi->is_used()) continue;
        DCHECK(!phi->is_exception_phi());
        for (int i = 0; i < phi->input_count(); i++) {
          BasicBlock* edge_split = block->predecessor_at(i);
          if (!edge_split->is_edge_split_block()) continue;
          ValueNode* tagging = phi->input_node(i);
          if (!tagging->is_conversion() || tagging->properties().can_deopt()) {
            continue;
          }
          DCHECK(tagging->is_used());
          if (!tagging->has_single_use()) continue;
          BasicBlock* branch_block = edge_split->predecessor();
          if (branch_block->TryRemoveFromEnd(tagging)) {
            edge_split->nodes().push_back(tagging);
            tagging->set_owner(edge_split);
          }
        }
      }
    }
  }

 private:
  base::SmallVector<BasicBlock*, 8> edge_split_merge_blocks_;
};

static_assert(detail::HasOnlyNodeBaseProcess<PhiInputTaggingSinkingProcessor>);

// Post-hoc allocation folding and write-barrier elision pass.
//
// Runs after escape analysis (so elided allocations are skipped) and before
// RegallocNodeInfoAllocationProcessor (so nodes overwritten in place receive
// the right input counts). Tracks two nested states in a single forward RPO
// pass:
//  1. Outer reservation (Turboshaft-style): spans eager deopts, checks, and
//     branches, resetting on GC/allocation-capable nodes and loop headers.
//     The reserving Allocation checks [limit] against the maximum path
//     reservation size, while folded followers are overwritten to
//     FoldedAllocation (bumping [top] without a limit check or slow path).
//  2. Inner straight-line run (block-local): resets on any deopt, throw, or
//     allocation. Coalesces contiguous allocations into a single [top] write
//     on the run head and overwrites followers to 1-input SubAllocation
//     nodes (base + offset) with no [top] memory traffic.
class AllocationFoldingProcessor {
 public:
  struct ReservationState {
    Allocation* head = nullptr;
    int reserved_size = 0;
  };

  static ReservationState MergePredecessorStates(
      BasicBlock* block, base::Vector<const ReservationState> exit_states) {
    if (block->is_loop() || block->is_exception_handler_block()) {
      return ReservationState{};
    }
    ReservationState merged;
    if (block->ForAllPredecessors([&](BasicBlock* pred) {
          if (pred == nullptr) return false;
          ReservationState pred_state = exit_states[pred->id()];
          if (pred_state.head == nullptr) return false;
          if (merged.head == nullptr) {
            merged = pred_state;
            return true;
          }
          if (merged.head != pred_state.head) return false;
          merged.reserved_size =
              std::max(merged.reserved_size, pred_state.reserved_size);
          return true;
        })) {
      return merged;
    }
    return ReservationState{};
  }

  void PreProcessGraph(Graph* graph) {
    exit_states_.clear();
    exit_states_.resize(graph->max_block_id(), ReservationState{});
  }
  void PostProcessGraph(Graph* graph) {}
  void PostPhiProcessing() {}

  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    ClearStraightLineRun();
    state_ = MergePredecessorStates(block, base::VectorOf(exit_states_));
    return BlockProcessResult::kContinue;
  }

  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    ClearStraightLineRun();
    exit_states_[block->id()] = state_;
    return BlockProcessResult::kContinue;
  }

  ProcessResult Process(Allocation* node, const ProcessingState& state) {
    DCHECK(node->HasBeenAnalysed());
    if (node->HasBeenElided()) {
      return ProcessResult::kContinue;
    }
    DCHECK(node->is_used());

    const int alloc_size = static_cast<int>(node->size());
    const AllocationType alloc_type = node->allocation_type();
    const bool allow_straight_line =
        v8_flags.inline_new && v8_flags.maglev_allocation_folding >= 1;
    const bool allow_cross_branch =
        v8_flags.inline_new && v8_flags.maglev_allocation_folding >= 2;

    if (allow_straight_line && run_head_ != nullptr && state_.head != nullptr &&
        state_.head->allocation_type() == alloc_type &&
        alloc_size <= kMaxRegularHeapObjectSize - state_.reserved_size) {
      const int offset = run_bump_size_;
      run_bump_size_ += alloc_size;
      state_.reserved_size += alloc_size;
      state_.head->set_reservation_size(
          std::max(state_.head->reservation_size(), state_.reserved_size));
      SetRunHeadBumpSize(run_bump_size_);

      ValueNode* base = run_head_;
      SubAllocation* offset_node =
          node->OverwriteWith<SubAllocation>(alloc_type, offset);
      offset_node->set_input(0, base);
      return ProcessResult::kRevisit;
    }

    if (allow_cross_branch && state_.head != nullptr &&
        state_.head->allocation_type() == alloc_type &&
        alloc_size <= kMaxRegularHeapObjectSize - state_.reserved_size) {
      state_.reserved_size += alloc_size;
      state_.head->set_reservation_size(
          std::max(state_.head->reservation_size(), state_.reserved_size));

      FoldedAllocation* folded = node->OverwriteWith<FoldedAllocation>(
          state_.head, alloc_type, alloc_size);
      run_head_ = folded;
      run_bump_size_ = alloc_size;
      return ProcessResult::kRevisit;
    }

    node->set_reservation_size(alloc_size);
    node->set_bump_size(alloc_size);
    state_.head = node;
    state_.reserved_size = alloc_size;
    run_head_ = node;
    run_bump_size_ = alloc_size;
    return ProcessResult::kContinue;
  }

  ProcessResult Process(StoreTaggedFieldWithWriteBarrier* node,
                        const ProcessingState& state) {
    if (DeadNodeSweepingProcessor::IsSweepableDeadNode(node)) {
      return ProcessResult::kContinue;
    }
    if (CanElideWriteBarrier(node->ObjectInput().node())) {
      node->OverwriteWith<StoreTaggedFieldNoWriteBarrier>(
          node->offset(), node->store_mode(), node->property_key(),
          node->maybe_assigned());
      return ProcessResult::kRevisit;
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(StoreFixedArrayElementWithWriteBarrier* node,
                        const ProcessingState& state) {
    if (DeadNodeSweepingProcessor::IsSweepableDeadNode(node)) {
      return ProcessResult::kContinue;
    }
    if (CanElideWriteBarrier(node->ElementsInput().node())) {
      node->OverwriteWith<StoreFixedArrayElementNoWriteBarrier>();
      return ProcessResult::kRevisit;
    }
    return ProcessResult::kContinue;
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    if (DeadNodeSweepingProcessor::IsSweepableDeadNode(node)) {
      return ProcessResult::kContinue;
    }
    if constexpr (NodeT::kProperties.can_allocate() ||
                  NodeT::kProperties.can_lazy_deopt() ||
                  NodeT::kProperties.is_call()) {
      state_ = ReservationState{};
      ClearStraightLineRun();
    } else if constexpr (NodeT::kProperties.can_deopt()) {
      ClearStraightLineRun();
    }
    return ProcessResult::kContinue;
  }

 private:
  void ClearStraightLineRun() {
    run_head_ = nullptr;
    run_bump_size_ = 0;
  }

  void SetRunHeadBumpSize(int size) {
    if (auto* alloc = run_head_->TryCast<Allocation>()) {
      alloc->set_bump_size(size);
    } else {
      run_head_->Cast<FoldedAllocation>()->set_bump_size(size);
    }
  }

  bool CanElideWriteBarrier(ValueNode* object) const {
    if (v8_flags.single_generation) return false;
    if (state_.head == nullptr ||
        state_.head->allocation_type() != AllocationType::kYoung) {
      return false;
    }
    ValueNode* unwrapped = object->UnwrapAliases();
    if (auto* offset = unwrapped->TryCast<SubAllocation>()) {
      unwrapped = offset->BaseAllocationInput().node();
    }
    if (auto* folded = unwrapped->TryCast<FoldedAllocation>()) {
      unwrapped = folded->head();
    }
    return unwrapped == state_.head;
  }

  base::SmallVector<ReservationState, 16> exit_states_;
  ReservationState state_;
  ValueNode* run_head_ = nullptr;
  int run_bump_size_ = 0;
};

// Tracks which exception handlers are reachable by collecting catch blocks
// from throwing nodes. Unreachable exception handlers (and their successors)
// are aborted and marked dead.
class ReachableExceptionHandlerTracker {
 public:
  explicit ReachableExceptionHandlerTracker(Graph* graph)
      : graph_(graph), reachable_exception_handlers_(graph->zone()) {}

  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  void MarkReachable(BasicBlock* block) {
    reachable_exception_handlers_.insert(block);
  }

  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    // TODO(victorgomes): Support removing the unreachable blocks instead of
    // just skipping it.
    if (V8_UNLIKELY(block->IsUnreachable())) {
      return AbortBlock(block);
    }

    if (block->is_exception_handler_block()) {
      if (!IsReachable(block)) {
        return AbortBlock(block);
      }
    }
    return BlockProcessResult::kContinue;
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    if constexpr (NodeT::kProperties.can_throw()) {
      if (node->exception_handler_info()->HasExceptionHandler() &&
          !node->exception_handler_info()->ShouldLazyDeopt()) {
        MarkReachable(node->exception_handler_info()->catch_block());
      }
    }
    return ProcessResult::kContinue;
  }

 private:
  BlockProcessResult AbortBlock(BasicBlock* block) {
    block->OverwriteControlWithAbort(AbortReason::kUnreachable);
    block->mark_dead();
    graph_->set_may_have_unreachable_blocks();
    return BlockProcessResult::kSkip;
  }

  bool IsReachable(BasicBlock* block) const {
    return reachable_exception_handlers_.contains(block);
  }

  Graph* graph_;
  ZoneAbslFlatHashSet<BasicBlock*> reachable_exception_handlers_;
};

template <typename KnaProvider>
class CommonSubexpressionEliminationProcessor {
 public:
  explicit CommonSubexpressionEliminationProcessor(KnaProvider& kna_provider)
      : kna_provider_(kna_provider) {}

  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  void PostPhiProcessing() {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    if constexpr (ShouldCSE(Node::opcode_of<NodeT>) &&
                  IsFixedInputNode<NodeT>()) {
      // A value node is CSE'd by overwriting it in place with an Identity to
      // its equivalent. The Identity stores the equivalent in input slot 0, so
      // a zero-input value cannot be eliminated here. Checks produce no value
      // and are just removed, so they stay eligible regardless of input count.
      // TODO(victorgomes): Support CSE of zero-input value nodes.
      if constexpr (!std::is_base_of_v<ValueNode, NodeT> ||
                    NodeT::kInputCount >= 1) {
        return TryCSE(node);
      }
    }
    return ProcessResult::kContinue;
  }

 private:
  static constexpr bool ShouldCSE(Opcode op) {
    return Node::participate_in_cse(op) && !Node::needs_epoch_check(op);
  }

  KnownNodeAspects& known_node_aspects() {
    return kna_provider_.known_node_aspects();
  }

  template <typename NodeT>
  ProcessResult TryCSE(NodeT* node) {
    static_assert(IsFixedInputNode<NodeT>());
    static_assert(Node::participate_in_cse(Node::opcode_of<NodeT>));
    static_assert(!Node::needs_epoch_check(Node::opcode_of<NodeT>));
    std::array<ValueNode*, NodeT::kInputCount> inputs;
    int i = 0;
    for (ValueNode*& input : inputs) {
      input = node->input_node(i++)->UnwrapAliases();
    }
    cse::CanonicalizeCommutative<NodeT>(inputs);
    uint32_t hash = cse::HashNode(node, inputs);
    NodeT* equivalent = std::apply(
        [&](const auto&... opts) {
          return known_node_aspects().template FindExpression<NodeT>(
              hash, inputs, opts...);
        },
        node->options());
    if (equivalent) {
      DCHECK_NE(equivalent, node);
      // Value nodes forward their uses to the equivalent via an Identity;
      // checks have no result, so a plain removal suffices.
      if constexpr (std::is_base_of_v<ValueNode, NodeT>) {
        node->OverwriteWithIdentityTo(equivalent);
      }
      return ProcessResult::kRemove;
    }
    known_node_aspects().AddExpression(hash, node);
    return ProcessResult::kContinue;
  }

  KnaProvider& kna_provider_;
};

// TODO(victorgomes): This eliminator is block-local -- it clears its state at
// every basic-block boundary (PreProcessBasicBlock), so a bounds check only
// subsumes redundant checks, and only certifies Smi-safe indices, within the
// same block. Extend it to a dominator-tree / whole-graph walk so a check in a
// dominating block can eliminate checks (and fold Smi-size artifacts) in
// dominated successor blocks.
class BoundsCheckEliminationProcessor {
 public:
  explicit BoundsCheckEliminationProcessor(Graph* graph)
      : graph_(graph),
        current_block_bounds_checks_(graph->zone()),
        current_block_smi_safe_(graph->zone()) {}

  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  void PostPhiProcessing() {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }

  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    current_block_ = block;
    current_block_bounds_checks_.clear();
    current_block_smi_safe_.clear();
    scanned_current_block_ = false;
    return BlockProcessResult::kContinue;
  }

  ProcessResult Process(CheckTypedArrayBounds* node,
                        const ProcessingState& state) {
    if (TryElide(node, state)) {
      return ProcessResult::kRemove;
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(CheckInt32Condition* node,
                        const ProcessingState& state) {
    RecordIfSmiSafeIndex(node);
    if (TryElide(node, state)) {
      return ProcessResult::kRemove;
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(CheckInt32IsSmi* node, const ProcessingState&) {
    if (IsKnownSmiSafe(node->input_node(0))) {
      return ProcessResult::kRemove;
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(CheckedSmiSizedInt32* node, const ProcessingState&) {
    if (IsKnownSmiSafe(node->input_node(0))) {
      node->OverwriteWithIdentityTo(node->input_node(0));
      return ProcessResult::kRemove;
    }
    return ProcessResult::kContinue;
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }

 private:
  struct BoundsCheckInfo {
    int32_t max_index;
    bool emitted = false;
  };

  bool TryElide(Node* node, const ProcessingState& state) {
    int32_t index = 0;
    ValueNode* length = nullptr;
    if (!TryGetConstantBoundsCheck(node, &index, &length)) {
      return false;
    }

    if (!scanned_current_block_) {
      FindMaxConstantIndicesInBlock(state.node_index(), index, length);
    }

    auto it = current_block_bounds_checks_.find(length);
    if (it == current_block_bounds_checks_.end()) {
      return false;
    }

    auto& [max_index, emitted] = it->second;
    if (!emitted) {
      // Rewrite the very first bounds check in the block to check the maximum
      // index.
      if (index < max_index) {
        node->change_input(0, graph_->GetInt32Constant(max_index));
      }
      emitted = true;
      return false;
    } else if (index > max_index) {
      // This bounds check did not exist when FindMaxConstantIndicesInBlock was
      // called. Its index is larger than the maximum we found then, so we have
      // to emit a bounds check.

      // Future bounds checks can be elided if their index is less than the
      // index of this bounds check.
      max_index = index;
      return false;
    }
    // Any subsequent constant bounds checks on this length are redundant.
    return true;
  }

  bool TryGetConstantBoundsCheck(Node* node, int32_t* index_val,
                                 ValueNode** length) {
    ValueNode* index = nullptr;
    if (auto* typed_bounds_check = node->TryCast<CheckTypedArrayBounds>()) {
      index = typed_bounds_check->IndexInput().node();
      *length = typed_bounds_check->LengthInput().node();
    } else if (auto* int_bounds_check = node->TryCast<CheckInt32Condition>()) {
      if (int_bounds_check->condition() == AssertCondition::kUnsignedLessThan) {
        index = int_bounds_check->input_node(0);
        *length = int_bounds_check->input_node(1);
      } else {
        return false;
      }
    } else {
      return false;
    }
    if (std::optional<int32_t> const_index = TryGetInt32Constant(index)) {
      if (*const_index >= 0) {
        *index_val = *const_index;
        return true;
      }
    }
    return false;
  }

  // TODO(ahaas): This is a copy of MaglevReducer::TryGetInt32Constant. We
  // should share this logic.
  std::optional<int32_t> TryGetInt32Constant(ValueNode* value) {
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
      default:
        break;
    }
    return {};
  }

  void FindMaxConstantIndicesInBlock(int start_index, int32_t initial_index_val,
                                     ValueNode* initial_length) {
    scanned_current_block_ = true;
    // This function gets called when the first bounds check in the block with a
    // constant index is encountered. We can insert it directly into the map. We
    // then have to scan the rest of the block for other bounds checks with
    // constant indices.
    current_block_bounds_checks_.insert(
        {initial_length,
         BoundsCheckInfo{initial_index_val, /*emitted=*/false}});
    const auto& nodes = current_block_->nodes();
    for (size_t i = start_index + 1; i < nodes.size(); ++i) {
      Node* node = nodes[i];
      if (node == nullptr) continue;
      int32_t index = 0;
      ValueNode* length = nullptr;
      if (TryGetConstantBoundsCheck(node, &index, &length)) {
        auto it = current_block_bounds_checks_.find(length);
        if (it != current_block_bounds_checks_.end()) {
          it->second.max_index = std::max(it->second.max_index, index);
        } else {
          current_block_bounds_checks_.insert(
              {length, BoundsCheckInfo{index, /*emitted=*/false}});
        }
      }
    }
  }

  void RecordIfSmiSafeIndex(CheckInt32Condition* node) {
    if (node->condition() != AssertCondition::kUnsignedLessThan) return;
    if (!IsSmiBoundedLength(node->input_node(1))) return;
    current_block_smi_safe_.insert(node->input_node(0)->UnwrapAliases());
  }

  bool IsKnownSmiSafe(ValueNode* node) {
    return current_block_smi_safe_.contains(node->UnwrapAliases());
  }

  bool IsSmiBoundedLength(ValueNode* length) {
    length = length->UnwrapAliases();
    while (length->Is<CheckedSmiUntag>() || length->Is<UnsafeSmiUntag>()) {
      length = length->input_node(0)->UnwrapAliases();
    }
    if (auto* load = length->TryCast<LoadTaggedField>()) {
      return load->is_array_length() == IsArrayLength::kYes &&
             load->type() == NodeType::kSmi;
    }
    if (std::optional<int32_t> c = TryGetInt32Constant(length)) {
      return *c >= 0 && *c <= Smi::kMaxValue;
    }
    return false;
  }

  Graph* graph_;
  BasicBlock* current_block_ = nullptr;
  ZoneMap<ValueNode*, BoundsCheckInfo> current_block_bounds_checks_;
  ZoneAbslFlatHashSet<ValueNode*> current_block_smi_safe_;
  bool scanned_current_block_ = false;
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_POST_HOC_OPTIMIZATIONS_PROCESSORS_H_
