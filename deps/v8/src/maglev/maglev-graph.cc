// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-graph.h"

#include <vector>

#include "absl/container/flat_hash_set.h"
#include "src/compiler/js-heap-broker-inl.h"
#include "src/heap/local-factory-inl.h"
#include "src/maglev/maglev-deopt-frame-visitor.h"
#include "src/maglev/maglev-graph-printer.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/objects/function-kind.h"
#include "src/objects/objects-inl.h"

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
#include "src/base/hashing.h"
#endif
#if defined(V8_REDLINE)
#include "experimental/redline/d8/cov.h"  // nogncheck
#elif defined(V8_FUZZILLI)
#include "src/fuzzilli/cov.h"
#endif

namespace v8::internal::maglev {

// TODO(crbug.com/542023485): Remove in the follow-up CL once
// ValueNode::use_count_ is replaced by reachability (AnyUseMarkingProcessor
// will unwrap deopt frames in place).
void Graph::UnwrapDeoptFrames() {
  absl::flat_hash_set<const DeoptFrame*> visited_frames;
  DeoptFrame* last_eager_top_frame = nullptr;
  auto noop = [](ValueNode*) {};
  for (BasicBlock* block : blocks_) {
    if (block->is_dead()) continue;
    block->ForEachNodeAndControl([&](NodeBase* node) {
      if (node->properties().has_eager_deopt_info()) {
        EagerDeoptInfo* info = node->eager_deopt_info();
        if (&info->top_frame() != last_eager_top_frame) {
          last_eager_top_frame = &info->top_frame();
          DeoptInfoVisitor<EagerDeoptInfo>::VisitDeduplicated(
              info, visited_frames, noop);
        }
      }
      if (node->properties().can_lazy_deopt()) {
        DeoptInfoVisitor<LazyDeoptInfo>::VisitDeduplicated(
            node->lazy_deopt_info(), visited_frames, noop);
      }
    });
  }
}

HeapConstant* Graph::GetHeapNumberConstant(double constant) {
  uint64_t bits = Float64(constant).get_bits();
  auto it = heap_number_constants_.find(bits);
  if (it == heap_number_constants_.end()) {
    Handle<HeapNumber> number =
        broker()
            ->local_isolate()
            ->factory()
            ->NewHeapNumberFromBits<AllocationType::kOld>(bits);
    compiler::HeapNumberRef number_ref =
        MakeRef(broker(), broker()->CanonicalPersistentHandle(number));
    HeapConstant* node = CreateNewConstantNode<HeapConstant>(
        0, number_ref, NodeType::kHeapNumber);
    heap_number_constants_.emplace(bits, node);
    return node;
  }
  return it->second;
}

template <typename Function>
void Graph::IterateGraphAndSweepDeadBlocks(Function&& is_dead) {
  auto current = blocks_.begin();
  auto last_non_dead = current;
  while (current != blocks_.end()) {
    if (is_dead(*current)) {
      (*current)->mark_dead();
    } else {
      if (current != last_non_dead) {
        // Move current to last non dead position.
        *last_non_dead = *current;
      }
      ++last_non_dead;
    }
    ++current;
  }
  if (current != last_non_dead) {
    blocks_.resize(blocks_.size() - (current - last_non_dead));
  }
}

bool Graph::ContextMayAlias(ValueNode* context,
                            compiler::OptionalScopeInfoRef scope_info) {
  // TODO(verwaest): Do something better.
  return true;
}

void Graph::RemoveUnreachableBlocks() {
  DCHECK(may_have_unreachable_blocks());

  std::vector<bool> reachable_blocks(max_block_id(), false);
  std::vector<BasicBlock*> worklist;

  DCHECK(!blocks().empty());
  BasicBlock* initial_bb = blocks().front();
  worklist.push_back(initial_bb);
  reachable_blocks[initial_bb->id()] = true;
  DCHECK(!initial_bb->is_loop());

  while (!worklist.empty()) {
    BasicBlock* current = worklist.back();
    worklist.pop_back();
    if (current->is_dead()) continue;

    current->ForEachNodeAndControl([&](NodeBase* node) {
      BasicBlock* catch_block = node->GetLiveCatchBlock();
      if (catch_block == nullptr) return;
      if (catch_block->is_dead()) return;
      if (!reachable_blocks[catch_block->id()]) {
        reachable_blocks[catch_block->id()] = true;
        worklist.push_back(catch_block);
      }
    });
    current->ForEachSuccessor([&](BasicBlock* succ) {
      if (!reachable_blocks[succ->id()]) {
        reachable_blocks[succ->id()] = true;
        worklist.push_back(succ);
      }
    });
  }

  // Sweep dead blocks and remove unreachable predecessors.
  IterateGraphAndSweepDeadBlocks([&](BasicBlock* bb) {
    if (!reachable_blocks[bb->id()]) return true;
    DCHECK(!bb->is_dead());
    // If block doesn't have a merge state, it has only one predecessor, so
    // it must be the reachable one.
    if (!bb->has_state()) return false;
    if (bb->is_loop() && !reachable_blocks[bb->backedge_predecessor()->id()]) {
      // If the backedge predecessor is not reachable, we can turn the loop
      // into a regular block.
      bb->state()->TurnLoopIntoRegularBlock();
    }
    for (int i = bb->predecessor_count() - 1; i >= 0; i--) {
      if (!reachable_blocks[bb->predecessor_at(i)->id()]) {
        bb->state()->RemovePredecessorAt(i);
      }
    }
    return false;
  });

  set_may_have_unreachable_blocks(false);
}

Jump* Graph::FoldBranch(BasicBlock* block, bool if_true) {
  CHECK(block->control_node()->Is<BranchControlNode>());
  BranchControlNode* branch_node =
      block->control_node()->Cast<BranchControlNode>();
  BasicBlock* target =
      if_true ? branch_node->if_true() : branch_node->if_false();
  BasicBlock* unreachable_block =
      if_true ? branch_node->if_false() : branch_node->if_true();
  DCHECK_NE(target, unreachable_block);

  // Remove predecessor from unreachable block.
  if (!unreachable_block->has_state()) {
    unreachable_block->set_predecessor(nullptr);
  } else {
    // Split-edge form guarantees that {unreachable_block} has a single
    // predecessor, which is {block}.
    DCHECK_EQ(unreachable_block->predecessor_count(), 1);
    DCHECK_EQ(unreachable_block->predecessor_at(0), block);
    unreachable_block->state()->RemovePredecessorAt(0);
  }

  // Update control node.
  branch_node->ClearInputs();
  Jump* new_control_node = branch_node->OverwriteWith<Jump>();
  new_control_node->set_target(target);

  // Cache predecessor id from the target in the unconditional jump.
  constexpr int kPredecessorId = 0;
#ifdef DEBUG
  if (target->has_state()) {
    // Split-edge form guarantees that {target} has a single predecessor, which
    // is {block}.
    DCHECK_EQ(target->predecessor_count(), 1);
    DCHECK_EQ(target->predecessor_at(kPredecessorId), block);
  }
#endif
  new_control_node->set_predecessor_id(kPredecessorId);
  set_may_have_unreachable_blocks(true);
  return new_control_node;
}

ValueNode* Graph::GetConstant(compiler::ObjectRef ref) {
  if (ref.IsSmi()) {
    return GetSmiConstant(ref.AsSmi());
  }
  compiler::HeapObjectRef constant = ref.AsHeapObject();

  auto root_index = broker()->FindRootIndex(constant);
  if (root_index.has_value()) {
    return GetRootConstant(*root_index);
  }

  if (constant.IsString()) {
    constant = constant.AsString().UnpackIfThin(broker());
    root_index = broker()->FindRootIndex(constant);
    if (root_index.has_value()) {
      return GetRootConstant(*root_index);
    }
  }

  return GetOrAddNewConstantNode(heap_constants_, constant, broker());
}

#ifdef DEBUG
bool Graph::MayNeedContextPhis() const {
  if (is_osr()) return true;
  if (IsResumableFunction(compilation_info_->toplevel_compilation_unit()
                              ->shared_function_info()
                              .kind())) {
    return true;
  }
  for (const auto& fun : inlined_functions_) {
    if (IsResumableFunction(fun.shared_info->kind())) return true;
  }
  return false;
}
#endif  // DEBUG

ValueNode* Graph::GetTrustedConstant(compiler::HeapObjectRef ref,
                                     TrustedPointerTag tag) {
#ifdef V8_ENABLE_SANDBOX
  auto it = trusted_constants_.find(ref);
  if (it == trusted_constants_.end()) {
    TrustedConstant* node = CreateNewConstantNode<TrustedConstant>(0, ref, tag);
    trusted_constants_.emplace(ref, node);
    return node;
  }
  SBXCHECK_EQ(it->second->tag(), tag);
  return it->second;
#else
  return GetConstant(ref);
#endif
}

#if defined(V8_FUZZILLI) || defined(V8_REDLINE)
namespace {
void CollectOptimizedCodeCoverageFromNode(
    NodeBase* node, size_t steps_to_go, size_t hash_so_far,
    std::set<uint32_t>& accumulated_hashes) {
  v8::base::Hasher hasher(hash_so_far);
  hasher.Add(node->opcode());

  bool has_recursed = false;
  if (steps_to_go > 0) {
    int input_count = node->input_count();
    for (int i = 0; i < input_count; ++i) {
      has_recursed = true;
      ValueNode* input = node->input_node(i);
      CollectOptimizedCodeCoverageFromNode(input, steps_to_go - 1,
                                           hasher.hash(), accumulated_hashes);
    }
  }
  if (!has_recursed) {
    accumulated_hashes.insert(static_cast<uint32_t>(hasher.hash()));
  }
}
}  // namespace

void Graph::ExtractOptimizedCodeCoverage() {
  // We extract information from each node and its input up to this depth:
  constexpr size_t kMaxPathLength = 2;
  std::set<uint32_t> hashes;
  size_t initial_hash =
      v8::base::Hasher::Combine(compilation_info_->is_turbolev());

  for (BasicBlock* block : *this) {
    if (block->is_dead()) continue;
    block->ForEachNodeAndControl([&](NodeBase* node) {
      CollectOptimizedCodeCoverageFromNode(node, kMaxPathLength, initial_hash,
                                           hashes);
    });
  }

  cov_add_optimized_code_coverage_edges(hashes);
}
#endif

}  // namespace v8::internal::maglev
