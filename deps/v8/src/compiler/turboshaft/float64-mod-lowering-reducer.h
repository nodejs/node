// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_FLOAT64_MOD_LOWERING_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_FLOAT64_MOD_LOWERING_REDUCER_H_

#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/numbers/conversions.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

// Lowers Float64Mod to an inline Uint32Mod for positive int32 operands to avoid
// the slow fmod call and its spills.
template <class Next>
class Float64ModLoweringReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(Float64ModLowering)

  V<Float> REDUCE(FloatBinop)(V<Float> lhs, V<Float> rhs,
                              FloatBinopOp::Kind kind,
                              FloatRepresentation rep) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceFloatBinop(lhs, rhs, kind, rep);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;
    if (kind != FloatBinopOp::Kind::kMod) goto no_change;
    DCHECK_EQ(rep, FloatRepresentation::Float64());

    V<Float64> left = V<Float64>::Cast(lhs);
    V<Float64> right = V<Float64>::Cast(rhs);

    auto maybe_positive_int32 = [this](V<Float64> value) {
      double cst;
      if (!__ matcher().MatchFloat64Constant(value, &cst)) return true;
      return cst > 0 && IsInt32Double(cst);
    };
    if (!maybe_positive_int32(left) || !maybe_positive_int32(right)) {
      goto no_change;
    }

    Label<Float64> done(this);
    Label<> slow(this);

    V<Word32> left_w32 = __ TruncateFloat64ToInt32OverflowUndefined(left);
    V<Word32> right_w32 = __ TruncateFloat64ToInt32OverflowUndefined(right);

    // Exclude zero and negative values so negative zero keeps its sign.
    GOTO_IF(__ Int32LessThanOrEqual(left_w32, 0), slow);
    GOTO_IF(__ Int32LessThanOrEqual(right_w32, 0), slow);
    GOTO_IF_NOT(__ Float64Equal(__ ChangeInt32ToFloat64(left_w32), left), slow);
    GOTO_IF_NOT(__ Float64Equal(__ ChangeInt32ToFloat64(right_w32), right),
                slow);
    GOTO(done, __ ChangeInt32ToFloat64(__ Uint32Mod(left_w32, right_w32)));

    if (BIND(slow)) {
      GOTO(done,
           V<Float64>::Cast(Next::ReduceFloatBinop(left, right, kind, rep)));
    }

    BIND(done, result);
    return result;
  }
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_FLOAT64_MOD_LOWERING_REDUCER_H_
