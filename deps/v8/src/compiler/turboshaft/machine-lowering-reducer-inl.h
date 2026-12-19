// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_MACHINE_LOWERING_REDUCER_INL_H_
#define V8_COMPILER_TURBOSHAFT_MACHINE_LOWERING_REDUCER_INL_H_

#include <bit>
#include <optional>

#include "src/base/logging.h"
#include "src/base/strong-alias.h"
#include "src/codegen/external-reference.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/signature.h"
#include "src/common/globals.h"
#include "src/compiler/access-builder.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/feedback-source.h"
#include "src/compiler/globals.h"
#include "src/compiler/linkage.h"
#include "src/compiler/operator.h"
#include "src/compiler/simplified-operator.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/copying-phase.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/reducer-traits.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/string-map-checks-reducer-inl.h"
#include "src/compiler/write-barrier-kind.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/execution/frame-constants.h"
#include "src/ic/handler-configuration.h"
#include "src/objects/bigint.h"
#include "src/objects/descriptor-array.h"
#include "src/objects/feedback-vector.h"
#include "src/objects/fixed-array.h"
#include "src/objects/fixed-primitive-array.h"
#include "src/objects/heap-number.h"
#include "src/objects/heap-object.h"
#include "src/objects/instance-type-checker.h"
#include "src/objects/instance-type-inl.h"
#ifdef V8_INTL_SUPPORT
#include "src/objects/intl-objects.h"
#endif
#include "src/objects/oddball.h"
#include "src/objects/property-details.h"
#include "src/objects/string-inl.h"
#include "src/runtime/runtime.h"
#include "src/utils/utils.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

// MachineLoweringReducer, formerly known as EffectControlLinearizer, lowers
// simplified operations to machine operations.
template <typename Next>
class MachineLoweringReducer : public StringMapChecksReducer<Next> {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(MachineLowering)

  bool NeedsHeapObjectCheck(ObjectIsOp::InputAssumptions input_assumptions) {
    // TODO(nicohartmann@): Consider type information once we have that.
    switch (input_assumptions) {
      case ObjectIsOp::InputAssumptions::kNone:
        return true;
      case ObjectIsOp::InputAssumptions::kHeapObject:
      case ObjectIsOp::InputAssumptions::kBigInt:
        return false;
    }
    UNREACHABLE();
  }

  V<Untagged> REDUCE(ChangeOrDeopt)(V<Untagged> input,
                                    V<EagerFrameState> frame_state,
                                    ChangeOrDeoptOp::Kind kind,
                                    CheckForMinusZeroMode minus_zero_mode,
                                    const FeedbackSource& feedback) {
    switch (kind) {
      case ChangeOrDeoptOp::Kind::kUint32ToInt32: {
        __ DeoptimizeIf(__ Int32LessThan(V<Word32>::Cast(input), 0),
                        frame_state, DeoptimizeReason::kLostPrecision,
                        feedback);
        return input;
      }
      case ChangeOrDeoptOp::Kind::kInt64ToInt32: {
        V<Word64> i64_input = V<Word64>::Cast(input);
        V<Word32> i32 = __ TruncateWord64ToWord32(i64_input);
        __ DeoptimizeIfNot(
            __ Word64Equal(__ ChangeInt32ToInt64(i32), i64_input), frame_state,
            DeoptimizeReason::kLostPrecision, feedback);
        return i32;
      }
      case ChangeOrDeoptOp::Kind::kInt64ToAdditiveSafeInteger: {
        V<Word64> i64_input = V<Word64>::Cast(input);
        // Check the value actually fits in AdditiveSafeIntegerFeedback.
        // (value - kMinAdditiveSafeIntegerFeedback) >> 51 == 0.
        V<Word32> check_is_zero = __ Word64Equal(
            __ Word64ShiftRightArithmetic(
                __ Word64Sub(i64_input, kMinAdditiveSafeIntegerFeedback),
                kAdditiveSafeIntegerFeedbackBitLength),
            0);
        __ DeoptimizeIfNot(check_is_zero, frame_state,
                           DeoptimizeReason::kNotAdditiveSafeInteger, feedback);
        return i64_input;
      }
      case ChangeOrDeoptOp::Kind::kUint64ToInt32: {
        V<Word64> i64_input = V<Word64>::Cast(input);
        __ DeoptimizeIfNot(
            __ Uint64LessThanOrEqual(i64_input, static_cast<uint64_t>(kMaxInt)),
            frame_state, DeoptimizeReason::kLostPrecision, feedback);
        return __ TruncateWord64ToWord32(i64_input);
      }
      case ChangeOrDeoptOp::Kind::kUint64ToInt64: {
        __ DeoptimizeIfNot(
            __ Uint64LessThanOrEqual(V<Word64>::Cast(input),
                                     std::numeric_limits<int64_t>::max()),
            frame_state, DeoptimizeReason::kLostPrecision, feedback);
        return input;
      }
      case ChangeOrDeoptOp::Kind::kFloat64ToInt32: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        V<Word32> i32 = __ TruncateFloat64ToInt32OverflowUndefined(f64_input);
        __ DeoptimizeIfNot(
            __ Float64Equal(__ ChangeInt32ToFloat64(i32), f64_input),
            frame_state, DeoptimizeReason::kLostPrecisionOrNaN, feedback);

        if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
          // Check if {value} is -0.
          IF (UNLIKELY(__ Word32Equal(i32, 0))) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            V<Word32> check_negative =
                __ Int32LessThan(__ Float64ExtractHighWord32(f64_input), 0);
            __ DeoptimizeIf(check_negative, frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
          }
        }

        return i32;
      }
      case ChangeOrDeoptOp::Kind::kFloat64ToUint32: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        V<Word32> ui32 = __ TruncateFloat64ToUint32OverflowUndefined(f64_input);
        __ DeoptimizeIfNot(
            __ Float64Equal(__ ChangeUint32ToFloat64(ui32), f64_input),
            frame_state, DeoptimizeReason::kLostPrecisionOrNaN, feedback);

        if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
          // Check if {value} is -0.
          IF (UNLIKELY(__ Word32Equal(ui32, 0))) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            V<Word32> check_negative =
                __ Int32LessThan(__ Float64ExtractHighWord32(f64_input), 0);
            __ DeoptimizeIf(check_negative, frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
          }
        }

        return ui32;
      }
      case ChangeOrDeoptOp::Kind::kFloat64ToAdditiveSafeInteger: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        V<Word64> i64 = __ TruncateFloat64ToInt64OverflowUndefined(f64_input);
        // Sign-extend using kAdditiveSafeIntegerFeedbackShift so that
        // converting back to Float64 and comparing equal to {f64_input} checks
        // both exact integer truncation and the AdditiveSafeInteger range in a
        // single branch without materializing a 64-bit constant.
        V<Word64> sign_extended = __ Word64ShiftRightArithmetic(
            __ Word64ShiftLeft(i64, kAdditiveSafeIntegerFeedbackShift),
            kAdditiveSafeIntegerFeedbackShift);
        __ DeoptimizeIfNot(
            __ Float64Equal(__ ChangeInt64ToFloat64(sign_extended), f64_input),
            frame_state, DeoptimizeReason::kNotAdditiveSafeInteger, feedback);

        if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
          // Check if {value} is -0.
          IF (UNLIKELY(__ Word64Equal(sign_extended, 0))) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            V<Word32> check_negative =
                __ Int32LessThan(__ Float64ExtractHighWord32(f64_input), 0);
            __ DeoptimizeIf(check_negative, frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
          }
        }

        return sign_extended;
      }
      case ChangeOrDeoptOp::Kind::kFloat64ToInt64: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        V<Word64> i64 = __ TruncateFloat64ToInt64OverflowToMin(f64_input);
        __ DeoptimizeIfNot(
            __ Float64Equal(__ ChangeInt64ToFloat64(i64), f64_input),
            frame_state, DeoptimizeReason::kLostPrecisionOrNaN, feedback);

        if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
          // Check if {value} is -0.
          IF (UNLIKELY(__ Word64Equal(i64, 0))) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            V<Word32> check_negative =
                __ Int32LessThan(__ Float64ExtractHighWord32(f64_input), 0);
            __ DeoptimizeIf(check_negative, frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
          }
        }

        return i64;
      }
      case ChangeOrDeoptOp::Kind::kFloat64ToUint64: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        V<Word64> ui64 = __ TruncateFloat64ToUint64OverflowToMin(f64_input);
        __ DeoptimizeIfNot(
            __ Float64Equal(__ ChangeUint64ToFloat64(ui64), f64_input),
            frame_state, DeoptimizeReason::kLostPrecisionOrNaN, feedback);

        if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
          // Check if {value} is -0.
          IF (UNLIKELY(__ Word64Equal(ui64, 0))) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            V<Word32> check_negative =
                __ Int32LessThan(__ Float64ExtractHighWord32(f64_input), 0);
            __ DeoptimizeIf(check_negative, frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
          }
        }

        return ui64;
      }
      case ChangeOrDeoptOp::Kind::kInt32ToUint64: {
        V<Word32> v32 = V<Word32>::Cast(input);
        __ DeoptimizeIf(__ Int32LessThan(v32, 0), frame_state,
                        DeoptimizeReason::kOutOfBounds, feedback);
        return __ ChangeUint32ToUint64(v32);
      }
      case ChangeOrDeoptOp::Kind::kInt64ToUint64: {
        V<Word64> v64 = V<Word64>::Cast(input);
        __ DeoptimizeIf(__ Int64LessThan(v64, 0), frame_state,
                        DeoptimizeReason::kOutOfBounds, feedback);
        return v64;
      }
      case ChangeOrDeoptOp::Kind::kFloat64NotHole: {
        V<Float64> f64_input = V<Float64>::Cast(input);
        // First check whether {value} is a NaN at all...
        IF_NOT (LIKELY(__ Float64Equal(f64_input, f64_input))) {
          // ...and only if {value} is a NaN, perform the expensive bit
          // check. See http://crbug.com/v8/8264 for details.
          __ DeoptimizeIf(__ Word32Equal(__ Float64ExtractHighWord32(f64_input),
                                         kHoleNanUpper32),
                          frame_state, DeoptimizeReason::kHole, feedback);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
          __ DeoptimizeIf(__ Word32Equal(__ Float64ExtractHighWord32(f64_input),
                                         kUndefinedNanUpper32),
                          frame_state, DeoptimizeReason::kHole, feedback);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
        }

        return input;
      }
    }
    UNREACHABLE();
  }

  V<None> REDUCE(DeoptimizeIf)(V<Word32> condition,
                               V<EagerFrameState> frame_state, bool negated,
                               const DeoptimizeParameters* parameters) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceDeoptimizeIf(condition, frame_state, negated,
                                      parameters);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;
    // Block cloning only works for branches, but not for `DeoptimizeIf`. On the
    // other hand, explicit control flow makes the overall pipeline and
    // especially the register allocator slower. So we only switch a
    // `DeoptiomizeIf` to a branch if it has a phi input, which indicates that
    // block cloning could be helpful.
    if (__ Get(condition).template Is<PhiOp>()) {
      if (negated) {
        IF_NOT (LIKELY(condition)) {
          __ Deoptimize(frame_state, parameters);
        }

      } else {
        IF (UNLIKELY(condition)) {
          __ Deoptimize(frame_state, parameters);
        }
      }
      return V<None>::Invalid();
    }
    goto no_change;
  }

  V<Word32> REDUCE(ObjectIs)(V<Object> input, ObjectIsOp::Kind kind,
                             ObjectIsOp::InputAssumptions input_assumptions) {
    switch (kind) {
      case ObjectIsOp::Kind::kBigInt:
      case ObjectIsOp::Kind::kBigInt64: {
        DCHECK_IMPLIES(kind == ObjectIsOp::Kind::kBigInt64, Is64());

        Label<Word32> done(this);

        if (input_assumptions != ObjectIsOp::InputAssumptions::kBigInt) {
          if (NeedsHeapObjectCheck(input_assumptions)) {
            // Check for Smi.
            GOTO_IF(__ IsSmi(input), done, 0);
          }

          // Check for BigInt.
          V<Map> map = __ LoadMapField(input);
          V<Word32> is_bigint_map =
              __ TaggedEqual(map, __ HeapConstant(factory_->bigint_map()));
          GOTO_IF_NOT(is_bigint_map, done, 0);
        }

        if (kind == ObjectIsOp::Kind::kBigInt) {
          GOTO(done, 1);
        } else {
          DCHECK_EQ(kind, ObjectIsOp::Kind::kBigInt64);
          // We have to perform check for BigInt64 range.
          V<Word32> bitfield = __ template LoadField<Word32>(
              input, AccessBuilder::ForBigIntBitfield());
          GOTO_IF(__ Word32Equal(bitfield, 0), done, 1);

          // Length must be 1.
          V<Word32> length_field =
              __ Word32BitwiseAnd(bitfield, BigInt::LengthBits::kMask);
          GOTO_IF_NOT(__ Word32Equal(length_field,
                                     uint32_t{1} << BigInt::LengthBits::kShift),
                      done, 0);

          // Check if it fits in 64 bit signed int.
          V<Word64> lsd = __ template LoadField<Word64>(
              input, AccessBuilder::ForBigIntLeastSignificantDigit64());
          V<Word32> magnitude_check = __ Uint64LessThanOrEqual(
              lsd, std::numeric_limits<int64_t>::max());
          GOTO_IF(magnitude_check, done, 1);

          // The BigInt probably doesn't fit into signed int64. The only
          // exception is int64_t::min. We check for this.
          V<Word32> sign =
              __ Word32BitwiseAnd(bitfield, BigInt::SignBits::kMask);
          V<Word32> sign_check = __ Word32Equal(sign, BigInt::SignBits::kMask);
          GOTO_IF_NOT(sign_check, done, 0);

          V<Word32> min_check =
              __ Word64Equal(lsd, std::numeric_limits<int64_t>::min());
          GOTO_IF(min_check, done, 1);

          GOTO(done, 0);
        }

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kUndetectable:
        if (DependOnNoUndetectableObjectsProtector()) {
          V<Word32> is_undefined = __ TaggedEqual(
              input, __ HeapConstant(factory_->undefined_value()));
          V<Word32> is_null =
              __ TaggedEqual(input, __ HeapConstant(factory_->null_value()));
          return __ Word32BitwiseOr(is_undefined, is_null);
        }
        [[fallthrough]];
      case ObjectIsOp::Kind::kCallable:
      case ObjectIsOp::Kind::kConstructor:
      case ObjectIsOp::Kind::kDetectableCallable:
      case ObjectIsOp::Kind::kNonCallable:
      case ObjectIsOp::Kind::kReceiver:
      case ObjectIsOp::Kind::kReceiverOrNullOrUndefined: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(UNLIKELY(__ IsSmi(input)), done, 0);
        }

#if V8_STATIC_ROOTS_BOOL
        // Fast check for NullOrUndefined before loading the map, if helpful.
        if (kind == ObjectIsOp::Kind::kReceiverOrNullOrUndefined) {
          static_assert(StaticReadOnlyRoot::kFirstAllocatedRoot ==
                        StaticReadOnlyRoot::kUndefinedValue);
          static_assert(StaticReadOnlyRoot::kUndefinedValue +
                            sizeof(Undefined) ==
                        StaticReadOnlyRoot::kNullValue);
          GOTO_IF(__ Uint32LessThanOrEqual(
                      __ TruncateWordPtrToWord32(__ BitcastHeapObjectToWordPtr(
                          V<HeapObject>::Cast(input))),
                      StaticReadOnlyRoot::kNullValue),
                  done, 1);
        }
#endif  // V8_STATIC_ROOTS_BOOL

        // Load bitfield from map.
        V<Map> map = __ LoadMapField(input);
        V<Word32> bitfield =
            __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField());

        V<Word32> check;
        switch (kind) {
          case ObjectIsOp::Kind::kCallable:
            check =
                __ Word32Equal(Map::Bits1::IsCallableBit::kMask,
                               __ Word32BitwiseAnd(
                                   bitfield, Map::Bits1::IsCallableBit::kMask));
            break;
          case ObjectIsOp::Kind::kConstructor:
            check = __ Word32Equal(
                Map::Bits1::IsConstructorBit::kMask,
                __ Word32BitwiseAnd(bitfield,
                                    Map::Bits1::IsConstructorBit::kMask));
            break;
          case ObjectIsOp::Kind::kDetectableCallable:
            check = __ Word32Equal(
                Map::Bits1::IsCallableBit::kMask,
                __ Word32BitwiseAnd(
                    bitfield, (Map::Bits1::IsCallableBit::kMask) |
                                  (Map::Bits1::IsUndetectableBit::kMask)));
            break;
          case ObjectIsOp::Kind::kNonCallable:
            check = __ Word32Equal(
                0, __ Word32BitwiseAnd(bitfield,
                                       Map::Bits1::IsCallableBit::kMask));
            GOTO_IF_NOT(check, done, 0);
            // Fallthrough into receiver check.
            [[fallthrough]];
          case ObjectIsOp::Kind::kReceiver:
            check = JSAnyIsNotPrimitiveHeapObject(input, map);
            break;
          case ObjectIsOp::Kind::kReceiverOrNullOrUndefined: {
#if V8_STATIC_ROOTS_BOOL
            // Null and Undefined have already been checked before loading the
            // map.
            check = JSAnyIsNotPrimitiveHeapObject(input, map);
#else
            static_assert(LAST_PRIMITIVE_HEAP_OBJECT_TYPE == ODDBALL_TYPE);
            static_assert(LAST_TYPE == LAST_JS_RECEIVER_TYPE);
            // Rule out all primitives except oddballs (true, false, undefined,
            // null).
            V<Word32> instance_type = __ LoadInstanceTypeField(map);
            GOTO_IF_NOT(__ Uint32LessThanOrEqual(ODDBALL_TYPE, instance_type),
                        done, 0);

            // Rule out booleans.
            check = __ Word32Equal(
                0,
                __ TaggedEqual(map, __ HeapConstant(factory_->boolean_map())));
#endif  // V8_STATIC_ROOTS_BOOL
            break;
          }
          case ObjectIsOp::Kind::kUndetectable:
            check = __ Word32Equal(
                Map::Bits1::IsUndetectableBit::kMask,
                __ Word32BitwiseAnd(bitfield,
                                    Map::Bits1::IsUndetectableBit::kMask));
            break;
          default:
            UNREACHABLE();
        }
        GOTO(done, check);

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kSmi: {
        // If we statically know that this is a heap object, it cannot be a Smi.
        if (!NeedsHeapObjectCheck(input_assumptions)) {
          return __ Word32Constant(0);
        }
        return __ IsSmi(input);
      }
      case ObjectIsOp::Kind::kNumber: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 1);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO(done,
             __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())));

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kNumberOrUndefined: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 1);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO_IF(
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
            done, 1);
        GOTO(done,
             __ TaggedEqual(map, __ HeapConstant(factory_->undefined_map())));

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kNumberFitsInt32: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 1);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO_IF_NOT(
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
            done, 0);

        GOTO(done,
             __ Float64Is(__ LoadHeapNumberValue(V<HeapNumber>::Cast(input)),
                          NumericKind::kInt32));

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kNumberOrBigInt: {
        Label<Word32> done(this);
        DCHECK_NE(input_assumptions, ObjectIsOp::InputAssumptions::kBigInt);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 1);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO_IF(
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
            done, 1);
        GOTO(done,
             __ TaggedEqual(map, __ HeapConstant(factory_->bigint_map())));

        BIND(done, result);
        return result;
      }

      case ObjectIsOp::Kind::kStringOrOddball: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 0);
        }

        V<Map> map = __ LoadMapField(input);
        V<Word32> instance_type = __ LoadInstanceTypeField(map);
        GOTO_IF(__ Word32Equal(instance_type, ODDBALL_TYPE), done, 1);

#if V8_STATIC_ROOTS_BOOL
        GOTO(done, __ IsStringMap(map));
#else
        GOTO(done, __ Uint32LessThan(instance_type, FIRST_NONSTRING_TYPE));
#endif  // V8_STATIC_ROOTS_BOOL

        BIND(done, result);
        return result;
      }

#if V8_STATIC_ROOTS_BOOL
      case ObjectIsOp::Kind::kString: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 0);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO(done, __ IsStringMap(map));

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kSymbol: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 0);
        }

        V<Map> map = __ LoadMapField(input);
        GOTO(done, __ Word32Equal(__ TruncateWordPtrToWord32(
                                      __ BitcastHeapObjectToWordPtr(map)),
                                  StaticReadOnlyRoot::kSymbolMap));

        BIND(done, result);
        return result;
      }
#else
      case ObjectIsOp::Kind::kString:
      case ObjectIsOp::Kind::kSymbol:
#endif
      case ObjectIsOp::Kind::kArrayBufferView: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 0);
        }

        // Load instance type from map.
        V<Map> map = __ LoadMapField(input);
        V<Word32> instance_type = __ LoadInstanceTypeField(map);

        V<Word32> check;
        switch (kind) {
#if !V8_STATIC_ROOTS_BOOL
          case ObjectIsOp::Kind::kSymbol:
            check = __ Word32Equal(instance_type, SYMBOL_TYPE);
            break;
          case ObjectIsOp::Kind::kString:
            check = __ Uint32LessThan(instance_type, FIRST_NONSTRING_TYPE);
            break;
#endif
          case ObjectIsOp::Kind::kArrayBufferView:
            check = __ Uint32LessThan(
                __ Word32Sub(instance_type, FIRST_JS_ARRAY_BUFFER_VIEW_TYPE),
                LAST_JS_ARRAY_BUFFER_VIEW_TYPE -
                    FIRST_JS_ARRAY_BUFFER_VIEW_TYPE + 1);
            break;
          default:
            UNREACHABLE();
        }
        GOTO(done, check);

        BIND(done, result);
        return result;
      }
      case ObjectIsOp::Kind::kInternalizedString: {
        DCHECK_EQ(input_assumptions, ObjectIsOp::InputAssumptions::kHeapObject);
        // Load instance type from map.
        V<Map> map = __ LoadMapField(input);
        V<Word32> instance_type = __ LoadInstanceTypeField(map);

        return __ Word32Equal(
            __ Word32BitwiseAnd(instance_type,
                                (kIsNotStringMask | kIsNotInternalizedMask)),
            kInternalizedTag);
      }
      case ObjectIsOp::Kind::kStringOrStringWrapper: {
        Label<Word32> done(this);

        // Check for Smi if necessary.
        if (NeedsHeapObjectCheck(input_assumptions)) {
          GOTO_IF(__ IsSmi(input), done, 0);
        }

        // Load instance type from map.
        V<Map> map = __ LoadMapField(input);
        V<Word32> instance_type = __ LoadInstanceTypeField(map);

        GOTO_IF(__ Uint32LessThan(instance_type, FIRST_NONSTRING_TYPE), done,
                1);
        GOTO_IF_NOT(__ Word32Equal(instance_type, JS_PRIMITIVE_WRAPPER_TYPE),
                    done, 0);

        V<Word32> bitfield2 = __ template LoadField<Word32>(
            map, AccessBuilder::ForMapBitField2());

        V<Word32> elements_kind =
            __ Word32BitwiseAnd(bitfield2, Map::Bits2::ElementsKindBits::kMask);

        GOTO_IF(__ Word32Equal(FAST_STRING_WRAPPER_ELEMENTS
                                   << Map::Bits2::ElementsKindBits::kShift,
                               elements_kind),
                done, 1);

        V<Word32> check =
            __ Word32Equal(SLOW_STRING_WRAPPER_ELEMENTS
                               << Map::Bits2::ElementsKindBits::kShift,
                           elements_kind);
        GOTO(done, check);

        BIND(done, result);
        return result;
      }
    }
    UNREACHABLE();
  }
  V<Word32> REDUCE(FloatIs)(V<Float> value, NumericKind kind,
                            FloatRepresentation rep) {
    if (rep == FloatRepresentation::Float32()) {
      switch (kind) {
        case NumericKind::kFinite: {
          V<Float32> value_f32 = V<Float32>::Cast(value);
          V<Float32> diff = __ Float32Sub(value_f32, value_f32);
          return __ Float32Equal(diff, diff);
        }
        default:
          UNREACHABLE();
      }
    }

    DCHECK_EQ(rep, FloatRepresentation::Float64());
    V<Float64> value_f64 = V<Float64>::Cast(value);
    switch (kind) {
      case NumericKind::kFloat64Hole: {
        Label<Word32> done(this);
        // First check whether {value} is a NaN at all...
        GOTO_IF(LIKELY(__ Float64Equal(value_f64, value_f64)), done, 0);
        // ...and only if {value} is a NaN, perform the expensive bit
        // check. See http://crbug.com/v8/8264 for details.
        GOTO(done, __ Word32Equal(__ Float64ExtractHighWord32(value_f64),
                                  kHoleNanUpper32));
        BIND(done, result);
        return result;
      }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      case NumericKind::kFloat64Undefined: {
        Label<Word32> done(this);
        // First check whether {value} is a NaN at all...
        GOTO_IF(LIKELY(__ Float64Equal(value_f64, value_f64)), done, 0);
        // ...and only if {value} is a NaN, perform the expensive bit
        // check. See http://crbug.com/v8/8264 for details.
        GOTO(done, __ Word32Equal(__ Float64ExtractHighWord32(value_f64),
                                  kUndefinedNanUpper32));
        BIND(done, result);
        return result;
      }
      case NumericKind::kFloat64UndefinedOrHole: {
        Label<Word32> done(this);
        // First check whether {value} is a NaN at all...
        GOTO_IF(LIKELY(__ Float64Equal(value_f64, value_f64)), done, 0);
        // ...and only if {value} is a NaN, perform the expensive bit
        // check. See http://crbug.com/v8/8264 for details.
        V<Word32> hi = __ Float64ExtractHighWord32(value_f64);
        GOTO_IF(__ Word32Equal(hi, kUndefinedNanUpper32), done, 1);
        GOTO(done, __ Word32Equal(hi, kHoleNanUpper32));
        BIND(done, result);
        return result;
      }
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
      case NumericKind::kFinite: {
        V<Float64> diff = __ Float64Sub(value_f64, value_f64);
        return __ Float64Equal(diff, diff);
      }
      case NumericKind::kInteger: {
        V<Float64> trunc = __ Float64RoundToZero(value_f64);
        V<Float64> diff = __ Float64Sub(value_f64, trunc);
        return __ Float64Equal(diff, 0.0);
      }
      case NumericKind::kSafeInteger: {
        Label<Word32> done(this);
        V<Float64> trunc = __ Float64RoundToZero(value_f64);
        V<Float64> diff = __ Float64Sub(value_f64, trunc);
        GOTO_IF_NOT(__ Float64Equal(diff, 0), done, 0);
        V<Word32> in_range =
            __ Float64LessThanOrEqual(__ Float64Abs(trunc), kMaxSafeInteger);
        GOTO(done, in_range);

        BIND(done, result);
        return result;
      }
      case NumericKind::kInt32: {
        Label<Word32> done(this);
        V<Word32> v32 = __ TruncateFloat64ToInt32OverflowUndefined(value_f64);
        GOTO_IF_NOT(__ Float64Equal(value_f64, __ ChangeInt32ToFloat64(v32)),
                    done, 0);
        IF (__ Word32Equal(v32, 0)) {
          // Checking -0.
          GOTO_IF(__ Int32LessThan(__ Float64ExtractHighWord32(value_f64), 0),
                  done, 0);
        }
        GOTO(done, 1);

        BIND(done, result);
        return result;
      }
      case NumericKind::kSmi: {
        Label<Word32> done(this);
        V<Word32> v32 = __ TruncateFloat64ToInt32OverflowUndefined(value_f64);
        GOTO_IF_NOT(__ Float64Equal(value_f64, __ ChangeInt32ToFloat64(v32)),
                    done, 0);
        IF (__ Word32Equal(v32, 0)) {
          // Checking -0.
          GOTO_IF(__ Int32LessThan(__ Float64ExtractHighWord32(value_f64), 0),
                  done, 0);
        }

        if constexpr (SmiValuesAre32Bits()) {
          GOTO(done, 1);
        } else {
          V<Tuple<Word32, Word32>> add = __ Int32AddCheckOverflow(v32, v32);
          V<Word32> overflow = __ template Projection<1>(add);
          GOTO_IF(overflow, done, 0);
          GOTO(done, 1);
        }

        BIND(done, result);
        return result;
      }
      case NumericKind::kMinusZero: {
        if (Is64()) {
          V<Word64> value64 = __ BitcastFloat64ToWord64(value_f64);
          return __ Word64Equal(value64, kMinusZeroBits);
        } else {
          Label<Word32> done(this);
          V<Word32> value_lo = __ Float64ExtractLowWord32(value_f64);
          GOTO_IF_NOT(__ Word32Equal(value_lo, kMinusZeroLoBits), done, 0);
          V<Word32> value_hi = __ Float64ExtractHighWord32(value_f64);
          GOTO(done, __ Word32Equal(value_hi, kMinusZeroHiBits));

          BIND(done, result);
          return result;
        }
      }
      case NumericKind::kNaN: {
        V<Word32> diff = __ Float64Equal(value_f64, value_f64);
        return __ Word32Equal(diff, 0);
      }
    }

    UNREACHABLE();
  }

  V<Word32> REDUCE(ObjectIsNumericValue)(V<Object> input, NumericKind kind,
                                         FloatRepresentation input_rep) {
    DCHECK_EQ(input_rep, FloatRepresentation::Float64());
    Label<Word32> done(this);

    switch (kind) {
      case NumericKind::kFinite:
      case NumericKind::kInteger:
      case NumericKind::kSafeInteger:
      case NumericKind::kInt32:
      case NumericKind::kSmi:
        GOTO_IF(__ IsSmi(input), done, 1);
        break;
      case NumericKind::kMinusZero:
      case NumericKind::kNaN:
        GOTO_IF(__ IsSmi(input), done, 0);
        break;
      case NumericKind::kFloat64Hole:
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      case NumericKind::kFloat64Undefined:
      case NumericKind::kFloat64UndefinedOrHole:
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
        // ObjectIsFloat64Hole is not used, but can be implemented when needed.
        UNREACHABLE();
    }

    V<Map> map = __ LoadMapField(input);
    GOTO_IF_NOT(
        __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())), done,
        0);

    V<Float64> value = __ LoadHeapNumberValue(V<HeapNumber>::Cast(input));
    GOTO(done, __ Float64Is(value, kind));

    BIND(done, result);
    return result;
  }

  V<Object> REDUCE(Convert)(V<Object> input, ConvertOp::Kind from,
                            ConvertOp::Kind to) {
    switch (to) {
      case ConvertOp::Kind::kNumber: {
        if (from == ConvertOp::Kind::kPlainPrimitive) {
          return __ template CallBuiltin<builtin::PlainPrimitiveToNumber>(
              {.input = V<PlainPrimitive>::Cast(input)});
        } else {
          DCHECK_EQ(from, ConvertOp::Kind::kString);
          return __ template CallBuiltin<builtin::StringToNumber>(
              {.input = V<String>::Cast(input)});
        }
      }
      case ConvertOp::Kind::kBoolean: {
        DCHECK_EQ(from, ConvertOp::Kind::kObject);
        return __ template CallBuiltin<builtin::ToBoolean>({.input = input});
      }
      case ConvertOp::Kind::kString: {
        DCHECK_EQ(from, ConvertOp::Kind::kNumber);
        return __ template CallBuiltin<builtin::NumberToString>(
            {.input = V<Number>::Cast(input)});
      }
      case ConvertOp::Kind::kSmi: {
        DCHECK_EQ(from, ConvertOp::Kind::kNumberOrOddball);
        Label<Smi> done(this);
        GOTO_IF(LIKELY(__ ObjectIsSmi(input)), done, V<Smi>::Cast(input));

        V<Float64> value = __ template LoadField<Float64>(
            input, AccessBuilder::ForHeapNumberOrOddballValue());
        GOTO(done, __ TagSmi(__ ReversibleFloat64ToInt32(value)));

        BIND(done, result);
        return result;
      }
      case ConvertOp::Kind::kHeapObject: {
        DCHECK_EQ(from, ConvertOp::Kind::kObject);
        ScopedVar<HeapObject> result(this, V<HeapObject>::Cast(input));
        IF (UNLIKELY(__ ObjectIsSmi(input))) {
          result =
              __ ConvertInt32ToHeapNumber(__ UntagSmi(V<Smi>::Cast(input)));
        }
        return result;
      }
      default:
        UNREACHABLE();
    }
  }

  V<JSPrimitive> REDUCE(ConvertUntaggedToJSPrimitive)(
      V<Untagged> input, ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind kind,
      RegisterRepresentation input_rep,
      ConvertUntaggedToJSPrimitiveOp::InputInterpretation input_interpretation,
      CheckForMinusZeroMode minus_zero_mode) {
    switch (kind) {
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kBigInt: {
        DCHECK(Is64());
        DCHECK_EQ(input_rep, RegisterRepresentation::Word64());
        V<Word64> input_w64 = V<Word64>::Cast(input);
        Label<BigInt> done(this);

        // BigInts with value 0 must be of size 0 (canonical form).
        GOTO_IF(__ Word64Equal(input_w64, int64_t{0}), done,
                AllocateBigInt(V<Word32>::Invalid(), V<Word64>::Invalid()));

        // The GOTO_IF above could have been changed to an unconditional GOTO,
        // in which case we are now in unreachable code, so we can skip the
        // following step and return.
        if (input_interpretation ==
            ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned) {
          // Shift sign bit into BigInt's sign bit position.
          V<Word32> bitfield = __ Word32BitwiseOr(
              BigInt::LengthBits::encode(1),
              __ TruncateWord64ToWord32(__ Word64ShiftRightLogical(
                  input_w64,
                  static_cast<int32_t>(63 - BigInt::SignBits::kShift))));

          // We use (value XOR (value >> 63)) - (value >> 63) to compute the
          // absolute value, in a branchless fashion.
          V<Word64> sign_mask =
              __ Word64ShiftRightArithmetic(input_w64, int32_t{63});
          V<Word64> absolute_value = __ Word64Sub(
              __ Word64BitwiseXor(input_w64, sign_mask), sign_mask);
          GOTO(done, AllocateBigInt(bitfield, absolute_value));
        } else {
          DCHECK_EQ(
              input_interpretation,
              ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kUnsigned);
          const auto bitfield = BigInt::LengthBits::encode(1);
          GOTO(done, AllocateBigInt(__ Word32Constant(bitfield), input_w64));
        }

        BIND(done, result);
        return result;
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kNumber: {
        if (input_rep == RegisterRepresentation::Word32()) {
          V<Word32> input_w32 = V<Word32>::Cast(input);
          if (input_interpretation ==
              ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned) {
            if (SmiValuesAre32Bits()) {
              return __ TagSmi(input_w32);
            }
            DCHECK(SmiValuesAre31Bits());

            Label<Number> done(this);
            Label<> overflow(this);

            TagSmiOrOverflow(input_w32, &overflow, &done);

            if (BIND(overflow)) {
              GOTO(done,
                   AllocateHeapNumber(__ ChangeInt32ToFloat64(input_w32)));
            }

            BIND(done, result);
            return result;
          } else {
            CHECK_EQ(
                input_interpretation,
                ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kUnsigned);
            Label<Number> done(this);

            GOTO_IF(__ Uint32LessThanOrEqual(input_w32, Smi::kMaxValue), done,
                    __ TagSmi(input_w32));
            GOTO(done, AllocateHeapNumber(__ ChangeUint32ToFloat64(input_w32)));

            BIND(done, result);
            return result;
          }
        } else if (input_rep == RegisterRepresentation::Word64()) {
          V<Word64> input_w64 = V<Word64>::Cast(input);
          if (input_interpretation ==
              ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned) {
            Label<Number> done(this);
            Label<> outside_smi_range(this);

            V<Word32> v32 = __ TruncateWord64ToWord32(input_w64);
            V<Word64> v64 = __ ChangeInt32ToInt64(v32);
            GOTO_IF_NOT(__ Word64Equal(v64, input_w64), outside_smi_range);

            if constexpr (SmiValuesAre32Bits()) {
              GOTO(done, __ TagSmi(v32));
            } else {
              TagSmiOrOverflow(v32, &outside_smi_range, &done);
            }

            if (BIND(outside_smi_range)) {
              GOTO(done,
                   AllocateHeapNumber(__ ChangeInt64ToFloat64(input_w64)));
            }

            BIND(done, result);
            return result;
          } else {
            CHECK_EQ(
                input_interpretation,
                ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kUnsigned);
            Label<Number> done(this);

            GOTO_IF(__ Uint64LessThanOrEqual(input_w64, Smi::kMaxValue), done,
                    __ TagSmi(__ TruncateWord64ToWord32(input_w64)));
            GOTO(done, AllocateHeapNumber(__ ChangeInt64ToFloat64(input_w64)));

            BIND(done, result);
            return result;
          }
        } else {
          DCHECK_EQ(input_rep, RegisterRepresentation::Float64());
          V<Float64> input_f64 = V<Float64>::Cast(input);
          Label<Number> done(this);
          Label<> outside_smi_range(this);

          V<Word32> v32 = __ TruncateFloat64ToInt32OverflowUndefined(input_f64);
          GOTO_IF_NOT(__ Float64Equal(input_f64, __ ChangeInt32ToFloat64(v32)),
                      outside_smi_range);

          if (minus_zero_mode == CheckForMinusZeroMode::kCheckForMinusZero) {
            // In case of 0, we need to check the high bits for the IEEE -0
            // pattern.
            IF (__ Word32Equal(v32, 0)) {
              GOTO_IF(
                  __ Int32LessThan(__ Float64ExtractHighWord32(input_f64), 0),
                  outside_smi_range);
            }
          }

          if constexpr (SmiValuesAre32Bits()) {
            GOTO(done, __ TagSmi(v32));
          } else {
            TagSmiOrOverflow(v32, &outside_smi_range, &done);
          }

          if (BIND(outside_smi_range)) {
            GOTO(done, AllocateHeapNumber(input_f64));
          }

          BIND(done, result);
          return result;
        }
        UNREACHABLE();
        break;
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kHeapNumber: {
        V<Float64> f64_input;
        if (input_rep == RegisterRepresentation::Word32()) {
          DCHECK_EQ(
              input_interpretation,
              ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned);
          f64_input = __ ChangeInt32ToFloat64(V<Word32>::Cast(input));
        } else {
          DCHECK_EQ(input_rep, RegisterRepresentation::Float64());
          DCHECK_EQ(
              input_interpretation,
              ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kDouble);
          f64_input = V<Float64>::Cast(input);
        }
        return AllocateHeapNumber(f64_input);
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::
          kHeapNumberOrUndefined: {
        DCHECK_EQ(input_rep, RegisterRepresentation::Float64());
        V<Float64> input_f64 = V<Float64>::Cast(input);
        DCHECK_EQ(input_interpretation,
                  any_of(ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                             kDoubleOrHole,
                         ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                             kDoubleOrUndefined,
                         ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                             kDoubleOrUndefinedOrHole));
        Label<Union<HeapNumber, Undefined>> done(this);
        Label<> allocate_heap_number(this);

        // First check whether {input} is a NaN at all...
        IF (UNLIKELY(__ Float64IsNaN(input_f64))) {
          // ...and only if {input} is a NaN, perform the expensive signaling
          // NaN bit check. See http://crbug.com/v8/8264 for details.
          bool need_hole_check = false, need_undefined_check = false;
          switch (input_interpretation) {
            case ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                kDoubleOrHole:
              need_hole_check = true;
              break;
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
            case ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                kDoubleOrUndefinedOrHole:
              need_hole_check = true;
              [[fallthrough]];
            case ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
                kDoubleOrUndefined:
              need_undefined_check = true;
              break;
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
            default:
              UNREACHABLE();
          }

          OptionalV<Word32> high_word;
          if (need_hole_check) {
            high_word = __ Float64ExtractHighWord32(input_f64);
            GOTO_IF(__ Word32Equal(high_word.value(), kHoleNanUpper32), done,
                    __ HeapConstant(factory_->undefined_value()));
          }
          if (need_undefined_check) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
            if (!high_word.has_value()) {
              high_word = __ Float64ExtractHighWord32(input_f64);
            }
            GOTO_IF(__ Word32Equal(high_word.value(), kUndefinedNanUpper32),
                    done, __ HeapConstant(factory_->undefined_value()));
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
          }
        }
        GOTO(done, AllocateHeapNumber(input_f64));

        BIND(done, result);
        return result;
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kSmi: {
        DCHECK_EQ(input_rep, RegisterRepresentation::Word32());
        DCHECK_EQ(input_interpretation,
                  ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned);
        return __ TagSmi(V<Word32>::Cast(input));
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kBoolean: {
        DCHECK_EQ(input_rep, RegisterRepresentation::Word32());
        DCHECK_EQ(input_interpretation,
                  ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned);
        Label<Boolean> done(this);

        IF (V<Word32>::Cast(input)) {
          GOTO(done, __ HeapConstant(factory_->true_value()));
        } ELSE {
          GOTO(done, __ HeapConstant(factory_->false_value()));
        }

        BIND(done, result);
        return result;
      }
      case ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kString: {
        DCHECK_EQ(input_rep, RegisterRepresentation::Word32());
        V<Word32> input_w32 = V<Word32>::Cast(input);

        switch (input_interpretation) {
          case ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kCharCode:
            return StringFromSingleCharCode(
                __ Word32BitwiseAnd(input_w32, 0xFFFF));
          case ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
              kCodePoint: {
            return StringFromSingleCodePoint(input_w32, UnicodeEncoding::UTF32);
          }
          default:
            UNREACHABLE();
        }
      }
    }

    UNREACHABLE();
  }

  V<JSPrimitive> REDUCE(ConvertWordToSmiOrDeopt)(
      V<Untagged> input, V<EagerFrameState> frame_state,
      RegisterRepresentation input_rep,
      ConvertWordToSmiOrDeoptOp::InputInterpretation input_interpretation,
      const FeedbackSource& feedback) {
    if (input_rep == RegisterRepresentation::Word32()) {
      V<Word32> input_w32 = V<Word32>::Cast(input);
      if (input_interpretation ==
          ConvertWordToSmiOrDeoptOp::InputInterpretation::kSigned) {
        if constexpr (SmiValuesAre32Bits()) {
          return __ TagSmi(input_w32);
        } else {
          V<Tuple<Word32, Word32>> test =
              __ Int32AddCheckOverflow(input_w32, input_w32);
          __ DeoptimizeIf(__ template Projection<1>(test), frame_state,
                          DeoptimizeReason::kLostPrecision, feedback);
          return __ BitcastWord32ToSmi(__ template Projection<0>(test));
        }
      } else {
        DCHECK_EQ(input_interpretation,
                  ConvertWordToSmiOrDeoptOp::InputInterpretation::kUnsigned);
        V<Word32> check = __ Uint32LessThanOrEqual(input_w32, Smi::kMaxValue);
        __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kLostPrecision,
                           feedback);
        return __ TagSmi(input_w32);
      }
    } else {
      DCHECK_EQ(input_rep, RegisterRepresentation::Word64());
      V<Word64> input_w64 = V<Word64>::Cast(input);
      if (input_interpretation ==
          ConvertWordToSmiOrDeoptOp::InputInterpretation::kSigned) {
        V<Word32> i32 = __ TruncateWord64ToWord32(input_w64);
        V<Word32> check = __ Word64Equal(__ ChangeInt32ToInt64(i32), input_w64);
        __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kLostPrecision,
                           feedback);
        if constexpr (SmiValuesAre32Bits()) {
          return __ TagSmi(i32);
        } else {
          V<Tuple<Word32, Word32>> test = __ Int32AddCheckOverflow(i32, i32);
          __ DeoptimizeIf(__ template Projection<1>(test), frame_state,
                          DeoptimizeReason::kLostPrecision, feedback);
          return __ BitcastWord32ToSmi(__ template Projection<0>(test));
        }
      } else {
        DCHECK_EQ(input_interpretation,
                  ConvertWordToSmiOrDeoptOp::InputInterpretation::kUnsigned);
        V<Word32> check = __ Uint64LessThanOrEqual(
            input_w64, static_cast<uint64_t>(Smi::kMaxValue));
        __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kLostPrecision,
                           feedback);
        return __ TagSmi(__ TruncateWord64ToWord32(input_w64));
      }
    }

    UNREACHABLE();
  }

  V<Untagged> REDUCE(ConvertJSPrimitiveToUntagged)(
      V<JSPrimitive> object, ConvertJSPrimitiveToUntaggedOp::UntaggedKind kind,
      ConvertJSPrimitiveToUntaggedOp::InputAssumptions input_assumptions) {
    switch (kind) {
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kInt32:
        if (input_assumptions ==
            ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kSmi) {
          return __ UntagSmi(V<Smi>::Cast(object));
        } else if (input_assumptions ==
                   ConvertJSPrimitiveToUntaggedOp::InputAssumptions::
                       kNumberOrOddball) {
          Label<Word32> done(this);

          IF (LIKELY(__ ObjectIsSmi(object))) {
            GOTO(done, __ UntagSmi(V<Smi>::Cast(object)));
          } ELSE {
            V<Float64> value = __ template LoadField<Float64>(
                object, AccessBuilder::ForHeapNumberOrOddballValue());
            GOTO(done, __ ReversibleFloat64ToInt32(value));
          }

          BIND(done, result);
          return result;
        } else {
          DCHECK_EQ(input_assumptions, ConvertJSPrimitiveToUntaggedOp::
                                           InputAssumptions::kPlainPrimitive);
          Label<Word32> done(this);
          GOTO_IF(LIKELY(__ ObjectIsSmi(object)), done,
                  __ UntagSmi(V<Smi>::Cast(object)));
          V<Number> number =
              __ ConvertPlainPrimitiveToNumber(V<PlainPrimitive>::Cast(object));
          GOTO_IF(__ ObjectIsSmi(number), done,
                  __ UntagSmi(V<Smi>::Cast(number)));
          V<Float64> f64 = __ LoadHeapNumberValue(V<HeapNumber>::Cast(number));
          GOTO(done, __ JSTruncateFloat64ToWord32(f64));
          BIND(done, result);
          return result;
        }
        UNREACHABLE();
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kInt64:
        if (input_assumptions ==
            ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kSmi) {
          return __ ChangeInt32ToInt64(__ UntagSmi(V<Smi>::Cast(object)));
        } else {
          DCHECK_EQ(input_assumptions, ConvertJSPrimitiveToUntaggedOp::
                                           InputAssumptions::kNumberOrOddball);
          Label<Word64> done(this);

          IF (LIKELY(__ ObjectIsSmi(object))) {
            GOTO(done,
                 __ ChangeInt32ToInt64(__ UntagSmi(V<Smi>::Cast(object))));
          } ELSE {
            V<Float64> value = __ template LoadField<Float64>(
                object, AccessBuilder::ForHeapNumberOrOddballValue());
            GOTO(done, __ ReversibleFloat64ToInt64(value));
          }

          BIND(done, result);
          return result;
        }
        UNREACHABLE();
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kUint32: {
        DCHECK_EQ(
            input_assumptions,
            ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kNumberOrOddball);
        Label<Word32> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done, __ UntagSmi(V<Smi>::Cast(object)));
        } ELSE {
          V<Float64> value = __ template LoadField<Float64>(
              object, AccessBuilder::ForHeapNumberOrOddballValue());
          GOTO(done, __ ReversibleFloat64ToUint32(value));
        }

        BIND(done, result);
        return result;
      }
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kBit:
        DCHECK_EQ(input_assumptions,
                  ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kBoolean);
        return __ TaggedEqual(object, __ HeapConstant(factory_->true_value()));
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kFloat64: {
        if (input_assumptions ==
            ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kSmi) {
          return __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object)));
        } else if (input_assumptions ==
                   ConvertJSPrimitiveToUntaggedOp::InputAssumptions::
                       kNumberOrOddball) {
          Label<Float64> done(this);

          IF (LIKELY(__ ObjectIsSmi(object))) {
            GOTO(done,
                 __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
          } ELSE {
            V<Float64> value = __ template LoadField<Float64>(
                object, AccessBuilder::ForHeapNumberOrOddballValue());
            GOTO(done, value);
          }

          BIND(done, result);
          return result;
        } else if (input_assumptions == ConvertJSPrimitiveToUntaggedOp::
                                            InputAssumptions::kSmiOrHole) {
          ScopedVar<Float64> result(this);
          IF (LIKELY(__ ObjectIsSmi(object))) {
            result = __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object)));
          } ELSE {
            result = __ Float64Constant(i::Float64::FromBits(kHoleNanInt64));
          }
          return result;
        } else if (input_assumptions == ConvertJSPrimitiveToUntaggedOp::
                                            InputAssumptions::kNumberOrHole) {
          Label<Float64> done(this);
          GOTO_IF(__ ObjectIsSmi(object), done,
                  __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
          GOTO_IF(LIKELY(__ TaggedEqual(
                      object, __ HeapConstant(factory_->the_hole_value()))),
                  done,
                  __ Float64Constant(i::Float64::FromBits(kHoleNanInt64)));

          V<Float64> value = __ template LoadField<Float64>(
              object, AccessBuilder::ForHeapNumberValue());
          GOTO(done, value);

          BIND(done, result);
          return result;
        } else {
          DCHECK_EQ(input_assumptions, ConvertJSPrimitiveToUntaggedOp::
                                           InputAssumptions::kPlainPrimitive);
          Label<Float64> done(this);
          GOTO_IF(LIKELY(__ ObjectIsSmi(object)), done,
                  __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
          V<Number> number =
              __ ConvertPlainPrimitiveToNumber(V<PlainPrimitive>::Cast(object));
          GOTO_IF(__ ObjectIsSmi(number), done,
                  __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(number))));
          V<Float64> f64 = __ LoadHeapNumberValue(V<HeapNumber>::Cast(number));
          GOTO(done, f64);
          BIND(done, result);
          return result;
        }
      }
      case ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kHoleyFloat64: {
        DCHECK_EQ(
            input_assumptions,
            ConvertJSPrimitiveToUntaggedOp::InputAssumptions::kNumberOrOddball);
        Label<Float64> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done,
               __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          V<Map> map = __ LoadMapField(V<HeapObject>::Cast(object));
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
          GOTO_IF(
              __ TaggedEqual(map, __ HeapConstant(factory_->undefined_map())),
              done, __ Float64Constant(internal::Float64::undefined_nan()));
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
          IF (UNLIKELY(
                  __ TaggedEqual(map, __ HeapConstant(factory_->hole_map())))) {
            __ Unreachable();
          }

          V<Float64> value = __ template LoadField<Float64>(
              object, AccessBuilder::ForHeapNumberOrOddballValue());
          V<Float64> silenced_value = __ Float64SilenceNaN(value);
          GOTO(done, silenced_value);
        }

        BIND(done, result);
        return result;
      }
    }
    UNREACHABLE();
  }

  V<Untagged> REDUCE(ConvertJSPrimitiveToUntaggedOrDeopt)(
      V<Object> object, V<EagerFrameState> frame_state,
      ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind from_kind,
      ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind to_kind,
      CheckForMinusZeroMode minus_zero_mode, const FeedbackSource& feedback) {
    switch (to_kind) {
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kInt32: {
        if (from_kind ==
            ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kSmi) {
          __ DeoptimizeIfNot(__ ObjectIsSmi(object), frame_state,
                             DeoptimizeReason::kNotASmi, feedback);
          return __ UntagSmi(V<Smi>::Cast(object));
        } else {
          DCHECK_EQ(
              from_kind,
              ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber);
          Label<Word32> done(this);

          IF (LIKELY(__ ObjectIsSmi(object))) {
            GOTO(done, __ UntagSmi(V<Smi>::Cast(object)));
          } ELSE {
            V<Map> map = __ LoadMapField(object);
            __ DeoptimizeIfNot(
                __ TaggedEqual(map,
                               __ HeapConstant(factory_->heap_number_map())),
                frame_state, DeoptimizeReason::kNotAHeapNumber, feedback);
            V<Float64> heap_number_value =
                __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));

            GOTO(done,
                 __ ChangeFloat64ToInt32OrDeopt(heap_number_value, frame_state,
                                                minus_zero_mode, feedback));
          }

          BIND(done, result);
          return result;
        }
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::
          kAdditiveSafeInteger: {
        DCHECK_EQ(
            from_kind,
            ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber);
        Label<Word64> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done, __ ChangeInt32ToInt64(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          V<Map> map = __ LoadMapField(object);
          __ DeoptimizeIfNot(
              __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
              frame_state, DeoptimizeReason::kNotAHeapNumber, feedback);
          V<Float64> heap_number_value =
              __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));
          GOTO(done,
               __ ChangeFloat64ToAdditiveSafeIntegerOrDeopt(
                   heap_number_value, frame_state, minus_zero_mode, feedback));
        }

        BIND(done, result);
        return result;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kInt64: {
        DCHECK_EQ(
            from_kind,
            ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber);
        Label<Word64> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done, __ ChangeInt32ToInt64(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          V<Map> map = __ LoadMapField(object);
          __ DeoptimizeIfNot(
              __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
              frame_state, DeoptimizeReason::kNotAHeapNumber, feedback);
          V<Float64> heap_number_value =
              __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));
          GOTO(done,
               __ ChangeFloat64ToInt64OrDeopt(heap_number_value, frame_state,
                                              minus_zero_mode, feedback));
        }

        BIND(done, result);
        return result;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kUint64: {
        DCHECK_EQ(
            from_kind,
            ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber);
        Label<Word64> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          V<Word32> untagged = __ UntagSmi(V<Smi>::Cast(object));
          __ DeoptimizeIf(__ Int32LessThan(untagged, 0), frame_state,
                          DeoptimizeReason::kLostPrecision, feedback);
          GOTO(done, __ ChangeUint32ToUint64(untagged));
        } ELSE {
          V<Map> map = __ LoadMapField(object);
          __ DeoptimizeIfNot(
              __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
              frame_state, DeoptimizeReason::kNotAHeapNumber, feedback);
          V<Float64> heap_number_value =
              __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));
          GOTO(done,
               __ ChangeFloat64ToUint64OrDeopt(heap_number_value, frame_state,
                                               minus_zero_mode, feedback));
        }

        BIND(done, result);
        return result;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kFloat64: {
        Label<Float64> done(this);

        // In the Smi case, just convert to int32 and then float64.
        // Otherwise, check heap numberness and load the number.
        IF (__ ObjectIsSmi(object)) {
          GOTO(done,
               __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          GOTO(done, ConvertHeapObjectToFloat64OrDeopt(object, frame_state,
                                                       from_kind, feedback));
        }

        BIND(done, result);
        return result;
      }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      // TODO(nicohartmann): Consider merging this into
      // ConvertHeapObjectToFloat64OrDeopt.
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kHoleyFloat64: {
        DCHECK(from_kind == ConvertJSPrimitiveToUntaggedOrDeoptOp::
                                JSPrimitiveKind::kNumberOrUndefined ||
               from_kind == ConvertJSPrimitiveToUntaggedOrDeoptOp::
                                JSPrimitiveKind::kNumberOrOddball);
        Label<Float64> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done,
               __ ChangeInt32ToFloat64(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          V<Map> map = __ LoadMapField(V<HeapObject>::Cast(object));
          GOTO_IF(
              __ TaggedEqual(map, __ HeapConstant(factory_->undefined_map())),
              done, __ Float64Constant(internal::Float64::undefined_nan()));
          IF (UNLIKELY(
                  __ TaggedEqual(map, __ HeapConstant(factory_->hole_map())))) {
            __ Unreachable();
          }

          if (from_kind == ConvertJSPrimitiveToUntaggedOrDeoptOp::
                               JSPrimitiveKind::kNumberOrUndefined) {
            from_kind =
                ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber;
          }
          V<Float64> value = ConvertHeapObjectToFloat64OrDeopt(
              object, frame_state, from_kind, feedback, map);
          V<Float64> silenced_value = __ Float64SilenceNaN(value);
          GOTO(done, silenced_value);
        }

        BIND(done, result);
        return result;
      }
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

      case ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kArrayIndex: {
        DCHECK_EQ(from_kind, ConvertJSPrimitiveToUntaggedOrDeoptOp::
                                 JSPrimitiveKind::kNumberOrString);
        Label<WordPtr> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          // In the Smi case, just convert to intptr_t.
          GOTO(done, __ ChangeInt32ToIntPtr(__ UntagSmi(V<Smi>::Cast(object))));
        } ELSE {
          V<Map> map = __ LoadMapField(object);
          IF (LIKELY(__ TaggedEqual(
                  map, __ HeapConstant(factory_->heap_number_map())))) {
            V<Float64> heap_number_value =
                __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));
            // Perform Turbofan's "CheckedFloat64ToIndex"
            {
              if constexpr (Is64()) {
                V<Word64> i64 = __ TruncateFloat64ToInt64OverflowUndefined(
                    heap_number_value);
                // The TruncateKind above means there will be a precision loss
                // in case INT64_MAX input is passed, but that precision loss
                // would not be detected and would not lead to a deoptimization
                // from the first check. But in this case, we'll deopt anyway
                // because of the following checks.
                __ DeoptimizeIfNot(__ Float64Equal(__ ChangeInt64ToFloat64(i64),
                                                   heap_number_value),
                                   frame_state,
                                   DeoptimizeReason::kLostPrecisionOrNaN,
                                   feedback);
                __ DeoptimizeIfNot(
                    __ IntPtrLessThan(i64, kMaxSafeIntegerUint64), frame_state,
                    DeoptimizeReason::kNotAnArrayIndex, feedback);
                __ DeoptimizeIfNot(
                    __ IntPtrLessThan(-kMaxSafeIntegerUint64, i64), frame_state,
                    DeoptimizeReason::kNotAnArrayIndex, feedback);
                GOTO(done, i64);
              } else {
                V<Word32> i32 = __ TruncateFloat64ToInt32OverflowUndefined(
                    heap_number_value);
                __ DeoptimizeIfNot(__ Float64Equal(__ ChangeInt32ToFloat64(i32),
                                                   heap_number_value),
                                   frame_state,
                                   DeoptimizeReason::kLostPrecisionOrNaN,
                                   feedback);
                GOTO(done, i32);
              }
            }
          } ELSE {
#if V8_STATIC_ROOTS_BOOL
            V<Word32> is_string_map = __ IsStringMap(map);
#else
            V<Word32> instance_type = __ LoadInstanceTypeField(map);
            V<Word32> is_string_map =
                __ Uint32LessThan(instance_type, FIRST_NONSTRING_TYPE);
#endif
            __ DeoptimizeIfNot(is_string_map, frame_state,
                               DeoptimizeReason::kNotAString, feedback);

            auto sig =
                FixedSizeSignature<MachineType>::Returns(MachineType::Int32())
                    .Params(MachineType::TaggedPointer());
            // String::ToArrayIndex disallows GC. It can cache the hash in
            // the string.
            constexpr OpEffects effects = OpEffects()
                                              .CanReadMemory()
                                              .CanWriteMemory()
                                              .CanDependOnChecks();
            // NOTE: String::ToArrayIndex() currently returns int32_t.
            V<WordPtr> index = __ ChangeInt32ToIntPtr(__ template CallC<Word32>(
                &sig, ExternalReference::string_to_array_index_function(),
                object, effects));
            __ DeoptimizeIf(__ WordPtrEqual(index, -1), frame_state,
                            DeoptimizeReason::kNotAnArrayIndex, feedback);
            GOTO(done, index);
          }
        }

        BIND(done, result);
        return result;
      }
    }
    UNREACHABLE();
  }

  V<Word> REDUCE(TruncateJSPrimitiveToUntagged)(
      V<JSPrimitive> object, TruncateJSPrimitiveToUntaggedOp::UntaggedKind kind,
      TruncateJSPrimitiveToUntaggedOp::InputAssumptions input_assumptions) {
    switch (kind) {
      case TruncateJSPrimitiveToUntaggedOp::UntaggedKind::kInt32: {
        if (input_assumptions ==
            TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kSmiOrHole) {
          // Merge in the tagged domain and untag once at the end. This keeps
          // the UntagSmi out of the Smi-branch so consumers see a single
          // ShiftRightArithmeticShiftOutZeros (untag) feeding their own shift
          // or mask, enabling the consecutive-shift fold and the Ubfx pattern
          // in arm64 instruction selection.
          // Hole -> undefined -> NaN -> truncates to zero, which equals
          // UntagSmi(Smi::zero()).
          ScopedVar<Object> tagged(this);
          IF (LIKELY(__ ObjectIsSmi(object))) {
            tagged = object;
          } ELSE {
            tagged = __ SmiZeroConstant();
          }
          return __ UntagSmi(V<Smi>::Cast(V<Object>(tagged)));
        }

        DCHECK_EQ(input_assumptions,
                  any_of(TruncateJSPrimitiveToUntaggedOp::InputAssumptions::
                             kNumberOrOddball,
                         TruncateJSPrimitiveToUntaggedOp::InputAssumptions::
                             kNumberOrOddballOrHole));
        Label<Word32> done(this);

        IF (LIKELY(__ ObjectIsSmi(object))) {
          GOTO(done, __ UntagSmi(V<Smi>::Cast(object)));
        } ELSE {
          if (input_assumptions ==
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::
                  kNumberOrOddballOrHole) {
            IF (LIKELY(__ IsTheHole(object))) {
              // Hole -> undefined -> NaN -> truncates to zero.
              GOTO(done, 0);
            }
          }
          V<Float64> number_value = __ template LoadField<Float64>(
              object, AccessBuilder::ForHeapNumberOrOddballValue());
          GOTO(done, __ JSTruncateFloat64ToWord32(number_value));
        }

        BIND(done, result);
        return result;
      }
      case TruncateJSPrimitiveToUntaggedOp::UntaggedKind::kInt64: {
        DCHECK_EQ(input_assumptions,
                  TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kBigInt);
        DCHECK(Is64());
        Label<Word64> done(this);

        V<Word32> bitfield = __ template LoadField<Word32>(
            object, AccessBuilder::ForBigIntBitfield());
        IF (__ Word32Equal(bitfield, 0)) {
          GOTO(done, 0);
        } ELSE {
          V<Word64> lsd = __ template LoadField<Word64>(
              object, AccessBuilder::ForBigIntLeastSignificantDigit64());
          V<Word32> sign =
              __ Word32BitwiseAnd(bitfield, BigInt::SignBits::kMask);
          IF (__ Word32Equal(sign, 1)) {
            GOTO(done, __ Word64Sub(0, lsd));
          }

          GOTO(done, lsd);
        }

        BIND(done, result);
        return result;
      }
      case TruncateJSPrimitiveToUntaggedOp::UntaggedKind::kBit: {
        Label<Word32> done(this);

        if (input_assumptions ==
            TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject) {
          // Perform Smi check.
          IF (UNLIKELY(__ ObjectIsSmi(object))) {
            GOTO(done, __ Word32Equal(__ TaggedEqual(object, __ TagSmi(0)), 0));
          }

          // Otherwise fall through into HeapObject case.
        } else {
          DCHECK_EQ(
              input_assumptions,
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kHeapObject);
        }

#if V8_STATIC_ROOTS_BOOL
        // Check if {object} is a falsey root. Undefined is the first root, so
        // it's the smallest possible pointer value, which means we don't have
        // to subtract it for the range check. All falsey roots precede {true},
        // so `< kTrueValue` matches exactly {undefined, null, "", false};
        // {true} falls through to the map checks below (boolean_map is
        // detectable and neither HeapNumber nor BigInt), avoiding a duplicate
        // comparison against kTrueValue.
        static_assert(StaticReadOnlyRoot::kFirstAllocatedRoot ==
                      StaticReadOnlyRoot::kUndefinedValue);
        static_assert(StaticReadOnlyRoot::kUndefinedValue + sizeof(Undefined) ==
                      StaticReadOnlyRoot::kNullValue);
        static_assert(StaticReadOnlyRoot::kNullValue + sizeof(Null) ==
                      StaticReadOnlyRoot::kempty_string);
        static_assert(StaticReadOnlyRoot::kempty_string +
                          SeqOneByteString::SizeFor(0) ==
                      StaticReadOnlyRoot::kFalseValue);
        static_assert(StaticReadOnlyRoot::kFalseValue + sizeof(False) ==
                      StaticReadOnlyRoot::kTrueValue);
        V<Word32> object_as_word32 = __ TruncateWordPtrToWord32(
            __ BitcastHeapObjectToWordPtr(V<HeapObject>::Cast(object)));
        GOTO_IF(
            __ Uint32LessThan(object_as_word32, StaticReadOnlyRoot::kTrueValue),
            done, 0);
#else
        // Check if {object} is false. ({true} falls through to the map checks
        // below.)
        GOTO_IF(
            __ TaggedEqual(object, __ HeapConstant(factory_->false_value())),
            done, 0);

        // Check if {object} is the empty string.
        GOTO_IF(
            __ TaggedEqual(object, __ HeapConstant(factory_->empty_string())),
            done, 0);

        // Only check null and undefined if we're not going to check the
        // undetectable bit.
        if (DependOnNoUndetectableObjectsProtector()) {
          // Check if {object} is the null value.
          GOTO_IF(
              __ TaggedEqual(object, __ HeapConstant(factory_->null_value())),
              done, 0);

          // Check if {object} is the undefined value.
          GOTO_IF(__ TaggedEqual(object,
                                 __ HeapConstant(factory_->undefined_value())),
                  done, 0);
        }
#endif

        // Load the map of {object}.
        V<Map> map = __ LoadMapField(object);

        if (!DependOnNoUndetectableObjectsProtector()) {
          // Check if the {object} is undetectable and immediately return false.
          V<Word32> bitfield = __ template LoadField<Word32>(
              map, AccessBuilder::ForMapBitField());
          GOTO_IF(__ Word32BitwiseAnd(bitfield,
                                      Map::Bits1::IsUndetectableBit::kMask),
                  done, 0);
        }

        // Check if {object} is a HeapNumber.
        IF (UNLIKELY(__ TaggedEqual(
                map, __ HeapConstant(factory_->heap_number_map())))) {
          // For HeapNumber {object}, just check that its value is not 0.0, -0.0
          // or NaN.
          V<Float64> number_value =
              __ LoadHeapNumberValue(V<HeapNumber>::Cast(object));
          GOTO(done, __ Float64LessThan(0.0, __ Float64Abs(number_value)));
        }

        // Check if {object} is a BigInt.
        IF (UNLIKELY(
                __ TaggedEqual(map, __ HeapConstant(factory_->bigint_map())))) {
          V<Word32> bitfield = __ template LoadField<Word32>(
              object, AccessBuilder::ForBigIntBitfield());
          GOTO(done, __ IsNonZero(__ Word32BitwiseAnd(
                         bitfield, BigInt::LengthBits::kMask)));
        }

        // All other values that reach here are true.
        GOTO(done, 1);

        BIND(done, result);
        return result;
      }
    }
    UNREACHABLE();
  }

  V<Word> REDUCE(TruncateJSPrimitiveToWord32OrDeopt)(
      V<JSPrimitive> input, V<EagerFrameState> frame_state,
      TruncateJSPrimitiveToWord32OrDeoptOp::InputRequirement input_requirement,
      const FeedbackSource& feedback) {
    Label<Word32> done(this);
    // In the Smi case, just convert to int32.
    GOTO_IF(LIKELY(__ ObjectIsSmi(input)), done,
            __ UntagSmi(V<Smi>::Cast(input)));

    // Otherwise, check that it's a heap number or oddball and truncate the
    // value to int32.
    V<Float64> number_value = ConvertHeapObjectToFloat64OrDeopt(
        input, frame_state, input_requirement, feedback);
    GOTO(done, __ JSTruncateFloat64ToWord32(number_value));

    BIND(done, result);
    return result;
  }

  V<Word32> JSAnyIsNotPrimitiveHeapObject(
      V<Object> value, V<Map> value_map = V<Map>::Invalid()) {
    if (!value_map.valid()) {
      value_map = __ LoadMapField(value);
    }
#if V8_STATIC_ROOTS_BOOL
    // Assumes only primitive objects and JS_RECEIVER's are passed here. All
    // primitive object's maps are in RO space and are allocated before all
    // JS_RECEIVER maps. Thus primitive object maps have smaller (compressed)
    // addresses.
    return __ Uint32LessThan(
        InstanceTypeChecker::kNonJsReceiverMapLimit,
        __ TruncateWordPtrToWord32(__ BitcastHeapObjectToWordPtr(value_map)));
#else
    static_assert(LAST_TYPE == LAST_JS_RECEIVER_TYPE);
    V<Word32> value_instance_type = __ LoadInstanceTypeField(value_map);
    return __ Uint32LessThanOrEqual(FIRST_JS_RECEIVER_TYPE,
                                    value_instance_type);
#endif
  }

  V<Object> REDUCE(ConvertJSPrimitiveToObject)(V<JSPrimitive> value,
                                               V<Context> native_context,
                                               V<JSGlobalProxy> global_proxy,
                                               ConvertReceiverMode mode) {
    switch (mode) {
      case ConvertReceiverMode::kNullOrUndefined:
        return global_proxy;
      case ConvertReceiverMode::kNotNullOrUndefined:
      case ConvertReceiverMode::kAny: {
        Label<Object> done(this);

        // Check if {value} is already a JSReceiver (or null/undefined).
        Label<> convert_to_object(this);
        GOTO_IF(UNLIKELY(__ ObjectIsSmi(value)), convert_to_object);
        GOTO_IF_NOT(LIKELY(__ JSAnyIsNotPrimitiveHeapObject(value)),
                    convert_to_object);
        GOTO(done, value);

        // Wrap the primitive {value} into a JSPrimitiveWrapper.
        if (BIND(convert_to_object)) {
          if (mode != ConvertReceiverMode::kNotNullOrUndefined) {
            // Replace the {value} with the {global_proxy}.
            GOTO_IF(UNLIKELY(__ TaggedEqual(
                        value, __ HeapConstant(factory_->undefined_value()))),
                    done, global_proxy);
            GOTO_IF(UNLIKELY(__ TaggedEqual(
                        value, __ HeapConstant(factory_->null_value()))),
                    done, global_proxy);
          }
          GOTO(done, __ template CallBuiltin<builtin::ToObject>(
                         native_context, {.input = value}));
        }

        BIND(done, result);
        return result;
      }
    }
    UNREACHABLE();
  }

  enum class StringEncoding { kOneByte, kTwoByte, kUnknown };
  StringEncoding GetStringEncoding(V<String> string) {
    const ConstantOp* constant =
        __ Get(string).template TryCast<Opmask::kHeapConstant>();
    if (!constant) return StringEncoding::kUnknown;

    UnparkedScopeIfNeeded unpark(broker_);
    HeapObjectRef ref = MakeRef(broker_, constant->handle());
    if (!V8_LIKELY(ref.IsString())) {
      // This can only happen in unreachable code.
      return StringEncoding::kUnknown;
    }

    return ref.AsString().IsOneByteRepresentation() ? StringEncoding::kOneByte
                                                    : StringEncoding::kTwoByte;
  }

  V<ConsString> REDUCE(NewConsString)(V<Word32> length, V<String> first,
                                      V<String> second) {
    ScopedVar<Map> map(this);

    // Determine the instance types of {first} and {second}.
    StringEncoding first_encoding = GetStringEncoding(first);
    StringEncoding second_encoding = GetStringEncoding(second);

    // Determine the proper map for the resulting ConsString.
    // If either of {first} or {second} is a 2-byte string, then we create a
    // 2-byte string. If both {first} and {second} are one-byte strings, we
    // create a new 1-byte string.
    if (first_encoding == StringEncoding::kTwoByte ||
        second_encoding == StringEncoding::kTwoByte) {
      map = __ HeapConstant(factory_->cons_two_byte_string_map());
    } else if (first_encoding == StringEncoding::kOneByte &&
               second_encoding == StringEncoding::kOneByte) {
      map = __ HeapConstant(factory_->cons_one_byte_string_map());
    } else {
      V<Word32> first_type, second_type;
      constexpr int kAllOnesMask = -1;
      if (first_encoding == StringEncoding::kUnknown) {
        V<Map> first_map = __ LoadMapField(first);
        first_type = __ LoadInstanceTypeField(first_map);
      } else {
        DCHECK_EQ(first_encoding, StringEncoding::kOneByte);
        first_type = __ Word32Constant(kAllOnesMask);
      }
      if (second_encoding == StringEncoding::kUnknown) {
        V<Map> second_map = __ LoadMapField(second);
        second_type = __ LoadInstanceTypeField(second_map);
      } else {
        DCHECK_EQ(second_encoding, StringEncoding::kOneByte);
        second_type = __ Word32Constant(kAllOnesMask);
      }

      static_assert(kOneByteStringTag != 0);
      static_assert(kTwoByteStringTag == 0);
      V<Word32> instance_type = __ Word32BitwiseAnd(first_type, second_type);
      V<Word32> encoding =
          __ Word32BitwiseAnd(instance_type, kStringEncodingMask);
      IF (__ Word32Equal(encoding, kTwoByteStringTag)) {
        map = __ HeapConstant(factory_->cons_two_byte_string_map());
      } ELSE {
        map = __ HeapConstant(factory_->cons_one_byte_string_map());
      }
    }

    // Allocate the resulting ConsString.
    auto string = __ template Allocate<ConsString>(
        sizeof(ConsString), AllocationType::kYoung, kTaggedAligned);
    __ InitializeField(string, AccessBuilder::ForMap(), map);
    __ InitializeField(string, AccessBuilder::ForNameRawHashField(),
                       __ Word32Constant(Name::kEmptyHashField));
    __ InitializeField(string, AccessBuilder::ForStringLength(), length);
    __ InitializeField(string, AccessBuilder::ForConsStringFirst(), first);
    __ InitializeField(string, AccessBuilder::ForConsStringSecond(), second);
    return __ FinishInitialization(std::move(string));
  }

  V<AnyFixedArray> REDUCE(NewArray)(V<WordPtr> length, NewArrayOp::Kind kind,
                                    AllocationType allocation_type) {
    Label<AnyFixedArray> done(this);

    GOTO_IF(__ WordPtrEqual(length, 0), done,
            __ HeapConstant(factory_->empty_fixed_array()));

    // Compute the effective size of the backing store.
    intptr_t size_log2;
    Handle<Map> array_map;
    // TODO(nicohartmann@): Replace ElementAccess by a Turboshaft replacement.
    ElementAccess access;
    V<Any> the_hole_value;
    switch (kind) {
      case NewArrayOp::Kind::kDouble: {
        size_log2 = kDoubleSizeLog2;
        array_map = factory_->fixed_double_array_map();
        access = {kTaggedBase, OFFSET_OF_DATA_START(FixedDoubleArray),
                  compiler::Type::NumberOrHole(), MachineType::Float64(),
                  kNoWriteBarrier};
        the_hole_value =
            __ Float64Constant(i::Float64::FromBits(kHoleNanInt64));
        break;
      }
      case NewArrayOp::Kind::kObject: {
        size_log2 = kTaggedSizeLog2;
        array_map = factory_->fixed_array_map();
        access = {kTaggedBase, OFFSET_OF_DATA_START(FixedArray),
                  compiler::Type::Any(), MachineType::AnyTagged(),
                  kNoWriteBarrier};
        the_hole_value = __ HeapConstant(factory_->the_hole_value());
        break;
      }
    }
    V<WordPtr> size =
        __ WordPtrAdd(__ WordPtrShiftLeft(length, static_cast<int>(size_log2)),
                      access.header_size);

    // Allocate the result and initialize the header.
    auto uninitialized_array = __ template Allocate<AnyFixedArray>(
        size, allocation_type, kTaggedAligned);
    __ InitializeField(uninitialized_array, AccessBuilder::ForMap(),
                       __ HeapConstant(array_map));
    __ InitializeField(uninitialized_array,
                       AccessBuilder::ForFixedArrayLength(),
                       __ TruncateWordPtrToWord32(length));
#if TAGGED_SIZE_8_BYTES
    __ InitializeField(uninitialized_array,
                       AccessBuilder::ForFixedArrayLengthPadding(),
                       __ Word32Constant(0));
#endif

    ScopedVar<WordPtr> index(this, 0);

    WHILE(__ UintPtrLessThan(index, length)) {
      __ InitializeNonArrayBufferElement(uninitialized_array, access, index,
                                         the_hole_value);
      // Advance the {index}.
      index = __ WordPtrAdd(index, 1);
    }

    GOTO(done, __ FinishInitialization(std::move(uninitialized_array)));

    BIND(done, result);
    return result;
  }

  V<Number> REDUCE(DoubleArrayMinMax)(V<JSArray> array,
                                      DoubleArrayMinMaxOp::Kind kind) {
    DCHECK(kind == DoubleArrayMinMaxOp::Kind::kMin ||
           kind == DoubleArrayMinMaxOp::Kind::kMax);
    const bool is_max = kind == DoubleArrayMinMaxOp::Kind::kMax;

    // Iterate the elements and find the result.
    V<WordPtr> array_length =
        __ ChangeInt32ToIntPtr(__ UntagSmi(__ template LoadField<Smi>(
            array, AccessBuilder::ForJSArrayLength(
                       ElementsKind::PACKED_DOUBLE_ELEMENTS))));
    V<Object> elements = __ template LoadField<Object>(
        array, AccessBuilder::ForJSObjectElements());

    ScopedVar<Float64> result(this, is_max ? -V8_INFINITY : V8_INFINITY);
    ScopedVar<WordPtr> index(this, 0);

    WHILE(__ UintPtrLessThan(index, array_length)) {
      V<Float64> element = __ template LoadNonArrayBufferElement<Float64>(
          elements, AccessBuilder::ForFixedDoubleArrayElement(), index);

      result = is_max ? __ Float64Max(result, element)
                      : __ Float64Min(result, element);
      index = __ WordPtrAdd(index, 1);
    }

    return __ ConvertFloat64ToNumber(result,
                                     CheckForMinusZeroMode::kCheckForMinusZero);
  }

  V<Object> REDUCE(LoadFieldByIndex)(V<Object> object, V<Word32> field_index) {
    // Index encoding (see `src/objects/field-index-inl.h`):
    // For efficiency, the LoadByFieldIndex instruction takes an index that is
    // optimized for quick access. If the property is inline, the index is
    // positive. If it's out-of-line, the encoded index is -raw_index - 1 to
    // disambiguate the zero out-of-line index from the zero inobject case.
    // The index itself is shifted up by one bit, the lower-most bit
    // signifying if the field is a mutable double box (1) or not (0).
    V<WordPtr> index = __ ChangeInt32ToIntPtr(field_index);

    Label<> double_field(this);
    Label<Object> done(this);

    // Check if field is a mutable double field.
    GOTO_IF(
        UNLIKELY(__ Word32Equal(
            __ Word32BitwiseAnd(__ TruncateWordPtrToWord32(index), 0x1), 0x1)),
        double_field);

    {
      // The field is a proper Tagged field on {object}. The {index} is
      // shifted to the left by one in the code below.

      // Check if field is in-object or out-of-object.
      IF (__ IntPtrLessThan(index, 0)) {
        // The field is located in the properties backing store of {object}.
        // The {index} is equal to the negated out of property index plus 1.
        V<Object> properties = __ template LoadField<Object>(
            object, AccessBuilder::ForJSObjectPropertiesOrHashKnownPointer());

        V<WordPtr> out_of_object_index = __ WordPtrSub(0, index);
        V<Object> result =
            __ Load(properties, out_of_object_index,
                    LoadOp::Kind::Aligned(BaseTaggedness::kTaggedBase),
                    MemoryRepresentation::AnyTagged(),
                    OFFSET_OF_DATA_START(FixedArray) - kTaggedSize,
                    kTaggedSizeLog2 - 1);
        GOTO(done, result);
      } ELSE {
        // This field is located in the {object} itself.
        V<Object> result = __ Load(
            object, index, LoadOp::Kind::Aligned(BaseTaggedness::kTaggedBase),
            MemoryRepresentation::AnyTagged(), JSObject::kHeaderSize,
            kTaggedSizeLog2 - 1);
        GOTO(done, result);
      }
    }

    if (BIND(double_field)) {
      // If field is a Double field, either unboxed in the object on 64 bit
      // architectures, or a mutable HeapNumber.
      V<WordPtr> double_index = __ WordPtrShiftRightArithmetic(index, 1);
      Label<Object> loaded_field(this);

      // Check if field is in-object or out-of-object.
      IF (__ IntPtrLessThan(double_index, 0)) {
        V<Object> properties = __ template LoadField<Object>(
            object, AccessBuilder::ForJSObjectPropertiesOrHashKnownPointer());

        V<WordPtr> out_of_object_index = __ WordPtrSub(0, double_index);
        V<Object> result = __ Load(
            properties, out_of_object_index,
            LoadOp::Kind::Aligned(BaseTaggedness::kTaggedBase),
            MemoryRepresentation::AnyTagged(),
            OFFSET_OF_DATA_START(FixedArray) - kTaggedSize, kTaggedSizeLog2);
        GOTO(loaded_field, result);
      } ELSE {
        // The field is located in the {object} itself.
        V<Object> result =
            __ Load(object, double_index,
                    LoadOp::Kind::Aligned(BaseTaggedness::kTaggedBase),
                    MemoryRepresentation::AnyTagged(), JSObject::kHeaderSize,
                    kTaggedSizeLog2);
        GOTO(loaded_field, result);
      }

      if (BIND(loaded_field, field)) {
        // We may have transitioned in-place away from double, so check that
        // this is a HeapNumber -- otherwise the load is fine and we don't need
        // to copy anything anyway.
        GOTO_IF(__ ObjectIsSmi(field), done, field);
        V<Map> map = __ LoadMapField(field);
        GOTO_IF_NOT(
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map())),
            done, field);

        V<Float64> value = __ LoadHeapNumberValue(V<HeapNumber>::Cast(field));
        GOTO(done, AllocateHeapNumber(value));
      }
    }

    BIND(done, result);
    return result;
  }

  V<Object> REDUCE(LoadDictionaryField)(
      V<JSReceiver> object, V<Object> receiver, V<Context> context,
      V<LazyFrameState> frame_state, size_t raw_index, compiler::NameRef name,
      const FeedbackSource& feedback, bool is_super,
      LazyDeoptOnThrow lazy_deopt_on_throw) {
    InternalIndex index(raw_index);
    Label<Object> done(this);

    V<HeapObject> properties = __ template LoadField<HeapObject>(
        object, AccessBuilder::ForJSObjectPropertiesOrHash());

    int entry_index = NameDictionary::kElementsStartIndex +
                      index.as_int() * NameDictionary::kEntrySize;
    int max_index = entry_index + NameDictionary::kEntrySize - 1;

    V<Word32> length = __ template LoadField<Word32>(
        properties, AccessBuilder::ForFixedArrayLength());

    IF (LIKELY(__ Uint32LessThan(max_index, length))) {
      int key_offset = NameDictionary::OffsetOfElementAt(
          entry_index + NameDictionary::kEntryKeyIndex);
      V<Object> key = __ LoadTaggedField(properties, key_offset);

      IF (LIKELY(__ TaggedEqual(key, __ HeapConstant(name.object())))) {
        int details_offset = NameDictionary::OffsetOfElementAt(
            entry_index + NameDictionary::kEntryDetailsIndex);
        V<Smi> details =
            __ template LoadTaggedField<Smi>(properties, details_offset);

        V<Word32> details_int = __ UntagSmi(details);
        V<Word32> kind =
            __ Word32BitwiseAnd(details_int, PropertyDetails::KindField::kMask);
        IF (LIKELY(__ Word32Equal(kind, PropertyDetails::KindField::encode(
                                            PropertyKind::kData)))) {
          int value_offset = NameDictionary::OffsetOfElementAt(
              entry_index + NameDictionary::kEntryValueIndex);
          V<Object> value = __ LoadTaggedField(properties, value_offset);
          GOTO(done, value);
        }
      }
    }

    V<JSAny> fallback_result;
    if (is_super) {
      fallback_result = __ template CallBuiltin<builtin::LoadSuperIC>(
          frame_state, context,
          {.receiver = receiver,
           .lookup_start_object = object,
           .name = __ HeapConstant(name.object()),
           .slot = __ TaggedIndexConstant(feedback.index()),
           .vector = __ HeapConstant(feedback.vector)},
          lazy_deopt_on_throw);
    } else {
      fallback_result = __ template CallBuiltin<builtin::LoadIC>(
          frame_state, context,
          {.object = object,
           .name = __ HeapConstant(name.object()),
           .slot = __ TaggedIndexConstant(feedback.index()),
           .vector = __ HeapConstant(feedback.vector)},
          lazy_deopt_on_throw);
    }
    GOTO(done, fallback_result);

    BIND(done, result);
    return result;
  }

  V<Word> REDUCE(WordBinopDeoptOnOverflow)(
      V<Word> left, V<Word> right, V<EagerFrameState> frame_state,
      WordBinopDeoptOnOverflowOp::Kind kind, WordRepresentation rep,
      FeedbackSource feedback, CheckForMinusZeroMode mode) {
    switch (kind) {
      case WordBinopDeoptOnOverflowOp::Kind::kSignedAdd: {
        DCHECK_EQ(mode, CheckForMinusZeroMode::kDontCheckForMinusZero);
        V<Tuple<Word, Word32>> result =
            __ IntAddCheckOverflow(left, right, rep);

        V<Word32> overflow = __ template Projection<1>(result);
        __ DeoptimizeIf(overflow, frame_state, DeoptimizeReason::kOverflow,
                        feedback);
        return __ template Projection<0>(result, rep);
      }
      case WordBinopDeoptOnOverflowOp::Kind::kSignedSub: {
        DCHECK_EQ(mode, CheckForMinusZeroMode::kDontCheckForMinusZero);
        V<Tuple<Word, Word32>> result =
            __ IntSubCheckOverflow(left, right, rep);

        V<Word32> overflow = __ template Projection<1>(result);
        __ DeoptimizeIf(overflow, frame_state, DeoptimizeReason::kOverflow,
                        feedback);
        return __ template Projection<0>(result, rep);
      }
      case WordBinopDeoptOnOverflowOp::Kind::kSignedMul:
        if (rep == WordRepresentation::Word32()) {
          V<Word32> left_w32 = V<Word32>::Cast(left);
          V<Word32> right_w32 = V<Word32>::Cast(right);
          V<Tuple<Word32, Word32>> result =
              __ Int32MulCheckOverflow(left_w32, right_w32);
          V<Word32> overflow = __ template Projection<1>(result);
          __ DeoptimizeIf(overflow, frame_state, DeoptimizeReason::kOverflow,
                          feedback);
          V<Word32> value = __ template Projection<0>(result);

          if (mode == CheckForMinusZeroMode::kCheckForMinusZero) {
            IF (__ Word32Equal(value, 0)) {
              __ DeoptimizeIf(
                  __ Int32LessThan(__ Word32BitwiseOr(left_w32, right_w32), 0),
                  frame_state, DeoptimizeReason::kMinusZero, feedback);
            }
          }

          return value;
        } else {
          DCHECK_EQ(rep, WordRepresentation::Word64());
          DCHECK_EQ(mode, CheckForMinusZeroMode::kDontCheckForMinusZero);
          V<Tuple<Word64, Word32>> result = __ Int64MulCheckOverflow(
              V<Word64>::Cast(left), V<Word64>::Cast(right));

          V<Word32> overflow = __ template Projection<1>(result);
          __ DeoptimizeIf(overflow, frame_state, DeoptimizeReason::kOverflow,
                          feedback);
          return __ template Projection<0>(result);
        }
      case WordBinopDeoptOnOverflowOp::Kind::kSignedDiv:
        if (rep == WordRepresentation::Word32()) {
          V<Word32> left_w32 = V<Word32>::Cast(left);
          V<Word32> right_w32 = V<Word32>::Cast(right);
          // Check if the {rhs} is a known power of two.
          int32_t divisor;
          if (__ matcher().MatchPowerOfTwoWord32Constant(right_w32, &divisor)) {
            // Since we know that {rhs} is a power of two, we can perform a fast
            // check to see if the relevant least significant bits of the {lhs}
            // are all zero, and if so we know that we can perform a division
            // safely (and fast by doing an arithmetic - aka sign preserving -
            // right shift on {lhs}).
            V<Word32> check =
                __ Word32Equal(__ Word32BitwiseAnd(left_w32, divisor - 1), 0);
            __ DeoptimizeIfNot(check, frame_state,
                               DeoptimizeReason::kLostPrecision, feedback);
            return __ Word32ShiftRightArithmeticShiftOutZeros(
                left_w32, base::bits::WhichPowerOfTwo(divisor));
          } else {
            Label<Word32> done(this);

            // Check if {rhs} is positive (and not zero).
            IF (__ Int32LessThan(0, right_w32)) {
              GOTO(done, __ Int32Div(left_w32, right_w32));
            } ELSE {
              // Check if {rhs} is zero.
              __ DeoptimizeIf(__ Word32Equal(right_w32, 0), frame_state,
                              DeoptimizeReason::kDivisionByZero, feedback);

              // Check if {lhs} is zero, as that would produce minus zero.
              __ DeoptimizeIf(__ Word32Equal(left_w32, 0), frame_state,
                              DeoptimizeReason::kMinusZero, feedback);

              // Check if {lhs} is kMinInt and {rhs} is -1, in which case we'd
              // have to return -kMinInt, which is not representable as Word32.
              IF (UNLIKELY(__ Word32Equal(left_w32, kMinInt))) {
                __ DeoptimizeIf(__ Word32Equal(right_w32, -1), frame_state,
                                DeoptimizeReason::kOverflow, feedback);
              }

              GOTO(done, __ Int32Div(left_w32, right_w32));
            }

            BIND(done, value);
            V<Word32> lossless =
                __ Word32Equal(left_w32, __ Word32Mul(value, right_w32));
            __ DeoptimizeIfNot(lossless, frame_state,
                               DeoptimizeReason::kLostPrecision, feedback);
            return value;
          }
        } else {
          DCHECK_EQ(rep, WordRepresentation::Word64());
          DCHECK(Is64());
          V<Word64> left_w64 = V<Word64>::Cast(left);
          V<Word64> right_w64 = V<Word64>::Cast(right);

          __ DeoptimizeIf(__ Word64Equal(right_w64, 0), frame_state,
                          DeoptimizeReason::kDivisionByZero, feedback);
          // Check if {lhs} is kMinInt64 and {rhs} is -1, in which case we'd
          // have to return -kMinInt64, which is not representable as Word64.
          IF (UNLIKELY(__ Word64Equal(left_w64,
                                      std::numeric_limits<int64_t>::min()))) {
            __ DeoptimizeIf(__ Word64Equal(right_w64, int64_t{-1}), frame_state,
                            DeoptimizeReason::kOverflow, feedback);
          }

          return __ Int64Div(left_w64, right_w64);
        }
      case WordBinopDeoptOnOverflowOp::Kind::kSignedMod:
        if (rep == WordRepresentation::Word32()) {
          V<Word32> left_w32 = V<Word32>::Cast(left);
          V<Word32> right_w32 = V<Word32>::Cast(right);
          // General case for signed integer modulus, with optimization for
          // (unknown) power of 2 right hand side.
          //
          //   if rhs <= 0 then
          //     rhs = -rhs
          //     deopt if rhs == 0
          //   if lhs < 0 then
          //     let lhs_abs = -lhs in
          //     let res = lhs_abs % rhs in
          //     deopt if res == 0
          //     -res
          //   else
          //     let msk = rhs - 1 in
          //     if rhs & msk == 0 then
          //       lhs & msk
          //     else
          //       lhs % rhs
          //
          Label<Word32> rhs_checked(this);
          Label<Word32> done(this);

          // Check if {rhs} is not strictly positive.
          IF (__ Int32LessThanOrEqual(right_w32, 0)) {
            // Negate {rhs}, might still produce a negative result in case of
            // -2^31, but that is handled safely below.
            V<Word32> temp = __ Word32Sub(0, right_w32);

            // Ensure that {rhs} is not zero, otherwise we'd have to return NaN.
            __ DeoptimizeIfNot(temp, frame_state,
                               DeoptimizeReason::kDivisionByZero, feedback);
            GOTO(rhs_checked, temp);
          } ELSE {
            GOTO(rhs_checked, right_w32);
          }

          BIND(rhs_checked, rhs_value);

          IF (__ Int32LessThan(left_w32, 0)) {
            // The {lhs} is a negative integer. This is very unlikely and
            // we intentionally don't use the BuildUint32Mod() here, which
            // would try to figure out whether {rhs} is a power of two,
            // since this is intended to be a slow-path.
            V<Word32> temp = __ Uint32Mod(__ Word32Sub(0, left_w32), rhs_value);

            // Check if we would have to return -0.
            __ DeoptimizeIf(__ Word32Equal(temp, 0), frame_state,
                            DeoptimizeReason::kMinusZero, feedback);
            GOTO(done, __ Word32Sub(0, temp));
          } ELSE {
            // The {lhs} is a non-negative integer.
            GOTO(done, BuildUint32Mod(left_w32, rhs_value));
          }

          BIND(done, result);
          return result;
        } else {
          DCHECK_EQ(rep, WordRepresentation::Word64());
          DCHECK(Is64());
          V<Word64> left_w64 = V<Word64>::Cast(left);
          V<Word64> right_w64 = V<Word64>::Cast(right);

          __ DeoptimizeIf(__ Word64Equal(right_w64, 0), frame_state,
                          DeoptimizeReason::kDivisionByZero, feedback);

          // While the mod-result cannot overflow, the underlying instruction is
          // `idiv` and will trap when the accompanying div-result overflows.
          IF (UNLIKELY(__ Word64Equal(left_w64,
                                      std::numeric_limits<int64_t>::min()))) {
            __ DeoptimizeIf(__ Word64Equal(right_w64, int64_t{-1}), frame_state,
                            DeoptimizeReason::kOverflow, feedback);
          }

          return __ Int64Mod(left_w64, right_w64);
        }
      case WordBinopDeoptOnOverflowOp::Kind::kUnsignedDiv: {
        DCHECK_EQ(rep, WordRepresentation::Word32());
        V<Word32> left_w32 = V<Word32>::Cast(left);
        V<Word32> right_w32 = V<Word32>::Cast(right);

        // Check if the {rhs} is a known power of two.
        int32_t divisor;
        if (__ matcher().MatchPowerOfTwoWord32Constant(right_w32, &divisor)) {
          // Since we know that {rhs} is a power of two, we can perform a fast
          // check to see if the relevant least significant bits of the {lhs}
          // are all zero, and if so we know that we can perform a division
          // safely (and fast by doing a logical - aka zero extending - right
          // shift on {lhs}).
          V<Word32> check =
              __ Word32Equal(__ Word32BitwiseAnd(left_w32, divisor - 1), 0);
          __ DeoptimizeIfNot(check, frame_state,
                             DeoptimizeReason::kLostPrecision, feedback);
          return __ Word32ShiftRightLogical(
              left_w32, base::bits::WhichPowerOfTwo(divisor));
        } else {
          // Ensure that {rhs} is not zero, otherwise we'd have to return NaN.
          __ DeoptimizeIf(__ Word32Equal(right_w32, 0), frame_state,
                          DeoptimizeReason::kDivisionByZero, feedback);

          // Perform the actual unsigned integer division.
          V<Word32> value = __ Uint32Div(left_w32, right_w32);

          // Check if the remainder is non-zero.
          V<Word32> lossless =
              __ Word32Equal(left_w32, __ Word32Mul(right_w32, value));
          __ DeoptimizeIfNot(lossless, frame_state,
                             DeoptimizeReason::kLostPrecision, feedback);
          return value;
        }
      }
      case WordBinopDeoptOnOverflowOp::Kind::kUnsignedMod: {
        DCHECK_EQ(rep, WordRepresentation::Word32());
        V<Word32> left_w32 = V<Word32>::Cast(left);
        V<Word32> right_w32 = V<Word32>::Cast(right);

        // Ensure that {rhs} is not zero, otherwise we'd have to return NaN.
        __ DeoptimizeIf(__ Word32Equal(right_w32, 0), frame_state,
                        DeoptimizeReason::kDivisionByZero, feedback);

        return BuildUint32Mod(left_w32, right_w32);
      }
    }
    UNREACHABLE();
  }

  V<Word32> REDUCE(Word32SignedModTruncating)(V<Word32> left, V<Word32> right) {
    if (int32_t right_cst;
        __ matcher().MatchIntegralWord32Constant(right, &right_cst)) {
      if (right_cst == 0 || right_cst == 1 || right_cst == -1) {
        return __ Word32Constant(0);
      }
      return __ Int32Mod(left, right);
    }

    // Skip eager deopts and guard only rhs equal to 0 or -1 where signed
    // division traps.
    Label<> slow(this);
    Label<Word32> done(this);

    GOTO_IF(UNLIKELY(__ Int32LessThan(left, 0)), slow);
    GOTO_IF(UNLIKELY(__ Int32LessThanOrEqual(right, 0)), slow);
    GOTO(done, BuildUint32Mod(left, right));

    if (BIND(slow)) {
      // Unsigned rhs + 1 <= 1 matches 0 and -1, which always give a zero
      // truncated remainder and are the divisors where signed division can
      // trap.
      GOTO_IF(__ Uint32LessThanOrEqual(__ Word32Add(right, 1), 1), done, 0);
      GOTO(done, __ Int32Mod(left, right));
    }

    BIND(done, result);
    return result;
  }

  V<BigInt> REDUCE(BigIntBinop)(V<BigInt> left, V<BigInt> right,
                                V<EagerFrameState> frame_state,
                                BigIntBinopOp::Kind kind) {
    const Builtin builtin = GetBuiltinForBigIntBinop(kind);
    switch (kind) {
      case BigIntBinopOp::Kind::kAdd:
      case BigIntBinopOp::Kind::kSub:
      case BigIntBinopOp::Kind::kBitwiseAnd:
      case BigIntBinopOp::Kind::kBitwiseXor:
      case BigIntBinopOp::Kind::kShiftLeft:
      case BigIntBinopOp::Kind::kShiftRightArithmetic: {
        V<Numeric> result = CallBuiltinForBigIntOp(builtin, {left, right});

        // Check for exception sentinel: Smi 0 is returned to signal
        // BigIntTooBig.
        __ DeoptimizeIf(__ ObjectIsSmi(result), frame_state,
                        DeoptimizeReason::kBigIntTooBig, FeedbackSource{});
        return V<BigInt>::Cast(result);
      }
      case BigIntBinopOp::Kind::kMul:
      case BigIntBinopOp::Kind::kDiv:
      case BigIntBinopOp::Kind::kMod: {
        V<Numeric> result = CallBuiltinForBigIntOp(builtin, {left, right});

        // Check for exception sentinel: Smi 1 is returned to signal
        // TerminationRequested.
        IF (UNLIKELY(__ TaggedEqual(result, __ TagSmi(1)))) {
          __ template CallRuntime<runtime::TerminateExecution>(
              __ HeapConstant(broker_->target_native_context().object()), {});
          __ Unreachable();
        }

        // Check for exception sentinel: Smi 0 is returned to signal
        // BigIntTooBig or DivisionByZero.
        __ DeoptimizeIf(__ ObjectIsSmi(result), frame_state,
                        kind == BigIntBinopOp::Kind::kMul
                            ? DeoptimizeReason::kBigIntTooBig
                            : DeoptimizeReason::kDivisionByZero,
                        FeedbackSource{});
        return V<BigInt>::Cast(result);
      }
      case BigIntBinopOp::Kind::kBitwiseOr: {
        return CallBuiltinForBigIntOp(builtin, {left, right});
      }
      default:
        UNIMPLEMENTED();
    }
    UNREACHABLE();
  }

  V<Boolean> REDUCE(BigIntComparison)(V<BigInt> left, V<BigInt> right,
                                      BigIntComparisonOp::Kind kind) {
    // The comparison builtins only read their inputs.
    constexpr OpEffects effects =
        OpEffects().CanReadMemory().CanDependOnChecks();
    switch (kind) {
      case BigIntComparisonOp::Kind::kEqual:
        return CallBuiltinForBigIntOp(Builtin::kBigIntEqual, {left, right},
                                      effects);
      case BigIntComparisonOp::Kind::kLessThan:
        return CallBuiltinForBigIntOp(Builtin::kBigIntLessThan, {left, right},
                                      effects);
      case BigIntComparisonOp::Kind::kLessThanOrEqual:
        return CallBuiltinForBigIntOp(Builtin::kBigIntLessThanOrEqual,
                                      {left, right}, effects);
    }
    UNREACHABLE();
  }

  V<BigInt> REDUCE(BigIntUnary)(V<BigInt> input, BigIntUnaryOp::Kind kind) {
    DCHECK_EQ(kind, BigIntUnaryOp::Kind::kNegate);
    return CallBuiltinForBigIntOp(Builtin::kBigIntUnaryMinus, {input});
  }

  V<Word32> REDUCE(StringAt)(V<String> string, V<WordPtr> pos,
                             StringAtOp::Kind kind) {
    if (kind == StringAtOp::Kind::kCharCode) {
      Label<Word32> done(this);

      if (const ConstantOp* cst =
              __ matcher().template TryCast<ConstantOp>(string);
          cst && cst->kind == ConstantOp::Kind::kHeapObject) {
        // For constant SeqString, we have a fast-path that doesn't run through
        // the loop. It requires fewer loads (we only load the map once, but not
        // the instance type), uses static 1/2-byte, and only uses a single
        // comparison to check that the string has indeed the correct SeqString
        // map.
        UnparkedScopeIfNeeded unpark(broker_);
        HeapObjectRef ref = MakeRef(broker_, cst->handle());
        if (ref.IsString()) {
          StringRef str = ref.AsString();
          MapRef map = str.map(broker_);
          if (map.IsSeqStringMap()) {
            V<Map> dynamic_map = __ LoadMapField(string);
            Handle<Map> expected_map = map.object();
            IF (__ TaggedEqual(dynamic_map, __ HeapConstant(expected_map))) {
              bool one_byte = map.IsOneByteStringMap();
              GOTO(done,
                   LoadFromSeqString(string, pos, __ Word32Constant(one_byte)));
            }
          }
        }
      }

      Label<> seq_string(this), external_string(this), cons_string(this),
          sliced_string(this), thin_string(this);
      // TODO(dmercadier): the runtime label should be deferred, and because
      // Labels/Blocks don't have deferred annotation, we achieve this by
      // marking all branches to this Label as UNLIKELY, but 1) it's easy to
      // forget one, and 2) it makes the code less clear: `if(x) {} else
      // if(likely(y)) {} else {}` looks like `y` is more likely than `x`, but
      // it just means that `y` is more likely than `!y`.
      Label<> runtime(this);
      // We need a loop here to properly deal with indirect strings
      // (SlicedString, ConsString and ThinString).
      LoopLabel<> loop(this);
      ScopedVar<String> receiver(this, string);
      ScopedVar<WordPtr> position(this, pos);
      GOTO(loop);

      BIND_LOOP(loop) {
        V<Map> map = __ LoadMapField(receiver);
#if V8_STATIC_ROOTS_BOOL
        V<Word32> map_bits =
            __ TruncateWordPtrToWord32(__ BitcastTaggedToWordPtr(map));

        using StringTypeRange =
            InstanceTypeChecker::kUniqueMapRangeOfStringType;
        // Check the string map ranges in dense increasing order, to avoid
        // needing to subtract away the lower bound.
        static_assert(StringTypeRange::kSeqString.first == 0);
        GOTO_IF(__ Uint32LessThanOrEqual(map_bits,
                                         StringTypeRange::kSeqString.second),
                seq_string);

        static_assert(StringTypeRange::kSeqString.second + Map::kSize ==
                      StringTypeRange::kExternalString.first);
        GOTO_IF(__ Uint32LessThanOrEqual(
                    map_bits, StringTypeRange::kExternalString.second),
                external_string);

        static_assert(StringTypeRange::kExternalString.second + Map::kSize ==
                      StringTypeRange::kConsString.first);
        GOTO_IF(__ Uint32LessThanOrEqual(map_bits,
                                         StringTypeRange::kConsString.second),
                cons_string);

        static_assert(StringTypeRange::kConsString.second + Map::kSize ==
                      StringTypeRange::kSlicedString.first);
        GOTO_IF(__ Uint32LessThanOrEqual(map_bits,
                                         StringTypeRange::kSlicedString.second),
                sliced_string);

        static_assert(StringTypeRange::kSlicedString.second + Map::kSize ==
                      StringTypeRange::kThinString.first);
        GOTO_IF(__ Uint32LessThanOrEqual(map_bits,
                                         StringTypeRange::kThinString.second),
                thin_string);
#else
        V<Word32> instance_type = __ LoadInstanceTypeField(map);
        V<Word32> representation =
            __ Word32BitwiseAnd(instance_type, kStringRepresentationMask);

        GOTO_IF(__ Word32Equal(representation, kSeqStringTag), seq_string);
        GOTO_IF(__ Word32Equal(representation, kExternalStringTag),
                external_string);
        GOTO_IF(__ Word32Equal(representation, kConsStringTag), cons_string);
        GOTO_IF(__ Word32Equal(representation, kSlicedStringTag),
                sliced_string);
        GOTO_IF(__ Word32Equal(representation, kThinStringTag), thin_string);
#endif

        __ Unreachable();

        if (BIND(seq_string)) {
#if V8_STATIC_ROOTS_BOOL
          V<Word32> is_one_byte = __ Word32Equal(
              __ Word32BitwiseAnd(map_bits,
                                  InstanceTypeChecker::kStringMapEncodingMask),
              InstanceTypeChecker::kOneByteStringMapBit);
#else
          V<Word32> is_one_byte = __ Word32Equal(
              __ Word32BitwiseAnd(instance_type, kStringEncodingMask),
              kOneByteStringTag);
#endif
          GOTO(done, LoadFromSeqString(receiver, position, is_one_byte));
        }

        if (BIND(external_string)) {
#if V8_STATIC_ROOTS_BOOL
          V<Word32> is_uncached_external_string = __ IsMapInRange(
              map_bits, StringTypeRange::kUncachedExternalString);
#else
          V<Word32> is_uncached_external_string = __ Word32Equal(
              __ Word32BitwiseAnd(instance_type, kUncachedExternalStringMask),
              kUncachedExternalStringTag);
#endif
#if V8_STATIC_ROOTS_BOOL
          V<Word32> is_two_byte = __ Word32Equal(
              __ Word32BitwiseAnd(map_bits,
                                  InstanceTypeChecker::kStringMapEncodingMask),
              InstanceTypeChecker::kTwoByteStringMapBit);
#else
          V<Word32> is_two_byte = __ Word32Equal(
              __ Word32BitwiseAnd(instance_type, kStringEncodingMask),
              kTwoByteStringTag);
#endif
          ScopedVar<WordPtr> var_data(this);
          IF (UNLIKELY(is_uncached_external_string)) {
            // An uncached external string has no data pointer to load, so
            // ask the resource.
            auto sig =
                FixedSizeSignature<MachineType>::Returns(MachineType::Pointer())
                    .Params(MachineType::TaggedPointer());
            IF (is_two_byte) {
              var_data = __ template CallC<WordPtr>(
                  &sig, ExternalReference::external_two_byte_string_get_chars(),
                  receiver);
            } ELSE {
              var_data = __ template CallC<WordPtr>(
                  &sig, ExternalReference::external_one_byte_string_get_chars(),
                  receiver);
            }
          } ELSE {
            var_data = __ template LoadField<WordPtr>(
                receiver, AccessBuilder::ForExternalStringResourceData());
          }
          V<WordPtr> data = var_data;
          IF (is_two_byte) {
            constexpr uint8_t twobyte_size_log2 = 1;
            V<Word32> value =
                __ Load(data, position,
                        LoadOp::Kind::Aligned(BaseTaggedness::kUntaggedBase),
                        MemoryRepresentation::Uint16(), 0, twobyte_size_log2);
            GOTO(done, value);
          } ELSE {
            constexpr uint8_t onebyte_size_log2 = 0;
            V<Word32> value =
                __ Load(data, position,
                        LoadOp::Kind::Aligned(BaseTaggedness::kUntaggedBase),
                        MemoryRepresentation::Uint8(), 0, onebyte_size_log2);
            GOTO(done, value);
          }
        }

        if (BIND(cons_string)) {
          V<String> second = __ template LoadField<String>(
              receiver, AccessBuilder::ForConsStringSecond());
          GOTO_IF_NOT(LIKELY(__ TaggedEqual(
                          second, __ HeapConstant(factory_->empty_string()))),
                      runtime);
          receiver = __ template LoadField<String>(
              receiver, AccessBuilder::ForConsStringFirst());
          GOTO(loop);
        }

        if (BIND(sliced_string)) {
          V<Smi> offset = __ template LoadField<Smi>(
              receiver, AccessBuilder::ForSlicedStringOffset());
          receiver = __ template LoadField<String>(
              receiver, AccessBuilder::ForSlicedStringParent());
          // Clamp accumulated offsets using 32-bit wrapping arithmetic to
          // prevent out-of-sandbox reads under memory corruption (see
          // b/519768343).
          V<Word32> position_32 = __ TruncateWordPtrToWord32(position);
          V<Word32> new_position_32 =
              __ Word32Add(position_32, __ UntagSmi(offset));
          position = __ ChangeUint32ToUintPtr(new_position_32);
          GOTO(loop);
        }

        if (BIND(thin_string)) {
          receiver = __ template LoadField<String>(
              receiver, AccessBuilder::ForThinStringActual());
          GOTO(loop);
        }

        if (BIND(runtime)) {
          V<Word32> value =
              __ UntagSmi(__ template CallRuntime<runtime::StringCharCodeAt>(
                  __ NoContextConstant(),
                  {.string = receiver,
                   .index = __ TagSmi(__ TruncateWordPtrToWord32(position))}));
          GOTO(done, value);
        }
      }

      BIND(done, result);
      return result;
    } else {
      DCHECK_EQ(kind, StringAtOp::Kind::kCodePoint);
      return LoadSurrogatePairAt(string, {}, pos, UnicodeEncoding::UTF32);
    }

    UNREACHABLE();
  }

  V<Word32> REDUCE(StringLength)(V<String> string) {
    // TODO(dmercadier): Somewhere (maybe not here but instead in a new
    // SimplifiedOptimizationReducer?), constant fold StringLength(Constant).
    return __ template LoadField<Word32>(string,
                                         AccessBuilder::ForStringLength());
  }

  V<WordPtr> REDUCE(TypedArrayLength)(V<JSTypedArray> typed_array,
                                      ElementsKind elements_kind) {
    // TODO(dmercadier): Somewhere (maybe not here but instead in a new
    // SimplifiedOptimizationReducer?), constant fold
    // TypedArrayLength(Constant).
    V<WordPtr> byte_length = __ template LoadField<WordPtr>(
        typed_array, AccessBuilder::ForJSTypedArrayByteLength());
    CHECK(!IsRabGsabTypedArrayElementsKind(elements_kind));
    return __ WordPtrShiftRightLogical(byte_length,
                                       ElementsKindToShiftSize(elements_kind));
  }

  V<Smi> REDUCE(StringIndexOf)(V<String> string, V<String> search,
                               V<Smi> position) {
    return __ template CallBuiltin<builtin::StringIndexOf>(
        {.s = string, .search_string = search, .start = position});
  }

  V<String> REDUCE(StringFromCodePointAt)(V<String> string, V<WordPtr> index) {
    return __ template CallBuiltin<builtin::StringFromCodePointAt>(
        {.receiver = string, .position = index});
  }

#ifdef V8_INTL_SUPPORT
  V<String> REDUCE(StringToCaseIntl)(V<String> string,
                                     V<LazyFrameState> frame_state,
                                     V<Context> context,
                                     StringToCaseIntlOp::Kind kind,
                                     LazyDeoptOnThrow lazy_deopt_on_throw) {
    if (kind == StringToCaseIntlOp::Kind::kLower) {
      return __ template CallBuiltin<builtin::StringToLowerCaseIntl>(
          frame_state, context, {.string = string}, lazy_deopt_on_throw);
    } else {
      DCHECK_EQ(kind, StringToCaseIntlOp::Kind::kUpper);
      return __ template CallRuntime<runtime::StringToUpperCaseIntl>(
          frame_state, context, {.string = string}, lazy_deopt_on_throw);
    }
  }
#endif  // V8_INTL_SUPPORT

  V<String> CreateSubstring(V<String> string, V<Word32> start, V<Word32> end) {
    Label<String> done(this);
    Label<> right_type(this);
    Label<> single_char(this);
    Label<> slow(this);
    V<Map> map = __ LoadMapField(string);
    V<Word32> instance_type = __ LoadInstanceTypeField(map);

    // Fast path for INTERNALIZED_ONE_BYTE_STRING_TYPE /
    // SEQ_ONE_BYTE_STRING_TYPE and length < Substring::kMinLength.
    GOTO_IF(__ Word32Equal(instance_type, INTERNALIZED_ONE_BYTE_STRING_TYPE),
            right_type);
    GOTO_IF(__ Word32Equal(instance_type, SEQ_ONE_BYTE_STRING_TYPE),
            right_type);
    GOTO(slow);

    BIND(right_type);
    {
      V<Word32> length = __ Word32Sub(end, start);
      V<WordPtr> length_ptr = __ ChangeInt32ToIntPtr(length);
      GOTO_IF_NOT(__ IntPtrLessThan(length_ptr, SlicedString::kMinLength),
                  slow);
      GOTO_IF(__ WordPtrEqual(length_ptr, 1), single_char);

      // Calculate the allocation size: Header + Length * 1 (kOneByteSize),
      // aligned to kObjectAlignment.
      V<WordPtr> size = __ WordPtrAdd(
          ObjectTraits<SeqOneByteString>::kHeaderSize, length_ptr);
      // Align: (size + kObjectAlignmentMask) & ~kObjectAlignmentMask
      size = __ WordPtrBitwiseAnd(__ WordPtrAdd(size, kObjectAlignment - 1),
                                  ~(kObjectAlignment - 1));

      auto new_string = __ template Allocate<SeqOneByteString>(
          size, AllocationType::kYoung, kTaggedAligned);
      __ InitializeField(new_string, AccessBuilderTS::ForMap(),
                         __ SeqOneByteStringMapConstant());
      __ InitializeField(new_string, AccessBuilderTS::ForNameRawHashField(),
                         Name::kEmptyHashField);
      __ InitializeField(new_string, AccessBuilderTS::ForStringLength(),
                         length);

      auto access = AccessBuilderTS::ForSeqOneByteStringCharacter();

      V<WordPtr> start_ptr = __ ChangeInt32ToIntPtr(start);
      ScopedVar<WordPtr> index(this, 0);
      // TODO(marja): Loop 4 bytes at once.
      WHILE(__ UintPtrLessThan(index, length_ptr)) {
        V<Word32> char_code = __ template LoadNonArrayBufferElement<Word32>(
            string, AccessBuilder::ForSeqOneByteStringCharacter(),
            __ WordPtrAdd(index, start_ptr));
        __ InitializeElement(new_string, access, index, char_code);
        index = __ WordPtrAdd(index, 1);
      }

      // Padding must be zeroed.
      V<WordPtr> payload_size = __ WordPtrSub(size, access.header_size);
      WHILE(__ UintPtrLessThan(index, payload_size)) {
        __ InitializeElement(new_string, access, index, __ Word32Constant(0));
        index = __ WordPtrAdd(index, 1);
      }

      GOTO(done, __ FinishInitialization(std::move(new_string)));
    }
    BIND(single_char);
    {
      V<WordPtr> start_ptr = __ ChangeInt32ToIntPtr(start);
      V<Word32> char_code = __ template LoadNonArrayBufferElement<Word32>(
          string, AccessBuilder::ForSeqOneByteStringCharacter(), start_ptr);
      GOTO(done, StringFromSingleCharCode(char_code));
    }

    BIND(slow);
    GOTO(done, __ template CallBuiltin<builtin::StringSubstring>(
                   {.string = string,
                    .from = __ ChangeInt32ToIntPtr(start),
                    .to = __ ChangeInt32ToIntPtr(end)}));
    BIND(done, result);
    return result;
  }

  V<String> REDUCE(StringSubstring)(V<String> string, V<Word32> start,
                                    V<Word32> end) {
    V<WordPtr> s = __ ChangeInt32ToIntPtr(start);
    V<WordPtr> e = __ ChangeInt32ToIntPtr(end);
    // TODO(marja): This can be replaced with CreateSubstring too, but we need
    // bounds checking outside.
    return __ template CallBuiltin<builtin::StringSubstring>(
        {.string = string, .from = s, .to = e});
  }

  V<String> REDUCE(StringSlice)(V<String> string, V<Word32> start,
                                V<Word32> end) {
    V<Word32> length = __ StringLength(string);

    // Avoid negating `start` and `end`, so that INT32_MIN is handled correctly.

    ScopedVar<Word32> relative_start(this);
    IF (__ Int32LessThan(start, 0)) {
      relative_start = __ Word32Add(length, start);
      relative_start = __ Word32Select(__ Int32LessThan(relative_start, 0), 0,
                                       relative_start);
    } ELSE {
      relative_start =
          __ Word32Select(__ Int32LessThan(start, length), start, length);
    }

    ScopedVar<Word32> relative_end(this);
    IF (__ Int32LessThan(end, 0)) {
      relative_end = __ Word32Add(length, end);
      relative_end =
          __ Word32Select(__ Int32LessThan(relative_end, 0), 0, relative_end);
    } ELSE {
      relative_end =
          __ Word32Select(__ Int32LessThanOrEqual(end, length), end, length);
    }
    // substring() and slice() handle end < start differently; return empty here
    // if end <= start.
    ScopedVar<String> result(this);
    IF (__ Int32LessThanOrEqual(relative_end, relative_start)) {
      result = __ HeapConstant(factory_->empty_string());
    } ELSE {
      result = CreateSubstring(string, relative_start, relative_end);
    }
    return result;
  }

  V<String> REDUCE(StringConcat)(V<Smi> length, V<String> left,
                                 V<String> right) {
    // TODO(nicohartmann@): Port StringBuilder once it is stable.
    return __ template CallBuiltin<builtin::StringAdd_NoMapCheck>(
        __ NoContextConstant(), {.left = left, .right = right});
  }

  V<Boolean> REDUCE(StringComparison)(V<String> left, V<String> right,
                                      StringComparisonOp::Kind kind) {
    switch (kind) {
      case StringComparisonOp::Kind::kEqual: {
        Label<Boolean> done(this);

        GOTO_IF(__ TaggedEqual(left, right), done,
                __ HeapConstant(factory_->true_value()));

        GenerateStringEqualBuiltinCall(left, right, &done);

        BIND(done, result);
        return result;
      }
      case StringComparisonOp::Kind::kLessThan:
        return __ template CallBuiltin<builtin::StringLessThan>(
            {.left = left, .right = right});
      case StringComparisonOp::Kind::kLessThanOrEqual:
        return __ template CallBuiltin<builtin::StringLessThanOrEqual>(
            {.left = left, .right = right});
    }
    UNREACHABLE();
  }

  V<Boolean> REDUCE(StringOrOddballStrictEqual)(V<HeapObject> left,
                                                V<HeapObject> right) {
    Label<Boolean> done(this);

    GOTO_IF(__ TaggedEqual(left, right), done,
            __ HeapConstant(factory_->true_value()));

    // This code is only used for strict equality. If either left or right
    // is not a string, then they must be non-equal (they cannot be the
    // same oddball, since that was checked above).

    V<Map> left_map = __ LoadMapField(left);
    V<Word32> left_instance_type = __ LoadInstanceTypeField(left_map);
    GOTO_IF(__ Word32Equal(left_instance_type, ODDBALL_TYPE), done,
            __ HeapConstant(factory_->false_value()));

    V<Map> right_map = __ LoadMapField(right);
    V<Word32> right_instance_type = __ LoadInstanceTypeField(right_map);
    GOTO_IF(__ Word32Equal(right_instance_type, ODDBALL_TYPE), done,
            __ HeapConstant(factory_->false_value()));

    GenerateStringEqualBuiltinCall(V<String>::Cast(left),
                                   V<String>::Cast(right), &done);

    BIND(done, result);
    return result;
  }

  void TryGenerateShortConstantStringEqual(V<String> left, V<String> right,
                                           Label<Boolean>* done) {
    uint32_t max_inline_length =
        v8_flags.turboshaft_max_inline_string_equal_length;
    if (max_inline_length == 0) return;
    const ConstantOp* left_cst =
        __ Get(left).template TryCast<Opmask::kHeapConstant>();
    const ConstantOp* right_cst =
        __ Get(right).template TryCast<Opmask::kHeapConstant>();
    if ((left_cst != nullptr) == (right_cst != nullptr)) return;

    const ConstantOp* cst = left_cst != nullptr ? left_cst : right_cst;
    V<String> other = left_cst != nullptr ? right : left;

    UnparkedScopeIfNeeded unpark(broker_);
    HeapObjectRef ref = MakeRef(broker_, cst->handle());
    // Only InternalizedStrings are safe to read on a background thread:
    // non-internalized strings can be converted in-place to ThinStrings or
    // externalized on the main thread without holding
    // internalized_string_access.
    if (!ref.IsInternalizedString()) return;
    StringRef str = ref.AsString();
    if (!str.IsOneByteRepresentation()) return;
    uint32_t length = str.length();
    if (length == 0 || length > max_inline_length) return;

    // If {other} is not a SeqOneByteString, fall through to the StringEqual
    // builtin call in the caller.
    IF (LIKELY(__ IsSeqOneByteStringMap(__ LoadMapField(other)))) {
      uint32_t chunk_size =
          std::min<uint32_t>(kSystemPointerSize, std::bit_floor(length));
      MemoryRepresentation mem_rep;
      switch (chunk_size) {
        case 1:
          mem_rep = MemoryRepresentation::Uint8();
          break;
        case 2:
          mem_rep = MemoryRepresentation::Uint16();
          break;
        case 4:
          mem_rep = MemoryRepresentation::Uint32();
          break;
        case 8:
          mem_rep = MemoryRepresentation::Uint64();
          break;
        default:
          UNREACHABLE();
      }
      WordRepresentation word_rep(mem_rep.ToRegisterRepresentation());
      constexpr int32_t kHeaderSize = OFFSET_OF_DATA_START(SeqOneByteString);

      DisallowGarbageCollection no_gc;
      SharedStringAccessGuardIfNeeded access_guard(*str.object(),
                                                   broker_->local_isolate());
      base::Vector<const uint8_t> chars =
          str.object()->GetFlatContent(no_gc, access_guard).ToOneByteVector();

      auto load_chunk = [&](uint32_t offset) -> V<Word> {
        LoadOp::Kind load_kind = LoadOp::Kind::TaggedBase();
        // Load address may be misaligned due to overlapping trailing chunks or
        // unaligned string header offsets.
        if (mem_rep != MemoryRepresentation::Uint8() &&
            !SupportedOperations::IsUnalignedLoadSupported(mem_rep)) {
          load_kind.maybe_unaligned = true;
        }
        return __ Load(other, load_kind, mem_rep,
                       kHeaderSize + static_cast<int32_t>(offset));
      };
      auto expected_chunk = [&](uint32_t offset) -> V<Word> {
        uint64_t val = 0;
        switch (chunk_size) {
          case 1:
            val = chars[offset];
            break;
          case 2:
            val = base::ReadUnalignedValue<uint16_t>(&chars[offset]);
            break;
          case 4:
            val = base::ReadUnalignedValue<uint32_t>(&chars[offset]);
            break;
          case 8:
            val = base::ReadUnalignedValue<uint64_t>(&chars[offset]);
            break;
          default:
            UNREACHABLE();
        }
        return __ WordConstant(val, word_rep);
      };
      auto difference = [&](uint32_t offset) -> V<Word> {
        return __ WordBitwiseXor(load_chunk(offset), expected_chunk(offset),
                                 word_rep);
      };

      V<Word32> is_equal;
      if (length == chunk_size) {
        is_equal = __ Equal(load_chunk(0), expected_chunk(0), word_rep);
      } else {
        // The final load overlaps the previous one when length is not a
        // multiple of chunk_size.
        V<Word> diff = difference(0);
        for (uint32_t offset = chunk_size; offset + chunk_size < length;
             offset += chunk_size) {
          diff = __ WordBitwiseOr(diff, difference(offset), word_rep);
        }
        diff =
            __ WordBitwiseOr(diff, difference(length - chunk_size), word_rep);
        is_equal = __ Equal(diff, __ WordConstant(0, word_rep), word_rep);
      }
      IF (is_equal) {
        GOTO(*done, __ HeapConstant(factory_->true_value()));
      } ELSE {
        GOTO(*done, __ HeapConstant(factory_->false_value()));
      }
    }
  }

  void GenerateStringEqualBuiltinCall(V<String> left, V<String> right,
                                      Label<Boolean>* done) {
    V<Word32> left_length =
        __ template LoadField<Word32>(left, AccessBuilder::ForStringLength());
    V<Word32> right_length =
        __ template LoadField<Word32>(right, AccessBuilder::ForStringLength());
    IF (__ Word32Equal(left_length, right_length)) {
      TryGenerateShortConstantStringEqual(left, right, done);
      GOTO(*done, __ template CallBuiltin<builtin::StringEqual>(
                      {.left = left,
                       .right = right,
                       .length = __ ChangeInt32ToIntPtr(left_length)}));
    } ELSE {
      GOTO(*done, __ HeapConstant(factory_->false_value()));
    }
  }

#ifdef V8_INTL_SUPPORT
  // Inlines the ASCII fast path of String.prototype.localeCompare:
  //   1. Bail unless both inputs are SeqOneByteString.
  //   2. Pointer-eq receiver/arg -> 0 (after the type guards, so
  //      localeCompare.call(null, null) still throws TypeError).
  //   3. ASCII (<128) prefix loop (4 bytes at a time, then byte-by-byte);
  //      min length capped at Intl::kInlineLocaleCompareMaxMinLength.
  //   4. At first differing byte: lookup L1 collation weight; bail if
  //      either weight is 0 or weights tie; else return sign(left - right).
  //   5. Equal prefix with equal lengths -> 0; with unequal lengths -> bail.
  V<Smi> REDUCE(StringLocaleCompareIntl)(V<JSFunction> locale_compare_fn,
                                         V<Object> receiver,
                                         V<Object> compare_str,
                                         V<StringOrUndefined> locales,
                                         V<LazyFrameState> frame_state,
                                         V<Context> context,
                                         LazyDeoptOnThrow lazy_deopt_on_throw) {
    // A constant operand whose map is outside the SeqOneByteString map set can
    // never reach the fast path: no string transition enters that set, so the
    // check below is statically false and the whole inline is dead.
    auto can_be_seq_one_byte = [&](V<Object> value) {
      const ConstantOp* c =
          __ Get(value).template TryCast<Opmask::kHeapConstant>();
      if (!c) return true;
      UnparkedScopeIfNeeded scope(broker_);
      AllowHandleDereference allow_handle_dereference;
      OptionalMapRef map =
          MakeRef(broker_, c->handle()).map_direct_read(broker_);
      return !map.has_value() || map->IsSeqOneByteStringMap();
    };
    const bool always_bail =
        !can_be_seq_one_byte(receiver) || !can_be_seq_one_byte(compare_str);

    Label<Smi> done(this);
    Label<> bailout(this);
    Label<Word32, Word32> weight_compare(this);

    auto emit_bailout = [&] {
      return __ template CallBuiltin<builtin::StringFastLocaleCompare>(
          frame_state, context,
          {.locale_compare_fn = locale_compare_fn,
           .left = receiver,
           .right = compare_str,
           .locales = locales},
          lazy_deopt_on_throw);
    };

    if (always_bail) return emit_bailout();

    // Both inputs must be SeqOneByteString. This has to be re-checked at
    // runtime even for constants: a string can be thinned, externalized,
    // internalized or shared in place after this code is compiled, and the
    // first two shrink the object while String::length keeps its old value.
    auto check_seq_1byte = [&](V<Object> value) {
      GOTO_IF(__ ObjectIsSmi(value), bailout);
      GOTO_IF_NOT(__ IsSeqOneByteStringMap(__ LoadMapField(value)), bailout);
    };
    check_seq_1byte(receiver);
    check_seq_1byte(compare_str);

    // Pointer-eq receiver/arg -> 0. Done after the type guards so a
    // non-string receiver passed via .call falls through to the bailout
    // (which lets the builtin invoke the original localeCompare and surface
    // the right TypeError).
    GOTO_IF(__ TaggedEqual(receiver, compare_str), done,
            __ SmiConstant(Smi::FromInt(0)));

    V<String> left = V<String>::Cast(receiver);
    V<String> right = V<String>::Cast(compare_str);
    V<Word32> left_length =
        __ template LoadField<Word32>(left, AccessBuilder::ForStringLength());
    V<Word32> right_length =
        __ template LoadField<Word32>(right, AccessBuilder::ForStringLength());

    // The prefix loop runs to min(left_length, right_length). It still has
    // value for unequal-length strings: when a byte in the common prefix
    // differs we return via L1 weights without a stub call.
    V<Word32> min_length = __ Word32Select(
        __ Int32LessThan(right_length, left_length), right_length, left_length);

    // Cap the inlined prefix to bound the cost of fast-path-then-bail (the
    // builtin restarts from index 0).
    GOTO_IF(
        __ Int32LessThan(Intl::kInlineLocaleCompareMaxMinLength, min_length),
        bailout);

    V<WordPtr> min_length_ptr = __ ChangeInt32ToIntPtr(min_length);
    if (!__ generating_unreachable_operations()) {
      ScopedVar<WordPtr> i(this, 0);
      // Skip the 4-byte loop when either operand has a constant length < 4
      // (folded by MachineOptimizationReducer).
      auto is_short_const = [&](V<Word32> len) {
        uint32_t c;
        return __ matcher().MatchIntegralWord32Constant(len, &c) && c < 4;
      };
      if (!is_short_const(left_length) && !is_short_const(right_length)) {
        static_assert(
            OFFSET_OF_DATA_START(SeqOneByteString) % sizeof(uint32_t) == 0);
        V<WordPtr> chunk_end = __ WordPtrSub(min_length_ptr, 4);
        WHILE(__ IntPtrLessThanOrEqual(i, chunk_end)) {
          V<Word32> lw = __ Load(left, i, LoadOp::Kind::TaggedBase(),
                                 MemoryRepresentation::Uint32(),
                                 OFFSET_OF_DATA_START(SeqOneByteString));
          V<Word32> rw = __ Load(right, i, LoadOp::Kind::TaggedBase(),
                                 MemoryRepresentation::Uint32(),
                                 OFFSET_OF_DATA_START(SeqOneByteString));
          GOTO_IF_NOT(
              __ Word32Equal(
                  __ Word32BitwiseAnd(__ Word32BitwiseOr(lw, rw), 0x80808080u),
                  0),
              bailout);
          IF_NOT (__ Word32Equal(lw, rw)) {
            V<Word32> diff = __ Word32BitwiseXor(lw, rw);
#if V8_TARGET_LITTLE_ENDIAN
            V<Word32> bit =
                SupportedOperations::word32_ctz()
                    ? __ Word32CountTrailingZeros(diff)
                    : __ Word32CountLeadingZeros(__ Word32ReverseBytes(diff));
            V<Word32> shift = __ Word32BitwiseAnd(bit, ~7);
#else
            V<Word32> leading =
                __ Word32BitwiseAnd(__ Word32CountLeadingZeros(diff), ~7);
            V<Word32> shift = __ Word32Sub(24, leading);
#endif
            GOTO(weight_compare,
                 __ Word32BitwiseAnd(__ Word32ShiftRightLogical(lw, shift),
                                     0xFF),
                 __ Word32BitwiseAnd(__ Word32ShiftRightLogical(rw, shift),
                                     0xFF));
          }
          i = __ WordPtrAdd(i, 4);
        }
      }
      WHILE(__ IntPtrLessThan(i, min_length_ptr)) {
        V<Word32> lc = LoadFromSeqOneByteString(left, i);
        V<Word32> rc = LoadFromSeqOneByteString(right, i);
        // If bytes differ, lookup L1 weights.
        GOTO_IF_NOT(__ Word32Equal(lc, rc), weight_compare, lc, rc);
        // Bytes equal but >=128: contraction with the next char is possible,
        // so bail. Sound because kCollationWeightsL1[i] == 0 for i >= 128
        // (see static_assert in src/objects/intl-objects.cc).
        GOTO_IF(__ Uint32LessThan(127, lc), bailout);
        i = __ WordPtrAdd(i, 1);
      }
    }

    // Equal prefix. Equal lengths -> 0; else bail so the builtin can check
    // ignorable trailing chars (combining marks etc).
    GOTO_IF(__ Word32Equal(left_length, right_length), done,
            __ SmiConstant(Smi::FromInt(0)));
    GOTO(bailout);

    BIND(weight_compare, lc, rc);
    {
      V<WordPtr> l1_base = __ ExternalConstant(
          ExternalReference::intl_ascii_collation_weights_l1());
      V<Word32> lw =
          __ Load(l1_base, __ ChangeInt32ToIntPtr(lc),
                  LoadOp::Kind::RawAligned(), MemoryRepresentation::Uint8());
      GOTO_IF(__ Word32Equal(lw, 0), bailout);
      V<Word32> rw =
          __ Load(l1_base, __ ChangeInt32ToIntPtr(rc),
                  LoadOp::Kind::RawAligned(), MemoryRepresentation::Uint8());
      GOTO_IF(__ Word32Equal(rw, 0), bailout);
      // In case of L1 tie (e.g. 'a' vs 'A'): bail so the builtin breaks
      // the tie via L3.
      GOTO_IF(__ Word32Equal(lw, rw), bailout);
      V<Word32> sign = __ Word32Select(__ Uint32LessThan(lw, rw), -1, 1);
      GOTO(done, __ TagSmi(sign));
    }

    BIND(bailout);
    GOTO(done, emit_bailout());

    BIND(done, result);
    return result;
  }
#endif  // V8_INTL_SUPPORT

  V<Smi> REDUCE(ArgumentsLength)(ArgumentsLengthOp::Kind kind,
                                 int formal_parameter_count) {
    V<WordPtr> count =
        __ LoadOffHeap(__ FramePointer(), StandardFrameConstants::kArgCOffset,
                       MemoryRepresentation::UintPtr());
    V<WordPtr> arguments_length = __ WordPtrSub(count, kJSArgcReceiverSlots);

    if (kind == ArgumentsLengthOp::Kind::kArguments) {
      return __ TagSmi(__ TruncateWordPtrToWord32(arguments_length));
    } else {
      DCHECK_EQ(kind, ArgumentsLengthOp::Kind::kRest);
      V<WordPtr> rest_length =
          __ WordPtrSub(arguments_length, formal_parameter_count);
      Label<WordPtr> done(this);
      IF (__ IntPtrLessThan(rest_length, 0)) {
        GOTO(done, 0);
      } ELSE {
        GOTO(done, rest_length);
      }

      BIND(done, value);
      return __ TagSmi(__ TruncateWordPtrToWord32(value));
    }
  }

  V<Object> REDUCE(NewArgumentsElements)(V<Smi> arguments_count,
                                         CreateArgumentsType type,
                                         int formal_parameter_count) {
    V<WordPtr> frame = __ FramePointer();
    V<WordPtr> p_count = __ IntPtrConstant(formal_parameter_count);
    switch (type) {
      case CreateArgumentsType::kMappedArguments:
        return __ template CallBuiltin<builtin::NewSloppyArgumentsElements>(
            {.frame = frame,
             .formal_parameter_count = p_count,
             .arguments_count = arguments_count});
      case CreateArgumentsType::kUnmappedArguments:
        return __ template CallBuiltin<builtin::NewStrictArgumentsElements>(
            {.frame = frame,
             .formal_parameter_count = p_count,
             .arguments_count = arguments_count});
      case CreateArgumentsType::kRestParameter:
        return __ template CallBuiltin<builtin::NewRestArgumentsElements>(
            {.frame = frame,
             .formal_parameter_count = p_count,
             .arguments_count = arguments_count});
    }
    UNREACHABLE();
  }

  V<Any> REDUCE(LoadTypedElement)(OpIndex buffer, V<Object> base,
                                  V<WordPtr> external, V<WordPtr> index,
                                  ExternalArrayType array_type) {
    V<WordPtr> data_ptr = BuildTypedArrayDataPointer(base, external);

    // Perform the actual typed element access.
    V<Any> result = __ LoadArrayBufferElement(
        data_ptr, AccessBuilder::ForTypedArrayElement(array_type, true), index);

    // We need to keep the {buffer} alive so that the GC will not release the
    // ArrayBuffer (if there's any) as long as we are still operating on it.
    __ Retain(buffer);
    return result;
  }

  V<Object> REDUCE(LoadStackArgument)(V<WordPtr> base, V<WordPtr> index) {
    // Note that this is a load of a Tagged value
    // (MemoryRepresentation::AnyTagged()), but since it's on the stack
    // where stack slots are all kSystemPointerSize, we use kSystemPointerSize
    // for element_size_log2. On 64-bit plateforms with pointer compression,
    // this means that we're kinda loading a 32-bit value from an array of
    // 64-bit values.
#if V8_COMPRESS_POINTERS && V8_TARGET_BIG_ENDIAN
    constexpr int offset =
        CommonFrameConstants::kFixedFrameSizeAboveFp - kSystemPointerSize + 4;
#else
    constexpr int offset =
        CommonFrameConstants::kFixedFrameSizeAboveFp - kSystemPointerSize;
#endif
    return __ Load(base, index, LoadOp::Kind::RawAligned(),
                   MemoryRepresentation::AnyTagged(), offset,
                   kSystemPointerSizeLog2);
  }

  V<None> REDUCE(StoreTypedElement)(OpIndex buffer, V<Object> base,
                                    V<WordPtr> external, V<WordPtr> index,
                                    V<Any> value,
                                    ExternalArrayType array_type) {
    V<WordPtr> data_ptr = BuildTypedArrayDataPointer(base, external);

    // Perform the actual typed element access.
    __ StoreArrayBufferElement(
        data_ptr, AccessBuilder::ForTypedArrayElement(array_type, true), index,
        value);

    // We need to keep the {buffer} alive so that the GC will not release the
    // ArrayBuffer (if there's any) as long as we are still operating on it.
    __ Retain(buffer);
    return {};
  }

  V<None> REDUCE(TransitionAndStoreArrayElement)(
      V<JSArray> array, V<WordPtr> index, OpIndex value,
      TransitionAndStoreArrayElementOp::Kind kind, MaybeHandle<Map> fast_map,
      MaybeHandle<Map> double_map) {
    V<Map> map = __ LoadMapField(array);
    V<Word32> bitfield2 =
        __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField2());
    V<Word32> elements_kind = __ Word32ShiftRightLogical(
        __ Word32BitwiseAnd(bitfield2, Map::Bits2::ElementsKindBits::kMask),
        Map::Bits2::ElementsKindBits::kShift);

    switch (kind) {
      case TransitionAndStoreArrayElementOp::Kind::kElement: {
        // Possibly transition array based on input and store.
        //
        //   -- TRANSITION PHASE -----------------
        //   kind = ElementsKind(array)
        //   if value is not smi {
        //     if kind == HOLEY_SMI_ELEMENTS {
        //       if value is heap number {
        //         Transition array to HOLEY_DOUBLE_ELEMENTS
        //         kind = HOLEY_DOUBLE_ELEMENTS
        //       } else {
        //         Transition array to HOLEY_ELEMENTS
        //         kind = HOLEY_ELEMENTS
        //       }
        //     } else if kind == HOLEY_DOUBLE_ELEMENTS {
        //       if value is not heap number {
        //         Transition array to HOLEY_ELEMENTS
        //         kind = HOLEY_ELEMENTS
        //       }
        //     }
        //   }
        //
        //   -- STORE PHASE ----------------------
        //   [make sure {kind} is up-to-date]
        //   if kind == HOLEY_DOUBLE_ELEMENTS {
        //     if value is smi {
        //       float_value = convert smi to float
        //       Store array[index] = float_value
        //     } else {
        //       float_value = value
        //       Store array[index] = float_value
        //     }
        //   } else {
        //     // kind is HOLEY_SMI_ELEMENTS or HOLEY_ELEMENTS
        //     Store array[index] = value
        //   }
        //
        Label<Word32> do_store(this);
        // We can store a smi anywhere.
        GOTO_IF(__ ObjectIsSmi(value), do_store, elements_kind);

        // {value} is a HeapObject.
        IF_NOT (LIKELY(__ Int32LessThan(HOLEY_SMI_ELEMENTS, elements_kind))) {
          // Transition {array} from HOLEY_SMI_ELEMENTS to HOLEY_DOUBLE_ELEMENTS
          // or to HOLEY_ELEMENTS.
          V<Map> value_map = __ LoadMapField(value);
          IF (__ TaggedEqual(value_map,
                             __ HeapConstant(factory_->heap_number_map()))) {
            // {value} is a HeapNumber.
            TransitionElementsTo(array, HOLEY_SMI_ELEMENTS,
                                 HOLEY_DOUBLE_ELEMENTS,
                                 double_map.ToHandleChecked());
            GOTO(do_store, HOLEY_DOUBLE_ELEMENTS);
          } ELSE {
            TransitionElementsTo(array, HOLEY_SMI_ELEMENTS, HOLEY_ELEMENTS,
                                 fast_map.ToHandleChecked());
            GOTO(do_store, HOLEY_ELEMENTS);
          }
        }

        GOTO_IF_NOT(LIKELY(__ Int32LessThan(HOLEY_ELEMENTS, elements_kind)),
                    do_store, elements_kind);

        // We have double elements kind. Only a HeapNumber can be stored
        // without effecting a transition.
        V<Map> value_map = __ LoadMapField(value);
        IF_NOT (UNLIKELY(__ TaggedEqual(
                    value_map, __ HeapConstant(factory_->heap_number_map())))) {
          TransitionElementsTo(array, HOLEY_DOUBLE_ELEMENTS, HOLEY_ELEMENTS,
                               fast_map.ToHandleChecked());
          GOTO(do_store, HOLEY_ELEMENTS);
        }

        GOTO(do_store, elements_kind);

        BIND(do_store, store_kind);
        V<Object> elements = __ template LoadField<Object>(
            array, AccessBuilder::ForJSObjectElements());
        IF (__ Int32LessThan(HOLEY_ELEMENTS, store_kind)) {
          // Our ElementsKind is HOLEY_DOUBLE_ELEMENTS.
          IF (__ ObjectIsSmi(value)) {
            V<Float64> float_value =
                __ ChangeInt32ToFloat64(__ UntagSmi(value));
            __ StoreNonArrayBufferElement(
                elements, AccessBuilder::ForFixedDoubleArrayElement(), index,
                float_value);
          } ELSE {
            V<Float64> float_value =
                __ LoadHeapNumberValue(V<HeapNumber>::Cast(value));
            __ StoreNonArrayBufferElement(
                elements, AccessBuilder::ForFixedDoubleArrayElement(), index,
                __ Float64SilenceNaN(float_value));
          }
        } ELSE {
          // Our ElementsKind is HOLEY_SMI_ELEMENTS or HOLEY_ELEMENTS.
          __ StoreNonArrayBufferElement(
              elements, AccessBuilder::ForFixedArrayElement(HOLEY_ELEMENTS),
              index, value);
        }

        break;
      }
      case TransitionAndStoreArrayElementOp::Kind::kNumberElement: {
        Label<> done(this);
        // Possibly transition array based on input and store.
        //
        //   -- TRANSITION PHASE -----------------
        //   kind = ElementsKind(array)
        //   if kind == HOLEY_SMI_ELEMENTS {
        //     Transition array to HOLEY_DOUBLE_ELEMENTS
        //   } else if kind != HOLEY_DOUBLE_ELEMENTS {
        //     if kind == HOLEY_ELEMENTS {
        //       Store value as a HeapNumber in array[index].
        //     } else {
        //       This is UNREACHABLE, execute a debug break.
        //     }
        //   }
        //
        //   -- STORE PHASE ----------------------
        //   Store array[index] = value (it's a float)
        //
        // {value} is a float64.
        IF_NOT (LIKELY(__ Int32LessThan(HOLEY_SMI_ELEMENTS, elements_kind))) {
          // Transition {array} from HOLEY_SMI_ELEMENTS to
          // HOLEY_DOUBLE_ELEMENTS.
          TransitionElementsTo(array, HOLEY_SMI_ELEMENTS, HOLEY_DOUBLE_ELEMENTS,
                               double_map.ToHandleChecked());
        } ELSE {
          // We expect that our input array started at HOLEY_SMI_ELEMENTS, and
          // climbs the lattice up to HOLEY_DOUBLE_ELEMENTS. However, loop
          // peeling can break this assumption, because in the peeled iteration,
          // the array might have transitioned to HOLEY_ELEMENTS kind, so we
          // handle this as well.
          IF_NOT (LIKELY(
                      __ Word32Equal(elements_kind, HOLEY_DOUBLE_ELEMENTS))) {
            IF (__ Word32Equal(elements_kind, HOLEY_ELEMENTS)) {
              V<Object> elements = __ template LoadField<Object>(
                  array, AccessBuilder::ForJSObjectElements());
              // Our ElementsKind is HOLEY_ELEMENTS.
              __ StoreNonArrayBufferElement(
                  elements, AccessBuilder::ForFixedArrayElement(HOLEY_ELEMENTS),
                  index, AllocateHeapNumber(value));
              GOTO(done);
            }

            __ Unreachable();
          }
        }

        V<Object> elements = __ template LoadField<Object>(
            array, AccessBuilder::ForJSObjectElements());
        __ StoreNonArrayBufferElement(
            elements, AccessBuilder::ForFixedDoubleArrayElement(), index,
            __ Float64SilenceNaN(value));
        GOTO(done);

        BIND(done);
        break;
      }
      case TransitionAndStoreArrayElementOp::Kind::kOddballElement:
      case TransitionAndStoreArrayElementOp::Kind::kNonNumberElement: {
        // Possibly transition array based on input and store.
        //
        //   -- TRANSITION PHASE -----------------
        //   kind = ElementsKind(array)
        //   if kind == HOLEY_SMI_ELEMENTS {
        //     Transition array to HOLEY_ELEMENTS
        //   } else if kind == HOLEY_DOUBLE_ELEMENTS {
        //     Transition array to HOLEY_ELEMENTS
        //   }
        //
        //   -- STORE PHASE ----------------------
        //   // kind is HOLEY_ELEMENTS
        //   Store array[index] = value
        //
        IF_NOT (LIKELY(__ Int32LessThan(HOLEY_SMI_ELEMENTS, elements_kind))) {
          // Transition {array} from HOLEY_SMI_ELEMENTS to HOLEY_ELEMENTS.
          TransitionElementsTo(array, HOLEY_SMI_ELEMENTS, HOLEY_ELEMENTS,
                               fast_map.ToHandleChecked());
        } ELSE IF (UNLIKELY(__ Int32LessThan(HOLEY_ELEMENTS, elements_kind))) {
          TransitionElementsTo(array, HOLEY_DOUBLE_ELEMENTS, HOLEY_ELEMENTS,
                               fast_map.ToHandleChecked());
        }

        V<Object> elements = __ template LoadField<Object>(
            array, AccessBuilder::ForJSObjectElements());
        ElementAccess access =
            AccessBuilder::ForFixedArrayElement(HOLEY_ELEMENTS);
        if (kind == TransitionAndStoreArrayElementOp::Kind::kOddballElement) {
          access.type = compiler::Type::BooleanOrNullOrUndefined();
          access.write_barrier_kind = kNoWriteBarrier;
        }
        __ StoreNonArrayBufferElement(elements, access, index, value);
        break;
      }
      case TransitionAndStoreArrayElementOp::Kind::kSignedSmallElement: {
        // Store a signed small in an output array.
        //
        //   kind = ElementsKind(array)
        //
        //   -- STORE PHASE ----------------------
        //   if kind == HOLEY_DOUBLE_ELEMENTS {
        //     float_value = convert int32 to float
        //     Store array[index] = float_value
        //   } else {
        //     // kind is HOLEY_SMI_ELEMENTS or HOLEY_ELEMENTS
        //     smi_value = convert int32 to smi
        //     Store array[index] = smi_value
        //   }
        //
        V<Object> elements = __ template LoadField<Object>(
            array, AccessBuilder::ForJSObjectElements());
        IF (__ Int32LessThan(HOLEY_ELEMENTS, elements_kind)) {
          // Our ElementsKind is HOLEY_DOUBLE_ELEMENTS.
          V<Float64> f64 = __ ChangeInt32ToFloat64(value);
          __ StoreNonArrayBufferElement(
              elements, AccessBuilder::ForFixedDoubleArrayElement(), index,
              f64);
        } ELSE {
          // Our ElementsKind is HOLEY_SMI_ELEMENTS or HOLEY_ELEMENTS.
          // In this case, we know our value is a signed small, and we can
          // optimize the ElementAccess information.
          ElementAccess access = AccessBuilder::ForFixedArrayElement();
          access.type = compiler::Type::SignedSmall();
          access.machine_type = MachineType::TaggedSigned();
          access.write_barrier_kind = kNoWriteBarrier;
          __ StoreNonArrayBufferElement(elements, access, index,
                                        __ TagSmi(value));
        }

        break;
      }
    }

    return V<None>::Invalid();
  }

  V<Word32> REDUCE(CompareMaps)(V<HeapObject> heap_object, OptionalV<Map> map,
                                const ZoneRefSet<Map>& maps) {
    if (!map.has_value()) {
      map = __ LoadMapField(heap_object);
    }
    return CompareMapAgainstMultipleMaps(map.value(), maps);
  }

  V<None> REDUCE(CheckMaps)(V<HeapObject> heap_object,
                            V<EagerFrameState> frame_state, OptionalV<Map> map,
                            const ZoneRefSet<Map>& maps, CheckMapsFlags flags,
                            const FeedbackSource& feedback) {
    if (maps.is_empty()) {
      __ Deoptimize(frame_state, DeoptimizeReason::kWrongMap, feedback);
      return {};
    }

    V<Map> heap_object_map;
    if (map.has_value()) {
      heap_object_map = map.value();
    } else {
      heap_object_map = __ LoadMapField(heap_object);
    }

    if (flags & CheckMapsFlag::kTryMigrateInstance) {
      IF_NOT (LIKELY(CompareMapAgainstMultipleMaps(heap_object_map, maps))) {
        // Reloading the map slightly reduces register pressure, and we are on a
        // slow path here anyway.
        MigrateInstanceOrDeopt(heap_object, heap_object_map, frame_state,
                               feedback);
        heap_object_map = __ LoadMapField(heap_object);
        __ DeoptimizeIfNot(__ CompareMaps(heap_object, heap_object_map, maps),
                           frame_state, DeoptimizeReason::kWrongMap, feedback);
      }
    } else if (flags & CheckMapsFlag::kTryMigrateInstanceAndDeopt) {
      IF_NOT (LIKELY(CompareMapAgainstMultipleMaps(heap_object_map, maps))) {
        TryMigrateInstanceAndMarkMapAsMigrationTarget(
            heap_object, heap_object_map, frame_state, feedback);
        __ Deoptimize(frame_state, DeoptimizeReason::kWrongMap, feedback);
      }
    } else {
      __ DeoptimizeIfNot(__ CompareMaps(heap_object, heap_object_map, maps),
                         frame_state, DeoptimizeReason::kWrongMap, feedback);
    }
    // Inserting a AssumeMap so that subsequent optimizations know the map of
    // this object.
    __ AssumeMap(heap_object, maps);
    return {};
  }

  V<None> REDUCE(CheckHomomorphic)(
      V<Object> heap_object, V<EagerFrameState> frame_state, NameRef name,
      WeakHomomorphicFixedArrayRef homomorphic_array, int handler_value,
      bool check_heap_object, const FeedbackSource& feedback) {
    // Smis can deopt directly without loading heap_number_map because
    // UpdateHomomorphicIC only caches own-field Smi handlers and never caches
    // heap_number_map (number receivers never get own-field handlers).
    static_assert(HEAP_NUMBER_TYPE <= LAST_SPECIAL_RECEIVER_TYPE);
    if (check_heap_object) {
      __ DeoptimizeIf(__ IsSmi(heap_object), frame_state,
                      DeoptimizeReason::kWrongMap, feedback);
    } else {
      // TODO(leszeks): Assert that the object is not a Smi.
    }
    V<Map> map = __ LoadMapField(heap_object);

    int handler = handler_value;
    int descriptor_index = LoadHandler::DescriptorIndexBits::decode(handler);
    V<WordPtr> map_word = __ BitcastTaggedToWordPtr(map);
    V<WordPtr> cache_index = __ WordPtrBitwiseAnd(
        __ WordPtrShiftRightLogical(map_word, kTaggedSizeLog2),
        static_cast<uint32_t>(v8_flags.homomorphic_ic_count) - 1);
    V<HeapObject> array =
        __ HeapConstant(homomorphic_array.HeapObjectRef::object());
    V<WordPtr> weak_map = __ WordPtrBitwiseOr(map_word, kWeakHeapObjectMask);

    V<Object> array_entry =
        __ Load(array, cache_index, LoadOp::Kind::TaggedBase(),
                MemoryRepresentation::AnyTagged(),
                FixedArray::OffsetOfElementAt(0), kTaggedSizeLog2);

    IF_NOT (__ WordPtrEqual(__ BitcastTaggedToWordPtr(array_entry), weak_map)) {
      // 0. Special receivers must deopt. Access checks and named interceptors
      // imply special receiver.
      V<Word32> instance_type = __ LoadInstanceTypeField(map);
      __ DeoptimizeIf(
          __ Uint32LessThanOrEqual(instance_type, LAST_SPECIAL_RECEIVER_TYPE),
          frame_state, DeoptimizeReason::kWrongMap, feedback);

      // 1. Check descriptor count.
      V<Word32> bitfield3 =
          __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField3());
      V<Word32> nof_desc = __ Word32BitwiseAnd(
          bitfield3, Map::Bits3::NumberOfOwnDescriptorsBits::kMask);
      uint32_t encoded_descriptor_index =
          Map::Bits3::NumberOfOwnDescriptorsBits::encode(descriptor_index);
      __ DeoptimizeIf(
          __ Uint32LessThanOrEqual(nof_desc, encoded_descriptor_index),
          frame_state, DeoptimizeReason::kWrongMap, feedback);

      // 2. Load descriptor array.
      V<DescriptorArray> descriptors = __ template LoadField<DescriptorArray>(
          map, AccessBuilder::ForMapDescriptors());

      // 3. Check key.
      int key_offset = DescriptorArray::OffsetOfDescriptorAt(descriptor_index) +
                       DescriptorArray::kEntryKeyOffset;
      V<Object> key = __ LoadTaggedField(descriptors, key_offset);
      V<Object> name_node = __ HeapConstant(name.object());
      __ DeoptimizeIfNot(__ TaggedEqual(key, name_node), frame_state,
                         DeoptimizeReason::kWrongMap, feedback);

      // 4. Check details.
      int details_offset =
          DescriptorArray::OffsetOfDescriptorAt(descriptor_index) +
          DescriptorArray::kEntryDetailsOffset;
      V<Smi> details_smi =
          __ Load(descriptors, LoadOp::Kind::TaggedBase(),
                  MemoryRepresentation::TaggedSigned(), details_offset);
      V<Word32> details = __ UntagSmi(details_smi);

      // 4a. Check kind, location, and in-object.
      uint16_t storage_offset =
          LoadHandler::StorageOffsetInWordsBits::decode(handler);
      bool is_inobject = LoadHandler::IsInobjectBits::decode(handler);
      bool is_double = LoadHandler::IsDoubleBits::decode(handler);
      uint32_t expected_details_mask =
          PropertyDetails::KindField::kMask |
          PropertyDetails::LocationField::kMask |
          PropertyDetails::OffsetInWordsField::kMask |
          PropertyDetails::InObjectField::kMask;
      uint32_t expected_details =
          PropertyDetails::KindField::encode(PropertyKind::kData) |
          PropertyDetails::LocationField::encode(PropertyLocation::kField) |
          PropertyDetails::OffsetInWordsField::encode(storage_offset) |
          PropertyDetails::InObjectField::encode(is_inobject);
      if (is_double) {
        // 4b. Check Representation is exactly double, if needed.
        expected_details_mask |= PropertyDetails::RepresentationField::kMask;
        expected_details |= PropertyDetails::RepresentationField::encode(
            PropertyDetails::EncodeRepresentation(Representation::Double()));
      }

      V<Word32> masked_details =
          __ Word32BitwiseAnd(details, expected_details_mask);
      __ DeoptimizeIfNot(__ Word32Equal(masked_details, expected_details),
                         frame_state, DeoptimizeReason::kWrongMap, feedback);

      if (!is_double) {
        // 4b. Check Representation is NOT double. If we wanted a double
        // representation, we would have checked it already as part of the
        // expected details check.
        uint32_t repr_mask = PropertyDetails::RepresentationField::kMask;
        uint32_t expected_repr = PropertyDetails::RepresentationField::encode(
            PropertyDetails::EncodeRepresentation(Representation::Double()));

        V<Word32> masked_repr = __ Word32BitwiseAnd(details, repr_mask);
        __ DeoptimizeIf(__ Word32Equal(masked_repr, expected_repr), frame_state,
                        DeoptimizeReason::kWrongMap, feedback);
      }

      __ Store(array, cache_index, __ BitcastWordPtrToTagged(weak_map),
               StoreOp::Kind::TaggedBase(), MemoryRepresentation::AnyTagged(),
               WriteBarrierKind::kFullWriteBarrier,
               FixedArray::OffsetOfElementAt(0), kTaggedSizeLog2);
    }

    return {};
  }

  V<Float> REDUCE(FloatUnary)(V<Float> input, FloatUnaryOp::Kind kind,
                              FloatRepresentation rep) {
    LABEL_BLOCK(no_change) { return Next::ReduceFloatUnary(input, kind, rep); }
    switch (kind) {
      case FloatUnaryOp::Kind::kRoundUp:
      case FloatUnaryOp::Kind::kRoundDown:
      case FloatUnaryOp::Kind::kRoundTiesEven:
      case FloatUnaryOp::Kind::kRoundToZero: {
        // TODO(14108): Implement for Float32.
        if (rep == FloatRepresentation::Float32()) {
          goto no_change;
        }
        DCHECK_EQ(rep, FloatRepresentation::Float64());
        V<Float64> input_f64 = V<Float64>::Cast(input);
        if (FloatUnaryOp::IsSupported(kind, rep)) {
          // If we have a fast machine operation for this, we can just keep it.
          goto no_change;
        }
        // Otherwise we have to lower it.
        V<Float64> two_52 = __ Float64Constant(4503599627370496.0E0);
        V<Float64> minus_two_52 = __ Float64Constant(-4503599627370496.0E0);

        if (kind == FloatUnaryOp::Kind::kRoundUp) {
          // General case for ceil.
          //
          //   if 0.0 < input then
          //     if 2^52 <= input then
          //       input
          //     else
          //       let temp1 = (2^52 + input) - 2^52 in
          //       if temp1 < input then
          //         temp1 + 1
          //       else
          //         temp1
          //   else
          //     if input == 0 then
          //       input
          //     else
          //       if input <= -2^52 then
          //         input
          //       else
          //         let temp1 = -0 - input in
          //         let temp2 = (2^52 + temp1) - 2^52 in
          //         if temp1 < temp2 then -0 - (temp2 - 1) else -0 - temp2

          Label<Float64> done(this);

          IF (LIKELY(__ Float64LessThan(0.0, input_f64))) {
            GOTO_IF(UNLIKELY(__ Float64LessThanOrEqual(two_52, input_f64)),
                    done, input_f64);
            V<Float64> temp1 =
                __ Float64Sub(__ Float64Add(two_52, input_f64), two_52);
            GOTO_IF_NOT(__ Float64LessThan(temp1, input_f64), done, temp1);
            GOTO(done, __ Float64Add(temp1, 1.0));
          } ELSE IF (UNLIKELY(__ Float64Equal(input_f64, 0.0))) {
            GOTO(done, input_f64);
          } ELSE IF (UNLIKELY(
                        __ Float64LessThanOrEqual(input_f64, minus_two_52))) {
            GOTO(done, input_f64);
          } ELSE {
            V<Float64> temp1 = __ Float64Sub(-0.0, input_f64);
            V<Float64> temp2 =
                __ Float64Sub(__ Float64Add(two_52, temp1), two_52);
            GOTO_IF_NOT(__ Float64LessThan(temp1, temp2), done,
                        __ Float64Sub(-0.0, temp2));
            GOTO(done, __ Float64Sub(-0.0, __ Float64Sub(temp2, 1.0)));
          }

          BIND(done, result);
          return result;
        } else if (kind == FloatUnaryOp::Kind::kRoundDown) {
          // General case for floor.
          //
          //   if 0.0 < input then
          //     if 2^52 <= input then
          //       input
          //     else
          //       let temp1 = (2^52 + input) - 2^52 in
          //       if input < temp1 then
          //         temp1 - 1
          //       else
          //         temp1
          //   else
          //     if input == 0 then
          //       input
          //     else
          //       if input <= -2^52 then
          //         input
          //       else
          //         let temp1 = -0 - input in
          //         let temp2 = (2^52 + temp1) - 2^52 in
          //         if temp2 < temp1 then
          //           -1 - temp2
          //         else
          //           -0 - temp2

          Label<Float64> done(this);

          IF (LIKELY(__ Float64LessThan(0.0, input_f64))) {
            GOTO_IF(UNLIKELY(__ Float64LessThanOrEqual(two_52, input_f64)),
                    done, input_f64);
            V<Float64> temp1 =
                __ Float64Sub(__ Float64Add(two_52, input_f64), two_52);
            GOTO_IF_NOT(__ Float64LessThan(input_f64, temp1), done, temp1);
            GOTO(done, __ Float64Sub(temp1, 1.0));
          } ELSE IF (UNLIKELY(__ Float64Equal(input_f64, 0.0))) {
            GOTO(done, input_f64);
          } ELSE IF (UNLIKELY(
                        __ Float64LessThanOrEqual(input_f64, minus_two_52))) {
            GOTO(done, input_f64);
          } ELSE {
            V<Float64> temp1 = __ Float64Sub(-0.0, input_f64);
            V<Float64> temp2 =
                __ Float64Sub(__ Float64Add(two_52, temp1), two_52);
            GOTO_IF_NOT(__ Float64LessThan(temp2, temp1), done,
                        __ Float64Sub(-0.0, temp2));
            GOTO(done, __ Float64Sub(-1.0, temp2));
          }

          BIND(done, result);
          return result;
        } else if (kind == FloatUnaryOp::Kind::kRoundTiesEven) {
          // Generate case for round ties to even:
          //
          //   let value = floor(input) in
          //   let temp1 = input - value in
          //   if temp1 < 0.5 then
          //     value
          //   else if 0.5 < temp1 then
          //     value + 1.0
          //   else
          //     let temp2 = value % 2.0 in
          //     if temp2 == 0.0 then
          //       value
          //     else
          //       value + 1.0

          Label<Float64> done(this);

          V<Float64> value = __ Float64RoundDown(input_f64);
          V<Float64> temp1 = __ Float64Sub(input_f64, value);
          GOTO_IF(__ Float64LessThan(temp1, 0.5), done, value);
          GOTO_IF(__ Float64LessThan(0.5, temp1), done,
                  __ Float64Add(value, 1.0));

          V<Float64> temp2 = __ Float64Mod(value, 2.0);
          GOTO_IF(__ Float64Equal(temp2, 0.0), done, value);
          GOTO(done, __ Float64Add(value, 1.0));

          BIND(done, result);
          return result;
        } else if (kind == FloatUnaryOp::Kind::kRoundToZero) {
          // General case for trunc.
          //
          //   if 0.0 < input then
          //     if 2^52 <= input then
          //       input
          //     else
          //       let temp1 = (2^52 + input) - 2^52 in
          //       if input < temp1 then
          //         temp1 - 1
          //       else
          //         temp1
          //   else
          //     if input == 0 then
          //        input
          //     if input <= -2^52 then
          //       input
          //     else
          //       let temp1 = -0 - input in
          //       let temp2 = (2^52 + temp1) - 2^52 in
          //       if temp1 < temp2 then
          //          -0 - (temp2 - 1)
          //       else
          //          -0 - temp2

          Label<Float64> done(this);

          IF (__ Float64LessThan(0.0, input_f64)) {
            GOTO_IF(UNLIKELY(__ Float64LessThanOrEqual(two_52, input_f64)),
                    done, input_f64);

            V<Float64> temp1 =
                __ Float64Sub(__ Float64Add(two_52, input_f64), two_52);
            GOTO_IF(__ Float64LessThan(input_f64, temp1), done,
                    __ Float64Sub(temp1, 1.0));
            GOTO(done, temp1);
          } ELSE {
            GOTO_IF(UNLIKELY(__ Float64Equal(input_f64, 0.0)), done, input_f64);
            GOTO_IF(
                UNLIKELY(__ Float64LessThanOrEqual(input_f64, minus_two_52)),
                done, input_f64);

            V<Float64> temp1 = __ Float64Sub(-0.0, input_f64);
            V<Float64> temp2 =
                __ Float64Sub(__ Float64Add(two_52, temp1), two_52);

            IF (__ Float64LessThan(temp1, temp2)) {
              GOTO(done, __ Float64Sub(-0.0, __ Float64Sub(temp2, 1.0)));
            } ELSE {
              GOTO(done, __ Float64Sub(-0.0, temp2));
            }
          }

          BIND(done, result);
          return result;
        }
        UNREACHABLE();
      }
      default:
        DCHECK(FloatUnaryOp::IsSupported(kind, rep));
        goto no_change;
    }
    UNREACHABLE();
  }

  V<Object> REDUCE(CheckedClosure)(V<Object> input,
                                   V<EagerFrameState> frame_state,
                                   Handle<FeedbackCell> feedback_cell) {
    // Check that {input} is actually a JSFunction.
    V<Map> map = __ LoadMapField(input);
    V<Word32> instance_type = __ LoadInstanceTypeField(map);
    V<Word32> is_function_type = __ Uint32LessThanOrEqual(
        __ Word32Sub(instance_type, FIRST_JS_FUNCTION_TYPE),
        (LAST_JS_FUNCTION_TYPE - FIRST_JS_FUNCTION_TYPE));
    __ DeoptimizeIfNot(is_function_type, frame_state,
                       DeoptimizeReason::kWrongCallTarget, FeedbackSource{});

    // Check that the {input}s feedback vector cell matches the one
    // we recorded before.
    V<HeapObject> cell = __ template LoadField<HeapObject>(
        input, AccessBuilder::ForJSFunctionFeedbackCell());
    __ DeoptimizeIfNot(__ TaggedEqual(cell, __ HeapConstant(feedback_cell)),
                       frame_state, DeoptimizeReason::kWrongFeedbackCell,
                       FeedbackSource{});
    return input;
  }

  V<None> REDUCE(CheckEqualsInternalizedString)(
      V<Object> expected, V<Object> value, V<EagerFrameState> frame_state) {
    Label<> done(this);
    // Check if {expected} and {value} are the same, which is the likely case.
    GOTO_IF(LIKELY(__ TaggedEqual(expected, value)), done);

    // Now {value} could still be a non-internalized String that matches
    // {expected}.
    __ DeoptimizeIf(__ ObjectIsSmi(value), frame_state,
                    DeoptimizeReason::kWrongName, FeedbackSource{});
    V<Map> value_map = __ LoadMapField(value);
    V<Word32> value_instance_type = __ LoadInstanceTypeField(value_map);
    V<Word32> value_representation =
        __ Word32BitwiseAnd(value_instance_type, kStringRepresentationMask);
    // ThinString
    IF (__ Word32Equal(value_representation, kThinStringTag)) {
      // The {value} is a ThinString, let's check the actual value.
      V<String> value_actual = __ template LoadField<String>(
          value, AccessBuilder::ForThinStringActual());
      __ DeoptimizeIfNot(__ TaggedEqual(expected, value_actual), frame_state,
                         DeoptimizeReason::kWrongName, FeedbackSource{});
    } ELSE {
      // Check that the {value} is a non-internalized String, if it's anything
      // else it cannot match the recorded feedback {expected} anyways.
      __ DeoptimizeIfNot(
          __ Word32Equal(
              __ Word32BitwiseAnd(value_instance_type,
                                  kIsNotStringMask | kIsNotInternalizedMask),
              kStringTag | kNotInternalizedTag),
          frame_state, DeoptimizeReason::kWrongName, FeedbackSource{});

      // Try to find the {value} in the string table.
      auto sig =
          FixedSizeSignature<MachineType>::Returns(MachineType::AnyTagged())
              .Params(MachineType::Pointer(), MachineType::AnyTagged());
      OpIndex isolate_ptr =
          __ ExternalConstant(ExternalReference::isolate_address());
      // StringTable::TryStringToIndexOrLookupExisting disallows GC. It can
      // turn the string into a ThinString.
      constexpr OpEffects effects =
          OpEffects().CanReadMemory().CanWriteMemory().CanDependOnChecks();
      V<String> value_internalized = __ template CallC<String>(
          &sig, ExternalReference::try_string_to_index_or_lookup_existing(),
          {isolate_ptr, value}, effects);

      // Now see if the results match.
      __ DeoptimizeIfNot(__ TaggedEqual(expected, value_internalized),
                         frame_state, DeoptimizeReason::kWrongName,
                         FeedbackSource{});
    }

    GOTO(done);

    BIND(done);
    return V<None>::Invalid();
  }

  V<Object> REDUCE(LoadMessage)(V<WordPtr> addr) {
    return __ LoadOffHeap(addr,
                          MemoryRepresentation::UncompressedTaggedPointer());
  }

  V<None> REDUCE(StoreMessage)(V<WordPtr> offset, V<Object> object) {
    __ StoreField(offset, AccessBuilder::ForExternalIntPtr(),
                  __ BitcastTaggedToWordPtr(object));
    return V<None>::Invalid();
  }

  V<Boolean> REDUCE(SameValue)(V<Object> left, V<Object> right,
                               SameValueOp::Mode mode) {
    switch (mode) {
      case SameValueOp::Mode::kSameValue:
        return __ template CallBuiltin<builtin::SameValue>(
            {.left = left, .right = right});
      case SameValueOp::Mode::kSameValueNumbersOnly:
        return __ template CallBuiltin<builtin::SameValueNumbersOnly>(
            {.left = left, .right = right});
    }
    UNREACHABLE();
  }

  V<Word32> REDUCE(Float64SameValue)(V<Float64> left, V<Float64> right) {
    Label<Word32> done(this);

    IF (__ Float64Equal(left, right)) {
      // Even if the values are float64-equal, we still need to distinguish
      // zero and minus zero.
      V<Word32> left_hi = __ Float64ExtractHighWord32(left);
      V<Word32> right_hi = __ Float64ExtractHighWord32(right);
      GOTO(done, __ Word32Equal(left_hi, right_hi));
    } ELSE {
      // Return true iff both {lhs} and {rhs} are NaN.
      GOTO_IF(__ Float64Equal(left, left), done, 0);
      GOTO_IF(__ Float64Equal(right, right), done, 0);
      GOTO(done, 1);
    }

    BIND(done, result);
    return result;
  }

  V<None> REDUCE(RuntimeAbort)(AbortReason reason) {
    if (!v8_flags.trap_on_abort) {
      __ template CallRuntime<runtime::Abort>(
          __ NoContextConstant(),
          {.messageOrMessageId = __ SmiConstant(Smi::FromEnum(reason))});
    }
    // RuntimeAbort exits the function and should thus be a block terminator,
    // but we currently don't allow Simplified operations to be block
    // terminators. We thus manually add an Unreachable after it.
    __ Unreachable();
    return V<None>::Invalid();
  }

  V<Object> REDUCE(EnsureWritableFastElements)(V<Object> object,
                                               V<Object> elements) {
    Label<Object> done(this);
    // Load the current map of {elements}.
    V<Map> map = __ LoadMapField(elements);

    // Check if {elements} is not a copy-on-write FixedArray.
    // Nothing to do if the {elements} are not copy-on-write.
    GOTO_IF(LIKELY(__ TaggedEqual(
                map, __ HeapConstant(factory_->fixed_array_map()))),
            done, elements);

    // We need to take a copy of the {elements} and set them up for {object}.
    V<Object> copy =
        __ template CallBuiltin<builtin::CopyFastSmiOrObjectElements>(
            {.object = object});
    GOTO(done, copy);

    BIND(done, result);
    // The copy is never COW, so {result} has the FixedArray map either way.
    __ AssumeMap(V<HeapObject>::Cast(result),
                 ZoneRefSet<Map>(broker_->fixed_array_map()));
    return result;
  }

  V<Object> REDUCE(MaybeGrowFastElements)(V<Object> object, V<Object> elements,
                                          V<Word32> index,
                                          V<Word32> elements_length,
                                          V<EagerFrameState> frame_state,
                                          GrowFastElementsMode mode,
                                          const FeedbackSource& feedback) {
    Label<Object> done(this);
    // Check if we need to grow the {elements} backing store.
    GOTO_IF(LIKELY(__ Uint32LessThan(index, elements_length)), done, elements);
    // We need to grow the {elements} for {object}.
    V<Object> new_elements;
    switch (mode) {
      case GrowFastElementsMode::kDoubleElements:
        new_elements = __ template CallBuiltin<builtin::GrowFastDoubleElements>(
            {.object = object, .size = __ TagSmi(index)});
        break;
      case GrowFastElementsMode::kSmiOrObjectElements:
        new_elements =
            __ template CallBuiltin<builtin::GrowFastSmiOrObjectElements>(
                {.object = object, .size = __ TagSmi(index)});
        break;
    }

    // Ensure that we were able to grow the {elements}.
    __ DeoptimizeIf(__ ObjectIsSmi(new_elements), frame_state,
                    DeoptimizeReason::kCouldNotGrowElements, feedback);
    GOTO(done, new_elements);

    BIND(done, result);
    return result;
  }

  V<None> REDUCE(TransitionElementsKind)(V<HeapObject> object,
                                         const ElementsTransition& transition) {
    V<Map> source_map = __ HeapConstant(transition.source().object());
    V<Map> target_map = __ HeapConstant(transition.target().object());

    // Load the current map of {object}.
    V<Map> map = __ LoadMapField(object);

    // Check if {map} is the same as {source_map}.
    IF (UNLIKELY(__ TaggedEqual(map, source_map))) {
      switch (transition.mode()) {
        case ElementsTransition::kFastTransition: {
          // In-place migration of {object}, just store the {target_map}.
          FieldAccess access = AccessBuilder::ForMap();
          access.maybe_initializing_or_transitioning_store = true;
          __ StoreField(object, access, target_map);
          break;
        }
        case ElementsTransition::kSlowTransition:
          // Instance migration, call out to the runtime for {object}.
          __ template CallRuntime<runtime::TransitionElementsKind>(
              __ NoContextConstant(),
              {.object = object, .target_map = target_map});
          break;
      }
    }

    return V<None>::Invalid();
  }

  V<None> REDUCE(TransitionElementsKindOrCheckMap)(
      V<HeapObject> object, V<Map> map, V<EagerFrameState> frame_state,
      const ElementsTransitionWithMultipleSources& transition) {
    Label<> done(this);

    const MapRef target = transition.target();
    V<Map> target_map = __ HeapConstant(target.object());

    IF (LIKELY(__ TaggedEqual(map, target_map))) {
      GOTO(done);
    }

    const ZoneRefSet<Map>& transition_sources = transition.sources();
    for (const MapRef transition_source : transition_sources) {
      bool is_simple = IsSimpleMapChangeTransition(
          transition_source.elements_kind(), target.elements_kind());

      IF (__ TaggedEqual(map, __ HeapConstant(transition_source.object()))) {
        if (is_simple) {
          // In-place migration of {object}, just store the {target_map}.
          FieldAccess access = AccessBuilder::ForMap();
          access.maybe_initializing_or_transitioning_store = true;
          __ StoreField(object, access, target_map);
        } else {
          // Instance migration, call out to the runtime for {object}.
          __ template CallRuntime<runtime::TransitionElementsKind>(
              __ NoContextConstant(),
              {.object = object, .target_map = target_map});
        }
        GOTO(done);
      }
    }
    // Successful transitions jumped to `done`. If we didn't jump, we know the
    // map is not the target map.
    __ Deoptimize(frame_state, DeoptimizeReason::kWrongMap,
                  transition.feedback());

    BIND(done);

    // Inserting a AssumeMap so that subsequent optimizations know the map of
    // this object.
    ZoneRefSet<Map> maps({target}, __ graph_zone());
    __ AssumeMap(object, maps);

    return V<None>::Invalid();
  }

  OpIndex REDUCE(FindOrderedHashEntry)(V<Object> data_structure, OpIndex key,
                                       FindOrderedHashEntryOp::Kind kind) {
    switch (kind) {
      case FindOrderedHashEntryOp::Kind::kFindOrderedHashMapEntry:
        return __ template CallBuiltin<builtin::FindOrderedHashMapEntry>(
            __ NoContextConstant(), {.table = data_structure, .key = key});
      case FindOrderedHashEntryOp::Kind::kFindOrderedHashMapEntryForInt32Key: {
        // Compute the integer hash code.
        V<WordPtr> hash = __ ChangeUint32ToUintPtr(ComputeUnseededHash(key));

        V<WordPtr> number_of_buckets =
            __ ChangeInt32ToIntPtr(__ UntagSmi(__ template LoadField<Smi>(
                data_structure,
                AccessBuilder::ForOrderedHashMapOrSetNumberOfBuckets())));
        hash = __ WordPtrBitwiseAnd(hash, __ WordPtrSub(number_of_buckets, 1));
        V<WordPtr> first_entry = __ ChangeInt32ToIntPtr(__ UntagSmi(__ Load(
            data_structure,
            __ WordPtrAdd(__ WordPtrShiftLeft(hash, kTaggedSizeLog2),
                          OrderedHashMap::HashTableStartOffset()),
            LoadOp::Kind::TaggedBase(), MemoryRepresentation::TaggedSigned())));

        Label<WordPtr> done(this);
        LoopLabel<WordPtr> loop(this);
        GOTO(loop, first_entry);

        BIND_LOOP(loop, entry) {
          GOTO_IF(__ WordPtrEqual(entry, OrderedHashMap::kNotFound), done,
                  entry);
          V<WordPtr> candidate =
              __ WordPtrAdd(__ WordPtrMul(entry, OrderedHashMap::kEntrySize),
                            number_of_buckets);
          V<Object> candidate_key = __ Load(
              data_structure,
              __ WordPtrAdd(__ WordPtrShiftLeft(candidate, kTaggedSizeLog2),
                            OrderedHashMap::HashTableStartOffset()),
              LoadOp::Kind::TaggedBase(), MemoryRepresentation::AnyTagged());

          IF (LIKELY(__ ObjectIsSmi(candidate_key))) {
            GOTO_IF(
                __ Word32Equal(__ UntagSmi(V<Smi>::Cast(candidate_key)), key),
                done, candidate);
          } ELSE IF (__ TaggedEqual(
                        candidate_key,
                        __ HeapConstant(factory_->hash_table_hole_value()))) {
            // Deleted entry, continue to the next one.
          } ELSE IF (__ TaggedEqual(
                        __ LoadMapField(candidate_key),
                        __ HeapConstant(factory_->heap_number_map()))) {
            GOTO_IF(__ Float64Equal(__ LoadHeapNumberValue(
                                        V<HeapNumber>::Cast(candidate_key)),
                                    __ ChangeInt32ToFloat64(key)),
                    done, candidate);
          }

          V<WordPtr> next_entry = __ ChangeInt32ToIntPtr(__ UntagSmi(__ Load(
              data_structure,
              __ WordPtrAdd(__ WordPtrShiftLeft(candidate, kTaggedSizeLog2),
                            (OrderedHashMap::HashTableStartOffset() +
                             OrderedHashMap::kChainOffset * kTaggedSize)),
              LoadOp::Kind::TaggedBase(),
              MemoryRepresentation::TaggedSigned())));
          GOTO(loop, next_entry);
        }

        BIND(done, result);
        return result;
      }
      case FindOrderedHashEntryOp::Kind::kFindOrderedHashSetEntry:
        return __ template CallBuiltin<builtin::FindOrderedHashSetEntry>(
            __ NoContextConstant(), {.table = data_structure, .key = key});
    }
    UNREACHABLE();
  }

  V<Object> REDUCE(WeakCollectionGet)(V<JSWeakCollection> receiver,
                                      V<Object> key) {
    V<EphemeronHashTable> table = __ template LoadField<EphemeronHashTable>(
        receiver, AccessBuilder::ForJSWeakCollectionTable());
    V<Smi> index = __ template CallBuiltin<builtin::WeakMapLookupHashIndex>(
        __ NoContextConstant(), {.table = table, .key = key});
    ScopedVar<Object> result(this,
                             __ HeapConstant(factory_->undefined_value()));
    IF_NOT (__ TaggedEqual(index, __ SmiConstant(Smi::FromInt(-1)))) {
      result = __ LoadFixedArrayElement(
          table, __ ChangeInt32ToIntPtr(__ UntagSmi(index)));
    }
    return result;
  }

  // Loads a surrogate pair from {string} starting at {index} and returns the
  // result encode in {encoding}. Note that UTF32 encoding is identical to the
  // code point. If the string's {length} is already available, it can be
  // passed, otherwise it will be loaded when required.
  V<Word32> LoadSurrogatePairAt(V<String> string, OptionalV<WordPtr> length,
                                V<WordPtr> index, UnicodeEncoding encoding) {
    Label<Word32> done(this);

    V<Word32> first_code_unit = __ StringCharCodeAt(string, index);
    GOTO_IF_NOT(UNLIKELY(__ Word32Equal(
                    __ Word32BitwiseAnd(first_code_unit, 0xFC00), 0xD800)),
                done, first_code_unit);
    if (!length.has_value()) {
      length = __ ChangeUint32ToUintPtr(__ template LoadField<Word32>(
          string, AccessBuilder::ForStringLength()));
    }
    V<WordPtr> next_index = __ WordPtrAdd(index, 1);
    GOTO_IF_NOT(__ IntPtrLessThan(next_index, length.value()), done,
                first_code_unit);

    V<Word32> second_code_unit = __ StringCharCodeAt(string, next_index);
    GOTO_IF_NOT(
        __ Word32Equal(__ Word32BitwiseAnd(second_code_unit, 0xFC00), 0xDC00),
        done, first_code_unit);

    switch (encoding) {
      case UnicodeEncoding::UTF16: {
// Need to swap the order for big-endian platforms
#if V8_TARGET_BIG_ENDIAN
        V<Word32> value = __ Word32BitwiseOr(
            __ Word32ShiftLeft(first_code_unit, 16), second_code_unit);
#else
        V<Word32> value = __ Word32BitwiseOr(
            __ Word32ShiftLeft(second_code_unit, 16), first_code_unit);
#endif
        GOTO(done, value);
        break;
      }
      case UnicodeEncoding::UTF32: {
        const int32_t surrogate_offset = 0x10000 - (0xD800 << 10) - 0xDC00;
        V<Word32> value =
            __ Word32Add(__ Word32ShiftLeft(first_code_unit, 10),
                         __ Word32Add(second_code_unit, surrogate_offset));
        GOTO(done, value);
        break;
      }
    }

    BIND(done, result);
    return result;
  }

  V<String> StringFromSingleCharCode(V<Word32> code) {
    Label<String> done(this);

    // Check if the {code} is a one byte character.
    IF (LIKELY(__ Uint32LessThanOrEqual(code, String::kMaxOneByteCharCode))) {
      // Load the string for the {code} directly from the roots table.
      V<WordPtr> index = __ ChangeUint32ToUintPtr(code);
      V<String> entry = __ LoadOffHeap(
          __ LoadRootRegister(), index,
          IsolateData::root_slot_offset(RootIndex::kFirstSingleCharacterString),
          MemoryRepresentation::UncompressedTaggedPointer());

      // Use the {entry} from the {table}.
      GOTO(done, entry);
    } ELSE {
      Uninitialized<SeqTwoByteString> string =
          AllocateSeqTwoByteString(1, AllocationType::kYoung);
      __ InitializeElement(
          string, AccessBuilderTS::ForSeqTwoByteStringCharacter(), 0, code);
      GOTO(done, __ FinishInitialization(std::move(string)));
    }

    BIND(done, result);
    return result;
  }

  V<String> StringFromSingleCodePoint(V<Word32> codepoint,
                                      UnicodeEncoding encoding) {
    Label<String> done(this);
    // Check if the input is a single code unit.
    GOTO_IF(LIKELY(__ Uint32LessThan(codepoint, 0x10000)), done,
            StringFromSingleCharCode(codepoint));

    V<Word32> code;
    switch (encoding) {
      case UnicodeEncoding::UTF16:
        code = codepoint;
        break;
      case UnicodeEncoding::UTF32: {
        // Convert UTF32 to UTF16 code units and store as a 32 bit word.
        constexpr uint32_t kLeadOffset = 0xD800 - (0x10000 >> 10);

        // lead = (codepoint >> 10) + LEAD_OFFSET
        V<Word32> lead = __ Word32Add(__ Word32ShiftRightLogical(codepoint, 10),
                                      kLeadOffset);

        // trail = (codepoint & 0x3FF) + 0xDC00
        V<Word32> trail =
            __ Word32Add(__ Word32BitwiseAnd(codepoint, 0x3FF), 0xDC00);

        // codepoint = (trail << 16) | lead
#if V8_TARGET_BIG_ENDIAN
        code = __ Word32BitwiseOr(__ Word32ShiftLeft(lead, 16), trail);
#else
        code = __ Word32BitwiseOr(__ Word32ShiftLeft(trail, 16), lead);
#endif
        break;
      }
    }

    Uninitialized<SeqTwoByteString> string =
        AllocateSeqTwoByteString(2, AllocationType::kYoung);
    // Write the code as a single 32-bit value by adapting the elements
    // access to SeqTwoByteString characters.
    auto access = AccessBuilderTS::ForSeqTwoByteStringCharacter();
    access.machine_type = MachineType::Uint32();
    __ InitializeElement(string, access, 0, code);
    GOTO(done, __ FinishInitialization(std::move(string)));

    BIND(done, result);
    return result;
  }

  Uninitialized<SeqTwoByteString> AllocateSeqTwoByteString(
      uint32_t length, AllocationType type) {
    __ CodeComment("AllocateSeqTwoByteString");
    DCHECK_GT(length, 0);
    // Allocate a new string object.
    Uninitialized<SeqTwoByteString> string =
        __ template Allocate<SeqTwoByteString>(
            SeqTwoByteString::SizeFor(length), type, kTaggedAligned);
    // Set padding to 0.
    __ Initialize(string,
#if V8_COMPRESS_POINTERS
                  __ Word32Constant(0), MemoryRepresentation::Uint32(),
#else
                  __ WordPtrConstant(0), MemoryRepresentation::UintPtr(),

#endif
                  WriteBarrierKind::kNoWriteBarrier,
                  SeqTwoByteString::SizeFor(length) - kObjectAlignment);
    // Initialize remaining fields.
    __ InitializeField(string, AccessBuilderTS::ForMap(),
                       __ SeqTwoByteStringMapConstant());
    __ InitializeField(string, AccessBuilderTS::ForStringLength(), length);
    __ InitializeField(string, AccessBuilderTS::ForNameRawHashField(),
                       Name::kEmptyHashField);
    // Do not finish allocation here, because the caller has to initialize
    // characters.
    return string;
  }

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  V<Object> REDUCE(GetContinuationPreservedEmbedderData)() {
    return __ template LoadIsolateField<
        IsolateFieldId::kContinuationPreservedEmbedderData>();
  }

  V<None> REDUCE(SetContinuationPreservedEmbedderData)(V<Object> data) {
    __ StoreOffHeap(
        __ IsolateField(IsolateFieldId::kContinuationPreservedEmbedderData),
        data, MemoryRepresentation::AnyUncompressedTagged());
    return {};
  }
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

  V<None> REDUCE(PrepareForLoop)(V<EagerFrameState> frame_state,
                                 FeedbackSource feedback) {
    // This has no effect other than holding onto a FrameState for optimizations
    // earlier in the pipeline.
    return V<None>::Invalid();
  }

 private:
  V<Word32> BuildUint32Mod(V<Word32> left, V<Word32> right) {
    Label<Word32> done(this);

    // Compute the mask for the {rhs}.
    V<Word32> msk = __ Word32Sub(right, 1);

    // Check if the {rhs} is a power of two.
    IF (__ Word32Equal(__ Word32BitwiseAnd(right, msk), 0)) {
      // The {rhs} is a power of two, just do a fast bit masking.
      GOTO(done, __ Word32BitwiseAnd(left, msk));
    } ELSE {
      // The {rhs} is not a power of two, do a generic Uint32Mod.
      GOTO(done, __ Uint32Mod(left, right));
    }

    BIND(done, result);
    return result;
  }

  // Pass {bitfield} = {digit} = OpIndex::Invalid() to construct the canonical
  // 0n BigInt.
  V<BigInt> AllocateBigInt(V<Word32> bitfield, V<Word64> digit) {
    if (Asm().generating_unreachable_operations()) return V<BigInt>::Invalid();

    DCHECK(Is64());
    DCHECK_EQ(bitfield.valid(), digit.valid());
    static constexpr auto zero_bitfield =
        BigInt::SignBits::update(BigInt::LengthBits::encode(0), false);

    V<Map> map = __ HeapConstant(factory_->bigint_map());
    auto bigint = __ template Allocate<FreshlyAllocatedBigInt>(
        BigInt::SizeFor(digit.valid() ? 1 : 0), AllocationType::kYoung,
        kTaggedAligned);
    __ InitializeField(bigint, AccessBuilder::ForMap(), map);
    __ InitializeField(
        bigint, AccessBuilder::ForBigIntBitfield(),
        bitfield.valid() ? bitfield : __ Word32Constant(zero_bitfield));

    // BigInts have no padding on 64 bit architectures with pointer compression.
#ifdef BIGINT_NEEDS_PADDING
    __ InitializeField(bigint, AccessBuilder::ForBigIntOptionalPadding(),
                       __ Word32Constant(0));
#endif
    if (digit.valid()) {
      __ InitializeField(
          bigint, AccessBuilder::ForBigIntLeastSignificantDigit64(), digit);
    }
    return V<BigInt>::Cast(__ FinishInitialization(std::move(bigint)));
  }

  void TagSmiOrOverflow(V<Word32> input, Label<>* overflow,
                        Label<Number>* done) {
    DCHECK(SmiValuesAre31Bits());

    // Check for overflow at the same time that we are smi tagging.
    // Since smi tagging shifts left by one, it's the same as adding value
    // twice.
    V<Tuple<Word32, Word32>> add = __ Int32AddCheckOverflow(input, input);
    V<Word32> check = __ template Projection<1>(add);
    GOTO_IF(UNLIKELY(check), *overflow);
    GOTO(*done, __ BitcastWord32ToSmi(__ template Projection<0>(add)));
  }

  V<HeapNumber> AllocateHeapNumber(V<Float64> value) {
    return __ AllocateHeapNumberWithValue(value, factory_);
  }

  V<Float64> ConvertHeapObjectToFloat64OrDeopt(
      V<Object> heap_object, V<EagerFrameState> frame_state,
      ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind input_kind,
      const FeedbackSource& feedback,
      OptionalV<Map> loaded_map = OptionalV<Map>::Nullopt()) {
    V<Map> map = loaded_map.value_or_invalid();
    if (!map.valid()) map = __ LoadMapField(heap_object);
    switch (input_kind) {
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kSmi:
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrString:
        UNREACHABLE();
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kAdditiveSafeInteger: {
        V<Word32> is_number =
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map()));
        __ DeoptimizeIfNot(is_number, frame_state,
                           DeoptimizeReason::kNotAHeapNumber, feedback);
        __ ChangeFloat64ToAdditiveSafeIntegerOrDeopt(
            __ LoadHeapNumberValue(V<HeapNumber>::Cast(heap_object)),
            frame_state, CheckForMinusZeroMode::kCheckForMinusZero, feedback);
        break;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber: {
        V<Word32> is_number =
            __ TaggedEqual(map, __ HeapConstant(factory_->heap_number_map()));
        __ DeoptimizeIfNot(is_number, frame_state,
                           DeoptimizeReason::kNotAHeapNumber, feedback);
        break;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrUndefined:
        IF_NOT (__ TaggedEqual(map,
                               __ HeapConstant(factory_->heap_number_map()))) {
          // TODO(nicohartmann@): Consider a separate DeoptimizeReason.
          __ DeoptimizeIfNot(
              __ TaggedEqual(map, __ HeapConstant(factory_->undefined_map())),
              frame_state, DeoptimizeReason::kNotANumberOrOddball, feedback);
        }
        break;
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrBoolean: {
#if V8_STATIC_ROOTS_BOOL
        // TODO(leszeks): Consider checking the boolean oddballs by value,
        // before loading the map.
        static_assert(StaticReadOnlyRoot::kBooleanMap + Map::kSize ==
                      StaticReadOnlyRoot::kHeapNumberMap);
        V<Word32> map_int32 =
            __ TruncateWordPtrToWord32(__ BitcastHeapObjectToWordPtr(map));
        V<Word32> is_in_range = __ Uint32LessThanOrEqual(
            __ Word32Sub(map_int32, StaticReadOnlyRoot::kBooleanMap),
            StaticReadOnlyRoot::kHeapNumberMap -
                StaticReadOnlyRoot::kBooleanMap);
        __ DeoptimizeIfNot(is_in_range, frame_state,
                           DeoptimizeReason::kNotANumberOrBoolean, feedback);
#else
        IF_NOT (__ TaggedEqual(map,
                               __ HeapConstant(factory_->heap_number_map()))) {
          __ DeoptimizeIfNot(
              __ TaggedEqual(map, __ HeapConstant(factory_->boolean_map())),
              frame_state, DeoptimizeReason::kNotANumberOrBoolean, feedback);
        }
#endif

        break;
      }
      case ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrOddball: {
#if V8_STATIC_ROOTS_BOOL
        constexpr auto kNumberOrOddballRange =
            InstanceTypeChecker::UniqueMapRangeOfInstanceTypeRange(
                HEAP_NUMBER_TYPE, ODDBALL_TYPE)
                .value();
        V<Word32> map_int32 =
            __ TruncateWordPtrToWord32(__ BitcastHeapObjectToWordPtr(map));
        V<Word32> is_in_range = __ Uint32LessThanOrEqual(
            __ Word32Sub(map_int32, kNumberOrOddballRange.first),
            kNumberOrOddballRange.second - kNumberOrOddballRange.first);
        __ DeoptimizeIfNot(is_in_range, frame_state,
                           DeoptimizeReason::kNotANumberOrOddball, feedback);
#else
        IF_NOT (__ TaggedEqual(map,
                               __ HeapConstant(factory_->heap_number_map()))) {
          // For oddballs also contain the numeric value, let us just check that
          // we have an oddball here.
          V<Word32> instance_type = __ LoadInstanceTypeField(map);
          __ DeoptimizeIfNot(__ Word32Equal(instance_type, ODDBALL_TYPE),
                             frame_state,
                             DeoptimizeReason::kNotANumberOrOddball, feedback);
        }
#endif

        break;
      }
    }
    return __ template LoadField<Float64>(
        heap_object, AccessBuilder::ForHeapNumberOrOddballValue());
  }

  V<Word32> LoadFromSeqOneByteString(V<Object> receiver, V<WordPtr> position) {
    return __ template LoadNonArrayBufferElement<Word32>(
        receiver, AccessBuilder::ForSeqOneByteStringCharacter(), position);
  }

  V<Word32> LoadFromSeqString(V<Object> receiver, V<WordPtr> position,
                              V<Word32> onebyte) {
    Label<Word32> done(this);

    IF (onebyte) {
      GOTO(done, LoadFromSeqOneByteString(receiver, position));
    } ELSE {
      GOTO(done, __ template LoadNonArrayBufferElement<Word32>(
                     receiver, AccessBuilder::ForSeqTwoByteStringCharacter(),
                     position));
    }

    BIND(done, result);
    return result;
  }

  void MigrateInstanceOrDeopt(V<HeapObject> heap_object, V<Map> heap_object_map,
                              V<EagerFrameState> frame_state,
                              const FeedbackSource& feedback) {
    // If {heap_object_map} is not deprecated, the migration attempt does not
    // make sense.
    V<Word32> bitfield3 = __ template LoadField<Word32>(
        heap_object_map, AccessBuilder::ForMapBitField3());
    V<Word32> deprecated =
        __ Word32BitwiseAnd(bitfield3, Map::Bits3::IsDeprecatedBit::kMask);
    __ DeoptimizeIfNot(deprecated, frame_state, DeoptimizeReason::kWrongMap,
                       feedback);
    V<Object> result = __ template CallRuntime<runtime::TryMigrateInstance>(
        __ NoContextConstant(), {.heap_object = heap_object});
    // TryMigrateInstance returns a Smi value to signal failure.
    __ DeoptimizeIf(__ ObjectIsSmi(result), frame_state,
                    DeoptimizeReason::kInstanceMigrationFailed, feedback);
  }

  void TryMigrateInstanceAndMarkMapAsMigrationTarget(
      V<HeapObject> heap_object, V<Map> heap_object_map,
      V<EagerFrameState> frame_state, const FeedbackSource& feedback) {
    // If {heap_object_map} is not deprecated, the migration attempt does not
    // make sense.
    V<Word32> bitfield3 = __ template LoadField<Word32>(
        heap_object_map, AccessBuilder::ForMapBitField3());
    V<Word32> deprecated =
        __ Word32BitwiseAnd(bitfield3, Map::Bits3::IsDeprecatedBit::kMask);
    __ DeoptimizeIfNot(deprecated, frame_state, DeoptimizeReason::kWrongMap,
                       feedback);
    __ template CallRuntime<
        runtime::TryMigrateInstanceAndMarkMapAsMigrationTarget>(
        __ NoContextConstant(), {.heap_object = heap_object});
  }

  // TODO(nicohartmann@): Might use the CallBuiltinDescriptors here.
  OpIndex CallBuiltinForBigIntOp(
      Builtin builtin, std::initializer_list<OpIndex> arguments,
      OpEffects effects = OpEffects().CanCallAnything()) {
    DCHECK_IMPLIES(builtin == Builtin::kBigIntUnaryMinus,
                   arguments.size() == 1);
    DCHECK_IMPLIES(builtin != Builtin::kBigIntUnaryMinus,
                   arguments.size() == 2);
    base::SmallVector<OpIndex, 4> args(arguments);
    args.push_back(__ NoContextConstant());

    Callable callable = Builtins::CallableFor(isolate_, builtin);
    auto descriptor = Linkage::GetStubCallDescriptor(
        __ graph_zone(), callable.descriptor(),
        callable.descriptor().GetStackParameterCount(),
        CallDescriptor::kNoFlags, Operator::kFoldable | Operator::kNoThrow);
    auto ts_descriptor = TSCallDescriptor::Create(
        descriptor, CanThrow{false}, LazyDeoptOnThrow{false}, __ graph_zone());
    return __ Call(__ HeapConstant(callable.code()),
                   V<LazyFrameState>::Invalid(), base::VectorOf(args),
                   ts_descriptor, effects);
  }

  Builtin GetBuiltinForBigIntBinop(BigIntBinopOp::Kind kind) {
    switch (kind) {
      case BigIntBinopOp::Kind::kAdd:
        return Builtin::kBigIntAddNoThrow;
      case BigIntBinopOp::Kind::kSub:
        return Builtin::kBigIntSubtractNoThrow;
      case BigIntBinopOp::Kind::kMul:
        return Builtin::kBigIntMultiplyNoThrow;
      case BigIntBinopOp::Kind::kDiv:
        return Builtin::kBigIntDivideNoThrow;
      case BigIntBinopOp::Kind::kMod:
        return Builtin::kBigIntModulusNoThrow;
      case BigIntBinopOp::Kind::kBitwiseAnd:
        return Builtin::kBigIntBitwiseAndNoThrow;
      case BigIntBinopOp::Kind::kBitwiseOr:
        return Builtin::kBigIntBitwiseOrNoThrow;
      case BigIntBinopOp::Kind::kBitwiseXor:
        return Builtin::kBigIntBitwiseXorNoThrow;
      case BigIntBinopOp::Kind::kShiftLeft:
        return Builtin::kBigIntShiftLeftNoThrow;
      case BigIntBinopOp::Kind::kShiftRightArithmetic:
        return Builtin::kBigIntShiftRightNoThrow;
    }
    UNREACHABLE();
  }

  V<WordPtr> BuildTypedArrayDataPointer(V<Object> base, V<WordPtr> external) {
    if (__ matcher().MatchZero(base)) return external;
    V<WordPtr> untagged_base = __ BitcastTaggedToWordPtr(base);
    if (COMPRESS_POINTERS_BOOL) {
      // Zero-extend Tagged_t to UintPtr according to current compression
      // scheme so that the addition with |external_pointer| (which already
      // contains compensated offset value) will decompress the tagged value.
      // See JSTypedArray::ExternalPointerCompensationForOnHeapArray() for
      // details.
      untagged_base =
          __ ChangeUint32ToUintPtr(__ TruncateWordPtrToWord32(untagged_base));
    }
    return __ WordPtrAdd(untagged_base, external);
  }

  V<Word32> ComputeUnseededHash(V<Word32> value) {
    // Must match v8::base::hash32 followed by the kSmiHashMask mask (i.e. the
    // body of SmiHash32 in utils.h). We use rapidhash "mum" on 64-bit
    // targets; on 32-bit targets the Turboshaft ia32 backend has no 64-bit
    // integer instruction selection, so we keep Wang's 32-bit mixer.
#if V8_TARGET_ARCH_64_BIT
    V<Word64> key = __ ChangeUint32ToUint64(value);
    V<Word64> a = __ Word64BitwiseXor(key, base::kRapidhashSecret1);
    V<Word64> b = __ Word64BitwiseXor(key, base::kRapidhashSecret2);
    V<Word64> lo = __ Word64Mul(a, b);
    V<Word64> hi = __ Uint64MulOverflownBits(a, b);
    V<Word32> hash = __ TruncateWord64ToWord32(__ Word64BitwiseXor(lo, hi));
#else
    V<Word32> hash = value;
    hash = __ Word32Add(__ Word32BitwiseXor(hash, 0xFFFFFFFF),
                        __ Word32ShiftLeft(hash, 15));
    hash = __ Word32BitwiseXor(hash, __ Word32ShiftRightLogical(hash, 12));
    hash = __ Word32Add(hash, __ Word32ShiftLeft(hash, 2));
    hash = __ Word32BitwiseXor(hash, __ Word32ShiftRightLogical(hash, 4));
    hash = __ Word32Mul(hash, 2057);
    hash = __ Word32BitwiseXor(hash, __ Word32ShiftRightLogical(hash, 16));
#endif
#ifdef V8_LOWER_LIMITS_MODE
    return __ Word32BitwiseAnd(hash, 0xF);
#else
    return __ Word32BitwiseAnd(hash, kSmiHashMask);
#endif
  }

  void TransitionElementsTo(V<JSArray> array, ElementsKind from,
                            ElementsKind to, Handle<Map> target_map) {
    DCHECK(IsMoreGeneralElementsKindTransition(from, to));
    DCHECK(to == HOLEY_ELEMENTS || to == HOLEY_DOUBLE_ELEMENTS);

    if (IsSimpleMapChangeTransition(from, to)) {
      __ StoreField(array, AccessBuilder::ForMap(),
                    __ HeapConstant(target_map));
    } else {
      // Instance migration, call out to the runtime for {array}.
      __ template CallRuntime<runtime::TransitionElementsKind>(
          __ NoContextConstant(),
          {.object = array, .target_map = __ HeapConstant(target_map)});
    }
  }

  V<Word32> CompareMapAgainstMultipleMaps(V<Map> heap_object_map,
                                          const ZoneRefSet<Map>& maps) {
    if (maps.is_empty()) {
      return __ Word32Constant(0);
    }
    V<Word32> result;
    for (size_t i = 0; i < maps.size(); ++i) {
      V<Map> map = __ HeapConstant(maps[i].object());
      if (i == 0) {
        result = __ TaggedEqual(heap_object_map, map);
      } else {
        result =
            __ Word32BitwiseOr(result, __ TaggedEqual(heap_object_map, map));
      }
    }
    return result;
  }

  bool DependOnNoUndetectableObjectsProtector() {
    if (!undetectable_objects_protector_) {
      UnparkedScopeIfNeeded unpark(broker_);
      undetectable_objects_protector_ =
          broker_->dependencies()->DependOnNoUndetectableObjectsProtector();
    }
    return *undetectable_objects_protector_;
  }

  Isolate* isolate_ = __ data()->isolate();
  Factory* factory_ = isolate_ ? isolate_->factory() : nullptr;
  JSHeapBroker* broker_ = __ data()->broker();
  std::optional<bool> undetectable_objects_protector_ = {};
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_MACHINE_LOWERING_REDUCER_INL_H_
