// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// SIMD 1-operand lane instruction synthesis (`extract_lane*`, `replace_lane`)
// for `wasm/synth`.

#include <algorithm>
#include <cstdint>
#include <vector>

#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

std::vector<const SynthSimdLaneOpcode*> MatchingLaneOps(const SynthContext& ctx,
                                                        ValueType result_type) {
  std::vector<const SynthSimdLaneOpcode*> cands;
  const bool want_replace = (result_type == ValueType::V128());
  for (const SynthSimdLaneOpcode& op : AllSynthSimdLaneOpcodes()) {
    if (op.requires_fp16 && !ctx.analysis.fp16_enabled) {
      continue;
    }
    if (want_replace) {
      if (op.is_replace) {
        cands.push_back(&op);
      }
    } else if (!op.is_replace && op.lane_type == result_type) {
      cands.push_back(&op);
    }
  }
  return cands;
}

}  // namespace

bool HasSimdLaneOp(const SynthContext& ctx, ValueType type) {
  return !MatchingLaneOps(ctx, type).empty();
}

bool EmitInnerSimdLane(SynthContext& ctx, ValueType type, int depth,
                       std::vector<uint8_t>* out) {
  const std::vector<const SynthSimdLaneOpcode*> cands =
      MatchingLaneOps(ctx, type);
  if (cands.empty()) {
    return false;
  }
  const SynthSimdLaneOpcode& op = *ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  if (!EmitValue(ctx, ValueType::V128(), sub_depth, out)) {
    return false;
  }
  if (op.is_replace && !EmitValue(ctx, op.lane_type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, op.opcode, out);
  out->push_back(static_cast<uint8_t>(ctx.rng.Index(op.num_lanes)));
  guard.Commit();
  return true;
}

bool EmitTransformSimdReplaceLane(SynthContext& ctx, int depth,
                                  std::vector<uint8_t>* out) {
  const std::vector<const SynthSimdLaneOpcode*> cands =
      MatchingLaneOps(ctx, ValueType::V128());
  if (cands.empty()) {
    return false;
  }
  const SynthSimdLaneOpcode& op = *ctx.rng.Pick(cands);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  // Top of stack supplies the `v128` vector operand.
  if (!EmitValue(ctx, op.lane_type, sub_depth, out)) {
    return false;
  }
  AppendOpcode(ctx, op.opcode, out);
  out->push_back(static_cast<uint8_t>(ctx.rng.Index(op.num_lanes)));
  guard.Commit();
  return true;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
