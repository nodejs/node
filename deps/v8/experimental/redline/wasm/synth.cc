// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/synth.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

using detail::AnyCalleesCached;
using detail::AppendOpcode;
using detail::BuiltinCallWeight;
using detail::CanAllocArray;
using detail::CanAllocStruct;
using detail::CanSynthBoundedLoop;
using detail::EmitBoundedIndex;
using detail::EmitCallParams;
using detail::EmitCallTo;
using detail::EmitConst;
using detail::EmitI32Const;
using detail::EmitI64Const;
using detail::EmitInnerAtomic;
using detail::EmitInnerBranch;
using detail::EmitInnerBuiltin;
using detail::EmitInnerCallIndirect;
using detail::EmitInnerCallRef;
using detail::EmitInnerCustomDesc;
using detail::EmitInnerGcAlloc;
using detail::EmitInnerGcArraySegAlloc;
using detail::EmitInnerGcCast;
using detail::EmitInnerGcConvert;
using detail::EmitInnerGcGet;
using detail::EmitInnerGcI31;
using detail::EmitInnerGcNonNull;
using detail::EmitInnerGcTest;
using detail::EmitInnerLegacyTry;
using detail::EmitInnerLoop;
using detail::EmitInnerMemory;
using detail::EmitInnerRefBranch;
using detail::EmitInnerSimdLane;
using detail::EmitInnerStringRef;
using detail::EmitInnerTable;
using detail::EmitInnerTryTable;
using detail::EmitInnerWideArithmetic;
using detail::EmitLeaf;
using detail::EmitMaskedAddress;
using detail::EmitStringRefLeaf;
using detail::EmitTransformSimdReplaceLane;
using detail::EmitTransformWideArithmetic;
using detail::EmitVoidAtomic;
using detail::EmitVoidBranch;
using detail::EmitVoidBuiltin;
using detail::EmitVoidBulkMemory;
using detail::EmitVoidCallIndirect;
using detail::EmitVoidCallRef;
using detail::EmitVoidCustomDesc;
using detail::EmitVoidGcArrayBulk;
using detail::EmitVoidGcArraySegInit;
using detail::EmitVoidGcSet;
using detail::EmitVoidLegacyTry;
using detail::EmitVoidLoop;
using detail::EmitVoidMultiValueBlock;
using detail::EmitVoidRefBranch;
using detail::EmitVoidReturn;
using detail::EmitVoidReturnCall;
using detail::EmitVoidStringRef;
using detail::EmitVoidTable;
using detail::EmitVoidThrowRef;
using detail::EmitVoidTryTable;
using detail::EmitVoidUnreachable;
using detail::EmitVoidWideArithmetic;
using detail::EmitZeroDepthGcLeaf;
using detail::EncodeSingleResultBlockType;
using detail::EnsureSynthCache;
using detail::ExactLocals;
using detail::HasAnyGcGet;
using detail::HasAtomicLoadOrRmw;
using detail::HasBuiltinValue;
using detail::HasBuiltinVoid;
using detail::HasBulkMemory;
using detail::HasCustomDescriptorValue;
using detail::HasCustomDescriptorVoid;
using detail::HasExceptionSupportCached;
using detail::HasGcArraySegAlloc;
using detail::HasGcArraySegInit;
using detail::HasMemorySizeOrGrow;
using detail::HasMultiValueBlockTypeCached;
using detail::HasMutableArrayCached;
using detail::HasMutableStructField;
using detail::HasSafeCallIndirect;
using detail::HasSafeCallRef;
using detail::HasSafeReturnCall;
using detail::HasSimdLaneOp;
using detail::HasStringRefInner;
using detail::HasStringRefLeaf;
using detail::HasStringRefVoid;
using detail::HasTableValue;
using detail::HasTableVoid;
using detail::HasZeroDepthGcLeaf;
using detail::IsBottomRef;
using detail::MatchingCallees;
using detail::MatchingDeclaredFuncRefs;
using detail::RecordOpcode;
using detail::RollbackGuard;
using detail::SafeAddressMask;
using detail::SafeAddressMaskForSpan;
using detail::SafeMemories;
using detail::SafeMemoriesCached;
using detail::SafeMemoriesForSpan;
using detail::StrictSupertypesOf;
using detail::SynthCache;
using detail::ValidExceptionTagsCached;
using detail::VoidBuiltinCallWeight;

namespace {

constexpr uint64_t kMinSafeMemoryBytes = 16;

REDLINE_TUNABLE(kSynthLeafChance, "wasm.synth.leaf_chance", 0.4, 0, 1,
                "probability that EmitValue picks a leaf above depth 0");
REDLINE_TUNABLE(kSynthConstInterestingChance,
                "wasm.synth.const_interesting_chance", 0.5, 0, 1,
                "probability that a synthesized constant picks an interesting "
                "value");
REDLINE_TUNABLE(kSynthConstRandomRange, "wasm.synth.const_random_range", 1000,
                1, 1000000,
                "magnitude bound for random numeric constants in wasm.synth");

REDLINE_TUNABLE(kSynthLeafConstWeight, "wasm.synth.leaf_const_weight", 4, 0,
                100, "weight of constant leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafLocalWeight, "wasm.synth.leaf_local_weight", 4, 0,
                100, "weight of local.get leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafGlobalWeight, "wasm.synth.leaf_global_weight", 2, 0,
                100, "weight of global.get leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafNullWeight, "wasm.synth.leaf_null_weight", 2, 0, 100,
                "weight of ref.null leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafRefFuncWeight, "wasm.synth.leaf_ref_func_weight", 2,
                0, 100, "weight of ref.func leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafGcDefaultWeight, "wasm.synth.leaf_gc_default_weight",
                2, 0, 100, "weight of zero-depth GC leaves in EmitValue");
REDLINE_TUNABLE(kSynthLeafStringRefWeight, "wasm.synth.leaf_stringref_weight",
                2, 0, 100,
                "weight of zero-depth stringref leaves in EmitValue");

REDLINE_TUNABLE(kSynthInnerOpcodeWeight, "wasm.synth.inner_opcode_weight", 5, 0,
                100, "weight of opcode nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerLoadWeight, "wasm.synth.inner_load_weight", 2, 0,
                100, "weight of load nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerCallWeight, "wasm.synth.inner_call_weight", 2, 0,
                100, "weight of call nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerSelectWeight, "wasm.synth.inner_select_weight", 1, 0,
                100, "weight of select nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerBlockWeight, "wasm.synth.inner_block_weight", 1, 0,
                100, "weight of valued block nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerIfWeight, "wasm.synth.inner_if_weight", 1, 0, 100,
                "weight of valued if/else nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerLoopWeight, "wasm.synth.inner_loop_weight", 1, 0,
                100, "weight of bounded valued loop nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerBranchWeight, "wasm.synth.inner_branch_weight", 1, 0,
                100, "weight of br, br_if and br_table nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerRefBranchWeight,
                "wasm.synth.inner_ref_branch_weight", 2, 0, 100,
                "weight of reference branch nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerRefBranchNonRefScale,
                "wasm.synth.inner_ref_branch_nonref_scale", 0.5, 0, 1,
                "scale applied to inner_ref_branch_weight for non-ref types");
REDLINE_TUNABLE(kSynthInnerCallRefWeight, "wasm.synth.inner_call_ref_weight", 2,
                0, 100, "weight of call_ref nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerCallIndirectWeight,
                "wasm.synth.inner_call_indirect_weight", 2, 0, 100,
                "weight of call_indirect nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerTryTableWeight, "wasm.synth.inner_try_table_weight",
                1, 0, 100, "weight of valued try_table nodes in EmitValue");
REDLINE_TUNABLE(kSynthTypedSelectChance, "wasm.synth.typed_select_chance", 0.35,
                0, 1, "probability of emitting typed select for numeric types");
REDLINE_TUNABLE(kSynthInnerGcAllocWeight, "wasm.synth.inner_gc_alloc_weight", 3,
                0, 100,
                "weight of GC struct and array allocators in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcI31Weight, "wasm.synth.inner_gc_i31_weight", 2, 0,
                100, "weight of ref.i31 nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcConvertWeight,
                "wasm.synth.inner_gc_convert_weight", 4, 0, 100,
                "weight of any and extern conversion nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcCastWeight, "wasm.synth.inner_gc_cast_weight", 2,
                0, 100, "weight of ref.cast nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcNonNullWeight,
                "wasm.synth.inner_gc_non_null_weight", 2, 0, 100,
                "weight of ref.as_non_null nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcGetWeight, "wasm.synth.inner_gc_get_weight", 2, 0,
                100, "weight of GC struct, array and i31 reads in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcTestWeight, "wasm.synth.inner_gc_test_weight", 2,
                0, 100,
                "weight of ref.test, ref.eq and ref.is_null in EmitValue");
REDLINE_TUNABLE(kSynthInnerAtomicWeight, "wasm.synth.inner_atomic_weight", 2, 0,
                100,
                "weight of atomic load, RMW, notify and wait in EmitValue");
REDLINE_TUNABLE(kSynthInnerMemoryWeight, "wasm.synth.inner_memory_weight", 1, 0,
                100, "weight of memory.size and memory.grow in EmitValue");
REDLINE_TUNABLE(kSynthInnerTableWeight, "wasm.synth.inner_table_weight", 2, 0,
                100,
                "weight of table.get, table.size and table.grow in EmitValue");
REDLINE_TUNABLE(kSynthInnerWideWeight, "wasm.synth.inner_wide_weight", 1, 0,
                100, "weight of wide-arithmetic nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerGcArraySegWeight,
                "wasm.synth.inner_gc_array_seg_weight", 2, 0, 100,
                "weight of array.new_data and array.new_elem in EmitValue");
REDLINE_TUNABLE(kSynthInnerSimdLaneWeight, "wasm.synth.inner_simd_lane_weight",
                2, 0, 100, "weight of SIMD lane extract and replace nodes");
REDLINE_TUNABLE(kSynthInnerCustomDescWeight,
                "wasm.synth.inner_custom_desc_weight", 2, 0, 100,
                "weight of valued custom-descriptors nodes in EmitValue");
REDLINE_TUNABLE(kSynthInnerLegacyTryWeight,
                "wasm.synth.inner_legacy_try_weight", 1, 0, 100,
                "weight of valued legacy try blocks in EmitValue");
REDLINE_TUNABLE(kSynthInnerStringRefWeight, "wasm.synth.inner_stringref_weight",
                3, 0, 100, "weight of valued stringref nodes in EmitValue");
REDLINE_TUNABLE(kSynthBlockStmtChance, "wasm.synth.block_stmt_chance", 0.5, 0,
                1, "probability that a valued block prepends a void sequence");

REDLINE_TUNABLE(kSynthVoidDropWeight, "wasm.synth.void_drop_weight", 3, 0, 100,
                "weight of value+drop in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidLocalSetWeight, "wasm.synth.void_local_set_weight", 3,
                0, 100, "weight of local.set in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidGlobalSetWeight, "wasm.synth.void_global_set_weight",
                2, 0, 100, "weight of global.set in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidStoreWeight, "wasm.synth.void_store_weight", 2, 0,
                100, "weight of memory store in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidCallWeight, "wasm.synth.void_call_weight", 2, 0, 100,
                "weight of void call in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidIfWeight, "wasm.synth.void_if_weight", 1, 0, 100,
                "weight of void if in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidBlockWeight, "wasm.synth.void_block_weight", 1, 0,
                100, "weight of void block in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidLoopWeight, "wasm.synth.void_loop_weight", 1, 0, 100,
                "weight of bounded void loop in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidBranchWeight, "wasm.synth.void_branch_weight", 1, 0,
                100,
                "weight of void br, br_if and br_table in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidMultiValueWeight, "wasm.synth.void_multivalue_weight",
                1, 0, 100,
                "weight of type-section block and if in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidReturnWeight, "wasm.synth.void_return_weight", 1, 0,
                100, "weight of conditional return in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidRefBranchWeight, "wasm.synth.void_ref_branch_weight",
                2, 0, 100,
                "weight of void reference branches in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidCallRefWeight, "wasm.synth.void_call_ref_weight", 2,
                0, 100, "weight of void call_ref in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidCallIndirectWeight,
                "wasm.synth.void_call_indirect_weight", 2, 0, 100,
                "weight of void call_indirect in EmitVoidSequence");
REDLINE_TUNABLE(
    kSynthVoidReturnCallWeight, "wasm.synth.void_return_call_weight", 2, 0, 100,
    "weight of conditional return_call variants in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidTryTableWeight, "wasm.synth.void_try_table_weight", 2,
                0, 100, "weight of try_table and throw in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidGcSetWeight, "wasm.synth.void_gc_set_weight", 2, 0,
                100, "weight of struct.set and array.set in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidGcArrayBulkWeight,
                "wasm.synth.void_gc_array_bulk_weight", 2, 0, 100,
                "weight of array.fill and array.copy in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidAtomicWeight, "wasm.synth.void_atomic_weight", 2, 0,
                100, "weight of atomic ops and fence in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidBulkMemoryWeight,
                "wasm.synth.void_bulk_memory_weight", 2, 0, 100,
                "weight of bulk memory instructions in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidTableWeight, "wasm.synth.void_table_weight", 2, 0,
                100,
                "weight of table and elem instructions in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidWideWeight, "wasm.synth.void_wide_weight", 1, 0, 100,
                "weight of wide-arithmetic plus drops in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidGcArraySegWeight,
                "wasm.synth.void_gc_array_seg_weight", 2, 0, 100,
                "weight of array.init_data and array.init_elem in "
                "EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidUnreachableWeight,
                "wasm.synth.void_unreachable_weight", 0.5, 0, 100,
                "weight of guarded unreachable in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidNopWeight, "wasm.synth.void_nop_weight", 0.5, 0, 100,
                "weight of nop in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidThrowRefWeight, "wasm.synth.void_throw_ref_weight", 1,
                0, 100, "weight of caught throw_ref in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidCustomDescWeight,
                "wasm.synth.void_custom_desc_weight", 2, 0, 100,
                "weight of void custom-descriptors nodes in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidLegacyTryWeight, "wasm.synth.void_legacy_try_weight",
                1, 0, 100,
                "weight of void legacy try blocks in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidStringRefWeight, "wasm.synth.void_stringref_weight",
                3, 0, 100,
                "weight of void stringref nodes in EmitVoidSequence");
REDLINE_TUNABLE(kSynthVoidIfElseChance, "wasm.synth.void_if_else_chance", 0.5,
                0, 1, "probability that a void if includes an else branch");

REDLINE_TUNABLE(kSynthTransformUnaryWeight, "wasm.synth.transform_unary_weight",
                2, 0, 100, "weight of unary opcodes in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformBinaryWeight,
                "wasm.synth.transform_binary_weight", 4, 0, 100,
                "weight of binary opcodes in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformWideWeight, "wasm.synth.transform_wide_weight",
                1, 0, 100, "weight of wide arithmetic in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformSimdLaneWeight,
                "wasm.synth.transform_simd_lane_weight", 2, 0, 100,
                "weight of SIMD replace_lane in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformTeeWeight, "wasm.synth.transform_tee_weight", 2,
                0, 100, "weight of local.tee in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformGcCastWeight,
                "wasm.synth.transform_gc_cast_weight", 3, 0, 100,
                "weight of ref.cast in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformGcNonNullWeight,
                "wasm.synth.transform_gc_non_null_weight", 2, 0, 100,
                "weight of ref.as_non_null in EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformGcConvertWeight,
                "wasm.synth.transform_gc_convert_weight", 2, 0, 100,
                "weight of any/extern round-trip conversion in "
                "EmitTopTransform");
REDLINE_TUNABLE(kSynthTransformGcSuperChance,
                "wasm.synth.transform_gc_super_chance", 0.5, 0, 1,
                "probability that ref.cast transform goes via a supertype");

REDLINE_TUNABLE(kSynthTrapDivChance, "wasm.synth.trap_div_chance", 0.05, 0, 1,
                "probability of an unguarded divisor on integer div/rem");
REDLINE_TUNABLE(kSynthTrapConvertChance, "wasm.synth.trap_convert_chance", 0.05,
                0, 1, "probability of allowing trapping float-to-int trunc");
REDLINE_TUNABLE(kSynthUnmaskedMemChance, "wasm.synth.unmasked_mem_chance", 0.0,
                0, 1, "probability of skipping the address mask on memory ops");

bool IsConstValueType(ValueType type) {
  return type.kind == ValueTypeKind::kI32 || type.kind == ValueTypeKind::kI64 ||
         type.kind == ValueTypeKind::kF32 || type.kind == ValueTypeKind::kF64 ||
         type.kind == ValueTypeKind::kV128;
}

void EmitDivisorGuard(SynthContext& ctx, ValueType type,
                      std::vector<uint8_t>* out) {
  if (type.kind == ValueTypeKind::kI32) {
    // Mask sign bit and set bit 0 so the divisor stays in [1, INT32_MAX].
    EmitI32Const(ctx, std::numeric_limits<int32_t>::max(), out);
    AppendOpcode(ctx, kOpI32And, out);
    EmitI32Const(ctx, 1, out);
    AppendOpcode(ctx, kOpI32Or, out);
  } else if (type.kind == ValueTypeKind::kI64) {
    // Mask sign bit and set bit 0 so the divisor stays in [1, INT64_MAX].
    EmitI64Const(ctx, std::numeric_limits<int64_t>::max(), out);
    AppendOpcode(ctx, kOpI64And, out);
    EmitI64Const(ctx, 1, out);
    AppendOpcode(ctx, kOpI64Or, out);
  }
}

void AppendSynthOpcodeBody(SynthContext& ctx, const SynthOpcode& op,
                           std::vector<uint8_t>* out) {
  AppendOpcode(ctx, op.opcode, out);
  if (op.kind == SynthOpKind::kSimdShuffle) {
    for (size_t i = 0; i < kV128Bytes; ++i) {
      out->push_back(static_cast<uint8_t>(ctx.rng.Index(2 * kV128Bytes)));
    }
  }
}

void AppendMemArgOpcode(SynthContext& ctx, const SynthOpcode& op,
                        uint32_t mem_index, std::vector<uint8_t>* out) {
  MemArgInstruction inst;
  inst.opcode_bytes = EncodeOpcode(op.opcode);
  inst.align_log2 = 0;
  inst.mem_index = mem_index;
  inst.has_mem_index = (mem_index != 0);
  inst.offset = 0;
  if (op.kind == SynthOpKind::kMemArgLane) {
    inst.has_lane = true;
    // Lanes 0 and 1 are valid for 8-, 16-, 32- and 64-bit SIMD lane ops.
    inst.lane = static_cast<uint8_t>(ctx.rng.Index(2));
  }
  const std::vector<uint8_t> encoded = EncodeMemArgInstruction(inst);
  out->insert(out->end(), encoded.begin(), encoded.end());
  RecordOpcode(ctx, op.opcode);
}

// Returns locals that are safe to read (`local.get`) and whose type is a
// subtype of `type`. Skips non-parameter non-defaultable locals because they
// can be uninitialized at the insertion point.
std::vector<uint32_t> ReadableLocals(const ModuleAnalysis& analysis,
                                     const FunctionAnalysis& fn,
                                     ValueType type) {
  std::vector<uint32_t> locals;
  const uint32_t count = fn.NumLocals();
  for (uint32_t i = 0; i < count; ++i) {
    const ValueType lt = fn.LocalType(i);
    if (i >= fn.params.size() && !lt.IsDefaultable()) {
      continue;
    }
    if (analysis.IsSubtypeOf(lt, type)) {
      locals.push_back(i);
    }
  }
  return locals;
}

std::vector<uint32_t> ReadableGlobals(const ModuleAnalysis& analysis,
                                      ValueType type) {
  std::vector<uint32_t> globals;
  for (uint32_t i = 0; i < analysis.globals.size(); ++i) {
    if (analysis.IsSubtypeOf(analysis.globals[i].type, type)) {
      globals.push_back(i);
    }
  }
  return globals;
}

const std::vector<uint32_t>& WritableLocalsCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_writable_locals) {
    cache.has_writable_locals = true;
    const uint32_t num_locals = ctx.fn.NumLocals();
    for (uint32_t i = 0; i < num_locals; ++i) {
      if (!ctx.fn.IsProtectedLocal(i)) {
        cache.writable_locals.push_back(i);
      }
    }
  }
  return cache.writable_locals;
}

const std::vector<uint32_t>& MutGlobalsCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_mut_globals) {
    cache.has_mut_globals = true;
    for (uint32_t i = 0; i < ctx.analysis.globals.size(); ++i) {
      if (ctx.analysis.globals[i].mut &&
          !ctx.analysis.globals[i].is_protected_loop_control) {
        cache.mut_globals.push_back(i);
      }
    }
  }
  return cache.mut_globals;
}

}  // namespace

namespace detail {

uint32_t SafeAddressMaskForSpan(uint64_t min_size_bytes, uint64_t span_bytes) {
  if (min_size_bytes < span_bytes) {
    return 0;
  }
  const uint64_t limit = min_size_bytes - span_bytes;
  uint32_t mask = 0;
  for (unsigned bits = 1; bits <= 31; ++bits) {
    const uint64_t candidate = (uint64_t{1} << bits) - 1;
    if (candidate <= limit) {
      mask = static_cast<uint32_t>(candidate);
    } else {
      break;
    }
  }
  return mask;
}

std::vector<uint32_t> SafeMemoriesForSpan(const ModuleAnalysis& analysis,
                                          uint64_t span_bytes) {
  std::vector<uint32_t> indices;
  for (uint32_t i = 0; i < analysis.memories.size(); ++i) {
    if (analysis.memories[i].min_size_bytes >= span_bytes) {
      indices.push_back(i);
    }
  }
  return indices;
}

std::vector<uint32_t> ExactLocals(const FunctionAnalysis& fn, ValueType type) {
  std::vector<uint32_t> locals;
  const uint32_t count = fn.NumLocals();
  for (uint32_t i = 0; i < count; ++i) {
    if (!fn.IsProtectedLocal(i) && fn.LocalType(i) == type) {
      locals.push_back(i);
    }
  }
  return locals;
}

SynthCache& EnsureSynthCache(const SynthContext& ctx) {
  if (ctx.cache == nullptr) {
    ctx.cache = std::make_shared<SynthCache>();
    ctx.cache->analysis = &ctx.analysis;
    ctx.cache->fn_index = ctx.fn.index;
    ctx.cache->allow_pure_builtins = ctx.allow_pure_builtins;
    ctx.cache->allow_builtins_for_reach =
        ctx.allow_pure_builtins && AreBuiltinCallsEnabled();
  } else if (ctx.cache->analysis != &ctx.analysis ||
             ctx.cache->fn_index != ctx.fn.index ||
             ctx.cache->allow_pure_builtins != ctx.allow_pure_builtins) {
    Fatal("EnsureSynthCache: context changed with active SynthCache");
  }
  return *ctx.cache;
}

bool CanReachFnCached(const SynthContext& ctx, uint32_t from_func) {
  const ModuleAnalysis& analysis = ctx.analysis;
  const uint32_t nf = analysis.num_functions;
  if (from_func == ctx.fn.index || from_func >= nf) {
    return true;
  }
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_reach) {
    cache.has_reach = true;
    cache.can_reach_fn.assign(nf, 1);
    const std::vector<uint8_t>& reaches = cache.allow_builtins_for_reach
                                              ? analysis.func_reaches_untrusted
                                              : analysis.func_reaches_all;
    if (reaches.size() >= nf && analysis.call_graph_offsets.size() > nf) {
      std::vector<uint8_t> rev_visited(nf, 0);
      if (ctx.fn.index < nf) {
        // Compute reverse CSR reachability once per context (`O(F + E)`).
        std::vector<uint32_t> rev_deg(nf, 0);
        for (uint32_t u = 0; u < nf; ++u) {
          const uint32_t begin = analysis.call_graph_offsets[u];
          const uint32_t end = analysis.call_graph_offsets[u + 1];
          for (uint32_t e = begin; e < end; ++e) {
            const uint32_t v = analysis.call_graph_edges[e];
            if (v < nf) {
              ++rev_deg[v];
            }
          }
        }
        std::vector<uint32_t> rev_offsets(nf + 1, 0);
        for (uint32_t v = 0; v < nf; ++v) {
          rev_offsets[v + 1] = rev_offsets[v] + rev_deg[v];
        }
        std::vector<uint32_t> rev_edges(rev_offsets[nf]);
        std::vector<uint32_t> cursor = rev_offsets;
        for (uint32_t u = 0; u < nf; ++u) {
          const uint32_t begin = analysis.call_graph_offsets[u];
          const uint32_t end = analysis.call_graph_offsets[u + 1];
          for (uint32_t e = begin; e < end; ++e) {
            const uint32_t v = analysis.call_graph_edges[e];
            if (v < nf) {
              rev_edges[cursor[v]++] = u;
            }
          }
        }
        std::vector<uint32_t> stack = {ctx.fn.index};
        rev_visited[ctx.fn.index] = 1;
        while (!stack.empty()) {
          const uint32_t v = stack.back();
          stack.pop_back();
          for (uint32_t e = rev_offsets[v]; e < rev_offsets[v + 1]; ++e) {
            const uint32_t u = rev_edges[e];
            if (rev_visited[u] == 0) {
              rev_visited[u] = 1;
              stack.push_back(u);
            }
          }
        }
      }
      for (uint32_t u = 0; u < nf; ++u) {
        cache.can_reach_fn[u] =
            (reaches[u] != 0 || rev_visited[u] != 0) ? 1 : 0;
      }
    }
  }
  return cache.can_reach_fn[from_func] != 0;
}

const std::vector<uint32_t>& AnyCalleesCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_any_callees) {
    cache.has_any_callees = true;
    for (uint32_t i = 0; i < ctx.analysis.num_functions; ++i) {
      if (!CanReachFnCached(ctx, i)) {
        cache.any_callees.push_back(i);
      }
    }
  }
  return cache.any_callees;
}

const std::vector<uint32_t>& MatchingCallees(const SynthContext& ctx,
                                             ValueType result_type) {
  SynthCache& cache = EnsureSynthCache(ctx);
  for (const SynthCache::CalleeQuery& entry : cache.matching_callees) {
    if (entry.result_type == result_type) {
      return entry.callees;
    }
  }
  SynthCache::CalleeQuery& entry = cache.matching_callees.emplace_back();
  entry.result_type = result_type;
  for (uint32_t i : AnyCalleesCached(ctx)) {
    const FunctionSigInfo& sig = ctx.analysis.FunctionSig(i);
    if (result_type.kind == ValueTypeKind::kVoid) {
      if (sig.results.empty()) {
        entry.callees.push_back(i);
      }
    } else if (sig.results.size() == 1 &&
               ctx.analysis.IsSubtypeOf(sig.results[0], result_type)) {
      entry.callees.push_back(i);
    }
  }
  return entry.callees;
}

bool EmitCallTo(SynthContext& ctx, uint32_t callee, int depth,
                std::vector<uint8_t>* out, bool drop_results) {
  const FunctionSigInfo& sig = ctx.analysis.FunctionSig(callee);
  RollbackGuard guard(ctx, out);
  const int sub_depth = std::max(0, depth - 1);
  if (!EmitCallParams(ctx, callee, sig.params, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpCall, out);
  EncodeU32Leb(callee, out);
  if (drop_results) {
    for (size_t i = 0; i < sig.results.size(); ++i) {
      AppendOpcode(ctx, kOpDrop, out);
    }
  }
  guard.Commit();
  return true;
}

void RecordOpcode(SynthContext& ctx, uint32_t opcode) {
  if (ctx.emitted_opcodes != nullptr) {
    ctx.emitted_opcodes->push_back(opcode);
  }
}

void AppendOpcode(SynthContext& ctx, uint32_t opcode,
                  std::vector<uint8_t>* out) {
  const std::vector<uint8_t> enc = EncodeOpcode(opcode);
  out->insert(out->end(), enc.begin(), enc.end());
  RecordOpcode(ctx, opcode);
}

void EmitI32Const(SynthContext& ctx, int32_t value, std::vector<uint8_t>* out) {
  AppendOpcode(ctx, kOpI32Const, out);
  EncodeI32Leb(value, out);
}

void EmitI64Const(SynthContext& ctx, int64_t value, std::vector<uint8_t>* out) {
  AppendOpcode(ctx, kOpI64Const, out);
  EncodeI64Leb(value, out);
}

bool EmitConst(SynthContext& ctx, ValueType type, std::vector<uint8_t>* out) {
  Random& r = ctx.rng;
  const int range = kSynthConstRandomRange.AsInt();
  const bool interesting = r.Chance(kSynthConstInterestingChance());

  switch (type.kind) {
    case ValueTypeKind::kI32: {
      const int32_t v = interesting
                            ? PickInterestingI32(r, ctx.interesting_numbers)
                            : static_cast<int32_t>(r.Range(-range, range));
      EmitI32Const(ctx, v, out);
      return true;
    }
    case ValueTypeKind::kI64: {
      const int64_t v = interesting
                            ? PickInterestingI64(r, ctx.interesting_numbers)
                            : r.Range(-range, range);
      EmitI64Const(ctx, v, out);
      return true;
    }
    case ValueTypeKind::kF32: {
      const float v =
          interesting ? PickInterestingF32(r, ctx.interesting_numbers)
                      : static_cast<float>((r.Double() * 2.0 - 1.0) * range);
      AppendOpcode(ctx, kOpF32Const, out);
      AppendU32Le(F32ToBits(v), out);
      return true;
    }
    case ValueTypeKind::kF64: {
      const double v = interesting
                           ? PickInterestingF64(r, ctx.interesting_numbers)
                           : (r.Double() * 2.0 - 1.0) * range;
      AppendOpcode(ctx, kOpF64Const, out);
      AppendU64Le(F64ToBits(v), out);
      return true;
    }
    case ValueTypeKind::kV128: {
      std::array<uint8_t, kV128Bytes> payload{};
      if (interesting) {
        FillInterestingV128(r, ctx.interesting_numbers, &payload);
      } else {
        for (uint8_t& b : payload) {
          b = static_cast<uint8_t>(r.Index(256));
        }
      }
      AppendOpcode(ctx, kOpV128Const, out);
      out->insert(out->end(), payload.begin(), payload.end());
      return true;
    }
    default:
      return false;
  }
}

bool EmitLeaf(SynthContext& ctx, ValueType type, std::vector<uint8_t>* out) {
  enum class LeafKind : uint8_t {
    kConst,
    kLocal,
    kGlobal,
    kRefNull,
    kRefFunc,
    kGcDefault,
    kStringRef,
  };

  const std::vector<uint32_t> locals =
      ReadableLocals(ctx.analysis, ctx.fn, type);
  const std::vector<uint32_t> globals = ReadableGlobals(ctx.analysis, type);
  const std::vector<uint32_t> func_refs =
      MatchingDeclaredFuncRefs(ctx.analysis, type);
  std::vector<uint8_t> null_heap_type;
  const bool can_null =
      type.IsRef() && type.nullable && EncodeHeapType(type, &null_heap_type);

  std::vector<LeafKind> kinds;
  std::vector<double> weights;
  auto add = [&](LeafKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (IsConstValueType(type)) {
    add(LeafKind::kConst, kSynthLeafConstWeight());
  }
  if (!locals.empty()) {
    add(LeafKind::kLocal, kSynthLeafLocalWeight());
  }
  if (!globals.empty()) {
    add(LeafKind::kGlobal, kSynthLeafGlobalWeight());
  }
  if (can_null) {
    add(LeafKind::kRefNull, kSynthLeafNullWeight());
  }
  if (!func_refs.empty()) {
    add(LeafKind::kRefFunc, kSynthLeafRefFuncWeight());
  }
  if (HasZeroDepthGcLeaf(ctx.analysis, type)) {
    add(LeafKind::kGcDefault, kSynthLeafGcDefaultWeight());
  }
  if (HasStringRefLeaf(ctx.analysis, type)) {
    add(LeafKind::kStringRef, kSynthLeafStringRefWeight());
  }
  if (kinds.empty()) {
    return false;
  }

  const LeafKind chosen = kinds[ctx.rng.Weighted(weights)];
  switch (chosen) {
    case LeafKind::kConst:
      return EmitConst(ctx, type, out);
    case LeafKind::kLocal: {
      const uint32_t idx = ctx.rng.Pick(locals);
      AppendOpcode(ctx, kOpLocalGet, out);
      EncodeU32Leb(idx, out);
      return true;
    }
    case LeafKind::kGlobal: {
      const uint32_t idx = ctx.rng.Pick(globals);
      AppendOpcode(ctx, kOpGlobalGet, out);
      EncodeU32Leb(idx, out);
      return true;
    }
    case LeafKind::kRefNull: {
      AppendOpcode(ctx, kOpRefNull, out);
      out->insert(out->end(), null_heap_type.begin(), null_heap_type.end());
      return true;
    }
    case LeafKind::kRefFunc: {
      const uint32_t fi = ctx.rng.Pick(func_refs);
      AppendOpcode(ctx, kOpRefFunc, out);
      EncodeU32Leb(fi, out);
      return true;
    }
    case LeafKind::kGcDefault:
      return EmitZeroDepthGcLeaf(ctx, type, out);
    case LeafKind::kStringRef:
      return EmitStringRefLeaf(ctx, type, out);
  }
  return false;
}

uint32_t SafeAddressMask(uint64_t min_size_bytes) {
  if (min_size_bytes < kMinSafeMemoryBytes) {
    return 0;
  }
  const uint64_t limit = min_size_bytes - kMinSafeMemoryBytes;
  uint32_t mask = 0;
  for (unsigned bits = 1; bits <= 31; ++bits) {
    const uint64_t candidate = (uint64_t{1} << bits) - 1;
    if (candidate <= limit) {
      mask = static_cast<uint32_t>(candidate);
    } else {
      break;
    }
  }
  return mask;
}

std::vector<uint32_t> SafeMemories(const ModuleAnalysis& analysis) {
  return SafeMemoriesForSpan(analysis, kMinSafeMemoryBytes);
}

const std::vector<uint32_t>& SafeMemoriesCached(const SynthContext& ctx) {
  SynthCache& cache = EnsureSynthCache(ctx);
  if (!cache.has_safe_memories) {
    cache.has_safe_memories = true;
    cache.safe_memories = SafeMemories(ctx.analysis);
  }
  return cache.safe_memories;
}

bool EmitMaskedAddress(SynthContext& ctx, const MemoryInfo& mem, int depth,
                       std::vector<uint8_t>* out, uint32_t align_log2) {
  const ValueType addr_type =
      mem.is_memory64 ? ValueType::I64() : ValueType::I32();
  if (!EmitValue(ctx, addr_type, depth, out)) {
    return false;
  }
  // Mask the address whenever atomics require natural alignment.
  if (align_log2 > 0 || !ctx.rng.Chance(kSynthUnmaskedMemChance())) {
    const uint32_t align_mask =
        align_log2 < 31 ? ~((uint32_t{1} << align_log2) - 1u) : 0u;
    const uint32_t mask = SafeAddressMask(mem.min_size_bytes) & align_mask;
    if (mem.is_memory64) {
      EmitI64Const(ctx, static_cast<int64_t>(mask), out);
      AppendOpcode(ctx, kOpI64And, out);
    } else {
      EmitI32Const(ctx, static_cast<int32_t>(mask), out);
      AppendOpcode(ctx, kOpI32And, out);
    }
  }
  return true;
}

bool EmitBoundedIndex(SynthContext& ctx, bool is_64, uint32_t limit_exclusive,
                      int depth, std::vector<uint8_t>* out) {
  if (limit_exclusive <= 1) {
    if (is_64) {
      EmitI64Const(ctx, 0, out);
    } else {
      EmitI32Const(ctx, 0, out);
    }
    return true;
  }
  if (depth <= 0 || ctx.rng.Coin()) {
    const uint32_t val = static_cast<uint32_t>(ctx.rng.Index(limit_exclusive));
    if (is_64) {
      EmitI64Const(ctx, static_cast<int64_t>(val), out);
    } else {
      EmitI32Const(ctx, static_cast<int32_t>(val), out);
    }
    return true;
  }
  uint32_t mask = 0;
  for (unsigned bits = 1; bits <= 31; ++bits) {
    const uint64_t cand = (uint64_t{1} << bits) - 1;
    if (cand < limit_exclusive) {
      mask = static_cast<uint32_t>(cand);
    } else {
      break;
    }
  }
  const ValueType idx_type = is_64 ? ValueType::I64() : ValueType::I32();
  if (!EmitValue(ctx, idx_type, depth, out)) {
    return false;
  }
  if (is_64) {
    EmitI64Const(ctx, static_cast<int64_t>(mask), out);
    AppendOpcode(ctx, kOpI64And, out);
  } else {
    EmitI32Const(ctx, static_cast<int32_t>(mask), out);
    AppendOpcode(ctx, kOpI32And, out);
  }
  return true;
}

}  // namespace detail

namespace {

bool EmitInnerOpcode(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  const bool allow_trapping_trunc = ctx.rng.Chance(kSynthTrapConvertChance());
  std::vector<const SynthOpcode*> cands;
  for (const SynthOpcode& op : AllSynthValueOpcodes()) {
    if (op.results.size() != 1 || op.results[0] != type) {
      continue;
    }
    if (op.requires_fp16 && !ctx.analysis.fp16_enabled) {
      continue;
    }
    if (op.is_trapping_trunc && !allow_trapping_trunc) {
      continue;
    }
    cands.push_back(&op);
  }
  if (cands.empty()) {
    return false;
  }
  const SynthOpcode& op = *ctx.rng.Pick(cands);
  RollbackGuard guard(ctx, out);
  for (size_t i = 0; i < op.params.size(); ++i) {
    if (!EmitValue(ctx, op.params[i], depth - 1, out)) {
      return false;
    }
    if (op.is_div_or_rem && i == 1 && !ctx.rng.Chance(kSynthTrapDivChance())) {
      EmitDivisorGuard(ctx, op.params[i], out);
    }
  }
  AppendSynthOpcodeBody(ctx, op, out);
  guard.Commit();
  return true;
}

bool EmitInnerLoad(SynthContext& ctx, ValueType type, int depth,
                   std::vector<uint8_t>* out) {
  const std::vector<uint32_t>& mems = SafeMemoriesCached(ctx);
  if (mems.empty()) {
    return false;
  }
  std::vector<const SynthOpcode*> cands;
  for (const SynthOpcode& op : AllSynthLoadOpcodes()) {
    if (op.results.size() != 1 || op.results[0] != type) {
      continue;
    }
    if (op.requires_fp16 && !ctx.analysis.fp16_enabled) {
      continue;
    }
    cands.push_back(&op);
  }
  if (cands.empty()) {
    return false;
  }
  const uint32_t mem_index = ctx.rng.Pick(mems);
  const MemoryInfo& mem = ctx.analysis.memories[mem_index];
  const SynthOpcode& op = *ctx.rng.Pick(cands);

  RollbackGuard guard(ctx, out);
  if (!EmitMaskedAddress(ctx, mem, depth - 1, out)) {
    return false;
  }
  // Extra value operands after the address (for example `v128.load*_lane`).
  for (size_t i = 1; i < op.params.size(); ++i) {
    if (!EmitValue(ctx, op.params[i], depth - 1, out)) {
      return false;
    }
  }
  AppendMemArgOpcode(ctx, op, mem_index, out);
  guard.Commit();
  return true;
}

bool EmitInnerSelect(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out) {
  const bool is_numeric = IsConstValueType(type);
  std::vector<uint8_t> encoded_type;
  const bool use_typed =
      (!is_numeric || ctx.rng.Chance(kSynthTypedSelectChance())) &&
      EncodeValueType(type, &encoded_type);
  if (!is_numeric && !use_typed) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, type, depth - 1, out) ||
      !EmitValue(ctx, type, depth - 1, out) ||
      !EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
    return false;
  }
  if (!use_typed) {
    AppendOpcode(ctx, kOpSelect, out);
  } else {
    AppendOpcode(ctx, kOpSelectWithType, out);
    EncodeU32Leb(1, out);
    out->insert(out->end(), encoded_type.begin(), encoded_type.end());
  }
  guard.Commit();
  return true;
}

bool EmitInnerBlock(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out) {
  std::vector<uint8_t> block_type;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &block_type)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  AppendOpcode(ctx, kOpBlock, out);
  out->insert(out->end(), block_type.begin(), block_type.end());
  if (depth > 1 && ctx.rng.Chance(kSynthBlockStmtChance())) {
    EmitVoidSequence(ctx, depth - 1, out);
  }
  if (!EmitValue(ctx, type, depth - 1, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitInnerIf(SynthContext& ctx, ValueType type, int depth,
                 std::vector<uint8_t>* out) {
  std::vector<uint8_t> block_type;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &block_type)) {
    return false;
  }
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpIf, out);
  out->insert(out->end(), block_type.begin(), block_type.end());
  if (!EmitValue(ctx, type, depth - 1, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpElse, out);
  if (!EmitValue(ctx, type, depth - 1, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitInner(SynthContext& ctx, ValueType type, int depth,
               std::vector<uint8_t>* out) {
  enum class InnerKind : uint8_t {
    kOpcode,
    kLoad,
    kCall,
    kBuiltin,
    kCallRef,
    kCallIndirect,
    kSelect,
    kBlock,
    kIf,
    kLoop,
    kBranch,
    kRefBranch,
    kTryTable,
    kGcAlloc,
    kGcI31,
    kGcConvert,
    kGcCast,
    kGcNonNull,
    kGcGet,
    kGcTest,
    kAtomic,
    kMemory,
    kTable,
    kWide,
    kGcArraySeg,
    kSimdLane,
    kCustomDesc,
    kLegacyTry,
    kStringRef,
  };

  std::vector<InnerKind> kinds;
  std::vector<double> weights;
  auto add = [&](InnerKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };

  if (kSynthInnerOpcodeWeight() > 0.0) {
    const bool has_value_op =
        std::any_of(AllSynthValueOpcodes().begin(),
                    AllSynthValueOpcodes().end(), [&](const SynthOpcode& op) {
                      return op.results.size() == 1 && op.results[0] == type &&
                             (!op.requires_fp16 || ctx.analysis.fp16_enabled);
                    });
    if (has_value_op) {
      add(InnerKind::kOpcode, kSynthInnerOpcodeWeight());
    }
  }

  if (kSynthInnerLoadWeight() > 0.0 && !SafeMemoriesCached(ctx).empty()) {
    const bool has_load =
        std::any_of(AllSynthLoadOpcodes().begin(), AllSynthLoadOpcodes().end(),
                    [&](const SynthOpcode& op) {
                      return op.results.size() == 1 && op.results[0] == type &&
                             (!op.requires_fp16 || ctx.analysis.fp16_enabled);
                    });
    if (has_load) {
      add(InnerKind::kLoad, kSynthInnerLoadWeight());
    }
  }

  const std::vector<uint32_t>* callees = nullptr;
  if (kSynthInnerCallWeight() > 0.0) {
    callees = &MatchingCallees(ctx, type);
    if (!callees->empty()) {
      add(InnerKind::kCall, kSynthInnerCallWeight());
    }
  }
  if (BuiltinCallWeight() > 0.0 && ctx.allow_pure_builtins &&
      HasBuiltinValue(ctx, type)) {
    add(InnerKind::kBuiltin, BuiltinCallWeight());
  }
  if (kSynthInnerCallRefWeight() > 0.0 && HasSafeCallRef(ctx, type)) {
    add(InnerKind::kCallRef, kSynthInnerCallRefWeight());
  }
  if (kSynthInnerCallIndirectWeight() > 0.0 && HasSafeCallIndirect(ctx, type)) {
    add(InnerKind::kCallIndirect, kSynthInnerCallIndirectWeight());
  }

  std::vector<uint8_t> scratch;
  if (kSynthInnerSelectWeight() > 0.0 &&
      (IsConstValueType(type) || EncodeValueType(type, &scratch))) {
    add(InnerKind::kSelect, kSynthInnerSelectWeight());
  }
  const double w_block = kSynthInnerBlockWeight();
  const double w_if = kSynthInnerIfWeight();
  const double w_branch = kSynthInnerBranchWeight();
  const double ref_br_w = type.IsRef() ? kSynthInnerRefBranchWeight()
                                       : kSynthInnerRefBranchNonRefScale() *
                                             kSynthInnerRefBranchWeight();
  const double w_loop = kSynthInnerLoopWeight();
  const double w_try_table = kSynthInnerTryTableWeight();
  const double w_legacy_try = kSynthInnerLegacyTryWeight();
  if (w_block > 0.0 || w_if > 0.0 || w_branch > 0.0 || ref_br_w > 0.0 ||
      w_loop > 0.0 || w_try_table > 0.0 || w_legacy_try > 0.0) {
    scratch.clear();
    if (EncodeSingleResultBlockType(ctx.analysis, type, &scratch)) {
      add(InnerKind::kBlock, w_block);
      add(InnerKind::kIf, w_if);
      add(InnerKind::kBranch, w_branch);
      add(InnerKind::kRefBranch, ref_br_w);
      if (w_loop > 0.0 && CanSynthBoundedLoop(ctx)) {
        add(InnerKind::kLoop, w_loop);
      }
      if (w_try_table > 0.0 && HasExceptionSupportCached(ctx)) {
        add(InnerKind::kTryTable, w_try_table);
      }
      if (w_legacy_try > 0.0 && detail::CanUseLegacyEh(ctx) &&
          !ValidExceptionTagsCached(ctx).empty()) {
        add(InnerKind::kLegacyTry, w_legacy_try);
      }
    }
  }
  if (kSynthInnerCustomDescWeight() > 0.0 &&
      HasCustomDescriptorValue(ctx.analysis, type)) {
    add(InnerKind::kCustomDesc, kSynthInnerCustomDescWeight());
  }
  if (kSynthInnerStringRefWeight() > 0.0 && HasStringRefInner(ctx, type)) {
    add(InnerKind::kStringRef, kSynthInnerStringRefWeight());
  }

  if (type.IsRef() && !type.shared && !type.exact) {
    if (kSynthInnerGcAllocWeight() > 0.0) {
      bool has_alloc = false;
      for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
        if (ctx.analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false), type) &&
            (CanAllocStruct(ctx.analysis, ti) ||
             CanAllocArray(ctx.analysis, ti))) {
          has_alloc = true;
          break;
        }
      }
      if (has_alloc) {
        add(InnerKind::kGcAlloc, kSynthInnerGcAllocWeight());
      }
    }
    if (kSynthInnerGcI31Weight() > 0.0 &&
        ctx.analysis.IsSubtypeOf(
            ValueType::AbstractRef(ValueTypeKind::kI31Ref, false), type)) {
      add(InnerKind::kGcI31, kSynthInnerGcI31Weight());
    }
    if (type.kind == ValueTypeKind::kAnyRef ||
        type.kind == ValueTypeKind::kExternRef) {
      add(InnerKind::kGcConvert, kSynthInnerGcConvertWeight());
    }
    if (kSynthInnerGcCastWeight() > 0.0 &&
        ctx.analysis.IsClassifiableRef(type) && !IsBottomRef(type)) {
      scratch.clear();
      if (EncodeHeapType(type, &scratch)) {
        add(InnerKind::kGcCast, kSynthInnerGcCastWeight());
      }
    }
    if (!IsBottomRef(type)) {
      add(InnerKind::kGcNonNull, kSynthInnerGcNonNullWeight());
    }
  }
  if (kSynthInnerGcGetWeight() > 0.0 && HasAnyGcGet(ctx, type)) {
    add(InnerKind::kGcGet, kSynthInnerGcGetWeight());
  }
  if (type == ValueType::I32()) {
    add(InnerKind::kGcTest, kSynthInnerGcTestWeight());
  }
  if (kSynthInnerAtomicWeight() > 0.0 && HasAtomicLoadOrRmw(ctx, type)) {
    add(InnerKind::kAtomic, kSynthInnerAtomicWeight());
  }
  if (kSynthInnerMemoryWeight() > 0.0 &&
      HasMemorySizeOrGrow(ctx.analysis, type)) {
    add(InnerKind::kMemory, kSynthInnerMemoryWeight());
  }
  if (kSynthInnerTableWeight() > 0.0 && HasTableValue(ctx.analysis, type)) {
    add(InnerKind::kTable, kSynthInnerTableWeight());
  }
  if (type == ValueType::I64()) {
    add(InnerKind::kWide, kSynthInnerWideWeight());
  }
  if (kSynthInnerGcArraySegWeight() > 0.0 &&
      HasGcArraySegAlloc(ctx.analysis, type)) {
    add(InnerKind::kGcArraySeg, kSynthInnerGcArraySegWeight());
  }
  if (kSynthInnerSimdLaneWeight() > 0.0 && HasSimdLaneOp(ctx, type)) {
    add(InnerKind::kSimdLane, kSynthInnerSimdLaneWeight());
  }

  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const InnerKind chosen = kinds[pick];
    bool ok = false;
    switch (chosen) {
      case InnerKind::kOpcode:
        ok = EmitInnerOpcode(ctx, type, depth, out);
        break;
      case InnerKind::kLoad:
        ok = EmitInnerLoad(ctx, type, depth, out);
        break;
      case InnerKind::kCall:
        ok = EmitCallTo(ctx, ctx.rng.Pick(*callees), depth, out);
        break;
      case InnerKind::kBuiltin:
        ok = EmitInnerBuiltin(ctx, type, depth, out);
        break;
      case InnerKind::kCallRef:
        ok = EmitInnerCallRef(ctx, type, depth, out);
        break;
      case InnerKind::kCallIndirect:
        ok = EmitInnerCallIndirect(ctx, type, depth, out);
        break;
      case InnerKind::kSelect:
        ok = EmitInnerSelect(ctx, type, depth, out);
        break;
      case InnerKind::kBlock:
        ok = EmitInnerBlock(ctx, type, depth, out);
        break;
      case InnerKind::kIf:
        ok = EmitInnerIf(ctx, type, depth, out);
        break;
      case InnerKind::kLoop:
        ok = EmitInnerLoop(ctx, type, depth, out);
        break;
      case InnerKind::kBranch:
        ok = EmitInnerBranch(ctx, type, depth, out);
        break;
      case InnerKind::kRefBranch:
        ok = EmitInnerRefBranch(ctx, type, depth, out);
        break;
      case InnerKind::kTryTable:
        ok = EmitInnerTryTable(ctx, type, depth, out);
        break;
      case InnerKind::kGcAlloc:
        ok = EmitInnerGcAlloc(ctx, type, depth, out);
        break;
      case InnerKind::kGcI31:
        ok = EmitInnerGcI31(ctx, type, depth, out);
        break;
      case InnerKind::kGcConvert:
        ok = EmitInnerGcConvert(ctx, type, depth, out);
        break;
      case InnerKind::kGcCast:
        ok = EmitInnerGcCast(ctx, type, depth, out);
        break;
      case InnerKind::kGcNonNull:
        ok = EmitInnerGcNonNull(ctx, type, depth, out);
        break;
      case InnerKind::kGcGet:
        ok = EmitInnerGcGet(ctx, type, depth, out);
        break;
      case InnerKind::kGcTest:
        ok = EmitInnerGcTest(ctx, depth, out);
        break;
      case InnerKind::kAtomic:
        ok = EmitInnerAtomic(ctx, type, depth, out);
        break;
      case InnerKind::kMemory:
        ok = EmitInnerMemory(ctx, type, depth, out);
        break;
      case InnerKind::kTable:
        ok = EmitInnerTable(ctx, type, depth, out);
        break;
      case InnerKind::kWide:
        ok = EmitInnerWideArithmetic(ctx, depth, out);
        break;
      case InnerKind::kGcArraySeg:
        ok = EmitInnerGcArraySegAlloc(ctx, type, depth, out);
        break;
      case InnerKind::kSimdLane:
        ok = EmitInnerSimdLane(ctx, type, depth, out);
        break;
      case InnerKind::kCustomDesc:
        ok = EmitInnerCustomDesc(ctx, type, depth, out);
        break;
      case InnerKind::kLegacyTry:
        ok = EmitInnerLegacyTry(ctx, type, depth, out);
        break;
      case InnerKind::kStringRef:
        ok = EmitInnerStringRef(ctx, type, depth, out);
        break;
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

std::vector<ValueType> DropTypePool(const SynthContext& ctx) {
  std::vector<ValueType> pool = {
      ValueType::I32(), ValueType::I64(),  ValueType::F32(),
      ValueType::F64(), ValueType::V128(),
  };
  auto add_unique = [&](const ValueType& t) {
    if (std::ranges::find(pool, t) == pool.end()) {
      pool.push_back(t);
    }
  };
  for (const ValueType& t : ctx.fn.params) {
    add_unique(t);
  }
  for (const ValueType& t : ctx.fn.locals) {
    add_unique(t);
  }
  for (const GlobalInfo& g : ctx.analysis.globals) {
    add_unique(g.type);
  }
  std::vector<uint32_t> structs;
  std::vector<uint32_t> arrays;
  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    if (CanAllocStruct(ctx.analysis, ti)) {
      structs.push_back(ti);
    } else if (CanAllocArray(ctx.analysis, ti)) {
      arrays.push_back(ti);
    }
  }
  if (!structs.empty()) {
    add_unique(ValueType::IndexedRef(ctx.rng.Pick(structs), ctx.rng.Coin()));
  }
  if (!arrays.empty()) {
    add_unique(ValueType::IndexedRef(ctx.rng.Pick(arrays), ctx.rng.Coin()));
  }
  const bool has_ref_context =
      !structs.empty() || !arrays.empty() ||
      !ctx.analysis.declared_func_refs.empty() ||
      std::ranges::any_of(pool, [](const ValueType& t) { return t.IsRef(); });
  if (has_ref_context) {
    add_unique(ValueType::AbstractRef(ValueTypeKind::kAnyRef, ctx.rng.Coin()));
    add_unique(
        ValueType::AbstractRef(ValueTypeKind::kExternRef, ctx.rng.Coin()));
    add_unique(ValueType::AbstractRef(ValueTypeKind::kI31Ref, ctx.rng.Coin()));
    if (!ctx.analysis.declared_func_refs.empty()) {
      add_unique(
          ValueType::AbstractRef(ValueTypeKind::kFuncRef, ctx.rng.Coin()));
    }
  }
  if (ctx.analysis.stringref_enabled) {
    add_unique(
        ValueType::AbstractRef(ValueTypeKind::kStringRef, ctx.rng.Coin()));
    add_unique(ValueType::AbstractRef(ValueTypeKind::kStringViewWtf8, false));
    add_unique(ValueType::AbstractRef(ValueTypeKind::kStringViewWtf16, false));
    add_unique(ValueType::AbstractRef(ValueTypeKind::kStringViewIter, false));
  }
  return pool;
}

bool EmitVoidStore(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  const std::vector<uint32_t>& mems = SafeMemoriesCached(ctx);
  if (mems.empty()) {
    return false;
  }
  std::vector<const SynthOpcode*> cands;
  for (const SynthOpcode& op : AllSynthStoreOpcodes()) {
    if (op.params.size() != 2) {
      continue;
    }
    if (op.requires_fp16 && !ctx.analysis.fp16_enabled) {
      continue;
    }
    cands.push_back(&op);
  }
  if (cands.empty()) {
    return false;
  }
  const uint32_t mem_index = ctx.rng.Pick(mems);
  const MemoryInfo& mem = ctx.analysis.memories[mem_index];
  const SynthOpcode& op = *ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);

  RollbackGuard guard(ctx, out);
  if (!EmitMaskedAddress(ctx, mem, sub_depth, out) ||
      !EmitValue(ctx, op.params[1], sub_depth, out)) {
    return false;
  }
  AppendMemArgOpcode(ctx, op, mem_index, out);
  guard.Commit();
  return true;
}

}  // namespace

bool EmitValue(SynthContext& ctx, ValueType type, int depth,
               std::vector<uint8_t>* out) {
  detail::TopLevelEhScope eh_root(ctx);
  if (type.kind == ValueTypeKind::kVoid || type.kind == ValueTypeKind::kTop ||
      type.kind == ValueTypeKind::kBottom) {
    return false;
  }
  const bool prefer_leaf = depth <= 0 || ctx.rng.Chance(kSynthLeafChance());
  if (prefer_leaf) {
    if (EmitLeaf(ctx, type, out)) {
      return true;
    }
    return depth > 0 && EmitInner(ctx, type, depth, out);
  }
  if (EmitInner(ctx, type, depth, out)) {
    return true;
  }
  return EmitLeaf(ctx, type, out);
}

bool EmitVoidSequence(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  detail::TopLevelEhScope eh_root(ctx);
  enum class VoidKind : uint8_t {
    kDrop,
    kLocalSet,
    kGlobalSet,
    kStore,
    kCall,
    kBuiltin,
    kCallRef,
    kCallIndirect,
    kReturnCall,
    kIf,
    kBlock,
    kLoop,
    kBranch,
    kMultiValue,
    kReturn,
    kRefBranch,
    kTryTable,
    kGcSet,
    kGcArrayBulk,
    kAtomic,
    kBulkMemory,
    kTable,
    kWide,
    kGcArraySegInit,
    kUnreachable,
    kNop,
    kThrowRef,
    kCustomDesc,
    kLegacyTry,
    kStringRef,
  };

  const ValueType kVoidType{ValueTypeKind::kVoid};
  const std::vector<uint32_t>* writable_locals =
      kSynthVoidLocalSetWeight() > 0.0 ? &WritableLocalsCached(ctx) : nullptr;
  const std::vector<uint32_t>* mut_globals =
      kSynthVoidGlobalSetWeight() > 0.0 ? &MutGlobalsCached(ctx) : nullptr;
  const std::vector<uint32_t>* any_callees =
      kSynthVoidCallWeight() > 0.0 ? &AnyCalleesCached(ctx) : nullptr;

  std::vector<VoidKind> kinds;
  std::vector<double> weights;
  auto add = [&](VoidKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  add(VoidKind::kDrop, kSynthVoidDropWeight());
  if (writable_locals != nullptr && !writable_locals->empty()) {
    add(VoidKind::kLocalSet, kSynthVoidLocalSetWeight());
  }
  if (mut_globals != nullptr && !mut_globals->empty()) {
    add(VoidKind::kGlobalSet, kSynthVoidGlobalSetWeight());
  }
  if (kSynthVoidStoreWeight() > 0.0 && !SafeMemoriesCached(ctx).empty() &&
      !AllSynthStoreOpcodes().empty()) {
    add(VoidKind::kStore, kSynthVoidStoreWeight());
  }
  if (any_callees != nullptr && !any_callees->empty()) {
    add(VoidKind::kCall, kSynthVoidCallWeight());
  }
  if (VoidBuiltinCallWeight() > 0.0 && ctx.allow_pure_builtins &&
      HasBuiltinVoid(ctx)) {
    add(VoidKind::kBuiltin, VoidBuiltinCallWeight());
  }
  if (kSynthVoidCallRefWeight() > 0.0 && HasSafeCallRef(ctx, kVoidType)) {
    add(VoidKind::kCallRef, kSynthVoidCallRefWeight());
  }
  if (kSynthVoidCallIndirectWeight() > 0.0 &&
      HasSafeCallIndirect(ctx, kVoidType)) {
    add(VoidKind::kCallIndirect, kSynthVoidCallIndirectWeight());
  }
  if (kSynthVoidReturnCallWeight() > 0.0 && HasSafeReturnCall(ctx)) {
    add(VoidKind::kReturnCall, kSynthVoidReturnCallWeight());
  }
  if (kSynthVoidGcSetWeight() > 0.0 &&
      (HasMutableStructField(ctx) || HasMutableArrayCached(ctx))) {
    add(VoidKind::kGcSet, kSynthVoidGcSetWeight());
  }
  if (kSynthVoidGcArrayBulkWeight() > 0.0 && HasMutableArrayCached(ctx)) {
    add(VoidKind::kGcArrayBulk, kSynthVoidGcArrayBulkWeight());
  }
  add(VoidKind::kAtomic, kSynthVoidAtomicWeight());
  if (kSynthVoidBulkMemoryWeight() > 0.0 && HasBulkMemory(ctx.analysis)) {
    add(VoidKind::kBulkMemory, kSynthVoidBulkMemoryWeight());
  }
  if (kSynthVoidTableWeight() > 0.0 && HasTableVoid(ctx.analysis)) {
    add(VoidKind::kTable, kSynthVoidTableWeight());
  }
  add(VoidKind::kWide, kSynthVoidWideWeight());
  if (kSynthVoidGcArraySegWeight() > 0.0 && HasGcArraySegInit(ctx.analysis)) {
    add(VoidKind::kGcArraySegInit, kSynthVoidGcArraySegWeight());
  }
  add(VoidKind::kUnreachable, kSynthVoidUnreachableWeight());
  add(VoidKind::kNop, kSynthVoidNopWeight());
  if (detail::CanUseExnRef(ctx)) {
    add(VoidKind::kThrowRef, kSynthVoidThrowRefWeight());
  }
  if (depth > 0) {
    add(VoidKind::kIf, kSynthVoidIfWeight());
    add(VoidKind::kBlock, kSynthVoidBlockWeight());
    add(VoidKind::kBranch, kSynthVoidBranchWeight());
    add(VoidKind::kReturn, kSynthVoidReturnWeight());
    add(VoidKind::kRefBranch, kSynthVoidRefBranchWeight());
    if (kSynthVoidLoopWeight() > 0.0 && CanSynthBoundedLoop(ctx)) {
      add(VoidKind::kLoop, kSynthVoidLoopWeight());
    }
    if (kSynthVoidMultiValueWeight() > 0.0 &&
        HasMultiValueBlockTypeCached(ctx)) {
      add(VoidKind::kMultiValue, kSynthVoidMultiValueWeight());
    }
    if (kSynthVoidTryTableWeight() > 0.0 && HasExceptionSupportCached(ctx)) {
      add(VoidKind::kTryTable, kSynthVoidTryTableWeight());
    }
    if (kSynthVoidLegacyTryWeight() > 0.0 && detail::CanUseLegacyEh(ctx) &&
        !ValidExceptionTagsCached(ctx).empty()) {
      add(VoidKind::kLegacyTry, kSynthVoidLegacyTryWeight());
    }
  }
  if (kSynthVoidCustomDescWeight() > 0.0 &&
      HasCustomDescriptorVoid(ctx.analysis)) {
    add(VoidKind::kCustomDesc, kSynthVoidCustomDescWeight());
  }
  if (kSynthVoidStringRefWeight() > 0.0 && HasStringRefVoid(ctx.analysis)) {
    add(VoidKind::kStringRef, kSynthVoidStringRefWeight());
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const VoidKind chosen = kinds[pick];
    bool ok = false;
    switch (chosen) {
      case VoidKind::kDrop: {
        const std::vector<ValueType> pool = DropTypePool(ctx);
        const ValueType type = ctx.rng.Pick(pool);
        RollbackGuard guard(ctx, out);
        if (EmitValue(ctx, type, sub_depth, out)) {
          AppendOpcode(ctx, kOpDrop, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case VoidKind::kLocalSet: {
        const uint32_t idx = ctx.rng.Pick(*writable_locals);
        RollbackGuard guard(ctx, out);
        if (EmitValue(ctx, ctx.fn.LocalType(idx), sub_depth, out)) {
          AppendOpcode(ctx, kOpLocalSet, out);
          EncodeU32Leb(idx, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case VoidKind::kGlobalSet: {
        const uint32_t idx = ctx.rng.Pick(*mut_globals);
        RollbackGuard guard(ctx, out);
        if (EmitValue(ctx, ctx.analysis.globals[idx].type, sub_depth, out)) {
          AppendOpcode(ctx, kOpGlobalSet, out);
          EncodeU32Leb(idx, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case VoidKind::kStore:
        ok = EmitVoidStore(ctx, depth, out);
        break;
      case VoidKind::kCall:
        ok = EmitCallTo(ctx, ctx.rng.Pick(*any_callees), depth, out,
                        /*drop_results=*/true);
        break;
      case VoidKind::kBuiltin:
        ok = EmitVoidBuiltin(ctx, depth, out);
        break;
      case VoidKind::kCallRef:
        ok = EmitVoidCallRef(ctx, depth, out);
        break;
      case VoidKind::kCallIndirect:
        ok = EmitVoidCallIndirect(ctx, depth, out);
        break;
      case VoidKind::kReturnCall:
        ok = EmitVoidReturnCall(ctx, depth, out);
        break;
      case VoidKind::kGcSet:
        ok = EmitVoidGcSet(ctx, depth, out);
        break;
      case VoidKind::kGcArrayBulk:
        ok = EmitVoidGcArrayBulk(ctx, depth, out);
        break;
      case VoidKind::kAtomic:
        ok = EmitVoidAtomic(ctx, depth, out);
        break;
      case VoidKind::kBulkMemory:
        ok = EmitVoidBulkMemory(ctx, depth, out);
        break;
      case VoidKind::kTable:
        ok = EmitVoidTable(ctx, depth, out);
        break;
      case VoidKind::kWide:
        ok = EmitVoidWideArithmetic(ctx, depth, out);
        break;
      case VoidKind::kGcArraySegInit:
        ok = EmitVoidGcArraySegInit(ctx, depth, out);
        break;
      case VoidKind::kUnreachable:
        ok = EmitVoidUnreachable(ctx, depth, out);
        break;
      case VoidKind::kNop:
        AppendOpcode(ctx, kOpNop, out);
        ok = true;
        break;
      case VoidKind::kThrowRef:
        ok = EmitVoidThrowRef(ctx, depth, out);
        break;
      case VoidKind::kLoop:
        ok = EmitVoidLoop(ctx, depth, out);
        break;
      case VoidKind::kBranch:
        ok = EmitVoidBranch(ctx, depth, out);
        break;
      case VoidKind::kMultiValue:
        ok = EmitVoidMultiValueBlock(ctx, depth, out);
        break;
      case VoidKind::kReturn:
        ok = EmitVoidReturn(ctx, depth, out);
        break;
      case VoidKind::kRefBranch:
        ok = EmitVoidRefBranch(ctx, depth, out);
        break;
      case VoidKind::kTryTable:
        ok = EmitVoidTryTable(ctx, depth, out);
        break;
      case VoidKind::kCustomDesc:
        ok = EmitVoidCustomDesc(ctx, depth, out);
        break;
      case VoidKind::kLegacyTry:
        ok = EmitVoidLegacyTry(ctx, depth, out);
        break;
      case VoidKind::kStringRef:
        ok = EmitVoidStringRef(ctx, depth, out);
        break;
      case VoidKind::kIf: {
        std::vector<uint8_t> void_bt;
        if (EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
          RollbackGuard guard(ctx, out);
          if (EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
            AppendOpcode(ctx, kOpIf, out);
            out->insert(out->end(), void_bt.begin(), void_bt.end());
            if (EmitVoidSequence(ctx, sub_depth, out)) {
              bool branches_ok = true;
              if (ctx.rng.Chance(kSynthVoidIfElseChance())) {
                AppendOpcode(ctx, kOpElse, out);
                branches_ok = EmitVoidSequence(ctx, sub_depth, out);
              }
              if (branches_ok) {
                AppendOpcode(ctx, kOpEnd, out);
                guard.Commit();
                ok = true;
              }
            }
          }
        }
        break;
      }
      case VoidKind::kBlock: {
        std::vector<uint8_t> void_bt;
        if (EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
          RollbackGuard guard(ctx, out);
          AppendOpcode(ctx, kOpBlock, out);
          out->insert(out->end(), void_bt.begin(), void_bt.end());
          if (EmitVoidSequence(ctx, sub_depth, out)) {
            AppendOpcode(ctx, kOpEnd, out);
            guard.Commit();
            ok = true;
          }
        }
        break;
      }
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool EmitTopTransform(SynthContext& ctx, ValueType top_type, int depth,
                      std::vector<uint8_t>* out) {
  detail::TopLevelEhScope eh_root(ctx);
  if (top_type.kind == ValueTypeKind::kVoid ||
      top_type.kind == ValueTypeKind::kTop ||
      top_type.kind == ValueTypeKind::kBottom) {
    return false;
  }
  enum class TransformKind : uint8_t {
    kUnary,
    kBinary,
    kWide,
    kSimdLane,
    kLocalTee,
    kGcCast,
    kGcAsNonNull,
    kGcConvert,
  };

  std::vector<const SynthOpcode*> unary_ops;
  std::vector<const SynthOpcode*> binary_ops;
  for (const SynthOpcode& op : AllSynthValueOpcodes()) {
    if (op.results.size() != 1 || op.results[0] != top_type) {
      continue;
    }
    if (op.requires_fp16 && !ctx.analysis.fp16_enabled) {
      continue;
    }
    if (op.params.size() == 1 && op.params[0] == top_type) {
      unary_ops.push_back(&op);
    } else if (op.params.size() == 2 && op.params[0] == top_type) {
      binary_ops.push_back(&op);
    }
  }
  const std::vector<uint32_t> locals = ExactLocals(ctx.fn, top_type);

  std::vector<uint8_t> own_heap_bytes;
  const bool can_gc_cast = ctx.analysis.IsClassifiableRef(top_type) &&
                           (!IsBottomRef(top_type) || top_type.nullable) &&
                           EncodeHeapType(top_type, &own_heap_bytes);
  const bool can_gc_non_null = top_type.IsRef() && !top_type.nullable &&
                               !top_type.shared && !top_type.exact;
  const bool can_gc_convert = !top_type.shared && !top_type.exact &&
                              (top_type.kind == ValueTypeKind::kAnyRef ||
                               top_type.kind == ValueTypeKind::kExternRef);

  std::vector<TransformKind> kinds;
  std::vector<double> weights;
  auto add = [&](TransformKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (!unary_ops.empty()) {
    add(TransformKind::kUnary, kSynthTransformUnaryWeight());
  }
  if (!binary_ops.empty()) {
    add(TransformKind::kBinary, kSynthTransformBinaryWeight());
  }
  if (top_type == ValueType::I64()) {
    add(TransformKind::kWide, kSynthTransformWideWeight());
  }
  if (top_type == ValueType::V128()) {
    add(TransformKind::kSimdLane, kSynthTransformSimdLaneWeight());
  }
  if (!locals.empty()) {
    add(TransformKind::kLocalTee, kSynthTransformTeeWeight());
  }
  if (can_gc_cast) {
    add(TransformKind::kGcCast, kSynthTransformGcCastWeight());
  }
  if (can_gc_non_null) {
    add(TransformKind::kGcAsNonNull, kSynthTransformGcNonNullWeight());
  }
  if (can_gc_convert) {
    add(TransformKind::kGcConvert, kSynthTransformGcConvertWeight());
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    const TransformKind chosen = kinds[pick];
    bool ok = false;
    switch (chosen) {
      case TransformKind::kUnary: {
        const SynthOpcode& op = *ctx.rng.Pick(unary_ops);
        AppendSynthOpcodeBody(ctx, op, out);
        ok = true;
        break;
      }
      case TransformKind::kBinary: {
        const SynthOpcode& op = *ctx.rng.Pick(binary_ops);
        RollbackGuard guard(ctx, out);
        if (EmitValue(ctx, op.params[1], sub_depth, out)) {
          if (op.is_div_or_rem && !ctx.rng.Chance(kSynthTrapDivChance())) {
            EmitDivisorGuard(ctx, op.params[1], out);
          }
          AppendSynthOpcodeBody(ctx, op, out);
          guard.Commit();
          ok = true;
        }
        break;
      }
      case TransformKind::kLocalTee: {
        const uint32_t idx = ctx.rng.Pick(locals);
        AppendOpcode(ctx, kOpLocalTee, out);
        EncodeU32Leb(idx, out);
        ok = true;
        break;
      }
      case TransformKind::kWide:
        ok = EmitTransformWideArithmetic(ctx, depth, out);
        break;
      case TransformKind::kSimdLane:
        ok = EmitTransformSimdReplaceLane(ctx, depth, out);
        break;
      case TransformKind::kGcCast: {
        const uint32_t cast_op =
            top_type.nullable ? kOpRefCastNull : kOpRefCast;
        const std::vector<ValueType> sups =
            StrictSupertypesOf(ctx.analysis, top_type);
        if (!sups.empty() && ctx.rng.Chance(kSynthTransformGcSuperChance())) {
          const ValueType sup = ctx.rng.Pick(sups);
          std::vector<uint8_t> sup_bytes;
          if (EncodeHeapType(sup, &sup_bytes)) {
            AppendOpcode(ctx, cast_op, out);
            out->insert(out->end(), sup_bytes.begin(), sup_bytes.end());
          }
        }
        AppendOpcode(ctx, cast_op, out);
        out->insert(out->end(), own_heap_bytes.begin(), own_heap_bytes.end());
        ok = true;
        break;
      }
      case TransformKind::kGcAsNonNull: {
        AppendOpcode(ctx, kOpRefAsNonNull, out);
        ok = true;
        break;
      }
      case TransformKind::kGcConvert: {
        if (top_type.kind == ValueTypeKind::kAnyRef) {
          AppendOpcode(ctx, kOpExternConvertAny, out);
          AppendOpcode(ctx, kOpAnyConvertExtern, out);
        } else {
          AppendOpcode(ctx, kOpAnyConvertExtern, out);
          AppendOpcode(ctx, kOpExternConvertAny, out);
        }
        ok = true;
        break;
      }
    }
    if (ok) {
      return true;
    }
    kinds.erase(kinds.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace wasm
}  // namespace redline
