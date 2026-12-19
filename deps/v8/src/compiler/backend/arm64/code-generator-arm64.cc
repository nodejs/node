// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/builtins/builtins-inl.h"
#include "src/codegen/arm64/assembler-arm64-inl.h"
#include "src/codegen/arm64/constants-arm64.h"
#include "src/codegen/arm64/macro-assembler-arm64-inl.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/compiler/backend/code-generator-impl.h"
#include "src/compiler/backend/code-generator.h"
#include "src/compiler/backend/gap-resolver.h"
#include "src/compiler/backend/instruction-codes.h"
#include "src/compiler/node-matchers.h"
#include "src/compiler/osr.h"
#include "src/execution/frame-constants.h"
#include "src/heap/mutable-page.h"
#include "src/objects/code-inl.h"
#include "src/objects/js-function-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/sandbox/js-dispatch-table-inl.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/wasm-linkage.h"
#include "src/wasm/wasm-objects.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {
namespace compiler {

#define __ masm()->

// Adds Arm64-specific methods to convert InstructionOperands.
class Arm64OperandConverter final : public InstructionOperandConverter {
 public:
  Arm64OperandConverter(CodeGenerator* gen, Instruction* instr)
      : InstructionOperandConverter(gen, instr) {}

  DoubleRegister InputFloat32Register(size_t index) {
    return InputDoubleRegister(index).S();
  }

  DoubleRegister InputFloat64Register(size_t index) {
    return InputDoubleRegister(index);
  }

  DoubleRegister InputSimd128Register(size_t index) {
    return InputDoubleRegister(index).Q();
  }

  CPURegister InputFloat32OrZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      DCHECK_EQ(0, base::bit_cast<int32_t>(InputFloat32(index)));
      return wzr;
    }
    DCHECK(instr_->InputAt(index)->IsFPRegister());
    return InputDoubleRegister(index).S();
  }

  DoubleRegister InputFloat32OrFPZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      DCHECK_EQ(0, base::bit_cast<int32_t>(InputFloat32(index)));
      return fp_zero.S();
    }
    DCHECK(instr_->InputAt(index)->IsFPRegister());
    return InputDoubleRegister(index).S();
  }

  CPURegister InputFloat64OrZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      DCHECK_EQ(0, base::bit_cast<int64_t>(InputDouble(index)));
      return xzr;
    }
    DCHECK(instr_->InputAt(index)->IsFPRegister());
    return InputDoubleRegister(index);
  }

  DoubleRegister InputFloat64OrFPZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      DCHECK_EQ(0, base::bit_cast<int64_t>(InputDouble(index)));
      return fp_zero;
    }
    DCHECK(instr_->InputAt(index)->IsDoubleRegister());
    return InputDoubleRegister(index);
  }

  size_t OutputCount() { return instr_->OutputCount(); }

  DoubleRegister OutputFloat32Register(size_t index = 0) {
    return OutputDoubleRegister(index).S();
  }

  DoubleRegister OutputFloat64Register(size_t index = 0) {
    return OutputDoubleRegister(index);
  }

  DoubleRegister OutputSimd128Register(size_t index = 0) {
    return OutputDoubleRegister(index).Q();
  }

  Register InputRegister32(size_t index) {
    return ToRegister(instr_->InputAt(index)).W();
  }

  Register InputOrZeroRegister32(size_t index) {
    DCHECK(instr_->InputAt(index)->IsRegister() ||
           (instr_->InputAt(index)->IsImmediate() && (InputInt32(index) == 0)));
    if (instr_->InputAt(index)->IsImmediate()) {
      return wzr;
    }
    return InputRegister32(index);
  }

  Register InputRegister64(size_t index) { return InputRegister(index); }

  Register InputOrZeroRegister64(size_t index) {
    DCHECK(instr_->InputAt(index)->IsRegister() ||
           (instr_->InputAt(index)->IsImmediate() && (InputInt64(index) == 0)));
    if (instr_->InputAt(index)->IsImmediate()) {
      return xzr;
    }
    return InputRegister64(index);
  }

  Operand InputOperand(size_t index) {
    return ToOperand(instr_->InputAt(index));
  }

  Operand InputOperand64(size_t index) { return InputOperand(index); }

  Operand InputOperand32(size_t index) {
    return ToOperand32(instr_->InputAt(index));
  }

  Register OutputRegister64(size_t index = 0) { return OutputRegister(index); }

  Register OutputRegister32(size_t index = 0) {
    return OutputRegister(index).W();
  }

  Register TempRegister32(size_t index) {
    return ToRegister(instr_->TempAt(index)).W();
  }

  Operand InputOperand2_32(size_t index) {
    switch (AddressingModeField::decode(instr_->opcode())) {
      case kMode_None:
        return InputOperand32(index);
      case kMode_Operand2_R_LSL_I:
        return Operand(InputRegister32(index), LSL, InputInt5(index + 1));
      case kMode_Operand2_R_LSR_I:
        return Operand(InputRegister32(index), LSR, InputInt5(index + 1));
      case kMode_Operand2_R_ASR_I:
        return Operand(InputRegister32(index), ASR, InputInt5(index + 1));
      case kMode_Operand2_R_ROR_I:
        return Operand(InputRegister32(index), ROR, InputInt5(index + 1));
      case kMode_Operand2_R_UXTB:
        return Operand(InputRegister32(index), UXTB);
      case kMode_Operand2_R_UXTH:
        return Operand(InputRegister32(index), UXTH);
      case kMode_Operand2_R_SXTB:
        return Operand(InputRegister32(index), SXTB);
      case kMode_Operand2_R_SXTH:
        return Operand(InputRegister32(index), SXTH);
      case kMode_Operand2_R_SXTW:
        return Operand(InputRegister32(index), SXTW);
      case kMode_Operand2_R_UXTW:
      case kMode_Operand2_R_UXTW_I:
      case kMode_MRI:
      case kMode_MRR:
      case kMode_Root:
        break;
    }
    UNREACHABLE();
  }

  Operand InputOperand2_64(size_t index) {
    switch (AddressingModeField::decode(instr_->opcode())) {
      case kMode_None:
        return InputOperand64(index);
      case kMode_Operand2_R_LSL_I:
        return Operand(InputRegister64(index), LSL, InputInt6(index + 1));
      case kMode_Operand2_R_LSR_I:
        return Operand(InputRegister64(index), LSR, InputInt6(index + 1));
      case kMode_Operand2_R_ASR_I:
        return Operand(InputRegister64(index), ASR, InputInt6(index + 1));
      case kMode_Operand2_R_ROR_I:
        return Operand(InputRegister64(index), ROR, InputInt6(index + 1));
      case kMode_Operand2_R_UXTB:
        return Operand(InputRegister64(index), UXTB);
      case kMode_Operand2_R_UXTH:
        return Operand(InputRegister64(index), UXTH);
      case kMode_Operand2_R_SXTB:
        return Operand(InputRegister64(index), SXTB);
      case kMode_Operand2_R_SXTH:
        return Operand(InputRegister64(index), SXTH);
      case kMode_Operand2_R_SXTW:
        return Operand(InputRegister64(index), SXTW);
      case kMode_Operand2_R_UXTW:
        return Operand(InputRegister64(index), UXTW);
      case kMode_Operand2_R_UXTW_I:
      case kMode_MRI:
      case kMode_MRR:
      case kMode_Root:
        break;
    }
    UNREACHABLE();
  }

  MemOperand MemoryOperand(size_t index = 0) {
    switch (AddressingModeField::decode(instr_->opcode())) {
      case kMode_None:
      case kMode_Operand2_R_LSR_I:
      case kMode_Operand2_R_ASR_I:
      case kMode_Operand2_R_ROR_I:
      case kMode_Operand2_R_UXTB:
      case kMode_Operand2_R_UXTH:
      case kMode_Operand2_R_SXTB:
      case kMode_Operand2_R_SXTH:
      case kMode_Operand2_R_SXTW:
      case kMode_Operand2_R_UXTW:
        break;
      case kMode_Root:
        return MemOperand(kRootRegister, InputInt64(index));
      case kMode_Operand2_R_LSL_I:
        return MemOperand(InputRegister(index + 0), InputRegister(index + 1),
                          LSL, InputInt32(index + 2));
      case kMode_Operand2_R_UXTW_I:
        return MemOperand(InputRegister(index + 0), InputRegister32(index + 1),
                          UXTW, InputInt32(index + 2));
      case kMode_MRI:
        return MemOperand(InputRegister(index + 0), InputInt32(index + 1));
      case kMode_MRR:
        return MemOperand(InputRegister(index + 0), InputRegister(index + 1));
    }
    UNREACHABLE();
  }

  Operand ToOperand(InstructionOperand* op) {
    if (op->IsRegister()) {
      return Operand(ToRegister(op));
    }
    return ToImmediate(op);
  }

  Operand ToOperand32(InstructionOperand* op) {
    if (op->IsRegister()) {
      return Operand(ToRegister(op).W());
    }
    return ToImmediate(op);
  }

  Operand ToImmediate(InstructionOperand* operand) {
    Constant constant = ToConstant(operand);
    switch (constant.type()) {
      case Constant::kInt32:
        return Operand(constant.ToInt32(), constant.rmode());
      case Constant::kInt64:
        return Operand(constant.ToInt64(), constant.rmode());
      case Constant::kFloat32:
        return Operand::EmbeddedNumber(constant.ToFloat32());
      case Constant::kFloat64:
        return Operand::EmbeddedNumber(constant.ToFloat64().value());
      case Constant::kExternalReference:
        return Operand(constant.ToExternalReference());
      case Constant::kCompressedHeapObject: {
        RootIndex root_index;
        if (gen_->isolate()->roots_table().IsRootHandle(constant.ToHeapObject(),
                                                        &root_index)) {
          CHECK(COMPRESS_POINTERS_BOOL);
          CHECK(V8_STATIC_ROOTS_BOOL || !gen_->isolate()->bootstrapper());
          Tagged_t ptr =
              MacroAssemblerBase::ReadOnlyRootPtr(root_index, gen_->isolate());
          CHECK(Assembler::IsImmAddSub(ptr));
          return Immediate(ptr);
        }

        return Operand(constant.ToHeapObject());
      }
      case Constant::kHeapObject:
        return Operand(constant.ToHeapObject());
      case Constant::kRpoNumber:
        UNREACHABLE();  // TODO(dcarney): RPO immediates on arm64.
    }
    UNREACHABLE();
  }

  MemOperand ToMemOperand(InstructionOperand* op, MacroAssembler* masm) const {
    DCHECK_NOT_NULL(op);
    DCHECK(op->IsStackSlot() || op->IsFPStackSlot());
    return SlotToMemOperand(AllocatedOperand::cast(op)->index(), masm);
  }

  MemOperand SlotToMemOperand(int slot, MacroAssembler* masm) const {
    FrameOffset offset = frame_access_state()->GetFrameOffset(slot);
    if (offset.from_frame_pointer()) {
      int from_sp = offset.offset() + frame_access_state()->GetSPToFPOffset();
      // Convert FP-offsets to SP-offsets if it results in better code.
      if (!frame_access_state()->frame()->invalidates_sp() &&
          (Assembler::IsImmLSUnscaled(from_sp) ||
           Assembler::IsImmLSScaled(from_sp, 3))) {
        offset = FrameOffset::FromStackPointer(from_sp);
      }
    }
    // Access below the stack pointer is not expected in arm64 and is actively
    // prevented at run time in the simulator.
    DCHECK_IMPLIES(offset.from_stack_pointer(), offset.offset() >= 0);
    return MemOperand(offset.from_stack_pointer() ? sp : fp, offset.offset());
  }
};

namespace {

class OutOfLineTruncateDoubleToI final : public OutOfLineCode {
 public:
  OutOfLineTruncateDoubleToI(CodeGenerator* gen, Register result,
                             DoubleRegister input, StubCallMode stub_mode)
      : OutOfLineCode(gen),
        result_(result),
        input_(input),
        stub_mode_(stub_mode),
        lr_status_(gen->frame_access_state()->has_frame()
                       ? kLRHasBeenSaved
                       : kLRHasNotBeenSaved) {}

  void Generate() final {
    __ CallDoubleToI(result_, input_, stub_mode_, lr_status_);
  }

 private:
  Register const result_;
  DoubleRegister const input_;
  StubCallMode const stub_mode_;
  LinkRegisterStatus const lr_status_;
};

class OutOfLineRecordWrite final : public OutOfLineCode {
 public:
  OutOfLineRecordWrite(
      CodeGenerator* gen, Register object, Operand offset, Register value,
      RecordWriteMode mode, StubCallMode stub_mode,
      UnwindingInfoWriter* unwinding_info_writer,
      TrustedPointerTag trusted_pointer_tag = kTrustedPointerNullTag)
      : OutOfLineCode(gen),
        object_(object),
        offset_(offset),
        value_(value),
        mode_(mode),
#if V8_ENABLE_WEBASSEMBLY
        stub_mode_(stub_mode),
#endif  // V8_ENABLE_WEBASSEMBLY
        must_save_lr_(!gen->frame_access_state()->has_frame()),
        unwinding_info_writer_(unwinding_info_writer),
        zone_(gen->zone()),
        trusted_pointer_tag_(trusted_pointer_tag) {
  }

  void Generate() final {
    // When storing an indirect pointer, the value will always be a
    // full/decompressed pointer.
    if (COMPRESS_POINTERS_BOOL &&
        mode_ != RecordWriteMode::kValueIsTrustedPointer) {
      __ DecompressTagged(value_, value_);
    }

    // No need to check value page flags with the indirect pointer write barrier
    // because the value is always an ExposedTrustedObject.
    if (mode_ != RecordWriteMode::kValueIsTrustedPointer) {
      __ CheckPageFlag(value_, MemoryChunk::kPointersToHereAreInterestingMask,
                       eq, exit());
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;
    if (must_save_lr_) {
      // We need to save and restore lr if the frame was elided.
      __ Push<MacroAssembler::kSignLR>(lr, padreg);
      unwinding_info_writer_->MarkLinkRegisterOnTopOfStack(__ pc_offset(), sp);
    }
    if (mode_ == RecordWriteMode::kValueIsEphemeronKey) {
      __ CallEphemeronKeyBarrier(object_, offset_, save_fp_mode);
    } else if (mode_ == RecordWriteMode::kValueIsTrustedPointer) {
      // We must have a valid trusted pointer tag here. Otherwise, we risk not
      // invoking the correct write barrier, which may lead to subtle issues.
      CHECK(IsValidTrustedPointerTag(trusted_pointer_tag_));
      __ CallTrustedPointerBarrier(object_, offset_, save_fp_mode,
                                   trusted_pointer_tag_);
#if V8_ENABLE_WEBASSEMBLY
    } else if (stub_mode_ == StubCallMode::kCallWasmRuntimeStub) {
      // A direct call to a wasm runtime stub defined in this module.
      // Just encode the stub index. This will be patched when the code
      // is added to the native module and copied into wasm code space.
      __ CallRecordWriteStubSaveRegisters(object_, offset_, save_fp_mode,
                                          StubCallMode::kCallWasmRuntimeStub);
#endif  // V8_ENABLE_WEBASSEMBLY
    } else {
      __ CallRecordWriteStubSaveRegisters(object_, offset_, save_fp_mode);
    }
    if (must_save_lr_) {
      __ Pop<MacroAssembler::kAuthLR>(padreg, lr);
      unwinding_info_writer_->MarkPopLinkRegisterFromTopOfStack(__ pc_offset());
    }
  }

 private:
  Register const object_;
  Operand const offset_;
  Register const value_;
  RecordWriteMode const mode_;
#if V8_ENABLE_WEBASSEMBLY
  StubCallMode const stub_mode_;
#endif  // V8_ENABLE_WEBASSEMBLY
  bool must_save_lr_;
  UnwindingInfoWriter* const unwinding_info_writer_;
  Zone* zone_;
  TrustedPointerTag trusted_pointer_tag_;
};

class OutOfLineVerifySkippedWriteBarrier final : public OutOfLineCode {
 public:
  OutOfLineVerifySkippedWriteBarrier(CodeGenerator* gen, Register object,
                                     Register value, Register scratch,
                                     UnwindingInfoWriter* unwinding_info_writer)
      : OutOfLineCode(gen),
        object_(object),
        value_(value),
        scratch_(scratch),
        must_save_lr_(!gen->frame_access_state()->has_frame()),
        unwinding_info_writer_(unwinding_info_writer),
        zone_(gen->zone()) {}

  void Generate() final {
    if (COMPRESS_POINTERS_BOOL) {
      __ DecompressTagged(value_, value_);
    }

    __ PreCheckSkippedWriteBarrier(object_, value_, scratch_, exit());

    if (must_save_lr_) {
      // We need to save and restore lr if the frame was elided.
      __ Push<MacroAssembler::kSignLR>(lr, padreg);
      unwinding_info_writer_->MarkLinkRegisterOnTopOfStack(__ pc_offset(), sp);
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;

    __ CallVerifySkippedWriteBarrierStubSaveRegisters(object_, value_,
                                                      save_fp_mode);

    if (must_save_lr_) {
      __ Pop<MacroAssembler::kAuthLR>(padreg, lr);
      unwinding_info_writer_->MarkPopLinkRegisterFromTopOfStack(__ pc_offset());
    }
  }

 private:
  Register const object_;
  Register const value_;
  Register const scratch_;
  const bool must_save_lr_;
  UnwindingInfoWriter* const unwinding_info_writer_;
  Zone* zone_;
};

class OutOfLineVerifySkippedTrustedWriteBarrier final : public OutOfLineCode {
 public:
  OutOfLineVerifySkippedTrustedWriteBarrier(
      CodeGenerator* gen, Register object, Register value,
      UnwindingInfoWriter* unwinding_info_writer)
      : OutOfLineCode(gen),
        object_(object),
        value_(value),
        must_save_lr_(!gen->frame_access_state()->has_frame()),
        unwinding_info_writer_(unwinding_info_writer),
        zone_(gen->zone()) {}

  void Generate() final {
    if (must_save_lr_) {
      // We need to save and restore lr if the frame was elided.
      __ Push<MacroAssembler::kSignLR>(lr, padreg);
      unwinding_info_writer_->MarkLinkRegisterOnTopOfStack(__ pc_offset(), sp);
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;

    __ CallVerifySkippedTrustedWriteBarrierStubSaveRegisters(object_, value_,
                                                             save_fp_mode);

    if (must_save_lr_) {
      __ Pop<MacroAssembler::kAuthLR>(padreg, lr);
      unwinding_info_writer_->MarkPopLinkRegisterFromTopOfStack(__ pc_offset());
    }
  }

 private:
  Register const object_;
  Register const value_;
  const bool must_save_lr_;
  UnwindingInfoWriter* const unwinding_info_writer_;
  Zone* zone_;
};

Condition FlagsConditionToCondition(FlagsCondition condition) {
  switch (condition) {
    case kEqual:
      return eq;
    case kNotEqual:
      return ne;
    case kSignedLessThan:
      return lt;
    case kSignedGreaterThanOrEqual:
      return ge;
    case kSignedLessThanOrEqual:
      return le;
    case kSignedGreaterThan:
      return gt;
    case kUnsignedLessThan:
      return lo;
    case kUnsignedGreaterThanOrEqual:
      return hs;
    case kUnsignedLessThanOrEqual:
      return ls;
    case kUnsignedGreaterThan:
      return hi;
    case kFloatLessThanOrUnordered:
      return lt;
    case kFloatGreaterThanOrEqual:
      return ge;
    case kFloatLessThanOrEqual:
      return ls;
    case kFloatGreaterThanOrUnordered:
      return hi;
    case kFloatLessThan:
      return lo;
    case kFloatGreaterThanOrEqualOrUnordered:
      return hs;
    case kFloatLessThanOrEqualOrUnordered:
      return le;
    case kFloatGreaterThan:
      return gt;
    case kOverflow:
      return vs;
    case kNotOverflow:
      return vc;
    case kUnorderedEqual:
    case kUnorderedNotEqual:
    case kIsNaN:
    case kIsNotNaN:
      break;
    case kPositiveOrZero:
      return pl;
    case kNegative:
      return mi;
  }
  UNREACHABLE();
}

#if V8_ENABLE_WEBASSEMBLY
class WasmOutOfLineTrap : public OutOfLineCode {
 public:
  WasmOutOfLineTrap(CodeGenerator* gen, Instruction* instr)
      : OutOfLineCode(gen), gen_(gen), instr_(instr) {}
  void Generate() override {
    Arm64OperandConverter i(gen_, instr_);
    TrapId trap_id =
        static_cast<TrapId>(i.InputInt32(instr_->InputCount() - 1));
    GenerateCallToTrap(trap_id);
  }

 protected:
  CodeGenerator* gen_;

  void GenerateWithTrapId(TrapId trap_id) { GenerateCallToTrap(trap_id); }

 private:
  void GenerateCallToTrap(TrapId trap_id) {
    gen_->AssembleSourcePosition(instr_);
    __ Call(static_cast<Address>(trap_id), RelocInfo::WASM_STUB_CALL);
    gen_->RecordSafepointWithoutTaggedSlots();
    __ AssertUnreachable(AbortReason::kUnexpectedReturnFromWasmTrap);
  }

  Instruction* instr_;
};

void RecordTrapInfoIfNeeded(Zone* zone, CodeGenerator* codegen,
                            InstructionCode opcode, Instruction* instr,
                            int pc) {
  const MemoryAccessMode access_mode = AccessModeField::decode(opcode);
  if (access_mode == kMemoryAccessTrapping) {
    codegen->RecordTrappingInstruction(pc);
  }
}
#else
void RecordTrapInfoIfNeeded(Zone* zone, CodeGenerator* codegen,
                            InstructionCode opcode, Instruction* instr,
                            int pc) {
  DCHECK_EQ(kMemoryAccessDirect, AccessModeField::decode(opcode));
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Handles unary ops that work for float (scalar), double (scalar), or NEON.
template <typename Fn>
void EmitFpOrNeonUnop(MacroAssembler* masm, Fn fn, Instruction* instr,
                      Arm64OperandConverter i, VectorFormat scalar,
                      VectorFormat vector) {
  VectorFormat f = instr->InputAt(0)->IsSimd128Register() ? vector : scalar;

  VRegister output = VRegister::Create(i.OutputDoubleRegister().code(), f);
  VRegister input = VRegister::Create(i.InputDoubleRegister(0).code(), f);
  (masm->*fn)(output, input);
}

// Based on LSE support, invoke |lse_atomic| and/or |ldst_excl_loop|
// (load/store exclusive loop). When generating code for embedded builtins,
// generate both after runtime check. This is similar to the -moutline-atomics
// compilation flag.
template <typename Fn1, typename Fn2>
void EmitAtomicAlternatives(MacroAssembler* masm, Fn1 lse_atomic,
                            Fn2 ldst_excl_loop) {
  if (CpuFeatures::IsSupported(LSE)) {
    CpuFeatureScope scope(masm, LSE);
    lse_atomic();
    return;
  }

  if (!masm->options().generating_embedded_builtin) {
    ldst_excl_loop();
    return;
  }

  Label lse, done;
  {
    UseScratchRegisterScope temps(masm);
    Register scratch = temps.AcquireW();
    masm->Ldr(scratch,
              masm->ExternalReferenceAsOperand(IsolateFieldId::kCpuFeatures));
    masm->Tbnz(scratch, LSE, &lse);
  }
  ldst_excl_loop();
  masm->B(&done);
  masm->Bind(&lse);
  {
    CpuFeatureScope scope(masm, LSE, CpuFeatureScope::kDontCheckSupported);
    lse_atomic();
  }
  masm->Bind(&done);
}

}  // namespace

#define ASSEMBLE_SHIFT(asm_instr, width)                                    \
  do {                                                                      \
    if (instr->InputAt(1)->IsRegister()) {                                  \
      __ asm_instr(i.OutputRegister##width(), i.InputRegister##width(0),    \
                   i.InputRegister##width(1));                              \
    } else {                                                                \
      uint32_t imm =                                                        \
          static_cast<uint32_t>(i.InputOperand##width(1).ImmediateValue()); \
      __ asm_instr(i.OutputRegister##width(), i.InputRegister##width(0),    \
                   imm % (width));                                          \
    }                                                                       \
  } while (0)

#define ASSEMBLE_ATOMIC_LOAD_INTEGER(asm_instr, reg)                     \
  do {                                                                   \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));   \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
    __ asm_instr(i.Output##reg(), i.TempRegister(0));                    \
  } while (0)

#define ASSEMBLE_ATOMIC_STORE_INTEGER(asm_instr, reg)                    \
  do {                                                                   \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));   \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
    __ asm_instr(i.Input##reg(2), i.TempRegister(0));                    \
  } while (0)

#define ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(suffix, reg)                          \
  do {                                                                         \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));         \
    EmitAtomicAlternatives(                                                    \
        masm(),                                                                \
        [&]() {                                                                \
          /* LSE */                                                            \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ Swpal##suffix(i.Input##reg(2), i.Output##reg(),                   \
                           MemOperand(i.TempRegister(0)));                     \
        },                                                                     \
        [&]() {                                                                \
          /* Load/Store exclusive loop */                                      \
          Label exchange;                                                      \
          __ Bind(&exchange);                                                  \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ ldaxr##suffix(i.Output##reg(), i.TempRegister(0));                \
          __ stlxr##suffix(i.TempRegister32(1), i.Input##reg(2),               \
                           i.TempRegister(0));                                 \
          __ Cbnz(i.TempRegister32(1), &exchange);                             \
        });                                                                    \
  } while (0)

#define ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(suffix, ext, reg)             \
  do {                                                                         \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));         \
    EmitAtomicAlternatives(                                                    \
        masm(),                                                                \
        [&]() {                                                                \
          /* LSE */                                                            \
          __ Mov(i.OutputRegister(), i.InputRegister(2));                      \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ Casal##suffix(i.Output##reg(), i.Input##reg(3),                   \
                           MemOperand(i.TempRegister(0)));                     \
        },                                                                     \
        [&]() {                                                                \
          /* Load/Store exclusive loop */                                      \
          Label compare_exchange;                                              \
          Label exit;                                                          \
          __ Bind(&compare_exchange);                                          \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ ldaxr##suffix(i.Output##reg(), i.TempRegister(0));                \
          __ Cmp(i.Output##reg(), Operand(i.Input##reg(2), ext));              \
          __ B(ne, &exit);                                                     \
          __ stlxr##suffix(i.TempRegister32(1), i.Input##reg(3),               \
                           i.TempRegister(0));                                 \
          __ Cbnz(i.TempRegister32(1), &compare_exchange);                     \
          __ Bind(&exit);                                                      \
        });                                                                    \
  } while (0)

#define ASSEMBLE_ATOMIC_SUB(suffix, reg)                                       \
  do {                                                                         \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));         \
    EmitAtomicAlternatives(                                                    \
        masm(),                                                                \
        [&]() {                                                                \
          /* LSE */                                                            \
          UseScratchRegisterScope temps(masm());                               \
          Register scratch = temps.AcquireSameSizeAs(i.Input##reg(2));         \
          __ Neg(scratch, i.Input##reg(2));                                    \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ Ldaddal##suffix(scratch, i.Output##reg(),                         \
                             MemOperand(i.TempRegister(0)));                   \
        },                                                                     \
        [&]() {                                                                \
          /* Load/Store exclusive loop */                                      \
          Label binop;                                                         \
          __ Bind(&binop);                                                     \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ ldaxr##suffix(i.Output##reg(), i.TempRegister(0));                \
          __ Sub(i.Temp##reg(1), i.Output##reg(), Operand(i.Input##reg(2)));   \
          __ stlxr##suffix(i.TempRegister32(2), i.Temp##reg(1),                \
                           i.TempRegister(0));                                 \
          __ Cbnz(i.TempRegister32(2), &binop);                                \
        });                                                                    \
  } while (0)

#define ASSEMBLE_ATOMIC_AND(suffix, reg)                                       \
  do {                                                                         \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));         \
    EmitAtomicAlternatives(                                                    \
        masm(),                                                                \
        [&]() {                                                                \
          /* LSE */                                                            \
          UseScratchRegisterScope temps(masm());                               \
          Register scratch = temps.AcquireSameSizeAs(i.Input##reg(2));         \
          __ Mvn(scratch, i.Input##reg(2));                                    \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ Ldclral##suffix(scratch, i.Output##reg(),                         \
                             MemOperand(i.TempRegister(0)));                   \
        },                                                                     \
        [&]() {                                                                \
          /* Load/Store exclusive loop */                                      \
          Label binop;                                                         \
          __ Bind(&binop);                                                     \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ ldaxr##suffix(i.Output##reg(), i.TempRegister(0));                \
          __ And(i.Temp##reg(1), i.Output##reg(), Operand(i.Input##reg(2)));   \
          __ stlxr##suffix(i.TempRegister32(2), i.Temp##reg(1),                \
                           i.TempRegister(0));                                 \
          __ Cbnz(i.TempRegister32(2), &binop);                                \
        });                                                                    \
  } while (0)

#define ASSEMBLE_ATOMIC_BINOP(suffix, bin_instr, lse_instr, reg)               \
  do {                                                                         \
    __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));         \
    EmitAtomicAlternatives(                                                    \
        masm(),                                                                \
        [&]() {                                                                \
          /* LSE */                                                            \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ lse_instr##suffix(i.Input##reg(2), i.Output##reg(),               \
                               MemOperand(i.TempRegister(0)));                 \
        },                                                                     \
        [&]() {                                                                \
          /* Load/Store exclusive loop */                                      \
          Label binop;                                                         \
          __ Bind(&binop);                                                     \
          RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset()); \
          __ ldaxr##suffix(i.Output##reg(), i.TempRegister(0));                \
          __ bin_instr(i.Temp##reg(1), i.Output##reg(),                        \
                       Operand(i.Input##reg(2)));                              \
          __ stlxr##suffix(i.TempRegister32(2), i.Temp##reg(1),                \
                           i.TempRegister(0));                                 \
          __ Cbnz(i.TempRegister32(2), &binop);                                \
        });                                                                    \
  } while (0)

#define ASSEMBLE_IEEE754_BINOP(name)                                        \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 2); \
  } while (0)

#define ASSEMBLE_IEEE754_UNOP(name)                                         \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 1); \
  } while (0)

void CodeGenerator::AssembleDeconstructFrame() {
  __ Mov(sp, fp);
  __ Pop<MacroAssembler::kAuthLR>(fp, lr);

  unwinding_info_writer_.MarkFrameDeconstructed(__ pc_offset());
}

void CodeGenerator::AssemblePrepareTailCall() {
  if (frame_access_state()->has_frame()) {
    __ RestoreFPAndLR();
  }
  frame_access_state()->SetFrameAccessToSP();
}

namespace {

bool HasImmediateInput(Instruction* instr, size_t index) {
  return instr->InputAt(index)->IsImmediate();
}

void AdjustStackPointerForTailCall(MacroAssembler* masm,
                                   FrameAccessState* state,
                                   int new_slot_above_sp,
                                   bool allow_shrinkage = true) {
  int current_sp_offset = state->GetSPToFPSlotCount() +
                          StandardFrameConstants::kFixedSlotCountAboveFp;
  int stack_slot_delta = new_slot_above_sp - current_sp_offset;
  DCHECK_EQ(stack_slot_delta % 2, 0);
  if (stack_slot_delta > 0) {
    masm->Claim(stack_slot_delta);
    state->IncreaseSPDelta(stack_slot_delta);
  } else if (allow_shrinkage && stack_slot_delta < 0) {
    masm->Drop(-stack_slot_delta);
    state->IncreaseSPDelta(stack_slot_delta);
  }
}

}  // namespace

void CodeGenerator::AssembleTailCallBeforeGap(Instruction* instr,
                                              int first_unused_slot_offset) {
  AdjustStackPointerForTailCall(masm(), frame_access_state(),
                                first_unused_slot_offset, false);
}

void CodeGenerator::AssembleTailCallAfterGap(Instruction* instr,
                                             int first_unused_slot_offset) {
  DCHECK_EQ(first_unused_slot_offset % 2, 0);
  AdjustStackPointerForTailCall(masm(), frame_access_state(),
                                first_unused_slot_offset);
  DCHECK(instr->IsTailCall());
  InstructionOperandConverter g(this, instr);
  int optional_padding_offset = g.InputInt32(instr->InputCount() - 2);
  if (optional_padding_offset % 2) {
    __ Poke(padreg, optional_padding_offset * kSystemPointerSize);
  }
}

// Check that {kJavaScriptCallCodeStartRegister} is correct.
void CodeGenerator::AssembleCodeStartRegisterCheck() {
  UseScratchRegisterScope temps(masm());
  Register scratch = temps.AcquireX();
  __ ComputeCodeStartAddress(scratch);
  __ cmp(scratch, kJavaScriptCallCodeStartRegister);
  __ Assert(eq, AbortReason::kWrongFunctionCodeStart);
}

// Check that {kJavaScriptCallDispatchHandleRegister} is correct.
void CodeGenerator::AssembleDispatchHandleRegisterCheck() {
  DCHECK(linkage()->GetIncomingDescriptor()->IsJSFunctionCall());

  if (!V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL) return;

  // We currently don't check this for JS builtins as those are sometimes
  // called directly (e.g. from other builtins) and not through the dispatch
  // table. This is fine as builtin functions don't use the dispatch handle,
  // but we could enable this check in the future if we make sure to pass the
  // kInvalidDispatchHandle whenever we do a direct call to a JS builtin.
  if (Builtins::IsBuiltinId(info()->builtin())) {
    return;
  }

  // For now, we only ensure that the register references a valid dispatch
  // entry with the correct parameter count. In the future, we may also be able
  // to check that the entry points back to this code.
  UseScratchRegisterScope temps(masm());
  Register actual_parameter_count = temps.AcquireX();
  Register scratch = temps.AcquireX();
  __ LoadParameterCountFromJSDispatchTable(
      actual_parameter_count, kJavaScriptCallDispatchHandleRegister, scratch);
  __ Mov(scratch, parameter_count_);
  __ cmp(actual_parameter_count, scratch);
  __ Assert(eq, AbortReason::kWrongFunctionDispatchHandle);
}

void CodeGenerator::AssertNotDeoptimized() { __ AssertNotDeoptimized(); }

namespace {

bool IsFlagSettingCompare(ArchOpcode opcode) {
  switch (opcode) {
    case kArm64Cmp:
    case kArm64Cmp32:
    case kArm64Cmn:
    case kArm64Cmn32:
    case kArm64Tst:
    case kArm64Tst32:
      return true;
    default:
      return false;
  }
}

}  // namespace

// Assembles an instruction after register allocation, producing machine code.
CodeGenerator::CodeGenResult CodeGenerator::AssembleArchInstruction(
    Instruction* instr) {
  Arm64OperandConverter i(this, instr);
  InstructionCode opcode = instr->opcode();
  ArchOpcode arch_opcode = ArchOpcodeField::decode(opcode);
  if (IsFlagSettingCompare(arch_opcode) && FlagsAlreadySet(instr)) {
    return kSuccess;
  }
  switch (arch_opcode) {
    case kArchCallCodeObject: {
      CodeEntrypointTag tag =
          i.InputCodeEntrypointTag(instr->CodeEnrypointTagInputIndex());
      if (instr->InputAt(0)->IsImmediate()) {
        Handle<Code> code = i.InputCode(0);
        // TODO(ishell, http://crbug.com/435630464): move this check to
        // MacroAssembler::Call().
        SBXCHECK_EQ(code->entrypoint_tag(), tag);
        __ Call(code, RelocInfo::CODE_TARGET);
      } else {
        Register reg = i.InputRegister(0);
        DCHECK_IMPLIES(
            instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister),
            reg == kJavaScriptCallCodeStartRegister);
        __ CallCodeObject(reg, tag);
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
    case kArchCallBuiltinPointer: {
      DCHECK(!instr->InputAt(0)->IsImmediate());
      Register builtin_index = i.InputRegister(0);
      Register target =
          instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister)
              ? kJavaScriptCallCodeStartRegister
              : builtin_index;
      __ CallBuiltinByIndex(builtin_index, target);
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
#if V8_ENABLE_WEBASSEMBLY
    case kArchCallWasmFunction:
    case kArchCallWasmFunctionIndirect: {
      if (instr->InputAt(0)->IsImmediate()) {
        DCHECK_EQ(arch_opcode, kArchCallWasmFunction);
        Constant constant = i.ToConstant(instr->InputAt(0));
        Address wasm_code = static_cast<Address>(constant.ToInt64());
        __ Call(wasm_code, constant.rmode());
      } else if (arch_opcode == kArchCallWasmFunctionIndirect) {
        __ CallWasmCodePointer(
            i.InputRegister(0),
            i.InputInt64(instr->WasmSignatureHashInputIndex()),
            CallJumpMode::kCall, WasmSignatureMismatchLabel());
      } else {
        __ Call(i.InputRegister(0));
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
    case kArchTailCallWasm:
    case kArchTailCallWasmIndirect: {
      if (instr->InputAt(0)->IsImmediate()) {
        DCHECK_EQ(arch_opcode, kArchTailCallWasm);
        Constant constant = i.ToConstant(instr->InputAt(0));
        Address wasm_code = static_cast<Address>(constant.ToInt64());
        __ Jump(wasm_code, constant.rmode());
      } else {
        Register target = i.InputRegister(0);
        UseScratchRegisterScope temps(masm());
        temps.Exclude(x17);
        __ Mov(x17, target);
        if (arch_opcode == kArchTailCallWasmIndirect) {
          __ CallWasmCodePointer(
              x17, i.InputInt64(instr->WasmSignatureHashInputIndex()),
              CallJumpMode::kTailCall, WasmSignatureMismatchLabel());
        } else {
          __ Jump(x17);
        }
      }
      unwinding_info_writer_.MarkBlockWillExit();
      frame_access_state()->ClearSPDelta();
      frame_access_state()->SetFrameAccessToDefault();
      break;
    }

#endif  // V8_ENABLE_WEBASSEMBLY
    case kArchTailCallCodeObject: {
      CodeEntrypointTag tag =
          i.InputCodeEntrypointTag(instr->CodeEnrypointTagInputIndex());
      if (instr->InputAt(0)->IsImmediate()) {
        Handle<Code> code = i.InputCode(0);
        // TODO(ishell, http://crbug.com/435630464): move this check to
        // MacroAssembler::Jump().
        SBXCHECK_EQ(code->entrypoint_tag(), tag);
        __ Jump(code, RelocInfo::CODE_TARGET);
      } else {
        Register reg = i.InputRegister(0);
        DCHECK_IMPLIES(
            instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister),
            reg == kJavaScriptCallCodeStartRegister);
        __ JumpCodeObject(reg, tag);
      }
      unwinding_info_writer_.MarkBlockWillExit();
      frame_access_state()->ClearSPDelta();
      frame_access_state()->SetFrameAccessToDefault();
      break;
    }
    case kArchTailCallAddress: {
      CHECK(!instr->InputAt(0)->IsImmediate());
      Register reg = i.InputRegister(0);
      DCHECK_IMPLIES(
          instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister),
          reg == kJavaScriptCallCodeStartRegister);
      UseScratchRegisterScope temps(masm());
      temps.Exclude(x17);
      __ Mov(x17, reg);
      __ Jump(x17);
      unwinding_info_writer_.MarkBlockWillExit();
      frame_access_state()->ClearSPDelta();
      frame_access_state()->SetFrameAccessToDefault();
      break;
    }
    case kArchCallJSFunction: {
      uint32_t expected_parameter_count =
          i.InputUint32(instr->JSCallExpectedParameterCountInputIndex());
      if (HasImmediateInput(instr, 0)) {
        Handle<HeapObject> constant =
            i.ToConstant(instr->InputAt(0)).ToHeapObject();
        __ Mov(kJavaScriptCallTargetRegister, constant);
        if (Handle<JSFunction> function; TryCast(constant, &function)) {
          if (function->shared()->HasBuiltinId()) {
            Builtin builtin = function->shared()->builtin_id();
            // Defer signature mismatch abort to run-time as optimized
            // unreachable calls can have mismatched signatures.
            if (Builtins::IsCompatibleJSBuiltin(builtin,
                                                expected_parameter_count)) {
              __ CallBuiltin(builtin);
            } else {
              __ Abort(AbortReason::kJSSignatureMismatch);
            }
          } else {
            JSDispatchHandle dispatch_handle = function->dispatch_handle();
            size_t expected = isolate()->js_dispatch_table().GetParameterCount(
                dispatch_handle);
            // Defer signature mismatch abort to run-time as optimized
            // unreachable calls can have mismatched signatures.
            if (expected_parameter_count == expected) {
              __ RecordJSDispatchHandle(dispatch_handle, expected);
              __ CallJSDispatchEntry(dispatch_handle, expected);
            } else {
              __ Abort(AbortReason::kJSSignatureMismatch);
            }
          }
        } else {
          __ CallJSFunction(kJavaScriptCallTargetRegister,
                            expected_parameter_count);
        }
      } else {
        Register func = i.InputRegister(0);
        if (v8_flags.debug_code) {
          // Check the function's context matches the context argument.
          UseScratchRegisterScope scope(masm());
          Register temp = scope.AcquireX();
          __ LoadTaggedField(
              temp, FieldMemOperand(func, offsetof(JSFunction, context_)));
          __ cmp(cp, temp);
          __ Assert(eq, AbortReason::kWrongFunctionContext);
        }
        __ CallJSFunction(func, expected_parameter_count);
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
    case kArchPrepareCallCFunction:
      // We don't need kArchPrepareCallCFunction on arm64 as the instruction
      // selector has already performed a Claim to reserve space on the stack.
      // Frame alignment is always 16 bytes, and the stack pointer is already
      // 16-byte aligned, therefore we do not need to align the stack pointer
      // by an unknown value, and it is safe to continue accessing the frame
      // via the stack pointer.
      UNREACHABLE();
    case kArchSaveCallerRegisters: {
      fp_mode_ =
          static_cast<SaveFPRegsMode>(MiscField::decode(instr->opcode()));
      DCHECK(fp_mode_ == SaveFPRegsMode::kIgnore ||
             fp_mode_ == SaveFPRegsMode::kSave);
      // kReturnRegister0 should have been saved before entering the stub.
      int bytes = __ PushCallerSaved(fp_mode_, kReturnRegister0);
      DCHECK(IsAligned(bytes, kSystemPointerSize));
      DCHECK_EQ(0, frame_access_state()->sp_delta());
      frame_access_state()->IncreaseSPDelta(bytes / kSystemPointerSize);
      DCHECK(!caller_registers_saved_);
      caller_registers_saved_ = true;
      break;
    }
    case kArchRestoreCallerRegisters: {
      DCHECK(fp_mode_ ==
             static_cast<SaveFPRegsMode>(MiscField::decode(instr->opcode())));
      DCHECK(fp_mode_ == SaveFPRegsMode::kIgnore ||
             fp_mode_ == SaveFPRegsMode::kSave);
      // Don't overwrite the returned value.
      int bytes = __ PopCallerSaved(fp_mode_, kReturnRegister0);
      frame_access_state()->IncreaseSPDelta(-(bytes / kSystemPointerSize));
      DCHECK_EQ(0, frame_access_state()->sp_delta());
      DCHECK(caller_registers_saved_);
      caller_registers_saved_ = false;
      break;
    }
    case kArchPrepareTailCall:
      AssemblePrepareTailCall();
      break;
    case kArchCallCFunction: {
      uint32_t param_counts = i.InputUint32(instr->InputCount() - 1);
      int const num_gp_parameters = ParamField::decode(param_counts);
      int const num_fp_parameters = FPParamField::decode(param_counts);
      Label return_location;
      SetIsolateDataSlots set_isolate_data_slots = SetIsolateDataSlots::kYes;
#if V8_ENABLE_WEBASSEMBLY
      if (linkage()->GetIncomingDescriptor()->IsWasmCapiFunction()) {
        // Put the return address in a stack slot.
        __ StoreReturnAddressInWasmExitFrame(&return_location);
        set_isolate_data_slots = SetIsolateDataSlots::kNo;
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      int pc_offset;
      if (instr->InputAt(0)->IsImmediate()) {
        ExternalReference ref = i.InputExternalReference(0);
        pc_offset = __ CallCFunction(ref, num_gp_parameters, num_fp_parameters,
                                     set_isolate_data_slots, &return_location);
      } else {
        Register func = i.InputRegister(0);
        pc_offset = __ CallCFunction(func, num_gp_parameters, num_fp_parameters,
                                     set_isolate_data_slots, &return_location);
      }
      RecordSafepoint(instr, pc_offset);

      if (instr->HasCallDescriptorFlag(CallDescriptor::kHasExceptionHandler)) {
        handlers_.push_back({nullptr, pc_offset});
      }
      if (instr->HasCallDescriptorFlag(CallDescriptor::kNeedsFrameState)) {
        RecordDeoptInfo(instr, pc_offset);
      }

      frame_access_state()->SetFrameAccessToDefault();
      // Ideally, we should decrement SP delta to match the change of stack
      // pointer in CallCFunction. However, for certain architectures (e.g.
      // ARM), there may be more strict alignment requirement, causing old SP
      // to be saved on the stack. In those cases, we can not calculate the SP
      // delta statically.
      frame_access_state()->ClearSPDelta();
      if (caller_registers_saved_) {
        // Need to re-sync SP delta introduced in kArchSaveCallerRegisters.
        // Here, we assume the sequence to be:
        //   kArchSaveCallerRegisters;
        //   kArchCallCFunction;
        //   kArchRestoreCallerRegisters;
        int bytes =
            __ RequiredStackSizeForCallerSaved(fp_mode_, kReturnRegister0);
        frame_access_state()->IncreaseSPDelta(bytes / kSystemPointerSize);
      }
      break;
    }
    case kArchJmp:
      AssembleArchJump(i.InputRpo(0));
      break;
    case kArchTableSwitch:
      AssembleArchTableSwitch(instr);
      break;
    case kArchBinarySearchSwitch:
      AssembleArchBinarySearchSwitch(instr);
      break;
    case kArchAbortCSADcheck:
      DCHECK_EQ(i.InputRegister(0), x1);
      {
        // We don't actually want to generate a pile of code for this, so just
        // claim there is a stack frame, without generating one.
        FrameScope scope(masm(), StackFrame::NO_FRAME_TYPE);
        __ CallBuiltin(Builtin::kAbortCSADcheck);
      }
      __ Debug("kArchAbortCSADcheck", 0, BREAK);
      unwinding_info_writer_.MarkBlockWillExit();
      break;
    case kArchDebugBreak:
      __ DebugBreak();
      break;
    case kArchComment:
      __ RecordComment(reinterpret_cast<const char*>(i.InputInt64(0)));
      break;
    case kArchNop:
      // don't emit code for nops.
      break;
    case kArchPause:
      __ Isb();
      break;
    case kArchDeoptimize: {
      DeoptimizationExit* exit =
          BuildTranslation(instr, -1, 0, 0, OutputFrameStateCombine::Ignore());
      __ B(exit->label());
      break;
    }
#if V8_ENABLE_WEBASSEMBLY
    case kArchTrap:
      __ B(zone()->New<WasmOutOfLineTrap>(this, instr)->entry());
      break;
#endif  // V8_ENABLE_WEBASSEMBLY
    case kArchRet:
      AssembleReturn(instr->InputAt(0));
      break;
    case kArchFramePointer:
      __ mov(i.OutputRegister(), fp);
      break;
    case kArchParentFramePointer:
      if (frame_access_state()->has_frame()) {
        __ ldr(i.OutputRegister(), MemOperand(fp, 0));
      } else {
        __ mov(i.OutputRegister(), fp);
      }
      break;
    case kArchRootPointer:
      __ mov(i.OutputRegister(), kRootRegister);
      break;
#if V8_ENABLE_WEBASSEMBLY
    case kArchStackPointer:
      // The register allocator expects an allocatable register for the output,
      // we cannot use sp directly.
      __ mov(i.OutputRegister(), sp);
      break;
    case kArchSetStackPointer: {
      DCHECK(instr->InputAt(0)->IsRegister());
      if (masm()->options().enable_simulator_code) {
        __ RecordComment("-- Set simulator stack limit --");
        DCHECK(__ TmpList()->IncludesAliasOf(kSimulatorHltArgument));
        __ LoadStackLimit(kSimulatorHltArgument,
                          StackLimitKind::kRealStackLimit);
        __ hlt(kImmExceptionIsSwitchStackLimit);
      }
      __ Mov(sp, i.InputRegister(0));
      break;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    case kArchStackPointerGreaterThan: {
      // Potentially apply an offset to the current stack pointer before the
      // comparison to consider the size difference of an optimized frame versus
      // the contained unoptimized frames.

      Register lhs_register = sp;
      uint32_t offset;
      const bool has_offset = ShouldApplyOffsetToStackCheck(instr, &offset);

      if (has_offset) {
        lhs_register = i.TempRegister(0);
        __ Subs(lhs_register, sp, offset);
      }

      constexpr size_t kValueIndex = 0;
      DCHECK(instr->InputAt(kValueIndex)->IsRegister());
      if (has_offset) {
        __ Ccmp(lhs_register, i.InputRegister(kValueIndex), NoFlag, hs);
      } else {
        __ Cmp(lhs_register, i.InputRegister(kValueIndex));
      }
      break;
    }
    case kArchStackCheckOffset:
      __ Move(i.OutputRegister(), Smi::FromInt(GetStackCheckOffset()));
      break;
    case kArchTruncateDoubleToI: {
      Register result = i.OutputRegister();
      DoubleRegister input = i.InputDoubleRegister(0);
      if (CpuFeatures::IsSupported(JSCVT)) {
        __ Fjcvtzs(result.W(), input);
        break;
      }
      auto ool = zone()->New<OutOfLineTruncateDoubleToI>(
          this, result, input, DetermineStubCallMode());
      // The low 32 bits of the int64 conversion are the ToInt32 result unless
      // the conversion saturated. Fcvtzs saturates to INT64_MIN or INT64_MAX,
      // the top two bits of which differ, so doubling the result overflows.
      // This also sends other values outside [-2^62, 2^62) to the builtin,
      // which handles every input.
      __ Fcvtzs(result.X(), input);
      __ Cmn(result.X(), result.X());
      __ B(vs, ool->entry());
      __ Uxtw(result.W(), result.W());
      __ Bind(ool->exit());
      break;
    }
    case kArchStoreWithWriteBarrier: {
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Operand offset(0);
      if (addressing_mode == kMode_MRI) {
        offset = Operand(i.InputInt64(1));
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        offset = Operand(i.InputRegister(1));
      }
      Register value = i.InputRegister(2);

      if (v8_flags.debug_code) {
        // Checking that |value| is not a cleared weakref: our write barrier
        // does not support that for now.
        __ cmp(value, Operand(kClearedWeakHeapObjectLower32));
        __ Check(ne, AbortReason::kOperandIsCleared);
      }

      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode(),
          &unwinding_info_writer_);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ StoreTaggedField(value, MemOperand(object, offset));
      if (mode > RecordWriteMode::kValueIsTrustedPointer) {
        __ JumpIfSmi(value, ool->exit());
      }
      if (mode == RecordWriteMode::kValueIsMap) {
        // Maps are never allocated in the young generation, so storing a map
        // never requires the generational barrier. The barrier is thus only
        // needed while marking. Checking the marking flag instead of the page
        // flags of the host object avoids jumping to the out-of-line code for
        // each map store into an old object.
        __ JumpIfMarking(ool->entry());
      } else {
        __ CheckPageFlag(object,
                         MemoryChunk::kPointersFromHereAreInterestingMask, ne,
                         ool->entry());
      }
      __ Bind(ool->exit());
      break;
    }
    case kArchStoreSkippedWriteBarrier: {
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Operand offset(0);
      if (addressing_mode == kMode_MRI) {
        offset = Operand(i.InputInt64(1));
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        offset = Operand(i.InputRegister(1));
      }
      Register value = i.InputRegister(2);

      if (v8_flags.debug_code) {
        // Checking that |value| is not a cleared weakref: our write barrier
        // does not support that for now.
        __ cmp(value, Operand(kClearedWeakHeapObjectLower32));
        __ Check(ne, AbortReason::kOperandIsCleared);
      }

      DCHECK(v8_flags.verify_write_barriers);
      if (CheckSmiField::decode(instr->opcode())) {
        Condition is_smi = __ CheckSmi(value);
        __ Check(is_smi, AbortReason::kTaggedSignedNotSmi);
      } else {
        Register scratch = i.TempRegister(0);
        auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(
            this, object, value, scratch, &unwinding_info_writer_);
        __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
        __ JumpIfNotSmi(value, ool->entry());
        __ bind(ool->exit());
      }

      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ StoreTaggedField(value, MemOperand(object, offset));
      break;
    }
    case kArchAtomicStoreWithWriteBarrier: {
      DCHECK_EQ(AddressingModeField::decode(instr->opcode()), kMode_MRR);
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      Register object = i.InputRegister(0);
      Register offset = i.InputRegister(1);
      Register value = i.InputRegister(2);
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode(),
          &unwinding_info_writer_);
      Register temp = i.TempRegister(0);
      __ Add(temp, object, offset);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      if (COMPRESS_POINTERS_BOOL) {
        __ Stlr(value.W(), temp);
      } else {
        __ Stlr(value, temp);
      }
      // Skip the write barrier if the value is a Smi. However, this is only
      // valid if the value isn't an indirect pointer. Otherwise the value will
      // be a pointer table index, which will always look like a Smi (but
      // actually reference a pointer in the pointer table).
      if (mode > RecordWriteMode::kValueIsTrustedPointer) {
        __ JumpIfSmi(value, ool->exit());
      }
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ Bind(ool->exit());
      break;
    }
    case kArchAtomicStoreSkippedWriteBarrier: {
      DCHECK_EQ(AddressingModeField::decode(instr->opcode()), kMode_MRR);
      Register object = i.InputRegister(0);
      Register offset = i.InputRegister(1);
      Register value = i.InputRegister(2);
      Register temp = i.TempRegister(0);
      __ Add(temp, object, offset);

      DCHECK(v8_flags.verify_write_barriers);
      if (CheckSmiField::decode(instr->opcode())) {
        Condition is_smi = __ CheckSmi(value);
        __ Check(is_smi, AbortReason::kTaggedSignedNotSmi);
      } else {
        Register scratch = i.TempRegister(1);
        auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(
            this, object, value, scratch, &unwinding_info_writer_);
        __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
        __ JumpIfNotSmi(value, ool->entry());
        __ bind(ool->exit());
      }

      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      if (COMPRESS_POINTERS_BOOL) {
        __ Stlr(value.W(), temp);
      } else {
        __ Stlr(value, temp);
      }
      break;
    }
    case kArchStoreTrustedWithWriteBarrier: {
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      DCHECK_EQ(mode, RecordWriteMode::kValueIsTrustedPointer);
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Operand offset(0);
      if (addressing_mode == kMode_MRI) {
        offset = Operand(i.InputInt64(1));
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        offset = Operand(i.InputRegister(1));
      }
      Register value = i.InputRegister(2);
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));

      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode(),
          &unwinding_info_writer_, tag);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ StoreTrustedPointerField(value, MemOperand(object, offset));
      __ JumpIfMarking(ool->entry());
      __ Bind(ool->exit());
      break;
    }
    case kArchStoreTrustedSkippedWriteBarrier: {
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Operand offset(0);
      if (addressing_mode == kMode_MRI) {
        offset = Operand(i.InputInt64(1));
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        offset = Operand(i.InputRegister(1));
      }
      Register value = i.InputRegister(2);

#if DEBUG
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));
#endif  // DEBUG

      DCHECK(v8_flags.verify_write_barriers);
      auto ool = zone()->New<OutOfLineVerifySkippedTrustedWriteBarrier>(
          this, object, value, &unwinding_info_writer_);
      __ jmp(ool->entry());
      __ bind(ool->exit());

      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ StoreTrustedPointerField(value, MemOperand(object, offset));
      break;
    }
    case kArchStackSlot: {
      FrameOffset offset =
          frame_access_state()->GetFrameOffset(i.InputInt32(0));
      Register base = offset.from_stack_pointer() ? sp : fp;
      __ Add(i.OutputRegister(0), base, Operand(offset.offset()));
      break;
    }
    case kIeee754Float64Acos:
      ASSEMBLE_IEEE754_UNOP(acos);
      break;
    case kIeee754Float64Acosh:
      ASSEMBLE_IEEE754_UNOP(acosh);
      break;
    case kIeee754Float64Asin:
      ASSEMBLE_IEEE754_UNOP(asin);
      break;
    case kIeee754Float64Asinh:
      ASSEMBLE_IEEE754_UNOP(asinh);
      break;
    case kIeee754Float64Atan:
      ASSEMBLE_IEEE754_UNOP(atan);
      break;
    case kIeee754Float64Atanh:
      ASSEMBLE_IEEE754_UNOP(atanh);
      break;
    case kIeee754Float64Atan2:
      ASSEMBLE_IEEE754_BINOP(atan2);
      break;
    case kIeee754Float64Cos:
      ASSEMBLE_IEEE754_UNOP(cos);
      break;
    case kIeee754Float64Cosh:
      ASSEMBLE_IEEE754_UNOP(cosh);
      break;
    case kIeee754Float64Cbrt:
      ASSEMBLE_IEEE754_UNOP(cbrt);
      break;
    case kIeee754Float64Exp:
      ASSEMBLE_IEEE754_UNOP(exp);
      break;
    case kIeee754Float64Expm1:
      ASSEMBLE_IEEE754_UNOP(expm1);
      break;
    case kIeee754Float64Log:
      ASSEMBLE_IEEE754_UNOP(log);
      break;
    case kIeee754Float64Log1p:
      ASSEMBLE_IEEE754_UNOP(log1p);
      break;
    case kIeee754Float64Log2:
      ASSEMBLE_IEEE754_UNOP(log2);
      break;
    case kIeee754Float64Log10:
      ASSEMBLE_IEEE754_UNOP(log10);
      break;
    case kIeee754Float64Pow:
      ASSEMBLE_IEEE754_BINOP(pow);
      break;
    case kIeee754Float64Sin:
      ASSEMBLE_IEEE754_UNOP(sin);
      break;
    case kIeee754Float64Sinh:
      ASSEMBLE_IEEE754_UNOP(sinh);
      break;
    case kIeee754Float64Tan:
      ASSEMBLE_IEEE754_UNOP(tan);
      break;
    case kIeee754Float64Tanh:
      ASSEMBLE_IEEE754_UNOP(tanh);
      break;
    case kArm64Float16RoundDown:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintm, instr, i, kFormatH,
                       kFormat8H);
      break;
    case kArm64Float32RoundDown:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintm, instr, i, kFormatS,
                       kFormat4S);
      break;
    case kArm64Float64RoundDown:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintm, instr, i, kFormatD,
                       kFormat2D);
      break;
    case kArm64Float16RoundUp:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintp, instr, i, kFormatH,
                       kFormat8H);
      break;
    case kArm64Float32RoundUp:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintp, instr, i, kFormatS,
                       kFormat4S);
      break;
    case kArm64Float64RoundUp:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintp, instr, i, kFormatD,
                       kFormat2D);
      break;
    case kArm64Float64RoundTiesAway:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frinta, instr, i, kFormatD,
                       kFormat2D);
      break;
    case kArm64Float16RoundTruncate:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintz, instr, i, kFormatH,
                       kFormat8H);
      break;
    case kArm64Float32RoundTruncate:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintz, instr, i, kFormatS,
                       kFormat4S);
      break;
    case kArm64Float64RoundTruncate:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintz, instr, i, kFormatD,
                       kFormat2D);
      break;
    case kArm64Float16RoundTiesEven:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintn, instr, i, kFormatH,
                       kFormat8H);
      break;
    case kArm64Float32RoundTiesEven:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintn, instr, i, kFormatS,
                       kFormat4S);
      break;
    case kArm64Float64RoundTiesEven:
      EmitFpOrNeonUnop(masm(), &MacroAssembler::Frintn, instr, i, kFormatD,
                       kFormat2D);
      break;
    case kArm64Add:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        __ Adds(i.OutputRegister(), i.InputOrZeroRegister64(0),
                i.InputOperand2_64(1));
      } else {
        __ Add(i.OutputRegister(), i.InputOrZeroRegister64(0),
               i.InputOperand2_64(1));
      }
      break;
    case kArm64Add32:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        __ Adds(i.OutputRegister32(), i.InputOrZeroRegister32(0),
                i.InputOperand2_32(1));
      } else {
        __ Add(i.OutputRegister32(), i.InputOrZeroRegister32(0),
               i.InputOperand2_32(1));
      }
      break;
    case kArm64Add64_3: {
      Register low_out = i.OutputRegister(0);
      bool use_out_high = instr->OutputCount() > 1;
      if (use_out_high) {
        Register high_out = i.OutputRegister(1);
        __ Adds(low_out, i.InputRegister(0), i.InputOperand2_64(1));
        __ Cset(high_out, hs);
        __ Adds(low_out, low_out, i.InputOperand64(2));
        __ Cinc(high_out, high_out, hs);
      } else {
        __ Add(low_out, i.InputRegister(0), i.InputOperand2_64(1));
        __ Add(low_out, low_out, i.InputOperand64(2));
      }
      break;
    }
    case kArm64Add128: {
      Register low_out = i.OutputRegister(0);
      Register high_out = i.OutputRegister(1);
      Operand b_low = i.InputOperand2_64(1);
      __ Adds(low_out, i.InputRegister(0), b_low);
      __ Adc(high_out, i.InputRegister(2), i.InputRegister(3));
      break;
    }
    case kArm64Sub128: {
      Register low_out = i.OutputRegister(0);
      Register high_out = i.OutputRegister(1);
      Operand b_low = i.InputOperand2_64(1);
      __ Subs(low_out, i.InputRegister(0), b_low);
      __ Sbc(high_out, i.InputRegister(2), i.InputRegister(3));
      break;
    }
    case kArm64And:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        // The ands instruction only sets N and Z, so only the following
        // conditions make sense.
        DCHECK(FlagsConditionField::decode(opcode) == kEqual ||
               FlagsConditionField::decode(opcode) == kNotEqual ||
               FlagsConditionField::decode(opcode) == kPositiveOrZero ||
               FlagsConditionField::decode(opcode) == kNegative);
        __ Ands(i.OutputRegister(), i.InputOrZeroRegister64(0),
                i.InputOperand2_64(1));
      } else {
        __ And(i.OutputRegister(), i.InputOrZeroRegister64(0),
               i.InputOperand2_64(1));
      }
      break;
    case kArm64And32:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        // The ands instruction only sets N and Z, so only the following
        // conditions make sense.
        DCHECK(FlagsConditionField::decode(opcode) == kEqual ||
               FlagsConditionField::decode(opcode) == kNotEqual ||
               FlagsConditionField::decode(opcode) == kPositiveOrZero ||
               FlagsConditionField::decode(opcode) == kNegative);
        __ Ands(i.OutputRegister32(), i.InputOrZeroRegister32(0),
                i.InputOperand2_32(1));
      } else {
        __ And(i.OutputRegister32(), i.InputOrZeroRegister32(0),
               i.InputOperand2_32(1));
      }
      break;
    case kArm64Bic:
      __ Bic(i.OutputRegister(), i.InputOrZeroRegister64(0),
             i.InputOperand2_64(1));
      break;
    case kArm64Bic32:
      __ Bic(i.OutputRegister32(), i.InputOrZeroRegister32(0),
             i.InputOperand2_32(1));
      break;
    case kArm64Mul:
      __ Mul(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Smulh:
      __ Smulh(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Umulh:
      __ Umulh(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Mul32:
      __ Mul(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1));
      break;
#if V8_ENABLE_WEBASSEMBLY
    case kArm64Bcax: {
      DCHECK(CpuFeatures::IsSupported(SHA3));
      CpuFeatureScope scope(masm(), SHA3);
      __ Bcax(
          i.OutputSimd128Register().V16B(), i.InputSimd128Register(0).V16B(),
          i.InputSimd128Register(1).V16B(), i.InputSimd128Register(2).V16B());
      break;
    }
    case kArm64Eor3: {
      DCHECK(CpuFeatures::IsSupported(SHA3));
      CpuFeatureScope scope(masm(), SHA3);
      __ Eor3(
          i.OutputSimd128Register().V16B(), i.InputSimd128Register(0).V16B(),
          i.InputSimd128Register(1).V16B(), i.InputSimd128Register(2).V16B());
      break;
    }
    case kArm64Xar: {
      DCHECK(CpuFeatures::IsSupported(SHA3));
      CpuFeatureScope scope(masm(), SHA3);
      if (instr->InputAt(1)->IsImmediate() && i.InputInt32(1) == 0) {
        // Use the pre-assigned fp_zero register for a rotate.
        __ Xar(i.OutputSimd128Register().V2D(), i.InputSimd128Register(0).V2D(),
               fp_zero.V2D(), i.InputInt6(2));
      } else {
        __ Xar(i.OutputSimd128Register().V2D(), i.InputSimd128Register(0).V2D(),
               i.InputSimd128Register(1).V2D(), i.InputInt6(2));
      }
      break;
    }
    case kArm64Sadalp: {
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Sadalp(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(1).Format(src_f));
      break;
    }
    case kArm64Saddlp: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Saddlp(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(0).Format(src_f));
      break;
    }
    case kArm64Uadalp: {
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Uadalp(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(1).Format(src_f));
      break;
    }
    case kArm64Uaddlp: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Uaddlp(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(0).Format(src_f));
      break;
    }
    case kArm64ISplat: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      Register src = LaneSizeBits(LaneSizeField::decode(opcode)) == 64
                         ? i.InputRegister64(0)
                         : i.InputRegister32(0);
      __ Dup(i.OutputSimd128Register().Format(f), src);
      break;
    }
    case kArm64FSplat: {
      VectorFormat src_f =
          ScalarFormatFromLaneSize(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat dst_f = VectorFormatFillQ(src_f);
      if (src_f == kFormatH) {
        __ Fcvt(i.OutputFloat32Register(0).H(), i.InputFloat32Register(0));
        __ Dup(i.OutputSimd128Register().Format(dst_f),
               i.OutputSimd128Register().Format(src_f), 0);
      } else {
        __ Dup(i.OutputSimd128Register().Format(dst_f),
               i.InputSimd128Register(0).Format(src_f), 0);
      }
      break;
    }
    case kArm64Smlal: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidth(dst_f);
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ Smlal(i.OutputSimd128Register().Format(dst_f),
               i.InputSimd128Register(1).Format(src_f),
               i.InputSimd128Register(2).Format(src_f));
      break;
    }
    case kArm64Smlal2: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ Smlal2(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(1).Format(src_f),
                i.InputSimd128Register(2).Format(src_f));
      break;
    }
    case kArm64Umlal: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidth(dst_f);
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ Umlal(i.OutputSimd128Register().Format(dst_f),
               i.InputSimd128Register(1).Format(src_f),
               i.InputSimd128Register(2).Format(src_f));
      break;
    }
    case kArm64Umlal2: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ Umlal2(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(1).Format(src_f),
                i.InputSimd128Register(2).Format(src_f));
      break;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    case kArm64Smull: {
      if (instr->InputAt(0)->IsRegister()) {
        __ Smull(i.OutputRegister(), i.InputRegister32(0),
                 i.InputRegister32(1));
      } else {
        DCHECK(instr->InputAt(0)->IsSimd128Register());
        VectorFormat dst_f =
            VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
        VectorFormat src_f = VectorFormatHalfWidth(dst_f);
        __ Smull(i.OutputSimd128Register().Format(dst_f),
                 i.InputSimd128Register(0).Format(src_f),
                 i.InputSimd128Register(1).Format(src_f));
      }
      break;
    }
    case kArm64Smull2: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Smull2(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(0).Format(src_f),
                i.InputSimd128Register(1).Format(src_f));
      break;
    }
    case kArm64Umull: {
      if (instr->InputAt(0)->IsRegister()) {
        __ Umull(i.OutputRegister(), i.InputRegister32(0),
                 i.InputRegister32(1));
      } else {
        DCHECK(instr->InputAt(0)->IsSimd128Register());
        VectorFormat dst_f =
            VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
        VectorFormat src_f = VectorFormatHalfWidth(dst_f);
        __ Umull(i.OutputSimd128Register().Format(dst_f),
                 i.InputSimd128Register(0).Format(src_f),
                 i.InputSimd128Register(1).Format(src_f));
      }
      break;
    }
    case kArm64Umull2: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatHalfWidthDoubleLanes(dst_f);
      __ Umull2(i.OutputSimd128Register().Format(dst_f),
                i.InputSimd128Register(0).Format(src_f),
                i.InputSimd128Register(1).Format(src_f));
      break;
    }
    case kArm64Madd:
      __ Madd(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1),
              i.InputRegister(2));
      break;
    case kArm64Madd32:
      __ Madd(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1),
              i.InputRegister32(2));
      break;
    case kArm64Msub:
      __ Msub(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1),
              i.InputRegister(2));
      break;
    case kArm64Msub32:
      __ Msub(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1),
              i.InputRegister32(2));
      break;
    case kArm64Mneg:
      __ Mneg(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Mneg32:
      __ Mneg(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1));
      break;
    case kArm64Idiv:
      __ Sdiv(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Idiv32:
      __ Sdiv(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1));
      break;
    case kArm64Udiv:
      __ Udiv(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kArm64Udiv32:
      __ Udiv(i.OutputRegister32(), i.InputRegister32(0), i.InputRegister32(1));
      break;
    case kArm64Imod: {
      UseScratchRegisterScope scope(masm());
      Register temp = scope.AcquireX();
      __ Sdiv(temp, i.InputRegister(0), i.InputRegister(1));
      __ Msub(i.OutputRegister(), temp, i.InputRegister(1), i.InputRegister(0));
      break;
    }
    case kArm64Imod32: {
      UseScratchRegisterScope scope(masm());
      Register temp = scope.AcquireW();
      __ Sdiv(temp, i.InputRegister32(0), i.InputRegister32(1));
      __ Msub(i.OutputRegister32(), temp, i.InputRegister32(1),
              i.InputRegister32(0));
      break;
    }
    case kArm64Umod: {
      UseScratchRegisterScope scope(masm());
      Register temp = scope.AcquireX();
      __ Udiv(temp, i.InputRegister(0), i.InputRegister(1));
      __ Msub(i.OutputRegister(), temp, i.InputRegister(1), i.InputRegister(0));
      break;
    }
    case kArm64Umod32: {
      UseScratchRegisterScope scope(masm());
      Register temp = scope.AcquireW();
      __ Udiv(temp, i.InputRegister32(0), i.InputRegister32(1));
      __ Msub(i.OutputRegister32(), temp, i.InputRegister32(1),
              i.InputRegister32(0));
      break;
    }
    case kArm64Not:
      __ Mvn(i.OutputRegister(), i.InputOperand(0));
      break;
    case kArm64Not32:
      __ Mvn(i.OutputRegister32(), i.InputOperand32(0));
      break;
    case kArm64Or:
      __ Orr(i.OutputRegister(), i.InputOrZeroRegister64(0),
             i.InputOperand2_64(1));
      break;
    case kArm64Or32:
      __ Orr(i.OutputRegister32(), i.InputOrZeroRegister32(0),
             i.InputOperand2_32(1));
      break;
    case kArm64Orn:
      __ Orn(i.OutputRegister(), i.InputOrZeroRegister64(0),
             i.InputOperand2_64(1));
      break;
    case kArm64Orn32:
      __ Orn(i.OutputRegister32(), i.InputOrZeroRegister32(0),
             i.InputOperand2_32(1));
      break;
    case kArm64Eor:
      __ Eor(i.OutputRegister(), i.InputOrZeroRegister64(0),
             i.InputOperand2_64(1));
      break;
    case kArm64Eor32:
      __ Eor(i.OutputRegister32(), i.InputOrZeroRegister32(0),
             i.InputOperand2_32(1));
      break;
    case kArm64Eon:
      __ Eon(i.OutputRegister(), i.InputOrZeroRegister64(0),
             i.InputOperand2_64(1));
      break;
    case kArm64Eon32:
      __ Eon(i.OutputRegister32(), i.InputOrZeroRegister32(0),
             i.InputOperand2_32(1));
      break;
    case kArm64Sub:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        __ Subs(i.OutputRegister(), i.InputOrZeroRegister64(0),
                i.InputOperand2_64(1));
      } else {
        __ Sub(i.OutputRegister(), i.InputOrZeroRegister64(0),
               i.InputOperand2_64(1));
      }
      break;
    case kArm64Sub32:
      if (FlagsModeField::decode(opcode) != kFlags_none) {
        __ Subs(i.OutputRegister32(), i.InputOrZeroRegister32(0),
                i.InputOperand2_32(1));
      } else {
        __ Sub(i.OutputRegister32(), i.InputOrZeroRegister32(0),
               i.InputOperand2_32(1));
      }
      break;
    case kArm64Lsl:
      ASSEMBLE_SHIFT(Lsl, 64);
      break;
    case kArm64Lsl32:
      ASSEMBLE_SHIFT(Lsl, 32);
      break;
    case kArm64Lsr:
      ASSEMBLE_SHIFT(Lsr, 64);
      break;
    case kArm64Lsr32:
      ASSEMBLE_SHIFT(Lsr, 32);
      break;
    case kArm64Asr:
      ASSEMBLE_SHIFT(Asr, 64);
      break;
    case kArm64Asr32:
      ASSEMBLE_SHIFT(Asr, 32);
      break;
    case kArm64Ror:
      ASSEMBLE_SHIFT(Ror, 64);
      break;
    case kArm64Ror32:
      ASSEMBLE_SHIFT(Ror, 32);
      break;
    case kArm64Mov32:
      if (instr->InputAt(0)->IsRegister()) {
        __ Mov(i.OutputRegister32(), i.InputRegister32(0));
      } else {
        __ Ldr(i.OutputRegister32(), i.ToMemOperand(instr->InputAt(0), masm()));
      }
      break;
    case kArm64Sxtb32:
      __ Sxtb(i.OutputRegister32(), i.InputRegister32(0));
      break;
    case kArm64Sxth32:
      __ Sxth(i.OutputRegister32(), i.InputRegister32(0));
      break;
    case kArm64Sxtb:
      __ Sxtb(i.OutputRegister(), i.InputRegister32(0));
      break;
    case kArm64Sxth:
      __ Sxth(i.OutputRegister(), i.InputRegister32(0));
      break;
    case kArm64Sxtw:
      __ Sxtw(i.OutputRegister(), i.InputRegister32(0));
      break;
    case kArm64Sbfx:
      __ Sbfx(i.OutputRegister(), i.InputRegister(0), i.InputInt6(1),
              i.InputInt6(2));
      break;
    case kArm64Sbfx32:
      __ Sbfx(i.OutputRegister32(), i.InputRegister32(0), i.InputInt5(1),
              i.InputInt5(2));
      break;
    case kArm64Ubfx:
      __ Ubfx(i.OutputRegister(), i.InputRegister(0), i.InputInt6(1),
              i.InputInt32(2));
      break;
    case kArm64Ubfx32:
      __ Ubfx(i.OutputRegister32(), i.InputRegister32(0), i.InputInt5(1),
              i.InputInt32(2));
      break;
    case kArm64Ubfiz:
      __ Ubfiz(i.OutputRegister(), i.InputRegister(0), i.InputInt6(1),
               i.InputInt6(2));
      break;
    case kArm64Ubfiz32:
      __ Ubfiz(i.OutputRegister32(), i.InputRegister32(0), i.InputInt5(1),
               i.InputInt5(2));
      break;
    case kArm64Sbfiz:
      __ Sbfiz(i.OutputRegister(), i.InputRegister(0), i.InputInt6(1),
               i.InputInt6(2));
      break;
    case kArm64Bfi:
      __ Bfi(i.OutputRegister(), i.InputRegister(1), i.InputInt6(2),
             i.InputInt6(3));
      break;
    case kArm64TestAndBranch32:
    case kArm64TestAndBranch:
      // Pseudo instructions turned into tbz/tbnz in AssembleArchBranch.
      break;
    case kArm64CompareAndBranch32:
    case kArm64CompareAndBranch:
      // Pseudo instruction handled in AssembleArchBranch.
      break;
    case kArm64Claim: {
      int count = i.InputInt32(0);
      DCHECK_EQ(count % 2, 0);
      __ AssertSpAligned();
      if (count > 0) {
        __ Claim(count);
        frame_access_state()->IncreaseSPDelta(count);
      }
      break;
    }
    case kArm64ClaimPoke: {
      // Claim the stack space and store into its lowest slot.
      int count = i.InputInt32(1);
      DCHECK_EQ(count % 2, 0);
      __ AssertSpAligned();
      MemOperand operand(sp, -count * kSystemPointerSize, PreIndex);
      if (instr->InputAt(0)->IsSimd128Register()) {
        __ Str(i.InputSimd128Register(0), operand);
      } else if (instr->InputAt(0)->IsFPRegister()) {
        __ Str(i.InputFloat64Register(0), operand);
      } else {
        __ Str(i.InputOrZeroRegister64(0), operand);
      }
      frame_access_state()->IncreaseSPDelta(count);
      break;
    }
    case kArm64ClaimPokePair: {
      // Claim the stack space and store into its two lowest slots.
      int count = i.InputInt32(2);
      DCHECK_EQ(count % 2, 0);
      __ AssertSpAligned();
      MemOperand operand(sp, -count * kSystemPointerSize, PreIndex);
      if (instr->InputAt(0)->IsFPRegister()) {
        __ Stp(i.InputFloat64Register(1), i.InputFloat64Register(0), operand);
      } else {
        __ Stp(i.InputOrZeroRegister64(1), i.InputOrZeroRegister64(0),
               operand);
      }
      frame_access_state()->IncreaseSPDelta(count);
      break;
    }
    case kArm64Poke: {
      Operand operand(i.InputInt32(1) * kSystemPointerSize);
      if (instr->InputAt(0)->IsSimd128Register()) {
        __ Poke(i.InputSimd128Register(0), operand);
      } else if (instr->InputAt(0)->IsFPRegister()) {
        __ Poke(i.InputFloat64Register(0), operand);
      } else {
        __ Poke(i.InputOrZeroRegister64(0), operand);
      }
      break;
    }
    case kArm64PokePair: {
      int slot = i.InputInt32(2) - 1;
      if (instr->InputAt(0)->IsFPRegister()) {
        __ PokePair(i.InputFloat64Register(1), i.InputFloat64Register(0),
                    slot * kSystemPointerSize);
      } else {
        __ PokePair(i.InputOrZeroRegister64(1), i.InputOrZeroRegister64(0),
                    slot * kSystemPointerSize);
      }
      break;
    }
    case kArm64Peek: {
      int reverse_slot = i.InputInt32(0);
      int offset =
          FrameSlotToFPOffset(frame()->GetTotalFrameSlotCount() - reverse_slot);
      if (instr->OutputAt(0)->IsFPRegister()) {
        LocationOperand* op = LocationOperand::cast(instr->OutputAt(0));
        if (op->representation() == MachineRepresentation::kFloat64) {
          __ Ldr(i.OutputDoubleRegister(), MemOperand(fp, offset));
        } else if (op->representation() == MachineRepresentation::kFloat32) {
          __ Ldr(i.OutputFloatRegister(), MemOperand(fp, offset));
        } else {
          DCHECK_EQ(MachineRepresentation::kSimd128, op->representation());
          __ Ldr(i.OutputSimd128Register(), MemOperand(fp, offset));
        }
      } else {
        __ Ldr(i.OutputRegister(), MemOperand(fp, offset));
      }
      break;
    }
    case kArm64Clz:
      __ Clz(i.OutputRegister64(), i.InputRegister64(0));
      break;
    case kArm64Clz32:
      __ Clz(i.OutputRegister32(), i.InputRegister32(0));
      break;
    case kArm64Ctz: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Ctz(i.OutputRegister64(), i.InputRegister64(0));
      break;
    }
    case kArm64Ctz32: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Ctz(i.OutputRegister32(), i.InputRegister32(0));
      break;
    }
    case kArm64Rbit:
      __ Rbit(i.OutputRegister64(), i.InputRegister64(0));
      break;
    case kArm64Rbit32:
      __ Rbit(i.OutputRegister32(), i.InputRegister32(0));
      break;
    case kArm64Rev:
      __ Rev(i.OutputRegister64(), i.InputRegister64(0));
      break;
    case kArm64Rev32:
      __ Rev(i.OutputRegister32(), i.InputRegister32(0));
      break;
    case kArm64Smax32: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Smax(i.OutputRegister32(), i.InputRegister32(0), i.InputOperand32(1));
      break;
    }
    case kArm64Smax64: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Smax(i.OutputRegister64(), i.InputRegister64(0), i.InputOperand64(1));
      break;
    }
    case kArm64Smin32: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Smin(i.OutputRegister32(), i.InputRegister32(0), i.InputOperand32(1));
      break;
    }
    case kArm64Smin64: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Smin(i.OutputRegister64(), i.InputRegister64(0), i.InputOperand64(1));
      break;
    }
    case kArm64Umax32: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Umax(i.OutputRegister32(), i.InputRegister32(0), i.InputOperand32(1));
      break;
    }
    case kArm64Umax64: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Umax(i.OutputRegister64(), i.InputRegister64(0), i.InputOperand64(1));
      break;
    }
    case kArm64Umin32: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Umin(i.OutputRegister32(), i.InputRegister32(0), i.InputOperand32(1));
      break;
    }
    case kArm64Umin64: {
      DCHECK(CpuFeatures::IsSupported(CSSC));

      CpuFeatureScope scope(masm(), CSSC);

      __ Umin(i.OutputRegister64(), i.InputRegister64(0), i.InputOperand64(1));
      break;
    }
    case kArm64Cmp:
      __ Cmp(i.InputOrZeroRegister64(0), i.InputOperand2_64(1));
      break;
    case kArm64Cmp32:
      __ Cmp(i.InputOrZeroRegister32(0), i.InputOperand2_32(1));
      break;
    case kArm64Cmn:
      __ Cmn(i.InputOrZeroRegister64(0), i.InputOperand2_64(1));
      break;
    case kArm64Cmn32:
      __ Cmn(i.InputOrZeroRegister32(0), i.InputOperand2_32(1));
      break;
    case kArm64Cnt32: {
      __ PopcntHelper(i.OutputRegister32(), i.InputRegister32(0));
      break;
    }
    case kArm64Cnt64: {
      __ PopcntHelper(i.OutputRegister64(), i.InputRegister64(0));
      break;
    }
    case kArm64Cnt: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      __ Cnt(i.OutputSimd128Register().Format(f),
             i.InputSimd128Register(0).Format(f));
      break;
    }
    case kArm64Tst:
      __ Tst(i.InputOrZeroRegister64(0), i.InputOperand2_64(1));
      break;
    case kArm64Tst32:
      __ Tst(i.InputOrZeroRegister32(0), i.InputOperand2_32(1));
      break;
    case kArm64Float32Cmp:
      if (instr->InputAt(1)->IsFPRegister()) {
        __ Fcmp(i.InputFloat32OrFPZeroRegister(0), i.InputFloat32Register(1));
      } else {
        DCHECK(instr->InputAt(1)->IsImmediate());
        // 0.0 is the only immediate supported by fcmp instructions.
        DCHECK_EQ(0.0f, i.InputFloat32(1));
        __ Fcmp(i.InputFloat32Register(0), i.InputFloat32(1));
      }
      break;
    case kArm64Float32Add:
      __ Fadd(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    case kArm64Float32Sub:
      __ Fsub(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    case kArm64Float32Mul:
      __ Fmul(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    case kArm64Float32Div:
      __ Fdiv(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    case kArm64Float32Abs:
      __ Fabs(i.OutputFloat32Register(), i.InputFloat32Register(0));
      break;
    case kArm64Float32Abd:
      __ Fabd(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    case kArm64Float32Neg:
      __ Fneg(i.OutputFloat32Register(), i.InputFloat32Register(0));
      break;
    case kArm64Float32Sqrt:
      __ Fsqrt(i.OutputFloat32Register(), i.InputFloat32Register(0));
      break;
    case kArm64Float32Fnmul: {
      __ Fnmul(i.OutputFloat32Register(), i.InputFloat32Register(0),
               i.InputFloat32Register(1));
      break;
    }
    case kArm64Float32Move:
      __ Fmov(i.OutputFloat32Register(), i.InputFloat32Register(0));
      break;
    case kArm64Float32MoveU32:
      __ Fmov(i.OutputFloat32Register(), i.InputRegister32(0));
      break;
    case kArm64Float64Cmp:
      if (instr->InputAt(1)->IsFPRegister()) {
        __ Fcmp(i.InputFloat64OrFPZeroRegister(0), i.InputDoubleRegister(1));
      } else {
        DCHECK(instr->InputAt(1)->IsImmediate());
        // 0.0 is the only immediate supported by fcmp instructions.
        DCHECK_EQ(0.0, i.InputDouble(1));
        __ Fcmp(i.InputFloat64Register(0), i.InputDouble(1));
      }
      break;
    case kArm64Float64Add:
      __ Fadd(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    case kArm64Float64Sub:
      __ Fsub(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    case kArm64Float64Mul:
      __ Fmul(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    case kArm64Float64Div:
      __ Fdiv(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    case kArm64Float64Mod: {
      // TODO(marja): We can generate better code for constant inputs and for
      // inputs which are guaranteed to be integers.
      __ Float64Mod(d0, d0, d1);
      break;
    }
    case kArm64Float32Max: {
      __ Fmax(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    }
    case kArm64Float64Max: {
      __ Fmax(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    }
    case kArm64Float32Min: {
      __ Fmin(i.OutputFloat32Register(), i.InputFloat32Register(0),
              i.InputFloat32Register(1));
      break;
    }
    case kArm64Float64Min: {
      __ Fmin(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    }
    case kArm64Float64Abs:
      __ Fabs(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64Float64Abd:
      __ Fabd(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
              i.InputDoubleRegister(1));
      break;
    case kArm64Float64Neg:
      __ Fneg(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64Float64Sqrt:
      __ Fsqrt(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64Float64Fnmul:
      __ Fnmul(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
               i.InputDoubleRegister(1));
      break;
    case kArm64Float16ToFloat32:
      __ Fcvt(i.OutputDoubleRegister().S(), i.InputDoubleRegister(0).H());
      break;
    case kArm64Float32ToFloat16:
      __ Fcvt(i.OutputDoubleRegister().H(), i.InputDoubleRegister(0).S());
      break;
    case kArm64Float32ToFloat64:
      __ Fcvt(i.OutputDoubleRegister(), i.InputDoubleRegister(0).S());
      break;
    case kArm64Float64ToFloat32:
      __ Fcvt(i.OutputDoubleRegister().S(), i.InputDoubleRegister(0));
      break;
    case kArm64Float64ToFloat16RawBits: {
      VRegister tmp_dst = i.TempDoubleRegister(0);
      __ Fcvt(tmp_dst.H(), i.InputDoubleRegister(0));
      __ Fmov(i.OutputRegister32(), tmp_dst.S());
      break;
    }
    case kArm64Float16RawBitsToFloat64: {
      VRegister tmp_dst = i.TempDoubleRegister(0);
      __ Fmov(tmp_dst.S(), i.InputRegister32(0));
      __ Fcvt(i.OutputDoubleRegister(), tmp_dst.H());
      break;
    }
    case kArm64Float32ToInt32: {
      __ Fcvtzs(i.OutputRegister32(), i.InputFloat32Register(0));
      bool set_overflow_to_min_i32 = MiscField::decode(instr->opcode());
      if (set_overflow_to_min_i32) {
        // Avoid INT32_MAX as an overflow indicator and use INT32_MIN instead,
        // because INT32_MIN allows easier out-of-bounds detection.
        __ Cmn(i.OutputRegister32(), 1);
        __ Csinc(i.OutputRegister32(), i.OutputRegister32(),
                 i.OutputRegister32(), vc);
      }
      break;
    }
    case kArm64Float64ToInt32:
      __ Fcvtzs(i.OutputRegister32(), i.InputDoubleRegister(0));
      if (i.OutputCount() > 1) {
        // Check for inputs below INT32_MIN and NaN.
        __ Fcmp(i.InputDoubleRegister(0), static_cast<double>(INT32_MIN));
        __ Cset(i.OutputRegister(1).W(), ge);
        __ Fcmp(i.InputDoubleRegister(0), static_cast<double>(INT32_MAX) + 1);
        __ CmovX(i.OutputRegister(1), xzr, ge);
      }
      break;
    case kArm64Float32ToUint32: {
      __ Fcvtzu(i.OutputRegister32(), i.InputFloat32Register(0));
      bool set_overflow_to_min_u32 = MiscField::decode(instr->opcode());
      if (set_overflow_to_min_u32) {
        // Avoid UINT32_MAX as an overflow indicator and use 0 instead,
        // because 0 allows easier out-of-bounds detection.
        __ Cmn(i.OutputRegister32(), 1);
        __ Adc(i.OutputRegister32(), i.OutputRegister32(), Operand(0));
      }
      break;
    }
    case kArm64Float64ToUint32:
      __ Fcvtzu(i.OutputRegister32(), i.InputDoubleRegister(0));
      if (i.OutputCount() > 1) {
        __ Fcmp(i.InputDoubleRegister(0), -1.0);
        __ Cset(i.OutputRegister(1).W(), gt);
        __ Fcmp(i.InputDoubleRegister(0), static_cast<double>(UINT32_MAX) + 1);
        __ CmovX(i.OutputRegister(1), xzr, ge);
      }
      break;
    case kArm64Float32ToInt64:
      __ Fcvtzs(i.OutputRegister64(), i.InputFloat32Register(0));
      if (i.OutputCount() > 1) {
        // Check for inputs below INT64_MIN and NaN.
        __ Fcmp(i.InputFloat32Register(0), static_cast<float>(INT64_MIN));
        // Check overflow.
        // -1 value is used to indicate a possible overflow which will occur
        // when subtracting (-1) from the provided INT64_MAX operand.
        // OutputRegister(1) is set to 0 if the input was out of range or NaN.
        __ Ccmp(i.OutputRegister(0), -1, VFlag, ge);
        __ Cset(i.OutputRegister(1), vc);
      }
      break;
    case kArm64Float64ToInt64: {
      __ Fcvtzs(i.OutputRegister(0), i.InputDoubleRegister(0));
      bool set_overflow_to_min_i64 = MiscField::decode(instr->opcode());
      DCHECK_IMPLIES(set_overflow_to_min_i64, i.OutputCount() == 1);
      if (set_overflow_to_min_i64) {
        // Avoid INT64_MAX as an overflow indicator and use INT64_MIN instead,
        // because INT64_MIN allows easier out-of-bounds detection.
        __ Cmn(i.OutputRegister64(), 1);
        __ Csinc(i.OutputRegister64(), i.OutputRegister64(),
                 i.OutputRegister64(), vc);
      } else if (i.OutputCount() > 1) {
        // See kArm64Float32ToInt64 for a detailed description.
        __ Fcmp(i.InputDoubleRegister(0), static_cast<double>(INT64_MIN));
        __ Ccmp(i.OutputRegister(0), -1, VFlag, ge);
        __ Cset(i.OutputRegister(1), vc);
      }
      break;
    }
    case kArm64Float32ToUint64:
      __ Fcvtzu(i.OutputRegister64(), i.InputFloat32Register(0));
      if (i.OutputCount() > 1) {
        // See kArm64Float32ToInt64 for a detailed description.
        __ Fcmp(i.InputFloat32Register(0), -1.0);
        __ Ccmp(i.OutputRegister(0), -1, ZFlag, gt);
        __ Cset(i.OutputRegister(1), ne);
      }
      break;
    case kArm64Float64ToUint64: {
      __ Fcvtzu(i.OutputRegister64(), i.InputDoubleRegister(0));
      if (i.OutputCount() > 1) {
        // See kArm64Float32ToInt64 for a detailed description.
        __ Fcmp(i.InputDoubleRegister(0), -1.0);
        __ Ccmp(i.OutputRegister(0), -1, ZFlag, gt);
        __ Cset(i.OutputRegister(1), ne);
        break;
      }
      bool set_overflow_to_min_u64 = MiscField::decode(instr->opcode());
      if (set_overflow_to_min_u64) {
        // Avoid UINT64_MAX as an overflow indicator and use 0 instead,
        // because 0 allows easier out-of-bounds detection.
        // Cmn(x0, 1) will set the carry flag if x0 is UINT64_MAX.
        // Adc(x0, x0, 0) will then set x0 to 0 if the carry flag is set,
        // otherwise it will leave x0 unchanged.
        __ Cmn(i.OutputRegister64(), 1);
        __ Adc(i.OutputRegister64(), i.OutputRegister64(), Operand(0));
      }
      break;
    }
    case kArm64Int32ToFloat32:
      __ Scvtf(i.OutputFloat32Register(), i.InputRegister32(0));
      break;
    case kArm64Int32ToFloat64:
      __ Scvtf(i.OutputDoubleRegister(), i.InputRegister32(0));
      break;
    case kArm64Int64ToFloat32:
      __ Scvtf(i.OutputDoubleRegister().S(), i.InputRegister64(0));
      break;
    case kArm64Int64ToFloat64:
      __ Scvtf(i.OutputDoubleRegister(), i.InputRegister64(0));
      break;
    case kArm64Uint32ToFloat32:
      __ Ucvtf(i.OutputFloat32Register(), i.InputRegister32(0));
      break;
    case kArm64Uint32ToFloat64:
      __ Ucvtf(i.OutputDoubleRegister(), i.InputRegister32(0));
      break;
    case kArm64Uint64ToFloat32:
      __ Ucvtf(i.OutputDoubleRegister().S(), i.InputRegister64(0));
      break;
    case kArm64Uint64ToFloat64:
      __ Ucvtf(i.OutputDoubleRegister(), i.InputRegister64(0));
      break;
    case kArm64Float64ExtractLowWord32:
      __ Fmov(i.OutputRegister32(), i.InputFloat32Register(0));
      break;
    case kArm64Float64ExtractHighWord32:
      __ Umov(i.OutputRegister32(), i.InputFloat64Register(0).V2S(), 1);
      break;
    case kArm64Float64InsertLowWord32:
      DCHECK_EQ(i.OutputFloat64Register(), i.InputFloat64Register(0));
      __ Ins(i.OutputFloat64Register().V2S(), 0, i.InputRegister32(1));
      break;
    case kArm64Float64InsertHighWord32:
      DCHECK_EQ(i.OutputFloat64Register(), i.InputFloat64Register(0));
      __ Ins(i.OutputFloat64Register().V2S(), 1, i.InputRegister32(1));
      break;
    case kArm64Float64Move:
      __ Fmov(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64Float64MoveU64:
      __ Fmov(i.OutputFloat64Register(), i.InputRegister(0));
      break;
    case kArm64Float64SilenceNaN:
      __ CanonicalizeNaN(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64U64MoveFloat64:
      __ Fmov(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kArm64Ldrb:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrb(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64Ldrsb:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrsb(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64LdrsbW:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrsb(i.OutputRegister32(), i.MemoryOperand());
      break;
    case kArm64Strb:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Strb(i.InputOrZeroRegister64(0), i.MemoryOperand(1));
      break;
    case kArm64Ldrh:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrh(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64Ldrsh:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrsh(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64LdrshW:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrsh(i.OutputRegister32(), i.MemoryOperand());
      break;
    case kArm64Strh:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Strh(i.InputOrZeroRegister64(0), i.MemoryOperand(1));
      break;
    case kArm64Ldrsw:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldrsw(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64LdrW:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputRegister32(), i.MemoryOperand());
      break;
    case kArm64StrW:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputOrZeroRegister32(0), i.MemoryOperand(1));
      break;
    case kArm64StrWPair:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Stp(i.InputOrZeroRegister32(0), i.InputOrZeroRegister32(1),
             i.MemoryOperand(2));
      break;
    case kArm64Ldr:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64LdrDecompressTaggedSigned:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ DecompressTaggedSigned(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64LdrDecompressTagged:
      if (AddressingModeField::decode(instr->opcode()) != kMode_None) {
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
        __ DecompressTagged(i.OutputRegister(), i.MemoryOperand());
      } else if (instr->InputAt(0)->IsRegister()) {
        __ DecompressTagged(i.OutputRegister(), i.InputRegister(0));
      } else {
        __ DecompressTagged(i.OutputRegister(),
                            i.ToMemOperand(instr->InputAt(0), masm()));
      }
      break;
    case kArm64LdrDecompressProtected:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ DecompressProtected(i.OutputRegister(), i.MemoryOperand());
      break;
#if V8_ENABLE_SANDBOX
    case kArchLoadTrustedPointer: {
      CHECK(instr->HasOutput());
      Register base = i.InputRegister(0);
      int32_t offset = i.InputInt32(1);
      Register table = i.InputRegister(2);
      TrustedPointerTag first = static_cast<TrustedPointerTag>(i.InputInt32(3));
      TrustedPointerTag last = static_cast<TrustedPointerTag>(i.InputInt32(4));
      TrustedPointerTagRange tag_range(first, last);

      Register destination = i.OutputRegister();
      Register handle = i.TempRegister(0);

      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(handle.W(), MemOperand(base, offset));
      __ Lsr(handle, handle, kTrustedPointerHandleShift);
      __ Ldr(destination,
             MemOperand(table, handle, LSL, kTrustedPointerTableEntrySizeLog2));

      if (IsFastTrustedPointerTagRange(tag_range)) {
        uint64_t mask = ComputeUntaggingMaskForFastTrustedPointerTag(tag_range);
        __ And(destination, destination, mask);
      } else {
        Register tag = handle;  // Reuse handle for tag
        __ Lsr(tag, destination, kTrustedPointerTableTagShift);

        if (tag_range.Size() == 1) {
          __ Cmp(tag.W(), static_cast<int32_t>(tag_range.first));
          __ CzeroX(destination, ne);
        } else {
          __ Sub(tag.W(), tag.W(), static_cast<int32_t>(tag_range.first));
          __ Cmp(tag.W(),
                 static_cast<int32_t>(tag_range.last - tag_range.first));
          __ CzeroX(destination, hi);
        }

        __ And(destination, destination, kTrustedPointerTablePayloadMask);
      }
      break;
    }
#endif
    case kArm64LdarDecompressTaggedSigned:
      __ AtomicDecompressTaggedSigned(
          i.OutputRegister(),
          MemOperand(i.InputRegister(0), i.InputRegister(1)));
      break;
    case kArm64LdarDecompressTagged: {
      const int pc_offset = __ AtomicDecompressTagged(
          i.OutputRegister(),
          MemOperand(i.InputRegister(0), i.InputRegister(1)));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, pc_offset);
      break;
    }
    case kArm64LdrDecodeSandboxedPointer:
      __ LoadSandboxedPointerField(i.OutputRegister(), i.MemoryOperand());
      break;
    case kArm64Str:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputOrZeroRegister64(0), i.MemoryOperand(1));
      break;
    case kArm64StrPair:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Stp(i.InputOrZeroRegister64(0), i.InputOrZeroRegister64(1),
             i.MemoryOperand(2));
      break;
    case kArm64StrCompressTagged:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ StoreTaggedField(i.InputOrZeroRegister64(0), i.MemoryOperand(1));
      break;
    case kArm64StlrCompressTagged:
      // To be consistent with other STLR instructions, the value is stored at
      // the 3rd input register instead of the 1st.
      __ AtomicStoreTaggedField(
          i.InputRegister(2),
          MemOperand(i.InputRegister(0), i.InputRegister(1)));
      break;
    case kArm64StrTrustedPointer:
      __ StoreTrustedPointerField(i.InputOrZeroRegister64(0),
                                  i.MemoryOperand(1));
      break;
    case kArm64StrEncodeSandboxedPointer:
      __ StoreSandboxedPointerField(i.InputOrZeroRegister64(0),
                                    i.MemoryOperand(1));
      break;
    case kArm64LdrVb:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputDoubleRegister().B(), i.MemoryOperand());
      break;
    case kArm64LdrVh:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputDoubleRegister().H(), i.MemoryOperand());
      break;
    case kArm64LdrVs:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputDoubleRegister().S(), i.MemoryOperand());
      break;
    case kArm64LdrVd:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputDoubleRegister(), i.MemoryOperand());
      break;
    case kArm64LdrVq:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Ldr(i.OutputSimd128Register(), i.MemoryOperand());
      break;
    case kArm64StrVb:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputDoubleRegister(0).B(), i.MemoryOperand(1));
      break;
    case kArm64StrVh:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputDoubleRegister(0).H(), i.MemoryOperand(1));
      break;
    case kArm64StrVs:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputFloat32OrZeroRegister(0), i.MemoryOperand(1));
      break;
    case kArm64StrVd:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputFloat64OrZeroRegister(0), i.MemoryOperand(1));
      break;
    case kArm64StrVq:
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ Str(i.InputSimd128Register(0), i.MemoryOperand(1));
      break;
    case kArm64DmbIsh:
      __ Dmb(InnerShareable, BarrierAll);
      break;
    case kArm64DsbIsb:
      __ Dsb(FullSystem, BarrierAll);
      __ Isb();
      break;
    case kAtomicLoadInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldarb, Register32);
      __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicLoadUint8:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldarb, Register32);
      break;
    case kAtomicLoadInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldarh, Register32);
      __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicLoadUint16:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldarh, Register32);
      break;
    case kAtomicLoadWord32:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldar, Register32);
      break;
    case kArm64Word64AtomicLoadUint64:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ldar, Register);
      break;
    case kAtomicStoreWord8:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Stlrb, Register32);
      break;
    case kAtomicStoreWord16:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Stlrh, Register32);
      break;
    case kAtomicStoreWord32:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Stlr, Register32);
      break;
    case kArm64Word64AtomicStoreWord64:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Stlr, Register);
      break;
    case kAtomicExchangeInt8:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(b, Register32);
      __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicExchangeUint8:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(b, Register32);
      break;
    case kAtomicExchangeInt16:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(h, Register32);
      __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicExchangeUint16:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(h, Register32);
      break;
    case kAtomicExchangeWord32:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(, Register32);
      break;
    case kArm64Word64AtomicExchangeUint64:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(, Register);
      break;
    case kAtomicExchangeWithWriteBarrier: {
      if constexpr (COMPRESS_POINTERS_BOOL) {
        ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(, Register32);
        __ Orr(i.OutputRegister(), i.OutputRegister(),
               kPtrComprCageBaseRegister);
      } else {
        ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(, Register);
      }
      if (v8_flags.disable_write_barriers) break;
      // Emit the write barrier.
      Register object = i.InputRegister(0);
      Register offset = i.InputRegister(1);
      Register value = i.InputRegister(2);
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, RecordWriteMode::kValueIsAny,
          DetermineStubCallMode(), &unwinding_info_writer_);
      __ JumpIfSmi(value, ool->exit());
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ Bind(ool->exit());
      break;
    }
    case kAtomicCompareExchangeInt8:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(b, UXTB, Register32);
      __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicCompareExchangeUint8:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(b, UXTB, Register32);
      break;
    case kAtomicCompareExchangeInt16:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(h, UXTH, Register32);
      __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicCompareExchangeUint16:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(h, UXTH, Register32);
      break;
    case kAtomicCompareExchangeWord32:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(, UXTW, Register32);
      break;
    case kArm64Word64AtomicCompareExchangeUint64:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(, UXTX, Register);
      break;
    case kAtomicCompareExchangeWithWriteBarrier: {
      // Perform the atomic compare exchange.
      // This is mostly ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER, either on 32
      // or 64 bit depending on whether pointer compression is enabled.

      __ Add(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));
      Register output_register =
          COMPRESS_POINTERS_BOOL ? i.OutputRegister32() : i.OutputRegister();
      Register expected =
          COMPRESS_POINTERS_BOOL ? i.InputRegister32(2) : i.InputRegister(2);
      Register new_value =
          COMPRESS_POINTERS_BOOL ? i.InputRegister32(3) : i.InputRegister(3);
      Extend extend = COMPRESS_POINTERS_BOOL ? UXTW : UXTX;

      Label exit;
      EmitAtomicAlternatives(
          masm(),
          [&]() {
            // LSE
            DCHECK_NE(i.OutputRegister(), i.InputRegister(2));
            __ Mov(output_register, expected);
            RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
            __ Casal(output_register, new_value, MemOperand(i.TempRegister(0)));
            // If the loaded value isn't the expected value, nothing was
            // written, so the write barrier can be skipped.
            __ Cmp(output_register, Operand(expected, extend));
            __ B(ne, &exit);
          },
          [&]() {
            // Load/Store exclusive loop
            Label compare_exchange;
            __ Bind(&compare_exchange);
            RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
            __ ldaxr(output_register, i.TempRegister(0));
            __ Cmp(output_register, Operand(expected, extend));
            __ B(ne, &exit);
            __ stlxr(i.TempRegister32(1), new_value, i.TempRegister(0));
            __ Cbnz(i.TempRegister32(1), &compare_exchange);
          });
      if (!v8_flags.disable_write_barriers) {
        Register object = i.InputRegister(0);
        Register offset = i.InputRegister(1);
        Register new_value = i.InputRegister(3);
        auto ool = zone()->New<OutOfLineRecordWrite>(
            this, object, offset, new_value, RecordWriteMode::kValueIsAny,
            DetermineStubCallMode(), &unwinding_info_writer_);
        __ JumpIfSmi(new_value, ool->exit());
        __ CheckPageFlag(object,
                         MemoryChunk::kPointersFromHereAreInterestingMask, ne,
                         ool->entry());
        __ Bind(ool->exit());
      }
      __ Bind(&exit);

      if constexpr (COMPRESS_POINTERS_BOOL) {
        // Contrary to x64, the instruction sequence we emit on arm64 always
        // writes a compressed value into the output register, so we can
        // unconditionally decompress it.
        __ DecompressTagged(i.OutputRegister(), i.OutputRegister());
      }
      break;
    }
    case kAtomicSubInt8:
      ASSEMBLE_ATOMIC_SUB(b, Register32);
      __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicSubUint8:
      ASSEMBLE_ATOMIC_SUB(b, Register32);
      break;
    case kAtomicSubInt16:
      ASSEMBLE_ATOMIC_SUB(h, Register32);
      __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicSubUint16:
      ASSEMBLE_ATOMIC_SUB(h, Register32);
      break;
    case kAtomicSubWord32:
      ASSEMBLE_ATOMIC_SUB(, Register32);
      break;
    case kArm64Word64AtomicSubUint64:
      ASSEMBLE_ATOMIC_SUB(, Register);
      break;
    case kAtomicAndInt8:
      ASSEMBLE_ATOMIC_AND(b, Register32);
      __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicAndUint8:
      ASSEMBLE_ATOMIC_AND(b, Register32);
      break;
    case kAtomicAndInt16:
      ASSEMBLE_ATOMIC_AND(h, Register32);
      __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0));
      break;
    case kAtomicAndUint16:
      ASSEMBLE_ATOMIC_AND(h, Register32);
      break;
    case kAtomicAndWord32:
      ASSEMBLE_ATOMIC_AND(, Register32);
      break;
    case kArm64Word64AtomicAndUint64:
      ASSEMBLE_ATOMIC_AND(, Register);
      break;
#define ATOMIC_BINOP_CASE(op, inst, lse_instr)             \
  case kAtomic##op##Int8:                                  \
    ASSEMBLE_ATOMIC_BINOP(b, inst, lse_instr, Register32); \
    __ Sxtb(i.OutputRegister32(0), i.OutputRegister32(0)); \
    break;                                                 \
  case kAtomic##op##Uint8:                                 \
    ASSEMBLE_ATOMIC_BINOP(b, inst, lse_instr, Register32); \
    break;                                                 \
  case kAtomic##op##Int16:                                 \
    ASSEMBLE_ATOMIC_BINOP(h, inst, lse_instr, Register32); \
    __ Sxth(i.OutputRegister32(0), i.OutputRegister32(0)); \
    break;                                                 \
  case kAtomic##op##Uint16:                                \
    ASSEMBLE_ATOMIC_BINOP(h, inst, lse_instr, Register32); \
    break;                                                 \
  case kAtomic##op##Word32:                                \
    ASSEMBLE_ATOMIC_BINOP(, inst, lse_instr, Register32);  \
    break;                                                 \
  case kArm64Word64Atomic##op##Uint64:                     \
    ASSEMBLE_ATOMIC_BINOP(, inst, lse_instr, Register);    \
    break;
      ATOMIC_BINOP_CASE(Add, Add, Ldaddal)
      ATOMIC_BINOP_CASE(Or, Orr, Ldsetal)
      ATOMIC_BINOP_CASE(Xor, Eor, Ldeoral)
#undef ATOMIC_BINOP_CASE
#undef ASSEMBLE_SHIFT
#undef ASSEMBLE_ATOMIC_LOAD_INTEGER
#undef ASSEMBLE_ATOMIC_STORE_INTEGER
#undef ASSEMBLE_ATOMIC_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_BINOP
#undef ASSEMBLE_IEEE754_BINOP
#undef ASSEMBLE_IEEE754_UNOP

#if V8_ENABLE_WEBASSEMBLY
#define SIMD_SHIFT_IMM_CASE(Op, Instr)                                 \
  case Op: {                                                           \
    const int lane_size = LaneSizeBits(LaneSizeField::decode(opcode)); \
    VectorFormat f = VectorFormatFillQ(lane_size);                     \
    DCHECK(instr->InputAt(1)->IsImmediate());                          \
    __ Instr(i.OutputSimd128Register().Format(f),                      \
             i.InputSimd128Register(0).Format(f),                      \
             i.InputIntFromLaneSize(1, lane_size));                    \
    break;                                                             \
  }

#define SIMD_UNOP_CASE(Op, Instr, FORMAT)            \
  case Op:                                           \
    __ Instr(i.OutputSimd128Register().V##FORMAT(),  \
             i.InputSimd128Register(0).V##FORMAT()); \
    break;
#define SIMD_UNOP_LANE_SIZE_CASE(Op, Instr)                             \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    __ Instr(i.OutputSimd128Register().Format(f),                       \
             i.InputSimd128Register(0).Format(f));                      \
    break;                                                              \
  }
#define SIMD_LOW_NARROWING_CASE(Op, Instr)                              \
  case Op: {                                                            \
    const VectorFormat wide =                                           \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    const VectorFormat narrow = VectorFormatHalfWidth(wide);            \
    __ Instr(i.OutputSimd128Register().Format(narrow),                  \
             i.InputSimd128Register(0).Format(wide));                   \
    break;                                                              \
  }
#define SIMD_HIGH_NARROWING_CASE(Op, Instr)                             \
  case Op: {                                                            \
    const VectorFormat wide =                                           \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    const VectorFormat narrow = VectorFormatHalfWidthDoubleLanes(wide); \
    const VRegister dst = i.OutputSimd128Register().Format(narrow);     \
    DCHECK_EQ(dst, i.InputSimd128Register(0).Format(narrow));           \
    DCHECK_NE(dst.code(), i.InputSimd128Register(1).code());            \
    __ Instr(dst, i.InputSimd128Register(1).Format(wide));              \
    break;                                                              \
  }
#define SIMD_LOW_NARROWING_BINOP_CASE(Op, Instr)                        \
  case Op: {                                                            \
    const VectorFormat wide =                                           \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    const VectorFormat narrow = VectorFormatHalfWidth(wide);            \
    __ Instr(i.OutputSimd128Register().Format(narrow),                  \
             i.InputSimd128Register(0).Format(wide),                    \
             i.InputSimd128Register(1).Format(wide));                   \
    break;                                                              \
  }
#define SIMD_HIGH_NARROWING_BINOP_CASE(Op, Instr)                       \
  case Op: {                                                            \
    const VectorFormat wide =                                           \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    const VectorFormat narrow = VectorFormatHalfWidthDoubleLanes(wide); \
    const VRegister dst = i.OutputSimd128Register().Format(narrow);     \
    DCHECK_EQ(dst, i.InputSimd128Register(0).Format(narrow));           \
    __ Instr(dst, i.InputSimd128Register(1).Format(wide),               \
             i.InputSimd128Register(2).Format(wide));                   \
    break;                                                              \
  }
#define SIMD_SHIFT_LEFT_LONG_CASE(Op, Instr, SrcFormat, Shift)          \
  case Op: {                                                            \
    const VectorFormat dst_f =                                          \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    const VectorFormat src_f = SrcFormat(dst_f);                        \
    __ Instr(i.OutputSimd128Register().Format(dst_f),                   \
             i.InputSimd128Register(0).Format(src_f), Shift);           \
    break;                                                              \
  }
#define SIMD_BINOP_CASE(Op, Instr, FORMAT)           \
  case Op:                                           \
    __ Instr(i.OutputSimd128Register().V##FORMAT(),  \
             i.InputSimd128Register(0).V##FORMAT(),  \
             i.InputSimd128Register(1).V##FORMAT()); \
    break;
#define SIMD_BINOP_LANE_SIZE_CASE(Op, Instr)                            \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    __ Instr(i.OutputSimd128Register().Format(f),                       \
             i.InputSimd128Register(0).Format(f),                       \
             i.InputSimd128Register(1).Format(f));                      \
    break;                                                              \
  }
#define SIMD_LOW_BINOP_LANE_SIZE_CASE(Op, Instr)                 \
  case Op: {                                                     \
    int lane_size = LaneSizeBits(LaneSizeField::decode(opcode)); \
    VectorFormat f = VectorFormatFillHalfQ(lane_size);           \
    __ Instr(i.OutputSimd128Register().Format(f),                \
             i.InputSimd128Register(0).Format(f),                \
             i.InputSimd128Register(1).Format(f));               \
    break;                                                       \
  }
#define SIMD_FCM_L_CASE(Op, ImmOp, RegOp)                               \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    if (instr->InputCount() == 1) {                                     \
      __ Fcm##ImmOp(i.OutputSimd128Register().Format(f),                \
                    i.InputSimd128Register(0).Format(f), +0.0);         \
    } else {                                                            \
      __ Fcm##RegOp(i.OutputSimd128Register().Format(f),                \
                    i.InputSimd128Register(1).Format(f),                \
                    i.InputSimd128Register(0).Format(f));               \
    }                                                                   \
    break;                                                              \
  }
#define SIMD_FCM_G_CASE(Op, ImmOp)                                      \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    /* Currently Gt/Ge instructions are only used with zero */          \
    DCHECK_EQ(instr->InputCount(), 1);                                  \
    __ Fcm##ImmOp(i.OutputSimd128Register().Format(f),                  \
                  i.InputSimd128Register(0).Format(f), +0.0);           \
    break;                                                              \
  }
#define SIMD_CM_L_CASE(Op, ImmOp)                                       \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    DCHECK_EQ(instr->InputCount(), 1);                                  \
    __ Cm##ImmOp(i.OutputSimd128Register().Format(f),                   \
                 i.InputSimd128Register(0).Format(f), 0);               \
    break;                                                              \
  }
#define SIMD_CM_G_CASE(Op, CmOp)                                        \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    if (instr->InputCount() == 1) {                                     \
      __ Cm##CmOp(i.OutputSimd128Register().Format(f),                  \
                  i.InputSimd128Register(0).Format(f), 0);              \
    } else {                                                            \
      __ Cm##CmOp(i.OutputSimd128Register().Format(f),                  \
                  i.InputSimd128Register(0).Format(f),                  \
                  i.InputSimd128Register(1).Format(f));                 \
    }                                                                   \
    break;                                                              \
  }
#define SIMD_DESTRUCTIVE_BINOP_CASE(Op, Instr, FORMAT)     \
  case Op: {                                               \
    VRegister dst = i.OutputSimd128Register().V##FORMAT(); \
    DCHECK_EQ(dst, i.InputSimd128Register(0).V##FORMAT()); \
    __ Instr(dst, i.InputSimd128Register(1).V##FORMAT(),   \
             i.InputSimd128Register(2).V##FORMAT());       \
    break;                                                 \
  }
#define SIMD_DESTRUCTIVE_BINOP_LANE_SIZE_CASE(Op, Instr)                \
  case Op: {                                                            \
    VectorFormat f =                                                    \
        VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode))); \
    VRegister dst = i.OutputSimd128Register().Format(f);                \
    DCHECK_EQ(dst, i.InputSimd128Register(0).Format(f));                \
    __ Instr(dst, i.InputSimd128Register(1).Format(f),                  \
             i.InputSimd128Register(2).Format(f));                      \
    break;                                                              \
  }
      SIMD_SHIFT_IMM_CASE(kArm64IShl, Shl);
      SIMD_SHIFT_IMM_CASE(kArm64IShrS, Sshr);
      SIMD_SHIFT_IMM_CASE(kArm64IShrU, Ushr);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FMin, Fmin);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FMax, Fmax);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64FAbs, Fabs);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64FSqrt, Fsqrt);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FAdd, Fadd);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FSub, Fsub);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FMul, Fmul);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64FDiv, Fdiv);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64FNeg, Fneg);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64IAbs, Abs);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64INeg, Neg);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64RoundingAverageU, Urhadd);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IMinS, Smin);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IMaxS, Smax);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IMinU, Umin);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IMaxU, Umax);
      SIMD_DESTRUCTIVE_BINOP_LANE_SIZE_CASE(kArm64Mla, Mla);
      SIMD_DESTRUCTIVE_BINOP_LANE_SIZE_CASE(kArm64Mls, Mls);
      SIMD_LOW_NARROWING_CASE(kArm64Sqxtn, Sqxtn);
      SIMD_HIGH_NARROWING_CASE(kArm64Sqxtn2, Sqxtn2);
      SIMD_LOW_NARROWING_CASE(kArm64Sqxtun, Sqxtun);
      SIMD_HIGH_NARROWING_CASE(kArm64Sqxtun2, Sqxtun2);
      SIMD_LOW_NARROWING_BINOP_CASE(kArm64Addhn, Addhn);
      SIMD_HIGH_NARROWING_BINOP_CASE(kArm64Addhn2, Addhn2);
      SIMD_LOW_NARROWING_BINOP_CASE(kArm64Subhn, Subhn);
      SIMD_HIGH_NARROWING_BINOP_CASE(kArm64Subhn2, Subhn2);
    case kArm64Sxtl: {
      VectorFormat wide =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat narrow = VectorFormatHalfWidth(wide);
      __ Sxtl(i.OutputSimd128Register().Format(wide),
              i.InputSimd128Register(0).Format(narrow));
      break;
    }
    case kArm64Sxtl2: {
      VectorFormat wide =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat narrow = VectorFormatHalfWidthDoubleLanes(wide);
      __ Sxtl2(i.OutputSimd128Register().Format(wide),
               i.InputSimd128Register(0).Format(narrow));
      break;
    }
    case kArm64Uxtl: {
      VectorFormat wide =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat narrow = VectorFormatHalfWidth(wide);
      __ Uxtl(i.OutputSimd128Register().Format(wide),
              i.InputSimd128Register(0).Format(narrow));
      break;
    }
    case kArm64Uxtl2: {
      VectorFormat wide =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat narrow = VectorFormatHalfWidthDoubleLanes(wide);
      __ Uxtl2(i.OutputSimd128Register().Format(wide),
               i.InputSimd128Register(0).Format(narrow));
      break;
    }
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64Sshll, Sshll, VectorFormatHalfWidth,
                                i.InputInt8(1));
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64Sshll2, Sshll2,
                                VectorFormatHalfWidthDoubleLanes,
                                i.InputInt8(1));
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64Ushll, Ushll, VectorFormatHalfWidth,
                                i.InputInt8(1));
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64Ushll2, Ushll2,
                                VectorFormatHalfWidthDoubleLanes,
                                i.InputInt8(1));
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64IShll, Shll, VectorFormatHalfWidth,
                                LaneSizeInBitsFromFormat(src_f));
      SIMD_SHIFT_LEFT_LONG_CASE(kArm64IShll2, Shll2,
                                VectorFormatHalfWidthDoubleLanes,
                                LaneSizeInBitsFromFormat(src_f));
    case kArm64F64x2ConvertLowI32x4S: {
      VRegister dst = i.OutputSimd128Register().V2D();
      __ Sxtl(dst, i.InputSimd128Register(0).V2S());
      __ Scvtf(dst, dst);
      break;
    }
    case kArm64F64x2ConvertLowI32x4U: {
      VRegister dst = i.OutputSimd128Register().V2D();
      __ Uxtl(dst, i.InputSimd128Register(0).V2S());
      __ Ucvtf(dst, dst);
      break;
    }
    case kArm64I32x4TruncSatF64x2SZero: {
      VRegister dst = i.OutputSimd128Register();
      __ Fcvtzs(dst.V2D(), i.InputSimd128Register(0).V2D());
      __ Sqxtn(dst.V2S(), dst.V2D());
      break;
    }
    case kArm64I32x4TruncSatF64x2UZero: {
      VRegister dst = i.OutputSimd128Register();
      __ Fcvtzu(dst.V2D(), i.InputSimd128Register(0).V2D());
      __ Uqxtn(dst.V2S(), dst.V2D());
      break;
    }
    case kArm64F32x4DemoteF64x2Zero: {
      __ Fcvtn(i.OutputSimd128Register().V2S(),
               i.InputSimd128Register(0).V2D());
      break;
    }
    case kArm64F64x2PromoteLowF32x4: {
      __ Fcvtl(i.OutputSimd128Register().V2D(),
               i.InputSimd128Register(0).V2S());
      break;
    }
      SIMD_UNOP_CASE(kArm64F16x8SConvertI16x8, Scvtf, 8H);
      SIMD_UNOP_CASE(kArm64F16x8UConvertI16x8, Ucvtf, 8H);
      SIMD_UNOP_CASE(kArm64I16x8UConvertF16x8, Fcvtzu, 8H);
      SIMD_UNOP_CASE(kArm64I16x8SConvertF16x8, Fcvtzs, 8H);
    case kArm64F16x8DemoteF32x4Zero: {
      __ Fcvtn(i.OutputSimd128Register().V4H(),
               i.InputSimd128Register(0).V4S());
      break;
    }
    case kArm64F16x8DemoteF64x2Zero: {
      // There is no vector f64 -> f16 conversion instruction,
      // so convert them by component using scalar version.
      // Convert high double to a temp reg first, because dst and src
      // can overlap.
      __ Mov(fp_scratch.D(), i.InputSimd128Register(0).V2D(), 1);
      __ Fcvt(fp_scratch.H(), fp_scratch.D());

      __ Fcvt(i.OutputSimd128Register().H(), i.InputSimd128Register(0).D());
      __ Mov(i.OutputSimd128Register().V8H(), 1, fp_scratch.V8H(), 0);
      break;
    }
    case kArm64F32x4PromoteLowF16x8: {
      __ Fcvtl(i.OutputSimd128Register().V4S(),
               i.InputSimd128Register(0).V4H());
      break;
    }
    case kArm64FExtractLane: {
      VectorFormat dst_f =
          ScalarFormatFromLaneSize(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat src_f = VectorFormatFillQ(dst_f);
      __ Mov(i.OutputSimd128Register().Format(dst_f),
             i.InputSimd128Register(0).Format(src_f), i.InputInt8(1));
      if (dst_f == kFormatH) {
        __ Fcvt(i.OutputSimd128Register().S(), i.OutputSimd128Register().H());
      }
      break;
    }
    case kArm64FReplaceLane: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f),
                src1 = i.InputSimd128Register(0).Format(f);
      if (dst != src1) {
        __ Mov(dst, src1);
      }
      if (f == kFormat8H) {
        UseScratchRegisterScope scope(masm());
        VRegister tmp = scope.AcquireV(kFormat8H);
        __ Fcvt(tmp.H(), i.InputSimd128Register(2).S());
        __ Mov(dst, i.InputInt8(1), tmp.Format(f), 0);
      } else {
        __ Mov(dst, i.InputInt8(1), i.InputSimd128Register(2).Format(f), 0);
      }
      break;
    }
      SIMD_FCM_L_CASE(kArm64FEq, eq, eq);
    case kArm64FNe: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f);
      if (instr->InputCount() == 1) {
        __ Fcmeq(dst, i.InputSimd128Register(0).Format(f), +0.0);
      } else {
        __ Fcmeq(dst, i.InputSimd128Register(0).Format(f),
                 i.InputSimd128Register(1).Format(f));
      }
      __ Mvn(dst, dst);
      break;
    }
      SIMD_FCM_L_CASE(kArm64FLt, lt, gt);
      SIMD_FCM_L_CASE(kArm64FLe, le, ge);
      SIMD_FCM_G_CASE(kArm64FGt, gt);
      SIMD_FCM_G_CASE(kArm64FGe, ge);
    case kArm64Ffma: {
      VectorFormat format =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(format);
      DCHECK_EQ(dst, i.InputSimd128Register(2).Format(format));
      __ Fmla(dst, i.InputSimd128Register(0).Format(format),
              i.InputSimd128Register(1).Format(format));
      break;
    }
    case kArm64Ffms: {
      VectorFormat format =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(format);
      DCHECK_EQ(dst, i.InputSimd128Register(2).Format(format));
      __ Fmls(dst, i.InputSimd128Register(0).Format(format),
              i.InputSimd128Register(1).Format(format));
      break;
    }
    case kArm64Pmin: {
      VectorFormat format =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(format);
      VRegister lhs = i.InputSimd128Register(0).Format(format);
      VRegister rhs = i.InputSimd128Register(1).Format(format);
      // f64x2.pmin(lhs, rhs)
      // = v128.bitselect(rhs, lhs, f64x2.lt(rhs,lhs))
      // = v128.bitselect(rhs, lhs, f64x2.gt(lhs,rhs))
      __ Fcmgt(dst, lhs, rhs);
      __ Bsl(dst.V16B(), rhs.V16B(), lhs.V16B());
      break;
    }
    case kArm64Pmax: {
      VectorFormat format =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      // 64:
      VRegister dst = i.OutputSimd128Register().Format(format);
      VRegister lhs = i.InputSimd128Register(0).Format(format);
      VRegister rhs = i.InputSimd128Register(1).Format(format);
      // f64x2.pmax(lhs, rhs)
      // = v128.bitselect(rhs, lhs, f64x2.gt(rhs, lhs))
      __ Fcmgt(dst, rhs, lhs);
      __ Bsl(dst.V16B(), rhs.V16B(), lhs.V16B());
      break;
    }
      SIMD_UNOP_CASE(kArm64F32x4SConvertI32x4, Scvtf, 4S);
      SIMD_UNOP_CASE(kArm64F32x4UConvertI32x4, Ucvtf, 4S);
    case kArm64FMulElement: {
      VectorFormat s_f =
          ScalarFormatFromLaneSize(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat v_f = VectorFormatFillQ(s_f);
      DCHECK(v_f == kFormat4S || v_f == kFormat2D);
      __ Fmul(i.OutputSimd128Register().Format(v_f),
              i.InputSimd128Register(0).Format(v_f),
              i.InputSimd128Register(1).Format(s_f), i.InputInt8(2));
      break;
    }
    case kArm64IExtractLane: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      Register dst =
          f == kFormat2D ? i.OutputRegister64() : i.OutputRegister32();
      __ Mov(dst, i.InputSimd128Register(0).Format(f), i.InputInt8(1));
      break;
    }
    case kArm64IReplaceLane: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f),
                src1 = i.InputSimd128Register(0).Format(f);
      Register src2 =
          f == kFormat2D ? i.InputRegister64(2) : i.InputRegister32(2);
      if (dst != src1) {
        __ Mov(dst, src1);
      }
      __ Mov(dst, i.InputInt8(1), src2);
      break;
    }
      SIMD_BINOP_LANE_SIZE_CASE(kArm64SShl, Sshl);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64UShl, Ushl);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IAdd, Add);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64ISub, Sub);
      SIMD_CM_G_CASE(kArm64IEq, eq);
    case kArm64INe: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f);
      if (instr->InputCount() == 1) {
        __ Cmeq(dst, i.InputSimd128Register(0).Format(f), 0);
      } else {
        __ Cmeq(dst, i.InputSimd128Register(0).Format(f),
                i.InputSimd128Register(1).Format(f));
      }
      __ Mvn(dst, dst);
      break;
    }
      SIMD_CM_L_CASE(kArm64ILtS, lt);
      SIMD_CM_L_CASE(kArm64ILeS, le);
      SIMD_CM_G_CASE(kArm64IGtS, gt);
      SIMD_CM_G_CASE(kArm64IGeS, ge);
    case kArm64I64x2BitMask: {
      __ I64x2BitMask(i.OutputRegister32(), i.InputSimd128Register(0));
      break;
    }
      SIMD_UNOP_CASE(kArm64I32x4SConvertF32x4, Fcvtzs, 4S);
      SIMD_UNOP_CASE(kArm64I32x4UConvertF32x4, Fcvtzu, 4S);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IGtU, Cmhi);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IGeU, Cmhs);
    case kArm64I32x4BitMask: {
      __ I32x4BitMask(i.OutputRegister32(), i.InputSimd128Register(0));
      break;
    }
    case kArm64IMul: {
      uint32_t lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      if (lane_size == 64) {
        CpuFeatureScope scope(masm(), SVE2);
        __ Mul(i.OutputSimd128Register().Z().VnD(),
               i.InputSimd128Register(0).Z().VnD(),
               i.InputSimd128Register(1).Z().VnD());
      } else {
        VectorFormat format = VectorFormatFillQ(lane_size);
        __ Mul(i.OutputSimd128Register().Format(format),
               i.InputSimd128Register(0).Format(format),
               i.InputSimd128Register(1).Format(format));
      }
      break;
    }
    case kArm64IAddv: {
      uint32_t lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      VectorFormat dst_f = ScalarFormatFromLaneSize(lane_size);
      VectorFormat src_f = VectorFormatFillQ(lane_size);
      __ Addv(i.OutputSimd128Register().Format(dst_f),
              i.InputSimd128Register(0).Format(src_f));
      break;
    }
    case kArm64IAddp: {
      uint32_t lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      DCHECK_NE(lane_size, 64);
      VectorFormat f = VectorFormatFillQ(lane_size);
      __ Addp(i.OutputSimd128Register().Format(f),
              i.InputSimd128Register(0).Format(f),
              i.InputSimd128Register(1).Format(f));
      break;
    }
    case kArm64IAddpScalar: {
      __ Addp(i.OutputSimd128Register().D(), i.InputSimd128Register(0).V2D());
      break;
    }
    case kArm64FAddp: {
      uint32_t lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      VectorFormat f = VectorFormatFillQ(lane_size);
      __ Faddp(i.OutputSimd128Register().Format(f),
               i.InputSimd128Register(0).Format(f),
               i.InputSimd128Register(1).Format(f));
      break;
    }
    case kArm64FAddpScalar: {
      uint32_t lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      if (lane_size == 64) {
        __ Faddp(i.OutputSimd128Register().D(),
                 i.InputSimd128Register(0).V2D());
      } else if (lane_size == 32) {
        __ Faddp(i.OutputSimd128Register().S(),
                 i.InputSimd128Register(0).V2S());
      } else {
        UNIMPLEMENTED();
      }
      break;
    }
    case kArm64I32x4DotI8x16AddS: {
      DCHECK(CpuFeatures::IsSupported(DOTPROD));
      CpuFeatureScope scope(masm(), DOTPROD);

      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(2));
      __ Sdot(i.OutputSimd128Register().V4S(), i.InputSimd128Register(0).V16B(),
              i.InputSimd128Register(1).V16B());
      break;
    }
    case kArm64I32x4DotI8x16AddU: {
      DCHECK(CpuFeatures::IsSupported(DOTPROD));
      CpuFeatureScope scope(masm(), DOTPROD);

      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(2));
      __ Udot(i.OutputSimd128Register().V4S(), i.InputSimd128Register(0).V16B(),
              i.InputSimd128Register(1).V16B());
      break;
    }
    case kArm64IExtractLaneU: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      __ Umov(i.OutputRegister32(), i.InputSimd128Register(0).Format(f),
              i.InputInt8(1));
      break;
    }
    case kArm64IExtractLaneS: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      __ Smov(i.OutputRegister32(), i.InputSimd128Register(0).Format(f),
              i.InputInt8(1));
      break;
    }
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IAddSatS, Sqadd);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64ISubSatS, Sqsub);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64IAddSatU, Uqadd);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64ISubSatU, Uqsub);
      SIMD_BINOP_CASE(kArm64I16x8Q15MulRSatS, Sqrdmulh, 8H);
    case kArm64I16x8BitMask: {
      __ I16x8BitMask(i.OutputRegister32(), i.InputSimd128Register(0));
      break;
    }
    case kArm64I8x16BitMask: {
      VRegister temp = NoVReg;

      if (CpuFeatures::IsSupported(PMULL1Q)) {
        temp = i.TempSimd128Register(0);
      }

      __ I8x16BitMask(i.OutputRegister32(), i.InputSimd128Register(0), temp);
      break;
    }
    case kArm64S128Const: {
      uint64_t imm1 = make_uint64(i.InputUint32(1), i.InputUint32(0));
      uint64_t imm2 = make_uint64(i.InputUint32(3), i.InputUint32(2));
      __ Movi(i.OutputSimd128Register().V16B(), imm2, imm1);
      break;
    }
      SIMD_BINOP_CASE(kArm64S128And, And, 16B);
      SIMD_BINOP_CASE(kArm64S128Or, Orr, 16B);
      SIMD_BINOP_CASE(kArm64S128Xor, Eor, 16B);
      SIMD_UNOP_CASE(kArm64S128Not, Mvn, 16B);
    case kArm64S128Dup: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f),
                src = i.InputSimd128Register(0).Format(f);
      int lane_count = LaneCountFromFormat(f);
      int lane_idx = i.InputInt32(1);
      DCHECK_GT(lane_count, static_cast<unsigned>(lane_idx));
      __ Dup(dst, src, lane_idx % lane_count);
      break;
    }
      SIMD_DESTRUCTIVE_BINOP_CASE(kArm64S128Select, Bsl, 16B);
    case kArm64S128AndNot:
      if (instr->InputAt(1)->IsImmediate()) {
        VectorFormat f =
            VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
        VRegister dst = i.OutputSimd128Register().Format(f);
        DCHECK_EQ(dst, i.InputSimd128Register(0).Format(f));
        __ Bic(dst, i.InputInt32(1), i.InputInt8(2));
      } else {
        __ Bic(i.OutputSimd128Register().V16B(),
               i.InputSimd128Register(0).V16B(),
               i.InputSimd128Register(1).V16B());
      }
      break;
    case kArm64S128OrNot:
      __ Orn(i.OutputSimd128Register().V16B(), i.InputSimd128Register(0).V16B(),
             i.InputSimd128Register(1).V16B());
      break;
    case kArm64Saddw: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Saddw(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(ta),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Saddw2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Saddw2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(ta),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Uaddw: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Uaddw(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(ta),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Uaddw2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Uaddw2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(ta),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Saddl: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Saddl(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(tb),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Saddl2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Saddl2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(tb),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Uaddl: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Uaddl(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(tb),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Uaddl2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Uaddl2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(tb),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Ssubw: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Ssubw(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(ta),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Ssubw2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Ssubw2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(ta),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Usubw: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Usubw(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(ta),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Usubw2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Usubw2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(ta),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Ssubl: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Ssubl(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(tb),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Ssubl2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Ssubl2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(tb),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Usubl: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatHalfWidth(ta);
      __ Usubl(i.OutputSimd128Register().Format(ta),
               i.InputSimd128Register(0).Format(tb),
               i.InputSimd128Register(1).Format(tb));
      break;
    }
    case kArm64Usubl2: {
      VectorFormat ta =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VectorFormat tb = VectorFormatFillQ(VectorFormatHalfWidth(ta));
      __ Usubl2(i.OutputSimd128Register().Format(ta),
                i.InputSimd128Register(0).Format(tb),
                i.InputSimd128Register(1).Format(tb));
      break;
    }
      SIMD_BINOP_LANE_SIZE_CASE(kArm64Shadd, Shadd);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64Uhadd, Uhadd);
    case kArm64Ssra: {
      int8_t laneSize = LaneSizeBits(LaneSizeField::decode(opcode));
      VectorFormat f = VectorFormatFillQ(laneSize);
      int8_t mask = laneSize - 1;
      VRegister dst = i.OutputSimd128Register().Format(f);
      DCHECK_EQ(dst, i.InputSimd128Register(0).Format(f));
      __ Ssra(dst, i.InputSimd128Register(1).Format(f), i.InputInt8(2) & mask);
      break;
    }
    case kArm64Usra: {
      int8_t laneSize = LaneSizeBits(LaneSizeField::decode(opcode));
      VectorFormat f = VectorFormatFillQ(laneSize);
      int8_t mask = laneSize - 1;
      VRegister dst = i.OutputSimd128Register().Format(f);
      DCHECK_EQ(dst, i.InputSimd128Register(0).Format(f));
      __ Usra(dst, i.InputSimd128Register(1).Format(f), i.InputUint8(2) & mask);
      break;
    }
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128UnzipLeft, Uzp1);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128UnzipRight, Uzp2);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128ZipLeft, Zip1);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128ZipRight, Zip2);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128TransposeLeft, Trn1);
      SIMD_BINOP_LANE_SIZE_CASE(kArm64S128TransposeRight, Trn2);
      SIMD_LOW_BINOP_LANE_SIZE_CASE(kArm64S128LowZipRight, Zip2);
      SIMD_LOW_BINOP_LANE_SIZE_CASE(kArm64S128LowUnzipLeft, Uzp1);
      SIMD_LOW_BINOP_LANE_SIZE_CASE(kArm64S128LowUnzipRight, Uzp2);
    case kArm64S128Tbl1: {
      __ Tbl(i.OutputSimd128Register().V16B(), i.InputSimd128Register(0).V16B(),
             i.InputSimd128Register(1).V16B());
      break;
    }
    case kArm64I8x16Shuffle: {
      Simd128Register dst = i.OutputSimd128Register().V16B(),
                      src0 = i.InputSimd128Register(0).V16B(),
                      src1 = i.InputSimd128Register(1).V16B();
      // Unary shuffle table is in src0, binary shuffle table is in src0, src1,
      // which must be consecutive.
      if (src0 != src1) {
        DCHECK(AreConsecutive(src0, src1));
      }

      int64_t imm1 = make_uint64(i.InputInt32(3), i.InputInt32(2));
      int64_t imm2 = make_uint64(i.InputInt32(5), i.InputInt32(4));
      DCHECK_EQ(0, (imm1 | imm2) & (src0 == src1 ? 0xF0F0F0F0F0F0F0F0
                                                 : 0xE0E0E0E0E0E0E0E0));

      UseScratchRegisterScope scope(masm());
      VRegister temp = scope.AcquireV(kFormat16B);
      __ Movi(temp, imm2, imm1);

      if (src0 == src1) {
        __ Tbl(dst, src0, temp.V16B());
      } else {
        __ Tbl(dst, src0, src1, temp.V16B());
      }
      break;
    }
    case kArm64S128Extract: {
      Simd128Register dst = i.OutputSimd128Register().V16B(),
                      src0 = i.InputSimd128Register(0).V16B(),
                      src1 = i.InputSimd128Register(1).V16B();
      __ Ext(dst, src0, src1, i.InputInt4(2));
      break;
    }
      SIMD_UNOP_LANE_SIZE_CASE(kArm64S128Rev16, Rev16);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64S128Rev32, Rev32);
      SIMD_UNOP_LANE_SIZE_CASE(kArm64S128Rev64, Rev64);
    case kArm64S128ExtractNarrow: {
      VectorFormat dst_f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      DCHECK_EQ(VectorLengthField::decode(opcode), VectorLength::kV64);
      dst_f = VectorFormatHalfLanes(dst_f);
      VectorFormat src_f = VectorFormatDoubleWidth(dst_f);
      __ Xtn(i.OutputSimd128Register().Format(dst_f),
             i.InputSimd128Register(0).Format(src_f));
      break;
    }
    case kArm64LoadSplat: {
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      __ ld1r(i.OutputSimd128Register().Format(f), i.MemoryOperand(0));
      break;
    }
    case kArm64Cpy: {
      DCHECK(CpuFeatures::IsSupported(MOPS));
      CpuFeatureScope feature_scope(masm(), MOPS);
      Register dst = i.InputRegister64(0);
      Register src = i.InputRegister64(1);
      Register num_bytes = i.InputRegister64(2);
      __ Cpy(dst, src, num_bytes);
      break;
    }
    case kArm64Set: {
      DCHECK(CpuFeatures::IsSupported(MOPS));
      CpuFeatureScope feature_scope(masm(), MOPS);
      Register dst = i.InputRegister64(0);
      Register value = i.InputRegister64(1);
      Register num_bytes = i.InputRegister64(2);
      // The set instructions take the 'num_bytes' and 'value' operands in
      // reverse order.
      __ Set(dst, num_bytes, value);
      break;
    }
    case kArm64LoadLane: {
      DCHECK_EQ(i.OutputSimd128Register(), i.InputSimd128Register(0));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      int laneidx = i.InputInt8(1);
      __ ld1(i.OutputSimd128Register().Format(f), laneidx, i.MemoryOperand(2));
      break;
    }
    case kArm64StoreLane: {
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      int laneidx = i.InputInt8(1);
      __ st1(i.InputSimd128Register(0).Format(f), laneidx, i.MemoryOperand(2));
      break;
    }
    case kArm64S128LoadPairDeinterleave: {
      DCHECK_EQ(i.OutputCount(), 2);
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      __ Ld2(i.OutputSimd128Register(0).Format(f),
             i.OutputSimd128Register(1).Format(f), i.MemoryOperand(0));
      break;
    }
    case kArm64V128AnyTrue: {
      UseScratchRegisterScope scope(masm());
      // For AnyTrue, the format does not matter; also, we would like to avoid
      // an expensive horizontal reduction.
      VRegister temp = scope.AcquireV(kFormat4S);
      __ Umaxp(temp, i.InputSimd128Register(0).V4S(),
               i.InputSimd128Register(0).V4S());
      __ Fmov(i.OutputRegister64(), temp.D());
      __ Cmp(i.OutputRegister64(), 0);
      __ Cset(i.OutputRegister32(), ne);
      break;
    }
    case kArm64S128MoveReg: {
      Simd128Register dst = i.OutputSimd128Register().V16B(),
                      src = i.InputSimd128Register(0).V16B();
      DCHECK_NE(dst, src);
      __ Mov(dst, src);
      break;
    }
    case kArm64S128MoveLane: {
      VectorFormat f =
          VectorFormatFillQ(LaneSizeBits(LaneSizeField::decode(opcode)));
      VRegister dst = i.OutputSimd128Register().Format(f),
                src1 = i.InputSimd128Register(1).Format(f);
      DCHECK_EQ(dst, i.InputSimd128Register(0).Format(f));
      int from = i.InputInt32(2);
      int to = i.InputInt32(3);
      __ Mov(dst, to, src1, from);
      break;
    }
    case kArm64AllTrue: {
      int lane_size = LaneSizeBits(LaneSizeField::decode(opcode));
      if (lane_size == 64) {
        __ I64x2AllTrue(i.OutputRegister32(), i.InputSimd128Register(0));
      } else {
        VectorFormat format = VectorFormatFillQ(lane_size);
        UseScratchRegisterScope scope(masm());
        VRegister temp = scope.AcquireV(ScalarFormatFromLaneSize(lane_size));
        __ Uminv(temp, i.InputSimd128Register(0).Format(format));
        __ Umov(i.OutputRegister32(), temp, 0);
        __ Cmp(i.OutputRegister32(), 0);
        __ Cset(i.OutputRegister32(), ne);
      }
      break;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
  }
  return kSuccess;
}

#undef SIMD_SHIFT_IMM_CASE
#undef SIMD_UNOP_CASE
#undef SIMD_UNOP_LANE_SIZE_CASE
#undef SIMD_LOW_NARROWING_CASE
#undef SIMD_HIGH_NARROWING_CASE
#undef SIMD_LOW_NARROWING_BINOP_CASE
#undef SIMD_HIGH_NARROWING_BINOP_CASE
#undef SIMD_SHIFT_LEFT_LONG_CASE
#undef SIMD_BINOP_CASE
#undef SIMD_BINOP_LANE_SIZE_CASE
#undef SIMD_LOW_BINOP_LANE_SIZE_CASE
#undef SIMD_DESTRUCTIVE_BINOP_CASE
#undef SIMD_DESTRUCTIVE_BINOP_LANE_SIZE_CASE
#undef SIMD_REDUCE_OP_CASE

// Assemble branches after this instruction.
void CodeGenerator::AssembleArchBranch(Instruction* instr, BranchInfo* branch) {
  Arm64OperandConverter i(this, instr);
  Label* tlabel = branch->true_label;
  Label* flabel = branch->false_label;
  FlagsCondition condition = branch->condition;
  ArchOpcode opcode = instr->arch_opcode();

  if (opcode == kArm64CompareAndBranch32) {
    switch (condition) {
      case kEqual:
        __ Cbz(i.InputRegister32(0), tlabel);
        break;
      case kNotEqual:
        __ Cbnz(i.InputRegister32(0), tlabel);
        break;
      default:
        UNREACHABLE();
    }
  } else if (opcode == kArm64CompareAndBranch) {
    switch (condition) {
      case kEqual:
        __ Cbz(i.InputRegister64(0), tlabel);
        break;
      case kNotEqual:
        __ Cbnz(i.InputRegister64(0), tlabel);
        break;
      default:
        UNREACHABLE();
    }
  } else if (opcode == kArm64TestAndBranch32) {
    switch (condition) {
      case kEqual:
        __ Tbz(i.InputRegister32(0), i.InputInt5(1), tlabel);
        break;
      case kNotEqual:
        __ Tbnz(i.InputRegister32(0), i.InputInt5(1), tlabel);
        break;
      default:
        UNREACHABLE();
    }
  } else if (opcode == kArm64TestAndBranch) {
    switch (condition) {
      case kEqual:
        __ Tbz(i.InputRegister64(0), i.InputInt6(1), tlabel);
        break;
      case kNotEqual:
        __ Tbnz(i.InputRegister64(0), i.InputInt6(1), tlabel);
        break;
      default:
        UNREACHABLE();
    }
  } else {
    Condition cc = FlagsConditionToCondition(condition);
    if (CpuFeatures::IsSupported(HBC) && branch->hinted) {
      CpuFeatureScope scope(masm(), HBC);
      __ Bc(cc, tlabel);
    } else {
      __ B(cc, tlabel);
    }
  }
  if (!branch->fallthru) __ B(flabel);  // no fallthru to flabel.
}

void CodeGenerator::AssembleArchDeoptBranch(Instruction* instr,
                                            BranchInfo* branch) {
  AssembleArchBranch(instr, branch);
}

void CodeGenerator::AssembleArchJumpRegardlessOfAssemblyOrder(
    RpoNumber target) {
  __ B(GetLabel(target));
}

#if V8_ENABLE_WEBASSEMBLY
void CodeGenerator::AssembleArchTrap(Instruction* instr,
                                     FlagsCondition condition) {
  auto ool = zone()->New<WasmOutOfLineTrap>(this, instr);
  BranchInfo branch;
  branch.condition = condition;
  branch.true_label = ool->entry();
  branch.false_label = nullptr;
  // Assume traps aren't taken, so they're consistent.
  branch.hinted = true;
  branch.fallthru = true;
  AssembleArchBranch(instr, &branch);
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Assemble boolean materializations after this instruction.
void CodeGenerator::AssembleArchBoolean(Instruction* instr,
                                        FlagsCondition condition) {
  Arm64OperandConverter i(this, instr);

  // Materialize a full 64-bit 1 or 0 value. The result register is always the
  // last output of the instruction.
  DCHECK_NE(0u, instr->OutputCount());
  Register reg = i.OutputRegister(instr->OutputCount() - 1);
  Condition cc = FlagsConditionToCondition(condition);
  __ Cset(reg, cc);
}

// Mnemonic  Meaning (INT)           Meaning (FP)            Condition flags
// EQ        Equal                   Equal                   Z == 1
// NE        Not equal               Not equal or unordered  Z == 0
// CS or HS  Carry set               >= or unordered         C == 1
// CC or LO  Carry clear             <                       C == 0
// MI        Minus, negative         <                       N == 1
// PL        Plus, positive or zero  >= or unordered         N == 0
// VS        Overflow                Unordered               V == 1
// VC        No overflow             Ordered                 V == 0
// HI        Unsigned >              > or unordered          C ==1 && Z == 0
// LS        Unsigned <=             < or equal              !(C ==1 && Z ==0)
// GE        Signed >=               > or equal              N == V
// LT        Signed <                < or unordered          N! = V
// GT        Signed >=               >                       Z == 0 && N == V
// LE        Signed <=               <= or unordered         !(Z == 0 && N == V)
// AL        Always                  Always                  Any
// NV        Always                  Always                  Any

// Given condition, return a value for nzcv which represents it. This is used
// for the default condition for ccmp.
inline StatusFlags ConditionToDefaultFlags(Condition condition) {
  switch (condition) {
    default:
      UNREACHABLE();
    case eq:
      return ZFlag;  // Z == 1
    case ne:
      return NoFlag;  // Z == 0
    case hs:
      return CFlag;  // C == 1
    case lo:
      return NoFlag;  // C == 0
    case mi:
      return NFlag;  // N == 1
    case pl:
      return NoFlag;  // N == 0
    case vs:
      return VFlag;  // V == 1
    case vc:
      return NoFlag;  // V == 0
    case hi:
      return CFlag;  // C == 1 && Z == 0
    case ls:
      return NoFlag;  // C == 0 || Z == 1
    case ge:
      return NoFlag;  // N == V
    case lt:
      return NFlag;  // N != V
    case gt:
      return NoFlag;  // Z == 0 && N == V
    case le:
      return ZFlag;  // Z == 1 || N != V
  }
}

void AssembleConditionalCompareChain(Instruction* instr, int64_t num_ccmps,
                                     size_t ccmp_base_index,
                                     CodeGenerator* gen) {
  Arm64OperandConverter i(gen, instr);
  // The first two, or three operands are the compare that begins the chain.
  // These operands are used when the first compare, the one with the
  // continuation attached, is generated.
  // Then, each five provide:
  //  - cmp opcode
  //  - compare lhs
  //  - compare rhs
  //  - default flags
  //  - user condition
  for (unsigned n = 0; n < num_ccmps; ++n) {
    size_t opcode_index = ccmp_base_index + kCcmpOffsetOfOpcode;
    size_t compare_lhs_index = ccmp_base_index + kCcmpOffsetOfLhs;
    size_t compare_rhs_index = ccmp_base_index + kCcmpOffsetOfRhs;
    size_t default_condition_index =
        ccmp_base_index + kCcmpOffsetOfDefaultFlags;
    size_t compare_condition_index =
        ccmp_base_index + kCcmpOffsetOfCompareCondition;
    ccmp_base_index += kNumCcmpOperands;
    DCHECK_LT(ccmp_base_index, instr->InputCount() - 1);

    InstructionCode code = static_cast<InstructionCode>(
        i.ToConstant(instr->InputAt(opcode_index)).ToInt64());

    FlagsCondition default_condition = static_cast<FlagsCondition>(
        i.ToConstant(instr->InputAt(default_condition_index)).ToInt64());

    StatusFlags default_flags =
        ConditionToDefaultFlags(FlagsConditionToCondition(default_condition));

    FlagsCondition compare_condition = static_cast<FlagsCondition>(
        i.ToConstant(instr->InputAt(compare_condition_index)).ToInt64());

    if (code == kArm64Cmp) {
      gen->masm()->Ccmp(i.InputRegister64(compare_lhs_index),
                        i.InputOperand64(compare_rhs_index), default_flags,
                        FlagsConditionToCondition(compare_condition));
    } else if (code == kArm64Cmp32) {
      gen->masm()->Ccmp(i.InputRegister32(compare_lhs_index),
                        i.InputOperand32(compare_rhs_index), default_flags,
                        FlagsConditionToCondition(compare_condition));
    } else if (code == kArm64Float64Cmp) {
      gen->masm()->Fccmp(i.InputFloat64OrFPZeroRegister(compare_lhs_index),
                         i.InputFloat64OrFPZeroRegister(compare_rhs_index),
                         default_flags,
                         FlagsConditionToCondition(compare_condition));
    } else {
      DCHECK_EQ(code, kArm64Float32Cmp);
      gen->masm()->Fccmp(i.InputFloat32OrFPZeroRegister(compare_lhs_index),
                         i.InputFloat32OrFPZeroRegister(compare_rhs_index),
                         default_flags,
                         FlagsConditionToCondition(compare_condition));
    }
  }
}

#if V8_ENABLE_WEBASSEMBLY
void CodeGenerator::AssembleArchConditionalTrap(Instruction* instr,
                                                FlagsCondition condition) {
  DCHECK_GE(instr->InputCount(), 6);
  Arm64OperandConverter i(this, instr);
  // Input ordering:
  // > InputCount - 1: trap id.
  // > InputCount - 2: number of ccmps.
  // > InputCount - 3: branch condition.
  size_t num_ccmps_index =
      instr->InputCount() - kConditionalTrapEndOffsetOfNumCcmps;
  int64_t num_ccmps = i.ToConstant(instr->InputAt(num_ccmps_index)).ToInt64();
  size_t ccmp_base_index = instr->InputCount() -
                           kConditionalTrapEndOffsetOfCondition -
                           kNumCcmpOperands * num_ccmps;
  AssembleConditionalCompareChain(instr, num_ccmps, ccmp_base_index, this);
  Condition cc = FlagsConditionToCondition(condition);
  auto ool = zone()->New<WasmOutOfLineTrap>(this, instr);
  Label* tlabel = ool->entry();
  // Assume traps aren't taken, so they're consistent.
  if (CpuFeatures::IsSupported(HBC)) {
    CpuFeatureScope scope(masm(), HBC);
    __ Bc(cc, tlabel);
  } else {
    __ B(cc, tlabel);
  }
}

#endif  // V8_ENABLE_WEBASSEMBLY

void CodeGenerator::AssembleArchConditionalBranch(Instruction* instr,
                                                  BranchInfo* branch) {
  DCHECK_GE(instr->InputCount(), 6);
  Arm64OperandConverter i(this, instr);
  // Input ordering:
  // > InputCount - 1: false block.
  // > InputCount - 2: true block.
  // > InputCount - 3: number of ccmps.
  // > InputCount - 4: branch condition.
  size_t num_ccmps_index =
      instr->InputCount() - kConditionalBranchEndOffsetOfNumCcmps;
  int64_t num_ccmps = i.ToConstant(instr->InputAt(num_ccmps_index)).ToInt64();
  size_t ccmp_base_index = instr->InputCount() -
                           kConditionalBranchEndOffsetOfCondition -
                           kNumCcmpOperands * num_ccmps;
  AssembleConditionalCompareChain(instr, num_ccmps, ccmp_base_index, this);
  Condition cc = FlagsConditionToCondition(branch->condition);
  __ B(cc, branch->true_label);
  if (!branch->fallthru) __ B(branch->false_label);
}

void CodeGenerator::AssembleArchSelect(Instruction* instr,
                                       FlagsCondition condition) {
  Arm64OperandConverter i(this, instr);
  // The result register is always the last output of the instruction.
  size_t output_index = instr->OutputCount() - 1;
  MachineRepresentation rep =
      LocationOperand::cast(instr->OutputAt(output_index))->representation();
  Condition cc = FlagsConditionToCondition(condition);
  // We don't now how many inputs were consumed by the condition, so we have to
  // calculate the indices of the last two inputs.
  DCHECK_GE(instr->InputCount(), 2);
  size_t true_value_index = instr->InputCount() - 2;
  size_t false_value_index = instr->InputCount() - 1;
  if (rep == MachineRepresentation::kFloat32) {
    __ Fcsel(i.OutputFloat32Register(output_index),
             i.InputFloat32OrFPZeroRegister(true_value_index),
             i.InputFloat32OrFPZeroRegister(false_value_index), cc);
  } else if (rep == MachineRepresentation::kFloat64) {
    __ Fcsel(i.OutputFloat64Register(output_index),
             i.InputFloat64OrFPZeroRegister(true_value_index),
             i.InputFloat64OrFPZeroRegister(false_value_index), cc);
  } else if (rep == MachineRepresentation::kWord32) {
    __ Csel(i.OutputRegister32(output_index),
            i.InputOrZeroRegister32(true_value_index),
            i.InputOrZeroRegister32(false_value_index), cc);
  } else {
    DCHECK_EQ(rep, MachineRepresentation::kWord64);
    __ Csel(i.OutputRegister64(output_index),
            i.InputOrZeroRegister64(true_value_index),
            i.InputOrZeroRegister64(false_value_index), cc);
  }
}

void CodeGenerator::AssembleArchBinarySearchSwitch(Instruction* instr) {
  Arm64OperandConverter i(this, instr);
  Register input = i.InputRegister32(0);
  std::vector<std::pair<int32_t, Label*>> cases;
  for (size_t index = 2; index < instr->InputCount(); index += 2) {
    cases.push_back({i.InputInt32(index + 0), GetLabel(i.InputRpo(index + 1))});
  }
  AssembleArchBinarySearchSwitchRange(input, i.InputRpo(1), cases.data(),
                                      cases.data() + cases.size());
}

void CodeGenerator::AssembleArchTableSwitch(Instruction* instr) {
  Arm64OperandConverter i(this, instr);
  UseScratchRegisterScope scope(masm());
  Register input = i.InputRegister64(0);
  size_t const case_count = instr->InputCount() - 2;

  base::Vector<Label*> cases = zone()->AllocateVector<Label*>(case_count);
  for (size_t index = 0; index < case_count; ++index) {
    cases[index] = GetLabel(i.InputRpo(index + 2));
  }
  Label* fallthrough = GetLabel(i.InputRpo(1));
  __ Cmp(input, Immediate(case_count));
  __ B(fallthrough, hs);

  Label* const jump_table = AddJumpTable(cases);
  Register addr = scope.AcquireX();
  __ Adr(addr, jump_table, MacroAssembler::kAdrFar);
  Register offset = scope.AcquireX();
  // Load the 32-bit offset.
  __ Ldrsw(offset, MemOperand(addr, input, LSL, 2));
  // The offset is relative to the address of 'jump_table', so add 'offset'
  // to 'addr' to reconstruct the absolute address.
  __ Add(addr, addr, offset);
  __ Br(addr);
}

void CodeGenerator::AssembleJumpTable(base::Vector<Label*> targets) {
  const size_t jump_table_size = targets.size() * kInt32Size;
  MacroAssembler::BlockPoolsScope no_pool_inbetween(masm(), jump_table_size);
  int table_pos = __ pc_offset();
  for (auto* target : targets) {
    // Store 32-bit pc-relative offsets.
    __ WriteJumpTableEntry(target, table_pos);
  }
}

void CodeGenerator::FinishFrame(Frame* frame) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  // Save FP registers.
  CPURegList saves_fp =
      CPURegList(kDRegSizeInBits, call_descriptor->CalleeSavedFPRegisters());
  int saved_count = saves_fp.Count();
  if (saved_count != 0) {
    DCHECK_EQ(saves_fp.bits(), CPURegList::GetCalleeSavedD().bits());
    // None of V registers are expected to be preserved besides D registers.
    DCHECK(CPURegList::GetCalleeSavedV().IsEmpty());
    frame->AllocateSavedCalleeRegisterSlots(saved_count *
                                            (kDoubleSize / kSystemPointerSize));
  }

  CPURegList saves =
      CPURegList(kXRegSizeInBits, call_descriptor->CalleeSavedRegisters());
  saved_count = saves.Count();
  if (saved_count != 0) {
    frame->AllocateSavedCalleeRegisterSlots(saved_count);
  }
  frame->AlignFrame(16);
}

void CodeGenerator::AssembleConstructFrame() {
  DCHECK(frame_access_state()->has_frame());
  auto call_descriptor = linkage()->GetIncomingDescriptor();
  __ AssertSpAligned();

  // The frame has been previously padded in CodeGenerator::FinishFrame().
  DCHECK_EQ(frame()->GetTotalFrameSlotCount() % 2, 0);
  int required_slots =
      frame()->GetTotalFrameSlotCount() - frame()->GetFixedSlotCount();

  CPURegList saves =
      CPURegList(kXRegSizeInBits, call_descriptor->CalleeSavedRegisters());
  DCHECK_EQ(saves.Count() % 2, 0);
  CPURegList saves_fp =
      CPURegList(kDRegSizeInBits, call_descriptor->CalleeSavedFPRegisters());
  DCHECK_EQ(saves_fp.Count() % 2, 0);
  // The number of return slots should be even after aligning the Frame.
  const int returns = frame()->GetReturnSlotCount();
  DCHECK_EQ(returns % 2, 0);

  // Link the frame
  if (call_descriptor->IsJSFunctionCall()) {
    static_assert(StandardFrameConstants::kFixedFrameSize % 16 == 8);
    DCHECK_EQ(required_slots % 2, 1);
    __ Prologue();
    // Update required_slots count since we have just claimed one extra slot.
    static_assert(MacroAssembler::kExtraSlotClaimedByPrologue == 1);
    required_slots -= MacroAssembler::kExtraSlotClaimedByPrologue;
#if V8_ENABLE_WEBASSEMBLY
  } else if (call_descriptor->IsAnyWasmFunctionCall() ||
             call_descriptor->IsWasmCapiFunction() ||
             call_descriptor->IsWasmImportWrapper() ||
             call_descriptor->IsResumeWasmContinuation() ||
             (call_descriptor->IsCFunctionCall() &&
              info()->GetOutputStackFrameType() == StackFrame::C_WASM_ENTRY)) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.AcquireX();
    __ Mov(scratch,
           StackFrame::TypeToMarker(info()->GetOutputStackFrameType()));
    __ Push<MacroAssembler::kSignLR>(lr, fp, scratch, kWasmImplicitArgRegister);
    static constexpr int kSPToFPDelta = 2 * kSystemPointerSize;
    __ Add(fp, sp, kSPToFPDelta);
    if (call_descriptor->IsWasmCapiFunction()) {
      // The C-API function has one extra slot for the PC.
      required_slots++;
    }
    if (call_descriptor->IsResumeWasmContinuation()) {
      // The stack entry wrapper does not have an instance slot, but we
      // still push it for stack alignment.
      required_slots--;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
  } else if (call_descriptor->kind() == CallDescriptor::kCallCodeObject) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.AcquireX();
    __ Mov(scratch,
           StackFrame::TypeToMarker(info()->GetOutputStackFrameType()));
    __ Push<MacroAssembler::kSignLR>(lr, fp, scratch, padreg);
    static constexpr int kSPToFPDelta = 2 * kSystemPointerSize;
    __ Add(fp, sp, kSPToFPDelta);
    // One of the extra slots has just been claimed when pushing the padreg.
    // We also know that we have at least one slot to claim here, as the typed
    // frame has an odd number of fixed slots, and all other parts of the
    // total frame slots are even, leaving {required_slots} to be odd.
    DCHECK_GE(required_slots, 1);
    required_slots--;
  } else {
    __ Push<MacroAssembler::kSignLR>(lr, fp);
    __ Mov(fp, sp);
  }
  unwinding_info_writer_.MarkFrameConstructed(__ pc_offset());

  // Create OSR entry if applicable
  if (info()->is_osr()) {
    // TurboFan OSR-compiled functions cannot be entered directly.
    __ Abort(AbortReason::kShouldNotDirectlyEnterOsrFunction);

    // Unoptimized code jumps directly to this entrypoint while the
    // unoptimized frame is still on the stack. Optimized code uses OSR values
    // directly from the unoptimized frame. Thus, all that needs to be done is
    // to allocate the remaining stack slots.
    __ RecordComment("-- OSR entrypoint --");
    osr_pc_offset_ = __ pc_offset();
    __ CodeEntry();
    size_t unoptimized_frame_slots = osr_helper()->UnoptimizedFrameSlots();

#ifdef V8_ENABLE_SANDBOX_BOOL
    UseScratchRegisterScope temps(masm());
    uint32_t expected_frame_size =
        static_cast<uint32_t>(osr_helper()->UnoptimizedFrameSlots()) *
            kSystemPointerSize +
        StandardFrameConstants::kFixedFrameSizeFromFp;
    Register scratch = temps.AcquireX();
    __ Add(scratch, sp, expected_frame_size);
    __ Cmp(scratch, fp);
    __ SbxCheck(eq, AbortReason::kOsrUnexpectedStackSize);
#endif  // V8_ENABLE_SANDBOX_BOOL

    DCHECK(call_descriptor->IsJSFunctionCall());
    DCHECK_EQ(unoptimized_frame_slots % 2, 1);
    // One unoptimized frame slot has already been claimed when the actual
    // arguments count was pushed.
    required_slots -=
        unoptimized_frame_slots - MacroAssembler::kExtraSlotClaimedByPrologue;
  }

#if V8_ENABLE_WEBASSEMBLY
  const bool is_js_to_wasm = code_kind() == CodeKind::JS_TO_WASM_FUNCTION;
  DCHECK_GE(required_slots, 0);
  size_t stack_space =
      static_cast<size_t>(required_slots) * kSystemPointerSize +
      GetStackCheckOffset();
  if (is_js_to_wasm || (info()->IsWasm() && stack_space > 4 * KB)) {
    // For WebAssembly functions with big frames we have to do the stack
    // overflow check before we allocate the frame slots. Otherwise we may not
    // have enough space on the stack to call the runtime for the stack
    // overflow.
    // For compiled JS-to-Wasm wrappers, we unconditionally emit a stack check
    // here because they are entered directly from JavaScript without an
    // Ignition bytecode stack check, and may be invoked near stack
    // exhaustion.
    Label done;
    // If the frame is bigger than the stack, we throw the stack overflow
    // exception unconditionally.
    if (stack_space < static_cast<size_t>(v8_flags.stack_size) * KB) {
      UseScratchRegisterScope temps(masm());
      if (stack_space > 0) {
        Register sp_minus_space = temps.AcquireX();
        __ Subs(sp_minus_space, sp, stack_space);
        Register stack_limit = temps.AcquireX();
        __ LoadStackLimit(stack_limit, StackLimitKind::kRealStackLimit);
        __ Ccmp(sp_minus_space, stack_limit, NoFlag, hs);
      } else {
        Register stack_limit = temps.AcquireX();
        __ LoadStackLimit(stack_limit, StackLimitKind::kRealStackLimit);
        __ Cmp(sp, stack_limit);
      }
      __ B(hs, &done);
    }

    if (is_js_to_wasm) {
      __ CallRuntime(Runtime::kThrowStackOverflow);
      // RecordSafepointWithoutTaggedSlots is safe here because no tagged
      // spill slots or parameters have been allocated on the stack frame yet.
      RecordSafepointWithoutTaggedSlots();
      __ AssertUnreachable(AbortReason::kUnexpectedReturnFromThrow);
    } else if (v8_flags.wasm_growable_stacks) {
      CPURegList regs_to_save(kXRegSizeInBits, RegList{});
      regs_to_save.Combine(WasmHandleStackOverflowDescriptor::GapRegister());
      regs_to_save.Combine(
          WasmHandleStackOverflowDescriptor::FrameBaseRegister());
      regs_to_save.Combine(
          WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister());
      for (auto reg : wasm::kGpParamRegisters) regs_to_save.Combine(reg);
      __ PushCPURegList(regs_to_save);
      CPURegList fp_regs_to_save(kQRegSizeInBits, DoubleRegList{});
      for (auto reg : wasm::kFpParamRegisters) {
        fp_regs_to_save.Combine(reg.Q());
      }
      __ PushCPURegList(fp_regs_to_save);
      __ Mov(WasmHandleStackOverflowDescriptor::GapRegister(), stack_space);
      __ Add(WasmHandleStackOverflowDescriptor::FrameBaseRegister(), fp,
             Operand((call_descriptor->ParameterSlotCount() +
                      call_descriptor->ReturnSlotCount()) *
                         kSystemPointerSize +
                     CommonFrameConstants::kFixedFrameSizeAboveFp));
      __ Mov(WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister(),
             call_descriptor->ParameterSlotCount() * kSystemPointerSize);
      __ Call(static_cast<Address>(Builtin::kWasmHandleStackOverflow),
              RelocInfo::WASM_STUB_CALL);
      // If the call successfully grew the stack, we don't expect it to have
      // allocated any heap objects or otherwise triggered any GC.
      // If it was not able to grow the stack, it may have triggered a GC when
      // allocating the stack overflow exception object, but the call did not
      // return in this case.
      // So either way, we can just ignore any references and record an empty
      // safepoint here.
      RecordSafepointWithoutTaggedSlots();
      __ PopCPURegList(fp_regs_to_save);
      __ PopCPURegList(regs_to_save);
    } else {
      __ Call(static_cast<intptr_t>(Builtin::kWasmStackOverflow),
              RelocInfo::WASM_STUB_CALL);
      // The call does not return, hence we can ignore any references and just
      // define an empty safepoint.
      RecordSafepointWithoutTaggedSlots();
      if (v8_flags.debug_code) __ Brk(0);
    }
    __ Bind(&done);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  // Skip callee-saved slots, which are pushed below.
  required_slots -= saves.Count();
  required_slots -= saves_fp.Count();
  required_slots -= returns;

  __ Claim(required_slots);

  // Save FP registers.
  DCHECK_IMPLIES(saves_fp.Count() != 0,
                 saves_fp.bits() == CPURegList::GetCalleeSavedD().bits());
  // None of V registers are expected to be preserved besides D registers.
  DCHECK(CPURegList::GetCalleeSavedV().IsEmpty());
  __ PushCPURegList(saves_fp);

  // Save registers.
  __ PushCPURegList(saves);

  if (returns != 0) {
    __ Claim(returns);
  }

  for (int spill_slot : frame()->tagged_slots()) {
    FrameOffset offset = frame_access_state()->GetFrameOffset(spill_slot);
    DCHECK(offset.from_frame_pointer());
    __ Str(xzr, MemOperand(fp, offset.offset()));
  }
}

void CodeGenerator::AssembleReturn(InstructionOperand* additional_pop_count) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  const int returns = RoundUp(frame()->GetReturnSlotCount(), 2);
  if (returns != 0) {
    __ Drop(returns);
  }

  // Restore registers.
  CPURegList saves =
      CPURegList(kXRegSizeInBits, call_descriptor->CalleeSavedRegisters());
  __ PopCPURegList(saves);

  // Restore fp registers.
  CPURegList saves_fp =
      CPURegList(kDRegSizeInBits, call_descriptor->CalleeSavedFPRegisters());
  __ PopCPURegList(saves_fp);

  unwinding_info_writer_.MarkBlockWillExit();

  const int parameter_slots =
      static_cast<int>(call_descriptor->ParameterSlotCount());
  Arm64OperandConverter g(this, nullptr);

  // {aditional_pop_count} is only greater than zero if {parameter_slots = 0}.
  // Check RawMachineAssembler::PopAndReturn.
  if (parameter_slots != 0) {
    if (additional_pop_count->IsImmediate()) {
      DCHECK_EQ(g.ToConstant(additional_pop_count).ToInt32(), 0);
    } else if (v8_flags.debug_code) {
      __ cmp(g.ToRegister(additional_pop_count), Operand(0));
      __ Assert(eq, AbortReason::kUnexpectedAdditionalPopValue);
    }
  }


  Register argc_reg = x3;
  // Functions with JS linkage have at least one parameter (the receiver).
  // If {parameter_slots} == 0, it means it is a builtin with
  // kDontAdaptArgumentsSentinel, which takes care of JS arguments popping
  // itself.
  const bool drop_jsargs = parameter_slots != 0 &&
                           frame_access_state()->has_frame() &&
                           call_descriptor->IsJSFunctionCall();
  if (call_descriptor->IsCFunctionCall()) {
    AssembleDeconstructFrame();
  } else if (frame_access_state()->has_frame()) {
    // Canonicalize JSFunction return sites for now unless they have an variable
    // number of stack slot pops.
    if (additional_pop_count->IsImmediate() &&
        g.ToConstant(additional_pop_count).ToInt32() == 0) {
      if (return_label_.is_bound()) {
        __ B(&return_label_);
        return;
      } else {
        __ Bind(&return_label_);
      }
    }
    if (drop_jsargs) {
      // Get the actual argument count.
      DCHECK(!call_descriptor->CalleeSavedRegisters().has(argc_reg));
      __ Ldr(argc_reg, MemOperand(fp, StandardFrameConstants::kArgCOffset));
    }
    AssembleDeconstructFrame();
  }

  if (drop_jsargs) {
    // We must pop all arguments from the stack (including the receiver). This
    // number of arguments is given by max(1 + argc_reg, parameter_slots).
    Label argc_reg_has_final_count;
    DCHECK(!call_descriptor->CalleeSavedRegisters().has(argc_reg));
    if (parameter_slots > 1) {
      __ Cmp(argc_reg, Operand(parameter_slots));
      __ B(&argc_reg_has_final_count, ge);
      __ Mov(argc_reg, Operand(parameter_slots));
      __ Bind(&argc_reg_has_final_count);
    }
    __ DropArguments(argc_reg);
  } else if (additional_pop_count->IsImmediate()) {
    int additional_count = g.ToConstant(additional_pop_count).ToInt32();
    __ DropArguments(parameter_slots + additional_count);
  } else if (parameter_slots == 0) {
    __ DropArguments(g.ToRegister(additional_pop_count));
  } else {
    // {additional_pop_count} is guaranteed to be zero if {parameter_slots !=
    // 0}. Check RawMachineAssembler::PopAndReturn.
    __ DropArguments(parameter_slots);
  }
  __ AssertSpAligned();
  __ Ret();
}

void CodeGenerator::FinishCode() { __ ForceConstantPoolEmissionWithoutJump(); }

void CodeGenerator::PrepareForDeoptimizationExits(
    ZoneDeque<DeoptimizationExit*>* exits) {
  __ ForceConstantPoolEmissionWithoutJump();
  // We are conservative here, reserving sufficient space for the largest deopt
  // kind.
  DCHECK_GE(Deoptimizer::kLazyDeoptExitSize, Deoptimizer::kEagerDeoptExitSize);
  __ CheckVeneerPool(
      false, false,
      static_cast<int>(exits->size()) * Deoptimizer::kLazyDeoptExitSize);

  // Check which deopt kinds exist in this InstructionStream object, to avoid
  // emitting jumps to unused entries. The exits of a kind call its jump, which
  // therefore runs in their unwinding state.
  bool saw_deopt_kind[kDeoptimizeKindCount] = {false};
  UnwindingInfoWriter::State unwinding_states[kDeoptimizeKindCount];
  for (auto exit : *exits) {
    int kind = static_cast<int>(exit->kind());
    saw_deopt_kind[kind] = true;
    unwinding_states[kind] = exit->unwinding_state();
  }

  // Emit the jumps to deoptimization entries.
  UseScratchRegisterScope scope(masm());
  Register scratch = scope.AcquireX();
  static_assert(static_cast<int>(kFirstDeoptimizeKind) == 0);
  for (int i = 0; i < kDeoptimizeKindCount; i++) {
    if (!saw_deopt_kind[i]) continue;
    DeoptimizeKind kind = static_cast<DeoptimizeKind>(i);
    unwinding_info_writer_.RestoreState(__ pc_offset(), unwinding_states[i]);
    __ bind(&jump_deoptimization_entry_labels_[i]);
    __ LoadEntryFromBuiltin(Deoptimizer::GetDeoptimizationEntry(kind), scratch);
    __ Jump(scratch);
  }
}

AllocatedOperand CodeGenerator::Push(InstructionOperand* source) {
  auto rep = LocationOperand::cast(source)->representation();
  int new_slots = RoundUp<2>(ElementSizeInPointers(rep));
  Arm64OperandConverter g(this, nullptr);
  int slot_id = frame_access_state()->GetSPSlotCount() - 1 + new_slots;
  AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
  if (source->IsRegister()) {
    __ Push(padreg, g.ToRegister(source));
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else if (source->IsStackSlot()) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.AcquireX();
    __ Ldr(scratch, g.ToMemOperand(source, masm()));
    __ Push(padreg, scratch);
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else {
    // No push instruction for this operand type. Bump the stack pointer and
    // assemble the move.
    __ Sub(sp, sp, Operand(new_slots * kSystemPointerSize));
    frame_access_state()->IncreaseSPDelta(new_slots);
    AssembleMove(source, &stack_slot);
  }
  temp_slots_ += new_slots;
  return stack_slot;
}

void CodeGenerator::Pop(InstructionOperand* dest, MachineRepresentation rep) {
  int dropped_slots = RoundUp<2>(ElementSizeInPointers(rep));
  Arm64OperandConverter g(this, nullptr);
  if (dest->IsRegister()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ Pop(g.ToRegister(dest), padreg);
  } else if (dest->IsStackSlot()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.AcquireX();
    __ Pop(scratch, padreg);
    __ Str(scratch, g.ToMemOperand(dest, masm()));
  } else {
    int slot_id = frame_access_state()->GetSPSlotCount() - 1;
    AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
    AssembleMove(&stack_slot, dest);
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ Add(sp, sp, Operand(dropped_slots * kSystemPointerSize));
  }
  temp_slots_ -= dropped_slots;
  DCHECK_GE(temp_slots_, 0);
}

void CodeGenerator::PopTempStackSlots() {
  if (temp_slots_ > 0) {
    frame_access_state()->IncreaseSPDelta(-temp_slots_);
    __ Add(sp, sp, Operand(temp_slots_ * kSystemPointerSize));
    temp_slots_ = 0;
  }
}

void CodeGenerator::MoveToTempLocation(InstructionOperand* source,
                                       MachineRepresentation rep) {
  // Must be kept in sync with {MoveTempLocationTo}.
  DCHECK(!source->IsImmediate());
  move_cycle_.temps.emplace(masm());
  auto& temps = *move_cycle_.temps;
  // Temporarily exclude the reserved scratch registers while we pick one to
  // resolve the move cycle. Re-include them immediately afterwards as they
  // might be needed for the move to the temp location.
  temps.Exclude(CPURegList(64, move_cycle_.scratch_regs));
  temps.ExcludeFP(CPURegList(64, move_cycle_.scratch_fp_regs));
  if (!IsFloatingPoint(rep)) {
    if (temps.CanAcquire()) {
      Register scratch = move_cycle_.temps->AcquireX();
      move_cycle_.scratch_reg.emplace(scratch);
    } else if (temps.CanAcquireFP()) {
      // Try to use an FP register if no GP register is available for non-FP
      // moves.
      DoubleRegister scratch = move_cycle_.temps->AcquireD();
      move_cycle_.scratch_reg.emplace(scratch);
    }
  } else if (rep == MachineRepresentation::kFloat32) {
    VRegister scratch = move_cycle_.temps->AcquireS();
    move_cycle_.scratch_reg.emplace(scratch);
  } else if (rep == MachineRepresentation::kFloat64) {
    VRegister scratch = move_cycle_.temps->AcquireD();
    move_cycle_.scratch_reg.emplace(scratch);
  } else if (rep == MachineRepresentation::kSimd128) {
    VRegister scratch = move_cycle_.temps->AcquireQ();
    move_cycle_.scratch_reg.emplace(scratch);
  }
  temps.Include(CPURegList(64, move_cycle_.scratch_regs));
  temps.IncludeFP(CPURegList(64, move_cycle_.scratch_fp_regs));
  if (move_cycle_.scratch_reg.has_value()) {
    // A scratch register is available for this rep.
    auto& scratch_reg = *move_cycle_.scratch_reg;
    if (scratch_reg.IsD() && !IsFloatingPoint(rep)) {
      AllocatedOperand scratch(LocationOperand::REGISTER,
                               MachineRepresentation::kFloat64,
                               scratch_reg.code());
      Arm64OperandConverter g(this, nullptr);
      if (source->IsStackSlot()) {
        __ Ldr(g.ToDoubleRegister(&scratch), g.ToMemOperand(source, masm()));
      } else {
        DCHECK(source->IsRegister());
        __ fmov(g.ToDoubleRegister(&scratch), g.ToRegister(source));
      }
    } else {
      AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                               move_cycle_.scratch_reg->code());
      AssembleMove(source, &scratch);
    }
  } else {
    // The scratch registers are blocked by pending moves. Use the stack
    // instead.
    Push(source);
  }
}

void CodeGenerator::MoveTempLocationTo(InstructionOperand* dest,
                                       MachineRepresentation rep) {
  if (move_cycle_.scratch_reg.has_value()) {
    auto& scratch_reg = *move_cycle_.scratch_reg;
    if (!IsFloatingPoint(rep) && scratch_reg.IsD()) {
      // We used a D register to move a non-FP operand, change the
      // representation to correctly interpret the InstructionOperand's code.
      AllocatedOperand scratch(LocationOperand::REGISTER,
                               MachineRepresentation::kFloat64,
                               move_cycle_.scratch_reg->code());
      Arm64OperandConverter g(this, nullptr);
      if (dest->IsStackSlot()) {
        __ Str(g.ToDoubleRegister(&scratch), g.ToMemOperand(dest, masm()));
      } else {
        DCHECK(dest->IsRegister());
        __ fmov(g.ToRegister(dest), g.ToDoubleRegister(&scratch));
      }
    } else {
      AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                               move_cycle_.scratch_reg->code());
      AssembleMove(&scratch, dest);
    }
  } else {
    Pop(dest, rep);
  }
  // Restore the default state to release the {UseScratchRegisterScope} and to
  // prepare for the next cycle.
  move_cycle_ = MoveCycleState();
}

void CodeGenerator::SetPendingMove(MoveOperands* move) {
  auto move_type = MoveType::InferMove(&move->source(), &move->destination());
  if (move_type == MoveType::kStackToStack) {
    Arm64OperandConverter g(this, nullptr);
    MemOperand src = g.ToMemOperand(&move->source(), masm());
    MemOperand dst = g.ToMemOperand(&move->destination(), masm());
    UseScratchRegisterScope temps(masm());
    if (move->source().IsSimd128StackSlot() &&
        move->destination().IsSimd128StackSlot()) {
      VRegister temp = temps.AcquireQ();
      move_cycle_.scratch_fp_regs.set(temp);
    } else {
      Register temp = temps.AcquireX();
      move_cycle_.scratch_regs.set(temp);
    }
    int64_t src_offset = src.offset();
    unsigned src_size_log2 = CalcLSDataSizeLog2(LDR_x);
    int64_t dst_offset = dst.offset();
    unsigned dst_size_log2 = CalcLSDataSizeLog2(STR_x);
    // Offset doesn't fit into the immediate field so the assembler will emit
    // two instructions and use a second temp register.
    if ((src.IsImmediateOffset() &&
         !internal::Assembler::IsImmLSScaled(src_offset, src_size_log2) &&
         !internal::Assembler::IsImmLSUnscaled(src_offset)) ||
        (dst.IsImmediateOffset() &&
         !internal::Assembler::IsImmLSScaled(dst_offset, dst_size_log2) &&
         !internal::Assembler::IsImmLSUnscaled(dst_offset))) {
      Register temp = temps.AcquireX();
      move_cycle_.scratch_regs.set(temp);
    }
  }
}

void CodeGenerator::AssembleMove(InstructionOperand* source,
                                 InstructionOperand* destination) {
  Arm64OperandConverter g(this, nullptr);
  // Helper function to write the given constant to the dst register.
  auto MoveConstantToRegister = [&](Register dst, Constant src) {
    if (src.type() == Constant::kHeapObject) {
      Handle<HeapObject> src_object = src.ToHeapObject();
      RootIndex index;
      if (IsMaterializableFromRoot(src_object, &index)) {
        __ LoadRoot(dst, index);
      } else {
        __ Mov(dst, src_object);
      }
    } else if (src.type() == Constant::kCompressedHeapObject) {
      Handle<HeapObject> src_object = src.ToHeapObject();
      RootIndex index;
      if (IsMaterializableFromRoot(src_object, &index)) {
        __ LoadTaggedRoot(dst, index);
      } else {
        // TODO(v8:8977): Even though this mov happens on 32 bits (Note the
        // .W()) and we are passing along the RelocInfo, we still haven't made
        // the address embedded in the code-stream actually be compressed.
        __ Mov(dst.W(),
               Immediate(src_object, RelocInfo::COMPRESSED_EMBEDDED_OBJECT));
      }
    } else if (src.type() == Constant::kExternalReference) {
      __ Mov(dst, src.ToExternalReference());
    } else {
      Operand src_op = g.ToImmediate(source);
      if (src.type() == Constant::kInt32 && src_op.NeedsRelocation(masm())) {
        // Use 32-bit loads for relocatable 32-bit constants.
        dst = dst.W();
      }
      __ Mov(dst, src_op);
    }
  };
  switch (MoveType::InferMove(source, destination)) {
    case MoveType::kRegisterToRegister:
      if (source->IsRegister()) {
        __ Mov(g.ToRegister(destination), g.ToRegister(source));
      } else {
        DCHECK(source->IsSimd128Register() || source->IsFloatRegister() ||
               source->IsDoubleRegister());
        __ Mov(g.ToDoubleRegister(destination).Q(),
               g.ToDoubleRegister(source).Q());
      }
      return;
    case MoveType::kRegisterToStack: {
      MemOperand dst = g.ToMemOperand(destination, masm());
      if (source->IsRegister()) {
        __ Str(g.ToRegister(source), dst);
      } else {
        VRegister src = g.ToDoubleRegister(source);
        if (source->IsSimd128Register() && destination->IsSimd128StackSlot()) {
          __ Str(src.Q(), dst);
        } else {
          DCHECK(source->IsFloatRegister() || source->IsDoubleRegister() ||
                 destination->IsFloatStackSlot() ||
                 destination->IsDoubleStackSlot());
          __ Str(src, dst);
        }
      }
      return;
    }
    case MoveType::kStackToRegister: {
      MemOperand src = g.ToMemOperand(source, masm());
      if (destination->IsRegister()) {
        __ Ldr(g.ToRegister(destination), src);
      } else {
        VRegister dst = g.ToDoubleRegister(destination);
        if (source->IsSimd128StackSlot()) {
          __ Ldr(dst.Q(), src);
        } else {
          DCHECK(source->IsFloatStackSlot() || source->IsDoubleStackSlot());
          __ Ldr(dst, src);
        }
      }
      return;
    }
    case MoveType::kStackToStack: {
      MemOperand src = g.ToMemOperand(source, masm());
      MemOperand dst = g.ToMemOperand(destination, masm());
      if (source->IsSimd128StackSlot() && destination->IsSimd128StackSlot()) {
        UseScratchRegisterScope scope(masm());
        VRegister temp = scope.AcquireQ();
        __ Ldr(temp, src);
        __ Str(temp, dst);
      } else {
        UseScratchRegisterScope scope(masm());
        Register temp = scope.AcquireX();
        __ Ldr(temp, src);
        __ Str(temp, dst);
      }
      return;
    }
    case MoveType::kConstantToRegister: {
      Constant src = g.ToConstant(source);
      if (destination->IsRegister()) {
        MoveConstantToRegister(g.ToRegister(destination), src);
      } else {
        VRegister dst = g.ToDoubleRegister(destination);
        if (destination->IsFloatRegister()) {
          __ Fmov(dst.S(), src.ToFloat32());
        } else {
          DCHECK(destination->IsDoubleRegister());
          __ Fmov(dst, src.ToFloat64().value());
        }
      }
      return;
    }
    case MoveType::kConstantToStack: {
      Constant src = g.ToConstant(source);
      MemOperand dst = g.ToMemOperand(destination, masm());
      if (destination->IsStackSlot()) {
        // A relocatable constant (e.g. a Wasm canonical signature id) is a
        // placeholder that is patched later, so it must be materialized
        // through the literal pool even when its value is zero.
        if (RelocInfo::IsNoInfo(src.rmode()) &&
            ((src.type() == Constant::kInt32 && src.ToInt32() == 0) ||
             (src.type() == Constant::kInt64 && src.ToInt64() == 0))) {
          __ Str(xzr, dst);
        } else {
          UseScratchRegisterScope scope(masm());
          Register temp = scope.AcquireX();
          MoveConstantToRegister(temp, src);
          __ Str(temp, dst);
        }
      } else if (destination->IsFloatStackSlot()) {
        if (base::bit_cast<int32_t>(src.ToFloat32()) == 0) {
          __ Str(wzr, dst);
        } else {
          UseScratchRegisterScope scope(masm());
          VRegister temp = scope.AcquireS();
          __ Fmov(temp, src.ToFloat32());
          __ Str(temp, dst);
        }
      } else {
        DCHECK(destination->IsDoubleStackSlot());
        if (src.ToFloat64().AsUint64() == 0) {
          __ Str(xzr, dst);
        } else {
          UseScratchRegisterScope scope(masm());
          VRegister temp = scope.AcquireD();
          __ Fmov(temp, src.ToFloat64().value());
          __ Str(temp, dst);
        }
      }
      return;
    }
  }
  UNREACHABLE();
}

void CodeGenerator::AssembleSwap(InstructionOperand* source,
                                 InstructionOperand* destination) {
  Arm64OperandConverter g(this, nullptr);
  switch (MoveType::InferSwap(source, destination)) {
    case MoveType::kRegisterToRegister:
      if (source->IsRegister()) {
        __ Swap(g.ToRegister(source), g.ToRegister(destination));
      } else {
        VRegister src = g.ToDoubleRegister(source);
        VRegister dst = g.ToDoubleRegister(destination);
        if (source->IsFloatRegister() || source->IsDoubleRegister()) {
          __ Swap(src, dst);
        } else {
          DCHECK(source->IsSimd128Register());
          __ Swap(src.Q(), dst.Q());
        }
      }
      return;
    case MoveType::kRegisterToStack: {
      UseScratchRegisterScope scope(masm());
      MemOperand dst = g.ToMemOperand(destination, masm());
      if (source->IsRegister()) {
        Register temp = scope.AcquireX();
        Register src = g.ToRegister(source);
        __ Mov(temp, src);
        __ Ldr(src, dst);
        __ Str(temp, dst);
      } else {
        UseScratchRegisterScope scope(masm());
        VRegister src = g.ToDoubleRegister(source);
        if (source->IsFloatRegister() || source->IsDoubleRegister()) {
          VRegister temp = scope.AcquireD();
          __ Mov(temp, src);
          __ Ldr(src, dst);
          __ Str(temp, dst);
        } else {
          DCHECK(source->IsSimd128Register());
          VRegister temp = scope.AcquireQ();
          __ Mov(temp, src.Q());
          __ Ldr(src.Q(), dst);
          __ Str(temp, dst);
        }
      }
      return;
    }
    case MoveType::kStackToStack: {
      UseScratchRegisterScope scope(masm());
      MemOperand src = g.ToMemOperand(source, masm());
      MemOperand dst = g.ToMemOperand(destination, masm());
      VRegister temp_0 = scope.AcquireD();
      VRegister temp_1 = scope.AcquireD();
      if (source->IsSimd128StackSlot()) {
        __ Ldr(temp_0.Q(), src);
        __ Ldr(temp_1.Q(), dst);
        __ Str(temp_0.Q(), dst);
        __ Str(temp_1.Q(), src);
      } else {
        __ Ldr(temp_0, src);
        __ Ldr(temp_1, dst);
        __ Str(temp_0, dst);
        __ Str(temp_1, src);
      }
      return;
    }
    default:
      UNREACHABLE();
  }
}

#undef __

}  // namespace compiler
}  // namespace internal
}  // namespace v8
