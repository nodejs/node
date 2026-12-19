// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_CODEGEN_RISCV_CONSTANT_RISCV_C_H_
#define V8_CODEGEN_RISCV_CONSTANT_RISCV_C_H_

#include "src/codegen/riscv/base-constants-riscv.h"
namespace v8 {
namespace internal {

constexpr Opcode RO_C_ADDI4SPN = C0 | (0b000 << kRvcFunct3Shift);
constexpr Opcode RO_C_ADDI16SP = C1 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_LW = C0 | (0b010 << kRvcFunct3Shift);
constexpr Opcode RO_C_SW = C0 | (0b110 << kRvcFunct3Shift);
constexpr Opcode RO_C_NOP_ADDI = C1 | (0b000 << kRvcFunct3Shift);
constexpr Opcode RO_C_LI = C1 | (0b010 << kRvcFunct3Shift);
constexpr Opcode RO_C_SUB =
    C1 | (0b100011 << kRvcFunct6Shift) | (FUNCT2_0 << kRvcFunct2Shift);
constexpr Opcode RO_C_XOR =
    C1 | (0b100011 << kRvcFunct6Shift) | (FUNCT2_1 << kRvcFunct2Shift);
constexpr Opcode RO_C_OR =
    C1 | (0b100011 << kRvcFunct6Shift) | (FUNCT2_2 << kRvcFunct2Shift);
constexpr Opcode RO_C_AND =
    C1 | (0b100011 << kRvcFunct6Shift) | (FUNCT2_3 << kRvcFunct2Shift);
constexpr Opcode RO_C_LUI_ADD = C1 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_MISC_ALU = C1 | (0b100 << kRvcFunct3Shift);
constexpr Opcode RO_C_J = C1 | (0b101 << kRvcFunct3Shift);
constexpr Opcode RO_C_BEQZ = C1 | (0b110 << kRvcFunct3Shift);
constexpr Opcode RO_C_BNEZ = C1 | (0b111 << kRvcFunct3Shift);
constexpr Opcode RO_C_SLLI = C2 | (0b000 << kRvcFunct3Shift);
constexpr Opcode RO_C_LWSP = C2 | (0b010 << kRvcFunct3Shift);
constexpr Opcode RO_C_JR_MV_ADD = C2 | (0b100 << kRvcFunct3Shift);
constexpr Opcode RO_C_JR = C2 | (0b1000 << kRvcFunct4Shift);
constexpr Opcode RO_C_MV = C2 | (0b1000 << kRvcFunct4Shift);
constexpr Opcode RO_C_EBREAK = C2 | (0b1001 << kRvcFunct4Shift);
constexpr Opcode RO_C_JALR = C2 | (0b1001 << kRvcFunct4Shift);
constexpr Opcode RO_C_ADD = C2 | (0b1001 << kRvcFunct4Shift);
constexpr Opcode RO_C_SWSP = C2 | (0b110 << kRvcFunct3Shift);

constexpr Opcode RO_C_FSD = C0 | (0b101 << kRvcFunct3Shift);
constexpr Opcode RO_C_FLD = C0 | (0b001 << kRvcFunct3Shift);
constexpr Opcode RO_C_FLDSP = C2 | (0b001 << kRvcFunct3Shift);
constexpr Opcode RO_C_FSDSP = C2 | (0b101 << kRvcFunct3Shift);
#ifdef V8_TARGET_ARCH_RISCV64
constexpr Opcode RO_C_LD = C0 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_SD = C0 | (0b111 << kRvcFunct3Shift);
constexpr Opcode RO_C_LDSP = C2 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_SDSP = C2 | (0b111 << kRvcFunct3Shift);
constexpr Opcode RO_C_ADDIW = C1 | (0b001 << kRvcFunct3Shift);
constexpr Opcode RO_C_SUBW =
    C1 | (0b100111 << kRvcFunct6Shift) | (FUNCT2_0 << kRvcFunct2Shift);
constexpr Opcode RO_C_ADDW =
    C1 | (0b100111 << kRvcFunct6Shift) | (FUNCT2_1 << kRvcFunct2Shift);
#endif
#ifdef V8_TARGET_ARCH_RISCV32
constexpr Opcode RO_C_FLWSP = C2 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_FSWSP = C2 | (0b111 << kRvcFunct3Shift);
constexpr Opcode RO_C_FLW = C0 | (0b011 << kRvcFunct3Shift);
constexpr Opcode RO_C_FSW = C0 | (0b111 << kRvcFunct3Shift);
#endif
// Zcb extension.
//
// C0 quadrant: all five load/store instructions share funct3=100 and are
// distinguished by the fixed bits [12:10] and bit 6 (see
// https://github.com/riscv/riscv-isa-manual/blob/main/src/unpriv/zcb.adoc):
//   c.lbu rd', uimm(rs1'): 100 000 rs1' uimm[1:0] rd' 00
//     (uimm[1] = enc[5], uimm[0] = enc[6])
//   c.lhu rd', uimm(rs1'): 100 001 rs1' 0   uimm[1] rd' 00
//   c.lh  rd', uimm(rs1'): 100 001 rs1' 1   uimm[1] rd' 00
//   c.sb  rs2', uimm(rs1'): 100 010 rs1' uimm[1:0] rs2' 00
//   c.sh  rs2', uimm(rs1'): 100 011 rs1' 0   uimm[1] rs2' 00
constexpr Opcode RO_C_LBU = C0 | (0b100 << kRvcFunct3Shift) | (0b000 << 10);
constexpr Opcode RO_C_LHU = C0 | (0b100 << kRvcFunct3Shift) | (0b001 << 10);
constexpr Opcode RO_C_LH =
    C0 | (0b100 << kRvcFunct3Shift) | (0b001 << 10) | (0b1 << 6);
constexpr Opcode RO_C_SB = C0 | (0b100 << kRvcFunct3Shift) | (0b010 << 10);
constexpr Opcode RO_C_SH = C0 | (0b100 << kRvcFunct3Shift) | (0b011 << 10);
// C1 quadrant (CA format): c.mul reuses the reserved funct6=100111 slot.
constexpr Opcode RO_C_MUL =
    C1 | (0b100111 << kRvcFunct6Shift) | (FUNCT2_2 << kRvcFunct2Shift);
// C1 quadrant (CU format, funct2=11): unary instructions whose opcode is
// determined by nzuimm[5:0] = 111xxx (56..61).
constexpr Opcode RO_C_ZEXT_B = C1 | (0b100111 << kRvcFunct6Shift) |
                               (FUNCT2_3 << kRvcFunct2Shift) |
                               (0b000 << kRvcRs2sShift);
constexpr Opcode RO_C_SEXT_B = C1 | (0b100111 << kRvcFunct6Shift) |
                               (FUNCT2_3 << kRvcFunct2Shift) |
                               (0b001 << kRvcRs2sShift);
constexpr Opcode RO_C_ZEXT_H = C1 | (0b100111 << kRvcFunct6Shift) |
                               (FUNCT2_3 << kRvcFunct2Shift) |
                               (0b010 << kRvcRs2sShift);
constexpr Opcode RO_C_SEXT_H = C1 | (0b100111 << kRvcFunct6Shift) |
                               (FUNCT2_3 << kRvcFunct2Shift) |
                               (0b011 << kRvcRs2sShift);
constexpr Opcode RO_C_NOT = C1 | (0b100111 << kRvcFunct6Shift) |
                            (FUNCT2_3 << kRvcFunct2Shift) |
                            (0b101 << kRvcRs2sShift);
#ifdef V8_TARGET_ARCH_RISCV64
constexpr Opcode RO_C_ZEXT_W = C1 | (0b100111 << kRvcFunct6Shift) |
                               (FUNCT2_3 << kRvcFunct2Shift) |
                               (0b100 << kRvcRs2sShift);
#endif
// clang-format on

// Get the encoding type of a 16-bit instruction, whose upper half of bits
// must be zero.
V8_INLINE constexpr InstructionBase::Type RvcOpcodeType(Instr bits) {
  auto field = [bits](int hi, int lo) {
    return (bits >> lo) & ((2U << (hi - lo)) - 1);
  };
  if (bits == 0) return InstructionBase::kUnsupported;
  switch (bits & kRvcOpcodeMask) {
    case RO_C_ADDI4SPN:
      return InstructionBase::kCIWType;
    case RO_C_FLD:
    case RO_C_LW:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_C_LD:
#endif
      return InstructionBase::kCLType;
    case RO_C_LBU:  // Zcb loads/stores, all sharing funct3=100.
      // The five Zcb load/store instructions are distinguished by the
      // fixed bits [12:10]: 000/001 are CL-format loads, 010/011 are
      // CS-format stores.
      return (field(12, 10) == 0b000 || field(12, 10) == 0b001)
                 ? InstructionBase::kCLType
                 : InstructionBase::kCSType;
    case RO_C_FSD:
    case RO_C_SW:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_C_SD:
#endif
      return InstructionBase::kCSType;
    case RO_C_NOP_ADDI:
    case RO_C_LI:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_C_ADDIW:
#endif
    case RO_C_LUI_ADD:
      return InstructionBase::kCIType;
    case RO_C_MISC_ALU:
      if (field(11, 10) != 0b11) return InstructionBase::kCBType;
      // CU-format Zcb unary instructions (c.zext.b, c.not, ...) share the
      // funct3=100 and bits [12:10]=111 encodings with the RV64 CA
      // instructions but use funct2=11 at bits [6:5].
      if (field(12, 10) == 0b111 && field(6, 5) == 0b11)
        return InstructionBase::kCBType;
      return InstructionBase::kCAType;
    case RO_C_J:
      return InstructionBase::kCJType;
    case RO_C_BEQZ:
    case RO_C_BNEZ:
      return InstructionBase::kCBType;
    case RO_C_SLLI:
    case RO_C_FLDSP:
    case RO_C_LWSP:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_C_LDSP:
#endif
      return InstructionBase::kCIType;
    case RO_C_JR_MV_ADD:
      return InstructionBase::kCRType;
    case RO_C_FSDSP:
    case RO_C_SWSP:
#ifdef V8_TARGET_ARCH_RISCV64
    case RO_C_SDSP:
#endif
      return InstructionBase::kCSSType;
    default:
      return InstructionBase::kUnsupported;
  }
}

}  // namespace internal
}  // namespace v8
#endif  // V8_CODEGEN_RISCV_CONSTANT_RISCV_C_H_
