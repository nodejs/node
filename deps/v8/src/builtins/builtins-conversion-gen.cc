// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/builtins/builtins-utils-gen.h"
#include "src/builtins/builtins.h"
#include "src/codegen/code-stub-assembler-inl.h"
#include "src/codegen/tnode.h"
#include "src/objects/objects-inl.h"
#include "src/objects/oddball.h"

namespace v8 {
namespace internal {

#include "src/codegen/define-code-stub-assembler-macros.inc"

// ES6 section 7.1.3 ToNumber ( argument )
TF_BUILTIN(ToNumber, CodeStubAssembler) {
  auto context = Parameter<Context>(Descriptor::kContext);
  auto input = Parameter<Object>(Descriptor::kArgument);

  Return(ToNumber(context, input));
}

TF_BUILTIN(ToBigInt, CodeStubAssembler) {
  auto context = Parameter<Context>(Descriptor::kContext);
  auto input = Parameter<Object>(Descriptor::kArgument);

  Return(ToBigInt(context, input));
}

#define DEF_TO_NUMBER_OR_NUMERIC_BASELINE(Name)                           \
  TF_BUILTIN(Name##_Baseline, CodeStubAssembler) {                        \
    auto input = Parameter<Object>(Descriptor::kValue);                   \
    auto feedback_offset =                                                \
        UncheckedParameter<IntPtrT>(Descriptor::kFeedbackOffset);         \
    auto context = [this] { return LoadContextFromBaseline(); };          \
                                                                          \
    TVARIABLE(Smi, var_type_feedback);                                    \
    TNode<Numeric> result = ToNumberOrNumeric(                            \
        context, input, &var_type_feedback, Object::Conversion::k##Name); \
                                                                          \
    UpdateEmbeddedFeedback<BinaryOperationFeedback>(                      \
        var_type_feedback.value(), LoadBytecodeArrayFromBaseline(),       \
        feedback_offset);                                                 \
    Return(result);                                                       \
  }
DEF_TO_NUMBER_OR_NUMERIC_BASELINE(ToNumber)
DEF_TO_NUMBER_OR_NUMERIC_BASELINE(ToNumeric)
#undef DEF_TO_NUMBER_OR_NUMERIC_BASELINE

TF_BUILTIN(PlainPrimitiveToNumber, CodeStubAssembler) {
  auto input = Parameter<Object>(Descriptor::kArgument);

  Return(PlainPrimitiveToNumber(input));
}

// Like ToNumber, but also converts BigInts.
TF_BUILTIN(ToNumberConvertBigInt, CodeStubAssembler) {
  auto context = Parameter<Context>(Descriptor::kContext);
  auto input = Parameter<Object>(Descriptor::kArgument);

  Return(ToNumber(context, input, BigIntHandling::kConvertToNumber));
}

TF_BUILTIN(ToBigIntConvertNumber, CodeStubAssembler) {
  auto context = Parameter<Context>(Descriptor::kContext);
  auto input = Parameter<Object>(Descriptor::kArgument);

  Return(ToBigIntConvertNumber(context, input));
}

// ES6 section 7.1.2 ToBoolean ( argument )
// Requires parameter on stack so that it can be used as a continuation from a
// LAZY deopt.
TF_BUILTIN(ToBooleanLazyDeoptContinuation, CodeStubAssembler) {
  auto value = Parameter<Object>(Descriptor::kArgument);

  Label return_true(this), return_false(this);
  BranchIfToBooleanIsTrue(value, &return_true, &return_false);

  BIND(&return_true);
  Return(TrueConstant());

  BIND(&return_false);
  Return(FalseConstant());
}

TF_BUILTIN(MathClz32Continuation, CodeStubAssembler) {
  auto input = Parameter<Number>(Descriptor::kArgument);
  Return(ChangeInt32ToTaggedNoOverflow(NumberToMathClz32(input)));
}

// Requires parameter on stack so that it can be used as a continuation from a
// LAZY deopt.
TF_BUILTIN(MathRoundContinuation, CodeStubAssembler) {
  auto value = Parameter<Number>(Descriptor::kArgument);
  Return(ChangeFloat64ToTagged(Float64Round(ChangeNumberToFloat64(value))));
}

// Requires parameter on stack so that it can be used as a continuation from a
// LAZY deopt.
TF_BUILTIN(MathFloorContinuation, CodeStubAssembler) {
  auto value = Parameter<Number>(Descriptor::kArgument);
  Return(ChangeFloat64ToTagged(Float64Floor(ChangeNumberToFloat64(value))));
}

// Requires parameter on stack so that it can be used as a continuation from a
// LAZY deopt.
TF_BUILTIN(MathCeilContinuation, CodeStubAssembler) {
  auto value = Parameter<Number>(Descriptor::kArgument);
  Return(ChangeFloat64ToTagged(Float64Ceil(ChangeNumberToFloat64(value))));
}

// ES6 section 12.5.5 typeof operator
TF_BUILTIN(Typeof, CodeStubAssembler) {
  auto object = Parameter<Object>(Descriptor::kObject);

  Return(Typeof(object));
}

TF_BUILTIN(Typeof_Baseline, CodeStubAssembler) {
  auto object = Parameter<Object>(Descriptor::kValue);
  auto slot = UncheckedParameter<UintPtrT>(Descriptor::kSlot);
  auto feedback_vector = LoadFeedbackVectorFromBaseline();
  Return(Typeof(object, slot, feedback_vector));
}

#include "src/codegen/undef-code-stub-assembler-macros.inc"

}  // namespace internal
}  // namespace v8
