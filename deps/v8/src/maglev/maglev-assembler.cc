// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-assembler.h"

#include "src/builtins/builtins-inl.h"
#include "src/codegen/external-reference.h"
#include "src/codegen/register.h"
#include "src/codegen/reglist.h"
#include "src/maglev/maglev-assembler-inl.h"
#include "src/maglev/maglev-code-generator.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/numbers/conversions.h"
#include "src/objects/fixed-array.h"
#include "src/objects/instance-type.h"
#include "src/objects/tagged-field.h"

namespace v8 {
namespace internal {
namespace maglev {

#define __ masm->

void MaglevAssembler::AllocateHeapNumber(RegisterSnapshot register_snapshot,
                                         Register result,
                                         DoubleRegister value) {
  // In the case we need to call the runtime, we should spill the value
  // register. Even if it is not live in the next node, otherwise the
  // allocation call might trash it.
  register_snapshot.live_double_registers.set(value);
  Allocate(register_snapshot, result, sizeof(HeapNumber));
  SetMapAsRoot(result, RootIndex::kHeapNumberMap);
  StoreFloat64(FieldMemOperand(result, offsetof(HeapNumber, value_)), value);
}

void MaglevAssembler::AllocateTwoByteString(RegisterSnapshot register_snapshot,
                                            Register result, int length) {
  int size = SeqTwoByteString::SizeFor(length);
  Allocate(register_snapshot, result, size);
  StoreTaggedSignedField(result, size - kObjectAlignment, Smi::zero());
  SetMapAsRoot(result, RootIndex::kSeqTwoByteStringMap);
  StoreInt32Field(result, offsetof(Name, raw_hash_field_),
                  Name::kEmptyHashField);
  StoreInt32Field(result, offsetof(String, length_), length);
}

Register MaglevAssembler::FromAnyToRegister(ConstInput input,
                                            Register scratch) {
  if (input.operand().IsConstant()) {
    input.node()->LoadToRegister(this, scratch);
    return scratch;
  }
  const compiler::AllocatedOperand& operand =
      compiler::AllocatedOperand::cast(input.operand());
  if (operand.IsRegister()) {
    return ToRegister(input.operand());
  } else {
    DCHECK(operand.IsStackSlot());
    Move(scratch, ToMemOperand(input.operand()));
    return scratch;
  }
}

void MaglevAssembler::LoadSingleCharacterString(Register result,
                                                int char_code) {
  DCHECK_GE(char_code, 0);
  DCHECK_LE(char_code, String::kMaxOneByteCharCode);
  LoadRoot(result, RootsTable::SingleCharacterStringIndex(char_code));
}

void MaglevAssembler::LoadDataField(const PolymorphicAccessInfo& access_info,
                                    Register result, Register object,
                                    Register scratch) {
  Register load_source = object;
  // Resolve property holder.
  if (access_info.holder().has_value()) {
    load_source = scratch;
    Move(load_source, access_info.holder().value().object());
  }
  FieldIndex field_index = access_info.field_index();
  if (!field_index.is_inobject()) {
    Register load_source_object = load_source;
    if (load_source == object) {
      load_source = scratch;
    }
    // The field is in the property array, first load it from there.
    AssertNotSmi(load_source_object);
    LoadTaggedField(load_source, load_source_object,
                    offsetof(JSReceiver, properties_or_hash_));
  }
  AssertNotSmi(load_source);
  LoadTaggedField(result, load_source, field_index.offset());
}

void MaglevAssembler::JumpIfNotUndetectable(Register object, Register scratch,
                                            CheckType check_type, Label* target,
                                            Label::Distance distance) {
  if (check_type == CheckType::kCheckHeapObject) {
    JumpIfSmi(object, target, distance);
  } else if (v8_flags.debug_code) {
    AssertNotSmi(object);
  }
  // For heap objects, check the map's undetectable bit.
  LoadMap(scratch, object);
  TestUint8AndJumpIfAllClear(
      FieldMemOperand(scratch, offsetof(Map, bit_field_)),
      Map::Bits1::IsUndetectableBit::kMask, target, distance);
}

void MaglevAssembler::JumpIfUndetectable(Register object, Register scratch,
                                         CheckType check_type, Label* target,
                                         Label::Distance distance) {
  Label detectable;
  if (check_type == CheckType::kCheckHeapObject) {
    JumpIfSmi(object, &detectable, Label::kNear);
  } else if (v8_flags.debug_code) {
    AssertNotSmi(object);
  }
  // For heap objects, check the map's undetectable bit.
  LoadMap(scratch, object);
  TestUint8AndJumpIfAnySet(FieldMemOperand(scratch, offsetof(Map, bit_field_)),
                           Map::Bits1::IsUndetectableBit::kMask, target,
                           distance);
  bind(&detectable);
}

void MaglevAssembler::JumpIfNotCallable(Register object, Register scratch,
                                        CheckType check_type, Label* target,
                                        Label::Distance distance) {
  if (check_type == CheckType::kCheckHeapObject) {
    JumpIfSmi(object, target, distance);
  } else if (v8_flags.debug_code) {
    AssertNotSmi(object);
  }
  LoadMap(scratch, object);
  static_assert(Map::kBitFieldOffsetEnd + 1 - offsetof(Map, bit_field_) == 1);
  TestUint8AndJumpIfAllClear(
      FieldMemOperand(scratch, offsetof(Map, bit_field_)),
      Map::Bits1::IsCallableBit::kMask, target, distance);
}

void MaglevAssembler::EnsureWritableFastElements(
    RegisterSnapshot register_snapshot, Register elements, Register object,
    Register scratch) {
  ZoneLabelRef done(this);
  CompareMapWithRoot(elements, RootIndex::kFixedArrayMap, scratch);
  JumpToDeferredIf(
      kNotEqual,
      [](MaglevAssembler* masm, ZoneLabelRef done, Register object,
         Register result_reg, RegisterSnapshot snapshot) {
        {
          snapshot.live_registers.clear(result_reg);
          snapshot.live_tagged_registers.clear(result_reg);
          SaveRegisterStateForCall save_register_state(masm, snapshot);
          __ CallBuiltin<Builtin::kCopyFastSmiOrObjectElements>(object);
          save_register_state.DefineSafepoint();
          __ Move(result_reg, kReturnRegister0);
        }
        __ Jump(*done);
      },
      done, object, elements, register_snapshot);
  bind(*done);
}

void MaglevAssembler::ToBoolean(Register value, CheckType check_type,
                                ZoneLabelRef is_true, ZoneLabelRef is_false,
                                bool fallthrough_when_true) {
  TemporaryRegisterScope temps(this);

  if (check_type == CheckType::kCheckHeapObject) {
    // Check if {{value}} is Smi. Going through JumpIfSmi rather than a
    // CheckSmi condition lets arm64 use tbz instead of tst+b.eq.
    if (v8_flags.code_comments) {
      RecordComment("-- Jump to deferred code");
    }
    JumpIfSmi(value, MakeDeferredCode(
                         [](MaglevAssembler* masm, Register value,
                            ZoneLabelRef is_true, ZoneLabelRef is_false) {
                           // Check if {value} is not zero.
                           __ CompareSmiAndJumpIf(value, Smi::FromInt(0),
                                                  kEqual, *is_false);
                           __ Jump(*is_true);
                         },
                         value, is_true, is_false));
  } else if (v8_flags.debug_code) {
    AssertNotSmi(value);
  }

#if V8_STATIC_ROOTS_BOOL
  // Check if {{value}} is a falsey root or the true value.
  // Undefined is the first root, so it's the smallest possible pointer
  // value, which means we don't have to subtract it for the range check.
  ReadOnlyRoots roots(isolate_);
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
  CompareInt32AndJumpIf(value, StaticReadOnlyRoot::kTrueValue,
                        kUnsignedLessThan, *is_false);
#if defined(V8_TARGET_ARCH_LOONG64) || defined(V8_TARGET_ARCH_RISCV64)
  // LOONG64 and RISCV64 do not support condition flags, and
  // kMaglevFlagsRegister is not set in CompareInt32AndJumpIf.
  CompareInt32AndJumpIf(value, StaticReadOnlyRoot::kTrueValue, kEqual,
                        *is_true);
#else
  // Reuse the condition flags from the above int32 compare to also check for
  // the true value itself.
  JumpIf(kEqual, *is_true);
#endif
#else
  // Check if {{value}} is false.
  JumpIfRoot(value, RootIndex::kFalseValue, *is_false);

  // Check if {{value}} is true.
  JumpIfRoot(value, RootIndex::kTrueValue, *is_true);

  // Check if {{value}} is empty string.
  JumpIfRoot(value, RootIndex::kempty_string, *is_false);

  // Only check null and undefined if we're not going to check the
  // undetectable bit.
  if (compilation_info()
          ->broker()
          ->dependencies()
          ->DependOnNoUndetectableObjectsProtector()) {
    // Check if {{value}} is undefined.
    JumpIfRoot(value, RootIndex::kUndefinedValue, *is_false);

    // Check if {{value}} is null.
    JumpIfRoot(value, RootIndex::kNullValue, *is_false);
  }
#endif
  Register map = temps.AcquireScratch();
  LoadMap(map, value);

  if (!compilation_info()
           ->broker()
           ->dependencies()
           ->DependOnNoUndetectableObjectsProtector()) {
    // Check if {{value}} is undetectable.
    TestUint8AndJumpIfAnySet(FieldMemOperand(map, offsetof(Map, bit_field_)),
                             Map::Bits1::IsUndetectableBit::kMask, *is_false);
  }

  // Check if {{value}} is a HeapNumber.
  JumpIfRoot(map, RootIndex::kHeapNumberMap,
             MakeDeferredCode(
                 [](MaglevAssembler* masm, Register value, ZoneLabelRef is_true,
                    ZoneLabelRef is_false) {
                   __ CompareDoubleAndJumpIfZeroOrNaN(
                       FieldMemOperand(value, offsetof(HeapNumber, value_)),
                       *is_false);
                   __ Jump(*is_true);
                 },
                 value, is_true, is_false));

  // Check if {{value}} is a BigInt.
  // {{map}} is not needed after this check, we pass to the deferred code, so it
  // can be added to the temporary registers.
  JumpIfRoot(map, RootIndex::kBigIntMap,
             MakeDeferredCode(
                 [](MaglevAssembler* masm, Register value, Register map,
                    ZoneLabelRef is_true, ZoneLabelRef is_false) {
                   TemporaryRegisterScope temps(masm);
                   temps.IncludeScratch(map);
                   __ TestInt32AndJumpIfAllClear(
                       FieldMemOperand(value, offsetof(BigInt, bitfield_)),
                       BigInt::LengthBits::kMask, *is_false);
                   __ Jump(*is_true);
                 },
                 value, map, is_true, is_false));
  // Otherwise true.
  if (!fallthrough_when_true) {
    Jump(*is_true);
  }
}

bool MaglevAssembler::TryLoadRoot(Register dst, Handle<HeapObject> obj) {
  RootIndex root_index;
  if (!isolate()->roots_table().IsRootHandle(obj, &root_index) ||
      !RootsTable::IsImmortalImmovable(root_index)) {
    return false;
  }
  LoadRoot(dst, root_index);
  return true;
}

void MaglevAssembler::MaterialiseValueNode(Register dst, ValueNode* value) {
  switch (value->opcode()) {
    case Opcode::kInt32Constant: {
      int32_t int_value = value->Cast<Int32Constant>()->value();
      if (Smi::IsValid(int_value)) {
        Move(dst, Smi::FromInt(int_value));
      } else {
        MoveHeapNumber(dst, int_value);
      }
      return;
    }
    case Opcode::kIntPtrConstant: {
      intptr_t intptr_value = value->Cast<IntPtrConstant>()->value();
      if (intptr_value <= std::numeric_limits<int>::max() &&
          Smi::IsValid(static_cast<int>(intptr_value))) {
        Move(dst, Smi::FromInt(static_cast<int>(intptr_value)));
      } else {
        MoveHeapNumber(dst, intptr_value);
      }
      return;
    }
    case Opcode::kUint32Constant: {
      uint32_t uint_value = value->Cast<Uint32Constant>()->value();
      if (Smi::IsValid(uint_value)) {
        Move(dst, Smi::FromInt(uint_value));
      } else {
        MoveHeapNumber(dst, uint_value);
      }
      return;
    }
    case Opcode::kFloat64Constant: {
      double double_value =
          value->Cast<Float64Constant>()->value().get_scalar();
      int smi_value;
      if (DoubleToSmiInteger(double_value, &smi_value)) {
        Move(dst, Smi::FromInt(smi_value));
      } else {
        MoveHeapNumber(dst, double_value);
      }
      return;
    }
    case Opcode::kHoleyFloat64Constant: {
      Float64 float64_value = value->Cast<HoleyFloat64Constant>()->value();
      if (float64_value.is_undefined_or_hole_nan()) {
        LoadRoot(dst, RootIndex::kUndefinedValue);
        return;
      }
      double double_value = float64_value.get_scalar();
      int smi_value;
      if (DoubleToSmiInteger(double_value, &smi_value)) {
        Move(dst, Smi::FromInt(smi_value));
      } else {
        MoveHeapNumber(dst, double_value);
      }
      return;
    }
    default:
      break;
    }
    DCHECK(!value->regalloc_info()->allocation().IsConstant());
    DCHECK(value->regalloc_info()->allocation().IsAnyStackSlot());
    using D = NewHeapNumberDescriptor;
    DoubleRegister builtin_input_value =
        D::GetDoubleRegisterParameter(D::kValue);
    MemOperand src = ToMemOperand(value->regalloc_info()->allocation());
    switch (value->properties().value_representation()) {
      case ValueRepresentation::kInt32: {
        Label done;
        TemporaryRegisterScope temps(this);
        Register scratch = temps.AcquireScratch();
        Move(scratch, src);
        SmiTagInt32AndJumpIfSuccess(dst, scratch, &done, Label::kNear);
        // If smi tagging fails, instead of bailing out (deopting), we change
        // representation to a HeapNumber.
        Int32ToDouble(builtin_input_value, scratch);
        CallBuiltin<Builtin::kNewHeapNumber>(builtin_input_value);
        Move(dst, kReturnRegister0);
        bind(&done);
        break;
      }
      case ValueRepresentation::kUint32: {
        Label done;
        TemporaryRegisterScope temps(this);
        Register scratch = temps.AcquireScratch();
        Move(scratch, src);
        SmiTagUint32AndJumpIfSuccess(dst, scratch, &done, Label::kNear);
        // If smi tagging fails, instead of bailing out (deopting), we change
        // representation to a HeapNumber.
        Uint32ToDouble(builtin_input_value, scratch);
        CallBuiltin<Builtin::kNewHeapNumber>(builtin_input_value);
        Move(dst, kReturnRegister0);
        bind(&done);
        break;
      }
      case ValueRepresentation::kFloat64:
        LoadFloat64(builtin_input_value, src);
        CallBuiltin<Builtin::kNewHeapNumber>(builtin_input_value);
        Move(dst, kReturnRegister0);
        break;
      case ValueRepresentation::kHoleyFloat64: {
        Label load_undefined, done;
        JumpIfHoleNan(src, &load_undefined, Label::kNear);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
        JumpIfUndefinedNan(src, &load_undefined, Label::kNear);
#endif
        LoadFloat64(builtin_input_value, src);
        CallBuiltin<Builtin::kNewHeapNumber>(builtin_input_value);
        Move(dst, kReturnRegister0);
        Jump(&done);
        bind(&load_undefined);
        LoadRoot(dst, RootIndex::kUndefinedValue);
        bind(&done);
        break;
      }
      case ValueRepresentation::kIntPtr: {
        Label done;
        TemporaryRegisterScope temps(this);
        Register scratch = temps.AcquireScratch();
        Move(scratch, src);
        SmiTagIntPtrAndJumpIfSuccess(dst, scratch, &done, Label::kNear);
        // If smi tagging fails, instead of bailing out (deopting), we change
        // representation to a HeapNumber.
        IntPtrToDouble(builtin_input_value, scratch);
        CallBuiltin<Builtin::kNewHeapNumber>(builtin_input_value);
        Move(dst, kReturnRegister0);
        bind(&done);
        break;
      }
      case ValueRepresentation::kAnyTagged:
      case ValueRepresentation::kTaggedSigned:
      case ValueRepresentation::kTaggedPointer:
      case ValueRepresentation::kRawPtr:
      case ValueRepresentation::kNone:
        UNREACHABLE();
    }
}

void MaglevAssembler::TestTypeOf(
    Register object, interpreter::TestTypeOfFlags::LiteralFlag literal,
    Label* is_true, Label::Distance true_distance, bool fallthrough_when_true,
    Label* is_false, Label::Distance false_distance,
    bool fallthrough_when_false) {
  // If both true and false are fallthroughs, we don't have to do anything.
  if (fallthrough_when_true && fallthrough_when_false) return;

  // IMPORTANT: Note that `object` could be a register that aliases registers in
  // the TemporaryRegisterScope. Make sure that all reads of `object` are before
  // any writes to scratch registers
  using LiteralFlag = interpreter::TestTypeOfFlags::LiteralFlag;
  switch (literal) {
    case LiteralFlag::kNumber: {
      MaglevAssembler::TemporaryRegisterScope temps(this);
      Register scratch = temps.AcquireScratch();
      JumpIfSmi(object, is_true, true_distance);
      CompareMapWithRoot(object, RootIndex::kHeapNumberMap, scratch);
      Branch(kEqual, is_true, true_distance, fallthrough_when_true, is_false,
             false_distance, fallthrough_when_false);
      return;
    }
    case LiteralFlag::kString: {
      JumpIfSmi(object, is_false, false_distance);
      CheckJSAnyIsStringAndBranch(object, is_true, true_distance,
                                  fallthrough_when_true, is_false,
                                  false_distance, fallthrough_when_false);
      return;
    }
    case LiteralFlag::kSymbol: {
      JumpIfSmi(object, is_false, false_distance);
      BranchOnObjectType(object, SYMBOL_TYPE, is_true, true_distance,
                         fallthrough_when_true, is_false, false_distance,
                         fallthrough_when_false);
      return;
    }
    case LiteralFlag::kBoolean:
      JumpIfRoot(object, RootIndex::kTrueValue, is_true, true_distance);
      CompareRoot(object, RootIndex::kFalseValue);
      Branch(kEqual, is_true, true_distance, fallthrough_when_true, is_false,
             false_distance, fallthrough_when_false);
      return;
    case LiteralFlag::kBigInt: {
      JumpIfSmi(object, is_false, false_distance);
      BranchOnObjectType(object, BIGINT_TYPE, is_true, true_distance,
                         fallthrough_when_true, is_false, false_distance,
                         fallthrough_when_false);
      return;
    }
    case LiteralFlag::kUndefined: {
      MaglevAssembler::TemporaryRegisterScope temps(this);
      Register map = temps.AcquireScratch();
      // Make sure `object` isn't a valid temp here, since we reuse it.
      DCHECK(!temps.Available().has(object));
      JumpIfSmi(object, is_false, false_distance);
      // Check it has the undetectable bit set and it is not null.
      LoadMap(map, object);
      TestUint8AndJumpIfAllClear(
          FieldMemOperand(map, offsetof(Map, bit_field_)),
          Map::Bits1::IsUndetectableBit::kMask, is_false, false_distance);
      CompareRoot(object, RootIndex::kNullValue);
      Branch(kNotEqual, is_true, true_distance, fallthrough_when_true, is_false,
             false_distance, fallthrough_when_false);
      return;
    }
    case LiteralFlag::kFunction: {
      MaglevAssembler::TemporaryRegisterScope temps(this);
      Register scratch = temps.AcquireScratch();
      JumpIfSmi(object, is_false, false_distance);
      // Check if callable bit is set and not undetectable.
      LoadMap(scratch, object);
      Branch(IsCallableAndNotUndetectable(scratch, scratch), is_true,
             true_distance, fallthrough_when_true, is_false, false_distance,
             fallthrough_when_false);
      return;
    }
    case LiteralFlag::kObject: {
      MaglevAssembler::TemporaryRegisterScope temps(this);
      Register scratch = temps.AcquireScratch();
      JumpIfSmi(object, is_false, false_distance);
      // If the object is null then return true.
      JumpIfRoot(object, RootIndex::kNullValue, is_true, true_distance);
      // Check if the object is a receiver type,
      LoadMap(scratch, object);
      CompareInstanceTypeAndJumpIf(scratch, FIRST_JS_RECEIVER_TYPE, kLessThan,
                                   is_false, false_distance);
      // ... and is not undefined (undetectable) nor callable.
      Branch(IsNotCallableNorUndetactable(scratch, scratch), is_true,
             true_distance, fallthrough_when_true, is_false, false_distance,
             fallthrough_when_false);
      return;
    }
    case LiteralFlag::kOther:
      if (!fallthrough_when_false) {
        Jump(is_false, false_distance);
      }
      return;
  }
  UNREACHABLE();
}

template <MaglevAssembler::StoreMode store_mode>
void MaglevAssembler::CheckAndEmitDeferredWriteBarrier(
    Register object, OffsetTypeFor<store_mode> offset, Register value,
    RegisterSnapshot register_snapshot, ValueIsCompressed value_is_compressed,
    ValueCanBeSmi value_can_be_smi) {
  ZoneLabelRef done(this);
  Label* deferred_write_barrier = MakeDeferredCode(
      [](MaglevAssembler* masm, ZoneLabelRef done, Register object,
         OffsetTypeFor<store_mode> offset, Register value,
         RegisterSnapshot register_snapshot, ValueIsCompressed value_type) {
        ASM_CODE_COMMENT_STRING(masm, "Write barrier slow path");
        if (PointerCompressionIsEnabled() && value_type == kValueIsCompressed) {
          __ DecompressTagged(value, value);
        }

        {
          // Use the value as the scratch register if possible, since
          // CheckPageFlag emits slightly better code when value == scratch.
          MaglevAssembler::TemporaryRegisterScope temp(masm);
          Register scratch = temp.AcquireScratch();
          if (value != object && !register_snapshot.live_registers.has(value)) {
            scratch = value;
          }
          __ CheckPageFlag(value, scratch,
                           MemoryChunk::kPointersToHereAreInterestingMask,
                           kEqual, *done);
        }

        Register stub_object_reg = WriteBarrierDescriptor::ObjectRegister();
        Register slot_reg = WriteBarrierDescriptor::SlotAddressRegister();

        RegList saved;
        // The RecordWrite stub promises to restore all allocatable registers,
        // but not necessarily non-allocatable registers like temporaries. Make
        // sure we're not trying to keep any non-allocatable registers alive.
        CHECK((register_snapshot.live_registers - kAllocatableGeneralRegisters)
                  .is_empty());
        if (object != stub_object_reg &&
            register_snapshot.live_registers.has(stub_object_reg)) {
          saved.set(stub_object_reg);
        }
        if (register_snapshot.live_registers.has(slot_reg)) {
          saved.set(slot_reg);
        }

        __ PushAll(saved);
        {
          MaglevAssembler::TemporaryRegisterScope temp(masm);

          if constexpr (store_mode == kFixedArrayElement) {
            if (offset == stub_object_reg || offset == slot_reg) {
              // Move the offset into a scratch register before setting up
              // stub_object_reg or slot_reg, in case it aliases one of them and
              // is clobbered by the write to them.
              // TODO(leszeks): We could instead be smarter in
              // SetSlotAddressForFixedArrayElement and allow the slot_reg to
              // alias either object or offset.
              Register scratch = temp.AcquireScratch();
              __ Move(scratch, offset);
              offset = scratch;
            }
          }

          if (object != stub_object_reg) {
            // Move the object into the right register before setting the slot
            // address, in case object == slot_reg and overridden by
            // SetSlotAddress.
            __ Move(stub_object_reg, object);
            object = stub_object_reg;
          }

          if constexpr (store_mode == kFixedArrayElement) {
            CHECK(!AreAliased(slot_reg, object, offset));
            __ SetSlotAddressForFixedArrayElement(slot_reg, object, offset);
          } else {
            static_assert(store_mode == kField);
            __ SetSlotAddressForTaggedField(slot_reg, object, offset);
          }
        }

        SaveFPRegsMode const save_fp_mode =
            !register_snapshot.live_double_registers.is_empty()
                ? SaveFPRegsMode::kSave
                : SaveFPRegsMode::kIgnore;

        __ CallRecordWriteStub(object, slot_reg, save_fp_mode);

        __ PopAll(saved);
        __ Jump(*done);
      },
      done, object, offset, value, register_snapshot, value_is_compressed);

  if (!value_can_be_smi) {
    AssertNotSmi(value);
  }

  MaybeJumpIfReadOnlyOrSmallSmi(value, *done);

  if (value_can_be_smi) {
    JumpIfSmi(value, *done);
  }

  static_assert(WriteBarrier::kUninterestingPagesCanBeSkipped);
  MaglevAssembler::TemporaryRegisterScope temp(this);
  Register scratch = temp.AcquireScratch();
  CheckPageFlag(object, scratch,
                MemoryChunk::kPointersFromHereAreInterestingMask, kNotEqual,
                deferred_write_barrier);
  bind(*done);
}

#ifdef V8_ENABLE_SANDBOX

void MaglevAssembler::CheckAndEmitDeferredTrustedPointerWriteBarrier(
    Register object, int offset, Register value,
    RegisterSnapshot register_snapshot, TrustedPointerTag tag) {
  ZoneLabelRef done(this);
  Label* deferred_write_barrier = MakeDeferredCode(
      [](MaglevAssembler* masm, ZoneLabelRef done, Register object, int offset,
         Register value, RegisterSnapshot register_snapshot,
         TrustedPointerTag tag) {
        ASM_CODE_COMMENT_STRING(masm, "Write barrier slow path");

        Register stub_object_reg =
            TrustedPointerWriteBarrierDescriptor::ObjectRegister();
        Register slot_reg =
            TrustedPointerWriteBarrierDescriptor::SlotAddressRegister();
        Register tag_reg =
            TrustedPointerWriteBarrierDescriptor::TrustedPointerTagRegister();

        RegList saved;
        if (object != stub_object_reg &&
            register_snapshot.live_registers.has(stub_object_reg)) {
          saved.set(stub_object_reg);
        }
        if (register_snapshot.live_registers.has(slot_reg)) {
          saved.set(slot_reg);
        }
        if (register_snapshot.live_registers.has(tag_reg)) {
          saved.set(tag_reg);
        }

        __ PushAll(saved);

        if (object != stub_object_reg) {
          __ Move(stub_object_reg, object);
          object = stub_object_reg;
        }
        __ SetSlotAddressForTaggedField(slot_reg, object, offset);
        __ Move(tag_reg, tag);

        SaveFPRegsMode const save_fp_mode =
            !register_snapshot.live_double_registers.is_empty()
                ? SaveFPRegsMode::kSave
                : SaveFPRegsMode::kIgnore;

        __ CallBuiltin(Builtins::TrustedPointerBarrier(save_fp_mode));

        __ PopAll(saved);
        __ Jump(*done);
      },
      done, object, offset, value, register_snapshot, tag);

  AssertNotSmi(value);

  JumpIfMarking(deferred_write_barrier);
  bind(*done);
}

#endif  // V8_ENABLE_SANDBOX

void MaglevAssembler::StoreTaggedFieldWithWriteBarrier(
    Register object, int offset, Register value,
    RegisterSnapshot register_snapshot, ValueIsCompressed value_is_compressed,
    ValueCanBeSmi value_can_be_smi) {
  AssertNotSmi(object);
  StoreTaggedFieldNoWriteBarrier(object, offset, value);
  CheckAndEmitDeferredWriteBarrier<kField>(
      object, offset, value, register_snapshot, value_is_compressed,
      value_can_be_smi);
}

#ifdef V8_ENABLE_SANDBOX

void MaglevAssembler::StoreTrustedPointerFieldWithWriteBarrier(
    Register object, int offset, Register value,
    RegisterSnapshot register_snapshot, TrustedPointerTag tag) {
  AssertNotSmi(object);
  StoreTrustedPointerFieldNoWriteBarrier(object, offset, value);
  CheckAndEmitDeferredTrustedPointerWriteBarrier(object, offset, value,
                                                 register_snapshot, tag);
}

#endif  // V8_ENABLE_SANDBOX

void MaglevAssembler::StoreFixedArrayElementWithWriteBarrier(
    Register array, Register index, Register value,
    RegisterSnapshot register_snapshot) {
  if (v8_flags.debug_code) {
    Label ok;
    // Allow WeakHomomorphicFixedArray down this FixedArray path since it has
    // the same data start offset.
    static_assert(OFFSET_OF_DATA_START(FixedArray) ==
                  OFFSET_OF_DATA_START(WeakHomomorphicFixedArray));
    JumpIfObjectType(array, WEAK_HOMOMORPHIC_FIXED_ARRAY_TYPE, &ok,
                     Label::kNear);
    AssertObjectType(array, FIXED_ARRAY_TYPE,
                     AbortReason::kUnexpectedInstanceType);
    bind(&ok);
    CompareInt32AndAssert(index, 0, kGreaterThanEqual,
                          AbortReason::kUnexpectedNegativeValue);
  }
  StoreFixedArrayElementNoWriteBarrier(array, index, value);
  CheckAndEmitDeferredWriteBarrier<kFixedArrayElement>(
      array, index, value, register_snapshot, kValueIsDecompressed,
      kValueCanBeSmi);
}

void MaglevAssembler::TryMigrateInstance(Register object,
                                         RegisterSnapshot& register_snapshot,
                                         Label* fail) {
  Register return_val = Register::no_reg();
  {
    SaveRegisterStateForCall save_register_state(this, register_snapshot);

    Push(object);
    Move(kContextRegister, native_context().object());
    CallRuntime(Runtime::kTryMigrateInstance);
    save_register_state.DefineSafepoint();

    // Make sure the return value is preserved across the live register
    // restoring pop all.
    return_val = kReturnRegister0;
    MaglevAssembler::TemporaryRegisterScope temps(this);
    Register scratch = temps.AcquireScratch();
    if (register_snapshot.live_registers.has(return_val)) {
      DCHECK(!register_snapshot.live_registers.has(scratch));
      Move(scratch, return_val);
      return_val = scratch;
    }
  }

  // On failure, the returned value is Smi zero.
  CompareTaggedAndJumpIf(return_val, Smi::zero(), kEqual, fail);
}

void MaglevAssembler::TryMigrateInstanceAndMarkMapAsMigrationTarget(
    Register object, RegisterSnapshot& register_snapshot) {
  SaveRegisterStateForCall save_register_state(this, register_snapshot);
  Push(object);
  Move(kContextRegister, native_context().object());
  CallRuntime(Runtime::kTryMigrateInstanceAndMarkMapAsMigrationTarget);
  save_register_state.DefineSafepoint();
}

void MaglevAssembler::ResetLastYoungAllocation() {
  DCHECK(v8_flags.verify_write_barriers);
  ExternalReference last_young_allocation_address =
      ExternalReference::last_young_allocation_address(isolate_);
  Move(last_young_allocation_address, 0);
}

namespace {

void AttemptOnStackReplacement(MaglevAssembler* masm,
                               ZoneLabelRef no_code_for_osr,
                               ReduceInterruptBudgetForLoop* node,
                               Register scratch0, Register scratch1,
                               FeedbackSlot feedback_slot) {
  // 1) Presence of cached OSR Turbofan code.
  // 2) The OSR urgency exceeds the current loop depth - in that case, call
  //    into runtime to trigger a Turbofan OSR compilation. A non-zero return
  //    value means we should deopt into Ignition which will handle all further
  //    necessary steps (rewriting the stack frame, jumping to OSR'd code).
  //
  // See also: InterpreterAssembler::OnStackReplacement.

  __ AssertFeedbackVector(scratch0, scratch1);

  // Case 1).
  Label deopt;
  __ TryLoadOptimizedOsrCode(scratch1, CodeKind::TURBOFAN_JS, scratch0,
                             feedback_slot, &deopt, Label::kFar);

  // Case 2).
  {
    __ LoadByte(scratch1, FieldMemOperand(
                              scratch0, offsetof(FeedbackVector, osr_state_)));
    __ DecodeField<FeedbackVector::OsrState::OsrUrgencyBits>(scratch1);
    __ JumpIfByte(kUnsignedLessThanEqual, scratch1, node->loop_depth(),
                  *no_code_for_osr);

    // If tiering is already in progress wait.
    static_assert(FeedbackVector::Flags::OsrTieringInProgressBit::kMask <=
                  0xff);
    constexpr int kFeedbackFlagsByteOffset =
        offsetof(FeedbackVector, flags_) + (V8_TARGET_BIG_ENDIAN_BOOL ? 1 : 0);
    __ TestUint8AndJumpIfAnySet(
        FieldMemOperand(scratch0, kFeedbackFlagsByteOffset),
        FeedbackVector::Flags::OsrTieringInProgressBit::kMask,
        *no_code_for_osr);

    {
      // The osr_urgency exceeds the current loop_depth, signaling an OSR
      // request. Call into runtime to compile.
      RegisterSnapshot snapshot = node->register_snapshot();
      DCHECK(!snapshot.live_registers.has(scratch1));
      SaveRegisterStateForCall save_register_state(masm, snapshot);
      __ Push(Smi::FromInt(node->osr_offset().ToInt()));
      __ Move(kContextRegister, masm->native_context().object());
      __ CallRuntime(Runtime::kCompileOptimizedOSRFromMaglev, 1);
      save_register_state.DefineSafepoint();
      __ Move(scratch1, kReturnRegister0);
    }

    // A `0` return value means there is no OSR code available yet. Continue
    // execution in Maglev, OSR code will be picked up once it exists and is
    // cached on the feedback vector.
    __ CompareTaggedAndJumpIf(scratch1, Smi::zero(), kEqual, *no_code_for_osr);
  }

  __ bind(&deopt);
  if (V8_LIKELY(v8_flags.turbofan)) {
    // None of the mutated input registers should be a register input into the
    // eager deopt info.
    DCHECK_REGLIST_EMPTY(
        RegList{scratch0, scratch1} &
        GetGeneralRegistersUsedAsInputs(node->eager_deopt_info()));
    __ EmitEagerDeopt(node, DeoptimizeReason::kPrepareForOnStackReplacement);
  } else {
    // Continue execution in Maglev. With TF disabled we cannot OSR and thus it
    // doesn't make sense to start the process. We do still perform all
    // remaining bookkeeping above though, to keep Maglev code behavior roughly
    // the same in both configurations.
    __ Jump(*no_code_for_osr);
  }
}

}  // namespace

void MaglevAssembler::TryOnStackReplacement(ReduceInterruptBudgetForLoop* node,
                                            FeedbackSlot feedback_slot) {
  MaglevAssembler::TemporaryRegisterScope temps(this);
  Register scratch0 = temps.Acquire();
  Register scratch1 = temps.Acquire();

  const Register osr_state = scratch1;
  Move(scratch0,
       compilation_info()->toplevel_compilation_unit()->feedback().object());
  AssertFeedbackVector(scratch0, scratch1);
  LoadByte(osr_state,
           FieldMemOperand(scratch0, offsetof(FeedbackVector, osr_state_)));

  ZoneLabelRef no_code_for_osr(this);

  if (v8_flags.maglev_osr) {
    // In case we use maglev_osr, we need to explicitly know if there is
    // turbofan code waiting for us (i.e., ignore the
    // MaybeHasMaglevOsrCodeBit).
    DecodeField<base::BitFieldUnion<
        FeedbackVector::OsrState::OsrUrgencyBits,
        FeedbackVector::OsrState::MaybeHasTurbofanOsrCodeBit>>(osr_state);
  }

  // The quick initial OSR check. If it passes, we proceed on to more
  // expensive OSR logic.
  static_assert(FeedbackVector::OsrState::MaybeHasTurbofanOsrCodeBit::encode(
                    true) > FeedbackVector::kMaxOsrUrgency);
  CompareInt32AndJumpIf(
      osr_state, node->loop_depth(), kUnsignedGreaterThan,
      MakeDeferredCode(AttemptOnStackReplacement, no_code_for_osr, node,
                       scratch0, scratch1, feedback_slot));
  bind(*no_code_for_osr);
}
#undef __

}  // namespace maglev
}  // namespace internal
}  // namespace v8
