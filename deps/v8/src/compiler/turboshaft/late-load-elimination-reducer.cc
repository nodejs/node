// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/late-load-elimination-reducer.h"

#include "src/compiler/backend/instruction.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/turboshaft/operation-matcher.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/objects/code-inl.h"

namespace v8::internal::compiler::turboshaft {

#ifdef DEBUG
#define TRACE(x)                                    \
  do {                                              \
    if (v8_flags.turboshaft_trace_load_elimination) \
      StdoutStream() << x << std::endl;             \
  } while (false)
#else
#define TRACE(x)
#endif

std::ostream& operator<<(std::ostream& os, const MemoryAddress& mem) {
  return os << "MemoryAddress{base=" << mem.base << ", index=" << mem.index
            << ", offset=" << mem.offset << ", elem_size_log2="
            << static_cast<uint32_t>(mem.element_size_log2)
            << ", repr=" << mem.representation << "}";
}

void LateLoadEliminationAnalyzer::Run() {
  TRACE("LateLoadElimination: Starting analysis");
  LoopFinder loop_finder(phase_zone_, &graph_, LoopFinder::Config{});
  AnalyzerIterator iterator(phase_zone_, graph_, loop_finder);

  bool compute_start_snapshot = true;
  while (iterator.HasNext()) {
    const Block* block = iterator.Next();

    ProcessBlock(*block, compute_start_snapshot);
    compute_start_snapshot = true;

    // Consider re-processing for loops.
    if (const GotoOp* last = block->LastOperation(graph_).TryCast<GotoOp>()) {
      if (last->destination->IsLoop() &&
          last->destination->LastPredecessor() == block) {
        TRACE("> Considering reprocessing loop header " << last->destination);
        const Block* loop_header = last->destination;
        // {block} is the backedge of a loop. We recompute the loop header's
        // initial snapshots, and if they differ from its original snapshot,
        // then we revisit the loop.
        if (BeginBlock<true>(loop_header)) {
          TRACE(">> Will need to revisit loop");
          // We set the snapshot of the loop's 1st predecessor to the newly
          // computed snapshot. It's not quite correct, but this predecessor
          // is guaranteed to end with a Goto, and we are now visiting the
          // loop, which means that we don't really care about this
          // predecessor anymore.
          // The reason for saving this snapshot is to prevent infinite
          // looping, since the next time we reach this point, the backedge
          // snapshot could still invalidate things from the forward edge
          // snapshot. By restricting the forward edge snapshot, we prevent
          // this.
          const Block* loop_1st_pred =
              loop_header->LastPredecessor()->NeighboringPredecessor();
          FinishBlock(loop_1st_pred);
          // And we start a new fresh snapshot from this predecessor.
          auto pred_snapshots =
              block_to_snapshot_mapping_[loop_1st_pred->index()];
          non_aliasing_objects_.StartNewSnapshot(
              pred_snapshots->alias_snapshot);
          object_maps_.StartNewSnapshot(pred_snapshots->maps_snapshot);
          memory_.StartNewSnapshot(pred_snapshots->memory_snapshot);

          iterator.MarkLoopForRevisit();
          compute_start_snapshot = false;
        } else {
          TRACE(">> No need to revisit loop");
          SealAndDiscard();
        }
      }
    }
  }

  FixedOpIndexSidetable<SaturatedUint8> total_use_counts(graph_.op_id_count(),
                                                         phase_zone_, &graph_);
  // Incorpoare load elimination decisions into int32-truncation data.
  for (auto it = int32_truncated_loads_.begin();
       it != int32_truncated_loads_.end();) {
    OpIndex load_idx = it->first;
    auto& truncations = it->second;
    Replacement replacement = GetReplacement(load_idx);
    // We distinguish a few different cases.
    if (!replacement.IsLoadElimination()) {
      // Case 1: This load is not going to be eliminated.
      total_use_counts[load_idx] += graph_.Get(load_idx).saturated_use_count;
      // Check if all uses we know so far, are all truncating uses.
      if (total_use_counts[load_idx].IsSaturated() ||
          total_use_counts[load_idx].GetUnsaturated() > truncations.size()) {
        // We do know that we cannot int32-truncate this load, so eliminate
        // it from the candidates.
        int32_truncated_loads_.erase(it++);
        continue;
      }
      // Otherwise, keep this candidate.
      ++it;
      continue;
    } else {
      OpIndex replaced_by_idx = replacement.replacement();
      const Operation& replaced_by = graph_.Get(replaced_by_idx);
      if (!replaced_by.Is<LoadOp>()) {
        // Case 2: This load is replaced by a non-load (e.g. by the value
        // stored that the load would read). This load cannot be truncated
        // (because we are not going to have a load anymore), so eliminate it
        // from the candidates.
        int32_truncated_loads_.erase(it++);
        continue;
      } else {
        // Case 3: This load is replaced by another load, so the truncating
        // and the total uses have to be merged into the replacing use.
        auto it2 = int32_truncated_loads_.find(replaced_by_idx);
        if (it2 == int32_truncated_loads_.end()) {
          // Case 3a: The replacing load is not tracked, so we assume it has
          // non-truncating uses, so we can also ignore this load.
          int32_truncated_loads_.erase(it++);
          continue;
        } else {
          // Case 3b: The replacing load might have be a candidate for int32
          // truncation, we merge the information into that load.
          total_use_counts[replaced_by_idx] +=
              graph_.Get(load_idx).saturated_use_count;
          it2->second.insert(truncations.begin(), truncations.end());
          int32_truncated_loads_.erase(it++);
          continue;
        }
      }
    }
  }

  // We have prepared everything and now extract the necessary replacement
  // information.
  for (const auto& [load_idx, int32_truncations] : int32_truncated_loads_) {
    if (int32_truncations.empty()) continue;
    if (total_use_counts[load_idx].Is(
            static_cast<int>(int32_truncations.size()))) {
      // All uses of this load are int32-truncating loads, so we replace them.
      DCHECK(GetReplacement(load_idx).IsNone() ||
             GetReplacement(load_idx).IsTaggedLoadToInt32Load());
      for (const auto [change_idx, bitcast_idx] : int32_truncations) {
        replacements_[change_idx] =
            Replacement::Int32TruncationElimination(load_idx);
        replacements_[bitcast_idx] = Replacement::TaggedBitcastElimination();
        replacements_[load_idx] = Replacement::TaggedLoadToInt32Load();
      }
    }
  }
}

void LateLoadEliminationAnalyzer::ProcessBlock(const Block& block,
                                               bool compute_start_snapshot) {
  TRACE("> ProcessBlock(" << block.index() << ")");
  if (compute_start_snapshot) {
    BeginBlock(&block);
  }
  if (block.IsLoop() && BackedgeHasSnapshot(block)) {
    // Update the associated snapshot for the forward edge with the merged
    // snapshot information from the forward- and backward edge.
    // This will make sure that when evaluating whether a loop needs to be
    // revisited, the inner loop compares the merged state with the backedge
    // preventing us from exponential revisits for loops where the backedge
    // invalidates loads which are eliminatable on the forward edge.
    StoreLoopSnapshotInForwardPredecessor(block);
  }

  for (OpIndex op_idx : graph_.OperationIndices(block)) {
    Operation& op = graph_.Get(op_idx);
    if (ShouldSkipOptimizationStep()) continue;
    if (ShouldSkipOperation(op)) continue;
    switch (op.opcode) {
#if V8_ENABLE_SANDBOX
      case Opcode::kLoadTrustedPointer:
        if (v8_flags.turboshaft_trusted_load_elimination) {
          ProcessTrustedLoad(op_idx, op.Cast<LoadTrustedPointerOp>());
        }
        break;
#endif
      case Opcode::kLoad:
        // Eliminate load or update state
        ProcessLoad(op_idx, op.Cast<LoadOp>());
        break;
      case Opcode::kStore:
        // Update state (+ maybe invalidate aliases)
        ProcessStore(op_idx, op.Cast<StoreOp>());
        break;
      case Opcode::kAllocate:
        // Create new non-alias
        ProcessAllocate(op_idx, op.Cast<AllocateOp>());
        break;
      case Opcode::kCall:
        // Invalidate state (+ maybe invalidate aliases)
        ProcessCall(op_idx, op.Cast<CallOp>());
        break;
      case Opcode::kAssumeMap:
        // Update known maps
        ProcessAssumeMap(op_idx, op.Cast<AssumeMapOp>());
        break;
      case Opcode::kChange:
        // Check for tagged -> word32 load replacement
        ProcessChange(op_idx, op.Cast<ChangeOp>());
        break;

      case Opcode::kWordBinop:
        // A WordBinop should never invalidate aliases (since the only time when
        // it should take a non-aliasing object as input is for Smi checks).
        DcheckWordBinop(op_idx, op.Cast<WordBinopOp>());
        break;

      case Opcode::kFrameState:
      case Opcode::kDeoptimizeIf:
      case Opcode::kComparison:
      case Opcode::kCheckMaglevType:
#ifdef V8_ENABLE_WEBASSEMBLY
      case Opcode::kTrapIf:
      case Opcode::kWasmTrap:
#endif
        // We explicitly break for these opcodes so that we don't call
        // InvalidateAllNonAliasingInputs on their inputs, since they don't
        // really create aliases. (and also, they don't write so it's
        // fine to break)
        DCHECK(!op.Effects().can_write());
        break;

      case Opcode::kDeoptimize:
      case Opcode::kReturn:
        // We explicitly break for these opcodes so that we don't call
        // InvalidateAllNonAliasingInputs on their inputs, since they are block
        // terminators without successors, meaning that it's not useful for the
        // rest of the analysis to invalidate anything here.
        DCHECK(op.IsBlockTerminator() && SuccessorBlocks(op).empty());
        break;

      case Opcode::kAtomicRMW:
        ProcessAtomicRMW(op_idx, op.Cast<AtomicRMWOp>());
        break;
      case Opcode::kAtomicWord32Pair:
      case Opcode::kMemoryBarrier:
#if V8_ENABLE_WEBASSEMBLY
        if (v8_flags.wasm_shared) {
          TRACE(">> AtomicWord32Pair/MemoryBarrier, invalidating whole memory");
          memory_.InvalidateEverything();
        }
#endif  // V8_ENABLE_WEBASSEMBLY
        break;

      case Opcode::kCatchBlockBegin:
        ProcessCatchBlockBegin(op_idx);
        break;
      case Opcode::kRetain:
      case Opcode::kDidntThrow:
      case Opcode::kCheckException:
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
      case Opcode::kSwitchSandboxMode:
#endif
      case Opcode::kParameter:
      case Opcode::kDebugBreak:
      case Opcode::kJSStackCheck:
#ifdef V8_ENABLE_WEBASSEMBLY
      case Opcode::kWasmStackCheck:
      case Opcode::kSimd128LaneMemory:
      case Opcode::kGlobalSet:
      case Opcode::kArraySet:
      case Opcode::kStructSet:
      case Opcode::kSetStackPointer:
      case Opcode::kMemoryCopy:
      case Opcode::kMemoryFill:
      case Opcode::kWasmIncCoverageCounter:
#endif  // V8_ENABLE_WEBASSEMBLY
        // We explicitly break for those operations that have can_write effects
        // but don't actually write, or cannot interfere with load elimination.
        break;

      default:
        // Operations that `can_write` should invalidate the state. All such
        // operations should be already handled above, which means that we don't
        // need a `if (can_write) { Invalidate(); }` here.
        CHECK(!op.Effects().can_write());

        // Even if the operation doesn't write, it could create an alias to its
        // input by returning it. This happens for instance in Phis and in
        // Change (although ChangeOp is already handled earlier by calling
        // ProcessChange). We are conservative here by calling
        // InvalidateAllNonAliasingInputs for all operations even though only
        // few can actually create aliases to fresh allocations, the reason
        // being that missing such a case would be a security issue, and it
        // should be rare for fresh allocations to be used outside of
        // Call/Store/Load/Change anyways.
        TRACE("> Process other op (id=" << op_idx << ")");
        InvalidateAllNonAliasingInputs(op);

        break;
    }
    if (op.Effects().can_allocate) {
      // String maps can be invalidated by the GC.
      memory_.InvalidatePotentialLoadedStringMaps();
      WipeStringMaps();
    }
  }

  FinishBlock(&block);
}

namespace {

// Returns true if replacing a Load with a RegisterRepresentation
// {expected_reg_rep} and MemoryRepresentation of {expected_loaded_repr} with an
// operation with RegisterRepresentation {actual} is valid. For instance,
// replacing an operation that returns a Float64 by one that returns a Word64 is
// not valid. Similarly, replacing a Tagged with an untagged value is probably
// not valid because of the GC.
bool RepIsCompatible(RegisterRepresentation actual,
                     RegisterRepresentation expected_reg_repr,
                     MemoryRepresentation expected_loaded_repr) {
  if (expected_loaded_repr.SizeInBytes() !=
      MemoryRepresentation::FromRegisterRepresentation(actual, true)
          .SizeInBytes()) {
    // The replacement was truncated when being stored or should be truncated
    // (or sign-extended) during the load. Since we don't have enough
    // truncations operators in Turboshaft (eg, we don't have Int32 to Int8
    // truncation), we just prevent load elimination in this case.

    // TODO(dmercadier): add more truncations operators to Turboshaft, and
    // insert the correct truncation when there is a mismatch between
    // {expected_loaded_repr} and {actual}.

    return false;
  }

  // Ideally, this should be a DCHECK, since MemoryRepresentation is part of
  // MemoryAddress, and compatible MemoryRepresentations imply compatible
  // RegisterRerpesentations. However, Turbofan sometimes creates an
  // Int64Constant/Int32Constant to represent a Smi, and then stores it with
  // Tagged MemoryRepresentation; thus we reach this point with incompatible
  // RegisterRepresentations.
  // TODO(manoskouk): Make this into a DCHECK in ProcessLoad when possible.
  return expected_reg_repr == actual;
}

}  // namespace

void LateLoadEliminationAnalyzer::ProcessLoad(OpIndex op_idx,
                                              const LoadOp& load) {
  TRACE("> ProcessLoad(" << op_idx << ")");

#if V8_ENABLE_WEBASSEMBLY
  if (load.kind.is_atomic() && v8_flags.wasm_shared) {
    // We are not allowed to move a memory access backwards past a seq_cst load.
    // This means that we have to invalidate everything.
    // TODO(manoskouk): Find a way to eliminate atomic-to-atomic and maybe
    // atomic-to-non-atomic loads.
    TRACE(">> Atomic load, invalidating all memory");
    memory_.InvalidateEverything();
    return;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  if (!load.kind.load_eliminable ||
      load.gc_reordering == GCReordering::kDisallowed) {
    // We don't optimize Loads/Stores to addresses that could be accessed
    // non-canonically or mutated across GC safepoints.
    TRACE(">> Not load-eliminable or GC reordering disallowed; skipping");
    return;
  }

  if (load.kind.is_atomic()) {
    // Atomic loads cannot be eliminated away, but potential concurrency
    // invalidates known stored values.
    TRACE(">> Atomic load, invalidating related memory");
    memory_.Invalidate(load.base(), load.index(), load.offset);
    return;
  }

  // We need to insert the load into the truncation mapping as a key, because
  // all loads need to be revisited during processing.
  int32_truncated_loads_[op_idx];

  if (MemorySlotValue existing = memory_.Find(load); existing.valid()) {
    const Operation& replacement = graph_.Get(existing.value());
    DCHECK_EQ(replacement.outputs_rep().size(), 1);
    DCHECK_EQ(load.outputs_rep().size(), 1);
    TRACE(">> Found potential replacement at offset " << existing.value());
    if (RepIsCompatible(replacement.outputs_rep()[0], load.outputs_rep()[0],
                        load.loaded_rep)) {
      TRACE(">>> Confirming replacement");
      if (load.kind.is_immutable && !existing.is_immutable()) {
        // Promote a live mutable entry (e.g. from an initializing store) to
        // immutable in the current snapshot so it survives subsequent calls.
        memory_.Insert(load, existing.value());
      }
      replacements_[op_idx] = Replacement::LoadElimination(existing.value());
      return;
    } else {
      TRACE(">>> Replacement has wrong representation: "
            << replacement.outputs_rep()[0] << " instead of "
            << load.outputs_rep()[0]);
    }
  }
  // Reset the replacement of {op_idx} to Invalid, in case a previous visit of a
  // loop has set it to something else.
  replacements_[op_idx] = Replacement::None();

  // TODO(dmercadier): if we precisely track maps, then we could know from the
  // map what we are loading in some cases. For instance, if the elements_kind
  // of the map is *_DOUBLE_ELEMENTS, then a load at offset
  // JSObject::kElementsOffset always load a FixedDoubleArray, with map
  // fixed_double_array_map.

  if (const ConstantOp* base = graph_.Get(load.base()).TryCast<ConstantOp>();
      base != nullptr && base->kind == ConstantOp::Kind::kExternal) {
    // External constants can be written by other threads, so we don't
    // load-eliminate them, in order to always reload them.
    TRACE(">> Ignoring load from External constant");
    return;
  }

  memory_.Insert(load, op_idx);
}

#if V8_ENABLE_SANDBOX
void LateLoadEliminationAnalyzer::ProcessTrustedLoad(
    OpIndex op_idx, const LoadTrustedPointerOp& load) {
  TRACE("> ProcessTrustedLoad(" << op_idx << ")");

  // We need to insert the load into the truncation mapping as a key, because
  // all loads need to be revisited during processing.
  int32_truncated_loads_[op_idx];

  if (MemorySlotValue existing = memory_.Find(load); existing.valid()) {
    const Operation& replacement = graph_.Get(existing.value());
    USE(replacement);
    // All trusted loads have the same representation and they can't alias with
    // any other loads.
    DCHECK(replacement.Is<LoadTrustedPointerOp>());
    DCHECK_EQ(replacement.outputs_rep(), load.outputs_rep());
    TRACE(">> Found replacement at offset " << existing.value());
    if (load.kind.is_immutable && !existing.is_immutable()) {
      memory_.Insert(load, existing.value());
    }
    replacements_[op_idx] = Replacement::LoadElimination(existing.value());
    return;
  }
  // Reset the replacement of {op_idx} to Invalid, in case a previous visit of a
  // loop has set it to something else.
  replacements_[op_idx] = Replacement::None();

  memory_.Insert(load, op_idx);
}
#endif

void LateLoadEliminationAnalyzer::ProcessStore(OpIndex op_idx,
                                               const StoreOp& store) {
  TRACE("> ProcessStore(" << op_idx << ")");

#if V8_ENABLE_WEBASSEMBLY
  if (store.memory_order().has_value() && v8_flags.wasm_shared) {
    // The conservative approach (easier to implement, but eliminates less): we
    // need to invalidate all addresses that could be loaded afterwards with a
    // SeqCst Load.
    memory_.InvalidateEverything();

    // TODO(manoskouk): The optimized approach (harder to implement, but
    // eliminates more): We need to add a field allow_seq_cst_replacement to
    // keys. We set this field to true in the beginning.  Only if this field is
    // true should a seq_cst load be eliminated. The DisallowSeqCstReplacement
    // should iterate all valid keys, and set their allow_seq_cst_replacement
    // bit to false.

    // Updating aliases if the value stored was known as non-aliasing.
    InvalidateIfAlias(store.value());
    return;
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  // If we have a raw base and we allow those to be inner pointers, we can
  // overwrite arbitrary values and need to invalidate anything that is
  // potentially aliasing.
  const bool invalidate_maybe_aliasing =
      !store.kind.tagged_base &&
      raw_base_assumption_ == RawBaseAssumption::kMaybeInnerPointer;

  if (invalidate_maybe_aliasing) {
    TRACE(
        ">> Raw base or maybe inner pointer ==> Invalidating whole "
        "maybe-aliasing memory");
    memory_.InvalidateMaybeAliasing(store.base());
  }

  if (!store.kind.load_eliminable) {
    // We don't optimize Loads/Stores to addresses that could be accessed
    // non-canonically.
    TRACE(">> Not load-eliminable; skipping");
    return;
  }

  // Updating the known stored values.
  if (!invalidate_maybe_aliasing) memory_.Invalidate(store);
  memory_.Insert(store);

  // Updating aliases if the value stored was known as non-aliasing.
  OpIndex value = store.value();
  if (non_aliasing_objects_.HasKeyFor(value)) {
    TRACE(">> Invalidate non-alias for value=" << value);
    non_aliasing_objects_.Set(value, false);
  }

  // If we just stored a map, invalidate all potentially-aliasing object_maps_.
  if (store.offset == offsetof(HeapObject, map_) && !store.index().valid()) {
    OpIndex base = memory_.ResolveBase(store.base());
    if (non_aliasing_objects_.Get(base)) {
      if (auto key = object_maps_.TryGetKeyFor(base)) {
        object_maps_.Set(*key, MapMaskAndOr{});
      }
    } else {
      // TODO(dmercadier): can we only do this for objects that are potentially
      // aliasing with the `base` (based on their maps and the maps of `base`)?
      // Also, it might be worth to record a new map if this is actually a map
      // store.
      // TODO(dmercadier): do this only if `value` is a Constant with kind
      // kHeapObject, since all map stores should store a known constant maps.
      TRACE(">> Wiping all maps\n");
      WipeAllMaps();
    }
  }
}

void LateLoadEliminationAnalyzer::WipeAllMaps() {
  for (auto it : object_maps_) {
    object_maps_.Set(it.second, MapMaskAndOr{});
  }
}

void LateLoadEliminationAnalyzer::WipeStringMaps() {
  // TODO(dmercadier): Avoid visiting all entries in {object_maps_} by turning
  // it into a ChangeTrackingSnapshotTable that records entries whose maps may
  // be String maps in a separate set.
  for (auto it : object_maps_) {
    MapMaskAndOr maps = object_maps_.Get(it.second);
    if (!maps.is_empty() && maps.could_be_string()) {
      object_maps_.Set(it.second, MapMaskAndOr{});
    }
  }
}

void LateLoadEliminationAnalyzer::ProcessAtomicRMW(OpIndex op_idx,
                                                   const AtomicRMWOp& store) {
#if V8_ENABLE_WEBASSEMBLY
  TRACE("> ProcessAtomicRMW(" << op_idx << ")");
  if (!v8_flags.wasm_shared) {
    if (store.base_rep == RegisterRepresentation::WordPtr()) {
      TRACE(">> Skipping operation on linear memory");
      return;
    }
    TRACE(">> Invalidating whole maybe-aliasing memory");
    memory_.InvalidateMaybeAliasing(store.base());
    return;
  }
  // We need to invalidate all memory here, because we cannot eliminate loads
  // over a RMW operation, whether for tagged objects or linear memory.
  // TODO(manoskouk): Can we fine-grain this?
  TRACE(">> Invalidating whole memory");
  memory_.InvalidateEverything();

  // Updating aliases if the value stored was known as non-aliasing.
  InvalidateIfAlias(store.value());
#endif
}

// Since we only loosely keep track of what can or can't alias, we assume that
// anything that was guaranteed to not alias with anything (because it's in
// {non_aliasing_objects_}) can alias with anything when coming back from the
// call if it was an argument of the call.
void LateLoadEliminationAnalyzer::ProcessCall(OpIndex op_idx,
                                              const CallOp& op) {
  TRACE("> ProcessCall(" << op_idx << ")");
  const Operation& callee = graph_.Get(op.callee());
#ifdef DEBUG
  if (const ConstantOp* external_constant =
          callee.template TryCast<Opmask::kExternalConstant>()) {
    if (external_constant->external_reference() ==
        ExternalReference::check_object_type()) {
      return;
    }
  }
#endif

  // Some builtins create fresh non-aliasing objects.
  auto builtin_id = TryGetBuiltinId(callee.TryCast<ConstantOp>(), broker_);
  if (builtin_id) {
    switch (*builtin_id) {
      case Builtin::kCreateShallowObjectLiteral:
        non_aliasing_objects_.Set(op_idx, true);
        break;
      default:
        break;
    }
  }

  InvalidateAllNonAliasingInputs(op);

  // Keep in mind that "can_write" really means "can write to already allocated
  // memory" and excludes writes to memory that the call itself allocates.
  // Hence, InvalidateAllNonAliasingInputs must be called before this can_write
  // bailout, to account for the fact that some builtins may create fresh
  // objects that copy their inputs, thus creating aliases.
  if (!op.Effects().can_write()) {
    TRACE(">> Call doesn't write, skipping");
    return;
  }

  // The call could modify arbitrary memory, so we invalidate every
  // potentially-aliasing object.
  memory_.InvalidateMaybeAliasing();

  // This call could transition objects, thus invalidating their maps.
  // TODO(dmercadier): we should only wipe unstable maps here, except that we
  // don't know which maps are stable or not because we compact maps in
  // MapMaskAndOr. I'm really not sure how much benefits this MapMaskAndOr
  // structure brings, so we could instead consider to record exact maps, in
  // which case we'd be able to only invalidate unstable ones.
  WipeAllMaps();
}

// The only time an Allocate should flow into a WordBinop is for Smi checks
// (which, by the way, should be removed by MachineOptimizationReducer (since
// Allocate never returns a Smi), but there is no guarantee that this happens
// before load elimination). So, there is no need to invalidate non-aliases, and
// we just DCHECK in this function that indeed, nothing else than a Smi check
// happens on non-aliasing objects.
void LateLoadEliminationAnalyzer::DcheckWordBinop(OpIndex op_idx,
                                                  const WordBinopOp& binop) {
#ifdef DEBUG
  auto check = [&](V<Word> left, V<Word> right) {
    if (auto key = non_aliasing_objects_.TryGetKeyFor(left);
        key.has_value() && non_aliasing_objects_.Get(*key)) {
      int64_t cst;
      DCHECK_EQ(binop.kind, WordBinopOp::Kind::kBitwiseAnd);
      DCHECK(OperationMatcher(graph_).MatchSignedIntegralConstant(right, &cst));
      DCHECK_EQ(cst, kSmiTagMask);
    }
  };
  check(binop.left(), binop.right());
  check(binop.right(), binop.left());
#endif
}

void LateLoadEliminationAnalyzer::InvalidateAllNonAliasingInputs(
    const Operation& op) {
  TRACE(">> InvalidateAllNonAliasingInputs for " << op);
  for (OpIndex input : op.inputs()) {
    InvalidateIfAlias(input);
  }
}

void LateLoadEliminationAnalyzer::InvalidateIfAlias(OpIndex op_idx) {
  if (auto key = non_aliasing_objects_.TryGetKeyFor(op_idx);
      key.has_value() && non_aliasing_objects_.Get(*key)) {
    // An known non-aliasing object was passed as input to the Call; the Call
    // could create aliases, so we have to consider going forward that this
    // object could actually have aliases.
    TRACE(">> InvalidateIfAlias: invalidating for id=" << op_idx);
    non_aliasing_objects_.Set(*key, false);
  }
  if (const FrameStateOp* frame_state =
          graph_.Get(op_idx).TryCast<FrameStateOp>()) {
    TRACE(
        ">> InvalidateIfAlias: recursively invalidating for FrameState inputs "
        "(FrameState id="
        << op_idx << ")");
    // We also mark the arguments of FrameState passed on to calls as
    // potentially-aliasing, because they could be accessed by the caller with a
    // function_name.arguments[index].
    // TODO(dmercadier): this is more conservative that we'd like, since only a
    // few functions use .arguments. Using a native-context-specific protector
    // for .arguments might allow to avoid invalidating frame states' content.
    // Actually, FrameStates should know if they are inlined or not, and they
    // should know what their inputs are (ie, locals, parameters, etc.). So, we
    // should be able to inspect FrameStates and invalidate only Parameters.
    for (OpIndex input : frame_state->inputs()) {
      InvalidateIfAlias(input);
    }
  }
}

void LateLoadEliminationAnalyzer::ProcessAllocate(OpIndex op_idx,
                                                  const AllocateOp&) {
  TRACE("> ProcessAllocate(" << op_idx << ") ==> Fresh non-aliasing object");
  non_aliasing_objects_.Set(op_idx, true);
}

void LateLoadEliminationAnalyzer::ProcessAssumeMap(
    OpIndex op_idx, const AssumeMapOp& assume_map) {
  TRACE("> ProcessAssumeMap(" << op_idx << ")");
  OpIndex object = memory_.ResolveBase(assume_map.heap_object());
  object_maps_.Set(object, CombineMinMax(object_maps_.Get(object),
                                         ComputeMinMaxHash(assume_map.maps)));
}

void LateLoadEliminationAnalyzer::ProcessCatchBlockBegin(OpIndex op_idx) {
  TRACE("> ProcessCatchBlockBegin(" << op_idx << ")");
  switch (data_->pipeline_kind()) {
    case TurboshaftPipelineKind::kCSA:
    case TurboshaftPipelineKind::kTSABuiltin:
    case TurboshaftPipelineKind::kJSToWasm:
      // Builtin and JS-to-Wasm wrapper frames cannot lazy-deoptimize, so if a
      // throwing op without `can_write()` (e.g. `StringAdd_NoMapCheck` in TSA)
      // pauses in `Debug::OnException`, arbitrary JS can mutate heap memory
      // before unwinding enters the catch block. (`object_maps_` is empty in
      // builtin/wrapper pipelines; call `WipeAllMaps()` here if that changes.)
      DCHECK(object_maps_.empty());
      memory_.InvalidateMaybeAliasing();
      break;
    case TurboshaftPipelineKind::kJS:
    case TurboshaftPipelineKind::kWasm:
      // For JS/Wasm, throwing ops handle their own side effects, and
      // Debug::OnException lazy-deoptimizes optimized JS frames / skips
      // pausing on optimized Wasm frames. CatchBlockBeginOp has `can_allocate`,
      // so string maps are still invalidated in `ProcessBlock`.
      break;
  }
}

bool IsInt32TruncatedLoadPattern(const Graph& graph, OpIndex change_idx,
                                 const ChangeOp& change, OpIndex* bitcast_idx,
                                 OpIndex* load_idx) {
  DCHECK_EQ(change_idx, graph.Index(change));

  if (!change.Is<Opmask::kTruncateWord64ToWord32>()) return false;
  const TaggedBitcastOp* bitcast =
      graph.Get(change.input())
          .TryCast<Opmask::kBitcastTaggedToWordPtrForTagAndSmiBits>();
  if (bitcast == nullptr) return false;
  // We require that the bitcast has no other uses. This could be slightly
  // generalized by allowing multiple int32-truncating uses, but that is more
  // expensive to detect and it is very unlikely that we ever see such a case
  // (e.g. because of GVN).
  if (!bitcast->saturated_use_count.Is(1)) return false;
  const LoadOp* load = graph.Get(bitcast->input()).TryCast<LoadOp>();
  if (load == nullptr) return false;
  if (load->loaded_rep.SizeInBytesLog2() !=
      MemoryRepresentation::Int32().SizeInBytesLog2()) {
    return false;
  }
  if (bitcast_idx) *bitcast_idx = change.input();
  if (load_idx) *load_idx = bitcast->input();
  return true;
}

void LateLoadEliminationAnalyzer::ProcessChange(OpIndex op_idx,
                                                const ChangeOp& change) {
  TRACE("> ProcessChange(" << op_idx << ")");
  // We look for this special case:
  // TruncateWord64ToWord32(BitcastTaggedToWordPtrForTagAndSmiBits(Load(x))) =>
  // Load(x)
  // where the new Load uses Int32 rather than the tagged representation.
  OpIndex bitcast_idx, load_idx;
  if (IsInt32TruncatedLoadPattern(graph_, op_idx, change, &bitcast_idx,
                                  &load_idx)) {
    int32_truncated_loads_[load_idx][op_idx] = bitcast_idx;
  }

  InvalidateIfAlias(change.input());
}

void LateLoadEliminationAnalyzer::FinishBlock(const Block* block) {
  block_to_snapshot_mapping_[block->index()] = Snapshot{
      non_aliasing_objects_.Seal(), object_maps_.Seal(), memory_.Seal()};
}

void LateLoadEliminationAnalyzer::SealAndDiscard() {
  non_aliasing_objects_.Seal();
  object_maps_.Seal();
  memory_.Seal();
}

void LateLoadEliminationAnalyzer::StoreLoopSnapshotInForwardPredecessor(
    const Block& loop_header) {
  auto non_aliasing_snapshot = non_aliasing_objects_.Seal();
  auto object_maps_snapshot = object_maps_.Seal();
  auto memory_snapshot = memory_.Seal();

  block_to_snapshot_mapping_
      [loop_header.LastPredecessor()->NeighboringPredecessor()->index()] =
          Snapshot{non_aliasing_snapshot, object_maps_snapshot,
                   memory_snapshot};

  non_aliasing_objects_.StartNewSnapshot(non_aliasing_snapshot);
  object_maps_.StartNewSnapshot(object_maps_snapshot);
  memory_.StartNewSnapshot(memory_snapshot);
}

bool LateLoadEliminationAnalyzer::BackedgeHasSnapshot(
    const Block& loop_header) const {
  DCHECK(loop_header.IsLoop());
  return block_to_snapshot_mapping_[loop_header.LastPredecessor()->index()]
      .has_value();
}

template <bool for_loop_revisit>
bool LateLoadEliminationAnalyzer::BeginBlock(const Block* block) {
  DCHECK_IMPLIES(
      for_loop_revisit,
      block->IsLoop() &&
          block_to_snapshot_mapping_[block->LastPredecessor()->index()]
              .has_value());

  // Collect the snapshots of all predecessors.
  {
    predecessor_alias_snapshots_.clear();
    predecessor_maps_snapshots_.clear();
    predecessor_memory_snapshots_.clear();
    for (const Block* p : block->PredecessorsIterable()) {
      auto pred_snapshots = block_to_snapshot_mapping_[p->index()];
      // When we visit the loop for the first time, the loop header hasn't
      // been visited yet, so we ignore it.
      DCHECK_IMPLIES(!pred_snapshots.has_value(),
                     block->IsLoop() && block->LastPredecessor() == p);
      if (!pred_snapshots.has_value()) {
        DCHECK(!for_loop_revisit);
        continue;
      }
      // Note that the backedge snapshot of an inner loop in kFirstVisit will
      // also be taken into account if we are in the kSecondVisit of an outer
      // loop. The data in the backedge snapshot could be out-dated, but if it
      // is, then it's fine: if the backedge of the outer-loop was more
      // restrictive than its forward incoming edge, then the forward incoming
      // edge of the inner loop should reflect this restriction.
      predecessor_alias_snapshots_.push_back(pred_snapshots->alias_snapshot);
      predecessor_memory_snapshots_.push_back(pred_snapshots->memory_snapshot);
      predecessor_maps_snapshots_.push_back(pred_snapshots->maps_snapshot);
    }
  }

  // Note that predecessors are in reverse order, which means that the backedge
  // is at offset 0.
  constexpr int kBackedgeOffset = 0;
  constexpr int kForwardEdgeOffset = 1;

  bool loop_needs_revisit = false;
  // Switch {memory_} before {non_aliasing_objects_} so rolling back
  // branch-/loop-local allocations clears their keys before their aliasing
  // bit reverts to false (avoiding transient `offset_keys_`/`index_keys_`
  // insertions in `OnAliasingChange`).
  //
  // Merging for {memory_} means setting values to Invalid unless all
  // predecessors have the same value, and keeping {is_immutable} only when all
  // predecessors agree that the slot is immutable.
  // TODO(dmercadier): we could insert of Phis during the pass to merge existing
  // information. This is a bit hard, because we are currently in an analyzer
  // rather than a reducer. Still, we could "prepare" the insertion now and then
  // really insert them during the Reduce phase of the CopyingPhase.
  auto merge_memory =
      [&](MemoryKey key,
          base::Vector<const MemorySlotValue> predecessors) -> MemorySlotValue {
    DCHECK(!predecessors.empty());
    MemorySlotValue merged = predecessors[0];
    if (merged.valid()) {
      for (MemorySlotValue pred : predecessors.SubVectorFrom(1)) {
        merged = merged.Intersect(pred);
        if (!merged.valid()) break;
      }
    }
    if (for_loop_revisit && merged != predecessors[kForwardEdgeOffset]) {
      // {key} had a value in the loop header, but the backedge and the forward
      // edge don't agree on its value, which means that the loop invalidated
      // some memory data, and thus needs to be revisited.
      loop_needs_revisit = true;
    }
    return merged;
  };
  memory_.StartNewSnapshot(base::VectorOf(predecessor_memory_snapshots_),
                           merge_memory);

  auto merge_aliases = [&](AliasKey key,
                           base::Vector<const bool> predecessors) -> bool {
    if (for_loop_revisit && predecessors[kForwardEdgeOffset] &&
        !predecessors[kBackedgeOffset]) {
      // The backedge doesn't think that {key} is no-alias, but the loop
      // header previously thought it was --> need to revisit.
      loop_needs_revisit = true;
    }
    return base::all_of(predecessors);
  };
  non_aliasing_objects_.StartNewSnapshot(
      base::VectorOf(predecessor_alias_snapshots_), merge_aliases);

  auto merge_maps =
      [&](MapKey key,
          base::Vector<const MapMaskAndOr> predecessors) -> MapMaskAndOr {
    MapMaskAndOr minmax;
    for (const MapMaskAndOr pred : predecessors) {
      if (is_empty(pred)) {
        // One of the predecessors doesn't have maps for this object, so we have
        // to assume that this object could have any map.
        minmax = MapMaskAndOr{};
        break;
      }
      minmax = CombineMinMax(minmax, pred);
    }
    if (for_loop_revisit && minmax != predecessors[kForwardEdgeOffset]) {
      loop_needs_revisit = true;
    }
    return minmax;
  };
  object_maps_.StartNewSnapshot(base::VectorOf(predecessor_maps_snapshots_),
                                merge_maps);

  if (block->IsLoop()) return loop_needs_revisit;
  return false;
}

template bool LateLoadEliminationAnalyzer::BeginBlock<true>(const Block* block);
template bool LateLoadEliminationAnalyzer::BeginBlock<false>(
    const Block* block);

#undef TRACE

}  // namespace v8::internal::compiler::turboshaft
