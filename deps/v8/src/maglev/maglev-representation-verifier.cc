// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-representation-verifier.h"

#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-reducer-inl.h"
#include "src/maglev/maglev-reducer.h"

namespace v8::internal::maglev {

static_assert(detail::HasOnlyNodeBaseProcess<MaglevRepresentationVerifier>);

MaglevRepresentationVerifier::MaglevRepresentationVerifier(Graph* graph)
    : reducer_(this, graph) {}

BlockProcessResult MaglevRepresentationVerifier::PreProcessBasicBlock(
    BasicBlock* block) {
  reducer_.set_current_block(block);
  return BlockProcessResult::kContinue;
}

BlockProcessResult MaglevRepresentationVerifier::PostProcessBasicBlock(
    BasicBlock* block) {
  reducer_.FlushNodesToBlock();
  return BlockProcessResult::kContinue;
}

ProcessResult MaglevRepresentationVerifier::Process(
    NodeBase* node_base, const ProcessingState& state) {
  ValueNode* node = node_base->TryCast<ValueNode>();
  if (node == nullptr ||
      (!node->is_tagged_signed() && !node->is_tagged_pointer())) {
    return ProcessResult::kContinue;
  }

  // Identity has ValueRepresentation::kNone and is already skipped above.
  DCHECK(!node->Is<Identity>());

  // TODO(496266449): Skip `node->IsAlias()` (single-input non-loop Phis) once
  // ValueRepresentationIs is strict and forces Phis to share their input's
  // representation.

  // Constant pools are visited outside any BasicBlock (state.block() ==
  // nullptr).
  if (IsConstantNode(node->opcode())) {
    return ProcessResult::kContinue;
  }

  if (!node->is_used()) {
    return ProcessResult::kContinue;
  }

  // DeadValue only appears in unreachable code and has no runtime value.
  if (node->Is<DeadValue>()) {
    return ProcessResult::kContinue;
  }

  if (node->Is<Phi>()) {
    reducer_.SetNewNodePosition(BasicBlockPosition::Start());
  } else if (state.block() == reducer_.graph()->blocks()[0]) {
    // Keep assertions in the entry block after its InitialValue, RegisterInput,
    // and FunctionEntryStackCheck prologue nodes (Maglev's
    // FunctionEntryStackCheck requires at most NewTarget live in a register,
    // and Turboshaft requires Parameter/OsrValue ops in block 0).
    reducer_.SetNewNodePosition(BasicBlockPosition::End());
  } else {
    int insert_index = state.node_index() + 1;
    const ZoneVector<Node*>& nodes = state.block()->nodes();
    // Keep GetSecondReturnedValue immediately adjacent to its 2-return call.
    if (insert_index < static_cast<int>(nodes.size()) &&
        nodes[insert_index] != nullptr &&
        nodes[insert_index]->Is<GetSecondReturnedValue>()) {
      insert_index++;
    }
    reducer_.SetNewNodePosition(BasicBlockPosition::At(insert_index));
  }

  if (node->is_tagged_signed()) {
    reducer_.AddNewNodeNoInputConversion<AssertTaggedSigned>({node});
  } else {
    DCHECK(node->is_tagged_pointer());
    reducer_.AddNewNodeNoInputConversion<AssertTaggedPointer>({node});
  }

  return ProcessResult::kContinue;
}

}  // namespace v8::internal::maglev
