// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-phi-representation-selector.h"

#include <algorithm>
#include <atomic>
#include <optional>

#include "src/base/enum-set.h"
#include "src/base/logging.h"
#include "src/base/platform/platform.h"
#include "src/base/small-vector.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/flags/flags.h"
#include "src/handles/handles-inl.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-reducer-inl.h"
#include "src/maglev/maglev-reducer.h"
#include "src/numbers/conversions.h"

namespace v8 {
namespace internal {
namespace maglev {

namespace {

// Uint32 values in [0, INT32_MAX] convert to Int32 losslessly.
bool IsInt32BoundedUint32(const ValueNode* node) {
  return node->is_uint32() &&
         Range(0, INT32_MAX).contains(node->GetStaticRange());
}

}  // namespace

#define TRACE_UNTAGGING(...)                               \
  do {                                                     \
    if (V8_UNLIKELY(v8_flags.trace_maglev_phi_untagging && \
                    graph_->is_tracing_enabled())) {       \
      StdoutStream{} << __VA_ARGS__ << std::endl;          \
    }                                                      \
  } while (false)

std::ostream& operator<<(std::ostream& os,
                         MaglevPhiRepresentationSelector::UntaggingKind kind) {
  switch (kind) {
    case MaglevPhiRepresentationSelector::UntaggingKind::kNone:
      return os << "None";
    case MaglevPhiRepresentationSelector::UntaggingKind::kSmiConstant:
      return os << "SmiConstant";
    case MaglevPhiRepresentationSelector::UntaggingKind::kHeapNumberConstant:
      return os << "HeapNumberConstant";
    case MaglevPhiRepresentationSelector::UntaggingKind::kUndefinedConstant:
      return os << "UndefinedConstant";
    case MaglevPhiRepresentationSelector::UntaggingKind::kConversion:
      return os << "Conversion";
    case MaglevPhiRepresentationSelector::UntaggingKind::kUntaggedPhi:
      return os << "UntaggedPhi";
    case MaglevPhiRepresentationSelector::UntaggingKind::kKnownSmi:
      return os << "KnownSmi";
    case MaglevPhiRepresentationSelector::UntaggingKind::kKnownNumber:
      return os << "KnownNumber";
    case MaglevPhiRepresentationSelector::UntaggingKind::kSelfBackedge:
      return os << "SelfBackedge";
    case MaglevPhiRepresentationSelector::UntaggingKind::
        kSpeculativePhiBackedge:
      return os << "SpeculativePhiBackedge";
    case MaglevPhiRepresentationSelector::UntaggingKind::kSpeculativeAny:
      return os << "SpeculativeAny";
    case MaglevPhiRepresentationSelector::UntaggingKind::kSpeculativeOSRValue:
      return os << "SpeculativeOSRValue";
  }
  UNREACHABLE();
}

MaglevPhiRepresentationSelector::MaglevPhiRepresentationSelector(Graph* graph)
    : graph_(graph),
      reducer_(this, graph),
      phi_taggings_(zone()),
      predecessors_(zone()),
      enable_truncated_int32_phis_(
          graph->compilation_info()->flags().enable_truncated_int32_phis),
      phi_keys_(zone()) {}

BlockProcessResult MaglevPhiRepresentationSelector::PreProcessBasicBlock(
    BasicBlock* block) {
  DCHECK(!block->IsUnreachable());
  BasicBlock* old_block = reducer_.current_block();
  reducer_.set_current_block(block);
  PreparePhiTaggings(old_block, block);

  if (block->has_phi()) {
    auto& phis = *block->phis();

    auto first_retry = phis.begin();
    auto end_retry = first_retry;
    bool any_change = false;

    for (auto it = phis.begin(); it != phis.end(); ++it) {
      Phi* phi = *it;
      switch (ProcessPhi(phi)) {
        case ProcessPhiResult::kNone:
          break;
        case ProcessPhiResult::kChanged:
          any_change = true;
          break;
        case ProcessPhiResult::kRetryOnChange:
          if (end_retry == first_retry) {
            first_retry = it;
          }
          end_retry = it;
          ++end_retry;
          break;
      }
    }
    // Give it one more shot in case an earlier phi has a later one as input.
    if (any_change) {
      for (auto it = first_retry; it != end_retry; ++it) {
        ProcessPhi(*it);
      }
    }
  }

  // This forces the newly added nodes to be revisited.
  reducer_.FlushNodesToBlock();
  return BlockProcessResult::kContinue;
}

bool MaglevPhiRepresentationSelector::CanHoistUntaggingTo(BasicBlock* block) {
  if (block->successors().size() != 1) return false;
  BasicBlock* next = block->successors()[0];
  // A stateless successor is a peeled loop-header clone, never an edge-split.
  DCHECK_IMPLIES(!next->has_state(), !next->is_edge_split_block());
  // To be able to hoist above resumable loops we would have to be able to
  // convert during resumption.
  return !next->has_state() || !next->state()->is_resumable_loop();
}

MaglevPhiRepresentationSelector::ProcessPhiResult
MaglevPhiRepresentationSelector::ProcessPhi(Phi* node) {
  if (!node->is_tagged()) {
    return ProcessPhiResult::kNone;
  }

  if (node->is_exception_phi()) {
    // Exception phis have no inputs (or, at least, none accessible through
    // `node->input(...)`), so we don't know if the inputs could be untagged or
    // not, so we just keep those Phis tagged.
    return ProcessPhiResult::kNone;
  }

  if (node->input_count() == 1) {
    // Later passes unwrap single-input Phis to their input, so uses/deopt
    // frames may already bypass this Phi while earlier uses still point to it.
    // Keep it tagged so its representation cannot diverge from its input's.
    EnsurePhiInputsTagged(node);
    return ProcessPhiResult::kNone;
  }

  TRACE_UNTAGGING("Considering for untagging: " << PrintNodeLabel(node));

  // {input_mask} represents the ValueRepresentation that {node} could have,
  // based on the ValueRepresentation of its inputs.
  ValueRepresentationSet input_reprs;
  UntaggingKindList untagging_kinds;
  untagging_kinds.resize(node->input_count(), UntaggingKind::kNone);

  bool has_tagged_phi_input = false;
  for (int i = 0; i < node->input_count(); i++) {
    ValueNode* input = node->input(i).node();
    if (input->Is<SmiConstant>()) {
      // Could be any representation. We treat such inputs as Int32, since we
      // later allow ourselves to promote Int32 to Float64 if needed (but we
      // never downgrade Float64 to Int32, as it could cause deopt loops).
      input_reprs.Add(ValueRepresentation::kInt32);
      untagging_kinds[i] = UntaggingKind::kSmiConstant;
    } else if (HeapConstant* constant = input->TryCast<HeapConstant>()) {
      DCHECK(!constant->object().IsUndefined());
      if (constant->object().IsHeapNumber()) {
        input_reprs.Add(ValueRepresentation::kFloat64);
        untagging_kinds[i] = UntaggingKind::kHeapNumberConstant;
      } else {
        // Not a HeapConstant that we can untag.
        input_reprs.RemoveAll();
        break;
      }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    } else if (input->Is<RootConstant>() &&
               input->Cast<RootConstant>()->index() ==
                   RootIndex::kUndefinedValue) {
      // 'undefined' can flow into a HoleyFloat64 phi as the undefined NaN
      // pattern, which retagging and deopt materialization convert back to
      // 'undefined'.
      input_reprs.Add(ValueRepresentation::kHoleyFloat64);
      untagging_kinds[i] = UntaggingKind::kUndefinedConstant;
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    } else if (input->is_conversion()) {
      DCHECK_EQ(input->input_count(), 1);
      // The graph builder tags all Phi inputs, so this conversion should
      // produce a tagged value.
      DCHECK(input->is_tagged());
      // If we want to untag {node}, then we'll drop the conversion and use its
      // input instead.
      ValueNode* unwrapped_conv_input = input->input(0).node()->UnwrapAliases();
      ValueRepresentation input_repr =
          IsInt32BoundedUint32(unwrapped_conv_input)
              ? ValueRepresentation::kInt32
              : unwrapped_conv_input->properties().value_representation();
      input_reprs.Add(input_repr);
      untagging_kinds[i] = UntaggingKind::kConversion;
    } else {
      if (Phi* input_phi = input->TryCast<Phi>()) {
        if (!input_phi->is_tagged()) {
          // An untagged phi is an input of the current phi.
          input_reprs.Add(input_phi->value_representation());
          untagging_kinds[i] = UntaggingKind::kUntaggedPhi;
          continue;
        } else if (node->is_backedge_offset(i) && input_phi == node) {
          // This is a backedge that is the Phi itself. We can skip it when
          // deciding to untag or not: if we untag the Phi, the backedge will be
          // automatically untagged as well.
          // TODO(dmercadier): if there are only 2 inputs and the backedge
          // points to the Phi itself, then we should just remove this Phi and
          // replace it with an Identity to its first input.
          untagging_kinds[i] = UntaggingKind::kSelfBackedge;
          break;
        } else if (node->is_backedge_offset(i) &&
                   node->merge_state()->is_loop_with_peeled_iteration()) {
          // This is the backedge of a loop that has a peeled iteration. We
          // ignore it and speculatively assume that it will be the same as
          // the 1st input.
          DCHECK_EQ(node->input_count(), 2);
          DCHECK_EQ(i, 1);
          untagging_kinds[i] = UntaggingKind::kSpeculativePhiBackedge;
          break;
        }
      }

      // If the node has a known static type, we can easily untag it (at the
      // code of inserting an untagging node in a predecessor).
      // TODO(dmercadier): this can lead to untagging multiple times the same
      // node. We should figure out a way to avoid this. Either by recording
      // untagged alternatives during graph building somewhere. Or caching the
      // new untagged nodes when we emit the untagging during phi untagging.
      auto static_type = input->GetStaticType(graph_->broker());
      if (NodeTypeIs(static_type, NodeType::kSmi)) {
        input_reprs.Add(ValueRepresentation::kInt32);
        untagging_kinds[i] = UntaggingKind::kKnownSmi;
        continue;
      }
      if (NodeTypeIs(static_type, NodeType::kNumber)) {
        input_reprs.Add(ValueRepresentation::kFloat64);
        untagging_kinds[i] = UntaggingKind::kKnownNumber;
        continue;
      }

      // This is the case where we don't have an existing conversion to attach
      // the untagging to. In the general case we give up, however in the
      // special case of the value originating from the loop entry branch, we
      // can try to hoist untagging out of the loop.
      if (graph_->is_osr() && v8_flags.maglev_hoist_osr_value_phi_untagging &&
          input->Is<InitialValue>() && CanHoistUntaggingTo(*graph_->begin()) &&
          // Since this hoisting can skip over several blocks we must guarantee
          // that we are not hoisting over a resumable loop.
          !graph_->has_resumable_generator()) {
        untagging_kinds[i] = UntaggingKind::kSpeculativeOSRValue;
        continue;
      }

      // TODO(olivf): Unless we untag OSR values, speculatively untagging
      // could end us in deopt loops. To enable this by default we need to
      // add some feedback to be able to back off. Or, ideally find the
      // respective checked conversion from within the loop to wire up the
      // feedback collection.
      if (v8_flags.maglev_speculative_hoist_phi_untagging) {
        if (node->is_loop_phi() && !node->is_backedge_offset(i)) {
          BasicBlock* pred = node->merge_state()->predecessor_at(i);
          if (CanHoistUntaggingTo(pred)) {
            // TODO(olivf): Currently there is no hard guarantee that the phi
            // merge state has a checkpointed jump.
            if (pred->control_node()->Is<CheckpointedJump>()) {
              DCHECK(!node->merge_state()->is_resumable_loop());
              untagging_kinds[i] = UntaggingKind::kSpeculativeAny;
              continue;
            }
          }
        }
      }

      // This input is tagged, didn't require a tagging operation to be
      // tagged and we decided not to hosit; we won't untag {node}.
      // TODO(dmercadier): this is a bit suboptimal, because some nodes start
      // tagged, and later become untagged (parameters for instance). Such nodes
      // will have their untagged alternative passed to {node} without any
      // explicit conversion, and we thus won't untag {node} even though we
      // could have.
      input_reprs.RemoveAll();
      if (input->Is<Phi>()) {
        DCHECK(input->is_tagged());
        has_tagged_phi_input = true;
      }
      break;
    }
  }
  ProcessPhiResult default_result = has_tagged_phi_input
                                        ? ProcessPhiResult::kRetryOnChange
                                        : ProcessPhiResult::kNone;

  UseRepresentationSet use_reprs;
  // Since TruncatedInt32 is not reversible, we should always consider all uses.
  if (node->is_loop_phi() && !node->same_loop_use_repr_hints().empty() &&
      !node->same_loop_use_repr_hints().contains_only(
          UseRepresentation::kTruncatedInt32)) {
    // {node} is a loop phi that has uses inside the loop; we will tag/untag
    // based on those uses, ignoring uses after the loop.
    use_reprs = node->same_loop_use_repr_hints();
    TRACE_UNTAGGING("  + use_reprs : " << use_reprs << " (same loop only)");
  } else {
    use_reprs = node->use_repr_hints();
    TRACE_UNTAGGING("  + use_reprs  : " << use_reprs << " (all uses)");
  }

  bool has_ignored_tagged_use = false;
  if (!input_reprs.contains_any({ValueRepresentation::kFloat64,
                                 ValueRepresentation::kHoleyFloat64})) {
    // If we don't have any Float64/HoleyFloat64 inputs, we ignore Tagged uses
    // because retagging should be cheap. This isn't fully accurate: it's
    // possible for Int32 phis to not fit in Smi range, but we're trying to be
    // optimistic here!
    // We need to remember whether we removed a Tagged use when we later
    // consider untagging to TruncatedInt32 or handling hint-only kNonTruncated
    // uses.
    has_ignored_tagged_use = use_reprs.contains(UseRepresentation::kTagged);
    use_reprs.Remove(UseRepresentation::kTagged);
  }

  TRACE_UNTAGGING("  + input_reprs: " << input_reprs);

  if (V8_UNLIKELY(v8_flags.trace_maglev_phi_untagging &&
                  graph_->is_tracing_enabled())) {
    StdoutStream{} << "Untagging kinds: {";
    bool is_first = true;
    for (int i = 0; i < node->input_count(); i++) {
      if (!is_first) StdoutStream{} << ", ";
      is_first = false;
      StdoutStream{} << untagging_kinds[i];
    }
    StdoutStream{} << "}" << std::endl;
  }

  if (use_reprs.contains(UseRepresentation::kTagged) ||
      use_reprs.contains(UseRepresentation::kUint32) || use_reprs.empty() ||
      (has_ignored_tagged_use &&
       use_reprs.contains_only(UseRepresentation::kNonTruncated))) {
    // We don't untag phis that are used as tagged (because we'd have to retag
    // them later). A deopt-frame kNonTruncated hint alone after removing
    // kTagged should behave like an empty set and leave the phi tagged. We also
    // ignore phis that are used as Uint32, because this is a fairly rare case
    // and supporting it doesn't improve performance all that much but will
    // increase code complexity.
    TRACE_UNTAGGING("  => Leaving tagged [incompatible uses]");
    EnsurePhiInputsTagged(node);
    return default_result;
  }

  if (input_reprs.contains(ValueRepresentation::kTagged) ||
      input_reprs.contains(ValueRepresentation::kIntPtr) ||
      input_reprs.empty()) {
    TRACE_UNTAGGING("  => Leaving tagged [tagged or intptr inputs]");
    EnsurePhiInputsTagged(node);
    return default_result;
  }

  // Only allowed to have Uint32, Int32, Float64 and HoleyFloat64
  // inputs from here.
  DCHECK_EQ(input_reprs -
                ValueRepresentationSet({ValueRepresentation::kInt32,
                                        ValueRepresentation::kUint32,
                                        ValueRepresentation::kFloat64,
                                        ValueRepresentation::kHoleyFloat64}),
            ValueRepresentationSet());

  DCHECK_EQ(
      use_reprs -
          UseRepresentationSet(
              {UseRepresentation::kTaggedForNumberToString,
               UseRepresentation::kInt32, UseRepresentation::kTruncatedInt32,
               UseRepresentation::kFloat64, UseRepresentation::kHoleyFloat64,
               UseRepresentation::kNonTruncated,
               UseRepresentation::kAnyUntagged}),
      UseRepresentationSet());

  // The rules for untagging are that we can only widen input representations,
  // i.e. promote Int32 -> Float64 -> HoleyFloat64. Unbounded Uint32 inputs
  // cannot convert losslessly to Int32 (bounded Uint32 inputs whose static
  // range fits in Int32 were already classified as Int32 above), but both
  // Int32 and Uint32 can be converted to Float64.
  //
  // Inputs can always be used as more generic uses, and tighter uses always
  // block more generic inputs. So, we can find the minimum generic use and
  // maximum generic input, extend inputs upwards, uses downwards, and convert
  // to the least generic use in the intersection.
  //
  // Of interest is the fact that we don't want to insert conversions which
  // reduce genericity, e.g. Float64->Int32 conversions, since they could deopt
  // and lead to deopt loops. The above logic ensures that if a Phi has Float64
  // inputs and Int32 uses, we simply don't untag it.
  //
  // TODO(leszeks): The above logic could be implemented with bit magic if the
  // representations were contiguous.

  ValueRepresentationSet possible_inputs;
  if (input_reprs.contains(ValueRepresentation::kHoleyFloat64)) {
    possible_inputs = {ValueRepresentation::kHoleyFloat64};
  } else if (input_reprs.contains(ValueRepresentation::kFloat64) ||
             input_reprs.contains(ValueRepresentation::kUint32)) {
    possible_inputs = {ValueRepresentation::kFloat64,
                       ValueRepresentation::kHoleyFloat64};
  } else {
    DCHECK(input_reprs.contains_only(ValueRepresentation::kInt32));
    possible_inputs = {ValueRepresentation::kInt32,
                       ValueRepresentation::kFloat64,
                       ValueRepresentation::kHoleyFloat64};
  }

  ValueRepresentationSet allowed_inputs_for_uses;
  if (use_reprs.contains(UseRepresentation::kTaggedForNumberToString)) {
    allowed_inputs_for_uses = {ValueRepresentation::kInt32,
                               ValueRepresentation::kFloat64};
  } else if (use_reprs.contains(UseRepresentation::kInt32)) {
    allowed_inputs_for_uses = {ValueRepresentation::kInt32};
  } else if (use_reprs.contains(UseRepresentation::kFloat64)) {
    // A Float64 use can also consume a HoleyFloat64 input, so a Phi with
    // HoleyFloat64 inputs need not be kept tagged.
    allowed_inputs_for_uses = {ValueRepresentation::kInt32,
                               ValueRepresentation::kFloat64,
                               ValueRepresentation::kHoleyFloat64};
  } else {
    DCHECK(!use_reprs.empty() &&
           use_reprs.is_subset_of({UseRepresentation::kHoleyFloat64,
                                   UseRepresentation::kTruncatedInt32,
                                   UseRepresentation::kNonTruncated,
                                   UseRepresentation::kAnyUntagged}));
    allowed_inputs_for_uses = {ValueRepresentation::kInt32,
                               ValueRepresentation::kFloat64,
                               ValueRepresentation::kHoleyFloat64};
  }

  auto intersection = possible_inputs & allowed_inputs_for_uses;

  TRACE_UNTAGGING("  + intersection reprs: " << intersection);
  if (ShouldSkipUntagging(node)) {
    EnsurePhiInputsTagged(node);
    return default_result;
  }
  if (intersection.contains(ValueRepresentation::kInt32) &&
      (use_reprs.contains_any(UseRepresentationSet{
           UseRepresentation::kTaggedForNumberToString,
           UseRepresentation::kInt32, UseRepresentation::kTruncatedInt32,
           UseRepresentation::kAnyUntagged}) ||
       use_reprs.contains_only(UseRepresentation::kNonTruncated))) {
    TRACE_UNTAGGING("  => Untagging to Int32");
    ConvertTaggedPhiTo(node, ValueRepresentation::kInt32, untagging_kinds);
    return ProcessPhiResult::kChanged;
  } else if (enable_truncated_int32_phis_ && !has_ignored_tagged_use &&
             NodeTypeCanBe(node->type(), NodeType::kNumber) &&
             use_reprs.contains_only(UseRepresentation::kTruncatedInt32)) {
    // Require that the Phi's static type can be a Number so untagging to Int32
    // (and any subsequent EnsurePhiTagged -> Int32ToNumber) stays compatible
    // with the recorded type (e.g. an undefined-only Phi has static type
    // Oddball/Undefined and should untag to HoleyFloat64 instead).
    TRACE_UNTAGGING("  => Untagging to TruncatedInt32");
    ConvertTaggedPhiTo(node, ValueRepresentation::kInt32, untagging_kinds,
                       /*truncating=*/true);
    return ProcessPhiResult::kChanged;
  } else if (intersection.contains(ValueRepresentation::kFloat64)) {
    TRACE_UNTAGGING("  => Untagging to kFloat64");
    ConvertTaggedPhiTo(node, ValueRepresentation::kFloat64, untagging_kinds);
    return ProcessPhiResult::kChanged;
  } else if (intersection.contains(ValueRepresentation::kHoleyFloat64)) {
    TRACE_UNTAGGING("  => Untagging to HoleyFloat64");
    ConvertTaggedPhiTo(node, ValueRepresentation::kHoleyFloat64,
                       untagging_kinds);
    return ProcessPhiResult::kChanged;
  }

  DCHECK(intersection.empty());
  // We don't untag the Phi.
  TRACE_UNTAGGING("  => Leaving tagged [incompatible inputs/uses]");
  EnsurePhiInputsTagged(node);
  return default_result;
}

void MaglevPhiRepresentationSelector::EnsurePhiInputsTagged(Phi* phi) {
  // Since we are untagging some Phis, it's possible that one of the inputs of
  // {phi} is an untagged Phi. However, if this function is called, then we've
  // decided that {phi} is going to stay tagged, and thus, all of its inputs
  // should be tagged. We'll thus insert tagging operation on the untagged phi
  // inputs of {phi}.

  const int skip_backedge = phi->is_loop_phi() ? 1 : 0;
  for (int i = 0; i < phi->input_count() - skip_backedge; i++) {
    ValueNode* input = phi->input(i).node();
    if (Phi* phi_input = input->TryCast<Phi>()) {
      phi->change_input(i,
                        EnsurePhiTagged(phi_input, phi->predecessor_at(i),
                                        BasicBlockPosition::End(), nullptr, i));
    } else {
      // Inputs of Phis that aren't Phi should always be tagged (except for the
      // phis untagged by this class, but {phi} isn't one of them).
      DCHECK(input->is_tagged());
      TrySinkInputTaggingToEdgeSplitBlock(phi, i);
    }
  }
}

void MaglevPhiRepresentationSelector::TrySinkInputTaggingToEdgeSplitBlock(
    Phi* phi, int input_index) {
  BasicBlock* edge_split = phi->predecessor_at(input_index);
  if (!edge_split->is_edge_split_block()) return;
  DCHECK_NE(edge_split, reducer_.current_block());

  ValueNode* tagging = phi->input_node(input_index);
  // Sink non-deopting tagging conversions and ReturnedValue from non-eager
  // inlining, leaving deopting conversions like CheckedSmiTag* in place so
  // sinking cannot skip or reorder an eager deopt check.
  if (!tagging->is_conversion() || tagging->properties().can_deopt()) {
    return;
  }
  // If the tagging has other uses, it has to stay where it is, since sinking
  // it makes it not dominate its uses anymore.
  if (tagging->use_count() != 1) return;

  // Only sink a tagging found near the end of the branching block, so it still
  // dominates {phi} and never runs more often than before.
  BasicBlock* branch_block = edge_split->predecessor();
  if (!branch_block->TryRemoveFromEnd(tagging)) return;

  TRACE_UNTAGGING("  Sinking tagging " << PrintNodeLabel(tagging)
                                       << " of input " << input_index
                                       << " to its edge-split block");
  edge_split->nodes().push_back(tagging);
  tagging->set_owner(edge_split);
}

namespace {

Opcode GetOpcodeForConversion(ValueRepresentation from, ValueRepresentation to,
                              bool truncating) {
  DCHECK_NE(from, ValueRepresentation::kTagged);
  DCHECK_NE(to, ValueRepresentation::kTagged);

  switch (from) {
    case ValueRepresentation::kInt32:
      switch (to) {
        case ValueRepresentation::kUint32:
          return Opcode::kCheckedInt32ToUint32;
        case ValueRepresentation::kFloat64:
          return Opcode::kChangeInt32ToFloat64;
        case ValueRepresentation::kHoleyFloat64:
          return Opcode::kChangeInt32ToHoleyFloat64;
        case ValueRepresentation::kInt32:
        case ValueRepresentation::kTagged:
        case ValueRepresentation::kIntPtr:
        case ValueRepresentation::kRawPtr:
        case ValueRepresentation::kNone:
          UNREACHABLE();
      }
    case ValueRepresentation::kUint32:
      switch (to) {
        case ValueRepresentation::kInt32:
          if (truncating) {
            return Opcode::kBitcastUint32ToInt32;
          }
          return Opcode::kCheckedUint32ToInt32;
        case ValueRepresentation::kFloat64:
          return Opcode::kChangeUint32ToFloat64;
        case ValueRepresentation::kHoleyFloat64:
          return Opcode::kChangeUint32ToHoleyFloat64;
        case ValueRepresentation::kUint32:
        case ValueRepresentation::kTagged:
        case ValueRepresentation::kIntPtr:
        case ValueRepresentation::kRawPtr:
        case ValueRepresentation::kNone:
          UNREACHABLE();
      }
    case ValueRepresentation::kFloat64:
      switch (to) {
        case ValueRepresentation::kInt32:
          if (truncating) {
            return Opcode::kTruncateFloat64ToInt32;
          }
          return Opcode::kCheckedFloat64ToInt32;
        case ValueRepresentation::kUint32:
          // The graph builder never inserts Tagged->Uint32 conversions, so we
          // don't have to handle this case.
          UNREACHABLE();
        case ValueRepresentation::kHoleyFloat64:
          // When converting to kHoleyFloat64 representation, we need to turn
          // those NaN patterns that have a special interpretation in
          // HoleyFloat64 (e.g. undefined and hole) into the canonical NaN so
          // that they keep representing NaNs in the new representation.
          return Opcode::kChangeFloat64ToHoleyFloat64;

        case ValueRepresentation::kFloat64:
        case ValueRepresentation::kTagged:
        case ValueRepresentation::kIntPtr:
        case ValueRepresentation::kRawPtr:
        case ValueRepresentation::kNone:
          UNREACHABLE();
      }
    case ValueRepresentation::kHoleyFloat64:
      switch (to) {
        case ValueRepresentation::kInt32:
          // Holes are NaNs, so we can truncate them to int32 same as real NaNs.
          if (truncating) {
            return Opcode::kTruncateHoleyFloat64ToInt32;
          }
          return Opcode::kCheckedHoleyFloat64ToInt32;
        case ValueRepresentation::kUint32:
          // The graph builder never inserts Tagged->Uint32 conversions, so we
          // don't have to handle this case.
          UNREACHABLE();
        case ValueRepresentation::kFloat64:
          return Opcode::kUnsafeHoleyFloat64ToFloat64;

        case ValueRepresentation::kHoleyFloat64:
        case ValueRepresentation::kTagged:
        case ValueRepresentation::kIntPtr:
        case ValueRepresentation::kRawPtr:
        case ValueRepresentation::kNone:
          UNREACHABLE();
      }

    case ValueRepresentation::kTagged:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

}  // namespace

#define TRACE_INPUT_LABEL \
  "    @ Input " << input_index << " (" << PrintNodeLabel(input) << ")"

void MaglevPhiRepresentationSelector::UntagInputWithHoistedUntagging(
    Phi* phi, ValueRepresentation repr, bool truncating, int input_index,
    ValueNode* input, UntaggingKind hoist_type) {
  CHECK_EQ(input->value_representation(), ValueRepresentation::kTagged);
  BasicBlock* block;
  auto GetDeoptFrame = [](BasicBlock* block) {
    return &block->control_node()
                ->Cast<CheckpointedJump>()
                ->eager_deopt_info()
                ->top_frame();
  };
  switch (hoist_type) {
    case UntaggingKind::kKnownSmi:
    case UntaggingKind::kKnownNumber:
      block = phi->merge_state()->predecessor_at(input_index);
      eager_deopt_frame_ = nullptr;
      break;
    case UntaggingKind::kSpeculativeAny:
      block = phi->merge_state()->predecessor_at(input_index);
      eager_deopt_frame_ = GetDeoptFrame(block);
      break;
    case UntaggingKind::kSpeculativeOSRValue:
      // We untag OSR values in the prologue (= the first block of the graph).
      block = *graph_->begin();
      eager_deopt_frame_ = GetDeoptFrame(block);
      break;
    case UntaggingKind::kSmiConstant:
    case UntaggingKind::kHeapNumberConstant:
    case UntaggingKind::kUndefinedConstant:
    case UntaggingKind::kConversion:
    case UntaggingKind::kUntaggedPhi:
    case UntaggingKind::kSelfBackedge:
    case UntaggingKind::kSpeculativePhiBackedge:
    case UntaggingKind::kNone:
      UNREACHABLE();
  }
  ValueNode* untagged;
  DCHECK_IMPLIES(truncating, repr == ValueRepresentation::kInt32);
  switch (repr) {
    case ValueRepresentation::kInt32:
      if (!eager_deopt_frame_) {
        if (truncating) {
          DCHECK(NodeTypeIs(input->GetStaticType(graph_->broker()),
                            NodeType::kNumber));
          untagged = AddNewNodeNoInputConversionAtBlockEnd<
              TruncateUnsafeNumberOrOddballToInt32>(block, {input},
                                                    NodeType::kNumber);
        } else {
          DCHECK(NodeTypeIs(input->GetStaticType(graph_->broker()),
                            NodeType::kSmi));
          untagged = AddNewNodeNoInputConversionAtBlockEnd<UnsafeSmiUntag>(
              block, {input});
        }
      } else {
        if (truncating) {
          untagged = AddNewNodeNoInputConversionAtBlockEnd<
              TruncateCheckedNumberOrOddballToInt32>(block, {input},
                                                     NodeType::kNumber);
        } else {
          // TODO(victorgomes): Why not CheckedNumberToInt32?
          untagged =
              AddNewNodeNoInputConversionAtBlockEnd<CheckedNumberToFloat64>(
                  block, {input});
          untagged =
              AddNewNodeNoInputConversionAtBlockEnd<CheckedFloat64ToInt32>(
                  block, {untagged});
        }
      }
      break;
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kHoleyFloat64:
      if (!eager_deopt_frame_) {
        DCHECK(NodeTypeIs(input->GetStaticType(graph_->broker()),
                          NodeType::kNumber));
        untagged = AddNewNodeNoInputConversionAtBlockEnd<UnsafeNumberToFloat64>(
            block, {input});
      } else {
        untagged =
            AddNewNodeNoInputConversionAtBlockEnd<CheckedNumberToFloat64>(
                block, {input});
      }
      if (repr == ValueRepresentation::kHoleyFloat64) {
        untagged =
            AddNewNodeNoInputConversionAtBlockEnd<ChangeFloat64ToHoleyFloat64>(
                block, {untagged});
      }
      break;
    case ValueRepresentation::kTagged:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  phi->change_input(input_index, untagged);
}

void MaglevPhiRepresentationSelector::UntagSmiConstantInput(
    Phi* phi, ValueRepresentation repr, int input_index,
    const SmiConstant* smi_constant) {
  const ValueNode* input = smi_constant->Cast<ValueNode>();  // For easy tracing
  switch (repr) {
    case ValueRepresentation::kInt32:
      TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Making Int32 instead of Smi");
      phi->change_input(
          input_index, graph_->GetInt32Constant(smi_constant->value().value()));
      break;
    case ValueRepresentation::kFloat64:
      TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Making Float64 instead of Smi");
      phi->change_input(input_index, graph_->GetFloat64Constant(
                                         smi_constant->value().value()));
      break;
    case ValueRepresentation::kHoleyFloat64:
      TRACE_UNTAGGING(TRACE_INPUT_LABEL
                      << ": Making HoleyFloat64 instead of Smi");
      phi->change_input(
          input_index,
          graph_->GetHoleyFloat64Constant(
              Float64{static_cast<double>(smi_constant->value().value())}));
      break;
    case ValueRepresentation::kUint32:
      UNIMPLEMENTED();
    default:
      UNREACHABLE();
  }
}

void MaglevPhiRepresentationSelector::UntagConstantInput(
    Phi* phi, ValueRepresentation repr, bool truncating, int input_index,
    const HeapConstant* constant) {
  const ValueNode* input = constant->Cast<ValueNode>();  // For easy tracing
  DCHECK(constant->object().IsHeapNumber());
  if (repr == ValueRepresentation::kFloat64) {
    TRACE_UNTAGGING(TRACE_INPUT_LABEL
                    << ": Making Float64 instead of HeapConstant");
    phi->change_input(
        input_index,
        graph_->GetFloat64Constant(constant->object().AsHeapNumber().value()));
  } else if (repr == ValueRepresentation::kHoleyFloat64) {
    TRACE_UNTAGGING(TRACE_INPUT_LABEL
                    << ": Making HoleyFloat64 instead of HeapConstant");
    Float64 f64 = Float64::FromBits(
        base::double_to_uint64(constant->object().AsHeapNumber().value()));
    // We need to silence hole and undefined patterns as their
    // interpretation will now change. Any other signalling NaN has to go too,
    // so that a HoleyFloat64 only ever carries those two.
    if (f64.is_signalling_nan()) f64 = f64.to_quiet_nan();
    phi->change_input(input_index, graph_->GetHoleyFloat64Constant(f64));
  } else if (truncating) {
    TRACE_UNTAGGING(TRACE_INPUT_LABEL
                    << ": Making TruncatedInt32 instead of HeapConstant");
    DCHECK_EQ(repr, ValueRepresentation::kInt32);
    double value = constant->object().AsHeapNumber().value();
    int32_t truncated_value = DoubleToInt32(value);
    phi->change_input(input_index, graph_->GetInt32Constant(truncated_value));
  } else {
    TRACE_UNTAGGING(TRACE_INPUT_LABEL
                    << ": Making Int32 instead of HeapConstant");
    DCHECK_EQ(repr, ValueRepresentation::kInt32);
    double value = constant->object().AsHeapNumber().value();
    DCHECK(IsInt32Double(value));
    phi->change_input(input_index,
                      graph_->GetInt32Constant(static_cast<int>(value)));
  }
}

void MaglevPhiRepresentationSelector::UntagConversionInput(
    Phi* phi, ValueRepresentation repr, bool truncating, int input_index,
    ValueNode* input) {
  DCHECK(input->is_conversion());
  // Unwrapping the conversion.
  DCHECK_EQ(input->value_representation(), ValueRepresentation::kTagged);
  // Needs to insert a new conversion.
  ValueNode* bypassed_input = input->input(0).node()->UnwrapAliases();
  ValueRepresentation from_repr = bypassed_input->value_representation();
  ValueNode* new_input;
  if (from_repr == repr) {
    // A HoleyFloat64ToTagged we bypass here converts holes to undefined, but
    // the two are the same value: only stores tell them apart, and those
    // canonicalize the bits themselves.
    TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Bypassing conversion");
    new_input = bypassed_input;
  } else {
    Opcode conv_opcode =
        !truncating && repr == ValueRepresentation::kInt32 &&
                IsInt32BoundedUint32(bypassed_input)
            ? Opcode::kUnsafeUint32ToInt32
            : GetOpcodeForConversion(from_repr, repr, truncating);
    switch (conv_opcode) {
      case Opcode::kChangeInt32ToFloat64: {
        new_input = GetReplacementForPhiInputConversion<ChangeInt32ToFloat64>(
            bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kChangeInt32ToHoleyFloat64: {
        new_input =
            GetReplacementForPhiInputConversion<ChangeInt32ToHoleyFloat64>(
                bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kChangeUint32ToFloat64: {
        new_input = GetReplacementForPhiInputConversion<ChangeUint32ToFloat64>(
            bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kChangeUint32ToHoleyFloat64: {
        new_input =
            GetReplacementForPhiInputConversion<ChangeUint32ToHoleyFloat64>(
                bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kChangeFloat64ToHoleyFloat64: {
        new_input =
            GetReplacementForPhiInputConversion<ChangeFloat64ToHoleyFloat64>(
                bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kTruncateHoleyFloat64ToInt32: {
        new_input =
            GetReplacementForPhiInputConversion<TruncateHoleyFloat64ToInt32>(
                bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kTruncateFloat64ToInt32: {
        new_input = GetReplacementForPhiInputConversion<TruncateFloat64ToInt32>(
            bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kUnsafeUint32ToInt32: {
        new_input = GetReplacementForPhiInputConversion<UnsafeUint32ToInt32>(
            bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kBitcastUint32ToInt32: {
        new_input = GetReplacementForPhiInputConversion<BitcastUint32ToInt32>(
            bypassed_input, phi, input_index);
        break;
      }
      case Opcode::kIdentity:
        TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Bypassing conversion");
        new_input = bypassed_input;
        break;
      default:
        UNREACHABLE();
    }
  }
  phi->change_input(input_index, new_input);
}

void MaglevPhiRepresentationSelector::UntagBackedgePhiInput(
    Phi* phi, ValueRepresentation repr, int input_index, Phi* input_phi) {
  const ValueNode* input = input_phi->Cast<ValueNode>();  // For easy tracing

  // We allow speculative untagging of the backedge for loop phis from
  // loops that have been peeled.
  // This can lead to deopt loops (eg, if after the last iteration of a
  // loop, a loop Phi has a specific representation that it never has in
  // the loop), but this case should (hopefully) be rare.

  // We know that we are on the backedge input of a peeled loop, because
  // if it wasn't the case, then Process(Phi*) would not have decided to
  // untag this Phi, and this function would not have been called (because
  // except for backedges of peeled loops, tagged inputs prevent phi
  // untagging).
  DCHECK(phi->merge_state()->is_loop_with_peeled_iteration());
  DCHECK(phi->is_backedge_offset(input_index));

  if (input_phi == phi) {
    // The backedge is the phi itself, which means that it's already been
    // untagged. Nothing to do.
    DCHECK_NE(input_phi->value_representation(), ValueRepresentation::kTagged);
    DCHECK_EQ(input_phi->value_representation(), repr);
    return;
  }

  DCHECK_EQ(input_phi->value_representation(), ValueRepresentation::kTagged);

  BasicBlock* backedge = phi->predecessor_at(input_index);
  eager_deopt_frame_ = &backedge->control_node()
                            ->Cast<JumpLoop>()
                            ->eager_deopt_info()
                            ->top_frame();
  switch (repr) {
    case ValueRepresentation::kInt32: {
      if (NodeTypeIs(phi->type(), NodeType::kSmi)) {
        // To preserve the Smi type we conservatively add a Smi check on the
        // backedge.
        // TODO(dmercadier): Consider removing this CheckedSmiUntag since there
        // should be an earlier check guaranteeing that we have a Smi, meaning
        // that an UnsafeSmiUntag should be enough.
        phi->change_input(
            input_index, AddNewNodeNoInputConversionAtBlockEnd<CheckedSmiUntag>(
                             backedge, {input_phi}));
      } else {
        phi->change_input(
            input_index,
            AddNewNodeNoInputConversionAtBlockEnd<CheckedNumberToInt32>(
                backedge, {input_phi}));
      }
      break;
    }
    case ValueRepresentation::kFloat64: {
      phi->change_input(
          input_index,
          AddNewNodeNoInputConversionAtBlockEnd<CheckedNumberToFloat64>(
              backedge, {input_phi}));
      break;
    }
    case ValueRepresentation::kHoleyFloat64: {
      phi->change_input(input_index, AddNewNodeNoInputConversionAtBlockEnd<
                                         CheckedNumberOrOddballToHoleyFloat64>(
                                         backedge, {input_phi},
                                         NodeType::kNumberOrUndefined));
      break;
    }
    case ValueRepresentation::kTagged:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Eagerly untagging Phi on backedge");
}

void MaglevPhiRepresentationSelector::UntagUntaggedPhiInput(
    Phi* phi, ValueRepresentation repr, bool truncating, int input_index,
    Phi* input_phi) {
  const ValueNode* input = input_phi->Cast<ValueNode>();  // For easy tracing
  ValueRepresentation from_repr = input_phi->value_representation();
  DCHECK_NE(from_repr, ValueRepresentation::kTagged);
  if (from_repr == repr) {
    TRACE_UNTAGGING(TRACE_INPUT_LABEL << ": Keeping untagged Phi input as-is");
    return;
  }
  if (from_repr == ValueRepresentation::kInt32) {
    // We allow widening of Int32 inputs to Float64, which can lead to the
    // current Phi having a Float64 representation but having some Int32
    // inputs, which will require an Int32ToFloat64 conversion.
    if (repr == ValueRepresentation::kFloat64) {
      phi->change_input(
          input_index,
          AddNewNodeNoInputConversionAtBlockEnd<ChangeInt32ToFloat64>(
              phi->predecessor_at(input_index), {input_phi}));
      TRACE_UNTAGGING(TRACE_INPUT_LABEL
                      << ": Converting phi input with a ChangeInt32ToFloat64");
    } else {
      DCHECK_EQ(repr, ValueRepresentation::kHoleyFloat64);
      phi->change_input(
          input_index,
          AddNewNodeNoInputConversionAtBlockEnd<ChangeInt32ToHoleyFloat64>(
              phi->predecessor_at(input_index), {input_phi}));
      TRACE_UNTAGGING(
          TRACE_INPUT_LABEL
          << ": Converting phi input with a ChangeInt32ToHoleyFloat64");
    }
    return;
  }
  if (truncating) {
    DCHECK_EQ(repr, ValueRepresentation::kInt32);
    if (from_repr == ValueRepresentation::kFloat64) {
      phi->change_input(
          input_index,
          AddNewNodeNoInputConversionAtBlockEnd<TruncateFloat64ToInt32>(
              phi->predecessor_at(input_index), {input_phi}));
      TRACE_UNTAGGING(
          TRACE_INPUT_LABEL
          << ": Converting phi input with a TruncateFloat64ToInt32");
      return;
    }
    DCHECK_EQ(from_repr, ValueRepresentation::kHoleyFloat64);
    phi->change_input(
        input_index,
        AddNewNodeNoInputConversionAtBlockEnd<TruncateHoleyFloat64ToInt32>(
            phi->predecessor_at(input_index), {input_phi}));
    TRACE_UNTAGGING(
        TRACE_INPUT_LABEL
        << ": Converting phi input with a TruncateHoleyFloat64ToInt32");
    return;
  }
  DCHECK(from_repr == ValueRepresentation::kFloat64 &&
         repr == ValueRepresentation::kHoleyFloat64);
  phi->change_input(
      input_index,
      AddNewNodeNoInputConversionAtBlockEnd<ChangeFloat64ToHoleyFloat64>(
          phi->predecessor_at(input_index), {input_phi}));
  TRACE_UNTAGGING(
      TRACE_INPUT_LABEL
      << ": Converting phi input with a ChangeFloat64ToHoleyFloat64");
}

void MaglevPhiRepresentationSelector::ConvertTaggedPhiTo(
    Phi* phi, ValueRepresentation repr,
    const UntaggingKindList& untagging_kinds, bool truncating) {
  DCHECK_IMPLIES(truncating, repr == ValueRepresentation::kInt32);
  // We currently only support Int32, Float64, and HoleyFloat64 untagged phis.
  DCHECK(repr == ValueRepresentation::kInt32 ||
         repr == ValueRepresentation::kFloat64 ||
         repr == ValueRepresentation::kHoleyFloat64);
  phi->change_representation(repr);

  for (int input_index = 0; input_index < phi->input_count(); input_index++) {
    ValueNode* input = phi->input(input_index).node();

    switch (untagging_kinds[input_index]) {
      case UntaggingKind::kSmiConstant:
        UntagSmiConstantInput(phi, repr, input_index,
                              input->Cast<SmiConstant>());
        break;
      case UntaggingKind::kHeapNumberConstant:
        UntagConstantInput(phi, repr, truncating, input_index,
                           input->Cast<HeapConstant>());
        break;
      case UntaggingKind::kUndefinedConstant:
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
        if (truncating) {
          // Truncated phis have no tagged and no deopt-frame uses (those
          // record kTagged/kNonTruncated/kAnyUntagged hints, which prevent
          // truncated untagging), so the undefined value cannot be observed and
          // can be replaced by its truncation:
          // ToInt32(ToNumber(undefined)) = ToInt32(NaN) = 0.
          DCHECK_EQ(repr, ValueRepresentation::kInt32);
          TRACE_UNTAGGING(TRACE_INPUT_LABEL
                          << ": Making Int32 0 instead of undefined");
          phi->change_input(input_index, graph_->GetInt32Constant(0));
          break;
        }
        DCHECK_EQ(repr, ValueRepresentation::kHoleyFloat64);
        TRACE_UNTAGGING(
            TRACE_INPUT_LABEL
            << ": Making undefined-pattern HoleyFloat64 instead of undefined");
        phi->change_input(input_index, graph_->GetHoleyFloat64Constant(
                                           Float64::undefined_nan()));
        break;
#else
        UNREACHABLE();
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
      case UntaggingKind::kConversion:
        DCHECK(input->is_conversion());
        UntagConversionInput(phi, repr, truncating, input_index, input);
        break;
      case UntaggingKind::kUntaggedPhi:
        UntagUntaggedPhiInput(phi, repr, truncating, input_index,
                              input->Cast<Phi>());
        break;
      case UntaggingKind::kSelfBackedge:
        // Nothing to do.
        DCHECK_EQ(input->value_representation(), repr);
        DCHECK(input->Is<Phi>());
        DCHECK(phi->is_backedge_offset(input_index));
        break;
      case UntaggingKind::kSpeculativePhiBackedge:
        UntagBackedgePhiInput(phi, repr, input_index, input->Cast<Phi>());
        break;
      case UntaggingKind::kKnownSmi:
      case UntaggingKind::kKnownNumber:
      case UntaggingKind::kSpeculativeAny:
      case UntaggingKind::kSpeculativeOSRValue:
        UntagInputWithHoistedUntagging(phi, repr, truncating, input_index,
                                       input, untagging_kinds[input_index]);
        break;
      case UntaggingKind::kNone:
        TRACE_UNTAGGING(TRACE_INPUT_LABEL
                        << ": Invalid input for untagged phi");
        UNREACHABLE();
    }
  }
#ifdef DEBUG
  eager_deopt_frame_ = nullptr;
#endif  // DEBUG
}

template <class NodeT>
ValueNode* MaglevPhiRepresentationSelector::GetReplacementForPhiInputConversion(
    ValueNode* input, Phi* phi, uint32_t input_index) {
  DCHECK(!input->Is<Identity>());
  TRACE_UNTAGGING(TRACE_INPUT_LABEL
                  << ": Replacing old conversion with a "
                  << OpcodeToString(NodeBase::opcode_of<NodeT>));
  return AddNewNodeNoInputConversionAtBlockEnd<NodeT>(
      phi->predecessor_at(input_index), {input});
}

ProcessResult MaglevPhiRepresentationSelector::UpdateUntaggingOfPhi(
    Phi* phi, ValueNode* old_untagging, const ProcessingState* state) {
  DCHECK_EQ(old_untagging->input_count(), 1);
  DCHECK(old_untagging->input(0).node()->Is<Phi>());

  ValueRepresentation from_repr =
      old_untagging->input(0).node()->value_representation();
  ValueRepresentation to_repr = old_untagging->value_representation();

  // Since initially Phis are tagged, it would make not sense for
  // {old_conversion} to convert a Phi to a Tagged value.
  DCHECK_NE(to_repr, ValueRepresentation::kTagged);
  // The graph builder never inserts Tagged->Uint32 conversions (and thus, we
  // don't handle them in GetOpcodeForCheckedConversion).
  DCHECK_NE(to_repr, ValueRepresentation::kUint32);

  if (from_repr == ValueRepresentation::kTagged) {
    // The Phi hasn't been untagged, so we leave the conversion as it is.
    return ProcessResult::kContinue;
  }

  if (old_untagging->Is<CheckedSmiUntag>()) {
    if (GetRetaggingKindForPhi(phi) == RetaggingKind::kHeapNumber) {
      // Similar to CheckSmi, the CheckedSmiUntag **must** fail if the Phi has a
      // non-Smi type (cf comment in UpdateNodePhiInput(CheckSmi)).
      return EmitUnconditionalDeopt(old_untagging, DeoptimizeReason::kNotASmi);
    }

    if (SmiValuesAre31Bits()) {
      // CheckedSmiUntag serves a dual-purpose: it untags a Smi but it also
      // ensures that this value is a Smi (and is therefore in Smi range). We
      // need to make sure to preserve both of these aspects.
      DCHECK_EQ(to_repr, ValueRepresentation::kInt32);
      switch (from_repr) {
        case ValueRepresentation::kInt32:
          old_untagging->OverwriteWith<CheckedSmiSizedInt32>();
          break;
        case ValueRepresentation::kFloat64:
          old_untagging->OverwriteWith<CheckedFloat64ToSmiSizedInt32>();
          break;
        case ValueRepresentation::kHoleyFloat64:
          old_untagging->OverwriteWith<CheckedHoleyFloat64ToSmiSizedInt32>();
          break;
        case ValueRepresentation::kUint32:
        case ValueRepresentation::kIntPtr:
        case ValueRepresentation::kRawPtr:
        case ValueRepresentation::kTagged:
        case ValueRepresentation::kNone:
          UNREACHABLE();
      }
      return ProcessResult::kContinue;
    }
  }

  if (from_repr == to_repr) {
    // CheckedSmiUntag needs special handling when Smis are 31 bits, cf above.
    DCHECK_IMPLIES(SmiValuesAre31Bits(), !old_untagging->Is<CheckedSmiUntag>());

    old_untagging->OverwriteWith<Identity>();
    // All uses (except deopt frame ones) of this identity node will by bypassed
    // in UpdateNonUntaggingNodeInputs. The node does not need to be in the
    // graph.
    return ProcessResult::kRemove;
  }

  if (old_untagging->Is<UnsafeSmiUntag>()) {
    // UnsafeSmiTag are only inserted when the node is a known Smi. If the
    // current phi has a Float64/Uint32 representation, then we can safely
    // truncate it to Int32, because we know that the Float64/Uint32 fits in a
    // Smi, and therefore in an Int32.
    if (from_repr == ValueRepresentation::kFloat64) {
      old_untagging->OverwriteWith<UnsafeFloat64ToInt32>();
    } else if (from_repr == ValueRepresentation::kHoleyFloat64) {
      old_untagging->OverwriteWith<UnsafeHoleyFloat64ToInt32>();
    } else {
      DCHECK_EQ(from_repr, ValueRepresentation::kInt32);
      old_untagging->OverwriteWith<Identity>();
      // All uses (except deopt frame ones) of this identity node will by
      // bypassed in UpdateNonUntaggingNodeInputs. The node does not need to be
      // in the graph.
      return ProcessResult::kRemove;
    }
    return ProcessResult::kContinue;
  }

  if (old_untagging->Is<TruncateUnsafeNumberAsSafeIntToInt32>() ||
      old_untagging->Is<TruncateCheckedNumberAsSafeIntToInt32>()) {
    // These conversions truncate to Int32 but must keep the
    // AdditiveSafeInteger range check: the truncation pass turned
    // Float64SpeculateSafeAdd chains into Int32 operations, which is only
    // value-equivalent as long as inputs stay in the safe integer range.
    // Using a fully checked Float64->Int32 conversion here instead would
    // deopt for any value outside Int32 range and cause deopt loops.
    if (from_repr == ValueRepresentation::kFloat64) {
      old_untagging->OverwriteWith<TruncateFloat64AsSafeIntToInt32>();
      return ProcessResult::kContinue;
    }
    // A phi with holey-float64 inputs untags to HoleyFloat64. The
    // HoleyFloat64 variant keeps the SafeInt range check (deopting on the hole,
    // which is not a SafeInt) rather than falling through to the generic
    // CheckedHoleyFloat64ToInt32, which deopt-loops on safe integers outside
    // Int32 range.
    // HoleyFloat64 is the only remaining possibility here: Tagged/Float64
    // returned above, and Int32 was folded to Identity by the from == to check.
    DCHECK_EQ(from_repr, ValueRepresentation::kHoleyFloat64);
    old_untagging->OverwriteWith<TruncateHoleyFloat64AsSafeIntToInt32>();
    return ProcessResult::kContinue;
  }

  // To be safe, GetOpcodeForConversion (called below) always return a
  // conversion that deopts when converting a non-int32 float64 to int32 (eg,
  // when attempting to convert 3.35 to int32). However, some Float64->Int32 and
  // HoleyFloat64->Int32 conversions are truncating, and thus don't care about
  // loss of precision. For such cases, we set
  // {conversion_is_truncating_float64} to true, which will cause
  // GetOpcodeForConversion to return a truncating conversion that doesn't deopt
  // when losing precision.
  bool conversion_is_truncating_float64 = false;
  if (old_untagging->Is<TruncateUnsafeNumberOrOddballToInt32>()) {
    conversion_is_truncating_float64 = true;
  } else if (old_untagging->Is<TruncateCheckedNumberOrOddballToInt32>()) {
    if (from_repr == ValueRepresentation::kHoleyFloat64) {
      const auto* truncate =
          old_untagging->Cast<TruncateCheckedNumberOrOddballToInt32>();
      // A HoleyFloat64 hole really means Undefined rather than the_hole:
      // whenever it gets rematerialized, it will always be rematerialized as
      // Undefined. Assumptions without Undefined need to deopt on
      // Hole/Undefined before truncating the Float64 value to Int32.
      if (!NodeTypeCanBe(truncate->assumed_input_type(),
                         NodeType::kUndefined)) {
        eager_deopt_frame_ = &old_untagging->eager_deopt_info()->top_frame();
        AddNewNodeNoInputConversion<CheckHoleyFloat64NotHoleOrUndefined>(
            reducer_.current_block(),
            BasicBlockPosition::At(state->node_index()), {phi});
#ifdef DEBUG
        eager_deopt_frame_ = nullptr;
#endif  // DEBUG
      }
    } else {
      DCHECK_EQ(from_repr, ValueRepresentation::kFloat64);
    }
    conversion_is_truncating_float64 = true;
  }

  Opcode needed_conversion = GetOpcodeForConversion(
      from_repr, to_repr, conversion_is_truncating_float64);

  if (from_repr == ValueRepresentation::kHoleyFloat64) {
    if (CheckedNumberOrOddballToFloat64* number_untagging =
            old_untagging->TryCast<CheckedNumberOrOddballToFloat64>()) {
      if (NodeTypeIs(number_untagging->assumed_input_type(),
                     NodeType::kNumberOrBoolean)) {
        // {phi} is a HoleyFloat64 (and thus, it could be a hole), but the
        // original untagging did not allow holes.
        needed_conversion = Opcode::kCheckedHoleyFloat64ToFloat64;
      }
    } else if (old_untagging->Is<CheckedNumberToFloat64>()) {
      // {phi} is a HoleyFloat64 (and thus, it could be a hole), but the
      // original untagging did not allow holes.
      needed_conversion = Opcode::kCheckedHoleyFloat64ToFloat64;
    }
  }

  if (old_untagging->Is<CheckedObjectToIndex>()) {
    // Keep accepting -0, unlike the generic Float64 to Int32 conversions.
    if (needed_conversion == Opcode::kCheckedFloat64ToInt32) {
      needed_conversion = Opcode::kCheckedFloat64ToIndex;
    } else if (needed_conversion == Opcode::kCheckedHoleyFloat64ToInt32) {
      needed_conversion = Opcode::kCheckedHoleyFloat64ToIndex;
    }
  }

  if (needed_conversion != old_untagging->opcode()) {
    old_untagging->OverwriteWith(needed_conversion);
  }
  return ProcessResult::kContinue;
}

ProcessResult MaglevPhiRepresentationSelector ::UpdateNodePhiInput(
    NumberToString* node, Phi* phi, int input_index,
    const ProcessingState* state) {
  switch (phi->value_representation()) {
    case ValueRepresentation::kTagged:
      return ProcessResult::kContinue;
    case ValueRepresentation::kInt32:
      node->OverwriteWith<Int32ToString>();
      return ProcessResult::kContinue;
    case ValueRepresentation::kFloat64:
      node->OverwriteWith<Float64ToString>();
      return ProcessResult::kContinue;
    case ValueRepresentation::kHoleyFloat64: {
      // NumberToString is only emitted for inputs that are known to be numbers.
      ValueNode* input =
          AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>(
              reducer_.current_block(), BasicBlockPosition::Start(), {phi});
      node->OverwriteWith<Float64ToString>();
      node->change_input(input_index, input);
      return ProcessResult::kContinue;
    }
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    CheckSmi* node, Phi* phi, int input_index, const ProcessingState* state) {
  DCHECK_EQ(input_index, 0);

  if (phi->value_representation() == ValueRepresentation::kTagged) {
    // Note that it's important to get this case out of the way before the
    // `CHECK(NodeTypeCanBe(...))` below, since with loop phis, we could end up
    // with a Phi with non-Smi static type flowing into this CheckSmi. With
    // Turbolev, the GraphOptimizer should replace such smi checks by
    // unconditional deopts, but with Maglev, the GraphOptimizer doesn't run so
    // we can end up in this situation.
    return ProcessResult::kContinue;
  }

  if (GetRetaggingKindForPhi(phi) == RetaggingKind::kHeapNumber) {
    // The retagging rule is that Phis whose type cannot be Smi are always
    // retagged to HeapNumber, and every other Phi is retagged to Number with
    // CanonicalizeSmi=true. So, if we somehow end up with a Phi with non-smi
    // type flowing into a CheckSmi, the CheckSmi **must** fail, even if the
    // value of the Phi is representable on a Smi. This should only happen if
    // non-eager optimizations earlier lead to a type-any value initially
    // flowing into the CheckSmi but then subsequent optimizations revealed that
    // the input had non-Smi type but didn't replace the CheckSmi by an
    // unconditional deopt.
    return EmitUnconditionalDeopt(node, DeoptimizeReason::kNotASmi);
  }

  switch (phi->value_representation()) {
    case ValueRepresentation::kInt32:
      if (!SmiValuesAre32Bits()) {
        node->OverwriteWith<CheckInt32IsSmi>();
        return ProcessResult::kContinue;
      } else {
        return ProcessResult::kRemove;
      }

    case ValueRepresentation::kFloat64:
      node->OverwriteWith<CheckFloat64IsSmi>();
      return ProcessResult::kContinue;
    case ValueRepresentation::kHoleyFloat64:
      node->OverwriteWith<CheckHoleyFloat64IsSmi>();
      return ProcessResult::kContinue;
    case ValueRepresentation::kTagged:
      // kTagged is handled at the beginning of this function.
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    CheckNumber* node, Phi* phi, int input_index,
    const ProcessingState* state) {
  switch (phi->value_representation()) {
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kFloat64:
      // The phi was untagged to a Int32 or Float64, so we know that it's a
      // number. We thus remove this CheckNumber from the graph.
      return ProcessResult::kRemove;
    case ValueRepresentation::kHoleyFloat64:
      // We need to check that the phi is not the hole nan.
      node->OverwriteWith<CheckHoleyFloat64NotHoleOrUndefined>();
      return ProcessResult::kContinue;
    case ValueRepresentation::kTagged:
      // {phi} wasn't untagged, so we don't need to do anything.
      return ProcessResult::kContinue;
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    AssumeType* node, Phi* phi, int input_index, const ProcessingState* state) {
  DCHECK_EQ(input_index, 0);
  if (!phi->is_tagged()) {
    // Untagging erases Smi vs. HeapNumber representation (a HeapNumber value
    // can later canonicalize to a Smi on re-tagging), so any tagged-era type
    // admitting HeapNumber must also admit Smi.
    // TODO(496266449): Remove once `kTagged` is split into `kTaggedSigned` and
    // `kTaggedPointer` and Smi vs. HeapNumber is moved out of NodeType.
    NodeType asserted = node->asserted_type();
    if (NodeTypeCanBe(asserted, NodeType::kHeapNumber)) {
      asserted = UnionType(asserted, NodeType::kSmi);
      if (NodeTypeIs(phi->GetStaticType(graph_->broker()), asserted)) {
        return ProcessResult::kRemove;
      }
      node->set_asserted_type(asserted);
    }
  }
  return ProcessResult::kContinue;
}

// When a CheckedNumberOrOddballToUint8Clamped has an untagged Phi as input, we
// clamp the untagged value directly instead of retagging the Phi: an untagged
// phi is guaranteed to hold a number, except that HoleyFloat64 phis may hold
// the hole or undefined NaN patterns, which clamp to 0 — exactly the result of
// clamping ToNumber(undefined) = NaN.
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    CheckedNumberOrOddballToUint8Clamped* node, Phi* phi, int input_index,
    const ProcessingState* state) {
  DCHECK_EQ(input_index, 0);
  switch (phi->value_representation()) {
    case ValueRepresentation::kInt32:
      node->OverwriteWith<Int32ToUint8Clamped>();
      return ProcessResult::kContinue;

    case ValueRepresentation::kFloat64:
      node->OverwriteWith<Float64ToUint8Clamped>();
      return ProcessResult::kContinue;

    case ValueRepresentation::kHoleyFloat64: {
      ValueNode* input =
          AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>(
              reducer_.current_block(), BasicBlockPosition::Start(), {phi});
      node->OverwriteWith<Float64ToUint8Clamped>();
      node->change_input(0, input);
      return ProcessResult::kContinue;
    }

    case ValueRepresentation::kTagged:
      // {phi} wasn't untagged, so we don't need to do anything.
      return ProcessResult::kContinue;

    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

BlockProcessResult MaglevPhiRepresentationSelector::PostProcessBasicBlock(
    BasicBlock* block) {
  DCHECK_EQ(block, reducer_.current_block());
  reducer_.FlushNodesToBlock();
  return BlockProcessResult::kContinue;
}

// When a BranchIfToBooleanTrue has an untagged Int32/Float64 Phi as input, we
// convert it to a BranchIfInt32ToBooleanTrue/BranchIfFloat6ToBooleanTrue to
// avoid retagging the Phi.
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    BranchIfToBooleanTrue* node, Phi* phi, int input_index,
    const ProcessingState* state) {
  DCHECK_EQ(input_index, 0);

  switch (phi->value_representation()) {
    case ValueRepresentation::kInt32:
      node->OverwriteWith<BranchIfInt32ToBooleanTrue>();
      return ProcessResult::kContinue;

    case ValueRepresentation::kFloat64:
      node->OverwriteWith<BranchIfFloat64ToBooleanTrue>();
      return ProcessResult::kContinue;

    case ValueRepresentation::kHoleyFloat64:
      node->OverwriteWith<BranchIfHoleyFloat64ToBooleanTrue>();
      return ProcessResult::kContinue;

    case ValueRepresentation::kTagged:
      return ProcessResult::kContinue;

    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

// When a ToBoolean/ToBooleanLogicalNot has an untagged Int32/Float64 Phi as
// input, we convert it to a Int32ToBoolean/Float6ToBoolean to avoid retagging
// the Phi. Note that it's not only for performance but also has a correctness
// aspect: the CheckType of the ToBoolean could become wrong because of phi
// untagging because retagging Float64s can produce Smis due to
// canonicalization.
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    ToBoolean* node, Phi* phi, int input_index, const ProcessingState* state) {
  return UpdateNodePhiInputForToBoolean(node, phi, input_index,
                                        /*flip=*/false);
}
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    ToBooleanLogicalNot* node, Phi* phi, int input_index,
    const ProcessingState* state) {
  return UpdateNodePhiInputForToBoolean(node, phi, input_index,
                                        /*flip=*/true);
}

// When a BranchIfToBooleanTrue has an untagged Int32/Float64 Phi as input, we
// convert it to a BranchIfInt32ToBooleanTrue/BranchIfFloat6ToBooleanTrue to
// avoid retagging the Phi.
template <typename NodeT>
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInputForToBoolean(
    NodeT* node, Phi* phi, int input_index, bool flip) {
  static_assert(std::same_as<NodeT, ToBoolean> ||
                std::same_as<NodeT, ToBooleanLogicalNot>);
  DCHECK_EQ(input_index, 0);
  switch (phi->value_representation()) {
    case ValueRepresentation::kInt32:
      node->template OverwriteWith<Int32ToBoolean>(flip);
      return ProcessResult::kContinue;

    case ValueRepresentation::kFloat64:
      node->template OverwriteWith<Float64ToBoolean>(flip);
      return ProcessResult::kContinue;

    case ValueRepresentation::kHoleyFloat64: {
      // Note that the ToBoolean of the_hole is False, and
      // UnsafeHoleyFloat64ToFloat64(the_hole) produces NaN, whose ToBoolean is
      // also False.
      ValueNode* input =
          AddNewNodeNoInputConversion<UnsafeHoleyFloat64ToFloat64>(
              reducer_.current_block(), BasicBlockPosition::Start(), {phi});
      Float64ToBoolean* new_node =
          node->template OverwriteWith<Float64ToBoolean>(flip);
      new_node->change_input(0, input);
      return ProcessResult::kContinue;
    }

    case ValueRepresentation::kTagged:
      // The current phi isn't tagged, but it's possible for one of its input to
      // have been untagged and retagged to Smi instead of HeapObject. We thus
      // conservatively always set the CheckType of
      // ToBoolean/ToBooleanLogicalNot to CheckHeapObject here.
      node->set_check_type(CheckType::kCheckHeapObject);
      return ProcessResult::kContinue;

    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

ProcessResult MaglevPhiRepresentationSelector::UpdateUntaggingNodeInputs(
    ValueNode* node, const ProcessingState* state) {
  if (node->input(0).node()->Is<Phi>() &&
      node->input(0).node()->value_representation() !=
          ValueRepresentation::kTagged) {
    DCHECK_EQ(node->input_count(), 1);
    // This untagging conversion is outdated, since its input has been
    // untagged. Depending on the conversion, it might need to be replaced
    // by another untagged->untagged conversion, or it might need to be
    // removed altogether (or rather, replaced by an identity node).
    return UpdateUntaggingOfPhi(node->input(0).node()->Cast<Phi>(), node,
                                state);
  }
  return ProcessResult::kContinue;
}

ProcessResult MaglevPhiRepresentationSelector::UpdateNonUntaggingNodeInputs(
    NodeBase* node, const ProcessingState* state) {
  DCHECK(!IsUntagging(node->opcode()));
  for (int i = 0; i < node->input_count(); i++) {
    ValueNode* input = node->input(i).node();
    if (input->Is<Identity>()) {
      // Only bypass Identity here, not single-input Phis (UnwrapAliases): if
      // a single-input Phi was untagged, we must reach the Phi branch below
      // so UpdateNodePhiInput inserts the required retagging conversion.
      while (input->Is<Identity>()) {
        input = input->input(0).node();
      }
      node->change_input(i, input);
    } else if (Phi* phi = input->TryCast<Phi>()) {
      // If the input is a Phi and it was used without any untagging, then
      // we need to retag it (with some additional checks/changes for some
      // nodes, cf the overloads of UpdateNodePhiInput).
      ProcessResult result = UpdateNodePhiInput(node, phi, i, state);
      if (V8_UNLIKELY(result != ProcessResult::kContinue)) {
        return result;
      }
    }
  }
  return ProcessResult::kContinue;
}

// {node} was using {phi} without any untagging, which means that it was using
// {phi} as a tagged value, so, if we've untagged {phi}, we need to re-tag it
// for {node}.
ProcessResult MaglevPhiRepresentationSelector::UpdateNodePhiInput(
    NodeBase* node, Phi* phi, int input_index, const ProcessingState* state) {
  switch (node->opcode()) {
    case Opcode::kNumberToString:
      return UpdateNodePhiInput(node->Cast<NumberToString>(), phi, input_index,
                                state);
    case Opcode::kCheckSmi:
      return UpdateNodePhiInput(node->Cast<CheckSmi>(), phi, input_index,
                                state);
    case Opcode::kCheckNumber:
      return UpdateNodePhiInput(node->Cast<CheckNumber>(), phi, input_index,
                                state);
    case Opcode::kCheckedNumberOrOddballToUint8Clamped:
      return UpdateNodePhiInput(
          node->Cast<CheckedNumberOrOddballToUint8Clamped>(), phi, input_index,
          state);
    case Opcode::kAssumeType:
      return UpdateNodePhiInput(node->Cast<AssumeType>(), phi, input_index,
                                state);
    case Opcode::kBranchIfToBooleanTrue:
      return UpdateNodePhiInput(node->Cast<BranchIfToBooleanTrue>(), phi,
                                input_index, state);
    case Opcode::kToBoolean:
      return UpdateNodePhiInput(node->Cast<ToBoolean>(), phi, input_index,
                                state);
    case Opcode::kToBooleanLogicalNot:
      return UpdateNodePhiInput(node->Cast<ToBooleanLogicalNot>(), phi,
                                input_index, state);
    default:
      break;
  }
  if (node->is_conversion() || IsTruncatingToInt32(node->opcode())) {
    // {node} can't be an Untagging if we reached this point (because
    // UpdateNodePhiInput is not called on untagging nodes).
    DCHECK(!IsUntagging(node->opcode()));
    // So, {node} has to be a conversion that takes an input an untagged node,
    // and this input happens to be {phi}, which means that {node} is aware that
    // {phi} isn't tagged. This means that {node} was inserted during the
    // current phase. In this case, we don't do anything.
    DCHECK_NE(phi->value_representation(), ValueRepresentation::kTagged);
    // Since IsUntagging returns true for all Tagged->Int32 truncations, those
    // nodes will not reach this function. Furthermore, since the Phi is known
    // to be untagged (due to the prior DCHECK), and there are no Uint32 Phis,
    // any IsTruncatingToInt32 node that reaches here must be a Float64->Int32
    // or a HoleyFloat64->Int32 truncation.
    DCHECK_IMPLIES(IsTruncatingToInt32(node->opcode()),
                   phi->is_float64_or_holey_float64());
    DCHECK_NE(new_nodes_.find(node), new_nodes_.end());
  } else {
    node->change_input(input_index,
                       EnsurePhiTagged(phi, reducer_.current_block(),
                                       BasicBlockPosition::Start(), state));
  }
  return ProcessResult::kContinue;
}

namespace {
NumberConversionMode ModeForRetaggingKind(
    MaglevPhiRepresentationSelector::RetaggingKind kind) {
  switch (kind) {
    case MaglevPhiRepresentationSelector::RetaggingKind::kSmi:
      // If the RetaggingKind is kSmi, we should use a conversion that always
      // forces Smis rather than relying on one that could potentially
      // introduce a HeapNumber (like all of the conversions that have a
      // NumberConversionMode do).
      UNREACHABLE();
    case MaglevPhiRepresentationSelector::RetaggingKind::kHeapNumber:
      return NumberConversionMode::kForceHeapNumber;
    case MaglevPhiRepresentationSelector::RetaggingKind::kAnyNumber:
      return NumberConversionMode::kCanonicalizeSmi;
  }
}
}  // namespace

MaglevPhiRepresentationSelector::RetaggingKind
MaglevPhiRepresentationSelector::GetRetaggingKindForPhi(Phi* phi) {
  NodeType static_type = phi->type();
  if (NodeTypeIsSmi(static_type)) {
    return RetaggingKind::kSmi;
  } else if (!NodeTypeCanBe(static_type, NodeType::kSmi)) {
    return RetaggingKind::kHeapNumber;
  } else {
    return RetaggingKind::kAnyNumber;
  }
}

ValueNode* MaglevPhiRepresentationSelector::EnsurePhiTagged(
    Phi* phi, BasicBlock* block, BasicBlockPosition pos,
    const ProcessingState* state, std::optional<int> predecessor_index) {
  DCHECK_IMPLIES(state == nullptr, pos == BasicBlockPosition::End());

  if (phi->value_representation() == ValueRepresentation::kTagged) {
    return phi;
  }

  // Try to find an existing Tagged conversion for {phi} in {phi_taggings_}.
  if (HasKey(phi)) {
    Key key = GetKey(phi);
    if (predecessor_index.has_value()) {
      if (ValueNode* tagging = phi_taggings_.GetPredecessorValue(
              key, predecessor_index.value())) {
        return tagging;
      }
    } else {
      if (ValueNode* tagging = phi_taggings_.Get(key)) {
        return tagging;
      }
    }
  }

  // To preserve type safety and prevent storing HeapNumbers in Smi-typed slots,
  // we carefully select the canonicalization mode when retagging, so that we
  // produce exactly what the graph builder was expecting initially:
  //
  // 1. If the graph builder had Smi type recorded for this Phi at this point:
  //
  //   a. Either the Phi had Smi inputs. Since we preserve Sminess, this will
  //      still be true, and a Phi will Smi inputs is guaranteed to be in Smi
  //      range. Then, this function will emit an UnsafeSmiTagInt32, which will
  //      produce a Smi.
  //
  //   b. Or, we've seen either a CheckSmi or a CheckedSmiUntag earlier, which
  //      we'll have converted to CheckInt32IsSmi or CheckedSmiSizedInt32,
  //      which means that once again we're guaranteed that our Phi is in Smi
  //      range, and we'll call Int32ToNumber with kCanonicalizeSmi, which is
  //      guaranteed to produce a Smi (note that an optimization would be to
  //      use UnsafeSmiTagInt32 in that case as well, but that's future work).
  //      Note that for this case we're guaranteed that {force_heap_number}
  //      will be false: if a node's type didn't contain Smi, then the graph
  //      builder would have emitted an unconditional deopt rather than a Smi
  //      check.
  //
  // 2. If the graph builder had HeapNumber/HeapObject type for this Phi at this
  //    point:
  //
  //   a. Either the Phi had HeapNum/HeapObj inputs (if it got untagged it means
  //      HeapNumber rather than HeapObject). {force_heap_number} below will be
  //      true, and we'll pass kForceHeapNumber to all conversions.
  //
  //   b. Or, we've seen a CheckHeapObject earlier, except that we don't have
  //      any special rule for "UpdateNodePhiInput(CheckHeapObject" which means
  //      that we'll call EnsurePhiTagged on the input of the CheckHeapObject
  //      already, and that if this produed a Smi back then then the
  //      CheckHeapObject will have failed, but if it succeeded it means that it
  //      produced a HeapObject back then, and we're guaranteed to thus also
  //      produce a HeapNumber now.
  //      Note that this is also something that we could optimize: we could
  //      lower CheckHeapObject(Phi) to something that deopts (or not) without
  //      having to retag the Phi. However, the only reason to check for
  //      HeapObjectness should be to store an object into a HeapObject field,
  //      or at least because we require a Tagged version of the object, and
  //      given that Phi untagging doesn't insert redundant tagging thanks to
  //      the {phi_taggings_} SnapshotTable, optimizing CheckHeapObject would
  //      just mean that we emit the tagged conversion later, which doesn't
  //      really make anything better.
  //
  // 3. Or, the graph builder didn't care about Sminess/HeapObjectness of this
  //    Phi, and so we can retag the phi however we want here. If possible,
  //    we'll use kCanonicalizeSmi in that case.

  RetaggingKind kind = GetRetaggingKindForPhi(phi);

  // We didn't already Tag {phi} on the current path; creating this tagging now.
  ValueNode* tagged = nullptr;
  switch (phi->value_representation()) {
    case ValueRepresentation::kFloat64: {
      if (kind == RetaggingKind::kSmi) {
        tagged =
            AddNewNodeNoInputConversion<UnsafeSmiTagFloat64>(block, pos, {phi});
      } else {
        tagged = AddNewNodeNoInputConversion<Float64ToTagged>(
            block, pos, {phi}, ModeForRetaggingKind(kind));
      }
      break;
    }
    case ValueRepresentation::kHoleyFloat64: {
      if (kind == RetaggingKind::kSmi) {
        tagged = AddNewNodeNoInputConversion<UnsafeSmiTagHoleyFloat64>(
            block, pos, {phi});
      } else {
        tagged = AddNewNodeNoInputConversion<HoleyFloat64ToTagged>(
            block, pos, {phi}, ModeForRetaggingKind(kind));
      }
      break;
    }
    case ValueRepresentation::kInt32:
      if (kind == RetaggingKind::kSmi) {
        tagged =
            AddNewNodeNoInputConversion<UnsafeSmiTagInt32>(block, pos, {phi});
      } else {
        tagged = AddNewNodeNoInputConversion<Int32ToNumber>(
            block, pos, {phi}, ModeForRetaggingKind(kind));
      }
      break;
    case ValueRepresentation::kTagged:
      // Already handled at the begining of this function.
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      UNREACHABLE();
  }

  if (predecessor_index.has_value()) {
    // We inserted the new tagging node in a predecessor of the current block,
    // so we shouldn't update the snapshot table for the current block (and we
    // can't update it for the predecessor either since its snapshot is sealed).
    DCHECK_IMPLIES(block == reducer_.current_block(),
                   block->is_loop() && block->successors().size() == 1 &&
                       block->successors().at(0) == block);
    return tagged;
  }

  if (HasKey(phi)) {
    // The Key already existed, but wasn't set on the current path.
    phi_taggings_.Set(GetKey(phi), tagged);
  } else {
    // The Key didn't already exist, so we create it now.
    auto key = phi_taggings_.NewKey();
    SetKey(phi, key);
    phi_taggings_.Set(key, tagged);
  }
  return tagged;
}

void MaglevPhiRepresentationSelector::FixLoopPhisBackedge(BasicBlock* block) {
  // TODO(dmercadier): it would be interesting to compute a fix point for loop
  // phis, or at least to go over the loop header twice.
  if (!block->has_phi()) return;
  for (Phi* phi : *block->phis()) {
    int backedge_index = phi->backedge_index();
    ValueNode* backedge = phi->backedge();
    if (phi->value_representation() == ValueRepresentation::kTagged) {
      // If the backedge is a Phi that was untagged, but {phi} is tagged, then
      // we need to retag the backedge.

      // Identity nodes are used to replace outdated untagging nodes after a phi
      // has been untagged. Here, since the backedge was initially tagged, it
      // couldn't have been such an untagging node, so it shouldn't be an
      // Identity node now.
      DCHECK(!backedge->Is<Identity>());

      if (backedge->value_representation() != ValueRepresentation::kTagged) {
        // Since all Phi inputs are initially tagged, the fact that the backedge
        // is not tagged means that it's a Phi that we recently untagged.
        DCHECK(backedge->Is<Phi>());
        phi->change_input(
            backedge_index,
            EnsurePhiTagged(backedge->Cast<Phi>(), reducer_.current_block(),
                            BasicBlockPosition::End(), /*state*/ nullptr,
                            /*predecessor_index*/ std::nullopt));
      }
    } else {
      // If {phi} was untagged and its backedge became Identity, then we need to
      // unwrap it.
      DCHECK_NE(phi->value_representation(), ValueRepresentation::kTagged);
      if (backedge->Is<Identity>()) {
        // {backedge} should have the same representation as {phi}, although if
        // {phi} has HoleyFloat64 representation, the backedge is allowed to
        // have Float64 representation rather than HoleyFloat64.
        DCHECK((backedge->input(0).node()->value_representation() ==
                phi->value_representation()) ||
               (backedge->input(0).node()->value_representation() ==
                    ValueRepresentation::kFloat64 &&
                phi->value_representation() ==
                    ValueRepresentation::kHoleyFloat64));
        phi->change_input(backedge_index, backedge->input(0).node());
      }
    }
  }
}

template <typename NodeT, typename... Args>
NodeT* MaglevPhiRepresentationSelector::AddNewNodeNoInputConversion(
    BasicBlock* block, BasicBlockPosition pos,
    std::initializer_list<ValueNode*> inputs, Args&&... args) {
  NodeT* new_node;
  reducer_.SetNewNodePosition(pos);
  if (block == reducer_.current_block()) {
    new_node = reducer_.AddNewNodeNoInputConversion<NodeT>(
        inputs, std::forward<Args>(args)...);
  } else {
    DCHECK_EQ(pos, BasicBlockPosition::End());
    new_node = reducer_.AddUnbufferedNewNodeNoInputConversion<NodeT>(
        block, inputs, std::forward<Args>(args)...);
  }
#ifdef DEBUG
  new_nodes_.insert(new_node);
#endif
  return new_node;
}

void MaglevPhiRepresentationSelector::PreparePhiTaggings(
    BasicBlock* old_block, const BasicBlock* new_block) {
  // Sealing and saving current snapshot
  if (phi_taggings_.IsSealed()) {
    phi_taggings_.StartNewSnapshot();
    return;
  }
  snapshots_.emplace(old_block->id(), phi_taggings_.Seal());

  // Setting up new snapshot
  predecessors_.clear();

  bool is_eager_maglev = !graph_->compilation_info()->is_turbolev() &&
                         !v8_flags.maglev_non_eager_inlining;
  auto get_predecessor_snapshot = [&](BasicBlock* pred) {
    CHECK_NOT_NULL(pred);
    CHECK(!pred->is_dead());
    if (is_eager_maglev) {
      CHECK_LT(pred->id(), new_block->id());
    }
    CHECK(snapshots_.contains(pred->id()));
    return snapshots_.at(pred->id());
  };

  if (!new_block->is_merge_block()) {
    // A single predecessor, no merge required, we just reuse its snapshot.
    predecessors_.push_back(get_predecessor_snapshot(new_block->predecessor()));
  } else if (new_block->is_loop()) {
    if (!new_block->state()->is_resumable_loop()) {
      // Non-resumable loops have a single forward edge that dominates the loop;
      // we can thus just use it as the initial snapshot for the loop.
      DCHECK_EQ(new_block->predecessor_count(), 2);
      constexpr int kForwardPredecessorIndex = 0;
      predecessors_.push_back(get_predecessor_snapshot(
          new_block->predecessor_at(kForwardPredecessorIndex)));
    } else {
      // ... while resumable loops can be entered without going through the
      // header. In that case we don't even attempt to reuse taggings from the
      // predecessors and just start fresh. We're thus leaving {predecessors_}
      // empty here.
      DCHECK(predecessors_.empty());
    }
  } else {
    // A regular merge, we'll create Phis for Keys that have a value in all
    // predecessors.
    for (int i = 0; i < new_block->predecessor_count(); i++) {
      predecessors_.push_back(
          get_predecessor_snapshot(new_block->predecessor_at(i)));
    }
  }

  auto merge_taggings =
      [&](Key key, base::Vector<ValueNode* const> predecessors) -> ValueNode* {
    for (ValueNode* node : predecessors) {
      if (node == nullptr) {
        // There is a predecessor that doesn't have this Tagging, so we'll
        // return nullptr, and if we need it in the future, we'll have to
        // recreate it. An alternative would be to eagerly insert this Tagging
        // in all of the other predecesors, but it's possible that it's not used
        // anymore or not on all future path, so this could also introduce
        // unnecessary tagging.
        return static_cast<Phi*>(nullptr);
      }
    }

    // Only non-loop merge blocks should require Phis.
    DCHECK(new_block->is_merge_block());
    DCHECK(!new_block->is_loop());
    DCHECK_EQ(new_block->predecessor_count(), predecessors.size());

    // We create a Phi to merge all of the existing taggings.
    int predecessor_count = new_block->predecessor_count();
    Phi* phi = Node::New<Phi>(zone(), predecessor_count, new_block->state(),
                              interpreter::Register());
    for (int i = 0; i < predecessor_count; i++) {
      phi->set_input(i, predecessors[i]);
    }
    if (reducer_.has_graph_labeller()) reducer_.RegisterNode(phi);
    new_block->AddPhi(phi);

    return phi;
  };

  phi_taggings_.StartNewSnapshot(base::VectorOf(predecessors_), merge_taggings);
}

ProcessResult MaglevPhiRepresentationSelector::EmitUnconditionalDeopt(
    NodeBase* node, DeoptimizeReason reason) {
  eager_deopt_frame_ = &node->eager_deopt_info()->top_frame();
  ReduceResult result = reducer_.EmitUnconditionalDeopt(reason);
  CHECK(result.IsDoneWithAbort());
  return ProcessResult::kTruncateBlock;
}

bool MaglevPhiRepresentationSelector::ShouldSkipUntagging(Phi* phi) {
  if (V8_UNLIKELY(v8_flags.maglev_untagged_phis_bisect_limit >= 0)) {
    static std::atomic<int> counter{0};
    int current = counter++;
    if (current >= v8_flags.maglev_untagged_phis_bisect_limit) {
      TRACE_UNTAGGING("[maglev-phi-untag-bisect] SKIPPING Untagging Phi #"
                      << current << " (owner: " << phi->owner().ToString()
                      << ") in function "
                      << graph_->compilation_info()->function_name());
      return true;
    }
  }
  return false;
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8
