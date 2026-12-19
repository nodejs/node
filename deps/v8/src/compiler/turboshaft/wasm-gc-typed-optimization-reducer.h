// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_WASM_GC_TYPED_OPTIMIZATION_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_WASM_GC_TYPED_OPTIMIZATION_REDUCER_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <optional>

#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/snapshot-table-opindex.h"
#include "src/compiler/wasm-graph-assembler.h"
#include "src/wasm/wasm-subtyping.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::compiler::turboshaft {

inline bool IsCastToCustomDescriptor(const wasm::WasmModule* module,
                                     WasmTypeCheckConfig config) {
  return config.to.has_index() &&
         module->type(config.to.ref_index()).has_descriptor() &&
         config.exactness == compiler::kExactMatchOnly;
}

// The WasmGCTypedOptimizationReducer infers type information based on the input
// graph and reduces type checks and casts based on that information.
//
// This is done in two steps:
// 1) The WasmGCTypeAnalyzer infers the types based on the input graph, e.g.:
//    func (param anyref) (result i32)
//      local.get 0
//      ref.test $MyType
//      if                     // local 0 is known to be (a subtype of) $MyType
//        local.get 0
//        ref.cast $MyType     // the input of this cast is a subtype of $MyType
//                             // it can be removed during reduction
//        struct.get $MyType 0
//        return
//      end                    // local 0 is still anyref
//        i32.const 0
//
// 2) The WasmGCTypedOptimizationReducer reduces the graph to a new graph
//    potentially removing, simplifying (e.g. replacing a cast with a null
//    check) or refining (setting the from type to a more specific type) type
//    operations.

class WasmGCTypeAnalyzer {
 public:
  WasmGCTypeAnalyzer(PipelineData* data, Graph& graph, Zone* zone,
                     const wasm::FunctionSig* signature)
      : data_(data), graph_(graph), phase_zone_(zone), signature_(signature) {
    // If we ever want to run this analyzer for Wasm wrappers, we'll need
    // to make it handle their {CanonicalSig} signatures.
    DCHECK(signature_ || v8_flags.wasm_in_js_inlining_opt);
  }

  void Run();

  // Returns the input type for the operation or bottom if the operation shall
  // always trap.
  wasm::ValueType GetInputTypeOrSentinelType(OpIndex op) const {
    auto iter = input_type_map_.find(op);
    DCHECK_NE(iter, input_type_map_.end());
    return iter->second;
  }

  // The outcome of a type check on a diamond Phi (see {DiamondPhi}) for each
  // direction of the Branch. If both outcomes are equal, the check is a
  // constant. Otherwise {condition} decides it.
  struct DiamondTypeCheck {
    V<Word32> condition;
    bool if_true;
    bool if_false;
  };

  // If {type_check} tests a diamond Phi and the type of each arm decides the
  // check statically, returns the outcome per arm. {current_type} is the type
  // of the Phi at {type_check}. An arm that {current_type} rules out cannot
  // have produced the value, so the outcome of the other arm is used for it.
  std::optional<DiamondTypeCheck> TryFoldDiamondTypeCheck(
      const WasmTypeCheckOp& type_check, wasm::ValueType current_type) const;

 private:
  using TypeSnapshotTable = SparseOpIndexSnapshotTable<wasm::ValueType>;
  using Snapshot = TypeSnapshotTable::Snapshot;
  using MaybeSnapshot = TypeSnapshotTable::MaybeSnapshot;

  // A Phi that merges the two arms of a Branch:
  //
  //                 dom: Branch(condition)
  //            if_true /            \ if_false
  //    v1: if_true_type              v2: if_false_type
  //                    \            /
  //                  phi = Phi(v1, v2)
  //
  // Each arm may contain further control flow. The type of the Phi is the
  // union of the types of the arms, which is often too coarse to decide a type
  // check on the Phi. The types of the arms may decide it per arm, and
  // {condition} then tells which arm the value came from.
  struct DiamondPhi {
    V<Word32> condition;
    wasm::ValueType if_true_type;
    wasm::ValueType if_false_type;
  };

  void StartNewSnapshotFor(const Block& block);
  void ProcessOperations(const Block& block);
  void ProcessBlock(const Block& block);
  void ProcessBranchOnTarget(const BranchOp& branch, const Block& target);
  // Refines the type of the object of {check} on the given edge of {branch}
  // if the object is a diamond Phi: narrowing the type of each arm separately
  // is more precise than narrowing their union. Returns false if it did not
  // refine the type, so that the caller has to.
  bool RefineDiamondPhiOnBranch(const WasmTypeCheckOp& check,
                                const BranchOp& branch, bool is_true_branch);

  void ProcessTypeCast(const WasmTypeCastOp& type_cast);
  void ProcessTypeCheck(const WasmTypeCheckOp& type_check);
  void ProcessAssertNotNull(const AssertNotNullOp& type_cast);
  void ProcessNull(const NullOp& null);
  void ProcessIsNull(const IsNullOp& is_null);
  void ProcessAnyConvertExtern(const AnyConvertExternOp& any_convert_extern);
  void ProcessExternConvertAny(const ExternConvertAnyOp& extern_convert_any);
  void ProcessParameter(const ParameterOp& parameter);
  void ProcessStructGet(const StructGetOp& struct_get);
  void ProcessStructSet(const StructSetOp& struct_set);
  void ProcessStructAtomicRMW(const StructAtomicRMWOp& struct_atomic_rmw);
  void ProcessArrayGet(const ArrayGetOp& array_get);
  void ProcessArrayLength(const ArrayLengthOp& array_length);
  void ProcessArrayAtomicRMW(const ArrayAtomicRMWOp& array_atomic_rmw);
  void ProcessGlobalGet(const GlobalGetOp& global_get);
  void ProcessRefFunc(const WasmRefFuncOp& ref_func);
  void ProcessRefI31(const WasmRefI31Op& ref_i31);
  void ProcessAllocateArray(const WasmAllocateArrayOp& allocate_array);
  void ProcessAllocateStruct(const WasmAllocateStructOp& allocate_struct);
  void ProcessPhi(const PhiOp& phi);
  void TryRecordDiamondPhi(OpIndex phi_idx, wasm::ValueType input0_type,
                           wasm::ValueType input1_type);
  void ProcessTypeAnnotation(const WasmTypeAnnotationOp& type_annotation);

  wasm::ValueType GetTypeForPhiInput(const PhiOp& phi, int input_index);

  void CreateMergeSnapshot(const Block& block);
  bool CreateMergeSnapshot(base::Vector<const Snapshot> predecessors,
                           base::Vector<const bool> reachable);

  // Updates the knowledge in the side table about the type of {object},
  // returning the previous known type. Returns bottom if the refined type is
  // uninhabited. In this case the operation shall always trap.
  wasm::ValueType RefineTypeKnowledge(OpIndex object, wasm::ValueType new_type,
                                      const Operation& op);
  // Updates the knowledge in the side table to be a non-nullable type for
  // {object}, returning the previous known type. Returns bottom if the refined
  // type is uninhabited. In this case the operation shall always trap.
  wasm::ValueType RefineTypeKnowledgeNotNull(OpIndex object,
                                             const Operation& op);

  OpIndex ResolveAliases(OpIndex object) const;
  wasm::ValueType GetResolvedType(OpIndex object) const;
  const DiamondPhi* FindDiamondPhi(OpIndex object) const;

  // Returns the reachability status of a block. For any predecessor, this marks
  // whether the *end* of the block is reachable, for the current block it marks
  // whether the current instruction is reachable. (For successors the
  // reachability is unknown.)
  bool IsReachable(const Block& block) const;

  PipelineData* data_;
  Graph& graph_;
  Zone* phase_zone_;
  const wasm::WasmModule* module_ = data_->wasm_module();
  const wasm::FunctionSig* signature_;
  // Contains the snapshots for all blocks in the CFG.
  TypeSnapshotTable types_table_{phase_zone_};
  // Maps the block id to a snapshot in the table defining the type knowledge
  // at the end of the block.
  FixedBlockSidetable<MaybeSnapshot> block_to_snapshot_{graph_.block_count(),
                                                        phase_zone_};

  // Tracks reachability of blocks throughout the analysis. Marking a block as
  // unreachable means that the block in question is unreachable from the
  // current "point of view" of the analysis, e.g. marking the current block as
  // "unreachable" means that from "now on" all succeeding statements can treat
  // it as unreachable, not that the beginning of the block was unreachable.
  BitVector block_is_unreachable_{static_cast<int>(graph_.block_count()),
                                  phase_zone_};

  const Block* current_block_ = nullptr;
  // For any operation that could potentially be refined, this map stores an
  // entry to the inferred input type based on the analysis.
  ZoneUnorderedMap<OpIndex, wasm::ValueType> input_type_map_{phase_zone_};
  // The diamond Phis (see {DiamondPhi}) whose arms have different reference
  // types.
  ZoneAbslFlatHashMap<OpIndex, DiamondPhi> diamond_phis_{phase_zone_};
  // Marker wheteher it is the first time visiting a loop header. In that case,
  // loop phis can only use type information based on the forward edge of the
  // loop. The value is false outside of loop headers.
  bool is_first_loop_header_evaluation_ = false;
};

#include "src/compiler/turboshaft/define-assembler-macros.inc"

template <class Next>
class WasmGCTypedOptimizationReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(WasmGCTypedOptimization)

  void Analyze() {
    analyzer_.Run();
    Next::Analyze();
  }

  void Bind(Block* new_block) {
    Next::Bind(new_block);

    if (v8_flags.wasm_assert_types && __ output_graph().block_count() == 1)
        [[unlikely]] {
      // We are just starting the first block. The instance data parameter is
      // needed for loading the RTT types for the type assertions. All
      // parameters need to be emitted in the beginning of the first block.
      instance_data_ = __ WasmInstanceData();
    }
  }

  void AssertType(V<Object> object_in_old_graph, const wasm::ValueType& type) {
    if (!v8_flags.wasm_assert_types || type == wasm::ValueType()) [[likely]] {
      return;
    }

    if (type.is_shared()) {
      // TODO(mliedtke): Extend this for shared types.
      return;
    }

    if (type == wasm::kWasmBottom) {
      // The analyzer uses kWasmBottom as a sentinel to mark "this operation
      // shall always trap" Therefore, kWasmBottom may indicate that the type is
      // only bottom *after* the operation.
      return;
    }
    // If the type is uninhabited, then simply reaching this code path is a
    // type confusion.
    if (type.is_uninhabited()) {
      __ template CallWasmBuiltin<builtin::WasmTypeAssertionFailed>({});
      // Don't mark it as __ Unreachable() as that would require the caller to
      // handle the special case of reducing into unreachable code.
      return;
    }

    if (type.is_string_view() ||
        (type.is_ref() && type.ref_type_kind() == wasm::RefTypeKind::kCont)) {
      // String views and continuation types aren't castable.
      return;
    }

    // Use the top type (e.g. so that for anyref we always emit a smi check.)
    wasm::ValueType top_type = wasm::ToTopType(type);

    if (top_type == type) {
      // TODO(mliedtke): For kWasmFuncRef we could still check if it is a
      // function reference.
      return;
    }

    OptionalV<Map> rtt;
    if (type.has_index()) {
      V<FixedArray> rtts = __ Load(
          instance_data_.value(), LoadOp::Kind::TaggedBase().Immutable(),
          MemoryRepresentation::TaggedPointer(),
          WasmTrustedInstanceData::kManagedObjectMapsOffset);
      rtt = __ RttCanon(rtts, type.ref_index());
    }

    V<Object> object = __ MapToNewGraph(object_in_old_graph);
    if (type.AsNullable() == top_type) {
      // Only check for null (the lowering doesn't support it otherwise).
      IF (UNLIKELY(__ IsNull(object, top_type))) {
        __ template CallWasmBuiltin<builtin::WasmTypeAssertionFailed>({});
        __ Unreachable();
      }
    } else {
      // Emit full type check.
      SubtypeCheckExactness exactness = GetExactness(module_, type.heap_type());
      WasmTypeCheckConfig config{
          .from = top_type, .to = type, .exactness = exactness};
      V<Word32> is_valid = __ WasmTypeCheck(object, rtt, config);
      IF_NOT (LIKELY(is_valid)) {
        __ template CallWasmBuiltin<builtin::WasmTypeAssertionFailed>({});
        __ Unreachable();
      }
    }
  }

  V<Object> REDUCE_INPUT_GRAPH(WasmTypeCast)(V<Object> op_idx,
                                             const WasmTypeCastOp& cast_op) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphWasmTypeCast(op_idx, cast_op);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    // The static information should also be known to the analyzer. If this is
    // not the case, it indicates that the input operation was not properly
    // typed.
    DCHECK(wasm::IsSubtypeOf(type, cast_op.config.from, module_));

    AssertType(cast_op.object(), type);
    if (type.is_uninhabited()) {
      // We are either already in unreachable code (then this instruction isn't
      // even emitted) or the type analyzer inferred that this instruction will
      // always trap. In either case emitting an unconditional trap to increase
      // the chances of logic errors just leading to wrong behaviors but not
      // resulting in security issues.
      __ WasmTrap(__ MapToNewGraph(cast_op.frame_state()),
                  TrapId::kTrapIllegalCast);
      return OpIndex::Invalid();
    }
    if (type != wasm::ValueType()) {
      CHECK(!type.is_uninhabited());
      CHECK(wasm::IsSameTypeHierarchy(type.heap_type(),
                                      cast_op.config.to.heap_type()));
      bool to_nullable = cast_op.config.to.is_nullable();
      if (wasm::IsHeapSubtypeOf(type.heap_type(), cast_op.config.to.heap_type(),
                                module_) &&
          !IsCastToCustomDescriptor(module_, cast_op.config)) {
        if (to_nullable || type.is_non_nullable()) {
          // The inferred type is already as specific as the cast target, the
          // cast is guaranteed to always succeed and can therefore be removed.
          return __ MapToNewGraph(cast_op.object());
        } else {
          // The inferred heap type is already as specific as the cast target,
          // but the source can be nullable and the target cannot be, so a null
          // check is still required.
          return __ AssertNotNull(__ MapToNewGraph(cast_op.object()),
                                  __ MapToNewGraph(cast_op.frame_state()), type,
                                  TrapId::kTrapIllegalCast);
        }
      }
      if (wasm::HeapTypesUnrelated(type.heap_type(),
                                   cast_op.config.to.heap_type(), module_)) {
        // A cast between unrelated types can only succeed if the argument is
        // null. Otherwise, it always fails.
        V<Word32> non_trapping_condition =
            type.is_nullable() && to_nullable
                ? __ IsNull(__ MapToNewGraph(cast_op.object()), type)
                : __ Word32Constant(0);
        __ TrapIfNot(non_trapping_condition,
                     __ MapToNewGraph(cast_op.frame_state()),
                     TrapId::kTrapIllegalCast);
        if (!to_nullable) {
          __ Unreachable();
        }
        return __ MapToNewGraph(cast_op.object());
      }

      // If the cast resulted in an uninhabitable type, the analyzer should have
      // returned a sentinel (bottom) type as {type}.
      CHECK(!wasm::Intersection(type, cast_op.config.to, module_)
                 .type.is_uninhabited());

      // The cast cannot be replaced. Still, we can refine the source type, so
      // that the lowering could potentially skip null or smi checks.
      wasm::ValueType from_type =
          wasm::Intersection(type, cast_op.config.from, module_).type;
      DCHECK(!from_type.is_uninhabited());
      WasmTypeCheckConfig config{from_type, cast_op.config.to,
                                 cast_op.config.exactness};
      return __ WasmTypeCast(__ MapToNewGraph(cast_op.object()),
                             __ MapToNewGraph(cast_op.rtt()),
                             __ MapToNewGraph(cast_op.frame_state()), config);
    }
    goto no_change;
  }

  V<Word32> REDUCE_INPUT_GRAPH(WasmTypeCheck)(
      V<Word32> op_idx, const WasmTypeCheckOp& type_check) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphWasmTypeCheck(op_idx, type_check);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    // The static information should also be known to the analyzer. If this is
    // not the case, it indicates that the input operation was not properly
    // typed.
    DCHECK(wasm::IsSubtypeOf(type, type_check.config.from, module_));

    AssertType(type_check.object(), type);
    if (type.is_uninhabited()) {
      __ Unreachable();
      return OpIndex::Invalid();
    }
    if (type != wasm::ValueType()) {
      CHECK(!type.is_uninhabited());
      CHECK(wasm::IsSameTypeHierarchy(type.heap_type(),
                                      type_check.config.to.heap_type()));
      bool to_nullable = type_check.config.to.is_nullable();
      // Whether every non-null value of {type} passes the check. When checking
      // for a particular custom descriptor, static types cannot guarantee
      // success.
      bool non_null_passes =
          wasm::IsHeapSubtypeOf(type.heap_type(),
                                type_check.config.to.heap_type(), module_) &&
          !IsCastToCustomDescriptor(module_, type_check.config);
      if (non_null_passes && (to_nullable || type.is_non_nullable())) {
        // The inferred type is guaranteed to be a subtype of the checked type.
        return __ Word32Constant(1);
      }

      // If there isn't a type that matches our known input type and the
      // type_check.config.to type, the type check always fails.
      wasm::ValueType true_type =
          wasm::Intersection(type, type_check.config.to, module_).type;
      if (true_type.is_uninhabited()) {
        return __ Word32Constant(0);
      }

      // Prefer the condition of a diamond over a null check on its Phi: this
      // drops a use of the Phi and lets BranchElimination merge the branches.
      if (auto folded = analyzer_.TryFoldDiamondTypeCheck(type_check, type)) {
        V<Word32> result;
        if (folded->if_true == folded->if_false) {
          result = __ Word32Constant(folded->if_true);
        } else {
          // A Branch tells zero from non-zero; a type check produces 0 or 1.
          // We could avoid these comparisons more often, e.g. by checking
          // {cond}'s operation here or by teaching
          // {MachineOptimizationReducer::IsBit} about Phis of bits.
          V<Word32> cond = __ MapToNewGraph(folded->condition);
          result =
              folded->if_true ? __ IsNonZero(cond) : __ Word32Equal(cond, 0);
        }
        if (v8_flags.wasm_assert_types) [[unlikely]] {
          V<Word32> actual = __ WasmTypeCheck(
              __ MapToNewGraph(type_check.object()),
              __ MapToNewGraph(type_check.rtt()), type_check.config);
          IF_NOT (LIKELY(__ Word32Equal(result, actual))) {
            __ template CallWasmBuiltin<builtin::WasmTypeAssertionFailed>({});
            __ Unreachable();
          }
        }
        return result;
      }

      if (non_null_passes) {
        // The inferred type is guaranteed to be a subtype of the checked type
        // if it is not null.
        return __ Word32Equal(
            __ IsNull(__ MapToNewGraph(type_check.object()), type), 0);
      }
      if (true_type.is_none_type()) {
        // The only value matching both {type} and {to} is null.
        DCHECK(to_nullable && type.is_nullable());
        return __ IsNull(__ MapToNewGraph(type_check.object()), type);
      }

      // The check cannot be replaced. Still, we can refine the source type, so
      // that the lowering could potentially skip null or smi checks.
      wasm::ValueType from_type =
          wasm::Intersection(type, type_check.config.from, module_).type;
      DCHECK(!from_type.is_uninhabited());
      WasmTypeCheckConfig config{from_type, type_check.config.to,
                                 type_check.config.exactness};
      return __ WasmTypeCheck(__ MapToNewGraph(type_check.object()),
                              __ MapToNewGraph(type_check.rtt()), config);
    }
    goto no_change;
  }

  V<Object> REDUCE_INPUT_GRAPH(AssertNotNull)(
      V<Object> op_idx, const AssertNotNullOp& assert_not_null) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphAssertNotNull(op_idx, assert_not_null);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(assert_not_null.object(), type);
    if (type.is_uninhabited()) {
      // We are either already in unreachable code (then this instruction isn't
      // even emitted) or the type analyzer inferred that this instruction will
      // always trap. In either case emitting an unconditional trap to increase
      // the chances of logic errors just leading to wrong behaviors but not
      // resulting in security issues.
      __ WasmTrap(__ MapToNewGraph(assert_not_null.frame_state()),
                  assert_not_null.trap_id);
      return OpIndex::Invalid();
    }
    if (type.is_non_nullable()) {
      return __ MapToNewGraph(assert_not_null.object());
    }
    goto no_change;
  }

  V<Word32> REDUCE_INPUT_GRAPH(IsNull)(V<Word32> op_idx,
                                       const IsNullOp& is_null) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphIsNull(op_idx, is_null);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(is_null.object(), type);
    if (type.is_uninhabited()) {
      __ Unreachable();
      return OpIndex::Invalid();
    }
    if (type.is_non_nullable()) {
      return __ Word32Constant(0);
    }
    if (type != wasm::ValueType() &&
        wasm::ToNullSentinel({type, module_}) == type) {
      return __ Word32Constant(1);
    }
    goto no_change;
  }

  V<Object> REDUCE_INPUT_GRAPH(WasmTypeAnnotation)(
      V<Object> op_idx, const WasmTypeAnnotationOp& type_annotation) {
    AssertType(type_annotation.value(), type_annotation.type);
    // Remove type annotation operations as they are not needed any more.
    return __ MapToNewGraph(type_annotation.value());
  }

  V<Any> REDUCE_INPUT_GRAPH(StructGet)(V<Any> op_idx,
                                       const StructGetOp& struct_get) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphStructGet(op_idx, struct_get);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(struct_get.object(), type);
    if (type.is_uninhabited()) {
      // We are either already in unreachable code (then this instruction isn't
      // even emitted) or the type analyzer inferred that this instruction will
      // always trap. In either case emitting an unconditional trap to increase
      // the chances of logic errors just leading to wrong behaviors but not
      // resulting in security issues.
      __ WasmTrap(__ MapToNewGraph(struct_get.frame_state()),
                  TrapId::kTrapNullDereference);
      return OpIndex::Invalid();
    }
    // Remove the null check if it is known to be not null.
    if (struct_get.null_check == kWithNullCheck && type.is_non_nullable()) {
      return __ StructGet(__ MapToNewGraph(struct_get.object()),
                          struct_get.type, struct_get.type_index,
                          struct_get.field_index, struct_get.is_signed,
                          kWithoutNullCheck, struct_get.memory_order);
    }
    goto no_change;
  }

  V<None> REDUCE_INPUT_GRAPH(StructSet)(V<None> op_idx,
                                        const StructSetOp& struct_set) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphStructSet(op_idx, struct_set);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(struct_set.object(), type);
    if (type.is_uninhabited()) {
      // We are either already in unreachable code (then this instruction isn't
      // even emitted) or the type analyzer inferred that this instruction will
      // always trap. In either case emitting an unconditional trap to increase
      // the chances of logic errors just leading to wrong behaviors but not
      // resulting in security issues.
      __ WasmTrap(__ MapToNewGraph(struct_set.frame_state()),
                  TrapId::kTrapNullDereference);
      return OpIndex::Invalid();
    }
    // Remove the null check if it is known to be not null.
    if (struct_set.null_check == kWithNullCheck && type.is_non_nullable()) {
      __ StructSet(__ MapToNewGraph(struct_set.object()),
                   __ MapToNewGraph(struct_set.value()), struct_set.type,
                   struct_set.type_index, struct_set.field_index,
                   kWithoutNullCheck, struct_set.memory_order,
                   struct_set.write_barrier, struct_set.kind);
      return OpIndex::Invalid();
    }
    goto no_change;
  }

  V<Word32> REDUCE_INPUT_GRAPH(ArrayLength)(V<Word32> op_idx,
                                            const ArrayLengthOp& array_length) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphArrayLength(op_idx, array_length);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(array_length.array(), type);
    if (type.is_uninhabited()) {
      // We are either already in unreachable code (then this instruction isn't
      // even emitted) or the type analyzer inferred that this instruction will
      // always trap. In either case emitting an unconditional trap to increase
      // the chances of logic errors just leading to wrong behaviors but not
      // resulting in security issues.
      __ WasmTrap(__ MapToNewGraph(array_length.frame_state()),
                  TrapId::kTrapNullDereference);
      return OpIndex::Invalid();
    }
    // Remove the null check if it is known to be not null.
    if (array_length.null_check == kWithNullCheck && type.is_non_nullable()) {
      return __ ArrayLength(__ MapToNewGraph(array_length.array()),
                            __ MapToNewGraph(array_length.frame_state()),
                            kWithoutNullCheck, array_length.shared_base);
    }
    goto no_change;
  }

  V<Object> REDUCE_INPUT_GRAPH(AnyConvertExtern)(
      V<Object> op_idx, const AnyConvertExternOp& any_convert_extern) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphAnyConvertExtern(op_idx, any_convert_extern);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(any_convert_extern.object(), type);

    if (type.is_uninhabited()) {
      __ Unreachable();
      return OpIndex::Invalid();
    }

    if (any_convert_extern.is_nullable && type.is_non_nullable()) {
      return __ AnyConvertExtern(__ MapToNewGraph(any_convert_extern.object()),
                                 any_convert_extern.is_shared, false);
    }
    goto no_change;
  }

  V<Object> REDUCE_INPUT_GRAPH(ExternConvertAny)(
      V<Object> op_idx, const ExternConvertAnyOp& extern_convert_any) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphExternConvertAny(op_idx, extern_convert_any);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    const wasm::ValueType type = analyzer_.GetInputTypeOrSentinelType(op_idx);
    AssertType(extern_convert_any.object(), type);

    if (type.is_uninhabited()) {
      __ Unreachable();
      return OpIndex::Invalid();
    }

    if (extern_convert_any.is_nullable && type.is_non_nullable()) {
      return __ ExternConvertAny(__ MapToNewGraph(extern_convert_any.object()),
                                 false);
    }
    goto no_change;
  }

  // TODO(14108): This isn't a type optimization and doesn't fit well into this
  // reducer.
  V<Object> REDUCE(AnyConvertExtern)(V<Object> object, SharedFlag is_shared,
                                     bool is_nullable) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceAnyConvertExtern(object, is_shared, is_nullable);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    if (object.valid()) {
      const ExternConvertAnyOp* externalize =
          __ output_graph().Get(object).template TryCast<ExternConvertAnyOp>();
      if (externalize != nullptr) {
        // Directly return the object as
        // any.convert_extern(extern.convert_any(x)) == x.
        return externalize->object();
      }
    }
    goto no_change;
  }

  V<Word32> REDUCE(WasmI31Get)(V<Smi> input, bool is_signed) {
    LABEL_BLOCK(no_change) { return Next::ReduceWasmI31Get(input, is_signed); }
    if (ShouldSkipOptimizationStep()) goto no_change;

    // Fold i31.get_{s,u}(ref.i31(x)) to 31-bit sign-/zero-extension of x.
    if (const WasmRefI31Op* ref_i31 =
            __ output_graph().Get(input).template TryCast<WasmRefI31Op>()) {
      if (is_signed) {
        V<Word32> shifted = __ Word32ShiftLeft(ref_i31->input(), 1);
        return __ Word32ShiftRightArithmeticShiftOutZeros(shifted, 1);
      }
      return __ Word32BitwiseAnd(ref_i31->input(), 0x7fffffff);
    }
    goto no_change;
  }

 private:
  Graph& graph_ = __ modifiable_input_graph();
  const wasm::WasmModule* module_ = __ data()->wasm_module();
  WasmGCTypeAnalyzer analyzer_{__ data(), graph_, __ phase_zone(),
                               __ data()->wasm_module_sig()};
  OptionalV<WasmTrustedInstanceData> instance_data_;
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_WASM_GC_TYPED_OPTIMIZATION_REDUCER_H_
