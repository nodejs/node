// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_ASSEMBLER_INL_H_
#define V8_MAGLEV_MAGLEV_ASSEMBLER_INL_H_

#include "src/maglev/maglev-assembler.h"
// Include the non-inl header before the rest of the headers.

#include <algorithm>
#include <optional>
#include <type_traits>

#include "src/base/bits.h"
#include "src/base/iterator.h"
#include "src/base/template-utils.h"
#include "src/builtins/builtins.h"
#include "src/codegen/machine-type.h"
#include "src/objects/instance-type-inl.h"
#include "src/objects/instance-type.h"

#ifdef V8_TARGET_ARCH_ARM
#include "src/maglev/arm/maglev-assembler-arm-inl.h"
#elif V8_TARGET_ARCH_ARM64
#include "src/maglev/arm64/maglev-assembler-arm64-inl.h"
#elif V8_TARGET_ARCH_RISCV64
#include "src/maglev/riscv/maglev-assembler-riscv-inl.h"
#elif V8_TARGET_ARCH_X64
#include "src/maglev/x64/maglev-assembler-x64-inl.h"
#elif V8_TARGET_ARCH_S390X
#include "src/maglev/s390/maglev-assembler-s390-inl.h"
#elif V8_TARGET_ARCH_PPC64
#include "src/maglev/ppc/maglev-assembler-ppc-inl.h"
#elif V8_TARGET_ARCH_LOONG64
#include "src/maglev/loong64/maglev-assembler-loong64-inl.h"
#else
#error "Maglev does not supported this architecture."
#endif

namespace v8 {
namespace internal {
namespace maglev {

namespace detail {

// Base case provides an error.
template <typename T, typename Enable = void>
struct CopyForDeferredHelper {
  template <typename U>
  struct No_Copy_Helper_Implemented_For_Type;
  static void Copy(MaglevCompilationInfo* compilation_info,
                   No_Copy_Helper_Implemented_For_Type<T>);
};

// Helper for copies by value.
template <typename T, typename Enable = void>
struct CopyForDeferredByValue {
  static T Copy(MaglevCompilationInfo* compilation_info, T node) {
    return node;
  }
};

// Node pointers are copied by value.
template <typename T>
struct CopyForDeferredHelper<T*,
                             std::enable_if_t<std::is_base_of_v<NodeBase, T>>>
    : public CopyForDeferredByValue<T*> {};
// Arithmetic values and enums are copied by value.
template <typename T>
struct CopyForDeferredHelper<T, std::enable_if_t<std::is_arithmetic_v<T>>>
    : public CopyForDeferredByValue<T> {};
template <typename T>
struct CopyForDeferredHelper<T, std::enable_if_t<std::is_enum_v<T>>>
    : public CopyForDeferredByValue<T> {};
// MaglevCompilationInfos are copied by value.
template <>
struct CopyForDeferredHelper<MaglevCompilationInfo*>
    : public CopyForDeferredByValue<MaglevCompilationInfo*> {};
// Machine registers are copied by value.
template <>
struct CopyForDeferredHelper<Register>
    : public CopyForDeferredByValue<Register> {};
template <>
struct CopyForDeferredHelper<std::optional<Register>>
    : public CopyForDeferredByValue<std::optional<Register>> {};
template <>
struct CopyForDeferredHelper<DoubleRegister>
    : public CopyForDeferredByValue<DoubleRegister> {};
// Bytecode offsets are copied by value.
template <>
struct CopyForDeferredHelper<BytecodeOffset>
    : public CopyForDeferredByValue<BytecodeOffset> {};
// EagerDeoptInfo pointers are copied by value.
template <>
struct CopyForDeferredHelper<EagerDeoptInfo*>
    : public CopyForDeferredByValue<EagerDeoptInfo*> {};
// LazyDeoptInfo pointers are copied by value.
template <>
struct CopyForDeferredHelper<LazyDeoptInfo*>
    : public CopyForDeferredByValue<LazyDeoptInfo*> {};
// ZoneLabelRef is copied by value.
template <>
struct CopyForDeferredHelper<ZoneLabelRef>
    : public CopyForDeferredByValue<ZoneLabelRef> {};
// MapCompare is copied by value.
template <>
struct CopyForDeferredHelper<MapCompare>
    : public CopyForDeferredByValue<MapCompare> {};
// RegList are copied by value.
template <>
struct CopyForDeferredHelper<RegList> : public CopyForDeferredByValue<RegList> {
};
// Register snapshots are copied by value.
template <>
struct CopyForDeferredHelper<RegisterSnapshot>
    : public CopyForDeferredByValue<RegisterSnapshot> {};
// Feedback slots are copied by value.
template <>
struct CopyForDeferredHelper<FeedbackSlot>
    : public CopyForDeferredByValue<FeedbackSlot> {};
// Heap Refs are copied by value.
template <typename T>
struct CopyForDeferredHelper<
    T, std::enable_if_t<std::is_base_of_v<compiler::ObjectRef, T>>>
    : public CopyForDeferredByValue<T> {};

template <typename T>
T CopyForDeferred(MaglevCompilationInfo* compilation_info, T&& value) {
  return CopyForDeferredHelper<T>::Copy(compilation_info,
                                        std::forward<T>(value));
}

template <typename T>
T CopyForDeferred(MaglevCompilationInfo* compilation_info, T& value) {
  return CopyForDeferredHelper<T>::Copy(compilation_info, value);
}

template <typename T>
T CopyForDeferred(MaglevCompilationInfo* compilation_info, const T& value) {
  return CopyForDeferredHelper<T>::Copy(compilation_info, value);
}

template <typename Function>
struct FunctionArgumentsTupleHelper
    : public FunctionArgumentsTupleHelper<decltype(&Function::operator())> {};

template <typename C, typename R, typename... A>
struct FunctionArgumentsTupleHelper<R (C::*)(A...) const> {
  using FunctionPointer = R (*)(A...);
  using Tuple = std::tuple<A...>;
  static constexpr size_t kSize = sizeof...(A);
};

template <typename R, typename... A>
struct FunctionArgumentsTupleHelper<R (&)(A...)> {
  using FunctionPointer = R (*)(A...);
  using Tuple = std::tuple<A...>;
  static constexpr size_t kSize = sizeof...(A);
};

template <typename T>
struct StripFirstTupleArg;

template <typename T1, typename... T>
struct StripFirstTupleArg<std::tuple<T1, T...>> {
  using Stripped = std::tuple<T...>;
};

template <typename Function>
class DeferredCodeInfoImpl final : public DeferredCodeInfo {
 public:
  using FunctionPointer =
      typename FunctionArgumentsTupleHelper<Function>::FunctionPointer;
  using Tuple = typename StripFirstTupleArg<
      typename FunctionArgumentsTupleHelper<Function>::Tuple>::Stripped;

  template <typename... InArgs>
  explicit DeferredCodeInfoImpl(
      MaglevCompilationInfo* compilation_info,
      MaglevAssembler::TemporaryRegisterScope::SavedData deferred_scratch,
      FunctionPointer function, InArgs&&... args)
      : function(function),
        args(CopyForDeferred(compilation_info, std::forward<InArgs>(args))...),
        deferred_scratch_(deferred_scratch) {}

  DeferredCodeInfoImpl(DeferredCodeInfoImpl&&) = delete;
  DeferredCodeInfoImpl(const DeferredCodeInfoImpl&) = delete;

  void Generate(MaglevAssembler* masm) override {
    MaglevAssembler::TemporaryRegisterScope scratch_scope(masm,
                                                          deferred_scratch_);
#ifdef DEBUG
    masm->set_allow_call(allow_call_);
    masm->set_allow_deferred_call(allow_call_);
    masm->set_allow_allocate(allow_allocate_);
#endif  // DEBUG
    std::apply(function,
               std::tuple_cat(std::make_tuple(masm), std::move(args)));
#ifdef DEBUG
    masm->set_allow_call(false);
    masm->set_allow_deferred_call(false);
    masm->set_allow_allocate(false);
#endif  // DEBUG
  }

#ifdef DEBUG
  void set_allow_call(bool value) { allow_call_ = value; }
  void set_allow_allocate(bool value) { allow_allocate_ = value; }
#endif  // DEBUG

 private:
  FunctionPointer function;
  Tuple args;
  MaglevAssembler::TemporaryRegisterScope::SavedData deferred_scratch_;

#ifdef DEBUG
  bool allow_call_ = false;
  bool allow_allocate_ = false;
#endif  // DEBUG
};

}  // namespace detail

template <typename Function, typename... Args>
inline Label* MaglevAssembler::MakeDeferredCode(Function&& deferred_code_gen,
                                                Args&&... args) {
  using FunctionPointer =
      typename detail::FunctionArgumentsTupleHelper<Function>::FunctionPointer;
  static_assert(
      std::is_invocable_v<FunctionPointer, MaglevAssembler*,
                          decltype(detail::CopyForDeferred(
                              std::declval<MaglevCompilationInfo*>(),
                              std::declval<Args>()))...>,
      "Parameters of deferred_code_gen function should match arguments into "
      "MakeDeferredCode");

  TemporaryRegisterScope scratch_scope(this);
  using DeferredCodeInfoT = detail::DeferredCodeInfoImpl<Function>;
  DeferredCodeInfoT* deferred_code =
      compilation_info()->zone()->New<DeferredCodeInfoT>(
          compilation_info(), scratch_scope.CopyForDefer(), deferred_code_gen,
          std::forward<Args>(args)...);

#ifdef DEBUG
  deferred_code->set_allow_call(allow_deferred_call_);
  deferred_code->set_allow_allocate(allow_allocate_);
#endif  // DEBUG

  code_gen_state()->PushDeferredCode(deferred_code);
  return &deferred_code->deferred_code_label;
}

// Note this doesn't take capturing lambdas by design, since state may
// change until `deferred_code_gen` is actually executed. Use either a
// non-capturing lambda, or a plain function pointer.
template <typename Function, typename... Args>
inline void MaglevAssembler::JumpToDeferredIf(Condition cond,
                                              Function&& deferred_code_gen,
                                              Args&&... args) {
  if (v8_flags.code_comments) {
    RecordComment("-- Jump to deferred code");
  }
  JumpIf(cond, MakeDeferredCode<Function, Args...>(
                   std::forward<Function>(deferred_code_gen),
                   std::forward<Args>(args)...));
}

template <typename T>
inline void AllocateSlow(MaglevAssembler* masm,
                         RegisterSnapshot register_snapshot, Register object,
                         Builtin builtin, T size_in_bytes, ZoneLabelRef done) {
  // Remove {object} from snapshot, since it is the returned allocated
  // HeapObject.
  register_snapshot.live_registers.clear(object);
  register_snapshot.live_tagged_registers.clear(object);
  {
    SaveRegisterStateForCall save_register_state(masm, register_snapshot);
    using D = AllocateDescriptor;
    masm->Move(D::GetRegisterParameter(D::kRequestedSize), size_in_bytes);
    masm->CallBuiltin(builtin);
    save_register_state.DefineSafepoint();
    masm->Move(object, kReturnRegister0);
  }
  masm->Jump(*done);
}

inline void MaglevAssembler::SmiToDouble(DoubleRegister result, Register smi) {
  AssertSmi(smi);
  SmiUntag(smi);
  Int32ToDouble(result, smi);
}

inline void MaglevAssembler::AssertContextCellState(Register cell,
                                                    ContextCell::State state,
                                                    Condition condition) {
  if (!v8_flags.slow_debug_code) return;
  TemporaryRegisterScope temps(this);
  Register scratch = temps.AcquireScratch();
  LoadContextCellState(scratch, cell);
  CompareInt32AndAssert(scratch, static_cast<int>(state), condition,
                        AbortReason::kUnexpectedValue);
}

inline void MaglevAssembler::LoadContextCellTaggedValue(Register value,
                                                        Register cell) {
  static_assert(ContextCell::kConst == 0);
  static_assert(ContextCell::kSmi == 1);
  AssertContextCellState(cell, ContextCell::kSmi, kLessThanEqual);
  LoadTaggedField(value, cell, offsetof(ContextCell, tagged_value_));
}

inline void MaglevAssembler::StoreContextCellSmiValue(Register cell,
                                                      Register value) {
  StoreTaggedFieldNoWriteBarrier(cell, offsetof(ContextCell, tagged_value_),
                                 value);
}

// static
inline bool MaglevAssembler::CanStoreTaggedConstant(ValueNode* value) {
  if (!kSupportsStoreTaggedConstant) return false;
  switch (value->opcode()) {
    case Opcode::kSmiConstant:
#if V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_LOONG64
      return value->Cast<SmiConstant>()->value() == Smi::zero();
#else
    case Opcode::kHeapConstant:
      return true;
    case Opcode::kRootConstant:
      return CanBeImmediate(value->Cast<RootConstant>()->index());
#endif  // V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_LOONG64
    default:
      return false;
  }
}

#if !V8_TARGET_ARCH_X64 && !V8_TARGET_ARCH_ARM64 && !V8_TARGET_ARCH_LOONG64
inline void MaglevAssembler::StoreTaggedFieldNoWriteBarrier(
    Register object, int offset, ValueNode* constant) {
  // See {kSupportsStoreTaggedConstant}.
  UNREACHABLE();
}
inline void MaglevAssembler::StoreTaggedFieldNoWriteBarrier(
    Register object, int offset, Handle<HeapObject> constant) {
  UNREACHABLE();
}
#endif  // !V8_TARGET_ARCH_X64 && !V8_TARGET_ARCH_ARM64 &&
        // !V8_TARGET_ARCH_LOONG64

#if !V8_TARGET_ARCH_ARM64
inline void MaglevAssembler::JumpIfInt32IndexOutOfBounds(Register index,
                                                         Register length,
                                                         Label* target) {
  // This also handles negative indices.
  SignExtend32To64Bits(index, index);
  CompareIntPtrAndJumpIf(index, length, kUnsignedGreaterThanEqual, target);
}
#endif  // !V8_TARGET_ARCH_ARM64

#if !defined(V8_TARGET_ARCH_RISCV64) && !defined(V8_TARGET_ARCH_LOONG64)

inline void MaglevAssembler::CompareInstanceTypeAndJumpIf(
    Register map, InstanceType type, Condition cond, Label* target,
    Label::Distance distance) {
  CompareInstanceType(map, type);
  JumpIf(cond, target, distance);
}

template <typename NodeT>
inline void MaglevAssembler::CompareInstanceTypeRangeAndEagerDeoptIf(
    Register map, Register instance_type_out, InstanceType lower_limit,
    InstanceType higher_limit, Condition cond, DeoptimizeReason reason,
    NodeT* node) {
  CompareInstanceTypeRange(map, instance_type_out, lower_limit, higher_limit);
  EmitEagerDeoptIf(cond, reason, node);
}

template <typename NodeT>
inline void MaglevAssembler::CompareRootAndEmitEagerDeoptIf(
    Register reg, RootIndex index, Condition cond, DeoptimizeReason reason,
    NodeT* node) {
  CompareRoot(reg, index);
  EmitEagerDeoptIf(cond, reason, node);
}

template <typename NodeT>
inline void MaglevAssembler::CompareMapWithRootAndEmitEagerDeoptIf(
    Register reg, RootIndex index, Register scratch, Condition cond,
    DeoptimizeReason reason, NodeT* node) {
  CompareMapWithRoot(reg, index, scratch);
  EmitEagerDeoptIf(cond, reason, node);
}

template <typename NodeT>
inline void MaglevAssembler::CompareTaggedRootAndEmitEagerDeoptIf(
    Register reg, RootIndex index, Condition cond, DeoptimizeReason reason,
    NodeT* node) {
  CompareTaggedRoot(reg, index);
  EmitEagerDeoptIf(cond, reason, node);
}

template <typename NodeT>
inline void MaglevAssembler::CompareUInt32AndEmitEagerDeoptIf(
    Register reg, int imm, Condition cond, DeoptimizeReason reason,
    NodeT* node) {
  RecordComment("-- Jump to eager deopt");
  CompareInt32AndJumpIf(reg, imm, cond, GetDeoptLabel(node, reason));
}
#endif

inline void MaglevAssembler::CompareInt32AndBranch(Register r1, int32_t value,
                                                   Condition cond,
                                                   BasicBlock* if_true,
                                                   BasicBlock* if_false,
                                                   BasicBlock* next_block) {
  CompareInt32AndBranch(r1, value, cond, if_true->label(), Label::kFar,
                        if_true == next_block, if_false->label(), Label::kFar,
                        if_false == next_block);
}

inline void MaglevAssembler::CompareInt32AndBranch(Register r1, Register r2,
                                                   Condition cond,
                                                   BasicBlock* if_true,
                                                   BasicBlock* if_false,
                                                   BasicBlock* next_block) {
  CompareInt32AndBranch(r1, r2, cond, if_true->label(), Label::kFar,
                        if_true == next_block, if_false->label(), Label::kFar,
                        if_false == next_block);
}

// static
inline std::optional<int32_t> MaglevAssembler::TryGetInt32Immediate(
    Input input) {
  ValueNode* node = input.node();
  if (auto* constant = node->TryCast<Int32Constant>()) {
    return constant->value();
  }
  if (auto* constant = node->TryCast<Uint32Constant>()) {
    // The bits the register would hold: above INT32_MAX they are a negative
    // immediate, which an unsigned condition reads as the constant's value.
    return static_cast<int32_t>(constant->value());
  }
  return std::nullopt;
}

// static
inline std::optional<MaglevAssembler::ImmediateCompare>
MaglevAssembler::TryGetImmediateCompare(Input left, Input right,
                                        Condition cond) {
  // A Uint32Constant is only ordered unsigned, which keeps the value of its
  // bits above INT32_MAX. An Int32Constant is ordered either way: a bounds
  // check compares its index unsigned against the length.
  DCHECK_IMPLIES(
      left.node()->Is<Uint32Constant>() || right.node()->Is<Uint32Constant>(),
      !IsSignedCondition(cond));
  if (auto value = TryGetInt32Immediate(right)) {
    return ImmediateCompare{ToRegister(left), *value, cond};
  }
  if (auto value = TryGetInt32Immediate(left)) {
    return ImmediateCompare{ToRegister(right), *value, CommuteCondition(cond)};
  }
  return std::nullopt;
}

inline void MaglevAssembler::CompareInt32AndJumpIf(Input left, Input right,
                                                   Condition cond,
                                                   Label* target,
                                                   Label::Distance distance) {
  if (auto imm = TryGetImmediateCompare(left, right, cond)) {
    CompareInt32AndJumpIf(imm->reg, imm->value, imm->cond, target, distance);
  } else {
    CompareInt32AndJumpIf(ToRegister(left), ToRegister(right), cond, target,
                          distance);
  }
}

inline void MaglevAssembler::CompareInt32AndBranch(Input left, Input right,
                                                   Condition cond,
                                                   BasicBlock* if_true,
                                                   BasicBlock* if_false,
                                                   BasicBlock* next_block) {
  if (auto imm = TryGetImmediateCompare(left, right, cond)) {
    CompareInt32AndBranch(imm->reg, imm->value, imm->cond, if_true, if_false,
                          next_block);
  } else {
    CompareInt32AndBranch(ToRegister(left), ToRegister(right), cond, if_true,
                          if_false, next_block);
  }
}

inline void MaglevAssembler::CompareIntPtrAndBranch(Register r1, int32_t value,
                                                    Condition cond,
                                                    BasicBlock* if_true,
                                                    BasicBlock* if_false,
                                                    BasicBlock* next_block) {
  CompareIntPtrAndBranch(r1, value, cond, if_true->label(), Label::kFar,
                         if_true == next_block, if_false->label(), Label::kFar,
                         if_false == next_block);
}

inline void MaglevAssembler::CompareTaggedAndBranch(
    Register r1, Tagged<Smi> value, Condition cond, BasicBlock* if_true,
    BasicBlock* if_false, BasicBlock* next_block) {
  // Branch's fallthrough resolution, around CompareTaggedAndJumpIf.
  if (if_false == next_block) {
    if (if_true == next_block) {
      // If both paths are a fallthrough, do nothing.
      DCHECK_EQ(if_true, if_false);
      return;
    }
    // Jump over the false block if true, otherwise fall through into it.
    CompareTaggedAndJumpIf(r1, value, cond, if_true->label());
  } else {
    // Jump to the false block if true.
    CompareTaggedAndJumpIf(r1, value, NegateCondition(cond), if_false->label());
    // Jump to the true block if it's not the next block.
    if (if_true != next_block) {
      Jump(if_true->label());
    }
  }
}

inline void MaglevAssembler::Branch(Condition condition, BasicBlock* if_true,
                                    BasicBlock* if_false,
                                    BasicBlock* next_block) {
  Branch(condition, if_true->label(), Label::kFar, if_true == next_block,
         if_false->label(), Label::kFar, if_false == next_block);
}

inline void MaglevAssembler::Branch(Condition condition, Label* if_true,
                                    Label::Distance true_distance,
                                    bool fallthrough_when_true, Label* if_false,
                                    Label::Distance false_distance,
                                    bool fallthrough_when_false) {
  if (fallthrough_when_false) {
    if (fallthrough_when_true) {
      // If both paths are a fallthrough, do nothing.
      DCHECK_EQ(if_true, if_false);
      return;
    }
    // Jump over the false block if true, otherwise fall through into it.
    JumpIf(condition, if_true, true_distance);
  } else {
    // Jump to the false block if true.
    JumpIf(NegateCondition(condition), if_false, false_distance);
    // Jump to the true block if it's not the next block.
    if (!fallthrough_when_true) {
      Jump(if_true, true_distance);
    }
  }
}

inline std::optional<bool> MaglevAssembler::TryEvaluateIsRootConstant(
    Input input, RootIndex root_index) {
  DCHECK(RootsTable::IsImmortalImmovable(root_index));
  ValueNode* node = input.node();
  if (!IsConstantNode(node->opcode())) {
    DCHECK(!input.operand().IsConstant());
    return std::nullopt;
  }
  if (auto* constant = node->TryCast<RootConstant>()) {
    if (constant->index() == root_index) return true;
    DCHECK(RootsTable::IsImmortalImmovable(constant->index()));
    return isolate()->root(constant->index()) == isolate()->root(root_index);
  }
  // Immortal-immovable roots are canonicalized to RootConstant by
  // Graph::GetConstant.
  return false;
}

inline void MaglevAssembler::LoadTaggedField(Register result,
                                             MemOperand operand) {
  MacroAssembler::LoadTaggedField(result, operand);
}

inline void MaglevAssembler::LoadTaggedField(Register result, Register object,
                                             int offset) {
  MacroAssembler::LoadTaggedField(result, FieldMemOperand(object, offset));
}

inline void MaglevAssembler::LoadTaggedSignedField(Register result,
                                                   MemOperand operand) {
  MacroAssembler::LoadTaggedField(result, operand);
}

inline void MaglevAssembler::LoadTaggedSignedField(Register result,
                                                   Register object,
                                                   int offset) {
  MacroAssembler::LoadTaggedField(result, FieldMemOperand(object, offset));
}

inline void MaglevAssembler::LoadAndUntagTaggedSignedField(Register result,
                                                           Register object,
                                                           int offset) {
  MacroAssembler::SmiUntagField(result, FieldMemOperand(object, offset));
}

inline void MaglevAssembler::LoadHeapNumberOrOddballValue(DoubleRegister result,
                                                          Register object) {
  static_assert(offsetof(HeapNumber, value_) ==
                offsetof(Oddball, to_number_raw_));
  LoadHeapNumberValue(result, object);
}

inline void MaglevAssembler::StoreHeapNumberValue(DoubleRegister value,
                                                  Register heap_number) {
  StoreFloat64(FieldMemOperand(heap_number, offsetof(HeapNumber, value_)),
               value);
}

namespace detail {

#ifdef DEBUG
inline bool ClobberedBy(RegList written_registers, Register reg) {
  return written_registers.has(reg);
}
inline bool ClobberedBy(RegList written_registers, DoubleRegister reg) {
  return false;
}
inline bool ClobberedBy(RegList written_registers,
                        DirectHandle<Object> handle) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, Tagged<Smi> smi) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, Tagged<TaggedIndex> index) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, int32_t imm) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, ExternalReference ref) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, RootIndex index) {
  return false;
}
inline bool ClobberedBy(RegList written_registers, ConstInput input) {
  if (!input.location()->IsGeneralRegister()) return false;
  return ClobberedBy(written_registers,
                     input.location()->AssignedGeneralRegister());
}

inline bool ClobberedBy(DoubleRegList written_registers, Register reg) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers, DoubleRegister reg) {
  return written_registers.has(reg);
}
inline bool ClobberedBy(DoubleRegList written_registers,
                        DirectHandle<Object> handle) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers, Tagged<Smi> smi) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers,
                        Tagged<TaggedIndex> index) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers, int32_t imm) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers,
                        ExternalReference ref) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers, RootIndex index) {
  return false;
}
inline bool ClobberedBy(DoubleRegList written_registers, ConstInput input) {
  if (!input.location()->IsDoubleRegister()) return false;
  return ClobberedBy(written_registers,
                     input.location()->AssignedDoubleRegister());
}

// We don't know what's inside machine registers or operands, so assume they
// match.
inline bool MachineTypeMatches(MachineType type, Register reg) {
  return !IsFloatingPoint(type.representation());
}
inline bool MachineTypeMatches(MachineType type, DoubleRegister reg) {
  return IsFloatingPoint(type.representation());
}
inline bool MachineTypeMatches(MachineType type, MemOperand reg) {
  return true;
}
inline bool MachineTypeMatches(MachineType type,
                               DirectHandle<HeapObject> handle) {
  return type.IsTagged() && !type.IsTaggedSigned();
}
inline bool MachineTypeMatches(MachineType type, Tagged<Smi> smi) {
  return type.IsTagged() && !type.IsTaggedPointer();
}
inline bool MachineTypeMatches(MachineType type, Tagged<TaggedIndex> index) {
  // TaggedIndex doesn't have a separate type, so check for the same type as for
  // Smis.
  return type.IsTagged() && !type.IsTaggedPointer();
}
inline bool MachineTypeMatches(MachineType type, int32_t imm) {
  // 32-bit immediates can be used for 64-bit params -- they'll be
  // zero-extended.
  return type.representation() == MachineRepresentation::kWord32 ||
         type.representation() == MachineRepresentation::kWord64;
}
inline bool MachineTypeMatches(MachineType type, ExternalReference ref) {
  return type.representation() == MachineType::PointerRepresentation();
}
inline bool MachineTypeMatches(MachineType type, RootIndex index) {
  return type.IsTagged() && !type.IsTaggedSigned();
}
inline bool MachineTypeMatches(MachineType type, ConstInput input) {
  if (type.representation() == input.node()->GetMachineRepresentation()) {
    return true;
  }
  if (type.IsTagged()) {
    return input.node()->is_tagged();
  }
  return false;
}

template <typename Descriptor, std::ranges::range T>
// requires std::ranges::range<T>
void CheckArg(MaglevAssembler* masm, T& range, int& i) {
  for (auto it = range.begin(), end = range.end(); it != end; ++it, ++i) {
    if (i >= Descriptor::GetParameterCount()) {
      CHECK(Descriptor::AllowVarArgs());
    }
    CHECK(MachineTypeMatches(Descriptor::GetParameterType(i), *it));
  }
}

template <typename Descriptor, typename Arg>
void CheckArg(MaglevAssembler* masm, Arg& arg, int& i) {
  if (i >= Descriptor::GetParameterCount()) {
    CHECK(Descriptor::AllowVarArgs());
  }
  CHECK(MachineTypeMatches(Descriptor::GetParameterType(i), arg));
  ++i;
}

template <typename Descriptor, typename... Args>
void CheckArgs(MaglevAssembler* masm, const std::tuple<Args...>& args) {
  int i = 0;
  base::tuple_for_each(args,
                       [&](auto&& arg) { CheckArg<Descriptor>(masm, arg, i); });
  if (Descriptor::AllowVarArgs()) {
    CHECK_GE(i, Descriptor::GetParameterCount());
  } else {
    CHECK_EQ(i, Descriptor::GetParameterCount());
  }
}

#else  // DEBUG

template <typename Descriptor, typename... Args>
void CheckArgs(Args&&... args) {}

#endif  // DEBUG

template <typename Descriptor, typename... Args>
void PushArgumentsForBuiltin(MaglevAssembler* masm, std::tuple<Args...> args) {
  std::apply(
      [&](auto&&... stack_args) {
        if (Descriptor::kStackArgumentOrder == StackArgumentOrder::kDefault) {
          masm->Push(std::forward<decltype(stack_args)>(stack_args)...);
        } else {
          masm->PushReverse(std::forward<decltype(stack_args)>(stack_args)...);
        }
      },
      args);
}

template <typename Descriptor>
void PushArgumentsForBuiltin(MaglevAssembler* masm, std::tuple<> empty_args) {}

template <Builtin kBuiltin, typename... Args>
void MoveArgumentsForBuiltin(MaglevAssembler* masm, Args&&... args) {
  using Descriptor = typename CallInterfaceDescriptorFor<kBuiltin>::type;

  // Put the args into a tuple for easier manipulation.
  std::tuple<Args&&...> args_tuple{std::forward<Args>(args)...};

  // If there is a context, the first argument is the context parameter. Use
  // the remaining args as the actual arguments. We pass the context first
  // instead of last to avoid ambiguity around dealing with on-stack
  // arguments.
  constexpr size_t context_args = Descriptor::HasContextParameter() ? 1 : 0;
  static_assert(context_args <= std::tuple_size_v<decltype(args_tuple)>,
                "Not enough arguments passed in to builtin (are you missing a "
                "context argument?)");
  auto args_tuple_without_context = base::tuple_drop<context_args>(args_tuple);
  CheckArgs<Descriptor>(masm, args_tuple_without_context);

  // Split args into register and stack args.
  static_assert(Descriptor::GetRegisterParameterCount() <=
                    std::tuple_size_v<decltype(args_tuple_without_context)>,
                "Not enough arguments passed in to builtin (are you missing a "
                "context argument?)");
  auto register_args =
      base::tuple_head<Descriptor::GetRegisterParameterCount()>(
          args_tuple_without_context);
  auto stack_args = base::tuple_drop<Descriptor::GetRegisterParameterCount()>(
      args_tuple_without_context);

  // Split stack args into fixed and variable.
  static_assert(
      Descriptor::GetStackParameterCount() <=
          std::tuple_size_v<decltype(stack_args)>,
      "Not enough stack arguments passed in to builtin (are you missing a "
      "context argument?)");
  auto fixed_stack_args =
      base::tuple_head<Descriptor::GetStackParameterCount()>(stack_args);
  auto vararg_stack_args =
      base::tuple_drop<Descriptor::GetStackParameterCount()>(stack_args);

  if constexpr (!Descriptor::AllowVarArgs()) {
    static_assert(std::tuple_size_v<decltype(vararg_stack_args)> == 0,
                  "Too many arguments passed in to builtin that expects no "
                  "vararg stack arguments");
  }

  // First push stack arguments (if any), since some of these may be in
  // registers and we don't want to clobber them. This supports any thing
  // `masm->Push` supports, including iterator ranges, so the tuple size may be
  // smaller than the number of arguments actually pushed. We push fixed and
  // vararg stack arguments separately, so that there's an appropriate amount
  // of padding between them.
  if (Descriptor::kStackArgumentOrder == StackArgumentOrder::kDefault) {
    PushArgumentsForBuiltin<Descriptor>(
        masm, std::forward<decltype(fixed_stack_args)>(fixed_stack_args));
    PushArgumentsForBuiltin<Descriptor>(
        masm, std::forward<decltype(vararg_stack_args)>(vararg_stack_args));
  } else {
    PushArgumentsForBuiltin<Descriptor>(
        masm, std::forward<decltype(vararg_stack_args)>(vararg_stack_args));
    PushArgumentsForBuiltin<Descriptor>(
        masm, std::forward<decltype(fixed_stack_args)>(fixed_stack_args));
  }

// Then, set register arguments.
// TODO(leszeks): Use the parallel move helper to do register moves, instead
// of detecting clobbering.
#ifdef DEBUG
  RegList written_registers = {};
  DoubleRegList written_double_registers = {};
#endif  // DEBUG

  base::tuple_for_each_with_index(register_args, [&](auto&& arg, auto index) {
    using Arg = decltype(arg);
    static_assert(index < Descriptor::GetRegisterParameterCount());

    // Make sure the argument wasn't clobbered by any previous write.
    DCHECK(!ClobberedBy(written_registers, arg));
    DCHECK(!ClobberedBy(written_double_registers, arg));

    static constexpr bool use_double_register =
        IsFloatingPoint(Descriptor::GetParameterType(index).representation());
    if constexpr (use_double_register) {
      DoubleRegister target = Descriptor::GetDoubleRegisterParameter(index);
      if constexpr (std::is_same_v<Input, std::decay_t<Arg>>) {
        DCHECK_EQ(target, arg.AssignedDoubleRegister());
        USE(target);
      } else {
        masm->Move(target, std::forward<Arg>(arg));
      }
#ifdef DEBUG
      written_double_registers.set(target);
#endif  // DEBUG
    } else {
      Register target = Descriptor::GetRegisterParameter(index);
      if constexpr (std::is_same_v<Input, std::decay_t<Arg>>) {
        DCHECK_EQ(target, arg.location()->AssignedGeneralRegister());
        USE(target);
      } else {
        masm->Move(target, std::forward<Arg>(arg));
      }
#ifdef DEBUG
      written_registers.set(target);
#endif  // DEBUG
    }

    // TODO(leszeks): Support iterator range for register args.
  });

  // Set the context last (to avoid clobbering).
  if constexpr (Descriptor::HasContextParameter()) {
    auto&& context = std::get<0>(args_tuple);
    DCHECK(!ClobberedBy(written_registers, context));
    DCHECK(!ClobberedBy(written_double_registers, context));
    DCHECK(MachineTypeMatches(MachineType::AnyTagged(), context));

    if constexpr (std::is_same_v<Input, std::decay_t<decltype(context)>>) {
      DCHECK_EQ(Descriptor::ContextRegister(),
                context.location()->AssignedGeneralRegister());
    } else {
      // Don't allow raw Register here, force materialisation from a constant.
      // This is because setting parameters could have clobbered the register.
      // TODO(leszeks): Include the context register in the parallel moves
      // described above.
      static_assert(!std::is_same_v<Register, std::decay_t<decltype(context)>>);
      masm->Move(Descriptor::ContextRegister(), context);
    }
  }
}

}  // namespace detail

inline void MaglevAssembler::CallJSBuiltin(Builtin builtin,
                                           uint16_t parameter_count) {
  // Non-JS builtins must be called via CallBuiltin().
  DCHECK(Builtins::HasJSLinkage(builtin));

  // This SBXCHECK is a defense-in-depth measure to ensure that we always
  // generate valid calls here (with matching signatures).
  SBXCHECK(Builtins::IsCompatibleJSBuiltin(builtin, parameter_count));

  CallBuiltinImpl(builtin);
}

inline void MaglevAssembler::CallBuiltin(Builtin builtin) {
  // JS builtins must be called via CallJSBuiltin().
  DCHECK(!Builtins::HasJSLinkage(builtin));
  CallBuiltinImpl(builtin);
}

inline void MaglevAssembler::CallBuiltinImpl(Builtin builtin) {
  // Special case allowing calls to DoubleToI, which takes care to preserve all
  // registers and therefore doesn't require special spill handling.
  DCHECK(allow_call() || builtin == Builtin::kDoubleToI
#ifdef V8_DUMPLING
         || builtin == Builtin::kDumpFrame
#endif  // V8_DUMPLING
  );

  // Checking that the allow_allocate effect is correct.
  // TODO(dmercadier): also check this on Bazel (currently disabled by the
  // "ifndef GOOGLE3" check), which requires linking the dynamically generated
  // builtins-effects.cc in the final v8 binary.
#ifndef GOOGLE3
  DCHECK_IMPLIES(!allow_allocate(), builtin == Builtin::kDoubleToI ||
#ifdef V8_DUMPLING
                                        builtin == Builtin::kDumpFrame ||
#endif  // V8_DUMPLING
                                        !BuiltinCanAllocate(builtin));
#endif  // GOOGLE3

  // Temporaries have to be reset before calling CallBuiltin, in case it uses
  // temporaries that alias register parameters.
  TemporaryRegisterScope reset_temps(this);
  reset_temps.ResetToDefault();

  // Make sure that none of the register parameters alias the default
  // temporaries.
#ifdef DEBUG
  CallInterfaceDescriptor descriptor =
      Builtins::CallInterfaceDescriptorFor(builtin);
  for (int i = 0; i < descriptor.GetRegisterParameterCount(); ++i) {
    DCHECK(!reset_temps.Available().has(descriptor.GetRegisterParameter(i)));
  }
#endif

  MacroAssembler::CallBuiltin(builtin);
}

template <Builtin kBuiltin, typename... Args>
inline void MaglevAssembler::CallBuiltin(Args&&... args) {
  ASM_CODE_COMMENT(this);
  detail::MoveArgumentsForBuiltin<kBuiltin>(this, std::forward<Args>(args)...);
  CallBuiltin(kBuiltin);
}

inline void MaglevAssembler::CallRuntime(Runtime::FunctionId fid) {
  DCHECK(allow_call());
  // Temporaries have to be reset before calling CallRuntime, in case it uses
  // temporaries that alias register parameters.
  TemporaryRegisterScope reset_temps(this);
  reset_temps.ResetToDefault();
  MacroAssembler::CallRuntime(fid);
}

inline void MaglevAssembler::CallRuntime(Runtime::FunctionId fid,
                                         int num_args) {
  DCHECK(allow_call());
  // Temporaries have to be reset before calling CallRuntime, in case it uses
  // temporaries that alias register parameters.
  TemporaryRegisterScope reset_temps(this);
  reset_temps.ResetToDefault();
  MacroAssembler::CallRuntime(fid, num_args);
}

inline void MaglevAssembler::SetMapAsRoot(Register object, RootIndex map) {
  StoreTaggedRoot(FieldMemOperand(object, offsetof(HeapObject, map_)), map);
}

inline void MaglevAssembler::SmiTagInt32AndJumpIfFail(
    Register dst, Register src, Label* fail, Label::Distance distance) {
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    JumpIf(NegateCondition(cond), fail, distance);
  } else {
    SmiTag(dst, src);
  }
}

inline void MaglevAssembler::SmiTagInt32AndJumpIfFail(
    Register reg, Label* fail, Label::Distance distance) {
  SmiTagInt32AndJumpIfFail(reg, reg, fail, distance);
}

inline void MaglevAssembler::SmiTagInt32AndJumpIfSuccess(
    Register dst, Register src, Label* success, Label::Distance distance) {
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    JumpIf(cond, success, distance);
  } else {
    SmiTag(dst, src);
    Jump(success);
  }
}

inline void MaglevAssembler::SmiTagInt32AndJumpIfSuccess(
    Register reg, Label* success, Label::Distance distance) {
  SmiTagInt32AndJumpIfSuccess(reg, reg, success, distance);
}

inline void MaglevAssembler::UncheckedSmiTagInt32(Register dst, Register src) {
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    Assert(cond, AbortReason::kInputDoesNotFitSmi);
  } else {
    SmiTag(dst, src);
  }
}

inline void MaglevAssembler::UncheckedSmiTagInt32(Register reg) {
  UncheckedSmiTagInt32(reg, reg);
}

inline void MaglevAssembler::SmiTagUint32AndJumpIfFail(
    Register dst, Register src, Label* fail, Label::Distance distance) {
  // Perform an unsigned comparison against Smi::kMaxValue.
  CompareInt32AndJumpIf(src, Smi::kMaxValue, kUnsignedGreaterThan, fail,
                        distance);
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    Assert(cond, AbortReason::kInputDoesNotFitSmi);
  } else {
    SmiTag(dst, src);
  }
}

inline void MaglevAssembler::SmiTagUint32AndJumpIfFail(
    Register reg, Label* fail, Label::Distance distance) {
  SmiTagUint32AndJumpIfFail(reg, reg, fail, distance);
}

inline void MaglevAssembler::SmiTagIntPtrAndJumpIfFail(
    Register dst, Register src, Label* fail, Label::Distance distance) {
  CheckIntPtrIsSmi(src, fail, distance);
  // If the IntPtr is in the Smi range, we can treat it as Int32.
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    Assert(cond, AbortReason::kInputDoesNotFitSmi);
  } else {
    SmiTag(dst, src);
  }
}

inline void MaglevAssembler::SmiTagIntPtrAndJumpIfSuccess(
    Register dst, Register src, Label* success, Label::Distance distance) {
  Label done;
  SmiTagIntPtrAndJumpIfFail(dst, src, &done);
  Jump(success, distance);
  bind(&done);
}

inline void MaglevAssembler::SmiTagUint32AndJumpIfSuccess(
    Register dst, Register src, Label* success, Label::Distance distance) {
  Label fail;
  SmiTagUint32AndJumpIfFail(dst, src, &fail, Label::Distance::kNear);
  Jump(success, distance);
  bind(&fail);
}

inline void MaglevAssembler::SmiTagUint32AndJumpIfSuccess(
    Register reg, Label* success, Label::Distance distance) {
  SmiTagUint32AndJumpIfSuccess(reg, reg, success, distance);
}

inline void MaglevAssembler::UncheckedSmiTagUint32(Register dst, Register src) {
  if (v8_flags.debug_code) {
    // Perform an unsigned comparison against Smi::kMaxValue.
    CompareInt32AndAssert(src, Smi::kMaxValue, kUnsignedLessThanEqual,
                          AbortReason::kInputDoesNotFitSmi);
  }
  if constexpr (SmiValuesAre31Bits()) {
    Condition cond = TrySmiTagInt32(dst, src);
    Assert(cond, AbortReason::kInputDoesNotFitSmi);
  } else {
    SmiTag(dst, src);
  }
}

inline void MaglevAssembler::UncheckedSmiTagUint32(Register reg) {
  UncheckedSmiTagUint32(reg, reg);
}

inline void MaglevAssembler::CheckIntPtrIsSmi(Register obj, Label* fail,
                                              Label::Distance distance) {
  // TODO(388844115): Optimize this per platform.
  int32_t kSmiMaxValueInt32 = static_cast<int32_t>(Smi::kMaxValue);
  int32_t kSmiMinValueInt32 = static_cast<int32_t>(Smi::kMinValue);
  CompareIntPtrAndJumpIf(obj, kSmiMaxValueInt32, kGreaterThan, fail, distance);
  CompareIntPtrAndJumpIf(obj, kSmiMinValueInt32, kLessThan, fail, distance);
}

inline void MaglevAssembler::SmiAddConstant(Register reg, int value,
                                            Label* fail,
                                            Label::Distance distance) {
  return SmiAddConstant(reg, reg, value, fail, distance);
}

inline void MaglevAssembler::SmiSubConstant(Register reg, int value,
                                            Label* fail,
                                            Label::Distance distance) {
  return SmiSubConstant(reg, reg, value, fail, distance);
}

inline void MaglevAssembler::JumpIfStringMap(Register map, Label* target,
                                             Label::Distance distance,
                                             bool jump_if_true) {
#if V8_STATIC_ROOTS_BOOL
  // All string maps are allocated at the start of the read only heap. Thus,
  // non-strings must have maps with larger (compressed) addresses.
  CompareInt32AndJumpIf(
      map, InstanceTypeChecker::kStringMapUpperBound,
      jump_if_true ? kUnsignedLessThanEqual : kUnsignedGreaterThan, target,
      distance);
#else
#ifdef V8_COMPRESS_POINTERS
  DecompressTagged(map, map);
#endif
  static_assert(FIRST_STRING_TYPE == FIRST_TYPE);
  CompareInstanceTypeAndJumpIf(
      map, LAST_STRING_TYPE,
      jump_if_true ? kUnsignedLessThanEqual : kUnsignedGreaterThan, target,
      distance);
#endif
}


inline void MaglevAssembler::JumpIfString(Register heap_object, Label* target,
                                          Label::Distance distance) {
  TemporaryRegisterScope temps(this);
  Register scratch = temps.AcquireScratch();
#ifdef V8_COMPRESS_POINTERS
  LoadCompressedMap(scratch, heap_object);
#else
  LoadMap(scratch, heap_object);
#endif
  JumpIfStringMap(scratch, target, distance, true);
}

inline void MaglevAssembler::JumpIfNotString(Register heap_object,
                                             Label* target,
                                             Label::Distance distance) {
  TemporaryRegisterScope temps(this);
  Register scratch = temps.AcquireScratch();
#ifdef V8_COMPRESS_POINTERS
  LoadCompressedMap(scratch, heap_object);
#else
  LoadMap(scratch, heap_object);
#endif
  JumpIfStringMap(scratch, target, distance, false);
}

inline void MaglevAssembler::CheckJSAnyIsStringAndBranch(
    Register heap_object, Label* if_true, Label::Distance true_distance,
    bool fallthrough_when_true, Label* if_false, Label::Distance false_distance,
    bool fallthrough_when_false) {
  BranchOnObjectTypeInRange(heap_object, FIRST_STRING_TYPE, LAST_STRING_TYPE,
                            if_true, true_distance, fallthrough_when_true,
                            if_false, false_distance, fallthrough_when_false);
}

inline void MaglevAssembler::StringLength(Register result, Register string) {
  if (v8_flags.debug_code) {
    // Check if {string} is a string.
    AssertObjectTypeInRange(string, FIRST_STRING_TYPE, LAST_STRING_TYPE,
                            AbortReason::kUnexpectedValue);
  }
  LoadSignedField(result, FieldMemOperand(string, offsetof(String, length_)),
                  sizeof(int32_t));
}

inline void MaglevAssembler::LoadThinStringValue(Register result,
                                                 Register string) {
  if (v8_flags.slow_debug_code) {
    TemporaryRegisterScope temps(this);
    Register scratch = temps.AcquireScratch();
    LoadInstanceType(scratch, string);
    Label ok;
    static_assert(base::bits::CountPopulation(kThinStringTagBit) == 1);
    TestInt32AndJumpIfAnySet(scratch, kThinStringTagBit, &ok);
    Abort(AbortReason::kUnexpectedValue);
    bind(&ok);
  }
  LoadTaggedField(result, string, offsetof(ThinString, actual_));
}

void MaglevAssembler::LoadMapForCompare(Register dst, Register obj) {
#ifdef V8_COMPRESS_POINTERS
  MacroAssembler::LoadCompressedMap(dst, obj);
#else
  MacroAssembler::LoadMap(dst, obj);
#endif
}

inline void MaglevAssembler::DefineLazyDeoptPoint(LazyDeoptInfo* info) {
  info->set_deopting_call_return_pc(pc_offset_for_safepoint());
  code_gen_state()->PushLazyDeopt(info);
  safepoint_table_builder()->DefineSafepoint(this);
  MaybeEmitPlaceHolderForDeopt();
}

inline void MaglevAssembler::DefineExceptionHandlerPoint(NodeBase* node) {
  ExceptionHandlerInfo* info = node->exception_handler_info();
#ifdef DEBUG
  info->mark_codegen_registered();
#endif
  if (!info->HasExceptionHandler()) return;
  info->set_pc_offset(pc_offset_for_safepoint());
  code_gen_state()->PushHandlerInfo(node);
}

inline void MaglevAssembler::DefineExceptionHandlerAndLazyDeoptPoint(
    NodeBase* node) {
  DefineExceptionHandlerPoint(node);
  DefineLazyDeoptPoint(node->lazy_deopt_info());
}

inline void SaveRegisterStateForCall::DefineSafepointWithLazyDeopt(
    LazyDeoptInfo* lazy_deopt_info) {
  lazy_deopt_info->set_deopting_call_return_pc(masm->pc_offset_for_safepoint());
  masm->code_gen_state()->PushLazyDeopt(lazy_deopt_info);
  DefineSafepoint();
  masm->MaybeEmitPlaceHolderForDeopt();
}

#ifdef DEBUG
inline void MaglevAssembler::AssertFloat64IsSmi(DoubleRegister value) {
  TemporaryRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Label ok, fail;
  TryTruncateDoubleToInt32(scratch, value, &fail);
  if (!SmiValuesAre32Bits()) {
    CheckInt32IsSmi(scratch, &fail, scratch);
  }
  Jump(&ok);
  bind(&fail);
  Abort(AbortReason::kInputDoesNotFitSmi);
  bind(&ok);
}

inline void MaglevAssembler::AssertHoleyFloat64IsSmi(DoubleRegister value) {
  Label ok;
  ZoneLabelRef fail(this);
  {
    TemporaryRegisterScope temps(this);
    Register scratch = temps.Acquire();
    JumpIfHoleNan(value, scratch, *fail);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    JumpIfUndefinedNan(value, scratch, *fail);
#endif
  }
  AssertFloat64IsSmi(value);
  Jump(&ok);
  bind(*fail);
  Abort(AbortReason::kInputDoesNotFitSmi);
  bind(&ok);
}
#endif

inline void MaglevAssembler::AssertElidedWriteBarrier(
    Register object, Register value, RegisterSnapshot snapshot) {
#if V8_VERIFY_WRITE_BARRIERS
  if (!v8_flags.verify_write_barriers) return;

  ZoneLabelRef ok(this);
  Label* deferred_write_barrier_check = MakeDeferredCode(
      [](MaglevAssembler* masm, ZoneLabelRef ok, Register object,
         Register value, RegisterSnapshot snapshot) {
#ifdef V8_COMPRESS_POINTERS
        masm->DecompressTagged(value, value);
#endif
        {
          TemporaryRegisterScope temps(masm);
          Register scratch = temps.AcquireScratch();
          masm->PreCheckSkippedWriteBarrier(object, value, scratch, *ok);
        }
        masm->CallVerifySkippedWriteBarrierStubSaveRegisters(
            object, value, SaveFPRegsMode::kSave);
        masm->Jump(*ok);
      },
      ok, object, value, snapshot);

  JumpIfNotSmi(value, deferred_write_barrier_check);
  bind(*ok);
#endif  // V8_VERIFY_WRITE_BARRIERS
}

inline void MaglevAssembler::AssertElidedWriteBarrier(
    Register object, ValueNode* value, RegisterSnapshot snapshot) {
#if V8_VERIFY_WRITE_BARRIERS
  if (!v8_flags.verify_write_barriers) return;
  DCHECK(CanStoreTaggedConstant(value));

  // Smis and read-only roots never need a write barrier.
  if (value->Is<SmiConstant>()) return;
  if (value->Is<RootConstant>()) {
    DCHECK(RootsTable::IsReadOnly(value->Cast<RootConstant>()->index()));
    return;
  }
  AssertElidedWriteBarrier(object, value->Cast<HeapConstant>()->object(),
                           snapshot);
#endif  // V8_VERIFY_WRITE_BARRIERS
}

inline void MaglevAssembler::AssertElidedWriteBarrier(
    Register object, compiler::HeapObjectRef value, RegisterSnapshot snapshot) {
#if V8_VERIFY_WRITE_BARRIERS
  if (!v8_flags.verify_write_barriers) return;

  ZoneLabelRef ok(this);
  Label* deferred_write_barrier_check = MakeDeferredCode(
      [](MaglevAssembler* masm, ZoneLabelRef ok, Register object,
         compiler::HeapObjectRef value, RegisterSnapshot snapshot) {
        // Materialize the constant in the scratch register and borrow any
        // other register for the check; this is verification-only code, so
        // saving it around the check is fine.
        TemporaryRegisterScope temps(masm);
        Register value_reg = temps.AcquireScratch();
        masm->Move(value_reg, value.object());
        RegList candidates = kAllocatableGeneralRegisters;
        candidates.clear(object);
        Register scratch = candidates.first();
        masm->Push(scratch);
        Label done;
        masm->PreCheckSkippedWriteBarrier(object, value_reg, scratch, &done);
        masm->CallVerifySkippedWriteBarrierStubSaveRegisters(
            object, value_reg, SaveFPRegsMode::kSave);
        masm->bind(&done);
        masm->Pop(scratch);
        masm->Jump(*ok);
      },
      ok, object, value, snapshot);

  Jump(deferred_write_barrier_check);
  bind(*ok);
#endif  // V8_VERIFY_WRITE_BARRIERS
}

inline void MaglevAssembler::LoadFloatDataViewElement(DoubleRegister result,
                                                      Register data_pointer,
                                                      Register index,
                                                      ExternalArrayType type,
                                                      bool reverse_byte_order) {
  switch (type) {
    case ExternalArrayType::kExternalFloat16Array:
      if (reverse_byte_order) {
        LoadUnalignedFloat16AndReverseByteOrder(result, data_pointer, index);
      } else {
        LoadUnalignedFloat16(result, data_pointer, index);
      }
      break;
    case ExternalArrayType::kExternalFloat32Array:
      if (reverse_byte_order) {
        LoadUnalignedFloat32AndReverseByteOrder(result, data_pointer, index);
      } else {
        LoadUnalignedFloat32(result, data_pointer, index);
      }
      break;
    case ExternalArrayType::kExternalFloat64Array:
      if (reverse_byte_order) {
        LoadUnalignedFloat64AndReverseByteOrder(result, data_pointer, index);
      } else {
        LoadUnalignedFloat64(result, data_pointer, index);
      }
      break;
    default:
      UNREACHABLE();
  }
}

inline void MaglevAssembler::StoreFloatDataViewElement(
    DoubleRegister value, Register data_pointer, Register index,
    ExternalArrayType type, bool reverse_byte_order) {
  switch (type) {
    case ExternalArrayType::kExternalFloat16Array:
      if (reverse_byte_order) {
        ReverseByteOrderAndStoreUnalignedFloat16(data_pointer, index, value);
      } else {
        StoreUnalignedFloat16(data_pointer, index, value);
      }
      break;
    case ExternalArrayType::kExternalFloat32Array:
      if (reverse_byte_order) {
        ReverseByteOrderAndStoreUnalignedFloat32(data_pointer, index, value);
      } else {
        StoreUnalignedFloat32(data_pointer, index, value);
      }
      break;
    case ExternalArrayType::kExternalFloat64Array:
      if (reverse_byte_order) {
        ReverseByteOrderAndStoreUnalignedFloat64(data_pointer, index, value);
      } else {
        StoreUnalignedFloat64(data_pointer, index, value);
      }
      break;
    default:
      UNREACHABLE();
  }
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_MAGLEV_MAGLEV_ASSEMBLER_INL_H_
