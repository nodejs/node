// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/builtins/builtins-inl.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/callable.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/loong64/constants-loong64.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/macro-assembler.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/compiler/backend/code-generator-impl.h"
#include "src/compiler/backend/code-generator.h"
#include "src/compiler/backend/gap-resolver.h"
#include "src/compiler/node-matchers.h"
#include "src/compiler/osr.h"
#include "src/heap/mutable-page.h"
#include "src/objects/code-inl.h"
#include "src/objects/js-function-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/sandbox/js-dispatch-table-inl.h"

namespace v8 {
namespace internal {
namespace compiler {

#define __ masm()->

#define TRACE(...) PrintF(__VA_ARGS__)

// Adds Loong64-specific methods to convert InstructionOperands.
class Loong64OperandConverter final : public InstructionOperandConverter {
 public:
  Loong64OperandConverter(CodeGenerator* gen, Instruction* instr)
      : InstructionOperandConverter(gen, instr) {}

  FloatRegister OutputSingleRegister(size_t index = 0) {
    return ToSingleRegister(instr_->OutputAt(index));
  }

  FloatRegister InputSingleRegister(size_t index) {
    return ToSingleRegister(instr_->InputAt(index));
  }

  FloatRegister ToSingleRegister(InstructionOperand* op) {
    // Single (Float) and Double register namespace is same on LOONG64,
    // both are typedefs of FPURegister.
    return ToDoubleRegister(op);
  }

  Register InputOrZeroRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) {
      DCHECK_EQ(0, InputInt32(index));
      return zero_reg;
    }
    return InputRegister(index);
  }

  DoubleRegister InputOrZeroDoubleRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) return kDoubleRegZero;

    return InputDoubleRegister(index);
  }

  DoubleRegister InputOrZeroSingleRegister(size_t index) {
    if (instr_->InputAt(index)->IsImmediate()) return kDoubleRegZero;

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
        break;
      case Constant::kRpoNumber:
        UNREACHABLE();  // TODO(titzer): RPO immediates on loong64?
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
      case kMode_Root:
        *first_index += 1;
        return MemOperand(kRootRegister, InputInt32(index));
      case kMode_MRI:
        *first_index += 2;
        return MemOperand(InputRegister(index + 0), InputInt32(index + 1));
      case kMode_MRR:
        *first_index += 2;
        return MemOperand(InputRegister(index + 0), InputRegister(index + 1));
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

static inline bool HasRegisterInput(Instruction* instr, size_t index) {
  return instr->InputAt(index)->IsRegister();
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
    if (must_save_ra_) {
      // We need to save and restore ra if the frame was elided.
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
  bool must_save_ra_;
  Zone* zone_;
  TrustedPointerTag trusted_pointer_tag_;
};

#define CREATE_OOL_CLASS(ool_name, masm_ool_name, T)                 \
  class ool_name final : public OutOfLineCode {                      \
   public:                                                           \
    ool_name(CodeGenerator* gen, T dst, T src1, T src2)              \
        : OutOfLineCode(gen), dst_(dst), src1_(src1), src2_(src2) {} \
                                                                     \
    void Generate() final { __ masm_ool_name(dst_, src1_, src2_); }  \
                                                                     \
   private:                                                          \
    T const dst_;                                                    \
    T const src1_;                                                   \
    T const src2_;                                                   \
  }

CREATE_OOL_CLASS(OutOfLineFloat32Max, Float32MaxOutOfLine, FPURegister);
CREATE_OOL_CLASS(OutOfLineFloat32Min, Float32MinOutOfLine, FPURegister);
CREATE_OOL_CLASS(OutOfLineFloat64Max, Float64MaxOutOfLine, FPURegister);
CREATE_OOL_CLASS(OutOfLineFloat64Min, Float64MinOutOfLine, FPURegister);

#undef CREATE_OOL_CLASS

#if V8_ENABLE_WEBASSEMBLY
class WasmOutOfLineTrap : public OutOfLineCode {
 public:
  WasmOutOfLineTrap(CodeGenerator* gen, Instruction* instr)
      : OutOfLineCode(gen), gen_(gen), instr_(instr) {}
  void Generate() override {
    Loong64OperandConverter i(gen_, instr_);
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
    if (COMPRESS_POINTERS_BOOL) {
      __ DecompressTagged(value_, value_);
    }

    __ PreCheckSkippedWriteBarrier(object_, value_, scratch_, exit());

    if (must_save_ra_) {
      // We need to save and restore ra if the frame was elided.
      __ Push(ra);
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;

    __ CallVerifySkippedWriteBarrierStubSaveRegisters(object_, value_,
                                                      save_fp_mode);

    if (must_save_ra_) {
      __ Pop(ra);
    }
  }

 private:
  Register const object_;
  Register const value_;
  Register const scratch_;
  const bool must_save_ra_;
  Zone* zone_;
};

class OutOfLineVerifySkippedTrustedWriteBarrier final : public OutOfLineCode {
 public:
  OutOfLineVerifySkippedTrustedWriteBarrier(CodeGenerator* gen, Register object,
                                            Register value)
      : OutOfLineCode(gen),
        object_(object),
        value_(value),
        must_save_ra_(!gen->frame_access_state()->has_frame()),
        zone_(gen->zone()) {}

  void Generate() final {
    if (must_save_ra_) {
      // We need to save and restore ra if the frame was elided.
      __ Push(ra);
    }

    SaveFPRegsMode const save_fp_mode = frame()->DidAllocateDoubleRegisters()
                                            ? SaveFPRegsMode::kSave
                                            : SaveFPRegsMode::kIgnore;

    __ CallVerifySkippedTrustedWriteBarrierStubSaveRegisters(object_, value_,
                                                             save_fp_mode);
    if (must_save_ra_) {
      __ Pop(ra);
    }
  }

 private:
  Register const object_;
  Register const value_;
  const bool must_save_ra_;
  Zone* zone_;
};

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
      return lo;
    case kUnsignedGreaterThanOrEqual:
      return hs;
    case kUnsignedLessThanOrEqual:
      return ls;
    case kUnsignedGreaterThan:
      return hi;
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

Condition FlagsConditionToConditionOvf(FlagsCondition condition) {
  switch (condition) {
    case kOverflow:
      return ne;
    case kNotOverflow:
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
      return CEQ;
    case kNotEqual:
      *predicate = false;
      return CEQ;
    case kUnsignedLessThan:
    case kFloatLessThan:
      *predicate = true;
      return CLT;
    case kUnsignedGreaterThanOrEqual:
      *predicate = false;
      return CLT;
    case kUnsignedLessThanOrEqual:
    case kFloatLessThanOrEqual:
      *predicate = true;
      return CLE;
    case kUnsignedGreaterThan:
      *predicate = false;
      return CLE;
    case kFloatGreaterThan:
      *predicate = false;
      return CULE;
    case kFloatGreaterThanOrEqual:
      *predicate = false;
      return CULT;
    case kFloatLessThanOrUnordered:
      *predicate = true;
      return CULT;
    case kFloatGreaterThanOrUnordered:
      *predicate = false;
      return CLE;
    case kFloatGreaterThanOrEqualOrUnordered:
      *predicate = false;
      return CLT;
    case kFloatLessThanOrEqualOrUnordered:
      *predicate = true;
      return CULE;
    case kUnorderedEqual:
    case kUnorderedNotEqual:
      *predicate = true;
      break;
    default:
      *predicate = true;
      break;
  }
  UNREACHABLE();
}

LSXSize LaneSizeToLSXSize(LaneSize size) {
  switch (size) {
    case LaneSize::kL8:
      return LSX_B;
    case LaneSize::kL16:
      return LSX_H;
    case LaneSize::kL32:
      return LSX_W;
    case LaneSize::kL64:
      return LSX_D;
  }
}

}  // namespace

// Atomic loads carry no memory order (Turboshaft has none for loads), so they
// always use the seq_cst barrier; the store orders are carried in
// AtomicMemoryOrderField below.
#define ASSEMBLE_ATOMIC_LOAD_INTEGER(asm_instr)                    \
  do {                                                             \
    __ asm_instr(i.OutputRegister(), i.MemoryOperand(), &trap_pc); \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);  \
    __ dbar(MacroAssemblerBase::kDbarFull);                        \
  } while (0)

// A seq_cst store also has to be ordered against later loads, hence the
// trailing barrier for kSeqCst.
#define ASSEMBLE_ATOMIC_STORE_INTEGER(asm_instr)                         \
  do {                                                                   \
    AtomicMemoryOrder order = AtomicMemoryOrderField::decode(opcode);    \
    __ dbar(MacroAssemblerBase::kDbarStoreRelease);                      \
    __ asm_instr(i.InputOrZeroRegister(2), i.MemoryOperand(), &trap_pc); \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);        \
    if (order == AtomicMemoryOrder::kSeqCst) {                           \
      __ dbar(MacroAssemblerBase::kDbarSucceeding);                      \
    }                                                                    \
  } while (0)

// LL and SC already carry memory-barrier semantics, so no barrier is needed
// before the loop. A CAS can fail without executing the SC, which drops the
// acquire part, hence the explicit acquire barrier at the end of the CAS loops.
#define ASSEMBLE_ATOMIC_BINOP_EXT(load_linked, store_conditional, sign_extend, \
                                  size, bin_instr, representation)             \
  do {                                                                         \
    Label binop;                                                               \
    __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));        \
    if (representation == 32) {                                                \
      __ andi(i.TempRegister(3), i.TempRegister(0), 0x3);                      \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ andi(i.TempRegister(3), i.TempRegister(0), 0x7);                      \
    }                                                                          \
    __ Sub_d(i.TempRegister(0), i.TempRegister(0),                             \
             Operand(i.TempRegister(3)));                                      \
    __ slli_w(i.TempRegister(3), i.TempRegister(3), 3);                        \
    __ bind(&binop);                                                           \
    __ load_linked(i.TempRegister(1), MemOperand(i.TempRegister(0), 0),        \
                   &trap_pc);                                                  \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);              \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(1), i.TempRegister(3),  \
                   size, sign_extend);                                         \
    __ bin_instr(i.TempRegister(2), i.OutputRegister(0),                       \
                 Operand(i.InputRegister(2)));                                 \
    __ InsertBits(i.TempRegister(1), i.TempRegister(2), i.TempRegister(3),     \
                  size);                                                       \
    __ store_conditional(i.TempRegister(1), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&binop, eq, i.TempRegister(1), Operand(zero_reg));          \
  } while (0)

#define ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(                                  \
    load_linked, store_conditional, sign_extend, size, representation)         \
  do {                                                                         \
    Label exchange;                                                            \
    __ add_d(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));       \
    if (representation == 32) {                                                \
      __ andi(i.TempRegister(1), i.TempRegister(0), 0x3);                      \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ andi(i.TempRegister(1), i.TempRegister(0), 0x7);                      \
    }                                                                          \
    __ Sub_d(i.TempRegister(0), i.TempRegister(0),                             \
             Operand(i.TempRegister(1)));                                      \
    __ slli_w(i.TempRegister(1), i.TempRegister(1), 3);                        \
    __ bind(&exchange);                                                        \
    __ load_linked(i.TempRegister(2), MemOperand(i.TempRegister(0), 0),        \
                   &trap_pc);                                                  \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);              \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(2), i.TempRegister(1),  \
                   size, sign_extend);                                         \
    __ InsertBits(i.TempRegister(2), i.InputRegister(2), i.TempRegister(1),    \
                  size);                                                       \
    __ store_conditional(i.TempRegister(2), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&exchange, eq, i.TempRegister(2), Operand(zero_reg));       \
  } while (0)

#define ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(                              \
    load_linked, store_conditional, expect_value, new_value, result_value)     \
  do {                                                                         \
    Label compareExchange;                                                     \
    Label exit;                                                                \
    __ bind(&compareExchange);                                                 \
    __ load_linked(result_value, MemOperand(i.TempRegister(0), 0), &trap_pc);  \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);              \
    __ BranchShort(&exit, ne, expect_value, Operand(result_value));            \
    __ mov(i.TempRegister(1), new_value);                                      \
    __ store_conditional(i.TempRegister(1), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&compareExchange, eq, i.TempRegister(1),                    \
                   Operand(zero_reg));                                         \
    __ bind(&exit);                                                            \
    __ dbar(MacroAssemblerBase::kDbarLoadAcquire);                             \
  } while (0)

#define ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(                          \
    load_linked, store_conditional, sign_extend, size, representation)         \
  do {                                                                         \
    Label compareExchange;                                                     \
    Label exit;                                                                \
    __ add_d(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));       \
    if (representation == 32) {                                                \
      __ andi(i.TempRegister(1), i.TempRegister(0), 0x3);                      \
    } else {                                                                   \
      DCHECK_EQ(representation, 64);                                           \
      __ andi(i.TempRegister(1), i.TempRegister(0), 0x7);                      \
    }                                                                          \
    __ Sub_d(i.TempRegister(0), i.TempRegister(0),                             \
             Operand(i.TempRegister(1)));                                      \
    __ slli_w(i.TempRegister(1), i.TempRegister(1), 3);                        \
    __ bind(&compareExchange);                                                 \
    __ load_linked(i.TempRegister(2), MemOperand(i.TempRegister(0), 0),        \
                   &trap_pc);                                                  \
    RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);              \
    __ ExtractBits(i.OutputRegister(0), i.TempRegister(2), i.TempRegister(1),  \
                   size, sign_extend);                                         \
    __ ExtractBits(i.TempRegister(2), i.InputRegister(2), zero_reg, size,      \
                   sign_extend);                                               \
    __ BranchShort(&exit, ne, i.TempRegister(2),                               \
                   Operand(i.OutputRegister(0)));                              \
    __ InsertBits(i.TempRegister(2), i.InputRegister(3), i.TempRegister(1),    \
                  size);                                                       \
    __ store_conditional(i.TempRegister(2), MemOperand(i.TempRegister(0), 0)); \
    __ BranchShort(&compareExchange, eq, i.TempRegister(2),                    \
                   Operand(zero_reg));                                         \
    __ bind(&exit);                                                            \
    __ dbar(MacroAssemblerBase::kDbarLoadAcquire);                             \
  } while (0)

#define ASSEMBLE_IEEE754_BINOP(name)                                        \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    UseScratchRegisterScope temps(masm());                                  \
    Register scratch = temps.Acquire();                                     \
    __ PrepareCallCFunction(0, 2, scratch);                                 \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 2); \
  } while (0)

#define ASSEMBLE_IEEE754_UNOP(name)                                         \
  do {                                                                      \
    FrameScope scope(masm(), StackFrame::MANUAL);                           \
    UseScratchRegisterScope temps(masm());                                  \
    Register scratch = temps.Acquire();                                     \
    __ PrepareCallCFunction(0, 1, scratch);                                 \
    __ CallCFunction(ExternalReference::ieee754_##name##_function(), 0, 1); \
  } while (0)

#define ASSEMBLE_F64X2_ARITHMETIC_BINOP(op)                     \
  do {                                                          \
    __ op(i.OutputSimd128Register(), i.InputSimd128Register(0), \
          i.InputSimd128Register(1));                           \
  } while (0)

void CodeGenerator::AssembleDeconstructFrame() {
  __ mov(sp, fp);
  __ Pop(ra, fp);
}

void CodeGenerator::AssemblePrepareTailCall() {
  if (frame_access_state()->has_frame()) {
    __ Ld_d(ra, MemOperand(fp, StandardFrameConstants::kCallerPCOffset));
    __ Ld_d(fp, MemOperand(fp, StandardFrameConstants::kCallerFPOffset));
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
  if (stack_slot_delta > 0) {
    masm->Sub_d(sp, sp, stack_slot_delta * kSystemPointerSize);
    state->IncreaseSPDelta(stack_slot_delta);
  } else if (allow_shrinkage && stack_slot_delta < 0) {
    masm->Add_d(sp, sp, -stack_slot_delta * kSystemPointerSize);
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
  UseScratchRegisterScope temps(masm());
  Register scratch = temps.Acquire();
  __ ComputeCodeStartAddress(scratch);
  __ Assert(eq, AbortReason::kWrongFunctionCodeStart,
            kJavaScriptCallCodeStartRegister, Operand(scratch));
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
  Register actual_parameter_count = temps.Acquire();
  Register scratch = temps.Acquire();
  __ LoadParameterCountFromJSDispatchTable(
      actual_parameter_count, kJavaScriptCallDispatchHandleRegister, scratch);
  __ Assert(eq, AbortReason::kWrongFunctionDispatchHandle,
            actual_parameter_count, Operand(parameter_count_));
}

void CodeGenerator::AssertNotDeoptimized() { __ AssertNotDeoptimized(); }

// Assembles an instruction after register allocation, producing machine code.
CodeGenerator::CodeGenResult CodeGenerator::AssembleArchInstruction(
    Instruction* instr) {
  Loong64OperandConverter i(this, instr);
  InstructionCode opcode = instr->opcode();
  ArchOpcode arch_opcode = ArchOpcodeField::decode(opcode);
  int trap_pc;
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
            i.InputInt64(instr->WasmSignatureHashInputIndex()));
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
      } else if (arch_opcode == kArchTailCallWasmIndirect) {
        __ CallWasmCodePointer(
            i.InputRegister(0),
            i.InputInt64(instr->WasmSignatureHashInputIndex()),
            CallJumpMode::kTailCall);
      } else {
        __ Jump(i.InputRegister(0));
      }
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
        Register func = i.InputRegister(0);
        if (v8_flags.debug_code) {
          UseScratchRegisterScope temps(masm());
          Register scratch = temps.Acquire();
          // Check the function's context matches the context argument.
          __ LoadTaggedField(
              scratch, FieldMemOperand(func, offsetof(JSFunction, context_)));
          __ Assert(eq, AbortReason::kWrongFunctionContext, cp,
                    Operand(scratch));
        }
        __ CallJSFunction(func, expected_parameter_count);
      }
      RecordCallPosition(instr);
      frame_access_state()->ClearSPDelta();
      break;
    }
    case kArchPrepareCallCFunction: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      uint32_t param_counts = i.InputUint32(0);
      int const num_gp_parameters = ParamField::decode(param_counts);
      int const num_fp_parameters = FPParamField::decode(param_counts);
      __ PrepareCallCFunction(num_gp_parameters, num_fp_parameters, scratch);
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
      SetIsolateDataSlots set_isolate_data_slots = SetIsolateDataSlots::kYes;
      Label return_location;
#if V8_ENABLE_WEBASSEMBLY
      bool isWasmCapiFunction =
          linkage()->GetIncomingDescriptor()->IsWasmCapiFunction();
      if (isWasmCapiFunction) {
        UseScratchRegisterScope temps(masm());
        Register scratch = temps.Acquire();
        __ LoadLabelRelative(scratch, &return_location);
        __ St_d(scratch,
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
    case kArchTableSwitch:
      AssembleArchTableSwitch(instr);
      break;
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
      __ ibar(0);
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
      __ Branch(zone()->New<WasmOutOfLineTrap>(this, instr)->entry());
      break;
    case kArchStackPointer:
      // The register allocator expects an allocatable register for the output,
      // we cannot use sp directly.
      __ mov(i.OutputRegister(), sp);
      break;
    case kArchSetStackPointer: {
      DCHECK(instr->InputAt(0)->IsRegister());
      __ mov(sp, i.InputRegister(0));
      break;
    }
#endif  // V8_ENABLE_WEBASSEMBLY
    case kArchStackPointerGreaterThan:
      // Pseudo-instruction used for cmp/branch. No codes emitted here.
      break;
    case kArchStackCheckOffset:
      __ Move(i.OutputRegister(), Smi::FromInt(GetStackCheckOffset()));
      break;
    case kArchFramePointer:
      __ mov(i.OutputRegister(), fp);
      break;
    case kArchParentFramePointer:
      if (frame_access_state()->has_frame()) {
        __ Ld_d(i.OutputRegister(), MemOperand(fp, 0));
      } else {
        __ mov(i.OutputRegister(), fp);
      }
      break;
    case kArchRootPointer:
      __ mov(i.OutputRegister(), kRootRegister);
      break;
    case kArchTruncateDoubleToI:
      __ TruncateDoubleToI(isolate(), zone(), i.OutputRegister(),
                           i.InputDoubleRegister(0), DetermineStubCallMode());
      break;
    case kArchStoreWithWriteBarrier: {
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Register value = i.InputRegister(2);
      Operand offset(0);
      MemOperand store_operand(object, no_reg);
      if (addressing_mode == kMode_MRI) {
        offset = Operand(i.InputInt64(1));
        store_operand = MemOperand(object, i.InputInt64(1));
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        offset = Operand(i.InputRegister(1));
        store_operand = MemOperand(object, i.InputRegister(1));
      }

      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode());
      __ StoreTaggedField(value, store_operand, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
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
      __ bind(ool->exit());
      break;
    }
    case kArchStoreSkippedWriteBarrier: {
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Register value = i.InputRegister(2);

      if (v8_flags.debug_code) {
        // Checking that |value| is not a cleared weakref: our write barrier
        // does not support that for now.
        __ Check(ne, AbortReason::kOperandIsCleared, value,
                 Operand(kClearedWeakHeapObjectLower32));
      }

      DCHECK(v8_flags.verify_write_barriers);
      Register scratch = i.TempRegister(0);
      if (CheckSmiField::decode(instr->opcode())) {
        __ And(scratch, value, kSmiTagMask);
        __ Check(eq, AbortReason::kTaggedSignedNotSmi, scratch,
                 Operand(zero_reg));
      } else {
        auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(
            this, object, value, scratch);
        __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
        __ JumpIfNotSmi(value, ool->entry());
        __ bind(ool->exit());
      }

      MacroAssemblerBase::BlockTrampolinePoolScope block_trampoline_pool(
          masm());
      if (addressing_mode == kMode_MRI) {
        __ StoreTaggedField(value, MemOperand(object, i.InputInt32(1)),
                            &trap_pc);
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        __ StoreTaggedField(value, MemOperand(object, i.InputRegister(1)),
                            &trap_pc);
      }
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kArchAtomicStoreWithWriteBarrier: {
      DCHECK_EQ(AddressingModeField::decode(instr->opcode()), kMode_MRR);
      MacroAssembler::BlockTrampolinePoolScope block_trampoline_pool(masm());
      AtomicMemoryOrder order = AtomicMemoryOrderField::decode(opcode);
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      // Indirect pointer writes must use a different opcode.
      DCHECK_NE(mode, RecordWriteMode::kValueIsTrustedPointer);
      Register object = i.InputRegister(0);
      Operand offset = i.InputOperand(1);
      Register value = i.InputOrZeroRegister(2);

      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, offset, value, mode, DetermineStubCallMode());

      __ AtomicStoreTaggedField(value, i.MemoryOperand(), order, &trap_pc);

      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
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
    }
    case kArchAtomicStoreSkippedWriteBarrier: {
      DCHECK_EQ(AddressingModeField::decode(instr->opcode()), kMode_MRR);
      MacroAssembler::BlockTrampolinePoolScope block_trampoline_pool(masm());
      AtomicMemoryOrder order = AtomicMemoryOrderField::decode(opcode);
      Register object = i.InputRegister(0);
      Register value = i.InputOrZeroRegister(2);
      MemOperand mem = i.MemoryOperand();
      Register temp = i.TempRegister(0);

      DCHECK(v8_flags.verify_write_barriers);
      if (CheckSmiField::decode(instr->opcode())) {
        __ And(temp, value, kSmiTagMask);
        __ Check(eq, AbortReason::kTaggedSignedNotSmi, temp, Operand(zero_reg));
      } else {
        auto ool = zone()->New<OutOfLineVerifySkippedWriteBarrier>(this, object,
                                                                   value, temp);
        __ MaybeJumpIfReadOnlyOrSmallSmi(value, ool->exit());
        __ JumpIfNotSmi(value, ool->entry());
        __ bind(ool->exit());
      }

      __ AtomicStoreTaggedField(value, mem, order, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kArchStoreTrustedWithWriteBarrier: {
      RecordWriteMode mode = RecordWriteModeField::decode(instr->opcode());
      DCHECK_EQ(mode, RecordWriteMode::kValueIsTrustedPointer);
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));
      Register object = i.InputRegister(0);
      Register value = i.InputRegister(2);

      if (addressing_mode == kMode_MRI) {
        auto ool = zone()->New<OutOfLineRecordWrite>(
            this, object, Operand(i.InputInt32(1)), value, mode,
            DetermineStubCallMode(), tag);
        __ StoreTrustedPointerField(value, MemOperand(object, i.InputInt32(1)),
                                    &trap_pc);
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
        __ JumpIfMarking(ool->entry());
        __ bind(ool->exit());
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        auto ool = zone()->New<OutOfLineRecordWrite>(
            this, object, Operand(i.InputRegister(1)), value, mode,
            DetermineStubCallMode(), tag);
        __ StoreTrustedPointerField(
            value, MemOperand(object, i.InputRegister(1)), &trap_pc);
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
        __ CheckPageFlag(object,
                         MemoryChunk::kPointersFromHereAreInterestingMask, ne,
                         ool->entry());
        __ bind(ool->exit());
      }
      break;
    }
    case kArchStoreTrustedSkippedWriteBarrier: {
      AddressingMode addressing_mode =
          AddressingModeField::decode(instr->opcode());
      Register object = i.InputRegister(0);
      Register value = i.InputRegister(2);

#if DEBUG
      TrustedPointerTag tag = static_cast<TrustedPointerTag>(i.InputInt64(3));
      DCHECK(IsValidTrustedPointerTag(tag));
#endif  // DEBUG

      DCHECK(v8_flags.verify_write_barriers);
      auto ool = zone()->New<OutOfLineVerifySkippedTrustedWriteBarrier>(
          this, object, value);
      __ jmp(ool->entry());
      __ bind(ool->exit());

      MacroAssemblerBase::BlockTrampolinePoolScope block_trampoline_pool(
          masm());
      Operand offset(0);
      if (addressing_mode == kMode_MRI) {
        __ StoreTrustedPointerField(value, MemOperand(object, i.InputInt32(1)),
                                    &trap_pc);
      } else {
        DCHECK_EQ(addressing_mode, kMode_MRR);
        __ StoreTrustedPointerField(
            value, MemOperand(object, i.InputRegister(1)), &trap_pc);
      }
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kArchStackSlot: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      FrameOffset offset =
          frame_access_state()->GetFrameOffset(i.InputInt32(0));
      Register base_reg = offset.from_stack_pointer() ? sp : fp;
      __ Add_d(i.OutputRegister(), base_reg, Operand(offset.offset()));
      if (v8_flags.debug_code) {
        // Verify that the output_register is properly aligned
        __ And(scratch, i.OutputRegister(), Operand(kSystemPointerSize - 1));
        __ Assert(eq, AbortReason::kAllocationIsNotDoubleAligned, scratch,
                  Operand(zero_reg));
      }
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
    case kLoong64Add_w:
      __ Add_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Add_d:
      __ Add_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64AddOvf_w: {
      if (instr->InputAt(1)->IsImmediate()) {
        __ Add_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      } else {
        __ Add_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      }
      break;
    }
    case kLoong64AddOvf_d: {
      UseScratchRegisterScope temps(masm());
      DCHECK(temps.hasAvailable());
      temps.Exclude(t8);
      Register scratch = t8;
      if (instr->flags_mode() == kFlags_set) {
        scratch = i.OutputRegister(instr->OutputCount() - 1);
      }
      __ AddOverflow_d(i.OutputRegister(), i.InputRegister(0),
                       i.InputOperand(1), scratch);
      break;
    }
    case kLoong64Add64_3: {
      Register low = i.OutputRegister(0);
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ Add_d(scratch, i.InputRegister(0), i.InputOperand(1));
      if (instr->OutputCount() > 1) {
        Register high = i.OutputRegister(1);
        __ Sltu(high, scratch, i.InputRegister(0));
        __ Add_d(low, scratch, i.InputOperand(2));
        __ Sltu(scratch, low, scratch);
        __ Add_d(high, high, scratch);
      } else {
        __ Add_d(low, scratch, i.InputOperand(2));
      }
      break;
    }
    case kLoong64Add128: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      DCHECK(!AreAliased(i.OutputRegister(0), i.OutputRegister(1),
                         i.InputRegister(0)));
      __ Add_d(i.OutputRegister(0), i.InputRegister(0), i.InputOperand(1));
      __ Add_d(i.OutputRegister(1), i.InputRegister(2), i.InputRegister(3));
      __ Sltu(scratch, i.OutputRegister(0), i.InputRegister(0));
      __ Add_d(i.OutputRegister(1), i.OutputRegister(1), scratch);
      break;
    }
    case kLoong64Sub_w:
      __ Sub_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Sub_d:
      __ Sub_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64SubOvf_w: {
      if (instr->InputAt(1)->IsImmediate()) {
        __ Sub_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      } else {
        __ Sub_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      }
      break;
    }
    case kLoong64SubOvf_d: {
      UseScratchRegisterScope temps(masm());
      DCHECK(temps.hasAvailable());
      temps.Exclude(t8);
      Register scratch = t8;
      if (instr->flags_mode() == kFlags_set) {
        scratch = i.OutputRegister(instr->OutputCount() - 1);
      }
      __ SubOverflow_d(i.OutputRegister(), i.InputRegister(0),
                       i.InputOperand(1), scratch);
      break;
    }
    case kLoong64Sub128: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ Sltu(scratch, i.InputRegister(0), i.InputOperand(1));
      __ Sub_d(i.OutputRegister(0), i.InputRegister(0), i.InputOperand(1));
      __ Sub_d(i.OutputRegister(1), i.InputRegister(2), i.InputRegister(3));
      __ Sub_d(i.OutputRegister(1), i.OutputRegister(1), scratch);
      break;
    }
    case kLoong64Mul_w:
      __ Mul_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64MulOvf_w: {
      UseScratchRegisterScope temps(masm());
      DCHECK(temps.hasAvailable());
      temps.Exclude(t8);
      Register scratch = t8;
      if (instr->flags_mode() == kFlags_set) {
        scratch = i.OutputRegister(instr->OutputCount() - 1);
      }
      __ MulOverflow_w(i.OutputRegister(), i.InputRegister(0),
                       i.InputOperand(1), scratch);
      break;
    }
    case kLoong64MulOvf_d: {
      UseScratchRegisterScope temps(masm());
      DCHECK(temps.hasAvailable());
      temps.Exclude(t8);
      Register scratch = t8;
      if (instr->flags_mode() == kFlags_set) {
        scratch = i.OutputRegister(instr->OutputCount() - 1);
      }
      __ MulOverflow_d(i.OutputRegister(), i.InputRegister(0),
                       i.InputOperand(1), scratch);
      break;
    }
    case kLoong64Mulh_w:
      __ Mulh_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mulh_wu:
      __ Mulh_wu(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mulh_d:
      __ Mulh_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mulh_du:
      __ Mulh_du(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Div_w:
      __ Div_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      __ maskeqz(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kLoong64Div_wu:
      __ Div_wu(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      __ maskeqz(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kLoong64Mod_w:
      __ Mod_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mod_wu:
      __ Mod_wu(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mul_d:
      __ Mul_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Div_d:
      __ Div_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      __ maskeqz(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kLoong64Div_du:
      __ Div_du(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      __ maskeqz(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      break;
    case kLoong64Mod_d:
      __ Mod_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Mod_du:
      __ Mod_du(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Alsl_d:
      DCHECK(instr->InputAt(2)->IsImmediate());
      __ Alsl_d(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1),
                i.InputInt8(2));
      break;
    case kLoong64Alsl_w:
      DCHECK(instr->InputAt(2)->IsImmediate());
      __ Alsl_w(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1),
                i.InputInt8(2));
      break;
    case kLoong64And:
    case kLoong64And32:
      __ And(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Or:
    case kLoong64Or32:
      __ Or(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Nor:
    case kLoong64Nor32:
      if (instr->InputAt(1)->IsRegister()) {
        __ Nor(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      } else {
        DCHECK_EQ(0, i.InputOperand(1).immediate());
        __ Nor(i.OutputRegister(), i.InputRegister(0), zero_reg);
      }
      break;
    case kLoong64Xor:
    case kLoong64Xor32:
      __ Xor(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Clz_w:
      __ clz_w(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Clz_d:
      __ clz_d(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Ctz_w:
      __ ctz_w(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Ctz_d:
      __ ctz_d(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Popcnt_w:
      __ Popcnt_w(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Popcnt_d:
      __ Popcnt_d(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Sll_w:
      if (instr->InputAt(1)->IsRegister()) {
        __ sll_w(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ slli_w(i.OutputRegister(), i.InputRegister(0),
                  static_cast<uint16_t>(imm));
      }
      break;
    case kLoong64Srl_w:
      if (instr->InputAt(1)->IsRegister()) {
        __ srl_w(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ srli_w(i.OutputRegister(), i.InputRegister(0),
                  static_cast<uint16_t>(imm));
      }
      break;
    case kLoong64Sra_w:
      if (instr->InputAt(1)->IsRegister()) {
        __ sra_w(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ srai_w(i.OutputRegister(), i.InputRegister(0),
                  static_cast<uint16_t>(imm));
      }
      break;
    case kLoong64Bstrpick_w:
      __ bstrpick_w(i.OutputRegister(), i.InputRegister(0),
                    i.InputInt8(1) + i.InputInt8(2) - 1, i.InputInt8(1));
      break;
    case kLoong64Bstrins_w:
      if (instr->InputAt(1)->IsImmediate() && i.InputInt8(1) == 0) {
        __ bstrins_w(i.OutputRegister(), zero_reg,
                     i.InputInt8(2) + i.InputInt8(3) - 1, i.InputInt8(2));
      } else {
        __ bstrins_w(i.OutputRegister(), i.InputRegister(1),
                     i.InputInt8(2) + i.InputInt8(3) - 1, i.InputInt8(2));
      }
      break;
    case kLoong64Bstrpick_d: {
      __ bstrpick_d(i.OutputRegister(), i.InputRegister(0),
                    i.InputInt8(1) + i.InputInt8(2) - 1, i.InputInt8(1));
      break;
    }
    case kLoong64Bstrins_d:
      if (instr->InputAt(1)->IsImmediate() && i.InputInt8(1) == 0) {
        __ bstrins_d(i.OutputRegister(), zero_reg,
                     i.InputInt8(2) + i.InputInt8(3) - 1, i.InputInt8(2));
      } else {
        __ bstrins_d(i.OutputRegister(), i.InputRegister(1),
                     i.InputInt8(2) + i.InputInt8(3) - 1, i.InputInt8(2));
      }
      break;
    case kLoong64Sll_d:
      if (instr->InputAt(1)->IsRegister()) {
        __ sll_d(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ slli_d(i.OutputRegister(), i.InputRegister(0),
                  static_cast<uint16_t>(imm));
      }
      break;
    case kLoong64Srl_d:
      if (instr->InputAt(1)->IsRegister()) {
        __ srl_d(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ srli_d(i.OutputRegister(), i.InputRegister(0),
                  static_cast<uint16_t>(imm));
      }
      break;
    case kLoong64Sra_d:
      if (instr->InputAt(1)->IsRegister()) {
        __ sra_d(i.OutputRegister(), i.InputRegister(0), i.InputRegister(1));
      } else {
        int64_t imm = i.InputOperand(1).immediate();
        __ srai_d(i.OutputRegister(), i.InputRegister(0), imm);
      }
      break;
    case kLoong64Rotr_w:
      __ Rotr_w(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Rotr_d:
      __ Rotr_d(i.OutputRegister(), i.InputRegister(0), i.InputOperand(1));
      break;
    case kLoong64Tst:
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
    case kLoong64Cmp32:
    case kLoong64Cmp32Eq:
    case kLoong64Cmp64:
      // Pseudo-instruction used for cmp/branch. No opcode emitted here.
      break;
    case kLoong64CheckWord32SignExtend: {
      Register scratch = i.OutputRegister();
      __ slli_w(scratch, i.InputRegister(0), 0);
      __ Check(eq, AbortReason::kUnexpectedValue, scratch, i.InputRegister(0));
      if (instr->InputCount() > 1) {
        __ slli_w(scratch, i.InputRegister(1), 0);
        __ Check(eq, AbortReason::kUnexpectedValue, scratch,
                 i.InputRegister(1));
      }
      break;
    }
    case kLoong64Mov64:
      // TODO(LOONG_dev): Should we combine mov/li, or use separate instr?
      //    - Also see x64 ASSEMBLE_BINOP & RegisterOrOperandType
      if (HasRegisterInput(instr, 0)) {
        __ mov(i.OutputRegister(), i.InputRegister(0));
      } else {
        __ li(i.OutputRegister(), i.InputOperand(0));
      }
      break;
    case kLoong64Mov32:
      if (instr->InputAt(0)->IsRegister()) {
        __ slli_w(i.OutputRegister(), i.InputRegister(0), 0);
      } else {
        __ Ld_w(i.OutputRegister(), i.ToMemOperand(instr->InputAt(0)));
      }
      break;
    case kLoong64Float32Cmp: {
      FPURegister left = i.InputOrZeroSingleRegister(0);
      FPURegister right = i.InputOrZeroSingleRegister(1);
      bool predicate;
      FPUCondition cc =
          FlagsConditionToConditionCmpFPU(&predicate, instr->flags_condition());
      __ CompareF32(left, right, cc);
    } break;
    case kLoong64Float32Add:
      __ fadd_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float32Sub:
      __ fsub_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float32Mul:
      __ fmul_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float32Div:
      __ fdiv_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float32Abs:
      __ fabs_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    case kLoong64Float32Neg:
      __ Neg_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    case kLoong64Float32Sqrt: {
      __ fsqrt_s(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float32Min: {
      FPURegister dst = i.OutputSingleRegister();
      FPURegister src1 = i.InputSingleRegister(0);
      FPURegister src2 = i.InputSingleRegister(1);
      auto ool = zone()->New<OutOfLineFloat32Min>(this, dst, src1, src2);
      __ Float32Min(dst, src1, src2, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kLoong64Float32Max: {
      FPURegister dst = i.OutputSingleRegister();
      FPURegister src1 = i.InputSingleRegister(0);
      FPURegister src2 = i.InputSingleRegister(1);
      auto ool = zone()->New<OutOfLineFloat32Max>(this, dst, src1, src2);
      __ Float32Max(dst, src1, src2, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kLoong64Float64Cmp: {
      FPURegister left = i.InputOrZeroDoubleRegister(0);
      FPURegister right = i.InputOrZeroDoubleRegister(1);
      bool predicate;
      FPUCondition cc =
          FlagsConditionToConditionCmpFPU(&predicate, instr->flags_condition());
      __ CompareF64(left, right, cc);
    } break;
    case kLoong64Float64Add:
      __ fadd_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float64Sub:
      __ fsub_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float64Mul:
      // TODO(LOONG_dev): LOONG64 add special case: right op is -1.0, see arm
      // port.
      __ fmul_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float64Div:
      __ fdiv_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                i.InputDoubleRegister(1));
      break;
    case kLoong64Float64Mod: {
      __ Float64Mod(i.OutputDoubleRegister(), i.InputDoubleRegister(0),
                    i.InputDoubleRegister(1));
      break;
    }
    case kLoong64Float64Abs:
      __ fabs_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float64Neg:
      __ Neg_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float64Sqrt: {
      __ fsqrt_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float64Min: {
      FPURegister dst = i.OutputDoubleRegister();
      FPURegister src1 = i.InputDoubleRegister(0);
      FPURegister src2 = i.InputDoubleRegister(1);
      auto ool = zone()->New<OutOfLineFloat64Min>(this, dst, src1, src2);
      __ Float64Min(dst, src1, src2, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kLoong64Float64Max: {
      FPURegister dst = i.OutputDoubleRegister();
      FPURegister src1 = i.InputDoubleRegister(0);
      FPURegister src2 = i.InputDoubleRegister(1);
      auto ool = zone()->New<OutOfLineFloat64Max>(this, dst, src1, src2);
      __ Float64Max(dst, src1, src2, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kLoong64Float64RoundDown: {
      __ Floor_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float32RoundDown: {
      __ Floor_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    }
    case kLoong64Float64RoundTruncate: {
      __ Trunc_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float32RoundTruncate: {
      __ Trunc_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    }
    case kLoong64Float64RoundUp: {
      __ Ceil_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float32RoundUp: {
      __ Ceil_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    }
    case kLoong64Float64RoundTiesEven: {
      __ Round_d(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    }
    case kLoong64Float32RoundTiesEven: {
      __ Round_s(i.OutputSingleRegister(), i.InputSingleRegister(0));
      break;
    }
    case kLoong64Float64SilenceNaN:
      __ FPUCanonicalizeNaN(i.OutputDoubleRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float64ToFloat32:
      __ fcvt_s_d(i.OutputSingleRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float32ToFloat64:
      __ fcvt_d_s(i.OutputDoubleRegister(), i.InputSingleRegister(0));
      break;
    case kLoong64Int32ToFloat64: {
      FPURegister scratch = kScratchDoubleReg;
      __ movgr2fr_w(scratch, i.InputRegister(0));
      __ ffint_d_w(i.OutputDoubleRegister(), scratch);
      break;
    }
    case kLoong64Int32ToFloat32: {
      FPURegister scratch = kScratchDoubleReg;
      __ movgr2fr_w(scratch, i.InputRegister(0));
      __ ffint_s_w(i.OutputDoubleRegister(), scratch);
      break;
    }
    case kLoong64Uint32ToFloat32: {
      __ Ffint_s_uw(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kLoong64Int64ToFloat32: {
      FPURegister scratch = kScratchDoubleReg;
      __ movgr2fr_d(scratch, i.InputRegister(0));
      __ ffint_s_l(i.OutputDoubleRegister(), scratch);
      break;
    }
    case kLoong64Int64ToFloat64: {
      FPURegister scratch = kScratchDoubleReg;
      __ movgr2fr_d(scratch, i.InputRegister(0));
      __ ffint_d_l(i.OutputDoubleRegister(), scratch);
      break;
    }
    case kLoong64Uint32ToFloat64: {
      __ Ffint_d_uw(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kLoong64Uint64ToFloat64: {
      __ Ffint_d_ul(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kLoong64Uint64ToFloat32: {
      __ Ffint_s_ul(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    }
    case kLoong64Float64ToInt32: {
      FPURegister scratch = kScratchDoubleReg;
      __ ftintrz_w_d(scratch, i.InputDoubleRegister(0));
      __ movfr2gr_s(i.OutputRegister(), scratch);
      if (instr->OutputCount() > 1) {
        // Check for inputs below INT32_MIN and NaN.
        __ li(i.OutputRegister(1), 1);
        __ Move(scratch, static_cast<double>(INT32_MIN));
        __ CompareF64(scratch, i.InputDoubleRegister(0), CLE);
        __ LoadZeroIfNotFPUCondition(i.OutputRegister(1));
        __ Move(scratch, static_cast<double>(INT32_MAX) + 1);
        __ CompareF64(scratch, i.InputDoubleRegister(0), CLE);
        __ LoadZeroIfFPUCondition(i.OutputRegister(1));
      }
      break;
    }
    case kLoong64Float32ToInt32: {
      FPURegister scratch_d = kScratchDoubleReg;
      bool set_overflow_to_min_i32 = MiscField::decode(instr->opcode());
      __ ftintrz_w_s(scratch_d, i.InputDoubleRegister(0));
      __ movfr2gr_s(i.OutputRegister(), scratch_d);
      if (set_overflow_to_min_i32) {
        UseScratchRegisterScope temps(masm());
        Register scratch = temps.Acquire();
        // Avoid INT32_MAX as an overflow indicator and use INT32_MIN instead,
        // because INT32_MIN allows easier out-of-bounds detection.
        __ addi_w(scratch, i.OutputRegister(), 1);
        __ slt(scratch, scratch, i.OutputRegister());
        __ add_w(i.OutputRegister(), i.OutputRegister(), scratch);
      }
      break;
    }
    case kLoong64Float32ToInt64: {
      FPURegister scratch_d = kScratchDoubleReg;

      bool load_status = instr->OutputCount() > 1;
      // Other arches use round to zero here, so we follow.
      __ ftintrz_l_s(scratch_d, i.InputDoubleRegister(0));
      __ movfr2gr_d(i.OutputRegister(), scratch_d);
      if (load_status) {
        Register output2 = i.OutputRegister(1);
        __ movfcsr2gr(output2, FCSR2);
        // Check for overflow and NaNs.
        __ And(output2, output2,
               kFCSROverflowCauseMask | kFCSRInvalidOpCauseMask);
        __ Slt(output2, zero_reg, output2);
        __ xori(output2, output2, 1);
      }
      break;
    }
    case kLoong64Float64ToInt64: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      FPURegister scratch_d = kScratchDoubleReg;

      bool set_overflow_to_min_i64 = MiscField::decode(instr->opcode());
      bool load_status = instr->OutputCount() > 1;
      // Other arches use round to zero here, so we follow.
      __ ftintrz_l_d(scratch_d, i.InputDoubleRegister(0));
      __ movfr2gr_d(i.OutputRegister(0), scratch_d);
      if (load_status) {
        Register output2 = i.OutputRegister(1);
        __ movfcsr2gr(output2, FCSR2);
        // Check for overflow and NaNs.
        __ And(output2, output2,
               kFCSROverflowCauseMask | kFCSRInvalidOpCauseMask);
        __ Slt(output2, zero_reg, output2);
        __ xori(output2, output2, 1);
      }
      if (set_overflow_to_min_i64) {
        // Avoid INT64_MAX as an overflow indicator and use INT64_MIN instead,
        // because INT64_MIN allows easier out-of-bounds detection.
        __ addi_d(scratch, i.OutputRegister(), 1);
        __ slt(scratch, scratch, i.OutputRegister());
        __ add_d(i.OutputRegister(), i.OutputRegister(), scratch);
      }
      break;
    }
    case kLoong64Float64ToUint32: {
      FPURegister scratch = kScratchDoubleReg;
      __ Ftintrz_uw_d(i.OutputRegister(), i.InputDoubleRegister(0), scratch);
      if (instr->OutputCount() > 1) {
        __ li(i.OutputRegister(1), 1);
        __ Move(scratch, static_cast<double>(-1.0));
        __ CompareF64(scratch, i.InputDoubleRegister(0), CLT);
        __ LoadZeroIfNotFPUCondition(i.OutputRegister(1));
        __ Move(scratch, static_cast<double>(UINT32_MAX) + 1);
        __ CompareF64(scratch, i.InputDoubleRegister(0), CLE);
        __ LoadZeroIfFPUCondition(i.OutputRegister(1));
      }
      break;
    }
    case kLoong64Float32ToUint32: {
      FPURegister scratch = kScratchDoubleReg;
      bool set_overflow_to_min_i32 = MiscField::decode(instr->opcode());
      __ Ftintrz_uw_s(i.OutputRegister(), i.InputDoubleRegister(0), scratch);
      if (set_overflow_to_min_i32) {
        UseScratchRegisterScope temps(masm());
        Register scratch = temps.Acquire();
        // Avoid UINT32_MAX as an overflow indicator and use 0 instead,
        // because 0 allows easier out-of-bounds detection.
        __ addi_w(scratch, i.OutputRegister(), 1);
        __ Movz(i.OutputRegister(), zero_reg, scratch);
      }
      break;
    }
    case kLoong64Float32ToUint64: {
      FPURegister scratch = kScratchDoubleReg;
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Ftintrz_ul_s(i.OutputRegister(), i.InputDoubleRegister(0), scratch,
                      result);
      break;
    }
    case kLoong64Float64ToUint64: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      FPURegister scratch_d = temps.AcquireFp();
      bool set_overflow_to_min_u64 = MiscField::decode(instr->opcode());
      Register result = instr->OutputCount() > 1 ? i.OutputRegister(1) : no_reg;
      __ Ftintrz_ul_d(i.OutputRegister(0), i.InputDoubleRegister(0), scratch_d,
                      result);
      if (set_overflow_to_min_u64) {
        // Avoid UINT64_MAX as an overflow indicator and use 0 instead,
        // because 0 allows easier out-of-bounds detection.
        __ addi_d(scratch, i.OutputRegister(0), 1);
        __ maskeqz(i.OutputRegister(0), i.OutputRegister(0), scratch);
      }
      break;
    }
    case kLoong64BitcastDL:
      __ movfr2gr_d(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64BitcastLD:
      __ movgr2fr_d(i.OutputDoubleRegister(), i.InputRegister(0));
      break;
    case kLoong64Float64ExtractLowWord32:
      __ FmoveLow(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float64ExtractHighWord32:
      __ movfrh2gr_s(i.OutputRegister(), i.InputDoubleRegister(0));
      break;
    case kLoong64Float64InsertLowWord32:
      __ FmoveLow(i.OutputDoubleRegister(), i.InputRegister(1));
      break;
    case kLoong64Float64InsertHighWord32:
      __ movgr2frh_w(i.OutputDoubleRegister(), i.InputRegister(1));
      break;
      // ... more basic instructions ...

    case kLoong64Ext_w_b:
      __ ext_w_b(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Ext_w_h:
      __ ext_w_h(i.OutputRegister(), i.InputRegister(0));
      break;
    case kLoong64Ld_bu:
      __ Ld_bu(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64Ld_b:
      __ Ld_b(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64St_b: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ St_b(i.InputOrZeroRegister(index), mem, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Ld_hu:
      __ Ld_hu(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64Ld_h:
      __ Ld_h(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64St_h: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ St_h(i.InputOrZeroRegister(index), mem, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Ld_w:
      __ Ld_w(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64Ld_wu:
      __ Ld_wu(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64Ld_d:
      __ Ld_d(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64St_w: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ St_w(i.InputOrZeroRegister(index), mem, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64St_d: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ St_d(i.InputOrZeroRegister(index), mem, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64LoadDecompressTaggedSigned:
      __ DecompressTaggedSigned(i.OutputRegister(), i.MemoryOperand(),
                                &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64LoadDecompressTagged:
      if (AddressingModeField::decode(instr->opcode()) != kMode_None) {
        __ DecompressTagged(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      } else if (instr->InputAt(0)->IsRegister()) {
        __ DecompressTagged(i.OutputRegister(), i.InputRegister(0));
      } else {
        __ DecompressTagged(i.OutputRegister(),
                            i.ToMemOperand(instr->InputAt(0)));
      }
      break;
    case kLoong64LoadDecompressProtected:
      __ DecompressProtected(i.OutputRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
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

      __ Ld_wu(handle, MemOperand(base, offset), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ srli_d(handle, handle, kTrustedPointerHandleShift);
      __ Alsl_d(handle, handle, table, kTrustedPointerTableEntrySizeLog2);
      __ Ld_d(destination, MemOperand(handle, 0));

      if (IsFastTrustedPointerTagRange(tag_range)) {
        uint64_t mask = ComputeUntaggingMaskForFastTrustedPointerTag(tag_range);
        __ And(destination, destination, Operand(mask));
      } else {
        Register tag = handle;  // Reuse handle for tag
        __ srli_d(tag, destination, kTrustedPointerTableTagShift);
        if (tag_range.Size() == 1) {
          __ Sub_w(tag, tag, static_cast<int32_t>(tag_range.first));
          __ masknez(destination, destination, tag);
        } else {
          __ Sub_w(tag, tag, static_cast<int32_t>(tag_range.first));
          __ Sleu(tag, tag,
                  static_cast<int32_t>(tag_range.last - tag_range.first));
          __ maskeqz(destination, destination, tag);
        }

        __ And(destination, destination,
               Operand(kTrustedPointerTablePayloadMask));
      }
      break;
    }
#endif
    case kLoong64StoreCompressTagged: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ StoreTaggedField(i.InputOrZeroRegister(index), mem, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64LoadDecodeSandboxedPointer:
      __ LoadSandboxedPointerField(i.OutputRegister(), i.MemoryOperand());
      break;
    case kLoong64StoreEncodeSandboxedPointer: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ StoreSandboxedPointerField(i.InputOrZeroRegister(index), mem);
      break;
    }
    case kLoong64StoreTrustedPointer: {
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ StoreTrustedPointerField(i.InputOrZeroRegister(index), mem);
      break;
    }
    case kLoong64AtomicLoadDecompressTaggedSigned:
      __ AtomicDecompressTaggedSigned(i.OutputRegister(), i.MemoryOperand());
      break;
    case kLoong64AtomicLoadDecompressTagged: {
      __ AtomicDecompressTagged(i.OutputRegister(), i.MemoryOperand(),
                                &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64AtomicStoreCompressTagged: {
      AtomicMemoryOrder order = AtomicMemoryOrderField::decode(opcode);
      size_t index = 0;
      MemOperand mem = i.MemoryOperand(&index);
      __ AtomicStoreTaggedField(i.InputOrZeroRegister(index), mem, order);
      break;
    }
    case kLoong64Fld_s: {
      __ Fld_s(i.OutputSingleRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Fst_s: {
      size_t index = 0;
      MemOperand operand = i.MemoryOperand(&index);
      FPURegister ft = i.InputOrZeroSingleRegister(index);
      __ Fst_s(ft, operand, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Fld_d:
      __ Fld_d(i.OutputDoubleRegister(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    case kLoong64Fst_d: {
      size_t index = 0;
      MemOperand operand = i.MemoryOperand(&index);
      FPURegister ft = i.InputOrZeroDoubleRegister(index);
      __ Fst_d(ft, operand, &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Dbar: {
      __ dbar(MacroAssemblerBase::kDbarFull);
      break;
    }
    case kLoong64Push:
      if (instr->InputAt(0)->IsFPRegister()) {
        __ Fst_d(i.InputDoubleRegister(0), MemOperand(sp, -kDoubleSize));
        __ Sub_d(sp, sp, Operand(kDoubleSize));
        frame_access_state()->IncreaseSPDelta(kDoubleSize / kSystemPointerSize);
      } else {
        __ Push(i.InputRegister(0));
        frame_access_state()->IncreaseSPDelta(1);
      }
      break;
    case kLoong64Peek: {
      int reverse_slot = i.InputInt32(0);
      int offset =
          FrameSlotToFPOffset(frame()->GetTotalFrameSlotCount() - reverse_slot);
      if (instr->OutputAt(0)->IsFPRegister()) {
        LocationOperand* op = LocationOperand::cast(instr->OutputAt(0));
        if (op->representation() == MachineRepresentation::kFloat64) {
          __ Fld_d(i.OutputDoubleRegister(), MemOperand(fp, offset));
        } else if (op->representation() == MachineRepresentation::kFloat32) {
          __ Fld_s(i.OutputSingleRegister(0), MemOperand(fp, offset));
        } else {
          DCHECK_EQ(MachineRepresentation::kSimd128, op->representation());
          __ Vld(i.OutputSimd128Register(), MemOperand(fp, offset));
        }
      } else {
        if (Is32BitOperand(instr->OutputAt(0))) {
          // Like AssembleMove, use a sign-extending load for 32-bit slots so
          // that the register keeps the loong64 sign-extension invariant.
          __ Ld_w(i.OutputRegister(0), MemOperand(fp, offset));
        } else {
          __ Ld_d(i.OutputRegister(0), MemOperand(fp, offset));
        }
      }
      break;
    }
    case kLoong64StackClaim: {
      __ Sub_d(sp, sp, Operand(i.InputInt32(0)));
      frame_access_state()->IncreaseSPDelta(i.InputInt32(0) /
                                            kSystemPointerSize);
      break;
    }
    case kLoong64Poke: {
      if (instr->InputAt(0)->IsFPRegister()) {
        if (instr->InputAt(0)->IsSimd128Register()) {
          CpuFeatureScope lsx_scope(masm(), LSX);
          __ Vst(i.InputSimd128Register(0), MemOperand(sp, i.InputInt32(1)));
        } else {
          __ Fst_d(i.InputDoubleRegister(0), MemOperand(sp, i.InputInt32(1)));
        }
      } else {
        __ St_d(i.InputOrZeroRegister(0), MemOperand(sp, i.InputInt32(1)));
      }
      break;
    }
    case kLoong64ByteSwap64: {
      __ ByteSwap(i.OutputRegister(0), i.InputRegister(0), 8);
      break;
    }
    case kLoong64ByteSwap32: {
      __ ByteSwap(i.OutputRegister(0), i.InputRegister(0), 4);
      break;
    }
    case kAtomicLoadInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_b);
      break;
    case kAtomicLoadUint8:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_bu);
      break;
    case kAtomicLoadInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_h);
      break;
    case kAtomicLoadUint16:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_hu);
      break;
    case kAtomicLoadWord32:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_w);
      break;
    case kLoong64Word64AtomicLoadUint32:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_wu);
      break;
    case kLoong64Word64AtomicLoadUint64:
      ASSEMBLE_ATOMIC_LOAD_INTEGER(Ld_d);
      break;
    case kAtomicStoreWord8:
      ASSEMBLE_ATOMIC_STORE_INTEGER(St_b);
      break;
    case kAtomicStoreWord16:
      ASSEMBLE_ATOMIC_STORE_INTEGER(St_h);
      break;
    case kAtomicStoreWord32: {
      Register value = i.InputOrZeroRegister(2);
      if (AtomicMemoryOrderField::decode(opcode) ==
          AtomicMemoryOrder::kSeqCst) {
        // A seq_cst store is a single full-barrier amswap; zero_reg discards
        // the old value.
        UseScratchRegisterScope temps(masm());
        Register addr = temps.Acquire();
        __ Add_d(addr, i.InputRegister(0), i.InputOperand(1));
        trap_pc = __ pc_offset();
        __ amswap_db_w(zero_reg, value, addr);
      } else {
        MemOperand mem = i.MemoryOperand();
        __ dbar(MacroAssemblerBase::kDbarStoreRelease);
        __ St_w(value, mem, &trap_pc);
      }
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64Word64AtomicStoreWord64: {
      Register value = i.InputOrZeroRegister(2);
      if (AtomicMemoryOrderField::decode(opcode) ==
          AtomicMemoryOrder::kSeqCst) {
        // A seq_cst store is a single full-barrier amswap; zero_reg discards
        // the old value.
        UseScratchRegisterScope temps(masm());
        Register addr = temps.Acquire();
        __ Add_d(addr, i.InputRegister(0), i.InputOperand(1));
        trap_pc = __ pc_offset();
        __ amswap_db_d(zero_reg, value, addr);
      } else {
        MemOperand mem = i.MemoryOperand();
        __ dbar(MacroAssemblerBase::kDbarStoreRelease);
        __ St_d(value, mem, &trap_pc);
      }
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kAtomicExchangeInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, true, 8, 32);
      break;
    case kAtomicExchangeUint8:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, false, 8, 32);
          break;
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_d, Sc_d, false, 8, 64);
          break;
      }
      break;
    case kAtomicExchangeInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, true, 16, 32);
      break;
    case kAtomicExchangeUint16:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, false, 16, 32);
          break;
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT(Ll_d, Sc_d, false, 16, 64);
          break;
      }
      break;
    case kAtomicExchangeWord32: {
      // i64.atomic.rmw32.* is a 4-byte RMW whose result is an i64, so the old
      // 32-bit value has to be zero-extended. For i32.atomic.rmw.* the am*.w
      // result is already sign-extended, which is what a Word32 value must be.
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      UseScratchRegisterScope temps(masm());
      Register temp = temps.Acquire();
      __ add_d(temp, i.InputRegister(0), i.InputRegister(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amswap_db_w(i.OutputRegister(0), i.InputRegister(2), temp);
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kLoong64Word64AtomicExchangeUint64: {
      UseScratchRegisterScope temps(masm());
      Register temp = temps.Acquire();
      __ add_d(temp, i.InputRegister(0), i.InputRegister(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amswap_db_d(i.OutputRegister(0), i.InputRegister(2), temp);
      break;
    }
    case kAtomicExchangeWithWriteBarrier: {
      UseScratchRegisterScope temps(masm());
      Register temp = temps.Acquire();
      __ add_d(temp, i.InputRegister(0), i.InputRegister(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      if constexpr (COMPRESS_POINTERS_BOOL) {
        __ amswap_db_w(i.OutputRegister(), i.InputRegister(2), temp);
        __ Bstrpick_d(i.OutputRegister(), i.OutputRegister(), 31, 0);
        __ Or(i.OutputRegister(), i.OutputRegister(),
              kPtrComprCageBaseRegister);
      } else {
        __ amswap_db_d(i.OutputRegister(), i.InputRegister(2), temp);
      }
      if (v8_flags.disable_write_barriers) break;
      // Emit the write barrier.
      Register object = i.InputRegister(0);
      Register offset = i.InputRegister(1);
      Register value = i.InputRegister(2);
      auto ool = zone()->New<OutOfLineRecordWrite>(
          this, object, Operand(offset), value, RecordWriteMode::kValueIsAny,
          DetermineStubCallMode());
      __ JumpIfSmi(value, ool->exit());
      __ CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask,
                       ne, ool->entry());
      __ bind(ool->exit());
      break;
    }
    case kAtomicCompareExchangeInt8:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, true, 8, 32);
      break;
    case kAtomicCompareExchangeUint8:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, false, 8,
                                                       32);
          break;
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_d, Sc_d, false, 8,
                                                       64);
          break;
      }
      break;
    case kAtomicCompareExchangeInt16:
      DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32);
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, true, 16, 32);
      break;
    case kAtomicCompareExchangeUint16:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_w, Sc_w, false, 16,
                                                       32);
          break;
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_d, Sc_d, false, 16,
                                                       64);
          break;
      }
      break;
    case kAtomicCompareExchangeWord32:
      switch (AtomicWidthField::decode(opcode)) {
        case AtomicWidth::kWord32:
          // ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER use temp0, temp1.
          __ add_d(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));
          __ slli_w(i.TempRegister(2), i.InputRegister(2), 0);
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(
              Ll_w, Sc_w, i.TempRegister(2), i.InputRegister(3),
              i.OutputRegister(0));
          break;
        case AtomicWidth::kWord64:
          ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT(Ll_d, Sc_d, false, 32,
                                                       64);
          break;
      }
      break;
    case kLoong64Word64AtomicCompareExchangeUint64:
      // ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER use temp0, temp1.
      __ add_d(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));
      ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER(Ll_d, Sc_d, i.InputRegister(2),
                                               i.InputRegister(3),
                                               i.OutputRegister(0));
      break;
    case kAtomicCompareExchangeWithWriteBarrier: {
      Register expect_value = i.InputRegister(2);
      Register new_value = i.InputRegister(3);
      Register out_value = i.OutputRegister(0);
      Label exit;
      __ add_d(i.TempRegister(0), i.InputRegister(0), i.InputRegister(1));
      if constexpr (COMPRESS_POINTERS_BOOL) {
        Label compare_exchange;
        expect_value = i.TempRegister(2);
        __ slli_w(expect_value, i.InputRegister(2), 0);
        __ bind(&compare_exchange);
        __ Ll_w(out_value, MemOperand(i.TempRegister(0), 0), &trap_pc);
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
        __ BranchShort(&exit, ne, expect_value, Operand(out_value));
        __ mov(i.TempRegister(1), new_value);
        __ Sc_w(i.TempRegister(1), MemOperand(i.TempRegister(0), 0));
        __ BranchShort(&compare_exchange, eq, i.TempRegister(1),
                       Operand(zero_reg));
      } else {
        Label compare_exchange;
        __ bind(&compare_exchange);
        __ Ll_d(out_value, MemOperand(i.TempRegister(0), 0), &trap_pc);
        RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
        __ BranchShort(&exit, ne, expect_value, Operand(out_value));
        __ mov(i.TempRegister(1), new_value);
        __ Sc_d(i.TempRegister(1), MemOperand(i.TempRegister(0), 0));
        __ BranchShort(&compare_exchange, eq, i.TempRegister(1),
                       Operand(zero_reg));
      }
      if (!v8_flags.disable_write_barriers) {
        // Emit the write barrier.
        Register object = i.InputRegister(0);
        Register offset = i.InputRegister(1);
        auto ool = zone()->New<OutOfLineRecordWrite>(
            this, object, Operand(offset), new_value,
            RecordWriteMode::kValueIsAny, DetermineStubCallMode());
        __ JumpIfSmi(new_value, ool->exit());
        __ CheckPageFlag(object,
                         MemoryChunk::kPointersFromHereAreInterestingMask, ne,
                         ool->entry());
        __ bind(ool->exit());
      }
      __ bind(&exit);
      __ dbar(MacroAssemblerBase::kDbarLoadAcquire);

      if constexpr (COMPRESS_POINTERS_BOOL) {
        __ Bstrpick_d(out_value, out_value, 31, 0);
        __ Or(out_value, out_value, kPtrComprCageBaseRegister);
      }
      break;
    }
#define ATOMIC_BINOP_CASE(op, inst32, inst64)                          \
  case kAtomic##op##Int8:                                              \
    DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32); \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll_w, Sc_w, true, 8, inst32, 32);        \
    break;                                                             \
  case kAtomic##op##Uint8:                                             \
    switch (AtomicWidthField::decode(opcode)) {                        \
      case AtomicWidth::kWord32:                                       \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll_w, Sc_w, false, 8, inst32, 32);   \
        break;                                                         \
      case AtomicWidth::kWord64:                                       \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll_d, Sc_d, false, 8, inst64, 64);   \
        break;                                                         \
    }                                                                  \
    break;                                                             \
  case kAtomic##op##Int16:                                             \
    DCHECK_EQ(AtomicWidthField::decode(opcode), AtomicWidth::kWord32); \
    ASSEMBLE_ATOMIC_BINOP_EXT(Ll_w, Sc_w, true, 16, inst32, 32);       \
    break;                                                             \
  case kAtomic##op##Uint16:                                            \
    switch (AtomicWidthField::decode(opcode)) {                        \
      case AtomicWidth::kWord32:                                       \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll_w, Sc_w, false, 16, inst32, 32);  \
        break;                                                         \
      case AtomicWidth::kWord64:                                       \
        ASSEMBLE_ATOMIC_BINOP_EXT(Ll_d, Sc_d, false, 16, inst64, 64);  \
        break;                                                         \
    }                                                                  \
    break;
      ATOMIC_BINOP_CASE(Add, Add_w, Add_d)
      ATOMIC_BINOP_CASE(Sub, Sub_w, Sub_d)
      ATOMIC_BINOP_CASE(And, And, And)
      ATOMIC_BINOP_CASE(Or, Or, Or)
      ATOMIC_BINOP_CASE(Xor, Xor, Xor)
#undef ATOMIC_BINOP_CASE
    case kAtomicAddWord32: {
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amadd_db_w(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kAtomicSubWord32: {
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      __ Sub_w(scratch, zero_reg, Operand(i.InputRegister(2)));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amadd_db_w(i.OutputRegister(0), scratch, i.TempRegister(0));
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kAtomicAndWord32: {
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amand_db_w(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kAtomicOrWord32: {
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amor_db_w(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kAtomicXorWord32: {
      const bool rmw32_on_i64 =
          AtomicWidthField::decode(opcode) == AtomicWidth::kWord64;
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amxor_db_w(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      if (rmw32_on_i64) {
        __ Bstrpick_d(i.OutputRegister(0), i.OutputRegister(0), 31, 0);
      }
      break;
    }
    case kLoong64Word64AtomicAddUint64:
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amadd_db_d(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      break;
    case kLoong64Word64AtomicSubUint64: {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      __ Sub_d(scratch, zero_reg, Operand(i.InputRegister(2)));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amadd_db_d(i.OutputRegister(0), scratch, i.TempRegister(0));
      break;
    }
    case kLoong64Word64AtomicAndUint64:
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amand_db_d(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      break;
    case kLoong64Word64AtomicOrUint64:
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amor_db_d(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      break;
    case kLoong64Word64AtomicXorUint64:
      __ Add_d(i.TempRegister(0), i.InputRegister(0), i.InputOperand(1));
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, __ pc_offset());
      __ amxor_db_d(i.OutputRegister(0), i.InputRegister(2), i.TempRegister(0));
      break;
    /* SIMDS128 */
    case kLoong64S128St: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ Vst(i.InputSimd128Register(2), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64S128Ld: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ Vld(i.OutputSimd128Register(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64S128And: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vand_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64S128Or: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vor_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
               i.InputSimd128Register(1));
      break;
    }
    case kLoong64S128Xor: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64S128Not: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vnor_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64S128Select: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vbitsel_v(i.OutputSimd128Register(), i.InputSimd128Register(2),
                   i.InputSimd128Register(1), i.InputSimd128Register(0));
      break;
    }
    case kLoong64S128AndNot: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vandn_v(dst, src1, src0);
      break;
    }
    case kLoong64S128OrNot: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vorn_v(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64S128AllOnes: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vseq_d(dst, dst, dst);
      break;
    }
    case kLoong64S128Zero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vxor_v(dst, dst, dst);
      break;
    }
    case kLoong64S128LoadSplat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      LSXSize sz = LaneSizeToLSXSize(LaneSizeField::decode(instr->opcode()));
      __ LoadSplat(sz, i.OutputSimd128Register(), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64S128Load8x8S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_h_b(dst, dst, 0);
      break;
    }
    case kLoong64S128Load8x8U: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_hu_bu(dst, dst, 0);
      break;
    }
    case kLoong64S128Load16x4S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_w_h(dst, dst, 0);
      break;
    }
    case kLoong64S128Load16x4U: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_wu_hu(dst, dst, 0);
      break;
    }
    case kLoong64S128Load32x2S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_d_w(dst, dst, 0);
      break;
    }
    case kLoong64S128Load32x2U: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ Fld_d(FPURegister::from_code(dst.code()), i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vsllwil_du_wu(dst, dst, 0);
      break;
    }
    case kLoong64S128Load32Zero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      Simd128Register dst = i.OutputSimd128Register();
      __ vxor_v(dst, dst, dst);
      __ Ld_wu(TmpReg, i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vinsgr2vr_w(dst, TmpReg, 0);
      break;
    }
    case kLoong64S128Load64Zero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      Simd128Register dst = i.OutputSimd128Register();
      __ vxor_v(dst, dst, dst);
      __ Ld_d(TmpReg, i.MemoryOperand(), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      __ vinsgr2vr_d(dst, TmpReg, 0);
      break;
    }
    case kLoong64S128LoadLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      LSXSize sz = LaneSizeToLSXSize(LaneSizeField::decode(instr->opcode()));
      __ LoadLane(sz, dst, i.InputUint8(1), i.MemoryOperand(2), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64S128StoreLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register src = i.InputSimd128Register(0);
      LSXSize sz = LaneSizeToLSXSize(LaneSizeField::decode(instr->opcode()));
      __ StoreLane(sz, src, i.InputUint8(1), i.MemoryOperand(2), &trap_pc);
      RecordTrapInfoIfNeeded(zone(), this, opcode, instr, trap_pc);
      break;
    }
    case kLoong64S128Const: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      Simd128Register dst = i.OutputSimd128Register();
      uint64_t imm1 = make_uint64(i.InputUint32(1), i.InputUint32(0));
      uint64_t imm2 = make_uint64(i.InputUint32(3), i.InputUint32(2));
      __ li(TmpReg, imm1);
      __ vreplgr2vr_d(dst, TmpReg);
      if (imm1 != imm2) {
        __ li(TmpReg, imm2);
        __ vinsgr2vr_d(dst, TmpReg, 1);
      }
      break;
    }
    case kLoong64V128AnyTrue: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Label all_false;
      __ li(dst, 0l);
      __ BranchLSX(&all_false, LSX_BRANCH_V, all_zero,
                   i.InputSimd128Register(0));
      __ li(dst, 1);
      __ bind(&all_false);
      break;
    }
    /* SIMDS32x4 */
    case kLoong64S32x4PackEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickev_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4PackOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickod_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4InterleaveEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackev_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4InterleaveOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackod_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4InterleaveRight: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvl_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4InterleaveLeft: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvh_w(dst, src1, src0);
      break;
    }
    case kLoong64S32x4Shuffle: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1),
                      reg_idx = i.TempSimd128Register(0),
                      tmpmask = i.TempSimd128Register(1);
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      int32_t shuffle = i.InputInt32(2);
      if (src0 == src1) {
        // Unary S32x4 shuffles are handled with shf.w instruction
        unsigned lane = shuffle & 0xFF;
        if (v8_flags.debug_code) {
          // range of all four lanes, for unary instruction,
          // should belong to the same range, which can be one of these:
          // [0, 3] or [4, 7]
          if (lane >= 4) {
            int32_t shuffle_helper = shuffle;
            for (int i = 0; i < 4; ++i) {
              lane = shuffle_helper & 0xFF;
              CHECK_GE(lane, 4);
              shuffle_helper >>= 8;
            }
          }
        }
        uint32_t i8 = 0;
        for (int i = 0; i < 4; i++) {
          lane = shuffle & 0xFF;
          if (lane >= 4) {
            lane -= 4;
          }
          DCHECK_GT(4, lane);
          i8 |= lane << (2 * i);
          shuffle >>= 8;
        }
        __ vshuf4i_w(dst, src0, i8);
      } else {
        // For binary shuffles use vshf.w instruction
        if (dst == src0) {
          __ Vmove(kSimd128ScratchReg, src0);
          src0 = kSimd128ScratchReg;
        } else if (dst == src1) {
          __ Vmove(kSimd128ScratchReg, src1);
          src1 = kSimd128ScratchReg;
        }

        __ li(TmpReg, i.InputInt32(2));
        __ vinsgr2vr_w(dst, TmpReg, 0);
        __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
        __ vilvl_b(dst, kSimd128RegZero, dst);
        __ vilvl_h(dst, kSimd128RegZero, dst);
        __ vxor_v(reg_idx, kSimd128RegZero, kSimd128RegZero);
        __ vxor_v(tmpmask, kSimd128RegZero, kSimd128RegZero);
        __ vbitseti_w(reg_idx, reg_idx, 6);
        __ vbitseti_w(reg_idx, reg_idx, 7);
        __ vand_v(reg_idx, dst, reg_idx);
        __ vseq_w(tmpmask, reg_idx, tmpmask);
        __ vshuf_w(dst, src1, src0);
        __ vand_v(dst, dst, tmpmask);
      }
      break;
    }
    /* SIMDS16x8 */
    case kLoong64S16x8InterleaveRight: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvl_h(dst, src1, src0);
      break;
    }
    case kLoong64S16x8InterleaveLeft: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvh_h(dst, src1, src0);
      break;
    }
    case kLoong64S16x8InterleaveEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackev_h(dst, src1, src0);
      break;
    }
    case kLoong64S16x8InterleaveOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackod_h(dst, src1, src0);
      break;
    }
    case kLoong64S16x8PackEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickev_h(dst, src1, src0);
      break;
    }
    case kLoong64S16x8PackOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickod_h(dst, src1, src0);
      break;
    }
    /* SIMDS8x16 */
    case kLoong64S8x16Concat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register tmp = kSimd128ScratchReg;
      DCHECK(dst == i.InputSimd128Register(0));
      __ vbsll_v(tmp, dst, 16 - i.InputInt4(2));
      __ vbsrl_v(dst, i.InputSimd128Register(1), i.InputInt4(2));
      __ vor_v(dst, dst, tmp);
      break;
    }
    case kLoong64S8x16InterleaveRight: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvl_b(dst, src1, src0);
      break;
    }
    case kLoong64S8x16InterleaveLeft: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vilvh_b(dst, src1, src0);
      break;
    }
    case kLoong64S8x16InterleaveEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackev_b(dst, src1, src0);
      break;
    }
    case kLoong64S8x16InterleaveOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpackod_b(dst, src1, src0);
      break;
    }
    case kLoong64S8x16PackEven: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickev_b(dst, src1, src0);
      break;
    }
    case kLoong64S8x16PackOdd: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1);
      __ vpickod_b(dst, src1, src0);
      break;
    }
    /* SIMD: Reverse */
    case kLoong64S16x2Reverse: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vshuf4i_h(i.OutputSimd128Register(), i.InputSimd128Register(0), 0xB1);
      break;
    }
    case kLoong64S16x4Reverse: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vshuf4i_h(i.OutputSimd128Register(), i.InputSimd128Register(0), 0x1B);
      break;
    }
    case kLoong64S8x8Reverse: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vshuf4i_w(kSimd128ScratchReg, i.InputSimd128Register(0), 0xB1);
      __ vshuf4i_b(i.OutputSimd128Register(), kSimd128ScratchReg, 0x1B);
      break;
    }
    case kLoong64S8x4Reverse: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vshuf4i_b(i.OutputSimd128Register(), i.InputSimd128Register(0), 0x1B);
      break;
    }
    case kLoong64S8x2Reverse: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vshuf4i_b(i.OutputSimd128Register(), i.InputSimd128Register(0), 0xB1);
      break;
    }
    /* SIMDF64x2 */
    case kLoong64F64x2Sqrt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfsqrt_d(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F64x2Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      ASSEMBLE_F64X2_ARITHMETIC_BINOP(vfadd_d);
      break;
    }
    case kLoong64F64x2Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      ASSEMBLE_F64X2_ARITHMETIC_BINOP(vfsub_d);
      break;
    }
    case kLoong64F64x2Mul: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      ASSEMBLE_F64X2_ARITHMETIC_BINOP(vfmul_d);
      break;
    }
    case kLoong64F64x2Div: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      ASSEMBLE_F64X2_ARITHMETIC_BINOP(vfdiv_d);
      break;
    }
    case kLoong64F64x2Min: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;

      // If inputs are -0.0. and +0.0, then write -0.0 to scratch1.
      // scratch1 = (src0 == src1) ?  (src0 | src1) : (src1 | src1).
      __ vfcmp_cond_d(CEQ, scratch0, src0, src1);
      __ vbitsel_v(scratch0, src1, src0, scratch0);
      __ vor_v(scratch1, scratch0, src1);
      // scratch0 = isNaN(src0) ? src0 : scratch1.
      __ vfcmp_cond_d(CEQ, scratch0, src0, src0);
      __ vbitsel_v(scratch0, src0, scratch1, scratch0);
      // scratch1 = (src0 < scratch0) ? src0 : scratch0.
      __ vfcmp_cond_d(CLT, scratch1, src0, scratch0);
      __ vbitsel_v(scratch1, scratch0, src0, scratch1);
      // Canonicalize the result.
      __ vfmin_d(dst, scratch1, scratch1);
      break;
    }
    case kLoong64F64x2Max: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;

      // If inputs are -0.0. and +0.0, then write +0.0 to scratch1.
      // scratch1 = (src0 == src1) ?  (src0 & src1) : (src1 & src1).
      __ vfcmp_cond_d(CEQ, scratch0, src0, src1);
      __ vbitsel_v(scratch0, src1, src0, scratch0);
      __ vand_v(scratch1, scratch0, src1);
      // scratch0 = isNaN(src0) ? src0 : scratch1.
      __ vfcmp_cond_d(CEQ, scratch0, src0, src0);
      __ vbitsel_v(scratch0, src0, scratch1, scratch0);
      // scratch1 = (scratch0 < src0) ? src0 : scratch0.
      __ vfcmp_cond_d(CLT, scratch1, scratch0, src0);
      __ vbitsel_v(scratch1, scratch0, src0, scratch1);
      // Canonicalize the result.
      __ vfmax_d(dst, scratch1, scratch1);
      break;
    }
    case kLoong64F64x2Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_d(CEQ, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F64x2Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_d(CUNE, i.OutputSimd128Register(),
                      i.InputSimd128Register(0), i.InputSimd128Register(1));
      break;
    }
    case kLoong64F64x2Lt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_d(CLT, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F64x2Le: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_d(CLE, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F64x2Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      FPURegister input0 = i.InputDoubleRegister(0);
      __ vreplve_d(i.OutputSimd128Register(), input0.toV(), zero_reg);
      break;
    }
    case kLoong64F64x2ExtractLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      FPURegister output = i.OutputDoubleRegister();
      __ vreplvei_d(output.toV(), i.InputSimd128Register(0), i.InputInt8(1));
      break;
    }
    case kLoong64F64x2ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ Move(TmpReg, i.InputDoubleRegister(2));
      __ vinsgr2vr_d(dst, TmpReg, i.InputInt8(1));
      break;
    }
    case kLoong64F64x2Pmin: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register lhs = i.InputSimd128Register(0);
      Simd128Register rhs = i.InputSimd128Register(1);
      // dst = rhs < lhs ? rhs : lhs
      __ vfcmp_cond_d(CLT, dst, rhs, lhs);
      __ vbitsel_v(dst, lhs, rhs, dst);
      break;
    }
    case kLoong64F64x2Pmax: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register lhs = i.InputSimd128Register(0);
      Simd128Register rhs = i.InputSimd128Register(1);
      // dst = lhs < rhs ? rhs : lhs
      __ vfcmp_cond_d(CLT, dst, lhs, rhs);
      __ vbitsel_v(dst, lhs, rhs, dst);
      break;
    }
    case kLoong64F64x2Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vbitclri_d(i.OutputSimd128Register(), i.InputSimd128Register(0), 63);
      break;
    }
    case kLoong64F64x2Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vbitrevi_d(i.OutputSimd128Register(), i.InputSimd128Register(0), 63);
      break;
    }
    case kLoong64F64x2Ceil: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundD(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToPlusInf);
      break;
    }
    case kLoong64F64x2Floor: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundD(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToMinusInf);
      break;
    }
    case kLoong64F64x2Trunc: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundD(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToZero);
      break;
    }
    case kLoong64F64x2NearestInt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundD(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToNearest);
      break;
    }
    case kLoong64F64x2PromoteLowF32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcvtl_d_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F64x2Qfma: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfmadd_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1), i.InputSimd128Register(2));
      break;
    }
    case kLoong64F64x2Qfms: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfnmsub_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1), i.InputSimd128Register(2));
      break;
    }
    /* SIMDF32x4 */
    case kLoong64F32x4Sqrt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfsqrt_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfadd_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfsub_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Mul: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfmul_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Div: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfdiv_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Max: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      // If inputs are -0.0. and +0.0, then write +0.0 to scratch1.
      // scratch1 = (src0 == src1) ?  (src0 & src1) : (src1 & src1).
      __ vfcmp_cond_s(CEQ, scratch0, src0, src1);
      __ vbitsel_v(scratch0, src1, src0, scratch0);
      __ vand_v(scratch1, scratch0, src1);
      // scratch0 = isNaN(src0) ? src0 : scratch1.
      __ vfcmp_cond_s(CEQ, scratch0, src0, src0);
      __ vbitsel_v(scratch0, src0, scratch1, scratch0);
      // scratch1 = (scratch0 < src0) ? src0 : scratch0.
      __ vfcmp_cond_s(CLT, scratch1, scratch0, src0);
      __ vbitsel_v(scratch1, scratch0, src0, scratch1);
      // Canonicalize the result.
      __ vfmax_s(dst, scratch1, scratch1);
      break;
    }
    case kLoong64F32x4Min: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;

      // If inputs are -0.0. and +0.0, then write -0.0 to scratch1.
      // scratch1 = (src0 == src1) ?  (src0 | src1) : (src1 | src1).
      __ vfcmp_cond_s(CEQ, scratch0, src0, src1);
      __ vbitsel_v(scratch0, src1, src0, scratch0);
      __ vor_v(scratch1, scratch0, src1);
      // scratch0 = isNaN(src0) ? src0 : scratch1.
      __ vfcmp_cond_s(CEQ, scratch0, src0, src0);
      __ vbitsel_v(scratch0, src0, scratch1, scratch0);
      // scratch1 = (src0 < scratch0) ? src0 : scratch0.
      __ vfcmp_cond_s(CLT, scratch1, src0, scratch0);
      __ vbitsel_v(scratch1, scratch0, src0, scratch1);
      // Canonicalize the result.
      __ vfmin_s(dst, scratch1, scratch1);
      break;
    }
    case kLoong64F32x4Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_s(CEQ, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_s(CUNE, i.OutputSimd128Register(),
                      i.InputSimd128Register(0), i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Lt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_s(CLT, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Le: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfcmp_cond_s(CLE, i.OutputSimd128Register(), i.InputSimd128Register(0),
                      i.InputSimd128Register(1));
      break;
    }
    case kLoong64F32x4Pmin: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register lhs = i.InputSimd128Register(0);
      Simd128Register rhs = i.InputSimd128Register(1);
      // dst = rhs < lhs ? rhs : lhs
      __ vfcmp_cond_s(CLT, dst, rhs, lhs);
      __ vbitsel_v(dst, lhs, rhs, dst);
      break;
    }
    case kLoong64F32x4Pmax: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register lhs = i.InputSimd128Register(0);
      Simd128Register rhs = i.InputSimd128Register(1);
      // dst = lhs < rhs ? rhs : lhs
      __ vfcmp_cond_s(CLT, dst, lhs, rhs);
      __ vbitsel_v(dst, lhs, rhs, dst);
      break;
    }
    case kLoong64F32x4Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vbitclri_w(i.OutputSimd128Register(), i.InputSimd128Register(0), 31);
      break;
    }
    case kLoong64F32x4Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vbitrevi_w(i.OutputSimd128Register(), i.InputSimd128Register(0), 31);
      break;
    }
    case kLoong64F32x4Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      FPURegister input0 = i.InputSingleRegister(0);
      __ vreplve_w(i.OutputSimd128Register(), input0.toV(), zero_reg);
      break;
    }
    case kLoong64F32x4ExtractLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      FPURegister output = i.OutputSingleRegister();
      __ vreplvei_w(output.toV(), i.InputSimd128Register(0), i.InputInt8(1));
      break;
    }
    case kLoong64F32x4ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      UseScratchRegisterScope temps(masm());
      Register TmpReg = temps.Acquire();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ movfr2gr_s(TmpReg, i.InputSingleRegister(2));
      __ vinsgr2vr_w(dst, TmpReg, i.InputInt8(1));
      break;
    }
    case kLoong64F32x4Ceil: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundW(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToPlusInf);
      break;
    }
    case kLoong64F32x4Floor: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundW(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToMinusInf);
      break;
    }
    case kLoong64F32x4Trunc: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundW(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToZero);
      break;
    }
    case kLoong64F32x4NearestInt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ LSXRoundW(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   kRoundToNearest);
      break;
    }
    case kLoong64F32x4RecipApprox: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfrecip_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4RecipSqrtApprox: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfrsqrt_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4DemoteF64x2Zero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vfcvt_s_d(i.OutputSimd128Register(), kSimd128RegZero,
                   i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4Qfma: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfmadd_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1), i.InputSimd128Register(2));
      break;
    }
    case kLoong64F32x4Qfms: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vfnmsub_s(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1), i.InputSimd128Register(2));
      break;
    }
    /* SIMDF16x8 */

    /* SIMDF8x16 */

    /* SIMDI64x2 */
    case kLoong64I64x2Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vadd_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I64x2Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsub_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I64x2Mul: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmul_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I64x2Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vneg_d(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I64x2Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vseq_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I64x2Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vseq_d(dst, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vnor_v(dst, dst, dst);
      break;
    }
    case kLoong64I64x2GtS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_d(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I64x2GeS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_d(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I64x2Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vreplgr2vr_d(i.OutputSimd128Register(), i.InputRegister(0));
      break;
    }
    case kLoong64I64x2ExtractLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_d(i.OutputRegister(), i.InputSimd128Register(0),
                      i.InputUint32(1));
      break;
    }
    case kLoong64I64x2ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ vinsgr2vr_d(dst, i.InputRegister(2), i.InputInt8(1));
      break;
    }
    case kLoong64I64x2Shl: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_d(kSimd128ScratchReg, i.InputRegister(1));
        __ vsll_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vslli_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I64x2ShrS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_d(kSimd128ScratchReg, i.InputRegister(1));
        __ vsra_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrai_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I64x2ShrU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_d(kSimd128ScratchReg, i.InputRegister(1));
        __ vsrl_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrli_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I64x2Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vadda_d(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 kSimd128RegZero);
      break;
    }
    case kLoong64I64x2AllTrue: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Label all_true;
      __ li(dst, 1);
      __ BranchLSX(&all_true, LSX_BRANCH_D, all_not_zero,
                   i.InputSimd128Register(0));
      __ li(dst, 0l);
      __ bind(&all_true);
      break;
    }
    case kLoong64I64x2BitMask: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      __ vsrli_d(scratch0, src, 63);
      __ vshuf4i_w(scratch1, scratch0, 0x02);
      __ vslli_d(scratch1, scratch1, 1);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vpickve2gr_bu(dst, scratch0, 0);
      break;
    }
    /* SIMDI32x4 */
    case kLoong64I32x4Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vadd_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsub_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4Mul: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmul_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vneg_w(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vseq_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vseq_w(dst, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vnor_v(dst, dst, dst);
      break;
    }
    case kLoong64I32x4GtS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_w(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4GeS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_w(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4GtU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_wu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4GeU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_wu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4MaxS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4MaxU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_wu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4MinS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4MinU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_wu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vreplgr2vr_w(i.OutputSimd128Register(), i.InputRegister(0));
      break;
    }
    case kLoong64I32x4ExtractLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_w(i.OutputRegister(), i.InputSimd128Register(0),
                      i.InputUint32(1));
      break;
    }
    case kLoong64I32x4ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ vinsgr2vr_w(dst, i.InputRegister(2), i.InputInt8(1));
      break;
    }
    case kLoong64I32x4Shl: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_w(kSimd128ScratchReg, i.InputRegister(1));
        __ vsll_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vslli_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I32x4ShrS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_w(kSimd128ScratchReg, i.InputRegister(1));
        __ vsra_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrai_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I32x4ShrU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_w(kSimd128ScratchReg, i.InputRegister(1));
        __ vsrl_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrli_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I32x4Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vadda_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 kSimd128RegZero);
      break;
    }
    case kLoong64I32x4AllTrue: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Label all_true;
      __ li(dst, 1);
      __ BranchLSX(&all_true, LSX_BRANCH_W, all_not_zero,
                   i.InputSimd128Register(0));
      __ li(dst, 0l);
      __ bind(&all_true);
      break;
    }
    case kLoong64I32x4BitMask: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      __ vsrli_w(scratch0, src, 31);
      __ vsrli_d(scratch1, scratch0, 31);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vshuf4i_w(scratch1, scratch0, 0x0E);
      __ vslli_d(scratch1, scratch1, 2);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vpickve2gr_bu(dst, scratch0, 0);
      break;
    }
    case kLoong64I32x4TruncSatF64x2SZero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vftintrz_l_d(kSimd128ScratchReg, i.InputSimd128Register(0));
      __ vsat_d(kSimd128ScratchReg, kSimd128ScratchReg, 31);
      __ vpickev_w(i.OutputSimd128Register(), kSimd128RegZero,
                   kSimd128ScratchReg);
      break;
    }
    case kLoong64I32x4TruncSatF64x2UZero: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vftintrz_lu_d(kSimd128ScratchReg, i.InputSimd128Register(0));
      __ vsat_du(kSimd128ScratchReg, kSimd128ScratchReg, 31);
      __ vpickev_w(i.OutputSimd128Register(), kSimd128RegZero,
                   kSimd128ScratchReg);
      break;
    }
    case kLoong64I32x4DotI16x8S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ Dotp_w(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I32x4DotI8x16AddS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ Dotp_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      __ vhaddw_w_h(i.OutputSimd128Register(), i.OutputSimd128Register(),
                    i.OutputSimd128Register());
      __ vadd_w(i.OutputSimd128Register(), i.OutputSimd128Register(),
                i.InputSimd128Register(2));
      break;
    }
    /* SIMDI16x8 */
    case kLoong64I16x8Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vadd_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8AddSatS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsadd_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8AddSatU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsadd_hu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsub_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8SubSatS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vssub_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8SubSatU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vssub_hu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8Mul: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmul_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8RoundingAverageU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vavgr_hu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                  i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vneg_h(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vseq_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vseq_h(dst, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vnor_v(dst, dst, dst);
      break;
    }
    case kLoong64I16x8GtS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_h(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8GeS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_h(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8GtU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_hu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8GeU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_hu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8MaxS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8MaxU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_hu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8MinS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8MinU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_hu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vreplgr2vr_h(i.OutputSimd128Register(), i.InputRegister(0));
      break;
    }
    case kLoong64I16x8ExtractLaneS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_h(i.OutputRegister(), i.InputSimd128Register(0),
                      i.InputUint32(1));
      break;
    }
    case kLoong64I16x8ExtractLaneU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_hu(i.OutputRegister(), i.InputSimd128Register(0),
                       i.InputUint32(1));
      break;
    }
    case kLoong64I16x8ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ vinsgr2vr_h(dst, i.InputRegister(2), i.InputInt8(1));
      break;
    }
    case kLoong64I16x8Shl: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_h(kSimd128ScratchReg, i.InputRegister(1));
        __ vsll_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vslli_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I16x8ShrS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_h(kSimd128ScratchReg, i.InputRegister(1));
        __ vsra_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrai_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I16x8ShrU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_h(kSimd128ScratchReg, i.InputRegister(1));
        __ vsrl_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrli_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I16x8Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vadda_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 kSimd128RegZero);
      break;
    }
    case kLoong64I16x8AllTrue: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Label all_true;
      __ li(dst, 1);
      __ BranchLSX(&all_true, LSX_BRANCH_H, all_not_zero,
                   i.InputSimd128Register(0));
      __ li(dst, 0l);
      __ bind(&all_true);
      break;
    }
    case kLoong64I16x8BitMask: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      __ vsrli_h(scratch0, src, 15);
      __ vsrli_w(scratch1, scratch0, 15);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vsrli_d(scratch1, scratch0, 30);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vshuf4i_w(scratch1, scratch0, 0x0E);
      __ vslli_d(scratch1, scratch1, 4);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vpickve2gr_bu(dst, scratch0, 0);
      break;
    }
    case kLoong64I16x8DotI8x16S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ Dotp_h(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I16x8Q15MulRSatS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128RegZero;
      Simd128Register scratch1 = kSimd128ScratchReg;
      Simd128Register scratch2 = kSimd128ScratchReg1;
      __ vxor_v(scratch0, scratch0, scratch0);
      __ vbitseti_w(scratch1, scratch0, 14);
      __ vbitseti_w(scratch2, scratch0, 14);
      __ vmaddwod_w_h(scratch1, src0, src1);
      __ vmaddwev_w_h(scratch2, src0, src1);
      __ vssrani_h_w(scratch1, scratch1, 15);
      __ vssrani_h_w(scratch2, scratch2, 15);
      __ vilvl_h(dst, scratch1, scratch2);
      break;
    }
    /* SIMDI8x16 */
    case kLoong64I8x16Add: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vadd_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16AddSatS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsadd_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16AddSatU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsadd_bu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16Sub: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsub_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16SubSatS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vssub_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16SubSatU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vssub_bu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16RoundingAverageU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vavgr_bu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                  i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16Neg: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vneg_b(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16Eq: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vseq_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16Ne: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      __ vseq_b(dst, i.InputSimd128Register(0), i.InputSimd128Register(1));
      __ vnor_v(dst, dst, dst);
      break;
    }
    case kLoong64I8x16GtS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_b(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16GeS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_b(i.OutputSimd128Register(), i.InputSimd128Register(1),
                i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16GtU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vslt_bu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16GeU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vsle_bu(i.OutputSimd128Register(), i.InputSimd128Register(1),
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16MaxS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16MaxU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmax_bu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16MinS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16MinU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vmin_bu(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 i.InputSimd128Register(1));
      break;
    }
    case kLoong64I8x16Splat: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vreplgr2vr_b(i.OutputSimd128Register(), i.InputRegister(0));
      break;
    }
    case kLoong64I8x16ExtractLaneS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_b(i.OutputRegister(), i.InputSimd128Register(0),
                      i.InputUint32(1));
      break;
    }
    case kLoong64I8x16ExtractLaneU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpickve2gr_bu(i.OutputRegister(), i.InputSimd128Register(0),
                       i.InputUint32(1));
      break;
    }
    case kLoong64I8x16ReplaceLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      DCHECK_EQ(dst, i.InputSimd128Register(0));
      __ vinsgr2vr_b(dst, i.InputRegister(2), i.InputInt8(1));
      break;
    }
    case kLoong64I8x16MoveLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      // ui8[7:4]: dest lane. ui8[3:0]: src lane.
      __ vextrins_b(i.OutputSimd128Register(), i.InputSimd128Register(1),
                    (i.InputInt32(3) << 4) | i.InputInt32(2));
      break;
    }
    case kLoong64I16x8MoveLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      // Ditto.
      __ vextrins_h(i.OutputSimd128Register(), i.InputSimd128Register(1),
                    (i.InputInt32(3) << 4) | i.InputInt32(2));
      break;
    }
    case kLoong64I32x4MoveLane:
    case kLoong64F32x4MoveLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      // Ditto.
      __ vextrins_w(i.OutputSimd128Register(), i.InputSimd128Register(1),
                    (i.InputInt32(3) << 4) | i.InputInt32(2));
      break;
    }
    case kLoong64I64x2MoveLane:
    case kLoong64F64x2MoveLane: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      // Ditto.
      __ vextrins_d(i.OutputSimd128Register(), i.InputSimd128Register(1),
                    (i.InputInt32(3) << 4) | i.InputInt32(2));
      break;
    }
    case kLoong64I8x16Shl: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_b(kSimd128ScratchReg, i.InputRegister(1));
        __ vsll_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vslli_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I8x16ShrS: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_b(kSimd128ScratchReg, i.InputRegister(1));
        __ vsra_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrai_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I8x16ShrU: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      if (instr->InputAt(1)->IsRegister()) {
        __ vreplgr2vr_b(kSimd128ScratchReg, i.InputRegister(1));
        __ vsrl_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                  kSimd128ScratchReg);
      } else {
        __ vsrli_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputUint32(1));
      }
      break;
    }
    case kLoong64I8x16Abs: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vadda_b(i.OutputSimd128Register(), i.InputSimd128Register(0),
                 kSimd128RegZero);
      break;
    }
    case kLoong64I8x16Popcnt: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vpcnt_b(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I8x16Shuffle: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      src0 = i.InputSimd128Register(0),
                      src1 = i.InputSimd128Register(1),
                      reg_idx1 = i.TempSimd128Register(0);
      UseScratchRegisterScope temps(masm());
      Register control = temps.Acquire();
      int64_t control_low =
          static_cast<int64_t>(i.InputInt32(3)) << 32 | i.InputInt32(2);
      int64_t control_hi =
          static_cast<int64_t>(i.InputInt32(5)) << 32 | i.InputInt32(4);
      DCHECK_EQ(0, (control_hi | control_low) & 0xE0E0E0E0E0E0E0E0);
      __ li(control, control_low);
      __ vinsgr2vr_d(reg_idx1, control, 0);
      __ li(control, control_hi);
      __ vinsgr2vr_d(reg_idx1, control, 1);
      __ vshuf_b(dst, src1, src0, reg_idx1);
      break;
    }
    case kLoong64I8x16Swizzle: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register(),
                      tbl = i.InputSimd128Register(0),
                      ctl = i.InputSimd128Register(1);
      Simd128Register reg_idx1 = i.TempSimd128Register(0),
                      reg_idx2 = i.TempSimd128Register(1);
      // The value of kSimd128RegZero is invalid, it will be masked in vand_v.
      __ vshuf_b(reg_idx1, kSimd128RegZero, tbl, ctl);
      __ vslei_bu(reg_idx2, ctl, 0xF);
      __ vand_v(dst, reg_idx1, reg_idx2);
      break;
    }
    case kLoong64I8x16AllTrue: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Label all_true;
      __ li(dst, 1);
      __ BranchLSX(&all_true, LSX_BRANCH_B, all_not_zero,
                   i.InputSimd128Register(0));
      __ li(dst, 0l);
      __ bind(&all_true);
      break;
    }
    case kLoong64I8x16BitMask: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Register dst = i.OutputRegister();
      Simd128Register src = i.InputSimd128Register(0);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      __ vsrli_b(scratch0, src, 7);
      __ vsrli_h(scratch1, scratch0, 7);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vsrli_w(scratch1, scratch0, 14);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vsrli_d(scratch1, scratch0, 28);
      __ vor_v(scratch0, scratch0, scratch1);
      __ vshuf4i_w(scratch1, scratch0, 0x0E);
      __ vpackev_b(scratch0, scratch1, scratch0);
      __ vpickve2gr_hu(dst, scratch0, 0);
      break;
    }
    /* SIMD: Convert */
    case kLoong64I8x16SConvertI16x8: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      Simd128Register scratch0 = kSimd128ScratchReg;
      Simd128Register scratch1 = kSimd128ScratchReg1;
      __ vsat_h(scratch0, src0, 7);
      __ vsat_h(scratch1, src1, 7);
      __ vpickev_b(dst, scratch1, scratch0);
      break;
    }
    case kLoong64I8x16UConvertI16x8: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vmax_h(kSimd128ScratchReg, kSimd128RegZero, src0);
      __ vsat_hu(kSimd128ScratchReg, kSimd128ScratchReg, 7);
      __ vmax_h(dst, kSimd128RegZero, src1);
      __ vsat_hu(dst, dst, 7);
      __ vpickev_b(dst, dst, kSimd128ScratchReg);
      break;
    }
    case kLoong64I16x8SConvertI32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      __ vsat_w(kSimd128ScratchReg, src0, 15);
      __ vsat_w(kSimd128ScratchReg1, src1, 15);
      __ vpickev_h(dst, kSimd128ScratchReg1, kSimd128ScratchReg);
      break;
    }
    case kLoong64I16x8UConvertI32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src0 = i.InputSimd128Register(0);
      Simd128Register src1 = i.InputSimd128Register(1);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vmax_w(kSimd128ScratchReg, kSimd128RegZero, src0);
      __ vsat_wu(kSimd128ScratchReg, kSimd128ScratchReg, 15);
      __ vmax_w(dst, kSimd128RegZero, src1);
      __ vsat_wu(dst, dst, 15);
      __ vpickev_h(dst, dst, kSimd128ScratchReg);
      break;
    }
    case kLoong64I16x8SConvertI8x16Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvl_b(kSimd128ScratchReg, src, src);
      __ vslli_h(dst, kSimd128ScratchReg, 8);
      __ vsrai_h(dst, dst, 8);
      break;
    }
    case kLoong64I16x8SConvertI8x16High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvh_b(kSimd128ScratchReg, src, src);
      __ vslli_h(dst, kSimd128ScratchReg, 8);
      __ vsrai_h(dst, dst, 8);
      break;
    }
    case kLoong64I16x8UConvertI8x16Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvl_b(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I16x8UConvertI8x16High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvh_b(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4SConvertF32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vftintrz_w_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4UConvertF32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vftintrz_wu_s(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4SConvertI16x8Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvl_h(kSimd128ScratchReg, src, src);
      __ vslli_w(dst, kSimd128ScratchReg, 16);
      __ vsrai_w(dst, dst, 16);
      break;
    }
    case kLoong64I32x4SConvertI16x8High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvh_h(kSimd128ScratchReg, src, src);
      __ vslli_w(dst, kSimd128ScratchReg, 16);
      __ vsrai_w(dst, dst, 16);
      break;
    }
    case kLoong64I32x4UConvertI16x8Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvl_h(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I32x4UConvertI16x8High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvh_h(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I64x2SConvertI32x4Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvl_w(kSimd128ScratchReg, src, src);
      __ vslli_d(dst, kSimd128ScratchReg, 32);
      __ vsrai_d(dst, dst, 32);
      break;
    }
    case kLoong64I64x2SConvertI32x4High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      Simd128Register dst = i.OutputSimd128Register();
      Simd128Register src = i.InputSimd128Register(0);
      __ vilvh_w(kSimd128ScratchReg, src, src);
      __ vslli_d(dst, kSimd128ScratchReg, 32);
      __ vsrai_d(dst, dst, 32);
      break;
    }
    case kLoong64I64x2UConvertI32x4Low: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvl_w(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64I64x2UConvertI32x4High: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvh_w(i.OutputSimd128Register(), kSimd128RegZero,
                 i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4UConvertI32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vffint_s_wu(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F32x4SConvertI32x4: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vffint_s_w(i.OutputSimd128Register(), i.InputSimd128Register(0));
      break;
    }
    case kLoong64F64x2ConvertLowI32x4S: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvl_w(kSimd128ScratchReg, kSimd128RegZero,
                 i.InputSimd128Register(0));
      __ vslli_d(kSimd128ScratchReg, kSimd128ScratchReg, 32);
      __ vsrai_d(kSimd128ScratchReg, kSimd128ScratchReg, 32);
      __ vffint_d_l(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kLoong64F64x2ConvertLowI32x4U: {
      CpuFeatureScope lsx_scope(masm(), LSX);
      __ vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero);
      __ vilvl_w(kSimd128ScratchReg, kSimd128RegZero,
                 i.InputSimd128Register(0));
      __ vffint_d_lu(i.OutputSimd128Register(), kSimd128ScratchReg);
      break;
    }
    case kLoong64ExtAddPairwise: {
      auto dt = static_cast<LSXDataType>(MiscField::decode(instr->opcode()));
      __ ExtAddPairwise(dt, i.OutputSimd128Register(),
                        i.InputSimd128Register(0));
      break;
    }
    case kLoong64ExtMulLow: {
      auto dt = static_cast<LSXDataType>(MiscField::decode(instr->opcode()));
      __ ExtMulLow(dt, i.OutputSimd128Register(), i.InputSimd128Register(0),
                   i.InputSimd128Register(1));
      break;
    }
    case kLoong64ExtMulHigh: {
      auto dt = static_cast<LSXDataType>(MiscField::decode(instr->opcode()));
      __ ExtMulHigh(dt, i.OutputSimd128Register(), i.InputSimd128Register(0),
                    i.InputSimd128Register(1));
      break;
    }
    default:
      UNREACHABLE();
  }
  return kSuccess;
}

#define UNSUPPORTED_COND(opcode, condition)                                    \
  StdoutStream{} << "Unsupported " << #opcode << " condition: \"" << condition \
                 << "\"";                                                      \
  UNIMPLEMENTED();

void AssembleBranchToLabels(CodeGenerator* gen, MacroAssembler* masm,
                            Instruction* instr, FlagsCondition condition,
                            Label* tlabel, Label* flabel, bool fallthru) {
#undef __
#define __ masm->
  MacroAssemblerBase::BlockTrampolinePoolScope block_trampoline_pool(masm);
  Loong64OperandConverter i(gen, instr);

  // LOONG64 does not have condition code flags, so compare and branch are
  // implemented differently than on the other arch's. The compare operations
  // emit loong64 pseudo-instructions, which are handled here by branch
  // instructions that do the actual comparison. Essential that the input
  // registers to compare pseudo-op are not modified before this branch op, as
  // they are tested here.

  if (instr->arch_opcode() == kLoong64Tst) {
    Condition cc = FlagsConditionToConditionTst(condition);
    UseScratchRegisterScope temps(masm);
    Register scratch = temps.Acquire();

    __ Tst(scratch, i.InputRegister(0), i.InputOperand(1));
    __ Branch(tlabel, cc, scratch, Operand(zero_reg));
  } else if (instr->arch_opcode() == kLoong64AddOvf_w ||
             instr->arch_opcode() == kLoong64SubOvf_w) {
    if (!instr->InputAt(1)->IsImmediate()) {
      UseScratchRegisterScope temps(masm);
      Register scratch = temps.Acquire();
      Condition cc = FlagsConditionToConditionOvf(condition);
      __ slli_w(scratch, i.OutputRegister(), 0);
      __ Branch(tlabel, cc, i.OutputRegister(), Operand(scratch));
    } else {
      DCHECK(!AreAliased(i.OutputRegister(), i.InputRegister(0)));
      bool is_add = (instr->arch_opcode() == kLoong64AddOvf_w);
      int64_t imm = i.ToConstant(instr->InputAt(1)).ToInt64();
      // Define mapping from {is_add, imm < 0, is_overflow} to branch condition.
      static const Condition cond_map[2][2][2] = {
          {
              /* Add_w */
              {lt, ge},  // imm>=0: [kOverflow, !kOverflow]
              {gt, le}   // imm<0:  [kOverflow, !kOverflow]
          },
          {
              /* Sub_w */
              {gt, le},  // imm>=0: [kOverflow, !kOverflow]
              {lt, ge}   // imm<0:  [kOverflow, !kOverflow]
          }};
      bool is_overflow = (condition == kOverflow);
      if (imm != 0) {
        Condition cc = cond_map[is_add][imm < 0][is_overflow];
        __ Branch(tlabel, cc, i.OutputRegister(), Operand(i.InputRegister(0)));
      } else if (!is_overflow) {
        __ Branch(tlabel);
      }
    }
  } else if (instr->arch_opcode() == kLoong64AddOvf_d ||
             instr->arch_opcode() == kLoong64SubOvf_d) {
    DCHECK_LE(instr->OutputCount(), 1);
    switch (condition) {
      // Overflow occurs if overflow register is 1.
      case kOverflow:
        __ Branch(tlabel, ne, t8, Operand(zero_reg));
        break;
      case kNotOverflow:
        __ Branch(tlabel, eq, t8, Operand(zero_reg));
        break;
      default:
        UNSUPPORTED_COND(instr->arch_opcode(), condition);
    }
    UseScratchRegisterScope temps(masm);
    temps.Include(t8);
  } else if (instr->arch_opcode() == kLoong64MulOvf_w ||
             instr->arch_opcode() == kLoong64MulOvf_d) {
    DCHECK_LE(instr->OutputCount(), 1);
    // Overflow occurs if overflow register is not zero
    switch (condition) {
      case kOverflow:
        __ Branch(tlabel, ne, t8, Operand(zero_reg));
        break;
      case kNotOverflow:
        __ Branch(tlabel, eq, t8, Operand(zero_reg));
        break;
      default:
        UNSUPPORTED_COND(instr->arch_opcode(), condition);
    }
    UseScratchRegisterScope temps(masm);
    temps.Include(t8);
  } else if (instr->arch_opcode() == kLoong64Cmp32 ||
             instr->arch_opcode() == kLoong64Cmp64) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    __ Branch(tlabel, cc, left, right);
  } else if (instr->arch_opcode() == kLoong64Cmp32Eq) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    UseScratchRegisterScope temps(masm);
    Register scratch = temps.Acquire();
    __ Sub_w(scratch, left, right);
    __ Branch(tlabel, cc, scratch, Operand(zero_reg));
  } else if (instr->arch_opcode() == kArchStackPointerGreaterThan) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    DCHECK((cc == ls) || (cc == hi));
    Register lhs_register = sp;
    uint32_t offset;
    if (gen->ShouldApplyOffsetToStackCheck(instr, &offset)) {
      lhs_register = i.TempRegister(1);
      __ Sub_d(lhs_register, sp, offset);
      // A negative difference means the subtraction underflowed: mask the
      // result to zero so that the unsigned comparison reports the overflow
      // instead of the wrapped value.
      UseScratchRegisterScope temps(masm);
      Register borrow = temps.Acquire();
      __ Slt(borrow, lhs_register, zero_reg);
      __ masknez(lhs_register, lhs_register, borrow);
    }
    __ Branch(tlabel, cc, lhs_register, Operand(i.InputRegister(0)));
  } else if (instr->arch_opcode() == kLoong64Float32Cmp ||
             instr->arch_opcode() == kLoong64Float64Cmp) {
    bool predicate;
    FlagsConditionToConditionCmpFPU(&predicate, condition);
    if (predicate) {
      __ BranchTrueF(tlabel);
    } else {
      __ BranchFalseF(tlabel);
    }
  } else {
    PrintF("AssembleArchBranch Unimplemented arch_opcode: %d\n",
           instr->arch_opcode());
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

void CodeGenerator::AssembleArchConditionalBranch(Instruction* instr,
                                                  BranchInfo* branch) {
  UNREACHABLE();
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
  auto ool = zone()->New<WasmOutOfLineTrap>(this, instr);
  Label* tlabel = ool->entry();
  AssembleBranchToLabels(this, masm(), instr, condition, tlabel, nullptr, true);
}
#endif  // V8_ENABLE_WEBASSEMBLY

// Assembles boolean materializations after an instruction.
void CodeGenerator::AssembleArchBoolean(Instruction* instr,
                                        FlagsCondition condition) {
  Loong64OperandConverter i(this, instr);

  // Materialize a full 64-bit 1 or 0 value. The result register is always the
  // last output of the instruction.
  DCHECK_NE(0u, instr->OutputCount());
  Register result = i.OutputRegister(instr->OutputCount() - 1);
  // Loong64 does not have condition code flags, so compare and branch are
  // implemented differently than on the other arch's. The compare operations
  // emit loong64 pseudo-instructions, which are checked and handled here.

  if (instr->arch_opcode() == kLoong64Tst) {
    Condition cc = FlagsConditionToConditionTst(condition);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ Tst(scratch, i.InputRegister(0), i.InputOperand(1));
    if (cc == eq) {
      __ Sltu(result, scratch, 1);
    } else {
      __ Sltu(result, zero_reg, scratch);
    }
    return;
  } else if (instr->arch_opcode() == kLoong64AddOvf_w ||
             instr->arch_opcode() == kLoong64SubOvf_w) {
    if (!instr->InputAt(1)->IsImmediate()) {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      // Check for overflow creates 1 or 0 for result.
      __ slli_w(scratch, i.OutputRegister(), 0);
      __ xor_(scratch, scratch, i.OutputRegister());
      if (condition == kNotOverflow) {
        __ sltui(result, scratch, 1);
      } else {
        DCHECK(condition == kOverflow);
        __ sltu(result, zero_reg, scratch);
      }
      return;
    }
    DCHECK(!AreAliased(i.OutputRegister(), i.InputRegister(0)));
    bool is_add = (instr->arch_opcode() == kLoong64AddOvf_w);
    int64_t imm = i.ToConstant(instr->InputAt(1)).ToInt64();
    if (imm == 0) {
      __ li(result, condition == kNotOverflow);
      return;
    }
    // Define mapping from {is_add, imm < 0, is_overflow} to branch condition.
    static const Condition cond_map[2][2][2] = {
        {
            /* Add_w */
            {lt, gt},  // imm > 0: [kOverflow, !kOverflow]
            {gt, lt}   // imm < 0:  [kOverflow, !kOverflow]
        },
        {
            /* Sub_w */
            {gt, lt},  // imm > 0: [kOverflow, !kOverflow]
            {lt, gt}   // imm < 0:  [kOverflow, !kOverflow]
        }};
    bool is_overflow = (condition == kOverflow);
    Condition cc = cond_map[is_add][imm < 0][is_overflow];
    if (cc == lt) {
      __ slt(result, i.OutputRegister(), i.InputRegister(0));
    } else {
      __ Sgt(result, i.OutputRegister(), i.InputRegister(0));
    }
    return;
  } else if (instr->arch_opcode() == kLoong64AddOvf_d ||
             instr->arch_opcode() == kLoong64SubOvf_d) {
    UseScratchRegisterScope temps(masm());
    temps.Include(t8);
  } else if (instr->arch_opcode() == kLoong64MulOvf_w ||
             instr->arch_opcode() == kLoong64MulOvf_d) {
    UseScratchRegisterScope temps(masm());
    temps.Include(t8);
  } else if (instr->arch_opcode() == kLoong64Cmp32 ||
             instr->arch_opcode() == kLoong64Cmp64) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    __ CompareWord(cc, result, left, right);
    return;
  } else if (instr->arch_opcode() == kLoong64Cmp32Eq) {
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    __ Sub_w(result, left, right);
    if (condition == kEqual) {
      __ sltui(result, result, 1);
    } else {
      __ sltu(result, zero_reg, result);
    }
    return;
  } else if (instr->arch_opcode() == kLoong64Float64Cmp ||
             instr->arch_opcode() == kLoong64Float32Cmp) {
    bool predicate;
    FlagsConditionToConditionCmpFPU(&predicate, condition);
    {
      __ movcf2gr(result, FCC0);
      if (!predicate) {
        __ xori(result, result, 1);
      }
    }
    return;
  } else if (instr->arch_opcode() == kArchStackPointerGreaterThan) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    DCHECK((cc == ls) || (cc == hi));
    Register lhs_register = sp;
    uint32_t offset;
    if (ShouldApplyOffsetToStackCheck(instr, &offset)) {
      lhs_register = i.TempRegister(1);
      __ Sub_d(lhs_register, sp, offset);
      // A negative difference means the subtraction underflowed: mask the
      // result to zero so that the unsigned comparison reports the overflow
      // instead of the wrapped value.
      UseScratchRegisterScope temps(masm());
      Register borrow = temps.Acquire();
      __ Slt(borrow, lhs_register, zero_reg);
      __ masknez(lhs_register, lhs_register, borrow);
    }
    __ sltu(i.OutputRegister(), i.InputRegister(0), lhs_register);
    if (cc == ls) {
      __ xori(i.OutputRegister(), i.OutputRegister(), 1);
    }
    return;
  } else {
    PrintF("AssembleArchBoolean Unimplemented arch_opcode is : %d\n",
           instr->arch_opcode());
    TRACE("UNIMPLEMENTED code_generator_loong64: %s at line %d\n", __FUNCTION__,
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

void CodeGenerator::AssembleArchBinarySearchSwitch(Instruction* instr) {
  Loong64OperandConverter i(this, instr);
  Register input = i.InputRegister(0);
  std::vector<std::pair<int32_t, Label*>> cases;
  for (size_t index = 2; index < instr->InputCount(); index += 2) {
    cases.push_back({i.InputInt32(index + 0), GetLabel(i.InputRpo(index + 1))});
  }

  UseScratchRegisterScope temps(masm());
  Register scratch = temps.Acquire();
  // The input register may contains dirty data in upper 32 bits, explicitly
  // sign-extend it here.
  __ slli_w(scratch, input, 0);
  AssembleArchBinarySearchSwitchRange(scratch, i.InputRpo(1), cases.data(),
                                      cases.data() + cases.size());
}

void CodeGenerator::AssembleArchTableSwitch(Instruction* instr) {
  Loong64OperandConverter i(this, instr);
  Register input = i.InputRegister(0);
  size_t const case_count = instr->InputCount() - 2;

  UseScratchRegisterScope temps(masm());
  Register scratch = temps.Acquire();
  // The input register may contains dirty data in upper 32 bits, explicitly
  // sign-extend it here.
  __ slli_w(scratch, input, 0);
  __ Branch(GetLabel(i.InputRpo(1)), hs, scratch, Operand(case_count));
  __ GenerateSwitchTable(scratch, case_count, [&i, this](size_t index) {
    return GetLabel(i.InputRpo(index + 2));
  });
}

void CodeGenerator::AssembleArchSelect(Instruction* instr,
                                       FlagsCondition condition) {
  Loong64OperandConverter i(this, instr);
  // The result register is always the last output of the instruction.
  size_t output_index = instr->OutputCount() - 1;
  // We don't know how many inputs were consumed by the condition, so we have to
  // calculate the indices of the last two inputs.
  size_t true_value_index = instr->InputCount() - 2;
  size_t false_value_index = instr->InputCount() - 1;
  Register result = i.OutputRegister(output_index);
  Register v_true = i.InputOrZeroRegister(true_value_index);
  Register v_false = i.InputOrZeroRegister(false_value_index);

  DCHECK(
      LocationOperand::cast(instr->OutputAt(output_index))->representation() ==
      MachineRepresentation::kWord64);

  if (instr->arch_opcode() == kLoong64Tst) {
    DCHECK_GE(instr->InputCount(), 4);
    Condition cc = FlagsConditionToConditionTst(condition);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    if (cc == eq) {
      Register temp = v_true;
      v_true = v_false;
      v_false = temp;
    }
    __ Tst(scratch, i.InputRegister(0), i.InputOperand(1));
    __ SelectWord(result, scratch, v_true, v_false);
    return;
  } else if (instr->arch_opcode() == kLoong64Cmp64 ||
             instr->arch_opcode() == kLoong64Cmp32 ||
             instr->arch_opcode() == kArchStackPointerGreaterThan) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = no_reg;
    Operand right = Operand(0);
    if (instr->arch_opcode() == kArchStackPointerGreaterThan) {
      DCHECK_GE(instr->InputCount(), 3);
      DCHECK((cc == ls) || (cc == hi));
      left = sp;
      right = i.InputOperand(0);
      uint32_t offset;
      if (ShouldApplyOffsetToStackCheck(instr, &offset)) {
        left = i.TempRegister(1);
        __ Sub_d(left, sp, offset);
        // A negative difference means the subtraction underflowed: mask the
        // result to zero so that the unsigned comparison reports the overflow
        // instead of the wrapped value.
        UseScratchRegisterScope temps(masm());
        Register borrow = temps.Acquire();
        __ Slt(borrow, left, zero_reg);
        __ masknez(left, left, borrow);
      }
    } else {
      DCHECK_GE(instr->InputCount(), 4);
      left = i.InputRegister(0);
      right = i.InputOperand(1);
    }
    if (v_true == zero_reg || v_false == zero_reg) {
      if (v_true == zero_reg) {
        v_true = v_false;
        cc = NegateCondition(cc);
      }
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ CompareWord(cc, scratch, left, right);
      __ maskeqz(result, v_true, scratch);
      return;
    } else if (result == v_true || result == v_false) {
      if (result == v_false) {
        v_false = v_true;
        cc = NegateCondition(cc);
      }
      Label done;
      __ Branch(&done, cc, left, right);
      __ Move(result, v_false);
      __ bind(&done);
    } else {
      Label true_label, done;
      __ Branch(&true_label, cc, left, right);
      __ Move(result, v_false);
      __ Branch(&done);
      __ bind(&true_label);
      __ Move(result, v_true);
      __ bind(&done);
    }
    return;
  } else if (instr->arch_opcode() == kLoong64Cmp32Eq) {
    Condition cc = FlagsConditionToConditionCmp(condition);
    Register left = i.InputRegister(0);
    Operand right = i.InputOperand(1);
    UseScratchRegisterScope temps(masm());
    Register scratch1 = temps.Acquire();
    if (cc == eq) {
      Register temp = v_true;
      v_true = v_false;
      v_false = temp;
    }
    __ Sub_w(scratch1, left, right);
    __ SelectWord(result, scratch1, v_true, v_false);
  } else if (instr->arch_opcode() == kLoong64AddOvf_w ||
             instr->arch_opcode() == kLoong64SubOvf_w) {
    DCHECK_GE(instr->InputCount(), 4);
    if (!instr->InputAt(1)->IsImmediate()) {
      Condition cc = FlagsConditionToConditionOvf(condition);
      if (cc == eq) {
        Register temp = v_true;
        v_true = v_false;
        v_false = temp;
        cc = ne;
      }
      UseScratchRegisterScope temps(masm());
      Register scratch1 = temps.Acquire();
      __ slli_w(scratch1, i.OutputRegister(), 0);
      __ xor_(scratch1, scratch1, i.OutputRegister());
      __ SelectWord(result, scratch1, v_true, v_false);
      return;
    }
    DCHECK(!AreAliased(i.OutputRegister(), i.InputRegister(0)));
    bool is_add = (instr->arch_opcode() == kLoong64AddOvf_w);
    int64_t imm = i.ToConstant(instr->InputAt(1)).ToInt64();
    if (imm == 0) {
      if (condition == kOverflow) {
        __ mov(result, v_false);
      } else {
        __ mov(result, v_true);
      }
      return;
    }
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    // Define mapping from {is_add, imm < 0, is_overflow} to branch condition.
    static const Condition cond_map[2][2][2] = {
        {
            /* Add_w */
            {lt, gt},  // imm > 0: [kOverflow, !kOverflow]
            {gt, lt}   // imm < 0:  [kOverflow, !kOverflow]
        },
        {
            /* Sub_w */
            {gt, lt},  // imm > 0: [kOverflow, !kOverflow]
            {lt, gt}   // imm < 0:  [kOverflow, !kOverflow]
        }};
    bool is_overflow = (condition == kOverflow);
    Condition cc = cond_map[is_add][imm < 0][is_overflow];
    if (cc == lt) {
      __ slt(scratch, i.OutputRegister(), i.InputRegister(0));
    } else {
      __ Sgt(scratch, i.OutputRegister(), i.InputRegister(0));
    }
    __ SelectWord(result, scratch, v_true, v_false);
  } else if (instr->arch_opcode() == kLoong64AddOvf_d ||
             instr->arch_opcode() == kLoong64SubOvf_d) {
    DCHECK_GE(instr->InputCount(), 4);
    Register ovf_reg = t8;
    Condition cc = FlagsConditionToConditionOvf(condition);
    if (cc == eq) {
      Register temp = v_true;
      v_true = v_false;
      v_false = temp;
      cc = ne;
    }
    // Overflow occurs if overflow register is 1.
    __ SelectWord(result, ovf_reg, v_true, v_false);
    UseScratchRegisterScope temps(masm());
    temps.Include(t8);
  } else if (instr->arch_opcode() == kLoong64MulOvf_w ||
             instr->arch_opcode() == kLoong64MulOvf_d) {
    DCHECK_GE(instr->InputCount(), 4);
    Condition cc = FlagsConditionToConditionOvf(condition);
    Register ovf_reg = t8;
    if (cc == eq) {
      Register temp = v_true;
      v_true = v_false;
      v_false = temp;
    }
    __ SelectWord(result, ovf_reg, v_true, v_false);
    UseScratchRegisterScope temps(masm());
    temps.Include(t8);
    return;
  } else if (instr->arch_opcode() == kLoong64Float32Cmp ||
             instr->arch_opcode() == kLoong64Float64Cmp) {
    bool predicate;
    FlagsConditionToConditionCmpFPU(&predicate, condition);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    if (!predicate) {
      Register temp = v_true;
      v_true = v_false;
      v_false = temp;
    }
    __ movcf2gr(scratch, FCC0);
    __ SelectWord(result, scratch, v_true, v_false);
    return;
  } else {
    PrintF("AssembleArchSelect Unimplemented arch_opcode is : %d\n",
           instr->arch_opcode());
    TRACE("UNIMPLEMENTED code_generator_loong64: %s at line %d\n", __FUNCTION__,
          __LINE__);
    UNIMPLEMENTED();
  }
}

void CodeGenerator::FinishFrame(Frame* frame) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  const DoubleRegList saves_fpu = call_descriptor->CalleeSavedFPRegisters();
  if (!saves_fpu.is_empty()) {
    int count = saves_fpu.Count();
    DCHECK_EQ(saves_fpu.bits(), kCalleeSavedFPU.bits());
    DCHECK(kCalleeSavedVR.is_empty());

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
#if V8_ENABLE_WEBASSEMBLY
    if (info()->GetOutputStackFrameType() == StackFrame::C_WASM_ENTRY) {
      __ StubPrologue(StackFrame::C_WASM_ENTRY);
      // Reserve stack space for saving the c_entry_fp later.
      __ Sub_d(sp, sp, Operand(kSystemPointerSize));
#else
    // For balance.
    if (false) {
#endif  // V8_ENABLE_WEBASSEMBLY
    } else {
      __ Push(ra, fp);
      __ mov(fp, sp);
    }
  } else if (call_descriptor->IsJSFunctionCall()) {
    __ Prologue();
  } else {
    __ StubPrologue(info()->GetOutputStackFrameType());
#if V8_ENABLE_WEBASSEMBLY
    if (call_descriptor->IsAnyWasmFunctionCall() ||
        call_descriptor->IsWasmImportWrapper() ||
        call_descriptor->IsWasmCapiFunction()) {
      // For import wrappers and C-API functions, this stack slot is only used
      // for printing stack traces in V8. Also, it holds a WasmImportData
      // instead of the trusted instance data, which is taken care of in the
      // frames accessors.
      __ Push(kWasmImplicitArgRegister);
    }
    if (call_descriptor->IsWasmCapiFunction()) {
      // Reserve space for saving the PC later.
      __ Sub_d(sp, sp, Operand(kSystemPointerSize));
    }
#endif  // V8_ENABLE_WEBASSEMBLY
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
    __ Add_d(scratch, sp, expected_frame_size);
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
      UseScratchRegisterScope temps(masm());
      Register stack_limit = temps.Acquire();
      __ LoadStackLimit(stack_limit, StackLimitKind::kRealStackLimit);
      if (stack_space > 0) {
        __ Add_d(stack_limit, stack_limit, Operand(stack_space));
        // A carry means that stack_limit + stack_space wrapped: skip the
        // comparison and fall through to the overflow handler.
        Label carry;
        __ Branch(&carry, ult, stack_limit, Operand(stack_space));
        __ Branch(&done, uge, sp, Operand(stack_limit));
        __ bind(&carry);
      } else {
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
      regs_to_save.set(
          WasmHandleStackOverflowDescriptor::FrameBaseRegister());
      regs_to_save.set(
          WasmHandleStackOverflowDescriptor::ParameterSlotsSizeRegister());

      for (auto reg : wasm::kGpParamRegisters) regs_to_save.set(reg);
      __ MultiPush(regs_to_save);
      DoubleRegList fp_regs_to_save;
      for (auto reg : wasm::kFpParamRegisters) fp_regs_to_save.set(reg);
      __ MultiPushFPUOrLSX(fp_regs_to_save);
      __ li(WasmHandleStackOverflowDescriptor::GapRegister(), stack_space);
      __ Add_d(WasmHandleStackOverflowDescriptor::FrameBaseRegister(), fp,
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
      __ MultiPopFPUOrLSX(fp_regs_to_save);
      __ MultiPop(regs_to_save);
    } else {
      __ Call(static_cast<intptr_t>(Builtin::kWasmStackOverflow),
              RelocInfo::WASM_STUB_CALL);
      // The call does not return, hence we can ignore any references and just
      // define an empty safepoint.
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
  required_slots -= saves_fpu.Count();
  required_slots -= returns;
  if (required_slots > 0) {
    __ Sub_d(sp, sp, Operand(required_slots * kSystemPointerSize));
  }

  if (!saves_fpu.is_empty()) {
    // Save callee-saved FPU registers.
    __ MultiPushFPU(saves_fpu);
    DCHECK_EQ(kNumCalleeSavedFPU, saves_fpu.Count());
    DCHECK(kCalleeSavedVR.is_empty());
  }

  if (!saves.is_empty()) {
    // Save callee-saved registers.
    __ MultiPush(saves);
  }

  if (returns != 0) {
    // Create space for returns.
    __ Sub_d(sp, sp, Operand(returns * kSystemPointerSize));
  }

  for (int spill_slot : frame()->tagged_slots()) {
    FrameOffset offset = frame_access_state()->GetFrameOffset(spill_slot);
    DCHECK(offset.from_frame_pointer());
    __ St_d(zero_reg, MemOperand(fp, offset.offset()));
  }
}

void CodeGenerator::AssembleReturn(InstructionOperand* additional_pop_count) {
  auto call_descriptor = linkage()->GetIncomingDescriptor();

  const int returns = frame()->GetReturnSlotCount();
  if (returns != 0) {
    __ Add_d(sp, sp, Operand(returns * kSystemPointerSize));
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

  Loong64OperandConverter g(this, nullptr);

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
                Operand(static_cast<int64_t>(0)));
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
      __ Ld_d(t0, MemOperand(fp, StandardFrameConstants::kArgCOffset));
    }
    AssembleDeconstructFrame();
  }
  if (drop_jsargs) {
    // We must pop all arguments from the stack (including the receiver). This
    // number of arguments is given by max(1 + argc_reg, parameter_count).
    if (parameter_slots > 1) {
      __ li(t1, parameter_slots);
      __ slt(t2, t0, t1);
      __ Movn(t0, t1, t2);
    }
    __ Alsl_d(sp, t0, sp, kSystemPointerSizeLog2);
  } else if (additional_pop_count->IsImmediate()) {
    int additional_count = g.ToConstant(additional_pop_count).ToInt32();
    __ Drop(parameter_slots + additional_count);
  } else {
    Register pop_reg = g.ToRegister(additional_pop_count);
    __ Drop(parameter_slots);
    __ Alsl_d(sp, pop_reg, sp, kSystemPointerSizeLog2);
  }
  __ Ret();
}

void CodeGenerator::FinishCode() {}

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

  // Reserve space for deoptimization entries, each entry requires two
  // instructions.
  __ BlockTrampolinePoolFor(total_size + kDeoptimizeKindCount * 2);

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

AllocatedOperand CodeGenerator::Push(InstructionOperand* source) {
  auto rep = LocationOperand::cast(source)->representation();
  int new_slots = ElementSizeInPointers(rep);
  Loong64OperandConverter g(this, nullptr);
  int slot_id = frame_access_state()->GetSPSlotCount() - 1 + new_slots;
  AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
  if (source->IsRegister()) {
    __ Push(g.ToRegister(source));
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else if (source->IsStackSlot()) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ Ld_d(scratch, g.ToMemOperand(source));
    __ Push(scratch);
    frame_access_state()->IncreaseSPDelta(new_slots);
  } else {
    // No push instruction for this operand type. Bump the stack pointer and
    // assemble the move.
    __ Sub_d(sp, sp, Operand(new_slots * kSystemPointerSize));
    frame_access_state()->IncreaseSPDelta(new_slots);
    AssembleMove(source, &stack_slot);
  }
  temp_slots_ += new_slots;
  return stack_slot;
}

void CodeGenerator::Pop(InstructionOperand* dest, MachineRepresentation rep) {
  Loong64OperandConverter g(this, nullptr);
  int dropped_slots = ElementSizeInPointers(rep);
  if (dest->IsRegister()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ Pop(g.ToRegister(dest));
  } else if (dest->IsStackSlot()) {
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    __ Pop(scratch);
    __ St_d(scratch, g.ToMemOperand(dest));
  } else {
    int slot_id = frame_access_state()->GetSPSlotCount() - 1;
    AllocatedOperand stack_slot(LocationOperand::STACK_SLOT, rep, slot_id);
    AssembleMove(&stack_slot, dest);
    frame_access_state()->IncreaseSPDelta(-dropped_slots);
    __ Add_d(sp, sp, Operand(dropped_slots * kSystemPointerSize));
  }
  temp_slots_ -= dropped_slots;
  DCHECK_GE(temp_slots_, 0);
}

void CodeGenerator::PopTempStackSlots() {
  if (temp_slots_ > 0) {
    frame_access_state()->IncreaseSPDelta(-temp_slots_);
    __ Add_d(sp, sp, Operand(temp_slots_ * kSystemPointerSize));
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
  temps.Exclude(move_cycle_.scratch_regs);
  temps.ExcludeFp(move_cycle_.scratch_fpregs);
  if (!IsFloatingPoint(rep)) {
    if (temps.hasAvailable()) {
      Register scratch = move_cycle_.temps->Acquire();
      move_cycle_.scratch_reg.emplace(scratch);
    } else if (temps.hasAvailableFp()) {
      // Try to use an FP register if no GP register is available for non-FP
      // moves.
      FPURegister scratch = move_cycle_.temps->AcquireFp();
      move_cycle_.scratch_fpreg.emplace(scratch);
    }
  } else {
    DCHECK(temps.hasAvailableFp());
    FPURegister scratch = move_cycle_.temps->AcquireFp();
    move_cycle_.scratch_fpreg.emplace(scratch);
  }
  temps.Include(move_cycle_.scratch_regs);
  temps.IncludeFp(move_cycle_.scratch_fpregs);
  if (move_cycle_.scratch_reg.has_value()) {
    // A scratch register is available for this rep.
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_reg->code());
    AssembleMove(source, &scratch);
  } else if (move_cycle_.scratch_fpreg.has_value()) {
    // A scratch fp register is available for this rep.
    if (!IsFloatingPoint(rep)) {
      AllocatedOperand scratch(LocationOperand::REGISTER,
                               MachineRepresentation::kFloat64,
                               move_cycle_.scratch_fpreg->code());
      Loong64OperandConverter g(this, nullptr);
      if (source->IsStackSlot()) {
        __ Fld_d(g.ToDoubleRegister(&scratch), g.ToMemOperand(source));
      } else {
        DCHECK(source->IsRegister());
        __ movgr2fr_d(g.ToDoubleRegister(&scratch), g.ToRegister(source));
      }
    } else {
      AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                               move_cycle_.scratch_fpreg->code());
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
    AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                             move_cycle_.scratch_reg->code());
    AssembleMove(&scratch, dest);
  } else if (move_cycle_.scratch_fpreg.has_value()) {
    if (!IsFloatingPoint(rep)) {
      // We used a DoubleRegister to move a non-FP operand, change the
      // representation to correctly interpret the InstructionOperand's code.
      AllocatedOperand scratch(LocationOperand::REGISTER,
                               MachineRepresentation::kFloat64,
                               move_cycle_.scratch_fpreg->code());
      Loong64OperandConverter g(this, nullptr);
      if (dest->IsStackSlot()) {
        __ Fst_d(g.ToDoubleRegister(&scratch), g.ToMemOperand(dest));
      } else {
        DCHECK(dest->IsRegister());
        __ movfr2gr_d(g.ToRegister(dest), g.ToDoubleRegister(&scratch));
      }
    } else {
      AllocatedOperand scratch(LocationOperand::REGISTER, rep,
                               move_cycle_.scratch_fpreg->code());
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
  InstructionOperand* src = &move->source();
  InstructionOperand* dst = &move->destination();
  UseScratchRegisterScope temps(masm());
  if (src->IsConstant() || (src->IsStackSlot() && dst->IsStackSlot())) {
    Register temp = temps.Acquire();
    move_cycle_.scratch_regs.set(temp);
  }
  if (src->IsFPStackSlot() && dst->IsFPStackSlot()) {
    // Floating-point stack-to-stack moves go through a scratch FP register in
    // {AssembleMove}; reserve one so that it cannot be picked as the temporary
    // location of the move cycle.
    DoubleRegister temp = temps.AcquireFp();
    move_cycle_.scratch_fpregs.set(temp);
  }
  if (src->IsAnyStackSlot() || dst->IsAnyStackSlot()) {
    Loong64OperandConverter g(this, nullptr);
    bool src_need_scratch = false;
    bool dst_need_scratch = false;
    if (src->IsStackSlot()) {
      // Doubleword load/store
      MemOperand src_mem = g.ToMemOperand(src);
      src_need_scratch =
          (!is_int16(src_mem.offset()) || (src_mem.offset() & 0b11) != 0) &&
          (!is_int12(src_mem.offset()) && !src_mem.hasIndexReg());
    } else if (src->IsFPStackSlot()) {
      // DoubleWord float-pointing load/store.
      MemOperand src_mem = g.ToMemOperand(src);
      src_need_scratch = !is_int12(src_mem.offset()) && !src_mem.hasIndexReg();
    }
    if (dst->IsStackSlot()) {
      // Doubleword load/store
      MemOperand dst_mem = g.ToMemOperand(dst);
      dst_need_scratch =
          (!is_int16(dst_mem.offset()) || (dst_mem.offset() & 0b11) != 0) &&
          (!is_int12(dst_mem.offset()) && !dst_mem.hasIndexReg());
    } else if (dst->IsFPStackSlot()) {
      // DoubleWord float-pointing load/store.
      MemOperand dst_mem = g.ToMemOperand(dst);
      dst_need_scratch = !is_int12(dst_mem.offset()) && !dst_mem.hasIndexReg();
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
  Loong64OperandConverter g(this, nullptr);
  // Dispatch on the source and destination operand kinds.  Not all
  // combinations are possible.
  if (source->IsRegister()) {
    DCHECK(destination->IsRegister() || destination->IsStackSlot());
    Register src = g.ToRegister(source);
    if (destination->IsRegister()) {
      __ mov(g.ToRegister(destination), src);
    } else {
      __ St_d(src, g.ToMemOperand(destination));
    }
  } else if (source->IsStackSlot()) {
    DCHECK(destination->IsRegister() || destination->IsStackSlot());
    MemOperand src = g.ToMemOperand(source);
    if (destination->IsRegister()) {
      if (Use32BitMove(source, destination)) {
        __ Ld_w(g.ToRegister(destination), src);
      } else {
        __ Ld_d(g.ToRegister(destination), src);
      }
    } else {
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      __ Ld_d(scratch, src);
      __ St_d(scratch, g.ToMemOperand(destination));
    }
  } else if (source->IsConstant()) {
    Constant src = g.ToConstant(source);
    if (destination->IsRegister() || destination->IsStackSlot()) {
      // A relocatable constant (e.g. a Wasm canonical signature id) is a
      // placeholder that is patched later, so it must be materialized even
      // when its value is zero.
      if (destination->IsStackSlot() && RelocInfo::IsNoInfo(src.rmode()) &&
          ((src.type() == Constant::kInt32 && src.ToInt32() == 0) ||
           (src.type() == Constant::kInt64 && src.ToInt64() == 0))) {
        __ St_d(zero_reg, g.ToMemOperand(destination));
        return;
      }
      UseScratchRegisterScope temps(masm());
      Register scratch = temps.Acquire();
      Register dst =
          destination->IsRegister() ? g.ToRegister(destination) : scratch;
      switch (src.type()) {
        case Constant::kInt32:
          __ li(dst, Operand(src.ToInt32(), src.rmode()));
          break;
        case Constant::kFloat32:
          __ li(dst, Operand::EmbeddedNumber(src.ToFloat32()));
          break;
        case Constant::kInt64:
          __ li(dst, Operand(src.ToInt64(), src.rmode()));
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
            __ LoadCompressedRoot(dst, index);
          } else {
            __ li(dst, src_object, RelocInfo::COMPRESSED_EMBEDDED_OBJECT);
          }
          break;
        }
        case Constant::kRpoNumber:
          UNREACHABLE();  // TODO(titzer): loading RPO numbers on LOONG64.
      }
      if (destination->IsStackSlot()) __ St_d(dst, g.ToMemOperand(destination));
    } else if (src.type() == Constant::kFloat32) {
      if (destination->IsFPStackSlot()) {
        MemOperand dst = g.ToMemOperand(destination);
        if (base::bit_cast<int32_t>(src.ToFloat32()) == 0) {
          __ St_d(zero_reg, dst);
        } else {
          UseScratchRegisterScope temps(masm());
          Register scratch = temps.Acquire();
          __ li(scratch, Operand(base::bit_cast<int32_t>(src.ToFloat32())));
          __ St_d(scratch, dst);
        }
      } else {
        DCHECK(destination->IsFPRegister());
        FloatRegister dst = g.ToSingleRegister(destination);
        __ Move(dst, src.ToFloat32());
      }
    } else {
      DCHECK_EQ(Constant::kFloat64, src.type());
      DoubleRegister dst = destination->IsFPRegister()
                               ? g.ToDoubleRegister(destination)
                               : kScratchDoubleReg;
      __ Move(dst, src.ToFloat64().value());
      if (destination->IsFPStackSlot()) {
        __ Fst_d(dst, g.ToMemOperand(destination));
      }
    }
  } else if (source->IsFPRegister()) {
    MachineRepresentation src_rep =
        LocationOperand::cast(source)->representation();
    if (destination->IsFPRegister()) {
      FPURegister src = g.ToDoubleRegister(source);
      FPURegister dst = g.ToDoubleRegister(destination);
      if (src_rep == MachineRepresentation::kSimd128) {
        CpuFeatureScope lsx_scope(masm(), LSX);
        __ Vmove(dst.toV(), src.toV());
      } else {
        __ Move(dst, src);
      }
    } else {
      DCHECK(destination->IsFPStackSlot());
      MemOperand dst = g.ToMemOperand(destination);
      MachineRepresentation dst_rep =
          LocationOperand::cast(destination)->representation();
      MachineRepresentation rep =
          ElementSizeInBytes(dst_rep) < ElementSizeInBytes(src_rep) ? dst_rep
                                                                    : src_rep;
      if (rep == MachineRepresentation::kSimd128) {
        CpuFeatureScope lsx_scope(masm(), LSX);
        __ Vst(g.ToSimd128Register(source), dst);
      } else if (rep == MachineRepresentation::kFloat32) {
        __ Fst_s(g.ToSingleRegister(source), dst);
      } else {
        __ Fst_d(g.ToDoubleRegister(source), dst);
      }
    }
  } else if (source->IsFPStackSlot()) {
    DCHECK(destination->IsFPRegister() || destination->IsFPStackSlot());
    MemOperand src = g.ToMemOperand(source);
    MachineRepresentation src_rep =
        LocationOperand::cast(source)->representation();
    if (destination->IsFPRegister()) {
      if (src_rep == MachineRepresentation::kSimd128) {
        CpuFeatureScope lsx_scope(masm(), LSX);
        __ Vld(g.ToDoubleRegister(destination).toV(), src);
      } else if (src_rep == MachineRepresentation::kFloat32) {
        __ Fld_s(g.ToSingleRegister(destination), src);
      } else {
        __ Fld_d(g.ToDoubleRegister(destination), src);
      }
    } else {
      DCHECK(destination->IsFPStackSlot());
      MemOperand dst = g.ToMemOperand(destination);
      MachineRepresentation dst_rep =
          LocationOperand::cast(destination)->representation();
      MachineRepresentation rep =
          ElementSizeInBytes(dst_rep) < ElementSizeInBytes(src_rep) ? dst_rep
                                                                   : src_rep;
      UseScratchRegisterScope temps(masm());
      FPURegister temp = temps.AcquireFp();
      if (rep == MachineRepresentation::kSimd128) {
        CpuFeatureScope lsx_scope(masm(), LSX);
        __ Vld(temp.toV(), src);
        __ Vst(temp.toV(), dst);
      } else if (rep == MachineRepresentation::kFloat32) {
        __ Fld_s(temp, src);
        __ Fst_s(temp, dst);
      } else {
        __ Fld_d(temp, src);
        __ Fst_d(temp, dst);
      }
    }
  } else {
    UNREACHABLE();
  }
}

void CodeGenerator::AssembleSwap(InstructionOperand* source,
                                 InstructionOperand* destination) {
  Loong64OperandConverter g(this, nullptr);
  // Dispatch on the source and destination operand kinds.  Not all
  // combinations are possible.
  if (source->IsRegister()) {
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    // Register-register.
    Register src = g.ToRegister(source);
    if (destination->IsRegister()) {
      Register dst = g.ToRegister(destination);
      __ Move(scratch, src);
      __ Move(src, dst);
      __ Move(dst, scratch);
    } else {
      DCHECK(destination->IsStackSlot());
      MemOperand dst = g.ToMemOperand(destination);
      __ mov(scratch, src);
      // Like AssembleMove, never load a 32-bit stack slot into a Word32
      // register with a 64-bit load: the register must keep the loong64
      // sign-extension invariant even if the slot's upper half is dirty.
      if (Use32BitMove(source, destination)) {
        __ Ld_w(src, dst);
      } else {
        __ Ld_d(src, dst);
      }
      __ St_d(scratch, dst);
    }
  } else if (source->IsStackSlot()) {
    DCHECK(destination->IsStackSlot());
    // TODO(LOONG_dev): LOONG64 Optimize scratch registers usage
    // Since the Ld instruction may need a scratch reg,
    // we should not use both of the two scratch registers in
    // UseScratchRegisterScope here.
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    FPURegister scratch_d = kScratchDoubleReg;
    MemOperand src = g.ToMemOperand(source);
    MemOperand dst = g.ToMemOperand(destination);
    __ Ld_d(scratch, src);
    __ Fld_d(scratch_d, dst);
    __ St_d(scratch, dst);
    __ Fst_d(scratch_d, src);
  } else if (source->IsFPRegister()) {
    MachineRepresentation rep = LocationOperand::cast(source)->representation();
    if (rep == MachineRepresentation::kSimd128) {
      CpuFeatureScope lsx_scope(masm(), LSX);
      VRegister temp = kSimd128ScratchReg;
      VRegister src = g.ToSimd128Register(source);
      if (destination->IsSimd128Register()) {
        VRegister dst = g.ToSimd128Register(destination);
        __ Vmove(temp, src);
        __ Vmove(src, dst);
        __ Vmove(dst, temp);
      } else {
        DCHECK(destination->IsSimd128StackSlot());
        MemOperand dst = g.ToMemOperand(destination);
        __ Vmove(temp, src);
        __ Vld(src, dst);
        __ Vst(temp, dst);
      }
    } else {
      FPURegister scratch_d = kScratchDoubleReg;
      FPURegister src = g.ToDoubleRegister(source);
      if (destination->IsFPRegister()) {
        FPURegister dst = g.ToDoubleRegister(destination);
        __ Move(scratch_d, src);
        __ Move(src, dst);
        __ Move(dst, scratch_d);
      } else {
        DCHECK(destination->IsFPStackSlot());
        MemOperand dst = g.ToMemOperand(destination);
        __ Move(scratch_d, src);
        __ Fld_d(src, dst);
        __ Fst_d(scratch_d, dst);
      }
    }
  } else if (source->IsFPStackSlot()) {
    DCHECK(destination->IsFPStackSlot());
    UseScratchRegisterScope temps(masm());
    Register scratch = temps.Acquire();
    MemOperand src0 = g.ToMemOperand(source);
    MemOperand dst0 = g.ToMemOperand(destination);
    MachineRepresentation rep = LocationOperand::cast(source)->representation();
    if (rep == MachineRepresentation::kSimd128) {
      CpuFeatureScope lsx_scope(masm(), LSX);
      VRegister scratch_v1 = temps.AcquireFp().toV();
      VRegister scratch_v2 = temps.AcquireFp().toV();
      __ Vld(scratch_v1, dst0);
      __ Vld(scratch_v2, src0);
      __ Vst(scratch_v1, src0);
      __ Vst(scratch_v2, dst0);
    } else {
      FPURegister scratch_d = kScratchDoubleReg;
      __ Fld_d(scratch_d, src0);
      __ Ld_d(scratch, dst0);
      __ Fst_d(scratch_d, dst0);
      __ St_d(scratch, src0);
    }
  } else {
    // No other combinations are possible.
    UNREACHABLE();
  }
}

void CodeGenerator::AssembleJumpTable(base::Vector<Label*> targets) {
  // On 64-bit LOONG64 we emit the jump tables inline.
  UNREACHABLE();
}

#undef ASSEMBLE_ATOMIC_LOAD_INTEGER
#undef ASSEMBLE_ATOMIC_STORE_INTEGER
#undef ASSEMBLE_ATOMIC_BINOP_EXT
#undef ASSEMBLE_ATOMIC_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_EXCHANGE_INTEGER_EXT
#undef ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER
#undef ASSEMBLE_ATOMIC_COMPARE_EXCHANGE_INTEGER_EXT
#undef ASSEMBLE_IEEE754_BINOP
#undef ASSEMBLE_IEEE754_UNOP
#undef ASSEMBLE_F64X2_ARITHMETIC_BINOP

#undef TRACE
#undef __

}  // namespace compiler
}  // namespace internal
}  // namespace v8
