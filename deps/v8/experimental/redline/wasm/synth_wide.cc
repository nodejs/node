// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Wide-arithmetic instruction synthesis (`i64.add128`, `i64.sub128`,
// `i64.mul_wide_s`, `i64.mul_wide_u`) for `wasm/synth`.

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth_internal.h"

namespace redline {
namespace wasm {
namespace detail {

namespace {

uint32_t PickWideOpcode(SynthContext& ctx, size_t* arity) {
  const std::array<uint32_t, 4> ops = {
      kOpI64Add128,
      kOpI64Sub128,
      kOpI64MulWideS,
      kOpI64MulWideU,
  };
  const uint32_t op = ops[ctx.rng.Index(ops.size())];
  *arity = (op == kOpI64Add128 || op == kOpI64Sub128) ? 4u : 2u;
  return op;
}

void CombineWidePair(SynthContext& ctx, std::vector<uint8_t>* out) {
  const size_t mode = ctx.rng.Index(3);
  if (mode == 0) {
    AppendOpcode(ctx, kOpI64Add, out);
  } else if (mode == 1) {
    AppendOpcode(ctx, kOpI64Xor, out);
  } else {
    AppendOpcode(ctx, kOpDrop, out);
  }
}

}  // namespace

bool EmitInnerWideArithmetic(SynthContext& ctx, int depth,
                             std::vector<uint8_t>* out) {
  size_t arity = 0;
  const uint32_t op = PickWideOpcode(ctx, &arity);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  for (size_t i = 0; i < arity; ++i) {
    if (!EmitValue(ctx, ValueType::I64(), sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, op, out);
  CombineWidePair(ctx, out);
  guard.Commit();
  return true;
}

bool EmitVoidWideArithmetic(SynthContext& ctx, int depth,
                            std::vector<uint8_t>* out) {
  size_t arity = 0;
  const uint32_t op = PickWideOpcode(ctx, &arity);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  for (size_t i = 0; i < arity; ++i) {
    if (!EmitValue(ctx, ValueType::I64(), sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, op, out);
  AppendOpcode(ctx, kOpDrop, out);
  AppendOpcode(ctx, kOpDrop, out);
  guard.Commit();
  return true;
}

bool EmitTransformWideArithmetic(SynthContext& ctx, int depth,
                                 std::vector<uint8_t>* out) {
  size_t arity = 0;
  const uint32_t op = PickWideOpcode(ctx, &arity);
  const int sub_depth = std::max(0, depth - 1);
  RollbackGuard guard(ctx, out);
  // Top of stack supplies the first `i64` operand.
  for (size_t i = 1; i < arity; ++i) {
    if (!EmitValue(ctx, ValueType::I64(), sub_depth, out)) {
      return false;
    }
  }
  AppendOpcode(ctx, op, out);
  CombineWidePair(ctx, out);
  guard.Commit();
  return true;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
