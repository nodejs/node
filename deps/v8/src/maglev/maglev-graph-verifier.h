// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_GRAPH_VERIFIER_H_
#define V8_MAGLEV_MAGLEV_GRAPH_VERIFIER_H_

#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-deopt-frame-visitor.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-post-hoc-optimizations-processors.h"
#include "src/zone/zone-containers.h"

namespace v8 {
namespace internal {
namespace maglev {

class Graph;

// TODO(victorgomes): Add more verification.
class MaglevGraphVerifier {
 public:
#ifdef DEBUG
  V8_EXPORT_PRIVATE static void Verify(MaglevCompilationInfo* compilation_info,
                                       Graph* graph, MaglevPhase phase);
#endif  // DEBUG

  explicit MaglevGraphVerifier(MaglevCompilationInfo* compilation_info,
                               MaglevPhase phase)
      : seen_(compilation_info->zone()),
        defined_(compilation_info->zone()),
        def_block_(compilation_info->zone()),
        idom_(compilation_info->zone()),
        rpo_number_(compilation_info->zone()),
        phase_(phase),
        // At kAnyUseMarking (and kRepresentationVerification before
        // DeadNodeSweeping in Maglev), PhiInputTaggingSinkingProcessor may
        // sink a tagging conversion into an edge-split block below a
        // still-unswept dead user, so skip verifying sweepable dead nodes
        // until DeadNodeSweeping runs.
        verify_sweepable_dead_nodes_(phase < MaglevPhase::kAnyUseMarking ||
                                     phase >= MaglevPhase::kDeadNodeSweeping) {
    if (compilation_info->has_graph_labeller()) {
      graph_labeller_ = compilation_info->graph_labeller();
    }
  }

  void PreProcessGraph(Graph* graph) {
    seen_.resize(graph->max_block_id());
    if (phase_ >= MaglevPhase::kAnyUseMarking) {
      alloc_exit_states_.clear();
      alloc_exit_states_.resize(graph->max_block_id(),
                                AllocationFoldingProcessor::ReservationState{});
    }
    if (v8_flags.maglev_verify_dominance) {
      rpo_number_.assign(graph->max_block_id(), -1);
      idom_.assign(graph->max_block_id(), nullptr);
      ComputeDominatorsAndDefBlocks(graph);
    }
  }
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    if (phase_ >= MaglevPhase::kAnyUseMarking) {
      alloc_exit_states_[block->id()] = alloc_state_;
    }
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    // Check Ids are unique.
    CHECK(!seen_[block->id()]);
    seen_[block->id()] = true;
    current_block_ = block;
    if (phase_ >= MaglevPhase::kAnyUseMarking) {
      alloc_state_ = AllocationFoldingProcessor::MergePredecessorStates(
          block, base::VectorOf(alloc_exit_states_));
    }
    VerifyPredecessors(block);
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

  ProcessResult Process(Dead* node, const ProcessingState& state) {
    if (graph_labeller_ != nullptr) {
      CHECK_GE(graph_labeller_->NodeId(node), 0);
    }
    CHECK_NE(phase_, MaglevPhase::kDeadNodeSweeping);
    node->VerifyInputs();
    if (v8_flags.maglev_verify_dominance) {
      MarkDefined(node);
    }
    return ProcessResult::kContinue;
  }

  ProcessResult Process(Allocation* node, const ProcessingState& state) {
    CHECK_GT(node->bump_size(), 0);
    CHECK_LE(node->bump_size(), node->reservation_size());
    CHECK_LE(node->reservation_size(), kMaxRegularHeapObjectSize);
    if (phase_ >= MaglevPhase::kAnyUseMarking &&
        !(node->HasBeenAnalysed() && node->HasBeenElided())) {
      alloc_state_ = {node, node->bump_size()};
    }
    return VerifyNode(node);
  }

  ProcessResult Process(FoldedAllocation* node, const ProcessingState& state) {
    CHECK_GE(phase_, MaglevPhase::kAnyUseMarking);
    CHECK_GT(node->bump_size(), 0);
    CHECK_NOT_NULL(node->head());
    CHECK_EQ(alloc_state_.head, node->head());
    CHECK_EQ(node->allocation_type(), node->head()->allocation_type());
    CHECK_LE(node->bump_size(),
             node->head()->reservation_size() - alloc_state_.reserved_size);
    alloc_state_.reserved_size += node->bump_size();
    return VerifyNode(node);
  }

  ProcessResult Process(SubAllocation* node, const ProcessingState& state) {
    CHECK_GE(phase_, MaglevPhase::kAnyUseMarking);
    ValueNode* base = node->BaseAllocationInput().node();
    int base_bump_size = 0;
    AllocationType base_type;
    if (auto* alloc = base->TryCast<Allocation>()) {
      base_bump_size = alloc->bump_size();
      base_type = alloc->allocation_type();
    } else {
      auto* folded = base->Cast<FoldedAllocation>();
      base_bump_size = folded->bump_size();
      base_type = folded->allocation_type();
    }
    CHECK_EQ(node->allocation_type(), base_type);
    CHECK_GT(node->offset(), 0);
    CHECK_LT(node->offset(), base_bump_size);
    return VerifyNode(node);
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState& state) {
    if (!verify_sweepable_dead_nodes_ &&
        DeadNodeSweepingProcessor::IsSweepableDeadNode(node)) {
      if (graph_labeller_ != nullptr) {
        CHECK_GE(graph_labeller_->NodeId(node), 0);
      }
      return ProcessResult::kContinue;
    }
    if constexpr (NodeT::kProperties.can_allocate() ||
                  NodeT::kProperties.can_lazy_deopt() ||
                  NodeT::kProperties.is_call()) {
      if (phase_ >= MaglevPhase::kAnyUseMarking) {
        alloc_state_ = {};
      }
    }
    return VerifyNode(node);
  }

 private:
  template <typename NodeT>
  ProcessResult VerifyNode(NodeT* node) {
    if (graph_labeller_ != nullptr) {
      CHECK_GE(graph_labeller_->NodeId(node), 0);
    }
    if (phase_ == MaglevPhase::kDeadNodeSweeping) {
      CHECK(!DeadNodeSweepingProcessor::IsSweepableDeadNode(node));
      VerifyPostDeadNodeSweeping(node);
    }
    VerifyInputOpcodes(node);
    node->VerifyInputs();
    VerifyDominanceAndMarkDefined(node);
    return ProcessResult::kContinue;
  }

  // Keep node-independent checks out of Process<NodeT> (and out-of-line) to
  // avoid instantiating and inlining them for every Maglev node type.
  V8_NOINLINE void VerifyPostDeadNodeSweeping(NodeBase* node) {
    CHECK(!node->Is<Identity>());
    CHECK(!node->Is<ReturnedValue>());
    for (Input input : node->inputs()) {
      CHECK(input.node()->is_used());
    }
    const NodeBase* const_node = node;
    if (const_node->properties().has_eager_deopt_info()) {
      const_node->eager_deopt_info()->ForEachInput([](ValueNode* slot) {
        if (slot != nullptr) CHECK(slot->is_used());
      });
    }
    if (const_node->properties().can_lazy_deopt()) {
      const ValueNode* value_node = const_node->TryCast<ValueNode>();
      const_node->lazy_deopt_info()->ForEachInput([&](ValueNode* slot) {
        if (slot != nullptr && slot != value_node) CHECK(slot->is_used());
      });
      VerifyLazyDeoptFrameMaterialization(node->lazy_deopt_info());
    }
  }

  static V8_NOINLINE void VerifyInputOpcodes(NodeBase* node) {
    for (Input input : node->inputs()) {
      Opcode op = input.node()->opcode();
      CHECK_GE(op, kFirstOpcode);
      CHECK_LE(op, kLastOpcode);
    }
  }

  V8_NOINLINE void VerifyDominanceAndMarkDefined(NodeBase* node) {
    if (v8_flags.maglev_verify_dominance) {
      VerifyInputDominance(node);
      VerifyEagerDeoptFrameDominance(node);
      VerifyLazyDeoptFrameDominance(node);
      MarkDefined(node);
    }
  }

  void VerifyPredecessors(BasicBlock* block) {
    if (block->is_loop()) {
      CHECK_GE(block->predecessor_count(), 1);
      CHECK_LE(block->predecessor_count(), 2);
      CHECK_IMPLIES(
          block->predecessor_count() == 1,
          block->state()->is_resumable_loop() || block->IsUnreachable());
      CHECK(block->backedge_predecessor()->control_node()->Is<JumpLoop>());
    }
    if (block->has_phi()) {
      for (Phi* phi : *block->phis()) {
        CHECK_EQ(phi->input_count(), block->predecessor_count());
      }
    }
  }

  // Immediate dominators (Cooper-Harvey-Kennedy) and each value's defining
  // block, so the dominance checks below can ask real dominance questions.
  // TODO(victorgomes): Consider merging this with Turboshaft's dominator-tree
  // computation (DominatorForwardTreeNode in compiler/turboshaft/graph.h).
  void ComputeDominatorsAndDefBlocks(Graph* graph) {
    auto& blocks = graph->blocks();
    const int block_count = static_cast<int>(blocks.size());
    for (int i = 0; i < block_count; ++i) {
      BasicBlock* block = blocks[i];
      rpo_number_[block->id()] = i;
      if (block->has_phi()) {
        for (Phi* phi : *block->phis()) def_block_[phi] = block;
      }
      for (Node* node : block->nodes()) {
        if (node == nullptr) continue;
        if (ValueNode* value = node->TryCast<ValueNode>()) {
          def_block_[value] = block;
        }
      }
    }
    if (block_count == 0) return;
    BasicBlock* entry = blocks[0];
    // The entry is its own immediate dominator: a self-reference marks the root
    // of the dominator tree, while nullptr marks an unreachable block.
    idom_[entry->id()] = entry;
    bool changed = true;
    while (changed) {
      changed = false;
      for (int i = 1; i < block_count; ++i) {
        BasicBlock* block = blocks[i];
        BasicBlock* new_idom = nullptr;
        block->ForEachPredecessor([&](BasicBlock* pred) {
          if (pred == nullptr) return;
          if (idom_[pred->id()] == nullptr) return;  // not yet processed
          new_idom = new_idom == nullptr ? pred : Intersect(pred, new_idom);
        });
        if (new_idom == nullptr) continue;
        if (idom_[block->id()] != new_idom) {
          idom_[block->id()] = new_idom;
          changed = true;
        }
      }
    }
  }

  BasicBlock* Intersect(BasicBlock* a, BasicBlock* b) {
    while (a != b) {
      while (rpo_number_[a->id()] > rpo_number_[b->id()]) a = idom_[a->id()];
      while (rpo_number_[b->id()] > rpo_number_[a->id()]) b = idom_[b->id()];
    }
    return a;
  }

  // Whether `def_block` dominates `use_block` (a block dominates itself).
  bool BlockDominates(BasicBlock* def_block, BasicBlock* use_block) {
    if (def_block == use_block) return true;
    // A use in an unreachable block never executes, so don't flag it. Reachable
    // blocks only have reachable dominators, so the walk never reads a null.
    if (idom_[use_block->id()] == nullptr) return true;
    return Intersect(def_block, use_block) == def_block;
  }

  // Some nodes don't belong to a given block (eg, Constants, Parameters...) and
  // so it's always valid to use them even though they aren't defined. All other
  // nodes should be defined before they are used.
  bool RequiresDefinition(ValueNode* node) {
    Opcode opcode = node->opcode();
    if (IsConstantNode(opcode)) return false;
    if (opcode == Opcode::kInitialValue) return false;
    if (opcode == Opcode::kDeadValue) return false;
    return true;
  }

  ValueNode* UnwrapDetachedIdentities(ValueNode* value) {
    while (value->Is<Identity>() && !def_block_.contains(value)) {
      value = value->input(0).node();
    }
    return value;
  }

  // Whether `value` dominates a use in `use_block`.
  bool ValueDominatesUse(ValueNode* value, BasicBlock* use_block) {
    value = UnwrapDetachedIdentities(value);
    auto def_it = def_block_.find(value);
    if (def_it == def_block_.end()) {
      return !RequiresDefinition(value);
    }
    BasicBlock* def_block = def_it->second;
    // Same block: the definition must come before the use (tracked as we go).
    if (def_block == use_block) return defined_.contains(value);
    return BlockDominates(def_block, use_block);
  }

  // Block-level dominance for phi inputs, which read the live-out value of a
  // predecessor and so ignore intra-block ordering.
  bool ValueBlockDominatesUse(ValueNode* value, BasicBlock* use_block) {
    value = UnwrapDetachedIdentities(value);
    auto def_it = def_block_.find(value);
    if (def_it == def_block_.end()) {
      return !RequiresDefinition(value);
    }
    return BlockDominates(def_it->second, use_block);
  }

  // Every value input must dominate its use: a phi input must dominate its
  // predecessor block, every other input must dominate the node.
  void VerifyInputDominance(NodeBase* node) {
    if (Phi* phi = node->TryCast<Phi>()) {
      for (int i = 0; i < phi->input_count(); ++i) {
        ValueNode* value = phi->input(i).node();
        if (ValueBlockDominatesUse(value, phi->predecessor_at(i))) continue;
        FATAL(
            "Maglev verification: input %d (a %s) of a Phi does not dominate "
            "its predecessor (dominance violation)",
            i, OpcodeToString(value->opcode()));
      }
      return;
    }
    for (Input input : node->inputs()) {
      ValueNode* value = input.node();
      if (ValueDominatesUse(value, current_block_)) continue;
      FATAL(
          "Maglev verification: a %s input of a %s does not dominate its use "
          "(dominance violation)",
          OpcodeToString(value->opcode()), OpcodeToString(node->opcode()));
    }
  }

  // Every value in a node's eager deopt frame must dominate the node.
  void VerifyEagerDeoptFrameDominance(const NodeBase* node) {
    if (!node->properties().has_eager_deopt_info()) return;
    node->eager_deopt_info()->ForEachInput([&](ValueNode* slot) {
      if (slot == nullptr) return;
      if (ValueDominatesUse(slot, current_block_)) return;
      FATAL(
          "Maglev verification: a %s in the eager deopt frame of a %s does not "
          "dominate its use (deopt-frame dominance violation)",
          OpcodeToString(slot->opcode()), OpcodeToString(node->opcode()));
    });
  }

  // Lazy-frame closure/receiver and builtin-continuation receiver slots are
  // read by stack walks without materializing virtual objects.
  void VerifyLazyDeoptFrameMaterialization(const LazyDeoptInfo* deopt_info) {
    auto check_materialized = [](const ValueNode* value) {
      CHECK_NOT_NULL(value);
      CHECK(!value->Is<VirtualObject>());
      if (const Allocation* alloc = value->TryCast<Allocation>()) {
        CHECK(!alloc->HasBeenAnalysed() || alloc->HasEscaped());
      }
    };
    for (const DeoptFrame* frame = &deopt_info->top_frame(); frame != nullptr;
         frame = frame->parent()) {
      switch (frame->type()) {
        case DeoptFrame::FrameType::kInterpretedFrame: {
          const InterpretedDeoptFrame& interpreted = frame->as_interpreted();
          check_materialized(interpreted.closure());
          check_materialized(interpreted.frame_state()->GetValueOf(
              interpreter::Register::receiver(), interpreted.unit()));
          break;
        }
        case DeoptFrame::FrameType::kBuiltinContinuationFrame: {
          const BuiltinContinuationDeoptFrame& continuation =
              frame->as_builtin_continuation();
          if (!continuation.parameters().empty()) {
            check_materialized(continuation.parameters().front());
          }
          break;
        }
        case DeoptFrame::FrameType::kInlinedArgumentsFrame:
        case DeoptFrame::FrameType::kConstructInvokeStubFrame:
          break;
      }
    }
  }

  // Every value in a node's lazy deopt frame (except the node's own result)
  // must dominate the node.
  void VerifyLazyDeoptFrameDominance(const NodeBase* node) {
    if (!node->properties().can_lazy_deopt()) return;
    const ValueNode* value_node = node->TryCast<ValueNode>();
    node->lazy_deopt_info()->ForEachInput([&](ValueNode* slot) {
      if (slot == nullptr) return;
      // Skip the node's own result value in the lazy deopt frame.
      if (value_node != nullptr && slot == value_node) return;
      if (ValueDominatesUse(slot, current_block_)) return;
      FATAL(
          "Maglev verification: a %s in the lazy deopt frame of a %s does not "
          "dominate its use (deopt-frame dominance violation)",
          OpcodeToString(slot->opcode()), OpcodeToString(node->opcode()));
    });
  }

  void MarkDefined(NodeBase* node) {
    if (ValueNode* value = node->TryCast<ValueNode>()) {
      defined_.insert(value);
    }
  }

  MaglevGraphLabeller* graph_labeller_ = nullptr;
  ZoneVector<bool> seen_;
  ZoneUnorderedSet<ValueNode*> defined_;
  ZoneUnorderedMap<ValueNode*, BasicBlock*> def_block_;
  ZoneVector<BasicBlock*> idom_;
  ZoneVector<int> rpo_number_;
  BasicBlock* current_block_ = nullptr;
  MaglevPhase phase_;
  base::SmallVector<AllocationFoldingProcessor::ReservationState, 16>
      alloc_exit_states_;
  AllocationFoldingProcessor::ReservationState alloc_state_;
  bool verify_sweepable_dead_nodes_;
};

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_GRAPH_VERIFIER_H_
