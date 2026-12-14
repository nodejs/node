// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "src/codegen/riscv/base-constants-riscv.h"

#include "src/codegen/riscv/constants-riscv.h"
#include "src/execution/simulator.h"

namespace v8 {
namespace internal {

// -----------------------------------------------------------------------------
// Registers.

// These register names are defined in a way to match the native disassembler
// formatting. See for example the command "objdump -d <binary file>".
const char* Registers::names_[kNumSimuRegisters] = {
    "zero_reg", "ra", "sp", "gp", "tp",  "t0",  "t1", "t2", "fp", "s1", "a0",
    "a1",       "a2", "a3", "a4", "a5",  "a6",  "a7", "s2", "s3", "s4", "s5",
    "s6",       "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6", "pc"};

// List of alias names which can be used when referring to RISC-V registers.
const Registers::RegisterAlias Registers::aliases_[] = {
    {0, "zero"},
    {33, "pc"},
    {8, "s0"},
    {8, "s0_fp"},
    {kInvalidRegister, nullptr}};

const char* Registers::Name(int reg) {
  const char* result;
  if ((0 <= reg) && (reg < kNumSimuRegisters)) {
    result = names_[reg];
  } else {
    result = "noreg";
  }
  return result;
}

int Registers::Number(const char* name) {
  // Look through the canonical names.
  for (int i = 0; i < kNumSimuRegisters; i++) {
    if (strcmp(names_[i], name) == 0) {
      return i;
    }
  }

  // Look through the alias names.
  int i = 0;
  while (aliases_[i].reg != kInvalidRegister) {
    if (strcmp(aliases_[i].name, name) == 0) {
      return aliases_[i].reg;
    }
    i++;
  }

  // No register with the reguested name found.
  return kInvalidRegister;
}

/*
const char* FPURegisters::names_[kNumFPURegisters] = {
    "f0",  "f1",  "f2",  "f3",  "f4",  "f5",  "f6",  "f7",  "f8",  "f9",  "f10",
    "f11", "f12", "f13", "f14", "f15", "f16", "f17", "f18", "f19", "f20", "f21",
    "f22", "f23", "f24", "f25", "f26", "f27", "f28", "f29", "f30", "f31"};
*/
const char* FPURegisters::names_[kNumFPURegisters] = {
    "ft0", "ft1", "ft2",  "ft3",  "ft4", "ft5", "ft6",  "ft7",
    "fs0", "fs1", "fa0",  "fa1",  "fa2", "fa3", "fa4",  "fa5",
    "fa6", "fa7", "fs2",  "fs3",  "fs4", "fs5", "fs6",  "fs7",
    "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"};

// List of alias names which can be used when referring to RISC-V FP registers.
const FPURegisters::RegisterAlias FPURegisters::aliases_[] = {
    {kInvalidRegister, nullptr}};

const char* FPURegisters::Name(int creg) {
  const char* result;
  if ((0 <= creg) && (creg < kNumFPURegisters)) {
    result = names_[creg];
  } else {
    result = "nocreg";
  }
  return result;
}

int FPURegisters::Number(const char* name) {
  // Look through the canonical names.
  for (int i = 0; i < kNumFPURegisters; i++) {
    if (strcmp(names_[i], name) == 0) {
      return i;
    }
  }

  // Look through the alias names.
  int i = 0;
  while (aliases_[i].creg != kInvalidRegister) {
    if (strcmp(aliases_[i].name, name) == 0) {
      return aliases_[i].creg;
    }
    i++;
  }

  // No Cregister with the reguested name found.
  return kInvalidFPURegister;
}

const char* VRegisters::names_[kNumVRegisters] = {
    "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",  "v8",  "v9",  "v10",
    "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21",
    "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"};

const VRegisters::RegisterAlias VRegisters::aliases_[] = {
    {kInvalidRegister, nullptr}};

const char* VRegisters::Name(int creg) {
  const char* result;
  if ((0 <= creg) && (creg < kNumVRegisters)) {
    result = names_[creg];
  } else {
    result = "nocreg";
  }
  return result;
}

int VRegisters::Number(const char* name) {
  // Look through the canonical names.
  for (int i = 0; i < kNumVRegisters; i++) {
    if (strcmp(names_[i], name) == 0) {
      return i;
    }
  }

  // Look through the alias names.
  int i = 0;
  while (aliases_[i].creg != kInvalidRegister) {
    if (strcmp(aliases_[i].name, name) == 0) {
      return aliases_[i].creg;
    }
    i++;
  }

  // No Cregister with the reguested name found.
  return kInvalidVRegister;
}

template <class T>
uint32_t InstructionGetters<T>::Rvvzimm() const {
  if ((this->InstructionBits() &
       (kBaseOpcodeMask | kFunct3Mask | 0x80000000)) == RO_V_VSETVLI) {
    uint32_t Bits = this->InstructionBits();
    uint32_t zimm = Bits & kRvvZimmMask;
    return zimm >> kRvvZimmShift;
  } else {
    DCHECK_EQ(
        this->InstructionBits() & (kBaseOpcodeMask | kFunct3Mask | 0xC0000000),
        RO_V_VSETIVLI);
    uint32_t Bits = this->InstructionBits();
    uint32_t zimm = Bits & kRvvZimmMask;
    return (zimm >> kRvvZimmShift) & 0x3FF;
  }
}

template <class T>
uint32_t InstructionGetters<T>::Rvvuimm() const {
  DCHECK_EQ(
      this->InstructionBits() & (kBaseOpcodeMask | kFunct3Mask | 0xC0000000),
      RO_V_VSETIVLI);
  uint32_t Bits = this->InstructionBits();
  uint32_t uimm = Bits & kRvvUimmMask;
  return uimm >> kRvvUimmShift;
}

template <class T>
uint32_t InstructionGetters<T>::MopNumber() {
  if ((this->InstructionBits() & kMopMask) == RO_MOP_R_N) {
    return this->Bits(21, 20) | this->Bits(27, 26) << 2 |
           this->Bits(30, 30) << 4;
  } else {
    DCHECK_EQ((this->InstructionBits() & kMopMask), RO_MOP_RR_N);
    return this->Bits(27, 26) | this->Bits(30, 30) << 2;
  }
}

template <class T>
bool InstructionGetters<T>::IsLoad() {
  if (this->IsShortInstruction()) {
    uint32_t bits = this->InstructionBits();
    switch (bits & kRvcOpcodeMask) {
      case RO_C_LW:
      case RO_C_LWSP:
      case RO_C_FLD:
      case RO_C_FLDSP:
#ifdef V8_TARGET_ARCH_RISCV32
      case RO_C_FLW:
      case RO_C_FLWSP:
#endif
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_LD:
      case RO_C_LDSP:
#endif
        return true;
      case RO_C_LBU:
        if ((bits & kRvcFunct6Mask) == RO_C_LBU ||
            (bits & (kRvcFunct6Mask | (1 << 6))) == RO_C_LHU ||
            (bits & (kRvcFunct6Mask | (1 << 6))) == RO_C_LH) {
          return true;
        }
        break;
      default:
        break;
    }
    return false;
  }
  switch (OperandFunct3()) {
    case RO_LB:
    case RO_LBU:
    case RO_LH:
    case RO_LHU:
    case RO_LW:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_LD:
    case RO_LWU:
#endif
      return true;
    default:
      break;
  }
  if (BaseOpcode() == LOAD_FP) return true;
  // Atomic instructions.
  switch (this->InstructionBits() &
          (kBaseOpcodeMask | kFunct3Mask | kFunct5Mask)) {
    case RO_LR_W:
    case RO_AMOSWAP_W:
    case RO_AMOADD_W:
    case RO_AMOXOR_W:
    case RO_AMOAND_W:
    case RO_AMOOR_W:
    case RO_AMOMIN_W:
    case RO_AMOMAX_W:
    case RO_AMOMINU_W:
    case RO_AMOMAXU_W:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_LR_D:
    case RO_AMOSWAP_D:
    case RO_AMOADD_D:
    case RO_AMOXOR_D:
    case RO_AMOAND_D:
    case RO_AMOOR_D:
    case RO_AMOMIN_D:
    case RO_AMOMAX_D:
    case RO_AMOMINU_D:
    case RO_AMOMAXU_D:
#endif
      return true;
  }
  return false;
}

template <class T>
bool InstructionGetters<T>::IsStore() {
  if (this->IsShortInstruction()) {
    uint32_t bits = this->InstructionBits();
    switch (bits & kRvcOpcodeMask) {
      case RO_C_SW:
      case RO_C_SWSP:
      case RO_C_FSD:
      case RO_C_FSDSP:
#ifdef V8_TARGET_ARCH_RISCV32
      case RO_C_FSW:
      case RO_C_FSWSP:
#endif
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_SD:
      case RO_C_SDSP:
#endif
        return true;
      case RO_C_LBU:
        // RO_C_SB/RO_C_SH differ from RO_C_LBU in bits [12:10], which
        // kRvcOpcodeMask drops, so c.sb/c.sh land here and funct6 splits them.
        if ((bits & kRvcFunct6Mask) == RO_C_SB ||
            (bits & (kRvcFunct6Mask | (1 << 6))) == RO_C_SH) {
          return true;
        }
        break;
      default:
        break;
    }
    return false;
  }
  switch (OperandFunct3()) {
    case RO_SB:
    case RO_SH:
    case RO_SW:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_SD:
#endif
      return true;
    default:
      break;
  }
  if (BaseOpcode() == STORE_FP) return true;
  // Atomic instructions.
  switch (this->InstructionBits() &
          (kBaseOpcodeMask | kFunct3Mask | kFunct5Mask)) {
    case RO_SC_W:
    case RO_AMOSWAP_W:
    case RO_AMOADD_W:
    case RO_AMOXOR_W:
    case RO_AMOAND_W:
    case RO_AMOOR_W:
    case RO_AMOMIN_W:
    case RO_AMOMAX_W:
    case RO_AMOMINU_W:
    case RO_AMOMAXU_W:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_SC_D:
    case RO_AMOSWAP_D:
    case RO_AMOADD_D:
    case RO_AMOXOR_D:
    case RO_AMOAND_D:
    case RO_AMOOR_D:
    case RO_AMOMIN_D:
    case RO_AMOMAX_D:
    case RO_AMOMINU_D:
    case RO_AMOMAXU_D:
#endif
      return true;
  }
  return false;
}

template class InstructionGetters<InstructionBase>;
#ifdef USE_SIMULATOR
template class InstructionGetters<SimInstructionBase>;
#endif

InstructionBase::Type InstructionBase::InstructionType() const {
  if (IsIllegalInstruction()) {
    return kUnsupported;
  }
  // RV64C Instruction
  if (IsShortInstruction()) {
    switch (InstructionBits() & kRvcOpcodeMask) {
      case RO_C_ADDI4SPN:
        return kCIWType;
      case RO_C_FLD:
      case RO_C_LW:
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_LD:
#endif
        return kCLType;
      case RO_C_LBU:  // Zcb loads/stores, all sharing funct3=100.
        // The five Zcb load/store instructions are distinguished by the
        // fixed bits [12:10]: 000/001 are CL-format loads, 010/011 are
        // CS-format stores.
        return (Bits(12, 10) == 0b000 || Bits(12, 10) == 0b001) ? kCLType
                                                                : kCSType;
      case RO_C_FSD:
      case RO_C_SW:
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_SD:
#endif
        return kCSType;
      case RO_C_NOP_ADDI:
      case RO_C_LI:
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_ADDIW:
#endif
      case RO_C_LUI_ADD:
        return kCIType;
      case RO_C_MISC_ALU:
        if (Bits(11, 10) != 0b11) return kCBType;
        // CU-format Zcb unary instructions (c.zext.b, c.not, ...) share the
        // funct3=100 and bits [12:10]=111 encodings with the RV64 CA
        // instructions but use funct2=11 at bits [6:5].
        if (Bits(12, 10) == 0b111 && Bits(6, 5) == 0b11) return kCBType;
        return kCAType;
      case RO_C_J:
        return kCJType;
      case RO_C_BEQZ:
      case RO_C_BNEZ:
        return kCBType;
      case RO_C_SLLI:
      case RO_C_FLDSP:
      case RO_C_LWSP:
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_LDSP:
#endif
        return kCIType;
      case RO_C_JR_MV_ADD:
        return kCRType;
      case RO_C_FSDSP:
      case RO_C_SWSP:
#ifdef V8_TARGET_ARCH_RISCV64
      case RO_C_SDSP:
#endif
        return kCSSType;
      default:
        break;
    }
  } else {
    return BaseOpcodeType(InstructionBits());
  }
  return kUnsupported;
}

}  // namespace internal
}  // namespace v8
