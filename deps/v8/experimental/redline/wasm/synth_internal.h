// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Internal synthesis helpers defined across `wasm/synth*.cc`. This header
// exposes only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_INTERNAL_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_INTERNAL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <unordered_set>
#include <vector>

#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {
namespace detail {

struct RollbackGuard {
  std::vector<uint8_t>* out;
  std::vector<uint32_t>* ops;
  uint32_t* extra_i32_locals;
  EhFlavor* eh_flavor;
  size_t saved_out;
  size_t saved_ops;
  uint32_t saved_locals;
  EhFlavor saved_eh_flavor;
  bool committed = false;

  RollbackGuard(SynthContext& ctx, std::vector<uint8_t>* buf)
      : out(buf),
        ops(ctx.emitted_opcodes),
        extra_i32_locals(ctx.extra_i32_locals),
        eh_flavor(&ctx.eh_flavor),
        saved_out(buf->size()),
        saved_ops(ops != nullptr ? ops->size() : 0),
        saved_locals(extra_i32_locals != nullptr ? *extra_i32_locals : 0),
        saved_eh_flavor(ctx.eh_flavor) {}

  RollbackGuard(const RollbackGuard&) = delete;
  RollbackGuard& operator=(const RollbackGuard&) = delete;

  ~RollbackGuard() {
    if (!committed) {
      out->resize(saved_out);
      if (ops != nullptr) {
        ops->resize(saved_ops);
      }
      if (extra_i32_locals != nullptr) {
        *extra_i32_locals = saved_locals;
      }
      *eh_flavor = saved_eh_flavor;
    }
  }

  void Commit() { committed = true; }
};

// Resets `ctx.eh_flavor` when the outermost synthesis call exits.
struct TopLevelEhScope {
  SynthContext& ctx;
  EhFlavor entry_flavor;
  bool is_root;

  explicit TopLevelEhScope(SynthContext& c)
      : ctx(c), entry_flavor(c.eh_flavor), is_root(c.eh_scope_depth == 0) {
    ++ctx.eh_scope_depth;
  }

  TopLevelEhScope(const TopLevelEhScope&) = delete;
  TopLevelEhScope& operator=(const TopLevelEhScope&) = delete;

  ~TopLevelEhScope() {
    --ctx.eh_scope_depth;
    if (is_root) {
      ctx.eh_flavor = entry_flavor;
    }
  }
};

inline bool CanUseLegacyEh(const SynthContext& ctx) {
  return !ctx.analysis.has_exnref && ctx.eh_flavor != EhFlavor::kExnRef;
}

inline bool CanUseExnRef(const SynthContext& ctx) {
  return !ctx.analysis.has_legacy_eh && ctx.eh_flavor != EhFlavor::kLegacy;
}

// Core synthesis primitives defined in `synth.cc`.
void RecordOpcode(SynthContext& ctx, uint32_t opcode);
void AppendOpcode(SynthContext& ctx, uint32_t opcode,
                  std::vector<uint8_t>* out);
void EmitI32Const(SynthContext& ctx, int32_t value, std::vector<uint8_t>* out);
void EmitI64Const(SynthContext& ctx, int64_t value, std::vector<uint8_t>* out);
bool EmitConst(SynthContext& ctx, ValueType type, std::vector<uint8_t>* out);
bool EmitLeaf(SynthContext& ctx, ValueType type, std::vector<uint8_t>* out);
uint32_t SafeAddressMask(uint64_t min_size_bytes);
std::vector<uint32_t> SafeMemories(const ModuleAnalysis& analysis);
const std::vector<uint32_t>& SafeMemoriesCached(const SynthContext& ctx);
bool EmitMaskedAddress(SynthContext& ctx, const MemoryInfo& mem, int depth,
                       std::vector<uint8_t>* out, uint32_t align_log2 = 0);
bool EmitBoundedIndex(SynthContext& ctx, bool is_64, uint32_t limit_exclusive,
                      int depth, std::vector<uint8_t>* out);
uint32_t SafeAddressMaskForSpan(uint64_t min_size_bytes, uint64_t span_bytes);
std::vector<uint32_t> SafeMemoriesForSpan(const ModuleAnalysis& analysis,
                                          uint64_t span_bytes);
std::vector<uint32_t> ExactLocals(const FunctionAnalysis& fn, ValueType type);
bool CanReachFnCached(const SynthContext& ctx, uint32_t from_func);
const std::vector<uint32_t>& AnyCalleesCached(const SynthContext& ctx);
const std::vector<uint32_t>& MatchingCallees(const SynthContext& ctx,
                                             ValueType result_type);
bool EmitCallTo(SynthContext& ctx, uint32_t callee, int depth,
                std::vector<uint8_t>* out, bool drop_results = false);

// Atomic synthesis primitives defined in `synth_atomics.cc`.
bool HasAtomicLoadOrRmw(const SynthContext& ctx, ValueType type);
bool EmitInnerAtomic(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out);
bool EmitVoidAtomic(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// Memory misc and bulk-memory primitives defined in `synth_memory.cc`.
bool HasMemorySizeOrGrow(const ModuleAnalysis& analysis, ValueType type);
bool EmitInnerMemory(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out);
bool HasBulkMemory(const ModuleAnalysis& analysis);
bool EmitVoidBulkMemory(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out);

// Table and element-segment primitives defined in `synth_table.cc`.
bool HasTableValue(const ModuleAnalysis& analysis, ValueType type);
bool EmitInnerTable(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out);
bool HasTableVoid(const ModuleAnalysis& analysis);
bool EmitVoidTable(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// Wide-arithmetic primitives defined in `synth_wide.cc`.
bool EmitInnerWideArithmetic(SynthContext& ctx, int depth,
                             std::vector<uint8_t>* out);
bool EmitVoidWideArithmetic(SynthContext& ctx, int depth,
                            std::vector<uint8_t>* out);
bool EmitTransformWideArithmetic(SynthContext& ctx, int depth,
                                 std::vector<uint8_t>* out);

// GC array-segment primitives defined in `synth_gc_seg.cc`.
bool HasGcArraySegAlloc(const ModuleAnalysis& analysis, ValueType type);
bool EmitInnerGcArraySegAlloc(SynthContext& ctx, ValueType type, int depth,
                              std::vector<uint8_t>* out);
bool HasGcArraySegInit(const ModuleAnalysis& analysis);
bool EmitVoidGcArraySegInit(SynthContext& ctx, int depth,
                            std::vector<uint8_t>* out);

// SIMD 1-operand lane primitives defined in `synth_simd.cc`.
bool HasSimdLaneOp(const SynthContext& ctx, ValueType type);
bool EmitInnerSimdLane(SynthContext& ctx, ValueType type, int depth,
                       std::vector<uint8_t>* out);
bool EmitTransformSimdReplaceLane(SynthContext& ctx, int depth,
                                  std::vector<uint8_t>* out);

// Misc control primitives defined in `synth_misc.cc`.
bool EmitVoidUnreachable(SynthContext& ctx, int depth,
                         std::vector<uint8_t>* out);
bool EmitVoidThrowRef(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// GC synthesis primitives defined in `synth_gc.cc`.
struct RefSource {
  bool is_global = false;
  uint32_t index = 0;
  ValueType type;
};

bool IsBottomRef(ValueType t);
bool IsValidStorageType(const ModuleAnalysis& analysis, ValueType storage);
bool CanDefaultAllocStruct(const ModuleAnalysis& analysis, uint32_t ti);
bool CanAllocStruct(const ModuleAnalysis& analysis, uint32_t ti);
bool CanAllocArray(const ModuleAnalysis& analysis, uint32_t ti);
std::vector<RefSource> ExistingRefSources(const SynthContext& ctx,
                                          ValueType target_type);
void EmitRefSourceGet(SynthContext& ctx, const RefSource& src,
                      std::vector<uint8_t>* out);
bool EmitFreshStruct(SynthContext& ctx, uint32_t ti, int depth,
                     std::vector<uint8_t>* out);
bool EmitFreshArray(SynthContext& ctx, uint32_t ti, uint32_t min_len, int depth,
                    std::vector<uint8_t>* out, uint32_t* out_len = nullptr);
std::vector<uint32_t> MatchingDeclaredFuncRefs(const ModuleAnalysis& analysis,
                                               ValueType type);
std::vector<ValueType> StrictSupertypesOf(const ModuleAnalysis& analysis,
                                          ValueType type);
bool HasZeroDepthGcLeaf(const ModuleAnalysis& analysis, ValueType type);
bool EmitZeroDepthGcLeaf(SynthContext& ctx, ValueType type,
                         std::vector<uint8_t>* out);
bool EmitInnerGcAlloc(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out);
bool EmitInnerGcI31(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out);
bool EmitInnerGcConvert(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out);
bool EmitInnerGcCast(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out);
bool EmitInnerGcNonNull(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out);
bool HasAnyGcGet(const SynthContext& ctx, ValueType type);
bool HasExistingRefSourceCached(const SynthContext& ctx, uint32_t ti);
bool EmitInnerGcGet(SynthContext& ctx, ValueType type, int depth,
                    std::vector<uint8_t>* out);
bool EmitInnerGcTest(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool HasMutableStructField(const SynthContext& ctx);
bool HasMutableArray(const ModuleAnalysis& analysis);
bool HasMutableArrayCached(const SynthContext& ctx);
bool EmitVoidGcSet(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool EmitVoidGcArrayBulk(SynthContext& ctx, int depth,
                         std::vector<uint8_t>* out);

// Control-flow, call and exception synthesis defined in `synth_control.cc`.
struct LoopDepthGuard {
  uint32_t* depth;

  explicit LoopDepthGuard(SynthContext& ctx) : depth(&ctx.site_loop_depth) {
    ++(*depth);
  }
  ~LoopDepthGuard() { --(*depth); }
  LoopDepthGuard(const LoopDepthGuard&) = delete;
  LoopDepthGuard& operator=(const LoopDepthGuard&) = delete;
};

struct CallRefTarget {
  bool is_declared_func = false;
  bool is_global = false;
  bool is_nullable = false;
  uint32_t index = 0;
  uint32_t sig_idx = 0;
};

struct CallIndirectTarget {
  uint32_t table_idx = 0;
  uint32_t slot = 0;
  uint32_t sig_idx = 0;
  bool is_table64 = false;
  uint32_t func_index = 0;
};

struct StringConstGlobal {
  uint32_t global_index = 0;
  uint32_t utf16_max = 0;
  uint32_t utf8_max = 0;
  bool empty = true;
  bool ascii_only = false;
  bool utf8_exact = false;
};

// Lazy synthesis cache attached to `SynthContext::cache` for one
// `(analysis, fn)` synthesis sequence.
struct SynthCache {
  static constexpr size_t kNumBuiltinKinds =
      static_cast<size_t>(BuiltinImportKind::kJsPrototypesConfigureAll) + 1;

  struct CalleeQuery {
    ValueType result_type;
    std::vector<uint32_t> callees;
  };
  struct CallRefQuery {
    bool strict = false;
    bool match_fn_results = false;
    std::optional<ValueType> required_result;
    std::vector<CallRefTarget> targets;
  };
  struct CallIndirectQuery {
    bool match_fn_results = false;
    std::optional<ValueType> required_result;
    std::vector<CallIndirectTarget> targets;
  };
  struct BuiltinQuery {
    ValueType type;
    std::vector<uint32_t> funcs;
  };

  const ModuleAnalysis* analysis = nullptr;
  uint32_t fn_index = 0;
  bool allow_pure_builtins = true;
  bool allow_builtins_for_reach = false;

  bool has_safe_memories = false;
  std::vector<uint32_t> safe_memories;

  bool has_reach = false;
  std::vector<uint8_t> can_reach_fn;

  bool has_writable_locals = false;
  std::vector<uint32_t> writable_locals;
  bool has_mut_globals = false;
  std::vector<uint32_t> mut_globals;
  bool has_any_callees = false;
  std::vector<uint32_t> any_callees;
  // Use `std::deque` so references to cached result vectors stay valid when
  // recursive synthesis appends new type queries.
  std::deque<CalleeQuery> matching_callees;

  bool has_valid_tags = false;
  std::vector<uint32_t> valid_tags;
  bool has_multivalue_blocks = false;
  std::vector<uint32_t> multivalue_blocks;
  bool has_reaching_canons = false;
  std::unordered_set<uint32_t> reaching_canon_ids;
  std::vector<int8_t> call_ref_sig_acyclic;
  std::deque<CallRefQuery> call_ref_queries;
  std::deque<CallIndirectQuery> call_indirect_queries;
  bool has_return_call_direct = false;
  std::vector<uint32_t> return_call_direct;

  bool has_existing_indexed_refs = false;
  bool has_none_ref = false;
  bool has_nofunc_ref = false;
  std::unordered_set<uint32_t> existing_ref_canon_ids;
  bool has_mutable_struct_field_computed = false;
  bool has_mutable_struct_field_fresh = false;
  bool has_mutable_struct_field_existing = false;
  bool has_mutable_array_computed = false;
  bool has_mutable_array = false;

  bool has_string_const_globals = false;
  std::vector<StringConstGlobal> string_const_globals[2];
  bool has_pure_builtins_cache = false;
  std::vector<uint32_t> pure_builtins;
  std::deque<BuiltinQuery> value_builtins;
  std::array<uint32_t, kNumBuiltinKinds> first_pure_builtin[2] = {};
};

SynthCache& EnsureSynthCache(const SynthContext& ctx);

void EmitVoidBlockType(std::vector<uint8_t>* out);
bool EncodeSingleResultBlockType(const ModuleAnalysis& analysis, ValueType type,
                                 std::vector<uint8_t>* out);
bool CanSynthBoundedLoop(const SynthContext& ctx);
bool AllocExtraI32Local(SynthContext& ctx, uint32_t* out_local);
const std::vector<CallRefTarget>& CollectCallRefTargets(
    const SynthContext& ctx, std::optional<ValueType> required_result,
    bool match_fn_results);
void EmitCallRefSource(SynthContext& ctx, const CallRefTarget& target,
                       std::vector<uint8_t>* out);
const std::vector<CallIndirectTarget>& CollectCallIndirectTargets(
    const SynthContext& ctx, std::optional<ValueType> required_result,
    bool match_fn_results);
bool EmitInnerLoop(SynthContext& ctx, ValueType type, int depth,
                   std::vector<uint8_t>* out);
bool EmitVoidLoop(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool EmitInnerBranch(SynthContext& ctx, ValueType type, int depth,
                     std::vector<uint8_t>* out);
bool EmitVoidBranch(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool HasMultiValueBlockType(const ModuleAnalysis& analysis);
bool HasMultiValueBlockTypeCached(const SynthContext& ctx);
bool EmitVoidMultiValueBlock(SynthContext& ctx, int depth,
                             std::vector<uint8_t>* out);
bool EmitVoidReturn(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool EmitInnerRefBranch(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out);
bool EmitVoidRefBranch(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool HasSafeCallRef(const SynthContext& ctx, ValueType result_type);
bool EmitInnerCallRef(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out);
bool EmitVoidCallRef(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool HasSafeCallIndirect(const SynthContext& ctx, ValueType result_type);
bool EmitInnerCallIndirect(SynthContext& ctx, ValueType type, int depth,
                           std::vector<uint8_t>* out);
bool EmitVoidCallIndirect(SynthContext& ctx, int depth,
                          std::vector<uint8_t>* out);
bool HasSafeReturnCall(const SynthContext& ctx);
bool EmitVoidReturnCall(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out);
bool HasExceptionSupport(const SynthContext& ctx);
bool HasExceptionSupportCached(const SynthContext& ctx);
bool EmitInnerTryTable(SynthContext& ctx, ValueType type, int depth,
                       std::vector<uint8_t>* out);
bool EmitVoidTryTable(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
void EmitDrops(SynthContext& ctx, size_t count, std::vector<uint8_t>* out);
std::vector<uint32_t> ValidExceptionTags(const ModuleAnalysis& analysis);
const std::vector<uint32_t>& ValidExceptionTagsCached(const SynthContext& ctx);
bool EmitTagThrow(SynthContext& ctx, uint32_t tag_idx, int depth,
                  std::vector<uint8_t>* out);

// Custom-descriptors primitives defined in `synth_custom_desc.cc`.
bool HasCustomDescriptorValue(const ModuleAnalysis& analysis, ValueType type);
bool EmitInnerCustomDesc(SynthContext& ctx, ValueType type, int depth,
                         std::vector<uint8_t>* out);
bool HasCustomDescriptorVoid(const ModuleAnalysis& analysis);
bool EmitVoidCustomDesc(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out);

// Legacy exception-handling primitives defined in `synth_legacy_eh.cc`.
bool EmitInnerLegacyTry(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out);
bool EmitVoidLegacyTry(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// Stringref primitives defined in `synth_stringref.cc`.
bool HasStringRefLeaf(const ModuleAnalysis& analysis, ValueType type);
bool EmitStringRefLeaf(SynthContext& ctx, ValueType type,
                       std::vector<uint8_t>* out);
bool HasStringRefInner(const SynthContext& ctx, ValueType type);
bool EmitInnerStringRef(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out);
bool HasStringRefVoid(const ModuleAnalysis& analysis);
bool EmitVoidStringRef(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// Compile-time builtin synthesis defined in `synth_builtins.cc`.
double BuiltinCallWeight();
double VoidBuiltinCallWeight();
double BuiltinIdiomLoopChance();
bool HasBuiltinValue(const SynthContext& ctx, ValueType type);
bool EmitInnerBuiltin(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out);
bool HasBuiltinVoid(const SynthContext& ctx);
bool EmitVoidBuiltin(SynthContext& ctx, int depth, std::vector<uint8_t>* out);
bool EmitBuiltinCallArgs(SynthContext& ctx, uint32_t callee, int depth,
                         std::vector<uint8_t>* out);
bool EmitCallParams(SynthContext& ctx, std::optional<uint32_t> callee,
                    std::span<const ValueType> params, int depth,
                    std::vector<uint8_t>* out);

}  // namespace detail
}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_INTERNAL_H_
