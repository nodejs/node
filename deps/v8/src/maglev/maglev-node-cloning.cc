// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-node-cloning.h"

#include "src/maglev/maglev-deopt-frame-visitor.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-ir-inl.h"

namespace v8::internal::maglev {

namespace {

void ForceEscapeIfAllocation(ValueNode* value) {
  if (value == nullptr) return;
  if (Allocation* alloc = value->UnwrapAliases()->TryCast<Allocation>()) {
    alloc->ForceEscaping();
  }
}

// Cloning can substitute a pre-loop Allocation (via a loop header phi's
// forward input) directly into a materialized-only deopt slot (lazy closure or
// receiver, or builtin-continuation receiver) where graph building previously
// saw a Phi and did not mark the allocation forced_escaping(). Force-escape
// any such Allocation so VerifyLazyDeoptFrameMaterialization holds even if the
// header phi is dead after the loop.
void ForceEscapeClonedDeoptMaterializedValues(const DeoptFrame* top_frame,
                                              bool is_lazy) {
  for (const DeoptFrame* frame = top_frame; frame != nullptr;
       frame = frame->parent()) {
    switch (frame->type()) {
      case DeoptFrame::FrameType::kInterpretedFrame:
        if (is_lazy) {
          const auto& f = frame->as_interpreted();
          ForceEscapeIfAllocation(f.closure());
          ForceEscapeIfAllocation(f.frame_state()->GetValueOf(
              interpreter::Register::receiver(), f.unit()));
        }
        break;
      case DeoptFrame::FrameType::kBuiltinContinuationFrame: {
        const auto& f = frame->as_builtin_continuation();
        if (!f.parameters().empty()) {
          ForceEscapeIfAllocation(f.parameters().front());
        }
        break;
      }
      case DeoptFrame::FrameType::kInlinedArgumentsFrame:
      case DeoptFrame::FrameType::kConstructInvokeStubFrame:
        break;
    }
  }
}

// Whether {node} takes part in graph-level bookkeeping that a clone would not
// be part of, e.g. context allocation tracking.
// TODO(victorgomes): This might be too conservative. To investigate.
// Opcodes get removed here as their side tables are handled by NodeCloner.
bool NodeHasUntrackableSideState(Node* node) {
  switch (node->opcode()) {
    case Opcode::kAllocation: {
      // NodeCloner only runs after graph building and prior to escape analysis
      // and allocation folding, so Allocations are always unanalysed and
      // unfolded here.
#ifdef DEBUG
      const Allocation* alloc = node->Cast<Allocation>();
      DCHECK(!alloc->HasBeenAnalysed());
      DCHECK_EQ(alloc->reservation_size(), static_cast<int>(alloc->size()));
      DCHECK_EQ(alloc->bump_size(), static_cast<int>(alloc->size()));
#endif  // DEBUG
      return false;
    }
    case Opcode::kFoldedAllocation:
    case Opcode::kSubAllocation:
      // Allocation folding runs after NodeCloner passes.
      UNREACHABLE();
    // TODO(victorgomes): support AllocateElementsArray — peeling a loop that
    // contains it would let the array be allocated only once.
    case Opcode::kAllocateElementsArray:
    case Opcode::kCreateFunctionContext:
      return true;
    default:
      return false;
  }
}

// TODO(victorgomes): support throwing nodes with a live catch block; cloning
// one means cloning or sharing the catch block and its exception merge state.
bool HasLiveCatchBlock(NodeBase* node) {
  if (!node->properties().can_throw()) return false;
  ExceptionHandlerInfo* info = node->exception_handler_info();
  return info->HasExceptionHandler() && !info->ShouldLazyDeopt();
}

// Initializes the exception handler info of {clone}, a raw copy of {src}.
// {src} must not have a live catch block.
void InitExceptionHandlerInfo(NodeBase* src, NodeBase* clone) {
  if (!clone->properties().can_throw()) return;
  ExceptionHandlerInfo* src_info = src->exception_handler_info();
  DCHECK(!src_info->HasExceptionHandler() || src_info->ShouldLazyDeopt());
  if (src_info->ShouldLazyDeopt()) {
    new (clone->exception_handler_info())
        ExceptionHandlerInfo(ExceptionHandlerInfo::kLazyDeopt);
  } else {
    new (clone->exception_handler_info()) ExceptionHandlerInfo();
  }
}

}  // namespace

NodeCloner::NodeCloner(Graph* graph)
    : graph_(graph), value_map_(graph->zone()) {}

Zone* NodeCloner::zone() const { return graph_->zone(); }

// static
bool NodeCloner::CanClone(Node* node) {
  return !NodeHasUntrackableSideState(node) && !HasLiveCatchBlock(node);
}

// static
bool NodeCloner::CanClone(ControlNode* node) {
  // TODO(victorgomes): support Switch. CloneRaw copies the pointer to its
  // targets, so the clone would share them with {node}.
  return !node->Is<Switch>() && !HasLiveCatchBlock(node);
}

void NodeCloner::MapPhiToInput(Phi* phi, int index) {
  Map(phi, phi->input_node(index));
}

void NodeCloner::Map(ValueNode* from, ValueNode* to) { value_map_[from] = to; }

ValueNode* NodeCloner::Lookup(ValueNode* value) const {
  if (value == nullptr) return nullptr;
  if (auto it = value_map_.find(value); it != value_map_.end()) {
    return it->second->UnwrapAliases();
  }
  // A detached Identity (removed from its block by MaglevGraphOptimizer, e.g.
  // inside MaglevInliner::Run) is never visited by CloneNodeInto, so unwrap
  // aliases and look up the underlying node before falling back.
  if (ValueNode* unwrapped = value->UnwrapAliases(); unwrapped != value) {
    auto it = value_map_.find(unwrapped);
    return it != value_map_.end() ? it->second->UnwrapAliases() : unwrapped;
  }
  return value;
}

void NodeCloner::CloneNodeInto(Node* src, BasicBlock* block) {
  DCHECK(CanClone(src));
  if (Identity* identity = src->TryCast<Identity>()) {
    // The input may be mapped already, e.g. if it was cloned earlier.
    Map(identity, Lookup(identity->UnwrapAliases()));
    return;
  }

  Node* clone = nullptr;
  switch (src->opcode()) {
#define CLONE_CASE(Name)                                           \
  case Opcode::k##Name:                                            \
    if constexpr (Opcode::k##Name == Opcode::kAllocation) {        \
      clone = CloneAllocation(src->Cast<Allocation>());            \
    } else if constexpr (Opcode::k##Name != Opcode::kPhi) {        \
      clone = NodeBase::CloneRaw<Name>(src->Cast<Name>(), zone()); \
    }                                                              \
    break;
    NODE_LIST(CLONE_CASE)
#undef CLONE_CASE
    default:
      break;
  }
  CHECK_NOT_NULL(clone);
  InitClone(src, clone);

  clone->set_owner(block);
  block->nodes().push_back(clone);
  if (ValueNode* value = clone->TryCast<ValueNode>()) {
    Map(src->Cast<ValueNode>(), value);
  }
}

Phi* NodeCloner::ClonePhiInto(Phi* src, BasicBlock* block) {
  DCHECK(!src->is_exception_phi());
  int input_count = src->input_count();
  DCHECK_EQ(input_count, block->state()->predecessor_count());
  Phi* clone = NodeBase::New<Phi>(zone(), input_count, block->state(),
                                  src->owner(), src->type());
  for (int i = 0; i < input_count; ++i) {
    clone->set_input(i, Lookup(src->input(i).node()));
  }
  block->state()->phis()->Add(clone);
  Map(src, clone);
  RegisterClone(clone, src);
  return clone;
}

ControlNode* NodeCloner::CloneControlNode(ControlNode* src) {
  DCHECK(CanClone(src));
  ControlNode* clone = nullptr;
  switch (src->opcode()) {
#define CLONE_CONTROL_CASE(Name)                                 \
  case Opcode::k##Name:                                          \
    clone = NodeBase::CloneRaw<Name>(src->Cast<Name>(), zone()); \
    break;
    CONTROL_NODE_LIST(CLONE_CONTROL_CASE)
#undef CLONE_CONTROL_CASE
    default:
      UNREACHABLE();
  }
  InitClone(src, clone);
  return clone;
}

Allocation* NodeCloner::CloneAllocation(Allocation* src) {
  DCHECK(!src->HasBeenAnalysed());
  DCHECK_EQ(src->reservation_size(), static_cast<int>(src->size()));
  DCHECK_EQ(src->bump_size(), static_cast<int>(src->size()));
  DCHECK(graph_->has_allocations());
  VirtualObject* src_vobj = src->object();
  VirtualObject* clone_vobj = NodeBase::New<VirtualObject>(
      zone(), 0, graph_->NewObjectId(), zone(), src_vobj->object_layout(),
      src_vobj->map(), src_vobj->slot_count());
  Allocation* clone =
      NodeBase::New<Allocation>(zone(), 0, clone_vobj, src->allocation_type());
  if (src->forced_escaping()) {
    clone->ForceEscaping();
  }
  clone_vobj->set_allocation(clone);
  if (const auto* ctx_data = src_vobj->specialization_context_data()) {
    clone_vobj->set_specialization_context_data(ctx_data);
  }

  src_vobj->ForEachSlot([&](ValueNode* value, vobj::Field desc) {
    DCHECK_NE(value, VirtualObject::kUninitializedSlotValue);
    ValueNode* mapped = Lookup(value);
    clone_vobj->set(desc.offset, mapped);
#ifdef DEBUG
    // Mirror MaglevReducer::BuildInitializeStore_Tagged so
    // allocations_elide_map stays consistent for VerifyEscapeAnalysis.
    if (desc.type == vobj::FieldType::kTagged) {
      if (Allocation* inner = mapped->TryCast<Allocation>()) {
        DCHECK_NE(desc.offset, offsetof(HeapObject, map_));
        graph_->allocations_elide_map()
            .try_emplace(inner, zone())
            .first->second.push_back(clone);
      }
    }
#endif  // DEBUG
    return true;
  });
  return clone;
}

void NodeCloner::InitClone(NodeBase* src, NodeBase* clone) {
  // An input of {src} can be null: a dead node whose inputs were cleared
  // without shrinking input_count. CloneRaw nulled the inputs of the clone.
  DCHECK_EQ(clone->input_count(), src->input_count());
  for (int i = 0; i < clone->input_count(); ++i) {
    ValueNode* input = src->input(i).node();
    if (input == nullptr) continue;
    clone->set_input(i, Lookup(input));
  }
  RemapDeoptInfo(src, clone);
  InitExceptionHandlerInfo(src, clone);
  RegisterClone(clone, src);
}

// Gives {clone} its own eager and lazy deopt frames, with remapped values.
void NodeCloner::RemapDeoptInfo(NodeBase* src, NodeBase* clone) {
  if (clone->properties().has_eager_deopt_info()) {
    DeoptFrame* cloned_top = CloneDeoptFrame(
        src->eager_deopt_info()->top_frame(), /*is_lazy=*/false);
    clone->eager_deopt_info()->set_top_frame(cloned_top);
  }
  if (clone->properties().can_lazy_deopt()) {
    DeoptFrame* cloned_top =
        CloneDeoptFrame(src->lazy_deopt_info()->top_frame(), /*is_lazy=*/true);
    clone->lazy_deopt_info()->set_top_frame(cloned_top);
  }
}

DeoptFrame* NodeCloner::CloneDeoptFrame(const DeoptFrame& src, bool is_lazy) {
  DeoptFrame* clone =
      src.Clone(zone(), [&](ValueNode* value) { return Lookup(value); });
  ForceEscapeClonedDeoptMaterializedValues(clone, is_lazy);
  return clone;
}

void NodeCloner::RegisterClone(NodeBase* clone, const NodeBase* src) {
  if (graph_->has_graph_labeller()) {
    graph_->graph_labeller()->RegisterNode(
        clone, graph_->graph_labeller()->GetNodeProvenance(src));
  }
}

}  // namespace v8::internal::maglev
