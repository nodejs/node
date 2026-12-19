// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_GRAPH_PROCESSOR_H_
#define V8_MAGLEV_MAGLEV_GRAPH_PROCESSOR_H_

#include <algorithm>
#include <concepts>
#include <type_traits>

#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/compiler/bytecode-analysis.h"
#include "src/compiler/js-heap-broker.h"
#include "src/execution/local-isolate.h"
#include "src/heap/local-heap.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"

namespace v8 {
namespace internal {
namespace maglev {

// The GraphProcessor takes a NodeProcessor, and applies it to each Node in the
// Graph by calling NodeProcessor::Process on each Node.
//
// The GraphProcessor also keeps track of the current ProcessingState, and
// passes this to the Process method.
//
// It expects a NodeProcessor class with:
//
//   // A function that processes the graph before the nodes are walked.
//   void PreProcessGraph(Graph* graph);
//
//   // A function that processes the graph after the nodes are walked.
//   void PostProcessGraph(Graph* graph);
//
//   // A function that processes each basic block before its nodes are walked.
//   BlockProcessResult PreProcessBasicBlock(BasicBlock* block);
//
//   // Process methods for each Node type. The GraphProcessor switches over
//   // the Node's opcode, casts it to the appropriate FooNode, and dispatches
//   // to NodeProcessor::Process. It's then up to the NodeProcessor to provide
//   // either distinct Process methods per Node type, or using templates or
//   // overloading as appropriate to group node processing.
//   void Process(FooNode* node, const ProcessingState& state) {}
//
// Safepoints:
// Long unparked compilation passes poll for safepoint requests before each
// block and node to avoid blocking GC. Consequently, a GC can trigger between
// Process() calls or synchronously inside the poll on the main thread.
//
//   // Invariant: NodeProcessors must never hold raw Tagged<> values across
//   // node visits
template <typename NodeProcessor>
class GraphProcessor;
template <typename NodeProcessor>
class GraphBackwardProcessor;
template <typename... Processors>
class NodeMultiProcessor;

enum class BlockProcessResult {
  kContinue,     // Process exited normally.
  kSkip,         // Skip processing this blockand and do not call the following
                 // processors. Only valid for PreProcessBasicBlock.
  kRevisitLoop,  // Revisit the current loop, assuming that the current block
                 // ends with a JumpLoop (no MultiProcessor support, and only
                 // valid for PostProcessBasicBlock)
};

enum class ProcessResult {
  kContinue,  // Process exited normally, and the following processors will be
              // called on the node.
  kRemove,    // Remove the current node from the graph (and do not call the
              // following processors). If the node processor supports splicing
              // and recorded a pending splice during Process(), the visited
              // node is rewritten to Identity-to-spliced-result, the subgraph
              // blocks are stitched in, and tail nodes + original control move
              // to the join block. Only the first node processor can record a
              // splice.
  kRevisit,   // Process this node again. Note that the node is allowed to have
              // changed.
              // TODO(dmercadier): add a DCHECK to ensure that processors
              // converge and that we're not revisiting identical nodes.
  kTruncateBlock,  // Remove all nodes from this point from the basic block
                   // (including the current node) and do not call the following
                   // processors. If the node processor supports splicing and
                   // recorded a pending splice during Process(), the subgraph
                   // is stitched in before the truncation point (the visited
                   // node and the tail are dropped; the subgraph's exit takes
                   // the original control, which becomes a dead edge).
  kAbort,      // Stop processing now, do not process subsequent nodes/blocks.
               // Should not be used when processing Constants.
};

class ProcessingState {
 public:
  static constexpr int kNoNodeIndex = -1;

  explicit ProcessingState(Graph* graph, int current_block_index,
                           int node_index = kNoNodeIndex)
      : graph_(graph),
        current_block_index_(current_block_index),
        node_index_(node_index) {
    DCHECK_IMPLIES(node_index != kNoNodeIndex, node_index >= 0);
  }

  // Disallow copies, since the underlying frame states stay mutable.
  ProcessingState(const ProcessingState&) = delete;
  ProcessingState& operator=(const ProcessingState&) = delete;

  BasicBlock* block() const {
    if (current_block_index_ == graph_->num_blocks()) {
      return nullptr;
    }
    return graph_->blocks()[current_block_index_];
  }

  BasicBlock* next_block() const {
    if (current_block_index_ + 1 >= static_cast<int>(graph_->blocks().size())) {
      return nullptr;
    }
    return graph_->blocks()[current_block_index_ + 1];
  }

  int node_index() const {
    DCHECK_GE(node_index_, 0);
    return node_index_;
  }

 private:
  Graph* graph_;
  int current_block_index_;
  const int node_index_;  // Index inside the basic block.
};

// The LocalHeap that graph walks poll for safepoint requests. Falls back to the
// main thread's LocalHeap for synchronous (main-thread) compilation.
inline LocalHeap* GetLocalHeapForSafepointPolling(Graph* graph) {
  return graph->broker()->local_isolate_or_isolate()->heap();
}

namespace detail {
template <typename F>
struct is_node_base_process_fn : std::false_type {};
template <typename C, typename... Params>
struct is_node_base_process_fn<ProcessResult (C::*)(NodeBase*, Params...)>
    : std::true_type {};
template <typename C, typename... Params>
struct is_node_base_process_fn<ProcessResult (C::*)(NodeBase*, Params...) const>
    : std::true_type {};

// Matches processors whose only Process() method is a non-overloaded,
// non-template member taking NodeBase* (so switching on NODE_BASE_LIST would
// immediately upcast back to NodeBase*).
template <typename P>
concept HasOnlyNodeBaseProcess = requires {
  &P::Process;
} && is_node_base_process_fn<decltype(&P::Process)>::value;

template <typename... Processors, typename... Args>
V8_INLINE ProcessResult
DispatchNodeBase(NodeMultiProcessor<Processors...>& processor, NodeBase* node,
                 const Args&... args) {
  // NodeMultiProcessor::Process(NodeBase*, ...) dispatches each sub-processor
  // individually, so expanding the outer NODE_BASE_LIST switch here would
  // immediately upcast back to NodeBase*.
  return processor.Process(node, args...);
}

template <typename Processor, typename... Args>
ProcessResult DispatchNodeBase(Processor& processor, NodeBase* node,
                               const Args&... args) {
  if constexpr (HasOnlyNodeBaseProcess<std::remove_cv_t<Processor>>) {
    return processor.Process(node, args...);
  } else {
    switch (node->opcode()) {
#define CASE(OPCODE)      \
  case Opcode::k##OPCODE: \
    return processor.Process(node->Cast<OPCODE>(), args...);
      NODE_BASE_LIST(CASE)
#undef CASE
    }
    UNREACHABLE();
  }
}
}  // namespace detail

template <typename NodeProcessor>
class GraphProcessor {
 public:
  template <typename... Args>
  explicit GraphProcessor(Args&&... args)
      : node_processor_(std::forward<Args>(args)...) {}

  void ProcessGraph(Graph* graph) {
    graph_ = graph;
    LocalHeap* local_heap = GetLocalHeapForSafepointPolling(graph);
    // Initializing {current_block_index_} to `graph->num_blocks()` so that
    // the ProcessingState can return nullptr as the block of the constant
    // nodes.
    current_block_index_ = graph->num_blocks();
    node_processor_.PreProcessGraph(graph);

    auto process_constants = [&](auto& map) {
      for (auto it = map.begin(); it != map.end();) {
        ProcessResult result =
            node_processor_.Process(it->second, GetCurrentState(0));
        switch (result) {
          [[likely]] case ProcessResult::kContinue:
            ++it;
            break;
          case ProcessResult::kRevisit:
            break;
          case ProcessResult::kRemove:
            it = map.erase(it);
            break;
          case ProcessResult::kTruncateBlock:
          case ProcessResult::kAbort:
            UNREACHABLE();
        }
      }
    };
    // LINT.IfChange(maglev_constant_nodes)
    process_constants(graph->heap_constants());
    process_constants(graph->root());
    process_constants(graph->smi());
    process_constants(graph->tagged_index());
    process_constants(graph->int32());
    process_constants(graph->uint32());
    process_constants(graph->intptr());
    process_constants(graph->float64());
    process_constants(graph->holey_float64());
    process_constants(graph->heap_number());
    process_constants(graph->trusted_constants());
    // LINT.ThenChange(/src/maglev/maglev-graph-processor.h:maglev_backward_constant_nodes)

    for (current_block_index_ = 0; current_block_index_ < graph->num_blocks();
         current_block_index_++) {
      BasicBlock* block = graph->blocks()[current_block_index_];
      if (V8_UNLIKELY(block->is_dead())) continue;
      bool process_control_block = true;

      local_heap->Safepoint();
      BlockProcessResult preprocess_result =
          node_processor_.PreProcessBasicBlock(block);
      switch (preprocess_result) {
        [[likely]] case BlockProcessResult::kContinue:
          break;
        case BlockProcessResult::kSkip:
          continue;
        case BlockProcessResult::kRevisitLoop:
          UNREACHABLE();
      }

      if (block->has_phi()) {
        auto& phis = *block->phis();
        for (auto it = phis.begin(); it != phis.end();) {
          Phi* phi = *it;
          ProcessResult result =
              node_processor_.Process(phi, GetCurrentState());
          switch (result) {
            [[likely]] case ProcessResult::kContinue:
              ++it;
              break;
            case ProcessResult::kRevisit:
              break;
            case ProcessResult::kRemove:
              it = phis.RemoveAt(it);
              break;
            case ProcessResult::kAbort:
              return;
            case ProcessResult::kTruncateBlock:
              UNREACHABLE();
          }
        }
      }

      node_processor_.PostPhiProcessing();

      for (node_it_ = block->nodes().begin();
           node_it_ != block->nodes().end();) {
        Node* node = *node_it_;
        if (node == nullptr) {
          ++node_it_;
          continue;
        }
        local_heap->Safepoint();
#ifdef DEBUG
        const Node* const* debug_nodes_data = nullptr;
        size_t debug_nodes_size = 0;
        if constexpr (SupportsSplice<NodeProcessor>) {
          debug_nodes_data = block->nodes().data();
          debug_nodes_size = block->nodes().size();
        }
#endif
        ProcessResult result = ProcessNodeBase(
            node, GetCurrentState(node_it_ - block->nodes().begin()));
        if constexpr (SupportsSplice<NodeProcessor>) {
          // A pending splice is only consumed by kRemove / kTruncateBlock;
          // any other result with a pending splice would leak it into the
          // next node and apply it at the wrong site.
          DCHECK_IMPLIES(node_processor_.HasPendingSplice(),
                         result == ProcessResult::kRemove ||
                             result == ProcessResult::kTruncateBlock);
#ifdef DEBUG
          if (!node_processor_.HasPendingSplice() &&
              result != ProcessResult::kTruncateBlock) {
            DCHECK_EQ(debug_nodes_data, block->nodes().data());
            DCHECK_EQ(debug_nodes_size, block->nodes().size());
          }
#endif
        }
        switch (result) {
          [[likely]] case ProcessResult::kContinue:
            ++node_it_;
            break;
          case ProcessResult::kRevisit:
            break;
          case ProcessResult::kRemove:
            if constexpr (SupportsSplice<NodeProcessor>) {
              if (node_processor_.HasPendingSplice()) {
                ApplyPendingSplice(block, node, /*truncate=*/false);
                break;
              }
            }
            *node_it_ = nullptr;
            ++node_it_;
            break;
          case ProcessResult::kTruncateBlock:
            if constexpr (SupportsSplice<NodeProcessor>) {
              if (node_processor_.HasPendingSplice()) {
                ApplyPendingSplice(block, node, /*truncate=*/true);
                break;
              }
            }
            block->TruncateAt(node);
            node_it_ = block->nodes().end();
            graph_->set_may_have_unreachable_blocks(true);
            break;
          case ProcessResult::kAbort:
            return;
        }
      }

      while (process_control_block) {
        ProcessResult control_result =
            ProcessNodeBase(block->control_node(), GetCurrentState());
        process_control_block = false;
        switch (control_result) {
          [[likely]] case ProcessResult::kContinue:
            break;
          case ProcessResult::kRevisit:
            process_control_block = true;
            break;
          case ProcessResult::kAbort:
            return;
          case ProcessResult::kRemove:
          case ProcessResult::kTruncateBlock:
            UNREACHABLE();
        }
      }
      BlockProcessResult post_action =
          node_processor_.PostProcessBasicBlock(block);
      switch (post_action) {
        case BlockProcessResult::kContinue:
          break;
        case BlockProcessResult::kRevisitLoop: {
          JumpLoop* jump = block->control_node()->Cast<JumpLoop>();
          current_block_index_ = graph->block_offset(jump->target()) - 1;
          break;
        }
        case BlockProcessResult::kSkip:
          UNREACHABLE();
      }
      continue;
    }

    node_processor_.PostProcessGraph(graph);
  }

  NodeProcessor& node_processor() { return node_processor_; }
  const NodeProcessor& node_processor() const { return node_processor_; }

 private:
  ProcessingState GetCurrentState(
      size_t node_index = ProcessingState::kNoNodeIndex) {
    return ProcessingState(graph_, current_block_index_,
                           static_cast<int>(node_index));
  }

  ProcessResult ProcessNodeBase(NodeBase* node, const ProcessingState& state) {
    return detail::DispatchNodeBase(node_processor_, node, state);
  }

  // The NodeProcessor supports the SpliceAndContinue protocol.
  template <typename NP>
  static constexpr bool SupportsSplice = requires(NP* np) {
    np->TakePendingSplice();
    np->HasPendingSplice();
  };

  // Splices the subgraph recorded by the processor's reducer into the
  // graph at the visited node. If `truncate` is false, the tail (after the
  // visited node) moves to splice.exit; the visited node itself is expected
  // to have already been rewritten by the processor's visitor (typically
  // to Identity-to-spliced-result). If `truncate` is true, the visited
  // node and tail are dropped (the reduction aborted with partial subgraph
  // nodes already emitted) and the graph is marked as potentially having
  // unreachable blocks.
  void ApplyPendingSplice(BasicBlock* block, Node* node, bool truncate)
    requires SupportsSplice<NodeProcessor>
  {
    auto splice = node_processor_.TakePendingSplice();

    ZoneVector<Node*> tail_nodes(graph_->zone());
    if (truncate) {
      // Drop the visited node and everything after it.
      block->TruncateAt(node);
    } else {
      // The visitor must have rewritten the visited node to an Identity
      // (typically to the spliced result Phi), so uses on the join-block
      // side observe the merged value.
      DCHECK(node->Is<Identity>());
      tail_nodes = block->Split(node, graph_->zone());
    }

    // Redirect `block`'s control flow to the subgraph entry. The original
    // control becomes the exit block's control.
    // TODO(victorgomes): We can avoid creating the new Jump node by appending
    // the splice block entry.
    ControlNode* original_control = block->reset_control_node();
    BasicBlockRef* jump_ref = graph_->zone()->New<BasicBlockRef>();
    Jump* jump_to_entry =
        NodeBase::New<Jump>(graph_->zone(), /*input_count=*/0, jump_ref);
    jump_ref->Bind(splice.entry);
    jump_to_entry->set_owner(block);
    block->set_control_node(jump_to_entry);
    splice.entry->set_predecessor(block);
    if (graph_->has_graph_labeller()) {
      graph_->graph_labeller()->RegisterNode(
          jump_to_entry, graph_->graph_labeller()->GetNodeProvenance(node));
    }

    if (splice.exit == nullptr) {
      // The subgraph deopts/throws on every path, so there is no join block to
      // reconnect: the original control (and the already-truncated tail) is
      // dead. Unwire its successors from `block`.
      DCHECK(truncate);
      block->RemovePredecessorFollowing(original_control);
    } else {
      // Move tail (if any) + original control to the join block.
      for (Node* n : tail_nodes) {
        if (n == nullptr) continue;
        n->set_owner(splice.exit);
        splice.exit->nodes().push_back(n);
      }
      original_control->set_owner(splice.exit);
      splice.exit->set_control_node(original_control);

      // Successors of the original control had `block` as predecessor;
      // they now have the join block.
      splice.exit->ForEachSuccessor(
          [block, exit = splice.exit](BasicBlock* succ) {
            if (!succ->has_state()) {
              DCHECK_EQ(succ->predecessor(), block);
              succ->set_predecessor(exit);
              return;
            }
            for (int i = 0; i < succ->predecessor_count(); i++) {
              if (succ->predecessor_at(i) == block) {
                succ->state()->set_predecessor_at(i, exit);
                break;
              }
            }
          });
    }

    graph_->AddBlocksAt(splice.all_blocks, current_block_index_);
    node_it_ = block->nodes().end();

    if (truncate) {
      graph_->set_may_have_unreachable_blocks(true);
    }
  }

  NodeProcessor node_processor_;
  Graph* graph_;
  int current_block_index_;
  NodeIterator node_it_;
};

template <typename NodeProcessor>
class GraphBackwardProcessor {
 public:
  template <typename... Args>
  explicit GraphBackwardProcessor(Args&&... args)
      : node_processor_(std::forward<Args>(args)...) {}

  void ProcessGraph(Graph* graph) {
    LocalHeap* local_heap = GetLocalHeapForSafepointPolling(graph);
    node_processor_.PreProcessGraph(graph);

    for (BasicBlock* block : base::Reversed(graph->blocks())) {
      if (V8_UNLIKELY(block->is_dead())) continue;
      local_heap->Safepoint();
      BlockProcessResult preprocess_result =
          node_processor_.PreProcessBasicBlock(block);
      switch (preprocess_result) {
        [[likely]] case BlockProcessResult::kContinue:
          break;
        case BlockProcessResult::kSkip:
          continue;
        case BlockProcessResult::kRevisitLoop:
          UNREACHABLE();
      }

      {
        ProcessResult control_result = ProcessNodeBase(block->control_node());
        switch (control_result) {
          [[likely]] case ProcessResult::kContinue:
            break;
          case ProcessResult::kAbort:
            return;
          case ProcessResult::kRevisit:
          case ProcessResult::kRemove:
          case ProcessResult::kTruncateBlock:
            UNREACHABLE();
        }
      }

      for (Node* node : base::Reversed(block->nodes())) {
        if (node == nullptr) continue;
        local_heap->Safepoint();
        ProcessResult result = ProcessNodeBase(node);
        switch (result) {
          [[likely]] case ProcessResult::kContinue:
            break;
          case ProcessResult::kAbort:
            return;
          case ProcessResult::kRevisit:
          case ProcessResult::kRemove:
          case ProcessResult::kTruncateBlock:
            UNREACHABLE();
        }
      }

      if (block->has_phi()) {
        auto& phis = *block->phis();
        for (auto it = phis.begin(); it != phis.end();) {
          Phi* phi = *it;
          ProcessResult result = node_processor_.Process(phi);
          switch (result) {
            [[likely]] case ProcessResult::kContinue:
              ++it;
              break;
            case ProcessResult::kRemove:
              it = phis.RemoveAt(it);
              break;
            case ProcessResult::kAbort:
              return;
            case ProcessResult::kTruncateBlock:
            case ProcessResult::kRevisit:
              UNREACHABLE();
          }
        }
      }

      node_processor_.PostProcessBasicBlock(block);
    }

    auto process_constants = [&](auto& map) {
      for (auto it = map.begin(); it != map.end();) {
        ProcessResult result = node_processor_.Process(it->second);
        switch (result) {
          [[likely]] case ProcessResult::kContinue:
            ++it;
            break;
          case ProcessResult::kRemove:
            it = map.erase(it);
            break;
          case ProcessResult::kRevisit:
          case ProcessResult::kAbort:
          case ProcessResult::kTruncateBlock:
            UNREACHABLE();
        }
      }
    };

  // LINT.IfChange(maglev_backward_constant_nodes)
    process_constants(graph->heap_constants());
    process_constants(graph->root());
    process_constants(graph->smi());
    process_constants(graph->tagged_index());
    process_constants(graph->int32());
    process_constants(graph->uint32());
    process_constants(graph->intptr());
    process_constants(graph->float64());
    process_constants(graph->holey_float64());
    process_constants(graph->heap_number());
    process_constants(graph->trusted_constants());
  // LINT.ThenChange(/src/maglev/maglev-graph-processor.h:maglev_constant_nodes)

    node_processor_.PostProcessGraph(graph);
  }

 private:
  ProcessResult ProcessNodeBase(NodeBase* node) {
    return detail::DispatchNodeBase(node_processor_, node);
  }

  NodeProcessor node_processor_;
};

// A NodeProcessor that wraps multiple NodeProcessors, and forwards to each of
// them iteratively.
template <>
class NodeMultiProcessor<> {
 public:
  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  template <typename... Args>
  V8_INLINE ProcessResult Process(NodeBase* node, const Args&... args) {
    return ProcessResult::kContinue;
  }
  void PostPhiProcessing() {}

 protected:
  template <typename... Args>
  V8_INLINE void ProcessInserted(NodeBase* node, const Args&... args) {}
};

namespace detail {

template <typename P>
concept SupportsInsertedNodes = requires(P& p) {
  p.new_nodes_at();
  p.new_nodes_at_end();
};

// Downstream processors opt in to seeing buffered nodes inserted by an earlier
// processor (default false). Intended for accounting/observer passes (e.g. phi
// use hints, liveness) that return kContinue; optimizing/KNA-sharing passes are
// already handled inline by MaglevReducer.
template <typename P>
concept VisitsInsertedNodes = requires {
  {
    std::remove_reference_t<P>::kVisitInsertedNodes
  } -> std::convertible_to<bool>;
} && std::remove_reference_t<P>::kVisitInsertedNodes;

template <typename P>
concept ComputesLiveness = requires {
  {
    std::remove_reference_t<P>::kComputesLiveness
  } -> std::convertible_to<bool>;
} && std::remove_reference_t<P>::kComputesLiveness;

template <typename P>
concept NeedsLivenessInPostProcess = requires {
  {
    std::remove_reference_t<P>::kNeedsLivenessInPostProcess
  } -> std::convertible_to<bool>;
} && std::remove_reference_t<P>::kNeedsLivenessInPostProcess;

}  // namespace detail

template <typename Processor, typename... Processors>
class NodeMultiProcessor<Processor, Processors...>
    : NodeMultiProcessor<Processors...> {
  using Base = NodeMultiProcessor<Processors...>;

 public:
  template <typename... Args>
  explicit NodeMultiProcessor(Processor&& processor, Args&&... processors)
      : Base(std::forward<Args>(processors)...),
        processor_(std::forward<Processor>(processor)) {}
  template <typename... Args>
  explicit NodeMultiProcessor(Args&&... processors)
      : Base(std::forward<Args>(processors)...) {}

  // Dispatches each processor in the chain over `NodeBase*` independently so
  // `NodeMultiProcessor<Processors...>` does not instantiate a combined
  // `Process<NodeT>` across `NODE_BASE_LIST` for each multi-processor tuple.
  // Forward processors receive (NodeBase* node, const ProcessingState& state),
  // whereas backward processors receive only (NodeBase* node).
  template <typename... Args>
  ProcessResult Process(NodeBase* node, const Args&... args) {
    ProcessResult res;
    if constexpr (kTrackInsertedNodes) {
      size_t prev_at = processor_.new_nodes_at().size();
      size_t prev_at_end = processor_.new_nodes_at_end().size();
      res = DispatchOne(node, args...);
      if (res != ProcessResult::kAbort) {
        MaybeForwardInsertedNodes(prev_at, prev_at_end, args...);
      }
    } else {
      res = DispatchOne(node, args...);
    }
    switch (res) {
      [[likely]] case ProcessResult::kContinue:
        return Base::Process(node, args...);
      case ProcessResult::kRevisit:
      case ProcessResult::kAbort:
      case ProcessResult::kRemove:
      case ProcessResult::kTruncateBlock:
        return res;
    }
    UNREACHABLE();
  }

  void PreProcessGraph(Graph* graph) {
    processor_.PreProcessGraph(graph);
    Base::PreProcessGraph(graph);
  }
  void PostProcessGraph(Graph* graph) {
    // Post process in reverse order because that kind of makes sense.
    Base::PostProcessGraph(graph);
    processor_.PostProcessGraph(graph);
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    BlockProcessResult post_action = Base::PostProcessBasicBlock(block);
    switch (post_action) {
      [[likely]] case BlockProcessResult::kContinue:
        return processor_.PostProcessBasicBlock(block);
      case BlockProcessResult::kRevisitLoop:
        // TODO(dmercadier): How to combine this with multiple processors
        // depends on the needs of the actual processors. Implement once needed.
        UNREACHABLE();
      case BlockProcessResult::kSkip:
        // The block has already been processed, there is nothing to skip.
        UNREACHABLE();
    }
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    BlockProcessResult res = processor_.PreProcessBasicBlock(block);
    if constexpr (kTrackInsertedNodes) {
      DCHECK(processor_.new_nodes_at().empty());
      DCHECK(processor_.new_nodes_at_end().empty());
    }
    switch (res) {
      [[likely]] case BlockProcessResult::kContinue:
        return Base::PreProcessBasicBlock(block);
      case BlockProcessResult::kSkip:
        return res;
      case BlockProcessResult::kRevisitLoop:
        UNREACHABLE();
    }
    UNREACHABLE();
  }

  // Forward splice plumbing to the head processor when it exposes the
  // take/clear interface. Only the first processor in the chain may record
  // a pending splice (the multi-processor short-circuits on its result).
  template <typename P = Processor>
  auto TakePendingSplice() const
      -> decltype(std::declval<const P&>().TakePendingSplice()) {
    return processor_.TakePendingSplice();
  }
  template <typename P = Processor>
  auto HasPendingSplice() const
      -> decltype(std::declval<const P&>().HasPendingSplice()) {
    return processor_.HasPendingSplice();
  }

  void PostPhiProcessing() {
    if constexpr (requires(Processor& p) { p.PostPhiProcessing(); }) {
      processor_.PostPhiProcessing();
    }
    Base::PostPhiProcessing();
  }

 protected:
  template <typename... Args>
  void ProcessInserted(NodeBase* node, const Args&... args) {
    static_assert(!detail::SupportsInsertedNodes<Processor>);
    if constexpr (detail::VisitsInsertedNodes<Processor>) {
      ProcessResult res = DispatchOne(node, args...);
      CHECK_EQ(res, ProcessResult::kContinue);
    }
    Base::ProcessInserted(node, args...);
  }

 private:
  static_assert(
      !(detail::SupportsInsertedNodes<Processor> &&
        (detail::SupportsInsertedNodes<Processors> || ...)),
      "GraphMultiProcessor supports at most one node-inserting processor");
  static_assert(
      !detail::NeedsLivenessInPostProcess<Processor> ||
          (detail::ComputesLiveness<Processors> || ...),
      "Processors with kNeedsLivenessInPostProcess must precede a processor "
      "with kComputesLiveness (PostProcessGraph runs in reverse order)");

  static constexpr bool kTrackInsertedNodes =
      sizeof...(Processors) > 0 && detail::SupportsInsertedNodes<Processor> &&
      (detail::VisitsInsertedNodes<Processors> || ...);

  template <typename... Args>
  V8_INLINE ProcessResult DispatchOne(NodeBase* node, const Args&... args) {
#ifdef DEBUG
    const Opcode initial_opcode = node->opcode();
#endif
    ProcessResult res = detail::DispatchNodeBase(processor_, node, args...);
    if constexpr (sizeof...(Processors) > 0) {
      // If there are subsequent processors in the chain, mutating the node in
      // place and returning kContinue would pass a stale node to them.
      DCHECK_IMPLIES(res == ProcessResult::kContinue,
                     node->opcode() == initial_opcode);
    }
    return res;
  }

  template <typename... Args>
  V8_INLINE void MaybeForwardInsertedNodes(size_t prev_at, size_t prev_at_end,
                                           const Args&... args) {
    auto& at = processor_.new_nodes_at();
    auto& at_end = processor_.new_nodes_at_end();
    DCHECK_GE(at.size(), prev_at);
    DCHECK_GE(at_end.size(), prev_at_end);
    if (V8_UNLIKELY(at.size() != prev_at || at_end.size() != prev_at_end)) {
      ForwardInsertedNodes(prev_at, prev_at_end, args...);
    }
  }

  template <typename Buffer, typename GetNode, typename... Args>
  void ForwardInsertedSlice(Buffer& buf, size_t begin, GetNode get_node,
                            const Args&... args) {
    size_t end = buf.size();
    for (size_t i = begin; i < end; ++i) {
      Base::ProcessInserted(get_node(buf[i]), args...);
      // Downstream processors must not emit into the producer's buffer.
      CHECK_EQ(buf.size(), end);
    }
  }

  template <typename... Args>
  void ForwardInsertedNodes(size_t prev_at, size_t prev_at_end,
                            const Args&... args) {
    auto& at = processor_.new_nodes_at();
    auto& at_end = processor_.new_nodes_at_end();
    // A single visit emits into either At(index) or End(), preserving order.
    CHECK(at.size() == prev_at || at_end.size() == prev_at_end);
    if (at.size() != prev_at) {
      ForwardInsertedSlice(
          at, prev_at, [](const auto& entry) { return entry.second; }, args...);
      CHECK_EQ(at_end.size(), prev_at_end);
    } else {
      ForwardInsertedSlice(
          at_end, prev_at_end, [](Node* n) { return n; }, args...);
      CHECK_EQ(at.size(), prev_at);
    }
  }

  Processor processor_;
};

template <typename... Processors>
using GraphMultiProcessor = GraphProcessor<NodeMultiProcessor<Processors...>>;

template <typename... Processors>
using GraphBackwardMultiProcessor =
    GraphBackwardProcessor<NodeMultiProcessor<Processors...>>;

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_GRAPH_PROCESSOR_H_
