// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_IR_H_
#define V8_MAGLEV_MAGLEV_IR_H_

#include <bit>
#include <optional>
#include <type_traits>

#include "include/v8config.h"
#include "src/base/bit-field.h"
#include "src/base/bits.h"
#include "src/base/bounds.h"
#include "src/base/discriminated-union.h"
#include "src/base/enum-set.h"
#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/small-vector.h"
#include "src/base/threaded-list.h"
#include "src/codegen/external-reference.h"
#include "src/codegen/label.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/reglist.h"
#include "src/codegen/source-position.h"
#include "src/common/globals.h"
#include "src/common/operation.h"
#include "src/compiler/access-info.h"
#include "src/compiler/backend/instruction.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/feedback-source.h"
#include "src/compiler/heap-refs.h"
// TODO(dmercadier): move the Turboshaft utils functions to shared code (in
// particular, any_of, which is the reason we're including this Turboshaft
// header)
#include "src/base/functional/function-ref.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/turboshaft/snapshot-table.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/interpreter/bytecode-flags-and-tokens.h"
#include "src/interpreter/bytecode-register.h"
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-node-type.h"
#include "src/maglev/maglev-range.h"
#include "src/maglev/maglev-regalloc-node-info.h"
#include "src/objects/arguments.h"
#include "src/objects/heap-number.h"
#include "src/objects/js-array-buffer.h"
#include "src/objects/js-collection-iterator.h"
#include "src/objects/js-collection.h"
#include "src/objects/js-generator.h"
#include "src/objects/js-promise.h"
#include "src/objects/js-proxy.h"
#include "src/objects/property-details.h"
#include "src/objects/smi.h"
#include "src/objects/tagged-index.h"
#include "src/roots/roots.h"
#include "src/sandbox/check.h"
#include "src/sandbox/js-dispatch-table.h"
#include "src/utils/utils.h"
#include "src/zone/zone.h"

#ifdef V8_INTL_SUPPORT
#define IF_NOT_INTL(Macro, ...)
#else
#define IF_NOT_INTL(Macro, ...) Macro(__VA_ARGS__)
#endif  // V8_INTL_SUPPORT

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
#define IF_UD(Macro, ...) Macro(__VA_ARGS__)
#define IF_NOT_UD(Macro, ...)
#else
#define IF_UD(Macro, ...)
#define IF_NOT_UD(Macro, ...) Macro(__VA_ARGS__)
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

namespace v8 {
namespace internal {

class AsyncResumeTask;

enum Condition : int;

namespace maglev {

class BasicBlock;
class ProcessingState;
class MaglevAssembler;
class MaglevCodeGenState;
class MaglevCompilationUnit;
class MaglevVregAllocationState;
class CompactInterpreterFrameState;
class MergePointInterpreterFrameState;
class ExceptionHandlerInfo;

// Nodes are either
// 1. side-effecting or value-holding SSA nodes in the body of basic blocks, or
// 2. Control nodes that store the control flow at the end of basic blocks, and
// form a separate node hierarchy to non-control nodes.
//
// The macro lists below must match the node class hierarchy.

#define GENERIC_OPERATIONS_NODE_LIST(V) \
  V(GenericAdd)                         \
  V(GenericSubtract)                    \
  V(GenericMultiply)                    \
  V(GenericDivide)                      \
  V(GenericModulus)                     \
  V(GenericExponentiate)                \
  V(GenericBitwiseAnd)                  \
  V(GenericBitwiseOr)                   \
  V(GenericBitwiseXor)                  \
  V(GenericShiftLeft)                   \
  V(GenericShiftRight)                  \
  V(GenericShiftRightLogical)           \
  V(GenericBitwiseNot)                  \
  V(GenericNegate)                      \
  V(GenericIncrement)                   \
  V(GenericDecrement)                   \
  V(GenericEqual)                       \
  V(GenericStrictEqual)                 \
  V(GenericLessThan)                    \
  V(GenericLessThanOrEqual)             \
  V(GenericGreaterThan)                 \
  V(GenericGreaterThanOrEqual)

// TODO(jgruber): These are currently implemented using *NoThrow builtin
// variants, both in Maglev and downstream in Turboshaft. Consider using
// throwing builtins instead once we've switched over to the Turbolev pipeline.
#define BIGINT_OPERATIONS_NODE_LIST(V) \
  V(BigIntBinaryOperation)             \
  V(BigIntCompare)                     \
  V(BigIntNegate)

#define INT32_BITWISE_BINARY_OPERATIONS_NODE_LIST(V) \
  V(Int32BitwiseAnd)                                 \
  V(Int32BitwiseOr)                                  \
  V(Int32BitwiseXor)                                 \
  V(Int32ShiftLeft)                                  \
  V(Int32ShiftRight)                                 \
  V(Int32ShiftRightLogical)

#define INT32_OPERATIONS_NODE_LIST(V)          \
  INT32_BITWISE_BINARY_OPERATIONS_NODE_LIST(V) \
  V(Int32AbsWithOverflow)                      \
  V(Int32Add)                                  \
  V(Int32Subtract)                             \
  V(Int32Multiply)                             \
  V(Int32MultiplyOverflownBits)                \
  V(Int32Divide)                               \
  V(Int32Modulus)                              \
  V(Int32Max)                                  \
  V(Int32Min)                                  \
  V(Int32Increment)                            \
  V(Int32Decrement)                            \
  V(Int32AddWithOverflow)                      \
  V(Int32SubtractWithOverflow)                 \
  V(Int32MultiplyWithOverflow)                 \
  V(Int32DivideWithOverflow)                   \
  V(Int32ModulusWithOverflow)                  \
  V(Int32BitwiseNot)                           \
  V(Int32NegateWithOverflow)                   \
  V(Int32IncrementWithOverflow)                \
  V(Int32DecrementWithOverflow)                \
  V(Int32Compare)                              \
  V(Int32ToBoolean)

#define FLOAT64_OPERATIONS_NODE_LIST(V) \
  V(Float64Abs)                         \
  V(Float64Add)                         \
  V(Float64SpeculateSafeAdd)            \
  V(Float64Subtract)                    \
  V(Float64Multiply)                    \
  V(Float64Divide)                      \
  V(Float64Exponentiate)                \
  V(Float64Modulus)                     \
  V(Float64Negate)                      \
  V(Float64Max)                         \
  V(Float64Min)                         \
  V(Float64RoundToFloat32)              \
  V(Float64Round)                       \
  V(Float64Compare)                     \
  V(Float64SameValue)                   \
  V(Float64IsNan)                       \
  V(Float64ToBoolean)                   \
  V(Float64Ieee754Unary)                \
  V(Float64Ieee754Binary)               \
  V(Float64Sqrt)

#define SMI_OPERATIONS_NODE_LIST(V) \
  V(CheckedSmiIncrement)            \
  V(CheckedSmiDecrement)

// LINT.IfChange
#define CONSTANT_VALUE_NODE_LIST(V) \
  V(HeapConstant)                   \
  V(Float64Constant)                \
  V(HoleyFloat64Constant)           \
  V(Int32Constant)                  \
  V(Uint32Constant)                 \
  V(IntPtrConstant)                 \
  V(RootConstant)                   \
  V(SmiConstant)                    \
  V(TaggedIndexConstant)            \
  V(TrustedConstant)
// clang-format off
// LINT.ThenChange(/src/maglev/maglev-graph-processor.h:maglev_constant_nodes, /src/maglev/maglev-graph-processor.h:maglev_backward_constant_nodes, /src/maglev/maglev-regalloc.cc:maglev_constant_nodes)
// clang-format on

#define INLINE_BUILTIN_NODE_LIST(V) \
  V(BuiltinStringFromCharCode)      \
  V(BuiltinStringPrototypeCharCodeOrCodePointAt)

#define TURBOLEV_VALUE_NODE_LIST(V) \
  V(CreateFastArrayElements)        \
  V(NewConsString)                  \
  V(MapPrototypeGet)                \
  V(MapPrototypeGetInt32Key)        \
  V(MapPrototypeHas)                \
  V(MapPrototypeHasInt32Key)        \
  V(SetPrototypeHas)                \
  V(WeakMapPrototypeGet)            \
  V(ObjectIsArray)                  \
  V(RegExpDataQuickCheckRejects)    \
  V(RegExpExecQuickCheckRejects)    \
  V(ProcessWasmArgument)

#define TURBOLEV_NON_VALUE_NODE_LIST(V) \
  V(TransitionAndStoreArrayElement)     \
  V(TurbofanStaticAssert)               \
  V(AssertPeeled)                       \
  V(AssertEscapeAnalysisElided)         \
  V(AssumeMap)                          \
  V(AssumeType)

#define CONVERSION_NODE_LIST(V)          \
  V(ChangeInt32ToFloat64)                \
  V(ChangeInt32ToHoleyFloat64)           \
  V(ChangeIntPtrToFloat64)               \
  V(ChangeUint32ToFloat64)               \
  V(ChangeUint32ToHoleyFloat64)          \
  V(ChangeFloat64ToHoleyFloat64)         \
  V(CheckedFloat64ToInt32)               \
  V(CheckedFloat64ToUint32)              \
  V(CheckedFloat64ToSmiSizedInt32)       \
  V(CheckedHoleyFloat64ToSmiSizedInt32)  \
  V(CheckedHoleyFloat64ToInt32)          \
  V(CheckedHoleyFloat64ToUint32)         \
  V(CheckedHoleyFloat64ToFloat64)        \
  V(CheckedInt32ToUint32)                \
  V(CheckedIntPtrToInt32)                \
  V(CheckedIntPtrToUint32)               \
  V(CheckedObjectToIndex)                \
  V(CheckedNumberToInt32)                \
  V(CheckedNumberToFloat64)              \
  V(CheckedSmiSizedInt32)                \
  V(CheckedSmiTagFloat64)                \
  V(CheckedSmiTagHoleyFloat64)           \
  V(CheckedSmiTagInt32)                  \
  V(CheckedSmiTagIntPtr)                 \
  V(CheckedSmiTagUint32)                 \
  V(CheckedSmiUntag)                     \
  V(CheckedUint32ToInt32)                \
  V(Float64ToHeapNumber)                 \
  V(Float64ToTagged)                     \
  V(HoleyFloat64ToHeapNumberOrUndefined) \
  V(HoleyFloat64ToTagged)                \
  V(Int32ToHeapNumber)                   \
  V(Int32ToNumber)                       \
  V(IntPtrToNumber)                      \
  V(ReturnedValue)                       \
  V(Uint32ToNumber)                      \
  V(UnsafeFloat64ToInt32)                \
  V(UnsafeHoleyFloat64ToInt32)           \
  V(UnsafeInt32ToUint32)                 \
  V(UnsafeNumberToFloat64)               \
  V(UnsafeSmiTagInt32)                   \
  V(UnsafeSmiTagFloat64)                 \
  V(UnsafeSmiTagHoleyFloat64)            \
  V(UnsafeSmiTagIntPtr)                  \
  V(UnsafeSmiTagUint32)                  \
  V(UnsafeSmiUntag)                      \
  V(UnsafeUint32ToInt32)

#define VALUE_NODE_LIST(V)                    \
  V(Identity)                                 \
  V(DeadValue)                                \
  V(FoldedAllocation)                         \
  V(SubAllocation)                            \
  V(ArgumentsElements)                        \
  V(ArgumentsLength)                          \
  V(RestLength)                               \
  V(Call)                                     \
  V(CallBuiltin)                              \
  V(CallForwardVarargs)                       \
  V(CallRuntime)                              \
  V(CallWithArrayLike)                        \
  V(CallWithSpread)                           \
  V(CallKnownApiFunction)                     \
  V(CallKnownBuiltin)                         \
  V(CallKnownJSFunction)                      \
  V(CallSelf)                                 \
  V(Construct)                                \
  V(ConstructForwardVarargs)                  \
  V(CheckConstructResult)                     \
  V(CheckDerivedConstructResult)              \
  V(ConstructWithSpread)                      \
  V(ConvertReceiver)                          \
  V(ConvertHoleToUndefined)                   \
  V(CreateArrayLiteral)                       \
  V(CreateShallowArrayLiteral)                \
  V(CreateObjectLiteral)                      \
  V(CreateShallowObjectLiteral)               \
  V(CreateFunctionContext)                    \
  V(CreateClosure)                            \
  V(FastCreateClosure)                        \
  V(CreateRegExpLiteral)                      \
  V(DeleteProperty)                           \
  V(EnsureWritableFastElements)               \
  V(ExtendPropertiesBackingStore)             \
  V(Allocation)                               \
  V(ForInPrepare)                             \
  V(ForInNext)                                \
  V(GeneratorRestoreRegister)                 \
  V(GetIterator)                              \
  V(GetSecondReturnedValue)                   \
  V(GetTemplateObject)                        \
  V(HasInPrototypeChain)                      \
  V(InitialValue)                             \
  V(LoadTaggedField)                          \
  V(LoadContextSlotNoCells)                   \
  V(LoadContextSlot)                          \
  V(LoadFloat64)                              \
  V(LoadInt32)                                \
  V(LoadUint32)                               \
  V(LoadTaggedFieldByFieldIndex)              \
  V(LoadFixedArrayElement)                    \
  V(LoadFixedDoubleArrayElement)              \
  V(LoadHoleyFixedDoubleArrayElement)         \
  V(LoadInt32DataViewElement)                 \
  V(LoadUint32DataViewElement)                \
  V(LoadDoubleDataViewElement)                \
  V(LoadTypedArrayLength)                     \
  V(LoadDataViewByteLength)                   \
  V(LoadDataViewDataPointer)                  \
  V(LoadSignedIntTypedArrayElement)           \
  V(LoadUnsignedIntTypedArrayElement)         \
  V(LoadDoubleTypedArrayElement)              \
  V(LoadSignedIntConstantTypedArrayElement)   \
  V(LoadUnsignedIntConstantTypedArrayElement) \
  V(LoadDoubleConstantTypedArrayElement)      \
  V(LoadEnumCacheLength)                      \
  V(LoadGlobal)                               \
  V(LoadNamedGeneric)                         \
  V(LoadNamedFromSuperGeneric)                \
  V(LoadDictionaryField)                      \
  V(MaybeGrowFastElements)                    \
  V(MigrateMapIfNeeded)                       \
  V(SetNamedGeneric)                          \
  V(DefineNamedOwnGeneric)                    \
  V(StoreInArrayLiteralGeneric)               \
  V(StoreGlobal)                              \
  V(GetKeyedGeneric)                          \
  V(SetKeyedGeneric)                          \
  V(DefineKeyedOwnGeneric)                    \
  V(Phi)                                      \
  V(RegisterInput)                            \
  V(CheckedInternalizedString)                \
  V(CheckedFloat64ToIndex)                    \
  V(CheckedHoleyFloat64ToIndex)               \
  V(TruncateCheckedNumberAsSafeIntToInt32)    \
  V(TruncateUnsafeNumberAsSafeIntToInt32)     \
  V(TruncateFloat64AsSafeIntToInt32)          \
  V(TruncateHoleyFloat64AsSafeIntToInt32)     \
  V(TruncateCheckedNumberOrOddballToInt32)    \
  V(TruncateUnsafeNumberOrOddballToInt32)     \
  V(TruncateFloat64ToInt32)                   \
  V(TruncateHoleyFloat64ToInt32)              \
  V(BitcastUint32ToInt32)                     \
  V(BitcastInt32ToUint32)                     \
  V(Int32ToUint8Clamped)                      \
  V(Uint32ToUint8Clamped)                     \
  V(Float64ToUint8Clamped)                    \
  V(CheckedNumberOrOddballToUint8Clamped)     \
  V(Int32CountLeadingZeros)                   \
  V(TaggedCountLeadingZeros)                  \
  V(Float64CountLeadingZeros)                 \
  V(IntPtrToBoolean)                          \
  V(CheckedNumberOrOddballToFloat64)          \
  V(CheckedNumberOrOddballToHoleyFloat64)     \
  V(UnsafeNumberOrOddballToFloat64)           \
  V(UnsafeNumberOrOddballToHoleyFloat64)      \
  V(UnsafeHoleyFloat64ToFloat64)              \
  V(UnsafeFloat64ToHoleyFloat64)              \
  IF_UD(V, HoleyFloat64IsUndefinedOrHole)     \
  IF_NOT_UD(V, HoleyFloat64IsHole)            \
  V(LogicalNot)                               \
  V(SetPendingMessage)                        \
  V(StringAt)                                 \
  V(StringEqual)                              \
  V(StringLength)                             \
  V(StringConcat)                             \
  V(StringIndexOf)                            \
  IF_INTL(V, StringLocaleCompareIntl)         \
  IF_INTL(V, StringToLowerCaseIntl)           \
  IF_INTL(V, StringToUpperCaseIntl)           \
  V(ConsStringMap)                            \
  V(UnwrapStringWrapper)                      \
  V(ToBoolean)                                \
  V(ToBooleanLogicalNot)                      \
  V(AllocateElementsArray)                    \
  V(TaggedEqual)                              \
  V(TaggedNotEqual)                           \
  V(TestInstanceOf)                           \
  V(TestUndetectable)                         \
  V(TestTypeOf)                               \
  V(ToName)                                   \
  V(ToNumberOrNumeric)                        \
  V(ToObject)                                 \
  V(ToString)                                 \
  V(TransitionElementsKind)                   \
  V(Int32ToString)                            \
  V(Float64ToString)                          \
  V(SmiToString)                              \
  V(NumberToString)                           \
  V(UpdateJSArrayLength)                      \
  V(VirtualObject)                            \
  V(GetContinuationPreservedEmbedderData)     \
  V(StringSlice)                              \
  V(StringSubstring)                          \
  CONSTANT_VALUE_NODE_LIST(V)                 \
  CONVERSION_NODE_LIST(V)                     \
  INT32_OPERATIONS_NODE_LIST(V)               \
  V(Uint32Compare)                            \
  FLOAT64_OPERATIONS_NODE_LIST(V)             \
  SMI_OPERATIONS_NODE_LIST(V)                 \
  GENERIC_OPERATIONS_NODE_LIST(V)             \
  BIGINT_OPERATIONS_NODE_LIST(V)              \
  INLINE_BUILTIN_NODE_LIST(V)                 \
  TURBOLEV_VALUE_NODE_LIST(V)

#define GAP_MOVE_NODE_LIST(V) \
  V(ConstantGapMove)          \
  V(GapMove)

#define NON_VALUE_NODE_LIST(V)                \
  V(AssertInt32)                              \
  V(AssertRangeInt32)                         \
  V(AssertRangeFloat64)                       \
  V(AssertTaggedSigned)                       \
  V(AssertTaggedPointer)                      \
  V(CheckDynamicValue)                        \
  V(CheckInt32IsSmi)                          \
  V(CheckUint32IsSmi)                         \
  V(CheckIntPtrIsSmi)                         \
  V(CheckFloat64IsSmi)                        \
  V(CheckHoleyFloat64IsSmi)                   \
  V(CheckHeapObject)                          \
  V(CheckInt32Condition)                      \
  V(CheckCacheIndicesNotCleared)              \
  V(CheckJSDataViewBounds)                    \
  V(CheckTypedArrayBounds)                    \
  V(CheckTypedArrayValid)                     \
  V(CheckMaps)                                \
  V(CheckHomomorphicMap)                      \
  V(CheckMapsWithMigrationAndDeopt)           \
  V(CheckMapsWithMigration)                   \
  V(CheckMapsWithAlreadyLoadedMap)            \
  V(CheckDetectableCallable)                  \
  V(CheckJSReceiverOrNullOrUndefined)         \
  V(CheckNotHole)                             \
  V(CheckNotUndefined)                        \
  V(CheckHoleyFloat64NotHoleOrUndefined)      \
  V(CheckNumber)                              \
  V(CheckSmi)                                 \
  V(CheckString)                              \
  V(CheckStringOrStringWrapper)               \
  V(CheckStringOrOddball)                     \
  V(CheckSymbol)                              \
  V(CheckValue)                               \
  V(CheckValueEqualsInt32)                    \
  V(CheckFloat64SameValue)                    \
  V(CheckValueEqualsString)                   \
  V(CheckInstanceType)                        \
  V(Dead)                                     \
  V(DebugBreak)                               \
  V(Retain)                                   \
  V(MajorGCForCompilerTesting)                \
  V(FunctionEntryStackCheck)                  \
  V(GeneratorStore)                           \
  V(StoreMap)                                 \
  V(StoreFixedArrayElementWithWriteBarrier)   \
  V(StoreFixedArrayElementNoWriteBarrier)     \
  V(StoreFixedDoubleArrayElement)             \
  V(StoreFixedDoubleArrayHole)                \
  V(StoreFixedHoleyDoubleArrayElement)        \
  V(StoreInt32)                               \
  V(StoreUint32)                              \
  V(StoreFloat64)                             \
  V(UnsafeStoreHoleyFloat64)                  \
  V(StoreIntTypedArrayElement)                \
  V(StoreDoubleTypedArrayElement)             \
  V(StoreIntConstantTypedArrayElement)        \
  V(StoreDoubleConstantTypedArrayElement)     \
  V(StoreInt32DataViewElement)                \
  V(StoreDoubleDataViewElement)               \
  V(StoreTaggedFieldNoWriteBarrier)           \
  V(StoreTaggedFieldWithWriteBarrier)         \
  V(StoreSmiContextCell)                      \
  V(StoreInt32ContextCell)                    \
  V(StoreFloat64ContextCell)                  \
  V(StoreContextSlotWithWriteBarrier)         \
  V(StoreTrustedPointerFieldWithWriteBarrier) \
  V(HandleNoHeapWritesInterrupt)              \
  V(ReduceInterruptBudgetForLoop)             \
  V(ReduceInterruptBudgetForEntry)            \
  V(ThrowReferenceErrorIfTdzHole)             \
  V(ThrowSuperNotCalledIfTdzHole)             \
  V(ThrowSuperAlreadyCalledIfNotTdzHole)      \
  V(ThrowIfNotCallable)                       \
  V(ThrowIfNotSuperConstructor)               \
  V(TransitionElementsKindOrCheckMap)         \
  V(SetContinuationPreservedEmbedderData)     \
  V(FulfillPromise)                           \
  V(CheckMaglevType)                          \
  V(Trap)                                     \
  GAP_MOVE_NODE_LIST(V)                       \
  TURBOLEV_NON_VALUE_NODE_LIST(V)

#define NODE_LIST(V)     \
  NON_VALUE_NODE_LIST(V) \
  VALUE_NODE_LIST(V)

#define BRANCH_CONTROL_NODE_LIST(V)          \
  V(BranchIfSmi)                             \
  V(BranchIfRootConstant)                    \
  V(BranchIfToBooleanTrue)                   \
  V(BranchIfInt32ToBooleanTrue)              \
  V(BranchIfInt32BitwiseAndNonZero)          \
  V(BranchIfIntPtrToBooleanTrue)             \
  V(BranchIfFloat64ToBooleanTrue)            \
  V(BranchIfHoleyFloat64ToBooleanTrue)       \
  V(BranchIfFloat64IsHole)                   \
  IF_UD(V, BranchIfFloat64IsUndefinedOrHole) \
  V(BranchIfFloat64IsNan)                    \
  V(BranchIfReferenceEqual)                  \
  V(BranchIfInt32Compare)                    \
  V(BranchIfUint32Compare)                   \
  V(BranchIfFloat64Compare)                  \
  V(BranchIfUndefinedOrNull)                 \
  V(BranchIfUndetectable)                    \
  V(BranchIfTypeOf)                          \
  V(BranchIfJSReceiver)                      \
  V(BranchIfTypedArrayBounds)

#define CONDITIONAL_CONTROL_NODE_LIST(V) \
  V(Switch)                              \
  BRANCH_CONTROL_NODE_LIST(V)

#define UNCONDITIONAL_CONTROL_NODE_LIST(V) \
  V(Jump)                                  \
  V(CheckpointedJump)                      \
  V(JumpLoop)

#define TERMINAL_CONTROL_NODE_LIST(V) \
  V(Abort)                            \
  V(Return)                           \
  V(Deopt)                            \
  V(Throw)

#define CONTROL_NODE_LIST(V)       \
  TERMINAL_CONTROL_NODE_LIST(V)    \
  CONDITIONAL_CONTROL_NODE_LIST(V) \
  UNCONDITIONAL_CONTROL_NODE_LIST(V)

#define NODE_BASE_LIST(V) \
  NODE_LIST(V)            \
  CONTROL_NODE_LIST(V)

// Define the opcode enum.
#define DEF_OPCODES(type) k##type,
enum class Opcode : uint16_t { NODE_BASE_LIST(DEF_OPCODES) };
#undef DEF_OPCODES
#define PLUS_ONE(type) +1
static constexpr int kOpcodeCount = NODE_BASE_LIST(PLUS_ONE);
static constexpr Opcode kFirstOpcode = static_cast<Opcode>(0);
static constexpr Opcode kLastOpcode = static_cast<Opcode>(kOpcodeCount - 1);
#undef PLUS_ONE

V8_EXPORT_PRIVATE const char* OpcodeToString(Opcode opcode);
inline std::ostream& operator<<(std::ostream& os, Opcode opcode) {
  return os << OpcodeToString(opcode);
}

#define V(Name) Opcode::k##Name,
static constexpr Opcode kFirstValueNodeOpcode =
    std::min({VALUE_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastValueNodeOpcode =
    std::max({VALUE_NODE_LIST(V) kFirstOpcode});
static constexpr Opcode kFirstConstantNodeOpcode =
    std::min({CONSTANT_VALUE_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastConstantNodeOpcode =
    std::max({CONSTANT_VALUE_NODE_LIST(V) kFirstOpcode});
static constexpr Opcode kFirstGapMoveNodeOpcode =
    std::min({GAP_MOVE_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastGapMoveNodeOpcode =
    std::max({GAP_MOVE_NODE_LIST(V) kFirstOpcode});

static constexpr Opcode kFirstConversionNodeOpcode =
    std::min({CONVERSION_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastConversionNodeOpcode =
    std::max({CONVERSION_NODE_LIST(V) kFirstOpcode});

static constexpr Opcode kFirstNodeOpcode = std::min({NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastNodeOpcode = std::max({NODE_LIST(V) kFirstOpcode});

static constexpr Opcode kFirstBranchControlNodeOpcode =
    std::min({BRANCH_CONTROL_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastBranchControlNodeOpcode =
    std::max({BRANCH_CONTROL_NODE_LIST(V) kFirstOpcode});

static constexpr Opcode kFirstConditionalControlNodeOpcode =
    std::min({CONDITIONAL_CONTROL_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastConditionalControlNodeOpcode =
    std::max({CONDITIONAL_CONTROL_NODE_LIST(V) kFirstOpcode});

static constexpr Opcode kLastUnconditionalControlNodeOpcode =
    std::max({UNCONDITIONAL_CONTROL_NODE_LIST(V) kFirstOpcode});
static constexpr Opcode kFirstUnconditionalControlNodeOpcode =
    std::min({UNCONDITIONAL_CONTROL_NODE_LIST(V) kLastOpcode});

static constexpr Opcode kLastTerminalControlNodeOpcode =
    std::max({TERMINAL_CONTROL_NODE_LIST(V) kFirstOpcode});
static constexpr Opcode kFirstTerminalControlNodeOpcode =
    std::min({TERMINAL_CONTROL_NODE_LIST(V) kLastOpcode});

static constexpr Opcode kFirstControlNodeOpcode =
    std::min({CONTROL_NODE_LIST(V) kLastOpcode});
static constexpr Opcode kLastControlNodeOpcode =
    std::max({CONTROL_NODE_LIST(V) kFirstOpcode});
#undef V

constexpr bool IsNode(Opcode opcode) {
  return kFirstNodeOpcode <= opcode && opcode <= kLastNodeOpcode;
}
constexpr bool IsValueNode(Opcode opcode) {
  return kFirstValueNodeOpcode <= opcode && opcode <= kLastValueNodeOpcode;
}
constexpr bool IsConstantNode(Opcode opcode) {
  return kFirstConstantNodeOpcode <= opcode &&
         opcode <= kLastConstantNodeOpcode;
}
constexpr bool IsConversionNode(Opcode opcode) {
  return kFirstConversionNodeOpcode <= opcode &&
         opcode <= kLastConversionNodeOpcode;
}
constexpr bool IsCommutativeNode(Opcode opcode) {
  switch (opcode) {
    case Opcode::kFloat64Add:
    case Opcode::kFloat64SpeculateSafeAdd:
    case Opcode::kFloat64Min:
    case Opcode::kFloat64Max:
    case Opcode::kFloat64Multiply:
    case Opcode::kGenericStrictEqual:
    case Opcode::kInt32Add:
    case Opcode::kInt32AddWithOverflow:
    case Opcode::kInt32BitwiseAnd:
    case Opcode::kInt32BitwiseOr:
    case Opcode::kInt32BitwiseXor:
    case Opcode::kInt32Max:
    case Opcode::kInt32Min:
    case Opcode::kInt32Multiply:
    case Opcode::kInt32MultiplyOverflownBits:
    case Opcode::kInt32MultiplyWithOverflow:
    case Opcode::kStringEqual:
    case Opcode::kTaggedEqual:
    case Opcode::kTaggedNotEqual:
      return true;
    default:
      return false;
  }
}
constexpr bool IsZeroCostNode(Opcode opcode) {
  switch (opcode) {
    case Opcode::kBitcastUint32ToInt32:
    case Opcode::kBitcastInt32ToUint32:
    case Opcode::kUnsafeUint32ToInt32:
    case Opcode::kUnsafeInt32ToUint32:
    case Opcode::kUnsafeFloat64ToHoleyFloat64:
    case Opcode::kUnsafeHoleyFloat64ToFloat64:
    case Opcode::kIdentity:
      return true;
    default:
      return false;
  }
}
constexpr bool IsGapMoveNode(Opcode opcode) {
  return kFirstGapMoveNodeOpcode <= opcode && opcode <= kLastGapMoveNodeOpcode;
}
constexpr bool IsControlNode(Opcode opcode) {
  return kFirstControlNodeOpcode <= opcode && opcode <= kLastControlNodeOpcode;
}
constexpr bool IsBranchControlNode(Opcode opcode) {
  return kFirstBranchControlNodeOpcode <= opcode &&
         opcode <= kLastBranchControlNodeOpcode;
}
constexpr bool IsConditionalControlNode(Opcode opcode) {
  return kFirstConditionalControlNodeOpcode <= opcode &&
         opcode <= kLastConditionalControlNodeOpcode;
}
constexpr bool IsUnconditionalControlNode(Opcode opcode) {
  return kFirstUnconditionalControlNodeOpcode <= opcode &&
         opcode <= kLastUnconditionalControlNodeOpcode;
}
constexpr bool IsTerminalControlNode(Opcode opcode) {
  return kFirstTerminalControlNodeOpcode <= opcode &&
         opcode <= kLastTerminalControlNodeOpcode;
}

constexpr bool IsInt32BitwiseBinaryOperationNode(Opcode opcode) {
  switch (opcode) {
#define CASE(op) case Opcode::k##op:
    INT32_BITWISE_BINARY_OPERATIONS_NODE_LIST(CASE)
#undef CASE
    return true;
    default:
      return false;
  }
}

// Simple field stores are stores which do nothing but change a field value
// (i.e. no map transitions or calls into user code).
constexpr bool IsSimpleFieldStore(Opcode opcode) {
  return opcode == Opcode::kStoreTaggedFieldWithWriteBarrier ||
         opcode == Opcode::kStoreTaggedFieldNoWriteBarrier ||
         opcode == Opcode::kStoreFloat64 ||
         opcode == Opcode::kUnsafeStoreHoleyFloat64 ||
         opcode == Opcode::kStoreInt32 || opcode == Opcode::kStoreUint32 ||
         opcode == Opcode::kUpdateJSArrayLength ||
         opcode == Opcode::kStoreFixedArrayElementWithWriteBarrier ||
         opcode == Opcode::kStoreFixedArrayElementNoWriteBarrier ||
         opcode == Opcode::kStoreFixedDoubleArrayElement ||
         opcode == Opcode::kStoreFixedDoubleArrayHole ||
         opcode == Opcode::kStoreFixedHoleyDoubleArrayElement ||
         opcode == Opcode::kStoreTrustedPointerFieldWithWriteBarrier ||
         opcode == Opcode::kStoreContextSlotWithWriteBarrier ||
         opcode == Opcode::kStoreSmiContextCell ||
         opcode == Opcode::kStoreInt32ContextCell ||
         opcode == Opcode::kStoreFloat64ContextCell;
}
constexpr bool IsElementsArrayWrite(Opcode opcode) {
  return opcode == Opcode::kMaybeGrowFastElements ||
         opcode == Opcode::kEnsureWritableFastElements;
}
constexpr bool IsTypedArrayStore(Opcode opcode) {
  return opcode == Opcode::kStoreIntTypedArrayElement ||
         opcode == Opcode::kStoreDoubleTypedArrayElement ||
         opcode == Opcode::kStoreIntConstantTypedArrayElement ||
         opcode == Opcode::kStoreDoubleConstantTypedArrayElement ||
         opcode == Opcode::kStoreInt32DataViewElement ||
         opcode == Opcode::kStoreDoubleDataViewElement;
}
// Writes that cannot mutate the payload of an existing FixedArray:
// double-array stores write a FixedDoubleArray (a heap object cannot be
// both), unboxed field/typed-array stores write non-FixedArray memory, and
// elements-kind transitions write the object's map/elements fields and, when
// the representation changes, copy into a freshly allocated backing store.
constexpr bool PreservesTaggedKeyedProperties(Opcode opcode) {
  return opcode == Opcode::kStoreInt32 || opcode == Opcode::kStoreFloat64 ||
         opcode == Opcode::kStoreFixedDoubleArrayElement ||
         opcode == Opcode::kStoreFixedDoubleArrayHole ||
         opcode == Opcode::kStoreFixedHoleyDoubleArrayElement ||
         opcode == Opcode::kUnsafeStoreHoleyFloat64 ||
         opcode == Opcode::kTransitionElementsKind ||
         opcode == Opcode::kTransitionElementsKindOrCheckMap ||
         IsTypedArrayStore(opcode);
}

constexpr bool IsTruncatingToInt32(Opcode opcode) {
  switch (opcode) {
    case Opcode::kBitcastUint32ToInt32:
    case Opcode::kTruncateFloat64ToInt32:
    case Opcode::kTruncateHoleyFloat64ToInt32:
    case Opcode::kTruncateCheckedNumberOrOddballToInt32:
    case Opcode::kTruncateUnsafeNumberOrOddballToInt32:
      return true;
    default:
      return false;
  }
}

constexpr bool IsTruncatableInt32WithOverflow(Opcode opcode) {
  switch (opcode) {
    case Opcode::kInt32AddWithOverflow:
    case Opcode::kInt32SubtractWithOverflow:
    case Opcode::kInt32MultiplyWithOverflow:
    case Opcode::kInt32IncrementWithOverflow:
    case Opcode::kInt32DecrementWithOverflow:
      return true;
    default:
      return false;
  }
}

constexpr bool CanTriggerTruncationPass(Opcode opcode) {
  if (IsInt32BitwiseBinaryOperationNode(opcode)) return true;
  switch (opcode) {
    case Opcode::kInt32BitwiseNot:
    case Opcode::kInt32CountLeadingZeros:
    case Opcode::kTruncateFloat64ToInt32:
    case Opcode::kTruncateHoleyFloat64ToInt32:
    case Opcode::kCheckedFloat64ToInt32:
    case Opcode::kCheckedHoleyFloat64ToInt32:
    case Opcode::kUnsafeFloat64ToInt32:
    case Opcode::kUnsafeHoleyFloat64ToInt32:
    case Opcode::kStoreIntTypedArrayElement:
    case Opcode::kStoreIntConstantTypedArrayElement:
    case Opcode::kStoreInt32DataViewElement:
      return true;
    default:
      return false;
  }
}

constexpr bool CanBeStoreToNonEscapedObject(Opcode opcode) {
  switch (opcode) {
    case Opcode::kStoreMap:
    case Opcode::kStoreInt32:
    case Opcode::kStoreUint32:
    case Opcode::kStoreTrustedPointerFieldWithWriteBarrier:
    case Opcode::kStoreTaggedFieldWithWriteBarrier:
    case Opcode::kStoreTaggedFieldNoWriteBarrier:
    case Opcode::kStoreContextSlotWithWriteBarrier:
    case Opcode::kStoreFloat64:
    case Opcode::kUnsafeStoreHoleyFloat64:
      return true;
    default:
      return false;
  }
}

constexpr bool CanBeHoleValue(RootIndex hole_index, Opcode opcode) {
  DCHECK(hole_index == RootIndex::kTheHoleValue ||
         hole_index == RootIndex::kTdzHoleValue);
  switch (opcode) {
    // TODO(victorgomes): Should we have a list of builtins that could
    // return the hole?
    case Opcode::kCallBuiltin:
    case Opcode::kIdentity:
    case Opcode::kLoadTaggedField:
    case Opcode::kPhi:
    case Opcode::kRootConstant:
      return true;
    case Opcode::kCallRuntime:
    case Opcode::kLoadFixedArrayElement:
      return hole_index == RootIndex::kTheHoleValue;
    case Opcode::kGeneratorRestoreRegister:
    case Opcode::kInitialValue:
    case Opcode::kLoadContextSlot:
    case Opcode::kLoadContextSlotNoCells:
      return hole_index == RootIndex::kTdzHoleValue;
    default:
      return false;
  }
}

constexpr bool HasRangeField(Opcode opcode) {
  switch (opcode) {
    case Opcode::kFloat64Add:
    case Opcode::kFloat64SpeculateSafeAdd:
    case Opcode::kFloat64Subtract:
    case Opcode::kFloat64Multiply:
    case Opcode::kFloat64Divide:
      return true;
    default:
      return false;
  }
}

// MAP_OPERATION_TO_NODES are tuples with the following format:
// - Operation name,
// - Int32 operation node,
// - Identity of int32 operation (e.g, 0 for add/sub and 1 for mul/div), if it
//   exists, or otherwise {}.
#define MAP_BINARY_OPERATION_TO_INT32_NODE(V) \
  V(Add, Int32AddWithOverflow, 0)             \
  V(Subtract, Int32SubtractWithOverflow, 0)   \
  V(Multiply, Int32MultiplyWithOverflow, 1)   \
  V(Divide, Int32DivideWithOverflow, 1)       \
  V(Modulus, Int32ModulusWithOverflow, {})    \
  V(BitwiseAnd, Int32BitwiseAnd, ~0)          \
  V(BitwiseOr, Int32BitwiseOr, 0)             \
  V(BitwiseXor, Int32BitwiseXor, 0)           \
  V(ShiftLeft, Int32ShiftLeft, 0)             \
  V(ShiftRight, Int32ShiftRight, 0)           \
  V(ShiftRightLogical, Int32ShiftRightLogical, {})

#define MAP_UNARY_OPERATION_TO_INT32_NODE(V) \
  V(BitwiseNot, Int32BitwiseNot)             \
  V(Increment, Int32IncrementWithOverflow)   \
  V(Decrement, Int32DecrementWithOverflow)   \
  V(Negate, Int32NegateWithOverflow)

// MAP_OPERATION_TO_FLOAT64_NODE are tuples with the following format:
// (Operation name, Float64 operation node).
#define MAP_OPERATION_TO_FLOAT64_NODE(V) \
  V(Add, Float64Add, -0.0)               \
  V(Subtract, Float64Subtract, 0.0)      \
  V(Multiply, Float64Multiply, 1.0)      \
  V(Divide, Float64Divide, 1.0)          \
  V(Modulus, Float64Modulus, {})         \
  V(Exponentiate, Float64Exponentiate, {})

template <Operation kOperation>
static constexpr std::optional<int32_t> Int32Identity() {
  switch (kOperation) {
#define CASE(op, _, identity) \
  case Operation::k##op:      \
    return identity;
    MAP_BINARY_OPERATION_TO_INT32_NODE(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

template <Operation kOperation>
static constexpr std::optional<double> Float64Identity() {
  switch (kOperation) {
#define CASE(op, _, identity) \
  case Operation::k##op:      \
    return identity;
    MAP_OPERATION_TO_FLOAT64_NODE(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

static constexpr std::optional<int32_t> Int32Identity(Opcode opcode) {
  switch (opcode) {
#define CASE(_, op, identity) \
  case Opcode::k##op:         \
    return identity;
    MAP_BINARY_OPERATION_TO_INT32_NODE(CASE)
#undef CASE
    default:
      UNREACHABLE();
  }
}

// Forward-declare NodeBase sub-hierarchies.
class NodeBase;
class Node;
class ControlNode;
class ConditionalControlNode;
class BranchControlNode;
class UnconditionalControlNode;
class TerminalControlNode;
class ValueNode;

enum class Tribool {
  kTrue,
  kFalse,
  kMaybe,
};

inline constexpr Tribool ToTribool(bool b) {
  return b ? Tribool::kTrue : Tribool::kFalse;
}

enum class ValueRepresentation : uint8_t {
  kAnyTagged,
  kTaggedSigned,
  kTaggedPointer,
  kInt32,
  kUint32,
  kFloat64,
  kHoleyFloat64,
  kIntPtr,
  kRawPtr,
  kNone,
};
// kAnyTagged must be the first ValueRepresentation so that it's the default.
static_assert(static_cast<uint8_t>(ValueRepresentation::kAnyTagged) == 0);

constexpr bool IsTagged(ValueRepresentation repr) {
  switch (repr) {
    case ValueRepresentation::kAnyTagged:
    case ValueRepresentation::kTaggedSigned:
    case ValueRepresentation::kTaggedPointer:
      return true;
    case ValueRepresentation::kInt32:
    case ValueRepresentation::kUint32:
    case ValueRepresentation::kFloat64:
    case ValueRepresentation::kHoleyFloat64:
    case ValueRepresentation::kIntPtr:
    case ValueRepresentation::kRawPtr:
    case ValueRepresentation::kNone:
      return false;
  }
  UNREACHABLE();
}

inline constexpr bool IsIntegerRepresentation(ValueRepresentation repr) {
  return repr == ValueRepresentation::kInt32 ||
         repr == ValueRepresentation::kUint32 ||
         repr == ValueRepresentation::kIntPtr;
}

inline constexpr bool IsDoubleRepresentation(ValueRepresentation repr) {
  return repr == ValueRepresentation::kFloat64 ||
         repr == ValueRepresentation::kHoleyFloat64;
}

inline constexpr bool IsZeroExtendedRepresentation(ValueRepresentation repr) {
#if defined(V8_TARGET_ARCH_RISCV64) || defined(V8_TARGET_ARCH_LOONG64)
  // on RISC-V and LoongArch64, 32-bit values are always sign-extended.
  return false;
#elif defined(V8_TARGET_ARCH_PPC64) || defined(V8_TARGET_ARCH_S390X)
  // On PPC64 and S390x, int32 values are sign-extended, while uint32 values
  // are zero-extended.
  return (repr == ValueRepresentation::kUint32);
#else
  return (repr == ValueRepresentation::kUint32 ||
          repr == ValueRepresentation::kInt32);
#endif
}

inline bool ValueRepresentationIs(ValueRepresentation got,
                                  ValueRepresentation expected) {
  if (expected == ValueRepresentation::kAnyTagged) {
    return IsTagged(got);
  }
  // TODO(496266449): Temporarily allow kAnyTagged where kTaggedSigned or
  // kTaggedPointer is expected while rolling out narrowed representations.
  if (IsTagged(expected) && got == ValueRepresentation::kAnyTagged) {
    return true;
  }
  return got == expected;
}

// ValueRepresentation doesn't distinguish between Int32 and TruncatedInt32:
// both are Int32. For Phi untagging however, it's interesting to have a
// difference between the 2, as a TruncatedInt32 would allow untagging to
// Float64, whereas an Int32 use wouldn't (because it would require a deopting
// Float64->Int32 conversion, whereas the truncating version of this conversion
// cannot deopt). We thus use a UseRepresentation to record use hints for Phis.
enum class UseRepresentation : uint8_t {
  kTagged,
  kTaggedForNumberToString,  // This is a tagged use to NumberToString, we can
                             // cheaply change the use to Int32 or Float64.
  kInt32,
  kTruncatedInt32,
  kUint32,
  kFloat64,
  kHoleyFloat64,
  kNonTruncated,  // Hint-only use (e.g. a value referenced by a deopt frame):
                  // the value must survive as a non-truncated representation,
                  // but any reversible untagging (Int32/Float64/HoleyFloat64)
                  // is fine since it can be re-materialized.
  kAnyUntagged,   // Hint-only use (e.g. Truncate*AsSafeIntToInt32): the user
                  // can consume any reversible untagged representation
                  // (Int32/Float64/HoleyFloat64), preferring Int32 when
                  // possible, and must not trigger TruncatedInt32 untagging.
  kLast = kAnyUntagged
};

std::ostream& operator<<(std::ostream& os, UseRepresentation repr);

typedef base::EnumSet<ValueRepresentation, uint16_t> ValueRepresentationSet;
typedef base::EnumSet<UseRepresentation, uint16_t> UseRepresentationSet;

constexpr Condition ConditionFor(Operation cond);
constexpr Condition ConditionForNaN();

std::optional<bool> FromConstantToBool(LocalIsolate* local_isolate,
                                       ValueNode* node);
bool FromConstantToBool(MaglevAssembler* masm, ValueNode* node);

inline std::ostream& operator<<(std::ostream& os,
                                const ValueRepresentation& repr) {
  switch (repr) {
    case ValueRepresentation::kAnyTagged:
      return os << "AnyTagged";
    case ValueRepresentation::kTaggedSigned:
      return os << "TaggedSigned";
    case ValueRepresentation::kTaggedPointer:
      return os << "TaggedPointer";
    case ValueRepresentation::kInt32:
      return os << "Int32";
    case ValueRepresentation::kUint32:
      return os << "Uint32";
    case ValueRepresentation::kFloat64:
      return os << "Float64";
    case ValueRepresentation::kHoleyFloat64:
      return os << "HoleyFloat64";
    case ValueRepresentation::kIntPtr:
      return os << "IntPtr";
    case ValueRepresentation::kRawPtr:
      return os << "RawPtr";
    case ValueRepresentation::kNone:
      return os << "None";
  }
  UNREACHABLE();
}

inline bool HasOnlyJSTypedArrayMaps(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (!map.IsJSTypedArrayMap()) return false;
  }
  return true;
}

inline bool HasOnlyJSArrayMaps(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (!map.IsJSArrayMap()) return false;
  }
  return true;
}

inline bool HasOnlyJSObjectMaps(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (!map.IsJSObjectMap()) return false;
  }
  return true;
}

inline bool HasOnlyStringMaps(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (!map.IsStringMap()) return false;
  }
  return true;
}

inline bool HasOnlyNumberMaps(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (map.instance_type() != HEAP_NUMBER_TYPE) return false;
  }
  return true;
}

inline bool HasNumberMap(base::Vector<const compiler::MapRef> maps) {
  for (compiler::MapRef map : maps) {
    if (map.instance_type() == HEAP_NUMBER_TYPE) return true;
  }
  return false;
}

#define DEF_FORWARD_DECLARATION(type, ...) class type;
NODE_BASE_LIST(DEF_FORWARD_DECLARATION)
#undef DEF_FORWARD_DECLARATION

// Represents either a direct BasicBlock pointer, or an entry in a list of
// unresolved BasicBlockRefs which will be mutated (in place) at some point into
// direct BasicBlock pointers.
class BasicBlockRef {
  struct BasicBlockRefBuilder;

 public:
  BasicBlockRef() : next_ref_(nullptr) {
#ifdef DEBUG
    state_ = kRefList;
#endif
  }
  explicit BasicBlockRef(BasicBlock* block) : block_ptr_(block) {
#ifdef DEBUG
    state_ = kBlockPointer;
#endif
  }

  // Refs can't be copied or moved, since they are referenced by `this` pointer
  // in the ref list.
  BasicBlockRef(const BasicBlockRef&) = delete;
  BasicBlockRef(BasicBlockRef&&) = delete;
  BasicBlockRef& operator=(const BasicBlockRef&) = delete;
  BasicBlockRef& operator=(BasicBlockRef&&) = delete;

  // Construct a new ref-list mode BasicBlockRef and add it to the given ref
  // list.
  explicit BasicBlockRef(BasicBlockRef* ref_list_head) : BasicBlockRef() {
    BasicBlockRef* old_next_ptr = MoveToRefList(ref_list_head);
    USE(old_next_ptr);
    DCHECK_NULL(old_next_ptr);
  }

  // Change this ref to a direct basic block pointer, returning the old "next"
  // pointer of the current ref.
  BasicBlockRef* SetToBlockAndReturnNext(BasicBlock* block) {
    DCHECK_EQ(state_, kRefList);

    BasicBlockRef* old_next_ptr = next_ref_;
    block_ptr_ = block;
#ifdef DEBUG
    state_ = kBlockPointer;
#endif
    return old_next_ptr;
  }

  // Reset this ref list to null, returning the old ref list (i.e. the old
  // "next" pointer).
  BasicBlockRef* Reset() {
    DCHECK_EQ(state_, kRefList);

    BasicBlockRef* old_next_ptr = next_ref_;
    next_ref_ = nullptr;
    return old_next_ptr;
  }

  // Move this ref to the given ref list, returning the old "next" pointer of
  // the current ref.
  BasicBlockRef* MoveToRefList(BasicBlockRef* ref_list_head) {
    DCHECK_EQ(state_, kRefList);
    DCHECK_EQ(ref_list_head->state_, kRefList);

    BasicBlockRef* old_next_ptr = next_ref_;
    next_ref_ = ref_list_head->next_ref_;
    ref_list_head->next_ref_ = this;
    return old_next_ptr;
  }

  void Bind(BasicBlock* block) {
    DCHECK_EQ(state_, kRefList);

    BasicBlockRef* next_ref = SetToBlockAndReturnNext(block);
    while (next_ref != nullptr) {
      next_ref = next_ref->SetToBlockAndReturnNext(block);
    }
    DCHECK_EQ(block_ptr(), block);
  }

  BasicBlock* block_ptr() const {
    DCHECK_EQ(state_, kBlockPointer);
    return block_ptr_;
  }

  void set_block_ptr(BasicBlock* block) {
    DCHECK_EQ(state_, kBlockPointer);
    block_ptr_ = block;
  }

  BasicBlockRef* next_ref() const {
    DCHECK_EQ(state_, kRefList);
    return next_ref_;
  }

  bool has_ref() const {
    DCHECK_EQ(state_, kRefList);
    return next_ref_ != nullptr;
  }

 private:
  union {
    BasicBlock* block_ptr_;
    BasicBlockRef* next_ref_;
  };
#ifdef DEBUG
  enum { kBlockPointer, kRefList } state_;
#endif  // DEBUG
};

class OpProperties {
 public:
  constexpr bool is_call() const {
    // Only returns true for non-deferred calls. Use `is_any_call` to check
    // deferred calls as well.
    return kIsCallBit::decode(bitfield_);
  }
  constexpr bool is_any_call() const { return is_call() || is_deferred_call(); }
  constexpr bool can_eager_deopt() const {
    AttachedDeoptInfo info = kAttachedDeoptInfoBits::decode(bitfield_);
    return info == AttachedDeoptInfo::kEager ||
           info == AttachedDeoptInfo::kEagerAndLazy;
  }
  constexpr bool can_lazy_deopt() const {
    AttachedDeoptInfo info = kAttachedDeoptInfoBits::decode(bitfield_);
    return info == AttachedDeoptInfo::kLazy ||
           info == AttachedDeoptInfo::kEagerAndLazy;
  }
  constexpr bool is_deopt_checkpoint() const {
    return kAttachedDeoptInfoBits::decode(bitfield_) ==
           AttachedDeoptInfo::kCheckpoint;
  }
  constexpr bool has_eager_deopt_info() const {
    return can_eager_deopt() || is_deopt_checkpoint();
  }
  constexpr bool can_deopt() const {
    return can_eager_deopt() || can_lazy_deopt();
  }
  constexpr bool can_throw() const {
    return kCanThrowBit::decode(bitfield_) && can_lazy_deopt();
  }
  // TODO(olivf) We should negate all of these properties which would give them
  // a less error-prone default state.
  constexpr bool can_read() const { return kCanReadBit::decode(bitfield_); }
  constexpr bool can_write() const { return kCanWriteBit::decode(bitfield_); }
  constexpr bool can_allocate() const {
    return kCanAllocateBit::decode(bitfield_);
  }
  // Only for ValueNodes, indicates that the instruction might return something
  // new every time it is executed. For example it creates an object that is
  // unique with regards to strict equality comparison or it reads a value that
  // can change in absence of an explicit write instruction.
  constexpr bool not_idempotent() const {
    return kNotIdempotentBit::decode(bitfield_);
  }
  constexpr ValueRepresentation value_representation() const {
    return kValueRepresentationBits::decode(bitfield_);
  }
  constexpr bool is_tagged() const { return IsTagged(value_representation()); }
  constexpr bool is_conversion() const {
    return kIsConversionBit::decode(bitfield_);
  }
  constexpr bool needs_register_snapshot() const {
    return kNeedsRegisterSnapshotBit::decode(bitfield_);
  }
  constexpr bool is_pure() const {
    return (bitfield_ & kPureMask) == kPureValue;
  }
  constexpr bool is_required_when_unused() const {
    if (is_conversion()) {
      // Calls in conversions are not counted as a side-effect as far as
      // is_required_when_unused is concerned, since they should always be to
      // the Allocate builtin.
      return can_write() || can_throw() || can_deopt();
    } else {
      return can_write() || can_throw() || can_deopt() || is_any_call();
    }
  }
  constexpr bool can_participate_in_cse() const {
    return !can_write() && !not_idempotent();
  }

  constexpr OpProperties operator|(const OpProperties& that) const {
    // ValueRepresentation is encoded as an enum (with kAnyTagged == 0 as the
    // default), so bitwise-ORing two distinct non-default representations would
    // silently corrupt the field (e.g. kTaggedSigned | kTaggedPointer ==
    // kInt32).
    DCHECK(value_representation() == ValueRepresentation::kAnyTagged ||
           that.value_representation() == ValueRepresentation::kAnyTagged ||
           value_representation() == that.value_representation());
    return OpProperties(bitfield_ | that.bitfield_);
  }

  static constexpr OpProperties Pure() { return OpProperties(kPureValue); }
  static constexpr OpProperties Call() {
    return OpProperties(kIsCallBit::encode(true));
  }
  static constexpr OpProperties EagerDeopt() {
    return OpProperties(
        kAttachedDeoptInfoBits::encode(AttachedDeoptInfo::kEager));
  }
  static constexpr OpProperties LazyDeopt() {
    return OpProperties(
        kAttachedDeoptInfoBits::encode(AttachedDeoptInfo::kLazy));
  }
  static constexpr OpProperties DeoptCheckpoint() {
    return OpProperties(
        kAttachedDeoptInfoBits::encode(AttachedDeoptInfo::kCheckpoint));
  }
  static constexpr OpProperties CanThrow() {
    return OpProperties(kCanThrowBit::encode(true)) | LazyDeopt() |
           CanAllocate();
  }
  static constexpr OpProperties CanRead() {
    return OpProperties(kCanReadBit::encode(true));
  }
  static constexpr OpProperties CanWrite() {
    return OpProperties(kCanWriteBit::encode(true));
  }
  static constexpr OpProperties CanAllocate() {
    return OpProperties(kCanAllocateBit::encode(true));
  }
  static constexpr OpProperties NotIdempotent() {
    return OpProperties(kNotIdempotentBit::encode(true));
  }
  static constexpr OpProperties AnyTaggedValue() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kAnyTagged));
  }
  static constexpr OpProperties TaggedSignedValue() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kTaggedSigned));
  }
  static constexpr OpProperties TaggedPointerValue() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kTaggedPointer));
  }
  static constexpr OpProperties ExternalReference() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kIntPtr));
  }
  static constexpr OpProperties Int32() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kInt32));
  }
  static constexpr OpProperties Uint32() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kUint32));
  }
  static constexpr OpProperties Float64() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kFloat64));
  }
  static constexpr OpProperties HoleyFloat64() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kHoleyFloat64));
  }
  static constexpr OpProperties IntPtr() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kIntPtr));
  }
  static constexpr OpProperties RawPtr() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kRawPtr));
  }
  static constexpr OpProperties TrustedPointer() {
    return OpProperties(
        kValueRepresentationBits::encode(ValueRepresentation::kTaggedPointer));
  }
  static constexpr OpProperties ForValueRepresentation(
      ValueRepresentation repr) {
    return OpProperties(kValueRepresentationBits::encode(repr));
  }
  static constexpr OpProperties ConversionNode() {
    return OpProperties(kIsConversionBit::encode(true));
  }
  static constexpr OpProperties CanCallUserCode() {
    return AnySideEffects() | LazyDeopt() | CanThrow();
  }
  // Without auditing the call target, we must assume it can cause a lazy deopt
  // and throw. Use this when codegen calls runtime or a builtin, unless
  // certain that the target either doesn't throw or cannot deopt.
  // TODO(jgruber): Go through all nodes marked with this property and decide
  // whether to keep it (or remove either the lazy-deopt or throw flag).
  static constexpr OpProperties GenericRuntimeOrBuiltinCall() {
    return Call() | CanCallUserCode() | NotIdempotent();
  }
  static constexpr OpProperties JSCall() { return Call() | CanCallUserCode(); }
  static constexpr OpProperties AnySideEffects() {
    return CanRead() | CanWrite() | CanAllocate();
  }
  static constexpr OpProperties DeferredCall() {
    // Operations with a deferred call need a snapshot of register state,
    // because they need to be able to push registers to save them, and annotate
    // the safepoint with information about which registers are tagged.
    return NeedsRegisterSnapshot();
  }

  constexpr explicit OpProperties(uint32_t bitfield) : bitfield_(bitfield) {}
  operator uint32_t() const { return bitfield_; }

  OpProperties WithNewValueRepresentation(ValueRepresentation new_repr) const {
    return OpProperties(kValueRepresentationBits::update(bitfield_, new_repr));
  }

  OpProperties WithoutDeopt() const {
    return OpProperties(
        kAttachedDeoptInfoBits::update(bitfield_, AttachedDeoptInfo::kNone));
  }

 private:
  enum class AttachedDeoptInfo {
    kNone,
    kEager,
    kLazy,
    kEagerAndLazy,
    kCheckpoint
  };
  using kIsCallBit = base::BitField<bool, 0, 1>;
  using kAttachedDeoptInfoBits = kIsCallBit::Next<AttachedDeoptInfo, 3>;
  using kCanThrowBit = kAttachedDeoptInfoBits::Next<bool, 1>;
  using kCanReadBit = kCanThrowBit::Next<bool, 1>;
  using kCanWriteBit = kCanReadBit::Next<bool, 1>;
  using kCanAllocateBit = kCanWriteBit::Next<bool, 1>;
  using kNotIdempotentBit = kCanAllocateBit::Next<bool, 1>;
  using kValueRepresentationBits =
      kNotIdempotentBit::Next<ValueRepresentation, 4>;
  using kIsConversionBit = kValueRepresentationBits::Next<bool, 1>;
  using kNeedsRegisterSnapshotBit = kIsConversionBit::Next<bool, 1>;

  static const uint32_t kPureMask =
      kCanReadBit::kMask | kCanWriteBit::kMask | kCanAllocateBit::kMask;
  static const uint32_t kPureValue = kCanReadBit::encode(false) |
                                     kCanWriteBit::encode(false) |
                                     kCanAllocateBit::encode(false);

  // NeedsRegisterSnapshot is only used for DeferredCall, and we rely on this in
  // `is_deferred_call` to detect deferred calls. If you need to use
  // NeedsRegisterSnapshot for something else that DeferredCalls, then you'll
  // have to update `is_any_call`.
  static constexpr OpProperties NeedsRegisterSnapshot() {
    return OpProperties(kNeedsRegisterSnapshotBit::encode(true));
  }

  const uint16_t bitfield_;

 public:
  static const size_t kUsedSize = kNeedsRegisterSnapshotBit::kLastUsedBit + 1;
  static const size_t kSize = 15;
  static_assert(kUsedSize <= kSize);

  constexpr bool is_deferred_call() const {
    // Currently, there is no kDeferredCall bit, but DeferredCall only sets a
    // single bit: kNeedsRegisterSnapShot. If this static assert breaks, it
    // means that you added additional properties to DeferredCall, and you
    // should update this function accordingly.
    static_assert(DeferredCall().bitfield_ ==
                  kNeedsRegisterSnapshotBit::encode(true));
    return needs_register_snapshot();
  }
};

constexpr inline OpProperties StaticPropertiesForOpcode(Opcode opcode);

class Input {
 public:
  Input(NodeBase* base, int index) : base_(base), index_(index) {}

  inline ValueNode* node() const;
  inline InputLocation* location() const;
  inline const compiler::InstructionOperand& operand() const {
    return location()->operand();
  }
  inline void clear();

  bool operator==(const Input& other) const {
    return node() == other.node() && location() == other.location();
  }

 private:
  friend class ConstInput;
  NodeBase* base_;
  int index_;
};

class ConstInput {
 public:
  ConstInput(const NodeBase* base, int index) : base_(base), index_(index) {}

  // NOLINTNEXTLINE
  ConstInput(const Input& input) {
    base_ = input.base_;
    index_ = input.index_;
  }

  inline const ValueNode* node() const;
  inline const InputLocation* location() const;
  inline const compiler::InstructionOperand& operand() const {
    return location()->operand();
  }

 private:
  const NodeBase* base_;
  int index_;
};

class InterpretedDeoptFrame;
class InlinedArgumentsDeoptFrame;
class ConstructInvokeStubDeoptFrame;
class BuiltinContinuationDeoptFrame;
class DeoptFrame {
 public:
  enum class FrameType {
    kInterpretedFrame,
    kInlinedArgumentsFrame,
    kConstructInvokeStubFrame,
    kBuiltinContinuationFrame,
  };

  struct InterpretedFrameData {
    const MaglevCompilationUnit& unit;
    CompactInterpreterFrameState* frame_state;
    ValueNode* closure;
    const BytecodeOffset bytecode_position;
    const SourcePosition source_position;
  };

  struct InlinedArgumentsFrameData {
    const MaglevCompilationUnit& unit;
    const BytecodeOffset bytecode_position;
    ValueNode* closure;
    const base::Vector<ValueNode*> arguments;
  };

  struct ConstructInvokeStubFrameData {
    const MaglevCompilationUnit& unit;
    const SourcePosition source_position;
    ValueNode* receiver;
    ValueNode* context;
  };

  struct BuiltinContinuationFrameData {
    const Builtin builtin_id;
    const base::Vector<ValueNode*> parameters;
    ValueNode* context;
    compiler::OptionalJSFunctionRef maybe_js_target;
  };

  using FrameData = base::DiscriminatedUnion<
      FrameType, InterpretedFrameData, InlinedArgumentsFrameData,
      ConstructInvokeStubFrameData, BuiltinContinuationFrameData>;

  DeoptFrame(FrameData&& data, DeoptFrame* parent)
      : data_(std::move(data)), parent_(parent) {}

  DeoptFrame(const FrameData& data, DeoptFrame* parent)
      : data_(data), parent_(parent) {}

  FrameType type() const { return data_.tag(); }
  DeoptFrame* parent() { return parent_; }
  const DeoptFrame* parent() const { return parent_; }

  inline const InterpretedDeoptFrame& as_interpreted() const;
  inline const InlinedArgumentsDeoptFrame& as_inlined_arguments() const;
  inline const ConstructInvokeStubDeoptFrame& as_construct_stub() const;
  inline const BuiltinContinuationDeoptFrame& as_builtin_continuation() const;
  inline InterpretedDeoptFrame& as_interpreted();
  inline InlinedArgumentsDeoptFrame& as_inlined_arguments();
  inline ConstructInvokeStubDeoptFrame& as_construct_stub();
  inline BuiltinContinuationDeoptFrame& as_builtin_continuation();
  inline bool IsJsFrame() const;

  inline const MaglevCompilationUnit& GetCompilationUnit() const;
  inline BytecodeOffset GetBytecodeOffset() const;
  inline SourcePosition GetSourcePosition() const;
  inline compiler::SharedFunctionInfoRef GetSharedFunctionInfo() const;
  inline compiler::BytecodeArrayRef GetBytecodeArray() const;

  template <typename Function>
  inline void ForEachValue(Function&& f);
  template <typename Function>
  inline void ForEachValue(Function&& f) const;

  template <typename Function>
  inline DeoptFrame* Clone(Zone* zone, Function&& remap) const;
  inline DeoptFrame* Clone(Zone* zone) const;

 protected:
  DeoptFrame(InterpretedFrameData&& data, DeoptFrame* parent)
      : data_(std::move(data)), parent_(parent) {}
  DeoptFrame(InlinedArgumentsFrameData&& data, DeoptFrame* parent)
      : data_(std::move(data)), parent_(parent) {}
  DeoptFrame(ConstructInvokeStubFrameData&& data, DeoptFrame* parent)
      : data_(std::move(data)), parent_(parent) {}
  DeoptFrame(BuiltinContinuationFrameData&& data, DeoptFrame* parent)
      : data_(std::move(data)), parent_(parent) {}

  FrameData data_;
  DeoptFrame* const parent_;

 private:
  template <typename DeoptFrameT, typename Function>
  static inline void ForEachValueImpl(DeoptFrameT& frame, Function&& f);
};

class InterpretedDeoptFrame : public DeoptFrame {
 public:
  InterpretedDeoptFrame(const MaglevCompilationUnit& unit,
                        CompactInterpreterFrameState* frame_state,
                        ValueNode* closure, BytecodeOffset bytecode_position,
                        SourcePosition source_position, DeoptFrame* parent)
      : DeoptFrame(InterpretedFrameData{unit, frame_state, closure,
                                        bytecode_position, source_position},
                   parent) {}

  const MaglevCompilationUnit& unit() const { return data().unit; }
  const CompactInterpreterFrameState* frame_state() const {
    return data().frame_state;
  }
  ValueNode*& closure() { return data().closure; }
  ValueNode* closure() const { return data().closure; }
  BytecodeOffset bytecode_position() const { return data().bytecode_position; }
  SourcePosition source_position() const { return data().source_position; }

  int ComputeReturnOffset(interpreter::Register result_location,
                          int result_size) const;

 private:
  InterpretedFrameData& data() { return data_.get<InterpretedFrameData>(); }
  const InterpretedFrameData& data() const {
    return data_.get<InterpretedFrameData>();
  }
};

// Make sure storing/passing deopt frames by value doesn't truncate them.
static_assert(sizeof(InterpretedDeoptFrame) == sizeof(DeoptFrame));

inline const InterpretedDeoptFrame& DeoptFrame::as_interpreted() const {
  DCHECK_EQ(type(), FrameType::kInterpretedFrame);
  return static_cast<const InterpretedDeoptFrame&>(*this);
}
inline InterpretedDeoptFrame& DeoptFrame::as_interpreted() {
  DCHECK_EQ(type(), FrameType::kInterpretedFrame);
  return static_cast<InterpretedDeoptFrame&>(*this);
}

class InlinedArgumentsDeoptFrame : public DeoptFrame {
 public:
  InlinedArgumentsDeoptFrame(const MaglevCompilationUnit& unit,
                             BytecodeOffset bytecode_position,
                             ValueNode* closure,
                             base::Vector<ValueNode*> arguments,
                             DeoptFrame* parent)
      : DeoptFrame(InlinedArgumentsFrameData{unit, bytecode_position, closure,
                                             arguments},
                   parent) {}

  const MaglevCompilationUnit& unit() const { return data().unit; }
  BytecodeOffset bytecode_position() const { return data().bytecode_position; }
  ValueNode*& closure() { return data().closure; }
  ValueNode* closure() const { return data().closure; }
  base::Vector<ValueNode*> arguments() const { return data().arguments; }

 private:
  InlinedArgumentsFrameData& data() {
    return data_.get<InlinedArgumentsFrameData>();
  }
  const InlinedArgumentsFrameData& data() const {
    return data_.get<InlinedArgumentsFrameData>();
  }
};

// Make sure storing/passing deopt frames by value doesn't truncate them.
static_assert(sizeof(InlinedArgumentsDeoptFrame) == sizeof(DeoptFrame));

inline const InlinedArgumentsDeoptFrame& DeoptFrame::as_inlined_arguments()
    const {
  DCHECK_EQ(type(), FrameType::kInlinedArgumentsFrame);
  return static_cast<const InlinedArgumentsDeoptFrame&>(*this);
}
inline InlinedArgumentsDeoptFrame& DeoptFrame::as_inlined_arguments() {
  DCHECK_EQ(type(), FrameType::kInlinedArgumentsFrame);
  return static_cast<InlinedArgumentsDeoptFrame&>(*this);
}

class ConstructInvokeStubDeoptFrame : public DeoptFrame {
 public:
  ConstructInvokeStubDeoptFrame(const MaglevCompilationUnit& unit,
                                SourcePosition source_position,
                                ValueNode* receiver, ValueNode* context,
                                DeoptFrame* parent)
      : DeoptFrame(ConstructInvokeStubFrameData{unit, source_position, receiver,
                                                context},
                   parent) {}

  const MaglevCompilationUnit& unit() const { return data().unit; }
  ValueNode*& receiver() { return data().receiver; }
  ValueNode* receiver() const { return data().receiver; }
  ValueNode*& context() { return data().context; }
  ValueNode* context() const { return data().context; }
  SourcePosition source_position() const { return data().source_position; }

 private:
  ConstructInvokeStubFrameData& data() {
    return data_.get<ConstructInvokeStubFrameData>();
  }
  const ConstructInvokeStubFrameData& data() const {
    return data_.get<ConstructInvokeStubFrameData>();
  }
};

// Make sure storing/passing deopt frames by value doesn't truncate them.
static_assert(sizeof(ConstructInvokeStubDeoptFrame) == sizeof(DeoptFrame));

inline const ConstructInvokeStubDeoptFrame& DeoptFrame::as_construct_stub()
    const {
  DCHECK_EQ(type(), FrameType::kConstructInvokeStubFrame);
  return static_cast<const ConstructInvokeStubDeoptFrame&>(*this);
}

inline ConstructInvokeStubDeoptFrame& DeoptFrame::as_construct_stub() {
  DCHECK_EQ(type(), FrameType::kConstructInvokeStubFrame);
  return static_cast<ConstructInvokeStubDeoptFrame&>(*this);
}

class BuiltinContinuationDeoptFrame : public DeoptFrame {
 public:
  BuiltinContinuationDeoptFrame(Builtin builtin_id,
                                base::Vector<ValueNode*> parameters,
                                ValueNode* context,
                                compiler::OptionalJSFunctionRef maybe_js_target,
                                DeoptFrame* parent)
      : DeoptFrame(BuiltinContinuationFrameData{builtin_id, parameters, context,
                                                maybe_js_target},
                   parent) {}

  const Builtin& builtin_id() const { return data().builtin_id; }
  base::Vector<ValueNode*> parameters() const { return data().parameters; }
  ValueNode*& context() { return data().context; }
  ValueNode* context() const { return data().context; }
  bool is_javascript() const { return data().maybe_js_target.has_value(); }
  compiler::JSFunctionRef javascript_target() const {
    return data().maybe_js_target.value();
  }

  // Number of parameters in the deopt translation.
  int translation_height() const;

 private:
  BuiltinContinuationFrameData& data() {
    return data_.get<BuiltinContinuationFrameData>();
  }
  const BuiltinContinuationFrameData& data() const {
    return data_.get<BuiltinContinuationFrameData>();
  }
};

// Make sure storing/passing deopt frames by value doesn't truncate them.
static_assert(sizeof(BuiltinContinuationDeoptFrame) == sizeof(DeoptFrame));

inline const BuiltinContinuationDeoptFrame&
DeoptFrame::as_builtin_continuation() const {
  DCHECK_EQ(type(), FrameType::kBuiltinContinuationFrame);
  return static_cast<const BuiltinContinuationDeoptFrame&>(*this);
}
inline BuiltinContinuationDeoptFrame& DeoptFrame::as_builtin_continuation() {
  DCHECK_EQ(type(), FrameType::kBuiltinContinuationFrame);
  return static_cast<BuiltinContinuationDeoptFrame&>(*this);
}

inline bool DeoptFrame::IsJsFrame() const {
  // This must be in sync with TRANSLATION_JS_FRAME_OPCODE_LIST in
  // translation-opcode.h or bad things happen.
  switch (data_.tag()) {
    case FrameType::kInterpretedFrame:
      return true;
    case FrameType::kBuiltinContinuationFrame:
      return as_builtin_continuation().is_javascript();
    case FrameType::kConstructInvokeStubFrame:
    case FrameType::kInlinedArgumentsFrame:
      return false;
  }
  UNREACHABLE();
}

inline const MaglevCompilationUnit& DeoptFrame::GetCompilationUnit() const {
  switch (type()) {
    case DeoptFrame::FrameType::kInterpretedFrame:
      return as_interpreted().unit();
    case DeoptFrame::FrameType::kInlinedArgumentsFrame:
      return as_inlined_arguments().unit();
    case DeoptFrame::FrameType::kConstructInvokeStubFrame:
      return as_construct_stub().unit();
    case DeoptFrame::FrameType::kBuiltinContinuationFrame:
      return parent()->GetCompilationUnit();
  }
  UNREACHABLE();
}

inline BytecodeOffset DeoptFrame::GetBytecodeOffset() const {
  switch (type()) {
    case DeoptFrame::FrameType::kInterpretedFrame:
      return as_interpreted().bytecode_position();
    case DeoptFrame::FrameType::kInlinedArgumentsFrame:
      DCHECK_NOT_NULL(parent());
      return parent()->GetBytecodeOffset();
    case DeoptFrame::FrameType::kConstructInvokeStubFrame:
      return BytecodeOffset::None();
    case DeoptFrame::FrameType::kBuiltinContinuationFrame:
      return Builtins::GetContinuationBytecodeOffset(
          as_builtin_continuation().builtin_id());
  }
  UNREACHABLE();
}

inline SourcePosition DeoptFrame::GetSourcePosition() const {
  switch (type()) {
    case DeoptFrame::FrameType::kInterpretedFrame:
      return as_interpreted().source_position();
    case DeoptFrame::FrameType::kInlinedArgumentsFrame:
      DCHECK_NOT_NULL(parent());
      return parent()->GetSourcePosition();
    case DeoptFrame::FrameType::kConstructInvokeStubFrame:
      return as_construct_stub().source_position();
    case DeoptFrame::FrameType::kBuiltinContinuationFrame:
      DCHECK_NOT_NULL(parent());
      return parent()->GetSourcePosition();
  }
  UNREACHABLE();
}

inline compiler::SharedFunctionInfoRef DeoptFrame::GetSharedFunctionInfo()
    const {
  return GetCompilationUnit().shared_function_info();
}

inline compiler::BytecodeArrayRef DeoptFrame::GetBytecodeArray() const {
  return GetCompilationUnit().bytecode();
}

class DeoptInfo {
 protected:
  V8_EXPORT_PRIVATE DeoptInfo(Zone* zone, DeoptFrame* top_frame,
                              compiler::FeedbackSource feedback_to_update);

 public:
  DeoptFrame& top_frame() { return *top_frame_; }
  const DeoptFrame& top_frame() const { return *top_frame_; }
  void set_top_frame(DeoptFrame* frame) {
    DCHECK_NULL(input_locations_);
    top_frame_ = frame;
  }
  const compiler::FeedbackSource& feedback_to_update() const {
    return feedback_to_update_;
  }

  bool has_input_locations() const { return input_locations_ != nullptr; }
  InputLocation* input_locations() const {
    DCHECK_NOT_NULL(input_locations_);
    return input_locations_;
  }
  size_t input_location_count() const { return input_location_count_; }
  const InputLocation* input_locations_end() const {
    return input_locations_ + input_location_count_;
  }
  void InitializeInputLocations(Zone* zone, size_t count);

  Label* deopt_entry_label() { return &deopt_entry_label_; }

  int translation_index() const { return translation_index_; }
  void set_translation_index(int index) { translation_index_ = index; }

 private:
  DeoptFrame* top_frame_;
  const compiler::FeedbackSource feedback_to_update_;
  InputLocation* input_locations_ = nullptr;
  size_t input_location_count_ = 0;
  Label deopt_entry_label_;
  int translation_index_ = -1;
};

struct RegisterSnapshot {
  RegList live_registers;
  RegList live_tagged_registers;
  DoubleRegList live_double_registers;
};

class EagerDeoptInfo : public DeoptInfo {
 public:
  EagerDeoptInfo(Zone* zone, DeoptFrame* top_frame,
                 compiler::FeedbackSource feedback_to_update)
      : DeoptInfo(zone, top_frame, feedback_to_update) {}

  DeoptimizeReason reason() const { return reason_; }
  void set_reason(DeoptimizeReason reason) { reason_ = reason; }

  template <typename Function>
  void ForEachInput(Function&& f);
  template <typename Function>
  void ForEachInput(Function&& f) const;

 private:
  DeoptimizeReason reason_ = DeoptimizeReason::kUnknown;
};

class LazyDeoptInfo : public DeoptInfo {
 public:
  LazyDeoptInfo(Zone* zone, DeoptFrame* top_frame,
                interpreter::Register result_location, int result_size,
                compiler::FeedbackSource feedback_to_update)
      : DeoptInfo(zone, top_frame, feedback_to_update),
        result_location_(result_location),
        bitfield_(
            DeoptingCallReturnPcField::encode(kUninitializedCallReturnPc) |
            ResultSizeField::encode(result_size)) {
    DCHECK(IsConsideredForResultLocation());
  }

  interpreter::Register result_location() const {
    DCHECK(IsConsideredForResultLocation());
    return result_location_;
  }
  int result_size() const {
    DCHECK(IsConsideredForResultLocation());
    return ResultSizeField::decode(bitfield_);
  }

  bool IsResultRegister(interpreter::Register reg) const;
  bool HasResultLocation() const {
    DCHECK(IsConsideredForResultLocation());
    return result_location_.is_valid();
  }

  const InterpretedDeoptFrame& GetFrameForExceptionHandler(
      const ExceptionHandlerInfo* handler_info);

  int deopting_call_return_pc() const {
    DCHECK_NE(DeoptingCallReturnPcField::decode(bitfield_),
              kUninitializedCallReturnPc);
    return DeoptingCallReturnPcField::decode(bitfield_);
  }
  void set_deopting_call_return_pc(int pc) {
    DCHECK_EQ(DeoptingCallReturnPcField::decode(bitfield_),
              kUninitializedCallReturnPc);
    bitfield_ = DeoptingCallReturnPcField::update(bitfield_, pc);
  }

  static bool InReturnValues(interpreter::Register reg,
                             interpreter::Register result_location,
                             int result_size);

  template <typename Function>
  void ForEachInput(Function&& f);
  template <typename Function>
  void ForEachInput(Function&& f) const;

  std::tuple<DeoptFrame*, interpreter::Register, int> GetFrameForCloning() {
    return {&top_frame(), result_location_,
            ResultSizeField::decode(bitfield_)};
  }

 private:
#ifdef DEBUG
  bool IsConsideredForResultLocation() const {
    // Deopt continuation builtins don't consider the result location or size
    // encoded in the deopt data; they behave like function calls and return
    // into the accumulator.
    return top_frame().type() == DeoptFrame::FrameType::kInterpretedFrame ||
           (result_location_ == interpreter::Register::virtual_accumulator() &&
            ResultSizeField::decode(bitfield_) == 1);
  }
#endif  // DEBUG

  using DeoptingCallReturnPcField = base::BitField<unsigned int, 0, 30>;
  using ResultSizeField = DeoptingCallReturnPcField::Next<unsigned int, 2>;

  // The max code size is enforced by the various assemblers, but it's not
  // visible here, so static assert against the magic constant that we happen
  // to know is correct.
  static constexpr int kMaxCodeSize = 512 * MB;
  static constexpr unsigned int kUninitializedCallReturnPc =
      DeoptingCallReturnPcField::kMax;
  static_assert(DeoptingCallReturnPcField::is_valid(kMaxCodeSize));
  static_assert(kMaxCodeSize != kUninitializedCallReturnPc);

  // Lazy deopts can have at most two result registers -- temporarily three for
  // ForInPrepare.
  static_assert(ResultSizeField::kMax >= 3);

  interpreter::Register result_location_;
  uint32_t bitfield_;
};

class ExceptionHandlerInfo {
 public:
  enum Mode {
    kNoExceptionHandler = -1,
    kLazyDeopt = -2,
  };

  explicit ExceptionHandlerInfo(Mode mode = kNoExceptionHandler)
      : catch_block_(), depth_(static_cast<int>(mode)), pc_offset_(-1) {}

  ExceptionHandlerInfo(BasicBlockRef* catch_block_ref, int depth)
      : catch_block_(catch_block_ref), depth_(depth), pc_offset_(-1) {
    DCHECK_NE(depth, kNoExceptionHandler);
    DCHECK_NE(depth, kLazyDeopt);
  }

  ExceptionHandlerInfo(BasicBlock* catch_block_ref, int depth)
      : catch_block_(catch_block_ref), depth_(depth), pc_offset_(-1) {}

  bool HasExceptionHandler() const { return depth_ != kNoExceptionHandler; }

  bool ShouldLazyDeopt() const { return depth_ == kLazyDeopt; }

  Label& trampoline_entry() { return trampoline_entry_; }

  BasicBlockRef* catch_block_ref_address() { return &catch_block_; }

  BasicBlock* catch_block() const { return catch_block_.block_ptr(); }

  int depth() const {
    DCHECK_NE(depth_, kNoExceptionHandler);
    DCHECK_NE(depth_, kLazyDeopt);
    return depth_;
  }

  int pc_offset() const { return pc_offset_; }
  void set_pc_offset(int offset) {
    DCHECK_EQ(pc_offset_, -1);
    DCHECK_NE(offset, -1);
    pc_offset_ = offset;
  }

#ifdef DEBUG
  bool codegen_registered() const { return codegen_registered_; }
  void mark_codegen_registered() {
    DCHECK(!codegen_registered_);
    codegen_registered_ = true;
  }
#endif

 private:
  BasicBlockRef catch_block_;
  Label trampoline_entry_;
  int depth_;
  int pc_offset_;
#ifdef DEBUG
  bool codegen_registered_ = false;
#endif
};

// Dummy type for the initial raw allocation.
struct NodeWithInlineInputs {};

namespace detail {
// Helper for getting the static opcode of a Node subclass. This is in a
// "detail" namespace rather than in NodeBase because we can't template
// specialize outside of namespace scopes before C++17.
template <class T>
struct opcode_of_helper;

#define DEF_OPCODE_OF(Name)                          \
  template <>                                        \
  struct opcode_of_helper<Name> {                    \
    static constexpr Opcode value = Opcode::k##Name; \
  };
NODE_BASE_LIST(DEF_OPCODE_OF)
#undef DEF_OPCODE_OF

template <typename T>
constexpr T* ObjectPtrBeforeAddress(void* address) {
  char* address_as_char_ptr = reinterpret_cast<char*>(address);
  char* object_ptr_as_char_ptr = address_as_char_ptr - sizeof(T);
  return reinterpret_cast<T*>(object_ptr_as_char_ptr);
}

template <typename T>
constexpr const T* ObjectPtrBeforeAddress(const void* address) {
  const char* address_as_char_ptr = reinterpret_cast<const char*>(address);
  const char* object_ptr_as_char_ptr = address_as_char_ptr - sizeof(T);
  return reinterpret_cast<const T*>(object_ptr_as_char_ptr);
}

}  // namespace detail

#define DEOPTIMIZE_REASON_FIELD                                           \
 private:                                                                 \
  using ReasonField =                                                     \
      NextBitField<DeoptimizeReason,                                      \
                   base::bits::WhichPowerOfTwo<size_t>(                   \
                       std::bit_ceil<uint32_t>(kDeoptimizeReasonCount))>; \
                                                                          \
 public:                                                                  \
  DeoptimizeReason deoptimize_reason() const {                            \
    return ReasonField::decode(bitfield());                               \
  }

class KnownNodeAspects;
class NodeBase : public ZoneObject {
 private:
  // Bitfield specification.
  // [opcode:12][input_count:16][properties:15][extras:21]
  using OpcodeField = base::BitField64<Opcode, 0, 12>;
  static_assert(OpcodeField::is_valid(kLastOpcode));
  using InputCountField = OpcodeField::Next<size_t, 16>;
  using OpPropertiesField =
      InputCountField::Next<OpProperties, OpProperties::kSize>;
  using NumTemporariesNeededField = OpPropertiesField::Next<uint8_t, 2>;
  using NumDoubleTemporariesNeededField =
      NumTemporariesNeededField::Next<uint8_t, 1>;

 protected:
  // Reserved for intermediate superclasses such as ValueNode.
  using LastNodeBaseField = NumDoubleTemporariesNeededField;
  using ReservedFields = LastNodeBaseField::Next<uint8_t, 4>;
  // Subclasses may use the remaining bitfield bits.
  template <class T, int size>
  using NextBitField = ReservedFields::Next<T, size>;

 public:
  static constexpr int kMaxInputs = InputCountField::kMax;

  template <class T>
  static constexpr Opcode opcode_of = detail::opcode_of_helper<T>::value;

  template <class Derived, typename... Args>
  static Derived* New(Zone* zone, std::initializer_list<ValueNode*> inputs,
                      Args&&... args) {
    static_assert(Derived::kProperties.is_conversion(),
                  "This method does not implicitly convert input types. Use "
                  "MaglevGraphBuilder::AddNewNode instead or NodeBase::New and "
                  "initialize and convert inputs manually.");
    Derived* node =
        Allocate<Derived>(zone, inputs.size(), std::forward<Args>(args)...);

    int i = 0;
    for (ValueNode* input : inputs) {
      DCHECK_NOT_NULL(input);
      node->set_input(i++, input);
    }

    return node;
  }

  // Inputs must be initialized manually.
  template <class Derived, typename... Args>
  static Derived* New(Zone* zone, size_t input_count, Args&&... args) {
    Derived* node =
        Allocate<Derived>(zone, input_count, std::forward<Args>(args)...);
    return node;
  }

  template <class Derived>
  static Derived* CloneRaw(Derived* src, Zone* zone) {
    static_assert(NodeBase::opcode_of<Derived> != Opcode::kPhi);
    const size_t size_before_node = PrefixSize<Derived>(src->input_count());
    const size_t total = size_before_node + sizeof(Derived);
    intptr_t raw =
        reinterpret_cast<intptr_t>(zone->Allocate<NodeWithInlineInputs>(total));
    intptr_t src_lo = reinterpret_cast<intptr_t>(src) - size_before_node;
    memcpy(reinterpret_cast<void*>(raw), reinterpret_cast<const void*>(src_lo),
           total);
    Derived* clone = reinterpret_cast<Derived*>(raw + size_before_node);
    // The cloned node is not yet attached to a block and has no regalloc
    // info. Reset the union to a clean state.
#ifdef DEBUG
    clone->state_ = kNull;
#endif
    clone->owner_ = nullptr;
    // Inputs have been byte-copied from `src`; zero them so the caller can
    // assign remapped inputs cleanly via set_input().
    for (int i = 0; i < clone->input_count(); ++i) {
      *(clone->input_base() - i) = nullptr;
    }
    if constexpr (std::is_base_of_v<ValueNode, Derived>) {
      clone->reset_use_state();
    }
    if constexpr (std::is_same_v<Allocation, Derived>) {
      clone->clear_escaped_during_build();
    }
    return clone;
  }

  // Overwritten by subclasses.
  static constexpr OpProperties kProperties =
      OpProperties::Pure() | OpProperties::AnyTaggedValue();

  constexpr Opcode opcode() const { return OpcodeField::decode(bitfield_); }
  constexpr OpProperties properties() const {
    return OpPropertiesField::decode(bitfield_);
  }
  void set_properties(OpProperties properties) {
    bitfield_ = OpPropertiesField::update(bitfield_, properties);
  }

  constexpr bool is_conversion() const {
    DCHECK_EQ(properties().is_conversion(), IsConversionNode(opcode()));
    return properties().is_conversion();
  }

  template <class T>
  constexpr bool Is() const;

  template <class T>
  constexpr T* Cast() {
    DCHECK(Is<T>());
    return static_cast<T*>(this);
  }
  template <class T>
  constexpr const T* Cast() const {
    DCHECK(Is<T>());
    return static_cast<const T*>(this);
  }
  template <class T>
  constexpr T* TryCast() {
    return Is<T>() ? static_cast<T*>(this) : nullptr;
  }

  template <class T>
  constexpr const T* TryCast() const {
    return Is<T>() ? static_cast<const T*>(this) : nullptr;
  }

  constexpr bool has_inputs() const { return input_count() > 0; }
  constexpr int input_count() const {
    static_assert(InputCountField::kMax <= kMaxInt);
    return static_cast<int>(InputCountField::decode(bitfield_));
  }

  inline void initialize_input_null(int index);
  inline void set_input(int index, ValueNode* node);
  inline void change_input(int index, ValueNode* node);
  inline void clear_input(int index);
  // Shifts an existing input slot without re-running set_input.
  inline void move_input(int to, int from);
  ValueNode* input_node(int index) { return *input_ptr(index); }
  const ValueNode* input_node(int index) const { return *input_ptr(index); }
  InputLocation* input_location(int index) {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info_->input_location(index);
  }
  const InputLocation* input_location(int index) const {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info_->input_location(index);
  }
  Input input(int index) { return Input(this, index); }
  ConstInput input(int index) const { return ConstInput(this, index); }

  std::optional<int32_t> TryGetInt32ConstantInput(int index) const;

  // Input iterators, use like:
  //
  //  for (Input input : node->inputs()) { ... }
  auto inputs() {
    return std::views::transform(std::views::iota(0, input_count()),
                                 [&](int i) { return input(i); });
  }

  //  for (ConstInput input : node->inputs()) { ... }
  auto inputs() const {
    return std::views::transform(std::views::iota(0, input_count()),
                                 [&](int i) { return input(i); });
  }

  RegallocNodeInfo* regalloc_info() const {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info_;
  }
  void set_regalloc_info(RegallocNodeInfo* info) {
    DCHECK(state_ == kNull || state_ == kOwner);
#ifdef DEBUG
    state_ = kRegallocInfo;
#endif  // DEBUG
    regalloc_info_ = info;
  }

  bool has_id() const {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info_->id() != kInvalidNodeId;
  }
  NodeIdT id() const {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info()->id();
  }

  template <typename RegisterT>
  uint8_t num_temporaries_needed() const {
    if constexpr (std::is_same_v<RegisterT, Register>) {
      return NumTemporariesNeededField::decode(bitfield_);
    } else {
      return NumDoubleTemporariesNeededField::decode(bitfield_);
    }
  }

  enum class InputAllocationPolicy { kFixedRegister, kArbitraryRegister, kAny };

  // Some parts of Maglev require a specific iteration order of the inputs (such
  // as UseMarkingProcessor::MarkInputUses or
  // StraightForwardRegisterAllocator::AssignInputs). For such cases,
  // `ForAllInputsInRegallocAssignmentOrder` can be called with a callback `f`
  // that will be called for each input in the "correct" order.
  template <typename Function>
  void ForAllInputsInRegallocAssignmentOrder(Function&& f);

  void Print(std::ostream& os, bool has_regalloc_data = false,
             bool skip_targets = false) const;

  // For GDB: Print any Node with `print node->Print()`.
  void Print() const;

  bool IsStructurallyEqualTo(const NodeBase* other) const;

  EagerDeoptInfo* eager_deopt_info() {
    DCHECK(properties().has_eager_deopt_info());
    return reinterpret_cast<EagerDeoptInfo*>(deopt_info_address());
  }
  const EagerDeoptInfo* eager_deopt_info() const {
    DCHECK(properties().has_eager_deopt_info());
    return reinterpret_cast<const EagerDeoptInfo*>(deopt_info_address());
  }

  LazyDeoptInfo* lazy_deopt_info() {
    DCHECK(properties().can_lazy_deopt());
    size_t offset = properties().has_eager_deopt_info()
                        ? EagerDeoptInfoSize(properties())
                        : 0;
    return reinterpret_cast<LazyDeoptInfo*>(deopt_info_address() + offset);
  }
  const LazyDeoptInfo* lazy_deopt_info() const {
    DCHECK(properties().can_lazy_deopt());
    size_t offset = properties().has_eager_deopt_info()
                        ? EagerDeoptInfoSize(properties())
                        : 0;
    return reinterpret_cast<const LazyDeoptInfo*>(deopt_info_address() +
                                                  offset);
  }

  const RegisterSnapshot& register_snapshot() const {
    DCHECK(properties().needs_register_snapshot());
    return *reinterpret_cast<RegisterSnapshot*>(register_snapshot_address());
  }

  ExceptionHandlerInfo* exception_handler_info() {
    DCHECK(properties().can_throw());
    return reinterpret_cast<ExceptionHandlerInfo*>(exception_handler_address());
  }
  const ExceptionHandlerInfo* exception_handler_info() const {
    DCHECK(properties().can_throw());
    return reinterpret_cast<const ExceptionHandlerInfo*>(
        exception_handler_address());
  }

  // Returns the catch block this node throws to, or nullptr if it cannot throw
  // or if it lazy deopts instead of dispatching to a handler.
  BasicBlock* GetLiveCatchBlock() {
    if (!properties().can_throw()) return nullptr;
    ExceptionHandlerInfo* info = exception_handler_info();
    if (!info->HasExceptionHandler()) return nullptr;
    if (info->ShouldLazyDeopt()) return nullptr;
    return info->catch_block();
  }

  void set_register_snapshot(RegisterSnapshot snapshot) {
    DCHECK(properties().needs_register_snapshot());
    *reinterpret_cast<RegisterSnapshot*>(register_snapshot_address()) =
        snapshot;
  }

  void change_representation(ValueRepresentation new_repr) {
    DCHECK_EQ(opcode(), Opcode::kPhi);
    bitfield_ = OpPropertiesField::update(
        bitfield_, properties().WithNewValueRepresentation(new_repr));
  }

  void set_opcode(Opcode new_opcode) {
    bitfield_ = OpcodeField::update(bitfield_, new_opcode);
  }

  void CopyEagerDeoptInfoOf(NodeBase* other, Zone* zone) {
    new (eager_deopt_info()) EagerDeoptInfo(
        zone, zone->New<DeoptFrame>(other->eager_deopt_info()->top_frame()),
        other->eager_deopt_info()->feedback_to_update());
  }

  void SetEagerDeoptInfo(Zone* zone, DeoptFrame* deopt_frame,
                         compiler::FeedbackSource feedback_to_update =
                             compiler::FeedbackSource()) {
    DCHECK(properties().has_eager_deopt_info());
    new (eager_deopt_info())
        EagerDeoptInfo(zone, deopt_frame, feedback_to_update);
  }

  void SetLazyDeoptInfo(Zone* zone, DeoptFrame* deopt_frame,
                        interpreter::Register result_location, int result_size,
                        compiler::FeedbackSource feedback_to_update =
                            compiler::FeedbackSource()) {
    DCHECK(properties().can_lazy_deopt());
    new (lazy_deopt_info()) LazyDeoptInfo(zone, deopt_frame, result_location,
                                          result_size, feedback_to_update);
  }

  inline void ClearInputs();

  template <typename NodeT>
  NodeT* OverwriteWith() {
    OverwriteWith(NodeBase::opcode_of<NodeT>, NodeT::kProperties);
    return Cast<NodeT>();
  }

  inline void OverwriteWith(
      Opcode new_opcode,
      std::optional<OpProperties> maybe_new_properties = std::nullopt);

  template <typename NodeT, typename... Args>
  NodeT* OverwriteWith(Args&&... args);

  inline void OverwriteWithIdentityTo(ValueNode* node);
  inline void OverwriteWithReturnValue(ValueNode* node);

  void CheckInputIs(int idx, ValueRepresentation expected) const;
  void CheckInputIs(int idx, Opcode opcode) const;

  auto options() const { return std::tuple{}; }

  void set_owner(BasicBlock* block) {
    DCHECK(state_ == kNull || state_ == kOwner);
#ifdef DEBUG
    state_ = kOwner;
#endif  // DEBUG
    owner_ = block;
  }
  BasicBlock* owner() const {
    DCHECK_EQ(state_, kOwner);
    return owner_;
  }

 protected:
  explicit NodeBase(uint64_t bitfield) : bitfield_(bitfield) {}

  union {
    BasicBlock* owner_ = nullptr;      // Valid in the frontend processors.
    RegallocNodeInfo* regalloc_info_;  // Valid in the backend processors.
  };

#ifdef DEBUG
  enum State {
    kNull,
    kOwner,
    kRegallocInfo,
  };
  State state_ = kNull;
#endif  // DEBUG

  // Allow updating bits above NextBitField from subclasses
  constexpr uint64_t bitfield() const { return bitfield_; }
  void set_bitfield(uint64_t new_bitfield) {
#ifdef DEBUG
    // Make sure that all the base bitfield bits (all bits before the next
    // bitfield start, excluding any spare bits) are equal in the new value.
    const uint64_t base_bitfield_mask =
        ((uint64_t{1} << NextBitField<bool, 1>::kShift) - 1) &
        ~ReservedFields::kMask;
    DCHECK_EQ(bitfield_ & base_bitfield_mask,
              new_bitfield & base_bitfield_mask);
#endif
    bitfield_ = new_bitfield;
  }

  // For nodes that don't have data past the input, allow trimming the input
  // count. This is used by Phis to reduce inputs when merging in dead control
  // flow.
  void reduce_input_count(int num = 1) {
    DCHECK_EQ(opcode(), Opcode::kPhi);
    DCHECK_GE(input_count(), num);
    DCHECK(!properties().can_lazy_deopt());
    DCHECK(!properties().can_eager_deopt());
    bitfield_ = InputCountField::update(bitfield_, input_count() - num);
  }

  // Specify that there need to be a certain number of registers free (i.e.
  // usable as scratch registers) on entry into this node.
  //
  // Does not include any registers requested by RequireSpecificTemporary.
  void set_temporaries_needed(uint8_t value) {
    DCHECK_EQ(num_temporaries_needed<Register>(), 0);
    bitfield_ = NumTemporariesNeededField::update(bitfield_, value);
  }

  void set_double_temporaries_needed(uint8_t value) {
    DCHECK_EQ(num_temporaries_needed<DoubleRegister>(), 0);
    bitfield_ = NumDoubleTemporariesNeededField::update(bitfield_, value);
  }

  // Require that a specific register is free (and therefore clobberable) by the
  // entry into this node.
  void RequireSpecificTemporary(Register reg) {
    DCHECK_EQ(state_, kRegallocInfo);
    regalloc_info()->general_temporaries().set(reg);
  }

  void RequireSpecificDoubleTemporary(DoubleRegister reg) {
    DCHECK_EQ(state_, kRegallocInfo);
    regalloc_info()->double_temporaries().set(reg);
  }

 private:
  constexpr ValueNode** input_base() {
    return detail::ObjectPtrBeforeAddress<ValueNode*>(this);
  }
  constexpr ValueNode* const* input_base() const {
    return detail::ObjectPtrBeforeAddress<ValueNode*>(this);
  }

  ValueNode** input_ptr(int index) {
    DCHECK_LT(index, input_count());
    return input_base() - index;
  }

  ValueNode* const* input_ptr(int index) const {
    DCHECK_LT(index, input_count());
    return input_base() - index;
  }

  Address last_input_address() const {
    return reinterpret_cast<Address>(input_ptr(input_count() - 1));
  }

  template <class Derived>
  static size_t PrefixSize(size_t input_count) {
    constexpr size_t size_before_inputs =
        ExceptionHandlerInfoSize(Derived::kProperties) +
        RegisterSnapshotSize(Derived::kProperties) +
        EagerDeoptInfoSize(Derived::kProperties) +
        LazyDeoptInfoSize(Derived::kProperties);
    static_assert(IsAligned(size_before_inputs, alignof(ValueNode*)));
    size_t size_before_node =
        size_before_inputs + input_count * sizeof(ValueNode*);
    if constexpr (Is64()) {
      DCHECK(IsAligned(size_before_node, alignof(Derived)));
    } else {
      size_before_node = RoundUp<alignof(Derived)>(size_before_node);
    }
    return size_before_node;
  }

  template <class Derived, typename... Args>
  static Derived* Allocate(Zone* zone, size_t input_count, Args&&... args) {
    SBXCHECK_LE(input_count, kMaxInputs);
    const size_t size_before_node = PrefixSize<Derived>(input_count);
    const size_t size = size_before_node + sizeof(Derived);
    intptr_t raw_buffer =
        reinterpret_cast<intptr_t>(zone->Allocate<NodeWithInlineInputs>(size));
#ifdef DEBUG
    memset(reinterpret_cast<void*>(raw_buffer), 0, size);
#endif

    void* node_buffer = reinterpret_cast<void*>(raw_buffer + size_before_node);
    uint64_t bitfield = OpcodeField::encode(opcode_of<Derived>) |
                        OpPropertiesField::encode(Derived::kProperties) |
                        InputCountField::encode(input_count);
    Derived* node =
        new (node_buffer) Derived(bitfield, std::forward<Args>(args)...);
    return node;
  }

  static constexpr size_t ExceptionHandlerInfoSize(OpProperties properties) {
    return RoundUp<alignof(ValueNode*)>(
        properties.can_throw() ? sizeof(ExceptionHandlerInfo) : 0);
  }

  static constexpr size_t RegisterSnapshotSize(OpProperties properties) {
    return RoundUp<alignof(ValueNode*)>(
        properties.needs_register_snapshot() ? sizeof(RegisterSnapshot) : 0);
  }

  static constexpr size_t EagerDeoptInfoSize(OpProperties properties) {
    return RoundUp<alignof(ValueNode*)>(
        (properties.has_eager_deopt_info()) ? sizeof(EagerDeoptInfo) : 0);
  }

  static constexpr size_t LazyDeoptInfoSize(OpProperties properties) {
    return RoundUp<alignof(ValueNode*)>(
        properties.can_lazy_deopt() ? sizeof(LazyDeoptInfo) : 0);
  }

  // Returns the position of deopt info if it exists, otherwise returns
  // its position as if DeoptInfo size were zero.
  Address deopt_info_address() const {
    size_t extra =
        EagerDeoptInfoSize(properties()) + LazyDeoptInfoSize(properties());
    return last_input_address() - extra;
  }

  // Returns the position of register snapshot if it exists, otherwise returns
  // its position as if RegisterSnapshot size were zero.
  Address register_snapshot_address() const {
    size_t extra = RegisterSnapshotSize(properties());
    return deopt_info_address() - extra;
  }

  // Returns the position of exception handler info if it exists, otherwise
  // returns its position as if ExceptionHandlerInfo size were zero.
  Address exception_handler_address() const {
    size_t extra = ExceptionHandlerInfoSize(properties());
    return register_snapshot_address() - extra;
  }

  V8_EXPORT_PRIVATE void CheckCanOverwriteWith(Opcode new_opcode,
                                               OpProperties new_properties);

  uint64_t bitfield_;

  NodeBase() = delete;
  NodeBase(const NodeBase&) = delete;
  NodeBase(NodeBase&&) = delete;
  NodeBase& operator=(const NodeBase&) = delete;
  NodeBase& operator=(NodeBase&&) = delete;
};

ValueNode* Input::node() const { return base_->input_node(index_); }
InputLocation* Input::location() const { return base_->input_location(index_); }
void Input::clear() { base_->clear_input(index_); }

const ValueNode* ConstInput::node() const { return base_->input_node(index_); }
const InputLocation* ConstInput::location() const {
  return base_->input_location(index_);
}

template <class T>
constexpr bool NodeBase::Is() const {
  return opcode() == opcode_of<T>;
}

// Specialized sub-hierarchy type checks.
template <>
constexpr bool NodeBase::Is<Node>() const {
  return IsNode(opcode());
}
template <>
constexpr bool NodeBase::Is<ValueNode>() const {
  return IsValueNode(opcode());
}
template <>
constexpr bool NodeBase::Is<ControlNode>() const {
  return IsControlNode(opcode());
}
template <>
constexpr bool NodeBase::Is<BranchControlNode>() const {
  return IsBranchControlNode(opcode());
}
template <>
constexpr bool NodeBase::Is<ConditionalControlNode>() const {
  return IsConditionalControlNode(opcode());
}
template <>
constexpr bool NodeBase::Is<UnconditionalControlNode>() const {
  return IsUnconditionalControlNode(opcode());
}
template <>
constexpr bool NodeBase::Is<TerminalControlNode>() const {
  return IsTerminalControlNode(opcode());
}

// The Node class hierarchy contains all non-control nodes.
class alignas(8) Node : public NodeBase {
 public:
  inline ValueLocation& result();

  static constexpr bool participate_in_cse(Opcode op) {
    return StaticPropertiesForOpcode(op).can_participate_in_cse() &&
           !IsConstantNode(op) && !IsControlNode(op) && !IsZeroCostNode(op) &&
           // The following are already precisely tracked by known_node_aspects
           // and tracking them with CSE would just waste time.
           op != Opcode::kCheckMaps;
  }

  static constexpr bool needs_epoch_check(Opcode op) {
    return StaticPropertiesForOpcode(op).can_read();
  }

 protected:
  using NodeBase::NodeBase;
};

// All non-control nodes with a result.
class ValueNode : public Node {
 private:
  enum class UseState : uint8_t {
    // Default state before AnyUseMarkingProcessor runs (exact count unknown).
    kUnknown = 0,
    kUnused = 1,
    kSingleUse = 2,
    kMultipleUses = 3,
  };
  using TaggedResultNeedsDecompressField =
      NodeBase::LastNodeBaseField::Next<bool, 1>;
  using CanTruncateToInt32Field =
      TaggedResultNeedsDecompressField::Next<bool, 1>;
  using UseStateField = CanTruncateToInt32Field::Next<UseState, 2>;
  static_assert(UseStateField::kShift + UseStateField::kSize ==
                ReservedFields::kShift + ReservedFields::kSize);

  friend class NodeBase;
  friend class AnyUseMarkingProcessor;

  constexpr UseState use_state() const {
    return UseStateField::decode(bitfield());
  }
  void reset_use_state() {
    set_bitfield(UseStateField::update(bitfield(), UseState::kUnknown));
  }
  void mark_unused() {
    set_bitfield(UseStateField::update(bitfield(), UseState::kUnused));
  }
  void mark_single_use() {
    DCHECK_EQ(use_state(), UseState::kUnused);
    set_bitfield(UseStateField::update(bitfield(), UseState::kSingleUse));
  }
  void mark_has_multiple_uses() {
    DCHECK(use_state() == UseState::kSingleUse ||
           use_state() == UseState::kMultipleUses);
    set_bitfield(UseStateField::update(bitfield(), UseState::kMultipleUses));
  }

 protected:
  using LastNodeBaseField = void;
  using ReservedFields = void;

 public:
  constexpr bool is_used() const { return use_state() != UseState::kUnused; }
  constexpr bool has_single_use() const {
    DCHECK_NE(use_state(), UseState::kUnknown);
    return use_state() == UseState::kSingleUse;
  }
  inline VirtualObject* TryGetVirtualObject();
  inline VirtualObject* TryGetDeoptVirtualObject();

  // Used by the register allocator. Only available at the backend.
  void SetHint(compiler::InstructionOperand hint);

  // For constants only.
  void LoadToRegister(MaglevAssembler*, Register) const;
  void LoadToRegister(MaglevAssembler*, DoubleRegister) const;
  // Whether loading this constant produces an all-zero bit pattern, so that
  // an architecture with a zero register (MaglevAssembler::HasZeroRegister())
  // can store that register instead.
  bool MaterializesToZero() const;
  DirectHandle<Object> Reify(LocalIsolate* isolate) const;

  bool has_valid_live_range() const {
    DCHECK_EQ(state_, kRegallocInfo);
    return regalloc_info()->has_valid_live_range();
  }
  LiveRange live_range() const {
    DCHECK_EQ(state_, kRegallocInfo);
    DCHECK(has_valid_live_range());
    return regalloc_info()->live_range();
  }

  constexpr bool use_double_register() const {
    return IsDoubleRepresentation(properties().value_representation());
  }
  constexpr bool is_tagged() const { return properties().is_tagged(); }
  constexpr bool is_tagged_signed() const {
    return properties().value_representation() ==
           ValueRepresentation::kTaggedSigned;
  }
  constexpr bool is_tagged_pointer() const {
    return properties().value_representation() ==
           ValueRepresentation::kTaggedPointer;
  }
  constexpr bool is_int32() const {
    return (properties().value_representation() == ValueRepresentation::kInt32);
  }
  constexpr bool is_uint32() const {
    return (properties().value_representation() ==
            ValueRepresentation::kUint32);
  }
  constexpr bool is_float64() const {
    return (properties().value_representation() ==
            ValueRepresentation::kFloat64);
  }
  constexpr bool is_holey_float64() const {
    return (properties().value_representation() ==
            ValueRepresentation::kHoleyFloat64);
  }
  constexpr bool is_float64_or_holey_float64() const {
    return is_float64() || is_holey_float64();
  }

  // Whether the bits of this value could be one of the NaN patterns that
  // HoleyFloat64 gives a meaning to. Only false if that is provably not the
  // case, so that whoever writes those bits somewhere they would regain that
  // meaning (a double array, mainly) can skip canonicalizing them.
  V8_EXPORT_PRIVATE bool MayBeHoleOrUndefinedNan() const;

#ifdef V8_COMPRESS_POINTERS
  constexpr bool decompresses_tagged_result() const {
    return TaggedResultNeedsDecompressField::decode(bitfield());
  }

  void SetTaggedResultNeedsDecompress() {
    static_assert(PointerCompressionIsEnabled());

    DCHECK_IMPLIES(!Is<Identity>(), is_tagged());
    DCHECK_IMPLIES(Is<Identity>(), input(0).node()->is_tagged());
    set_bitfield(TaggedResultNeedsDecompressField::update(bitfield(), true));
    if (Is<Phi>()) {
      for (Input input : inputs()) {
        // Avoid endless recursion by terminating on values already marked.
        if (input.node()->decompresses_tagged_result()) continue;
        input.node()->SetTaggedResultNeedsDecompress();
      }
    } else if (Is<Identity>()) {
      DCHECK_EQ(input_count(), 1);
      input(0).node()->SetTaggedResultNeedsDecompress();
    }
  }
#else
  constexpr bool decompresses_tagged_result() const { return false; }
#endif

  constexpr bool can_truncate_to_int32() const {
    return CanTruncateToInt32Field::decode(bitfield());
  }

  void set_can_truncate_to_int32(bool value) {
    set_bitfield(CanTruncateToInt32Field::update(bitfield(), value));
  }

  constexpr ValueRepresentation value_representation() const {
    return properties().value_representation();
  }

  constexpr MachineRepresentation GetMachineRepresentation() const {
    switch (properties().value_representation()) {
      case ValueRepresentation::kAnyTagged:
      case ValueRepresentation::kTaggedSigned:
      case ValueRepresentation::kTaggedPointer:
        // TODO(496266449): Return MachineRepresentation::kTaggedSigned /
        // kTaggedPointer once regalloc and assembler callers handle them
        // instead of checking `== MachineRepresentation::kTagged`.
        return MachineRepresentation::kTagged;
      case ValueRepresentation::kInt32:
      case ValueRepresentation::kUint32:
        return MachineRepresentation::kWord32;
      case ValueRepresentation::kIntPtr:
      case ValueRepresentation::kRawPtr:
        return MachineType::PointerRepresentation();
      case ValueRepresentation::kFloat64:
        return MachineRepresentation::kFloat64;
      case ValueRepresentation::kHoleyFloat64:
        return MachineRepresentation::kFloat64;
      case ValueRepresentation::kNone:
        UNREACHABLE();
    }
    UNREACHABLE();
  }

  compiler::OptionalHeapObjectRef TryGetConstant(
      compiler::JSHeapBroker* broker);

  V8_EXPORT_PRIVATE NodeType GetStaticType(compiler::JSHeapBroker* broker);
  V8_EXPORT_PRIVATE Range GetStaticRange() const;

  bool StaticTypeIs(compiler::JSHeapBroker* broker, NodeType type) {
    return NodeTypeIs(GetStaticType(broker), type);
  }

  Tribool IsHole(RootIndex hole_index) const;
  Tribool IsTheHole() const { return IsHole(RootIndex::kTheHoleValue); }
  Tribool IsTdzHole() const { return IsHole(RootIndex::kTdzHoleValue); }
  bool IsAnyHoleConstant() const;

  inline void MaybeRecordUseReprHint(UseRepresentationSet repr);
  inline void MaybeRecordUseReprHint(UseRepresentation repr);

  inline bool IsAlias() const;
  // Unwraps identities and single-input non-loop phis (aliases).
  ValueNode* UnwrapAliases();
  const ValueNode* UnwrapAliases() const;

  // Unwrap identities, conversions, and single-input non-loop phis.
  ValueNode* Unwrap();

  RegallocValueNodeInfo* regalloc_info() const {
    DCHECK_EQ(state_, kRegallocInfo);
    return static_cast<RegallocValueNodeInfo*>(regalloc_info_);
  }

#define DEFINE_IS_ROOT_OBJECT(type, name, CamelName) bool Is##CamelName() const;
  ROOT_LIST(DEFINE_IS_ROOT_OBJECT)
#undef DEFINE_IS_ROOT_OBJECT

 protected:
  explicit ValueNode(uint64_t bitfield) : Node(bitfield) {}

 private:
  V8_EXPORT_PRIVATE ValueNode* UnwrapAliasesSlow();
  V8_EXPORT_PRIVATE ValueNode* UnwrapSlow();
};

#if V8_HOST_ARCH_64_BIT
#ifdef DEBUG
static_assert(sizeof(ValueNode) == 24);
#else
static_assert(sizeof(ValueNode) == 16);
#endif
#endif

inline void NodeBase::initialize_input_null(int index) {
  // Should already be null in debug, make sure it's null on release too.
  DCHECK_EQ(input(index).node(), nullptr);
  *input_ptr(index) = nullptr;
}

inline void NodeBase::change_input(int index, ValueNode* node) {
  DCHECK_NE(input(index).node(), nullptr);
  if (input(index).node() == node) return;
  *input_ptr(index) = nullptr;
  set_input(index, node);
}

inline void NodeBase::clear_input(int index) {
  DCHECK_NOT_NULL(input_node(index));
  *input_ptr(index) = nullptr;
}

inline void NodeBase::move_input(int to, int from) {
  DCHECK_LT(from, input_count());
  DCHECK_LT(to, input_count());
  *input_ptr(to) = input_node(from);
}

ValueLocation& Node::result() {
  DCHECK(Is<ValueNode>());
  DCHECK_EQ(state_, kRegallocInfo);
  return Cast<ValueNode>()->regalloc_info()->result();
}

inline ValueNode* ValueNode::UnwrapAliases() {
  ValueNode* node = this;
  while (node->Is<Identity>()) node = node->input(0).node();
  if (V8_UNLIKELY(node->Is<Phi>() && node->input_count() == 1)) {
    return node->UnwrapAliasesSlow();
  }
  return node;
}

inline const ValueNode* ValueNode::UnwrapAliases() const {
  return const_cast<ValueNode*>(this)->UnwrapAliases();
}

inline ValueNode* ValueNode::Unwrap() {
  ValueNode* node = this;
  while (node->Is<Identity>() || node->is_conversion()) {
    node = node->input(0).node();
  }
  if (V8_UNLIKELY(node->Is<Phi>() && node->input_count() == 1)) {
    return node->UnwrapSlow();
  }
  return node;
}

namespace detail {
template <typename NodeT>
concept HasOptions = requires(NodeT node) { node.options(); };

template <class... T, size_t... I>
static void PrintOptionsHelper(std::ostream& os,
                               const std::tuple<T...>& options,
                               std::index_sequence<I...>) {
  os << "[";
  bool first = true;
  USE(first);
  ((first ? (first = false, os << std::get<I>(options))
          : os << ", " << std::get<I>(options)),
   ...);
  os << "]";
}
}  // namespace detail

// Mixin for a node with known class (and therefore known opcode and static
// properties), but possibly unknown numbers of inputs.
template <typename BaseNode, typename Derived>
class NodeTMixin : public BaseNode {
 public:
  // Enable concise base access in derived nodes.
  using Base = NodeTMixin;

  // Checking that the opcodes of ValueNodes are indeed declared as ValueNodes.
  static_assert(!std::is_same_v<BaseNode, ValueNode> ||
                IsValueNode(NodeBase::opcode_of<Derived>));

  // Shadowing for static knowledge.
  constexpr Opcode opcode() const { return NodeBase::opcode_of<Derived>; }
  constexpr const OpProperties& properties() const {
    return Derived::kProperties;
  }

  template <typename... Args>
  static Derived* New(Zone* zone, std::initializer_list<ValueNode*> inputs,
                      Args&&... args) {
    return NodeBase::New<Derived>(zone, inputs, std::forward<Args>...);
  }
  template <typename... Args>
  static Derived* New(Zone* zone, size_t input_count, Args&&... args) {
    return NodeBase::New<Derived>(zone, input_count, std::forward<Args>...);
  }

  void PrintParams(std::ostream& os) const {
    if constexpr (detail::HasOptions<Derived>) {
      const auto& options = static_cast<const Derived*>(this)->options();
      constexpr size_t options_count =
          std::tuple_size<std::remove_reference_t<decltype(options)>>::value;
      if (options_count == 0) {
        return;
      }
      detail::PrintOptionsHelper(os, options,
                                 std::make_index_sequence<options_count>());
    }
  }

 protected:
  template <typename... Args>
  explicit NodeTMixin(uint64_t bitfield, Args&&... args)
      : BaseNode(bitfield, std::forward<Args>(args)...) {
    DCHECK_EQ(this->NodeBase::opcode(), NodeBase::opcode_of<Derived>);
    DCHECK_EQ(this->NodeBase::properties(), Derived::kProperties);
  }
};

namespace detail {
// Helper class for defining input types as a std::array, but without
// accidental initialisation with the wrong sized initializer_list.
template <size_t Size>
class ArrayWrapper : public std::array<ValueRepresentation, Size> {
 public:
  template <typename... Args>
  explicit constexpr ArrayWrapper(Args&&... args)
      : std::array<ValueRepresentation, Size>({args...}) {
    static_assert(sizeof...(args) == Size);
  }
};
struct YouNeedToDefineAnInputRepresentationsArrayInYourDerivedClass {};
}  // namespace detail

// Mixin for a node with known class (and therefore known opcode and static
// properties), and known numbers of inputs.
template <size_t InputCount, typename BaseT, typename Derived>
class FixedInputNodeTMixin : public NodeTMixin<BaseT, Derived> {
 public:
  // Enable concise base access in derived nodes.
  using Base = FixedInputNodeTMixin;

  static constexpr size_t kInputCount = InputCount;
  static constexpr size_t kFixedInputCount = kInputCount;

  // Shadowing for static knowledge.
  constexpr bool has_inputs() const { return input_count() > 0; }
  constexpr uint16_t input_count() const { return kInputCount; }
  constexpr auto end() {
    return std::make_reverse_iterator(&this->input(input_count() - 1));
  }

  void VerifyInputs() const {
    if constexpr (kInputCount != 0) {
      static_assert(std::is_same_v<const InputRepresentations,
                                   decltype(Derived::kInputRepresentations)>);
      static_assert(kInputCount == Derived::kInputRepresentations.size());
      for (int i = 0; i < static_cast<int>(kInputCount); ++i) {
        Base::CheckInputIs(i, Derived::kInputRepresentations[i]);
      }
    }
  }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    if constexpr (kInputCount != 0) {
      static_assert(std::is_same_v<const InputRepresentations,
                                   decltype(Derived::kInputRepresentations)>);
      static_assert(kInputCount == Derived::kInputRepresentations.size());
      for (int i = 0; i < static_cast<int>(kInputCount); ++i) {
        if (IsTagged(Derived::kInputRepresentations[i])) {
          ValueNode* input_node = this->input(i).node();
          input_node->SetTaggedResultNeedsDecompress();
        }
      }
    }
  }
#endif

 protected:
  using InputRepresentations = detail::ArrayWrapper<kInputCount>;
  static constexpr detail::
      YouNeedToDefineAnInputRepresentationsArrayInYourDerivedClass
          kInputRepresentations = {};

  template <typename... Args>
  explicit FixedInputNodeTMixin(uint64_t bitfield, Args&&... args)
      : NodeTMixin<BaseT, Derived>(bitfield, std::forward<Args>(args)...) {
    DCHECK_EQ(this->NodeBase::input_count(), kInputCount);
  }
};

template <size_t FixedInputCount, class BaseT, class Derived>
class VarargsNodeTMixin : public NodeTMixin<BaseT, Derived> {
 public:
  // Enable concise base access in derived nodes.
  using Base = VarargsNodeTMixin;

  static constexpr size_t kFixedInputCount = FixedInputCount;

  // We need enough inputs to have these fixed inputs plus the maximum arguments
  // to a function call.
  static_assert(Base::kMaxInputs >= kFixedInputCount + Code::kMaxArguments);

  int num_args() const { return Base::input_count() - kFixedInputCount; }

  Input arg(int i) { return Base::input(i + kFixedInputCount); }
  void set_arg(int i, ValueNode* node) {
    Base::set_input(i + kFixedInputCount, node);
  }

  auto args_from_to(int start, int end) {
    DCHECK_GE(start, 0);
    DCHECK_LE(end, num_args());
    return std::views::transform(std::views::iota(start, end),
                                 [&](int i) { return arg(i); });
  }

  auto args() { return args_from_to(0, num_args()); }

  // It assumes all inputs are Tagged, if that's not the case, the Derived class
  // needs to override this method.
  void VerifyInputs() const {
    for (int i = 0; i < Base::input_count(); i++) {
      Base::CheckInputIs(i, ValueRepresentation::kAnyTagged);
    }
  }

#ifdef V8_COMPRESS_POINTERS
  // It assumes all tagged inputs need decompressing, if that's not the case,
  // the Derived class needs to override this method.
  void MarkTaggedInputsAsDecompressing() {
    for (int i = 0; i < Base::input_count(); i++) {
      Base::input(i).node()->SetTaggedResultNeedsDecompress();
    }
  }
#endif

 protected:
  template <typename... Args>
  explicit VarargsNodeTMixin(uint64_t bitfield, Args&&... args)
      : NodeTMixin<BaseT, Derived>(bitfield, std::forward<Args>(args)...) {}
};

#define DEFINE_INPUT_FUNC(name, idx)                          \
  static_assert(idx <= Base::kFixedInputCount);               \
  static constexpr int k##name##Index = idx;                  \
  Input name##Input() { return Base::input(idx); }            \
  ConstInput name##Input() const { return Base::input(idx); } \
  bool Is##name##InputConstant() const {                      \
    return IsConstantNode(Base::input(idx).node()->opcode()); \
  }

#define MACRO_APPLY_1(F, a) F(a, 0)
#define MACRO_APPLY_2(F, a, b) F(a, 0) F(b, 1)
#define MACRO_APPLY_3(F, a, b, c) F(a, 0) F(b, 1) F(c, 2)
#define MACRO_APPLY_4(F, a, b, c, d) F(a, 0) F(b, 1) F(c, 2) F(d, 3)
#define MACRO_APPLY_5(F, a, b, c, d, e) F(a, 0) F(b, 1) F(c, 2) F(d, 3) F(e, 4)

#define GET_MACRO(_1, _2, _3, _4, _5, NAME, ...) NAME
#define SELECT_MACRO(...)                                             \
  GET_MACRO(__VA_ARGS__, MACRO_APPLY_5, MACRO_APPLY_4, MACRO_APPLY_3, \
            MACRO_APPLY_2, MACRO_APPLY_1)

#define DECLARE_INPUTS(...) \
  SELECT_MACRO(__VA_ARGS__)(DEFINE_INPUT_FUNC, __VA_ARGS__)

#define VALUE_REPRESENTATION(x, idx) ValueRepresentation::k##x,

#define DECLARE_INPUT_TYPES(...)                                              \
  static constexpr typename Base::InputRepresentations kInputRepresentations{ \
      SELECT_MACRO(__VA_ARGS__)(VALUE_REPRESENTATION, __VA_ARGS__)};

#define DECLARE_UNOP(Type) \
  DECLARE_INPUTS(Value)    \
  DECLARE_INPUT_TYPES(Type)

#define DECLARE_BINOP(LeftType, RightType) \
  DECLARE_INPUTS(Left, Right)              \
  DECLARE_INPUT_TYPES(LeftType, RightType)

template <class T, class = void>
struct IsFixedInputNode : public std::false_type {};
template <class T>
struct IsFixedInputNode<T, std::void_t<decltype(T::kInputCount)>>
    : public std::true_type {};

template <class Derived>
using NodeT = NodeTMixin<Node, Derived>;

template <class Derived>
using ValueNodeT = NodeTMixin<ValueNode, Derived>;

template <size_t InputCount, class Derived>
using FixedInputNodeT =
    FixedInputNodeTMixin<InputCount, NodeT<Derived>, Derived>;

template <size_t InputCount, class Derived>
using FixedInputValueNodeT =
    FixedInputNodeTMixin<InputCount, ValueNodeT<Derived>, Derived>;

template <size_t FixedInputCount, class Derived>
using VarargsNodeT =
    VarargsNodeTMixin<FixedInputCount, NodeT<Derived>, Derived>;

template <size_t FixedInputCount, class Derived>
using VarargsValueNodeT =
    VarargsNodeTMixin<FixedInputCount, ValueNodeT<Derived>, Derived>;

class Identity : public FixedInputValueNodeT<1, Identity> {
 public:
  static constexpr OpProperties kProperties =
      OpProperties::Pure() |
      OpProperties::ForValueRepresentation(ValueRepresentation::kNone);

  explicit Identity(uint64_t bitfield) : Base(bitfield) {}

  Range range() const { return input_node(0)->GetStaticRange(); }

  void VerifyInputs() const {
    // Identity is valid for all input types.
  }
#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Do not mark inputs as decompressing here, since we don't yet know whether
    // this Phi needs decompression. Instead, let
    // Node::SetTaggedResultNeedsDecompress pass through phis.
  }
#endif
  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
};

class DeadValue : public FixedInputValueNodeT<0, DeadValue> {
 public:
  static constexpr OpProperties kProperties = OpProperties::Pure();

  explicit DeadValue(uint64_t bitfield,
                     ValueRepresentation repr = ValueRepresentation::kAnyTagged)
      : Base(bitfield | OpProperties::ForValueRepresentation(repr)) {}

  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
};

template <class Derived, Operation kOperation>
class UnaryWithEmbeddedFeedbackNode : public FixedInputValueNodeT<1, Derived> {
  using Base = FixedInputValueNodeT<1, Derived>;

 public:
  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_UNOP(AnyTagged)

  compiler::EmbeddedFeedbackSource feedback() const { return feedback_; }

 protected:
  explicit UnaryWithEmbeddedFeedbackNode(
      uint64_t bitfield, const compiler::EmbeddedFeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  const compiler::EmbeddedFeedbackSource feedback_;
};

template <class Derived, Operation kOperation>
class BinaryWithEmbeddedFeedbackNode : public FixedInputValueNodeT<2, Derived> {
  using Base = FixedInputValueNodeT<2, Derived>;

 public:
  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() |
      (IsComparisonOperation(kOperation) ? OpProperties::TaggedPointerValue()
                                         : OpProperties::AnyTaggedValue());
  DECLARE_BINOP(AnyTagged, AnyTagged)

  compiler::EmbeddedFeedbackSource feedback() const { return feedback_; }

 protected:
  explicit BinaryWithEmbeddedFeedbackNode(
      uint64_t bitfield, const compiler::EmbeddedFeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  const compiler::EmbeddedFeedbackSource feedback_;
};

#define DEF_OPERATION_WITH_EMBEDDED_FEEDBACK_NODE(Name, Super, OpName)        \
  class Name : public Super<Name, Operation::k##OpName> {                     \
    using Base = Super<Name, Operation::k##OpName>;                           \
                                                                              \
   public:                                                                    \
    Name(uint64_t bitfield, const compiler::EmbeddedFeedbackSource& feedback) \
        : Base(bitfield, feedback) {}                                         \
    int MaxCallStackArgs() const { return 0; }                                \
    void SetValueLocationConstraints();                                       \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);              \
  };

#define DEF_UNARY_WITH_FEEDBACK_NODE(Name)   \
  DEF_OPERATION_WITH_EMBEDDED_FEEDBACK_NODE( \
      Generic##Name, UnaryWithEmbeddedFeedbackNode, Name)
#define DEF_BINARY_WITH_EMBEDDED_FEEDBACK_NODE(Name) \
  DEF_OPERATION_WITH_EMBEDDED_FEEDBACK_NODE(         \
      Generic##Name, BinaryWithEmbeddedFeedbackNode, Name)

UNARY_OPERATION_LIST(DEF_UNARY_WITH_FEEDBACK_NODE)
ARITHMETIC_OPERATION_LIST(DEF_BINARY_WITH_EMBEDDED_FEEDBACK_NODE)
COMPARISON_OPERATION_LIST(DEF_BINARY_WITH_EMBEDDED_FEEDBACK_NODE)

#undef DEF_UNARY_WITH_FEEDBACK_NODE
#undef DEF_BINARY_WITH_EMBEDDED_FEEDBACK_NODE
#undef DEF_OPERATION_WITH_EMBEDDED_FEEDBACK_NODE

// Number of bits needed to encode an Operation in a node's bitfield.
#define COUNT_OPERATION(Name) +1
inline constexpr int kNumberOfOperations = 0 OPERATION_LIST(COUNT_OPERATION);
#undef COUNT_OPERATION
inline constexpr int kOperationBits = 5;
static_assert(kNumberOfOperations <= (1 << kOperationBits),
              "Operation must fit in kOperationBits");

// Arbitrary-precision BigInt arithmetic. Calls the BigInt*NoThrow builtins and
// eager-deopts on the Smi sentinel they return (signalling BigIntTooBig,
// DivisionByZero, or TerminationRequested), falling back to the interpreter to
// produce the correct result or exception. Inputs are known BigInt.
class BigIntBinaryOperation
    : public FixedInputValueNodeT<2, BigIntBinaryOperation> {
  using Base = FixedInputValueNodeT<2, BigIntBinaryOperation>;

 public:
  explicit BigIntBinaryOperation(uint64_t bitfield, Operation operation)
      : Base(OperationBitField::update(bitfield, operation)) {}

  // Calls the builtin (Call) which allocates the result (CanAllocate). On the
  // Smi sentinel it either eager-deopts (BigIntTooBig / DivisionByZero,
  // EagerDeopt) or, for the Mul/Div/Mod TerminationRequested sentinel, raises
  // TerminateExecution in this frame; the LazyDeopt frame state lets the
  // termination stack walk summarize this frame. The result is a pure function
  // of the inputs, so the node stays idempotent and may be CSE'd.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::EagerDeopt() | OpProperties::LazyDeopt() |
      OpProperties::TaggedPointerValue();

  DECLARE_BINOP(AnyTagged, AnyTagged)

  constexpr Operation operation() const {
    return OperationBitField::decode(bitfield());
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{operation()}; }
  NodeType type() const { return NodeType::kBigInt; }

 private:
  using OperationBitField = NextBitField<Operation, kOperationBits>;
};

// Arbitrary-precision BigInt comparison. Calls the BigInt{Equal,LessThan,
// LessThanOrEqual} builtins, which return a Boolean and cannot throw or deopt.
// Inputs are known BigInt.
class BigIntCompare : public FixedInputValueNodeT<2, BigIntCompare> {
  using Base = FixedInputValueNodeT<2, BigIntCompare>;

 public:
  explicit BigIntCompare(uint64_t bitfield, Operation operation)
      : Base(OperationBitField::update(bitfield, operation)) {}

  // Unlike BigIntBinaryOperation, the comparison builtins return a boolean root
  // (no allocation) and cannot fail (no deopt).
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::TaggedPointerValue();

  DECLARE_BINOP(AnyTagged, AnyTagged)

  constexpr Operation operation() const {
    return OperationBitField::decode(bitfield());
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{operation()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using OperationBitField = NextBitField<Operation, kOperationBits>;
};

// BigInt unary minus. Calls BigIntUnaryMinus, which allocates the negated
// result but cannot overflow (negation does not change the digit length).
// Input is known BigInt.
class BigIntNegate : public FixedInputValueNodeT<1, BigIntNegate> {
  using Base = FixedInputValueNodeT<1, BigIntNegate>;

 public:
  explicit BigIntNegate(uint64_t bitfield) : Base(bitfield) {}

  // Allocates the negated result (CanAllocate) but cannot overflow, so unlike
  // BigIntBinaryOperation it needs no deopt.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::TaggedPointerValue();

  DECLARE_UNOP(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kBigInt; }
};

template <class Derived, Operation kOperation>
class Int32BinaryWithOverflowNode : public FixedInputValueNodeT<2, Derived> {
  using Base = FixedInputValueNodeT<2, Derived>;

 public:
  DECLARE_BINOP(Int32, Int32)

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();

 protected:
  explicit Int32BinaryWithOverflowNode(uint64_t bitfield) : Base(bitfield) {}
};

#define DEF_OPERATION_NODE(Name, Super, OpName)                  \
  class Name : public Super<Name, Operation::k##OpName> {        \
    using Base = Super<Name, Operation::k##OpName>;              \
                                                                 \
   public:                                                       \
    explicit Name(uint64_t bitfield) : Base(bitfield) {}         \
    void SetValueLocationConstraints();                          \
    void GenerateCode(MaglevAssembler*, const ProcessingState&); \
  };

#define DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Name)                            \
  DEF_OPERATION_NODE(Int32##Name##WithOverflow, Int32BinaryWithOverflowNode, \
                     Name)
DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Add)
DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Subtract)
DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Multiply)
DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Divide)
DEF_INT32_BINARY_WITH_OVERFLOW_NODE(Modulus)
#undef DEF_INT32_BINARY_WITH_OVERFLOW_NODE

template <class Derived, Operation kOperation>
class Int32BinaryNode : public FixedInputValueNodeT<2, Derived> {
  using Base = FixedInputValueNodeT<2, Derived>;

 public:
  DECLARE_BINOP(Int32, Int32)
  static constexpr OpProperties kProperties = OpProperties::Int32();

 protected:
  explicit Int32BinaryNode(uint64_t bitfield) : Base(bitfield) {}
};

#define DEF_INT32_BINARY_NODE(Name) \
  DEF_OPERATION_NODE(Int32##Name, Int32BinaryNode, Name)
DEF_INT32_BINARY_NODE(Add)
DEF_INT32_BINARY_NODE(Subtract)
DEF_INT32_BINARY_NODE(Multiply)
DEF_INT32_BINARY_NODE(Divide)
DEF_INT32_BINARY_NODE(Modulus)
DEF_INT32_BINARY_NODE(BitwiseAnd)
DEF_INT32_BINARY_NODE(BitwiseOr)
DEF_INT32_BINARY_NODE(BitwiseXor)
DEF_INT32_BINARY_NODE(ShiftLeft)
DEF_INT32_BINARY_NODE(ShiftRight)
#undef DEF_INT32_BINARY_NODE

class Int32MultiplyOverflownBits
    : public FixedInputValueNodeT<2, Int32MultiplyOverflownBits> {
 public:
  explicit Int32MultiplyOverflownBits(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_BINOP(Int32, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32Min : public FixedInputValueNodeT<2, Int32Min> {
 public:
  explicit Int32Min(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_BINOP(Int32, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32Max : public FixedInputValueNodeT<2, Int32Max> {
 public:
  explicit Int32Max(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_BINOP(Int32, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32BitwiseNot : public FixedInputValueNodeT<1, Int32BitwiseNot> {
 public:
  explicit Int32BitwiseNot(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

template <class Derived, Operation kOperation>
class Int32UnaryWithOverflowNode : public FixedInputValueNodeT<1, Derived> {
  using Base = FixedInputValueNodeT<1, Derived>;
 public:
  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(Int32)

 protected:
  explicit Int32UnaryWithOverflowNode(uint64_t bitfield) : Base(bitfield) {}
};

#define DEF_INT32_UNARY_WITH_OVERFLOW_NODE(Name)                            \
  DEF_OPERATION_NODE(Int32##Name##WithOverflow, Int32UnaryWithOverflowNode, \
                     Name)

DEF_INT32_UNARY_WITH_OVERFLOW_NODE(Negate)
DEF_INT32_UNARY_WITH_OVERFLOW_NODE(Increment)
DEF_INT32_UNARY_WITH_OVERFLOW_NODE(Decrement)
#undef DEF_INT32_UNARY_WITH_OVERFLOW_NODE

template <class Derived, Operation kOperation>
class Int32Unary : public FixedInputValueNodeT<1, Derived> {
  using Base = FixedInputValueNodeT<1, Derived>;

 public:
  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Int32)

 protected:
  explicit Int32Unary(uint64_t bitfield) : Base(bitfield) {}
};

#define DEF_INT32_NODE(Name) DEF_OPERATION_NODE(Int32##Name, Int32Unary, Name)
DEF_INT32_NODE(Increment)
DEF_INT32_NODE(Decrement)
#undef DEF_INT32_NODE

class Int32ShiftRightLogical
    : public FixedInputValueNodeT<2, Int32ShiftRightLogical> {
 public:
  explicit Int32ShiftRightLogical(uint64_t bitfield) : Base(bitfield) {}

  // Unlike the other Int32 nodes, logical right shift returns a Uint32.
  static constexpr OpProperties kProperties = OpProperties::Uint32();
  DECLARE_BINOP(Int32, Int32)

  V8_EXPORT_PRIVATE Range range() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32Compare : public FixedInputValueNodeT<2, Int32Compare> {
 public:
  explicit Int32Compare(uint64_t bitfield, Operation operation)
      : Base(OperationBitField::update(bitfield, operation)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(Int32, Int32)

  constexpr Operation operation() const {
    return OperationBitField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{operation()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using OperationBitField = NextBitField<Operation, kOperationBits>;
};

class Uint32Compare : public FixedInputValueNodeT<2, Uint32Compare> {
 public:
  explicit Uint32Compare(uint64_t bitfield, Operation operation)
      : Base(OperationBitField::update(bitfield, operation)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(Uint32, Uint32)

  constexpr Operation operation() const {
    return OperationBitField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{operation()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using OperationBitField = NextBitField<Operation, kOperationBits>;
};

class Int32ToBoolean : public FixedInputValueNodeT<1, Int32ToBoolean> {
 public:
  explicit Int32ToBoolean(uint64_t bitfield, bool flip)
      : Base(FlipBitField::update(bitfield, flip)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(Int32)

  constexpr bool flip() const { return FlipBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{flip()}; }

 private:
  using FlipBitField = NextBitField<bool, 1>;
};

class IntPtrToBoolean : public FixedInputValueNodeT<1, IntPtrToBoolean> {
 public:
  explicit IntPtrToBoolean(uint64_t bitfield, bool flip)
      : Base(FlipBitField::update(bitfield, flip)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(IntPtr)

  constexpr bool flip() const { return FlipBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{flip()}; }

 private:
  using FlipBitField = NextBitField<bool, 1>;
};

class CheckedSmiIncrement
    : public FixedInputValueNodeT<1, CheckedSmiIncrement> {
 public:
  explicit CheckedSmiIncrement(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::TaggedSignedValue();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckedSmiDecrement
    : public FixedInputValueNodeT<1, CheckedSmiDecrement> {
 public:
  explicit CheckedSmiDecrement(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::TaggedSignedValue();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

template <class Derived, Operation kOperation>
class Float64BinaryNode : public FixedInputValueNodeT<2, Derived> {
  using Base = FixedInputValueNodeT<2, Derived>;

 public:
  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_BINOP(Float64, Float64)

  Range range() const { return range_; }
  void set_range(Range r) { range_ = r; }

 protected:
  explicit Float64BinaryNode(uint64_t bitfield) : Base(bitfield) {}

  // TODO(victorgomes): This could be in the KNA for more use-precision.
  // However, for truncation purposes, since it depends on all uses, it is
  // simpler to store this here.
  Range range_ = Range::All();
};

#define DEF_OPERATION_NODE_WITH_CALL(Name, Super, OpName)        \
  class Name : public Super<Name, Operation::k##OpName> {        \
    using Base = Super<Name, Operation::k##OpName>;              \
                                                                 \
   public:                                                       \
    explicit Name(uint64_t bitfield) : Base(bitfield) {}         \
    int MaxCallStackArgs() const;                                \
    void SetValueLocationConstraints();                          \
    void GenerateCode(MaglevAssembler*, const ProcessingState&); \
  };

template <class Derived, Operation kOperation>
class Float64BinaryNodeWithCall : public FixedInputValueNodeT<2, Derived> {
  using Base = FixedInputValueNodeT<2, Derived>;

 public:
  static constexpr OpProperties kProperties =
      OpProperties::Float64() | OpProperties::Call();
  DECLARE_BINOP(Float64, Float64)

 protected:
  explicit Float64BinaryNodeWithCall(uint64_t bitfield) : Base(bitfield) {}
};

// Many additions can be optimized to Int32 if the result is
// truncated to 32 bits and the intermediate values stay within the "safe
// integer" range (where Float64 can represent integers exactly).
//
// We use Float64SpeculateSafeAdd to represent an addition where
// feedback suggests the result will be a safe integer. This node is
// currently ONLY used to enable Int32 truncations during the truncation pass.
class Float64SpeculateSafeAdd
    : public Float64BinaryNode<Float64SpeculateSafeAdd, Operation::kAdd> {
  using Base = Float64BinaryNode<Float64SpeculateSafeAdd, Operation::kAdd>;

 public:
  static constexpr OpProperties kProperties =
      OpProperties::Float64() | OpProperties::EagerDeopt();

  explicit Float64SpeculateSafeAdd(uint64_t bitfield) : Base(bitfield) {}
  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
};

#define DEF_FLOAT64_BINARY_NODE(Name) \
  DEF_OPERATION_NODE(Float64##Name, Float64BinaryNode, Name)
#define DEF_FLOAT64_BINARY_NODE_WITH_CALL(Name) \
  DEF_OPERATION_NODE_WITH_CALL(Float64##Name, Float64BinaryNodeWithCall, Name)
DEF_FLOAT64_BINARY_NODE(Add)
DEF_FLOAT64_BINARY_NODE(Subtract)
DEF_FLOAT64_BINARY_NODE(Multiply)
DEF_FLOAT64_BINARY_NODE(Divide)
#if defined(V8_TARGET_ARCH_ARM64) || defined(V8_TARGET_ARCH_ARM) || \
    defined(V8_TARGET_ARCH_RISCV64) || defined(V8_TARGET_ARCH_LOONG64)
// On Arm/Arm64/Riscv64/LoongArch64, floating point modulus is implemented with
// a call to a C++ function, while on x64, it's implemented natively without
// call.
DEF_FLOAT64_BINARY_NODE_WITH_CALL(Modulus)
#else
DEF_FLOAT64_BINARY_NODE(Modulus)
#endif
DEF_FLOAT64_BINARY_NODE_WITH_CALL(Exponentiate)
#undef DEF_FLOAT64_BINARY_NODE
#undef DEF_FLOAT64_BINARY_NODE_WITH_CALL

#undef DEF_OPERATION_NODE
#undef DEF_OPERATION_NODE_WITH_CALL

class Float64Compare : public FixedInputValueNodeT<2, Float64Compare> {
 public:
  explicit Float64Compare(uint64_t bitfield, Operation operation)
      : Base(OperationBitField::update(bitfield, operation)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(Float64, Float64)

  constexpr Operation operation() const {
    return OperationBitField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{operation()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using OperationBitField = NextBitField<Operation, kOperationBits>;
};

// https://tc39.es/ecma262/#sec-samevalue restricted to Number inputs: unlike
// Float64Compare, NaN is same-value as itself and +0 is not same-value as -0.
class Float64SameValue : public FixedInputValueNodeT<2, Float64SameValue> {
 public:
  explicit Float64SameValue(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(Float64, Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kBoolean; }
};

class Float64IsNan : public FixedInputValueNodeT<1, Float64IsNan> {
 public:
  explicit Float64IsNan(uint64_t bitfield, bool flip)
      : Base(FlipBitField::update(bitfield, flip)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(Float64)

  constexpr bool flip() const { return FlipBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{flip()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using FlipBitField = NextBitField<bool, 1>;
};

class Float64ToBoolean : public FixedInputValueNodeT<1, Float64ToBoolean> {
 public:
  explicit Float64ToBoolean(uint64_t bitfield, bool flip)
      : Base(FlipBitField::update(bitfield, flip)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(Float64)

  constexpr bool flip() const { return FlipBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{flip()}; }

 private:
  using FlipBitField = NextBitField<bool, 1>;
};

class Float64Negate : public FixedInputValueNodeT<1, Float64Negate> {
 public:
  explicit Float64Negate(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64Min : public FixedInputValueNodeT<2, Float64Min> {
 public:
  explicit Float64Min(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_BINOP(Float64, Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64Max : public FixedInputValueNodeT<2, Float64Max> {
 public:
  explicit Float64Max(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_BINOP(Float64, Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

#define IEEE_754_UNARY_LIST(V) \
  V(MathAcos, acos, Acos)      \
  V(MathAcosh, acosh, Acosh)   \
  V(MathAsin, asin, Asin)      \
  V(MathAsinh, asinh, Asinh)   \
  V(MathAtan, atan, Atan)      \
  V(MathAtanh, atanh, Atanh)   \
  V(MathCbrt, cbrt, Cbrt)      \
  V(MathCos, cos, Cos)         \
  V(MathCosh, cosh, Cosh)      \
  V(MathExp, exp, Exp)         \
  V(MathExpm1, expm1, Expm1)   \
  V(MathLog, log, Log)         \
  V(MathLog1p, log1p, Log1p)   \
  V(MathLog10, log10, Log10)   \
  V(MathLog2, log2, Log2)      \
  V(MathSin, sin, Sin)         \
  V(MathSinh, sinh, Sinh)      \
  V(MathTan, tan, Tan)         \
  V(MathTanh, tanh, Tanh)
class Float64Ieee754Unary
    : public FixedInputValueNodeT<1, Float64Ieee754Unary> {
 public:
  enum class Ieee754Function : uint8_t {
#define DECL_ENUM(MathName, ExtName, EnumName) k##EnumName,
    IEEE_754_UNARY_LIST(DECL_ENUM)
#undef DECL_ENUM
  };
  explicit Float64Ieee754Unary(uint64_t bitfield, Ieee754Function ieee_function)
      : Base(bitfield), ieee_function_(ieee_function) {}

  static constexpr OpProperties kProperties =
      OpProperties::Float64() | OpProperties::Call();
  DECLARE_UNOP(Float64)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{ieee_function_}; }

  Ieee754Function ieee_function() const { return ieee_function_; }
  ExternalReference ieee_function_ref() const;

 private:
  Ieee754Function ieee_function_;
};

#define IEEE_754_BINARY_LIST(V) \
  V(MathAtan2, atan2, Atan2)    \
  V(MathPow, pow, Power)

class Float64Ieee754Binary
    : public FixedInputValueNodeT<2, Float64Ieee754Binary> {
 public:
  enum class Ieee754Function : uint8_t {
#define DECL_ENUM(MathName, ExtName, EnumName) k##EnumName,
    IEEE_754_BINARY_LIST(DECL_ENUM)
#undef DECL_ENUM
  };
  explicit Float64Ieee754Binary(uint64_t bitfield,
                                Ieee754Function ieee_function)
      : Base(bitfield), ieee_function_(ieee_function) {}

  static constexpr OpProperties kProperties =
      OpProperties::Float64() | OpProperties::Call();
  DECLARE_BINOP(Float64, Float64)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{ieee_function_}; }

  Ieee754Function ieee_function() const { return ieee_function_; }
  ExternalReference ieee_function_ref() const;

 private:
  Ieee754Function ieee_function_;
};

class Float64Sqrt : public FixedInputValueNodeT<1, Float64Sqrt> {
 public:
  explicit Float64Sqrt(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;
};

class CheckInt32IsSmi : public FixedInputNodeT<1, CheckInt32IsSmi> {
 public:
  explicit CheckInt32IsSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckUint32IsSmi : public FixedInputNodeT<1, CheckUint32IsSmi> {
 public:
  explicit CheckUint32IsSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(Uint32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckIntPtrIsSmi : public FixedInputNodeT<1, CheckIntPtrIsSmi> {
 public:
  explicit CheckIntPtrIsSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(IntPtr)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckFloat64IsSmi : public FixedInputNodeT<1, CheckFloat64IsSmi> {
 public:
  explicit CheckFloat64IsSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckHoleyFloat64IsSmi
    : public FixedInputNodeT<1, CheckHoleyFloat64IsSmi> {
 public:
  explicit CheckHoleyFloat64IsSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32Constant : public FixedInputValueNodeT<0, Int32Constant> {
 public:
  using OutputRegister = Register;

  explicit Int32Constant(uint64_t bitfield, int32_t value)
      : Base(bitfield), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();

  int32_t value() const { return value_; }
  Range range() const { return Range(value_); }

  bool ToBoolean(LocalIsolate* local_isolate) const { return value_ != 0; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const int32_t value_;
};

class Uint32Constant : public FixedInputValueNodeT<0, Uint32Constant> {
 public:
  using OutputRegister = Register;

  explicit Uint32Constant(uint64_t bitfield, uint32_t value)
      : Base(bitfield), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::Uint32();

  uint32_t value() const { return value_; }
  Range range() const { return Range(value_); }

  bool ToBoolean(LocalIsolate* local_isolate) const { return value_ != 0; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const uint32_t value_;
};

class IntPtrConstant : public FixedInputValueNodeT<0, IntPtrConstant> {
 public:
  using OutputRegister = Register;

  explicit IntPtrConstant(uint64_t bitfield, intptr_t value)
      : Base(bitfield), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::IntPtr();

  intptr_t value() const { return value_; }
  Range range() const { return Range(value_); }

  bool ToBoolean(LocalIsolate* local_isolate) const { return value_ != 0; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const intptr_t value_;
};

class Float64Constant : public FixedInputValueNodeT<0, Float64Constant> {
 public:
  using OutputRegister = DoubleRegister;

  explicit Float64Constant(uint64_t bitfield, Float64 value)
      : Base(bitfield), value_(value) {}

  explicit Float64Constant(uint64_t bitfield, uint64_t bitpattern)
      : Base(bitfield), value_(Float64::FromBits(bitpattern)) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();

  Float64 value() const { return value_; }

  Range range() const {
    double scalar = value_.get_scalar();
    if (!IsSafeInteger(scalar)) return Range::All();
    return Range(scalar);
  }

  bool ToBoolean(LocalIsolate* local_isolate) const {
    return value_.get_scalar() != 0.0 && !value_.is_nan();
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const Float64 value_;
};

class HoleyFloat64Constant
    : public FixedInputValueNodeT<0, HoleyFloat64Constant> {
 public:
  using OutputRegister = DoubleRegister;

  explicit HoleyFloat64Constant(uint64_t bitfield, Float64 value)
      : Base(bitfield), value_(value) {}

  explicit HoleyFloat64Constant(uint64_t bitfield, uint64_t bitpattern)
      : Base(bitfield), value_(Float64::FromBits(bitpattern)) {}

  static constexpr OpProperties kProperties = OpProperties::HoleyFloat64();

  Float64 value() const { return value_; }

  bool ToBoolean(LocalIsolate* local_isolate) const {
    return value_.get_scalar() != 0.0 && !value_.is_nan();
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const Float64 value_;
};

class Int32ToUint8Clamped
    : public FixedInputValueNodeT<1, Int32ToUint8Clamped> {
 public:
  explicit Int32ToUint8Clamped(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Uint32ToUint8Clamped
    : public FixedInputValueNodeT<1, Uint32ToUint8Clamped> {
 public:
  explicit Uint32ToUint8Clamped(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Uint32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64ToUint8Clamped
    : public FixedInputValueNodeT<1, Float64ToUint8Clamped> {
 public:
  explicit Float64ToUint8Clamped(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckedNumberOrOddballToUint8Clamped
    : public FixedInputValueNodeT<1, CheckedNumberOrOddballToUint8Clamped> {
 public:
  explicit CheckedNumberOrOddballToUint8Clamped(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32AbsWithOverflow
    : public FixedInputValueNodeT<1, Int32AbsWithOverflow> {
 public:
  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(Int32)

  explicit Int32AbsWithOverflow(uint64_t bitfield) : Base(bitfield) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64Abs : public FixedInputValueNodeT<1, Float64Abs> {
 public:
  explicit Float64Abs(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Int32CountLeadingZeros
    : public FixedInputValueNodeT<1, Int32CountLeadingZeros> {
 public:
  explicit Int32CountLeadingZeros(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class TaggedCountLeadingZeros
    : public FixedInputValueNodeT<1, TaggedCountLeadingZeros> {
 public:
  explicit TaggedCountLeadingZeros(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64CountLeadingZeros
    : public FixedInputValueNodeT<1, Float64CountLeadingZeros> {
 public:
  static Builtin continuation() { return Builtin::kMathClz32Continuation; }

  explicit Float64CountLeadingZeros(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Float64RoundToFloat32
    : public FixedInputValueNodeT<1, Float64RoundToFloat32> {
 public:
  explicit Float64RoundToFloat32(uint64_t bitfield) : Base(bitfield) {}

  static constexpr Opcode kOpcode = Opcode::kFloat64RoundToFloat32;
  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const {}
};

class Float64Round : public FixedInputValueNodeT<1, Float64Round> {
 public:
  enum class Kind { kFloor, kCeil, kNearest, kTrunc };

  static Builtin continuation(Kind kind) {
    switch (kind) {
      case Kind::kCeil:
        return Builtin::kMathCeilContinuation;
      case Kind::kFloor:
        return Builtin::kMathFloorContinuation;
      case Kind::kNearest:
        return Builtin::kMathRoundContinuation;
      case Kind::kTrunc:
        return Builtin::kMathTrunc;
    }
    UNREACHABLE();
  }

  Float64Round(uint64_t bitfield, Kind kind) : Base(bitfield), kind_(kind) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(Float64)

  Kind kind() const { return kind_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{kind_}; }

 private:
  Kind kind_;
};

#define DONT_DECOMPRESS_INPUTS \
  void MarkTaggedInputsAsDecompressing() {}

#define DEFINE_CONVERSION(name, from_repr, properties, node_type, ...) \
  class name : public FixedInputValueNodeT<1, name> {                  \
   public:                                                             \
    explicit name(uint64_t bitfield) : Base(bitfield) {}               \
                                                                       \
    static constexpr OpProperties kProperties =                        \
        properties | OpProperties::ConversionNode();                   \
    DECLARE_INPUTS(Value)                                              \
    DECLARE_INPUT_TYPES(from_repr)                                     \
    constexpr NodeType type() const { return NodeType::k##node_type; } \
    __VA_ARGS__                                                        \
                                                                       \
    int MaxCallStackArgs() const { return 0; }                         \
    void SetValueLocationConstraints();                                \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);       \
  };

#define DEFINE_TO_TAGGED(name, from_repr, to_repr, node_type) \
  DEFINE_CONVERSION(name, from_repr,                          \
                    OpProperties::CanAllocate() |             \
                        OpProperties::DeferredCall() |        \
                        OpProperties::to_repr(),              \
                    node_type)

#define DEFINE_PURE_CONV(name, from_repr, to_repr, node_type, ...)        \
  DEFINE_CONVERSION(name, from_repr, OpProperties ::to_repr(), node_type, \
                    __VA_ARGS__)

#define DEFINE_CHECKED_CONV(name, from_repr, to_repr, node_type, ...)      \
  DEFINE_CONVERSION(name, from_repr,                                       \
                    OpProperties ::to_repr() | OpProperties::EagerDeopt(), \
                    node_type, __VA_ARGS__)

// (NodeName, FromRepr, ToRepr, NodeType)
DEFINE_PURE_CONV(ChangeInt32ToFloat64, Int32, Float64, Number)
DEFINE_PURE_CONV(ChangeInt32ToHoleyFloat64, Int32, HoleyFloat64, Number)
DEFINE_PURE_CONV(ChangeIntPtrToFloat64, IntPtr, Float64, Number)
DEFINE_PURE_CONV(ChangeUint32ToFloat64, Uint32, Float64, Number)
DEFINE_PURE_CONV(ChangeUint32ToHoleyFloat64, Uint32, HoleyFloat64, Number)
DEFINE_PURE_CONV(ChangeFloat64ToHoleyFloat64, Float64, HoleyFloat64, Number)
DEFINE_PURE_CONV(UnsafeFloat64ToInt32, Float64, Int32, Number)
DEFINE_PURE_CONV(UnsafeHoleyFloat64ToInt32, HoleyFloat64, Int32, Number)
DEFINE_PURE_CONV(UnsafeInt32ToUint32, Int32, Uint32, Number,
                 Range range() const;)
DEFINE_PURE_CONV(UnsafeUint32ToInt32, Uint32, Int32, Number,
                 Range range() const;)
DEFINE_PURE_CONV(UnsafeSmiTagInt32, Int32, TaggedSignedValue, Smi)
DEFINE_PURE_CONV(UnsafeSmiTagFloat64, Float64, TaggedSignedValue, Smi)
DEFINE_PURE_CONV(UnsafeSmiTagHoleyFloat64, HoleyFloat64, TaggedSignedValue, Smi)
DEFINE_PURE_CONV(UnsafeSmiTagIntPtr, IntPtr, TaggedSignedValue, Smi)
DEFINE_PURE_CONV(UnsafeSmiTagUint32, Uint32, TaggedSignedValue, Smi)
DEFINE_PURE_CONV(UnsafeSmiUntag, AnyTagged, Int32, Smi, DONT_DECOMPRESS_INPUTS)
DEFINE_PURE_CONV(UnsafeNumberToFloat64, AnyTagged, Float64, Number)

DEFINE_CHECKED_CONV(CheckedFloat64ToInt32, Float64, Int32, Number)
DEFINE_CHECKED_CONV(CheckedFloat64ToUint32, Float64, Uint32, Number)
DEFINE_CHECKED_CONV(CheckedHoleyFloat64ToInt32, HoleyFloat64, Int32, Number)
DEFINE_CHECKED_CONV(CheckedHoleyFloat64ToUint32, HoleyFloat64, Uint32, Number)
DEFINE_CHECKED_CONV(CheckedFloat64ToSmiSizedInt32, Float64, Int32, Smi)
DEFINE_CHECKED_CONV(CheckedHoleyFloat64ToSmiSizedInt32, HoleyFloat64, Int32,
                    Smi)
DEFINE_CHECKED_CONV(CheckedHoleyFloat64ToFloat64, HoleyFloat64, Float64, Number)
DEFINE_CHECKED_CONV(CheckedInt32ToUint32, Int32, Uint32, Number)
DEFINE_CHECKED_CONV(CheckedIntPtrToInt32, IntPtr, Int32, Number)
DEFINE_CHECKED_CONV(CheckedIntPtrToUint32, IntPtr, Uint32, Number)
DEFINE_CHECKED_CONV(CheckedNumberToInt32, AnyTagged, Int32, Number)
DEFINE_CHECKED_CONV(CheckedNumberToFloat64, AnyTagged, Float64, Number)
DEFINE_CHECKED_CONV(CheckedSmiTagFloat64, Float64, TaggedSignedValue, Smi)
DEFINE_CHECKED_CONV(CheckedSmiTagHoleyFloat64, HoleyFloat64, TaggedSignedValue,
                    Smi)
DEFINE_CHECKED_CONV(CheckedSmiTagInt32, Int32, TaggedSignedValue, Smi)
DEFINE_CHECKED_CONV(CheckedSmiTagIntPtr, IntPtr, TaggedSignedValue, Smi)
DEFINE_CHECKED_CONV(CheckedSmiTagUint32, Uint32, TaggedSignedValue, Smi)
DEFINE_CHECKED_CONV(CheckedSmiUntag, AnyTagged, Int32, Smi,
                    DONT_DECOMPRESS_INPUTS)
DEFINE_CHECKED_CONV(CheckedUint32ToInt32, Uint32, Int32, Number)

// TODO(victorgomes): Shouldn't these actually be prefixed by Change?
DEFINE_TO_TAGGED(IntPtrToNumber, IntPtr, AnyTaggedValue, Number)
DEFINE_TO_TAGGED(Uint32ToNumber, Uint32, AnyTaggedValue, Number)

// TODO(victorgomes): Shouldn't Float64ToTagged actually be called
// Float64ToNumber?
DEFINE_TO_TAGGED(Float64ToTagged, Float64, AnyTaggedValue, Number)
DEFINE_TO_TAGGED(HoleyFloat64ToTagged, HoleyFloat64, AnyTaggedValue,
                 NumberOrOddball)
DEFINE_TO_TAGGED(Int32ToNumber, Int32, AnyTaggedValue, Number)
DEFINE_TO_TAGGED(Float64ToHeapNumber, Float64, TaggedPointerValue, HeapNumber)
DEFINE_TO_TAGGED(HoleyFloat64ToHeapNumberOrUndefined, HoleyFloat64,
                 TaggedPointerValue, NumberOrUndefined)
DEFINE_TO_TAGGED(Int32ToHeapNumber, Int32, TaggedPointerValue, HeapNumber)

// CheckedSmiSizedInt32 is a check disguised as a conversion node so we can use
// it to override untagging conversions.
// TODO(olivf): Support overriding bigger with smaller instruction so we can use
// CheckInt32IsSmi instead.
DEFINE_CHECKED_CONV(CheckedSmiSizedInt32, Int32, Int32, Smi)

#undef DONT_DECOMPRESS_INPUTS
#undef DEFINE_PURE_CONV
#undef DEFINE_CHECKED_CONV
#undef DEFINE_TO_TAGGED
#undef DEFINE_CONVERSION

#define DEFINE_TRUNCATE_NODE(name, from_repr, properties)        \
  class name : public FixedInputValueNodeT<1, name> {            \
   public:                                                       \
    explicit name(uint64_t bitfield) : Base(bitfield) {}         \
                                                                 \
    static constexpr OpProperties kProperties = properties;      \
    DECLARE_INPUTS(Value)                                        \
    DECLARE_INPUT_TYPES(from_repr)                               \
                                                                 \
    void SetValueLocationConstraints();                          \
    void GenerateCode(MaglevAssembler*, const ProcessingState&); \
  };

DEFINE_TRUNCATE_NODE(TruncateFloat64ToInt32, Float64, OpProperties::Int32())
DEFINE_TRUNCATE_NODE(TruncateHoleyFloat64ToInt32, HoleyFloat64,
                     OpProperties::Int32())
#undef DEFINE_TRUNCATE_NODE

// Not a conversion node: reinterprets Uint32 > INT32_MAX as negative Int32.
class BitcastUint32ToInt32
    : public FixedInputValueNodeT<1, BitcastUint32ToInt32> {
 public:
  explicit BitcastUint32ToInt32(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();
  static_assert(!kProperties.is_conversion());
  DECLARE_UNOP(Uint32)

  Range range() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Not a conversion node: reinterprets negative Int32 inputs as Uint32.
class BitcastInt32ToUint32
    : public FixedInputValueNodeT<1, BitcastInt32ToUint32> {
 public:
  explicit BitcastInt32ToUint32(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Uint32();
  static_assert(!kProperties.is_conversion());
  DECLARE_UNOP(Int32)

  Range range() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckedNumberOrOddballToFloat64
    : public FixedInputValueNodeT<1, CheckedNumberOrOddballToFloat64> {
 public:
  explicit CheckedNumberOrOddballToFloat64(uint64_t bitfield,
                                           NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK(NodeTypeIs(NodeType::kNumber, assumed_input_type));
    // CheckedNumberToFloat64 should be used instead for kNumber.
    DCHECK(!NodeTypeIs(assumed_input_type, NodeType::kNumber));
  }

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Float64();
  DECLARE_UNOP(AnyTagged)

  // Not a conversion node since it is not reversible.
  static_assert(!kProperties.is_conversion());

  NodeType assumed_input_type() const { return assumed_input_type_; }
  DeoptimizeReason deoptimize_reason() const {
    return NodeTypeIs(assumed_input_type(), NodeType::kNumberOrBoolean)
               ? DeoptimizeReason::kNotANumberOrBoolean
               : DeoptimizeReason::kNotANumberOrOddball;
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

class CheckedNumberOrOddballToHoleyFloat64
    : public FixedInputValueNodeT<1, CheckedNumberOrOddballToHoleyFloat64> {
 public:
  explicit CheckedNumberOrOddballToHoleyFloat64(uint64_t bitfield,
                                                NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK(NodeTypeIs(NodeType::kNumber, assumed_input_type));
    // CheckedNumberToFloat64 should be used instead for kNumber.
    DCHECK(!NodeTypeIs(assumed_input_type, NodeType::kNumber));
  }

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::HoleyFloat64();
  DECLARE_UNOP(AnyTagged)

  NodeType assumed_input_type() const { return assumed_input_type_; }

  DeoptimizeReason deoptimize_reason() const {
    if (NodeTypeIs(assumed_input_type(), NodeType::kNumberOrBoolean)) {
      return DeoptimizeReason::kNotANumberOrBoolean;
    }
    if (NodeTypeIs(assumed_input_type(), NodeType::kNumberOrUndefined)) {
      return DeoptimizeReason::kNotANumberOrUndefined;
    }
    DCHECK(NodeTypeIs(assumed_input_type(), NodeType::kNumberOrOddball));
    return DeoptimizeReason::kNotANumberOrOddball;
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

class UnsafeNumberOrOddballToFloat64
    : public FixedInputValueNodeT<1, UnsafeNumberOrOddballToFloat64> {
 public:
  explicit UnsafeNumberOrOddballToFloat64(uint64_t bitfield,
                                          NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK(NodeTypeIs(NodeType::kNumber, assumed_input_type));
    // UnsafeNumberToFloat64 should be used instead for kNumber.
    DCHECK(!NodeTypeIs(assumed_input_type, NodeType::kNumber));
  }

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(AnyTagged)

  // Not a conversion node since it is not reversible.
  static_assert(!kProperties.is_conversion());

  NodeType assumed_input_type() const { return assumed_input_type_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

class UnsafeNumberOrOddballToHoleyFloat64
    : public FixedInputValueNodeT<1, UnsafeNumberOrOddballToHoleyFloat64> {
 public:
  explicit UnsafeNumberOrOddballToHoleyFloat64(uint64_t bitfield,
                                               NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK(NodeTypeIs(NodeType::kNumber, assumed_input_type));
    DCHECK(!NodeTypeIs(assumed_input_type, NodeType::kNumber));
  }

  static constexpr OpProperties kProperties = OpProperties::HoleyFloat64();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType assumed_input_type() const { return assumed_input_type_; }

  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

class UnsafeHoleyFloat64ToFloat64
    : public FixedInputValueNodeT<1, UnsafeHoleyFloat64ToFloat64> {
 public:
  explicit UnsafeHoleyFloat64ToFloat64(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Float64();
  DECLARE_UNOP(HoleyFloat64)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class UnsafeFloat64ToHoleyFloat64
    : public FixedInputValueNodeT<1, UnsafeFloat64ToHoleyFloat64> {
 public:
  explicit UnsafeFloat64ToHoleyFloat64(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::HoleyFloat64();
  DECLARE_UNOP(Float64)

  int MaxCallStackArgs() const { return 0; }
  void VerifyInputs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{}; }
};

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
class HoleyFloat64IsUndefinedOrHole
    : public FixedInputValueNodeT<1, HoleyFloat64IsUndefinedOrHole> {
 public:
  explicit HoleyFloat64IsUndefinedOrHole(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

#else

class HoleyFloat64IsHole : public FixedInputValueNodeT<1, HoleyFloat64IsHole> {
 public:
  explicit HoleyFloat64IsHole(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

#endif  // V8_ENABLE_UNDEFINED_DOUBLE

class TruncateUnsafeNumberOrOddballToInt32
    : public FixedInputValueNodeT<1, TruncateUnsafeNumberOrOddballToInt32> {
 public:
  explicit TruncateUnsafeNumberOrOddballToInt32(uint64_t bitfield,
                                                NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK_NE(assumed_input_type, NodeType::kNumberOrUndefined);
  }

  static constexpr OpProperties kProperties = OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType assumed_input_type() const { return assumed_input_type_; }

  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

// This node checks that the input is a Number and that it is in the SafeInt
// range.
class TruncateCheckedNumberAsSafeIntToInt32
    : public FixedInputValueNodeT<1, TruncateCheckedNumberAsSafeIntToInt32> {
 public:
  explicit TruncateCheckedNumberAsSafeIntToInt32(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void PrintParams(std::ostream&) const {}
};

// This node assumes the input is a Number and only checks that it is in the
// SafeInt range.
class TruncateUnsafeNumberAsSafeIntToInt32
    : public FixedInputValueNodeT<1, TruncateUnsafeNumberAsSafeIntToInt32> {
 public:
  explicit TruncateUnsafeNumberAsSafeIntToInt32(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void PrintParams(std::ostream&) const {}
};

// This node checks that the input is in the SafeInt range.
class TruncateFloat64AsSafeIntToInt32
    : public FixedInputValueNodeT<1, TruncateFloat64AsSafeIntToInt32> {
 public:
  explicit TruncateFloat64AsSafeIntToInt32(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void PrintParams(std::ostream&) const {}
};

class TruncateHoleyFloat64AsSafeIntToInt32
    : public FixedInputValueNodeT<1, TruncateHoleyFloat64AsSafeIntToInt32> {
 public:
  explicit TruncateHoleyFloat64AsSafeIntToInt32(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(HoleyFloat64)

  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void PrintParams(std::ostream&) const {}
};

class TruncateCheckedNumberOrOddballToInt32
    : public FixedInputValueNodeT<1, TruncateCheckedNumberOrOddballToInt32> {
 public:
  explicit TruncateCheckedNumberOrOddballToInt32(uint64_t bitfield,
                                                 NodeType assumed_input_type)
      : Base(bitfield), assumed_input_type_(assumed_input_type) {
    DCHECK(NodeTypeIs(assumed_input_type, NodeType::kNumberOrOddball));
    DCHECK_NE(assumed_input_type, NodeType::kNumberOrUndefined);
  }

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType assumed_input_type() const { return assumed_input_type_; }

  auto options() const { return std::tuple{assumed_input_type()}; }

 private:
  const NodeType assumed_input_type_;
};

class LogicalNot : public FixedInputValueNodeT<1, LogicalNot> {
 public:
  explicit LogicalNot(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)
  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class SetPendingMessage : public FixedInputValueNodeT<1, SetPendingMessage> {
 public:
  explicit SetPendingMessage(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::CanRead() |
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

enum class CheckType { kCheckHeapObject, kOmitHeapObjectCheck };

std::ostream& operator<<(std::ostream& os, CheckType check_type);

class ToBoolean : public FixedInputValueNodeT<1, ToBoolean> {
 public:
  explicit ToBoolean(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }
  NodeType type() const { return NodeType::kBoolean; }

  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class ToBooleanLogicalNot
    : public FixedInputValueNodeT<1, ToBooleanLogicalNot> {
 public:
  explicit ToBooleanLogicalNot(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }
  NodeType type() const { return NodeType::kBoolean; }

  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

// With StringEqualInputs::kStringsOrOddballs StringEqual allows non-string
// objects which are then compared with pointer equality (they will never be
// equal to a String and they're equal to each other if the pointers are equal).
enum class StringEqualInputMode { kOnlyStrings, kStringsOrOddballs };
std::ostream& operator<<(std::ostream& os, const StringEqualInputMode cond);
class StringEqual : public FixedInputValueNodeT<2, StringEqual> {
 public:
  explicit StringEqual(uint64_t bitfield, StringEqualInputMode input_mode)
      : Base(bitfield), input_mode_(input_mode) {}
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::LazyDeopt() |
      OpProperties::CanAllocate() | OpProperties::TaggedPointerValue();
  DECLARE_BINOP(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  StringEqualInputMode input_mode() const { return input_mode_; }
  auto options() const { return std::tuple(input_mode_); }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  StringEqualInputMode input_mode_;
};

class TaggedEqual : public FixedInputValueNodeT<2, TaggedEqual> {
 public:
  explicit TaggedEqual(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(AnyTagged, AnyTagged)
  NodeType type() const { return NodeType::kBoolean; }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to compare reference equality.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class TaggedNotEqual : public FixedInputValueNodeT<2, TaggedNotEqual> {
 public:
  explicit TaggedNotEqual(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(AnyTagged, AnyTagged)
  NodeType type() const { return NodeType::kBoolean; }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to compare reference equality.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class TestInstanceOf : public FixedInputValueNodeT<3, TestInstanceOf> {
 public:
  explicit TestInstanceOf(uint64_t bitfield,
                          const compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  // The implementation currently calls runtime.
  // Eager deopt frame is attached, since MaglevGraphOptimizer can reduce this
  // node, and the reduction emits map checks, which can eager deopt.
  // Unlike generic call nodes like CallBuiltin where attaching eager deopt
  // frames would be too heavyweight (and are instead handled via
  // MaglevReducer::CanEagerDeopt), TestInstanceOf is a dedicated opcode where
  // attaching the frame is cheap and preserves speculative reductions in the
  // optimizer.
  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::JSCall() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Object, Callable)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  const compiler::FeedbackSource& feedback() const { return feedback_; }
  NodeType type() const { return NodeType::kBoolean; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class TestUndetectable : public FixedInputValueNodeT<1, TestUndetectable> {
 public:
  explicit TestUndetectable(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }
  NodeType type() const { return NodeType::kBoolean; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class TestTypeOf : public FixedInputValueNodeT<1, TestTypeOf> {
 public:
  explicit TestTypeOf(uint64_t bitfield,
                      interpreter::TestTypeOfFlags::LiteralFlag literal)
      : Base(bitfield), literal_(literal) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{literal_}; }
  NodeType type() const { return NodeType::kBoolean; }

  interpreter::TestTypeOfFlags::LiteralFlag literal() const { return literal_; }

 private:
  interpreter::TestTypeOfFlags::LiteralFlag literal_;
};

class ToName : public FixedInputValueNodeT<2, ToName> {
 public:
  explicit ToName(uint64_t bitfield) : Base(bitfield) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kName; }
};

class ToNumberOrNumeric : public FixedInputValueNodeT<1, ToNumberOrNumeric> {
 public:
  explicit ToNumberOrNumeric(uint64_t bitfield, Object::Conversion mode)
      : Base(bitfield), mode_(mode) {}

  static constexpr OpProperties kProperties =
      OpProperties::DeferredCall() | OpProperties::CanCallUserCode();
  DECLARE_UNOP(AnyTagged)

  Object::Conversion mode() const { return mode_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const {
    if (mode() == Object::Conversion::kToNumber) {
      return NodeType::kNumber;
    }
    // TODO(verwaest): Check what we need here.
    return NodeType::kUnknown;
  }

 private:
  const Object::Conversion mode_;
};

class DeleteProperty : public FixedInputValueNodeT<3, DeleteProperty> {
 public:
  explicit DeleteProperty(uint64_t bitfield, LanguageMode mode)
      : Base(bitfield), mode_(mode) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Object, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  LanguageMode mode() const { return mode_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const LanguageMode mode_;
};

class GeneratorStore : public VarargsNodeT<2, GeneratorStore> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  GeneratorStore(uint64_t bitfield, ValueNode* context, ValueNode* generator,
                 int suspend_id)
      : Base(bitfield), suspend_id_(suspend_id) {
    set_input(kContextIndex, context);
    set_input(kGeneratorIndex, generator);
  }

  static constexpr OpProperties kProperties = OpProperties::DeferredCall() |
                                              OpProperties::CanRead() |
                                              OpProperties::CanWrite();
  DECLARE_INPUTS(Context, Generator)

  int suspend_id() const { return suspend_id_; }
  // False if the context input is optimized out, which means the context is
  // known to already be in the generator's context_ field.
  bool store_context() const;

  int num_parameters_and_registers() const { return num_args(); }
  Input parameters_and_registers(int i) { return arg(i); }
  void set_parameters_and_registers(int i, ValueNode* node) {
    set_arg(i, node);
  }

  int MaxCallStackArgs() const;
  void VerifyInputs() const;

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to store.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const int suspend_id_;
};

class ForInPrepare : public FixedInputValueNodeT<2, ForInPrepare> {
 public:
  explicit ForInPrepare(uint64_t bitfield, compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Enumerator)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  compiler::FeedbackSource feedback() const { return feedback_; }

  int ReturnCount() const { return 2; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class ForInNext : public FixedInputValueNodeT<5, ForInNext> {
 public:
  explicit ForInNext(uint64_t bitfield, compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Receiver, CacheArray, CacheType, CacheIndex)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged, AnyTagged)

  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class GetIterator : public FixedInputValueNodeT<2, GetIterator> {
 public:
  explicit GetIterator(uint64_t bitfield, int load_slot, int call_slot,
                       compiler::FeedbackVectorRef feedback)
      : Base(bitfield),
        load_slot_(load_slot),
        call_slot_(call_slot),
        feedback_(feedback.object()) {}

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Receiver)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int load_slot() const { return load_slot_; }
  int call_slot() const { return call_slot_; }
  IndirectHandle<FeedbackVector> feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const int load_slot_;
  const int call_slot_;
  const IndirectHandle<FeedbackVector> feedback_;
};

class GetSecondReturnedValue
    : public FixedInputValueNodeT<0, GetSecondReturnedValue> {
 public:
  // TODO(olivf): This is needed because this instruction accesses the raw
  // register content. We should have tuple values instead such that we can
  // refer to both returned values properly.
  static constexpr OpProperties kProperties = OpProperties::NotIdempotent();
  explicit GetSecondReturnedValue(uint64_t bitfield) : Base(bitfield) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ToObject : public FixedInputValueNodeT<2, ToObject> {
 public:
  explicit ToObject(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kJSReceiver; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class ToString : public FixedInputValueNodeT<2, ToString> {
 public:
  enum ConversionMode { kConvertSymbol, kThrowOnSymbol };
  explicit ToString(uint64_t bitfield, ConversionMode mode)
      : Base(ConversionModeBitField::update(bitfield, mode)) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  ConversionMode mode() const {
    return ConversionModeBitField::decode(bitfield());
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }

 private:
  using ConversionModeBitField = NextBitField<ConversionMode, 1>;
};

// TODO(victorgomes): This should be CallBuiltin, but we know it cannot have
// side effects, so maybe we should have speciall CallBuiltin nodes doesn't have
// the OpProperties::CanCallUserCode().
#define DECLARE_NUMBER_TO_STRING(Name, Type)                              \
  class Name##ToString : public FixedInputValueNodeT<1, Name##ToString> { \
   public:                                                                \
    explicit Name##ToString(uint64_t bitfield) : Base(bitfield) {}        \
                                                                          \
    static constexpr OpProperties kProperties =                           \
        OpProperties::Call() | OpProperties::CanAllocate() |              \
        OpProperties::LazyDeopt() | OpProperties::TaggedPointerValue();   \
    DECLARE_INPUTS(Value)                                                 \
    DECLARE_INPUT_TYPES(Type)                                             \
                                                                          \
    int MaxCallStackArgs() const { return 0; }                            \
    void SetValueLocationConstraints();                                   \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);          \
                                                                          \
    NodeType type() const { return NodeType::kString; }                   \
  };
DECLARE_NUMBER_TO_STRING(Int32, Int32)
DECLARE_NUMBER_TO_STRING(Float64, Float64)
DECLARE_NUMBER_TO_STRING(Smi, AnyTagged)
DECLARE_NUMBER_TO_STRING(Number, AnyTagged)
#undef DECLARE_NUMBER_TO_STRING

class GeneratorRestoreRegister
    : public FixedInputValueNodeT<2, GeneratorRestoreRegister> {
 public:
  explicit GeneratorRestoreRegister(uint64_t bitfield, int index)
      : Base(bitfield), index_(index) {}

  static constexpr OpProperties kProperties = OpProperties::NotIdempotent();
  DECLARE_INPUTS(Array, Stale)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int index() const { return index_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const int index_;
};

class InitialValue : public FixedInputValueNodeT<0, InitialValue> {
 public:
  explicit InitialValue(uint64_t bitfield, interpreter::Register source,
                        NodeType type)
      : Base(bitfield), source_(source), type_(type) {}

  interpreter::Register source() const { return source_; }
  uint32_t stack_slot() const;
  static uint32_t stack_slot(uint32_t register_idx);
  NodeType type() const { return type_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{source(), type()}; }

 private:
  const interpreter::Register source_;
  NodeType type_;
};

class RegisterInput : public FixedInputValueNodeT<0, RegisterInput> {
 public:
  explicit RegisterInput(uint64_t bitfield, Register input)
      : Base(bitfield), input_(input) {
    // RegisterInput is only used for incoming new.target (undefined or a
    // JSReceiver) or a generator object on resume, all of which are
    // HeapObjects.
    DCHECK_EQ(input, kJavaScriptCallNewTargetRegister);
  }

  Register ValueInput() const { return input_; }

  static constexpr OpProperties kProperties =
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const Register input_;
};

class SmiConstant : public FixedInputValueNodeT<0, SmiConstant> {
 public:
  using OutputRegister = Register;

  explicit SmiConstant(uint64_t bitfield, int32_t value)
      : Base(bitfield), value_(Smi::FromInt(value)) {
    DCHECK(Smi::IsValid(value));
  }

  Tagged<Smi> value() const { return value_; }
  NodeType type() const { return NodeType::kSmi; }
  Range range() const { return Range(value_.value()); }

  bool ToBoolean(LocalIsolate* local_isolate) const {
    return value_ != Smi::FromInt(0);
  }

  static constexpr OpProperties kProperties = OpProperties::TaggedSignedValue();
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const Tagged<Smi> value_;
};

class TaggedIndexConstant
    : public FixedInputValueNodeT<0, TaggedIndexConstant> {
 public:
  using OutputRegister = Register;

  explicit TaggedIndexConstant(uint64_t bitfield, int value)
      : Base(bitfield), value_(TaggedIndex::FromIntptr(value)) {
    DCHECK(TaggedIndex::IsValid(value));
  }

  Tagged<TaggedIndex> value() const { return value_; }

  bool ToBoolean(LocalIsolate* local_isolate) const { UNREACHABLE(); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const Tagged<TaggedIndex> value_;
};

class HeapConstant : public FixedInputValueNodeT<0, HeapConstant> {
 public:
  using OutputRegister = Register;

  explicit HeapConstant(uint64_t bitfield, compiler::HeapObjectRef object,
                        compiler::JSHeapBroker* broker);

  explicit HeapConstant(uint64_t bitfield, compiler::HeapObjectRef object,
                        NodeType type)
      : Base(bitfield), type_(type), object_(object) {
    DCHECK(!object_.IsAnyHole());
    DCHECK(!object_.IsUndefined());
    DCHECK(!IsEmptyNodeType(type_));
  }

  bool ToBoolean(LocalIsolate* local_isolate) const {
    return Object::BooleanValue(*object_.object(), local_isolate);
  }

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  compiler::HeapObjectRef object() const { return object_; }

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

  compiler::HeapObjectRef ref() const { return object_; }

  NodeType type() const { return type_; }

 private:
  // Snapshotted because strings can be internalized concurrently in place.
  const NodeType type_;
  const compiler::HeapObjectRef object_;
};

class RootConstant : public FixedInputValueNodeT<0, RootConstant> {
 public:
  using OutputRegister = Register;

  explicit RootConstant(uint64_t bitfield, RootIndex index)
      : Base(bitfield), index_(index) {
#ifdef DEBUG
    // Making sure that this is a HeapConstant and not a Smi.
    switch (index) {
#define CASE(type, name, label) case RootIndex::k##label:
      SMI_ROOT_LIST(CASE)
      FATAL(
          "SmiConstant should be used for Smi roots instead of RootConstant.");
#undef CASE
      default:
        break;
    }
#endif
  }

  bool ToBoolean(LocalIsolate* local_isolate) const;
  bool IsAnyHole() const;

  RootIndex index() const { return index_; }

  NodeType type(compiler::JSHeapBroker* broker);

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  Handle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const RootIndex index_;
};

class TrustedConstant : public FixedInputValueNodeT<0, TrustedConstant> {
 public:
  using OutputRegister = Register;

  explicit TrustedConstant(uint64_t bitfield, compiler::HeapObjectRef object,
                           TrustedPointerTag tag)
      : Base(bitfield), object_(object), tag_(tag) {}

  static constexpr OpProperties kProperties = OpProperties::TrustedPointer();

  bool ToBoolean(LocalIsolate* local_isolate) const { UNREACHABLE(); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  compiler::HeapObjectRef object() const { return object_; }
  TrustedPointerTag tag() const { return tag_; }

  void DoLoadToRegister(MaglevAssembler*, OutputRegister) const;
  DirectHandle<Object> DoReify(LocalIsolate* isolate) const;

 private:
  const compiler::HeapObjectRef object_;
  const TrustedPointerTag tag_;
};

class CreateArrayLiteral : public FixedInputValueNodeT<0, CreateArrayLiteral> {
 public:
  explicit CreateArrayLiteral(uint64_t bitfield,
                              compiler::HeapObjectRef constant_elements,
                              const compiler::FeedbackSource& feedback,
                              int flags)
      : Base(bitfield),
        constant_elements_(constant_elements),
        feedback_(feedback),
        flags_(flags) {}

  compiler::HeapObjectRef constant_elements() { return constant_elements_; }
  compiler::FeedbackSource feedback() const { return feedback_; }
  int flags() const { return flags_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanThrow() | OpProperties::LazyDeopt() |
      OpProperties::NotIdempotent() |
      // The runtime call may make prototype maps fast.
      OpProperties::CanWrite() | OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kJSArray; }

 private:
  const compiler::HeapObjectRef constant_elements_;
  const compiler::FeedbackSource feedback_;
  const int flags_;
};

class CreateShallowArrayLiteral
    : public FixedInputValueNodeT<0, CreateShallowArrayLiteral> {
 public:
  explicit CreateShallowArrayLiteral(uint64_t bitfield,
                                     compiler::HeapObjectRef constant_elements,
                                     const compiler::FeedbackSource& feedback,
                                     int flags)
      : Base(bitfield),
        constant_elements_(constant_elements),
        feedback_(feedback),
        flags_(flags) {}

  compiler::HeapObjectRef constant_elements() { return constant_elements_; }
  compiler::FeedbackSource feedback() const { return feedback_; }
  int flags() const { return flags_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::GenericRuntimeOrBuiltinCall() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kJSArray; }

 private:
  const compiler::HeapObjectRef constant_elements_;
  const compiler::FeedbackSource feedback_;
  const int flags_;
};

class CreateObjectLiteral
    : public FixedInputValueNodeT<0, CreateObjectLiteral> {
 public:
  explicit CreateObjectLiteral(
      uint64_t bitfield,
      compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor,
      const compiler::FeedbackSource& feedback, int flags)
      : Base(bitfield),
        boilerplate_descriptor_(boilerplate_descriptor),
        feedback_(feedback),
        flags_(flags) {}

  compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor() {
    return boilerplate_descriptor_;
  }
  compiler::FeedbackSource feedback() const { return feedback_; }
  int flags() const { return flags_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanThrow() | OpProperties::LazyDeopt() |
      OpProperties::NotIdempotent() |
      // The runtime call may make prototype maps fast.
      OpProperties::CanWrite() | OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kJSReceiver; }

 private:
  const compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor_;
  const compiler::FeedbackSource feedback_;
  const int flags_;
};

class CreateShallowObjectLiteral
    : public FixedInputValueNodeT<0, CreateShallowObjectLiteral> {
 public:
  explicit CreateShallowObjectLiteral(
      uint64_t bitfield,
      compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor,
      const compiler::FeedbackSource& feedback, int flags)
      : Base(bitfield),
        boilerplate_descriptor_(boilerplate_descriptor),
        feedback_(feedback),
        flags_(flags) {}

  // TODO(victorgomes): We should not need a boilerplate descriptor in
  // CreateShallowObjectLiteral.
  compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor() {
    return boilerplate_descriptor_;
  }
  compiler::FeedbackSource feedback() const { return feedback_; }
  int flags() const { return flags_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::GenericRuntimeOrBuiltinCall() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kJSReceiver; }

 private:
  const compiler::ObjectBoilerplateDescriptionRef boilerplate_descriptor_;
  const compiler::FeedbackSource feedback_;
  const int flags_;
};

namespace vobj {

// The type of a VirtualObject. Most objects are simply kDefault; but some, such
// as ConsString, require special handling.
enum class ObjectType {
  kDefault,
  kConsString,
  kHeapNumber,
  // TODO(375937549): only needed for TF compatibility.
  kFixedArray,
  kJSFunction,
};

// The type of a VirtualObject field. Extend as needed.
enum class FieldType {
  kNone,
  kTagged,
  // Note: may only be used when V8_ENABLE_SANDBOX is set.
  kTrustedPointer,
  kInt32,
  kUint32,
  kFloat64,
  kHoleyFloat64,
};

enum class FieldConstness {
  kMutable,
  kConstAfterInit,
};

constexpr int FieldSizeOf(FieldType type) {
  switch (type) {
    case FieldType::kTagged:
      return kTaggedSize;
    case FieldType::kTrustedPointer:
      return kTrustedPointerSize;
    case FieldType::kInt32:
    case FieldType::kUint32:
      return kInt32Size;
    case FieldType::kFloat64:
    case FieldType::kHoleyFloat64:
      return kDoubleSize;
    case FieldType::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

// Describes a single field within an object, consisting of the field offset and
// type. For convenience, we also maintain the link to the VirtualObject's
// corresponding slot index.
struct Field {
  constexpr Field(int offset, FieldType type,
                  FieldConstness constness = FieldConstness::kMutable)
      : slot_index(kNoSlotIndex),
        offset(offset),
        type(type),
        constness(constness) {}
  constexpr Field(int slot_index, int offset, FieldType type,
                  FieldConstness constness = FieldConstness::kMutable)
      : slot_index(slot_index),
        offset(offset),
        type(type),
        constness(constness) {}
  static constexpr int kNoSlotIndex = -1;
  int slot_index;
  int offset;
  FieldType type;
  FieldConstness constness;
};

// Describes the layout of an entire object. This can be seen as a set of header
// fields with static offsets, optionally with a set of dynamic body fields
// (e.g. for FixedArray).
class ObjectLayout {
 public:
  explicit constexpr ObjectLayout(
      int header_size, ObjectType object_type,
      base::Vector<const Field> header_fields,
      base::Vector<const int32_t> offset_to_slot_map, FieldType body_field_type)
      : header_size(header_size),
        object_type(object_type),
        header_fields(header_fields),
        body_field_type(body_field_type),
        offset_to_slot_map(offset_to_slot_map) {}

  int header_size;

  ObjectType object_type;

  // Describes all fields that are part of the static object header.
  base::Vector<const Field> header_fields;

  // Some types such as FixedArray have a variable number of body fields
  // following the header.
  FieldType body_field_type = FieldType::kNone;

  int SlotAtOffset(int offset) const {
    SBXCHECK_GE(offset, 0);
    DCHECK_EQ(offset % kInt32Size, 0);
    if (offset < header_size) {
      int32_t slot = offset_to_slot_map[offset / kInt32Size];
      DCHECK_NE(slot, Field::kNoSlotIndex);
      return static_cast<int>(slot);
    }
    int header_slot_count = header_fields.length();
    int offset_to_header = offset - header_size;
    DCHECK_EQ(offset_to_header % FieldSizeOf(body_field_type), 0);
    return header_slot_count + offset_to_header / FieldSizeOf(body_field_type);
  }

 private:
  base::Vector<const int32_t> offset_to_slot_map;
};

namespace detail {

template <typename T, size_t N, typename... Elems, size_t... Is>
constexpr auto ExtendFieldArrayImpl(const std::array<T, N>& arr,
                                    std::index_sequence<Is...>,
                                    Elems&&... new_elems) {
  return std::array<T, N + sizeof...(Elems)>{arr[Is]...,
                                             std::forward<Elems>(new_elems)...};
}

// Extend an existing std::array at compile time.
template <typename T, size_t N, typename... Elems>
constexpr auto ExtendFieldArray(const std::array<T, N>& arr,
                                Elems&&... new_elems) {
  return ExtendFieldArrayImpl(arr, std::make_index_sequence<N>{},
                              std::forward<Elems>(new_elems)...);
}

// Creates an array that maps offsets to slot indices. For all offsets that
// correspond to a field:
//
//  array[offset / kInt32Size] = slot_index;
//
// For all other offsets, the stored value is kNoSlotIndex.
//
// Note that this implementation only works as long as all possible field types
// are at least of size kInt32Size.
static constexpr int kOffsetToSlotMapElementSize = kInt32Size;
template <size_t kHeaderSize, size_t N>
constexpr auto MakeOffsetToSlotMap(const std::array<Field, N>& fields) {
  std::array<int32_t, kHeaderSize / kOffsetToSlotMapElementSize> xs{
      Field::kNoSlotIndex};
  for (const Field& field : fields) {
    xs[field.offset / kOffsetToSlotMapElementSize] = field.slot_index;
  }
  return xs;
}

}  // namespace detail

// Helper macros for Shape class definitions. They are undef'd at the end of
// this file.
#define DEF_SHAPE_FIELD_ENUM(NAME, ...) NAME##_slot,

#define DEF_SHAPE_FIELD_DESC_3(NAME, OFFSET, TYPE) \
  static constexpr vobj::Field NAME##_desc = {NAME##_slot, OFFSET, TYPE};
#define DEF_SHAPE_FIELD_DESC_4(NAME, OFFSET, TYPE, CONSTNESS)            \
  static constexpr vobj::Field NAME##_desc = {NAME##_slot, OFFSET, TYPE, \
                                              CONSTNESS};
#define GET_DEF_SHAPE_FIELD_DESC_MACRO(_1, _2, _3, _4, NAME, ...) NAME
#define DEF_SHAPE_FIELD_DESC(...)                                     \
  GET_DEF_SHAPE_FIELD_DESC_MACRO(__VA_ARGS__, DEF_SHAPE_FIELD_DESC_4, \
                                 DEF_SHAPE_FIELD_DESC_3)(__VA_ARGS__)

#define DEF_SHAPE_FIELD_LIST(NAME, ...) , NAME##_desc

#define DEF_SHAPE_STATIC_ASSERTS(NAME, OFFSET, TYPE, ...)   \
  static_assert(NAME##_slot == NAME##_desc.slot_index);     \
  static_assert(FieldSizeOf(NAME##_desc.type) >=            \
                vobj::detail::kOffsetToSlotMapElementSize); \
  static_assert(IsAligned(NAME##_desc.offset,               \
                          vobj::detail::kOffsetToSlotMapElementSize));

// Note this helper picks up a few things which are assumed to have been
// previously defined, such as kBodyFieldType.
#define DEF_SHAPE(BASE, FIELD_LIST)                               \
  enum HeaderSlots {                                              \
    last_base_header_slot = BASE::last_header_slot,               \
    FIELD_LIST(DEF_SHAPE_FIELD_ENUM) header_slot_count,           \
    last_header_slot = header_slot_count - 1,                     \
  };                                                              \
  FIELD_LIST(DEF_SHAPE_FIELD_DESC)                                \
  static constexpr auto kFields = vobj::detail::ExtendFieldArray( \
      BASE::kFields FIELD_LIST(DEF_SHAPE_FIELD_LIST));            \
  FIELD_LIST(DEF_SHAPE_STATIC_ASSERTS)                            \
  static_assert(kFields.size() == header_slot_count);             \
  static constexpr int kHeaderSize =                              \
      kFields.back().offset + FieldSizeOf(kFields.back().type);   \
  static constexpr auto kOffsetToSlotMap =                        \
      vobj::detail::MakeOffsetToSlotMap<kHeaderSize>(kFields);    \
  static constexpr vobj::ObjectLayout kObjectLayout {             \
    kHeaderSize, kObjectType, base::VectorOf(kFields),            \
        base::VectorOf(kOffsetToSlotMap), kBodyFieldType          \
  }

// This helps DEF_SHAPE handle the initial object hierarchy root.
struct VirtualHeapObjectShapeBase {
  // Subclass slots start at 0.
  enum HeaderSlots { last_header_slot = -1 };
  // No fields defined yet.
  static constexpr std::array<Field, 0> kFields = {};
};

}  // namespace vobj

struct VirtualHeapObjectShape {
  // Default values, override in subclasses if needed.
  // Body slots are any non-header slots, e.g.:
  // * FixedArray elements.
  // * In-object properties.
  static constexpr bool kInstancesHaveStaticSize = true;
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kDefault;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kNone;
#define FIELD_LIST(V) \
  V(map, offsetof(HeapObject, map_), vobj::FieldType::kTagged)
  DEF_SHAPE(vobj::VirtualHeapObjectShapeBase, FIELD_LIST);
#undef FIELD_LIST
};

class VirtualObject;
// To avoid infinite recursion when iterating recursive VirtualObjects, we use
// VirtualObjectAncestors to keep track of already-visited VirtualObjects and to
// avoid revisiting them. It's a simple ad-hoc linked list of VirtualObjects.
// The reasoning behind using a linked-list (rather than say, a
// absl::flat_hash_set) is that:
//    1. The vast majority of VirtualObjects will not be deeply nested, so the
//       linear search of ancestors should be very cheap.
//    2. It's stack-allocated, meaning cheap to create and no need for any heap
//       allocation.
struct VirtualObjectAncestors {
  const VirtualObject* object;
  const VirtualObjectAncestors* parent;
  bool Contains(const VirtualObject* obj) const {
    for (const VirtualObjectAncestors* cur = this; cur; cur = cur->parent) {
      if (cur->object == obj) return true;
    }
    return false;
  }
};

// VirtualObject is a ValueNode only for convenience, it should never be added
// to the Maglev graph.
class VirtualObject : public FixedInputValueNodeT<0, VirtualObject> {
 public:
  explicit VirtualObject(uint64_t bitfield, uint32_t id, Zone* zone,
                         const vobj::ObjectLayout* object_layout,
                         compiler::OptionalMapRef map, uint32_t slot_count);

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void PrintParams(std::ostream&) const;

  constexpr bool has_static_map() const {
    return object_type() != vobj::ObjectType::kConsString;
  }
  compiler::OptionalMapRef map() const {
    // Unlike map_from_slot(), this returns a map for everything else except
    // cons strings.
    DCHECK_EQ(has_static_map(), map_.has_value());
    return map_;
  }
  compiler::MapRef map_from_slot(compiler::JSHeapBroker* broker) const;
  compiler::OptionalMapRef TryGetMapFromSlot(
      compiler::JSHeapBroker* broker) const;

  uint32_t id() const { return id_; }

  size_t size() const {
    if (!has_body_fields()) return header_size();
    int body_fields = slot_count() - header_slot_count();
    return header_size() + body_fields * body_field_size();
  }

  // Unwraps aliases only; post-graph-building passes (e.g. deopt input
  // visitors and serialization) require the exact slot node including
  // conversions.
  ValueNode* get_by_index(uint32_t i) const {
    SBXCHECK_LT(i, slot_count());
    return slots_[i] ? slots_[i]->UnwrapAliases() : nullptr;
  }

  ValueNode* get(uint32_t offset) const {
    uint32_t slot_index = object_layout_->SlotAtOffset(offset);
    ValueNode* value = get_by_index(slot_index);
    return value ? value->Unwrap() : nullptr;
  }

  void set(uint32_t offset, ValueNode* value) {
    set_by_index(object_layout_->SlotAtOffset(offset), value);
  }

  void ClearSlotsAfter(uint32_t last_init_offset, ValueNode* clear_value) {
    int last_init_slot = object_layout_->SlotAtOffset(last_init_offset);
    for (int i = last_init_slot + 1; i < slot_count(); i++) {
      set_by_index(i, clear_value);
    }
  }

  Allocation* allocation() const { return allocation_; }
  void set_allocation(Allocation* allocation) { allocation_ = allocation; }

  // TODO(victorgomes): Unify VirtualObject, FastCreateClosure, and
  // CreateClosure to use a map in Graph.
  struct SpecializationContextData : public ZoneObject {
    SpecializationContextData(
        compiler::OptionalContextRef specialization_context,
        ContextScopeInfo context_scope_info)
        : specialization_context(specialization_context),
          context_scope_info(context_scope_info) {}
    const compiler::OptionalContextRef specialization_context;
    const ContextScopeInfo context_scope_info;
  };

  void set_specialization_context_data(
      const SpecializationContextData* specialization_context_data) {
    DCHECK_EQ(object_type(), vobj::ObjectType::kJSFunction);
    DCHECK_NULL(specialization_context_data_);
    specialization_context_data_ = specialization_context_data;
  }
  const SpecializationContextData* specialization_context_data() const {
    return specialization_context_data_;
  }

  compiler::SharedFunctionInfoRef shared_function_info(
      compiler::JSHeapBroker* broker) const {
    DCHECK_EQ(object_type(), vobj::ObjectType::kJSFunction);
    return get(offsetof(JSFunction, shared_function_info_))
        ->TryGetConstant(broker)
        ->AsSharedFunctionInfo();
  }
  compiler::FeedbackCellRef feedback_cell(
      compiler::JSHeapBroker* broker) const {
    DCHECK_EQ(object_type(), vobj::ObjectType::kJSFunction);
    return get(offsetof(JSFunction, feedback_cell_))
        ->TryGetConstant(broker)
        ->AsFeedbackCell();
  }
  ValueNode* context() const {
    DCHECK_EQ(object_type(), vobj::ObjectType::kJSFunction);
    return get(offsetof(JSFunction, context_));
  }

  const vobj::ObjectLayout* object_layout() const { return object_layout_; }

  enum class ForEachSlotIterationMode {
    kDefault,
    kForDeopt,
  };

  // Returns true iff all callbacks succeeded.
  template <typename Function>
  inline bool ForEachSlot(Function&& callback,
                          ForEachSlotIterationMode mode =
                              ForEachSlotIterationMode::kDefault) const {
    if (mode == ForEachSlotIterationMode::kForDeopt) {
      if (object_type() == vobj::ObjectType::kConsString) {
        // ConsString materialization uses a custom opcode that only cares about
        // these two fields.
        vobj::Field fst = FieldForOffset(offsetof(ConsString, first_));
        if (!callback(slots_[fst.slot_index], fst)) {
          return false;
        }
        vobj::Field snd = FieldForOffset(offsetof(ConsString, second_));
        return callback(slots_[snd.slot_index], snd);
      }
      // TODO(victorgomes): Constrain which objects may contain mutable
      // HeapNumbers. Immutable HeapNumbers can be stored as a literal object
      // instead of traversing their slots.
    }
    for (int i = 0; i < slot_count(); i++) {
      vobj::Field field = FieldForSlot(i);
#if TAGGED_SIZE_8_BYTES
      // To keep the deoptimization data in sync with TF (which represents
      // length/dispatch_handle and padding in a single 8-byte slot), we skip
      // the padding.
      if (mode == ForEachSlotIterationMode::kForDeopt &&
          ((object_type() == vobj::ObjectType::kFixedArray &&
            field.offset == FixedArrayBase::kPaddingOffset) ||
           (object_type() == vobj::ObjectType::kJSFunction &&
            field.offset == JSFunction::kPaddingOffset))) {
        continue;
      }
#endif  // TAGGED_SIZE_8_BYTES
      if (!callback(slots_[i], field)) {
        return false;
      }
    }
    return true;
  }

  template <typename Function>
  inline bool ForEachSlot(
      Function&& callback,
      ForEachSlotIterationMode mode = ForEachSlotIterationMode::kDefault) {
    return static_cast<const VirtualObject*>(this)->ForEachSlot(callback, mode);
  }

  // A runtime input is an input to the virtual object that has runtime
  // footprint, aka, a location.
  template <typename Function>
  inline void ForEachNestedRuntimeInput(
      Function&& f,
      ForEachSlotIterationMode mode = ForEachSlotIterationMode::kDefault,
      const VirtualObjectAncestors* ancestors = nullptr);
  template <typename Function>
  inline void ForEachNestedRuntimeInput(
      Function&& f,
      ForEachSlotIterationMode mode = ForEachSlotIterationMode::kDefault,
      const VirtualObjectAncestors* ancestors = nullptr) const;

  int slot_count() const { return slots_.length(); }

  constexpr vobj::ObjectType object_type() const {
    return object_layout_->object_type;
  }

  int header_slot_count() const {
    return static_cast<int>(object_layout_->header_fields.size());
  }

  bool has_body_fields() const {
    return slot_count() > header_slot_count();
  }

  int header_size() const {
    return object_layout_->header_size;
  }

  int body_field_size() const {
    DCHECK_NE(object_layout_->body_field_type, vobj::FieldType::kNone);
    return FieldSizeOf(object_layout_->body_field_type);
  }

  const vobj::Field FieldForOffset(int offset) const {
    return FieldForSlot(object_layout_->SlotAtOffset(offset));
  }

  vobj::Field FieldForSlot(int i) const {
    DCHECK_LT(i, slot_count());
    if (i < header_slot_count()) {
      vobj::Field f = object_layout_->header_fields[i];
      return f;
    }
    int offset = header_size() + (i - header_slot_count()) * body_field_size();
    return vobj::Field{i, offset, object_layout_->body_field_type};
  }

  static constexpr ValueNode* kUninitializedSlotValue = nullptr;

 private:
  friend class NodeBase;  // For this ctor:
  explicit VirtualObject(uint64_t bitfield, compiler::OptionalMapRef map,
                         int id, const vobj::ObjectLayout* object_layout,
                         uint32_t slot_count, ValueNode** slots)
      : Base(bitfield),
        map_(map),
        id_(id),
        slots_(slots, slot_count),
        object_layout_(object_layout) {
    DCHECK_NOT_NULL(object_layout_);
  }

  void set_by_index(uint32_t i, ValueNode* value) {
    // TODO(jgruber): Indices are commonly passed in from places that read
    // potentially attacker-corrupted heap objects. Either we catch all such
    // usages with CHECKs, or we add one here. Honestly I like neither option
    // that much, but doing so in this chokepoint is safer.
    SBXCHECK_LT(i, slot_count());
    slots_[i] = value;
  }

  // If set, duplicates the map constant stored in slots_.
  // TODO(jgruber): Consider removing this; note removal is slightly
  // inconvenient because we then need the broker any time we want to turn the
  // map ValueNode* into a MapRef. Currently we don't always have it available.
  compiler::OptionalMapRef map_;
  const int id_;
  base::Vector<ValueNode*> slots_;
  const vobj::ObjectLayout* object_layout_;
  const SpecializationContextData* specialization_context_data_ = nullptr;
  mutable Allocation* allocation_ = nullptr;
};

struct VirtualJSReceiverShape : VirtualHeapObjectShape {
#define FIELD_LIST(V)                                              \
  V(properties_or_hash, offsetof(JSReceiver, properties_or_hash_), \
    vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualHeapObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSObjectShape : VirtualJSReceiverShape {
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;
#define FIELD_LIST(V) \
  V(elements, offsetof(JSObject, elements_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSReceiverShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSFunctionWithoutPrototypeShape : VirtualJSObjectShape {
  using T = JSFunction;
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kJSFunction;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;
#if TAGGED_SIZE_8_BYTES
#define OPTIONAL_PADDING(V) \
  V(optional_padding, T::kPaddingOffset, vobj::FieldType::kInt32)
#else
#define OPTIONAL_PADDING(V)
#endif  // TAGGED_SIZE_8_BYTES
#define FIELD_LIST(V)                                                         \
  V(dispatch_handle, offsetof(T, dispatch_handle_), vobj::FieldType::kUint32) \
  OPTIONAL_PADDING(V)                                                         \
  V(shared_function_info, offsetof(T, shared_function_info_),                 \
    vobj::FieldType::kTagged, vobj::FieldConstness::kConstAfterInit)          \
  V(context, offsetof(T, context_), vobj::FieldType::kTagged,                 \
    vobj::FieldConstness::kConstAfterInit)                                    \
  V(feedback_cell, offsetof(T, feedback_cell_), vobj::FieldType::kTagged,     \
    vobj::FieldConstness::kConstAfterInit)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef OPTIONAL_PADDING
#undef FIELD_LIST
  static_assert(kHeaderSize == JSFunctionWithoutPrototype::kHeaderSize);
};

struct VirtualJSFunctionWithPrototypeShape
    : VirtualJSFunctionWithoutPrototypeShape {
  using T = JSFunctionWithPrototype;
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kJSFunction;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;
#define FIELD_LIST(V)                                                 \
  V(prototype_or_initial_map, offsetof(T, prototype_or_initial_map_), \
    vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSFunctionWithoutPrototypeShape, FIELD_LIST);
#undef FIELD_LIST
  static_assert(kHeaderSize == JSFunctionWithPrototype::kHeaderSize);
};

struct VirtualJSArrayShape : VirtualJSObjectShape {
#define FIELD_LIST(V) \
  V(length, offsetof(JSArray, length_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

// We never modify the [[IteratedObject]] of a JSArrayIterator. This is
// different from what the specification says, which is changing the
// [[IteratedObject]] field to undefined when the iteration ends. Keeping it
// constant allows for generating more efficient code, since we don't need to
// re-read the iterated_object inside loops.

struct VirtualJSArrayIteratorShape : VirtualJSObjectShape {
  using T = JSArrayIterator;
#define FIELD_LIST(V)                                                         \
  V(iterated_object, offsetof(T, iterated_object_), vobj::FieldType::kTagged, \
    vobj::FieldConstness::kConstAfterInit)                                    \
  V(next_index, offsetof(T, next_index_), vobj::FieldType::kTagged)           \
  V(kind, offsetof(T, kind_), vobj::FieldType::kTagged,                       \
    vobj::FieldConstness::kConstAfterInit)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSStringIteratorShape : VirtualJSObjectShape {
  using T = JSStringIterator;
#define FIELD_LIST(V)                                       \
  V(string, offsetof(T, string_), vobj::FieldType::kTagged) \
  V(index, offsetof(T, index_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSCollectionIteratorShape : VirtualJSObjectShape {
  using T = JSCollectionIterator;
#define FIELD_LIST(V)                                     \
  V(table, offsetof(T, table_), vobj::FieldType::kTagged) \
  V(index, offsetof(T, index_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSIteratorResultShape : VirtualJSObjectShape {
  using T = JSIteratorResult;
#define FIELD_LIST(V)                                 \
  V(value, T::kValueOffset, vobj::FieldType::kTagged) \
  V(index, T::kDoneOffset, vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSPrimitiveWrapperShape : VirtualJSObjectShape {
  using T = JSPrimitiveWrapper;
#define FIELD_LIST(V) V(value, offsetof(T, value_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSRegExpShape : VirtualJSObjectShape {
  using T = JSRegExp;
#define FIELD_LIST(V)                                         \
  V(data, offsetof(T, data_),                                 \
    V8_ENABLE_SANDBOX_BOOL ? vobj::FieldType::kTrustedPointer \
                           : vobj::FieldType::kTagged)        \
  V(flags, offsetof(T, flags_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSGeneratorObjectShape : VirtualJSObjectShape {
  using T = JSGeneratorObject;
#define FIELD_LIST(V)                                                   \
  V(function, offsetof(T, function_), vobj::FieldType::kTagged)         \
  V(context, offsetof(T, context_), vobj::FieldType::kTagged)           \
  V(receiver, offsetof(T, receiver_), vobj::FieldType::kTagged)         \
  V(input, offsetof(T, input_), vobj::FieldType::kTagged)               \
  V(resume_mode, offsetof(T, resume_mode_), vobj::FieldType::kTagged)   \
  V(continuation, offsetof(T, continuation_), vobj::FieldType::kTagged) \
  V(parameters_and_registers, offsetof(T, parameters_and_registers_),   \
    vobj::FieldType::kTagged)

  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSAsyncGeneratorObjectShape : VirtualJSGeneratorObjectShape {
  using T = JSAsyncGeneratorObject;
#define FIELD_LIST(V)                                     \
  V(queue, offsetof(T, queue_), vobj::FieldType::kTagged) \
  V(is_awaiting, offsetof(T, is_awaiting_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSGeneratorObjectShape, FIELD_LIST);
#undef FIELD_LIST
  static_assert(kHeaderSize == sizeof(T));
};

struct VirtualJSAsyncFunctionObjectShape : VirtualJSObjectShape {
  using T = JSAsyncFunctionObject;
#define FIELD_LIST(V)                                                   \
  V(function, offsetof(T, function_), vobj::FieldType::kTagged)         \
  V(context, offsetof(T, context_), vobj::FieldType::kTagged)           \
  V(receiver, offsetof(T, receiver_), vobj::FieldType::kTagged)         \
  V(input, offsetof(T, input_), vobj::FieldType::kTagged)               \
  V(resume_mode, offsetof(T, resume_mode_), vobj::FieldType::kTagged)   \
  V(continuation, offsetof(T, continuation_), vobj::FieldType::kTagged) \
  V(parameters_and_registers, offsetof(T, parameters_and_registers_),   \
    vobj::FieldType::kTagged)                                           \
  V(promise, offsetof(T, promise_), vobj::FieldType::kTagged)           \
  V(await_resolve_closure, offsetof(T, await_resolve_closure_),         \
    vobj::FieldType::kTagged)                                           \
  V(await_reject_closure, offsetof(T, await_reject_closure_),           \
    vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualJSPromiseObjectShape : VirtualJSObjectShape {
  using T = JSPromise;
#define FIELD_LIST(V)                                 \
  V(reactions_or_result, T::kReactionsOrResultOffset, \
    vobj::FieldType::kTagged)                         \
  V(flags, T::kFlagsOffset, vobj::FieldType::kTagged) \
  DEF_SHAPE(VirtualJSObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualAsyncResumeTaskShape : VirtualHeapObjectShape {
  using T = AsyncResumeTask;
#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
#define FIELD_LIST(V)                                                       \
  V(continuation_preserved_embedder_data,                                   \
    ObjectTraits<Microtask>::kContinuationPreservedEmbedderDataOffset,      \
    vobj::FieldType::kTagged)                                               \
  V(generator, ObjectTraits<T>::kGeneratorOffset, vobj::FieldType::kTagged) \
  V(value, ObjectTraits<T>::kValueOffset, vobj::FieldType::kTagged)         \
  V(kind, ObjectTraits<T>::kKindOffset, vobj::FieldType::kTagged)
#else
#define FIELD_LIST(V)                                                       \
  V(generator, ObjectTraits<T>::kGeneratorOffset, vobj::FieldType::kTagged) \
  V(value, ObjectTraits<T>::kValueOffset, vobj::FieldType::kTagged)         \
  V(kind, ObjectTraits<T>::kKindOffset, vobj::FieldType::kTagged)
#endif
  DEF_SHAPE(VirtualHeapObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualFixedArrayShape : VirtualHeapObjectShape {
  // The instance size is determined by array length, and array elements are
  // tagged.
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kFixedArray;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;
#if TAGGED_SIZE_8_BYTES
#define OPTIONAL_PADDING(V) \
  V(optional_padding, FixedArrayBase::kPaddingOffset, vobj::FieldType::kInt32)
#else
#define OPTIONAL_PADDING(V)
#endif  // TAGGED_SIZE_8_BYTES
#define FIELD_LIST(V)                                               \
  V(length, FixedArrayBase::kLengthOffset, vobj::FieldType::kInt32) \
  OPTIONAL_PADDING(V)
  DEF_SHAPE(VirtualHeapObjectShape, FIELD_LIST);
#undef OPTIONAL_PADDING
#undef FIELD_LIST
};

struct ContextShape : VirtualHeapObjectShape {
  // The instance size is determined by context length, and context elements are
  // tagged.
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;

#define FIELD_LIST(V) \
  V(length, offsetof(Context, length_), vobj::FieldType::kTagged)

  DEF_SHAPE(VirtualHeapObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualSloppyArgumentsElementsShape : VirtualFixedArrayShape {
  using T = SloppyArgumentsElements;
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::FieldType kBodyFieldType = vobj::FieldType::kTagged;
#define FIELD_LIST(V)                                         \
  V(context, offsetof(T, context_), vobj::FieldType::kTagged) \
  V(arguments, offsetof(T, arguments_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualFixedArrayShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualPrimitiveHeapObjectShape : VirtualHeapObjectShape {};

struct VirtualHeapNumberShape : VirtualPrimitiveHeapObjectShape {
  using T = HeapNumber;
  // Special handling needed; instances may be mutable object fields and thus
  // must never be deduplicated in deopt frames.
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kHeapNumber;
#define FIELD_LIST(V) V(value, offsetof(T, value_), vobj::FieldType::kFloat64)
  DEF_SHAPE(VirtualPrimitiveHeapObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualNameShape : VirtualPrimitiveHeapObjectShape {
  using T = Name;
#define FIELD_LIST(V) \
  V(raw_hash_field, offsetof(T, raw_hash_field_), vobj::FieldType::kInt32)
  DEF_SHAPE(VirtualPrimitiveHeapObjectShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualStringShape : VirtualNameShape {
  using T = String;
#define FIELD_LIST(V) V(length, offsetof(T, length_), vobj::FieldType::kInt32)
  DEF_SHAPE(VirtualNameShape, FIELD_LIST);
#undef FIELD_LIST
};

struct VirtualConsStringShape : VirtualNameShape {
  using T = ConsString;
  // Special handling needed; the map may be non-constant, and deopt
  // materialization uses a special path.
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kConsString;
#define FIELD_LIST(V)                                     \
  V(first, offsetof(T, first_), vobj::FieldType::kTagged) \
  V(second, offsetof(T, second_), vobj::FieldType::kTagged)
  DEF_SHAPE(VirtualStringShape, FIELD_LIST);
#undef FIELD_LIST
};

// Shape for FixedDoubleArray backing stores parameterized by whether elements
// may contain hole or undefined NaNs. This depends on the backing store
// contents rather than the array ElementsKind since a packed array can still
// have hole initialized preallocated slack beyond its length.
template <vobj::FieldType kElementFieldType>
struct VirtualFixedDoubleArrayShapeT : VirtualHeapObjectShape {
  static_assert(kElementFieldType == vobj::FieldType::kFloat64 ||
                kElementFieldType == vobj::FieldType::kHoleyFloat64);
  static constexpr bool kInstancesHaveStaticSize = false;
  static constexpr vobj::ObjectType kObjectType = vobj::ObjectType::kFixedArray;
  static constexpr vobj::FieldType kBodyFieldType = kElementFieldType;
#if TAGGED_SIZE_8_BYTES
#define OPTIONAL_PADDING(V) \
  V(optional_padding, FixedArrayBase::kPaddingOffset, vobj::FieldType::kInt32)
#else
#define OPTIONAL_PADDING(V)
#endif  // TAGGED_SIZE_8_BYTES
#define FIELD_LIST(V)                                               \
  V(length, FixedArrayBase::kLengthOffset, vobj::FieldType::kInt32) \
  OPTIONAL_PADDING(V)
  DEF_SHAPE(VirtualHeapObjectShape, FIELD_LIST);
#undef OPTIONAL_PADDING
#undef FIELD_LIST
};

using VirtualFixedDoubleArrayShape =
    VirtualFixedDoubleArrayShapeT<vobj::FieldType::kFloat64>;
using VirtualHoleyFixedDoubleArrayShape =
    VirtualFixedDoubleArrayShapeT<vobj::FieldType::kHoleyFloat64>;

enum class EscapeAnalysisResult {
  kUnknown,
  kElided,
  kEscaped,
};

class Allocation : public FixedInputValueNodeT<0, Allocation> {
 public:
  explicit Allocation(uint64_t bitfield, VirtualObject* object,
                      AllocationType allocation_type = AllocationType::kYoung)
      : Base(AllocationTypeField::update(bitfield, allocation_type)),
        object_(object),
        escape_analysis_result_(EscapeAnalysisResult::kUnknown),
        reservation_size_(static_cast<int>(object->size())),
        bump_size_(static_cast<int>(object->size())) {
    DCHECK_NOT_NULL(object);
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::DeferredCall() |
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  AllocationType allocation_type() const {
    return AllocationTypeField::decode(bitfield());
  }

  NodeType type(compiler::JSHeapBroker* broker) {
    VirtualObject* obj = object();
    if (obj->object_type() == vobj::ObjectType::kConsString) {
      return NodeType::kString;
    }
    DCHECK(obj->has_static_map());
    return StaticTypeForMap(*obj->map(), broker);
  }

  size_t size() const { return object_->size(); }

  VirtualObject* object() const { return object_; }

  int reservation_size() const { return reservation_size_; }
  void set_reservation_size(int size) { reservation_size_ = size; }

  int bump_size() const { return bump_size_; }
  void set_bump_size(int size) { bump_size_ = size; }

  // Prevents TryGetDeoptVirtualObject() from descending into `object_`, so any
  // live deopt frame referencing this allocation marks and materializes it.
  bool forced_escaping() const {
    return ForcedEscapingField::decode(bitfield());
  }
  void ForceEscaping() {
    DCHECK(!HasBeenAnalysed() || HasEscaped());
    set_bitfield(ForcedEscapingField::update(bitfield(), true));
  }
  // Conservative build-time escape bit set by NodeBase::set_input (and cleared
  // by BuildInitializeStore) for MaglevGraphBuilder::IsEscaping; ignored by
  // post-hoc AnyUseMarkingProcessor.
  bool escaped_during_build() const {
    return EscapedDuringBuildField::decode(bitfield());
  }
  void mark_escaped_during_build() {
    set_bitfield(EscapedDuringBuildField::update(bitfield(), true));
  }
  void clear_escaped_during_build() {
    set_bitfield(EscapedDuringBuildField::update(bitfield(), false));
  }

  void SetElided() {
    DCHECK_EQ(escape_analysis_result_, EscapeAnalysisResult::kUnknown);
    escape_analysis_result_ = EscapeAnalysisResult::kElided;
  }
  void SetEscaped() {
    // We allow transitions from elided to escaped.
    DCHECK_NE(escape_analysis_result_, EscapeAnalysisResult::kEscaped);
    escape_analysis_result_ = EscapeAnalysisResult::kEscaped;
  }
  bool HasBeenElided() const {
    DCHECK(HasBeenAnalysed());
    return escape_analysis_result_ == EscapeAnalysisResult::kElided;
  }
  bool HasEscaped() const {
    DCHECK(HasBeenAnalysed());
    return escape_analysis_result_ == EscapeAnalysisResult::kEscaped;
  }
  bool HasBeenAnalysed() const {
    return escape_analysis_result_ != EscapeAnalysisResult::kUnknown;
  }

 private:
  using AllocationTypeField = NextBitField<AllocationType, 4>;
  using ForcedEscapingField = AllocationTypeField::Next<bool, 1>;
  using EscapedDuringBuildField = ForcedEscapingField::Next<bool, 1>;

  VirtualObject* const object_;
  EscapeAnalysisResult escape_analysis_result_;
  int reservation_size_;
  int bump_size_;
};

inline void NodeBase::set_input(int index, ValueNode* node) {
  DCHECK_NOT_NULL(node);
  DCHECK_NULL(input(index).node());
  if (V8_UNLIKELY(node->Is<Allocation>())) {
    node->Cast<Allocation>()->mark_escaped_during_build();
  } else {
    // Any Identity or single-input Phi wrapping an Allocation already passed it
    // through set_input, and clear_escaped_during_build() never clears an
    // already-set bit.
    DCHECK_IMPLIES(
        node->UnwrapAliases()->Is<Allocation>(),
        node->UnwrapAliases()->Cast<Allocation>()->escaped_during_build());
  }
  *input_ptr(index) = node;
}

// Returns the VirtualObject for an already-elided allocation: either a
// VirtualObject snapshot inserted by TurbolevEscapeAnalysis, or an
// Allocation marked as elided by Maglev's escape analysis.
inline VirtualObject* ValueNode::TryGetVirtualObject() {
  ValueNode* unwrapped = UnwrapAliases();
  if (VirtualObject* vo = unwrapped->TryCast<VirtualObject>()) {
    return vo;
  }
  if (Allocation* alloc = unwrapped->TryCast<Allocation>()) {
    if (alloc->HasBeenAnalysed() && alloc->HasBeenElided()) {
      return alloc->object();
    }
  }
  return nullptr;
}

// Like TryGetVirtualObject, but also returns the VirtualObject of an
// unanalysed, non-forced-escaping Allocation. Before escape analysis runs,
// deopt input visitors must conservatively descend into candidate
// Allocations' VirtualObjects in case an allocation is later elided.
inline VirtualObject* ValueNode::TryGetDeoptVirtualObject() {
  ValueNode* unwrapped = UnwrapAliases();
  if (VirtualObject* vo = unwrapped->TryCast<VirtualObject>()) {
    return vo;
  }
  if (Allocation* alloc = unwrapped->TryCast<Allocation>()) {
    if (alloc->HasBeenAnalysed() ? alloc->HasBeenElided()
                                 : !alloc->forced_escaping()) {
      return alloc->object();
    }
  }
  return nullptr;
}

template <typename Function>
inline void VirtualObject::ForEachNestedRuntimeInput(
    Function&& f, ForEachSlotIterationMode mode,
    const VirtualObjectAncestors* ancestors) const {
  VirtualObjectAncestors root_ancestors{this, nullptr};
  if (ancestors == nullptr) ancestors = &root_ancestors;
  ForEachSlot(
      [&](ValueNode* value, const vobj::Field& desc) -> bool {
        value = value->UnwrapAliases();
        if (IsConstantNode(value->opcode())) {
          // No location assigned to constants.
          return true;
        }
        // Special nodes.
        switch (value->opcode()) {
          case Opcode::kArgumentsElements:
          case Opcode::kArgumentsLength:
          case Opcode::kRestLength:
            // No location assigned to these opcodes.
            break;
          case Opcode::kVirtualObject:
          case Opcode::kAllocation: {
            if (const VirtualObject* inner_vobject =
                    value->TryGetDeoptVirtualObject()) {
              if (ancestors->Contains(inner_vobject)) {
                break;
              }
              VirtualObjectAncestors next_ancestors{inner_vobject, ancestors};
              inner_vobject->ForEachNestedRuntimeInput(f, mode,
                                                       &next_ancestors);
            } else {
              f(value);
            }
            break;
          }
          default:
            f(value);
            break;
        }
        return true;
      },
      mode);
}

template <typename Function>
inline void VirtualObject::ForEachNestedRuntimeInput(
    Function&& f, ForEachSlotIterationMode mode,
    const VirtualObjectAncestors* ancestors) {
  VirtualObjectAncestors root_ancestors{this, nullptr};
  if (ancestors == nullptr) ancestors = &root_ancestors;
  ForEachSlot(
      [&](ValueNode*& value, const vobj::Field& desc) -> bool {
        // Subtle: this modifies the location of the caller's `value` in-place.
        // TODO(jgruber): Change the behavior of all related ForEach functions
        // such that they don't do anything besides iteration.
        value = value->UnwrapAliases();
        if (IsConstantNode(value->opcode())) {
          // No location assigned to constants.
          return true;
        }
        // Special nodes.
        switch (value->opcode()) {
          case Opcode::kArgumentsElements:
          case Opcode::kArgumentsLength:
          case Opcode::kRestLength:
            // No location assigned to these opcodes.
            break;
          case Opcode::kVirtualObject:
          case Opcode::kAllocation: {
            if (VirtualObject* inner_vobject =
                    value->TryGetDeoptVirtualObject()) {
              if (ancestors->Contains(inner_vobject)) {
                break;
              }
              VirtualObjectAncestors next_ancestors{inner_vobject, ancestors};
              inner_vobject->ForEachNestedRuntimeInput(f, mode,
                                                       &next_ancestors);
            } else {
              f(value);
            }
            break;
          }
          default:
            f(value);
            break;
        }
        return true;
      },
      mode);
}

class FoldedAllocation : public FixedInputValueNodeT<0, FoldedAllocation> {
 public:
  explicit FoldedAllocation(uint64_t bitfield, Allocation* head,
                            AllocationType allocation_type, int bump_size)
      : Base(AllocationTypeField::update(bitfield, allocation_type)),
        head_(head),
        bump_size_(bump_size) {
    DCHECK_NOT_NULL(head);
    DCHECK_GT(bump_size, 0);
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  Allocation* head() const { return head_; }
  AllocationType allocation_type() const {
    return AllocationTypeField::decode(bitfield());
  }
  int bump_size() const { return bump_size_; }
  void set_bump_size(int size) { bump_size_ = size; }

 private:
  using AllocationTypeField = NextBitField<AllocationType, 4>;
  Allocation* const head_;
  int bump_size_;
};

class SubAllocation : public FixedInputValueNodeT<1, SubAllocation> {
 public:
  explicit SubAllocation(uint64_t bitfield, AllocationType allocation_type,
                         int offset)
      : Base(AllocationTypeField::update(bitfield, allocation_type)),
        offset_(offset) {
    DCHECK_GT(offset, 0);
  }

  static constexpr OpProperties kProperties =
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(BaseAllocation)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  AllocationType allocation_type() const {
    return AllocationTypeField::decode(bitfield());
  }
  int offset() const { return offset_; }

 private:
  using AllocationTypeField = NextBitField<AllocationType, 4>;
  int offset_;
};

static_assert(sizeof(FoldedAllocation) <= sizeof(Allocation));
static_assert(sizeof(SubAllocation) <= sizeof(Allocation));

class ArgumentsLength : public FixedInputValueNodeT<0, ArgumentsLength> {
 public:
  explicit ArgumentsLength(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Int32();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kSmi; }
};

class RestLength : public FixedInputValueNodeT<0, RestLength> {
 public:
  explicit RestLength(uint64_t bitfield, int formal_parameter_count)
      : Base(bitfield), formal_parameter_count_(formal_parameter_count) {}

  static constexpr OpProperties kProperties = OpProperties::TaggedSignedValue();
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  int formal_parameter_count() const { return formal_parameter_count_; }

  auto options() const { return std::tuple{formal_parameter_count_}; }

 private:
  int formal_parameter_count_;
};

class ArgumentsElements : public FixedInputValueNodeT<1, ArgumentsElements> {
 public:
  explicit ArgumentsElements(uint64_t bitfield, CreateArgumentsType type,
                             int formal_parameter_count)
      : Base(bitfield),
        type_(type),
        formal_parameter_count_(formal_parameter_count) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(ArgumentsCount)
  DECLARE_INPUT_TYPES(AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  CreateArgumentsType create_arguments_type() const { return type_; }
  int formal_parameter_count() const { return formal_parameter_count_; }

 private:
  friend class MaglevGraphBuilder;

  bool maybe_mutated() const { return maybe_mutated_; }
  void set_maybe_mutated() { maybe_mutated_ = true; }

  CreateArgumentsType type_;
  int formal_parameter_count_;
  bool maybe_mutated_ = false;
};

// TODO(victorgomes): This node is currently not eliminated by the escape
// analysis.
class AllocateElementsArray
    : public FixedInputValueNodeT<1, AllocateElementsArray> {
 public:
  explicit AllocateElementsArray(
      uint64_t bitfield, ElementsKind elements_kind,
      AllocationType allocation_type = AllocationType::kYoung)
      : Base(AllocationTypeField::update(bitfield, allocation_type)),
        elements_kind_(elements_kind) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::EagerDeopt() |
      OpProperties::DeferredCall() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Length)
  DECLARE_INPUT_TYPES(Int32)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  ElementsKind elements_kind() const { return elements_kind_; }
  AllocationType allocation_type() const {
    return AllocationTypeField::decode(bitfield());
  }

 private:
  using AllocationTypeField = NextBitField<AllocationType, 4>;
  const ElementsKind elements_kind_;
};

class CreateFunctionContext
    : public FixedInputValueNodeT<1, CreateFunctionContext> {
 public:
  explicit CreateFunctionContext(uint64_t bitfield,
                                 compiler::ScopeInfoRef scope_info,
                                 uint32_t slot_count, ScopeType scope_type)
      : Base(bitfield),
        scope_info_(scope_info),
        slot_count_(slot_count),
        scope_type_(scope_type) {}

  compiler::ScopeInfoRef scope_info() const { return scope_info_; }
  uint32_t slot_count() const { return slot_count_; }
  ScopeType scope_type() const { return scope_type_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::LazyDeopt() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context)
  DECLARE_INPUT_TYPES(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  NodeType type() const { return NodeType::kContext; }

 private:
  const compiler::ScopeInfoRef scope_info_;
  const uint32_t slot_count_;
  ScopeType scope_type_;
};

class FastCreateClosure : public FixedInputValueNodeT<1, FastCreateClosure> {
 public:
  explicit FastCreateClosure(
      uint64_t bitfield, compiler::SharedFunctionInfoRef shared_function_info,
      compiler::FeedbackCellRef feedback_cell,
      compiler::OptionalContextRef specialization_context,
      ContextScopeInfo context_scope_info)
      : Base(bitfield),
        shared_function_info_(shared_function_info),
        feedback_cell_(feedback_cell),
        specialization_context_(specialization_context),
        context_scope_info_(context_scope_info) {
    DCHECK_NE(feedback_cell.dispatch_handle(), kNullJSDispatchHandle);
  }

  compiler::SharedFunctionInfoRef shared_function_info() const {
    return shared_function_info_;
  }
  compiler::FeedbackCellRef feedback_cell() const { return feedback_cell_; }
  compiler::OptionalContextRef specialization_context() const {
    return specialization_context_;
  }
  ContextScopeInfo context_scope_info() const { return context_scope_info_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::LazyDeopt() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context)
  DECLARE_INPUT_TYPES(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  NodeType type() const { return NodeType::kJSFunction; }

 private:
  const compiler::SharedFunctionInfoRef shared_function_info_;
  const compiler::FeedbackCellRef feedback_cell_;
  const compiler::OptionalContextRef specialization_context_;
  const ContextScopeInfo context_scope_info_;
};

class CreateRegExpLiteral
    : public FixedInputValueNodeT<0, CreateRegExpLiteral> {
 public:
  explicit CreateRegExpLiteral(uint64_t bitfield, compiler::StringRef pattern,
                               const compiler::FeedbackSource& feedback,
                               int flags)
      : Base(bitfield), pattern_(pattern), feedback_(feedback), flags_(flags) {}

  compiler::StringRef pattern() { return pattern_; }
  compiler::FeedbackSource feedback() const { return feedback_; }
  int flags() const { return flags_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::NotIdempotent() | OpProperties::CanThrow() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  compiler::StringRef pattern_;
  const compiler::FeedbackSource feedback_;
  const int flags_;
};

class CreateClosure : public FixedInputValueNodeT<1, CreateClosure> {
 public:
  explicit CreateClosure(uint64_t bitfield,
                         compiler::SharedFunctionInfoRef shared_function_info,
                         compiler::FeedbackCellRef feedback_cell,
                         compiler::OptionalContextRef specialization_context,
                         ContextScopeInfo context_scope_info)
      : Base(bitfield),
        shared_function_info_(shared_function_info),
        feedback_cell_(feedback_cell),
        specialization_context_(specialization_context),
        context_scope_info_(context_scope_info) {
    DCHECK_NE(feedback_cell.dispatch_handle(), kNullJSDispatchHandle);
  }

  compiler::SharedFunctionInfoRef shared_function_info() const {
    return shared_function_info_;
  }
  compiler::FeedbackCellRef feedback_cell() const { return feedback_cell_; }
  compiler::OptionalContextRef specialization_context() const {
    return specialization_context_;
  }
  ContextScopeInfo context_scope_info() const { return context_scope_info_; }

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Context)
  DECLARE_INPUT_TYPES(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  NodeType type() const { return NodeType::kJSFunction; }

 private:
  const compiler::SharedFunctionInfoRef shared_function_info_;
  const compiler::FeedbackCellRef feedback_cell_;
  const compiler::OptionalContextRef specialization_context_;
  const ContextScopeInfo context_scope_info_;
};

#define ASSERT_CONDITION(V) \
  V(Equal)                  \
  V(NotEqual)               \
  V(LessThan)               \
  V(LessThanEqual)          \
  V(GreaterThan)            \
  V(GreaterThanEqual)       \
  V(UnsignedLessThan)       \
  V(UnsignedLessThanEqual)  \
  V(UnsignedGreaterThan)    \
  V(UnsignedGreaterThanEqual)

enum class AssertCondition {
#define D(Name) k##Name,
  ASSERT_CONDITION(D)
#undef D
};
static constexpr int kNumAssertConditions =
#define D(Name) +1
    0 ASSERT_CONDITION(D);
#undef D

inline std::ostream& operator<<(std::ostream& os, const AssertCondition cond) {
  switch (cond) {
#define CASE(Name)               \
  case AssertCondition::k##Name: \
    os << #Name;                 \
    break;
    ASSERT_CONDITION(CASE)
#undef CASE
  }
  return os;
}

class AssertInt32 : public FixedInputNodeT<2, AssertInt32> {
 public:
  explicit AssertInt32(uint64_t bitfield, AssertCondition condition,
                       AbortReason reason)
      : Base(bitfield), condition_(condition), reason_(reason) {}

  DECLARE_BINOP(Int32, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{condition_, reason_}; }

  AssertCondition condition() const { return condition_; }
  AbortReason reason() const { return reason_; }

 private:
  AssertCondition condition_;
  AbortReason reason_;
};

class AssertRangeInt32 : public FixedInputNodeT<1, AssertRangeInt32> {
 public:
  AssertRangeInt32(uint64_t bitfield, Range range)
      : Base(bitfield), range_(range) {}

  DECLARE_UNOP(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{range_}; }

  Range range() const { return range_; }

 private:
  Range range_;
};

class AssertRangeFloat64 : public FixedInputNodeT<1, AssertRangeFloat64> {
 public:
  AssertRangeFloat64(uint64_t bitfield, Range range)
      : Base(bitfield), range_(range) {}

  DECLARE_UNOP(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{range_}; }

  Range range() const { return range_; }

 private:
  Range range_;
};

class AssertTaggedSigned : public FixedInputNodeT<1, AssertTaggedSigned> {
 public:
  explicit AssertTaggedSigned(uint64_t bitfield) : Base(bitfield) {}

  DECLARE_UNOP(TaggedSigned)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to check Smi bits.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class AssertTaggedPointer : public FixedInputNodeT<1, AssertTaggedPointer> {
 public:
  explicit AssertTaggedPointer(uint64_t bitfield) : Base(bitfield) {}

  DECLARE_UNOP(TaggedPointer)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to check Smi bits.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckHomomorphicMap : public FixedInputNodeT<1, CheckHomomorphicMap> {
  using Base = FixedInputNodeT<1, CheckHomomorphicMap>;

 public:
  explicit CheckHomomorphicMap(
      uint64_t bitfield, compiler::NameRef name,
      compiler::WeakHomomorphicFixedArrayRef homomorphic_array,
      int handler_value, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)),
        name_(name),
        homomorphic_array_(homomorphic_array),
        handler_value_(handler_value) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt() |
                                              OpProperties::CanRead() |
                                              OpProperties::DeferredCall();
  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  int handler_value() const { return handler_value_; }
  compiler::NameRef name() const { return name_; }
  compiler::WeakHomomorphicFixedArrayRef homomorphic_array() const {
    return homomorphic_array_;
  }
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }
  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

  auto options() const {
    return std::tuple{name_, homomorphic_array_, handler_value_, check_type()};
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const compiler::NameRef name_;
  const compiler::WeakHomomorphicFixedArrayRef homomorphic_array_;
  const int handler_value_;
};

class CheckMaps : public FixedInputNodeT<1, CheckMaps> {
 public:
  explicit CheckMaps(uint64_t bitfield, const compiler::ZoneRefSet<Map>& maps,
                     CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)), maps_(maps) {}
  explicit CheckMaps(uint64_t bitfield,
                     base::Vector<const compiler::MapRef> maps,
                     CheckType check_type, Zone* zone)
      : Base(CheckTypeBitField::update(bitfield, check_type)),
        maps_(maps.begin(), maps.end(), zone) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::CanRead();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  const compiler::ZoneRefSet<Map>& maps() const { return maps_; }
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }
  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{maps_, check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const compiler::ZoneRefSet<Map> maps_;
};

class CheckMapsWithMigrationAndDeopt
    : public FixedInputNodeT<1, CheckMapsWithMigrationAndDeopt> {
 public:
  explicit CheckMapsWithMigrationAndDeopt(uint64_t bitfield,
                                          const compiler::ZoneRefSet<Map>& maps,
                                          CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)), maps_(maps) {}
  explicit CheckMapsWithMigrationAndDeopt(
      uint64_t bitfield, base::Vector<const compiler::MapRef> maps,
      CheckType check_type, Zone* zone)
      : Base(CheckTypeBitField::update(bitfield, check_type)),
        maps_(maps.begin(), maps.end(), zone) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::DeferredCall() |
      OpProperties::CanAllocate() | OpProperties::CanWrite() |
      OpProperties::CanRead();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  const compiler::ZoneRefSet<Map>& maps() const { return maps_; }
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }
  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{maps_, check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const compiler::ZoneRefSet<Map> maps_;
};

class CheckMapsWithAlreadyLoadedMap
    : public FixedInputNodeT<2, CheckMapsWithAlreadyLoadedMap> {
 public:
  explicit CheckMapsWithAlreadyLoadedMap(uint64_t bitfield,
                                         const compiler::ZoneRefSet<Map>& maps)
      : Base(bitfield), maps_(maps) {}
  explicit CheckMapsWithAlreadyLoadedMap(
      uint64_t bitfield, base::Vector<const compiler::MapRef> maps, Zone* zone)
      : Base(bitfield), maps_(maps.begin(), maps.end(), zone) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::CanRead();
  DECLARE_INPUTS(Receiver, Map)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  const compiler::ZoneRefSet<Map>& maps() const { return maps_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{maps_}; }

 private:
  const compiler::ZoneRefSet<Map> maps_;
};

class CheckValue : public FixedInputNodeT<1, CheckValue> {
 public:
  explicit CheckValue(uint64_t bitfield, const compiler::HeapObjectRef value,
                      DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(AnyTagged)

  compiler::HeapObjectRef value() const { return value_; }


#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to compare reference equality.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{value_, deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD

 private:
  const compiler::HeapObjectRef value_;
};

class CheckValueEqualsInt32 : public FixedInputNodeT<1, CheckValueEqualsInt32> {
 public:
  explicit CheckValueEqualsInt32(uint64_t bitfield, int32_t value,
                                 DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(Int32)

  int32_t value() const { return value_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{value_, deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD

 private:
  const int32_t value_;
};

class CheckFloat64SameValue : public FixedInputNodeT<1, CheckFloat64SameValue> {
 public:
  explicit CheckFloat64SameValue(uint64_t bitfield, Float64 value,
                                 DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)), value_(value) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(Float64)

  Float64 value() const { return value_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{value_, deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD

 private:
  const Float64 value_;
};

class CheckValueEqualsString
    : public FixedInputNodeT<1, CheckValueEqualsString> {
 public:
  explicit CheckValueEqualsString(uint64_t bitfield,
                                  compiler::InternalizedStringRef value,
                                  DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)), value_(value) {}

  // Can allocate if strings are flattened for comparison.
  static constexpr OpProperties kProperties = OpProperties::CanAllocate() |
                                              OpProperties::EagerDeopt() |
                                              OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  compiler::InternalizedStringRef value() const { return value_; }

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{value_, deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD

 private:
  const compiler::InternalizedStringRef value_;
};

class CheckDynamicValue : public FixedInputNodeT<2, CheckDynamicValue> {
 public:
  explicit CheckDynamicValue(uint64_t bitfield, DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_BINOP(AnyTagged, AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to compare reference equality.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD
};

class CheckSmi : public FixedInputNodeT<1, CheckSmi> {
 public:
  explicit CheckSmi(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to check Smi bits.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckNumber : public FixedInputNodeT<1, CheckNumber> {
 public:
  explicit CheckNumber(uint64_t bitfield, Object::Conversion mode)
      : Base(bitfield), mode_(mode) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(AnyTagged)

  Object::Conversion mode() const { return mode_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{mode_}; }

 private:
  const Object::Conversion mode_;
};

class CheckHeapObject : public FixedInputNodeT<1, CheckHeapObject> {
 public:
  explicit CheckHeapObject(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress to check Smi bits.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckSymbol : public FixedInputNodeT<1, CheckSymbol> {
 public:
  explicit CheckSymbol(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckInstanceType : public FixedInputNodeT<1, CheckInstanceType> {
 public:
  explicit CheckInstanceType(uint64_t bitfield, CheckType check_type,
                             const InstanceType first_instance_type,
                             const InstanceType last_instance_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)),
        first_instance_type_(first_instance_type),
        last_instance_type_(last_instance_type) {
    DCHECK_LE(first_instance_type, last_instance_type);
  }

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_UNOP(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const {
    return std::tuple{check_type(), first_instance_type_, last_instance_type_};
  }

  InstanceType first_instance_type() const { return first_instance_type_; }
  InstanceType last_instance_type() const { return last_instance_type_; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const InstanceType first_instance_type_;
  const InstanceType last_instance_type_;
};

class CheckString : public FixedInputNodeT<1, CheckString> {
 public:
  explicit CheckString(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};


class CheckStringOrStringWrapper
    : public FixedInputNodeT<1, CheckStringOrStringWrapper> {
 public:
  explicit CheckStringOrStringWrapper(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckStringOrOddball : public FixedInputNodeT<1, CheckStringOrOddball> {
 public:
  explicit CheckStringOrOddball(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckDetectableCallable
    : public FixedInputNodeT<1, CheckDetectableCallable> {
 public:
  explicit CheckDetectableCallable(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckMapsWithMigration
    : public FixedInputNodeT<1, CheckMapsWithMigration> {
 public:
  explicit CheckMapsWithMigration(uint64_t bitfield,
                                  const compiler::ZoneRefSet<Map>& maps,
                                  CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)), maps_(maps) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::DeferredCall() |
      OpProperties::CanAllocate() | OpProperties::CanWrite() |
      OpProperties::CanRead();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  const compiler::ZoneRefSet<Map>& maps() const { return maps_; }

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }
  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const compiler::ZoneRefSet<Map> maps_;
};

class MigrateMapIfNeeded : public FixedInputValueNodeT<2, MigrateMapIfNeeded> {
 public:
  explicit MigrateMapIfNeeded(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::DeferredCall() |
      OpProperties::CanAllocate() | OpProperties::CanWrite() |
      OpProperties::CanRead() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Map, Receiver)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckCacheIndicesNotCleared
    : public FixedInputNodeT<2, CheckCacheIndicesNotCleared> {
 public:
  explicit CheckCacheIndicesNotCleared(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::CanRead();
  DECLARE_INPUTS(EnumIndices, CacheLength)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckMaglevType : public FixedInputNodeT<1, CheckMaglevType> {
 public:
  explicit CheckMaglevType(uint64_t bitfield, NodeType expected_type)
      : Base(bitfield), expected_type_(expected_type) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Call();
  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(AnyTagged)

  NodeType expected_type() const { return expected_type_; }
  void set_expected_type(NodeType expected_type) {
    expected_type_ = expected_type;
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{expected_type_}; }

 private:
  NodeType expected_type_;
};

class CheckJSDataViewBounds : public FixedInputNodeT<2, CheckJSDataViewBounds> {
 public:
  explicit CheckJSDataViewBounds(uint64_t bitfield,
                                 ExternalArrayType element_type)
      : Base(bitfield), element_type_(element_type) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Index, ByteLength)
  DECLARE_INPUT_TYPES(Int32, IntPtr)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{element_type_}; }

  ExternalArrayType element_type() const { return element_type_; }

 private:
  ExternalArrayType element_type_;
};

class LoadTypedArrayLength
    : public FixedInputValueNodeT<1, LoadTypedArrayLength> {
 public:
  explicit LoadTypedArrayLength(uint64_t bitfield, ElementsKind elements_kind)
      : Base(bitfield), elements_kind_(elements_kind) {}
  static constexpr OpProperties kProperties =
      OpProperties::IntPtr() | OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{elements_kind_}; }

  ElementsKind elements_kind() const { return elements_kind_; }

 private:
  ElementsKind elements_kind_;
};

class LoadDataViewByteLength
    : public FixedInputValueNodeT<1, LoadDataViewByteLength> {
 public:
  explicit LoadDataViewByteLength(uint64_t bitfield) : Base(bitfield) {}
  static constexpr OpProperties kProperties =
      OpProperties::IntPtr() | OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{}; }
};

class LoadDataViewDataPointer
    : public FixedInputValueNodeT<1, LoadDataViewDataPointer> {
 public:
  explicit LoadDataViewDataPointer(uint64_t bitfield) : Base(bitfield) {}
  static constexpr OpProperties kProperties =
      OpProperties::RawPtr() | OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{}; }
};

class CheckTypedArrayValid : public FixedInputNodeT<1, CheckTypedArrayValid> {
 public:
  explicit CheckTypedArrayValid(uint64_t bitfield, TypedArrayAccessMode mode)
      : Base(bitfield | AccessModeField::encode(mode)) {}
  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{access_mode()}; }

  TypedArrayAccessMode access_mode() const {
    return AccessModeField::decode(bitfield());
  }

 private:
  using AccessModeField = NextBitField<TypedArrayAccessMode, 1>;
};

class CheckTypedArrayBounds : public FixedInputNodeT<2, CheckTypedArrayBounds> {
 public:
  explicit CheckTypedArrayBounds(uint64_t bitfield) : Base(bitfield) {}
  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Index, Length)
  DECLARE_INPUT_TYPES(Int32, IntPtr)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckInt32Condition : public FixedInputNodeT<2, CheckInt32Condition> {
 public:
  explicit CheckInt32Condition(uint64_t bitfield, AssertCondition condition,
                               DeoptimizeReason reason)
      : Base(bitfield | ConditionField::encode(condition) |
             ReasonField::encode(reason)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_BINOP(Int32, Int32)

  AssertCondition condition() const {
    return ConditionField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{condition(), deoptimize_reason()}; }

  DEOPTIMIZE_REASON_FIELD

 private:
  using ConditionField =
      ReasonField::Next<AssertCondition,
                        base::bits::WhichPowerOfTwo<size_t>(
                            std::bit_ceil<uint32_t>(kNumAssertConditions))>;
};

// AssumeMap is a hint for Turboshaft's LateLoadElimination: it tells it that
// the input has a specific map (or set of possible maps). LateLoadElimination
// then uses this for alias analysis: 2 objects with different maps cannot
// alias. AssumeMaps are removed from the graph after LateLoadElimination.
// Note that we only need to insert AssumeMap when Maglev has knowledge about
// the map of something without inserting CheckMaps: when the graph contains a
// CheckMap, the MachineLoweringPhase of Turboshaft will take care of inserting
// an AssumeMap when lowering the CheckMap. So for instance, when Maglev loads a
// property backing store, it doesn't insert a CheckMap because it knows that
// the map is {property_array_map}, but Turboshaft needs an AssumeMap in order
// to realize this.
class AssumeMap : public FixedInputNodeT<1, AssumeMap> {
 public:
  explicit AssumeMap(uint64_t bitfield, const compiler::ZoneRefSet<Map>& maps)
      : Base(bitfield), maps_(maps) {}

  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  // AssumeMap doesn't really read memory (it doesn't do anything: it's just a
  // no-op eventually), but it's validity depends on memory not changing, so we
  // mark it as CanRead.
  static constexpr OpProperties kProperties = OpProperties::CanRead();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  const compiler::ZoneRefSet<Map>& maps() { return maps_; }

  auto options() const { return std::tuple{maps_}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
  const compiler::ZoneRefSet<Map> maps_;
};

class AssumeType : public NodeT<AssumeType> {
 public:
  explicit AssumeType(uint64_t bitfield, NodeType type)
      : Base(bitfield), asserted_type_(type) {}

  static constexpr OpProperties kProperties = OpProperties::Pure();

  NodeType asserted_type() const { return asserted_type_; }
  void set_asserted_type(NodeType type) { asserted_type_ = type; }
  auto options() const { return std::tuple{asserted_type_}; }
  void VerifyInputs() const { DCHECK_EQ(input_count(), 1); }
#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() { UNREACHABLE(); }
#endif
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  NodeType asserted_type_;
};

class Retain : public FixedInputNodeT<1, Retain> {
 public:
  explicit Retain(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::NotIdempotent();

  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress just to keep the object alive.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class TurbofanStaticAssert : public FixedInputNodeT<1, TurbofanStaticAssert> {
 public:
  explicit TurbofanStaticAssert(uint64_t bitfield) : Base(bitfield) {}

  DECLARE_INPUTS(Check)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class AssertPeeled : public FixedInputNodeT<0, AssertPeeled> {
 public:
  explicit AssertPeeled(uint64_t bitfield, bool expect_peeled)
      : Base(ExpectPeeledField::update(bitfield, expect_peeled)) {}

  constexpr bool expect_peeled() const {
    return ExpectPeeledField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{expect_peeled()}; }

 private:
  using ExpectPeeledField = NextBitField<bool, 1>;
};

class AssertEscapeAnalysisElided
    : public FixedInputNodeT<1, AssertEscapeAnalysisElided> {
 public:
  explicit AssertEscapeAnalysisElided(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Pure();

  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class MajorGCForCompilerTesting
    : public FixedInputNodeT<0, MajorGCForCompilerTesting> {
 public:
  explicit MajorGCForCompilerTesting(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::NotIdempotent() |
                                              OpProperties::CanAllocate() |
                                              OpProperties::Call();
  static constexpr typename Base::InputRepresentations kInputRepresentations{};

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class DebugBreak : public FixedInputNodeT<0, DebugBreak> {
 public:
  explicit DebugBreak(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::NotIdempotent();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Dead : public FixedInputNodeT<0, Dead> {
 public:
  static constexpr OpProperties kProperties =
      OpProperties::ForValueRepresentation(ValueRepresentation::kNone);

  void SetValueLocationConstraints() {}
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  void VerifyInputs() const {}
  void MarkTaggedInputsAsDecompressing() { UNREACHABLE(); }

 private:
  explicit Dead(uint64_t bitfield) : Base(bitfield) {}
};

class FunctionEntryStackCheck
    : public FixedInputNodeT<0, FunctionEntryStackCheck> {
 public:
  explicit FunctionEntryStackCheck(uint64_t bitfield) : Base(bitfield) {}

  // Although FunctionEntryStackCheck calls a builtin, we don't mark it as Call
  // here. The register allocator should not spill any live registers, since the
  // builtin already handles it. The only possible live register is
  // kJavaScriptCallNewTargetRegister.
  static constexpr OpProperties kProperties =
      OpProperties::LazyDeopt() | OpProperties::CanAllocate() |
      OpProperties::DeferredCall() | OpProperties::NotIdempotent();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckedInternalizedString
    : public FixedInputValueNodeT<1, CheckedInternalizedString> {
 public:
  explicit CheckedInternalizedString(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

  NodeType type() const { return NodeType::kInternalizedString; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckedObjectToIndex
    : public FixedInputValueNodeT<1, CheckedObjectToIndex> {
 public:
  explicit CheckedObjectToIndex(uint64_t bitfield, CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::Int32() |
      OpProperties::DeferredCall() | OpProperties::ConversionNode();
  DECLARE_UNOP(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

// Converts a Float64 element index to Int32. Unlike CheckedFloat64ToInt32 this
// accepts -0 and returns 0, so the result is not interchangeable with the
// input and this is not a conversion node.
#define DEFINE_FLOAT64_TO_INDEX_NODE(name, from_repr)               \
  class name : public FixedInputValueNodeT<1, name> {               \
   public:                                                          \
    explicit name(uint64_t bitfield) : Base(bitfield) {}            \
                                                                    \
    static constexpr OpProperties kProperties =                     \
        OpProperties::EagerDeopt() | OpProperties::Int32();         \
    static_assert(!kProperties.is_conversion());                    \
    DECLARE_INPUTS(Value)                                           \
    DECLARE_INPUT_TYPES(from_repr)                                  \
                                                                    \
    Range range() const { return input_node(0)->GetStaticRange(); } \
    void SetValueLocationConstraints();                             \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);    \
  };

DEFINE_FLOAT64_TO_INDEX_NODE(CheckedFloat64ToIndex, Float64)
DEFINE_FLOAT64_TO_INDEX_NODE(CheckedHoleyFloat64ToIndex, HoleyFloat64)
#undef DEFINE_FLOAT64_TO_INDEX_NODE

class GetTemplateObject : public FixedInputValueNodeT<1, GetTemplateObject> {
 public:
  explicit GetTemplateObject(
      uint64_t bitfield, compiler::SharedFunctionInfoRef shared_function_info,
      const compiler::FeedbackSource& feedback)
      : Base(bitfield),
        shared_function_info_(shared_function_info),
        feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::GenericRuntimeOrBuiltinCall() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Description)
  DECLARE_INPUT_TYPES(AnyTagged)

  compiler::SharedFunctionInfoRef shared_function_info() {
    return shared_function_info_;
  }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  compiler::SharedFunctionInfoRef shared_function_info_;
  const compiler::FeedbackSource feedback_;
};

class HasInPrototypeChain
    : public FixedInputValueNodeT<2, HasInPrototypeChain> {
 public:
  explicit HasInPrototypeChain(uint64_t bitfield) : Base(bitfield) {}
  // The implementation can enter user code in the deferred call (due to
  // proxied getPrototypeOf).
  static constexpr OpProperties kProperties =
      OpProperties::DeferredCall() | OpProperties::CanCallUserCode() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Object, Prototype)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BuiltinStringFromCharCode
    : public FixedInputValueNodeT<1, BuiltinStringFromCharCode> {
 public:
  explicit BuiltinStringFromCharCode(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::DeferredCall() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(CharCode)
  DECLARE_INPUT_TYPES(Int32)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};

class BuiltinStringPrototypeCharCodeOrCodePointAt
    : public FixedInputValueNodeT<2,
                                  BuiltinStringPrototypeCharCodeOrCodePointAt> {
 public:
  enum Mode {
    kCharCodeAt,
    kCodePointAt,
  };

  explicit BuiltinStringPrototypeCharCodeOrCodePointAt(uint64_t bitfield,
                                                       Mode mode)
      : Base(bitfield | ModeField::encode(mode)) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::CanRead() |
      OpProperties::DeferredCall() | OpProperties::Int32();
  DECLARE_INPUTS(String, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{mode()}; }

  Mode mode() const { return ModeField::decode(bitfield()); }

  NodeType type() const { return NodeType::kNumber; }

 private:
  using ModeField = NextBitField<Mode, 1>;
};


class MapPrototypeGet : public FixedInputValueNodeT<2, MapPrototypeGet> {
 public:
  explicit MapPrototypeGet(uint64_t bitfield) : Base(bitfield) {}

  // Looking up a string key can allocate and internalize the key in place.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::CanWrite() |
      OpProperties::AnyTaggedValue();
  DECLARE_INPUTS(Table, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const {
    // Only implemented in Turbolev.
    UNREACHABLE();
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class MapPrototypeGetInt32Key
    : public FixedInputValueNodeT<2, MapPrototypeGetInt32Key> {
 public:
  explicit MapPrototypeGetInt32Key(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::AnyTaggedValue();
  DECLARE_INPUTS(Table, Key)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class MapPrototypeHas : public FixedInputValueNodeT<2, MapPrototypeHas> {
 public:
  explicit MapPrototypeHas(uint64_t bitfield) : Base(bitfield) {}

  // Looking up a string key can allocate and internalize the key in place.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::CanWrite() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Table, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const {
    // Only implemented in Turbolev.
    UNREACHABLE();
  }

  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class MapPrototypeHasInt32Key
    : public FixedInputValueNodeT<2, MapPrototypeHasInt32Key> {
 public:
  explicit MapPrototypeHasInt32Key(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Table, Key)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class SetPrototypeHas : public FixedInputValueNodeT<2, SetPrototypeHas> {
 public:
  explicit SetPrototypeHas(uint64_t bitfield) : Base(bitfield) {}

  // Looking up a string key can allocate and internalize the key in place.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::CanWrite() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Table, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const {
    // Only implemented in Turbolev.
    UNREACHABLE();
  }

  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class WeakMapPrototypeGet
    : public FixedInputValueNodeT<2, WeakMapPrototypeGet> {
 public:
  explicit WeakMapPrototypeGet(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::Call() |
                                              OpProperties::CanRead() |
                                              OpProperties::AnyTaggedValue();
  DECLARE_INPUTS(Receiver, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const { UNREACHABLE(); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class StringSlice : public FixedInputValueNodeT<3, StringSlice> {
 public:
  explicit StringSlice(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const { return 0; }

  DECLARE_INPUTS(String, StartIndex, EndIndex)
  DECLARE_INPUT_TYPES(AnyTagged, Int32, Int32)

  NodeType type() const { return NodeType::kString; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// The characters of {String} in [From, To), with
// 0 <= From <= To <= String.length.
class StringSubstring : public FixedInputValueNodeT<3, StringSubstring> {
 public:
  explicit StringSubstring(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const { return 0; }

  DECLARE_INPUTS(String, From, To)
  DECLARE_INPUT_TYPES(AnyTagged, Int32, Int32)

  NodeType type() const { return NodeType::kString; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ObjectIsArray : public FixedInputValueNodeT<1, ObjectIsArray> {
 public:
  explicit ObjectIsArray(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanThrow() | OpProperties::CanRead() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const {
    // Only implemented in Turbolev.
    UNREACHABLE();
  }

  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(AnyTagged)

  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Identity node that carries an EagerDeoptInfo for JS-to-Wasm wrapper inlining.
// When a JS call targets a Wasm function with numeric parameters, the
// conversion builtins cannot lazy-deopt because the frame state would be a
// JSToWasmBuiltinContinuation that the deoptimizer cannot handle
// (crbug.com/493307329). To avoid this, we eagerly deopt if a numeric
// argument is a JSReceiver (since only JSReceivers can trigger user JS via
// valueOf/Symbol.toPrimitive during conversion). This node is emitted before
// the call so that Maglev's generic frame state traversal handles the eager
// deopt frame correctly. The turbolev-graph-builder translates it into a
// Turboshaft ProcessWasmArgumentOp, from which the wasm-in-js-inlining
// reducer extracts the frame state and uses it for the eager deopt guard.
class ProcessWasmArgument
    : public FixedInputValueNodeT<1, ProcessWasmArgument> {
 public:
  explicit ProcessWasmArgument(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt() |
                                              OpProperties::AnyTaggedValue() |
                                              OpProperties::NotIdempotent();

  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CreateFastArrayElements
    : public FixedInputValueNodeT<1, CreateFastArrayElements> {
 public:
  explicit CreateFastArrayElements(
      uint64_t bitfield,
      AllocationType allocation_type = AllocationType::kYoung)
      : Base(AllocationTypeField::update(bitfield, allocation_type)) {}

  AllocationType allocation_type() const {
    return AllocationTypeField::decode(bitfield());
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Length)
  DECLARE_INPUT_TYPES(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using AllocationTypeField = NextBitField<AllocationType, 4>;
};

class NewConsString : public FixedInputValueNodeT<3, NewConsString> {
 public:
  explicit NewConsString(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Length, First, Second)
  DECLARE_INPUT_TYPES(Int32, AnyTagged, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};

class TransitionAndStoreArrayElement
    : public FixedInputNodeT<3, TransitionAndStoreArrayElement> {
 public:
  explicit TransitionAndStoreArrayElement(uint64_t bitfield,
                                          const compiler::MapRef& fast_map,
                                          const compiler::MapRef& double_map)
      : Base(bitfield), fast_map_(fast_map), double_map_(double_map) {}

  static constexpr OpProperties kProperties =
      OpProperties::AnySideEffects() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Array, Index, Value)
  DECLARE_INPUT_TYPES(AnyTagged, Int32, AnyTagged)

  compiler::MapRef fast_map() const { return fast_map_; }
  compiler::MapRef double_map() const { return double_map_; }

  int MaxCallStackArgs() const {
    // Only implemented in Turbolev.
    UNREACHABLE();
  }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::MapRef fast_map_;
  const compiler::MapRef double_map_;
};

class PolymorphicAccessInfo {
 public:
  enum Kind {
    kNotFound,
    kConstant,
    kConstantDouble,
    kDataLoad,
    kModuleExport,
    kStringLength,
  };

  static PolymorphicAccessInfo NotFound(
      const ZoneVector<compiler::MapRef>& maps) {
    return PolymorphicAccessInfo(kNotFound, maps, Representation::Tagged());
  }
  static PolymorphicAccessInfo Constant(
      const ZoneVector<compiler::MapRef>& maps, compiler::ObjectRef constant) {
    return PolymorphicAccessInfo(kConstant, maps, Representation::Tagged(),
                                 constant);
  }
  static PolymorphicAccessInfo ConstantDouble(
      const ZoneVector<compiler::MapRef>& maps, Float64 constant) {
    return PolymorphicAccessInfo(kConstantDouble, maps, constant);
  }
  static PolymorphicAccessInfo DataLoad(
      const ZoneVector<compiler::MapRef>& maps, Representation representation,
      compiler::OptionalJSObjectRef holder, FieldIndex field_index) {
    return PolymorphicAccessInfo(kDataLoad, maps, representation, holder,
                                 field_index);
  }
  static PolymorphicAccessInfo ModuleExport(
      const ZoneVector<compiler::MapRef>& maps, compiler::CellRef cell) {
    return PolymorphicAccessInfo(kModuleExport, maps, Representation::Tagged(),
                                 cell);
  }
  static PolymorphicAccessInfo StringLength(
      const ZoneVector<compiler::MapRef>& maps) {
    return PolymorphicAccessInfo(kStringLength, maps, Representation::Smi());
  }

  Kind kind() const { return kind_; }

  const ZoneVector<compiler::MapRef>& maps() const { return maps_; }

  DirectHandle<Object> constant() const {
    DCHECK_EQ(kind_, kConstant);
    return constant_.object();
  }

  double constant_double() const {
    DCHECK_EQ(kind_, kConstantDouble);
    return constant_double_.get_scalar();
  }

  DirectHandle<Cell> cell() const {
    DCHECK_EQ(kind_, kModuleExport);
    return constant_.AsCell().object();
  }

  compiler::OptionalJSObjectRef holder() const {
    DCHECK_EQ(kind_, kDataLoad);
    return data_load_.holder_;
  }

  FieldIndex field_index() const {
    DCHECK_EQ(kind_, kDataLoad);
    return data_load_.field_index_;
  }

  Representation field_representation() const { return representation_; }

  bool operator==(const PolymorphicAccessInfo& other) const {
    if (kind_ != other.kind_ || !(representation_ == other.representation_)) {
      return false;
    }
    if (maps_.size() != other.maps_.size()) {
      return false;
    }
    for (size_t i = 0; i < maps_.size(); ++i) {
      if (maps_[i] != other.maps_[i]) {
        return false;
      }
    }
    switch (kind_) {
      case kNotFound:
      case kStringLength:
        return true;
      case kModuleExport:
      case kConstant:
        return constant_.equals(other.constant_);
      case kConstantDouble:
        return constant_double_ == other.constant_double_;
      case kDataLoad:
        return data_load_.holder_.equals(other.data_load_.holder_) &&
               data_load_.field_index_ == other.data_load_.field_index_;
    }
    UNREACHABLE();
  }

  size_t hash_value() const {
    base::Hasher hasher;
    hasher.Add(kind_);
    hasher.Add(representation_.kind());
    hasher.AddRange(maps());

    switch (kind_) {
      case kNotFound:
      case kStringLength:
        break;
      case kModuleExport:
      case kConstant:
        hasher.Add(constant_);
        break;
      case kConstantDouble:
        hasher.Add(constant_double_);
        break;
      case kDataLoad:
        hasher.Add(data_load_.holder_);
        hasher.Add(data_load_.field_index_.bit_field());
        break;
    }
    return hasher.hash();
  }

 private:
  explicit PolymorphicAccessInfo(Kind kind,
                                 const ZoneVector<compiler::MapRef>& maps,
                                 Representation representation)
      : kind_(kind), maps_(maps), representation_(representation) {
    DCHECK(kind == kNotFound || kind == kStringLength);
  }

  PolymorphicAccessInfo(Kind kind, const ZoneVector<compiler::MapRef>& maps,
                        Representation representation,
                        compiler::ObjectRef constant)
      : kind_(kind),
        maps_(maps),
        representation_(representation),
        constant_(constant) {
    DCHECK(kind == kConstant || kind == kModuleExport);
  }

  PolymorphicAccessInfo(Kind kind, const ZoneVector<compiler::MapRef>& maps,
                        Float64 constant)
      : kind_(kind),
        maps_(maps),
        representation_(Representation::Double()),
        constant_double_(constant) {
    DCHECK_EQ(kind, kConstantDouble);
  }

  PolymorphicAccessInfo(Kind kind, const ZoneVector<compiler::MapRef>& maps,
                        Representation representation,
                        compiler::OptionalJSObjectRef holder,
                        FieldIndex field_index)
      : kind_(kind),
        maps_(maps),
        representation_(representation),
        data_load_{holder, field_index} {
    DCHECK_EQ(kind, kDataLoad);
  }

  const Kind kind_;
  // TODO(victorgomes): Create a PolymorphicMapChecks and avoid the maps here.
  const ZoneVector<compiler::MapRef> maps_;
  const Representation representation_;
  union {
    const compiler::ObjectRef constant_;
    const Float64 constant_double_;
    struct {
      const compiler::OptionalJSObjectRef holder_;
      const FieldIndex field_index_;
    } data_load_;
  };
};

enum class LoadType {
  kUnknown,
  kSmi,
  kHeapNumber,
  kNumber,
  kInternalizedString,
  kContext,
  kAnyHeapObject,  // Can be a HeapNumber
  kLastLoadType = kAnyHeapObject,
};
constexpr int kLoadTypeBitSize =
    std::bit_width(static_cast<unsigned>(LoadType::kLastLoadType));

inline std::ostream& operator<<(std::ostream& os, LoadType type) {
  switch (type) {
    case LoadType::kUnknown:
      os << "Unknown";
      break;
    case LoadType::kSmi:
      os << "Smi";
      break;
    case LoadType::kHeapNumber:
      os << "HeapNumber";
      break;
    case LoadType::kNumber:
      os << "Number";
      break;
    case LoadType::kInternalizedString:
      os << "InternalizedString";
      break;
    case LoadType::kContext:
      os << "Context";
      break;
    case LoadType::kAnyHeapObject:
      os << "AnyHeapObject";
      break;
  }
  return os;
}

constexpr inline NodeType NodeTypeFromLoadType(LoadType type) {
  switch (type) {
    case LoadType::kUnknown:
      return NodeType::kUnknown;
    case LoadType::kSmi:
      return NodeType::kSmi;
    case LoadType::kHeapNumber:
      return NodeType::kHeapNumber;
    case LoadType::kNumber:
      return NodeType::kNumber;
    case LoadType::kInternalizedString:
      return NodeType::kInternalizedString;
    case LoadType::kContext:
      return NodeType::kContext;
    case LoadType::kAnyHeapObject:
      return NodeType::kAnyHeapObject;
  }
  UNREACHABLE();
}

// This is either a NameRef, or an enum value.
class PropertyKey {
 public:
  enum Type {
    // kName must be zero so that pointers are unaffected.
    kName = 0,
    kDoubleField,
    kElements,
    kTypedArrayLength,
    // TODO(leszeks): We could probably share kStringLength with
    // kTypedArrayLength if needed.
    kStringLength,
    kArrayBufferViewByteLength,
    kArrayBufferViewDataPointer,
    kNone,
  };
  static constexpr int kTypeMask = 0x7;
  static_assert((kName & ~kTypeMask) == 0);
  static_assert((kDoubleField & ~kTypeMask) == 0);
  static_assert((kElements & ~kTypeMask) == 0);
  static_assert((kTypedArrayLength & ~kTypeMask) == 0);
  static_assert((kStringLength & ~kTypeMask) == 0);
  static_assert((kArrayBufferViewByteLength & ~kTypeMask) == 0);
  static_assert((kArrayBufferViewDataPointer & ~kTypeMask) == 0);
  static_assert((kNone & ~kTypeMask) == 0);

  static PropertyKey DoubleField(compiler::NameRef ref) {
    return PropertyKey(ref, kDoubleField);
  }

  static PropertyKey Elements() { return PropertyKey(kElements); }

  static PropertyKey TypedArrayLength() {
    return PropertyKey(kTypedArrayLength);
  }

  static PropertyKey StringLength() { return PropertyKey(kStringLength); }
  static PropertyKey ArrayBufferViewByteLength() {
    return PropertyKey(kArrayBufferViewByteLength);
  }
  static PropertyKey ArrayBufferViewDataPointer() {
    return PropertyKey(kArrayBufferViewDataPointer);
  }

  static PropertyKey None() { return PropertyKey(kNone); }

  // Allow implicit conversion from NameRef to key, so that callers in the
  // common path can use a NameRef directly.
  // NOLINTNEXTLINE
  PropertyKey(compiler::NameRef ref) : PropertyKey(ref, kName) {}

  PropertyKey(const PropertyKey&) V8_NOEXCEPT = default;
  PropertyKey& operator=(const PropertyKey&) V8_NOEXCEPT = default;

  bool operator==(const PropertyKey& other) const {
    return data_ == other.data_;
  }
  bool operator<(const PropertyKey& other) const { return data_ < other.data_; }

  compiler::NameRef name() const {
    DCHECK(type() == kName || type() == kDoubleField);
    return compiler::NameRef(reinterpret_cast<compiler::ObjectData*>(
                                 data_ & ~static_cast<Address>(kTypeMask)),
                             false);
  }

  Type type() const { return static_cast<Type>(data_ & kTypeMask); }
  bool is_none() const { return type() == kNone; }

  Address data() const { return data_; }

 private:
  explicit PropertyKey(Type type) : data_(type) {
    DCHECK(type != kName && type != kDoubleField);
  }
  PropertyKey(compiler::NameRef ref, Type type)
      : data_(reinterpret_cast<Address>(ref.data()) | type) {
    DCHECK(type == kName || type == kDoubleField);
    DCHECK_EQ(reinterpret_cast<Address>(ref.data()) & kTypeMask, 0);
  }

  Address data_;
};

inline std::ostream& operator<<(std::ostream& os, PropertyKey key) {
  switch (key.type()) {
    case PropertyKey::kName:
      os << *key.name().object();
      break;
    case PropertyKey::kDoubleField:
      os << "DoubleField(" << *key.name().object() << ")";
      break;
    case PropertyKey::kElements:
      os << "Elements";
      break;
    case PropertyKey::kTypedArrayLength:
      os << "TypedArray length";
      break;
    case PropertyKey::kStringLength:
      os << "String length";
      break;
    case PropertyKey::kArrayBufferViewByteLength:
      os << "TypedArray/DataView byteLength";
      break;
    case PropertyKey::kArrayBufferViewDataPointer:
      os << "TypedArray/DataView data pointer";
      break;
    case PropertyKey::kNone:
      os << "None";
      break;
  }
  return os;
}

enum class IsArrayLength { kNo, kYes };

class LoadTaggedField : public FixedInputValueNodeT<1, LoadTaggedField> {
 public:
  explicit LoadTaggedField(uint64_t bitfield, const int offset, NodeType type,
                           PropertyConstness constness,
                           PropertyKey property_key,
                           IsArrayLength is_array_length,
                           compiler::OptionalMapRef stable_field_map = {})
      : Base(
            bitfield | ConstnessField::encode(constness) |
            IsArrayLengthField::encode(is_array_length == IsArrayLength::kYes)),
        offset_(offset),
        type_(type),
        property_key_(property_key),
        stable_field_map_(stable_field_map) {}

  static constexpr OpProperties kProperties = OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  int offset() const { return offset_; }
  NodeType type() const { return type_; }
  PropertyConstness constness() const {
    return ConstnessField::decode(bitfield());
  }
  bool is_const() const { return constness() == PropertyConstness::kConst; }
  PropertyKey property_key() const { return property_key_; }
  compiler::OptionalMapRef stable_field_map() const {
    return stable_field_map_;
  }
  IsArrayLength is_array_length() const {
    return IsArrayLengthField::decode(bitfield()) ? IsArrayLength::kYes
                                                  : IsArrayLength::kNo;
  }

  Range range() const {
    if (type() == NodeType::kSmi) {
      return Range::Smi();
    }
    return Range::All();
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const {
    return std::tuple{offset(),          type(),
                      constness(),       property_key(),
                      is_array_length(), stable_field_map()};
  }

 private:
  const int offset_;
  const NodeType type_;
  PropertyKey property_key_;
  compiler::OptionalMapRef stable_field_map_;
  using ConstnessField = NextBitField<PropertyConstness, 1>;
  using IsArrayLengthField = ConstnessField::Next<bool, 1>;
};

class LoadContextSlotNoCells
    : public FixedInputValueNodeT<1, LoadContextSlotNoCells> {
 public:
  explicit LoadContextSlotNoCells(uint64_t bitfield, const int offset,
                                  MaybeAssignedFlag assigned)
      : Base(bitfield | MaybeAssignedField::encode(assigned)),
        offset_(offset) {}
  static constexpr OpProperties kProperties = OpProperties::CanRead();
  DECLARE_UNOP(AnyTagged)

  int offset() const { return offset_; }
  MaybeAssignedFlag maybe_assigned() const {
    return MaybeAssignedField::decode(bitfield());
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{offset(), maybe_assigned()}; }

 private:
  const int offset_;
  using MaybeAssignedField = NextBitField<MaybeAssignedFlag, 1>;
};

class LoadContextSlot : public FixedInputValueNodeT<1, LoadContextSlot> {
 public:
  explicit LoadContextSlot(uint64_t bitfield, const int offset)
      : Base(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties = OpProperties::CanRead() |
                                              OpProperties::CanAllocate() |
                                              OpProperties::DeferredCall();
  DECLARE_INPUTS(Context)
  DECLARE_INPUT_TYPES(AnyTagged)

  int offset() const { return offset_; }
  MaybeAssignedFlag maybe_assigned() const { return kMaybeAssigned; }

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{offset()}; }

 private:
  const int offset_;
};

class LoadFloat64 : public FixedInputValueNodeT<1, LoadFloat64> {
 public:
  explicit LoadFloat64(uint64_t bitfield, int offset)
      : Base(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Float64();
  DECLARE_UNOP(AnyTagged)

  int offset() const { return offset_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{offset()}; }

 private:
  const int offset_;
};

class LoadInt32 : public FixedInputValueNodeT<1, LoadInt32> {
 public:
  explicit LoadInt32(uint64_t bitfield, int offset)
      : Base(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Int32();
  DECLARE_UNOP(AnyTagged)

  int offset() const { return offset_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{offset()}; }

 private:
  const int offset_;
};

class LoadUint32 : public FixedInputValueNodeT<1, LoadUint32> {
 public:
  explicit LoadUint32(uint64_t bitfield, int offset)
      : Base(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Uint32();
  DECLARE_UNOP(AnyTagged)

  int offset() const { return offset_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{offset()}; }

 private:
  const int offset_;
};

class LoadTaggedFieldByFieldIndex
    : public FixedInputValueNodeT<2, LoadTaggedFieldByFieldIndex> {
 public:
  explicit LoadTaggedFieldByFieldIndex(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::CanAllocate() |
                                              OpProperties::CanRead() |
                                              OpProperties::DeferredCall();
  DECLARE_INPUTS(Object, Index)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Only need to decompress the object, the index should be a Smi.
    ObjectInput().node()->SetTaggedResultNeedsDecompress();
  }
#endif

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class LoadFixedArrayElement
    : public FixedInputValueNodeT<2, LoadFixedArrayElement> {
 public:
  explicit LoadFixedArrayElement(uint64_t bitfield,
                                 LoadType type = LoadType::kUnknown)
      : Base(bitfield | LoadTypeField::encode(type)) {}

  static constexpr OpProperties kProperties = OpProperties::CanRead();
  DECLARE_INPUTS(Elements, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  NodeType type() const { return NodeTypeFromLoadType(load_type()); }
  LoadType load_type() const { return LoadTypeField::decode(bitfield()); }

  auto options() const { return std::tuple{load_type()}; }

 private:
  using LoadTypeField = NextBitField<LoadType, kLoadTypeBitSize>;
};

class EnsureWritableFastElements
    : public FixedInputValueNodeT<2, EnsureWritableFastElements> {
 public:
  explicit EnsureWritableFastElements(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::DeferredCall() |
      OpProperties::CanWrite() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Elements, Object)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ExtendPropertiesBackingStore
    : public FixedInputValueNodeT<2, ExtendPropertiesBackingStore> {
 public:
  explicit ExtendPropertiesBackingStore(uint64_t bitfield,
                                        const compiler::MapRef& old_map,
                                        int old_length)
      : Base(bitfield), old_map_(old_map), old_length_(old_length) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::CanRead() |
      OpProperties::CanWrite() | OpProperties::DeferredCall() |
      OpProperties::EagerDeopt() | OpProperties::NotIdempotent() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(PropertyArray, Object)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  const compiler::MapRef& old_map() const { return old_map_; }
  int old_length() const { return old_length_; }

 private:
  const compiler::MapRef old_map_;
  const int old_length_;
};

class MaybeGrowFastElements
    : public FixedInputValueNodeT<4, MaybeGrowFastElements> {
 public:
  explicit MaybeGrowFastElements(uint64_t bitfield, ElementsKind elements_kind)
      : Base(bitfield), elements_kind_(elements_kind) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanAllocate() | OpProperties::DeferredCall() |
      OpProperties::CanWrite() | OpProperties::EagerDeopt() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Elements, Object, Index, ElementsLength)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, Int32, Int32)

  ElementsKind elements_kind() const { return elements_kind_; }

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{elements_kind()}; }

 private:
  const ElementsKind elements_kind_;
};

class StoreFixedArrayElementWithWriteBarrier
    : public FixedInputNodeT<3, StoreFixedArrayElementWithWriteBarrier> {
 public:
  explicit StoreFixedArrayElementWithWriteBarrier(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Elements, Index, Value)
  DECLARE_INPUT_TYPES(AnyTagged, Int32, AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// StoreFixedArrayElementNoWriteBarrier never does a Deferred Call. However,
// PhiRepresentationSelector can cause some StoreFixedArrayElementNoWriteBarrier
// to become StoreFixedArrayElementWithWriteBarrier, which can do Deferred
// Calls, and thus need the register snapshot. We thus set the DeferredCall
// property in StoreFixedArrayElementNoWriteBarrier so that it's allocated with
// enough space for the register snapshot.
class StoreFixedArrayElementNoWriteBarrier
    : public FixedInputNodeT<3, StoreFixedArrayElementNoWriteBarrier> {
 public:
  explicit StoreFixedArrayElementNoWriteBarrier(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Elements, Index, Value)
  DECLARE_INPUT_TYPES(AnyTagged, Int32, AnyTagged)

  int MaxCallStackArgs() const {
    // StoreFixedArrayElementNoWriteBarrier never really does any call.
    return 0;
  }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class LoadFixedDoubleArrayElement
    : public FixedInputValueNodeT<2, LoadFixedDoubleArrayElement> {
 public:
  explicit LoadFixedDoubleArrayElement(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Float64();
  DECLARE_INPUTS(Elements, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class LoadHoleyFixedDoubleArrayElement
    : public FixedInputValueNodeT<2, LoadHoleyFixedDoubleArrayElement> {
 public:
  explicit LoadHoleyFixedDoubleArrayElement(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::HoleyFloat64();
  DECLARE_INPUTS(Elements, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

template <typename Derived, ValueRepresentation value_input_rep>
class StoreFixedDoubleArrayElementT : public FixedInputNodeT<3, Derived> {
 public:
  // Enable concise base access in derived nodes.
  using Base = StoreFixedDoubleArrayElementT;

  explicit StoreFixedDoubleArrayElementT(uint64_t bitfield)
      : FixedInputNodeT<3, Derived>(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Elements, Index, Value)
  static constexpr typename Base::InputRepresentations kInputRepresentations{
      ValueRepresentation::kAnyTagged, ValueRepresentation::kInt32,
      value_input_rep};

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class StoreFixedDoubleArrayElement
    : public StoreFixedDoubleArrayElementT<StoreFixedDoubleArrayElement,
                                           ValueRepresentation::kFloat64> {
 public:
  explicit StoreFixedDoubleArrayElement(uint64_t bitfield) : Base(bitfield) {}
};

// Writes the hole into an element, marking it absent. This is the only way a
// hole gets into an existing double array on purpose, which is what lets
// StoreFixedDoubleArrayElement mean "stores a number". The only other node
// that writes holes is UnsafeStoreHoleyFloat64, and only as an initializing
// store of HoleyFloat64Constant(hole_nan) into a freshly allocated
// FixedDoubleArray backing store.
class StoreFixedDoubleArrayHole
    : public FixedInputNodeT<2, StoreFixedDoubleArrayHole> {
 public:
  explicit StoreFixedDoubleArrayHole(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Elements, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Stores a value that can be undefined. HoleyFloat64 spells undefined in two
// ways, while an element of the array only ever spells it as the undefined
// NaN, so the store canonicalizes onto that one.
class StoreFixedHoleyDoubleArrayElement
    : public StoreFixedDoubleArrayElementT<StoreFixedHoleyDoubleArrayElement,
                                           ValueRepresentation::kHoleyFloat64> {
 public:
  explicit StoreFixedHoleyDoubleArrayElement(uint64_t bitfield)
      : Base(bitfield) {}
};

// LoadInt32DataViewElement handles loads for all integer DataView types whose
// values fit in a 32-bit signed integer (Int8, Uint8, Uint8Clamped, Int16,
// Uint16, Int32). Uint32 is handled separately by LoadUint32DataViewElement
// because the loaded uint32 value range doesn't fit in an int32, so we need to
// explicitly return a Uint32.
class LoadInt32DataViewElement
    : public FixedInputValueNodeT<4, LoadInt32DataViewElement> {
  using Base = FixedInputValueNodeT<4, LoadInt32DataViewElement>;

 public:
  explicit LoadInt32DataViewElement(uint64_t bitfield, ExternalArrayType type)
      : Base(bitfield | ExternalArrayTypeField::encode(type)) {
    DCHECK(type == ExternalArrayType::kExternalInt8Array ||
           type == ExternalArrayType::kExternalUint8Array ||
           type == ExternalArrayType::kExternalUint8ClampedArray ||
           type == ExternalArrayType::kExternalInt16Array ||
           type == ExternalArrayType::kExternalUint16Array ||
           type == ExternalArrayType::kExternalInt32Array);
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Int32();
  DECLARE_INPUTS(Object, DataPointer, Index, IsLittleEndian)
  DECLARE_INPUT_TYPES(AnyTagged, RawPtr, Int32, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{external_array_type()}; }

  ExternalArrayType external_array_type() const {
    return ExternalArrayTypeField::decode(bitfield());
  }

 private:
  using ExternalArrayTypeField = NextBitField<ExternalArrayType, 4>;
};

class LoadUint32DataViewElement
    : public FixedInputValueNodeT<4, LoadUint32DataViewElement> {
  using Base = FixedInputValueNodeT<4, LoadUint32DataViewElement>;

 public:
  explicit LoadUint32DataViewElement(
      uint64_t bitfield,
      ExternalArrayType type = ExternalArrayType::kExternalUint32Array)
      : Base(bitfield) {
    DCHECK_EQ(type, ExternalArrayType::kExternalUint32Array);
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Uint32();
  DECLARE_INPUTS(Object, DataPointer, Index, IsLittleEndian)
  DECLARE_INPUT_TYPES(AnyTagged, RawPtr, Int32, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{external_array_type()}; }

  ExternalArrayType external_array_type() const {
    return ExternalArrayType::kExternalUint32Array;
  }
};

class LoadDoubleDataViewElement
    : public FixedInputValueNodeT<4, LoadDoubleDataViewElement> {
  using Base = FixedInputValueNodeT<4, LoadDoubleDataViewElement>;

 public:
  explicit LoadDoubleDataViewElement(uint64_t bitfield, ExternalArrayType type)
      : Base(bitfield | ExternalArrayTypeField::encode(type)) {
    DCHECK(type == ExternalArrayType::kExternalFloat16Array ||
           type == ExternalArrayType::kExternalFloat32Array ||
           type == ExternalArrayType::kExternalFloat64Array);
  }

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Float64();
  DECLARE_INPUTS(Object, DataPointer, Index, IsLittleEndian)
  DECLARE_INPUT_TYPES(AnyTagged, RawPtr, Int32, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{external_array_type()}; }

  ExternalArrayType external_array_type() const {
    return ExternalArrayTypeField::decode(bitfield());
  }

 private:
  using ExternalArrayTypeField = NextBitField<ExternalArrayType, 4>;
};

namespace detail {
template <ValueRepresentation kRepr>
inline Range TypedArrayElementRange(ElementsKind kind) {
  if constexpr (kRepr == ValueRepresentation::kInt32) {
    return Range::Int32();
  } else if constexpr (kRepr == ValueRepresentation::kUint32) {
    switch (kind) {
      case UINT8_ELEMENTS:
      case UINT8_CLAMPED_ELEMENTS:
        return Range(0, kMaxUInt8);
      case UINT16_ELEMENTS:
        return Range(0, kMaxUInt16);
      case UINT32_ELEMENTS:
        return Range::Uint32();
      default:
        UNREACHABLE();
    }
  } else {
    return Range::All();
  }
}
}  // namespace detail

#define LOAD_TYPED_ARRAY(name, properties, ...)                        \
  class name : public FixedInputValueNodeT<2, name> {                  \
   public:                                                             \
    explicit name(uint64_t bitfield, ElementsKind elements_kind)       \
        : Base(bitfield), elements_kind_(elements_kind) {              \
      DCHECK(elements_kind ==                                          \
             v8::internal::compiler::turboshaft::any_of(__VA_ARGS__)); \
    }                                                                  \
                                                                       \
    static constexpr OpProperties kProperties =                        \
        OpProperties::CanRead() | properties;                          \
    DECLARE_INPUTS(Object, Index)                                      \
    DECLARE_INPUT_TYPES(AnyTagged, Int32)                              \
                                                                       \
    Range range() const {                                              \
      return detail::TypedArrayElementRange<                           \
          kProperties.value_representation()>(elements_kind_);         \
    }                                                                  \
    void SetValueLocationConstraints();                                \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);       \
                                                                       \
    auto options() const { return std::tuple{elements_kind_}; }        \
                                                                       \
    ElementsKind elements_kind() const { return elements_kind_; }      \
                                                                       \
   private:                                                            \
    ElementsKind elements_kind_;                                       \
  };

LOAD_TYPED_ARRAY(LoadSignedIntTypedArrayElement, OpProperties::Int32(),
                 INT8_ELEMENTS, INT16_ELEMENTS, INT32_ELEMENTS)

LOAD_TYPED_ARRAY(LoadUnsignedIntTypedArrayElement, OpProperties::Uint32(),
                 UINT8_ELEMENTS, UINT8_CLAMPED_ELEMENTS, UINT16_ELEMENTS,
                 UINT16_ELEMENTS, UINT32_ELEMENTS)

LOAD_TYPED_ARRAY(LoadDoubleTypedArrayElement, OpProperties::Float64(),
                 FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS)

#undef LOAD_TYPED_ARRAY

#define LOAD_CONSTANT_TYPED_ARRAY(name, properties, ...)                      \
  class name : public FixedInputValueNodeT<1, name> {                         \
   public:                                                                    \
    explicit name(uint64_t bitfield, compiler::JSTypedArrayRef typed_array,   \
                  ElementsKind elements_kind)                                 \
        : Base(bitfield),                                                     \
          typed_array_(typed_array),                                          \
          elements_kind_(elements_kind) {                                     \
      DCHECK(elements_kind ==                                                 \
             v8::internal::compiler::turboshaft::any_of(__VA_ARGS__));        \
    }                                                                         \
                                                                              \
    static constexpr OpProperties kProperties =                               \
        OpProperties::CanRead() | properties;                                 \
    DECLARE_INPUTS(Index)                                                     \
    DECLARE_INPUT_TYPES(Int32)                                                \
                                                                              \
    Range range() const {                                                     \
      return detail::TypedArrayElementRange<                                  \
          kProperties.value_representation()>(elements_kind_);                \
    }                                                                         \
    void SetValueLocationConstraints();                                       \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);              \
                                                                              \
    auto options() const { return std::tuple{typed_array_, elements_kind_}; } \
                                                                              \
    ElementsKind elements_kind() const { return elements_kind_; }             \
    compiler::JSTypedArrayRef typed_array() const { return typed_array_; }    \
                                                                              \
   private:                                                                   \
    compiler::JSTypedArrayRef typed_array_;                                   \
    ElementsKind elements_kind_;                                              \
  };

LOAD_CONSTANT_TYPED_ARRAY(LoadSignedIntConstantTypedArrayElement,
                          OpProperties::Int32(), INT8_ELEMENTS, INT16_ELEMENTS,
                          INT32_ELEMENTS)

LOAD_CONSTANT_TYPED_ARRAY(LoadUnsignedIntConstantTypedArrayElement,
                          OpProperties::Uint32(), UINT8_ELEMENTS,
                          UINT8_CLAMPED_ELEMENTS, UINT16_ELEMENTS,
                          UINT16_ELEMENTS, UINT32_ELEMENTS)

LOAD_CONSTANT_TYPED_ARRAY(LoadDoubleConstantTypedArrayElement,
                          OpProperties::Float64(), FLOAT16_ELEMENTS,
                          FLOAT32_ELEMENTS, FLOAT64_ELEMENTS)

#undef LOAD_CONSTANT_TYPED_ARRAY

#define STORE_TYPED_ARRAY(name, properties, type, ...)                 \
  class name : public FixedInputNodeT<3, name> {                       \
   public:                                                             \
    explicit name(uint64_t bitfield, ElementsKind elements_kind)       \
        : Base(bitfield), elements_kind_(elements_kind) {              \
      DCHECK(elements_kind ==                                          \
             v8::internal::compiler::turboshaft::any_of(__VA_ARGS__)); \
    }                                                                  \
                                                                       \
    static constexpr OpProperties kProperties = properties;            \
    DECLARE_INPUTS(Object, Index, Value)                               \
    DECLARE_INPUT_TYPES(AnyTagged, Int32, type)                        \
                                                                       \
    void SetValueLocationConstraints();                                \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);       \
    void PrintParams(std::ostream&) const {}                           \
                                                                       \
    ElementsKind elements_kind() const { return elements_kind_; }      \
                                                                       \
   private:                                                            \
    ElementsKind elements_kind_;                                       \
  };

STORE_TYPED_ARRAY(StoreIntTypedArrayElement, OpProperties::CanWrite(), Int32,
                  INT8_ELEMENTS, INT16_ELEMENTS, INT32_ELEMENTS, UINT8_ELEMENTS,
                  UINT8_CLAMPED_ELEMENTS, UINT16_ELEMENTS, UINT16_ELEMENTS,
                  UINT32_ELEMENTS)
STORE_TYPED_ARRAY(StoreDoubleTypedArrayElement, OpProperties::CanWrite(),
                  Float64, FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS)
#undef STORE_TYPED_ARRAY

#define STORE_CONSTANT_TYPED_ARRAY(name, properties, type, ...)             \
  class name : public FixedInputNodeT<2, name> {                            \
   public:                                                                  \
    explicit name(uint64_t bitfield, compiler::JSTypedArrayRef typed_array, \
                  ElementsKind elements_kind)                               \
        : Base(bitfield),                                                   \
          typed_array_(typed_array),                                        \
          elements_kind_(elements_kind) {                                   \
      DCHECK(elements_kind ==                                               \
             v8::internal::compiler::turboshaft::any_of(__VA_ARGS__));      \
    }                                                                       \
                                                                            \
    static constexpr OpProperties kProperties = properties;                 \
    DECLARE_INPUTS(Index, Value)                                            \
    DECLARE_INPUT_TYPES(Int32, type)                                        \
                                                                            \
    void SetValueLocationConstraints();                                     \
    void GenerateCode(MaglevAssembler*, const ProcessingState&);            \
    void PrintParams(std::ostream&) const {}                                \
                                                                            \
    ElementsKind elements_kind() const { return elements_kind_; }           \
    compiler::JSTypedArrayRef typed_array() const { return typed_array_; }  \
                                                                            \
   private:                                                                 \
    compiler::JSTypedArrayRef typed_array_;                                 \
    ElementsKind elements_kind_;                                            \
  };

STORE_CONSTANT_TYPED_ARRAY(StoreIntConstantTypedArrayElement,
                           OpProperties::CanWrite(), Int32, INT8_ELEMENTS,
                           INT16_ELEMENTS, INT32_ELEMENTS, UINT8_ELEMENTS,
                           UINT8_CLAMPED_ELEMENTS, UINT16_ELEMENTS,
                           UINT16_ELEMENTS, UINT32_ELEMENTS)
STORE_CONSTANT_TYPED_ARRAY(StoreDoubleConstantTypedArrayElement,
                           OpProperties::CanWrite(), Float64, FLOAT16_ELEMENTS,
                           FLOAT32_ELEMENTS, FLOAT64_ELEMENTS)
#undef STORE_CONSTANT_TYPED_ARRAY

// StoreInt32DataViewElement handles stores for all integer DataView types
// (Int8, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32).
// In JavaScript, all integer DataView setters (including Uint8/Uint16/Uint32)
// perform ToNumber and truncate the value to 32 bits (ToInt32 / ToUint32).
// Since truncation and memory store of the lower 8, 16, or 32 bits write the
// exact same bit pattern regardless of signedness, a single Int32 store node
// can represent all integer stores without needing a separate StoreUint32 node.
class StoreInt32DataViewElement
    : public FixedInputNodeT<5, StoreInt32DataViewElement> {
  using Base = FixedInputNodeT<5, StoreInt32DataViewElement>;

 public:
  explicit StoreInt32DataViewElement(uint64_t bitfield, ExternalArrayType type)
      : Base(bitfield | ExternalArrayTypeField::encode(type)) {
    DCHECK(type == ExternalArrayType::kExternalInt8Array ||
           type == ExternalArrayType::kExternalUint8Array ||
           type == ExternalArrayType::kExternalUint8ClampedArray ||
           type == ExternalArrayType::kExternalInt16Array ||
           type == ExternalArrayType::kExternalUint16Array ||
           type == ExternalArrayType::kExternalInt32Array ||
           type == ExternalArrayType::kExternalUint32Array);
  }

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Object, DataPointer, Index, Value, IsLittleEndian)
  DECLARE_INPUT_TYPES(AnyTagged, RawPtr, Int32, Int32, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{external_array_type()}; }

  ExternalArrayType external_array_type() const {
    return ExternalArrayTypeField::decode(bitfield());
  }

 private:
  using ExternalArrayTypeField = NextBitField<ExternalArrayType, 4>;
};

class StoreDoubleDataViewElement
    : public FixedInputNodeT<5, StoreDoubleDataViewElement> {
  using Base = FixedInputNodeT<5, StoreDoubleDataViewElement>;

 public:
  explicit StoreDoubleDataViewElement(uint64_t bitfield, ExternalArrayType type)
      : Base(bitfield | ExternalArrayTypeField::encode(type)) {
    DCHECK(type == ExternalArrayType::kExternalFloat16Array ||
           type == ExternalArrayType::kExternalFloat32Array ||
           type == ExternalArrayType::kExternalFloat64Array);
  }

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Object, DataPointer, Index, Value, IsLittleEndian)
  DECLARE_INPUT_TYPES(AnyTagged, RawPtr, Int32, Float64, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{external_array_type()}; }

  ExternalArrayType external_array_type() const {
    return ExternalArrayTypeField::decode(bitfield());
  }

 private:
  using ExternalArrayTypeField = NextBitField<ExternalArrayType, 4>;
};

template <typename Derived, ValueRepresentation value_input_rep>
class StoreInt32T : public FixedInputNodeT<2, Derived> {
  static_assert(value_input_rep == ValueRepresentation::kInt32 ||
                value_input_rep == ValueRepresentation::kUint32);

 public:
  using Base = StoreInt32T;

  explicit StoreInt32T(uint64_t bitfield, int offset)
      : FixedInputNodeT<2, Derived>(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Object, Value)
  static constexpr typename Base::InputRepresentations kInputRepresentations{
      ValueRepresentation::kAnyTagged, value_input_rep};

  int offset() const { return offset_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const int offset_;
};

class StoreInt32 : public StoreInt32T<StoreInt32, ValueRepresentation::kInt32> {
 public:
  explicit StoreInt32(uint64_t bitfield, int offset) : Base(bitfield, offset) {}
};

class StoreUint32
    : public StoreInt32T<StoreUint32, ValueRepresentation::kUint32> {
 public:
  explicit StoreUint32(uint64_t bitfield, int offset)
      : Base(bitfield, offset) {}
};

// Raw 64 bit field store parameterized by input representation. Unlike
// StoreFixedHoleyDoubleArrayElement, UnsafeStoreHoleyFloat64 does not convert
// hole NaNs to undefined NaNs; it stores the raw bits as is, so it can
// initialize holes in FixedDoubleArray backing stores.
template <typename Derived, ValueRepresentation value_input_rep>
class StoreFloat64T : public FixedInputNodeT<2, Derived> {
  static_assert(value_input_rep == ValueRepresentation::kFloat64 ||
                value_input_rep == ValueRepresentation::kHoleyFloat64);

 public:
  using Base = StoreFloat64T;

  explicit StoreFloat64T(uint64_t bitfield, int offset)
      : FixedInputNodeT<2, Derived>(bitfield), offset_(offset) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Object, Value)
  static constexpr typename Base::InputRepresentations kInputRepresentations{
      ValueRepresentation::kAnyTagged, value_input_rep};

  int offset() const { return offset_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const int offset_;
};

enum class StoreFloat64Mode : uint8_t {
  kDefault,
  kInitializing,
  kInitializingSilenced,
};

class StoreFloat64
    : public StoreFloat64T<StoreFloat64, ValueRepresentation::kFloat64> {
 public:
  explicit StoreFloat64(uint64_t bitfield, int offset,
                        StoreFloat64Mode mode = StoreFloat64Mode::kDefault)
      : Base(ModeField::update(bitfield, mode), offset) {}

  StoreFloat64Mode mode() const { return ModeField::decode(bitfield()); }
  bool is_initializing() const { return mode() != StoreFloat64Mode::kDefault; }
  bool needs_nan_silencing() const {
    return mode() == StoreFloat64Mode::kInitializingSilenced &&
           ValueInput().node()->UnwrapAliases()->MayBeHoleOrUndefinedNan();
  }

 private:
  using ModeField = NextBitField<StoreFloat64Mode, 2>;
};

// Initializes an element of a freshly allocated holey FixedDoubleArray. Unlike
// StoreFixedHoleyDoubleArrayElement, this does NOT convert hole NaNs to
// undefined NaNs: it writes the raw bits as is, so a hole NaN stays a hole (and
// a dynamic HoleyFloat64 hole representing `undefined` would become an array
// hole; see VerifyInputs).
class UnsafeStoreHoleyFloat64
    : public StoreFloat64T<UnsafeStoreHoleyFloat64,
                           ValueRepresentation::kHoleyFloat64> {
 public:
  explicit UnsafeStoreHoleyFloat64(uint64_t bitfield, int offset)
      : Base(bitfield, offset) {}

  void VerifyInputs() const;
};

enum class StoreTaggedMode : uint8_t {
  kDefault,
  kDefaultToContext,
  kInitializing,
  kInitializingToContext,
  kTransitioning,
};
inline bool IsInitializing(StoreTaggedMode mode) {
  return mode == StoreTaggedMode::kInitializing ||
         mode == StoreTaggedMode::kInitializingToContext;
}
inline bool IsInitializingOrTransitioning(StoreTaggedMode mode) {
  return IsInitializing(mode) || mode == StoreTaggedMode::kTransitioning;
}
inline bool IsDefaultStoreToContext(StoreTaggedMode mode) {
  return mode == StoreTaggedMode::kDefaultToContext ||
         mode == StoreTaggedMode::kInitializingToContext;
}

class StoreTaggedFieldNoWriteBarrier
    : public FixedInputNodeT<2, StoreTaggedFieldNoWriteBarrier> {
 public:
  explicit StoreTaggedFieldNoWriteBarrier(
      uint64_t bitfield, int offset, StoreTaggedMode store_mode,
      PropertyKey property_key = PropertyKey::None(),
      MaybeAssignedFlag maybe_assigned = kMaybeAssigned)
      : Base(
            bitfield |
            InitializingOrTransitioningField::encode(
                IsInitializingOrTransitioning(store_mode)) |
            IsInitializingField::encode(IsInitializing(store_mode)) |
            IsStoreToContextField::encode(IsDefaultStoreToContext(store_mode)) |
            MaybeAssignedField::encode(maybe_assigned)),
        offset_(offset),
        property_key_(property_key) {}

  // StoreTaggedFieldNoWriteBarrier never does a Deferred Call. However,
  // PhiRepresentationSelector can cause some StoreTaggedFieldNoWriteBarrier to
  // become StoreTaggedFieldWithWriteBarrier, which can do Deferred Calls, and
  // thus need the register snapshot. We thus set the DeferredCall property in
  // StoreTaggedFieldNoWriteBarrier so that it's allocated with enough space for
  // the register snapshot.
  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Object, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int offset() const { return offset_; }
  bool initializing_or_transitioning() const {
    return InitializingOrTransitioningField::decode(bitfield());
  }
  // TODO(crbug.com/582696367): Remove once Turbolev escape analysis replaces
  // Maglev escape analysis.
  bool is_initializing() const {
    return IsInitializingField::decode(bitfield());
  }
  bool is_store_to_context() const {
    return IsStoreToContextField::decode(bitfield());
  }
  MaybeAssignedFlag maybe_assigned() const {
    return MaybeAssignedField::decode(bitfield());
  }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    ObjectInput().node()->SetTaggedResultNeedsDecompress();
    // Don't need to decompress value to store it.
  }
#endif

  int MaxCallStackArgs() const {
    // StoreTaggedFieldNoWriteBarrier never really does any call.
    return 0;
  }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  void VerifyInputs() const;

  PropertyKey property_key() const { return property_key_; }

 private:
  using InitializingOrTransitioningField = NextBitField<bool, 1>;
  using IsInitializingField = InitializingOrTransitioningField::Next<bool, 1>;
  using IsStoreToContextField = IsInitializingField::Next<bool, 1>;
  using MaybeAssignedField = IsStoreToContextField::Next<MaybeAssignedFlag, 1>;

  const int offset_;
  const PropertyKey property_key_;
};

class StoreMap : public FixedInputNodeT<1, StoreMap> {
 public:
  enum class Kind {
    kInitializing,
    kInlinedAllocation,
    kTransitioning,
  };
  explicit StoreMap(uint64_t bitfield, compiler::MapRef map, Kind kind);

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  compiler::MapRef map() const { return map_; }
  Kind kind() const { return KindField::decode(bitfield()); }
  V8_EXPORT_PRIVATE bool NoWriteBarrier() const;

  bool is_transitioning() const {
    switch (kind()) {
      case Kind::kInitializing:
      case Kind::kInlinedAllocation:
        return false;
      case Kind::kTransitioning:
        return true;
    }
    UNREACHABLE();
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using KindField = NextBitField<Kind, 3>;
  using MapInReadOnlySpaceField = KindField::Next<bool, 1>;
  const compiler::MapRef map_;
};
std::ostream& operator<<(std::ostream& os, StoreMap::Kind);

class StoreTaggedFieldWithWriteBarrier
    : public FixedInputNodeT<2, StoreTaggedFieldWithWriteBarrier> {
 public:
  explicit StoreTaggedFieldWithWriteBarrier(
      uint64_t bitfield, int offset, StoreTaggedMode store_mode,
      bool value_can_be_smi, PropertyKey property_key = PropertyKey::None(),
      MaybeAssignedFlag maybe_assigned = kMaybeAssigned)
      : Base(
            bitfield |
            InitializingOrTransitioningField::encode(
                IsInitializingOrTransitioning(store_mode)) |
            IsInitializingField::encode(IsInitializing(store_mode)) |
            IsStoreToContextField::encode(IsDefaultStoreToContext(store_mode)) |
            MaybeAssignedField::encode(maybe_assigned) |
            ValueCanBeSmiField::encode(value_can_be_smi)),
        offset_(offset),
        property_key_(property_key) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Object, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int offset() const { return offset_; }
  bool initializing_or_transitioning() const {
    return InitializingOrTransitioningField::decode(bitfield());
  }
  // TODO(crbug.com/582696367): Remove once Turbolev escape analysis replaces
  // Maglev escape analysis.
  bool is_initializing() const {
    return IsInitializingField::decode(bitfield());
  }
  bool is_store_to_context() const {
    return IsStoreToContextField::decode(bitfield());
  }
  MaybeAssignedFlag maybe_assigned() const {
    return MaybeAssignedField::decode(bitfield());
  }
  StoreTaggedMode store_mode() const {
    if (initializing_or_transitioning()) {
      return is_store_to_context() ? StoreTaggedMode::kInitializingToContext
                                   : StoreTaggedMode::kInitializing;
    }
    return is_store_to_context() ? StoreTaggedMode::kDefaultToContext
                                 : StoreTaggedMode::kDefault;
  }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    ObjectInput().node()->SetTaggedResultNeedsDecompress();
    // Don't need to decompress value to store it.
  }
#endif

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  bool value_can_be_smi() const {
    return ValueCanBeSmiField::decode(bitfield());
  }
  void set_can_be_smi(bool value) {
    set_bitfield(ValueCanBeSmiField::update(bitfield(), value));
  }

  PropertyKey property_key() const { return property_key_; }

 private:
  using InitializingOrTransitioningField = NextBitField<bool, 1>;
  using IsInitializingField = InitializingOrTransitioningField::Next<bool, 1>;
  using IsStoreToContextField = IsInitializingField::Next<bool, 1>;
  using MaybeAssignedField = IsStoreToContextField::Next<MaybeAssignedFlag, 1>;
  using ValueCanBeSmiField = MaybeAssignedField::Next<bool, 1>;

  const int offset_;
  const PropertyKey property_key_;
};

class StoreSmiContextCell : public FixedInputNodeT<2, StoreSmiContextCell> {
 public:
  explicit StoreSmiContextCell(uint64_t bitfield, compiler::ContextRef context,
                               int slot_offset)
      : Base(bitfield), context_(context), slot_offset_(slot_offset) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Cell, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  compiler::ContextRef context() const { return context_; }
  int slot_offset() const { return slot_offset_; }
  MaybeAssignedFlag maybe_assigned() const { return kMaybeAssigned; }

  int offset() const { return offsetof(ContextCell, tagged_value_); }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    CellInput().node()->SetTaggedResultNeedsDecompress();
    // Don't need to decompress values to store.
  }
#endif

  int MaxCallStackArgs() const {
    // StoreTaggedFieldNoWriteBarrier never really does any call.
    return 0;
  }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::ContextRef context_;
  const int slot_offset_;
};

class StoreInt32ContextCell : public FixedInputNodeT<2, StoreInt32ContextCell> {
 public:
  explicit StoreInt32ContextCell(uint64_t bitfield,
                                 compiler::ContextRef context, int slot_offset)
      : Base(bitfield), context_(context), slot_offset_(slot_offset) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Cell, Value)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  compiler::ContextRef context() const { return context_; }
  int slot_offset() const { return slot_offset_; }
  MaybeAssignedFlag maybe_assigned() const { return kMaybeAssigned; }

  int offset() const { return offsetof(ContextCell, double_value_); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::ContextRef context_;
  const int slot_offset_;
};

class StoreFloat64ContextCell
    : public FixedInputNodeT<2, StoreFloat64ContextCell> {
 public:
  explicit StoreFloat64ContextCell(uint64_t bitfield,
                                   compiler::ContextRef context,
                                   int slot_offset)
      : Base(bitfield), context_(context), slot_offset_(slot_offset) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
  DECLARE_INPUTS(Cell, Value)
  DECLARE_INPUT_TYPES(AnyTagged, Float64)

  compiler::ContextRef context() const { return context_; }
  int slot_offset() const { return slot_offset_; }
  MaybeAssignedFlag maybe_assigned() const { return kMaybeAssigned; }

  int offset() const { return offsetof(ContextCell, double_value_); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::ContextRef context_;
  const int slot_offset_;
};

class StoreContextSlotWithWriteBarrier
    : public FixedInputNodeT<2, StoreContextSlotWithWriteBarrier> {
 public:
  explicit StoreContextSlotWithWriteBarrier(uint64_t bitfield, int index)
      : Base(bitfield), index_(index) {}

  static constexpr OpProperties kProperties = OpProperties::CanWrite() |
                                              OpProperties::DeferredCall() |
                                              OpProperties::LazyDeopt();
  DECLARE_INPUTS(Context, NewValue)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int offset() const { return Context::OffsetOfElementAt(index()); }
  int index() const { return index_; }
  MaybeAssignedFlag maybe_assigned() const { return kMaybeAssigned; }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    ContextInput().node()->SetTaggedResultNeedsDecompress();
    NewValueInput().node()->SetTaggedResultNeedsDecompress();
  }
#endif

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const int index_;
};

class StoreTrustedPointerFieldWithWriteBarrier
    : public FixedInputNodeT<2, StoreTrustedPointerFieldWithWriteBarrier> {
 public:
  explicit StoreTrustedPointerFieldWithWriteBarrier(uint64_t bitfield,
                                                    int offset,
                                                    TrustedPointerTag tag,
                                                    StoreTaggedMode store_mode)
      : Base(bitfield |
             InitializingOrTransitioningField::encode(
                 IsInitializingOrTransitioning(store_mode)) |
             IsInitializingField::encode(IsInitializing(store_mode))),
        offset_(offset),
        tag_(tag) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Object, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int offset() const { return offset_; }
  TrustedPointerTag tag() const { return tag_; }
  bool initializing_or_transitioning() const {
    return InitializingOrTransitioningField::decode(bitfield());
  }
  // TODO(crbug.com/582696367): Remove once Turbolev escape analysis replaces
  // Maglev escape analysis.
  bool is_initializing() const {
    return IsInitializingField::decode(bitfield());
  }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    ObjectInput().node()->SetTaggedResultNeedsDecompress();
    // value is never compressed.
  }
#endif

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using InitializingOrTransitioningField = NextBitField<bool, 1>;
  using IsInitializingField = InitializingOrTransitioningField::Next<bool, 1>;

  const int offset_;
  const TrustedPointerTag tag_;
};

// TODO(crbug.com/582696367): Remove once Turbolev escape analysis replaces
// Maglev escape analysis.
inline bool IsInlinedAllocationInitializingStore(const Node* node) {
  switch (node->opcode()) {
    case Opcode::kStoreMap:
      return node->Cast<StoreMap>()->kind() ==
             StoreMap::Kind::kInlinedAllocation;
    case Opcode::kStoreTaggedFieldNoWriteBarrier:
      return node->Cast<StoreTaggedFieldNoWriteBarrier>()->is_initializing();
    case Opcode::kStoreTaggedFieldWithWriteBarrier:
      return node->Cast<StoreTaggedFieldWithWriteBarrier>()->is_initializing();
    case Opcode::kStoreTrustedPointerFieldWithWriteBarrier:
      return node->Cast<StoreTrustedPointerFieldWithWriteBarrier>()
          ->is_initializing();
    case Opcode::kStoreFloat64:
      return node->Cast<StoreFloat64>()->is_initializing();
    // Only emitted by MaglevReducer::BuildInitializeStore.
    case Opcode::kStoreInt32:
    case Opcode::kStoreUint32:
    case Opcode::kUnsafeStoreHoleyFloat64:
      return true;
    default:
      return false;
  }
}

class LoadGlobal : public FixedInputValueNodeT<1, LoadGlobal> {
 public:
  explicit LoadGlobal(uint64_t bitfield, compiler::NameRef name,
                      const compiler::FeedbackSource& feedback,
                      TypeofMode typeof_mode)
      : Base(bitfield),
        name_(name),
        feedback_(feedback),
        typeof_mode_(typeof_mode) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context)
  DECLARE_INPUT_TYPES(AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }
  TypeofMode typeof_mode() const { return typeof_mode_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
  const TypeofMode typeof_mode_;
};

class StoreGlobal : public FixedInputValueNodeT<2, StoreGlobal> {
 public:
  explicit StoreGlobal(uint64_t bitfield, compiler::NameRef name,
                       const compiler::FeedbackSource& feedback)
      : Base(bitfield), name_(name), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
};

class UpdateJSArrayLength
    : public FixedInputValueNodeT<3, UpdateJSArrayLength> {
 public:
  explicit UpdateJSArrayLength(uint64_t bitfield) : Base(bitfield) {}

  // TODO(pthier): Use a more natural order once we can define the result
  // register to be equal to any input register.
  // The current order avoids any extra moves in the common case where index is
  // less than length
  static constexpr OpProperties kProperties =
      OpProperties::CanWrite() | OpProperties::TaggedSignedValue();
  DECLARE_INPUTS(Length, Object, Index)
  DECLARE_INPUT_TYPES(Int32, AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class LoadNamedGeneric : public FixedInputValueNodeT<2, LoadNamedGeneric> {
 public:
  explicit LoadNamedGeneric(uint64_t bitfield, compiler::NameRef name,
                            const compiler::FeedbackSource& feedback)
      : Base(bitfield), name_(name), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
};

class LoadNamedFromSuperGeneric
    : public FixedInputValueNodeT<3, LoadNamedFromSuperGeneric> {
 public:
  explicit LoadNamedFromSuperGeneric(uint64_t bitfield, compiler::NameRef name,
                                     const compiler::FeedbackSource& feedback)
      : Base(bitfield), name_(name), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Receiver, LookupStartObject)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
};

class LoadDictionaryField
    : public FixedInputValueNodeT<3, LoadDictionaryField> {
 public:
  explicit LoadDictionaryField(uint64_t bitfield, compiler::NameRef name,
                               int dictionary_index,
                               compiler::FeedbackSource feedback, bool is_super)
      : Base(bitfield),
        name_(name),
        dictionary_index_(dictionary_index),
        feedback_(feedback),
        is_super_(is_super) {
    set_temporaries_needed(3);
  }

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::DeferredCall();

  DECLARE_INPUTS(Context, Object, Receiver)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler* masm, const ProcessingState& state);
  void PrintParams(std::ostream& os) const;

  compiler::NameRef name() const { return name_; }
  int dictionary_index() const { return dictionary_index_; }
  compiler::FeedbackSource feedback() const { return feedback_; }
  bool is_super() const { return is_super_; }

  auto options() const {
    return std::tuple{name_, dictionary_index_, feedback_, is_super_};
  }

 private:
  const compiler::NameRef name_;
  const int dictionary_index_;
  const compiler::FeedbackSource feedback_;
  const bool is_super_;
};

class SetNamedGeneric : public FixedInputValueNodeT<3, SetNamedGeneric> {
 public:
  explicit SetNamedGeneric(uint64_t bitfield, compiler::NameRef name,
                           const compiler::FeedbackSource& feedback)
      : Base(bitfield), name_(name), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
};

class LoadEnumCacheLength
    : public FixedInputValueNodeT<1, LoadEnumCacheLength> {
 public:
  explicit LoadEnumCacheLength(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Int32();
  DECLARE_INPUTS(Map)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class StringAt : public FixedInputValueNodeT<2, StringAt> {
 public:
  explicit StringAt(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::CanAllocate() |
      OpProperties::DeferredCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(String, Index)
  DECLARE_INPUT_TYPES(AnyTagged, Int32)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};


class StringLength : public FixedInputValueNodeT<1, StringLength> {
 public:
  explicit StringLength(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Int32();
  DECLARE_INPUTS(String)
  DECLARE_INPUT_TYPES(AnyTagged)

  Range range() const { return Range(0, String::kMaxLength); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Whether the quick-check filters in a RegExpData prove that its regexp cannot
// match at index 0 of the subject string. Mirrors
// RegExpData::QuickCheckRejects, and like it never rejects when in doubt.
class RegExpDataQuickCheckRejects
    : public FixedInputValueNodeT<2, RegExpDataQuickCheckRejects> {
 public:
  explicit RegExpDataQuickCheckRejects(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::Int32();
  DECLARE_INPUTS(Data, Subject)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Whether the quick-check filters prove that a fast regexp builtin finds no
// match of the regexp in the subject, given that the regexp's lastIndex is
// {LastIndex}. On a reject, it resets the lastIndex of a global or sticky
// regexp, as the builtin would.
class RegExpExecQuickCheckRejects
    : public FixedInputValueNodeT<3, RegExpExecQuickCheckRejects> {
 public:
  enum class Mode {
    // RegExpBuiltinExec: starts at {LastIndex} for a global or sticky regexp
    // and at 0 otherwise.
    kExec,
    // RegExpMatchFast: as kExec, except that a global regexp starts at 0.
    kMatch,
  };

  explicit RegExpExecQuickCheckRejects(uint64_t bitfield, Mode mode)
      : Base(bitfield | ModeField::encode(mode)) {}

  static constexpr OpProperties kProperties = OpProperties::CanRead() |
                                              OpProperties::CanWrite() |
                                              OpProperties::Int32();
  DECLARE_INPUTS(RegExp, Subject, LastIndex)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  auto options() const { return std::tuple{mode()}; }

  Mode mode() const { return ModeField::decode(bitfield()); }

 private:
  using ModeField = NextBitField<Mode, 1>;
};

class StringIndexOf : public FixedInputValueNodeT<3, StringIndexOf> {
 public:
  explicit StringIndexOf(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::CanRead() | OpProperties::TaggedSignedValue();

  int MaxCallStackArgs() const { return 0; }

  DECLARE_INPUTS(String, SearchString, Position)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

#ifdef V8_INTL_SUPPORT
class StringLocaleCompareIntl
    : public FixedInputValueNodeT<4, StringLocaleCompareIntl> {
 public:
  explicit StringLocaleCompareIntl(uint64_t bitfield) : Base(bitfield) {}

  // CanCallUserCode covers ToString conversion of receiver/compareString
  // performed by the localeCompare builtin on bailout.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanCallUserCode() |
      OpProperties::CanAllocate() | OpProperties::LazyDeopt() |
      OpProperties::CanThrow() | OpProperties::TaggedSignedValue();

  int MaxCallStackArgs() const { return 0; }

  DECLARE_INPUTS(LocaleCompareFn, Left, Right, Locales)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class StringToLowerCaseIntl
    : public FixedInputValueNodeT<1, StringToLowerCaseIntl> {
 public:
  explicit StringToLowerCaseIntl(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanThrow() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const { return 0; }

  DECLARE_INPUTS(String)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};

class StringToUpperCaseIntl
    : public FixedInputValueNodeT<1, StringToUpperCaseIntl> {
 public:
  explicit StringToUpperCaseIntl(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanThrow() |
      OpProperties::TaggedPointerValue();

  int MaxCallStackArgs() const { return 1; }

  DECLARE_INPUTS(String)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};
#endif  // V8_INTL_SUPPORT

class StringConcat : public FixedInputValueNodeT<2, StringConcat> {
 public:
  using MinLengthField = NextBitField<uint32_t, 8>;
  static constexpr uint32_t kNoMinLength = MinLengthField::kMax;
  static_assert(kNoMinLength > ConsString::kMinLength);

  explicit StringConcat(uint64_t bitfield)
      : Base(bitfield | MinLengthField::encode(kNoMinLength)) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::LazyDeopt() | OpProperties::CanThrow() |
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }

  template <typename Cb>
  uint32_t MinLength(const Cb& Compute) {
    uint32_t cur = MinLengthField::decode(bitfield());
    if (cur == kNoMinLength) {
      cur = Compute();
      if (cur >= kNoMinLength) {
        cur = kNoMinLength - 1;
      }
      set_bitfield(MinLengthField::update(bitfield(), cur));
    }
    return cur;
  }
};

/*
 * This instruction takes two string map inputs and returns the result map that
 * is required for a cons string of these two inputs types (i.e.,
 * Const(One|Two)ByteStringMap).
 *
 * TODO(olivf): Remove this instruction and instead select the result map using
 * normal branches. This needs allocation folding support across the resulting
 * sub-graph.
 *
 */
class ConsStringMap : public FixedInputValueNodeT<2, ConsStringMap> {
 public:
  explicit ConsStringMap(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_BINOP(AnyTagged, AnyTagged)

#ifdef V8_STATIC_ROOTS
  void MarkTaggedInputsAsDecompressing() const {
    // Not needed as we just check some bits on the map ptr.
  }
#endif

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class UnwrapStringWrapper
    : public FixedInputValueNodeT<1, UnwrapStringWrapper> {
 public:
  explicit UnwrapStringWrapper(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_UNOP(AnyTagged)

  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  NodeType type() const { return NodeType::kString; }
};

class DefineNamedOwnGeneric
    : public FixedInputValueNodeT<3, DefineNamedOwnGeneric> {
 public:
  explicit DefineNamedOwnGeneric(uint64_t bitfield, compiler::NameRef name,
                                 bool in_literal,
                                 const compiler::FeedbackSource& feedback)
      : Base(bitfield | InLiteralField::encode(in_literal)),
        name_(name),
        feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  compiler::NameRef name() const { return name_; }
  compiler::FeedbackSource feedback() const { return feedback_; }

  bool in_literal() const { return InLiteralField::decode(bitfield()); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using InLiteralField = NextBitField<bool, 1>;
  const compiler::NameRef name_;
  const compiler::FeedbackSource feedback_;
};

class StoreInArrayLiteralGeneric
    : public FixedInputValueNodeT<4, StoreInArrayLiteralGeneric> {
 public:
  explicit StoreInArrayLiteralGeneric(uint64_t bitfield,
                                      const compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Name, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged)

  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class GetKeyedGeneric : public FixedInputValueNodeT<3, GetKeyedGeneric> {
 public:
  explicit GetKeyedGeneric(uint64_t bitfield,
                           const compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Key)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged)

  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class SetKeyedGeneric : public FixedInputValueNodeT<4, SetKeyedGeneric> {
 public:
  explicit SetKeyedGeneric(uint64_t bitfield,
                           const compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Key, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged)

  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class DefineKeyedOwnGeneric
    : public FixedInputValueNodeT<5, DefineKeyedOwnGeneric> {
 public:
  explicit DefineKeyedOwnGeneric(uint64_t bitfield,
                                 const compiler::FeedbackSource& feedback)
      : Base(bitfield), feedback_(feedback) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context, Object, Key, Value, Flags)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  compiler::FeedbackSource feedback() const { return feedback_; }

 private:
  const compiler::FeedbackSource feedback_;
};

class GapMove : public FixedInputNodeT<0, GapMove> {
 public:
  GapMove(uint64_t bitfield, compiler::AllocatedOperand source,
          compiler::AllocatedOperand target)
      : Base(bitfield), source_(source), target_(target) {}

  compiler::AllocatedOperand source() const { return source_; }
  compiler::AllocatedOperand target() const { return target_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  compiler::AllocatedOperand source_;
  compiler::AllocatedOperand target_;
};

class ConstantGapMove : public FixedInputNodeT<0, ConstantGapMove> {
 public:
  ConstantGapMove(uint64_t bitfield, ValueNode* node,
                  compiler::AllocatedOperand target)
      : Base(bitfield), node_(node), target_(target) {}

  compiler::AllocatedOperand target() const { return target_; }
  ValueNode* node() const { return node_; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  ValueNode* node_;
  compiler::InstructionOperand source_;
  compiler::AllocatedOperand target_;
};

class MergePointInterpreterFrameState;


// TODO(verwaest): It may make more sense to buffer phis in merged_states until
// we set up the interpreter frame state for code generation. At that point we
// can generate correctly-sized phis.
class Phi : public ValueNodeT<Phi> {
 public:
  using List = base::ThreadedList<Phi>;

  // TODO(jgruber): More intuitive constructors, if possible.
  Phi(uint64_t bitfield, MergePointInterpreterFrameState* merge_state,
      interpreter::Register owner)
      : Phi(bitfield, merge_state, owner, NodeType::kUnknown) {}

  Phi(uint64_t bitfield, MergePointInterpreterFrameState* merge_state,
      interpreter::Register owner, NodeType type)
      : Base(bitfield),
        owner_(owner),
        merge_state_(merge_state),
        type_(type),
        post_loop_type_(NodeType::kUnknown) {
    DCHECK_NOT_NULL(merge_state);
  }

  // The back-edge is always the last input, but not always at index 1: a
  // resumable loop can be entered through its resume edges alone, leaving its
  // header without a forward edge.
  int backedge_index() const {
    DCHECK(is_loop_phi());
    return input_count() - 1;
  }
  Input backedge_input() { return input(backedge_index()); }
  ValueNode* backedge() { return backedge_input().node(); }
  ValueNode* forward_edge() {
    DCHECK_EQ(backedge_index(), 1);
    return input_node(0);
  }

  interpreter::Register owner() const { return owner_; }
  const MergePointInterpreterFrameState* merge_state() const {
    return merge_state_;
  }
  MergePointInterpreterFrameState* merge_state() { return merge_state_; }

  using Node::initialize_input_null;
  using Node::reduce_input_count;
  using Node::set_input;

  bool is_exception_phi() const { return input_count() == 0; }
  V8_EXPORT_PRIVATE bool is_loop_phi() const;
  V8_EXPORT_PRIVATE bool is_unwrappable_single_input() const;

  bool is_backedge_offset(int i) const {
    return is_loop_phi() && i == backedge_index();
  }

  void VerifyInputs() const;

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Do not mark inputs as decompressing here, since we don't yet know whether
    // this Phi needs decompression. Instead, let
    // Node::SetTaggedResultNeedsDecompress pass through phis.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  BasicBlock* predecessor_at(int i);

  // Records a use hint for this Phi. If {force_same_loop} is true, the hint
  // is recorded as a same-loop use, which is important for loop-related
  // optimizations like Phi untagging.
  V8_EXPORT_PRIVATE void RecordUseReprHint(UseRepresentationSet repr_mask,
                                           bool force_same_loop = false);

  UseRepresentationSet use_repr_hints() { return use_repr_hints_; }
  UseRepresentationSet same_loop_use_repr_hints() {
    return same_loop_use_repr_hints_;
  }

  void ClearUseHints() {
    use_repr_hints_ = {};
    same_loop_use_repr_hints_ = {};
  }

  NodeType post_loop_type() const { return post_loop_type_; }
  void merge_post_loop_type(NodeType type) {
    post_loop_type_ = UnionType(post_loop_type_, type);
  }
  void set_post_loop_type(NodeType type) {
    DCHECK(is_unmerged_loop_phi());
    post_loop_type_ = type;
  }
  void promote_post_loop_type() {
    DCHECK(is_unmerged_loop_phi());
    // TODO(428667907): Ideally we should bail out early for the kNone type.
    DCHECK(NodeTypeIs(post_loop_type_, type_, NodeTypeIsVariant::kAllowNone));
    type_ = post_loop_type_;
  }

  void merge_type(NodeType type) {
    type_ = UnionType(type_, type);
  }
  void set_type(NodeType type) {
    type_ = type;
  }
  // Returns the raw stored NodeType (without unwrapping single-input Phis).
  NodeType type() const {
    return type_;
  }
  // Returns the static NodeType of a tagged Phi, intersecting with its single
  // input's static type if unwrappable.
  NodeType type(compiler::JSHeapBroker* broker);

  // Check if a phi has cleared the loop.
  bool is_unmerged_loop_phi() const;

 private:
  Phi** next() { return &next_; }

  const interpreter::Register owner_;

  UseRepresentationSet use_repr_hints_ = {};
  UseRepresentationSet same_loop_use_repr_hints_ = {};

  Phi* next_ = nullptr;
  MergePointInterpreterFrameState* merge_state_;

  // The type of this Phi based on its predecessors' types.
  NodeType type_;
  // {type_} for loop Phis should always be Unknown until their backedge has
  // been bound (because we don't know what will be the type of the
  // backedge). However, once the backedge is bound, we might be able to
  // refine it. {post_loop_type_} is thus used to keep track of loop Phi
  // types: for loop Phis, we update {post_loop_type_} when we merge
  // predecessors, but keep {type_} as Unknown. Once the backedge is bound,
  // we set {type_} as {post_loop_type_}.
  NodeType post_loop_type_;

  friend base::ThreadedListTraits<Phi>;
  friend MergePointInterpreterFrameState;
};

inline bool ValueNode::IsAlias() const {
  if (Is<Identity>()) return true;
  if (V8_UNLIKELY(Is<Phi>() && input_count() == 1)) {
    return Cast<Phi>()->is_unwrappable_single_input();
  }
  return false;
}

class Call : public VarargsValueNodeT<2, Call> {
 public:
  enum class TargetType { kJSFunction, kAny };

  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  Call(uint64_t bitfield, ConvertReceiverMode mode, TargetType target_type,
       ValueNode* function, ValueNode* context,
       const compiler::FeedbackSource& feedback = {})
      : Base(bitfield),
        receiver_mode_(mode),
        target_type_(target_type),
        feedback_(feedback) {
    set_input(kTargetIndex, function);
    set_input(kContextIndex, context);
  }

  // Eager deopt frame is attached, since this might be a call to a
  // builtin that could be reduced during MaglevGraphOptimizer.
  static constexpr OpProperties kProperties =
      OpProperties::EagerDeopt() | OpProperties::JSCall();
  DECLARE_INPUTS(Target, Context)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  ConvertReceiverMode receiver_mode() const { return receiver_mode_; }
  TargetType target_type() const { return target_type_; }
  const compiler::FeedbackSource& feedback() const { return feedback_; }

 private:
  ConvertReceiverMode receiver_mode_;
  TargetType target_type_;
  compiler::FeedbackSource feedback_;
};

class Construct : public VarargsValueNodeT<3, Construct> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  Construct(uint64_t bitfield, const compiler::FeedbackSource& feedback,
            ValueNode* function, ValueNode* new_target, ValueNode* context)
      : Base(bitfield), feedback_(feedback) {
    set_input(kTargetIndex, function);
    set_input(kNewTargetIndex, new_target);
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Target, NewTarget, Context)

  NodeType type() const { return NodeType::kJSReceiver; }

  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class CallBuiltin : public VarargsValueNodeT<0, CallBuiltin> {
 public:
  enum FeedbackSlotType { kTaggedIndex, kSmi };

  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallBuiltin(uint64_t bitfield, Builtin builtin)
      : Base(bitfield), builtin_(builtin) {
    DCHECK(
        !Builtins::CallInterfaceDescriptorFor(builtin).HasContextParameter());
  }

  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallBuiltin(uint64_t bitfield, Builtin builtin, ValueNode* context)
      : Base(bitfield), builtin_(builtin) {
    DCHECK(Builtins::CallInterfaceDescriptorFor(builtin).HasContextParameter());
    // We use the last valid input for the context.
    set_input(input_count() - 1, context);
  }

  // This is an overestimation, since some builtins might not call JS code.
  static constexpr OpProperties kProperties = OpProperties::JSCall();

  bool has_feedback() const { return feedback_.has_value(); }
  compiler::FeedbackSource feedback() const {
    DCHECK(has_feedback());
    return feedback_.value();
  }
  FeedbackSlotType slot_type() const {
    DCHECK(has_feedback());
    return slot_type_;
  }
  void set_feedback(compiler::FeedbackSource const& feedback,
                    FeedbackSlotType slot_type) {
    feedback_ = feedback;
    slot_type_ = slot_type;
  }

  Builtin builtin() const { return builtin_; }
  Input context_input() {
    DCHECK(
        Builtins::CallInterfaceDescriptorFor(builtin()).HasContextParameter());
    return input(input_count() - 1);
  }

  int InputCountWithoutContext() const {
    auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin_);
    bool has_context = descriptor.HasContextParameter();
    int extra_input_count = has_context ? 1 : 0;
    return input_count() - extra_input_count;
  }

  int InputsInRegisterCount() const {
    auto descriptor = Builtins::CallInterfaceDescriptorFor(builtin_);
    if (has_feedback()) {
      int slot_index = InputCountWithoutContext();
      int vector_index = slot_index + 1;

      // There are three possibilities:
      // 1. Feedback slot and vector are in register.
      // 2. Feedback slot is in register and vector is on stack.
      // 3. Feedback slot and vector are on stack.
      if (vector_index < descriptor.GetRegisterParameterCount()) {
        return descriptor.GetRegisterParameterCount() - 2;
      } else if (vector_index == descriptor.GetRegisterParameterCount()) {
        return descriptor.GetRegisterParameterCount() - 1;
      } else {
        return descriptor.GetRegisterParameterCount();
      }
    }
    return descriptor.GetRegisterParameterCount();
  }

  auto stack_args() {
    return std::views::transform(
        std::views::iota(InputsInRegisterCount(), InputCountWithoutContext()),
        [&](int i) { return input(i); });
  }

  int ReturnCount() const {
    return Builtins::CallInterfaceDescriptorFor(builtin_).GetReturnCount();
  }

#define BUILTIN_RETURN_TYPE_MAP(V)                                           \
  V(DatePrototypeGetMilliseconds, NodeType::kNumber)                         \
  V(MathRandom, NodeType::kNumber)                                           \
  V(MathFloor, NodeType::kNumber)                                            \
  V(MathCeil, NodeType::kNumber)                                             \
  V(MathRound, NodeType::kNumber)                                            \
  V(MathTrunc, NodeType::kNumber)                                            \
  V(MathAbs, NodeType::kNumber)                                              \
  V(MathExp, NodeType::kNumber)                                              \
  V(MathAcos, NodeType::kNumber)                                             \
  V(MathAcosh, NodeType::kNumber)                                            \
  V(MathAsin, NodeType::kNumber)                                             \
  V(MathAsinh, NodeType::kNumber)                                            \
  V(MathAtan, NodeType::kNumber)                                             \
  V(MathAtanh, NodeType::kNumber)                                            \
  V(MathCbrt, NodeType::kNumber)                                             \
  V(MathCos, NodeType::kNumber)                                              \
  V(MathExpm1, NodeType::kNumber)                                            \
  V(MathFround, NodeType::kNumber)                                           \
  V(MathLog, NodeType::kNumber)                                              \
  V(MathLog1p, NodeType::kNumber)                                            \
  V(MathLog10, NodeType::kNumber)                                            \
  V(MathLog2, NodeType::kNumber)                                             \
  V(MathSin, NodeType::kNumber)                                              \
  V(MathSqrt, NodeType::kNumber)                                             \
  V(MathTan, NodeType::kNumber)                                              \
  V(MathSign, NodeType::kNumber)                                             \
  V(MathAtan2, NodeType::kNumber)                                            \
  V(MathPow, NodeType::kNumber)                                              \
  V(MathMax, NodeType::kNumber)                                              \
  V(MathMin, NodeType::kNumber)                                              \
  V(MathHypot, NodeType::kNumber)                                            \
  V(MathImul, NodeType::kNumber)                                             \
  V(MathClz32, NodeType::kNumber)                                            \
  V(NumberConstructor, NodeType::kNumber)                                    \
  V(NumberIsFinite, NodeType::kBoolean)                                      \
  V(NumberIsInteger, NodeType::kBoolean)                                     \
  V(NumberIsNaN, NodeType::kBoolean)                                         \
  V(NumberIsSafeInteger, NodeType::kBoolean)                                 \
  V(NumberParseFloat, NodeType::kNumber)                                     \
  V(NumberParseInt, NodeType::kNumber)                                       \
  V(NumberPrototypeToString, NodeType::kString)                              \
  V(SymbolConstructor, NodeType::kSymbol)                                    \
  V(SymbolPrototypeToString, NodeType::kString)                              \
  V(SymbolPrototypeValueOf, NodeType::kSymbol)                               \
  V(StringConstructor, NodeType::kString)                                    \
  V(StringPrototypeCharCodeAt, NodeType::kNumber)                            \
  V(StringPrototypeCharAt, NodeType::kString)                                \
  V(StringPrototypeCodePointAt,                                              \
    UnionType(NodeType::kNumber, NodeType::kUndefined))                      \
  V(StringPrototypeConcat, NodeType::kString)                                \
  V(StringFromCharCode, NodeType::kString)                                   \
  V(StringFromCodePoint, NodeType::kString)                                  \
  V(StringPrototypeIndexOf, NodeType::kSmi)                                  \
  V(StringPrototypeLastIndexOf, NodeType::kSmi)                              \
  V(StringPrototypeEndsWith, NodeType::kBoolean)                             \
  V(StringPrototypeIncludes, NodeType::kBoolean)                             \
  V(StringRaw, NodeType::kString)                                            \
  V(StringPrototypeRepeat, NodeType::kString)                                \
  V(StringPrototypeSlice, NodeType::kString)                                 \
  V(StringPrototypeStartsWith, NodeType::kBoolean)                           \
  V(StringPrototypeSubstr, NodeType::kString)                                \
  V(StringPrototypeSubstring, NodeType::kString)                             \
  V(StringPrototypeToString, NodeType::kString)                              \
  IF_INTL(V, StringPrototypeToLowerCaseIntl, NodeType::kString)              \
  IF_INTL(V, StringPrototypeToUpperCaseIntl, NodeType::kString)              \
  IF_NOT_INTL(V, StringPrototypeToLowerCase, NodeType::kString)              \
  IF_NOT_INTL(V, StringPrototypeToUpperCase, NodeType::kString)              \
  V(StringPrototypeTrim, NodeType::kString)                                  \
  V(StringPrototypeTrimEnd, NodeType::kString)                               \
  V(StringPrototypeTrimStart, NodeType::kString)                             \
  V(StringPrototypeValueOf, NodeType::kString)                               \
  V(StringPrototypeIterator, NodeType::kAnyHeapObject)                       \
  V(StringIteratorPrototypeNext, NodeType::kAnyHeapObject)                   \
  V(ArrayPrototypeEntries, NodeType::kAnyHeapObject)                         \
  V(ArrayPrototypeKeys, NodeType::kAnyHeapObject)                            \
  V(ArrayPrototypeValues, NodeType::kAnyHeapObject)                          \
  V(TypedArrayPrototypeEntries, NodeType::kAnyHeapObject)                    \
  V(TypedArrayPrototypeKeys, NodeType::kAnyHeapObject)                       \
  V(TypedArrayPrototypeValues, NodeType::kAnyHeapObject)                     \
  V(ArrayIteratorPrototypeNext, NodeType::kAnyHeapObject)                    \
  V(MapIteratorPrototypeNext, NodeType::kAnyHeapObject)                      \
  V(SetIteratorPrototypeNext, NodeType::kAnyHeapObject)                      \
  V(TypedArrayPrototypeToStringTag,                                          \
    UnionType(NodeType::kInternalizedString, NodeType::kUndefined))          \
  V(ArrayIsArray, NodeType::kBoolean)                                        \
  V(ArrayPrototypeConcat, NodeType::kJSReceiver)                             \
  V(ArrayEvery, NodeType::kBoolean)                                          \
  V(ArrayPrototypeFill, NodeType::kJSReceiver)                               \
  V(ArrayFilter, NodeType::kJSReceiver)                                      \
  V(ArrayPrototypeFindIndex, NodeType::kNumber)                              \
  V(ArrayForEach, NodeType::kUndefined)                                      \
  V(ArrayIncludes, NodeType::kBoolean)                                       \
  V(ArrayIndexOf, NodeType::kNumber)                                         \
  V(ArrayPrototypeJoin, NodeType::kString)                                   \
  V(ArrayPrototypeLastIndexOf, NodeType::kNumber)                            \
  V(ArrayMap, NodeType::kJSReceiver)                                         \
  V(ArrayPrototypePush, NodeType::kNumber)                                   \
  V(ArrayPrototypeReverse, NodeType::kJSReceiver)                            \
  V(ArrayPrototypeSlice, NodeType::kJSReceiver)                              \
  V(ArraySome, NodeType::kBoolean)                                           \
  V(ArrayPrototypeSplice, NodeType::kJSReceiver)                             \
  V(ArrayPrototypeUnshift, NodeType::kNumber)                                \
  V(ArrayBufferIsView, NodeType::kBoolean)                                   \
  V(CloneFastJSArray, NodeType::kJSArray)                                    \
  V(ObjectAssign, NodeType::kJSReceiver)                                     \
  V(ObjectCreate, NodeType::kAnyHeapObject)                                  \
  V(ObjectIs, NodeType::kBoolean)                                            \
  V(HasOwnProperty, NodeType::kBoolean)                                      \
  V(ObjectHasOwn, NodeType::kBoolean)                                        \
  V(ObjectPrototypeHasOwnProperty, NodeType::kBoolean)                       \
  V(ObjectPrototypeIsPrototypeOf, NodeType::kBoolean)                        \
  V(ObjectPrototypeToString, NodeType::kString)                              \
  V(PromiseAll, NodeType::kJSReceiver)                                       \
  V(PromisePrototypeThen, NodeType::kJSReceiver)                             \
  V(PromiseRace, NodeType::kJSReceiver)                                      \
  V(PromiseReject, NodeType::kJSReceiver)                                    \
  V(PromiseResolveTrampoline, NodeType::kJSReceiver)                         \
  V(RegExpPrototypeCompile, NodeType::kAnyHeapObject)                        \
  V(RegExpPrototypeExec, UnionType(NodeType::kJSArray, NodeType::kNull))     \
  V(RegExpPrototypeExecFast, UnionType(NodeType::kJSArray, NodeType::kNull)) \
  V(RegExpExecDataFast, UnionType(NodeType::kJSArray, NodeType::kNull))      \
  V(RegExpMatchFast, UnionType(NodeType::kJSArray, NodeType::kNull))         \
  V(RegExpPrototypeTest, NodeType::kBoolean)                                 \
  V(RegExpPrototypeTestFast, NodeType::kBoolean)                             \
  V(RegExpTestDataFast, NodeType::kBoolean)                                  \
  V(RegExpPrototypeToString, NodeType::kString)                              \
  V(FastFunctionPrototypeBind, NodeType::kCallable)                          \
  V(FunctionPrototypeHasInstance, NodeType::kBoolean)                        \
  V(GlobalDecodeURI, NodeType::kString)                                      \
  V(GlobalDecodeURIComponent, NodeType::kString)                             \
  V(GlobalEncodeURI, NodeType::kString)                                      \
  V(GlobalEncodeURIComponent, NodeType::kString)                             \
  V(GlobalEscape, NodeType::kString)                                         \
  V(GlobalUnescape, NodeType::kString)                                       \
  V(GlobalIsFinite, NodeType::kBoolean)                                      \
  V(GlobalIsNaN, NodeType::kBoolean)                                         \
  V(MapPrototypeClear, NodeType::kUndefined)                                 \
  V(MapPrototypeForEach, NodeType::kUndefined)                               \
  V(MapPrototypeDelete, NodeType::kBoolean)                                  \
  V(MapPrototypeHas, NodeType::kBoolean)                                     \
  V(MapPrototypeEntries, NodeType::kAnyHeapObject)                           \
  V(MapPrototypeGetSize, NodeType::kSmi)                                     \
  V(MapPrototypeKeys, NodeType::kAnyHeapObject)                              \
  V(MapPrototypeSet, NodeType::kAnyHeapObject)                               \
  V(MapPrototypeValues, NodeType::kAnyHeapObject)                            \
  V(SetPrototypeAdd, NodeType::kAnyHeapObject)                               \
  V(SetPrototypeEntries, NodeType::kAnyHeapObject)                           \
  V(SetPrototypeGetSize, NodeType::kSmi)                                     \
  V(SetPrototypeValues, NodeType::kAnyHeapObject)                            \
  V(SetPrototypeClear, NodeType::kUndefined)                                 \
  V(SetPrototypeForEach, NodeType::kUndefined)                               \
  V(SetPrototypeDelete, NodeType::kBoolean)                                  \
  V(SetPrototypeHas, NodeType::kBoolean)                                     \
  V(WeakMapPrototypeDelete, NodeType::kBoolean)                              \
  V(WeakMapPrototypeHas, NodeType::kBoolean)                                 \
  V(WeakMapPrototypeSet, NodeType::kAnyHeapObject)                           \
  V(WeakSetPrototypeAdd, NodeType::kAnyHeapObject)                           \
  V(WeakSetPrototypeDelete, NodeType::kBoolean)                              \
  V(WeakSetPrototypeHas, NodeType::kBoolean)

  static NodeType TypeForBuiltin(Builtin builtin) {
    switch (builtin) {
#define CASE(Name, Type) \
  case Builtin::k##Name: \
    return Type;
      BUILTIN_RETURN_TYPE_MAP(CASE)
#undef CASE
      default:
        return NodeType::kUnknown;
    }
  }

  static NodeType TypeForJSBuiltinCall(Builtin builtin,
                                       const ValueNode* new_target) {
    if (builtin != Builtin::kNoBuiltinId &&
        new_target->UnwrapAliases()->IsUndefinedValue()) {
      return TypeForBuiltin(builtin);
    }
    return NodeType::kUnknown;
  }

  NodeType type() const { return TypeForBuiltin(builtin_); }

  void VerifyInputs() const;
#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing();
#endif
  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  template <typename... Args>
  void PushArguments(MaglevAssembler* masm, Args... extra_args);
  void PassFeedbackSlotInRegister(MaglevAssembler*);
  void PushFeedbackAndArguments(MaglevAssembler*);

  Builtin builtin_;
  std::optional<compiler::FeedbackSource> feedback_;
  FeedbackSlotType slot_type_ = kTaggedIndex;
};

class CallForwardVarargs : public VarargsValueNodeT<2, CallForwardVarargs> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallForwardVarargs(uint64_t bitfield, ValueNode* function, ValueNode* context,
                     int start_index, Call::TargetType target_type)
      : Base(bitfield), start_index_(start_index), target_type_(target_type) {
    set_input(kTargetIndex, function);
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Target, Context)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  int start_index() const { return start_index_; }
  Call::TargetType target_type() const { return target_type_; }

 private:
  int start_index_;
  Call::TargetType target_type_;
};

class ConstructForwardVarargs
    : public VarargsValueNodeT<3, ConstructForwardVarargs> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  ConstructForwardVarargs(uint64_t bitfield, ValueNode* target,
                          ValueNode* new_target, ValueNode* context,
                          int start_index, Call::TargetType target_type)
      : Base(bitfield), start_index_(start_index), target_type_(target_type) {
    set_input(kTargetIndex, target);
    set_input(kNewTargetIndex, new_target);
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Target, NewTarget, Context)

  NodeType type() const { return NodeType::kJSReceiver; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  int start_index() const { return start_index_; }
  Call::TargetType target_type() const { return target_type_; }

 private:
  int start_index_;
  Call::TargetType target_type_;
};

class CallRuntime : public VarargsValueNodeT<1, CallRuntime> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallRuntime(uint64_t bitfield, Runtime::FunctionId function_id,
              ValueNode* context)
      : Base(bitfield), function_id_(function_id) {
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Context)

  Runtime::FunctionId function_id() const { return function_id_; }
  int ReturnCount() const {
    return Runtime::FunctionForId(function_id())->result_size;
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  NodeType type() const {
    switch (function_id()) {
      case Runtime::kPushBlockContext:
      case Runtime::kPushCatchContext:
      case Runtime::kNewFunctionContext:
        return NodeType::kContext;
      default:
        return NodeType::kUnknown;
    }
    UNREACHABLE();
  }

 private:
  Runtime::FunctionId function_id_;
};

class CallWithSpread : public VarargsValueNodeT<2, CallWithSpread> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallWithSpread(uint64_t bitfield, ValueNode* target, ValueNode* context)
      : Base(bitfield) {
    set_input(kTargetIndex, target);
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Target, Context)

  int num_args_no_spread() const {
    DCHECK_GT(num_args(), 0);
    return num_args() - 1;
  }
  auto args_no_spread() {
    return std::views::transform(std::views::iota(0, num_args_no_spread()),
                                 [&](int i) { return arg(i); });
  }
  Input spread() {
    // Spread is the last argument/input.
    return input(input_count() - 1);
  }
  Input receiver() { return arg(0); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CallWithArrayLike : public FixedInputValueNodeT<4, CallWithArrayLike> {
 public:
  explicit CallWithArrayLike(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Target, Receiver, ArgumentsList, Context)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged, AnyTagged, AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing();
#endif
  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CallSelf : public VarargsValueNodeT<4, CallSelf> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallSelf(uint64_t bitfield, int expected_parameter_count, ValueNode* closure,
           ValueNode* context, ValueNode* receiver, ValueNode* new_target)
      : Base(bitfield), expected_parameter_count_(expected_parameter_count) {
    set_input(kTargetIndex, closure);
    set_input(kContextIndex, context);
    set_input(kReceiverIndex, receiver);
    set_input(kNewTargetIndex, new_target);
  }

  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Target, Context, Receiver, NewTarget)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  int expected_parameter_count_;
};

class CallKnownJSFunction : public VarargsValueNodeT<4, CallKnownJSFunction> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  inline CallKnownJSFunction(
      uint64_t bitfield, JSDispatchHandle dispatch_handle,
      compiler::SharedFunctionInfoRef shared_function_info, ValueNode* closure,
      ValueNode* context, ValueNode* receiver, ValueNode* new_target,
      const compiler::FeedbackSource& feedback_source,
      bool can_inline_js_to_wasm_wrapper);

  // This node might eventually be overwritten by conversion nodes that need
  // to do a deferred call.
  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Target, Context, Receiver, NewTarget)

  // Snapshots MaglevReducer::CanInlineJSToWasmWrapper() at node construction
  // time so TurbolevGraphBuilder does not re-read the mutable JSDispatchTable.
  // When true, all argument inputs are wrapped in ProcessWasmArgument nodes.
  constexpr bool can_inline_js_to_wasm_wrapper() const {
    return CanInlineJSToWasmWrapperField::decode(bitfield());
  }
  compiler::SharedFunctionInfoRef shared_function_info() const {
    return shared_function_info_;
  }

  const compiler::FeedbackSource& feedback_source() const {
    return feedback_source_;
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;
  void VerifyInputs() const;

  int expected_parameter_count() const { return expected_parameter_count_; }
  Builtin builtin_id() const { return builtin_id_; }

  NodeType type() const {
    return CallBuiltin::TypeForJSBuiltinCall(builtin_id_,
                                             input_node(kNewTargetIndex));
  }

  void RecordUseReprHint(UseRepresentationSet repr_mask) {
    use_repr_hints_.Add(repr_mask);
  }
  UseRepresentationSet use_repr_hints() { return use_repr_hints_; }

 private:
  using CanInlineJSToWasmWrapperField = NextBitField<bool, 1>;

  Builtin builtin_id_;
  JSDispatchHandle dispatch_handle_;
  const compiler::SharedFunctionInfoRef shared_function_info_;
  // Cache the expected parameter count so that we can access it in
  // MaxCallStackArgs without needing to unpark the local isolate.
  int expected_parameter_count_;

  UseRepresentationSet use_repr_hints_ = {};
  compiler::FeedbackSource feedback_source_;
};

// This node overwrites CallKnownJSFunction in-place after inlining.
// Although ReturnedValue has only a single input, it is not a
// FixedInputValueNode, since it accepts any input type and it
// cannot declare a kInputRepresentations.
class ReturnedValue : public ValueNodeT<ReturnedValue> {
 public:
  static_assert(CallKnownJSFunction::kFixedInputCount > 1);
  explicit ReturnedValue(uint64_t bitfield) : Base(bitfield) {}
  static constexpr OpProperties kProperties = OpProperties::CanAllocate() |
                                              OpProperties::DeferredCall() |
                                              OpProperties::ConversionNode();
  Range range() const { return input_node(0)->GetStaticRange(); }
  void VerifyInputs() const {
    // It doesn't make sense if the input is already tagged. Otherwise it can be
    // anything.
    DCHECK(!input(0).node()->is_tagged());
    DCHECK_EQ(input_count(), 1);
  }
#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() { UNREACHABLE(); }
#endif
  int MaxCallStackArgs() const { return 0; }
  void SetValueLocationConstraints() { UNREACHABLE(); }
  void GenerateCode(MaglevAssembler*, const ProcessingState&) { UNREACHABLE(); }
  NodeType type(compiler::JSHeapBroker* broker) {
    return input_node(0)->GetStaticType(broker);
  }
};
static_assert(sizeof(ReturnedValue) <= sizeof(CallKnownJSFunction));

// A call to a known JS builtin whose builtin id is in MAGLEV_REDUCER_BUILTIN.
// Carries an EagerDeoptInfo* so the optimizer can speculate.
class CallKnownBuiltin : public VarargsValueNodeT<4, CallKnownBuiltin> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  inline CallKnownBuiltin(uint64_t bitfield, Builtin builtin_id,
                          JSDispatchHandle dispatch_handle,
                          compiler::SharedFunctionInfoRef shared_function_info,
                          ValueNode* closure, ValueNode* context,
                          ValueNode* receiver, ValueNode* new_target,
                          const compiler::FeedbackSource& feedback_source);

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt() |
                                              OpProperties::JSCall() |
                                              OpProperties::DeferredCall();
  DECLARE_INPUTS(Target, Context, Receiver, NewTarget)

  Builtin builtin_id() const { return builtin_id_; }

  compiler::SharedFunctionInfoRef shared_function_info() const {
    return shared_function_info_;
  }

  const compiler::FeedbackSource& feedback_source() const {
    return feedback_source_;
  }

  int expected_parameter_count() const { return expected_parameter_count_; }

  NodeType type() const {
    return CallBuiltin::TypeForJSBuiltinCall(builtin_id_,
                                             input_node(kNewTargetIndex));
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  Builtin builtin_id_;
  const compiler::SharedFunctionInfoRef shared_function_info_;
  int expected_parameter_count_;
  compiler::FeedbackSource feedback_source_;
};

class CallKnownApiFunction : public VarargsValueNodeT<1, CallKnownApiFunction> {
 public:
  enum Mode {
    // Use Builtin::kCallApiCallbackOptimizedNoProfiling.
    kNoProfiling,
    // Inline API call sequence into the generated code.
    kNoProfilingInlined,
    // Use Builtin::kCallApiCallbackOptimized.
    kGeneric,
  };

  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  CallKnownApiFunction(uint64_t bitfield, Mode mode,
                       compiler::FunctionTemplateInfoRef function_template_info,
                       ValueNode* receiver)
      : Base(bitfield | ModeField::encode(mode)),
        function_template_info_(function_template_info) {
    set_input(kReceiverIndex, receiver);
  }

  // TODO(ishell): introduce JSApiCall() which will take C++ ABI into account
  // when deciding which registers to splill.
  static constexpr OpProperties kProperties = OpProperties::JSCall();
  DECLARE_INPUTS(Receiver)

  Mode mode() const { return ModeField::decode(bitfield()); }

  compiler::FunctionTemplateInfoRef function_template_info() const {
    return function_template_info_;
  }

  bool inline_builtin() const { return mode() == kNoProfilingInlined; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using ModeField = NextBitField<Mode, 2>;

  void GenerateCallApiCallbackOptimizedInline(MaglevAssembler* masm,
                                              const ProcessingState& state);

  const compiler::FunctionTemplateInfoRef function_template_info_;
  const compiler::OptionalJSObjectRef api_holder_;
};

void ValueNode::MaybeRecordUseReprHint(UseRepresentation repr) {
  MaybeRecordUseReprHint(UseRepresentationSet{repr});
}

void ValueNode::MaybeRecordUseReprHint(UseRepresentationSet repr_mask) {
  if (Phi* phi = TryCast<Phi>()) {
    phi->RecordUseReprHint(repr_mask);
  }
  if (CallKnownJSFunction* call = TryCast<CallKnownJSFunction>()) {
    // std::cout << "Recording UseRepr hint for call : " << repr_mask << "\n";
    call->RecordUseReprHint(repr_mask);
  }
}

class ConstructWithSpread : public VarargsValueNodeT<3, ConstructWithSpread> {
 public:
  // This ctor is used when for variable input counts.
  // Inputs must be initialized manually.
  ConstructWithSpread(uint64_t bitfield, compiler::FeedbackSource feedback,
                      ValueNode* function, ValueNode* new_target,
                      ValueNode* context)
      : Base(bitfield), feedback_(feedback) {
    set_input(kTargetIndex, function);
    set_input(kNewTargetIndex, new_target);
    set_input(kContextIndex, context);
  }

  static constexpr OpProperties kProperties =
      OpProperties::JSCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Target, NewTarget, Context)

  NodeType type() const { return NodeType::kJSReceiver; }

  int num_args_no_spread() const {
    DCHECK_GT(num_args(), 0);
    return num_args() - 1;
  }
  Input spread() {
    // Spread is the last argument/input.
    return input(input_count() - 1);
  }
  auto args_no_spread() {
    return std::views::transform(std::views::iota(0, num_args_no_spread()),
                                 [&](int i) { return arg(i); });
  }
  compiler::FeedbackSource feedback() const { return feedback_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const compiler::FeedbackSource feedback_;
};

class ConvertReceiver : public FixedInputValueNodeT<1, ConvertReceiver> {
 public:
  explicit ConvertReceiver(uint64_t bitfield,
                           compiler::NativeContextRef native_context,
                           ConvertReceiverMode mode)
      : Base(bitfield), native_context_(native_context), mode_(mode) {}

  // The implementation currently calls runtime.
  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanAllocate() |
      OpProperties::NotIdempotent() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Receiver)
  DECLARE_INPUT_TYPES(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{native_context_, mode_}; }

  compiler::NativeContextRef native_context() const { return native_context_; }
  ConvertReceiverMode mode() const { return mode_; }

 private:
  const compiler::NativeContextRef native_context_;
  ConvertReceiverMode mode_;
};

class CheckConstructResult
    : public FixedInputValueNodeT<2, CheckConstructResult> {
 public:
  explicit CheckConstructResult(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(ConstructResult, ImplicitReceiver)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  NodeType type() const { return NodeType::kJSReceiver; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckDerivedConstructResult
    : public FixedInputValueNodeT<1, CheckDerivedConstructResult> {
 public:
  explicit CheckDerivedConstructResult(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::CanAllocate() |
      OpProperties::DeferredCall() | OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(ConstructResult)
  DECLARE_INPUT_TYPES(AnyTagged)

  NodeType type() const { return NodeType::kJSReceiver; }

  bool for_derived_constructor();

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckJSReceiverOrNullOrUndefined
    : public FixedInputNodeT<1, CheckJSReceiverOrNullOrUndefined> {
 public:
  explicit CheckJSReceiverOrNullOrUndefined(uint64_t bitfield,
                                            CheckType check_type)
      : Base(CheckTypeBitField::update(bitfield, check_type)) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{check_type()}; }

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class CheckNotHole : public FixedInputNodeT<1, CheckNotHole> {
 public:
  explicit CheckNotHole(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckNotUndefined : public FixedInputNodeT<1, CheckNotUndefined> {
 public:
  explicit CheckNotUndefined(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class CheckHoleyFloat64NotHoleOrUndefined
    : public FixedInputNodeT<1, CheckHoleyFloat64NotHoleOrUndefined> {
 public:
  explicit CheckHoleyFloat64NotHoleOrUndefined(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();
  DECLARE_INPUTS(Float64)
  DECLARE_INPUT_TYPES(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ConvertHoleToUndefined
    : public FixedInputValueNodeT<1, ConvertHoleToUndefined> {
 public:
  explicit ConvertHoleToUndefined(uint64_t bitfield) : Base(bitfield) {}

  DECLARE_INPUTS(Object)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class HandleNoHeapWritesInterrupt
    : public FixedInputNodeT<0, HandleNoHeapWritesInterrupt> {
 public:
  explicit HandleNoHeapWritesInterrupt(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties = OpProperties::DeferredCall() |
                                              OpProperties::LazyDeopt() |
                                              OpProperties::NotIdempotent();

  void SetValueLocationConstraints() {}
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  int MaxCallStackArgs() const { return 0; }
};

class ReduceInterruptBudgetForLoop
    : public FixedInputNodeT<1, ReduceInterruptBudgetForLoop> {
 public:
  explicit ReduceInterruptBudgetForLoop(uint64_t bitfield, int amount,
                                        BytecodeOffset osr_offset,
                                        int loop_depth,
                                        FeedbackSlot feedback_slot)
      : Base(bitfield),
        amount_(amount),
        osr_offset_(osr_offset),
        loop_depth_(loop_depth),
        feedback_slot_(feedback_slot) {
    DCHECK_GT(amount, 0);
    DCHECK_EQ(osr_offset == BytecodeOffset::None(), !try_osr());
  }

  DECLARE_INPUTS(FeedbackCell)
  DECLARE_INPUT_TYPES(AnyTagged)

  static constexpr OpProperties kProperties =
      OpProperties::DeferredCall() | OpProperties::CanAllocate() |
      OpProperties::LazyDeopt() | OpProperties::EagerDeopt() |
      OpProperties::NotIdempotent();

  int amount() const { return amount_; }
  BytecodeOffset osr_offset() const { return osr_offset_; }
  int loop_depth() const { return loop_depth_; }
  FeedbackSlot feedback_slot() const { return feedback_slot_; }
  bool try_osr() const { return !feedback_slot_.IsInvalid(); }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const int amount_;
  const BytecodeOffset osr_offset_;
  const int loop_depth_;
  const FeedbackSlot feedback_slot_;
};

class ReduceInterruptBudgetForEntry
    : public FixedInputNodeT<1, ReduceInterruptBudgetForEntry> {
 public:
  explicit ReduceInterruptBudgetForEntry(uint64_t bitfield, int amount)
      : Base(bitfield), amount_(amount) {
    DCHECK_GT(amount, 0);
  }

  DECLARE_INPUTS(FeedbackCell)
  DECLARE_INPUT_TYPES(AnyTagged)

  static constexpr OpProperties kProperties = OpProperties::DeferredCall() |
                                              OpProperties::CanAllocate() |
                                              OpProperties::NotIdempotent();

  int amount() const { return amount_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  const int amount_;
};

class ThrowReferenceErrorIfTdzHole
    : public FixedInputNodeT<1, ThrowReferenceErrorIfTdzHole> {
 public:
  explicit ThrowReferenceErrorIfTdzHole(uint64_t bitfield,
                                        const compiler::NameRef name)
      : Base(bitfield), name_(name) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  compiler::NameRef name() const { return name_; }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  auto options() const { return std::tuple{name_}; }

 private:
  const compiler::NameRef name_;
};

class ThrowSuperNotCalledIfTdzHole
    : public FixedInputNodeT<1, ThrowSuperNotCalledIfTdzHole> {
 public:
  explicit ThrowSuperNotCalledIfTdzHole(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ThrowSuperAlreadyCalledIfNotTdzHole
    : public FixedInputNodeT<1, ThrowSuperAlreadyCalledIfNotTdzHole> {
 public:
  explicit ThrowSuperAlreadyCalledIfNotTdzHole(uint64_t bitfield)
      : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ThrowIfNotCallable : public FixedInputNodeT<1, ThrowIfNotCallable> {
 public:
  explicit ThrowIfNotCallable(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::DeferredCall();
  DECLARE_UNOP(AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ThrowIfNotSuperConstructor
    : public FixedInputNodeT<2, ThrowIfNotSuperConstructor> {
 public:
  explicit ThrowIfNotSuperConstructor(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::CanThrow() | OpProperties::DeferredCall();
  DECLARE_INPUTS(Constructor, Function)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class TransitionElementsKind
    : public FixedInputValueNodeT<2, TransitionElementsKind> {
 public:
  explicit TransitionElementsKind(
      uint64_t bitfield, const ZoneVector<compiler::MapRef>& transition_sources,
      compiler::MapRef transition_target)
      : Base(bitfield),
        transition_sources_(transition_sources),
        transition_target_(transition_target) {}

  // TODO(leszeks): Special case the case where all transitions are fast.
  static constexpr OpProperties kProperties =
      OpProperties::AnySideEffects() | OpProperties::DeferredCall() |
      OpProperties::TaggedPointerValue();
  DECLARE_INPUTS(Object, Map)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  const ZoneVector<compiler::MapRef>& transition_sources() const {
    return transition_sources_;
  }
  const compiler::MapRef transition_target() const {
    return transition_target_;
  }

 private:
  ZoneVector<compiler::MapRef> transition_sources_;
  const compiler::MapRef transition_target_;
};

class TransitionElementsKindOrCheckMap
    : public FixedInputNodeT<2, TransitionElementsKindOrCheckMap> {
 public:
  explicit TransitionElementsKindOrCheckMap(
      uint64_t bitfield, const ZoneVector<compiler::MapRef>& transition_sources,
      compiler::MapRef transition_target)
      : Base(bitfield),
        transition_sources_(transition_sources),
        transition_target_(transition_target) {}

  // TODO(leszeks): Special case the case where all transitions are fast.
  static constexpr OpProperties kProperties = OpProperties::AnySideEffects() |
                                              OpProperties::DeferredCall() |
                                              OpProperties::EagerDeopt();
  DECLARE_INPUTS(Object, Map)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  const ZoneVector<compiler::MapRef>& transition_sources() const {
    return transition_sources_;
  }
  const compiler::MapRef transition_target() const {
    return transition_target_;
  }

 private:
  ZoneVector<compiler::MapRef> transition_sources_;
  const compiler::MapRef transition_target_;
};

class GetContinuationPreservedEmbedderData
    : public FixedInputValueNodeT<0, GetContinuationPreservedEmbedderData> {
 public:
  explicit GetContinuationPreservedEmbedderData(uint64_t bitfield)
      : Base(bitfield) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  static constexpr OpProperties kProperties =
      OpProperties::CanRead() | OpProperties::AnyTaggedValue();
};

class SetContinuationPreservedEmbedderData
    : public FixedInputNodeT<1, SetContinuationPreservedEmbedderData> {
 public:
  explicit SetContinuationPreservedEmbedderData(uint64_t bitfield)
      : Base(bitfield) {}

  DECLARE_INPUTS(Data)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  static constexpr OpProperties kProperties = OpProperties::CanWrite();
};

// FulfillPromise is eventually lowered to a builtin call to the
// Builtin::kFulfillPromise builtin. However, this builtin cannot trigger lazy
// deopt, which is the reason why FulfillPromise is a separate node and doesn't
// use the BuiltinCall node: the latter assumes that all builtins can lazy deopt
// and always records a FrameState, which would be wasteful for FulfillPromise.
class FulfillPromise : public FixedInputNodeT<2, FulfillPromise> {
 public:
  explicit FulfillPromise(uint64_t bitfield) : Base(bitfield) {}

  static constexpr OpProperties kProperties =
      OpProperties::Call() | OpProperties::CanRead() |
      OpProperties::CanWrite() | OpProperties::CanAllocate();

  DECLARE_INPUTS(Promise, Value)
  DECLARE_INPUT_TYPES(AnyTagged, AnyTagged)

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class ControlNode : public NodeBase {
 public:
  // A "hole" in control flow is a control node that unconditionally interrupts
  // linear control flow (either by jumping or by exiting).
  //
  // A "post-dominating" hole is a hole that is guaranteed to be be reached in
  // control flow after this node (i.e. it is a hole that is a post-dominator
  // of this node).
  ControlNode* next_post_dominating_hole() const {
    return next_post_dominating_hole_;
  }
  void set_next_post_dominating_hole(ControlNode* node) {
    DCHECK_IMPLIES(node != nullptr, node->Is<UnconditionalControlNode>() ||
                                        node->Is<TerminalControlNode>() ||
                                        node->Is<Switch>());
    next_post_dominating_hole_ = node;
  }

 protected:
  using NodeBase::NodeBase;

 private:
  ControlNode* next_post_dominating_hole_ = nullptr;
};

class UnconditionalControlNode : public ControlNode {
 public:
  BasicBlock* target() const { return target_.block_ptr(); }
  int predecessor_id() const { return predecessor_id_; }
  void set_predecessor_id(int id) { predecessor_id_ = id; }

  void set_target(BasicBlock* block) { target_.set_block_ptr(block); }

 protected:
  explicit UnconditionalControlNode(uint64_t bitfield,
                                    BasicBlockRef* target_refs)
      : ControlNode(bitfield), target_(target_refs) {}
  explicit UnconditionalControlNode(uint64_t bitfield, BasicBlock* target)
      : ControlNode(bitfield), target_(target) {}

 private:
  BasicBlockRef target_;
  int predecessor_id_ = 0;
};

template <class Derived>
class UnconditionalControlNodeT
    : public FixedInputNodeTMixin<0, UnconditionalControlNode, Derived> {
  static_assert(IsUnconditionalControlNode(NodeBase::opcode_of<Derived>));
 protected:
  using Base = UnconditionalControlNodeT;

  explicit UnconditionalControlNodeT(uint64_t bitfield,
                                     BasicBlockRef* target_refs)
      : FixedInputNodeTMixin<0, UnconditionalControlNode, Derived>(
            bitfield, target_refs) {}
  explicit UnconditionalControlNodeT(uint64_t bitfield, BasicBlock* target)
      : FixedInputNodeTMixin<0, UnconditionalControlNode, Derived>(bitfield,
                                                                   target) {}
};

class ConditionalControlNode : public ControlNode {
 public:
  explicit ConditionalControlNode(uint64_t bitfield) : ControlNode(bitfield) {}
};

class BranchControlNode : public ConditionalControlNode {
 public:
  BranchControlNode(uint64_t bitfield, BasicBlockRef* if_true_refs,
                    BasicBlockRef* if_false_refs)
      : ConditionalControlNode(bitfield),
        if_true_(if_true_refs),
        if_false_(if_false_refs) {}

  BasicBlock* if_true() const { return if_true_.block_ptr(); }
  BasicBlock* if_false() const { return if_false_.block_ptr(); }

  void set_if_true(BasicBlock* block) { if_true_.set_block_ptr(block); }
  void set_if_false(BasicBlock* block) { if_false_.set_block_ptr(block); }

  void SwapTargets() {
    BasicBlock* tmp = if_true();
    set_if_true(if_false());
    set_if_false(tmp);
  }

 private:
  BasicBlockRef if_true_;
  BasicBlockRef if_false_;
};

class TerminalControlNode : public ControlNode {
 protected:
  explicit TerminalControlNode(uint64_t bitfield) : ControlNode(bitfield) {}
};

template <size_t InputCount, class Derived>
class TerminalControlNodeT
    : public FixedInputNodeTMixin<InputCount, TerminalControlNode, Derived> {
  static_assert(IsTerminalControlNode(NodeBase::opcode_of<Derived>));

 protected:
  using Base = TerminalControlNodeT;

  explicit TerminalControlNodeT(uint64_t bitfield)
      : FixedInputNodeTMixin<InputCount, TerminalControlNode, Derived>(
            bitfield) {}
};

template <size_t InputCount, class Derived>
class BranchControlNodeT
    : public FixedInputNodeTMixin<InputCount, BranchControlNode, Derived> {
  static_assert(IsBranchControlNode(NodeBase::opcode_of<Derived>));

 protected:
  using Base = BranchControlNodeT;

  explicit BranchControlNodeT(uint64_t bitfield, BasicBlockRef* if_true_refs,
                              BasicBlockRef* if_false_refs)
      : FixedInputNodeTMixin<InputCount, BranchControlNode, Derived>(
            bitfield, if_true_refs, if_false_refs) {}
};

class Jump : public UnconditionalControlNodeT<Jump> {
 public:
  Jump(uint64_t bitfield, BasicBlockRef* target_refs)
      : Base(bitfield, target_refs) {}

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// TODO(olivf): Unify implementation with Jump.
class CheckpointedJump : public UnconditionalControlNodeT<CheckpointedJump> {
 public:
  CheckpointedJump(uint64_t bitfield, BasicBlockRef* target_refs)
      : Base(bitfield, target_refs) {}

  static constexpr OpProperties kProperties =
      OpProperties::DeoptCheckpoint() | Base::kProperties;

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class JumpLoop : public UnconditionalControlNodeT<JumpLoop> {
 public:
  explicit JumpLoop(uint64_t bitfield, BasicBlock* target)
      : Base(bitfield, target) {}

  explicit JumpLoop(uint64_t bitfield, BasicBlockRef* ref)
      : Base(bitfield, ref) {}

  // We attach a deopt checkpoint to JumpLoop so that Phi untagging can insert
  // deopting ToSmi conversions for loop phi backedges, which it sometimes needs
  // to preserve Sminess of loop phis.
  static constexpr OpProperties kProperties =
      OpProperties::DeoptCheckpoint() | Base::kProperties;

  // Un-shadow NodeTMixin::properties() (which statically returns kProperties)
  // so callers observe the dropped DeoptCheckpoint in bitfield_.
  using NodeBase::properties;
  void DropDeoptCheckpoint() {
    if (properties().has_eager_deopt_info()) {
      set_properties(Base::kProperties);
    }
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

  base::Vector<std::pair<ValueNode*, InputLocation>> used_nodes() {
    return used_node_locations_;
  }
  void set_used_nodes(
      base::Vector<std::pair<ValueNode*, InputLocation>> locations) {
    used_node_locations_ = locations;
  }

 private:
  base::Vector<std::pair<ValueNode*, InputLocation>> used_node_locations_;
};

class Abort : public TerminalControlNodeT<0, Abort> {
 public:
  explicit Abort(uint64_t bitfield, AbortReason reason)
      : Base(bitfield | AbortReasonField::encode(reason)) {
    DCHECK_EQ(NodeBase::opcode(), opcode_of<Abort>);
  }

  static constexpr OpProperties kProperties = OpProperties::Call();

  void set_reason(AbortReason reason) {
    set_bitfield(AbortReasonField::update(bitfield(), reason));
  }
  AbortReason reason() const {
    return AbortReasonField::decode(Base::bitfield());
  }

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  static constexpr int kAbortReasonBitSize =
      std::bit_width(static_cast<unsigned>(AbortReason::kLastReason));
  using AbortReasonField = Base::NextBitField<AbortReason, kAbortReasonBitSize>;
};

class Trap : public FixedInputNodeT<0, Trap> {
 public:
  explicit Trap(uint64_t bitfield) : Base(bitfield) {
    DCHECK_EQ(NodeBase::opcode(), opcode_of<Trap>);
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Return : public TerminalControlNodeT<1, Return> {
 public:
  explicit Return(uint64_t bitfield) : Base(bitfield) {
    DCHECK_EQ(NodeBase::opcode(), opcode_of<Return>);
  }

  DECLARE_UNOP(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class Deopt : public TerminalControlNodeT<0, Deopt> {
 public:
  explicit Deopt(uint64_t bitfield, DeoptimizeReason reason)
      : Base(bitfield | ReasonField::encode(reason)) {
    DCHECK_EQ(NodeBase::opcode(), opcode_of<Deopt>);
  }

  static constexpr OpProperties kProperties = OpProperties::EagerDeopt();

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  DEOPTIMIZE_REASON_FIELD
};

class Throw : public TerminalControlNodeT<1, Throw> {
 public:
  static constexpr OpProperties kProperties = OpProperties::CanThrow() |
                                              OpProperties::Call() |
                                              OpProperties::NotIdempotent();

#define THROW_FUNCTIONS_LIST(V)          \
  V(kThrow)                              \
  V(kReThrow)                            \
  V(kThrowAccessedUninitializedVariable) \
  V(kThrowSuperNotCalled)                \
  V(kThrowSuperAlreadyCalledError)       \
  V(kThrowIteratorError)                 \
  V(kThrowSymbolIteratorInvalid)         \
  V(kThrowConstructorNonCallableError)   \
  V(kThrowRangeError)                    \
  V(kThrowConstructorReturnedNonObject)

  enum Function : uint8_t {
#define DECLARE_FUNCTION(Name) Name,
    THROW_FUNCTIONS_LIST(DECLARE_FUNCTION)
#undef DECLARE_FUNCTION
  };

  static constexpr typename Base::InputRepresentations kInputRepresentations{
      ValueRepresentation::kAnyTagged};

  explicit Throw(uint64_t bitfield, Function function, bool has_input)
      : Base(HasInputBitField::update(
            FunctionBitField::update(bitfield, function), has_input)) {}

  int MaxCallStackArgs() const;
  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;
  void MarkTaggedInputsAsDecompressing();

  Function function() const { return FunctionBitField::decode(bitfield()); }

  Runtime::FunctionId runtime_function() const {
    switch (function()) {
#define CASE(Name)            \
  case Throw::Function::Name: \
    return Runtime::Name;
      THROW_FUNCTIONS_LIST(CASE)
#undef CASE
    }
    UNREACHABLE();
  }

  bool has_input() const { return HasInputBitField::decode(bitfield()); }
  Input ValueInput() {
    DCHECK(has_input());
    return input(0);
  }

  void VerifyInputs() const {}

  auto options() const { return std::tuple{function(), has_input()}; }

 private:
  static constexpr int kNumberOfBitsForFunction = 4;
#define COUNT(Name) +1
  static constexpr int kNumberOfFunctions = 0 THROW_FUNCTIONS_LIST(COUNT);
#undef COUNT
  static_assert(kNumberOfFunctions < 1 << kNumberOfBitsForFunction);
  using FunctionBitField = NextBitField<Function, kNumberOfBitsForFunction>;

  using HasInputBitField = FunctionBitField::Next<bool, 1>;
};

class Switch : public FixedInputNodeTMixin<1, ConditionalControlNode, Switch> {
 public:
  explicit Switch(uint64_t bitfield, int value_base, BasicBlockRef* targets,
                  int size)
      : Base(bitfield),
        value_base_(value_base),
        targets_(targets),
        size_(size),
        fallthrough_() {}

  explicit Switch(uint64_t bitfield, int value_base, BasicBlockRef* targets,
                  int size, BasicBlockRef* fallthrough)
      : Base(bitfield),
        value_base_(value_base),
        targets_(targets),
        size_(size),
        fallthrough_(fallthrough) {}

  DECLARE_UNOP(Int32)

  int value_base() const { return value_base_; }
  BasicBlockRef* targets() const { return targets_; }
  int size() const { return size_; }

  bool has_fallthrough() const { return fallthrough_.has_value(); }
  BasicBlock* fallthrough() const {
    DCHECK(has_fallthrough());
    return fallthrough_.value().block_ptr();
  }

  void set_fallthrough(BasicBlock* fallthrough) {
    DCHECK(has_fallthrough());
    fallthrough_.value().set_block_ptr(fallthrough);
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  const int value_base_;
  BasicBlockRef* targets_;
  const int size_;
  std::optional<BasicBlockRef> fallthrough_;
};

class BranchIfSmi : public BranchControlNodeT<1, BranchIfSmi> {
 public:
  explicit BranchIfSmi(uint64_t bitfield, BasicBlockRef* if_true_refs,
                       BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress values to reference compare.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfRootConstant
    : public BranchControlNodeT<1, BranchIfRootConstant> {
 public:
  explicit BranchIfRootConstant(uint64_t bitfield, RootIndex root_index,
                                BasicBlockRef* if_true_refs,
                                BasicBlockRef* if_false_refs)
      : Base(RootIndexField::update(bitfield, root_index), if_true_refs,
             if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

  RootIndex root_index() const { return RootIndexField::decode(bitfield()); }
  void set_root_index(RootIndex root_index) {
    set_bitfield(RootIndexField::update(bitfield(), root_index));
  }

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress values to reference compare.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  static constexpr int kRootIndexBitSize =
      std::bit_width(static_cast<unsigned>(RootIndex::kRootListLength));
  using RootIndexField = Base::NextBitField<RootIndex, kRootIndexBitSize>;
};

class BranchIfUndefinedOrNull
    : public BranchControlNodeT<1, BranchIfUndefinedOrNull> {
 public:
  explicit BranchIfUndefinedOrNull(uint64_t bitfield,
                                   BasicBlockRef* if_true_refs,
                                   BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress values to reference compare.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfUndetectable
    : public BranchControlNodeT<1, BranchIfUndetectable> {
 public:
  explicit BranchIfUndetectable(uint64_t bitfield, CheckType check_type,
                                BasicBlockRef* if_true_refs,
                                BasicBlockRef* if_false_refs)
      : Base(CheckTypeBitField::update(bitfield, check_type), if_true_refs,
             if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }
  void set_check_type(CheckType check_type) {
    set_bitfield(CheckTypeBitField::update(bitfield(), check_type));
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class BranchIfTypeOf : public BranchControlNodeT<1, BranchIfTypeOf> {
 public:
  using LiteralFlag = interpreter::TestTypeOfFlags::LiteralFlag;

  explicit BranchIfTypeOf(uint64_t bitfield, LiteralFlag literal,
                          BasicBlockRef* if_true_refs,
                          BasicBlockRef* if_false_refs)
      : Base(LiteralBitField::update(bitfield, literal), if_true_refs,
             if_false_refs) {
    DCHECK_NE(literal, LiteralFlag::kOther);
  }

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

  LiteralFlag literal() const { return LiteralBitField::decode(bitfield()); }
  void set_literal(LiteralFlag literal) {
    DCHECK_NE(literal, LiteralFlag::kOther);
    set_bitfield(LiteralBitField::update(bitfield(), literal));
  }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

 private:
  using LiteralBitField = NextBitField<LiteralFlag, 4>;
  static_assert(static_cast<uint8_t>(LiteralFlag::kOther) < (1 << 4));
};

class BranchIfJSReceiver : public BranchControlNodeT<1, BranchIfJSReceiver> {
 public:
  explicit BranchIfJSReceiver(uint64_t bitfield, BasicBlockRef* if_true_refs,
                              BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfToBooleanTrue
    : public BranchControlNodeT<1, BranchIfToBooleanTrue> {
 public:
  explicit BranchIfToBooleanTrue(uint64_t bitfield, CheckType check_type,
                                 BasicBlockRef* if_true_refs,
                                 BasicBlockRef* if_false_refs)
      : Base(CheckTypeBitField::update(bitfield, check_type), if_true_refs,
             if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(AnyTagged)
  CheckType check_type() const { return CheckTypeBitField::decode(bitfield()); }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);

 private:
  using CheckTypeBitField = NextBitField<CheckType, 1>;
};

class BranchIfInt32ToBooleanTrue
    : public BranchControlNodeT<1, BranchIfInt32ToBooleanTrue> {
 public:
  explicit BranchIfInt32ToBooleanTrue(uint64_t bitfield,
                                      BasicBlockRef* if_true_refs,
                                      BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

// Fused form of BranchIfInt32ToBooleanTrue(Int32BitwiseAnd(value, mask)):
// branches to if_true when (value & mask) != 0. This lets the branch emit a
// single test-and-branch (tbnz/tst on arm64, test on x64) instead of a
// separate `and` and compare against zero.
class BranchIfInt32BitwiseAndNonZero
    : public BranchControlNodeT<1, BranchIfInt32BitwiseAndNonZero> {
 public:
  explicit BranchIfInt32BitwiseAndNonZero(uint64_t bitfield, int32_t mask,
                                          BasicBlockRef* if_true_refs,
                                          BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs), mask_(mask) {}

  DECLARE_INPUTS(Value)
  DECLARE_INPUT_TYPES(Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  int32_t mask() const { return mask_; }

 private:
  int32_t mask_;
};

class BranchIfIntPtrToBooleanTrue
    : public BranchControlNodeT<1, BranchIfIntPtrToBooleanTrue> {
 public:
  explicit BranchIfIntPtrToBooleanTrue(uint64_t bitfield,
                                       BasicBlockRef* if_true_refs,
                                       BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(IntPtr)

  NodeType type() const { return NodeType::kBoolean; }

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfFloat64ToBooleanTrue
    : public BranchControlNodeT<1, BranchIfFloat64ToBooleanTrue> {
 public:
  explicit BranchIfFloat64ToBooleanTrue(uint64_t bitfield,
                                        BasicBlockRef* if_true_refs,
                                        BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfHoleyFloat64ToBooleanTrue
    : public BranchControlNodeT<1, BranchIfHoleyFloat64ToBooleanTrue> {
 public:
  explicit BranchIfHoleyFloat64ToBooleanTrue(uint64_t bitfield,
                                             BasicBlockRef* if_true_refs,
                                             BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
class BranchIfFloat64IsUndefinedOrHole
    : public BranchControlNodeT<1, BranchIfFloat64IsUndefinedOrHole> {
 public:
  explicit BranchIfFloat64IsUndefinedOrHole(uint64_t bitfield,
                                            BasicBlockRef* if_true_refs,
                                            BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

class BranchIfFloat64IsHole
    : public BranchControlNodeT<1, BranchIfFloat64IsHole> {
 public:
  explicit BranchIfFloat64IsHole(uint64_t bitfield, BasicBlockRef* if_true_refs,
                                 BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(HoleyFloat64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfFloat64IsNan
    : public BranchControlNodeT<1, BranchIfFloat64IsNan> {
 public:
  explicit BranchIfFloat64IsNan(uint64_t bitfield, BasicBlockRef* if_true_refs,
                                BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Condition)
  DECLARE_INPUT_TYPES(Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfInt32Compare
    : public BranchControlNodeT<2, BranchIfInt32Compare> {
 public:
  BranchIfInt32Compare(uint64_t bitfield, Operation operation,
                       BasicBlockRef* if_true_refs,
                       BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs), operation_(operation) {}

  DECLARE_BINOP(Int32, Int32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  Operation operation() const { return operation_; }

 private:
  Operation operation_;
};

class BranchIfUint32Compare
    : public BranchControlNodeT<2, BranchIfUint32Compare> {
 public:
  BranchIfUint32Compare(uint64_t bitfield, Operation operation,
                        BasicBlockRef* if_true_refs,
                        BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs), operation_(operation) {}

  DECLARE_BINOP(Uint32, Uint32)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  Operation operation() const { return operation_; }

 private:
  Operation operation_;
};

class BranchIfFloat64Compare
    : public BranchControlNodeT<2, BranchIfFloat64Compare> {
 public:
  BranchIfFloat64Compare(uint64_t bitfield, Operation operation,
                         BasicBlockRef* if_true_refs,
                         BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs), operation_(operation) {}

  DECLARE_BINOP(Float64, Float64)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
  void PrintParams(std::ostream&) const;

  Operation operation() const { return operation_; }

 private:
  Operation operation_;
};

class BranchIfReferenceEqual
    : public BranchControlNodeT<2, BranchIfReferenceEqual> {
 public:
  explicit BranchIfReferenceEqual(uint64_t bitfield,
                                  BasicBlockRef* if_true_refs,
                                  BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_BINOP(AnyTagged, AnyTagged)

#ifdef V8_COMPRESS_POINTERS
  void MarkTaggedInputsAsDecompressing() {
    // Don't need to decompress values to reference compare.
  }
#endif

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

class BranchIfTypedArrayBounds
    : public BranchControlNodeT<2, BranchIfTypedArrayBounds> {
 public:
  explicit BranchIfTypedArrayBounds(uint64_t bitfield,
                                    BasicBlockRef* if_true_refs,
                                    BasicBlockRef* if_false_refs)
      : Base(bitfield, if_true_refs, if_false_refs) {}

  DECLARE_INPUTS(Index, Length)
  DECLARE_INPUT_TYPES(Int32, IntPtr)

  void SetValueLocationConstraints();
  void GenerateCode(MaglevAssembler*, const ProcessingState&);
};

template <typename NodeT>
constexpr inline int StaticInputCount() {
  if constexpr (IsFixedInputNode<NodeT>()) {
    return NodeT::kInputCount;
  }
  UNREACHABLE();
}

constexpr inline int StaticInputCountForOpcode(Opcode op) {
  switch (op) {
#define CASE(Node)      \
  case Opcode::k##Node: \
    return StaticInputCount<Node>();
    NODE_BASE_LIST(CASE)
#undef CASE
  }
  UNREACHABLE();
}

constexpr inline OpProperties StaticPropertiesForOpcode(Opcode opcode) {
  switch (opcode) {
#define CASE(op)      \
  case Opcode::k##op: \
    return op::kProperties;
    NODE_BASE_LIST(CASE)
#undef CASE
  }
  UNREACHABLE();
}

constexpr inline int SizeOfNodeForOpcode(Opcode op) {
  switch (op) {
#define CASE(Node)       \
  case Opcode::k##Node:  \
    return sizeof(Node); \
    break;
    NODE_BASE_LIST(CASE);
#undef CASE
  }
  UNREACHABLE();
}

template <typename Function>
inline void NodeBase::ForAllInputsInRegallocAssignmentOrder(Function&& f) {
  auto iterate_inputs = [&](InputAllocationPolicy category) {
    for (Input input : inputs()) {
      switch (compiler::UnallocatedOperand::cast(input.operand())
                  .extended_policy()) {
        case compiler::UnallocatedOperand::MUST_HAVE_REGISTER:
          if (category == InputAllocationPolicy::kArbitraryRegister) {
            f(category, input);
          }
          break;

        case compiler::UnallocatedOperand::REGISTER_OR_SLOT_OR_CONSTANT:
          if (category == InputAllocationPolicy::kAny) f(category, input);
          break;

        case compiler::UnallocatedOperand::FIXED_REGISTER:
        case compiler::UnallocatedOperand::FIXED_FP_REGISTER:
          if (category == InputAllocationPolicy::kFixedRegister) {
            f(category, input);
          }
          break;

        case compiler::UnallocatedOperand::REGISTER_OR_SLOT:
        case compiler::UnallocatedOperand::SAME_AS_INPUT:
        case compiler::UnallocatedOperand::NONE:
        case compiler::UnallocatedOperand::MUST_HAVE_SLOT:
          UNREACHABLE();
      }
    }
  };

  iterate_inputs(InputAllocationPolicy::kFixedRegister);
  iterate_inputs(InputAllocationPolicy::kArbitraryRegister);
  iterate_inputs(InputAllocationPolicy::kAny);
}
#define DEFINE_IS_ROOT_OBJECT(type, name, CamelName)                    \
  inline bool ValueNode::Is##CamelName() const {                        \
    if (const RootConstant* constant = this->TryCast<RootConstant>()) { \
      return constant->index() == RootIndex::k##CamelName;              \
    }                                                                   \
    return false;                                                       \
  }
ROOT_LIST(DEFINE_IS_ROOT_OBJECT)
#undef DEFINE_IS_ROOT_OBJECT

#undef DEF_SHAPE_FIELD_ENUM
#undef DEF_SHAPE_FIELD_DESC
#undef DEF_SHAPE_FIELD_DESC_3
#undef DEF_SHAPE_FIELD_DESC_4
#undef GET_DEF_SHAPE_FIELD_DESC_MACRO
#undef DEF_SHAPE_FIELD_LIST
#undef DEF_SHAPE_STATIC_ASSERTS
#undef DEF_SHAPE

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_IR_H_
