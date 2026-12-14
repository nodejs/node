// Copyright 2011 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <cassert>
#include <cinttypes>
#include <cstdarg>
#include <cstdio>

#if V8_TARGET_ARCH_X64

#include "src/base/compiler-specific.h"
#include "src/base/lazy-instance.h"
#include "src/base/memory.h"
#include "src/base/strings.h"
#include "src/codegen/x64/assembler-x64.h"
#include "src/codegen/x64/fma-instr.h"
#include "src/codegen/x64/register-x64.h"
#include "src/codegen/x64/sse-instr.h"
#include "src/common/globals.h"
#include "src/diagnostics/disasm.h"

namespace disasm {

enum OperandType {
  UNSET_OP_ORDER = 0,
  // Operand size decides between 16, 32 and 64 bit operands.
  REG_OPER_OP_ORDER = 1,  // Register destination, operand source.
  OPER_REG_OP_ORDER = 2,  // Operand destination, register source.
  // Fixed 8-bit operands.
  BYTE_SIZE_OPERAND_FLAG = 4,
  BYTE_REG_OPER_OP_ORDER = REG_OPER_OP_ORDER | BYTE_SIZE_OPERAND_FLAG,
  BYTE_OPER_REG_OP_ORDER = OPER_REG_OP_ORDER | BYTE_SIZE_OPERAND_FLAG,
  // XMM registers/operands can be mixed with normal operands.
  OPER_XMMREG_OP_ORDER,
  XMMREG_OPER_OP_ORDER,
  XMMREG_XMMOPER_OP_ORDER,
  XMMOPER_XMMREG_OP_ORDER,
};

//------------------------------------------------------------------
// Tables
//------------------------------------------------------------------
struct ByteMnemonic {
  int b;  // -1 terminates, otherwise must be in range (0..255)
  OperandType op_order_;
  const char* mnem;
};

static const ByteMnemonic two_operands_instr[] = {
    {0x00, BYTE_OPER_REG_OP_ORDER, "add"},
    {0x01, OPER_REG_OP_ORDER, "add"},
    {0x02, BYTE_REG_OPER_OP_ORDER, "add"},
    {0x03, REG_OPER_OP_ORDER, "add"},
    {0x08, BYTE_OPER_REG_OP_ORDER, "or"},
    {0x09, OPER_REG_OP_ORDER, "or"},
    {0x0A, BYTE_REG_OPER_OP_ORDER, "or"},
    {0x0B, REG_OPER_OP_ORDER, "or"},
    {0x10, BYTE_OPER_REG_OP_ORDER, "adc"},
    {0x11, OPER_REG_OP_ORDER, "adc"},
    {0x12, BYTE_REG_OPER_OP_ORDER, "adc"},
    {0x13, REG_OPER_OP_ORDER, "adc"},
    {0x18, BYTE_OPER_REG_OP_ORDER, "sbb"},
    {0x19, OPER_REG_OP_ORDER, "sbb"},
    {0x1A, BYTE_REG_OPER_OP_ORDER, "sbb"},
    {0x1B, REG_OPER_OP_ORDER, "sbb"},
    {0x20, BYTE_OPER_REG_OP_ORDER, "and"},
    {0x21, OPER_REG_OP_ORDER, "and"},
    {0x22, BYTE_REG_OPER_OP_ORDER, "and"},
    {0x23, REG_OPER_OP_ORDER, "and"},
    {0x28, BYTE_OPER_REG_OP_ORDER, "sub"},
    {0x29, OPER_REG_OP_ORDER, "sub"},
    {0x2A, BYTE_REG_OPER_OP_ORDER, "sub"},
    {0x2B, REG_OPER_OP_ORDER, "sub"},
    {0x30, BYTE_OPER_REG_OP_ORDER, "xor"},
    {0x31, OPER_REG_OP_ORDER, "xor"},
    {0x32, BYTE_REG_OPER_OP_ORDER, "xor"},
    {0x33, REG_OPER_OP_ORDER, "xor"},
    {0x38, BYTE_OPER_REG_OP_ORDER, "cmp"},
    {0x39, OPER_REG_OP_ORDER, "cmp"},
    {0x3A, BYTE_REG_OPER_OP_ORDER, "cmp"},
    {0x3B, REG_OPER_OP_ORDER, "cmp"},
    {0x63, REG_OPER_OP_ORDER, "movsxl"},
    {0x84, BYTE_REG_OPER_OP_ORDER, "test"},
    {0x85, REG_OPER_OP_ORDER, "test"},
    {0x86, BYTE_REG_OPER_OP_ORDER, "xchg"},
    {0x87, REG_OPER_OP_ORDER, "xchg"},
    {0x88, BYTE_OPER_REG_OP_ORDER, "mov"},
    {0x89, OPER_REG_OP_ORDER, "mov"},
    {0x8A, BYTE_REG_OPER_OP_ORDER, "mov"},
    {0x8B, REG_OPER_OP_ORDER, "mov"},
    {0x8D, REG_OPER_OP_ORDER, "lea"},
    {-1, UNSET_OP_ORDER, ""}};

static const ByteMnemonic zero_operands_instr[] = {
    {0xC3, UNSET_OP_ORDER, "ret"},   {0xC9, UNSET_OP_ORDER, "leave"},
    {0xF4, UNSET_OP_ORDER, "hlt"},   {0xFC, UNSET_OP_ORDER, "cld"},
    {0xCC, UNSET_OP_ORDER, "int3"},  {0x60, UNSET_OP_ORDER, "pushad"},
    {0x61, UNSET_OP_ORDER, "popad"}, {0x9C, UNSET_OP_ORDER, "pushfd"},
    {0x9D, UNSET_OP_ORDER, "popfd"}, {0x9E, UNSET_OP_ORDER, "sahf"},
    {0x99, UNSET_OP_ORDER, "cdq"},   {0x9B, UNSET_OP_ORDER, "fwait"},
    {0xAB, UNSET_OP_ORDER, "stos"},  {0xA4, UNSET_OP_ORDER, "movs"},
    {0xA5, UNSET_OP_ORDER, "movs"},  {0xA6, UNSET_OP_ORDER, "cmps"},
    {0xA7, UNSET_OP_ORDER, "cmps"},  {-1, UNSET_OP_ORDER, ""}};

static const ByteMnemonic call_jump_instr[] = {{0xE8, UNSET_OP_ORDER, "call"},
                                               {0xE9, UNSET_OP_ORDER, "jmp"},
                                               {-1, UNSET_OP_ORDER, ""}};

static const ByteMnemonic short_immediate_instr[] = {
    {0x05, UNSET_OP_ORDER, "add"}, {0x0D, UNSET_OP_ORDER, "or"},
    {0x15, UNSET_OP_ORDER, "adc"}, {0x1D, UNSET_OP_ORDER, "sbb"},
    {0x25, UNSET_OP_ORDER, "and"}, {0x2D, UNSET_OP_ORDER, "sub"},
    {0x35, UNSET_OP_ORDER, "xor"}, {0x3D, UNSET_OP_ORDER, "cmp"},
    {-1, UNSET_OP_ORDER, ""}};

static const char* const conditional_code_suffix[] = {
    "o", "no", "c",  "nc", "z", "nz", "na", "a",
    "s", "ns", "pe", "po", "l", "ge", "le", "g"};

enum InstructionType {
  NO_INSTR,
  ZERO_OPERANDS_INSTR,
  TWO_OPERANDS_INSTR,
  JUMP_CONDITIONAL_SHORT_INSTR,
  REGISTER_INSTR,
  PUSHPOP_INSTR,  // Has implicit 64-bit operand size.
  MOVE_REG_INSTR,
  CALL_JUMP_INSTR,
  SHORT_IMMEDIATE_INSTR
};

enum Prefixes {
  ESCAPE_PREFIX = 0x0F,
  EVEX_PREFIX = 0x62,
  SEGMENT_FS_OVERRIDE_PREFIX = 0x64,
  OPERAND_SIZE_OVERRIDE_PREFIX = 0x66,
  ADDRESS_SIZE_OVERRIDE_PREFIX = 0x67,
  VEX3_PREFIX = 0xC4,
  VEX2_PREFIX = 0xC5,
  REX2_PREFIX = 0xD5,
  LOCK_PREFIX = 0xF0,
  REPNE_PREFIX = 0xF2,
  REP_PREFIX = 0xF3,
  REPEQ_PREFIX = REP_PREFIX
};

using VexW = v8::internal::Assembler::VexW;
using TupleType = v8::internal::Assembler::TupleType;

struct InstructionDesc {
  const char* mnem;
  InstructionType type;
  OperandType op_order_;
  bool byte_size_operation;  // Fixed 8-bit operation.
};

class InstructionTable {
 public:
  InstructionTable();
  const InstructionDesc& Get(uint8_t x) const { return instructions_[x]; }

 private:
  InstructionDesc instructions_[256];
  void Clear();
  void Init();
  void CopyTable(const ByteMnemonic bm[], InstructionType type);
  void SetTableRange(InstructionType type, uint8_t start, uint8_t end,
                     bool byte_size, const char* mnem);
  void AddJumpConditionalShort();
};

InstructionTable::InstructionTable() {
  Clear();
  Init();
}

void InstructionTable::Clear() {
  for (int i = 0; i < 256; i++) {
    instructions_[i].mnem = "(bad)";
    instructions_[i].type = NO_INSTR;
    instructions_[i].op_order_ = UNSET_OP_ORDER;
    instructions_[i].byte_size_operation = false;
  }
}

void InstructionTable::Init() {
  CopyTable(two_operands_instr, TWO_OPERANDS_INSTR);
  CopyTable(zero_operands_instr, ZERO_OPERANDS_INSTR);
  CopyTable(call_jump_instr, CALL_JUMP_INSTR);
  CopyTable(short_immediate_instr, SHORT_IMMEDIATE_INSTR);
  AddJumpConditionalShort();
  SetTableRange(PUSHPOP_INSTR, 0x50, 0x57, false, "push");
  SetTableRange(PUSHPOP_INSTR, 0x58, 0x5F, false, "pop");
  SetTableRange(MOVE_REG_INSTR, 0xB8, 0xBF, false, "mov");
}

void InstructionTable::CopyTable(const ByteMnemonic bm[],
                                 InstructionType type) {
  for (int i = 0; bm[i].b >= 0; i++) {
    InstructionDesc* id = &instructions_[bm[i].b];
    id->mnem = bm[i].mnem;
    OperandType op_order = bm[i].op_order_;
    id->op_order_ =
        static_cast<OperandType>(op_order & ~BYTE_SIZE_OPERAND_FLAG);
    DCHECK_EQ(NO_INSTR, id->type);  // Information not already entered
    id->type = type;
    id->byte_size_operation = ((op_order & BYTE_SIZE_OPERAND_FLAG) != 0);
  }
}

void InstructionTable::SetTableRange(InstructionType type, uint8_t start,
                                     uint8_t end, bool byte_size,
                                     const char* mnem) {
  for (uint8_t b = start; b <= end; b++) {
    InstructionDesc* id = &instructions_[b];
    DCHECK_EQ(NO_INSTR, id->type);  // Information not already entered
    id->mnem = mnem;
    id->type = type;
    id->byte_size_operation = byte_size;
  }
}

void InstructionTable::AddJumpConditionalShort() {
  for (uint8_t b = 0x70; b <= 0x7F; b++) {
    InstructionDesc* id = &instructions_[b];
    DCHECK_EQ(NO_INSTR, id->type);  // Information not already entered
    id->mnem = nullptr;             // Computed depending on condition code.
    id->type = JUMP_CONDITIONAL_SHORT_INSTR;
  }
}

namespace {
DEFINE_LAZY_LEAKY_OBJECT_GETTER(InstructionTable, GetInstructionTable)
}  // namespace

static const InstructionDesc cmov_instructions[16] = {
    {"cmovo", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovno", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovc", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovnc", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovz", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovnz", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovna", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmova", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovs", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovns", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovpe", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovpo", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovl", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovge", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovle", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false},
    {"cmovg", TWO_OPERANDS_INSTR, REG_OPER_OP_ORDER, false}};

static const char* const cmp_pseudo_op[16] = {
    "eq",    "lt",  "le",  "unord", "neq",    "nlt", "nle", "ord",
    "eq_uq", "nge", "ngt", "false", "neq_oq", "ge",  "gt",  "true"};

namespace {
int8_t Imm8(const uint8_t* data) {
  return *reinterpret_cast<const int8_t*>(data);
}
uint8_t Imm8_U(const uint8_t* data) {
  return *reinterpret_cast<const uint8_t*>(data);
}
int16_t Imm16(const uint8_t* data) {
  return v8::base::ReadUnalignedValue<int16_t>(
      reinterpret_cast<v8::internal::Address>(data));
}
uint16_t Imm16_U(const uint8_t* data) {
  return v8::base::ReadUnalignedValue<uint16_t>(
      reinterpret_cast<v8::internal::Address>(data));
}
int32_t Imm32(const uint8_t* data) {
  return v8::base::ReadUnalignedValue<int32_t>(
      reinterpret_cast<v8::internal::Address>(data));
}
uint32_t Imm32_U(const uint8_t* data) {
  return v8::base::ReadUnalignedValue<uint32_t>(
      reinterpret_cast<v8::internal::Address>(data));
}
int64_t Imm64(const uint8_t* data) {
  return v8::base::ReadUnalignedValue<int64_t>(
      reinterpret_cast<v8::internal::Address>(data));
}
}  // namespace

//------------------------------------------------------------------------------
// DisassemblerX64 implementation.

// Forward-declare NameOfYMMRegister/NameOfZMMRegister to keep their
// implementations with the NameConverter methods and register name arrays at
// bottom.
const char* NameOfYMMRegister(int reg);
const char* NameOfZMMRegister(int reg);

// A new DisassemblerX64 object is created to disassemble each instruction.
// The object can only disassemble a single instruction.
class DisassemblerX64 {
 public:
  DisassemblerX64(const NameConverter& converter,
                  Disassembler::UnimplementedOpcodeAction unimplemented_action)
      : converter_(converter),
        abort_on_unimplemented_(unimplemented_action ==
                                Disassembler::kAbortOnUnimplementedOpcode),
        instruction_table_(GetInstructionTable()) {
    tmp_buffer_[0] = '\0';
  }

  // Writes one disassembled instruction into 'buffer' (0-terminated).
  // Returns the length of the disassembled machine instruction in bytes.
  int InstructionDecode(v8::base::Vector<char> buffer, uint8_t* instruction);

  bool hit_unimplemented_opcode() const { return hit_unimplemented_opcode_; }

 private:
  enum OperandSize {
    OPERAND_BYTE_SIZE = 0,
    OPERAND_WORD_SIZE = 1,
    OPERAND_DOUBLEWORD_SIZE = 2,
    OPERAND_QUADWORD_SIZE = 3
  };

  const NameConverter& converter_;
  std::array<char, 128> tmp_buffer_;
  unsigned int tmp_buffer_pos_ = 0;
  bool abort_on_unimplemented_;
  // Prefixes parsed.
  uint8_t rex_ = 0;
  uint8_t operand_size_ = 0;    // 0x66 or (without group 3 prefix) 0x0.
  uint8_t group_1_prefix_ = 0;  // 0xF2, 0xF3, or (without group 1 prefix) 0.
  uint8_t segment_prefix_ = 0;  // 0x64 or (without group 2 prefix) 0.
  uint8_t address_size_prefix_ = 0;  // 0x67 or (without group 4 prefix) 0.
  uint8_t vex_byte0_ = 0;            // 0xC4 or 0xC5.
  uint8_t vex_byte1_ = 0;
  uint8_t vex_byte2_ = 0;  // only for 3 bytes vex prefix.
  uint8_t evex_byte0_ = 0;  // 0x62 if EVEX prefix.
  uint8_t evex_byte1_ = 0;
  uint8_t evex_byte2_ = 0;
  uint8_t evex_byte3_ = 0;
  uint8_t rex2_byte0_ = 0;  // 0xD5 if REX2 prefix.
  uint8_t rex2_byte1_ = 0;
  // Byte size operand override.
  bool byte_size_operand_ = false;
  bool hit_unimplemented_opcode_ = false;
  const InstructionTable* const instruction_table_;

  void setRex(uint8_t rex) {
    DCHECK_EQ(0x40, rex & 0xF0);
    rex_ = rex;
  }

  bool rex() { return rex_ != 0; }

  bool rex_b() { return (rex_ & 0x01) != 0; }

  // Actual number of base register given the low bits and the rex.b state
  // (plus REX2.B4 for r16..r31).
  int base_reg(int low_bits) const {
    return low_bits | ((rex_ & 0x01) << 3) | rex2_b4();
  }

  bool rex_x() const { return (rex_ & 0x02) != 0; }

  bool rex_r() const { return (rex_ & 0x04) != 0; }

  bool rex_w() const { return (rex_ & 0x08) != 0; }

  bool vex_w() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    return vex_byte0_ == VEX3_PREFIX ? (vex_byte2_ & 0x80) != 0 : false;
  }

  bool vex_128() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 4) == 0;
  }

  bool vex_256() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 4) != 0;
  }

  bool vex_none() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 3) == 0;
  }

  bool vex_66() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 3) == 1;
  }

  bool vex_f3() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 3) == 2;
  }

  bool vex_f2() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return (checked & 3) == 3;
  }

  bool vex_0f() const {
    if (vex_byte0_ == VEX2_PREFIX) return true;
    return (vex_byte1_ & 3) == 1;
  }

  bool vex_0f38() const {
    if (vex_byte0_ == VEX2_PREFIX) return false;
    return (vex_byte1_ & 3) == 2;
  }

  bool vex_0f3a() const {
    if (vex_byte0_ == VEX2_PREFIX) return false;
    return (vex_byte1_ & 3) == 3;
  }

  int vex_vreg() const {
    DCHECK(vex_byte0_ == VEX3_PREFIX || vex_byte0_ == VEX2_PREFIX);
    uint8_t checked = vex_byte0_ == VEX3_PREFIX ? vex_byte2_ : vex_byte1_;
    return ~(checked >> 3) & 0xF;
  }

  // EVEX helpers.
  bool is_evex() const { return evex_byte0_ == EVEX_PREFIX; }
  bool evex_map1() const { return (evex_byte1_ & 0x07) == 1; }
  bool evex_map2() const { return (evex_byte1_ & 0x07) == 2; }
  bool evex_map3() const { return (evex_byte1_ & 0x07) == 3; }
  bool evex_map4() const { return (evex_byte1_ & 0x07) == 4; }
  bool evex_map5() const { return (evex_byte1_ & 0x07) == 5; }
  bool evex_map6() const { return (evex_byte1_ & 0x07) == 6; }

  bool evex_w() const { return (evex_byte2_ & 0x80) != 0; }
  int evex_pp() const { return evex_byte2_ & 0x3; }
  bool evex_pp_none() const { return evex_pp() == 0; }
  bool evex_pp_66() const { return evex_pp() == 1; }
  bool evex_pp_f3() const { return evex_pp() == 2; }
  bool evex_pp_f2() const { return evex_pp() == 3; }
  int evex_vvvv() const { return (~evex_byte2_ >> 3) & 0xF; }

  // Vector length in bytes decoded from EVEX.L'L (evex_byte3 bits 6:5):
  // 0b00 = 16 (xmm), 0b01 = 32 (ymm), 0b10 = 64 (zmm). 0b11 is reserved (when
  // EVEX.b selects embedded rounding the whole L'L field instead encodes the
  // rounding mode); embedded rounding is not decoded here, so fall back to
  // 128-bit for the reserved value.
  int evex_vector_length() const {
    DCHECK(is_evex());
    switch ((evex_byte3_ >> 5) & 0x3) {
      case 1:
        return 32;
      case 2:
        return 64;
      default:
        return 16;  // 0b00, and the reserved 0b11 fallback.
    }
  }

  bool evex_nd() const { return (evex_byte3_ & 0x10) != 0; }
  bool evex_nf() const { return (evex_byte3_ & 0x04) == 0; }
  int evex_scc() const { return evex_byte3_ & 0x0F; }
  int evex_v4() const { return (evex_byte3_ & 0x08) != 0 ? 0 : 16; }
  int evex_ndd_reg() const { return evex_vvvv() | evex_v4(); }

  int evex_aaa() const {
    DCHECK_EQ(evex_byte0_, EVEX_PREFIX);
    return evex_byte3_ & 0x7;
  }

  // true: zeroing ({z}); false: merging.
  bool evex_z() const {
    DCHECK_EQ(evex_byte0_, EVEX_PREFIX);
    return (evex_byte3_ & 0x80) != 0;
  }

  int evex_reg(int modrm_regop) const {
    int r3 = (evex_byte1_ & 0x80) ? 0 : 8;
    int r4 = (evex_byte1_ & 0x10) ? 0 : 16;
    return (modrm_regop & 0x7) | r3 | r4;
  }

  // ModRM.rm register number for an APX legacy-integer (map 4) instruction:
  // the high bits are EVEX.B3 (byte1 bit 5) and EVEX.B4 (byte1 bit 3). This is
  // the GPR convention; AVX10/AVX-512 vector operands instead extend rm with
  // EVEX.X (byte1 bit 6) and are decoded by get_modrm.
  int evex_rm_gpr(int modrm_rm) const {
    int b3 = (evex_byte1_ & 0x20) ? 0 : 8;
    int b4 = (evex_byte1_ & 0x08) ? 16 : 0;
    return (modrm_rm & 0x7) | b3 | b4;
  }

  OperandSize evex_operand_size() {
    if (evex_pp_66()) return OPERAND_WORD_SIZE;
    if (evex_w()) return OPERAND_QUADWORD_SIZE;
    return OPERAND_DOUBLEWORD_SIZE;
  }

  char evex_operand_size_code() { return "bwlq"[evex_operand_size()]; }

  // REX2 helpers.
  bool is_rex2() const { return rex2_byte0_ == REX2_PREFIX; }
  // REX2.R4/X4/B4 as the value to OR into a register code (0 or 16). Without a
  // REX2 prefix rex2_byte1_ is zero, so these are 0.
  int rex2_r4() const { return (rex2_byte1_ & 0x40) ? 16 : 0; }
  int rex2_x4() const { return (rex2_byte1_ & 0x20) ? 16 : 0; }
  int rex2_b4() const { return (rex2_byte1_ & 0x10) ? 16 : 0; }
  bool rex2_m() { return (rex2_byte1_ & 0x80) != 0; }
  bool rex2_w() { return (rex2_byte1_ & 0x08) != 0; }

  // Prefix/opcode-map/register accessors shared by VEX- and EVEX-encoded AVX
  // instructions, so AVXVectorInstruction can dispatch on both. For VEX these
  // forward to the vex_* helpers; for EVEX to the evex_* helpers.
  bool simd_prefix_none() { return is_evex() ? evex_pp_none() : vex_none(); }
  bool simd_prefix_66() { return is_evex() ? evex_pp_66() : vex_66(); }
  bool simd_prefix_f3() { return is_evex() ? evex_pp_f3() : vex_f3(); }
  bool simd_prefix_f2() { return is_evex() ? evex_pp_f2() : vex_f2(); }
  bool leading_0f() { return is_evex() ? evex_map1() : vex_0f(); }
  bool leading_0f38() { return is_evex() ? evex_map2() : vex_0f38(); }
  bool leading_0f3a() { return is_evex() ? evex_map3() : vex_0f3a(); }
  int get_vreg() { return is_evex() ? (evex_vvvv() | evex_v4()) : vex_vreg(); }
  bool vector_w() const { return is_evex() ? evex_w() : vex_w(); }

  OperandSize operand_size() {
    if (byte_size_operand_) return OPERAND_BYTE_SIZE;
    if (rex_w()) return OPERAND_QUADWORD_SIZE;
    if (operand_size_ != 0) return OPERAND_WORD_SIZE;
    return OPERAND_DOUBLEWORD_SIZE;
  }

  char operand_size_code() { return "bwlq"[operand_size()]; }

  char float_size_code() { return "sd"[rex_w()]; }

  const char* NameOfCPURegister(int reg) const {
    return converter_.NameOfCPURegister(reg);
  }

  const char* NameOfByteCPURegister(int reg) const {
    return converter_.NameOfByteCPURegister(reg);
  }

  const char* NameOfXMMRegister(int reg) const {
    // REX2.R4/B4 only extend GPRs; they are ignored for (legacy SSE) vector
    // registers, which stay within xmm0-15.
    if (is_rex2()) reg &= 0xF;
    return converter_.NameOfXMMRegister(reg);
  }

  const char* NameOfAVXRegister(int reg) const {
    // EVEX carries the full vector length (xmm/ymm/zmm) in EVEX.L'L; VEX only
    // distinguishes 128/256-bit.
    if (is_evex()) {
      switch (evex_vector_length()) {
        case 32:
          return NameOfYMMRegister(reg);
        case 64:
          return NameOfZMMRegister(reg);
        default:
          return converter_.NameOfXMMRegister(reg);
      }
    }
    return vex_256() ? NameOfYMMRegister(reg)
                     : converter_.NameOfXMMRegister(reg);
  }

  const char* NameOfKRegister(int reg) const {
    DCHECK_GE(reg, 0);
    DCHECK_LT(reg, 8);
    static const char* k_regs[] = {"k0", "k1", "k2", "k3",
                                   "k4", "k5", "k6", "k7"};
    return k_regs[reg];
  }

  // Returns the "{k1}" / "{k1}{z}" suffix for an EVEX-masked destination, or
  // "" when there is no opmask (aaa == 0) or the instruction is not EVEX.
  const char* EVEXMasking() const {
    if (!is_evex() || evex_aaa() == 0) return "";
    static constexpr const char* const kMasking[2][8] = {
        {"", "{k1}", "{k2}", "{k3}", "{k4}", "{k5}", "{k6}", "{k7}"},
        {"", "{k1}{z}", "{k2}{z}", "{k3}{z}", "{k4}{z}", "{k5}{z}", "{k6}{z}",
         "{k7}{z}"},
    };

    return kMasking[evex_z() ? 1 : 0][evex_aaa()];
  }

  const char* NameOfAddress(uint8_t* addr) const {
    return converter_.NameOfAddress(addr);
  }

  // Disassembler helper functions.
  void get_modrm(uint8_t data, int* mod, int* regop, int* rm) {
    *mod = (data >> 6) & 3;
    *regop = ((data & 0x38) >> 3) | (rex_r() ? 8 : 0);
    *rm = (data & 7) | (rex_b() ? 8 : 0);
    if (is_evex() && !evex_map4()) {
      // AVX10/AVX-512 vector register extension to xmm0-31: reg gets EVEX.R'
      // and a register-direct rm gets EVEX.X (synthesized into rex_x); rex_r/
      // rex_b already supplied the low extension bit above. Map 4 is APX, which
      // uses a different rm-extension bit and re-derives its own operands in
      // APXInstruction, so it keeps the plain rex_r/rex_b decode.
      *regop |= (evex_byte1_ & 0x10) ? 0 : 16;  // EVEX.R'
      if (*mod == 3) *rm |= rex_x() ? 16 : 0;   // EVEX.X (register-direct rm)
    }
    // REX2 extension to r16..r31. Unlike EVEX.X above, REX2.B4 extends rm
    // whether it names a register or a memory base.
    *regop |= rex2_r4();
    *rm |= rex2_b4();
  }

  void get_sib(uint8_t data, int* scale, int* index, int* base) {
    *scale = (data >> 6) & 3;
    *index = ((data >> 3) & 7) | (rex_x() ? 8 : 0) | rex2_x4();
    *base = (data & 7) | (rex_b() ? 8 : 0) | rex2_b4();
  }

  using RegisterNameMapping = const char* (DisassemblerX64::*)(int reg) const;

  void TryAppendRootRelativeName(int offset);
  int PrintRightOperandHelper(uint8_t* modrmp, RegisterNameMapping,
                              uint8_t cd8_scale = 1);
  int PrintRightOperand(uint8_t* modrmp);
  int PrintRightByteOperand(uint8_t* modrmp);
  int PrintRightXMMOperand(uint8_t* modrmp);
  int PrintRightAVXOperand(uint8_t* modrmp);
  int PrintRightEVEXOperand(
      uint8_t* modrmp, TupleType tuple_type,
      RegisterNameMapping mapping = &DisassemblerX64::NameOfAVXRegister);
  int PrintOperands(const char* mnem, OperandType op_order, uint8_t* data);
  int PrintImmediate(uint8_t* data, OperandSize size);
  int PrintImmediateOp(uint8_t* data);
  const char* TwoByteMnemonic(uint8_t opcode);
  int TwoByteOpcodeInstruction(uint8_t* data);
  int ThreeByteOpcodeInstruction(uint8_t* data);
  int F6F7Instruction(uint8_t* data);
  int ShiftInstruction(uint8_t* data);
  int JumpShort(uint8_t* data);
  int JumpConditional(uint8_t* data);
  int JumpConditionalShort(uint8_t* data);
  int SetCC(uint8_t* data);
  int FPUInstruction(uint8_t* data);
  int MemoryFPUInstruction(int escape_opcode, int regop, uint8_t* modrm_start);
  int RegisterFPUInstruction(int escape_opcode, uint8_t modrm_byte);
  int AVXVectorInstruction(uint8_t* data);
  int APXInstruction(uint8_t* data);
  int REX2Instruction(uint8_t* data);
  PRINTF_FORMAT(2, 3) void AppendToBuffer(const char* format, ...);

  void UnimplementedInstruction() {
    hit_unimplemented_opcode_ = true;
    if (abort_on_unimplemented_) {
      FATAL("'Unimplemented Instruction'");
    } else {
      AppendToBuffer("'Unimplemented Instruction'");
    }
  }
};

void DisassemblerX64::AppendToBuffer(const char* format, ...) {
  v8::base::Vector<char> buf =
      v8::base::VectorOf(tmp_buffer_) + tmp_buffer_pos_;
  va_list args;
  va_start(args, format);
  int result = v8::base::VSNPrintF(buf, format, args);
  va_end(args);
  tmp_buffer_pos_ += result;
}

void DisassemblerX64::TryAppendRootRelativeName(int offset) {
  const char* maybe_name = converter_.RootRelativeName(offset);
  if (maybe_name != nullptr) AppendToBuffer(" (%s)", maybe_name);
}

int DisassemblerX64::PrintRightOperandHelper(
    uint8_t* modrmp, RegisterNameMapping direct_register_name,
    uint8_t cd8_scale) {
  int mod, regop, rm;
  get_modrm(*modrmp, &mod, &regop, &rm);
  RegisterNameMapping register_name =
      (mod == 3) ? direct_register_name : &DisassemblerX64::NameOfCPURegister;
  switch (mod) {
    case 0:
      if ((rm & 7) == 5) {
        AppendToBuffer("[rip+0x%x]", Imm32(modrmp + 1));
        return 5;
      } else if ((rm & 7) == 4) {
        // Codes for SIB byte.
        uint8_t sib = *(modrmp + 1);
        int scale, index, base;
        get_sib(sib, &scale, &index, &base);
        if (index == 4 && (base & 7) == 4 && scale == 0 /*times_1*/) {
          // index == rsp means no index. Only use sib byte with no index for
          // rsp and r12 base.
          AppendToBuffer("[%s]", NameOfCPURegister(base));
          return 2;
        } else if (base == 5) {
          // base == rbp means no base register (when mod == 0).
          int32_t disp = Imm32(modrmp + 2);
          AppendToBuffer("[%s*%d%s0x%x]", NameOfCPURegister(index), 1 << scale,
                         disp < 0 ? "-" : "+", disp < 0 ? -disp : disp);
          return 6;
        } else if (index != 4 && base != 5) {
          // [base+index*scale]
          AppendToBuffer("[%s+%s*%d]", NameOfCPURegister(base),
                         NameOfCPURegister(index), 1 << scale);
          return 2;
        } else {
          UnimplementedInstruction();
          return 1;
        }
      } else {
        AppendToBuffer("[%s]", NameOfCPURegister(rm));
        return 1;
      }
    case 1:  // fall through
    case 2:
      if ((rm & 7) == 4) {
        uint8_t sib = *(modrmp + 1);
        int scale, index, base;
        get_sib(sib, &scale, &index, &base);
        // EVEX encodes the disp8 as a compressed displacement (disp8*N); for
        // non-EVEX operands cd8_scale is 1.
        int disp =
            (mod == 2) ? Imm32(modrmp + 2) : Imm8(modrmp + 2) * cd8_scale;
        if (index == 4 && (base & 7) == 4 && scale == 0 /*times_1*/) {
          AppendToBuffer("[%s%s0x%x]", NameOfCPURegister(base),
                         disp < 0 ? "-" : "+", disp < 0 ? -disp : disp);
        } else {
          AppendToBuffer("[%s+%s*%d%s0x%x]", NameOfCPURegister(base),
                         NameOfCPURegister(index), 1 << scale,
                         disp < 0 ? "-" : "+", disp < 0 ? -disp : disp);
        }
        return mod == 2 ? 6 : 3;
      } else {
        // No sib.
        int disp =
            (mod == 2) ? Imm32(modrmp + 1) : Imm8(modrmp + 1) * cd8_scale;
        AppendToBuffer("[%s%s0x%x]", NameOfCPURegister(rm),
                       disp < 0 ? "-" : "+", disp < 0 ? -disp : disp);
        if (rm == i::kRootRegister.code()) {
          // For root-relative accesses, try to append a description.
          TryAppendRootRelativeName(disp);
        }
        return (mod == 2) ? 5 : 2;
      }
    case 3:
      AppendToBuffer("%s", (this->*register_name)(rm));
      return 1;
    default:
      UnimplementedInstruction();
      return 1;
  }
  UNREACHABLE();
}

int DisassemblerX64::PrintImmediate(uint8_t* data, OperandSize size) {
  int64_t value;
  int count;
  switch (size) {
    case OPERAND_BYTE_SIZE:
      value = *data;
      count = 1;
      break;
    case OPERAND_WORD_SIZE:
      value = Imm16(data);
      count = 2;
      break;
    case OPERAND_DOUBLEWORD_SIZE:
      value = Imm32_U(data);
      count = 4;
      break;
    case OPERAND_QUADWORD_SIZE:
      value = Imm32(data);
      count = 4;
      break;
    default:
      UNREACHABLE();
  }
  AppendToBuffer("%" PRIx64, value);
  return count;
}

int DisassemblerX64::PrintRightOperand(uint8_t* modrmp) {
  return PrintRightOperandHelper(modrmp, &DisassemblerX64::NameOfCPURegister);
}

int DisassemblerX64::PrintRightByteOperand(uint8_t* modrmp) {
  return PrintRightOperandHelper(modrmp,
                                 &DisassemblerX64::NameOfByteCPURegister);
}

int DisassemblerX64::PrintRightXMMOperand(uint8_t* modrmp) {
  return PrintRightOperandHelper(modrmp, &DisassemblerX64::NameOfXMMRegister);
}

int DisassemblerX64::PrintRightAVXOperand(uint8_t* modrmp) {
  return PrintRightOperandHelper(modrmp, &DisassemblerX64::NameOfAVXRegister);
}

// Prints the ModR/M "right" operand of an EVEX-encoded (AVX10/AVX-512) vector
// instruction. Register-direct operands use the 5-bit register number
// {EVEX.X:EVEX.B:ModRM.rm} (rex_x/rex_b are synthesized from the EVEX prefix by
// the caller); memory operands are printed with disp8*N compressed-displacement
// scaling selected by |tuple_type|.
int DisassemblerX64::PrintRightEVEXOperand(uint8_t* modrmp,
                                           TupleType tuple_type,
                                           RegisterNameMapping mapping) {
  uint8_t cd8_scale = v8::internal::Assembler::TupleTypeToN(
      tuple_type, evex_w() ? VexW::kW1 : VexW::kW0, evex_vector_length());
  return PrintRightOperandHelper(modrmp, mapping, cd8_scale);
}

// Returns number of bytes used including the current *data.
// Writes instruction's mnemonic, left and right operands to 'tmp_buffer_'.
int DisassemblerX64::PrintOperands(const char* mnem, OperandType op_order,
                                   uint8_t* data) {
  uint8_t modrm = *data;
  int mod, regop, rm;
  get_modrm(modrm, &mod, &regop, &rm);
  int advance = 0;
  const char* register_name = byte_size_operand_ ? NameOfByteCPURegister(regop)
                                                 : NameOfCPURegister(regop);
  switch (op_order) {
    case REG_OPER_OP_ORDER: {
      AppendToBuffer("%s%c %s,", mnem, operand_size_code(), register_name);
      advance = byte_size_operand_ ? PrintRightByteOperand(data)
                                   : PrintRightOperand(data);
      break;
    }
    case OPER_REG_OP_ORDER: {
      AppendToBuffer("%s%c ", mnem, operand_size_code());
      advance = byte_size_operand_ ? PrintRightByteOperand(data)
                                   : PrintRightOperand(data);
      AppendToBuffer(",%s", register_name);
      break;
    }
    case XMMREG_XMMOPER_OP_ORDER: {
      AppendToBuffer("%s %s,", mnem, NameOfXMMRegister(regop));
      advance = PrintRightXMMOperand(data);
      break;
    }
    case XMMOPER_XMMREG_OP_ORDER: {
      AppendToBuffer("%s ", mnem);
      advance = PrintRightXMMOperand(data);
      AppendToBuffer(",%s", NameOfXMMRegister(regop));
      break;
    }
    case OPER_XMMREG_OP_ORDER: {
      AppendToBuffer("%s ", mnem);
      advance = PrintRightOperand(data);
      AppendToBuffer(",%s", NameOfXMMRegister(regop));
      break;
    }
    case XMMREG_OPER_OP_ORDER: {
      AppendToBuffer("%s %s,", mnem, NameOfXMMRegister(regop));
      advance = PrintRightOperand(data);
      break;
    }
    default:
      UNREACHABLE();
  }
  return advance;
}

// Returns number of bytes used by machine instruction, including *data byte.
// Writes immediate instructions to 'tmp_buffer_'.
int DisassemblerX64::PrintImmediateOp(uint8_t* data) {
  DCHECK(*data == 0x80 || *data == 0x81 || *data == 0x83);
  bool byte_size_immediate = *data != 0x81;
  uint8_t modrm = *(data + 1);
  int mod, regop, rm;
  get_modrm(modrm, &mod, &regop, &rm);
  // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
  regop &= 0x7;
  const char* mnem = "Imm???";
  switch (regop) {
    case 0:
      mnem = "add";
      break;
    case 1:
      mnem = "or";
      break;
    case 2:
      mnem = "adc";
      break;
    case 3:
      mnem = "sbb";
      break;
    case 4:
      mnem = "and";
      break;
    case 5:
      mnem = "sub";
      break;
    case 6:
      mnem = "xor";
      break;
    case 7:
      mnem = "cmp";
      break;
    default:
      UnimplementedInstruction();
  }
  AppendToBuffer("%s%c ", mnem, operand_size_code());
  int count = byte_size_operand_ ? PrintRightByteOperand(data + 1)
                                 : PrintRightOperand(data + 1);
  AppendToBuffer(",0x");
  OperandSize immediate_size =
      byte_size_immediate ? OPERAND_BYTE_SIZE : operand_size();
  count += PrintImmediate(data + 1 + count, immediate_size);
  return 1 + count;
}

// Returns number of bytes used, including *data.
int DisassemblerX64::F6F7Instruction(uint8_t* data) {
  DCHECK(*data == 0xF7 || *data == 0xF6);
  uint8_t modrm = *(data + 1);
  int mod, regop, rm;
  get_modrm(modrm, &mod, &regop, &rm);
  // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
  regop &= 0x7;
  if (regop != 0) {
    const char* mnem = nullptr;
    switch (regop) {
      case 2:
        mnem = "not";
        break;
      case 3:
        mnem = "neg";
        break;
      case 4:
        mnem = "mul";
        break;
      case 5:
        mnem = "imul";
        break;
      case 6:
        mnem = "div";
        break;
      case 7:
        mnem = "idiv";
        break;
      default:
        UnimplementedInstruction();
        return 2;
    }
    if (mod == 3) {
      AppendToBuffer("%s%c %s", mnem, operand_size_code(),
                     NameOfCPURegister(rm));
      return 2;
    } else {
      AppendToBuffer("%s%c ", mnem, operand_size_code());
      int count = PrintRightOperand(data + 1);  // Use name of 64-bit register.
      return 1 + count;
    }
  } else if (regop == 0) {
    AppendToBuffer("test%c ", operand_size_code());
    int count = PrintRightOperand(data + 1);  // Use name of 64-bit register.
    AppendToBuffer(",0x");
    count += PrintImmediate(data + 1 + count, operand_size());
    return 1 + count;
  } else {
    UnimplementedInstruction();
    return 2;
  }
}

int DisassemblerX64::ShiftInstruction(uint8_t* data) {
  uint8_t op = *data & (~1);
  int count = 1;
  if (op != 0xD0 && op != 0xD2 && op != 0xC0) {
    UnimplementedInstruction();
    return count;
  }
  // Print mneumonic.
  {
    uint8_t modrm = *(data + count);
    int mod, regop, rm;
    get_modrm(modrm, &mod, &regop, &rm);
    regop &= 0x7;  // The REX.R bit does not affect the operation.
    const char* mnem = nullptr;
    switch (regop) {
      case 0:
        mnem = "rol";
        break;
      case 1:
        mnem = "ror";
        break;
      case 2:
        mnem = "rcl";
        break;
      case 3:
        mnem = "rcr";
        break;
      case 4:
        mnem = "shl";
        break;
      case 5:
        mnem = "shr";
        break;
      case 7:
        mnem = "sar";
        break;
      default:
        UnimplementedInstruction();
        return count + 1;
    }
    DCHECK_NOT_NULL(mnem);
    AppendToBuffer("%s%c ", mnem, operand_size_code());
  }
  count += PrintRightOperand(data + count);
  if (op == 0xD2) {
    AppendToBuffer(",cl");
  } else {
    int imm8 = -1;
    if (op == 0xD0) {
      imm8 = 1;
    } else {
      DCHECK_EQ(0xC0, op);
      imm8 = *(data + count);
      count++;
    }
    AppendToBuffer(",%d", imm8);
  }
  return count;
}

// Returns number of bytes used, including *data.
int DisassemblerX64::JumpShort(uint8_t* data) {
  DCHECK_EQ(0xEB, *data);
  uint8_t b = *(data + 1);
  uint8_t* dest = data + static_cast<int8_t>(b) + 2;
  AppendToBuffer("jmp %s", NameOfAddress(dest));
  return 2;
}

// Returns number of bytes used, including *data.
int DisassemblerX64::JumpConditional(uint8_t* data) {
  DCHECK_EQ(0x0F, *data);
  uint8_t cond = *(data + 1) & 0x0F;
  uint8_t* dest = data + Imm32(data + 2) + 6;
  const char* mnem = conditional_code_suffix[cond];
  AppendToBuffer("j%s %s", mnem, NameOfAddress(dest));
  return 6;  // includes 0x0F
}

// Returns number of bytes used, including *data.
int DisassemblerX64::JumpConditionalShort(uint8_t* data) {
  uint8_t cond = *data & 0x0F;
  uint8_t b = *(data + 1);
  uint8_t* dest = data + static_cast<int8_t>(b) + 2;
  const char* mnem = conditional_code_suffix[cond];
  AppendToBuffer("j%s %s", mnem, NameOfAddress(dest));
  return 2;
}

// Returns number of bytes used, including *data.
int DisassemblerX64::SetCC(uint8_t* data) {
  // With REX2.M0 there is no 0x0F byte, see InstructionDecode.
  DCHECK(*data == 0x0F || (is_rex2() && rex2_m()));
  uint8_t cond = *(data + 1) & 0x0F;
  const char* mnem = conditional_code_suffix[cond];
  AppendToBuffer("set%s%c ", mnem, operand_size_code());
  return 2 + PrintRightByteOperand(data + 2);  // 0x0F, opcode and operand
}

const char* sf_str[4] = {"", "rl", "ra", "ll"};

// TODO(v8:536954139): Audit shared VEX/EVEX opcode cases below. Cases using
// PrintRightOperand or PrintRightAVXOperand may require PrintRightEVEXOperand
// to correctly decode EVEX memory instructions.
int DisassemblerX64::AVXVectorInstruction(uint8_t* data) {
  uint8_t opcode = *data;
  uint8_t* current = data + 1;
  if (is_evex()) {
    // Synthesize rex_ from the EVEX prefix (rex.r = ~EVEX.R, rex.x = ~EVEX.X,
    // rex.b = ~EVEX.B, rex.w = EVEX.W) so PrintRight{,EVEX}Operand decode
    // extended base/index and register operands.
    uint8_t synth_rex = 0x40;
    if (!(evex_byte1_ & 0x80)) synth_rex |= 0x04;
    if (!(evex_byte1_ & 0x40)) synth_rex |= 0x02;
    if (!(evex_byte1_ & 0x20)) synth_rex |= 0x01;
    if (evex_w()) synth_rex |= 0x08;
    setRex(synth_rex);
  }
  const bool is_round =
      is_evex() && evex_map3() && evex_pp_none() && opcode == 0x08;
  if (is_evex() && (evex_map5() || evex_map6() || is_round)) {
    // Decode only the unmasked, non-broadcast XMM/YMM FP16 forms we emit.
    // Require EVEX.z, L', b and aaa to be zero; L and V' may be set.
    const char* mnemonic = nullptr;
    const bool is_unary = is_round || (evex_map5() && opcode == 0x51);
    if (is_round) {
      mnemonic = "vrndscaleph";
    } else if (evex_map5() && evex_pp_none()) {
      if (opcode == 0x51) mnemonic = "vsqrtph";
      if (opcode == 0x58) mnemonic = "vaddph";
      if (opcode == 0x59) mnemonic = "vmulph";
      if (opcode == 0x5c) mnemonic = "vsubph";
      if (opcode == 0x5d) mnemonic = "vminph";
      if (opcode == 0x5e) mnemonic = "vdivph";
      if (opcode == 0x5f) mnemonic = "vmaxph";
    } else if (evex_map6() && evex_pp_66()) {
      if (opcode == 0xa8) mnemonic = "vfmadd213ph";
      if (opcode == 0xac) mnemonic = "vfnmadd213ph";
    }
    if (mnemonic != nullptr && !evex_w() && (evex_byte3_ & 0xd7) == 0 &&
        (!is_unary || get_vreg() == 0)) {
      int mod, regop, rm;
      get_modrm(*current, &mod, &regop, &rm);
      AppendToBuffer("%s %s,", mnemonic, NameOfAVXRegister(regop));
      if (!is_unary) AppendToBuffer("%s,", NameOfAVXRegister(get_vreg()));
      current += PrintRightEVEXOperand(current, TupleType::kFull);
      if (is_round) AppendToBuffer(",0x%x", *current++);
    } else {
      UnimplementedInstruction();
    }
    return static_cast<int>(current - data);
  }
  if (is_evex() && evex_pp_none() && leading_0f3a() && opcode == 0xc2 &&
      !evex_w() && (evex_byte3_ & 0xd7) == 0) {
    // vcmpph k1,xmm2,xmm3/m128,imm8 (EVEX.NP.0F3A.W0 C2 /r ib). Only the
    // unmasked, non-broadcast form without SAE is emitted; EVEX.z, L', b and
    // aaa must be zero.
    int mod, regop, rm;
    get_modrm(*current, &mod, &regop, &rm);
    AppendToBuffer("vcmpph %s,%s,", NameOfKRegister(regop & 0x7),
                   NameOfAVXRegister(get_vreg()));
    current += PrintRightEVEXOperand(current, TupleType::kFull);
    uint8_t imm = *current;
    current += 1;
    if (imm < arraysize(cmp_pseudo_op)) {
      AppendToBuffer(",(%s)", cmp_pseudo_op[imm]);
    } else {
      AppendToBuffer(",0x%x", imm);
    }
    return static_cast<int>(current - data);
  }
  if (is_evex() && evex_pp_f3() && leading_0f38() && opcode == 0x28 &&
      evex_w() && (evex_byte3_ & 0xd7) == 0 && get_vreg() == 0) {
    // vpmovm2w xmm1,k1 (EVEX.F3.0F38.W1 28 /r). The opmask source is in the
    // ModR/M r/m field, which must be a register.
    int mod, regop, rm;
    get_modrm(*current, &mod, &regop, &rm);
    if (mod == 3) {
      AppendToBuffer("vpmovm2w %s,%s", NameOfAVXRegister(regop),
                     NameOfKRegister(rm & 0x7));
      current += 1;
    } else {
      UnimplementedInstruction();
    }
    return static_cast<int>(current - data);
  }
  if (simd_prefix_66() && leading_0f38()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x13:
        AppendToBuffer("vcvtph2ps %s,", NameOfAVXRegister(regop));
        current += PrintRightXMMOperand(current);
        break;
      case 0x18:
        AppendToBuffer("vbroadcastss %s,", NameOfAVXRegister(regop));
        current += PrintRightXMMOperand(current);
        break;
      case 0x19:
        AppendToBuffer("vbroadcastsd %s,", NameOfAVXRegister(regop));
        current += PrintRightXMMOperand(current);
        break;
      case 0x1F:
        if (is_evex() && evex_w()) {
          AppendToBuffer("vpabsq %s,", NameOfAVXRegister(regop));
          current += PrintRightEVEXOperand(current, TupleType::kFull);
        } else {
          UnimplementedInstruction();
        }
        break;
      case 0x54:
        if (is_evex() && !evex_w()) {
          AppendToBuffer("vpopcntb %s,", NameOfAVXRegister(regop));
          current += PrintRightEVEXOperand(current, TupleType::kFullMem);
        } else {
          UnimplementedInstruction();
        }
        break;
      case 0xF7:
        AppendToBuffer("shlx%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfCPURegister(vvvv));
        break;
      case 0x50:
        AppendToBuffer("vpdpbusd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
#define DECLARE_SSE_AVX_DIS_CASE(instruction, notUsed1, notUsed2, notUsed3, \
                                 opcode)                                    \
  case 0x##opcode: {                                                        \
    if (0x##opcode == 0x39 && is_evex() && evex_w()) {                      \
      AppendToBuffer("vpminsq %s,%s,", NameOfAVXRegister(regop),            \
                     NameOfAVXRegister(vvvv));                              \
      current += PrintRightEVEXOperand(current, TupleType::kFull);          \
    } else if (0x##opcode == 0x40 && is_evex() && evex_w()) {               \
      AppendToBuffer("vpmullq %s,%s,", NameOfAVXRegister(regop),            \
                     NameOfAVXRegister(vvvv));                              \
      current += PrintRightEVEXOperand(current, TupleType::kFull);          \
    } else {                                                                \
      AppendToBuffer("v" #instruction " %s,%s,", NameOfAVXRegister(regop),  \
                     NameOfAVXRegister(vvvv));                              \
      current += PrintRightAVXOperand(current);                             \
    }                                                                       \
    break;                                                                  \
  }

        SSSE3_INSTRUCTION_LIST(DECLARE_SSE_AVX_DIS_CASE)
        SSE4_INSTRUCTION_LIST(DECLARE_SSE_AVX_DIS_CASE)
        SSE4_2_INSTRUCTION_LIST(DECLARE_SSE_AVX_DIS_CASE)
#undef DECLARE_SSE_AVX_DIS_CASE

#define DECLARE_SSE_UNOP_AVX_DIS_CASE(instruction, notUsed1, notUsed2, \
                                      notUsed3, opcode)                \
  case 0x##opcode: {                                                   \
    AppendToBuffer("v" #instruction " %s,", NameOfAVXRegister(regop)); \
    current += PrintRightAVXOperand(current);                          \
    break;                                                             \
  }
        SSSE3_UNOP_INSTRUCTION_LIST(DECLARE_SSE_UNOP_AVX_DIS_CASE)
        SSE4_UNOP_INSTRUCTION_LIST(DECLARE_SSE_UNOP_AVX_DIS_CASE)
#undef DECLARE_SSE_UNOP_AVX_DIS_CASE

#define DISASSEMBLE_AVX2_BROADCAST(instruction, _1, _2, _3, code)     \
  case 0x##code:                                                      \
    AppendToBuffer("" #instruction " %s,", NameOfAVXRegister(regop)); \
    current += PrintRightXMMOperand(current);                         \
    break;
        AVX2_BROADCAST_LIST(DISASSEMBLE_AVX2_BROADCAST)
#undef DISASSEMBLE_AVX2_BROADCAST

      default: {
#define DECLARE_FMA_DISASM(instruction, _1, _2, _3, _4, code)        \
  case 0x##code: {                                                   \
    AppendToBuffer(#instruction " %s,%s,", NameOfAVXRegister(regop), \
                   NameOfAVXRegister(vvvv));                         \
    current += PrintRightAVXOperand(current);                        \
    break;                                                           \
  }
        // Handle all the fma instructions here in the default branch since they
        // have the same opcodes but differ by rex_w.
        if (rex_w()) {
          switch (opcode) {
            FMA_SD_INSTRUCTION_LIST(DECLARE_FMA_DISASM)
            FMA_PD_INSTRUCTION_LIST(DECLARE_FMA_DISASM)
            default: {
              UnimplementedInstruction();
            }
          }
        } else {
          switch (opcode) {
            FMA_SS_INSTRUCTION_LIST(DECLARE_FMA_DISASM)
            FMA_PS_INSTRUCTION_LIST(DECLARE_FMA_DISASM)
            default: {
              UnimplementedInstruction();
            }
          }
        }
#undef DECLARE_FMA_DISASM
      }
    }
  } else if (simd_prefix_66() && leading_0f3a()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x00:
        AppendToBuffer("vpermq %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x06:
        AppendToBuffer("vperm2f128 %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x08:
        AppendToBuffer("vroundps %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x09:
        AppendToBuffer("vroundpd %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x0A:
        AppendToBuffer("vroundss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x0B:
        AppendToBuffer("vroundsd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x0E:
        AppendToBuffer("vpblendw %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x0F:
        AppendToBuffer("vpalignr %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x14:
        AppendToBuffer("vpextrb ");
        current += PrintRightByteOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x15:
        AppendToBuffer("vpextrw ");
        current += PrintRightOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x16:
        AppendToBuffer("vpextr%c ", rex_w() ? 'q' : 'd');
        current += PrintRightOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x17:
        AppendToBuffer("vextractps ");
        current += PrintRightOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x19:
        AppendToBuffer("vextractf128 ");
        current += PrintRightXMMOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x1D:
        AppendToBuffer("vcvtps2ph ");
        current += PrintRightXMMOperand(current);
        AppendToBuffer(",%s,0x%x", NameOfAVXRegister(regop), *current++);
        break;
      case 0x20:
        AppendToBuffer("vpinsrb %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightByteOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x21:
        AppendToBuffer("vinsertps %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x22:
        AppendToBuffer("vpinsr%c %s,%s,", rex_w() ? 'q' : 'd',
                       NameOfAVXRegister(regop), NameOfAVXRegister(vvvv));
        current += PrintRightOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x25: {
        if (is_evex()) {
          AppendToBuffer("vpternlog%c %s%s,%s,", evex_w() ? 'q' : 'd',
                         NameOfAVXRegister(regop), EVEXMasking(),
                         NameOfAVXRegister(vvvv));
          current += PrintRightEVEXOperand(current, TupleType::kFull);
          AppendToBuffer(",0x%x", *current++);
        } else {
          UnimplementedInstruction();
        }
        break;
      }
      case 0x38:
        AppendToBuffer("vinserti128 %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightXMMOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x3F:
        if (is_evex()) {
          AppendToBuffer("vpcmpb %s,%s,", NameOfKRegister(regop & 0x7),
                         NameOfAVXRegister(vvvv));
          current += PrintRightEVEXOperand(current, TupleType::kFullMem);
          AppendToBuffer(",0x%x", *current++);
        } else {
          UnimplementedInstruction();
        }
        break;
      case 0x4A: {
        AppendToBuffer("vblendvps %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister((*current++) >> 4));
        break;
      }
      case 0x4B: {
        AppendToBuffer("vblendvpd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister((*current++) >> 4));
        break;
      }
      case 0x4C: {
        AppendToBuffer("vpblendvb %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister((*current++) >> 4));
        break;
      }
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_f3() && leading_0f()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x10:
        AppendToBuffer("vmovss %s,", NameOfAVXRegister(regop));
        if (mod == 3) {
          AppendToBuffer("%s,", NameOfAVXRegister(vvvv));
        }
        current += PrintRightAVXOperand(current);
        break;
      case 0x11:
        AppendToBuffer("vmovss ");
        current += PrintRightAVXOperand(current);
        if (mod == 3) {
          AppendToBuffer(",%s", NameOfAVXRegister(vvvv));
        }
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x16:
        AppendToBuffer("vmovshdup %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x2A:
        AppendToBuffer("%s %s,%s,", vector_w() ? "vcvtqsi2ss" : "vcvtlsi2ss",
                       NameOfAVXRegister(regop), NameOfAVXRegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0x2C:
        AppendToBuffer("vcvttss2si%s %s,", vector_w() ? "q" : "",
                       NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x51:
        AppendToBuffer("vsqrtss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x58:
        AppendToBuffer("vaddss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x59:
        AppendToBuffer("vmulss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5A:
        AppendToBuffer("vcvtss2sd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5B:
        AppendToBuffer("vcvttps2dq %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5C:
        AppendToBuffer("vsubss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5D:
        AppendToBuffer("vminss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5E:
        AppendToBuffer("vdivss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x5F:
        AppendToBuffer("vmaxss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0x6F:
        AppendToBuffer("vmovdqu %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x70:
        AppendToBuffer("vpshufhw %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x7F:
        AppendToBuffer("vmovdqu ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0xE6:
        AppendToBuffer("vcvtdq2pd %s,", NameOfAVXRegister(regop));
        current += PrintRightXMMOperand(current);
        break;
      case 0xC2:
        AppendToBuffer("vcmpss %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",(%s)", cmp_pseudo_op[*current]);
        current += 1;
        break;
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_f2() && leading_0f()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x10:
        AppendToBuffer("vmovsd %s,", NameOfAVXRegister(regop));
        if (mod == 3) {
          AppendToBuffer("%s,", NameOfAVXRegister(vvvv));
        }
        current += PrintRightAVXOperand(current);
        break;
      case 0x11:
        AppendToBuffer("vmovsd ");
        current += PrintRightAVXOperand(current);
        if (mod == 3) {
          AppendToBuffer(",%s", NameOfAVXRegister(vvvv));
        }
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x12:
        AppendToBuffer("vmovddup %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x2A:
        AppendToBuffer("%s %s,%s,", vector_w() ? "vcvtqsi2sd" : "vcvtlsi2sd",
                       NameOfAVXRegister(regop), NameOfAVXRegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0x2C:
        AppendToBuffer("vcvttsd2si%s %s,", vector_w() ? "q" : "",
                       NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x2D:
        AppendToBuffer("vcvtsd2si%s %s,", vector_w() ? "q" : "",
                       NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0xF0:
        AppendToBuffer("vlddqu %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x70:
        AppendToBuffer("vpshuflw %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x7C:
        AppendToBuffer("vhaddps %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      case 0xC2:
        AppendToBuffer("vcmpsd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",(%s)", cmp_pseudo_op[*current]);
        current += 1;
        break;
      case 0x92:
        AppendToBuffer("kmovd %s,%s", NameOfKRegister(regop & 0x7),
                       NameOfCPURegister(rm));
        current++;
        break;
      case 0x93:
        AppendToBuffer("kmovd %s,%s", NameOfCPURegister(rm),
                       NameOfKRegister(regop & 0x7));
        current++;
        break;
#define DISASM_SSE2_INSTRUCTION_LIST_SD(instruction, _1, _2, opcode)     \
  case 0x##opcode:                                                       \
    AppendToBuffer("v" #instruction " %s,%s,", NameOfAVXRegister(regop), \
                   NameOfAVXRegister(vvvv));                             \
    current += PrintRightAVXOperand(current);                            \
    break;
        SSE2_INSTRUCTION_LIST_SD(DISASM_SSE2_INSTRUCTION_LIST_SD)
#undef DISASM_SSE2_INSTRUCTION_LIST_SD
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_none() && leading_0f38()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    const char* mnem = "?";
    switch (opcode) {
      case 0xF2:
        AppendToBuffer("andn%c %s,%s,", operand_size_code(),
                       NameOfCPURegister(regop), NameOfCPURegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0xF5:
        AppendToBuffer("bzhi%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfCPURegister(vvvv));
        break;
      case 0xF7:
        AppendToBuffer("bextr%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfCPURegister(vvvv));
        break;
      case 0xF3:
        // ModRM.reg is an opcode extension; VEX.R does not apply.
        switch (regop & 0x7) {
          case 1:
            mnem = "blsr";
            break;
          case 2:
            mnem = "blsmsk";
            break;
          case 3:
            mnem = "blsi";
            break;
          default:
            UnimplementedInstruction();
        }
        AppendToBuffer("%s%c %s,", mnem, operand_size_code(),
                       NameOfCPURegister(vvvv));
        current += PrintRightOperand(current);
        mnem = "?";
        break;
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_f2() && leading_0f38()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0xF5:
        AppendToBuffer("pdep%c %s,%s,", operand_size_code(),
                       NameOfCPURegister(regop), NameOfCPURegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0xF6:
        AppendToBuffer("mulx%c %s,%s,", operand_size_code(),
                       NameOfCPURegister(regop), NameOfCPURegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0xF7:
        AppendToBuffer("shrx%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfCPURegister(vvvv));
        break;
      case 0x50:
        AppendToBuffer("vpdpbssd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        break;
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_f3() && leading_0f38()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0xF5:
        AppendToBuffer("pext%c %s,%s,", operand_size_code(),
                       NameOfCPURegister(regop), NameOfCPURegister(vvvv));
        current += PrintRightOperand(current);
        break;
      case 0xF7:
        AppendToBuffer("sarx%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfCPURegister(vvvv));
        break;
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_f2() && leading_0f3a()) {
    int mod, regop, rm;
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0xF0:
        AppendToBuffer("rorx%c %s,", operand_size_code(),
                       NameOfCPURegister(regop));
        current += PrintRightOperand(current);
        switch (operand_size()) {
          case OPERAND_DOUBLEWORD_SIZE:
            AppendToBuffer(",%d", *current & 0x1F);
            break;
          case OPERAND_QUADWORD_SIZE:
            AppendToBuffer(",%d", *current & 0x3F);
            break;
          default:
            UnimplementedInstruction();
        }
        current += 1;
        break;
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_none() && leading_0f()) {
    // vzeroall/vzeroupper have no ModRM byte, so handle them before reading
    // *current in get_modrm().
    if (!is_evex() && opcode == 0x77) {
      AppendToBuffer(vex_256() ? "vzeroall" : "vzeroupper");
      return static_cast<int>(current - data);
    }
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x10:
        AppendToBuffer("vmovups %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x11:
        AppendToBuffer("vmovups ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x12:
        if (mod == 0b11) {
          AppendToBuffer("vmovhlps %s,%s,", NameOfAVXRegister(regop),
                         NameOfAVXRegister(vvvv));
          current += PrintRightAVXOperand(current);
        } else {
          AppendToBuffer("vmovlps %s,%s,", NameOfAVXRegister(regop),
                         NameOfAVXRegister(vvvv));
          current += PrintRightAVXOperand(current);
        }
        break;
      case 0x13:
        AppendToBuffer("vmovlps ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x16:
        if (mod == 0b11) {
          AppendToBuffer("vmovlhps %s,%s,", NameOfAVXRegister(regop),
                         NameOfAVXRegister(vvvv));
          current += PrintRightAVXOperand(current);
        } else {
          AppendToBuffer("vmovhps %s,%s,", NameOfAVXRegister(regop),
                         NameOfAVXRegister(vvvv));
          current += PrintRightAVXOperand(current);
        }
        break;
      case 0x17:
        AppendToBuffer("vmovhps ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x28:
        AppendToBuffer("vmovaps %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x29:
        AppendToBuffer("vmovaps ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x2E:
        AppendToBuffer("vucomiss %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x50:
        AppendToBuffer("vmovmskps %s,", NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0xC2: {
        AppendToBuffer("vcmpps %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",(%s)", cmp_pseudo_op[*current]);
        current += 1;
        break;
      }
      case 0xC6: {
        AppendToBuffer("vshufps %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      }
#define SSE_UNOP_CASE(instruction, unused, code)                       \
  case 0x##code:                                                       \
    AppendToBuffer("v" #instruction " %s,", NameOfAVXRegister(regop)); \
    current += PrintRightAVXOperand(current);                          \
    break;
        SSE_UNOP_INSTRUCTION_LIST(SSE_UNOP_CASE)
#undef SSE_UNOP_CASE
#define SSE_BINOP_CASE(instruction, unused, code)                        \
  case 0x##code:                                                         \
    AppendToBuffer("v" #instruction " %s,%s,", NameOfAVXRegister(regop), \
                   NameOfAVXRegister(vvvv));                             \
    current += PrintRightAVXOperand(current);                            \
    break;
        SSE_BINOP_INSTRUCTION_LIST(SSE_BINOP_CASE)
#undef SSE_BINOP_CASE
      default:
        UnimplementedInstruction();
    }
  } else if (simd_prefix_66() && leading_0f()) {
    int mod, regop, rm, vvvv = get_vreg();
    get_modrm(*current, &mod, &regop, &rm);
    switch (opcode) {
      case 0x10:
        AppendToBuffer("vmovupd %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x11:
        AppendToBuffer("vmovupd ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x28:
        AppendToBuffer("vmovapd %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x29:
        AppendToBuffer("vmovapd ");
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0x50:
        AppendToBuffer("vmovmskpd %s,", NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x6E:
        AppendToBuffer("vmov%c %s,", vector_w() ? 'q' : 'd',
                       NameOfAVXRegister(regop));
        current += PrintRightOperand(current);
        break;
      case 0x6F:
        AppendToBuffer("vmovdqa %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        break;
      case 0x70:
        AppendToBuffer("vpshufd %s,", NameOfAVXRegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0x71:
        AppendToBuffer("vps%sw %s,", sf_str[(regop & 7) / 2],
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%u", *current++);
        break;
      case 0x72:
        if (is_evex() && evex_w() && (regop & 0x7) == 4) {
          AppendToBuffer("vpsraq %s,", NameOfAVXRegister(vvvv));
          current += PrintRightEVEXOperand(current, TupleType::kFull);
          AppendToBuffer(",%u", *current++);
        } else {
          AppendToBuffer("vps%sd %s,", sf_str[(regop & 7) / 2],
                         NameOfAVXRegister(vvvv));
          current += PrintRightAVXOperand(current);
          AppendToBuffer(",%u", *current++);
        }
        break;
      case 0x73:
        AppendToBuffer("vps%sq %s,", sf_str[(regop & 7) / 2],
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",%u", *current++);
        break;
      case 0x7E:
        AppendToBuffer("vmov%c ", vector_w() ? 'q' : 'd');
        current += PrintRightOperand(current);
        AppendToBuffer(",%s", NameOfAVXRegister(regop));
        break;
      case 0xC2: {
        AppendToBuffer("vcmppd %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",(%s)", cmp_pseudo_op[*current]);
        current += 1;
        break;
      }
      case 0xC4:
        AppendToBuffer("vpinsrw %s,%s,", NameOfAVXRegister(regop),
                       NameOfAVXRegister(vvvv));
        current += PrintRightOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0xC5:
        AppendToBuffer("vpextrw %s,", NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        AppendToBuffer(",0x%x", *current++);
        break;
      case 0xD7:
        AppendToBuffer("vpmovmskb %s,", NameOfCPURegister(regop));
        current += PrintRightAVXOperand(current);
        break;
#define DECLARE_SSE_AVX_DIS_CASE(instruction, notUsed1, notUsed2, opcode)  \
  case 0x##opcode: {                                                       \
    if (0x##opcode == 0xE2 && is_evex() && evex_w()) {                     \
      AppendToBuffer("vpsraq %s,%s,", NameOfAVXRegister(regop),            \
                     NameOfAVXRegister(vvvv));                             \
      current += PrintRightEVEXOperand(current, TupleType::kMem128);       \
    } else {                                                               \
      AppendToBuffer("v" #instruction " %s,%s,", NameOfAVXRegister(regop), \
                     NameOfAVXRegister(vvvv));                             \
      current += PrintRightAVXOperand(current);                            \
    }                                                                      \
    break;                                                                 \
  }

        SSE2_INSTRUCTION_LIST(DECLARE_SSE_AVX_DIS_CASE)
#undef DECLARE_SSE_AVX_DIS_CASE
#define DECLARE_SSE_UNOP_AVX_DIS_CASE(instruction, opcode, SIMDRegister)  \
  case 0x##opcode: {                                                      \
    AppendToBuffer("v" #instruction " %s,", NameOf##SIMDRegister(regop)); \
    current += PrintRightAVXOperand(current);                             \
    break;                                                                \
  }
        DECLARE_SSE_UNOP_AVX_DIS_CASE(ucomisd, 2E, AVXRegister)
        DECLARE_SSE_UNOP_AVX_DIS_CASE(sqrtpd, 51, AVXRegister)
        DECLARE_SSE_UNOP_AVX_DIS_CASE(cvtpd2ps, 5A, XMMRegister)
        DECLARE_SSE_UNOP_AVX_DIS_CASE(cvtps2dq, 5B, AVXRegister)
        DECLARE_SSE_UNOP_AVX_DIS_CASE(cvttpd2dq, E6, XMMRegister)
#undef DECLARE_SSE_UNOP_AVX_DIS_CASE
      default:
        UnimplementedInstruction();
    }

  } else {
    UnimplementedInstruction();
  }

  return static_cast<int>(current - data);
}

// Returns number of bytes used, including *data.
int DisassemblerX64::FPUInstruction(uint8_t* data) {
  uint8_t escape_opcode = *data;
  DCHECK_EQ(0xD8, escape_opcode & 0xF8);
  uint8_t modrm_byte = *(data + 1);

  if (modrm_byte >= 0xC0) {
    return RegisterFPUInstruction(escape_opcode, modrm_byte);
  } else {
    return MemoryFPUInstruction(escape_opcode, modrm_byte, data + 1);
  }
}

int DisassemblerX64::MemoryFPUInstruction(int escape_opcode, int modrm_byte,
                                          uint8_t* modrm_start) {
  const char* mnem = "?";
  int regop = (modrm_byte >> 3) & 0x7;  // reg/op field of modrm byte.
  switch (escape_opcode) {
    case 0xD9:
      switch (regop) {
        case 0:
          mnem = "fld_s";
          break;
        case 3:
          mnem = "fstp_s";
          break;
        case 7:
          mnem = "fstcw";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    case 0xDB:
      switch (regop) {
        case 0:
          mnem = "fild_s";
          break;
        case 1:
          mnem = "fisttp_s";
          break;
        case 2:
          mnem = "fist_s";
          break;
        case 3:
          mnem = "fistp_s";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    case 0xDD:
      switch (regop) {
        case 0:
          mnem = "fld_d";
          break;
        case 3:
          mnem = "fstp_d";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    case 0xDF:
      switch (regop) {
        case 5:
          mnem = "fild_d";
          break;
        case 7:
          mnem = "fistp_d";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    default:
      UnimplementedInstruction();
  }
  AppendToBuffer("%s ", mnem);
  int count = PrintRightOperand(modrm_start);
  return count + 1;
}

int DisassemblerX64::RegisterFPUInstruction(int escape_opcode,
                                            uint8_t modrm_byte) {
  bool has_register = false;  // Is the FPU register encoded in modrm_byte?
  const char* mnem = "?";

  switch (escape_opcode) {
    case 0xD8:
      UnimplementedInstruction();
      break;

    case 0xD9:
      switch (modrm_byte & 0xF8) {
        case 0xC0:
          mnem = "fld";
          has_register = true;
          break;
        case 0xC8:
          mnem = "fxch";
          has_register = true;
          break;
        default:
          switch (modrm_byte) {
            case 0xE0:
              mnem = "fchs";
              break;
            case 0xE1:
              mnem = "fabs";
              break;
            case 0xE3:
              mnem = "fninit";
              break;
            case 0xE4:
              mnem = "ftst";
              break;
            case 0xE8:
              mnem = "fld1";
              break;
            case 0xEB:
              mnem = "fldpi";
              break;
            case 0xED:
              mnem = "fldln2";
              break;
            case 0xEE:
              mnem = "fldz";
              break;
            case 0xF0:
              mnem = "f2xm1";
              break;
            case 0xF1:
              mnem = "fyl2x";
              break;
            case 0xF2:
              mnem = "fptan";
              break;
            case 0xF5:
              mnem = "fprem1";
              break;
            case 0xF7:
              mnem = "fincstp";
              break;
            case 0xF8:
              mnem = "fprem";
              break;
            case 0xFC:
              mnem = "frndint";
              break;
            case 0xFD:
              mnem = "fscale";
              break;
            case 0xFE:
              mnem = "fsin";
              break;
            case 0xFF:
              mnem = "fcos";
              break;
            default:
              UnimplementedInstruction();
          }
      }
      break;

    case 0xDA:
      if (modrm_byte == 0xE9) {
        mnem = "fucompp";
      } else {
        UnimplementedInstruction();
      }
      break;

    case 0xDB:
      if ((modrm_byte & 0xF8) == 0xE8) {
        mnem = "fucomi";
        has_register = true;
      } else if (modrm_byte == 0xE2) {
        mnem = "fclex";
      } else if (modrm_byte == 0xE3) {
        mnem = "fninit";
      } else {
        UnimplementedInstruction();
      }
      break;

    case 0xDC:
      has_register = true;
      switch (modrm_byte & 0xF8) {
        case 0xC0:
          mnem = "fadd";
          break;
        case 0xE8:
          mnem = "fsub";
          break;
        case 0xC8:
          mnem = "fmul";
          break;
        case 0xF8:
          mnem = "fdiv";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    case 0xDD:
      has_register = true;
      switch (modrm_byte & 0xF8) {
        case 0xC0:
          mnem = "ffree";
          break;
        case 0xD8:
          mnem = "fstp";
          break;
        default:
          UnimplementedInstruction();
      }
      break;

    case 0xDE:
      if (modrm_byte == 0xD9) {
        mnem = "fcompp";
      } else {
        has_register = true;
        switch (modrm_byte & 0xF8) {
          case 0xC0:
            mnem = "faddp";
            break;
          case 0xE8:
            mnem = "fsubp";
            break;
          case 0xC8:
            mnem = "fmulp";
            break;
          case 0xF8:
            mnem = "fdivp";
            break;
          default:
            UnimplementedInstruction();
        }
      }
      break;

    case 0xDF:
      if (modrm_byte == 0xE0) {
        mnem = "fnstsw_ax";
      } else if ((modrm_byte & 0xF8) == 0xE8) {
        mnem = "fucomip";
        has_register = true;
      }
      break;

    default:
      UnimplementedInstruction();
  }

  if (has_register) {
    AppendToBuffer("%s st%d", mnem, modrm_byte & 0x7);
  } else {
    AppendToBuffer("%s", mnem);
  }
  return 2;
}

// Handle all two-byte opcodes, which start with 0x0F.
// These instructions may be affected by an 0x66, 0xF2, or 0xF3 prefix.
int DisassemblerX64::TwoByteOpcodeInstruction(uint8_t* data) {
  uint8_t opcode = *(data + 1);
  uint8_t* current = data + 2;
  // At return, "current" points to the start of the next instruction.
  const char* mnemonic = TwoByteMnemonic(opcode);
  // Opcodes without a ModR/M byte; *current may be past the end of the code.
  if (opcode == 0x0B) {
    AppendToBuffer("ud2");
    return 2;
  }
  if (opcode == 0xA2) {
    AppendToBuffer("%s", mnemonic);  // cpuid
    return 2;
  }
  if (opcode >= 0xC8 && opcode <= 0xCF) {
    AppendToBuffer("bswap%c %s", operand_size_code(),
                   NameOfCPURegister(base_reg(opcode - 0xC8)));
    return 2;
  }
  // Not every instruction will use this, but it doesn't hurt to figure it out
  // here, since it doesn't update any pointers.
  int mod, regop, rm;
  get_modrm(*current, &mod, &regop, &rm);
  if (operand_size_ == 0x66) {
    // These are three-byte opcodes, see ThreeByteOpcodeInstruction.
    DCHECK_NE(0x38, opcode);
    DCHECK_NE(0x3A, opcode);
    // 0x66 0x0F prefix.
    if (opcode == 0xC1) {
      current += PrintOperands("xadd", OPER_REG_OP_ORDER, current);
    } else if (opcode == 0x1F) {
      current++;
      if (rm == 4) {  // SIB byte present.
        current++;
      }
      if (mod == 1) {  // Byte displacement.
        current += 1;
      } else if (mod == 2) {  // 32-bit displacement.
        current += 4;
      }  // else no immediate displacement.
      AppendToBuffer("nop");
    } else if (opcode == 0x10) {
      current += PrintOperands("movupd", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x11) {
      current += PrintOperands("movupd", XMMOPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0x28) {
      current += PrintOperands("movapd", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x29) {
      current += PrintOperands("movapd", XMMOPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0x6E) {
      current += PrintOperands(rex_w() ? "movq" : "movd", XMMREG_OPER_OP_ORDER,
                               current);
    } else if (opcode == 0x6F) {
      current += PrintOperands("movdqa", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x7E) {
      current += PrintOperands(rex_w() ? "movq" : "movd", OPER_XMMREG_OP_ORDER,
                               current);
    } else if (opcode == 0x7F) {
      current += PrintOperands("movdqa", XMMOPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0xD6) {
      current += PrintOperands("movq", XMMOPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0x50) {
      AppendToBuffer("movmskpd %s,", NameOfCPURegister(regop));
      current += PrintRightXMMOperand(current);
    } else if (opcode == 0x70) {
      current += PrintOperands("pshufd", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", *current++);
    } else if (opcode == 0x71) {
      current += 1;
      AppendToBuffer("ps%sw %s,%d", sf_str[(regop & 7) / 2],
                     NameOfXMMRegister(rm), *current & 0x7F);
      current += 1;
    } else if (opcode == 0x72) {
      current += 1;
      AppendToBuffer("ps%sd %s,%d", sf_str[(regop & 7) / 2],
                     NameOfXMMRegister(rm), *current & 0x7F);
      current += 1;
    } else if (opcode == 0x73) {
      current += 1;
      AppendToBuffer("ps%sq %s,%d", sf_str[(regop & 7) / 2],
                     NameOfXMMRegister(rm), *current & 0x7F);
      current += 1;
    } else if (opcode == 0xB1) {
      current += PrintOperands("cmpxchg", OPER_REG_OP_ORDER, current);
    } else if (opcode == 0xC2) {
      AppendToBuffer("cmppd %s,", NameOfXMMRegister(regop));
      current += PrintRightXMMOperand(current);
      AppendToBuffer(",(%s)", cmp_pseudo_op[*current++]);
    } else if (opcode == 0xC4) {
      current += PrintOperands("pinsrw", XMMREG_OPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", (*current++) & 7);
    } else if (opcode == 0xD7) {
      current += PrintOperands("pmovmskb", OPER_XMMREG_OP_ORDER, current);
    } else {
#define SSE2_CASE(instruction, notUsed1, notUsed2, opcode) \
  case 0x##opcode:                                         \
    mnemonic = "" #instruction;                            \
    break;

      switch (opcode) {
        SSE2_INSTRUCTION_LIST(SSE2_CASE)
        SSE2_UNOP_INSTRUCTION_LIST(SSE2_CASE)
      }
#undef SSE2_CASE
      AppendToBuffer("%s %s,", mnemonic, NameOfXMMRegister(regop));
      current += PrintRightXMMOperand(current);
    }
  } else if (group_1_prefix_ == 0xF2) {
    // Beginning of instructions with prefix 0xF2.
    if (opcode == 0x10) {
      // MOVSD: Move scalar double-precision fp to/from/between XMM registers.
      current += PrintOperands("movsd", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x11) {
      current += PrintOperands("movsd", XMMOPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0x12) {
      current += PrintOperands("movddup", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x2A) {
      // CVTSI2SD: integer to XMM double conversion.
      current += PrintOperands(mnemonic, XMMREG_OPER_OP_ORDER, current);
    } else if (opcode == 0x2C) {
      // CVTTSD2SI:
      // Convert with truncation scalar double-precision FP to integer.
      AppendToBuffer("cvttsd2si%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightXMMOperand(current);
    } else if (opcode == 0x2D) {
      // CVTSD2SI: Convert scalar double-precision FP to integer.
      AppendToBuffer("cvtsd2si%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightXMMOperand(current);
    } else if (opcode == 0x5B) {
      // CVTTPS2DQ: Convert packed single-precision FP values to packed signed
      // doubleword integer values
      AppendToBuffer("cvttps2dq%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightXMMOperand(current);
    } else if ((opcode & 0xF8) == 0x58 || opcode == 0x51) {
      // XMM arithmetic. Mnemonic was retrieved at the start of this function.
      current += PrintOperands(mnemonic, XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x70) {
      current += PrintOperands("pshuflw", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",%d", *current++);
    } else if (opcode == 0xC2) {
      AppendToBuffer("cmp%ssd %s,%s", cmp_pseudo_op[current[1]],
                     NameOfXMMRegister(regop), NameOfXMMRegister(rm));
      current += 2;
    } else if (opcode == 0xF0) {
      current += PrintOperands("lddqu", XMMREG_OPER_OP_ORDER, current);
    } else if (opcode == 0x7C) {
      current += PrintOperands("haddps", XMMREG_XMMOPER_OP_ORDER, current);
    } else {
      UnimplementedInstruction();
    }
  } else if (group_1_prefix_ == 0xF3) {
    // Instructions with prefix 0xF3.
    if (opcode == 0x10) {
      // MOVSS: Move scalar double-precision fp to/from/between XMM registers.
      current += PrintOperands("movss", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x11) {
      current += PrintOperands("movss", OPER_XMMREG_OP_ORDER, current);
    } else if (opcode == 0x16) {
      current += PrintOperands("movshdup", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x2A) {
      // CVTSI2SS: integer to XMM single conversion.
      current += PrintOperands(mnemonic, XMMREG_OPER_OP_ORDER, current);
    } else if (opcode == 0x2C) {
      // CVTTSS2SI:
      // Convert with truncation scalar single-precision FP to dword integer.
      AppendToBuffer("cvttss2si%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightXMMOperand(current);
    } else if (opcode == 0x70) {
      current += PrintOperands("pshufhw", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",%d", *current++);
    } else if (opcode == 0x6F) {
      current += PrintOperands("movdqu", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x7E) {
      current += PrintOperands("movq", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0x7F) {
      current += PrintOperands("movdqu", XMMOPER_XMMREG_OP_ORDER, current);
    } else if ((opcode & 0xF8) == 0x58 || opcode == 0x51) {
      // XMM arithmetic. Mnemonic was retrieved at the start of this function.
      current += PrintOperands(mnemonic, XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0xB8) {
      AppendToBuffer("popcnt%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightOperand(current);
    } else if (opcode == 0xBC) {
      AppendToBuffer("tzcnt%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightOperand(current);
    } else if (opcode == 0xBD) {
      AppendToBuffer("lzcnt%c %s,", operand_size_code(),
                     NameOfCPURegister(regop));
      current += PrintRightOperand(current);
    } else if (opcode == 0xC2) {
      AppendToBuffer("cmp%sss %s,%s", cmp_pseudo_op[current[1]],
                     NameOfXMMRegister(regop), NameOfXMMRegister(rm));
      current += 2;
    } else if (opcode == 0xE6) {
      current += PrintOperands("cvtdq2pd", XMMREG_XMMOPER_OP_ORDER, current);
    } else if (opcode == 0xAE) {
      // incssp[d|q]
      AppendToBuffer("incssp%c ", operand_size_code());
      current += PrintRightOperand(current);
    } else {
      UnimplementedInstruction();
    }
  } else if (opcode == 0x10) {
    // movups xmm, xmm/m128
    current += PrintOperands("movups", XMMREG_XMMOPER_OP_ORDER, current);
  } else if (opcode == 0x11) {
    // movups xmm/m128, xmm
    current += PrintOperands("movups", XMMOPER_XMMREG_OP_ORDER, current);
  } else if (opcode == 0x12) {
    // movhlps xmm1, xmm2
    // movlps xmm1, m64
    if (mod == 0b11) {
      current += PrintOperands("movhlps", XMMREG_XMMOPER_OP_ORDER, current);
    } else {
      current += PrintOperands("movlps", XMMREG_OPER_OP_ORDER, current);
    }
  } else if (opcode == 0x13) {
    // movlps m64, xmm1
    current += PrintOperands("movlps", XMMOPER_XMMREG_OP_ORDER, current);
  } else if (opcode == 0x16) {
    if (mod == 0b11) {
      current += PrintOperands("movlhps", XMMREG_XMMOPER_OP_ORDER, current);
    } else {
      current += PrintOperands("movhps", XMMREG_XMMOPER_OP_ORDER, current);
    }
  } else if (opcode == 0x17) {
    current += PrintOperands("movhps", XMMOPER_XMMREG_OP_ORDER, current);
  } else if (opcode == 0x1F) {
    // NOP
    current++;
    if (rm == 4) {  // SIB byte present.
      current++;
    }
    if (mod == 1) {  // Byte displacement.
      current += 1;
    } else if (mod == 2) {  // 32-bit displacement.
      current += 4;
    }  // else no immediate displacement.
    AppendToBuffer("nop");

  } else if (opcode == 0x28) {
    current += PrintOperands("movaps", XMMREG_XMMOPER_OP_ORDER, current);
  } else if (opcode == 0x29) {
    current += PrintOperands("movaps", XMMOPER_XMMREG_OP_ORDER, current);
  } else if (opcode == 0x2E) {
    current += PrintOperands("ucomiss", XMMREG_XMMOPER_OP_ORDER, current);
  } else if ((opcode & 0xF0) == 0x40) {
    // CMOVcc: conditional move.
    int condition = opcode & 0x0F;
    const InstructionDesc& idesc = cmov_instructions[condition];
    byte_size_operand_ = idesc.byte_size_operation;
    current += PrintOperands(idesc.mnem, idesc.op_order_, current);
  } else if (opcode == 0xC0) {
    byte_size_operand_ = true;
    current += PrintOperands("xadd", OPER_REG_OP_ORDER, current);
  } else if (opcode == 0xC1) {
    current += PrintOperands("xadd", OPER_REG_OP_ORDER, current);
  } else if (opcode == 0xC2) {
    // cmpps xmm, xmm/m128, imm8
    AppendToBuffer("cmpps %s,", NameOfXMMRegister(regop));
    current += PrintRightXMMOperand(current);
    AppendToBuffer(",%s", cmp_pseudo_op[*current]);
    current += 1;
  } else if (opcode == 0xC6) {
    // shufps xmm, xmm/m128, imm8
    AppendToBuffer("shufps %s,", NameOfXMMRegister(regop));
    current += PrintRightXMMOperand(current);
    AppendToBuffer(",%d", *current);
    current += 1;
  } else if (opcode == 0x50) {
    // movmskps reg, xmm
    AppendToBuffer("movmskps %s,", NameOfCPURegister(regop));
    current += PrintRightXMMOperand(current);
  } else if ((opcode & 0xF0) == 0x80) {
    // Jcc: Conditional jump (branch).
    current = data + JumpConditional(data);

  } else if (opcode == 0xBE || opcode == 0xBF || opcode == 0xB6 ||
             opcode == 0xB7 || opcode == 0xAF) {
    // Size-extending moves, IMUL.
    current += PrintOperands(mnemonic, REG_OPER_OP_ORDER, current);
  } else if ((opcode & 0xF0) == 0x90) {
    // SETcc: Set byte on condition. Needs pointer to beginning of instruction.
    current = data + SetCC(data);
  } else if (opcode == 0xA3 || opcode == 0xA5 || opcode == 0xAB ||
             opcode == 0xAD) {
    // BT (bit test), SHLD, BTS (bit test and set),
    // SHRD (double-precision shift)
    AppendToBuffer("%s ", mnemonic);
    current += PrintRightOperand(current);
    if (opcode == 0xAB || opcode == 0xA3) {
      // bt and bts don't use the cl register.
      AppendToBuffer(",%s", NameOfCPURegister(regop));
    } else {
      AppendToBuffer(",%s,cl", NameOfCPURegister(regop));
    }
  } else if (opcode == 0xBA) {
    // BTS / BTR (bit test and set/reset) with immediate
    // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
    mnemonic = (regop & 0x7) == 5 ? "bts" : (regop & 0x7) == 6 ? "btr" : "?";
    AppendToBuffer("%s ", mnemonic);
    current += PrintRightOperand(current);
    AppendToBuffer(",%d", *current++);
  } else if (opcode == 0xB8 || opcode == 0xBC || opcode == 0xBD) {
    // POPCNT, CTZ, CLZ.
    AppendToBuffer("%s%c ", mnemonic, operand_size_code());
    AppendToBuffer("%s,", NameOfCPURegister(regop));
    current += PrintRightOperand(current);
  } else if (opcode == 0xB0 || opcode == 0xB1) {
    // CMPXCHG.
    if (opcode == 0xB0) {
      byte_size_operand_ = true;
    }
    current += PrintOperands(mnemonic, OPER_REG_OP_ORDER, current);
  } else if (opcode == 0xAE && (data[2] & 0xF8) == 0xF0) {
    AppendToBuffer("mfence");
    current = data + 3;
  } else if (opcode == 0xAE && (data[2] & 0xF8) == 0xE8) {
    AppendToBuffer("lfence");
    current = data + 3;
  } else if (opcode == 0xAE && (regop & 0x7) == 3 && mod != 3) {
    AppendToBuffer("stmxcsr ");
    current += PrintRightOperand(current);
    // clang-format off
#define SSE_DISASM_CASE(instruction, unused, code) \
  } else if (opcode == 0x##code) {                 \
    current += PrintOperands(#instruction, XMMREG_XMMOPER_OP_ORDER, current);
    SSE_UNOP_INSTRUCTION_LIST(SSE_DISASM_CASE)
    SSE_BINOP_INSTRUCTION_LIST(SSE_DISASM_CASE)
#undef SSE_DISASM_CASE
    // clang-format on
  } else {
    UnimplementedInstruction();
  }
  return static_cast<int>(current - data);
}

// Handle all three-byte opcodes, which start with 0x0F38 or 0x0F3A.
// These instructions may be affected by an 0x66, 0xF2, or 0xF3 prefix, but we
// only have instructions prefixed with 0x66 for now.
int DisassemblerX64::ThreeByteOpcodeInstruction(uint8_t* data) {
  DCHECK_EQ(0x0F, *data);
  // Only support 3-byte opcodes prefixed with 0x66 for now.
  DCHECK_EQ(0x66, operand_size_);
  uint8_t second_byte = *(data + 1);
  uint8_t third_byte = *(data + 2);
  uint8_t* current = data + 3;
  int mod, regop, rm;
  get_modrm(*current, &mod, &regop, &rm);
  if (second_byte == 0x38) {
    switch (third_byte) {
      case 0x10: {
        current += PrintOperands("pblendvb", XMMREG_XMMOPER_OP_ORDER, current);
        AppendToBuffer(",<xmm0>");
        break;
      }
      case 0x14: {
        current += PrintOperands("blendvps", XMMREG_XMMOPER_OP_ORDER, current);
        AppendToBuffer(",<xmm0>");
        break;
      }
      case 0x15: {
        current += PrintOperands("blendvpd", XMMREG_XMMOPER_OP_ORDER, current);
        AppendToBuffer(",<xmm0>");
        break;
      }
#define SSE34_DIS_CASE(instruction, notUsed1, notUsed2, notUsed3, opcode)     \
  case 0x##opcode: {                                                          \
    current += PrintOperands(#instruction, XMMREG_XMMOPER_OP_ORDER, current); \
    break;                                                                    \
  }

        SSSE3_INSTRUCTION_LIST(SSE34_DIS_CASE)
        SSSE3_UNOP_INSTRUCTION_LIST(SSE34_DIS_CASE)
        SSE4_INSTRUCTION_LIST(SSE34_DIS_CASE)
        SSE4_UNOP_INSTRUCTION_LIST(SSE34_DIS_CASE)
        SSE4_2_INSTRUCTION_LIST(SSE34_DIS_CASE)
#undef SSE34_DIS_CASE
      default:
        UnimplementedInstruction();
    }
  } else {
    DCHECK_EQ(0x3A, second_byte);
    if (third_byte == 0x17) {
      current += PrintOperands("extractps", OPER_XMMREG_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 3);
    } else if (third_byte == 0x08) {
      current += PrintOperands("roundps", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", (*current++) & 3);
    } else if (third_byte == 0x09) {
      current += PrintOperands("roundpd", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", (*current++) & 3);
    } else if (third_byte == 0x0A) {
      current += PrintOperands("roundss", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", (*current++) & 3);
    } else if (third_byte == 0x0B) {
      current += PrintOperands("roundsd", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", (*current++) & 3);
    } else if (third_byte == 0x0E) {
      current += PrintOperands("pblendw", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", *current++);
    } else if (third_byte == 0x0F) {
      current += PrintOperands("palignr", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", *current++);
    } else if (third_byte == 0x14) {
      current += PrintOperands("pextrb", OPER_XMMREG_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 0xf);
    } else if (third_byte == 0x15) {
      current += PrintOperands("pextrw", OPER_XMMREG_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 7);
    } else if (third_byte == 0x16) {
      const char* mnem = rex_w() ? "pextrq" : "pextrd";
      current += PrintOperands(mnem, OPER_XMMREG_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 3);
    } else if (third_byte == 0x20) {
      current += PrintOperands("pinsrb", XMMREG_OPER_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 0xf);
    } else if (third_byte == 0x21) {
      current += PrintOperands("insertps", XMMREG_XMMOPER_OP_ORDER, current);
      AppendToBuffer(",0x%x", *current++);
    } else if (third_byte == 0x22) {
      const char* mnem = rex_w() ? "pinsrq" : "pinsrd";
      current += PrintOperands(mnem, XMMREG_OPER_OP_ORDER, current);
      AppendToBuffer(",%d", (*current++) & 3);
    } else {
      UnimplementedInstruction();
    }
  }
  return static_cast<int>(current - data);
}

// Mnemonics for two-byte opcode instructions starting with 0x0F.
// The argument is the second byte of the two-byte opcode.
// Returns nullptr if the instruction is not handled here.
const char* DisassemblerX64::TwoByteMnemonic(uint8_t opcode) {
  if (opcode >= 0xC8 && opcode <= 0xCF) return "bswap";
  switch (opcode) {
    case 0x1F:
      return "nop";
    case 0x2A:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "cvtsi2sd" : "cvtsi2ss";
    case 0x51:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "sqrtsd" : "sqrtss";
    case 0x58:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "addsd" : "addss";
    case 0x59:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "mulsd" : "mulss";
    case 0x5A:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "cvtsd2ss" : "cvtss2sd";
    case 0x5B:  // F2/F3 prefix.
      return "cvttps2dq";
    case 0x5D:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "minsd" : "minss";
    case 0x5C:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "subsd" : "subss";
    case 0x5E:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "divsd" : "divss";
    case 0x5F:  // F2/F3 prefix.
      return (group_1_prefix_ == 0xF2) ? "maxsd" : "maxss";
    case 0xA2:
      return "cpuid";
    case 0xA3:
      return "bt";
    case 0xA5:
      return "shld";
    case 0xAB:
      return "bts";
    case 0xAD:
      return "shrd";
    case 0xAF:
      return "imul";
    case 0xB0:
    case 0xB1:
      return "cmpxchg";
    case 0xB6:
      return "movzxb";
    case 0xB7:
      return "movzxw";
    case 0xBC:
      return "bsf";
    case 0xBD:
      return "bsr";
    case 0xBE:
      return "movsxb";
    case 0xBF:
      return "movsxw";
    case 0xC2:
      return "cmpss";
    default:
      return nullptr;
  }
}

// Returns number of bytes used, including *data.
int DisassemblerX64::APXInstruction(uint8_t* data) {
  uint8_t* start = data;
  uint8_t opcode = *data++;

  char size_code = evex_operand_size_code();
  bool is_w = evex_w();
  bool has_nd = evex_nd();

  int mod, regop, rm;
  get_modrm(*data, &mod, &regop, &rm);

  int full_regop = evex_reg(regop);
  int full_rm = evex_rm_gpr(rm);
  int ndd_reg = evex_ndd_reg();

  // Synthesize rex_ for PrintRightOperand.
  uint8_t synth_rex = 0x40;
  if (!(evex_byte1_ & 0x80)) synth_rex |= 0x04;
  if (!(evex_byte1_ & 0x40)) synth_rex |= 0x02;
  if (!(evex_byte1_ & 0x20)) synth_rex |= 0x01;
  if (is_w) synth_rex |= 0x08;
  setRex(synth_rex);

  bool is_ccmp_ctest_opcode =
      opcode == 0x38 || opcode == 0x39 || opcode == 0x3A || opcode == 0x3B ||
      opcode == 0x80 || opcode == 0x81 || opcode == 0x83 || opcode == 0x84 ||
      opcode == 0x85 || opcode == 0xF6 || opcode == 0xF7;

  if (!has_nd && is_ccmp_ctest_opcode) {
    int scc = evex_scc();
    const char* cc_suffix = conditional_code_suffix[scc];
    switch (opcode) {
      case 0x38: {
        AppendToBuffer("ccmpb%s ", cc_suffix);
        data += PrintRightByteOperand(data);
        AppendToBuffer(",%s", NameOfByteCPURegister(full_regop & 0xF));
        break;
      }
      case 0x39: {
        AppendToBuffer("ccmp%s%c ", cc_suffix, size_code);
        data += PrintRightOperand(data);
        AppendToBuffer(",%s", NameOfCPURegister(full_regop & 0xF));
        break;
      }
      case 0x3A: {
        AppendToBuffer("ccmpb%s %s,", cc_suffix,
                       NameOfByteCPURegister(full_regop & 0xF));
        data += PrintRightByteOperand(data);
        break;
      }
      case 0x3B: {
        AppendToBuffer("ccmp%s%c %s,", cc_suffix, size_code,
                       NameOfCPURegister(full_regop & 0xF));
        data += PrintRightOperand(data);
        break;
      }
      case 0x80: {
        AppendToBuffer("ccmpb%s ", cc_suffix);
        data += PrintRightByteOperand(data);
        AppendToBuffer(",0x%x", *data);
        data++;
        break;
      }
      case 0x81: {
        AppendToBuffer("ccmp%s%c ", cc_suffix, size_code);
        data += PrintRightOperand(data);
        if (evex_pp_66()) {
          AppendToBuffer(",0x%x", Imm16(data));
          data += 2;
        } else {
          AppendToBuffer(",0x%x", Imm32(data));
          data += 4;
        }
        break;
      }
      case 0x83: {
        AppendToBuffer("ccmp%s%c ", cc_suffix, size_code);
        data += PrintRightOperand(data);
        AppendToBuffer(",0x%x", Imm8(data));
        data++;
        break;
      }
      case 0x84: {
        AppendToBuffer("ctestb%s ", cc_suffix);
        data += PrintRightByteOperand(data);
        AppendToBuffer(",%s", NameOfByteCPURegister(full_regop & 0xF));
        break;
      }
      case 0x85: {
        AppendToBuffer("ctest%s%c ", cc_suffix, size_code);
        data += PrintRightOperand(data);
        AppendToBuffer(",%s", NameOfCPURegister(full_regop & 0xF));
        break;
      }
      case 0xF6: {
        AppendToBuffer("ctestb%s ", cc_suffix);
        data += PrintRightByteOperand(data);
        AppendToBuffer(",0x%x", *data);
        data++;
        break;
      }
      case 0xF7: {
        AppendToBuffer("ctest%s%c ", cc_suffix, size_code);
        data += PrintRightOperand(data);
        if (evex_pp_66()) {
          AppendToBuffer(",0x%x", Imm16(data));
          data += 2;
        } else {
          AppendToBuffer(",0x%x", Imm32(data));
          data += 4;
        }
        break;
      }
      default:
        UnimplementedInstruction();
        data++;
        break;
    }
    return static_cast<int>(data - start);
  }

  // SETZUCC.
  if (evex_pp_f2() && has_nd && opcode >= 0x40 && opcode <= 0x4F) {
    int cc = opcode - 0x40;
    const char* cc_suffix = conditional_code_suffix[cc];
    AppendToBuffer("setzu%s ", cc_suffix);
    data += PrintRightOperand(data);
    return static_cast<int>(data - start);
  }

  // CMOVcc and CFCMOVcc.
  if (opcode >= 0x40 && opcode <= 0x4F) {
    int cc = opcode - 0x40;
    const char* cc_suffix = conditional_code_suffix[cc];
    bool nf_set = (evex_byte3_ & 0x04) != 0;

    if (!has_nd && nf_set) {
      AppendToBuffer("cmov%s%c %s,%s,", cc_suffix, size_code,
                     NameOfCPURegister(ndd_reg & 0xF),
                     NameOfCPURegister(full_regop & 0xF));
      data += PrintRightOperand(data);
    } else if (!has_nd && !nf_set) {
      AppendToBuffer("cfcmov%s%c %s,", cc_suffix, size_code,
                     NameOfCPURegister(full_regop & 0xF));
      data += PrintRightOperand(data);
    } else if (has_nd && !nf_set) {
      AppendToBuffer("cfcmov%s%c ", cc_suffix, size_code);
      data += PrintRightOperand(data);
      AppendToBuffer(",%s", NameOfCPURegister(full_regop & 0xF));
    } else {
      AppendToBuffer("cfcmov%s%c %s,%s,", cc_suffix, size_code,
                     NameOfCPURegister(ndd_reg & 0xF),
                     NameOfCPURegister(full_regop & 0xF));
      data += PrintRightOperand(data);
    }
    return static_cast<int>(data - start);
  }

  // NDD arithmetic.
  if (has_nd) {
    const char* mnem = nullptr;
    switch (opcode) {
      case 0x00:
      case 0x01:
      case 0x02:
      case 0x03:
        mnem = "add";
        break;
      case 0x08:
      case 0x09:
      case 0x0A:
      case 0x0B:
        mnem = "or";
        break;
      case 0x10:
      case 0x11:
      case 0x12:
      case 0x13:
        mnem = "adc";
        break;
      case 0x18:
      case 0x19:
      case 0x1A:
      case 0x1B:
        mnem = "sbb";
        break;
      case 0x20:
      case 0x21:
      case 0x22:
      case 0x23:
        mnem = "and";
        break;
      case 0x28:
      case 0x29:
      case 0x2A:
      case 0x2B:
        mnem = "sub";
        break;
      case 0x30:
      case 0x31:
      case 0x32:
      case 0x33:
        mnem = "xor";
        break;
      default:
        break;
    }

    if (mnem != nullptr) {
      bool is_byte = (opcode & 0x01) == 0;
      bool reg_is_dst = (opcode & 0x02) != 0;
      if (is_byte) {
        if (reg_is_dst) {
          AppendToBuffer("%sb %s,%s,", mnem,
                         NameOfByteCPURegister(ndd_reg & 0xF),
                         NameOfByteCPURegister(full_regop & 0xF));
          data += PrintRightByteOperand(data);
        } else {
          AppendToBuffer("%sb %s,", mnem, NameOfByteCPURegister(ndd_reg & 0xF));
          data += PrintRightByteOperand(data);
          AppendToBuffer(",%s", NameOfByteCPURegister(full_regop & 0xF));
        }
      } else {
        if (reg_is_dst) {
          AppendToBuffer("%s%c %s,%s,", mnem, size_code,
                         NameOfCPURegister(ndd_reg & 0xF),
                         NameOfCPURegister(full_regop & 0xF));
          data += PrintRightOperand(data);
        } else {
          AppendToBuffer("%s%c %s,", mnem, size_code,
                         NameOfCPURegister(ndd_reg & 0xF));
          data += PrintRightOperand(data);
          AppendToBuffer(",%s", NameOfCPURegister(full_regop & 0xF));
        }
      }
      return static_cast<int>(data - start);
    }

    // NDD immediate arithmetic.
    if (opcode == 0x80 || opcode == 0x81 || opcode == 0x83) {
      const char* imm_mnem = nullptr;
      int subcode = (regop >> 0) & 0x7;
      switch (subcode) {
        case 0:
          imm_mnem = "add";
          break;
        case 1:
          imm_mnem = "or";
          break;
        case 2:
          imm_mnem = "adc";
          break;
        case 3:
          imm_mnem = "sbb";
          break;
        case 4:
          imm_mnem = "and";
          break;
        case 5:
          imm_mnem = "sub";
          break;
        case 6:
          imm_mnem = "xor";
          break;
        case 7:
          imm_mnem = "cmp";
          break;
      }
      if (opcode == 0x80) {
        AppendToBuffer("%sb %s,", imm_mnem,
                       NameOfByteCPURegister(ndd_reg & 0xF));
        data += PrintRightByteOperand(data);
        AppendToBuffer(",0x%x", *data);
        data++;
      } else if (opcode == 0x83) {
        AppendToBuffer("%s%c %s,", imm_mnem, size_code,
                       NameOfCPURegister(ndd_reg & 0xF));
        data += PrintRightOperand(data);
        AppendToBuffer(",0x%x", Imm8(data));
        data++;
      } else {
        // 0x81
        AppendToBuffer("%s%c %s,", imm_mnem, size_code,
                       NameOfCPURegister(ndd_reg & 0xF));
        data += PrintRightOperand(data);
        if (evex_pp_66()) {
          AppendToBuffer(",0x%x", Imm16(data));
          data += 2;
        } else {
          AppendToBuffer(",0x%x", Imm32(data));
          data += 4;
        }
      }
      return static_cast<int>(data - start);
    }

    // NDD NOT/NEG.
    if (opcode == 0xF7 || opcode == 0xF6) {
      int subcode = (regop >> 0) & 0x7;
      const char* f7_mnem = nullptr;
      switch (subcode) {
        case 2:
          f7_mnem = "not";
          break;
        case 3:
          f7_mnem = "neg";
          break;
        default:
          break;
      }
      if (f7_mnem != nullptr) {
        if (opcode == 0xF6) {
          AppendToBuffer("%sb %s,", f7_mnem,
                         NameOfByteCPURegister(ndd_reg & 0xF));
          data += PrintRightByteOperand(data);
        } else {
          AppendToBuffer("%s%c %s,", f7_mnem, size_code,
                         NameOfCPURegister(ndd_reg & 0xF));
          data += PrintRightOperand(data);
        }
        return static_cast<int>(data - start);
      }
    }

    // NDD shift.
    if (opcode == 0xC1 || opcode == 0xD1 || opcode == 0xD3) {
      const char* shift_mnem = nullptr;
      int subcode = (regop >> 0) & 0x7;
      switch (subcode) {
        case 0:
          shift_mnem = "rol";
          break;
        case 1:
          shift_mnem = "ror";
          break;
        case 2:
          shift_mnem = "rcl";
          break;
        case 3:
          shift_mnem = "rcr";
          break;
        case 4:
          shift_mnem = "shl";
          break;
        case 5:
          shift_mnem = "shr";
          break;
        case 7:
          shift_mnem = "sar";
          break;
        default:
          break;
      }
      if (shift_mnem != nullptr) {
        AppendToBuffer("%s%c %s,", shift_mnem, size_code,
                       NameOfCPURegister(ndd_reg & 0xF));
        data += PrintRightOperand(data);
        if (opcode == 0xC1) {
          AppendToBuffer(",0x%x", *data);
          data++;
        } else if (opcode == 0xD1) {
          AppendToBuffer(",1");
        } else {
          AppendToBuffer(",cl");
        }
        return static_cast<int>(data - start);
      }
    }

    // NDD imul.
    if (opcode == 0xAF) {
      AppendToBuffer("imul%c %s,%s,", size_code,
                     NameOfCPURegister(ndd_reg & 0xF),
                     NameOfCPURegister(full_regop & 0xF));
      data += PrintRightOperand(data);
      return static_cast<int>(data - start);
    }

    // Push2/Pop2.
    if (opcode == 0xFF) {
      int subcode = (regop >> 0) & 0x7;
      if (subcode == 6) {
        bool is_pq = is_w;
        AppendToBuffer("%s %s,%s", is_pq ? "push2pq" : "push2q",
                       NameOfCPURegister(ndd_reg & 0xF),
                       NameOfCPURegister(full_rm & 0xF));
        data++;  // modrm
        return static_cast<int>(data - start);
      }
    }

    if (opcode == 0x8F) {
      int subcode = (regop >> 0) & 0x7;
      if (subcode == 0) {
        bool is_pq = is_w;
        AppendToBuffer("%s %s,%s", is_pq ? "pop2pq" : "pop2q",
                       NameOfCPURegister(ndd_reg & 0xF),
                       NameOfCPURegister(full_rm & 0xF));
        data++;  // modrm
        return static_cast<int>(data - start);
      }
    }
  }

  UnimplementedInstruction();
  return static_cast<int>(data - start);
}

// Decodes the instructions that only exist with a REX2 prefix, or whose
// mnemonic depends on REX2. Returns the number of bytes used, including *data,
// or 0 if the opcode decodes like its legacy (map 0/1) form, in which case the
// caller falls through to the legacy decoder.
int DisassemblerX64::REX2Instruction(uint8_t* data) {
  uint8_t* start = data;
  if (rex2_m()) return 0;
  bool is_w = rex2_w();
  uint8_t opcode = *data++;

  // REX2.W selects the PPX hint: pushq/popq for r16..r31 are emitted with
  // W=0, pushpq/poppq with W=1.
  if (opcode >= 0x50 && opcode <= 0x57) {
    AppendToBuffer("%s %s", is_w ? "pushpq" : "pushq",
                   NameOfCPURegister(base_reg(opcode & 0x7)));
    return static_cast<int>(data - start);
  }
  if (opcode >= 0x58 && opcode <= 0x5F) {
    AppendToBuffer("%s %s", is_w ? "poppq" : "popq",
                   NameOfCPURegister(base_reg(opcode & 0x7)));
    return static_cast<int>(data - start);
  }
  // JMPABS needs REX2.M0 = 0 and W = 0; the other payload bits are ignored
  // (APX spec 3.1.3.3). A 66, 67, F2 or F3 prefix makes it #UD (Table 4.20).
  if (opcode == 0xA1 && !is_w && operand_size_ == 0 &&
      address_size_prefix_ == 0 && group_1_prefix_ == 0) {
    int64_t target = Imm64(data);
    AppendToBuffer("jmpabs 0x%" PRIx64, target);
    data += 8;
    return static_cast<int>(data - start);
  }
  // #UD with REX2 (APX spec 3.1.2.1):
  // - map 0 rows 4, 7, A (except JMPABS above) and E;
  // - 0x0F, since REX2.M0 replaces the escape;
  // - any prefix byte, as the byte after REX2 is always the opcode: legacy
  //   prefixes, REX (row 4), VEX (C4/C5), EVEX (62) and another REX2 (D5).
  uint8_t row = opcode & 0xF0;
  switch (opcode) {
    case 0x0F:
    case 0x26:
    case 0x2E:
    case 0x36:
    case 0x3E:
    case 0x62:
    case 0x64:
    case 0x65:
    case 0x66:
    case 0x67:
    case 0xC4:
    case 0xC5:
    case 0xD5:
    case 0xF0:
    case 0xF2:
    case 0xF3:
      UnimplementedInstruction();
      return static_cast<int>(data - start);
  }
  if (row == 0x40 || row == 0x70 || row == 0xA0 || row == 0xE0) {
    UnimplementedInstruction();
    return static_cast<int>(data - start);
  }
  return 0;
}

// Disassembles the instruction at instr, and writes it into out_buffer.
int DisassemblerX64::InstructionDecode(v8::base::Vector<char> out_buffer,
                                       uint8_t* instr) {
  tmp_buffer_pos_ = 0;  // starting to write as position 0
  uint8_t* data = instr;
  bool processed = true;  // Will be set to false if the current instruction
                          // is not in 'instructions' table.
  uint8_t current;
  int rex2_len;

  // Scan for prefixes.
  while (true) {
    current = *data;
    if (current == OPERAND_SIZE_OVERRIDE_PREFIX) {  // Group 3 prefix.
      operand_size_ = current;
    } else if ((current & 0xF0) == 0x40) {  // REX prefix.
      setRex(current);
      if (rex_w()) AppendToBuffer("REX.W ");
    } else if ((current & 0xFE) == 0xF2) {  // Group 1 prefix (0xF2 or 0xF3).
      group_1_prefix_ = current;
    } else if (current == LOCK_PREFIX) {
      AppendToBuffer("lock ");
    } else if (current == VEX3_PREFIX) {
      vex_byte0_ = current;
      vex_byte1_ = *(data + 1);
      vex_byte2_ = *(data + 2);
      setRex(0x40 | (~(vex_byte1_ >> 5) & 7) | ((vex_byte2_ >> 4) & 8));
      data += 3;
      break;  // Vex is the last prefix.
    } else if (current == VEX2_PREFIX) {
      vex_byte0_ = current;
      vex_byte1_ = *(data + 1);
      setRex(0x40 | (~(vex_byte1_ >> 5) & 4));
      data += 2;
      break;  // Vex is the last prefix.
    } else if (current == EVEX_PREFIX) {
      evex_byte0_ = current;
      evex_byte1_ = *(data + 1);
      evex_byte2_ = *(data + 2);
      evex_byte3_ = *(data + 3);
      data += 4;
      break;  // EVEX is the last prefix.
    } else if (current == REX2_PREFIX) {
      rex2_byte0_ = current;
      rex2_byte1_ = *(data + 1);
      // Synthesize rex_ from the REX2 W/R3/X3/B3 bits, so the legacy decode
      // paths below handle REX2 instructions too. R4/X4/B4 are picked up by
      // get_modrm(), get_sib() and base_reg().
      setRex(0x40 | (rex2_byte1_ & 0x0F));
      data += 2;
      current = *data;
      break;  // REX2 is the last prefix.
    } else if (current == SEGMENT_FS_OVERRIDE_PREFIX) {
      segment_prefix_ = current;
    } else if (current == ADDRESS_SIZE_OVERRIDE_PREFIX) {
      address_size_prefix_ = current;
    } else {  // Not a prefix - an opcode.
      break;
    }
    data++;
  }

  // Decode AVX instructions.
  if (vex_byte0_ != 0) {
    processed = true;
    data += AVXVectorInstruction(data);
  } else if (is_evex()) {
    processed = true;
    // Route EVEX by opcode map. APX promotes legacy-integer instructions into
    // map 4, which APXInstruction decodes; every other map is an AVX10/AVX-512
    // vector instruction and shares AVXVectorInstruction with the VEX forms.
    if (evex_map4()) {
      data += APXInstruction(data);
    } else {
      data += AVXVectorInstruction(data);
    }
  } else if (is_rex2() && (rex2_len = REX2Instruction(data)) != 0) {
    processed = true;
    data += rex2_len;
  } else if (is_rex2() && rex2_m()) {
    processed = true;
    // REX2.M0 stands in for the 0x0F escape byte. TwoByteOpcodeInstruction
    // only reads the bytes after the escape, so hand it data - 1 and drop the
    // phantom escape byte from the length. Map 1 rows 3 (including the
    // 0x0F38/0x0F3A escapes) and 8 (jcc rel32) are #UD with REX2.
    if ((*data & 0xF0) == 0x30 || (*data & 0xF0) == 0x80) {
      UnimplementedInstruction();
      data++;
    } else {
      data += TwoByteOpcodeInstruction(data - 1) - 1;
    }
  } else if (segment_prefix_ != 0 && address_size_prefix_ != 0) {
    if (*data == 0x90 && *(data + 1) == 0x90 && *(data + 2) == 0x90) {
      AppendToBuffer("sscmark");
      processed = true;
      data += 3;
    }
  } else {
    const InstructionDesc& idesc = instruction_table_->Get(current);
    byte_size_operand_ = idesc.byte_size_operation;
    switch (idesc.type) {
      case ZERO_OPERANDS_INSTR:
        if ((current >= 0xA4 && current <= 0xA7) ||
            (current >= 0xAA && current <= 0xAD)) {
          // String move or compare operations.
          if (group_1_prefix_ == REP_PREFIX) {
            // REP.
            AppendToBuffer("rep ");
          }
          AppendToBuffer("%s%c", idesc.mnem, operand_size_code());
        } else {
          AppendToBuffer("%s%c", idesc.mnem, operand_size_code());
        }
        data++;
        break;

      case TWO_OPERANDS_INSTR:
        data++;
        data += PrintOperands(idesc.mnem, idesc.op_order_, data);
        break;

      case JUMP_CONDITIONAL_SHORT_INSTR:
        data += JumpConditionalShort(data);
        break;

      case REGISTER_INSTR:
        AppendToBuffer("%s%c %s", idesc.mnem, operand_size_code(),
                       NameOfCPURegister(base_reg(current & 0x07)));
        data++;
        break;
      case PUSHPOP_INSTR:
        AppendToBuffer("%s %s", idesc.mnem,
                       NameOfCPURegister(base_reg(current & 0x07)));
        data++;
        break;
      case MOVE_REG_INSTR: {
        uint8_t* addr = nullptr;
        switch (operand_size()) {
          case OPERAND_WORD_SIZE:
            addr = reinterpret_cast<uint8_t*>(Imm16(data + 1));
            data += 3;
            break;
          case OPERAND_DOUBLEWORD_SIZE:
            addr = reinterpret_cast<uint8_t*>(Imm32_U(data + 1));
            data += 5;
            break;
          case OPERAND_QUADWORD_SIZE:
            addr = reinterpret_cast<uint8_t*>(Imm64(data + 1));
            data += 9;
            break;
          default:
            UNREACHABLE();
        }
        AppendToBuffer("mov%c %s,%s", operand_size_code(),
                       NameOfCPURegister(base_reg(current & 0x07)),
                       NameOfAddress(addr));
        break;
      }

      case CALL_JUMP_INSTR: {
        uint8_t* addr = data + Imm32(data + 1) + 5;
        AppendToBuffer("%s %s", idesc.mnem, NameOfAddress(addr));
        data += 5;
        break;
      }

      case SHORT_IMMEDIATE_INSTR: {
        int32_t imm;
        if (operand_size() == OPERAND_WORD_SIZE) {
          imm = Imm16(data + 1);
          data += 3;
        } else {
          imm = Imm32(data + 1);
          data += 5;
        }
        AppendToBuffer("%s rax,0x%x", idesc.mnem, imm);
        break;
      }

      case NO_INSTR:
        processed = false;
        break;

      default:
        UNIMPLEMENTED();  // This type is not implemented.
    }
  }

  // The first byte didn't match any of the simple opcodes, so we
  // need to do special processing on it.
  if (!processed) {
    switch (*data) {
      case 0xC2:
        AppendToBuffer("ret 0x%x", Imm16_U(data + 1));
        data += 3;
        break;

      case 0x69:  // fall through
      case 0x6B: {
        int count = 1;
        count += PrintOperands("imul", REG_OPER_OP_ORDER, data + count);
        AppendToBuffer(",0x");
        if (*data == 0x69) {
          count += PrintImmediate(data + count, operand_size());
        } else {
          count += PrintImmediate(data + count, OPERAND_BYTE_SIZE);
        }
        data += count;
        break;
      }

      case 0x80:
        byte_size_operand_ = true;
        [[fallthrough]];
      case 0x81:  // fall through
      case 0x83:  // 0x81 with sign extension bit set
        data += PrintImmediateOp(data);
        break;

      case 0x0F:
        // Check for three-byte opcodes, 0x0F38 or 0x0F3A.
        if (*(data + 1) == 0x38 || *(data + 1) == 0x3A) {
          data += ThreeByteOpcodeInstruction(data);
        } else {
          data += TwoByteOpcodeInstruction(data);
        }
        break;

      case 0x8F: {
        data++;
        int mod, regop, rm;
        get_modrm(*data, &mod, &regop, &rm);
        // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
        if ((regop & 7) == 0) {
          AppendToBuffer("pop ");
          data += PrintRightOperand(data);
        }
      } break;

      case 0xFF: {
        data++;
        int mod, regop, rm;
        get_modrm(*data, &mod, &regop, &rm);
        // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
        regop &= 0x7;
        const char* mnem = nullptr;
        switch (regop) {
          case 0:
            mnem = "inc";
            break;
          case 1:
            mnem = "dec";
            break;
          case 2:
            mnem = "call";
            break;
          case 4:
            mnem = "jmp";
            break;
          case 6:
            mnem = "push";
            break;
          default:
            mnem = "???";
        }
        if (regop <= 1) {
          AppendToBuffer("%s%c ", mnem, operand_size_code());
        } else {
          AppendToBuffer("%s ", mnem);
        }
        data += PrintRightOperand(data);
      } break;

      case 0xC7:  // imm32, fall through
      case 0xC6:  // imm8
      {
        bool is_byte = *data == 0xC6;
        data++;
        if (is_byte) {
          AppendToBuffer("movb ");
          data += PrintRightByteOperand(data);
          int32_t imm = *data;
          AppendToBuffer(",0x%x", imm);
          data++;
        } else {
          AppendToBuffer("mov%c ", operand_size_code());
          data += PrintRightOperand(data);
          if (operand_size() == OPERAND_WORD_SIZE) {
            AppendToBuffer(",0x%x", Imm16(data));
            data += 2;
          } else {
            AppendToBuffer(",0x%x", Imm32(data));
            data += 4;
          }
        }
      } break;

      case 0x88:  // 8bit, fall through
      case 0x89:  // 32bit
      {
        bool is_byte = *data == 0x88;
        int mod, regop, rm;
        data++;
        get_modrm(*data, &mod, &regop, &rm);
        if (is_byte) {
          AppendToBuffer("movb ");
          data += PrintRightByteOperand(data);
          AppendToBuffer(",%s", NameOfByteCPURegister(regop));
        } else {
          AppendToBuffer("mov%c ", operand_size_code());
          data += PrintRightOperand(data);
          AppendToBuffer(",%s", NameOfCPURegister(regop));
        }
      } break;

      case 0x90:
      case 0x91:
      case 0x92:
      case 0x93:
      case 0x94:
      case 0x95:
      case 0x96:
      case 0x97: {
        int reg = base_reg(*data & 0x7);
        if (group_1_prefix_ == 0xF3 && *data == 0x90) {
          AppendToBuffer("pause");
        } else if (reg == 0) {
          AppendToBuffer("nop");  // Common name for xchg rax,rax.
        } else {
          AppendToBuffer("xchg%c rax,%s", operand_size_code(),
                         NameOfCPURegister(reg));
        }
        data++;
      } break;
      case 0xB0:
      case 0xB1:
      case 0xB2:
      case 0xB3:
      case 0xB4:
      case 0xB5:
      case 0xB6:
      case 0xB7:
      case 0xB8:
      case 0xB9:
      case 0xBA:
      case 0xBB:
      case 0xBC:
      case 0xBD:
      case 0xBE:
      case 0xBF: {
        // mov reg8,imm8 or mov reg32,imm32
        uint8_t opcode = *data;
        data++;
        bool is_32bit = (opcode >= 0xB8);
        int reg = base_reg(opcode & 0x7);
        if (is_32bit) {
          AppendToBuffer("mov%c %s,", operand_size_code(),
                         NameOfCPURegister(reg));
          data += PrintImmediate(data, OPERAND_DOUBLEWORD_SIZE);
        } else {
          AppendToBuffer("movb %s,", NameOfByteCPURegister(reg));
          data += PrintImmediate(data, OPERAND_BYTE_SIZE);
        }
        break;
      }
      case 0xFE: {
        data++;
        int mod, regop, rm;
        get_modrm(*data, &mod, &regop, &rm);
        // ModRM.reg is an opcode extension; REX.R and REX2.R4 do not apply.
        if ((regop & 0x7) == 1) {
          AppendToBuffer("decb ");
          data += PrintRightByteOperand(data);
        } else {
          UnimplementedInstruction();
        }
        break;
      }
      case 0x68:
        AppendToBuffer("push 0x%x", Imm32(data + 1));
        data += 5;
        break;

      case 0x6A:
        AppendToBuffer("push 0x%x", Imm8(data + 1));
        data += 2;
        break;

      case 0xA1:  // Fall through.
      case 0xA3:
        switch (operand_size()) {
          case OPERAND_DOUBLEWORD_SIZE: {
            const char* memory_location =
                NameOfAddress(reinterpret_cast<uint8_t*>(Imm32(data + 1)));
            if (*data == 0xA1) {  // Opcode 0xA1
              AppendToBuffer("movzxlq rax,(%s)", memory_location);
            } else {  // Opcode 0xA3
              AppendToBuffer("movzxlq (%s),rax", memory_location);
            }
            data += 5;
            break;
          }
          case OPERAND_QUADWORD_SIZE: {
            // New x64 instruction mov rax,(imm_64).
            const char* memory_location =
                NameOfAddress(reinterpret_cast<uint8_t*>(Imm64(data + 1)));
            if (*data == 0xA1) {  // Opcode 0xA1
              AppendToBuffer("movq rax,(%s)", memory_location);
            } else {  // Opcode 0xA3
              AppendToBuffer("movq (%s),rax", memory_location);
            }
            data += 9;
            break;
          }
          default:
            UnimplementedInstruction();
            data += 2;
        }
        break;

      case 0xA8:
        AppendToBuffer("test al,0x%x", Imm8_U(data + 1));
        data += 2;
        break;

      case 0xA9: {
        int64_t value = 0;
        switch (operand_size()) {
          case OPERAND_WORD_SIZE:
            value = Imm16_U(data + 1);
            data += 3;
            break;
          case OPERAND_DOUBLEWORD_SIZE:
            value = Imm32_U(data + 1);
            data += 5;
            break;
          case OPERAND_QUADWORD_SIZE:
            value = Imm32(data + 1);
            data += 5;
            break;
          default:
            UNREACHABLE();
        }
        AppendToBuffer("test%c rax,0x%" PRIx64, operand_size_code(), value);
        break;
      }
      case 0xD1:  // fall through
      case 0xD3:  // fall through
      case 0xC1:
        data += ShiftInstruction(data);
        break;
      case 0xD0:  // fall through
      case 0xD2:  // fall through
      case 0xC0:
        byte_size_operand_ = true;
        data += ShiftInstruction(data);
        break;

      case 0xD9:  // fall through
      case 0xDA:  // fall through
      case 0xDB:  // fall through
      case 0xDC:  // fall through
      case 0xDD:  // fall through
      case 0xDE:  // fall through
      case 0xDF:
        data += FPUInstruction(data);
        break;

      case 0xEB:
        data += JumpShort(data);
        break;

      case 0xF6:
        byte_size_operand_ = true;
        [[fallthrough]];
      case 0xF7:
        data += F6F7Instruction(data);
        break;

      case 0x2C:
        AppendToBuffer("subb al,0x%x", Imm8_U(data + 1));
        data += 2;
        break;

      case 0x3C:
        AppendToBuffer("cmpb al,0x%x", Imm8(data + 1));
        data += 2;
        break;

      default:
        UnimplementedInstruction();
        data += 1;
    }
  }  // !processed

  if (tmp_buffer_pos_ < sizeof tmp_buffer_) {
    tmp_buffer_[tmp_buffer_pos_] = '\0';
  }

  int instr_len = static_cast<int>(data - instr);
  DCHECK_GT(instr_len, 0);  // Ensure progress.

  int outp = 0;
  // Instruction bytes.
  for (uint8_t* bp = instr; bp < data; bp++) {
    outp += v8::base::SNPrintF(out_buffer + outp, "%02x", *bp);
  }
  // Indent instruction, leaving space for 10 bytes, i.e. 20 characters in hex.
  // 10-byte mov is (probably) the largest we emit.
  while (outp < 20) {
    outp += v8::base::SNPrintF(out_buffer + outp, "  ");
  }

  outp += v8::base::SNPrintF(out_buffer + outp, " %s", tmp_buffer_.data());
  return instr_len;
}

//------------------------------------------------------------------------------

#define MAKE_REG_NAME(name) #name,

// REX2 prefixes are decoded in every build, so name r16..r31 even without
// V8_ENABLE_APX_F.
static constexpr const char* const cpu_regs[]{
    GENERAL_REGISTERS_APX(MAKE_REG_NAME)};

static constexpr const char* const byte_cpu_regs[]{
    "al",   "cl",   "dl",   "bl",   "spl",  "bpl",  "sil",  "dil",
    "r8l",  "r9l",  "r10l", "r11l", "r12l", "r13l", "r14l", "r15l",
    "r16l", "r17l", "r18l", "r19l", "r20l", "r21l", "r22l", "r23l",
    "r24l", "r25l", "r26l", "r27l", "r28l", "r29l", "r30l", "r31l"};

static constexpr const char* const xmm_regs[]{
    DOUBLE_REGISTERS_AVX512(MAKE_REG_NAME)};

static constexpr const char* const ymm_regs[]{
    YMM_REGISTERS_AVX512(MAKE_REG_NAME)};

static constexpr const char* const zmm_regs[32] = {
    "zmm0",  "zmm1",  "zmm2",  "zmm3",  "zmm4",  "zmm5",  "zmm6",  "zmm7",
    "zmm8",  "zmm9",  "zmm10", "zmm11", "zmm12", "zmm13", "zmm14", "zmm15",
    "zmm16", "zmm17", "zmm18", "zmm19", "zmm20", "zmm21", "zmm22", "zmm23",
    "zmm24", "zmm25", "zmm26", "zmm27", "zmm28", "zmm29", "zmm30", "zmm31"};

static_assert(arraysize(cpu_regs) == 32);
static_assert(arraysize(byte_cpu_regs) == 32);
static_assert(arraysize(xmm_regs) == 32);
static_assert(arraysize(ymm_regs) == 32);
static_assert(arraysize(zmm_regs) == 32);

#undef MAKE_REG_NAME

const char* NameConverter::NameOfAddress(uint8_t* addr) const {
  v8::base::SNPrintF(tmp_buffer_, "%p", static_cast<void*>(addr));
  return tmp_buffer_.data();
}

const char* NameConverter::NameOfConstant(uint8_t* addr) const {
  return NameOfAddress(addr);
}

const char* NameConverter::NameOfCPURegister(int reg) const {
  if (0 <= reg && reg < 32) return cpu_regs[reg];
  return "noreg";
}

const char* NameConverter::NameOfByteCPURegister(int reg) const {
  if (0 <= reg && reg < 32) return byte_cpu_regs[reg];
  return "noreg";
}

const char* NameConverter::NameOfXMMRegister(int reg) const {
  if (0 <= reg && reg < 32) return xmm_regs[reg];
  return "noxmmreg";
}

const char* NameOfYMMRegister(int reg) {
  if (0 <= reg && reg < 32) return ymm_regs[reg];
  return "noymmreg";
}

const char* NameOfZMMRegister(int reg) {
  if (0 <= reg && reg < 32) return zmm_regs[reg];
  return "nozmmreg";
}

const char* NameConverter::NameInCode(uint8_t* addr) const {
  // X64 does not embed debug strings at the moment.
  UNREACHABLE();
}

//------------------------------------------------------------------------------

int Disassembler::InstructionDecode(v8::base::Vector<char> buffer,
                                    uint8_t* instruction) {
  DisassemblerX64 d(converter_, unimplemented_opcode_action());
  int result = d.InstructionDecode(buffer, instruction);
  if (d.hit_unimplemented_opcode()) hit_unimplemented_opcode_ = true;
  return result;
}

// The X64 assembler does not use constant pools.
int Disassembler::ConstantPoolSizeAt(uint8_t* instruction) { return -1; }

void Disassembler::Disassemble(FILE* f, uint8_t* begin, uint8_t* end,
                               UnimplementedOpcodeAction unimplemented_action) {
  NameConverter converter;
  Disassembler d(converter, unimplemented_action);
  for (uint8_t* pc = begin; pc < end;) {
    std::array<char, 128> buffer;
    buffer[0] = '\0';
    uint8_t* prev_pc = pc;
    pc += d.InstructionDecode(buffer, pc);
    fprintf(f, "%p", static_cast<void*>(prev_pc));
    fprintf(f, "    ");

    for (uint8_t* bp = prev_pc; bp < pc; bp++) {
      fprintf(f, "%02x", *bp);
    }
    for (int i = 6 - static_cast<int>(pc - prev_pc); i >= 0; i--) {
      fprintf(f, "  ");
    }
    fprintf(f, "  %s\n", buffer.data());
  }
}

}  // namespace disasm

#endif  // V8_TARGET_ARCH_X64
