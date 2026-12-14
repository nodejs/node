// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Synthesis of guarded `unreachable` and `throw_ref` for `wasm/synth`.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

constexpr uint8_t kCatchAllKind = 0x02;
constexpr uint8_t kCatchAllRefKind = 0x03;

REDLINE_TUNABLE(kSynthTrapUnreachableChance,
                "wasm.synth.trap_unreachable_chance", 0.05, 0, 1,
                "probability of an unguarded condition on unreachable");

bool IsUsableTag(const ModuleAnalysis& analysis, const TagInfo& tag) {
  if (!tag.results.empty()) {
    return false;
  }
  if (tag.sig_index < analysis.types.size() &&
      analysis.types[tag.sig_index].is_shared) {
    return false;
  }
  for (const ValueType& p : tag.params) {
    if (p.shared || p.exact) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool EmitVoidUnreachable(SynthContext& ctx, int depth,
                         std::vector<uint8_t>* out) {
  std::vector<uint8_t> void_bt;
  if (!EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt)) {
    return false;
  }
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  if (ctx.rng.Chance(kSynthTrapUnreachableChance())) {
    if (!EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      return false;
    }
  } else {
    EmitI32Const(ctx, 0, out);
  }
  AppendOpcode(ctx, kOpIf, out);
  out->insert(out->end(), void_bt.begin(), void_bt.end());
  AppendOpcode(ctx, kOpUnreachable, out);
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

bool EmitVoidThrowRef(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  TopLevelEhScope eh_root(ctx);
  if (!CanUseExnRef(ctx)) {
    return false;
  }
  std::vector<uint8_t> void_bt;
  std::vector<uint8_t> exn_bt;
  std::vector<uint8_t> exn_heap;
  const ValueType exn_ref =
      ValueType::AbstractRef(ValueTypeKind::kExnRef, true);
  if (!EncodeBlockType(ValueType{ValueTypeKind::kVoid}, &void_bt) ||
      !EncodeBlockType(exn_ref, &exn_bt) ||
      !EncodeHeapType(exn_ref, &exn_heap)) {
    return false;
  }

  std::vector<uint32_t> usable_tags;
  for (uint32_t i = 0; i < ctx.analysis.tags.size(); ++i) {
    if (IsUsableTag(ctx.analysis, ctx.analysis.tags[i])) {
      usable_tags.push_back(i);
    }
  }

  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  ctx.eh_flavor = EhFlavor::kExnRef;

  // Outer block and try_table catch the re-thrown exception cleanly.
  AppendOpcode(ctx, kOpBlock, out);
  out->insert(out->end(), void_bt.begin(), void_bt.end());
  AppendOpcode(ctx, kOpTryTable, out);
  out->insert(out->end(), void_bt.begin(), void_bt.end());
  EncodeU32Leb(1, out);
  out->push_back(kCatchAllKind);
  EncodeU32Leb(0, out);

  bool emitted_live_throw = false;
  if (!usable_tags.empty()) {
    const uint32_t tag_idx = ctx.rng.Pick(usable_tags);
    const TagInfo& tag = ctx.analysis.tags[tag_idx];
    RollbackGuard inner_guard(ctx, out);
    AppendOpcode(ctx, kOpBlock, out);
    out->insert(out->end(), exn_bt.begin(), exn_bt.end());
    AppendOpcode(ctx, kOpTryTable, out);
    out->insert(out->end(), void_bt.begin(), void_bt.end());
    EncodeU32Leb(1, out);
    out->push_back(kCatchAllRefKind);
    EncodeU32Leb(0, out);
    bool args_ok = true;
    for (const ValueType& param : tag.params) {
      if (!EmitValue(ctx, param, sub_depth, out)) {
        args_ok = false;
        break;
      }
    }
    if (args_ok) {
      AppendOpcode(ctx, kOpThrow, out);
      EncodeU32Leb(tag_idx, out);
      AppendOpcode(ctx, kOpEnd, out);  // end inner try_table
      AppendOpcode(ctx, kOpRefNull, out);
      out->insert(out->end(), exn_heap.begin(), exn_heap.end());
      AppendOpcode(ctx, kOpEnd, out);  // end exnref block
      AppendOpcode(ctx, kOpThrowRef, out);
      inner_guard.Commit();
      emitted_live_throw = true;
    }
  }

  if (!emitted_live_throw) {
    // Guarded fallback when the module declares no usable tag.
    EmitI32Const(ctx, 0, out);
    AppendOpcode(ctx, kOpIf, out);
    out->insert(out->end(), void_bt.begin(), void_bt.end());
    AppendOpcode(ctx, kOpRefNull, out);
    out->insert(out->end(), exn_heap.begin(), exn_heap.end());
    AppendOpcode(ctx, kOpThrowRef, out);
    AppendOpcode(ctx, kOpEnd, out);
  }

  AppendOpcode(ctx, kOpEnd, out);  // end outer try_table
  AppendOpcode(ctx, kOpEnd, out);  // end outer block
  guard.Commit();
  return true;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
