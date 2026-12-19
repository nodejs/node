// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_RANGE_ANALYSIS_H_
#define V8_MAGLEV_MAGLEV_RANGE_ANALYSIS_H_

#include <algorithm>
#include <optional>
#include <utility>

#include "src/base/logging.h"
#include "src/common/operation.h"
#include "src/maglev/hamt.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-graph-printer.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-interpreter-frame-state.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-node-type.h"
#include "src/zone/zone-containers.h"

#define TRACE_RANGE(...)                                      \
  do {                                                        \
    if (V8_UNLIKELY(v8_flags.trace_maglev_range_analysis)) {  \
      StdoutStream{} << "[ranges] " __VA_ARGS__ << std::endl; \
    }                                                         \
  } while (false)

namespace v8::internal::maglev {

// Stores flow insensitive ranges in global_ and per block narrowings by
// branches and deopting checks in blocks_, which is reset on every fixpoint
// pass.
class NodeRanges {
 public:
  using RangeMap = HAMT<ValueNode*, Range>;

  explicit NodeRanges(Graph* graph)
      : graph_(graph),
        global_(graph->zone()),
        blocks_(graph->zone()->NewVector<BlockState>(graph->max_block_id())) {}

  Range Get(BasicBlock* block, ValueNode* node) const {
    node = node->UnwrapAliases();
    if (!IsBlockTracked(block)) return node->GetStaticRange();
    DCHECK(IsInitialized(block));
    return Lookup(blocks_[block->id()].overrides, node);
  }

  // Returns the range of `node` at the current position in `block` while the
  // block is being processed, and at its exit afterwards.
  Range GetExit(BasicBlock* block, ValueNode* node) const {
    node = node->UnwrapAliases();
    if (!IsBlockTracked(block)) return node->GetStaticRange();
    DCHECK(IsProcessed(block));
    return Lookup(blocks_[block->id()].exit_overrides, node);
  }

  RangeMap overrides(BasicBlock* block) const {
    if (!IsBlockTracked(block)) return RangeMap();
    return blocks_[block->id()].overrides;
  }

  void InitializeRangeIfMissing(BasicBlock* block, ValueNode* node,
                                Range range) {
    DCHECK(!node->IsAlias());
    DCHECK(IsInitialized(block));
    if (global_.try_emplace(node, range).second) {
      DCHECK(is_first_pass_);
      TRACE_RANGE("Initializing in Block b" << block->id() << ": "
                                            << PrintNodeBrief(node) << ": "
                                            << range);
    }
  }

  void UnionUpdate(BasicBlock* block, ValueNode* node, Range range) {
    DCHECK(!node->IsAlias());
    DCHECK(IsInitialized(block));
    DCHECK(!IsConstantNode(node->opcode()));
    DCHECK_NULL(blocks_[block->id()].overrides.find(node));

    auto [it, inserted] = global_.try_emplace(node, range);
    if (inserted) {
      // Every pass visits the same values, so only the first pass inserts.
      DCHECK(is_first_pass_);
      TRACE_RANGE("Adding to Block b" << block->id() << ": "
                                      << PrintNodeBrief(node) << ": " << range);
      return;
    }

    const auto new_range = Range::Union(it->second, range);
    if (new_range == it->second) return;

    TRACE_RANGE("Union update in Block b"
                << block->id() << ": " << PrintNodeBrief(node)
                << ", from: " << it->second << " to: " << new_range);

    it->second = new_range;
  }

  inline void ProcessGraph();

  void PrintRangesForBlock(int id) const {
    const BlockState& state = blocks_[id];
    std::cout << "Block b" << id << ":";
    if (state.status == BlockState::Status::kUninitialized) {
      std::cout << " ranges not initialized.\n";
    }
    std::cout << "\n";
    for (auto [node, range] : state.overrides) {
      std::cout << "  " << PrintNodeBrief(node) << ": " << range
                << " (narrowed)" << std::endl;
    }
    for (auto [node, range] : state.exit_overrides) {
      const Range* entry = state.overrides.find(node);
      if (entry && *entry == range) continue;
      std::cout << "  " << PrintNodeBrief(node) << ": " << range
                << " (narrowed at exit)" << std::endl;
    }
  }

  void Print() const {
    std::cout << "Node ranges (flow insensitive):\n";
    for (auto [node, range] : global_) {
      std::cout << "  " << PrintNodeBrief(node) << ": " << range << std::endl;
    }
    std::cout << "Narrowings per block:\n";
    for (BasicBlock* block : graph_->blocks()) {
      PrintRangesForBlock(block->id());
    }
  }

  bool IsInitialized(BasicBlock* block) const {
    return blocks_[block->id()].status != BlockState::Status::kUninitialized;
  }

  bool IsProcessed(BasicBlock* block) const {
    return blocks_[block->id()].status == BlockState::Status::kProcessed;
  }

  void MarkBlockProcessed(BasicBlock* block) {
    BlockState& state = blocks_[block->id()];
    state.exit_overrides = state.overrides;
    state.status = BlockState::Status::kProcessed;
  }

  void Join(BasicBlock* block, BasicBlock* pred) {
    DCHECK(IsProcessed(pred));

    const BlockState& pred_state = blocks_[pred->id()];
    const RangeMap& pred_map = pred_state.exit_overrides;

    BlockState& state = blocks_[block->id()];
    switch (state.status) {
      case BlockState::Status::kUninitialized:
        state.overrides = pred_map;
        state.less_than = pred_state.less_than;
        state.status = BlockState::Status::kInitialized;
        if (V8_UNLIKELY(v8_flags.trace_maglev_range_analysis)) {
          TRACE_RANGE("Initializing Block b" << block->id() << " from Block b"
                                             << pred->id());
          PrintRangesForBlock(block->id());
        }
        return;

      case BlockState::Status::kInitialized:
        // A key missing on either side reads the wider global range, so the
        // intersection drops it.
        state.overrides = state.overrides.intersect(
            zone(), pred_map,
            [](Range r1, Range r2) { return Range::Union(r1, r2); });
        // A constraint holds at the merge only if it holds on every incoming
        // edge.
        state.less_than = state.less_than.intersect(
            zone(), pred_state.less_than, [](Empty a, Empty) { return a; });
        break;

      case BlockState::Status::kProcessed:
        // Per-block state is propagated in forward block order and every Join
        // target, including exception handlers, comes after all its
        // predecessors, so a processed block never receives a Join.
        UNREACHABLE();
    }

    if (V8_UNLIKELY(v8_flags.trace_maglev_range_analysis)) {
      TRACE_RANGE("Merging Block b" << pred->id() << " into Block b"
                                    << block->id());
      PrintRangesForBlock(block->id());
    }
  }

  // Narrows `node` for the whole of `block`, which must not be processed yet.
  void NarrowUpdate(BasicBlock* block, ValueNode* node, Range narrowed_range) {
    DCHECK(IsInitialized(block));
    DCHECK(!IsProcessed(block));
    Narrow(block, &blocks_[block->id()].overrides, node, narrowed_range);
  }

  // Narrows `node` from the current position in `block` onwards.
  void NarrowExitUpdate(BasicBlock* block, ValueNode* node,
                        Range narrowed_range) {
    DCHECK(IsProcessed(block));
    Narrow(block, &blocks_[block->id()].exit_overrides, node, narrowed_range);
  }

  // Records strict signed `lhs < rhs` for Int32 operands over the whole of
  // `block` (from entry). Must be called only on an initialized, unprocessed
  // block (after Join on a single-predecessor edge, since there is no
  // exit-only counterpart and adding after a merge would bypass intersection).
  void AddLessThanConstraint(BasicBlock* block, ValueNode* lhs,
                             ValueNode* rhs) {
    DCHECK(IsInitialized(block));
    DCHECK(!IsProcessed(block));
    DCHECK(lhs->UnwrapAliases()->is_int32());
    DCHECK(rhs->UnwrapAliases()->is_int32());
    // Unwrap aliases and conversions so constraints survive conversions folded
    // to Identity in PostOptimizerPhase (e.g. CheckedSmiSizedInt32 on loop
    // phis) and match across separate untaggings of the same value. Sound for
    // Int32 operands: although CheckedObjectToIndex coerces array-index
    // strings, every non-deopting chain from the same root to Int32 yields the
    // same int32_t.
    lhs = lhs->Unwrap();
    rhs = rhs->Unwrap();
    // Skip self-comparisons and constant bounds: overrides already tracks one
    // interval per node, whereas storing (const, x) pairs would grow the HAMT
    // linearly across sequential constant guards and cause quadratic joins.
    if (lhs == rhs || IsConstantNode(lhs->opcode()) ||
        IsConstantNode(rhs->opcode())) {
      return;
    }
    BlockState& state = blocks_[block->id()];
    state.less_than = state.less_than.insert(zone(), {lhs, rhs}, Empty{});
  }

  // Returns true if strict signed `lhs < rhs` is known to hold for Int32
  // operands throughout `block`.
  bool IsLessThanConstraint(BasicBlock* block, ValueNode* lhs,
                            ValueNode* rhs) const {
    if (!IsBlockTracked(block)) return false;
    DCHECK(IsInitialized(block));
    DCHECK(lhs->UnwrapAliases()->is_int32());
    DCHECK(rhs->UnwrapAliases()->is_int32());
    const LessThanSet& less_than = blocks_[block->id()].less_than;
    if (less_than.empty()) return false;
    return less_than.find({lhs->Unwrap(), rhs->Unwrap()}) != nullptr;
  }

 private:
  struct Empty {
    bool operator==(const Empty&) const = default;
  };
  using LessThanSet = HAMT<std::pair<ValueNode*, ValueNode*>, Empty>;

  Graph* graph_;

  struct BlockState {
    // A block is kInitialized once it inherits per-block state from a
    // predecessor and kProcessed once it has been visited in the current pass.
    enum class Status : uint8_t { kUninitialized, kInitialized, kProcessed };

    // Strict signed `lhs < rhs` constraints between Int32 SSA values holding at
    // block entry (and throughout the block). Keys are normalized on insertion
    // only (via Unwrap(), whereas `global_` and `overrides` use
    // UnwrapAliases()), so non-conversion nodes demoted to aliases later only
    // lose precision.
    LessThanSet less_than;
    RangeMap overrides;
    RangeMap exit_overrides;
    Status status = Status::kUninitialized;

    void Reset() {
      less_than = LessThanSet();
      overrides = RangeMap();
      exit_overrides = RangeMap();
      status = Status::kUninitialized;
    }
  };

  // Holds one flow insensitive range per value and persists across passes.
  // Keys are normalized on insertion only; nodes demoted to aliases later are
  // resolved to their input on Get(), so stale entries only lose precision.
  ZoneAbslFlatHashMap<ValueNode*, Range> global_;

  // Holds per block state indexed by block id, including branch narrowings in
  // overrides and strict less-than constraints in less_than.
  base::Vector<BlockState> blocks_;

#ifdef DEBUG
  bool is_first_pass_ = true;
#endif

  // The graph optimizer that consumes these ranges can splice in new basic
  // blocks (e.g. when expanding a node into a subgraph). Since range analysis
  // does not run again over those blocks, they fall outside the analyzed id
  // range and have no recorded ranges. Such untracked blocks are handled
  // conservatively by returning the widest possible (static) range for their
  // nodes.
  bool IsBlockTracked(BasicBlock* block) const {
    return block->id() < static_cast<BasicBlock::Id>(blocks_.size());
  }

  Range Lookup(const RangeMap& overrides, ValueNode* node) const {
    if (IsConstantNode(node->opcode())) return node->GetStaticRange();
    if (const Range* narrowed = overrides.find(node)) return *narrowed;
    const auto it = global_.find(node);
    if (it == global_.end()) return node->GetStaticRange();
    return it->second;
  }

  void Narrow(BasicBlock* block, RangeMap* overrides, ValueNode* node,
              Range narrowed_range) {
    node = node->UnwrapAliases();
    if (IsConstantNode(node->opcode())) {
      // Don't narrow update constants.
      return;
    }
    Range current = Lookup(*overrides, node);
    narrowed_range = Range::Intersect(current, narrowed_range);
    if (narrowed_range.is_empty()) {
      // An empty narrowing means the guarded edge is unreachable or the check
      // always deopts; keep the wider range.
      TRACE_RANGE("Failed narrowing update in Block b"
                  << block->id() << ": " << PrintNodeBrief(node)
                  << ", to: " << narrowed_range);
      return;
    }

    if (narrowed_range != current) {
      TRACE_RANGE("Narrow update in Block b" << block->id() << ": "
                                             << PrintNodeBrief(node) << ": "
                                             << narrowed_range);
      *overrides = overrides->insert(zone(), node, narrowed_range);
    }

    // Also narrow the underlying Int32 of CheckedSmiSizedInt32 so bounds stay
    // visible after PostOptimizerPhase folds the check to Identity (e.g.
    // constant-bound loops, since less_than skips constant operands).
    if (node->Is<CheckedSmiSizedInt32>()) {
      Narrow(block, overrides, node->input_node(0), narrowed_range);
    }
  }

  Zone* zone() const { return graph_->zone(); }
};

class RangeProcessor {
 public:
  explicit RangeProcessor(NodeRanges& node_ranges) : ranges_(node_ranges) {}

  void PreProcessGraph(Graph* graph) { is_done_ = true; }
  void PostProcessGraph(Graph* graph) {}

  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    current_block_ = block;
    last_joined_exception_handler_ = nullptr;
    ranges_.MarkBlockProcessed(block);
    if (block->has_phi()) {
      ProcessPhis(block);
      if (block->is_loop()) {
        // Resumable loop headers might not have a live forward predecessor:
        // that part of the code might be dead even though the loop is still
        // reachable via a resume point. Make sure we initialize phis in such
        // case. If the loop has a live predecessor, ProcessPhis is called
        // above, and this code is a no-op.
        InitializeLoopPhisIfMissing(block);
      }
    }
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    if (JumpLoop* control = block->control_node()->TryCast<JumpLoop>()) {
      if (!ProcessLoopPhisBackedge(control->target(), block)) {
        // We didn't reach a fixpoint for this loop so run another pass.
        is_done_ = false;
      }
    } else if (UnconditionalControlNode* unconditional =
                   block->control_node()->TryCast<UnconditionalControlNode>()) {
      BasicBlock* succ = unconditional->target();
      // Resume edges into a resumable loop bypass its forward predecessor.
      if (!(succ->is_loop() && succ->state()->is_resumable_loop())) {
        ranges_.Join(succ, block);
      }
    } else {
      block->ForEachSuccessor([&](BasicBlock* succ) {
        DCHECK(!(succ->is_loop() && succ->state()->is_resumable_loop()));
        ranges_.Join(succ, block);
        // Because of split-edge, {succ} cannot have phis.
        DCHECK_IMPLIES(succ->has_state(), !succ->has_phi());
        ProcessNodeBase(block->control_node(), succ);
      });
    }
    return BlockProcessResult::kContinue;
  }

  void PostPhiProcessing() {}

  ProcessResult Process(UnsafeSmiUntag* node, const ProcessingState&) {
    UnionUpdate(node, Range::Intersect(Get(node->input_node(0)), Range::Smi()));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckedSmiUntag* node, const ProcessingState&) {
    UnionUpdate(node, Range::Intersect(Get(node->input_node(0)), Range::Smi()));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckedSmiSizedInt32* node, const ProcessingState&) {
    UnionUpdate(node, Range::Intersect(Get(node->input_node(0)), Range::Smi()));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckInt32Condition* node, const ProcessingState&) {
    NarrowForCondition(
        node->condition(), node->input_node(0), node->input_node(1),
        [this](ValueNode* n, Range range) { NarrowAfterCheck(n, range); });
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckTypedArrayBounds* node, const ProcessingState&) {
    ValueNode* index = node->IndexInput().node();
    ValueNode* length = node->LengthInput().node();
    // The length is never negative, so the index is not negative either.
    Range index_range = Range::Intersect(Get(index), Range(0, INT32_MAX));
    NarrowForLess(
        index, index_range, length, Get(length), false,
        [this](ValueNode* n, Range range) { NarrowAfterCheck(n, range); });
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckInt32IsSmi* node, const ProcessingState&) {
    NarrowAfterSmiCheck(node->input_node(0));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckUint32IsSmi* node, const ProcessingState&) {
    ValueNode* input = node->input_node(0);
    NarrowAfterCheck(input,
                     Range::Intersect(Get(input), Range::NonNegativeSmi()));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckIntPtrIsSmi* node, const ProcessingState&) {
    NarrowAfterSmiCheck(node->input_node(0));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(CheckValueEqualsInt32* node, const ProcessingState&) {
    ValueNode* input = node->input_node(0);
    NarrowAfterCheck(input, Range::Intersect(Get(input), Range(node->value())));
    return ProcessResult::kContinue;
  }
  // Out-of-range values wrap modulo 2^32 instead of deopting, so only keep
  // the input range when it already fits in Int32.
  ProcessResult Process(TruncateCheckedNumberOrOddballToInt32* node,
                        const ProcessingState&) {
    UnionUpdateTruncatingInt32(node, Get(node->input_node(0)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(TruncateUnsafeNumberOrOddballToInt32* node,
                        const ProcessingState&) {
    UnionUpdateTruncatingInt32(node, Get(node->input_node(0)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(TruncateFloat64ToInt32* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(node, Get(node->input_node(0)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(TruncateHoleyFloat64ToInt32* node,
                        const ProcessingState&) {
    UnionUpdateTruncatingInt32(node, Get(node->input_node(0)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Increment* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(node,
                               Range::Add(Get(node->input_node(0)), Range(1)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32IncrementWithOverflow* node,
                        const ProcessingState&) {
    UnionUpdateInt32(node, Range::Add(Get(node->input_node(0)), Range(1)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Add* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(
        node, Range::Add(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32AddWithOverflow* node, const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Add(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Decrement* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(node,
                               Range::Sub(Get(node->input_node(0)), Range(1)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32DecrementWithOverflow* node,
                        const ProcessingState&) {
    UnionUpdateInt32(node, Range::Sub(Get(node->input_node(0)), Range(1)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Subtract* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(
        node, Range::Sub(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32SubtractWithOverflow* node,
                        const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Sub(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Min* node, const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Min(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Max* node, const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Max(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Float64Add* node, const ProcessingState&) {
    UnionUpdate(node,
                Range::Add(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Float64SpeculateSafeAdd* node, const ProcessingState&) {
    UnionUpdate(node,
                Range::Add(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Float64Subtract* node, const ProcessingState&) {
    UnionUpdate(node,
                Range::Sub(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Float64Multiply* node, const ProcessingState&) {
    UnionUpdate(node,
                Range::Mul(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Multiply* node, const ProcessingState&) {
    UnionUpdateTruncatingInt32(
        node, Range::Mul(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32MultiplyWithOverflow* node,
                        const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Mul(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32ModulusWithOverflow* node,
                        const ProcessingState&) {
    UnionUpdateInt32(
        node, Range::Mod(Get(node->input_node(0)), Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32Modulus* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::TruncatingMod(Get(node->input_node(0)),
                                                Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32BitwiseAnd* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::BitwiseAnd(Get(node->input_node(0)),
                                             Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32BitwiseOr* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::BitwiseOr(Get(node->input_node(0)),
                                            Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32BitwiseXor* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::BitwiseXor(Get(node->input_node(0)),
                                             Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32ShiftLeft* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::ShiftLeft(Get(node->input_node(0)),
                                            Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32ShiftRight* node, const ProcessingState&) {
    UnionUpdateInt32(node, Range::ShiftRight(Get(node->input_node(0)),
                                             Get(node->input_node(1))));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Int32ShiftRightLogical* node, const ProcessingState&) {
    Range r = Range::ShiftRightLogical(Get(node->input_node(0)),
                                       Get(node->input_node(1)));
    UnionUpdateUint32(node, Range::Intersect(r, node->range()));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(UnsafeUint32ToInt32* node, const ProcessingState&) {
    UnionUpdate(
        node, Range::Intersect(Get(node->input_node(0)), Range(0, INT32_MAX)));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(BitcastUint32ToInt32* node, const ProcessingState&) {
    Range r = Get(node->input_node(0));
    UnionUpdate(node, Range(0, INT32_MAX).contains(r) ? r : Range::Int32());
    return ProcessResult::kContinue;
  }
  ProcessResult Process(BuiltinStringPrototypeCharCodeOrCodePointAt* node,
                        const ProcessingState&) {
    UnionUpdateInt32(
        node,
        node->mode() == BuiltinStringPrototypeCharCodeOrCodePointAt::kCharCodeAt
            ? Range(0, String::kMaxUtf16CodeUnit)
            : Range(0, String::kMaxCodePoint));
    return ProcessResult::kContinue;
  }
  ProcessResult Process(LoadUnsignedIntTypedArrayElement* node,
                        const ProcessingState&) {
    UnionUpdateUint32(node, node->range());
    return ProcessResult::kContinue;
  }
  ProcessResult Process(LoadUnsignedIntConstantTypedArrayElement* node,
                        const ProcessingState&) {
    UnionUpdateUint32(node, node->range());
    return ProcessResult::kContinue;
  }
  ProcessResult Process(LoadTaggedField* node, const ProcessingState&) {
    if (node->type() == NodeType::kSmi) {
      UnionUpdate(node, node->is_array_length() == IsArrayLength::kYes
                            ? Range::NonNegativeSmi()
                            : Range::Smi());
    }
    return ProcessResult::kContinue;
  }
  ProcessResult Process(LoadFixedArrayElement* node, const ProcessingState&) {
    if (node->load_type() == LoadType::kSmi) {
      UnionUpdate(node, Range::Smi());
    }
    return ProcessResult::kContinue;
  }

  template <typename NodeT>
  ProcessResult Process(NodeT* node, const ProcessingState&) {
    if constexpr (NodeT::kProperties.can_throw()) {
      ExceptionHandlerInfo* info = node->exception_handler_info();
      if (info->HasExceptionHandler() && !info->ShouldLazyDeopt()) {
        BasicBlock* exception_handler =
            node->exception_handler_info()->catch_block();
        DCHECK(exception_handler->is_exception_handler_block());
        // Within a block, exit_overrides only narrows monotonically (and
        // per-block constraints are fixed at block entry), so re-joining into
        // the same catch block cannot widen overrides or drop constraints.
        if (exception_handler != last_joined_exception_handler_) {
          last_joined_exception_handler_ = exception_handler;
          ranges_.Join(exception_handler, current_block_);
        }
      }
    }
    return ProcessResult::kContinue;
  }

  void ProcessControlNodeFor(BranchIfInt32Compare* node, BasicBlock* succ) {
    DCHECK_EQ(succ->predecessor_count(), 1);
    DCHECK_NE(node->if_true(), node->if_false());
    ValueNode* lhs = node->input_node(0);
    ValueNode* rhs = node->input_node(1);
    const bool is_true = node->if_true() == succ;
    DCHECK_IMPLIES(!is_true, node->if_false() == succ);
    AssertCondition condition = BranchCondition(node->operation(), is_true);
    NarrowForCondition(condition, lhs, rhs,
                       [this, succ](ValueNode* n, Range range) {
                         ranges_.NarrowUpdate(succ, n, range);
                       });
    if (condition == AssertCondition::kLessThan) {
      ranges_.AddLessThanConstraint(succ, lhs, rhs);
    } else if (condition == AssertCondition::kGreaterThan) {
      ranges_.AddLessThanConstraint(succ, rhs, lhs);
    }
  }

  void ProcessControlNodeFor(ControlNode* node, BasicBlock* succ) {}

  void ProcessNodeBase(ControlNode* node, BasicBlock* succ) {
    switch (node->opcode()) {
#define CASE(OPCODE)                                   \
  case Opcode::k##OPCODE:                              \
    ProcessControlNodeFor(node->Cast<OPCODE>(), succ); \
    break;
      CONTROL_NODE_LIST(CASE)
#undef CASE
      default:
        UNREACHABLE();
    }
  }

  bool is_done() const { return is_done_; }

 private:
  NodeRanges& ranges_;
  BasicBlock* current_block_ = nullptr;
  BasicBlock* last_joined_exception_handler_ = nullptr;
  bool is_done_ = false;

  Range Get(ValueNode* node) {
    DCHECK_NOT_NULL(current_block_);
    return ranges_.GetExit(current_block_, node);
  }

  // Narrows `node` after a deopting check.
  void NarrowAfterCheck(ValueNode* node, Range range) {
    DCHECK_NOT_NULL(current_block_);
    ranges_.NarrowExitUpdate(current_block_, node, range);
  }

  void NarrowAfterSmiCheck(ValueNode* node) {
    NarrowAfterCheck(node, Range::Intersect(Get(node), Range::Smi()));
  }

  // Returns the condition that holds on the true or false edge of a branch on
  // `operation`.
  static AssertCondition BranchCondition(Operation operation, bool is_true) {
    switch (operation) {
      case Operation::kEqual:
      case Operation::kStrictEqual:
        return is_true ? AssertCondition::kEqual : AssertCondition::kNotEqual;
      case Operation::kLessThan:
        return is_true ? AssertCondition::kLessThan
                       : AssertCondition::kGreaterThanEqual;
      case Operation::kLessThanOrEqual:
        return is_true ? AssertCondition::kLessThanEqual
                       : AssertCondition::kGreaterThan;
      case Operation::kGreaterThan:
        return is_true ? AssertCondition::kGreaterThan
                       : AssertCondition::kLessThanEqual;
      case Operation::kGreaterThanOrEqual:
        return is_true ? AssertCondition::kGreaterThanEqual
                       : AssertCondition::kLessThan;
      default:
        UNREACHABLE();
    }
  }

  // Passes the ranges of `lhs` and `rhs` to `narrow`, given that `condition`
  // holds for them.
  template <typename Function>
  void NarrowForCondition(AssertCondition condition, ValueNode* lhs,
                          ValueNode* rhs, Function&& narrow) {
    Range lhs_range = Get(lhs);
    Range rhs_range = Get(rhs);
    switch (condition) {
      case AssertCondition::kEqual: {
        Range eq = Range::Intersect(lhs_range, rhs_range);
        narrow(lhs, eq);
        narrow(rhs, eq);
        break;
      }
      case AssertCondition::kNotEqual:
        break;
      case AssertCondition::kLessThan:
        NarrowForLess(lhs, lhs_range, rhs, rhs_range, false, narrow);
        break;
      case AssertCondition::kLessThanEqual:
        NarrowForLess(lhs, lhs_range, rhs, rhs_range, true, narrow);
        break;
      case AssertCondition::kGreaterThan:
        NarrowForLess(rhs, rhs_range, lhs, lhs_range, false, narrow);
        break;
      case AssertCondition::kGreaterThanEqual:
        NarrowForLess(rhs, rhs_range, lhs, lhs_range, true, narrow);
        break;
      case AssertCondition::kUnsignedLessThan:
        NarrowForUnsignedLess(lhs, lhs_range, rhs, rhs_range, false, narrow);
        break;
      case AssertCondition::kUnsignedLessThanEqual:
        NarrowForUnsignedLess(lhs, lhs_range, rhs, rhs_range, true, narrow);
        break;
      case AssertCondition::kUnsignedGreaterThan:
        NarrowForUnsignedLess(rhs, rhs_range, lhs, lhs_range, false, narrow);
        break;
      case AssertCondition::kUnsignedGreaterThanEqual:
        NarrowForUnsignedLess(rhs, rhs_range, lhs, lhs_range, true, narrow);
        break;
    }
  }

  // Narrows for `lhs < rhs`, or `lhs <= rhs` if `or_equal`.
  template <typename Function>
  void NarrowForLess(ValueNode* lhs, Range lhs_range, ValueNode* rhs,
                     Range rhs_range, bool or_equal, Function&& narrow) {
    if (or_equal) {
      narrow(lhs, Range::ConstrainLessThanOrEqual(lhs_range, rhs_range));
      narrow(rhs, Range::ConstrainGreaterThanOrEqual(rhs_range, lhs_range));
    } else {
      narrow(lhs, Range::ConstrainLessThan(lhs_range, rhs_range));
      narrow(rhs, Range::ConstrainGreaterThan(rhs_range, lhs_range));
    }
  }

  // Narrows for an unsigned `lhs < rhs`, or `lhs <= rhs` if `or_equal`.
  template <typename Function>
  void NarrowForUnsignedLess(ValueNode* lhs, Range lhs_range, ValueNode* rhs,
                             Range rhs_range, bool or_equal,
                             Function&& narrow) {
    // With rhs >= 0, the unsigned check is a signed check plus lhs >= 0.
    if (!rhs_range.IsInt32() || *rhs_range.min() < 0) return;
    lhs_range = Range::Intersect(lhs_range, Range(0, INT32_MAX));
    NarrowForLess(lhs, lhs_range, rhs, rhs_range, or_equal, narrow);
  }

  void UnionUpdate(ValueNode* node, Range range) {
    DCHECK_NOT_NULL(current_block_);
    ranges_.UnionUpdate(current_block_, node, range);
  }

  void UnionUpdateInt32(ValueNode* node, Range range) {
    // WARNING: This entails that the current range analysis cannot be used to
    // identify truncation, since we always intersect Int32 operations range.
    DCHECK_NOT_NULL(current_block_);
    ranges_.UnionUpdate(current_block_, node,
                        Range::Intersect(Range::Int32(), range));
  }

  void UnionUpdateTruncatingInt32(ValueNode* node, Range range) {
    // Nodes with Int32 value representation without overflow check will
    // truncate their values back to Int32. If they overflow, their ranges are
    // approximated to Range::Int32().
    DCHECK_NOT_NULL(current_block_);
    ranges_.UnionUpdate(current_block_, node,
                        range.IsInt32() ? range : Range::Int32());
  }

  void UnionUpdateUint32(ValueNode* node, Range range) {
    // WARNING: This entails that the current range analysis cannot be used to
    // identify truncation, since we always intersect Int32 operations range.
    DCHECK_NOT_NULL(current_block_);
    ranges_.UnionUpdate(current_block_, node,
                        Range::Intersect(Range::Uint32(), range));
  }

  void ProcessPhis(BasicBlock* block) {
    int pred_count = block->is_loop() ? block->predecessor_count() - 1
                                      : block->predecessor_count();
    for (Phi* phi : *block->phis()) {
      // Alias phis have no entry of their own; Get() resolves them to their
      // input.
      if (phi->IsAlias()) continue;
      // Union all inputs first, so the phi is inserted only once.
      std::optional<Range> phi_range;
      for (int i = 0; i < pred_count; ++i) {
        BasicBlock* pred = block->predecessor_at(i);
        if (!ranges_.IsInitialized(pred)) {
          // Live forward preds are processed before `block`.
          DCHECK(pred->is_dead());
          continue;
        }
        Range input_range = ranges_.GetExit(pred, phi->input_node(i));
        if (phi->is_int32()) {
          // Since phi representation selector promoted this phi to Int32,
          // take its range into consideration.
          input_range = Range::Intersect(Range::Int32(), input_range);
        }
        phi_range =
            phi_range ? Range::Union(*phi_range, input_range) : input_range;
      }
      if (phi_range) ranges_.UnionUpdate(block, phi, *phi_range);
    }
  }

  void InitializeLoopPhisIfMissing(BasicBlock* block) {
    if (!block->has_phi()) return;
    for (Phi* phi : *block->phis()) {
      ranges_.InitializeRangeIfMissing(
          block, phi, phi->is_int32() ? Range::Int32() : Range::All());
    }
  }

  // Returns true if the loop reach a fixpoint.
  bool ProcessLoopPhisBackedge(BasicBlock* block, BasicBlock* backedge_pred) {
    if (!block->has_phi()) return true;
    DCHECK_EQ(backedge_pred, block->backedge_predecessor());
    DCHECK(ranges_.IsProcessed(block));
    TRACE_RANGE(">>>> Processing backedges for Block b" << block->id());
    bool is_done = true;
    for (Phi* phi : *block->phis()) {
      Range range = ranges_.Get(block, phi);
      Range backedge = ranges_.GetExit(backedge_pred, phi->backedge());
      Range widened = Range::Widen(range, backedge);
      if (phi->is_int32()) {
        // Since phi representation selector promoted this phi to Int32,
        // take its range into consideration when widening.
        widened = Range::Intersect(Range::Int32(), widened);
      }
      TRACE_RANGE("Processing " << PrintNodeBrief(phi) << ":");
      TRACE_RANGE("    before = " << range);
      TRACE_RANGE("    new    = " << backedge);
      TRACE_RANGE("    widen  = " << widened);
      if (range != widened) {
        TRACE_RANGE("FIXPOINT NOT REACHED");
        is_done = false;
        ranges_.UnionUpdate(block, phi, widened);
      }
      TRACE_RANGE("<<<< End of processing backedges for Block b"
                  << block->id());
    }
    return is_done;
  }
};

inline void NodeRanges::ProcessGraph() {
  // TODO(victorgomes): The first pass could be shared with another
  // optimization.
  GraphProcessor<RangeProcessor> processor(*this);
  processor.ProcessGraph(graph_);
  while (!processor.node_processor().is_done()) {
#ifdef DEBUG
    is_first_pass_ = false;
#endif

    // Discard per block state from the previous pass so narrowings and
    // constraints are recomputed from the widened global ranges.
    std::ranges::for_each(blocks_, &BlockState::Reset);
    processor.ProcessGraph(graph_);
  }
}

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_RANGE_ANALYSIS_H_
