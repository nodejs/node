// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/assembler-inl.h"
#include "src/codegen/callable.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/macro-assembler.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/codegen/riscv/constants-riscv.h"
#include "src/compiler/backend/code-generator-impl.h"
#include "src/compiler/backend/code-generator.h"
#include "src/compiler/backend/gap-resolver.h"
#include "src/compiler/backend/riscv/register-constraints-riscv.h"
#include "src/compiler/node-matchers.h"
#include "src/compiler/osr.h"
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

#define TRACE(...) PrintF(__VA_ARGS__)

static int SewToInt(VSew sew) {
  switch (sew) {
    case E8:
      return 8;
    case E16:
      return 16;
    case E32:
      return 32;
    case E64:
      return 64;
    default:
      UNREACHABLE();
  }
}

static VSew DecodeElementWidth(int opcode) {
  return static_cast<VSew>((LaneSizeField::decode(opcode)));
}

// Adds RISC-V-specific methods to convert InstructionOperands.
class RiscvOperandConverter final : public InstructionOperandConverter {
 public:
  RiscvOperandConverter(CodeGenerator* gen, Instruction* instr)
      : InstructionOperandConverter(gen, instr) {}

  FloatRegister OutputSingleRegister(size_t index = 0) {
    return ToSingleRegister(instr_->OutputAt(index));
  }

  FloatRegister InputSingleRegister(size_t index) {
    return ToSingleRegister(instr_->InputAt(index));
  }

  FloatRegister ToSingleRegister(InstructionOperand* op) {
    // Single (Float) and Double register namespace is same on RISC-V,
    // both are typedefs of FPURegister.
    return ToDoubleRegister(op);
  }

  Register InputOrZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      Constant constant = ToConstant(instr_->InputAt(index));
      switch (constant.type()) {
        case Constant::kInt32:
        case Constant::kInt64:
          DCHECK_EQ(0, InputInt32(index));
          break;
        case Constant::kFloat32:
          DCHECK_EQ(0, base::bit_cast<int32_t>(InputFloat32(index)));
          break;
        case Constant::kFloat64:
          DCHECK_EQ(0, base::bit_cast<int64_t>(InputDouble(index)));
          break;
        default:
          UNREACHABLE();
      }
      return zero_reg;
    }
    return InputRegister(index);
  }

  DoubleRegister InputOrZeroDoubleRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) return kDoubleRegZero;

    return InputDoubleRegister(index);
  }

  DoubleRegister InputOrZeroSingleRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) return kSingleRegZero;

    return InputSingleRegister(index);
  }

  Operand InputImmediate(size_t index) {
    Constant constant = ToConstant(instr_->InputAt(index));
    switch (constant.type()) {
      case Constant::kInt32:
        return Operand(constant.ToInt32());
      case Constant::kInt64:
        return Operand(constant.ToInt64());
      case Constant::kFloat32:
        // TODO(floitsch): don't use ToFloat32, but ToFloat32Safe.
        return Operand::EmbeddedNumber(constant.ToFloat32());
      case Constant::kFloat64:
        return Operand::EmbeddedNumber(constant.ToFloat64().value());
      case Constant::kCompressedHeapObject: {
        RootIndex root_index;
        if (gen_->isolate()->roots_table().IsRootHandle(constant.ToHeapObject(),
                                                        &root_index)) {
          CHECK(COMPRESS_POINTERS_BOOL);
          CHECK(V8_STATIC_ROOTS_BOOL || !gen_->isolate()->bootstrapper());
          Tagged_t ptr =
              MacroAssemblerBase::ReadOnlyRootPtr(root_index, gen_->isolate());
          return Operand(ptr);
        }
        return Operand(constant.ToHeapObject());
      }
      case Constant::kExternalReference:
      case Constant::kHeapObject:
        // TODO(plind): Maybe we should handle ExtRef & HeapObj here?
        //    maybe not done on arm due to const pool ??
        break;
      case Constant::kRpoNumber:
        UNREACHABLE();  // TODO(titzer): RPO immediates
    }
    UNREACHABLE();
  }

  Operand InputOperand(size_t index) {
    InstructionOperand* op = instr_->InputAt(index);
    if (op->IsRegister()) {
      return Operand(ToRegister(op));
    }
    return InputImmediate(index);
  }

  MemOperand MemoryOperand(size_t* first_index) {
    const size_t index = *first_index;
    switch (AddressingModeField::decode(instr_->opcode())) {
      case kMode_None:
        break;
      case kMode_MRI:
        *first_index += 2;
        return MemOperand(InputRegister(index + 0), InputInt32(index + 1));
      case kMode_Root:
        return MemOperand(kRootRegister, InputInt32(index));
      case kMode_MRR:
        // TODO(plind): r6 address mode, to be implemented ...
        UNREACHABLE();
    }
    UNREACHABLE();
  }

  MemOperand MemoryOperand(size_t index = 0) { return MemoryOperand(&index); }

  MemOperand ToMemOperand(InstructionOperand* op) const {
    DCHECK_NOT_NULL(op);
    DCHECK(op->IsStackSlot() || op->IsFPStackSlot());
    return SlotToMemOperand(AllocatedOperand::cast(op)->index());
  }

  MemOperand SlotToMemOperand(int slot) const {
    FrameOffset offset = frame_access_state()->GetFrameOffset(slot);
    return MemOperand(offset.from_stack_pointer() ? sp : fp, offset.offset());
  }
};

static void CheckRegisterConstraints(int opcode, RiscvOperandConverter& i,
                                     RiscvRegisterConstraint constraint) {
#ifdef DEBUG
  RiscvRegisterConstraint decoded =
      RiscvRegisterConstraintField::decode(opcode);
  DCHECK_EQ(constraint, decoded);
#endif
  switch (constraint) {
    case RiscvRegisterConstraint::kNone:
      break;
    case RiscvRegisterConstraint::kNoDestinationSourceOverlap:
      DCHECK_NE(i.OutputSimd128Register(), i.InputSimd128Register(0));
      DCHECK_NE(i.OutputSimd128Register(), i.InputSimd128Register(1));
      break;
    case RiscvRegisterConstraint::kRegisterGroupNoOverlap:
      DCHECK_NE(i.OutputSimd128Register(), i.InputSimd128Register(0));
      DCHECK_NE(i.OutputSimd128Register(), i.InputSimd128Register(1));
      [[fallthrough]];
    case RiscvRegisterConstraint::kRegisterGroup:
      DCHECK_EQ(0, i.InputSimd128Register(0).code() & 1);
      DCHECK_EQ(i.InputSimd128Register(0).code() + 1,
                i.InputSimd128Register(1).code());
      break;
    case RiscvRegisterConstraint::kNoInput2Overlap:
      DCHECK_NE(i.OutputSimd128Register(), i.InputSimd128Register(2));
      break;
  }
}

namespace {

class OutOfLineRecordWrite final : public OutOfLineCode {
 public:
  OutOfLineRecordWrite(
      CodeGenerator* gen, Register object, Operand offset, Register value,
      RecordWriteMode mode, StubCallMode stub_mode,
      TrustedPointerTag trusted_pointer_tag = kTrustedPointerNullTag)
      : OutOfLineCode(gen),
        object_(object),
        offset_(offset),
        value_(value),
        mode_(mode),
#if V8_ENABLE_WEBASSEMBLY
        stub_mode_(stub_mode),
#endif  // V8_ENABLE_WEBASSEMBLY
        must_save_ra_(!gen->frame_access_state()->has_frame()),
        zone_(gen->zone()),
        trusted_pointer_tag_(trusted_pointer_tag) {
  }

  void Generate() final {
#ifdef V8_TARGET_ARCH_RISCV64
    // When storing an indirect pointer, the value will always be a
    // full/decompressed pointer.
    if (COMPRESS_POINTERS_BOOL &&
        mode_ != RecordWriteMode::kValueIsTrustedPointer) {
      __ DecompressTagged(value_, value_);
    }
#endif
    __ CheckPageFlag(value_, MemoryChunk::kPointersToHereAreInterestingMask, eq,
                     exit());

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;
    if (must_save_ra_) {
      // We need to save and restore ra if the frame was elided.
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
      __ sspush_ra();
#endif
      __ Push(ra);
    }
    if (mode_ == RecordWriteMode::kValueIsEphemeronKey) {
      __ CallEphemeronKeyBarrier(object_, offset_, save_fp_mode);
    } else if (mode_ == RecordWriteMode::kValueIsTrustedPointer) {
      DCHECK(IsValidTrustedPointerTag(trusted_pointer_tag_));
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
    if (must_save_ra_) {
      __ Pop(ra);
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
      __ sspopchk_ra();
#endif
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
  const bool must_save_ra_;
  Zone* zone_;
  TrustedPointerTag trusted_pointer_tag_;
};

class OutOfLineVerifySkippedWriteBarrier final : public OutOfLineCode {
 public:
  OutOfLineVerifySkippedWriteBarrier(CodeGenerator* gen, Register object,
                                     Register value, Register scratch)
      : OutOfLineCode(gen),
        object_(object),
        value_(value),
        scratch_(scratch),
        must_save_ra_(!gen->frame_access_state()->has_frame()),
        zone_(gen->zone()) {}

  void Generate() final {
#ifdef V8_TARGET_ARCH_RISCV64
    if (COMPRESS_POINTERS_BOOL) {
      __ DecompressTagged(value_, value_);
    }
#endif

    __ PreCheckSkippedWriteBarrier(object_, value_, scratch_, exit());

    if (must_save_ra_) {
      // We need to save and restore ra if the frame was elided.
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
      __ sspush_ra();
#endif
      __ Push(ra);
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;

    __ CallVerifySkippedWriteBarrierStubSaveRegisters(object_, value_,
                                                      save_fp_mode);

    if (must_save_ra_) {
      __ Pop(ra);
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
      __ sspopchk_ra();
#endif
    }
  }

 private:
  Register const object_;
  Register const value_;
  Register const scratch_;
  const bool must_save_ra_;
  Zone* zone_;
};

#if V8_ENABLE_WEBASSEMBLY
class OutOfLineTrap final : public OutOfLineCode {
 public:
  OutOfLineTrap(CodeGenerator* gen, Instruction* instr)
      : OutOfLineCode(gen), instr_(instr), gen_(gen) {}
  void Generate() override {
    RiscvOperandConverter i(gen_, instr_);
    TrapId trap_id =
        static_cast<TrapId>(i.InputInt32(instr_->InputCount() - 1));
    GenerateCallToTrap(trap_id);
  }

 private:
  void GenerateCallToTrap(TrapId trap_id) {
    gen_->AssembleSourcePosition(instr_);
    // A direct call to a wasm runtime stub defined in this module.
    // Just encode the stub index. This will be patched when the code
    // is added to the native module and copied into wasm code space.
    __ Call(static_cast<Address>(trap_id), RelocInfo::WASM_STUB_CALL);
    gen_->RecordSafepointWithoutTaggedSlots();
    if (v8_flags.debug_code) {
      __ stop();
    }
  }
  Instruction* instr_;
  CodeGenerator* gen_;
};
#endif

Condition FlagsConditionToConditionCmp(FlagsCondition condition) {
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
      return Uless;
    case kUnsignedGreaterThanOrEqual:
      return Ugreater_equal;
    case kUnsignedLessThanOrEqual:
      return Uless_equal;
    case kUnsignedGreaterThan:
      return Ugreater;
    case kUnorderedEqual:
    case kUnorderedNotEqual:
      break;
    default:
      break;
  }
  UNREACHABLE();
}

Condition FlagsConditionToConditionTst(FlagsCondition condition) {
  switch (condition) {
    case kNotEqual:
      return ne;
    case kEqual:
      return eq;
    default:
      break;
  }
  UNREACHABLE();
}
FPUCondition FlagsConditionToConditionCmpFPU(bool* predicate,
                                             FlagsCondition condition) {
  switch (condition) {
    case kEqual:
      *predicate = true;
      return EQ;
    case kNotEqual:
      *predicate = false;
      return EQ;
    case kUnsignedLessThan:
    case kFloatLessThan:
      *predicate = true;
      return LT;
    case kUnsignedGreaterThanOrEqual:
      *predicate = false;
      return LT;
    case kUnsignedLessThanOrEqual:
    case kFloatLessThanOrEqual:
      *predicate = true;
      return LE;
    case kUnsignedGreaterThan:
      *predicate = false;
      return LE;
    case kUnorderedEqual:
    case kUnorderedNotEqual:
      *predicate = true;
      break;
    case kFloatGreaterThan:
      *predicate = true;
      return GT;
    case kFloatGreaterThanOrEqual:
      *predicate = true;
      return GE;
    case kFloatLessThanOrUnordered:
      *predicate = false;
      return GE;
    case kFloatGreaterThanOrUnordered:
      *predicate = false;
      return LE;
    case kFloatGreaterThanOrEqualOrUnordered:
      *predicate = false;
      return LT;
    case kFloatLessThanOrEqualOrUnordered:
      *predicate = false;
      return GT;
    default:
      *predicate = true;
      break;
  }
  UNREACHABLE();
}

// Emits the actual floating-point comparison for a kRiscvCmpS/kRiscvCmpD
// instruction, materializing its boolean result (0 or 1) into {dst}.
// The comparison itself is a pseudo-instruction (like the integer kRiscvCmp):
// nothing is emitted at the instruction site. Instead, the comparison and the
// FPUCondition-to-machine mapping are resolved together here, at the single
// flags consumer (branch, boolean materialization, or select), using the
// consumer's final FlagsCondition {condition} (which ComputeBranchInfo may
// have negated for branches). This makes it structurally impossible for
// complementary conditions to observe a comparison that was emitted for a
// different condition.
// The returned predicate tells the consumer how to interpret {dst}: when
// false, the comparison result must be inverted to obtain the condition's
// truth value (this is how conditions involving "unordered" are expressed
// with RISC-V's NaN-false flt/fle/feq instructions).
void EmitFPCompare(MacroAssembler* masm, RiscvOperandConverter& i,
                   Instruction* instr, FlagsCondition condition, Register dst,
                   bool* predicate) {
  FPUCondition cc = FlagsConditionToConditionCmpFPU(predicate, condition);
  if (instr->arch_opcode() == kRiscvCmpS) {
    FPURegister left = i.InputOrZeroSingleRegister(0);
    FPURegister right = i.InputOrZeroSingleRegister(1);
    if ((left == kSingleRegZero || right == kSingleRegZero) &&
        !masm->IsSingleZeroRegSet()) {
      masm->LoadFPRImmediate(kSingleRegZero, 0.0f);
    }
    masm->CompareF32(dst, cc, left, right);
  } else {
    DCHECK_EQ(instr->arch_opcode(), kRiscvCmpD);
    FPURegister left = i.InputOrZeroDoubleRegister(0);
    FPURegister right = i.InputOrZeroDoubleRegister(1);
    if ((left == kDoubleRegZero || right == kDoubleRegZero) &&
        !masm->IsDoubleZeroRegSet()) {
      masm->LoadFPRImmediate(kDoubleRegZero, 0.0);
    }
    masm->CompareF64(dst, cc, left, right);
  }
}

#if V8_ENABLE_WEBASSEMBLY
class WasmOutOfLineTrap : public OutOfLineCode {
 public:
  WasmOutOfLineTrap(CodeGenerator* gen, Instruction* instr)
      : OutOfLineCode(gen), gen_(gen), instr_(instr) {}
  void Generate() override {
    RiscvOperandConverter i(gen_, instr_);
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
    // A direct call to a wasm runtime stub defined in this module.
    // Just encode the stub index. This will be patched when the code
    // is added to the native module and copied into wasm code space.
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
}  // namespace

#define ASSEMBLE_ATOMIC_LOAD_INTEGER(asm_instr)                   \
  do {                                                            \
    __ asm_instr(i.OutputRegister(), i.MemoryOperand(), trapper); \
    __ sync();                                                    \
  } while (0)

#define ASSEMBLE_ATOMIC_STORE_INTEGER(asm_instr)                         \
  do {                                                                   \
    __ sync();                                                           \
    __ asm_instr(i.InputOrZeroRegister(0), i.MemoryOperand(1), trapper); \
    __ sync();                                                           \
  } while (0)

#define ASSEMBLE_ATOMIC_BINOP(load_linked, store_conditional, bin_instr)       \
  do {                                                                         \
    Label binop;                                                               \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    __ sync();                                                                 \
    __ bind(&binop);                                                           \
    __ load_linked(i.OutputRegister(0), MemOperand(i.TempRegister(0), 0),      \
                   trapper);                                                   \
    __ bin_instr(i.TempRegister(1), i.OutputRegister(0),                       \
                 Operand(i.InputRegister(2)));                                 \
    __ store_conditional(i.TempRegister(1), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&binop, ne, i.TempRegister(1), Operand(zero_reg));          \
    __ sync();                                                                 \
  } while (0)

#define ASSEMBLE_ATOMIC64_LOGIC_BINOP(bin_instr, external) \
  do {                                                     \
    FrameScope scope(masm(), StackFrame::MANUAL);          \
    __ AddWord(a0, i.InputRegister(0), i.InputOperand(1)); \
    __ PushCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);   \
    __ PrepareCallCFunction(3, 0, kScratchReg);            \
    __ CallCFunction(ExternalReference::external(), 3, 0); \
    __ PopCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);    \
  } while (0)

#define ASSEMBLE_ATOMIC64_ARITH_BINOP(bin_instr, external) \
  do {                                                     \
    FrameScope scope(masm(), StackFrame::MANUAL);          \
    __ AddWord(a0, i.InputRegister(0), i.InputOperand(1)); \
    __ PushCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);   \
    __ PrepareCallCFunction(3, 0, kScratchReg);            \
    __ CallCFunction(ExternalReference::external(), 3, 0); \
    __ PopCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);    \
  } while (0)

// The spec guarantees that an LR/SC loop eventually succeeds only if it is at
// most 16 instructions long, so the sub-word loops below compute everything
// that does not depend on the loaded word ahead of the load.
#define ASSEMBLE_ATOMIC_BINOP_EXT(load_linked, store_conditional, sign_extend, \
                                  size, bin_instr, representation)             \
  do {                                                                         \
    Label binop;                                                               \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    if (representation == 32) {                                                \
      __ And(i.TempRegister(3), i.TempRegister(0), 0x3);                       \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ And(i.TempRegister(3), i.TempRegister(0), 0x7);                       \
    }                                                                          \
    __ SubWord(i.TempRegister(0), i.TempRegister(0),                           \
               Operand(i.TempRegister(3)));                                    \
    __ Sll32(i.TempRegister(3), i.TempRegister(3), 3);                         \
    UseScratchRegisterScope temps(masm());                                     \
    Register mask = temps.Acquire();                                           \
    __ InsertBitsMask(mask, i.TempRegister(3), size);                          \
    __ sync();                                                                 \
    __ bind(&binop);                                                           \
    __ load_linked(i.TempRegister(1), MemOperand(i.TempRegister(0), 0),        \
                   trapper);                                                   \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(1), i.TempRegister(3),  \
                   size, sign_extend);                                         \
    __ bin_instr(i.TempRegister(2), i.OutputRegister(0),                       \
                 Operand(i.InputRegister(2)));                                 \
    /* Merge the result into the word: the word where mask is set, the */      \
    /* shifted result elsewhere. */                                            \
    __ SllWord(i.TempRegister(2), i.TempRegister(2), i.TempRegister(3));       \
    __ Xor(i.TempRegister(1), i.TempRegister(1), i.TempRegister(2));           \
    __ And(i.TempRegister(1), i.TempRegister(1), mask);                        \
    __ Xor(i.TempRegister(1), i.TempRegister(1), i.TempRegister(2));           \
    __ store_conditional(i.TempRegister(1), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&binop, ne, i.TempRegister(1), Operand(zero_reg));          \
    __ sync();                                                                 \
  } while (0)

#define ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(load_linked, store_conditional)       \
  do {                                                                         \
    Label exchange;                                                            \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    __ sync();                                                                 \
    __ bind(&exchange);                                                        \
    __ load_linked(i.OutputRegister(0), MemOperand(i.TempRegister(0), 0),      \
                   trapper);                                                   \
    __ Move(i.TempRegister(1), i.InputRegister(2));                            \
    __ store_conditional(i.TempRegister(1), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&exchange, ne, i.TempRegister(1), Operand(zero_reg));       \
    __ sync();                                                                 \
  } while (0)

#define ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(                                  \
    load_linked, store_conditional, sign_extend, size, representation)         \
  do {                                                                         \
    Label exchange;                                                            \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    if (representation == 32) {                                                \
      __ And(i.TempRegister(1), i.TempRegister(0), 0x3);                       \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ And(i.TempRegister(1), i.TempRegister(0), 0x7);                       \
    }                                                                          \
    __ SubWord(i.TempRegister(0), i.TempRegister(0),                           \
               Operand(i.TempRegister(1)));                                    \
    __ Sll32(i.TempRegister(1), i.TempRegister(1), 3);                         \
    UseScratchRegisterScope temps(masm());                                     \
    Register mask = temps.Acquire();                                           \
    Register value = temps.Acquire();                                          \
    __ PrepareInsertBits(mask, value, i.InputRegister(2), i.TempRegister(1),   \
                         size);                                                \
    __ sync();                                                                 \
    __ bind(&exchange);                                                        \
    __ load_linked(i.TempRegister(2), MemOperand(i.TempRegister(0), 0),        \
                   trapper);                                                   \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(2), i.TempRegister(1),  \
                   size, sign_extend);                                         \
    __ And(i.TempRegister(2), i.TempRegister(2), mask);                        \
    __ Or(i.TempRegister(2), i.TempRegister(2), value);                        \
    __ store_conditional(i.TempRegister(2), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&exchange, ne, i.TempRegister(2), Operand(zero_reg));       \
    __ sync();                                                                 \
  } while (0)

// The base operand is USED_AT_START, so a temporary may be assigned its
// register. Compute the address before sign-extending the expected value
// (expect_value must be TempRegister(1) when sign_extend_expected is true).
#define ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(                              \
    load_linked, store_conditional, expect_value, sign_extend_expected)        \
  do {                                                                         \
    Label compareExchange;                                                     \
    Label exit;                                                                \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    if (sign_extend_expected) {                                                \
      __ SignExtendWord(expect_value, i.InputRegister(2));                     \
    }                                                                          \
    __ sync();                                                                 \
    __ bind(&compareExchange);                                                 \
    __ load_linked(i.OutputRegister(0), MemOperand(i.TempRegister(0), 0),      \
                   trapper);                                                   \
    DCHECK_NE(expect_value, i.OutputRegister(0));                              \
    __ BranchShort(&exit, ne, expect_value, Operand(i.OutputRegister(0)));     \
    __ Move(i.TempRegister(2), i.InputRegister(3));                            \
    __ store_conditional(i.TempRegister(2), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&compareExchange, ne, i.TempRegister(2),                    \
                   Operand(zero_reg));                                         \
    __ bind(&exit);                                                            \
    __ sync();                                                                 \
  } while (0)

#define ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(                          \
    load_linked, store_conditional, sign_extend, size, representation)         \
  do {                                                                         \
    Label compareExchange;                                                     \
    Label exit;                                                                \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));      \
    if (representation == 32) {                                                \
      __ And(i.TempRegister(1), i.TempRegister(0), 0x3);                       \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ And(i.TempRegister(1), i.TempRegister(0), 0x7);                       \
    }                                                                          \
    __ SubWord(i.TempRegister(0), i.TempRegister(0),                           \
               Operand(i.TempRegister(1)));                                    \
    __ Sll32(i.TempRegister(1), i.TempRegister(1), 3);                         \
    __ ExtractBits(i.TempRegister(3), i.InputRegister(2), 0, size,             \
                   sign_extend);                                               \
    UseScratchRegisterScope temps(masm());                                     \
    Register mask = temps.Acquire();                                           \
    Register value = temps.Acquire();                                          \
    __ PrepareInsertBits(mask, value, i.InputRegister(3), i.TempRegister(1),   \
                         size);                                                \
    __ sync();                                                                 \
    __ bind(&compareExchange);                                                 \
    __ load_linked(i.TempRegister(2), MemOperand(i.TempRegister(0), 0),        \
                   trapper);                                                   \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(2), i.TempRegister(1),  \
                   size, sign_extend);                                         \
    DCHECK_NE(i.TempRegister(3), i.OutputRegister(0));                         \
    __ BranchShort(&exit, ne, i.TempRegister(3),                               \
                   Operand(i.OutputRegister(0)));                              \
    __ And(i.TempRegister(2), i.TempRegister(2), mask);                        \
    __ Or(i.TempRegister(2), i.TempRegister(2), value);                        \
    __ store_conditional(i.TempRegister(2), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&compareExchange, ne, i.TempRegister(2),                    \
                   Operand(zero_reg));                                         \
    __ bind(&exit);                                                            \
    __ sync();                                                                 \
  } while (0)

#define ASSEMBLE_IEEE754_BINOP(name)                                        \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    __ PrepareCallCFunction(0, 2, kScratchReg);                             \
    __ MovToFloatParameters(i.InputDoubleRegister(0),                       \
                            i.InputDoubleRegister(1));                      \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 2); \
    /* Move the result in the double result register. */                    \
    __ MovFromFloatResult(i.OutputDoubleRegister());                        \
  } while (0)

#define ASSEMBLE_IEEE754_UNOP(name)                                         \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    __ PrepareCallCFunction(0, 1, kScratchReg);                             \
    __ MovToFloatParameter(i.InputDoubleRegister(0));                       \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 1); \
    /* Move the result in the double result register. */                    \
    __ MovFromFloatResult(i.OutputDoubleRegister());                        \
  } while (0)

void CodeGenerator::AssembleDeconstructFrame() {
  __ Move(sp, fp);
  __ Pop(ra, fp);
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
  __ sspopchk_ra();
#endif
}

void CodeGenerator::AssemblePrepareTailCall() {
  if (frame_access_state()->has_frame()) {
    __ LoadWord(ra, MemOperand(fp, StandardFrameConstants::kCallerPCOffset));
    __ LoadWord(fp, MemOperand(fp, StandardFrameConstants::kCallerFPOffset));
#ifdef V8_ENABLE_RISCV_SHADOW_STACK
    __ sspopchk_ra();
#endif
  }
  frame_access_state()->SetFrameAccessToSP();
}

void CodeGenerator::AssembleArchSelect(Instruction* instr,
                                       FlagsCondition condition) {
  ASM_CODE_COMMENT(masm());
  RiscvOperandConverter i(this, instr);
  DCHECK_GE(instr->InputCount(), 3);
  // We don't know how many inputs were consumed by the condition, so we have
  // to calculate the indices of the last two inputs.
  size_t true_value_index = instr->InputCount() - 2;
  size_t false_value_index = instr->InputCount() - 1;
  // The result register is always the last output of the instruction.
  size_t output_index = instr->OutputCount() - 1;
  MachineRepresentation output_rep =
      LocationOperand::cast(instr->OutputAt(output_index))->representation();
  // The kind of condition is determined by the opcode of the compare that
  // produced it, not by the shape of the operands: input 0 is an
  // ImmediateOperand when the selector folded a zero constant into the
  // comparison, and casting that to LocationOperand is not valid.
  if (instr->arch_opcode() != kRiscvCmpS &&
      instr->arch_opcode() != kRiscvCmpD) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    UseScratchRegisterScope temps(masm());
    if (instr->arch_opcode() == kRiscvCmpZero ||
        instr->arch_opcode() == kRiscvCmpZero32) {
      right = Operand(zero_reg);
    } else if (instr->arch_opcode() == kRiscvTst32 ||
               instr->arch_opcode() == kRiscvTst64) {
      left = kScratchReg;
      right = Operand(zero_reg);
#if V8_TARGET_ARCH_RISCV64
    } else if (instr->arch_opcode() == kRiscvCmp32Eq) {
      // Only the low 32 bits matter; Sub32 sign-extends its result, so it can
      // be compared directly against zero.
      Register scratch = temps.Acquire();
      __ Sub32(scratch, i.InputRegister(0), i.InputOperand(1));
      left = scratch;
      right = Operand(zero_reg);
#endif
    } else {
      DCHECK(instr->arch_opcode() == kRiscvCmp32 ||
             instr->arch_opcode() == kRiscvCmp);
    }
#if V8_TARGET_ARCH_RISCV64
    if (COMPRESS_POINTERS_BOOL) {
      // 32-bit comparisons must compare sign-extended values, since 32-bit
      // producers may leave dirty upper bits in their result registers.
      if (instr->arch_opcode() == kRiscvCmpZero32 ||
          instr->arch_opcode() == kRiscvCmp32) {
        Register temp = i.TempRegister(0);
        __ SignExtendWord(temp, left);
        left = temp;
        if (instr->arch_opcode() == kRiscvCmp32 && i.InputOperand(1).is_reg()) {
          Register temp1 = i.TempRegister(1);
          __ SignExtendWord(temp1, i.InputOperand(1).rm());
          right = Operand(temp1);
        }
      }
    }
#endif
    if ((output_rep == MachineRepresentation::kFloat32) ||
        (output_rep == MachineRepresentation::kFloat64)) {
      UNREACHABLE();
    } else if ((output_rep == MachineRepresentation::kWord32) ||
               (output_rep == MachineRepresentation::kWord64)) {
      auto true_op = i.InputOperand(true_value_index);
      auto false_op = i.InputOperand(false_value_index);
      Label true_label, end_label;
      __ Branch(&true_label, cc, left, right);
      if (false_op.is_reg()) {
        __ Move(i.OutputRegister(output_index), false_op.rm());
      } else {
        __ li(i.OutputRegister(output_index), false_op);
      }
      __ Branch(&end_label);
      __ bind(&true_label);
      if (true_op.is_reg()) {
        __ Move(i.OutputRegister(output_index), true_op.rm());
      } else {
        __ li(i.OutputRegister(output_index), true_op);
      }
      __ bind(&end_label);
    }
  } else {
    bool predicate;
    EmitFPCompare(masm(), i, instr, condition, kScratchReg, &predicate);
    auto true_op = i.InputOperand(true_value_index);
    auto false_op = i.InputOperand(false_value_index);
    Label true_label, end_label;
    if (predicate) {
      __ BranchTrueF(kScratchReg, &true_label);
    } else {
      __ BranchFalseF(kScratchReg, &true_label);
    }
    if (false_op.is_reg()) {
      __ Move(i.OutputRegister(output_index), false_op.rm());
    } else {
      __ li(i.OutputRegister(output_index), false_op);
    }
    __ Branch(&end_label);
    __ bind(&true_label);
    if (true_op.is_reg()) {
      __ Move(i.OutputRegister(output_index), true_op.rm());
    } else {
      __ li(i.OutputRegister(output_index), true_op);
    }
    __ bind(&end_label);
  }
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
  if (stack_slot_delta > 0) {
    masm->SubWord(sp, sp, stack_slot_delta * kSystemPointerSize);
    state->IncreaseSPDelta(stack_slot_delta);
  } else if (allow_shrinkage && stack_slot_delta < 0) {
    masm->AddWord(sp, sp, -stack_slot_delta * kSystemPointerSize);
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
  AdjustStackPointerForTailCall(masm(), frame_access_state(),
                                first_unused_slot_offset);
}

// Check that {kJavaScriptCallCodeStartRegister} is correct.
void CodeGenerator::AssembleCodeStartRegisterCheck() {
  __ ComputeCodeStartAddress(kScratchReg);
  __ Assert(eq, AbortReason::kWrongFunctionCodeStart,
            kJavaScriptCallCodeStartRegister, Operand(kScratchReg));
}

// Check that {kJavaScriptCallDispatchHandleRegister} is correct.
void CodeGenerator::AssembleDispatchHandleRegisterCheck() {
#ifdef V8_TARGET_ARCH_RISCV32
  CHECK(!V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE_BOOL);
#else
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
  Register actual_parameter_count = temps.Acquire();
  {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ LoadParameterCountFromJSDispatchTable(
        actual_parameter_count, kJavaScriptCallDispatchHandleRegister, scratch);
  }
  __ Assert(eq, AbortReason::kWrongFunctionDispatchHandle,
            actual_parameter_count, Operand(parameter_count_));
#endif
}

void CodeGenerator::AssertNotDeoptimized() { __ AssertNotDeoptimized(); }

// Assembles an instruction after register allocation, producing machine code.
CodeGenerator::CodeGenResult CodeGenerator::AssembleArchInstruction(
    Instruction* instr) {
  RiscvOperandConverter i(this, instr);
  InstructionCode opcode = instr->opcode();
  ArchOpcode arch_opcode = ArchOpcodeField::decode(opcode);
  auto trapper = [this, opcode, instr](int offset) {
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, offset);
  };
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
            i.InputInt64(instr->WasmSignatureHashInputIndex()));
      } else {
        __ Call(i.InputRegister(0));
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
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
        Register reg = i.InputOrZeroRegister(0);
        DCHECK_IMPLIES(
            instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister),
            reg == kJavaScriptCallCodeStartRegister);
        __ JumpCodeObject(reg, tag);
      }
      frame_access_state()->ClearSPDelta();
      frame_access_state()->SetFrameAccessToDefault();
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
        __ Move(kScratchReg, i.InputOrZeroRegister(0));
        if (arch_opcode == kArchTailCallWasmIndirect) {
          __ CallWasmCodePointer(
              i.InputRegister(0),
              i.InputInt64(instr->WasmSignatureHashInputIndex()),
              CallJumpMode::kTailCall);
        } else {
          __ Jump(kScratchReg);
        }
      }
      frame_access_state()->ClearSPDelta();
      frame_access_state()->SetFrameAccessToDefault();
      break;
    }
    case kArchTailCallAddress: {
      CHECK(!instr->InputAt(0)->IsImmediate());
      Register reg = i.InputOrZeroRegister(0);
      DCHECK_IMPLIES(
          instr->HasCallDescriptorFlag(CallDescriptor::kFixedTargetRegister),
          reg == kJavaScriptCallCodeStartRegister);
      __ Jump(reg);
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
        __ li(kJavaScriptCallTargetRegister, constant);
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
        Register func = i.InputOrZeroRegister(0);
        if (v8_flags.debug_code) {
          // Check the function's context matches the context argument.
          __ LoadTaggedField(
              kScratchReg,
              FieldMemOperand(func, offsetof(JSFunction, context_)));
          __ Assert(eq, AbortReason::kWrongFunctionContext, cp,
                    Operand(kScratchReg));
        }
        __ CallJSFunction(func, expected_parameter_count);
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
    case kArchPrepareCallCFunction: {
#ifdef V8_TARGET_ARCH_RISCV64
      uint32_t num_parameters = i.InputUint32(instr->InputCount() - 1);
      int const num_gp_parameters = ParamField::decode(num_parameters);
      int const num_fp_parameters = FPParamField::decode(num_parameters);
      __ PrepareCallCFunction(num_gp_parameters, num_fp_parameters,
                              kScratchReg);
#else
      int const num_parameters = MiscField::decode(instr->opcode());
      __ PrepareCallCFunction(num_parameters, kScratchReg);
#endif
      // Frame alignment requires using FP-relative frame addressing.
      frame_access_state()->SetFrameAccessToFP();
      break;
    }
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
      bool isWasmCapiFunction =
          linkage()->GetIncomingDescriptor()->IsWasmCapiFunction();
      if (isWasmCapiFunction) {
        // Put the return address in a stack slot.
        __ LoadAddress(kScratchReg, &return_location,
                       RelocInfo::EXTERNAL_REFERENCE);
        __ StoreWord(kScratchReg,
                     MemOperand(fp, WasmExitFrameConstants::kCallingPCOffset));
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
    case kArchBinarySearchSwitch:
      AssembleArchBinarySearchSwitch(instr);
      break;
    case kArchTableSwitch: {
      UseScratchRegisterScope temps(masm());
      temps.Include(kScratchReg);
      AssembleArchTableSwitch(instr);
      break;
    }
    case kArchAbortCSADcheck:
      DCHECK(i.InputRegister(0) == a0);
      {
        // We don't actually want to generate a pile of code for this, so just
        // claim there is a stack frame, without generating one.
        FrameScope scope(masm(), StackFrame::NO_FRAME_TYPE);
        __ CallBuiltin(Builtin::kAbortCSADcheck);
      }
      __ stop();
      break;
    case kArchDebugBreak:
      __ DebugBreak();
      break;
    case kArchComment:
      __ RecordComment(reinterpret_cast<const char*>(i.InputInt64(0)),
                       SourceLocation());
      break;
    case kArchNop:
      // don't emit code for nops.
      break;
    case kArchPause:
      __ pause();
      break;
    case kArchDeoptimize: {
      DeoptimizationExit* exit =
          BuildTranslation(instr, -1, 0, 0, OutputFrameStateCombine::Ignore());
      __ Branch(exit->label());
      break;
    }
    case kArchRet:
      AssembleReturn(instr->InputAt(0));
      break;
#if V8_ENABLE_WEBASSEMBLY
    case kArchTrap:
      __ b(zone()->New<OutOfLineTrap>(this, instr)->entry());
      break;
    case kArchStackPointer:
      // The register allocator expects an allocatable register for the output,
      // we cannot use sp directly.
      __ Move(i.OutputRegister(), sp);
      break;
    case kArchSetStackPointer: {
      DCHECK(instr->InputAt(0)->IsRegister());
      if (masm()->options().enable_simulator_code) {
        __ RecordComment("-- Set simulator stack limit --");
        __ LoadStackLimit(kSimulatorBreakArgument,
                          StackLimitKind::kRealStackLimit);
        __ break_(kExceptionIsSwitchStackLimit, false);
      }
      __ Move(sp, i.InputRegister(0));
      break;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    case kArchStackPointerGreaterThan:
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
    case kArchStackCheckOffset:
      __ Move(i.OutputRegister(), Smi::FromInt(GetStackCheckOffset()));
      break;
    case kArchFramePointer:
      __ Move(i.OutputRegister(), fp);
      break;
    case kArchParentFramePointer:
      if (frame_access_state()->has_frame()) {
        __ LoadWord(i.OutputRegister(), MemOperand(fp, 0));
      } else {
        __ Move(i.OutputRegister(), fp);
      }
      break;
    case kArchRootPointer:
      __ Move(i.OutputRegister(), kRootRegister);
      break;
    case kArchTruncateDoubleToI:
      __ TruncateDoubleToI(isolate(), zone(), i.OutputRegister(),
                           i.InputDoubleRegister(0), DetermineStubCallMode());
      break;
    case kArchStoreWithWriteBarrier: {
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);
      __ AddWord(kScratchReg, object, offset);
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode());
      __ StoreTaggedField(value, MemOperand(kScratchReg, 0), trapper);
      if (mode > RecordWriteMode::kValueIsTrustedPointer) {
        __ JumpIfSmi(value, ool->exit());
      }
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kArchStoreSkippedWriteBarrier: {
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);

      if (v8_flags.debug_code) {
        // Checking that |value| is not a cleared weakref: our write barrier
        // does not support that for now.
        Label done;
        __ CompareTaggedAndBranch(&done, ne, value,
                                  Operand(kClearedWeakHeapObjectLower32));
        __ Abort(AbortReason::kOperandIsCleared);
        __ bind(&done);
      }

      if (v8_flags.verify_write_barriers) {
        if (CheckSmiField::decode(instr->opcode())) {
          __ And(kScratchReg, value, Operand(kSmiTagMask));
          __ Check(eq, AbortReason::kTaggedSignedNotSmi, kScratchReg,
                   Operand(zero_reg));
        } else {
          auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(
              this, object, value, kScratchReg);
          __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
          __ JumpIfNotSmi(value, ool->entry());
          __ bind(ool->exit());
        }
      }

      __ AddWord(kScratchReg, object, offset);
      __ StoreTaggedField(value, MemOperand(kScratchReg, 0), trapper);
      break;
    }
    case kArchAtomicStoreWithWriteBarrier: {
#ifdef V8_TARGET_ARCH_RISCV64
      MacroAssembler::BlockPoolsScope block_pools(masm());
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);

      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode());
      __ AddWord(kScratchReg, object, offset);
      __ AtomicStoreTaggedField(value, MemOperand(kScratchReg, 0), trapper);
      // Skip the write barrier if the value is a Smi. However, this is only
      // valid if the value isn't an indirect pointer. Otherwise the value will
      // be a pointer table index, which will always look like a Smi (but
      // actually reference a pointer in the pointer table).
      if (mode > RecordWriteMode::kValueIsTrustedPointer) {
        __ JumpIfSmi(value, ool->exit());
      }
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
#else
      UNREACHABLE();
#endif
    }
    case kArchAtomicStoreSkippedWriteBarrier: {
#ifdef V8_TARGET_ARCH_RISCV64
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);

      if (v8_flags.verify_write_barriers) {
        if (CheckSmiField::decode(instr->opcode())) {
          __ And(kScratchReg, value, Operand(kSmiTagMask));
          __ Check(eq, AbortReason::kTaggedSignedNotSmi, kScratchReg,
                   Operand(zero_reg));
        } else {
          auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(
              this, object, value, kScratchReg);
          __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
          __ JumpIfNotSmi(value, ool->entry());
          __ bind(ool->exit());
        }
      }

      __ AddWord(kScratchReg, object, offset);
      __ AtomicStoreTaggedField(value, MemOperand(kScratchReg, 0), trapper);
      break;
#else
      UNREACHABLE();
#endif
    }
    case kArchStoreTrustedWithWriteBarrier: {
#ifdef V8_TARGET_ARCH_RISCV64
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      DCHECK_EQ(mode, RecordWriteMode::kValueIsTrustedPointer);
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);
      __ AddWord(kScratchReg, object, offset);
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode(), tag);
      __ StoreTrustedPointerField(value, MemOperand(kScratchReg, 0), trapper);
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
#else
      UNREACHABLE();
#endif
    }
    case kArchStoreTrustedSkippedWriteBarrier: {
#ifdef V8_TARGET_ARCH_RISCV64
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);

#if DEBUG
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));
#endif  // DEBUG

      __ AddWord(kScratchReg, object, offset);
      __ StoreTrustedPointerField(value, MemOperand(kScratchReg, 0), trapper);
      break;
#else
      UNREACHABLE();
#endif
    }
    case kArchStackSlot: {
      FrameOffset offset =
          frame_access_state()->GetFrameOffset(i.InputInt32(0));
      Register base_reg = offset.from_stack_pointer() ? sp : fp;
      __ AddWord(i.OutputRegister(), base_reg, Operand(offset.offset()));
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
    case kRiscvAdd32:
      __ Add32(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvSub32:
      __ Sub32(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvMul32:
      __ Mul32(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvMulOvf32:
      __ MulOverflow32(i.OutputRegister(), i.InputOrZeroRegister(0),
                       i.InputOperand(1), kScratchReg);
      break;
    case kRiscvAddOvfWord:
      __ AddOverflowWord(i.OutputRegister(), i.InputOrZeroRegister(0),
                         i.InputOperand(1), kScratchReg);
      break;
    case kRiscvSubOvfWord:
      __ SubOverflowWord(i.OutputRegister(), i.InputOrZeroRegister(0),
                         i.InputOperand(1), kScratchReg);
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvAddOvf32:
      if (instr->InputAt(1)->IsImmediate()) {
        __ Add32(i.OutputRegister(), i.InputOrZeroRegister(0),
                 i.InputOperand(1));
      } else {
        __ AddOverflow32(i.OutputRegister(), i.InputOrZeroRegister(0),
                         i.InputOperand(1), kScratchReg);
      }
      break;
    case kRiscvSubOvf32:
      if (instr->InputAt(1)->IsImmediate()) {
        __ Sub32(i.OutputRegister(), i.InputOrZeroRegister(0),
                 i.InputOperand(1));
      } else {
        __ SubOverflow32(i.OutputRegister(), i.InputOrZeroRegister(0),
                         i.InputOperand(1), kScratchReg);
      }
      break;
    case kRiscvAdd64:
      __ AddWord(i.OutputRegister(), i.InputOrZeroRegister(0),
                 i.InputOperand(1));
      break;
    case kRiscvAdd64_3: {
      Register out_low = i.OutputRegister(0);
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ AddWord(scratch, i.InputRegister(0), i.InputOperand(1));
      if (instr->OutputCount() > 1) {
        Register high = i.OutputRegister(1);
        __ Sltu(high, scratch, i.InputRegister(0));
        __ AddWord(out_low, scratch, i.InputOperand(2));
        __ Sltu(scratch, out_low, scratch);
        __ AddWord(high, high, scratch);
      } else {
        __ AddWord(out_low, scratch, i.InputOperand(2));
      }
      break;
    }
    case kRiscvSub64:
      __ Sub64(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvAdd128: {
      Register out_low = i.OutputRegister(0);
      Register out_high = i.OutputRegister(1);
      DCHECK(!AreAliased(out_low, out_high, i.InputRegister(0)));
      __ AddWord(out_low, i.InputRegister(0), i.InputOperand(1));
      __ Sltu(kScratchReg, out_low, i.InputRegister(0));
      __ AddWord(out_high, i.InputRegister(2), i.InputOperand(3));
      __ AddWord(out_high, out_high, kScratchReg);
      break;
    }
    case kRiscvSub128: {
      Register out_low = i.OutputRegister(0);
      Register out_high = i.OutputRegister(1);

      __ Sltu(kScratchReg, i.InputRegister(0), i.InputOperand(1));
      __ SubWord(out_low, i.InputRegister(0), i.InputOperand(1));
      __ SubWord(out_high, i.InputRegister(2), i.InputOperand(3));
      __ SubWord(out_high, out_high, kScratchReg);
      break;
    }
    case kRiscvMulHigh32:
      __ Mulh32(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      break;
    case kRiscvMulHighU32:
      __ Mulhu32(i.OutputRegister(), i.InputOrZeroRegister(0),
                 i.InputOperand(1), kScratchReg, kScratchReg2);
      break;
    case kRiscvMulHigh64:
      __ Mulh64(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      break;
    case kRiscvMulHighU64:
      __ Mulhu64(i.OutputRegister(), i.InputOrZeroRegister(0),
                 i.InputOperand(1));
      break;
    case kRiscvMulOvf64:
      __ MulOverflow64(i.OutputRegister(), i.InputOrZeroRegister(0),
                       i.InputOperand(1), kScratchReg);
      break;
    case kRiscvDiv32: {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(1));
      __ Div32(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvDivU32: {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(1));
      __ Divu32(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvMod32:
      __ Mod32(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvModU32:
      __ Modu32(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      break;
    case kRiscvMul64:
      __ Mul64(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvDiv64: {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(1));
      __ Div64(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvDivU64: {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(1));
      __ Divu64(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvMod64:
      __ Mod64(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvModU64:
      __ Modu64(i.OutputRegister(), i.InputOrZeroRegister(0),
                i.InputOperand(1));
      break;
#elif V8_TARGET_ARCH_RISCV32
    case kRiscvMulHigh32:
      __ Mulh(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvMulHighU32:
      __ Mulhu(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1),
               kScratchReg, kScratchReg2);
      break;
    case kRiscvDiv32: {
      __ Div(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvDivU32: {
      __ Divu(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      // Set ouput to zero if divisor == 0
      __ LoadZeroIfConditionZero(i.OutputRegister(), i.InputRegister(1));
      break;
    }
    case kRiscvMod32:
      __ Mod(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvModU32:
      __ Modu(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
#endif
    case kRiscvAnd:
    case kRiscvAnd32:
      __ And(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvOr:
    case kRiscvOr32:
      __ Or(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvXor:
    case kRiscvXor32:
      __ Xor(i.OutputRegister(), i.InputOrZeroRegister(0), i.InputOperand(1));
      break;
    case kRiscvClz32:
      __ Clz32(i.OutputRegister(), i.InputOrZeroRegister(0));
      break;
    case kRiscvSh1add:
      __ sh1add(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kRiscvSh2add:
      __ sh2add(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kRiscvSh3add:
      __ sh3add(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvClz64:
      __ Clz64(i.OutputRegister(), i.InputOrZeroRegister(0));
      break;
#endif
    case kRiscvShl32:
      if (instr->InputAt(1)->IsRegister()) {
        __ Sll32(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ Sll32(i.OutputRegister(), i.InputRegister(0),
                 static_cast<uint16_t>(imm));
      }
      break;
    case kRiscvShr32:
      if (instr->InputAt(1)->IsRegister()) {
        __ Srl32(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ Srl32(i.OutputRegister(), i.InputRegister(0),
                 static_cast<uint16_t>(imm));
      }
      break;
    case kRiscvSar32:
      if (instr->InputAt(1)->IsRegister()) {
        __ Sra32(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ Sra32(i.OutputRegister(), i.InputRegister(0),
                 static_cast<uint16_t>(imm));
      }
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvZeroExtendWord: {
      __ ZeroExtendWord(i.OutputRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvSignExtendWord: {
      __ SignExtendWord(i.OutputRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvShl64:
      __ Sll64(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kRiscvShr64:
      __ Srl64(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kRiscvSar64:
      __ Sra64(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kRiscvRor64:
      __ Dror(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kRiscvTst64:
      __ And(kScratchReg, i.InputRegister(0), i.InputOperand(1));
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
#endif
    case kRiscvRev8:
      __ rev8(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvClz:
      __ clz(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvCtz:
      __ ctz(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvCpop:
      __ cpop(i.OutputRegister(), i.InputRegister(0));
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvCtzw:
      __ ctzw(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvCpopw:
      __ cpopw(i.OutputRegister(), i.InputRegister(0));
      break;
#endif
    case kRiscvTst32:
      __ And(kScratchReg, i.InputRegister(0), i.InputOperand(1));
#if V8_TARGET_ARCH_RISCV64
      __ SignExtendWord(kScratchReg, kScratchReg);
#endif
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
    case kRiscvRor32:
      __ Ror(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kRiscvCmp:
#ifdef V8_TARGET_ARCH_RISCV64
    case kRiscvCmp32:
    case kRiscvCmp32Eq:
    case kRiscvCmpZero32:
#endif
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
    case kRiscvCmpZero:
      // Pseudo-instruction used for cmpzero/branch. No opcode emitted here.
      break;

    case kRiscvCmpS:
      // Pseudo-instruction used for FP cmp/branch. No opcode emitted here;
      // the comparison is emitted by the flags consumer via EmitFPCompare.
      break;
    case kRiscvAddS:
      // TODO(plind): add special case: combine mult & add.
      __ fadd_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvSubS:
      __ fsub_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvMulS:
      // TODO(plind): add special case: right op is -1.0, see arm port.
      __ fmul_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvDivS:
      __ fdiv_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvAbsS:
      __ fabs_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    case kRiscvNegS:
      __ Neg_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    case kRiscvSqrtS: {
      __ fsqrt_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kRiscvCmpD:
      // Pseudo-instruction used for FP cmp/branch. No opcode emitted here;
      // the comparison is emitted by the flags consumer via EmitFPCompare.
      break;
#if V8_TARGET_ARCH_RISCV32
    case kRiscvAddPair:
      __ AddPair(i.OutputRegister(0), i.OutputRegister(1), i.InputRegister(0),
                 i.InputRegister(1), i.InputRegister(2), i.InputRegister(3),
                 kScratchReg, kScratchReg2);
      break;
    case kRiscvSubPair:
      __ SubPair(i.OutputRegister(0), i.OutputRegister(1), i.InputRegister(0),
                 i.InputRegister(1), i.InputRegister(2), i.InputRegister(3),
                 kScratchReg, kScratchReg2);
      break;
    case kRiscvMulPair:
      __ MulPair(i.OutputRegister(0), i.OutputRegister(1), i.InputRegister(0),
                 i.InputRegister(1), i.InputRegister(2), i.InputRegister(3),
                 kScratchReg, kScratchReg2);
      break;
    case kRiscvShlPair: {
      Register second_output =
          instr->OutputCount() >= 2 ? i.OutputRegister(1) : i.TempRegister(0);
      if (instr->InputAt(2)->IsRegister()) {
        __ ShlPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), i.InputRegister(2), kScratchReg,
                   kScratchReg2);
      } else {
        uint32_t imm = i.InputOperand(2).immediate();
        __ ShlPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), imm, kScratchReg, kScratchReg2);
      }
    } break;
    case kRiscvShrPair: {
      Register second_output =
          instr->OutputCount() >= 2 ? i.OutputRegister(1) : i.TempRegister(0);
      if (instr->InputAt(2)->IsRegister()) {
        __ ShrPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), i.InputRegister(2), kScratchReg,
                   kScratchReg2);
      } else {
        uint32_t imm = i.InputOperand(2).immediate();
        __ ShrPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), imm, kScratchReg, kScratchReg2);
      }
    } break;
    case kRiscvSarPair: {
      Register second_output =
          instr->OutputCount() >= 2 ? i.OutputRegister(1) : i.TempRegister(0);
      if (instr->InputAt(2)->IsRegister()) {
        __ SarPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), i.InputRegister(2), kScratchReg,
                   kScratchReg2);
      } else {
        uint32_t imm = i.InputOperand(2).immediate();
        __ SarPair(i.OutputRegister(0), second_output, i.InputRegister(0),
                   i.InputRegister(1), imm, kScratchReg, kScratchReg2);
      }
    } break;
#endif
    case kRiscvAddD:
      // TODO(plind): add special case: combine mult & add.
      __ fadd_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvSubD:
      __ fsub_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvMulD:
      // TODO(plind): add special case: right op is -1.0, see arm port.
      __ fmul_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvDivD:
      __ fdiv_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kRiscvModD: {
      // TODO(bmeurer): We should really get rid of this special instruction,
      // and generate a CallAddress instruction instead.
      FrameScope scope(masm(), StackFrame::MANUAL);
      __ PrepareCallCFunction(0, 2, kScratchReg);
      __ MovToFloatParameters(i.InputDoubleRegister(0),
                              i.InputDoubleRegister(1));
      __ CallCFunction(ExternalReference::mod_two_doubles_operation(), 0, 2);
      // Move the result in the double result register.
      __ MovFromFloatResult(i.OutputDoubleRegister());
      break;
    }
    case kRiscvAbsD:
      __ fabs_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvNegD:
      __ Neg_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvSqrtD: {
      __ fsqrt_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvFloat64RoundDown: {
      __ Floor_d_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                   kScratchDoubleReg);
      break;
    }
    case kRiscvFloat64RoundTruncate: {
      __ Trunc_d_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                   kScratchDoubleReg);
      break;
    }
    case kRiscvFloat64RoundUp: {
      __ Ceil_d_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                  kScratchDoubleReg);
      break;
    }
    case kRiscvFloat64RoundTiesEven: {
      __ Round_d_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                   kScratchDoubleReg);
      break;
    }
#endif
    case kRiscvFloat32RoundDown: {
      __ Floor_s_s(i.OutputSingleRegister(), i.InputSingleRegister(0),
                   kScratchDoubleReg);
      break;
    }
    case kRiscvFloat32RoundTruncate: {
      __ Trunc_s_s(i.OutputSingleRegister(), i.InputSingleRegister(0),
                   kScratchDoubleReg);
      break;
    }
    case kRiscvFloat32RoundUp: {
      __ Ceil_s_s(i.OutputSingleRegister(), i.InputSingleRegister(0),
                  kScratchDoubleReg);
      break;
    }
    case kRiscvFloat32RoundTiesEven: {
      __ Round_s_s(i.OutputSingleRegister(), i.InputSingleRegister(0),
                   kScratchDoubleReg);
      break;
    }
    case kRiscvFloat32Max: {
      __ Float32Max(i.OutputSingleRegister(), i.InputSingleRegister(0),
                    i.InputSingleRegister(1));
      break;
    }
    case kRiscvFloat64Max: {
      __ Float64Max(i.OutputSingleRegister(), i.InputSingleRegister(0),
                    i.InputSingleRegister(1));
      break;
    }
    case kRiscvFloat32Min: {
      __ Float32Min(i.OutputSingleRegister(), i.InputSingleRegister(0),
                    i.InputSingleRegister(1));
      break;
    }
    case kRiscvFloat64Min: {
      __ Float64Min(i.OutputSingleRegister(), i.InputSingleRegister(0),
                    i.InputSingleRegister(1));
      break;
    }
    case kRiscvFloat64SilenceNaN:
      __ FPUCanonicalizeNaN(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvCvtSD: {
      Label done;
      __ feq_d(kScratchReg, i.InputDoubleRegister(0), i.InputDoubleRegister(0));
#if V8_TARGET_ARCH_RISCV64
      __ fmv_x_d(kScratchReg2, i.InputDoubleRegister(0));
#elif V8_TARGET_ARCH_RISCV32
      __ StoreDouble(i.InputDoubleRegister(0),
                     MemOperand(sp, -kDoubleSize));  // store whole 64 bit
#endif
      __ fcvt_s_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      __ Branch(&done, ne, kScratchReg, Operand(zero_reg));
#if V8_TARGET_ARCH_RISCV64
      __ And(kScratchReg2, kScratchReg2, Operand(0x8000000000000000));
      __ srai(kScratchReg2, kScratchReg2, 32);
      __ fmv_d_x(kScratchDoubleReg, kScratchReg2);
#elif V8_TARGET_ARCH_RISCV32
      __ Lw(kScratchReg2,
            MemOperand(sp,
                       -kDoubleSize /
                           2));  // only load the high half to get the sign bit
      __ fmv_w_x(kScratchDoubleReg, kScratchReg2);
#endif
      __ fsgnj_s(i.OutputDoubleRegister(), i.OutputDoubleRegister(),
                 kScratchDoubleReg);
      __ bind(&done);
      break;
    }
    case kRiscvCvtDS: {
      Label done;
      __ feq_s(kScratchReg, i.InputDoubleRegister(0), i.InputDoubleRegister(0));
#if V8_TARGET_ARCH_RISCV64
      __ fmv_x_d(kScratchReg2, i.InputDoubleRegister(0));
#elif V8_TARGET_ARCH_RISCV32
      __ StoreFloat(i.InputDoubleRegister(0), MemOperand(sp, -kFloatSize));
#endif
      __ fcvt_d_s(i.OutputDoubleRegister(), i.InputSingleRegister(0));
      __ Branch(&done, ne, kScratchReg, Operand(zero_reg));
#if V8_TARGET_ARCH_RISCV64
      if (CpuFeatures::IsSupported(ZBS)) {
        __ bexti(kScratchReg2, kScratchReg2, 31);
        __ slli(kScratchReg2, kScratchReg2, 63);
      } else {
        __ And(kScratchReg2, kScratchReg2, Operand(0x80000000));
        __ slli(kScratchReg2, kScratchReg2, 32);
      }
      __ fmv_d_x(kScratchDoubleReg, kScratchReg2);
#elif V8_TARGET_ARCH_RISCV32
      __ Lw(kScratchReg2, MemOperand(sp, -kFloatSize));
      __ fcvt_d_w(kScratchDoubleReg, kScratchReg2);
#endif
      __ fsgnj_d(i.OutputDoubleRegister(), i.OutputDoubleRegister(),
                 kScratchDoubleReg);
      __ bind(&done);
      break;
    }
    case kRiscvCvtDW: {
      __ fcvt_d_w(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvCvtSW: {
      __ fcvt_s_w(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvCvtSUw: {
      __ Cvt_s_uw(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvCvtSL: {
      __ fcvt_s_l(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvCvtDL: {
      __ fcvt_d_l(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvCvtDUl: {
      __ Cvt_d_ul(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvCvtSUl: {
      __ Cvt_s_ul(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
#endif
    case kRiscvFloat64ToFloat16RawBits: {
      DoubleRegister tmp_dst = i.TempDoubleRegister(0);
      __ fcvt_h_d(tmp_dst, i.InputDoubleRegister(0));
      __ fmv_x_h(i.OutputRegister(), tmp_dst);
      break;
    }
    case kRiscvFloat16RawBitsToFloat64: {
      DoubleRegister tmp_src = i.TempDoubleRegister(0);
      __ fmv_h_x(tmp_src, i.InputRegister(0));
      __ fcvt_d_h(i.OutputDoubleRegister(), tmp_src);
      break;
    }
    case kRiscvCvtDUw: {
      __ Cvt_d_uw(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kRiscvFloorWD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Floor_w_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvCeilWD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Ceil_w_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvRoundWD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Round_w_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvTruncWD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Trunc_w_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvFloorWS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Floor_w_s(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvCeilWS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Ceil_w_s(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvRoundWS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Round_w_s(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvTruncWS: {
      Label done;
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      bool set_overflow_to_min_i32 = MiscField::decode(instr->opcode());
      __ Trunc_w_s(i.OutputRegister(), i.InputDoubleRegister(0), result);

      // On RISCV, if the input value exceeds INT32_MAX, the result of fcvt
      // is INT32_MAX. Note that, since INT32_MAX means the lower 31-bits are
      // all 1s, INT32_MAX cannot be represented precisely as a float, so an
      // fcvt result of INT32_MAX always indicate overflow.
      //
      // In wasm_compiler, to detect overflow in converting a FP value, fval, to
      // integer, V8 checks whether I2F(F2I(fval)) equals fval. However, if fval
      // == INT32_MAX+1, the value of I2F(F2I(fval)) happens to be fval. So,
      // INT32_MAX is not a good value to indicate overflow. Instead, we will
      // use INT32_MIN as the converted result of an out-of-range FP value,
      // exploiting the fact that INT32_MAX+1 is INT32_MIN.
      //
      // If the result of conversion overflow, the result will be set to
      // INT32_MIN. Here we detect overflow by testing whether output + 1 <
      // output (i.e., kScratchReg  < output)
      if (set_overflow_to_min_i32) {
        __ Add32(kScratchReg, i.OutputRegister(), 1);
        __ BranchShort(&done, lt, i.OutputRegister(), Operand(kScratchReg));
        __ Move(i.OutputRegister(), kScratchReg);
        __ bind(&done);
      }
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvTruncLS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Trunc_l_s(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvTruncLD: {
      Label done;
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      bool set_overflow_to_min_i64 = MiscField::decode(instr->opcode());
      __ Trunc_l_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      if (set_overflow_to_min_i64) {
        __ AddWord(kScratchReg, i.OutputRegister(), 1);
        __ BranchShort(&done, lt, i.OutputRegister(), Operand(kScratchReg));
        __ Move(i.OutputRegister(), kScratchReg);
        __ bind(&done);
      }
      break;
    }
#endif
    case kRiscvTruncUwD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Trunc_uw_d(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvTruncUwS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      bool set_overflow_to_min_u32 = MiscField::decode(instr->opcode());
      __ Trunc_uw_s(i.OutputRegister(), i.InputDoubleRegister(0), result);

      // On RISCV, if the input value exceeds UINT32_MAX, the result of fcvt
      // is UINT32_MAX. Note that, since UINT32_MAX means all 32-bits are 1s,
      // UINT32_MAX cannot be represented precisely as float, so an fcvt result
      // of UINT32_MAX always indicates overflow.
      //
      // In wasm_compiler.cc, to detect overflow in converting a FP value, fval,
      // to integer, V8 checks whether I2F(F2I(fval)) equals fval. However, if
      // fval == UINT32_MAX+1, the value of I2F(F2I(fval)) happens to be fval.
      // So, UINT32_MAX is not a good value to indicate overflow. Instead, we
      // will use 0 as the converted result of an out-of-range FP value,
      // exploiting the fact that UINT32_MAX+1 is 0.
      if (set_overflow_to_min_u32) {
        __ Add32(kScratchReg, i.OutputRegister(), 1);
        // Set ouput to zero if result overflows (i.e., UINT32_MAX)
        __ LoadZeroIfConditionZero(i.OutputRegister(), kScratchReg);
      }
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvTruncUlS: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Trunc_ul_s(i.OutputRegister(), i.InputDoubleRegister(0), result);
      break;
    }
    case kRiscvTruncUlD: {
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Trunc_ul_d(i.OutputRegister(0), i.InputDoubleRegister(0), result);
      bool set_overflow_to_min_u64 = MiscField::decode(instr->opcode());
      if (set_overflow_to_min_u64) {
        Label done;
        __ AddWord(kScratchReg, i.OutputRegister(), 1);
        __ Branch(&done, ult, i.OutputRegister(), Operand(kScratchReg));
        __ Move(i.OutputRegister(), zero_reg);
        __ bind(&done);
      }
      break;
    }
    case kRiscvBitcastDL:
      __ fmv_x_d(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvBitcastLD:
      __ fmv_d_x(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
#endif
    case kRiscvBitcastInt32ToFloat32:
      __ fmv_w_x(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    case kRiscvBitcastFloat32ToInt32:
      __ fmv_x_w(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvFloat64ExtractLowWord32:
      __ ExtractLowWordFromF64(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvFloat64ExtractHighWord32:
      __ ExtractHighWordFromF64(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kRiscvFloat64InsertLowWord32:
      __ InsertLowWordF64(i.OutputDoubleRegister(), i.InputRegister(1));
      break;
    case kRiscvFloat64InsertHighWord32:
      __ InsertHighWordF64(i.OutputDoubleRegister(), i.InputRegister(1));
      break;
      // ... more basic instructions ...

    case kRiscvSignExtendByte:
      __ SignExtendByte(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvSignExtendShort:
      __ SignExtendShort(i.OutputRegister(), i.InputRegister(0));
      break;
    case kRiscvLbu:
      __ Lbu(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvLb:
      __ Lb(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvSb:
      __ Sb(i.InputOrZeroRegister(0), i.MemoryOperand(1), trapper);
      break;
    case kRiscvLhu:
      __ Lhu(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvLh:
      __ Lh(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvSh:
      __ Sh(i.InputOrZeroRegister(0), i.MemoryOperand(1), trapper);
      break;
    case kRiscvLw:
      __ Lw(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvLwu:
      if (AddressingModeField::decode(instr->opcode()) != kMode_None) {
        __ Lwu(i.OutputRegister(), i.MemoryOperand(), trapper);
      } else {
        DCHECK(instr->InputAt(0)->IsStackSlot() ||
               instr->InputAt(0)->IsFPStackSlot());
        __ Lwu(i.OutputRegister(), i.ToMemOperand(instr->InputAt(0)));
      }
      break;
    case kRiscvLd:
      __ Ld(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvSd:
      __ Sd(i.InputOrZeroRegister(0), i.MemoryOperand(1), trapper);
      break;
#endif
    case kRiscvSw:
      __ Sw(i.InputOrZeroRegister(0), i.MemoryOperand(1), trapper);
      break;
    case kRiscvLoadFloat: {
      __ LoadFloat(i.OutputSingleRegister(), i.MemoryOperand(), trapper);
      break;
    }
    case kRiscvStoreFloat: {
      MemOperand operand = i.MemoryOperand(1);
      FPURegister ft = i.InputOrZeroSingleRegister(0);
      if (ft == kSingleRegZero && !__ IsSingleZeroRegSet()) {
        __ LoadFPRImmediate(kSingleRegZero, 0.0f);
      }
      __ StoreFloat(ft, operand, trapper);
      break;
    }
    case kRiscvLoadDouble:
      __ LoadDouble(i.OutputDoubleRegister(), i.MemoryOperand(), trapper);
      break;
    case kRiscvStoreDouble: {
      FPURegister ft = i.InputOrZeroDoubleRegister(0);
      if (ft == kDoubleRegZero && !__ IsDoubleZeroRegSet()) {
        __ LoadFPRImmediate(kDoubleRegZero, 0.0);
      }
      __ StoreDouble(ft, i.MemoryOperand(1), trapper);
      break;
    }
    case kRiscvSync: {
      __ sync();
      break;
    }
    case kRiscvPeek: {
      int reverse_slot = i.InputInt32(0);
      int offset =
          FrameSlotToFPOffset(frame()->GetTotalFrameSlotCount() - reverse_slot);
      if (instr->OutputAt(0)->IsFPRegister()) {
        LocationOperand* op = LocationOperand::cast(instr->OutputAt(0));
        if (op->representation() == MachineRepresentation::kFloat64) {
          __ LoadDouble(i.OutputDoubleRegister(), MemOperand(fp, offset));
        } else if (op->representation() == MachineRepresentation::kFloat32) {
          __ LoadFloat(
              i.OutputSingleRegister(0),
              MemOperand(fp, offset + kLessSignificantWordInDoublewordOffset));
        } else {
          DCHECK_EQ(MachineRepresentation::kSimd128, op->representation());
          __ VU.SetSimd128(E8);
          Register src = fp;
          if (offset != 0) {
            src = kScratchReg;
            __ AddWord(src, fp, offset);
          }
          __ vl(i.OutputSimd128Register(), src, 0, E8);
        }
      } else {
        if (Is32BitOperand(instr->OutputAt(0))) {
          // Like AssembleMove, use a sign-extending load for 32-bit slots so
          // that the register keeps the riscv64 sign-extension invariant.
          __ Lw(i.OutputRegister(0), MemOperand(fp, offset));
        } else {
          __ LoadWord(i.OutputRegister(0), MemOperand(fp, offset));
        }
      }
      break;
    }
    case kRiscvStackClaim: {
      __ SubWord(sp, sp, Operand(i.InputInt32(0)));
      frame_access_state()->IncreaseSPDelta(i.InputInt32(0) /
                                            kSystemPointerSize);
      break;
    }
    case kRiscvStoreToStackSlot: {
      if (instr->InputAt(0)->IsFPRegister()) {
        if (instr->InputAt(0)->IsSimd128Register()) {
          Register dst = sp;
          if (i.InputInt32(1) != 0) {
            dst = kScratchReg2;
            __ AddWord(kScratchReg2, sp, Operand(i.InputInt32(1)));
          }
          __ VU.SetSimd128(E8);
          __ vs(i.InputSimd128Register(0), dst, 0, E8);
        } else {
#if V8_TARGET_ARCH_RISCV64
          __ StoreDouble(i.InputDoubleRegister(0),
                         MemOperand(sp, i.InputInt32(1)));
#elif V8_TARGET_ARCH_RISCV32
          if (instr->InputAt(0)->IsDoubleRegister()) {
            __ StoreDouble(i.InputDoubleRegister(0),
                           MemOperand(sp, i.InputInt32(1)));
          } else if (instr->InputAt(0)->IsFloatRegister()) {
            __ StoreFloat(i.InputSingleRegister(0),
                          MemOperand(sp, i.InputInt32(1)));
          }
#endif
        }
      } else {
        __ StoreWord(i.InputOrZeroRegister(0), MemOperand(sp, i.InputInt32(1)));
      }
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvByteSwap64: {
      __ ByteSwap(i.OutputRegister(0), i.InputRegister(0), 8, kScratchReg);
      break;
    }
#endif
    case kRiscvByteSwap32: {
      __ ByteSwap(i.OutputRegister(0), i.InputRegister(0), 4, kScratchReg);
      break;
    }
    case kAtomicLoadInt8:
#if V8_TARGET_ARCH_RISCV64
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
#endif
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Lb);
      break;
    case kAtomicLoadUint8:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Lbu);
      break;
    case kAtomicLoadInt16:
#if V8_TARGET_ARCH_RISCV64
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
#endif
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Lh);
      break;
    case kAtomicLoadUint16:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Lhu);
      break;
    case kAtomicLoadWord32:
#if V8_TARGET_ARCH_RISCV64
      if (AtomicWidthField::decode(opcode) == AtomicWidth::kWord64) {
        ASSEMBLE_ATOMIC_LOAD_INTEGER(Lwu);
        break;
      }
#endif  // V8_TARGET_ARCH_RISCV64
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Lw);
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvWord64AtomicLoadUint64:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld);
      break;
    case kRiscvWord64AtomicStoreWord64:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Sd);
      break;
#endif
    case kAtomicStoreWord8:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Sb);
      break;
    case kAtomicStoreWord16:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Sh);
      break;
    case kAtomicStoreWord32:
      ASSEMBLE_ATOMIC_STORE_INTEGER(Sw);
      break;
#if V8_TARGET_ARCH_RISCV32
    case kAtomicExchangeWithWriteBarrier: {
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(Ll, Sc);
      if (v8_flags.disable_write_barriers) break;
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);
      RecordWriteMode mode = RecordWriteMode::kValueIsAny;
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode());
      __ JumpIfSmi(value, ool->exit());
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kRiscvWord32AtomicPairLoad: {
      FrameScope scope(masm(), StackFrame::MANUAL);
      __ AddWord(a0, i.InputRegister(0), i.InputRegister(1));
      __ PushCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      __ PrepareCallCFunction(1, 0, kScratchReg);
      __ CallCFunction(ExternalReference::atomic_pair_load_function(), 1, 0);
      __ PopCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      break;
    }
    case kRiscvWord32AtomicPairStore: {
      FrameScope scope(masm(), StackFrame::MANUAL);
      __ AddWord(a0, i.InputRegister(0), i.InputRegister(1));
      __ PushCallerSaved(SaveFPRegsMode::kIgnore);
      __ PrepareCallCFunction(3, 0, kScratchReg);
      __ CallCFunction(ExternalReference::atomic_pair_store_function(), 3, 0);
      __ PopCallerSaved(SaveFPRegsMode::kIgnore);
      break;
    }
#define ATOMIC64_BINOP_ARITH_CASE(op, instr, external) \
  case kRiscvWord32AtomicPair##op:                     \
    ASSEMBLE_ATOMIC64_ARITH_BINOP(instr, external);    \
    break;
      ATOMIC64_BINOP_ARITH_CASE(Add, AddPair, atomic_pair_add_function)
      ATOMIC64_BINOP_ARITH_CASE(Sub, SubPair, atomic_pair_sub_function)
#undef ATOMIC64_BINOP_ARITH_CASE
#define ATOMIC64_BINOP_LOGIC_CASE(op, instr, external) \
  case kRiscvWord32AtomicPair##op:                     \
    ASSEMBLE_ATOMIC64_LOGIC_BINOP(instr, external);    \
    break;
      ATOMIC64_BINOP_LOGIC_CASE(And, AndPair, atomic_pair_and_function)
      ATOMIC64_BINOP_LOGIC_CASE(Or, OrPair, atomic_pair_or_function)
      ATOMIC64_BINOP_LOGIC_CASE(Xor, XorPair, atomic_pair_xor_function)
    case kRiscvWord32AtomicPairExchange: {
      FrameScope scope(masm(), StackFrame::MANUAL);
      __ PushCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      __ PrepareCallCFunction(3, 0, kScratchReg);
      __ AddWord(a0, i.InputRegister(0), i.InputRegister(1));
      __ CallCFunction(ExternalReference::atomic_pair_exchange_function(), 3,
                       0);
      __ PopCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      break;
    }
    case kRiscvWord32AtomicPairCompareExchange: {
      FrameScope scope(masm(), StackFrame::MANUAL);
      __ PushCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      __ PrepareCallCFunction(5, 0, kScratchReg);
      __ add(a0, i.InputRegister(0), i.InputRegister(1));
      __ CallCFunction(
          ExternalReference::atomic_pair_compare_exchange_function(), 5, 0);
      __ PopCallerSaved(SaveFPRegsMode::kIgnore, a0, a1);
      break;
    }
#endif
    case kAtomicExchangeInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll, Sc, true, 8, 32);
      break;
    case kAtomicExchangeUint8:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll, Sc, false, 8, 32);
          break;
        case AtomicWidth::kWord64:
#if V8_TARGET_ARCH_RISCV64
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 8, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
    case kAtomicExchangeInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll, Sc, true, 16, 32);
      break;
    case kAtomicExchangeUint16:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll, Sc, false, 16, 32);
          break;
#if V8_TARGET_ARCH_RISCV64
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 16, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
    case kAtomicExchangeWord32:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(Ll, Sc);
          break;
#if V8_TARGET_ARCH_RISCV64
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 32, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvWord64AtomicExchangeUint64:
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(Lld, Scd);
      break;
    case kAtomicExchangeWithWriteBarrier: {
      if constexpr (COMPRESS_POINTERS_BOOL) {
        ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(Ll, Sc);
        __ ZeroExtendWord(i.OutputRegister(), i.OutputRegister());
        __ Or(i.OutputRegister(), i.OutputRegister(),
              kPtrComprCageBaseRegister);
      } else {
        ASSEMBLE_ATOMIC_EXCHANGE_INTEGER(Lld, Scd);
      }
      if (v8_flags.disable_write_barriers) break;
      // Emit the write barrier.
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputRegister(2);
      auto ool = zone()->New<OutOfLineRecordWrite>(this, object, offset, value,
                                                   RecordWriteMode::kValueIsAny,
                                                   DetermineStubCallMode());
      __ JumpIfSmi(value, ool->exit());
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
    }
#endif
    case kAtomicCompareExchangeInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll, Sc, true, 8, 32);
      break;
    case kAtomicCompareExchangeUint8:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll, Sc, false, 8, 32);
          break;
#if V8_TARGET_ARCH_RISCV64
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 8, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
    case kAtomicCompareExchangeInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll, Sc, true, 16, 32);
      break;
    case kAtomicCompareExchangeUint16:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll, Sc, false, 16, 32);
          break;
#if V8_TARGET_ARCH_RISCV64
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 16, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
    case kAtomicCompareExchangeWord32:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
#if V8_TARGET_ARCH_RISCV64
          // Sign-extending the expected value into TempRegister(1) is done
          // inside the macro, after the address has been computed, because
          // the base operand is USED_AT_START and may alias that temporary.
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(Ll, Sc, i.TempRegister(1),
                                                   true);
#else
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(Ll, Sc, i.InputRegister(2),
                                                   false);
#endif
          break;
#if V8_TARGET_ARCH_RISCV64
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Lld, Scd, false, 32, 64);
          break;
#endif
        default:
          UNREACHABLE();
      }
      break;
#if V8_TARGET_ARCH_RISCV64
    case kAtomicCompareExchangeWithWriteBarrier: {
      Register expect_value = i.InputRegister(2);
      Register new_value = i.InputRegister(3);
      Register out_value = i.OutputRegister(0);
      Label exit;
      __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      if constexpr (COMPRESS_POINTERS_BOOL) {
        // We need sign extend the expected value(i.InputRegister(2))) to be
        // compared, so we don't use ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER.
        // Also we don't emit sign extend instr in instr selector, because
        // There are have chance to use a same register for i.InputRegister(2)
        // and i.OutputRegister(0).
        Label compareExchange;
        __ bind(&compareExchange);
        Register expect_signed = i.TempRegister(1);
        __ SignExtendWord(expect_signed, expect_value);
        __ Ll(out_value, MemOperand(i.TempRegister(0), 0), trapper);
        DCHECK_NE(expect_signed, out_value);
        __ BranchShort(&exit, ne, expect_signed, Operand(out_value));
        __ Move(i.TempRegister(2), new_value);
        __ Sc(i.TempRegister(2), MemOperand(i.TempRegister(0), 0));
        __ BranchShort(&compareExchange, ne, i.TempRegister(2),
                       Operand(zero_reg));
      } else {
        Label compare_exchange;
        __ bind(&compare_exchange);
        __ Lld(out_value, MemOperand(i.TempRegister(0), 0), trapper);
        __ BranchShort(&exit, ne, expect_value, Operand(out_value));
        __ Move(i.TempRegister(1), new_value);
        __ Scd(i.TempRegister(1), MemOperand(i.TempRegister(0), 0));
        __ BranchShort(&compare_exchange, ne, i.TempRegister(1),
                       Operand(zero_reg));
      }
      if (!v8_flags.disable_write_barriers) {
        // Emit the write barrier. We only need a write barrier if the CAS
        // was successful (i.e., the value was actually written). Compare the
        // result (still compressed) with the sign-extended expected value to
        // determine if the CAS succeeded.
        Register object = i.InputRegister(0);
        Operand offset = i.InputOperand(1);
        Register new_value = i.InputRegister(3);
        auto ool = zone()->New<OutOfLineRecordWrite>(
            this, object, offset, new_value, RecordWriteMode::kValueIsAny,
            DetermineStubCallMode());
        __ JumpIfSmi(new_value, ool->exit());
        __ CheckPageFlag(object,
                         MemoryChunk::kPointersFromHereAreInterestingMask, ne,
                         ool->entry());
        __ bind(ool->exit());
      }
      __ bind(&exit);
      __ sync();
      if constexpr (COMPRESS_POINTERS_BOOL) {
        __ DecompressTagged(i.OutputRegister(), i.OutputRegister());
      }
      break;
    }
    case kRiscvWord64AtomicCompareExchangeUint64:
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(Lld, Scd, i.InputRegister(2),
                                               false);
      break;
#define ATOMIC_BINOP_CASE(op, inst32, inst64, amoinst32, amoinst64)           \
  case kAtomic##op##Int8:                                                     \
    DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);        \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, true, 8, inst32, 32);                   \
    break;                                                                    \
  case kAtomic##op##Uint8:                                                    \
    switch (AtomicWidthField::decode(opcode)) {                               \
      case AtomicWidth::kWord32:                                              \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, false, 8, inst32, 32);              \
        break;                                                                \
      case AtomicWidth::kWord64:                                              \
        ASSEMBLE_ATOMIC_BINOP_EXT(Lld, Scd, false, 8, inst64, 64);            \
        break;                                                                \
    }                                                                         \
    break;                                                                    \
  case kAtomic##op##Int16:                                                    \
    DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);        \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, true, 16, inst32, 32);                  \
    break;                                                                    \
  case kAtomic##op##Uint16:                                                   \
    switch (AtomicWidthField::decode(opcode)) {                               \
      case AtomicWidth::kWord32:                                              \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, false, 16, inst32, 32);             \
        break;                                                                \
      case AtomicWidth::kWord64:                                              \
        ASSEMBLE_ATOMIC_BINOP_EXT(Lld, Scd, false, 16, inst64, 64);           \
        break;                                                                \
    }                                                                         \
    break;                                                                    \
  case kAtomic##op##Word32:                                                   \
    switch (AtomicWidthField::decode(opcode)) {                               \
      case AtomicWidth::kWord32:                                              \
        /* addr = base + index */                                             \
        __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1)); \
        __ amoinst32(true, true, i.OutputRegister(0), i.TempRegister(0),      \
                     i.InputRegister(2), trapper);                            \
        break;                                                                \
      case AtomicWidth::kWord64:                                              \
        ASSEMBLE_ATOMIC_BINOP_EXT(Lld, Scd, false, 32, inst64, 64);           \
        break;                                                                \
    }                                                                         \
    break;                                                                    \
  case kRiscvWord64Atomic##op##Uint64:                                        \
    /* addr = base + index */                                                 \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));     \
    __ amoinst64(true, true, i.OutputRegister(0), i.TempRegister(0),          \
                 i.InputRegister(2), trapper);                                \
    break;
      ATOMIC_BINOP_CASE(Add, Add32, AddWord, AmoAdd_w, AmoAdd_d)
      ATOMIC_BINOP_CASE(Sub, Sub32, Sub64, AmoSub_w, AmoSub_d)
      ATOMIC_BINOP_CASE(And, And, And, AmoAnd_w, AmoAnd_d)
      ATOMIC_BINOP_CASE(Or, Or, Or, AmoOr_w, AmoOr_d)
      ATOMIC_BINOP_CASE(Xor, Xor, Xor, AmoXor_w, AmoXor_d)
#undef ATOMIC_BINOP_CASE
#elif V8_TARGET_ARCH_RISCV32
    case kAtomicCompareExchangeWithWriteBarrier: {
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(Ll, Sc, i.InputRegister(2),
                                               false);
      if (v8_flags.disable_write_barriers) break;

      // Emit the write barrier.
      // We only need a write barrier if the CAS was successful (i.e., the
      // value was actually written). Compare the result with the expected
      // value to determine if the CAS succeeded.
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register new_value = i.InputRegister(3);
      RecordWriteMode mode = RecordWriteMode::kValueIsAny;
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, new_value, mode, DetermineStubCallMode());
      __ Branch(ool->exit(), ne, i.OutputRegister(0),
                Operand(i.InputRegister(2)));
      __ JumpIfSmi(new_value, ool->exit());
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
    }
#define ATOMIC_BINOP_CASE(op, inst32, inst64, amoinst32)                  \
  case kAtomic##op##Int8:                                                 \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, true, 8, inst32, 32);               \
    break;                                                                \
  case kAtomic##op##Uint8:                                                \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, false, 8, inst32, 32);              \
    break;                                                                \
  case kAtomic##op##Int16:                                                \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, true, 16, inst32, 32);              \
    break;                                                                \
  case kAtomic##op##Uint16:                                               \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll, Sc, false, 16, inst32, 32);             \
    break;                                                                \
  case kAtomic##op##Word32:                                               \
    __ AddWord(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1)); \
    __ amoinst32(true, true, i.OutputRegister(0), i.TempRegister(0),      \
                 i.InputRegister(2), trapper);                            \
    break;
      ATOMIC_BINOP_CASE(Add, Add32, Add64, AmoAdd_w)  // todo: delete 64
      ATOMIC_BINOP_CASE(Sub, Sub32, Sub64, AmoSub_w)  // todo: delete 64
      ATOMIC_BINOP_CASE(And, And, And, AmoAnd_w)
      ATOMIC_BINOP_CASE(Or, Or, Or, AmoOr_w)
      ATOMIC_BINOP_CASE(Xor, Xor, Xor, AmoXor_w)
#undef ATOMIC_BINOP_CASE
#endif
    case kRiscvAssertEqual:
      __ Assert(eq, static_cast<AbortReason>(i.InputOperand(2).immediate()),
                i.InputRegister(0), Operand(i.InputRegister(1)));
      break;
#if V8_TARGET_ARCH_RISCV64
    case kRiscvStoreCompressTagged: {
      MemOperand mem = i.MemoryOperand(1);
      __ StoreTaggedField(i.InputOrZeroRegister(0), mem, trapper);
      break;
    }
    case kRiscvLoadDecompressTaggedSigned: {
      CHECK(instr->HasOutput());
      Register result = i.OutputRegister();
      MemOperand operand = i.MemoryOperand();
      __ DecompressTaggedSigned(result, operand, trapper);
      break;
    }
    case kRiscvLoadDecompressTagged: {
      CHECK(instr->HasOutput());
      Register result = i.OutputRegister();
      if (AddressingModeField::decode(instr->opcode()) != kMode_None) {
        MemOperand operand = i.MemoryOperand();
        __ DecompressTagged(result, operand, trapper);
      } else if (instr->InputAt(0)->IsRegister()) {
        __ DecompressTagged(result, i.InputRegister(0));
      } else {
        __ DecompressTagged(result, i.ToMemOperand(instr->InputAt(0)));
      }
      break;
    }
    case kRiscvLoadDecodeSandboxedPointer: {
      __ LoadSandboxedPointerField(i.OutputRegister(), i.MemoryOperand(),
                                   trapper);
      break;
    }
    case kRiscvStoreEncodeSandboxedPointer: {
      MemOperand mem = i.MemoryOperand(1);
      __ StoreSandboxedPointerField(i.InputOrZeroRegister(0), mem, trapper);
      break;
    }
    case kRiscvStoreTrustedPointer: {
      MemOperand mem = i.MemoryOperand(1);
      __ StoreTrustedPointerField(i.InputOrZeroRegister(0), mem, trapper);
      break;
    }
    case kRiscvAtomicLoadDecompressTaggedSigned: {
      __ AtomicDecompressTaggedSigned(i.OutputRegister(), i.MemoryOperand(),
                                      trapper);
      break;
    }
    case kRiscvAtomicLoadDecompressTagged: {
      __ AtomicDecompressTagged(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    }
    case kRiscvAtomicStoreCompressTagged: {
      MemOperand mem = i.MemoryOperand(1);
      __ AtomicStoreTaggedField(i.InputOrZeroRegister(0), mem, trapper);
      break;
    }
    case kRiscvLoadDecompressProtected: {
      __ DecompressProtected(i.OutputRegister(), i.MemoryOperand(), trapper);
      break;
    }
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
      __ Lwu(handle, MemOperand(base, offset));
      __ Srl64(handle, handle, kTrustedPointerHandleShift);
      __ CalcScaledAddress(destination, table, handle,
                           kTrustedPointerTableEntrySizeLog2);
      __ LoadWord(destination, MemOperand(destination, 0));
      if (IsFastTrustedPointerTagRange(tag_range)) {
        uint64_t mask = ComputeUntaggingMaskForFastTrustedPointerTag(tag_range);
        __ And(destination, destination, Operand(mask));
      } else {
        Register tag = handle;  // Reuse handle for tag
        __ Srl64(tag, destination, kTrustedPointerTableTagShift);
        UseScratchRegisterScope scope(masm());
        Register scratch = scope.Acquire();
        if (tag_range.Size() == 1) {
          __ SubWord(scratch, tag, static_cast<int32_t>(tag_range.first));
          __ LoadZeroIfConditionNotZero(destination, scratch);
        } else {
          __ SubWord(tag, tag, static_cast<int32_t>(tag_range.first));
          Label done;
          __ Branch(
              &done, ule, tag,
              Operand(static_cast<int32_t>(tag_range.last - tag_range.first)));
          __ li(destination, 0);
          __ bind(&done);
        }
        __ And(destination, destination,
               Operand(kTrustedPointerTablePayloadMask));
      }
      break;
    }
#endif
#endif  // V8_TARGET_ARCH_RISCV64
    case kRiscvRvvSt: {
      __ VU.SetSimd128(VSew::E8);
      auto memOperand = i.MemoryOperand(1);
      Register dst = memOperand.offset() == 0 ? memOperand.rm() : kScratchReg;
      if (memOperand.offset() != 0) {
        __ AddWord(dst, memOperand.rm(), memOperand.offset());
      }
      trapper(__ pc_offset());
      __ vs(i.InputSimd128Register(0), dst, 0, VSew::E8);
      break;
    }
    case kRiscvRvvLd: {
      __ VU.SetSimd128(VSew::E8);
      Register src = i.MemoryOperand().offset() == 0 ? i.MemoryOperand().rm()
                                                     : kScratchReg;
      if (i.MemoryOperand().offset() != 0) {
        __ AddWord(src, i.MemoryOperand().rm(), i.MemoryOperand().offset());
      }
      trapper(__ pc_offset());
      __ vl(i.OutputSimd128Register(), src, 0, VSew::E8);
      break;
    }
    case kRiscvS128Zero: {
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E8);
      __ vmv_vx(dst, zero_reg);
      break;
    }
    case kRiscvS128Load32Zero: {
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E32, tu);
      // vmv.s.x only writes element 0, so zero the register first to make sure
      // the upper lanes are zero as required by the Wasm spec.
      __ vxor_vv(dst, dst, dst);
      __ Load32U(kScratchReg, i.MemoryOperand(), trapper);
      __ vmv_sx(dst, kScratchReg);
      break;
    }
    case kRiscvS128Load64Zero: {
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E64, tu);
      // vmv.s.x only writes element 0, so zero the register first to make sure
      // the upper lanes are zero as required by the Wasm spec.
      __ vxor_vv(dst, dst, dst);
#if V8_TARGET_ARCH_RISCV64
      __ LoadWord(kScratchReg, i.MemoryOperand(), trapper);
      __ vmv_sx(dst, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ LoadDouble(kScratchDoubleReg, i.MemoryOperand(), trapper);
      __ vfmv_sf(dst, kScratchDoubleReg);
#endif
      break;
    }
    case kRiscvS128LoadLane: {
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      auto sew = DecodeElementWidth(opcode);
      __ LoadLane(sew, dst, i.InputUint8(1), i.MemoryOperand(2), trapper);
      break;
    }
    case kRiscvS128StoreLane: {
      Simd128Register src = i.InputSimd128Register(0);
      DCHECK_EQ(src, i.InputSimd128Register(0));
      auto sew = DecodeElementWidth(opcode);
      __ StoreLane(sew, src, i.InputUint8(1), i.MemoryOperand(2), trapper);
      break;
    }
    case kRiscvS128Load64ExtendS: {
      __ VU.SetSimd128(E64);
#if V8_TARGET_ARCH_RISCV64
      __ LoadWord(kScratchReg, i.MemoryOperand(), trapper);
      __ vmv_vx(kSimd128ScratchReg, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ LoadDouble(kScratchDoubleReg, i.MemoryOperand(), trapper);
      __ vfmv_vf(kSimd128ScratchReg, kScratchDoubleReg);
#endif
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vsext_vf2(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kRiscvS128Load64ExtendU: {
      __ VU.SetSimd128(E64);
#if V8_TARGET_ARCH_RISCV64
      __ LoadWord(kScratchReg, i.MemoryOperand(), trapper);
      __ vmv_vx(kSimd128ScratchReg, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ LoadDouble(kScratchDoubleReg, i.MemoryOperand(), trapper);
      __ vfmv_vf(kSimd128ScratchReg, kScratchDoubleReg);
#endif
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vzext_vf2(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kRiscvS128LoadSplat: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      switch (sew) {
        case E8:
          __ Lb(kScratchReg, i.MemoryOperand(), trapper);
          __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
          break;
        case E16:
          __ Lh(kScratchReg, i.MemoryOperand(), trapper);
          __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
          break;
        case E32:
          __ Lw(kScratchReg, i.MemoryOperand(), trapper);
          __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
          break;
        case E64:
#if V8_TARGET_ARCH_RISCV64
          __ LoadWord(kScratchReg, i.MemoryOperand(), trapper);
          __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
          __ LoadDouble(kScratchDoubleReg, i.MemoryOperand(), trapper);
          __ vfmv_vf(i.OutputSimd128Register(), kScratchDoubleReg);
#endif
          break;
        default:
          UNREACHABLE();
      }
      break;
    }
    case kRiscvS128AllOnes: {
      __ VU.SetSimd128(E8);
      __ vmv_vx(i.OutputSimd128Register(), zero_reg);
      __ vnot_vv(i.OutputSimd128Register(), i.OutputSimd128Register());
      break;
    }
    case kRiscvS128Select: {
      __ VU.SetSimd128(E8);
      __ vand_vv(kSimd128ScratchReg, i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      __ vnot_vv(kSimd128ScratchReg2, i.InputSimd128Register(0));
      __ vand_vv(kSimd128ScratchReg2, i.InputSimd128Register(2),
                 kSimd128ScratchReg2);
      __ vor_vv(i.OutputSimd128Register(), kSimd128ScratchReg,
                kSimd128ScratchReg2);
      break;
    }
    case kRiscvVnot: {
      __ VU.SetSimd128(VSew::E8);
      __ vnot_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvS128AndNot: {
      __ VU.SetSimd128(E8);
      __ vnot_vv(v0, i.InputSimd128Register(1));
      __ vand_vv(i.OutputSimd128Register(), i.InputSimd128Register(0), v0);
      break;
    }
    case kRiscvS128Const: {
      Simd128Register dst = i.OutputSimd128Register();
      uint8_t imm[16];
      *reinterpret_cast<uint64_t*>(imm) =
          make_uint64(i.InputUint32(1), i.InputUint32(0));
      *(reinterpret_cast<uint64_t*>(imm) + 1) =
          make_uint64(i.InputUint32(3), i.InputUint32(2));
      __ WasmRvvS128const(dst, imm);
      break;
    }
    case kRiscvVrgather: {
      // Gather instructions are not allowed to overlap their source and
      // destination register groups.
      CheckRegisterConstraints(
          opcode, i, RiscvRegisterConstraint::kNoDestinationSourceOverlap);
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vrgather_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     i.InputSimd128Register(1));
      break;
    }
    case kRiscvI8x16ExtractLaneU: {
      __ VU.SetSimd128(E8);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       i.InputInt8(1));
      __ vmv_xs(i.OutputRegister(), kSimd128ScratchReg);
      __ slli(i.OutputRegister(), i.OutputRegister(), sizeof(void*) * 8 - 8);
      __ srli(i.OutputRegister(), i.OutputRegister(), sizeof(void*) * 8 - 8);
      break;
    }
    case kRiscvI8x16ExtractLaneS: {
      __ VU.SetSimd128(E8);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       i.InputInt8(1));
      __ vmv_xs(i.OutputRegister(), kSimd128ScratchReg);
      break;
    }
    case kRiscvI16x8ExtractLaneU: {
      __ VU.SetSimd128(E16);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       i.InputInt8(1));
      __ vmv_xs(i.OutputRegister(), kSimd128ScratchReg);
      __ slli(i.OutputRegister(), i.OutputRegister(), sizeof(void*) * 8 - 16);
      __ srli(i.OutputRegister(), i.OutputRegister(), sizeof(void*) * 8 - 16);
      break;
    }
    case kRiscvI16x8ExtractLaneS: {
      __ VU.SetSimd128(E16);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       i.InputInt8(1));
      __ vmv_xs(i.OutputRegister(), kSimd128ScratchReg);
      break;
    }
    case kRiscvI8x16ShrU: {
      __ VU.SetSimd128(E8);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsrl_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsrl_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 8);
      }
      break;
    }
    case kRiscvI16x8ShrU: {
      __ VU.SetSimd128(E16);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsrl_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsrl_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 16);
      }
      break;
    }
    case kRiscvI32x4TruncSatF64x2SZero: {
      __ VU.SetSimd128(E64);
      __ vmfeq_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(0));
      __ vmv_vv(kSimd128ScratchReg, i.InputSimd128Register(0));
      __ vmv_vx(i.OutputSimd128Register(), zero_reg);
      __ VU.SetSimd128Half(E32, tu);
      __ VU.set(FPURoundingMode::RTZ);
      __ vfncvt_x_f_w(i.OutputSimd128Register(), kSimd128ScratchReg,
                      MaskType::Mask);
      __ VU.set(FPURoundingMode::RNE);
      break;
    }
    case kRiscvI32x4TruncSatF64x2UZero: {
      __ VU.SetSimd128(E64);
      __ vmfeq_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(0));
      __ vmv_vv(kSimd128ScratchReg, i.InputSimd128Register(0));
      __ vmv_vx(i.OutputSimd128Register(), zero_reg);
      __ VU.SetSimd128Half(E32, tu);
      __ VU.set(FPURoundingMode::RTZ);
      __ vfncvt_xu_f_w(i.OutputSimd128Register(), kSimd128ScratchReg,
                       MaskType::Mask);
      __ VU.set(FPURoundingMode::RNE);
      break;
    }
    case kRiscvI32x4ShrU: {
      __ VU.SetSimd128(E32);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsrl_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsrl_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 32);
      }
      break;
    }
    case kRiscvI64x2ShrU: {
      __ VU.SetSimd128(E64);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsrl_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        if (is_uint5(i.InputInt6(1) % 64)) {
          __ vsrl_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     i.InputInt6(1) % 64);
        } else {
          __ li(kScratchReg, i.InputInt6(1) % 64);
          __ vsrl_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     kScratchReg);
        }
      }
      break;
    }
    case kRiscvI8x16ShrS: {
      __ VU.SetSimd128(E8);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsra_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsra_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 8);
      }
      break;
    }
    case kRiscvI16x8ShrS: {
      __ VU.SetSimd128(E16);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsra_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsra_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 16);
      }
      break;
    }
    case kRiscvI32x4ShrS: {
      __ VU.SetSimd128(E32);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsra_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsra_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 32);
      }
      break;
    }
    case kRiscvI64x2ShrS: {
      __ VU.SetSimd128(E64);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsra_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        if (is_uint5(i.InputInt6(1) % 64)) {
          __ vsra_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     i.InputInt6(1) % 64);
        } else {
          __ li(kScratchReg, i.InputInt6(1) % 64);
          __ vsra_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     kScratchReg);
        }
      }
      break;
    }
    case kRiscvI32x4ExtractLane: {
      __ WasmRvvExtractLane(i.OutputRegister(), i.InputSimd128Register(0),
                            i.InputInt8(1), E32, m1);
      break;
    }
    case kRiscvVAbs: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ vmslt_vx(v0, i.InputSimd128Register(0), zero_reg);
      __ vneg_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 MaskType::Mask);
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvI64x2ExtractLane: {
      __ WasmRvvExtractLane(i.OutputRegister(), i.InputSimd128Register(0),
                            i.InputInt8(1), E64, m1);
      break;
    }
#elif V8_TARGET_ARCH_RISCV32
    case kRiscvI64x2ExtractLane: {
      uint8_t imm_lane_idx = i.InputInt8(1);
      __ VU.SetSimd128(E32);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       (imm_lane_idx << 0x1) + 1);
      __ vmv_xs(i.OutputRegister(1), kSimd128ScratchReg);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       (imm_lane_idx << 0x1));
      __ vmv_xs(i.OutputRegister(0), kSimd128ScratchReg);
      break;
    }
#endif
    case kRiscvI8x16Shl: {
      __ VU.SetSimd128(E8);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsll_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsll_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 8);
      }
      break;
    }
    case kRiscvI16x8Shl: {
      __ VU.SetSimd128(E16);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsll_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsll_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 16);
      }
      break;
    }
    case kRiscvI32x4Shl: {
      __ VU.SetSimd128(E32);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsll_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        __ vsll_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputInt5(1) % 32);
      }
      break;
    }
    case kRiscvI64x2Shl: {
      __ VU.SetSimd128(E64);
      if (instr->InputAt(1)->IsRegister()) {
        __ vsll_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));
      } else {
        if (is_int5(i.InputInt6(1) % 64)) {
          __ vsll_vi(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     i.InputInt6(1) % 64);
        } else {
          __ li(kScratchReg, i.InputInt6(1) % 64);
          __ vsll_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                     kScratchReg);
        }
      }
      break;
    }
    case kRiscvI8x16ReplaceLane: {
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, 1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ VU.SetSimd128(E8);
      __ vmerge_vx(dst, i.InputRegister(2), src);
      break;
    }
    case kRiscvI16x8ReplaceLane: {
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E16);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ vmerge_vx(dst, i.InputRegister(2), src);
      break;
    }
#if V8_TARGET_ARCH_RISCV64
    case kRiscvI64x2ReplaceLane: {
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ vmerge_vx(dst, i.InputRegister(2), src);
      break;
    }
#elif V8_TARGET_ARCH_RISCV32
    case kRiscvI64x2ReplaceLaneI32Pair: {
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register dst = i.OutputSimd128Register();
      Register int64_low = i.InputRegister(2);
      Register int64_high = i.InputRegister(3);
      __ VU.SetSimd128(E32);
      __ vmv_vx(kSimd128ScratchReg, int64_high);
      __ vmv_sx(kSimd128ScratchReg, int64_low);
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ vfmv_fs(kScratchDoubleReg, kSimd128ScratchReg);
      __ vfmerge_vf(dst, kScratchDoubleReg, src);
      break;
    }
#endif
    case kRiscvI32x4ReplaceLane: {
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register dst = i.OutputSimd128Register();
      __ VU.SetSimd128(E32);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ vmerge_vx(dst, i.InputRegister(2), src);
      break;
    }
    case kRiscvV128AnyTrue: {
      __ VU.SetSimd128(E8);
      Register dst = i.OutputRegister();
      Label t;
      __ vmv_sx(kSimd128ScratchReg, zero_reg);
      __ vredmaxu_vs(kSimd128ScratchReg, i.InputSimd128Register(0),
                     kSimd128ScratchReg);
      __ vmv_xs(dst, kSimd128ScratchReg);
      __ beq(dst, zero_reg, &t);
      __ li(dst, 1);
      __ bind(&t);
      break;
    }
    case kRiscvVAllTrue: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      Register dst = i.OutputRegister();
      Label notalltrue;
      __ vmv_vi(kSimd128ScratchReg, -1);
      __ vredminu_vs(kSimd128ScratchReg, i.InputSimd128Register(0),
                     kSimd128ScratchReg);
      __ vmv_xs(dst, kSimd128ScratchReg);
      __ beqz(dst, &notalltrue);
      __ li(dst, 1);
      __ bind(&notalltrue);
      break;
    }
    case kRiscvI8x16Shuffle: {
      CheckRegisterConstraints(
          opcode, i, RiscvRegisterConstraint::kNoDestinationSourceOverlap);
      VRegister dst = i.OutputSimd128Register(),
                src0 = i.InputSimd128Register(0),
                src1 = i.InputSimd128Register(1);

#if V8_TARGET_ARCH_RISCV64
      int64_t imm1 = make_uint64(i.InputInt32(3), i.InputInt32(2));
      int64_t imm2 = make_uint64(i.InputInt32(5), i.InputInt32(4));
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, imm2);
      __ vmv_sx(kSimd128ScratchReg2, kScratchReg);
      __ vslideup_vi(kSimd128ScratchReg, kSimd128ScratchReg2, 1);
      __ li(kScratchReg, imm1);
      __ vmv_sx(kSimd128ScratchReg, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ VU.SetSimd128(E32);
      __ li(kScratchReg, i.InputInt32(5));
      __ vmv_vx(kSimd128ScratchReg2, kScratchReg);
      __ li(kScratchReg, i.InputInt32(4));
      __ vmv_sx(kSimd128ScratchReg2, kScratchReg);
      __ li(kScratchReg, i.InputInt32(3));
      __ vmv_vx(kSimd128ScratchReg, kScratchReg);
      __ li(kScratchReg, i.InputInt32(2));
      __ vmv_sx(kSimd128ScratchReg, kScratchReg);
      __ vslideup_vi(kSimd128ScratchReg, kSimd128ScratchReg2, 2);
#endif

      DCHECK_NE(dst, src0);
      DCHECK_NE(dst, src1);
      __ VU.SetSimd128(E8);
      __ vrgather_vv(dst, src0, kSimd128ScratchReg);
      __ vadd_vi(kSimd128ScratchReg, kSimd128ScratchReg, -16);
      __ vrgather_vv(kSimd128ScratchReg3, src1, kSimd128ScratchReg);
      __ vor_vv(dst, dst, kSimd128ScratchReg3);
      break;
    }
    case kRiscvI8x16Popcnt: {
      // Implement vector popcnt refer dense_popcnt
      //  int dense_popcnt(uint32_t n)
      //  {
      //      int count = 32;  // sizeof(uint32_t) * CHAR_BIT;
      //      n ^= 0xFF'FF'FF'FF;
      //      while(n)
      //      {
      //          --count;
      //          n &= n - 1;
      //      }
      //      return count;
      //  }
      VRegister dst_v = i.OutputSimd128Register(),
                src_v = i.InputSimd128Register(0);

      Label t, done;
      __ VU.SetSimd128(E8);
      __ vmv_vv(kSimd128ScratchReg, src_v);
      __ li(kScratchReg, 0xFF);
      __ vxor_vx(kSimd128ScratchReg, kSimd128ScratchReg, kScratchReg);
      __ vmv_vi(dst_v, 8);
      __ vmv_vi(kSimd128RegZero, 0);
      __ bind(&t);
      __ vmsne_vi(v0, kSimd128ScratchReg, 0);
      __ VU.SetSimd128(E16);
      __ vmv_xs(kScratchReg, v0);
      __ beqz(kScratchReg, &done);
      __ VU.SetSimd128(E8);
      __ vadd_vi(dst_v, dst_v, -1, MaskType::Mask);
      __ vadd_vi(kSimd128ScratchReg2, kSimd128ScratchReg, -1, MaskType::Mask);
      __ vand_vv(kSimd128ScratchReg, kSimd128ScratchReg2, kSimd128ScratchReg,
                 MaskType::Mask);
      __ Branch(&t);
      __ bind(&done);
      break;
    }
    case kRiscvVFNearestInt: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ Round(i.OutputSimd128Register(), i.InputSimd128Register(0),
               kScratchReg, kSimd128ScratchReg);
      break;
    }
    case kRiscvVFEq: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // The later vmerge.vi instruction implicitly uses the reserved
      // register 'v0', so we put the comparison output there.
      __ vmfeq_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmv_vi(kSimd128ScratchReg, 0);
      __ vmerge_vi(i.OutputSimd128Register(), -1, kSimd128ScratchReg);
      break;
    }
    case kRiscvVFNe: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // The later vmerge.vi instruction implicitly uses the reserved
      // register 'v0', so we put the comparison output there.
      __ vmfne_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmv_vi(kSimd128ScratchReg, 0);
      __ vmerge_vi(i.OutputSimd128Register(), -1, kSimd128ScratchReg);
      break;
    }
    case kRiscvVFLt: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // The later vmerge.vi instruction implicitly uses the reserved
      // register 'v0', so we put the comparison output there.
      __ vmflt_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmv_vi(kSimd128ScratchReg, 0);
      __ vmerge_vi(i.OutputSimd128Register(), -1, kSimd128ScratchReg);
      break;
    }
    case kRiscvVFLe: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // The later vmerge.vi instruction implicitly uses the reserved
      // register 'v0', so we put the comparison output there.
      __ vmfle_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmv_vi(kSimd128ScratchReg, 0);
      __ vmerge_vi(i.OutputSimd128Register(), -1, kSimd128ScratchReg);
      break;
    }
    case kRiscvVFTrunc: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ Trunc(i.OutputSimd128Register(), i.InputSimd128Register(0),
               kScratchReg, kSimd128ScratchReg);
      break;
    }
    case kRiscvF64x2Sqrt: {
      __ VU.SetSimd128(E64);
      __ vfsqrt_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF64x2Abs: {
      __ VU.SetSimd128(E64);
      __ vfabs_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvVFCeil: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ Ceil(i.OutputSimd128Register(), i.InputSimd128Register(0), kScratchReg,
              kSimd128ScratchReg);
      break;
    }
    case kRiscvVFFloor: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ Floor(i.OutputSimd128Register(), i.InputSimd128Register(0),
               kScratchReg, kSimd128ScratchReg);
      break;
    }
    case kRiscvF64x2ReplaceLane: {
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ vfmerge_vf(i.OutputSimd128Register(), i.InputSingleRegister(2),
                    i.InputSimd128Register(0));
      break;
    }
    case kRiscvVFMin: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // Detect NaNs. Simply compare the vector to itself. Only non-NaNs will
      // have their bit set.
      Simd128Register temp1 = v0;
      Simd128Register temp2 = kSimd128ScratchReg;
      Simd128Register mask_reg = v0;
      __ vmfeq_vv(temp1, i.InputSimd128Register(0), i.InputSimd128Register(0));
      __ vmfeq_vv(temp2, i.InputSimd128Register(1), i.InputSimd128Register(1));
      // Store the bits in v0 which will be implicitly used by the
      // vfmin_vv instruction (due to the Mask).
      __ vand_vv(mask_reg, temp2, temp1);

      // Fill the result vector with just NaNs.
      Simd128Register result = kSimd128ScratchReg;
      if (sew == E16) {
        __ li(kScratchReg, 0x7E00);
        __ vmv_vx(result, kScratchReg);
      } else if (sew == E32) {
        // Working on 32-bit floats.
        __ li(kScratchReg, kFP32DefaultNaN);
        __ vmv_vx(result, kScratchReg);
      } else {
#ifdef V8_TARGET_ARCH_RISCV32
        const int32_t kNaN = 0x7ff80000L, kNaNShift = 32;
        __ li(kScratchReg, kNaN);
        __ vmv_vx(result, kScratchReg);
        __ li(kScratchReg, kNaNShift);
        __ vsll_vx(result, result, kScratchReg);
#else
        __ li(kScratchReg, 0x7ff8000000000000L);
        __ vmv_vx(result, kScratchReg);
#endif
      }
      // Take the min for all non-NaN values and replace them in the result
      // vector.
      __ vfmin_vv(result, i.InputSimd128Register(1), i.InputSimd128Register(0),
                  Mask);
      __ vmv_vv(i.OutputSimd128Register(), result);
      break;
    }
    case kRiscvVFMax: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      // Detect NaNs. Simply compare the vector to itself. Only non-NaNs will
      // have their bit set.
      Simd128Register temp1 = v0;
      Simd128Register temp2 = kSimd128ScratchReg;
      Simd128Register mask_reg = v0;
      __ vmfeq_vv(temp1, i.InputSimd128Register(0), i.InputSimd128Register(0));
      __ vmfeq_vv(temp2, i.InputSimd128Register(1), i.InputSimd128Register(1));
      // Store the bits in v0 which will be implicitly used by the
      // vfmax_vv instruction (due to the Mask).
      __ vand_vv(mask_reg, temp2, temp1);

      // Fill the result vector with just NaNs.
      Simd128Register result = kSimd128ScratchReg;
      if (sew == E16) {
        __ li(kScratchReg, 0x7E00);
        __ vmv_vx(result, kScratchReg);
      } else if (sew == E32) {
        // Working on 32-bit floats.
        __ li(kScratchReg, kFP32DefaultNaN);
        __ vmv_vx(result, kScratchReg);
      } else {
#ifdef V8_TARGET_ARCH_RISCV32
        const int32_t kNaN = 0x7ff80000L, kNaNShift = 32;
        __ li(kScratchReg, kNaN);
        __ vmv_vx(result, kScratchReg);
        __ li(kScratchReg, kNaNShift);
        __ vsll_vx(result, result, kScratchReg);
#else
        __ li(kScratchReg, 0x7ff8000000000000L);
        __ vmv_vx(result, kScratchReg);
#endif
      }
      // Take the max for all non-NaN values and replace them in the result
      // vector.
      __ vfmax_vv(result, i.InputSimd128Register(1), i.InputSimd128Register(0),
                  Mask);
      __ vmv_vv(i.OutputSimd128Register(), result);
      break;
    }
    case kRiscvF64x2Pmax: {
      __ VU.SetSimd128(E64);
      __ vmflt_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF64x2Pmin: {
      __ VU.SetSimd128(E64);
      __ vmflt_vv(v0, i.InputSimd128Register(1), i.InputSimd128Register(0));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF64x2ExtractLane: {
      __ VU.SetSimd128(E64);
      if (is_uint5(i.InputInt8(1))) {
        __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                         i.InputInt8(1));
      } else {
        __ li(kScratchReg, i.InputInt8(1));
        __ vslidedown_vx(kSimd128ScratchReg, i.InputSimd128Register(0),
                         kScratchReg);
      }
      __ vfmv_fs(i.OutputDoubleRegister(), kSimd128ScratchReg);
      break;
    }
    case kRiscvF64x2PromoteLowF32x4: {
      __ VU.SetSimd128Half(E32);
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vfwcvt_f_f_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      } else {
        __ vfwcvt_f_f_v(kSimd128ScratchReg3, i.InputSimd128Register(0));
        __ VU.SetSimd128(E64);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg3);
      }
      break;
    }
    case kRiscvF64x2ConvertLowI32x4S: {
      __ VU.SetSimd128Half(E32);
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vfwcvt_f_x_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      } else {
        __ vfwcvt_f_x_v(kSimd128ScratchReg3, i.InputSimd128Register(0));
        __ VU.SetSimd128(E64);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg3);
      }
      break;
    }
    case kRiscvF64x2ConvertLowI32x4U: {
      __ VU.SetSimd128Half(E32);
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vfwcvt_f_xu_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      } else {
        __ vfwcvt_f_xu_v(kSimd128ScratchReg3, i.InputSimd128Register(0));
        __ VU.SetSimd128(E64);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg3);
      }
      break;
    }
    case kRiscvF64x2Qfma: {
      __ VU.SetSimd128(E64);
      __ vfmadd_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                   i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF64x2Qfms: {
      __ VU.SetSimd128(E64);
      __ vfnmsub_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                    i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4ExtractLane: {
      __ VU.SetSimd128(E32);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                       i.InputInt8(1));
      __ vfmv_fs(i.OutputDoubleRegister(), kSimd128ScratchReg);
      break;
    }
    case kRiscvF32x4DemoteF64x2Zero: {
      __ VU.SetSimd128Half(E32);
      __ vfncvt_f_f_w(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ VU.SetSimd128(E32);
      __ vmv_vi(v0, 12);
      __ vmerge_vx(i.OutputSimd128Register(), zero_reg,
                   i.OutputSimd128Register());
      break;
    }
    case kRiscvF32x4Abs: {
      __ VU.SetSimd128(E32);
      __ vfabs_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Abs: {
      __ VU.SetSimd128(E16);
      __ vfabs_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8DemoteF32x4Zero: {
      __ VU.SetSimd128Half(E16);
      __ vfncvt_f_f_w(i.OutputSimd128Register(), i.InputSimd128Register(0));
      __ VU.SetSimd128(E16);
      __ li(kScratchReg, 0b11110000);
      __ vmv_sx(v0, kScratchReg);
      __ vmerge_vx(i.OutputSimd128Register(), zero_reg,
                   i.OutputSimd128Register());
      break;
    }
    case kRiscvF16x8DemoteF64x2Zero: {
      // convert the first two lanes of f64 to f16
      // and store them in the first two lanes of
      // the output vector
      __ VU.SetSimd128(E64);
      __ vfmv_fs(kScratchDoubleReg, i.InputSimd128Register(0));
      __ fcvt_h_d(kScratchDoubleReg, kScratchDoubleReg);
      __ fmv_x_h(kScratchReg, kScratchDoubleReg);
      __ VU.SetSimd128(E16, tu);
      __ vmv_vx(kSimd128ScratchReg3, zero_reg);
      __ vmv_sx(kSimd128ScratchReg3, kScratchReg);
      // convert the second two lanes of f64 to f16
      __ VU.SetSimd128(E64);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0), 1);
      __ vfmv_fs(kScratchDoubleReg, kSimd128ScratchReg);
      __ fcvt_h_d(kScratchDoubleReg, kScratchDoubleReg);
      __ fmv_x_h(kScratchReg2, kScratchDoubleReg);
      __ VU.SetSimd128(E16);
      __ li(kScratchReg, 0b10);
      __ vmv_sx(v0, kScratchReg);
      __ vmerge_vx(i.OutputSimd128Register(), kScratchReg2,
                   kSimd128ScratchReg3);
      break;
    }
    case kRiscvF32x4PromoteLowF16x8: {
      __ VU.SetSimd128Half(E16);
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vfwcvt_f_f_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      } else {
        __ vfwcvt_f_f_v(kSimd128ScratchReg3, i.InputSimd128Register(0));
        __ VU.SetSimd128(E16);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg3);
      }
      break;
    }
    case kRiscvVFcvtFXU: {
      __ VU.SetSimd128(DecodeElementWidth(instr->opcode()));
      __ vfcvt_f_xu_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvVFcvtFX: {
      __ VU.SetSimd128(DecodeElementWidth(instr->opcode()));
      __ vfcvt_f_x_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4ReplaceLane: {
      __ VU.SetSimd128(E32);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ fmv_x_w(kScratchReg, i.InputSingleRegister(2));
      __ vmerge_vx(i.OutputSimd128Register(), kScratchReg,
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Splat: {
      __ VU.SetSimd128(E16);
      __ fcvt_h_s(kScratchDoubleReg, i.InputDoubleRegister(0));
      __ fmv_x_h(kScratchReg, kScratchDoubleReg);
      __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
      break;
    }
    case kRiscvF16x8ExtractLane: {
      __ VU.SetSimd128(E16);
      if (is_uint5(i.InputInt8(1))) {
        __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0),
                         i.InputInt8(1));
      } else {
        __ li(kScratchReg, i.InputInt8(1));
        __ vslidedown_vx(kSimd128ScratchReg, i.InputSimd128Register(0),
                         kScratchReg);
      }
      __ vfmv_fs(kScratchDoubleReg, kSimd128ScratchReg);
      __ fcvt_s_h(i.OutputSingleRegister(), kScratchDoubleReg);
      break;
    }
    case kRiscvF16x8ReplaceLane: {
      __ VU.SetSimd128(E16);
      __ li(kScratchReg, 0x1 << i.InputInt8(1));
      __ vmv_sx(v0, kScratchReg);
      __ fcvt_h_s(kScratchDoubleReg, i.InputSingleRegister(2));
      __ fmv_x_h(kScratchReg, kScratchDoubleReg);
      __ vmerge_vx(i.OutputSimd128Register(), kScratchReg,
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4Pmax: {
      __ VU.SetSimd128(E32);
      __ vmflt_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4Pmin: {
      __ VU.SetSimd128(E32);
      __ vmflt_vv(v0, i.InputSimd128Register(1), i.InputSimd128Register(0));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Pmax: {
      __ VU.SetSimd128(E16);
      __ vmflt_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Pmin: {
      __ VU.SetSimd128(E16);
      __ vmflt_vv(v0, i.InputSimd128Register(1), i.InputSimd128Register(0));
      __ vmerge_vv(i.OutputSimd128Register(), i.InputSimd128Register(1),
                   i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4Sqrt: {
      __ VU.SetSimd128(E32);
      __ vfsqrt_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Sqrt: {
      __ VU.SetSimd128(E16);
      __ vfsqrt_v(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4Qfma: {
      __ VU.SetSimd128(E32);
      __ vfmadd_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                   i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF32x4Qfms: {
      __ VU.SetSimd128(E32);
      __ vfnmsub_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                    i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Qfma: {
      __ VU.SetSimd128(E16);
      __ vfmadd_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                   i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvF16x8Qfms: {
      __ VU.SetSimd128(E16);
      __ vfnmsub_vv(i.InputSimd128Register(0), i.InputSimd128Register(1),
                    i.InputSimd128Register(2));
      __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvI32x4SConvertI16x8Low: {
      __ VU.SetSimd128(E32);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vsext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvI32x4UConvertI16x8Low: {
      __ VU.SetSimd128(E32);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vzext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvI16x8SConvertI8x16High: {
      __ VU.SetSimd128(E8);
      __ vslidedown_vi(v0, i.InputSimd128Register(0), 8);
      __ VU.SetSimd128(E16);
      __ vsext_vf2(i.OutputSimd128Register(), v0);
      break;
    }
    case kRiscvI16x8SConvertI32x4: {
      VRegister dst = i.OutputSimd128Register(),
                src0 = i.InputSimd128Register(0),
                src1 = i.InputSimd128Register(1);
      if (CpuFeatures::vlen() > 128) {
        __ VU.SetSimd128x2(E32);
        if (src0 == src1) {
          __ vmv_vv(kSimd128ScratchReg2, src0);
          src0 = kSimd128ScratchReg2;
        }
        // Overwrites part of the input register, but only bits that are outside
        // the 128-bit range.
        __ vslideup_vi(src0, src1, 4);
        __ VU.SetSimd128(E16);
        __ vnclip_vi(dst, src0, 0);

      } else {
        CheckRegisterConstraints(
            opcode, i, RiscvRegisterConstraint::kRegisterGroupNoOverlap);
        __ VU.SetSimd128(E16);
        // Implicitly uses src1, which is part of the register group.
        __ vnclip_vi(dst, src0, 0);
      }
      break;
    }
    case kRiscvI16x8UConvertI32x4: {
      VRegister dst = i.OutputSimd128Register(),
                src0 = i.InputSimd128Register(0),
                src1 = i.InputSimd128Register(1);
      if (CpuFeatures::vlen() > 128) {
        __ VU.SetSimd128x2(E32);
        if (src0 == src1) {
          __ vmv_vv(kSimd128ScratchReg2, src0);
          src0 = kSimd128ScratchReg2;
        }
        // Overwrites part of the input register, but only bits that are outside
        // the 128-bit range.
        __ vslideup_vi(src0, src1, 4);
        // Clip negative values to zero.
        __ vmax_vx(kSimd128ScratchReg, src0, zero_reg);
        __ VU.SetSimd128(E16);
        __ vnclipu_vi(dst, kSimd128ScratchReg, 0);
      } else {
        CheckRegisterConstraints(
            opcode, i, RiscvRegisterConstraint::kRegisterGroupNoOverlap);
        // Clip negative values to zero.
        __ VU.SetSimd128x2(E32);
        // Implicitly uses kSimd128ScratchReg2 and src1, which are part of the
        // register groups.
        DCHECK(kSimd128ScratchReg.code() + 1 == kSimd128ScratchReg2.code());
        __ vmax_vx(kSimd128ScratchReg, i.InputSimd128Register(0), zero_reg);
        // Convert the clipped values to 16-bit positive integers.
        __ VU.SetSimd128(E16);
        // Implicitly uses kSimd128ScratchReg2, which is part of the register
        // group.
        __ vnclipu_vi(dst, kSimd128ScratchReg, 0);
      }
      break;
    }
    case kRiscvI8x16RoundingAverageU: {
      // Lanewise (x + y + 1) / 2.
      __ VU.SetSimd128(E8);
      Simd128Register temp = kSimd128ScratchReg;
      __ vwaddu_vv(temp, i.InputSimd128Register(0), i.InputSimd128Register(1));
      Simd128Register temp2 = kSimd128ScratchReg3;
      __ li(kScratchReg, 1);
      __ vwaddu_wx(temp2, temp, kScratchReg);
      Simd128Register temp3 = kSimd128ScratchReg3;
      __ VU.SetSimd128x2(E16);
      __ li(kScratchReg, 2);
      __ vdivu_vx(temp3, temp2, kScratchReg);
      __ VU.SetSimd128(E8);
      __ vnclipu_vi(i.OutputSimd128Register(), temp3, 0);
      break;
    }
    case kRiscvI8x16SConvertI16x8: {
      VRegister dst = i.OutputSimd128Register(),
                src0 = i.InputSimd128Register(0),
                src1 = i.InputSimd128Register(1);
      if (CpuFeatures::vlen() > 128) {
        __ VU.SetSimd128x2(E16);
        if (src0 == src1) {
          __ vmv_vv(kSimd128ScratchReg2, src0);
          src0 = kSimd128ScratchReg2;
        }
        // Overwrites part of the input register, but only bits that are outside
        // the 128-bit range.
        __ vslideup_vi(src0, src1, 8);
        __ VU.SetSimd128(E8);
        __ vnclip_vi(dst, src0, 0);
      } else {
        CheckRegisterConstraints(
            opcode, i, RiscvRegisterConstraint::kRegisterGroupNoOverlap);
        __ VU.SetSimd128(E8);
        // If the vector size is only 128 bits, implicitly uses src1, which is
        // part of the register group.
        __ vnclip_vi(dst, src0, 0);
      }
      break;
    }
    case kRiscvI8x16UConvertI16x8: {
      VRegister dst = i.OutputSimd128Register(),
                src0 = i.InputSimd128Register(0),
                src1 = i.InputSimd128Register(1);
      if (CpuFeatures::vlen() > 128) {
        __ VU.SetSimd128x2(E16);
        if (src0 == src1) {
          __ vmv_vv(kSimd128ScratchReg2, src0);
          src0 = kSimd128ScratchReg2;
        }
        // Overwrites part of the input register, but only bits that are outside
        // the 128-bit range.
        __ vslideup_vi(src0, src1, 8);
        // Clip negative values to zero.
        __ vmax_vx(kSimd128ScratchReg, src0, zero_reg);
        __ VU.SetSimd128(E8);
        __ vnclipu_vi(dst, kSimd128ScratchReg, 0);
      } else {
        CheckRegisterConstraints(
            opcode, i, RiscvRegisterConstraint::kRegisterGroupNoOverlap);
        // Clip negative values to zero.
        __ VU.SetSimd128x2(E16);
        // Implicitly uses kSimd128ScratchReg2 and src1, which are part of the
        // register groups.
        DCHECK(kSimd128ScratchReg.code() + 1 == kSimd128ScratchReg2.code());
        __ vmax_vx(kSimd128ScratchReg, src0, zero_reg);
        // Convert the clipped values.
        __ VU.SetSimd128(E8);
        // Implicitly uses kSimd128ScratchReg2, which is part of the register
        // group.
        __ vnclipu_vi(dst, kSimd128ScratchReg, 0);
      }
      break;
    }
    case kRiscvI16x8RoundingAverageU: {
      // Lanewise (x + y + 1) / 2.
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      // Used as a register group together with kSimd128ScratchReg2.
      Simd128Register temp = kSimd128ScratchReg;
      __ VU.SetSimd128(E16);
      __ vwaddu_vv(temp, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ li(kScratchReg, 1);
      __ vwaddu_wx(temp, temp, kScratchReg);
      __ VU.SetSimd128x2(E32);
      __ li(kScratchReg, 2);
      __ vdivu_vx(temp, temp, kScratchReg);
      __ VU.SetSimd128(E16);
      // Reduces the register group down to a single register.
      __ vnclipu_vi(i.OutputSimd128Register(), temp, 0);
      break;
    }
    case kRiscvI32x4DotI16x8S: {
      constexpr int32_t FIRST_INDEX = 0b01010101;
      constexpr int32_t SECOND_INDEX = 0b10101010;
      // kSimd128ScratchReg is used as a register group together with
      // kSimd128ScratchReg2.
      // kSimd128ScratchReg3 and kSimd128ScratchReg4 are used as a register
      // group (independently), but neither will write in the second register
      // of the group.
      Simd128Register temp = kSimd128ScratchReg;
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      static_assert((kSimd128ScratchReg3.code() & 1) == 0);
      static_assert((kSimd128ScratchReg4.code() & 1) == 0);
      Simd128Register temp1 = kSimd128ScratchReg3;
      Simd128Register temp2 = kSimd128ScratchReg4;
      __ VU.SetSimd128(E16);
      __ vwmul_vv(temp, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ VU.SetSimd128x2(E32, CpuFeatures::vlen() == 128 ? tu : ta);
      __ li(kScratchReg, FIRST_INDEX);
      __ vmv_sx(v0, kScratchReg);
      // The vcompress_vv instruction will not overwrite any bits in the
      // register that follows temp{1|2}, as we have only 4 1-bits in the
      // index constants, and the tail is set to undisturbed (tu).
      __ vcompress_vv(temp1, temp, v0);
      __ li(kScratchReg, SECOND_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(temp2, temp, v0);
      __ VU.SetSimd128(E32);
      __ vadd_vv(i.OutputSimd128Register(), temp1, temp2);
      break;
    }
    case kRiscvI16x8DotI8x16I7x16S: {
      constexpr int32_t FIRST_INDEX = 0b0101010101010101;
      constexpr int32_t SECOND_INDEX = 0b1010101010101010;
      // kSimd128ScratchReg is used as a register group together with
      // kSimd128ScratchReg2.
      // kSimd128ScratchReg3 and kSimd128ScratchReg4 are used as a register
      // group (independently), but neither will write in the second register
      // of the group.
      Simd128Register temp = kSimd128ScratchReg;
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      static_assert((kSimd128ScratchReg3.code() & 1) == 0);
      static_assert((kSimd128ScratchReg4.code() & 1) == 0);
      Simd128Register temp1 = kSimd128ScratchReg3;
      Simd128Register temp2 = kSimd128ScratchReg4;
      __ VU.SetSimd128(E8);
      __ vwmul_vv(temp, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ VU.SetSimd128x2(E16, CpuFeatures::vlen() == 128 ? tu : ta);
      __ li(kScratchReg, FIRST_INDEX);
      __ vmv_sx(v0, kScratchReg);
      // The vcompress_vv instruction will not overwrite any bits in the
      // register that follows temp{1|2}, as we have only 8 1-bits in the
      // index constants, and the tail is set to undisturbed (tu).
      __ vcompress_vv(temp1, temp, v0);
      __ li(kScratchReg, SECOND_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(temp2, temp, v0);
      __ VU.SetSimd128(E16);
      __ vadd_vv(i.OutputSimd128Register(), temp1, temp2);
      break;
    }
    case kRiscvI32x4DotI8x16I7x16AddS: {
      CheckRegisterConstraints(opcode, i,
                               RiscvRegisterConstraint::kNoInput2Overlap);
      constexpr int32_t FIRST_INDEX = 0b0001000100010001;
      constexpr int32_t SECOND_INDEX = 0b0010001000100010;
      constexpr int32_t THIRD_INDEX = 0b0100010001000100;
      constexpr int32_t FOURTH_INDEX = 0b1000100010001000;
      // kSimd128ScratchReg is used as a register group together with
      // kSimd128ScratchReg2.
      Simd128Register intermediate = kSimd128ScratchReg;
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      __ VU.SetSimd128(E8);
      __ vwmul_vv(intermediate, i.InputSimd128Register(0),
                  i.InputSimd128Register(1));

      // Extract the four different parts of the result vector.
      // Each of these registers must be a register group that doesn't
      // overlap with the intermediate register group.
      // The scratch registers 3 and 4, are guaranteed to be at even indices.
      Simd128Register compressed_part1 = kSimd128ScratchReg3;
      Simd128Register compressed_part2 = kSimd128ScratchReg4;
      Simd128Register temp = i.TempSimd128Register(0);
      Simd128Register output = i.OutputSimd128Register();

      // The vcompress_vv instructions below will not overwrite any bits in the
      // register that follows compressed_part{1|2}, as we have only 8 1-bits
      // in the index constants and the tail is set to undisturbed (tu).
      __ VU.SetSimd128x2(E16, CpuFeatures::vlen() == 128 ? tu : ta);
      __ li(kScratchReg, FIRST_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(compressed_part1, intermediate, v0);
      __ li(kScratchReg, SECOND_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(compressed_part2, intermediate, v0);

      __ VU.SetSimd128Half(E16);
      __ vwadd_vv(temp, compressed_part1, compressed_part2);

      __ VU.SetSimd128x2(E16, CpuFeatures::vlen() == 128 ? tu : ta);
      __ li(kScratchReg, THIRD_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(compressed_part1, intermediate, v0);
      __ li(kScratchReg, FOURTH_INDEX);
      __ vmv_sx(v0, kScratchReg);
      __ vcompress_vv(compressed_part2, intermediate, v0);

      __ VU.SetSimd128Half(E16);
      __ vwadd_vv(output, compressed_part1, compressed_part2);

      __ VU.SetSimd128(E32);
      __ vadd_vv(output, output, temp);
      __ vadd_vv(output, output, i.InputSimd128Register(2));
      break;
    }
    case kRiscvI64x2SConvertI32x4Low: {
      __ VU.SetSimd128(E64);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vsext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvI64x2SConvertI32x4High: {
      __ VU.SetSimd128(E32);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0), 2);
      __ VU.SetSimd128(E64);
      __ vsext_vf2(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kRiscvI64x2UConvertI32x4Low: {
      __ VU.SetSimd128(E64);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vzext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvI64x2UConvertI32x4High: {
      __ VU.SetSimd128(E32);
      __ vslidedown_vi(kSimd128ScratchReg, i.InputSimd128Register(0), 2);
      __ VU.SetSimd128(E64);
      __ vzext_vf2(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kRiscvVFcvtXF: {
      VSew sew = DecodeElementWidth(instr->opcode());
      __ VU.SetSimd128(sew);
      __ VU.set(FPURoundingMode::RTZ);
      __ vmfeq_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(0));
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vmv_vx(i.OutputSimd128Register(), zero_reg);
        __ vfcvt_x_f_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                       Mask);
      } else {
        __ vmv_vx(kSimd128ScratchReg, zero_reg);
        __ vfcvt_x_f_v(kSimd128ScratchReg, i.InputSimd128Register(0), Mask);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg);
      }
      __ VU.set(FPURoundingMode::RNE);
      break;
    }
    case kRiscvVFcvtXUF: {
      VSew sew = DecodeElementWidth(instr->opcode());
      __ VU.SetSimd128(sew);
      __ VU.set(FPURoundingMode::RTZ);
      __ vmfeq_vv(v0, i.InputSimd128Register(0), i.InputSimd128Register(0));
      if (i.OutputSimd128Register() != i.InputSimd128Register(0)) {
        __ vmv_vx(i.OutputSimd128Register(), zero_reg);
        __ vfcvt_xu_f_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                        Mask);
      } else {
        __ vmv_vx(kSimd128ScratchReg, zero_reg);
        __ vfcvt_xu_f_v(kSimd128ScratchReg, i.InputSimd128Register(0), Mask);
        __ vmv_vv(i.OutputSimd128Register(), kSimd128ScratchReg);
      }
      __ VU.set(FPURoundingMode::RNE);
      break;
    }
    case kRiscvI32x4SConvertI16x8High: {
      __ VU.SetSimd128(E16);
      Simd128Register temp = kSimd128ScratchReg;
      __ vslidedown_vi(temp, i.InputSimd128Register(0), 4);
      __ VU.SetSimd128(E32);
      __ vsext_vf2(i.OutputSimd128Register(), temp);
      break;
    }
    case kRiscvI32x4UConvertI16x8High: {
      __ VU.SetSimd128(E16);
      Simd128Register temp = kSimd128ScratchReg;
      __ vslidedown_vi(temp, i.InputSimd128Register(0), 4);
      __ VU.SetSimd128(E32);
      __ vzext_vf2(i.OutputSimd128Register(), temp);
      break;
    }
    case kRiscvI16x8SConvertI8x16Low: {
      __ VU.SetSimd128(E16);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vsext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvI16x8UConvertI8x16High: {
      __ VU.SetSimd128(E8);
      Simd128Register temp = kSimd128ScratchReg;
      __ vslidedown_vi(temp, i.InputSimd128Register(0), 8);
      __ VU.SetSimd128(E16);
      __ vzext_vf2(i.OutputSimd128Register(), temp);
      break;
    }
    case kRiscvI16x8UConvertI8x16Low: {
      __ VU.SetSimd128(E16);
      auto src = i.InputSimd128Register(0);
      if (i.OutputSimd128Register() == src) {
        // We could also add a register constraint to avoid this, but
        // in this case it's simpler to just copy the source into a scratch
        // register.
        __ vmv_vv(kSimd128ScratchReg, src);
        src = kSimd128ScratchReg;
      }
      __ vzext_vf2(i.OutputSimd128Register(), src);
      break;
    }
    case kRiscvExtAddPairwiseS: {
      auto sew = DecodeElementWidth(opcode);
      DCHECK(sew == E8 || sew == E16);
      uint64_t index1 = (sew == E8) ? 0x0E0C0A0806040200 : 0x0006000400020000;
      uint64_t index2 = (sew == E8) ? 0x0F0D0B0907050301 : 0x0007000500030001;
      Simd128Register index_reg1 = kSimd128ScratchReg;
      Simd128Register index_reg2 = kSimd128ScratchReg2;
#if V8_TARGET_ARCH_RISCV64
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, index1);
      __ vmv_sx(index_reg1, kScratchReg);
      __ li(kScratchReg, index2);
      __ vmv_sx(index_reg2, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ VU.SetSimd128(E32);
      __ li(kScratchReg, static_cast<uint32_t>(index1 >> 32));
      __ vmv_vx(index_reg1, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index1 & 0xFFFFFFFF));
      __ vmv_sx(index_reg1, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index2 >> 32));
      __ vmv_vx(index_reg2, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index2 & 0xFFFFFFFF));
      __ vmv_sx(index_reg2, kScratchReg);
#endif
      Simd128Register src1 = kSimd128ScratchReg3;
      Simd128Register src2 = kSimd128ScratchReg4;
      __ VU.SetSimd128(sew);
      __ vrgather_vv(src1, i.InputSimd128Register(0), index_reg1);
      __ vrgather_vv(src2, i.InputSimd128Register(0), index_reg2);
      __ VU.SetSimd128Half(sew);
      __ vwadd_vv(i.OutputSimd128Register(), src1, src2);
      break;
    }
    case kRiscvExtAddPairwiseU: {
      auto sew = DecodeElementWidth(opcode);
      DCHECK(sew == E8 || sew == E16);
      uint64_t index1 = (sew == E8) ? 0x0E0C0A0806040200 : 0x0006000400020000;
      uint64_t index2 = (sew == E8) ? 0x0F0D0B0907050301 : 0x0007000500030001;
      Simd128Register index_reg1 = kSimd128ScratchReg;
      Simd128Register index_reg2 = kSimd128ScratchReg2;
#if V8_TARGET_ARCH_RISCV64
      __ VU.SetSimd128(E64);
      __ li(kScratchReg, index1);
      // We only set element 0 here. The gather below might thus use an
      // uninitialized element 1 for the remaining 64 bits. However, that's
      // fine, since we are halving the register when we do the
      // vwadd_vv below (mf2), thus not using the elements that were gathered
      // with the uninitialized element 1.
      __ vmv_sx(index_reg1, kScratchReg);
      __ li(kScratchReg, index2);
      __ vmv_sx(index_reg2, kScratchReg);
#elif V8_TARGET_ARCH_RISCV32
      __ VU.SetSimd128(E32);
      __ li(kScratchReg, static_cast<uint32_t>(index1 >> 32));
      __ vmv_vx(index_reg1, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index1 & 0xFFFFFFFF));
      __ vmv_sx(index_reg1, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index2 >> 32));
      __ vmv_vx(index_reg2, kScratchReg);
      __ li(kScratchReg, static_cast<uint32_t>(index2 & 0xFFFFFFFF));
      __ vmv_sx(index_reg2, kScratchReg);
#endif
      Simd128Register src1 = kSimd128ScratchReg3;
      Simd128Register src2 = kSimd128ScratchReg4;
      __ VU.SetSimd128(sew);
      __ vrgather_vv(src1, i.InputSimd128Register(0), index_reg1);
      __ vrgather_vv(src2, i.InputSimd128Register(0), index_reg2);
      __ VU.SetSimd128Half(sew);
      __ vwaddu_vv(i.OutputSimd128Register(), src1, src2);
      break;
    }
    case kRiscvExtMulLowS: {
      auto sew = DecodeElementWidth(opcode);
      CheckRegisterConstraints(
          opcode, i, RiscvRegisterConstraint::kNoDestinationSourceOverlap);
      __ VU.SetSimd128Half(sew);
      __ vwmul_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvExtMulHighS: {
      auto sew = DecodeElementWidth(opcode);
      int sew_bits = SewToInt(static_cast<VSew>(sew));
      int shift_amount = 128 / sew_bits / 2;
      DCHECK(sew == E8 || sew == E16 || sew == E32);
      __ VU.SetSimd128(sew);
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      Simd128Register t1 = kSimd128ScratchReg;
      Simd128Register t2 = kSimd128ScratchReg2;
      __ vslidedown_vi(t1, i.InputSimd128Register(0), shift_amount);
      __ vslidedown_vi(t2, i.InputSimd128Register(1), shift_amount);
      __ VU.SetSimd128Half(sew);
      __ vwmul_vv(i.OutputSimd128Register(), t1, t2);
      break;
    }
    case kRiscvExtMulLowU: {
      auto sew = DecodeElementWidth(opcode);
      CheckRegisterConstraints(
          opcode, i, RiscvRegisterConstraint::kNoDestinationSourceOverlap);
      __ VU.SetSimd128Half(sew);
      __ vwmulu_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kRiscvExtMulHighU: {
      auto sew = DecodeElementWidth(opcode);
      int sew_bits = SewToInt(static_cast<VSew>(sew));
      int shift_amount = 128 / sew_bits / 2;
      DCHECK(sew == E8 || sew == E16 || sew == E32);
      __ VU.SetSimd128(sew);
      static_assert((kSimd128ScratchReg.code() & 1) == 0);
      static_assert(kSimd128ScratchReg.code() + 1 ==
                    kSimd128ScratchReg2.code());
      Simd128Register t1 = kSimd128ScratchReg;
      Simd128Register t2 = kSimd128ScratchReg2;
      __ vslidedown_vi(t1, i.InputSimd128Register(0), shift_amount);
      __ vslidedown_vi(t2, i.InputSimd128Register(1), shift_amount);
      __ VU.SetSimd128Half(sew);
      __ vwmulu_vv(i.OutputSimd128Register(), t1, t2);
      break;
    }
#if V8_TARGET_ARCH_RISCV32
    case kRiscvI64x2SplatI32Pair: {
      __ VU.SetSimd128(E32);
      __ vmv_vi(v0, 0b0101);
      __ vmv_vx(kSimd128ScratchReg, i.InputRegister(1));
      __ vmerge_vx(i.OutputSimd128Register(), i.InputRegister(0),
                   kSimd128ScratchReg);
      break;
    }
#endif
    case kRiscvBitMask: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      Simd128Register temp = kSimd128ScratchReg;
      __ vmslt_vi(temp, i.InputSimd128Register(0), 0);
      __ VU.SetSimd128(E32);
      __ vmv_xs(i.OutputRegister(), temp);
      uint32_t mask;
      switch (sew) {
        case E8:
          mask = 0xFFFF;
          break;
        case E16:
          mask = 0xFF;
          break;
        case E32:
          mask = 0xF;
          break;
        case E64:
          mask = 0x3;
          break;
        default:
          UNREACHABLE();
      }
      __ And(i.OutputRegister(), i.OutputRegister(), Operand(mask));
      break;
    }
    case kRiscvVaddVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vadd_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVsubVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vsub_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVmv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      if (instr->InputAt(0)->IsSimd128Register()) {
        __ vmv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      } else if (instr->InputAt(0)->IsRegister()) {
        __ vmv_vx(i.OutputSimd128Register(), i.InputRegister(0));
      } else {
        if (i.ToConstant(instr->InputAt(0)).FitsInInt32() &&
            is_int8(i.InputInt32(0))) {
          __ vmv_vi(i.OutputSimd128Register(), i.InputInt8(0));
        } else {
          __ li(kScratchReg, i.InputInt64(0));
          __ vmv_vx(i.OutputSimd128Register(), kScratchReg);
        }
      }
      break;
    }
    case kRiscvVfmvVf: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfmv_vf(i.OutputSimd128Register(), i.InputDoubleRegister(0));
      break;
    }
    case kRiscvVnegVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vneg_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvVfnegVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfneg_vv(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kRiscvVmaxuVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vmaxu_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVmax: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      if (instr->InputAt(1)->IsSimd128Register()) {
        __ vmax_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      } else if (instr->InputAt(1)->IsRegister()) {
        __ vmax_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputRegister(1));

      } else {
        DCHECK(instr->InputAt(1)->IsImmediate());
        __ li(kScratchReg, i.InputInt64(1));
        __ vmax_vx(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kScratchReg);
      }
      break;
    }
    case kRiscvVminuVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vminu_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVminsVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vmin_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVmulVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vmul_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVgtsVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvGtS(i.OutputSimd128Register(), i.InputSimd128Register(0),
                    i.InputSimd128Register(1));
      break;
    }
    case kRiscvVgesVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvGeS(i.OutputSimd128Register(), i.InputSimd128Register(0),
                    i.InputSimd128Register(1));
      break;
    }
    case kRiscvVgeuVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvGeU(i.OutputSimd128Register(), i.InputSimd128Register(0),
                    i.InputSimd128Register(1));
      break;
    }
    case kRiscvVgtuVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvGtU(i.OutputSimd128Register(), i.InputSimd128Register(0),
                    i.InputSimd128Register(1));
      break;
    }
    case kRiscvVeqVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvEq(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kRiscvVneVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ WasmRvvNe(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kRiscvVaddSatSVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vsadd_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVaddSatUVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vsaddu_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kRiscvVsubSatSVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vssub_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVsubSatUVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vssubu_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kRiscvVfaddVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfadd_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVfsubVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfsub_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVfmulVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfmul_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVfdivVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vfdiv_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvVandVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vand_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVorVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vor_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kRiscvVxorVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vxor_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kRiscvVsmulVv: {
      auto sew = DecodeElementWidth(opcode);
      __ VU.SetSimd128(sew);
      __ vsmul_vv(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kRiscvEnableDebugTrace: {
#ifdef USE_SIMULATOR
      __ Debug(TRACE_ENABLE | LOG_TRACE | LOG_REGS);
      break;
#else
      UNREACHABLE();
#endif
    }
    case kRiscvDisableDebugTrace: {
#ifdef USE_SIMULATOR
      __ Debug(TRACE_DISABLE | LOG_TRACE | LOG_REGS);
      break;
#else
      UNREACHABLE();
#endif
    }
    default:
#ifdef DEBUG
      switch (arch_opcode) {
#define Print(name)       \
  case k##name:           \
    printf("k%s", #name); \
    break;
        ARCH_OPCODE_LIST(Print);
#undef Print
        default:
          break;
      }
#endif
      UNIMPLEMENTED();
  }
  return kSuccess;
}

#define UNSUPPORTED_COND(opcode, condition)                                    \
  StdoutStream{} << "Unsupported " << #opcode << " condition: \"" << condition \
                 << "\"";                                                      \
  UNIMPLEMENTED();

bool IsInludeEqual(Condition cc) {
  switch (cc) {
    case equal:
    case greater_equal:
    case less_equal:
    case Uless_equal:
    case Ugreater_equal:
      return true;
    default:
      return false;
  }
}

void AssembleBranchToLabels(CodeGenerator* gen, MacroAssembler* masm,
                            Instruction* instr, FlagsCondition condition,
                            Label* tlabel, Label* flabel, bool fallthru) {
#undef __
#define __ masm->
  RiscvOperandConverter i(gen, instr);

  // RISC-V does not have condition code flags, so compare and branch are
  // implemented differently than on the other arch's. The compare operations
  // emit riscv64 pseudo-instructions, which are handled here by branch
  // instructions that do the actual comparison. Essential that the input
  // registers to compare pseudo-op are not modified before this branch op, as
  // they are tested here.
#if V8_TARGET_ARCH_RISCV64
  if (instr->arch_opcode() == kRiscvTst64 ||
      instr->arch_opcode() == kRiscvTst32) {
#elif V8_TARGET_ARCH_RISCV32
  if (instr->arch_opcode() == kRiscvTst32) {
#endif
    Condition cc = FlagsConditionToConditionTst(condition);
    __ Branch(tlabel, cc, kScratchReg, Operand(zero_reg));
#if V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvAddOvf32 ||
             instr->arch_opcode() == kRiscvSubOvf32) {
    if (instr->InputAt(1)->IsImmediate()) {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(0));
      int64_t imm = i.ToConstant(instr->InputAt(1)).ToInt64();
      bool is_add = (instr->arch_opcode() == kRiscvAddOvf32);
      // Define mapping from {is_add, imm < 0, is_overflow} to branch condition.
      static const Condition cond_map[2][2][2] = {
          {
              /* kRiscvAddOvf32 */
              {lt, ge},  // imm>=0: [kOverflow, !kOverflow]
              {gt, le}   // imm<0:  [kOverflow, !kOverflow]
          },
          {
              /* kRiscvSubOvf32 */
              {gt, le},  // imm>=0: [kOverflow, !kOverflow]
              {lt, ge}   // imm<0:  [kOverflow, !kOverflow]
          }};
      bool is_overflow = (condition == kOverflow);
      if (imm != 0) {
        Condition cc = cond_map[is_add][imm < 0][is_overflow];
        // The overflow check compares the sign-extended 32-bit result against
        // the left input. 32-bit producers may leave dirty upper bits in the
        // input register, so sign-extend it before the 64-bit comparison.
        __ SignExtendWord(kScratchReg, i.InputRegister(0));
        __ Branch(tlabel, cc, i.OutputRegister(), Operand(kScratchReg));
      } else if (!is_overflow) {
        __ Branch(tlabel);
      }
      return;
    }
    DCHECK(instr->InputAt(1)->IsRegister());
    switch (condition) {
      // Overflow occurs if the overflow register is negative.
      case kOverflow:
        __ Branch(tlabel, lt, kScratchReg, Operand(zero_reg));
        break;
      case kNotOverflow:
        __ Branch(tlabel, ge, kScratchReg, Operand(zero_reg));
        break;
      default:
        UNSUPPORTED_COND(instr->arch_opcode(), condition);
    }
#endif
  } else if (instr->arch_opcode() == kRiscvAddOvfWord ||
             instr->arch_opcode() == kRiscvSubOvfWord) {
    switch (condition) {
      // Overflow occurs if overflow register is negative
      case kOverflow:
        __ Branch(tlabel, lt, kScratchReg, Operand(zero_reg));
        break;
      case kNotOverflow:
        __ Branch(tlabel, ge, kScratchReg, Operand(zero_reg));
        break;
      default:
        UNSUPPORTED_COND(instr->arch_opcode(), condition);
    }
#if V8_TARGET_ARCH_RISCV64
    // kRiscvMulOvf64 is only for RISCV64
  } else if (instr->arch_opcode() == kRiscvMulOvf32 ||
             instr->arch_opcode() == kRiscvMulOvf64) {
#elif V8_TARGET_ARCH_RISCV32
  } else if (instr->arch_opcode() == kRiscvMulOvf32) {
#endif
    // Overflow occurs if overflow register is not zero
    switch (condition) {
      case kOverflow:
        __ Branch(tlabel, ne, kScratchReg, Operand(zero_reg));
        break;
      case kNotOverflow:
        __ Branch(tlabel, eq, kScratchReg, Operand(zero_reg));
        break;
      default:
        UNSUPPORTED_COND(instr->arch_opcode(), condition);
    }
#if V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvCmp32Eq) {
    // Sub32 only looks at the low 32 bits and sign-extends its result, so
    // comparing it against zero is a valid (and cheaper) equality test.
    Condition cc = FlagsConditionToConditionCmp(condition);
    DCHECK(cc == eq || cc == ne);
    UseScratchRegisterScope temps(masm);
    Register scratch = temps.Acquire();
    __ Sub32(scratch, i.InputRegister(0), i.InputOperand(1));
    __ Branch(tlabel, cc, scratch, Operand(zero_reg));
  } else if (instr->arch_opcode() == kRiscvCmp ||
             instr->arch_opcode() == kRiscvCmp32) {
#elif V8_TARGET_ARCH_RISCV32
  } else if (instr->arch_opcode() == kRiscvCmp) {
#endif
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    // Word32Compare has two temp registers.
#if V8_TARGET_ARCH_RISCV64
    if (COMPRESS_POINTERS_BOOL && (instr->arch_opcode() == kRiscvCmp32)) {
      Register temp0 = i.TempRegister(0);
      Register temp1 = right.is_reg() ? i.TempRegister(1) : no_reg;
      __ SignExtendWord(temp0, left);
      left = temp0;
      if (temp1 != no_reg) {
        __ SignExtendWord(temp1, right.rm());
        right = Operand(temp1);
      }
    }
#endif
    __ Branch(tlabel, cc, left, right);
  } else if (instr->arch_opcode() == kRiscvCmpZero) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    if (i.InputOrZeroRegister(0) == zero_reg && IsInludeEqual(cc)) {
      __ Branch(tlabel);
    } else if (i.InputOrZeroRegister(0) != zero_reg) {
      __ Branch(tlabel, cc, i.InputRegister(0), Operand(zero_reg));
    }
#ifdef V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvCmpZero32) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    if (i.InputOrZeroRegister(0) == zero_reg && IsInludeEqual(cc)) {
      __ Branch(tlabel);
    } else if (i.InputOrZeroRegister(0) != zero_reg) {
      Register temp0 = i.TempRegister(0);
      __ SignExtendWord(temp0, i.InputRegister(0));
      __ Branch(tlabel, cc, temp0, Operand(zero_reg));
    }
#endif
  } else if (instr->arch_opcode() == kArchStackPointerGreaterThan) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register lhs_register = sp;
    uint32_t offset;
    if (gen->ShouldApplyOffsetToStackCheck(instr, &offset)) {
      Label underflow;
      lhs_register = i.TempRegister(0);
      // Check for unsigned underflow: if sp <u offset, sp - offset wraps
      // past zero and must not pass the stack check.
      __ Branch(&underflow, Uless, sp, Operand(offset));
      __ SubWord(lhs_register, sp, offset);
      __ Branch(tlabel, cc, lhs_register, Operand(i.InputRegister(0)));
      __ bind(&underflow);
    } else {
      __ Branch(tlabel, cc, lhs_register, Operand(i.InputRegister(0)));
    }
  } else if (instr->arch_opcode() == kRiscvCmpS ||
             instr->arch_opcode() == kRiscvCmpD) {
    bool predicate;
    EmitFPCompare(masm, i, instr, condition, kScratchReg, &predicate);
    if (predicate) {
      __ BranchTrueF(kScratchReg, tlabel);
    } else {
      __ BranchFalseF(kScratchReg, tlabel);
    }
  } else {
    std::cout << "AssembleArchBranch Unimplemented arch_opcode:"
              << instr->arch_opcode() << " " << condition << std::endl;
    UNIMPLEMENTED();
  }
  if (!fallthru) __ Branch(flabel);  // no fallthru to flabel.
#undef __
#define __ masm()->
}

// Assembles branches after an instruction.
void CodeGenerator::AssembleArchBranch(Instruction* instr, BranchInfo* branch) {
  Label* tlabel = branch->true_label;
  Label* flabel = branch->false_label;

  AssembleBranchToLabels(this, masm(), instr, branch->condition, tlabel, flabel,
                         branch->fallthru);
}

#undef UNSUPPORTED_COND

void CodeGenerator::AssembleArchDeoptBranch(Instruction* instr,
                                            BranchInfo* branch) {
  AssembleArchBranch(instr, branch);
}

void CodeGenerator::AssembleArchJumpRegardlessOfAssemblyOrder(
    RpoNumber target) {
  __ Branch(GetLabel(target));
}

#if V8_ENABLE_WEBASSEMBLY
void CodeGenerator::AssembleArchTrap(Instruction* instr,
                                     FlagsCondition condition) {
  auto ool = zone()->New<OutOfLineTrap>(this, instr);
  Label* tlabel = ool->entry();
  AssembleBranchToLabels(this, masm(), instr, condition, tlabel, nullptr, true);
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Assembles boolean materializations after an instruction.
void CodeGenerator::AssembleArchBoolean(Instruction* instr,
                                        FlagsCondition condition) {
  RiscvOperandConverter i(this, instr);

  // Materialize a full 32-bit 1 or 0 value. The result register is always the
  // last output of the instruction.
  DCHECK_NE(0u, instr->OutputCount());
  Register result = i.OutputRegister(instr->OutputCount() - 1);
  // RISC-V does not have condition code flags, so compare and branch are
  // implemented differently than on the other arch's. The compare operations
  // emit riscv64 pseudo-instructions, which are checked and handled here.

#if V8_TARGET_ARCH_RISCV64
  if (instr->arch_opcode() == kRiscvTst64 ||
      instr->arch_opcode() == kRiscvTst32) {
#elif V8_TARGET_ARCH_RISCV32
  if (instr->arch_opcode() == kRiscvTst32) {
#endif
    Condition cc = FlagsConditionToConditionTst(condition);
    if (cc == eq) {
      __ Sltu(result, kScratchReg, 1);
    } else {
      __ Sltu(result, zero_reg, kScratchReg);
    }
    return;
#if V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvAddOvf32 ||
             instr->arch_opcode() == kRiscvSubOvf32) {
    if (instr->InputAt(1)->IsImmediate()) {
      DCHECK_NE(i.OutputRegister(), i.InputRegister(0));
      int64_t imm = i.ToConstant(instr->InputAt(1)).ToInt64();
      bool is_add = (instr->arch_opcode() == kRiscvAddOvf32);
      if (imm != 0) {
        // The overflow check compares the sign-extended 32-bit result against
        // the left input. 32-bit producers may leave dirty upper bits in the
        // input register, so sign-extend it before the 64-bit comparison.
        __ SignExtendWord(kScratchReg, i.InputRegister(0));
        if (is_add) {
          if (imm > 0) {
            if (condition != kNotOverflow) {
              __ Slt(result, i.OutputRegister(), Operand(kScratchReg));
            } else {
              __ Sge(result, i.OutputRegister(), Operand(kScratchReg));
            }
          } else {
            if (condition != kNotOverflow) {
              __ Sgt(result, i.OutputRegister(), Operand(kScratchReg));
            } else {
              __ Sle(result, i.OutputRegister(), Operand(kScratchReg));
            }
          }
        } else {
          if (imm > 0) {
            if (condition != kNotOverflow) {
              __ Sgt(result, i.OutputRegister(), Operand(kScratchReg));
            } else {
              __ Sle(result, i.OutputRegister(), Operand(kScratchReg));
            }
          } else {
            if (condition != kNotOverflow) {
              __ Slt(result, i.OutputRegister(), Operand(kScratchReg));
            } else {
              __ Sge(result, i.OutputRegister(), Operand(kScratchReg));
            }
          }
        }
      } else {
        if (condition == kNotOverflow) {
          __ li(result, 1);
        } else {
          __ Move(result, zero_reg);
        }
      }
      return;
    }
    // Overflow occurs if the overflow register is negative.
    if (condition == kNotOverflow) {
      __ Sge(result, kScratchReg, zero_reg);
    } else {
      __ Slt(result, kScratchReg, zero_reg);
    }
    return;
#endif
  } else if (instr->arch_opcode() == kRiscvAddOvfWord ||
             instr->arch_opcode() == kRiscvSubOvfWord) {
    // Overflow occurs if overflow register is negative
    __ Slt(result, kScratchReg, zero_reg);
#if V8_TARGET_ARCH_RISCV64
    // kRiscvMulOvf64 is only for RISCV64
  } else if (instr->arch_opcode() == kRiscvMulOvf32 ||
             instr->arch_opcode() == kRiscvMulOvf64) {
#elif V8_TARGET_ARCH_RISCV32
  } else if (instr->arch_opcode() == kRiscvMulOvf32) {
#endif
    // Overflow occurs if overflow register is not zero
    __ Sgtu(result, kScratchReg, zero_reg);
#if V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvCmp ||
             instr->arch_opcode() == kRiscvCmp32 ||
             instr->arch_opcode() == kRiscvCmp32Eq) {
#elif V8_TARGET_ARCH_RISCV32
  } else if (instr->arch_opcode() == kRiscvCmp) {
#endif
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
#if V8_TARGET_ARCH_RISCV64
    if (instr->arch_opcode() == kRiscvCmp32Eq) {
      // Only the low 32 bits matter for equality; Sub32 sign-extends its
      // result, so a zero test on it is exact.
      DCHECK(cc == eq || cc == ne);
      __ Sub32(result, left, right);
      if (cc == eq) {
        __ Seqz(result, result);
      } else {
        __ Snez(result, result);
      }
      return;
    }
    if (COMPRESS_POINTERS_BOOL && (instr->arch_opcode() == kRiscvCmp32)) {
      Register temp0 = i.TempRegister(0);
      Register temp1 = right.is_reg() ? i.TempRegister(1) : no_reg;
      __ SignExtendWord(temp0, left);
      left = temp0;
      if (temp1 != no_reg) {
        __ SignExtendWord(temp1, right.rm());
        right = Operand(temp1);
      }
    }
#endif
    switch (cc) {
      case eq:
      case ne: {
        if (instr->InputAt(1)->IsImmediate()) {
          if (is_int12(-right.immediate())) {
            if (right.immediate() == 0) {
              if (cc == eq) {
                __ Sltu(result, left, 1);
              } else {
                __ Sltu(result, zero_reg, left);
              }
            } else {
              __ AddWord(result, left, Operand(-right.immediate()));
              if (cc == eq) {
                __ Sltu(result, result, 1);
              } else {
                __ Sltu(result, zero_reg, result);
              }
            }
          } else {
            if (is_uint12(right.immediate())) {
              __ Xor(result, left, right);
            } else {
              __ li(kScratchReg, right);
              __ Xor(result, left, kScratchReg);
            }
            if (cc == eq) {
              __ Sltu(result, result, 1);
            } else {
              __ Sltu(result, zero_reg, result);
            }
          }
        } else {
          __ Xor(result, left, right);
          if (cc == eq) {
            __ Sltu(result, result, 1);
          } else {
            __ Sltu(result, zero_reg, result);
          }
        }
      } break;
      case lt:
      case ge: {
        Register left = i.InputOrZeroRegister(0);
        Operand right = i.InputOperand(1);
        __ Slt(result, left, right);
        if (cc == ge) {
          __ Xor(result, result, 1);
        }
      } break;
      case gt:
      case le: {
        Register left = i.InputOrZeroRegister(1);
        Operand right = i.InputOperand(0);
        __ Slt(result, left, right);
        if (cc == le) {
          __ Xor(result, result, 1);
        }
      } break;
      case Uless:
      case Ugreater_equal: {
        Register left = i.InputOrZeroRegister(0);
        Operand right = i.InputOperand(1);
        __ Sltu(result, left, right);
        if (cc == Ugreater_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      case Ugreater:
      case Uless_equal: {
        Register left = i.InputRegister(1);
        Operand right = i.InputOperand(0);
        __ Sltu(result, left, right);
        if (cc == Uless_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      default:
        UNREACHABLE();
    }
    return;
  } else if (instr->arch_opcode() == kRiscvCmpZero) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    switch (cc) {
      case eq: {
        Register left = i.InputOrZeroRegister(0);
        __ Sltu(result, left, 1);
        break;
      }
      case ne: {
        Register left = i.InputOrZeroRegister(0);
        __ Sltu(result, zero_reg, left);
        break;
      }
      case lt:
      case ge: {
        Register left = i.InputOrZeroRegister(0);
        Operand right = Operand(zero_reg);
        __ Slt(result, left, right);
        if (cc == ge) {
          __ Xor(result, result, 1);
        }
      } break;
      case gt:
      case le: {
        Operand left = i.InputOperand(0);
        __ Slt(result, zero_reg, left);
        if (cc == le) {
          __ Xor(result, result, 1);
        }
      } break;
      case Uless:
      case Ugreater_equal: {
        Register left = i.InputOrZeroRegister(0);
        Operand right = Operand(zero_reg);
        __ Sltu(result, left, right);
        if (cc == Ugreater_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      case Ugreater:
      case Uless_equal: {
        Register left = zero_reg;
        Operand right = i.InputOperand(0);
        __ Sltu(result, left, right);
        if (cc == Uless_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      default:
        UNREACHABLE();
    }
    return;
#ifdef V8_TARGET_ARCH_RISCV64
  } else if (instr->arch_opcode() == kRiscvCmpZero32) {
    auto trim_reg = [&](Register in) -> Register {
      Register temp = i.TempRegister(0);
      __ SignExtendWord(temp, in);
      return temp;
    };
    auto trim_op = [&](Operand in) -> Register {
      Register temp = i.TempRegister(0);
      if (in.is_reg()) {
        __ SignExtendWord(temp, in.rm());
      } else {
        __ Li(temp, in.immediate());
        __ SignExtendWord(temp, temp);
      }
      return temp;
    };
    Condition cc = FlagsConditionToConditionCmp(condition);
    switch (cc) {
      case eq: {
        auto left = trim_reg(i.InputOrZeroRegister(0));
        __ Sltu(result, left, 1);
        break;
      }
      case ne: {
        auto left = trim_reg(i.InputOrZeroRegister(0));
        __ Sltu(result, zero_reg, left);
        break;
      }
      case lt:
      case ge: {
        auto left = trim_reg(i.InputOrZeroRegister(0));
        __ Slt(result, left, zero_reg);
        if (cc == ge) {
          __ Xor(result, result, 1);
        }
      } break;
      case gt:
      case le: {
        auto left = trim_op(i.InputOperand(0));
        __ Slt(result, zero_reg, left);
        if (cc == le) {
          __ Xor(result, result, 1);
        }
      } break;
      case Uless:
      case Ugreater_equal: {
        auto left = trim_reg(i.InputOrZeroRegister(0));
        __ Sltu(result, left, zero_reg);
        if (cc == Ugreater_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      case Ugreater:
      case Uless_equal: {
        auto right = trim_op(i.InputOperand(0));
        __ Sltu(result, zero_reg, right);
        if (cc == Uless_equal) {
          __ Xor(result, result, 1);
        }
      } break;
      default:
        UNREACHABLE();
    }
    return;
#endif
  } else if (instr->arch_opcode() == kArchStackPointerGreaterThan) {
    Register lhs_register = sp;
    uint32_t offset;
    if (ShouldApplyOffsetToStackCheck(instr, &offset)) {
      lhs_register = i.TempRegister(0);
      __ SubWord(lhs_register, sp, offset);
    }
    __ Sgtu(result, lhs_register, Operand(i.InputRegister(0)));
    return;
  } else if (instr->arch_opcode() == kRiscvCmpD ||
             instr->arch_opcode() == kRiscvCmpS) {
    bool predicate;
    EmitFPCompare(masm(), i, instr, condition, result, &predicate);
    // RISCV compare returns 0 or 1, do nothing when predicate; otherwise
    // toggle result (i.e., 0 -> 1, 1 -> 0)
    if (!predicate) {
      __ Xor(result, result, 1);
    }
    return;
  } else {
    PrintF("AssembleArchBranch Unimplemented arch_opcode is : %d\n",
           instr->arch_opcode());
    TRACE("UNIMPLEMENTED code_generator_riscv64: %s at line %d\n", __FUNCTION__,
          __LINE__);
    UNIMPLEMENTED();
  }
}

#if V8_ENABLE_WEBASSEMBLY
void CodeGenerator::AssembleArchConditionalTrap(Instruction* instr,
                                                FlagsCondition condition) {
  UNREACHABLE();
}
#endif  // V8_ENABLE_WEBASSEMBLY

void CodeGenerator::AssembleArchConditionalBranch(Instruction* instr,
                                                  BranchInfo* branch) {
  UNREACHABLE();
}

#ifdef V8_TARGET_ARCH_RISCV64
void CodeGenerator::AssembleArchBinarySearchSwitchRange(
    Register input, RpoNumber def_block, std::pair<int32_t, Label*>* begin,
    std::pair<int32_t, Label*>* end) {
  if (end - begin < kBinarySearchSwitchMinimalCases) {
    while (begin != end) {
      masm()->JumpIfEqual(input, begin->first, begin->second, false);
      ++begin;
    }
    AssembleArchJumpRegardlessOfAssemblyOrder(def_block);
    return;
  }
  auto middle = begin + (end - begin) / 2;
  Label less_label;
  masm()->JumpIfLessThan(input, middle->first, &less_label, false);
  AssembleArchBinarySearchSwitchRange(input, def_block, middle, end);
  masm()->bind(&less_label);
  AssembleArchBinarySearchSwitchRange(input, def_block, begin, middle);
}
#endif

void CodeGenerator::AssembleArchBinarySearchSwitch(Instruction* instr) {
  RiscvOperandConverter i(this, instr);
  Register input = i.InputRegister(0);
  Register scratch = input;
  std::vector<std::pair<int32_t, Label*>> cases;
  for (size_t index = 2; index < instr->InputCount(); index += 2) {
    cases.push_back({i.InputInt32(index + 0), GetLabel(i.InputRpo(index + 1))});
  }
  // AssembleArchBinarySearchSwitchRange use JumpIfEqual and JumpIfLessThan to
  // compare the input value with the case values.
  // The compare is performed on the full 64-bit registers, but the switch
  // input is a 32-bit value whose upper 32 bits are not guaranteed to be
  // sign-extended, so a sign extension is required.
  // Since the input value remains unchanged throughout
  // AssembleArchBinarySearchSwitch, we perform the sign extension once here,
  // rather than repeatedly in JumpIfEqual and JumpIfLessThan. This reduces the
  // total number of sign extension operations and improves efficiency.
  UseScratchRegisterScope temps(masm());
  scratch = temps.Acquire();
  __ SignExtendWord(scratch, input);
  AssembleArchBinarySearchSwitchRange(scratch, i.InputRpo(1), cases.data(),
                                      cases.data() + cases.size());
}

void CodeGenerator::AssembleArchTableSwitch(Instruction* instr) {
  RiscvOperandConverter i(this, instr);
  Register input = i.InputRegister(0);
  size_t const case_count = instr->InputCount() - 2;

  // The switch input is a 32-bit value whose upper 32 bits are not guaranteed
  // to be sign-extended on riscv64, but both the range check and the jump
  // table index below are performed on full 64-bit registers. Normalise it
  // once into kScratchReg, as AssembleArchBinarySearchSwitch does. A dedicated
  // register is used because GenerateSwitchTable acquires from the scratch
  // register pool itself.
  UseScratchRegisterScope temps(masm());
  Register scratch = temps.Acquire();
  __ SignExtendWord(scratch, input);
  __ Branch(GetLabel(i.InputRpo(1)), Ugreater_equal, scratch,
            Operand(case_count));
  __ GenerateSwitchTable(scratch, case_count, [&i, this](size_t index) {
    return GetLabel(i.InputRpo(index + 2));
  });
}

void CodeGenerator::FinishFrame(Frame* frame) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  const DoubleRegList saves_fpu = call_descriptor->CalleeSavedFPRegisters();
  if (!saves_fpu.is_empty()) {
    int count = saves_fpu.Count();
    DCHECK_EQ(kNumCalleeSavedFPU, count);
    frame->AllocateSavedCalleeRegisterSlots(count *
                                            (kDoubleSize / kSystemPointerSize));
  }

  const RegList saves = call_descriptor->CalleeSavedRegisters();
  if (!saves.is_empty()) {
    int count = saves.Count();
    frame->AllocateSavedCalleeRegisterSlots(count);
  }
}

void CodeGenerator::AssembleConstructFrame() {
  DCHECK(frame_access_state()->has_frame());
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  if (call_descriptor->IsCFunctionCall()) {
    if (info()->GetOutputStackFrameType() == StackFrame::C_WASM_ENTRY) {
      __ StubPrologue(StackFrame::C_WASM_ENTRY);
      // Reserve stack space for saving the c_entry_fp later.
      __ SubWord(sp, sp, Operand(kSystemPointerSize));
    } else {
      __ PushCommonFrame(Register::no_reg());
    }
  } else if (call_descriptor->IsJSFunctionCall()) {
    __ Prologue();
  } else {
    __ StubPrologue(info()->GetOutputStackFrameType());
    if (call_descriptor->IsAnyWasmFunctionCall() ||
        call_descriptor->IsWasmImportWrapper() ||
        call_descriptor->IsWasmCapiFunction()) {
      __ Push(kWasmImplicitArgRegister);
    }
    if (call_descriptor->IsWasmCapiFunction()) {
      // Reserve space for saving the PC later.
      __ SubWord(sp, sp, Operand(kSystemPointerSize));
    }
  }

  int required_slots =
      frame()->GetTotalFrameSlotCount() - frame()->GetFixedSlotCount();

  if (info()->is_osr()) {
    // TurboFan OSR-compiled functions cannot be entered directly.
    __ Abort(AbortReason::kShouldNotDirectlyEnterOsrFunction);

    // Unoptimized code jumps directly to this entrypoint while the unoptimized
    // frame is still on the stack. Optimized code uses OSR values directly from
    // the unoptimized frame. Thus, all that needs to be done is to allocate the
    // remaining stack slots.
    __ RecordComment("-- OSR entrypoint --");
    osr_pc_offset_ = __ pc_offset();
#ifdef V8_ENABLE_SANDBOX_BOOL
    UseScratchRegisterScope temps(masm());
    uint32_t expected_frame_size =
        static_cast<uint32_t>(osr_helper()->UnoptimizedFrameSlots()) *
            kSystemPointerSize +
        StandardFrameConstants::kFixedFrameSizeFromFp;
    Register scratch = temps.Acquire();
    __ AddWord(scratch, sp, expected_frame_size);
    __ SbxCheck(eq, AbortReason::kOsrUnexpectedStackSize, scratch, Operand(fp));
#endif  // V8_ENABLE_SANDBOX_BOOL
    required_slots -= osr_helper()->UnoptimizedFrameSlots();
  }

  const RegList saves = call_descriptor->CalleeSavedRegisters();
  const DoubleRegList saves_fpu = call_descriptor->CalleeSavedFPRegisters();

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
    // Ignition bytecode stack check, and may be invoked near stack exhaustion.
    Label done;

    // If the frame is bigger than the stack, we throw the stack overflow
    // exception unconditionally.
    if (stack_space < static_cast<size_t>(v8_flags.stack_size) * KB) {
      if (stack_space > 0) {
        UseScratchRegisterScope temps(masm());
        Label underflow;
        Register sp_minus_space = temps.Acquire();
        // Check for unsigned underflow: if sp <u stack_space,
        // sp - stack_space wraps past zero and must not pass the check.
        __ Branch(&underflow, Uless, sp,
                  Operand(static_cast<int32_t>(stack_space)));
        __ SubWord(sp_minus_space, sp,
                   Operand(static_cast<int32_t>(stack_space)));
        Register stack_limit = temps.Acquire();
        __ LoadStackLimit(stack_limit, StackLimitKind::kRealStackLimit);
        __ Branch(&done, uge, sp_minus_space, Operand(stack_limit));
        __ bind(&underflow);
      } else {
        UseScratchRegisterScope temps(masm());
        Register stack_limit = temps.Acquire();
        __ LoadStackLimit(stack_limit, StackLimitKind::kRealStackLimit);
        __ Branch(&done, uge, sp, Operand(stack_limit));
      }
    }

    if (is_js_to_wasm) {
      __ CallRuntime(Runtime::kThrowStackOverflow);
      // RecordSafepointWithoutTaggedSlots is safe here because no tagged spill
      // slots or parameters have been allocated on the stack frame yet.
      RecordSafepointWithoutTaggedSlots();
      __ AssertUnreachable(AbortReason::kUnexpectedReturnFromThrow);
    } else if (v8_flags.wasm_growable_stacks) {
      RegList regs_to_save;
      regs_to_save.set(WasmHandleStackOverflowDescriptor::GapRegister());
      regs_to_save.set(WasmHandleStackOverflowDescriptor::FrameBaseRegister());
      regs_to_save.set(
          WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister());
      for (auto reg : wasm::kGpParamRegisters) regs_to_save.set(reg);
      __ MultiPush(regs_to_save);
      DoubleRegList fp_regs_to_save;
      for (auto reg : wasm::kFpParamRegisters) fp_regs_to_save.set(reg);
      __ MultiPushFPU(fp_regs_to_save);
      Simd128RegList simd128_regs_to_save;
      for (auto reg : wasm::kSimd128ParamRegisters)
        simd128_regs_to_save.set(reg);
      __ SaveVectorRegisters(simd128_regs_to_save);
      __ li(WasmHandleStackOverflowDescriptor::GapRegister(), stack_space);
      __ AddWord(WasmHandleStackOverflowDescriptor::FrameBaseRegister(), fp,
                 Operand((call_descriptor->ParameterSlotCount() +
                          call_descriptor->ReturnSlotCount()) *
                             kSystemPointerSize +
                         CommonFrameConstants::kFixedFrameSizeAboveFp));
      __ li(WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister(),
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
      __ RestoreVectorRegisters(simd128_regs_to_save);
      __ MultiPopFPU(fp_regs_to_save);
      __ MultiPop(regs_to_save);
    } else {
      __ Call(static_cast<intptr_t>(Builtin::kWasmStackOverflow),
              RelocInfo::WASM_STUB_CALL);
      // We come from WebAssembly, there are no references for the GC.
      RecordSafepointWithoutTaggedSlots();
      if (v8_flags.debug_code) {
        __ stop();
      }
    }
    __ bind(&done);
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  const int returns = frame()->GetReturnSlotCount();

  // Skip callee-saved and return slots, which are pushed below.
  required_slots -= saves.Count();
  required_slots -= saves_fpu.Count() * (kDoubleSize / kSystemPointerSize);
  required_slots -= returns;
  if (required_slots > 0) {
    __ SubWord(sp, sp, Operand(required_slots * kSystemPointerSize));
  }

  if (!saves_fpu.is_empty()) {
    // Save callee-saved FPU registers.
    __ MultiPushFPU(saves_fpu);
    DCHECK_EQ(kNumCalleeSavedFPU, saves_fpu.Count());
  }

  if (!saves.is_empty()) {
    // Save callee-saved registers.
    __ MultiPush(saves);
  }

  if (returns != 0) {
    // Create space for returns.
    __ SubWord(sp, sp, Operand(returns * kSystemPointerSize));
  }

  for (int spill_slot : frame()->tagged_slots()) {
    FrameOffset offset = frame_access_state()->GetFrameOffset(spill_slot);
    DCHECK(offset.from_frame_pointer());
    __ StoreWord(zero_reg, MemOperand(fp, offset.offset()));
  }
}

void CodeGenerator::AssembleReturn(InstructionOperand* additional_pop_count) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  const int returns = frame()->GetReturnSlotCount();
  if (returns != 0) {
    __ AddWord(sp, sp, Operand(returns * kSystemPointerSize));
  }

  // Restore GP registers.
  const RegList saves = call_descriptor->CalleeSavedRegisters();
  if (!saves.is_empty()) {
    __ MultiPop(saves);
  }

  // Restore FPU registers.
  const DoubleRegList saves_fpu = call_descriptor->CalleeSavedFPRegisters();
  if (!saves_fpu.is_empty()) {
    __ MultiPopFPU(saves_fpu);
  }

  RiscvOperandConverter g(this, nullptr);

  const int parameter_slots =
      static_cast<int>(call_descriptor->ParameterSlotCount());

  // {aditional_pop_count} is only greater than zero if {parameter_slots = 0}.
  // Check RawMachineAssembler::PopAndReturn.
  if (parameter_slots != 0) {
    if (additional_pop_count->IsImmediate()) {
      DCHECK_EQ(g.ToConstant(additional_pop_count).ToInt32(), 0);
    } else if (v8_flags.debug_code) {
      __ Assert(eq, AbortReason::kUnexpectedAdditionalPopValue,
                g.ToRegister(additional_pop_count),
                Operand(static_cast<intptr_t>(0)));
    }
  }

  // Functions with JS linkage have at least one parameter (the receiver).
  // If {parameter_slots} == 0, it means it is a builtin with
  // kDontAdaptArgumentsSentinel, which takes care of JS arguments popping
  // itself.
  const bool drop_jsargs = frame_access_state()->has_frame() &&
                           call_descriptor->IsJSFunctionCall() &&
                           parameter_slots != 0;

  if (call_descriptor->IsCFunctionCall()) {
    AssembleDeconstructFrame();
  } else if (frame_access_state()->has_frame()) {
    // Canonicalize JSFunction return sites for now unless they have an variable
    // number of stack slot pops.
    if (additional_pop_count->IsImmediate() &&
        g.ToConstant(additional_pop_count).ToInt32() == 0) {
      if (return_label_.is_bound()) {
        __ Branch(&return_label_);
        return;
      } else {
        __ bind(&return_label_);
      }
    }
    if (drop_jsargs) {
      // Get the actual argument count
      __ LoadWord(t0, MemOperand(fp, StandardFrameConstants::kArgCOffset));
    }
    AssembleDeconstructFrame();
  }
  if (drop_jsargs) {
    // We must pop all arguments from the stack (including the receiver). This
    // number of arguments is given by max(1 + argc_reg, parameter_slots).
    if (parameter_slots > 1) {
      __ li(kScratchReg, parameter_slots);
      if (CpuFeatures::IsSupported(ZBB)) {
        __ max(t0, t0, kScratchReg);
      } else {
        Label done;
        __ BranchShort(&done, ge, t0, Operand(kScratchReg));
        __ Move(t0, kScratchReg);
        __ bind(&done);
      }
    }
    __ CalcScaledAddress(sp, sp, t0, kSystemPointerSizeLog2);
  } else if (additional_pop_count->IsImmediate()) {
    // it should be a kInt32 or a kInt64
    DCHECK_LE(g.ToConstant(additional_pop_count).type(), Constant::kInt64);
    int additional_count = g.ToConstant(additional_pop_count).ToInt32();
    __ Drop(parameter_slots + additional_count);
  } else {
    // TODO(kasperl): Maybe {additional_pop_count} is guaranteed to be zero if
    // {parameter_slots != 0}. Need to verify that.
    Register pop_reg = g.ToRegister(additional_pop_count);
    __ Drop(parameter_slots);
    __ CalcScaledAddress(sp, sp, pop_reg, kSystemPointerSizeLog2);
  }
  __ Ret();
}

void CodeGenerator::FinishCode() { __ FinishCode(); }

void CodeGenerator::PrepareForDeoptimizationExits(
    ZoneDeque<DeoptimizationExit*>* exits) {
  // Make sure to avoid getting the trampoline pool emitted in the middle
  // of the deoptimization exits, because it destroys our ability to compute
  // the deoptimization index based on the 'pc' and the offset of the start
  // of the exits section.
  int total_size = 0;
  for (DeoptimizationExit* exit : deoptimization_exits_) {
    if (exit->emitted()) continue;  // May have been emitted inline.
    total_size += (exit->kind() == DeoptimizeKind::kLazy)
                      ? Deoptimizer::kLazyDeoptExitSize
                      : Deoptimizer::kEagerDeoptExitSize;
  }
  __ StartBlockPools(total_size);

  // Check which deopt kinds exist in this InstructionStream object, to avoid
  // emitting jumps to unused entries.
  bool saw_deopt_kind[kDeoptimizeKindCount] = {false};
  for (auto exit : *exits) {
    saw_deopt_kind[static_cast<int>(exit->kind())] = true;
  }
  // Emit the jumps to deoptimization entries.
  static_assert(static_cast<int>(kFirstDeoptimizeKind) == 0);
  for (int i = 0; i < kDeoptimizeKindCount; i++) {
    if (!saw_deopt_kind[i]) continue;
    DeoptimizeKind kind = static_cast<DeoptimizeKind>(i);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ bind(&jump_deoptimization_entry_labels_[i]);
    __ LoadEntryFromBuiltin(Deoptimizer::GetDeoptimizationEntry(kind), scratch);
    __ Jump(scratch);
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
  temps.Exclude(move_cycle_.scratch_regs);
  if (IsFloatingPoint(rep)) {
    if (!move_cycle_.scratch_fp_regs.has(kScratchDoubleReg)) {
      move_cycle_.scratch_fp_reg.emplace(kScratchDoubleReg);
    }
  } else if (temps.CanAcquire()) {
    Register scratch = move_cycle_.temps->Acquire();
    move_cycle_.scratch_reg.emplace(scratch);
  }

  temps.Include(move_cycle_.scratch_regs);

  if (move_cycle_.scratch_reg.has_value()) {
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_reg->code());
    AssembleMove(source, &scratch);
  } else if (move_cycle_.scratch_fp_reg.has_value()) {
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_fp_reg->code());
    AssembleMove(source, &scratch);
  } else {
    // The scratch registers are blocked by pending moves. Use the stack
    // instead.
    Push(source);
  }
}

void CodeGenerator::MoveTempLocationTo(InstructionOperand* dest,
                                       MachineRepresentation rep) {
  if (move_cycle_.scratch_reg.has_value()) {
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_reg->code());
    AssembleMove(&scratch, dest);
  } else if (move_cycle_.scratch_fp_reg.has_value()) {
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_fp_reg->code());
    AssembleMove(&scratch, dest);
  } else {
    Pop(dest, rep);
  }
  // Restore the default state to release the {UseScratchRegisterScope} and to
  // prepare for the next cycle.
  move_cycle_ = MoveCycleState();
}

void CodeGenerator::SetPendingMove(MoveOperands* move) {
  InstructionOperand* src = &move->source();
  InstructionOperand* dst = &move->destination();
  UseScratchRegisterScope temps(masm());
  if (src->IsConstant() && dst->IsFPLocationOperand()) {
    Register temp = temps.Acquire();
    move_cycle_.scratch_regs.set(temp);
  } else if (src->IsFPStackSlot() && dst->IsFPStackSlot()) {
    move_cycle_.scratch_fp_regs.set(kScratchDoubleReg);
  } else if (src->IsAnyStackSlot() || dst->IsAnyStackSlot()) {
    RiscvOperandConverter g(this, nullptr);
    bool src_need_scratch = false;
    bool dst_need_scratch = false;
    if (src->IsAnyStackSlot()) {
      MemOperand src_mem = g.ToMemOperand(src);
      src_need_scratch =
          (!is_int16(src_mem.offset())) || (((src_mem.offset() & 0b111) != 0) &&
                                            !is_int16(src_mem.offset() + 4));
    }
    if (dst->IsAnyStackSlot()) {
      MemOperand dst_mem = g.ToMemOperand(dst);
      dst_need_scratch =
          (!is_int16(dst_mem.offset())) || (((dst_mem.offset() & 0b111) != 0) &&
                                            !is_int16(dst_mem.offset() + 4));
    }
    if (src_need_scratch || dst_need_scratch) {
      Register temp = temps.Acquire();
      move_cycle_.scratch_regs.set(temp);
    }
  }
}

namespace {

// When we need only 32 bits, move only 32 bits, otherwise the destination
// register' upper 32 bits may contain dirty data.
bool Use32BitMove(InstructionOperand* source, InstructionOperand* destination) {
  return Is32BitOperand(source) && Is32BitOperand(destination);
}

}  // namespace

void CodeGenerator::AssembleMove(InstructionOperand* source,
                                 InstructionOperand* destination) {
  RiscvOperandConverter g(this, nullptr);
  // Dispatch on the source and destination operand kinds.  Not all
  // combinations are possible.
  if (source->IsRegister()) {
    DCHECK(destination->IsRegister() || destination->IsStackSlot());
    Register src = g.ToRegister(source);
    if (destination->IsRegister()) {
      __ Move(g.ToRegister(destination), src);
    } else {
      __ StoreWord(src, g.ToMemOperand(destination));
    }
  } else if (source->IsStackSlot()) {
    DCHECK(destination->IsRegister() || destination->IsStackSlot());
    MemOperand src = g.ToMemOperand(source);
    if (destination->IsRegister()) {
      if (Use32BitMove(source, destination)) {
        __ Lw(g.ToRegister(destination), src);
      } else {
        __ LoadWord(g.ToRegister(destination), src);
      }
    } else {
      Register temp = kScratchReg;
      __ LoadWord(temp, src);
      __ StoreWord(temp, g.ToMemOperand(destination));
    }
  } else if (source->IsConstant()) {
    Constant src = g.ToConstant(source);
    if (destination->IsRegister() || destination->IsStackSlot()) {
      Register dst =
          destination->IsRegister() ? g.ToRegister(destination) : kScratchReg;
      switch (src.type()) {
        case Constant::kInt32:
          if (src.ToInt32() == 0 && destination->IsStackSlot() &&
              RelocInfo::IsNoInfo(src.rmode())) {
            dst = zero_reg;
          } else {
            __ li(dst, Operand(src.ToInt32(), src.rmode()));
          }
          break;
        case Constant::kFloat32:
          // TODO(floitsch): use ToFloat32Safe instead of ToFloat32.
          __ li(dst, Operand::EmbeddedNumber(src.ToFloat32()));
          break;
        case Constant::kInt64:
          if (src.ToInt64() == 0 && destination->IsStackSlot() &&
              RelocInfo::IsNoInfo(src.rmode())) {
            dst = zero_reg;
          } else {
            __ li(dst, Operand(src.ToInt64(), src.rmode()));
          }
          break;
        case Constant::kFloat64:
          __ li(dst, Operand::EmbeddedNumber(src.ToFloat64().value()));
          break;
        case Constant::kExternalReference:
          __ li(dst, src.ToExternalReference());
          break;
        case Constant::kHeapObject: {
          Handle<HeapObject> src_object = src.ToHeapObject();
          RootIndex index;
          if (IsMaterializableFromRoot(src_object, &index)) {
            __ LoadRoot(dst, index);
          } else {
            __ li(dst, src_object);
          }
          break;
        }
        case Constant::kCompressedHeapObject: {
          Handle<HeapObject> src_object = src.ToHeapObject();
          RootIndex index;
          if (IsMaterializableFromRoot(src_object, &index)) {
            __ LoadCompressedTaggedRoot(dst, index);
          } else {
            __ li(dst, src_object, RelocInfo::COMPRESSED_EMBEDDED_OBJECT);
          }
          break;
        }
        case Constant::kRpoNumber:
          UNREACHABLE();  // TODO(titzer): loading RPO numbers
      }
      if (destination->IsStackSlot()) {
        __ StoreWord(dst, g.ToMemOperand(destination));
      }
    } else if (src.type() == Constant::kFloat32) {
      if (destination->IsFPStackSlot()) {
        MemOperand dst = g.ToMemOperand(destination);
        if (src.ToFloat32Safe().get_bits() == 0) {
          __ Sw(zero_reg, dst);
        } else {
          __ li(kScratchReg, Operand(src.ToFloat32Safe().get_bits()));
          __ Sw(kScratchReg, dst);
        }
      } else {
        DCHECK(destination->IsFPRegister());
        FloatRegister dst = g.ToSingleRegister(destination);
        __ LoadFPRImmediate(dst, src.ToFloat32Safe());
      }
    } else {
      DCHECK_EQ(Constant::kFloat64, src.type());
      DoubleRegister dst = destination->IsFPRegister()
                               ? g.ToDoubleRegister(destination)
                               : kScratchDoubleReg;
      __ LoadFPRImmediate(dst, Float64(src.ToFloat64()));
      if (destination->IsFPStackSlot()) {
        __ StoreDouble(dst, g.ToMemOperand(destination));
      }
    }
  } else if (source->IsFPRegister()) {
    MachineRepresentation rep = LocationOperand::cast(source)->representation();
    if (rep == MachineRepresentation::kSimd128) {
      VRegister src = g.ToSimd128Register(source);
      if (destination->IsSimd128Register()) {
        VRegister dst = g.ToSimd128Register(destination);
        __ VU.SetSimd128(E8);
        __ vmv_vv(dst, src);
      } else {
        DCHECK(destination->IsSimd128StackSlot());
        __ VU.SetSimd128(E8);
        MemOperand dst = g.ToMemOperand(destination);
        Register dst_r = dst.rm();
        if (dst.offset() != 0) {
          dst_r = kScratchReg;
          __ AddWord(dst_r, dst.rm(), dst.offset());
        }
        __ vs(src, dst_r, 0, E8);
      }
    } else {
      FPURegister src = g.ToDoubleRegister(source);
      if (destination->IsFPRegister()) {
        FPURegister dst = g.ToDoubleRegister(destination);
        if (rep == MachineRepresentation::kFloat32) {
          // In src/builtins/wasm-to-js.tq:193
          //*toRef =
          // Convert<intptr>(Bitcast<uint32>(WasmTaggedToFloat32(retVal))); so
          // high 32 of src is 0. fmv.s can't NaNBox src.
          __ fmv_x_w(kScratchReg, src);
          __ fmv_w_x(dst, kScratchReg);
        } else {
          __ MoveDouble(dst, src);
        }
      } else {
        DCHECK(destination->IsFPStackSlot());
        if (rep == MachineRepresentation::kFloat32) {
          __ StoreFloat(src, g.ToMemOperand(destination));
        } else {
          DCHECK_EQ(rep, MachineRepresentation::kFloat64);
          __ StoreDouble(src, g.ToMemOperand(destination));
        }
      }
    }
  } else if (source->IsFPStackSlot()) {
    DCHECK(destination->IsFPRegister() || destination->IsFPStackSlot());
    MemOperand src = g.ToMemOperand(source);
    MachineRepresentation rep = LocationOperand::cast(source)->representation();
    if (rep == MachineRepresentation::kSimd128) {
      __ VU.SetSimd128(E8);
      Register src_r = src.rm();
      if (src.offset() != 0) {
        src_r = kScratchReg;
        __ AddWord(src_r, src.rm(), src.offset());
      }
      if (destination->IsSimd128Register()) {
        __ vl(g.ToSimd128Register(destination), src_r, 0, E8);
      } else {
        DCHECK(destination->IsSimd128StackSlot());
        VRegister temp = kSimd128ScratchReg;
        MemOperand dst = g.ToMemOperand(destination);
        Register dst_r = dst.rm();
        if (dst.offset() != 0) {
          dst_r = kScratchReg2;
          __ AddWord(dst_r, dst.rm(), dst.offset());
        }
        __ vl(temp, src_r, 0, E8);
        __ vs(temp, dst_r, 0, E8);
      }
    } else {
      if (destination->IsFPRegister()) {
        if (rep == MachineRepresentation::kFloat32) {
          __ LoadFloat(g.ToDoubleRegister(destination), src);
        } else {
          DCHECK_EQ(rep, MachineRepresentation::kFloat64);
          __ LoadDouble(g.ToDoubleRegister(destination), src);
        }
      } else {
        DCHECK(destination->IsFPStackSlot());
        FPURegister temp = kScratchDoubleReg;
        if (rep == MachineRepresentation::kFloat32) {
          __ LoadFloat(temp, src);
          __ StoreFloat(temp, g.ToMemOperand(destination));
        } else {
          DCHECK_EQ(rep, MachineRepresentation::kFloat64);
          __ LoadDouble(temp, src);
          __ StoreDouble(temp, g.ToMemOperand(destination));
        }
      }
    }
  } else {
    UNREACHABLE();
  }
}

void CodeGenerator::AssembleSwap(InstructionOperand* source,
                                 InstructionOperand* destination) {
  RiscvOperandConverter g(this, nullptr);
  switch (MoveType::InferSwap(source, destination)) {
    case MoveType::kRegisterToRegister:
      if (source->IsRegister()) {
        Register temp = kScratchReg;
        Register src = g.ToRegister(source);
        Register dst = g.ToRegister(destination);
        __ Move(temp, src);
        __ Move(src, dst);
        __ Move(dst, temp);
      } else {
        if (source->IsFloatRegister() || source->IsDoubleRegister()) {
          FPURegister temp = kScratchDoubleReg;
          FPURegister src = g.ToDoubleRegister(source);
          FPURegister dst = g.ToDoubleRegister(destination);
          __ Move(temp, src);
          __ Move(src, dst);
          __ Move(dst, temp);
        } else {
          DCHECK(source->IsSimd128Register());
          VRegister src = g.ToSimd128Register(source);
          VRegister dst = g.ToSimd128Register(destination);
          VRegister temp = kSimd128ScratchReg;
          __ VU.SetSimd128(E8);
          __ vmv_vv(temp, src);
          __ vmv_vv(src, dst);
          __ vmv_vv(dst, temp);
        }
      }
      break;
    case MoveType::kRegisterToStack: {
      MemOperand dst = g.ToMemOperand(destination);
      if (source->IsRegister()) {
        Register temp = kScratchReg;
        Register src = g.ToRegister(source);
        __ Move(temp, src);
        // Like AssembleMove, never load a 32-bit stack slot into a Word32
        // register with a 64-bit load: the register must keep the riscv64
        // sign-extension invariant even if the slot's upper half is dirty.
        if (Use32BitMove(source, destination)) {
          __ Lw(src, dst);
        } else {
          __ LoadWord(src, dst);
        }
        __ StoreWord(temp, dst);
      } else {
        MemOperand dst = g.ToMemOperand(destination);
        if (source->IsFloatRegister()) {
          DoubleRegister src = g.ToDoubleRegister(source);
          DoubleRegister temp = kScratchDoubleReg;
          __ fmv_s(temp, src);
          __ LoadFloat(src, dst);
          __ StoreFloat(temp, dst);
        } else if (source->IsDoubleRegister()) {
          DoubleRegister src = g.ToDoubleRegister(source);
          DoubleRegister temp = kScratchDoubleReg;
          __ fmv_d(temp, src);
          __ LoadDouble(src, dst);
          __ StoreDouble(temp, dst);
        } else {
          DCHECK(source->IsSimd128Register());
          VRegister src = g.ToSimd128Register(source);
          VRegister temp = kSimd128ScratchReg;
          __ VU.SetSimd128(E8);
          __ vmv_vv(temp, src);
          Register dst_v = dst.rm();
          if (dst.offset() != 0) {
            dst_v = kScratchReg2;
            __ AddWord(dst_v, dst.rm(), Operand(dst.offset()));
          }
          __ vl(src, dst_v, 0, E8);
          __ vs(temp, dst_v, 0, E8);
        }
      }
    } break;
    case MoveType::kStackToStack: {
      MemOperand src = g.ToMemOperand(source);
      MemOperand dst = g.ToMemOperand(destination);
      if (source->IsSimd128StackSlot()) {
        __ VU.SetSimd128(E8);
        Register src_v = src.rm();
        Register dst_v = dst.rm();
        if (src.offset() != 0) {
          src_v = kScratchReg;
          __ AddWord(src_v, src.rm(), Operand(src.offset()));
        }
        if (dst.offset() != 0) {
          dst_v = kScratchReg2;
          __ AddWord(dst_v, dst.rm(), Operand(dst.offset()));
        }
        __ vl(kSimd128ScratchReg, src_v, 0, E8);
        __ vl(kSimd128ScratchReg2, dst_v, 0, E8);
        __ vs(kSimd128ScratchReg, dst_v, 0, E8);
        __ vs(kSimd128ScratchReg2, src_v, 0, E8);
      } else {
#if V8_TARGET_ARCH_RISCV32
        if (source->IsFPStackSlot()) {
          DCHECK(destination->IsFPStackSlot());
          MachineRepresentation rep =
              LocationOperand::cast(source)->representation();
          if (rep == MachineRepresentation::kFloat64) {
            FPURegister temp_double = kScratchDoubleReg;
            Register temp_word32 = kScratchReg;
            MemOperand src_hi(src.rm(), src.offset() + kSystemPointerSize);
            MemOperand dst_hi(dst.rm(), dst.offset() + kSystemPointerSize);
            __ LoadDouble(temp_double, src);
            __ Lw(temp_word32, dst);
            __ Sw(temp_word32, src);
            __ Lw(temp_word32, dst_hi);
            __ Sw(temp_word32, src_hi);
            __ StoreDouble(temp_double, dst);
            break;
          }
        }
#endif
        UseScratchRegisterScope scope(masm());
        Register temp_0 = kScratchReg;
        Register temp_1 = kScratchReg2;
        __ LoadWord(temp_0, src);
        __ LoadWord(temp_1, dst);
        __ StoreWord(temp_0, dst);
        __ StoreWord(temp_1, src);
      }
    } break;
    default:
      UNREACHABLE();
  }
}

AllocatedOperand CodeGenerator::Push(InstructionOperand* source) {
  auto rep = LocationOperand::cast(source)->representation();
  int new_slots = ElementSizeInPointers(rep);
  RiscvOperandConverter g(this, nullptr);
  int slot_id = frame_access_state()->GetSPSlotCount() - 1 + new_slots;
  AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
  if (source->IsRegister()) {
    __ Push(g.ToRegister(source));
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else if (source->IsStackSlot()) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ LoadWord(scratch, g.ToMemOperand(source));
    __ Push(scratch);
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else {
    // No push instruction for this operand type. Bump the stack pointer and
    // assemble the move.
    __ SubWord(sp, sp, Operand(new_slots * kSystemPointerSize));
    frame_access_state()->IncreaseSPDelta(new_slots);
    AssembleMove(source, &stack_slot);
  }
  temp_slots_ += new_slots;
  return stack_slot;
}

void CodeGenerator::Pop(InstructionOperand* dest, MachineRepresentation rep) {
  int dropped_slots = ElementSizeInPointers(rep);
  RiscvOperandConverter g(this, nullptr);
  if (dest->IsRegister()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ Pop(g.ToRegister(dest));
  } else if (dest->IsStackSlot()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ Pop(scratch);
    __ StoreWord(scratch, g.ToMemOperand(dest));
  } else {
    int slot_id = frame_access_state()->GetSPSlotCount() - 1;
    AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
    AssembleMove(&stack_slot, dest);
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ AddWord(sp, sp, Operand(dropped_slots * kSystemPointerSize));
  }
  temp_slots_ -= dropped_slots;
  DCHECK_GE(temp_slots_, 0);
}

void CodeGenerator::PopTempStackSlots() {
  if (temp_slots_ > 0) {
    frame_access_state()->IncreaseSPDelta(-temp_slots_);
    __ AddWord(sp, sp, Operand(temp_slots_ * kSystemPointerSize));
    temp_slots_ = 0;
  }
}

void CodeGenerator::AssembleJumpTable(base::Vector<Label*> targets) {
  // On 64-bit RISC-V we emit the jump tables inline.
  UNREACHABLE();
}

#undef ASSEMBLE_ATOMIC_LOAD_INTEGER
#undef ASSEMBLE_ATOMIC_STORE_INTEGER
#undef ASSEMBLE_ATOMIC_BINOP
#undef ASSEMBLE_ATOMIC_BINOP_EXT
#undef ASSEMBLE_ATOMIC_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT
#undef ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT
#undef ASSEMBLE_IEEE754_BINOP
#undef ASSEMBLE_IEEE754_UNOP

#undef TRACE
#undef __

}  // namespace compiler
}  // namespace internal
}  // namespace v8
