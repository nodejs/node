// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// WebAssembly legacy exception-handling synthesis helpers (`try`, `catch`,
// `catch_all`, `delegate`, `rethrow`).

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

REDLINE_TUNABLE(
    kSynthLegacyTryThrowChance, "wasm.synth.legacy_try_throw_chance", 0.5, 0, 1,
    "probability of emitting a conditional throw inside legacy try");
REDLINE_TUNABLE(
    kSynthLegacyRethrowChance, "wasm.synth.legacy_rethrow_chance", 0.35, 0, 1,
    "probability of emitting a guarded rethrow inside legacy catch");
REDLINE_TUNABLE(kSynthLegacyDelegateWeight, "wasm.synth.legacy_delegate_weight",
                2, 0, 100,
                "weight of try...delegate blocks in legacy EH synthesis");
REDLINE_TUNABLE(kSynthLegacyCatchWeight, "wasm.synth.legacy_catch_weight", 3, 0,
                100, "weight of try...catch blocks in legacy EH synthesis");
REDLINE_TUNABLE(kSynthLegacyCatchAllWeight,
                "wasm.synth.legacy_catch_all_weight", 2, 0, 100,
                "weight of try...catch_all blocks in legacy EH synthesis");

enum class LegacyTryShape : uint8_t {
  kCatchTag,
  kCatchAll,
  kDelegate,
  kRethrow,
};

bool EmitMaybeConditionalThrow(SynthContext& ctx,
                               const std::vector<uint32_t>& tags,
                               uint32_t preferred_tag, int depth,
                               std::vector<uint8_t>* out) {
  if (tags.empty() || !ctx.rng.Chance(kSynthLegacyTryThrowChance())) {
    return false;
  }
  const uint32_t tag_idx = std::ranges::find(tags, preferred_tag) != tags.end()
                               ? preferred_tag
                               : ctx.rng.Pick(tags);
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::I32(), std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, kOpIf, out);
  EmitVoidBlockType(out);
  if (!EmitTagThrow(ctx, tag_idx, std::max(0, depth - 1), out)) {
    return false;
  }
  AppendOpcode(ctx, kOpEnd, out);
  guard.Commit();
  return true;
}

void EmitTryBodyVoid(SynthContext& ctx, const std::vector<uint32_t>& tags,
                     uint32_t preferred_tag, int depth,
                     std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  if (!EmitMaybeConditionalThrow(ctx, tags, preferred_tag, sub_depth, out) &&
      !EmitVoidSequence(ctx, sub_depth, out)) {
    AppendOpcode(ctx, kOpNop, out);
  }
}

bool EmitCatchSection(SynthContext& ctx, uint32_t tag_idx, bool has_result,
                      ValueType result_type, int depth, bool allow_rethrow,
                      std::vector<uint8_t>* out) {
  const TagInfo& tag = ctx.analysis.tags[tag_idx];
  const int sub_depth = std::max(0, depth - 1);
  AppendOpcode(ctx, kOpCatch, out);
  EncodeU32Leb(tag_idx, out);
  EmitDrops(ctx, tag.params.size(), out);
  if (allow_rethrow && ctx.rng.Chance(kSynthLegacyRethrowChance())) {
    RollbackGuard rethrow_guard(ctx, out);
    if (EmitValue(ctx, ValueType::I32(), sub_depth, out)) {
      AppendOpcode(ctx, kOpIf, out);
      EmitVoidBlockType(out);
      AppendOpcode(ctx, kOpRethrow, out);
      EncodeU32Leb(1, out);
      AppendOpcode(ctx, kOpEnd, out);
      rethrow_guard.Commit();
    }
  }
  if (has_result) {
    return EmitValue(ctx, result_type, sub_depth, out);
  }
  if (!EmitVoidSequence(ctx, sub_depth, out)) {
    AppendOpcode(ctx, kOpNop, out);
  }
  return true;
}

bool EmitCatchAllSection(SynthContext& ctx, bool has_result,
                         ValueType result_type, int depth,
                         std::vector<uint8_t>* out) {
  const int sub_depth = std::max(0, depth - 1);
  AppendOpcode(ctx, kOpCatchAll, out);
  if (has_result) {
    return EmitValue(ctx, result_type, sub_depth, out);
  }
  if (!EmitVoidSequence(ctx, sub_depth, out)) {
    AppendOpcode(ctx, kOpNop, out);
  }
  return true;
}

bool EmitLegacyTryBlock(SynthContext& ctx, bool has_result,
                        ValueType result_type, std::span<const uint8_t> bt,
                        int depth, std::vector<uint8_t>* out) {
  const std::vector<uint32_t>& tags = ValidExceptionTagsCached(ctx);
  std::vector<LegacyTryShape> shapes;
  std::vector<double> weights;
  auto add = [&](LegacyTryShape s, double w) {
    if (w > 0.0) {
      shapes.push_back(s);
      weights.push_back(w);
    }
  };
  if (!tags.empty()) {
    add(LegacyTryShape::kCatchTag, kSynthLegacyCatchWeight());
  }
  add(LegacyTryShape::kCatchAll, kSynthLegacyCatchAllWeight());
  add(LegacyTryShape::kDelegate, kSynthLegacyDelegateWeight());
  if (!tags.empty()) {
    add(LegacyTryShape::kRethrow, kSynthLegacyCatchWeight() * 0.5);
  }
  if (shapes.empty()) {
    return false;
  }

  std::vector<uint8_t> void_bt;
  EmitVoidBlockType(&void_bt);
  const int sub_depth = std::max(0, depth - 1);
  const LegacyTryShape shape = shapes[ctx.rng.Weighted(weights)];
  const uint32_t picked_tag = tags.empty() ? 0 : ctx.rng.Pick(tags);

  RollbackGuard guard(ctx, out);
  ctx.eh_flavor = EhFlavor::kLegacy;
  switch (shape) {
    case LegacyTryShape::kCatchTag: {
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), bt.begin(), bt.end());
      EmitTryBodyVoid(ctx, tags, picked_tag, depth, out);
      if (has_result && !EmitValue(ctx, result_type, sub_depth, out)) {
        return false;
      }
      if (!EmitCatchSection(ctx, picked_tag, has_result, result_type, depth,
                            false, out)) {
        return false;
      }
      if (ctx.rng.Coin() &&
          !EmitCatchAllSection(ctx, has_result, result_type, depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpEnd, out);
      guard.Commit();
      return true;
    }
    case LegacyTryShape::kCatchAll: {
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), bt.begin(), bt.end());
      EmitTryBodyVoid(ctx, tags, picked_tag, depth, out);
      if (has_result && !EmitValue(ctx, result_type, sub_depth, out)) {
        return false;
      }
      if (!EmitCatchAllSection(ctx, has_result, result_type, depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpEnd, out);
      guard.Commit();
      return true;
    }
    case LegacyTryShape::kDelegate: {
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), bt.begin(), bt.end());
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), void_bt.begin(), void_bt.end());
      EmitTryBodyVoid(ctx, tags, picked_tag, sub_depth, out);
      AppendOpcode(ctx, kOpDelegate, out);
      EncodeU32Leb(0, out);
      if (has_result && !EmitValue(ctx, result_type, sub_depth, out)) {
        return false;
      }
      if (!tags.empty() && ctx.rng.Coin()) {
        if (!EmitCatchSection(ctx, picked_tag, has_result, result_type, depth,
                              false, out)) {
          return false;
        }
      } else {
        if (!EmitCatchAllSection(ctx, has_result, result_type, depth, out)) {
          return false;
        }
      }
      AppendOpcode(ctx, kOpEnd, out);
      guard.Commit();
      return true;
    }
    case LegacyTryShape::kRethrow: {
      // Wrap the inner catch inside an outer `try ... catch_all` so any
      // `rethrow` stays caught inside the block.
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), bt.begin(), bt.end());
      AppendOpcode(ctx, kOpTry, out);
      out->insert(out->end(), void_bt.begin(), void_bt.end());
      EmitTryBodyVoid(ctx, tags, picked_tag, sub_depth, out);
      if (!EmitCatchSection(ctx, picked_tag, false, ValueType::I32(), sub_depth,
                            true, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpEnd, out);
      if (has_result && !EmitValue(ctx, result_type, sub_depth, out)) {
        return false;
      }
      if (!EmitCatchAllSection(ctx, has_result, result_type, depth, out)) {
        return false;
      }
      AppendOpcode(ctx, kOpEnd, out);
      guard.Commit();
      return true;
    }
  }
  return false;
}

}  // namespace

bool EmitInnerLegacyTry(SynthContext& ctx, ValueType type, int depth,
                        std::vector<uint8_t>* out) {
  TopLevelEhScope eh_root(ctx);
  if (!CanUseLegacyEh(ctx) || ValidExceptionTagsCached(ctx).empty()) {
    return false;
  }
  std::vector<uint8_t> bt;
  if (!EncodeSingleResultBlockType(ctx.analysis, type, &bt)) {
    return false;
  }
  return EmitLegacyTryBlock(ctx, true, type, bt, depth, out);
}

bool EmitVoidLegacyTry(SynthContext& ctx, int depth,
                       std::vector<uint8_t>* out) {
  TopLevelEhScope eh_root(ctx);
  if (!CanUseLegacyEh(ctx) || ValidExceptionTagsCached(ctx).empty()) {
    return false;
  }
  std::vector<uint8_t> void_bt;
  EmitVoidBlockType(&void_bt);
  return EmitLegacyTryBlock(ctx, false, ValueType::I32(), void_bt, depth, out);
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
