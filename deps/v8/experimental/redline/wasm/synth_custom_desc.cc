// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// WebAssembly custom-descriptors synthesis helpers (`struct.new_desc`,
// `struct.new_default_desc`, `ref.get_desc`, `ref.cast_desc_eq`,
// `ref.cast_desc_eq_null`, `br_on_cast_desc_eq`, `br_on_cast_desc_eq_fail`).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

REDLINE_TUNABLE(kSynthDescStructNewWeight, "wasm.synth.desc_struct_new_weight",
                3, 0, 100,
                "weight of struct.new_desc and struct.new_default_desc");
REDLINE_TUNABLE(kSynthDescRefGetWeight, "wasm.synth.desc_ref_get_weight", 2, 0,
                100, "weight of ref.get_desc in EmitInnerCustomDesc");
REDLINE_TUNABLE(kSynthDescCastEqWeight, "wasm.synth.desc_cast_eq_weight", 2, 0,
                100, "weight of ref.cast_desc_eq variants");
REDLINE_TUNABLE(kSynthDescBrOnCastWeight, "wasm.synth.desc_br_on_cast_weight",
                2, 0, 100, "weight of br_on_cast_desc_eq variants");
REDLINE_TUNABLE(kSynthDescTrapNullChance, "wasm.synth.desc_trap_null_chance",
                0.02, 0, 1, "probability of emitting null descriptor operands");
REDLINE_TUNABLE(kSynthDescTrapCastChance, "wasm.synth.desc_trap_cast_chance",
                0.05, 0, 1,
                "probability of emitting non-local trapping ref.cast_desc_eq");
REDLINE_TUNABLE(kSynthDescExactCastChance, "wasm.synth.desc_exact_cast_chance",
                0.5, 0, 1,
                "probability of targeting exact heap types in desc casts");

bool IsValidDescFieldType(const ModuleAnalysis& analysis,
                          ValueType field_type) {
  const ValueType unpacked = field_type.Unpacked();
  if (unpacked.IsNumeric()) {
    return true;
  }
  if (!unpacked.IsRef() || unpacked.shared) {
    return false;
  }
  if (unpacked.kind == ValueTypeKind::kContRef ||
      unpacked.kind == ValueTypeKind::kNoContRef ||
      unpacked.kind == ValueTypeKind::kWaitqueueRef ||
      unpacked.kind == ValueTypeKind::kNoWaitqueueRef ||
      unpacked.kind == ValueTypeKind::kStringViewWtf8 ||
      unpacked.kind == ValueTypeKind::kStringViewWtf16 ||
      unpacked.kind == ValueTypeKind::kStringViewIter) {
    return false;
  }
  if (unpacked.IsIndexedRef()) {
    return unpacked.type_index < analysis.types.size() &&
           !analysis.types[unpacked.type_index].is_shared &&
           analysis.types[unpacked.type_index].kind != TypeDefKind::kCont;
  }
  return true;
}

bool CanAllocDescStruct(const ModuleAnalysis& analysis, uint32_t ti) {
  if (ti >= analysis.types.size()) {
    return false;
  }
  const TypeDefInfo& td = analysis.types[ti];
  if (td.kind != TypeDefKind::kStruct || td.is_shared) {
    return false;
  }
  if (td.has_descriptor) {
    if (td.descriptor_index >= analysis.types.size() ||
        analysis.types[td.descriptor_index].is_shared) {
      return false;
    }
  }
  for (const StructFieldInfo& f : td.fields) {
    if (!IsValidDescFieldType(analysis, f.type)) {
      return false;
    }
  }
  return true;
}

bool AllDescFieldsDefaultable(const TypeDefInfo& td) {
  return std::all_of(
      td.fields.begin(), td.fields.end(),
      [](const StructFieldInfo& f) { return f.type.IsDefaultable(); });
}

// Allocates a non-null `(ref exact ti)` struct or descriptor. Stops descriptor
// chains with `struct.new_default_desc` when `depth <= 0`.
bool EmitExactStructOrDesc(SynthContext& ctx, uint32_t ti, int depth,
                           int chain_budget, std::vector<uint8_t>* out) {
  if (chain_budget <= 0 || !CanAllocDescStruct(ctx.analysis, ti)) {
    return false;
  }
  const TypeDefInfo& td = ctx.analysis.types[ti];
  const bool can_default = AllDescFieldsDefaultable(td);
  const bool use_default = can_default && (depth <= 0 || ctx.rng.Coin());
  if (!use_default && depth <= 0) {
    return false;
  }

  RollbackGuard guard(ctx, out);
  auto emit_desc_arg = [&]() -> bool {
    const uint32_t desc_ti = td.descriptor_index;
    const ValueType exact_desc =
        ValueType::IndexedRef(desc_ti, /*is_nullable=*/false,
                              /*is_exact=*/true);
    std::vector<uint8_t> ht_bytes;
    if (ctx.rng.Chance(kSynthDescTrapNullChance()) &&
        EncodeHeapType(exact_desc, &ht_bytes)) {
      AppendOpcode(ctx, kOpRefNull, out);
      out->insert(out->end(), ht_bytes.begin(), ht_bytes.end());
      return true;
    }
    return EmitExactStructOrDesc(ctx, desc_ti, std::max(0, depth - 1),
                                 chain_budget - 1, out);
  };

  if (td.has_descriptor) {
    if (use_default) {
      if (!emit_desc_arg()) {
        return false;
      }
      AppendOpcode(ctx, kOpStructNewDefaultDesc, out);
      EncodeU32Leb(ti, out);
      guard.Commit();
      return true;
    }
    for (const StructFieldInfo& f : td.fields) {
      if (!EmitValue(ctx, f.type.Unpacked(), std::max(0, depth - 1), out)) {
        return false;
      }
    }
    if (!emit_desc_arg()) {
      return false;
    }
    AppendOpcode(ctx, kOpStructNewDesc, out);
    EncodeU32Leb(ti, out);
    guard.Commit();
    return true;
  }

  if (use_default) {
    AppendOpcode(ctx, kOpStructNewDefault, out);
    EncodeU32Leb(ti, out);
    guard.Commit();
    return true;
  }
  for (const StructFieldInfo& f : td.fields) {
    if (!EmitValue(ctx, f.type.Unpacked(), std::max(0, depth - 1), out)) {
      return false;
    }
  }
  AppendOpcode(ctx, kOpStructNew, out);
  EncodeU32Leb(ti, out);
  guard.Commit();
  return true;
}

std::vector<uint32_t> CollectDescribedStructs(const ModuleAnalysis& analysis) {
  std::vector<uint32_t> out;
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.has_descriptor && CanAllocDescStruct(analysis, ti)) {
      out.push_back(ti);
    }
  }
  return out;
}

std::vector<uint32_t> MatchingWritableLocals(const SynthContext& ctx,
                                             ValueType req) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < ctx.fn.NumLocals(); ++i) {
    if (ctx.fn.IsProtectedLocal(i)) {
      continue;
    }
    const ValueType lt = ctx.fn.LocalType(i);
    if (lt.IsRef() && ctx.analysis.IsSubtypeOf(req, lt) &&
        ctx.analysis.IsSubtypeOf(
            lt, ValueType::IndexedRef(req.type_index, true, req.exact))) {
      out.push_back(i);
    }
  }
  return out;
}

std::vector<uint32_t> MatchingReadableLocals(const SynthContext& ctx,
                                             ValueType req) {
  std::vector<uint32_t> out;
  for (uint32_t i = 0; i < ctx.fn.params.size(); ++i) {
    const ValueType lt = ctx.fn.LocalType(i);
    if (lt.IsRef() && !lt.nullable && ctx.analysis.IsSubtypeOf(lt, req)) {
      out.push_back(i);
    }
  }
  return out;
}

bool EmitRefGetDesc(SynthContext& ctx, uint32_t struct_ti, int depth,
                    std::vector<uint8_t>* out) {
  RollbackGuard guard(ctx, out);
  if (!EmitExactStructOrDesc(ctx, struct_ti, std::max(0, depth - 1), 8, out)) {
    return false;
  }
  AppendOpcode(ctx, kOpRefGetDesc, out);
  EncodeU32Leb(struct_ti, out);
  guard.Commit();
  return true;
}

bool EmitRefCastDescEq(SynthContext& ctx, uint32_t ti, bool allow_null_result,
                       bool exact_imm, int depth, std::vector<uint8_t>* out) {
  const TypeDefInfo& td = ctx.analysis.types[ti];
  const uint32_t desc_ti = td.descriptor_index;
  if (desc_ti >= ctx.analysis.types.size()) {
    return false;
  }
  const ValueType imm_ht =
      ValueType::IndexedRef(ti, /*is_nullable=*/false, exact_imm);
  std::vector<uint8_t> ht_bytes;
  if (!EncodeHeapType(imm_ht, &ht_bytes)) {
    return false;
  }

  const uint32_t cast_op =
      allow_null_result ? kOpRefCastDescEqNull : kOpRefCastDescEq;
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);

  // Reuse one descriptor object across creation and cast when a suitable local
  // exists, so non-null `ref.cast_desc_eq` runs without trapping.
  const ValueType exact_desc =
      ValueType::IndexedRef(desc_ti, /*is_nullable=*/false,
                            /*is_exact=*/true);
  const std::vector<uint32_t> exact_desc_locals =
      MatchingWritableLocals(ctx, exact_desc);
  if (!exact_desc_locals.empty()) {
    const uint32_t dloc = ctx.rng.Pick(exact_desc_locals);
    if (!EmitExactStructOrDesc(ctx, desc_ti, sub_depth, 8, out)) {
      return false;
    }
    AppendOpcode(ctx, kOpLocalSet, out);
    EncodeU32Leb(dloc, out);
    const bool use_default =
        AllDescFieldsDefaultable(td) && (sub_depth <= 0 || ctx.rng.Coin());
    if (!use_default) {
      for (const StructFieldInfo& f : td.fields) {
        if (!EmitValue(ctx, f.type.Unpacked(), sub_depth, out)) {
          return false;
        }
      }
    }
    AppendOpcode(ctx, kOpLocalGet, out);
    EncodeU32Leb(dloc, out);
    AppendOpcode(ctx, use_default ? kOpStructNewDefaultDesc : kOpStructNewDesc,
                 out);
    EncodeU32Leb(ti, out);
    AppendOpcode(ctx, kOpLocalGet, out);
    EncodeU32Leb(dloc, out);
    AppendOpcode(ctx, cast_op, out);
    out->insert(out->end(), ht_bytes.begin(), ht_bytes.end());
    guard.Commit();
    return true;
  }

  // Reuse an existing non-null struct local via `ref.get_desc` when available.
  const ValueType obj_req = ValueType::IndexedRef(ti, false, exact_imm);
  const std::vector<uint32_t> obj_locals = MatchingReadableLocals(ctx, obj_req);
  if (!obj_locals.empty()) {
    const uint32_t oloc = ctx.rng.Pick(obj_locals);
    AppendOpcode(ctx, kOpLocalGet, out);
    EncodeU32Leb(oloc, out);
    AppendOpcode(ctx, kOpLocalGet, out);
    EncodeU32Leb(oloc, out);
    AppendOpcode(ctx, kOpRefGetDesc, out);
    EncodeU32Leb(ti, out);
    AppendOpcode(ctx, cast_op, out);
    out->insert(out->end(), ht_bytes.begin(), ht_bytes.end());
    guard.Commit();
    return true;
  }

  // For nullable `ref.cast_desc_eq_null`, null input avoids runtime traps.
  if (allow_null_result) {
    AppendOpcode(ctx, kOpRefNull, out);
    std::vector<uint8_t> any_ht;
    EncodeHeapType(ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
                   &any_ht);
    out->insert(out->end(), any_ht.begin(), any_ht.end());
    if (!EmitExactStructOrDesc(ctx, desc_ti, sub_depth, 8, out)) {
      return false;
    }
    AppendOpcode(ctx, cast_op, out);
    out->insert(out->end(), ht_bytes.begin(), ht_bytes.end());
    guard.Commit();
    return true;
  }

  // Fallback with an arbitrary descriptor allocation for modules without
  // locals.
  if (!ctx.rng.Chance(kSynthDescTrapCastChance())) {
    return false;
  }
  if (!EmitExactStructOrDesc(ctx, ti, sub_depth, 8, out) ||
      !EmitExactStructOrDesc(ctx, desc_ti, sub_depth, 8, out)) {
    return false;
  }
  AppendOpcode(ctx, cast_op, out);
  out->insert(out->end(), ht_bytes.begin(), ht_bytes.end());
  guard.Commit();
  return true;
}

bool EmitBrOnCastDescAny(SynthContext& ctx, uint32_t ti, bool fail_branch,
                         bool exact_imm, int depth, std::vector<uint8_t>* out) {
  const uint32_t desc_ti = ctx.analysis.types[ti].descriptor_index;
  if (desc_ti >= ctx.analysis.types.size()) {
    return false;
  }
  const ValueType any_ref =
      ValueType::AbstractRef(ValueTypeKind::kAnyRef, true);
  std::vector<uint8_t> bt;
  std::vector<uint8_t> src_ht;
  std::vector<uint8_t> dst_ht;
  if (!EncodeSingleResultBlockType(ctx.analysis, any_ref, &bt) ||
      !EncodeHeapType(any_ref, &src_ht) ||
      !EncodeHeapType(ValueType::IndexedRef(ti, false, exact_imm), &dst_ht)) {
    return false;
  }
  const bool res_null = ctx.rng.Coin();
  const uint8_t flags =
      kBrOnCastSrcNullable | (res_null ? kBrOnCastResNullable : 0);
  const int sub_depth = std::max(0, depth - 1);

  RollbackGuard guard(ctx, out);
  AppendOpcode(ctx, kOpBlock, out);
  out->insert(out->end(), bt.begin(), bt.end());
  if (!EmitValue(ctx, any_ref, sub_depth, out) ||
      !EmitExactStructOrDesc(ctx, desc_ti, sub_depth, 8, out)) {
    return false;
  }
  AppendOpcode(ctx, fail_branch ? kOpBrOnCastDescEqFail : kOpBrOnCastDescEq,
               out);
  out->push_back(flags);
  EncodeU32Leb(0, out);
  out->insert(out->end(), src_ht.begin(), src_ht.end());
  out->insert(out->end(), dst_ht.begin(), dst_ht.end());
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

}  // namespace

bool HasCustomDescriptorValue(const ModuleAnalysis& analysis, ValueType type) {
  if (!type.IsRef() || type.shared) {
    return false;
  }
  for (uint32_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (!CanAllocDescStruct(analysis, ti)) {
      continue;
    }
    if ((td.has_descriptor || td.is_descriptor) &&
        analysis.IsSubtypeOf(ValueType::IndexedRef(ti, false, true), type)) {
      return true;
    }
    if (td.has_descriptor && td.descriptor_index < analysis.types.size() &&
        analysis.IsSubtypeOf(
            ValueType::IndexedRef(td.descriptor_index, false, true), type)) {
      return true;
    }
  }
  return false;
}

bool EmitInnerCustomDesc(SynthContext& ctx, ValueType type, int depth,
                         std::vector<uint8_t>* out) {
  if (!type.IsRef() || type.shared) {
    return false;
  }
  const std::vector<uint32_t> described = CollectDescribedStructs(ctx.analysis);

  enum class OpKind : uint8_t {
    kAlloc,
    kGetDesc,
    kCastDescEq,
    kBrOnCastDesc,
  };
  std::vector<uint32_t> alloc_targets;
  std::vector<uint32_t> get_desc_targets;
  std::vector<uint32_t> cast_targets;
  std::vector<uint32_t> br_targets;

  for (uint32_t ti = 0; ti < ctx.analysis.types.size(); ++ti) {
    const TypeDefInfo& td = ctx.analysis.types[ti];
    if (!CanAllocDescStruct(ctx.analysis, ti)) {
      continue;
    }
    const ValueType exact_t = ValueType::IndexedRef(ti, false, true);
    if ((td.has_descriptor || td.is_descriptor || type.exact) &&
        ctx.analysis.IsSubtypeOf(exact_t, type)) {
      alloc_targets.push_back(ti);
    }
  }
  for (uint32_t ti : described) {
    const uint32_t desc_ti = ctx.analysis.types[ti].descriptor_index;
    const ValueType exact_desc = ValueType::IndexedRef(desc_ti, false, true);
    if (ctx.analysis.IsSubtypeOf(exact_desc, type)) {
      get_desc_targets.push_back(ti);
    }
    const ValueType cast_res =
        ValueType::IndexedRef(ti, type.nullable, type.exact);
    if (ctx.analysis.IsSubtypeOf(cast_res, type)) {
      cast_targets.push_back(ti);
    }
    if (type == ValueType::AbstractRef(ValueTypeKind::kAnyRef, true)) {
      br_targets.push_back(ti);
    }
  }

  std::vector<OpKind> kinds;
  std::vector<double> weights;
  auto add = [&](OpKind k, double w) {
    if (w > 0.0) {
      kinds.push_back(k);
      weights.push_back(w);
    }
  };
  if (!alloc_targets.empty()) {
    add(OpKind::kAlloc, kSynthDescStructNewWeight());
  }
  if (!get_desc_targets.empty()) {
    add(OpKind::kGetDesc, kSynthDescRefGetWeight());
  }
  if (!cast_targets.empty()) {
    add(OpKind::kCastDescEq, kSynthDescCastEqWeight());
  }
  if (!br_targets.empty()) {
    add(OpKind::kBrOnCastDesc, kSynthDescBrOnCastWeight());
  }

  while (!kinds.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    bool ok = false;
    switch (kinds[pick]) {
      case OpKind::kAlloc:
        ok = EmitExactStructOrDesc(ctx, ctx.rng.Pick(alloc_targets), depth, 8,
                                   out);
        break;
      case OpKind::kGetDesc:
        ok = EmitRefGetDesc(ctx, ctx.rng.Pick(get_desc_targets), depth, out);
        break;
      case OpKind::kCastDescEq: {
        const uint32_t ti = ctx.rng.Pick(cast_targets);
        const bool exact_imm =
            type.exact || ctx.rng.Chance(kSynthDescExactCastChance());
        const bool null_res = type.nullable && ctx.rng.Coin();
        ok = EmitRefCastDescEq(ctx, ti, null_res, exact_imm, depth, out);
        break;
      }
      case OpKind::kBrOnCastDesc: {
        const uint32_t ti = ctx.rng.Pick(br_targets);
        const bool exact_imm = ctx.rng.Chance(kSynthDescExactCastChance());
        ok =
            EmitBrOnCastDescAny(ctx, ti, ctx.rng.Coin(), exact_imm, depth, out);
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

bool HasCustomDescriptorVoid(const ModuleAnalysis& analysis) {
  return !CollectDescribedStructs(analysis).empty();
}

bool EmitVoidCustomDesc(SynthContext& ctx, int depth,
                        std::vector<uint8_t>* out) {
  const std::vector<uint32_t> described = CollectDescribedStructs(ctx.analysis);
  if (described.empty()) {
    return false;
  }
  const uint32_t ti = ctx.rng.Pick(described);
  enum class VoidOp : uint8_t {
    kAlloc,
    kGetDesc,
    kCastEq,
    kCastEqNull,
    kBrOnCast,
    kBrOnCastFail,
  };
  std::vector<VoidOp> ops;
  std::vector<double> weights;
  auto add = [&](VoidOp op, double w) {
    if (w > 0.0) {
      ops.push_back(op);
      weights.push_back(w);
    }
  };
  add(VoidOp::kAlloc, kSynthDescStructNewWeight());
  add(VoidOp::kGetDesc, kSynthDescRefGetWeight());
  add(VoidOp::kCastEq, kSynthDescCastEqWeight() * 0.5);
  add(VoidOp::kCastEqNull, kSynthDescCastEqWeight() * 0.5);
  add(VoidOp::kBrOnCast, kSynthDescBrOnCastWeight() * 0.5);
  add(VoidOp::kBrOnCastFail, kSynthDescBrOnCastWeight() * 0.5);

  const bool exact_imm = ctx.rng.Chance(kSynthDescExactCastChance());
  while (!ops.empty()) {
    const size_t pick = ctx.rng.Weighted(weights);
    RollbackGuard guard(ctx, out);
    bool ok = false;
    switch (ops[pick]) {
      case VoidOp::kAlloc:
        ok = EmitExactStructOrDesc(ctx, ti, depth, 8, out);
        break;
      case VoidOp::kGetDesc:
        ok = EmitRefGetDesc(ctx, ti, depth, out);
        break;
      case VoidOp::kCastEq:
        ok = EmitRefCastDescEq(ctx, ti, false, exact_imm, depth, out);
        break;
      case VoidOp::kCastEqNull:
        ok = EmitRefCastDescEq(ctx, ti, true, exact_imm, depth, out);
        break;
      case VoidOp::kBrOnCast:
        ok = EmitBrOnCastDescAny(ctx, ti, false, exact_imm, depth, out);
        break;
      case VoidOp::kBrOnCastFail:
        ok = EmitBrOnCastDescAny(ctx, ti, true, exact_imm, depth, out);
        break;
    }
    if (ok) {
      AppendOpcode(ctx, kOpDrop, out);
      guard.Commit();
      return true;
    }
    ops.erase(ops.begin() + static_cast<ptrdiff_t>(pick));
    weights.erase(weights.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
