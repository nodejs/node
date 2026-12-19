// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/wasm-gc-typed-optimization-reducer.h"

#include "src/base/logging.h"
#include "src/compiler/turboshaft/analyzer-iterator.h"
#include "src/compiler/turboshaft/loop-finder.h"

namespace v8::internal::compiler::turboshaft {

namespace {

// Returns what is left of {type} for a value that failed the type check
// {config}.
wasm::ValueType NarrowTypeAfterFailedCheck(wasm::ValueType type,
                                           WasmTypeCheckConfig config,
                                           const wasm::WasmModule* module) {
  if (config.to.is_nullable()) {
    type = type.AsNonNull();
  }
  if (config.to.can_be_i31()) {
    type = type.AsNonI31();
  }
  if (type.is_uninhabited()) return wasm::kWasmBottom;
  // If every heap object of {type} passes the check, a value that failed it
  // can only be null or an i31.
  if (!IsCastToCustomDescriptor(module, config) &&
      wasm::IsHeapSubtypeOf(type.AsNonI31().heap_type(), config.to.heap_type(),
                            module)) {
    type = wasm::ToNullSentinel({type, module})
               .AsNullable(type.nullability())
               .AsCanBeI31(type.can_be_i31());
  }
  return type.is_uninhabited() ? wasm::kWasmBottom : type;
}

}  // namespace

#define TRACE(...)                                      \
  do {                                                  \
    if (v8_flags.trace_wasm_typer) PrintF(__VA_ARGS__); \
  } while (false)

void WasmGCTypeAnalyzer::Run() {
  LoopFinder loop_finder(phase_zone_, &graph_, LoopFinder::Config{});
  AnalyzerIterator iterator(phase_zone_, graph_, loop_finder);
  while (iterator.HasNext()) {
    const Block& block = *iterator.Next();
    ProcessBlock(block);

    // Finish snapshot.
    block_to_snapshot_[block.index()] = MaybeSnapshot(types_table_.Seal());

    // Consider re-processing for loops.
    if (const GotoOp* last = block.LastOperation(graph_).TryCast<GotoOp>()) {
      if (IsReachable(block) && last->destination->IsLoop() &&
          last->destination->LastPredecessor() == &block) {
        TRACE("[b%u] Reprocessing loop header b%u at backedge #%u\n",
              block.index().id(), last->destination->index().id(),
              graph_.Index(block.LastOperation(graph_)).id());
        const Block& loop_header = *last->destination;
        // Create a merged snapshot state for the forward- and backedge and
        // process all operations inside the loop header.
        ProcessBlock(loop_header);
        Snapshot old_snapshot = block_to_snapshot_[loop_header.index()].value();
        Snapshot snapshot = types_table_.Seal();
        // Since the backedge is reachable, the loop header was previously
        // reachable, and monotonicity guarantees it cannot become unreachable
        // upon merging the backedge.
        DCHECK(IsReachable(loop_header));
        // TODO(14108): The snapshot isn't needed at all, we only care about the
        // information if two snapshots are equivalent. Unfortunately, currently
        // this can only be answered by creating a merge snapshot.
        bool needs_revisit =
            CreateMergeSnapshot(base::VectorOf({old_snapshot, snapshot}),
                                base::VectorOf({true, true}));
        types_table_.Seal();  // Discard the snapshot.

        TRACE("[b%u] Loop header b%u reprocessed at backedge #%u: %s\n",
              block.index().id(), last->destination->index().id(),
              graph_.Index(block.LastOperation(graph_)).id(),
              needs_revisit ? "Scheduling loop body revisitation"
                            : "No revisit of loop body needed");

        // TODO(14108): This currently encodes a fixed point analysis where the
        // analysis is finished once the backedge doesn't provide updated type
        // information any more compared to the previous iteration. This could
        // be stopped in cases where the backedge only refines types (i.e. only
        // defines more precise types than the previous iteration).
        if (needs_revisit) {
          block_to_snapshot_[loop_header.index()] = MaybeSnapshot(snapshot);
          if (block.index() != loop_header.index()) {
            // This will push the successors of the loop header to the iterator
            // stack, so the loop body will be visited in the next iteration.
            iterator.MarkLoopForRevisitSkipHeader();
          } else {
            // A single-block loop doesn't have any successors which would be
            // re-evaluated and which might trigger another re-evaluation of the
            // loop header.
            // TODO(mliedtke): This is not a great design: We don't just
            // schedule revisiting the loop header but afterwards we revisit it
            // once again to evaluate whether we need to revisit it more times,
            // so for single block loops the revisitation count will always be a
            // multiple of 2. While this is inefficient, single-block loops are
            // rare and are either endless loops or need to trigger an exception
            // (e.g. a wasm trap) to terminate.
            iterator.MarkLoopForRevisit();
          }
        }
      }
    }
  }
}

std::optional<WasmGCTypeAnalyzer::DiamondTypeCheck>
WasmGCTypeAnalyzer::TryFoldDiamondTypeCheck(
    const WasmTypeCheckOp& type_check, wasm::ValueType current_type) const {
  const DiamondPhi* diamond = FindDiamondPhi(type_check.object());
  if (!diamond || IsCastToCustomDescriptor(module_, type_check.config)) {
    return std::nullopt;
  }

  // Narrow the arm types with any refinements on the Phi since the merge.
  wasm::ValueType true_type =
      wasm::Intersection(diamond->if_true_type, current_type, module_).type;
  wasm::ValueType false_type =
      wasm::Intersection(diamond->if_false_type, current_type, module_).type;
  // An arm that the refinements rule out cannot have produced the value, so
  // the check behaves as it does on the other arm.
  if (true_type.is_uninhabited()) true_type = false_type;
  if (false_type.is_uninhabited()) false_type = true_type;
  // If the refinements rule out both arms, the check cannot be reached.
  if (true_type.is_uninhabited()) return std::nullopt;

  wasm::ValueType to = type_check.config.to;
  auto passes = [&](wasm::ValueType type) -> std::optional<bool> {
    if (wasm::IsSubtypeOf(type, to, module_)) return true;
    if (wasm::Intersection(type, to, module_).type.is_uninhabited()) {
      return false;
    }
    return std::nullopt;
  };
  std::optional<bool> if_true = passes(true_type);
  std::optional<bool> if_false = passes(false_type);
  if (!if_true || !if_false) return std::nullopt;
  return DiamondTypeCheck{diamond->condition, *if_true, *if_false};
}

void WasmGCTypeAnalyzer::ProcessBlock(const Block& block) {
  DCHECK_NULL(current_block_);
  current_block_ = &block;
  StartNewSnapshotFor(block);
  ProcessOperations(block);
  current_block_ = nullptr;
}

void WasmGCTypeAnalyzer::StartNewSnapshotFor(const Block& block) {
  is_first_loop_header_evaluation_ = false;
  // Reset reachability information. This can be outdated in case of loop
  // revisits. Below the reachability is calculated again and potentially
  // re-added.
  bool block_was_previously_reachable = IsReachable(block);
  if (!block_was_previously_reachable) {
    TRACE("[b%u] Removing unreachable flag as block is re-evaluated\n",
          block.index().id());
  }
  block_is_unreachable_.Remove(block.index().id());
  // Start new snapshot based on predecessor information.
  if (!block.HasPredecessors()) {
    // The first block just starts with an empty snapshot.
    DCHECK_EQ(block.index().id(), 0);
    types_table_.StartNewSnapshot();
  } else if (block.IsLoop()) {
    const Block& forward_predecessor =
        *block.LastPredecessor()->NeighboringPredecessor();
    if (!IsReachable(forward_predecessor)) {
      // If a loop isn't reachable through its forward edge, it can't possibly
      // become reachable via the backedge.
      TRACE(
          "[b%uu] Loop unreachable as forward predecessor b%u is unreachable\n",
          block.index().id(), forward_predecessor.index().id());
      block_is_unreachable_.Add(block.index().id());
    }
    MaybeSnapshot back_edge_snap =
        block_to_snapshot_[block.LastPredecessor()->index()];
    if (back_edge_snap.has_value() && block_was_previously_reachable) {
      DCHECK(IsReachable(forward_predecessor));
      // The loop was already visited at least once. In this case use the
      // available information from the backedge.
      // Note that we only do this if the loop wasn't marked as unreachable
      // before. This solves an issue where a single block loop would think the
      // backedge is reachable as we just removed the unreachable information
      // above. Once the analyzer hits the backedge, it will re-evaluate if the
      // backedge changes any analysis results and then potentially revisit
      // this loop with forward edge and backedge.
      CreateMergeSnapshot(block);
    } else {
      // The loop wasn't visited yet. There isn't any type information available
      // for the backedge.
      TRACE(
          "[b%u%s] First loop header evaluation: Ignoring all backedges on "
          "phis\n",
          block.index().id(), !IsReachable(*current_block_) ? "u" : "");
      is_first_loop_header_evaluation_ = true;
      Snapshot forward_edge_snap =
          block_to_snapshot_[forward_predecessor.index()].value();
      types_table_.StartNewSnapshot(forward_edge_snap);
    }
  } else if (block.IsBranchTarget()) {
    DCHECK_EQ(block.PredecessorCount(), 1);
    const Block& predecessor = *block.LastPredecessor();
    types_table_.StartNewSnapshot(
        block_to_snapshot_[predecessor.index()].value());
    if (!IsReachable(predecessor)) {
      TRACE("[b%uu] Block unreachable as sole predecessor b%u is unreachable\n",
            block.index().id(), predecessor.index().id());
      block_is_unreachable_.Add(block.index().id());
    }
    const BranchOp* branch =
        block.Predecessors()[0]->LastOperation(graph_).TryCast<BranchOp>();
    if (branch != nullptr) {
      ProcessBranchOnTarget(*branch, block);
    }
  } else {
    DCHECK_EQ(block.kind(), Block::Kind::kMerge);
    CreateMergeSnapshot(block);
  }
}

void WasmGCTypeAnalyzer::ProcessOperations(const Block& block) {
  for (OpIndex op_idx : graph_.OperationIndices(block)) {
    Operation& op = graph_.Get(op_idx);
    switch (op.opcode) {
      case Opcode::kWasmTypeCast:
        ProcessTypeCast(op.Cast<WasmTypeCastOp>());
        break;
      case Opcode::kWasmTypeCheck:
        ProcessTypeCheck(op.Cast<WasmTypeCheckOp>());
        break;
      case Opcode::kAssertNotNull:
        ProcessAssertNotNull(op.Cast<AssertNotNullOp>());
        break;
      case Opcode::kNull:
        ProcessNull(op.Cast<NullOp>());
        break;
      case Opcode::kIsNull:
        ProcessIsNull(op.Cast<IsNullOp>());
        break;
      case Opcode::kAnyConvertExtern:
        ProcessAnyConvertExtern(op.Cast<AnyConvertExternOp>());
        break;
      case Opcode::kExternConvertAny:
        ProcessExternConvertAny(op.Cast<ExternConvertAnyOp>());
        break;
      case Opcode::kParameter:
        ProcessParameter(op.Cast<ParameterOp>());
        break;
      case Opcode::kStructGet:
        ProcessStructGet(op.Cast<StructGetOp>());
        break;
      case Opcode::kStructSet:
        ProcessStructSet(op.Cast<StructSetOp>());
        break;
      case Opcode::kStructAtomicRMW:
        ProcessStructAtomicRMW(op.Cast<StructAtomicRMWOp>());
        break;
      case Opcode::kArrayGet:
        ProcessArrayGet(op.Cast<ArrayGetOp>());
        break;
      case Opcode::kArrayLength:
        ProcessArrayLength(op.Cast<ArrayLengthOp>());
        break;
      case Opcode::kArrayAtomicRMW:
        ProcessArrayAtomicRMW(op.Cast<ArrayAtomicRMWOp>());
        break;
      case Opcode::kGlobalGet:
        ProcessGlobalGet(op.Cast<GlobalGetOp>());
        break;
      case Opcode::kWasmRefFunc:
        ProcessRefFunc(op.Cast<WasmRefFuncOp>());
        break;
      case Opcode::kWasmRefI31:
        ProcessRefI31(op.Cast<WasmRefI31Op>());
        break;
      case Opcode::kWasmAllocateArray:
        ProcessAllocateArray(op.Cast<WasmAllocateArrayOp>());
        break;
      case Opcode::kWasmAllocateStruct:
        ProcessAllocateStruct(op.Cast<WasmAllocateStructOp>());
        break;
      case Opcode::kPhi:
        ProcessPhi(op.Cast<PhiOp>());
        break;
      case Opcode::kWasmTypeAnnotation:
        ProcessTypeAnnotation(op.Cast<WasmTypeAnnotationOp>());
        break;
      case Opcode::kBranch:
        // Handling branch conditions implying special values is handled on the
        // beginning of the successor block.
      default:
        break;
    }
  }
}

void WasmGCTypeAnalyzer::ProcessTypeCast(const WasmTypeCastOp& type_cast) {
  V<Object> object = type_cast.object();
  wasm::ValueType target_type = type_cast.config.to;
  wasm::ValueType known_input_type =
      RefineTypeKnowledge(object, target_type, type_cast);
  input_type_map_[graph_.Index(type_cast)] = known_input_type;
}

void WasmGCTypeAnalyzer::ProcessTypeCheck(const WasmTypeCheckOp& type_check) {
  wasm::ValueType type = GetResolvedType(type_check.object());
  input_type_map_[graph_.Index(type_check)] = type;
}

void WasmGCTypeAnalyzer::ProcessAssertNotNull(
    const AssertNotNullOp& assert_not_null) {
  V<Object> object = assert_not_null.object();
  wasm::ValueType new_type = assert_not_null.type.AsNonNull();
  wasm::ValueType known_input_type =
      RefineTypeKnowledge(object, new_type, assert_not_null);
  input_type_map_[graph_.Index(assert_not_null)] = known_input_type;
}

void WasmGCTypeAnalyzer::ProcessIsNull(const IsNullOp& is_null) {
  input_type_map_[graph_.Index(is_null)] = GetResolvedType(is_null.object());
}

void WasmGCTypeAnalyzer::ProcessAnyConvertExtern(const AnyConvertExternOp& op) {
  wasm::ValueType input_type = GetResolvedType(op.object());
  input_type_map_[graph_.Index(op)] = input_type;
  DCHECK(input_type.is_ref() || input_type.is_bottom() ||
         input_type == wasm::ValueType());
  if (input_type == wasm::ValueType()) return;
  wasm::ValueType result_type =
      input_type.is_uninhabited()
          ? wasm::kWasmBottom
          : wasm::ValueType::Generic(wasm::GenericKind::kAny,
                                     input_type.nullability(), op.is_shared);
  RefineTypeKnowledge(graph_.Index(op), result_type, op);
}

void WasmGCTypeAnalyzer::ProcessExternConvertAny(const ExternConvertAnyOp& op) {
  wasm::ValueType input_type = GetResolvedType(op.object());
  input_type_map_[graph_.Index(op)] = input_type;
  DCHECK(input_type.is_ref() || input_type.is_bottom() ||
         input_type == wasm::ValueType());
  if (input_type == wasm::ValueType()) return;
  wasm::ValueType result_type =
      input_type.is_uninhabited()
          ? wasm::kWasmBottom
          : wasm::ValueType::Generic(wasm::GenericKind::kExtern,
                                     input_type.nullability(),
                                     input_type.is_shared());
  RefineTypeKnowledge(graph_.Index(op), result_type, op);
}

// In the JS-to-Wasm inlining pipeline, the entry-point is a JS function, so
// `signature_` (the Wasm signature of the compiled function) is null.
// The ParameterOp nodes represent the outer JS arguments, not the inlined
// Wasm function's parameters (which have been replaced by the arguments
// passed at the inlined call sites). Therefore, we cannot type the outer JS
// parameters using a Wasm signature, and we skip them. Type information
// will instead propagate from typed operations inside the inlined Wasm
// bodies (like casts, struct.get, etc.).
void WasmGCTypeAnalyzer::ProcessParameter(const ParameterOp& parameter) {
  if (!signature_) {
    DCHECK_EQ(data_->pipeline_kind(), TurboshaftPipelineKind::kJS);
    DCHECK(v8_flags.wasm_in_js_inlining_opt);
    return;
  }
  if (parameter.parameter_index != wasm::kWasmInstanceDataParameterIndex) {
    RefineTypeKnowledge(graph_.Index(parameter),
                        signature_->GetParam(parameter.parameter_index - 1),
                        parameter);
  }
}

void WasmGCTypeAnalyzer::ProcessStructGet(const StructGetOp& struct_get) {
  // struct.get performs a null check.
  wasm::ValueType type =
      RefineTypeKnowledgeNotNull(struct_get.object(), struct_get);
  input_type_map_[graph_.Index(struct_get)] = type;
  wasm::ValueType new_type;
  if (type.is_uninhabited()) {
    new_type = wasm::kWasmBottom;
  } else if (struct_get.is_get_desc()) {
    // Descriptor load.
    const wasm::TypeDefinition& type_def = module_->type(struct_get.type_index);
    DCHECK(type_def.has_descriptor());
    // Exactness is only propagated if the actual type of the struct
    // exactly matches the type immediate.
    wasm::Exactness exactness = type.exactness();
    if (type.is_none_or_bottom()) {
      // Subsumption dictates that get_desc(none) <: get_desc(exact $s).
      exactness = wasm::kExact;
    } else if (type.has_index() &&
               !wasm::EquivalentIndices(type.ref_index(), struct_get.type_index,
                                        module_)) {
      exactness = wasm::kAnySubtype;
    }
    new_type = wasm::ValueType::Ref(module_->heap_type(type_def.descriptor))
                   .AsExact(exactness);
  } else {
    // Regular field load.
    new_type = struct_get.type->field(struct_get.field_index).Unpacked();
  }
  RefineTypeKnowledge(graph_.Index(struct_get), new_type, struct_get);
}

void WasmGCTypeAnalyzer::ProcessStructSet(const StructSetOp& struct_set) {
  // struct.set performs a null check.
  wasm::ValueType type =
      RefineTypeKnowledgeNotNull(struct_set.object(), struct_set);
  input_type_map_[graph_.Index(struct_set)] = type;
}

void WasmGCTypeAnalyzer::ProcessStructAtomicRMW(
    const StructAtomicRMWOp& struct_atomic_rmw) {
  // Struct atomic-rmw operations perform a null check.
  wasm::ValueType type =
      RefineTypeKnowledgeNotNull(struct_atomic_rmw.object(), struct_atomic_rmw);
  input_type_map_[graph_.Index(struct_atomic_rmw)] = type;
  wasm::ValueType new_type;
  if (type.is_uninhabited()) {
    new_type = wasm::kWasmBottom;
  } else {
    new_type =
        struct_atomic_rmw.type->field(struct_atomic_rmw.field_index).Unpacked();
  }
  RefineTypeKnowledge(graph_.Index(struct_atomic_rmw), new_type,
                      struct_atomic_rmw);
}

void WasmGCTypeAnalyzer::ProcessArrayGet(const ArrayGetOp& array_get) {
  // array.get traps on null. (Typically already on the array length access
  // needed for the bounds check.)
  RefineTypeKnowledgeNotNull(array_get.array(), array_get);
  // The result type is at least the static array element type.
  RefineTypeKnowledge(graph_.Index(array_get),
                      array_get.array_type->element_type().Unpacked(),
                      array_get);
}

void WasmGCTypeAnalyzer::ProcessArrayLength(const ArrayLengthOp& array_length) {
  // array.len performs a null check.
  wasm::ValueType type =
      RefineTypeKnowledgeNotNull(array_length.array(), array_length);
  input_type_map_[graph_.Index(array_length)] = type;
}

void WasmGCTypeAnalyzer::ProcessArrayAtomicRMW(
    const ArrayAtomicRMWOp& array_atomic_rmw) {
  // Array atomic-rmw operations trap on null. (Typically already on the array
  // length access needed for the bounds check.)
  RefineTypeKnowledgeNotNull(array_atomic_rmw.array(), array_atomic_rmw);
  // The result type is at least the static array element type.
  RefineTypeKnowledge(graph_.Index(array_atomic_rmw),
                      array_atomic_rmw.element_type.Unpacked(),
                      array_atomic_rmw);
}

void WasmGCTypeAnalyzer::ProcessGlobalGet(const GlobalGetOp& global_get) {
  RefineTypeKnowledge(graph_.Index(global_get), global_get.global->type,
                      global_get);
}

void WasmGCTypeAnalyzer::ProcessRefFunc(const WasmRefFuncOp& ref_func) {
  wasm::ModuleTypeIndex sig_index =
      module_->functions[ref_func.function_index].sig_index;
  wasm::ValueType type = wasm::ValueType::Ref(module_->heap_type(sig_index));
  if (ref_func.function_index >= module_->num_imported_functions ||
      module_->functions[ref_func.function_index].exact) {
    type = type.AsExact();
  }
  RefineTypeKnowledge(graph_.Index(ref_func), type, ref_func);
}

void WasmGCTypeAnalyzer::ProcessRefI31(const WasmRefI31Op& ref_i31) {
  RefineTypeKnowledge(
      graph_.Index(ref_i31),
      wasm::ValueType::Generic(wasm::GenericKind::kI31, wasm::kNonNullable,
                               ref_i31.is_shared),
      ref_i31);
}

void WasmGCTypeAnalyzer::ProcessAllocateArray(
    const WasmAllocateArrayOp& allocate_array) {
  wasm::ModuleTypeIndex type_index =
      graph_.Get(allocate_array.rtt()).Cast<RttCanonOp>().type_index;
  RefineTypeKnowledge(
      graph_.Index(allocate_array),
      wasm::ValueType::Ref(module_->heap_type(type_index)).AsExact(),
      allocate_array);
}
void WasmGCTypeAnalyzer::ProcessAllocateStruct(
    const WasmAllocateStructOp& allocate_struct) {
  RefineTypeKnowledge(
      graph_.Index(allocate_struct),
      wasm::ValueType::Ref(allocate_struct.type_index,
                           allocate_struct.struct_type->is_shared(),
                           wasm::RefTypeKind::kStruct)
          .AsExact(),
      allocate_struct);
}

wasm::ValueType WasmGCTypeAnalyzer::GetTypeForPhiInput(const PhiOp& phi,
                                                       int input_index) {
  return types_table_.GetPredecessorValue(
      ResolveAliases(phi.input(input_index)), input_index);
}

void WasmGCTypeAnalyzer::ProcessPhi(const PhiOp& phi) {
  // The result type of a phi is the union of all its input types from reachable
  // predecessors. If any reachable input is the default value ValueType(),
  // there isn't any type knowledge inferrable.
  DCHECK_GT(phi.input_count, 0);
  if (phi.rep != RegisterRepresentation::Tagged()) return;
  OpIndex phi_idx = graph_.Index(phi);
  if (!IsReachable(*current_block_)) {
    RefineTypeKnowledge(phi_idx, wasm::kWasmBottom, phi);
    return;
  }
  if (is_first_loop_header_evaluation_) {
    // We don't know anything about the backedge yet, so we only use the
    // forward edge. We will revisit the loop header again once the block with
    // the back edge is evaluated.
    RefineTypeKnowledge(phi_idx, GetResolvedType(phi.input(0)), phi);
    return;
  }
  const bool maybe_diamond_phi =
      current_block_->IsMerge() && phi.input_count == 2;
  if (maybe_diamond_phi && !diamond_phis_.empty() &&
      block_to_snapshot_[current_block_->index()].has_value()) {
    // On loop revisits (snapshot already sealed), clear any stale entry before
    // re-evaluating.
    diamond_phis_.erase(phi_idx);
  }
  DCHECK_EQ(current_block_->PredecessorCount(), phi.input_count);
  wasm::ValueType union_type = wasm::kWasmBottom;
  wasm::ValueType diamond_input_types[2] = {wasm::kWasmBottom,
                                            wasm::kWasmBottom};
  // PredecessorsIterable() visits predecessors in reverse order of phi inputs.
  int i = phi.input_count;
  for (const Block* pred : current_block_->PredecessorsIterable()) {
    --i;
    if (!IsReachable(*pred)) continue;
    wasm::ValueType input_type = GetTypeForPhiInput(phi, i);
    if (input_type == wasm::ValueType()) return;
    if (maybe_diamond_phi) diamond_input_types[i] = input_type;
    // Uninhabited types should only occur in unreachable predecessors, which
    // are skipped above.
    DCHECK(!input_type.is_uninhabited());
    if (input_type.is_uninhabited()) continue;
    if (union_type.is_uninhabited()) {
      union_type = input_type;
    } else {
      union_type = wasm::Union(union_type, input_type, module_).type;
    }
  }
  DCHECK_EQ(i, 0);
  RefineTypeKnowledge(phi_idx, union_type, phi);
  if (maybe_diamond_phi && union_type.is_ref() &&
      diamond_input_types[0] != diamond_input_types[1] &&
      !diamond_input_types[0].is_uninhabited() &&
      !diamond_input_types[1].is_uninhabited()) {
    TryRecordDiamondPhi(phi_idx, diamond_input_types[0],
                        diamond_input_types[1]);
  }
  if (v8_flags.trace_wasm_typer) {
    base::SmallVector<Block*, 8> predecessors = current_block_->Predecessors();
    for (int idx = 0; idx < phi.input_count; ++idx) {
      OpIndex input = phi.input(idx);
      if (!IsReachable(*predecessors[idx])) {
        TRACE("- phi input %d: #%u(%s) -> <unreachable>\n", idx, input.id(),
              OpcodeName(graph_.Get(input).opcode));
      } else {
        wasm::ValueType type = GetTypeForPhiInput(phi, idx);
        TRACE("- phi input %d: #%u(%s) -> %s\n", idx, input.id(),
              OpcodeName(graph_.Get(input).opcode), type.name().c_str());
      }
    }
  }
}

void WasmGCTypeAnalyzer::TryRecordDiamondPhi(OpIndex phi_idx,
                                             wasm::ValueType input0_type,
                                             wasm::ValueType input1_type) {
  DCHECK(current_block_->IsMerge());
  DCHECK_EQ(current_block_->PredecessorCount(), 2);

  const Block* dom = current_block_->GetDominator();
  DCHECK_NOT_NULL(dom);
  const BranchOp* dom_branch = dom->LastOperation(graph_).TryCast<BranchOp>();
  if (!dom_branch) return;
  const Block* if_true = dom_branch->if_true;
  const Block* if_false = dom_branch->if_false;
  DCHECK(if_true->IsBranchTarget());
  DCHECK(if_false->IsBranchTarget());
  DCHECK_NE(if_true, if_false);

  const Block* pred1 = current_block_->LastPredecessor();
  const Block* pred0 = pred1->NeighboringPredecessor();

  // Turboshaft splits critical edges, so each branch target has {dom} as its
  // sole predecessor and is only entered from {dom_branch}. Hence, if a merge
  // predecessor is dominated by {if_true}, the last execution of {dom_branch}
  // before the merge was entered from that predecessor took the true edge.
  // The condition cannot have been re-evaluated since, as its definition
  // dominates {dom}; this also holds if the diamond is inside a loop. So the
  // condition tells at every use of the Phi which arm its value came from,
  // provided that each merge predecessor is dominated by a distinct arm.
  if (pred0->IsDominatedBy(if_true)) {
    if (pred1->IsDominatedBy(if_false)) {
      diamond_phis_[phi_idx] = {dom_branch->condition(), input0_type,
                                input1_type};
    }
  } else if (pred0->IsDominatedBy(if_false) && pred1->IsDominatedBy(if_true)) {
    diamond_phis_[phi_idx] = {dom_branch->condition(), input1_type,
                              input0_type};
  }
}

void WasmGCTypeAnalyzer::ProcessTypeAnnotation(
    const WasmTypeAnnotationOp& type_annotation) {
  RefineTypeKnowledge(type_annotation.value(), type_annotation.type,
                      type_annotation);
}

void WasmGCTypeAnalyzer::ProcessBranchOnTarget(const BranchOp& branch,
                                               const Block& target) {
  DCHECK_EQ(current_block_, &target);
  const Operation& condition = graph_.Get(branch.condition());
  switch (condition.opcode) {
    case Opcode::kWasmTypeCheck: {
      const WasmTypeCheckOp& check = condition.Cast<WasmTypeCheckOp>();
      if (branch.if_true == &target) {
        if (!RefineDiamondPhiOnBranch(check, branch, /*is_true_branch=*/true)) {
          // It is known from now on that the type is at least the checked one.
          RefineTypeKnowledge(check.object(), check.config.to, branch);
        }
      } else {
        DCHECK_EQ(branch.if_false, &target);
        wasm::ValueType type = GetResolvedType(check.object());
        if (wasm::IsSubtypeOf(type, check.config.to, module_) &&
            // When checking for a particular custom descriptor, static types
            // cannot predict the outcome.
            !IsCastToCustomDescriptor(module_, check.config)) {
          // The type check always succeeds, the target is impossible to be
          // reached.
          DCHECK_EQ(target.PredecessorCount(), 1);
          block_is_unreachable_.Add(target.index().id());
          TRACE(
              "[b%uu] Block unreachable as #%u(%s) used in #%u(%s) is always "
              "true\n",
              target.index().id(), branch.condition().id(),
              OpcodeName(condition.opcode), graph_.Index(branch).id(),
              OpcodeName(branch.opcode));
          RefineTypeKnowledge(check.object(), wasm::kWasmBottom, branch);
          return;
        }
        if (type != wasm::ValueType() && !type.is_uninhabited()) {
          if (!RefineDiamondPhiOnBranch(check, branch,
                                        /*is_true_branch=*/false)) {
            RefineTypeKnowledge(
                check.object(),
                NarrowTypeAfterFailedCheck(type, check.config, module_),
                branch);
          }
        }
      }
    } break;
    case Opcode::kIsNull: {
      const IsNullOp& is_null = condition.Cast<IsNullOp>();
      if (branch.if_true == &target) {
        if (GetResolvedType(is_null.object()).is_non_nullable()) {
          // The target is impossible to be reached.
          DCHECK_EQ(target.PredecessorCount(), 1);
          block_is_unreachable_.Add(target.index().id());
          TRACE(
              "[b%uu] Block unreachable as #%u(%s) used in #%u(%s) is always "
              "false\n",
              target.index().id(), branch.condition().id(),
              OpcodeName(condition.opcode), graph_.Index(branch).id(),
              OpcodeName(branch.opcode));
          RefineTypeKnowledge(is_null.object(), wasm::kWasmBottom, branch);
          return;
        }
        RefineTypeKnowledge(is_null.object(),
                            wasm::ToNullSentinel({is_null.type, module_}),
                            branch);
      } else {
        DCHECK_EQ(branch.if_false, &target);
        RefineTypeKnowledge(is_null.object(), is_null.type.AsNonNull(), branch);
      }
    } break;
    default:
      break;
  }
}

bool WasmGCTypeAnalyzer::RefineDiamondPhiOnBranch(const WasmTypeCheckOp& check,
                                                  const BranchOp& branch,
                                                  bool is_true_branch) {
  const DiamondPhi* diamond = FindDiamondPhi(check.object());
  if (!diamond) return false;

  wasm::ValueType current_type = GetResolvedType(check.object());
  if (current_type == wasm::ValueType() || current_type.is_uninhabited()) {
    return false;
  }

  auto refine_arm = [&](wasm::ValueType arm_type) -> wasm::ValueType {
    arm_type = wasm::Intersection(arm_type, current_type, module_).type;
    if (arm_type.is_uninhabited()) return wasm::kWasmBottom;
    return is_true_branch
               ? wasm::Intersection(arm_type, check.config.to, module_).type
               : NarrowTypeAfterFailedCheck(arm_type, check.config, module_);
  };
  wasm::ValueType refined =
      wasm::Union(refine_arm(diamond->if_true_type),
                  refine_arm(diamond->if_false_type), module_)
          .type;
  RefineTypeKnowledge(check.object(), refined, branch);
  return true;
}

void WasmGCTypeAnalyzer::ProcessNull(const NullOp& null) {
  wasm::ValueType null_type = wasm::ToNullSentinel({null.type, module_});
  RefineTypeKnowledge(graph_.Index(null), null_type, null);
}

void WasmGCTypeAnalyzer::CreateMergeSnapshot(const Block& block) {
  base::SmallVector<Snapshot, 8> snapshots;
  // Unreachable predecessors should be ignored when merging but we can't remove
  // them from the predecessors as that would mess up the phi inputs. Therefore
  // the reachability of the predecessors is passed as a separate list.
  base::SmallVector<bool, 8> reachable;
  bool all_predecessors_unreachable = true;
  for (const Block* predecessor : block.PredecessorsIterable()) {
    snapshots.push_back(block_to_snapshot_[predecessor->index()].value());
    bool predecessor_reachable = IsReachable(*predecessor);
    reachable.push_back(predecessor_reachable);
    all_predecessors_unreachable &= !predecessor_reachable;
  }
  if (all_predecessors_unreachable) {
    TRACE("[b%u] Block unreachable as all predecessors are unreachable\n",
          block.index().id());
    block_is_unreachable_.Add(block.index().id());
  } else if (v8_flags.trace_wasm_typer) {
    std::stringstream str;
    size_t i = 0;
    for (const Block* predecessor : block.PredecessorsIterable()) {
      if (i != 0) str << ", ";
      str << 'b' << predecessor->index().id() << (reachable[i] ? "" : "u");
      ++i;
    }
    TRACE("[b%u] Predecessors reachability: %s\n", block.index().id(),
          str.str().c_str());
  }
  // The predecessor snapshots need to be reversed to restore the "original"
  // order of predecessors. (This is used to map phi inputs to their
  // corresponding predecessor.)
  std::reverse(snapshots.begin(), snapshots.end());
  std::reverse(reachable.begin(), reachable.end());
  CreateMergeSnapshot(base::VectorOf(snapshots), base::VectorOf(reachable));
}

bool WasmGCTypeAnalyzer::CreateMergeSnapshot(
    base::Vector<const Snapshot> predecessors,
    base::Vector<const bool> reachable) {
  DCHECK_EQ(predecessors.size(), reachable.size());
  // The merging logic is also used to evaluate if two snapshots are
  // "identical", i.e. the known types for all operations are the same.
  bool types_are_equivalent = true;
  types_table_.StartNewSnapshot(
      predecessors, [this, &types_are_equivalent, reachable](
                        TypeSnapshotTable::Key,
                        base::Vector<const wasm::ValueType> predecessors) {
        DCHECK_GT(predecessors.size(), 1);
        size_t i = 0;
        // Initialize the type based on the first reachable predecessor.
        wasm::ValueType first = wasm::kWasmBottom;
        for (; i < reachable.size(); ++i) {
          // Uninhabitated types can only occur in unreachable code e.g. as a
          // result of an always failing cast. Still reachability tracking might
          // in some cases miss that a block becomes unreachable, so we still
          // check for uninhabited in the if below.
          DCHECK_IMPLIES(reachable[i], !predecessors[i].is_uninhabited());
          if (reachable[i] && !predecessors[i].is_uninhabited()) {
            first = predecessors[i];
            ++i;
            break;
          }
        }

        wasm::ValueType res = first;
        for (; i < reachable.size(); ++i) {
          if (!reachable[i]) continue;  // Skip unreachable predecessors.
          wasm::ValueType type = predecessors[i];
          // Uninhabitated types can only occur in unreachable code e.g. as a
          // result of an always failing cast. Still reachability tracking might
          // in some cases miss that a block becomes unreachable, so we still
          // check for uninhabited in the if below.
          DCHECK(!type.is_uninhabited());
          if (type.is_uninhabited()) continue;
          types_are_equivalent &= first == type;
          if (res == wasm::ValueType() || type == wasm::ValueType()) {
            res = wasm::ValueType();
          } else {
            res = wasm::Union(res, type, module_).type;
          }
        }
        return res;
      });
  return !types_are_equivalent;
}

wasm::ValueType WasmGCTypeAnalyzer::RefineTypeKnowledge(
    OpIndex object, wasm::ValueType new_type, const Operation& op) {
  DCHECK_NOT_NULL(current_block_);
  object = ResolveAliases(object);
  wasm::ValueType previous_value = types_table_.Get(object);
  wasm::ValueType intersection_type =
      previous_value == wasm::ValueType()
          ? new_type
          : wasm::Intersection(previous_value, new_type, module_).type;
  if (intersection_type == previous_value) return previous_value;

  TRACE("[b%u%s] #%u(%s): Refine type for object #%u(%s) -> %s%s\n",
        current_block_->index().id(), !IsReachable(*current_block_) ? "u" : "",
        graph_.Index(op).id(), OpcodeName(op.opcode), object.id(),
        OpcodeName(graph_.Get(object).opcode), intersection_type.name().c_str(),
        intersection_type.is_uninhabited() ? " (unreachable!)" : "");

  types_table_.Set(object, intersection_type);
  if (intersection_type.is_uninhabited()) {
    // After this instruction all other instructions in the current block are
    // unreachable.
    block_is_unreachable_.Add(current_block_->index().id());
    // Return bottom to indicate that the operation `op` shall always trap.
    return wasm::kWasmBottom;
  }
  return previous_value;
}

wasm::ValueType WasmGCTypeAnalyzer::RefineTypeKnowledgeNotNull(
    OpIndex object, const Operation& op) {
  object = ResolveAliases(object);
  wasm::ValueType previous_value = types_table_.Get(object);
  if (previous_value.is_non_nullable()) return previous_value;

  wasm::ValueType not_null_type = previous_value.AsNonNull();
  TRACE("[b%u%s] #%u(%s): Refine type for object #%u(%s) -> %s%s\n",
        current_block_->index().id(), !IsReachable(*current_block_) ? "u" : "",
        graph_.Index(op).id(), OpcodeName(op.opcode), object.id(),
        OpcodeName(graph_.Get(object).opcode), not_null_type.name().c_str(),
        not_null_type.is_uninhabited() ? " (unreachable!)" : "");

  types_table_.Set(object, not_null_type);
  if (not_null_type.is_uninhabited()) {
    // After this instruction all other instructions in the current block are
    // unreachable.
    block_is_unreachable_.Add(current_block_->index().id());
    // Return bottom to indicate that the operation `op` shall always trap.
    return wasm::kWasmBottom;
  }
  return previous_value;
}

OpIndex WasmGCTypeAnalyzer::ResolveAliases(OpIndex object) const {
  while (true) {
    const Operation* op = &graph_.Get(object);
    switch (op->opcode) {
      case Opcode::kWasmTypeCast:
        object = op->Cast<WasmTypeCastOp>().object();
        break;
      case Opcode::kAssertNotNull:
        object = op->Cast<AssertNotNullOp>().object();
        break;
      case Opcode::kWasmTypeAnnotation:
        object = op->Cast<WasmTypeAnnotationOp>().value();
        break;
      default:
        return object;
    }
  }
}

bool WasmGCTypeAnalyzer::IsReachable(const Block& block) const {
  return !block_is_unreachable_.Contains(block.index().id());
}

wasm::ValueType WasmGCTypeAnalyzer::GetResolvedType(OpIndex object) const {
  return types_table_.Get(ResolveAliases(object));
}

const WasmGCTypeAnalyzer::DiamondPhi* WasmGCTypeAnalyzer::FindDiamondPhi(
    OpIndex object) const {
  if (diamond_phis_.empty()) return nullptr;
  OpIndex resolved = ResolveAliases(object);
  const PhiOp* phi = graph_.Get(resolved).TryCast<PhiOp>();
  if (!phi || phi->input_count != 2) return nullptr;
  auto it = diamond_phis_.find(resolved);
  return it == diamond_phis_.end() ? nullptr : &it->second;
}

#undef TRACE

}  // namespace v8::internal::compiler::turboshaft
