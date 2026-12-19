// Use of this source code is governed by a BSD-style license that can be
// Copyright 2021 the V8 project authors. All rights reserved.
// found in the LICENSE file.

#ifndef V8_BASELINE_X64_BASELINE_ASSEMBLER_X64_INL_H_
#define V8_BASELINE_X64_BASELINE_ASSEMBLER_X64_INL_H_

#include <iterator>

#include "src/base/macros.h"
#include "src/baseline/baseline-assembler.h"
#include "src/codegen/assembler.h"
#include "src/codegen/x64/assembler-x64.h"
#include "src/codegen/x64/register-x64.h"
#include "src/objects/feedback-vector.h"
#include "src/objects/literal-objects-inl.h"
#include "src/roots/static-roots.h"

namespace v8 {
namespace internal {
namespace baseline {

namespace detail {

// Avoid using kScratchRegister(==r10) since the macro-assembler doesn't use
// this scope and will conflict.
static constexpr Register kScratchRegisters[] = {r8, r9, r11, r12, r15};
static constexpr int kNumScratchRegisters = std::size(kScratchRegisters);
static constexpr int kMaxRegCacheScratchRegisters = 1;
static constexpr int kMinHandlerScratchRegisters =
    kNumScratchRegisters - kMaxRegCacheScratchRegisters;
static_assert(kMinHandlerScratchRegisters == 4);

#ifdef V8_ENABLE_APX_F
constexpr Register kApxRegCacheRegisters[] = {r16};
static_assert(kMaxRegCacheScratchRegisters +
                  static_cast<int>(std::size(kApxRegCacheRegisters)) <=
              BaselineAssembler::kMaxRegCacheRegs);
#else
static_assert(kMaxRegCacheScratchRegisters <=
              BaselineAssembler::kMaxRegCacheRegs);
#endif  // V8_ENABLE_APX_F

inline BaselineAssembler::RegCachePoolChoice ChooseRegCachePool() {
  BaselineAssembler::RegCachePoolChoice choice;
  // The scratch registers past the handlers' budget.
  for (int i = kMinHandlerScratchRegisters; i < kNumScratchRegisters; ++i) {
    choice.regs[choice.size++] = kScratchRegisters[i];
  }
#ifdef V8_ENABLE_APX_F
  if (UseApxEgpr()) {
    for (Register reg : kApxRegCacheRegisters) {
      choice.regs[choice.size++] = reg;
    }
  }
#endif  // V8_ENABLE_APX_F
  return choice;
}

}  // namespace detail

class BaselineAssembler::ScratchRegisterScope {
 public:
  explicit ScratchRegisterScope(BaselineAssembler* assembler)
      : assembler_(assembler),
        prev_scope_(assembler->scratch_register_scope_),
        registers_used_(prev_scope_ == nullptr ? 0
                                               : prev_scope_->registers_used_) {
    assembler_->scratch_register_scope_ = this;
  }
  ~ScratchRegisterScope() { assembler_->scratch_register_scope_ = prev_scope_; }

  Register AcquireScratch() {
    DCHECK_LT(registers_used_, detail::kNumScratchRegisters);
    int index = registers_used_++;
    Register scratch = detail::kScratchRegisters[index];
    // Handlers may use at most four scratch registers when the cache is on.
    if (V8_UNLIKELY(index >= detail::kMinHandlerScratchRegisters)) {
      CHECK(!assembler_->RegCacheUses(scratch));
    }
    return scratch;
  }

 private:
  BaselineAssembler* assembler_;
  ScratchRegisterScope* prev_scope_;
  int registers_used_;
};

namespace detail {

#define __ masm_->

#ifdef DEBUG
inline bool Clobbers(Register target, MemOperand op) {
  return op.AddressUsesRegister(target);
}
#endif

}  // namespace detail

MemOperand BaselineAssembler::RegisterFrameOperand(
    interpreter::Register interpreter_register) {
  return MemOperand(rbp, interpreter_register.ToOperand() * kSystemPointerSize);
}

void BaselineAssembler::RegisterFrameAddress(
    interpreter::Register interpreter_register, Register rscratch) {
  return __ leaq(rscratch, MemOperand(rbp, interpreter_register.ToOperand() *
                                               kSystemPointerSize));
}
MemOperand BaselineAssembler::FeedbackVectorOperand() {
  return MemOperand(rbp, BaselineFrameConstants::kFeedbackVectorFromFp);
}
MemOperand BaselineAssembler::FeedbackCellOperand() {
  return MemOperand(rbp, BaselineFrameConstants::kFeedbackCellFromFp);
}

void BaselineAssembler::Bind(Label* label) {
  InvalidateRegCache();
  __ bind(label);
}

void BaselineAssembler::JumpTarget() {
  __ endbr64();
}

void BaselineAssembler::Jump(Label* target, Label::Distance distance) {
  __ jmp(target, distance);
}
void BaselineAssembler::JumpIfRoot(Register value, RootIndex index,
                                   Label* target, Label::Distance distance) {
  __ JumpIfRoot(value, index, target, distance);
}
void BaselineAssembler::JumpIfNotRoot(Register value, RootIndex index,
                                      Label* target, Label::Distance distance) {
  __ JumpIfNotRoot(value, index, target, distance);
}
void BaselineAssembler::JumpIfSmi(Register value, Label* target,
                                  Label::Distance distance) {
  __ JumpIfSmi(value, target, distance);
}
void BaselineAssembler::JumpIfNotSmi(Register value, Label* target,
                                     Label::Distance distance) {
  __ JumpIfNotSmi(value, target, distance);
}

void BaselineAssembler::TestAndBranch(Register value, int mask, Condition cc,
                                      Label* target, Label::Distance distance) {
  if ((mask & 0xff) == mask) {
    __ testb(value, Immediate(mask));
  } else {
    __ testl(value, Immediate(mask));
  }
  __ j(cc, target, distance);
}

void BaselineAssembler::JumpIf(Condition cc, Register lhs, const Operand& rhs,
                               Label* target, Label::Distance distance) {
  __ cmpq(lhs, rhs);
  __ j(cc, target, distance);
}

#if V8_STATIC_ROOTS_BOOL
void BaselineAssembler::JumpIfJSAnyIsPrimitive(Register heap_object,
                                               Label* target,
                                               Label::Distance distance) {
  __ AssertNotSmi(heap_object);
  ScratchRegisterScope temps(this);
  Register scratch = temps.AcquireScratch();
  __ JumpIfJSAnyIsPrimitive(heap_object, scratch, target, distance);
}
#endif  // V8_STATIC_ROOTS_BOOL

void BaselineAssembler::JumpIfObjectTypeFast(Condition cc, Register object,
                                             InstanceType instance_type,
                                             Label* target,
                                             Label::Distance distance) {
  __ AssertNotSmi(object);
  ScratchRegisterScope temps(this);
  Register scratch = temps.AcquireScratch();
  if (cc == Condition::kEqual || cc == Condition::kNotEqual) {
    __ IsObjectType(object, instance_type, scratch);
  } else {
    __ CmpObjectType(object, instance_type, scratch);
  }
  __ j(cc, target, distance);
}

void BaselineAssembler::JumpIfObjectType(Condition cc, Register object,
                                         InstanceType instance_type,
                                         Register map, Label* target,
                                         Label::Distance distance) {
  __ AssertNotSmi(object);
  __ CmpObjectType(object, instance_type, map);
  __ j(cc, target, distance);
}
void BaselineAssembler::JumpIfInstanceType(Condition cc, Register map,
                                           InstanceType instance_type,
                                           Label* target,
                                           Label::Distance distance) {
  if (v8_flags.debug_code) {
    __ AssertMap(map);
  }
  __ CmpInstanceType(map, instance_type);
  __ j(cc, target, distance);
}
void BaselineAssembler::JumpIfPointer(Condition cc, Register value,
                                      MemOperand operand, Label* target,
                                      Label::Distance distance) {
  __ cmpq(value, operand);
  __ j(cc, target, distance);
}
void BaselineAssembler::JumpIfSmi(Condition cc, Register lhs, Tagged<Smi> smi,
                                  Label* target, Label::Distance distance) {
  __ SmiCompare(lhs, smi);
  __ j(cc, target, distance);
}
void BaselineAssembler::JumpIfSmi(Condition cc, Register lhs, Register rhs,
                                  Label* target, Label::Distance distance) {
  __ SmiCompare(lhs, rhs);
  __ j(cc, target, distance);
}

#ifdef V8_ENABLE_SPARKPLUG_PLUS
void BaselineAssembler::JumpIfNotBothSmi(Register lhs, Register rhs,
                                         Label* target,
                                         Label::Distance distance) {
  ScratchRegisterScope temps(this);
  Register tmp = temps.AcquireScratch();
  __ movq(tmp, lhs);
  __ orq(tmp, rhs);
  __ JumpIfNotSmi(tmp, target, distance);
}

void BaselineAssembler::JumpIfTagged(Condition cc, Register lhs, Register rhs,
                                     Label* target, Label::Distance distance) {
  __ cmp_tagged(lhs, rhs);
  __ j(cc, target, distance);
}

void BaselineAssembler::SmiAddConstantAndJumpIfOverflow(
    Register value, int constant, Label* overflow, Label::Distance distance) {
  DCHECK(Smi::IsValid(constant));
  ScratchRegisterScope scope(this);
  Register tmp = scope.AcquireScratch();
  if (SmiValuesAre31Bits()) {
    __ movl(tmp, value);
    __ addl(tmp, Immediate(Smi::FromInt(constant)));
    __ j(kOverflow, overflow, distance);
    __ movsxlq(value, tmp);
  } else {
    DCHECK(SmiValuesAre32Bits());
    __ Move(tmp, Smi::FromInt(constant));
    __ addq(tmp, value);
    __ j(kOverflow, overflow, distance);
    __ movq(value, tmp);
  }
}

void BaselineAssembler::SmiAddSubAndJumpIfOverflow(
    Register output, Register lhs, Tagged<Smi> rhs, Operation operation,
    Label* overflow, Label::Distance distance) {
  DCHECK(IsInlineSmiArithmeticBinaryOperationSupported(operation));

  ScratchRegisterScope scope(this);
  Register result = scope.AcquireScratch();
  if (SmiValuesAre31Bits()) {
    __ movl(result, lhs);
    switch (operation) {
      case Operation::kAdd:
        __ addl(result, Immediate(rhs));
        break;
      case Operation::kSubtract:
        __ subl(result, Immediate(rhs));
        break;
      default:
        UNREACHABLE();
    }
    __ j(kOverflow, overflow, distance);
    __ movl(output, result);
  } else {
    DCHECK(SmiValuesAre32Bits());
    Register tmp = scope.AcquireScratch();
    __ Move(tmp, rhs);
    __ movq(result, lhs);
    switch (operation) {
      case Operation::kAdd:
        __ addq(result, tmp);
        break;
      case Operation::kSubtract:
        __ subq(result, tmp);
        break;
      default:
        UNREACHABLE();
    }
    __ j(kOverflow, overflow, distance);
    __ movq(output, result);
  }
}

void BaselineAssembler::SmiBitwiseOp(Register lhs, Tagged<Smi> rhs,
                                     Operation operation) {
  DCHECK(IsInlineSmiBitwiseBinaryOperationSupported(operation));

  if (SmiValuesAre31Bits()) {
    switch (operation) {
      case Operation::kShiftRight: {
        const int shift = rhs.value() & 31;
        if (shift == 0) return;
        // Shift the tagged value, then clear the bit shifted into the Smi tag.
        static_assert(kSmiTag == 0);
        __ sarl(lhs, Immediate(shift));
        __ andl(lhs, Immediate(~kSmiTagMask));
        break;
      }
      case Operation::kBitwiseAnd:
        __ andl(lhs, Immediate(rhs));
        break;
      case Operation::kBitwiseOr:
        __ orl(lhs, Immediate(rhs));
        break;
      case Operation::kBitwiseXor:
        __ xorl(lhs, Immediate(rhs));
        break;
      default:
        UNREACHABLE();
    }
  } else {
    DCHECK(SmiValuesAre32Bits());
    ScratchRegisterScope scope(this);
    Register tmp = scope.AcquireScratch();
    switch (operation) {
      case Operation::kShiftRight: {
        const int shift = rhs.value() & 31;
        if (shift == 0) return;
        // Combine untagging with the shift, then restore the Smi tag and
        // padding.
        __ sarq(lhs, Immediate(kSmiShiftSize + kSmiTagSize + shift));
        __ shlq(lhs, Immediate(kSmiShiftSize + kSmiTagSize));
        break;
      }
      case Operation::kBitwiseAnd: {
        __ Move(tmp, rhs);
        __ andq(lhs, tmp);
        break;
      }
      case Operation::kBitwiseOr: {
        __ Move(tmp, rhs);
        __ orq(lhs, tmp);
        break;
      }
      case Operation::kBitwiseXor: {
        __ Move(tmp, rhs);
        __ xorq(lhs, tmp);
        break;
      }
      default:
        UNREACHABLE();
    }
  }
}

#endif  // V8_ENABLE_SPARKPLUG_PLUS

void BaselineAssembler::JumpIfImmediate(Condition cc, Register left, int right,
                                        Label* target,
                                        Label::Distance distance) {
  __ cmpq(left, Immediate(right));
  __ j(cc, target, distance);
}

// cmp_tagged
void BaselineAssembler::JumpIfTagged(Condition cc, Register value,
                                     MemOperand operand, Label* target,
                                     Label::Distance distance) {
  __ cmp_tagged(value, operand);
  __ j(cc, target, distance);
}
void BaselineAssembler::JumpIfTagged(Condition cc, MemOperand operand,
                                     Register value, Label* target,
                                     Label::Distance distance) {
  __ cmp_tagged(operand, value);
  __ j(cc, target, distance);
}

#ifdef V8_STATIC_ROOTS
void BaselineAssembler::JumpIfStaticRootToBoolean(
    Register value, Label* true_target, Label::Distance true_distance,
    Label* false_target, Label::Distance false_distance) {
  ASM_CODE_COMMENT(masm_);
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

  // Smi zero is falsey.
  __ Cmp(value, Smi::zero());
  __ j(kEqual, false_target, false_distance);
  // Other Smis are true.
  __ JumpIfSmi(value, true_target, true_distance);
  // The falsey static roots are at the start of the cage, just before the true
  // value.
  __ cmp_tagged(value, Immediate(StaticReadOnlyRoot::kTrueValue));
  __ j(kUnsignedLessThan, false_target, false_distance);
  __ j(kEqual, true_target, true_distance);
  // Fallthrough for more complex cases.
}
#endif

void BaselineAssembler::JumpIfByte(Condition cc, Register value, int32_t byte,
                                   Label* target, Label::Distance distance) {
  __ Cmpb(value, byte);
  __ j(cc, target, distance);
}

void BaselineAssembler::Move(Register output, Tagged<TaggedIndex> value) {
  __ Move(output, value);
}
void BaselineAssembler::Move(MemOperand output, Register source) {
  __ movq(output, source);
}
void BaselineAssembler::Move(Register output, ExternalReference reference) {
  __ Move(output, reference);
}
void BaselineAssembler::Move(Register output, Handle<HeapObject> value) {
  __ Move(output, value);
}
void BaselineAssembler::Move(Register output, int32_t value) {
  __ Move(output, value);
}
void BaselineAssembler::MoveMaybeSmi(Register output, Register source) {
  __ mov_tagged(output, source);
}
void BaselineAssembler::MoveSmi(Register output, Register source) {
  __ mov_tagged(output, source);
}

namespace detail {
inline void PushSingle(MacroAssembler* masm, RootIndex source) {
  masm->PushRoot(source);
}
inline void PushSingle(MacroAssembler* masm, Register reg) { masm->Push(reg); }
inline void PushSingle(MacroAssembler* masm, Tagged<TaggedIndex> value) {
  masm->Push(value);
}
inline void PushSingle(MacroAssembler* masm, Tagged<Smi> value) {
  masm->Push(value);
}
inline void PushSingle(MacroAssembler* masm, Handle<HeapObject> object) {
  masm->Push(object);
}
inline void PushSingle(MacroAssembler* masm, int32_t immediate) {
  masm->Push(Immediate(immediate));
}
inline void PushSingle(MacroAssembler* masm, MemOperand operand) {
  masm->Push(operand);
}
// Cache-aware, like Move(Register, interpreter::Register).
inline void PushSingle(BaselineAssembler* basm, interpreter::Register source) {
  Register cached = basm->RegCacheLookup(source);
  if (cached.is_valid()) return PushSingle(basm->masm(), cached);
  PushSingle(basm->masm(), BaselineAssembler::RegisterFrameOperand(source));
}

template <typename Arg>
struct PushHelper {
  static int Push(BaselineAssembler* basm, Arg arg) {
    PushSingle(basm->masm(), arg);
    return 1;
  }
  static int PushReverse(BaselineAssembler* basm, Arg arg) {
    return Push(basm, arg);
  }
};

template <>
struct PushHelper<interpreter::Register> {
  static int Push(BaselineAssembler* basm, interpreter::Register reg) {
    PushSingle(basm, reg);
    return 1;
  }
  static int PushReverse(BaselineAssembler* basm, interpreter::Register reg) {
    return Push(basm, reg);
  }
};

template <>
struct PushHelper<interpreter::RegisterList> {
  static int Push(BaselineAssembler* basm, interpreter::RegisterList list) {
    for (int reg_index = 0; reg_index < list.register_count(); ++reg_index) {
      PushSingle(basm, list[reg_index]);
    }
    return list.register_count();
  }
  static int PushReverse(BaselineAssembler* basm,
                         interpreter::RegisterList list) {
    for (int reg_index = list.register_count() - 1; reg_index >= 0;
         --reg_index) {
      PushSingle(basm, list[reg_index]);
    }
    return list.register_count();
  }
};

template <typename... Args>
struct PushAllHelper;
template <>
struct PushAllHelper<> {
  static int Push(BaselineAssembler* masm) { return 0; }
  static int PushReverse(BaselineAssembler* masm) { return 0; }
};
template <typename Arg, typename... Args>
struct PushAllHelper<Arg, Args...> {
  static int Push(BaselineAssembler* masm, Arg arg, Args... args) {
    int nargs = PushHelper<Arg>::Push(masm, arg);
    return nargs + PushAllHelper<Args...>::Push(masm, args...);
  }
  static int PushReverse(BaselineAssembler* masm, Arg arg, Args... args) {
    int nargs = PushAllHelper<Args...>::PushReverse(masm, args...);
    return nargs + PushHelper<Arg>::PushReverse(masm, arg);
  }
};

// Counts the number of stack slots that pushing {args...} will occupy. An
// interpreter::RegisterList contributes one slot per register; every other
// value contributes exactly one slot.
template <typename... Args>
struct CountPushHelper;
template <>
struct CountPushHelper<> {
  static int Count() { return 0; }
};
template <typename Arg, typename... Args>
struct CountPushHelper<Arg, Args...> {
  static int Count(Arg arg, Args... args) {
    return 1 + CountPushHelper<Args...>::Count(args...);
  }
};
template <typename... Args>
struct CountPushHelper<interpreter::RegisterList, Args...> {
  static int Count(interpreter::RegisterList list, Args... args) {
    return list.register_count() + CountPushHelper<Args...>::Count(args...);
  }
};

// With V8_X64_16BYTE_STACK_ALIGNMENT, every group of values pushed by
// BaselineAssembler::Push/PushReverse is rounded up to an even number of
// slots by pushing one padding slot BEFORE the first value, i.e. the padding
// ends up at the HIGHEST address of the group (same convention as arm64).
inline void MaybePushPadding(BaselineAssembler* basm, int push_count) {
  if (ShouldPadArguments(push_count)) {
    basm->masm()->PushTaggedStackPadding();
  }
}

}  // namespace detail

template <typename... T>
int BaselineAssembler::Push(T... vals) {
  // We have to count the pushes first, to decide whether to add padding before
  // the first push.
  int push_count = detail::CountPushHelper<T...>::Count(vals...);
  detail::MaybePushPadding(this, push_count);
  int pushed = detail::PushAllHelper<T...>::Push(this, vals...);
  DCHECK_EQ(push_count, pushed);
  return pushed;
}

template <typename... T>
void BaselineAssembler::PushReverse(T... vals) {
  // As in Push, the padding (if any) goes before the first pushed value, which
  // for PushReverse is the last element of {vals}. This keeps the padding at
  // the highest address, above the last JS argument.
  int push_count = detail::CountPushHelper<T...>::Count(vals...);
  detail::MaybePushPadding(this, push_count);
  detail::PushAllHelper<T...>::PushReverse(this, vals...);
}

template <typename... T>
void BaselineAssembler::Pop(T... registers) {
  (__ Pop(registers), ...);
  // Undo the padding that a matching Push(...) of the same number of values
  // inserted before its first value (see detail::MaybePushPadding). The
  // padding sits above the popped values, so it is dropped last.
  if (ShouldPadArguments(static_cast<int>(sizeof...(registers)))) {
    __ DropStackPadding();
  }
}

void BaselineAssembler::PushUnpadded(Register reg) { __ Push(reg); }

void BaselineAssembler::LoadTaggedField(Register output, Register source,
                                        int offset) {
  __ LoadTaggedField(output, FieldOperand(source, offset));
}
void BaselineAssembler::LoadTaggedSignedField(Register output, Register source,
                                              int offset) {
  __ LoadTaggedSignedField(output, FieldOperand(source, offset));
}
void BaselineAssembler::LoadTaggedSignedFieldAndUntag(Register output,
                                                      Register source,
                                                      int offset) {
  __ SmiUntagField(output, FieldOperand(source, offset));
}
void BaselineAssembler::LoadWord16FieldZeroExtend(Register output,
                                                  Register source, int offset) {
  __ movzxwq(output, FieldOperand(source, offset));
}
void BaselineAssembler::LoadWord8Field(Register output, Register source,
                                       int offset) {
  __ movb(output, FieldOperand(source, offset));
}
void BaselineAssembler::StoreTaggedSignedField(Register target, int offset,
                                               Tagged<Smi> value) {
  __ StoreTaggedSignedField(FieldOperand(target, offset), value);
}
void BaselineAssembler::StoreTaggedFieldWithWriteBarrier(Register target,
                                                         int offset,
                                                         Register value) {
  ASM_CODE_COMMENT(masm_);
  Register scratch = WriteBarrierDescriptor::SlotAddressRegister();
  DCHECK(!AreAliased(target, value, scratch));
  __ StoreTaggedField(FieldOperand(target, offset), value);
  __ RecordWriteField(target, offset, value, scratch, SaveFPRegsMode::kIgnore);
  // The RecordWrite slow path does not preserve the pool.
  InvalidateRegCache();
}
void BaselineAssembler::StoreTaggedFieldNoWriteBarrier(Register target,
                                                       int offset,
                                                       Register value) {
  __ StoreTaggedField(FieldOperand(target, offset), value);
}

void BaselineAssembler::LoadTaggedField(TaggedRegister output, Register source,
                                        int offset) {
  __ LoadTaggedField(output, FieldOperand(source, offset));
}

void BaselineAssembler::LoadTaggedField(TaggedRegister output,
                                        TaggedRegister source, int offset) {
  __ LoadTaggedField(output, FieldOperand(source, offset));
}

void BaselineAssembler::LoadTaggedField(Register output, TaggedRegister source,
                                        int offset) {
  __ LoadTaggedField(output, FieldOperand(source, offset));
}

void BaselineAssembler::LoadFixedArrayElement(Register output,
                                              TaggedRegister array,
                                              int32_t index) {
  LoadTaggedField(output, array,
                  OFFSET_OF_DATA_START(FixedArray) + index * kTaggedSize);
}

void BaselineAssembler::LoadFixedArrayElement(TaggedRegister output,
                                              TaggedRegister array,
                                              int32_t index) {
  LoadTaggedField(output, array,
                  OFFSET_OF_DATA_START(FixedArray) + index * kTaggedSize);
}

void BaselineAssembler::TryLoadOptimizedOsrCode(Register scratch_and_result,
                                                Register feedback_vector,
                                                FeedbackSlot slot,
                                                Label* on_result,
                                                Label::Distance distance) {
  __ MacroAssembler::TryLoadOptimizedOsrCode(scratch_and_result,
                                             CodeKind::MAGLEV, feedback_vector,
                                             slot, on_result, distance);
}

void BaselineAssembler::AddToInterruptBudgetAndJumpIfNotExceeded(
    int32_t weight, Label* skip_interrupt_label) {
  ASM_CODE_COMMENT(masm_);
  ScratchRegisterScope scratch_scope(this);
  Register feedback_cell = scratch_scope.AcquireScratch();
  LoadFeedbackCell(feedback_cell);
  __ addl(
      FieldOperand(feedback_cell, offsetof(FeedbackCell, interrupt_budget_)),
      Immediate(weight));
  if (skip_interrupt_label) {
    DCHECK_LT(weight, 0);
    __ j(greater_equal, skip_interrupt_label);
  }
}

void BaselineAssembler::LdaContextSlotNoCell(Register context, uint32_t index,
                                             uint32_t depth,
                                             CompressionMode compression_mode,
                                             Register output) {
  // [context] is coming from interpreter frame so it is already decompressed
  // when pointer compression is enabled. In order to make use of complex
  // addressing mode, any intermediate context pointer is loaded in compressed
  // form.
  if (depth == 0) {
    LoadTaggedField(output, context, Context::OffsetOfElementAt(index));
  } else {
    TaggedRegister tagged(context);
    LoadTaggedField(tagged, context, Context::kPreviousOffset);
    --depth;
    for (; depth > 0; --depth) {
      LoadTaggedField(tagged, tagged, Context::kPreviousOffset);
    }
    LoadTaggedField(output, tagged, Context::OffsetOfElementAt(index));

    if (COMPRESS_POINTERS_BOOL &&
        compression_mode == CompressionMode::kForceDecompression) {
      __ orq(tagged.reg(), kPtrComprCageBaseRegister);
    }
  }
}

void BaselineAssembler::StaContextSlotNoCell(Register context, Register value,
                                             uint32_t index, uint32_t depth) {
  // [context] is coming from interpreter frame so it is already decompressed
  // when pointer compression is enabled. In order to make use of complex
  // addressing mode, any intermediate context pointer is loaded in compressed
  // form.
  if (depth > 0) {
    TaggedRegister tagged(context);
    LoadTaggedField(tagged, context, Context::kPreviousOffset);
    --depth;
    for (; depth > 0; --depth) {
      LoadTaggedField(tagged, tagged, Context::kPreviousOffset);
    }
    if (COMPRESS_POINTERS_BOOL) {
      // Decompress tagged pointer.
      __ orq(tagged.reg(), kPtrComprCageBaseRegister);
    }
  }
  StoreTaggedFieldWithWriteBarrier(context, Context::OffsetOfElementAt(index),
                                   value);
}

void BaselineAssembler::LdaModuleVariable(Register context, int cell_index,
                                          uint32_t depth) {
  // [context] is coming from interpreter frame so it is already decompressed.
  // In order to make use of complex addressing mode when pointer compression is
  // enabled, any intermediate context pointer is loaded in compressed form.
  TaggedRegister tagged(context);
  if (depth == 0) {
    LoadTaggedField(tagged, context, Context::kExtensionOffset);
  } else {
    LoadTaggedField(tagged, context, Context::kPreviousOffset);
    --depth;
    for (; depth > 0; --depth) {
      LoadTaggedField(tagged, tagged, Context::kPreviousOffset);
    }
    LoadTaggedField(tagged, tagged, Context::kExtensionOffset);
  }
  if (cell_index > 0) {
    LoadTaggedField(tagged, tagged,
                    offsetof(SourceTextModule, regular_exports_));
    // The actual array index is (cell_index - 1).
    cell_index -= 1;
  } else {
    LoadTaggedField(tagged, tagged,
                    offsetof(SourceTextModule, regular_imports_));
    // The actual array index is (-cell_index - 1).
    cell_index = -cell_index - 1;
  }
  LoadFixedArrayElement(tagged, tagged, cell_index);
  LoadTaggedField(kInterpreterAccumulatorRegister, tagged,
                  offsetof(Cell, maybe_value_));
}

void BaselineAssembler::StaModuleVariable(Register context, Register value,
                                          int cell_index, uint32_t depth) {
  // [context] is coming from interpreter frame so it is already decompressed.
  // In order to make use of complex addressing mode when pointer compression is
  // enabled, any intermediate context pointer is loaded in compressed form.
  TaggedRegister tagged(context);
  if (depth == 0) {
    LoadTaggedField(tagged, context, Context::kExtensionOffset);
  } else {
    LoadTaggedField(tagged, context, Context::kPreviousOffset);
    --depth;
    for (; depth > 0; --depth) {
      LoadTaggedField(tagged, tagged, Context::kPreviousOffset);
    }
    LoadTaggedField(tagged, tagged, Context::kExtensionOffset);
  }
  LoadTaggedField(tagged, tagged, offsetof(SourceTextModule, regular_exports_));

  // The actual array index is (cell_index - 1).
  cell_index -= 1;
  LoadFixedArrayElement(context, tagged, cell_index);
  StoreTaggedFieldWithWriteBarrier(context, offsetof(Cell, maybe_value_),
                                   value);
}

void BaselineAssembler::IncrementSmi(MemOperand lhs) {
  __ SmiAddConstant(lhs, Smi::FromInt(1));
}

void BaselineAssembler::Word32And(Register output, Register lhs, int rhs) {
  Move(output, lhs);
  __ andq(output, Immediate(rhs));
}

void BaselineAssembler::Switch(Register reg, int case_value_base,
                               Label** labels, int num_labels) {
  ASM_CODE_COMMENT(masm_);
  ScratchRegisterScope scope(this);
  __ Switch(scope.AcquireScratch(), reg, case_value_base, labels, num_labels);
}

#ifdef V8_ENABLE_CET_SHADOW_STACK
void BaselineAssembler::MaybeEmitPlaceHolderForDeopt() {
  if (v8_flags.cet_compatible) {
    __ Nop(Assembler::kIntraSegmentJmpInstrSize);
  }
}
#endif  // V8_ENABLE_CET_SHADOW_STACK

#undef __
#define __ basm.

void BaselineAssembler::EmitReturn(MacroAssembler* masm) {
  ASM_CODE_COMMENT(masm);
  BaselineAssembler basm(masm);

  Register params_size = BaselineLeaveFrameDescriptor::ParamsSizeRegister();

  BaselineAssembler::ScratchRegisterScope scope(&basm);
  Register scratch = scope.AcquireScratch();

  Register actual_params_size = scratch;
  // Compute the size of the actual parameters + receiver.
  __ masm()->movq(actual_params_size,
                  MemOperand(rbp, StandardFrameConstants::kArgCOffset));

  // If actual is bigger than formal, then we should use it to free up the stack
  // arguments.
  __ masm()->cmpq(params_size, actual_params_size);
  __ masm()->cmovq(kLessThan, params_size, actual_params_size);

  // Leave the frame (also dropping the register file).
  __ masm()->LeaveFrame(StackFrame::BASELINE);

  // Drop receiver + arguments.
  __ masm()->DropArguments(params_size, scratch);
  __ masm()->Ret();
}

#undef __

inline void EnsureAccumulatorPreservedScope::AssertEqualToAccumulator(
    Register reg) {
  assembler_->masm()->cmp_tagged(reg, kInterpreterAccumulatorRegister);
  assembler_->masm()->Assert(equal, AbortReason::kAccumulatorClobbered);
}

}  // namespace baseline
}  // namespace internal
}  // namespace v8

#endif  // V8_BASELINE_X64_BASELINE_ASSEMBLER_X64_INL_H_
